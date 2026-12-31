// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/UnrealMemory.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingProvider.h"
#include "CountingMalloc.h"
#include "LogTestUtils.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/TracingStats.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "Templates/Function.h"

#include <atomic>

// What allocates and what records on the drain's side: the counting allocator proxy, and tracing suppressed in the code
// the drain calls.

namespace UE::Online::Trace
{

namespace
{
	/** Runs OnReceive for each batch it receives, and counts the snapshots; it allocates nothing itself. */
	struct FCallbackSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			NumReceived += Snapshots.Num();
			if (OnReceive)
			{
				OnReceive();
			}
		}

		TFunction<void()> OnReceive;
		int32 NumReceived = 0;
	};

	/** Starts a root, sets an attribute, adds an event with an attribute, and ends it: a warm producer's work. */
	void ProduceSpan(const int32 Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Allocation.Span", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, Index);
		UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "warm");
		UE_ONLINE_TRACE_ADD_EVENT(Span, "allocation.event", TestAttributes::Flag, true);
		Span.End();
	}
}

TEST_CASE("Suppression - a span a snapshot sink starts records nothing: it claims no slot, and counts no drop, though it has its own span id", "[OnlineTracing][Suppression]")
{
	TestUtils::FScopedPoolProvider Provider;
	FCallbackSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FOwnedSpan Parent = StartSpan(OnlineTracingTestScope, "Suppression.Parent", { .Parent = FSpanParent::Root() });
	REQUIRE(Parent.IsRecording());
	const FSpanContext ParentContext = Parent.GetContext();
	StartSpan(OnlineTracingTestScope, "Suppression.Ended", { .Parent = FSpanParent::Root() }).End();
	bool bRecording = true;
	bool bInParentsTrace = false;
	int32 FreeDuringSink = 0;
	Sink.OnReceive = [&FreeDuringSink, &Provider, &ParentContext, &bRecording, &bInParentsTrace]()
	{
		FreeDuringSink = FSpanPoolTestAccess::GetFreeList(Provider.GetPool()).Num();
		FOwnedSpan FromSink = StartSpan(OnlineTracingTestScope, "Suppression.FromSink", { .Parent = ParentContext });
		bRecording = FromSink.IsRecording();
		bInParentsTrace = FromSink.GetContext().GetTraceId() == ParentContext.GetTraceId() && !(FromSink.GetContext().GetSpanId() == ParentContext.GetSpanId());
		FromSink.End();
		FreeDuringSink -= FSpanPoolTestAccess::GetFreeList(Provider.GetPool()).Num();
	};
	CHECK(Provider.Pump() == 1);
	CHECK_FALSE(bRecording);
	CHECK(bInParentsTrace);
	CHECK(FreeDuringSink == 0);
	CHECK(Provider.Get().GetNumDroppedSpans() == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
	Sink.OnReceive = nullptr;

	// Outside the sinks the thread records again.
	FOwnedSpan After = StartSpan(OnlineTracingTestScope, "Suppression.After", { .Parent = ParentContext });
	CHECK(After.IsRecording());
	After.End();
	Parent.End();
	CHECK(Provider.Pump() == 2);
}

TEST_CASE("Suppression - tracing is suppressed on whichever thread pumps, and only there", "[OnlineTracing][Suppression][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedPoolProvider Provider;
	FCallbackSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	StartSpan(OnlineTracingTestScope, "Suppression.Ended", { .Parent = FSpanParent::Root() }).End();
	bool bRecordingInSink = true;
	bool bRecordingAfter = false;
	Sink.OnReceive = [&bRecordingInSink]()
	{
		bRecordingInSink = StartSpan(OnlineTracingTestScope, "Suppression.FromSink", { .Parent = FSpanParent::Root() }).IsRecording();
	};
	TestUtils::RunOnOtherThread([&Provider, &bRecordingAfter]()
	{
		Provider.Pump();
		FOwnedSpan After = StartSpan(OnlineTracingTestScope, "Suppression.AfterOnPumper", { .Parent = FSpanParent::Root() });
		bRecordingAfter = After.IsRecording();
	});
	CHECK_FALSE(bRecordingInSink);
	CHECK(bRecordingAfter);
	Sink.OnReceive = nullptr;
	CHECK(Provider.Pump() == 1);
}

#if !PLATFORM_USES_FIXED_GMalloc_CLASS

TEST_CASE("Allocation - the counting proxy counts the allocations of the thread that armed it, and only while armed", "[OnlineTracing][Allocation]")
{
	TestUtils::FCountingMalloc::Arm();
	void* const Block = FMemory::Malloc(64);
	void* const Grown = FMemory::Realloc(Block, 256);
	FMemory::Free(Grown);
	CHECK(TestUtils::FCountingMalloc::Disarm() == 2);
	void* const Unarmed = FMemory::Malloc(64);
	FMemory::Free(Unarmed);
	CHECK(TestUtils::FCountingMalloc::GetNumAllocations() == 2);

	if (FPlatformProcess::SupportsMultithreading())
	{
		// Another thread allocates while this one is armed: not counted.
		std::atomic<bool> bGo = false;
		std::atomic<bool> bDone = false;
		TestUtils::FJoinedThread Other([&bGo, &bDone]()
		{
			const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
			while (!bGo.load() && FPlatformTime::Seconds() < GiveUpAt)
			{
				FPlatformProcess::Yield();
			}
			if (bGo.load())
			{
				FMemory::Free(FMemory::Malloc(64));
				bDone.store(true);
			}
		});
		TestUtils::FCountingMalloc::Arm();
		bGo.store(true);
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		while (!bDone.load() && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		// Read while armed: the other thread allocates before it sets the flag.
		const bool bOtherAllocatedWhileArmed = bDone.load();
		const uint64 NumWhileOtherAllocated = TestUtils::FCountingMalloc::Disarm();
		Other.Join();
		REQUIRE(bOtherAllocatedWhileArmed);
		CHECK(NumWhileOtherAllocated == 0);
	}
}

TEST_CASE("Allocation - a warm producer that starts, writes and ends spans allocates nothing", "[OnlineTracing][Allocation]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 256);
	// Warm: names and keys interned, the thread's state made.
	ProduceSpan(0);
	Provider.Pump();
	TestUtils::FCountingMalloc::Arm();
	for (int32 Index = 0; Index < 200; ++Index)
	{
		ProduceSpan(Index);
	}
	CHECK(TestUtils::FCountingMalloc::Disarm() == 0);
	CHECK(Provider.Pump() == 200);
}

TEST_CASE("Allocation - over many cycles the drainer allocates at most once per wake, with a sink", "[OnlineTracing][Allocation][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 64;
		Config.DrainInterval = FTimespan::Zero();
		Config.DrainBudget = 8;
	});
	FCallbackSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	const auto RunCycle = [&Drainer, &Sink](const int32 NumSpans)
	{
		const int32 Target = Sink.NumReceived + NumSpans;
		for (int32 Index = 0; Index < NumSpans; ++Index)
		{
			ProduceSpan(Index);
		}
		for (int32 Tick = 0; Tick < 64 && Sink.NumReceived < Target; ++Tick)
		{
			Drainer.TickOnce();
		}
		return Sink.NumReceived == Target;
	};
	// Warm: the loop's timer storage grown once.
	for (int32 Cycle = 0; Cycle < 4; ++Cycle)
	{
		REQUIRE(RunCycle(20));
	}
	const uint64 WakesBefore = FTracingDrainerTestAccess::GetNumTimersArmed(Drainer);
	TestUtils::FCountingMalloc::Arm();
	bool bAllDrained = true;
	// Each cycle on its own: a regression that allocates twice on some wakes and never on others shows here.
	int32 NumCyclesOverWakes = 0;
	for (int32 Cycle = 0; Cycle < 100; ++Cycle)
	{
		const uint64 AllocationsBefore = TestUtils::FCountingMalloc::GetNumAllocations();
		const uint64 TimersBefore = FTracingDrainerTestAccess::GetNumTimersArmed(Drainer);
		bAllDrained &= RunCycle(1 + Cycle % 20);
		NumCyclesOverWakes += TestUtils::FCountingMalloc::GetNumAllocations() - AllocationsBefore > FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) - TimersBefore ? 1 : 0;
	}
	const uint64 NumAllocations = TestUtils::FCountingMalloc::Disarm();
	const uint64 NumWakes = FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) - WakesBefore;
	CAPTURE(NumAllocations, NumWakes);
	CHECK(bAllDrained);
	CHECK(NumWakes == 100);
	CHECK(NumAllocations <= NumWakes);
	CHECK(NumCyclesOverWakes == 0);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
}

TEST_CASE("Allocation - a slot copied into a snapshot that held a copy before allocates nothing, however much the slot holds", "[OnlineTracing][Allocation]")
{
	// Five attributes a span, so a span can fill them with the five keys the tests declare.
	constexpr int32 MaxAttributes = 5;
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxAttributesPerSpan = MaxAttributes;
	});
	FOwnedSpan Small = StartSpan(OnlineTracingTestScope, "Allocation.Small", { .Parent = FSpanParent::Root() });
	FOwnedSpan Full = StartSpan(OnlineTracingTestScope, "Allocation.Full", { .Parent = FSpanParent::Root() });
	for (int32 Index = 0; Index < 8; ++Index)
	{
		UE_ONLINE_TRACE_SET_ATTR(Full, TestAttributes::Count, Index);
		UE_ONLINE_TRACE_ADD_EVENT(Full, "allocation.full_event", TestAttributes::Label, "a value that takes some of the span's bytes");
	}
	const uint32 SmallSlot = Provider.RequireSlot(Small.GetContext()).SlotIndex;
	const uint32 FullSlot = Provider.RequireSlot(Full.GetContext()).SlotIndex;
	FSpanSnapshot Snapshot;
	REQUIRE(Provider.GetPool().CopySlot(SmallSlot, Snapshot));
	// Reserved for a full slot by the first copy, so the second never grows a buffer, under the record lock or not.
	TestUtils::FCountingMalloc::Arm();
	const bool bCopied = Provider.GetPool().CopySlot(FullSlot, Snapshot);
	CHECK(TestUtils::FCountingMalloc::Disarm() == 0);
	CHECK(bCopied);
	CHECK(Snapshot.Events.Num() > 0);

	// A span whose attributes fill the slot's: the copy fills the reserved array to capacity without growing it.
	FOwnedSpan FullAttributes = StartSpan(OnlineTracingTestScope, "Allocation.FullAttributes", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(FullAttributes, TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ATTR(FullAttributes, TestAttributes::Flag, true);
	UE_ONLINE_TRACE_SET_ATTR(FullAttributes, TestAttributes::Ratio, 0.5);
	UE_ONLINE_TRACE_SET_ATTR(FullAttributes, TestAttributes::Label, "label");
	UE_ONLINE_TRACE_SET_ATTR(FullAttributes, TestAttributes::Note, "note");
	const uint32 AttributesSlot = Provider.RequireSlot(FullAttributes.GetContext()).SlotIndex;
	TestUtils::FCountingMalloc::Arm();
	const bool bCopiedAttributes = Provider.GetPool().CopySlot(AttributesSlot, Snapshot);
	CHECK(TestUtils::FCountingMalloc::Disarm() == 0);
	CHECK(bCopiedAttributes);
	CHECK(Snapshot.Attributes.Num() == MaxAttributes);
	Small.End();
	Full.End();
	FullAttributes.End();
	Provider.Pump();
}

TEST_CASE("Allocation - a full span that straddles a suspend gets its suspended event within the snapshot's reserve, and the drain allocates nothing", "[OnlineTracing][Allocation][Time]")
{
	/** Keeps the sizes of the last snapshot's event arrays, which are valid only during the call. */
	struct FSizeSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				NumEvents = Snapshot.Events.Num();
				NumEventTimes = Snapshot.EventUnixNanoseconds.Num();
				bSuspended = EnumHasAnyFlags(Snapshot.TimeFlags, ESpanTimeFlags::Suspended);
			}
		}

		int32 NumEvents = 0;
		int32 NumEventTimes = 0;
		bool bSuspended = false;
	};
	TestUtils::FScopedPoolProvider Provider;
	FSizeSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	const int32 MaxEvents = Provider.Get().GetBootConfig().MaxEventsPerSpan;
	// A first drain makes the anchor a suspend is mapped with.
	Provider.Pump();
	// The first pass warms what a drain touches once; the second must allocate nothing.
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		CAPTURE(Pass);
		FOwnedSpan Full = StartSpan(OnlineTracingTestScope, "Allocation.SuspendedFull", { .Parent = FSpanParent::Root() });
		for (int32 Index = 0; Index < MaxEvents; ++Index)
		{
			UE_ONLINE_TRACE_ADD_EVENT(Full, "allocation.suspended_event");
		}
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Full.End();
		TestUtils::FCountingMalloc::Arm();
		const int32 NumDrained = Provider.Pump();
		const auto NumAllocations = TestUtils::FCountingMalloc::Disarm();
		CHECK(NumDrained == 1);
		if (Pass == 1)
		{
			CHECK(NumAllocations == 0);
		}
		CHECK(Sink.bSuspended);
		CHECK(Sink.NumEvents == MaxEvents + 1);
		CHECK(Sink.NumEventTimes == MaxEvents + 1);
	}
}

TEST_CASE("Allocation - a warm stats publish with a listener bound allocates nothing, and one after a listener is removed is measured", "[OnlineTracing][Allocation][Stats]")
{
	TestUtils::FScopedPoolProvider Provider;
	int32 NumSeen = 0;
	const FDelegateHandle Kept = Provider.Get().OnStats().AddLambda([&NumSeen](const FTracingStats&) { ++NumSeen; });
	const FDelegateHandle Removed = Provider.Get().OnStats().AddLambda([](const FTracingStats&) {});
	const auto PublishOnce = [&Provider]()
	{
		StartSpan(OnlineTracingTestScope, "Allocation.Published", { .Parent = FSpanParent::Root() }).End();
		FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
		return Provider.Pump();
	};
	// The first publish warms what a drain and a publish touch once.
	PublishOnce();
	TestUtils::FCountingMalloc::Arm();
	PublishOnce();
	CHECK(TestUtils::FCountingMalloc::Disarm() == 0);
	Provider.Get().OnStats().Remove(Removed);
	TestUtils::FCountingMalloc::Arm();
	PublishOnce();
	const uint64 AfterUnbind = TestUtils::FCountingMalloc::Disarm();
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "first_publish_after_unbind", "Allocations=[{allocations}]", AfterUnbind);
	// The engine's broadcast compacts its invocation list after an unbind; measured here, it allocates nothing.
	CHECK(AfterUnbind == 0);
	TestUtils::FCountingMalloc::Arm();
	PublishOnce();
	CHECK(TestUtils::FCountingMalloc::Disarm() == 0);
	Provider.Get().OnStats().Remove(Kept);
	CHECK(NumSeen == 4);
}

TEST_CASE("Allocation - a warm drain that redacts a copy for each sink kind allocates nothing", "[OnlineTracing][Allocation][Redaction]")
{
	struct FKindSink final : ISpanSnapshotSink
	{
		explicit FKindSink(const ETracingSink InSink)
			: Sink(InSink)
		{
		}

		virtual ETracingSink GetSink() const override
		{
			return Sink;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			NumReceived += Snapshots.Num();
		}

		ETracingSink Sink;
		int32 NumReceived = 0;
	};
	TestUtils::FScopedPoolProvider Provider;
	FKindSink Log(ETracingSink::Log);
	FKindSink Otlp(ETracingSink::Otlp);
	TestUtils::FScopedSnapshotSink LogRegistration(Provider.GetPool(), Log);
	TestUtils::FScopedSnapshotSink OtlpRegistration(Provider.GetPool(), Otlp);
	for (int32 Pass = 0; Pass < 2; ++Pass)
	{
		CAPTURE(Pass);
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Allocation.Redacted", { .Parent = FSpanParent::Root() });
			UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Note, "a kept note");
			UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Label, "a removed label");
			UE_ONLINE_TRACE_ADD_EVENT(Span, "allocation.redacted_event", TestAttributes::Note, "an event note");
			UE_ONLINE_TRACE_SET_ERROR(Span, "E_ALLOCATION");
		}
		TestUtils::FCountingMalloc::Arm();
		const int32 NumDrained = Provider.Pump();
		const uint64 NumAllocations = TestUtils::FCountingMalloc::Disarm();
		CHECK(NumDrained == 1);
		if (Pass == 1)
		{
			CHECK(NumAllocations == 0);
		}
	}
	CHECK(Log.NumReceived == 2);
	CHECK(Otlp.NumReceived == 2);
}

#endif // !PLATFORM_USES_FIXED_GMalloc_CLASS

TEST_CASE("Suppression - the interface's suppression scope nests, holds on its own thread only, and makes a start record nothing", "[OnlineTracing][Suppression][Threads]")
{
	CHECK_FALSE(IsTracingSuppressedOnThisThread());
	TestUtils::FScopedPoolProvider Provider;
	{
		const FTracingSuppressionScope Outer;
		CHECK(IsTracingSuppressedOnThisThread());
		{
			const FTracingSuppressionScope Inner;
			CHECK(IsTracingSuppressedOnThisThread());
		}
		CHECK(IsTracingSuppressedOnThisThread());
		bool bSuppressedThere = true;
		TestUtils::RunOnOtherThread([&bSuppressedThere]()
		{
			bSuppressedThere = IsTracingSuppressedOnThisThread();
		});
		CHECK_FALSE(bSuppressedThere);
		const FOwnedSpan Suppressed = StartSpan(OnlineTracingTestScope, "Suppression.Interface", { .Parent = FSpanParent::Root() });
		CHECK(Suppressed.IsValid());
		CHECK_FALSE(Suppressed.IsRecording());
	}
	CHECK_FALSE(IsTracingSuppressedOnThisThread());
	CHECK(Provider.Get().GetNumLiveSpans() == 0);
}
} // UE::Online::Trace
