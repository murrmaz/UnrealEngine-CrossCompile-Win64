// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "HAL/PlatformProcess.h"
#include "Containers/UnrealString.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

#include <type_traits>


// The OnlineTracing provider: which scopes it enables, and what a span in each becomes.

namespace UE::Online::Trace
{

namespace
{
	FTracingProviderConfig MakeProviderConfig(TArray<FString> Scopes)
	{
		FTracingProviderConfig Config;
		Config.EnabledScopes = MoveTemp(Scopes);
		return Config;
	}

	/** Installs the module's provider through its install path, enabling the test scope. */
	struct FInstalledProvider
	{
		explicit FInstalledProvider(const int32 MaxLiveSpans = FTracingBootConfig().MaxLiveSpans)
		{
			Install.Host.BootConfig.MaxLiveSpans = MaxLiveSpans;
			Install.StartupWithTestScope();
		}

		FTracingProvider& Get()
		{
			return Install.GetInstalledProvider();
		}

		TestUtils::FScopedTracingInstall Install;
	};

	/** An install whose one slot a live span holds, so every other span in an enabled scope is dropped. */
	struct FFullPoolInstall : FInstalledProvider
	{
		FFullPoolInstall()
			: FInstalledProvider(/*MaxLiveSpans*/ 1)
		{
			Filler = StartSpan(OnlineTracingTestScope, "Filler", { .Parent = FSpanParent::Root() });
			REQUIRE(Filler.IsRecording());
		}

		/** Ends before the install frees its provider. */
		FOwnedSpan Filler;
	};
}

TEST_CASE("Tracing provider - a net mode cache takes a named copy function, never a temporary one that would dangle", "[OnlineTracing][TracingProvider]")
{
	using FCopy = TFunction<void(FTracingNetModeTable&)>;
	static_assert(std::is_constructible_v<FTracingNetModeCache, const FCopy&>);
	static_assert(!std::is_constructible_v<FTracingNetModeCache, FCopy&&>);
	static_assert(!std::is_constructible_v<FTracingNetModeCache, FCopy>);
	SUCCEED();
}

TEST_CASE("Tracing provider - enables only the scopes its config names, ignoring case as configuration does", "[OnlineTracing][TracingProvider]")
{
	const FTracingProvider Named(MakeProviderConfig({ TEXT("OnlineTracing.Test") }));
	CHECK(Named.ShouldEnableScope(OnlineTracingTestScope));
	CHECK_FALSE(Named.ShouldEnableScope(OnlineTracingOtherTestScope));

	const FTracingProvider OtherCase(MakeProviderConfig({ TEXT("onlinetracing.TEST"), TEXT("Unknown.Scope") }));
	CHECK(OtherCase.ShouldEnableScope(OnlineTracingTestScope));
	CHECK_FALSE(OtherCase.ShouldEnableScope(OnlineTracingOtherTestScope));

	const FTracingProvider None(MakeProviderConfig({}));
	CHECK_FALSE(None.ShouldEnableScope(OnlineTracingTestScope));

	// A name that only starts or ends like a scope's does not enable it.
	const FTracingProvider Prefix(MakeProviderConfig({ TEXT("OnlineTracing.Tes"), TEXT("OnlineTracing.Tests") }));
	CHECK_FALSE(Prefix.ShouldEnableScope(OnlineTracingTestScope));
}

TEST_CASE("Tracing provider - installed, it enables the scopes it names and leaves the others disabled", "[OnlineTracing][TracingProvider]")
{
	FInstalledProvider Installed;
	CHECK(GetTraceProvider() == &Installed.Get());
	CHECK(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(OnlineTracingOtherTestScope.IsEnabled());
}

TEST_CASE("Tracing provider - a span in an enabled scope is dropped as a full pool drops it, and counted", "[OnlineTracing][TracingProvider]")
{
	FFullPoolInstall Installed;
	FTracingProvider& Provider = Installed.Get();
	REQUIRE(Provider.GetNumDroppedSpans() == 0);

	SECTION("under a sampled parent: a new span id in its trace, sampled")
	{
		const FSpanContext Parent = TestUtils::MakeContext(7, ETraceFlags::Sampled);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = Parent });
		CHECK_FALSE(Span.IsRecording());
		CHECK(Span.GetContext().IsValid());
		CHECK(Span.GetContext().GetTraceId() == Parent.GetTraceId());
		CHECK(Span.GetContext().GetSpanId() != Parent.GetSpanId());
		CHECK(Span.GetContext().IsSampled());
		CHECK_FALSE(Span.GetContext().IsRemote());
		CHECK(Provider.GetNumDroppedSpans() == 1);
	}

	SECTION("under an unsampled parent: a new span id in its trace, not sampled")
	{
		const FSpanContext Parent = TestUtils::MakeContext(8, ETraceFlags::None);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = Parent });
		CHECK(Span.GetContext().GetTraceId() == Parent.GetTraceId());
		CHECK(Span.GetContext().GetSpanId() != Parent.GetSpanId());
		CHECK_FALSE(Span.GetContext().IsSampled());
		CHECK(Provider.GetNumDroppedSpans() == 1);
	}

	SECTION("under a parent from an untrusted peer: its trace id, not sampled")
	{
		const FSpanContext Parent = TestUtils::MakeContext(9, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = Parent });
		CHECK_FALSE(Span.IsRecording());
		CHECK(Span.GetContext().GetTraceId() == Parent.GetTraceId());
		CHECK(Span.GetContext().GetSpanId() != Parent.GetSpanId());
		CHECK_FALSE(Span.GetContext().IsSampled());
		CHECK_FALSE(Span.GetContext().IsRemote());
		CHECK(Provider.GetNumDroppedSpans() == 1);
	}

	SECTION("at a root: a new trace, not sampled")
	{
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = FSpanParent::Root() });
		CHECK_FALSE(Span.IsRecording());
		CHECK(Span.GetContext().IsValid());
		CHECK(Span.GetContext().GetTraceId().IsValid());
		CHECK(Span.GetContext().GetSpanId().IsValid());
		CHECK_FALSE(Span.GetContext().IsSampled());
		CHECK(Provider.GetNumDroppedSpans() == 1);
	}
}

TEST_CASE("Tracing provider - a span in a disabled scope passes its parent's context through, and is not counted", "[OnlineTracing][TracingProvider]")
{
	FInstalledProvider Installed;
	const FSpanContext Parent = TestUtils::MakeContext(10, ETraceFlags::Sampled);
	const FOwnedSpan Child = StartSpan(OnlineTracingOtherTestScope, "PassedThrough", { .Parent = Parent });
	CHECK(TestUtils::IsSameContext(Child.GetContext(), Parent));
	const FOwnedSpan Root = StartSpan(OnlineTracingOtherTestScope, "PassedThrough", { .Parent = FSpanParent::Root() });
	CHECK_FALSE(Root.GetContext().IsValid());
	CHECK(Installed.Get().GetNumDroppedSpans() == 0);
}

TEST_CASE("Tracing provider - dropped spans never share an id, and roots never share a trace", "[OnlineTracing][TracingProvider]")
{
	FFullPoolInstall Installed;
	const FSpanContext Parent = TestUtils::MakeContext(11, ETraceFlags::Sampled);
	TSet<FString> SpanIds;
	TSet<FString> TraceIds;
	constexpr int32 NumSpans = 1000;
	for (int32 Index = 0; Index < NumSpans; ++Index)
	{
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = Parent });
		SpanIds.Add(LexToString(Child.GetContext().GetSpanId()));
		const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = FSpanParent::Root() });
		SpanIds.Add(LexToString(Root.GetContext().GetSpanId()));
		TraceIds.Add(LexToString(Root.GetContext().GetTraceId()));
	}
	CHECK(SpanIds.Num() == 2 * NumSpans);
	CHECK(TraceIds.Num() == NumSpans);
	CHECK_FALSE(SpanIds.Contains(LexToString(Parent.GetSpanId())));
	CHECK(Installed.Get().GetNumDroppedSpans() == 2 * NumSpans);
}

TEST_CASE("Tracing provider - keeps its boot config clamped, with one Warning per clamped cap", "[OnlineTracing][TracingProvider]")
{
	FTracingProviderConfig Config;
	Config.Boot.MaxLiveSpans = 70000;
	TestUtils::FScopedWarningCapture Warnings;
	const FTracingProvider Provider(MoveTemp(Config));
	CHECK(Provider.GetBootConfig().MaxLiveSpans == FTracingBootConfig::LiveSpansRange.Max);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.MaxLiveSpans], Given=[70000], Used=[65535]")) == 1);
}

TEST_CASE("Tracing provider - dropped spans started on several threads at once never share an id", "[OnlineTracing][TracingProvider][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	FFullPoolInstall Installed;
	const FSpanContext Parent = TestUtils::MakeContext(12, ETraceFlags::Sampled);
	constexpr int32 NumThreads = 4;
	constexpr int32 NumSpansPerThread = 10000;
	TArray<FString> SpanIds[NumThreads];
	TestUtils::FStartBarrier Barrier(NumThreads + 1);
	{
		TArray<TestUtils::FJoinedThread> Threads;
		for (int32 ThreadIndex = 0; ThreadIndex < NumThreads; ++ThreadIndex)
		{
			Threads.Emplace([&Barrier, &Parent, &SpanIds, ThreadIndex]()
			{
				Barrier.Arrive();
				TArray<FString>& Ids = SpanIds[ThreadIndex];
				Ids.Reserve(NumSpansPerThread);
				for (int32 Index = 0; Index < NumSpansPerThread; ++Index)
				{
					// Half are children of a sampled parent, half are roots.
					const FSpanParent SpanParent = Index % 2 == 0 ? FSpanParent(Parent) : FSpanParent::Root();
					const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Dropped", { .Parent = SpanParent });
					Ids.Add(LexToString(Span.GetContext().GetSpanId()));
				}
			});
		}
		Barrier.Arrive();
		for (TestUtils::FJoinedThread& Thread : Threads)
		{
			Thread.Join();
		}
	}
	REQUIRE(Barrier.AllArrived());
	TSet<FString> Unique;
	for (const TArray<FString>& Ids : SpanIds)
	{
		Unique.Append(Ids);
	}
	CHECK(Unique.Num() == NumThreads * NumSpansPerThread);
	CHECK_FALSE(Unique.Contains(LexToString(Parent.GetSpanId())));
	CHECK(Installed.Get().GetNumDroppedSpans() == static_cast<uint64>(NumThreads * NumSpansPerThread));
}

TEST_CASE("TracingProvider: a net-mode name never reads past its text", "[OnlineTracing][TracingProvider]")
{
	FTracingNetModeName Name;
	Name.Text[0] = 'A';
	Name.Len = FTracingNetModeName::MaxBytes + 8;
	CHECK(Name.ToView().Len() == FTracingNetModeName::MaxBytes);
	Name.Len = -3;
	CHECK(Name.ToView().Len() == 0);
	Name.Len = 1;
	CHECK(Name.ToView() == "A");
}

} // UE::Online::Trace
