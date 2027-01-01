// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Misc/ScopeExit.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/PlatformTLS.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Optional.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TestMacros/Assertions.h"
#include "Tests/EnsureScope.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// Pump and slot lifetime: how ended spans leave the pool, and how their slots come back.

namespace UE::Online::Trace
{

namespace
{
	/** Keeps a copy of every snapshot it receives, and the size of each batch. */
	struct FTestSnapshotSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Batches.Add(Snapshots.Num());
			Received.Append(Snapshots.GetData(), Snapshots.Num());
			if (OnReceive)
			{
				OnReceive();
			}
		}

		const FSpanSnapshot* Find(const FSpanContext& Context) const
		{
			return Received.FindByPredicate([&Context](const FSpanSnapshot& Snapshot)
			{
				return Snapshot.TraceId == Context.GetTraceId() && Snapshot.SpanId == Context.GetSpanId();
			});
		}

		TArray<FSpanSnapshot> Received;
		TArray<int32> Batches;
		TFunction<void()> OnReceive;
	};

	/** A pool provider with a test sink added to its pool. */
	struct FPumpedProvider : TestUtils::FScopedPoolProvider
	{
		explicit FPumpedProvider(const int32 MaxLiveSpans = TestUtils::DefaultPoolTestSlots)
			: FScopedPoolProvider(MaxLiveSpans)
		{
			GetPool().AddSnapshotSink(Sink);
		}

		~FPumpedProvider()
		{
			// Drained here, while the sink is still added, so the base finds nothing left to drain.
			Pump();
			GetPool().RemoveSnapshotSink(Sink);
		}

		FTestSnapshotSink Sink;
	};
}

TEST_CASE("Pump - a sink registered through the scoped helper receives drains while it lives and none once it is gone", "[OnlineTracing][SpanPool][Pump]")
{
	TestUtils::FScopedPoolProvider Provider;
	FTestSnapshotSink Sink;
	{
		TestUtils::FScopedSnapshotSink Registration(Provider.GetPool(), Sink);
		StartSpan(OnlineTracingTestScope, "Pump.WhileRegistered", { .Parent = FSpanParent::Root() }).End();
		CHECK(Provider.Pump() == 1);
	}
	StartSpan(OnlineTracingTestScope, "Pump.AfterRegistration", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Pump() == 1);
	CHECK(Sink.Received.Num() == 1);
}

TEST_CASE("Pump - drains every ended span once, in the order they ended, to every sink, and returns how many it drained", "[OnlineTracing][SpanPool][Pump]")
{
	FPumpedProvider Provider;
	FTestSnapshotSink Second;
	TestUtils::FScopedSnapshotSink SecondRegistration(Provider.GetPool(), Second);
	FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Pump.First", { .Parent = FSpanParent::Root() });
	FOwnedSpan Middle = StartSpan(OnlineTracingTestScope, "Pump.Middle", { .Parent = FSpanParent::Root() });
	FOwnedSpan Last = StartSpan(OnlineTracingTestScope, "Pump.Last", { .Parent = FSpanParent::Root() });
	FOwnedSpan Live = StartSpan(OnlineTracingTestScope, "Pump.Live", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_SET_ATTR(Middle, TestAttributes::Count, 5);
	UE_ONLINE_TRACE_ADD_EVENT(Middle, "pump.event", TestAttributes::Note, "kept");
	const FSpanContext FirstContext = First.GetContext();
	const FSpanContext MiddleContext = Middle.GetContext();
	const FSpanContext LastContext = Last.GetContext();
	Middle.End();
	First.End();
	Last.End();
	CHECK(Provider.Get().GetNumPendingSpans() == 3);

	CHECK(Provider.Pump() == 3);
	REQUIRE(Provider.Sink.Received.Num() == 3);
	CHECK(Provider.Sink.Received[0].SpanId == MiddleContext.GetSpanId());
	CHECK(Provider.Sink.Received[1].SpanId == FirstContext.GetSpanId());
	CHECK(Provider.Sink.Received[2].SpanId == LastContext.GetSpanId());
	CHECK(Second.Received.Num() == 3);
	for (const FSpanSnapshot& Snapshot : Provider.Sink.Received)
	{
		CHECK(Snapshot.State == ESpanSlotState::Ended);
		CHECK(Snapshot.Generation == 1);
	}
	const FSpanSnapshot* const Drained = Provider.Sink.Find(MiddleContext);
	REQUIRE(Drained);
	REQUIRE(Drained->Attributes.Num() == 1);
	CHECK(static_cast<int64>(Drained->Attributes[0].Bits) == 5);
	REQUIRE(Drained->Events.Num() == 1);
	REQUIRE(Drained->EventAttributes.Num() == 1);
	CHECK(Drained->GetString(Drained->EventAttributes[0]) == UTF8TEXTVIEW("kept"));
	CHECK(Provider.GetRegistry().Resolve(Drained->Name).Equals(ANSITEXTVIEW("Pump.Middle"), ESearchCase::CaseSensitive));

	CHECK(Provider.Get().GetNumPendingSpans() == 0);
	CHECK(Provider.Get().GetNumLiveSpans() == 1);
	CHECK(Provider.Pump() == 0);
	CHECK(Provider.Sink.Batches.Num() == 1);
	Live.End();
}

TEST_CASE("Pump - a slot's generation wraps within a record id's bound, so the id of every span it holds unpacks whole", "[OnlineTracing][SpanPool][Pump]")
{
	FPumpedProvider Provider(/*MaxLiveSpans*/ 1);
	FSpanPool& Pool = Provider.GetPool();
	FSpanPoolTestAccess::SetFreeGeneration(Pool, 0, FSpanRecordId::MaxGeneration);
	FOwnedSpan Last = StartSpan(OnlineTracingTestScope, "Pump.LastGeneration", { .Parent = FSpanParent::Root() });
	REQUIRE(Last.IsRecording());
	CHECK(Provider.RequireSlot(Last.GetContext()).Generation == FSpanRecordId::MaxGeneration);
	Last.End();
	REQUIRE(Provider.Pump() == 1);
	FSpanSnapshot Free;
	REQUIRE(Pool.CopySlot(0, Free));
	CHECK(Free.Generation == 0);
	const FOwnedSpan Wrapped = StartSpan(OnlineTracingTestScope, "Pump.Wrapped", { .Parent = FSpanParent::Root() });
	CHECK(Wrapped.IsRecording());
}

TEST_CASE("Pump - a drained slot is free with its next generation, its record reset, and a stale handle reaches nothing", "[OnlineTracing][SpanPool][Pump]")
{
	FPumpedProvider Provider(/*MaxLiveSpans*/ 1);
	FSpanPool& Pool = Provider.GetPool();
	FOwnedSpan Old = StartSpan(OnlineTracingTestScope, "Pump.Old", { .Parent = TestUtils::MakeContext(50, ETraceFlags::Sampled) });
	const FSpanHandle OldHandle = Old.GetHandle();
	UE_ONLINE_TRACE_SET_ATTR(Old, TestAttributes::Note, "old value");
	UE_ONLINE_TRACE_ADD_EVENT(Old, "pump.old", TestAttributes::Count, 1);
	UE_ONLINE_TRACE_SET_ERROR(Old, "pump.old_error");
	Old.End();
	REQUIRE(Provider.Pump() == 1);
	FSpanSnapshot Free;
	REQUIRE(Pool.CopySlot(0, Free));
	CHECK(Free.State == ESpanSlotState::Free);
	CHECK(Free.Generation == 2);
	CHECK(FSpanPoolTestAccess::GetFreeList(Pool) == TArray<uint32>({ 0 }));

	FOwnedSpan New = StartSpan(OnlineTracingTestScope, "Pump.New", { .Parent = FSpanParent::Root() });
	REQUIRE(New.IsRecording());
	CHECK_FALSE(OldHandle.IsRecording());
	UE_ONLINE_TRACE_SET_ATTR(OldHandle, TestAttributes::Count, 99);
	UE_ONLINE_TRACE_SET_OK(OldHandle);
	OldHandle.End();
	CHECK(New.IsRecording());
	const FSpanSnapshot Reused = Provider.RequireSlot(New.GetContext());
	CHECK(Reused.SlotIndex == 0);
	CHECK(Reused.Generation == 2);
	CHECK(Reused.State == ESpanSlotState::Building);
	CHECK(Reused.Attributes.IsEmpty());
	CHECK(Reused.EventAttributes.IsEmpty());
	CHECK(Reused.Events.IsEmpty());
	CHECK(Reused.Values.IsEmpty());
	CHECK(Reused.Status == ESpanStatus::Unset);
	CHECK_FALSE(Reused.ErrorCode.IsValid());
	CHECK_FALSE(Reused.ParentSpanId.IsValid());
	CHECK(Reused.EndCycles == 0);
	CHECK(Reused.NumDroppedAttributes == 0);
	CHECK(Reused.NumTruncatedValues == 0);
	New.End();
}

TEST_CASE("Pump - sinks get the snapshots in batches of at most the batch size, and freed slots return as one chain per batch", "[OnlineTracing][SpanPool][Pump]")
{
	constexpr int32 NumSpans = FSpanPool::MaxSnapshotBatch + 8;
	FPumpedProvider Provider(/*MaxLiveSpans*/ NumSpans);
	for (int32 Index = 0; Index < NumSpans; ++Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.Batch", { .Parent = FSpanParent::Root() });
	}
	const uint64 TagBefore = FSpanPoolTestAccess::GetFreeTag(Provider.GetPool());
	CHECK(Provider.Pump() == NumSpans);
	CHECK(Provider.Sink.Batches == TArray<int32>({ FSpanPool::MaxSnapshotBatch, 8 }));
	CHECK(Provider.Sink.Received.Num() == NumSpans);
	CHECK(FSpanPoolTestAccess::GetFreeList(Provider.GetPool()).Num() == NumSpans);
	CHECK(FSpanPoolTestAccess::GetFreeTag(Provider.GetPool()) == TagBefore + 2);
}

TEST_CASE("Pump - slots drained in an earlier batch are claimable while a sink receives a later one", "[OnlineTracing][SpanPool][Pump]")
{
	constexpr int32 NumSpans = FSpanPool::MaxSnapshotBatch + 1;
	FPumpedProvider Provider(/*MaxLiveSpans*/ NumSpans);
	for (int32 Index = 0; Index < NumSpans; ++Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.Full", { .Parent = FSpanParent::Root() });
		REQUIRE(Span.IsRecording());
	}
	// A sink starts no recorded span, since the drain suppresses tracing in it: it reads the free list instead.
	TArray<int32> NumFree;
	Provider.Sink.OnReceive = [&NumFree, &Provider]()
	{
		NumFree.Add(FSpanPoolTestAccess::GetFreeList(Provider.GetPool()).Num());
	};
	CHECK(Provider.Pump() == NumSpans);
	Provider.Sink.OnReceive = nullptr;
	CHECK(NumFree == TArray<int32>({ FSpanPool::MaxSnapshotBatch, NumSpans }));
}

TEST_CASE("Pump - after a drain the next end wakes again: the detached list leaves the terminator behind", "[OnlineTracing][SpanPool][Pump]")
{
	FPumpedProvider Provider;
	int32 NumWakes = 0;
	Provider.GetPool().SetWakeHook([&NumWakes]() { ++NumWakes; });
	{
		FOwnedSpan A = StartSpan(OnlineTracingTestScope, "Pump.Wake", { .Parent = FSpanParent::Root() });
		FOwnedSpan B = StartSpan(OnlineTracingTestScope, "Pump.Wake", { .Parent = FSpanParent::Root() });
	}
	CHECK(NumWakes == 1);
	CHECK(Provider.Pump() == 2);
	CHECK(FSpanPoolTestAccess::GetExportList(Provider.GetPool()).IsEmpty());
	{
		FOwnedSpan C = StartSpan(OnlineTracingTestScope, "Pump.Wake", { .Parent = FSpanParent::Root() });
	}
	CHECK(NumWakes == 2);
	Provider.GetPool().SetWakeHook(nullptr);
}

TEST_CASE("Pump - called from a sink, under the drain lock, it fails an ensure and drains nothing", "[OnlineTracing][SpanPool][Pump]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("The outer drain runs on a thread of its own.");
	}
	FPumpedProvider Provider;
	int32 Nested = -1;
	int32 NumEnsures = 0;
	// Only the outer drain reaches the drain lock.
	int32 NumAtDrainLock = 0;
#if UE_ONLINE_TRACING_TEST_SEAMS
	Provider.GetPool().SetFaultHook([&NumAtDrainLock](const FSpanPool::EFaultPoint Point, uint32)
	{
		NumAtDrainLock += Point == FSpanPool::EFaultPoint::BeforeDrainLock ? 1 : 0;
	});
#endif
	Provider.Sink.OnReceive = [&Provider, &Nested, &NumEnsures]()
	{
#if DO_ENSURE
		ResetEnsureState();
		FEnsureScope Ensures([](const FEnsureHandlerArgs&) { return true; });
		Nested = Provider.Pump();
		NumEnsures = Ensures.GetCount();
#else
		Nested = Provider.Pump();
#endif
	};
	{
		FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Pump.Outer", { .Parent = FSpanParent::Root() });
	}
	// On a thread of its own, so a nested Pump that waits for the lock its thread holds stops the run, never hangs it.
	int32 NumOuter = -1;
	{
		TestUtils::FJoinedThread Outer([&Provider, &NumOuter]()
		{
			NumOuter = Provider.Pump();
		});
		Outer.Join();
	}
	CHECK(NumOuter == 1);
	Provider.Sink.OnReceive = nullptr;
#if UE_ONLINE_TRACING_TEST_SEAMS
	Provider.GetPool().SetFaultHook(nullptr);
	CHECK(NumAtDrainLock == 1);
#endif
	CHECK(Nested == 0);
#if DO_ENSURE
	CHECK(NumEnsures == 1);
#endif
	CHECK(Provider.Sink.Received.Num() == 1);
}

TEST_CASE("Pump - a sink that adds or removes a sink while it receives is refused by an ensure, and the sinks stay as they were", "[OnlineTracing][SpanPool][Pump]")
{
#if DO_ENSURE
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FPumpedProvider Provider;
	FTestSnapshotSink Other;
	int32 NumEnsures = 0;
	Provider.Sink.OnReceive = [&Provider, &Other, &NumEnsures]()
	{
		ResetEnsureState();
		FEnsureScope Ensures([](const FEnsureHandlerArgs&) { return true; });
		Provider.GetPool().RemoveSnapshotSink(Provider.Sink);
		Provider.GetPool().AddSnapshotSink(Other);
		NumEnsures = Ensures.GetCount();
	};
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.SinkChange", { .Parent = FSpanParent::Root() });
	}
	CHECK(Provider.Pump() == 1);
	Provider.Sink.OnReceive = nullptr;
	CHECK(NumEnsures == 2);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.SinkChange", { .Parent = FSpanParent::Root() });
	}
	CHECK(Provider.Pump() == 1);
	CHECK(Provider.Sink.Received.Num() == 2);
	CHECK(Other.Received.IsEmpty());
	Provider.GetPool().RemoveSnapshotSink(Other);
#else
	SKIP("Only builds with ensures refuse a sink change from a sink.");
#endif
}

TEST_CASE("Pump - a sink added and removed on another thread while one thread pumps changes the list only between drains", "[OnlineTracing][SpanPool][Pump][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumRounds = 2000;
	FPumpedProvider Provider;
	FTestSnapshotSink Changing;
	TestUtils::FStartBarrier Barrier(2);
	{
		TestUtils::FJoinedThread Pumper([&Barrier, &Provider]()
		{
			Barrier.Arrive();
			for (int32 Round = 0; Round < NumRounds; ++Round)
			{
				{
					FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.SinkThreads", { .Parent = FSpanParent::Root() });
				}
				Provider.Pump();
			}
		});
		TestUtils::FJoinedThread Changer([&Barrier, &Provider, &Changing]()
		{
			Barrier.Arrive();
			for (int32 Round = 0; Round < NumRounds; ++Round)
			{
				TestUtils::FScopedSnapshotSink ChangingRegistration(Provider.GetPool(), Changing);
			}
		});
		Pumper.Join();
		Changer.Join();
	}
	REQUIRE(Barrier.AllArrived());
	CHECK(Provider.Sink.Received.Num() == NumRounds);
	CHECK(Changing.Received.Num() <= NumRounds);
	CHECK(Provider.Get().GetNumDroppedSpans() == 0);
}

TEST_CASE("Pump - a sink added on another thread during a drain waits for the drain lock, so no batch of that drain reaches it", "[OnlineTracing][SpanPool][Pump][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
#if UE_ONLINE_TRACING_TEST_SEAMS
	FPumpedProvider Provider(/*MaxLiveSpans*/ 2 * FSpanPool::MaxSnapshotBatch);
	FTestSnapshotSink Changing;
	std::atomic<bool> bWaitsForSinkLock = false;
	std::atomic<bool> bAdded = false;
	bool bAdderWaited = false;
	bool bAddedDuringDrain = true;
	int32 NumBatches = 0;
	// Cleared on any exit, once the adder is joined and before the locals they capture go.
	ON_SCOPE_EXIT
	{
		Provider.Sink.OnReceive = nullptr;
		Provider.GetPool().SetFaultHook(nullptr);
	};
	TOptional<TestUtils::FJoinedThread> Adder;
	Provider.GetPool().SetFaultHook([&bWaitsForSinkLock](const FSpanPool::EFaultPoint Point, uint32)
	{
		if (Point == FSpanPool::EFaultPoint::BeforeSinkLockWait)
		{
			bWaitsForSinkLock.store(true);
		}
	});
	Provider.Sink.OnReceive = [&Provider, &Changing, &bWaitsForSinkLock, &bAdded, &bAdderWaited, &bAddedDuringDrain, &Adder, &NumBatches]()
	{
		if (NumBatches++ > 0)
		{
			return;
		}
		Adder.Emplace([&Provider, &Changing, &bAdded]()
		{
			Provider.GetPool().AddSnapshotSink(Changing);
			bAdded.store(true);
		});
		bAdderWaited = TestUtils::WaitUntil([&bWaitsForSinkLock]()
		{
			return bWaitsForSinkLock.load();
		});
		bAddedDuringDrain = bAdded.load();
	};
	// Two batches, so a list changed inside the drain would reach the second.
	for (int32 Index = 0; Index < FSpanPool::MaxSnapshotBatch + 1; ++Index)
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.AddDuringDrain", { .Parent = FSpanParent::Root() });
	}
	CHECK(Provider.Pump() == FSpanPool::MaxSnapshotBatch + 1);
	REQUIRE(Adder.IsSet());
	Adder->Join();
	CHECK(bAdderWaited);
	CHECK(NumBatches == 2);
	CHECK_FALSE(bAddedDuringDrain);
	CHECK(Changing.Received.IsEmpty());
	Provider.GetPool().RemoveSnapshotSink(Changing);
#else
	SKIP("Only test targets have the fault seam.");
#endif
}
TEST_CASE("Pump - an export entry whose slot has not ended fails an ensure naming the slot and its state, and the span stays live", "[OnlineTracing][SpanPool][Pump]")
{
#if DO_ENSURE
	FPumpedProvider Provider(/*MaxLiveSpans*/ 2);
	FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Pump.NotEnded", { .Parent = FSpanParent::Root() });
	FOwnedSpan Live = StartSpan(OnlineTracingTestScope, "Pump.NotEnded", { .Parent = FSpanParent::Root() });
	const FSpanSnapshot Slot = Provider.RequireSlot(Live.GetContext());
	FSpanPoolTestAccess::PushExport(Provider.GetPool(), Slot.SlotIndex);
	int32 NumEnsures = 0;
	FString Message;
	{
		const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
		ResetEnsureState();
		FEnsureScope Ensures([&Message](const FEnsureHandlerArgs& Args)
		{
			Message = Args.Message;
			return true;
		});
		CHECK(Provider.Pump() == 0);
		NumEnsures = Ensures.GetCount();
	}
	CHECK(NumEnsures == 1);
	CHECK(Message.Contains(FString::Printf(TEXT("Slot=[%u]"), Slot.SlotIndex)));
	CHECK(Message.Contains(FString::Printf(TEXT("State=[%d]"), static_cast<int32>(ESpanSlotState::Building))));
	CHECK(Live.IsRecording());
	Live.End();
	CHECK(Provider.Pump() == 1);
#else
	SKIP("Only builds with ensures report a broken export list.");
#endif
}

TEST_CASE("Pump - an export list longer than the slots, a corrupted link, is drained to one entry per slot and logs an Error with what is left", "[OnlineTracing][SpanPool][Pump]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("The drain runs on a thread of its own.");
	}
	FPumpedProvider Provider(/*MaxLiveSpans*/ 2);
	{
		FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Pump.Cycle", { .Parent = FSpanParent::Root() });
		FOwnedSpan Second = StartSpan(OnlineTracingTestScope, "Pump.Cycle", { .Parent = FSpanParent::Root() });
	}
	// The list is the second slot ended, then the first; linking the first back to the second makes a cycle.
	const TArray<uint32> List = FSpanPoolTestAccess::GetExportList(Provider.GetPool());
	REQUIRE(List.Num() == 2);
	FSpanPoolTestAccess::SetNext(Provider.GetPool(), List[1], List[0]);
	TestUtils::FScopedWarningCapture Warnings;
	int32 NumDrained = 0;
	int32 NumEnsures = 0;
	// On a thread of its own, so a walk the cap no longer bounds stops the run, never hangs it.
	{
		const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
		TestUtils::FJoinedThread Drain([&Provider, &NumDrained, &NumEnsures]()
		{
#if DO_ENSURE
			ResetEnsureState();
			FEnsureScope Ensures([](const FEnsureHandlerArgs&) { return true; });
			NumDrained = Provider.Pump();
			NumEnsures = Ensures.GetCount();
#else
			NumDrained = Provider.Pump();
#endif
		});
		Drain.Join();
	}
	CHECK(NumDrained == 2);
#if DO_ENSURE
	CHECK(NumEnsures == 1);
#endif
	CHECK(Warnings.CountLinesWith(TEXT("[SpanPool][export_list_corrupted] NumSlots=[2], Left=[2]")) == 1);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
}

TEST_CASE("Pump - an export link past the slots ends the list there: the entries before it drain, and an Error counts the bad link as left", "[OnlineTracing][SpanPool][Pump]")
{
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FPumpedProvider Provider(/*MaxLiveSpans*/ 2);
	{
		FOwnedSpan Only = StartSpan(OnlineTracingTestScope, "Pump.BadLink", { .Parent = FSpanParent::Root() });
	}
	const TArray<uint32> List = FSpanPoolTestAccess::GetExportList(Provider.GetPool());
	REQUIRE(List.Num() == 1);
	FSpanPoolTestAccess::SetNext(Provider.GetPool(), List[0], /*Next*/ 7);
	TestUtils::FScopedWarningCapture Warnings;
	int32 NumDrained = 0;
#if DO_ENSURE
	int32 NumEnsures = 0;
#endif
	{
#if DO_ENSURE
		ResetEnsureState();
		FEnsureScope Ensures([](const FEnsureHandlerArgs&) { return true; });
#endif
		NumDrained = Provider.Pump();
#if DO_ENSURE
		NumEnsures = Ensures.GetCount();
#endif
	}
	CHECK(NumDrained == 1);
#if DO_ENSURE
	CHECK(NumEnsures == 1);
#endif
	CHECK(Warnings.CountLinesWith(TEXT("[SpanPool][export_list_corrupted] NumSlots=[2], Left=[1]")) == 1);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
}

TEST_CASE("Pump - a pool freed with a live or pending span fails an ensure and logs how many spans it held", "[OnlineTracing][SpanPool][Pump]")
{
#if DO_ENSURE
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	FTraceNameRegistryHolder Registry;
	FTracingBootConfig Boot;
	Boot.MaxLiveSpans = 2;
	const FTracingRedactor Redactor(Registry.Get(), ELogPii::Keep);
	TUniquePtr<FSpanPool> Pool = MakeUnique<FSpanPool>(Boot, Registry.Get(), Redactor);
	// The name is built first: a consteval constructor inside an aggregate that also takes a run-time value does not
	// compile on every supported toolchain.
	constexpr FSpanName AbandonedName("Pump.Abandoned");
	const FSpanStartRequest Request{ OnlineTracingTestScope, AbandonedName, ESpanKind::Internal, FSpanContext() };
	const FScopeNameId ScopeId = FTraceNameCache::GetScopeName(Registry.Get(), OnlineTracingTestScope);
	FSpanRecordId Live;
	FSpanRecordId Ended;
	REQUIRE(Pool->Start(Request, ScopeId, TestUtils::MakeContext(51, ETraceFlags::None), Live, /*bRetained*/ false, FPlatformTime::Cycles64()));
	REQUIRE(Pool->Start(Request, ScopeId, TestUtils::MakeContext(52, ETraceFlags::None), Ended, /*bRetained*/ false, FPlatformTime::Cycles64()));
	Pool->End(Ended);
	TestUtils::FScopedWarningCapture Warnings;
	ResetEnsureState();
	FEnsureScope Ensures([](const FEnsureHandlerArgs&) { return true; });
	Pool.Reset();
	CHECK(Ensures.GetCount() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[SpanPool][freed_with_spans] LiveSpans=[1], PendingSpans=[1]")) == 1);
#else
	SKIP("Only builds with ensures report a pool freed with spans in it.");
#endif
}

TEST_CASE("Install - the fixture drains the installed pool before it checks for live spans and frees the provider", "[OnlineTracing][Install][Pump]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Install.Drained", { .Parent = FSpanParent::Root() });
		REQUIRE(Span.IsRecording());
	}
	CHECK(Install.GetInstalledProvider().GetNumPendingSpans() == 1);
	CHECK(FTracingProviderTestAccess::Pump(Install.GetInstalledProvider()) == 1);
	CHECK(Install.GetInstalledProvider().GetNumPendingSpans() == 0);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Install.LeftForTheFixture", { .Parent = FSpanParent::Root() });
	}
	CHECK(Install.GetInstalledProvider().GetNumPendingSpans() == 1);
}

TEST_CASE("Pump - a Pump on another thread waits for the drain lock while a drain is running", "[OnlineTracing][SpanPool][Pump][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
#if UE_ONLINE_TRACING_TEST_SEAMS
	FPumpedProvider Provider;
	std::atomic<int32> NumAtDrainLock = 0;
	std::atomic<bool> bInDrain = false;
	std::atomic<bool> bLockedDuringDrain = false;
	std::atomic<int32> NumLocked = 0;
	std::atomic<bool> bOtherReturned = false;
	bool bOtherAtDrainLock = false;
	// Cleared on any exit, once the other thread is joined and before the locals they capture go, so the provider's
	// last drain calls neither.
	ON_SCOPE_EXIT
	{
		Provider.Sink.OnReceive = nullptr;
		Provider.GetPool().SetFaultHook(nullptr);
	};
	TOptional<TestUtils::FJoinedThread> Other;
	Provider.GetPool().SetFaultHook([&NumAtDrainLock, &bInDrain, &bLockedDuringDrain, &NumLocked](const FSpanPool::EFaultPoint Point, uint32)
	{
		if (Point == FSpanPool::EFaultPoint::BeforeDrainLock)
		{
			NumAtDrainLock.fetch_add(1);
		}
		else if (Point == FSpanPool::EFaultPoint::AfterDrainLock)
		{
			NumLocked.fetch_add(1);
			if (bInDrain.load())
			{
				bLockedDuringDrain.store(true);
			}
		}
	});
	Provider.Sink.OnReceive = [&Provider, &Other, &NumAtDrainLock, &bInDrain, &bLockedDuringDrain, &bOtherReturned, &bOtherAtDrainLock]()
	{
		if (Other.IsSet())
		{
			return;
		}
		bInDrain.store(true);
		ON_SCOPE_EXIT
		{
			bInDrain.store(false);
		};
		Other.Emplace([&Provider, &bOtherReturned]()
		{
			Provider.Pump();
			bOtherReturned = true;
		});
		// This drain passed the fault point once; the other Pump's pass means it has reached the drain lock.
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		while (NumAtDrainLock.load() < 2 && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		bOtherAtDrainLock = NumAtDrainLock.load() == 2;
		if (!bOtherAtDrainLock)
		{
			return;
		}
		// Time for the other Pump to take the lock if it could.
		const double Until = FPlatformTime::Seconds() + 0.05;
		while (!bLockedDuringDrain.load() && FPlatformTime::Seconds() < Until)
		{
			FPlatformProcess::Yield();
		}
	};
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Pump.Held", { .Parent = FSpanParent::Root() });
	}
	CHECK(Provider.Pump() == 1);
	REQUIRE(Other.IsSet());
	Other->Join();
	Provider.Sink.OnReceive = nullptr;
	Provider.GetPool().SetFaultHook(nullptr);
	REQUIRE(bOtherAtDrainLock);
	CHECK_FALSE(bLockedDuringDrain.load());
	CHECK(bOtherReturned.load());
	// The other Pump took the lock once the drain let it go, rather than returning without it.
	CHECK(NumLocked.load() == 2);
#else
	SKIP("Only test targets have the fault seam.");
#endif
}

TEST_CASE("Pump - a thread pumping in a tight loop steps aside for a shutdown's drains, and neither is skipped", "[OnlineTracing][SpanPool][Pump][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
#if UE_ONLINE_TRACING_TEST_SEAMS
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	std::atomic<uint32> PumperId = 0;
	std::atomic<bool> bPumperLocking = false;
	std::atomic<bool> bPumperHolds = false;
	std::atomic<int32> NumShutdownWaits = 0;
	std::atomic<int32> NumShutdownDrains = 0;
	std::atomic<int32> NumTakenFromShutdown = 0;
	std::atomic<bool> bInStep = true;
	std::atomic<bool> bStop = false;
	const auto IsWaitedFor = [&NumShutdownWaits, &NumShutdownDrains]()
	{
		return NumShutdownWaits.load() > NumShutdownDrains.load();
	};
	Pool.SetFaultHook([&PumperId, &bPumperLocking, &bPumperHolds, &NumShutdownWaits, &NumShutdownDrains, &NumTakenFromShutdown, &bInStep, &bStop, &IsWaitedFor](const FSpanPool::EFaultPoint Point, uint32)
	{
		const bool bPumper = FPlatformTLS::GetCurrentThreadId() == PumperId.load();
		bool bDone = true;
		if (bPumper && Point == FSpanPool::EFaultPoint::BeforeDrainLock)
		{
			bPumperLocking.store(true);
		}
		else if (bPumper && Point == FSpanPool::EFaultPoint::AfterDrainLock)
		{
			bPumperLocking.store(false);
			NumTakenFromShutdown.fetch_add(IsWaitedFor() ? 1 : 0);
			// Held until a shutdown drain waits, so every Pump after it checks once the wait has begun.
			bPumperHolds.store(true);
			bDone = TestUtils::WaitUntil([&IsWaitedFor, &bStop]() { return IsWaitedFor() || bStop.load(); });
			bPumperHolds.store(false);
			if (IsWaitedFor())
			{
				// Longer than the shutdown's polls of the lock, so a pumper that took it again would starve them.
				FPlatformProcess::SleepNoStats(0.01f);
			}
		}
		else if (Point == FSpanPool::EFaultPoint::BeforeDrainLock)
		{
			// So no wait begins while a Pump that passed its check is on its way to the lock.
			bDone = TestUtils::WaitUntil([&bPumperHolds]() { return bPumperHolds.load(); });
			NumShutdownWaits.fetch_add(1);
		}
		else if (Point == FSpanPool::EFaultPoint::AfterDrainLock)
		{
			NumShutdownDrains.fetch_add(1);
			// So the pumper takes the lock when this drain lets it go, and holds it when the next one begins.
			bDone = TestUtils::WaitUntil([&bPumperLocking]() { return bPumperLocking.load(); });
		}
		if (!bDone)
		{
			bInStep.store(false);
		}
	});
	{
		TestUtils::FJoinedThread Pumper([&Provider, &PumperId, &bStop]()
		{
			PumperId.store(FPlatformTLS::GetCurrentThreadId());
			const double GiveUpAt = FPlatformTime::Seconds() + 2 * TestUtils::MaxWait.GetTotalSeconds();
			while (!bStop.load() && FPlatformTime::Seconds() < GiveUpAt)
			{
				FTracingProviderTestAccess::Pump(Provider);
			}
		});
		CHECK(TestUtils::WaitUntil([&bPumperHolds]() { return bPumperHolds.load(); }));
		TestUtils::FScopedWarningCapture Warnings;
		Install.Installer.Shutdown();
		bStop.store(true);
		Pumper.Join();
		GLog->Flush();
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][shutdown_drain_skipped]")) == 0);
	}
	Pool.SetFaultHook(nullptr);
	REQUIRE(bInStep.load());
	CHECK(FTracingInstallerTestAccess::GetNumSkippedShutdownDrains(Install.Installer) == 0);
	CHECK(NumShutdownWaits.load() >= 2);
	CHECK(NumShutdownDrains.load() == NumShutdownWaits.load());
	CHECK(NumTakenFromShutdown.load() == 0);
#else
	SKIP("Only test targets have the fault seam.");
#endif
}
} // UE::Online::Trace
