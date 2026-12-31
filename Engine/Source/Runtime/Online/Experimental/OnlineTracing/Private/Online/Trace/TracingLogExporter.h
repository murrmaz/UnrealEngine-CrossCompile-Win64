// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingPackedSpan.h"
#include "Templates/Function.h"

#include <atomic>

namespace UE::Online::Trace
{

class FTracingCounters;
class FTracingResource;
struct FTracingNetModeTable;

/**
 * Writes each drained span of a subscribed scope as one OTLP/JSON record at Verbose, checking Verbose first. Its own
 * work allocates nothing, and it zeroes its buffers after each record; the log call copies the values it logs.
 */
class FTracingLogExporter final : public ISpanSnapshotSink
{
public:
	/** Subscribed: the scopes it writes, ignoring case. CopyNetModes copies the provider's table once per batch. */
	FTracingLogExporter(const FTracingBootConfig& Boot, FTraceNameRegistry& InRegistry, FTracingCounters& InCounters, TArray<FString>&& InSubscribed,
		TFunction<const FTracingResource*()>&& InGetResource, TFunction<void(FTracingNetModeTable&)>&& InCopyNetModes);

	FTracingLogExporter(const FTracingLogExporter&) = delete;
	FTracingLogExporter& operator=(const FTracingLogExporter&) = delete;

	/** Its record buffer, packed span and per-scope subscriptions. */
	static SIZE_T GetBytes(const FTracingBootConfig& Boot, int32 NumScopeIds);

	SIZE_T GetBytes() const;

	virtual ETracingSink GetSink() const override
	{
		return ETracingSink::Log;
	}

	virtual void ReceiveSnapshots(TConstArrayView<FSpanSnapshot> Snapshots) override;

	/** Any thread; sets an atomic. */
	void NoteResourceChanged()
	{
		bResourcePending.store(true, std::memory_order_release);
	}

	/** Under the drain lock: a pending Resource record, then a summary when bWindowClosed and it wrote anything. */
	void AfterDrain(bool bWindowClosed);

#if UE_ONLINE_TRACING_TEST_SEAMS
	friend struct FTracingLogExporterTestAccess;

	int32 GetBufferBytes() const
	{
		return Buffer.Num();
	}

	/** So a test measures the exporter's own work apart from the engine's. */
	void SetSkipLogCallForTests(const bool bSkip)
	{
		bSkipLogCall = bSkip;
	}
#endif

private:
	/** Resolved once per scope id. */
	bool IsSubscribed(FScopeNameId Scope);

	/** Clears the pending flag before reading the Resource, so a publish meanwhile is written next time. */
	void WriteResourceRecord();

	bool ShouldLog() const
	{
#if UE_ONLINE_TRACING_TEST_SEAMS
		return !bSkipLogCall;
#else
		return true;
#endif
	}

	const FTraceNameRegistry& Registry;
	FTracingCounters& Counters;
	const TArray<FString> Subscribed;
	TFunction<const FTracingResource*()> GetResource;
	TFunction<void(FTracingNetModeTable&)> CopyNetModes;
	const FPackedSpanLayout Layout;
	/** Written by the drain only, made with it. */
	TArray<ANSICHAR> Buffer;
	TArray<uint8> Entry;
	/** 0 unresolved, 1 subscribed, 2 not; the last for every id past the registry's. */
	TArray<uint8> Subscriptions;
	std::atomic<bool> bResourcePending = true;
	/** Since the last summary. */
	uint64 SummarySpans = 0;
	uint64 SummaryBytes = 0;
	uint64 SummaryResources = 0;
	/** Span and Resource records alike. */
	uint64 SummaryRecordsCut = 0;
#if UE_ONLINE_TRACING_TEST_SEAMS
	bool bSkipLogCall = false;
#endif
};

} // UE::Online::Trace
