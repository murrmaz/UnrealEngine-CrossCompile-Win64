// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingPackedSpan.h"
#include "Templates/Function.h"

#include <atomic>

namespace UE::Online::Trace
{

class FTracingCounters;
struct FTracingNetModeTable;

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingReplayRingTestAccess;
#endif

/** Which of the ring's entries a replay asks for. */
enum class ERingSelection : uint8
{
	/** Failed traces, and watched traces whose local root has not drained. */
	Protected,
	All,
};

/** Where an entry is and which span it held, so a later copy can tell it was replaced. */
struct FRingEntryRef
{
	int32 Index = 0;
	uint64 Sequence = 0;
	FTraceId TraceId;
	int64 StartUnixNanoseconds = 0;
	int64 EndUnixNanoseconds = 0;
};

/**
 * Failure replay's store of recent drained spans, redacted for Log, in fixed-size entries made at once so eviction
 * never fragments. Its mutex guards it, taken under the drain lock; nothing under it allocates, logs or calls out.
 */
class FTracingReplayRing final : public ISpanSnapshotSink
{
public:
	/** Boot must give entries. CopyNetModes copies the provider's net mode table, once per batch. */
	FTracingReplayRing(const FTracingBootConfig& Boot, FTracingCounters& InCounters, TFunction<void(FTracingNetModeTable&)>&& InCopyNetModes);

	FTracingReplayRing(const FTracingReplayRing&) = delete;
	FTracingReplayRing& operator=(const FTracingReplayRing&) = delete;

	/** The most whose bytes fit ReplayBufferBytes; 0, so no ring, when fewer than MinEntries. */
	static int32 GetNumEntries(const FTracingBootConfig& Boot);

	/** With fewer, a failing root and its newest child cannot both be protected. */
	static constexpr int32 MinEntries = 4;

	/** The traces protected at once, and remembered as released: one per eight entries, at least one. */
	static int32 GetNumProtectedTraces(int32 NumEntries);

	/** Entries and bookkeeping; 0 for none. */
	static SIZE_T GetBytes(const FTracingBootConfig& Boot);

	/** Bookkeeping included; 0 for none. */
	static SIZE_T GetBytesForEntries(const FTracingBootConfig& Boot, int32 NumEntries);

	/** As allocated. */
	SIZE_T GetBytes() const;

	int32 GetNumEntries() const
	{
		return NumEntries;
	}

	const FPackedSpanLayout& GetLayout() const
	{
		return Layout;
	}

	/** Any thread, as advisory reads. */
	int32 GetNumHeld() const
	{
		return NumHeld.load(std::memory_order_relaxed);
	}

	int32 GetNumProtected() const
	{
		return NumProtectedEntries.load(std::memory_order_relaxed);
	}

	/** The most entries protected traces hold at once: half the ring. */
	int32 GetMaxProtectedEntries() const
	{
		return MaxProtectedEntries;
	}

	virtual ETracingSink GetSink() const override
	{
		return ETracingSink::Log;
	}

	/** One at a time under the ring's lock, under the drain lock. Allocates nothing. */
	virtual void ReceiveSnapshots(TConstArrayView<FSpanSnapshot> Snapshots) override;

	/** Copies under the ring's lock, at most what Out's reserved capacity holds, so nothing allocates under it. */
	int32 CopyEntries(ERingSelection Selection, TConstArrayView<FTraceId> TraceIds, TArray<uint8>& Out) const;

#if UE_ONLINE_TRACING_TEST_SEAMS
	/** Out grows before the ring's lock is taken. */
	void CollectEntries(ERingSelection Selection, TConstArrayView<FTraceId> TraceIds, TArray<FRingEntryRef>& Out) const;

	/** False when the entry has been replaced, or Ref is not from CollectEntries. */
	bool CopyEntry(const FRingEntryRef& Ref, uint8* Out) const;
#endif

	/** In a forked child, before its drainer starts, so it never replays its parent's spans as its own. */
	void Clear();

	/** Whether a local root released the trace, so a default replay leaves it out. Takes the mutex. */
	bool IsReleased(const FTraceId& TraceId) const;

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingReplayRingTestAccess;
#endif

	static constexpr uint16 NotProtected = 0xFFFF;

	/**
	 * An entry's lists: its owner (a scope's, a protected trace's or the free list), the eviction list and its bucket.
	 */
	enum ELink : int32
	{
		OwnerLink,
		EvictionLink,
		BucketLink,
		NumLinks,
	};

	/** By index, first in at its head. */
	struct FList
	{
		int32 Head = INDEX_NONE;
		int32 Tail = INDEX_NONE;
		int32 Num = 0;
	};

	/** Kept beside the bytes, so choosing what to evict reads no entry. */
	struct FEntryMeta
	{
		/** From 1; 0 while the entry is free. */
		uint64 Sequence = 0;
		/** The trace id's bucket hash, to pick its bucket; a match compares the full id. */
		uint64 TraceHash = 0;
		/** Per ELink, the previous and next entry on that list. */
		int32 Prev[NumLinks] = { INDEX_NONE, INDEX_NONE, INDEX_NONE };
		int32 Next[NumLinks] = { INDEX_NONE, INDEX_NONE, INDEX_NONE };
		FScopeNameId Scope;
		uint16 ProtectedSlot = NotProtected;
		/** Its protected trace gives it up last; it sits in the padding. */
		bool bFailedRoot = false;
	};

	/** Why a trace is protected. */
	enum class EProtection : uint8
	{
		Free,
		/** Watched, and no local root of it has drained. */
		Open,
		/** A local root of it drained in error. */
		Failed,
	};

	struct FProtectedTrace
	{
		FTraceId TraceId;
		/** Oldest first. */
		FList Entries;
		EProtection Protection = EProtection::Free;
	};

	/** False when it found every entry protected, a broken invariant its caller reports outside the lock. */
	bool InsertLocked(const FSpanSnapshot& Snapshot, const FTracingNetModeName* NetMode);

	uint16 FindProtectedLocked(const FTraceId& TraceId) const;

	/** With the table full, the oldest open protected trace goes whole for it, or else the oldest failed one. */
	uint16 AddProtectedLocked(const FTraceId& TraceId, EProtection Protection);

	/** Newest first, up to what half the ring leaves. */
	void ProtectHeldLocked(uint16 Slot);

	/**
	 * Other traces go first, the oldest open one first, then for a failed trace the oldest failed one; then the trace's
	 * own oldest but its root. False when none.
	 */
	bool MakeProtectedRoomLocked(uint16 Slot);

	/** In age order, trimming each scope to its depth. */
	void ReleaseProtectedLocked(uint16 Slot);

	/** It becomes the newest of its scope's and the eviction list. */
	void UnprotectEntryLocked(int32 Index);

	void TrimScopeLocked(int32 ScopeIndex, int32 Depth);

	/** Other than Except, or NotProtected. */
	uint16 FindOldestProtectedLocked(uint16 Except, EProtection Protection) const;

	void EvictTraceLocked(uint16 Slot);

	/** Zeroes it and takes it off its lists. */
	void EvictEntryLocked(int32 Index);

	bool IsReleasedLocked(const FTraceId& TraceId) const;

	/** The trace's bucket, where a held failing root decides, then the released list. */
	bool IsTraceReleasedLocked(const FTraceId& TraceId) const;
	void AddReleasedLocked(const FTraceId& TraceId);
	void RemoveReleasedLocked(const FTraceId& TraceId);

	void PushBack(FList& List, int32 Index, ELink Link);
	void PushFront(FList& List, int32 Index, ELink Link);
	void Unlink(FList& List, int32 Index, ELink Link);

	/** The last list holds every id past the registry's. */
	int32 GetScopeIndex(FScopeNameId Scope) const;

	FList& GetBucket(const uint64 TraceHash)
	{
		return Buckets[static_cast<int32>(TraceHash % static_cast<uint64>(Buckets.Num()))];
	}

	const FList& GetBucket(const uint64 TraceHash) const
	{
		return Buckets[static_cast<int32>(TraceHash % static_cast<uint64>(Buckets.Num()))];
	}

	uint8* GetEntry(const int32 Index)
	{
		return Entries.GetData() + static_cast<SIZE_T>(Index) * Layout.GetEntryBytes();
	}

	const uint8* GetEntry(const int32 Index) const
	{
		return Entries.GetData() + static_cast<SIZE_T>(Index) * Layout.GetEntryBytes();
	}

	bool IsSelectedLocked(int32 Index, TConstArrayView<FTraceId> TraceIds) const;

	/** Under the ring's lock. */
	template <typename VisitType>
	void ForEachSelectedLocked(ERingSelection Selection, VisitType&& Visit) const;

	static uint64 GetBucketHash(const FTraceId& TraceId);

	static int32 GetNumBuckets(int32 NumEntries);
	static int32 GetNumScopeLists(const FTracingBootConfig& Boot);

	const FPackedSpanLayout Layout;
	const int32 NumEntries;
	const int32 MaxProtectedEntries;
	const int32 DepthPerScope;
	FTracingCounters& Counters;
	TFunction<void(FTracingNetModeTable&)> CopyNetModes;
	/** Guards everything below. */
	mutable UE::FMutex Mutex;
	TArray<uint8> Entries;
	TArray<FEntryMeta> Meta;
	/** On the owner link. */
	FList FreeList;
	/** Unprotected entries in the order they became unprotected, on the eviction link; its head is evicted first. */
	FList EvictionList;
	/** On the owner link; the last holds every id past the registry's. */
	TArray<FList> ScopeLists;
	/** Newest first, on the bucket link. */
	TArray<FList> Buckets;
	TArray<FProtectedTrace> Protected;
	/** Oldest first, with no holes; a full list forgets the oldest. */
	TArray<FTraceId> Released;
	int32 NumReleased = 0;
	uint64 NextSequence = 1;
	int32 NumProtectedTraces = 0;
	std::atomic<int32> NumHeld = 0;
	std::atomic<int32> NumProtectedEntries = 0;
};
} // UE::Online::Trace
