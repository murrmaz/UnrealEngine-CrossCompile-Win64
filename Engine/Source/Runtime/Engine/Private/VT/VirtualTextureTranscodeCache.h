// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/HashTable.h"
#include "Misc/MemoryReadStream.h"
#include "PixelFormat.h"
#include "Templates/SharedPointer.h"
#include "VirtualTextureUploadCache.h"
#include "VT/FlatHashMap.h"

class FUploadingVirtualTexture;
class FVirtualTextureCodec;
struct FVirtualTextureBuiltData;

/**
 * Decode result for a single transcode task, shared between the task and its cache entry.
 * Heap allocated rather than stored inline on the entry because the task list can reallocate on the render thread while
 * a transcode task is still running on a worker thread.
 */
struct FVTTranscodeTaskStatus
{
	std::atomic<bool> bDecodeFailed { false };
};

using FVTTranscodeStatusRef = TSharedRef<FVTTranscodeTaskStatus, ESPMode::ThreadSafe>;

struct FVTTranscodeParams
{
	IMemoryReadStreamRef Data;
	const FVirtualTextureCodec* Codec;
	const FVirtualTextureBuiltData* VTData;
	uint32 ChunkIndex;
	uint32 vAddress;
	uint8 vLevel;
	uint8 LayerMask;
};

union FVTTranscodeTileHandle
{
	explicit FVTTranscodeTileHandle(uint64 InPacked = 0u) : PackedData(InPacked) {}
	FVTTranscodeTileHandle(uint32 InIndex, uint32 InMagic) : Index(InIndex), Magic(InMagic) {}

	inline bool IsValid() const { return PackedData != 0u; }

	uint64 PackedData;
	struct
	{
		uint32 Index;
		uint32 Magic;
	};
};
static_assert(sizeof(FVTTranscodeTileHandle) == sizeof(uint64), "");

struct FVTTranscodeKey
{
	union
	{
		uint64 Key;
		struct
		{
			uint32 ProducerID;
			uint32 vAddress : 24;
			uint32 vLevel : 4;
			uint32 LayerMask : 4;
		};
	};
};

struct FVTTranscodeTileHandleAndStatus
{
	FVTTranscodeTileHandleAndStatus() {}
	FVTTranscodeTileHandleAndStatus(const FVTTranscodeTileHandle& InHandle, bool InComplete, bool bInDecodeFailed)
		: Handle(InHandle), IsComplete(InComplete), bDecodeFailed(bInDecodeFailed) {}

	FVTTranscodeTileHandle Handle;
	bool IsComplete = false;
	/** Only meaningful when IsComplete. True if any layer of the tile failed to decode, so the staged data is unusable. */
	bool bDecodeFailed = false;
};

class FVirtualTextureTranscodeCache
{
public:
	FVirtualTextureTranscodeCache();

	static FVTTranscodeKey GetKey(const FVirtualTextureProducerHandle& ProducerHandle, uint8 LayerMask, uint8 vLevel, uint32 vAddress);

	FVTTranscodeTileHandleAndStatus FindTask(const FVTTranscodeKey& InKey) const;

	FVTTranscodeTileHandle SubmitTask(
		FRHICommandListBase& RHICmdList,
		FVirtualTextureUploadCache& InUploadCache,
		const FVTTranscodeKey& InKey,
		const FVirtualTextureProducerHandle& InProducerHandle,
		const FVTTranscodeParams& InParams,
		const FGraphEventArray* InPrerequisites = NULL);

	bool IsTaskFinished(FVTTranscodeTileHandle InHandle) const;
	void WaitTaskFinished(FVTTranscodeTileHandle InHandle) const;
	const FVTUploadTileHandle* AcquireTaskResult(FVTTranscodeTileHandle InHandle);

	/**
	 * Discards a completed task and releases its staging buffers without uploading them.
	 * Use for a task whose data is unusable, so the tile is requested again rather than being cached in a bad state.
	 */
	void RetireTask(FRHICommandListBase& RHICmdList, FVirtualTextureUploadCache& InUploadCache, FVTTranscodeTileHandle InHandle);

	FGraphEventRef GetTaskEvent(FVTTranscodeTileHandle InHandle) const;
	void GatherProducePageDataTasks(FVirtualTextureProducerHandle const& ProducerHandle, FGraphEventArray& InOutTasks) const;

	void RetireOldTasks(FRHICommandListBase& RHICmdList, FVirtualTextureUploadCache& InUploadCache);

	/** Returns true when SubmitTask() has no task slot left. Callers must not submit until tasks are acquired or retired. */
	bool IsFull() const
	{
		return Tasks[LIST_FREE].NextIndex == LIST_FREE && Tasks.Num() > MaxTaskIndex;
	}

	/** Tasks submitted and not yet acquired or retired, for the pipeline stats. */
	int32 GetNumLiveTasks() const
	{
		return NumLiveTasks;
	}

private:
	/** Task links are stored as uint16. */
	static constexpr int32 MaxTaskIndex = 0xffff;

	enum ListType
	{
		LIST_FREE,
		LIST_PENDING,

		LIST_COUNT,
	};

	struct FTaskEntry
	{
		uint64 Key;
		FGraphEventRef GraphEvent;
		/** Outlives every task that writes to it, and is reused as the entry is recycled. */
		FVTTranscodeStatusRef Status = MakeShared<FVTTranscodeTaskStatus, ESPMode::ThreadSafe>();
		FVTUploadTileHandle StageTileHandle[VIRTUALTEXTURE_SPACE_MAXLAYERS];
		uint32 PackedProducerHandle;
		uint32 FrameSubmitted;
		uint16 Magic;
		uint16 NextIndex;
		uint16 PrevIndex;
	};

	void RetireTaskInternal(FRHICommandListBase& RHICmdList, FVirtualTextureUploadCache& InUploadCache, int32 TaskIndex);

	void RemoveFromList(int32 Index)
	{
		FTaskEntry& Entry = Tasks[Index];
		check(Index >= LIST_COUNT); // if we're trying to remove a list head, something is corrupt
		Tasks[Entry.PrevIndex].NextIndex = Entry.NextIndex;
		Tasks[Entry.NextIndex].PrevIndex = Entry.PrevIndex;
		Entry.NextIndex = Entry.PrevIndex = Index;
	}

	void AddToList(int32 HeadIndex, int32 Index)
	{
		FTaskEntry& Head = Tasks[HeadIndex];
		FTaskEntry& Entry = Tasks[Index];
		check(Index >= LIST_COUNT); // if we're trying to add a list head, something is corrupt
		check(Index <= MaxTaskIndex);

		// make sure we're not currently in any list
		check(Entry.NextIndex == Index);
		check(Entry.PrevIndex == Index);

		Entry.NextIndex = HeadIndex;
		Entry.PrevIndex = Head.PrevIndex;
		Tasks[Head.PrevIndex].NextIndex = Index;
		Head.PrevIndex = Index;
	}

	TArray<FTaskEntry> Tasks;
	TFlatHashMap<FFlatHashMapKey64, uint32, FFlatHashMapKey64Funcs> TaskLookup;
	FHashTable ProducerToTaskIndex;
	int32 NumLiveTasks = 0;
};
