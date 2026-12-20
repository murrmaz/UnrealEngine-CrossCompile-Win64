// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#if !UE_BUILD_SHIPPING
#include "Misc/CoreDelegates.h"
#endif
#include "RHI.h"
#include "RendererInterface.h"
#include "Templates/UniquePtr.h"
#include "VT/VirtualTextureProducer.h"
#include "VT/VirtualTextureUpdateBudget.h"
#include "VT/VirtualTextureUpdateSettings.h"
#include "VT/TexturePageLocks.h"
#include "VirtualTexturing.h"
#include "VT/VirtualTextureFeedback.h"
#include "Tasks/Task.h"
#include "Async/RecursiveMutex.h"
#include "Stats/Stats.h"

#include <atomic>

DECLARE_MEMORY_STAT_POOL_EXTERN(TEXT("Total Pagetable Memory"), STAT_TotalPagetableMemory, STATGROUP_VirtualTextureMemory, FPlatformMemory::MCR_GPU, );

class FAdaptiveVirtualTexture;
class FAllocatedVirtualTexture;
class FScene;
class FSceneView;
class FUniquePageList;
class FUniqueRequestList;
class FVirtualTexturePhysicalSpace;
class FVirtualTextureProducer;
class FVirtualTextureSpace;
class FVirtualTextureSystem;
struct FScreenPassRenderTarget;
struct FVTSpaceDescription;
struct FVTPhysicalSpaceDescription;
union FPhysicalSpaceIDAndAddress;
struct FPageUpdateBuffer;
class ISceneRenderer;
class FViewFamilyInfo;

namespace UE::VirtualTextureUpdate
{
	struct FUpdateContext;
}

/** The state of one update, from FVirtualTextureSystem::LaunchUpdate to FVirtualTextureSystem::EndUpdate. */
class FVirtualTextureUpdater
{
public:
	UE::Tasks::FTask GetTask() const
	{
		return AsyncTask;
	}

	FVirtualTextureUpdateSettings Settings;
	FConcurrentLinearBulkObjectAllocator Allocator;
	FUniqueRequestList* MergedRequestList = nullptr;
	FVirtualTextureFeedback::FMapResult FeedbackMapResult;
	UE::Tasks::FTask AsyncTask;
	ERHIFeatureLevel::Type FeatureLevel = ERHIFeatureLevel::Num;
	bool bAsyncTaskAllowed = false;
	/** Pages that may still be produced this update, for runtime generated and for streaming pages. */
	int32 PageUploadBudgetRVT = 0;
	int32 PageUploadBudgetSVT = 0;
	/** Set while the render thread waits for the task, which then drops the work it can leave for a later frame. It is only a hint, so relaxed ordering is enough. */
	std::atomic<bool> bEarlyOutRequested = false;
	int32 GeneratedPageBudget = 0;
	double LaunchSeconds = 0.0;
	double WindowEndSeconds = 0.0;
	double GatherEndSeconds = 0.0;
	double WindowSeconds = 0.0;
	double TaskEndSeconds = 0.0;
	double IntervalSeconds = 0.0;
	bool bIntervalSampled = false;
	/** Set by the update task when its gather deadline had passed before the first page, read after the wait. */
	bool bGatherCutAtStart = false;
};

class FVirtualTextureSystem
{
public:
	static void Initialize();
	static void Shutdown();
	static FVirtualTextureSystem& Get();
	static bool IsInitialized();

	uint32 GetFrame() const { return Frame; }

	/**
	 * The phases of the update, all called on the render thread. A scene renderer calls them in this order:
	 * CallPendingCallbacks, SyncRegistry, LaunchUpdate, WaitForTasks, EndUpdate, FinalizeRequests.
	 * Update() runs SyncRegistry to FinalizeRequests at once. It does not call CallPendingCallbacks: a caller that enables page requests
	 * calls it first, at a point where no task reads material uniform expression caches.
	 */
	void Update(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type FeatureLevel, ISceneRenderer* SceneRenderer, const FVirtualTextureUpdateSettings& Settings);

	/**
	 * Fires the producer destroyed callbacks and the deferred allocation callbacks, which invalidate and evaluate material uniform expression caches.
	 * Called in FSceneRenderer::OnRenderBegin before the scene update, never while the mesh draw command caching task can run.
	 */
	void CallPendingCallbacks();

	/**
	 * Applies the pending changes to allocated virtual textures, spaces and physical pools: adaptive virtual texture
	 * reallocation, cache flushes, and the destruction of anything queued for release.
	 * Nothing may change these from LaunchUpdate until the task is waited for, since the update reads them from a task without a lock.
	 */
	void SyncRegistry(FRDGBuilder& GraphBuilder, ISceneRenderer* InSceneRenderer, FVirtualTextureUpdateSettings const& InSettings);

	/**
	 * Starts the task that gathers page requests from feedback and produces pages for them.
	 * Returns null if there is nothing to update, which the later phases accept.
	 */
	TUniquePtr<FVirtualTextureUpdater> LaunchUpdate(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type InFeatureLevel, FVirtualTextureUpdateSettings const& InSettings);

	/** Waits for the task from LaunchUpdate only if virtual texture allocation requires the task to be complete. */
	void WaitForTasks(FVirtualTextureUpdater* Updater);

	/** Produces pages for the requests made during the frame, and consumes the updater. */
	void EndUpdate(FRDGBuilder& GraphBuilder, TUniquePtr<FVirtualTextureUpdater>&& Updater, ERHIFeatureLevel::Type FeatureLevel);

	void FinalizeRequests(FRDGBuilder& GraphBuilder, ISceneRenderer* SceneRenderer);

	void ReleasePendingResources();

	IAllocatedVirtualTexture* AllocateVirtualTexture(FRHICommandListBase& RHICmdList, const FAllocatedVTDescription& Desc);
	/** Same as AllocateVirtualTexture, but legal while the update is running. In that case a new allocation will be deferred */
	IAllocatedVirtualTexture* TryAllocateVirtualTexture(FRHICommandListBase& InRHICmdList, FAllocatedVTDescription const& InDesc, FVTAllocationFallback& OutFallback);
	void DestroyVirtualTexture(IAllocatedVirtualTexture* AllocatedVT);

	FVirtualTextureProducerHandle RegisterProducer(FRHICommandListBase& RHICmdList, const FVTProducerDescription& InDesc, IVirtualTexture* InProducer);
	void ReleaseProducer(const FVirtualTextureProducerHandle& Handle);
	bool TryReleaseProducer(const FVirtualTextureProducerHandle& Handle);
	void AddProducerDestroyedCallback(const FVirtualTextureProducerHandle& Handle, FVTProducerDestroyedFunction* Function, void* Baton);
	uint32 RemoveAllProducerDestroyedCallbacks(const void* Baton);
	/** Registers a function that CallPendingCallbacks calls once, at the start of the next scene render. RemoveAllProducerDestroyedCallbacks removes it too. */
	void AddDeferredAllocationCallback(FVTDeferredAllocationFunction* InFunction, void* InBaton);

	IAdaptiveVirtualTexture* AllocateAdaptiveVirtualTexture(FRHICommandListBase& RHICmdList, const FAdaptiveVTDescription& AdaptiveVTDesc, const FAllocatedVTDescription& AllocatedVTDesc);
	void DestroyAdaptiveVirtualTexture(IAdaptiveVirtualTexture* AdaptiveVT);

	void RequestTiles(const FVector2D& InScreenSpaceSize, int32 InMipLevel = -1);
	void RequestTiles(const FMaterialRenderProxy* InMaterialRenderProxy, const FVector2D& InScreenSpaceSize, ERHIFeatureLevel::Type InFeatureLevel);

	/**
	 * Helper function to request loading of tiles for a virtual texture that will be displayed in the UI. 
	 * It will request only the tiles that will be visible after clipping to the provided viewport.
	 * @param AllocatedVT			The virtual texture.
	 * @param InScreenSpaceSize		Size on screen at which the texture is to be displayed.
	 * @param InViewportPosition	Position in the viewport where the texture will be displayed.
	 * @param InViewportSize		Size of the viewport.
	 * @param InUV0					UV coordinate to use for the top left corner of the texture.
	 * @param InUV1					UV coordinate to use for the bottom right corner of the texture.
	 * @param InMipLevel [optional] Specific mip level to fetch tiles for.
	 */
	void RequestTiles(IAllocatedVirtualTexture* AllocatedVT, const FVector2D& InScreenSpaceSize, const FVector2D& InViewportPosition, const FVector2D& InViewportSize, const FVector2D& InUV0, const FVector2D& InUV1, int32 InMipLevel = -1);

	void LoadPendingTiles(FRDGBuilder& GraphBuilder, ERHIFeatureLevel::Type FeatureLevel);
	
	void SetMipLevelToLock(FVirtualTextureProducerHandle ProducerHandle, int32 InMipLevel);

#if WITH_EDITOR
	void SetRequestRecordBuffer(uint64 Handle);
	uint64 GetRequestRecordBuffer(TMap<uint64, uint32>& OutRequestData);
	static void PackRequestsToStream(TMap<uint64, uint32> const& InPageIdAndPriorities, TArray<uint32>& OutRequestStream);
#endif
	void RequestRecordedTiles(TArray<uint32>&& InRequestStream, FIntPoint const& InCaptureResolution);

	void FlushCache();
	void FlushCache(FVirtualTextureProducerHandle const& ProducerHandle, int32 SpaceID, FIntRect const& TextureRegion, uint32 MaxLevelToEvict, uint32 MaxAgeToKeepMapped, EVTInvalidatePriority InvalidatePriority);

	FVector4f GetGlobalMipBias() const;

	bool IsPendingRootPageMap(IAllocatedVirtualTexture* AllocatedVT) const;

	bool HasAllocatedVirtualTextures() const { return AllocatedVTs.Num() > 0; }

	/**
	 * Returns the finest (lowest index) mip level at which the given AllocatedVT was sampled
	 * within the last FrameWindow frames, or 0xFF if no tracking data is available within that window.
	 * Only producers registered with bTrackSamplingHistory contribute.
	 */
	uint8 GetFinestSampledMipInLastNFrames(const FAllocatedVirtualTexture* AllocatedVT, uint32 FrameWindow) const;

	/** Maps resident tiles to newly allocated virtual textures. Any that still have locked tiles to load are tried again next frame. Called by the update. */
	void MapNewAllocatedVTs();

#if WITH_EDITOR
	/** Copies the pages to the recording buffer, if a recording is active. Called by the update. */
	void RecordFeedbackPages(FUniquePageList const* InUniquePageList)
	{
		if (PageRequestRecordHandle != ~0ull)
		{
			RecordPageRequests(InUniquePageList, PageRequestRecordBuffer);
		}
	}
#else
	void RecordFeedbackPages(FUniquePageList const* InUniquePageList) {}
#endif

	/** AllocatedVTs that share a persistent hash. The hash isn't unique. */
	using FPersistentVTBucket = TArray<IAllocatedVirtualTexture*, TInlineAllocator<2>>;

	/** A streaming load request that came back pending, kept so its page is produced once the data is ready, without waiting for another request. */
	struct FPendingProduceTile
	{
		FVirtualTextureLocalTileRequest Request;
		uint8 GroupMask = 0u;
		uint32 FrameRequested = 0u;
	};
	
#if !UE_BUILD_SHIPPING
	/** Draws the residency graphs over Output when the view's show flag and r.VT.Residency.Show ask for them. */
	void AddResidencyHudPass(FRDGBuilder& GraphBuilder, const FSceneView& View, const FScreenPassRenderTarget& Output);
#endif // !UE_BUILD_SHIPPING

private:
	friend class FAllocatedVirtualTexture;
	friend class FAdaptiveVirtualTexture;
	friend class FVirtualTextureProducer;
	friend class FVirtualTextureProducerCollection;
	friend class FTexturePageMap;
	friend class FTexturePagePool;
	friend class FRendererModule;
	friend class FMaterialCacheVirtualTextureAllocator;

	FVirtualTextureSystem();
	~FVirtualTextureSystem();

	FVirtualTextureSpace* AcquireSpace(FRHICommandListBase& RHICmdList, const FVTSpaceDescription& InDesc, uint8 InForceSpaceID, FAllocatedVirtualTexture* AllocatedVT);
	void ReleaseSpace(FVirtualTextureSpace* Space);

	FVirtualTextureProducer* FindProducer(const FVirtualTextureProducerHandle& Handle);
	FVirtualTexturePhysicalSpace* AcquirePhysicalSpace(FRHICommandListBase& RHICmdList, const FVTPhysicalSpaceDescription& InDesc);

	FVirtualTextureSpace* GetSpace(int32 ID) const { return Spaces.IsValidIndex(ID) ? Spaces[ID].Get() : nullptr; }
	FAdaptiveVirtualTexture* GetAdaptiveVirtualTexture(int32 ID) const { return AdaptiveVTs.IsValidIndex(ID) ? AdaptiveVTs[ID] : nullptr; }
	FVirtualTexturePhysicalSpace* GetPhysicalSpace(uint32 ID) const { return PhysicalSpaces.IsValidIndex(ID) ? PhysicalSpaces[ID] : nullptr; }

	void LockTile(const FVirtualTextureLocalTile& Tile);
	void UnlockTile(const FVirtualTextureLocalTile& Tile, const FVirtualTextureProducer* Producer);
	void ForceUnlockAllTiles(const FVirtualTextureProducerHandle& ProducerHandle, const FVirtualTextureProducer* Producer);

	/** Maps the feedback and starts the gather and the production of pages, as a task if the updater allows it. Sets bUpdating. */
	void LaunchUpdateTask(FRDGBuilder& GraphBuilder, FVirtualTextureUpdater* Updater);
	/** Records the time from the launch to now as the interval the render thread left the task, once per update and only for the update that drives the budget. */
	void SampleUpdateInterval(FVirtualTextureUpdater& InOutUpdater);
	/** Waits for the update task, asking it to drop the rest of its submit work early (FVirtualTextureUpdateSettings::MinSubmitAsyncEarlyOutTime). */
	void WaitForUpdateTask(FVirtualTextureUpdater& InUpdater);
	/** Evicts every unlocked page from the physical pools. */
	void FlushPhysicalCaches();

	void AllocateResources(FRDGBuilder& GraphBuilder);
	void DestroyPendingVirtualTextures(bool bForceDestroyAll);
	void ReleasePendingSpaces(bool bForceDestroyAll);

	void RequestTilesForRegionInternal(const IAllocatedVirtualTexture* AllocatedVT, const FVector2D& InScreenSpaceSize, const FVector2D& InViewportPosition, const FVector2D& InViewportSize, const FVector2D& InUV0, const FVector2D& InUV1, int32 InMipLevel);
	void RequestTilesInternal(const IAllocatedVirtualTexture* AllocatedVT, int32 InMipLevel);
	void RequestTilesInternal(const IAllocatedVirtualTexture* AllocatedVT, const FVector2D& InScreenSpaceSize, int32 InMipLevel);

	/** Collects what the update reads and writes. Valid until the next change to what is allocated. */
	UE::VirtualTextureUpdate::FUpdateContext MakeUpdateContext();

	void UpdateResidencyTracking() const;
	void GrowPhysicalPools() const;

#if WITH_EDITOR
	void RecordPageRequests(FUniquePageList const* UniquePageList, TMap<uint64, uint32>& OutPages);
#endif

	uint32	Frame;

	mutable UE::FRecursiveMutex Mutex;

	static const uint32 MaxNumTasks = 16;

	TArray<TUniquePtr<FVirtualTextureSpace>> Spaces;
	uint32 NumAllocatedSpaces = 0;

	TArray<FAdaptiveVirtualTexture*> AdaptiveVTs;

	TArray<FVirtualTexturePhysicalSpace*> PhysicalSpaces;
	FVirtualTextureProducerCollection Producers;

	struct FDeferredAllocation
	{
		FVTDeferredAllocationFunction* Function = nullptr;
		void* Baton = nullptr;
	};
	/** The callers of TryAllocateVirtualTexture that were given a fallback, to be called back by CallPendingCallbacks. Guarded by Mutex. */
	TArray<FDeferredAllocation> DeferredAllocations;
	/** The callbacks CallPendingCallbacks is calling. RemoveAllProducerDestroyedCallbacks clears the baton of the entries not called yet. Guarded by Mutex. */
	TArray<FDeferredAllocation> DispatchingDeferredAllocations;
	/** The descriptions TryAllocateVirtualTexture gave a fallback for, allocated by CallPendingCallbacks. Guarded by Mutex. */
	TSet<FAllocatedVTDescription> DeferredAllocationDescriptions;

	IAllocatedVirtualTexture* AllocateVirtualTextureInternal(FRHICommandListBase& InRHICmdList, FAllocatedVTDescription const& InDesc, FVTAllocationFallback* OutFallback);
	/** Allocates and releases each description in DeferredAllocationDescriptions, so that a request for it during the next update finds it. Called with Mutex held. */
	void AllocateDeferredDescriptions();
	/** Calls the callbacks in DeferredAllocations. Called with Mutex held. */
	void CallDeferredAllocationCallbacks();

	TArray<IAllocatedVirtualTexture*> PendingDeleteAllocatedVTs;

	TMap<FAllocatedVTDescription, FAllocatedVirtualTexture*> AllocatedVTs;
	TArray<IAllocatedVirtualTexture*> AllocatedVTsToMap;

	/** AllocatedVTs by persistent hash. */
	TMap<uint32, FPersistentVTBucket> PersistentVTMap;

	bool bUpdating = false;
	bool bFlushCaches;
	void FlushCachesFromConsole();
	FAutoConsoleCommand FlushCachesCommand;

	void DumpFromConsole();
	FAutoConsoleCommand DumpCommand;

	void ListPhysicalPoolsFromConsole();
	FAutoConsoleCommand ListPhysicalPools;

	void DumpPoolUsageFromConsole();
	FAutoConsoleCommand DumpPoolUsageCommand;

#if WITH_EDITOR
	void SaveAllocatorImagesFromConsole();
	FAutoConsoleCommand SaveAllocatorImages;
#endif

	TArray<uint32> RequestedPackedTiles;

	TArray<FVirtualTextureLocalTile> TilesToLock;
	TArray<FVirtualTextureLocalTile> TilesToLockForNextFrame;
	/** Streaming tiles waiting for their data, keyed by FVirtualTextureLocalTile::PackedValue. Only touched by the update. */
	TMap<uint64, FPendingProduceTile> PendingProduceTiles;
	FTexturePageLocks TileLocks;

	TSet<FVirtualTextureLocalTileRequest> ContinuousUpdateTilesToProduce;
	TSet<FVirtualTextureLocalTileRequest> MappedTilesToProduce; 
	TSet<FVirtualTextureLocalTileRequest> TransientCollectedTilesToProduce; 
	TArray<IVirtualTextureFinalizer*> Finalizers;

	UE::VirtualTextureUpdate::FUpdateBudgetState UpdateBudgetState;
	/** Updates in a row whose gather was cut before the first page, and whether that was reported. */
	uint32 NumUpdatesGatherCutAtStart = 0u;
	bool bReportedGatherCutAtStart = false;

#if WITH_EDITOR
	uint64 PageRequestRecordHandle;
	TMap<uint64, uint32> PageRequestRecordBuffer;
#endif
	TArray<uint32> PageRequestPlaybackBuffer;
	FIntPoint PageRequestCaptureResolution = FIntPoint::ZeroValue;

#if !UE_BUILD_SHIPPING
	void GetOnScreenMessages(FCoreDelegates::FSeverityMessageMap& OutMessages);
	FDelegateHandle OnScreenMessageDelegateHandle;
	void DrawResidencyHud(class FScreenDebugCanvas& Canvas);
	void UpdateCsvStats();
#endif
};
