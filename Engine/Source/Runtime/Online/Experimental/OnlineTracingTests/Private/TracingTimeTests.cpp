// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "HAL/PlatformTime.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CoreDelegates.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// Time: the drain's anchor, which converts the cycle counts spans keep to epoch nanoseconds, and when it is read again.

namespace UE::Online::Trace
{

namespace
{
	/** A clock whose every reading the test sets, counting the wall-clock reads. */
	struct FFixedClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			return Cycles;
		}

		virtual double GetSecondsPerCycle() const override
		{
			return SecondsPerCycle;
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			++NumWallReads;
			return UnixNanoseconds;
		}

		uint64 Cycles = 1000000;
		double SecondsPerCycle = 1e-7;
		int64 UnixNanoseconds = 1700000000000000000ll;
		mutable int32 NumWallReads = 0;
	};

	/**
	 * With bOnePerRead the cycles advance one per read, whatever the scheduler does, so a re-sync reads the wall clock
	 * exactly once.
	 */
	struct FPlatformCyclesClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			LastCycles = bOnePerRead ? NextCycles++ : FPlatformTime::Cycles64();
			if (bAfterWallRead)
			{
				// A re-sync reads the cycles on either side of the wall time: the anchor is their midpoint.
				AnchorCycles = BeforeWallRead + (LastCycles - BeforeWallRead) / 2;
				bAfterWallRead = false;
			}
			return LastCycles;
		}

		virtual double GetSecondsPerCycle() const override
		{
			return FPlatformTime::GetSecondsPerCycle64();
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			++NumWallReads;
			BeforeWallRead = LastCycles;
			AnchorCycles = LastCycles;
			bAfterWallRead = true;
			return UnixNanoseconds;
		}

		/** Cycles as the anchor of the last wall reading converts them; a later cycle read moves nothing. */
		int64 ToUnix(const uint64 InCycles) const
		{
			return UnixNanoseconds + static_cast<int64>(FMath::RoundToDouble(static_cast<double>(static_cast<int64>(InCycles - AnchorCycles)) * (GetSecondsPerCycle() * 1e9)));
		}

		bool bOnePerRead = false;
		mutable uint64 NextCycles = FPlatformTime::Cycles64();
		mutable uint64 LastCycles = 0;
		mutable uint64 AnchorCycles = 0;
		mutable uint64 BeforeWallRead = 0;
		mutable bool bAfterWallRead = false;
		int64 UnixNanoseconds = 1700000000000000000ll;
		mutable int32 NumWallReads = 0;
	};

	/** Keeps a copy of every snapshot it receives. */
	struct FCopySink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Received.Append(Snapshots.GetData(), Snapshots.Num());
		}

		TArray<FSpanSnapshot> Received;
	};

	/** The event of Snapshot named Name, or null. */
	const FSpanEventSlot* FindEvent(const FSpanSnapshot& Snapshot, const FEventNameId Name, int32& OutIndex)
	{
		for (OutIndex = 0; OutIndex < Snapshot.Events.Num(); ++OutIndex)
		{
			if (Snapshot.Events[OutIndex].Name == Name)
			{
				return &Snapshot.Events[OutIndex];
			}
		}
		return nullptr;
	}
}

TEST_CASE("Time - the anchor converts cycles to epoch nanoseconds from one cycle count and one wall time read together", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	FTracingTimeAnchor Anchor;
	CHECK_FALSE(Anchor.IsValid());
	REQUIRE(Anchor.Resync(Clock));
	CHECK(Anchor.IsValid());
	CHECK(Anchor.Convert(Clock.Cycles + 10) == Clock.UnixNanoseconds + 1000);
	CHECK(Anchor.Convert(Clock.Cycles - 10) == Clock.UnixNanoseconds - 1000);
	int64 Start = 0;
	int64 End = 0;
	CHECK(Anchor.ConvertSpan(Clock.Cycles, Clock.Cycles + 25, Start, End) == FTracingTimeAnchor::EResult::Exact);
	CHECK(Start == Clock.UnixNanoseconds);
	CHECK(End == Clock.UnixNanoseconds + 2500);
	CHECK_FALSE(Anchor.IsClamped());
}

TEST_CASE("Time - a wall clock that cannot be read keeps the last anchor", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	FTracingTimeAnchor Anchor;
	Clock.UnixNanoseconds = -1;
	CHECK_FALSE(Anchor.Resync(Clock));
	CHECK_FALSE(Anchor.IsValid());
	Clock.UnixNanoseconds = 5000000000ll;
	REQUIRE(Anchor.Resync(Clock));
	const uint64 AnchorCycles = Clock.Cycles;
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds = -1;
	CHECK_FALSE(Anchor.Resync(Clock));
	CHECK(Anchor.Convert(AnchorCycles + 1) == 5000000100ll);
}

TEST_CASE("Time - a re-sync never maps a later cycle count earlier than one converted already, and is marked clamped when it would", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	FTracingTimeAnchor Anchor;
	REQUIRE(Anchor.Resync(Clock));
	const int64 Converted = Anchor.Convert(Clock.Cycles + 2000);
	// The wall clock steps back a millisecond while the cycles move on.
	Clock.Cycles += 3000;
	Clock.UnixNanoseconds -= 1000000;
	REQUIRE(Anchor.Resync(Clock));
	CHECK(Anchor.IsClamped());
	CHECK(Anchor.Convert(Clock.Cycles - 1000) >= Converted);
	CHECK(Anchor.Convert(Clock.Cycles - 999) >= Converted);
	int64 Start = 0;
	int64 End = 0;
	CHECK(Anchor.ConvertSpan(Clock.Cycles, Clock.Cycles + 1, Start, End) == FTracingTimeAnchor::EResult::Clamped);
	// A clock that moves forward again ends the clamp.
	Clock.Cycles += 10;
	Clock.UnixNanoseconds += 2000000;
	REQUIRE(Anchor.Resync(Clock));
	CHECK_FALSE(Anchor.IsClamped());
}

TEST_CASE("Time - a span's end is never before its start: a negative duration is clamped to zero", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	FTracingTimeAnchor Anchor;
	REQUIRE(Anchor.Resync(Clock));
	int64 Start = 0;
	int64 End = 0;
	CHECK(Anchor.ConvertSpan(Clock.Cycles + 50, Clock.Cycles + 20, Start, End) == FTracingTimeAnchor::EResult::Clamped);
	CHECK(Start == Clock.UnixNanoseconds + 5000);
	CHECK(End == Start);
}

TEST_CASE("Time - Pump gives each snapshot its start, end and event times in epoch nanoseconds from the provider's clock, keeping the cycles", "[OnlineTracing][Time][Pump]")
{
	FPlatformCyclesClock Clock;
	// Every cycle read comes from this clock, so its cycles need not be real; real ones would let a preemption between
	// the re-sync's two reads make it read the wall clock again.
	Clock.bOnePerRead = true;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	{
		FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Time.Span", { .Parent = FSpanParent::Root() });
		UE_ONLINE_TRACE_ADD_EVENT(Span, "time.event");
	}
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	const FSpanSnapshot& Snapshot = Sink.Received[0];
	CHECK(Clock.NumWallReads == 1);
	CHECK(Snapshot.StartCycles != 0);
	CHECK(Snapshot.StartUnixNanoseconds == Clock.ToUnix(Snapshot.StartCycles));
	CHECK(Snapshot.EndUnixNanoseconds == Clock.ToUnix(Snapshot.EndCycles));
	CHECK(Snapshot.EndUnixNanoseconds >= Snapshot.StartUnixNanoseconds);
	REQUIRE(Snapshot.Events.Num() == 1);
	REQUIRE(Snapshot.EventUnixNanoseconds.Num() == 1);
	CHECK(Snapshot.EventUnixNanoseconds[0] == Clock.ToUnix(Snapshot.Events[0].Cycles));
	CHECK(Snapshot.TimeFlags == ESpanTimeFlags::None);
}

TEST_CASE("Time - a backward wall step across a suspend never maps a span started after it before one that ended at the background note", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	const uint64 C0 = Clock.Cycles;
	const int64 Wall = Clock.UnixNanoseconds;
	// Anchored, with nothing converted through the anchor since.
	Provider.Pump();
	Clock.Cycles = C0 + 10;
	FOwnedSpan Before = StartSpan(OnlineTracingTestScope, "Time.BeforeSuspend", { .Parent = FSpanParent::Root() });
	Clock.Cycles = C0 + 100;
	Before.End();
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	Clock.Cycles = C0 + 101;
	// The wall clock stepped back by 9900 ns more than the counter moved.
	Clock.UnixNanoseconds = Wall - 9900;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles = C0 + 102;
	FOwnedSpan After = StartSpan(OnlineTracingTestScope, "Time.AfterSuspend", { .Parent = FSpanParent::Root() });
	Clock.Cycles = C0 + 150;
	After.End();
	Provider.Pump();
	REQUIRE(Sink.Received.Num() == 2);
	const FSpanSnapshot& Earlier = Sink.Received[0].SpanId == Before.GetContext().GetSpanId() ? Sink.Received[0] : Sink.Received[1];
	const FSpanSnapshot& Later = &Earlier == &Sink.Received[0] ? Sink.Received[1] : Sink.Received[0];
	CHECK(Earlier.EndUnixNanoseconds == Wall + 10000);
	CHECK(Later.StartUnixNanoseconds >= Earlier.EndUnixNanoseconds);
}

TEST_CASE("Time - a suspend that ends while a drain's sinks run is taken before that drain stamps what it detaches", "[OnlineTracing][Time]")
{
	struct FHookSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			Received.Append(Snapshots.GetData(), Snapshots.Num());
			if (OnReceive)
			{
				TFunction<void()> Run = MoveTemp(OnReceive);
				Run();
			}
		}

		TArray<FSpanSnapshot> Received;
		TFunction<void()> OnReceive;
	};
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FHookSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	const uint64 C0 = Clock.Cycles;
	Provider.Pump();
	Clock.Cycles = C0 + 10;
	FOwnedSpan Straddling = StartSpan(OnlineTracingTestScope, "Time.Straddling", { .Parent = FSpanParent::Root() });
	StartSpan(OnlineTracingTestScope, "Time.First", { .Parent = FSpanParent::Root() }).End();
	StartSpan(OnlineTracingTestScope, "Time.Carried", { .Parent = FSpanParent::Root() }).End();
	// One drained, one carried to the next drain, whose sink sees the whole suspend and the straddling span's end.
	REQUIRE(FTracingProviderTestAccess::Pump(Provider.Get(), 1) == 1);
	REQUIRE(Provider.GetPool().GetNumCarried() == 1);
	const FSpanId StraddlingId = Straddling.GetContext().GetSpanId();
	Sink.OnReceive = [&Clock, &Provider, &Straddling, C0]()
	{
		Clock.Cycles = C0 + 100;
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		Clock.Cycles = C0 + 5000;
		Clock.UnixNanoseconds += 3600ll * 1000000000ll;
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Straddling.End();
	};
	Provider.Pump();
	const FSpanSnapshot* const Found = Sink.Received.FindByPredicate([StraddlingId](const FSpanSnapshot& Each) { return Each.SpanId == StraddlingId; });
	REQUIRE(Found != nullptr);
	CHECK(EnumHasAnyFlags(Found->TimeFlags, ESpanTimeFlags::Suspended));
}
TEST_CASE("Time - a re-sync a return to the foreground asks for that cannot read the clock is tried again at the next drain", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	Provider.Pump();
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	Clock.Cycles += 1000;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.UnixNanoseconds = -1;
	Provider.Pump();
	const int32 AfterFailed = Clock.NumWallReads;
	Clock.UnixNanoseconds = 1700000000000000000ll;
	Provider.Pump();
	CHECK(Clock.NumWallReads == AfterFailed + 1);
	Provider.Pump();
	CHECK(Clock.NumWallReads == AfterFailed + 1);
}
TEST_CASE("Time - a real fork's child handler alone asks the next drain to read the clock again; a fake fork's does not", "[OnlineTracing][Time][Fork]")
{
	FFixedClock Clock;
	// No drainer, so nothing but the handler can ask for the read.
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	Provider.Pump();
	const int32 Before = Clock.NumWallReads;
	Provider.Pump();
	CHECK(Clock.NumWallReads == Before);
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1, ETracingForkedChild::ContinuesParent);
	Provider.Pump();
	CHECK(Clock.NumWallReads == Before);
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 2, ETracingForkedChild::CopyOfParent);
	Provider.Pump();
	CHECK(Clock.NumWallReads == Before + 1);
}
TEST_CASE("Time - the drain reads the clock again only after the drainer starts, a forked child, or a return to the foreground", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	FTracingProviderTestAccess::SetClock(Provider, Clock);
	Install.Pump();
	CHECK(Clock.NumWallReads == 1);
	Install.Pump();
	CHECK(Clock.NumWallReads == 1);

	FTracingProviderTestAccess::StopDrainer(Provider);
	FTracingProviderTestAccess::StartDrainer(Provider, /*bOwnThread*/ false);
	Install.Pump();
	CHECK(Clock.NumWallReads == 2);

	FTracingInstallerTestAccess::PreFork(Install.Installer);
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	Install.Pump();
	CHECK(Clock.NumWallReads == 3);

	// The lifecycle handlers only note the time; the drain acts on it.
	FTracingInstallerTestAccess::EnteredBackground(Install.Installer);
	CHECK(Clock.NumWallReads == 3);
	Install.Pump();
	CHECK(Clock.NumWallReads == 3);
	FTracingInstallerTestAccess::EnteredForeground(Install.Installer);
	CHECK(Clock.NumWallReads == 3);
	Install.Pump();
	CHECK(Clock.NumWallReads == 4);
	CHECK(Pool.GetNumCarried() == 0);
}

TEST_CASE("Time - a span that straddles a suspend gets a suspended event in its snapshot, at the suspend's time, never in its record", "[OnlineTracing][Time]")
{
	FPlatformCyclesClock Clock;
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingProviderTestAccess::SetClock(Provider, Clock);
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	Install.Pump();

	FOwnedSpan Straddling = StartSpan(OnlineTracingTestScope, "Time.Straddling", { .Parent = FSpanParent::Root() });
	FTracingInstallerTestAccess::EnteredBackground(Install.Installer);
	const uint64 SuspendCycles = Clock.LastCycles;
	FTracingInstallerTestAccess::EnteredForeground(Install.Installer);
	FOwnedSpan After = StartSpan(OnlineTracingTestScope, "Time.After", { .Parent = FSpanParent::Root() });
	Straddling.End();
	After.End();
	CHECK(Install.Pump() == 2);
	REQUIRE(Sink.Received.Num() == 2);

	const FEventNameId Suspended = Install.Host.Registry.Get().Find<ETraceNamePartition::EventName>("suspended");
	REQUIRE(Suspended.IsValid());
	int32 EventIndex = 0;
	const FSpanEventSlot* const Event = FindEvent(Sink.Received[0], Suspended, EventIndex);
	REQUIRE(Event != nullptr);
	CHECK(Event->Cycles == SuspendCycles);
	CHECK(EnumHasAnyFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::Suspended));
	CHECK(Sink.Received[0].EventUnixNanoseconds[EventIndex] >= Sink.Received[0].StartUnixNanoseconds);
	CHECK(Sink.Received[0].EventUnixNanoseconds[EventIndex] <= Sink.Received[0].EndUnixNanoseconds);
	CHECK(FindEvent(Sink.Received[1], Suspended, EventIndex) == nullptr);
	CHECK_FALSE(EnumHasAnyFlags(Sink.Received[1].TimeFlags, ESpanTimeFlags::Suspended));
}

TEST_CASE("Time - snapshots converted after the wall clock went backwards are flagged", "[OnlineTracing][Time]")
{
	FPlatformCyclesClock Clock;
	// Every cycle read comes from this clock, so its cycles need not be real; real ones would let a preemption between
	// the re-sync's two reads make it read the wall clock again.
	Clock.bOnePerRead = true;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	StartSpan(OnlineTracingTestScope, "Time.Before", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Pump() == 1);
	Clock.UnixNanoseconds -= 1000000000ll;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	StartSpan(OnlineTracingTestScope, "Time.After", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 2);
	CHECK_FALSE(EnumHasAnyFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::Clamped));
	CHECK(EnumHasAnyFlags(Sink.Received[1].TimeFlags, ESpanTimeFlags::Clamped));
	CHECK(Sink.Received[1].StartUnixNanoseconds >= Sink.Received[0].EndUnixNanoseconds);
}

TEST_CASE("Time - the installer listens to the app's lifecycle from install, and stops at shutdown", "[OnlineTracing][Time][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	CHECK(FCoreDelegates::ApplicationWillEnterBackgroundDelegate.IsBoundToObject(&Install.Installer));
	CHECK(FCoreDelegates::ApplicationHasEnteredForegroundDelegate.IsBoundToObject(&Install.Installer));
	Install.Installer.Shutdown();
	CHECK_FALSE(FCoreDelegates::ApplicationWillEnterBackgroundDelegate.IsBoundToObject(&Install.Installer));
	CHECK_FALSE(FCoreDelegates::ApplicationHasEnteredForegroundDelegate.IsBoundToObject(&Install.Installer));
}

TEST_CASE("Time - with the suspended event's name refused, a straddling span keeps its Suspended flag and counts the event it could not add", "[OnlineTracing][Time]")
{
	FPlatformCyclesClock Clock;
	TestUtils::FScopedWarningCapture Warnings;
	FTraceNameRegistryConfig Caps;
	Caps.EventNames = { 1, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		// Taken before the pool is made, so the pool's own event name finds the partition full.
		Config.Registry->RegisterEventName("Time.Other");
	});
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	Provider.Pump();
	FOwnedSpan Straddling = StartSpan(OnlineTracingTestScope, "Time.StraddlingRefused", { .Parent = FSpanParent::Root() });
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Straddling.End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	const FSpanSnapshot& Snapshot = Sink.Received[0];
	CHECK(EnumHasAnyFlags(Snapshot.TimeFlags, ESpanTimeFlags::Suspended));
	CHECK(Snapshot.Events.IsEmpty());
	CHECK(Snapshot.EventUnixNanoseconds.IsEmpty());
	CHECK(Snapshot.NumDroppedEvents == 1);
}
TEST_CASE("Time - across a suspend the cycle counter stopped through, a span's start maps with the anchor from before it and its end with the one after", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	const int64 Wall = Clock.UnixNanoseconds;
	// One cycle is 100 ns: the anchor pairs cycle 1,000,000 with Wall.
	Provider.Pump();
	Clock.Cycles += 1000;
	FOwnedSpan Straddling = StartSpan(OnlineTracingTestScope, "Time.Stopped", { .Parent = FSpanParent::Root() });
	Clock.Cycles += 1000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	// An hour passes and the counter does not move; then 100 us more before the drain reads the clock again.
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Straddling.End();
	Clock.UnixNanoseconds = Wall + 3600ll * 1000000000ll + 300000;
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	const FSpanSnapshot& Snapshot = Sink.Received[0];
	CHECK(Snapshot.StartUnixNanoseconds == Wall + 100000);
	CHECK(Snapshot.EndUnixNanoseconds == Wall + 3600ll * 1000000000ll + 300000);
	CHECK(Snapshot.EndUnixNanoseconds - Snapshot.StartUnixNanoseconds >= 3600ll * 1000000000ll);
	REQUIRE(Snapshot.EventUnixNanoseconds.Num() == 1);
	CHECK(Snapshot.EventUnixNanoseconds[0] == Wall + 200000);
	CHECK(Snapshot.EventUnixNanoseconds[0] > Snapshot.StartUnixNanoseconds);
	CHECK_FALSE(EnumHasAnyFlags(Snapshot.TimeFlags, ESpanTimeFlags::Clamped));

	// A span that started before an earlier suspend than the last is flagged: only the last suspend's anchor is kept.
	// The wall clock now runs with the counter, so no re-sync clamps on its own.
	const auto Suspend = [&Clock, &Provider]()
	{
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Provider.Pump();
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
	};
	FOwnedSpan TwoSuspends = StartSpan(OnlineTracingTestScope, "Time.TwoSuspends", { .Parent = FSpanParent::Root() });
	Suspend();
	FOwnedSpan OneSuspend = StartSpan(OnlineTracingTestScope, "Time.OneSuspend", { .Parent = FSpanParent::Root() });
	Suspend();
	TwoSuspends.End();
	OneSuspend.End();
	CHECK(Provider.Pump() == 2);
	REQUIRE(Sink.Received.Num() == 3);
	CHECK(EnumHasAllFlags(Sink.Received[1].TimeFlags, ESpanTimeFlags::Clamped | ESpanTimeFlags::Suspended));
	CHECK(EnumHasAnyFlags(Sink.Received[2].TimeFlags, ESpanTimeFlags::Suspended));
	CHECK_FALSE(EnumHasAnyFlags(Sink.Received[2].TimeFlags, ESpanTimeFlags::Clamped));
}

TEST_CASE("Time - replay ranks a span started before a suspend the counter stopped through by the wall time it started at", "[OnlineTracing][Time][Replay]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
	});
	const int64 Wall = Clock.UnixNanoseconds;
	// One cycle is 100 ns: the anchor pairs cycle 1,000,000 with Wall.
	Provider.Pump();
	Clock.Cycles += 1000;
	FOwnedSpan Before = StartSpan(OnlineTracingTestScope, "Time.BeforeSuspend", { .Parent = FSpanParent::Root() });
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds = Wall + 3600ll * 1000000000ll + 200000;
	int64 LastActive = 0;
	TArray<FSpanPool::FReplaySpan> Spans;
	REQUIRE(Provider.GetPool().ReplayView(1.0, Spans, [&LastActive](TArray<FSpanPool::FReplaySpan>& InSlots)
	{
		LastActive = InSlots.Num() == 1 ? InSlots[0].LastActiveUnixNanoseconds : 0;
	},
	[](const FSpanSnapshot& Snapshot, const bool bOpen) {}));
	CHECK(LastActive == Wall + 100000);
	Before.End();
	Provider.Pump();
}

TEST_CASE("Time - a span started after the background note, before a suspend the counter stopped through, maps its start with the anchor from before it and is flagged Suspended", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	const int64 Wall = Clock.UnixNanoseconds;
	// One cycle is 100 ns: the anchor pairs cycle 1,000,000 with Wall.
	Provider.Pump();
	Clock.Cycles += 1000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	// The app runs on after the note; then the counter stops for an hour until the foreground note.
	Clock.Cycles += 10;
	FOwnedSpan Late = StartSpan(OnlineTracingTestScope, "Time.AfterNote", { .Parent = FSpanParent::Root() });
	Clock.Cycles += 10;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Late.End();
	Clock.UnixNanoseconds = Wall + 3600ll * 1000000000ll + 202000;
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	const FSpanSnapshot& Snapshot = Sink.Received[0];
	CHECK(Snapshot.StartUnixNanoseconds == Wall + 101000);
	CHECK(Snapshot.EndUnixNanoseconds == Wall + 3600ll * 1000000000ll + 202000);
	CHECK(EnumHasAnyFlags(Snapshot.TimeFlags, ESpanTimeFlags::Suspended));
}

TEST_CASE("Time - a suspend before the first clock read flags a span that straddles it Clamped and Suspended, with no event time", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// No drain has run, so no anchor exists when the app returns to the foreground.
	FOwnedSpan Straddling = StartSpan(OnlineTracingTestScope, "Time.EarlySuspend", { .Parent = FSpanParent::Root() });
	Clock.Cycles += 1000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Straddling.End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	CHECK(EnumHasAllFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::Clamped | ESpanTimeFlags::Suspended));
	CHECK(Sink.Received[0].Events.IsEmpty());
	CHECK(Sink.Received[0].NumDroppedEvents == 0);
}

TEST_CASE("Time - two suspends before one drain keep the earliest: a span across only the first is Suspended, one started between them Clamped", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	Provider.Pump();
	// The wall clock runs with the counter, so no re-sync clamps on its own.
	const auto Suspend = [&Clock, &Provider]()
	{
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
	};
	FOwnedSpan AcrossFirst = StartSpan(OnlineTracingTestScope, "Time.AcrossFirst", { .Parent = FSpanParent::Root() });
	Suspend();
	AcrossFirst.End();
	FOwnedSpan Between = StartSpan(OnlineTracingTestScope, "Time.Between", { .Parent = FSpanParent::Root() });
	Suspend();
	Between.End();
	CHECK(Provider.Pump() == 2);
	REQUIRE(Sink.Received.Num() == 2);
	CHECK(EnumHasAnyFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::Suspended));
	CHECK(EnumHasAllFlags(Sink.Received[1].TimeFlags, ESpanTimeFlags::Clamped | ESpanTimeFlags::Suspended));
}

TEST_CASE("Time - three suspends before one drain flag a span across only the middle one Suspended", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	Provider.Pump();
	const auto Suspend = [&Clock, &Provider]()
	{
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
	};
	Suspend();
	FOwnedSpan AcrossMiddle = StartSpan(OnlineTracingTestScope, "Time.AcrossMiddle", { .Parent = FSpanParent::Root() });
	Suspend();
	AcrossMiddle.End();
	FOwnedSpan AfterMiddle = StartSpan(OnlineTracingTestScope, "Time.AfterMiddle", { .Parent = FSpanParent::Root() });
	AfterMiddle.End();
	Suspend();
	CHECK(Provider.Pump() == 2);
	REQUIRE(Sink.Received.Num() == 2);
	CHECK(EnumHasAllFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::Clamped | ESpanTimeFlags::Suspended));
	// Its event would be mapped across the first suspend, whose anchor is not kept: it gets none.
	CHECK(Sink.Received[0].Events.IsEmpty());
}

TEST_CASE("Time - two suspends before one drain give a span across the second no suspended event, since the anchor before it is not kept", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	Provider.Pump();
	// The first suspend stops the counter for an hour; the second runs with the wall clock.
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	Clock.UnixNanoseconds += 3600ll * 1000000000ll;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	FOwnedSpan AcrossSecond = StartSpan(OnlineTracingTestScope, "Time.AcrossSecond", { .Parent = FSpanParent::Root() });
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	AcrossSecond.End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	CHECK(EnumHasAnyFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::Suspended));
	CHECK(Sink.Received[0].Events.IsEmpty());
	CHECK(Sink.Received[0].NumDroppedEvents == 0);
}

TEST_CASE("Time - background, foreground and background again before a drain records the second suspend once it ends, not while it runs", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	Provider.Pump();
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	FOwnedSpan AcrossSecond = StartSpan(OnlineTracingTestScope, "Time.AcrossSecond", { .Parent = FSpanParent::Root() });
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	// The drain runs while the app is in the background the second time: that suspend has not ended yet.
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	Provider.Pump();
	// The counter stops for an hour, then the app returns.
	Clock.UnixNanoseconds += 3600ll * 1000000000ll;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	AcrossSecond.End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	// The span straddles one suspend, recorded once it ended, with the anchor read before it: an exact suspended event.
	const FSpanSnapshot& Span = Sink.Received[0];
	CHECK(EnumHasAnyFlags(Span.TimeFlags, ESpanTimeFlags::Suspended));
	CHECK_FALSE(EnumHasAnyFlags(Span.TimeFlags, ESpanTimeFlags::Clamped));
	CHECK(Span.Events.Num() == 1);
	CHECK(Span.EndUnixNanoseconds - Span.StartUnixNanoseconds >= 3600ll * 1000000000ll);
}

TEST_CASE("Time - a re-sync whose cycle reads are far apart reads again and anchors at the closest pair", "[OnlineTracing][Time]")
{
	struct FScriptedClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			return Cycles[FMath::Min(NextCycles++, Cycles.Num() - 1)];
		}
		virtual double GetSecondsPerCycle() const override
		{
			return 1e-7;
		}
		virtual int64 GetUnixNanoseconds() const override
		{
			return Walls[FMath::Min(NextWall++, Walls.Num() - 1)];
		}
		TArray<uint64> Cycles;
		TArray<int64> Walls;
		mutable int32 NextCycles = 0;
		mutable int32 NextWall = 0;
	};
	FScriptedClock Clock;
	// The first try is preempted for 20 ms between its reads; the second is two cycles wide.
	Clock.Cycles = { 1000000, 1200000, 5000000, 5000002, 5000002 };
	Clock.Walls = { 1700000000000000000ll, 1700000000123456789ll };
	FTracingTimeAnchor Anchor;
	REQUIRE(Anchor.Resync(Clock));
	CHECK(Anchor.Peek(5000001) == 1700000000123456789ll);
}

TEST_CASE("Time - a count converted again after a re-sync steps forward keeps its later time, so a step back never maps a later count before it", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	FTracingTimeAnchor Anchor;
	REQUIRE(Anchor.Resync(Clock));
	const uint64 Count = Clock.Cycles + 100;
	Anchor.Convert(Count);
	// The wall clock steps forward a second; the same count converted again maps a second later.
	Clock.UnixNanoseconds += 1000000000ll;
	REQUIRE(Anchor.Resync(Clock));
	const int64 Later = Anchor.Convert(Count);
	// Then back two seconds: the next count is raised above the later time, not only above the first.
	Clock.UnixNanoseconds -= 2000000000ll;
	REQUIRE(Anchor.Resync(Clock));
	CHECK(Anchor.Convert(Count + 1) >= Later);
	CHECK(Anchor.IsClamped());
}

TEST_CASE("Time - an older count converted after a re-sync steps forward bounds the counts after it, so a step back maps none of them before it", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	FTracingTimeAnchor Anchor;
	REQUIRE(Anchor.Resync(Clock));
	const uint64 Base = Clock.Cycles;
	Anchor.Convert(Base + 100);
	// The wall clock steps forward a second; an older count converted now maps after the newer one.
	Clock.UnixNanoseconds += 1000000000ll;
	REQUIRE(Anchor.Resync(Clock));
	const int64 Older = Anchor.Convert(Base + 10);
	// Then back two seconds: the count just after the older one still maps no earlier than it.
	Clock.UnixNanoseconds -= 2000000000ll;
	REQUIRE(Anchor.Resync(Clock));
	CHECK(Anchor.IsClamped());
	CHECK(Anchor.Convert(Base + 11) >= Older);
	CHECK(Anchor.Convert(Base + 100) >= Older);
}

TEST_CASE("Time - the drain counts the attributes each event dropped and a suspended event it could not add", "[OnlineTracing][Time][Counters]")
{
	FPlatformCyclesClock Clock;
	// Takes the registry's Warning for the refused event name.
	TestUtils::FScopedWarningCapture Warnings;
	FTraceNameRegistryConfig Caps;
	Caps.EventNames = { 2, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
		Config.Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max;
		// Taken before the pool is made, so the pool's own event name finds the partition full after the next.
		Config.Registry->RegisterEventName("Time.Other");
		Config.Registry->RegisterEventName("pool.many");
	});
	Provider.Pump();
	FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Time.DroppedInEvents", { .Parent = FSpanParent::Root() });
	UE_ONLINE_TRACE_ADD_EVENT(Span, "pool.many", TestAttributes::Count, 1, TestAttributes::Count, 2, TestAttributes::Count, 3, TestAttributes::Count, 4, TestAttributes::Count, 5, TestAttributes::Count, 6, TestAttributes::Count, 7, TestAttributes::Count, 8, TestAttributes::Count, 9, TestAttributes::Count, 10, TestAttributes::Count, 11, TestAttributes::Count, 12, TestAttributes::Count, 13, TestAttributes::Count, 14, TestAttributes::Count, 15, TestAttributes::Count, 16, TestAttributes::Count, 17);
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	Span.End();
	CHECK(Provider.Pump() == 1);
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::DroppedAttributes) == 1);
	CHECK(Totals.Get(ETracingDrainCounter::DroppedEvents) == 1);
}

TEST_CASE("Time - with no wall clock ever read, snapshots keep their cycles, carry NoWallClock and wall times of 0, and a re-sync asked for is tried again", "[OnlineTracing][Time]")
{
	FFixedClock Clock;
	Clock.UnixNanoseconds = -1;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	StartSpan(OnlineTracingTestScope, "Time.NoWallClock", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 1);
	CHECK(EnumHasAnyFlags(Sink.Received[0].TimeFlags, ESpanTimeFlags::NoWallClock));
	CHECK(Sink.Received[0].StartUnixNanoseconds == 0);
	CHECK(Sink.Received[0].EndUnixNanoseconds == 0);
	CHECK(Sink.Received[0].StartCycles == Clock.Cycles);

	// Once the clock reads, the anchor is made; a re-sync asked for while it fails is kept for the next drain.
	Clock.UnixNanoseconds = 1700000000000000000ll;
	Provider.Pump();
	Clock.UnixNanoseconds = -1;
	Provider.GetPool().RequestClockResync();
	const int32 ReadsBefore = Clock.NumWallReads;
	Provider.Pump();
	Clock.UnixNanoseconds = 1800000000000000000ll;
	Provider.Pump();
	CHECK(Clock.NumWallReads == ReadsBefore + 2);
	StartSpan(OnlineTracingTestScope, "Time.WallClockBack", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Pump() == 1);
	REQUIRE(Sink.Received.Num() == 2);
	CHECK_FALSE(EnumHasAnyFlags(Sink.Received[1].TimeFlags, ESpanTimeFlags::NoWallClock));
	CHECK(Sink.Received[1].StartUnixNanoseconds == 1800000000000000000ll);
}

TEST_CASE("Time - a suspend that ends while a drain takes the last one is handed over whole, so a span across it is still flagged Suspended", "[OnlineTracing][Time][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FSettableClock Clock;
	Clock.Cycles = 1000;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FSpanPool& Pool = Provider.GetPool();
	FCopySink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);
	Provider.Pump();
	// Suspend A ends before the drain; the span starts after it.
	Clock.Cycles = 2000;
	Pool.NoteEnteredBackground();
	Clock.Cycles = 3000;
	Pool.NoteEnteredForeground();
	Clock.Cycles = 4000;
	FOwnedSpan Across = StartSpan(OnlineTracingTestScope, "Time.AcrossSecond", { .Parent = FSpanParent::Root() });
	REQUIRE(Across.IsRecording());
	const FSpanId AcrossId = Across.GetContext().GetSpanId();

	// Suspend B runs whole, on another thread, while the drain is between its two takes. Before the hand-off was one
	// step, B's earliest time was lost there, so suspend C, ending before the next drain, hid B.
	std::atomic<bool> bReady = false;
	std::atomic<bool> bDone = false;
	bool bReadyInTime = false;
	bool bTakenUnderLock = false;
	TUniquePtr<TestUtils::FJoinedThread> Suspending;
	Pool.SetFaultHook([&Pool, &Clock, &bReady, &bDone, &bReadyInTime, &bTakenUnderLock, &Suspending](const FSpanPool::EFaultPoint Point, uint32)
	{
		if (Point != FSpanPool::EFaultPoint::BetweenSuspendTakes || Suspending)
		{
			return;
		}
		// The drain holds the hand-off lock between its two takes, so the note below cannot publish between them.
		bTakenUnderLock = FSpanPoolTestAccess::IsSuspendHandOffLockHeld(Pool);
		Suspending = MakeUnique<TestUtils::FJoinedThread>([&Pool, &Clock, &bReady, &bDone]()
		{
			Clock.Cycles = 5000;
			Pool.NoteEnteredBackground();
			Clock.Cycles = 6000;
			bReady.store(true);
			Pool.NoteEnteredForeground();
			bDone.store(true);
		});
		// The note waits for this drain's take once the hand-off is one step; it finished here before.
		bReadyInTime = TestUtils::WaitUntil([&bReady]() { return bReady.load(); });
		const double GiveUpAt = FPlatformTime::Seconds() + 0.1;
		while (!bDone.load() && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Sleep(0.001f);
		}
	});
	Provider.Pump();
	Pool.SetFaultHook(nullptr);
	REQUIRE(Suspending);
	Suspending->Join();
	CHECK(bReadyInTime);
	CHECK(bTakenUnderLock);
	REQUIRE(bDone.load());

	Clock.Cycles = 7000;
	Across.End();
	// A drain looks for ended suspends twice, so B may be taken already. Suspend C would then replace it, not hide it.
	if (FSpanPoolTestAccess::HasEndedSuspendToTake(Pool))
	{
		Clock.Cycles = 8000;
		Pool.NoteEnteredBackground();
		Clock.Cycles = 9000;
		Pool.NoteEnteredForeground();
	}
	Provider.Pump();
	const FSpanSnapshot* const Snapshot = Sink.Received.FindByPredicate([&AcrossId](const FSpanSnapshot& Each) { return Each.SpanId == AcrossId; });
	REQUIRE(Snapshot != nullptr);
	// The span overlaps B, whether this drain or the last took it, so it is flagged.
	CHECK(EnumHasAnyFlags(Snapshot->TimeFlags, ESpanTimeFlags::Suspended));
}
} // UE::Online::Trace
