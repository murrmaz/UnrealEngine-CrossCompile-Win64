// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "CoreTypes.h"
#include "Misc/FeedbackContext.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/ScopeExit.h"
#include "Algo/Count.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingSampling.h"
#include "Misc/StringOutputDevice.h"
#include "Async/ManualResetEvent.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/MonotonicTime.h"
#include "Templates/Function.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingReplay.h"
#include "Online/Trace/TracingStats.h"
#include "Online/Trace/TracingVisibility.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <atomic>

// The stats delegate: held slots and the window's peak, the histogram, the window on the injected clock, the summaries
// and the state fingerprint.

namespace UE::Online::Trace
{

namespace
{
	/** Whether the payload has a field that says it closes the window: every payload does, so it has none. */
	template <typename StatsType>
	constexpr bool HasClosesWindowField = requires(StatsType& Stats) { Stats.bClosesWindow; };
	static_assert(!HasClosesWindowField<FTracingStats>, "Every payload closes the window; the Window reason bit says whether the interval elapsed.");
}
namespace
{
	/** What a listener saw of one publication: copied, since the payload's arrays are the drain's. */
	struct FSeenStats
	{
		FTracingStats Stats;
		TArray<FTracingScopeCounts> Scopes;
		bool bSuppressed = false;
		bool bChildRecorded = true;
	};

	/** Keeps every publication of OnStats while it lives; unbinds itself. */
	class FStatsListener
	{
	public:
		explicit FStatsListener(FTracingProvider& InProvider)
			: Provider(InProvider)
		{
			Handle = Provider.OnStats().AddLambda([this](const FTracingStats& Stats)
			{
				FSeenStats& Seen = Received.AddDefaulted_GetRef();
				Seen.Stats = Stats;
				Seen.Scopes = TArray<FTracingScopeCounts>(Stats.Scopes);
				Seen.Stats.Scopes = {};
				Seen.bSuppressed = IsTracingSuppressedOnThisThread();
				FOwnedSpan Started = StartSpan(OnlineTracingTestScope, "Stats.FromListener", { .Parent = FSpanParent::Root() });
				Seen.bChildRecorded = Started.IsRecording();
			});
		}

		~FStatsListener()
		{
			Provider.OnStats().Remove(Handle);
		}

		FTracingProvider& Provider;
		FDelegateHandle Handle;
		TArray<FSeenStats> Received;
	};

	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(StatsFirst, Int64, "stats.first", None);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(StatsSecond, Int64, "stats.second", None);

	FOwnedSpan StartStatsRoot(const FSpanName Name = "Stats.Root")
	{
		return StartSpan(OnlineTracingTestScope, Name, { .Parent = FSpanParent::Root() });
	}
}

TEST_CASE("Stats - a window closes at the first drain at or after its end on the injected clock, with the held slots and the window's peak", "[OnlineTracing][Stats]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.StatsInterval = FTimespan::FromSeconds(10);
	});
	FStatsListener Listener(Provider.Get());
	const int64 OpenedAt = Clock.GetUnixNanoseconds();
	TArray<FOwnedSpan> Live;
	for (int32 Index = 0; Index < 3; ++Index)
	{
		Live.Add(StartStatsRoot());
	}
	// Ended before the first drain, which frees them: the peak counts what a drain held at its detach.
	for (FOwnedSpan& Span : Live)
	{
		Span.End();
	}
	Clock.AdvanceSeconds(4);
	Provider.Pump();
	CHECK(Listener.Received.IsEmpty());
	Clock.AdvanceSeconds(5);
	Provider.Pump();
	// An idle process publishes nothing: the end passes with no drain.
	Clock.AdvanceSeconds(3);
	CHECK(Listener.Received.IsEmpty());
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	// A copy: a later publication may grow Received and move what a reference would point at.
	const FTracingStats Stats = Listener.Received[0].Stats;
	CHECK(Stats.HasReason(ETracingStatsReason::Window));
	CHECK(Stats.WindowStartUnixNanoseconds == OpenedAt);
	CHECK(Stats.WindowEndUnixNanoseconds == Clock.GetUnixNanoseconds());
	CHECK(Stats.HeldSlots == 0);
	CHECK(Stats.WindowPeakHeldSlots == 3);
	CHECK(Stats.MaxLiveSpans == 16);
	CHECK(Stats.Counters.Get(ETracingCounter::Recorded) == 3);
	CHECK(Stats.Counters.Get(ETracingDrainCounter::FreedNoSink) == 3);
	CHECK(Stats.PeakHistogram[static_cast<int32>(ETracingPeakBucket::Under25Percent)] == 1);
	CHECK(Stats.Fingerprint == Provider.Get().GetFingerprint());
	CHECK(Stats.Registry.Partitions[static_cast<int32>(ETraceNamePartition::ScopeName)].NumEntries >= 1);
	const FTracingScopeCounts* const Scope = Listener.Received[0].Scopes.FindByPredicate([](const FTracingScopeCounts& Each) { return Each.Scope == ANSITEXTVIEW("OnlineTracing.Test"); });
	REQUIRE(Scope != nullptr);
	CHECK(Scope->Started == 3);
	CHECK(Scope->Recorded == 3);
	CHECK(Scope->Sampled == 3);

	// The next window starts where this one closed.
	Clock.AdvanceSeconds(10);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 2);
	CHECK(Listener.Received[1].Stats.WindowStartUnixNanoseconds == Stats.WindowEndUnixNanoseconds);
	CHECK(Listener.Received[1].Stats.WindowPeakHeldSlots == 0);
}

TEST_CASE("Stats - a window closed while the wall clock cannot be read publishes no times, and the next window starts where it closed", "[OnlineTracing][Stats]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.StatsInterval = FTimespan::FromSeconds(10);
	});
	FStatsListener Listener(Provider.Get());
	Provider.Pump();
	Clock.AdvanceSeconds(10);
	Clock.bWallFails = true;
	const int64 ClosedAt = 1700000000000000000ll + static_cast<int64>(Clock.Cycles.load()) * 1000;
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.WindowStartUnixNanoseconds == 0);
	CHECK(Listener.Received[0].Stats.WindowEndUnixNanoseconds == 0);
	Clock.bWallFails = false;
	Clock.AdvanceSeconds(10);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 2);
	CHECK(Listener.Received[1].Stats.WindowStartUnixNanoseconds == ClosedAt);
	CHECK(Listener.Received[1].Stats.WindowEndUnixNanoseconds == Clock.GetUnixNanoseconds());
}
TEST_CASE("Stats - an output device that starts a span from the drain's first_drop line records nothing, as code the drain calls never does", "[OnlineTracing][Stats]")
{
	// Warnings reach GWarn here, as the test runner sets it, so the device stands in for it and passes every line on.
	struct FSpanStartingDevice final : FFeedbackContext
	{
		explicit FSpanStartingDevice(FFeedbackContext* const InPrevious)
			: Previous(InPrevious)
		{
		}

		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			Note(FStringView(Text));
			if (Previous)
			{
				Previous->Serialize(Text, Verbosity, Category);
			}
		}

		virtual void SerializeRecord(const UE::FLogRecord& Record) override
		{
			TUtf8StringBuilder<256> Text;
			Record.FormatMessageTo(Text);
			Note(FString(Text.ToView()));
			if (Previous)
			{
				Previous->SerializeRecord(Record);
			}
		}

		void Note(const FStringView Text)
		{
			if (Text.Contains(TEXT("first_drop")))
			{
				++NumStarted;
				StartSpan(OnlineTracingTestScope, "Stats.FromLogLine", { .Parent = FSpanParent::Root() }).End();
			}
		}

		FFeedbackContext* const Previous;
		int32 NumStarted = 0;
	};
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 1);
	FFeedbackContext* const Previous = GWarn;
	FSpanStartingDevice Device(Previous);
	GWarn = &Device;
	ON_SCOPE_EXIT
	{
		GWarn = Previous;
	};
	{
		FOwnedSpan Held = StartStatsRoot("Stats.Held");
		StartStatsRoot().End();
		Provider.Pump();
	}
	GLog->Flush();
	REQUIRE(Device.NumStarted == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingCounter::Suppressed) == 1);
	Provider.Pump();
}
TEST_CASE("Stats - the histogram counts closed windows by their peak share of the pool, and any full-pool drop as full", "[OnlineTracing][Stats]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Boot.MaxLiveSpans = 4;
		Config.StatsInterval = FTimespan::FromSeconds(1);
	});
	FStatsListener Listener(Provider.Get());
	// Peaks of 0, 1, 2, 3 and 4 slots, then one with a drop.
	for (int32 Peak = 0; Peak <= 5; ++Peak)
	{
		CAPTURE(Peak);
		TArray<FOwnedSpan> Live;
		for (int32 Index = 0; Index < Peak; ++Index)
		{
			Live.Add(StartStatsRoot());
		}
		Provider.Pump();
		for (FOwnedSpan& Span : Live)
		{
			Span.End();
		}
		Live.Empty();
		Provider.Pump();
		Clock.AdvanceSeconds(1);
		Provider.Pump();
	}
	REQUIRE(Listener.Received.Num() == 6);
	const uint64 (&Histogram)[NumTracingPeakBuckets] = Listener.Received.Last().Stats.PeakHistogram;
	CHECK(Histogram[static_cast<int32>(ETracingPeakBucket::Under25Percent)] == 1);
	CHECK(Histogram[static_cast<int32>(ETracingPeakBucket::Under50Percent)] == 1);
	CHECK(Histogram[static_cast<int32>(ETracingPeakBucket::Under75Percent)] == 1);
	CHECK(Histogram[static_cast<int32>(ETracingPeakBucket::UpTo100Percent)] == 2);
	CHECK(Histogram[static_cast<int32>(ETracingPeakBucket::Full)] == 1);
	CHECK(Listener.Received[4].Stats.WindowPeakHeldSlots == 4);
}

TEST_CASE("Stats - listeners run with tracing suppressed, so a span they start records nothing", "[OnlineTracing][Stats]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.StatsInterval = FTimespan::FromSeconds(1);
	});
	FStatsListener Listener(Provider.Get());
	StartStatsRoot().End();
	Clock.AdvanceSeconds(1);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].bSuppressed);
	CHECK_FALSE(Listener.Received[0].bChildRecorded);
	CHECK_FALSE(IsTracingSuppressedOnThisThread());
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingCounter::Suppressed) == 1);
}

TEST_CASE("Stats - with an interval of 0 no window closes, but a summary still publishes", "[OnlineTracing][Stats]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.StatsInterval = FTimespan::Zero();
	});
	FStatsListener Listener(Provider.Get());
	StartStatsRoot().End();
	Clock.AdvanceSeconds(3600);
	Provider.Pump();
	CHECK(Listener.Received.IsEmpty());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.HasReason(ETracingStatsReason::ConfigChange));
	CHECK(Listener.Received[0].Stats.Counters.Get(ETracingCounter::Recorded) == 1);
}
TEST_CASE("Stats - a config change, a deactivate and shutdown each publish one summary from the drainer's next cycle, closing the window", "[OnlineTracing][Stats][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider);
	REQUIRE(Drainer.IsRunning());
	FStatsListener Listener(Provider);
	StartStatsRoot().End();

	// A handler only stores the reason and wakes the drainer: nothing publishes until it runs. Only a change asks.
	Install.SetTracingEnabled(false);
	CHECK(Listener.Received.IsEmpty());
	Drainer.TickOnce();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.HasReason(ETracingStatsReason::ConfigChange));
	CHECK(Listener.Received[0].Stats.Counters.Get(ETracingCounter::Recorded) == 1);

	FTracingInstallerTestAccess::WillDeactivate(Install.Installer);
	CHECK(Listener.Received.Num() == 1);
	Drainer.TickOnce();
	REQUIRE(Listener.Received.Num() == 2);
	CHECK(Listener.Received[1].Stats.HasReason(ETracingStatsReason::Deactivate));
	CHECK(Listener.Received[1].Stats.WindowStartUnixNanoseconds == Listener.Received[0].Stats.WindowEndUnixNanoseconds);

	Install.Installer.Shutdown();
	REQUIRE(Listener.Received.Num() == 3);
	CHECK(Listener.Received[2].Stats.HasReason(ETracingStatsReason::Shutdown));
	uint64 NumClosed = 0;
	for (const uint64 Count : Listener.Received[2].Stats.PeakHistogram)
	{
		NumClosed += Count;
	}
	CHECK(NumClosed == 3);
}

TEST_CASE("Stats - kill-switch changes from two threads leave the fingerprint describing the final state", "[OnlineTracing][Stats][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedPoolProvider Provider;
	FTracingProvider& Tracing = Provider.Get();
	for (int32 Round = 0; Round < 200; ++Round)
	{
		CAPTURE(Round);
		TestUtils::FStartBarrier Barrier(2);
		const auto Toggle = [&Tracing, &Barrier](const bool bFirst)
		{
			Barrier.Arrive();
			for (int32 Index = 0; Index < 64; ++Index)
			{
				Tracing.SetTracingEnabled(((Index & 1) == 0) == bFirst);
			}
		};
		TestUtils::FJoinedThread A([&Toggle]() { Toggle(true); });
		TestUtils::FJoinedThread B([&Toggle]() { Toggle(false); });
		A.Join();
		B.Join();
		REQUIRE(Barrier.AllArrived());
		REQUIRE(Tracing.GetFingerprint() == ComputeTracingFingerprint(Tracing.GetBootConfig(), Tracing.IsTracingEnabled() ? ETracingSwitch::On : ETracingSwitch::Off, ETracingSwitch::Off));
	}
	Tracing.SetTracingEnabled(true);
}

TEST_CASE("Stats - a deactivate after shutdown publishes nothing", "[OnlineTracing][Stats][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	Install.Installer.Shutdown();
	FStatsListener Listener(Provider);
	FTracingInstallerTestAccess::WillDeactivate(Install.Installer);
	Install.Pump();
	CHECK(Listener.Received.IsEmpty());
}

TEST_CASE("Stats - a due window and summaries on one drain give one payload that answers every reason", "[OnlineTracing][Stats]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.StatsInterval = FTimespan::FromSeconds(10);
	});
	FStatsListener Listener(Provider.Get());
	Clock.AdvanceSeconds(11);
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::Deactivate, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	const FTracingStats Both = Listener.Received[0].Stats;
	CHECK(Both.HasReason(ETracingStatsReason::Window));
	CHECK(Both.HasReason(ETracingStatsReason::ConfigChange));
	CHECK(Both.HasReason(ETracingStatsReason::Deactivate));
	CHECK_FALSE(Both.HasReason(ETracingStatsReason::Shutdown));
	// A summary before the next window is due answers its reason only, and still closes the open window.
	Clock.AdvanceSeconds(1);
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::Shutdown, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 2);
	CHECK(Listener.Received[1].Stats.ReasonBits == 1u << static_cast<uint32>(ETracingStatsReason::Shutdown));
	CHECK(Listener.Received[1].Stats.WindowStartUnixNanoseconds == Both.WindowEndUnixNanoseconds);
}

TEST_CASE("Stats - the payload carries schema readiness and the schema URL", "[OnlineTracing][Stats][Redaction]")
{
	TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [](FTracingProviderConfig&) {});
	FStatsListener Listener(Provider.Get());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK_FALSE(Listener.Received[0].Stats.bSchemaReady);
	CHECK(Listener.Received[0].Stats.SchemaUrl.IsEmpty());
	// No span started, so no scope has a count and none is listed.
	CHECK(Listener.Received[0].Scopes.IsEmpty());
	FTracingSchema Schema;
	Schema.SchemaUrl = TEXT("https://schemas.example.invalid/onlinetracing/3.0.0");
	REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), Schema));
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 2);
	CHECK(Listener.Received[1].Stats.bSchemaReady);
	CHECK(FString(Listener.Received[1].Stats.SchemaUrl) == Schema.SchemaUrl);
}

TEST_CASE("Stats - a config write that changes nothing publishes nothing; a change publishes one summary", "[OnlineTracing][Stats][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingDrainer& Drainer = FTracingProviderTestAccess::GetDrainer(Provider);
	FStatsListener Listener(Provider);
	Install.SetTracingEnabled(true);
	Drainer.TickOnce();
	CHECK(Listener.Received.IsEmpty());
	Install.SetTracingEnabled(false);
	Drainer.TickOnce();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.HasReason(ETracingStatsReason::ConfigChange));
	Install.SetTracingEnabled(true);
}

TEST_CASE("Counters - dropped attributes and events are counted at the drain and each warned once", "[OnlineTracing][Stats][Counters]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxAttributesPerSpan = 1;
		Config.Boot.MaxAttributesPerEvent = 1;
		Config.Boot.MaxEventsPerSpan = 1;
	});
	TestUtils::FScopedWarningCapture Warnings;
	const auto EndOne = []()
	{
		FOwnedSpan Span = StartStatsRoot("Stats.Dropping");
		UE_ONLINE_TRACE_SET_ATTR(Span, StatsFirst, 1);
		UE_ONLINE_TRACE_SET_ATTR(Span, StatsSecond, 2);
		UE_ONLINE_TRACE_ADD_EVENT(Span, "stats.first");
		UE_ONLINE_TRACE_ADD_EVENT(Span, "stats.second");
	};
	EndOne();
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::DroppedAttributes) == 1);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::DroppedEvents) == 1);
	EndOne();
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::DroppedAttributes) == 2);
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingDrainCounter::DroppedEvents) == 2);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[DroppedAttributes]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Visibility][first_drop] Cause=[DroppedEvents]")) == 1);
}
TEST_CASE("Stats - the state fingerprint hashes the boot settings, the kill switch and propagation, and changes with them", "[OnlineTracing][Stats]")
{
	uint64 First = 0;
	{
		TestUtils::FScopedPoolProvider Provider;
		First = Provider.Get().GetFingerprint();
		CHECK(First != 0);
		Provider.Get().SetTracingEnabled(false);
		const uint64 Off = Provider.Get().GetFingerprint();
		CHECK(Off != First);
		Provider.Get().SetTracingEnabled(true);
		CHECK(Provider.Get().GetFingerprint() == First);
	}
	{
		TestUtils::FScopedPoolProvider Same;
		CHECK(Same.Get().GetFingerprint() == First);
	}
	{
		TestUtils::FScopedPoolProvider Other(8);
		CHECK(Other.Get().GetFingerprint() != First);
	}
	// A provider's propagation is always off, so only the hash itself can show it.
	const FTracingBootConfig Boot;
	CHECK(ComputeTracingFingerprint(Boot, ETracingSwitch::On, ETracingSwitch::On) != ComputeTracingFingerprint(Boot, ETracingSwitch::On, ETracingSwitch::Off));
}

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(StatsNote, "stats.note", None, Identifier, 4096);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(StatsCapped, "stats.capped", None, Identifier, 4);

	/** One cause: how a provider is made for it, and what causes it twice. */
	struct FDropCase
	{
		const TCHAR* Cause;
		TFunction<void(FTracingProviderConfig&)> Configure;
		TFunction<void(TestUtils::FScopedPoolProvider&, TArray<FOwnedSpan>&)> CauseTwice;
	};

	/** Keeps the lines logged to GLog that contain a text, at any verbosity, while it lives. */
	class FScopedLogLines final : public FOutputDevice
	{
	public:
		explicit FScopedLogLines(const TCHAR* const InContaining)
			: Containing(InContaining)
		{
			GLog->AddOutputDevice(this);
		}

		virtual ~FScopedLogLines() override
		{
			GLog->RemoveOutputDevice(this);
		}

		virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
		{
			if (FStringView(Text).Contains(Containing, ESearchCase::CaseSensitive))
			{
				Lines.Add(Text);
			}
		}

		const TCHAR* Containing;
		TArray<FString> Lines;
	};
}

TEST_CASE("Stats - each warned cause gets one first-drop line per provider from the drain, with its count, and no more", "[OnlineTracing][Stats][Counters]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FFixedSampler Never(false);
	const FSpanContext Trusted = TestUtils::MakeContext(61, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const auto HoldOne = [](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
	{
		if (Held.IsEmpty())
		{
			Held.Add(StartStatsRoot("Stats.Held"));
			Provider.Pump();
		}
	};
	const FDropCase Cases[] = {
		{ TEXT("PoolFull"), [](FTracingProviderConfig& Config) { Config.Boot.MaxLiveSpans = 1; },
			[](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
			{
				if (Held.IsEmpty())
				{
					Held.Add(StartStatsRoot("Stats.Held"));
				}
				StartStatsRoot().End();
				StartStatsRoot().End();
			} },
		{ TEXT("SampledRootsCap"), [&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; Config.Boot.MaxSampledRootsPerSecond = 1; },
			[](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
			{
				for (int32 Index = 0; Index < (Held.IsEmpty() ? 3 : 2); ++Index)
				{
					StartStatsRoot().End();
				}
				Held.Add(FOwnedSpan());
			} },
		{ TEXT("RemoteSampledCap"), [&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; Config.Boot.MaxRemoteSampledSpansPerSecond = 1; },
			[&Trusted](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
			{
				for (int32 Index = 0; Index < (Held.IsEmpty() ? 3 : 2); ++Index)
				{
					StartSpan(OnlineTracingTestScope, "Stats.Remote", { .Parent = Trusted }).End();
				}
				Held.Add(FOwnedSpan());
			} },
		{ TEXT("Quota"), [](FTracingProviderConfig& Config) { Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 1 } }; },
			[&HoldOne](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
			{
				HoldOne(Provider, Held);
				StartStatsRoot().End();
				StartStatsRoot().End();
			} },
		{ TEXT("Reserve"), [](FTracingProviderConfig& Config) { Config.Boot.MaxLiveSpans = 2; Config.FailureWatchReserve = 1; },
			[&HoldOne](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
			{
				HoldOne(Provider, Held);
				StartStatsRoot().End();
				StartStatsRoot().End();
			} },
		{ TEXT("BacklogFreed"), [&Never](FTracingProviderConfig& Config)
			{
				Config.Boot.MaxLiveSpans = 4;
				Config.BacklogPercent = 25;
				Config.Sampler = &Never;
				Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
				Config.Boot.ErrorKeepRate = 0.0f;
			},
			[](TestUtils::FScopedPoolProvider& Provider, TArray<FOwnedSpan>& Held)
			{
				for (int32 Index = 0; Index < 3; ++Index)
				{
					StartStatsRoot().End();
				}
			} },
	};
	for (const FDropCase& Case : Cases)
	{
		for (int32 Round = 0; Round < 2; ++Round)
		{
			CAPTURE(Case.Cause, Round);
			TestUtils::FScopedPoolProvider Provider(Case.Configure);
			TestUtils::FScopedWarningCapture Warnings;
			TArray<FOwnedSpan> Held;
			Case.CauseTwice(Provider, Held);
			// The producer logs nothing: only the drain does.
			CHECK(Warnings.GetLines().IsEmpty());
			Provider.Pump();
			CHECK(Warnings.CountLinesWith(FString::Printf(TEXT("[Visibility][first_drop] Cause=[%s], Count=[2]"), Case.Cause)) == 1);
			Case.CauseTwice(Provider, Held);
			Provider.Pump();
			CHECK(Warnings.CountLinesWith(FString::Printf(TEXT("[Visibility][first_drop] Cause=[%s]"), Case.Cause)) == 1);
			CHECK(Warnings.GetLines().Num() == 1);
			for (FOwnedSpan& Span : Held)
			{
				Span.End();
			}
		}
	}
}

TEST_CASE("Stats - a value cut by its key's cap or the span's room is counted, never warned as a drop", "[OnlineTracing][Stats][Counters]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { Config.Boot.MaxValueBytesPerSpan = 8; });
	TestUtils::FScopedWarningCapture Warnings;
	{
		FOwnedSpan Span = StartStatsRoot();
		UE_ONLINE_TRACE_SET_ATTR(Span, StatsCapped, "longer than four");
		UE_ONLINE_TRACE_SET_ATTR(Span, StatsNote, "longer than two");
	}
	Provider.Pump();
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::ByteCapCut) == 1);
	CHECK(Totals.Get(ETracingCounter::SpanRoomCut) == 1);
	CHECK(Warnings.GetLines().IsEmpty());
}

TEST_CASE("Stats - expected outcomes are counted and never logged: not sampled, a parent not recording, suppression, refused keeps and fork discards", "[OnlineTracing][Stats][Counters]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.OtherTest") };
		Config.EnabledScopes.Add(TEXT("OnlineTracing.OtherTest"));
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = 0;
	});
	TestUtils::FScopedWarningCapture Warnings;
	{
		FOwnedSpan NotSampled = StartStatsRoot();
		FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Stats.Child", { .Parent = NotSampled });
		FTracingSuppressionScope Suppressed;
		StartStatsRoot("Stats.Suppressed").End();
	}
	FOwnedSpan BeforeFork = StartSpan(OnlineTracingOtherTestScope, "Stats.Refused", { .Parent = FSpanParent::Root() });
	REQUIRE(BeforeFork.IsRecording());
	Provider.GetPool().BumpProcessEpoch();
	BeforeFork.End();
	Provider.Pump();
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::NotSampled) == 1);
	CHECK(Totals.Get(ETracingCounter::ParentNotRecording) == 1);
	CHECK(Totals.Get(ETracingCounter::Suppressed) == 1);
	CHECK(Totals.Get(ETracingCounter::KeepRefused) == 1);
	CHECK(Totals.Get(ETracingDrainCounter::ForkDiscarded) == 1);
	CHECK(Warnings.GetLines().IsEmpty());
}

TEST_CASE("Install - the shutdown line reports every cause and the drain's counts", "[OnlineTracing][Install][Counters]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.MaxLiveSpans = 1;
	Install.StartupWithTestScope();
	{
		FOwnedSpan Held = StartStatsRoot("Stats.Held");
		REQUIRE(Held.IsRecording());
		StartStatsRoot("Stats.Dropped").End();
	}
	FScopedLogLines Lines(TEXT("[Installer][shut_down]"));
	// Lines logged before, which the log may still hold buffered, are not this shutdown's.
	GLog->Flush();
	Lines.Lines.Empty();
	Install.Installer.Shutdown();
	GLog->Flush();
	REQUIRE(Lines.Lines.Num() == 1);
	const FString& Line = Lines.Lines[0];
	CAPTURE(Line);
	for (int32 Index = 0; Index < NumTracingCounters; ++Index)
	{
		CHECK(Line.Contains(FString::Printf(TEXT("%s=["), LexToString(static_cast<ETracingCounter>(Index)))));
	}
	for (int32 Index = 0; Index < NumTracingDrainCounters; ++Index)
	{
		CHECK(Line.Contains(FString::Printf(TEXT("%s=["), LexToString(static_cast<ETracingDrainCounter>(Index)))));
	}
	CHECK(Line.Contains(TEXT("Started=[2]")));
	CHECK(Line.Contains(TEXT("Recorded=[1]")));
	CHECK(Line.Contains(TEXT("PoolFull=[1]")));
	// The installed provider's ring is a sink, so the one recorded span is drained into it.
	CHECK(Line.Contains(TEXT("Drained=[1]")));
	CHECK(Line.Contains(TEXT("RingInserted=[1]")));
	CHECK(Line.Contains(TEXT("LiveSpans=[0]")));
	CHECK_FALSE(Line.Contains(TEXT("DroppedSpans")));
}

TEST_CASE("Stats - with a drainer thread the shutdown summary is taken after the drainer stops: it is the last payload and holds every drain", "[OnlineTracing][Stats][Install][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	/** Holds the drainer in its first drain until released, so shutdown asks for its summary meanwhile. */
	struct FGateSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			if (!bHeldOnce.exchange(true))
			{
				bEntered.store(true);
				Gate.WaitFor(FMonotonicTimeSpan::FromSeconds(TestUtils::MaxWait.GetTotalSeconds()));
				FPlatformProcess::Sleep(0.05f);
			}
		}

		UE::FManualResetEvent Gate;
		std::atomic<bool> bEntered = false;
		std::atomic<bool> bHeldOnce = false;
	};
	TestUtils::FScopedTracingInstall Install;
	Install.Host.DrainerThread = TestUtils::FTestInstallHost::EDrainerThread::Real;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FGateSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
	ON_SCOPE_EXIT
	{
		Sink.Gate.Notify();
	};
	FStatsListener Listener(Provider);
	StartStatsRoot().End();
	REQUIRE(TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); }));
	// Ended while the drainer holds its first drain: only the last drain at shutdown takes them.
	constexpr int32 NumLater = 10;
	for (int32 Index = 0; Index < NumLater; ++Index)
	{
		StartStatsRoot().End();
	}
	FScopedLogLines Lines(TEXT("[Installer][shut_down]"));
	GLog->Flush();
	Lines.Lines.Empty();
	Sink.Gate.Notify();
	Install.Installer.Shutdown();
	GLog->Flush();
	REQUIRE_FALSE(Listener.Received.IsEmpty());
	const FTracingStats& Last = Listener.Received.Last().Stats;
	CHECK(Last.HasReason(ETracingStatsReason::Shutdown));
	CHECK(Algo::CountIf(Listener.Received, [](const FSeenStats& Seen) { return Seen.Stats.HasReason(ETracingStatsReason::Shutdown); }) == 1);
	CHECK(Last.Counters.Get(ETracingDrainCounter::Drained) == 1 + NumLater);
	REQUIRE(Lines.Lines.Num() == 1);
	CHECK(Lines.Lines[0].Contains(FString::Printf(TEXT("Drained=[%llu]"), Last.Counters.Get(ETracingDrainCounter::Drained))));
}

namespace
{
	/** A clock whose wall time the test sets apart from its cycles: 100 ns a cycle. */
	struct FSteppedClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			return Cycles;
		}

		virtual double GetSecondsPerCycle() const override
		{
			return 1e-7;
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			return UnixNanoseconds;
		}

		uint64 Cycles = 1000000;
		int64 UnixNanoseconds = 1700000000000000000ll;
	};

	/** An Otlp sink that holds its first call until released, bounded by MaxWait. */
	struct FHoldFirstSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			if (!bEntered.exchange(true))
			{
				bTimedOut.store(!TestUtils::WaitUntil([this]() { return bRelease.load(); }));
			}
		}

		std::atomic<bool> bEntered = false;
		std::atomic<bool> bRelease = false;
		/** Whether the first drain's wait gave up before the release, so the refills may have come after its sum. */
		std::atomic<bool> bTimedOut = false;
	};
}

TEST_CASE("Stats - the window peak never passes the pool's slots, when spans fill the slots a drain freed before its sum", "[OnlineTracing][Stats][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedPoolProvider Provider(/*MaxLiveSpans*/ 4);
	FHoldFirstSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
	ON_SCOPE_EXIT
	{
		Sink.bRelease.store(true);
	};
	StartStatsRoot("Stats.FreedA").End();
	StartStatsRoot("Stats.FreedB").End();
	TArray<FOwnedSpan> Live;
	bool bEntered = false;
	{
		// The drain frees the two slots before its sink runs; the sink holds it while this thread fills every slot.
		TestUtils::FJoinedThread Draining([&Provider]() { Provider.Pump(); });
		bEntered = TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); });
		for (int32 Index = 0; bEntered && Index < 4; ++Index)
		{
			Live.Add(StartStatsRoot("Stats.Refill"));
		}
		Sink.bRelease.store(true);
		Draining.Join();
	}
	REQUIRE(bEntered);
	// Released, not timed out: the refills came before the drain's sum, so the unheld figure would be 6.
	REQUIRE_FALSE(Sink.bTimedOut.load());
	CHECK(Algo::CountIf(Live, [](const FOwnedSpan& Span) { return Span.IsRecording(); }) == 4);
	CHECK(FTracingProviderTestAccess::GetWindowPeak(Provider.Get()) == 4);
	for (FOwnedSpan& Span : Live)
	{
		Span.End();
	}
	Provider.Pump();
}

TEST_CASE("Stats - a wall clock that steps back never ends a window before it starts", "[OnlineTracing][Stats]")
{
	FSteppedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FStatsListener Listener(Provider.Get());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds -= 1000000000ll;
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 2);
	const FTracingStats& First = Listener.Received[0].Stats;
	const FTracingStats& Second = Listener.Received[1].Stats;
	CHECK(Second.WindowStartUnixNanoseconds == First.WindowEndUnixNanoseconds);
	CHECK(Second.WindowEndUnixNanoseconds >= Second.WindowStartUnixNanoseconds);
}

TEST_CASE("Stats - after a window with no times the next never starts before the last window with times ended, though the anchor predates a wall step", "[OnlineTracing][Stats][Time]")
{
	FSteppedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FStatsListener Listener(Provider.Get());
	// Anchors the drain's clock; nothing re-syncs it after.
	Provider.Pump();
	const auto Summarize = [&Clock, &Provider](const int64 UnixNanoseconds)
	{
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds = UnixNanoseconds;
		FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
		Provider.Pump();
	};
	// The wall clock steps an hour ahead of the anchor, then one read fails.
	const int64 Stepped = Clock.UnixNanoseconds + 3600ll * 1000000000ll;
	Summarize(Stepped);
	Summarize(-1);
	Summarize(Stepped + 200000);
	REQUIRE(Listener.Received.Num() == 3);
	const FTracingStats& First = Listener.Received[0].Stats;
	const FTracingStats& Third = Listener.Received[2].Stats;
	CHECK(Listener.Received[1].Stats.WindowEndUnixNanoseconds == 0);
	CHECK(Third.WindowStartUnixNanoseconds >= First.WindowEndUnixNanoseconds);
	CHECK(Third.WindowEndUnixNanoseconds >= Third.WindowStartUnixNanoseconds);
}

TEST_CASE("Stats - the first window's start converts through the drain's anchor, so a suspend the counter stopped through does not move it", "[OnlineTracing][Stats][Time]")
{
	FSteppedClock Clock;
	const int64 Made = Clock.UnixNanoseconds;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FStatsListener Listener(Provider.Get());
	// The first drain reads the clock at the cycles the window started at.
	Provider.Pump();
	Clock.Cycles += 1000;
	Clock.UnixNanoseconds += 100000;
	FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
	// An hour passes and the counter does not move.
	Clock.UnixNanoseconds += 3600ll * 1000000000ll;
	FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.WindowStartUnixNanoseconds == Made);
}

TEST_CASE("Stats - the first window's start is fixed at the first anchored drain, so two suspends with drains between them do not move it", "[OnlineTracing][Stats][Time]")
{
	FSteppedClock Clock;
	const int64 Made = Clock.UnixNanoseconds;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config) { Config.Clock = &Clock; });
	FStatsListener Listener(Provider.Get());
	Provider.Pump();
	// Two suspends the counter stops through, an hour each, each followed by a drain that publishes nothing.
	for (int32 Index = 0; Index < 2; ++Index)
	{
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		Clock.UnixNanoseconds += 3600ll * 1000000000ll;
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Provider.Pump();
	}
	REQUIRE(Listener.Received.IsEmpty());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.WindowStartUnixNanoseconds == Made);
}

TEST_CASE("Stats - the first window's start is fixed at the first anchored drain when only replays drain across two suspends", "[OnlineTracing][Stats][Time][Replay]")
{
	FSteppedClock Clock;
	const int64 Made = Clock.UnixNanoseconds;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Boot.ReplayBufferBytes = FTracingBootConfig().ReplayBufferBytes;
	});
	FStatsListener Listener(Provider.Get());
	const auto Replay = [&Provider]()
	{
		(void)Provider.Get().FlushFailureReplay(FTracingReplayFilter(), 64 * 1024);
	};
	// A replay makes the first anchor; no ordinary drain runs until the summary.
	Replay();
	for (int32 Index = 0; Index < 2; ++Index)
	{
		Clock.Cycles += 1000;
		Clock.UnixNanoseconds += 100000;
		FTracingProviderTestAccess::NoteEnteredBackground(Provider.Get());
		Clock.UnixNanoseconds += 3600ll * 1000000000ll;
		FTracingProviderTestAccess::NoteEnteredForeground(Provider.Get());
		Replay();
	}
	REQUIRE(Listener.Received.IsEmpty());
	FTracingProviderTestAccess::RequestStatsSummary(Provider.Get(), ETracingStatsReason::ConfigChange, /*bWake*/ false);
	Provider.Pump();
	REQUIRE(Listener.Received.Num() == 1);
	CHECK(Listener.Received[0].Stats.WindowStartUnixNanoseconds == Made);
}

#if !UE_BUILD_SHIPPING
TEST_CASE("Status - the install host registers OnlineTracing.Status, its text holds every section, and the installer releases it at shutdown", "[OnlineTracing][Status][Install]")
{
	FScopedLogLines InstallLines(TEXT("[Installer][installed]"));
	GLog->Flush();
	InstallLines.Lines.Empty();
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.MaxLiveSpans = 1;
	Install.Host.DrainerStackBytes = 4096;
	Install.StartupWithTestScope();
	GLog->Flush();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	REQUIRE(InstallLines.Lines.Num() == 1);
	CHECK(InstallLines.Lines[0].Contains(FString::Printf(TEXT("CounterBytes=[%llu]"), static_cast<uint64>(Provider.GetCounterBytes()))));
	CHECK(Provider.GetCounterBytes() > 0);
	CHECK(Install.Host.NumStatusRegistrations == 1);
	REQUIRE(Install.Host.WriteStatus);
	{
		FOwnedSpan Held = StartStatsRoot("Stats.Held");
		StartStatsRoot("Stats.Dropped").End();
		Install.Pump();
		FStringOutputDevice Out;
		Install.Host.WriteStatus(Out);
		const FString Text = Out;
		CAPTURE(Text);
		CHECK(Text.Contains(TEXT("MaxLiveSpans=[1]")));
		CHECK(Text.Contains(TEXT("SampleRate=[")));
		CHECK(Text.Contains(TEXT("TracingEnabled=[true]")));
		CHECK(Text.Contains(TEXT("Propagation=[off]")));
		CHECK(Text.Contains(FString::Printf(TEXT("Fingerprint=[%016llx]"), Provider.GetFingerprint())));
		CHECK(Text.Contains(TEXT("Schema=[none], SchemaReady=[false]")));
		CHECK(Text.Contains(TEXT("Mode=[Ticked], State=[Running]")));
		CHECK(Text.Contains(FString::Printf(TEXT("FixedBytes=[%llu]"), static_cast<uint64>(Provider.GetCappedBytes()))));
		CHECK(Text.Contains(TEXT("DrainerStackBytes=[4096]")));
		CHECK(Text.Contains(FString::Printf(TEXT("CounterBytes=[%llu]"), static_cast<uint64>(Provider.GetCounterBytes()))));
		CHECK(Text.Contains(FString::Printf(TEXT("StatsBytes=[%llu], RedactorBytes=[%llu]"), static_cast<uint64>(Provider.GetStatsBytes()), static_cast<uint64>(Provider.GetRedactorBytes()))));
		CHECK(Text.Contains(TEXT("HeldSlots=[1]")));
		CHECK(Text.Contains(TEXT("WindowPeak=[1]")));
		CHECK(Text.Contains(TEXT("UpTo100Percent=[0]")));
		for (int32 Index = 0; Index < NumTracingCounters; ++Index)
		{
			CHECK(Text.Contains(FString::Printf(TEXT("%s=["), LexToString(static_cast<ETracingCounter>(Index)))));
		}
		CHECK(Text.Contains(TEXT("PoolFull=[1]")));
		CHECK(Text.Contains(TEXT("FreedNoSink=[0]")));
		CHECK(Text.Contains(TEXT("ScopeNames=[")));
		CHECK(Text.Contains(TEXT("KeyConflicts=[0]")));
		CHECK(Text.Contains(TEXT("Scope=[OnlineTracing.Test], Started=[2], Recorded=[1]")));
		Held.End();
	}
	Install.Installer.Shutdown();
	CHECK(Install.Host.NumStatusUnregistrations == 1);
	CHECK_FALSE(Install.Host.WriteStatus);
	// Called directly, as tests may, it still describes the provider after shutdown.
	FStringOutputDevice After;
	Install.Installer.WriteStatus(After);
	CHECK(FString(After).Contains(TEXT("State=[Stopped]")));
	CHECK(FString(After).Contains(TEXT("ShutDown=[true]")));
}

TEST_CASE("Status - its held slots are the last drain's count, published whole, not a sum read off the drain", "[OnlineTracing][Status][Stats]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FOwnedSpan HeldA = StartStatsRoot("Stats.HeldA");
	Install.Pump();
	FOwnedSpan HeldB = StartStatsRoot("Stats.HeldB");
	FStringOutputDevice Out;
	Install.Installer.WriteStatus(Out);
	CHECK(FString(Out).Contains(TEXT("HeldSlots=[1]")));
	HeldA.End();
	HeldB.End();
	Install.Pump();
}

TEST_CASE("Status - it reads atomics only, so it is written while a sink holds the drain lock", "[OnlineTracing][Status][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	struct FHoldingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			bEntered.store(true);
			bTimedOut.store(!Release.WaitFor(FMonotonicTimeSpan::FromSeconds(TestUtils::MaxWait.GetTotalSeconds())));
		}

		UE::FManualResetEvent Release;
		std::atomic<bool> bEntered = false;
		std::atomic<bool> bTimedOut = false;
	};
	TestUtils::FScopedTracingInstall Install;
	Install.Host.DrainerThread = TestUtils::FTestInstallHost::EDrainerThread::Real;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FHoldingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(FTracingProviderTestAccess::GetPool(Provider), Sink);
	// Declared after the registration, so on any exit the sink is released before its removal waits for the drain.
	ON_SCOPE_EXIT
	{
		Sink.Release.Notify();
	};
	StartStatsRoot().End();
	REQUIRE(TestUtils::WaitUntil([&Sink]() { return Sink.bEntered.load(); }));
	FStringOutputDevice Out;
	Install.Installer.WriteStatus(Out);
	CHECK(FString(Out).Contains(TEXT("Mode=[Thread], State=[Running]")));
	// Written while the sink still holds: a Status that waited for the drain lock would have let the sink's wait time
	// out.
	CHECK_FALSE(Sink.bTimedOut.load());
	Sink.Release.Notify();
	Install.Installer.Shutdown();
}
#endif

} // UE::Online::Trace
