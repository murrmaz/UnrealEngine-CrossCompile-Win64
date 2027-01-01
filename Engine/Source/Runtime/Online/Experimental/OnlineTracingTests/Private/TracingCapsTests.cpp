// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"
#include "HAL/PlatformTime.h"
#include "Misc/Optional.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingDecisionState.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingSampling.h"
#include "LogTestUtils.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

// Failures kept locally and the volume caps: the rolls and buckets a decision at a root or a remote parent consults.

namespace UE::Online::Trace
{

namespace
{
	/** A clock that stands still until the test moves it: one cycle a microsecond. */
	struct FStoppedClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			return Cycles;
		}

		virtual double GetSecondsPerCycle() const override
		{
			return 1e-6;
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			return 1700000000000000000ll + static_cast<int64>(Cycles) * 1000;
		}

		uint64 Cycles = 5000000;
	};

	/** Samples every trace or none. */
	struct FAlwaysSampler final : ITracingSampler
	{
		explicit FAlwaysSampler(const bool bInSample)
			: bSample(bInSample)
		{
		}

		virtual bool IsSampled(const FTraceId& TraceId) const override
		{
			return bSample;
		}

		bool bSample;
	};

	/** Starts a root in the test scope. */
	FOwnedSpan StartRoot(const FSpanName Name = "Caps.Root")
	{
		return StartSpan(OnlineTracingTestScope, Name, { .Parent = FSpanParent::Root() });
	}
}

/** Runs a hook inside a token bucket's next take, just before its compare-exchange. */
struct FTracingTokenBucketTestAccess
{
	/** Hook must outlive the take it runs in. */
	static void SetBeforeCompareHook(FTracingTokenBucket& Bucket, TFunction<void()>& Hook)
	{
		Bucket.BeforeCompareContextForTest = &Hook;
		Bucket.BeforeCompareHookForTest = [](void* const Context)
		{
			(*static_cast<TFunction<void()>*>(Context))();
		};
	}
};

TEST_CASE("Caps - a token bucket lets its burst of one second's worth through, refills at its rate, and lets nothing through at rate 0", "[OnlineTracing][Caps]")
{
	FTracingTokenBucket Bucket(/*Rate*/ 4, /*SecondsPerCycle*/ 1e-3);
	uint64 Now = 1000000;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		CHECK(Bucket.TryTake(Now));
	}
	CHECK_FALSE(Bucket.TryTake(Now));
	// A quarter of a second gives one token back.
	Now += 250;
	CHECK(Bucket.TryTake(Now));
	CHECK_FALSE(Bucket.TryTake(Now));
	// A long wait refills no more than the burst.
	Now += 100000;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		CHECK(Bucket.TryTake(Now));
	}
	CHECK_FALSE(Bucket.TryTake(Now));

	FTracingTokenBucket Closed(/*Rate*/ 0, 1e-3);
	CHECK_FALSE(Closed.TryTake(Now));
}

TEST_CASE("Caps - a token bucket on a coarse counter never lets more than its rate through", "[OnlineTracing][Caps]")
{
	// Ten cycles a second and a rate of 3: a token every 3.33 cycles, which a truncated interval of 3 runs over.
	constexpr int32 Rate = 3;
	FTracingTokenBucket Bucket(Rate, /*SecondsPerCycle*/ 0.1);
	constexpr uint64 Start = 1000;
	constexpr uint64 Seconds = 10;
	int32 Taken = 0;
	for (uint64 Now = Start; Now <= Start + Seconds * 10; ++Now)
	{
		// Bounded, so a bucket that always admits fails the check below instead of spinning.
		while (Taken <= Rate + Rate * static_cast<int32>(Seconds) && Bucket.TryTake(Now))
		{
			++Taken;
		}
	}
	CAPTURE(Taken);
	// The burst, then the rate for each second that passed.
	CHECK(Taken <= Rate + Rate * static_cast<int32>(Seconds));
	// It still refills: a whole cycle more per token at most, so a cap admits a little less than its rate here.
	CHECK(Taken > Rate + Rate * static_cast<int32>(Seconds) / 2);
}

TEST_CASE("Caps - a token bucket whose counter steps backward stalls for at most the step's length, then gives tokens at its rate", "[OnlineTracing][Caps]")
{
	FTracingTokenBucket Bucket(/*Rate*/ 4, /*SecondsPerCycle*/ 1e-3);
	constexpr uint64 Start = 1000000;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		CHECK(Bucket.TryTake(Start));
	}
	CHECK_FALSE(Bucket.TryTake(Start));
	// Ninety seconds back: the bucket gives its next token when the counter reaches the time it was due before the
	// step, a quarter of a second after the burst, so the step delays it by the step's length and no more.
	constexpr uint64 Step = 90000;
	CHECK_FALSE(Bucket.TryTake(Start - Step));
	CHECK_FALSE(Bucket.TryTake(Start + 249));
	CHECK(Bucket.TryTake(Start + 250));
	CHECK_FALSE(Bucket.TryTake(Start + 250));
	CHECK(Bucket.TryTake(Start + 500));
}

TEST_CASE("Caps - a token bucket at its cap refuses a take whose time is older than the last one's, alone or after a lost compare-exchange", "[OnlineTracing][Caps]")
{
	// Rate 1 on a counter of 1000 cycles a second: an interval of 1000 cycles and a burst of one.
	{
		FTracingTokenBucket Bucket(/*Rate*/ 1, /*SecondsPerCycle*/ 1e-3);
		CHECK(Bucket.TryTake(1001));
		// A producer whose read of the counter is one cycle stale is not a counter that stepped back.
		CHECK_FALSE(Bucket.TryTake(1000));
		CHECK_FALSE(Bucket.TryTake(999));
		CHECK_FALSE(Bucket.TryTake(2000));
		CHECK(Bucket.TryTake(2001));
	}
	{
		// A producer reads 1000 and stalls; another takes at 1001 before its compare-exchange, which then fails. The
		// retry, still at 1000, finds the bucket empty.
		FTracingTokenBucket Bucket(/*Rate*/ 1, /*SecondsPerCycle*/ 1e-3);
		bool bOtherTook = false;
		int32 NumHookCalls = 0;
		TFunction<void()> Hook = [&Bucket, &bOtherTook, &NumHookCalls]()
		{
			++NumHookCalls;
			bOtherTook = Bucket.TryTake(1001);
		};
		FTracingTokenBucketTestAccess::SetBeforeCompareHook(Bucket, Hook);
		CHECK_FALSE(Bucket.TryTake(1000));
		CHECK(NumHookCalls == 1);
		CHECK(bOtherTook);
		CHECK_FALSE(Bucket.TryTake(1001));
		CHECK(Bucket.TryTake(2001));
	}
}

TEST_CASE("Caps - a token bucket takes back only a take that is still its last change", "[OnlineTracing][Caps]")
{
	FTracingTokenBucket Bucket(/*Rate*/ 2, /*SecondsPerCycle*/ 1e-3);
	constexpr uint64 Now = 1000000;
	uint64 First = 0;
	uint64 Second = 0;
	CHECK(Bucket.TryTake(Now, First));
	CHECK(Bucket.TryTake(Now, Second));
	CHECK_FALSE(Bucket.TryTake(Now));
	Bucket.Return(First);
	CHECK_FALSE(Bucket.TryTake(Now));
	Bucket.Return(Second);
	Bucket.Return(Second);
	CHECK(Bucket.TryTake(Now));
	CHECK_FALSE(Bucket.TryTake(Now));

	// The later take found the bucket full again, so the earlier token was already gone.
	FTracingTokenBucket Refilled(/*Rate*/ 1, 1e-3);
	uint64 Late = 0;
	CHECK(Refilled.TryTake(1000, Late));
	CHECK(Refilled.TryTake(2000));
	Refilled.Return(Late);
	CHECK_FALSE(Refilled.TryTake(2000));
	CHECK(Refilled.TryTake(3000));

	FTracingTokenBucket Closed(/*Rate*/ 0, 1e-3);
	uint64 None = 0;
	CHECK_FALSE(Closed.TryTake(Now, None));
	Closed.Return(None);
	CHECK_FALSE(Closed.TryTake(Now));
}

TEST_CASE("Failures - a failure-watch scope's root is recorded unsampled when the sampler says no, and its children follow it", "[OnlineTracing][Failures][Decision]")
{
	FAlwaysSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("onlinetracing.test") };
	});
	const FOwnedSpan Root = StartRoot("Failures.WatchedRoot");
	CHECK(Root.IsRecording());
	CHECK_FALSE(Root.IsSampled());
	CHECK(Root.GetContext().HasRecordedFlag());
	const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Failures.WatchedChild", { .Parent = Root });
	CHECK(Child.IsRecording());
	CHECK_FALSE(Child.IsSampled());
	// A trusted peer's unsampled trace records too, in a failure-watch scope.
	const FOwnedSpan Remote = StartSpan(OnlineTracingTestScope, "Failures.WatchedRemote", { .Parent = TestUtils::MakeContext(70, ETraceFlags::None, ESpanContextOrigin::TrustedRemote) });
	CHECK(Remote.IsRecording());
	CHECK_FALSE(Remote.IsSampled());
}

TEST_CASE("Failures - each unsampled recording root rolls once whether its trace is kept, against the rate and the limiter; its children inherit the bit", "[OnlineTracing][Failures]")
{
	FStoppedClock Clock;
	FAlwaysSampler Never(false);
	const auto Watched = [&Clock, &Never](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
	};
	TestUtils::FScopedPoolProvider Provider([&Watched](FTracingProviderConfig& Config)
	{
		Watched(Config);
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = 3;
	});
	int32 NumKept = 0;
	for (int32 Index = 0; Index < 5; ++Index)
	{
		CAPTURE(Index);
		const FOwnedSpan Root = StartRoot();
		REQUIRE(Root.IsRecording());
		REQUIRE_FALSE(Root.IsSampled());
		const bool bKept = EnumHasAnyFlags(Provider.RequireSlot(Root.GetContext()).RecordFlags, ESpanRecordFlags::Retained);
		NumKept += bKept ? 1 : 0;
		CHECK(Root.GetContext().IsKept() == bKept);
		// A child is not rolled: it keeps what its root's roll gave the trace.
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Failures.Child", { .Parent = Root });
		CHECK(EnumHasAnyFlags(Provider.RequireSlot(Child.GetContext()).RecordFlags, ESpanRecordFlags::Retained) == bKept);
		CHECK(Child.GetContext().IsKept() == bKept);
	}
	CHECK(NumKept == 3);
	CHECK(Provider.Get().GetNumKeepRefusals() == 2);
	Provider.Pump();

	// A second later the limiter has room again; at rate 0 nothing is kept.
	Clock.Cycles += 1000000;
	{
		const FOwnedSpan Root = StartRoot();
		CHECK(EnumHasAnyFlags(Provider.RequireSlot(Root.GetContext()).RecordFlags, ESpanRecordFlags::Retained));
	}
	Provider.Remake([&Watched](FTracingProviderConfig& Config) { Watched(Config); Config.Boot.ErrorKeepRate = 0.0f; });
	const FOwnedSpan Unkept = StartRoot();
	CHECK_FALSE(EnumHasAnyFlags(Provider.RequireSlot(Unkept.GetContext()).RecordFlags, ESpanRecordFlags::Retained));
	CHECK_FALSE(Unkept.GetContext().IsKept());
}

TEST_CASE("Failures - a sampled root is never rolled, so the limiter's tokens keep a root the sampled cap refused", "[OnlineTracing][Failures][Caps]")
{
	FStoppedClock Clock;
	FAlwaysSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Always](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Always;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.MaxSampledRootsPerSecond = 2;
		// One token, so a roll of either sampled root leaves none for the third.
		Config.Boot.MaxKeptRootsPerSecond = 1;
		Config.Boot.ErrorKeepRate = 1.0f;
	});
	for (int32 Index = 0; Index < 2; ++Index)
	{
		CAPTURE(Index);
		const FOwnedSpan Sampled = StartRoot("Failures.Sampled");
		REQUIRE(Sampled.IsSampled());
		CHECK_FALSE(EnumHasAnyFlags(Provider.RequireSlot(Sampled.GetContext()).RecordFlags, ESpanRecordFlags::Retained));
		CHECK_FALSE(Sampled.GetContext().IsKept());
	}
	const FOwnedSpan Third = StartRoot("Failures.Refused");
	REQUIRE(Third.IsRecording());
	REQUIRE_FALSE(Third.IsSampled());
	CHECK(EnumHasAnyFlags(Provider.RequireSlot(Third.GetContext()).RecordFlags, ESpanRecordFlags::Retained));
	CHECK(Third.GetContext().IsKept());
	CHECK(Provider.Get().GetNumKeepRefusals() == 0);
}

TEST_CASE("Failures - a kept trace's children carry Retained, so a backlog frees none of them", "[OnlineTracing][Failures][Backlog]")
{
	FAlwaysSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = FTracingBootConfig::KeptRootsPerSecondRange.Max;
		Config.Boot.MaxLiveSpans = 16;
		Config.BacklogPercent = 25;
	});
	FOwnedSpan Root = StartRoot("Failures.KeptRoot");
	REQUIRE(Root.IsRecording());
	REQUIRE(Root.GetContext().IsKept());
	for (int32 Index = 0; Index < 8; ++Index)
	{
		CAPTURE(Index);
		FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Failures.KeptChild", { .Parent = Root });
		REQUIRE(Child.IsRecording());
		CHECK(Child.GetContext().IsKept());
		CHECK(EnumHasAnyFlags(Provider.RequireSlot(Child.GetContext()).RecordFlags, ESpanRecordFlags::Retained));
		Child.End();
	}
	Root.End();
	CHECK(Provider.Pump() == 9);
	CHECK(Provider.GetPool().GetNumBacklogFreed() == 0);
}
TEST_CASE("Caps - sampled decisions at roots past their bucket are decided as if not sampled: dropped, or recorded only in a failure-watch scope", "[OnlineTracing][Caps][Decision]")
{
	FStoppedClock Clock;
	FAlwaysSampler Always(true);
	for (const bool bWatched : { false, true })
	{
	CAPTURE(bWatched);
		TestUtils::FScopedPoolProvider Provider([&Clock, &Always, bWatched](FTracingProviderConfig& Config)
		{
			Config.Clock = &Clock;
			Config.Sampler = &Always;
			Config.Boot.MaxSampledRootsPerSecond = 2;
			if (bWatched)
			{
				Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
			}
		});
		for (int32 Index = 0; Index < 2; ++Index)
		{
			const FOwnedSpan Root = StartRoot();
			CHECK(Root.IsSampled());
		}
		const FOwnedSpan Refused = StartRoot("Caps.Refused");
		CHECK_FALSE(Refused.IsSampled());
		CHECK(Refused.IsRecording() == bWatched);
		// An untrusted parent's trace is decided as a root's, under the same bucket.
		const FOwnedSpan UnderUntrusted = StartSpan(OnlineTracingTestScope, "Caps.Untrusted", { .Parent = TestUtils::MakeContext(71, ETraceFlags::None, ESpanContextOrigin::UntrustedRemote) });
		CHECK_FALSE(UnderUntrusted.IsSampled());
		CHECK(Provider.Get().GetNumCapRefusals() == 2);
		Provider.Pump();
		Clock.Cycles += 1000000;
		const FOwnedSpan Refilled = StartRoot("Caps.Refilled");
		CHECK(Refilled.IsSampled());
		CHECK(Refilled.IsRecording());
	}
}

TEST_CASE("Caps - spans inheriting a trusted peer's sampled bit past their bucket are not sampled; a local parent's bit is never cleared", "[OnlineTracing][Caps][Decision]")
{
	FStoppedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
		Config.Boot.MaxSampledRootsPerSecond = 0;
	});
	const FSpanContext Trusted = TestUtils::MakeContext(72, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const FOwnedSpan First = StartSpan(OnlineTracingTestScope, "Caps.FirstRemote", { .Parent = Trusted });
	CHECK(First.IsSampled());
	CHECK(First.IsRecording());
	const FOwnedSpan Second = StartSpan(OnlineTracingTestScope, "Caps.SecondRemote", { .Parent = Trusted });
	CHECK_FALSE(Second.IsSampled());
	CHECK_FALSE(Second.IsRecording());
	// Children of a local sampled parent consult no bucket, even with both buckets empty.
	for (int32 Index = 0; Index < 4; ++Index)
	{
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Caps.LocalChild", { .Parent = First });
		CHECK(Child.IsSampled());
		CHECK(Child.IsRecording());
	}
	CHECK(Provider.Get().GetNumCapRefusals() == 1);
}

TEST_CASE("Caps - a start the full pool refuses leaves its cap's token for the next start once a slot frees", "[OnlineTracing][Caps][Decision]")
{
	struct FCase
	{
		const char* Name;
		/** The parent each start gives; unset for a root. */
		TOptional<FSpanContext> Parent;
		bool bSampled;
	};
	const FCase Cases[] = {
		{ "sampled root", {}, true },
		{ "untrusted peer", TestUtils::MakeContext(73, ETraceFlags::None, ESpanContextOrigin::UntrustedRemote), true },
		{ "trusted peer", TestUtils::MakeContext(74, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote), true },
		{ "kept root", {}, false } };
	for (const FCase& Case : Cases)
	{
		CAPTURE(Case.Name);
		FStoppedClock Clock;
		FAlwaysSampler Sampler(Case.bSampled);
		TestUtils::FScopedPoolProvider Provider([&Clock, &Sampler](FTracingProviderConfig& Config)
		{
			Config.Clock = &Clock;
			Config.Sampler = &Sampler;
			Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
			Config.Boot.MaxLiveSpans = 1;
			Config.Boot.ErrorKeepRate = 1.0f;
			Config.Boot.MaxSampledRootsPerSecond = 1;
			Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
			Config.Boot.MaxKeptRootsPerSecond = 1;
		});
		const auto Start = [&Case]()
		{
			return StartSpan(OnlineTracingTestScope, "Caps.OneToken", { .Parent = Case.Parent ? FSpanParent(*Case.Parent) : FSpanParent::Root() });
		};
		FOwnedSpan Held = Start();
		REQUIRE(Held.IsRecording());
		// The token it took is back, and it holds the one slot.
		Clock.Cycles += 1000000;
		const FOwnedSpan Refused = Start();
		REQUIRE_FALSE(Refused.IsRecording());
		REQUIRE(Provider.Get().GetNumDroppedSpans() == 1);
		Held.End();
		REQUIRE(Provider.Pump() == 1);
		const FOwnedSpan Next = Start();
		REQUIRE(Next.IsRecording());
		CHECK(Next.IsSampled() == Case.bSampled);
		CHECK(Next.GetContext().IsKept() == !Case.bSampled);
		CHECK(Provider.Get().GetNumCapRefusals() == 0);
		CHECK(Provider.Get().GetNumKeepRefusals() == 0);
	}
}

TEST_CASE("Caps - a local child the full pool refuses returns no token, since it took none", "[OnlineTracing][Caps][Decision]")
{
	FStoppedClock Clock;
	for (const bool bSampled : { true, false })
	{
		CAPTURE(bSampled);
		FAlwaysSampler Sampler(bSampled);
		TestUtils::FScopedPoolProvider Provider([&Clock, &Sampler](FTracingProviderConfig& Config)
		{
			Config.Clock = &Clock;
			Config.Sampler = &Sampler;
			Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
			Config.Boot.MaxLiveSpans = 1;
			Config.Boot.ErrorKeepRate = 1.0f;
			Config.Boot.MaxSampledRootsPerSecond = 1;
			Config.Boot.MaxKeptRootsPerSecond = 1;
		});
		FOwnedSpan Held = StartRoot("Caps.ChildParent");
		REQUIRE(Held.IsRecording());
		REQUIRE_FALSE(StartSpan(OnlineTracingTestScope, "Caps.RefusedChild", { .Parent = Held }).IsRecording());
		Held.End();
		Provider.Pump();
		const FOwnedSpan Next = StartRoot("Caps.AfterChild");
		CHECK_FALSE(Next.IsSampled());
		CHECK_FALSE((Next.IsRecording() && Next.GetContext().IsKept() != bSampled));
		CHECK(Provider.Get().GetNumCapRefusals() == (bSampled ? 1 : 0));
		CHECK(Provider.Get().GetNumKeepRefusals() == (bSampled ? 0 : 1));
	}
}

TEST_CASE("Caps - a root the keep cap refused and then the full pool returns no token, since it took none", "[OnlineTracing][Caps][Decision]")
{
	FStoppedClock Clock;
	FAlwaysSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Never](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.MaxLiveSpans = 1;
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = 1;
	});
	FOwnedSpan Held = StartRoot("Caps.TookTheToken");
	REQUIRE(Held.GetContext().IsKept());
	REQUIRE_FALSE(StartRoot("Caps.RefusedTwice").IsRecording());
	Held.End();
	REQUIRE(Provider.Pump() == 1);
	const FOwnedSpan Next = StartRoot("Caps.AfterRefused");
	REQUIRE(Next.IsRecording());
	CHECK_FALSE(Next.GetContext().IsKept());
	CHECK(Provider.Get().GetNumKeepRefusals() == 2);
}

TEST_CASE("Quotas - a scope its last drain found at its quota drops its spans, counted, until a drain finds room; other scopes record", "[OnlineTracing][Quotas]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.ScopeQuotas = { { TEXT("onlinetracing.test"), 2 } };
	});
	// The flags lag by one drain: until a drain counts them, a scope may start past its quota.
	TArray<FOwnedSpan> Held;
	for (int32 Index = 0; Index < 3; ++Index)
	{
		Held.Add(StartRoot("Quotas.Held"));
		CHECK(Held.Last().IsRecording());
	}
	Provider.Pump();
	const FOwnedSpan OverQuota = StartRoot("Quotas.Over");
	CHECK_FALSE(OverQuota.IsRecording());
	CHECK(OverQuota.IsValid());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	const FOwnedSpan Other = StartSpan(OnlineTracingOtherTestScope, "Quotas.Other", { .Parent = FSpanParent::Root() });
	CHECK(Other.IsRecording());
	// A child counts against its own scope's quota too.
	const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Quotas.Child", { .Parent = Held[0] });
	CHECK_FALSE(Child.IsRecording());

	Held[0].End();
	Held[1].End();
	Provider.Pump();
	const FOwnedSpan Room = StartRoot("Quotas.Room");
	CHECK(Room.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 2);
}

TEST_CASE("Quotas - once a drain finds free slots down to the reserve, only failure-watch scopes record", "[OnlineTracing][Quotas][Failures]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 8;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchReserve = 4;
	});
	TArray<FOwnedSpan> Held;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		Held.Add(StartRoot("Reserve.Held"));
		CHECK(Held.Last().IsRecording());
	}
	Provider.Pump();
	const FOwnedSpan Refused = StartRoot("Reserve.Refused");
	CHECK_FALSE(Refused.IsRecording());
	const FOwnedSpan Watched = StartSpan(OnlineTracingOtherTestScope, "Reserve.Watched", { .Parent = FSpanParent::Root() });
	CHECK(Watched.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	for (FOwnedSpan& Span : Held)
	{
		Span.End();
	}
	Provider.Pump();
	const FOwnedSpan Freed = StartRoot("Reserve.Freed");
	CHECK(Freed.IsRecording());
}

TEST_CASE("Quotas - with only the reserve left, a start under a watched local parent passes it in any scope; under another parent it is refused", "[OnlineTracing][Quotas][Failures]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 8;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchReserve = 4;
	});
	TArray<FOwnedSpan> Held;
	for (int32 Index = 0; Index < 4; ++Index)
	{
		Held.Add(StartRoot("Reserve.Held"));
		REQUIRE(Held.Last().IsRecording());
	}
	Provider.Pump();
	const FOwnedSpan Watched = StartSpan(OnlineTracingOtherTestScope, "Reserve.Watched", { .Parent = FSpanParent::Root() });
	REQUIRE(Watched.IsRecording());
	REQUIRE(Watched.GetContext().IsWatched());
	// The scopes are not watched; only the parent is.
	const FOwnedSpan UnderWatched = StartSpan(OnlineTracingTestScope, "Reserve.UnderWatched", { .Parent = Watched });
	CHECK(UnderWatched.IsRecording());
	CHECK(UnderWatched.GetContext().IsWatched());
	const FOwnedSpan UnderUnwatched = StartSpan(OnlineTracingTestScope, "Reserve.UnderUnwatched", { .Parent = Held[0] });
	CHECK_FALSE(UnderUnwatched.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	for (FOwnedSpan& Span : Held)
	{
		Span.End();
	}
}

TEST_CASE("Quotas - a quota that sets none neither turns the quota path on nor hides a later quota for its scope", "[OnlineTracing][Quotas]")
{
	{
		TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
		{
			Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 0 } };
		});
		CHECK_FALSE(FTracingProviderTestAccess::GetDecisionState(Provider.Get()).HasQuotas());
	}
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 0 }, { TEXT("OnlineTracing.Test"), 1 } };
	});
	const FOwnedSpan Held = StartRoot("Quota.Held");
	REQUIRE(Held.IsRecording());
	Provider.Pump();
	const FOwnedSpan Refused = StartRoot("Quota.Refused");
	CHECK_FALSE(Refused.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
}

TEST_CASE("Quotas - the first of two quotas for one scope, spelled in two cases, holds, and the second is not kept", "[OnlineTracing][Quotas]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.ScopeQuotas = { { TEXT("onlinetracing.TEST"), 2 }, { TEXT("OnlineTracing.Test"), 1 } };
	});
	CHECK(FTracingDecisionStateTestAccess::GetNumQuotas(FTracingProviderTestAccess::GetDecisionState(Provider.Get())) == 1);
	const FOwnedSpan First = StartRoot("Quota.First");
	REQUIRE(First.IsRecording());
	Provider.Pump();
	const FOwnedSpan Second = StartRoot("Quota.Second");
	CHECK(Second.IsRecording());
	Provider.Pump();
	const FOwnedSpan Third = StartRoot("Quota.Third");
	CHECK_FALSE(Third.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
}

TEST_CASE("Quotas - a start its quota refuses keeps a local or trusted parent's sampled bit, and takes no token", "[OnlineTracing][Quotas][Decision]")
{
	FStoppedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.ScopeQuotas = { { TEXT("onlinetracing.test"), 1 } };
		Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
	});
	FOwnedSpan Held = StartRoot("Quotas.Held");
	REQUIRE(Held.IsRecording());
	REQUIRE(Held.IsSampled());
	Provider.Pump();
	const FSpanContext Trusted = TestUtils::MakeContext(90, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const FOwnedSpan UnderTrusted = StartSpan(OnlineTracingTestScope, "Quotas.UnderTrusted", { .Parent = Trusted });
	CHECK_FALSE(UnderTrusted.IsRecording());
	CHECK(UnderTrusted.IsSampled());
	const FOwnedSpan UnderLocal = StartSpan(OnlineTracingTestScope, "Quotas.UnderLocal", { .Parent = Held });
	CHECK_FALSE(UnderLocal.IsRecording());
	CHECK(UnderLocal.IsSampled());
	// An untrusted peer's bit is never kept: a span under it is decided here.
	const FOwnedSpan UnderUntrusted = StartSpan(OnlineTracingTestScope, "Quotas.UnderUntrusted", { .Parent = TestUtils::MakeContext(91, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote) });
	CHECK_FALSE(UnderUntrusted.IsSampled());
	CHECK(Provider.Get().GetNumQuotaDrops() == 3);

	// The refused start left the trusted cap's one token for this one.
	Held.End();
	Provider.Pump();
	const FOwnedSpan Room = StartSpan(OnlineTracingTestScope, "Quotas.Room", { .Parent = Trusted });
	CHECK(Room.IsRecording());
	CHECK(Room.IsSampled());
	CHECK(Provider.Get().GetNumCapRefusals() == 0);
}

TEST_CASE("Quotas - a quota scope holds an id before any span starts, so a scope partition another scope fills cannot free it from its quota", "[OnlineTracing][Quotas]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig& Config)
	{
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 1 } };
	});
	CHECK(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.Test")).IsValid());
	// Another scope starts first and finds the partition's one entry taken.
	TestUtils::FScopedWarningCapture Warnings;
	StartSpan(OnlineTracingOtherTestScope, "Quotas.OtherFirst", { .Parent = FSpanParent::Root() }).End();
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[ScopeName]")) == 1);
	FOwnedSpan Held = StartRoot("Quotas.Held");
	REQUIRE(Held.IsRecording());
	Provider.Pump();
	const FOwnedSpan Over = StartRoot("Quotas.Over");
	CHECK_FALSE(Over.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	Held.End();
}

TEST_CASE("Quotas - a quota scope whose name the registry refuses is counted, with the registry's Warning and one naming each refused scope", "[OnlineTracing][Quotas]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig&) {});
	TestUtils::FScopedWarningCapture Warnings;
	Provider.Remake([](FTracingProviderConfig& Config)
	{
		Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 1 }, { TEXT("OnlineTracing.OtherTest"), 1 }, { TEXT("OnlineTracing.ThirdTest"), 1 } };
	});
	GLog->Flush();
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 2);
	CHECK(Warnings.GetLines().Num() == 3);
	CHECK(Warnings.CountLinesWith(TEXT("Partition=[ScopeName]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Sampling][quota_scope_refused] QuotaIndex=[1], ScopeLength=[23], MaxLiveSpans=[1]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Sampling][quota_scope_refused] QuotaIndex=[2], ScopeLength=[23], MaxLiveSpans=[1]")) == 1);
}

TEST_CASE("Quotas - a quota scope spelled in another case than its declaration takes the scope's own id at capacity, so its quota holds", "[OnlineTracing][Quotas]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig& Config)
	{
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.ScopeQuotas = { { TEXT("onlinetracing.TEST"), 1 } };
	});
	CHECK(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.Test")).IsValid());
	CHECK_FALSE(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("onlinetracing.TEST")).IsValid());
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 0);
	FOwnedSpan Held = StartRoot("Quotas.CaseHeld");
	REQUIRE(Held.IsRecording());
	Provider.Pump();
	const FOwnedSpan Over = StartRoot("Quotas.CaseOver");
	CHECK_FALSE(Over.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	Held.End();
}

TEST_CASE("Quotas - an undeclared scope given quotas in two cases holds an id for each spelling before any span starts", "[OnlineTracing][Quotas]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 2, 64 };
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig& Config)
	{
		Config.ScopeQuotas = { { TEXT("OnlineTracing.Late"), 1 }, { TEXT("onlinetracing.LATE"), 2 } };
	});
	CHECK(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.Late")).IsValid());
	CHECK(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("onlinetracing.LATE")).IsValid());
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 0);
}

TEST_CASE("Quotas - a quota of 0, which sets no quota, takes no scope id, so at capacity the scope a quota names still gets one", "[OnlineTracing][Quotas]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig& Config)
	{
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.ScopeQuotas = { { TEXT("OnlineTracing.OtherTest"), 0 }, { TEXT("OnlineTracing.Test"), 1 } };
	});
	CHECK_FALSE(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.OtherTest")).IsValid());
	CHECK(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.Test")).IsValid());
	CHECK(Provider.GetRegistry().GetNumDropped(ETraceNamePartition::ScopeName) == 0);
	CHECK(Warnings.GetLines().IsEmpty());
	FOwnedSpan Held = StartRoot("Quotas.ZeroHeld");
	REQUIRE(Held.IsRecording());
	Provider.Pump();
	const FOwnedSpan Over = StartRoot("Quotas.ZeroOver");
	CHECK_FALSE(Over.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	Held.End();
}

TEST_CASE("Quotas - a quota with an empty scope name matches no scope, so the scopes a full partition gave no id are never over it", "[OnlineTracing][Quotas]")
{
	FTraceNameRegistryConfig Caps;
	Caps.ScopeNames = { 1, 64 };
	// The registry refuses the empty name and the second scope, each with a Warning.
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedPoolProvider Provider(Caps, [](FTracingProviderConfig& Config)
	{
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.ScopeQuotas = { { FString(), 1 } };
	});
	FOwnedSpan Named = StartRoot("Quotas.EmptyNamed");
	REQUIRE(Named.IsRecording());
	FOwnedSpan NoId = StartSpan(OnlineTracingOtherTestScope, "Quotas.EmptyNoId", { .Parent = FSpanParent::Root() });
	REQUIRE(NoId.IsRecording());
	REQUIRE_FALSE(Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>(ANSITEXTVIEW("OnlineTracing.OtherTest")).IsValid());
	Provider.Pump();
	const FOwnedSpan Next = StartSpan(OnlineTracingOtherTestScope, "Quotas.EmptyNext", { .Parent = FSpanParent::Root() });
	CHECK(Next.IsRecording());
	CHECK(Provider.Get().GetNumQuotaDrops() == 0);
	NoId.End();
	Named.End();
}

TEST_CASE("Quotas - a start the reserve refuses keeps a trusted parent's sampled bit and takes no token", "[OnlineTracing][Quotas][Failures]")
{
	FStoppedClock Clock;
	FAlwaysSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Never](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Never;
		Config.Boot.MaxLiveSpans = 4;
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = 1;
		Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchReserve = 4;
	});
	// The reserve is the whole pool, so the first drain leaves only failure-watch scopes recording.
	const FOwnedSpan Watched = StartSpan(OnlineTracingOtherTestScope, "Reserve.Watched", { .Parent = FSpanParent::Root() });
	REQUIRE(Watched.IsRecording());
	Provider.Pump();
	const FSpanContext Trusted = TestUtils::MakeContext(92, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	const FOwnedSpan Refused = StartSpan(OnlineTracingTestScope, "Reserve.UnderTrusted", { .Parent = Trusted });
	CHECK_FALSE(Refused.IsRecording());
	CHECK(Refused.IsSampled());
	// A watched span under an unsampled trusted parent records only, and is rolled: the watched root took the one
	// token, so this roll is refused, and the refused start above rolled nothing.
	const FOwnedSpan WatchedRemote = StartSpan(OnlineTracingOtherTestScope, "Reserve.WatchedRemote", { .Parent = TestUtils::MakeContext(93, ETraceFlags::None, ESpanContextOrigin::TrustedRemote) });
	CHECK(WatchedRemote.IsRecording());
	CHECK(Provider.Get().GetNumKeepRefusals() == 1);
	CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	// The refused start left the trusted cap's one token for a watched span under the same parent.
	const FOwnedSpan WatchedTrusted = StartSpan(OnlineTracingOtherTestScope, "Reserve.WatchedTrusted", { .Parent = Trusted });
	CHECK(WatchedTrusted.IsRecording());
	CHECK(WatchedTrusted.IsSampled());
	CHECK(Provider.Get().GetNumCapRefusals() == 0);
}

TEST_CASE("Failures - the keep roll compares its top 63 bits with ErrorKeepRate x 2^63", "[OnlineTracing][Failures]")
{
	struct FFixedRandom final : ITracingRandom
	{
		virtual uint64 Next() override
		{
			return Value;
		}

		uint64 Value = 1;
	};
	struct FCase
	{
		uint64 Value;
		bool bKept;
	};
	const FCase Cases[] = { { ((uint64(1) << 62) - 1) << 1, true }, { uint64(1) << 63, false } };
	FAlwaysSampler Never(false);
	for (const FCase& Case : Cases)
	{
		CAPTURE(Case.Value);
		FFixedRandom Random;
		Random.Value = Case.Value;
		TestUtils::FScopedPoolProvider Provider([&Never, &Random](FTracingProviderConfig& Config)
		{
			Config.Sampler = &Never;
			Config.Random = &Random;
			Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
			Config.Boot.ErrorKeepRate = 0.5f;
		});
		const FOwnedSpan Root = StartRoot("Failures.Rolled");
		REQUIRE(Root.IsRecording());
		CHECK(Root.GetContext().IsKept() == Case.bKept);
		CHECK(Provider.Get().GetNumKeepRefusals() == 0);
	}
}

namespace
{
	/** Starts one span under Parent from the drain, where tracing is suppressed, and keeps whether it was sampled. */
	struct FStartingSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
			const FOwnedSpan Started = StartSpan(OnlineTracingTestScope, "Suppressed.UnderTrusted", { .Parent = Parent });
			bRecording = Started.IsRecording();
			bSampled = Started.IsSampled();
			++NumCalls;
		}

		FSpanContext Parent;
		bool bRecording = true;
		bool bSampled = false;
		int32 NumCalls = 0;
	};
}

TEST_CASE("Suppression - a span started from the drain under a trusted sampled parent records nothing and keeps its sampled bit", "[OnlineTracing][Suppression][Decision]")
{
	FStoppedClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
	});
	FStartingSink Sink;
	Sink.Parent = TestUtils::MakeContext(94, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	Provider.GetPool().AddSnapshotSink(Sink);
	StartRoot("Suppressed.Root").End();
	Provider.Pump();
	Provider.GetPool().RemoveSnapshotSink(Sink);
	REQUIRE(Sink.NumCalls == 1);
	CHECK_FALSE(Sink.bRecording);
	CHECK(Sink.bSampled);
	// It took no token: the trusted cap's one token is still there.
	const FOwnedSpan Room = StartSpan(OnlineTracingTestScope, "Suppressed.Room", { .Parent = Sink.Parent });
	CHECK(Room.IsSampled());
	CHECK(Room.IsRecording());
}

TEST_CASE("Decision - the fields every start reads share no cache line with a drain's flag or the provider's counter blocks", "[OnlineTracing][Decision][Layout]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 4 } };
	});
	const auto LineOf = [](const void* const Address)
	{
		return reinterpret_cast<UPTRINT>(Address) / PLATFORM_CACHE_LINE_SIZE;
	};
	const FTracingDecisionState& State = FTracingProviderTestAccess::GetDecisionState(Provider.Get());
	for (const void* const Read : FTracingDecisionStateTestAccess::GetReadFields(State))
	{
		for (const void* const Written : FTracingDecisionStateTestAccess::GetWrittenFields(State))
		{
			CHECK(LineOf(Read) != LineOf(Written));
		}
	}
	CHECK(LineOf(FTracingProviderTestAccess::GetCounterBlocks(Provider.Get())) != LineOf(FTracingProviderTestAccess::GetPoolPointer(Provider.Get())));
	// A read line, the drain's quota fields, three buckets and the reserve flag's line; the counters are in the blocks.
	CHECK(sizeof(FTracingDecisionState) <= 6 * PLATFORM_CACHE_LINE_SIZE);
}

TEST_CASE("Failures - a scope's failure watch is resolved by name once, by the first start that asks, then read from its scope state", "[OnlineTracing][Failures][Decision]")
{
	FStoppedClock Clock;
	FAlwaysSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Never](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Never;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("onlinetracing.test") };
	});
	const FTracingDecisionState& State = FTracingProviderTestAccess::GetDecisionState(Provider.Get());
	const FOwnedSpan Watched = StartRoot("Failures.Resolved");
	CHECK(Watched.IsRecording());
	const FOwnedSpan Other = StartSpan(OnlineTracingOtherTestScope, "Failures.Unwatched", { .Parent = FSpanParent::Root() });
	CHECK_FALSE(Other.IsRecording());
	const FScopeNameId WatchedId = Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>("OnlineTracing.Test");
	const FScopeNameId OtherId = Provider.GetRegistry().Find<ETraceNamePartition::ScopeName>("OnlineTracing.OtherTest");
	REQUIRE(WatchedId.IsValid());
	REQUIRE(OtherId.IsValid());
	CHECK(FTracingDecisionStateTestAccess::GetFailureWatch(State, WatchedId) == TOptional<bool>(true));
	CHECK(FTracingDecisionStateTestAccess::GetFailureWatch(State, OtherId) == TOptional<bool>(false));
	// Asked again, the answers come from the scope states.
	const FOwnedSpan Again = StartRoot("Failures.Again");
	CHECK(Again.IsRecording());
	FTracingDecisionStateTestAccess::SetFailureWatch(State, WatchedId, FTracingDecisionStateTestAccess::EFailureWatch::No);
	const FOwnedSpan Stored = StartRoot("Failures.Stored");
	CHECK_FALSE(Stored.IsRecording());
}

namespace
{
	/** A fixed reading, counting each. */
	struct FCountingClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			++NumReads;
			return 0x123456789ull;
		}

		virtual double GetSecondsPerCycle() const override
		{
			return FPlatformTime::GetSecondsPerCycle64();
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			return 1700000000000000000ll;
		}

		mutable int32 NumReads = 0;
	};
}

TEST_CASE("Decision - a start reads the clock once, for its buckets, its roll and its claim alike", "[OnlineTracing][Decision][Caps]")
{
	FCountingClock Clock;
	FAlwaysSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Always](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Always;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		// Every sampled decision is refused, so the root records only and is rolled: a bucket, a roll and a claim.
		Config.Boot.MaxSampledRootsPerSecond = 0;
		Config.Boot.ErrorKeepRate = 1.0f;
	});
	const int32 Before = Clock.NumReads;
	const FOwnedSpan Root = StartRoot("Decision.OneRead");
	REQUIRE(Root.IsRecording());
	REQUIRE_FALSE(Root.IsSampled());
	CHECK(Clock.NumReads - Before == 1);
	// Its claim took the same reading as its decision.
	CHECK(Provider.RequireSlot(Root.GetContext()).StartCycles == 0x123456789ull);
}

} // UE::Online::Trace
