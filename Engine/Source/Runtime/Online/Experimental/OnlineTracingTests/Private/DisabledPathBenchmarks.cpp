// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Algo/Find.h"
#include "Containers/Array.h"
#include "Containers/StringConv.h"
#include "Containers/UnrealString.h"
#include "LogTestUtils.h"
#include "Logging/StructuredLog.h"
#include "Misc/ScopeExit.h"
#include "Online/Trace/OnlineTracing.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TraceProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "Templates/Tuple.h"

THIRD_PARTY_INCLUDES_START
#include "catch2/benchmark/catch_benchmark.hpp"
#include "catch2/benchmark/catch_chronometer.hpp"
#include "catch2/reporters/catch_reporter_event_listener.hpp"
#include "catch2/reporters/catch_reporter_registrars.hpp"
THIRD_PARTY_INCLUDES_END

// The cost of each call site in a disabled scope, or on a span that is not recording, against its budget over an
// empty loop. Run by hand when a change touches code a disabled call site runs: build OnlineTracingTests in Test and
// run it with "[Benchmark]" --log. Each site's line gives its own budget and whether it is within; none fails the run.

namespace UE::Online::Trace::Benchmark
{

namespace
{
	/** Sites run per measured call, so the clock's resolution is far below one call. */
	constexpr int32 NumSitesPerRun = 1000;

	/** A write site, the anonymous span or a start with an explicit parent, over the empty loop, in nanoseconds. */
	constexpr double DefaultBudgetNs = 2.0;

	/** A start that reads the thread's current context, and ACTIVATE, which makes the same exported calls. */
	constexpr double CurrentContextBudgetNs = 5.0;

	/** The span and parent a site reads, as instrumented code reads them from its own members. */
	struct FSiteInputs
	{
		FOwnedSpan Span;
		FSpanContext Parent;
	};

	/** Read once per site, so the compiler cannot hoist a site's loads out of the loop. */
	FSiteInputs* volatile GSiteInputs = nullptr;

	/** The mean time of one measured call, in nanoseconds, with its benchmark's name, in the order they ran. */
	TArray<TTuple<FString, double>>& GetMeasuredMeans()
	{
		static TArray<TTuple<FString, double>> Means;
		return Means;
	}

	/** The measured mean for the benchmark with exactly this name, or null. */
	const double* FindMeasuredMean(const TCHAR* const Name)
	{
		const TTuple<FString, double>* const Found = Algo::FindByPredicate(GetMeasuredMeans(), [Name](const TTuple<FString, double>& Mean)
		{
			return Mean.Get<0>().Equals(Name, ESearchCase::CaseSensitive);
		});
		return Found ? &Found->Get<1>() : nullptr;
	}

	/** Times NumSitesPerRun runs of Site, each reading the inputs afresh. Site returns a value the loop keeps. */
	template <typename SiteType>
	void MeasureSites(Catch::Benchmark::Chronometer& Meter, SiteType Site)
	{
		Meter.measure([&Site]()
		{
			int32 Kept = 0;
			for (int32 Index = 0; Index < NumSitesPerRun; ++Index)
			{
				const FSiteInputs* const Inputs = GSiteInputs;
				Kept += Site(*Inputs, Index);
			}
			return Kept;
		});
	}

	/** Collects each benchmark's mean as it ends, so the test can report ratios. */
	class FMeanListener final : public Catch::EventListenerBase
	{
	public:
		using Catch::EventListenerBase::EventListenerBase;

		virtual void benchmarkEnded(const Catch::BenchmarkStats<>& Stats) override
		{
			GetMeasuredMeans().Emplace(FString(UTF8_TO_TCHAR(Stats.info.name.c_str())), Stats.mean.point.count());
		}
	};

	/** A measured site and its own budget. */
	struct FSite
	{
		const TCHAR* Name;
		double BudgetNs = DefaultBudgetNs;
	};

	const TCHAR* const EmptyLoop = TEXT("empty loop");
	const FSite Sites[] =
	{
		{ TEXT("SET_ATTR on a disabled span") },
		{ TEXT("SET_ATTR_SAMPLED on a disabled span") },
		{ TEXT("ADD_EVENT with an attribute on a disabled span") },
		{ TEXT("SET_OK on a disabled span") },
		{ TEXT("SET_ERROR on a disabled span") },
		{ TEXT("IS_RECORDING on a disabled span") },
		{ TEXT("ACTIVATE of a span that is not recording"), CurrentContextBudgetNs },
		{ TEXT("anonymous SPAN in a disabled scope") },
		{ TEXT("StartSpan with an explicit parent in a disabled scope") },
		{ TEXT("StartSpan with the current span as parent in a disabled scope"), CurrentContextBudgetNs },
		{ TEXT("SCOPED_SPAN in a disabled scope"), CurrentContextBudgetNs },
	};
}

} // UE::Online::Trace::Benchmark

CATCH_REGISTER_LISTENER(UE::Online::Trace::Benchmark::FMeanListener)

namespace UE::Online::Trace::Benchmark
{

TEST_CASE("Benchmark - call sites in a disabled scope against an empty loop", "[OnlineTracing][Benchmark][.]")
{
	// Measures and logs each site's cost against the budget; it does not fail when a site is over it.
	REQUIRE(GetTraceProvider() == nullptr);
	REQUIRE_FALSE(OnlineTracingTestScope.IsEnabled());

	FSiteInputs Inputs;
	Inputs.Parent = TestUtils::MakeContext(1, ETraceFlags::Sampled);
	Inputs.Span = StartSpan(OnlineTracingTestScope, "Benchmark.Disabled", { .Parent = Inputs.Parent });
	REQUIRE(Inputs.Span.IsValid());
	REQUIRE(Inputs.Span.IsSampled());
	REQUIRE_FALSE(Inputs.Span.IsRecording());
	GSiteInputs = &Inputs;
	ON_SCOPE_EXIT
	{
		GSiteInputs = nullptr;
	};
	GetMeasuredMeans().Reset();

	BENCHMARK_ADVANCED("empty loop")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			return 0;
		});
	};

	BENCHMARK_ADVANCED("SET_ATTR on a disabled span")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_SET_ATTR(Site.Span, TestAttributes::Count, Index);
			return 0;
		});
	};

	BENCHMARK_ADVANCED("SET_ATTR_SAMPLED on a disabled span")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Site.Span, TestAttributes::Count, Index);
			return 0;
		});
	};

	BENCHMARK_ADVANCED("ADD_EVENT with an attribute on a disabled span")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_ADD_EVENT(Site.Span, "benchmark.event", TestAttributes::Count, Index);
			return 0;
		});
	};

	BENCHMARK_ADVANCED("SET_OK on a disabled span")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_SET_OK(Site.Span);
			return 0;
		});
	};

	BENCHMARK_ADVANCED("SET_ERROR on a disabled span")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_SET_ERROR(Site.Span, "benchmark.error");
			return 0;
		});
	};

	BENCHMARK_ADVANCED("IS_RECORDING on a disabled span")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			return UE_ONLINE_TRACE_IS_RECORDING(Site.Span) ? 1 : 0;
		});
	};

	BENCHMARK_ADVANCED("ACTIVATE of a span that is not recording")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_ACTIVATE(Site.Span);
			return 0;
		});
	};

	// The sites that take the current span as parent run under an activated span, as instrumented code usually does.
	const FSpanActivation Current(Inputs.Parent);
	REQUIRE(GetCurrentSpanContext() == Inputs.Parent);

	BENCHMARK_ADVANCED("anonymous SPAN in a disabled scope")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_SPAN(OnlineTracingTestScope, "Benchmark.Anonymous");
			return 0;
		});
	};

	BENCHMARK_ADVANCED("StartSpan with an explicit parent in a disabled scope")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			const FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Benchmark.Explicit", { .Parent = Site.Parent });
			return Span.IsSampled() ? 1 : 0;
		});
	};

	BENCHMARK_ADVANCED("StartSpan with the current span as parent in a disabled scope")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			const FOwnedSpan Span = UE_ONLINE_TRACE_START_SPAN(OnlineTracingTestScope, "Benchmark.Implicit");
			return Span.IsSampled() ? 1 : 0;
		});
	};

	BENCHMARK_ADVANCED("SCOPED_SPAN in a disabled scope")(Catch::Benchmark::Chronometer Meter)
	{
		MeasureSites(Meter, [](const FSiteInputs& Site, const int32 Index)
		{
			UE_ONLINE_TRACE_SCOPED_SPAN(Span, OnlineTracingTestScope, "Benchmark.Scoped");
			return Span.GetContext().IsSampled() ? 1 : 0;
		});
	};

	GSiteInputs = nullptr;

	// With --skip-benchmarks Catch2 runs no benchmark body, so there is nothing to report.
	if (GetMeasuredMeans().IsEmpty())
	{
		SKIP("The benchmarks were skipped.");
	}
	const double* const EmptyLoopMean = FindMeasuredMean(EmptyLoop);
	REQUIRE(EmptyLoopMean != nullptr);
	const double EmptyLoopNs = *EmptyLoopMean;
	const double EmptyLoopNsPerSite = EmptyLoopNs / NumSitesPerRun;
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b1_site", "Site=[{site}], NsPerSite=[{ns_per_site}]", EmptyLoop, EmptyLoopNsPerSite);
	int32 NumOverBudget = 0;
	for (const FSite& Site : Sites)
	{
		const double* const SiteMean = FindMeasuredMean(Site.Name);
		REQUIRE(SiteMean != nullptr);
		const double SiteNs = *SiteMean;
		const double NsPerSite = SiteNs / NumSitesPerRun;
		const double NsOverEmptyLoop = (SiteNs - EmptyLoopNs) / NumSitesPerRun;
		const double Ratio = SiteNs / EmptyLoopNs;
		const bool bWithinBudget = NsOverEmptyLoop <= Site.BudgetNs;
		UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b1_site", "Site=[{site}], NsPerSite=[{ns_per_site}], NsOverEmptyLoop=[{ns_over_empty_loop}], Ratio=[{ratio}], Budget=[{budget}], Within=[{within}]",
			Site.Name, NsPerSite, NsOverEmptyLoop, Ratio, Site.BudgetNs, bWithinBudget);
		NumOverBudget += bWithinBudget ? 0 : 1;
	}
	// One line to read first; an over-budget site fails no run, so it stays at Display.
	const int32 NumSites = UE_ARRAY_COUNT(Sites);
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "b1_summary", "Sites=[{sites}], OverBudget=[{over_budget}]", NumSites, NumOverBudget);
}

} // UE::Online::Trace::Benchmark
