// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "VirtualTextureSystem.h"
#include "VirtualTexturing.h"

#include <atomic>

/** Steps of the virtual texture update that are pure functions of plain inputs. The update itself is in VirtualTextureUpdate.cpp. */
namespace UE::VirtualTextureUpdate
{
	/** A feedback page decoded into virtual space coordinates. */
	struct FFeedbackPage
	{
		uint32 SpaceID = 0u;
		/** Level as written by the shader, which adds UE::HLSL::VirtualTextureFeedbackBias. Values below the bias ask an adaptive virtual texture for more resolution. */
		uint32 vLevelPlusFixedOffset = 0u;
		uint32 vLevel = 0u;
		/** Page coordinates relative to level 0. */
		uint32 vPageX = 0u;
		uint32 vPageY = 0u;
		/** Morton code of the page coordinates. */
		uint32 vAddress = 0u;
	};

	/** Decodes a page written by the shader, see TextureLoadVirtualPageTableInternal in VirtualTextureCommon.ush. */
	FFeedbackPage DecodeFeedbackPage(uint32 InPageEncoded);

	struct FProducerPageInputs
	{
		/** The requested page in the space of the allocated virtual texture, from FFeedbackPage. */
		uint32 vLevel = 0u;
		uint32 vPageX = 0u;
		uint32 vPageY = 0u;
		/** Origin of the allocated virtual texture in its space. */
		uint32 AllocatedPageX = 0u;
		uint32 AllocatedPageY = 0u;
		/** Mips of the full adaptive virtual texture that the current allocation leaves out. */
		uint32 AllocatedAdaptiveBias = 0u;
		/** Mips by which this producer is smaller than the largest producer of the allocated virtual texture. */
		uint32 ProducerMipBias = 0u;
	};

	/** The producer tile that serves a requested page. */
	struct FProducerPage
	{
		/** Level and Morton address of the tile within the producer. */
		uint32 Local_vLevel = 0u;
		uint32 Local_vAddress = 0u;
		/** Level of the tile in the space of the full sized allocated virtual texture, before any adaptive bias. */
		uint32 Mapping_vLevel = 0u;
	};

	/** Finds the producer tile for a requested page. A producer smaller than the allocated virtual texture serves several of the finer levels from its level 0. */
	FProducerPage ResolveProducerPage(FProducerPageInputs const& InInputs);

	/** Moves the tile up by the mips that the producer reports as missing for it, see IVirtualTexture::GetLocalMipBias. */
	void ApplyLocalMipBias(FProducerPage& InOutPage, uint32 InLocalMipBias, uint32 InDimensions);

	/** Counts from one gather, added to the stats by the caller. */
	struct FGatherRequestsStats
	{
		uint32 NumRequestsPages = 0u;
		uint32 NumResidentPages = 0u;
		uint32 NumNonResidentPages = 0u;
		uint32 NumPrefetchPages = 0u;
		/** Pages gathered after the deadline for new requests: only their resident layers are touched, they are not mapped or loaded. */
		uint32 NumPagesCut = 0u;
		/** The deadline for new requests had passed before the first page, so the gather requested no new streaming. */
		bool bCutAtFirstPage = false;
	};

	/** What happens to a load request this frame. */
	enum class ELoadRequestAction : uint8
	{
		/** Allocate physical pages and produce the data. */
		Produce,
		/** As Produce, for data that is still being generated. The caller waits for it to finish. */
		ProduceAndWait,
		/** The data is still being generated. The request is made again in a later frame. */
		Pending,
		/** The data is ready, but the frame has produced its limit of pages. */
		Throttled,
		/** The producer is at capacity and could not start the request. */
		Saturated,
		/** The producer will never have data for the request. */
		Invalid,
	};

	/**
	 * Decides what to do with a load request from the status that its producer returned.
	 * A forced request is produced this frame whatever it costs, which is used for locked tiles and for synchronous production.
	 */
	ELoadRequestAction ResolveLoadRequestAction(EVTRequestPageStatus InStatus, bool bInForceProduce, bool bInPageLimitReached);

	/** Counts from producing the pages of one request list, added to the stats by the caller. */
	struct FSubmitRequestsStats
	{
		uint32 NumStacksProduced = 0u;
		/** Physical pages allocated. Includes pages that were given back because another group of the same request could not allocate. */
		uint32 NumPagesProduced = 0u;
		uint32 NumPagesPending = 0u;
		uint32 NumPagesThrottled = 0u;
		uint32 NumPagesSaturated = 0u;
		uint32 NumPagesInvalid = 0u;
		uint32 NumPagesFailAllocate = 0u;
		uint32 NumPagesDeadlineSkipped = 0u;
		/** Time spent asking producers for new streaming tiles that could wait for a later frame. The rest of the Submit is essential, see FUpdateBudgetState. */
		uint64 DeferrableCycles = 0u;
		float EssentialSeconds = 0.0f;
	};

	/** When submit stops taking requests that can wait for a later frame. Times are FPlatformTime::Seconds values, 0 for none. */
	struct FSubmitDeadline
	{
		/** Requests are skipped after this time. */
		double EndSeconds = 0.0;
		/** Requests are skipped after this time once EarlyOutRequested is set, which the render thread does when it starts to wait. */
		double EarlyOutSeconds = 0.0;
		std::atomic<bool> const* EarlyOutRequested = nullptr;
		/** Only streaming requests are skipped. Generated pages are limited by their count instead. */
		bool bStreamingOnly = false;
	};

	/**
	 * The parts of the virtual texture system that the update reads and writes, see FVirtualTextureSystem::MakeUpdateContext.
	 * It holds views of the system's arrays, so it is only valid until the next change to what is allocated.
	 */
	struct FUpdateContext
	{
		/** Passed on to the page pools and adaptive virtual textures. Called directly only to record feedback and to map new allocated virtual textures. */
		FVirtualTextureSystem* System = nullptr;
		uint32 Frame = 0u;

		// What is allocated. Read, and written through the page pools, the page maps and the producers' sampling history.
		TConstArrayView<TUniquePtr<FVirtualTextureSpace>> Spaces;
		TConstArrayView<FAdaptiveVirtualTexture*> AdaptiveVTs;
		TConstArrayView<FVirtualTexturePhysicalSpace*> PhysicalSpaces;
		FVirtualTextureProducerCollection* Producers = nullptr;
		TMap<uint32, FVirtualTextureSystem::FPersistentVTBucket> const* PersistentVTMap = nullptr;
		TArray<IAllocatedVirtualTexture*> const* AllocatedVTsToMap = nullptr;
		FTexturePageLocks const* TileLocks = nullptr;

		// Work that is waiting for the update, which takes it.
		TArray<uint32>* RequestedPackedTiles = nullptr;
		TArray<FVirtualTextureLocalTile>* TilesToLock = nullptr;
		TSet<FVirtualTextureLocalTileRequest>* MappedTilesToProduce = nullptr;
		/** Scratch sets of the continuous updates, owned by the system so that they keep their allocation from one update to the next. */
		TSet<FVirtualTextureLocalTileRequest>* ContinuousUpdateTilesToProduce = nullptr;
		TSet<FVirtualTextureLocalTileRequest>* TransientCollectedTilesToProduce = nullptr;
		TArray<uint32>* PageRequestPlaybackBuffer = nullptr;
		FIntPoint* PageRequestCaptureResolution = nullptr;

		// Work that the update leaves for later.
		/** Locked tiles that could not be loaded, to try again next frame. */
		TArray<FVirtualTextureLocalTile>* TilesToLockForNextFrame = nullptr;
		/** Streaming load requests that came back pending, to produce once ready. */
		TMap<uint64, FVirtualTextureSystem::FPendingProduceTile>* PendingProduceTiles = nullptr;
		/** Finalizers of the producers that produced pages, to run in FVirtualTextureSystem::FinalizeRequests. */
		TArray<IVirtualTextureFinalizer*>* Finalizers = nullptr;
		/** Cross frame budget state, written by the update of the main view family. */
		FUpdateBudgetState* BudgetState = nullptr;
	};

	/** First part of an update, which can run on a task: gathers the requests from GPU feedback and those waiting since the last update, and produces their pages. */
	void GatherAndSubmitFeedbackRequests(FUpdateContext const& InContext, FRHICommandList& InRHICmdList, FVirtualTextureUpdater& InUpdater);

	/** Second part of an update, on the render thread: gathers the requests made while the first part ran, and produces their pages and the continuous updates. */
	void GatherAndSubmitFrameRequests(FUpdateContext const& InContext, FRHICommandList& InRHICmdList, FVirtualTextureUpdater& InUpdater);

	/** Gathers the requests for a list of packed tiles, and for the locked tiles that are waiting. For loading tiles outside of an update. */
	void GatherTileRequests(
		FUpdateContext const& InContext, 
		FConcurrentLinearBulkObjectAllocator& InAllocator, 
		FVirtualTextureUpdateSettings const& InSettings, 
		TConstArrayView<uint32> InPackedTiles, 
		FUniqueRequestList* InOutRequestList);

	/** Allocates physical pages for the load requests, has the producers fill them, and maps the pages. */
	FSubmitRequestsStats SubmitRequests(
		FUpdateContext const& InContext,
		FRHICommandList& InRHICmdList,
		ERHIFeatureLevel::Type InFeatureLevel,
		FConcurrentLinearBulkObjectAllocator& InAllocator,
		FVirtualTextureUpdateSettings const& InSettings,
		FUniqueRequestList const& InRequestList,
		FSubmitDeadline const& InDeadline);
}
