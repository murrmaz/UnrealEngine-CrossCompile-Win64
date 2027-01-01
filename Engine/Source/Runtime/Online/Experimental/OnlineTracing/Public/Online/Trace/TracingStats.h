// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Delegates/Delegate.h"
#include "Online/Trace/TraceNameRegistry.h"

namespace UE::Online::Trace
{

/** Per-start and per-write counts, summed over the threads' blocks; monotonic, so they aggregate across a fleet. */
enum class ETracingCounter : uint8
{
	Started,
	/** Starts that took a slot. */
	Recorded,
	/** Recorded starts that are sampled. */
	Sampled,
	/** Recorded starts whose trace is kept past normal eviction if it fails. */
	Kept,
	/** Starts decided to record that found no free slot. */
	PoolFull,
	/** Starts decided not sampled, by the sampler or an unsampled trusted parent, outside a failure-watch scope. */
	NotSampled,
	/** Children of a local parent that records nothing. */
	ParentNotRecording,
	/** Sampled decisions the roots' volume cap refused; a failure-watch scope still records them unsampled. */
	SampledRootsCap,
	/** Trusted sampled parents' bits the remote volume cap refused; likewise. */
	RemoteSampledCap,
	/** Starts refused because their scope was at its quota at the last drain. */
	Quota,
	/** Starts refused because only the failure-watch reserve was left at the last drain. */
	Reserve,
	/** Starts in code the drain runs, such as a sink: not a drop. */
	Suppressed,
	/** Keep rolls the kept roots' limiter refused: not a drop. */
	KeepRefused,
	/** String values cut because the span had no room left for them: not a drop. */
	SpanRoomCut,
	/** String values cut to their key's byte cap: not a drop. */
	ByteCapCut,

	Count
};

/** What the drain counts, as its single writer. */
enum class ETracingDrainCounter : uint8
{
	/** Spans copied out and given to the sinks. */
	Drained,
	/** Spans drained while no sink was added, so freed unseen. */
	FreedNoSink,
	/** Spans the backlog freed unseen, neither sampled nor kept. */
	BacklogFreed,
	/** Spans claimed before a fork, discarded in the child. */
	ForkDiscarded,
	/** Values left out of a snapshot: Sensitive keys (expected) and unresolved keys (an anomaly); once per span. */
	SensitiveValuesRemoved,
	UnresolvedValuesRemoved,
	/** Dropped as they were written; summed from each drained snapshot, so producers pay nothing. */
	DroppedAttributes,
	DroppedEvents,
	/** What each sink kind's redaction dropped from its copy, by cause; counted only while such a sink is attached. */
	LogDroppedClass,
	LogDroppedUnresolved,
	LogDroppedDenyAll,
	LogDroppedShape,
	LogDroppedSchema,
	OtlpDroppedClass,
	OtlpDroppedUnresolved,
	OtlpDroppedDenyAll,
	OtlpDroppedShape,
	OtlpDroppedSchema,
	/** Spans failure replay's ring inserted, and the entries it evicted: not protected, and protected. */
	RingInserted,
	RingEvicted,
	RingEvictedProtected,
	/** The log exporter's records: spans, their bytes and the Resource's, records cut, and Resource records. */
	LogRecords,
	LogRecordBytes,
	LogRecordsCut,
	LogResourceRecords,
	/**
	 * Failure replay's counts, in their own range after the drain's: the replaying thread adds them atomically, and
	 * adds to no drain count.
	 */
	ReplayCalls,
	ReplaySpans,
	ReplayOpenSpans,
	ReplayBytes,
	ReplayLeftOut,
	ReplayRefusedBusy,
	ReplayRecordsCut,
	ReplayDrainSkipped,
	ReplayBeforeSchema,

	Count
};

inline constexpr int32 NumTracingCounters = static_cast<int32>(ETracingCounter::Count);
inline constexpr int32 NumTracingDrainCounters = static_cast<int32>(ETracingDrainCounter::Count);

/** As logs, the status text and the stats show it. */
ONLINETRACING_API const TCHAR* LexToString(ETracingCounter Counter);
ONLINETRACING_API const TCHAR* LexToString(ETracingDrainCounter Counter);

/** Every counter of a provider, summed over its threads' blocks, and the drain's counts. */
struct FTracingCounterTotals
{
	uint64 Counts[NumTracingCounters] = {};
	uint64 DrainCounts[NumTracingDrainCounters] = {};
	/** Block claims that found every per-thread block taken: one per thread and provider, and one per fork. */
	uint64 NumOverflowThreads = 0;

	uint64 Get(const ETracingCounter Counter) const
	{
		return Counts[static_cast<int32>(Counter)];
	}

	uint64 Get(const ETracingDrainCounter Counter) const
	{
		return DrainCounts[static_cast<int32>(Counter)];
	}

	/** Every span the drain freed: drained, freed with no sink, freed by the backlog and discarded after a fork. */
	uint64 GetFreedSpans() const
	{
		return Get(ETracingDrainCounter::Drained) + Get(ETracingDrainCounter::FreedNoSink) + Get(ETracingDrainCounter::BacklogFreed) + Get(ETracingDrainCounter::ForkDiscarded);
	}

	/** The held slots, exactly, in a payload; read off the drain, the sum may straddle a drain. */
	uint64 GetRecordedLessFreed() const
	{
		const uint64 Freed = GetFreedSpans();
		const uint64 Recorded = Get(ETracingCounter::Recorded);
		return Recorded > Freed ? Recorded - Freed : 0;
	}
};

/** One scope's counts: started and recorded from the threads' rows, sampled and kept from the drain. */
struct FTracingScopeCounts
{
	/** Valid as long as the provider's registry; "(other)" for what no thread's row held. */
	FAnsiStringView Scope;
	uint64 Started = 0;
	uint64 Recorded = 0;
	uint64 Sampled = 0;
	uint64 Kept = 0;
};

/** One publication carries every reason its drain answers, as bits of ReasonBits. */
enum class ETracingStatsReason : uint8
{
	/** A stats window closed: the first drain at or after its end. */
	Window,
	/** A summary, after the live config changed. */
	ConfigChange,
	/** A summary, as the app was about to be deactivated. */
	Deactivate,
	/** A summary, in the last drain at shutdown. */
	Shutdown,
};

ONLINETRACING_API const TCHAR* LexToString(ETracingStatsReason Reason);

/** Closed windows by peak held slots, as a share of the pool; a window with a full-pool drop counts as Full. */
enum class ETracingPeakBucket : uint8
{
	Under25Percent,
	Under50Percent,
	Under75Percent,
	UpTo100Percent,
	Full,

	Count
};

inline constexpr int32 NumTracingPeakBuckets = static_cast<int32>(ETracingPeakBucket::Count);

ONLINETRACING_API const TCHAR* LexToString(ETracingPeakBucket Bucket);

/** One partition of the names registry: what it holds and its caps, and the names it refused. */
struct FTracingRegistryPartitionStats
{
	int32 NumEntries = 0;
	int32 MaxEntries = 0;
	int32 NumBytes = 0;
	int32 MaxBytes = 0;
	uint64 NumDropped = 0;
};

/** The names registry's counts, which the registry keeps for every provider. */
struct FTracingRegistryStats
{
	FTracingRegistryPartitionStats Partitions[NumTraceNamePartitions];
	uint64 NumUnregisteredSpans = 0;
	uint64 NumRefusedIds = 0;
	uint64 NumKeyConflicts = 0;
};

/** Published at each closed window and summary. Its arrays are valid only during the broadcast: keep no pointer. */
struct FTracingStats
{
	/** One bit per ETracingStatsReason; a due window and the summaries asked since the last drain share one. */
	uint8 ReasonBits = 0;
	/** SchemaUrl views the published schema, never freed; empty before one. */
	bool bSchemaReady = false;
	FStringView SchemaUrl;
	/** Epoch nanoseconds. Publications cover time without overlap: a summary cuts the open window short. */
	int64 WindowStartUnixNanoseconds = 0;
	int64 WindowEndUnixNanoseconds = 0;
	/** Monotonic; a forked child's counts continue from its parent's at the fork. */
	FTracingCounterTotals Counters;
	/** The slots recorded spans hold now, and the most the window's drains saw. */
	uint64 HeldSlots = 0;
	uint64 WindowPeakHeldSlots = 0;
	/** The pool's slots, which the histogram's shares are of. */
	uint32 MaxLiveSpans = 0;
	/** The process epoch: a forked child's is new, so its payloads are told apart from its parent's. */
	uint32 ProcessEpoch = 0;
	/** Closed windows by peak, this one included, indexed by ETracingPeakBucket. */
	uint64 PeakHistogram[NumTracingPeakBuckets] = {};
	FTracingRegistryStats Registry;
	/** Each scope with a count, and "(other)". A scope's Sampled is counted at drain, so it lags the process's. */
	TConstArrayView<FTracingScopeCounts> Scopes;
	/** The state fingerprint: the effective boot settings, the kill switch and the propagation state. */
	uint64 Fingerprint = 0;
	/** The ring's fixed bytes and entries, then the entries it holds and protects now. */
	uint64 RingBytes = 0;
	uint32 RingEntries = 0;
	uint32 RingHeldEntries = 0;
	uint32 RingProtectedEntries = 0;

	bool HasReason(const ETracingStatsReason Reason) const
	{
		return (ReasonBits & (1u << static_cast<uint32>(Reason))) != 0;
	}
};

/**
 * Broadcast on the draining thread under the drain lock, holding the delegate's lock while listeners run, so binding
 * blocks during a broadcast. A listener must not block or wait on another thread, keeps no pointer into the payload,
 * starts no recorded span, never calls the game-thread-only integration API, and is a lambda or raw function, never
 * a UObject, weak or shared binding. Binding allocates; broadcasting does not.
 */
DECLARE_TS_MULTICAST_DELEGATE_OneParam(FOnTracingStats, const FTracingStats&);

} // UE::Online::Trace
