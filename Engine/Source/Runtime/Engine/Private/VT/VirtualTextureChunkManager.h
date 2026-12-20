// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RenderGraphFwd.h"
#include "RHIFwd.h"
#include "ContentStreaming.h"
#include "VirtualTextureUploadCache.h"
#include "VirtualTextureTranscodeCache.h"
#include "ProfilingDebugging/CountersTrace.h"

#include <atomic>

class FUploadingVirtualTexture;
struct FVTRequestPageResult;
class ULevel;
union FVirtualTextureProducerHandle;
struct FVTProduceTargetLayer;

DECLARE_STATS_GROUP(TEXT("Virtual Texturing Paging"), STATGROUP_VTP, STATCAT_Advanced);

#if COUNTERSTRACE_ENABLED
/**
 * Paging events, counted where they happen on any thread while the counters are traced. The streaming manager emits them once per render
 * frame as the Unreal Insights counters VirtualTexturing/Paging/..., and resets them.
 */
struct FVirtualTexturePagingStats
{
	std::atomic<int64> NumUploads = 0;
	std::atomic<int64> NumReadsInBackoff = 0;
	std::atomic<int64> NumTranscodesDropped = 0;
	std::atomic<int64> NumTranscodesDiscarded = 0;
	std::atomic<int64> NumTranscodesRetired = 0;
	std::atomic<int64> NumDDCBatches = 0;
	std::atomic<int64> NumDDCRequests = 0;
	std::atomic<int64> NumDDCRequestsFailed = 0;
	std::atomic<int64> DDCBytesRequested = 0;
	std::atomic<int64> DDCBytesDecompressed = 0;
	std::atomic<int64> IOBytesRequested = 0;
};
extern FVirtualTexturePagingStats GVirtualTexturePagingStats;
#define VT_PAGING_STAT_ADD(Name, Value) \
	do \
	{ \
		if (UE_TRACE_CHANNELEXPR_IS_ENABLED(CountersChannel)) \
		{ \
			GVirtualTexturePagingStats.Name.fetch_add((int64)(Value), std::memory_order_relaxed); \
		} \
	} while (false)
#else
#define VT_PAGING_STAT_ADD(Name, Value)
#endif

struct FVirtualTextureChunkStreamingManager final  : public IStreamingManager
{
public:
	FVirtualTextureChunkStreamingManager();
	virtual ~FVirtualTextureChunkStreamingManager();

	// IStreamingManager interface
	ENGINE_API void UpdateResourceStreaming(float DeltaTime, bool bProcessEverything = false) override;
	virtual int32 BlockTillAllRequestsFinished(float TimeLimit = 0.0f, bool bLogResults = false) override;
	virtual void CancelForcedResources() override;
	virtual void NotifyLevelChange() override {}
	virtual void SetDisregardWorldResourcesForFrames(int32 NumFrames) override {}
	virtual void AddLevel(class ULevel* Level) override {}
	virtual void RemoveLevel(class ULevel* Level) override {}
	virtual void NotifyLevelOffset(class ULevel* Level, const FVector& Offset) override {}
	// End IStreamingManager interface

	FVTRequestPageResult RequestTile(FRHICommandListBase& RHICmdList, FUploadingVirtualTexture* VTexture, const FVirtualTextureProducerHandle& ProducerHandle, uint8 LayerMask, uint8 vLevel, uint32 vAddress, EVTRequestPagePriority Priority);
	IVirtualTextureFinalizer* ProduceTile(FRHICommandListBase& RHICmdList, uint32 SkipBorderSize, uint8 NumLayers, uint8 LayerMask, uint64 RequestHandle, const FVTProduceTargetLayer* TargetLayers);
	void GatherProducePageDataTasks(FVirtualTextureProducerHandle const& ProducerHandle, FGraphEventArray& InOutTasks) const;
	void GatherProducePageDataTasks(uint64 RequestHandle, FGraphEventArray& InOutTasks) const;

private:
	FVirtualTextureUploadCache UploadCache;
	FVirtualTextureTranscodeCache TranscodeCache;
};
