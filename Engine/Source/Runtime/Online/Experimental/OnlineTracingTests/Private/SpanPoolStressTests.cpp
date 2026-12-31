// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "CoreTypes.h"
#include "Algo/Count.h"
#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/UnrealMemory.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingSampling.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// Producers on several threads against a thread that drains the pool in a loop, as the drainer will.

namespace UE::Online::Trace
{

namespace
{
	uint64 GetKey(const FSpanId& SpanId)
	{
		uint64 Key = 0;
		FMemory::Memcpy(&Key, SpanId.GetBytes().GetData(), sizeof(Key));
		return Key;
	}

	/** The drain lock serializes its calls. Counts the batches that held any, which producers read. */
	struct FIdSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			if (!Snapshots.IsEmpty())
			{
				NumBatches.fetch_add(1);
			}
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Drained.Add(GetKey(Snapshot.SpanId));
				if (Snapshot.State != ESpanSlotState::Ended || Snapshot.Attributes.Num() != 1 || Snapshot.Events.Num() != 1)
				{
					++NumMalformed;
				}
			}
		}

		TArray<uint64> Drained;
		int32 NumMalformed = 0;
		std::atomic<int32> NumBatches = 0;
	};

	/** Keeps the span id of every snapshot, and counts those holding anything but the one count their owner wrote. */
	struct FOwnerValueSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Drained.Add(GetKey(Snapshot.SpanId));
				if (Snapshot.Attributes.Num() != 1 || static_cast<int64>(Snapshot.Attributes[0].Bits) < 0)
				{
					++NumMalformed;
				}
			}
		}

		TArray<uint64> Drained;
		int32 NumMalformed = 0;
	};
}

/** Who drains while the producers of RunProducerStress run. */
enum class EStressDrain : uint8
{
	/** A test thread pumps in a loop, standing in for the drainer. */
	TestThread,
	/** The provider's drainer, on a thread of its own, alone. */
	Drainer,
};

/**
 * Producers on 8 threads record while Drain drains, waiting after a first batch until the sink has one, so freed slots
 * are reused. Every span must drain once, more spans than slots must record, and the pool must end empty.
 */
static void RunProducerStress(const EStressDrain Drain, const float SampleRate = 1.0f)
{
	constexpr int32 NumProducers = 8;
	constexpr int32 NumRootsPerProducer = 5000;
	constexpr int32 NumRootsBeforeCheckpoint = 16;
	// Small enough that the producers may fill it at times, when the drainer lags, so some spans may be dropped.
	constexpr int32 NumSlots = 64;
	TestUtils::FScopedPoolProvider Provider([SampleRate](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = NumSlots;
		Config.DrainInterval = FTimespan::FromMilliseconds(1);
		Config.Boot.SampleRate = SampleRate;
	});
	FSpanPool& Pool = Provider.GetPool();
	FIdSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);
	if (Drain == EStressDrain::Drainer)
	{
		FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ true);
	}

	TArray<uint64> Recorded[NumProducers];
	std::atomic<int32> NumStarted = 0;
	std::atomic<int32> NumProducing = NumProducers;
	std::atomic<bool> bShutdownReturned = false;
	std::atomic<int32> NumRecordedAfter = 0;
	std::atomic<int32> NumPumps = 0;
	std::atomic<int32> NumNotRecorded = 0;
	// Spans their decision dropped: a root the rate's sampler says no to, and every child of a root not recorded.
	std::atomic<int32> NumDecisionDrops = 0;
	std::atomic<bool> bTimedOut = false;
	std::atomic<int32> NumCheckpointsMissed = 0;
	const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
	// One deadline for every producer's checkpoint, well inside each join's own (MaxWait from when it begins), so a
	// drain that never delivers is counted and checked below instead of ending the run in the join's fatal error.
	const double CheckpointGiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds() / 3;
	TestUtils::FStartBarrier Barrier(NumProducers + 1);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Producer = 0; Producer < NumProducers; ++Producer)
		{
			Threads.Emplace([&Barrier, &Recorded, &NumStarted, &NumProducing, &NumNotRecorded, &NumDecisionDrops, &NumCheckpointsMissed, &Sink, Producer, SampleRate, CheckpointGiveUpAt]()
			{
				const FTraceIdRatioSampler RateSampler(SampleRate);
				Barrier.Arrive();
				TArray<uint64>& Ids = Recorded[Producer];
				Ids.Reserve(2 * NumRootsPerProducer);
				for (int32 Index = 0; Index < NumRootsPerProducer; ++Index)
				{
					// The checkpoint: no scheduling is assumed. A wait that runs out is counted and checked below, and
					// the producer stops, so its join returns.
					if (Index == NumRootsBeforeCheckpoint)
					{
						while (Sink.NumBatches.load() == 0 && FPlatformTime::Seconds() < CheckpointGiveUpAt)
						{
							FPlatformProcess::Sleep(0.001f);
						}
						if (Sink.NumBatches.load() == 0)
						{
							NumCheckpointsMissed.fetch_add(1);
							break;
						}
					}
					FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Stress.Root", { .Parent = FSpanParent::Root() });
					UE_ONLINE_TRACE_SET_ATTR(Root, TestAttributes::Count, Index);
					UE_ONLINE_TRACE_ADD_EVENT(Root, "stress.event", TestAttributes::Flag, true);
					if (Root.IsRecording())
					{
						Ids.Add(GetKey(Root.GetContext().GetSpanId()));
					}
					else
					{
						// Dropped: by a full pool, counted, or by its decision, which counts nothing yet.
						NumNotRecorded.fetch_add(1);
						NumDecisionDrops.fetch_add(RateSampler.IsSampled(Root.GetContext().GetTraceId()) ? 0 : 1);
					}
					{
						FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Stress.Child", { .Parent = Root });
						UE_ONLINE_TRACE_SET_ATTR(Child, TestAttributes::Note, "child");
						UE_ONLINE_TRACE_ADD_EVENT(Child, "stress.child_event");
						if (Child.IsRecording())
						{
							Ids.Add(GetKey(Child.GetContext().GetSpanId()));
						}
						else
						{
							// Under a recorded root only a full pool drops it; under a dropped root its decision does.
							NumNotRecorded.fetch_add(1);
							NumDecisionDrops.fetch_add(Root.IsRecording() ? 0 : 1);
						}
					}
					NumStarted.fetch_add(2);
				}
				NumProducing.fetch_sub(1);
			});
		}
		// In TestThread mode, stands in for the drainer: pumps until every producer is done, then once more below. In
		// Drainer mode it only arrives at the barrier.
		Threads.Emplace([Drain, &Barrier, &Provider, &NumProducing, &NumPumps, &bTimedOut, GiveUpAt]()
		{
			Barrier.Arrive();
			if (Drain != EStressDrain::TestThread)
			{
				return;
			}
			do
			{
				// Bounded, so a stalled producer fails the test below instead of spinning this thread until the run's
				// limit.
				if (FPlatformTime::Seconds() > GiveUpAt)
				{
					bTimedOut = true;
					break;
				}
				Provider.Pump();
				NumPumps.fetch_add(1);
				FPlatformProcess::Yield();
			}
			while (NumProducing.load() > 0);
		});
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	CHECK_FALSE(bTimedOut);
	if (Drain == EStressDrain::Drainer)
	{
		// The drainer alone drains: nothing pumps until it has drained every ended span and has stopped.
		while (Provider.Get().GetNumPendingSpans() != 0 && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Sleep(0.001f);
		}
		CHECK(Provider.Get().GetNumPendingSpans() == 0);
		FTracingProviderTestAccess::StopDrainer(Provider.Get());
		CHECK(Pool.GetNumCarried() == 0);
		CHECK(NumPumps.load() == 0);
	}
	Provider.Pump();

	TArray<uint64> AllRecorded;
	for (const TArray<uint64>& Ids : Recorded)
	{
		AllRecorded.Append(Ids);
	}
	CAPTURE(AllRecorded.Num(), Provider.Get().GetNumDroppedSpans(), NumPumps.load(), NumDecisionDrops.load());
	CHECK(NumStarted.load() == 2 * NumProducers * NumRootsPerProducer);
	CHECK(AllRecorded.Num() + NumNotRecorded.load() == NumStarted.load());
	// Exactly: every span not recorded was dropped by its decision or by a full pool, which counts it; nothing else.
	CHECK(static_cast<uint64>(NumNotRecorded.load()) == static_cast<uint64>(NumDecisionDrops.load()) + Provider.Get().GetNumDroppedSpans());
	// A drain ran before the producers went on, and the pool fills again after it, so the slots it freed were reused.
	CHECK(NumCheckpointsMissed.load() == 0);
	CHECK(AllRecorded.Num() > NumSlots);

	// Exactly once: as many drained as recorded, no id twice, and every recorded id among them.
	const TSet<uint64> DrainedSet(Sink.Drained);
	CHECK(Sink.Drained.Num() == AllRecorded.Num());
	CHECK(DrainedSet.Num() == Sink.Drained.Num());
	CHECK(Algo::CountIf(AllRecorded, [&DrainedSet](const uint64 Id) { return !DrainedSet.Contains(Id); }) == 0);
	CHECK(Sink.NumMalformed == 0);

	CHECK(Provider.Get().GetNumLiveSpans() == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
	CHECK(FSpanPoolTestAccess::GetExportList(Pool).IsEmpty());
	const TArray<uint32> Free = FSpanPoolTestAccess::GetFreeList(Pool);
	CHECK(Free.Num() == NumSlots);
	CHECK(TSet<uint32>(Free).Num() == NumSlots);
}

TEST_CASE("Span pool stress - producers on 8 threads against a draining thread: every recorded span drains once, and the pool ends empty", "[OnlineTracing][SpanPool][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	RunProducerStress(EStressDrain::TestThread);
}

TEST_CASE("Span pool stress - producers on 8 threads against the drainer on its own thread, with nothing else pumping: every recorded span drains once", "[OnlineTracing][SpanPool][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	RunProducerStress(EStressDrain::Drainer);
}

TEST_CASE("Span pool stress - producers on 8 threads at sample rate 0.5 against a draining thread: every recorded span drains once", "[OnlineTracing][SpanPool][Decision][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	RunProducerStress(EStressDrain::TestThread, /*SampleRate*/ 0.5f);
}

TEST_CASE("Span pool stress - writes and ends through stale handles on other threads never reach a reclaimed slot", "[OnlineTracing][SpanPool][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumProducers = 4;
	constexpr int32 NumStaleWriters = 4;
	constexpr int32 NumSpansPerProducer = 2000;
	constexpr int32 RingSize = 64;
	constexpr int32 NumSlots = 16;
	TestUtils::FScopedPoolProvider Provider(NumSlots);
	FSpanPool& Pool = Provider.GetPool();
	FOwnerValueSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);

	// Handles of spans their owners have ended, which the stale writers keep writing to and ending.
	UE::FMutex RingLock;
	TArray<FSpanHandle> Ring;
	Ring.SetNum(RingSize);
	int32 NumPublished = 0;
	TArray<uint64> Recorded[NumProducers];
	std::atomic<int32> NumProducing = NumProducers;
	std::atomic<bool> bTimedOut = false;
	const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
	TestUtils::FStartBarrier Barrier(NumProducers + NumStaleWriters + 1);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Producer = 0; Producer < NumProducers; ++Producer)
		{
			Threads.Emplace([&Barrier, &Recorded, &NumProducing, &RingLock, &Ring, &NumPublished, Producer]()
			{
				Barrier.Arrive();
				for (int32 Index = 0; Index < NumSpansPerProducer; ++Index)
				{
					FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Stress.Owned", { .Parent = FSpanParent::Root() });
					UE_ONLINE_TRACE_SET_ATTR(Span, TestAttributes::Count, Index);
					if (Span.IsRecording())
					{
						Recorded[Producer].Add(GetKey(Span.GetContext().GetSpanId()));
					}
					const FSpanHandle Handle = Span.GetHandle();
					Span.End();
					UE::TUniqueLock Lock(RingLock);
					Ring[NumPublished++ % RingSize] = Handle;
				}
				NumProducing.fetch_sub(1);
			});
		}
		for (int32 Writer = 0; Writer < NumStaleWriters; ++Writer)
		{
			Threads.Emplace([&Barrier, &NumProducing, &bTimedOut, &RingLock, &Ring, GiveUpAt, Writer]()
			{
				Barrier.Arrive();
				for (int32 Round = Writer; NumProducing.load() > 0; Round += NumStaleWriters)
				{
					if (FPlatformTime::Seconds() > GiveUpAt)
					{
						bTimedOut = true;
						break;
					}
					FSpanHandle Stale;
					{
						UE::TUniqueLock Lock(RingLock);
						Stale = Ring[Round % RingSize];
					}
					// Straight to the recorder, past the macros' IsRecording check, so the generation check alone must
					// refuse a write through a handle whose slot was reused.
					Private::FSpanAccess::SetAttribute(Stale, TestAttributes::Count, -1);
					Private::FSpanAccess::SetAttribute(Stale, TestAttributes::Flag, true);
					Stale.End();
				}
			});
		}
		Threads.Emplace([&Barrier, &Provider, &NumProducing, &bTimedOut, GiveUpAt]()
		{
			Barrier.Arrive();
			while (NumProducing.load() > 0)
			{
				if (FPlatformTime::Seconds() > GiveUpAt)
				{
					bTimedOut = true;
					break;
				}
				Provider.Pump();
				FPlatformProcess::Yield();
			}
		});
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	CHECK_FALSE(bTimedOut);
	Provider.Pump();

	TArray<uint64> AllRecorded;
	for (const TArray<uint64>& Ids : Recorded)
	{
		AllRecorded.Append(Ids);
	}
	CAPTURE(AllRecorded.Num(), Provider.Get().GetNumDroppedSpans());
	CHECK(AllRecorded.Num() > 0);
	CHECK(Sink.Drained.Num() == AllRecorded.Num());
	CHECK(TSet<uint64>(Sink.Drained).Num() == Sink.Drained.Num());
	// Every recorded id among the drained, so a lost span is not hidden by another that drained in its place.
	const TSet<uint64> DrainedSet(Sink.Drained);
	CHECK(Algo::CountIf(AllRecorded, [&DrainedSet](const uint64 Id) { return !DrainedSet.Contains(Id); }) == 0);
	CHECK(Sink.NumMalformed == 0);
	CHECK(Provider.Get().GetNumLiveSpans() == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
}

TEST_CASE("Span pool stress - shutdown while producers write, after a thread pumped beside them: every span recorded before it drains once, and the pool ends empty", "[OnlineTracing][SpanPool][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumProducers = 4;
	// Started before the shutdown, then by each producer after it returns.
	constexpr int32 NumRootsBefore = 8000;
	constexpr int32 NumRootsAfter = 100;
	constexpr int32 NumSlots = 64;
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.MaxLiveSpans = NumSlots;
	Install.StartupWithTestScope();
	// A schema, so the sink's redacted copies keep the values it checks.
	REQUIRE(Install.Installer.RegisterTracingSchema(FTracingSchema()));
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	FIdSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);

	TArray<uint64> Recorded[NumProducers];
	std::atomic<int32> NumStarted = 0;
	std::atomic<int32> NumProducing = NumProducers;
	std::atomic<bool> bShutdownReturned = false;
	std::atomic<int32> NumStartedAfter = 0;
	std::atomic<int32> NumRecordedAfter = 0;
	std::atomic<bool> bTimedOut = false;
	std::atomic<bool> bStopPumping = false;
	const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
	TestUtils::FStartBarrier Barrier(NumProducers + 1);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Producer = 0; Producer < NumProducers; ++Producer)
		{
			Threads.Emplace([&Barrier, &Recorded, &NumStarted, &NumProducing, &bShutdownReturned, &NumStartedAfter, &NumRecordedAfter, Producer, GiveUpAt]()
			{
				Barrier.Arrive();
				// Until the shutdown returns, so it always runs while every producer writes.
				int32 NumAfter = 0;
				for (int32 Index = 0; NumAfter < NumRootsAfter && FPlatformTime::Seconds() < GiveUpAt; ++Index)
				{
					const bool bAfterShutdown = bShutdownReturned.load();
					NumAfter += bAfterShutdown ? 1 : 0;
					FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Stress.Shutdown", { .Parent = FSpanParent::Root() });
					UE_ONLINE_TRACE_SET_ATTR(Root, TestAttributes::Count, Index);
					UE_ONLINE_TRACE_ADD_EVENT(Root, "stress.shutdown_event");
					if (Root.IsRecording())
					{
						Recorded[Producer].Add(GetKey(Root.GetContext().GetSpanId()));
						NumRecordedAfter.fetch_add(bAfterShutdown ? 1 : 0);
					}
					NumStarted.fetch_add(1);
				}
				NumStartedAfter.fetch_add(NumAfter);
				NumProducing.fetch_sub(1);
			});
		}
		TestUtils::FJoinedThread Pumper([&Barrier, &Provider, &NumProducing, &bTimedOut, &bStopPumping, GiveUpAt]()
		{
			Barrier.Arrive();
			while (NumProducing.load() > 0 && !bStopPumping.load())
			{
				if (FPlatformTime::Seconds() > GiveUpAt)
				{
					bTimedOut = true;
					break;
				}
				FTracingProviderTestAccess::Pump(Provider);
				FPlatformProcess::Yield();
			}
		});
		// The installer shuts down while spans run: it latches the provider and refreshes every scope.
		while (NumStarted.load() < NumRootsBefore && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		// Stopped first: a thread pumping in a tight loop can hold the drain lock past a shutdown drain's bounded wait.
		bStopPumping.store(true);
		Pumper.Join();
		// More spans wait than the producers can have live, so the count after the shutdown shows its drains took them.
		CHECK(TestUtils::WaitUntil([&Provider]()
		{
			return Provider.GetNumPendingSpans() > static_cast<uint32>(NumProducers);
		}));
		const int32 NumProducingAtShutdown = NumProducing.load();
		TestUtils::FScopedWarningCapture Warnings;
		Install.Installer.Shutdown();
		bShutdownReturned.store(true);
		CHECK(NumProducingAtShutdown == NumProducers);
		GLog->Flush();
		CHECK(FTracingInstallerTestAccess::GetNumSkippedShutdownDrains(Install.Installer) == 0);
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][shutdown_drain_skipped]")) == 0);
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	CHECK_FALSE(bTimedOut);
	CHECK(Provider.IsShutDown());
	CHECK(NumStartedAfter.load() == NumProducers * NumRootsAfter);
	CHECK(NumRecordedAfter.load() == 0);
	// The shutdown's last drain took every span that had ended, leaving at most the one each producer had live; and as no
	// drain runs after it, a slot free here means no later start was refused for want of one.
	CHECK(Provider.GetNumPendingSpans() <= static_cast<uint32>(NumProducers));
	FTracingProviderTestAccess::Pump(Provider);

	TArray<uint64> AllRecorded;
	for (const TArray<uint64>& Ids : Recorded)
	{
		AllRecorded.Append(Ids);
	}
	CAPTURE(AllRecorded.Num(), Provider.GetNumDroppedSpans());
	CHECK(AllRecorded.Num() > 0);
	CHECK(Sink.Drained.Num() == AllRecorded.Num());
	CHECK(TSet<uint64>(Sink.Drained).Num() == Sink.Drained.Num());
	const TSet<uint64> DrainedSet(Sink.Drained);
	CHECK(Algo::CountIf(AllRecorded, [&DrainedSet](const uint64 Id) { return !DrainedSet.Contains(Id); }) == 0);
	CHECK(Sink.NumMalformed == 0);
	CHECK(Provider.GetNumLiveSpans() == 0);
	CHECK(Provider.GetNumPendingSpans() == 0);
	const TArray<uint32> Free = FSpanPoolTestAccess::GetFreeList(Pool);
	CHECK(Free.Num() == NumSlots);
	CHECK(TSet<uint32>(Free).Num() == NumSlots);
}
} // UE::Online::Trace
