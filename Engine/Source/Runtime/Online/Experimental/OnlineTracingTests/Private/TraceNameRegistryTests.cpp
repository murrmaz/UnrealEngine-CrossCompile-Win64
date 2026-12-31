// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Templates/Invoke.h" // Algo/Count.h uses Invoke without including it.
#include "Algo/Count.h"
#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "CountingMalloc.h"
#include "FakeTraceProvider.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Logging/StructuredLog.h"
#include "Misc/AssertionMacros.h"
#include "Misc/FeedbackContext.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/Test/ScopedTestTraceProvider.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "SpanTestUtils.h"
#include "Templates/UnrealTemplate.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "TraceNameRegistryTestAccess.h"

#include <atomic>
#include <type_traits>

// The names and keys registry: interning, partitions and their caps, refused ids, epochs, call-site caches, and
// lookups across threads while names are added.

namespace UE::Online::Trace
{

// Each partition's ids are a type of their own, 16 bits wide, so an id from one partition never passes for another's,
// and only the registry gives one a value.
static_assert(!std::is_convertible_v<FAttributeKeyId, FEventNameId>);
static_assert(!std::is_convertible_v<FEventNameId, FAttributeKeyId>);
static_assert(!std::is_constructible_v<FEventNameId, FAttributeKeyId>);
static_assert(!std::is_constructible_v<FSpanNameId, FErrorCodeId>);
static_assert(!std::is_constructible_v<FSpanNameId, uint16>);

// Only the registry and the call-site caches count refusals; no other code can raise them.
template <typename RegistryType>
concept CCountsRefusalsFromOutside = requires(RegistryType& Registry) { Registry.CountUnregisteredSpan(); }
	|| requires(RegistryType& Registry) { Registry.CountDropped(ETraceNamePartition::SpanName); }
	|| requires(RegistryType& Registry) { Registry.CountKeyConflict(); };
static_assert(!CCountsRefusalsFromOutside<FTraceNameRegistry>);
static_assert(sizeof(FEventNameId) == sizeof(uint16));

// The counts grow with every refused write and every unregistered span, so they are 64 bits wide.
static_assert(std::is_same_v<decltype(DeclVal<const FTraceNameRegistry&>().GetNumDropped(ETraceNamePartition::EventName)), uint64>);
static_assert(std::is_same_v<decltype(DeclVal<const FTraceNameRegistry&>().GetNumUnregisteredSpans()), uint64>);
static_assert(std::is_same_v<decltype(DeclVal<const FTraceNameRegistry&>().GetNumRefusedIds()), uint64>);
static_assert(std::is_same_v<decltype(DeclVal<const FTraceNameRegistry&>().GetNumKeyConflicts()), uint64>);
static_assert(!std::is_constructible_v<FScopeNameId, FSpanNameId>);

// One partition for each enumerator before Count.
static_assert(NumTraceNamePartitions == static_cast<int32>(ETraceNamePartition::Count));
static_assert(NumTraceNamePartitions == 5);

/** Gives a test an id with a value of its choosing, which only the registry gives otherwise. */
struct FTraceNameIdTestAccess
{
	template <ETraceNamePartition Partition>
	static TTraceNameId<Partition> Make(const uint16 Value)
	{
		return TTraceNameId<Partition>(Value);
	}
};

namespace
{
	/** Every partition, in order. */
	constexpr ETraceNamePartition AllPartitions[] = { ETraceNamePartition::SpanName, ETraceNamePartition::EventName, ETraceNamePartition::AttributeKey, ETraceNamePartition::ErrorCode, ETraceNamePartition::ScopeName };
	static_assert(UE_ARRAY_COUNT(AllPartitions) == NumTraceNamePartitions);

	/** Caps small enough to fill in a test. */
	FTraceNameRegistryConfig MakeTinyConfig(const int32 MaxEntries, const int32 MaxBytes)
	{
		FTraceNameRegistryConfig Config;
		Config.SpanNames = { MaxEntries, MaxBytes };
		Config.EventNames = { MaxEntries, MaxBytes };
		Config.AttributeKeys = { MaxEntries, MaxBytes };
		Config.ErrorCodes = { MaxEntries, MaxBytes };
		Config.ScopeNames = { MaxEntries, MaxBytes };
		return Config;
	}

	/** Registers Name in Partition, whichever function that partition takes, and gives its id's value: 0 for none. */
	uint16 RegisterIn(FTraceNameRegistry& Registry, const ETraceNamePartition Partition, const FAnsiStringView Name)
	{
		switch (Partition)
		{
		case ETraceNamePartition::SpanName:
			return Registry.RegisterSpanName(Name).GetValue();
		case ETraceNamePartition::EventName:
			return Registry.RegisterEventName(Name).GetValue();
		case ETraceNamePartition::ErrorCode:
			return Registry.RegisterErrorCode(Name).GetValue();
		case ETraceNamePartition::ScopeName:
			return Registry.RegisterScopeName(Name).GetValue();
		case ETraceNamePartition::AttributeKey:
		case ETraceNamePartition::Count:
		default:
			FAIL("Attribute keys register through RegisterAttributeKey.");
			break;
		}
		return 0;
	}

	/** Whether Partition holds Name. */
	bool IsFound(const FTraceNameRegistry& Registry, const ETraceNamePartition Partition, const FAnsiStringView Name)
	{
		switch (Partition)
		{
		case ETraceNamePartition::SpanName:
			return Registry.Find<ETraceNamePartition::SpanName>(Name).IsValid();
		case ETraceNamePartition::EventName:
			return Registry.Find<ETraceNamePartition::EventName>(Name).IsValid();
		case ETraceNamePartition::AttributeKey:
			return Registry.Find<ETraceNamePartition::AttributeKey>(Name).IsValid();
		case ETraceNamePartition::ErrorCode:
			return Registry.Find<ETraceNamePartition::ErrorCode>(Name).IsValid();
		case ETraceNamePartition::ScopeName:
			return Registry.Find<ETraceNamePartition::ScopeName>(Name).IsValid();
		case ETraceNamePartition::Count:
		default:
			FAIL("Not a partition.");
			break;
		}
		return false;
	}

	bool IsText(const FAnsiStringView Actual, const FAnsiStringView Expected)
	{
		return Actual.Equals(Expected, ESearchCase::CaseSensitive);
	}

	/** Names built at run time, so their text is not a literal the registry could keep a pointer to. */
	TArray<TArray<ANSICHAR>> MakeNames(const FAnsiStringView Prefix, const int32 Count)
	{
		TArray<TArray<ANSICHAR>> Names;
		for (int32 Index = 0; Index < Count; ++Index)
		{
			TAnsiStringBuilder<64> Name;
			Name << Prefix << '.' << Index;
			Names.Emplace(Name.GetData(), Name.Len());
		}
		return Names;
	}

	FAnsiStringView ToView(const TArray<ANSICHAR>& Name)
	{
		return FAnsiStringView(Name.GetData(), Name.Num());
	}

	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(RegistryCount, Int64, "registry.count", None);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RegistryLabel, "registry.label", Pii, Identifier, 4096);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RegistrySecret, "registry.secret", Sensitive, Identifier, 4096);

	/** A key made at run time, as a caller could without the declaration macros, which refuse a reserved name. */
	class FRuntimeAttributeKey final : public FAttributeKey
	{
	public:
		explicit FRuntimeAttributeKey(const FAnsiStringView InName)
			: FAttributeKey(InName, EAttributeType::String, EAttributeSensitivity::None, EAttributeShape::Identifier, 64)
		{
		}
	};

	// One key name declared three ways, as two modules could, and a second name declared two ways.
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(RedeclaredInt, Int64, "registry.redeclared", None);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RedeclaredString, "registry.redeclared", None, Identifier, 4096);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(RedeclaredPii, Int64, "registry.redeclared", Pii);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(OtherPii, Double, "registry.other", Pii);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(OtherSensitive, Double, "registry.other", Sensitive);
}

namespace
{
	/** Keeps every line that reaches it, so a test sees what a warning capture inside it passed on. */
	class FRecordingFeedback final : public FFeedbackContext
	{
	public:
		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			UE::TUniqueLock Lock(Mutex);
			Lines.Add(FString(Text));
		}

		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category, const double Time) override
		{
			Serialize(Text, Verbosity, Category);
		}

		virtual void SerializeRecord(const UE::FLogRecord& Record) override
		{
			TUtf8StringBuilder<256> Text;
			Record.FormatMessageTo(Text);
			UE::TUniqueLock Lock(Mutex);
			Lines.Add(FString(Text.ToView()));
		}

		int32 CountLinesWith(const FStringView Text) const
		{
			UE::TUniqueLock Lock(Mutex);
			return Algo::CountIf(Lines, [Text](const FString& Line) { return Line.Contains(Text, ESearchCase::CaseSensitive); });
		}

	private:
		mutable UE::FMutex Mutex;
		TArray<FString> Lines;
	};
}

TEST_CASE("Warning capture - keeps Warning and Error lines and passes every other line on", "[OnlineTracing][TestUtils]")
{
	FRecordingFeedback Outer;
	FFeedbackContext* const Saved = GWarn;
	GWarn = &Outer;
	ON_SCOPE_EXIT
	{
		GWarn = Saved;
	};
	int32 NumKept = 0;
	{
		TestUtils::FScopedWarningCapture Warnings;
		UE_LOGFMT(LogOnlineTracing, Display, "Capture test line at Display. Value=[{value}]", 1);
		UE_LOGFMT(LogOnlineTracing, Warning, "Capture test line at Warning. Value=[{value}]", 2);
		GWarn->Serialize(TEXT("Capture test line at Warning with a time"), ELogVerbosity::Warning, NAME_None, 1.0);
		NumKept = Warnings.GetLines().Num();
		CHECK(Warnings.CountLinesWith(TEXT("at Warning")) == 2);
		CHECK(Warnings.CountLinesWith(TEXT("with a time")) == 1);
	}
	CHECK(NumKept == 2);
	CHECK(Outer.CountLinesWith(TEXT("Capture test line at Display")) == 1);
	CHECK(Outer.CountLinesWith(TEXT("Capture test line at Warning")) == 0);
}

TEST_CASE("Warning capture - takes the lines of every thread, since GWarn is process-wide", "[OnlineTracing][TestUtils]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::RunOnOtherThread([]()
	{
		UE_LOGFMT(LogOnlineTracing, Warning, "Capture test line from another thread. Value=[{value}]", 3);
	});
	CHECK(Warnings.CountLinesWith(TEXT("Capture test line from another thread")) == 1);
}

TEST_CASE("Start barrier - a thread that arrives after another gave up waiting does not make the barrier count as held", "[OnlineTracing][TestUtils]")
{
	TestUtils::FStartBarrier Barrier(2, FTimespan::FromMilliseconds(10));
	// No other thread arrives, so this arrival gives up; the next one comes too late.
	Barrier.Arrive();
	Barrier.Arrive();
	CHECK_FALSE(Barrier.AllArrived());
}

TEST_CASE("Registry - logs under the one LogOnlineTracing category the interface module exports", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
	TestUtils::FScopedWarningCapture Warnings;
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("first")).IsValid());
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("second")).IsValid());

	CHECK(LogOnlineTracing.GetCategoryName() == FName(TEXT("LogOnlineTracing")));
	REQUIRE(Warnings.GetCategories().Num() == 1);
	CHECK(Warnings.GetCategories()[0] == LogOnlineTracing.GetCategoryName());
}

TEST_CASE("Registry - a name registers once and keeps a copy of its text", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	ANSICHAR Buffer[] = "online.join";
	const FAnsiStringView Name(Buffer, UE_ARRAY_COUNT(Buffer) - 1);

	const FEventNameId Id = Registry.RegisterEventName(Name);
	REQUIRE(Id.IsValid());
	CHECK(Registry.RegisterEventName(Name) == Id);
	CHECK(Registry.Find<ETraceNamePartition::EventName>(ANSITEXTVIEW("online.join")) == Id);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 1);
	CHECK(Registry.GetNumBytes(ETraceNamePartition::EventName) == 11);

	// The caller's text may go, as a module's may unload: the registry kept its own copy.
	Buffer[0] = 'X';
	const FAnsiStringView Resolved = Registry.Resolve(Id);
	CHECK(IsText(Resolved, ANSITEXTVIEW("online.join")));
	CHECK(Resolved.GetData() != Buffer);
	CHECK_FALSE(Registry.Find<ETraceNamePartition::EventName>(ANSITEXTVIEW("Xnline.join")).IsValid());

	// Compared exactly: another case is another name.
	const FEventNameId Upper = Registry.RegisterEventName(ANSITEXTVIEW("Online.Join"));
	REQUIRE(Upper.IsValid());
	CHECK_FALSE(Upper == Id);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 2);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 0);
}

TEST_CASE("Registry - each partition holds its own names, ids and counts", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	const FAnsiStringView Name = ANSITEXTVIEW("registry.count");

	const FSpanNameId SpanId = Registry.RegisterSpanName(Name);
	const FEventNameId EventId = Registry.RegisterEventName(Name);
	const FErrorCodeId CodeId = Registry.RegisterErrorCode(Name);
	const FAttributeKeyId KeyId = Registry.RegisterAttributeKey(RegistryCount);
	const FScopeNameId ScopeId = Registry.RegisterScopeName(Name);
	REQUIRE(SpanId.IsValid());
	REQUIRE(EventId.IsValid());
	REQUIRE(CodeId.IsValid());
	REQUIRE(KeyId.IsValid());
	REQUIRE(ScopeId.IsValid());

	// The span name partition holds "unregistered" first, so its first name takes the next id.
	CHECK(SpanId.GetValue() == FTraceNameRegistry::UnregisteredSpanNameId.GetValue() + 1);
	CHECK(EventId.GetValue() == 1);
	CHECK(CodeId.GetValue() == 1);
	CHECK(KeyId.GetValue() == 1);
	CHECK(ScopeId.GetValue() == 1);
	CHECK(IsText(Registry.Resolve(ScopeId), Name));
	for (const ETraceNamePartition Partition : AllPartitions)
	{
		CHECK(Registry.GetNumEntries(Partition) == 1);
		CHECK(IsFound(Registry, Partition, Name));
		CHECK_FALSE(IsFound(Registry, Partition, ANSITEXTVIEW("registry.other")));
	}

	EAttributeType Type = EAttributeType::Bool;
	EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
	REQUIRE(Registry.ResolveAttributeKey(KeyId, Type, Sensitivity));
	CHECK(Type == EAttributeType::Int64);
	CHECK(Sensitivity == EAttributeSensitivity::None);
	CHECK(IsText(Registry.Resolve(KeyId), Name));

	const FAttributeKeyId LabelId = Registry.RegisterAttributeKey(RegistryLabel);
	REQUIRE(LabelId.IsValid());
	REQUIRE(Registry.ResolveAttributeKey(LabelId, Type, Sensitivity));
	CHECK(Type == EAttributeType::String);
	CHECK(Sensitivity == EAttributeSensitivity::Pii);
	CHECK(Registry.RegisterAttributeKey(RegistryLabel) == LabelId);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::AttributeKey) == 2);
}

TEST_CASE("Registry - a full partition refuses a name, counts each refusal and warns once", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(2, 64));
	TestUtils::FScopedWarningCapture Warnings;

	for (const ETraceNamePartition Partition : { ETraceNamePartition::EventName, ETraceNamePartition::ErrorCode, ETraceNamePartition::ScopeName })
	{
		const uint16 First = RegisterIn(Registry, Partition, ANSITEXTVIEW("first"));
		const uint16 Second = RegisterIn(Registry, Partition, ANSITEXTVIEW("second"));
		REQUIRE(First != 0);
		REQUIRE(Second != 0);
		CHECK(Registry.GetMaxEntries(Partition) == 2);
		CHECK(Registry.GetNumEntries(Partition) == 2);

		CHECK(RegisterIn(Registry, Partition, ANSITEXTVIEW("third")) == 0);
		CHECK(RegisterIn(Registry, Partition, ANSITEXTVIEW("fourth")) == 0);
		CHECK(Registry.GetNumDropped(Partition) == 2);
		CHECK(Registry.GetNumEntries(Partition) == 2);
		CHECK_FALSE(IsFound(Registry, Partition, ANSITEXTVIEW("third")));

		// A name already held is still found and registered: the write that needs no new entry is never dropped.
		CHECK(RegisterIn(Registry, Partition, ANSITEXTVIEW("first")) == First);
		CHECK(Registry.GetNumDropped(Partition) == 2);
	}

	CHECK(Registry.RegisterAttributeKey(RegistryCount).IsValid());
	CHECK(Registry.RegisterAttributeKey(RegistryLabel).IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(RegistrySecret).IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::AttributeKey) == 1);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::AttributeKey) == 2);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 0);

	// One Warning for each partition that filled, however many names it then refused.
	CHECK(Warnings.GetLines().Num() == 4);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[Entries]")) == 4);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][partition_full] Partition=[EventName]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][partition_full] Partition=[ErrorCode]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][partition_full] Partition=[ScopeName]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][partition_full] Partition=[AttributeKey]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("MaxEntries=[2], MaxBytes=[64]")) == 4);
}

TEST_CASE("Registry - a partition whose text bytes are used up refuses a longer name, and warns once for bytes and once for entries", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(3, 10));
	TestUtils::FScopedWarningCapture Warnings;

	CHECK(Registry.GetMaxBytes(ETraceNamePartition::EventName) == 10);
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("abcdef")).IsValid());
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("ghijk")).IsValid());
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("lmnop")).IsValid());
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[Bytes]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("BytesLeft=[4], NameLength=[5]")) == 1);

	// Shorter names still fit, until the entries run out, which is a reason of its own.
	CHECK(Registry.RegisterEventName(ANSITEXTVIEW("ghi")).IsValid());
	CHECK(Registry.RegisterEventName(ANSITEXTVIEW("j")).IsValid());
	CHECK(Registry.GetNumBytes(ETraceNamePartition::EventName) == 10);
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("k")).IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 3);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 3);
	CHECK(Warnings.GetLines().Num() == 2);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[Entries]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[EventName]")) == 2);
}

TEST_CASE("Registry - a partition whose entries run out after a refusal for bytes warns for entries, even for a name that refusal covers", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(2, 10));
	TestUtils::FScopedWarningCapture Warnings;

	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("abcdef")).IsValid());
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("ghijk")).IsValid());
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("lm")).IsValid());
	// As long as the name refused for bytes, so that refusal covers it, though the entries are what ran out.
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("nopqr")).IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 2);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[Bytes]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][partition_full] Partition=[EventName]")) == 1);
	CHECK(Warnings.GetLines().Num() == 2);
}

TEST_CASE("Registry - a name another thread registers into the last entry or bytes after the first search misses is found, not refused", "[OnlineTracing][Registry]")
{
	// The hook stands in for the other thread: it registers the same name between the first search and the room check.
	const FTraceNameRegistry::FAfterMissHookForTest RegisterSameName = [](FTraceNameRegistry& InRegistry, const ETraceNamePartition InPartition, const FAnsiStringView InName)
	{
		RegisterIn(InRegistry, InPartition, InName);
	};
	// Two entries, the second taken by the race; then room for one more name's bytes, taken by the race.
	for (const FTraceNameRegistryConfig& Config : { MakeTinyConfig(2, 64), MakeTinyConfig(8, 10) })
	{
		FTraceNameRegistry Registry(Config);
		TestUtils::FScopedWarningCapture Warnings;
		for (const ETraceNamePartition Partition : { ETraceNamePartition::EventName, ETraceNamePartition::ErrorCode, ETraceNamePartition::ScopeName })
		{
			REQUIRE(RegisterIn(Registry, Partition, ANSITEXTVIEW("first")) != 0);
			Registry.AfterMissHookForTest = RegisterSameName;
			const uint16 Raced = RegisterIn(Registry, Partition, ANSITEXTVIEW("raced"));
			CHECK(Registry.AfterMissHookForTest == nullptr);
			CHECK(Raced != 0);
			CHECK(RegisterIn(Registry, Partition, ANSITEXTVIEW("raced")) == Raced);
			CHECK(Registry.GetNumEntries(Partition) == 2);
			CHECK(Registry.GetNumDropped(Partition) == 0);
		}
		CHECK(Warnings.GetLines().IsEmpty());
	}
}

TEST_CASE("Registry - a span name refused for entries or for bytes is refused again on every start, each refusal counted, and warns once per reason", "[OnlineTracing][Registry]")
{
	SECTION("Entries")
	{
		FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
		TestUtils::FScopedWarningCapture Warnings;
		REQUIRE(Registry.RegisterSpanName(ANSITEXTVIEW("kept")) != FTraceNameRegistry::UnregisteredSpanNameId);
		for (int32 Index = 0; Index < 3; ++Index)
		{
			CHECK(Registry.RegisterSpanName(ANSITEXTVIEW("refused")) == FTraceNameRegistry::UnregisteredSpanNameId);
		}
		CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 3);
		CHECK(Registry.GetNumUnregisteredSpans() == 3);
		CHECK(Registry.GetNumEntries(ETraceNamePartition::SpanName) == 1);
		CHECK(Warnings.CountLinesWith(TEXT("Reason=[Entries]")) == 1);
		CHECK(Warnings.GetLines().Num() == 1);
	}
	SECTION("Bytes")
	{
		FTraceNameRegistry Registry(MakeTinyConfig(8, 6));
		TestUtils::FScopedWarningCapture Warnings;
		REQUIRE(Registry.RegisterSpanName(ANSITEXTVIEW("kept")) != FTraceNameRegistry::UnregisteredSpanNameId);
		for (int32 Index = 0; Index < 3; ++Index)
		{
			CHECK(Registry.RegisterSpanName(ANSITEXTVIEW("refused")) == FTraceNameRegistry::UnregisteredSpanNameId);
		}
		// A name that still fits the bytes left registers.
		CHECK(Registry.RegisterSpanName(ANSITEXTVIEW("ab")) != FTraceNameRegistry::UnregisteredSpanNameId);
		CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 3);
		CHECK(Registry.GetNumUnregisteredSpans() == 3);
		CHECK(Registry.GetNumBytes(ETraceNamePartition::SpanName) == 6);
		CHECK(Warnings.CountLinesWith(TEXT("Reason=[Bytes]")) == 1);
		CHECK(Warnings.CountLinesWith(TEXT("BytesLeft=[2], NameLength=[7]")) == 1);
		CHECK(Warnings.GetLines().Num() == 1);
	}
}

TEST_CASE("Registry - error.type is the error code's: an attribute key with that name, in any case, is refused, counted and warned once", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(8, 256));
	TestUtils::FScopedWarningCapture Warnings;
	const FRuntimeAttributeKey ErrorType(ANSITEXTVIEW("error.type"));
	const FRuntimeAttributeKey OtherCase(ANSITEXTVIEW("Error.Type"));
	CHECK_FALSE(Registry.RegisterAttributeKey(ErrorType).IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(ErrorType).IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(OtherCase).IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::AttributeKey) == 3);
	CHECK_FALSE(IsFound(Registry, ETraceNamePartition::AttributeKey, ANSITEXTVIEW("error.type")));
	CHECK_FALSE(IsFound(Registry, ETraceNamePartition::AttributeKey, ANSITEXTVIEW("Error.Type")));
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[Reserved]")) == 1);
}

TEST_CASE("Registry - a name that is empty, too long or not printable ASCII is refused and counted", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	TestUtils::FScopedWarningCapture Warnings;
	TArray<ANSICHAR> TooLong;
	TooLong.Init('a', FTraceNameRegistry::MaxNameLength + 1);

	CHECK_FALSE(Registry.RegisterEventName(FAnsiStringView()).IsValid());
	CHECK_FALSE(Registry.RegisterEventName(ToView(TooLong)).IsValid());
	CHECK_FALSE(Registry.RegisterErrorCode(ANSITEXTVIEW("bad\ttab")).IsValid());
	CHECK_FALSE(Registry.RegisterErrorCode(ANSITEXTVIEW("caf\xe9")).IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 2);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::ErrorCode) == 2);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 0);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::ErrorCode) == 0);

	TooLong.Pop();
	CHECK(Registry.RegisterEventName(ToView(TooLong)).IsValid());
	CHECK(Registry.RegisterErrorCode(ANSITEXTVIEW(" ~")).IsValid());

	// A name is a literal, so an invalid one is a bug: logged once per partition, with the first one's length.
	CHECK(Warnings.GetLines().Num() == 2);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[InvalidName]")) == 2);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][name_refused] Partition=[EventName], NameLength=[0]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][name_refused] Partition=[ErrorCode], NameLength=[7]")) == 1);
}

TEST_CASE("Registry - a span name that cannot register is recorded as unregistered and counted", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
	TestUtils::FScopedWarningCapture Warnings;

	CHECK(IsText(Registry.Resolve(FTraceNameRegistry::UnregisteredSpanNameId), ANSITEXTVIEW("unregistered")));
	CHECK(Registry.GetNumEntries(ETraceNamePartition::SpanName) == 0);

	const FSpanNameId Kept = Registry.RegisterSpanName(ANSITEXTVIEW("Span.Kept"));
	REQUIRE(Kept.IsValid());
	CHECK_FALSE(Kept == FTraceNameRegistry::UnregisteredSpanNameId);

	CHECK(Registry.RegisterSpanName(ANSITEXTVIEW("Span.Refused")) == FTraceNameRegistry::UnregisteredSpanNameId);
	CHECK(Registry.RegisterSpanName(FAnsiStringView()) == FTraceNameRegistry::UnregisteredSpanNameId);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 2);
	CHECK(Registry.GetNumUnregisteredSpans() == 2);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::SpanName) == 1);

	// A span that is itself named "unregistered" takes the reserved id, and nothing is refused.
	CHECK(Registry.RegisterSpanName(ANSITEXTVIEW("unregistered")) == FTraceNameRegistry::UnregisteredSpanNameId);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 2);
	CHECK(Registry.GetNumUnregisteredSpans() == 2);
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[SpanName]")) == 2);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[Entries]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Reason=[InvalidName]")) == 1);
	CHECK(Warnings.GetLines().Num() == 2);
}

TEST_CASE("Registry - a key redeclared with another type or privacy class registers once, is counted and warned once per name", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	TestUtils::FScopedWarningCapture Warnings;

	const FAttributeKeyId Id = Registry.RegisterAttributeKey(RedeclaredInt);
	REQUIRE(Id.IsValid());
	// No id for a redeclaration, so a provider drops its writes.
	CHECK_FALSE(Registry.RegisterAttributeKey(RedeclaredString).IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(RedeclaredPii).IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(RedeclaredString).IsValid());
	CHECK(Registry.GetNumKeyConflicts() == 3);
	CHECK(Registry.RegisterAttributeKey(RedeclaredInt) == Id);
	CHECK(Registry.GetNumKeyConflicts() == 3);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::AttributeKey) == 1);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::AttributeKey) == 0);

	EAttributeType Type = EAttributeType::Bool;
	EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
	REQUIRE(Registry.ResolveAttributeKey(Id, Type, Sensitivity));
	CHECK(Type == EAttributeType::Int64);
	CHECK(Sensitivity == EAttributeSensitivity::None);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][key_redeclaration_refused] Kept=[Registered], Key=[registry.redeclared], Type=[String], Sensitivity=[None], Shape=[Identifier], MaxBytes=[4096], RegisteredType=[Int64], RegisteredSensitivity=[None], RegisteredShape=[Scalar], RegisteredMaxBytes=[0]")) == 1);

	// Every write through a cache that holds the refusal counts, not only the registration.
	FTraceNameCache Cache;
	CHECK_FALSE(Cache.GetAttributeKey(Registry, RedeclaredPii).IsValid());
	CHECK_FALSE(Cache.GetAttributeKey(Registry, RedeclaredPii).IsValid());
	CHECK(Cache.GetNumMisses() == 1);
	CHECK(Registry.GetNumKeyConflicts() == 5);

	REQUIRE(Registry.RegisterAttributeKey(OtherPii).IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(OtherSensitive).IsValid());
	CHECK(Registry.GetNumKeyConflicts() == 6);
	CHECK(Warnings.GetLines().Num() == 2);
	CHECK(Warnings.CountLinesWith(TEXT("registry.other")) == 1);

	// A new epoch forgets which name was reported, and whichever declaration registers first is kept.
	Registry.StartNewEpoch();
	const FAttributeKeyId StringId = Registry.RegisterAttributeKey(RedeclaredString);
	REQUIRE(StringId.IsValid());
	CHECK_FALSE(Registry.RegisterAttributeKey(RedeclaredInt).IsValid());
	CHECK(Registry.GetNumKeyConflicts() == 1);
	CHECK(Warnings.GetLines().Num() == 3);
	CHECK(Warnings.CountLinesWith(TEXT("registry.redeclared")) == 2);
}

TEST_CASE("Registry - each write through a cached refused name is counted", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
	TestUtils::FScopedWarningCapture Warnings;
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("first")).IsValid());
	REQUIRE(Registry.RegisterAttributeKey(RedeclaredInt).IsValid());

	FTraceNameCache EventCache;
	FTraceNameCache FullKeyCache;
	FTraceNameCache ConflictCache;
	for (int32 Write = 0; Write < 3; ++Write)
	{
		CHECK_FALSE(EventCache.GetEventName(Registry, ANSITEXTVIEW("second")).IsValid());
		CHECK_FALSE(FullKeyCache.GetAttributeKey(Registry, RegistryLabel).IsValid());
		CHECK_FALSE(ConflictCache.GetAttributeKey(Registry, RedeclaredPii).IsValid());
	}
	CHECK(EventCache.GetNumMisses() == 1);
	CHECK(FullKeyCache.GetNumMisses() == 1);
	CHECK(ConflictCache.GetNumMisses() == 1);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 3);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::AttributeKey) == 3);
	CHECK(Registry.GetNumKeyConflicts() == 3);

	// A cached id that was given is not counted.
	FTraceNameCache KeptCache;
	CHECK(KeptCache.GetEventName(Registry, ANSITEXTVIEW("first")).IsValid());
	CHECK(KeptCache.GetEventName(Registry, ANSITEXTVIEW("first")).IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 3);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 0);
	CHECK(Warnings.GetLines().Num() == 3);
}

TEST_CASE("Registry - an id beyond the partition's entries is refused and counted", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	const FEventNameId EventId = Registry.RegisterEventName(ANSITEXTVIEW("event.one"));
	const FAttributeKeyId KeyId = Registry.RegisterAttributeKey(RegistryCount);
	REQUIRE(EventId.GetValue() == 1);
	REQUIRE(KeyId.GetValue() == 1);

	CHECK(Registry.Resolve(FTraceNameIdTestAccess::Make<ETraceNamePartition::EventName>(2)).IsEmpty());
	CHECK(Registry.GetNumRefusedIds() == 1);
	// No id, which a refused name gets, resolves to nothing and is not an unknown id.
	CHECK(Registry.Resolve(FEventNameId()).IsEmpty());
	CHECK(Registry.GetNumRefusedIds() == 1);
	// Valid in the event name partition, beyond the error code one.
	CHECK(Registry.Resolve(FTraceNameIdTestAccess::Make<ETraceNamePartition::ErrorCode>(EventId.GetValue())).IsEmpty());
	CHECK(Registry.GetNumRefusedIds() == 2);
	CHECK(Registry.Resolve(FTraceNameIdTestAccess::Make<ETraceNamePartition::SpanName>(2)).IsEmpty());
	CHECK(Registry.GetNumRefusedIds() == 3);

	EAttributeType Type = EAttributeType::Bool;
	EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
	CHECK_FALSE(Registry.ResolveAttributeKey(FTraceNameIdTestAccess::Make<ETraceNamePartition::AttributeKey>(2), Type, Sensitivity));
	CHECK(Registry.GetNumRefusedIds() == 4);
	CHECK_FALSE(Registry.ResolveAttributeKey(FAttributeKeyId(), Type, Sensitivity));
	CHECK(Registry.GetNumRefusedIds() == 4);
	CHECK(Type == EAttributeType::Bool);
	CHECK(Sensitivity == EAttributeSensitivity::Unclassified);

	CHECK(IsText(Registry.Resolve(EventId), ANSITEXTVIEW("event.one")));
	CHECK(Registry.ResolveAttributeKey(KeyId, Type, Sensitivity));
	CHECK(Registry.GetNumRefusedIds() == 4);
}

TEST_CASE("Registry - a new epoch empties every partition and zeroes every count, freeing nothing", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
	TestUtils::FScopedWarningCapture Warnings;
	const SIZE_T AllocatedBytes = Registry.GetAllocatedBytes();
	REQUIRE(AllocatedBytes > 0);

	REQUIRE(Registry.RegisterSpanName(ANSITEXTVIEW("Span.Before")).IsValid());
	const FEventNameId EventBefore = Registry.RegisterEventName(ANSITEXTVIEW("event.before"));
	REQUIRE(EventBefore.IsValid());
	REQUIRE(Registry.RegisterAttributeKey(RegistryCount).IsValid());
	REQUIRE(Registry.RegisterScopeName(ANSITEXTVIEW("Scope.Before")).IsValid());
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("event.refused")).IsValid());
	CHECK(Registry.RegisterSpanName(ANSITEXTVIEW("Span.Refused")) == FTraceNameRegistry::UnregisteredSpanNameId);
	CHECK(Registry.Resolve(FTraceNameIdTestAccess::Make<ETraceNamePartition::ErrorCode>(1)).IsEmpty());
	REQUIRE(Warnings.GetLines().Num() == 2);
	const uint32 EpochBefore = Registry.GetEpoch();
	const ANSICHAR* const ReservedText = Registry.Resolve(FTraceNameRegistry::UnregisteredSpanNameId).GetData();
	const ANSICHAR* const EventText = Registry.Resolve(EventBefore).GetData();

	Registry.StartNewEpoch();

	CHECK(Registry.GetEpoch() != EpochBefore);
	CHECK(Registry.GetAllocatedBytes() == AllocatedBytes);
	// Nothing was freed and allocated again: the text lives where it did.
	CHECK(Registry.Resolve(FTraceNameRegistry::UnregisteredSpanNameId).GetData() == ReservedText);
	for (const ETraceNamePartition Partition : AllPartitions)
	{
		CHECK(Registry.GetNumEntries(Partition) == 0);
		CHECK(Registry.GetNumBytes(Partition) == 0);
		CHECK(Registry.GetNumDropped(Partition) == 0);
	}
	CHECK(Registry.GetNumUnregisteredSpans() == 0);
	CHECK(Registry.GetNumRefusedIds() == 0);
	CHECK(Registry.GetNumKeyConflicts() == 0);
	CHECK_FALSE(Registry.Find<ETraceNamePartition::EventName>(ANSITEXTVIEW("event.before")).IsValid());
	CHECK(IsText(Registry.Resolve(FTraceNameRegistry::UnregisteredSpanNameId), ANSITEXTVIEW("unregistered")));

	// The storage is used again from its start, and a full partition warns again in the new epoch.
	CHECK(Registry.RegisterEventName(ANSITEXTVIEW("event.after")) == EventBefore);
	CHECK(IsText(Registry.Resolve(EventBefore), ANSITEXTVIEW("event.after")));
	CHECK(Registry.Resolve(EventBefore).GetData() == EventText);
	CHECK_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("event.refused")).IsValid());
	CHECK(Warnings.GetLines().Num() == 3);
}

TEST_CASE("Registry - a call-site cache misses once after a new epoch, and not after a provider change", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	FTraceNameCache Cache;

	const FEventNameId Id = Cache.GetEventName(Registry, ANSITEXTVIEW("cached.event"));
	REQUIRE(Id.IsValid());
	CHECK(Cache.GetNumMisses() == 1);
	CHECK(Cache.GetEventName(Registry, ANSITEXTVIEW("cached.event")) == Id);
	CHECK(Cache.GetNumMisses() == 1);

	Registry.StartNewEpoch();
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("taken.first")).GetValue() == 1);
	const FEventNameId AfterEpoch = Cache.GetEventName(Registry, ANSITEXTVIEW("cached.event"));
	CHECK(Cache.GetNumMisses() == 2);
	CHECK(AfterEpoch.GetValue() == 2);
	CHECK(IsText(Registry.Resolve(AfterEpoch), ANSITEXTVIEW("cached.event")));
	CHECK(Cache.GetEventName(Registry, ANSITEXTVIEW("cached.event")) == AfterEpoch);
	CHECK(Cache.GetNumMisses() == 2);

	const uint32 EpochBefore = Registry.GetEpoch();
	FTraceNameRegistry& Process = FTraceNameRegistry::Get();
	const uint32 ProcessEpochBefore = Process.GetEpoch();
	const auto ProcessEventsBefore = Process.GetNumEntries(ETraceNamePartition::EventName);
	{
		// Ids do not change with the provider, so installing one leaves the epoch and the cached id alone.
		Test::FScopedTestTraceProvider Provider;
		CHECK(Process.GetEpoch() == ProcessEpochBefore);
		CHECK(Registry.GetEpoch() == EpochBefore);
		CHECK(Cache.GetEventName(Registry, ANSITEXTVIEW("cached.event")) == AfterEpoch);
		CHECK(Cache.GetNumMisses() == 2);
	}

	{
		Test::FFakeTraceProvider Fake;
		CHECK(Process.GetEpoch() == ProcessEpochBefore);
	}

	// Nor does removing one.
	CHECK(Process.GetEpoch() == ProcessEpochBefore);
	CHECK(Process.GetNumEntries(ETraceNamePartition::EventName) >= ProcessEventsBefore);
	CHECK(Registry.GetEpoch() == EpochBefore);
	CHECK(Cache.GetEventName(Registry, ANSITEXTVIEW("cached.event")) == AfterEpoch);
	CHECK(Cache.GetNumMisses() == 2);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 2);
}

TEST_CASE("Registry - a call-site cache used with a second registry looks the name up again", "[OnlineTracing][Registry]")
{
	FTraceNameCache Cache;
	FTraceNameRegistry RegistryA;
	REQUIRE(RegistryA.RegisterEventName(ANSITEXTVIEW("a.one")).IsValid());
	REQUIRE(RegistryA.RegisterEventName(ANSITEXTVIEW("a.two")).IsValid());
	const FEventNameId IdInA = Cache.GetEventName(RegistryA, ANSITEXTVIEW("online.join"));
	REQUIRE(IdInA.IsValid());

	FTraceNameRegistry RegistryB;
	REQUIRE(RegistryB.RegisterEventName(ANSITEXTVIEW("b.one")).IsValid());
	REQUIRE(RegistryB.RegisterEventName(ANSITEXTVIEW("b.two")).IsValid());
	REQUIRE(RegistryB.RegisterEventName(ANSITEXTVIEW("b.three")).IsValid());
	CHECK(RegistryA.GetEpoch() != RegistryB.GetEpoch());

	const FEventNameId IdInB = Cache.GetEventName(RegistryB, ANSITEXTVIEW("online.join"));
	CHECK(Cache.GetNumMisses() == 2);
	CHECK(IsText(RegistryB.Resolve(IdInB), ANSITEXTVIEW("online.join")));

	// A new epoch takes an epoch no registry has had, so it never matches one cached in another registry.
	const uint32 EpochOfA = RegistryA.GetEpoch();
	RegistryB.StartNewEpoch();
	CHECK(RegistryB.GetEpoch() != EpochOfA);
	CHECK(RegistryB.GetEpoch() != 0);
	FTraceNameRegistry RegistryC;
	CHECK(RegistryC.GetEpoch() != RegistryB.GetEpoch());
	CHECK(RegistryC.GetEpoch() != EpochOfA);
}

// Error codes are run-time text, so a call-site cache, which keeps the first name it is given, has no getter for them.
template <typename CacheType>
constexpr bool HasErrorCodeGetter = requires(CacheType& Cache, FTraceNameRegistry& Registry) { Cache.GetErrorCode(Registry, FAnsiStringView()); };
static_assert(!HasErrorCodeGetter<FTraceNameCache>);

TEST_CASE("Registry - each error code registers under its own id", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	const FErrorCodeId First = Registry.RegisterErrorCode(ANSITEXTVIEW("http.no_response"));
	const FErrorCodeId Second = Registry.RegisterErrorCode(ANSITEXTVIEW("account.invalid_token"));
	REQUIRE(First.IsValid());
	CHECK(Registry.RegisterErrorCode(ANSITEXTVIEW("http.no_response")) == First);
	CHECK(Second != First);
	CHECK(IsText(Registry.Resolve(Second), ANSITEXTVIEW("account.invalid_token")));
}

TEST_CASE("Registry - an id another thread cached resolves on every thread", "[OnlineTracing][Registry][Threads]")
{
	// Discriminates only on weakly ordered hardware, where a relaxed cache lets a reader see an id before its entry.
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumNames = 256;
	constexpr int32 NumReaders = 3;
	FTraceNameRegistry Registry;
	const TArray<TArray<ANSICHAR>> Names = MakeNames(ANSITEXTVIEW("cached.across"), NumNames);
	FTraceNameCache Caches[NumNames];
	std::atomic<int32> NumWritten = 0;
	std::atomic<int32> NumStarted = 0;
	std::atomic<int32> NumWrong = 0;
	std::atomic<int32> NumResolved = 0;
	const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Reader = 0; Reader < NumReaders; ++Reader)
		{
			Threads.Emplace([&Registry, &Names, &Caches, &NumWritten, &NumStarted, &NumWrong, &NumResolved, GiveUpAt]()
			{
				NumStarted.fetch_add(1);
				while (FPlatformTime::Seconds() < GiveUpAt)
				{
					// Relaxed, so this load gives the reader no ordering with the writer's inserts: only the cache can.
					const int32 Written = NumWritten.load(std::memory_order_relaxed);
					for (int32 Index = 0; Index < Written; ++Index)
					{
						const FEventNameId Id = Caches[Index].GetEventName(Registry, ToView(Names[Index]));
						NumWrong.fetch_add(IsText(Registry.Resolve(Id), ToView(Names[Index])) ? 0 : 1, std::memory_order_relaxed);
						NumResolved.fetch_add(1, std::memory_order_relaxed);
					}
					if (Written == NumNames)
					{
						break;
					}
				}
			});
		}
		Threads.Emplace([&Registry, &Names, &Caches, &NumWritten, &NumStarted, GiveUpAt]()
		{
			while (NumStarted.load() < NumReaders && FPlatformTime::Seconds() < GiveUpAt)
			{
				FPlatformProcess::Yield();
			}
			for (int32 Index = 0; Index < NumNames; ++Index)
			{
				Caches[Index].GetEventName(Registry, ToView(Names[Index]));
				NumWritten.store(Index + 1, std::memory_order_relaxed);
			}
		});
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}

	CHECK(NumStarted.load() == NumReaders);
	CHECK(NumWritten.load() == NumNames);
	CHECK(NumResolved.load() >= NumNames);
	CHECK(NumWrong.load() == 0);
	CHECK(Registry.GetNumRefusedIds() == 0);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == NumNames);
}

TEST_CASE("Registry - each kind of call-site cache returns the id its partition gives", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry;
	FTraceNameCache SpanCache;
	FTraceNameCache EventCache;
	FTraceNameCache KeyCache;

	const FSpanNameId SpanId = SpanCache.GetSpanName(Registry, ANSITEXTVIEW("Span.Cached"));
	const FEventNameId EventId = EventCache.GetEventName(Registry, ANSITEXTVIEW("event.cached"));
	const FAttributeKeyId KeyId = KeyCache.GetAttributeKey(Registry, RegistryLabel);
	CHECK(SpanId == Registry.Find<ETraceNamePartition::SpanName>(ANSITEXTVIEW("Span.Cached")));
	CHECK(EventId == Registry.Find<ETraceNamePartition::EventName>(ANSITEXTVIEW("event.cached")));
	CHECK(KeyId == Registry.Find<ETraceNamePartition::AttributeKey>(ANSITEXTVIEW("registry.label")));
	CHECK(SpanId.IsValid());
	CHECK(EventId.IsValid());
	CHECK(KeyId.IsValid());
	CHECK(SpanCache.GetSpanName(Registry, ANSITEXTVIEW("Span.Cached")) == SpanId);
	CHECK(EventCache.GetEventName(Registry, ANSITEXTVIEW("event.cached")) == EventId);
	CHECK(KeyCache.GetAttributeKey(Registry, RegistryLabel) == KeyId);
	CHECK(SpanCache.GetNumMisses() == 1);
	CHECK(EventCache.GetNumMisses() == 1);
	CHECK(KeyCache.GetNumMisses() == 1);
}

TEST_CASE("Registry - a cached unregistered span name counts every span but registers once", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
	TestUtils::FScopedWarningCapture Warnings;
	REQUIRE(Registry.RegisterSpanName(ANSITEXTVIEW("Span.Kept")).IsValid());

	FTraceNameCache Cache;
	for (int32 Index = 0; Index < 3; ++Index)
	{
		CHECK(Cache.GetSpanName(Registry, ANSITEXTVIEW("Span.Refused")) == FTraceNameRegistry::UnregisteredSpanNameId);
	}
	CHECK(Cache.GetNumMisses() == 1);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 1);
	CHECK(Registry.GetNumUnregisteredSpans() == 3);
	CHECK(Warnings.GetLines().Num() == 1);
}

TEST_CASE("Registry - the process-wide registry is one instance with the default caps, 3328 entries in about 132 KB", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry& Registry = FTraceNameRegistry::Get();
	CHECK(&FTraceNameRegistry::Get() == &Registry);

	const FTraceNameRegistryConfig Defaults;
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::SpanName) == Defaults.SpanNames.MaxEntries);
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::EventName) == Defaults.EventNames.MaxEntries);
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::AttributeKey) == Defaults.AttributeKeys.MaxEntries);
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::ErrorCode) == Defaults.ErrorCodes.MaxEntries);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::SpanName) == Defaults.SpanNames.MaxBytes);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::EventName) == Defaults.EventNames.MaxBytes);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::AttributeKey) == Defaults.AttributeKeys.MaxBytes);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::ErrorCode) == Defaults.ErrorCodes.MaxBytes);
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::ScopeName) == Defaults.ScopeNames.MaxEntries);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::ScopeName) == Defaults.ScopeNames.MaxBytes);
	CHECK(Defaults.ScopeNames.MaxEntries == 256);
	CHECK(Defaults.ScopeNames.MaxBytes == 4 * 1024);
	int32 NumEntries = 0;
	int32 NumBytes = 0;
	for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
	{
		NumEntries += Registry.GetMaxEntries(static_cast<ETraceNamePartition>(Index));
		NumBytes += Registry.GetMaxBytes(static_cast<ETraceNamePartition>(Index));
	}
	CHECK(NumEntries == 3328);
	CHECK(NumBytes == 92 * 1024);
	// At most 136 KiB as the allocator rounds that size: what it reserves, which is all the registry counts.
	CHECK(Registry.GetAllocatedBytes() > 128 * 1024);
	CHECK(Registry.GetAllocatedBytes() <= FMemory::QuantizeSize(136 * 1024, 16));
#if !PLATFORM_USES_FIXED_GMalloc_CLASS
	// An allocator that reserves large blocks in 16 KiB or 64 KiB pages rounds the same request up to its page.
	for (const SIZE_T Quantum : { SIZE_T(16 * 1024), SIZE_T(64 * 1024) })
	{
		CAPTURE(Quantum);
		TestUtils::FCountingMalloc::SetQuantum(Quantum);
		ON_SCOPE_EXIT
		{
			TestUtils::FCountingMalloc::SetQuantum(0);
		};
		const FTraceNameRegistry Paged(Defaults);
		CHECK(Paged.GetAllocatedBytes() % Quantum == 0);
		CHECK(Paged.GetAllocatedBytes() > 128 * 1024);
		CHECK(Paged.GetAllocatedBytes() <= FMemory::QuantizeSize(136 * 1024, 16));
	}
#endif
}

TEST_CASE("Registry - the process-wide registry starts a new epoch only while no provider is installed", "[OnlineTracing][Registry]")
{
	const uint32 ProcessEpochBefore = FTraceNameRegistry::Get().GetEpoch();
	// A holder made as the process-wide one is, so the real one, which later tests read, stays untouched.
	const TUniquePtr<FTraceNameRegistryHolder> Holder = FTraceNameRegistryTestAccess::MakeProcessWideHolder();
	FTraceNameRegistry& Registry = Holder->Get();
	// Marked as the real one is, so what this registry refuses, the real one refuses too.
	CHECK(FTraceNameRegistryTestAccess::IsProcessWide(FTraceNameRegistry::Get()));
	CHECK(FTraceNameRegistryTestAccess::IsProcessWide(Registry));
	REQUIRE(GetTraceProvider() == nullptr);
	const uint32 EpochBefore = Registry.GetEpoch();
	Registry.StartNewEpoch();
	CHECK(Registry.GetEpoch() != EpochBefore);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 0);

#if DO_CHECK
	// A provider may still be using ids from the registry, so emptying it under one is a bug.
	{
		Test::FScopedTestTraceProvider Provider;
		REQUIRE_CHECK(Registry.StartNewEpoch());
	}
#endif
	// Later tests read the process-wide registry: this one leaves it as it found it.
	CHECK(FTraceNameRegistry::Get().GetEpoch() == ProcessEpochBefore);
}

TEST_CASE("Registry - once a partition has refused a name for good, a later name it cannot take is refused without the insert lock", "[OnlineTracing][Registry][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	FTraceNameRegistry Registry(MakeTinyConfig(2, 8));
	TestUtils::FScopedWarningCapture Warnings;
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("e1")).IsValid());
	REQUIRE(Registry.RegisterEventName(ANSITEXTVIEW("e2")).IsValid());
	REQUIRE_FALSE(Registry.RegisterEventName(ANSITEXTVIEW("e3")).IsValid());
	REQUIRE(Registry.RegisterErrorCode(ANSITEXTVIEW("abcdef")).IsValid());
	REQUIRE_FALSE(Registry.RegisterErrorCode(ANSITEXTVIEW("abcdefgh")).IsValid());

	std::atomic<bool> bDone = false;
	FEventNameId FullEvent;
	FEventNameId KnownEvent;
	FErrorCodeId LongCode;
	TOptional<UE::TUniqueLock<UE::FMutex>> Lock;
	Lock.Emplace(FTraceNameRegistryTestAccess::GetInsertMutex(Registry));
	TestUtils::FJoinedThread Thread([&Registry, &bDone, &FullEvent, &KnownEvent, &LongCode]()
	{
		FullEvent = Registry.RegisterEventName(ANSITEXTVIEW("e4"));
		KnownEvent = Registry.RegisterEventName(ANSITEXTVIEW("e2"));
		LongCode = Registry.RegisterErrorCode(ANSITEXTVIEW("abcdefghij"));
		bDone = true;
	});
	const double GiveUpAt = FPlatformTime::Seconds() + 5.0;
	while (!bDone && FPlatformTime::Seconds() < GiveUpAt)
	{
		FPlatformProcess::Sleep(0.001f);
	}
	const bool bDoneUnderLock = bDone;
	Lock.Reset();
	Thread.Join();

	CHECK(bDoneUnderLock);
	CHECK_FALSE(FullEvent.IsValid());
	CHECK(KnownEvent.GetValue() == 2);
	CHECK_FALSE(LongCode.IsValid());
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 2);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::ErrorCode) == 2);
	CHECK(Warnings.GetLines().Num() == 2);
}

TEST_CASE("Registry - each cap is clamped to the range its ids can count, with one Warning per clamped cap", "[OnlineTracing][Registry]")
{
	FTraceNameRegistryConfig Config = MakeTinyConfig(0, -1);
	Config.EventNames = { FTraceNameRegistry::MaxPartitionEntries + 1, 64 };
	TestUtils::FScopedWarningCapture Warnings;
	FTraceNameRegistry Registry(Config);
	CHECK(Warnings.CountLinesWith(TEXT("[caps_clamped]")) == 9);
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[EventName], Cap=[MaxEntries], Given=[65535]")) == 1);

	CHECK(Registry.GetMaxEntries(ETraceNamePartition::SpanName) == 1);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::SpanName) == 1);
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::ErrorCode) == 1);
	CHECK(Registry.GetMaxEntries(ETraceNamePartition::EventName) == FTraceNameRegistry::MaxPartitionEntries);
	CHECK(Registry.GetMaxBytes(ETraceNamePartition::EventName) == 64);
	CHECK(Registry.RegisterErrorCode(ANSITEXTVIEW("e")).IsValid());
}

TEST_CASE("Registry - a holder logs the caps it clamped once the registry is made, so a log handler that calls Get does not wait", "[OnlineTracing][Registry]")
{
	FTraceNameRegistryHolder Holder;
	TestUtils::FScopedWarningCapture Warnings(TEXT("[caps_clamped]"));
	int32 NumGotConfigured = 0;
	// Called only with the lock free, so a regression fails the count rather than hanging.
	Warnings.SetOnTaken([&Holder, &NumGotConfigured]()
	{
		if (FTraceNameRegistryTestAccess::IsHolderLockFree(Holder))
		{
			NumGotConfigured += Holder.Get().GetMaxBytes(ETraceNamePartition::EventName) == 64 ? 1 : 0;
		}
	});
	REQUIRE(Holder.Configure(MakeTinyConfig(0, 64)));
	CHECK(Warnings.GetLines().Num() == NumTraceNamePartitions);
	CHECK(NumGotConfigured == NumTraceNamePartitions);
}

TEST_CASE("Registry - a call-site cache hit on a span really named unregistered counts no unregistered span", "[OnlineTracing][Registry]")
{
	FTraceNameRegistry Registry(MakeTinyConfig(1, 64));
	TestUtils::FScopedWarningCapture Warnings;
	REQUIRE(Registry.RegisterSpanName(ANSITEXTVIEW("Span.Kept")).IsValid());

	FTraceNameCache NamedCache;
	FTraceNameCache RefusedCache;
	for (int32 Index = 0; Index < 3; ++Index)
	{
		CHECK(NamedCache.GetSpanName(Registry, FTraceNameRegistry::UnregisteredSpanName) == FTraceNameRegistry::UnregisteredSpanNameId);
	}
	CHECK(NamedCache.GetNumMisses() == 1);
	CHECK(Registry.GetNumUnregisteredSpans() == 0);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::SpanName) == 0);

	for (int32 Index = 0; Index < 3; ++Index)
	{
		CHECK(RefusedCache.GetSpanName(Registry, ANSITEXTVIEW("Span.Refused")) == FTraceNameRegistry::UnregisteredSpanNameId);
	}
	CHECK(RefusedCache.GetNumMisses() == 1);
	CHECK(Registry.GetNumUnregisteredSpans() == 3);
	CHECK(Warnings.GetLines().Num() == 1);
}

TEST_CASE("Registry - lookups from other threads find every name while names are added", "[OnlineTracing][Registry][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumThreads = 4;
	constexpr int32 NumOwnNames = 96;
	constexpr int32 NumSharedNames = 64;
	FTraceNameRegistry Registry;
	REQUIRE(Registry.GetMaxEntries(ETraceNamePartition::EventName) >= NumThreads * NumOwnNames + NumSharedNames);

	TArray<TArray<TArray<ANSICHAR>>> OwnNames;
	for (int32 Thread = 0; Thread < NumThreads; ++Thread)
	{
		TAnsiStringBuilder<16> Prefix;
		Prefix << "thread" << Thread;
		OwnNames.Add(MakeNames(Prefix.ToView(), NumOwnNames));
	}
	const TArray<TArray<ANSICHAR>> SharedNames = MakeNames(ANSITEXTVIEW("shared"), NumSharedNames);

	TArray<TArray<FEventNameId>> OwnIds;
	TArray<TArray<FEventNameId>> SharedIds;
	OwnIds.SetNum(NumThreads);
	SharedIds.SetNum(NumThreads);
	for (TArray<FEventNameId>& Ids : SharedIds)
	{
		Ids.SetNum(NumSharedNames);
	}
	TestUtils::FStartBarrier Start(NumThreads + 1);
	std::atomic<int32> NumWritersDone = 0;
	std::atomic<int32> NumWrongText = 0;
	std::atomic<int32> NumFoundOthers = 0;
	std::atomic<int32> NumReaderFound = 0;
	std::atomic<int32> NumReaderWrong = 0;
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Thread = 0; Thread < NumThreads; ++Thread)
		{
			Threads.Emplace([&Registry, &OwnNames, &SharedNames, &OwnIds, &SharedIds, &Start, &NumWritersDone, &NumWrongText, &NumFoundOthers, Thread]()
			{
				Start.Arrive();
				for (int32 Index = 0; Index < NumOwnNames; ++Index)
				{
					OwnIds[Thread].Add(Registry.RegisterEventName(ToView(OwnNames[Thread][Index])));
					if (Index < NumSharedNames)
					{
						// Every thread registers the same shared names at about the same time, each in its own order.
						const int32 SharedIndex = (Index + Thread * 7) % NumSharedNames;
						SharedIds[Thread][SharedIndex] = Registry.RegisterEventName(ToView(SharedNames[SharedIndex]));
					}
					// Another thread's name may not be added yet; one that is found must read back as its own text.
					for (int32 Other = 0; Other < NumThreads; ++Other)
					{
						const FAnsiStringView Name = ToView(OwnNames[Other][Index]);
						const FEventNameId Found = Registry.Find<ETraceNamePartition::EventName>(Name);
						if (Found.IsValid())
						{
							NumFoundOthers.fetch_add(Other != Thread ? 1 : 0);
							NumWrongText.fetch_add(IsText(Registry.Resolve(Found), Name) ? 0 : 1);
						}
						else if (Other == Thread)
						{
							NumWrongText.fetch_add(1);
						}
					}
				}
				NumWritersDone.fetch_add(1);
			});
		}
		// A reader that registers nothing: every name it finds, another thread added, perhaps while it looked.
		Threads.Emplace([&Registry, &OwnNames, &Start, &NumWritersDone, &NumReaderFound, &NumReaderWrong]()
		{
			Start.Arrive();
			const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
			bool bLastPass = false;
			while (!bLastPass && FPlatformTime::Seconds() < GiveUpAt)
			{
				bLastPass = NumWritersDone.load() == NumThreads;
				for (const TArray<TArray<ANSICHAR>>& Names : OwnNames)
				{
					for (const TArray<ANSICHAR>& Name : Names)
					{
						const FEventNameId Found = Registry.Find<ETraceNamePartition::EventName>(ToView(Name));
						if (Found.IsValid())
						{
							NumReaderFound.fetch_add(bLastPass ? 1 : 0);
							NumReaderWrong.fetch_add(IsText(Registry.Resolve(Found), ToView(Name)) ? 0 : 1);
						}
					}
				}
			}
		});
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}

	REQUIRE(Start.AllArrived());
	CHECK(NumWritersDone.load() == NumThreads);
	CHECK(NumWrongText.load() == 0);
	CHECK(NumFoundOthers.load() > 0);
	CHECK(NumReaderWrong.load() == 0);
	CHECK(NumReaderFound.load() == NumThreads * NumOwnNames);
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == NumThreads * NumOwnNames + NumSharedNames);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == 0);
	CHECK(Registry.GetNumRefusedIds() == 0);
	TSet<uint16> Distinct;
	for (int32 Thread = 0; Thread < NumThreads; ++Thread)
	{
		REQUIRE(OwnIds[Thread].Num() == NumOwnNames);
		for (int32 Index = 0; Index < NumOwnNames; ++Index)
		{
			CHECK(OwnIds[Thread][Index].IsValid());
			CHECK(Registry.Find<ETraceNamePartition::EventName>(ToView(OwnNames[Thread][Index])) == OwnIds[Thread][Index]);
			Distinct.Add(OwnIds[Thread][Index].GetValue());
		}
	}
	CHECK(Distinct.Num() == NumThreads * NumOwnNames);
	for (int32 Index = 0; Index < NumSharedNames; ++Index)
	{
		const FEventNameId Expected = Registry.Find<ETraceNamePartition::EventName>(ToView(SharedNames[Index]));
		CHECK(Expected.IsValid());
		CHECK_FALSE(Distinct.Contains(Expected.GetValue()));
		for (int32 Thread = 0; Thread < NumThreads; ++Thread)
		{
			REQUIRE(SharedIds[Thread].Num() == NumSharedNames);
			CHECK(SharedIds[Thread][Index] == Expected);
		}
	}
}

TEST_CASE("Registry - threads registering past a partition's cap keep exactly the cap and warn once", "[OnlineTracing][Registry][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumThreads = 4;
	constexpr int32 NumNamesPerThread = 32;
	constexpr int32 Cap = 64;
	FTraceNameRegistry Registry(MakeTinyConfig(Cap, 4096));
	TestUtils::FScopedWarningCapture Warnings;

	TArray<TArray<TArray<ANSICHAR>>> Names;
	for (int32 Thread = 0; Thread < NumThreads; ++Thread)
	{
		TAnsiStringBuilder<16> Prefix;
		Prefix << "capped" << Thread;
		Names.Add(MakeNames(Prefix.ToView(), NumNamesPerThread));
	}
	TArray<TArray<FEventNameId>> Ids;
	Ids.SetNum(NumThreads);
	TestUtils::FStartBarrier Start(NumThreads);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Thread = 0; Thread < NumThreads; ++Thread)
		{
			Threads.Emplace([&Registry, &Names, &Ids, &Start, Thread]()
			{
				Start.Arrive();
				for (const TArray<ANSICHAR>& Name : Names[Thread])
				{
					Ids[Thread].Add(Registry.RegisterEventName(ToView(Name)));
				}
			});
		}
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}

	REQUIRE(Start.AllArrived());
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == Cap);
	CHECK(Registry.GetNumDropped(ETraceNamePartition::EventName) == static_cast<uint64>(NumThreads * NumNamesPerThread - Cap));
	TSet<uint16> Distinct;
	for (int32 Thread = 0; Thread < NumThreads; ++Thread)
	{
		REQUIRE(Ids[Thread].Num() == NumNamesPerThread);
		for (int32 Index = 0; Index < NumNamesPerThread; ++Index)
		{
			const FEventNameId Id = Ids[Thread][Index];
			if (Id.IsValid())
			{
				Distinct.Add(Id.GetValue());
				CHECK(IsText(Registry.Resolve(Id), ToView(Names[Thread][Index])));
			}
		}
	}
	CHECK(Distinct.Num() == Cap);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[EventName]")) == 1);
}

TEST_CASE("Registry - one call-site cache used on many threads gives every thread the same id", "[OnlineTracing][Registry][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumThreads = 4;
	constexpr int32 NumCalls = 1000;
	FTraceNameRegistry Registry;
	FTraceNameCache Cache;
	TestUtils::FStartBarrier Start(NumThreads);
	TArray<TArray<FEventNameId>> Ids;
	Ids.SetNum(NumThreads);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Thread = 0; Thread < NumThreads; ++Thread)
		{
			Threads.Emplace([&Registry, &Cache, &Start, &Ids, Thread]()
			{
				Start.Arrive();
				for (int32 Call = 0; Call < NumCalls; ++Call)
				{
					Ids[Thread].Add(Cache.GetEventName(Registry, ANSITEXTVIEW("cached.on.every.thread")));
				}
			});
		}
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}

	REQUIRE(Start.AllArrived());
	const FEventNameId Expected = Registry.Find<ETraceNamePartition::EventName>(ANSITEXTVIEW("cached.on.every.thread"));
	REQUIRE(Expected.IsValid());
	for (const TArray<FEventNameId>& ThreadIds : Ids)
	{
		REQUIRE(ThreadIds.Num() == NumCalls);
		CHECK(Algo::Count(ThreadIds, Expected) == NumCalls);
	}
	CHECK(Registry.GetNumEntries(ETraceNamePartition::EventName) == 1);
	CHECK(Cache.GetNumMisses() >= 1);
	CHECK(Cache.GetNumMisses() <= static_cast<uint32>(NumThreads));
}

} // UE::Online::Trace
