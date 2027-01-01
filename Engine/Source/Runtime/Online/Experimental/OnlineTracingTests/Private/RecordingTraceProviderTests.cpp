// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "HAL/PlatformProcess.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringBuilder.h"
#include "Misc/TVariant.h"
#include "Online/Trace/OnlineTracing.h"
#include "Online/Trace/Test/RecordedSpan.h"
#include "Online/Trace/Test/RecordingTraceProvider.h"
#include "Online/Trace/Test/ScopedTestTraceProvider.h"
#include "Online/Trace/TraceProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "Tests/EnsureScope.h"

#include <type_traits>

// The recorder's own behavior: ids, the rules of span behavior, capacity, sampling, lookups, the fixture and
// thread safety.

namespace UE::Online::Trace::Test
{

namespace
{
	bool IsText(const FString& Actual, const TCHAR* const Expected)
	{
		return Actual.Equals(Expected, ESearchCase::CaseSensitive);
	}

	/** The recorded span with this name; fails the test when there is none. */
	const FRecordedSpan& RequireSpan(const FRecordingTraceProvider& Recorder, const FAnsiStringView Name)
	{
		const FRecordedSpan* const Span = Recorder.FindSpan(Name);
		REQUIRE(Span != nullptr);
		return *Span;
	}

	/** The attribute with this name on a span or event; fails the test when there is none. */
	template <typename RecordType>
	const FRecordedAttribute& RequireAttribute(const RecordType& Record, const FAnsiStringView Name)
	{
		const FRecordedAttribute* const Attribute = Record.FindAttribute(Name);
		REQUIRE(Attribute != nullptr);
		return *Attribute;
	}

	/** Writes a status straight to the recorder, as the macros cannot write Unset or an Ok with a code. */
	void WriteStatus(const FOwnedSpan& Span, const ESpanStatus Status, const FAnsiStringView Code)
	{
		::UE::Online::Trace::Private::FSpanAccess::SetStatus(Span.GetHandle(), Status, Code);
	}

	/** Writes an attribute straight to the recorder, past the macros' IsRecording() check. */
	template <EAttributeType Type, typename ValueType>
	void WriteDirectly(const FOwnedSpan& Span, const TAttributeKey<Type>& Key, ValueType&& Value)
	{
		::UE::Online::Trace::Private::FSpanAccess::SetAttribute(Span.GetHandle(), Key, Forward<ValueType>(Value));
	}

	/** The recorded value of an attribute, of type ValueType; fails the test when it holds another type. */
	template <typename ValueType>
	const ValueType& RequireValue(const FRecordedAttribute& Attribute)
	{
		REQUIRE(Attribute.Value.IsType<ValueType>());
		return Attribute.Value.Get<ValueType>();
	}

	/** Starts a span through the provider interface, with no owner to end it. */
	FSpanHandle StartUnowned(ITraceProvider& Provider, const FSpanName Name, const FSpanContext& Parent = FSpanContext())
	{
		return Provider.StartSpan(FSpanStartRequest{ OnlineTracingTestScope, Name, ESpanKind::Internal, Parent });
	}

	// Instrumented code and tests reach the recorder's provider side only through the provider interfaces: each call
	// is refused on the recorder and accepted on the interface that declares it.
	template <typename Type>
	concept CCallsShouldEnableScope = requires(Type& Provider, const FTraceScope& Scope) { Provider.ShouldEnableScope(Scope); };
	template <typename Type>
	concept CCallsStartSpan = requires(Type& Provider, const FSpanStartRequest& Request) { Provider.StartSpan(Request); };
	template <typename Type>
	concept CCallsIsRecording = requires(Type& Recorder, const FSpanRecordId Id) { Recorder.IsRecording(Id); };
	template <typename Type>
	concept CCallsSetStatus = requires(Type& Recorder, const FSpanRecordId Id) { Recorder.SetStatus(Id, ESpanStatus::Ok, FAnsiStringView()); };
	template <typename Type>
	concept CCallsEnd = requires(Type& Recorder, const FSpanRecordId Id) { Recorder.End(Id); };
	static_assert(CCallsShouldEnableScope<ITraceProvider> && !CCallsShouldEnableScope<FRecordingTraceProvider>);
	static_assert(CCallsStartSpan<ITraceProvider> && !CCallsStartSpan<FRecordingTraceProvider>);
	static_assert(CCallsIsRecording<ISpanRecorder> && !CCallsIsRecording<FRecordingTraceProvider>);
	static_assert(CCallsSetStatus<ISpanRecorder> && !CCallsSetStatus<FRecordingTraceProvider>);
	static_assert(CCallsEnd<ISpanRecorder> && !CCallsEnd<FRecordingTraceProvider>);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - ids are deterministic and keep counting after Reset()", "[OnlineTracing][Recorder]")
{
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Recorder.Root");
	const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Root });
	const FOwnedSpan SecondRoot = StartSpan(OnlineTracingTestScope, "Recorder.SecondRoot");

	CHECK(Root.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(1));
	CHECK(Root.GetContext().GetTraceId() == FRecordingTraceProvider::MakeTraceId(1));
	CHECK(Child.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(2));
	CHECK(Child.GetContext().GetTraceId() == FRecordingTraceProvider::MakeTraceId(1));
	CHECK(SecondRoot.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(3));
	CHECK(SecondRoot.GetContext().GetTraceId() == FRecordingTraceProvider::MakeTraceId(3));

	CHECK(IsText(LexToString(FRecordingTraceProvider::MakeSpanId(1)), TEXT("0000000000000001")));
	CHECK(IsText(LexToString(FRecordingTraceProvider::MakeSpanId(0x1234)), TEXT("0000000000001234")));
	CHECK(IsText(LexToString(FRecordingTraceProvider::MakeTraceId(0xabc)), TEXT("00000000000000000000000000000abc")));

	Get().Reset();
	CHECK(Get().GetNumSpans() == 0);
	CHECK(Get().GetSpans().IsEmpty());

	SECTION("Spans started before Reset() no longer record, and writes to them are ignored.")
	{
		CHECK_FALSE(Root.IsRecording());
		CHECK_FALSE(Child.IsRecording());
		WriteDirectly(Root, TestAttributes::Count, 1);
		Root.GetHandle().End();
		CHECK(Get().GetNumSpans() == 0);
	}

	SECTION("Ids keep counting, so a span started after Reset() never shares an id with an earlier one.")
	{
		const FOwnedSpan Again = StartSpan(OnlineTracingTestScope, "Recorder.Again");
		CHECK(Again.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(4));
		CHECK(Again.GetContext().GetTraceId() == FRecordingTraceProvider::MakeTraceId(4));

		const FOwnedSpan ChildOfEarlier = StartSpan(OnlineTracingTestScope, "Recorder.ChildOfEarlier", { .Parent = Root });
		CHECK(ChildOfEarlier.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(5));
		CHECK(ChildOfEarlier.GetContext().GetTraceId() == Root.GetContext().GetTraceId());
		const FRecordedSpan* const RecordedChild = Get().FindSpan("Recorder.ChildOfEarlier");
		REQUIRE(RecordedChild != nullptr);
		CHECK(RecordedChild->ParentSpanId == Root.GetContext().GetSpanId());
		CHECK(Get().FindSpan(Root.GetContext()) == nullptr);
		CHECK(Get().GetChildren(*RecordedChild).IsEmpty());
	}

	SECTION("A handle from before Reset() does not reach the span that now uses its slot.")
	{
		const FOwnedSpan Again = StartSpan(OnlineTracingTestScope, "Recorder.Again");
		REQUIRE(Get().GetNumSpans() == 1);
		CHECK_FALSE(Root.IsRecording());

		// Written past the macros' IsRecording() check, so the recorder's own check is what is tested.
		WriteDirectly(Root, TestAttributes::Count, 1);
		::UE::Online::Trace::Private::FSpanAccess::AddEvent(Root.GetHandle(), "recorder.stale");
		WriteStatus(Root, ESpanStatus::Error, "recorder.stale");
		Root.GetHandle().End();

		const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Again");
		REQUIRE(Recorded != nullptr);
		CHECK(Again.IsRecording());
		CHECK(Recorded->Attributes.IsEmpty());
		CHECK(Recorded->Events.IsEmpty());
		CHECK(Recorded->Status == ESpanStatus::Unset);
		CHECK_FALSE(Recorded->bEnded);
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a span records its scope, name, kind, context and parent", "[OnlineTracing][Recorder]")
{
	const FSpanContext Remote = TestUtils::MakeContext(1, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
	FOwnedSpan Server = StartSpan(OnlineTracingTestScope, "Recorder.Server", { .Kind = ESpanKind::Server, .Parent = Remote });
	FOwnedSpan Client = StartSpan(OnlineTracingOtherTestScope, "Recorder.Client", { .Kind = ESpanKind::Client, .Parent = Server });

	const FRecordedSpan* const ServerSpan = Get().FindSpan("Recorder.Server");
	REQUIRE(ServerSpan != nullptr);
	CHECK(IsText(ServerSpan->Scope, TEXT("OnlineTracing.Test")));
	CHECK(ServerSpan->Kind == ESpanKind::Server);
	CHECK(ServerSpan->Status == ESpanStatus::Unset);
	CHECK(ServerSpan->ErrorCode.IsEmpty());
	CHECK(TestUtils::IsSameContext(ServerSpan->Context, Server.GetContext()));
	CHECK(ServerSpan->Context.GetTraceId() == Remote.GetTraceId());
	CHECK_FALSE(ServerSpan->Context.IsRemote());
	CHECK(ServerSpan->ParentSpanId == Remote.GetSpanId());
	CHECK(ServerSpan->bRemoteParent);
	CHECK_FALSE(ServerSpan->bEnded);
	CHECK(ServerSpan->Attributes.IsEmpty());
	CHECK(ServerSpan->Events.IsEmpty());

	const FRecordedSpan* const ClientSpan = Get().FindSpan("Recorder.Client");
	REQUIRE(ClientSpan != nullptr);
	CHECK(IsText(ClientSpan->Scope, TEXT("OnlineTracing.OtherTest")));
	CHECK(ClientSpan->Kind == ESpanKind::Client);
	CHECK(ClientSpan->ParentSpanId == Server.GetContext().GetSpanId());
	CHECK_FALSE(ClientSpan->bRemoteParent);

	Client.End();
	Server.End();
	CHECK(RequireSpan(Get(), "Recorder.Server").bEnded);
	CHECK(RequireSpan(Get(), "Recorder.Client").bEnded);
	CHECK(Get().FindSpan("Recorder.Missing") == nullptr);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - attributes keep their type and are recorded before any redaction", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Attributes");
	const FString WideLabel(TEXT("wide text"));
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Flag, true);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, -42);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 0.25);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, WideLabel);
	Span.End();

	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Attributes");
	REQUIRE(Recorded != nullptr);
	REQUIRE(Recorded->Attributes.Num() == 4);
	CHECK(IsText(Recorded->Attributes[0].Name, TEXT("test.flag")));
	CHECK(IsText(Recorded->Attributes[1].Name, TEXT("test.count")));
	CHECK(IsText(Recorded->Attributes[2].Name, TEXT("test.ratio")));
	CHECK(IsText(Recorded->Attributes[3].Name, TEXT("test.label")));

	const FRecordedAttribute* const Flag = Recorded->FindAttribute("test.flag");
	REQUIRE(Flag != nullptr);
	REQUIRE(Flag->Value.IsType<bool>());
	CHECK(Flag->Value.Get<bool>());
	CHECK(Flag->Sensitivity == EAttributeSensitivity::None);

	const FRecordedAttribute* const Count = Recorded->FindAttribute("test.count");
	REQUIRE(Count != nullptr);
	REQUIRE(Count->Value.IsType<int64>());
	CHECK(Count->Value.Get<int64>() == -42);

	const FRecordedAttribute* const Ratio = Recorded->FindAttribute("test.ratio");
	REQUIRE(Ratio != nullptr);
	REQUIRE(Ratio->Value.IsType<double>());
	CHECK(Ratio->Value.Get<double>() == 0.25);
	CHECK(Ratio->Sensitivity == EAttributeSensitivity::Pii);

	const FRecordedAttribute* const Label = Recorded->FindAttribute("test.label");
	REQUIRE(Label != nullptr);
	REQUIRE(Label->Value.IsType<FString>());
	CHECK(IsText(Label->Value.Get<FString>(), TEXT("wide text")));
	CHECK(Label->Sensitivity == EAttributeSensitivity::Sensitive);

	CHECK(Recorded->FindAttribute("test.missing") == nullptr);
	CHECK(Recorded->FindAttribute("TEST.COUNT") == nullptr);
	CHECK(Recorded->NumDroppedAttributes == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - values keep their full precision", "[OnlineTracing][Recorder]")
{
	// 0.1 has no exact float, and 2^40 does not fit 32 bits, so a write that narrows either changes the value.
	constexpr int64 Beyond32Bits = int64(1) << 40;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Precision");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 0.1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, Beyond32Bits);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.precision", TestAttributes::Ratio, 0.1, TestAttributes::Count, -Beyond32Bits);
	Span.End();

	const FRecordedSpan& Recorded = RequireSpan(Get(), "Recorder.Precision");
	CHECK(RequireValue<double>(RequireAttribute(Recorded, "test.ratio")) == 0.1);
	CHECK(RequireValue<int64>(RequireAttribute(Recorded, "test.count")) == Beyond32Bits);
	const FRecordedEvent* const Event = Recorded.FindEvent("recorder.precision");
	REQUIRE(Event != nullptr);
	CHECK(RequireValue<double>(RequireAttribute(*Event, "test.ratio")) == 0.1);
	CHECK(RequireValue<int64>(RequireAttribute(*Event, "test.count")) == -Beyond32Bits);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - an integer written to a Double key is rounded above 2^53", "[OnlineTracing][Recorder]")
{
	// 2^53 + 1 is the first integer a double cannot hold; it rounds to 2^53.
	constexpr int64 FirstInexact = (int64(1) << 53) + 1;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Rounded");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, FirstInexact);
	Span.End();

	CHECK(RequireValue<double>(RequireAttribute(RequireSpan(Get(), "Recorder.Rounded"), "test.ratio")) == 9007199254740992.0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - string values arrive as TCHAR, UTF-8 or narrow text", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Strings");

	SECTION("A narrow literal.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "narrow");
		CHECK(IsText(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")), TEXT("narrow")));
	}

	SECTION("A UTF-8 view.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, UTF8TEXTVIEW("utf8"));
		CHECK(IsText(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")), TEXT("utf8")));
	}

	SECTION("A TCHAR view.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, TEXTVIEW("tchar"));
		CHECK(IsText(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")), TEXT("tchar")));
	}

	SECTION("A string builder, a TCHAR pointer and an FString.")
	{
		TStringBuilder<16> Builder;
		Builder << TEXT("built");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, Builder);
		CHECK(IsText(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")), TEXT("built")));
		const TCHAR* const Pointer = TEXT("pointer");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, Pointer);
		CHECK(IsText(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")), TEXT("pointer")));
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, FString(TEXT("owned")));
		CHECK(IsText(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")), TEXT("owned")));
	}

	SECTION("An empty string.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "");
		CHECK(RequireValue<FString>(RequireAttribute(RequireSpan(Get(), "Recorder.Strings"), "test.label")).IsEmpty());
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - Ok is final, Unset is ignored and a code is kept only with Error", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Status");
	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Status");
	REQUIRE(Recorded != nullptr);

	SECTION("Unset on a new span changes nothing.")
	{
		WriteStatus(Span, ESpanStatus::Unset, "ignored");
		CHECK(Recorded->Status == ESpanStatus::Unset);
		CHECK(Recorded->ErrorCode.IsEmpty());
	}

	SECTION("Unset after Error keeps the error and its code.")
	{
		UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.failed");
		WriteStatus(Span, ESpanStatus::Unset, "");
		CHECK(Recorded->Status == ESpanStatus::Error);
		CHECK(IsText(Recorded->ErrorCode, TEXT("recorder.failed")));
	}

	SECTION("A later Error replaces the code.")
	{
		UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.first");
		UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.second");
		CHECK(Recorded->Status == ESpanStatus::Error);
		CHECK(IsText(Recorded->ErrorCode, TEXT("recorder.second")));
	}

	SECTION("Ok after Error clears the code, and stays Ok.")
	{
		UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.failed");
		UE_ONLINE_TRACE_SET_OK(Span);
		CHECK(Recorded->Status == ESpanStatus::Ok);
		CHECK(Recorded->ErrorCode.IsEmpty());

		UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.late");
		WriteStatus(Span, ESpanStatus::Unset, "");
		CHECK(Recorded->Status == ESpanStatus::Ok);
		CHECK(Recorded->ErrorCode.IsEmpty());
	}

	SECTION("An Ok written with a code keeps no code.")
	{
		WriteStatus(Span, ESpanStatus::Ok, "not.an.error");
		CHECK(Recorded->Status == ESpanStatus::Ok);
		CHECK(Recorded->ErrorCode.IsEmpty());
	}

	SECTION("An error code is copied.")
	{
		ANSICHAR Code[] = "recorder.copied";
		WriteStatus(Span, ESpanStatus::Error, FAnsiStringView(Code, UE_ARRAY_COUNT(Code) - 1));
		Code[0] = 'X';
		CHECK(IsText(Recorded->ErrorCode, TEXT("recorder.copied")));
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a repeated key keeps its last value as one entry", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Repeated");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "first");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 2);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "second");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 3);

	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Repeated");
	REQUIRE(Recorded != nullptr);
	REQUIRE(Recorded->Attributes.Num() == 2);
	CHECK(IsText(Recorded->Attributes[0].Name, TEXT("test.count")));
	CHECK(RequireValue<int64>(Recorded->Attributes[0]) == 3);
	CHECK(IsText(Recorded->Attributes[1].Name, TEXT("test.label")));
	CHECK(IsText(RequireValue<FString>(Recorded->Attributes[1]), TEXT("second")));
}

namespace ConflictingKeys
{
	// Named like TestAttributes::Count, but declared with another type, or with another sensitivity.
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CountAsText, "test.count", None, Identifier, 4096);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(CountAsPii, Int64, "test.count", Pii);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a key named like a stored one but declared otherwise is reported", "[OnlineTracing][Recorder]")
{
#if DO_ENSURE
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Conflict");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);

	ResetEnsureState();
	FString Message;
	FEnsureScope Ensures([&Message](const FEnsureHandlerArgs& Args)
	{
		Message = Args.Message;
		return true;
	});

	SECTION("Another type.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, ConflictingKeys::CountAsText, "one");
		CHECK(Ensures.GetCount() == 1);
		CHECK(Message.Contains(TEXT("test.count"), ESearchCase::CaseSensitive));
	}

	SECTION("Another sensitivity.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, ConflictingKeys::CountAsPii, 2);
		CHECK(Ensures.GetCount() == 1);
		CHECK(Message.Contains(TEXT("test.count"), ESearchCase::CaseSensitive));
	}

	SECTION("Within one event.")
	{
		UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.conflict", TestAttributes::Count, 1, ConflictingKeys::CountAsPii, 2);
		CHECK(Ensures.GetCount() == 1);
		CHECK(Message.Contains(TEXT("test.count"), ESearchCase::CaseSensitive));
	}
	SECTION("The same declaration again is not reported.")
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 3);
		CHECK(Ensures.GetCount() == 0);
		CHECK(RequireValue<int64>(RequireAttribute(RequireSpan(Get(), "Recorder.Conflict"), "test.count")) == 3);
	}
#else
	SKIP("Only builds with ensures report a key declared twice.");
#endif
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - events keep their order and their attributes", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Events");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.first", TestAttributes::Count, 1, TestAttributes::Label, "one");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.second");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.first", TestAttributes::Count, 3, TestAttributes::Count, 4);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.fourth");

	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Events");
	REQUIRE(Recorded != nullptr);
	REQUIRE(Recorded->Events.Num() == 4);

	const FRecordedEvent& First = Recorded->Events[0];
	CHECK(IsText(First.Name, TEXT("recorder.first")));
	REQUIRE(First.Attributes.Num() == 2);
	CHECK(IsText(First.Attributes[0].Name, TEXT("test.count")));
	CHECK(RequireValue<int64>(First.Attributes[0]) == 1);
	CHECK(IsText(First.Attributes[1].Name, TEXT("test.label")));
	CHECK(IsText(RequireValue<FString>(RequireAttribute(First, "test.label")), TEXT("one")));
	CHECK(First.Attributes[1].Sensitivity == EAttributeSensitivity::Sensitive);

	CHECK(IsText(Recorded->Events[1].Name, TEXT("recorder.second")));
	CHECK(Recorded->Events[1].Attributes.IsEmpty());

	const FRecordedEvent& Third = Recorded->Events[2];
	CHECK(IsText(Third.Name, TEXT("recorder.first")));
	REQUIRE(Third.Attributes.Num() == 1);
	CHECK(RequireValue<int64>(Third.Attributes[0]) == 4);

	CHECK(IsText(Recorded->Events[3].Name, TEXT("recorder.fourth")));

	CHECK(Recorded->FindEvent("recorder.first") == &Recorded->Events[0]);
	CHECK(Recorded->FindEvent("recorder.missing") == nullptr);
	CHECK(Recorded->Attributes.IsEmpty());
	CHECK(Recorded->NumDroppedEvents == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - writes after End() are ignored and End() repeats safely", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Ended");
	const FSpanHandle Handle = Span.GetHandle();
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	CHECK(Handle.IsRecording());

	Handle.End();
	CHECK_FALSE(Span.IsRecording());
	CHECK_FALSE(Handle.IsRecording());

	UE_ONLINE_TRACE_SET_ATTR(Handle, TestAttributes::Count, 2);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "late");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.late");
	UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.late");
	WriteStatus(Span, ESpanStatus::Error, "recorder.direct");
	::UE::Online::Trace::Private::FSpanAccess::SetAttribute(Handle, TestAttributes::Count, 3);
	::UE::Online::Trace::Private::FSpanAccess::AddEvent(Handle, "recorder.direct");
	Span.End();
	Handle.End();

	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Ended");
	REQUIRE(Recorded != nullptr);
	CHECK(Recorded->bEnded);
	REQUIRE(Recorded->Attributes.Num() == 1);
	CHECK(RequireValue<int64>(Recorded->Attributes[0]) == 1);
	CHECK(Recorded->Events.IsEmpty());
	CHECK(Recorded->Status == ESpanStatus::Unset);
	CHECK(Recorded->ErrorCode.IsEmpty());
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - an End() on another thread is seen by the owner's IsRecording()", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.EndedElsewhere");
	const FSpanHandle Handle = Span.GetHandle();
	REQUIRE(Span.IsRecording());

	// Once the other thread has ended the span and been joined, the owner reads it ended.
	TestUtils::RunOnOtherThread([Handle]()
	{
		Handle.End();
	});
	CHECK_FALSE(Span.IsRecording());
	CHECK(RequireSpan(Get(), "Recorder.EndedElsewhere").bEnded);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - when a span's storage is full a write that needs a new key or event is dropped and counted; a stored key still updates", "[OnlineTracing][Recorder]")
{
	Get().SetPerSpanCapacity(/*MaxAttributes*/ 2, /*MaxEvents*/ 1);
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Full");

	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Flag, true);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "dropped");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 0.5);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 2);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.kept");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.dropped");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.dropped.too", TestAttributes::Count, 3);
	UE_ONLINE_TRACE_SET_ERROR(Span, "recorder.still.written");
	CHECK(Span.IsRecording());
	Span.End();

	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Full");
	REQUIRE(Recorded != nullptr);
	REQUIRE(Recorded->Attributes.Num() == 2);
	CHECK(IsText(Recorded->Attributes[0].Name, TEXT("test.count")));
	CHECK(RequireValue<int64>(Recorded->Attributes[0]) == 2);
	CHECK(IsText(Recorded->Attributes[1].Name, TEXT("test.flag")));
	CHECK(Recorded->NumDroppedAttributes == 2);
	REQUIRE(Recorded->Events.Num() == 1);
	CHECK(IsText(Recorded->Events[0].Name, TEXT("recorder.kept")));
	CHECK(Recorded->NumDroppedEvents == 2);
	CHECK(Recorded->Status == ESpanStatus::Error);
	CHECK(Recorded->bEnded);

	SECTION("The capacity applies to each span on its own.")
	{
		FOwnedSpan Other = StartSpan(OnlineTracingTestScope, "Recorder.Other");
		UE_ONLINE_TRACE_SET_ATTR(Other, TestAttributes::Count, 1);
		UE_ONLINE_TRACE_SET_ATTR(Other, TestAttributes::Flag, false);
		const FRecordedSpan* const OtherRecorded = Get().FindSpan("Recorder.Other");
		REQUIRE(OtherRecorded != nullptr);
		CHECK(OtherRecorded->Attributes.Num() == 2);
		CHECK(OtherRecorded->NumDroppedAttributes == 0);
	}

	SECTION("A capacity of zero drops every write.")
	{
		Get().SetPerSpanCapacity(0, 0);
		FOwnedSpan Empty = StartSpan(OnlineTracingTestScope, "Recorder.Empty");
		UE_ONLINE_TRACE_SET_ATTR(Empty, TestAttributes::Count, 1);
		UE_ONLINE_TRACE_ADD_EVENT(Empty, "recorder.dropped");
		const FRecordedSpan* const EmptyRecorded = Get().FindSpan("Recorder.Empty");
		REQUIRE(EmptyRecorded != nullptr);
		CHECK(EmptyRecorded->Attributes.IsEmpty());
		CHECK(EmptyRecorded->Events.IsEmpty());
		CHECK(EmptyRecorded->NumDroppedAttributes == 1);
		CHECK(EmptyRecorded->NumDroppedEvents == 1);
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - by default every write is recorded", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Unlimited");
	constexpr int32 NumWrites = 300;
	for (int32 Index = 0; Index < NumWrites; ++Index)
	{
		UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.event", TestAttributes::Count, Index);
	}
	const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Unlimited");
	REQUIRE(Recorded != nullptr);
	REQUIRE(Recorded->Events.Num() == NumWrites);
	REQUIRE(Recorded->Events[NumWrites - 1].Attributes.Num() == 1);
	CHECK(RequireValue<int64>(Recorded->Events[NumWrites - 1].Attributes[0]) == NumWrites - 1);
	CHECK(Recorded->NumDroppedEvents == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - event attributes are not limited by the span's attribute capacity", "[OnlineTracing][Recorder]")
{
	Get().SetPerSpanCapacity(/*MaxAttributes*/ 1, /*MaxEvents*/ 4);
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.EventAttributes");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.event", TestAttributes::Count, 1, TestAttributes::Label, TEXT("two"), TestAttributes::Flag, true);
	Span.End();

	const FRecordedSpan& Recorded = RequireSpan(Get(), "Recorder.EventAttributes");
	const FRecordedEvent* const Event = Recorded.FindEvent("recorder.event");
	REQUIRE(Event != nullptr);
	CHECK(Event->Attributes.Num() == 3);
	CHECK(RequireValue<bool>(RequireAttribute(*Event, "test.flag")));
	CHECK(Recorded.NumDroppedAttributes == 0);
	CHECK(Recorded.NumDroppedEvents == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - when no span can be stored the span is dropped and counted but the trace continues", "[OnlineTracing][Recorder]")
{
	Get().SetMaxSpans(1);
	const FSpanContext Parent = TestUtils::MakeContext(2, ETraceFlags::Sampled);
	const FOwnedSpan Kept = StartSpan(OnlineTracingTestScope, "Recorder.Kept", { .Parent = Parent });
	REQUIRE(Kept.IsRecording());

	SECTION("Under a parent it gets a new span id in the parent's trace, with the parent's sampled flag.")
	{
		const FOwnedSpan Dropped = StartSpan(OnlineTracingTestScope, "Recorder.Dropped", { .Parent = Parent });
		CHECK_FALSE(Dropped.IsRecording());
		CHECK(Dropped.IsValid());
		CHECK(Dropped.GetContext().GetTraceId() == Parent.GetTraceId());
		CHECK(Dropped.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(2));
		CHECK(Dropped.IsSampled());

		const FSpanContext Unsampled = TestUtils::MakeContext(3, ETraceFlags::None);
		const FOwnedSpan DroppedUnsampled = StartSpan(OnlineTracingTestScope, "Recorder.Dropped", { .Parent = Unsampled });
		CHECK(DroppedUnsampled.GetContext().GetTraceId() == Unsampled.GetTraceId());
		CHECK_FALSE(DroppedUnsampled.IsSampled());
		CHECK(Get().GetNumDroppedSpans() == 2);
		CHECK(Get().GetNumSpans() == 1);
	}

	SECTION("At a root it starts an unsampled trace.")
	{
		const FOwnedSpan Dropped = StartSpan(OnlineTracingTestScope, "Recorder.Dropped", { .Parent = FSpanParent::Root() });
		CHECK_FALSE(Dropped.IsRecording());
		CHECK(Dropped.IsValid());
		CHECK_FALSE(Dropped.IsSampled());
		CHECK(Dropped.GetContext().GetTraceId() == FRecordingTraceProvider::MakeTraceId(2));
		CHECK(Get().GetNumDroppedSpans() == 1);
		CHECK(Get().GetNumSpans() == 1);
	}

	SECTION("Its children still join the trace.")
	{
		const FScopedSpan Dropped(OnlineTracingTestScope, "Recorder.Dropped");
		CHECK_FALSE(Dropped.IsRecording());
		Get().SetMaxSpans(FRecordingTraceProvider::Unlimited);
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.ChildOfDropped");
		REQUIRE(Child.IsRecording());
		CHECK(Child.GetContext().GetTraceId() == Dropped.GetContext().GetTraceId());
		CHECK(RequireSpan(Get(), "Recorder.ChildOfDropped").ParentSpanId == Dropped.GetContext().GetSpanId());
		CHECK(Get().GetNumDroppedSpans() == 1);
		CHECK(Get().GetNumSpans() == 2);
	}

	CHECK(Get().FindSpan("Recorder.Dropped") == nullptr);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a span dropped under a remote parent keeps the parent's sampled flag, trusted or not", "[OnlineTracing][Recorder]")
{
	// A recorded span under an untrusted parent takes SetRootsSampled; a dropped one keeps the parent's flag instead,
	// and an untrusted parent never carries the sampled flag.
	const FSpanContext Untrusted = TestUtils::MakeContext(10, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
	const FSpanContext Trusted = TestUtils::MakeContext(11, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	REQUIRE_FALSE(Untrusted.IsSampled());
	const FOwnedSpan Kept = StartSpan(OnlineTracingTestScope, "Recorder.Kept", { .Kind = ESpanKind::Server, .Parent = Untrusted });
	REQUIRE(Kept.IsRecording());
	CHECK(Kept.IsSampled());

	Get().SetMaxSpans(1);
	const FOwnedSpan DroppedUntrusted = StartSpan(OnlineTracingTestScope, "Recorder.Dropped", { .Kind = ESpanKind::Server, .Parent = Untrusted });
	CHECK_FALSE(DroppedUntrusted.IsRecording());
	CHECK(DroppedUntrusted.GetContext().GetTraceId() == Untrusted.GetTraceId());
	CHECK_FALSE(DroppedUntrusted.IsSampled());
	const FOwnedSpan DroppedTrusted = StartSpan(OnlineTracingTestScope, "Recorder.Dropped", { .Kind = ESpanKind::Server, .Parent = Trusted });
	CHECK_FALSE(DroppedTrusted.IsRecording());
	CHECK(DroppedTrusted.GetContext().GetTraceId() == Trusted.GetTraceId());
	CHECK(DroppedTrusted.IsSampled());
	CHECK(Get().GetNumDroppedSpans() == 2);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - at most MaxStoredSpans are stored, whatever the span capacity", "[OnlineTracing][Recorder][.][Slow]")
{
	// Hidden: it starts over a million spans.
	Get().SetMaxSpans(FRecordingTraceProvider::Unlimited);
	for (int32 Index = 0; Index <= FRecordingTraceProvider::MaxStoredSpans; ++Index)
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Stored", { .Parent = FSpanParent::Root() });
	}
	CHECK(Get().GetNumSpans() == FRecordingTraceProvider::MaxStoredSpans);
	CHECK(Get().GetNumDroppedSpans() == 1);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a negative capacity is reported and taken as zero", "[OnlineTracing][Recorder]")
{
#if DO_ENSURE
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	int32 NumReported = 0;
	FEnsureScope Ensures([&NumReported](const FEnsureHandlerArgs& Args)
	{
		++NumReported;
		return true;
	});
	ResetEnsureState();
	Get().SetPerSpanCapacity(-1, 1);
	ResetEnsureState();
	Get().SetPerSpanCapacity(1, -1);
	ResetEnsureState();
	Get().SetMaxSpans(-1);
	CHECK(NumReported == 3);

	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.NoRoom");
	CHECK_FALSE(Span.IsRecording());
	CHECK(Get().GetNumDroppedSpans() == 1);
#else
	SKIP("Only builds with ensures report a negative capacity.");
#endif
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - the dropped span count is exact", "[OnlineTracing][Recorder]")
{
	Get().SetMaxSpans(2);
	for (int32 Index = 0; Index < 5; ++Index)
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Many");
	}
	CHECK(Get().GetNumSpans() == 2);
	CHECK(Get().GetNumDroppedSpans() == 3);

	Get().Reset();
	CHECK(Get().GetNumDroppedSpans() == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - scopes are enabled by default and can be switched by name", "[OnlineTracing][Recorder]")
{
	CHECK(OnlineTracingTestScope.IsEnabled());
	CHECK(OnlineTracingOtherTestScope.IsEnabled());

	Get().SetScopeEnabled("OnlineTracing.OtherTest", false);
	CHECK(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());

	const FSpanContext Parent = TestUtils::MakeContext(4, ETraceFlags::Sampled);
	const FOwnedSpan Disabled = StartSpan(OnlineTracingOtherTestScope, "Recorder.Disabled", { .Parent = Parent });
	CHECK(TestUtils::IsSameContext(Disabled.GetContext(), Parent));
	CHECK(Get().GetNumSpans() == 0);

	SECTION("Names are compared case-sensitively.")
	{
		Get().SetScopeEnabled("onlinetracing.test", false);
		CHECK(OnlineTracingTestScope.IsEnabled());
	}

	SECTION("Every scope can be disabled, then one enabled.")
	{
		Get().SetAllScopesEnabled(false);
		CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
		CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
		Get().SetScopeEnabled("OnlineTracing.Test", true);
		CHECK(OnlineTracingTestScope.IsEnabled());
		CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
	}

	SECTION("Enabling every scope clears the scopes disabled by name.")
	{
		Get().SetAllScopesEnabled(true);
		CHECK(OnlineTracingOtherTestScope.IsEnabled());
	}

	SECTION("A scope set by name can be set again, either way.")
	{
		Get().SetScopeEnabled("OnlineTracing.OtherTest", true);
		CHECK(OnlineTracingOtherTestScope.IsEnabled());
		Get().SetScopeEnabled("OnlineTracing.OtherTest", false);
		CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
		CHECK(OnlineTracingTestScope.IsEnabled());
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - roots are sampled unless set otherwise, and children follow their parent", "[OnlineTracing][Recorder]")
{
	SECTION("Sampled by default.")
	{
		const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Recorder.Root");
		CHECK(Root.IsSampled());
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Root });
		CHECK(Child.IsSampled());
	}

	SECTION("Unsampled roots are still recorded, and their children follow them.")
	{
		Get().SetRootsSampled(false);
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Recorder.Root");
		CHECK(Root.IsRecording());
		CHECK_FALSE(Root.IsSampled());
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Root });
		CHECK(Child.IsRecording());
		CHECK_FALSE(Child.IsSampled());

		UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Root, TestAttributes::Count, 1);
		UE_ONLINE_TRACE_SET_ATTR(Root, TestAttributes::Flag, true);
		const FRecordedSpan* const Recorded = Get().FindSpan("Recorder.Root");
		REQUIRE(Recorded != nullptr);
		CHECK(Recorded->FindAttribute("test.count") == nullptr);
		CHECK(Recorded->FindAttribute("test.flag") != nullptr);
		CHECK_FALSE(Recorded->Context.IsSampled());
	}

	SECTION("A local parent's decision is kept, even when roots are unsampled.")
	{
		Get().SetRootsSampled(false);
		const FSpanContext Parent = TestUtils::MakeContext(5, ETraceFlags::Sampled);
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Parent });
		CHECK(Child.IsSampled());
	}

	SECTION("A trusted remote parent's decision is kept, like a local one's.")
	{
		const FSpanContext SampledRemote = TestUtils::MakeContext(6, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
		const FSpanContext UnsampledRemote = TestUtils::MakeContext(7, ETraceFlags::None, ESpanContextOrigin::TrustedRemote);

		const FOwnedSpan FromUnsampled = StartSpan(OnlineTracingTestScope, "Recorder.Server", { .Kind = ESpanKind::Server, .Parent = UnsampledRemote });
		CHECK_FALSE(FromUnsampled.IsSampled());
		CHECK(FromUnsampled.GetContext().GetTraceId() == UnsampledRemote.GetTraceId());

		Get().SetRootsSampled(false);
		const FOwnedSpan FromSampled = StartSpan(OnlineTracingTestScope, "Recorder.Server", { .Kind = ESpanKind::Server, .Parent = SampledRemote });
		CHECK(FromSampled.IsSampled());
		const FRecordedSpan* const Recorded = Get().FindSpan(FromSampled.GetContext());
		REQUIRE(Recorded != nullptr);
		CHECK(Recorded->bRemoteParent);
	}

	SECTION("An untrusted remote parent's decision is made again, keeping its trace id; a trusted one's is kept.")
	{
		// An untrusted context never carries the sampled flag, whatever it arrived with.
		const FSpanContext Untrusted = TestUtils::MakeContext(6, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
		const FSpanContext TrustedUnsampled = TestUtils::MakeContext(7, ETraceFlags::None, ESpanContextOrigin::TrustedRemote);
		REQUIRE_FALSE(Untrusted.IsSampled());

		const FOwnedSpan FromUntrusted = StartSpan(OnlineTracingTestScope, "Recorder.Server", { .Kind = ESpanKind::Server, .Parent = Untrusted });
		CHECK(FromUntrusted.IsSampled());
		CHECK(FromUntrusted.GetContext().GetTraceId() == Untrusted.GetTraceId());
		const FOwnedSpan FromTrusted = StartSpan(OnlineTracingTestScope, "Recorder.Server", { .Kind = ESpanKind::Server, .Parent = TrustedUnsampled });
		CHECK_FALSE(FromTrusted.IsSampled());
		CHECK(FromTrusted.GetContext().GetTraceId() == TrustedUnsampled.GetTraceId());

		Get().SetRootsSampled(false);
		const FOwnedSpan FromUntrustedUnsampled = StartSpan(OnlineTracingTestScope, "Recorder.Server", { .Kind = ESpanKind::Server, .Parent = Untrusted });
		CHECK_FALSE(FromUntrustedUnsampled.IsSampled());
		CHECK(FromUntrustedUnsampled.GetContext().GetTraceId() == Untrusted.GetTraceId());
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - spans are found by name, by context and by parent", "[OnlineTracing][Recorder]")
{
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Recorder.Root");
	FOwnedSpan FirstChild = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Root });
	FOwnedSpan Grandchild = StartSpan(OnlineTracingTestScope, "Recorder.Grandchild", { .Parent = FirstChild });
	FOwnedSpan SecondChild = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Root });
	FOwnedSpan OtherRoot = StartSpan(OnlineTracingTestScope, "Recorder.Root");

	const TArray<FRecordedSpan> Spans = Get().GetSpans();
	REQUIRE(Spans.Num() == 5);
	CHECK(IsText(Spans[0].Name, TEXT("Recorder.Root")));
	CHECK(IsText(Spans[1].Name, TEXT("Recorder.Child")));
	CHECK(IsText(Spans[2].Name, TEXT("Recorder.Grandchild")));
	CHECK(IsText(Spans[3].Name, TEXT("Recorder.Child")));
	CHECK(IsText(Spans[4].Name, TEXT("Recorder.Root")));

	const FRecordedSpan* const FoundRoot = Get().FindSpan("Recorder.Root");
	REQUIRE(FoundRoot != nullptr);
	CHECK(TestUtils::IsSameContext(FoundRoot->Context, Root.GetContext()));

	const FRecordedSpan* const BySecondChild = Get().FindSpan(SecondChild.GetContext());
	REQUIRE(BySecondChild != nullptr);
	CHECK(TestUtils::IsSameContext(BySecondChild->Context, SecondChild.GetContext()));
	CHECK(Get().FindSpan(FSpanContext()) == nullptr);
	CHECK(Get().FindSpan(TestUtils::MakeContext(8, ETraceFlags::Sampled)) == nullptr);

	const TArray<FRecordedSpan> Children = Get().GetChildren(*FoundRoot);
	REQUIRE(Children.Num() == 2);
	CHECK(TestUtils::IsSameContext(Children[0].Context, FirstChild.GetContext()));
	CHECK(TestUtils::IsSameContext(Children[1].Context, SecondChild.GetContext()));

	const TArray<FRecordedSpan> Grandchildren = Get().GetChildren(Children[0]);
	REQUIRE(Grandchildren.Num() == 1);
	CHECK(IsText(Grandchildren[0].Name, TEXT("Recorder.Grandchild")));
	CHECK(Get().GetChildren(Grandchildren[0]).IsEmpty());
	const FRecordedSpan* const FoundOtherRoot = Get().FindSpan(OtherRoot.GetContext());
	REQUIRE(FoundOtherRoot != nullptr);
	CHECK(Get().GetChildren(*FoundOtherRoot).IsEmpty());
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a span id from another trace is neither found by context nor counted as a child", "[OnlineTracing][Recorder]")
{
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Recorder.Root");
	const FSpanContext Foreign(TestUtils::MakeContext(9, ETraceFlags::Sampled).GetTraceId(), Root.GetContext().GetSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
	const FOwnedSpan ForeignChild = StartSpan(OnlineTracingTestScope, "Recorder.ForeignChild", { .Parent = Foreign });

	CHECK(Get().FindSpan(Foreign) == nullptr);
	CHECK(RequireSpan(Get(), "Recorder.ForeignChild").ParentSpanId == Root.GetContext().GetSpanId());
	CHECK(Get().GetChildren(RequireSpan(Get(), "Recorder.Root")).IsEmpty());
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a span under a parent with only a span id is a root", "[OnlineTracing][Recorder]")
{
	const FSpanContext HalfParent(FTraceId(), FRecordingTraceProvider::MakeSpanId(77), ETraceFlags::Sampled);
	REQUIRE_FALSE(HalfParent.IsValid());
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.HalfParent", { .Parent = HalfParent });
	}
	const FRecordedSpan& Recorded = RequireSpan(Get(), "Recorder.HalfParent");
	CHECK(Recorded.ParentSpanId == FSpanId());
	CHECK_FALSE(Recorded.bRemoteParent);
	CHECK(Recorded.Context.GetTraceId() == FRecordingTraceProvider::MakeTraceId(1));
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a child never gets its parent's span id", "[OnlineTracing][Recorder]")
{
	// A parent holding the id this recorder's next span would get, such as one kept from an earlier recorder.
	const FSpanContext Parent(FRecordingTraceProvider::MakeTraceId(77), FRecordingTraceProvider::MakeSpanId(1), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);

	SECTION("A recorded child.")
	{
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Parent });
		CHECK_FALSE(Child.GetContext().GetSpanId() == Parent.GetSpanId());
		const FRecordedSpan& Recorded = RequireSpan(Get(), "Recorder.Child");
		CHECK(Recorded.ParentSpanId == Parent.GetSpanId());
		CHECK_FALSE(Recorded.ParentSpanId == Recorded.Context.GetSpanId());
	}

	SECTION("A dropped child.")
	{
		Get().SetMaxSpans(0);
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Recorder.Child", { .Parent = Parent });
		CHECK_FALSE(Child.IsRecording());
		CHECK(Child.GetContext().GetTraceId() == Parent.GetTraceId());
		CHECK_FALSE(Child.GetContext().GetSpanId() == Parent.GetSpanId());
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a later root never takes the ids of a hand-made parent", "[OnlineTracing][Recorder]")
{
	// Serial 1 goes to the child. The parent's trace id is made from serial 2 and its span id from serial 3, the next
	// two serials, so each id holds a serial of its own and a later span would take it unless that id is reserved.
	const FSpanContext HandMade(FRecordingTraceProvider::MakeTraceId(2), FRecordingTraceProvider::MakeSpanId(3), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Collision.Child", { .Parent = HandMade });
	FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Collision.Root", { .Parent = FSpanParent::Root() });
	FOwnedSpan RootChild = StartSpan(OnlineTracingTestScope, "Collision.RootChild", { .Parent = Root.GetContext() });
	FOwnedSpan SecondChild = StartSpan(OnlineTracingTestScope, "Collision.SecondChild", { .Parent = HandMade });
	FOwnedSpan NextRoot = StartSpan(OnlineTracingTestScope, "Collision.NextRoot", { .Parent = FSpanParent::Root() });

	CHECK(Child.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(1));
	// The hand-made parent's own children share its trace id; no other span takes it, and no span takes its span id.
	CHECK_FALSE(Root.GetContext().GetTraceId() == HandMade.GetTraceId());
	CHECK_FALSE(RootChild.GetContext().GetTraceId() == HandMade.GetTraceId());
	CHECK_FALSE(NextRoot.GetContext().GetTraceId() == HandMade.GetTraceId());
	CHECK_FALSE(Child.GetContext().GetSpanId() == HandMade.GetSpanId());
	CHECK_FALSE(Root.GetContext().GetSpanId() == HandMade.GetSpanId());
	CHECK_FALSE(RootChild.GetContext().GetSpanId() == HandMade.GetSpanId());
	CHECK_FALSE(SecondChild.GetContext().GetSpanId() == HandMade.GetSpanId());
	CHECK_FALSE(NextRoot.GetContext().GetSpanId() == HandMade.GetSpanId());
	const FRecordedSpan* const RootRecord = Get().FindSpan(Root.GetContext());
	REQUIRE(RootRecord != nullptr);
	CHECK(IsText(RootRecord->Name, TEXT("Collision.Root")));
	const TArray<FRecordedSpan> RootChildren = Get().GetChildren(*RootRecord);
	REQUIRE(RootChildren.Num() == 1);
	CHECK(IsText(RootChildren[0].Name, TEXT("Collision.RootChild")));
	const FRecordedSpan* const ChildRecord = Get().FindSpan(Child.GetContext());
	REQUIRE(ChildRecord != nullptr);
	CHECK(IsText(ChildRecord->Name, TEXT("Collision.Child")));
	const FRecordedSpan* const ByHandMade = Get().FindSpan(HandMade);
	CHECK(ByHandMade == nullptr);
	SecondChild.End();
	Child.End();
	RootChild.End();
	Root.End();
	NextRoot.End();
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a reservation beyond the cap is dropped and counted and a later span may take its id", "[OnlineTracing][Recorder]")
{
	// Every span is dropped, so only the reservations grow: each parent holds one far serial, in both of its ids.
	Get().SetMaxSpans(0);
	constexpr uint64 FarSerial = uint64(1) << 32;
	const auto MakeHandMade = [](const uint64 TraceSerial, const uint64 SpanSerial)
	{
		return FSpanContext(FRecordingTraceProvider::MakeTraceId(TraceSerial), FRecordingTraceProvider::MakeSpanId(SpanSerial), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	};
	for (int32 Index = 0; Index < FRecordingTraceProvider::MaxReservedSerials; ++Index)
	{
		const FOwnedSpan Filler = StartSpan(OnlineTracingTestScope, "Reserve.Filler", { .Parent = MakeHandMade(FarSerial + Index, FarSerial + Index) });
	}
	CHECK(Get().GetNumDroppedReservations() == 0);

	// The set is full. The next start takes serial Next; its parent's span id holds Next + 1 and is not reserved, so
	// the root after it takes that id. The parent's trace id holds a serial already reserved: no new reservation.
	const uint64 Next = static_cast<uint64>(FRecordingTraceProvider::MaxReservedSerials) + 1;
	const FSpanContext Unreserved = MakeHandMade(FarSerial, Next + 1);
	const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Reserve.Child", { .Parent = Unreserved });
	CHECK(Get().GetNumDroppedReservations() == 1);
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Reserve.Root", { .Parent = FSpanParent::Root() });
	CHECK(Child.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(Next));
	CHECK(Root.GetContext().GetSpanId() == Unreserved.GetSpanId());

	// Reset() keeps the reservations and the count, so a parent kept across it still gets no duplicate id: the set is
	// still full, and a new serial in a trace id is dropped and counted.
	Get().Reset();
	CHECK(Get().GetNumDroppedReservations() == 1);
	{
		const FOwnedSpan AfterReset = StartSpan(OnlineTracingTestScope, "Reserve.AfterReset", { .Parent = MakeHandMade(FarSerial - 1, FarSerial) });
	}
	CHECK(Get().GetNumDroppedReservations() == 2);
	CHECK(Get().GetNumSpans() == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a child never takes its parent's span id beyond the reservation cap", "[OnlineTracing][Recorder]")
{
	// The fillers are dropped, so they take serials 1 to MaxReservedSerials and fill the set with far serials.
	Get().SetMaxSpans(0);
	constexpr uint64 FarSerial = uint64(1) << 32;
	for (int32 Index = 0; Index < FRecordingTraceProvider::MaxReservedSerials; ++Index)
	{
		const FSpanContext Filler(FRecordingTraceProvider::MakeTraceId(FarSerial + Index), FRecordingTraceProvider::MakeSpanId(FarSerial + Index), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
		const FOwnedSpan Dropped = StartSpan(OnlineTracingTestScope, "OwnId.Filler", { .Parent = Filler });
	}
	Get().SetMaxSpans(FRecordingTraceProvider::Unlimited);

	// The parent's span id holds Next, the serial its child reaches first; the set is full, so it is not reserved. Its
	// trace id holds a serial already reserved.
	const uint64 Next = static_cast<uint64>(FRecordingTraceProvider::MaxReservedSerials) + 1;
	const FSpanContext Parent(FRecordingTraceProvider::MakeTraceId(FarSerial), FRecordingTraceProvider::MakeSpanId(Next), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
#if DO_ENSURE
	ResetEnsureState();
	FEnsureScope Ensures([](const FEnsureHandlerArgs& Args)
	{
		return true;
	});
#endif
	FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "OwnId.Child", { .Parent = Parent });
#if DO_ENSURE
	CHECK(Ensures.GetCount() == 0);
#endif

	CHECK(Get().GetNumDroppedReservations() == 1);
	CHECK_FALSE(Child.GetContext().GetSpanId() == Parent.GetSpanId());
	CHECK(Child.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(Next + 1));
	const FRecordedSpan& Recorded = RequireSpan(Get(), "OwnId.Child");
	CHECK(Recorded.ParentSpanId == Parent.GetSpanId());
	CHECK(Recorded.Context.GetTraceId() == Parent.GetTraceId());
	Child.End();
}

TEST_CASE("Recorder - two live recorders never hand out the same ids", "[OnlineTracing][Recorder]")
{
	// Without the ordinal in the high byte, both recorders would give their first root serial 1.
	FScopedTestTraceProvider Outer;
	FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Ids.Outer", { .Parent = FSpanParent::Root() });
	{
		FScopedTestTraceProvider Inner;
		FOwnedSpan Second = StartSpan(OnlineTracingTestScope, "Ids.Inner", { .Parent = FSpanParent::Root() });
		CHECK_FALSE(Second.GetContext().GetTraceId() == First.GetContext().GetTraceId());
		CHECK_FALSE(Second.GetContext().GetSpanId() == First.GetContext().GetSpanId());
		Second.End();
	}
	First.End();
}

TEST_CASE("Recorder - nested fixtures never give a span its parent's ids", "[OnlineTracing][Recorder]")
{
	FScopedTestTraceProvider Outer;
	const FScopedSpan A(OnlineTracingTestScope, "Recorder.Outer");
	CHECK(A.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(1));
	{
		FScopedTestTraceProvider Inner;
		const FScopedSpan B(OnlineTracingTestScope, "Recorder.Inner");
		CHECK(B.GetContext().GetTraceId() == A.GetContext().GetTraceId());
		CHECK_FALSE(B.GetContext().GetSpanId() == A.GetContext().GetSpanId());
		const FRecordedSpan* const RecordedB = Inner->FindSpan("Recorder.Inner");
		REQUIRE(RecordedB != nullptr);
		CHECK(RecordedB->ParentSpanId == A.GetContext().GetSpanId());
		CHECK_FALSE(RecordedB->ParentSpanId == RecordedB->Context.GetSpanId());
		CHECK(Inner->FindSpan(A.GetContext()) == nullptr);

		const FOwnedSpan InnerRoot = StartSpan(OnlineTracingTestScope, "Recorder.InnerRoot", { .Parent = FSpanParent::Root() });
		CHECK_FALSE(InnerRoot.GetContext().GetTraceId() == A.GetContext().GetTraceId());
	}
	// The outer recorder still makes the ids a single fixture makes.
	const FOwnedSpan Next = StartSpan(OnlineTracingTestScope, "Recorder.Next");
	CHECK(Next.GetContext().GetSpanId() == FRecordingTraceProvider::MakeSpanId(2));
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - the fixture's const forms reach the recorder it installed", "[OnlineTracing][Recorder]")
{
	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.ThroughConst");
	const FScopedTestTraceProvider& Const = *this;
	CHECK(Const.operator->() == &Get());
	CHECK(&Const.Get() == &Get());
	CHECK(Const->GetNumSpans() == 1);
	CHECK(GetTraceProvider() == &Get());
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - a found span stays valid while more spans start", "[OnlineTracing][Recorder]")
{
	const FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Recorder.First");
	const FRecordedSpan* const Found = Get().FindSpan("Recorder.First");
	REQUIRE(Found != nullptr);
	for (int32 Index = 0; Index < 100; ++Index)
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.More");
	}
	CHECK(Found == Get().FindSpan("Recorder.First"));
	CHECK(IsText(Found->Name, TEXT("Recorder.First")));
}

TEST_CASE("Recorder - the fixture installs a recorder and restores the previous provider", "[OnlineTracing][Recorder]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	REQUIRE_FALSE(OnlineTracingTestScope.IsEnabled());
	{
		FScopedTestTraceProvider Outer;
		CHECK(GetTraceProvider() == &Outer.Get());
		CHECK(Outer.operator->() == &Outer.Get());
		CHECK(OnlineTracingTestScope.IsEnabled());
		Outer->SetScopeEnabled("OnlineTracing.OtherTest", false);
		CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
		{
			FScopedTestTraceProvider Inner;
			CHECK(GetTraceProvider() == &Inner.Get());
			CHECK(OnlineTracingOtherTestScope.IsEnabled());
			const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Inner");
			CHECK(Inner->GetNumSpans() == 1);
		}
		CHECK(GetTraceProvider() == &Outer.Get());
		CHECK(OnlineTracingTestScope.IsEnabled());
		CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
		CHECK(Outer->GetNumSpans() == 0);
	}
	CHECK(GetTraceProvider() == nullptr);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
}

// Destroying a recorder with a span still live stops the run, so only the way out is tested here.
TEST_CASE("Recorder - a span live at a reset still counts until it ends, then the fixture may go", "[OnlineTracing][Recorder]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	TOptional<FScopedTestTraceProvider> Fixture;
	Fixture.Emplace();

	// Started through the provider directly, so no owner ends it when it leaves scope.
	const FSpanHandle Live = StartUnowned(Fixture->Get(), "Recorder.Live");
	REQUIRE(Live.IsRecording());
	CHECK(Fixture->Get().GetNumLiveSpans() == 1);

	Fixture->Get().Reset();
	CHECK(Fixture->Get().GetNumSpans() == 0);
	CHECK(Fixture->Get().GetNumLiveSpans() == 1);
	Live.End();
	CHECK(Fixture->Get().GetNumLiveSpans() == 0);
	Fixture.Reset();
	CHECK(GetTraceProvider() == nullptr);
}

namespace
{
	/** Enables every scope and counts how often the registry asks, so a test sees each refresh. */
	class FCountingScopeProvider final : public ITraceProvider
	{
	public:
		int32 GetNumAsked() const
		{
			return NumAsked;
		}

	private:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			++NumAsked;
			return true;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(Request.Parent);
		}

		mutable int32 NumAsked = 0;
	};
}

TEST_CASE("Recorder - a recorder that is not installed changes no scope", "[OnlineTracing][Recorder]")
{
	// A refresh asks the installed provider about every scope, so a recorder that wrongly refreshed would be counted.
	REQUIRE(GetTraceProvider() == nullptr);
	FCountingScopeProvider Installed;
	SetTraceProvider(&Installed);
	ON_SCOPE_EXIT
	{
		SetTraceProvider(nullptr);
	};
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	const int32 NumAskedAtInstall = Installed.GetNumAsked();
	REQUIRE(NumAskedAtInstall > 0);

	FRecordingTraceProvider Recorder;
	const ITraceProvider& AsProvider = Recorder;
	Recorder.SetAllScopesEnabled(false);
	CHECK_FALSE(AsProvider.ShouldEnableScope(OnlineTracingTestScope));
	Recorder.SetScopeEnabled("OnlineTracing.Test", true);
	CHECK(AsProvider.ShouldEnableScope(OnlineTracingTestScope));
	Recorder.SetAllScopesEnabled(true);
	Recorder.SetScopeEnabled("OnlineTracing.Test", false);
	CHECK_FALSE(AsProvider.ShouldEnableScope(OnlineTracingTestScope));
	CHECK(OnlineTracingTestScope.IsEnabled());
	CHECK(Installed.GetNumAsked() == NumAskedAtInstall);
}

TEST_CASE("Recorder - a recorder destroyed while installed is reported", "[OnlineTracing][Recorder]")
{
	REQUIRE(GetTraceProvider() == nullptr);
	TOptional<FRecordingTraceProvider> Recorder;
	Recorder.Emplace();
	ITraceProvider* const Previous = SetTraceProvider(&Recorder.GetValue());
	// Restores the previous provider on every way out, a failed REQUIRE included, before the recorder's storage goes.
	ON_SCOPE_EXIT
	{
		SetTraceProvider(Previous);
	};
	REQUIRE_CHECK_MSG("while installed", Recorder.Reset());
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - spans started and written on many threads are all recorded", "[OnlineTracing][Recorder]")
{
	// Without threads the workers would run in turn, and nothing would run concurrently.
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumThreads = 8;
	constexpr int32 NumSpansPerThread = 200;

	const FOwnedSpan Parent = StartSpan(OnlineTracingTestScope, "Recorder.Parent");
	const FSpanHandle ParentHandle = Parent.GetHandle();

	TArray<TestUtils::FJoinedThread> Workers;
	for (int32 ThreadIndex = 0; ThreadIndex < NumThreads; ++ThreadIndex)
	{
		Workers.Emplace([ThreadIndex, ParentHandle]()
		{
			for (int32 SpanIndex = 0; SpanIndex < NumSpansPerThread; ++SpanIndex)
			{
				FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Worker", { .Parent = ParentHandle });
				UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, ThreadIndex * NumSpansPerThread + SpanIndex);
				UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.work");
				UE_ONLINE_TRACE_ADD_EVENT(ParentHandle, "recorder.child_done");
				UE_ONLINE_TRACE_SET_OK(Span);
			}
		});
	}
	for (TestUtils::FJoinedThread& Worker : Workers)
	{
		Worker.Join();
	}

	const TArray<FRecordedSpan> Spans = Get().GetSpans();
	REQUIRE(Spans.Num() == 1 + NumThreads * NumSpansPerThread);

	TSet<FString> SpanIds;
	TSet<int64> Counts;
	for (const FRecordedSpan& Span : Spans)
	{
		SpanIds.Add(LexToString(Span.Context.GetSpanId()));
		if (IsText(Span.Name, TEXT("Recorder.Worker")))
		{
			CHECK(Span.bEnded);
			CHECK(Span.Status == ESpanStatus::Ok);
			CHECK(Span.ParentSpanId == Parent.GetContext().GetSpanId());
			CHECK(Span.Events.Num() == 1);
			REQUIRE(Span.Attributes.Num() == 1);
			Counts.Add(RequireValue<int64>(Span.Attributes[0]));
		}
	}
	CHECK(SpanIds.Num() == Spans.Num());
	CHECK(Counts.Num() == NumThreads * NumSpansPerThread);
	CHECK(RequireSpan(Get(), "Recorder.Parent").Events.Num() == NumThreads * NumSpansPerThread);
	CHECK(Get().GetChildren(RequireSpan(Get(), "Recorder.Parent")).Num() == NumThreads * NumSpansPerThread);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Recorder - keeps its own copy of every name it is given, which is valid only during the call", "[OnlineTracing][Recorder]")
{
	// Scope, span, event and key names view the defining module's memory, which can unload: the recorder copies them.
	static_assert(std::is_same_v<decltype(FRecordedSpan::Scope), FString>);
	static_assert(std::is_same_v<decltype(FRecordedSpan::Name), FString>);
	static_assert(std::is_same_v<decltype(FRecordedSpan::ErrorCode), FString>);
	static_assert(std::is_same_v<decltype(FRecordedEvent::Name), FString>);
	static_assert(std::is_same_v<decltype(FRecordedAttribute::Name), FString>);

	ANSICHAR Code[] = "recorder.copied";
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Recorder.Copied");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
		UE_ONLINE_TRACE_ADD_EVENT(Span, "recorder.copied.event");
		WriteStatus(Span, ESpanStatus::Error, FAnsiStringView(Code, UE_ARRAY_COUNT(Code) - 1));
	}
	// The caller's text changes once the call returns; what was recorded does not.
	Code[0] = 'X';

	const FRecordedSpan& Recorded = RequireSpan(Get(), "Recorder.Copied");
	CHECK(IsText(Recorded.Scope, TEXT("OnlineTracing.Test")));
	CHECK(IsText(Recorded.Name, TEXT("Recorder.Copied")));
	CHECK(IsText(Recorded.ErrorCode, TEXT("recorder.copied")));
	REQUIRE(Recorded.Events.Num() == 1);
	CHECK(IsText(Recorded.Events[0].Name, TEXT("recorder.copied.event")));
	REQUIRE(Recorded.Attributes.Num() == 1);
	CHECK(IsText(Recorded.Attributes[0].Name, TEXT("test.count")));
}

} // UE::Online::Trace::Test
