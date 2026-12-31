// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Logging/StructuredLog.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracing.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TraceLogIds.h"
#include "CountingMalloc.h"
#include "LogTestUtils.h"
#include "SpanTestUtils.h"
#include "TestHarness.h"

// The trace ids on a log line: the helper's hex against the traceparent's, its empty views, and one line made with the
// named fields and one with positional ones.

namespace UE::Online::Trace
{

namespace
{
	/** Context's trace id and span id as FormatTraceparent writes them. */
	void SplitTraceparent(const FSpanContext& Context, FString& OutTraceId, FString& OutSpanId)
	{
		TStringBuilder<64> Traceparent;
		FormatTraceparent(Context, Traceparent);
		const FString Text(Traceparent.ToView());
		OutTraceId = Text.Mid(3, 32);
		OutSpanId = Text.Mid(36, 16);
	}

	/** Sets the thread's current context while it lives, and restores the one it found. */
	struct FScopedCurrentContext
	{
		explicit FScopedCurrentContext(const FSpanContext& Context)
			: Previous(Private::ExchangeCurrentSpanContext(Context))
		{
		}

		~FScopedCurrentContext()
		{
			Private::ExchangeCurrentSpanContext(Previous);
		}

		const FSpanContext Previous;
	};
}

TEST_CASE("LogIds - the ids are the traceparent's lowercase hex, in fixed buffers", "[OnlineTracing][LogIds]")
{
	const FSpanContext Context = TestUtils::MakeContext(0xC7, ETraceFlags::Sampled);
	FString TraceId;
	FString SpanId;
	SplitTraceparent(Context, TraceId, SpanId);
	const FTraceLogIds Ids(Context);
	CHECK(Ids.GetTraceId().Len() == 32);
	CHECK(Ids.GetSpanId().Len() == 16);
	CHECK(FString(Ids.GetTraceId()) == TraceId);
	CHECK(FString(Ids.GetSpanId()) == SpanId);
	// The views point into the helper itself: no terminator, no allocation.
	CHECK(static_cast<const void*>(Ids.GetTraceId().GetData()) >= static_cast<const void*>(&Ids));
	CHECK(static_cast<const void*>(Ids.GetTraceId().GetData()) < static_cast<const void*>(&Ids + 1));
	CHECK(static_cast<const void*>(Ids.GetSpanId().GetData()) >= static_cast<const void*>(&Ids));
	CHECK(static_cast<const void*>(Ids.GetSpanId().GetData()) < static_cast<const void*>(&Ids + 1));
}

TEST_CASE("LogIds - an invalid context gives empty views, and FromCurrent reads the thread's current context", "[OnlineTracing][LogIds]")
{
	const FTraceLogIds None{ FSpanContext() };
	CHECK(None.GetTraceId().IsEmpty());
	CHECK(None.GetSpanId().IsEmpty());
	{
		FScopedCurrentContext NoCurrent{ FSpanContext() };
		CHECK(FTraceLogIds::FromCurrent().GetTraceId().IsEmpty());
		CHECK(FTraceLogIds::FromCurrent().GetSpanId().IsEmpty());
	}
	const FSpanContext Context = TestUtils::MakeContext(0x3D, ETraceFlags::None);
	FScopedCurrentContext Current(Context);
	FString TraceId;
	FString SpanId;
	SplitTraceparent(Context, TraceId, SpanId);
	const FTraceLogIds Ids = FTraceLogIds::FromCurrent();
	CHECK(FString(Ids.GetTraceId()) == TraceId);
	CHECK(FString(Ids.GetSpanId()) == SpanId);
}

#if !PLATFORM_USES_FIXED_GMalloc_CLASS
TEST_CASE("LogIds - building the ids allocates nothing", "[OnlineTracing][LogIds][Allocation]")
{
	const FSpanContext Context = TestUtils::MakeContext(0x51, ETraceFlags::Sampled);
	FScopedCurrentContext Current(Context);
	TestUtils::FCountingMalloc::Get();
	TestUtils::FCountingMalloc::Arm();
	const FTraceLogIds Ids(Context);
	const FTraceLogIds FromCurrent = FTraceLogIds::FromCurrent();
	const uint64 Allocations = TestUtils::FCountingMalloc::Disarm();
	CHECK(Allocations == 0);
	CHECK(Ids.GetTraceId() == FromCurrent.GetTraceId());
}
#endif

TEST_CASE("Log framing - a line names its context and its event first, then its fields; a line with no fields has the two alone", "[OnlineTracing][LogIds]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedLogLines Lines(TEXT("[FramingTest]"));
	UE_ONLINE_TRACE_LOGFMT_IMPL(Log, "FramingTest", "with_fields", "Count=[{count}], Name=[{name}]", 3, TEXT("x"));
	UE_ONLINE_TRACE_LOGFMT_EVENT_IMPL(Log, "FramingTest", "without_fields");
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 2);
	CHECK(Taken[0] == TEXT("[FramingTest][with_fields] Count=[3], Name=[x]"));
	CHECK(Taken[1] == TEXT("[FramingTest][without_fields]"));
}

TEST_CASE("LogIds - a line with named fields and a line with positional fields each carry trace_id and span_id in their text", "[OnlineTracing][LogIds]")
{
	const FSpanContext Context = TestUtils::MakeContext(0x9E, ETraceFlags::Sampled);
	FString TraceId;
	FString SpanId;
	SplitTraceparent(Context, TraceId, SpanId);
	const FString Expected = FString::Printf(TEXT("trace_id=%s span_id=%s"), *TraceId, *SpanId);
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedLogLines Lines(TEXT("LogIds test line"));
	const FTraceLogIds Ids(Context);
	const int32 Error = 42;
	UE_LOGFMT(LogOnlineTracing, Log, "LogIds test line named: Error={Error} trace_id={trace_id} span_id={span_id}", ("Error", Error), UE_ONLINE_TRACE_LOG_FIELDS(Ids));
	// Positional, as the account integration's log macros are; a temporary is safe, since the call copies each value.
	UE_LOGFMT(LogOnlineTracing, Log, "LogIds test line positional: Error={Error} trace_id={trace_id} span_id={span_id}", Error, FTraceLogIds(Context).GetTraceId(), FTraceLogIds(Context).GetSpanId());
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 2);
	for (const FString& Line : Taken)
	{
		CAPTURE(Line);
		CHECK(Line.Contains(Expected, ESearchCase::CaseSensitive));
		CHECK(Line.Contains(TEXT("Error=42"), ESearchCase::CaseSensitive));
	}
}

} // UE::Online::Trace
