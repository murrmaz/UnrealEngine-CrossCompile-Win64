// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/UnrealMemory.h"
#include "Misc/Optional.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

#include <initializer_list>

// What a pool slot keeps of the values written to its span: attributes, events and the status.

namespace UE::Online::Trace
{

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(OtherLabel, "pool.other", None, Identifier, 4096);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(Third, Int64, "pool.third", None);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ThirdLabel, "pool.third_label", None, Identifier, 4096);
	/** The name TestAttributes::Count takes, declared with another type. */
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CountAsText, "test.count", None, Identifier, 4096);

	/** A pool provider with Edit's per-span caps, and the test scope enabled. */
	struct FValuesProvider : TestUtils::FScopedPoolProvider
	{
		explicit FValuesProvider(const TFunctionRef<void(FTracingBootConfig&)> Edit = [](FTracingBootConfig&) {})
			: FScopedPoolProvider([&Edit](FTracingProviderConfig& Config) { Edit(Config.Boot); })
		{
		}

		/** The attribute named Name among Attributes, which the test requires. */
		const FSpanAttributeSlot& Require(const TConstArrayView<FSpanAttributeSlot> Attributes, const FAnsiStringView Name)
		{
			const FSpanAttributeSlot* const Found = Find(Attributes, Name);
			REQUIRE(Found);
			return *Found;
		}

		/** The attribute named Name among Attributes, or null. */
		const FSpanAttributeSlot* Find(const TConstArrayView<FSpanAttributeSlot> Attributes, const FAnsiStringView Name)
		{
			return Attributes.FindByPredicate([this, Name](const FSpanAttributeSlot& Attribute)
			{
				return GetRegistry().Resolve(Attribute.Key).Equals(Name, ESearchCase::CaseSensitive);
			});
		}
	};

	double GetDouble(const FSpanAttributeSlot& Attribute)
	{
		double Value = 0.0;
		FMemory::Memcpy(&Value, &Attribute.Bits, sizeof(Value));
		return Value;
	}

	/** A String attribute's bytes. */
	TArray<uint8> GetBytes(const FSpanSnapshot& Snapshot, const FSpanAttributeSlot& Attribute)
	{
		const FUtf8StringView Text = Snapshot.GetString(Attribute);
		return TArray<uint8>(reinterpret_cast<const uint8*>(Text.GetData()), Text.Len());
	}

	TArray<uint8> MakeBytes(const std::initializer_list<uint8> Bytes)
	{
		return TArray<uint8>(Bytes);
	}

	/** UTF-8 text made of Bytes as given, valid or not. */
	FUtf8StringView MakeUtf8(const ANSICHAR* const Bytes)
	{
		return FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Bytes), FCStringAnsi::Strlen(Bytes));
	}
}

TEST_CASE("Span pool values - each value is kept as its key declares it: Bool, Int64, Double, and String text as UTF-8", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Values", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, -7);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Flag, true);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 0.25);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "narrow");
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, FString(TEXT("wide")));
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 5);
	const FSpanAttributeSlot* const Count = Provider.Find(Slot.Attributes, "test.count");
	REQUIRE(Count);
	CHECK(Count->Type == EAttributeType::Int64);
	CHECK(static_cast<int64>(Count->Bits) == -7);
	const FSpanAttributeSlot* const Flag = Provider.Find(Slot.Attributes, "test.flag");
	REQUIRE(Flag);
	CHECK(Flag->Type == EAttributeType::Bool);
	CHECK(Flag->Bits == 1);
	const FSpanAttributeSlot* const Ratio = Provider.Find(Slot.Attributes, "test.ratio");
	REQUIRE(Ratio);
	CHECK(Ratio->Type == EAttributeType::Double);
	CHECK(GetDouble(*Ratio) == 0.25);
	const FSpanAttributeSlot* const Label = Provider.Find(Slot.Attributes, "test.label");
	REQUIRE(Label);
	CHECK(Label->Type == EAttributeType::String);
	CHECK(GetBytes(Slot, *Label) == MakeBytes({ 'n', 'a', 'r', 'r', 'o', 'w' }));
	const FSpanAttributeSlot* const Other = Provider.Find(Slot.Attributes, "pool.other");
	REQUIRE(Other);
	CHECK(GetBytes(Slot, *Other) == MakeBytes({ 'w', 'i', 'd', 'e' }));
	CHECK(Slot.Values.Num() == 10);
	CHECK(Slot.NumDroppedAttributes == 0);
	CHECK(Slot.NumTruncatedValues == 0);
	// The order the keys were first written in.
	CHECK(Slot.Attributes[0].Key == Count->Key);
	CHECK(Slot.Attributes[4].Key == Other->Key);
}

TEST_CASE("Span pool values - a repeated key keeps its last value as one entry, and a string that replaces the last value written reuses its bytes", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Repeated", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "first");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 2);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "second");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 2);
	CHECK(static_cast<int64>(Provider.Require(Slot.Attributes, "test.count").Bits) == 2);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 's', 'e', 'c', 'o', 'n', 'd' }));
	// The slot's own storage, since an inspection copy takes only the bytes its values refer to.
	CHECK(FSpanPoolTestAccess::GetRecord(Provider.GetPool(), Slot.SlotIndex).NumValueBytes == 6);
}

TEST_CASE("Span pool values - with attribute storage full a new key is dropped and counted, and a kept key's new value never is", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxAttributesPerSpan = 2; Boot.MaxAttributesPerEvent = 2; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Full", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Flag, false);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Ratio, 1.5);
	UE_ONLINE_TRACE_SET_ATTR(Span, Third, 3);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 9);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 2);
	CHECK(static_cast<int64>(Provider.Require(Slot.Attributes, "test.count").Bits) == 9);
	CHECK(Provider.Find(Slot.Attributes, "test.flag"));
	CHECK(Slot.NumDroppedAttributes == 2);
}

TEST_CASE("Span pool values - TCHAR text is transcoded into UTF-8 in the slot, a lone surrogate as the replacement character", "[OnlineTracing][SpanPool]")
{
#if PLATFORM_TCHAR_IS_UTF8CHAR
	SKIP("A UTF-8 TCHAR holds no surrogate code unit, so these inputs would test something else.");
#endif
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Transcode", { .Parent = FSpanParent::Root() });
	// Two, three and four bytes in UTF-8; the last is a surrogate pair where TCHAR is 16 bits.
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, FStringView(TEXT("a\u00E9\u20AC\U0001F600")));
	FString Lone(TEXT("x"));
	Lone.AppendChar(static_cast<TCHAR>(0xD800));
	Lone.AppendChar(TEXT('y'));
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, Lone);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 'a', 0xC3, 0xA9, 0xE2, 0x82, 0xAC, 0xF0, 0x9F, 0x98, 0x80 }));
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "pool.other")) == MakeBytes({ 'x', 0xEF, 0xBF, 0xBD, 'y' }));
	CHECK(Slot.NumTruncatedValues == 0);
}

TEST_CASE("Span pool values - a string longer than what is left of the value bytes is truncated at a UTF-8 character boundary and counted", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 9; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Truncate", { .Parent = FSpanParent::Root() });
	// Five bytes fit as they are, then four of the next six: 'c' and the first character, not half of the second.
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, FUtf8StringView(UTF8TEXT("ab\u20AC")));
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, FStringView(TEXT("c\u20AC\u00E9")));
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 'a', 'b', 0xE2, 0x82, 0xAC }));
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "pool.other")) == MakeBytes({ 'c', 0xE2, 0x82, 0xAC }));
	CHECK(Slot.Values.Num() == 9);
	CHECK(Slot.NumTruncatedValues == 1);

	SECTION("UTF-8 text is cut before a character that does not fit, never inside it")
	{
		FOwnedSpan Cut = StartSpan(OnlineTracingTestScope, "Pool.TruncateUtf8", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Cut, TestAttributes::Label, FUtf8StringView(UTF8TEXT("abcdefg\u20AC")));
		const FSpanContext CutContext = Cut.GetContext();
		Cut.End();
		const FSpanSnapshot CutSlot = Provider.RequireSlot(CutContext);
		CHECK(GetBytes(CutSlot, Provider.Require(CutSlot.Attributes, "test.label")) == MakeBytes({ 'a', 'b', 'c', 'd', 'e', 'f', 'g' }));
		CHECK(CutSlot.NumTruncatedValues == 1);
	}
}

TEST_CASE("Span pool values - a kept key's new value that does not fit is truncated, to empty if need be, and counted; one that fits its old bytes reuses them", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 4; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Replace", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "ab");
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, "cd");
	// Not the last value written, and longer than its old bytes: appended, cut to the room left.
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "xyz");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 2);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")).IsEmpty());
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "pool.other")) == MakeBytes({ 'c', 'd' }));
	CHECK(Slot.NumTruncatedValues == 1);
	CHECK(Slot.NumDroppedAttributes == 0);

	SECTION("a new value that fits the old one's bytes is written over them, wherever they are")
	{
		FOwnedSpan Over = StartSpan(OnlineTracingTestScope, "Pool.ReplaceInPlace", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Over, TestAttributes::Label, "ab");
		UE_ONLINE_TRACE_SET_ATTR(Over, OtherLabel, "cd");
		UE_ONLINE_TRACE_SET_ATTR(Over, TestAttributes::Label, "x");
		const FSpanContext OverContext = Over.GetContext();
		Over.End();
		const FSpanSnapshot OverSlot = Provider.RequireSlot(OverContext);
		CHECK(GetBytes(OverSlot, Provider.Require(OverSlot.Attributes, "test.label")) == MakeBytes({ 'x' }));
		CHECK(GetBytes(OverSlot, Provider.Require(OverSlot.Attributes, "pool.other")) == MakeBytes({ 'c', 'd' }));
		CHECK(OverSlot.NumTruncatedValues == 0);
	}
}

TEST_CASE("Span pool values - one String key set again and again keeps only its last value's bytes, so it is never cut for the earlier ones", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 128; });
	TestUtils::FScopedWarningCapture Warnings;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.SetAgain", { .Parent = FSpanParent::Root() });
	const FString Fifty = FString::ChrN(50, TEXT('v'));
	for (int32 Index = 0; Index < 3; ++Index)
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, Fifty);
	}
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 1);
	CHECK(Slot.Attributes[0].ValueLength == 50);
	CHECK(Slot.NumTruncatedValues == 0);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingCounter::SpanRoomCut) == 0);
}

TEST_CASE("Span pool values - an inspection copy into a reused snapshot keeps no earlier value, and takes only the bytes its values refer to", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider;
	FOwnedSpan Secret = StartSpan(OnlineTracingTestScope, "Pool.Secret", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Secret, TestAttributes::Label, "secret");
	FOwnedSpan Plain = StartSpan(OnlineTracingTestScope, "Pool.Plain", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Plain, TestAttributes::Label, "ab");
	UE_ONLINE_TRACE_SET_ATTR(Plain, OtherLabel, "cd");
	// Written over the old bytes, which leaves one of them unreferenced.
	UE_ONLINE_TRACE_SET_ATTR(Plain, TestAttributes::Label, "x");
	const uint32 SecretSlot = Provider.RequireSlot(Secret.GetContext()).SlotIndex;
	const uint32 PlainSlot = Provider.RequireSlot(Plain.GetContext()).SlotIndex;

	FSpanSnapshot Reused;
	REQUIRE(Provider.GetPool().CopySlot(SecretSlot, Reused));
	const int32 FirstNum = Reused.Values.Num();
	REQUIRE(Provider.GetPool().CopySlot(PlainSlot, Reused));
	CHECK(Reused.Values.Num() == 3);
	CHECK(GetBytes(Reused, Provider.Require(Reused.Attributes, "test.label")) == MakeBytes({ 'x' }));
	CHECK(GetBytes(Reused, Provider.Require(Reused.Attributes, "pool.other")) == MakeBytes({ 'c', 'd' }));
	// What the first copy left past the second's bytes: the tail of "secret" unless the buffer was wiped. Bytes past
	// the first copy's are the allocator's, not the pool's.
	REQUIRE(Reused.Values.Max() >= FirstNum);
	bool bKeptEarlier = false;
	for (int32 Index = Reused.Values.Num(); Index < FirstNum; ++Index)
	{
		bKeptEarlier |= Reused.Values.GetData()[Index] != 0;
	}
	CHECK_FALSE(bKeptEarlier);
}
TEST_CASE("Span pool values - an empty string in exactly full value bytes is kept, and never indexes past their end", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 4; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.EmptyInFull", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "abcd");
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, "");
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, FStringView());
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 2);
	const FSpanAttributeSlot* const Empty = Provider.Find(Slot.Attributes, "pool.other");
	REQUIRE(Empty);
	CHECK(Empty->Type == EAttributeType::String);
	CHECK(Empty->ValueLength == 0);
	CHECK(Empty->ValueOffset <= 4);
	CHECK(GetBytes(Slot, *Empty).IsEmpty());
	CHECK(Slot.NumTruncatedValues == 0);
}

TEST_CASE("Span pool values - with no value bytes every non-empty string is kept empty and counted", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 0; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.NoValueBytes", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "abc");
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, "");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 2);
	CHECK(Slot.Attributes[0].ValueLength == 0);
	CHECK(Slot.Values.IsEmpty());
	CHECK(Slot.NumTruncatedValues == 1);
}

TEST_CASE("Span pool values - a key whose name is registered with another type gets no id: its write is dropped, as the registry counts it", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Conflict", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 5);
	TestUtils::FScopedWarningCapture Warnings;
	UE_ONLINE_TRACE_SET_ATTR(Span, CountAsText, "five");
	UE_ONLINE_TRACE_SET_ATTR(Span, CountAsText, "again");
	CHECK(Warnings.CountLinesWith(TEXT("Key=[test.count]")) == 1);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 1);
	CHECK(Slot.Attributes[0].Type == EAttributeType::Int64);
	CHECK(static_cast<int64>(Slot.Attributes[0].Bits) == 5);
	CHECK(Slot.Values.IsEmpty());
	CHECK(Provider.GetRegistry().GetNumKeyConflicts() == 2);
}

TEST_CASE("Span pool values - events keep their order, cycle counts and names, each with its attributes in a range of its own", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Events", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.first", TestAttributes::Count, 1, TestAttributes::Label, "one");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.second");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.third", TestAttributes::Count, 3, TestAttributes::Count, 4);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 10);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Events.Num() == 3);
	CHECK(Provider.GetRegistry().Resolve(Slot.Events[0].Name).Equals(ANSITEXTVIEW("pool.first"), ESearchCase::CaseSensitive));
	CHECK(Provider.GetRegistry().Resolve(Slot.Events[1].Name).Equals(ANSITEXTVIEW("pool.second"), ESearchCase::CaseSensitive));
	CHECK(Provider.GetRegistry().Resolve(Slot.Events[2].Name).Equals(ANSITEXTVIEW("pool.third"), ESearchCase::CaseSensitive));
	CHECK(Slot.Events[0].Cycles >= Slot.StartCycles);
	CHECK(Slot.Events[1].Cycles >= Slot.Events[0].Cycles);
	CHECK(Slot.Events[2].Cycles >= Slot.Events[1].Cycles);
	CHECK(Slot.EndCycles >= Slot.Events[2].Cycles);

	REQUIRE(Slot.EventAttributes.Num() == 3);
	CHECK(Slot.Events[0].FirstAttribute == 0);
	REQUIRE(Slot.Events[0].NumAttributes == 2);
	const TConstArrayView<FSpanAttributeSlot> First(&Slot.EventAttributes[0], 2);
	CHECK(static_cast<int64>(Provider.Require(First, "test.count").Bits) == 1);
	CHECK(GetBytes(Slot, Provider.Require(First, "test.label")) == MakeBytes({ 'o', 'n', 'e' }));
	CHECK(Slot.Events[1].NumAttributes == 0);
	CHECK(Slot.Events[2].FirstAttribute == 2);
	REQUIRE(Slot.Events[2].NumAttributes == 1);
	CHECK(static_cast<int64>(Slot.EventAttributes[2].Bits) == 4);

	// The span's own attribute is kept apart from its events'.
	REQUIRE(Slot.Attributes.Num() == 1);
	CHECK(static_cast<int64>(Slot.Attributes[0].Bits) == 10);
	CHECK(Slot.NumDroppedAttributes == 0);
	CHECK(Slot.NumDroppedEvents == 0);
}

TEST_CASE("Span pool values - an event keeps at most MaxAttributesPerEvent attributes; the rest are dropped and counted on the event", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxAttributesPerEvent = 2; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.EventCap", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.capped", TestAttributes::Count, 1, TestAttributes::Flag, true, Third, 3, TestAttributes::Count, 2);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Events.Num() == 1);
	REQUIRE(Slot.Events[0].NumAttributes == 2);
	CHECK(static_cast<int64>(Provider.Require(Slot.EventAttributes, "test.count").Bits) == 2);
	CHECK(Provider.Find(Slot.EventAttributes, "test.flag"));
	CHECK_FALSE(Provider.Find(Slot.EventAttributes, "pool.third"));
	// Counted on the event that lost it, not on its span.
	CHECK(Slot.Events[0].NumDroppedAttributes == 1);
	CHECK(Slot.NumDroppedAttributes == 0);
}

TEST_CASE("Span pool values - events' attributes and the span's own share its attribute storage, and either may fill it", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxAttributesPerSpan = 3; Boot.MaxAttributesPerEvent = 3; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Shared", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.event", TestAttributes::Flag, true, TestAttributes::Ratio, 0.5, Third, 3);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "late");
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 2);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 1);
	CHECK(static_cast<int64>(Slot.Attributes[0].Bits) == 2);
	REQUIRE(Slot.Events.Num() == 1);
	CHECK(Slot.Events[0].NumAttributes == 2);
	CHECK(Slot.EventAttributes.Num() == 2);
	// The event's third attribute and the span's late key found no room, each counted where it was written.
	CHECK(Slot.Events[0].NumDroppedAttributes == 1);
	CHECK(Slot.NumDroppedAttributes == 1);
}

TEST_CASE("Span pool values - with event storage full an event is dropped and counted, its attributes with it", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxEventsPerSpan = 1; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.EventsFull", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.kept");
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.dropped", TestAttributes::Count, 1);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.dropped");
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Events.Num() == 1);
	CHECK(Provider.GetRegistry().Resolve(Slot.Events[0].Name).Equals(ANSITEXTVIEW("pool.kept"), ESearchCase::CaseSensitive));
	CHECK(Slot.EventAttributes.IsEmpty());
	CHECK(Slot.NumDroppedEvents == 2);
	CHECK(Slot.NumDroppedAttributes == 0);
}

TEST_CASE("Span pool values - Ok is final, Unset changes nothing, and an error code is kept only with Error, the last one replacing the first", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider;
	FOwnedSpan Errored = StartSpan(OnlineTracingTestScope, "Pool.Error", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ERROR(Errored, "pool.first");
	UE_ONLINE_TRACE_SET_ERROR(Errored, "pool.second");
	::UE::Online::Trace::Private::FSpanAccess::SetStatus(Errored.GetHandle(), ESpanStatus::Unset, "pool.unset");
	const FSpanContext ErroredContext = Errored.GetContext();
	Errored.End();
	const FSpanSnapshot ErroredSlot = Provider.RequireSlot(ErroredContext);
	CHECK(ErroredSlot.Status == ESpanStatus::Error);
	CHECK(Provider.GetRegistry().Resolve(ErroredSlot.ErrorCode).Equals(ANSITEXTVIEW("pool.second"), ESearchCase::CaseSensitive));

	FOwnedSpan Succeeded = StartSpan(OnlineTracingTestScope, "Pool.Ok", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ERROR(Succeeded, "pool.before");
	UE_ONLINE_TRACE_SET_OK(Succeeded);
	UE_ONLINE_TRACE_SET_ERROR(Succeeded, "pool.after");
	const FSpanContext SucceededContext = Succeeded.GetContext();
	Succeeded.End();
	const FSpanSnapshot SucceededSlot = Provider.RequireSlot(SucceededContext);
	CHECK(SucceededSlot.Status == ESpanStatus::Ok);
	CHECK_FALSE(SucceededSlot.ErrorCode.IsValid());
}

TEST_CASE("Span pool values - writes after End() change nothing in the slot", "[OnlineTracing][SpanPool]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.AfterEnd", { .Parent = FSpanParent::Root() });
	const FSpanHandle Handle = Span.GetHandle();
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	const FSpanContext Context = Span.GetContext();
	Span.End();
	::UE::Online::Trace::Private::FSpanAccess::SetAttribute(Handle, TestAttributes::Count, 2);
	::UE::Online::Trace::Private::FSpanAccess::AddEvent(Handle, "pool.late");
	::UE::Online::Trace::Private::FSpanAccess::SetStatus(Handle, ESpanStatus::Error, "pool.late");

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Attributes.Num() == 1);
	CHECK(static_cast<int64>(Slot.Attributes[0].Bits) == 1);
	CHECK(Slot.Events.IsEmpty());
	CHECK(Slot.Status == ESpanStatus::Unset);
}

TEST_CASE("Span pool values - a drained slot and the drain's snapshot keep no value: attributes, events and string bytes are zeroed", "[OnlineTracing][SpanPool][Values]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	const FSpanPool& Pool = Provider.GetPool();
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Values.Scrubbed", { .Parent = FSpanParent::Root() });
		REQUIRE(Span.IsRecording());
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 0x5EC12E7);
		// A None key: the drain leaves a Sensitive one's value out of the snapshot altogether.
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Note, "secret");
		UE_ONLINE_TRACE_ADD_EVENT(Span, "values.scrubbed", TestAttributes::Count, 77);
	}
	const TConstArrayView<FSpanSnapshot> Snapshots = FSpanPoolTestAccess::GetSnapshots(Pool);
	REQUIRE(Snapshots.Num() == 1);
	const FSpanSnapshot& Snapshot = Snapshots[0];
	REQUIRE(Provider.Pump() == 1);
	const auto IsZero = [](const void* const Data, const SIZE_T NumBytes)
	{
		const uint8* const Bytes = static_cast<const uint8*>(Data);
		for (SIZE_T Index = 0; Index < NumBytes; ++Index)
		{
			if (Bytes[Index] != 0)
			{
				return false;
			}
		}
		return true;
	};
	const FTracingBootConfig& Boot = Provider.Get().GetBootConfig();
	CHECK(IsZero(FSpanPoolTestAccess::GetSlotAttributes(Pool, 0), Boot.MaxAttributesPerSpan * sizeof(FSpanAttributeSlot)));
	CHECK(IsZero(FSpanPoolTestAccess::GetSlotEvents(Pool, 0), Boot.MaxEventsPerSpan * sizeof(FSpanEventSlot)));
	CHECK(IsZero(FSpanPoolTestAccess::GetSlotValues(Pool, 0), Boot.MaxValueBytesPerSpan));
	// The snapshot the drain reuses held two attributes, one event attribute, one event and six value bytes.
	CHECK(Snapshot.Attributes.IsEmpty());
	CHECK(IsZero(Snapshot.Attributes.GetData(), 2 * sizeof(FSpanAttributeSlot)));
	CHECK(IsZero(Snapshot.EventAttributes.GetData(), sizeof(FSpanAttributeSlot)));
	CHECK(IsZero(Snapshot.Events.GetData(), sizeof(FSpanEventSlot)));
	CHECK(IsZero(Snapshot.Values.GetData(), 6));
}

TEST_CASE("Span pool values - each sink kind's redacted copies keep no value once delivered", "[OnlineTracing][SpanPool][Values]")
{
	struct FKindSink final : ISpanSnapshotSink
	{
		explicit FKindSink(const ETracingSink InKind)
			: Kind(InKind)
		{
		}

		virtual ETracingSink GetSink() const override
		{
			return Kind;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			NumReceived += Snapshots.Num();
		}

		const ETracingSink Kind;
		int32 NumReceived = 0;
	};
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	FSpanPool& Pool = Provider.GetPool();
	FKindSink Otlp(ETracingSink::Otlp);
	FKindSink Log(ETracingSink::Log);
	TestUtils::FScopedSnapshotSink OtlpRegistration(Pool, Otlp);
	TestUtils::FScopedSnapshotSink LogRegistration(Pool, Log);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Values.SinkScrubbed", { .Parent = FSpanParent::Root() });
		REQUIRE(Span.IsRecording());
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Note, "secret");
		UE_ONLINE_TRACE_ADD_EVENT(Span, "values.scrubbed", TestAttributes::Count, 77);
		::UE::Online::Trace::Private::FSpanAccess::SetStatus(Span.GetHandle(), ESpanStatus::Error, "values.failed");
	}
	REQUIRE(Provider.Pump() == 1);
	CHECK(Otlp.NumReceived == 1);
	CHECK(Log.NumReceived == 1);
	for (const ETracingSink Kind : { ETracingSink::Otlp, ETracingSink::Log })
	{
		CAPTURE(static_cast<int32>(Kind));
		const TConstArrayView<FSpanSnapshot> Copies = FSpanPoolTestAccess::GetSinkCopies(Pool, Kind);
		REQUIRE(!Copies.IsEmpty());
		const FSpanSnapshot& Copy = Copies[0];
		CHECK(Copy.Attributes.IsEmpty());
		CHECK(Copy.EventAttributes.IsEmpty());
		CHECK(Copy.Events.IsEmpty());
		CHECK(Copy.Values.IsEmpty());
		// What the copy held: one attribute, one event attribute, one event and six value bytes.
		const auto IsZero = [](const void* const Data, const SIZE_T NumBytes)
		{
			const uint8* const Bytes = static_cast<const uint8*>(Data);
			for (SIZE_T Index = 0; Index < NumBytes; ++Index)
			{
				if (Bytes[Index] != 0)
				{
					return false;
				}
			}
			return true;
		};
		CHECK(IsZero(Copy.Attributes.GetData(), sizeof(FSpanAttributeSlot)));
		CHECK(IsZero(Copy.EventAttributes.GetData(), sizeof(FSpanAttributeSlot)));
		CHECK(IsZero(Copy.Events.GetData(), sizeof(FSpanEventSlot)));
		CHECK(IsZero(Copy.Values.GetData(), 6));
	}
}
TEST_CASE("Span pool values - writes the registry refuses are counted on the span too: a key, an event name and an event's key", "[OnlineTracing][SpanPool][Values]")
{
	FTraceNameRegistryConfig Caps;
	Caps.AttributeKeys = { 1, 1024 };
	// One for the pool's own suspended event, registered when it is made, and one for the span's.
	Caps.EventNames = { 2, 1024 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig&) {});
	TestUtils::FScopedWarningCapture Warnings;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Values.Refused", { .Parent = FSpanParent::Root() });
	REQUIRE(Span.IsRecording());
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Flag, true);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "values.kept", TestAttributes::Count, 2, TestAttributes::Ratio, 0.5);
	UE_ONLINE_TRACE_ADD_EVENT(Span, "values.refused");
	const FSpanSnapshot Slot = Provider.RequireSlot(Span.GetContext());
	CHECK(Slot.Attributes.Num() == 1);
	CHECK(Slot.NumDroppedAttributes == 1);
	REQUIRE(Slot.Events.Num() == 1);
	CHECK(Slot.Events[0].NumAttributes == 1);
	CHECK(Slot.Events[0].NumDroppedAttributes == 1);
	CHECK(Slot.NumDroppedEvents == 1);
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::AttributeKey) == 2);
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::EventName) == 1);
	CHECK(Warnings.GetLines().Num() == 2);
	Span.End();
}

TEST_CASE("Span pool values - invalid UTF-8 is copied with each invalid sequence replaced by U+FFFD: a trailing lead byte, a lone continuation byte, an overlong encoding", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 64; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.InvalidUtf8", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, MakeUtf8("a\xC3"));
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, MakeUtf8("a\x80" "b"));
	// An overlong '/': neither byte can be part of a valid character, so each is replaced.
	UE_ONLINE_TRACE_SET_ATTR(Span, ThirdLabel, MakeUtf8("x\xC0\xAF" "y\xE2\x82\xAC"));
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 'a', 0xEF, 0xBF, 0xBD }));
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "pool.other")) == MakeBytes({ 'a', 0xEF, 0xBF, 0xBD, 'b' }));
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "pool.third_label")) == MakeBytes({ 'x', 0xEF, 0xBF, 0xBD, 0xEF, 0xBF, 0xBD, 'y', 0xE2, 0x82, 0xAC }));
	CHECK(Slot.NumTruncatedValues == 0);
}

TEST_CASE("Span pool values - a replacement for invalid UTF-8 that does not fit what is left truncates the value there, counted", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 4; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.InvalidUtf8Edge", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, MakeUtf8("ab\xC3" "c"));
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 'a', 'b' }));
	CHECK(Slot.NumTruncatedValues == 1);
}

TEST_CASE("Span pool values - once a span is Ok, an error code given to it is not registered", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.OkThenErrors", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_OK(Span);
	UE_ONLINE_TRACE_SET_ERROR(Span, "pool.after_ok_first");
	UE_ONLINE_TRACE_SET_ERROR(Span, "pool.after_ok_second");
	const FSpanContext Context = Span.GetContext();
	Span.End();
	CHECK(Provider.GetRegistry().GetNumEntries(ETraceNamePartition::ErrorCode) == 0);
	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(Slot.Status == ESpanStatus::Ok);
	CHECK_FALSE(Slot.ErrorCode.IsValid());
}

TEST_CASE("Span pool values - a snapshot gives a string only for a String attribute within its own value bytes, and an empty view otherwise", "[OnlineTracing][SpanPool][Values]")
{
	FSpanSnapshot Snapshot;
	Snapshot.Values = MakeBytes({ 'a', 'b', 'c' });
	FSpanAttributeSlot Attribute;
	Attribute.Type = EAttributeType::String;
	Attribute.ValueOffset = 1;
	Attribute.ValueLength = 2;
	CHECK(Snapshot.GetString(Attribute) == UTF8TEXTVIEW("bc"));
	Attribute.ValueLength = 3;
	CHECK(Snapshot.GetString(Attribute).IsEmpty());
	Attribute.ValueOffset = 4;
	Attribute.ValueLength = 0;
	CHECK(Snapshot.GetString(Attribute).IsEmpty());
	Attribute.Type = EAttributeType::Int64;
	Attribute.ValueOffset = 0;
	Attribute.ValueLength = 1;
	CHECK(Snapshot.GetString(Attribute).IsEmpty());
}

TEST_CASE("Span pool values - a trailing high surrogate and a lone low surrogate each become U+FFFD, with a 16-bit or a 32-bit TCHAR", "[OnlineTracing][SpanPool][Values]")
{
#if PLATFORM_TCHAR_IS_UTF8CHAR
	SKIP("A UTF-8 TCHAR holds no surrogate code unit, so these inputs would test something else.");
#endif
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Surrogates", { .Parent = FSpanParent::Root() });
	FString TrailingHigh(TEXT("x"));
	TrailingHigh.AppendChar(static_cast<TCHAR>(0xD83D));
	FString LoneLow(TEXT("x"));
	LoneLow.AppendChar(static_cast<TCHAR>(0xDE00));
	LoneLow.AppendChar(TEXT('y'));
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, TrailingHigh);
	UE_ONLINE_TRACE_SET_ATTR(Span, OtherLabel, LoneLow);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 'x', 0xEF, 0xBF, 0xBD }));
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "pool.other")) == MakeBytes({ 'x', 0xEF, 0xBF, 0xBD, 'y' }));
	CHECK(Slot.NumTruncatedValues == 0);
}

TEST_CASE("Span pool values - a four-byte character with three bytes left is cut before it, and counted", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxValueBytesPerSpan = 4; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.PairEdge", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, FStringView(TEXT("a\U0001F600")));
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	CHECK(GetBytes(Slot, Provider.Require(Slot.Attributes, "test.label")) == MakeBytes({ 'a' }));
	CHECK(Slot.NumTruncatedValues == 1);
}

TEST_CASE("Span pool values - an event's attributes past the most one write interns are dropped and counted on the event", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider([](FTracingBootConfig& Boot) { Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max; Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max; });
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.SeventeenAttributes", { .Parent = FSpanParent::Root() });
	// Seventeen writes of one key: sixteen are interned and keep the key's last interned value; the seventeenth is not.
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.many", TestAttributes::Count, 1, TestAttributes::Count, 2, TestAttributes::Count, 3, TestAttributes::Count, 4, TestAttributes::Count, 5, TestAttributes::Count, 6, TestAttributes::Count, 7, TestAttributes::Count, 8, TestAttributes::Count, 9, TestAttributes::Count, 10, TestAttributes::Count, 11, TestAttributes::Count, 12, TestAttributes::Count, 13, TestAttributes::Count, 14, TestAttributes::Count, 15, TestAttributes::Count, 16, TestAttributes::Count, 17);
	const FSpanContext Context = Span.GetContext();
	Span.End();

	const FSpanSnapshot Slot = Provider.RequireSlot(Context);
	REQUIRE(Slot.Events.Num() == 1);
	CHECK(Slot.Events[0].NumAttributes == 1);
	CHECK(static_cast<int64>(Provider.Require(Slot.EventAttributes, "test.count").Bits) == 16);
	CHECK(Slot.Events[0].NumDroppedAttributes == 1);
	CHECK(Slot.NumDroppedAttributes == 0);
}

TEST_CASE("Span pool values - once a span is Ok, an Error with no code leaves it Ok", "[OnlineTracing][SpanPool][Values]")
{
	FValuesProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.OkThenBareError", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_OK(Span);
	const FSpanSnapshot Before = Provider.RequireSlot(Span.GetContext());
	// Straight to the pool, since the write macros always give an error code.
	Provider.GetPool().SetStatus(FSpanRecordId{ Before.SlotIndex, Before.Generation }, ESpanStatus::Error, FAnsiStringView());
	const FSpanContext Context = Span.GetContext();
	Span.End();
	CHECK(Provider.RequireSlot(Context).Status == ESpanStatus::Ok);
}
} // UE::Online::Trace
