// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "CoreMinimal.h"
#include "VT/UploadingVirtualTexture.h"

struct FVirtualTextureDataChunk;
class FVirtualTextureDDCReadStream;

namespace UE::DerivedData
{
	struct FCacheGetChunkRequest;
	class FRequestOwner;
}

/**
 * Streams virtual texture tile data straight out of DDC2 in the editor.
 * Render thread only, apart from the DDC completion callbacks.
 * Normal priority requests are accumulated for the frame and issued as one batch. High priority requests bypass the batch.
 */
class FVirtualTextureChunkDDCStreamer
{
public:
	FVirtualTextureChunkDDCStreamer();
	~FVirtualTextureChunkDDCStreamer();

	/** True while tiles should be streamed from DDC rather than through the legacy disk chunk cache. */
	static bool IsEnabled();

	/** True if this chunk can be served from DDC. */
	static bool CanStreamChunk(FVirtualTextureDataChunk const& InChunk);

	/**
	 * Requests a byte range of a chunk.
	 * The returned stream holds no data until the events added to OutCompletionEvents have completed.
	 * A failed request still completes its event, and the stream then reports the read as failed.
	 */
	FVTDataAndStatus ReadChunkRange(
		FGraphEventArray& OutCompletionEvents,
		FVirtualTextureDataChunk const& InChunk,
		FName const& InOwnerName,
		const uint64 InOffset,
		const uint64 InSize,
		const EVTRequestPagePriority InPriority);

	/** Issues any accumulated requests. Safe to call when nothing is pending. */
	void Flush();

	/** Issues accumulated requests if they were gathered on an earlier frame. */
	void FlushIfNewFrame();

	/** Waits for all in flight requests to complete or cancel. Called on shutdown. */
	void WaitForPendingRequests();

private:
	/**
	 * Sends a set of requests to DDC.
	 * The streams are moved from, because the completion callback holds them to keep each destination alive until its request completes.
	 */
	void IssueRequests(
		TConstArrayView<UE::DerivedData::FCacheGetChunkRequest> InRequests,
		TArray<TRefCountPtr<FVirtualTextureDDCReadStream>>&& InStreams,
		const EVTRequestPagePriority InPriority);

	/** Normal priority requests gathered so far this frame to be sent as one batch by Flush(). */
	TArray<UE::DerivedData::FCacheGetChunkRequest> PendingRequests;

	/** Destination stream for each pending request, indexed by the request's UserData. Holds the only reference until the request completes. */
	TArray<TRefCountPtr<FVirtualTextureDDCReadStream>> PendingStreams;

	/** Owner for batched requests. Also owns the completion callbacks, so it outlives every request it issued. */
	TUniquePtr<UE::DerivedData::FRequestOwner> RequestOwner;

	/** Owner for high priority requests, which the render thread goes on to block against in FVirtualTextureSystem::SubmitRequests. */
	TUniquePtr<UE::DerivedData::FRequestOwner> HighPriorityRequestOwner;

	/** Frame the pending requests were gathered on, used to bound how long a request sits in the batch. */
	uint32 PendingRequestFrame = 0u;
};

/** Global streamer instance. Created on first use. */
FVirtualTextureChunkDDCStreamer& GetVirtualTextureChunkDDCStreamer();

#endif // WITH_EDITOR
