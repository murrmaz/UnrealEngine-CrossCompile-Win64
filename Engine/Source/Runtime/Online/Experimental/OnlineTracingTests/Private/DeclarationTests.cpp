// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "FakeTraceProvider.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Optional.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/SpanRecorder.h"
#include "Online/Trace/TraceLiteral.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TraceTypes.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "Templates/Function.h"
#include "Templates/UnrealTemplate.h"
#include "TestMacros/Assertions.h"
#include "Tests/CheckScope.h"
#include "Tests/EnsureScope.h"
#include "UObject/NameTypes.h"

#include <type_traits>

namespace UE::Online::Trace
{

static_assert(UE_ONLINE_TRACING_ENABLED == 1, "The test target builds with tracing compiled in");

// A scope and a span name are usable in constant expressions, so their construction never runs at startup.
static_assert(FTraceScope("Constant.Scope").GetName().Len() == 14);
static_assert(FSpanName("Constant.Span").GetLiteral().Len() == 13);

// A span or event name may hold any printable character, a space included; only scope names are stricter.
static_assert(FSpanName("Has space").GetLiteral().Len() == 9);

// Span and event names leave the process, so they are string literals only: an FName's text keeps the casing of
// whichever code made it first, so two processes could name one span differently.
static_assert(!std::is_constructible_v<FSpanName, FName>);
static_assert(!std::is_constructible_v<FSpanName, const FName&>);

// An error code leaves the process too, so it is a literal as well: never a layer's message or a server's text.
static_assert(FTraceErrorCode("http.no_response").GetLiteral().Len() == 16);
static_assert(!std::is_constructible_v<FTraceErrorCode, FAnsiStringView>);
static_assert(!std::is_constructible_v<FTraceErrorCode, const ANSICHAR*>);
static_assert(!std::is_constructible_v<FTraceErrorCode, FName>);

// A declared key may not take the name the span status writes, in any case.
static_assert(Private::IsReservedAttributeKeyName("error.type", 10));
static_assert(Private::IsReservedAttributeKeyName("Error.TYPE", 10));
static_assert(!Private::IsReservedAttributeKeyName("error.types", 11));
static_assert(!Private::IsReservedAttributeKeyName("error_type", 10));

// An integer is accepted by its type, not its size, so a write compiles alike on every target: unsigned long is 32
// bits on some targets and 64 on others, so it is refused on all of them.
static_assert(!CAttributeValueOf<unsigned long, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<unsigned long long, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<unsigned long, EAttributeType::Double>);
static_assert(CAttributeValueOf<unsigned int, EAttributeType::Int64>);
static_assert(CAttributeValueOf<unsigned short, EAttributeType::Int64>);
static_assert(CAttributeValueOf<long, EAttributeType::Int64>);
static_assert(CAttributeValueOf<long long, EAttributeType::Int64>);

// Scope names use only letters, digits, '.', '_' and '-', so each can name a configuration section.
static_assert(FTraceScope("Scope.With_All-Allowed.Characters09").GetName().Len() == 35);
static_assert(Private::IsTraceScopeName("Online.Scope_1-a", 16));
static_assert(!Private::IsTraceScopeName("Has space", 9));
static_assert(!Private::IsTraceScopeName("Has/slash", 9));
static_assert(!Private::IsTraceScopeName("Has[bracket]", 12));
static_assert(!Private::IsTraceScopeName("", 0));

namespace
{
	/** A name that can be a template argument, so a concept can ask whether a declaration using it compiles. */
	template <int32 NameSize>
	struct TTestName
	{
		consteval TTestName(const ANSICHAR (&InText)[NameSize])
		{
			for (int32 Index = 0; Index < NameSize; ++Index)
			{
				Text[Index] = InText[Index];
			}
		}

		ANSICHAR Text[NameSize] = {};
	};

	template <int32 Value>
	struct TConstantTag;

	// Each holds only when the constructor's compile-time check accepts its arguments, as the constructor calls it.
	template <TTestName Name>
	concept CNamesAScope = requires { typename TConstantTag<FTraceScope(Name.Text).GetName().Len()>; };
	template <TTestName Name>
	concept CNamesASpan = requires { typename TConstantTag<FSpanName(Name.Text).GetLiteral().Len()>; };
	template <TTestName Name>
	concept CNamesAKey = requires { typename TConstantTag<TAttributeKey<EAttributeType::Int64>(Name.Text, EAttributeSensitivity::None).GetName().Len()>; };
	template <EAttributeSensitivity Sensitivity>
	concept CClassifiesAKey = requires { typename TConstantTag<TAttributeKey<EAttributeType::Int64>("test.classified", Sensitivity).GetName().Len()>; };
}

// A scope, span or key with a bad name, or a key left Unclassified, does not compile.
static_assert(CNamesAScope<"Online.Scope_1-a"> && !CNamesAScope<"Has space"> && !CNamesAScope<"">);
static_assert(CNamesASpan<"Profile.ApplyDelta"> && !CNamesASpan<"Has\ttab"> && !CNamesASpan<"Has\x7f"> && !CNamesASpan<"">);
static_assert(CNamesAKey<"test.key"> && !CNamesAKey<"has\nnewline"> && !CNamesAKey<"">);
static_assert(CClassifiesAKey<EAttributeSensitivity::None> && CClassifiesAKey<EAttributeSensitivity::Pii> && CClassifiesAKey<EAttributeSensitivity::Sensitive>);
static_assert(!CClassifiesAKey<EAttributeSensitivity::Unclassified>);

// Keys keep their declared type and class in constant expressions.
static_assert(TestAttributes::Count.GetType() == EAttributeType::Int64);
static_assert(TestAttributes::Flag.GetType() == EAttributeType::Bool);
static_assert(TestAttributes::Ratio.GetType() == EAttributeType::Double);
static_assert(TestAttributes::Label.GetType() == EAttributeType::String);
static_assert(TestAttributes::Ratio.GetSensitivity() == EAttributeSensitivity::Pii);

// Each key type accepts only values of its declared type.
static_assert(CAttributeValueOf<bool, EAttributeType::Bool>);
static_assert(!CAttributeValueOf<int32, EAttributeType::Bool>);
static_assert(!CAttributeValueOf<const TCHAR*, EAttributeType::Bool>);

static_assert(CAttributeValueOf<int32, EAttributeType::Int64>);
static_assert(CAttributeValueOf<const int64&, EAttributeType::Int64>);
static_assert(CAttributeValueOf<uint8, EAttributeType::Int64>);
static_assert(CAttributeValueOf<uint32, EAttributeType::Int64>);
static_assert(CAttributeValueOf<uint16, EAttributeType::Int64>);
static_assert(CAttributeValueOf<uint16, EAttributeType::Double>);
static_assert(CAttributeValueOf<const uint16&, EAttributeType::Int64>);
static_assert(CAttributeValueOf<int16, EAttributeType::Int64>);
static_assert(CAttributeValueOf<int8, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<uint64, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<uint64, EAttributeType::Double>);
#if defined(__SIZEOF_INT128__)
// Where the compiler has 128-bit integers, an int64 would narrow them, so they are refused, signed or not.
static_assert(!CAttributeValueOf<__int128, EAttributeType::Int64> && !CAttributeValueOf<unsigned __int128, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<__int128, EAttributeType::Double>);
#endif
static_assert(!CAttributeValueOf<bool, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<double, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<TCHAR, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<char, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<wchar_t, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<char8_t, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<char16_t, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<char32_t, EAttributeType::Double>);
static_assert(!CAttributeValueOf<ESpanKind, EAttributeType::Int64>);
static_assert(!CAttributeValueOf<FString, EAttributeType::Int64>);

static_assert(CAttributeValueOf<double, EAttributeType::Double>);
static_assert(CAttributeValueOf<float, EAttributeType::Double>);
static_assert(CAttributeValueOf<int32, EAttributeType::Double>);
static_assert(!CAttributeValueOf<bool, EAttributeType::Double>);
static_assert(!CAttributeValueOf<FStringView, EAttributeType::Double>);

static_assert(CAttributeValueOf<FString, EAttributeType::String>);
static_assert(CAttributeValueOf<const FString&, EAttributeType::String>);
static_assert(CAttributeValueOf<FStringView, EAttributeType::String>);
static_assert(CAttributeValueOf<const TCHAR*, EAttributeType::String>);
static_assert(CAttributeValueOf<const ANSICHAR (&)[4], EAttributeType::String>);
static_assert(CAttributeValueOf<FAnsiStringView, EAttributeType::String>);
static_assert(CAttributeValueOf<FUtf8StringView, EAttributeType::String>);
static_assert(!CAttributeValueOf<int32, EAttributeType::String>);
static_assert(!CAttributeValueOf<bool, EAttributeType::String>);
static_assert(!CAttributeValueOf<FName, EAttributeType::String>);

// The registration type is named after UE_ONLINE_TRACING_ENABLED, so a module that defines a scope with the other
// value fails to link; nothing but the scope is passed.
static_assert(std::is_same_v<Private::FTraceScopeRegistration, Private::CompiledIn::FTraceScopeRegistration>);
static_assert(!std::is_constructible_v<Private::FTraceScopeRegistration, FTraceScope&, const void*>);

/** True when the write path takes Value for Key, as SET_ATTR passes them. */
template <typename KeyType, typename ValueType>
concept CWriteTakes = requires(const FSpanHandle& Span, const KeyType& Key, ValueType&& Value)
{
	Private::FSpanAccess::SetAttribute(Span, Key, Forward<ValueType>(Value));
};

// A key and a value of another type are not written, so a wrong-typed write does not compile.
static_assert(CWriteTakes<decltype(TestAttributes::Count), int32>);
static_assert(!CWriteTakes<decltype(TestAttributes::Count), FString>);
static_assert(!CWriteTakes<decltype(TestAttributes::Flag), int32>);
static_assert(!CWriteTakes<decltype(TestAttributes::Label), int64>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), const FString&>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), FString>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), TStringBuilder<16>&>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), const ANSICHAR*>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), const TCHAR*>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), const ANSICHAR (&)[4]>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), FStringView>);
static_assert(CWriteTakes<decltype(TestAttributes::Label), FUtf8StringView>);
// Views take the attribute's overload that is not bound by lifetime, which would bind the attribute to the view itself.
static_assert(std::is_trivially_copyable_v<FStringView> && std::is_trivially_copyable_v<FUtf8StringView> && !std::is_trivially_copyable_v<FString>);
static_assert(CWriteTakes<decltype(TestAttributes::Ratio), float>);
// An FName is not text a write takes, for the reason a span name cannot be one.
static_assert(!CWriteTakes<decltype(TestAttributes::Label), FName> && !CWriteTakes<decltype(TestAttributes::Label), const FName&>);

// Only the write path builds an attribute, so no other code can make one, or return one from a helper, that views a
// string gone before the write.
static_assert(!std::is_constructible_v<FSpanAttribute, decltype(TestAttributes::Count), int32>);
static_assert(!std::is_constructible_v<FSpanAttribute, decltype(TestAttributes::Flag), bool>);
static_assert(!std::is_constructible_v<FSpanAttribute, decltype(TestAttributes::Label), FString>);
static_assert(!std::is_constructible_v<FSpanAttribute, decltype(TestAttributes::Label), const FString&>);
static_assert(!std::is_constructible_v<FSpanAttribute, decltype(TestAttributes::Label), const ANSICHAR*>);
static_assert(!std::is_constructible_v<FSpanAttribute, decltype(TestAttributes::Label), FStringView>);

// An attribute views its text for one write, so it can be neither copied nor moved: nothing can keep one past the write.
static_assert(!std::is_copy_constructible_v<FSpanAttribute>);
static_assert(!std::is_move_constructible_v<FSpanAttribute>);
static_assert(!std::is_copy_assignable_v<FSpanAttribute>);
static_assert(!std::is_move_assignable_v<FSpanAttribute>);

namespace Private
{
	int32 CountRegistrations(const FTraceScope& Wanted)
	{
		int32 Count = 0;
		ForEachTraceScope([&Wanted, &Count](const FTraceScope& Scope)
		{
			if (&Scope == &Wanted)
			{
				++Count;
			}
		});
		return Count;
	}
}

TEST_CASE("FTraceScope - a defined scope is named, registered once and disabled", "[OnlineTracing][Scope]")
{
	REQUIRE(GetTraceProvider() == nullptr);

	CHECK(OnlineTracingTestScope.GetName().Equals(ANSITEXTVIEW("OnlineTracing.Test"), ESearchCase::CaseSensitive));
	CHECK(OnlineTracingOtherTestScope.GetName().Equals(ANSITEXTVIEW("OnlineTracing.OtherTest"), ESearchCase::CaseSensitive));

	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());

	CHECK(Private::CountRegistrations(OnlineTracingTestScope) == 1);
	CHECK(Private::CountRegistrations(OnlineTracingOtherTestScope) == 1);
}

TEST_CASE("FTraceScope - a scope whose registration has gone is not in the list and stays disabled", "[OnlineTracing][Scope]")
{
	FTraceScope Scope("OnlineTracing.Unregistered");
	{
		const Private::FTraceScopeRegistration Registration(Scope);
		CHECK(Private::CountRegistrations(Scope) == 1);
	}
	CHECK(Private::CountRegistrations(Scope) == 0);

	Test::FFakeTraceProvider Provider;
	Provider.EnableScope(Scope);
	CHECK_FALSE(Scope.IsEnabled());
}

TEST_CASE("FTraceScope - registering a scope twice is refused and leaves the list intact", "[OnlineTracing][Scope]")
{
	FTraceScope Scope("OnlineTracing.Twice");
	const Private::FTraceScopeRegistration First(Scope);
	{
		TOptional<Private::FTraceScopeRegistration> Second;
		const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
		ResetEnsureState();
		CHECK_ENSURE(Second.Emplace(Scope));
		CHECK(Private::CountRegistrations(Scope) == 1);
		CHECK(Private::CountRegistrations(OnlineTracingTestScope) == 1);
		// The refused registration owns nothing, so destroying it leaves the first one listed.
		Second.Reset();
	}
	CHECK(Private::CountRegistrations(Scope) == 1);
}

TEST_CASE("FTraceScope - unregistering a scope disables it", "[OnlineTracing][Scope]")
{
	Test::FFakeTraceProvider Provider;
	FTraceScope Scope("OnlineTracing.UnregisterDisables");
	{
		const Private::FTraceScopeRegistration Registration(Scope);
		Provider.EnableScope(Scope);
		REQUIRE(Scope.IsEnabled());
	}
	CHECK_FALSE(Scope.IsEnabled());
	CHECK(Private::CountRegistrations(Scope) == 0);
}

TEST_CASE("FTraceScope - a refused registration is reported once the registry lock is released", "[OnlineTracing][Scope][Threads]")
{
	FTraceScope Scope("OnlineTracing.ReportedUnlocked");
	const Private::FTraceScopeRegistration First(Scope);
	int32 NumListedInHandler = -1;
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	// On another thread, so a report raised under the lock stops the run instead of hanging it.
	TestUtils::RunOnOtherThread([&Scope, &NumListedInHandler]()
	{
		ResetEnsureState();
		FEnsureScope Ensures([&Scope, &NumListedInHandler](const FEnsureHandlerArgs& Args)
		{
			NumListedInHandler = Private::CountRegistrations(Scope);
			return true;
		});
		const Private::FTraceScopeRegistration Second(Scope);
	});
	CHECK(NumListedInHandler == (DO_ENSURE ? 1 : -1));
}

TEST_CASE("FTraceScope - a scope named like a listed one, in any case, is reported and listed as a second scope", "[OnlineTracing][Scope]")
{
	FTraceScope First("OnlineTracing.SameName");
	FTraceScope Second("OnlineTracing.SameName");
	// Configuration sections ignore case, so a case variant is reported too, and is still a second scope.
	FTraceScope OtherCase("OnlineTracing.samename");
	const Private::FTraceScopeRegistration FirstRegistration(First);

	TOptional<Private::FTraceScopeRegistration> SecondRegistration;
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	ResetEnsureState();
	CHECK_ENSURE(SecondRegistration.Emplace(Second));
	TOptional<Private::FTraceScopeRegistration> OtherCaseRegistration;
	ResetEnsureState();
	CHECK_ENSURE(OtherCaseRegistration.Emplace(OtherCase));

	CHECK(Private::CountRegistrations(First) == 1);
	CHECK(Private::CountRegistrations(Second) == 1);
	CHECK(Private::CountRegistrations(OtherCase) == 1);
}

TEST_CASE("Trace names - the literal check still fails when called directly with a runtime buffer", "[OnlineTracing][SpanName]")
{
	// The consteval constructors run these checks at compile time; called directly with a runtime buffer, they must still fail.
	ANSICHAR Runtime[16] = "Valid.Name";
	REQUIRE_CHECK(Private::CheckTraceLiteral(Runtime, 0));
	Runtime[2] = '\n';
	REQUIRE_CHECK(Private::CheckTraceLiteral(Runtime, 10));
	REQUIRE_CHECK(Private::CheckTraceScopeName("Has space", 9));
	// DEL follows '~', the last printable character.
	REQUIRE_CHECK(Private::CheckTraceLiteral("\x7f", 1));
	Private::CheckTraceLiteral("~", 1);
	Private::CheckTraceLiteral("Fine", 4);
	Private::CheckTraceScopeName("Fine.Scope", 10);
}


TEST_CASE("FAttributeKey - a key must be classified None, Pii or Sensitive", "[OnlineTracing][AttributeKey]")
{
	// A declared key runs this check at compile time, where an Unclassified key fails to compile, a case a test cannot
	// host. Called directly with a runtime value, as here, it must still fail.
	REQUIRE_CHECK(Private::CheckAttributeSensitivity(EAttributeSensitivity::Unclassified));
	REQUIRE_CHECK(Private::CheckAttributeSensitivity(static_cast<EAttributeSensitivity>(200)));
	Private::CheckAttributeSensitivity(EAttributeSensitivity::None);
	Private::CheckAttributeSensitivity(EAttributeSensitivity::Pii);
	Private::CheckAttributeSensitivity(EAttributeSensitivity::Sensitive);
}

TEST_CASE("FAttributeKey - keeps its name, type and class", "[OnlineTracing][AttributeKey]")
{
	const FAttributeKey& Count = TestAttributes::Count;
	CHECK(Count.GetName().Equals(ANSITEXTVIEW("test.count"), ESearchCase::CaseSensitive));
	CHECK(Count.GetType() == EAttributeType::Int64);
	CHECK(Count.GetSensitivity() == EAttributeSensitivity::None);

	const FAttributeKey& Label = TestAttributes::Label;
	CHECK(Label.GetName().Equals(ANSITEXTVIEW("test.label"), ESearchCase::CaseSensitive));
	CHECK(Label.GetType() == EAttributeType::String);
	CHECK(Label.GetSensitivity() == EAttributeSensitivity::Sensitive);

	CHECK(TestAttributes::Flag.GetType() == EAttributeType::Bool);
	CHECK(TestAttributes::Ratio.GetType() == EAttributeType::Double);
	CHECK(TestAttributes::Ratio.GetSensitivity() == EAttributeSensitivity::Pii);
}

namespace
{
	/**
	 * A recorder that keeps nothing: it hands each attribute written to it to the test while the write runs, the only
	 * time an attribute exists, so the test reads it as a provider does.
	 */
	class FAttributeInspector final : public ITraceProvider, public ISpanRecorder
	{
	public:
		using FInspect = TFunctionRef<void(const FSpanAttribute&)>;

		/** Writes Value for Key through the write path, and runs Inspect on the attribute the recorder receives. */
		template <EAttributeType Type, typename ValueType>
		void Write(const TAttributeKey<Type>& Key, ValueType&& Value, FInspect Inspect)
		{
			const TGuardValue<FInspect*> Guard(CurrentInspect, &Inspect);
			Private::FSpanAccess::SetAttribute(MakeSpanHandle(FSpanContext(), *this, FSpanRecordId()), Key, Forward<ValueType>(Value));
		}

		/** Adds an event with Args through the write path, and runs Inspect on each attribute the recorder receives. */
		template <typename... ArgTypes>
		void WriteEvent(FInspect Inspect, ArgTypes&&... Args)
		{
			const TGuardValue<FInspect*> Guard(CurrentInspect, &Inspect);
			Private::FSpanAccess::AddEvent(MakeSpanHandle(FSpanContext(), *this, FSpanRecordId()), "test.inspected", Private::TEventArguments{ Forward<ArgTypes>(Args)... });
		}

		int32 GetNumInspected() const
		{
			return NumInspected;
		}

	private:
		//~ Begin ITraceProvider
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			return false;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return FSpanHandle();
		}
		//~ End ITraceProvider

		//~ Begin ISpanRecorder
		virtual bool IsRecording(const FSpanRecordId Id) const override
		{
			return true;
		}

		virtual void SetStatus(const FSpanRecordId Id, const ESpanStatus Status, const FAnsiStringView ErrorCode) override
		{
		}

		virtual void End(const FSpanRecordId Id) override
		{
		}

		virtual void SetAttribute(const FSpanRecordId Id, const FSpanAttribute& Attribute) override
		{
			++NumInspected;
			(*CurrentInspect)(Attribute);
		}

		virtual void AddEvent(const FSpanRecordId Id, const FSpanName Name, const TConstArrayView<FSpanAttribute> Attributes) override
		{
			for (const FSpanAttribute& Attribute : Attributes)
			{
				++NumInspected;
				(*CurrentInspect)(Attribute);
			}
		}
		//~ End ISpanRecorder

		FInspect* CurrentInspect = nullptr;
		int32 NumInspected = 0;
	};
}

TEST_CASE("FSpanAttribute - stores the value in the key's type", "[OnlineTracing][AttributeKey]")
{
	FAttributeInspector Inspector;

	SECTION("Int64 from a narrower integer.")
	{
		const int32 Value = -42;
		Inspector.Write(TestAttributes::Count, Value, [](const FSpanAttribute& Attribute)
		{
			CHECK(&Attribute.GetKey() == &TestAttributes::Count);
			REQUIRE(Attribute.GetValue().GetType() == EAttributeType::Int64);
			CHECK(Attribute.GetValue().GetInt64() == -42);
		});
		CHECK(Inspector.GetNumInspected() == 1);
	}

	SECTION("Bool.")
	{
		Inspector.Write(TestAttributes::Flag, true, [](const FSpanAttribute& Attribute)
		{
			REQUIRE(Attribute.GetValue().GetType() == EAttributeType::Bool);
			CHECK(Attribute.GetValue().GetBool());
		});
		CHECK(Inspector.GetNumInspected() == 1);
	}

	SECTION("Double from a float and from an integer.")
	{
		Inspector.Write(TestAttributes::Ratio, 0.5f, [](const FSpanAttribute& FromFloat)
		{
			REQUIRE(FromFloat.GetValue().GetType() == EAttributeType::Double);
			CHECK(FromFloat.GetValue().GetDouble() == 0.5);
		});
		Inspector.Write(TestAttributes::Ratio, 3, [](const FSpanAttribute& FromInteger)
		{
			REQUIRE(FromInteger.GetValue().GetType() == EAttributeType::Double);
			CHECK(FromInteger.GetValue().GetDouble() == 3.0);
		});
		CHECK(Inspector.GetNumInspected() == 2);
	}

	SECTION("String from TCHAR text is kept as TCHAR text, viewed and not copied.")
	{
		const FString Text(TEXT("Hello"));
		Inspector.Write(TestAttributes::Label, Text, [&Text](const FSpanAttribute& Attribute)
		{
			REQUIRE(Attribute.GetValue().GetType() == EAttributeType::String);
			REQUIRE(Attribute.GetValue().IsTcharString());
			CHECK(Attribute.GetValue().GetTcharString().Equals(TEXT("Hello"), ESearchCase::CaseSensitive));
			CHECK(Attribute.GetValue().GetTcharString().GetData() == *Text);
		});
		CHECK(Inspector.GetNumInspected() == 1);
	}

	SECTION("String from narrow and UTF-8 text is kept as UTF-8.")
	{
		Inspector.Write(TestAttributes::Label, "narrow", [](const FSpanAttribute& FromLiteral)
		{
			REQUIRE(FromLiteral.GetValue().GetType() == EAttributeType::String);
			REQUIRE_FALSE(FromLiteral.GetValue().IsTcharString());
			CHECK(FromLiteral.GetValue().GetUtf8String().Equals(UTF8TEXTVIEW("narrow"), ESearchCase::CaseSensitive));
		});

		const FUtf8StringView Utf8 = UTF8TEXTVIEW("utf8");
		Inspector.Write(TestAttributes::Label, Utf8, [&Utf8](const FSpanAttribute& FromUtf8)
		{
			REQUIRE_FALSE(FromUtf8.GetValue().IsTcharString());
			CHECK(FromUtf8.GetValue().GetUtf8String().Equals(UTF8TEXTVIEW("utf8"), ESearchCase::CaseSensitive));
			CHECK(FromUtf8.GetValue().GetUtf8String().GetData() == Utf8.GetData());
		});
		CHECK(Inspector.GetNumInspected() == 2);
	}

	SECTION("An event's attributes are built in the order given, each in its key's type, a temporary string included.")
	{
		TArray<FString> Seen;
		Inspector.WriteEvent([&Seen](const FSpanAttribute& Attribute)
		{
			const FAttributeValue& Value = Attribute.GetValue();
			Seen.Add(FString(Attribute.GetKey().GetName()) + TEXT("=") + (Value.GetType() == EAttributeType::String ? FString(Value.GetTcharString()) : FString::Printf(TEXT("%lld"), Value.GetInt64())));
		}, TestAttributes::Count, int8(5), TestAttributes::Label, FString(TEXT("temporary")));
		REQUIRE(Seen.Num() == 2);
		CHECK(Seen[0].Equals(TEXT("test.count=5"), ESearchCase::CaseSensitive));
		CHECK(Seen[1].Equals(TEXT("test.label=temporary"), ESearchCase::CaseSensitive));
	}
}

// A pointer never becomes a Bool value.
static_assert(!std::is_constructible_v<FAttributeValue, const int32*>);

TEST_CASE("FAttributeValue - text of any width is a String, never a Bool", "[OnlineTracing][AttributeKey]")
{
	const FString Text(TEXT("text"));
	CHECK(FAttributeValue(TEXT("x")).GetType() == EAttributeType::String);
	CHECK(FAttributeValue(TEXT("x")).IsTcharString());
	CHECK(FAttributeValue("x").GetType() == EAttributeType::String);
	CHECK_FALSE(FAttributeValue("x").IsTcharString());
	CHECK(FAttributeValue(*Text).GetType() == EAttributeType::String);
	CHECK(FAttributeValue(*Text).GetTcharString().Equals(TEXT("text"), ESearchCase::CaseSensitive));

	CHECK(FAttributeValue(true).GetType() == EAttributeType::Bool);
	CHECK(FAttributeValue(true).GetBool());
}

TEST_CASE("FAttributeValue - a getter of another type than the value's is a checked error", "[OnlineTracing][AttributeKey]")
{
	REQUIRE_CHECK(FAttributeValue(int64(1)).GetBool());
	REQUIRE_CHECK(FAttributeValue(0.5).GetInt64());
	REQUIRE_CHECK(FAttributeValue(int64(1)).GetDouble());
	CHECK(FAttributeValue(int64(1)).GetInt64() == 1);
	CHECK(FAttributeValue(0.5).GetDouble() == 0.5);
}

namespace
{
	/** Returns what Get returns. Where checks are on, Get must fail exactly one, which is caught so Get goes on. */
	template <typename GetterType>
	auto GetPastFailedCheck(GetterType&& Get)
	{
#if DO_CHECK
		FCheckScope FailedCheck;
		auto Value = Get();
		CHECK(FailedCheck.GetCount() == 1);
		return Value;
#else
		return Get();
#endif
	}
}

TEST_CASE("FAttributeValue - a getter of another type than the value's returns that type's default", "[OnlineTracing][AttributeKey]")
{
	// Each value sets every byte the wrong member covers, to other than its default: each byte read as the bool is 1,
	// and the Int64 read as a double holds the bits of 0.5. The views are measured only, never read through.
	CHECK_FALSE(GetPastFailedCheck([] { return FAttributeValue(int64(0x0101010101010101)).GetBool(); }));
	CHECK(GetPastFailedCheck([] { return FAttributeValue(0.5).GetInt64(); }) == 0);
	CHECK(GetPastFailedCheck([] { return FAttributeValue(UTF8TEXTVIEW("text")).GetInt64(); }) == 0);
	CHECK(GetPastFailedCheck([] { return FAttributeValue(int64(0x3FE0000000000000)).GetDouble(); }) == 0.0);
	CHECK(GetPastFailedCheck([] { return FAttributeValue(TEXTVIEW("text")).GetUtf8String(); }).IsEmpty());
	CHECK(GetPastFailedCheck([] { return FAttributeValue(UTF8TEXTVIEW("text")).GetTcharString(); }).IsEmpty());
}

TEST_CASE("FAttributeValue - Visit passes the value as its own type", "[OnlineTracing][AttributeKey]")
{
	struct FDescribe
	{
		FString operator()(const bool bValue) const
		{
			return bValue ? TEXT("bool true") : TEXT("bool false");
		}

		FString operator()(const int64 Value) const
		{
			return FString::Printf(TEXT("int64 %lld"), Value);
		}

		FString operator()(const double Value) const
		{
			return FString::Printf(TEXT("double %.17g"), Value);
		}

		FString operator()(const FUtf8StringView Value) const
		{
			return TEXT("utf8 ") + FString(Value);
		}

		FString operator()(const FStringView Value) const
		{
			return TEXT("tchar ") + FString(Value);
		}
	};

	const FString Text(TEXT("wide"));
	CHECK(FAttributeValue(false).Visit(FDescribe()).Equals(TEXT("bool false"), ESearchCase::CaseSensitive));
	CHECK(FAttributeValue(int64(-3)).Visit(FDescribe()).Equals(TEXT("int64 -3"), ESearchCase::CaseSensitive));
	CHECK(FAttributeValue(0.25).Visit(FDescribe()).Equals(TEXT("double 0.25"), ESearchCase::CaseSensitive));
	CHECK(FAttributeValue(UTF8TEXTVIEW("narrow")).Visit(FDescribe()).Equals(TEXT("utf8 narrow"), ESearchCase::CaseSensitive));
	CHECK(FAttributeValue(FStringView(Text)).Visit(FDescribe()).Equals(TEXT("tchar wide"), ESearchCase::CaseSensitive));
}

TEST_CASE("FSpanAttribute - narrow text must be ASCII; UTF-8 and TCHAR text may hold any character", "[OnlineTracing][AttributeKey]")
{
	FAttributeInspector Inspector;
#if DO_CHECK
	const ANSICHAR* const NotAscii = "caf\xC3\xA9";
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	ResetEnsureState();
	CHECK_ENSURE(Inspector.Write(TestAttributes::Label, NotAscii, [](const FSpanAttribute& Attribute) {}));
#if DO_ENSURE
	// The bound is exact: 0x80 is the first byte outside ASCII, and 0x7f the last inside it. Counting the ensure
	// needs ensures as well as checks, and a build may turn on one without the other.
	ResetEnsureState();
	{
		FEnsureScope FirstOutside;
		Inspector.Write(TestAttributes::Label, "\x80", [](const FSpanAttribute& Attribute) {});
		CHECK(FirstOutside.GetCount() == 1);
	}
	ResetEnsureState();
	{
		FEnsureScope LastInside;
		Inspector.Write(TestAttributes::Label, "\x7f", [](const FSpanAttribute& Attribute) {});
		CHECK(LastInside.GetCount() == 0);
	}
#endif
#endif

	ResetEnsureState();
	FEnsureScope Ensures;
	int32 AsciiLength = 0;
	int32 Utf8Length = 0;
	int32 TcharLength = 0;
	Inspector.Write(TestAttributes::Label, "cafe", [&AsciiLength](const FSpanAttribute& Ascii)
	{
		AsciiLength = Ascii.GetValue().GetUtf8String().Len();
	});
	const FUtf8StringView Utf8Text = UTF8TEXTVIEW("caf\u00E9");
	Inspector.Write(TestAttributes::Label, Utf8Text, [&Utf8Length](const FSpanAttribute& Utf8)
	{
		Utf8Length = Utf8.GetValue().GetUtf8String().Len();
	});
	Inspector.Write(TestAttributes::Label, TEXT("caf\u00E9"), [&TcharLength](const FSpanAttribute& Tchar)
	{
		TcharLength = Tchar.GetValue().GetTcharString().Len();
	});
	CHECK(Ensures.GetCount() == 0);
	CHECK(AsciiLength == 4);
	CHECK(Utf8Length == 5);
	CHECK(TcharLength == 4);
}

TEST_CASE("FSpanName - a literal keeps its text", "[OnlineTracing][SpanName]")
{
	const FSpanName Name("Profile.ApplyDelta");
	CHECK(Name.GetLiteral().Equals(ANSITEXTVIEW("Profile.ApplyDelta"), ESearchCase::CaseSensitive));
}

} // UE::Online::Trace
