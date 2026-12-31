// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Algo/Find.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/StringConv.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Delegates/Delegate.h"
#include "HAL/PreprocessorHelpers.h"
#include "Online/Trace/OnlineTracing.h"
#include "Tasks/Task.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Templates/Tuple.h"
#include "Templates/TypeHash.h"
#include "Templates/UnrealTemplate.h"

// Usage examples 1 to 6, written against the API as a game module would write them; example 7 is written inline in
// RecordedUsageTests.cpp. HTTP, identity, login step and game mode types are replaced by small local stand-ins, as
// the tests depend on no engine module beyond Core.

// Example 1: declare a scope and keys.
UE_ONLINE_TRACE_DECLARE_SCOPE_EXTERN(ONLINETRACINGTESTS_API, ProfileTrace);

// Scopes and keys the later examples use.
UE_ONLINE_TRACE_DECLARE_SCOPE_EXTERN(ONLINETRACINGTESTS_API, ReplayTrace);
UE_ONLINE_TRACE_DECLARE_SCOPE_EXTERN(ONLINETRACINGTESTS_API, LoginStepTrace);
UE_ONLINE_TRACE_DECLARE_SCOPE_EXTERN(ONLINETRACINGTESTS_API, McpTrace);
UE_ONLINE_TRACE_DECLARE_SCOPE_EXTERN(ONLINETRACINGTESTS_API, SessionTrace);

namespace UE::MyGame::ProfileAttributes
{
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(HttpStatus, Int64, "http.response.status_code", None);
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(ItemCount, Int64, "fn.profile.item_count", None);
}

namespace UE::MyGame::McpAttributes
{
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(TokenExpiresInSec, Int64, "fn.mcp.token_expires_in_sec", None);
}

namespace UE::MyGame::SessionAttributes
{
	UE_ONLINE_TRACE_DECLARE_ATTRIBUTE(HasReservation, Bool, "fn.session.has_reservation", None);
}

namespace UE::MyGame
{

/** Stands in for IHttpResponse. */
struct FExampleHttpResponse
{
	int32 ResponseCode = 0;
	/** Stands in for the token lifetime, in seconds, that a grant response carries in its body. */
	int64 ExpiresInSeconds = 0;

	int32 GetResponseCode() const
	{
		return ResponseCode;
	}
};

class FExampleHttpRequest;
using FExampleHttpRequestPtr = TSharedPtr<FExampleHttpRequest>;
using FExampleHttpRequestRef = TSharedRef<FExampleHttpRequest>;
using FExampleHttpResponsePtr = TSharedPtr<FExampleHttpResponse>;
using FExampleRequestCompleteDelegate = TDelegate<void(FExampleHttpRequestPtr, FExampleHttpResponsePtr, bool)>;

/** Stands in for IHttpRequest. Complete() plays the HTTP module's part and runs the completion delegate. */
class FExampleHttpRequest : public TSharedFromThis<FExampleHttpRequest>
{
public:
	void SetURL(const FString& InUrl)
	{
		Url = InUrl;
	}

	const FString& GetURL() const
	{
		return Url;
	}

	/** Sets a header, replacing one of the same name, as IHttpRequest does; header names ignore case. */
	void SetHeader(const FString& HeaderName, const FString& HeaderValue)
	{
		if (TPair<FString, FString>* const Existing = FindHeaderEntry(*HeaderName))
		{
			Existing->Value = HeaderValue;
		}
		else
		{
			Headers.Emplace(HeaderName, HeaderValue);
		}
	}

	/** The value of the header with exactly this name, or null; the tests compare case-sensitively. */
	const FString* FindHeader(const TCHAR* HeaderName) const
	{
		const TPair<FString, FString>* const Header = Algo::FindByPredicate(Headers, [HeaderName](const TPair<FString, FString>& Entry)
		{
			return Entry.Key.Equals(HeaderName, ESearchCase::CaseSensitive);
		});
		return Header ? &Header->Value : nullptr;
	}

	int32 GetNumHeaders() const
	{
		return Headers.Num();
	}

	FExampleRequestCompleteDelegate& OnProcessRequestComplete()
	{
		return CompleteDelegate;
	}

	bool ProcessRequest()
	{
		return true;
	}

	/**
	 * Runs the completion delegate as the HTTP module would: with a response carrying ResponseCode and ExpiresInSeconds when
	 * bProcessed is true, else with no response. It runs on the calling thread, so completions never overlap.
	 */
	void Complete(const int32 ResponseCode, const bool bProcessed, const int64 ExpiresInSeconds = 0)
	{
		FExampleHttpResponsePtr Response;
		if (bProcessed)
		{
			Response = MakeShared<FExampleHttpResponse>(FExampleHttpResponse{ ResponseCode, ExpiresInSeconds });
		}
		CompleteDelegate.ExecuteIfBound(AsShared(), Response, bProcessed);
	}

private:
	TPair<FString, FString>* FindHeaderEntry(const TCHAR* HeaderName)
	{
		return Algo::FindByPredicate(Headers, [HeaderName](const TPair<FString, FString>& Header)
		{
			return Header.Key.Equals(HeaderName, ESearchCase::IgnoreCase);
		});
	}

	FString Url;
	TArray<TPair<FString, FString>> Headers;
	FExampleRequestCompleteDelegate CompleteDelegate;
};

/** Stands in for FHttpModule: creates requests and keeps them, so a test can complete them. */
class FExampleHttpModule
{
public:
	FExampleHttpRequestRef CreateRequest()
	{
		return Requests.Add_GetRef(MakeShared<FExampleHttpRequest>());
	}

	const TArray<FExampleHttpRequestRef>& GetRequests() const
	{
		return Requests;
	}

private:
	TArray<FExampleHttpRequestRef> Requests;
};

inline bool IsOk(const int32 Status)
{
	return Status >= 200 && Status < 300;
}

/**
 * Records how an HTTP request went on its client span: the status code when there was a response, then Ok for a
 * success, or an error that tells a failed status from no response at all. True when the request succeeded.
 */
template <typename SpanType>
bool SetHttpResult(const SpanType& Span, const FExampleHttpResponse* const Response, const bool bProcessed)
{
	if (Response)
	{
		UE_ONLINE_TRACE_SET_ATTR(Span, UE::MyGame::ProfileAttributes::HttpStatus, Response->GetResponseCode());
	}
	const bool bOk = bProcessed && Response && IsOk(Response->GetResponseCode());
	if (bOk)
	{
		UE_ONLINE_TRACE_SET_OK(Span);
	}
	else
	{
		UE_ONLINE_TRACE_SET_ERROR(Span, bProcessed && Response ? UE::Online::Trace::FTraceErrorCode("http.error_status") : UE::Online::Trace::FTraceErrorCode("http.no_response"));   // a short code, never free text
	}
	return bOk;
}

struct FProfileDelta
{
	TArray<int32> Items;
};

inline FProfileDelta MakeTestDelta(const int32 NumItems)
{
	FProfileDelta Delta;
	for (int32 Index = 0; Index < NumItems; ++Index)
	{
		Delta.Items.Add(Index);
	}
	return Delta;
}

// Example 2: trace synchronous work.
class FProfileCache
{
public:
	void ApplyDelta(const FProfileDelta& Delta)
	{
		UE_ONLINE_TRACE_SCOPED_SPAN(Span, ProfileTrace, "Profile.ApplyDelta");
		UE_ONLINE_TRACE_SET_ATTR(Span, UE::MyGame::ProfileAttributes::ItemCount, Delta.Items.Num());
		ApplyItems(Delta);
	}

	int32 NumApplied = 0;
	UE::Online::Trace::FSpanContext ContextDuringApply;

private:
	void ApplyItems(const FProfileDelta& Delta)
	{
		NumApplied += Delta.Items.Num();
		ContextDuringApply = UE::Online::Trace::GetCurrentSpanContext();
	}
};

// Example 3: trace an async request; the owner holds the span.
class FProfileFetch
{
	UE::Online::Trace::FOwnedSpan Span;

public:
	void Start(FExampleHttpRequest& Request)
	{
		using namespace UE::Online::Trace;
		Span = UE_ONLINE_TRACE_START_SPAN(ProfileTrace, "Profile.Fetch", { .Kind = ESpanKind::Client });
		InjectTraceparent(Request, Span.GetContext());
	}

	void OnComplete(const FExampleHttpResponse* Response, const bool bProcessed)
	{
		SetHttpResult(Span, Response, bProcessed);
		Span.End();
	}

	const UE::Online::Trace::FSpanContext& GetContext() const
	{
		return Span.GetContext();
	}
};

struct FReplayChunk
{
	int32 Size = 0;
};

// Example 4: hand work to another thread. The task returns the context current while it ran, for the tests. It runs
// on a worker, or on a thread that waits for it, and either way sees only the context it activates.
class FReplayIndexer
{
public:
	UE::Tasks::TTask<UE::Online::Trace::FSpanContext> Rebuild(TArray<FReplayChunk>&& Chunks)
	{
		UE_ONLINE_TRACE_SCOPED_SPAN(Span, ReplayTrace, "Replay.Rebuild");
		return UE::Tasks::Launch(UE_SOURCE_LOCATION, [Parent = Span.GetContext(), Chunks = MoveTemp(Chunks)]()
		{
			UE_ONLINE_TRACE_ACTIVATE(Parent);
			UE_ONLINE_TRACE_SPAN(ReplayTrace, "Replay.Index");
			return IndexReplayChunks(Chunks);
		});
	}

private:
	static UE::Online::Trace::FSpanContext IndexReplayChunks(const TArray<FReplayChunk>& Chunks)
	{
		return UE::Online::Trace::GetCurrentSpanContext();
	}
};

// Example 5: trace through layers that take no span.

/** Stands in for FOnlineAccountCredentials. */
struct FExampleAccountCredentials
{
	FString Type;
	FString Token;
};

/** Stands in for FOnlineError. */
struct FExampleOnlineError
{
	bool bSucceeded = true;
	FString ErrorCode;

	bool WasSuccessful() const
	{
		return bSucceeded;
	}

	const FString& GetErrorCode() const
	{
		return ErrorCode;
	}
};

/** Stands in for FOnlineIdentityMcp: sends the token request, then the queries that complete a login. */
class FExampleIdentityMcp
{
public:
	explicit FExampleIdentityMcp(FExampleHttpModule& InHttpModule)
		: HttpModule(InHttpModule)
	{
	}

	/** A request still pending when this goes completes into nothing. */
	~FExampleIdentityMcp()
	{
		for (const TPair<FExampleHttpRequestPtr, FPendingAuthUser>& Pending : UserAuthRequests)
		{
			Pending.Key->OnProcessRequestComplete().Unbind();
		}
		for (const TPair<FExampleHttpRequestPtr, FPendingQuery>& Pending : UserInfoRequests)
		{
			Pending.Key->OnProcessRequestComplete().Unbind();
		}
	}

	FExampleIdentityMcp(const FExampleIdentityMcp&) = delete;
	FExampleIdentityMcp& operator=(const FExampleIdentityMcp&) = delete;

	bool Login(const int32 LocalUserNum, const FExampleAccountCredentials& AccountCredentials)
	{
		using namespace UE::Online::Trace;
		// Keyed by the user and this login, so overlapping logins for one user each keep their own span.
		const FLoginKey LoginKey(LocalUserNum, NextLoginId++);
		// No parent given, so the parent is the thread's current span: the caller's login step.
		FOwnedSpan& LoginSpan = McpLoginSpans.Add(LoginKey, UE_ONLINE_TRACE_START_SPAN(McpTrace, "Mcp.Login"));
		UE_ONLINE_TRACE_ACTIVATE(LoginSpan);

		FExampleHttpRequestRef HttpRequest = HttpModule.CreateRequest();
		HttpRequest->OnProcessRequestComplete().BindRaw(this, &FExampleIdentityMcp::Login_HttpRequestComplete);
		FPendingAuthUser& PendingOp = UserAuthRequests.Add(HttpRequest, FPendingAuthUser(LoginKey));
		PendingOp.RequestSpan = UE_ONLINE_TRACE_START_SPAN(McpTrace, "Mcp.GrantToken", { .Kind = ESpanKind::Client });
		InjectTraceparent(*HttpRequest, PendingOp.RequestSpan.GetContext());
		return HttpRequest->ProcessRequest();
	}

	/** The login results reported, as (LocalUserNum, bWasSuccessful), in order. */
	TArray<TTuple<int32, bool>> LoginCompletions;

private:
	/** A login: the local user, then a number no other login of this object has. */
	using FLoginKey = TTuple<int32, int32>;

	struct FPendingAuthUser
	{
		FPendingAuthUser() = default;

		explicit FPendingAuthUser(const FLoginKey& InLoginKey)
			: LoginKey(InLoginKey)
		{
		}

		FLoginKey LoginKey;
		UE::Online::Trace::FOwnedSpan RequestSpan;
	};

	struct FPendingQuery
	{
		FLoginKey LoginKey;
		UE::Online::Trace::FOwnedSpan RequestSpan;
	};

	void Login_HttpRequestComplete(FExampleHttpRequestPtr HttpRequest, FExampleHttpResponsePtr HttpResponse, const bool bSucceeded)
	{
		FPendingAuthUser PendingOp;
		if (!UserAuthRequests.RemoveAndCopyValue(HttpRequest, PendingOp))
		{
			return;
		}
		const bool bGranted = EndRequestSpan(PendingOp.RequestSpan, HttpResponse, bSucceeded);
		if (!bGranted)
		{
			const FExampleOnlineError Error{ false, TEXT("errors.com.epicgames.account.invalid_token") };
			EndLoginSpan(PendingOp.LoginKey, Error);
			LoginCompletions.Emplace(PendingOp.LoginKey.Get<0>(), false);
			return;
		}

		// The event goes on the layer's own span: code can parent to the current span, but not write to it.
		UE::Online::Trace::FOwnedSpan* const LoginSpan = McpLoginSpans.Find(PendingOp.LoginKey);
		if (!LoginSpan)
		{
			return;
		}
		UE_ONLINE_TRACE_ADD_EVENT(*LoginSpan, "token_granted", McpAttributes::TokenExpiresInSec, HttpResponse->ExpiresInSeconds);

		// Nothing is current in a completion callback; activating Mcp.Login again parents the queries below.
		UE_ONLINE_TRACE_ACTIVATE(*LoginSpan);
		StartAsyncLoginTasks(PendingOp.LoginKey);
	}

	void StartAsyncLoginTasks(const FLoginKey& LoginKey)
	{
		NumPendingTasks.Add(LoginKey, 2);
		QueryLoggedInUserInfo(LoginKey, "Mcp.QueryUserInfo");
		QueryLoggedInUserInfo(LoginKey, "Mcp.QueryExternalAuths");
	}

	// Sends one of the queries StartAsyncLoginTasks starts, as a client span named SpanName. It takes no span; its
	// parent is whatever is current.
	bool QueryLoggedInUserInfo(const FLoginKey& LoginKey, const UE::Online::Trace::FSpanName SpanName)
	{
		using namespace UE::Online::Trace;
		FExampleHttpRequestRef HttpRequest = HttpModule.CreateRequest();
		HttpRequest->OnProcessRequestComplete().BindRaw(this, &FExampleIdentityMcp::Query_HttpRequestComplete);
		FPendingQuery& PendingOp = UserInfoRequests.Add(HttpRequest, FPendingQuery{ LoginKey });
		PendingOp.RequestSpan = UE_ONLINE_TRACE_START_SPAN(McpTrace, SpanName, { .Kind = ESpanKind::Client });
		InjectTraceparent(*HttpRequest, PendingOp.RequestSpan.GetContext());
		return HttpRequest->ProcessRequest();
	}

	void Query_HttpRequestComplete(FExampleHttpRequestPtr HttpRequest, FExampleHttpResponsePtr HttpResponse, const bool bSucceeded)
	{
		FPendingQuery PendingOp;
		if (!UserInfoRequests.RemoveAndCopyValue(HttpRequest, PendingOp))
		{
			return;
		}
		const bool bQueried = EndRequestSpan(PendingOp.RequestSpan, HttpResponse, bSucceeded);
		if (!bQueried)
		{
			LoginErrors.Add(PendingOp.LoginKey, FExampleOnlineError{ false, TEXT("errors.com.epicgames.account.query_failed") });
		}
		int32* const NumPending = NumPendingTasks.Find(PendingOp.LoginKey);
		if (NumPending && --*NumPending == 0)
		{
			FinalizeAsyncLoginTasks(PendingOp.LoginKey);
		}
	}

	void FinalizeAsyncLoginTasks(const FLoginKey& LoginKey)
	{
		FExampleOnlineError LoginError;
		LoginErrors.RemoveAndCopyValue(LoginKey, LoginError);
		NumPendingTasks.Remove(LoginKey);
		EndLoginSpan(LoginKey, LoginError);
		LoginCompletions.Emplace(LoginKey.Get<0>(), LoginError.WasSuccessful());
	}

	/** Records the request's result on its span, as in example 3, and ends it. True when the request succeeded. */
	static bool EndRequestSpan(UE::Online::Trace::FOwnedSpan& RequestSpan, const FExampleHttpResponsePtr& HttpResponse, const bool bSucceeded)
	{
		const bool bOk = SetHttpResult(RequestSpan, HttpResponse.Get(), bSucceeded);
		RequestSpan.End();
		return bOk;
	}

	// A layer's codes come from a server, so a span reports one of a fixed set instead.
	static UE::Online::Trace::FTraceErrorCode ToTraceErrorCode(const FExampleOnlineError& Error)
	{
		if (Error.GetErrorCode().Equals(TEXT("errors.com.epicgames.account.invalid_token"), ESearchCase::CaseSensitive))
		{
			return "mcp.invalid_token";
		}
		if (Error.GetErrorCode().Equals(TEXT("errors.com.epicgames.account.query_failed"), ESearchCase::CaseSensitive))
		{
			return "mcp.query_failed";
		}
		return "mcp.login_failed";
	}

	// Ends this login's Mcp.Login span with the result the layer is about to report.
	void EndLoginSpan(const FLoginKey& LoginKey, const FExampleOnlineError& Result)
	{
		UE::Online::Trace::FOwnedSpan LoginSpan;
		McpLoginSpans.RemoveAndCopyValue(LoginKey, LoginSpan);
		if (Result.WasSuccessful())
		{
			UE_ONLINE_TRACE_SET_OK(LoginSpan);
		}
		else
		{
			UE_ONLINE_TRACE_SET_ERROR(LoginSpan, ToTraceErrorCode(Result));
		}
		LoginSpan.End();
	}

	FExampleHttpModule& HttpModule;
	TMap<FLoginKey, UE::Online::Trace::FOwnedSpan> McpLoginSpans;
	TMap<FExampleHttpRequestPtr, FPendingAuthUser> UserAuthRequests;
	TMap<FExampleHttpRequestPtr, FPendingQuery> UserInfoRequests;
	TMap<FLoginKey, int32> NumPendingTasks;
	TMap<FLoginKey, FExampleOnlineError> LoginErrors;
	int32 NextLoginId = 0;
};

/** Stands in for a login step's context: the step framework starts its span with the step and ends it after. */
class FExampleLoginStepContext
{
public:
	explicit FExampleLoginStepContext(UE::Online::Trace::FOwnedSpan&& InSpan)
		: Span(MoveTemp(InSpan))
	{
	}

	const UE::Online::Trace::FOwnedSpan& GetSpan() const
	{
		return Span;
	}

	void Complete()
	{
		Span.End();
	}

private:
	UE::Online::Trace::FOwnedSpan Span;
};

/** Stands in for UOnlineAccountCommon. */
class FExampleAccountCommon
{
public:
	FExampleAccountCommon(FExampleIdentityMcp& InOnlineIdentity, const int32 InControllerId)
		: OnlineIdentity(&InOnlineIdentity)
		, ControllerId(InControllerId)
	{
	}

	// The identity interface takes no span, so the step makes its span current for the call.
	void LoginStep_LoggingIn(const TSharedRef<FExampleLoginStepContext>& LoginStepContext)
	{
		UE_ONLINE_TRACE_ACTIVATE(LoginStepContext->GetSpan());
		OnlineIdentity->Login(ControllerId, AccountCredentials);
	}

private:
	FExampleIdentityMcp* OnlineIdentity;
	int32 ControllerId;
	FExampleAccountCredentials AccountCredentials{ TEXT("exchangecode"), TEXT("code") };
};

// Example 6: continue a trace on the server, and add to it.

/** Stands in for FUniqueNetIdRepl. */
struct FExamplePlayerId
{
	FString Id;

	bool operator==(const FExamplePlayerId& Other) const
	{
		return Id.Equals(Other.Id, ESearchCase::CaseSensitive);
	}

	friend uint32 GetTypeHash(const FExamplePlayerId& PlayerId)
	{
		return GetTypeHash(PlayerId.Id);
	}
};

/** Stands in for UGameplayStatics::ParseOption: reads Key from travel options such as "?Name=Value?Other=1". */
inline FString ParseExampleOption(const FString& Options, const TCHAR* const Key)
{
	TArray<FString> Pairs;
	Options.ParseIntoArray(Pairs, TEXT("?"));
	const FString Prefix = FString(Key) + TEXT("=");
	for (const FString& Pair : Pairs)
	{
		if (Pair.StartsWith(Prefix, ESearchCase::CaseSensitive))
		{
			return Pair.RightChop(Prefix.Len());
		}
	}
	return FString();
}

/** Admits a joining player on a dedicated server, continuing the client's join trace. */
class FPlayerAdmission
{
public:
	explicit FPlayerAdmission(FExampleHttpModule& InHttpModule)
		: HttpModule(InHttpModule)
	{
	}

	// Called from the game mode's PreLoginAsync with the URL options the player travelled with.
	void Admit(const FString& Options, const FExamplePlayerId& PlayerId, TFunction<void(bool)>&& OnDone)
	{
		using namespace UE::Online::Trace;
		// The client is not trusted: its trace id is kept, and the server makes its own sampling decision.
		const FSpanContext Remote = ParseTraceparent(ParseExampleOption(Options, TEXT("traceparent")), EPeerTrust::Untrusted);
		TSharedRef<FOwnedSpan> ConnectSpan = MakeShared<FOwnedSpan>(UE_ONLINE_TRACE_START_SPAN(SessionTrace,
			"Server.PlayerConnect", { .Kind = ESpanKind::Server, .Parent = Remote }));

		// Direct work: activating the connect span makes the scoped span below its child. The block ends both
		// before a rejection is handled, so the callback runs under nothing the server started.
		bool bReserved = false;
		{
			UE_ONLINE_TRACE_ACTIVATE(*ConnectSpan);
			UE_ONLINE_TRACE_SCOPED_SPAN(CheckSpan, SessionTrace, "Server.CheckReservation");
			bReserved = Reservations.Contains(PlayerId);
			UE_ONLINE_TRACE_SET_ATTR(CheckSpan, SessionAttributes::HasReservation, bReserved);
		}
		if (!bReserved)
		{
			UE_ONLINE_TRACE_SET_ERROR(*ConnectSpan, "session.no_reservation");
			ConnectSpan->End();
			OnDone(false);
			return;
		}

		// A service call: a client span under the connect span; traceparent lets the service add its own span.
		TSharedRef<FOwnedSpan> VerifySpan = MakeShared<FOwnedSpan>(UE_ONLINE_TRACE_START_SPAN(SessionTrace,
			"Server.VerifyPlayer", { .Kind = ESpanKind::Client, .Parent = *ConnectSpan }));
		FExampleHttpRequestRef Request = HttpModule.CreateRequest();
		Request->SetURL(GetVerifyUrl(PlayerId));
		InjectTraceparent(*Request, VerifySpan->GetContext());
		Request->OnProcessRequestComplete().BindLambda(
			[ConnectSpan, VerifySpan, OnDone = MoveTemp(OnDone)](FExampleHttpRequestPtr, FExampleHttpResponsePtr Response, bool bProcessed)
			{
				const bool bVerified = SetHttpResult(*VerifySpan, Response.Get(), bProcessed);
				if (bVerified)
				{
					UE_ONLINE_TRACE_SET_OK(*ConnectSpan);
				}
				else
				{
					UE_ONLINE_TRACE_SET_ERROR(*ConnectSpan, "session.player_rejected");
				}
				VerifySpan->End();
				ConnectSpan->End();
				OnDone(bVerified);
			});
		Request->ProcessRequest();
	}

	TSet<FExamplePlayerId> Reservations;

private:
	static FString GetVerifyUrl(const FExamplePlayerId& PlayerId)
	{
		return FString(TEXT("https://verify.example/players/")) + PlayerId.Id;
	}

	FExampleHttpModule& HttpModule;
};

} // UE::MyGame
