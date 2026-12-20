// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VirtualTextureUpdate.h"

#include "AllocatedVirtualTexture.h"
#include "Async/TaskGraphInterfaces.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "RHICommandList.h"
#include "Stats/Stats.h"
#include "VirtualTextureDefinitions.h"
#include "VirtualTextureEnum.h"
#include "VirtualTextureSystem.h"
#include "VirtualTexturing.h"
#include "VT/AdaptiveVirtualTexture.h"
#include "VT/TexturePagePool.h"
#include "VT/UniquePageList.h"
#include "VT/UniqueRequestList.h"
#include "VT/VirtualTextureFeedback.h"
#include "VT/VirtualTexturePhysicalSpace.h"
#include "VT/VirtualTextureProducer.h"
#include "VT/VirtualTextureScalability.h"
#include "VT/VirtualTextureSpace.h"

// Kept as stats for stat VirtualTexturing on screen. The rest are Unreal Insights counters below.
DECLARE_DWORD_COUNTER_STAT(TEXT("Num page visible"), STAT_NumPageVisible, STATGROUP_VirtualTexturing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Num page visible resident"), STAT_NumPageVisibleResident, STATGROUP_VirtualTexturing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Num page produced"), STAT_NumPagesProduced, STATGROUP_VirtualTexturing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Num page throttled"), STAT_NumPagesThrottled, STATGROUP_VirtualTexturing);
DECLARE_DWORD_COUNTER_STAT(TEXT("Num page saturated"), STAT_NumPagesSaturated, STATGROUP_VirtualTexturing);

TRACE_DECLARE_INT_COUNTER(VTGatherPagesCut, TEXT("VirtualTexturing/Gather/PagesCut"));
// Set by each gather and each submit: an update can gather and submit twice, each call is one sample.
TRACE_DECLARE_INT_COUNTER(VTGatherPagesNotResident, TEXT("VirtualTexturing/Gather/PagesNotResident"));
TRACE_DECLARE_INT_COUNTER(VTGatherPagesPrefetch, TEXT("VirtualTexturing/Gather/PagesPrefetch"));
TRACE_DECLARE_INT_COUNTER(VTSubmitStacksRequested, TEXT("VirtualTexturing/Submit/StacksRequested"));
TRACE_DECLARE_INT_COUNTER(VTSubmitStacksProduced, TEXT("VirtualTexturing/Submit/StacksProduced"));
TRACE_DECLARE_INT_COUNTER(VTSubmitPagesPending, TEXT("VirtualTexturing/Submit/PagesPending"));
TRACE_DECLARE_INT_COUNTER(VTSubmitPagesInvalid, TEXT("VirtualTexturing/Submit/PagesInvalid"));
TRACE_DECLARE_INT_COUNTER(VTSubmitPagesFailAllocate, TEXT("VirtualTexturing/Submit/PagesFailAllocate"));
TRACE_DECLARE_INT_COUNTER(VTSubmitMappedPageUpdates, TEXT("VirtualTexturing/Submit/MappedPageUpdates"));
TRACE_DECLARE_INT_COUNTER(VTSubmitContinuousPageUpdates, TEXT("VirtualTexturing/Submit/ContinuousPageUpdates"));
TRACE_DECLARE_INT_COUNTER(VTPendingProduceTiles, TEXT("VirtualTexturing/PendingProduce/Tiles"));
TRACE_DECLARE_INT_COUNTER(VTPendingProduceAdded, TEXT("VirtualTexturing/PendingProduce/Added"));
TRACE_DECLARE_INT_COUNTER(VTPendingProduceDropped, TEXT("VirtualTexturing/PendingProduce/Dropped"));
TRACE_DECLARE_INT_COUNTER(VTContinuousUpdatesUsed, TEXT("VirtualTexturing/Submit/ContinuousUpdatesUsed"));
TRACE_DECLARE_INT_COUNTER(VTGeneratedPagesBudget, TEXT("VirtualTexturing/Submit/GeneratedPagesBudget"));
TRACE_DECLARE_INT_COUNTER(VTGeneratedPagesUsed, TEXT("VirtualTexturing/Submit/GeneratedPagesUsed"));
TRACE_DECLARE_INT_COUNTER(VTSubmitDeadlineSkipped, TEXT("VirtualTexturing/Submit/DeadlineSkipped"));
TRACE_DECLARE_FLOAT_COUNTER(VTSubmitReserveMs, TEXT("VirtualTexturing/Submit/ReserveMs"));
TRACE_DECLARE_FLOAT_COUNTER(VTSubmitEssentialMs, TEXT("VirtualTexturing/Submit/EssentialMs"));

/**
 * Pending tiles older than this are forgotten. It must stay below the transcode cache's retire age (r.VT.TranscodeRetireAge, 60): a tile still listed
 * after its task was retired would be asked for again and start a new transcode instead of producing the finished one.
 */
static constexpr uint32 PendingProduceMaxAge = 50u;
/** Request count of a pending tile, so that it sorts ahead of every new streaming request and behind the locked tiles. */
static constexpr uint16 PendingProduceRequestCount = MAX_uint16 - 1u;

static TAutoConsoleVariable<float> CVarVTPlaybackMipBias(
	TEXT("r.VT.PlaybackMipBias"),
	0,
	TEXT("Mip bias to apply during playback of recorded feedback requests.\n")
	TEXT("This is in addition to the automatic bias applied for the difference between capture and playback resolutions."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarVTSortTileRequestsByPriority(
	TEXT("r.VT.SortTileRequestsByPriority"),
	1,
	TEXT("Sorts the list of tile requests by priority before submitting. This allows priority requests to get processed before others in case of throttling"),
	ECVF_RenderThreadSafe
);

struct FFeedbackAnalysisParameters
{
	const FUintPoint* FeedbackBuffer = nullptr;
	FUniquePageList* UniquePageList = nullptr;
	uint32 FeedbackSize = 0u;
};

struct FAddRequestedTilesParameters
{
	uint32 ViewLevelBias = 0u;
	const uint32* RequestBuffer = nullptr;
	uint32 NumRequests = 0u;
	FUniquePageList* UniquePageList = nullptr;
};

namespace UE::VirtualTextureUpdate
{

FFeedbackPage DecodeFeedbackPage(uint32 InPageEncoded)
{
	FFeedbackPage Page;
	Page.SpaceID = InPageEncoded >> 28;
	Page.vLevelPlusFixedOffset = (InPageEncoded >> 24) & 0x0f;
	Page.vLevel = FMath::Max<uint32>(Page.vLevelPlusFixedOffset, UE::HLSL::VirtualTextureFeedbackBias) - UE::HLSL::VirtualTextureFeedbackBias;

	// The page coordinates from the shader are relative to vLevel, shift them up to be relative to level 0.
	Page.vPageX = (InPageEncoded & 0xfff) << Page.vLevel;
	Page.vPageY = ((InPageEncoded >> 12) & 0xfff) << Page.vLevel;
	Page.vAddress = FMath::MortonCode2(Page.vPageX) | (FMath::MortonCode2(Page.vPageY) << 1);
	return Page;
}

FProducerPage ResolveProducerPage(FProducerPageInputs const& InInputs)
{
	FProducerPage Page;

	// Adjust from adaptive space to producer space.
	const uint32 vLevel_Producer = InInputs.vLevel + InInputs.AllocatedAdaptiveBias;
	Page.Mapping_vLevel = FMath::Max(vLevel_Producer, InInputs.ProducerMipBias);

	// Subtracting ProducerMipBias matches the more detailed mips of lower resolution producers with the less detailed mips of higher resolution producers.
	Page.Local_vLevel = Page.Mapping_vLevel - InInputs.ProducerMipBias;

	// The X/Y coordinates are still resolved in the adaptive space.
	const uint32 Mapping_AllocLevel = Page.Mapping_vLevel - InInputs.AllocatedAdaptiveBias;
	const uint32 Local_vPageX = (InInputs.vPageX - InInputs.AllocatedPageX) >> Mapping_AllocLevel;
	const uint32 Local_vPageY = (InInputs.vPageY - InInputs.AllocatedPageY) >> Mapping_AllocLevel;
	Page.Local_vAddress = FMath::MortonCode2(Local_vPageX) | (FMath::MortonCode2(Local_vPageY) << 1);
	return Page;
}

void ApplyLocalMipBias(FProducerPage& InOutPage, uint32 InLocalMipBias, uint32 InDimensions)
{
	InOutPage.Local_vLevel += InLocalMipBias;
	InOutPage.Mapping_vLevel += InLocalMipBias;
	InOutPage.Local_vAddress >>= (InLocalMipBias * InDimensions);
}

ELoadRequestAction ResolveLoadRequestAction(EVTRequestPageStatus InStatus, bool bInForceProduce, bool bInPageLimitReached)
{
	switch (InStatus)
	{
	case EVTRequestPageStatus::Invalid:
		return ELoadRequestAction::Invalid;
	case EVTRequestPageStatus::Saturated:
		return ELoadRequestAction::Saturated;
	case EVTRequestPageStatus::Pending:
		// Producing pending data blocks until it is ready, which is only acceptable for a forced request.
		return bInForceProduce ? ELoadRequestAction::ProduceAndWait : ELoadRequestAction::Pending;
	default:
		break;
	}

	if (!bInForceProduce && bInPageLimitReached)
	{
		return ELoadRequestAction::Throttled;
	}
	return ELoadRequestAction::Produce;
}

/**
 * Everything that gathering requests from a page list reads and writes.
 * The gather runs on a task without a lock, so nothing else may write to the read set while it runs.
 */
struct FGatherRequestsInputs
{
	// Read only.
	TConstArrayView<TUniquePtr<FVirtualTextureSpace>> Spaces;
	TConstArrayView<FAdaptiveVirtualTexture*> AdaptiveVTs;
	FUniquePageList const* UniquePageList = nullptr;
	uint32 Frame = 0u;
	/** Frame that the page list was generated in. Requests for virtual textures allocated after it are dropped. */
	uint32 FrameRequested = 0u;
	bool bForceContinuousUpdate = false;
	bool bEnableLoadRequests = false;
	/** Seconds after which the gather stops taking new pages, 0 for no limit. */
	float TimeBudget = 0.0f;
	double LoadRequestEndSeconds = 0.0;

	// Read, and written to mark pages as used this frame (page pool usage order, producer sampling history).
	TConstArrayView<FVirtualTexturePhysicalSpace*> PhysicalSpaces;
	FVirtualTextureProducerCollection* Producers = nullptr;

	// Written.
	FUniqueRequestList* RequestList = nullptr;
};

/** A requested page that has page table layers which are not mapped. */
struct FPageToLoad
{
	FFeedbackPage Page;
	/** Number of times the page was requested, used as the load priority. */
	uint32 PageCount = 0u;
	FVirtualTextureSpace const* Space = nullptr;
	FAllocatedVirtualTexture const* AllocatedVT = nullptr;
	uint32 PageTableLayers[VIRTUALTEXTURE_SPACE_MAXLAYERS] = { 0 };
	uint32 NumPageTableLayers = 0u;
};

/** One producer of the allocated virtual texture, and its tile for the requested page. */
struct FProducerToLoad
{
	uint32 ProducerIndex = 0u;
	FVirtualTextureProducerHandle Handle;
	FVirtualTextureProducer const* Producer = nullptr;
	uint32 MipBias = 0u;
	FProducerPage Page;
};

/** Physical groups to prefetch at each producer level above the requested one. */
struct FPrefetchLevels
{
	uint8 GroupMaskForLevel[16] = { 0u };
	uint32 MaxLocal_vLevel = 0u;
};

/** Marks a resident page as used this frame, so that it is not evicted. */
static void AddPageUpdate(FGatherRequestsInputs const& InInputs, uint32 InPhysicalSpaceID, uint16 InpAddress, uint8 InvLevelPlusFixedOffset)
{
	FTexturePagePool& RESTRICT PagePool = InInputs.PhysicalSpaces[InPhysicalSpaceID]->GetPagePool();
	PagePool.UpdateUsage(InInputs.Frame, InpAddress);

	const int8 vMagOffset = FMath::Min<int8>(0, static_cast<int8>(InvLevelPlusFixedOffset) - UE::HLSL::VirtualTextureFeedbackBias);
	const int8 vLevelMag = FMath::Max(0, PagePool.GetLocalLevelForAddress(InpAddress) + vMagOffset);

	InInputs.Producers->UpdateSamplingHistory(PagePool.GetPackedProducerHandleForAddress(InpAddress), vLevelMag, InInputs.Frame);
}

/** Passes feedback for an adaptive virtual texture on to it. Returns false if the page won't exist until the adaptive virtual texture is reallocated. */
static bool QueueAdaptiveAllocationRequest(FGatherRequestsInputs const& InInputs, FFeedbackPage const& InPage)
{
	FAdaptiveVirtualTexture const* AdaptiveVT = InInputs.AdaptiveVTs.IsValidIndex(InPage.SpaceID) ? InInputs.AdaptiveVTs[InPage.SpaceID] : nullptr;
	if (AdaptiveVT == nullptr || InPage.vLevelPlusFixedOffset > UE::HLSL::VirtualTextureFeedbackBias)
	{
		return true;
	}

	// If vLevelPlusFixedOffset <  VirtualTextureFeedbackBias this is a request for higher resolution adaptive VT.
	// If vLevelPlusFixedOffset == VirtualTextureFeedbackBias then this indicates the current resolution is correct, and so we mark to keep residency.
	// (In future we could consider 2, or even higher, as being enough to keep current residency to reduce adaptive reallocation).
	const uint32 AdaptiveAllocationRequest = AdaptiveVT->GetPackedAllocationRequest(InPage.vAddress, InPage.vLevelPlusFixedOffset, InInputs.Frame);
	if (AdaptiveAllocationRequest != 0)
	{
		InInputs.RequestList->AddAdaptiveAllocationRequest(AdaptiveAllocationRequest);
	}

	return InPage.vLevelPlusFixedOffset == UE::HLSL::VirtualTextureFeedbackBias;
}

/** Marks the page table layers that already have the page mapped as used, and collects the others in InOutPageToLoad. */
static void GatherResidentLayers(FGatherRequestsInputs const& InInputs, FPageToLoad& InOutPageToLoad, FGatherRequestsStats& InOutStats)
{
	FFeedbackPage const& Page = InOutPageToLoad.Page;
	FVirtualTextureSpace const* RESTRICT Space = InOutPageToLoad.Space;
	const FTexturePage VirtualPage(Page.vLevel, Page.vAddress);

	for (uint32 PageTableLayerIndex = 0u; PageTableLayerIndex < Space->GetNumPageTableLayers(); ++PageTableLayerIndex)
	{
		++InOutStats.NumRequestsPages;
		const FPhysicalSpaceIDAndAddress PhysicalSpaceIDAndAddress = Space->GetPageMapForPageTableLayer(PageTableLayerIndex).FindPagePhysicalSpaceIDAndAddress(VirtualPage);
		if (PhysicalSpaceIDAndAddress.Packed == ~0u)
		{
			InOutPageToLoad.PageTableLayers[InOutPageToLoad.NumPageTableLayers++] = PageTableLayerIndex;
			continue;
		}

		checkSlow(PhysicalSpaceIDAndAddress.pAddress < InInputs.PhysicalSpaces[PhysicalSpaceIDAndAddress.PhysicalSpaceID]->GetNumTiles());

		AddPageUpdate(InInputs, PhysicalSpaceIDAndAddress.PhysicalSpaceID, PhysicalSpaceIDAndAddress.pAddress, Page.vLevelPlusFixedOffset);

		// With continuous update the page can be produced again if there is spare upload bandwidth.
		if (InInputs.bForceContinuousUpdate || Space->GetDescription().bContinuousUpdate)
		{
			FTexturePagePool& RESTRICT PagePool = InInputs.PhysicalSpaces[PhysicalSpaceIDAndAddress.PhysicalSpaceID]->GetPagePool();
			const FVirtualTextureLocalTile LocalTile = PagePool.GetLocalTileFromPhysicalAddress(PhysicalSpaceIDAndAddress.pAddress);
			//todo[vt]: the FVirtualTextureLocalTileRequest produced here doesn't have a ProducerPriority set. Technically it would be possible to retrieve it from the producer
			// for correctness, but this would require extra indirection so need to profile first
			InInputs.RequestList->AddContinuousUpdateRequest(FVirtualTextureLocalTileRequest(LocalTile, EVTProducerPriority::Normal, EVTInvalidatePriority::Normal));
		}

		++InOutStats.NumResidentPages;
	}
}

/** Finds the allocated virtual texture that owns the page. Returns null if it has none, or if pages can't be mapped for it yet. */
static FAllocatedVirtualTexture const* FindRequestableAllocatedVT(FGatherRequestsInputs const& InInputs, FVirtualTextureSpace const& InSpace, FFeedbackPage const& InPage)
{
	FAllocatedVirtualTexture const* AllocatedVT = InSpace.GetAllocator().Find(InPage.vAddress);
	if (AllocatedVT == nullptr)
	{
		UE_LOGF(LogVirtualTexturing, Verbose, "Space %i, vAddr %i@%i is not allocated to any AllocatedVT but was still requested.", InPage.SpaceID, InPage.vAddress, InPage.vLevel);
		return nullptr;
	}

	if (AllocatedVT->GetFrameAllocated() > InInputs.FrameRequested)
	{
		// The feedback is from before the allocation, so it was for whatever had the address before.
		return nullptr;
	}

	if (AllocatedVT->IsWaitingToMap())
	{
		// Locked pages are mapped before any others.
		return nullptr;
	}

	return AllocatedVT;
}

/** Builds the mask of physical groups to load for each unique producer, from the page table layers to load. */
static void BuildProducerGroupMasks(FPageToLoad const& InPageToLoad, uint8 OutProducerGroupMasks[VIRTUALTEXTURE_SPACE_MAXLAYERS])
{
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;
	for (uint32 LoadLayerIndex = 0u; LoadLayerIndex < InPageToLoad.NumPageTableLayers; ++LoadLayerIndex)
	{
		const uint32 PageTableLayerIndex = InPageToLoad.PageTableLayers[LoadLayerIndex];
		const uint32 ProducerIndex = AllocatedVT->GetProducerIndexForPageTableLayer(PageTableLayerIndex);
		check(ProducerIndex < AllocatedVT->GetNumUniqueProducers());

		const uint32 ProducerPhysicalGroupIndex = AllocatedVT->GetProducerPhysicalGroupIndexForPageTableLayer(PageTableLayerIndex);
		OutProducerGroupMasks[ProducerIndex] |= 1 << ProducerPhysicalGroupIndex;
	}
}

/** Queues requests to map a resident producer tile at a page, for each page table layer to load that reads the group and does not have it mapped already. */
static void AddDirectMappingRequests(
	FGatherRequestsInputs const& InInputs,
	FPageToLoad const& InPageToLoad,
	FProducerToLoad const& InProducerToLoad,
	uint32 InProducerGroupIndex,
	FVirtualTexturePhysicalSpace const* InPhysicalSpace,
	uint32 InResident_pAddress,
	uint32 InResident_vLevel,
	uint32 InResidentMapping_vLevel)
{
	FVirtualTextureSpace const* RESTRICT Space = InPageToLoad.Space;
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;
	const uint32 MaxLevel = AllocatedVT->GetMaxLevel();

	ensure(InResident_vLevel <= MaxLevel);
	const uint32 Resident_vAddress = InPageToLoad.Page.vAddress & (0xffffffff << (InResident_vLevel * AllocatedVT->GetDimensions()));

	const FPhysicalSpaceIDAndAddress PhysicalSpaceIDAndAddress(InPhysicalSpace->GetID(), InResident_pAddress);
	uint32 NumMappedPages = 0u;
	for (uint32 LoadLayerIndex = 0u; LoadLayerIndex < InPageToLoad.NumPageTableLayers; ++LoadLayerIndex)
	{
		const uint32 PageTableLayerIndex = InPageToLoad.PageTableLayers[LoadLayerIndex];
		if (AllocatedVT->GetProducerPhysicalGroupIndexForPageTableLayer(PageTableLayerIndex) != InProducerGroupIndex ||
			AllocatedVT->GetProducerIndexForPageTableLayer(PageTableLayerIndex) != InProducerToLoad.ProducerIndex)
		{
			continue;
		}

		// if we found a lower resolution tile than was requested, it may have already been mapped, check for that first
		FTexturePageMap const& PageMap = Space->GetPageMapForPageTableLayer(PageTableLayerIndex);
		const FPhysicalSpaceIDAndAddress PrevPhysicalSpaceIDAndAddress = PageMap.FindPagePhysicalSpaceIDAndAddress(InResident_vLevel, Resident_vAddress);

		// either it wasn't mapped, or it's mapped to the current physical address...
		// otherwise that means that the same local tile is mapped to two separate physical addresses, which is an error
		ensure(PrevPhysicalSpaceIDAndAddress.Packed == ~0u || PrevPhysicalSpaceIDAndAddress.Packed == 0u || PrevPhysicalSpaceIDAndAddress == PhysicalSpaceIDAndAddress);

		if (PrevPhysicalSpaceIDAndAddress.Packed == ~0u)
		{
			// map the page now if it wasn't already mapped
			InInputs.RequestList->AddDirectMappingRequest(Space->GetID(), InPhysicalSpace->GetID(), PageTableLayerIndex, MaxLevel, Resident_vAddress, InResident_vLevel, InResidentMapping_vLevel, InResident_pAddress);
		}
		++NumMappedPages;
	}
	check(NumMappedPages > 0u);
}

/**
 * Called for a group whose requested tile is not resident. Decides whether to first load a tile a little finer than the nearest resident one.
 * This loads more data in total, but the coarser tile arrives much sooner than the requested one, which makes popping less noticeable.
 */
static void AddPrefetchLevel(
	FPageToLoad const& InPageToLoad,
	FProducerToLoad const& InProducerToLoad,
	uint32 InProducerGroupIndex,
	uint32 InResidentLocal_vLevel,
	FPrefetchLevels& InOutPrefetchLevels,
	FGatherRequestsStats& InOutStats)
{
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;

	uint32 PrefetchLocal_vLevel = InResidentLocal_vLevel - FMath::Min(2u, InResidentLocal_vLevel);
	// Take adaptive bias into account when capping to MaxLevel.
	PrefetchLocal_vLevel = FMath::Min<uint32>(PrefetchLocal_vLevel, AllocatedVT->GetMaxLevel() + AllocatedVT->GetAllocatedAdaptiveBias() - InProducerToLoad.MipBias);
	if (PrefetchLocal_vLevel > InProducerToLoad.Page.Local_vLevel)
	{
		InOutPrefetchLevels.GroupMaskForLevel[PrefetchLocal_vLevel] |= (1u << InProducerGroupIndex);
		InOutPrefetchLevels.MaxLocal_vLevel = FMath::Max(InOutPrefetchLevels.MaxLocal_vLevel, PrefetchLocal_vLevel);
		++InOutStats.NumPrefetchPages;
	}
	++InOutStats.NumNonResidentPages;
}

/**
 * For each physical group to load, maps the nearest resident tile of the producer so that there is something to sample, and decides whether to prefetch a level between that tile and the requested one.
 * Returns the groups that still need the requested level loaded.
 */
static uint8 MapNearestResidentPages(FGatherRequestsInputs const& InInputs, FPageToLoad const& InPageToLoad, FProducerToLoad const& InProducerToLoad, uint8 InGroupMaskToLoad, FPrefetchLevels& OutPrefetchLevels, FGatherRequestsStats& InOutStats)
{
	FFeedbackPage const& Page = InPageToLoad.Page;
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;
	FVirtualTextureProducer const* RESTRICT Producer = InProducerToLoad.Producer;

	const uint32 ProducerMaxLevel = Producer->GetMaxLevel();
	const uint32 Local_vLevel = InProducerToLoad.Page.Local_vLevel;

	uint8 GroupMaskToLoad = InGroupMaskToLoad;
	OutPrefetchLevels.MaxLocal_vLevel = Local_vLevel;

	for (uint32 ProducerGroupIndex = 0u; ProducerGroupIndex < Producer->GetNumPhysicalGroups(); ++ProducerGroupIndex)
	{
		if ((InGroupMaskToLoad & (1u << ProducerGroupIndex)) == 0u)
		{
			continue;
		}

		FVirtualTexturePhysicalSpace const* RESTRICT PhysicalSpace = Producer->GetPhysicalSpaceForPhysicalGroup(ProducerGroupIndex);
		FTexturePagePool const& RESTRICT PagePool = PhysicalSpace->GetPagePool();

		// Find the highest resolution tile that's currently loaded
		const uint32 Resident_pAddress = PagePool.FindNearestPageAddress(InProducerToLoad.Handle, ProducerGroupIndex, InProducerToLoad.Page.Local_vAddress, Local_vLevel, ProducerMaxLevel);
		if (Resident_pAddress == ~0u)
		{
			// Nothing is resident, so prefetch as if the coarsest level was.
			AddPrefetchLevel(InPageToLoad, InProducerToLoad, ProducerGroupIndex, ProducerMaxLevel, OutPrefetchLevels, InOutStats);
			continue;
		}

		const uint32 ResidentLocal_vLevel = PagePool.GetLocalLevelForAddress(Resident_pAddress);
		check(ResidentLocal_vLevel >= Local_vLevel);
		const bool bRequestedPageIsResident = ResidentLocal_vLevel == Local_vLevel;

		// ResidentMapping_vLevel is in full producer space.
		// For new adaptive virtual textures we need to adjust to the allocated virtual texture space to handle page map operations.
		const uint32 ResidentMapping_vLevel = ResidentLocal_vLevel + InProducerToLoad.MipBias;
		uint32 Resident_vLevel = FMath::Clamp((int32)ResidentMapping_vLevel - (int32)AllocatedVT->GetAllocatedAdaptiveBias(), 0, (int32)AllocatedVT->GetMaxLevel());
		if (bRequestedPageIsResident)
		{
			// We can map the already resident page at the original requested vLevel
			// This may be different from Resident_vLevel when various biases are involved
			// Without this, we'll never see anything mapped to the original requested level
			Resident_vLevel = Page.vLevel;
		}

		AddPageUpdate(InInputs, PhysicalSpace->GetID(), Resident_pAddress, Page.vLevelPlusFixedOffset);
		AddDirectMappingRequests(InInputs, InPageToLoad, InProducerToLoad, ProducerGroupIndex, PhysicalSpace, Resident_pAddress, Resident_vLevel, ResidentMapping_vLevel);

		if (bRequestedPageIsResident)
		{
			// The page at the requested level is resident, so there is nothing left to load for this group.
			GroupMaskToLoad &= ~(1u << ProducerGroupIndex);
			++InOutStats.NumResidentPages;
			continue;
		}

		AddPrefetchLevel(InPageToLoad, InProducerToLoad, ProducerGroupIndex, ResidentLocal_vLevel, OutPrefetchLevels, InOutStats);
	}

	return GroupMaskToLoad;
}

/** Adds a load request for a producer tile, and requests to map it at the given page once loaded, for each page table layer to load that reads one of the groups. */
static void AddLoadAndMappingRequests(
	FGatherRequestsInputs const& InInputs,
	FPageToLoad const& InPageToLoad,
	FProducerToLoad const& InProducerToLoad,
	uint32 InLocal_vAddress,
	uint32 InLocal_vLevel,
	uint8 InGroupMask,
	uint32 InMapped_vAddress,
	uint32 InMapped_vLevel,
	uint32 InMapping_vLevel)
{
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;
	FVirtualTextureProducer const* RESTRICT Producer = InProducerToLoad.Producer;

	const bool bStreamingRequest = Producer->GetVirtualTexture()->IsPageStreamed(InLocal_vLevel, InLocal_vAddress);
	const FVirtualTextureLocalTile Tile(InProducerToLoad.Handle, InLocal_vAddress, InLocal_vLevel);
	const uint16 LoadRequestIndex = InInputs.RequestList->AddLoadRequest(
		FVirtualTextureLocalTileRequest(Tile, Producer->GetDescription().Priority, EVTInvalidatePriority::Normal),
		InGroupMask, InPageToLoad.PageCount, bStreamingRequest);
	if (LoadRequestIndex == 0xffff)
	{
		return;
	}

	for (uint32 LoadLayerIndex = 0u; LoadLayerIndex < InPageToLoad.NumPageTableLayers; ++LoadLayerIndex)
	{
		const uint32 LayerIndex = InPageToLoad.PageTableLayers[LoadLayerIndex];
		if (AllocatedVT->GetProducerIndexForPageTableLayer(LayerIndex) != InProducerToLoad.ProducerIndex)
		{
			continue;
		}

		const uint32 ProducerPhysicalGroupIndex = AllocatedVT->GetProducerPhysicalGroupIndexForPageTableLayer(LayerIndex);
		if (InGroupMask & (1u << ProducerPhysicalGroupIndex))
		{
			InInputs.RequestList->AddMappingRequest(
				LoadRequestIndex, ProducerPhysicalGroupIndex, InPageToLoad.Page.SpaceID, LayerIndex, AllocatedVT->GetMaxLevel(),
				InMapped_vAddress, InMapped_vLevel, InMapping_vLevel);
		}
	}
}

/** Requests the levels chosen for prefetch. */
static void GatherPrefetchRequests(FGatherRequestsInputs const& InInputs, FPageToLoad const& InPageToLoad, FProducerToLoad const& InProducerToLoad, FPrefetchLevels const& InPrefetchLevels, FGatherRequestsStats& InOutStats)
{
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;
	FVirtualTextureProducer const* RESTRICT Producer = InProducerToLoad.Producer;

	const uint32 vDimensions = AllocatedVT->GetDimensions();
	const uint32 Local_vLevel = InProducerToLoad.Page.Local_vLevel;

	for (uint32 PrefetchLocal_vLevel = Local_vLevel + 1u; PrefetchLocal_vLevel <= InPrefetchLevels.MaxLocal_vLevel; ++PrefetchLocal_vLevel)
	{
		uint32 GroupMaskToPrefetch = InPrefetchLevels.GroupMaskForLevel[PrefetchLocal_vLevel];
		if (GroupMaskToPrefetch == 0u)
		{
			continue;
		}

		const uint32 PrefetchLocal_vAddress = InProducerToLoad.Page.Local_vAddress >> ((PrefetchLocal_vLevel - Local_vLevel) * vDimensions);

		// If we want to prefetch any layers for a given level, need to ensure that we request all the layers that aren't currently loaded
		// This is required since the VT producer interface needs to be able to write data for all layers if desired, so we need to make sure that all layers are allocated
		for (uint32 ProducerPhysicalGroupIndex = 0u; ProducerPhysicalGroupIndex < Producer->GetNumPhysicalGroups(); ++ProducerPhysicalGroupIndex)
		{
			if ((GroupMaskToPrefetch & (1u << ProducerPhysicalGroupIndex)) != 0u)
			{
				continue;
			}

			FVirtualTexturePhysicalSpace const* RESTRICT PhysicalSpace = Producer->GetPhysicalSpaceForPhysicalGroup(ProducerPhysicalGroupIndex);
			FTexturePagePool const& RESTRICT PagePool = PhysicalSpace->GetPagePool();
			const uint32 pAddress = PagePool.FindPageAddress(InProducerToLoad.Handle, ProducerPhysicalGroupIndex, PrefetchLocal_vAddress, PrefetchLocal_vLevel);
			if (pAddress == ~0u)
			{
				GroupMaskToPrefetch |= (1u << ProducerPhysicalGroupIndex);
				++InOutStats.NumPrefetchPages;
			}
			else
			{
				// Need to mark the page as recently used, otherwise it may be evicted later this frame
				AddPageUpdate(InInputs, PhysicalSpace->GetID(), pAddress, InPageToLoad.Page.vLevelPlusFixedOffset);
			}
		}

		if (InInputs.bEnableLoadRequests)
		{
			const uint32 PrefetchMapping_vLevel_Producer = PrefetchLocal_vLevel + InProducerToLoad.MipBias;
			const uint32 PrefetchMapping_vLevel = PrefetchMapping_vLevel_Producer - AllocatedVT->GetAllocatedAdaptiveBias();
			ensure(PrefetchMapping_vLevel <= AllocatedVT->GetMaxLevel());
			const uint32 Prefetch_vAddress = InPageToLoad.Page.vAddress & (0xffffffff << (PrefetchMapping_vLevel * vDimensions));

			AddLoadAndMappingRequests(InInputs, InPageToLoad, InProducerToLoad, PrefetchLocal_vAddress, PrefetchLocal_vLevel, GroupMaskToPrefetch, Prefetch_vAddress, PrefetchMapping_vLevel, PrefetchMapping_vLevel_Producer);
		}
	}
}

/** Requests whatever the page needs from one producer of its allocated virtual texture. */
static void GatherProducerRequests(FGatherRequestsInputs const& InInputs, FPageToLoad const& InPageToLoad, uint32 InProducerIndex, uint8 InGroupMaskToLoad, FGatherRequestsStats& InOutStats)
{
	FAllocatedVirtualTexture const* RESTRICT AllocatedVT = InPageToLoad.AllocatedVT;

	FProducerToLoad ProducerToLoad;
	ProducerToLoad.ProducerIndex = InProducerIndex;
	ProducerToLoad.Handle = AllocatedVT->GetUniqueProducerHandle(InProducerIndex);
	ProducerToLoad.Producer = InInputs.Producers->FindProducer(ProducerToLoad.Handle);
	if (ProducerToLoad.Producer == nullptr)
	{
		return;
	}
	ProducerToLoad.MipBias = AllocatedVT->GetUniqueProducerMipBias(InProducerIndex);

	FProducerPageInputs ProducerPageInputs;
	ProducerPageInputs.vLevel = InPageToLoad.Page.vLevel;
	ProducerPageInputs.vPageX = InPageToLoad.Page.vPageX;
	ProducerPageInputs.vPageY = InPageToLoad.Page.vPageY;
	ProducerPageInputs.AllocatedPageX = AllocatedVT->GetVirtualPageX();
	ProducerPageInputs.AllocatedPageY = AllocatedVT->GetVirtualPageY();
	ProducerPageInputs.AllocatedAdaptiveBias = AllocatedVT->GetAllocatedAdaptiveBias();
	ProducerPageInputs.ProducerMipBias = ProducerToLoad.MipBias;
	ProducerToLoad.Page = ResolveProducerPage(ProducerPageInputs);

	const uint32 LocalMipBias = ProducerToLoad.Producer->GetVirtualTexture()->GetLocalMipBias(ProducerToLoad.Page.Local_vLevel, ProducerToLoad.Page.Local_vAddress);
	if (LocalMipBias > 0u)
	{
		ApplyLocalMipBias(ProducerToLoad.Page, LocalMipBias, AllocatedVT->GetDimensions());
	}

	FPrefetchLevels PrefetchLevels;
	const uint8 GroupMaskToLoad = MapNearestResidentPages(InInputs, InPageToLoad, ProducerToLoad, InGroupMaskToLoad, PrefetchLevels, InOutStats);

	GatherPrefetchRequests(InInputs, InPageToLoad, ProducerToLoad, PrefetchLevels, InOutStats);

	if (GroupMaskToLoad != 0u && InInputs.bEnableLoadRequests)
	{
		AddLoadAndMappingRequests(InInputs, InPageToLoad, ProducerToLoad, ProducerToLoad.Page.Local_vAddress, ProducerToLoad.Page.Local_vLevel, GroupMaskToLoad, InPageToLoad.Page.vAddress, InPageToLoad.Page.vLevel, ProducerToLoad.Page.Mapping_vLevel);
	}
}

/** Starts loading the page map slots that GatherResidentLayers will read for a requested page. */
static void PrefetchPageLookups(FGatherRequestsInputs const& InInputs, uint32 InPageIndex)
{
	const FFeedbackPage Page = DecodeFeedbackPage(InInputs.UniquePageList->GetPage(InPageIndex));
	FVirtualTextureSpace const* Space = InInputs.Spaces.IsValidIndex(Page.SpaceID) ? InInputs.Spaces[Page.SpaceID].Get() : nullptr;
	if (Space == nullptr)
	{
		return;
	}
	const FTexturePage VirtualPage(Page.vLevel, Page.vAddress);
	for (uint32 PageTableLayerIndex = 0u; PageTableLayerIndex < Space->GetNumPageTableLayers(); ++PageTableLayerIndex)
	{
		Space->GetPageMapForPageTableLayer(PageTableLayerIndex).PrefetchPage(VirtualPage);
	}
}

/** Turns a list of requested pages into load and mapping requests. */
static FGatherRequestsStats GatherRequests(FGatherRequestsInputs const& InInputs)
{
	FGatherRequestsStats Stats;

	// After the deadline for new requests every page still gets its resident lookup, which touches its resident layers (a visible page that is not
	// touched ages out of the LRU and is evicted). The rest of the page, nearest resident fallback, mapping and load requests, waits for a later frame:
	// it is most of the gather time, and the page comes back in later feedback.
	bool bLoadRequestsCut = false;

	const uint32 NumPages = InInputs.UniquePageList->GetNum();
	const double TimeSliceEnd = InInputs.TimeBudget > 0 ? FPlatformTime::Seconds() + InInputs.TimeBudget : 0;

	// Reading the clock for every page costs more than the pages between two reads.
	constexpr uint32 PagesPerTimeCheck = 16u;

	// The page map lookups miss the cache and the work between two pages is too long for the processor to overlap them by itself,
	// so their slots are prefetched a few pages ahead.
	constexpr uint32 PrefetchDistance = 8u; // Measured as slightly better than 2 or 4.
	for (uint32 PageIndex = 0u; PageIndex < FMath::Min(PrefetchDistance, NumPages); ++PageIndex)
	{
		PrefetchPageLookups(InInputs, PageIndex);
	}

	for (uint32 PageIndex = 0u; PageIndex < NumPages; ++PageIndex)
	{
		if (PageIndex + PrefetchDistance < NumPages)
		{
			PrefetchPageLookups(InInputs, PageIndex + PrefetchDistance);
		}
		if ((PageIndex % PagesPerTimeCheck) == 0u && (TimeSliceEnd != 0 || (InInputs.LoadRequestEndSeconds > 0.0 && !bLoadRequestsCut)))
		{
			const double Now = FPlatformTime::Seconds();
			if (TimeSliceEnd != 0 && Now >= TimeSliceEnd)
			{
				break;
			}
			if (InInputs.LoadRequestEndSeconds > 0.0 && Now >= InInputs.LoadRequestEndSeconds)
			{
				bLoadRequestsCut = true;
				Stats.bCutAtFirstPage |= (PageIndex == 0u);
			}
		}

		FPageToLoad PageToLoad;
		PageToLoad.Page = DecodeFeedbackPage(InInputs.UniquePageList->GetPage(PageIndex));
		PageToLoad.PageCount = InInputs.UniquePageList->GetCount(PageIndex);
		PageToLoad.Space = InInputs.Spaces.IsValidIndex(PageToLoad.Page.SpaceID) ? InInputs.Spaces[PageToLoad.Page.SpaceID].Get() : nullptr;
		if (PageToLoad.Space == nullptr)
		{
			continue;
		}
		FFeedbackPage const& Page = PageToLoad.Page;

		if (!QueueAdaptiveAllocationRequest(InInputs, Page))
		{
			continue;
		}

		GatherResidentLayers(InInputs, PageToLoad, Stats);
		if (bLoadRequestsCut)
		{
			++Stats.NumPagesCut;
			continue;
		}
		if (PageToLoad.NumPageTableLayers == 0u)
		{
			// All pages are resident and properly mapped, we're done
			// This is the fast path, as most frames should generally have the majority of tiles already mapped
			continue;
		}

		// Need to resolve AllocatedVT in order to determine which pages to load
		PageToLoad.AllocatedVT = FindRequestableAllocatedVT(InInputs, *PageToLoad.Space, Page);
		if (PageToLoad.AllocatedVT == nullptr)
		{
			continue;
		}
		FAllocatedVirtualTexture const* RESTRICT AllocatedVT = PageToLoad.AllocatedVT;

		const uint32 NumSpacePageTableLayers = PageToLoad.Space->GetNumPageTableLayers();
		check(AllocatedVT->GetNumPageTableLayers() == NumSpacePageTableLayers);
		if (Page.vLevel > AllocatedVT->GetMaxLevel())
		{
			// Requested level is outside the given allocated VT
			// This can happen for requests made by expanding mips, since we don't know the current allocated VT in that context
			check(PageToLoad.NumPageTableLayers == NumSpacePageTableLayers); // no pages from this request should have been resident
			check(Stats.NumRequestsPages >= NumSpacePageTableLayers); // don't want to track these requests, since it turns out they're not valid
			Stats.NumRequestsPages -= NumSpacePageTableLayers;
			continue;
		}

		check(Page.vAddress >= AllocatedVT->GetVirtualAddress());
		check(Page.vPageX >= AllocatedVT->GetVirtualPageX());
		check(Page.vPageY >= AllocatedVT->GetVirtualPageY());

		uint8 ProducerGroupMasksToLoad[VIRTUALTEXTURE_SPACE_MAXLAYERS] = { 0u };
		BuildProducerGroupMasks(PageToLoad, ProducerGroupMasksToLoad);

		for (uint32 ProducerIndex = 0u; ProducerIndex < AllocatedVT->GetNumUniqueProducers(); ++ProducerIndex)
		{
			if (ProducerGroupMasksToLoad[ProducerIndex] != 0u)
			{
				GatherProducerRequests(InInputs, PageToLoad, ProducerIndex, ProducerGroupMasksToLoad[ProducerIndex], Stats);
			}
		}
	}

	return Stats;
}

/** Everything that producing the pages of a request list reads and writes. */
struct FProduceRequestsInputs
{
	// Read only.
	FUniqueRequestList const* RequestList = nullptr;
	uint32 Frame = 0u;
	ERHIFeatureLevel::Type FeatureLevel = ERHIFeatureLevel::Num;
	/** Physical pages that requests without a lock may allocate between them. */
	uint32 MaxPagesProduced = 0u;
	/** Frames that a page must have been unused for before a request without a lock may take it. */
	uint32 PageFreeThreshold = 0u;
	bool bSyncProduceAllTiles = false;
	bool bSyncProduceLockedTiles = false;
	FSubmitDeadline Deadline;

	// Read, and written by allocating physical pages from the page pools of the producers.
	FVirtualTextureProducerCollection* Producers = nullptr;
	/** Only passed on to the page pools. */
	FVirtualTextureSystem* System = nullptr;
	FRHICommandList* RHICmdList = nullptr;

	// Written.
	/** One address per load request and physical group. The caller fills it with ~0, which is kept where nothing is allocated. */
	TArrayView<uint32> RequestPhysicalAddress;
	/** Null without an update window: pending tiles are only kept to produce them once their data is ready. */
	TMap<uint64, FVirtualTextureSystem::FPendingProduceTile>* PendingProduceTiles = nullptr;
	TArray<FVirtualTextureLocalTile>* TilesToLockForNextFrame = nullptr;
	TArray<IVirtualTextureFinalizer*>* Finalizers = nullptr;
};

/** Everything that mapping the pages of a request list reads and writes. */
struct FMapRequestsInputs
{
	// Read only.
	FUniqueRequestList const* RequestList = nullptr;
	TConstArrayView<uint32> RequestPhysicalAddress;
	FVirtualTextureProducerCollection* Producers = nullptr;

	// Written, the page tables of the spaces and the page pools of the physical spaces.
	TConstArrayView<TUniquePtr<FVirtualTextureSpace>> Spaces;
	TConstArrayView<FVirtualTexturePhysicalSpace*> PhysicalSpaces;
};

/** A tile with its physical pages allocated, ready for its producer to fill. */
struct FProducePageTask
{
	IVirtualTexture* VirtualTexture = nullptr;
	FVirtualTextureProducerHandle ProducerHandle;
	uint8 LayerMask = 0u;
	uint8 vLevel = 0u;
	uint32 vAddress = 0u;
	uint64 RequestHandle = 0u;
	FVTProduceTargetLayer ProduceTarget[VIRTUALTEXTURE_SPACE_MAXLAYERS];
};

static bool IsDeadlinePassed(FSubmitDeadline const& InDeadline)
{
	if (InDeadline.EndSeconds <= 0.0 && InDeadline.EarlyOutSeconds <= 0.0)
	{
		return false;
	}
	const double CurrentTime = FPlatformTime::Seconds();
	if (InDeadline.EndSeconds > 0.0 && CurrentTime > InDeadline.EndSeconds)
	{
		return true;
	}
	return InDeadline.EarlyOutSeconds > 0.0 && CurrentTime > InDeadline.EarlyOutSeconds && InDeadline.EarlyOutRequested != nullptr && InDeadline.EarlyOutRequested->load(std::memory_order_relaxed);
}

/** Converts a mask of the producer's physical groups to a mask of its texture layers. */
static uint32 BuildTextureLayerMask(FVirtualTextureProducer const& InProducer, uint32 InPhysicalGroupMask)
{
	uint32 TextureLayerMask = 0u;
	for (uint32 LayerIndex = 0u; LayerIndex < InProducer.GetNumTextureLayers(); ++LayerIndex)
	{
		if (InPhysicalGroupMask & (1u << InProducer.GetPhysicalGroupIndexForTextureLayer(LayerIndex)))
		{
			TextureLayerMask |= (1u << LayerIndex);
		}
	}
	return TextureLayerMask;
}

/**
 * Allocates a physical page for each group in the mask and writes its address to Out_pAddress, which must hold ~0 on entry.
 * If any page pool has nothing free, gives back the pages already taken and returns false.
 */
static bool AllocatePhysicalPages(
	FProduceRequestsInputs const& InInputs,
	FVirtualTextureProducer const& InProducer,
	FVirtualTextureLocalTile const& InTile,
	uint32 InPhysicalGroupMask,
	bool bInLockTile,
	TArrayView<uint32> Out_pAddress,
	FSubmitRequestsStats& InOutStats)
{
	for (uint32 GroupIndex = 0u; GroupIndex < InProducer.GetNumPhysicalGroups(); ++GroupIndex)
	{
		// If the mask isn't set, the group already has a physical page for this tile.
		if ((InPhysicalGroupMask & (1u << GroupIndex)) == 0u)
		{
			continue;
		}

		FTexturePagePool& PagePool = InProducer.GetPhysicalSpaceForPhysicalGroup(GroupIndex)->GetPagePool();
		if (!PagePool.AnyFreeAvailable(InInputs.Frame, bInLockTile ? 0u : InInputs.PageFreeThreshold))
		{
			InOutStats.NumPagesFailAllocate++;

			for (uint32 AllocatedGroupIndex = 0u; AllocatedGroupIndex < GroupIndex; ++AllocatedGroupIndex)
			{
				uint32& pAddress = Out_pAddress[AllocatedGroupIndex];
				if (pAddress != ~0u)
				{
					InProducer.GetPhysicalSpaceForPhysicalGroup(AllocatedGroupIndex)->GetPagePool().Free(InInputs.System, static_cast<uint16>(pAddress));
					pAddress = ~0u;
				}
			}
			return false;
		}

		const uint32 pAddress = PagePool.Alloc(InInputs.System, InInputs.Frame, InTile.GetProducerHandle(), GroupIndex, InTile.Local_vAddress, InTile.Local_vLevel, bInLockTile);
		check(pAddress != ~0u);
		Out_pAddress[GroupIndex] = pAddress;
		InOutStats.NumPagesProduced++;
	}
	return true;
}

/** Points the texture layers of one physical group of the producer at a physical page. Returns the mask of those texture layers. */
static uint32 SetProduceTargetsForGroup(FVirtualTextureProducer const& InProducer, uint32 InGroupIndex, uint32 InpAddress, TArrayView<FVTProduceTargetLayer> OutProduceTarget)
{
	FVirtualTexturePhysicalSpace const* PhysicalSpace = InProducer.GetPhysicalSpaceForPhysicalGroup(InGroupIndex);

	uint32 TextureLayerMask = 0u;
	int32 PhysicalLocalTextureIndex = 0;
	for (uint32 LayerIndex = 0u; LayerIndex < InProducer.GetNumTextureLayers(); ++LayerIndex)
	{
		if (InProducer.GetPhysicalGroupIndexForTextureLayer(LayerIndex) == InGroupIndex)
		{
			OutProduceTarget[LayerIndex].PooledRenderTarget = PhysicalSpace->GetPhysicalTexture(PhysicalLocalTextureIndex);
			OutProduceTarget[LayerIndex].pPageLocation = PhysicalSpace->GetPhysicalLocation(InpAddress);
			TextureLayerMask |= (1u << LayerIndex);
			PhysicalLocalTextureIndex++;
		}
	}
	return TextureLayerMask;
}

/** Points each texture layer of the producer at the physical page of its group, which is either newly allocated or already resident. */
static void SetProduceTargets(
	FVirtualTextureProducer const& InProducer,
	FVirtualTextureLocalTile const& InTile,
	uint32 InPhysicalGroupMask,
	TConstArrayView<uint32> InAllocated_pAddress,
	TArrayView<FVTProduceTargetLayer> OutProduceTarget)
{
	for (uint32 GroupIndex = 0u; GroupIndex < InProducer.GetNumPhysicalGroups(); ++GroupIndex)
	{
		FVirtualTexturePhysicalSpace const* PhysicalSpace = InProducer.GetPhysicalSpaceForPhysicalGroup(GroupIndex);

		uint32 pAddress = InAllocated_pAddress[GroupIndex];
		if ((InPhysicalGroupMask & (1u << GroupIndex)) == 0u)
		{
			pAddress = PhysicalSpace->GetPagePool().FindPageAddress(InTile.GetProducerHandle(), GroupIndex, InTile.Local_vAddress, InTile.Local_vLevel);
			checkf(pAddress != ~0u,
				TEXT("%s missing tile: LayerMask: %X, Layer %d, vAddress %06X, vLevel %d"),
				*InProducer.GetName().ToString(), InPhysicalGroupMask, GroupIndex, InTile.Local_vAddress, InTile.Local_vLevel);
		}
		check(pAddress != ~0u);

		SetProduceTargetsForGroup(InProducer, GroupIndex, pAddress, OutProduceTarget);
	}
}

/** Has the producers fill the allocated pages, and collects the finalizers that need to run afterwards. */
static void ProducePages(FProduceRequestsInputs const& InInputs, TConstArrayView<FProducePageTask> InTasks, bool bInWaitForProducers)
{
	if (InTasks.IsEmpty())
	{
		return;
	}

	if (bInWaitForProducers)
	{
		// Wait for all producers here instead of inside each individual call to ProducePageData().
		FGraphEventArray ProducePageTasks;
		ProducePageTasks.Reserve(InTasks.Num());

		for (FProducePageTask const& Task : InTasks)
		{
			if (Task.RequestHandle != 0u)
			{
				Task.VirtualTexture->GatherProducePageDataTasks(Task.RequestHandle, ProducePageTasks);
			}
		}

		TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::ProcessRequests_Wait);
		FTaskGraphInterface::Get().WaitUntilTasksComplete(ProducePageTasks);
	}

	for (FProducePageTask const& Task : InTasks)
	{
		IVirtualTextureFinalizer* Finalizer = Task.VirtualTexture->ProducePageData(*InInputs.RHICmdList, InInputs.FeatureLevel,
			EVTProducePageFlags::None,
			Task.ProducerHandle, Task.LayerMask, Task.vLevel, Task.vAddress,
			Task.RequestHandle,
			Task.ProduceTarget);

		if (Finalizer)
		{
			// The number of unique finalizers is expected to be very small.
			InInputs.Finalizers->AddUnique(Finalizer);
		}
	}
}

static FSubmitRequestsStats ProduceLoadRequests(FProduceRequestsInputs const& InInputs)
{
	FUniqueRequestList const& RequestList = *InInputs.RequestList;
	FSubmitRequestsStats Stats;

	TArray<FProducePageTask> ProduceTasks;
	ProduceTasks.Reserve(RequestList.GetNumLoadRequests());
	bool bWaitForProducers = false;

	for (uint32 RequestIndex = 0u; RequestIndex < RequestList.GetNumLoadRequests(); ++RequestIndex)
	{
		// Locked tiles are always processed. Other tiles are skipped once the deadline has passed, except generated pages in window mode, which are limited by their count.
		const bool bLockTile = RequestList.IsLocked(RequestIndex);
		const bool bCanSkip = !bLockTile && (!InInputs.Deadline.bStreamingOnly || RequestList.IsStreaming(RequestIndex));
		if (bCanSkip && IsDeadlinePassed(InInputs.Deadline))
		{
			Stats.NumPagesDeadlineSkipped++;
			continue;
		}

		const FVirtualTextureLocalTile Tile = RequestList.GetLoadRequest(RequestIndex).GetTile();
		const FVirtualTextureProducerHandle ProducerHandle = Tile.GetProducerHandle();
		FVirtualTextureProducer const& Producer = InInputs.Producers->GetProducer(ProducerHandle);
		const uint32 PhysicalGroupMask = RequestList.GetGroupMask(RequestIndex);
		const uint32 TextureLayerMask = BuildTextureLayerMask(Producer, PhysicalGroupMask);

		const bool bForceProduce = InInputs.bSyncProduceAllTiles || (bLockTile && InInputs.bSyncProduceLockedTiles);
		const EVTRequestPagePriority Priority = bLockTile || InInputs.bSyncProduceAllTiles ? EVTRequestPagePriority::High : EVTRequestPagePriority::Normal;
		const uint64 RequestStartCycles = FPlatformTime::Cycles64();
		const FVTRequestPageResult RequestPageResult = Producer.GetVirtualTexture()->RequestPageData(*InInputs.RHICmdList, ProducerHandle, TextureLayerMask, Tile.Local_vLevel, Tile.Local_vAddress, Priority);
		const uint64 RequestCycles = FPlatformTime::Cycles64() - RequestStartCycles;

		// Asking for a new streaming tile can wait for a later frame, so it is not part of the essential time that the reserve keeps for this work.
		if (!bLockTile && RequestList.IsStreaming(RequestIndex))
		{
			FVirtualTextureSystem::FPendingProduceTile const* AlreadyPending = InInputs.PendingProduceTiles != nullptr ? InInputs.PendingProduceTiles->Find(Tile.PackedValue) : nullptr;
			const bool bNewPending = RequestPageResult.Status == EVTRequestPageStatus::Pending && (AlreadyPending == nullptr || AlreadyPending->GroupMask == 0u);
			if (RequestPageResult.Status == EVTRequestPageStatus::Saturated || bNewPending)
			{
				Stats.DeferrableCycles += RequestCycles;
			}
		}

		const ELoadRequestAction Action = ResolveLoadRequestAction(RequestPageResult.Status, bForceProduce, Stats.NumPagesProduced >= InInputs.MaxPagesProduced);

		bool bTileLoaded = false;
		switch (Action)
		{
		case ELoadRequestAction::ProduceAndWait:
			bWaitForProducers = true;
			[[fallthrough]];
		case ELoadRequestAction::Produce:
		{
			const TArrayView<uint32> Allocated_pAddress = InInputs.RequestPhysicalAddress.Slice(RequestIndex * VIRTUALTEXTURE_SPACE_MAXLAYERS, VIRTUALTEXTURE_SPACE_MAXLAYERS);
			if (AllocatePhysicalPages(InInputs, Producer, Tile, PhysicalGroupMask, bLockTile, Allocated_pAddress, Stats))
			{
				FProducePageTask& Task = ProduceTasks.AddDefaulted_GetRef();
				Task.VirtualTexture = Producer.GetVirtualTexture();
				Task.ProducerHandle = ProducerHandle;
				Task.LayerMask = TextureLayerMask;
				Task.vLevel = Tile.Local_vLevel;
				Task.vAddress = Tile.Local_vAddress;
				Task.RequestHandle = RequestPageResult.Handle;
				SetProduceTargets(Producer, Tile, PhysicalGroupMask, Allocated_pAddress, Task.ProduceTarget);

				bTileLoaded = true;
				Stats.NumStacksProduced++;
				if (InInputs.PendingProduceTiles != nullptr)
				{
					InInputs.PendingProduceTiles->Remove(Tile.PackedValue);
				}
			}
			break;
		}
		case ELoadRequestAction::Pending:
			Stats.NumPagesPending++;
			// Only streaming tiles without a lock: a merged request must keep its streaming flag, generated pages are produced the frame they are admitted,
			// and a locked tile that is not loaded is requested again by its lock.
			if (InInputs.PendingProduceTiles != nullptr && !bLockTile && RequestList.IsStreaming(RequestIndex))
			{
				FVirtualTextureSystem::FPendingProduceTile& Pending = InInputs.PendingProduceTiles->FindOrAdd(Tile.PackedValue);
				if (Pending.GroupMask == 0u)
				{
					Pending.Request = RequestList.GetLoadRequest(RequestIndex);
					Pending.FrameRequested = InInputs.Frame;
				}
				Pending.GroupMask |= (uint8)PhysicalGroupMask;
			}
			break;
		case ELoadRequestAction::Throttled:
			Stats.NumPagesThrottled++;
			break;
		case ELoadRequestAction::Saturated:
			Stats.NumPagesSaturated++;
			break;
		case ELoadRequestAction::Invalid:
			Stats.NumPagesInvalid++;
			UE_LOGF(LogVirtualTexturing, Verbose, "vAddr %i@%i is not a valid request for AllocatedVT but is still requested.", Tile.Local_vAddress, Tile.Local_vLevel);
			break;
		}

		if (bLockTile && !bTileLoaded && Action != ELoadRequestAction::Invalid)
		{
			// The tile could not be loaded this frame, so try the lock again next frame.
			InInputs.TilesToLockForNextFrame->Add(Tile);
		}
	}

	ProducePages(InInputs, ProduceTasks, bWaitForProducers);
	return Stats;
}

static void MapPage(FMapRequestsInputs const& InInputs, FVirtualTexturePhysicalSpace* InPhysicalSpace, uint32 InSpaceID, uint8 InPageTableLayerIndex, uint8 InMaxLevel, uint8 InvLevel, uint32 InvAddress, uint8 InLocal_vLevel, uint16 InpAddress)
{
	FVirtualTextureSpace* Space = InInputs.Spaces.IsValidIndex(InSpaceID) ? InInputs.Spaces[InSpaceID].Get() : nullptr;
	InPhysicalSpace->GetPagePool().MapPage(Space, InPhysicalSpace, InPageTableLayerIndex, InMaxLevel, InvLevel, InvAddress, InLocal_vLevel, InpAddress);
}

static void MapRequestedPages(FMapRequestsInputs const& InInputs)
{
	FUniqueRequestList const& RequestList = *InInputs.RequestList;

	// Pages that were already resident when they were requested.
	for (uint32 RequestIndex = 0u; RequestIndex < RequestList.GetNumDirectMappingRequests(); ++RequestIndex)
	{
		const FDirectMappingRequest Request = RequestList.GetDirectMappingRequest(RequestIndex);
		FVirtualTexturePhysicalSpace* PhysicalSpace = InInputs.PhysicalSpaces.IsValidIndex(Request.PhysicalSpaceID) ? InInputs.PhysicalSpaces[Request.PhysicalSpaceID] : nullptr;
		MapPage(InInputs, PhysicalSpace, Request.SpaceID, Request.PageTableLayerIndex, Request.MaxLevel, Request.vLevel, Request.vAddress, Request.Local_vLevel, Request.pAddress);
	}

	// Pages whose load request was allocated a physical page this frame.
	for (uint32 RequestIndex = 0u; RequestIndex < RequestList.GetNumMappingRequests(); ++RequestIndex)
	{
		const FMappingRequest Request = RequestList.GetMappingRequest(RequestIndex);
		const uint32 pAddress = InInputs.RequestPhysicalAddress[Request.LoadRequestIndex * VIRTUALTEXTURE_SPACE_MAXLAYERS + Request.ProducerPhysicalGroupIndex];
		if (pAddress == ~0u)
		{
			continue;
		}
		check(RequestList.GetGroupMask(Request.LoadRequestIndex) & (1u << Request.ProducerPhysicalGroupIndex));

		const FVirtualTextureProducerHandle ProducerHandle = RequestList.GetLoadRequest(Request.LoadRequestIndex).GetTile().GetProducerHandle();
		FVirtualTextureProducer const& Producer = InInputs.Producers->GetProducer(ProducerHandle);
		FVirtualTexturePhysicalSpace* PhysicalSpace = Producer.GetPhysicalSpaceForPhysicalGroup(Request.ProducerPhysicalGroupIndex);
		MapPage(InInputs, PhysicalSpace, Request.SpaceID, Request.PageTableLayerIndex, Request.MaxLevel, Request.vLevel, Request.vAddress, Request.Local_vLevel, static_cast<uint16>(pAddress));
	}
}

/** Turns a list of requested pages into load and mapping requests, and adds the counts to the stats. */
static FGatherRequestsStats GatherPageRequests(FUpdateContext const& InContext, FUniqueRequestList* InOutRequestList, FUniquePageList const* InUniquePageList, uint32 InFrameRequested, FVirtualTextureUpdateSettings const& InSettings, double InLoadRequestEndSeconds)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::GatherPageRequests);

	FGatherRequestsInputs Inputs;
	Inputs.Spaces = InContext.Spaces;
	Inputs.AdaptiveVTs = InContext.AdaptiveVTs;
	Inputs.UniquePageList = InUniquePageList;
	Inputs.Frame = InContext.Frame;
	Inputs.FrameRequested = InFrameRequested;
	Inputs.bForceContinuousUpdate = InSettings.bForceContinuousUpdate;
	Inputs.bEnableLoadRequests = InSettings.bEnableFeedbackProduce;
	Inputs.TimeBudget = InSettings.MaxGatherTime;
	Inputs.LoadRequestEndSeconds = InLoadRequestEndSeconds;
	Inputs.PhysicalSpaces = InContext.PhysicalSpaces;
	Inputs.Producers = InContext.Producers;
	Inputs.RequestList = InOutRequestList;

	const FGatherRequestsStats Stats = GatherRequests(Inputs);

	INC_DWORD_STAT_BY(STAT_NumPageVisible, Stats.NumRequestsPages);
	INC_DWORD_STAT_BY(STAT_NumPageVisibleResident, Stats.NumResidentPages);
	TRACE_COUNTER_SET_ALWAYS(VTGatherPagesNotResident, Stats.NumNonResidentPages);
	TRACE_COUNTER_SET_ALWAYS(VTGatherPagesPrefetch, Stats.NumPrefetchPages);

	TRACE_COUNTER_SET_ALWAYS(VTGatherPagesCut, Stats.NumPagesCut);
	return Stats;
}

FSubmitRequestsStats SubmitRequests(
	FUpdateContext const& InContext,
	FRHICommandList& InRHICmdList,
	ERHIFeatureLevel::Type InFeatureLevel,
	FConcurrentLinearBulkObjectAllocator& InAllocator,
	FVirtualTextureUpdateSettings const& InSettings,
	FUniqueRequestList const& InRequestList,
	FSubmitDeadline const& InDeadline)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::SubmitRequests);
	LLM_SCOPE(ELLMTag::VirtualTextureSystem);
	const uint64 StartCycles = FPlatformTime::Cycles64();
	FSubmitRequestsStats SubmitStats;

	// The physical address allocated for each load request, one per physical group. Stays ~0 where nothing was allocated.
	const uint32 NumRequestPhysicalAddresses = InRequestList.GetNumLoadRequests() * VIRTUALTEXTURE_SPACE_MAXLAYERS;
	const TArrayView<uint32> RequestPhysicalAddress(InAllocator.MallocAndMemsetArray<uint32>(NumRequestPhysicalAddresses, 0xFF), NumRequestPhysicalAddresses);

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_ProduceRequests);

		FProduceRequestsInputs Inputs;
		Inputs.RequestList = &InRequestList;
		Inputs.Frame = InContext.Frame;
		Inputs.FeatureLevel = InFeatureLevel;
		Inputs.MaxPagesProduced = InSettings.MaxPagesProduced;
		Inputs.PageFreeThreshold = VirtualTextureScalability::GetPageFreeThreshold();
		Inputs.bSyncProduceAllTiles = InSettings.bSyncProduceAllTiles;
		Inputs.bSyncProduceLockedTiles = InSettings.bSyncProduceLockedTiles;
		Inputs.Deadline = InDeadline;
		Inputs.Producers = InContext.Producers;
		Inputs.System = InContext.System;
		Inputs.RHICmdList = &InRHICmdList;
		Inputs.RequestPhysicalAddress = RequestPhysicalAddress;
		Inputs.TilesToLockForNextFrame = InContext.TilesToLockForNextFrame;
		Inputs.Finalizers = InContext.Finalizers;
		Inputs.PendingProduceTiles = InSettings.HasUpdateWindow() ? InContext.PendingProduceTiles : nullptr;

		const FSubmitRequestsStats Stats = ProduceLoadRequests(Inputs);
		SubmitStats = Stats;

		TRACE_COUNTER_SET_ALWAYS(VTSubmitStacksRequested, InRequestList.GetNumLoadRequests());
		TRACE_COUNTER_SET_ALWAYS(VTSubmitStacksProduced, Stats.NumStacksProduced);
		INC_DWORD_STAT_BY(STAT_NumPagesProduced, Stats.NumPagesProduced);
		TRACE_COUNTER_SET_ALWAYS(VTSubmitPagesPending, Stats.NumPagesPending);
		INC_DWORD_STAT_BY(STAT_NumPagesThrottled, Stats.NumPagesThrottled);
		INC_DWORD_STAT_BY(STAT_NumPagesSaturated, Stats.NumPagesSaturated);
		TRACE_COUNTER_SET_ALWAYS(VTSubmitPagesInvalid, Stats.NumPagesInvalid);
		TRACE_COUNTER_SET_ALWAYS(VTSubmitPagesFailAllocate, Stats.NumPagesFailAllocate);
	}

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_MapRequests);

		FMapRequestsInputs Inputs;
		Inputs.RequestList = &InRequestList;
		Inputs.RequestPhysicalAddress = RequestPhysicalAddress;
		Inputs.Producers = InContext.Producers;
		Inputs.Spaces = InContext.Spaces;
		Inputs.PhysicalSpaces = InContext.PhysicalSpaces;

		MapRequestedPages(Inputs);
	}

	if (InContext.AllocatedVTsToMap->Num() > 0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_MapNewAllocatedVTs);
		InContext.System->MapNewAllocatedVTs();
	}

	TRACE_COUNTER_SET_ALWAYS(VTSubmitDeadlineSkipped, SubmitStats.NumPagesDeadlineSkipped);
	const uint64 TotalCycles = FPlatformTime::Cycles64() - StartCycles;
	SubmitStats.EssentialSeconds = (float)FPlatformTime::ToSeconds64(TotalCycles > SubmitStats.DeferrableCycles ? TotalCycles - SubmitStats.DeferrableCycles : 0u);
	return SubmitStats;
}

/** Adds the pages of a feedback buffer to a page list. */
static void FeedbackAnalysisTask(FFeedbackAnalysisParameters const& Parameters)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::FeedbackAnalysisTask);

	FUniquePageList* RESTRICT RequestedPageList = Parameters.UniquePageList;
	const FUintPoint* RESTRICT Buffer = Parameters.FeedbackBuffer;
	const uint32 BufferSize = Parameters.FeedbackSize;

	// Combine simple runs of identical requests
	uint32 LastPixel = 0xffffffff;
	uint32 LastCount = 0;

	for (uint32 Index = 0; Index < BufferSize; Index++)
	{
		const uint32 Pixel = Buffer[Index].X;
		const uint32 Count = Buffer[Index].Y;
		if (Pixel == LastPixel)
		{
			LastCount += Count;
			continue;
		}

		if (LastPixel != 0xffffffff)
		{
			RequestedPageList->Add(LastPixel, LastCount);
		}

		LastPixel = Pixel;
		LastCount = Count;
	}

	if (LastPixel != 0xffffffff)
	{
		RequestedPageList->Add(LastPixel, LastCount);
	}
}

/** Adds the pages of a recorded request stream to a page list, for the allocated virtual textures that match the recorded ones. */
static void AddRequestedTilesTask(FUpdateContext const& InContext, FAddRequestedTilesParameters const& Parameters)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::AddRequestedTilesTask);

	FUniquePageList* RESTRICT RequestedPageList = Parameters.UniquePageList;
	const uint32* RESTRICT Buffer = Parameters.RequestBuffer;
	const uint32 BufferSize = Parameters.NumRequests;
	const uint32 ViewLevelBias = Parameters.ViewLevelBias;

	uint32 Index = 0;
	while (Index < BufferSize)
	{
		const uint32 PersistentHash = Buffer[Index++];

		// More than one AllocatedVT can share the hash. We can't tell which one was recorded, so we request the pages on each of them.
		FVirtualTextureSystem::FPersistentVTBucket const* Bucket = InContext.PersistentVTMap->Find(PersistentHash);

		// Keep processing requests from this allocated virtual texture as long as they have the repeat bit set.
		bool bRepeat = true;
		while (bRepeat && Index + 1 < BufferSize)
		{
			const uint32 PageRequest = Buffer[Index++];
			const uint32 PackedPriorityAndRepeat = Buffer[Index++];

			// Repeat flag is set in first bit of second dword.
			bRepeat = (PackedPriorityAndRepeat & 1u) != 0u;

			if (Bucket == nullptr)
			{
				continue;
			}

			const uint32 SourceLevelPlusFixedOffset = (uint32)(PageRequest >> 24) & 0x0f;
			const uint32 SourceLevel = FMath::Max<uint32>(SourceLevelPlusFixedOffset, UE::HLSL::VirtualTextureFeedbackBias) - UE::HLSL::VirtualTextureFeedbackBias;
			const uint32 SourceMaxLevel = (uint32)(PageRequest >> 28) & 0x0f;
			const uint32 SourceLocalAddress = (uint32)(PageRequest & 0xffffff);
			const uint32 Priority = PackedPriorityAndRepeat >> 16;

			for (IAllocatedVirtualTexture const* AllocatedVT : *Bucket)
			{
				if (AllocatedVT->GetSpaceID() >= VIRTUALTEXTURE_MAX_FEEDBACK_SPACES)
				{
					continue;
				}

				// Deal with the case of texture size being reduced from recording to playback due to LOD bias in cook.
				const uint32 MaxLevel = AllocatedVT->GetMaxLevel();
				const uint32 TextureSizeBias = SourceMaxLevel > MaxLevel ? SourceMaxLevel - MaxLevel : 0;
				const uint32 Level = FMath::Clamp((int32)SourceLevel - (int32)TextureSizeBias + (int32)ViewLevelBias, 0, MaxLevel);

				const uint32 LocalAddress = SourceLocalAddress >> (TextureSizeBias * 2u);
				const uint32 BaseAddress = AllocatedVT->GetVirtualAddress();
				const uint32 Address = BaseAddress + LocalAddress;
				const uint32 AddressX = FMath::ReverseMortonCode2(Address);
				const uint32 AddressY = FMath::ReverseMortonCode2(Address >> 1);

				// The request may have been recorded from a larger AllocatedVT that shares the hash. Don't let it land in a neighboring allocation.
				if (AddressX - AllocatedVT->GetVirtualPageX() >= AllocatedVT->GetWidthInTiles() || AddressY - AllocatedVT->GetVirtualPageY() >= AllocatedVT->GetHeightInTiles())
				{
					continue;
				}

				const uint32 PageX = AddressX >> Level;
				const uint32 PageY = AddressY >> Level;

				const uint32 SpaceId = AllocatedVT->GetSpaceID();

				const uint32 PageId = PageX | (PageY << 12) | ((Level + UE::HLSL::VirtualTextureFeedbackBias) << 24) | (SpaceId << 28);

				RequestedPageList->Add(PageId, Priority);
			}
		}
	}
}

/** Picks the continuous update requests to produce this frame, at random if there are more than the limit. */
static void GetContinuousUpdatesToProduce(FUniqueRequestList const* RequestList, int32 MaxTilesToProduce, int32 MaxContinuousUpdates, TSet<FVirtualTextureLocalTileRequest>& OutTilesToProduce)
{
	const int32 NumContinuousUpdateRequests = (int32)RequestList->GetNumContinuousUpdateRequests();
	
	// Negative maximum continous updates allows for uncapped requests
	if (MaxContinuousUpdates < 0)
	{
		for (int32 i = 0; i < NumContinuousUpdateRequests; ++i)
		{
			AddOrMergeTileRequest(RequestList->GetContinuousUpdateRequest(i), OutTilesToProduce);
		}
	}
	else
	{
		const int32 MaxContinousUpdates = FMath::Min(MaxContinuousUpdates, NumContinuousUpdateRequests);

		int32 NumContinuousUpdates = 0;
		while (NumContinuousUpdates < MaxContinousUpdates && OutTilesToProduce.Num() < MaxTilesToProduce)
		{
			// Note it's possible that we add a duplicate value to the TSet here, and so the set doesn't grow.
			// But ending up with fewer continuous updates then the maximum is OK.
			int32 RandomIndex = FMath::Rand() % NumContinuousUpdateRequests;
			AddOrMergeTileRequest(RequestList->GetContinuousUpdateRequest(RandomIndex), OutTilesToProduce);
			NumContinuousUpdates++;
		}
	}
}

static TArrayView<FVTLocalTilePriorityAndIndex> SortLocalTileRequests(FUpdateContext const& InContext, FConcurrentLinearBulkObjectAllocator& Allocator, const TConstArrayView<FVirtualTextureLocalTileRequest>& InLocalTileRequests)
{
	TArrayView<FVTLocalTilePriorityAndIndex> Result;
	if (InLocalTileRequests.IsEmpty())
	{
		return Result;
	}

	const bool bSortByPriority = CVarVTSortTileRequestsByPriority.GetValueOnRenderThread() != 0;
	FVTLocalTilePriorityAndIndex* SortedKeys = Allocator.CreateArray<FVTLocalTilePriorityAndIndex>(InLocalTileRequests.Num());
	const uint16 NumTiles = IntCastChecked<uint16>(InLocalTileRequests.Num());
	FVirtualTextureProducerHandle CurrentProducerHandle;
	FVirtualTextureProducer const* CurrentProducer = nullptr;
	int32 CurrentKeyIndex = 0;
	for (uint16 TileIndex = 0; TileIndex < NumTiles; ++TileIndex)
	{
		const FVirtualTextureLocalTileRequest& TileRequest = InLocalTileRequests[TileIndex];
		const FVirtualTextureLocalTile Tile = TileRequest.GetTile();
		const FVirtualTextureProducerHandle ProducerHandle = Tile.GetProducerHandle();
		// No need to fetch the producer if we share the same handle as the last tile (which is very likely to happen because we sort by producer): 
		if (CurrentProducerHandle.IsNull() || (ProducerHandle != CurrentProducerHandle))
		{
			CurrentProducerHandle = ProducerHandle;
			CurrentProducer = InContext.Producers->FindProducer(ProducerHandle);
		}

		// If we didn't process the tile last frame and deferred processing and if the producer got removed in the meantime we end up with a nullptr producer (just throw away all the requests from this one)
		if (CurrentProducer != nullptr)
		{
			SortedKeys[CurrentKeyIndex++] = FVTLocalTilePriorityAndIndex(
				TileIndex, 
				bSortByPriority ? TileRequest.GetProducerPriority() : static_cast<EVTProducerPriority>(0),
				bSortByPriority ? TileRequest.GetInvalidatePriority() : static_cast<EVTInvalidatePriority>(0),
				/*InMipLevel = */Tile.Local_vLevel);
		}
	}

	if (CurrentKeyIndex > 0)
	{
		Result = MakeArrayView(SortedKeys, CurrentKeyIndex);

		if (bSortByPriority)
		{
			// Sort by decreasing priority : 
			Algo::Sort(Result);
		}
	}
	return Result;
}

/** Produces tiles that are already mapped, in place. Tiles that could not be produced are added to OutDeferredTileRequests. Returns the number of pages produced. */
static int32 SubmitRequestsFromLocalTileRequests(FUpdateContext const& InContext, FConcurrentLinearBulkObjectAllocator& Allocator, FRHICommandList& RHICmdList, TSet<FVirtualTextureLocalTileRequest>& OutDeferredTileRequests, const TSet<FVirtualTextureLocalTileRequest>& LocalTileRequests, EVTProducePageFlags Flags, ERHIFeatureLevel::Type FeatureLevel, uint32 MaxRequestsToProduce)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::SubmitRequestsFromLocalTileList);
	LLM_SCOPE(ELLMTag::VirtualTextureSystem);

	uint32 NumPagesProduced = 0;

	const TArray<FVirtualTextureLocalTileRequest> LocalTileRequestsArray = LocalTileRequests.Array();
	TArrayView<FVTLocalTilePriorityAndIndex> SortedKeys = SortLocalTileRequests(InContext, Allocator, LocalTileRequestsArray);
	FVirtualTextureProducerHandle CurrentProducerHandle;
	FVirtualTextureProducer const* CurrentProducer = nullptr;
	for (const FVTLocalTilePriorityAndIndex& SortedTileKeyIndex : SortedKeys)
	{
		const FVirtualTextureLocalTileRequest& TileRequest = LocalTileRequestsArray[SortedTileKeyIndex.Index];
		const FVirtualTextureLocalTile Tile = TileRequest.GetTile();
		const FVirtualTextureProducerHandle ProducerHandle = Tile.GetProducerHandle();
		// No need to fetch the producer if we share the same handle as the last tile (which is very likely to happen because we sort by producer): 
		if (CurrentProducerHandle.IsNull() || (ProducerHandle != CurrentProducerHandle))
		{
			CurrentProducer = InContext.Producers->FindProducer(ProducerHandle);
		}

		// Fill targets for each layer
		// Each producer can have multiple physical layers
		// If the phys layer is mapped then we get the textures it owns and map them into the producer local slots and set the flags
		uint32 LayerMask = 0;
		FVTProduceTargetLayer ProduceTarget[VIRTUALTEXTURE_SPACE_MAXLAYERS];
		for (uint32 ProducerPhysicalGroupIndex = 0u; ProducerPhysicalGroupIndex < CurrentProducer->GetNumPhysicalGroups(); ++ProducerPhysicalGroupIndex)
		{
			FTexturePagePool const& PagePool = CurrentProducer->GetPhysicalSpaceForPhysicalGroup(ProducerPhysicalGroupIndex)->GetPagePool();
			const uint32 pAddress = PagePool.FindPageAddress(ProducerHandle, ProducerPhysicalGroupIndex, Tile.Local_vAddress, Tile.Local_vLevel);
			if (pAddress != ~0u)
			{
				LayerMask |= SetProduceTargetsForGroup(*CurrentProducer, ProducerPhysicalGroupIndex, pAddress, ProduceTarget);
			}
		}

		if (LayerMask == 0)
		{
			// If we don't have anything mapped then we can ignore (since we only want to refresh existing mapped data)
			continue;
		}

		if (MaxRequestsToProduce > 0 && NumPagesProduced >= MaxRequestsToProduce)
		{
			// Keep the request for the next frame?
			AddOrMergeTileRequest(TileRequest, OutDeferredTileRequests);
			continue;
		}

		FVTRequestPageResult RequestPageResult = CurrentProducer->GetVirtualTexture()->RequestPageData(
			RHICmdList, ProducerHandle, LayerMask, Tile.Local_vLevel, Tile.Local_vAddress, EVTRequestPagePriority::High);

		if (RequestPageResult.Status != EVTRequestPageStatus::Available)
		{
			// Keep the request for the next frame?
			AddOrMergeTileRequest(TileRequest, OutDeferredTileRequests);
			continue;
		}

		IVirtualTextureFinalizer* VTFinalizer = CurrentProducer->GetVirtualTexture()->ProducePageData(
			RHICmdList, FeatureLevel,
			Flags,
			ProducerHandle, LayerMask, Tile.Local_vLevel, Tile.Local_vAddress,
			RequestPageResult.Handle,
			ProduceTarget);

		if (VTFinalizer != nullptr)
		{
			// Add the finalizer here but note that we don't call Finalize until SubmitRequests()
			InContext.Finalizers->AddUnique(VTFinalizer);
		}

		NumPagesProduced++;
	}

	return NumPagesProduced;
}

/** Produces the mapped tiles that were invalidated since the last update (see FVirtualTextureSystem::FlushCache), up to the page budget for runtime generated pages. */
static void ProduceInvalidatedTiles(FUpdateContext const& InContext, FRHICommandList& InRHICmdList, FVirtualTextureUpdater& InUpdater)
{
	TSet<FVirtualTextureLocalTileRequest>& MappedTilesToProduce = *InContext.MappedTilesToProduce;
	TSet<FVirtualTextureLocalTileRequest> DeferredTilesToProduce;

	// Only take runtime generated page budget into account since we expect that only runtime generated pages should have been dirtied.
	const int32 NumPagesProduced = SubmitRequestsFromLocalTileRequests(InContext, InUpdater.Allocator, InRHICmdList, DeferredTilesToProduce, MappedTilesToProduce, EVTProducePageFlags::None, InUpdater.FeatureLevel, InUpdater.PageUploadBudgetRVT);
	InUpdater.PageUploadBudgetRVT = FMath::Max(InUpdater.PageUploadBudgetRVT - NumPagesProduced, 0);

	TRACE_COUNTER_SET_ALWAYS(VTSubmitMappedPageUpdates, MappedTilesToProduce.Num());

	// Tiles that were not produced are kept for the next frame.
	MappedTilesToProduce.Reset();
	MappedTilesToProduce.Append(DeferredTilesToProduce);
}

/** Passes the requests for more adaptive virtual texture resolution on, to be applied at the next FVirtualTextureSystem::SyncRegistry. */
static void QueueAdaptiveAllocationRequests(FUpdateContext const& InContext, FUniqueRequestList const& InRequestList)
{
	if (InRequestList.GetNumAdaptiveAllocationRequests() == 0)
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_QueueAdaptiveRequests);
	FAdaptiveVirtualTexture::QueuePackedAllocationRequests(InContext.System, MakeConstArrayView(&InRequestList.GetAdaptiveAllocationRequest(0), InRequestList.GetNumAdaptiveAllocationRequests()), InContext.Frame);
}

/** Sorts the load requests and drops the ones that are over the updater's remaining page budgets, which it then reduces. */
static void ThrottleLoadRequests(FUpdateContext const& InContext, FVirtualTextureUpdater& InUpdater)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_ThrottleLoadRequests);

	FUniqueRequestList* RequestList = InUpdater.MergedRequestList;
	const bool bSortByPriority = CVarVTSortTileRequestsByPriority.GetValueOnRenderThread() != 0;

	// Throttle the total number of requests during sort according to the remaining budget.
	// Note that we use distinct budgets for streaming and runtime generated pages, since they have difference performance characteristics.
	// We may want a higher budget for streaming pages so that I/O can be initiated as early as possible.

	// SVT budget of 0 is a special value that enables the old behavior where all pages are limited by a single budget.
	const bool bUseCombinedLimit = InUpdater.Settings.MaxSVTPageUploads == 0;

	RequestList->SortRequests(*InContext.Producers, InUpdater.Allocator, InUpdater.PageUploadBudgetRVT, InUpdater.PageUploadBudgetSVT, bUseCombinedLimit, bSortByPriority);

	// Subtract sorted request count from the remaining budgets.
	const int32 NumRequestsRVT = (int32)RequestList->GetNumNonStreamingLoadRequests();
	const int32 NumRequestsSVT = (int32)RequestList->GetNumLoadRequests() - (int32)RequestList->GetNumNonStreamingLoadRequests();
	check(NumRequestsSVT >= 0);
	InUpdater.PageUploadBudgetRVT = FMath::Max(InUpdater.PageUploadBudgetRVT - NumRequestsRVT, 0);
	InUpdater.PageUploadBudgetSVT = FMath::Max(InUpdater.PageUploadBudgetSVT - NumRequestsSVT, 0);
}

/**
 * Adds a load request, before the sort and throttle, for each streaming tile that came back pending in an earlier update and is not resident yet.
 * The producer answers from its finished data, so the page is produced without waiting for the tile to be requested again. No page table mapping is
 * added, the next request for the tile finds the page resident and maps it.
 */
static void AddPendingProduceRequests(FUpdateContext const& InContext, FVirtualTextureUpdater& InUpdater)
{
	if (!InUpdater.Settings.HasUpdateWindow() || InContext.PendingProduceTiles == nullptr)
	{
		return;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(AddPendingProduceRequests);

	FUniqueRequestList* RequestList = InUpdater.MergedRequestList;
	uint32 NumAdded = 0u;
	uint32 NumDropped = 0u;
	for (auto It = InContext.PendingProduceTiles->CreateIterator(); It; ++It)
	{
		FVirtualTextureSystem::FPendingProduceTile& Pending = It.Value();
		const uint32 Age = InContext.Frame - Pending.FrameRequested;
		if (Age == 0u)
		{
			continue;
		}
		const FVirtualTextureLocalTile Tile = Pending.Request.GetTile();
		FVirtualTextureProducer* Producer = InContext.Producers->FindProducer(Tile.GetProducerHandle());
		if (Age > PendingProduceMaxAge || Producer == nullptr)
		{
			It.RemoveCurrent();
			++NumDropped;
			continue;
		}

		// SubmitRequests takes every group outside the mask as resident. A group that was resident when the tile went pending can have been evicted
		// since, so the mask is built again from what is resident now, and the resident groups are touched so that this update keeps them.
		uint8 GroupMask = 0u;
		for (uint32 GroupIndex = 0u; GroupIndex < Producer->GetNumPhysicalGroups(); ++GroupIndex)
		{
			FTexturePagePool& PagePool = Producer->GetPhysicalSpaceForPhysicalGroup(GroupIndex)->GetPagePool();
			const uint32 pAddress = PagePool.FindPageAddress(Tile.GetProducerHandle(), (uint8)GroupIndex, Tile.Local_vAddress, Tile.Local_vLevel);
			if (pAddress == ~0u)
			{
				GroupMask |= (uint8)(1u << GroupIndex);
			}
			else
			{
				PagePool.UpdateUsage(InContext.Frame, (uint16)pAddress);
			}
		}
		if (GroupMask == 0u)
		{
			It.RemoveCurrent();
			continue;
		}

		// When the request list is full the tile stays pending for a later update.
		const bool bStreamingRequest = true;
		if (RequestList->AddLoadRequest(Pending.Request, GroupMask, PendingProduceRequestCount, bStreamingRequest) != 0xffff)
		{
			++NumAdded;
		}
	}

	TRACE_COUNTER_SET_ALWAYS(VTPendingProduceTiles, InContext.PendingProduceTiles->Num());
	TRACE_COUNTER_SET_ALWAYS(VTPendingProduceAdded, NumAdded);
	TRACE_COUNTER_SET_ALWAYS(VTPendingProduceDropped, NumDropped);
}

/** Produces mapped tiles that ask for a continuous update again, up to what is left of the page budget for runtime generated pages. */
/** Returns the number of pages produced. */
static int32 ProduceContinuousUpdates(FUpdateContext const& InContext, FRHICommandList& InRHICmdList, FVirtualTextureUpdater& InUpdater)
{
	// Don't take streaming page budget into account since they async load and likely won't be produced this frame.
	// Also we expect only runtime generated pages to need continous updates (since continuous updates are there to handle stale pages coming from rendering before ready etc).
	TSet<FVirtualTextureLocalTileRequest>& TilesToProduce = *InContext.ContinuousUpdateTilesToProduce;
	GetContinuousUpdatesToProduce(InUpdater.MergedRequestList, InUpdater.PageUploadBudgetRVT, InUpdater.Settings.MaxContinuousUpdates, TilesToProduce);

	// A continuous update that is not produced is dropped. The tile is picked again while it stays visible.
	TSet<FVirtualTextureLocalTileRequest>& DroppedTiles = *InContext.TransientCollectedTilesToProduce;
	const int32 NumPagesProduced = SubmitRequestsFromLocalTileRequests(InContext, InUpdater.Allocator, InRHICmdList, DroppedTiles, TilesToProduce, EVTProducePageFlags::ContinuousUpdate, InUpdater.FeatureLevel, 0);
	InUpdater.PageUploadBudgetRVT = FMath::Max(InUpdater.PageUploadBudgetRVT - NumPagesProduced, 0);

	TRACE_COUNTER_SET_ALWAYS(VTSubmitContinuousPageUpdates, TilesToProduce.Num());
	TilesToProduce.Reset();
	DroppedTiles.Reset();
	return NumPagesProduced;
}

/** Gathers requests from the GPU feedback buffer and from recorded request playback. */
static bool GatherFeedbackRequests(FUpdateContext const& InContext, FConcurrentLinearBulkObjectAllocator& Allocator, const FVirtualTextureUpdateSettings& Settings, const FVirtualTextureFeedback::FMapResult& FeedbackResult, FUniqueRequestList* MergedRequestList, double InLoadRequestEndSeconds)
{
	FUniquePageList* MergedUniquePageList = Allocator.Create<FUniquePageList>();
	MergedUniquePageList->Initialize();

	if (Settings.bEnableFeedback)
	{
		FFeedbackAnalysisParameters Parameters;
		Parameters.FeedbackBuffer = FeedbackResult.Data;
		Parameters.UniquePageList = MergedUniquePageList;
		Parameters.FeedbackSize = FeedbackResult.Size;

		FeedbackAnalysisTask(Parameters);
	}

#if WITH_EDITOR
	// If we're are recording page requests, then copy off pages to the recording buffer.
	InContext.System->RecordFeedbackPages(MergedUniquePageList);
#endif

	// Add any page requests from recording playback.
	if (InContext.PageRequestPlaybackBuffer->Num() > 0)
	{
		if (Settings.bEnablePlayback)
		{
			float LevelBias = CVarVTPlaybackMipBias.GetValueOnRenderThread();
			LevelBias += UTexture2D::GetGlobalMipMapLODBias();
			if (Settings.PlaybackViewSize.X > 0 && Settings.PlaybackViewSize.Y > 0)
			{
				LevelBias += FMath::Log2(FMath::Max3((float)(*InContext.PageRequestCaptureResolution).X / (float)Settings.PlaybackViewSize.X, (float)(*InContext.PageRequestCaptureResolution).Y / (float)Settings.PlaybackViewSize.Y, 1.f));
			}

			FAddRequestedTilesParameters Parameters;
			Parameters.ViewLevelBias = FMath::RoundToInt(FMath::Max(LevelBias, 0.f));
			Parameters.RequestBuffer = InContext.PageRequestPlaybackBuffer->GetData();
			Parameters.NumRequests = InContext.PageRequestPlaybackBuffer->Num();
			Parameters.UniquePageList = Allocator.Create<FUniquePageList>();
			Parameters.UniquePageList->Initialize();

			AddRequestedTilesTask(InContext, Parameters);
			MergedUniquePageList->MergePages(Parameters.UniquePageList);
		}

		InContext.PageRequestPlaybackBuffer->Reset(0);
		(*InContext.PageRequestCaptureResolution) = FIntPoint::ZeroValue;
	}

	// If we are time slicing GatherRequests then sort the pages to ensure that we only skip lower priority work.
	if (Settings.MaxGatherTime > 0 || InLoadRequestEndSeconds > 0.0)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(VirtualTexture_SortPages);
		MergedUniquePageList->SortPages();
	}

	// Pages from feedback buffer were generated several frames ago, so they may no longer be valid for newly allocated VTs
	static uint32 PendingFrameDelay = 3u;
	if (InContext.Frame >= PendingFrameDelay)
	{
		return GatherPageRequests(InContext, MergedRequestList, MergedUniquePageList, InContext.Frame - PendingFrameDelay, Settings, InLoadRequestEndSeconds).bCutAtFirstPage;
	}
	return false;
}

/** Gathers load requests for the tiles that were locked since the last update and are not resident. */
static void GatherLockedTileRequests(FUpdateContext const& InContext, FUniqueRequestList* MergedRequestList)
{
	for (const FVirtualTextureLocalTile& Tile : *InContext.TilesToLock)
	{
		const FVirtualTextureProducerHandle ProducerHandle = Tile.GetProducerHandle();
		const FVirtualTextureProducer* Producer = InContext.Producers->FindProducer(ProducerHandle);
		checkSlow(InContext.TileLocks->IsLocked(Tile));
		if (Producer)
		{
			uint8 ProducerLayerMaskToLoad = 0u;
			for (uint32 ProducerLayerIndex = 0u; ProducerLayerIndex < Producer->GetNumTextureLayers(); ++ProducerLayerIndex)
			{
				uint32 GroupIndex = Producer->GetPhysicalGroupIndexForTextureLayer(ProducerLayerIndex);
				FVirtualTexturePhysicalSpace* PhysicalSpace = Producer->GetPhysicalSpaceForPhysicalGroup(GroupIndex);
				FTexturePagePool& PagePool = PhysicalSpace->GetPagePool();
				const uint32 pAddress = PagePool.FindPageAddress(ProducerHandle, GroupIndex, Tile.Local_vAddress, Tile.Local_vLevel);
				if (pAddress == ~0u)
				{
					ProducerLayerMaskToLoad |= (1u << ProducerLayerIndex);
				}
				else
				{
					PagePool.Lock(pAddress);
				}
			}

			if (ProducerLayerMaskToLoad != 0u)
			{
				const bool bStreamingRequest = Producer->GetVirtualTexture()->IsPageStreamed(Tile.Local_vLevel, Tile.Local_vAddress);
				EVTProducerPriority ProducerPriority = Producer->GetDescription().Priority;
				FVirtualTextureLocalTileRequest TileRequest(Tile, ProducerPriority, EVTInvalidatePriority::Normal);
				const uint16 LoadRequestIndex = MergedRequestList->LockLoadRequest(TileRequest, ProducerLayerMaskToLoad, bStreamingRequest);
				if (LoadRequestIndex == 0xffff)
				{
					// Overflowed the request list...try to lock the tile again next frame
					InContext.TilesToLockForNextFrame->Add(Tile);
				}
			}
		}
	}
	InContext.TilesToLock->Reset();
}

/** Gathers requests for tiles that were requested directly this frame, see FVirtualTextureSystem::RequestTiles. */
static void GatherPackedTileRequests(FUpdateContext const& InContext, FConcurrentLinearBulkObjectAllocator& Allocator, const FVirtualTextureUpdateSettings& Settings, FUniqueRequestList* MergedRequestList)
{
	TArray<uint32> PackedTiles;
	if ((*InContext.RequestedPackedTiles).Num() > 0)
	{
		PackedTiles = MoveTemp((*InContext.RequestedPackedTiles));
		(*InContext.RequestedPackedTiles).Reset();
	}

	if (PackedTiles.Num() > 0)
	{
		// Collect explicitly requested tiles
		// These tiles are generated on the current frame, so they are collected/processed in a separate list
		FUniquePageList* RequestedPageList = Allocator.Create<FUniquePageList>();
		RequestedPageList->Initialize();
		for (uint32 Tile : PackedTiles)
		{
			RequestedPageList->Add(Tile, 0xffff);
		}
		GatherPageRequests(InContext, MergedRequestList, RequestedPageList, InContext.Frame, Settings, 0.0);
	}
}

/** The legacy time limits, measured from now. Used when the update has no window. */
static FSubmitDeadline MakeLegacySubmitDeadline(FVirtualTextureUpdateSettings const& InSettings, std::atomic<bool> const* InEarlyOutRequested)
{
	const double Now = FPlatformTime::Seconds();
	FSubmitDeadline Deadline;
	Deadline.EndSeconds = InSettings.MaxSubmitTime > 0.0f ? Now + InSettings.MaxSubmitTime : 0.0;
	Deadline.EarlyOutSeconds = InSettings.MinSubmitAsyncEarlyOutTime > 0.0f ? Now + InSettings.MinSubmitAsyncEarlyOutTime : 0.0;
	Deadline.EarlyOutRequested = InEarlyOutRequested;
	return Deadline;
}

/** The deadline of the update task's Submit. */
static FSubmitDeadline MakeSubmitDeadline(FVirtualTextureUpdater& InUpdater)
{
	if (InUpdater.WindowEndSeconds <= 0.0)
	{
		return MakeLegacySubmitDeadline(InUpdater.Settings, &InUpdater.bEarlyOutRequested);
	}
	// No early out in window mode: the window already ends the work, and cutting at the floor whenever the render thread waits halved production.
	FSubmitDeadline Deadline;
	Deadline.EndSeconds = InUpdater.WindowEndSeconds;
	Deadline.bStreamingOnly = true;
	return Deadline;
}

void GatherAndSubmitFeedbackRequests(FUpdateContext const& InContext, FRHICommandList& InRHICmdList, FVirtualTextureUpdater& InUpdater)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::GatherAndSubmitRequests);

	InUpdater.MergedRequestList = InUpdater.Allocator.Create<FUniqueRequestList>(InUpdater.Allocator);
	InUpdater.MergedRequestList->Initialize();

	// Explicit requests (locked and packed tiles) are never cut, only pages from feedback, which come back in a later frame.
	const bool bHasPlaybackPages = InUpdater.Settings.bEnablePlayback && InContext.PageRequestPlaybackBuffer->Num() > 0;
	const double LoadRequestEndSeconds = ComputeGatherLoadRequestEnd(InUpdater.WindowEndSeconds, InUpdater.GatherEndSeconds, bHasPlaybackPages);
	InUpdater.bGatherCutAtStart = GatherFeedbackRequests(InContext, InUpdater.Allocator, InUpdater.Settings, InUpdater.FeedbackMapResult, InUpdater.MergedRequestList, LoadRequestEndSeconds);
	GatherLockedTileRequests(InContext, InUpdater.MergedRequestList);
	GatherPackedTileRequests(InContext, InUpdater.Allocator, InUpdater.Settings, InUpdater.MergedRequestList);

	// Tiles invalidated since the last update go first, then the gathered requests take what is left of the page budget.
	QueueAdaptiveAllocationRequests(InContext, *InUpdater.MergedRequestList);
	ProduceInvalidatedTiles(InContext, InRHICmdList, InUpdater);
	AddPendingProduceRequests(InContext, InUpdater); // Before the sort: it reallocates the request arrays at the sorted size
	ThrottleLoadRequests(InContext, InUpdater);
	const FSubmitRequestsStats SubmitStats = SubmitRequests(InContext, InRHICmdList, InUpdater.FeatureLevel, InUpdater.Allocator, InUpdater.Settings, *InUpdater.MergedRequestList, MakeSubmitDeadline(InUpdater));

	if (InUpdater.Settings.bAdaptiveUpdateWindow && InUpdater.WindowEndSeconds > 0.0)
	{
		FUpdateBudgetState& BudgetState = *InContext.BudgetState;
		BudgetState.SubmitEssentialSeconds = SmoothValue(BudgetState.SubmitEssentialSeconds, SubmitStats.EssentialSeconds, BudgetState.bHasSubmitEssentialSeconds);
		BudgetState.bHasSubmitEssentialSeconds = true;

		TRACE_COUNTER_SET_ALWAYS(VTSubmitReserveMs, (InUpdater.WindowEndSeconds - InUpdater.GatherEndSeconds) * 1000.0);
		TRACE_COUNTER_SET_ALWAYS(VTSubmitEssentialMs, SubmitStats.EssentialSeconds * 1000.0f);
		TRACE_COUNTER_SET_ALWAYS(VTGeneratedPagesBudget, InUpdater.GeneratedPageBudget);
		TRACE_COUNTER_SET_ALWAYS(VTGeneratedPagesUsed, InUpdater.GeneratedPageBudget - InUpdater.PageUploadBudgetRVT);
	}

	// Reset the request list for the gather in GatherAndSubmitFrameRequests.
	// With a window the continuous updates are produced here from what the generated budget leaves, instead of in the second Submit.
	const bool bFrameRequestsInTask = InUpdater.bAsyncTaskAllowed && InUpdater.Settings.HasUpdateWindow();
	if (bFrameRequestsInTask)
	{
		const int32 NumContinuousUpdates = ProduceContinuousUpdates(InContext, InRHICmdList, InUpdater);
		TRACE_COUNTER_SET_ALWAYS(VTContinuousUpdatesUsed, NumContinuousUpdates);
	}

	const bool bResetContinousUpdates = bFrameRequestsInTask;
	InUpdater.MergedRequestList->Reset(bResetContinousUpdates);
}

void GatherAndSubmitFrameRequests(FUpdateContext const& InContext, FRHICommandList& InRHICmdList, FVirtualTextureUpdater& InUpdater)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FVirtualTextureSystem::GatherAndSubmitRequests);

	// Locked tiles that arrived during the frame cannot wait. Packed tile requests can, they are taken by the next update task where the window bounds them.
	const bool bFrameRequestsInTask = InUpdater.bAsyncTaskAllowed && InUpdater.Settings.HasUpdateWindow();

	// We only need to gather remaining requests if an async task was used early in the frame.
	if (InUpdater.bAsyncTaskAllowed)
	{
		GatherLockedTileRequests(InContext, InUpdater.MergedRequestList);
		if (!bFrameRequestsInTask)
		{
			GatherPackedTileRequests(InContext, InUpdater.Allocator, InUpdater.Settings, InUpdater.MergedRequestList);
		}
	}

	// The requests made during the frame take what is left of the page budget, and continuous updates use any that remains after that.
	QueueAdaptiveAllocationRequests(InContext, *InUpdater.MergedRequestList);
	ThrottleLoadRequests(InContext, InUpdater);
	if (!bFrameRequestsInTask)
	{
		const int32 NumContinuousUpdates = ProduceContinuousUpdates(InContext, InRHICmdList, InUpdater);
		TRACE_COUNTER_SET_ALWAYS(VTContinuousUpdatesUsed, NumContinuousUpdates);
	}
	// In window mode this Submit runs on the render thread after the wait and takes what arrived during the frame, so it has no deadline to drop work by.
	const FSubmitDeadline Deadline = InUpdater.WindowEndSeconds > 0.0 ? FSubmitDeadline() : MakeLegacySubmitDeadline(InUpdater.Settings, &InUpdater.bEarlyOutRequested);
	SubmitRequests(InContext, InRHICmdList, InUpdater.FeatureLevel, InUpdater.Allocator, InUpdater.Settings, *InUpdater.MergedRequestList, Deadline);
}

void GatherTileRequests(FUpdateContext const& InContext, FConcurrentLinearBulkObjectAllocator& InAllocator, FVirtualTextureUpdateSettings const& InSettings, TConstArrayView<uint32> InPackedTiles, FUniqueRequestList* InOutRequestList)
{
	FUniquePageList* UniquePageList = InAllocator.Create<FUniquePageList>();
	UniquePageList->Initialize();
	for (const uint32 Tile : InPackedTiles)
	{
		UniquePageList->Add(Tile, 0xffff);
	}

	GatherLockedTileRequests(InContext, InOutRequestList);
	GatherPageRequests(InContext, InOutRequestList, UniquePageList, InContext.Frame, InSettings, 0.0);
}

} // namespace UE::VirtualTextureUpdate

void FVirtualTextureSystem::MapNewAllocatedVTs()
{
	for (int32 Index = 0; Index < AllocatedVTsToMap.Num();)
	{
		IAllocatedVirtualTexture* AllocatedVT = AllocatedVTsToMap[Index];
		if (!AllocatedVT->TryMapLockedTiles(this))
		{
			++Index;
			continue;
		}

		AllocatedVTsToMap.RemoveAtSwap(Index, EAllowShrinking::No);
		AllocatedVT->bIsWaitingToMap = false;
	}

	AllocatedVTsToMap.Shrink();
}
