// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/PlatformTime.h"
#include "Misc/Optional.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingArrayBytes.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingProvider.h"
#include "Templates/AlignmentTemplates.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

// The span pool: its fixed store and the record each slot holds.

namespace UE::Online::Trace
{

namespace
{
	/** Whether code outside the module and its tests can drain a provider. */
	template <typename ProviderType>
	concept CCanPumpFromOutside = requires(ProviderType& Provider) { Provider.Pump(); };

	/** The span Id names, as its slot holds it, read under its lock. */
	FSpanSnapshot CopyRecorded(const FSpanPool& Pool, const FSpanRecordId Id)
	{
		FSpanSnapshot Snapshot;
		REQUIRE(Pool.CopySlot(Id.Index, Snapshot));
		return Snapshot;
	}
}

TEST_CASE("Span pool - at the default caps a slot takes 512 bytes or less, a whole number of cache lines, so 2048 slots stay within 1 MiB", "[OnlineTracing][SpanPool]")
{
	// The identity shares the header's line when both fit one, and starts the next line when they do not.
	constexpr bool bSharesLine = sizeof(FSpanRecordHeader) + sizeof(FSpanRecordIdentity) <= PLATFORM_CACHE_LINE_SIZE;
	CHECK(sizeof(FSpanRecord) == (bSharesLine ? 1 : 2) * PLATFORM_CACHE_LINE_SIZE);
	const FTracingBootConfig Defaults;
	const SIZE_T SlotBytes = FSpanPool::GetSlotBytes(Defaults);
	CAPTURE(SlotBytes);
	const SIZE_T Storage = Defaults.MaxAttributesPerSpan * sizeof(FSpanAttributeSlot) + Defaults.MaxEventsPerSpan * sizeof(FSpanEventSlot) + Defaults.MaxValueBytesPerSpan;
	CHECK(SlotBytes == Align(sizeof(FSpanRecord) + Storage, PLATFORM_CACHE_LINE_SIZE));
	CHECK(SlotBytes <= 512);
	CHECK(SlotBytes % PLATFORM_CACHE_LINE_SIZE == 0);
	CHECK(SlotBytes * Defaults.MaxLiveSpans <= 1024 * 1024);
}

TEST_CASE("Span pool - one allocation holds every slot, each a cache-line-aligned record with its identity after its header, on the next line when both do not fit one", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 5);
	const FSpanPool& Pool = Provider.GetPool();
	REQUIRE(Pool.GetNumSlots() == 5);
	CHECK(Pool.GetSlotBytes() == FSpanPool::GetSlotBytes(Provider.Get().GetBootConfig()));
	CHECK(Pool.GetAllocatedBytes() == 5 * Pool.GetSlotBytes());
	CHECK(Provider.Get().GetPoolBytes() == Pool.GetAllocatedBytes());
	const UPTRINT First = reinterpret_cast<UPTRINT>(&FSpanPoolTestAccess::GetRecord(Pool, 0));
	for (uint32 Index = 0; Index < Pool.GetNumSlots(); ++Index)
	{
		CAPTURE(Index);
		const FSpanRecord& Record = FSpanPoolTestAccess::GetRecord(Pool, Index);
		const UPTRINT Address = reinterpret_cast<UPTRINT>(&Record);
		CHECK(Address % PLATFORM_CACHE_LINE_SIZE == 0);
		CHECK(Address - First == Index * Pool.GetSlotBytes());
		const SIZE_T IdentityOffset = sizeof(FSpanRecordHeader) + sizeof(FSpanRecordIdentity) <= PLATFORM_CACHE_LINE_SIZE ? sizeof(FSpanRecordHeader) : PLATFORM_CACHE_LINE_SIZE;
		CHECK(reinterpret_cast<UPTRINT>(&Record.TraceId) - Address == IdentityOffset);
		CHECK(FSpanRecord::GetState(Record.StateWord.load()) == ESpanSlotState::Free);
		CHECK(FSpanRecord::GetGeneration(Record.StateWord.load()) == 1);
	}
}

TEST_CASE("Span pool - every per-span cap sizes the slot, and a pool of no slots allocates nothing", "[OnlineTracing][SpanPool]")
{
	FTracingBootConfig Small;
	Small.MaxAttributesPerSpan = 0;
	Small.MaxEventsPerSpan = 0;
	Small.MaxValueBytesPerSpan = 0;
	const SIZE_T Base = FSpanPool::GetSlotBytes(Small);
	CHECK(Base == sizeof(FSpanRecord));

	FTracingBootConfig Wide = Small;
	Wide.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
	Wide.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
	Wide.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
	const SIZE_T Expected = Base + 64 * sizeof(FSpanAttributeSlot) + 64 * sizeof(FSpanEventSlot) + 4096;
	CHECK(FSpanPool::GetSlotBytes(Wide) == Align(Expected, PLATFORM_CACHE_LINE_SIZE));

	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 0);
	CHECK(Provider.GetPool().GetNumSlots() == 0);
	CHECK(Provider.Get().GetPoolBytes() == 0);
	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.NoSlots", { .Parent = FSpanParent::Root() });
	CHECK(Span.IsValid());
	CHECK_FALSE(Span.IsRecording());
	CHECK(Provider.Get().GetNumDroppedSpans() == 1);
}

TEST_CASE("Span pool - a span in an enabled scope records into a free slot: its ids, parent, kind, scope, name and start cycles", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider;
	const FSpanContext Parent = TestUtils::MakeContext(30, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const uint64 Before = FPlatformTime::Cycles64();
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Record", { .Kind = ESpanKind::Client, .Parent = Parent });
	const uint64 After = FPlatformTime::Cycles64();
	REQUIRE(Span.IsRecording());
	CHECK(Provider.Get().GetNumLiveSpans() == 1);
	CHECK(Provider.Get().GetNumDroppedSpans() == 0);

	const FSpanSnapshot Recorded = Provider.RequireSlot(Span.GetContext());
	CHECK(Recorded.State == ESpanSlotState::Building);
	CHECK(Recorded.Generation == 1);
	CHECK(Recorded.TraceId == Parent.GetTraceId());
	CHECK(Recorded.SpanId == Span.GetContext().GetSpanId());
	CHECK(Recorded.ParentSpanId == Parent.GetSpanId());
	CHECK(Recorded.Flags == ETraceFlags::Sampled);
	// Sampled, it is not rolled for keeping: the backlog spares it anyway.
	CHECK(Recorded.RecordFlags == (ESpanRecordFlags::Recorded | ESpanRecordFlags::RemoteParent));
	CHECK(Recorded.Kind == ESpanKind::Client);
	CHECK(Provider.GetRegistry().Resolve(Recorded.Scope).Equals(ANSITEXTVIEW("OnlineTracing.Test"), ESearchCase::CaseSensitive));
	CHECK(Provider.GetRegistry().Resolve(Recorded.Name).Equals(ANSITEXTVIEW("Pool.Record"), ESearchCase::CaseSensitive));
	CHECK(Recorded.StartCycles >= Before);
	CHECK(Recorded.StartCycles <= After);
	CHECK(Recorded.EndCycles == 0);
	CHECK(Recorded.ProcessEpoch == 0);
	CHECK(Recorded.Status == ESpanStatus::Unset);
	Span.End();
}

TEST_CASE("Span pool - a root records with no parent span id, and its own new trace", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.Root", { .Parent = FSpanParent::Root() });
	REQUIRE(Span.IsRecording());
	const FSpanSnapshot Recorded = Provider.RequireSlot(Span.GetContext());
	CHECK(Recorded.TraceId.IsValid());
	CHECK_FALSE(Recorded.ParentSpanId.IsValid());
	CHECK(Recorded.RecordFlags == ESpanRecordFlags::Recorded);
	Span.End();
}

TEST_CASE("Span pool - End() moves the span to Ended with its end cycles, once; a later End() changes nothing", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider;
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.End", { .Parent = FSpanParent::Root() });
	const FSpanHandle Handle = Span.GetHandle();
	const FSpanContext Context = Span.GetContext();
	Span.End();
	CHECK_FALSE(Handle.IsRecording());
	CHECK(Provider.Get().GetNumLiveSpans() == 0);
	const FSpanSnapshot Ended = Provider.RequireSlot(Context);
	CHECK(Ended.State == ESpanSlotState::Ended);
	CHECK(Ended.Generation == 1);
	CHECK(Ended.EndCycles >= Ended.StartCycles);

	Handle.End();
	const FSpanSnapshot Again = Provider.RequireSlot(Context);
	CHECK(Again.State == ESpanSlotState::Ended);
	CHECK(Again.EndCycles == Ended.EndCycles);
}

TEST_CASE("Span pool - IsRecording holds only for the slot and generation the handle names, while the span takes writes", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 2);
	FSpanPool& Pool = Provider.GetPool();
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.IsRecording", { .Parent = FSpanParent::Root() });
	REQUIRE(Span.IsRecording());
	const FSpanSnapshot Recorded = Provider.RequireSlot(Span.GetContext());
	const FSpanRecordId Id{ Recorded.SlotIndex, Recorded.Generation };
	CHECK(Pool.IsRecording(Id));
	CHECK_FALSE(Pool.IsRecording(FSpanRecordId{ Id.Index, Id.Generation + 1 }));
	CHECK_FALSE(Pool.IsRecording(FSpanRecordId{ Id.Index, Id.Generation + (uint64(1) << 56) }));
	CHECK_FALSE(Pool.IsRecording(FSpanRecordId{ 1 - Id.Index, Id.Generation }));
	CHECK_FALSE(Pool.IsRecording(FSpanRecordId{ Pool.GetNumSlots(), Id.Generation }));
	CHECK_FALSE(Pool.IsRecording(FSpanRecordId{ FSpanRecord::NoSlot, Id.Generation }));
	// Ending through an id the span does not hold changes nothing.
	Pool.End(FSpanRecordId{ Id.Index, Id.Generation + 1 });
	Pool.End(FSpanRecordId{ Pool.GetNumSlots(), Id.Generation });
	CHECK(Pool.IsRecording(Id));
	CHECK(CopyRecorded(Pool, Id).State == ESpanSlotState::Building);
	Span.End();
	CHECK_FALSE(Pool.IsRecording(Id));
}

// Only the module's drainer and tests drain a provider.
static_assert(!CCanPumpFromOutside<FTracingProvider>, "The provider's Pump is private.");

TEST_CASE("Span pool - a slot copy is refused beyond the slots, and a free slot copies as Free", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	FSpanSnapshot Snapshot;
	Snapshot.SlotIndex = 7;
	CHECK_FALSE(Provider.GetPool().CopySlot(1, Snapshot));
	CHECK(Snapshot.SlotIndex == 7);
	REQUIRE(Provider.GetPool().CopySlot(0, Snapshot));
	CHECK(Snapshot.SlotIndex == 0);
	CHECK(Snapshot.State == ESpanSlotState::Free);
	CHECK(Snapshot.Generation == 1);
}

TEST_CASE("Span pool - its fixed bytes are its slots, the drain's batch of one index per slot and its snapshots' reserves", "[OnlineTracing][SpanPool][FixedBytes]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ FSpanPool::MaxSnapshotBatch + 3);
	const FSpanPool& Pool = Provider.GetPool();
	const FTracingBootConfig& Boot = Provider.Get().GetBootConfig();
	// Each array as the allocator reserves it, its rounding included.
	constexpr ETracingArrayAllocation Reserve = ETracingArrayAllocation::Reserve;
	const SIZE_T Snapshot = 2 * GetTracingArrayBytes<FSpanAttributeSlot>(Boot.MaxAttributesPerSpan, Reserve) + GetTracingArrayBytes<FSpanEventSlot>(Boot.MaxEventsPerSpan + 1, Reserve)
		+ GetTracingArrayBytes<int64>(Boot.MaxEventsPerSpan + 1, Reserve) + GetTracingArrayBytes<uint8>(Boot.MaxValueBytesPerSpan, Reserve);
	const SIZE_T Batch = GetTracingArrayBytes<FSpanSnapshot>(FSpanPool::MaxSnapshotBatch) + FSpanPool::MaxSnapshotBatch * Snapshot;
	// The slots, the drain's index per slot, its batch and one copy of it per sink kind.
	const SIZE_T Expected = FMemory::QuantizeSize(Pool.GetAllocatedBytes(), PLATFORM_CACHE_LINE_SIZE) + GetTracingArrayBytes<uint32>(Pool.GetNumSlots(), Reserve) + (1 + NumTracingSinks) * Batch;
	CHECK(FSpanPool::GetFixedBytes(Boot) == Expected);
	CHECK(Pool.GetFixedBytes() == Expected);
	CHECK(Provider.Get().GetCappedBytes() == Pool.GetFixedBytes());
	FTracingBootConfig NoSlots = Boot;
	NoSlots.MaxLiveSpans = 0;
	CHECK(FSpanPool::GetFixedBytes(NoSlots) == 0);
}

TEST_CASE("Span pool - a slot is sized from caps clamped to their ranges, so a config that was never sanitized cannot size it past them", "[OnlineTracing][SpanPool]")
{
	FTracingBootConfig Negative;
	Negative.MaxAttributesPerSpan = -5;
	Negative.MaxEventsPerSpan = -1;
	Negative.MaxValueBytesPerSpan = -100;
	CHECK(FSpanPool::GetSlotBytes(Negative) == sizeof(FSpanRecord));
	FTracingBootConfig Huge;
	Huge.MaxAttributesPerSpan = 1000;
	Huge.MaxEventsPerSpan = 1000;
	Huge.MaxValueBytesPerSpan = 100000;
	FTracingBootConfig Top;
	Top.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
	Top.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
	Top.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
	CHECK(FSpanPool::GetSlotBytes(Huge) == FSpanPool::GetSlotBytes(Top));
}

TEST_CASE("Span pool - a span started with no kind records as Internal, and a default record id names no span", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pool.DefaultKind", { .Parent = FSpanParent::Root() });
	REQUIRE(Span.IsRecording());
	const FSpanSnapshot Recorded = Provider.RequireSlot(Span.GetContext());
	CHECK(Recorded.Kind == ESpanKind::Internal);
	// A request built without a kind asks for Internal too.
	// The name is built first: a consteval constructor inside an aggregate that also takes a run-time value does not
	// compile on every supported toolchain.
	constexpr FSpanName DefaultKindName("Pool.DefaultKind");
	const FSpanStartRequest Request{ OnlineTracingTestScope, DefaultKindName };
	CHECK(Request.Kind == ESpanKind::Internal);
	// The span is in slot 0 at generation 1; a default id must not reach it.
	CHECK_FALSE(Provider.GetPool().IsRecording(FSpanRecordId()));
	Span.End();
}

TEST_CASE("Span pool - span kinds follow OTLP's numbering", "[OnlineTracing][SpanPool]")
{
	CHECK(ToOtlpSpanKind(ESpanKind::Internal) == 1);
	CHECK(ToOtlpSpanKind(ESpanKind::Server) == 2);
	CHECK(ToOtlpSpanKind(ESpanKind::Client) == 3);
	CHECK(ToOtlpSpanKind(ESpanKind::Producer) == 4);
	CHECK(ToOtlpSpanKind(ESpanKind::Consumer) == 5);
}

TEST_CASE("Span pool - the provider sizes its pool from its boot config, clamped: MaxLiveSpans slots with the per-span caps", "[OnlineTracing][SpanPool]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 3;
		Config.Boot.MaxAttributesPerSpan = 100;
		Config.Boot.MaxValueBytesPerSpan = -1;
	});
	CHECK(Warnings.GetLines().Num() == 2);
	const FTracingBootConfig& Boot = Provider.Get().GetBootConfig();
	CHECK(Boot.MaxAttributesPerSpan == FTracingBootConfig::AttributesPerSpanRange.Max);
	CHECK(Boot.MaxValueBytesPerSpan == 0);
	CHECK(Provider.GetPool().GetNumSlots() == 3);
	CHECK(Provider.GetPool().GetSlotBytes() == FSpanPool::GetSlotBytes(Boot));
}

} // UE::Online::Trace
