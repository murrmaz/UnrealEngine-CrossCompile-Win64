// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/CoreDelegates.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// The kill switch: read at install, read again when its section changes, and what spans do while it is off.

namespace UE::Online::Trace
{

namespace
{
	/** An install that enables the test scope, started. */
	struct FKillSwitchInstall
	{
		explicit FKillSwitchInstall(const bool bTracingEnabled = true)
		{
			Install.Host.bTracingEnabled = bTracingEnabled;
			Install.StartupWithTestScope();
		}

		FTracingProvider& GetProvider()
		{
			return Install.GetInstalledProvider();
		}

		void SetTracingEnabled(const bool bEnabled)
		{
			Install.SetTracingEnabled(bEnabled);
		}

		TestUtils::FScopedTracingInstall Install;
	};

	/** True when Span passed Parent through unchanged. */
	bool IsPassedThrough(const FOwnedSpan& Span, const FSpanContext& Parent)
	{
		return TestUtils::IsSameContext(Span.GetContext(), Parent);
	}
}

TEST_CASE("Kill switch - read at install: off, the provider is installed with every scope disabled and spans pass through", "[OnlineTracing][KillSwitch]")
{
	FKillSwitchInstall Installed(/*bTracingEnabled*/ false);
	FTracingProvider& Provider = Installed.GetProvider();
	CHECK(GetTraceProvider() == &Provider);
	CHECK_FALSE(Provider.IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	const FSpanContext Parent = TestUtils::MakeContext(20, ETraceFlags::Sampled);
	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Killed", { .Parent = Parent });
	CHECK(IsPassedThrough(Span, Parent));
	CHECK(Provider.GetNumDroppedSpans() == 0);
}

TEST_CASE("Kill switch - a change to its section turns it off, then on again; spans in flight still end", "[OnlineTracing][KillSwitch]")
{
	FKillSwitchInstall Installed;
	FTracingProvider& Provider = Installed.GetProvider();
	REQUIRE(Provider.IsTracingEnabled());
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	const FSpanContext Parent = TestUtils::MakeContext(21, ETraceFlags::Sampled);
	FOwnedSpan InFlight = StartSpan(OnlineTracingTestScope, "InFlight", { .Parent = Parent });
	const FSpanContext InFlightContext = InFlight.GetContext();
	REQUIRE(InFlight.IsRecording());
	REQUIRE(Provider.GetNumLiveSpans() == 1);

	Installed.SetTracingEnabled(false);
	CHECK_FALSE(Provider.IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	{
		const FOwnedSpan Killed = StartSpan(OnlineTracingTestScope, "Killed", { .Parent = Parent });
		CHECK(IsPassedThrough(Killed, Parent));
	}
	CHECK(TestUtils::IsSameContext(InFlight.GetContext(), InFlightContext));
	CHECK(InFlight.IsRecording());
	InFlight.End();
	CHECK(Provider.GetNumLiveSpans() == 0);
	CHECK(Provider.GetNumDroppedSpans() == 0);

	Installed.SetTracingEnabled(true);
	CHECK(Provider.IsTracingEnabled());
	CHECK(OnlineTracingTestScope.IsEnabled());
	const FOwnedSpan Resumed = StartSpan(OnlineTracingTestScope, "Resumed", { .Parent = Parent });
	CHECK_FALSE(IsPassedThrough(Resumed, Parent));
	CHECK(Resumed.IsRecording());
	CHECK(Provider.GetNumDroppedSpans() == 0);
}

TEST_CASE("Kill switch - changes to another file or another section leave it as it was", "[OnlineTracing][KillSwitch]")
{
	FKillSwitchInstall Installed;
	Installed.Install.Host.bTracingEnabled = false;
	FTracingInstallerTestAccess::ConfigSectionsChanged(Installed.Install.Installer, TEXT("OtherEngine.ini"), { TEXT("OnlineTracing") });
	CHECK(Installed.GetProvider().IsTracingEnabled());
	CHECK(OnlineTracingTestScope.IsEnabled());
	FTracingInstallerTestAccess::ConfigSectionsChanged(Installed.Install.Installer, Installed.Install.Host.LiveConfigFile, { TEXT("Core.Log"), TEXT("OnlineTracing.Other") });
	CHECK(Installed.GetProvider().IsTracingEnabled());
	CHECK(OnlineTracingTestScope.IsEnabled());
	FTracingInstallerTestAccess::ConfigSectionsChanged(Installed.Install.Installer, Installed.Install.Host.LiveConfigFile, { TEXT("Core.Log"), TEXT("OnlineTracing") });
	CHECK_FALSE(Installed.GetProvider().IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Kill switch - reaches spans through their scopes: one that starts before the refresh starts as before, with a new span id", "[OnlineTracing][KillSwitch]")
{
	FKillSwitchInstall Installed;
	FTracingProvider& Provider = Installed.GetProvider();
	Provider.SetTracingEnabled(false);
	CHECK_FALSE(Provider.ShouldEnableScope(OnlineTracingTestScope));
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	const FSpanContext Parent = TestUtils::MakeContext(22, ETraceFlags::Sampled);
	{
		TestUtils::FScopedWarningCapture Warnings;
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "BeforeRefresh", { .Parent = Parent });
		CHECK(Span.GetContext().GetTraceId() == Parent.GetTraceId());
		CHECK(Span.GetContext().GetSpanId() != Parent.GetSpanId());
		CHECK(Span.IsRecording());
		CHECK(Warnings.GetLines().Num() == 0);
	}
	CHECK(Provider.GetNumDroppedSpans() == 0);

	RefreshTraceScopes();
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	const FOwnedSpan Killed = StartSpan(OnlineTracingTestScope, "Killed", { .Parent = Parent });
	CHECK(IsPassedThrough(Killed, Parent));
	CHECK(Provider.GetNumDroppedSpans() == 0);
	CHECK(Provider.GetNumLiveSpans() == 0);
}

TEST_CASE("Kill switch - a change turns every scope off even when the provider's own switch was set off without a refresh", "[OnlineTracing][KillSwitch]")
{
	FKillSwitchInstall Installed;
	FTracingProvider& Provider = Installed.GetProvider();
	Provider.SetTracingEnabled(false);
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	Installed.SetTracingEnabled(false);
	CHECK_FALSE(Provider.IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Kill switch - a change made after the install read it but before it listened is not lost: it reads it again once listening", "[OnlineTracing][KillSwitch]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.TracingEnabledAfterFirstRead = false;
	TArray<bool> BoundAtRead;
	Install.Host.OnTracingEnabledRead = [&Install, &BoundAtRead]()
	{
		BoundAtRead.Add(FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Install.Installer));
	};
	Install.StartupWithTestScope();
	Install.Host.OnTracingEnabledRead.Reset();
	const FTracingProvider& Provider = Install.GetInstalledProvider();
	// The install's read, then the read once listening; each apply is followed by a read that confirms it.
	CHECK(Install.Host.NumTracingEnabledReads >= 2);
	// The first read that gave the change ran while the installer listened.
	REQUIRE(BoundAtRead.Num() >= 2);
	CHECK_FALSE(BoundAtRead[0]);
	CHECK(BoundAtRead[1]);
	CHECK_FALSE(Provider.IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Kill switch - a config read that re-enters the kill switch's apply, as a listener of the read could, does not deadlock", "[OnlineTracing][KillSwitch]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	int32 NumReentered = 0;
	bool bReadUnderApplyLock = false;
	Install.Host.OnTracingEnabledRead = [&Install, &NumReentered, &bReadUnderApplyLock]()
	{
		if (NumReentered++ == 0)
		{
			// Were the read under the apply lock again, re-entering would wait for this thread forever: fail instead.
			if (FTracingInstallerTestAccess::IsApplyLockHeld(Install.Installer))
			{
				bReadUnderApplyLock = true;
				return;
			}
			// The listener writes the section and broadcasts its change while the read is still in progress.
			Install.Host.bTracingEnabled = false;
			FTracingInstallerTestAccess::ConfigSectionsChanged(Install.Installer, Install.Host.LiveConfigFile, { TEXT("OnlineTracing") });
		}
	};
	FTracingInstallerTestAccess::ConfigSectionsChanged(Install.Installer, Install.Host.LiveConfigFile, { TEXT("OnlineTracing") });
	Install.Host.OnTracingEnabledRead = nullptr;
	REQUIRE_FALSE(bReadUnderApplyLock);
	CHECK(NumReentered >= 1);
	CHECK_FALSE(Install.GetInstalledProvider().IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Kill switch - never installs a provider the boot settings left out", "[OnlineTracing][KillSwitch]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.EnabledScopes.Add(TEXT("OnlineTracing.Test"));
	Install.Host.BootConfig.bEnabled = false;
	Install.Host.bTracingEnabled = false;
	Install.Startup();
	REQUIRE(Install.Installer.GetProvider() == nullptr);
	Install.Host.bTracingEnabled = true;
	FTracingInstallerTestAccess::ConfigSectionsChanged(Install.Installer, Install.Host.LiveConfigFile, { TEXT("OnlineTracing") });
	CHECK(Install.Installer.GetProvider() == nullptr);
	CHECK(GetTraceProvider() == nullptr);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(Install.Host.Registry.IsMade());
}

TEST_CASE("Kill switch - the installer listens for its section's changes while installed, and not after shutdown", "[OnlineTracing][KillSwitch]")
{
	FKillSwitchInstall Installed;
	CHECK(FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Installed.Install.Installer));
	Installed.Install.Installer.Shutdown();
	CHECK_FALSE(FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Installed.Install.Installer));
}

TEST_CASE("Kill switch - flipped while other threads start and end spans, each span passes through, records, or is dropped and counted", "[OnlineTracing][KillSwitch][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	FKillSwitchInstall Installed;
	FTracingProvider& Provider = Installed.GetProvider();
	const FSpanContext Parent = TestUtils::MakeContext(23, ETraceFlags::Sampled);

	constexpr int32 NumThreads = 4;
	constexpr int32 NumFlips = 100;
	std::atomic<bool> bStop = false;
	std::atomic<int32> NumStarted = 0;
	std::atomic<int32> NumPassedThrough = 0;
	std::atomic<int32> NumRecorded = 0;
	std::atomic<int32> NumDropped = 0;
	std::atomic<int32> NumWrong = 0;
	TestUtils::FStartBarrier Barrier(NumThreads + 1);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 ThreadIndex = 0; ThreadIndex < NumThreads; ++ThreadIndex)
		{
			Threads.Emplace([&Barrier, &bStop, &Parent, &NumStarted, &NumPassedThrough, &NumRecorded, &NumDropped, &NumWrong]()
			{
				Barrier.Arrive();
				// Until the controller is done, which its time limit bounds.
				while (!bStop.load())
				{
					FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Flipped", { .Parent = Parent });
					const FSpanContext& Context = Span.GetContext();
					const bool bNewSpan = Context.GetTraceId() == Parent.GetTraceId() && Context.GetSpanId() != Parent.GetSpanId() && Context.IsSampled();
					if (TestUtils::IsSameContext(Context, Parent))
					{
						NumPassedThrough.fetch_add(1);
					}
					else if (bNewSpan && Span.IsRecording())
					{
						NumRecorded.fetch_add(1);
					}
					else if (bNewSpan)
					{
						NumDropped.fetch_add(1);
					}
					else
					{
						NumWrong.fetch_add(1);
					}
					Span.End();
					NumStarted.fetch_add(1);
				}
			});
		}
		Barrier.Arrive();

		// Each flip waits, within the time limit, until the threads together start a few more spans under it, so both
		// outcomes are seen.
		// On a joined thread, so a flip that blocks fails the bounded join instead of hanging the run.
		int32 Flip = 0;
		// Taken before the thread starts, so the flips give up no later than the join below.
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		TestUtils::FJoinedThread Flipper([&Installed, &NumStarted, &Flip, GiveUpAt]()
		{
			for (; Flip < NumFlips && FPlatformTime::Seconds() < GiveUpAt; ++Flip)
			{
				Installed.SetTracingEnabled(Flip % 2 == 1);
				const int32 StartedBefore = NumStarted.load();
				while (NumStarted.load() < StartedBefore + 4 * NumThreads && FPlatformTime::Seconds() < GiveUpAt)
				{
					FPlatformProcess::Yield();
				}
			}
		});
		Flipper.Join();
		CHECK(Flip == NumFlips);
		bStop = true;
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	CHECK(NumWrong.load() == 0);
	CHECK(NumPassedThrough.load() > 0);
	CHECK(NumRecorded.load() + NumDropped.load() > 0);
	CHECK(Provider.GetNumDroppedSpans() == static_cast<uint64>(NumDropped.load()));
	CHECK(NumPassedThrough.load() + NumRecorded.load() + NumDropped.load() == NumStarted.load());
	CHECK(Provider.GetNumLiveSpans() == 0);

	// With every thread gone, turning the switch off, whatever the last flip left, disables the scope for the next
	// span.
	Installed.SetTracingEnabled(false);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	const FOwnedSpan After = StartSpan(OnlineTracingTestScope, "After", { .Parent = Parent });
	CHECK(IsPassedThrough(After, Parent));
}

TEST_CASE("Kill switch - a section change on another thread while shutdown runs leaves every scope disabled, and one after shutdown changes nothing", "[OnlineTracing][KillSwitch][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	FKillSwitchInstall Installed;
	FTracingProvider& Provider = Installed.GetProvider();
	FTracingInstaller& Installer = Installed.Install.Installer;
	TestUtils::FTestInstallHost& Host = Installed.Install.Host;
	std::atomic<bool> bStop = false;
	std::atomic<int32> NumChanges = 0;
	TestUtils::FStartBarrier Barrier(2);
	{
		TestUtils::FJoinedThread Changer([&Barrier, &bStop, &NumChanges, &Installer, &Host]()
		{
			Barrier.Arrive();
			const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
			for (int32 Index = 0; !bStop.load() && FPlatformTime::Seconds() < GiveUpAt; ++Index)
			{
				Host.bTracingEnabled = Index % 2 == 1;
				FTracingInstallerTestAccess::ConfigSectionsChanged(Installer, Host.LiveConfigFile, { TEXT("OnlineTracing") });
				NumChanges.fetch_add(1);
			}
		});
		Barrier.Arrive();
		// Let the changes start before shutting down.
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		while (NumChanges.load() < 10 && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		Installer.Shutdown();
		bStop = true;
		Changer.Join();
	}
	REQUIRE(Barrier.AllArrived());
	CHECK(Provider.IsShutDown());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());

	const bool bSwitchAfterShutdown = Provider.IsTracingEnabled();
	Host.bTracingEnabled = !bSwitchAfterShutdown;
	FTracingInstallerTestAccess::ConfigSectionsChanged(Installer, Host.LiveConfigFile, { TEXT("OnlineTracing") });
	CHECK(Provider.IsTracingEnabled() == bSwitchAfterShutdown);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Kill switch - a section change that turns tracing on, read before shutdown and applied after it, leaves every scope disabled", "[OnlineTracing][KillSwitch][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	// Declared before the install, so its hook never outlives them when a failed check unwinds the test.
	std::atomic<bool> bInRead = false;
	std::atomic<bool> bShutDown = false;
	std::atomic<bool> bReadReleased = false;
	const auto WaitFor = [](const std::atomic<bool>& Flag)
	{
		const double GiveUpAt = FPlatformTime::Seconds() + TestUtils::MaxWait.GetTotalSeconds();
		while (!Flag.load() && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		return Flag.load();
	};
	FKillSwitchInstall Installed(/*bTracingEnabled*/ false);
	FTracingProvider& Provider = Installed.GetProvider();
	FTracingInstaller& Installer = Installed.Install.Installer;
	TestUtils::FTestInstallHost& Host = Installed.Install.Host;
	REQUIRE_FALSE(OnlineTracingTestScope.IsEnabled());
	const uint32 MainThreadId = FPlatformTLS::GetCurrentThreadId();
	Host.OnTracingEnabledRead = [&bInRead, &bShutDown, &bReadReleased, &WaitFor, MainThreadId]()
	{
		if (FPlatformTLS::GetCurrentThreadId() != MainThreadId && !bInRead.exchange(true))
		{
			bReadReleased = WaitFor(bShutDown);
		}
	};
	{
		// Called directly rather than through the delegate Shutdown removes, so Shutdown does not wait for it.
		TestUtils::FJoinedThread Changer([&Installer, &Host]()
		{
			Host.bTracingEnabled = true;
			FTracingInstallerTestAccess::ConfigSectionsChanged(Installer, Host.LiveConfigFile, { TEXT("OnlineTracing") });
		});
		REQUIRE(WaitFor(bInRead));
		Installer.Shutdown();
		// Released only now, so no step of Shutdown can disable the scope after the change applies.
		bShutDown = true;
		Changer.Join();
	}
	Host.OnTracingEnabledRead.Reset();
	CHECK(bReadReleased.load());
	CHECK(Provider.IsShutDown());
	// The change applied after shutdown, and the scope stayed disabled.
	CHECK(Provider.IsTracingEnabled());
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

} // UE::Online::Trace
