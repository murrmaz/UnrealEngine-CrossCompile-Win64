// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VirtualTextureChunkDDCStreaming.h"

#if WITH_EDITOR

#include "Algo/StableSort.h"
#include "DerivedDataCache.h"
#include "DerivedDataCacheKey.h"
#include "DerivedDataChunk.h"
#include "DerivedDataRequestOwner.h"
#include "Memory/SharedBuffer.h"
#include "Misc/StringBuilder.h"
#include "RenderingThread.h"
#include "VirtualTextureChunkManager.h"
#include "VT/VirtualTextureBuiltData.h"


static bool GVirtualTextureStreamTilesFromDDC = false;
static FAutoConsoleVariableRef CVarVirtualTextureStreamTilesFromDDC(
	TEXT("r.VT.StreamTilesFromDDC"),
	GVirtualTextureStreamTilesFromDDC,
	TEXT("Stream virtual texture tiles directly out of DDC2 as byte ranges of their chunk.\n")
	TEXT("When disabled, whole chunks are pulled from DDC and cached as files under DerivedDataCache/VT instead."),
	ECVF_RenderThreadSafe
);

static int32 GVirtualTextureDDCMaxBatchSize = 512;
static FAutoConsoleVariableRef CVarVirtualTextureDDCMaxBatchSize(
	TEXT("r.VT.DDCMaxBatchSize"),
	GVirtualTextureDDCMaxBatchSize,
	TEXT("Maximum number of virtual texture tile requests to accumulate before issuing them to DDC.\n")
	TEXT("Larger batches give the cache stores more opportunity to share a decompressed block between tiles."),
	ECVF_RenderThreadSafe
);

/**
 * Stream over a byte range that a DDC request fills in later.
 * The buffer is published by the DDC completion callback before the graph event is dispatched, and only read by tasks that wait on that event.
 */
class FVirtualTextureDDCReadStream final : public IMemoryReadStream
{
public:
	FVirtualTextureDDCReadStream(const uint64 InSize, FGraphEventRef const& InCompletionEvent)
		: CompletionEvent(InCompletionEvent)
		, ExpectedSize(int64(InSize))
	{
	}

	/** Publishes the fetched range and releases anything waiting on it. Called once, from the DDC callback. */
	void Complete(FSharedBuffer&& InData)
	{
		Data = MoveTemp(InData);
		bFailed = Data.GetSize() < uint64(ExpectedSize);
		CompletionEvent->DispatchSubsequents();
	}

	/** Marks the read as failed and releases anything waiting on it, so a dropped request never strands a transcode task. */
	void CompleteWithFailure()
	{
		bFailed = true;
		CompletionEvent->DispatchSubsequents();
	}

	virtual const void* Read(int64& OutSize, int64 InOffset, int64 InSize) override
	{
		if (bFailed || InOffset < 0 || InSize < 0 || InOffset + InSize > int64(Data.GetSize()))
		{
			OutSize = 0;
			return nullptr;
		}

		OutSize = InSize;
		return static_cast<const uint8*>(Data.GetData()) + InOffset;
	}

	virtual int64 GetSize() override
	{
		return ExpectedSize;
	}

private:
	FSharedBuffer Data;
	FGraphEventRef CompletionEvent;
	int64 ExpectedSize = 0;
	bool bFailed = false;
};

FVirtualTextureChunkDDCStreamer::FVirtualTextureChunkDDCStreamer()
{
	RequestOwner = MakeUnique<UE::DerivedData::FRequestOwner>(UE::DerivedData::EPriority::Low);
	HighPriorityRequestOwner = MakeUnique<UE::DerivedData::FRequestOwner>(UE::DerivedData::EPriority::Highest);
}

FVirtualTextureChunkDDCStreamer::~FVirtualTextureChunkDDCStreamer()
{
	WaitForPendingRequests();
}

bool FVirtualTextureChunkDDCStreamer::IsEnabled()
{
	return GVirtualTextureStreamTilesFromDDC;
}

bool FVirtualTextureChunkDDCStreamer::CanStreamChunk(FVirtualTextureDataChunk const& InChunk)
{
	return !InChunk.DerivedDataKey.IsEmpty();
}

FVTDataAndStatus FVirtualTextureChunkDDCStreamer::ReadChunkRange(
	FGraphEventArray& OutCompletionEvents,
	FVirtualTextureDataChunk const& InChunk,
	FName const& InOwnerName,
	const uint64 InOffset,
	const uint64 InSize,
	const EVTRequestPagePriority InPriority)
{
	using namespace UE::DerivedData;

	check(IsInParallelRenderingThread());
	check(!InChunk.DerivedDataKey.IsEmpty());

	FGraphEventRef CompletionEvent = FGraphEvent::CreateGraphEvent();
	TRefCountPtr<FVirtualTextureDDCReadStream> Stream(new FVirtualTextureDDCReadStream(InSize, CompletionEvent));

	FCacheGetChunkRequest Request;
	Request.Name = InOwnerName.ToString();
	Request.Key = ConvertLegacyCacheKey(InChunk.DerivedDataKey);
	// VT chunks are stored as cache values rather than records, so the value ID stays null.
	Request.RawOffset = InOffset;
	Request.RawSize = InSize;

	OutCompletionEvents.Add(CompletionEvent);

	if (InPriority == EVTRequestPagePriority::High)
	{
		// High priority tiles are wanted this frame, so issue on their own rather than waiting for the flush.
		// The render thread goes on to block on the completion event in FVirtualTextureSystem::SubmitRequests, so these must not sit behind the batch.
		Request.UserData = 0;

		TArray<TRefCountPtr<FVirtualTextureDDCReadStream>> Streams;
		Streams.Add(Stream);
		IssueRequests(MakeArrayView(&Request, 1), MoveTemp(Streams), InPriority);

		return FVTDataAndStatus(EVTRequestPageStatus::Pending, IMemoryReadStreamRef(Stream.GetReference()));
	}

	Request.UserData = uint64(PendingRequests.Num());
	PendingRequests.Add(MoveTemp(Request));
	PendingStreams.Add(Stream);
	PendingRequestFrame = GFrameNumberRenderThread;

	if (PendingRequests.Num() >= FMath::Max(GVirtualTextureDDCMaxBatchSize, 1))
	{
		Flush();
	}

	return FVTDataAndStatus(EVTRequestPageStatus::Pending, IMemoryReadStreamRef(Stream.GetReference()));
}

void FVirtualTextureChunkDDCStreamer::Flush()
{
	using namespace UE::DerivedData;

	// No thread check here, this also runs from shutdown after the rendering thread has gone away.
	if (PendingRequests.IsEmpty())
	{
		return;
	}

	// Sort by key then offset so consecutive requests can share a decompressed block.
	TArray<int32> Order;
	Order.SetNumUninitialized(PendingRequests.Num());
	for (int32 Index = 0; Index < Order.Num(); ++Index)
	{
		Order[Index] = Index;
	}
	Algo::StableSort(Order, [this](const int32 A, const int32 B)
	{
		return TChunkLess()(PendingRequests[A], PendingRequests[B]);
	});

	TArray<FCacheGetChunkRequest> SortedRequests;
	TArray<TRefCountPtr<FVirtualTextureDDCReadStream>> SortedStreams;
	SortedRequests.Reserve(Order.Num());
	SortedStreams.Reserve(Order.Num());
	for (const int32 Index : Order)
	{
		FCacheGetChunkRequest& Request = SortedRequests.Add_GetRef(MoveTemp(PendingRequests[Index]));
		Request.UserData = uint64(SortedStreams.Num());
		SortedStreams.Add(MoveTemp(PendingStreams[Index]));
	}

	PendingRequests.Reset();
	PendingStreams.Reset();

	IssueRequests(SortedRequests, MoveTemp(SortedStreams), EVTRequestPagePriority::Normal);
}

void FVirtualTextureChunkDDCStreamer::IssueRequests(
	TConstArrayView<UE::DerivedData::FCacheGetChunkRequest> InRequests,
	TArray<TRefCountPtr<FVirtualTextureDDCReadStream>>&& InStreams,
	const EVTRequestPagePriority InPriority)
{
	using namespace UE::DerivedData;

	check(InRequests.Num() == InStreams.Num());
	if (InRequests.IsEmpty())
	{
		return;
	}

	// Report how much the cache has to decompress to serve these reads.
	// Requests are sorted by key then offset, so walking them once is enough to count the distinct blocks touched.
	{
		// BlockSize should match the block size FVirtualTextureDataChunk::StoreInDerivedDataCache passes to FValue::Compress().
		// Note that stale DDC data may have a different chunk size and there is no way to determine that.
		const uint64 BlockSize = 64 * 1024;
		uint64 BytesRequested = 0;
		uint64 BlocksTouched = 0;
		FCacheKey LastKey;
		// Highest block already counted for LastKey (MAX_uint64 before the first request of a run).
		uint64 LastCountedBlock = MAX_uint64;
		for (FCacheGetChunkRequest const& Request : InRequests)
		{
			if (Request.RawSize == 0)
			{
				continue;
			}

			BytesRequested += Request.RawSize;

			if (Request.Key != LastKey)
			{
				LastKey = Request.Key;
				LastCountedBlock = MAX_uint64;
			}

			const uint64 FirstBlock = Request.RawOffset / BlockSize;
			const uint64 LastBlock = (Request.RawOffset + Request.RawSize - 1) / BlockSize;
			// Requests can nest so count only the blocks this request reaches past what we have already covered.
			const uint64 FirstUncountedBlock = (LastCountedBlock == MAX_uint64) ? FirstBlock : FMath::Max(FirstBlock, LastCountedBlock + 1);
			if (LastBlock >= FirstUncountedBlock)
			{
				BlocksTouched += (LastBlock + 1) - FirstUncountedBlock;
				LastCountedBlock = LastBlock;
			}
		}

		VT_PAGING_STAT_ADD(NumDDCBatches, 1);
		VT_PAGING_STAT_ADD(NumDDCRequests, InRequests.Num());
		VT_PAGING_STAT_ADD(DDCBytesRequested, BytesRequested);
		VT_PAGING_STAT_ADD(DDCBytesDecompressed, BlocksTouched * BlockSize);
	}

	FRequestOwner& Owner = (InPriority == EVTRequestPagePriority::High) ? *HighPriorityRequestOwner : *RequestOwner;
	
	FRequestBarrier Barrier(Owner); // Critical section on the owner. It does not constrain ordering.
	GetCache().GetChunks(InRequests, Owner,
		[Streams = MoveTemp(InStreams)](FCacheGetChunkResponse&& Response)
		{
			FVirtualTextureDDCReadStream* Stream = Streams[int32(Response.UserData)].GetReference();
			if (Response.Status == EStatus::Ok)
			{
				Stream->Complete(MoveTemp(Response.RawData));
				return;
			}

			VT_PAGING_STAT_ADD(NumDDCRequestsFailed, 1);
			UE_LOGF(LogVirtualTexturing, Warning, "DDC request failed for '%ls'.", *Response.Name);
			Stream->CompleteWithFailure();
		});
}

void FVirtualTextureChunkDDCStreamer::FlushIfNewFrame()
{
	if (!PendingRequests.IsEmpty() && PendingRequestFrame != GFrameNumberRenderThread)
	{
		Flush();
	}
}

void FVirtualTextureChunkDDCStreamer::WaitForPendingRequests()
{
	Flush();
	if (RequestOwner.IsValid())
	{
		RequestOwner->Wait();
	}
	if (HighPriorityRequestOwner.IsValid())
	{
		HighPriorityRequestOwner->Wait();
	}
}

FVirtualTextureChunkDDCStreamer& GetVirtualTextureChunkDDCStreamer()
{
	static FVirtualTextureChunkDDCStreamer Streamer;
	return Streamer;
}

#endif // WITH_EDITOR
