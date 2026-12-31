// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#include <atomic>

namespace UE::Online::Trace
{

/** Where a start, an end or a write may write a cache line other threads write. */
enum class ETracingSharedWrite : uint8
{
	/** Each exchange tried on the free list's head, to claim a slot. */
	FreeListPop,
	/** Each exchange tried on the export list's head, to end a span. */
	ExportPush,
	/** Each exchange tried on a volume cap's or the kept roots' limiter's token bucket. */
	TokenBucket,
	/** A thread's claim of its counter block, once per thread per provider. */
	CounterBlockClaim,
	/** The count of threads past the per-thread blocks, added to by each such thread's claim. */
	OverflowThreadCount,
	/** Each count added to the shared overflow block, by a thread past the per-thread blocks. */
	OverflowBlock,
	/** Each exchange tried to claim a scope's row in the shared overflow block. */
	OverflowRowClaim,
	/**
	 * The drainer's wake, at most once per drain, counted at three sites; the loop's own writes behind the trigger are
	 * not.
	 */
	Wake,

	Count
};

#if UE_ONLINE_TRACING_TEST_SEAMS
/**
 * Test targets only, set around the threads a test counts; one relaxed load at each site. One per module binary, so
 * a modular test target's counting test skips.
 */
inline std::atomic<bool> GTracingCountSharedWrites = false;

/** Test targets only: each thread's count of its shared-line writes per site, while counting is on. */
struct FTracingSharedWrites
{
	static void Note(const ETracingSharedWrite Site)
	{
		if (GTracingCountSharedWrites.load(std::memory_order_relaxed))
		{
			++GetCounts()[static_cast<int32>(Site)];
		}
	}

	static uint64 Get(const ETracingSharedWrite Site)
	{
		return GetCounts()[static_cast<int32>(Site)];
	}

	/** The wake included. */
	static uint64 GetTotal()
	{
		uint64 Total = 0;
		for (int32 Index = 0; Index < static_cast<int32>(ETracingSharedWrite::Count); ++Index)
		{
			Total += GetCounts()[Index];
		}
		return Total;
	}

	static void Reset()
	{
		for (int32 Index = 0; Index < static_cast<int32>(ETracingSharedWrite::Count); ++Index)
		{
			GetCounts()[Index] = 0;
		}
	}

private:
	static uint64* GetCounts()
	{
		static thread_local uint64 Counts[static_cast<int32>(ETracingSharedWrite::Count)] = {};
		return Counts;
	}
};

/** Counts a shared-line write at Site, in test targets only; compiled out elsewhere. */
#define UE_ONLINE_TRACING_NOTE_SHARED_WRITE(Site) ::UE::Online::Trace::FTracingSharedWrites::Note(::UE::Online::Trace::ETracingSharedWrite::Site)
#else
#define UE_ONLINE_TRACING_NOTE_SHARED_WRITE(Site)
#endif

} // UE::Online::Trace
