// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Containers/BackgroundableTicker.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Http.h"
#include "HttpModule.h"
#include "HttpManager.h"
#include "HttpRetrySystem.h"
#include "Logging/LogScopedVerbosityOverride.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/SourceLocation.h"
#include "Ssl.h"
#include "TestHarness.h"
#include "TestMacros/ExpectedLogs.h"

/**
 *  Shared fixture utilities for WebTests (Http and WebSockets tests)
 *  -----------------------------------------------------------------------
 *
 *  Contains:
 *  - CVarHttpInsecureProtocolEnabled extern (defined in HttpModule.cpp)
 *  - FWebTestSettings: command-line driven server address and verbosity helpers
 *  - FWebTestTickRunner: engine tick simulation with quit-requested loop
 *  - FHttpTestLogLevelInitializer: scoped log verbosity helper for tests
 *  - FMockHttpModule: exposes protected FHttpModule members for testing
 *  - FMockRetryManager: exposes protected FHttpRetrySystem::FManager members
 *  - FHttpModuleTestFixture: base fixture for HTTP module tests
 *  - FWaitUntilCompleteHttpFixture: fixture with request-completion tracking
 *  - FExpectedLogs: log lines a test expects, held until its fixture has been destroyed
 *
 *  -----------------------------------------------------------------------
 */

#define HTTP_TAG "[HTTP]"

/** Defined in HttpModule.cpp — allows tests to connect over plain http:// / ws:// */
#if !UE_BUILD_SHIPPING
extern TAutoConsoleVariable<bool> CVarHttpInsecureProtocolEnabled;
#endif

/** Defined in HttpManager.cpp — controls random event loop injection for testing */
extern TAutoConsoleVariable<int32> CVarHttpEventLoopEnableChance;

class FMockHttpModule : public FHttpModule
{
public:
	using FHttpModule::HttpConnectionTimeout;
	using FHttpModule::HttpTotalTimeout;
	using FHttpModule::HttpActivityTimeout;
};

/**
 * Holds the log lines a test expects until it is destroyed, as EXPECT_LOG does until the end of a block. A fixture
 * derives from it ahead of what it builds on, so the lines its teardown logs (requests or connections still in flight,
 * module shutdown) are expected too.
 */
class FExpectedLogs
{
public:
	static constexpr FExpectedLogCount AnyNumber = FExpectedLogCount::AnyNumber();
	static constexpr FExpectedLogCount AtLeastOnce = FExpectedLogCount::AtLeastOnce();
	static constexpr FExpectedLogCount Never = FExpectedLogCount::Never();

	static constexpr FExpectedLogCount Exactly(int32 Count)
	{
		return FExpectedLogCount::Exactly(Count);
	}

	/** Expects lines of the category and verbosity whose message matches Text. A count which does not agree is reported at Location, as MacroName. */
	void ExpectLog(const FLogCategoryBase& Category, ELogVerbosity::Type Verbosity, FStringView Text, FExpectedLogCount Count,
		EAutomationExpectedMessageFlags::MatchType CompareType = EAutomationExpectedMessageFlags::Contains,
		UE::FSourceLocation Location = UE::FSourceLocation::Current(), const char* MacroName = "EXPECT_LOG")
	{
		Add(FExpectedLogScope(Category, Verbosity, Text, Count, CompareType), Location, MacroName);
	}

	/** Same, for a category this module cannot reference, e.g. one of another module's private categories */
	void ExpectLog(FName CategoryName, ELogVerbosity::Type Verbosity, FStringView Text, FExpectedLogCount Count,
		EAutomationExpectedMessageFlags::MatchType CompareType = EAutomationExpectedMessageFlags::Contains,
		UE::FSourceLocation Location = UE::FSourceLocation::Current(), const char* MacroName = "EXPECT_LOG")
	{
		Add(FExpectedLogScope(CategoryName, Verbosity, Text, Count, CompareType), Location, MacroName);
	}

private:
	void Add(FExpectedLogScope&& Scope, const UE::FSourceLocation& Location, const char* MacroName)
	{
		ExpectedLogs.Add(MakeUnique<UE::LowLevelTests::FExpectedLog>(MoveTemp(Scope), Catch::SourceLineInfo(Location.GetFileName(), Location.GetLine()), MacroName));
	}

	TArray<TUniquePtr<UE::LowLevelTests::FExpectedLog>> ExpectedLogs;
};

/**
 * Holds the log lines a test expects until its fixture has been destroyed: the fixture teardown waits for the requests
 * still in flight and shuts the http module down, which logs too. Use it through TExpectLogs.
 */
class FExpectedHttpLogs : public FExpectedLogs
{
public:
	/** Expects LogHttp warnings whose message contains Text. A count which does not agree is reported at Location. */
	void ExpectWarning(const TCHAR* Text, FExpectedLogCount Count = FExpectedLogCount::Exactly(1), EAutomationExpectedMessageFlags::MatchType CompareType = EAutomationExpectedMessageFlags::Contains,
		UE::FSourceLocation Location = UE::FSourceLocation::Current())
	{
		ExpectLog(LogHttp, ELogVerbosity::Warning, Text, Count, CompareType, Location);
	}

	/** Expects no LogHttp warning whose message contains Text */
	void ExpectNoWarning(const TCHAR* Text, UE::FSourceLocation Location = UE::FSourceLocation::Current())
	{
		ExpectLog(LogHttp, ELogVerbosity::Warning, Text, Never, EAutomationExpectedMessageFlags::Contains, Location, "EXPECT_NO_LOG");
	}

	/** Requests which fail, and the lines about why, which some http backends log, each in its own words */
	void ExpectFailedRequests(FExpectedLogCount Count, UE::FSourceLocation Location = UE::FSourceLocation::Current())
	{
		ExpectWarning(TEXT("completed with reason"), Count, EAutomationExpectedMessageFlags::Contains, Location);
		ExpectRequestFailureDetails();
	}

	/** Lines about why a request failed, which some http backends log, each in its own words */
	void ExpectRequestFailureDetails()
	{
		ExpectWarning(TEXT("libcurl"), AnyNumber);
		ExpectWarning(TEXT("Http request failed - "), AnyNumber);
		ExpectWarning(TEXT(", ErrorCode: 0x"), AnyNumber);
		ExpectWarning(TEXT(" memory stats: "), AnyNumber);
	}

	/** A connection timeout shorter than the activity timeout, which some http backends warn about for each request */
	void ExpectShortConnectionTimeoutNotice()
	{
		ExpectWarning(TEXT("HttpConnectionTimeout can't be less than HttpActivityTimeout"), AnyNumber);
	}

	/** Uploading a file which cannot be read, which some http backends report in their own words */
	void ExpectUploadFileFailureDetails()
	{
		ExpectWarning(TEXT("Failed to open"), AnyNumber);
		ExpectWarning(TEXT("failed to get file size"), AnyNumber);
		ExpectWarning(TEXT("Could not create native stream from stream source"), AnyNumber);
	}

	/**
	 * Lines about the requests still in flight when the http manager flushes or shuts down, and about requests which
	 * waited long in the queue. How many depends on timing, and most are not logged when the application runs unattended.
	 */
	void ExpectOutstandingRequestsReport()
	{
		ExpectWarning(TEXT("[FHttpManager::Flush] "), AnyNumber);
		ExpectWarning(TEXT("[FHttpManager::Shutdown] Unbinding delegates for"), AnyNumber);
		ExpectWarning(TEXT("outstanding Http Requests."), AnyNumber);
		ExpectWarning(TEXT("\tverb=["), AnyNumber);
		ExpectWarning(TEXT(" waited in queue for "), AnyNumber);
	}

	/** Retries of the retry system, and the log verbosity changes it makes when configured to */
	void ExpectRetries(FExpectedLogCount Count, UE::FSourceLocation Location = UE::FSourceLocation::Current())
	{
		ExpectWarning(TEXT("Retry "), Count, EAutomationExpectedMessageFlags::Contains, Location);
		ExpectWarning(TEXT("HttpRetry: "), AnyNumber);
	}
};

/** Fixture which can expect log lines, destroyed after FixtureType so the lines logged by its teardown are expected too */
template <typename FixtureType>
class TExpectLogs : public FExpectedHttpLogs, public FixtureType
{
};

class FHttpTestLogLevelInitializer
{
public:
	FHttpTestLogLevelInitializer(bool bInVeryVerbose)
		: OldVerbosity(LogHttp.GetVerbosity())
		, bVeryVerbose(bInVeryVerbose)
	{
		if (bVeryVerbose)
		{
			LogHttp.SetVerbosity(ELogVerbosity::VeryVerbose);
			LogSsl.SetVerbosity(ELogVerbosity::VeryVerbose);
		}
	}

	~FHttpTestLogLevelInitializer()
	{
		ResumeLogVerbosity();
	}

	void DisableWarningsInThisTest()
	{
		if (!bVeryVerbose)
		{
			LogHttp.SetVerbosity(ELogVerbosity::Error);
			LogSsl.SetVerbosity(ELogVerbosity::Error);
		}
	}

	void ResumeLogVerbosity()
	{
		if (OldVerbosity != LogHttp.GetVerbosity())
		{
			LogHttp.SetVerbosity(OldVerbosity);
			LogSsl.SetVerbosity(OldVerbosity);
		}
	}

	ELogVerbosity::Type OldVerbosity;
	bool bVeryVerbose = false;
};

class FMockRetryManager : public FHttpRetrySystem::FManager
{
public:
	using FHttpRetrySystem::FManager::FManager;
	using FHttpRetrySystem::FManager::RequestList;
	using FHttpRetrySystem::FManager::FHttpRetryRequestEntry;
	using FHttpRetrySystem::FManager::RetryTimeoutRelativeSecondsDefault;
	using FHttpRetrySystem::FManager::RetryLimitCountDefault;
	using FHttpRetrySystem::FManager::RetryLimitCountForConnectionErrorDefault;

	bool IsEmpty()
	{
		FScopeLock ScopeLock(&RequestListLock);
		return RequestList.IsEmpty();
	}

	/** @return the number of times the first pending entry has been retried, or 0 when there is none */
	uint32 GetFirstEntryRetryCount()
	{
		FScopeLock ScopeLock(&RequestListLock);
		return RequestList.IsEmpty() ? 0 : RequestList[0].CurrentRetryCount;
	}

	/** @return true when the first pending entry has been retried at least once and is now waiting in back-off */
	bool IsFirstEntryParkedAfterRetry()
	{
		FScopeLock ScopeLock(&RequestListLock);
		return !RequestList.IsEmpty()
			&& RequestList[0].CurrentRetryCount > 0
			&& RequestList[0].Request->GetRetryStatus() == FHttpRetrySystem::FRequest::EStatus::ProcessingLockout;
	}
};

/**
 * Parses web test runtime settings from the command line.
 * Http and WebSocket tests may use different ports on the same server host.
 *
 * Command-line parameters:
 *   -web_server_ip=<ip>                    (default: 127.0.0.1)
 *   -web_server_http_port=<port>            (default: 8000)
 *   -web_server_websockets_port=<port>      (default: 8001)
 *   -very_verbose=true                      (default: false) — enables VeryVerbose log level
 *   -ssl_http_test_root_in_os_store=true    (default: false) - the SSL test root is installed in the OS trust store,
 *                                           so Http backends which only use that store can run the [SSL] cases that need it
 *
 * TLS ports are not set here: the test server publishes them, see WebTestsSslBootstrap.h.
 */
struct FWebTestSettings
{
	FWebTestSettings()
		: WebServerIp(TEXT("127.0.0.1"))
		, WebServerHttpPort(8000)
		, WebServerWsPort(8001)
		, bVeryVerbose(false)
		, bSslHttpTestRootInOsStore(false)
	{
		FParse::Value(FCommandLine::Get(), TEXT("web_server_ip="), WebServerIp);
		FParse::Value(FCommandLine::Get(), TEXT("web_server_http_port="), WebServerHttpPort);
		FParse::Value(FCommandLine::Get(), TEXT("web_server_websockets_port="), WebServerWsPort);
		FParse::Bool(FCommandLine::Get(), TEXT("very_verbose="), bVeryVerbose);
		FParse::Bool(FCommandLine::Get(), TEXT("ssl_http_test_root_in_os_store="), bSslHttpTestRootInOsStore);
	}

	/** Base HTTP URL: "http://<ip>:<port>" */
	FString HttpUrlBase() const { return FString::Format(TEXT("http://{0}:{1}"), { *WebServerIp, WebServerHttpPort }); }

	/** URL prefix for the http test routes: "http://<ip>:<port>/webtests/httptests" */
	FString UrlHttpTests() const { return FString::Format(TEXT("{0}/webtests/httptests"), { *HttpUrlBase() }); }

	/** Base WebSocket URL: "ws://<ip>:<wsport>" */
	FString WsUrlBase() const { return FString::Format(TEXT("ws://{0}:{1}"), { *WebServerIp, WebServerWsPort }); }

	/** URL prefix for the websocket test routes: "ws://<ip>:<wsport>/webtests/websocketstests" */
	FString UrlWebSocketsTests() const { return FString::Format(TEXT("{0}/webtests/websocketstests"), { *WsUrlBase() }); }

	/** Server address as it appears in a URL authority, with an IPv6 literal in brackets */
	FString UrlHost() const { return WebServerIp.Contains(TEXT(":")) ? FString::Format(TEXT("[{0}]"), { *WebServerIp }) : WebServerIp; }

	/** Base HTTPS URL for one of the TLS ports of the server: "https://<ip>:<port>" */
	FString HttpsUrlBase(uint32 Port) const { return FString::Format(TEXT("https://{0}:{1}"), { *UrlHost(), Port }); }

	/** Base secure WebSocket URL for one of the TLS ports of the server: "wss://<ip>:<port>" */
	FString WssUrlBase(uint32 Port) const { return FString::Format(TEXT("wss://{0}:{1}"), { *UrlHost(), Port }); }

	FString WebServerIp;
	uint32  WebServerHttpPort;
	uint32  WebServerWsPort;
	bool    bVeryVerbose;
	bool    bSslHttpTestRootInOsStore;
};

namespace UE::WebTests
{

/**
 * @return a directory the tests can write their files to: the user settings dir, or where that is not writable the
 * project saved dir, then the user temp dir. Probed on the first call; empty when none of them could be written to.
 */
const FString& GetWritableTestDir();

/** @return the path of FileName in GetWritableTestDir(); fails the running test when no directory is writable */
FString GetWritableTestFilePath(const TCHAR* FileName);

} // UE::WebTests

/**
 * Helper that provides engine-tick simulation for integration tests that drive async operations
 * (Http requests, WebSocket connections, etc.) from the game thread.
 *
 * Drives FTSBackgroundableTicker and FTSTicker at 60 FPS until RequestQuit() is called.
 * Intended to be used as a member variable in test fixtures, not as a base class.
 */
class FWebTestTickRunner
{
public:
	void SimulateEngineTick()
	{
		FTSBackgroundableTicker::GetCoreTicker().Tick(TickFrequency);
		FTSTicker::GetCoreTicker().Tick(TickFrequency);
		FPlatformProcess::Sleep(TickFrequency);
	}

	void RunUntilQuitRequested()
	{
		while (!bQuitRequested)
		{
			SimulateEngineTick();
		}
	}

	float TickFrequency  = 1.0f / 60; /*60 FPS*/
	bool  bQuitRequested = false;
	bool  bSucceeded     = false;
};

class FHttpModuleTestFixture
{
public:
	FHttpModuleTestFixture()
		: bRunHeavyTests(false)
		, bRetryEnabled(true)
		, bEventLoopEnabled(true)
	{
		FParse::Bool(FCommandLine::Get(), TEXT("run_heavy_tests="), bRunHeavyTests);
		FParse::Bool(FCommandLine::Get(), TEXT("retry_enabled="), bRetryEnabled);
		FParse::Bool(FCommandLine::Get(), TEXT("eventloop_enabled="), bEventLoopEnabled);
		FParse::Value(FCommandLine::Get(), TEXT("web_server_unix_socket="), WebServerUnixSocket);

		CVarHttpEventLoopEnableChance->Set(bEventLoopEnabled ? 100 : 0);

		InitModule();

#if !UE_BUILD_SHIPPING
		CVarHttpInsecureProtocolEnabled->Set(true);
#endif
	}

	void InitModule()
	{
		HttpModule = new FMockHttpModule();
		HttpModule->StartupModule();
		if (bRetryEnabled)
		{
			HttpRetryManager = MakeShared<FMockRetryManager>(FHttpRetrySystem::FRetryLimitCountSetting(0), FHttpRetrySystem::FRetryTimeoutRelativeSecondsSetting(/*RetryTimeoutRelativeSeconds*/));
		}
	}

	void ShutdownModule()
	{
		HttpRetryManager = nullptr;

		if (HttpModule)
		{
			HttpModule->ShutdownModule();
			delete HttpModule;
			HttpModule = nullptr;
		}
	}

	virtual ~FHttpModuleTestFixture()
	{
		ShutdownModule();
	}

	void DisableWarningsInThisTest()
	{
		HttpTestLogLevelInitializer.DisableWarningsInThisTest();
	}

	void ResumeLogVerbosity()
	{
		HttpTestLogLevelInitializer.ResumeLogVerbosity();
	}

	TSharedRef<IHttpRequest> CreateRequest()
	{
		return bRetryEnabled ? HttpRetryManager->CreateRequest() : HttpModule->CreateRequest();
	}

	void SetInvalidDomainToTestConnectTimeout() { Settings.WebServerIp = TEXT("10.255.255.1"); Settings.WebServerHttpPort = 8765; }
	const FString UrlDomain() const { return FString::Format(TEXT("{0}:{1}"), { *Settings.WebServerIp, Settings.WebServerHttpPort }); }
	const FString UrlHttpTests() const { return Settings.UrlHttpTests(); }
	const FString UrlToTestMethods() const { return FString::Format(TEXT("{0}/methods"), { *UrlHttpTests() }); }
	const FString UrlStreamDownload(uint32 Chunks, uint32 ChunkSize, uint32 ChunkLatency=0) { return FString::Format(TEXT("{0}/streaming_download/{1}/{2}/{3}/"), { *UrlHttpTests(), Chunks, ChunkSize, ChunkLatency }); }
	const FString UrlStreamUpload() { return FString::Format(TEXT("{0}/streaming_upload_put"), { *UrlHttpTests() }); }
	const FString UrlStreamUploadPost() { return FString::Format(TEXT("{0}/streaming_upload_post"), { *UrlHttpTests() }); }
	const FString UrlMockLatency(uint32 Latency) const { return FString::Format(TEXT("{0}/mock_latency/{1}/"), { *UrlHttpTests(), Latency }); }
	const FString UrlMockStatus(uint32 StatusCode) const { return FString::Format(TEXT("{0}/mock_status/{1}/"), { *UrlHttpTests(), StatusCode }); }
	const FString UrlUnixSocketHttpTests() const { return "http://localhost/webtests/unixsockettests"; }
	const FString UrlPostEchoBody() const { return FString::Format(TEXT("{0}/post_echo_body"), { *UrlHttpTests() }); }

	/**
	 * Measures how fast this device downloads from the web server, so a test can size a download to the connection.
	 * The first call blocks while it downloads from the web server and ticks the http manager, so call it before the test
	 * starts its own requests or threads. It fails the test when a download fails. The result is cached once measured.
	 *
	 * @return The download speed in bytes per second, never 0
	 */
	uint64 GetDownloadBytesPerSecond();

	/**
	 * Sizes the chunks of downloads that a test abandons. Data already in transit for an abandoned download keeps a slow
	 * device connection busy and starves the requests of the tests that follow, so the downloads together are sized to
	 * what the connection moves in a few seconds.
	 *
	 * @param TotalChunks The number of chunks in all the downloads together
	 * @param MaxChunkSize The chunk size to use when the connection is fast enough for it
	 * @return The chunk size in bytes
	 */
	uint32 GetAbandonedDownloadChunkSize(uint32 TotalChunks, uint32 MaxChunkSize);

	FWebTestSettings Settings;
	FString WebServerUnixSocket;
	FMockHttpModule* HttpModule = nullptr;
	bool bRunHeavyTests;
	bool bRetryEnabled;
	bool bEventLoopEnabled;
	FHttpTestLogLevelInitializer HttpTestLogLevelInitializer { Settings.bVeryVerbose };
	TSharedPtr<FMockRetryManager> HttpRetryManager;
};

DECLARE_MULTICAST_DELEGATE(FHttpTestOnExitDelegate);

class FWaitUntilCompleteHttpFixture : public FHttpModuleTestFixture
{
public:
	FWaitUntilCompleteHttpFixture()
	{
		AddedHandle = HttpModule->GetHttpManager().OnRequestAdded().AddRaw(this, &FWaitUntilCompleteHttpFixture::OnRequestAdded);
		CompletedHandle = HttpModule->GetHttpManager().OnRequestCompleted().AddRaw(this, &FWaitUntilCompleteHttpFixture::OnRequestCompleted);

		LastTick = FPlatformTime::Seconds();
	}

	~FWaitUntilCompleteHttpFixture()
	{
		WaitUntilAllHttpRequestsComplete();

		CHECK(ExpectingExtraCallbacks == 0);

		OnExitCallback.Broadcast();

		HttpModule->GetHttpManager().OnRequestAdded().Remove(AddedHandle);
		HttpModule->GetHttpManager().OnRequestCompleted().Remove(CompletedHandle);
	}

	void OnRequestAdded(const FHttpRequestRef& Request)
	{
		++OngoingRequests;
	}

	void OnRequestCompleted(const FHttpRequestRef& Request)
	{
		ensure(--OngoingRequests >= 0);
	}

	void TickHttpManager()
	{
		double Now = FPlatformTime::Seconds();
		double Duration = Now - LastTick;
		LastTick = Now;
		HttpModule->GetHttpManager().Tick(Duration);
		FPlatformProcess::Sleep(TickFrequency);
	}

	void WaitUntilAllHttpRequestsComplete()
	{
		while (HasOngoingRequest())
		{
			TickHttpManager();
		}

		TickHttpManager();
	}

	bool HasOngoingRequest() const
	{
		return OngoingRequests != 0 || (bRetryEnabled && !HttpRetryManager->IsEmpty());
	}

	std::atomic<int32> OngoingRequests = 0;
	float TickFrequency = 1.0f / 60; /*60 FPS*/;
	double LastTick = 0.0;

	uint32 RetryLimitCount = 0;
	uint32 ExpectingExtraCallbacks = 0;
	FDelegateHandle AddedHandle;
	FDelegateHandle CompletedHandle;
	FHttpTestOnExitDelegate OnExitCallback;
};
