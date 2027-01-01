// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/AnsiString.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingSchema.h"
#include "Online/Trace/TracingStats.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "Tests/EnsureScope.h"

#if defined(USING_MEMORY_SANITISER) && USING_MEMORY_SANITISER
#include <sanitizer/msan_interface.h>
#endif

// The privacy mechanism: the drain's removal of Sensitive values, the redactor's dispositions per class, shape, sink
// and schema, the deny-all state, and what no sink ever sees.

namespace UE::Online::Trace
{

namespace
{
	/** The text every Sensitive value in these tests holds: no snapshot a sink receives may hold its bytes. */
	constexpr ANSICHAR SecretText[] = "s3cr3t-v4lue";

	/** Whether Bytes holds SecretText anywhere. */
	bool HoldsSecret(const void* const Data, const int32 NumBytes)
	{
		const int32 SecretLength = UE_ARRAY_COUNT(SecretText) - 1;
		const uint8* const Bytes = static_cast<const uint8*>(Data);
		for (int32 Start = 0; Start + SecretLength <= NumBytes; ++Start)
		{
			if (FMemory::Memcmp(Bytes + Start, SecretText, SecretLength) == 0)
			{
				return true;
			}
		}
		return false;
	}

	/** Every byte Array allocated, its elements and the storage past them. */
	template <typename T>
	bool HoldsSecretInAllocation(const TArray<T>& Array)
	{
		const int32 NumUsedBytes = Array.Num() * sizeof(T);
		const int32 NumAllocatedBytes = static_cast<int32>(Array.GetAllocatedSize());
#if defined(USING_MEMORY_SANITISER) && USING_MEMORY_SANITISER
		// Storage past the elements that nothing wrote is poisoned; this scan may read it.
		__msan_unpoison(reinterpret_cast<const uint8*>(Array.GetData()) + NumUsedBytes, NumAllocatedBytes - NumUsedBytes);
#endif
		return HoldsSecret(Array.GetData(), NumAllocatedBytes);
	}

	/** Keeps a copy of every snapshot, and scans every byte each snapshot holds for SecretText as it receives it. */
	struct FScanningSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Received.Add(Snapshot);
				bSawSecret |= HoldsSecretInAllocation(Snapshot.Values);
				bSawSecret |= HoldsSecretInAllocation(Snapshot.Attributes);
				bSawSecret |= HoldsSecretInAllocation(Snapshot.EventAttributes);
				bSawSecret |= HoldsSecret(&Snapshot, sizeof(Snapshot));
			}
		}

		TArray<FSpanSnapshot> Received;
		bool bSawSecret = false;
	};
}

TEST_CASE("Redaction - the drain copies no Sensitive value, span or event, into a snapshot: no byte of it reaches a sink, and each removal is counted", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider;
	FScanningSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FSpanContext Context;
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Span", { .Parent = FSpanParent::Root() });
		Context = Span.GetContext();
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Note, "kept");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, SecretText);
		UE_ONLINE_TRACE_ADD_EVENT(Span, "redaction.first", TestAttributes::Label, SecretText, TestAttributes::Count, 7);
		UE_ONLINE_TRACE_ADD_EVENT(Span, "redaction.second", TestAttributes::Note, "also kept");
		// The slot holds the value: only the drain's copy leaves it out, and DescribeSlot shows only its size.
		FSpanSnapshot Slot = Provider.RequireSlot(Context);
		CHECK(HoldsSecret(Slot.Values.GetData(), Slot.Values.Num()));
		// The test's own copy, which would be freed holding the value: a later case's snapshot could reuse its block,
		// and a scan of that snapshot's unused storage would find the value there.
		FMemory::Memzero(Slot.Values.GetData(), Slot.Values.Max());
	}
	REQUIRE(Provider.Pump() == 1);
	CHECK_FALSE(Sink.bSawSecret);
	REQUIRE(Sink.Received.Num() == 1);
	const FSpanSnapshot& Snapshot = Sink.Received[0];
	CHECK(Snapshot.NumRemovedValues == 2);
	REQUIRE(Snapshot.Attributes.Num() == 1);
	CHECK(Snapshot.GetString(Snapshot.Attributes[0]) == UTF8TEXTVIEW("kept"));
	REQUIRE(Snapshot.Events.Num() == 2);
	// Each event's attributes are re-indexed past what was removed.
	CHECK(Snapshot.Events[0].NumAttributes == 1);
	CHECK(Snapshot.Events[1].NumAttributes == 1);
	REQUIRE(Snapshot.EventAttributes.Num() == 2);
	REQUIRE(Snapshot.EventAttributes.IsValidIndex(Snapshot.Events[0].FirstAttribute));
	REQUIRE(Snapshot.EventAttributes.IsValidIndex(Snapshot.Events[1].FirstAttribute));
	CHECK(static_cast<int64>(Snapshot.EventAttributes[Snapshot.Events[0].FirstAttribute].Bits) == 7);
	CHECK(Snapshot.GetString(Snapshot.EventAttributes[Snapshot.Events[1].FirstAttribute]) == UTF8TEXTVIEW("also kept"));
	CHECK(Snapshot.Values.Num() == 4 + 9);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::SensitiveValuesRemoved) == 2);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::UnresolvedValuesRemoved) == 0);
}

TEST_CASE("Redaction - a value whose key no longer resolves is removed by the drain as a Sensitive one is", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider;
	FScanningSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Unresolved", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Note, SecretText);
	}
	// A new epoch empties the registry, so the key id the slot holds names no entry.
	Provider.GetRegistry().StartNewEpoch();
	REQUIRE(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	CHECK(Sink.Received[0].Attributes.IsEmpty());
	CHECK(Sink.Received[0].NumRemovedValues == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::UnresolvedValuesRemoved) == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::SensitiveValuesRemoved) == 0);
	CHECK_FALSE(Sink.bSawSecret);
}

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RedactId, "redaction.id", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RedactFree, "redaction.free", None, FreeText, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RedactKeptFree, "redaction.kept_free", None, FreeText, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(RedactPii, "redaction.pii", Pii, Enumerated, 64);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(RedactCount, Int64, "redaction.count", None);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(RedactDropped, Int64, "redaction.dropped", None);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(OddKey, "redaction.odd", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(NextKey, "redaction.next", None, Identifier, 64);

	/** The schema these tests register: keep a free-text key on Log, drop a key on Otlp, try to raise two ceilings. */
	FTracingSchema MakeTestSchema()
	{
		FTracingSchema Schema;
		Schema.SchemaUrl = TEXT("https://schemas.example.invalid/onlinetracing/1.0.0");
		Schema.Overrides = {
			{ TEXT("redaction.kept_free"), ETracingSink::Log, ETracingDisposition::Keep },
			{ TEXT("redaction.dropped"), ETracingSink::Otlp, ETracingDisposition::Drop },
			{ TEXT("test.label"), ETracingSink::Log, ETracingDisposition::Keep },
			{ TEXT("redaction.pii"), ETracingSink::Log, ETracingDisposition::Keep },
		};
		return Schema;
	}

	/** Keeps each snapshot it receives, which the pool has redacted for its sink kind, as a sink would. */
	struct FRedactingSink final : ISpanSnapshotSink
	{
		explicit FRedactingSink(const ETracingSink InSink)
			: Sink(InSink)
		{
		}

		virtual ETracingSink GetSink() const override
		{
			return Sink;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Received.Append(Snapshots.GetData(), Snapshots.Num());
		}

		/** The kept attribute named Name in Attributes, or null. */
		const FSpanAttributeSlot* Find(const TArray<FSpanAttributeSlot>& Attributes, const FTraceNameRegistry& Registry, const FAnsiStringView Name) const
		{
			return Attributes.FindByPredicate([&Registry, Name](const FSpanAttributeSlot& Each) { return Registry.Resolve(Each.Key) == Name; });
		}

		const ETracingSink Sink;
		TArray<FSpanSnapshot> Received;
	};

	/** What the drain's redaction for Sink dropped for Cause, read from the drain's counts laid out by hand. */
	uint64 GetDrops(const FTracingProvider& Provider, const ETracingSink Sink, const ETracingRedactionCause Cause)
	{
		const ETracingDrainCounter First = Sink == ETracingSink::Log ? ETracingDrainCounter::LogDroppedClass : ETracingDrainCounter::OtlpDroppedClass;
		return Provider.GetCounterTotals().Get(static_cast<ETracingDrainCounter>(static_cast<int32>(First) + static_cast<int32>(Cause)));
	}

	/** Every byte of each snapshot's values it receives, so a test can tell whether a value ever reached it. */
	struct FByteScanningSink final : ISpanSnapshotSink
	{
		explicit FByteScanningSink(const ETracingSink InSink)
			: Sink(InSink)
		{
		}

		virtual ETracingSink GetSink() const override
		{
			return Sink;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Bytes.Append(Snapshot.Values);
				++NumReceived;
			}
		}

		bool Saw(const FUtf8StringView Needle) const
		{
			for (int32 Start = 0; Start + Needle.Len() <= Bytes.Num(); ++Start)
			{
				if (FMemory::Memcmp(Bytes.GetData() + Start, Needle.GetData(), Needle.Len()) == 0)
				{
					return true;
				}
			}
			return false;
		}

		ETracingSink Sink;
		TArray<uint8> Bytes;
		int32 NumReceived = 0;
	};

	/** What Decide must answer, from the rulings: the ceiling, then deny-all, then an override or the shape. */
	ETracingDisposition Expected(const EAttributeSensitivity Sensitivity, const EAttributeShape Shape, const ETracingSink Sink, const bool bShippingRule, const bool bSchema,
		ETracingRedactionCause& OutCause)
	{
		if (Sensitivity == EAttributeSensitivity::Unclassified || Sensitivity == EAttributeSensitivity::Sensitive
			|| (Sensitivity == EAttributeSensitivity::Pii && Sink == ETracingSink::Log && bShippingRule))
		{
			OutCause = ETracingRedactionCause::Class;
			return ETracingDisposition::Drop;
		}
		if (!bSchema)
		{
			OutCause = ETracingRedactionCause::DenyAll;
			return ETracingDisposition::Drop;
		}
		if (Shape == EAttributeShape::FreeText)
		{
			OutCause = ETracingRedactionCause::Shape;
			return ETracingDisposition::Drop;
		}
		return ETracingDisposition::Keep;
	}
}

TEST_CASE("Redaction - every class and shape on both sinks, before and after the schema, under the Shipping rule both ways", "[OnlineTracing][Redaction]")
{
	const EAttributeSensitivity Classes[] = { EAttributeSensitivity::Unclassified, EAttributeSensitivity::None, EAttributeSensitivity::Pii, EAttributeSensitivity::Sensitive };
	const EAttributeShape Shapes[] = { EAttributeShape::Scalar, EAttributeShape::Enumerated, EAttributeShape::Identifier, EAttributeShape::FreeText };
	for (const bool bShippingRule : { false, true })
	{
		FTraceNameRegistryHolder Holder;
		FTracingRedactor Redactor(Holder.Get(), bShippingRule ? ELogPii::Drop : ELogPii::Keep);
		for (const bool bSchema : { false, true })
		{
			if (bSchema)
			{
				REQUIRE(Redactor.PublishSchema(MakeTestSchema()));
			}
			CHECK(Redactor.IsSchemaReady() == bSchema);
			for (const EAttributeSensitivity Class : Classes)
			{
				for (const EAttributeShape Shape : Shapes)
				{
					for (const ETracingSink Sink : { ETracingSink::Log, ETracingSink::Otlp })
					{
						CAPTURE(bShippingRule, bSchema, static_cast<int32>(Class), static_cast<int32>(Shape), static_cast<int32>(Sink));
						ETracingRedactionCause WantCause = ETracingRedactionCause::Count;
						const ETracingDisposition Want = Expected(Class, Shape, Sink, bShippingRule, bSchema, WantCause);
						ETracingRedactionCause Cause = ETracingRedactionCause::Count;
						CHECK(Redactor.Decide(ANSITEXTVIEW("project.key"), Class, Shape, Sink, Cause) == Want);
						if (Want == ETracingDisposition::Drop)
						{
							CHECK(Cause == WantCause);
						}
					}
				}
			}
			// As span or event attributes, OnlineTracing's own Resource key names drop before the schema as any other
			// key does; so does its error.type.
			ETracingRedactionCause Cause = ETracingRedactionCause::Count;
			const ETracingDisposition WantOwn = bSchema ? ETracingDisposition::Keep : ETracingDisposition::Drop;
			CHECK(Redactor.Decide(ANSITEXTVIEW("service.name"), EAttributeSensitivity::None, EAttributeShape::Identifier, ETracingSink::Log, Cause) == WantOwn);
			CHECK(Redactor.Decide(ANSITEXTVIEW("telemetry.sdk.version"), EAttributeSensitivity::None, EAttributeShape::Identifier, ETracingSink::Otlp, Cause) == WantOwn);
			CHECK(Redactor.Decide(ErrorTypeKey.GetName(), ErrorTypeKey.GetSensitivity(), ErrorTypeKey.GetShape(), ETracingSink::Log, Cause) == WantOwn);
		}
	}
}

TEST_CASE("Redaction - before the schema a project key named service.x drops with cause DenyAll on both sinks", "[OnlineTracing][Redaction]")
{
	FTraceNameRegistryHolder Holder;
	FTracingRedactor Redactor(Holder.Get(), ELogPii::Keep);
	const FAnsiStringView Names[] = { ANSITEXTVIEW("service.player_id"), ANSITEXTVIEW("service.version"), ANSITEXTVIEW("telemetry.sdk.extra"), ANSITEXTVIEW("service.name") };
	for (const FAnsiStringView Name : Names)
	{
		for (const EAttributeSensitivity Class : { EAttributeSensitivity::None, EAttributeSensitivity::Pii })
		{
			for (const ETracingSink Sink : { ETracingSink::Log, ETracingSink::Otlp })
			{
				CAPTURE(FString(Name), static_cast<int32>(Class), static_cast<int32>(Sink));
				ETracingRedactionCause Cause = ETracingRedactionCause::Count;
				CHECK(Redactor.Decide(Name, Class, EAttributeShape::Identifier, Sink, Cause) == ETracingDisposition::Drop);
				CHECK(Cause == ETracingRedactionCause::DenyAll);
			}
		}
	}
	// On the Resource only the five own keys, by exact name, pass the deny-all state.
	CHECK(FTracingRedactor::IsOwnResourceKey(ANSITEXTVIEW("service.name")));
	CHECK(FTracingRedactor::IsOwnResourceKey(ANSITEXTVIEW("telemetry.sdk.version")));
	CHECK_FALSE(FTracingRedactor::IsOwnResourceKey(ANSITEXTVIEW("service.version")));
	CHECK_FALSE(FTracingRedactor::IsOwnResourceKey(ANSITEXTVIEW("telemetry.sdk.extra")));
	CHECK_FALSE(FTracingRedactor::IsOwnResourceKey(ANSITEXTVIEW("Service.Name")));
}

TEST_CASE("Redaction - schema overrides are checked as registered: a bad key, a repeated key and sink, and a sink out of range each get one line", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedWarningCapture Warnings;
	FTraceNameRegistryHolder Holder;
	FTracingRedactor Redactor(Holder.Get(), ELogPii::Drop);
	FTracingSchema Schema;
	Schema.Overrides = {
		{ TEXT("redaction.id"), ETracingSink::Otlp, ETracingDisposition::Drop },
		{ TEXT("redaction.id"), ETracingSink::Otlp, ETracingDisposition::Keep },
		{ TEXT("redaction\tbad"), ETracingSink::Log, ETracingDisposition::Keep },
		{ TEXT(""), ETracingSink::Log, ETracingDisposition::Keep },
		{ TEXT("redaction.sink"), ETracingSink::Count, ETracingDisposition::Keep },
		{ TEXT("redaction.odd"), ETracingSink::Log, static_cast<ETracingDisposition>(2) },
	};
	REQUIRE(Redactor.PublishSchema(Schema));
	CHECK(Warnings.GetLines().Num() == 4);
	CHECK(Warnings.CountLinesWith(TEXT("[Redactor][schema_override_ignored] Reason=[Repeated]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Redactor][schema_override_ignored] Reason=[InvalidKey]")) == 2);
	CHECK(Warnings.CountLinesWith(TEXT("[Redactor][schema_override_ignored] Reason=[SinkOutOfRange]")) == 1);
	ETracingRedactionCause Cause = ETracingRedactionCause::Count;
	// The first override for a key and sink stays.
	CHECK(Redactor.Decide(ANSITEXTVIEW("redaction.id"), EAttributeSensitivity::None, EAttributeShape::Identifier, ETracingSink::Otlp, Cause) == ETracingDisposition::Drop);
	CHECK(Cause == ETracingRedactionCause::Schema);
	// A disposition that is not Keep is stored as Drop, and stays Drop once cached.
	const FAttributeKeyId Odd = Holder.Get().RegisterAttributeKey(OddKey);
	REQUIRE(Odd.IsValid());
	CHECK(Redactor.DecideKey(Odd, ETracingSink::Log, Cause) == ETracingDisposition::Drop);
	CHECK(Redactor.DecideKey(Odd, ETracingSink::Log, Cause) == ETracingDisposition::Drop);
	// A sink out of range drops, and writes no other key's entry.
	const FAttributeKeyId Plain = Holder.Get().RegisterAttributeKey(RedactId);
	const FAttributeKeyId Next = Holder.Get().RegisterAttributeKey(NextKey);
	REQUIRE(Next.GetValue() == Plain.GetValue() + 1);
	ETracingDisposition OutOfRange = ETracingDisposition::Keep;
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	ResetEnsureState();
	CHECK_ENSURE(OutOfRange = Redactor.DecideKey(Plain, ETracingSink::Count, Cause));
	CHECK(OutOfRange == ETracingDisposition::Drop);
	// The next key's own Log entry still decides by its own class and shape: a None identifier is kept.
	CHECK(Redactor.DecideKey(Next, ETracingSink::Log, Cause) == ETracingDisposition::Keep);
	CHECK(Redactor.GetNumOverrides() == 2);
}

TEST_CASE("Redaction - a refused override key is logged by its index and length, never as its text", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedWarningCapture Warnings;
	FTraceNameRegistryHolder Holder;
	FTracingRedactor Redactor(Holder.Get(), ELogPii::Drop);
	FTracingSchema Schema;
	Schema.Overrides = {
		{ TEXT("redaction.id"), ETracingSink::Otlp, ETracingDisposition::Drop },
		{ TEXT("x\n[Forged][span_record] trace_id=4bf92f3577b34da6a3ce929d0e0e4736"), ETracingSink::Log, ETracingDisposition::Keep },
	};
	REQUIRE(Redactor.PublishSchema(Schema));
	REQUIRE(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Redactor][schema_override_ignored] Reason=[InvalidKey], Index=[1], KeyLength=[65]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Forged")) == 0);
	CHECK(Warnings.CountLinesWith(TEXT("trace_id=")) == 0);
}

TEST_CASE("Redaction - a schema URL that is not printable text within its cap is stored empty, with one Warning that gives only its length", "[OnlineTracing][Redaction]")
{
	const FString AtCap = FString::ChrN(256, TEXT('u'));
	for (const FString& Url : { FString(TEXT("https://a.invalid/1\r\n[Forged][span_record] trace_id=1")), AtCap + TEXT("u") })
	{
		TestUtils::FScopedWarningCapture Warnings;
		FTraceNameRegistryHolder Holder;
		FTracingRedactor Redactor(Holder.Get(), ELogPii::Drop);
		FTracingSchema Schema;
		Schema.SchemaUrl = Url;
		REQUIRE(Redactor.PublishSchema(Schema));
		CHECK(Redactor.IsSchemaReady());
		CHECK(Redactor.GetSchemaUrl().IsEmpty());
		CHECK(Warnings.GetLines().Num() == 1);
		CHECK(Warnings.CountLinesWith(FString::Printf(TEXT("[Redactor][schema_url_ignored] UrlLength=[%d], MaxLength=[256]"), Url.Len())) == 1);
		CHECK(Warnings.CountLinesWith(TEXT("Forged")) == 0);
	}
	FTraceNameRegistryHolder Holder;
	FTracingRedactor Redactor(Holder.Get(), ELogPii::Drop);
	FTracingSchema Schema;
	Schema.SchemaUrl = AtCap;
	REQUIRE(Redactor.PublishSchema(Schema));
	CHECK(Redactor.GetSchemaUrl() == AtCap);
}

TEST_CASE("Redaction - an error code with a character outside the identifier set takes no registry entry and drops on every sink, counted as the shape's; an identifier code is kept", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [](FTracingProviderConfig& Config)
	{
		Config.bDropPiiFromLog = false;
	});
	REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), MakeTestSchema()));
	FRedactingSink Log(ETracingSink::Log);
	FRedactingSink Otlp(ETracingSink::Otlp);
	TestUtils::FScopedSnapshotSink LogRegistration(Provider.GetPool(), Log);
	TestUtils::FScopedSnapshotSink OtlpRegistration(Provider.GetPool(), Otlp);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Message", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Span, "Login failed for jane@example.com");
	}
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Code", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Span, "Auth.Login:E_TIMEOUT-2");
	}
	{
		// A code that replaces a message is kept, and the message is no longer there to drop.
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Replaced", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ERROR(Span, "Second message");
		UE_ONLINE_TRACE_SET_ERROR(Span, "E_SECOND");
	}
	{
		// Past error.type's cap, where its text would pass once cut: checked whole, and no cut is counted.
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.LongMessage", { .Parent = FSpanParent::Root() });
		const FAnsiString Long = FAnsiString::ChrN(200, 'e') + " jane";
		::UE::Online::Trace::Private::FSpanAccess::SetStatus(Span.GetHandle(), ESpanStatus::Error, Long);
	}
	const FTraceNameRegistry& Registry = Provider.GetRegistry();
	CHECK_FALSE(Registry.Find<ETraceNamePartition::ErrorCode>("Login failed for jane@example.com").IsValid());
	CHECK_FALSE(Registry.Find<ETraceNamePartition::ErrorCode>("Second message").IsValid());
	CHECK_FALSE(Registry.Find<ETraceNamePartition::ErrorCode>(FAnsiString::ChrN(128, 'e')).IsValid());
	CHECK(Registry.Find<ETraceNamePartition::ErrorCode>("Auth.Login:E_TIMEOUT-2").IsValid());
	REQUIRE(Registry.Find<ETraceNamePartition::ErrorCode>("E_SECOND").IsValid());
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingCounter::ByteCapCut) == 0);
	Provider.Pump();
	for (const FRedactingSink* const Sink : { &Log, &Otlp })
	{
		REQUIRE(Sink->Received.Num() == 4);
		CHECK_FALSE(Sink->Received[0].ErrorCode.IsValid());
		CHECK(Sink->Received[0].Status == ESpanStatus::Error);
		CHECK(Sink->Received[1].ErrorCode.IsValid());
		CHECK(Sink->Received[2].ErrorCode == Registry.Find<ETraceNamePartition::ErrorCode>("E_SECOND"));
		CHECK_FALSE(Sink->Received[3].ErrorCode.IsValid());
		CHECK(GetDrops(Provider.Get(), Sink->Sink, ETracingRedactionCause::Shape) == 2u);
	}
}

TEST_CASE("Redaction - a schema override drops a key or keeps a free-text key on its sink, never above the class's ceiling, and registers once", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedWarningCapture Warnings;
	for (const bool bShippingRule : { false, true })
	{
		CAPTURE(bShippingRule);
		FTraceNameRegistryHolder Holder;
		FTracingRedactor Redactor(Holder.Get(), bShippingRule ? ELogPii::Drop : ELogPii::Keep);
		REQUIRE(Redactor.PublishSchema(MakeTestSchema()));
		CHECK(Redactor.GetSchemaUrl() == TEXT("https://schemas.example.invalid/onlinetracing/1.0.0"));
		CHECK_FALSE(Redactor.PublishSchema(FTracingSchema()));
		CHECK(Redactor.GetSchemaUrl() == TEXT("https://schemas.example.invalid/onlinetracing/1.0.0"));
		ETracingRedactionCause Cause = ETracingRedactionCause::Count;
		CHECK(Redactor.Decide(RedactKeptFree.GetName(), EAttributeSensitivity::None, EAttributeShape::FreeText, ETracingSink::Log, Cause) == ETracingDisposition::Keep);
		CHECK(Redactor.Decide(RedactKeptFree.GetName(), EAttributeSensitivity::None, EAttributeShape::FreeText, ETracingSink::Otlp, Cause) == ETracingDisposition::Drop);
		CHECK(Cause == ETracingRedactionCause::Shape);
		CHECK(Redactor.Decide(RedactDropped.GetName(), EAttributeSensitivity::None, EAttributeShape::Scalar, ETracingSink::Otlp, Cause) == ETracingDisposition::Drop);
		CHECK(Cause == ETracingRedactionCause::Schema);
		CHECK(Redactor.Decide(RedactDropped.GetName(), EAttributeSensitivity::None, EAttributeShape::Scalar, ETracingSink::Log, Cause) == ETracingDisposition::Keep);
		// An override cannot keep a Sensitive key, or a Pii value on Log under the Shipping rule.
		CHECK(Redactor.Decide(TestAttributes::Label.GetName(), EAttributeSensitivity::Sensitive, EAttributeShape::Identifier, ETracingSink::Log, Cause) == ETracingDisposition::Drop);
		CHECK(Cause == ETracingRedactionCause::Class);
		CHECK(Redactor.Decide(RedactPii.GetName(), EAttributeSensitivity::Pii, EAttributeShape::Enumerated, ETracingSink::Log, Cause) == (bShippingRule ? ETracingDisposition::Drop : ETracingDisposition::Keep));
	}
}

TEST_CASE("Redaction - a sink's copy keeps only what its dispositions keep, before and after the schema; names stay, and the error code is error.type's", "[OnlineTracing][Redaction]")
{
	for (const bool bShippingRule : { false, true })
	{
		CAPTURE(bShippingRule);
		TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [bShippingRule](FTracingProviderConfig& Config)
		{
			Config.bDropPiiFromLog = bShippingRule;
		});
		FRedactingSink Log(ETracingSink::Log);
		FRedactingSink Otlp(ETracingSink::Otlp);
		TestUtils::FScopedSnapshotSink LogRegistration(Provider.GetPool(), Log);
		TestUtils::FScopedSnapshotSink OtlpRegistration(Provider.GetPool(), Otlp);
		const auto EndOne = []()
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Disposed", { .Parent = FSpanParent::Root() });
			UE_ONLINE_TRACE_SET_ATTR(Span, RedactId, "id-1");
			UE_ONLINE_TRACE_SET_ATTR(Span, RedactFree, "loose words");
			UE_ONLINE_TRACE_SET_ATTR(Span, RedactKeptFree, "kept free text");
			UE_ONLINE_TRACE_SET_ATTR(Span, RedactPii, "pii");
			UE_ONLINE_TRACE_SET_ATTR(Span, RedactDropped, 3);
			UE_ONLINE_TRACE_ADD_EVENT(Span, "redaction.event", RedactFree, "event text", RedactCount, 9);
			UE_ONLINE_TRACE_SET_ERROR(Span, "E_REDACTION");
		};
		const FTraceNameRegistry& Registry = Provider.GetRegistry();
		// Deny-all: every value drops on both sinks; the span's and the event's names stay.
		EndOne();
		Provider.Pump();
		for (const FRedactingSink* const Sink : { &Log, &Otlp })
		{
			REQUIRE(Sink->Received.Num() == 1);
			const FSpanSnapshot& Snapshot = Sink->Received[0];
			CHECK(Snapshot.Attributes.IsEmpty());
			CHECK(Snapshot.EventAttributes.IsEmpty());
			REQUIRE(Snapshot.Events.Num() == 1);
			CHECK(Snapshot.Events[0].NumAttributes == 0);
			CHECK(Registry.Resolve(Snapshot.Events[0].Name) == ANSITEXTVIEW("redaction.event"));
			CHECK(Registry.Resolve(Snapshot.Name) == ANSITEXTVIEW("Redaction.Disposed"));
			CHECK_FALSE(Snapshot.ErrorCode.IsValid());
			CHECK(Snapshot.Status == ESpanStatus::Error);
			// Under the Shipping rule the Pii value meets its ceiling on Log before the deny-all state.
			const bool bPiiCeiling = bShippingRule && Sink == &Log;
			CHECK(GetDrops(Provider.Get(), Sink->Sink, ETracingRedactionCause::DenyAll) == (bPiiCeiling ? 7u : 8u));
			CHECK(GetDrops(Provider.Get(), Sink->Sink, ETracingRedactionCause::Class) == (bPiiCeiling ? 1u : 0u));
		}

		REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), MakeTestSchema()));
		CHECK(Provider.Get().IsSchemaReady());
		EndOne();
		Provider.Pump();
		REQUIRE(Log.Received.Num() == 2);
		REQUIRE(Otlp.Received.Num() == 2);
		const FSpanSnapshot& OnLog = Log.Received[1];
		const FSpanSnapshot& OnOtlp = Otlp.Received[1];
		CHECK(Log.Find(OnLog.Attributes, Registry, RedactId.GetName()) != nullptr);
		CHECK(Log.Find(OnLog.Attributes, Registry, RedactFree.GetName()) == nullptr);
		CHECK(Log.Find(OnLog.Attributes, Registry, RedactKeptFree.GetName()) != nullptr);
		CHECK((Log.Find(OnLog.Attributes, Registry, RedactPii.GetName()) != nullptr) == !bShippingRule);
		CHECK(Log.Find(OnLog.Attributes, Registry, RedactDropped.GetName()) != nullptr);
		CHECK(Otlp.Find(OnOtlp.Attributes, Registry, RedactKeptFree.GetName()) == nullptr);
		CHECK(Otlp.Find(OnOtlp.Attributes, Registry, RedactPii.GetName()) != nullptr);
		CHECK(Otlp.Find(OnOtlp.Attributes, Registry, RedactDropped.GetName()) == nullptr);
		// The event's free text drops, its count stays, re-indexed.
		REQUIRE(OnLog.Events.Num() == 1);
		REQUIRE(OnLog.Events[0].NumAttributes == 1);
		REQUIRE(OnLog.EventAttributes.IsValidIndex(OnLog.Events[0].FirstAttribute));
		CHECK(static_cast<int64>(OnLog.EventAttributes[OnLog.Events[0].FirstAttribute].Bits) == 9);
		const FSpanAttributeSlot* const KeptId = Log.Find(OnLog.Attributes, Registry, RedactId.GetName());
		REQUIRE(KeptId != nullptr);
		CHECK(OnLog.GetString(*KeptId) == UTF8TEXTVIEW("id-1"));
		// A dropped value's bytes are zeroed in the sink's copy.
		const FUtf8StringView Free(UTF8TEXTVIEW("loose words"));
		bool bFreeTextLeft = false;
		for (int32 Start = 0; Start + Free.Len() <= OnLog.Values.Num(); ++Start)
		{
			bFreeTextLeft |= FMemory::Memcmp(OnLog.Values.GetData() + Start, Free.GetData(), Free.Len()) == 0;
		}
		CHECK_FALSE(bFreeTextLeft);
		CHECK(OnLog.ErrorCode.IsValid());
	}
}

TEST_CASE("Redaction - the pool hands each sink kind a copy redacted for it: no sink sees a value its kind drops, and nothing is copied for a kind with no sink", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [](FTracingProviderConfig& Config)
	{
		Config.bDropPiiFromLog = true;
	});
	FByteScanningSink Log(ETracingSink::Log);
	FByteScanningSink Otlp(ETracingSink::Otlp);
	// A sink that declares no sink kind receives nothing, whatever it does.
	FByteScanningSink NoKind(ETracingSink::Count);
	TOptional<TestUtils::FScopedSnapshotSink> LogRegistration(InPlace, Provider.GetPool(), Log);
	TestUtils::FScopedSnapshotSink OtlpRegistration(Provider.GetPool(), Otlp);
	TestUtils::FScopedSnapshotSink NoKindRegistration(Provider.GetPool(), NoKind);
	const auto EndOne = []()
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Kinds", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, RedactId, "id-needle");
		UE_ONLINE_TRACE_SET_ATTR(Span, RedactPii, "pii-needle");
		UE_ONLINE_TRACE_SET_ATTR(Span, RedactFree, "free-needle");
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "sensitive-needle");
	};
	EndOne();
	Provider.Pump();
	for (const FByteScanningSink* const Sink : { &Log, &Otlp })
	{
		CAPTURE(static_cast<int32>(Sink->Sink));
		CHECK(Sink->NumReceived == 1);
		CHECK_FALSE(Sink->Saw(UTF8TEXTVIEW("id-needle")));
		CHECK_FALSE(Sink->Saw(UTF8TEXTVIEW("pii-needle")));
		CHECK_FALSE(Sink->Saw(UTF8TEXTVIEW("free-needle")));
		CHECK_FALSE(Sink->Saw(UTF8TEXTVIEW("sensitive-needle")));
	}
	// Before the schema: the Pii value meets its ceiling on Log under the Shipping rule; every other value is denied.
	CHECK(GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::Class) == 1);
	CHECK(GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::DenyAll) == 2);
	CHECK(GetDrops(Provider.Get(), ETracingSink::Otlp, ETracingRedactionCause::DenyAll) == 3);

	REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), MakeTestSchema()));
	EndOne();
	Provider.Pump();
	CHECK(Log.Saw(UTF8TEXTVIEW("id-needle")));
	CHECK_FALSE(Log.Saw(UTF8TEXTVIEW("pii-needle")));
	CHECK(Otlp.Saw(UTF8TEXTVIEW("id-needle")));
	CHECK(Otlp.Saw(UTF8TEXTVIEW("pii-needle")));
	for (const FByteScanningSink* const Sink : { &Log, &Otlp })
	{
		CHECK_FALSE(Sink->Saw(UTF8TEXTVIEW("free-needle")));
		CHECK_FALSE(Sink->Saw(UTF8TEXTVIEW("sensitive-needle")));
	}
	CHECK(NoKind.NumReceived == 0);
	CHECK(NoKind.Bytes.IsEmpty());
	CHECK(GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::Shape) == 1);
	CHECK(GetDrops(Provider.Get(), ETracingSink::Otlp, ETracingRedactionCause::Shape) == 1);

	// With no Log sink, nothing is copied or redacted for Log.
	LogRegistration.Reset();
	const uint64 LogDrops = GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::Class) + GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::Shape);
	EndOne();
	Provider.Pump();
	CHECK(GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::Class) + GetDrops(Provider.Get(), ETracingSink::Log, ETracingRedactionCause::Shape) == LogDrops);
	CHECK(Otlp.NumReceived == 3);
}

TEST_CASE("Redaction - a drain with an Otlp sink alone redacts for Otlp only: it counts no drop for the Log sink", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider;
	FRedactingSink Otlp(ETracingSink::Otlp);
	TestUtils::FScopedSnapshotSink OtlpRegistration(Provider.GetPool(), Otlp);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.OtlpOnly", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, RedactFree, TEXT("free text"));
	}
	CHECK(Provider.Pump() == 1);
	CHECK(Otlp.Received.Num() == 1);
	CHECK(GetDrops(Provider.Get(), ETracingSink::Otlp, ETracingRedactionCause::Shape) == 1);
	for (int32 Cause = 0; Cause < static_cast<int32>(ETracingRedactionCause::Count); ++Cause)
	{
		CAPTURE(Cause);
		CHECK(GetDrops(Provider.Get(), ETracingSink::Log, static_cast<ETracingRedactionCause>(Cause)) == 0);
	}
}

TEST_CASE("Redaction - the event names the module owns pass the redactor and the deny-all state unchanged", "[OnlineTracing][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [](FTracingProviderConfig&) {});
	FRedactingSink Log(ETracingSink::Log);
	TestUtils::FScopedSnapshotSink LogRegistration(Provider.GetPool(), Log);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Redaction.Named", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_ADD_EVENT(Span, "suspended");
		UE_ONLINE_TRACE_ADD_EVENT(Span, "aborted");
	}
	Provider.Pump();
	REQUIRE(Log.Received.Num() == 1);
	REQUIRE(Log.Received[0].Events.Num() == 2);
	CHECK(Provider.GetRegistry().Resolve(Log.Received[0].Events[0].Name) == ANSITEXTVIEW("suspended"));
	CHECK(Provider.GetRegistry().Resolve(Log.Received[0].Events[1].Name) == ANSITEXTVIEW("aborted"));
	for (int32 Cause = 0; Cause < static_cast<int32>(ETracingRedactionCause::Count); ++Cause)
	{
		CHECK(GetDrops(Provider.Get(), ETracingSink::Log, static_cast<ETracingRedactionCause>(Cause)) == 0);
	}
}

} // UE::Online::Trace
