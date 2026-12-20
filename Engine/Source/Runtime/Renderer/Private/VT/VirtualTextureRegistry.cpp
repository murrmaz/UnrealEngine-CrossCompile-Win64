// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VirtualTextureSystem.h"

#include "AllocatedVirtualTexture.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "PixelFormat.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Stats/Stats.h"
#include "VirtualTexturing.h"
#include "VT/AdaptiveVirtualTexture.h"
#include "VT/TexturePagePool.h"
#include "VT/VirtualTextureAllocator.h"
#include "VT/VirtualTexturePhysicalSpace.h"
#include "VT/VirtualTexturePoolConfig.h"
#include "VT/VirtualTextureProducer.h"
#include "VT/VirtualTextureScalability.h"
#include "VT/VirtualTextureSpace.h"

DEFINE_STAT(STAT_TotalPagetableMemory);

static TAutoConsoleVariable<int32> CVarVTSpaceReleaseFrames(
	TEXT("r.VT.SpaceReleaseFrames"),
	150,
	TEXT("Number of frames to wait before releasing a virtual texture space. < 0 for no release."),
	ECVF_RenderThreadSafe
);

IAllocatedVirtualTexture* FVirtualTextureSystem::AllocateVirtualTexture(FRHICommandListBase& RHICmdList, const FAllocatedVTDescription& Desc)
{
	return AllocateVirtualTextureInternal(RHICmdList, Desc, nullptr);
}

IAllocatedVirtualTexture* FVirtualTextureSystem::TryAllocateVirtualTexture(FRHICommandListBase& InRHICmdList, FAllocatedVTDescription const& InDesc, FVTAllocationFallback& OutFallback)
{
	return AllocateVirtualTextureInternal(InRHICmdList, InDesc, &OutFallback);
}

IAllocatedVirtualTexture* FVirtualTextureSystem::AllocateVirtualTextureInternal(FRHICommandListBase& RHICmdList, FAllocatedVTDescription const& Desc, FVTAllocationFallback* OutFallback)
{
	check(Desc.NumTextureLayers <= VIRTUALTEXTURE_SPACE_MAXLAYERS);

	UE::TScopeLock Lock(Mutex);

	// Check to see if we already have an allocated VT that matches this description
	// This can happen often as multiple material instances will share the same textures
	if (FAllocatedVirtualTexture* const* ExistingVT = AllocatedVTs.Find(Desc))
	{
		FAllocatedVirtualTexture* AllocatedVT = *ExistingVT;
		const int32 PrevNumRefs = AllocatedVT->NumRefs++;
		check(PrevNumRefs >= 0);
		if (PrevNumRefs == 0)
		{
			// Bringing a VT 'back to life', remove it from the pending delete list
			verify(PendingDeleteAllocatedVTs.RemoveSwap(AllocatedVT, EAllowShrinking::No) == 1);
		}

		return AllocatedVT;
	}

	// A new allocation changes spaces, page tables and tile locks, which the update task reads without a lock.
	// Taking a reference on an existing allocation, above, is safe at any time.
	if (bUpdating && OutFallback != nullptr)
	{
		DeferredAllocationDescriptions.Add(Desc);

		// The caller fills its uniforms with the fallback color of each layer, and allocates when it is called back before the next update.
		for (uint32 LayerIndex = 0u; LayerIndex < Desc.NumTextureLayers; ++LayerIndex)
		{
			if (FVirtualTextureProducer const* Producer = Producers.FindProducer(Desc.ProducerHandle[LayerIndex]))
			{
				OutFallback->PackedLayerColor[LayerIndex] = Producer->GetDescription().LayerFallbackColor[Desc.ProducerLayerIndex[LayerIndex]].ToFColor(false).DWColor();
			}
		}
		return nullptr;
	}

	check(!bUpdating);

	uint32 BlockWidthInTiles = 0u;
	uint32 BlockHeightInTiles = 0u;
	uint32 WidthInBlocks = 0u;
	uint32 HeightInBlocks = 0u;
	uint32 DepthInTiles = 0u;
	FVirtualTextureProducer* ProducerForLayer[VIRTUALTEXTURE_SPACE_MAXLAYERS] = { nullptr };
	bool bAnyLayerProducerWantsPersistentHighestMip = false;
	for (uint32 LayerIndex = 0u; LayerIndex < Desc.NumTextureLayers; ++LayerIndex)
	{
		FVirtualTextureProducer* Producer = Producers.FindProducer(Desc.ProducerHandle[LayerIndex]);
		ProducerForLayer[LayerIndex] = Producer;
		if (Producer)
		{
			const FVTProducerDescription& ProducerDesc = Producer->GetDescription();
			BlockWidthInTiles = FMath::Max(BlockWidthInTiles, ProducerDesc.BlockWidthInTiles);
			BlockHeightInTiles = FMath::Max(BlockHeightInTiles, ProducerDesc.BlockHeightInTiles);
			WidthInBlocks = FMath::Max<uint32>(WidthInBlocks, ProducerDesc.WidthInBlocks);
			HeightInBlocks = FMath::Max<uint32>(HeightInBlocks, ProducerDesc.HeightInBlocks);
			DepthInTiles = FMath::Max(DepthInTiles, ProducerDesc.DepthInTiles);

			uint32 ProducerLayerIndex = Desc.ProducerLayerIndex[LayerIndex];
			uint32 ProducerPhysicalGroup = Producer->GetPhysicalGroupIndexForTextureLayer(ProducerLayerIndex);
			FVirtualTexturePhysicalSpace* PhysicalSpace = Producer->GetPhysicalSpaceForPhysicalGroup(ProducerPhysicalGroup);
			bAnyLayerProducerWantsPersistentHighestMip |= Producer->GetDescription().bPersistentHighestMip;
		}
	}

	check(BlockWidthInTiles > 0u);
	check(BlockHeightInTiles > 0u);
	check(DepthInTiles > 0u);
	check(WidthInBlocks > 0u);
	check(HeightInBlocks > 0u);

	// Sum the total number of physical groups from all producers
	uint32 NumPhysicalGroups = 0;
	if (Desc.bShareDuplicateLayers)
	{
		TArray<FVirtualTextureProducer*> UniqueProducers;
		for (uint32 LayerIndex = 0u; LayerIndex < Desc.NumTextureLayers; ++LayerIndex)
		{
			if (ProducerForLayer[LayerIndex] != nullptr)
			{
				UniqueProducers.AddUnique(ProducerForLayer[LayerIndex]);
			}
		}
		for (int32 ProducerIndex = 0u; ProducerIndex < UniqueProducers.Num(); ++ProducerIndex)
		{
			NumPhysicalGroups += UniqueProducers[ProducerIndex]->GetNumPhysicalGroups();
		}
	}
	else
	{
		NumPhysicalGroups = Desc.NumTextureLayers;
	}

	FAllocatedVirtualTexture* AllocatedVT = new FAllocatedVirtualTexture(RHICmdList, this, Frame, Desc, ProducerForLayer, BlockWidthInTiles, BlockHeightInTiles, WidthInBlocks, HeightInBlocks, DepthInTiles);
	AllocatedVTs.Add(Desc, AllocatedVT);
	AllocatedVT->NumRefs = 1;
	if (bAnyLayerProducerWantsPersistentHighestMip)
	{
		AllocatedVTsToMap.Add(AllocatedVT);
		AllocatedVT->bIsWaitingToMap = true;
	}

	// Add to deterministic map that should apply across runs.
	// The persistent hash isn't unique. Different AllocatedVTs can collide, for example when their producers are textures with the same name in different packages.
	// A new AllocatedVT that is recreated after its producers have been recreated also shares its hash with the old one until the old one is deleted.
	PersistentVTMap.FindOrAdd(AllocatedVT->GetPersistentHash()).Add(AllocatedVT);

	return AllocatedVT;
}

void FVirtualTextureSystem::DestroyVirtualTexture(IAllocatedVirtualTexture* AllocatedVT)
{
	UE::TScopeLock Lock(Mutex);
	const int32 NewNumRefs = --AllocatedVT->NumRefs;
	check(NewNumRefs >= 0);
	if (NewNumRefs == 0)
	{
		AllocatedVT->FrameDeleted = Frame;
		PendingDeleteAllocatedVTs.Add(AllocatedVT);
	}
}

void FVirtualTextureSystem::DestroyPendingVirtualTextures(bool bForceDestroyAll)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::DestroyPendingVirtualTextures);

	TArray<IAllocatedVirtualTexture*> AllocatedVTsToDelete;
	{
		if (bForceDestroyAll)
		{
			AllocatedVTsToDelete = MoveTemp(PendingDeleteAllocatedVTs);
			PendingDeleteAllocatedVTs.Reset();
		}
		else
		{
			const int32 MaxDeleteBudget = VirtualTextureScalability::GetMaxAllocatedVTReleasedPerFrame();
			const uint32 CurrentFrame = Frame;
			int32 Index = 0;
			while (Index < PendingDeleteAllocatedVTs.Num())
			{
				IAllocatedVirtualTexture* AllocatedVT = PendingDeleteAllocatedVTs[Index];
				const FAllocatedVTDescription& Desc = AllocatedVT->GetDescription();
				check(AllocatedVT->NumRefs == 0);

				// If the AllocatedVT is using a private space release it immediately, we don't want to hold references to these private spaces any longer then needed.
				const bool bForceDelete = Desc.bPrivateSpace;
				// Keep deleted VTs around for a few frames, in case they are reused.
				const bool bCanDeleteForAge = CurrentFrame >= AllocatedVT->FrameDeleted + 60u;
				// Time slice deletion unless we can make it cheaper.
				const bool bCanDeleteForBudget = MaxDeleteBudget <= 0 || AllocatedVTsToDelete.Num() < MaxDeleteBudget;
				if (bForceDelete || (bCanDeleteForAge && bCanDeleteForBudget))
				{
					AllocatedVTsToDelete.Add(AllocatedVT);
					PendingDeleteAllocatedVTs.RemoveAtSwap(Index, EAllowShrinking::No);
				}
				else
				{
					Index++;
				}
			}
		}
	}

	for (IAllocatedVirtualTexture* AllocatedVT : AllocatedVTsToDelete)
	{
		// shouldn't be more than 1 instance of this in the list
		verify(AllocatedVTsToMap.Remove(AllocatedVT) <= 1);
		verify(AllocatedVTs.Remove(AllocatedVT->GetDescription()) == 1);
		
		const uint32 PersistentHash = AllocatedVT->GetPersistentHash();
		FPersistentVTBucket* Bucket = PersistentVTMap.Find(PersistentHash);
		if (ensure(Bucket != nullptr))
		{
			verify(Bucket->RemoveSingleSwap(AllocatedVT) == 1);
			if (Bucket->IsEmpty())
			{
				PersistentVTMap.Remove(PersistentHash);
			}
		}
		
		AllocatedVT->Destroy(this);
		delete AllocatedVT;
	}
}

IAdaptiveVirtualTexture* FVirtualTextureSystem::AllocateAdaptiveVirtualTexture(FRHICommandListBase& RHICmdList, const FAdaptiveVTDescription& AdaptiveVTDesc, const FAllocatedVTDescription& AllocatedVTDesc)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);
	FAdaptiveVirtualTexture* AdaptiveVT = new FAdaptiveVirtualTexture(AdaptiveVTDesc, AllocatedVTDesc);
	AdaptiveVT->Init(RHICmdList, this);
	check(AdaptiveVTs.IsValidIndex(AdaptiveVT->GetSpaceID()));
	check(AdaptiveVTs[AdaptiveVT->GetSpaceID()] == nullptr);
	AdaptiveVTs[AdaptiveVT->GetSpaceID()] = AdaptiveVT;
	return AdaptiveVT;
}

void FVirtualTextureSystem::DestroyAdaptiveVirtualTexture(IAdaptiveVirtualTexture* AdaptiveVT)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);
	check(AdaptiveVTs.IsValidIndex(AdaptiveVT->GetSpaceID()));
	check(AdaptiveVTs[AdaptiveVT->GetSpaceID()] == AdaptiveVT);
	AdaptiveVTs[AdaptiveVT->GetSpaceID()] = nullptr;
	AdaptiveVT->Destroy(this);
}

FVirtualTextureProducerHandle FVirtualTextureSystem::RegisterProducer(FRHICommandListBase& RHICmdList, const FVTProducerDescription& InDesc, IVirtualTexture* InProducer)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);
	return Producers.RegisterProducer(RHICmdList, this, InDesc, InProducer);
}

void FVirtualTextureSystem::ReleaseProducer(const FVirtualTextureProducerHandle& Handle)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);
	Producers.ReleaseProducer(this, Handle);
}

bool FVirtualTextureSystem::TryReleaseProducer(const FVirtualTextureProducerHandle& Handle)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);
	return Producers.TryReleaseProducer(this, Handle);
}

void FVirtualTextureSystem::AddProducerDestroyedCallback(const FVirtualTextureProducerHandle& Handle, FVTProducerDestroyedFunction* Function, void* Baton)
{
	UE::TScopeLock Lock(Mutex);
	Producers.AddDestroyedCallback(Handle, Function, Baton);
}

uint32 FVirtualTextureSystem::RemoveAllProducerDestroyedCallbacks(const void* Baton)
{
	UE::TScopeLock Lock(Mutex);
	DeferredAllocations.RemoveAllSwap([Baton](FDeferredAllocation const& InEntry) { return InEntry.Baton == Baton; }, EAllowShrinking::No);
	for (FDeferredAllocation& Entry : DispatchingDeferredAllocations)
	{
		if (Entry.Baton == Baton)
		{
			Entry.Baton = nullptr;
		}
	}
	return Producers.RemoveAllCallbacks(Baton);
}

void FVirtualTextureSystem::AddDeferredAllocationCallback(FVTDeferredAllocationFunction* InFunction, void* InBaton)
{
	check(InFunction != nullptr && InBaton != nullptr);
	UE::TScopeLock Lock(Mutex);
	const bool bAlreadyAdded = DeferredAllocations.ContainsByPredicate([InBaton](FDeferredAllocation const& InEntry) { return InEntry.Baton == InBaton; });
	if (!bAlreadyAdded)
	{
		DeferredAllocations.Add({ InFunction, InBaton });
	}
}

FVirtualTextureProducer* FVirtualTextureSystem::FindProducer(const FVirtualTextureProducerHandle& Handle)
{
	return Producers.FindProducer(Handle);
}

FVirtualTextureSpace* FVirtualTextureSystem::AcquireSpace(FRHICommandListBase& RHICmdList, const FVTSpaceDescription& InDesc, uint8 InForceSpaceID, FAllocatedVirtualTexture* AllocatedVT)
{
	LLM_SCOPE(ELLMTag::VirtualTextureSystem);

	uint32 NumFailedAllocations = 0;

	// If InDesc requests a private space, don't reuse any existing spaces (unless it is a forced space)
	if (!InDesc.bPrivateSpace || InForceSpaceID != 0xff)
	{
		for (int32 SpaceIndex = 0; SpaceIndex < Spaces.Num(); ++SpaceIndex)
		{
			if (SpaceIndex == InForceSpaceID || InForceSpaceID == 0xff)
			{
				FVirtualTextureSpace* Space = Spaces[SpaceIndex].Get();
				if (Space != nullptr && Space->GetDescription() == InDesc)
				{
					const int32 PagetableMemory = Space->GetSizeInBytes();
					const uint32 vAddress = Space->AllocateVirtualTexture(AllocatedVT);
					if (vAddress != ~0u)
					{
						const int32 NewPagetableMemory = Space->GetSizeInBytes();
						INC_MEMORY_STAT_BY(STAT_TotalPagetableMemory, NewPagetableMemory - PagetableMemory);

						AllocatedVT->AssignVirtualAddress(vAddress);
						Space->AddRef();
						return Space;
					}
					else
					{
						++NumFailedAllocations;
					}
				}
			}
		}
	}
	
	if (InForceSpaceID != 0xff)
	{
		// ForceSpaceID is used by adaptive virtual textures. 
		// If we get here we failed to allocate in an adaptive page table. 
		// This should be unlikely/impossible since adaptive virtual textures test with a TryAlloc() before really allocating.
		// If you do hit this somehow, try reducing r.VT.AVT.MaxPageResidency to fix.
		// We allocate a new space to avoid crashing, but warn the user that things won't work well from this point on.
		UE_LOGF(LogVirtualTexturing, Warning, "Failed to allocate in requested Virtual Texture Space %d. Expect to see visual corruption.", InForceSpaceID);
	}

	// Find an empty space slot.
	int32 FreeSpaceIndex = INDEX_NONE;

	// We don't support feedback on more than 16 spaces, because we only have 4 bits available in the 32bit feedback requests.
	// If we are at the limit of spaces that support feedback then we prepare for a retry below.
	const int32 TryCount = NumAllocatedSpaces >= VIRTUALTEXTURE_MAX_FEEDBACK_SPACES ? 2 : 1;

	for (int32 TryIndex = 0; FreeSpaceIndex == INDEX_NONE && TryIndex < TryCount; ++TryIndex)
	{
		if (TryIndex == 1)
		{
			// We failed to find a space on the first iteration of the loop.
			// Flush all pending destroys now which may free up a space.
			// This is a potentially expensive operation, which is why we only do it if necessary.
			DestroyPendingVirtualTextures(true);
		}

		// Use an empty space slot if it exists.
		for (int32 SpaceIndex = 0; FreeSpaceIndex == INDEX_NONE && SpaceIndex < Spaces.Num(); ++SpaceIndex)
		{
			if (!Spaces[SpaceIndex].IsValid())
			{
				FreeSpaceIndex = SpaceIndex;
			}
		}

		// If no empty space slot was found then try to recycle a space. 
		// A space may be available because we don't always release spaces immediately so as to avoid unnecessary page table recreation.
		for (int32 SpaceIndex = 0; FreeSpaceIndex == INDEX_NONE && SpaceIndex < Spaces.Num(); ++SpaceIndex)
		{
			FVirtualTextureSpace* Space = Spaces[SpaceIndex].Get();
			if (Space != nullptr && Space->GetRefCount() == 0)
			{
				DEC_MEMORY_STAT_BY(STAT_TotalPagetableMemory, Space->GetSizeInBytes());
				Space->ReleaseResource();
				NumAllocatedSpaces--;

				FreeSpaceIndex = SpaceIndex;
			}
		}
	}

	// Nothing found so we need to create a new slot.
	if (FreeSpaceIndex == INDEX_NONE)
	{
		// Allocate a new Space slot.
		FreeSpaceIndex = Spaces.AddDefaulted();
		// Expect an AdaptiveVT slot for each space.
		AdaptiveVTs.Add(nullptr);
		check (Spaces.Num() == AdaptiveVTs.Num());
	}

	if (FreeSpaceIndex >= VIRTUALTEXTURE_MAX_FEEDBACK_SPACES)
	{
		// We still create a new space but warn the user.
		// If you hit this warning: To reduce the number of spaces created, try using r.VT.PageTableMode=0 or modifying RVTs to not use private spaces.
		UE_LOGF(LogVirtualTexturing, Warning, "Allocating a Virtual Texture space with ID %d. Feedback will not work for this space. A dump of the current pool state follows.", FreeSpaceIndex);
		ListPhysicalPoolsFromConsole();
	}

	const uint32 InitialPageTableSize = InDesc.bPrivateSpace ? InDesc.MaxSpaceSize : FMath::Max(AllocatedVT->GetWidthInTiles(), AllocatedVT->GetHeightInTiles());
	FVirtualTextureSpace* Space = new FVirtualTextureSpace(this, FreeSpaceIndex, InDesc, InitialPageTableSize);
	Spaces[FreeSpaceIndex].Reset(Space);

	NumAllocatedSpaces++;
	INC_MEMORY_STAT_BY(STAT_TotalPagetableMemory, Space->GetSizeInBytes());
	Space->InitResource(RHICmdList);

	const uint32 vAddress = Space->AllocateVirtualTexture(AllocatedVT);
	AllocatedVT->AssignVirtualAddress(vAddress);

	Space->AddRef();
	return Space;
}

void FVirtualTextureSystem::ReleaseSpace(FVirtualTextureSpace* Space)
{
	const uint32 NumRefs = Space->Release();
	if (NumRefs == 0u)
	{
		// Private spaces can't be recycled and so are destroyed immediately when ref count reaches 0.
		// Other spaces wait on a timer to avoid unnecessary recreation during load phases etc.
		const int32 ReleaseFrames = CVarVTSpaceReleaseFrames.GetValueOnRenderThread();

		if (Space->GetDescription().bPrivateSpace || ReleaseFrames == 0)
		{
			// We only get here on the render thread, so we can call ReleaseResource() directly and then delete the pointer immediately
			DEC_MEMORY_STAT_BY(STAT_TotalPagetableMemory, Space->GetSizeInBytes());
			Space->ReleaseResource();
			Spaces[Space->GetID()].Reset();
			NumAllocatedSpaces--;
		}
		else
		{
			Space->SetReleasedFrame(Frame);
		}
	}
}

/** Get the extra physical space description that depends on the virtual texture pool config. */
void GetPhysicalSpaceExtraDescription(FVTPhysicalSpaceDescription const& InDesc, FVTPhysicalSpaceDescriptionExt& OutDescExt)
{
	// Find matching config from pool settings.
	FVirtualTextureSpacePoolConfig Config;
	VirtualTexturePool::FindPoolConfig(InDesc.Format, InDesc.NumLayers, InDesc.TileSize, Config);
	int32 SizeInMegabyte = Config.SizeInMegabyte;

	// Adjust found config for scaling.
	const float Scale = Config.bAllowSizeScale ? VirtualTexturePool::GetPoolSizeScale() : 1.f;
	SizeInMegabyte = (int32)(Scale * (float)SizeInMegabyte);
	if (Scale < 1.f && Config.MinScaledSizeInMegabyte > 0)
	{
		SizeInMegabyte = FMath::Max(SizeInMegabyte, Config.MinScaledSizeInMegabyte);
	}
	if (Scale > 1.f && Config.MaxScaledSizeInMegabyte > 0)
	{
		SizeInMegabyte = FMath::Min(SizeInMegabyte, Config.MaxScaledSizeInMegabyte);
	}
	const int32 PoolSizeInBytes = SizeInMegabyte * 1024u * 1024u;

	// Get size of a single tile.
	const FPixelFormatInfo& FormatInfo = GPixelFormats[InDesc.Format[0]];
	check(InDesc.TileSize % FormatInfo.BlockSizeX == 0);
	check(InDesc.TileSize % FormatInfo.BlockSizeY == 0);
	SIZE_T TileSizeBytes = 0;
	for (int32 Layer = 0; Layer < InDesc.NumLayers; ++Layer)
	{
		TileSizeBytes += CalculateImageBytes(InDesc.TileSize, InDesc.TileSize, 0, InDesc.Format[Layer]);
	}

	// Calculate final size in tiles.
	// Loop to find matching pool count if necessary.
	int32 TileWidthHeight = 0;
	int32 PoolCount = 1;
	while (1)
	{
		const uint32 NumTiles = FMath::Max((uint32)(PoolSizeInBytes / (PoolCount * TileSizeBytes)), 1u);
		
		TileWidthHeight = FMath::FloorToInt(FMath::Sqrt((float)NumTiles));

		// If we allow splitting one pool confing into multiple physical pools by size then keep incrementing pool count until we fit.
		const int32 SplitPhysicalPoolSize = VirtualTexturePool::GetSplitPhysicalPoolSize();
		if (!InDesc.bCanSplit || SplitPhysicalPoolSize <= 0 || TileWidthHeight <= SplitPhysicalPoolSize)
		{
			break;
		}

		PoolCount++;
	}

	// Need to clamp for maximum texture size.
	if (TileWidthHeight * InDesc.TileSize > GetMax2DTextureDimension())
	{
		// A good option to support extremely large caches would be to allow additional slices in an array here for caches...
		// Just try to use the maximum texture size for now
		TileWidthHeight = FMath::DivideAndRoundDown(GetMax2DTextureDimension(), InDesc.TileSize);
	}

	// Need to clamp for maximum tile count in a pool. 
	// Page table encoding limits this to 1<<16. But FTexturePagePool::FreeHeap being 16bit and needing an overflow bit reduces us to 1<<15.
	const int32 MaxTiles = 1 << 15;
	const int32 MaxTilesSqrt = 181; //sqrt(1<<15)
	TileWidthHeight = FMath::Min(TileWidthHeight, MaxTilesSqrt);

	OutDescExt.TileWidthHeight = TileWidthHeight;
	OutDescExt.PoolCount = PoolCount;
	OutDescExt.bEnableResidencyMipMapBias = Config.bEnableResidencyMipMapBias;
	OutDescExt.ResidencyMipMapBiasGroup = FMath::Clamp(Config.ResidencyMipMapBiasGroup, 0, 3);
}

/** Cached version of GetPhysicalSpaceExtraDescription() to avoid regularly repeating the heavy work in that function. */
void GetPhysicalSpaceExtraDescription_Cached(FVTPhysicalSpaceDescription const& InDesc, FVTPhysicalSpaceDescriptionExt& OutDescExt)
{
	static TMap<FVTPhysicalSpaceDescription, FVTPhysicalSpaceDescriptionExt> Map;

	// Invalidate the cache if any config settings change.
	uint32 PhysicalPoolSettingsHash = VirtualTexturePool::GetConfigHash();
	static uint32 LastPhysicalPoolSettingsHash = PhysicalPoolSettingsHash;
	if (LastPhysicalPoolSettingsHash != PhysicalPoolSettingsHash)
	{
		LastPhysicalPoolSettingsHash = PhysicalPoolSettingsHash;
		Map.Reset();
	}

	FVTPhysicalSpaceDescriptionExt* InitDescriptionPtr = Map.Find(InDesc);
	if (InitDescriptionPtr == nullptr)
	{
		GetPhysicalSpaceExtraDescription(InDesc, OutDescExt);
		Map.Add(InDesc, OutDescExt);
	}
	else
	{
		OutDescExt = *InitDescriptionPtr;
	}
}

FVirtualTexturePhysicalSpace* FVirtualTextureSystem::AcquirePhysicalSpace(FRHICommandListBase& RHICmdList, const FVTPhysicalSpaceDescription& InDesc)
{
	LLM_SCOPE(ELLMTag::VirtualTextureSystem);

	// Get extra setup information from the virtual pool configs.
	FVTPhysicalSpaceDescriptionExt DescExt;
	GetPhysicalSpaceExtraDescription_Cached(InDesc, DescExt);

	// Find matching pools.
	// We support multiple matching pools to allow for 16bit page table memory optimization.
	TArray<int32, TInlineAllocator<8>> Matching;
	for (int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[i];
		if (PhysicalSpace && PhysicalSpace->GetDescription() == InDesc && PhysicalSpace->GetDescriptionExt() == DescExt)
		{
			Matching.Add(i);
		}
	}

	if (DescExt.PoolCount <= Matching.Num())
	{
		// Randomly select from any pools that exist.
		int32 RandomIndex = FMath::RandHelper(Matching.Num());
		return PhysicalSpaces[Matching[RandomIndex]];
	}
	
	// Not reached maximum matching pool count yet so create a new pool.
	uint32 ID = PhysicalSpaces.Num();
	check(ID <= 0x0fff);

	for (int32 i = 0; i < PhysicalSpaces.Num(); ++i)
	{
		if (!PhysicalSpaces[i])
		{
			ID = i;
			break;
		}
	}

	if (ID == PhysicalSpaces.Num())
	{
		PhysicalSpaces.AddZeroed();
	}

	FVirtualTexturePhysicalSpace* PhysicalSpace = new FVirtualTexturePhysicalSpace(ID, InDesc, DescExt);
	PhysicalSpaces[ID] = PhysicalSpace;

	return PhysicalSpace;
}

void FVirtualTextureSystem::ReleasePendingSpaces(bool bForceReleaseAll)
{
	for (int32 Id = 0; Id < PhysicalSpaces.Num(); ++Id)
	{
		// Physical space is immediately released when ref count hits 0.
		FVirtualTexturePhysicalSpace* PhysicalSpace = PhysicalSpaces[Id];
		if (PhysicalSpace != nullptr && PhysicalSpace->GetRefCount() == 0u)
		{
			const FTexturePagePool& PagePool = PhysicalSpace->GetPagePool();
			check(PagePool.GetNumMappedPages() == 0u);
			check(PagePool.GetNumLockedPages() == 0u);

			PhysicalSpace->ReleaseResource();
			delete PhysicalSpace;
			PhysicalSpaces[Id] = nullptr;
		}
	}

	for (int32 Id = 0; Id < Spaces.Num(); ++Id)
	{
		// Virtual space is released when ref count hits 0 and after some delay to avoid unnecessary recreation.
		FVirtualTextureSpace* Space = Spaces[Id].Get();
		if (Space != nullptr && Space->GetRefCount() == 0u)
		{
			const int32 ReleaseFrames = CVarVTSpaceReleaseFrames.GetValueOnRenderThread();
			if (bForceReleaseAll || (ReleaseFrames >= 0 && Space->GetReleasedFrame() + ReleaseFrames <= Frame))
			{
				DEC_MEMORY_STAT_BY(STAT_TotalPagetableMemory, Spaces[Id]->GetSizeInBytes());
				Space->ReleaseResource();
				Spaces[Id].Reset();
				NumAllocatedSpaces--;
			}
		}
	}
}

void FVirtualTextureSystem::LockTile(const FVirtualTextureLocalTile& Tile)
{
	check(!bUpdating);

	if (TileLocks.Lock(Tile))
	{
		checkSlow(!TilesToLock.Contains(Tile));
		TilesToLock.Add(Tile);
	}
}

static void UnlockTileInternal(const FVirtualTextureProducerHandle& ProducerHandle, const FVirtualTextureProducer* Producer, const FVirtualTextureLocalTile& Tile, uint32 Frame)
{
	for (uint32 ProducerPhysicalGroupIndex = 0u; ProducerPhysicalGroupIndex < Producer->GetNumPhysicalGroups(); ++ProducerPhysicalGroupIndex)
	{
		FVirtualTexturePhysicalSpace* PhysicalSpace = Producer->GetPhysicalSpaceForPhysicalGroup(ProducerPhysicalGroupIndex);
		FTexturePagePool& PagePool = PhysicalSpace->GetPagePool();
		const uint32 pAddress = PagePool.FindPageAddress(ProducerHandle, ProducerPhysicalGroupIndex, Tile.Local_vAddress, Tile.Local_vLevel);
		if (pAddress != ~0u)
		{
			PagePool.Unlock(Frame, pAddress);
		}
	}
}

void FVirtualTextureSystem::UnlockTile(const FVirtualTextureLocalTile& Tile, const FVirtualTextureProducer* Producer)
{
	check(!bUpdating);

	if (TileLocks.Unlock(Tile))
	{
		// Tile is no longer locked
		const int32 NumTilesRemoved = TilesToLock.Remove(Tile);
		check(NumTilesRemoved <= 1);
		// If tile was still in the 'TilesToLock' list, that means it was never actually locked, so we don't need to do the unlock here
		if (NumTilesRemoved == 0)
		{
			UnlockTileInternal(Tile.GetProducerHandle(), Producer, Tile, Frame);
		}
	}
}

void FVirtualTextureSystem::ForceUnlockAllTiles(const FVirtualTextureProducerHandle& ProducerHandle, const FVirtualTextureProducer* Producer)
{
	check(!bUpdating);

	TArray<FVirtualTextureLocalTile> TilesToUnlock;
	TileLocks.ForceUnlockAll(ProducerHandle, TilesToUnlock);

	for (const FVirtualTextureLocalTile& Tile : TilesToUnlock)
	{
		const int32 NumTilesRemoved = TilesToLock.Remove(Tile);
		check(NumTilesRemoved <= 1);
		if (NumTilesRemoved == 0)
		{
			UnlockTileInternal(ProducerHandle, Producer, Tile, Frame);
		}
	}
}

void FVirtualTextureSystem::SetMipLevelToLock(FVirtualTextureProducerHandle ProducerHandle, int32 InMipLevel)
{
	check(!bUpdating);
	UE::TScopeLock Lock(Mutex);

	FVirtualTextureProducer& Producer = Producers.GetProducer(ProducerHandle);
	const uint32 TileCountX = Producer.GetWidthInTiles();
	const uint32 TileCountY = Producer.GetHeightInTiles();
	const uint32 NumLevels = Producer.GetMaxLevel() + 1;
	const uint32 NumNonStreamingLevels = FMath::FloorLog2(Producer.GetDescription().TileSize);
	const uint32 NumLockMips = NumLevels - FMath::Min(NumLevels, InMipLevel + NumNonStreamingLevels);

	// Compare with current setting on the producer and Lock or Unlock tiles to reach the new setting.
	const uint32 NumLockMipsPrevious = Producer.GetLockedMipCount();
	Producer.SetLockedMipCount(NumLockMips);

	const bool bLock = NumLockMips > NumLockMipsPrevious;
	const uint32 FirstMip = NumNonStreamingLevels + (bLock ? NumLockMipsPrevious : NumLockMips);
	const uint32 LastMip = NumNonStreamingLevels + (bLock ? NumLockMips : NumLockMipsPrevious);

	for (uint32 MipIndex = FirstMip; MipIndex < LastMip; ++MipIndex)
	{
		const uint32 vLevel = NumLevels - MipIndex - 1;
		const uint32 MipWidthInTiles = FMath::DivideAndRoundUp(TileCountX, 1u << vLevel);
		const uint32 MipHeightInTiles = FMath::DivideAndRoundUp(TileCountY, 1u << vLevel);
		for (uint32 PosY = 0; PosY < MipHeightInTiles; PosY++)
		{
			for (uint32 PosX = 0; PosX < MipWidthInTiles; PosX++)
			{
				const uint32 Address = FMath::MortonCode2(PosX) | (FMath::MortonCode2(PosY) << 1);
				const FVirtualTextureLocalTile Tile(ProducerHandle, Address, vLevel);
				if (bLock)
				{
					LockTile(Tile);
				}
				else
				{
					UnlockTile(Tile, &Producer);
				}
			}
		}
	}
}

bool FVirtualTextureSystem::IsPendingRootPageMap(IAllocatedVirtualTexture* AllocatedVT) const
{
	UE::TScopeLock Lock(Mutex);
	return AllocatedVT->bIsWaitingToMap;
}
