// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "HAL/PlatformProcess.h"
#include "LogTestUtils.h"
#include "Logging/StructuredLog.h"
#include "Math/NumericLimits.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracingMacros.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingSampling.h"
#include "Online/Trace/TracingStats.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

#include <atomic>
#include <initializer_list>

// The per-thread counter blocks: one counter per cause, the overflow block, the scope rows and the drain's counts.

namespace
{
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope1, "OnlineTracing.Counter1");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope2, "OnlineTracing.Counter2");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope3, "OnlineTracing.Counter3");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope4, "OnlineTracing.Counter4");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope5, "OnlineTracing.Counter5");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope6, "OnlineTracing.Counter6");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope7, "OnlineTracing.Counter7");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope8, "OnlineTracing.Counter8");
	UE_ONLINE_TRACE_DEFINE_SCOPE(CounterTestScope9, "OnlineTracing.Counter9");
}

namespace UE::Online::Trace
{

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CounterNote, "counter.note", None, Identifier, 4096);

	/** Receives snapshots and keeps nothing. */
	struct FNullSink final : ISpanSnapshotSink
	{
		virtual ETracingSink GetSink() const override
		{
			return ETracingSink::Otlp;
		}

		virtual void ReceiveSnapshots(const TConstArrayView<FSpanSnapshot> Snapshots) override
		{
		}
	};

	FOwnedSpan StartCountedRoot(const FSpanName Name = "Counters.Root")
	{
		return StartSpan(OnlineTracingTestScope, Name, { .Parent = FSpanParent::Root() });
	}

	/** Every counter but the ones named is 0. */
	void CheckOthersZero(const FTracingCounterTotals& Totals, const std::initializer_list<ETracingCounter> Named)
	{
		for (int32 Index = 0; Index < NumTracingCounters; ++Index)
		{
			const ETracingCounter Counter = static_cast<ETracingCounter>(Index);
			bool bNamed = false;
			for (const ETracingCounter Each : Named)
			{
				bNamed |= Each == Counter;
			}
			if (!bNamed)
			{
				CAPTURE(LexToString(Counter));
				CHECK(Totals.Get(Counter) == 0);
			}
		}
	}
}

/** Writes rows as a reader may see them part way through a claim: the counts in, the row's id not yet. */
struct FTracingCountersTestAccess
{
	static void CountInFreeRow(FTracingCounters& Counters, const uint64 Started)
	{
		Counters.Blocks[0].ScopeRows[0].Started.store(Started, std::memory_order_relaxed);
	}

	static void CountInUnnamedDrainRow(FTracingCounters& Counters, const int32 Index, const uint64 Sampled)
	{
		Counters.ScopeDrainCounts[Index].Sampled.store(Sampled, std::memory_order_relaxed);
	}

	/** Sets the index the next block claim starts from, as if that many claims had been made. */
	static void SetNextBlock(FTracingCounters& Counters, const uint32 Next)
	{
		Counters.NextBlock.store(Next, std::memory_order_relaxed);
	}

	static uint32 GetNextBlock(const FTracingCounters& Counters)
	{
		return Counters.NextBlock.load(std::memory_order_relaxed);
	}

	/** Claims a block as a thread's first count under a provider does; its index, NumBlocks for the overflow block. */
	static int32 ClaimBlockIndex(FTracingCounters& Counters)
	{
		return static_cast<int32>(&Counters.ClaimBlock() - Counters.Blocks.Get());
	}
};

TEST_CASE("Counters - block claims stop at the last per-thread block, so later claims take the overflow block and the index never wraps to a live thread's", "[OnlineTracing][Counters]")
{
	FTracingCounters Counters(8);
	constexpr int32 NumBlocks = FTracingCounters::NumBlocks;
	// Just below the limit: the last per-thread block, then the overflow block, which every later claim takes too.
	FTracingCountersTestAccess::SetNextBlock(Counters, NumBlocks - 1);
	CHECK(FTracingCountersTestAccess::ClaimBlockIndex(Counters) == NumBlocks - 1);
	CHECK(FTracingCountersTestAccess::ClaimBlockIndex(Counters) == NumBlocks);
	CHECK(FTracingCountersTestAccess::ClaimBlockIndex(Counters) == NumBlocks);
	CHECK(FTracingCountersTestAccess::GetNextBlock(Counters) == static_cast<uint32>(NumBlocks));
	// At the top of the index's range, as after 2^32 claims: a claim takes the overflow block, never block 0.
	for (const uint32 Next : { TNumericLimits<uint32>::Max() - 1, TNumericLimits<uint32>::Max() })
	{
		CAPTURE(Next);
		FTracingCountersTestAccess::SetNextBlock(Counters, Next);
		CHECK(FTracingCountersTestAccess::ClaimBlockIndex(Counters) == NumBlocks);
		CHECK(FTracingCountersTestAccess::ClaimBlockIndex(Counters) == NumBlocks);
		CHECK(FTracingCountersTestAccess::GetNextBlock(Counters) == Next);
	}
	CHECK(Counters.Sum().NumOverflowThreads == 6);
}

TEST_CASE("Counters - a stats read skips a row whose scope id is not yet set, so a claim's first counts never land in the other row", "[OnlineTracing][Counters]")
{
	FTracingCounters Counters(8);
	FTracingCountersTestAccess::CountInFreeRow(Counters, 5);
	FTracingCountersTestAccess::CountInUnnamedDrainRow(Counters, 3, 2);
	TArray<FTracingScopeCounts> ById;
	ById.SetNum(8);
	TArray<FScopeNameId> IdsById;
	IdsById.SetNum(8);
	Counters.SumScopes(ById, IdsById);
	CHECK(ById[0].Started == 0);
	CHECK(ById[3].Sampled == 0);
	CHECK_FALSE(IdsById[3].IsValid());
}

TEST_CASE("Counters - a sampled root counts started, recorded, sampled and kept, and nothing else", "[OnlineTracing][Counters]")
{
	TestUtils::FScopedPoolProvider Provider;
	StartCountedRoot().End();
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Started) == 1);
	CHECK(Totals.Get(ETracingCounter::Recorded) == 1);
	CHECK(Totals.Get(ETracingCounter::Sampled) == 1);
	CHECK(Totals.Get(ETracingCounter::Kept) == 1);
	CheckOthersZero(Totals, { ETracingCounter::Started, ETracingCounter::Recorded, ETracingCounter::Sampled, ETracingCounter::Kept });
	CHECK(Totals.GetRecordedLessFreed() == 1);
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().GetRecordedLessFreed() == 0);
}

TEST_CASE("Counters - a sampled start counts as kept, and so does its scope's drained kept count", "[OnlineTracing][Counters]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config) { Config.Sampler = &Always; });
	StartCountedRoot().End();
	Provider.Pump();
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Sampled) == 1);
	CHECK(Totals.Get(ETracingCounter::Kept) == 1);
	const TArray<FTracingScopeCounts> Scopes = Provider.Get().GetScopeCounts();
	const FTracingScopeCounts* const Test = Scopes.FindByPredicate([](const FTracingScopeCounts& Each) { return Each.Scope.Equals(ANSITEXTVIEW("OnlineTracing.Test")); });
	REQUIRE(Test != nullptr);
	CHECK(Test->Sampled == 1);
	CHECK(Test->Kept == 1);
}

TEST_CASE("Counters - a kept unsampled root counts kept, and an unsampled root outside the failure watch counts not sampled", "[OnlineTracing][Counters]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Never;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 1.0f;
	});
	StartCountedRoot().End();
	// An enabled scope outside the failure watch, beside a watched one: its unsampled root counts not sampled.
	StartSpan(OnlineTracingOtherTestScope, "Counters.Other", { .Parent = FSpanParent::Root() }).End();
	FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Recorded) == 1);
	CHECK(Totals.Get(ETracingCounter::Kept) == 1);
	CHECK(Totals.Get(ETracingCounter::Sampled) == 0);
	CHECK(Totals.Get(ETracingCounter::NotSampled) == 1);

	// With no failure watch at all, a root and an unsampled trusted parent's child count not sampled.
	Provider.Remake([&Never](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Never;
	});
	StartCountedRoot().End();
	// An unsampled trusted parent is not sampled either.
	StartSpan(OnlineTracingTestScope, "Counters.Remote", { .Parent = TestUtils::MakeContext(41, ETraceFlags::None, ESpanContextOrigin::TrustedRemote) }).End();
	Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Started) == 2);
	CHECK(Totals.Get(ETracingCounter::NotSampled) == 2);
	CheckOthersZero(Totals, { ETracingCounter::Started, ETracingCounter::NotSampled });
}

TEST_CASE("Counters - a full pool counts each drop, and the child of a parent that records nothing counts its own cause", "[OnlineTracing][Counters]")
{
	TestUtils::FScopedPoolProvider Provider(1);
	{
		FOwnedSpan Held = StartCountedRoot("Counters.Held");
		REQUIRE(Held.IsRecording());
		FOwnedSpan Dropped = StartCountedRoot("Counters.Dropped");
		CHECK_FALSE(Dropped.IsRecording());
		FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Counters.Child", { .Parent = Dropped });
		CHECK_FALSE(Child.IsRecording());
	}
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Started) == 3);
	// Only the held root records, sampled and so kept; the refused one counts neither.
	CHECK(Totals.Get(ETracingCounter::Recorded) == 1);
	CHECK(Totals.Get(ETracingCounter::Sampled) == 1);
	CHECK(Totals.Get(ETracingCounter::Kept) == 1);
	CHECK(Totals.Get(ETracingCounter::PoolFull) == 1);
	CHECK(Totals.Get(ETracingCounter::ParentNotRecording) == 1);
	CHECK(Provider.Get().GetNumDroppedSpans() == 1);
	CheckOthersZero(Totals, { ETracingCounter::Started, ETracingCounter::Recorded, ETracingCounter::Sampled, ETracingCounter::Kept, ETracingCounter::PoolFull,
		ETracingCounter::ParentNotRecording });
}

TEST_CASE("Counters - each volume cap counts the sampled decisions it refuses", "[OnlineTracing][Counters]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FScopedPoolProvider Provider([&Clock](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Boot.MaxSampledRootsPerSecond = 1;
		Config.Boot.MaxRemoteSampledSpansPerSecond = 1;
	});
	StartCountedRoot().End();
	StartCountedRoot().End();
	const FSpanContext Trusted = TestUtils::MakeContext(42, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote);
	StartSpan(OnlineTracingTestScope, "Counters.Remote", { .Parent = Trusted }).End();
	StartSpan(OnlineTracingTestScope, "Counters.Remote", { .Parent = Trusted }).End();
	StartSpan(OnlineTracingTestScope, "Counters.Remote", { .Parent = Trusted }).End();
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::SampledRootsCap) == 1);
	CHECK(Totals.Get(ETracingCounter::RemoteSampledCap) == 2);
	CHECK(Totals.Get(ETracingCounter::NotSampled) == 0);
	CHECK(Totals.Get(ETracingCounter::Recorded) == 2);
	CHECK(Provider.Get().GetNumCapRefusals() == 3);
}

TEST_CASE("Counters - a quota and the reserve count their refusals apart", "[OnlineTracing][Counters]")
{
	{
		TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
		{
			Config.ScopeQuotas = { { TEXT("OnlineTracing.Test"), 1 } };
		});
		FOwnedSpan Held = StartCountedRoot("Counters.Held");
		REQUIRE(Held.IsRecording());
		Provider.Pump();
		StartCountedRoot("Counters.OverQuota").End();
		Held.End();
		const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
		CHECK(Totals.Get(ETracingCounter::Quota) == 1);
		CHECK(Totals.Get(ETracingCounter::Reserve) == 0);
		CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	}
	{
		TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
		{
			Config.Boot.MaxLiveSpans = 2;
			Config.FailureWatchReserve = 1;
		});
		FOwnedSpan Held = StartCountedRoot("Counters.Held");
		REQUIRE(Held.IsRecording());
		Provider.Pump();
		StartCountedRoot("Counters.ReserveOnly").End();
		Held.End();
		const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
		CHECK(Totals.Get(ETracingCounter::Reserve) == 1);
		CHECK(Totals.Get(ETracingCounter::Quota) == 0);
		CHECK(Provider.Get().GetNumQuotaDrops() == 1);
	}
}

TEST_CASE("Counters - a start from code the drain runs counts as suppressed, and a refused keep roll counts apart", "[OnlineTracing][Counters]")
{
	TestUtils::FSettableClock Clock;
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Clock, &Never](FTracingProviderConfig& Config)
	{
		Config.Clock = &Clock;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = 0;
	});
	{
		FTracingSuppressionScope Suppressed;
		FOwnedSpan Span = StartCountedRoot("Counters.Suppressed");
		CHECK_FALSE(Span.IsRecording());
	}
	StartCountedRoot("Counters.Refused").End();
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Started) == 2);
	CHECK(Totals.Get(ETracingCounter::Suppressed) == 1);
	CHECK(Totals.Get(ETracingCounter::KeepRefused) == 1);
	CHECK(Totals.Get(ETracingCounter::Kept) == 0);
	CHECK(Totals.Get(ETracingCounter::Recorded) == 1);
	CHECK(Provider.Get().GetNumKeepRefusals() == 1);
}

TEST_CASE("Counters - a string value cut by the span's room counts once per cut", "[OnlineTracing][Counters]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxValueBytesPerSpan = 6;
	});
	FOwnedSpan Span = StartCountedRoot();
	UE_ONLINE_TRACE_SET_ATTR(Span, CounterNote, "four");
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingCounter::SpanRoomCut) == 0);
	UE_ONLINE_TRACE_SET_ATTR(Span, CounterNote, "eleven text");
	CHECK(Provider.Get().GetCounterTotals().Get(ETracingCounter::SpanRoomCut) == 1);
	Span.End();
}

TEST_CASE("Counters - the drain counts what it drains to sinks, frees with no sink, frees under a backlog and discards after a fork", "[OnlineTracing][Counters]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 4;
		Config.BacklogPercent = 25;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 0.0f;
	});
	StartCountedRoot().End();
	Provider.Pump();
	FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::FreedNoSink) == 1);
	CHECK(Totals.Get(ETracingDrainCounter::Drained) == 0);

	FNullSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	StartCountedRoot().End();
	Provider.Pump();
	Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::Drained) == 1);

	// Three unsampled, unkept spans over a limit of one: the backlog frees two unseen.
	for (int32 Index = 0; Index < 3; ++Index)
	{
		StartCountedRoot().End();
	}
	Provider.Pump();
	Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::BacklogFreed) == 2);
	CHECK(Totals.Get(ETracingDrainCounter::Drained) == 2);

	FOwnedSpan BeforeFork = StartCountedRoot("Counters.BeforeFork");
	Provider.GetPool().BumpProcessEpoch();
	BeforeFork.End();
	Provider.Pump();
	Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingDrainCounter::ForkDiscarded) == 1);
	CHECK(Totals.Get(ETracingCounter::Recorded) == 6);
	CHECK(Totals.GetRecordedLessFreed() == 0);
}

TEST_CASE("Counters - 65 threads claim the 64 blocks and one counts in the shared overflow block, and every start is summed", "[OnlineTracing][Counters][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedPoolProvider Provider(128);
	for (int32 Index = 0; Index < 65; ++Index)
	{
		CAPTURE(Index);
		TestUtils::FJoinedThread Thread([]()
		{
			StartCountedRoot("Counters.Thread").End();
		});
		Thread.Join();
		CHECK(Provider.Get().GetCounterTotals().NumOverflowThreads == (Index < 64 ? 0u : 1u));
	}
	const FTracingCounterTotals Totals = Provider.Get().GetCounterTotals();
	CHECK(Totals.Get(ETracingCounter::Started) == 65);
	CHECK(Totals.Get(ETracingCounter::Recorded) == 65);
	CHECK(Totals.NumOverflowThreads == 1);
	// A thread that exits leaves its counts: draining them frees what each recorded.
	Provider.Pump();
	CHECK(Provider.Get().GetCounterTotals().GetRecordedLessFreed() == 0);
	CHECK(Provider.Get().GetCounterBytes() >= 65 * sizeof(uint64) * NumTracingCounters);
}

TEST_CASE("Counters - a ninth scope on one thread counts in its block's other row, and the drain adds sampled and kept per scope", "[OnlineTracing][Counters]")
{
	FTraceScope* const Scopes[] = { &CounterTestScope1, &CounterTestScope2, &CounterTestScope3, &CounterTestScope4, &CounterTestScope5,
		&CounterTestScope6, &CounterTestScope7, &CounterTestScope8, &CounterTestScope9 };
	TestUtils::FScopedPoolProvider Provider([&Scopes](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 64;
		for (const FTraceScope* const Scope : Scopes)
		{
			Config.EnabledScopes.Add(FString(Scope->GetName()));
		}
	});
	for (int32 Index = 0; Index < 9; ++Index)
	{
		for (int32 Repeat = 0; Repeat <= Index; ++Repeat)
		{
			StartSpan(*Scopes[Index], "Counters.Scoped", { .Parent = FSpanParent::Root() }).End();
		}
	}
	Provider.Pump();
	const TArray<FTracingScopeCounts> Counts = Provider.Get().GetScopeCounts();
	for (int32 Index = 0; Index < 8; ++Index)
	{
		CAPTURE(Index);
		const FAnsiStringView Name = Scopes[Index]->GetName();
		const FTracingScopeCounts* const Found = Counts.FindByPredicate([Name](const FTracingScopeCounts& Each) { return Each.Scope == Name; });
		REQUIRE(Found != nullptr);
		CHECK(Found->Started == static_cast<uint64>(Index + 1));
		CHECK(Found->Recorded == static_cast<uint64>(Index + 1));
		CHECK(Found->Sampled == static_cast<uint64>(Index + 1));
		CHECK(Found->Kept == static_cast<uint64>(Index + 1));
	}
	const FTracingScopeCounts* const Other = Counts.FindByPredicate([](const FTracingScopeCounts& Each) { return Each.Scope == ANSITEXTVIEW("(other)"); });
	REQUIRE(Other != nullptr);
	CHECK(Other->Started == 9);
	CHECK(Other->Recorded == 9);
	// Sampled and kept come from the drain, which sees every recorded span's scope, the ninth's included.
	const FAnsiStringView NinthName = CounterTestScope9.GetName();
	const FTracingScopeCounts* const Ninth = Counts.FindByPredicate([NinthName](const FTracingScopeCounts& Each) { return Each.Scope == NinthName; });
	REQUIRE(Ninth != nullptr);
	CHECK(Ninth->Started == 0);
	CHECK(Ninth->Sampled == 9);
	CHECK(Ninth->Kept == 9);
}

TEST_CASE("Counters - the counter blocks are whole cache lines, and their bytes at the default caps are reported beside the pool's", "[OnlineTracing][Counters][Layout]")
{
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = FTracingBootConfig().MaxLiveSpans;
	});
	CHECK(sizeof(FTracingCounterBlock) % PLATFORM_CACHE_LINE_SIZE == 0);
	CHECK(alignof(FTracingCounterBlock) == PLATFORM_CACHE_LINE_SIZE);
	const SIZE_T CounterBytes = Provider.Get().GetCounterBytes();
	CHECK(CounterBytes >= (FTracingCounters::NumBlocks + 1) * sizeof(FTracingCounterBlock));
	// The stats' per-scope storage and the redactor's table, reported beside the counter blocks.
	const SIZE_T StatsBytes = Provider.Get().GetStatsBytes();
	const SIZE_T RedactorBytes = Provider.Get().GetRedactorBytes();
	const SIZE_T NumScopeIds = static_cast<SIZE_T>(Provider.GetRegistry().GetMaxEntries(ETraceNamePartition::ScopeName)) + 1;
	const SIZE_T NumKeyIds = static_cast<SIZE_T>(Provider.GetRegistry().GetMaxEntries(ETraceNamePartition::AttributeKey)) + 1;
	CHECK(StatsBytes >= NumScopeIds * (sizeof(FTracingScopeCounts) + sizeof(FScopeNameId)));
	CHECK(RedactorBytes == NumKeyIds * NumTracingSinks * sizeof(uint32));
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "sizes_at_default_caps", "StatsBytes=[{stats_bytes}], RedactorBytes=[{redactor_bytes}]", static_cast<uint64>(StatsBytes), static_cast<uint64>(RedactorBytes));
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "sizes_at_default_caps", "CounterBytes=[{counter_bytes}], CounterBlockBytes=[{block_bytes}], Blocks=[{blocks}], FixedBytes=[{fixed_bytes}], SpanRecordBytes=[{record_bytes}], SpanContextBytes=[{context_bytes}], AttributeKeyBytes=[{key_bytes}]",
		static_cast<uint64>(CounterBytes), static_cast<uint64>(sizeof(FTracingCounterBlock)), FTracingCounters::NumBlocks + 1, static_cast<uint64>(Provider.Get().GetCappedBytes()),
		static_cast<uint64>(sizeof(FSpanRecord)), static_cast<uint64>(sizeof(FSpanContext)), static_cast<uint64>(sizeof(FAttributeKey)));
}

} // UE::Online::Trace
