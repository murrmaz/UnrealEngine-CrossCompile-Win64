// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingReplay.h"

#include "Algo/BinarySearch.h"
#include "Algo/Sort.h"
#include "CoreGlobals.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Logging/StructuredLog.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeExit.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceLogIds.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingPackedSpan.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingResource.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingSpanFormat.h"

#include <atomic>

// Failure replay: its frame, its records, and the calls it refuses.
#define UE_ONLINE_TRACE_REPLAY_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Replay", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	/** What the log adds to each line, its prefix and line end, counted against MaxBytes. */
	constexpr int32 LogLineAllowance = 64;

	/** Its framing, the two ids and the space before the record, as the record line writes them. */
	constexpr int32 RecordLineText = UE_ARRAY_COUNT("[Replay][span_record] trace_id=") - 1 + 32 + UE_ARRAY_COUNT(" span_id=") - 1 + 16 + 1;

	constexpr int32 ResourceLineText = UE_ARRAY_COUNT("[Replay][resource_record] ") - 1;

	/** Each frame line's longest text and the allowance. */
	constexpr int32 FrameLineBytes = 192 + LogLineAllowance;

	/** So replay copies no more open spans than MaxBytes could hold. */
	constexpr int32 MinRecordLineBytes = 128 + RecordLineText + LogLineAllowance;

	/** How long replay waits for the drain lock before writing only the ring. */
	constexpr double DrainLockWaitSeconds = 0.1;

	/** A copy made under the drain lock, and its record once formatted. */
	struct FReplayItem
	{
		const uint8* Entry = nullptr;
		FTraceId TraceId;
		int64 StartUnixNanoseconds = 0;
		int64 EndUnixNanoseconds = 0;
		int32 TextOffset = 0;
		int32 TextLength = 0;
	};

	/** A run of the sorted items. */
	struct FReplayTrace
	{
		int32 First = 0;
		int32 Num = 0;
		int64 NewestUnixNanoseconds = 0;
		bool bIncluded = false;
	};

	bool IsBefore(const FTraceId& A, const FTraceId& B)
	{
		return FMemory::Memcmp(A.GetBytes().GetData(), B.GetBytes().GetData(), FTraceId::NumBytes) < 0;
	}

	/** Removes the entries of the sorted RefusedTraces from Copies, and returns how many it removed. */
	int32 RemoveRefusedCopies(TArray<uint8>& Copies, const int32 EntryBytes, const TConstArrayView<FTraceId> RefusedTraces)
	{
		if (RefusedTraces.IsEmpty())
		{
			return 0;
		}
		int32 KeptBytes = 0;
		for (int32 Offset = 0; Offset < Copies.Num(); Offset += EntryBytes)
		{
			if (Algo::BinarySearch(RefusedTraces, FPackedSpanLayout::GetHeader(Copies.GetData() + Offset).TraceId, IsBefore) == INDEX_NONE)
			{
				if (KeptBytes != Offset)
				{
					FMemory::Memmove(Copies.GetData() + KeptBytes, Copies.GetData() + Offset, EntryBytes);
				}
				KeptBytes += EntryBytes;
			}
		}
		const int32 NumRemoved = (Copies.Num() - KeptBytes) / EntryBytes;
		// Their values may hold personal data, and the scope exit zeroes only up to Num.
		FMemory::Memzero(Copies.GetData() + KeptBytes, Copies.Num() - KeptBytes);
		Copies.SetNum(KeptBytes, EAllowShrinking::No);
		return NumRemoved;
	}

	const ANSICHAR* GetDrainText(const bool bNoDrain, const bool bSkipped)
	{
		return bNoDrain ? "SkippedShutDown" : bSkipped ? "SkippedBusy" : "Ran";
	}
}

bool FTracingProvider::IsDrainingThread() const
{
	return Pool->IsDrainingThread();
}

bool FTracingProvider::ClaimReplayForShutdown(const double MaxWaitSeconds)
{
	const double Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
	while (bReplaying.exchange(true, std::memory_order_acquire))
	{
		if (FPlatformTime::Seconds() >= Deadline)
		{
			return false;
		}
		FPlatformProcess::SleepNoStats(0.001f);
	}
	return true;
}

FTracingReplayResult FTracingProvider::FlushFailureReplay(const FTracingReplayFilter& Filter, const int32 MaxBytes)
{
	FTracingReplayResult Result;
	Result.bSchemaReady = IsSchemaReady();
	// The draining thread would wait on its own drain.
	if (IsDrainingThread())
	{
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Warning, "refused_on_draining_thread", "Call=[{call}]", "FlushFailureReplay");
		return Result;
	}
	// Its lines are at Log: below that, it would count what it never wrote.
	if (!UE_LOG_ACTIVE(LogOnlineTracing, Log))
	{
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Warning, "refused_log_not_active", "Call=[{call}], Needs=[{needs}]", "FlushFailureReplay", "Log");
		return Result;
	}
	FTracingCounters& Counters = Pool->GetCounters();
	if (bReplaying.exchange(true, std::memory_order_acquire))
	{
		Result.bRefusedBusy = true;
		Counters.AddShared<ETracingDrainCounter::ReplayRefusedBusy>();
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "refused_busy", "Reason=[{reason}]", "Busy");
		return Result;
	}
	ON_SCOPE_EXIT
	{
		bReplaying.store(false, std::memory_order_release);
	};
	Counters.AddShared<ETracingDrainCounter::ReplayCalls>();
	// Capped so the record text, the budget and one record more, stays within int32.
	const int64 Budget = FMath::Min<int64>(static_cast<int64>(MaxBytes) - 2 * FrameLineBytes, MAX_int32 - 2 * static_cast<int64>(GetTracingRecordBufferBytes(Config.Boot)));
	if (Budget < 0)
	{
		Result.bMaxBytesTooSmall = true;
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Warning, "refused_max_bytes_too_small", "MaxBytes=[{max_bytes}], MinBytes=[{min_bytes}]", MaxBytes, 2 * FrameLineBytes);
		return Result;
	}
#if UE_ONLINE_TRACING_TEST_SEAMS
	if (ReplayHook)
	{
		ReplayHook();
	}
#endif

	// Made before any lock is taken, no more than MaxBytes could hold.
	const FPackedSpanLayout Layout(Config.Boot);
	const int32 EntryBytes = Layout.GetEntryBytes();
	const int32 MaxSpanCopies = static_cast<int32>(FMath::Clamp<int64>(Budget / MinRecordLineBytes + 1, 0, Pool->GetNumSlots()));
	const ERingSelection Selection = Filter.Traces == FTracingReplayFilter::ETraces::All ? ERingSelection::All : ERingSelection::Protected;
	// Protected entries never pass the ring's protected share, so a default replay reserves only that.
	TArray<uint8> RingCopies;
	RingCopies.Reserve(Ring ? (Selection == ERingSelection::All ? Ring->GetNumEntries() : Ring->GetMaxProtectedEntries()) * EntryBytes : 0);
	TArray<uint8> SpanCopies;
	SpanCopies.Reserve(MaxSpanCopies * EntryBytes);
	// A trace with an open span past MaxSpanCopies is left out whole. One per slot at most, so it never grows.
	TArray<FTraceId> RefusedTraces;
	RefusedTraces.Reserve(static_cast<int32>(Pool->GetNumSlots()));
	TArray<ANSICHAR> Text;
	ON_SCOPE_EXIT
	{
		// Their values may hold personal data.
		FMemory::Memzero(RingCopies.GetData(), RingCopies.Num());
		FMemory::Memzero(SpanCopies.GetData(), SpanCopies.Num());
		FMemory::Memzero(Text.GetData(), Text.Num());
	};
	// Read with the copies, under the drain lock when it is taken, so both come from one moment.
	const FTracingResource* Effective = nullptr;
	const auto CopyRing = [this, Selection, &Filter, &RingCopies, &Effective]()
	{
		Effective = GetEffectiveResource();
		if (Ring)
		{
			Ring->CopyEntries(Selection, Filter.TraceIds, RingCopies);
		}
	};

	// One hold of the drain lock, so each span is seen once; the ring alone once shut down or past the wait.
	// A stop that abandons the drainer then latches shutdown, so either reads as shut down.
	const bool bNoDrain = IsShutDown() || Drainer->IsAbandoned();
	bool bViewed = false;
	if (!bNoDrain)
	{
		const TFunction<void(FTracingNetModeTable&)> CopyNetModes = [this](FTracingNetModeTable& Out) { CopyPlayInEditorNetModes(Out); };
		FTracingNetModeCache NetModeCache(CopyNetModes);
		bViewed = Pool->ReplayView(DrainLockWaitSeconds, [this, &Filter, &SpanCopies, &RefusedTraces, EntryBytes, MaxSpanCopies, &Result](const FTraceId& TraceId)
		{
			if (!Filter.TraceIds.IsEmpty() && !Filter.TraceIds.Contains(TraceId))
			{
				return false;
			}
			// A watched trace whose local root succeeded is out of a default replay. Ring mutex under drain lock: the
			// allowed order.
			if (Filter.Traces != FTracingReplayFilter::ETraces::All && Ring && Ring->IsReleased(TraceId))
			{
				return false;
			}
			if (SpanCopies.Num() / EntryBytes >= MaxSpanCopies)
			{
				// Full from here on, so every later trace is left out whole, its copies too once the drain lock is released.
				// Slots are seen in slot order and a span's times only after this choice, so which trace is left out does
				// not follow recency.
				RefusedTraces.Add(TraceId);
				++Result.NumLeftOut;
				return false;
			}
			return true;
		},
		[&Layout, &NetModeCache, &SpanCopies, EntryBytes](const FSpanSnapshot& Snapshot, const bool bOpen)
		{
			FTracingNetModeName NetMode;
			const bool bHasNetMode = NetModeCache.Find(Snapshot.PlayInEditorId, NetMode);
			const int32 At = SpanCopies.AddZeroed(EntryBytes);
			Layout.Pack(Snapshot, bHasNetMode ? &NetMode : nullptr, bOpen ? EPackedSpanFlags::Open : EPackedSpanFlags::None, SpanCopies.GetData() + At);
		},
		CopyRing);
	}
	if (!bViewed)
	{
		Result.bDrainSkipped = true;
		Counters.AddShared<ETracingDrainCounter::ReplayDrainSkipped>();
		CopyRing();
	}
	// Sorted, and their copies removed in one pass, out of the drain lock.
	Algo::Sort(RefusedTraces, IsBefore);
	Result.NumLeftOut += RemoveRefusedCopies(SpanCopies, EntryBytes, RefusedTraces);

	Result.bSchemaReady = IsSchemaReady();
	if (!Result.bSchemaReady)
	{
		Counters.AddShared<ETracingDrainCounter::ReplayBeforeSchema>();
	}
	// Redacted after the schema is read, so a replay that reports it ready writes nothing the schema drops.
	FTracingResource Resource;
	if (Effective)
	{
		Redactor->RedactResource(ETracingSink::Log, *Effective, Resource);
	}

	// From here on only the copies are read.
	TArray<FReplayItem> Items;
	Items.Reserve(RingCopies.Num() / EntryBytes + SpanCopies.Num() / EntryBytes);
	for (const TArray<uint8>* const Copies : { &RingCopies, &SpanCopies })
	{
		for (int32 Offset = 0; Offset + EntryBytes <= Copies->Num(); Offset += EntryBytes)
		{
			FReplayItem& Item = Items.AddDefaulted_GetRef();
			Item.Entry = Copies->GetData() + Offset;
			const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(Item.Entry);
			Item.TraceId = Header.TraceId;
			Item.StartUnixNanoseconds = Header.StartUnixNanoseconds;
			Item.EndUnixNanoseconds = Header.EndUnixNanoseconds;
		}
	}

	// Grouped by trace, each in start order; the newest trace is chosen first. An open span ends when it is copied, so
	// open traces rank in slot order.
	Algo::Sort(Items, [](const FReplayItem& A, const FReplayItem& B)
	{
		if (A.TraceId != B.TraceId)
		{
			return IsBefore(A.TraceId, B.TraceId);
		}
		return A.StartUnixNanoseconds < B.StartUnixNanoseconds;
	});
	TArray<FReplayTrace> Traces;
	for (int32 Index = 0; Index < Items.Num(); ++Index)
	{
		if (Index == 0 || Items[Index].TraceId != Items[Index - 1].TraceId)
		{
			FReplayTrace& Trace = Traces.AddDefaulted_GetRef();
			Trace.First = Index;
		}
		FReplayTrace& Trace = Traces.Last();
		++Trace.Num;
		Trace.NewestUnixNanoseconds = FMath::Max(Trace.NewestUnixNanoseconds, FMath::Max(Items[Index].StartUnixNanoseconds, Items[Index].EndUnixNanoseconds));
	}
	Algo::Sort(Traces, [](const FReplayTrace& A, const FReplayTrace& B) { return A.NewestUnixNanoseconds > B.NewestUnixNanoseconds; });

	const int32 RecordBufferBytes = GetTracingRecordBufferBytes(Config.Boot);
	Text.SetNumUninitialized(static_cast<int32>(FMath::Min<int64>(Budget, static_cast<int64>(Items.Num() + 1) * RecordBufferBytes)) + RecordBufferBytes);
	int32 Used = 0;
	int64 Planned = 0;
	int32 ResourceLength = 0;
	if (Effective)
	{
		const int64 Room = FMath::Min<int64>(RecordBufferBytes, Budget - ResourceLineText - LogLineAllowance);
		if (Room > 0)
		{
			FTracingRecordOutcome Outcome;
			ResourceLength = WriteTracingResourceRecord(Resource, Text.GetData(), static_cast<int32>(Room), Outcome);
			Result.NumCut += Outcome.bCut ? 1 : 0;
			Used = ResourceLength;
			Planned = ResourceLength + ResourceLineText + LogLineAllowance;
		}
		else
		{
			// No room for any of it: cut to nothing.
			++Result.NumCut;
		}
	}
	const bool bWithValues = Result.bSchemaReady;
	for (FReplayTrace& Trace : Traces)
	{
		if (Algo::BinarySearch(RefusedTraces, Items[Trace.First].TraceId, IsBefore) != INDEX_NONE)
		{
			Result.NumLeftOut += Trace.Num;
			continue;
		}
		const int32 TraceStart = Used;
		int64 TraceBytes = 0;
		int32 NumCut = 0;
		for (int32 Index = Trace.First; Index < Trace.First + Trace.Num && Planned + TraceBytes <= Budget; ++Index)
		{
			FReplayItem& Item = Items[Index];
			FTracingRecordOutcome Outcome;
			Item.TextOffset = Used;
			Item.TextLength = WriteTracingSpanRecord(Layout, Item.Entry, *Config.Registry, bWithValues, Text.GetData() + Used, RecordBufferBytes, Outcome);
			Used += Item.TextLength;
			TraceBytes += Item.TextLength + RecordLineText + LogLineAllowance;
			NumCut += Outcome.bCut ? 1 : 0;
		}
		if (Planned + TraceBytes <= Budget)
		{
			Trace.bIncluded = true;
			Planned += TraceBytes;
			Result.NumCut += NumCut;
		}
		else
		{
			Used = TraceStart;
			Result.NumLeftOut += Trace.Num;
		}
	}

	// At Log, so it lands at the default verbosity; oldest first, so the newest is nearest the log's tail.
	UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "started", "Traces=[{traces}], Spans=[{spans}], MaxBytes=[{max_bytes}], SchemaReady=[{schema_ready}]",
		Traces.Num(), Items.Num(), MaxBytes, Result.bSchemaReady);
	Result.NumBytes = FrameLineBytes;
	// Each line tests Log again: a line the category drops is not counted as written.
	if (ResourceLength > 0 && UE_LOG_ACTIVE(LogOnlineTracing, Log))
	{
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "resource_record", "{record}", FAnsiStringView(Text.GetData(), ResourceLength));
		Result.NumBytes += ResourceLength + ResourceLineText + LogLineAllowance;
	}
	for (int32 TraceIndex = Traces.Num() - 1; TraceIndex >= 0; --TraceIndex)
	{
		const FReplayTrace& Trace = Traces[TraceIndex];
		if (!Trace.bIncluded)
		{
			continue;
		}
		for (int32 Index = Trace.First; Index < Trace.First + Trace.Num; ++Index)
		{
			if (!UE_LOG_ACTIVE(LogOnlineTracing, Log))
			{
				++Result.NumLeftOut;
				continue;
			}
			const FReplayItem& Item = Items[Index];
			const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(Item.Entry);
			const FTraceLogIds Ids(FSpanContext(Header.TraceId, Header.SpanId, ETraceFlags::None));
			// The ids first, so no value in the record can put another trace_id ahead of them.
			UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "span_record", "trace_id={trace_id} span_id={span_id} {record}", Ids.GetTraceId(), Ids.GetSpanId(),
				FAnsiStringView(Text.GetData() + Item.TextOffset, Item.TextLength));
			++Result.NumSpans;
			Result.NumOpenSpans += EnumHasAnyFlags(Header.PackedFlags, EPackedSpanFlags::Open) ? 1 : 0;
			Result.NumBytes += Item.TextLength + RecordLineText + LogLineAllowance;
		}
	}
	Result.NumBytes += FrameLineBytes;
	UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "ended", "Spans=[{spans}], OpenSpans=[{open_spans}], Bytes=[{bytes}], LeftOut=[{left_out}], Cut=[{cut}], Drain=[{drain}]",
		Result.NumSpans, Result.NumOpenSpans, Result.NumBytes, Result.NumLeftOut, Result.NumCut, GetDrainText(bNoDrain, Result.bDrainSkipped));
	// So the lines are in the log before the caller captures it; during a crash only the crashing thread's flush
	// writes.
	GLog->Flush();

	Counters.AddShared<ETracingDrainCounter::ReplaySpans>(static_cast<uint64>(Result.NumSpans));
	Counters.AddShared<ETracingDrainCounter::ReplayOpenSpans>(static_cast<uint64>(Result.NumOpenSpans));
	Counters.AddShared<ETracingDrainCounter::ReplayBytes>(static_cast<uint64>(Result.NumBytes));
	Counters.AddShared<ETracingDrainCounter::ReplayLeftOut>(static_cast<uint64>(Result.NumLeftOut));
	Counters.AddShared<ETracingDrainCounter::ReplayRecordsCut>(static_cast<uint64>(Result.NumCut));
	return Result;
}
} // UE::Online::Trace

#undef UE_ONLINE_TRACE_REPLAY_LOGFMT
