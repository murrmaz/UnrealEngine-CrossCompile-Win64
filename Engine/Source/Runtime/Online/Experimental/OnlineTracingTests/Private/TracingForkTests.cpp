// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Fork.h"
#include "Misc/ScopeExit.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingReplay.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingSampling.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingStats.h"
#include "Online/Trace/TracingVisibility.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TraceTestValues.h"
#include "TracingInstallTestUtils.h"

#include <atomic>
#include <type_traits>

// Fork: the installer's handlers, run directly as the engine's fork would run them; tests never fork.

namespace UE::Online::Trace
{

namespace
{
	/** Counts the snapshots it receives, and keeps the fork epoch of the last. */
	struct FEpochSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			for (const FSpanSnapshot& Snapshot : Snapshots)
			{
				LastEpoch = Snapshot.ProcessEpoch;
			}
			NumReceived += Snapshots.Num();
		}

		int32 NumReceived = 0;
		uint32 LastEpoch = 0;
	};

	bool IsBoundToFork(const FTracingInstaller& Installer)
	{
		return FCoreDelegates::OnParentPreFork.IsBoundToObject(&Installer) || FCoreDelegates::OnPostFork.IsBoundToObject(&Installer)
			|| FCoreDelegates::OnChildEndFramePostFork.IsBoundToObject(&Installer);
	}
}

/** The first-drop latches' types, which a forked child's handler resets while a drain a stop abandoned may set them. */
struct FTracingVisibilityTestAccess
{
	static constexpr bool bAtomicLatches = std::is_same_v<decltype(FTracingVisibility::WarnedCounterBits), std::atomic<uint32>>
		&& std::is_same_v<decltype(FTracingVisibility::WarnedDrainBits), std::atomic<uint32>>;

	static void SetLatches(FTracingVisibility& Visibility, const uint32 CounterBits, const uint32 DrainBits)
	{
		Visibility.WarnedCounterBits.store(CounterBits, std::memory_order_relaxed);
		Visibility.WarnedDrainBits.store(DrainBits, std::memory_order_relaxed);
	}

	static uint32 GetCounterLatch(const FTracingVisibility& Visibility)
	{
		return Visibility.WarnedCounterBits.load(std::memory_order_relaxed);
	}

	static uint32 GetDrainLatch(const FTracingVisibility& Visibility)
	{
		return Visibility.WarnedDrainBits.load(std::memory_order_relaxed);
	}

	static void WarnFirstDrops(FTracingVisibility& Visibility, const FTracingCounterTotals& Totals)
	{
		Visibility.WarnFirstDrops(Totals);
	}
};

TEST_CASE("Fork - the first-drop latches a child's handler resets are atomic, since a drain a timed-out stop abandoned may still set them", "[OnlineTracing][Fork]")
{
	// The race itself needs an abandoned loop to run its drain at the reset, which no seam can schedule: the type is
	// what the test can check, and that the child's handler clears both latches.
	CHECK(FTracingVisibilityTestAccess::bAtomicLatches);
	TestUtils::FScopedPoolProvider Provider;
	FTracingVisibility& Visibility = FTracingProviderTestAccess::GetVisibility(Provider.Get());
	FTracingVisibilityTestAccess::SetLatches(Visibility, ~0u, ~0u);
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1);
	CHECK(FTracingVisibilityTestAccess::GetCounterLatch(Visibility) == 0);
	CHECK(FTracingVisibilityTestAccess::GetDrainLatch(Visibility) == 0);
}

TEST_CASE("Fork - a child warns first_drop for its own first drop of a cause, never for the count it carries from its parent", "[OnlineTracing][Fork][Counters]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	TestUtils::FScopedWarningCapture Warnings;
	const auto DropOne = []()
	{
		FOwnedSpan Held = StartSpan(OnlineTracingTestScope, "Fork.Held", { .Parent = FSpanParent::Root() });
		StartSpan(OnlineTracingTestScope, "Fork.Dropped", { .Parent = FSpanParent::Root() }).End();
	};
	DropOne();
	Provider.Pump();
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[PoolFull], Count=[1]")) == 1);
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1);
	Provider.Pump();
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop]")) == 1);
	DropOne();
	Provider.Pump();
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[PoolFull], Count=[2]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop]")) == 2);
}

TEST_CASE("Fork - a child warns first_drop for a drain counter only past the count it carries from its parent", "[OnlineTracing][Fork][Counters]")
{
	TestUtils::FScopedPoolProvider Provider;
	FTracingVisibility& Visibility = FTracingProviderTestAccess::GetVisibility(Provider.Get());
	TestUtils::FScopedWarningCapture Warnings;
	FTracingCounterTotals Totals;
	Totals.DrainCounts[static_cast<int32>(ETracingDrainCounter::DroppedAttributes)] = 3;
	Visibility.HandleForkedChild(Totals);
	FTracingVisibilityTestAccess::WarnFirstDrops(Visibility, Totals);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop]")) == 0);
	Totals.DrainCounts[static_cast<int32>(ETracingDrainCounter::DroppedAttributes)] = 4;
	FTracingVisibilityTestAccess::WarnFirstDrops(Visibility, Totals);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[DroppedAttributes], Count=[4]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop]")) == 1);
}

TEST_CASE("Fork - a child of either kind has its new instance id before its handler lets go of the drain lock", "[OnlineTracing][Fork]")
{
#if UE_ONLINE_TRACING_TEST_SEAMS
	for (const ETracingForkedChild ForkedChild : { ETracingForkedChild::CopyOfParent, ETracingForkedChild::ContinuesParent })
	{
		CAPTURE(static_cast<int32>(ForkedChild));
		TestUtils::FScopedTracingInstall Install;
		Install.StartupWithTestScope();
		FTracingProvider& Provider = Install.GetInstalledProvider();
		const auto GetInstanceId = [&Provider]() -> FString
		{
			const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Provider);
			const FString* const Id = Effective ? Effective->Find(ANSITEXTVIEW("service.instance.id")) : nullptr;
			return Id ? *Id : FString();
		};
		const FString Parent = GetInstanceId();
		REQUIRE_FALSE(Parent.IsEmpty());
		// A drain or a replay on another thread sees the child's epoch and its id together.
		FString UnderLock;
		FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
		Pool.SetFaultHook([&UnderLock, &GetInstanceId](const FSpanPool::EFaultPoint Point, uint32)
		{
			if (Point == FSpanPool::EFaultPoint::BeforeRunUnlock)
			{
				UnderLock = GetInstanceId();
			}
		});
		FTracingProviderTestAccess::HandleForkedChild(Provider, /*ChildIndex*/ 1, ForkedChild);
		Pool.SetFaultHook(nullptr);
		const FString Child = GetInstanceId();
		CHECK_FALSE(Child.IsEmpty());
		CHECK(Child != Parent);
		CHECK(UnderLock == Child);
	}
#else
	SKIP("Only test targets have the fault seam.");
#endif
}

TEST_CASE("Fork - a test's fork is a real fork's unless asked; asked, a child in the process that prepared the fork is a fake fork's, and one in another process a real fork's", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedPoolProvider Provider;
	FTracingProviderTestAccess::PrepareForFork(Provider.Get());
	CHECK(FTracingProviderTestAccess::GetForkedChild(Provider.Get()) == ETracingForkedChild::CopyOfParent);
	FTracingProviderTestAccess::SetDetectForkedChild(Provider.Get(), true);
	CHECK(FTracingProviderTestAccess::GetForkedChild(Provider.Get()) == ETracingForkedChild::ContinuesParent);
	FTracingProviderTestAccess::SetPreForkProcessId(Provider.Get(), FPlatformProcess::GetCurrentProcessId() + 1);
	CHECK(FTracingProviderTestAccess::GetForkedChild(Provider.Get()) == ETracingForkedChild::CopyOfParent);
}

TEST_CASE("Fork - a child of a fork prepared with -WaitAndForkSkipFork is a real fork's, though it runs in the process that prepared it", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedPoolProvider Provider;
	FTracingProviderTestAccess::SetDetectForkedChild(Provider.Get(), true);
	FTracingProviderTestAccess::PrepareForFork(Provider.Get());
	// Whatever this process was launched with.
	FTracingProviderTestAccess::SetPreForkSkipsFork(Provider.Get(), false);
	REQUIRE(FTracingProviderTestAccess::GetForkedChild(Provider.Get()) == ETracingForkedChild::ContinuesParent);
	FTracingProviderTestAccess::SetPreForkSkipsFork(Provider.Get(), true);
	CHECK(FTracingProviderTestAccess::GetForkedChild(Provider.Get()) == ETracingForkedChild::CopyOfParent);
}

TEST_CASE("Fork - a fake fork's child keeps its epoch, its spans in flight and its first-drop latches", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 2);
	TestUtils::FScopedWarningCapture Warnings;
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider.Get());
	FEpochSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);
	FOwnedSpan InFlight = StartSpan(OnlineTracingTestScope, "Fork.InFlight", { .Parent = FSpanParent::Root() });
	REQUIRE(InFlight.IsRecording());
	const auto DropOne = []()
	{
		FOwnedSpan Held = StartSpan(OnlineTracingTestScope, "Fork.Held", { .Parent = FSpanParent::Root() });
		StartSpan(OnlineTracingTestScope, "Fork.Dropped", { .Parent = FSpanParent::Root() }).End();
	};
	DropOne();
	Provider.Pump();
	REQUIRE(Warnings.CountLinesWith(TEXT("[Visibility][first_drop]")) == 1);
	Sink.NumReceived = 0;

	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1, ETracingForkedChild::ContinuesParent);
	CHECK(Pool.GetProcessEpoch() == 0);
	InFlight.End();
	DropOne();
	Provider.Pump();
	CHECK(Sink.NumReceived == 2);
	CHECK(Sink.LastEpoch == 0);
	CHECK(Pool.GetNumDiscardedAfterFork() == 0);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop]")) == 1);
}

TEST_CASE("Fork - a fake fork's child shares its parent's process, so its volume caps keep the tokens the parent took", "[OnlineTracing][Fork][Decision]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FFixedSampler Sampler(true);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Sampler](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Sampler;
		Config.Boot.MaxSampledRootsPerSecond = 1;
	});
	const auto TakesToken = []()
	{
		return StartSpan(OnlineTracingTestScope, "Fork.SampledRoot", { .Parent = FSpanParent::Root() }).IsSampled();
	};
	CHECK(TakesToken());
	CHECK_FALSE(TakesToken());
	FTracingProviderTestAccess::PrepareForFork(Provider.Get());
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 3, ETracingForkedChild::ContinuesParent);
	CHECK_FALSE(TakesToken());
	Provider.Pump();
}
TEST_CASE("Fork - the installer listens for the fork from install, and stops at shutdown", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	CHECK(FCoreDelegates::OnParentPreFork.IsBoundToObject(&Install.Installer));
	CHECK(FCoreDelegates::OnPostFork.IsBoundToObject(&Install.Installer));
	CHECK(FCoreDelegates::OnChildEndFramePostFork.IsBoundToObject(&Install.Installer));
	Install.Installer.Shutdown();
	CHECK_FALSE(IsBoundToFork(Install.Installer));
}

TEST_CASE("Fork - before a fork the drainer stops and every ended span drains; the parent then starts the drainer again", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider);
	FEpochSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	// Its start's drain is done, and the next waits on a flush timer: only the pre-fork drain drains what ends now.
	Drainer.TickOnce();
	Drainer.TickOnce();
	for (int32 Index = 0; Index < 3; ++Index)
	{
		StartSpan(OnlineTracingTestScope, "Fork.Ended", { .Parent = FSpanParent::Root() }).End();
	}
	FOwnedSpan Live = StartSpan(OnlineTracingTestScope, "Fork.Live", { .Parent = FSpanParent::Root() });
	REQUIRE(Live.IsRecording());

	FTracingInstallerTestAccess::PreFork(Install.Installer);
	CHECK_FALSE(Drainer.IsRunning());
	CHECK(Sink.NumReceived == 3);
	CHECK(Provider.GetNumPendingSpans() == 0);
	CHECK(Provider.GetNumLiveSpans() == 1);

	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Parent);
	CHECK(Drainer.IsRunning());
	CHECK(Install.Host.NumDrainerThreadsMade == 2);
	// The parent keeps its epoch, so its span in flight records as any other.
	Live.End();
	CHECK(Install.Pump() == 1);
	CHECK(Sink.NumReceived == 4);
	CHECK(Sink.LastEpoch == 0);
}

TEST_CASE("Fork - in a child, a span claimed before the fork is discarded unseen when it ends, and counted; one started after records", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.ForkedChildIndex = 3;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	FEpochSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);
	FOwnedSpan BeforeFork = StartSpan(OnlineTracingTestScope, "Fork.Before", { .Parent = FSpanParent::Root() });
	REQUIRE(BeforeFork.IsRecording());
	CHECK(Pool.GetProcessEpoch() == 0);

	FTracingInstallerTestAccess::PreFork(Install.Installer);
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	CHECK(Pool.GetProcessEpoch() == 1);

	BeforeFork.End();
	FOwnedSpan AfterFork = StartSpan(OnlineTracingTestScope, "Fork.After", { .Parent = FSpanParent::Root() });
	REQUIRE(AfterFork.IsRecording());
	AfterFork.End();
	CHECK(Install.Pump() == 1);
	CHECK(Sink.NumReceived == 1);
	CHECK(Sink.LastEpoch == 1);
	CHECK(Pool.GetNumDiscardedAfterFork() == 1);
	CHECK(Provider.GetNumPendingSpans() == 0);
	CHECK(Provider.GetNumLiveSpans() == 0);
}

TEST_CASE("Fork - a child's three volume caps start full through the provider's fork handler, each drained in the parent, with the clock stopped", "[OnlineTracing][Fork][Decision]")
{
	enum class EBucket : uint8
	{
		SampledRoots,
		RemoteSampledSpans,
		KeptRoots,
	};
	for (const EBucket Bucket : { EBucket::SampledRoots, EBucket::RemoteSampledSpans, EBucket::KeptRoots })
	{
		CAPTURE(static_cast<int32>(Bucket));
		// Never advanced, so no bucket refills on its own between the parent's takes and the child's.
		TestUtils::FSettableClock Clock;
		TestUtils::FFixedSampler Sampler(Bucket != EBucket::KeptRoots);
		TestUtils::FScopedPoolProvider Provider([&Clock, &Sampler](FTracingProviderConfig& Config)
		{
			Config.Clock = &Clock;
			Config.Sampler = &Sampler;
			Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
			Config.Boot.ErrorKeepRate = 1.0f;
			Config.Boot.MaxSampledRootsPerSecond = 1;
			Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
			Config.Boot.MaxKeptRootsPerSecond = 1;
		});
		const auto TakesToken = [&Provider, Bucket]()
		{
			if (Bucket == EBucket::KeptRoots)
			{
				const uint64 Before = Provider.Get().GetCounterTotals().Get(ETracingCounter::Kept);
				StartSpan(OnlineTracingTestScope, "Fork.KeptRoot", { .Parent = FSpanParent::Root() }).End();
				return Provider.Get().GetCounterTotals().Get(ETracingCounter::Kept) > Before;
			}
			if (Bucket == EBucket::SampledRoots)
			{
				return StartSpan(OnlineTracingTestScope, "Fork.SampledRoot", { .Parent = FSpanParent::Root() }).IsSampled();
			}
			const FSpanContext Remote = TestUtils::MakeContext(90, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
			return StartSpan(OnlineTracingTestScope, "Fork.RemoteChild", { .Parent = Remote }).IsSampled();
		};
		CHECK(TakesToken());
		CHECK_FALSE(TakesToken());
		// The provider's own fork handlers, as the installer runs them in the parent before the fork and in the child.
		FTracingProviderTestAccess::PrepareForFork(Provider.Get());
		FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 3);
		CHECK(TakesToken());
		CHECK_FALSE(TakesToken());
		Provider.Pump();
	}
}

TEST_CASE("Fork - a replay on another thread while the child's handler runs cannot put a child's failed root in the ring before the handler clears it", "[OnlineTracing][Fork][Replay][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	if (!UE_LOG_ACTIVE(LogOnlineTracing, Log))
	{
		SKIP("A replay writes nothing with the module's log below Log.");
	}
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Always;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ReplayBufferBytes = static_cast<int32>(FTracingReplayRing::GetBytesForEntries(Config.Boot, 32));
	});
	FTracingReplayRing* const Ring = FTracingProviderTestAccess::GetRing(Provider.Get());
	REQUIRE(Ring != nullptr);
	FTraceId ChildFailure;
	bool bHookRan = false;
	bool bReplayFinished = false;
	FTracingReplayResult Replay;
	// Between the child's new epoch and the ring's clear: a failed root of the child ends, and a replay on another
	// thread, for another trace, drains what is pending. The hook waits for that replay, bounded, either way.
	FTracingProviderTestAccess::SetForkChildHook(Provider.Get(), [&Provider, &ChildFailure, &bHookRan, &bReplayFinished, &Replay]()
	{
		bHookRan = true;
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Fork.ChildFailure", { .Parent = FSpanParent::Root() });
		ChildFailure = Root.GetContext().GetTraceId();
		UE_ONLINE_TRACE_SET_ERROR(Root, "fork_child_failed");
		Root.End();
		std::atomic<bool> bDone = false;
		TestUtils::FJoinedThread Worker([&Provider, &bDone, &Replay]()
		{
			FTracingReplayFilter Other;
			Other.TraceIds = { TestValues::MakeExampleTraceId() };
			Replay = Provider.Get().FlushFailureReplay(Other, 64 * 1024);
			bDone = true;
		});
		bReplayFinished = TestUtils::WaitUntil([&bDone]() { return bDone.load(); });
		Worker.Join();
	});
	ON_SCOPE_EXIT
	{
		FTracingProviderTestAccess::SetForkChildHook(Provider.Get(), nullptr);
	};
	FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1);
	REQUIRE(bHookRan);
	CHECK(bReplayFinished);
	CHECK_FALSE(Replay.bRefusedBusy);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::ReplayCalls) == 1);
	Provider.Pump();
	// The child's only failure is kept, protected, wherever the replay drained it.
	TArray<FRingEntryRef> Refs;
	Ring->CollectEntries(ERingSelection::Protected, { ChildFailure }, Refs);
	CHECK(Refs.Num() == 1);
}

TEST_CASE("Fork - a child's handler that cannot take the drain lock in time still starts its epoch and clears the ring, and logs it", "[OnlineTracing][Fork][Replay][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	/** Holds the drain in its first delivery until released, bounded well inside the worker's join. */
	struct FHoldingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			bEntered = true;
			// No time limit, so the lock is held however late the handlers run: the test's scope exit releases it on any
			// path.
			while (!bRelease.load())
			{
				FPlatformProcess::Sleep(0.001f);
			}
		}

		std::atomic<bool> bEntered = false;
		std::atomic<bool> bRelease = false;
	};

	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Always;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ReplayBufferBytes = static_cast<int32>(FTracingReplayRing::GetBytesForEntries(Config.Boot, 32));
	});
	FTracingReplayRing* const Ring = FTracingProviderTestAccess::GetRing(Provider.Get());
	REQUIRE(Ring != nullptr);
	FOwnedSpan ParentRoot = StartSpan(OnlineTracingTestScope, "Fork.ParentFailure", { .Parent = FSpanParent::Root() });
	const FTraceId ParentFailure = ParentRoot.GetContext().GetTraceId();
	UE_ONLINE_TRACE_SET_ERROR(ParentRoot, "fork_parent_failed");
	ParentRoot.End();
	Provider.Pump();
	TArray<FRingEntryRef> Refs;
	Ring->CollectEntries(ERingSelection::All, { ParentFailure }, Refs);
	REQUIRE(Refs.Num() == 1);

	FHoldingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	StartSpan(OnlineTracingTestScope, "Fork.Pending", { .Parent = FSpanParent::Root() }).End();
	TestUtils::FScopedWarningCapture Warnings(TEXT("[Provider][child_handler_without_drain_lock]"));
	{
		TestUtils::FJoinedThread Drain([&Provider]()
		{
			Provider.Pump();
		});
		ON_SCOPE_EXIT
		{
			Sink.bRelease = true;
			Drain.Join();
		};
		REQUIRE(TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); }));
		// The drain holds the drain lock in the sink: the handler waits its bound, then runs both steps without it.
		FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1);
		CHECK(Provider.GetPool().GetProcessEpoch() == 1);
		Refs.Reset();
		Ring->CollectEntries(ERingSelection::All, { ParentFailure }, Refs);
		CHECK(Refs.Num() == 0);
		// A fake fork's child waits as long, and keeps the epoch.
		FTracingProviderTestAccess::HandleForkedChild(Provider.Get(), /*ChildIndex*/ 1, ETracingForkedChild::ContinuesParent);
		CHECK(Provider.GetPool().GetProcessEpoch() == 1);
	}
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][child_handler_without_drain_lock]")) == 2);
}

TEST_CASE("Fork - a child that gets threads at the end of the fork's frame starts the drainer then; one that never does starts it at once", "[OnlineTracing][Fork]")
{
	for (const bool bThreadsAtEndOfFrame : { true, false })
	{
		CAPTURE(bThreadsAtEndOfFrame);
		TestUtils::FScopedTracingInstall Install;
		Install.Host.bThreadsAtChildEndOfFrame = bThreadsAtEndOfFrame;
		Install.StartupWithTestScope();
		FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Install.GetInstalledProvider());
		FTracingInstallerTestAccess::PreFork(Install.Installer);
		FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
		CHECK(Drainer.IsRunning() == !bThreadsAtEndOfFrame);
		FTracingInstallerTestAccess::ChildEndFramePostFork(Install.Installer);
		CHECK(Drainer.IsRunning());
		CHECK(Install.Host.NumDrainerThreadsMade == 2);
	}
}

TEST_CASE("Fork - two forks in a row give each child a new epoch, and the handlers do nothing once shut down", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	for (uint32 Fork = 1; Fork <= 2; ++Fork)
	{
		FTracingInstallerTestAccess::PreFork(Install.Installer);
		FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
		CHECK(Pool.GetProcessEpoch() == Fork);
	}
	Install.Installer.Shutdown();
	FTracingInstallerTestAccess::PreFork(Install.Installer);
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	FTracingInstallerTestAccess::ChildEndFramePostFork(Install.Installer);
	CHECK(Pool.GetProcessEpoch() == 2);
	CHECK_FALSE(FTracingProviderTestAccess::GetDrainer(Provider).IsRunning());
	CHECK(Install.Host.NumDrainerThreadsMade == 3);
}

TEST_CASE("Fork - a span that ends after the pre-fork drain and before the fork is drained by the parent only, never by the child", "[OnlineTracing][Fork]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	FEpochSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Pool, Sink);
	FOwnedSpan Late = StartSpan(OnlineTracingTestScope, "Fork.Late", { .Parent = FSpanParent::Root() });
	REQUIRE(Late.IsRecording());

	FTracingInstallerTestAccess::PreFork(Install.Installer);
	// Another thread, or a pre-fork handler bound earlier, ends it once the pre-fork drain has run: in the old epoch.
	Late.End();
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	Install.Pump();
	CHECK(Sink.NumReceived == 0);
	CHECK(Pool.GetNumDiscardedAfterFork() == 1);
	CHECK(Provider.GetNumPendingSpans() == 0);
}
TEST_CASE("Fork - the backlog's free discards spans claimed before the fork as the drain does, counted as discards, not backlog frees", "[OnlineTracing][Fork][Backlog]")
{
	/** Says no to every trace. */
	struct FNeverSampler final : ITracingSampler
	{
		virtual bool IsSampled(const FTraceId& TraceId) const override
		{
			return false;
		}
	};
	FNeverSampler Never;
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 8;
		Config.BacklogPercent = 25;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 0.0f;
	});
	FEpochSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// Recorded only and not kept, so a backlog would free them; claimed before the epoch moves, as in a child.
	TArray<FOwnedSpan> Spans;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		Spans.Add(StartSpan(OnlineTracingTestScope, "Fork.BacklogStale", { .Parent = FSpanParent::Root() }));
		REQUIRE(Spans.Last().IsRecording());
	}
	Provider.GetPool().BumpProcessEpoch();
	for (FOwnedSpan& Span : Spans)
	{
		Span.End();
	}
	Provider.Pump();
	CHECK(Sink.NumReceived == 0);
	CHECK(Provider.GetPool().GetNumDiscardedAfterFork() == 4);
	CHECK(Provider.GetPool().GetNumBacklogFreed() == 0);
}

TEST_CASE("Fork - a child's threads keep their counter blocks and a new thread claims past them; the child warns for itself, and its payload carries its process epoch", "[OnlineTracing][Fork][Counters][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.MaxLiveSpans = 1;
	Install.StartupWithTestScope();
	TestUtils::FScopedWarningCapture Warnings;
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FSpanPool& Pool = FTracingProviderTestAccess::GetPool(Provider);
	FTracingCounters& Counters = Pool.GetCounters();
	const uint8* const Blocks = static_cast<const uint8*>(Counters.GetBlocksAddress());
	// This thread, then two others, claim blocks in the parent.
	const uint8* const ParentBlock = reinterpret_cast<const uint8*>(&Counters.GetThreadBlock());
	for (int32 Index = 0; Index < 2; ++Index)
	{
		TestUtils::FJoinedThread Claimer([&Counters]() { Counters.GetThreadBlock(); });
		Claimer.Join();
	}
	const auto DropOne = []()
	{
		FOwnedSpan Held = StartSpan(OnlineTracingTestScope, "Fork.Held", { .Parent = FSpanParent::Root() });
		StartSpan(OnlineTracingTestScope, "Fork.Dropped", { .Parent = FSpanParent::Root() }).End();
	};
	DropOne();
	Install.Pump();
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[PoolFull]")) == 1);
	const uint32 ParentEpoch = Pool.GetProcessEpoch();

	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	// The forking thread keeps its block, and the child's next thread claims past the parent's three claims: a fake
	// fork runs the child's handlers with the parent's threads alive, so no block may go to two of them.
	CHECK(ParentBlock == Blocks);
	CHECK(reinterpret_cast<const uint8*>(&Counters.GetThreadBlock()) == ParentBlock);
	const uint8* ChildThreadBlock = nullptr;
	{
		TestUtils::FJoinedThread Claimer([&Counters, &ChildThreadBlock]() { ChildThreadBlock = reinterpret_cast<const uint8*>(&Counters.GetThreadBlock()); });
		Claimer.Join();
	}
	CHECK(ChildThreadBlock == Blocks + 3 * sizeof(FTracingCounterBlock));
	CHECK(Provider.GetCounterTotals().NumOverflowThreads == 0);
	// The child warns for itself; its cumulative counts start from its parent's.
	DropOne();
	Install.Pump();
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[PoolFull]")) == 2);
	CHECK(Provider.GetCounterTotals().Get(ETracingCounter::PoolFull) == 2);
	uint32 SeenEpoch = 0;
	const FDelegateHandle Handle = Provider.OnStats().AddLambda([&SeenEpoch](const FTracingStats& Stats) { SeenEpoch = Stats.ProcessEpoch; });
	FTracingProviderTestAccess::RequestStatsSummary(Provider, ETracingStatsReason::Deactivate, /*bWake*/ false);
	Install.Pump();
	Provider.OnStats().Remove(Handle);
	CHECK(SeenEpoch == Pool.GetProcessEpoch());
	CHECK(SeenEpoch != ParentEpoch);
}
} // UE::Online::Trace
