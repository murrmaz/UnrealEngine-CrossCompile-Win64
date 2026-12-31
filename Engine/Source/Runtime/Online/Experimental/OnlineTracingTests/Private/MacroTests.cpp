// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/StringConv.h"
#include "Containers/UnrealString.h"
#include "FakeTraceProvider.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanActivation.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/Test/RecordedSpan.h"
#include "Online/Trace/Test/ScopedTestTraceProvider.h"
#include "Online/Trace/TraceProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

namespace UE::Online::Trace
{

namespace
{
	/** Counts how often the macros evaluate the expressions they are given. */
	struct FEvaluationCounter
	{
		int32 NumValues = 0;
		int32 NumSpans = 0;

		int64 Value(const int64 Result)
		{
			++NumValues;
			return Result;
		}

		FTraceErrorCode Code(const FTraceErrorCode Result)
		{
			++NumValues;
			return Result;
		}

		template <typename SpanType>
		SpanType& Span(SpanType& Result)
		{
			++NumSpans;
			return Result;
		}
	};

	/** Calls each write macro, ADD_EVENT with and without attributes, and IS_RECORDING once on Span, counting what each evaluates. */
	template <typename SpanType>
	void WriteEverything(SpanType& Span, FEvaluationCounter& Counter)
	{
		UE_ONLINE_TRACE_SET_ATTR(Counter.Span(Span), TestAttributes::Count, Counter.Value(1));
		UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Counter.Span(Span), TestAttributes::Count, Counter.Value(2));
		UE_ONLINE_TRACE_ADD_EVENT(Counter.Span(Span), "macro.event");
		UE_ONLINE_TRACE_ADD_EVENT(Counter.Span(Span), "macro.event_with_attributes", TestAttributes::Count, Counter.Value(3), TestAttributes::Flag, Counter.Value(4) > 0);
		UE_ONLINE_TRACE_SET_ERROR(Counter.Span(Span), Counter.Code("macro.error"));
		UE_ONLINE_TRACE_SET_OK(Counter.Span(Span));
		const bool bRecording = UE_ONLINE_TRACE_IS_RECORDING(Counter.Span(Span));
		CHECK(bRecording == Span.IsRecording());
	}

	constexpr int32 NumMacroCallsPerPass = 7;
	constexpr int32 NumValuesPerRecordingPass = 5;

	bool IsText(const FString& Actual, const TCHAR* const Expected)
	{
		return Actual.Equals(Expected, ESearchCase::CaseSensitive);
	}
}

TEST_CASE("Macros - without a provider no value, event argument or error code is evaluated", "[OnlineTracing][Macro]")
{
	REQUIRE(GetTraceProvider() == nullptr);

	SECTION("A Null owned span.")
	{
		FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Null");
		FEvaluationCounter Counter;
		WriteEverything(Span, Counter);
		CHECK(Counter.NumValues == 0);
		CHECK(Counter.NumSpans == NumMacroCallsPerPass);
	}

	SECTION("A pass-through owned span and its handle.")
	{
		const FSpanContext Parent = TestUtils::MakeContext(1, ETraceFlags::Sampled);
		FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.PassThrough", { .Parent = Parent });
		REQUIRE(Span.IsValid());
		FEvaluationCounter Counter;
		WriteEverything(Span, Counter);
		const FSpanHandle Handle = Span.GetHandle();
		WriteEverything(Handle, Counter);
		CHECK(Counter.NumValues == 0);
		CHECK(Counter.NumSpans == 2 * NumMacroCallsPerPass);
	}

	SECTION("A scoped span.")
	{
		UE_ONLINE_TRACE_SCOPED_SPAN(Span, OnlineTracingTestScope, "Macro.Scoped");
		FEvaluationCounter Counter;
		WriteEverything(Span, Counter);
		CHECK(Counter.NumValues == 0);
		CHECK(Counter.NumSpans == NumMacroCallsPerPass);
	}
}

TEST_CASE("Macros - a recording span evaluates each value once and receives each write", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	{
		FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Recording", { .Kind = ESpanKind::Client });
		REQUIRE(Span.IsRecording());
		REQUIRE(Span.IsSampled());
		FEvaluationCounter Counter;
		WriteEverything(Span, Counter);
		CHECK(Counter.NumValues == NumValuesPerRecordingPass);
		CHECK(Counter.NumSpans == NumMacroCallsPerPass);
	}

	REQUIRE(Provider.GetNumStarted() == 1);
	const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
	CHECK(Started.Kind == ESpanKind::Client);
	CHECK(Started.bEnded);
	REQUIRE(Started.Writes.Num() == 6);
	CHECK(IsText(Started.Writes[0], TEXT("attr test.count=1")));
	CHECK(IsText(Started.Writes[1], TEXT("attr test.count=2")));
	CHECK(IsText(Started.Writes[2], TEXT("event macro.event")));
	CHECK(IsText(Started.Writes[3], TEXT("event macro.event_with_attributes test.count=3 test.flag=true")));
	CHECK(IsText(Started.Writes[4], TEXT("status Error macro.error")));
	CHECK(IsText(Started.Writes[5], TEXT("status Ok")));
}

TEST_CASE("Macros - SET_ATTR_SAMPLED writes only to sampled spans", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	const FSpanContext UnsampledParent = TestUtils::MakeContext(2, ETraceFlags::None);
	FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Unsampled", { .Parent = UnsampledParent });
	REQUIRE(Span.IsRecording());
	REQUIRE_FALSE(Span.IsSampled());

	FEvaluationCounter Counter;
	UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Span, TestAttributes::Count, Counter.Value(1));
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, Counter.Value(2));
	CHECK(Counter.NumValues == 1);
	Span.End();

	REQUIRE(Provider.GetNumStarted() == 1);
	REQUIRE(Provider.GetStarted(0).Writes.Num() == 1);
	CHECK(IsText(Provider.GetStarted(0).Writes[0], TEXT("attr test.count=2")));
}

TEST_CASE("Macros - writes after End() evaluate nothing", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Ended");
	Span.End();
	FEvaluationCounter Counter;
	WriteEverything(Span, Counter);
	CHECK(Counter.NumValues == 0);
	REQUIRE(Provider.GetNumStarted() == 1);
	CHECK(Provider.GetStarted(0).Writes.IsEmpty());
	CHECK(Provider.GetStarted(0).NumWritesAfterEnd == 0);
}

TEST_CASE("Macros - start options and parents are evaluated once, with or without a provider", "[OnlineTracing][Macro]")
{
	const FSpanContext Parent = TestUtils::MakeContext(3, ETraceFlags::Sampled);
	int32 NumOptionEvaluations = 0;

	SECTION("Without a provider, the span passes its parent through.")
	{
		REQUIRE(GetTraceProvider() == nullptr);
		const FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Options", { .Kind = ESpanKind::Producer, .Parent = (++NumOptionEvaluations, Parent) });
		CHECK(NumOptionEvaluations == 1);
		CHECK(TestUtils::IsSameContext(Span.GetContext(), Parent));
	}

	SECTION("With a provider that enables the scope, the span starts under its parent.")
	{
		Test::FFakeTraceProvider Provider;
		Provider.EnableScope(OnlineTracingTestScope);
		const FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Options", { .Kind = ESpanKind::Producer, .Parent = (++NumOptionEvaluations, Parent) });
		CHECK(NumOptionEvaluations == 1);
		REQUIRE(Provider.GetNumStarted() == 1);
		CHECK(TestUtils::IsSameContext(Provider.GetStarted(0).Parent, Parent));
	}
}

TEST_CASE("Macros - string values, and an error code held in an FTraceErrorCode", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	{
		UE_ONLINE_TRACE_SCOPED_SPAN(Span, OnlineTracingTestScope, "Macro.Strings");
		const FString Label(TEXT("label"));
		const FTraceErrorCode ErrorCode("converted.error");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, Label);
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "narrow");
		UE_ONLINE_TRACE_SET_ERROR(Span, ErrorCode);
	}
	REQUIRE(Provider.GetNumStarted() == 1);
	const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
	REQUIRE(Started.Writes.Num() == 3);
	CHECK(IsText(Started.Writes[0], TEXT("attr test.label=label")));
	CHECK(IsText(Started.Writes[1], TEXT("attr test.label=narrow")));
	CHECK(IsText(Started.Writes[2], TEXT("status Error converted.error")));
}

namespace
{
	FString MakeTemporaryText(const TCHAR* const Text, int32& NumCalls)
	{
		++NumCalls;
		return FString(Text);
	}
}

TEST_CASE("Macros - SET_ATTR and ADD_EVENT take temporary strings, which the provider copies", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	int32 NumCalls = 0;
	{
		FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Temporaries");
		REQUIRE(Span.IsRecording());
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, MakeTemporaryText(TEXT("from.set_attr"), NumCalls));
		UE_ONLINE_TRACE_ADD_EVENT(Span, "macro.temporaries", TestAttributes::Label, MakeTemporaryText(TEXT("from.add_event"), NumCalls), TestAttributes::Count, 3);
		Span.End();
	}

	// Each temporary string died at the end of its write's statement; what is read here is the provider's copy.
	CHECK(NumCalls == 2);
	REQUIRE(Provider.GetNumStarted() == 1);
	const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
	REQUIRE(Started.Writes.Num() == 2);
	CHECK(IsText(Started.Writes[0], TEXT("attr test.label=from.set_attr")));
	CHECK(IsText(Started.Writes[1], TEXT("event macro.temporaries test.label=from.add_event test.count=3")));
}

TEST_CASE("Macros - ADD_EVENT reads its values in argument order", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	{
		FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Order");
		REQUIRE(Span.IsRecording());
		int32 Counter = 0;
		UE_ONLINE_TRACE_ADD_EVENT(Span, "macro.increments", TestAttributes::Count, Counter++, TestAttributes::Ratio, Counter++);
		// A number is copied as it is read, so a later argument that changes the variable leaves the earlier value.
		Counter = 0;
		UE_ONLINE_TRACE_ADD_EVENT(Span, "macro.variable", TestAttributes::Count, Counter, TestAttributes::Ratio, ++Counter);
		Span.End();
	}

	REQUIRE(Provider.GetNumStarted() == 1);
	const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
	REQUIRE(Started.Writes.Num() == 2);
	CHECK(IsText(Started.Writes[0], TEXT("event macro.increments test.count=0 test.ratio=1")));
	CHECK(IsText(Started.Writes[1], TEXT("event macro.variable test.count=0 test.ratio=1")));
}

// A named attribute cannot reach a write. ADD_EVENT and SET_ATTR take keys and values, never an attribute, and only
// the write path can build one, inside the call, so a temporary string a value views lives until the write returns.
template <typename... ArgTypes>
concept CEventTakes = requires(const FSpanHandle& Span, const FSpanName& Name, ArgTypes&&... Args)
{
	Private::FSpanAccess::AddEvent(Span, Name, Private::TEventArguments{ Forward<ArgTypes>(Args)... });
};
constexpr bool bEventTakesNoAttributes = requires(const FSpanHandle& Span, const FSpanName& Name)
{
	Private::FSpanAccess::AddEvent(Span, Name);
};
template <typename AttributeType>
concept CEventTakesBracedAttribute = requires(const FSpanHandle& Span, const FSpanName& Name, AttributeType&& Attribute)
{
	Private::FSpanAccess::AddEvent(Span, Name, { Forward<AttributeType>(Attribute) });
};
template <typename AttributeType>
concept CSetAttributeTakesAttribute = requires(const FSpanHandle& Span, AttributeType&& Attribute)
{
	Private::FSpanAccess::SetAttribute(Span, TestAttributes::Label, Forward<AttributeType>(Attribute));
};
template <typename KeyType, typename ValueType>
concept CEventTakesBracedPair = requires(const FSpanHandle& Span, const FSpanName& Name, const KeyType& Key, ValueType&& Value)
{
	Private::FSpanAccess::AddEvent(Span, Name, { Key, Forward<ValueType>(Value) });
};
template <typename KeyType, typename ValueType>
concept CEventTakesBracedPairs = requires(const FSpanHandle& Span, const FSpanName& Name, const KeyType& Key, ValueType&& Value)
{
	Private::FSpanAccess::AddEvent(Span, Name, { { Key, Forward<ValueType>(Value) } });
};

using FCountKey = decltype((TestAttributes::Count));
using FFlagKey = decltype((TestAttributes::Flag));
using FLabelKey = decltype((TestAttributes::Label));

// What the macro passes: no attributes, or its flat arguments in one holder, such as a temporary string or two pairs.
// An empty holder is refused, as the macro passes none for an event without attributes.
static_assert(bEventTakesNoAttributes && !CEventTakes<>);
static_assert(CEventTakes<FLabelKey, FString> && CEventTakes<FCountKey, int32, FFlagKey, bool>);
// The braced forms do not compile, one pair or a list of them.
static_assert(!CEventTakesBracedPair<decltype(TestAttributes::Label), FString> && !CEventTakesBracedPair<decltype(TestAttributes::Count), int32>);
static_assert(!CEventTakesBracedPairs<decltype(TestAttributes::Label), FString> && !CEventTakesBracedPairs<decltype(TestAttributes::Count), int32>);
// A trailing key without a value, a value of another type, and a value where a key belongs.
static_assert(!CEventTakes<FCountKey> && !CEventTakes<FCountKey, int32, FLabelKey>);
static_assert(!CEventTakes<FCountKey, FString> && !CEventTakes<FFlagKey, int32> && !CEventTakes<FLabelKey, int64>);
static_assert(!CEventTakes<int32, FCountKey>);
// ADD_EVENT names only the first rule a mistake breaks, so one mistake raises one message.
template <typename... ArgTypes>
using TMistake = Private::TEventAttributeMistake<ArgTypes...>;
static_assert(TMistake<FCountKey, FCountKey, int32>::bOddCount && !TMistake<FCountKey, FCountKey, int32>::bNotAKey && !TMistake<FCountKey, FCountKey, int32>::bWrongType);
static_assert(TMistake<FCountKey, int32, FCountKey>::bOddCount && !TMistake<FCountKey, int32, FCountKey>::bNotAKey && !TMistake<FCountKey, int32, FCountKey>::bWrongType);
static_assert(!TMistake<int32, bool>::bOddCount && TMistake<int32, bool>::bNotAKey && !TMistake<int32, bool>::bWrongType);
static_assert(!TMistake<FFlagKey, int32>::bOddCount && !TMistake<FFlagKey, int32>::bNotAKey && TMistake<FFlagKey, int32>::bWrongType);
static_assert(!TMistake<FCountKey, int32>::bOddCount && !TMistake<FCountKey, int32>::bNotAKey && !TMistake<FCountKey, int32>::bWrongType);
// An attribute, named or not, reaches no write, in an event or as a value.
static_assert(!CEventTakes<FSpanAttribute&> && !CEventTakes<const FSpanAttribute&> && !CEventTakes<FSpanAttribute>);
static_assert(!CEventTakes<FLabelKey, const FSpanAttribute&> && !CEventTakes<FCountKey, FSpanAttribute>);
static_assert(!CEventTakesBracedAttribute<FSpanAttribute&> && !CEventTakesBracedAttribute<const FSpanAttribute&> && !CEventTakesBracedAttribute<FSpanAttribute>);
static_assert(!CSetAttributeTakesAttribute<FSpanAttribute&> && !CSetAttributeTakesAttribute<FSpanAttribute>);

// The write macros' own handle has a name no caller expression spells, so a caller may name a variable after its prefix.
TEST_CASE("Macros - a caller's variable named OnlineTracePrivateSpan is the one a write reads", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	SECTION("A sampled span of that name, read in another span's writes and written to.")
	{
		{
			FOwnedSpan OnlineTracePrivateSpan = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.CallerSpan");
			FOwnedSpan Target = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Target", { .Parent = TestUtils::MakeContext(4, ETraceFlags::None) });
			REQUIRE(OnlineTracePrivateSpan.IsSampled());
			REQUIRE(Target.IsRecording());
			REQUIRE_FALSE(Target.IsSampled());
			UE_ONLINE_TRACE_SET_ATTR(Target, TestAttributes::Flag, OnlineTracePrivateSpan.IsSampled());
			UE_ONLINE_TRACE_ADD_EVENT(Target, "macro.caller_span", TestAttributes::Flag, OnlineTracePrivateSpan.IsSampled());
			UE_ONLINE_TRACE_SET_ATTR_SAMPLED(OnlineTracePrivateSpan, TestAttributes::Count, 7);
			UE_ONLINE_TRACE_SET_OK(OnlineTracePrivateSpan);
		}

		REQUIRE(Provider.GetNumStarted() == 2);
		const Test::FFakeTraceProvider::FStartedSpan CallerSpan = Provider.GetStarted(0);
		const Test::FFakeTraceProvider::FStartedSpan TargetSpan = Provider.GetStarted(1);
		CHECK(IsText(CallerSpan.Name, TEXT("Macro.CallerSpan")));
		REQUIRE(CallerSpan.Writes.Num() == 2);
		CHECK(IsText(CallerSpan.Writes[0], TEXT("attr test.count=7")));
		CHECK(IsText(CallerSpan.Writes[1], TEXT("status Ok")));
		CHECK(IsText(TargetSpan.Name, TEXT("Macro.Target")));
		REQUIRE(TargetSpan.Writes.Num() == 2);
		CHECK(IsText(TargetSpan.Writes[0], TEXT("attr test.flag=true")));
		CHECK(IsText(TargetSpan.Writes[1], TEXT("event macro.caller_span test.flag=true")));
	}

	SECTION("A value of that name, as an attribute value, an event argument and an error code.")
	{
		{
			FOwnedSpan Target = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Target");
			REQUIRE(Target.IsRecording());
			{
				const ANSICHAR* const OnlineTracePrivateSpan = "macro.caller_value";
				UE_ONLINE_TRACE_SET_ATTR(Target, TestAttributes::Label, OnlineTracePrivateSpan);
				UE_ONLINE_TRACE_ADD_EVENT(Target, "macro.event", TestAttributes::Label, OnlineTracePrivateSpan);
			}
			{
				const FTraceErrorCode OnlineTracePrivateSpan("macro.caller_value");
				UE_ONLINE_TRACE_SET_ERROR(Target, OnlineTracePrivateSpan);
			}
		}

		REQUIRE(Provider.GetNumStarted() == 1);
		const Test::FFakeTraceProvider::FStartedSpan TargetSpan = Provider.GetStarted(0);
		REQUIRE(TargetSpan.Writes.Num() == 3);
		CHECK(IsText(TargetSpan.Writes[0], TEXT("attr test.label=macro.caller_value")));
		CHECK(IsText(TargetSpan.Writes[1], TEXT("event macro.event test.label=macro.caller_value")));
		CHECK(IsText(TargetSpan.Writes[2], TEXT("status Error macro.caller_value")));
	}
}

TEST_CASE("Macros - two writes on one line, side by side or one inside the other's value, reach their own spans", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	int32 NumInnerWrites = 0;
	{
		FOwnedSpan First = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.First");
		FOwnedSpan Second = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Second");
		REQUIRE(First.IsSampled());
		REQUIRE(Second.IsSampled());
		// Each pair of writes is on one line, so the handles the macros declare get their names from the same line.
		UE_ONLINE_TRACE_SET_ATTR(First, TestAttributes::Count, 1); UE_ONLINE_TRACE_SET_ATTR(Second, TestAttributes::Count, 2);
		UE_ONLINE_TRACE_SET_ATTR(First, TestAttributes::Count, [&Second, &NumInnerWrites]() { UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Second, TestAttributes::Count, ++NumInnerWrites + 3); return 3; }());
	}

	CHECK(NumInnerWrites == 1);
	REQUIRE(Provider.GetNumStarted() == 2);
	const Test::FFakeTraceProvider::FStartedSpan FirstSpan = Provider.GetStarted(0);
	const Test::FFakeTraceProvider::FStartedSpan SecondSpan = Provider.GetStarted(1);
	CHECK(IsText(FirstSpan.Name, TEXT("Macro.First")));
	REQUIRE(FirstSpan.Writes.Num() == 2);
	CHECK(IsText(FirstSpan.Writes[0], TEXT("attr test.count=1")));
	CHECK(IsText(FirstSpan.Writes[1], TEXT("attr test.count=3")));
	CHECK(IsText(SecondSpan.Name, TEXT("Macro.Second")));
	REQUIRE(SecondSpan.Writes.Num() == 2);
	CHECK(IsText(SecondSpan.Writes[0], TEXT("attr test.count=2")));
	CHECK(IsText(SecondSpan.Writes[1], TEXT("attr test.count=4")));
}

namespace
{
	/** Writes __FUNCTION__ and __func__ to Span through the macros, and returns __FUNCTION__ as this function sees it. */
	FString WriteEnclosingFunctionName(const FSpanHandle& Span)
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, __FUNCTION__);
		UE_ONLINE_TRACE_ADD_EVENT(Span, "macro.function", TestAttributes::Label, __func__);
		return FString(__FUNCTION__);
	}
}

TEST_CASE("Macros - __FUNCTION__ and __func__ in a write name the enclosing function", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);
	FString Expected;
	{
		const FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.FunctionName");
		REQUIRE(Span.IsRecording());
		Expected = WriteEnclosingFunctionName(Span.GetHandle());
	}

	CHECK(Expected.EndsWith(TEXT("WriteEnclosingFunctionName"), ESearchCase::CaseSensitive));
	REQUIRE(Provider.GetNumStarted() == 1);
	const Test::FFakeTraceProvider::FStartedSpan Started = Provider.GetStarted(0);
	REQUIRE(Started.Writes.Num() == 2);
	INFO("Expected __FUNCTION__: " << TCHAR_TO_UTF8(*Expected));
	INFO("Recorded: " << TCHAR_TO_UTF8(*Started.Writes[0]) << " | " << TCHAR_TO_UTF8(*Started.Writes[1]));
	CHECK(IsText(Started.Writes[0], *(FString(TEXT("attr test.label=")) + Expected)));
	CHECK(IsText(Started.Writes[1], TEXT("event macro.function test.label=WriteEnclosingFunctionName")));
}

TEST_CASE("Macros - SPAN and SCOPED_SPAN are current in their scope; ACTIVATE restores at scope exit", "[OnlineTracing][Macro]")
{
	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(OnlineTracingTestScope);

	const FSpanContext Outer = TestUtils::MakeContext(4, ETraceFlags::Sampled);
	{
		UE_ONLINE_TRACE_ACTIVATE(Outer);
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
		{
			UE_ONLINE_TRACE_SPAN(OnlineTracingTestScope, "Macro.Anonymous");
			REQUIRE(Provider.GetNumStarted() == 1);
			CHECK(TestUtils::IsSameContext(Provider.GetStarted(0).Parent, Outer));
			CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Provider.GetStarted(0).Context));
			{
				UE_ONLINE_TRACE_SCOPED_SPAN(Inner, OnlineTracingTestScope, "Macro.Named");
				CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Inner.GetContext()));
				REQUIRE(Provider.GetNumStarted() == 2);
				CHECK(TestUtils::IsSameContext(Provider.GetStarted(1).Parent, Provider.GetStarted(0).Context));
			}
			CHECK(Provider.GetStarted(1).bEnded);
			CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Provider.GetStarted(0).Context));
		}
		CHECK(Provider.GetStarted(0).bEnded);
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
	}
	CHECK_FALSE(GetCurrentSpanContext().IsValid());
}

// A temporary owning span ends with its statement, so neither its handle nor its context can be taken from it: a
// write through the handle would be dropped, an activation would make an ended span current, and a reference to the
// context would dangle.
template <typename SpanType>
concept CHandleCanBeTaken = requires(SpanType&& Span) { Forward<SpanType>(Span).GetHandle(); };
template <typename SpanType>
concept CContextCanBeTaken = requires(SpanType&& Span) { Forward<SpanType>(Span).GetContext(); };
template <typename ScopeType>
concept CStartedSpanHandleCanBeTaken = requires(const ScopeType& Scope) { StartSpan(Scope, "Macro.Temporary").GetHandle(); };
template <typename ScopeType>
concept CStartedSpanCanBeQueried = requires(const ScopeType& Scope) { StartSpan(Scope, "Macro.Temporary").IsValid(); };

static_assert(CHandleCanBeTaken<FOwnedSpan&> && CHandleCanBeTaken<const FOwnedSpan&> && CHandleCanBeTaken<const FScopedSpan&>);
static_assert(!CHandleCanBeTaken<FOwnedSpan> && !CHandleCanBeTaken<const FOwnedSpan> && !CHandleCanBeTaken<FScopedSpan>);
static_assert(CContextCanBeTaken<const FOwnedSpan&> && CContextCanBeTaken<const FScopedSpan&>);
static_assert(!CContextCanBeTaken<FOwnedSpan> && !CContextCanBeTaken<const FOwnedSpan> && !CContextCanBeTaken<FScopedSpan>);
static_assert(CStartedSpanCanBeQueried<FTraceScope> && !CStartedSpanHandleCanBeTaken<FTraceScope>);

// A temporary handle's context is refused too: the reference would dangle once the statement ends. Name the handle
// first, then take its context.
template <typename ProviderType>
concept CStartedHandleContextCanBeTaken = requires(ProviderType& Provider, const FSpanStartRequest& Request) { Provider.StartSpan(Request).GetContext(); };
template <typename ProviderType>
concept CStartedHandleCanBeQueried = requires(ProviderType& Provider, const FSpanStartRequest& Request) { Provider.StartSpan(Request).IsValid(); };

static_assert(!CContextCanBeTaken<FSpanHandle> && !CContextCanBeTaken<const FSpanHandle> && !CStartedHandleContextCanBeTaken<Test::FFakeTraceProvider>);
// Positive controls: a named handle, through any reference, still gives its context, and a temporary can be queried.
static_assert(CContextCanBeTaken<FSpanHandle&> && CContextCanBeTaken<const FSpanHandle&> && CStartedHandleCanBeQueried<Test::FFakeTraceProvider>);

TEST_CASE("Macros - ACTIVATE of a temporary invalid context leaves nothing current", "[OnlineTracing][Macro]")
{
	const FSpanContext Outer = TestUtils::MakeContext(6, ETraceFlags::Sampled);
	UE_ONLINE_TRACE_ACTIVATE(Outer);
	{
		UE_ONLINE_TRACE_ACTIVATE(FSpanContext());
		CHECK_FALSE(GetCurrentSpanContext().IsValid());
	}
	{
		UE_ONLINE_TRACE_ACTIVATE(FSpanHandle());
		CHECK_FALSE(GetCurrentSpanContext().IsValid());
	}
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
}

TEST_CASE("Macros - SPAN without a provider leaves the current context alone", "[OnlineTracing][Macro]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	const FSpanContext Outer = TestUtils::MakeContext(5, ETraceFlags::Sampled);
	UE_ONLINE_TRACE_ACTIVATE(Outer);
	{
		UE_ONLINE_TRACE_SPAN(OnlineTracingTestScope, "Macro.Anonymous");
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
		const FOwnedSpan Child = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.Child");
		CHECK(TestUtils::IsSameContext(Child.GetContext(), Outer));
	}
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
}

TEST_CASE_METHOD(Test::FScopedTestTraceProvider, "Macros - SPAN in a disabled scope starts nothing; in an enabled one it is Internal", "[OnlineTracing][Macro]")
{
	const FSpanContext Outer = TestUtils::MakeContext(6, ETraceFlags::Sampled);
	UE_ONLINE_TRACE_ACTIVATE(Outer);
	Get().SetScopeEnabled(OnlineTracingTestScope.GetName(), false);
	REQUIRE_FALSE(OnlineTracingTestScope.IsEnabled());
	{
		UE_ONLINE_TRACE_SPAN(OnlineTracingTestScope, "Macro.Disabled");
		CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Outer));
	}
	CHECK(Get().GetNumSpans() == 0);

	Get().SetScopeEnabled(OnlineTracingTestScope.GetName(), true);
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	{
		UE_ONLINE_TRACE_SPAN(OnlineTracingTestScope, "Macro.Enabled");
	}
	const Test::FRecordedSpan* const Enabled = Get().FindSpan("Macro.Enabled");
	REQUIRE(Enabled != nullptr);
	CHECK(Enabled->Kind == ESpanKind::Internal);
	CHECK(Enabled->ParentSpanId == Outer.GetSpanId());
	CHECK(Get().GetNumSpans() == 1);
}

TEST_CASE_METHOD(Test::FScopedTestTraceProvider, "Macros - a temporary handle given to a write reaches the span", "[OnlineTracing][Macro]")
{
	FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Macro.TemporaryHandle");
	UE_ONLINE_TRACE_SET_ATTR(FSpanHandle(Span.GetHandle()), TestAttributes::Count, 7);
	Span.End();
	const Test::FRecordedSpan* const Recorded = Get().FindSpan("Macro.TemporaryHandle");
	REQUIRE(Recorded != nullptr);
	const Test::FRecordedAttribute* const Count = Recorded->FindAttribute("test.count");
	REQUIRE(Count != nullptr);
	REQUIRE(Count->Value.IsType<int64>());
	CHECK(Count->Value.Get<int64>() == 7);
}

} // UE::Online::Trace
