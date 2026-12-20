// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VirtualTextureSystem.h"

#include "AllocatedVirtualTexture.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "Materials/MaterialRenderProxy.h"
#include "MaterialShared.h"
#include "PostProcess/SceneRenderTargets.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RendererOnScreenNotification.h"
#include "ScenePrivate.h"
#include "SceneRenderBuilder.h"
#include "SceneUtils.h"
#include "Stats/Stats.h"
#include "VirtualTexturing.h"
#include "VirtualTextureEnum.h"
#include "MaterialCache/MaterialCacheVirtualTextureAllocator.h"
#include "VT/AdaptiveVirtualTexture.h"
#include "VT/RuntimeVirtualTextureSceneExtension.h"
#include "VT/TexturePagePool.h"
#include "VT/UniquePageList.h"
#include "VT/UniqueRequestList.h"
#include "VT/VirtualTextureFeedback.h"
#include "VT/VirtualTexturePhysicalSpace.h"
#include "VT/VirtualTexturePoolConfig.h"
#include "VT/VirtualTextureScalability.h"
#include "VT/VirtualTextureSpace.h"
#include "VT/VirtualTextureUpdate.h"
#include "VirtualTextureDefinitions.h"

#include <atomic>

#define LOCTEXT_NAMESPACE "VirtualTexture"

TRACE_DECLARE_FLOAT_COUNTER(VTUpdateLaunchToEndMs, TEXT("VirtualTexturing/Update/LaunchToEndMs"));
TRACE_DECLARE_FLOAT_COUNTER(VTUpdateWindowMs, TEXT("VirtualTexturing/Update/WindowMs"));
TRACE_DECLARE_INT_COUNTER(VTUpdateOverWindow, TEXT("VirtualTexturing/Update/OverWindow"));
TRACE_DECLARE_INT_COUNTER(VTUpdateLateLockedTiles, TEXT("VirtualTexturing/Update/LateLockedTiles"));
TRACE_DECLARE_INT_COUNTER(VTUpdateLatePackedTiles, TEXT("VirtualTexturing/Update/LatePackedTiles"));
TRACE_DECLARE_FLOAT_COUNTER(VTUpdateEndSubmitMs, TEXT("VirtualTexturing/Update/EndSubmitMs"));
TRACE_DECLARE_INT_COUNTER(VTRegistryAllocationsDeferred, TEXT("VirtualTexturing/Registry/AllocationsDeferred"));

DECLARE_CYCLE_STAT(TEXT("VirtualTextureSystem Update"), STAT_VirtualTextureSystem_Update, STATGROUP_VirtualTexturing);

DECLARE_CYCLE_STAT(TEXT("Wait Tasks"), STAT_ProcessRequests_WaitTasks, STATGROUP_VirtualTexturing);

DECLARE_GPU_STAT(VirtualTexture);
DECLARE_GPU_STAT(VirtualTextureAllocate);

static TAutoConsoleVariable<int32> CVarVTProduceLockedTilesOnFlush(
	TEXT("r.VT.ProduceLockedTilesOnFlush"),
	1,
	TEXT("Whether locked tiles are produced again when the cache is flushed. Streamed tiles are not, a flush cannot change them."),
	ECVF_RenderThreadSafe
);
static FVirtualTextureSystem* GVirtualTextureSystem = nullptr;

void FVirtualTextureSystem::Initialize()
{
	if (!GVirtualTextureSystem)
	{
		GVirtualTextureSystem = new FVirtualTextureSystem();
	}
}

void FVirtualTextureSystem::Shutdown()
{
	if (GVirtualTextureSystem)
	{
		delete GVirtualTextureSystem;
		GVirtualTextureSystem = nullptr;
	}
}

FVirtualTextureSystem& FVirtualTextureSystem::Get()
{
	check(GVirtualTextureSystem);
	return *GVirtualTextureSystem;
}

bool FVirtualTextureSystem::IsInitialized()
{
	return GVirtualTextureSystem != nullptr;
}

FVirtualTextureSystem::FVirtualTextureSystem()
	: Frame(1024u) // Need to start on a high enough value that we'll be able to allocate pages
	, bFlushCaches(false)
	, FlushCachesCommand(TEXT("r.VT.Flush"), TEXT("Flush all the physical caches in the VT system."),
		FConsoleCommandDelegate::CreateRaw(this, &FVirtualTextureSystem::FlushCachesFromConsole))
	, DumpCommand(TEXT("r.VT.Dump"), TEXT("Dump a whole lot of info on the VT system state."),
		FConsoleCommandDelegate::CreateRaw(this, &FVirtualTextureSystem::DumpFromConsole))
	, ListPhysicalPools(TEXT("r.VT.ListPhysicalPools"), TEXT("Dump a whole lot of info on the VT system state."),
		FConsoleCommandDelegate::CreateRaw(this, &FVirtualTextureSystem::ListPhysicalPoolsFromConsole))
	, DumpPoolUsageCommand(TEXT("r.VT.DumpPoolUsage"), TEXT("Dump detailed info about VT pool usage."),
		FConsoleCommandDelegate::CreateRaw(this, &FVirtualTextureSystem::DumpPoolUsageFromConsole))
#if WITH_EDITOR
	, SaveAllocatorImages(TEXT("r.VT.SaveAllocatorImages"), TEXT("Save images showing allocator usage."),
		FConsoleCommandDelegate::CreateRaw(this, &FVirtualTextureSystem::SaveAllocatorImagesFromConsole))
	, PageRequestRecordHandle(~0ull)
#endif
{
#if !UE_BUILD_SHIPPING
	OnScreenMessageDelegateHandle = FRendererOnScreenNotification::Get().AddLambda([this](FCoreDelegates::FSeverityMessageMap& OutMessages) { GetOnScreenMessages(OutMessages); });
#endif
}

FVirtualTextureSystem::~FVirtualTextureSystem()
{
#if !UE_BUILD_SHIPPING
	FRendererOnScreenNotification::Get().Remove(OnScreenMessageDelegateHandle);
#endif

	DestroyPendingVirtualTextures(true);

	check(AllocatedVTs.Num() == 0);
	check(PersistentVTMap.Num() == 0);

	for (int32 SpaceID = 0; SpaceID < Spaces.Num(); ++SpaceID)
	{
		FVirtualTextureSpace* Space = Spaces[SpaceID].Get();
		if (Space)
		{
			check(Space->GetRefCount() == 0u);
			DEC_MEMORY_STAT_BY(STAT_TotalPagetableMemory, Space->GetSizeInBytes());
			BeginReleaseResource(Space);
		}
	}
	for(int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[i];
		if (PhysicalSpace)
		{
			check(PhysicalSpace->GetRefCount() == 0u);
			BeginReleaseResource(PhysicalSpace);
		}
	}
}

void FVirtualTextureSystem::FlushCache()
{
	// We defer the actual flush to the render thread in the Update function
	bFlushCaches = true;
}

void FVirtualTextureSystem::FlushCache(FVirtualTextureProducerHandle const& ProducerHandle, int32 SpaceID, FIntRect const& TextureRegion, uint32 MaxLevelToEvict, uint32 MaxAgeToKeepMapped, EVTInvalidatePriority InvalidatePriority)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);

	TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_FlushCache);

	FVirtualTextureProducer const* Producer = Producers.FindProducer(ProducerHandle);
	if (Producer != nullptr)
	{
		FVTProducerDescription const& ProducerDescription = Producer->GetDescription();

		TArray<FVirtualTexturePhysicalSpace*> PhysicalSpacesForProducer;
		for (uint32 i = 0; i < Producer->GetNumPhysicalGroups(); ++i)
		{
			PhysicalSpacesForProducer.AddUnique(Producer->GetPhysicalSpaceForPhysicalGroup(i));
		}

		check(TransientCollectedTilesToProduce.Num() == 0);

		const uint32 MinFrameToKeepMapped = Frame > MaxAgeToKeepMapped ? Frame - MaxAgeToKeepMapped : 0;

		// If this is an Adaptive VT we need to collect all of the associated Producers to flush.
		TArray<FAdaptiveVirtualTexture::FProducerInfo> ProducerInfos;
		if (FAdaptiveVirtualTexture* AdaptiveVT = GetAdaptiveVirtualTexture(SpaceID))
		{
			AdaptiveVT->GetProducers(TextureRegion, MaxLevelToEvict, ProducerInfos);
		}

		for (int32 i = 0; i < PhysicalSpacesForProducer.Num(); ++i)
		{
			FTexturePagePool& Pool = PhysicalSpacesForProducer[i]->GetPagePool();
		
			if (ProducerInfos.Num())
			{
				// Adaptive VT flushes.
				for (FAdaptiveVirtualTexture::FProducerInfo& Info : ProducerInfos)
				{
					Pool.EvictPages(this, Info.ProducerHandle, ProducerDescription, Info.RemappedTextureRegion, Info.RemappedMaxLevel, MinFrameToKeepMapped, InvalidatePriority, TransientCollectedTilesToProduce);
				}
			}
			else
			{
				// Regular flush.
				Pool.EvictPages(this, ProducerHandle, ProducerDescription, TextureRegion, MaxLevelToEvict, MinFrameToKeepMapped, InvalidatePriority, TransientCollectedTilesToProduce);
			}
		}

		for (const FVirtualTextureLocalTileRequest& TileRequest : TransientCollectedTilesToProduce)
		{
			AddOrMergeTileRequest(TileRequest, MappedTilesToProduce);
		}

		// Don't resize to allow this container to grow as needed (avoid allocations when collecting)
		TransientCollectedTilesToProduce.Reset();
	}
}

FVector4f FVirtualTextureSystem::GetGlobalMipBias() const
{
	FVector4f MaxResidencyMipMapBias(EForceInit::ForceInitToZero);
	for (int32 SpaceIndex = 0; SpaceIndex < PhysicalSpaces.Num(); ++SpaceIndex)
	{
		if (FVirtualTexturePhysicalSpace const* PhysicalSpace = PhysicalSpaces[SpaceIndex])
		{
			const float ResidencyMipMapBias = PhysicalSpace->GetResidencyMipMapBias();
			const int32 GroupIndex = PhysicalSpace->GetDescriptionExt().ResidencyMipMapBiasGroup;
			MaxResidencyMipMapBias[GroupIndex] = FMath::Max(MaxResidencyMipMapBias[GroupIndex], ResidencyMipMapBias);
		}
	}

	const float GlobalBias = UTexture2D::GetGlobalMipMapLODBias();
	return MaxResidencyMipMapBias + FVector4f(GlobalBias, GlobalBias, GlobalBias, GlobalBias);
}

uint8 FVirtualTextureSystem::GetFinestSampledMipInLastNFrames(const FAllocatedVirtualTexture* AllocatedVT, uint32 FrameWindow) const
{
	const uint32 CurrentFrame = Frame;
	uint8 FinestMip = 0xFF;
	for (uint32 ProducerIndex = 0u; ProducerIndex < AllocatedVT->GetNumUniqueProducers(); ++ProducerIndex)
	{
		const TConstArrayView<uint32> LastFramePerMip = Producers.GetLastFramePerMip(AllocatedVT->GetUniqueProducerHandle(ProducerIndex));
		if (LastFramePerMip.IsEmpty())
		{
			continue;
		}
		const uint8 MipBias = AllocatedVT->GetUniqueProducerMipBias(ProducerIndex);
		for (int32 ProducerMip = 0; ProducerMip < LastFramePerMip.Num(); ++ProducerMip)
		{
			if (LastFramePerMip[ProducerMip] != 0u && (CurrentFrame - LastFramePerMip[ProducerMip]) <= FrameWindow)
			{
				const uint8 AllocatedMip = static_cast<uint8>(ProducerMip) + MipBias;
				FinestMip = FMath::Min(FinestMip, AllocatedMip);
				break;
			}
		}
	}
	return FinestMip;
}

void FVirtualTextureSystem::UpdateResidencyTracking() const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::UpdateResidencyTracking);

	for (int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[i];
		if (PhysicalSpace)
		{
			PhysicalSpace->UpdateResidencyTracking(Frame);
		}
	}
}

void FVirtualTextureSystem::GrowPhysicalPools() const
{
	if (!VirtualTexturePool::GetPoolAutoGrow())
	{
		return;
	}

	TArray<FVirtualTextureSpacePoolConfig> Configs;
	for (int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[i];
		if (PhysicalSpace && PhysicalSpace->GetLastFrameOversubscribed() == Frame)
		{
			FVirtualTextureSpacePoolConfig& Config = Configs.AddDefaulted_GetRef();
			const FVTPhysicalSpaceDescription& Desc = PhysicalSpace->GetDescription();
			Config.Formats.Append(Desc.Format, Desc.NumLayers);
			Config.MaxTileSize = Config.MinTileSize = Desc.TileSize;

			// Increase pool by 1 tile or 4MB, whichever is greater.
			const int32 TileCount = PhysicalSpace->GetSizeInTiles();
			const int32 TileSizeInBytes = PhysicalSpace->GetTileSizeInBytes();
			const int32 PhysicalPoolCount = PhysicalSpace->GetDescriptionExt().PoolCount;
			const int32 CurrentSizeInBytes = TileCount * TileCount * TileSizeInBytes * PhysicalPoolCount;
			const int32 NextSizeInBytes = (TileCount + 1) * (TileCount + 1) * TileSizeInBytes * PhysicalPoolCount;
			const int32 MinIncreaseInBytes = 4 * 1024 * 1024;
			const int32 ClampedNextSizeInBytes = FMath::Max(NextSizeInBytes, CurrentSizeInBytes + MinIncreaseInBytes);
			Config.SizeInMegabyte = FMath::DivideAndRoundUp(ClampedNextSizeInBytes, 1024 * 1024);
		}
	}

	if (Configs.Num())
	{
		VirtualTexturePool::AddOrModifyTransientPoolConfigs_RenderThread(Configs);
	}
}

void FVirtualTextureSystem::AllocateResources(FRDGBuilder& GraphBuilder)
{
	LLM_SCOPE(ELLMTag::VirtualTextureSystem);
	RDG_EVENT_SCOPE_STAT(GraphBuilder, VirtualTextureAllocate, "VirtualTextureAllocate");
	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, VirtualTextureSystem_Update);

	for (int32 ID = 0; ID < Spaces.Num(); ID++)
	{
		if (Spaces[ID])
		{
			Spaces[ID]->AllocateTextures(GraphBuilder);
		}
	}
}

void FVirtualTextureSystem::ReleasePendingResources()
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);
	DestroyPendingVirtualTextures(true);
	ReleasePendingSpaces(true);
}

void FVirtualTextureSystem::LaunchUpdateTask(FRDGBuilder& GraphBuilder, FVirtualTextureUpdater* Updater)
{
	// Mark updating to true now that we are potentially launching async tasks.
	check(!bUpdating);
	bUpdating = true;

	if (Updater->Settings.bEnableFeedback)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_FeedbackMap);
		Updater->FeedbackMapResult = GVirtualTextureFeedback.Map(GraphBuilder.RHICmdList);
	}

	FVirtualTextureUpdateSettings const& Settings = Updater->Settings;
	if (Settings.HasUpdateWindow())
	{
		// Without the async task the update runs here on the render thread, and the max window is simply the time it may take.
		const bool bAdaptive = Updater->bAsyncTaskAllowed && Settings.bAdaptiveUpdateWindow;
		const float Window = bAdaptive ? UE::VirtualTextureUpdate::ComputeUpdateWindow(UpdateBudgetState.GetIntervals(), Settings.MaxUpdateWindowTime) : Settings.MaxUpdateWindowTime;
		Updater->LaunchSeconds = FPlatformTime::Seconds();
		Updater->WindowSeconds = Window;
		Updater->WindowEndSeconds = Updater->LaunchSeconds + Window;
		Updater->GatherEndSeconds = Updater->WindowEndSeconds - UE::VirtualTextureUpdate::ComputeSubmitReserve(UpdateBudgetState.SubmitEssentialSeconds, Window);
	}

	// The task reads and writes what is allocated without a lock, which is why nothing else may change it until the wait.
	Updater->AsyncTask = GraphBuilder.AddCommandListSetupTask([Context = MakeUpdateContext(), Updater](FRHICommandList& RHICmdList)
	{
		UE::VirtualTextureUpdate::GatherAndSubmitFeedbackRequests(Context, RHICmdList, *Updater);
		Updater->TaskEndSeconds = FPlatformTime::Seconds();
	}, UE::Tasks::ETaskPriority::High, Updater->bAsyncTaskAllowed);
}

void FVirtualTextureSystem::SampleUpdateInterval(FVirtualTextureUpdater& InOutUpdater)
{
	if (InOutUpdater.LaunchSeconds <= 0.0 || InOutUpdater.bIntervalSampled || !InOutUpdater.bAsyncTaskAllowed || !InOutUpdater.Settings.bAdaptiveUpdateWindow)
	{
		return;
	}
	InOutUpdater.IntervalSeconds = FPlatformTime::Seconds() - InOutUpdater.LaunchSeconds;
	InOutUpdater.bIntervalSampled = true;
	UpdateBudgetState.AddInterval((float)InOutUpdater.IntervalSeconds);
}

void FVirtualTextureSystem::CallPendingCallbacks()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::CallPendingCallbacks);
	SCOPE_CYCLE_COUNTER(STAT_VirtualTextureSystem_Update);

	// A scene renderer that is deleted asynchronously can delete material proxies that wait for a deferred allocation.
	// Wait for it first, outside the lock that the proxy destructors take, so that no callback below reaches a proxy that is being destroyed.
	bool bHasDeferredAllocationCallbacks = false;
	{
		UE::TScopeLock Lock(Mutex);
		bHasDeferredAllocationCallbacks = !DeferredAllocations.IsEmpty();
	}
	if (bHasDeferredAllocationCallbacks)
	{
		FSceneRenderBuilder::WaitForAsyncDeleteTask();
	}

	UE::TScopeLock Lock(Mutex);
	Producers.CallPendingCallbacks();

	// The update is not running here, so what TryAllocateVirtualTexture deferred can now be allocated.
	check(!bUpdating);
	AllocateDeferredDescriptions();
	CallDeferredAllocationCallbacks();
}

void FVirtualTextureSystem::AllocateDeferredDescriptions()
{
	// Allocate what was deferred and release it at once. It stays on the pending delete list for a while, where a request for the same
	// description during the update finds it. This covers a proxy that only lives for one frame and so is never called back.
	TRACE_COUNTER_SET_ALWAYS(VTRegistryAllocationsDeferred, DeferredAllocationDescriptions.Num());
	if (DeferredAllocationDescriptions.IsEmpty())
	{
		return;
	}

	FRHICommandListImmediate& RHICmdList = FRHICommandListImmediate::Get();
	for (FAllocatedVTDescription const& Desc : DeferredAllocationDescriptions)
	{
		bool bAllProducersValid = true;
		for (uint32 LayerIndex = 0u; LayerIndex < Desc.NumTextureLayers; ++LayerIndex)
		{
			if (Desc.ProducerHandle[LayerIndex].IsValid() && Producers.FindProducer(Desc.ProducerHandle[LayerIndex]) == nullptr)
			{
				bAllProducersValid = false;
				break;
			}
		}
		if (bAllProducersValid)
		{
			if (IAllocatedVirtualTexture* AllocatedVT = AllocateVirtualTextureInternal(RHICmdList, Desc, nullptr))
			{
				DestroyVirtualTexture(AllocatedVT);
			}
		}
	}
	DeferredAllocationDescriptions.Reset();
}

void FVirtualTextureSystem::CallDeferredAllocationCallbacks()
{
	// A callback can add entries, so the list is taken first. It can also remove the callbacks of a proxy that is not called yet, which clears their baton.
	check(DispatchingDeferredAllocations.IsEmpty());
	DispatchingDeferredAllocations = MoveTemp(DeferredAllocations);
	DeferredAllocations.Reset();
	for (int32 Index = 0; Index < DispatchingDeferredAllocations.Num(); ++Index)
	{
		const FDeferredAllocation Callback = DispatchingDeferredAllocations[Index];
		if (Callback.Baton != nullptr)
		{
			Callback.Function(Callback.Baton);
		}
	}
	DispatchingDeferredAllocations.Reset();
}

void FVirtualTextureSystem::FlushPhysicalCaches()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_FlushCache);

	for (FVirtualTexturePhysicalSpace* PhysicalSpace : PhysicalSpaces)
	{
		if (!PhysicalSpace)
		{
			continue;
		}

		if (CVarVTProduceLockedTilesOnFlush.GetValueOnRenderThread())
		{
			// Collect locked pages to be produced again
			TSet<FVirtualTextureLocalTile> LockedTiles;
			PhysicalSpace->GetPagePool().GetAllLockedPages(this, LockedTiles);
			for (FVirtualTextureLocalTile LockedTile : LockedTiles)
			{
				// Streamed tiles come from disk and are unchanged by a flush. Producing them again only takes the produce budget from the
				// streaming tiles that the flush evicted.
				FVirtualTextureProducer const* Producer = Producers.FindProducer(LockedTile.GetProducerHandle());
				if (Producer == nullptr || Producer->GetVirtualTexture()->IsPageStreamed(LockedTile.Local_vLevel, LockedTile.Local_vAddress))
				{
					continue;
				}

				// This is not really runtime-relevant (debug cache flush) so it's fine to re-produce the tile with normal priority again :
				AddOrMergeTileRequest(FVirtualTextureLocalTileRequest(LockedTile, EVTProducerPriority::Normal, EVTInvalidatePriority::Normal), MappedTilesToProduce);
			}
		}
		// Flush unlocked pages
		PhysicalSpace->GetPagePool().EvictAllPages(this);
	}
}

void FVirtualTextureSystem::SyncRegistry(FRDGBuilder& GraphBuilder, ISceneRenderer* InSceneRenderer, FVirtualTextureUpdateSettings const& InSettings)
{
	check(IsInRenderingThread());
	check(!bUpdating);

	AllocateResources(GraphBuilder);

	// Without page requests no update follows, and the registry is left as it is.
	if (!InSettings.bEnablePageRequests)
	{
		return;
	}

	checkf(Producers.HasPendingCallbacks() == false, TEXT("FVirtualTextureSystem::CallPendingCallbacks(), called in FSceneRenderer::OnRenderBegin(), must run before FVirtualTextureSystem::SyncRegistry()"));

	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, VirtualTextureSystem_Update);
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::SyncRegistry);
	SCOPE_CYCLE_COUNTER(STAT_VirtualTextureSystem_Update);

	RDG_EVENT_SCOPE_STAT(GraphBuilder, VirtualTexture, "VirtualTextureBeginUpdate");

	// Update Adaptive VTs. This can trigger allocation/destruction of VTs and must happen before the flush below.
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_UpdateAdaptiveAllocations);
		for (int32 ID = 0; ID < AdaptiveVTs.Num(); ID++)
		{
			if (AdaptiveVTs[ID])
			{
				AdaptiveVTs[ID]->UpdateAllocations(this, GraphBuilder.RHICmdList, Frame);
			}
		}
	}

	FMaterialCacheVirtualTextureAllocator::Get().UpdateAllocations(GraphBuilder.RHICmdList, Frame);

	if (bFlushCaches)
	{
		FlushPhysicalCaches();
		bFlushCaches = false;
	}

	DestroyPendingVirtualTextures(false);
	ReleasePendingSpaces(false);

	UpdateResidencyTracking();

	if (AllocatedVTs.Num() == 0)
	{
		return;
	}

	// Flush any dirty runtime virtual textures for the current scene
	FScene* Scene = InSceneRenderer != nullptr ? InSceneRenderer->GetScene() : nullptr;
	if (Scene == nullptr)
	{
		return;
	}

	// Only flush if we know that there is GPU feedback available to refill the visible data this frame
	// This prevents bugs when low frame rate causes feedback buffer to stall so that the physical cache isn't filled immediately which causes visible glitching
	if (!GVirtualTextureFeedback.CanMap(GraphBuilder.RHICmdList))
	{
		return;
	}

	if (FRuntimeVirtualTextureSceneExtension* Extension = Scene->GetExtensionPtr<FRuntimeVirtualTextureSceneExtension>())
	{
		// Each RVT will call FVirtualTextureSystem::FlushCache()
		Extension->FlushDirtyPages();
	}
}

TUniquePtr<FVirtualTextureUpdater> FVirtualTextureSystem::LaunchUpdate(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type InFeatureLevel, FVirtualTextureUpdateSettings const& InSettings)
{
	check(IsInRenderingThread());

	if (!InSettings.bEnablePageRequests)
	{
		return {};
	}

	// Early out when no allocated VTs
	if (AllocatedVTs.Num() == 0)
	{
		MappedTilesToProduce.Reset();
		return {};
	}

	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, VirtualTextureSystem_Update);
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::LaunchUpdate);
	SCOPE_CYCLE_COUNTER(STAT_VirtualTextureSystem_Update);

	TUniquePtr<FVirtualTextureUpdater> Updater(new FVirtualTextureUpdater());
	Updater->Settings = InSettings;
	Updater->FeatureLevel = InFeatureLevel;
	Updater->bAsyncTaskAllowed = InSettings.bEnableAsyncTasks;
	Updater->PageUploadBudgetRVT = Updater->Settings.MaxRVTPageUploads;
	Updater->PageUploadBudgetSVT = Updater->Settings.MaxSVTPageUploads;
	Updater->GeneratedPageBudget = Updater->PageUploadBudgetRVT;

	// Without async tasks, the gather and the production of pages run in EndUpdate.
	if (Updater->bAsyncTaskAllowed)
	{
		LaunchUpdateTask(GraphBuilder, Updater.Get());
	}

	return MoveTemp(Updater);
}

UE::VirtualTextureUpdate::FUpdateContext FVirtualTextureSystem::MakeUpdateContext()
{
	UE::VirtualTextureUpdate::FUpdateContext Context;
	Context.System = this;
	Context.Frame = Frame;
	Context.Spaces = Spaces;
	Context.AdaptiveVTs = AdaptiveVTs;
	Context.PhysicalSpaces = PhysicalSpaces;
	Context.Producers = &Producers;
	Context.PersistentVTMap = &PersistentVTMap;
	Context.AllocatedVTsToMap = &AllocatedVTsToMap;
	Context.TileLocks = &TileLocks;
	Context.RequestedPackedTiles = &RequestedPackedTiles;
	Context.TilesToLock = &TilesToLock;
	Context.MappedTilesToProduce = &MappedTilesToProduce;
	Context.ContinuousUpdateTilesToProduce = &ContinuousUpdateTilesToProduce;
	Context.TransientCollectedTilesToProduce = &TransientCollectedTilesToProduce;
	Context.PageRequestPlaybackBuffer = &PageRequestPlaybackBuffer;
	Context.PageRequestCaptureResolution = &PageRequestCaptureResolution;
	Context.TilesToLockForNextFrame = &TilesToLockForNextFrame;
	Context.PendingProduceTiles = &PendingProduceTiles;
	Context.Finalizers = &Finalizers;
	Context.BudgetState = &UpdateBudgetState;
	return Context;
}

void FVirtualTextureSystem::WaitForUpdateTask(FVirtualTextureUpdater& InUpdater)
{
	// Set flag that will start dropping work from the updater task.
	// This can helps in extreme cases where the amount of virtual texture update work is causing us to wait here.
	// The update window (r.VT.UpdateWindowMs) is the main way to load balance the work, this only shortens a task that runs past it.
	InUpdater.bEarlyOutRequested.store(true, std::memory_order_relaxed);
	{
		SCOPE_CYCLE_COUNTER(STAT_ProcessRequests_WaitTasks);
		CSV_SCOPED_SET_WAIT_STAT(VirtualTexture);
		InUpdater.AsyncTask.Wait();
	}
	// The submit of the frame requests in EndUpdate reads the same flag, and must not drop its work.
	InUpdater.bEarlyOutRequested.store(false, std::memory_order_relaxed);
}

void FVirtualTextureSystem::WaitForTasks(FVirtualTextureUpdater* Updater)
{
	if (!Updater || Updater->Settings.bDeferAllocationsDuringUpdate)
	{
		return;
	}

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::WaitForTasks);
		SampleUpdateInterval(*Updater);
		WaitForUpdateTask(*Updater);
	}

	bUpdating = false;
}

void FVirtualTextureSystem::EndUpdate(FRDGBuilder& GraphBuilder, TUniquePtr<FVirtualTextureUpdater>&& Updater, ERHIFeatureLevel::Type FeatureLevel)
{
	check(IsInRenderingThread());

	if (!Updater)
	{
		return;
	}

	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, VirtualTextureSystem_Update);
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::EndUpdate);
	SCOPE_CYCLE_COUNTER(STAT_VirtualTextureSystem_Update);

	RDG_EVENT_SCOPE_STAT(GraphBuilder, VirtualTexture, "VirtualTextureEndUpdate");

	if (Updater->bAsyncTaskAllowed)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::EndUpdate_Wait);
		SampleUpdateInterval(*Updater);
		WaitForUpdateTask(*Updater);
	}
	else
	{
		LaunchUpdateTask(GraphBuilder, Updater.Get());
	}
	bUpdating = false;

	if (Updater->Settings.bAdaptiveUpdateWindow && Updater->LaunchSeconds > 0.0)
	{
		if (Updater->bIntervalSampled)
		{
			TRACE_COUNTER_SET_ALWAYS(VTUpdateLaunchToEndMs, Updater->IntervalSeconds * 1000.0);
		}
		TRACE_COUNTER_SET_ALWAYS(VTUpdateWindowMs, Updater->WindowSeconds * 1000.0);
		TRACE_COUNTER_SET_ALWAYS(VTUpdateOverWindow, Updater->TaskEndSeconds > Updater->WindowEndSeconds ? 1 : 0);

		// A gather cut before its first page requests no new streaming. Many in a row mean the window is too short for the work that comes
		// before the gather (feedback analysis, sort), or that the task starts late.
		NumUpdatesGatherCutAtStart = Updater->bGatherCutAtStart ? NumUpdatesGatherCutAtStart + 1u : 0u;
		if (NumUpdatesGatherCutAtStart >= (uint32)UE::VirtualTextureUpdate::UpdateWindowHistorySize && !bReportedGatherCutAtStart)
		{
			bReportedGatherCutAtStart = true;
			UE_LOGF(LogVirtualTexturing, Warning, "The virtual texture update gathered no page before its deadline in %u updates in a row, so no new streaming was requested. The window is %.2f ms (r.VT.UpdateWindowMs %.2f) and the gather deadline %.2f ms after the task launch. Raise r.VT.UpdateWindowMs, or check that the update task does not start late.",
				NumUpdatesGatherCutAtStart, Updater->WindowSeconds * 1000.0, Updater->Settings.MaxUpdateWindowTime * 1000.0f, (Updater->GatherEndSeconds - Updater->LaunchSeconds) * 1000.0);
		}
	}

	if (Updater->FeedbackMapResult.Data)
	{
		GVirtualTextureFeedback.Unmap(GraphBuilder.RHICmdList, Updater->FeedbackMapResult.MapHandle);
	}

	const int32 LateLockedTiles = TilesToLock.Num();
	const int32 LatePackedTiles = RequestedPackedTiles.Num();
	const uint64 FrameSubmitStartCycles = FPlatformTime::Cycles64();
	UE::VirtualTextureUpdate::GatherAndSubmitFrameRequests(MakeUpdateContext(), GraphBuilder.RHICmdList, *Updater);
	if (Updater->Settings.bAdaptiveUpdateWindow && Updater->LaunchSeconds > 0.0)
	{
		TRACE_COUNTER_SET_ALWAYS(VTUpdateLateLockedTiles, LateLockedTiles);
		TRACE_COUNTER_SET_ALWAYS(VTUpdateLatePackedTiles, LatePackedTiles);
		TRACE_COUNTER_SET_ALWAYS(VTUpdateEndSubmitMs, FPlatformTime::ToMilliseconds64(FPlatformTime::Cycles64() - FrameSubmitStartCycles));
	}

	GrowPhysicalPools();

#if !UE_BUILD_SHIPPING
	UpdateCsvStats();
#endif

	TilesToLock = MoveTemp(TilesToLockForNextFrame);
}

void FVirtualTextureSystem::Update(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type FeatureLevel, ISceneRenderer* SceneRenderer, const FVirtualTextureUpdateSettings& InSettings)
{
	FVirtualTextureUpdateSettings Settings = InSettings;
	Settings.EnableAsyncTasks(false);

	SyncRegistry(GraphBuilder, SceneRenderer, Settings);
	TUniquePtr<FVirtualTextureUpdater> Updater = LaunchUpdate(GraphBuilder, FeatureLevel, Settings);
	EndUpdate(GraphBuilder, MoveTemp(Updater), FeatureLevel);

	FinalizeRequests(GraphBuilder, SceneRenderer);
}

void FVirtualTextureSystem::FinalizeRequests(FRDGBuilder& GraphBuilder, ISceneRenderer* SceneRenderer)
{
	RDG_CSV_STAT_EXCLUSIVE_SCOPE(GraphBuilder, VirtualTextureSystem_Update);
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::FinalizeRequests);

	FRDGExternalAccessQueue ExternalAccessQueue;

	// Finalize requests
	if (Finalizers.Num())
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_FinalizeRequests);
		RDG_EVENT_SCOPE_STAT(GraphBuilder, VirtualTexture, "VirtualTextureFinalizeRequests");
		TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::Finalize);

		for (IVirtualTextureFinalizer* VTFinalizer : Finalizers)
		{
			VTFinalizer->RenderFinalize(GraphBuilder, SceneRenderer);
		}

		for (IVirtualTextureFinalizer* VTFinalizer : Finalizers)
		{
			VTFinalizer->Finalize(GraphBuilder);
		}
		
		Finalizers.Reset();

		// Transition any touched physical textures
		for (FVirtualTexturePhysicalSpace* PhysicalSpace : PhysicalSpaces)
		{
			if (PhysicalSpace != nullptr)
			{
				PhysicalSpace->FinalizeTextures(GraphBuilder, ExternalAccessQueue);
			}
		}
	}

	// Update page tables
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_PageTableUpdates);
		RDG_EVENT_SCOPE_STAT(GraphBuilder, VirtualTexture, "VirtualTexturePageTableUpdates");
		TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::ApplyUpdates);
		RDG_GPU_MASK_SCOPE(GraphBuilder, FRHIGPUMask::All());

		TArray<FVirtualTextureSpace::FUpdateContext, TInlineAllocator<16>> UpdateContexts;
		for (TUniquePtr<FVirtualTextureSpace>& Space : Spaces)
		{
			FVirtualTextureSpace::FUpdateContext Context;
			if (Space.IsValid() && Space->BeginUpdates(this, GraphBuilder, Context))
			{
				UpdateContexts.Add(Context);
			}
		}
		for (FVirtualTextureSpace::FUpdateContext const& Context : UpdateContexts)
		{
			Context.Space->ApplyUpdates(GraphBuilder, Context);
		}
		for (FVirtualTextureSpace::FUpdateContext const& Context : UpdateContexts)
		{
			Context.Space->EndUpdates(GraphBuilder, Context, ExternalAccessQueue);
		}

		for (TUniquePtr<FVirtualTextureSpace>& Space : Spaces)
		{
			if (Space.IsValid())
			{
				if (FAdaptiveVirtualTexture* AdaptiveVT = GetAdaptiveVirtualTexture(Space->GetID()))
				{
					AdaptiveVT->ApplyPageTableUpdates(this, GraphBuilder, ExternalAccessQueue);
				}
			}
		}
	}

	ExternalAccessQueue.Submit(GraphBuilder);

	Frame++;
}

#undef LOCTEXT_NAMESPACE
