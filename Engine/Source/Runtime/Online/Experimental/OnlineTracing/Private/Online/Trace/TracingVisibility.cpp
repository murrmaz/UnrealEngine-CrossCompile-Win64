// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingVisibility.h"

#include "Algo/Find.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingReplayRing.h"

#include "Containers/StringConv.h"
#include "Hash/CityHash.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingJsonWriter.h"
#include "Serialization/CompactBinaryWriter.h"

#include <atomic>

// FTracingVisibility: the first drop of each cause.
#define UE_ONLINE_TRACE_VISIBILITY_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Visibility", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

// Found by the enum's namespace, so not in the unnamed one.
static void SerializeForLog(FCbWriter& Writer, const ETracingCounter Counter)
{
	Writer.AddString(LexToString(Counter));
}

static void SerializeForLog(FCbWriter& Writer, const ETracingDrainCounter Counter)
{
	Writer.AddString(LexToString(Counter));
}

namespace
{
	void AppendBool(FStringBuilderBase& Out, const TCHAR* const Key, const bool bValue)
	{
		Out.Appendf(TEXT("%s=[%s], "), Key, bValue ? TEXT("true") : TEXT("false"));
	}

	void AppendInt(FStringBuilderBase& Out, const TCHAR* const Key, const int64 Value)
	{
		Out.Appendf(TEXT("%s=[%lld], "), Key, Value);
	}

	void AppendFloat(FStringBuilderBase& Out, const TCHAR* const Key, const float Value)
	{
		if (!FMath::IsFinite(Value))
		{
			Out.Appendf(TEXT("%s=[%.9g], "), Key, static_cast<double>(Value));
			return;
		}
		// As JSON numbers are, so the text stays canonical whatever the process's numeric locale, except one whose
		// decimal separator holds an ASCII digit.
		ANSICHAR Text[FTracingJsonWriter::MaxNumberChars];
		const int32 Num = FTracingJsonWriter::FormatFiniteNumber(Text, static_cast<double>(Value), 9);
		Out.Appendf(TEXT("%s=["), Key);
		for (int32 Index = 0; Index < Num; ++Index)
		{
			Out.AppendChar(static_cast<TCHAR>(Text[Index]));
		}
		Out.Append(TEXT("], "));
	}

	void AppendPartition(FStringBuilderBase& Out, const TCHAR* const Key, const FTraceNamePartitionCaps& Caps)
	{
		Out.Appendf(TEXT("%s=[%d entries, %d bytes], "), Key, Caps.MaxEntries, Caps.MaxBytes);
	}

	void TrimSeparator(FStringBuilderBase& Out)
	{
		if (Out.Len() >= 2 && Out.ToView().EndsWith(TEXT(", ")))
		{
			Out.RemoveSuffix(2);
		}
	}
}

void AppendTracingBootSettings(FStringBuilderBase& Out, const FTracingBootConfig& Boot)
{
	AppendBool(Out, TEXT("Enabled"), Boot.bEnabled);
	AppendBool(Out, TEXT("InstallInEditor"), Boot.bInstallInEditor);
	AppendBool(Out, TEXT("InstallInCommandlets"), Boot.bInstallInCommandlets);
	AppendInt(Out, TEXT("MaxLiveSpans"), Boot.MaxLiveSpans);
	AppendInt(Out, TEXT("MaxAttributesPerSpan"), Boot.MaxAttributesPerSpan);
	AppendInt(Out, TEXT("MaxEventsPerSpan"), Boot.MaxEventsPerSpan);
	AppendInt(Out, TEXT("MaxAttributesPerEvent"), Boot.MaxAttributesPerEvent);
	AppendInt(Out, TEXT("MaxValueBytesPerSpan"), Boot.MaxValueBytesPerSpan);
	AppendFloat(Out, TEXT("SampleRate"), Boot.SampleRate);
	AppendFloat(Out, TEXT("ErrorKeepRate"), Boot.ErrorKeepRate);
	AppendInt(Out, TEXT("MaxKeptRootsPerSecond"), Boot.MaxKeptRootsPerSecond);
	AppendInt(Out, TEXT("MaxSampledRootsPerSecond"), Boot.MaxSampledRootsPerSecond);
	AppendInt(Out, TEXT("MaxRemoteSampledSpansPerSecond"), Boot.MaxRemoteSampledSpansPerSecond);
	AppendInt(Out, TEXT("ReplayBufferBytes"), Boot.ReplayBufferBytes);
	AppendInt(Out, TEXT("ReplayDepthPerScope"), Boot.ReplayDepthPerScope);
	AppendPartition(Out, TEXT("RegistrySpanNames"), Boot.Registry.SpanNames);
	AppendPartition(Out, TEXT("RegistryEventNames"), Boot.Registry.EventNames);
	AppendPartition(Out, TEXT("RegistryAttributeKeys"), Boot.Registry.AttributeKeys);
	AppendPartition(Out, TEXT("RegistryErrorCodes"), Boot.Registry.ErrorCodes);
	AppendPartition(Out, TEXT("RegistryScopeNames"), Boot.Registry.ScopeNames);
	TrimSeparator(Out);
}

namespace
{
	/** Once each per provider; expected outcomes are counted, never warned. */
	constexpr ETracingCounter WarnedCounters[] = { ETracingCounter::PoolFull, ETracingCounter::SampledRootsCap, ETracingCounter::RemoteSampledCap,
		ETracingCounter::Quota, ETracingCounter::Reserve };
	constexpr ETracingDrainCounter WarnedDrainCounters[] = { ETracingDrainCounter::BacklogFreed, ETracingDrainCounter::DroppedAttributes, ETracingDrainCounter::DroppedEvents };
	/** The warned causes and the cuts: the shutdown line's fields of their own. */
	constexpr ETracingCounter OwnFieldCounters[] = { ETracingCounter::PoolFull, ETracingCounter::SampledRootsCap, ETracingCounter::RemoteSampledCap,
		ETracingCounter::Quota, ETracingCounter::Reserve, ETracingCounter::SpanRoomCut, ETracingCounter::ByteCapCut };

	void AppendCounters(FStringBuilderBase& Out, const FTracingCounterTotals& Totals, const bool bWithOwnFields)
	{
		for (int32 Index = 0; Index < NumTracingCounters; ++Index)
		{
			const ETracingCounter Counter = static_cast<ETracingCounter>(Index);
			if (bWithOwnFields || !Algo::Find(OwnFieldCounters, Counter))
			{
				Out.Appendf(TEXT("%s=[%llu], "), LexToString(Counter), Totals.Counts[Index]);
			}
		}
		for (int32 Index = 0; Index < NumTracingDrainCounters; ++Index)
		{
			const ETracingDrainCounter Counter = static_cast<ETracingDrainCounter>(Index);
			if (bWithOwnFields || !Algo::Find(WarnedDrainCounters, Counter))
			{
				Out.Appendf(TEXT("%s=[%llu], "), LexToString(Counter), Totals.DrainCounts[Index]);
			}
		}
		Out.Appendf(TEXT("OverflowThreads=[%llu]"), Totals.NumOverflowThreads);
	}
}

void AppendTracingCounters(FStringBuilderBase& Out, const FTracingCounterTotals& Totals)
{
	AppendCounters(Out, Totals, /*bWithOwnFields*/ true);
}

void AppendTracingCountersWithoutOwnFields(FStringBuilderBase& Out, const FTracingCounterTotals& Totals)
{
	AppendCounters(Out, Totals, /*bWithOwnFields*/ false);
}

uint64 ComputeTracingFingerprint(const FTracingBootConfig& Boot, const ETracingSwitch Tracing, const ETracingSwitch Propagation)
{
	TStringBuilder<1024> Text;
	AppendTracingBootSettings(Text, Boot);
	Text.Appendf(TEXT(", TracingEnabled=[%s], Propagation=[%s]"), Tracing == ETracingSwitch::On ? TEXT("true") : TEXT("false"), Propagation == ETracingSwitch::On ? TEXT("true") : TEXT("false"));
	// As UTF-8, so the same settings hash alike whatever a target's character width.
	const FTCHARToUTF8 Utf8(Text.ToString(), Text.Len());
	return CityHash64(Utf8.Get(), Utf8.Length());
}

FTracingVisibility::FTracingVisibility(const FSpanPool& InPool, const FTracingRedactor& InRedactor, ITracingClock& InClock, const FTimespan InStatsInterval, FOnTracingStats& InOnStats,
	const uint64 InFingerprint, const FTracingReplayRing* const InRing)
	: Pool(InPool)
	, Redactor(InRedactor)
	, Ring(InRing)
	, Clock(InClock)
	, WindowCycles(InStatsInterval > FTimespan::Zero() && InClock.GetSecondsPerCycle() > 0.0
		? FMath::Max<uint64>(1, static_cast<uint64>(InStatsInterval.GetTotalSeconds() / InClock.GetSecondsPerCycle())) : 0)
	, OnStats(InOnStats)
	, Fingerprint(InFingerprint)
	// Only the cycles, so making a provider reads no wall time.
	, WindowStartCycles(InClock.GetCycles())
{
	// Made once, so a publication allocates nothing.
	const int32 NumScopeIds = Pool.GetCounters().GetNumScopeIds();
	ScopesById.SetNum(NumScopeIds);
	IdsById.SetNum(NumScopeIds);
}

void FTracingVisibility::ReadRegistryStats(const FTraceNameRegistry& Registry, FTracingRegistryStats& Out)
{
	for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
	{
		const ETraceNamePartition Partition = static_cast<ETraceNamePartition>(Index);
		FTracingRegistryPartitionStats& Each = Out.Partitions[Index];
		Each.NumEntries = Registry.GetNumEntries(Partition);
		Each.MaxEntries = Registry.GetMaxEntries(Partition);
		Each.NumBytes = Registry.GetNumBytes(Partition);
		Each.MaxBytes = Registry.GetMaxBytes(Partition);
		Each.NumDropped = Registry.GetNumDropped(Partition);
	}
	Out.NumUnregisteredSpans = Registry.GetNumUnregisteredSpans();
	Out.NumRefusedIds = Registry.GetNumRefusedIds();
	Out.NumKeyConflicts = Registry.GetNumKeyConflicts();
}

void FTracingVisibility::LatchWindowStart()
{
	if (!bWindowStartKnown)
	{
		const int64 Converted = Pool.ConvertDrainCycles(WindowStartCycles, TNumericLimits<int64>::Min());
		if (Converted != TNumericLimits<int64>::Min())
		{
			WindowStartNanoseconds = Converted;
			bWindowStartKnown = true;
		}
	}
}

bool FTracingVisibility::AfterDrain()
{
	const FTracingCounterTotals Totals = Pool.GetCounters().Sum();
	const uint64 Freed = Totals.GetFreedSpans();
	const uint64 Held = Totals.GetRecordedLessFreed();
	// Published whole, so Status never sums the counters mid-drain.
	HeldSlots.store(Held, std::memory_order_relaxed);
	// Held now plus what this drain freed. A span recorded into a slot this drain freed, before the sum, counts in
	// both, so under churn the peak is an upper bound, held to the pool's size.
	const uint64 AtDetach = FMath::Min<uint64>(Held + (Freed - FreedAtLastDrain), Pool.GetNumSlots());
	FreedAtLastDrain = Freed;
	if (AtDetach > WindowPeak.load(std::memory_order_relaxed))
	{
		WindowPeak.store(AtDetach, std::memory_order_relaxed);
	}

	WarnFirstDrops(Totals);

	LatchWindowStart();

	const uint8 Reasons = PendingReasons.exchange(0, std::memory_order_acquire);
	const uint64 NowCycles = Clock.GetCycles();
	const bool bWindowDue = WindowCycles > 0 && NowCycles >= WindowStartCycles + WindowCycles;
	if (Reasons == 0 && !bWindowDue)
	{
		return false;
	}
	// A summary closes the open window too, so each window is counted once.
	const int64 ReadNanoseconds = Clock.GetUnixNanoseconds();
	// A failed read gives the window no times; the next maps its start from the cycles it began at.
	const bool bWallRead = ReadNanoseconds >= 0;
	// Before any anchor, the first window starts back from now.
	const int64 MappedStart = !bWallRead ? 0 : bWindowStartKnown ? WindowStartNanoseconds
		: ReadNanoseconds - static_cast<int64>(static_cast<double>(NowCycles - WindowStartCycles) * Clock.GetSecondsPerCycle() * 1e9);
	// Never before the last window with times ended, as a start mapped through an anchor older than a wall step can be.
	const int64 WindowStart = bWallRead ? FMath::Max(MappedStart, LastWindowEndNanoseconds) : 0;
	// A wall clock that stepped back never ends a window before it starts.
	const int64 NowNanoseconds = bWallRead ? FMath::Max(ReadNanoseconds, WindowStart) : 0;
	const uint64 Peak = WindowPeak.load(std::memory_order_relaxed);
	CloseWindow(Totals, NowCycles, NowNanoseconds, bWallRead);
	// One publication per drain at most.
	const uint8 ReasonBits = static_cast<uint8>(Reasons | (bWindowDue ? 1u << static_cast<uint32>(ETracingStatsReason::Window) : 0u));
	Publish(ReasonBits, Totals, WindowStart, NowNanoseconds, Peak);
	return true;
}

void FTracingVisibility::HandleForkedChild(const FTracingCounterTotals& AtFork)
{
	// Read in the child's fork handler: a drop an earlier handler records in the child counts as the parent's, and that
	// cause warns at its next drop instead.
	for (const ETracingCounter Counter : WarnedCounters)
	{
		CounterBaselines[static_cast<int32>(Counter)].store(AtFork.Get(Counter), std::memory_order_relaxed);
	}
	for (const ETracingDrainCounter Counter : WarnedDrainCounters)
	{
		DrainBaselines[static_cast<int32>(Counter)].store(AtFork.Get(Counter), std::memory_order_relaxed);
	}
	WarnedCounterBits.store(0, std::memory_order_relaxed);
	WarnedDrainBits.store(0, std::memory_order_relaxed);
}

void FTracingVisibility::WarnFirstDrops(const FTracingCounterTotals& Totals)
{
	// The registry warns of its own refusals.
	for (const ETracingCounter Counter : WarnedCounters)
	{
		const uint32 Bit = 1u << static_cast<uint32>(Counter);
		const uint64 Count = Totals.Get(Counter);
		// Only the one that sets the bit warns.
		if (Count > CounterBaselines[static_cast<int32>(Counter)].load(std::memory_order_relaxed) && (WarnedCounterBits.load(std::memory_order_relaxed) & Bit) == 0 && (WarnedCounterBits.fetch_or(Bit, std::memory_order_relaxed) & Bit) == 0)
		{
			UE_ONLINE_TRACE_VISIBILITY_LOGFMT(Warning, "first_drop", "Cause=[{cause}], Count=[{count}]",
				Counter, Count);
		}
	}
	for (const ETracingDrainCounter Counter : WarnedDrainCounters)
	{
		const uint32 Bit = 1u << static_cast<uint32>(Counter);
		const uint64 Count = Totals.Get(Counter);
		if (Count > DrainBaselines[static_cast<int32>(Counter)].load(std::memory_order_relaxed) && (WarnedDrainBits.load(std::memory_order_relaxed) & Bit) == 0 && (WarnedDrainBits.fetch_or(Bit, std::memory_order_relaxed) & Bit) == 0)
		{
			UE_ONLINE_TRACE_VISIBILITY_LOGFMT(Warning, "first_drop", "Cause=[{cause}], Count=[{count}]",
				Counter, Count);
		}
	}
}

void FTracingVisibility::CloseWindow(const FTracingCounterTotals& Totals, const uint64 NowCycles, const int64 NowNanoseconds, const bool bWallRead)
{
	const uint64 Peak = WindowPeak.load(std::memory_order_relaxed);
	const uint64 Slots = Pool.GetNumSlots();
	const uint64 PoolFull = Totals.Get(ETracingCounter::PoolFull);
	ETracingPeakBucket Bucket = ETracingPeakBucket::UpTo100Percent;
	if (PoolFull > PoolFullAtWindowStart)
	{
		Bucket = ETracingPeakBucket::Full;
	}
	else if (Peak * 4 < Slots)
	{
		Bucket = ETracingPeakBucket::Under25Percent;
	}
	else if (Peak * 2 < Slots)
	{
		Bucket = ETracingPeakBucket::Under50Percent;
	}
	else if (Peak * 4 < Slots * 3)
	{
		Bucket = ETracingPeakBucket::Under75Percent;
	}
	std::atomic<uint64>& Count = Histogram[static_cast<int32>(Bucket)];
	Count.store(Count.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	WindowStartCycles = NowCycles;
	WindowStartNanoseconds = NowNanoseconds;
	bWindowStartKnown = bWallRead;
	if (bWallRead)
	{
		LastWindowEndNanoseconds = NowNanoseconds;
	}
	WindowPeak.store(Totals.GetRecordedLessFreed(), std::memory_order_relaxed);
	PoolFullAtWindowStart = PoolFull;
}

void FTracingVisibility::Publish(const uint8 ReasonBits, const FTracingCounterTotals& Totals, const int64 WindowStart, const int64 WindowEnd, const uint64 Peak)
{
	Stats.ReasonBits = ReasonBits;
	// From one read of the schema, so readiness and URL agree.
	Stats.bSchemaReady = Redactor.ReadSchemaState(Stats.SchemaUrl);
	Stats.WindowStartUnixNanoseconds = WindowStart;
	Stats.WindowEndUnixNanoseconds = WindowEnd;
	Stats.Counters = Totals;
	Stats.HeldSlots = Totals.GetRecordedLessFreed();
	Stats.WindowPeakHeldSlots = Peak;
	Stats.MaxLiveSpans = Pool.GetNumSlots();
	Stats.ProcessEpoch = Pool.GetProcessEpoch();
	for (int32 Index = 0; Index < NumTracingPeakBuckets; ++Index)
	{
		Stats.PeakHistogram[Index] = Histogram[Index].load(std::memory_order_relaxed);
	}
	const FTraceNameRegistry& Registry = Pool.GetRegistry();
	ReadRegistryStats(Registry, Stats.Registry);
	// Compacted in place, so nothing allocates.
	const int32 NumScopes = Pool.GetCounters().GatherScopeCounts(ScopesById, IdsById, Registry);
	Stats.Scopes = TConstArrayView<FTracingScopeCounts>(ScopesById.GetData(), NumScopes);
	Stats.Fingerprint = Fingerprint.load(std::memory_order_relaxed);
	Stats.RingBytes = Ring ? Ring->GetBytes() : 0;
	Stats.RingEntries = Ring ? static_cast<uint32>(Ring->GetNumEntries()) : 0;
	Stats.RingHeldEntries = Ring ? static_cast<uint32>(Ring->GetNumHeld()) : 0;
	Stats.RingProtectedEntries = Ring ? static_cast<uint32>(Ring->GetNumProtected()) : 0;
	// As sinks run: with tracing suppressed, so what a listener starts records nothing.
	FTracingSuppressionScope Suppressed;
	OnStats.Broadcast(Stats);
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_VISIBILITY_LOGFMT
