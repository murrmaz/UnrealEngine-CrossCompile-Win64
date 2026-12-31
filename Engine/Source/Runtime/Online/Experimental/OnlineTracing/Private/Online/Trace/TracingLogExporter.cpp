// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingLogExporter.h"
#include "Online/Trace/TracingArrayBytes.h"

#include "Containers/StringConv.h"
#include "Logging/StructuredLog.h"
#include "Math/UnrealMathUtility.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TraceLogIds.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingResource.h"
#include "Online/Trace/TracingSpanFormat.h"

#include <atomic>

// FTracingLogExporter: its span and Resource records at Verbose, its summary, and the scopes it could not subscribe.
#define UE_ONLINE_TRACE_LOGEXPORTER_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "LogExporter", EventName, Fmt, ##__VA_ARGS__)
#define UE_ONLINE_TRACE_LOGEXPORTER_CLOGFMT(Condition, Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_CLOGFMT_IMPL(Condition, Level, "LogExporter", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	/** As a log's condition, which runs only once the log's own verbosity test passed: so it says the line was written. */
	bool MarkLogRecordWritten(bool& bOutWritten)
	{
		bOutWritten = true;
		return true;
	}
}

SIZE_T FTracingLogExporter::GetBytes(const FTracingBootConfig& Boot, const int32 NumScopeIds)
{
	// As the constructor allocates, rounded as FMemory::QuantizeSize rounds.
	return GetTracingArrayBytes<ANSICHAR>(GetTracingRecordBufferBytes(Boot)) + GetTracingArrayBytes<uint8>(FPackedSpanLayout(Boot).GetEntryBytes())
		+ GetTracingArrayBytes<uint8>(NumScopeIds + 1);
}

FTracingLogExporter::FTracingLogExporter(const FTracingBootConfig& Boot, FTraceNameRegistry& InRegistry, FTracingCounters& InCounters, TArray<FString>&& InSubscribed,
	TFunction<const FTracingResource*()>&& InGetResource, TFunction<void(FTracingNetModeTable&)>&& InCopyNetModes)
	: Registry(InRegistry)
	, Counters(InCounters)
	, Subscribed(MoveTemp(InSubscribed))
	, GetResource(MoveTemp(InGetResource))
	, CopyNetModes(MoveTemp(InCopyNetModes))
	, Layout(Boot)
{
	// Made once, so a record allocates nothing of the exporter's own.
	Buffer.SetNumZeroed(GetTracingRecordBufferBytes(Boot));
	Entry.SetNumZeroed(Layout.GetEntryBytes());
	Subscriptions.SetNumZeroed(Counters.GetNumScopeIds() + 1);
	// Before any span: a scope the full partition gave no id is never exported. Each name is already respelled as its
	// declared scope; a scope declared later in another case is a second scope and needs its own id.
	int32 NumRefused = 0;
	for (const FString& Scope : Subscribed)
	{
		const auto Name = StringCast<ANSICHAR>(*Scope, Scope.Len());
		NumRefused += InRegistry.RegisterScopeName(FAnsiStringView(Name.Get(), Name.Length())).IsValid() ? 0 : 1;
	}
	if (NumRefused > 0)
	{
		// The registry has already warned that the partition is full.
		UE_ONLINE_TRACE_LOGEXPORTER_LOGFMT(Log, "subscribed_scope_names_refused", "NumSubscribed=[{num_subscribed}], NumRefused=[{num_refused}]",
			Subscribed.Num(), NumRefused);
	}
}

SIZE_T FTracingLogExporter::GetBytes() const
{
	return GetTracingAllocatedBytes(Buffer) + GetTracingAllocatedBytes(Entry) + GetTracingAllocatedBytes(Subscriptions);
}

bool FTracingLogExporter::IsSubscribed(const FScopeNameId Scope)
{
	if (!Scope.IsValid())
	{
		return false;
	}
	uint8& Resolved = Subscriptions[FMath::Min(static_cast<int32>(Scope.GetValue()), Subscriptions.Num() - 1)];
	if (Resolved == 0)
	{
		const FAnsiStringView Name = Registry.Resolve(Scope);
		const bool bSubscribed = Subscribed.ContainsByPredicate([Name](const FString& Each) { return Name.Equals(FStringView(Each), ESearchCase::IgnoreCase); });
		Resolved = bSubscribed ? 1 : 2;
	}
	return Resolved == 1;
}

void FTracingLogExporter::ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots)
{
	// First, so a suppressed category costs one test.
	if (!UE_LOG_ACTIVE(LogOnlineTracing, Verbose))
	{
		return;
	}
	if (bResourcePending.load(std::memory_order_acquire))
	{
		WriteResourceRecord();
	}
	FTracingNetModeCache NetModes(CopyNetModes);
	for (const FSpanSnapshot& Snapshot : Snapshots)
	{
		// Again per record, so a record the category drops is not counted.
		if (!UE_LOG_ACTIVE(LogOnlineTracing, Verbose))
		{
			return;
		}
		if (!IsSubscribed(Snapshot.Scope))
		{
			continue;
		}
		FTracingNetModeName NetMode;
		const bool bHasNetMode = NetModes.Find(Snapshot.PlayInEditorId, NetMode);
		// All zeros here, so no byte of an older span remains.
		Layout.Pack(Snapshot, bHasNetMode ? &NetMode : nullptr, EPackedSpanFlags::None, Entry.GetData());
		// Redacted for Log by the pool, deny-all included, so every value it holds may be written.
		FTracingRecordOutcome Outcome;
		const int32 Len = WriteTracingSpanRecord(Layout, Entry.GetData(), Registry, /*bWithValues*/ true, Buffer.GetData(), Buffer.Num(), Outcome);
		const FTraceLogIds Ids(FSpanContext(Snapshot.TraceId, Snapshot.SpanId, ETraceFlags::None));
		// The ids first, so no value in the record can put another trace_id ahead of them.
		bool bWritten = !ShouldLog();
		if (ShouldLog())
		{
			UE_ONLINE_TRACE_LOGEXPORTER_CLOGFMT(MarkLogRecordWritten(bWritten), Verbose, "span_record", "trace_id={trace_id} span_id={span_id} {record}", Ids.GetTraceId(), Ids.GetSpanId(),
				FAnsiStringView(Buffer.GetData(), Len));
		}
		// Its values may hold personal data; a cut already zeroed the rest of the buffer.
		FMemory::Memzero(Buffer.GetData(), Len);
		FMemory::Memzero(Entry.GetData(), Entry.Num());
		if (!bWritten)
		{
			continue;
		}
		Counters.AddDrain(ETracingDrainCounter::LogRecords);
		Counters.AddDrain(ETracingDrainCounter::LogRecordBytes, static_cast<uint64>(Len));
		++SummarySpans;
		SummaryBytes += static_cast<uint64>(Len);
		if (Outcome.bCut)
		{
			Counters.AddDrain(ETracingDrainCounter::LogRecordsCut);
			++SummaryRecordsCut;
		}
	}
}

void FTracingLogExporter::WriteResourceRecord()
{
	// Cleared before the Resource is read: a publish after this sets it again, and is written at the next drain.
	if (!bResourcePending.exchange(false, std::memory_order_acq_rel))
	{
		return;
	}
	const FTracingResource* const Resource = GetResource ? GetResource() : nullptr;
	// Verbose is read once: a record it lets through is written and counted, one it keeps out stays pending.
	if (!Resource || !UE_LOG_ACTIVE(LogOnlineTracing, Verbose))
	{
		bResourcePending.store(true, std::memory_order_release);
		return;
	}
	FTracingRecordOutcome Outcome;
	const int32 Len = WriteTracingResourceRecord(*Resource, Buffer.GetData(), Buffer.Num(), Outcome);
	bool bWritten = !ShouldLog();
	if (ShouldLog())
	{
		UE_ONLINE_TRACE_LOGEXPORTER_CLOGFMT(MarkLogRecordWritten(bWritten), Verbose, "resource_record", "{record}", FAnsiStringView(Buffer.GetData(), Len));
	}
	FMemory::Memzero(Buffer.GetData(), Len);
	if (!bWritten)
	{
		// Verbose went off meanwhile: it is written at the next Verbose drain.
		bResourcePending.store(true, std::memory_order_release);
		return;
	}
	Counters.AddDrain(ETracingDrainCounter::LogResourceRecords);
	Counters.AddDrain(ETracingDrainCounter::LogRecordBytes, static_cast<uint64>(Len));
	++SummaryResources;
	SummaryBytes += static_cast<uint64>(Len);
	if (Outcome.bCut)
	{
		Counters.AddDrain(ETracingDrainCounter::LogRecordsCut);
		++SummaryRecordsCut;
	}
}

void FTracingLogExporter::AfterDrain(const bool bWindowClosed)
{
	if (bResourcePending.load(std::memory_order_acquire) && UE_LOG_ACTIVE(LogOnlineTracing, Verbose))
	{
		WriteResourceRecord();
	}
	if (bWindowClosed && (SummarySpans > 0 || SummaryResources > 0))
	{
		UE_ONLINE_TRACE_LOGEXPORTER_LOGFMT(Log, "summary", "Spans=[{spans}], Resources=[{resources}], Bytes=[{bytes}], RecordsCut=[{records_cut}]", SummarySpans,
			SummaryResources, SummaryBytes, SummaryRecordsCut);
		SummarySpans = 0;
		SummaryBytes = 0;
		SummaryRecordsCut = 0;
		SummaryResources = 0;
	}
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_LOGEXPORTER_LOGFMT
#undef UE_ONLINE_TRACE_LOGEXPORTER_CLOGFMT
