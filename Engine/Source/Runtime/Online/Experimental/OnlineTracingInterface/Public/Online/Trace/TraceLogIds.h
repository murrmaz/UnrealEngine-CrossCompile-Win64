// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/TraceIds.h"
#include "String/BytesToHex.h"

namespace UE::Online::Trace
{

inline namespace UE_ONLINE_TRACE_ENABLED_NAMESPACE
{

/**
 * A span's ids as lowercase hex for a log line, in fixed buffers; empty for an invalid context or with tracing
 * compiled out. Allocates nothing. The views point into this object: read a temporary's within the one full expression.
 */
class FTraceLogIds
{
public:
	explicit FTraceLogIds(const FSpanContext& Context)
	{
#if UE_ONLINE_TRACING_ENABLED
		if (Context.IsValid())
		{
			UE::String::BytesToHexLower(Context.GetTraceId().GetBytes(), TraceIdHex);
			UE::String::BytesToHexLower(Context.GetSpanId().GetBytes(), SpanIdHex);
			bValid = true;
		}
#endif
	}

	/** The ids of this thread's current span; empty when nothing is current or tracing is compiled out. */
	static FTraceLogIds FromCurrent()
	{
#if UE_ONLINE_TRACING_ENABLED
		return FTraceLogIds(GetCurrentSpanContext());
#else
		return FTraceLogIds(FSpanContext());
#endif
	}

	/** 32 lowercase hex digits, or empty; valid only while this object lives. */
	FAnsiStringView GetTraceId() const UE_LIFETIMEBOUND
	{
		return bValid ? FAnsiStringView(TraceIdHex, TraceIdDigits) : FAnsiStringView();
	}

	/** 16 lowercase hex digits, or empty; valid only while this object lives. */
	FAnsiStringView GetSpanId() const UE_LIFETIMEBOUND
	{
		return bValid ? FAnsiStringView(SpanIdHex, SpanIdDigits) : FAnsiStringView();
	}

private:
	static constexpr int32 TraceIdDigits = FTraceId::NumBytes * 2;
	static constexpr int32 SpanIdDigits = FSpanId::NumBytes * 2;

	ANSICHAR TraceIdHex[TraceIdDigits] = {};
	ANSICHAR SpanIdHex[SpanIdDigits] = {};
	bool bValid = false;
};

} // UE_ONLINE_TRACE_ENABLED_NAMESPACE

} // UE::Online::Trace

/**
 * The named fields trace_id and span_id, for UE_LOGFMT with named fields. UE_LOGFMT never mixes named and positional
 * fields: with positional ones, pass GetTraceId() and GetSpanId().
 */
#define UE_ONLINE_TRACE_LOG_FIELDS(Ids) ("trace_id", (Ids).GetTraceId()), ("span_id", (Ids).GetSpanId())
