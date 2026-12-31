// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/Optional.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/OnlineTracing.h"
#include "Online/Trace/Test/RecordedSpan.h"
#include "Online/Trace/Test/RecordingTraceProvider.h"
#include "Online/Trace/Test/ScopedTestTraceProvider.h"
#include "SpanTestUtils.h"
#include "Tasks/Task.h"
#include "TestHarness.h"
#include "UsageExamples.h"

// The usage examples 1 to 7 run against the test recorder, checking what each one records.

namespace UE::MyGame
{

namespace
{
	using UE::Online::Trace::ESpanKind;
	using UE::Online::Trace::ESpanStatus;
	using UE::Online::Trace::ETraceFlags;
	using UE::Online::Trace::FSpanContext;
	using UE::Online::Trace::FSpanId;
	using UE::Online::Trace::Test::FRecordedAttribute;
	using UE::Online::Trace::Test::FRecordedEvent;
	using UE::Online::Trace::Test::FRecordedSpan;
	using UE::Online::Trace::Test::FScopedTestTraceProvider;
	namespace TestUtils = UE::Online::Trace::TestUtils;

	bool IsText(const FString& Actual, const TCHAR* const Expected)
	{
		return Actual.Equals(Expected, ESearchCase::CaseSensitive);
	}

	/** The traceparent a request carries for Context. */
	FString MakeTraceparent(const FSpanContext& Context)
	{
		TStringBuilder<64> Builder;
		UE::Online::Trace::FormatTraceparent(Context, Builder);
		return FString(Builder.ToView());
	}

	/** Checks that Request carries exactly one traceparent header, the one for Context. */
	void CheckTraceparent(const FExampleHttpRequest& Request, const FSpanContext& Context)
	{
		const FString* const Traceparent = Request.FindHeader(TEXT("traceparent"));
		REQUIRE(Traceparent != nullptr);
		CHECK(IsText(*Traceparent, *MakeTraceparent(Context)));
		CHECK(Request.GetNumHeaders() == 1);
	}

	int64 GetInt64(const FRecordedSpan& Span, const FAnsiStringView Name)
	{
		const FRecordedAttribute* const Attribute = Span.FindAttribute(Name);
		REQUIRE(Attribute != nullptr);
		REQUIRE(Attribute->Value.IsType<int64>());
		return Attribute->Value.Get<int64>();
	}

	bool GetBool(const FRecordedSpan& Span, const FAnsiStringView Name)
	{
		const FRecordedAttribute* const Attribute = Span.FindAttribute(Name);
		REQUIRE(Attribute != nullptr);
		REQUIRE(Attribute->Value.IsType<bool>());
		return Attribute->Value.Get<bool>();
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 1 recorded: a declared scope and keys", "[OnlineTracing][Usage]")
{
	CHECK(ProfileTrace.IsEnabled());

	FProfileCache Cache;
	Cache.ApplyDelta(MakeTestDelta(2));
	const FRecordedSpan* const Span = Get().FindSpan("Profile.ApplyDelta");
	REQUIRE(Span != nullptr);
	CHECK(IsText(Span->Scope, TEXT("Profile")));
	REQUIRE(Span->Attributes.Num() == 1);
	const FRecordedAttribute& ItemCount = Span->Attributes[0];
	CHECK(IsText(ItemCount.Name, TEXT("fn.profile.item_count")));
	CHECK(ItemCount.Sensitivity == UE::Online::Trace::EAttributeSensitivity::None);
	CHECK(ItemCount.Value.IsType<int64>());

	SECTION("A scope the recorder disables records nothing.")
	{
		Get().Reset();
		Get().SetScopeEnabled("Profile", false);
		CHECK_FALSE(ProfileTrace.IsEnabled());
		Cache.ApplyDelta(MakeTestDelta(2));
		CHECK(Get().GetNumSpans() == 0);
		CHECK(Cache.NumApplied == 4);
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 2 recorded: a scoped span around synchronous work", "[OnlineTracing][Usage]")
{
	FProfileCache Cache;

	SECTION("With nothing current it is a root.")
	{
		Cache.ApplyDelta(MakeTestDelta(3));
		REQUIRE(Get().GetNumSpans() == 1);
		const FRecordedSpan* const Span = Get().FindSpan("Profile.ApplyDelta");
		REQUIRE(Span != nullptr);
		CHECK(Span->Kind == ESpanKind::Internal);
		CHECK(Span->ParentSpanId == FSpanId());
		CHECK(Span->bEnded);
		CHECK(Span->Status == ESpanStatus::Unset);
		CHECK(GetInt64(*Span, "fn.profile.item_count") == 3);
		CHECK(Span->Events.IsEmpty());
		CHECK(TestUtils::IsSameContext(Cache.ContextDuringApply, Span->Context));
		CHECK_FALSE(UE::Online::Trace::GetCurrentSpanContext().IsValid());
	}

	SECTION("Under a caller's span it is a child.")
	{
		const FSpanContext Caller = TestUtils::MakeContext(1, ETraceFlags::Sampled);
		const UE::Online::Trace::FSpanActivation Activation(Caller);
		Cache.ApplyDelta(MakeTestDelta(1));
		const FRecordedSpan* const Span = Get().FindSpan("Profile.ApplyDelta");
		REQUIRE(Span != nullptr);
		CHECK(Span->ParentSpanId == Caller.GetSpanId());
		CHECK(Span->Context.GetTraceId() == Caller.GetTraceId());
		CHECK(GetInt64(*Span, "fn.profile.item_count") == 1);
		CHECK(TestUtils::IsSameContext(UE::Online::Trace::GetCurrentSpanContext(), Caller));
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 3 recorded: an owned span across an async request", "[OnlineTracing][Usage]")
{
	FExampleHttpRequest Request;

	SECTION("A successful request.")
	{
		FProfileFetch Fetch;
		Fetch.Start(Request);
		const FRecordedSpan* const Span = Get().FindSpan("Profile.Fetch");
		REQUIRE(Span != nullptr);
		CHECK(Span->Kind == ESpanKind::Client);
		CHECK(Span->ParentSpanId == FSpanId());
		CHECK_FALSE(Span->bEnded);
		CheckTraceparent(Request, Span->Context);

		const FExampleHttpResponse Response{ 200 };
		Fetch.OnComplete(&Response, true);
		CHECK(Span->bEnded);
		CHECK(Span->Status == ESpanStatus::Ok);
		CHECK(Span->ErrorCode.IsEmpty());
		CHECK(GetInt64(*Span, "http.response.status_code") == 200);
	}

	SECTION("An error status.")
	{
		FProfileFetch Fetch;
		Fetch.Start(Request);
		const FExampleHttpResponse Response{ 503 };
		Fetch.OnComplete(&Response, true);
		const FRecordedSpan* const Span = Get().FindSpan("Profile.Fetch");
		REQUIRE(Span != nullptr);
		CHECK(Span->Status == ESpanStatus::Error);
		CHECK(IsText(Span->ErrorCode, TEXT("http.error_status")));
		CHECK(GetInt64(*Span, "http.response.status_code") == 503);
	}

	SECTION("No response.")
	{
		FProfileFetch Fetch;
		Fetch.Start(Request);
		Fetch.OnComplete(nullptr, false);
		const FRecordedSpan* const Span = Get().FindSpan("Profile.Fetch");
		REQUIRE(Span != nullptr);
		CHECK(Span->Status == ESpanStatus::Error);
		CHECK(IsText(Span->ErrorCode, TEXT("http.no_response")));
		// With no response there is no status code to record.
		CHECK(Span->FindAttribute("http.response.status_code") == nullptr);
	}

	SECTION("An abandoned request still ends its span.")
	{
		{
			FProfileFetch Fetch;
			Fetch.Start(Request);
		}
		const FRecordedSpan* const Span = Get().FindSpan("Profile.Fetch");
		REQUIRE(Span != nullptr);
		CHECK(Span->bEnded);
		CHECK(Span->Status == ESpanStatus::Unset);
		CHECK(Span->Attributes.IsEmpty());
	}

	SECTION("Under a caller's span the request continues the caller's trace.")
	{
		const FSpanContext Caller = TestUtils::MakeContext(2, ETraceFlags::Sampled);
		const UE::Online::Trace::FSpanActivation Activation(Caller);
		FProfileFetch Fetch;
		Fetch.Start(Request);
		const FRecordedSpan* const Span = Get().FindSpan("Profile.Fetch");
		REQUIRE(Span != nullptr);
		CHECK(Span->ParentSpanId == Caller.GetSpanId());
		CHECK(Span->Context.GetTraceId() == Caller.GetTraceId());
		CheckTraceparent(Request, Span->Context);
		Fetch.OnComplete(nullptr, false);
	}

	CHECK(Get().GetNumSpans() == 1);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 4 recorded: a captured context activated on a worker thread", "[OnlineTracing][Usage]")
{
	// Without workers the task would run as it is launched, under Replay.Rebuild, activated or not.
	const TestUtils::FScopedTaskWorkers Workers;
	FReplayIndexer Indexer;
	UE::Tasks::TTask<FSpanContext> OnWorker = Indexer.Rebuild(TArray<FReplayChunk>{ FReplayChunk{ 10 }, FReplayChunk{ 20 } });
	{
		// The wait may run the task on this thread, so another context is current meanwhile: only the task's own
		// activation makes Replay.Index a child of Replay.Rebuild, wherever it runs.
		const UE::Online::Trace::FSpanActivation Other(TestUtils::MakeContext(9, ETraceFlags::Sampled));
		TestUtils::RequireFinished(OnWorker);
	}
	const FSpanContext CurrentOnWorker = OnWorker.GetResult();

	REQUIRE(Get().GetNumSpans() == 2);
	const FRecordedSpan* const Rebuild = Get().FindSpan("Replay.Rebuild");
	const FRecordedSpan* const Index = Get().FindSpan("Replay.Index");
	REQUIRE(Rebuild != nullptr);
	REQUIRE(Index != nullptr);
	CHECK(IsText(Index->Scope, TEXT("Replay")));
	CHECK(Rebuild->ParentSpanId == FSpanId());
	CHECK(Index->ParentSpanId == Rebuild->Context.GetSpanId());
	CHECK(Index->Context.GetTraceId() == Rebuild->Context.GetTraceId());
	CHECK(Index->Context.IsSampled() == Rebuild->Context.IsSampled());
	CHECK(TestUtils::IsSameContext(CurrentOnWorker, Index->Context));
	CHECK(Rebuild->bEnded);
	CHECK(Index->bEnded);

	const TArray<FRecordedSpan> Children = Get().GetChildren(*Rebuild);
	REQUIRE(Children.Num() == 1);
	CHECK(IsText(Children[0].Name, TEXT("Replay.Index")));
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 5 recorded: overlapping logins for one user each keep their own span", "[OnlineTracing][Usage]")
{
	FExampleHttpModule HttpModule;
	FExampleIdentityMcp OnlineIdentity(HttpModule);
	const FExampleAccountCredentials Credentials{ TEXT("exchangecode"), TEXT("code") };
	OnlineIdentity.Login(/*LocalUserNum*/ 0, Credentials);
	OnlineIdentity.Login(/*LocalUserNum*/ 0, Credentials);
	REQUIRE(HttpModule.GetRequests().Num() == 2);

	// The first login fails, then the second succeeds and runs its queries.
	HttpModule.GetRequests()[0]->Complete(401, true);
	HttpModule.GetRequests()[1]->Complete(200, true, 60);
	REQUIRE(HttpModule.GetRequests().Num() == 4);
	HttpModule.GetRequests()[2]->Complete(200, true);
	HttpModule.GetRequests()[3]->Complete(200, true);

	REQUIRE(OnlineIdentity.LoginCompletions.Num() == 2);
	CHECK(OnlineIdentity.LoginCompletions[0] == MakeTuple(0, false));
	CHECK(OnlineIdentity.LoginCompletions[1] == MakeTuple(0, true));
	const TArray<FRecordedSpan> Logins = Get().GetSpans().FilterByPredicate([](const FRecordedSpan& Span)
	{
		return IsText(Span.Name, TEXT("Mcp.Login"));
	});
	REQUIRE(Logins.Num() == 2);
	CHECK(Logins[0].bEnded);
	CHECK(Logins[0].Status == ESpanStatus::Error);
	CHECK(IsText(Logins[0].ErrorCode, TEXT("mcp.invalid_token")));
	CHECK(Logins[0].FindEvent("token_granted") == nullptr);
	CHECK(Logins[1].bEnded);
	CHECK(Logins[1].Status == ESpanStatus::Ok);
	CHECK(Logins[1].FindEvent("token_granted") != nullptr);
	CHECK(Get().GetNumLiveSpans() == 0);
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 5 recorded: a request completed after its identity object is gone calls nothing", "[OnlineTracing][Usage]")
{
	FExampleHttpModule HttpModule;
	TOptional<FExampleIdentityMcp> OnlineIdentity;
	OnlineIdentity.Emplace(HttpModule);
	OnlineIdentity->Login(/*LocalUserNum*/ 0, FExampleAccountCredentials{ TEXT("exchangecode"), TEXT("code") });
	REQUIRE(HttpModule.GetRequests().Num() == 1);
	OnlineIdentity.Reset();
	// The login's spans ended with the object that owned them.
	CHECK(Get().GetNumLiveSpans() == 0);
	const int32 NumSpans = Get().GetNumSpans();

	HttpModule.GetRequests()[0]->Complete(200, true, 60);
	CHECK(HttpModule.GetRequests().Num() == 1);
	CHECK(Get().GetNumSpans() == NumSpans);
	const FRecordedSpan* const Login = Get().FindSpan("Mcp.Login");
	REQUIRE(Login != nullptr);
	CHECK(Login->Events.IsEmpty());
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 5 recorded: a login traced through layers that take no span", "[OnlineTracing][Usage]")
{
	constexpr int32 LocalUserNum = 0;
	FExampleHttpModule HttpModule;
	FExampleIdentityMcp OnlineIdentity(HttpModule);
	FExampleAccountCommon AccountCommon(OnlineIdentity, LocalUserNum);

	const TSharedRef<FExampleLoginStepContext> Step = MakeShared<FExampleLoginStepContext>(
		UE::Online::Trace::StartSpan(LoginStepTrace, "LoggingIn"));
	AccountCommon.LoginStep_LoggingIn(Step);
	CHECK_FALSE(UE::Online::Trace::GetCurrentSpanContext().IsValid());

	const FRecordedSpan* const LoggingIn = Get().FindSpan("LoggingIn");
	const FRecordedSpan* const Login = Get().FindSpan("Mcp.Login");
	const FRecordedSpan* const GrantToken = Get().FindSpan("Mcp.GrantToken");
	REQUIRE(LoggingIn != nullptr);
	REQUIRE(Login != nullptr);
	REQUIRE(GrantToken != nullptr);
	CHECK(Login->ParentSpanId == LoggingIn->Context.GetSpanId());
	CHECK(GrantToken->ParentSpanId == Login->Context.GetSpanId());
	CHECK(Login->Kind == ESpanKind::Internal);
	CHECK(GrantToken->Kind == ESpanKind::Client);
	CHECK(IsText(Login->Scope, TEXT("Mcp")));
	REQUIRE(HttpModule.GetRequests().Num() == 1);
	CheckTraceparent(*HttpModule.GetRequests()[0], GrantToken->Context);

	SECTION("A granted token, then the queries, record the whole login under the step.")
	{
		// The completion runs on another thread with nothing current, as an HTTP completion may.
		const FExampleHttpRequestRef GrantRequest = HttpModule.GetRequests()[0];
		TestUtils::RunOnOtherThread([GrantRequest]()
		{
			GrantRequest->Complete(200, true, /*ExpiresInSeconds*/ 7200);
		});
		CHECK(GrantToken->bEnded);
		CHECK(GrantToken->Status == ESpanStatus::Ok);
		CHECK(GetInt64(*GrantToken, "http.response.status_code") == 200);

		REQUIRE(Login->Events.Num() == 1);
		const FRecordedEvent& TokenGranted = Login->Events[0];
		CHECK(IsText(TokenGranted.Name, TEXT("token_granted")));
		REQUIRE(TokenGranted.Attributes.Num() == 1);
		CHECK(IsText(TokenGranted.Attributes[0].Name, TEXT("fn.mcp.token_expires_in_sec")));
		REQUIRE(TokenGranted.Attributes[0].Value.IsType<int64>());
		CHECK(TokenGranted.Attributes[0].Value.Get<int64>() == 7200);
		CHECK(GrantToken->Events.IsEmpty());
		CHECK(LoggingIn->Events.IsEmpty());

		const FRecordedSpan* const QueryUserInfo = Get().FindSpan("Mcp.QueryUserInfo");
		const FRecordedSpan* const QueryExternalAuths = Get().FindSpan("Mcp.QueryExternalAuths");
		REQUIRE(QueryUserInfo != nullptr);
		REQUIRE(QueryExternalAuths != nullptr);
		CHECK(QueryUserInfo->ParentSpanId == Login->Context.GetSpanId());
		CHECK(QueryExternalAuths->ParentSpanId == Login->Context.GetSpanId());
		CHECK(QueryUserInfo->Kind == ESpanKind::Client);
		REQUIRE(HttpModule.GetRequests().Num() == 3);
		CheckTraceparent(*HttpModule.GetRequests()[1], QueryUserInfo->Context);
		CheckTraceparent(*HttpModule.GetRequests()[2], QueryExternalAuths->Context);
		CHECK_FALSE(Login->bEnded);

		HttpModule.GetRequests()[2]->Complete(200, true);
		CHECK(QueryExternalAuths->bEnded);
		CHECK_FALSE(Login->bEnded);
		HttpModule.GetRequests()[1]->Complete(200, true);
		CHECK(QueryUserInfo->bEnded);
		CHECK(Login->bEnded);
		CHECK(Login->Status == ESpanStatus::Ok);
		REQUIRE(OnlineIdentity.LoginCompletions.Num() == 1);
		CHECK(OnlineIdentity.LoginCompletions[0].Get<1>());

		CHECK_FALSE(LoggingIn->bEnded);
		Step->Complete();
		CHECK(LoggingIn->bEnded);

		const TArray<FRecordedSpan> LoginChildren = Get().GetChildren(*Login);
		REQUIRE(LoginChildren.Num() == 3);
		CHECK(IsText(LoginChildren[0].Name, TEXT("Mcp.GrantToken")));
		CHECK(IsText(LoginChildren[1].Name, TEXT("Mcp.QueryUserInfo")));
		CHECK(IsText(LoginChildren[2].Name, TEXT("Mcp.QueryExternalAuths")));
		for (const FRecordedSpan& Span : Get().GetSpans())
		{
			CHECK(Span.Context.GetTraceId() == LoggingIn->Context.GetTraceId());
		}
		CHECK(Get().GetNumSpans() == 5);
	}

	SECTION("A refused token ends the login with the layer's error code.")
	{
		HttpModule.GetRequests()[0]->Complete(401, true);
		CHECK(GrantToken->Status == ESpanStatus::Error);
		CHECK(IsText(GrantToken->ErrorCode, TEXT("http.error_status")));
		CHECK(Login->bEnded);
		CHECK(Login->Status == ESpanStatus::Error);
		CHECK(IsText(Login->ErrorCode, TEXT("mcp.invalid_token")));
		CHECK(Login->Events.IsEmpty());
		CHECK(Get().GetNumSpans() == 3);
		REQUIRE(OnlineIdentity.LoginCompletions.Num() == 1);
		CHECK_FALSE(OnlineIdentity.LoginCompletions[0].Get<1>());
	}

	SECTION("A failed query ends the login with an error once every query is done.")
	{
		HttpModule.GetRequests()[0]->Complete(200, true, 60);
		REQUIRE(HttpModule.GetRequests().Num() == 3);
		HttpModule.GetRequests()[1]->Complete(0, false);
		HttpModule.GetRequests()[2]->Complete(200, true);
		const FRecordedSpan* const QueryUserInfo = Get().FindSpan("Mcp.QueryUserInfo");
		REQUIRE(QueryUserInfo != nullptr);
		CHECK(IsText(QueryUserInfo->ErrorCode, TEXT("http.no_response")));
		CHECK(Login->Status == ESpanStatus::Error);
		CHECK(IsText(Login->ErrorCode, TEXT("mcp.query_failed")));
		CHECK(Login->bEnded);
	}

	SECTION("A completion for a request no longer pending changes nothing.")
	{
		HttpModule.GetRequests()[0]->Complete(200, true, 60);
		REQUIRE(HttpModule.GetRequests().Num() == 3);
		HttpModule.GetRequests()[0]->Complete(200, true, 60);
		CHECK(HttpModule.GetRequests().Num() == 3);
		CHECK(Login->Events.Num() == 1);
		HttpModule.GetRequests()[1]->Complete(200, true);
		HttpModule.GetRequests()[2]->Complete(200, true);
		HttpModule.GetRequests()[1]->Complete(200, true);
		CHECK(Login->bEnded);
		CHECK(Login->Status == ESpanStatus::Ok);
		CHECK(OnlineIdentity.LoginCompletions.Num() == 1);
		CHECK(Get().GetNumSpans() == 5);
	}
}

TEST_CASE_METHOD(FScopedTestTraceProvider, "Usage - example 6 recorded: a server continues a client's trace and adds to it", "[OnlineTracing][Usage]")
{
	FExampleHttpModule HttpModule;
	FPlayerAdmission Admission(HttpModule);
	const FExamplePlayerId Player{ TEXT("player-1") };
	Admission.Reservations.Add(Player);

	const FSpanContext ClientJoin = TestUtils::MakeContext(3, ETraceFlags::Sampled);
	const FString Options = FString(TEXT("?Name=Player?traceparent=")) + MakeTraceparent(ClientJoin) + TEXT("?Team=1");

	TArray<bool> Results;
	const auto OnDone = [&Results](const bool bAdmitted)
	{
		Results.Add(bAdmitted);
	};

	SECTION("An admitted player.")
	{
		Admission.Admit(Options, Player, OnDone);
		CHECK(Results.IsEmpty());

		const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
		const FRecordedSpan* const Check = Get().FindSpan("Server.CheckReservation");
		const FRecordedSpan* const Verify = Get().FindSpan("Server.VerifyPlayer");
		REQUIRE(Connect != nullptr);
		REQUIRE(Check != nullptr);
		REQUIRE(Verify != nullptr);

		CHECK(Connect->Kind == ESpanKind::Server);
		CHECK(Connect->Context.GetTraceId() == ClientJoin.GetTraceId());
		CHECK(Connect->ParentSpanId == ClientJoin.GetSpanId());
		CHECK(Connect->bRemoteParent);
		CHECK_FALSE(Connect->Context.IsRemote());

		CHECK(Check->Kind == ESpanKind::Internal);
		CHECK(Check->ParentSpanId == Connect->Context.GetSpanId());
		CHECK_FALSE(Check->bRemoteParent);
		CHECK(Check->bEnded);
		CHECK(GetBool(*Check, "fn.session.has_reservation"));

		CHECK(Verify->Kind == ESpanKind::Client);
		CHECK(Verify->ParentSpanId == Connect->Context.GetSpanId());
		CHECK(Verify->Context.GetTraceId() == ClientJoin.GetTraceId());
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		CheckTraceparent(*HttpModule.GetRequests()[0], Verify->Context);
		CHECK(IsText(HttpModule.GetRequests()[0]->GetURL(), TEXT("https://verify.example/players/player-1")));
		CHECK_FALSE(Connect->bEnded);
		CHECK_FALSE(Verify->bEnded);

		HttpModule.GetRequests()[0]->Complete(200, true);
		CHECK(Verify->bEnded);
		CHECK(Verify->Status == ESpanStatus::Ok);
		CHECK(Connect->bEnded);
		CHECK(Connect->Status == ESpanStatus::Ok);
		CHECK(Results == TArray<bool>{ true });

		const TArray<FRecordedSpan> Children = Get().GetChildren(*Connect);
		REQUIRE(Children.Num() == 2);
		CHECK(IsText(Children[0].Name, TEXT("Server.CheckReservation")));
		CHECK(IsText(Children[1].Name, TEXT("Server.VerifyPlayer")));
		CHECK(Get().GetNumSpans() == 3);
	}

	SECTION("A player without a reservation is rejected before any service call.")
	{
		Admission.Admit(Options, FExamplePlayerId{ TEXT("player-2") }, OnDone);
		CHECK(Results == TArray<bool>{ false });
		const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
		const FRecordedSpan* const Check = Get().FindSpan("Server.CheckReservation");
		REQUIRE(Connect != nullptr);
		REQUIRE(Check != nullptr);
		CHECK(Connect->bEnded);
		CHECK(Connect->Status == ESpanStatus::Error);
		CHECK(IsText(Connect->ErrorCode, TEXT("session.no_reservation")));
		CHECK(Check->bEnded);
		CHECK(Check->Status == ESpanStatus::Unset);
		CHECK_FALSE(GetBool(*Check, "fn.session.has_reservation"));
		CHECK(Get().FindSpan("Server.VerifyPlayer") == nullptr);
		CHECK(HttpModule.GetRequests().IsEmpty());
		CHECK(Get().GetNumSpans() == 2);
	}

	SECTION("A rejected player's callback runs after the check has ended, under nothing the server started.")
	{
		bool bCalled = false;
		bool bCheckEndedFirst = false;
		bool bConnectEndedFirst = false;
		FSpanContext CurrentInCallback = TestUtils::MakeContext(99, ETraceFlags::Sampled);
		bool bCallbackSpanRecorded = false;
		FSpanId ParentOfCallbackSpan = UE::Online::Trace::Test::FRecordingTraceProvider::MakeSpanId(999);
		Admission.Admit(Options, FExamplePlayerId{ TEXT("player-2") }, [this, &bCalled, &bCheckEndedFirst, &bConnectEndedFirst, &CurrentInCallback, &bCallbackSpanRecorded, &ParentOfCallbackSpan](const bool bAdmitted)
		{
			bCalled = true;
			const FRecordedSpan* const Check = Get().FindSpan("Server.CheckReservation");
			const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
			bCheckEndedFirst = Check && Check->bEnded;
			bConnectEndedFirst = Connect && Connect->bEnded;
			CurrentInCallback = UE::Online::Trace::GetCurrentSpanContext();
			const UE::Online::Trace::FOwnedSpan InCallback = UE::Online::Trace::StartSpan(SessionTrace, "Game.OnRejected");
			const FRecordedSpan* const Recorded = Get().FindSpan("Game.OnRejected");
			bCallbackSpanRecorded = Recorded != nullptr;
			ParentOfCallbackSpan = Recorded ? Recorded->ParentSpanId : FSpanId();
		});
		REQUIRE(bCalled);
		CHECK(bCheckEndedFirst);
		CHECK(bConnectEndedFirst);
		CHECK_FALSE(CurrentInCallback.IsValid());
		REQUIRE(bCallbackSpanRecorded);
		CHECK(ParentOfCallbackSpan == FSpanId());
	}

	SECTION("A verification with no response rejects the player and says so.")
	{
		Admission.Admit(Options, Player, OnDone);
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		HttpModule.GetRequests()[0]->Complete(0, false);
		const FRecordedSpan* const Verify = Get().FindSpan("Server.VerifyPlayer");
		REQUIRE(Verify != nullptr);
		CHECK(Verify->Status == ESpanStatus::Error);
		CHECK(IsText(Verify->ErrorCode, TEXT("http.no_response")));
		CHECK(Verify->FindAttribute("http.response.status_code") == nullptr);
		CHECK(Results == TArray<bool>{ false });
	}

	SECTION("A failed verification rejects the player.")
	{
		Admission.Admit(Options, Player, OnDone);
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		HttpModule.GetRequests()[0]->Complete(503, true);
		const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
		const FRecordedSpan* const Verify = Get().FindSpan("Server.VerifyPlayer");
		REQUIRE(Connect != nullptr);
		REQUIRE(Verify != nullptr);
		CHECK(Verify->Status == ESpanStatus::Error);
		CHECK(IsText(Verify->ErrorCode, TEXT("http.error_status")));
		CHECK(GetInt64(*Verify, "http.response.status_code") == 503);
		CHECK(Connect->Status == ESpanStatus::Error);
		CHECK(IsText(Connect->ErrorCode, TEXT("session.player_rejected")));
		CHECK(Connect->bEnded);
		CHECK(Verify->bEnded);
		CHECK(Results == TArray<bool>{ false });
	}

	SECTION("Without a valid traceparent the server starts a new trace.")
	{
		Admission.Admit(TEXT("?Name=Player?traceparent=00-garbage-01"), Player, OnDone);
		const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
		REQUIRE(Connect != nullptr);
		CHECK(Connect->ParentSpanId == FSpanId());
		CHECK_FALSE(Connect->bRemoteParent);
		CHECK(Connect->Context.GetTraceId() == UE::Online::Trace::Test::FRecordingTraceProvider::MakeTraceId(1));
		CHECK_FALSE(Connect->Context.GetTraceId() == ClientJoin.GetTraceId());
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		HttpModule.GetRequests()[0]->Complete(200, true);
	}

	SECTION("The client's context is untrusted, so the server makes its own sampling decision for the client's trace.")
	{
		Get().SetRootsSampled(false);
		Admission.Admit(Options, Player, OnDone);
		const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
		const FRecordedSpan* const Verify = Get().FindSpan("Server.VerifyPlayer");
		REQUIRE(Connect != nullptr);
		REQUIRE(Verify != nullptr);
		CHECK(ClientJoin.IsSampled());
		CHECK_FALSE(Connect->Context.IsSampled());
		CHECK(Connect->Context.GetTraceId() == ClientJoin.GetTraceId());
		CHECK_FALSE(Verify->Context.IsSampled());
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		HttpModule.GetRequests()[0]->Complete(200, true);
	}

	SECTION("The server's own decision samples the client's trace; the untrusted client's sampled flag is not what decides.")
	{
		Get().SetRootsSampled(true);
		Admission.Admit(Options, Player, OnDone);
		const FRecordedSpan* const Connect = Get().FindSpan("Server.PlayerConnect");
		REQUIRE(Connect != nullptr);
		CHECK(ClientJoin.IsSampled());
		CHECK(Connect->Context.IsSampled());
		CHECK(Connect->Context.GetTraceId() == ClientJoin.GetTraceId());
		REQUIRE(HttpModule.GetRequests().Num() == 1);
		HttpModule.GetRequests()[0]->Complete(200, true);
	}
}

// Example 7: testing traced code against the recorder.
TEST_CASE_METHOD(UE::Online::Trace::Test::FScopedTestTraceProvider, "Usage - example 7: profile delta records one span", "[OnlineTracing][Usage]")
{
	FProfileCache Cache;
	Cache.ApplyDelta(MakeTestDelta(/*NumItems*/ 3));

	CHECK(Get().GetNumSpans() == 1);
	const UE::Online::Trace::Test::FRecordedSpan* Span = Get().FindSpan("Profile.ApplyDelta");
	REQUIRE(Span != nullptr);
	CHECK(Span->bEnded);
	const UE::Online::Trace::Test::FRecordedAttribute* ItemCount = Span->FindAttribute("fn.profile.item_count");
	REQUIRE(ItemCount != nullptr);
	REQUIRE(ItemCount->Value.IsType<int64>());
	CHECK(ItemCount->Value.Get<int64>() == 3);
}

} // UE::MyGame
