// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingReplay.h"

#include "Algo/Accumulate.h"
#include "Algo/BinarySearch.h"
#include "Algo/MaxElement.h"
#include "Algo/Sort.h"
#include "Containers/ArrayView.h"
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

	/** The least a record line takes, so replay copies no trace MaxBytes could not hold. */
	constexpr int32 MinRecordLineBytes = 128 + RecordLineText + LogLineAllowance;

	/** How long replay waits for the drain lock before writing only the ring. */
	constexpr double DrainLockWaitSeconds = 0.1;

	/** A copy made under the drain lock, and its record once formatted. */
	struct FReplayItem
	{
		const uint8* Entry = nullptr;
		FTraceId TraceId;
		int64 StartUnixNanoseconds = 0;
		int64 LastActiveUnixNanoseconds = 0;
		int32 TextOffset = 0;
		int32 TextLength = 0;
	};

	/** A run of the sorted items. */
	struct FReplayTrace
	{
		int32 First = 0;
		int32 Num = 0;
		int64 LastActiveUnixNanoseconds = 0;
		bool bIncluded = false;
	};

	bool IsBefore(const FTraceId& A, const FTraceId& B)
	{
		return FMemory::Memcmp(A.GetBytes().GetData(), B.GetBytes().GetData(), FTraceId::NumBytes) < 0;
	}

	/** An open span was last active when it started, not when it was copied. */
	int64 GetLastActive(const FPackedSpanHeader& Header)
	{
		return EnumHasAnyFlags(Header.PackedFlags, EPackedSpanFlags::Open) ? Header.StartUnixNanoseconds : FMath::Max(Header.StartUnixNanoseconds, Header.EndUnixNanoseconds);
	}

	/** Past the last of the spans from First that are of its trace. */
	int32 FindTraceEnd(const TConstArrayView<FSpanPool::FReplaySpan> Spans, const int32 First)
	{
		int32 End = First + 1;
		while (End < Spans.Num() && Spans[End].TraceId == Spans[First].TraceId)
		{
			++End;
		}
		return End;
	}

	/**
	 * Leaves in Spans the traces last active most recently whose records, ring entries included, fit in Budget at the
	 * least a record takes, each whole, and returns how many spans of the others it removed. Allocates nothing: it runs
	 * under the drain lock.
	 */
	int32 ChooseNewestTraces(TArray<FSpanPool::FReplaySpan>& Spans, const TConstArrayView<uint8> RingCopies, const int32 EntryBytes, const int64 Budget, TArray<FTraceId>& OutRefusedTraces)
	{
		using FReplaySpan = FSpanPool::FReplaySpan;
		Algo::SortBy(Spans, &FReplaySpan::TraceId, &IsBefore);
		// An open trace may have been active since its open spans started, in spans that ended.
		for (int32 Offset = 0; Offset < RingCopies.Num(); Offset += EntryBytes)
		{
			const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(RingCopies.GetData() + Offset);
			const int32 First = Algo::LowerBoundBy(Spans, Header.TraceId, &FReplaySpan::TraceId, &IsBefore);
			if (First < Spans.Num() && Spans[First].TraceId == Header.TraceId)
			{
				Spans[First].LastActiveUnixNanoseconds = FMath::Max(Spans[First].LastActiveUnixNanoseconds, GetLastActive(Header));
				++Spans[First].NumRingEntries;
			}
		}
		for (int32 First = 0, End = 0; First < Spans.Num(); First = End)
		{
			End = FindTraceEnd(Spans, First);
			const TArrayView<FReplaySpan> Trace = MakeArrayView(Spans).Slice(First, End - First);
			const int64 LastActive = Algo::MaxElementBy(Trace, &FReplaySpan::LastActiveUnixNanoseconds)->LastActiveUnixNanoseconds;
			const int32 NumRingEntries = Algo::TransformAccumulate(Trace, &FReplaySpan::NumRingEntries, 0);
			for (FReplaySpan& Span : Trace)
			{
				Span.LastActiveUnixNanoseconds = LastActive;
				Span.NumRingEntries = NumRingEntries;
			}
		}
		Algo::Sort(Spans, [](const FReplaySpan& A, const FReplaySpan& B)
		{
			return A.LastActiveUnixNanoseconds != B.LastActiveUnixNanoseconds ? A.LastActiveUnixNanoseconds > B.LastActiveUnixNanoseconds : IsBefore(A.TraceId, B.TraceId);
		});
		int32 NumChosen = 0;
		int64 MinBytesLeft = Budget;
		for (int32 First = 0, End = 0; First < Spans.Num(); First = End)
		{
			End = FindTraceEnd(Spans, First);
			const int64 MinBytes = (static_cast<int64>(End) - First + static_cast<int64>(Spans[First].NumRingEntries)) * MinRecordLineBytes;
			if (MinBytes > MinBytesLeft)
			{
				// Sizes are known only once formatted, outside the lock: a trace refused here stays out even if a chosen one
				// is later left out.
				OutRefusedTraces.Add(Spans[First].TraceId);
				continue;
			}
			MinBytesLeft -= MinBytes;
			for (int32 Index = First; Index < End; ++Index)
			{
				Spans[NumChosen++] = Spans[Index];
			}
		}
		const int32 NumRefused = Spans.Num() - NumChosen;
		Spans.SetNum(NumChosen, EAllowShrinking::No);
		return NumRefused;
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
	while ((ReplayState.fetch_or(ReplayBusy | ReplayClosed, std::memory_order_acquire) & ReplayBusy) != 0)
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
	const uint8 PreviousState = ReplayState.fetch_or(ReplayBusy, std::memory_order_acquire);
	if ((PreviousState & ReplayBusy) != 0)
	{
		Result.bRefusedBusy = true;
		Counters.AddShared<ETracingDrainCounter::ReplayRefusedBusy>();
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "refused_busy", "Reason=[{reason}]", "Busy");
		return Result;
	}
	ON_SCOPE_EXIT
	{
		ReplayState.fetch_and(static_cast<uint8>(~ReplayBusy), std::memory_order_release);
	};
	if ((PreviousState & ReplayClosed) != 0)
	{
		UE_ONLINE_TRACE_REPLAY_LOGFMT(Log, "provider_shut_down", "Call=[{call}]", "FlushFailureReplay");
		return Result;
	}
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
	const int32 MaxSpanCopies = static_cast<int32>(FMath::Clamp<int64>(Budget / MinRecordLineBytes, 0, Pool->GetNumSlots()));
	const ERingSelection Selection = Filter.Traces == FTracingReplayFilter::ETraces::All ? ERingSelection::All : ERingSelection::Protected;
	// Protected entries never pass the ring's protected share, so a default replay reserves only that.
	TArray<uint8> RingCopies;
	RingCopies.Reserve(Ring ? (Selection == ERingSelection::All ? Ring->GetNumEntries() : Ring->GetMaxProtectedEntries()) * EntryBytes : 0);
	TArray<uint8> SpanCopies;
	SpanCopies.Reserve(MaxSpanCopies * EntryBytes);
	// One per slot at most, so neither grows under the drain lock.
	TArray<FSpanPool::FReplaySpan> Spans;
	Spans.Reserve(static_cast<int32>(Pool->GetNumSlots()));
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

	// One hold of the drain lock, so each span is written once; the ring alone once shut down or past the wait.
	// A stop that abandons the drainer then latches shutdown, so either reads as shut down.
	const bool bNoDrain = IsShutDown() || Drainer->IsAbandoned();
	bool bViewed = false;
	if (!bNoDrain)
	{
		const TFunction<void(FTracingNetModeTable&)> CopyNetModes = [this](FTracingNetModeTable& Out) { CopyPlayInEditorNetModes(Out); };
		FTracingNetModeCache NetModeCache(CopyNetModes);
		bViewed = Pool->ReplayView(DrainLockWaitSeconds, Spans, [this, &Filter, &CopyRing, &RingCopies, &RefusedTraces, EntryBytes, Budget, &Result](TArray<FSpanPool::FReplaySpan>& InSlots)
		{
			CopyRing();
			InSlots.RemoveAllSwap([this, &Filter](const FSpanPool::FReplaySpan& Span)
			{
				if (!Filter.TraceIds.IsEmpty() && !Filter.TraceIds.Contains(Span.TraceId))
				{
					return true;
				}
				// A watched trace whose local root succeeded is out of a default replay. Ring mutex under drain lock:
				// the allowed order.
				return Filter.Traces != FTracingReplayFilter::ETraces::All && Ring && Ring->IsReleased(Span.TraceId);
			}, EAllowShrinking::No);
			Result.NumLeftOut = ChooseNewestTraces(InSlots, RingCopies, EntryBytes, Budget, RefusedTraces);
		},
		[&Layout, &NetModeCache, &SpanCopies, EntryBytes](const FSpanSnapshot& Snapshot, const bool bOpen)
		{
			FTracingNetModeName NetMode;
			const bool bHasNetMode = NetModeCache.Find(Snapshot.PlayInEditorId, NetMode);
			const int32 At = SpanCopies.AddZeroed(EntryBytes);
			Layout.Pack(Snapshot, bHasNetMode ? &NetMode : nullptr, bOpen ? EPackedSpanFlags::Open : EPackedSpanFlags::None, SpanCopies.GetData() + At);
		});
	}
	if (!bViewed)
	{
		Result.bDrainSkipped = true;
		Counters.AddShared<ETracingDrainCounter::ReplayDrainSkipped>();
		CopyRing();
	}
	Algo::Sort(RefusedTraces, IsBefore);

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
			Item.LastActiveUnixNanoseconds = GetLastActive(Header);
		}
	}

	// Grouped by trace, each in start order; the trace last active most recently is chosen first.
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
		Trace.LastActiveUnixNanoseconds = FMath::Max(Trace.LastActiveUnixNanoseconds, Items[Index].LastActiveUnixNanoseconds);
	}
	Algo::Sort(Traces, [](const FReplayTrace& A, const FReplayTrace& B) { return A.LastActiveUnixNanoseconds > B.LastActiveUnixNanoseconds; });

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
