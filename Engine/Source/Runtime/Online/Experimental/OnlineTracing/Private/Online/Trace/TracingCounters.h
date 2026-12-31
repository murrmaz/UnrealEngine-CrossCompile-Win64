// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingSharedWrites.h"
#include "Online/Trace/TracingStats.h"
#include "Templates/UniquePtr.h"

#include <atomic>

namespace UE::Online::Trace
{

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingCountersTestAccess;
#endif

static_assert(std::atomic<FScopeNameId>::is_always_lock_free, "A scope row's id is one lock-free word.");

/** One thread's counts in one scope; the block holds the rows' ids apart. */
struct FTracingScopeRow
{
	std::atomic<uint64> Started = 0;
	std::atomic<uint64> Recorded = 0;
};

/**
 * One thread's counters for one provider, on cache lines no other thread writes: its owner adds with a relaxed load
 * and store. The shared overflow block is the exception: every thread there adds with fetch_add.
 */
class alignas(PLATFORM_CACHE_LINE_SIZE) FTracingCounterBlock
{
public:
	/** A ninth scope on one thread counts in the block's other row. */
	static constexpr int32 NumScopeRows = 8;

	void Add(const ETracingCounter Counter)
	{
		Increment(Counts[static_cast<int32>(Counter)]);
	}

	/** Row is one of this block's, from FindScopeRow. */
	void AddStarted(FTracingScopeRow& Row)
	{
		Increment(Row.Started);
	}

	/** As AddStarted. */
	void AddRecorded(FTracingScopeRow& Row)
	{
		Increment(Row.Recorded);
	}

	/** Claims a free row on a scope's first start; the other row when every row is taken or the scope has no id. */
	FTracingScopeRow& FindScopeRow(FScopeNameId Scope);

	uint64 Get(const ETracingCounter Counter) const
	{
		return Counts[static_cast<int32>(Counter)].load(std::memory_order_relaxed);
	}

private:
	friend class FTracingCounters;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingCountersTestAccess;
#endif

	/** A plain store for the owner, an atomic add in the shared block. */
	void Increment(std::atomic<uint64>& Count)
	{
		if (bShared)
		{
			UE_ONLINE_TRACING_NOTE_SHARED_WRITE(OverflowBlock);
			Count.fetch_add(1, std::memory_order_relaxed);
		}
		else
		{
			Count.store(Count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
		}
	}

	/** At the head of the block, on the first counts' line, so a start scans 16 bytes. No id while a row is free. */
	std::atomic<FScopeNameId> RowIds[NumScopeRows] = {};
	std::atomic<uint64> Counts[NumTracingCounters] = {};
	FTracingScopeRow ScopeRows[NumScopeRows];
	FTracingScopeRow OtherRow;
	bool bShared = false;
};

static_assert(alignof(FTracingCounterBlock) == PLATFORM_CACHE_LINE_SIZE && sizeof(FTracingCounterBlock) % PLATFORM_CACHE_LINE_SIZE == 0,
	"A thread's block is whole cache lines, so no two threads' counters share one.");

/**
 * A provider's counters: per-thread blocks, a shared overflow block, and the drain's and replay's counts. A thread
 * finds its block through a thread-local pair of this object's serial and the block, so it claims anew per provider.
 */
class FTracingCounters
{
public:
	/** The overflow block comes after them. */
	static constexpr int32 NumBlocks = 64;

	/** Scope ids the registry can give, the no-id value 0 included. */
	explicit FTracingCounters(int32 InNumScopeIds);
	~FTracingCounters();

	FTracingCounters(const FTracingCounters&) = delete;
	FTracingCounters& operator=(const FTracingCounters&) = delete;

	/** A thread's first access may allocate its thread-local slot; after that, nothing allocates. */
	FTracingCounterBlock& GetThreadBlock();

	/** Replay's counters take only AddShared; the rest are the drain's. */
	static constexpr bool IsReplayCounter(const ETracingDrainCounter Counter)
	{
		return Counter >= ETracingDrainCounter::ReplayCalls && Counter < ETracingDrainCounter::Count;
	}

	/** A load then a store: the drain is the only writer. Never one of replay's. */
	void AddDrain(const ETracingDrainCounter Counter, const uint64 Amount = 1)
	{
		checkSlow(!IsReplayCounter(Counter));
		std::atomic<uint64>& Count = DrainCounts[static_cast<int32>(Counter)];
		Count.store(Count.load(std::memory_order_relaxed) + Amount, std::memory_order_relaxed);
	}

	/** An atomic add, since any replaying thread writes; a drain count fails to compile here. */
	template <ETracingDrainCounter Counter>
	void AddShared(const uint64 Amount = 1)
	{
		static_assert(IsReplayCounter(Counter), "Only replay's own counts are added to from another thread than the drain.");
		DrainCounts[static_cast<int32>(Counter)].fetch_add(Amount, std::memory_order_relaxed);
	}

	/** The drain is the only writer. */
	void NoteDrainedScope(FScopeNameId Scope, bool bSampled, bool bKept);

	/** Relaxed loads, any thread. */
	FTracingCounterTotals Sum() const;

	/**
	 * SumScopes, then compacts the scopes with a count to the front, named; how many. The caller reserves both arrays.
	 */
	int32 GatherScopeCounts(TArrayView<FTracingScopeCounts> ById, TArrayView<FScopeNameId> IdsById, const FTraceNameRegistry& Registry) const;

	/**
	 * ById and IdsById hold one entry per scope id, zeroed by the caller; entry 0 takes what no row held. No
	 * allocation.
	 */
	void SumScopes(TArrayView<FTracingScopeCounts> ById, TArrayView<FScopeNameId> IdsById) const;

	int32 GetNumScopeIds() const
	{
		return NumScopeIds;
	}

	SIZE_T GetBytes() const;

	/** Where the blocks start. */
	const void* GetBlocksAddress() const
	{
		return Blocks.Get();
	}

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingCountersTestAccess;
#endif

	/** Counts the thread that takes the overflow block. */
	FTracingCounterBlock& ClaimBlock();

	/** One scope's counts as the drain sees them. */
	struct FScopeDrainCount
	{
		/** Stored by the drain when it first counts the scope. */
		std::atomic<FScopeNameId> Id;
		std::atomic<uint64> Sampled = 0;
		std::atomic<uint64> Kept = 0;
	};

	/** Never 0 and never reused, so a thread tells its providers apart. */
	const uint64 Serial;
	const int32 NumScopeIds;
	/** NumBlocks per-thread blocks, then the overflow block. */
	TUniquePtr<FTracingCounterBlock[]> Blocks;
	TUniquePtr<FScopeDrainCount[]> ScopeDrainCounts;
	/** Stops at NumBlocks once every per-thread block is taken. */
	std::atomic<uint32> NextBlock = 0;
	/** One per thread and provider, and per fork. */
	std::atomic<uint64> NumOverflowThreads = 0;
	/** Off the producers' lines; replay's first counts share the drain's last line, which costs little. */
	alignas(PLATFORM_CACHE_LINE_SIZE) std::atomic<uint64> DrainCounts[NumTracingDrainCounters] = {};
};

} // UE::Online::Trace
