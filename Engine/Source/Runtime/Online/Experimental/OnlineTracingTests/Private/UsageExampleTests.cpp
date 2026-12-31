// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/OnlineTracing.h"
#include "Online/Trace/TraceProvider.h"
#include "SpanTestUtils.h"
#include "Tasks/Task.h"
#include "Templates/SharedPointer.h"
#include "TestHarness.h"
#include "UsageExamples.h"

// The usage examples with no provider installed: they record nothing, and pass the caller's trace through.
// RecordedUsageTests.cpp runs them against the recorder.

namespace UE::MyGame
{

TEST_CASE("Usage - example 1: the Profile scope and its keys", "[OnlineTracing][Usage]")
{
	REQUIRE(UE::Online::Trace::GetTraceProvider() == nullptr);
	CHECK(ProfileTrace.GetName().Equals(ANSITEXTVIEW("Profile"), ESearchCase::CaseSensitive));
	CHECK_FALSE(ProfileTrace.IsEnabled());
	CHECK(ProfileAttributes::HttpStatus.GetName().Equals(ANSITEXTVIEW("http.response.status_code"), ESearchCase::CaseSensitive));
	CHECK(ProfileAttributes::ItemCount.GetType() == UE::Online::Trace::EAttributeType::Int64);
	CHECK(ProfileAttributes::ItemCount.GetSensitivity() == UE::Online::Trace::EAttributeSensitivity::None);
	CHECK(ProfileAttributes::ItemCount.GetName().Equals(ANSITEXTVIEW("fn.profile.item_count"), ESearchCase::CaseSensitive));
	CHECK(ProfileAttributes::HttpStatus.GetType() == UE::Online::Trace::EAttributeType::Int64);
	CHECK(ProfileAttributes::HttpStatus.GetSensitivity() == UE::Online::Trace::EAttributeSensitivity::None);
}

TEST_CASE("Usage - example 2: a scoped span around synchronous work", "[OnlineTracing][Usage]")
{
	using namespace UE::Online::Trace;
	REQUIRE(GetTraceProvider() == nullptr);

	FProfileCache Cache;
	Cache.ApplyDelta(FProfileDelta{ { 1, 2, 3 } });
	CHECK(Cache.NumApplied == 3);
	CHECK_FALSE(Cache.ContextDuringApply.IsValid());

	const FSpanContext Caller = TestUtils::MakeContext(1, ETraceFlags::Sampled);
	const FSpanActivation Activation(Caller);
	Cache.ApplyDelta(FProfileDelta{ { 4 } });
	CHECK(TestUtils::IsSameContext(Cache.ContextDuringApply, Caller));
}

TEST_CASE("Usage - example 3: an owned span across an async request", "[OnlineTracing][Usage]")
{
	using namespace UE::Online::Trace;
	REQUIRE(GetTraceProvider() == nullptr);

	SECTION("With nothing current, the request carries no traceparent.")
	{
		FExampleHttpRequest Request;
		FProfileFetch Fetch;
		Fetch.Start(Request);
		CHECK(Request.GetNumHeaders() == 0);
		const FExampleHttpResponse Response{ 200 };
		Fetch.OnComplete(&Response, true);
	}

	SECTION("Under a caller's span, the request continues its trace.")
	{
		const FSpanContext Caller = TestUtils::MakeContext(2, ETraceFlags::Sampled);
		const FSpanActivation Activation(Caller);
		FExampleHttpRequest Request;
		FProfileFetch Fetch;
		Fetch.Start(Request);
		CHECK(TestUtils::IsSameContext(Fetch.GetContext(), Caller));

		const FString* const Traceparent = Request.FindHeader(TEXT("traceparent"));
		REQUIRE(Traceparent != nullptr);
		CHECK(TestUtils::IsSameContext(ParseTraceparent(*Traceparent, EPeerTrust::Trusted), FSpanContext(Caller.GetTraceId(), Caller.GetSpanId(), ETraceFlags::Sampled, ESpanContextOrigin::TrustedRemote)));

		Fetch.OnComplete(nullptr, false);
	}
}

TEST_CASE("Usage - example 4: a captured context activated on a worker thread", "[OnlineTracing][Usage]")
{
	using namespace UE::Online::Trace;
	REQUIRE(GetTraceProvider() == nullptr);

	// Without workers the task would run as it is launched, under the caller's context, activated or not.
	const TestUtils::FScopedTaskWorkers Workers;
	const FSpanContext Caller = TestUtils::MakeContext(3, ETraceFlags::Sampled);
	const FSpanActivation Activation(Caller);

	FReplayIndexer Indexer;
	UE::Tasks::TTask<FSpanContext> OnWorker = Indexer.Rebuild(TArray<FReplayChunk>{ FReplayChunk{ 10 }, FReplayChunk{ 20 } });
	{
		// The wait may run the task on this thread, so another context is current meanwhile: only the task's own
		// activation gives it the caller's context, wherever it runs.
		const FSpanActivation Other(TestUtils::MakeContext(9, ETraceFlags::Sampled));
		TestUtils::RequireFinished(OnWorker);
	}
	CHECK(TestUtils::IsSameContext(OnWorker.GetResult(), Caller));
	CHECK(TestUtils::IsSameContext(GetCurrentSpanContext(), Caller));
}

namespace
{
	/** The context a request's traceparent carries, or the invalid context when it has none. */
	UE::Online::Trace::FSpanContext ReadTraceparent(const FExampleHttpRequest& Request)
	{
		const FString* const Traceparent = Request.FindHeader(TEXT("traceparent"));
		return Traceparent ? UE::Online::Trace::ParseTraceparent(*Traceparent, UE::Online::Trace::EPeerTrust::Trusted) : UE::Online::Trace::FSpanContext();
	}

	/** True when Remote, read back from a request, carries Local's ids and sampled flag. */
	bool CarriesContext(const UE::Online::Trace::FSpanContext& Remote, const UE::Online::Trace::FSpanContext& Local)
	{
		return Remote.IsValid() && Remote.GetTraceId() == Local.GetTraceId() && Remote.GetSpanId() == Local.GetSpanId() && Remote.IsSampled() == Local.IsSampled();
	}
}

TEST_CASE("Usage - example 5: a login traced through layers that take no span", "[OnlineTracing][Usage]")
{
	using namespace UE::Online::Trace;
	REQUIRE(GetTraceProvider() == nullptr);

	FExampleHttpModule HttpModule;
	FExampleIdentityMcp OnlineIdentity(HttpModule);
	FExampleAccountCommon AccountCommon(OnlineIdentity, /*ControllerId*/ 0);

	SECTION("With nothing current, no request carries a traceparent.")
	{
		const TSharedRef<FExampleLoginStepContext> Step = MakeShared<FExampleLoginStepContext>(StartSpan(LoginStepTrace, "LoggingIn"));
		AccountCommon.LoginStep_LoggingIn(Step);
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		CHECK(HttpModule.GetRequests()[0]->GetNumHeaders() == 0);

		HttpModule.GetRequests()[0]->Complete(200, true, 60);
		REQUIRE(HttpModule.GetRequests().Num() == 3);
		CHECK(HttpModule.GetRequests()[1]->GetNumHeaders() == 0);
		CHECK(HttpModule.GetRequests()[2]->GetNumHeaders() == 0);
		HttpModule.GetRequests()[1]->Complete(200, true);
		HttpModule.GetRequests()[2]->Complete(200, true);
		REQUIRE(OnlineIdentity.LoginCompletions.Num() == 1);
		CHECK(OnlineIdentity.LoginCompletions[0].Get<1>());
		Step->Complete();
	}

	SECTION("Under a caller's trace, every request carries the caller's context.")
	{
		const FSpanContext Caller = TestUtils::MakeContext(4, ETraceFlags::Sampled);
		const TSharedRef<FExampleLoginStepContext> Step = MakeShared<FExampleLoginStepContext>(StartSpan(LoginStepTrace, "LoggingIn", { .Parent = Caller }));
		AccountCommon.LoginStep_LoggingIn(Step);
		CHECK_FALSE(GetCurrentSpanContext().IsValid());
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		CHECK(CarriesContext(ReadTraceparent(*HttpModule.GetRequests()[0]), Caller));

		HttpModule.GetRequests()[0]->Complete(200, true, 60);
		REQUIRE(HttpModule.GetRequests().Num() == 3);
		CHECK(CarriesContext(ReadTraceparent(*HttpModule.GetRequests()[1]), Caller));
		CHECK(CarriesContext(ReadTraceparent(*HttpModule.GetRequests()[2]), Caller));
		HttpModule.GetRequests()[1]->Complete(200, true);
		HttpModule.GetRequests()[2]->Complete(200, true);
		REQUIRE(OnlineIdentity.LoginCompletions.Num() == 1);
		CHECK(OnlineIdentity.LoginCompletions[0].Get<1>());
		Step->Complete();
	}
}

TEST_CASE("Usage - example 6: a server continues a client's trace", "[OnlineTracing][Usage]")
{
	using namespace UE::Online::Trace;
	REQUIRE(GetTraceProvider() == nullptr);

	FExampleHttpModule HttpModule;
	FPlayerAdmission Admission(HttpModule);
	const FExamplePlayerId Player{ TEXT("player-1") };
	Admission.Reservations.Add(Player);
	TArray<bool> Results;
	const auto OnDone = [&Results](const bool bAdmitted)
	{
		Results.Add(bAdmitted);
	};

	SECTION("For now, until request stamping decides sampling, the verify request passes the client's ids on, without the sampled flag the server does not trust.")
	{
		const FSpanContext ClientJoin = TestUtils::MakeContext(5, ETraceFlags::Sampled);
		TStringBuilder<64> Traceparent;
		FormatTraceparent(ClientJoin, Traceparent);
		Admission.Admit(FString(TEXT("?Name=Player?traceparent=")) + Traceparent.ToView() + TEXT("?Team=1"), Player, OnDone);
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		CHECK(CarriesContext(ReadTraceparent(*HttpModule.GetRequests()[0]), TestUtils::MakeContext(5, ETraceFlags::None)));
		HttpModule.GetRequests()[0]->Complete(200, true);
		CHECK(Results == TArray<bool>{ true });
	}

	SECTION("Without a traceparent nothing is passed on, and a player without a reservation is still rejected.")
	{
		Admission.Admit(TEXT("?Name=Player"), Player, OnDone);
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		CHECK(HttpModule.GetRequests()[0]->GetNumHeaders() == 0);
		HttpModule.GetRequests()[0]->Complete(200, true);
		Admission.Admit(TEXT("?Name=Other"), FExamplePlayerId{ TEXT("player-2") }, OnDone);
		CHECK(Results == TArray<bool>{ true, false });
		CHECK(HttpModule.GetRequests().Num() == 1);
	}
}

} // UE::MyGame
