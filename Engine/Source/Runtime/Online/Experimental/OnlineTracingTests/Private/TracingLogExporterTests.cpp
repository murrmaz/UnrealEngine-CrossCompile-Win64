// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Algo/AnyOf.h"
#include "Containers/Array.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "CoreTypes.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Logging/StructuredLog.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TracingJsonWriter.h"
#include "Online/Trace/TracingLogExporter.h"
#include "Online/Trace/TracingPackedSpan.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingResource.h"
#include "Online/Trace/TracingSchema.h"
#include "Online/Trace/TracingSpanFormat.h"
#include "Online/Trace/TracingVisibility.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "CountingMalloc.h"
#include "LogTestUtils.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"

#include <limits>

// The log exporter: one OTLP/JSON-shaped record per span of a subscribed scope at Verbose, the Resource record, the
// bounded writer and its cut, the summary, and what it never writes.

namespace UE::Online::Trace
{

/** Whether the exporter's record buffer or packed span holds Needle's bytes anywhere. */
struct FTracingLogExporterTestAccess
{
	static bool HoldsBytes(const FTracingLogExporter& Exporter, const TCHAR* const Needle)
	{
		const FTCHARToUTF8 Utf8(Needle);
		const auto Holds = [&Utf8](const uint8* const Bytes, const int32 Num)
		{
			for (int32 Start = 0; Start + Utf8.Length() <= Num; ++Start)
			{
				if (FMemory::Memcmp(Bytes + Start, Utf8.Get(), Utf8.Length()) == 0)
				{
					return true;
				}
			}
			return false;
		};
		return Holds(reinterpret_cast<const uint8*>(Exporter.Buffer.GetData()), Exporter.Buffer.Num()) || Holds(Exporter.Entry.GetData(), Exporter.Entry.Num());
	}
};

/** Sets a hand-built entry, as TracingResourceTests.cpp defines it. */
struct FTracingResourceTestAccess
{
	static void SetEntry(FTracingResource& Resource, FTracingResource::FEntry&& Entry)
	{
		Resource.Set(MoveTemp(Entry));
	}
};

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ExportNote, "export.note", None, Identifier, 128);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ExportPii, "export.pii", Pii, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ExportFreeText, "export.freetext", None, FreeText, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ExportSecret, "export.secret", Sensitive, Identifier, 64);

#define UE_EXPORT_TEST_10 "\"\\name-xyz"
#define UE_EXPORT_TEST_100 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10 UE_EXPORT_TEST_10
#define UE_EXPORT_TEST_1000 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100 UE_EXPORT_TEST_100

	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA01, "cut.a01", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA02, "cut.a02", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA03, "cut.a03", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA04, "cut.a04", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA05, "cut.a05", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA06, "cut.a06", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA07, "cut.a07", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA08, "cut.a08", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA09, "cut.a09", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA10, "cut.a10", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA11, "cut.a11", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CutA12, "cut.a12", None, Identifier, 32);

	const TCHAR* const SpanPrefix = TEXT("[LogExporter][span_record] ");
	const TCHAR* const ResourcePrefix = TEXT("[LogExporter][resource_record] ");

	/** A provider with the log exporter, Test on the failure watch and OtherTest enabled. */
	void WithExporter(FTracingProviderConfig& Config)
	{
		Config.bLogExport = true;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
	}

	/** The record a logged line holds: after Prefix and the ids, from its opening brace to the end. */
	FString GetRecordText(const FString& Line, const TCHAR* const Prefix)
	{
		const int32 Start = Line.Find(Prefix, ESearchCase::CaseSensitive);
		const int32 Brace = Start == INDEX_NONE ? INDEX_NONE : Line.Find(TEXT("{"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start);
		return Brace == INDEX_NONE ? FString() : Line.Mid(Brace);
	}

	/** Parses Text as one JSON object; null when it is not valid JSON. */
	TSharedPtr<FJsonObject> ParseJson(const FString& Text)
	{
		TSharedPtr<FJsonObject> Object;
		const TSharedRef<TJsonReader<TCHAR>> Reader = TJsonReaderFactory<TCHAR>::Create(Text);
		if (!FJsonSerializer::Deserialize(Reader, Object))
		{
			return nullptr;
		}
		return Object;
	}

	/** The span lines logged, each parsed: the test requires each to be valid JSON. */
	TArray<TSharedPtr<FJsonObject>> ParseLines(const TArray<FString>& Lines, const TCHAR* const Prefix)
	{
		TArray<TSharedPtr<FJsonObject>> Parsed;
		for (const FString& Line : Lines)
		{
			CAPTURE(Line);
			const TSharedPtr<FJsonObject> Object = ParseJson(GetRecordText(Line, Prefix));
			REQUIRE(Object.IsValid());
			Parsed.Add(Object);
		}
		return Parsed;
	}

	/** The attribute named Key in an OTLP attributes array, or null. */
	TSharedPtr<FJsonObject> FindAttribute(const TArray<TSharedPtr<FJsonValue>>& Attributes, const FString& Key)
	{
		for (const TSharedPtr<FJsonValue>& Each : Attributes)
		{
			const TSharedPtr<FJsonObject> Object = Each->AsObject();
			if (Object.IsValid() && Object->GetStringField(TEXT("key")) == Key)
			{
				return Object->GetObjectField(TEXT("value"));
			}
		}
		return nullptr;
	}

	/** Takes Verbose off as a line containing Containing is written. Usable on any thread, so the log calls it inline. */
	class FVerboseOffOnLine final : public FOutputDevice
	{
	public:
		explicit FVerboseOffOnLine(const TCHAR* const InContaining)
			: Containing(InContaining)
		{
			GLog->AddOutputDevice(this);
		}

		virtual ~FVerboseOffOnLine() override
		{
			GLog->RemoveOutputDevice(this);
		}

		FVerboseOffOnLine(const FVerboseOffOnLine&) = delete;
		FVerboseOffOnLine& operator=(const FVerboseOffOnLine&) = delete;

		virtual bool CanBeUsedOnAnyThread() const override
		{
			return true;
		}

		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type /*Verbosity*/, const FName& /*Category*/) override
		{
			if (FStringView(Text).Contains(Containing, ESearchCase::CaseSensitive))
			{
				LogOnlineTracing.SetVerbosity(ELogVerbosity::Log);
			}
		}

	private:
		const TCHAR* Containing;
	};

	FString HexOf(const TConstArrayView<uint8> Bytes)
	{
		return BytesToHexLower(Bytes.GetData(), Bytes.Num());
	}
}

TEST_CASE("LogExport - with Verbose active it writes one valid OTLP/JSON record per span of a subscribed scope, with trace_id and span_id", "[OnlineTracing][LogExport]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
	});
	REQUIRE(FTracingProviderTestAccess::GetLogExporter(Provider.Get()) != nullptr);
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	FSpanContext Context;
	FSpanContext ChildContext;
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Export.Login", { .Parent = FSpanParent::Root() });
		Context = Root.GetContext();
		UE_ONLINE_TRACE_SET_ATTR(Root, ExportNote, TEXT("note-value"));
		UE_ONLINE_TRACE_SET_ATTR(Root, TestAttributes::Count, int64(7));
		UE_ONLINE_TRACE_SET_ATTR(Root, TestAttributes::Flag, true);
		UE_ONLINE_TRACE_ADD_EVENT(Root, "export.event", TestAttributes::Count, int64(3));
		FOwnedSpan Child = StartSpan(OnlineTracingOtherTestScope, "Export.Child", { .Parent = Root });
		ChildContext = Child.GetContext();
		Child.End();
		UE_ONLINE_TRACE_SET_ERROR(Root, "export_failed");
		// A span of a scope nobody subscribed.
		StartSpan(OnlineTracingOtherTestScope, "Export.Unsubscribed", { .Parent = FSpanParent::Root() }).End();
	}
	Provider.Pump();
	const TArray<FString> Taken = Lines.CopyLines();
	// The root and its child are in the failure-watch scope's trace, but only the scope decides: the root's.
	REQUIRE(Taken.Num() == 1);
	const TArray<TSharedPtr<FJsonObject>> Records = ParseLines(Taken, SpanPrefix);
	const TSharedPtr<FJsonObject> Record = Records[0];
	CHECK(Record->GetObjectField(TEXT("scope"))->GetStringField(TEXT("name")) == TEXT("OnlineTracing.Test"));
	const TSharedPtr<FJsonObject> Span = Record->GetObjectField(TEXT("span"));
	const FString TraceHex = HexOf(Context.GetTraceId().GetBytes());
	const FString SpanHex = HexOf(Context.GetSpanId().GetBytes());
	CHECK(Span->GetStringField(TEXT("traceId")).Equals(TraceHex, ESearchCase::CaseSensitive));
	CHECK(Span->GetStringField(TEXT("spanId")).Equals(SpanHex, ESearchCase::CaseSensitive));
	CHECK_FALSE(Span->HasField(TEXT("parentSpanId")));
	CHECK(Span->GetStringField(TEXT("name")) == TEXT("Export.Login"));
	CHECK(Span->GetIntegerField(TEXT("kind")) == 1);
	CHECK(Span->GetIntegerField(TEXT("flags")) == 0x101);
	CHECK(FCString::Atoi64(*Span->GetStringField(TEXT("startTimeUnixNano"))) > 0);
	CHECK(FCString::Atoi64(*Span->GetStringField(TEXT("endTimeUnixNano"))) >= FCString::Atoi64(*Span->GetStringField(TEXT("startTimeUnixNano"))));
	const TArray<TSharedPtr<FJsonValue>>& Attributes = Span->GetArrayField(TEXT("attributes"));
	REQUIRE(FindAttribute(Attributes, TEXT("export.note")).IsValid());
	CHECK(FindAttribute(Attributes, TEXT("export.note"))->GetStringField(TEXT("stringValue")) == TEXT("note-value"));
	REQUIRE(FindAttribute(Attributes, TEXT("test.count")).IsValid());
	CHECK(FindAttribute(Attributes, TEXT("test.count"))->GetStringField(TEXT("intValue")) == TEXT("7"));
	REQUIRE(FindAttribute(Attributes, TEXT("test.flag")).IsValid());
	CHECK(FindAttribute(Attributes, TEXT("test.flag"))->GetBoolField(TEXT("boolValue")));
	REQUIRE(FindAttribute(Attributes, TEXT("error.type")).IsValid());
	CHECK(FindAttribute(Attributes, TEXT("error.type"))->GetStringField(TEXT("stringValue")) == TEXT("export_failed"));
	CHECK(Span->GetIntegerField(TEXT("droppedAttributesCount")) == 0);
	const TArray<TSharedPtr<FJsonValue>>& Events = Span->GetArrayField(TEXT("events"));
	REQUIRE(Events.Num() == 1);
	CHECK(Events[0]->AsObject()->GetStringField(TEXT("name")) == TEXT("export.event"));
	CHECK(FindAttribute(Events[0]->AsObject()->GetArrayField(TEXT("attributes")), TEXT("test.count")).IsValid());
	CHECK(Span->GetObjectField(TEXT("status"))->GetIntegerField(TEXT("code")) == 2);
	CHECK(Taken[0].StartsWith(FString::Printf(TEXT("[LogExporter][span_record] trace_id=%s span_id=%s {"), *TraceHex, *SpanHex), ESearchCase::CaseSensitive));
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::LogRecords) == 1);
	CHECK(Totals.Get(ETracingDrainCounter::LogRecordBytes) >= static_cast<uint64>(GetRecordText(Taken[0], SpanPrefix).Len()));
	CHECK(Totals.Get(ETracingDrainCounter::LogRecordsCut) == 0);
	CHECK(ChildContext.IsValid());
}

TEST_CASE("LogExport - a root under a trusted remote parent carries the remote flag and parent id, and its child carries the root's span id", "[OnlineTracing][LogExport]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
	});
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	const FSpanContext Remote = TestUtils::MakeContext(0x3C, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	FSpanContext RootContext;
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Export.RemoteRoot", { .Parent = Remote });
		RootContext = Root.GetContext();
		StartSpan(OnlineTracingTestScope, "Export.LocalChild", { .Parent = Root }).End();
	}
	Provider.Pump();
	const TArray<TSharedPtr<FJsonObject>> Records = ParseLines(Lines.CopyLines(), SpanPrefix);
	REQUIRE(Records.Num() == 2);
	const TSharedPtr<FJsonObject> Child = Records[0]->GetObjectField(TEXT("span"));
	const TSharedPtr<FJsonObject> Root = Records[1]->GetObjectField(TEXT("span"));
	CHECK(Root->GetStringField(TEXT("name")) == TEXT("Export.RemoteRoot"));
	CHECK(Root->GetIntegerField(TEXT("flags")) == 0x301);
	CHECK(Root->GetStringField(TEXT("traceId")).Equals(HexOf(Remote.GetTraceId().GetBytes()), ESearchCase::CaseSensitive));
	CHECK(Root->GetStringField(TEXT("parentSpanId")).Equals(HexOf(Remote.GetSpanId().GetBytes()), ESearchCase::CaseSensitive));
	CHECK(Child->GetStringField(TEXT("name")) == TEXT("Export.LocalChild"));
	CHECK(Child->GetIntegerField(TEXT("flags")) == 0x101);
	CHECK(Child->GetStringField(TEXT("parentSpanId")).Equals(HexOf(RootContext.GetSpanId().GetBytes()), ESearchCase::CaseSensitive));
}

TEST_CASE("LogExport - nothing is formatted while Verbose is not active, and the config's scopes are subscribed too", "[OnlineTracing][LogExport]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
		Config.LogExportScopes = { TEXT("onlinetracing.othertest") };
	});
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	{
		TestUtils::FScopedLogVerbosity NotVerbose(LogOnlineTracing, ELogVerbosity::Log);
		StartSpan(OnlineTracingTestScope, "Export.Quiet", { .Parent = FSpanParent::Root() }).End();
		Provider.Pump();
	}
	CHECK(Lines.CopyLines().IsEmpty());
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecords) == 0);
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	StartSpan(OnlineTracingOtherTestScope, "Export.Configured", { .Parent = FSpanParent::Root() }).End();
	Provider.Pump();
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	CHECK(ParseLines(Taken, SpanPrefix)[0]->GetObjectField(TEXT("span"))->GetStringField(TEXT("name")) == TEXT("Export.Configured"));

	// Off by default in Shipping, and with it off no exporter is made.
	CHECK(FTracingProviderConfig().bLogExport == (UE_BUILD_SHIPPING == 0));
	Provider.Remake([](FTracingProviderConfig& Config) { Config.bLogExport = false; });
	CHECK(FTracingProviderTestAccess::GetLogExporter(Provider.Get()) == nullptr);
	CHECK(Provider.Get().GetLogExporterBytes() == 0);
}

TEST_CASE("LogExport - the Resource is written as its own record at the first drain and again after each Resource or schema publish", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(ResourcePrefix);
	FTracingProviderTestAccess::PublishFallbackResource(Provider.Get(), TEXT("ExportService"), TEXT("1.2.3"));
	Provider.Pump();
	Provider.Pump();
	TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	CHECK(Taken[0].StartsWith(TEXT("[LogExporter][resource_record] {")));
	const TSharedPtr<FJsonObject> Resource = ParseLines(Taken, ResourcePrefix)[0]->GetObjectField(TEXT("resource"));
	const TSharedPtr<FJsonObject> ServiceName = FindAttribute(Resource->GetArrayField(TEXT("attributes")), TEXT("service.name"));
	REQUIRE(ServiceName.IsValid());
	CHECK(ServiceName->GetStringField(TEXT("stringValue")) == TEXT("ExportService"));
	CHECK(Resource->GetIntegerField(TEXT("droppedAttributesCount")) == 0);
	FTracingProviderTestAccess::PublishFallbackResource(Provider.Get(), TEXT("ExportService2"), TEXT("2.0"));
	Provider.Pump();
	Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 2);
	const TSharedPtr<FJsonObject> Republished = ParseLines(Taken, ResourcePrefix)[1]->GetObjectField(TEXT("resource"));
	const TSharedPtr<FJsonObject> NewServiceName = FindAttribute(Republished->GetArrayField(TEXT("attributes")), TEXT("service.name"));
	REQUIRE(NewServiceName.IsValid());
	CHECK(NewServiceName->GetStringField(TEXT("stringValue")).Equals(TEXT("ExportService2"), ESearchCase::CaseSensitive));
	REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), FTracingSchema()));
	Provider.Pump();
	Taken = Lines.CopyLines();
	CHECK(Taken.Num() == 3);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogResourceRecords) == 3);
}

TEST_CASE("LogExport - a span filled to every cap with worst-case bytes is cut from the end to fit the buffer, still valid JSON, and counted", "[OnlineTracing][LogExport]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
		Config.Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
		Config.Boot.MaxValueBytesPerSpan = 1024;
	});
	FTracingLogExporter* const Exporter = FTracingProviderTestAccess::GetLogExporter(Provider.Get());
	REQUIRE(Exporter != nullptr);
	const int32 BufferBytes = Exporter->GetBufferBytes();
	CHECK(BufferBytes == GetTracingRecordBufferBytes(Provider.Get().GetBootConfig()));
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, UE_EXPORT_TEST_1000, { .Parent = FSpanParent::Root() });
		REQUIRE(Span.IsRecording());
		// Control characters, each escaped six times over, to the key's cap.
		const FString Controls = FString::ChrN(128, TCHAR(1));
		UE_ONLINE_TRACE_SET_ATTR(Span, ExportNote, Controls);
		for (int32 Index = 0; Index < FTracingBootConfig::EventsPerSpanRange.Max; ++Index)
		{
			UE_ONLINE_TRACE_ADD_EVENT(Span, UE_EXPORT_TEST_1000, ExportNote, Controls);
		}
	}
	Provider.Pump();
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	const FString Record = GetRecordText(Taken[0], SpanPrefix);
	CHECK(Record.Len() <= BufferBytes);
	const TSharedPtr<FJsonObject> Parsed = ParseLines(Taken, SpanPrefix)[0];
	CHECK(Parsed->GetBoolField(TEXT("cut")));
	const TSharedPtr<FJsonObject> Span = Parsed->GetObjectField(TEXT("span"));
	CHECK(Span->GetStringField(TEXT("name")) == TEXT(UE_EXPORT_TEST_1000));
	const int32 KeptEvents = Span->GetArrayField(TEXT("events")).Num();
	CHECK(KeptEvents < FTracingBootConfig::EventsPerSpanRange.Max);
	CHECK(Span->GetIntegerField(TEXT("droppedEventsCount")) >= FTracingBootConfig::EventsPerSpanRange.Max - KeptEvents);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecordsCut) == 1);
	CHECK_FALSE(Record.Contains(TEXT("\n")));
}

TEST_CASE("LogExport - a record whose fixed part does not fit is written short with its ids and the cut marker; writing one allocates nothing", "[OnlineTracing][LogExport][Allocation]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	const FPackedSpanLayout Layout(Provider.Get().GetBootConfig());
	FSpanSnapshot Snapshot;
	const FSpanContext Context = TestUtils::MakeContext(0x5A, ETraceFlags::Sampled);
	Snapshot.TraceId = Context.GetTraceId();
	Snapshot.SpanId = Context.GetSpanId();
	TArray<uint8> Entry;
	Entry.SetNumZeroed(Layout.GetEntryBytes());
	Layout.Pack(Snapshot, nullptr, EPackedSpanFlags::None, Entry.GetData());
	ANSICHAR Small[96];
	FTracingRecordOutcome Outcome;
	const int32 ShortLen = WriteTracingSpanRecord(Layout, Entry.GetData(), Provider.GetRegistry(), true, Small, 96, Outcome);
	CHECK(Outcome.bShort);
	CHECK(Outcome.bCut);
	const TSharedPtr<FJsonObject> Short = ParseJson(FString(FAnsiStringView(Small, ShortLen)));
	REQUIRE(Short.IsValid());
	CHECK(Short->GetObjectField(TEXT("span"))->GetStringField(TEXT("traceId")).Equals(HexOf(Context.GetTraceId().GetBytes()), ESearchCase::CaseSensitive));
	CHECK(Short->GetBoolField(TEXT("cut")));

	TArray<ANSICHAR> Buffer;
	Buffer.SetNumZeroed(GetTracingRecordBufferBytes(Provider.Get().GetBootConfig()));
	// Without values, as before schema-ready: an attribute the entry holds is not written.
	FSpanAttributeSlot Attribute;
	Attribute.Type = EAttributeType::Int64;
	Attribute.Bits = 77;
	Snapshot.Attributes.Add(Attribute);
	TArray<uint8> WithAttribute;
	WithAttribute.SetNumZeroed(Layout.GetEntryBytes());
	Layout.Pack(Snapshot, nullptr, EPackedSpanFlags::None, WithAttribute.GetData());
	const int32 NoValuesLen = WriteTracingSpanRecord(Layout, WithAttribute.GetData(), Provider.GetRegistry(), false, Buffer.GetData(), Buffer.Num(), Outcome);
	const TSharedPtr<FJsonObject> NoValues = ParseJson(FString(FAnsiStringView(Buffer.GetData(), NoValuesLen)));
	REQUIRE(NoValues.IsValid());
	CHECK(NoValues->GetObjectField(TEXT("span"))->GetArrayField(TEXT("attributes")).IsEmpty());
	// Not written is not dropped: the record counts only what the span dropped.
	CHECK(NoValues->GetObjectField(TEXT("span"))->GetIntegerField(TEXT("droppedAttributesCount")) == 0);
	const int32 ValuesLen = WriteTracingSpanRecord(Layout, WithAttribute.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), Buffer.Num(), Outcome);
	CHECK(FAnsiStringView(Buffer.GetData(), ValuesLen).Contains(ANSITEXTVIEW("\"77\"")));
#if !PLATFORM_USES_FIXED_GMalloc_CLASS
	// Whole and cut, with an attribute written.
	FTracingRecordOutcome CutOutcome;
	TestUtils::FCountingMalloc::Get();
	TestUtils::FCountingMalloc::Arm();
	const int32 Len = WriteTracingSpanRecord(Layout, Entry.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), Buffer.Num(), Outcome);
	const int32 WholeLen = WriteTracingSpanRecord(Layout, WithAttribute.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), Buffer.Num(), Outcome);
	const int32 CutLen = WriteTracingSpanRecord(Layout, WithAttribute.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), ValuesLen - 1, CutOutcome);
	const uint64 NumAllocations = TestUtils::FCountingMalloc::Disarm();
	CHECK(NumAllocations == 0);
	CHECK(Len > ShortLen);
	CHECK(WholeLen == ValuesLen);
	CHECK(CutOutcome.bCut);
	CHECK(CutLen < ValuesLen);
#endif
}

TEST_CASE("LogExport - a record of a span from a play-in-editor instance names the instance; only an editor build stores and writes its net mode", "[OnlineTracing][LogExport][Bytes]")
{
#if WITH_EDITOR
	constexpr SIZE_T MaxHeaderBytes = 96;
#else
	constexpr SIZE_T MaxHeaderBytes = 80;
#endif
	CHECK(sizeof(FPackedSpanHeader) <= MaxHeaderBytes);
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	const FPackedSpanLayout Layout(Provider.Get().GetBootConfig());
	const FSpanContext Context = TestUtils::MakeContext(0x5B, ETraceFlags::Sampled);
	FSpanSnapshot Snapshot;
	Snapshot.TraceId = Context.GetTraceId();
	Snapshot.SpanId = Context.GetSpanId();
	Snapshot.PlayInEditorId = 2;
	FTracingNetModeName NetMode;
	NetMode.Len = 6;
	FMemory::Memcpy(NetMode.Text, "Client", 6);
	TArray<uint8> Entry;
	Entry.SetNumZeroed(Layout.GetEntryBytes());
	Layout.Pack(Snapshot, &NetMode, EPackedSpanFlags::None, Entry.GetData());
	TArray<ANSICHAR> Buffer;
	Buffer.SetNumZeroed(GetTracingRecordBufferBytes(Provider.Get().GetBootConfig()));
	FTracingRecordOutcome Outcome;
	const int32 Len = WriteTracingSpanRecord(Layout, Entry.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), Buffer.Num(), Outcome);
	const TSharedPtr<FJsonObject> Record = ParseJson(FString(FAnsiStringView(Buffer.GetData(), Len)));
	REQUIRE(Record.IsValid());
	CHECK(Record->GetIntegerField(TEXT("playInEditorId")) == 2);
#if WITH_EDITOR
	CHECK(Record->GetStringField(TEXT("netMode")) == TEXT("Client"));
#else
	CHECK_FALSE(Record->HasField(TEXT("netMode")));
#endif
}

TEST_CASE("LogExport - the writer escapes as JSON requires, writes ASCII only, replaces invalid UTF-8 and never writes past its buffer", "[OnlineTracing][LogExport]")
{
	const char Input[] = "q\"b\\c\x01\x1f\x7f\xc3\xa9\xf0\x9f\x98\x80\xff\xc0\xaf";
	ANSICHAR Buffer[128];
	FTracingJsonWriter Writer(Buffer, UE_ARRAY_COUNT(Buffer));
	Writer.String(FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Input), UE_ARRAY_COUNT(Input) - 1));
	REQUIRE_FALSE(Writer.HasOverflowed());
	const FAnsiStringView Text(Buffer, Writer.Len());
	CHECK(Text == ANSITEXTVIEW("\"q\\\"b\\\\c\\u0001\\u001f\\u007f\\u00e9\\ud83d\\ude00\\ufffd\\ufffd\\ufffd\""));
	for (const ANSICHAR Char : Text)
	{
		CHECK(static_cast<uint8>(Char) < 0x80);
	}
	const TSharedPtr<FJsonObject> Parsed = ParseJson(FString::Printf(TEXT("{\"v\":%s}"), *FString(Text)));
	REQUIRE(Parsed.IsValid());

	ANSICHAR Tiny[8] = { 'x', 'x', 'x', 'x', 'x', 'x', 'x', 'x' };
	FTracingJsonWriter Bounded(Tiny, 4);
	Bounded.String(ANSITEXTVIEW("abcdefgh"));
	CHECK(Bounded.HasOverflowed());
	CHECK(Bounded.Len() == 10);
	CHECK(Tiny[4] == 'x');
	FTracingJsonWriter Numbers(Buffer, UE_ARRAY_COUNT(Buffer));
	Numbers.QuotedInt64(TNumericLimits<int64>::Min());
	Numbers.Double(0.5);
	CHECK(FAnsiStringView(Buffer, Numbers.Len()) == ANSITEXTVIEW("\"-9223372036854775808\"0.5"));

	// '=' is escaped in every string form, so no value can hold a key=value field of the line.
	FTracingJsonWriter Equals(Buffer, UE_ARRAY_COUNT(Buffer));
	Equals.String(ANSITEXTVIEW("a trace_id=0123 b"));
	Equals.String(FUtf8StringView(UTF8TEXTVIEW("a trace_id=0123 b")));
	Equals.String(FStringView(TEXT("a trace_id=0123 b")));
	CHECK(FAnsiStringView(Buffer, Equals.Len()) == ANSITEXTVIEW("\"a trace_id\\u003d0123 b\"\"a trace_id\\u003d0123 b\"\"a trace_id\\u003d0123 b\""));
	REQUIRE(ParseJson(FString::Printf(TEXT("{\"v\":%s}"), *FString(FAnsiStringView(Buffer, Equals.Len() / 3)))).IsValid());
	CHECK(ParseJson(FString::Printf(TEXT("{\"v\":%s}"), *FString(FAnsiStringView(Buffer, Equals.Len() / 3))))->GetStringField(TEXT("v")).Equals(TEXT("a trace_id=0123 b"), ESearchCase::CaseSensitive));
}

TEST_CASE("LogExport - its records, scanned byte by byte, never hold a value the Log sink drops, before and after schema-ready", "[OnlineTracing][LogExport][Redaction]")
{
	for (const bool bDropPiiFromLog : { false, true })
	{
		CAPTURE(bDropPiiFromLog);
		TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [bDropPiiFromLog](FTracingProviderConfig& Config)
		{
			WithExporter(Config);
			Config.Boot.MaxValueBytesPerSpan = 256;
			Config.bDropPiiFromLog = bDropPiiFromLog;
		});
		TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
		TestUtils::FScopedLogLines Lines(SpanPrefix);
		const auto WriteAll = []()
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Export.Values", { .Parent = FSpanParent::Root() });
			UE_ONLINE_TRACE_SET_ATTR(Span, ExportNote, TEXT("NeedleNote1"));
			UE_ONLINE_TRACE_SET_ATTR(Span, ExportPii, TEXT("NeedlePii2"));
			UE_ONLINE_TRACE_SET_ATTR(Span, ExportFreeText, TEXT("NeedleFree3"));
			UE_ONLINE_TRACE_SET_ATTR(Span, ExportSecret, TEXT("NeedleSecret4"));
			UE_ONLINE_TRACE_ADD_EVENT(Span, "export.values", ExportSecret, TEXT("NeedleSecret4"), ExportPii, TEXT("NeedlePii2"));
		};
		WriteAll();
		Provider.Pump();
		TArray<FString> Taken = Lines.CopyLines();
		REQUIRE(Taken.Num() == 1);
		for (const TCHAR* const Needle : { TEXT("NeedleNote1"), TEXT("NeedlePii2"), TEXT("NeedleFree3"), TEXT("NeedleSecret4") })
		{
			CHECK_FALSE(Taken[0].Contains(Needle, ESearchCase::CaseSensitive));
		}
		REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), FTracingSchema()));
		WriteAll();
		Provider.Pump();
		Taken = Lines.CopyLines();
		REQUIRE(Taken.Num() == 2);
		CHECK(Taken[1].Contains(TEXT("NeedleNote1"), ESearchCase::CaseSensitive));
		CHECK_FALSE(Taken[1].Contains(TEXT("NeedleSecret4"), ESearchCase::CaseSensitive));
		CHECK_FALSE(Taken[1].Contains(TEXT("NeedleFree3"), ESearchCase::CaseSensitive));
		CHECK(Taken[1].Contains(TEXT("NeedlePii2"), ESearchCase::CaseSensitive) == !bDropPiiFromLog);
	}
}

TEST_CASE("LogExport - one summary at Log per window or summary that closes after it wrote, and none when it wrote nothing", "[OnlineTracing][LogExport][Stats]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.StatsInterval = FTimespan::Zero();
	});
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Summaries(TEXT("[LogExporter][summary]"));
	FTracingProviderTestAccess::PublishFallbackResource(Provider.Get(), TEXT("SummaryService"), TEXT("1.0"));
	StartSpan(OnlineTracingTestScope, "Export.Summarized", { .Parent = FSpanParent::Root() }).End();
	Provider.Pump();
	CHECK(Summaries.CopyLines().IsEmpty());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, false);
	Provider.Pump();
	TArray<FString> Taken = Summaries.CopyLines();
	REQUIRE(Taken.Num() == 1);
	CHECK(Summaries.CopyVerbosities()[0] == ELogVerbosity::Log);
	CHECK(Taken[0].Contains(TEXT("Spans=[1]")));
	CHECK(Taken[0].Contains(TEXT("Resources=[1]"), ESearchCase::CaseSensitive));
	CHECK(Taken[0].Contains(TEXT("RecordsCut=[0]"), ESearchCase::CaseSensitive));
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, false);
	Provider.Pump();
	CHECK(Summaries.CopyLines().Num() == 1);
}

TEST_CASE("LogExport - after a cut span record, the buffer holds no byte the first, overflowing attempt wrote", "[OnlineTracing][LogExport][Privacy]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
		Config.Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
		Config.Boot.MaxValueBytesPerSpan = 2048;
		Config.Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
	});
	FTracingLogExporter* const Exporter = FTracingProviderTestAccess::GetLogExporter(Provider.Get());
	REQUIRE(Exporter != nullptr);
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	// With the attribute cap at its top every event but the last carries the needle, so the events the cut drops leave
	// needles past the cut record's end, where only zeroing the whole buffer clears them.
	for (int32 Pad = 0; Pad < 1100; Pad += 50)
	{
		CAPTURE(Pad);
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, UE_EXPORT_TEST_1000, { .Parent = FSpanParent::Root() });
			REQUIRE(Span.IsRecording());
			UE_ONLINE_TRACE_SET_ATTR(Span, ExportNote, FString::ChrN(Pad / 6 + 1, TCHAR(1)));
			for (int32 Index = 0; Index < FTracingBootConfig::EventsPerSpanRange.Max; ++Index)
			{
				UE_ONLINE_TRACE_ADD_EVENT(Span, UE_EXPORT_TEST_1000, ExportNote, TEXT("NeedleCutSpan5"));
			}
		}
		Provider.Pump();
		CHECK_FALSE(FTracingLogExporterTestAccess::HoldsBytes(*Exporter, TEXT("NeedleCutSpan5")));
	}
	CHECK(Lines.CopyLines().Num() == 22);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecordsCut) == 22);
}
#undef UE_EXPORT_TEST_10
#undef UE_EXPORT_TEST_100
#undef UE_EXPORT_TEST_1000


TEST_CASE("LogExport - each span line begins with the span's own ids, whatever its error code and values hold", "[OnlineTracing][LogExport][Privacy]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
	});
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	FSpanContext Context;
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Export.Forged", { .Parent = FSpanParent::Root() });
		Context = Root.GetContext();
		UE_ONLINE_TRACE_SET_ATTR(Root, ExportNote, TEXT(" trace_id=0123456789abcdef0123456789abcdef span_id=0123456789abcdef"));
		UE_ONLINE_TRACE_SET_ERROR(Root, "x trace_id=0123456789abcdef0123456789abcdef");
	}
	Provider.Pump();
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	const int32 At = Taken[0].Find(TEXT("trace_id="), ESearchCase::CaseSensitive);
	REQUIRE(At != INDEX_NONE);
	const FString Ids = FString::Printf(TEXT("trace_id=%s span_id=%s"), *HexOf(Context.GetTraceId().GetBytes()), *HexOf(Context.GetSpanId().GetBytes()));
	CHECK(Taken[0].Mid(At, Ids.Len()).Equals(Ids, ESearchCase::CaseSensitive));
	// A value's '=' is escaped, so the line's own ids are its only id fields.
	CHECK(Taken[0].Find(TEXT("trace_id="), ESearchCase::CaseSensitive, ESearchDir::FromEnd) == At);
	CHECK(Taken[0].Find(TEXT("span_id="), ESearchCase::CaseSensitive, ESearchDir::FromEnd) == At + 42);
	CHECK(Taken[0].Contains(TEXT("trace_id\\u003d0123456789abcdef0123456789abcdef"), ESearchCase::CaseSensitive));
	CHECK(ParseLines(Taken, SpanPrefix).Num() == 1);
}

TEST_CASE("LogExport - a Resource published while the exporter reads the last one is written at the next drain", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	FTracingResource Resource;
	FTracingResource::FEntry Entry;
	Entry.Name = ANSITEXTVIEW("service.name");
	Entry.Value = TEXT("export-test");
	FTracingResourceTestAccess::SetEntry(Resource, MoveTemp(Entry));
	FTracingLogExporter* Exporter = nullptr;
	int32 NumReads = 0;
	FTracingLogExporter Made(Provider.Get().GetBootConfig(), Provider.GetRegistry(), Provider.GetPool().GetCounters(), {}, [&Resource, &Exporter, &NumReads]() -> const FTracingResource*
	{
		// The first read races a publish, which sets the flag while the Resource is read.
		if (NumReads++ == 0)
		{
			Exporter->NoteResourceChanged();
		}
		return &Resource;
	}, nullptr);
	Exporter = &Made;
	TestUtils::FScopedLogLines Lines(ResourcePrefix);
	Made.AfterDrain(false);
	Made.AfterDrain(false);
	Made.AfterDrain(false);
	CHECK(NumReads == 2);
	CHECK(Lines.CopyLines().Num() == 2);
}

TEST_CASE("LogExport - a Resource record that Verbose going off kept out of the log stays pending, and is written and counted at the next Verbose drain", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	FTracingResource Resource;
	bool bTurnOffOnRead = true;
	// Verbose goes off after the exporter checked it and before it writes.
	FTracingLogExporter Made(Provider.Get().GetBootConfig(), Provider.GetRegistry(), Provider.GetPool().GetCounters(), {}, [&Resource, &bTurnOffOnRead]() -> const FTracingResource*
	{
		if (bTurnOffOnRead)
		{
			LogOnlineTracing.SetVerbosity(ELogVerbosity::Log);
		}
		return &Resource;
	},
		nullptr);
	TestUtils::FScopedLogLines Lines(ResourcePrefix);
	const uint64 Before = Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogResourceRecords);
	Made.AfterDrain(false);
	CHECK(Lines.CopyLines().IsEmpty());
	bTurnOffOnRead = false;
	LogOnlineTracing.SetVerbosity(ELogVerbosity::Verbose);
	Made.AfterDrain(false);
	CHECK(Lines.CopyLines().Num() == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogResourceRecords) == Before + 1);
}

TEST_CASE("LogExport - a Resource record written just before Verbose goes off is not kept pending: it is written and counted once", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	FTracingResource Resource;
	FTracingLogExporter Made(Provider.Get().GetBootConfig(), Provider.GetRegistry(), Provider.GetPool().GetCounters(), {}, [&Resource]() -> const FTracingResource* { return &Resource; },
		nullptr);
	TestUtils::FScopedLogLines Lines(ResourcePrefix);
	const uint64 Before = Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogResourceRecords);
	{
		FVerboseOffOnLine TurnOff(ResourcePrefix);
		Made.AfterDrain(false);
	}
	REQUIRE(LogOnlineTracing.GetVerbosity() == ELogVerbosity::Log);
	CHECK(Lines.CopyLines().Num() == 1);
	LogOnlineTracing.SetVerbosity(ELogVerbosity::Verbose);
	Made.AfterDrain(false);
	CHECK(Lines.CopyLines().Num() == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogResourceRecords) == Before + 1);
}

TEST_CASE("LogExport - a span record Verbose went off before is neither written nor counted", "[OnlineTracing][LogExport]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
	});
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	StartSpan(OnlineTracingTestScope, "Export.First", { .Parent = FSpanParent::Root() }).End();
	StartSpan(OnlineTracingTestScope, "Export.Second", { .Parent = FSpanParent::Root() }).End();
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	{
		// One drain: the first record written takes Verbose off before the second.
		FVerboseOffOnLine TurnOff(SpanPrefix);
		Provider.Pump();
	}
	CHECK(Lines.CopyLines().Num() == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecords) == 1);
}

TEST_CASE("LogExport - a span record after Verbose went off in the same batch is neither written nor counted", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	FTracingResource Resource;
	// Verbose goes off while the batch's pending Resource is read, after the batch checked it.
	FTracingLogExporter Made(Provider.Get().GetBootConfig(), Provider.GetRegistry(), Provider.GetPool().GetCounters(), { TEXT("OnlineTracing.Test") }, [&Resource]()
	{
		LogOnlineTracing.SetVerbosity(ELogVerbosity::Log);
		return &Resource;
	}, nullptr);
	FSpanSnapshot Snapshot;
	const FSpanContext Context = TestUtils::MakeContext(0x6B, ETraceFlags::Sampled);
	Snapshot.TraceId = Context.GetTraceId();
	Snapshot.SpanId = Context.GetSpanId();
	Snapshot.Scope = Provider.GetRegistry().RegisterScopeName(ANSITEXTVIEW("OnlineTracing.Test"));
	REQUIRE(Snapshot.Scope.IsValid());
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	const uint64 Before = Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecords);
	Made.ReceiveSnapshots(MakeArrayView(&Snapshot, 1));
	CHECK(Lines.CopyLines().IsEmpty());
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecords) == Before);
}

TEST_CASE("LogExport - a Resource too large for the buffer is cut from the end, still valid JSON, and counted as cut", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	FTracingResource Resource;
	ANSICHAR Names[40][16] = {};
	for (int32 Index = 0; Index < 40; ++Index)
	{
		FCStringAnsi::Snprintf(Names[Index], UE_ARRAY_COUNT(Names[Index]), "project.key%d", Index);
		FTracingResource::FEntry Entry;
		Entry.Name = FAnsiStringView(Names[Index]);
		Entry.Value = FString::ChrN(512, TEXT('v'));
		FTracingResourceTestAccess::SetEntry(Resource, MoveTemp(Entry));
	}
	FTracingLogExporter Made(Provider.Get().GetBootConfig(), Provider.GetRegistry(), Provider.GetPool().GetCounters(), {}, [&Resource]() -> const FTracingResource* { return &Resource; },
		nullptr);
	REQUIRE(40 * 512 > Made.GetBufferBytes());
	TestUtils::FScopedLogLines Lines(ResourcePrefix);
	const uint64 CutBefore = Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecordsCut);
	Made.AfterDrain(false);
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	const TSharedPtr<FJsonObject> Record = ParseJson(GetRecordText(Taken[0], ResourcePrefix));
	REQUIRE(Record.IsValid());
	CHECK(Record->GetObjectField(TEXT("resource"))->GetIntegerField(TEXT("droppedAttributesCount")) > 0);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecordsCut) == CutBefore + 1);
}

TEST_CASE("LogExport - after a cut Resource record, the buffer holds no byte the first, overflowing attempt wrote", "[OnlineTracing][LogExport][Privacy]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	FTracingResource Resource;
	ANSICHAR Names[40][16] = {};
	for (int32 Index = 0; Index < 40; ++Index)
	{
		FCStringAnsi::Snprintf(Names[Index], UE_ARRAY_COUNT(Names[Index]), "project.key%d", Index);
		FTracingResource::FEntry Entry;
		Entry.Name = FAnsiStringView(Names[Index]);
		Entry.Value = TEXT("NeedleCut9") + FString::ChrN(500, TEXT('v'));
		FTracingResourceTestAccess::SetEntry(Resource, MoveTemp(Entry));
	}
	FTracingLogExporter Made(Provider.Get().GetBootConfig(), Provider.GetRegistry(), Provider.GetPool().GetCounters(), {}, [&Resource]() -> const FTracingResource* { return &Resource; },
		nullptr);
	TestUtils::FScopedLogLines Lines(ResourcePrefix);
	Made.AfterDrain(false);
	REQUIRE(Lines.CopyLines().Num() == 1);
	CHECK(Lines.CopyLines()[0].Contains(TEXT("NeedleCut9")));
	CHECK_FALSE(FTracingLogExporterTestAccess::HoldsBytes(Made, TEXT("NeedleCut9")));
}

TEST_CASE("LogExport - a subscribed scope holds an id from the exporter's making, so a full scope partition cannot keep its spans out; a later refusal in the epoch logs no Warning of its own", "[OnlineTracing][LogExport]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider(Caps, [&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
	});
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	{
		// An unsubscribed scope starts first and finds the partition's one entry taken.
		TestUtils::FScopedWarningCapture RegistryWarnings;
		StartSpan(OnlineTracingOtherTestScope, "Export.FillsPartition", { .Parent = FSpanParent::Root() }).End();
		CHECK(RegistryWarnings.CountLinesWith(TEXT("Partition=[ScopeName]")) == 1);
	}
	StartSpan(OnlineTracingTestScope, "Export.Subscribed", { .Parent = FSpanParent::Root() }).End();
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecords) == 1);

	// The registry warned once for the full partition this epoch, so this refusal raises no Warning of its own: the
	// exporter says which scopes it lost in a Log line.
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedLogLines Lines(TEXT("NumRefused=[1]"));
	Provider.Remake([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
		Config.LogExportScopes = { TEXT("OnlineTracing.OtherTest") };
	});
	GLog->Flush();
	CHECK(Warnings.GetLines().IsEmpty());
	const TArray<FString> Refused = Lines.CopyLines();
	REQUIRE(Refused.Num() == 1);
	CHECK(Refused[0] == TEXT("[LogExporter][subscribed_scope_names_refused] NumSubscribed=[2], NumRefused=[1]"));
}

TEST_CASE("LogExport - a subscribed scope the registry refuses on a fresh partition logs one Warning, the registry's, and the exporter's own line at Log", "[OnlineTracing][LogExport]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.LogExportScopes = { TEXT("OnlineTracing.Test") };
	});
	// The first subscription took the partition's one entry, and nothing was refused yet.
	REQUIRE(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 0);
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedLogLines Lines(TEXT("NumRefused=[1]"));
	Provider.Remake([](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.LogExportScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
	});
	GLog->Flush();
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 1);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[ScopeName]")) == 1);
	const TArray<FString> Refused = Lines.CopyLines();
	const TArray<ELogVerbosity::Type> Verbosities = Lines.CopyVerbosities();
	REQUIRE(Refused.Num() == 1);
	CHECK(Refused[0] == TEXT("[LogExporter][subscribed_scope_names_refused] NumSubscribed=[3], NumRefused=[1]"));
	REQUIRE(Verbosities.Num() == 1);
	CHECK(Verbosities[0] == ELogVerbosity::Log);
}

TEST_CASE("LogExport - a subscribed or watched scope spelled in another case than its declaration takes the scope's own id at capacity, so its spans are written", "[OnlineTracing][LogExport][Registry]")
{
	for (const bool bWatch : { false, true })
	{
		CAPTURE(bWatch);
		FTraceNameRegistryConfig Caps;
		Caps.ScopeNames = { 1, 64 };
		TestUtils::FFixedSampler Always(true);
		TestUtils::FScopedPoolProvider Provider(Caps, [&Always, bWatch](FTracingProviderConfig& Config)
		{
			Config.bLogExport = true;
			Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
			Config.FailureWatchScopes.Reset();
			Config.LogExportScopes.Reset();
			(bWatch ? Config.FailureWatchScopes : Config.LogExportScopes) = { TEXT("ONLINETRACING.test") };
			Config.Sampler = &Always;
		});
		CHECK(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.Test")).IsValid());
		CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 0);
		TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
		StartSpan(OnlineTracingTestScope, "Export.CaseSubscribed", { .Parent = FSpanParent::Root() }).End();
		Provider.Pump();
		CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::LogRecords) == 1);
	}
}

TEST_CASE("LogExport - the installer fits the exporter's bytes when the config it installs makes one", "[OnlineTracing][LogExport][Bytes]")
{
	const FTracingBootConfig Boot;
	const SIZE_T ExporterBytes = FTracingLogExporter::GetBytes(Boot, Boot.Registry.ScopeNames.MaxEntries + 1);
	CHECK(FTracingProvider::GetCappedBytes(Boot, true) == FTracingProvider::GetCappedBytes(Boot, false) + ExporterBytes);
	for (const bool bLogExport : { false, true })
	{
		CAPTURE(bLogExport);
		TestUtils::FScopedPoolProvider Provider([bLogExport](FTracingProviderConfig& Config) { Config.bLogExport = bLogExport; });
		CHECK(Provider.Get().GetCappedBytes() == FTracingProvider::GetCappedBytes(Provider.Get().GetBootConfig(), bLogExport));
	}
}

TEST_CASE("LogExport - a warm Pump with the ring and the exporter allocates nothing, with Verbose off, and on with the log call skipped", "[OnlineTracing][LogExport][Allocation]")
{
#if PLATFORM_USES_FIXED_GMalloc_CLASS
	SKIP("The counting proxy cannot be installed in front of a fixed allocator.");
#else
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		WithExporter(Config);
		Config.Sampler = &Always;
		Config.Boot.ReplayBufferBytes = 64 * 1024;
	});
	FTracingLogExporter* const Exporter = FTracingProviderTestAccess::GetLogExporter(Provider.Get());
	REQUIRE(Exporter != nullptr);
	REQUIRE(FTracingProviderTestAccess::GetRing(Provider.Get()) != nullptr);
	const auto Burst = []()
	{
		for (int32 Index = 0; Index < 8; ++Index)
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Export.Warm", { .Parent = FSpanParent::Root() });
			UE_ONLINE_TRACE_SET_ATTR(Span, ExportNote, TEXT("warm-value"));
		}
	};
	for (const bool bVerbose : { false, true })
	{
		CAPTURE(bVerbose);
		TestUtils::FScopedLogVerbosity Verbosity(LogOnlineTracing, bVerbose ? ELogVerbosity::Verbose : ELogVerbosity::Log);
		Exporter->SetSkipLogCallForTests(bVerbose);
		Burst();
		Provider.Pump();
		Burst();
		TestUtils::FCountingMalloc::Get();
		TestUtils::FCountingMalloc::Arm();
		Provider.Pump();
		const uint64 NumAllocations = TestUtils::FCountingMalloc::Disarm();
		CHECK(NumAllocations == 0);
		Exporter->SetSkipLogCallForTests(false);
	}
#endif
}

TEST_CASE("LogExport - the writer writes NaN and infinite doubles as strings, escapes a surrogate pair and replaces a lone one, and a Resource cut into 512 bytes still parses", "[OnlineTracing][LogExport]")
{
	ANSICHAR Buffer[512];
	{
		FTracingJsonWriter Writer(Buffer, UE_ARRAY_COUNT(Buffer));
		Writer.Raw(ANSITEXTVIEW("["));
		Writer.Double(std::numeric_limits<double>::quiet_NaN());
		Writer.Raw(ANSITEXTVIEW(","));
		Writer.Double(std::numeric_limits<double>::infinity());
		Writer.Raw(ANSITEXTVIEW(","));
		Writer.Double(-std::numeric_limits<double>::infinity());
		Writer.Raw(ANSITEXTVIEW("]"));
		CHECK(FAnsiStringView(Buffer, Writer.Len()) == ANSITEXTVIEW("[\"NaN\",\"Infinity\",\"-Infinity\"]"));
	}
	if constexpr (sizeof(TCHAR) == 2)
	{
		const TCHAR Units[] = { static_cast<TCHAR>(0xD83D), static_cast<TCHAR>(0xDE00), static_cast<TCHAR>(0xD800), TEXT('a') };
		FTracingJsonWriter Writer(Buffer, UE_ARRAY_COUNT(Buffer));
		Writer.String(FStringView(Units, UE_ARRAY_COUNT(Units)));
		CHECK(FAnsiStringView(Buffer, Writer.Len()) == ANSITEXTVIEW("\"\\ud83d\\ude00\\ufffda\""));
	}
	FTracingResource Resource;
	ANSICHAR Names[40][16] = {};
	for (int32 Index = 0; Index < 40; ++Index)
	{
		FCStringAnsi::Snprintf(Names[Index], UE_ARRAY_COUNT(Names[Index]), "project.key%d", Index);
		FTracingResource::FEntry Entry;
		Entry.Name = FAnsiStringView(Names[Index]);
		Entry.Value = TEXT("value");
		FTracingResourceTestAccess::SetEntry(Resource, MoveTemp(Entry));
	}
	FTracingRecordOutcome Outcome;
	const int32 Len = WriteTracingResourceRecord(Resource, Buffer, UE_ARRAY_COUNT(Buffer), Outcome);
	CHECK(Outcome.bCut);
	REQUIRE(Len > 0);
	CHECK(Len <= static_cast<int32>(UE_ARRAY_COUNT(Buffer)));
	const TSharedPtr<FJsonObject> Record = ParseJson(FString(FAnsiStringView(Buffer, Len)));
	REQUIRE(Record.IsValid());
	const TSharedPtr<FJsonObject> Parsed = Record->GetObjectField(TEXT("resource"));
	CHECK(Parsed->GetArrayField(TEXT("attributes")).Num() + Parsed->GetIntegerField(TEXT("droppedAttributesCount")) == 40);
	// The cut keeps as many entries as fit: one more would not.
	CHECK(Len + 50 > static_cast<int32>(UE_ARRAY_COUNT(Buffer)));
}

TEST_CASE("LogExport - once a record is logged, its buffer and packed span hold no byte of its values", "[OnlineTracing][LogExport][Privacy]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { WithExporter(Config); });
	FTracingLogExporter* const Exporter = FTracingProviderTestAccess::GetLogExporter(Provider.Get());
	REQUIRE(Exporter != nullptr);
	TestUtils::FScopedLogVerbosity Verbose(LogOnlineTracing, ELogVerbosity::Verbose);
	TestUtils::FScopedLogLines Lines(SpanPrefix);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Export.Needle", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, ExportNote, TEXT("NeedleExport7"));
	}
	Provider.Pump();
	const TArray<FString> Taken = Lines.CopyLines();
	REQUIRE(Taken.Num() == 1);
	CHECK(Taken[0].Contains(TEXT("NeedleExport7")));
	CHECK_FALSE(FTracingLogExporterTestAccess::HoldsBytes(*Exporter, TEXT("NeedleExport7")));
}

TEST_CASE("LogExport - at every capacity a cut span record or Resource record is valid JSON within it", "[OnlineTracing][LogExport]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.ReplayBufferBytes = 64 * 1024;
		Config.Boot.MaxAttributesPerSpan = 16;
	});
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Export.Cut", { .Parent = FSpanParent::Root() });
		for (const TAttributeKey<EAttributeType::String>* const Key : { &CutA01, &CutA02, &CutA03, &CutA04, &CutA05, &CutA06, &CutA07, &CutA08, &CutA09, &CutA10, &CutA11, &CutA12 })
		{
			UE_ONLINE_TRACE_SET_ATTR(Span, *Key, TEXT("value-0123456789"));
		}
	}
	Provider.Pump();
	const FTracingReplayRing* const Ring = FTracingProviderTestAccess::GetRing(Provider.Get());
	REQUIRE(Ring != nullptr);
	TArray<FRingEntryRef> Refs;
	Ring->CollectEntries(ERingSelection::All, {}, Refs);
	REQUIRE(Refs.Num() == 1);
	TArray<uint8> Entry;
	Entry.SetNumZeroed(Ring->GetLayout().GetEntryBytes());
	REQUIRE(Ring->CopyEntry(Refs[0], Entry.GetData()));
	REQUIRE(Ring->GetLayout().GetAttributes(Entry.GetData()).Num() == 12);
	TArray<ANSICHAR> Buffer;
	Buffer.SetNumZeroed(8192);
	FTracingRecordOutcome Outcome;
	const int32 Whole = WriteTracingSpanRecord(Ring->GetLayout(), Entry.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), Buffer.Num(), Outcome);
	REQUIRE(Whole > 0);
	// Each write starts over a buffer of 'x': it writes nothing past Capacity, a cut leaves only zeros past its record,
	// nothing at all means a short record, once a record fits every larger capacity fits one, and Whole fits it uncut.
	bool bFitBefore = false;
	const auto IsBad = [&Buffer, &bFitBefore](const int32 Len, const int32 Capacity, const int32 WholeLen, const FTracingRecordOutcome& Result)
	{
		const bool bOverrun = Len > Capacity || Algo::AnyOf(MakeArrayView(Buffer.GetData() + Capacity, Buffer.Num() - Capacity), [](const ANSICHAR Char) { return Char != 'x'; });
		const bool bLeftOver = !bOverrun && Result.bCut && Algo::AnyOf(MakeArrayView(Buffer.GetData() + Len, Capacity - Len), [](const ANSICHAR Char) { return Char != 0; });
		const bool bEmptyNotShort = Len == 0 && !(Result.bCut && Result.bShort);
		const bool bLostFit = bFitBefore && Len == 0;
		const bool bNotWhole = Capacity == WholeLen && (Len != WholeLen || Result.bCut);
		bFitBefore = bFitBefore || Len > 0;
		return bOverrun || bLeftOver || bEmptyNotShort || bLostFit || bNotWhole || (Len > 0 && !ParseJson(FString(FAnsiStringView(Buffer.GetData(), Len))).IsValid());
	};
	int32 NumBad = 0;
	for (int32 Capacity = 1; Capacity <= Whole; ++Capacity)
	{
		FMemory::Memset(Buffer.GetData(), 'x', Buffer.Num());
		const int32 Len = WriteTracingSpanRecord(Ring->GetLayout(), Entry.GetData(), Provider.GetRegistry(), true, Buffer.GetData(), Capacity, Outcome);
		NumBad += IsBad(Len, Capacity, Whole, Outcome) ? 1 : 0;
	}
	CHECK(NumBad == 0);

	FTracingResource Resource;
	ANSICHAR Names[40][16] = {};
	for (int32 Index = 0; Index < 40; ++Index)
	{
		FCStringAnsi::Snprintf(Names[Index], UE_ARRAY_COUNT(Names[Index]), "project.key%d", Index);
		FTracingResource::FEntry ResourceEntry;
		ResourceEntry.Name = FAnsiStringView(Names[Index]);
		ResourceEntry.Value = TEXT("value");
		FTracingResourceTestAccess::SetEntry(Resource, MoveTemp(ResourceEntry));
	}
	const int32 WholeResource = WriteTracingResourceRecord(Resource, Buffer.GetData(), Buffer.Num(), Outcome);
	REQUIRE(WholeResource > 0);
	NumBad = 0;
	bFitBefore = false;
	for (int32 Capacity = 1; Capacity <= WholeResource; ++Capacity)
	{
		FMemory::Memset(Buffer.GetData(), 'x', Buffer.Num());
		const int32 Len = WriteTracingResourceRecord(Resource, Buffer.GetData(), Capacity, Outcome);
		NumBad += IsBad(Len, Capacity, WholeResource, Outcome) ? 1 : 0;
	}
	CHECK(NumBad == 0);
}

TEST_CASE("LogExport - a formatted number's decimal separator becomes one '.', whatever bytes the numeric locale writes for it", "[OnlineTracing][LogExport]")
{
	// Synthetic text as %.17g writes it under other locales; the process's locale is never changed.
	const auto Normalize = [](const ANSICHAR* const Formatted)
	{
		ANSICHAR Text[40] = {};
		const int32 Len = FCStringAnsi::Strlen(Formatted);
		FMemory::Memcpy(Text, Formatted, Len);
		const int32 Num = FTracingJsonWriter::NormalizeFormattedNumber(Text, Len);
		return FString::ConstructFromPtrSize(Text, Num);
	};
	CHECK(Normalize("0,5") == TEXT("0.5"));
	// U+066B, the Arabic decimal separator, is two bytes in UTF-8.
	CHECK(Normalize("0\xD9\xAB" "5") == TEXT("0.5"));
	CHECK(Normalize("1\xD9\xAB" "5e-07") == TEXT("1.5e-07"));
	CHECK(Normalize("-2\xD9\xAB" "25E+10") == TEXT("-2.25E+10"));
	CHECK(Normalize("12.5") == TEXT("12.5"));
	CHECK(Normalize("100") == TEXT("100"));
	CHECK(Normalize("-1e+300") == TEXT("-1e+300"));
	// A separator whose bytes include ASCII ones a number also holds: a second byte 'E' (0x45), as in a two-byte
	// encoding of a middle dot, a '.', a sign. The parts are found by structure, not byte by byte.
	CHECK(Normalize("0\x81\x45" "5") == TEXT("0.5"));
	CHECK(Normalize("1\x81\x45" "23e+20") == TEXT("1.23e+20"));
	CHECK(Normalize("-4\x81\x45" "5e-07") == TEXT("-4.5e-07"));
	CHECK(Normalize("0\xA1." "5") == TEXT("0.5"));
	CHECK(Normalize("0\x81-5") == TEXT("0.5"));
	CHECK(Normalize("7\x81+25") == TEXT("7.25"));
	CHECK(Normalize("-0") == TEXT("-0"));
	CHECK(Normalize("1e+20") == TEXT("1e+20"));
}

TEST_CASE("LogExport - a finite number formats as the C locale writes it, at the nine and seventeen digits used, in JSON and in the fingerprint's text", "[OnlineTracing][LogExport]")
{
	const auto Format = [](const double Value, const int32 Precision)
	{
		ANSICHAR Text[FTracingJsonWriter::MaxNumberChars] = {};
		const int32 Num = FTracingJsonWriter::FormatFiniteNumber(Text, Value, Precision);
		return FString::ConstructFromPtrSize(Text, Num);
	};
	CHECK(Format(0.25, 9) == TEXT("0.25"));
	CHECK(Format(0.1, 17) == TEXT("0.10000000000000001"));
	CHECK(Format(1.0, 9) == TEXT("1"));
	CHECK(Format(-2.5e-7, 9) == TEXT("-2.5e-07"));
	CHECK(Format(static_cast<double>(0.3f), 9) == TEXT("0.300000012"));
	// The longest seventeen-digit text fits the buffer; a precision outside 1 to 17 is refused, since a text cut short
	// would format as nothing.
	CHECK(Format(-1.2345678901234568e-300, 17) == TEXT("-1.2345678901234568e-300"));
	REQUIRE_CHECK(Format(0.1, 18));
	REQUIRE_CHECK(Format(0.1, 0));
	// A JSON double carries the seventeen digits that read back as the same double.
	ANSICHAR Buffer[64] = {};
	FTracingJsonWriter Writer(Buffer, UE_ARRAY_COUNT(Buffer));
	Writer.Double(0.1);
	CHECK(FString::ConstructFromPtrSize(Buffer, Writer.Len()) == TEXT("0.10000000000000001"));
	// The fingerprint's text formats its rates the same way, so it is canonical under any locale whose decimal
	// separator holds no ASCII digit.
	FTracingBootConfig Boot;
	Boot.SampleRate = 0.25f;
	Boot.ErrorKeepRate = 0.3f;
	TStringBuilder<2048> Text;
	AppendTracingBootSettings(Text, Boot);
	CHECK(Text.ToView().Contains(TEXT("SampleRate=[0.25], ")));
	CHECK(Text.ToView().Contains(TEXT("ErrorKeepRate=[0.300000012], ")));
}

} // UE::Online::Trace
