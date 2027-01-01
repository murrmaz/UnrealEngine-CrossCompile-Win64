// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Async/ManualResetEvent.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "CoreTypes.h"
#include "Misc/ScopeExit.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/PlatformTLS.h"
#include "HAL/UnrealMemory.h"
#include "Misc/MonotonicTime.h"
#include "Misc/Optional.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// The drainer: its event loop, its wake, its budget and its threading modes, and how install and shutdown drive it.

namespace UE::Online::Trace
{

namespace
{
	/** The first eight bytes of a span id, as a key a set can hash. */
	uint64 GetSpanKey(const FSpanId& SpanId)
	{
		uint64 Key = 0;
		FMemory::Memcpy(&Key, SpanId.GetBytes().GetData(), sizeof(Key));
		return Key;
	}

	/** Keeps the span id key of every snapshot it receives; the drain lock serializes its calls. */
	struct FKeySink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Drained.Add(GetSpanKey(Snapshot.SpanId));
			}
		}

		TArray<uint64> Drained;
	};

	/** Counts the snapshots it receives, and keeps their span names in order; the drain lock serializes its calls. */
	struct FCountingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				Names.Add(Snapshot.Name);
				SpanIds.Add(Snapshot.SpanId);
			}
			NumReceived.fetch_add(Snapshots.Num());
		}

		TArray<FSpanNameId> Names;
		TArray<FSpanId> SpanIds;
		std::atomic<int32> NumReceived = 0;
	};

	/** A pool provider whose drainer drains as soon as it is woken, so a few ticks drain what has ended. */
	void DrainAtOnce(FTracingProviderConfig& Config)
	{
		Config.DrainInterval = FTimespan::Zero();
	}

	/** Starts and ends Num root spans named Name. */
	void EndSpans(const int32 Num, const FSpanName Name = "Drainer.Span")
	{
		for (int32 Index = 0; Index < Num; ++Index)
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, Name, { .Parent = FSpanParent::Root() });
			REQUIRE(Span.IsRecording());
			Span.End();
		}
	}

	/** Ticks a drainer that has no thread until Done, at most MaxTicks times; true when Done held. */
	template <typename DoneType>
	bool TickUntil(FTracingDrainer& Drainer, DoneType&& Done, const int32 MaxTicks = 64)
	{
		for (int32 Tick = 0; Tick < MaxTicks && !Done(); ++Tick)
		{
			Drainer.TickOnce();
		}
		return Done();
	}
}

TEST_CASE("Drainer - with no thread, the test's ticks run it: one wake arms one flush timer, which drains every span ended", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	REQUIRE(Drainer.IsRunning());
	CHECK_FALSE(Drainer.HasOwnThread());
	CHECK(FTracingDrainerTestAccess::IsSignalRegistered(Drainer));
	CHECK(TickUntil(Drainer, [&Drainer]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) >= 1; }));

	EndSpans(5);
	CHECK(TickUntil(Drainer, [&Sink]() { return Sink.NumReceived.load() == 5; }));
	CHECK(FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) == 1);
	CHECK(Provider.Get().GetNumPendingSpans() == 0);

	EndSpans(3);
	CHECK(TickUntil(Drainer, [&Sink]() { return Sink.NumReceived.load() == 8; }));
	CHECK(FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) == 2);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
	CHECK_FALSE(Drainer.IsRunning());
}

TEST_CASE("Drainer - a drain request the drain at start handled is not left set, so a later wake arms the flush timer; a later request drains at once", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	// Requested before the first tick, so the drain at start, which runs at once, handles it.
	Drainer.RequestDrain();
	CHECK(TickUntil(Drainer, [&Drainer]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) >= 1; }));
	EndSpans(3);
	CHECK(TickUntil(Drainer, [&Sink]() { return Sink.NumReceived.load() == 3; }));
	CHECK(FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) == 1);
	const uint64 DrainsBefore = FTracingDrainerTestAccess::GetNumDrains(Drainer);
	Drainer.RequestDrain();
	CHECK(TickUntil(Drainer, [&Drainer, DrainsBefore]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) > DrainsBefore; }));
	CHECK(FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) == 1);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
}

TEST_CASE("Drainer - spans that ended while it was stopped, whose wake was dropped, drain once it starts", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	EndSpans(4);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	CHECK(TickUntil(Drainer, [&Sink]() { return Sink.NumReceived.load() == 4; }));
	CHECK(FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) == 0);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
}

TEST_CASE("Drainer - a drain takes at most its budget, and the rest drain at once after it, with no other timer", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		DrainAtOnce(Config);
		Config.DrainBudget = 4;
	});
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	CHECK(TickUntil(Drainer, [&Drainer]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) >= 1; }));
	const uint64 DrainsBefore = FTracingDrainerTestAccess::GetNumDrains(Drainer);

	EndSpans(10);
	int32 MostCarried = 0;
	CHECK(TickUntil(Drainer, [&MostCarried, &Provider, &Sink]()
	{
		MostCarried = FMath::Max<int32>(MostCarried, Provider.GetPool().GetNumCarried());
		return Sink.NumReceived.load() == 10;
	}));
	// The timer's drain left 6, and the drain it ran at once may have run in the same iteration.
	CHECK(MostCarried > 0);
	CHECK(MostCarried <= 6);
	CHECK(FTracingDrainerTestAccess::GetNumDrains(Drainer) - DrainsBefore == 3);
	CHECK(FTracingDrainerTestAccess::GetNumTimersArmed(Drainer) == 1);
	CHECK(Provider.GetPool().GetNumCarried() == 0);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
}

TEST_CASE("Drainer - a ticked stop drains nothing, even with a drain due, so its wait holds; what ended drains at the next drain", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	CHECK(TickUntil(Drainer, [&Drainer]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) >= 1; }));
	EndSpans(2);
	// Due at once when the stop runs the loop.
	Drainer.RequestDrain();
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
	CHECK_FALSE(Drainer.IsRunning());
	CHECK(Sink.NumReceived.load() == 0);
	CHECK(Provider.Get().GetNumPendingSpans() == 2);
	CHECK(Provider.Pump() == 2);
}

TEST_CASE("Drainer - a budget spent on spans a forked child discards drains again at once for a span that ended after the detach", "[OnlineTracing][Drainer][Fork]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		DrainAtOnce(Config);
		Config.DrainBudget = 1;
	});
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	CHECK(TickUntil(Drainer, [&Drainer]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) >= 1; }));
	// Claimed in the parent's epoch, so the child's drains discard both, one per drain. A tick runs drains at once
	// back to back, so the test runs each drain itself to end a span between them.
	EndSpans(2);
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1);
	FTracingDrainerTestAccess::Drain(Drainer);
	REQUIRE(Provider.GetPool().GetNumDiscardedAfterFork() == 1);
	REQUIRE(Provider.GetPool().GetNumCarried() == 1);
	REQUIRE(FTracingDrainerTestAccess::IsDrainingAtOnce(Drainer));
	// Ends onto the list the drain emptied, so its one wake merges with the signal the carried entry asked for.
	EndSpans(1);
	FTracingDrainerTestAccess::Drain(Drainer);
	REQUIRE(Provider.GetPool().GetNumDiscardedAfterFork() == 2);
	REQUIRE(Provider.GetPool().GetNumCarried() == 0);
	CHECK(Sink.NumReceived.load() == 0);
	CHECK(FTracingDrainerTestAccess::IsDrainingAtOnce(Drainer));
	CHECK(TickUntil(Drainer, [&Sink]() { return Sink.NumReceived.load() == 1; }));
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
}

TEST_CASE("Pump - a budgeted drain leaves the rest to the next, which drains them first and in order, then what ended since", "[OnlineTracing][Pump]")
{
	TestUtils::FScopedPoolProvider Provider;
	FCountingSink Sink;
	FSpanPool& Pool = Provider.GetPool();
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);
	// The spans' ids in the order they ended, which is the order they must drain in.
	TArray<FSpanId> Ended;
	const auto EndNoting = [&Ended](const int32 Num, const FSpanName Name)
	{
		for (int32 Index = 0; Index < Num; ++Index)
		{
			FOwnedSpan Span = StartSpan(OnlineTracingTestScope, Name, { .Parent = FSpanParent::Root() });
			REQUIRE(Span.IsRecording());
			Ended.Add(Span.GetContext().GetSpanId());
			Span.End();
		}
	};
	EndNoting(6, "Drainer.First");
	CHECK(FTracingProviderTestAccess::Pump(Provider.Get(), 4) == 4);
	CHECK(Pool.GetNumCarried() == 2);
	CHECK(Provider.Get().GetNumPendingSpans() == 2);
	EndNoting(3, "Drainer.Second");
	CHECK(FTracingProviderTestAccess::Pump(Provider.Get(), 1) == 1);
	CHECK(Pool.GetNumCarried() == 1);
	CHECK(Provider.Pump() == 4);
	CHECK(Pool.GetNumCarried() == 0);
	CHECK(Provider.Pump() == 0);

	REQUIRE(Sink.Names.Num() == 9);
	const FSpanNameId First = Sink.Names[0];
	const FSpanNameId Second = Sink.Names[8];
	CHECK(First != Second);
	for (int32 Index = 0; Index < 9; ++Index)
	{
		CHECK(Sink.Names[Index] == (Index < 6 ? First : Second));
	}
	CHECK(Sink.SpanIds == Ended);
}

TEST_CASE("Drainer - on a thread of its own it drains ended spans, with no test pumping", "[OnlineTracing][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ true);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	CHECK(Drainer.HasOwnThread());
	for (int32 Round = 0; Round < 20; ++Round)
	{
		EndSpans(3);
		REQUIRE(TestUtils::WaitUntil([&Provider]() { return Provider.Get().GetNumPendingSpans() == 0; }));
	}
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
	CHECK(Sink.NumReceived.load() == 60);
	CHECK_FALSE(Drainer.HasOwnThread());
}

TEST_CASE("Drainer - a stopped drainer takes no wake, waits for none in flight, and drains on a new loop when started again", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	for (const bool bOwnThread : { false, true, false })
	{
	CAPTURE(bOwnThread);
		if (bOwnThread && !FPlatformProcess::SupportsMultithreading())
		{
			continue;
		}
		const int32 ReceivedBefore = Sink.NumReceived.load();
		FTracingProviderTestAccess::StartDrainer(Provider.Get(), bOwnThread);
		CHECK(FTracingDrainerTestAccess::IsTakingWakes(Drainer));
		EndSpans(2);
		if (bOwnThread)
		{
			CHECK(TestUtils::WaitUntil([&Sink, ReceivedBefore]() { return Sink.NumReceived.load() == ReceivedBefore + 2; }));
		}
		else
		{
			CHECK(TickUntil(Drainer, [&Sink, ReceivedBefore]() { return Sink.NumReceived.load() == ReceivedBefore + 2; }));
		}
		FTracingProviderTestAccess::StopDrainer(Provider.Get());
		CHECK_FALSE(Drainer.IsRunning());
		CHECK_FALSE(FTracingDrainerTestAccess::IsTakingWakes(Drainer));
		CHECK(FTracingDrainerTestAccess::GetNumWakesInFlight(Drainer) == 0);
		CHECK_FALSE(FTracingDrainerTestAccess::IsSignalRegistered(Drainer));
	}

	// Stopped, its wake goes nowhere; a second stop changes nothing.
	EndSpans(1);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
	CHECK(Provider.Get().GetNumPendingSpans() == 1);
	CHECK(Provider.Pump() == 1);
}

TEST_CASE("Install - the installer asks its host for the drainer's thread once at install, and for none when it installs nothing", "[OnlineTracing][Install][Drainer]")
{
	{
		TestUtils::FScopedTracingInstall Install;
		Install.StartupWithTestScope();
		CHECK(Install.Host.NumDrainerThreadsMade == 1);
		FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Install.GetInstalledProvider());
		CHECK(Drainer.IsRunning());
		CHECK_FALSE(Drainer.HasOwnThread());
		Install.Installer.Shutdown();
		CHECK_FALSE(Drainer.IsRunning());
		CHECK(Install.Host.NumDrainerThreadsMade == 1);
	}
	{
		TestUtils::FScopedTracingInstall Install;
		Install.Host.Target = ETracingTarget::Program;
		Install.Startup();
		CHECK(Install.Installer.GetProvider() == nullptr);
		CHECK(Install.Host.NumDrainerThreadsMade == 0);
	}
}

TEST_CASE("Install - shutdown drains what has ended, then stops the drainer in either mode; a second shutdown changes nothing", "[OnlineTracing][Install][Drainer]")
{
	for (const TestUtils::FTestInstallHost::EDrainerThread Mode : { TestUtils::FTestInstallHost::EDrainerThread::None, TestUtils::FTestInstallHost::EDrainerThread::Real })
	{
	CAPTURE(Mode);
		if (Mode == TestUtils::FTestInstallHost::EDrainerThread::Real && !FPlatformProcess::SupportsMultithreading())
		{
			continue;
		}
		TestUtils::FScopedTracingInstall Install;
		Install.Host.DrainerThread = Mode;
		Install.StartupWithTestScope();
		FTracingProvider& Provider = Install.GetInstalledProvider();
		FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider);
		CHECK(Drainer.HasOwnThread() == (Mode == TestUtils::FTestInstallHost::EDrainerThread::Real));
		EndSpans(3);
		FOwnedSpan Live = StartSpan(OnlineTracingTestScope, "Drainer.Live", { .Parent = FSpanParent::Root() });
		REQUIRE(Live.IsRecording());

		Install.Installer.Shutdown();
		CHECK_FALSE(Drainer.IsRunning());
		CHECK(Provider.GetNumPendingSpans() == 0);
		CHECK(Provider.GetNumLiveSpans() == 1);
		// Ended after shutdown, it stays pending: nothing drains it, and the pool is never freed in production.
		Live.End();
		CHECK(Provider.GetNumPendingSpans() == 1);
		Install.Installer.Shutdown();
		CHECK_FALSE(Drainer.IsRunning());
		CHECK(Install.Host.NumDrainerThreadsMade == 1);
	}
}

TEST_CASE("Install - shutdown while other threads start and end spans stops the drainer, and every span still drains once after", "[OnlineTracing][Install][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	constexpr int32 NumProducers = 4;
	TestUtils::FScopedTracingInstall Install;
	Install.Host.DrainerThread = TestUtils::FTestInstallHost::EDrainerThread::Real;
	Install.Host.BootConfig.MaxLiveSpans = 64;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FKeySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	std::atomic<bool> bStop = false;
	std::atomic<int32> NumEnded = 0;
	TArray<uint64> Recorded[NumProducers];
	TestUtils::FStartBarrier Barrier(NumProducers + 1);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 Producer = 0; Producer < NumProducers; ++Producer)
		{
			Threads.Emplace([&Barrier, &bStop, &NumEnded, &Recorded, Producer]()
			{
				Barrier.Arrive();
				const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
				while (!bStop.load() && FPlatformTime::Seconds() < GiveUpAt)
				{
					FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Drainer.Shutdown", { .Parent = FSpanParent::Root() });
					if (Span.IsRecording())
					{
						Recorded[Producer].Add(GetSpanKey(Span.GetContext().GetSpanId()));
					}
					Span.End();
					NumEnded.fetch_add(1);
				}
			});
		}
		Barrier.Arrive();
		CHECK(TestUtils::WaitUntil([&NumEnded]() { return NumEnded.load() > 1000; }));
		Install.Installer.Shutdown();
		CHECK_FALSE(FTracingProviderTestAccess::GetDrainer(Provider).IsRunning());
		bStop = true;
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	CHECK(FTracingDrainerTestAccess::GetNumWakesInFlight(FTracingProviderTestAccess::GetDrainer(Provider)) == 0);
	CHECK(Provider.GetNumLiveSpans() == 0);
	// Spans that ended after shutdown's drain stay pending until something drains them: here, the test.
	Install.Pump();
	CHECK(Provider.GetNumPendingSpans() == 0);
	TArray<uint64> AllRecorded;
	for (const TArray<uint64>& Ids : Recorded)
	{
		AllRecorded.Append(Ids);
	}
	CHECK(AllRecorded.Num() > 0);
	CHECK(Sink.Drained.Num() == AllRecorded.Num());
	const TSet<uint64> DrainedSet(Sink.Drained);
	CHECK(DrainedSet.Num() == Sink.Drained.Num());
	int32 NumNotDrained = 0;
	for (const uint64 Id : AllRecorded)
	{
		NumNotDrained += DrainedSet.Contains(Id) ? 0 : 1;
	}
	CHECK(NumNotDrained == 0);
}

namespace
{
	/** Holds its first call until the test releases it, bounded by MaxWait; the drain lock serializes its calls. */
	struct FHeldSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			bEntered.store(true);
			Release.WaitFor(FMonotonicTimeSpan::FromSeconds(TestUtils::MaxWait.GetTotalSeconds()));
			NumReceived.fetch_add(Snapshots.Num());
		}

		UE::FManualResetEvent Release;
		std::atomic<bool> bEntered = false;
		std::atomic<int32> NumReceived = 0;
	};
}

TEST_CASE("Drainer - a stop that times out leaves its loop on a member never freed, which its signal and timer still reach; a restart is refused", "[OnlineTracing][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.DrainInterval = FTimespan::FromMilliseconds(1);
	});
	FHeldSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
	ON_SCOPE_EXIT
	{
		Sink.Release.Notify();
	};
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	FTracingDrainerTestAccess::SetStopWaitSeconds(Drainer, 0.05);
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ true);
	EndSpans(1, "Drainer.Held");
	REQUIRE(TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); }));
	// Its wake triggers the signal while the sink holds the loop, so the loop's handler runs after the stop gave up.
	EndSpans(1, "Drainer.Woken");

	FTracingProviderTestAccess::StopDrainer(Provider.Get());
	CHECK_FALSE(Drainer.IsRunning());
	CHECK(FTracingDrainerTestAccess::IsAbandoned(Drainer));
	CHECK(Warnings.CountLinesWith(TEXT("[Drainer][stop_timed_out]")) == 1);
	// The provider records nothing more: nothing would drain it.
	CHECK(Provider.Get().IsShutDown());

	Sink.Release.Notify();
	CHECK(TestUtils::WaitUntil([&Drainer]() { return FTracingDrainerTestAccess::HasLoopShutDown(Drainer); }));
	CHECK(Sink.NumReceived.load() >= 1);

	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ true);
	CHECK_FALSE(Drainer.IsRunning());
	CHECK(Warnings.CountLinesWith(TEXT("[Drainer][start_refused_abandoned_loop]")) == 1);
	CHECK(Warnings.GetLines().Num() == 2);
}

TEST_CASE("Drainer - a drain that stepped aside for a bounded drain that then gave up drains again on its timer, with no other wake", "[OnlineTracing][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
#if UE_ONLINE_TRACING_TEST_SEAMS
	// Woken by a span that ended, or by a request with nothing to export, as a requested stats summary makes.
	for (const bool bSpanEnded : { true, false })
	{
		CAPTURE(bSpanEnded);
		TestUtils::FScopedPoolProvider Provider(DrainAtOnce);
		FHeldSink Sink;
		TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
		FSpanPool& Pool = Provider.GetPool();
		FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
		FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
		REQUIRE(TickUntil(Drainer, [&Drainer]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) >= 1; }));
		EndSpans(1, "Drainer.Held");
		bool bSteppedAside = false;
		bool bBoundedDrainRan = true;
		uint64 DrainsAfterStepAside = 0;
		{
			// Its drain holds the drain lock in the sink, so the bounded drain gives up.
			TestUtils::FJoinedThread Holder([&Pool]() { Pool.Pump(); });
			ON_SCOPE_EXIT
			{
				Pool.SetFaultHook(nullptr);
				Sink.Release.Notify();
			};
			REQUIRE(TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); }));
			// After the holder's drain took its list; its wake is the one the stepped-aside drain uses.
			if (bSpanEnded)
			{
				EndSpans(1, "Drainer.Woken");
			}
			else
			{
				Drainer.RequestDrain();
			}
			const uint64 DrainsBefore = FTracingDrainerTestAccess::GetNumDrains(Drainer);
			Pool.SetFaultHook([&Drainer, DrainsBefore, &bSteppedAside](const FSpanPool::EFaultPoint Point, uint32)
			{
				if (Point == FSpanPool::EFaultPoint::BeforeDrainLock && !bSteppedAside)
				{
					bSteppedAside = TickUntil(Drainer, [&Drainer, DrainsBefore]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) > DrainsBefore; });
				}
			});
			int32 NumDrained = 0;
			bBoundedDrainRan = Pool.TryPump(0.05, NumDrained);
			DrainsAfterStepAside = FTracingDrainerTestAccess::GetNumDrains(Drainer);
		}
		REQUIRE(bSteppedAside);
		CHECK_FALSE(bBoundedDrainRan);
		CHECK(TickUntil(Drainer, [&Drainer, DrainsAfterStepAside]() { return FTracingDrainerTestAccess::GetNumDrains(Drainer) > DrainsAfterStepAside; }));
		CHECK(TickUntil(Drainer, [&Sink, bSpanEnded]() { return Sink.NumReceived.load() == (bSpanEnded ? 2 : 1); }));
		FTracingProviderTestAccess::StopDrainer(Provider.Get());
	}
#else
	SKIP("Only test targets have the fault seam.");
#endif
}

TEST_CASE("Drainer - a ticked stop ticks its loop until the loop's shutdown completes, however short its wait bound", "[OnlineTracing][Drainer]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig&) {});
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider.Get());
	FTracingProviderTestAccess::StartDrainer(Provider.Get(), /*bOwnThread*/ false);
	REQUIRE(Drainer.IsRunning());
	FTracingDrainerTestAccess::SetStopWaitSeconds(Drainer, 0);
	FTracingProviderTestAccess::StopDrainer(Provider.Get());
	CHECK_FALSE(Drainer.IsRunning());
	CHECK_FALSE(FTracingDrainerTestAccess::IsAbandoned(Drainer));
	CHECK(FTracingDrainerTestAccess::HasLoopShutDown(Drainer));
	CHECK_FALSE(FTracingDrainerTestAccess::IsSignalRegistered(Drainer));
	GLog->Flush();
	CHECK(Warnings.GetLines().Num() == 0);
}

TEST_CASE("Drainer - a stop waits for a wake in flight: within its bound it stops cleanly, past it it abandons the loop, whose shutdown completes when freed", "[OnlineTracing][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	for (const bool bReleaseInTime : { false, true })
	{
		CAPTURE(bReleaseInTime);
		TestUtils::FScopedWarningCapture Warnings;
		// Outlives the drainer, so it counts a shutdown the drainer's destructor completes.
		std::atomic<int32> NumShutdownsCompleted = 0;
		TOptional<TestUtils::FScopedPoolProvider> Provider(InPlace, [](FTracingProviderConfig&) {});
		FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider->Get());
		FTracingDrainerTestAccess::SetShutdownCompleteHook(Drainer, [&NumShutdownsCompleted]()
		{
			NumShutdownsCompleted.fetch_add(1);
		});
		FTracingProviderTestAccess::StartDrainer(Provider->Get(), /*bOwnThread*/ false);
		UE::FManualResetEvent Release;
		std::atomic<bool> bParked = false;
		std::atomic<uint32> ProducerThreadId = 0;
		FTracingDrainerTestAccess::SetWakeInFlightHook(Drainer, [&Release, &bParked, &ProducerThreadId]()
		{
			if (FPlatformTLS::GetCurrentThreadId() == ProducerThreadId.load())
			{
				bParked.store(true);
				Release.WaitFor(FMonotonicTimeSpan::FromSeconds(TestUtils::MaxWait.GetTotalSeconds()));
			}
		});
		TestUtils::FJoinedThread Producer([&ProducerThreadId]()
		{
			ProducerThreadId.store(FPlatformTLS::GetCurrentThreadId());
			StartSpan(OnlineTracingTestScope, "Drainer.InFlight", { .Parent = FSpanParent::Root() }).End();
		});
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		while (!bParked.load() && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		REQUIRE(bParked.load());
		REQUIRE(FTracingDrainerTestAccess::IsTakingWakes(Drainer));
		FTracingDrainerTestAccess::SetStopWaitSeconds(Drainer, bReleaseInTime ? 5.0 : 0.05);
		bool bReleasedAfterStopBegan = false;
		TOptional<TestUtils::FJoinedThread> Releaser;
		if (bReleaseInTime)
		{
			Releaser.Emplace([&Drainer, &Release, &bReleasedAfterStopBegan]()
			{
				// Timed from the stop turning wakes away, so the wake is in flight when the stop begins; held long enough
				// that a stop that did not wait for it would return first.
				bReleasedAfterStopBegan = TestUtils::WaitUntil([&Drainer]()
				{
					return !FTracingDrainerTestAccess::IsTakingWakes(Drainer);
				});
				FPlatformProcess::Sleep(0.05f);
				Release.Notify();
			});
		}
		FTracingProviderTestAccess::StopDrainer(Provider->Get());
		if (bReleaseInTime)
		{
			CHECK_FALSE(FTracingDrainerTestAccess::IsAbandoned(Drainer));
			// Before the producer is joined: the stop itself waited for its wake.
			CHECK(FTracingDrainerTestAccess::GetNumWakesInFlight(Drainer) == 0);
			CHECK(Warnings.CountLinesWith(TEXT("[Drainer][stop_timed_out]")) == 0);
			CHECK(NumShutdownsCompleted.load() == 1);
		}
		else
		{
			CHECK(FTracingDrainerTestAccess::IsAbandoned(Drainer));
			CHECK(FTracingDrainerTestAccess::IsSignalRegistered(Drainer));
			CHECK(Warnings.CountLinesWith(TEXT("[Drainer][stop_timed_out] WakesInFlight=[1]")) == 1);
			CHECK(NumShutdownsCompleted.load() == 0);
			Release.Notify();
		}
		Producer.Join();
		if (Releaser)
		{
			Releaser->Join();
			CHECK(bReleasedAfterStopBegan);
		}
		CHECK(FTracingDrainerTestAccess::GetNumWakesInFlight(Drainer) == 0);
		FTracingDrainerTestAccess::SetWakeInFlightHook(Drainer, nullptr);
		CHECK(Provider->Pump() == 1);
		// An abandoned loop's shutdown completes when the drainer is freed.
		Provider.Reset();
		CHECK(NumShutdownsCompleted.load() == 1);
	}
}
TEST_CASE("Fork - a pre-fork stop that times out latches shutdown and drains nothing, and the refreshed scopes record nothing after it", "[OnlineTracing][Fork][Drainer][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.Host.DrainerThread = TestUtils::FTestInstallHost::EDrainerThread::Real;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider);
	FTracingDrainerTestAccess::SetStopWaitSeconds(Drainer, 0.05);
	FHeldSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
	ON_SCOPE_EXIT
	{
		Sink.Release.Notify();
	};
	EndSpans(1, "Fork.Held");
	REQUIRE(TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); }));
	// Ends while the sink holds the loop and the drain lock: a pump before the fork would wait for the sink.
	EndSpans(1, "Fork.Pending");

	const double StartedAt = FPlatformTime::Seconds();
	FTracingInstallerTestAccess::PreFork(Install.Installer);
	CHECK(FPlatformTime::Seconds() - StartedAt < TestUtils::MaxWait.GetTotalSeconds() / 2);
	CHECK(FTracingDrainerTestAccess::IsAbandoned(Drainer));
	CHECK(Provider.IsShutDown());
	CHECK(Provider.GetNumPendingSpans() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Drainer][stop_timed_out]")) == 1);
	// The installer refreshed the scopes, so a start after it records nothing.
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	{
		FOwnedSpan After = StartSpan(OnlineTracingTestScope, "Fork.After", { .Parent = FSpanParent::Root() });
		CHECK_FALSE(After.IsRecording());
	}
	CHECK(Provider.GetNumLiveSpans() == 0);

	Sink.Release.Notify();
	CHECK(TestUtils::WaitUntil([&Drainer]() { return FTracingDrainerTestAccess::HasLoopShutDown(Drainer); }));
	CHECK(Provider.GetNumPendingSpans() == 1);
	CHECK(Warnings.GetLines().Num() == 1);
}

TEST_CASE("Install - a host that fails to make the drainer's thread gets one Error, and the drainer does not run", "[OnlineTracing][Install][Drainer]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.Host.DrainerThread = TestUtils::FTestInstallHost::EDrainerThread::Fails;
	Install.StartupWithTestScope();
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Install.GetInstalledProvider());
	CHECK(Install.Host.NumDrainerThreadsMade == 1);
	CHECK_FALSE(Drainer.IsRunning());
	CHECK_FALSE(FTracingDrainerTestAccess::IsTakingWakes(Drainer));
	CHECK(Warnings.CountLinesWith(TEXT("[Drainer][thread_not_created]")) == 1);
	CHECK(Warnings.GetLines().Num() == 1);
	// Its ticks run nothing: it is not running, so nothing drains what ends.
	EndSpans(2, "Drainer.NoThread");
	Drainer.TickOnce();
	CHECK(FTracingDrainerTestAccess::GetNumDrains(Drainer) == 0);
	Install.Installer.Shutdown();
}
} // UE::Online::Trace
