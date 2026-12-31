// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// This translation unit builds with tracing compiled out, set before any include reads UE_ONLINE_TRACING_ENABLED. It
// must compile alone: test modules build without unity and without precompiled headers (TestModuleRules), so no other
// file's includes or value of UE_ONLINE_TRACING_ENABLED reach it, and the value stays local to this file. No scope can
// be defined here: its registration would use the compiled-out registration type, which the interface, built with 1,
// does not define, so the link fails by design.
#ifdef UE_ONLINE_TRACING_ENABLED
	#error "MacroCompiledOutTests.cpp must compile alone: no unity, no PCH, no target-wide UE_ONLINE_TRACING_ENABLED"
#endif
#define UE_ONLINE_TRACING_ENABLED 0

#include "Containers/UnrealString.h"
#include "FakeTraceProvider.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracing.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

static_assert(UE_ONLINE_TRACING_ENABLED == 0, "This file tests the compiled-out build");

// An unused local is an error in this file only, so a compiled-out macro that stops naming an argument fails the build.
// After the includes, so no engine header is held to it.
#if defined(__clang__)
	#pragma clang diagnostic error "-Wunused-variable"
#elif defined(_MSC_VER)
	#pragma warning(error: 4101 4189)
#elif defined(__GNUC__)
	#pragma GCC diagnostic error "-Wunused-variable"
#endif

namespace UE::Online::Trace
{

// The expression macros still type-check their arguments: each concept would hold for any type if they dropped them.
template <typename ScopeType>
concept CStartSpanTakesScope = requires(ScopeType& Scope) { UE_ONLINE_TRACE_START_SPAN(Scope, "CompiledOut.Concept"); };
template <typename OptionsType>
concept CStartSpanTakesOptions = requires(const OptionsType& Options) { UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "CompiledOut.Concept", Options); };
template <typename SpanType>
concept CIsRecordingTakesSpan = requires(const SpanType& Span) { UE_ONLINE_TRACE_IS_RECORDING(Span); };

static_assert(CStartSpanTakesScope<FTraceScope> && !CStartSpanTakesScope<int32>);
static_assert(CStartSpanTakesOptions<FSpanStartOptions> && !CStartSpanTakesOptions<FString>);
static_assert(CIsRecordingTakesSpan<FOwnedSpan> && CIsRecordingTakesSpan<FSpanHandle> && !CIsRecordingTakesSpan<int32>);

// The write macros name their call in a discarded statement, which instantiates no function body, so the key and
// value types are matched by the call's own constraint.
template <typename ValueType>
concept CCountKeyTakes = requires(const FSpanHandle& Span, const ValueType& Value) { Private::FSpanAccess::SetAttribute(Span, TestAttributes::Count, Value); };
static_assert(CCountKeyTakes<int32> && !CCountKeyTakes<FString>);

// ADD_EVENT names its check and its call here too: the check reports a mistyped pair, and the call refuses it.
template <typename ValueType>
concept CCountEventTakes = requires(const FSpanHandle& Span, ValueType&& Value)
{
	Private::FSpanAccess::AddEvent(Span, "CompiledOut.Concept", Private::TEventArguments{ TestAttributes::Count, Forward<ValueType>(Value) });
};
static_assert(CCountEventTakes<int32> && !CCountEventTakes<FString> && !CCountEventTakes<bool>);
static_assert(Private::TEventAttributeMistake<decltype((TestAttributes::Count)), FString>::bWrongType);

namespace
{
	/** Counts every argument the macros would evaluate. */
	struct FArgumentCounter
	{
		int32 NumEvaluated = 0;

		template <typename ValueType>
		ValueType Pass(ValueType Value)
		{
			++NumEvaluated;
			return Value;
		}

		template <typename SpanType>
		SpanType& Span(SpanType& Result)
		{
			++NumEvaluated;
			return Result;
		}
	};

	/** A request that counts the headers set on it. */
	struct FCompiledOutRequest
	{
		int32 NumHeadersSet = 0;

		void SetHeader(const FString& Name, const FString& Value)
		{
			++NumHeadersSet;
		}
	};
}

TEST_CASE("Compiled out - no macro evaluates its arguments", "[OnlineTracing][CompiledOut]")
{
	// A provider with the test scope enabled, to show that nothing reaches it.
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	REQUIRE(OnlineTracingTestScope.IsEnabled());

	FArgumentCounter Counter;
	const FSpanContext Parent = TestUtils::MakeContext(1, ETraceFlags::Sampled);

	UE_ONLINE_TRACE_SPAN(Counter.Span(OnlineTracingTestScope), "CompiledOut.Anonymous");

	UE_ONLINE_TRACE_SCOPED_SPAN(Scoped, Counter.Span(OnlineTracingTestScope), "CompiledOut.Scoped");
	CHECK_FALSE(Scoped.IsRecording());
	CHECK_FALSE(Scoped.GetContext().IsValid());
	CHECK_FALSE(Scoped.GetHandle().IsValid());

	FOwnedSpan Owned = UE_ONLINE_TRACE_START_SPAN(Counter.Span(OnlineTracingTestScope), "CompiledOut.Owned", { .Kind = ESpanKind::Client, .Parent = Counter.Pass(Parent) });
	CHECK_FALSE(Owned.IsValid());
	CHECK_FALSE(Owned.IsRecording());

	UE_ONLINE_TRACE_SET_ATTR(Counter.Span(Owned), TestAttributes::Count, Counter.Pass(1));
	UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Counter.Span(Owned), TestAttributes::Count, Counter.Pass(2));
	UE_ONLINE_TRACE_ADD_EVENT(Counter.Span(Owned), "CompiledOut.Event", TestAttributes::Count, Counter.Pass(3));
	UE_ONLINE_TRACE_SET_OK(Counter.Span(Scoped));
	UE_ONLINE_TRACE_SET_ERROR(Counter.Span(Scoped), Counter.Pass(FTraceErrorCode("compiled_out.error")));
	const bool bRecording = UE_ONLINE_TRACE_IS_RECORDING(Counter.Span(Owned));
	CHECK_FALSE(bRecording);

	UE_ONLINE_TRACE_ACTIVATE(Counter.Pass(Parent));
	CHECK_FALSE(GetCurrentSpanContext().IsValid());

	CHECK(Counter.NumEvaluated == 0);
	CHECK(Provider.GetNumStarted() == 0);
}

TEST_CASE("Compiled out - a value written only through the macros is still used, and still not evaluated", "[OnlineTracing][CompiledOut]")
{
	// Each local is read by one macro only, and an unused local is an error in this file, so a macro that dropped its
	// arguments would fail the build. The macros also type-check what they are given, so a wrong-typed argument fails
	// to compile: a negative-compile case a test cannot host.
	const int32 OnlyTraced = 7;
	const int32 OnlyEventValue = 8;
	const bool bOnlyTraced = true;
	const FTraceErrorCode Code("compiled_out.code");
	const FTraceErrorCode* const OnlyTracedCode = &Code;
	const FSpanContext Parent = TestUtils::MakeContext(5, ETraceFlags::Sampled);
	const FSpanContext* const OnlyActivated = &Parent;
	const FSpanContext* const OnlyStartOption = &Parent;
	const FTraceScope* const OnlyAnonymousScope = &OnlineTracingTestScope;
	const FTraceScope* const OnlyScopedScope = &OnlineTracingTestScope;
	FArgumentCounter Counter;

	UE_ONLINE_TRACE_SPAN(*OnlyAnonymousScope, "CompiledOut.UsedAnonymous");
	UE_ONLINE_TRACE_SCOPED_SPAN(Scoped, *OnlyScopedScope, "CompiledOut.UsedScoped");
	FOwnedSpan Owned = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "CompiledOut.Used", { .Parent = Counter.Pass(*OnlyStartOption) });
	const FOwnedSpan* const OnlyQueried = &Owned;
	const FScopedSpan* const OnlyMarkedOk = &Scoped;
	UE_ONLINE_TRACE_SET_ATTR(Owned, TestAttributes::Count, OnlyTraced);
	UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Owned, TestAttributes::Flag, bOnlyTraced);
	UE_ONLINE_TRACE_ADD_EVENT(Owned, "CompiledOut.Event", TestAttributes::Count, Counter.Pass(OnlyEventValue));
	UE_ONLINE_TRACE_SET_OK(*OnlyMarkedOk);
	UE_ONLINE_TRACE_SET_ERROR(Owned, *OnlyTracedCode);
	UE_ONLINE_TRACE_ACTIVATE(*OnlyActivated);
	const bool bRecording = UE_ONLINE_TRACE_IS_RECORDING(*OnlyQueried);
	CHECK_FALSE(bRecording);
	CHECK_FALSE(Scoped.IsRecording());
	CHECK_FALSE(Owned.IsValid());
	CHECK(Counter.NumEvaluated == 0);
	CHECK_FALSE(GetCurrentSpanContext().IsValid());
}

TEST_CASE("Compiled out - explicit starts, activations and injection do nothing", "[OnlineTracing][CompiledOut]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	const FSpanContext Parent = TestUtils::MakeContext(2, ETraceFlags::Sampled);

	const FOwnedSpan Owned = StartSpan(OnlineTracingTestScope, "CompiledOut.Explicit", { .Parent = Parent });
	CHECK_FALSE(Owned.IsValid());
	CHECK_FALSE(Owned.GetContext().IsValid());

	const FScopedSpan Scoped(OnlineTracingTestScope, "CompiledOut.ExplicitScoped");
	CHECK_FALSE(Scoped.GetContext().IsValid());

	{
		const FSpanActivation Activation(Parent);
		CHECK_FALSE(GetCurrentSpanContext().IsValid());
	}

	FCompiledOutRequest Request;
	InjectTraceparent(Request, Parent);
	CHECK(Request.NumHeadersSet == 0);

	CHECK(Provider.GetNumStarted() == 0);
}

TEST_CASE("Compiled out - declarations and the rest of the API are unchanged", "[OnlineTracing][CompiledOut]")
{
	CHECK(OnlineTracingTestScope.GetName().Equals(ANSITEXTVIEW("OnlineTracing.Test"), ESearchCase::CaseSensitive));
	CHECK(TestAttributes::Count.GetType() == EAttributeType::Int64);
	CHECK(TestAttributes::Label.GetSensitivity() == EAttributeSensitivity::Sensitive);

	const FSpanContext Context = TestUtils::MakeContext(3, ETraceFlags::Sampled);
	TStringBuilder<64> Traceparent;
	FormatTraceparent(Context, Traceparent);
	CHECK(TestUtils::IsSameContext(ParseTraceparent(Traceparent.ToView(), EPeerTrust::Trusted), FSpanContext(Context.GetTraceId(), Context.GetSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote)));
}

TEST_CASE("Compiled out - the log ids helper and its macro compile and give empty views", "[OnlineTracing][CompiledOut][LogIds]")
{
	uint8 TraceBytes[FTraceId::NumBytes] = { 1 };
	uint8 SpanBytes[FSpanId::NumBytes] = { 1 };
	const FTraceLogIds Ids(FSpanContext(FTraceId(TraceBytes), FSpanId(SpanBytes), ETraceFlags::Sampled));
	CHECK(Ids.GetTraceId().IsEmpty());
	CHECK(Ids.GetSpanId().IsEmpty());
	CHECK(FTraceLogIds::FromCurrent().GetTraceId().IsEmpty());
	// Logged at VeryVerbose, so the line is type-checked and never shown.
	UE_LOGFMT(LogOnlineTracing, VeryVerbose, "Compiled out: trace_id={trace_id} span_id={span_id}", UE_ONLINE_TRACE_LOG_FIELDS(Ids));
}
} // UE::Online::Trace
