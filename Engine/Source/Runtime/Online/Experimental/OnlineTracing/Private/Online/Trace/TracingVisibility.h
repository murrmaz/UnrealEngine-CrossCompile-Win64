// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/StringFwd.h"
#include "CoreTypes.h"
#include "Misc/Timespan.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingStats.h"

#include <atomic>

namespace UE::Online::Trace
{

class FSpanPool;
class ITracingClock;
#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingVisibilityTestAccess;
#endif

/** The fingerprint's text: "Key=[value]" fields, separated by ", ", in a fixed order. */
void AppendTracingBootSettings(FStringBuilderBase& Out, const FTracingBootConfig& Boot);

/** As "Key=[value]" fields, separated by ", ". */
void AppendTracingCounters(FStringBuilderBase& Out, const FTracingCounterTotals& Totals);

/** Leaves out the warned causes and the cuts, which the shutdown line passes as fields of their own. */
void AppendTracingCountersWithoutOwnFields(FStringBuilderBase& Out, const FTracingCounterTotals& Totals);

/** A switch of the state the fingerprint hashes. */
enum class ETracingSwitch : uint8
{
	Off,
	On,
};

/** CityHash64 over the canonical text. */
uint64 ComputeTracingFingerprint(const FTracingBootConfig& Boot, ETracingSwitch Tracing, ETracingSwitch Propagation);

class FTracingRedactor;
class FTracingReplayRing;

/**
 * After each drain, under the drain lock: the window's peak, windows, stats, summaries and first-drop Warnings. Its
 * storage is made with it, so a drain allocates nothing; Status reads its atomics, never the drain lock.
 */
class FTracingVisibility
{
public:
	/** Clock and OnStats must outlive it; InRing is null without a ring. */
	FTracingVisibility(const FSpanPool& InPool, const FTracingRedactor& InRedactor, ITracingClock& InClock, FTimespan InStatsInterval, FOnTracingStats& InOnStats, uint64 InFingerprint,
		const FTracingReplayRing* InRing = nullptr);

	FTracingVisibility(const FTracingVisibility&) = delete;
	FTracingVisibility& operator=(const FTracingVisibility&) = delete;

	/** Any thread; allocates nothing. */
	void RequestSummary(ETracingStatsReason Reason)
	{
		PendingReasons.fetch_or(static_cast<uint8>(1u << static_cast<uint8>(Reason)), std::memory_order_release);
	}

	/**
	 * At the first drain whose clock has an anchor, so a later anchor never moves it, and again after a window with no
	 * times; under the drain lock.
	 */
	void LatchWindowStart();

	/** Under the drain lock; whether it published. */
	bool AfterDrain();

	/**
	 * In a real fork's child, before its drainer starts: a cause warns again once its count passes the one at the fork,
	 * so the child warns for its own drops only.
	 */
	void HandleForkedChild(const FTracingCounterTotals& AtFork);

	void SetFingerprint(const uint64 InFingerprint)
	{
		Fingerprint.store(InFingerprint, std::memory_order_relaxed);
	}

	uint64 GetFingerprint() const
	{
		return Fingerprint.load(std::memory_order_relaxed);
	}

	/** Published whole; any thread. */
	uint64 GetHeldSlots() const
	{
		return HeldSlots.load(std::memory_order_relaxed);
	}

	/** Any thread. */
	uint64 GetWindowPeak() const
	{
		return WindowPeak.load(std::memory_order_relaxed);
	}

	/** Any thread. */
	uint64 GetHistogramCount(const ETracingPeakBucket Bucket) const
	{
		return Histogram[static_cast<int32>(Bucket)].load(std::memory_order_relaxed);
	}

	/** Made with it. */
	SIZE_T GetBytes() const
	{
		return ScopesById.GetAllocatedSize() + IdsById.GetAllocatedSize();
	}

	static void ReadRegistryStats(const FTraceNameRegistry& Registry, FTracingRegistryStats& Out);

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingVisibilityTestAccess;
#endif

	/** Once per cause, the first time a drain sees it above zero; under the drain lock. No producer logs. */
	void WarnFirstDrops(const FTracingCounterTotals& Totals);

	/** Under the drain lock. */
	void CloseWindow(const FTracingCounterTotals& Totals, uint64 NowCycles, int64 NowNanoseconds, bool bWallRead);

	/** With tracing suppressed; under the drain lock. */
	void Publish(uint8 ReasonBits, const FTracingCounterTotals& Totals, int64 WindowStart, int64 WindowEnd, uint64 Peak);

	const FSpanPool& Pool;
	const FTracingRedactor& Redactor;
	const FTracingReplayRing* const Ring;
	ITracingClock& Clock;
	/** 0 when windows are off. */
	const uint64 WindowCycles;
	FOnTracingStats& OnStats;
	std::atomic<uint64> Fingerprint;
	/** Any thread sets them. */
	std::atomic<uint8> PendingReasons = 0;

	// Written by the drain only; the atomics are read by the status text too.
	uint64 WindowStartCycles = 0;
	/** Known from the last latch or the last close with times, whichever came last. */
	int64 WindowStartNanoseconds = 0;
	bool bWindowStartKnown = false;
	/** The end of the last window published with times. */
	int64 LastWindowEndNanoseconds = 0;
	std::atomic<uint64> WindowPeak = 0;
	/** For readers off the drain. */
	std::atomic<uint64> HeldSlots = 0;
	uint64 PoolFullAtWindowStart = 0;
	/** So a drain knows what it freed itself. */
	uint64 FreedAtLastDrain = 0;
	std::atomic<uint64> Histogram[NumTracingPeakBuckets] = {};
	/** The drain's first-drop latches, cleared by a forked child's handler. */
	std::atomic<uint32> WarnedCounterBits = 0;
	std::atomic<uint32> WarnedDrainBits = 0;
	/** The counts at the fork; a cause warns only above its own. */
	std::atomic<uint64> CounterBaselines[NumTracingCounters] = {};
	std::atomic<uint64> DrainBaselines[NumTracingDrainCounters] = {};
	/** Sized when made. */
	FTracingStats Stats;
	TArray<FTracingScopeCounts> ScopesById;
	TArray<FScopeNameId> IdsById;
};

} // UE::Online::Trace
