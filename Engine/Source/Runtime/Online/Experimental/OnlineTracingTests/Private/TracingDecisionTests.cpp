// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Misc/StringBuilder.h"
#include "CoreTypes.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/Traceparent.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingSampling.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"

// Who records: each start's decision, Drop, RecordOnly or RecordAndSample, made before a slot is claimed.

#include <limits>

namespace UE::Online::Trace
{

namespace
{
	/** Counts the snapshots it receives, and the sampled ones among them. */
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
				NumSampled += Snapshot.Flags == ETraceFlags::Sampled ? 1 : 0;
				SpanIds.Add(Snapshot.SpanId);
			}
			NumReceived += Snapshots.Num();
		}

		int32 NumReceived = 0;
		int32 NumSampled = 0;
		TArray<FSpanId> SpanIds;
	};

	/** A trace id whose rightmost 56 bits are RandomPart. */
	FTraceId MakeTraceId(const uint64 RandomPart, const uint8 High = 0x5A)
	{
		uint8 Bytes[FTraceId::NumBytes] = {};
		Bytes[0] = High;
		for (int32 Index = 0; Index < 7; ++Index)
		{
			Bytes[FTraceId::NumBytes - 1 - Index] = static_cast<uint8>(RandomPart >> (8 * Index));
		}
		return FTraceId(Bytes);
	}

	/** A provider whose roots the sampler decides. */
	TFunction<void(FTracingProviderConfig&)> WithSampler(ITracingSampler& Sampler)
	{
		return [&Sampler](FTracingProviderConfig& Config) { Config.Sampler = &Sampler; };
	}
}

TEST_CASE("Sampler - a trace id's rightmost 56 bits against rate x 2^56: rate 0 samples none, rate 1 all, and a lower rate keeps a subset", "[OnlineTracing][Sampler]")
{
	constexpr uint64 Top = (uint64(1) << 56) - 1;
	CHECK(FTraceIdRatioSampler::GetThreshold(0.0) == 0);
	CHECK(FTraceIdRatioSampler::GetThreshold(1.0) == uint64(1) << 56);
	CHECK(FTraceIdRatioSampler::GetThreshold(0.5) == uint64(1) << 55);
	CHECK(FTraceIdRatioSampler::GetThreshold(-1.0) == 0);
	CHECK(FTraceIdRatioSampler::GetThreshold(2.0) == uint64(1) << 56);
	CHECK(FTraceIdRatioSampler::GetThreshold(std::numeric_limits<double>::quiet_NaN()) == 0);
	CHECK_FALSE(FTraceIdRatioSampler(std::numeric_limits<double>::quiet_NaN()).IsSampled(MakeTraceId(0)));
	CHECK(FTraceIdRatioSampler::GetLow56Bits(MakeTraceId(Top, 0xFF)) == Top);
	CHECK(FTraceIdRatioSampler::GetLow56Bits(MakeTraceId(0x0102030405060708ull & Top)) == 0x02030405060708ull);

	const FTraceIdRatioSampler None(0.0);
	const FTraceIdRatioSampler Half(0.5);
	const FTraceIdRatioSampler Quarter(0.25);
	const FTraceIdRatioSampler All(1.0);
	for (const uint64 RandomPart : { uint64(0), uint64(1), Top / 8, Top / 4 - 1, Top / 4 + 1, Top / 2 - 1, Top / 2 + 1, Top })
	{
		const FTraceId TraceId = MakeTraceId(RandomPart);
		CAPTURE(RandomPart);
		CHECK_FALSE(None.IsSampled(TraceId));
		CHECK(All.IsSampled(TraceId));
		CHECK(Half.IsSampled(TraceId) == (RandomPart < (uint64(1) << 55)));
		CHECK(Quarter.IsSampled(TraceId) == (RandomPart < (uint64(1) << 54)));
		// A subset: whatever the lower rate samples, the higher one does too.
		CHECK((!Quarter.IsSampled(TraceId) || Half.IsSampled(TraceId)));
	}
}

TEST_CASE("Decision - a root is sampled and recorded when its trace id passes the sampler; else dropped, with a new trace and unsampled", "[OnlineTracing][Decision]")
{
	TestUtils::FFixedSampler Always(true);
	{
		TestUtils::FScopedPoolProvider Provider(WithSampler(Always));
		const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Decision.SampledRoot", { .Parent = FSpanParent::Root() });
		CHECK(Root.IsRecording());
		CHECK(Root.IsSampled());
		CHECK(Root.GetContext().HasRecordedFlag());
		REQUIRE(Always.Asked.Num() == 1);
		CHECK(Always.Asked[0] == Root.GetContext().GetTraceId());
		CHECK(Provider.RequireSlot(Root.GetContext()).Flags == ETraceFlags::Sampled);
	}
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider(WithSampler(Never));
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Decision.UnsampledRoot", { .Parent = FSpanParent::Root() });
	CHECK(Root.IsValid());
	CHECK_FALSE(Root.IsRecording());
	CHECK_FALSE(Root.IsSampled());
	CHECK_FALSE(Root.GetContext().HasRecordedFlag());
	CHECK(Provider.Get().GetNumLiveSpans() == 0);
}

TEST_CASE("Decision - a child of a local parent records only if its parent records, and keeps the parent's sampled bit either way", "[OnlineTracing][Decision]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider(WithSampler(Never));
	// A dropped root: its children are dropped too, in its trace, with its sampled bit, and never asked of the sampler.
	const FOwnedSpan DroppedRoot = StartSpan(OnlineTracingTestScope, "Decision.DroppedRoot", { .Parent = FSpanParent::Root() });
	REQUIRE_FALSE(DroppedRoot.IsRecording());
	const FOwnedSpan DroppedChild = StartSpan(OnlineTracingTestScope, "Decision.DroppedChild", { .Parent = DroppedRoot });
	CHECK_FALSE(DroppedChild.IsRecording());
	CHECK_FALSE(DroppedChild.IsSampled());
	CHECK(DroppedChild.GetContext().GetTraceId() == DroppedRoot.GetContext().GetTraceId());
	CHECK_FALSE(DroppedChild.GetContext().GetSpanId() == DroppedRoot.GetContext().GetSpanId());
	CHECK(Never.Asked.Num() == 1);

	// A dropped parent that was sampled keeps its children sampled, as a full pool does.
	const FSpanContext SampledNotRecorded = TestUtils::MakeContext(61, ETraceFlags::Sampled, ESpanContextOrigin::Local, ESpanLocalFlags::None);
	const FOwnedSpan UnderSampled = StartSpan(OnlineTracingTestScope, "Decision.UnderSampledDropped", { .Parent = SampledNotRecorded });
	CHECK_FALSE(UnderSampled.IsRecording());
	CHECK(UnderSampled.IsSampled());

	// Recorded parents: sampled gives a sampled child, unsampled a child recorded only.
	for (const ETraceFlags Flags : { ETraceFlags::Sampled, ETraceFlags::None })
	{
	CAPTURE(Flags);
		const FSpanContext Recorded = TestUtils::MakeContext(62, Flags);
		const FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Decision.RecordedChild", { .Parent = Recorded });
		CHECK(Child.IsRecording());
		CHECK(Child.IsSampled() == (Flags == ETraceFlags::Sampled));
		CHECK(Provider.RequireSlot(Child.GetContext()).Flags == Flags);
	}
	CHECK(Never.Asked.Num() == 1);
	CHECK(Provider.Get().GetNumDroppedSpans() == 0);
}

TEST_CASE("Decision - a trusted remote parent's sampled bit is inherited, and the span records only when sampled", "[OnlineTracing][Decision]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider(WithSampler(Never));
	const FOwnedSpan UnderSampled = StartSpan(OnlineTracingTestScope, "Decision.TrustedSampled", { .Parent = TestUtils::MakeContext(63, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote) });
	CHECK(UnderSampled.IsRecording());
	CHECK(UnderSampled.IsSampled());
	CHECK(EnumHasAnyFlags(Provider.RequireSlot(UnderSampled.GetContext()).RecordFlags, ESpanRecordFlags::RemoteParent));
	const FOwnedSpan UnderUnsampled = StartSpan(OnlineTracingTestScope, "Decision.TrustedUnsampled", { .Parent = TestUtils::MakeContext(64, ETraceFlags::None, ESpanContextOrigin::TrustedRemote) });
	CHECK_FALSE(UnderUnsampled.IsRecording());
	CHECK_FALSE(UnderUnsampled.IsSampled());
	CHECK(Never.Asked.IsEmpty());
}

TEST_CASE("Decision - an untrusted remote parent keeps its trace id, and the trace is sampled here by the root's function", "[OnlineTracing][Decision]")
{
	const FSpanContext Untrusted = TestUtils::MakeContext(65, ETraceFlags::Sampled, ESpanContextOrigin::UntrustedRemote);
	for (const bool bSample : { true, false })
	{
	CAPTURE(bSample);
		TestUtils::FFixedSampler Sampler(bSample);
		TestUtils::FScopedPoolProvider Provider(WithSampler(Sampler));
		const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "Decision.Untrusted", { .Parent = Untrusted });
		CHECK(Span.GetContext().GetTraceId() == Untrusted.GetTraceId());
		REQUIRE(Sampler.Asked.Num() == 1);
		CHECK(Sampler.Asked[0] == Untrusted.GetTraceId());
		CHECK(Span.IsSampled() == bSample);
		CHECK(Span.IsRecording() == bSample);
	}
}

TEST_CASE("Decision - by default the provider samples with the trace-id sampler at the boot settings' rate", "[OnlineTracing][Decision][Sampler]")
{
	for (const float Rate : { 0.0f, 1.0f })
	{
	CAPTURE(Rate);
		TestUtils::FScopedPoolProvider Provider([Rate](FTracingProviderConfig& Config) { Config.Boot.SampleRate = Rate; });
		const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Decision.DefaultSampler", { .Parent = FSpanParent::Root() });
		CHECK(Root.IsSampled() == (Rate == 1.0f));
		CHECK(Root.IsRecording() == (Rate == 1.0f));
	}
	// A rate between: the decision is the sampler's on the root's own trace id.
	TestUtils::FScopedPoolProvider Provider([](FTracingProviderConfig& Config) { Config.Boot.SampleRate = 0.5f; });
	const FTraceIdRatioSampler Half(0.5);
	for (int32 Index = 0; Index < 64; ++Index)
	{
		const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Decision.HalfRate", { .Parent = FSpanParent::Root() });
		CHECK(Root.IsSampled() == Half.IsSampled(Root.GetContext().GetTraceId()));
		Provider.Pump();
	}
	Provider.Pump();
}

TEST_CASE("Context - the recorded bit is local: a recorded span's context has it, a traceparent never carries it, and a remote context never has it", "[OnlineTracing][Decision][Context]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider(WithSampler(Always));
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Decision.Recorded", { .Parent = FSpanParent::Root() });
	REQUIRE(Root.GetContext().HasRecordedFlag());
	TStringBuilder<64> Header;
	FormatTraceparent(Root.GetContext(), Header);
	const FSpanContext Extracted = ParseTraceparent(Header.ToView(), EPeerTrust::Trusted);
	CHECK(Extracted.IsValid());
	CHECK_FALSE(Extracted.HasRecordedFlag());
	CHECK_FALSE(Private::FSpanAccess::WithLocalFlags(Extracted, ESpanLocalFlags::Recorded).HasRecordedFlag());
	// Equality compares every field, the local flags with them; the public constructor sets none.
	const FSpanContext& Context = Root.GetContext();
	CHECK_FALSE(Context == FSpanContext(Context.GetTraceId(), Context.GetSpanId(), ETraceFlags::Sampled));
	CHECK(Context == Private::FSpanAccess::WithLocalFlags(FSpanContext(Context.GetTraceId(), Context.GetSpanId(), ETraceFlags::Sampled), ESpanLocalFlags::Recorded));
	STATIC_REQUIRE(sizeof(FSpanContext) == 32);
	STATIC_REQUIRE(alignof(FSpanContext) == 16);
}

TEST_CASE("Context - the kept bit is local too: inject never writes it, extract never sets it, and a remote context never has it", "[OnlineTracing][Decision][Context]")
{
	const FSpanContext Kept = TestUtils::MakeContext(66, ETraceFlags::Sampled, ESpanContextOrigin::Local, ESpanLocalFlags::Recorded | ESpanLocalFlags::Kept);
	REQUIRE(Kept.IsKept());
	REQUIRE(Kept.HasRecordedFlag());
	TStringBuilder<64> Header;
	FormatTraceparent(Kept, Header);
	TStringBuilder<64> Unkept;
	FormatTraceparent(TestUtils::MakeContext(66, ETraceFlags::Sampled, ESpanContextOrigin::Local, ESpanLocalFlags::None), Unkept);
	CHECK(Header.ToView() == Unkept.ToView());
	for (const EPeerTrust Trust : { EPeerTrust::Trusted, EPeerTrust::Untrusted })
	{
		CAPTURE(Trust);
		const FSpanContext Extracted = ParseTraceparent(Header.ToView(), Trust);
		REQUIRE(Extracted.IsValid());
		CHECK_FALSE(Extracted.IsKept());
		CHECK_FALSE(Private::FSpanAccess::WithLocalFlags(Extracted, ESpanLocalFlags::Kept).IsKept());
	}
	// The public constructor makes a context with no local flags, and equality tells the two apart.
	const FSpanContext Public(Kept.GetTraceId(), Kept.GetSpanId(), ETraceFlags::Sampled);
	CHECK_FALSE(Public.IsKept());
	CHECK_FALSE(Public.HasRecordedFlag());
	CHECK_FALSE(Public == Kept);
}

TEST_CASE("Boot config - the sample and keep rates are clamped to 0 to 1, and the per-second limits to their ranges, each reported once", "[OnlineTracing][BootConfig]")
{
	FTracingBootConfig Given;
	Given.SampleRate = 1.5f;
	Given.ErrorKeepRate = -0.25f;
	Given.MaxKeptRootsPerSecond = 1001;
	Given.MaxSampledRootsPerSecond = -1;
	Given.MaxRemoteSampledSpansPerSecond = 100001;
	TestUtils::FScopedWarningCapture Warnings;
	const FTracingBootConfig Used = SanitizeTracingBootConfig(Given);
	CHECK(Used.SampleRate == 1.0f);
	CHECK(Used.ErrorKeepRate == 0.0f);
	CHECK(Used.MaxKeptRootsPerSecond == 1000);
	CHECK(Used.MaxSampledRootsPerSecond == 0);
	CHECK(Used.MaxRemoteSampledSpansPerSecond == 100000);
	CHECK(Warnings.GetLines().Num() == 5);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.SampleRate], Given=[1.5], Used=[1]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.ErrorKeepRate], Given=[-0.25], Used=[0]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.MaxKeptRootsPerSecond], Given=[1001], Used=[1000]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.MaxSampledRootsPerSecond], Given=[-1], Used=[0]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.MaxRemoteSampledSpansPerSecond], Given=[100001], Used=[100000]")) == 1);

	// A rate that is not a number samples nothing.
	FTracingBootConfig NotANumber;
	NotANumber.SampleRate = std::numeric_limits<float>::quiet_NaN();
	TestUtils::FScopedWarningCapture NaNWarnings;
	CHECK(SanitizeTracingBootConfig(NotANumber).SampleRate == 0.0f);
	CHECK(NaNWarnings.GetLines().Num() == 1);
	CHECK(NaNWarnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.SampleRate]")) == 1);
	CHECK(NaNWarnings.CountLinesWith(TEXT("Used=[0]")) == 1);

	const FTracingBootConfig Defaults;
	CHECK(Defaults.SampleRate == 1.0f);
	CHECK(Defaults.ErrorKeepRate == 1.0f);
	CHECK(Defaults.MaxKeptRootsPerSecond == 10);
	CHECK(Defaults.MaxSampledRootsPerSecond == 100);
	CHECK(Defaults.MaxRemoteSampledSpansPerSecond == 1000);
	CHECK(IsTracingBootKey(TEXT("OnlineTracing.SampleRate")));
	CHECK(IsTracingBootKey(TEXT("onlinetracing.maxremotesampledspanspersecond")));
}

TEST_CASE("Backlog - past its share of the pool, a drain frees only the spans that are neither sampled nor kept, oldest first, unseen and counted", "[OnlineTracing][Backlog][Pump]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 16;
		Config.BacklogPercent = 50;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 0.0f;
	});
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// Six recorded only, failure-watch roots not kept, ending first; then six sampled children: 12 over a limit of 8.
	TArray<FSpanId> Unsampled;
	for (int32 Index = 0; Index < 6; ++Index)
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Backlog.Unsampled", { .Parent = FSpanParent::Root() });
		REQUIRE(Root.IsRecording());
		REQUIRE_FALSE(Root.IsSampled());
		Unsampled.Add(Root.GetContext().GetSpanId());
	}
	for (int32 Index = 0; Index < 6; ++Index)
	{
		FOwnedSpan Child = StartSpan(OnlineTracingTestScope, "Backlog.Sampled", { .Parent = TestUtils::MakeContext(80, ETraceFlags::Sampled) });
		REQUIRE(Child.IsSampled());
	}
	CHECK(Provider.Pump() == 8);
	CHECK(Provider.GetPool().GetNumBacklogFreed() == 4);
	CHECK(Sink.NumSampled == 6);
	CHECK(Sink.NumReceived == 8);
	// The four oldest unsampled spans were freed unseen; the two newest arrived.
	for (int32 Index = 0; Index < Unsampled.Num(); ++Index)
	{
		CAPTURE(Index);
		CHECK(Sink.SpanIds.Contains(Unsampled[Index]) == (Index >= 4));
	}
	CHECK(Provider.Get().GetNumPendingSpans() == 0);
	CHECK(FSpanPoolTestAccess::GetFreeList(Provider.GetPool()).Num() == 16);

	// Under the limit nothing is freed unseen.
	StartSpan(OnlineTracingTestScope, "Backlog.Under", { .Parent = FSpanParent::Root() }).End();
	CHECK(Provider.Pump() == 1);
	CHECK(Provider.GetPool().GetNumBacklogFreed() == 4);
}

TEST_CASE("Backlog - spans it frees from between spans it keeps return to the free list as one clean chain", "[OnlineTracing][Backlog][Pump]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 16;
		Config.BacklogPercent = 25;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 0.0f;
	});
	FCountingSink Sink;
	TestUtils::FScopedSnapshotSink SinkRegistration(Provider.GetPool(), Sink);
	// Ended alternately, one it frees and one it keeps, so no two freed slots are neighbours on the export list.
	for (int32 Index = 0; Index < 6; ++Index)
	{
		CAPTURE(Index);
		StartSpan(OnlineTracingTestScope, "Backlog.Freed", { .Parent = FSpanParent::Root() }).End();
		StartSpan(OnlineTracingTestScope, "Backlog.Kept", { .Parent = TestUtils::MakeContext(81, ETraceFlags::Sampled) }).End();
	}
	CHECK(Provider.Pump() == 6);
	CHECK(Provider.GetPool().GetNumBacklogFreed() == 6);
	CHECK(Sink.NumSampled == 6);
	const TArray<uint32> Free = FSpanPoolTestAccess::GetFreeList(Provider.GetPool());
	CHECK(Free.Num() == 16);
	CHECK(TSet<uint32>(Free).Num() == 16);
}

TEST_CASE("Backlog - a kept span is never freed unseen, whatever the backlog", "[OnlineTracing][Backlog][Pump]")
{
	TestUtils::FFixedSampler Never(false);
	TestUtils::FScopedPoolProvider Provider([&Never](FTracingProviderConfig& Config)
	{
		Config.Boot.MaxLiveSpans = 8;
		Config.BacklogPercent = 25;
		Config.Sampler = &Never;
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
		Config.Boot.ErrorKeepRate = 1.0f;
		Config.Boot.MaxKeptRootsPerSecond = 1000;
	});
	for (int32 Index = 0; Index < 6; ++Index)
	{
		StartSpan(OnlineTracingTestScope, "Backlog.Kept", { .Parent = FSpanParent::Root() }).End();
	}
	CHECK(Provider.Pump() == 6);
	CHECK(Provider.GetPool().GetNumBacklogFreed() == 0);
}

TEST_CASE("Determinism - an injected random source makes every id, so a test can know them in advance", "[OnlineTracing][Decision][Ids]")
{
	/** Counts from 1. */
	struct FCountingRandom final : ITracingRandom
	{
		virtual uint64 Next() override
		{
			return ++Count;
		}

		uint64 Count = 0;
	};
	FCountingRandom Random;
	TestUtils::FScopedPoolProvider Provider([&Random](FTracingProviderConfig& Config) { Config.Random = &Random; });
	const FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Determinism.Root", { .Parent = FSpanParent::Root() });
	const TConstArrayView<uint8> TraceBytes = Root.GetContext().GetTraceId().GetBytes();
	const TConstArrayView<uint8> SpanBytes = Root.GetContext().GetSpanId().GetBytes();
	// The trace id's two halves, then the span id, each written most significant byte first.
	CHECK(TraceBytes[7] == 1);
	CHECK(TraceBytes[15] == 2);
	CHECK(SpanBytes[7] == 3);
	CHECK(Root.IsRecording());
}

TEST_CASE("Decision - a start in a failure-watch scope is watched, and its local children inherit it in any scope; nothing else is", "[OnlineTracing][Decision][Replay]")
{
	TestUtils::FFixedSampler Always(true);
	TestUtils::FScopedPoolProvider Provider([&Always](FTracingProviderConfig& Config)
	{
		Config.Sampler = &Always;
		Config.EnabledScopes = { TEXT("OnlineTracing.Test"), TEXT("OnlineTracing.OtherTest") };
		Config.FailureWatchScopes = { TEXT("OnlineTracing.Test") };
	});
	{
		FOwnedSpan Root = StartSpan(OnlineTracingTestScope, "Watch.Root", { .Parent = FSpanParent::Root() });
		REQUIRE(Root.IsRecording());
		CHECK(Root.GetContext().IsWatched());
		FOwnedSpan Child = StartSpan(OnlineTracingOtherTestScope, "Watch.Child", { .Parent = Root });
		REQUIRE(Child.IsRecording());
		CHECK(Child.GetContext().IsWatched());
		CHECK(EnumHasAnyFlags(Provider.RequireSlot(Root.GetContext()).RecordFlags, ESpanRecordFlags::Watched));
		CHECK(EnumHasAnyFlags(Provider.RequireSlot(Child.GetContext()).RecordFlags, ESpanRecordFlags::Watched));
		FOwnedSpan Other = StartSpan(OnlineTracingOtherTestScope, "Watch.Other", { .Parent = FSpanParent::Root() });
		REQUIRE(Other.IsRecording());
		CHECK_FALSE(Other.GetContext().IsWatched());
		CHECK_FALSE(EnumHasAnyFlags(Provider.RequireSlot(Other.GetContext()).RecordFlags, ESpanRecordFlags::Watched));
		// A remote parent's context never carries the flag; a start in a failure-watch scope under it is watched.
		const FSpanContext Remote = TestUtils::MakeContext(71, ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote, ESpanLocalFlags::None);
		CHECK_FALSE(Remote.IsWatched());
		FOwnedSpan UnderRemote = StartSpan(OnlineTracingTestScope, "Watch.UnderRemote", { .Parent = Remote });
		REQUIRE(UnderRemote.IsRecording());
		CHECK(UnderRemote.GetContext().IsWatched());
		FOwnedSpan OtherUnderRemote = StartSpan(OnlineTracingOtherTestScope, "Watch.OtherUnderRemote", { .Parent = Remote });
		REQUIRE(OtherUnderRemote.IsRecording());
		CHECK_FALSE(OtherUnderRemote.GetContext().IsWatched());
	}
	// Never serialized: a traceparent made from a watched context carries only the sampled flag.
	const FSpanContext Watched = Private::FSpanAccess::WithLocalFlags(TestUtils::MakeContext(72, ETraceFlags::Sampled), ESpanLocalFlags::Recorded | ESpanLocalFlags::Watched);
	TStringBuilder<64> Traceparent;
	FormatTraceparent(Watched, Traceparent);
	CHECK(Traceparent.ToView().EndsWith(TEXT("-01")));
	CHECK(ParseTraceparent(Traceparent.ToView(), EPeerTrust::Trusted).IsWatched() == false);
}
} // UE::Online::Trace
