// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HttpConnection.h"
#include "HttpListener.h"
#include "HttpPath.h"
#include "HttpRouter.h"
#include "HttpServerConfig.h"
#include "HttpServerConstantsPrivate.h"
#include "HttpServerFieldSyntax.h"
#include "HttpServerModule.h"
#include "HttpServerRequest.h"
#include "HttpServerResponse.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IHttpRouter.h"
#include "IPAddress.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopedCVar.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include <limits>

#if PLATFORM_WINDOWS
#include "Windows/AllowWindowsPlatformTypes.h"
#include <winsock2.h>
#include "Windows/HideWindowsPlatformTypes.h"
#else
#include <cerrno>
#endif
#if PLATFORM_UNIX || PLATFORM_MAC
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#if WITH_DEV_AUTOMATION_TESTS

struct FHttpListenerTestAccess
{
	static FHttpConnection& AddConnection(FHttpListener& Listener, TUniquePtr<IHttpConnectionStream> Stream)
	{
		return *Listener.Connections.Add_GetRef(MakeShared<FHttpConnection>(MoveTemp(Stream), MakeShared<FHttpRouter>(), 0, 0));
	}
};

namespace
{
	struct FScriptedCloseOutput
	{
		int32 BytesAllowed = 1;
		int32 BytesSent = 0;
		bool bReleased = false;
	};

	class FScriptedClosingStream final : public IHttpConnectionStream
	{
	public:
		FScriptedClosingStream(FScriptedCloseOutput& InOutput, int32 InCloseBytes)
			: Output(InOutput), CloseBytes(InCloseBytes)
		{
		}

		virtual ~FScriptedClosingStream() override { Output.bReleased = true; }
		virtual EHttpConnectionStreamReadState PollRead(FTimespan) override { return EHttpConnectionStreamReadState::NotReady; }
		virtual bool Recv(uint8*, int32, int32& OutBytesRead) override { OutBytesRead = 0; return true; }
		virtual bool Send(const uint8*, int32 Count, int32& OutBytesSent) override { OutBytesSent = Count; return true; }
		virtual int32 GetPendingSendSize() const override { return PendingBytes; }
		virtual bool HasPeerClosed() override { return false; }
		virtual bool GetPeerAddress(FInternetAddr&) const override { return false; }
		virtual bool IsSecure() const override { return true; }

		virtual void Close() override
		{
			PendingBytes = CloseBytes;
			Flush();
		}

		virtual bool Flush() override
		{
			const int32 Sent = FMath::Min(Output.BytesAllowed, PendingBytes);
			Output.BytesAllowed -= Sent;
			Output.BytesSent += Sent;
			PendingBytes -= Sent;
			return true;
		}

		virtual void Abort() override { PendingBytes = 0; }

	private:
		FScriptedCloseOutput& Output;
		const int32 CloseBytes;
		int32 PendingBytes = 0;
	};

	class FHttpServerListenerTestFixture
	{
	public:
		FHttpServerListenerTestFixture() : ExistingModule(FHttpServerModule::Get())
		{
			Module.StartupModule();
			GConfig->GetArray(TEXT("HTTPServer.Listeners"), TEXT("ListenerOverrides"), ExistingOverrides, GEngineIni);
			if (const FConfigFile* Configuration = GConfig->FindConfigFile(GEngineIni))
			{
				bConfigurationDirty = Configuration->Dirty;
			}
		}

		~FHttpServerListenerTestFixture()
		{
			Module.ShutdownModule();
			ExistingModule.StartupModule();
			GConfig->SetArray(TEXT("HTTPServer.Listeners"), TEXT("ListenerOverrides"), ExistingOverrides, GEngineIni);
			if (FConfigFile* Configuration = GConfig->FindConfigFile(GEngineIni))
			{
				Configuration->Dirty = bConfigurationDirty;
			}
			FHttpServerConfig::OnConfigSectionsChanged(GEngineIni, { TEXT("HTTPServer.Listeners") });
		}

		FUniqueSocket ReservePort(uint32& Port)
		{
			ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
			if (!SocketSubsystem)
			{
				return {};
			}
			FUniqueSocket Socket = SocketSubsystem->CreateUniqueSocket(NAME_Stream, TEXT("HTTPServer test port reservation"), NAME_None);
			if (!Socket)
			{
				return {};
			}
			Socket->SetReuseAddr(false);
			const TSharedRef<FInternetAddr> Address = SocketSubsystem->CreateInternetAddr();
			Address->SetLoopbackAddress();
			Address->SetPort(0);
			if (!Socket->Bind(*Address) || !Socket->Listen(1))
			{
				return {};
			}
			Socket->GetAddress(*Address);
			Port = Address->GetPort();
			TArray<FString> Overrides;
			GConfig->GetArray(TEXT("HTTPServer.Listeners"), TEXT("ListenerOverrides"), Overrides, GEngineIni);
			Overrides.Insert(FString::Printf(TEXT("(Port=%u,BindAddress=localhost,ReuseAddressAndPort=false)"), Port), 0);
			GConfig->SetArray(TEXT("HTTPServer.Listeners"), TEXT("ListenerOverrides"), Overrides, GEngineIni);
			FHttpServerConfig::OnConfigSectionsChanged(GEngineIni, { TEXT("HTTPServer.Listeners") });
			return Socket;
		}

		TSharedPtr<IHttpRouter> StartWireListener(uint32& Port)
		{
			// Another process can bind the port between release and listener startup.
			for (int32 Attempt = 0; Attempt < 3; ++Attempt)
			{
				FUniqueSocket Reservation = ReservePort(Port);
				if (!Reservation)
				{
					return nullptr;
				}
				if (FAutomationTestBase* Test = FAutomationTestFramework::Get().GetCurrentTest())
				{
					const TSharedRef<FInternetAddr> Address = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr();
					Reservation->GetAddress(*Address);
					Test->AddExpectedErrorPlain(FString::Printf(TEXT("HttpListener unable to bind to %s"), *Address->ToString(true)), EAutomationExpectedErrorFlags::Exact, -1);
				}
				Reservation.Reset();
				if (TSharedPtr<IHttpRouter> Router = Module.StartListener(Port))
				{
					return Router;
				}
			}
			return nullptr;
		}

		FHttpServerModule& ExistingModule;
		FHttpServerModule Module;
		TArray<FString> ExistingOverrides;
		bool bConfigurationDirty = false;
	};

	FString WireCaptureSha256(const TArray<uint8>& Bytes)
	{
		FSHA256Signature Signature;
		if (!FPlatformMisc::GetSHA256Signature(Bytes.GetData(), static_cast<uint32>(Bytes.Num()), Signature))
		{
			return FString();
		}
		return Signature.ToString();
	}

	struct FHttpWireTestClient
	{
		FUniqueSocket Socket;
		FString Received;
		TArray<uint8> RequestBytes;
		TArray<uint8> ResponseBytes;
		bool bCaptureWireBytes = false;
		bool bConnectionEnded = false;
		bool bEndOfFile = false;
		ESocketErrors ConnectionEndError = SE_NO_ERROR;

		bool Connect(uint32 Port)
		{
			ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
			if (!SocketSubsystem)
			{
				return false;
			}
			Socket = SocketSubsystem->CreateUniqueSocket(NAME_Stream, TEXT("HTTPServer wire test client"));
			const TSharedRef<FInternetAddr> Address = SocketSubsystem->CreateInternetAddr();
			Address->SetLoopbackAddress();
			Address->SetPort(Port);
			return Socket && Socket->Connect(*Address) && Socket->SetNonBlocking(true);
		}

		bool Send(const TCHAR* Method, const TCHAR* Path, const FString& Headers = FString())
		{
			return SendRaw(FString::Printf(TEXT("%s %s HTTP/1.1\r\nHost: localhost\r\n%sContent-Length: 0\r\n\r\n"), Method, Path, *Headers));
		}

		bool SendRaw(const FString& Request)
		{
			const FTCHARToUTF8 RequestUtf8(*Request);
			return SendRaw(MakeArrayView(reinterpret_cast<const uint8*>(RequestUtf8.Get()), RequestUtf8.Length()));
		}

		bool SendRaw(TConstArrayView<uint8> Request)
		{
			int32 Offset = 0;
			const double Deadline = FPlatformTime::Seconds() + 5.0;
			while (Offset < Request.Num() && FPlatformTime::Seconds() < Deadline)
			{
				int32 BytesSent = 0;
				if (!Socket->Send(Request.GetData() + Offset, Request.Num() - Offset, BytesSent))
				{
					const ESocketErrors Error = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->GetLastErrorCode();
					if (Error != SE_EWOULDBLOCK && Error != SE_TRY_AGAIN)
					{
						return false;
					}
				}
				if (BytesSent > 0)
				{
					if (bCaptureWireBytes)
					{
						RequestBytes.Append(Request.GetData() + Offset, BytesSent);
					}
					Offset += BytesSent;
				}
				else
				{
					FPlatformProcess::Sleep(0.001f);
				}
			}
			return Offset == Request.Num();
		}

		bool Receive()
		{
			while (Socket)
			{
				uint8 Buffer[4096];
				int32 BytesRead = 0;
#if PLATFORM_WINDOWS
				WSASetLastError(0);
#else
				errno = 0;
#endif
				if (!Socket->Recv(Buffer, sizeof(Buffer), BytesRead))
				{
					return RecordReceiveFailure(ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->GetLastErrorCode());
				}
				if (BytesRead <= 0)
				{
					return false;
				}
				ResponseBytes.Append(Buffer, BytesRead);
				const FUTF8ToTCHAR Text(reinterpret_cast<const ANSICHAR*>(ResponseBytes.GetData()), ResponseBytes.Num());
				Received = FString::ConstructFromPtrSize(Text.Get(), Text.Length());
			}
			return false;
		}

		bool RecordReceiveFailure(const ESocketErrors Error)
		{
			if (Error == SE_EWOULDBLOCK || Error == SE_TRY_AGAIN || Error == SE_EINTR)
			{
				return false;
			}
			if (Error == SE_NO_ERROR)
			{
				bConnectionEnded = true;
				// A reset can be followed by EOF, so only an EOF without an earlier terminal error is clean closure evidence.
				bEndOfFile = ConnectionEndError == SE_NO_ERROR;
				return true;
			}
			if (ConnectionEndError == SE_NO_ERROR)
			{
				ConnectionEndError = Error;
			}
			if (Socket && Socket->GetConnectionState() == SCS_ConnectionError)
			{
				bConnectionEnded = true;
			}
			return false;
		}

		bool SaveWireCapture(const FString& Directory, const TCHAR* Name) const
		{
			const FString BasePath = FPaths::Combine(Directory, Name);
			const FString RequestDigest = WireCaptureSha256(RequestBytes);
			const FString ResponseDigest = WireCaptureSha256(ResponseBytes);
			const FString Result = FString::Printf(TEXT("{\"closed\":%s,\"eof\":%s,\"socket_error\":%d,\"request_sha256\":\"%s\",\"response_sha256\":\"%s\"}\n"), bConnectionEnded ? TEXT("true") : TEXT("false"), bEndOfFile ? TEXT("true") : TEXT("false"), static_cast<int32>(ConnectionEndError), *RequestDigest, *ResponseDigest);
			return !Directory.IsEmpty() && !RequestDigest.IsEmpty() && !ResponseDigest.IsEmpty() && FFileHelper::SaveArrayToFile(RequestBytes, *(BasePath + TEXT(".request.bin"))) && FFileHelper::SaveArrayToFile(ResponseBytes, *(BasePath + TEXT(".response.bin"))) && FFileHelper::SaveStringToFile(Result, *(BasePath + TEXT(".result.json")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
		}
	};

	struct FExpectCapturePhase
	{
		const TCHAR* Direction;
		const TCHAR* Name;
		int32 Offset;
		int32 Length;
	};

	bool SaveExpectCapture(const FString& Directory, const TCHAR* Name, const TArray<uint8>& RequestBytes, const TArray<uint8>& ResponseBytes, const TArray<FExpectCapturePhase>& Phases)
	{
		if (Directory.IsEmpty())
		{
			return false;
		}
		const FString RequestDigest = WireCaptureSha256(RequestBytes);
		const FString ResponseDigest = WireCaptureSha256(ResponseBytes);
		if (RequestDigest.IsEmpty() || ResponseDigest.IsEmpty())
		{
			return false;
		}
		const FString BasePath = FPaths::Combine(Directory, Name);
		FString Evidence = FString::Printf(TEXT("expect-phase-v1\nrequest-sha256 %s\nresponse-sha256 %s\n"), *RequestDigest, *ResponseDigest);
		for (const FExpectCapturePhase& Phase : Phases)
		{
			Evidence += FString::Printf(TEXT("%s %s %d %d\n"), Phase.Direction, Phase.Name, Phase.Offset, Phase.Length);
		}
		return FFileHelper::SaveArrayToFile(RequestBytes, *(BasePath + TEXT(".request.bin"))) && FFileHelper::SaveArrayToFile(ResponseBytes, *(BasePath + TEXT(".response.bin"))) && FFileHelper::SaveStringToFile(Evidence, *(BasePath + TEXT(".expect-phases.txt")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	}

	bool PumpHttpWireUntil(TFunctionRef<void()> Pump, TFunctionRef<bool()> IsComplete)
	{
		const double Deadline = FPlatformTime::Seconds() + 5.0;
		while (!IsComplete() && FPlatformTime::Seconds() < Deadline)
		{
			Pump();
			FPlatformProcess::Sleep(0.001f);
		}
		return IsComplete();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHttpServerPreservesRouterAfterBindFailureTest, "System.Online.HttpServer.Listeners.PreservesRouterAfterBindFailure", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)
bool FHttpServerPreservesRouterAfterBindFailureTest::RunTest(const FString& Parameters)
{
	FHttpServerListenerTestFixture Fixture;
	uint32 Port = 0;
	FUniqueSocket Socket = Fixture.ReservePort(Port);
	if (!Socket)
	{
		AddError(TEXT("Test socket could not bind and listen"));
		return false;
	}
	FHttpServerModule& Module = Fixture.Module;
	const TSharedPtr<IHttpRouter> Router = Module.GetHttpRouter(Port);
	if (!Router.IsValid())
	{
		AddError(TEXT("Original router creation failed"));
		return false;
	}
	bool bHandlerInvoked = false;
	const FHttpPath Path(TEXT("/preserved-route"));
	const FHttpRouteHandle Route = Router->BindRoute(Path, EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&bHandlerInvoked](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete) -> bool
	{
		bHandlerInvoked = true;
		OnComplete(FHttpServerResponse::Create(FString(TEXT("preserved")), TEXT("text/plain")));
		return true;
	}));
	if (!Route.IsValid())
	{
		AddError(TEXT("Original route binding failed"));
		return false;
	}
	ON_SCOPE_EXIT { Router->UnbindRoute(Route); };
	AddExpectedError(TEXT("HttpListener unable to bind"), EAutomationExpectedErrorFlags::Contains, 3);
	AddExpectedError(TEXT("failed to restart the existing listener"), EAutomationExpectedErrorFlags::Contains, 1);
	TestFalse(TEXT("Explicit startup on an occupied port returns no router"), Module.StartListener(Port).IsValid());
	TestFalse(TEXT("Failed startup leaves the original listener stopped"), Module.IsListening(Port, Router));
	Module.StartAllListeners();
	TestFalse(TEXT("Occupied port lookup returns no router"), Module.GetHttpRouter(Port, true).IsValid());
	Socket.Reset();
	Module.StartAllListeners();
	const TSharedPtr<IHttpRouter> RecoveredRouter = Module.GetHttpRouter(Port, true);
	if (!RecoveredRouter.IsValid())
	{
		AddError(TEXT("Router did not recover after the port was released"));
		return false;
	}
	TestEqual(TEXT("The original router remains registered"), RecoveredRouter, Router);
	const TSharedRef<FHttpServerRequest> Request = MakeShared<FHttpServerRequest>();
	Request->RelativePath = Path;
	Request->Verb = EHttpServerRequestVerbs::VERB_GET;
	bool bResponseReceived = false;
	TestTrue(TEXT("The original route handles requests after recovery"), RecoveredRouter->Query(Request, [&bResponseReceived](TUniquePtr<FHttpServerResponse> Response)
	{
		bResponseReceived = Response.IsValid();
	}));
	TestTrue(TEXT("The original handler executes"), bHandlerInvoked);
	TestTrue(TEXT("The original handler completes its response"), bResponseReceived);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHttpServerListenerLifecycleTest, "System.Online.HttpServer.Listeners.Lifecycle", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)
bool FHttpServerListenerLifecycleTest::RunTest(const FString& Parameters)
{
	FHttpServerListenerTestFixture Fixture;
	FHttpServerModule& Module = Fixture.Module;
	uint32 Port = 0;
	uint32 OtherPort = 0;
	FUniqueSocket Socket = Fixture.ReservePort(Port);
	FUniqueSocket OtherSocket = Fixture.ReservePort(OtherPort);
	if (!TestTrue(TEXT("Test ports can be reserved"), Socket.IsValid() && OtherSocket.IsValid()))
	{
		return false;
	}
	Socket.Reset();
	OtherSocket.Reset();
	const TSharedPtr<IHttpRouter> Router = Module.GetHttpRouter(Port);
	const TSharedPtr<IHttpRouter> OtherRouter = Module.GetHttpRouter(OtherPort);
	if (!TestTrue(TEXT("Legacy lookup creates a router"), Router.IsValid()) || !TestTrue(TEXT("Legacy lookup creates the other router"), OtherRouter.IsValid()))
	{
		return false;
	}
	TestFalse(TEXT("Legacy lookup does not start a stopped listener"), Module.IsListening(Port, Router));
	TestFalse(TEXT("The other listener remains stopped"), Module.IsListening(OtherPort, OtherRouter));
	TestEqual(TEXT("Explicit start returns the original router"), Module.StartListener(Port), Router);
	TestTrue(TEXT("The explicit listener starts immediately"), Module.IsListening(Port, Router));
	TestEqual(TEXT("Repeated start returns the same router"), Module.StartListener(Port), Router);
	TestFalse(TEXT("Starting one listener leaves the other stopped"), Module.IsListening(OtherPort, OtherRouter));
	TestFalse(TEXT("The wrong router cannot report the listener active"), Module.IsListening(Port, OtherRouter));
	TestFalse(TEXT("A null router cannot report the listener active"), Module.IsListening(Port, nullptr));
	TestFalse(TEXT("An unknown port cannot report the listener active"), Module.IsListening(0, Router));
	Module.StopListener(0);
	TestTrue(TEXT("Stopping an unknown port leaves the listener active"), Module.IsListening(Port, Router));
	Module.StopListener(Port);
	Module.StopListener(Port);
	TestFalse(TEXT("Repeated stop leaves the listener stopped"), Module.IsListening(Port, Router));
	TestEqual(TEXT("Legacy lookup retains the stopped router"), Module.GetHttpRouter(Port, true), Router);
	TestFalse(TEXT("Legacy lookup with global startup disabled stays stopped"), Module.IsListening(Port, Router));
	TestEqual(TEXT("Explicit restart returns the original router"), Module.StartListener(Port), Router);
	Module.StopAllListeners();
	TestFalse(TEXT("Global stop closes explicitly started listeners immediately"), Module.IsListening(Port, Router));
	AddExpectedError(TEXT("Invalid HTTP listener port"), EAutomationExpectedErrorFlags::Contains, 2);
	TestFalse(TEXT("Port zero cannot start"), Module.StartListener(0).IsValid());
	TestFalse(TEXT("Ports above 65535 cannot start"), Module.StartListener(65536).IsValid());
	Module.StartAllListeners();
	Module.StopListener(Port);
	TestEqual(TEXT("Legacy strict lookup restarts the original router without an error"), Module.GetHttpRouter(Port, true), Router);
	TestTrue(TEXT("The retained router reports the recovered listener active"), Module.IsListening(Port, Router));
	Module.StopListener(Port);
	const TSharedPtr<IHttpRouter> ReplacementRouter = Module.GetHttpRouter(Port);
	TestTrue(TEXT("Legacy default lookup still replaces a stopped router when global startup is enabled"), ReplacementRouter.IsValid() && ReplacementRouter != Router);
	TestFalse(TEXT("The replaced router cannot report the current listener active"), Module.IsListening(Port, Router));
	TestTrue(TEXT("The replacement router reports the current listener active"), Module.IsListening(Port, ReplacementRouter));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FHttpServerInvalidPortLookupTest, "System.Online.HttpServer.Listeners.InvalidPortLookupDoesNotPoisonGlobalStartup", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)
bool FHttpServerInvalidPortLookupTest::RunTest(const FString& Parameters)
{
	FHttpServerListenerTestFixture Fixture;
	FHttpServerModule& Module = Fixture.Module;
	const TSharedPtr<IHttpRouter> Router = Module.GetHttpRouter(65536);
	TestTrue(TEXT("Legacy default lookup returns an invalid-port router before startup"), Router.IsValid());
	AddExpectedError(TEXT("HttpListener detected invalid port"), EAutomationExpectedErrorFlags::Contains, 2);
	Module.StartAllListeners();
	TestFalse(TEXT("Legacy failed invalid-port lookup returns no router"), Module.GetHttpRouter(65536, true).IsValid());
	Module.StopAllListeners();
	Module.StartAllListeners();
	return true;
}

BEGIN_DEFINE_SPEC(FHttpServerWireTests, "System.Online.HttpServer.Wire", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProgramContext | EAutomationTestFlags::EngineFilter)
END_DEFINE_SPEC(FHttpServerWireTests)

void FHttpServerWireTests::Define()
{
	It("hashes wire bytes with SHA-256", [this]()
	{
		const TArray<uint8> Bytes = {'a', 'b', 'c'};
		TestEqual(TEXT("The SHA-256 digest matches the known vector"), WireCaptureSha256(Bytes),
			FString(TEXT("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")));
	});

	It("captures ordered Expect replies before decoded request content", [this]()
	{
		int32 DispatchCount = 0;
		const TSharedRef<FHttpRouter> Router = MakeShared<FHttpRouter>();
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/expect-capture")), EHttpServerRequestVerbs::VERB_POST, FHttpRequestHandler::CreateLambda([&DispatchCount](const FHttpServerRequest&, const FHttpResultCallback& OnComplete)
			{
				++DispatchCount;
				OnComplete(FHttpServerResponse::Create(FString(TEXT("done")), TEXT("text/plain")));
				return true;
			}));
		if (!TestTrue(TEXT("The Expect capture route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bSaveCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bSaveCapture && !TestFalse(TEXT("The Expect capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* FirstFraming;
			const TCHAR* SecondFraming;
			const TCHAR* Content;
			const TCHAR* FinalFraming;
		} Cases[] = {
			{ TEXT("http-expect-chunk-size"), TEXT("7\r\n"), nullptr, TEXT("payload"), TEXT("\r\n0\r\n\r\n") },
			{ TEXT("http-expect-split-metadata"), TEXT("7;name=\""), TEXT("value\"\r\n"), TEXT("payload"), TEXT("\r\n0\r\n\r\n") },
			{ TEXT("http-expect-empty-final"), nullptr, nullptr, nullptr, TEXT("0\r\n\r\n") },
		};
		const FString RequestHead = TEXT("POST /expect-capture HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nExpect: 100-continue\r\n\r\n");
		for (const auto& Case : Cases)
		{
			FHttpServerListenerTestFixture Fixture;
			uint32 Port = 0;
			const FUniqueSocket Listener = Fixture.ReservePort(Port);
			FHttpWireTestClient Client;
			// Retain byte offsets for phase observations even when this run is not saving fixtures.
			Client.bCaptureWireBytes = true;
			if (!TestTrue(TEXT("The Expect capture client connects"), Listener.IsValid() && Client.Connect(Port)))
			{
				return;
			}
			ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
			FUniqueSocket AcceptedSocket(Listener->Accept(TEXT("HTTPServer Expect capture test")), FSocketDeleter(SocketSubsystem));
			if (!TestTrue(TEXT("The accepted Expect capture socket is nonblocking"), AcceptedSocket.IsValid() && AcceptedSocket->SetNonBlocking(true)))
			{
				return;
			}
			// The connection owns the socket; this pointer only observes server-side receipt of the split fragment.
			FSocket* const ServerSocket = AcceptedSocket.Get();
			const TSharedRef<FHttpConnection> Connection = MakeShared<FHttpConnection>(AcceptedSocket.Release(), Router, Port, 0);
			ON_SCOPE_EXIT { Connection->RequestDestroy(false); };
			const auto Pump = [&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } };
			TArray<FExpectCapturePhase> Phases;
			const auto SendPhase = [this, &Client, &Phases](const TCHAR* Text, const TCHAR* PhaseName)
			{
				const int32 Offset = Client.RequestBytes.Num();
				const FTCHARToUTF8 Utf8(Text);
				if (!TestTrue(TEXT("A complete Expect phase is sent"), Client.SendRaw(Text)))
				{
					return false;
				}
				const int32 Length = Client.RequestBytes.Num() - Offset;
				if (!TestEqual(TEXT("The complete send records every requested byte"), Length, Utf8.Length()))
				{
					return false;
				}
				Phases.Add({ TEXT("send"), PhaseName, Offset, Length });
				return true;
			};
			const int32 DispatchesBefore = DispatchCount;
			if (!SendPhase(*RequestHead, TEXT("request-head")))
			{
				return;
			}
			if (Case.FirstFraming && !SendPhase(Case.FirstFraming, TEXT("request-framing")))
			{
				return;
			}
			if (Case.SecondFraming)
			{
				uint32 PendingBytes = 0;
				const bool bFirstFragmentArrived = PumpHttpWireUntil([]() {}, [ServerSocket, &PendingBytes, &Client]() { return ServerSocket->HasPendingData(PendingBytes) && PendingBytes == static_cast<uint32>(Client.RequestBytes.Num()); });
				if (!TestTrue(TEXT("The server socket holds the request head and first metadata fragment before the connection reads"), bFirstFragmentArrived))
				{
					return;
				}
				// This tick reads the incomplete extension before its later fragment arrives.
				const bool bFirstFragmentRead = PumpHttpWireUntil(Pump, [ServerSocket, &PendingBytes, &Connection]() { return !ServerSocket->HasPendingData(PendingBytes) && Connection->GetState() == EHttpConnectionState::Reading; });
				if (!TestTrue(TEXT("The connection reads every sent byte of the first metadata fragment before the second is sent"), bFirstFragmentRead))
				{
					return;
				}
				TestEqual(TEXT("Split metadata has not dispatched a request"), DispatchCount, DispatchesBefore);
				if (!SendPhase(Case.SecondFraming, TEXT("request-framing")))
				{
					return;
				}
			}
			if (!TestTrue(TEXT("The 100 Continue arrives before content is sent"), PumpHttpWireUntil(Pump, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("HTTP/1.1 100 Continue\r\n\r\n"), ESearchCase::CaseSensitive); })))
			{
				return;
			}
			const TArray<uint8> InterimResponse = Client.ResponseBytes;
			Phases.Add({ TEXT("receive"), TEXT("response-head"), 0, InterimResponse.Num() });
			if (Case.Content && !SendPhase(Case.Content, TEXT("request-content")))
			{
				return;
			}
			if (Case.FinalFraming && !SendPhase(Case.FinalFraming, TEXT("request-framing")))
			{
				return;
			}
			if (!TestTrue(TEXT("The complete request receives its final response"), PumpHttpWireUntil(Pump, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\r\n\r\ndone"), ESearchCase::CaseSensitive); })))
			{
				return;
			}
			TestEqual(TEXT("Exactly one completed Expect request dispatches"), DispatchCount, DispatchesBefore + 1);
			if (bSaveCapture && !TestTrue(TEXT("The ordered Expect capture is saved"), SaveExpectCapture(CaptureDirectory, Case.CaptureName, Client.RequestBytes, InterimResponse, Phases)))
			{
				return;
			}
		}
	});

	It("captures connection close with a pending request", [this]()
	{
		enum class ECloseResponse { None, Final, Interim };
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		for (const ECloseResponse CloseResponse : {ECloseResponse::None, ECloseResponse::Final, ECloseResponse::Interim})
		{
			FHttpServerListenerTestFixture Fixture;
			uint32 Port = 0;
			const FUniqueSocket Listener = Fixture.ReservePort(Port);
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The client connects"), Listener.IsValid() && Client.Connect(Port))) { return; }
			ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
			FUniqueSocket AcceptedSocket(Listener->Accept(TEXT("HTTPServer connection close test")), FSocketDeleter(SocketSubsystem));
			if (!TestTrue(TEXT("The accepted socket is nonblocking"), AcceptedSocket.IsValid() && AcceptedSocket->SetNonBlocking(true))) { return; }
			FHttpResultCallback CompleteFirst;
			int32 FollowupCalls = 0;
			const TSharedRef<FHttpRouter> Router = MakeShared<FHttpRouter>();
			const FHttpRouteHandle FirstRoute = Router->BindRoute(FHttpPath(TEXT("/connection-close")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&CompleteFirst](const FHttpServerRequest&, const FHttpResultCallback& OnComplete)
			{
				CompleteFirst = OnComplete;
				return true;
			}));
			const FHttpRouteHandle FollowupRoute = Router->BindRoute(FHttpPath(TEXT("/connection-close-followup")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&FollowupCalls](const FHttpServerRequest&, const FHttpResultCallback& OnComplete)
			{
				++FollowupCalls;
				OnComplete(FHttpServerResponse::Create(FString(TEXT("followup")), TEXT("text/plain")));
				return true;
			}));
			if (!TestTrue(TEXT("Both routes bind"), FirstRoute.IsValid() && FollowupRoute.IsValid())) { return; }
			const TSharedRef<FHttpConnection> Connection = MakeShared<FHttpConnection>(AcceptedSocket.Release(), Router, Port, 0);
			ON_SCOPE_EXIT { Connection->RequestDestroy(false); };
			const auto Pump = [&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } };
			if (!TestTrue(TEXT("The first request is pending"), Client.Send(TEXT("GET"), TEXT("/connection-close")) && PumpHttpWireUntil(Pump, [&CompleteFirst]() { return static_cast<bool>(CompleteFirst); }))) { return; }
			if (!TestTrue(TEXT("The follow-up sends before the first response"), Client.Send(TEXT("GET"), TEXT("/connection-close-followup"), TEXT("Connection: close\r\n")))) { return; }
			if (CloseResponse == ECloseResponse::Interim)
			{
				TUniquePtr<FHttpServerResponse> Interim = MakeUnique<FHttpServerResponse>();
				Interim->Code = static_cast<EHttpServerResponseCodes>(103);
				Interim->Headers.Add(TEXT("Connection"), { TEXT("close") });
				CompleteFirst(MoveTemp(Interim));
				const bool bReceivedInterim = PumpHttpWireUntil(Pump, [&Client]()
				{
					Client.Receive();
					return Client.Received.EndsWith(TEXT("\r\n\r\n"));
				});
				if (!TestTrue(TEXT("The client receives the interim response"), bReceivedInterim && Client.Received.StartsWith(TEXT("HTTP/1.1 103 ")))) { return; }
				TestFalse(TEXT("The interim response omits the close option"), Client.Received.Contains(TEXT("\r\nConnection: close\r\n")));
				if (!TestTrue(TEXT("The connection waits for the final response"), Connection->GetState() != EHttpConnectionState::Destroyed)) { return; }
			}
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("first")), TEXT("text/plain"));
			if (CloseResponse == ECloseResponse::Final)
			{
				Response->Headers.Add(TEXT("Connection"), { TEXT("close") });
			}
			CompleteFirst(MoveTemp(Response));
			const bool bClosed = PumpHttpWireUntil(Pump, [&Client]() { Client.Receive(); return Client.bEndOfFile; });
			TestTrue(TEXT("The client receives the complete response before clean EOF"), bClosed && Client.ConnectionEndError == SE_NO_ERROR);
			TestTrue(TEXT("The connection waits for the client to close"), Connection->GetState() == EHttpConnectionState::Closing);
			TestTrue(TEXT("The client receives the first response"), Client.Received.Contains(TEXT("\r\n\r\nfirst")));
			TestEqual(TEXT("The dispatch count agrees with the wire reply"), FollowupCalls, Client.Received.EndsWith(TEXT("\r\n\r\nfollowup")) ? 1 : 0);
			if (CloseResponse != ECloseResponse::None)
			{
				// RFC 9112 section 9.6: the server closes after the response that sends the close option.
				TestEqual(TEXT("The handler close prevents the follow-up dispatch"), FollowupCalls, 0);
				TestTrue(TEXT("The final response sends the close option"), Client.Received.Contains(TEXT("\r\nConnection: close\r\n")));
				TestTrue(TEXT("The handler close is the final reply"), Client.Received.EndsWith(TEXT("\r\n\r\nfirst"), ESearchCase::CaseSensitive));
				TestFalse(TEXT("The handler close sends no Keep-Alive field"), Client.Received.Contains(TEXT("\r\nkeep-alive:")));
			}
			else
			{
				TestEqual(TEXT("The persistent control dispatches the follow-up"), FollowupCalls, 1);
			}
			AddInfo(FString::Printf(TEXT("Handler response close=%d, follow-up dispatches=%d"), static_cast<int32>(CloseResponse), FollowupCalls));
			if (bCapture)
			{
				const TCHAR* CaptureName = TEXT("http-handler-close-control");
				if (CloseResponse == ECloseResponse::Final)
				{
					CaptureName = TEXT("http-handler-close");
				}
				else if (CloseResponse == ECloseResponse::Interim)
				{
					CaptureName = TEXT("http-handler-deferred-close");
				}
				TestTrue(TEXT("The wire exchange is saved"), Client.SaveWireCapture(CaptureDirectory, CaptureName));
			}
		}
	});

	It("keeps close output pending before and after listener handoff", [this]()
	{
		FScopedCVar<float> CloseTimeout(TEXT("HTTPServer.Tls.CloseTimeoutSeconds"), 5.0f);
		constexpr int32 CloseBytes = 4;
		constexpr uint32 UnboundPort = 1; // Positive listener identity. This test never binds a socket.
		for (const bool bImmediateStop : {false, true})
		{
			FScriptedCloseOutput Output;
			FHttpListener Listener(UnboundPort);
			FHttpConnection& Connection = FHttpListenerTestAccess::AddConnection(Listener, MakeUnique<FScriptedClosingStream>(Output, CloseBytes));
			Connection.RequestDestroy(false);
			TestEqual(TEXT("The stream sent only the allowed close prefix"), Output.BytesSent, 1);
			TestTrue(TEXT("The destroyed connection still owns pending output"), Listener.HasPendingConnections());
			Listener.StopListening(!bImmediateStop);
			if (bImmediateStop)
			{
				TestTrue(TEXT("Immediate stop releases pending output"), Output.bReleased);
				TestFalse(TEXT("Immediate stop leaves no pending connection"), Listener.HasPendingConnections());
				TestEqual(TEXT("Immediate stop did not send the remaining bytes"), Output.BytesSent, 1);
				continue;
			}
			Listener.Tick(10.0f);
			TestTrue(TEXT("The previous frame did not age the newly handed-off stream"), Listener.HasPendingConnections());
			TestFalse(TEXT("The listener still owns the blocked stream"), Output.bReleased);
			Output.BytesAllowed = CloseBytes - Output.BytesSent;
			Listener.Tick(0.25f);
			TestEqual(TEXT("The full close output was sent"), Output.BytesSent, CloseBytes);
			TestTrue(TEXT("A drained stream is released"), Output.bReleased);
			TestFalse(TEXT("A drained listener has no pending close"), Listener.HasPendingConnections());
		}

		FScriptedCloseOutput Output;
		FHttpListener Listener(UnboundPort);
		FHttpListenerTestAccess::AddConnection(Listener, MakeUnique<FScriptedClosingStream>(Output, 0)).RequestDestroy(false);
		TestFalse(TEXT("A destroyed connection with no output is not pending"), Listener.HasPendingConnections());
		Listener.Tick(0.0f);
		TestTrue(TEXT("The listener releases a connection with no output"), Output.bReleased);
	});

	It("bounds pending TLS output after handoff with a nonfinite timeout", [this]()
	{
		for (const float Timeout : { std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN() })
		{
			FScopedCVar<float> CloseTimeout(TEXT("HTTPServer.Tls.CloseTimeoutSeconds"), Timeout);
			FScriptedCloseOutput Output;
			FHttpListener Listener(1);
			FHttpListenerTestAccess::AddConnection(Listener, MakeUnique<FScriptedClosingStream>(Output, 4)).RequestDestroy(false);
			Listener.StopListening(true);
			Listener.Tick(0.0f);
			Listener.Tick(4.0f);
			TestTrue(TEXT("The stream remains pending before the default deadline"), Listener.HasPendingConnections());
			Listener.Tick(2.0f);
			TestTrue(TEXT("The listener releases the blocked stream"), Output.bReleased);
			TestFalse(TEXT("The listener has no pending close after the deadline"), Listener.HasPendingConnections());
		}
	});

	It("preserves terminal receive errors in the wire test client after a later EOF", [this]()
	{
		FHttpWireTestClient ResetThenEof;
		TestFalse(TEXT("A reset does not report a clean end of stream"), ResetThenEof.RecordReceiveFailure(SE_ECONNRESET));
		TestTrue(TEXT("A later EOF ends the reset stream"), ResetThenEof.RecordReceiveFailure(SE_NO_ERROR));
		TestTrue(TEXT("Reset then EOF records the ended connection"), ResetThenEof.bConnectionEnded);
		TestFalse(TEXT("Reset then EOF is not clean EOF evidence"), ResetThenEof.bEndOfFile);
		TestEqual(TEXT("Reset then EOF keeps the terminal error"), static_cast<int32>(ResetThenEof.ConnectionEndError), static_cast<int32>(SE_ECONNRESET));
		TestFalse(TEXT("A later error does not replace the first terminal error"), ResetThenEof.RecordReceiveFailure(SE_ENOTCONN));
		TestEqual(TEXT("The first terminal error remains recorded"), static_cast<int32>(ResetThenEof.ConnectionEndError), static_cast<int32>(SE_ECONNRESET));

		FHttpWireTestClient RetryThenEof;
		TestFalse(TEXT("EINTR remains retryable"), RetryThenEof.RecordReceiveFailure(SE_EINTR));
		TestFalse(TEXT("Would-block remains retryable"), RetryThenEof.RecordReceiveFailure(SE_EWOULDBLOCK));
		TestFalse(TEXT("Try-again remains retryable"), RetryThenEof.RecordReceiveFailure(SE_TRY_AGAIN));
		TestEqual(TEXT("Retryable errors leave no terminal evidence"), static_cast<int32>(RetryThenEof.ConnectionEndError), static_cast<int32>(SE_NO_ERROR));
		TestTrue(TEXT("EOF after retryable errors ends the stream"), RetryThenEof.RecordReceiveFailure(SE_NO_ERROR));
		TestTrue(TEXT("EOF after retryable errors is clean EOF evidence"), RetryThenEof.bConnectionEnded && RetryThenEof.bEndOfFile && RetryThenEof.ConnectionEndError == SE_NO_ERROR);

		FHttpWireTestClient Client;
#if PLATFORM_UNIX || PLATFORM_MAC
		// Bypass the Unix socket wrapper's shutdown so the peer sends a reset instead of a FIN.
		const int NativeListener = ::socket(AF_INET, SOCK_STREAM, 0);
		ON_SCOPE_EXIT { if (NativeListener >= 0) { ::close(NativeListener); } };
		sockaddr_in PeerAddress = {};
		PeerAddress.sin_family = AF_INET;
		PeerAddress.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		socklen_t PeerAddressLength = sizeof(PeerAddress);
		const bool bPeerListening = NativeListener >= 0 && ::bind(NativeListener, reinterpret_cast<sockaddr*>(&PeerAddress), sizeof(PeerAddress)) == 0 && ::listen(NativeListener, 1) == 0 && ::getsockname(NativeListener, reinterpret_cast<sockaddr*>(&PeerAddress), &PeerAddressLength) == 0;
		if (!TestTrue(TEXT("The reset client connects"), bPeerListening && Client.Connect(ntohs(PeerAddress.sin_port))) || NativeListener < 0)
		{
			return;
		}
		const int NativeAccepted = ::accept(NativeListener, nullptr, nullptr);
		// A zero linger timeout makes the close send a reset instead of a FIN.
		const linger AbortiveLinger = { 1, 0 };
		const bool bAbortiveClose = NativeAccepted >= 0 && ::setsockopt(NativeAccepted, SOL_SOCKET, SO_LINGER, &AbortiveLinger, sizeof(AbortiveLinger)) == 0;
		if (NativeAccepted >= 0)
		{
			::close(NativeAccepted);
		}
		if (!TestTrue(TEXT("The accepted reset socket uses an abortive close"), bAbortiveClose))
		{
			return;
		}
#else
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const FUniqueSocket Listener = Fixture.ReservePort(Port);
		if (!TestTrue(TEXT("The reset client connects"), Listener.IsValid() && Client.Connect(Port)))
		{
			return;
		}
		ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		FUniqueSocket AcceptedSocket(Listener->Accept(TEXT("HTTPServer receive reset test")), FSocketDeleter(SocketSubsystem));
		// A zero linger timeout makes the close send a reset instead of a FIN.
		if (!TestTrue(TEXT("The accepted reset socket uses an abortive close"), AcceptedSocket.IsValid() && AcceptedSocket->SetLinger(true, 0)))
		{
			return;
		}
		AcceptedSocket.Reset();
#endif
		const bool bTerminalErrorObserved = PumpHttpWireUntil([]() {}, [&Client]() { Client.Receive(); return Client.ConnectionEndError != SE_NO_ERROR || Client.bEndOfFile; });
		TestTrue(TEXT("The reset reaches the client as a terminal receive error"), bTerminalErrorObserved && Client.ConnectionEndError != SE_NO_ERROR);
		Client.Receive();
		TestFalse(TEXT("A read after the reset does not produce clean EOF evidence"), Client.bEndOfFile);
		TestTrue(TEXT("A read after the reset keeps the terminal error"), Client.ConnectionEndError != SE_NO_ERROR);
	});

	It("captures a request-read error response to HEAD", [this]()
	{
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.invalid_content_length_header"), EAutomationExpectedErrorFlags::Contains, 2);
		for (const TCHAR* Method : { TEXT("HEAD"), TEXT("GET") })
		{
			FHttpServerListenerTestFixture Fixture;
			uint32 Port = 0;
			const FUniqueSocket Listener = Fixture.ReservePort(Port);
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The client connects"), Listener.IsValid() && Client.Connect(Port))) { return; }
			ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
			FUniqueSocket AcceptedSocket(Listener->Accept(TEXT("HTTPServer HEAD read error test")), FSocketDeleter(SocketSubsystem));
			if (!TestTrue(TEXT("The accepted socket is nonblocking"), AcceptedSocket.IsValid() && AcceptedSocket->SetNonBlocking(true))) { return; }
			int32 HandlerCalls = 0;
			const TSharedRef<FHttpRouter> Router = MakeShared<FHttpRouter>();
			const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/head-read-error")), EHttpServerRequestVerbs::VERB_GET | EHttpServerRequestVerbs::VERB_HEAD, FHttpRequestHandler::CreateLambda([&HandlerCalls](const FHttpServerRequest&, const FHttpResultCallback& OnComplete)
			{
				++HandlerCalls;
				OnComplete(FHttpServerResponse::Create(FString(TEXT("handled")), TEXT("text/plain")));
				return true;
			}));
			if (!TestTrue(TEXT("The route binds"), Route.IsValid())) { return; }
			const TSharedRef<FHttpConnection> Connection = MakeShared<FHttpConnection>(AcceptedSocket.Release(), Router, Port, 0);
			ON_SCOPE_EXIT { Connection->RequestDestroy(false); };
			const auto Pump = [&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } };
			// A recognized method followed by an ordinary request-read rejection: an invalid Content-Length takes a 400.
			if (!TestTrue(TEXT("The request sends"), Client.SendRaw(FString::Printf(TEXT("%s /head-read-error HTTP/1.1\r\nHost: localhost\r\nContent-Length: invalid\r\n\r\n"), Method)))) { return; }
			const bool bClosed = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("The rejection closes the connection"), bClosed);
			TestTrue(TEXT("The rejection ends with a clean EOF"), Client.bConnectionEnded && Client.bEndOfFile && Client.ConnectionEndError == SE_NO_ERROR);
			TestEqual(TEXT("The rejection reaches no handler"), HandlerCalls, 0);
			TestTrue(TEXT("The rejection has status 400"), Client.Received.StartsWith(TEXT("HTTP/1.1 400 \r\n"), ESearchCase::CaseSensitive));
			const int32 HeadEnd = Client.Received.Find(TEXT("\r\n\r\n"), ESearchCase::CaseSensitive);
			TestTrue(TEXT("The rejection has a complete response head"), HeadEnd != INDEX_NONE);
			const bool bHasContent = HeadEnd != INDEX_NONE && Client.Received.Len() > HeadEnd + 4;
			if (FCString::Strcmp(Method, TEXT("HEAD")) == 0)
			{
				// RFC 9110 section 9.3.2: a HEAD response has no content.
				TestFalse(TEXT("The HEAD rejection sends no content"), bHasContent);
			}
			else
			{
				TestTrue(TEXT("The GET control rejection sends content"), bHasContent);
			}
			if (bCapture)
			{
				TestTrue(TEXT("The wire exchange is saved"), Client.SaveWireCapture(CaptureDirectory, FCString::Strcmp(Method, TEXT("HEAD")) == 0 ? TEXT("http-head-read-error") : TEXT("http-head-read-error-get-control")));
			}
		}
	});

	It("waits for the complete header section before dispatch", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const FUniqueSocket Listener = Fixture.ReservePort(Port);
		FHttpWireTestClient Client;
		ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		if (!TestTrue(TEXT("The client connects to the loopback listener"), Listener.IsValid() && Client.Connect(Port)))
		{
			return;
		}
		FUniqueSocket AcceptedSocket(Listener->Accept(TEXT("HTTPServer header dispatch test")), FSocketDeleter(SocketSubsystem));
		if (!TestTrue(TEXT("The accepted socket is nonblocking"), AcceptedSocket.IsValid() && AcceptedSocket->SetNonBlocking(true)))
		{
			return;
		}

		int32 HandlerCalls = 0;
		const TSharedRef<FHttpRouter> Router = MakeShared<FHttpRouter>();
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/header-dispatch")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([this, &HandlerCalls](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			++HandlerCalls;
			const TArray<FString>* Values = Request.Headers.Find(TEXT("x-last"));
			TestTrue(TEXT("The last field is available to the handler"), Values && *Values == TArray<FString>{TEXT("present")});
			OnComplete(FHttpServerResponse::Create(FString(TEXT("complete")), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The header dispatch route binds"), Route.IsValid()))
		{
			return;
		}
		const TSharedRef<FHttpConnection> Connection = MakeShared<FHttpConnection>(AcceptedSocket.Release(), Router, Port, 0);
		ON_SCOPE_EXIT { Connection->RequestDestroy(false); };

		FString CaptureDirectory;
		Client.bCaptureWireBytes = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (Client.bCaptureWireBytes && !TestFalse(TEXT("The header dispatch capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		if (!TestTrue(TEXT("The client sends an incomplete header section"), Client.SendRaw(TEXT("GET /header-dispatch HTTP/1.1\r\nHost: localhost\r\n"))))
		{
			return;
		}
		const bool bReadStarted = PumpHttpWireUntil([&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } }, [&Connection]() { return Connection->GetState() != EHttpConnectionState::AwaitingRead; });
		if (!TestTrue(TEXT("The connection waits for the rest of the header section"), bReadStarted && Connection->GetState() == EHttpConnectionState::Reading))
		{
			return;
		}
		TestEqual(TEXT("The incomplete header section causes no handler calls"), HandlerCalls, 0);
		if (!TestTrue(TEXT("The client sends the last field and the header terminator"), Client.SendRaw(TEXT("X-Last: present\r\n\r\n"))))
		{
			return;
		}
		const bool bComplete = PumpHttpWireUntil([&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } }, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\r\n\r\ncomplete"), ESearchCase::CaseSensitive); });
		TestTrue(TEXT("The complete request produces a reply"), bComplete);
		TestEqual(TEXT("The complete header section causes one handler call"), HandlerCalls, 1);
		if (Client.bCaptureWireBytes)
		{
			TestTrue(TEXT("The header dispatch exchange is saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("http-header-dispatch")));
		}
	});

	It("captures request field values with non-ASCII octets", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/field-octets")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([this](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			FString Observation;
			const TArray<FString>* Values = Request.Headers.Find(TEXT("x-fixture"));
			if (Values && Values->Num() == 1)
			{
				for (TCHAR Character : (*Values)[0])
				{
					Observation += FString::Printf(TEXT("%04X "), static_cast<uint32>(Character));
				}
			}
			else
			{
				AddError(TEXT("The handler expected exactly one fixture field"));
			}
			OnComplete(FHttpServerResponse::Create(Observation + TEXT("end"), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The field octet route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The field octet capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* CaptureName;
			TArray<uint8> Octets;
			const TCHAR* ExpectedObservation;
		} Cases[] = {
			{ TEXT("http-field-octets-ascii"), { 'A' }, TEXT("0041 end") },
			{ TEXT("http-field-octets-utf8"), { 0xC3, 0xA9 }, TEXT("00E9 end") },
			{ TEXT("http-field-octets-80"), { 0x80 }, TEXT("003F end") },
			{ TEXT("http-field-octets-ff"), { 0xFF }, TEXT("003F end") },
		};
		const ANSICHAR RequestStart[] = "GET /field-octets HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nX-Fixture: ";
		const uint8 RequestEnd[] = { '\r', '\n', '\r', '\n' };
		for (const auto& Case : Cases)
		{
			TArray<uint8> Request;
			Request.Append(reinterpret_cast<const uint8*>(RequestStart), UE_ARRAY_COUNT(RequestStart) - 1);
			Request.Append(Case.Octets);
			Request.Append(RequestEnd, UE_ARRAY_COUNT(RequestEnd));
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The field octet client connects and sends the raw request"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client]() { return Client.Receive(); });
			if (!TestTrue(TEXT("The field octet response completes with HTTP 200"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 200"))))
			{
				return;
			}
			TestTrue(TEXT("The handler reports the decoded field value"), Client.Received.EndsWith(FString(TEXT("\r\n\r\n")) + Case.ExpectedObservation));
			if (bCapture)
			{
				TestTrue(TEXT("The field octet exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("preserves PUT dispatch with optional request fields", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const FUniqueSocket Listener = Fixture.ReservePort(Port);
		if (!TestTrue(TEXT("The loopback listener starts"), Listener.IsValid()))
		{
			return;
		}
		const TCHAR* Payload = TEXT("request-payload");
		int32 HandlerCalls = 0;
		const TSharedRef<FHttpRouter> Router = MakeShared<FHttpRouter>();
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/request-fields")), EHttpServerRequestVerbs::VERB_PUT, FHttpRequestHandler::CreateLambda([&HandlerCalls](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			++HandlerCalls;
			OnComplete(FHttpServerResponse::Create(TArray<uint8>(Request.Body), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The PUT route binds"), Route.IsValid()))
		{
			return;
		}
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The request field capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* ExtraField;
			const TCHAR* CaptureName;
		} Cases[] = {
			{ TEXT(""), TEXT("http-request-fields-control") },
			{ TEXT("X-Unrecognized: present\r\n"), TEXT("http-request-fields-unrecognized") },
			{ TEXT("Content-Location: /source-representation\r\n"), TEXT("http-request-fields-content-location") },
			{ TEXT("Expect: 100-continue\r\n"), TEXT("http-request-fields-http10-expect") },
		};
		ISocketSubsystem* const SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		for (const auto& Case : Cases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The client connects"), Client.Connect(Port)))
			{
				return;
			}
			FUniqueSocket AcceptedSocket(Listener->Accept(TEXT("HTTPServer optional request fields test")), FSocketDeleter(SocketSubsystem));
			if (!TestTrue(TEXT("The accepted socket is nonblocking"), AcceptedSocket.IsValid() && AcceptedSocket->SetNonBlocking(true)))
			{
				return;
			}
			const int32 CallsBefore = HandlerCalls;
			const TSharedRef<FHttpConnection> Connection = MakeShared<FHttpConnection>(AcceptedSocket.Release(), Router, Port, 0);
			ON_SCOPE_EXIT { Connection->RequestDestroy(false); };
			const FString RequestHead = FString::Printf(TEXT("PUT /request-fields HTTP/1.0\r\nHost: localhost\r\nContent-Length: %d\r\nContent-Type: text/plain\r\n%s\r\n"), FCString::Strlen(Payload), Case.ExtraField);
			if (!TestTrue(TEXT("The client sends the request head"), Client.SendRaw(RequestHead)))
			{
				return;
			}
			const bool bReadStarted = PumpHttpWireUntil([&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } }, [&Connection]() { return Connection->GetState() != EHttpConnectionState::AwaitingRead; });
			if (!TestTrue(TEXT("The connection waits for the request body"), bReadStarted && Connection->GetState() == EHttpConnectionState::Reading))
			{
				return;
			}
			Client.Receive();
			TestTrue(TEXT("The server sends no reply before the body"), Client.ResponseBytes.IsEmpty());
			TestEqual(TEXT("The handler waits for the body"), HandlerCalls, CallsBefore);
			if (!TestTrue(TEXT("The client sends the payload"), Client.SendRaw(Payload)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil([&Connection]() { if (Connection->GetState() != EHttpConnectionState::Destroyed) { Connection->Tick(0.f); } }, [&Client]() { return Client.Receive(); });
			if (!TestTrue(TEXT("The client receives the complete payload"), bComplete))
			{
				return;
			}
			TestTrue(TEXT("The response starts with the final status"), Client.Received.StartsWith(TEXT("HTTP/1.0 200"), ESearchCase::CaseSensitive));
			TestTrue(TEXT("The reply echoes the observed PUT body"), Client.Received.EndsWith(TEXT("\r\n\r\n") + FString(Payload), ESearchCase::CaseSensitive));
			TestEqual(TEXT("One request reaches the PUT handler"), HandlerCalls, CallsBefore + 1);
			if (bCapture)
			{
				TestTrue(TEXT("The request field exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("dispatches an 8000-octet request line", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		FString ReceivedPadding;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/long-request-line")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&ReceivedPadding](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			ReceivedPadding = Request.QueryParams.FindRef(TEXT("padding"));
			OnComplete(FHttpServerResponse::Create(FString(TEXT("received")), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The long request line route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		const FString RequestLineStart(TEXT("GET /long-request-line?padding="));
		const FString RequestLineEnd(TEXT(" HTTP/1.1"));
		const FString Padding = FString::ChrN(8000 - RequestLineStart.Len() - RequestLineEnd.Len(), TEXT('a'));
		FString CaptureDirectory;
		FHttpWireTestClient Client;
		Client.bCaptureWireBytes = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (Client.bCaptureWireBytes && !TestFalse(TEXT("The long request line capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		if (!TestTrue(TEXT("The client sends the long request line"), Client.Connect(Port) && Client.SendRaw(RequestLineStart + Padding + RequestLineEnd + TEXT("\r\nHost: localhost\r\n\r\n"))))
		{
			return;
		}
		const bool bComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\r\n\r\nreceived"), ESearchCase::CaseSensitive); });
		TestTrue(TEXT("The long request line produces a reply"), bComplete);
		TestTrue(TEXT("The handler receives every byte of the query value"), ReceivedPadding == Padding);
		if (Client.bCaptureWireBytes)
		{
			TestTrue(TEXT("The long request line exchange is saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("http-long-request-line")));
		}
	});

	It("dispatches bounded long request fields", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		TMap<FString, TArray<FString>> ReceivedHeaders;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/field-length")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&ReceivedHeaders](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			ReceivedHeaders = Request.Headers;
			OnComplete(FHttpServerResponse::Create(FString(TEXT("received")), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The field length route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The field length capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* CaptureName;
			int32 FieldCount;
			int32 FieldValueLength;
		} Cases[] = {
			{ TEXT("http-field-length-control"), 1, 128 },
			{ TEXT("http-field-length-single"), 1, 16384 },
			{ TEXT("http-field-length-section"), 8, 4096 },
		};
		for (const auto& Case : Cases)
		{
			FString Headers = TEXT("Connection: close\r\n");
			for (int32 Index = 0; Index < Case.FieldCount; ++Index)
			{
				Headers += FString::Printf(TEXT("X-Fixture-%d: %s\r\n"), Index, *FString::ChrN(Case.FieldValueLength, TEXT('a') + Index));
			}
			ReceivedHeaders.Reset();
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The client sends the request fields"), Client.Connect(Port) && Client.Send(TEXT("GET"), TEXT("/field-length"), Headers)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\r\n\r\nreceived"), ESearchCase::CaseSensitive); });
			TestTrue(TEXT("The field length response completes with HTTP 200"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 200")));
			for (int32 Index = 0; Index < Case.FieldCount; ++Index)
			{
				const TArray<FString>* Values = ReceivedHeaders.Find(FString::Printf(TEXT("x-fixture-%d"), Index));
				TestTrue(TEXT("The handler receives the full field value"), Values && Values->Num() == 1 && (*Values)[0] == FString::ChrN(Case.FieldValueLength, TEXT('a') + Index));
			}
			if (bCapture)
			{
				TestTrue(TEXT("The field length exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("preserves repeated list and cookie fields on a shared HTTP listener", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}

		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/response-fields")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(), TEXT("text/plain"));
			Response->Headers.Add(TEXT("Set-Cookie"), {TEXT("first=1"), TEXT("second=2")});
			Response->Headers.Add(TEXT("Vary"), {TEXT("Accept"), TEXT("Origin")});
			Response->Headers.Add(TEXT("Connection"), {TEXT("x-connection-test")});
			Response->Headers.Add(TEXT("X-Connection-Test"), {TEXT("present")});
			TArray<FString>& Tags = Response->Headers.Add(TEXT("ETag"), {TEXT("\"first\"")});
			if (Request.QueryParams.Contains(TEXT("duplicate-etag")))
			{
				Tags.Add(TEXT("\"second\""));
			}
			if (Request.QueryParams.Contains(TEXT("invalid-date")))
			{
				Response->Headers.Add(TEXT("Date"), {TEXT("Mon, 06 Nov 1994 08:49:37 GMT")});
			}
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The response field route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The response field capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const auto ReadResponse = [this, Port, &Module, bCapture](FHttpWireTestClient& Client, const TCHAR* Path)
		{
			Client.bCaptureWireBytes = bCapture;
			return TestTrue(TEXT("The response field client connects"), Client.Connect(Port))
				&& TestTrue(TEXT("The response field request is sent"), Client.Send(TEXT("GET"), Path))
				&& TestTrue(TEXT("The client receives a complete HTTP 200 head"), PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.StartsWith(TEXT("HTTP/1.1 200")) && Client.Received.Contains(TEXT("\r\n\r\n")); }));
		};
		FHttpWireTestClient Client;
		if (!ReadResponse(Client, TEXT("/response-fields")))
		{
			return;
		}
		TestTrue(TEXT("Cookie fields keep their separate lines and order"), Client.Received.Contains(TEXT("Set-Cookie: first=1\r\nSet-Cookie: second=2\r\n")));
		TestTrue(TEXT("Vary fields keep their separate lines and order"), Client.Received.Contains(TEXT("Vary: Accept\r\nVary: Origin\r\n")));
		TestTrue(TEXT("The connection field names both connection options"), Client.Received.Contains(TEXT("\r\nConnection: x-connection-test\r\nConnection: keep-alive\r\n")));
		TestTrue(TEXT("A persistent response advertises the keep-alive timeout"), Client.Received.Contains(TEXT("\r\nkeep-alive: timeout="), ESearchCase::CaseSensitive));
		if (bCapture)
		{
			TestTrue(TEXT("The response field exchange is saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("http-response-fields")));
		}
		FHttpWireTestClient InvalidDateClient;
		if (!ReadResponse(InvalidDateClient, TEXT("/response-fields?invalid-date=1")))
		{
			return;
		}
		TestTrue(TEXT("The response includes a Date field"), InvalidDateClient.Received.Contains(TEXT("\r\nDate: "), ESearchCase::IgnoreCase));
		TestFalse(TEXT("The response omits the incorrect weekday"), InvalidDateClient.Received.Contains(TEXT("Mon, 06 Nov 1994 08:49:37 GMT"), ESearchCase::CaseSensitive));
		if (bCapture)
		{
			TestTrue(TEXT("The corrected Date exchange is saved"), InvalidDateClient.SaveWireCapture(CaptureDirectory, TEXT("http-replaced-invalid-date")));
		}
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.invalid_response_field"), EAutomationExpectedErrorFlags::Contains, 1);
		FHttpWireTestClient DuplicateClient;
		DuplicateClient.bCaptureWireBytes = bCapture;
		if (!TestTrue(TEXT("The duplicate field request sends"), DuplicateClient.Connect(Port) && DuplicateClient.Send(TEXT("GET"), TEXT("/response-fields?duplicate-etag=1"))) || !TestTrue(TEXT("The duplicate field error arrives"), PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&DuplicateClient]() { DuplicateClient.Receive(); return DuplicateClient.Received.Contains(TEXT("\r\n\r\n")) && DuplicateClient.Received.EndsWith(TEXT("}")); })))
		{
			return;
		}
		TestTrue(TEXT("A repeated entity tag returns HTTP 500"), DuplicateClient.Received.StartsWith(TEXT("HTTP/1.1 500 "), ESearchCase::CaseSensitive));
		TestFalse(TEXT("The error response omits the invalid entity tags"), DuplicateClient.Received.Contains(TEXT("\r\nETag:"), ESearchCase::IgnoreCase));
		if (bCapture)
		{
			TestTrue(TEXT("The duplicate field error is saved"), DuplicateClient.SaveWireCapture(CaptureDirectory, TEXT("http-rejected-duplicate-etag")));
		}
	});

	It("captures sender whitespace and quoted pairs in response fields", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/sender-fields")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			const bool bNoncanonical = Request.QueryParams.Contains(TEXT("noncanonical"));
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(), TEXT("text/plain"));
			Response->Code = EHttpServerResponseCodes::Denied;
			Response->Headers.Add(TEXT("Server"), { bNoncanonical ? TEXT("Harness/1\t  (\\a)") : TEXT("Harness/1 (a\\(b\\)c\\\\d)") });
			Response->Headers.Add(TEXT("WWW-Authenticate"), { bNoncanonical ? TEXT("Basic realm \t= \t\"\\a\"") : TEXT("Basic realm=\"a\\\"b\\\\c\"") });
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The sender field route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The sender field capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* Path;
			const TCHAR* CaptureName;
		} Cases[] = {
			{ TEXT("/sender-fields"), TEXT("http-sender-fields-control") },
			{ TEXT("/sender-fields?noncanonical=1"), TEXT("http-sender-fields-noncanonical") },
		};
		for (const auto& Case : Cases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The sender field client connects and sends the request"), Client.Connect(Port) && Client.Send(TEXT("GET"), Case.Path, TEXT("Connection: close\r\n"))))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")); });
			TestTrue(TEXT("The sender field reply completes with HTTP 401"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 401")));
			TestTrue(TEXT("The sender field reply contains the server product"), Client.Received.Contains(TEXT("\r\nServer: Harness/1")));
			TestTrue(TEXT("The sender field reply contains the Basic challenge"), Client.Received.Contains(TEXT("\r\nWWW-Authenticate: Basic realm")));
			if (bCapture)
			{
				TestTrue(TEXT("The sender field exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("captures chunked request framing", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		int32 DispatchCount = 0;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/chunk-extension")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([this, &DispatchCount](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			++DispatchCount;
			TestTrue(TEXT("The chunked request body is empty"), Request.Body.IsEmpty());
			OnComplete(FHttpServerResponse::Create(FString(), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The chunk extension route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The chunk extension capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* Version;
			const TCHAR* Connection;
			const TCHAR* Framing;
			int32 ExpectedStatus;
			int32 ExpectedDispatches;
			bool bKeepAlive = false;
		} Cases[] = {
			{ TEXT("http-chunk-extension-control"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n"), 200, 1 },
			{ TEXT("http-chunk-extension-compact"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;example=value\r\n\r\n"), 200, 1 },
			{ TEXT("http-chunk-extension-whitespace"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0 \t; \texample \t= \tvalue\r\n\r\n"), 200, 1 },
			{ TEXT("http-chunk-extension-quoted"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;example=\"a;\\\"b\\\\c\";empty=\"\"\r\n\r\n"), 200, 1 },
			{ TEXT("http-chunk-extension-empty-name"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;\r\n\r\n"), 400, 0 },
			{ TEXT("http-chunk-extension-empty-value"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;example=\r\n\r\n"), 400, 0 },
			{ TEXT("http-chunk-extension-open-quote"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;example=\"value\r\n\r\n"), 400, 0 },
			{ TEXT("http-chunk-extension-trailing-whitespace"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;example=value \r\n\r\n"), 400, 0 },
			{ TEXT("http-chunk-extension-invalid-token"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n0;example=value/other\r\n\r\n"), 400, 0 },
			{ TEXT("http-chunk-coding-parameter"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked;example=value\r\n\r\n0\r\n\r\n"), 400, 0 },
			{ TEXT("http-chunk-size-large"), TEXT("1.1"), TEXT("close"), TEXT("Transfer-Encoding: chunked\r\n\r\n10000000000000000\r\n"), 413, 0 },
			{ TEXT("http-chunk-http10-fixed"), TEXT("1.0"), TEXT("keep-alive"), TEXT("Content-Length: 0\r\n\r\n"), 200, 1, true },
			{ TEXT("http-chunk-http10-transfer-coding"), TEXT("1.0"), TEXT("keep-alive"), TEXT("Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n"), 400, 0 },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_body"), EAutomationExpectedErrorFlags::Contains, 5);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_header"), EAutomationExpectedErrorFlags::Contains, -1);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_size"), EAutomationExpectedErrorFlags::Contains, -1);
		for (const auto& Case : Cases)
		{
			const int32 DispatchesBeforeRequest = DispatchCount;
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET /chunk-extension HTTP/%s\r\nHost: localhost\r\nConnection: %s\r\n%s"), Case.Version, Case.Connection, Case.Framing);
			if (!TestTrue(TEXT("The chunk extension request sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			bool bClosed = false;
			const bool bComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client, &Case, &bClosed]() { bClosed = Client.Receive(); return Case.bKeepAlive ? Client.Received.Contains(TEXT("\r\n\r\n")) : bClosed; });
			if (!TestTrue(TEXT("The chunk extension response completes"), bComplete))
			{
				return;
			}
			if (!Case.bKeepAlive)
			{
				TestTrue(TEXT("The closing chunk response ends with a clean EOF"), Client.bConnectionEnded && Client.bEndOfFile && Client.ConnectionEndError == SE_NO_ERROR);
			}
			TestEqual(TEXT("The chunk framing case has the expected dispatch count"), DispatchCount - DispatchesBeforeRequest, Case.ExpectedDispatches);
			TestTrue(TEXT("The chunk framing case has the expected status"), Client.Received.StartsWith(FString::Printf(TEXT("HTTP/%s %d "), Case.Version, Case.ExpectedStatus)));
			if (Case.bKeepAlive)
			{
				const double Deadline = FPlatformTime::Seconds() + 0.1;
				while (!bClosed && FPlatformTime::Seconds() < Deadline)
				{
					Fixture.Module.Tick(0.001f);
					bClosed = Client.Receive();
					FPlatformProcess::Sleep(0.001f);
				}
				TestFalse(TEXT("The HTTP/1.0 fixed length control stays open"), bClosed);
			}
			if (bCapture)
			{
				TestTrue(TEXT("The chunk extension exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("preserves a mixed request pipeline while the final body is incomplete", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		TArray<FString> Bodies;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/pipeline")), EHttpServerRequestVerbs::VERB_GET | EHttpServerRequestVerbs::VERB_POST, FHttpRequestHandler::CreateLambda([&Bodies](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			const FUTF8ToTCHAR Body(reinterpret_cast<const ANSICHAR*>(Request.Body.GetData()), Request.Body.Num());
			Bodies.Add(FString::ConstructFromPtrSize(Body.Get(), Body.Length()));
			OnComplete(FHttpServerResponse::Create(FString::Printf(TEXT("[%d:%s]"), Bodies.Num(), *Bodies.Last()), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The pipeline route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };
		FHttpWireTestClient Client;
		FString CaptureDirectory;
		Client.bCaptureWireBytes = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const FString Prefix(TEXT("POST /pipeline HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n1;name=\"value\"\r\na\r\n0;last\r\n\r\nGET /pipeline HTTP/1.1\r\nHost: localhost\r\n\r\nPOST /pipeline HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\nConnection: close\r\n\r\nb"));
		if (!TestTrue(TEXT("The pipeline prefix sends"), Client.Connect(Port) && Client.SendRaw(Prefix)))
		{
			return;
		}
		const bool bPrefixComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client, &Bodies]() { Client.Receive(); return Bodies.Num() == 2 && Client.Received.EndsWith(TEXT("\r\n\r\n[2:]")); });
		if (!TestTrue(TEXT("The complete pipeline requests finish before the final body arrives"), bPrefixComplete))
		{
			return;
		}
		TestTrue(TEXT("The complete pipeline bodies preserve their order"), Bodies == TArray<FString>{ TEXT("a"), TEXT("") });
		if (!TestTrue(TEXT("The final body and following request send"), Client.SendRaw(TEXT("cGET /pipeline HTTP/1.1\r\nHost: localhost\r\n\r\n"))))
		{
			return;
		}
		const bool bClosed = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { return Client.Receive(); });
		TestTrue(TEXT("The final pipeline response closes the connection"), bClosed);
		TestTrue(TEXT("The closing request prevents another dispatch"), Bodies == TArray<FString>{ TEXT("a"), TEXT(""), TEXT("bc") });
		const int32 FirstResponse = Client.Received.Find(TEXT("\r\n\r\n[1:a]"));
		const int32 SecondResponse = Client.Received.Find(TEXT("\r\n\r\n[2:]"));
		const int32 ThirdResponse = Client.Received.Find(TEXT("\r\n\r\n[3:bc]"));
		TestTrue(TEXT("The pipeline responses preserve request order"), FirstResponse != INDEX_NONE && FirstResponse < SecondResponse && SecondResponse < ThirdResponse);
		if (Client.bCaptureWireBytes)
		{
			TestTrue(TEXT("The pipeline exchange is saved"), !CaptureDirectory.IsEmpty() && Client.SaveWireCapture(CaptureDirectory, TEXT("http-mixed-pipeline-partial-body")));
		}
	});

	It("captures response selection for request transfer coding", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		int32 DispatchCount = 0;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/request-coding")), EHttpServerRequestVerbs::VERB_POST, FHttpRequestHandler::CreateLambda([this, &DispatchCount](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			++DispatchCount;
			TestTrue(TEXT("The handler receives empty content"), Request.Body.IsEmpty());
			OnComplete(FHttpServerResponse::Create(FString(), TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The request coding route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The request coding capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* FieldAndBody;
			int32 ExpectedStatus;
			int32 ExpectedDispatches;
		} Cases[] = {
			{ TEXT("http-request-coding-fixed"), TEXT("Content-Length: 0\r\n\r\n"), 200, 1 },
			{ TEXT("http-request-coding-chunked"), TEXT("Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n"), 200, 1 },
			{ TEXT("http-request-coding-unsupported"), TEXT("Transfer-Encoding: example, chunked\r\n\r\n0\r\n\r\n"), 501, 0 },
			{ TEXT("http-request-coding-nonfinal"), TEXT("Transfer-Encoding: gzip\r\n\r\n"), 400, 0 },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.missing_content_length_header"), EAutomationExpectedErrorFlags::Contains, -1);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_header"), EAutomationExpectedErrorFlags::Contains, -1);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.unsupported_transfer_coding"), EAutomationExpectedErrorFlags::Contains, -1);
		for (const auto& Case : Cases)
		{
			const int32 DispatchesBeforeRequest = DispatchCount;
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = TEXT("POST /request-coding HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n") + FString(Case.FieldAndBody);
			if (!TestTrue(TEXT("The request coding case sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { return Client.Receive(); });
			if (!TestTrue(TEXT("The request coding response completes and closes"), bComplete))
			{
				return;
			}
			TestTrue(TEXT("The request coding response ends with a clean EOF"), Client.bConnectionEnded && Client.bEndOfFile && Client.ConnectionEndError == SE_NO_ERROR);
			const int32 Dispatches = DispatchCount - DispatchesBeforeRequest;
			TestEqual(TEXT("The request coding case has the expected dispatch count"), Dispatches, Case.ExpectedDispatches);
			TestTrue(TEXT("The request coding case has the expected status"), Client.Received.StartsWith(FString::Printf(TEXT("HTTP/1.1 %d "), Case.ExpectedStatus)));
			if (bCapture)
			{
				TestTrue(TEXT("The request coding exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("captures router paths for absolute-form request targets", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		int32 RequestCount = 0;
		FString ObservedPath;
		FString ObservedHost;
		const FDelegateHandle Preprocessor = Router->RegisterRequestPreprocessor(FHttpRequestHandler::CreateLambda([&RequestCount, &ObservedPath, &ObservedHost](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			++RequestCount;
			ObservedPath = Request.RelativePath.GetPath();
			const TArray<FString>* Hosts = Request.Headers.Find(TEXT("host"));
			ObservedHost = Hosts && Hosts->Num() == 1 ? (*Hosts)[0] : FString();
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(ObservedPath + TEXT("\nend\n"), TEXT("text/plain"));
			// The wire capture must retain the handler authority observation for replay.
			Response->Headers.Add(TEXT("X-Observed-Authority"), { ObservedHost });
			OnComplete(MoveTemp(Response));
			return true;
		}));
		ON_SCOPE_EXIT { Router->UnregisterRequestPreprocessor(Preprocessor); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (bCapture && !TestFalse(TEXT("The target capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		const FString Authority = FString::Printf(TEXT("localhost:%u"), Port);
		const FString AbsoluteTarget = TEXT("http://") + Authority;
		const struct
		{
			FString Target;
			FString Host;
			const TCHAR* CaptureName;
		} Cases[] = {
			{ TEXT("/"), Authority, TEXT("http-origin-root") },
			{ AbsoluteTarget, Authority, TEXT("http-absolute-empty-path") },
			{ AbsoluteTarget + TEXT("/"), Authority, TEXT("http-absolute-root") },
			{ AbsoluteTarget + TEXT("/"), TEXT("other.example"), TEXT("http-absolute-root-different-host") },
		};
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Cases); ++Index)
		{
			const auto& Case = Cases[Index];
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n"), *Case.Target, *Case.Host);
			if (!TestTrue(TEXT("The target request sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			if (!TestTrue(TEXT("The target reply contains the complete observation"), PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\nend\n"), ESearchCase::CaseSensitive); })))
			{
				return;
			}
			TestEqual(TEXT("The preprocessor receives one request per target"), RequestCount, Index + 1);
			TestTrue(TEXT("The reply records the observed path"), Client.Received.EndsWith(TEXT("\r\n\r\n") + ObservedPath + TEXT("\nend\n"), ESearchCase::CaseSensitive));
			TestEqual(TEXT("The target reaches the root"), ObservedPath, FString(TEXT("/")));
			TestEqual(TEXT("The handler receives the target authority"), ObservedHost, Authority);
			if (bCapture)
			{
				TestTrue(TEXT("The target exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}

		const struct
		{
			FString Request;
			const TCHAR* CaptureName;
		} MisdirectedCases[] = {
			{ FString::Printf(TEXT("GET HTTPS://%s/ HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n"), *Authority, *Authority), TEXT("http-secure-target-plaintext") },
			{ TEXT("GET urn:example:abs HTTP/1.1\r\nHost:\r\nConnection: close\r\n\r\n"), TEXT("http-unsupported-target-scheme") },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.misdirected_request"), EAutomationExpectedErrorFlags::Contains, UE_ARRAY_COUNT(MisdirectedCases));
		for (const auto& Case : MisdirectedCases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The misdirected target request sends"), Client.Connect(Port) && Client.SendRaw(Case.Request)) || !TestTrue(TEXT("The misdirected target rejection arrives"), PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")) && Client.Received.EndsWith(TEXT("}")); })))
			{
				return;
			}
			TestTrue(TEXT("The plaintext listener returns HTTP 421"), Client.Received.StartsWith(TEXT("HTTP/1.1 421 "), ESearchCase::CaseSensitive));
			TestEqual(TEXT("The misdirected target never reaches the preprocessor"), RequestCount, static_cast<int32>(UE_ARRAY_COUNT(Cases)));
			if (bCapture)
			{
				TestTrue(TEXT("The misdirected target exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}

		const struct
		{
			const TCHAR* Request;
			const TCHAR* CaptureName;
		} UnresolvedAuthorityCases[] = {
			{ TEXT("GET / HTTP/1.1\r\nHost:\r\nConnection: close\r\n\r\n"), TEXT("http-origin-empty-host") },
			{ TEXT("OPTIONS * HTTP/1.1\r\nHost:\r\nConnection: close\r\n\r\n"), TEXT("http-asterisk-empty-host") },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.invalid_host_header"), EAutomationExpectedErrorFlags::Contains, UE_ARRAY_COUNT(UnresolvedAuthorityCases));
		for (const auto& Case : UnresolvedAuthorityCases)
		{
			FHttpWireTestClient RejectedClient;
			RejectedClient.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The unresolved authority request sends"), RejectedClient.Connect(Port) && RejectedClient.SendRaw(Case.Request)) || !TestTrue(TEXT("The unresolved authority rejection arrives"), PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&RejectedClient]() { RejectedClient.Receive(); return RejectedClient.Received.Contains(TEXT("\r\n\r\n")) && RejectedClient.Received.EndsWith(TEXT("}")); })))
			{
				return;
			}
			TestTrue(TEXT("The unresolved authority receives HTTP 400"), RejectedClient.Received.StartsWith(TEXT("HTTP/1.1 400 "), ESearchCase::CaseSensitive));
			TestEqual(TEXT("The unresolved authority never reaches the preprocessor"), RequestCount, static_cast<int32>(UE_ARRAY_COUNT(Cases)));
			if (bCapture)
			{
				TestTrue(TEXT("The unresolved authority exchange is saved"), RejectedClient.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}

		FHttpWireTestClient HostlessClient;
		HostlessClient.bCaptureWireBytes = bCapture;
		if (!TestTrue(TEXT("The HTTP/1.0 request without Host is sent"), HostlessClient.Connect(Port) &&
			HostlessClient.SendRaw(TEXT("GET / HTTP/1.0\r\nConnection: close\r\n\r\n"))))
		{
			return;
		}
		const bool bHostlessComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&HostlessClient]()
		{
			HostlessClient.Receive();
			return HostlessClient.Received.EndsWith(TEXT("\nend\n"), ESearchCase::CaseSensitive);
		});
		TestTrue(TEXT("The HTTP/1.0 request reaches the handler"), bHostlessComplete &&
			HostlessClient.Received.StartsWith(TEXT("HTTP/1.0 200 "), ESearchCase::CaseSensitive));
		TestEqual(TEXT("The effective authority is the local endpoint"), ObservedHost, FString::Printf(TEXT("127.0.0.1:%u"), Port));
		TestEqual(TEXT("The preprocessor saw one additional request"), RequestCount, static_cast<int32>(UE_ARRAY_COUNT(Cases)) + 1);
		if (bCapture)
		{
			TestTrue(TEXT("The hostless HTTP/1.0 exchange is saved"), HostlessClient.SaveWireCapture(CaptureDirectory, TEXT("http10-listener-authority")));
		}
	});

	It("splits query delimiters before decoding each parameter once", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}

		int32 HandledRequests = 0;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/uri-query")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&HandledRequests](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			++HandledRequests;
			const FString Content = FString::Printf(TEXT("%d\n%s\n%s\n%s\nend\n"), Request.QueryParams.Num(), *Request.QueryParams.FindRef(TEXT("key=part")), *Request.QueryParams.FindRef(TEXT("next")), *Request.QueryParams.FindRef(TEXT("literal")));
			OnComplete(FHttpServerResponse::Create(Content, TEXT("text/plain")));
			return true;
		}));
		if (!TestTrue(TEXT("The query route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		FHttpWireTestClient Client;
		Client.bCaptureWireBytes = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		if (Client.bCaptureWireBytes && !TestFalse(TEXT("The query capture directory is empty"), CaptureDirectory.IsEmpty()))
		{
			return;
		}
		if (!TestTrue(TEXT("The query request sends"), Client.Connect(Port) && Client.Send(TEXT("GET"), TEXT("/uri-query?key%3Dpart=value%26part%252F&next=a?b&literal=%25"))))
		{
			return;
		}
		const bool bComplete = PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\nend\n"), ESearchCase::CaseSensitive); });
		if (Client.bCaptureWireBytes)
		{
			TestTrue(TEXT("The query exchange is saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("http-uri-query")));
		}
		if (TestTrue(TEXT("The query reply is complete"), bComplete))
		{
			TestTrue(TEXT("The query reply uses HTTP 200"), Client.Received.StartsWith(TEXT("HTTP/1.1 200"), ESearchCase::CaseSensitive));
			TestTrue(TEXT("The handler receives three query values after one decoding pass"), Client.Received.EndsWith(TEXT("\r\n\r\n3\nvalue&part%2F\na?b\n%\nend\n"), ESearchCase::CaseSensitive));
		}

		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_target"), EAutomationExpectedErrorFlags::Contains, 1);
		FHttpWireTestClient RejectedClient;
		RejectedClient.bCaptureWireBytes = Client.bCaptureWireBytes;
		if (!TestTrue(TEXT("The raw UTF-8 query sends"), RejectedClient.Connect(Port) && RejectedClient.Send(TEXT("GET"), TEXT("/uri-query?key=\u00FC"))) || !TestTrue(TEXT("The raw UTF-8 query reply arrives"), PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&RejectedClient]() { RejectedClient.Receive(); return RejectedClient.Received.Contains(TEXT("\r\n\r\n")) && RejectedClient.Received.EndsWith(TEXT("}")); })))
		{
			return;
		}
		TestTrue(TEXT("The raw UTF-8 query receives HTTP 400"), RejectedClient.Received.StartsWith(TEXT("HTTP/1.1 400 "), ESearchCase::CaseSensitive));
		TestEqual(TEXT("Only the valid request reaches the handler"), HandledRequests, 1);
		if (RejectedClient.bCaptureWireBytes)
		{
			TestTrue(TEXT("The rejected query exchange is saved"), RejectedClient.SaveWireCapture(CaptureDirectory, TEXT("http-uri-query-raw-utf8")));
		}
	});

	It("preserves multipart byte ranges on a shared HTTP listener", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}

		const FString First = FString::ChrN(128, TEXT('a'));
		const FString Last = FString::ChrN(128, TEXT('z'));
		const FString Representation = First + FString::ChrN(256, TEXT('m')) + Last;
		const FString Unsatisfied = TEXT("Requested range is outside the representation");
		const FString Multipart = FString::Printf(TEXT("--ranges\r\nContent-Type: text/plain\r\nContent-Range: bytes 0-127/512\r\n\r\n%s\r\n--ranges\r\nContent-Type: text/plain\r\nContent-Range: bytes 384-511/512\r\n\r\n%s\r\n--ranges--\r\n"), *First, *Last);
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/multipart-ranges")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&Representation, &First, &Multipart, &Unsatisfied](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			const TArray<FString>* IfRange = Request.Headers.Find(TEXT("If-Range"));
			const TArray<FString>* Range = Request.Headers.Find(TEXT("Range"));
			const bool bSendRange = Range && (!IfRange || (IfRange->Num() == 1 && (*IfRange)[0].Equals(TEXT("\"ranges\""), ESearchCase::CaseSensitive)));
			const bool bUnsatisfied = bSendRange && Range->Num() == 1 && (*Range)[0].Equals(TEXT("bytes=512-"), ESearchCase::CaseSensitive);
			const bool bCoalesced = bSendRange && Range->Num() == 1 && (*Range)[0].Equals(TEXT("bytes=0-63,72-127"), ESearchCase::CaseSensitive);
			const bool bMultipart = bSendRange && !bUnsatisfied && !bCoalesced;
			const FString& Content = bUnsatisfied ? Unsatisfied : bCoalesced ? First : bMultipart ? Multipart : Representation;
			const FTCHARToUTF8 BodyUtf8(*Content);
			TArray<uint8> Bytes;
			Bytes.Append(reinterpret_cast<const uint8*>(BodyUtf8.Get()), BodyUtf8.Length());
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(MoveTemp(Bytes), bMultipart ? TEXT("multipart/byteranges; boundary=ranges") : TEXT("text/plain"));
			if (bUnsatisfied)
			{
				Response->Code = static_cast<EHttpServerResponseCodes>(416);
				Response->Headers.Add(TEXT("Content-Range"), {TEXT("bytes */512")});
			}
			else if (bSendRange)
			{
				Response->Code = EHttpServerResponseCodes::PartialContent;
				if (bCoalesced)
				{
					Response->Headers.Add(TEXT("Content-Range"), {TEXT("bytes 0-127/512")});
				}
			}
			Response->Headers.Add(TEXT("Date"), {TEXT("Sun, 06 Nov 1994 08:49:37 GMT")});
			Response->Headers.Add(TEXT("Cache-Control"), {TEXT("max-age=3600")});
			Response->Headers.Add(TEXT("ETag"), {TEXT("\"ranges\"")});
			Response->Headers.Add(TEXT("Expires"), {TEXT("Sun, 06 Nov 1994 09:49:37 GMT")});
			Response->Headers.Add(TEXT("Content-Location"), {TEXT("/multipart-ranges")});
			Response->Headers.Add(TEXT("Vary"), {TEXT("Accept")});
			if (!bSendRange || !IfRange)
			{
				Response->Headers.Add(TEXT("Content-Language"), {TEXT("en")});
				Response->Headers.Add(TEXT("Last-Modified"), {TEXT("Sun, 06 Nov 1994 07:49:37 GMT")});
			}
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The multipart route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const auto CheckReply = [this, Port, &Module, bCapture, &CaptureDirectory](const TCHAR* Headers, const TCHAR* Status, const FString& ExpectedBody, const TCHAR* Name, const TCHAR* ExpectedHeader = nullptr)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The range fixture request sends"), Client.Connect(Port) && Client.Send(TEXT("GET"), TEXT("/multipart-ranges"), Headers)))
			{
				return;
			}
			const FString ExpectedContent = TEXT("\r\n\r\n") + ExpectedBody;
			if (!TestTrue(TEXT("The range fixture reply preserves the complete body"), PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client, &ExpectedContent]() { Client.Receive(); return Client.Received.EndsWith(ExpectedContent, ESearchCase::CaseSensitive); })))
			{
				return;
			}
			TestTrue(TEXT("The range fixture reply uses the expected status"), Client.Received.StartsWith(Status, ESearchCase::CaseSensitive));
			if (ExpectedHeader)
			{
				TestTrue(TEXT("The range fixture reply preserves the expected header"), Client.Received.Contains(ExpectedHeader, ESearchCase::IgnoreCase));
			}
			if (bCapture)
			{
				TestTrue(TEXT("The range fixture exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Name));
			}
		};
		CheckReply(TEXT("Connection: close\r\n"), TEXT("HTTP/1.1 200"), Representation, TEXT("http-multipart-reference"));
		CheckReply(TEXT("Range: bytes=0-127,384-511\r\nConnection: close\r\n"), TEXT("HTTP/1.1 206"), Multipart, TEXT("http-multipart-ranges"));
		CheckReply(TEXT("Range: bytes=0-63,72-127\r\nConnection: close\r\n"), TEXT("HTTP/1.1 206"), First, TEXT("http-coalesced-range"), TEXT("\r\nContent-Range: bytes 0-127/512\r\n"));
		CheckReply(TEXT("Range: bytes=0-127,384-511\r\nIf-Range: \"ranges\"\r\nConnection: close\r\n"), TEXT("HTTP/1.1 206"), Multipart, TEXT("http-if-range-current"));
		CheckReply(TEXT("Range: bytes=0-127,384-511\r\nIf-Range: \"Ranges\"\r\nConnection: close\r\n"), TEXT("HTTP/1.1 200"), Representation, TEXT("http-if-range-stale"));
		CheckReply(TEXT("Range: bytes=512-\r\nConnection: close\r\n"), TEXT("HTTP/1.1 416"), Unsatisfied, TEXT("http-range-unsatisfied"), TEXT("\r\nContent-Range: bytes */512\r\n"));
		CheckReply(TEXT("Range: bytes=512-\r\nIf-Range: \"ranges\"\r\nConnection: close\r\n"), TEXT("HTTP/1.1 416"), Unsatisfied, TEXT("http-range-unsatisfied-if-range-current"), TEXT("\r\nContent-Range: bytes */512\r\n"));
		CheckReply(TEXT("Range: bytes=512-\r\nIf-Range: \"Ranges\"\r\nConnection: close\r\n"), TEXT("HTTP/1.1 200"), Representation, TEXT("http-range-unsatisfied-if-range-stale"));
	});

	It("suppresses Reset Content response bytes and preserves the next response", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/reset-content")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			if (Request.QueryParams.Contains(TEXT("next")))
			{
				OnComplete(FHttpServerResponse::Create(FString(TEXT("next")), TEXT("text/plain")));
				return true;
			}
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("forbidden")), TEXT("text/plain"));
			Response->Code = EHttpServerResponseCodes::ResetContent;
			Response->Headers.Add(TEXT("Content-Length"), { TEXT("9") });
			Response->Headers.Add(TEXT("Transfer-Encoding"), { TEXT("gzip") });
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The reset content route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		FHttpWireTestClient Client;
		Client.bCaptureWireBytes = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const auto Pump = [&Module]() { Module.Tick(0.001f); };
		if (!TestTrue(TEXT("The reset content client connects"), Client.Connect(Port)) || !TestTrue(TEXT("The first request sends"), Client.Send(TEXT("GET"), TEXT("/reset-content"))) || !TestTrue(TEXT("The first response head arrives"), PumpHttpWireUntil(Pump, [&Client]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")); })))
		{
			return;
		}
		const int32 HeaderEnd = Client.Received.Find(TEXT("\r\n\r\n"));
		const FString Head = Client.Received.Left(HeaderEnd + 2);
		TestTrue(TEXT("The first response returns HTTP 205"), Head.StartsWith(TEXT("HTTP/1.1 205")));
		TestTrue(TEXT("Reset Content reports zero length"), Head.Contains(TEXT("\r\ncontent-length: 0\r\n")));
		TestFalse(TEXT("Reset Content omits Transfer-Encoding"), Head.Contains(TEXT("\r\ntransfer-encoding:")));
		if (!TestTrue(TEXT("The next request sends on the same connection"), Client.Send(TEXT("GET"), TEXT("/reset-content?next=1"), TEXT("Connection: close\r\n"))) || !TestTrue(TEXT("The next response arrives"), PumpHttpWireUntil(Pump, [&Client]() { Client.Receive(); return Client.Received.EndsWith(TEXT("\r\n\r\nnext")); })))
		{
			return;
		}
		TestTrue(TEXT("The next response immediately follows the Reset Content head"), Client.Received.Mid(HeaderEnd + 4).StartsWith(TEXT("HTTP/1.1 200")));
		if (Client.bCaptureWireBytes)
		{
			TestTrue(TEXT("The reset content exchange is saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("http-reset-content")));
		}
	});

	It("omits transfer coding on HEAD and Not Modified replies for a chunked GET", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/reference-coding")), EHttpServerRequestVerbs::VERB_GET | EHttpServerRequestVerbs::VERB_HEAD, FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("data")), TEXT("text/plain"));
			Response->Flags = EHttpServerResponseFlags::MultipleWriteStream;
			Response->Headers.Add(TEXT("ETag"), { TEXT("\"ref\"") });
			Response->Headers.Add(TEXT("Transfer-Encoding"), { TEXT("chunked") });
			if (Request.Headers.Contains(TEXT("If-None-Match")))
			{
				Response->Code = EHttpServerResponseCodes::NotModified;
				Response->Headers.Add(TEXT("Content-Length"), { TEXT("4") });
			}
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The reference coding route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const auto ReadResponse = [this, Port, &Module, bCapture, &CaptureDirectory](FHttpWireTestClient& Client, const TCHAR* Method, const TCHAR* Headers, const TCHAR* Ending, const TCHAR* Name)
		{
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The reference coding client connects"), Client.Connect(Port)) || !TestTrue(TEXT("The reference coding request sends"), Client.Send(Method, TEXT("/reference-coding"), Headers)) || !TestTrue(TEXT("The response completes and closes"), PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client]() { return Client.Receive(); })) || !TestTrue(TEXT("The response has the expected ending"), Client.Received.EndsWith(Ending)))
			{
				return false;
			}
			return !bCapture || TestTrue(TEXT("The reference coding exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Name));
		};
		const TCHAR* Close = TEXT("Connection: close\r\n");
		FHttpWireTestClient Get;
		if (!ReadResponse(Get, TEXT("GET"), Close, TEXT("\r\n0\r\n\r\n"), TEXT("http-reference-get")))
		{
			return;
		}
		TestTrue(TEXT("GET returns HTTP 200"), Get.Received.StartsWith(TEXT("HTTP/1.1 200")));
		TestTrue(TEXT("GET sends chunked transfer coding"), Get.Received.Contains(TEXT("\r\ntransfer-encoding: chunked\r\n")));
		TestTrue(TEXT("GET sends the representation"), Get.Received.EndsWith(TEXT("\r\n\r\n4\r\ndata\r\n0\r\n\r\n")));

		FHttpWireTestClient Head;
		FHttpWireTestClient NotModified;
		if (!ReadResponse(Head, TEXT("HEAD"), Close, TEXT("\r\n\r\n"), TEXT("http-reference-head")) || !ReadResponse(NotModified, TEXT("GET"), TEXT("Connection: close\r\nIf-None-Match: \"ref\"\r\n"), TEXT("\r\n\r\n"), TEXT("http-reference-not-modified")))
		{
			return;
		}
		TestTrue(TEXT("HEAD returns HTTP 200"), Head.Received.StartsWith(TEXT("HTTP/1.1 200")));
		TestTrue(TEXT("The conditional GET returns HTTP 304"), NotModified.Received.StartsWith(TEXT("HTTP/1.1 304")));
		TestTrue(TEXT("The 304 length matches the GET content"), NotModified.Received.Contains(TEXT("\r\ncontent-length: 4\r\n")));
		for (const FHttpWireTestClient* Client : { &Head, &NotModified })
		{
			TestFalse(TEXT("The bodyless reply omits Transfer-Encoding"), Client->Received.Contains(TEXT("\r\ntransfer-encoding:")));
			TestTrue(TEXT("The bodyless reply ends at its first header boundary"), Client->Received.Find(TEXT("\r\n\r\n")) == Client->Received.Len() - 4);
		}
	});

	It("routes OPTIONS and TRACE without a CONNECT tunnel", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}

		const FString Reflection = TEXT("TRACE /http-methods HTTP/1.1\r\nHost: localhost\r\n\r\n");
		TArray<FHttpServerRequest> ReceivedRequests;
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/http-methods")), EHttpServerRequestVerbs::VERB_OPTIONS | EHttpServerRequestVerbs::VERB_TRACE, FHttpRequestHandler::CreateLambda([&Reflection, &ReceivedRequests](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			ReceivedRequests.Add(Request);
			TUniquePtr<FHttpServerResponse> Response;
			if (Request.Verb == EHttpServerRequestVerbs::VERB_TRACE)
			{
				Response = FHttpServerResponse::Create(Reflection, TEXT("message/http"));
			}
			else
			{
				Response = MakeUnique<FHttpServerResponse>();
				Response->Code = EHttpServerResponseCodes::Ok;
				Response->Headers.Add(TEXT("Allow"), { TEXT("OPTIONS, TRACE") });
			}
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The method route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		const FString Authority = FString::Printf(TEXT("localhost:%u"), Port);
		const struct
		{
			const TCHAR* CaptureName;
			FString Request;
			const TCHAR* Status;
			const TCHAR* ResponseSuffix;
		} Cases[] = {
			{ TEXT("http-options"), TEXT("OPTIONS /http-methods HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("200"), TEXT("\r\n\r\n") },
			{ TEXT("http-options-content"), TEXT("OPTIONS /http-methods HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: 5\r\nConnection: close\r\n\r\nprobe"), TEXT("200"), TEXT("\r\n\r\n") },
			{ TEXT("http-trace"), TEXT("TRACE /http-methods HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("200"), *Reflection },
			{ TEXT("http-options-asterisk"), TEXT("OPTIONS * HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("404"), TEXT("}") },
			{ TEXT("http-connect"), FString::Printf(TEXT("CONNECT %s HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n"), *Authority, *Authority), TEXT("404"), TEXT("}") },
			{ TEXT("http-connect-empty-port"), TEXT("CONNECT localhost: HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("400"), TEXT("}") },
			{ TEXT("http-connect-port-out-of-range"), TEXT("CONNECT localhost:65536 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("400"), TEXT("}") },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_target"), EAutomationExpectedErrorFlags::Contains, 2);
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		for (const auto& Case : Cases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("The method client connects"), Client.Connect(Port)) || !TestTrue(Case.CaptureName, Client.SendRaw(Case.Request)) || !TestTrue(Case.CaptureName, PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client, &Case]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")) && Client.Received.EndsWith(Case.ResponseSuffix, ESearchCase::CaseSensitive); })))
			{
				return;
			}
			TestTrue(Case.CaptureName, Client.Received.StartsWith(FString::Printf(TEXT("HTTP/1.1 %s"), Case.Status)));
			if (bCapture)
			{
				TestTrue(TEXT("The method exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
		if (TestEqual(TEXT("Only resource-target requests reach the route"), ReceivedRequests.Num(), 3))
		{
			TestTrue(TEXT("The first OPTIONS request has no content"), ReceivedRequests[0].Verb == EHttpServerRequestVerbs::VERB_OPTIONS && ReceivedRequests[0].Body.IsEmpty());
			const TArray<FString>* MediaTypes = ReceivedRequests[1].Headers.Find(TEXT("content-type"));
			TestTrue(TEXT("OPTIONS preserves the request media type"), MediaTypes && *MediaTypes == TArray<FString>{ TEXT("text/plain") });
			TestTrue(TEXT("OPTIONS preserves the request content"), ReceivedRequests[1].Verb == EHttpServerRequestVerbs::VERB_OPTIONS && ReceivedRequests[1].Body == TArray<uint8>{ 'p', 'r', 'o', 'b', 'e' });
			TestTrue(TEXT("TRACE reaches the route without content"), ReceivedRequests[2].Verb == EHttpServerRequestVerbs::VERB_TRACE && ReceivedRequests[2].Body.IsEmpty());
		}
	});

	It("captures HTTP errors for invalid response statuses and unsupported protocol transitions", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FDelegateHandle Preprocessor = Router->RegisterRequestPreprocessor(FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			TUniquePtr<FHttpServerResponse> Response = MakeUnique<FHttpServerResponse>();
			if (Request.RelativePath.GetPath() == TEXT("/invalid-status"))
			{
				Response->Code = static_cast<EHttpServerResponseCodes>(600);
			}
			else if (Request.RelativePath.GetPath() != TEXT("/unset-status"))
			{
				Response->Code = Request.Verb == EHttpServerRequestVerbs::VERB_CONNECT ? EHttpServerResponseCodes::Ok : EHttpServerResponseCodes::SwitchProtocol;
			}
			OnComplete(MoveTemp(Response));
			return true;
		}));
		ON_SCOPE_EXIT { Router->UnregisterRequestPreprocessor(Preprocessor); };

		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* Request;
			const TCHAR* ErrorCode;
		} Cases[] = {
			{ TEXT("http-declined-tunnel"), TEXT("CONNECT localhost:443 HTTP/1.1\r\nHost: localhost:443\r\nConnection: close\r\n\r\n"), TEXT("unsupported_protocol_transition") },
			{ TEXT("http-declined-upgrade"), TEXT("GET /transition HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade, close\r\nUpgrade: test/1\r\n\r\n"), TEXT("unsupported_protocol_transition") },
			{ TEXT("http-rejected-unset-status"), TEXT("GET /unset-status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("invalid_response_status") },
			{ TEXT("http-rejected-out-of-range-status"), TEXT("GET /invalid-status HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("invalid_response_status") },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.unsupported_protocol_transition"), EAutomationExpectedErrorFlags::Contains, 2);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.invalid_response_status"), EAutomationExpectedErrorFlags::Contains, 2);
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		for (const auto& Case : Cases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(Case.CaptureName, Client.Connect(Port) && Client.SendRaw(Case.Request)) || !TestTrue(Case.CaptureName, PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")) && Client.Received.EndsWith(TEXT("}")); })))
			{
				return;
			}
			TestTrue(Case.CaptureName, Client.Received.StartsWith(TEXT("HTTP/1.1 500 "), ESearchCase::CaseSensitive));
			TestTrue(Case.CaptureName, Client.Received.Contains(Case.ErrorCode, ESearchCase::CaseSensitive));
			if (bCapture)
			{
				TestTrue(TEXT("The error exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("captures valid and rejected protocol advertisements for HTTP 426", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(FHttpPath(TEXT("/upgrade-required")), EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("upgrade required")), TEXT("text/plain"));
			Response->Code = UE::HttpServer::Private::UpgradeRequired;
			if (!Request.QueryParams.Contains(TEXT("missing")))
			{
				Response->Headers.Add(TEXT("Upgrade"), {Request.QueryParams.Contains(TEXT("malformed")) ? TEXT("test/") : TEXT("test/1, alternate")});
			}
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The upgrade-required route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* Path;
			const TCHAR* BodyEnd;
			bool bValid;
		} Cases[] = {
			{ TEXT("http-upgrade-required"), TEXT("/upgrade-required"), TEXT("upgrade required"), true },
			{ TEXT("http-upgrade-required-missing"), TEXT("/upgrade-required?missing=1"), TEXT("}"), false },
			{ TEXT("http-upgrade-required-malformed"), TEXT("/upgrade-required?malformed=1"), TEXT("}"), false },
		};
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.invalid_response_field"), EAutomationExpectedErrorFlags::Contains, 2);
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		for (const auto& Case : Cases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(Case.CaptureName, Client.Connect(Port) && Client.Send(TEXT("GET"), Case.Path)) || !TestTrue(Case.CaptureName, PumpHttpWireUntil([&Fixture]() { Fixture.Module.Tick(0.001f); }, [&Client, &Case]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")) && Client.Received.EndsWith(Case.BodyEnd); })))
			{
				return;
			}
			TestTrue(Case.CaptureName, Client.Received.StartsWith(Case.bValid ? TEXT("HTTP/1.1 426 ") : TEXT("HTTP/1.1 500 "), ESearchCase::CaseSensitive));
			if (Case.bValid)
			{
				TestTrue(TEXT("The acceptable protocols keep their order"), Client.Received.Contains(TEXT("\r\nUpgrade: test/1, alternate\r\n"), ESearchCase::CaseSensitive));
				TestTrue(TEXT("Connection names Upgrade"), Client.Received.Contains(TEXT("\r\nconnection: upgrade\r\n"), ESearchCase::CaseSensitive));
			}
			if (bCapture)
			{
				TestTrue(TEXT("The upgrade exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("frames handler responses to conditional GET requests", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		FHttpServerModule& Module = Fixture.Module;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}

		const FDateTime LastModified(1994, 11, 6, 8, 49, 37);
		const FString CurrentTag = TEXT("\"v1\"");
		const FHttpPath Path(TEXT("/conditional-precedence"));
		const FHttpRouteHandle Route = Router->BindRoute(Path, EHttpServerRequestVerbs::VERB_GET, FHttpRequestHandler::CreateLambda([&](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			const auto ReadField = [&Request](const TCHAR* Name)
			{
				const TArray<FString>* Values = Request.Headers.Find(Name);
				return Values && Values->Num() == 1 ? (*Values)[0] : FString();
			};
			const FString Match = ReadField(TEXT("if-match"));
			const FString NoneMatch = ReadField(TEXT("if-none-match"));
			FDateTime Date;
			TUniquePtr<FHttpServerResponse> Response;
			// The route supplies a policy for this fixture's single entity tags because HTTPServer does not evaluate preconditions.
			if (Match.IsEmpty() ? FDateTime::ParseHttpDate(ReadField(TEXT("if-unmodified-since")), Date) && LastModified > Date : !Match.Equals(CurrentTag, ESearchCase::CaseSensitive))
			{
				Response = FHttpServerResponse::Error(EHttpServerResponseCodes::PrecondFailed, TEXT("precondition_failed"));
			}
			else if (NoneMatch.IsEmpty() ? FDateTime::ParseHttpDate(ReadField(TEXT("if-modified-since")), Date) && LastModified <= Date : NoneMatch.Equals(CurrentTag, ESearchCase::CaseSensitive))
			{
				Response = MakeUnique<FHttpServerResponse>();
				Response->Code = EHttpServerResponseCodes::NotModified;
			}
			else
			{
				Response = FHttpServerResponse::Create(FString(TEXT("representation")), TEXT("text/plain"));
			}
			Response->Headers.Add(TEXT("ETag"), { CurrentTag });
			Response->Headers.Add(TEXT("Last-Modified"), { TEXT("Sun, 06 Nov 1994 08:49:37 GMT") });
			OnComplete(MoveTemp(Response));
			return true;
		}));
		if (!TestTrue(TEXT("The conditional route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* Fields;
			const TCHAR* Status;
			const TCHAR* ResponseSuffix;
		} Cases[] = {
			{ TEXT("http-precedence-reference"), TEXT(""), TEXT("200"), TEXT("representation") },
			{ TEXT("http-precedence-ims-only"), TEXT("If-Modified-Since: Mon, 07 Nov 1994 08:49:37 GMT\r\n"), TEXT("304"), TEXT("\r\n\r\n") },
			{ TEXT("http-precedence-ius-only"), TEXT("If-Unmodified-Since: Sat, 05 Nov 1994 08:49:37 GMT\r\n"), TEXT("412"), TEXT("}") },
			{ TEXT("http-precedence-inm-match-over-ims"), TEXT("If-None-Match: \"v1\"\r\nIf-Modified-Since: Sat, 05 Nov 1994 08:49:37 GMT\r\n"), TEXT("304"), TEXT("\r\n\r\n") },
			{ TEXT("http-precedence-inm-nomatch-over-ims"), TEXT("If-None-Match: \"v0\"\r\nIf-Modified-Since: Mon, 07 Nov 1994 08:49:37 GMT\r\n"), TEXT("200"), TEXT("representation") },
			{ TEXT("http-precedence-im-nomatch-over-ius"), TEXT("If-Match: \"v0\"\r\nIf-Unmodified-Since: Mon, 07 Nov 1994 08:49:37 GMT\r\n"), TEXT("412"), TEXT("}") },
			{ TEXT("http-precedence-im-match-over-ius"), TEXT("If-Match: \"v1\"\r\nIf-Unmodified-Since: Sat, 05 Nov 1994 08:49:37 GMT\r\n"), TEXT("200"), TEXT("representation") },
		};
		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		for (const auto& Case : Cases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n%s\r\n"), *Path.GetPath(), Case.Fields);
			if (!TestTrue(TEXT("The conditional client connects"), Client.Connect(Port)) || !TestTrue(Case.CaptureName, Client.SendRaw(Request)) || !TestTrue(Case.CaptureName, PumpHttpWireUntil([&Module]() { Module.Tick(0.001f); }, [&Client, &Case]() { Client.Receive(); return Client.Received.Contains(TEXT("\r\n\r\n")) && Client.Received.EndsWith(Case.ResponseSuffix, ESearchCase::CaseSensitive); })))
			{
				return;
			}
			TestTrue(Case.CaptureName, Client.Received.StartsWith(FString::Printf(TEXT("HTTP/1.1 %s"), Case.Status)));
			if (bCapture)
			{
				TestTrue(TEXT("The conditional exchange is saved"), Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}
	});

	It("enforces request-target and header-section limits with 414 and 431 and preserves HEAD bodyless errors", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(
			FHttpPath(TEXT("/request-limits")),
			EHttpServerRequestVerbs::VERB_GET | EHttpServerRequestVerbs::VERB_HEAD,
			FHttpRequestHandler::CreateLambda([](const FHttpServerRequest&, const FHttpResultCallback& OnComplete)
			{
				OnComplete(FHttpServerResponse::Create(FString(TEXT("ok")), TEXT("text/plain")));
				return true;
			}));
		if (!TestTrue(TEXT("The request limits route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		const TCHAR* Section = TEXT("HTTPServer.Connections");
		FString PreviousTargetLimit;
		FString PreviousHeaderLimit;
		const bool bHadTargetLimit = GConfig->GetString(Section, TEXT("MaxRequestTargetBytes"), PreviousTargetLimit, GEngineIni);
		const bool bHadHeaderLimit = GConfig->GetString(Section, TEXT("MaxRequestHeaderBytes"), PreviousHeaderLimit, GEngineIni);
		FConfigFile* const EngineConfig = GConfig->FindConfigFile(GEngineIni);
		const bool bWasDirty = EngineConfig && EngineConfig->Dirty;
		ON_SCOPE_EXIT
		{
			const auto RestoreLimit = [&](const TCHAR* Key, bool bHadKey, const FString& PreviousValue)
			{
				if (bHadKey)
				{
					GConfig->SetString(Section, Key, *PreviousValue, GEngineIni);
				}
				else
				{
					GConfig->RemoveKey(Section, Key, GEngineIni);
				}
			};
			RestoreLimit(TEXT("MaxRequestTargetBytes"), bHadTargetLimit, PreviousTargetLimit);
			RestoreLimit(TEXT("MaxRequestHeaderBytes"), bHadHeaderLimit, PreviousHeaderLimit);
			if (EngineConfig)
			{
				EngineConfig->Dirty = bWasDirty;
			}
			FHttpServerConfig::OnConfigSectionsChanged(GEngineIni, { Section });
		};
		GConfig->SetString(Section, TEXT("MaxRequestTargetBytes"), TEXT("7168"), GEngineIni);
		GConfig->SetString(Section, TEXT("MaxRequestHeaderBytes"), TEXT("61440"), GEngineIni);
		FHttpServerConfig::OnConfigSectionsChanged(GEngineIni, { Section });
		const FHttpServerConnectionConfig Config = FHttpServerConfig::GetConnectionConfig();
		if (!TestEqual(TEXT("Configured target limit"), Config.MaxRequestTargetBytes, 7168) || !TestEqual(TEXT("Configured header limit"), Config.MaxRequestHeaderBytes, 61440))
		{
			return;
		}

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const auto Pump = [&Fixture]() { Fixture.Module.Tick(0.001f); };

		// Expected error logs: 414 complete, 414 truncated, 414 HEAD, 431 streamed, 431 HEAD
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.uri_too_long"), EAutomationExpectedErrorFlags::Contains, 3);
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.request_header_fields_too_large"), EAutomationExpectedErrorFlags::Contains, 2);

		// 1. Target exactly at MaxRequestTargetBytes -> 200 OK
		{
			const FString TargetPrefix(TEXT("/request-limits?p="));
			const FString ExactTarget = TargetPrefix + FString::ChrN(Config.MaxRequestTargetBytes - TargetPrefix.Len(), TEXT('a'));
			TestEqual(TEXT("Exact target length equals MaxRequestTargetBytes"), ExactTarget.Len(), Config.MaxRequestTargetBytes);
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), *ExactTarget);
			if (!TestTrue(TEXT("Exact target request sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Exact target returns 200 OK"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 200 ")) && Client.Received.EndsWith(TEXT("\r\n\r\nok")));
			if (bCapture)
			{
				TestTrue(TEXT("Exact target capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-target-exact-200")));
			}
		}

		// 2. Target at MaxRequestTargetBytes + 1 (complete with CRLF) -> 414 UriTooLong + close
		{
			const FString TargetPrefix(TEXT("/request-limits?p="));
			const FString OverTarget = TargetPrefix + FString::ChrN(Config.MaxRequestTargetBytes + 1 - TargetPrefix.Len(), TEXT('b'));
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), *OverTarget);
			if (!TestTrue(TEXT("Oversized complete target sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Oversized complete target returns 414 and closes"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 414 ")) && Client.Received.Contains(TEXT("uri_too_long")));
			if (bCapture)
			{
				TestTrue(TEXT("Oversized complete target capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-target-over-414")));
			}
		}

		// 3. Target at MaxRequestTargetBytes + 1 (truncated without CRLF) -> 414 UriTooLong + close
		{
			const FString TargetPrefix(TEXT("/request-limits?p="));
			const FString OverTarget = TargetPrefix + FString::ChrN(Config.MaxRequestTargetBytes + 1 - TargetPrefix.Len(), TEXT('c'));
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET %s"), *OverTarget);
			if (!TestTrue(TEXT("Oversized truncated target sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Oversized truncated target returns 414 without waiting for CRLF"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 414 ")) && Client.Received.Contains(TEXT("uri_too_long")));
			if (bCapture)
			{
				TestTrue(TEXT("Oversized truncated target capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-target-truncated-414")));
			}
		}

		// 4. HEAD exceeding MaxRequestTargetBytes -> 414 with zero body bytes
		{
			const FString TargetPrefix(TEXT("/request-limits?p="));
			const FString OverTarget = TargetPrefix + FString::ChrN(Config.MaxRequestTargetBytes + 1 - TargetPrefix.Len(), TEXT('d'));
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("HEAD %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), *OverTarget);
			if (!TestTrue(TEXT("Oversized HEAD target sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Oversized HEAD target returns 414 with empty body"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 414 ")) && Client.Received.EndsWith(TEXT("\r\n\r\n")));
			if (bCapture)
			{
				TestTrue(TEXT("Oversized HEAD target capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-head-414")));
			}
		}

		// 5. Header section exactly at MaxRequestHeaderBytes -> 200 OK
		{
			const FString RequestHeadPrefix(TEXT("GET /request-limits HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nX-Pad: "));
			const FString RequestHeadSuffix(TEXT("\r\n\r\n"));
			const int32 PadLen = Config.MaxRequestHeaderBytes - RequestHeadPrefix.Len() - RequestHeadSuffix.Len();
			const FString Request = RequestHeadPrefix + FString::ChrN(PadLen, TEXT('h')) + RequestHeadSuffix;
			TestEqual(TEXT("Exact header section equals MaxRequestHeaderBytes"), Request.Len(), Config.MaxRequestHeaderBytes);
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("Exact header section sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Exact header section returns 200 OK"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 200 ")) && Client.Received.EndsWith(TEXT("\r\n\r\nok")));
			if (bCapture)
			{
				TestTrue(TEXT("Exact header section capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-header-exact-200")));
			}
		}

		// 6. Header section exceeding MaxRequestHeaderBytes (streamed across chunks without terminator) -> 431 + close
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("Oversized header client connects"), Client.Connect(Port)))
			{
				return;
			}
			const FString Prefix(TEXT("GET /request-limits HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n"));
			if (!TestTrue(TEXT("Prefix sends"), Client.SendRaw(Prefix)))
			{
				return;
			}
			int32 SentBytes = Prefix.Len();
			const FString ChunkLine = FString::Printf(TEXT("X-Chunk: %s\r\n"), *FString::ChrN(4080, TEXT('x')));
			while (SentBytes <= Config.MaxRequestHeaderBytes)
			{
				if (!TestTrue(TEXT("Header chunk sends"), Client.SendRaw(ChunkLine)))
				{
					return;
				}
				SentBytes += ChunkLine.Len();
				Fixture.Module.Tick(0.001f);
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Streamed oversized headers return 431 and close"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 431 ")) && Client.Received.Contains(TEXT("request_header_fields_too_large")));
			if (bCapture)
			{
				TestTrue(TEXT("Oversized streamed header capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-header-over-431")));
			}
		}

		// 7. HEAD exceeding MaxRequestHeaderBytes -> 431 with zero body bytes
		{
			const FString RequestHeadPrefix(TEXT("HEAD /request-limits HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\nX-Pad: "));
			const FString Request = RequestHeadPrefix + FString::ChrN(Config.MaxRequestHeaderBytes + 16 - RequestHeadPrefix.Len(), TEXT('z'));
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			if (!TestTrue(TEXT("Oversized HEAD header sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Oversized HEAD headers return 431 with empty body"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 431 ")) && Client.Received.EndsWith(TEXT("\r\n\r\n")));
			if (bCapture)
			{
				TestTrue(TEXT("Oversized HEAD header capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("request-limits-head-431")));
			}
		}
	});

	It("sanitizes outgoing Connection empty members and enforces incoming empty comma-list element limit", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}
		const FHttpRouteHandle Route = Router->BindRoute(
			FHttpPath(TEXT("/connection-options")),
			EHttpServerRequestVerbs::VERB_GET,
			FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
			{
				TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("ok")), TEXT("text/plain"));
				if (Request.QueryParams.Contains(TEXT("dirty_conn")))
				{
					Response->Headers.Add(TEXT("Connection"), { TEXT(", , x-ext , keep-alive , ") });
				}
				OnComplete(MoveTemp(Response));
				return true;
			}));
		if (!TestTrue(TEXT("The connection options route binds"), Route.IsValid()))
		{
			return;
		}
		ON_SCOPE_EXIT { Router->UnbindRoute(Route); };

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const auto Pump = [&Fixture]() { Fixture.Module.Tick(0.001f); };

		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.malformed_request_header"), EAutomationExpectedErrorFlags::Contains, 1);

		// 1. Outgoing Connection header with empty comma members stripped cleanly on close
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request(TEXT("GET /connection-options?dirty_conn=1 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
			if (!TestTrue(TEXT("Dirty outgoing Connection request sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("Dirty outgoing Connection response returns 200"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 200 ")));
			TestTrue(TEXT("Outgoing Connection retains x-ext cleanly"), Client.Received.Contains(TEXT("\r\nConnection: x-ext\r\n")));
			TestFalse(TEXT("Outgoing Connection has no empty list member"), Client.Received.Contains(TEXT("Connection: ,")) || Client.Received.Contains(TEXT(", ,")) || Client.Received.Contains(TEXT(",\r\n")));
			if (bCapture)
			{
				TestTrue(TEXT("Outgoing Connection sanitization capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("connection-options-outgoing-connection-sanitized")));
			}
		}

		// 2. Incoming comma-list with 8 and 16 empty elements accepted (200 OK)
		const struct
		{
			int32 EmptyCount;
			const TCHAR* CaptureName;
		} ValidCases[] = {
			{ 8, TEXT("connection-options-empty-list-8-ok") },
			{ UE::HttpServer::FieldSyntax::MaxEmptyListElements, TEXT("connection-options-empty-list-16-ok") },
		};
		for (const auto& Case : ValidCases)
		{
			FString EmptyPrefix;
			for (int32 Index = 0; Index < Case.EmptyCount; ++Index)
			{
				EmptyPrefix += TEXT(", ");
			}
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET /connection-options HTTP/1.1\r\nHost: localhost\r\nConnection: %sclose\r\n\r\n"), *EmptyPrefix);
			if (!TestTrue(Case.CaptureName, Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(Case.CaptureName, bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 200 ")) && Client.Received.EndsWith(TEXT("\r\n\r\nok")));
			if (bCapture)
			{
				TestTrue(Case.CaptureName, Client.SaveWireCapture(CaptureDirectory, Case.CaptureName));
			}
		}

		// 3. Incoming comma-list with 17 empty elements rejected with 400 Bad Request
		{
			FString EmptyPrefix;
			for (int32 Index = 0; Index < UE::HttpServer::FieldSyntax::MaxEmptyListElements + 1; ++Index)
			{
				EmptyPrefix += TEXT(", ");
			}
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET /connection-options HTTP/1.1\r\nHost: localhost\r\nConnection: %sclose\r\n\r\n"), *EmptyPrefix);
			if (!TestTrue(TEXT("17 empty comma elements request sends"), Client.Connect(Port) && Client.SendRaw(Request)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); });
			TestTrue(TEXT("17 empty comma elements rejected with 400"), bComplete && Client.Received.StartsWith(TEXT("HTTP/1.1 400 ")));
			if (bCapture)
			{
				TestTrue(TEXT("17 empty comma elements capture saved"), Client.SaveWireCapture(CaptureDirectory, TEXT("connection-options-empty-list-17-400")));
			}
		}
	});

	It("observes HTTP request routing, response metadata and pipelined response order", [this]()
	{
		FHttpServerListenerTestFixture Fixture;
		uint32 Port = 0;
		const TSharedPtr<IHttpRouter> Router = Fixture.StartWireListener(Port);
		if (!TestTrue(TEXT("The HTTP router is available"), Router.IsValid()))
		{
			return;
		}

		FString CaptureDirectory;
		const bool bCapture = FParse::Value(FCommandLine::Get(), TEXT("HttpWireCaptureDirectory="), CaptureDirectory);
		const auto Pump = [&Fixture]() { Fixture.Module.Tick(0.001f); };

		// Paired GET and HEAD with Content-Length and Vary
		const FHttpRouteHandle RepresentationRoute = Router->BindRoute(
			FHttpPath(TEXT("/representation")),
			EHttpServerRequestVerbs::VERB_GET | EHttpServerRequestVerbs::VERB_HEAD,
			FHttpRequestHandler::CreateLambda([](const FHttpServerRequest&, const FHttpResultCallback& OnComplete)
			{
				TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("sample-representation-body")), TEXT("text/plain"));
				Response->Headers.Add(TEXT("Vary"), { TEXT("Accept-Encoding, Origin") });
				OnComplete(MoveTemp(Response));
				return true;
			}));
		ON_SCOPE_EXIT { Router->UnbindRoute(RepresentationRoute); };

		{
			FHttpWireTestClient GetClient;
			GetClient.bCaptureWireBytes = bCapture;
			TestTrue(TEXT("Representation GET sends"), GetClient.Connect(Port) && GetClient.SendRaw(TEXT("GET /representation HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
			TestTrue(TEXT("Representation GET completes"), PumpHttpWireUntil(Pump, [&GetClient]() { return GetClient.Receive(); }) && GetClient.Received.StartsWith(TEXT("HTTP/1.1 200 ")) && GetClient.Received.Contains(TEXT("Vary: Accept-Encoding, Origin\r\n")) && GetClient.Received.EndsWith(TEXT("\r\n\r\nsample-representation-body")));
			if (bCapture) { TestTrue(TEXT("Representation GET saved"), GetClient.SaveWireCapture(CaptureDirectory, TEXT("representation-get"))); }

			FHttpWireTestClient HeadClient;
			HeadClient.bCaptureWireBytes = bCapture;
			TestTrue(TEXT("Representation HEAD sends"), HeadClient.Connect(Port) && HeadClient.SendRaw(TEXT("HEAD /representation HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n")));
			TestTrue(TEXT("Representation HEAD completes without body"), PumpHttpWireUntil(Pump, [&HeadClient]() { return HeadClient.Receive(); }) && HeadClient.Received.StartsWith(TEXT("HTTP/1.1 200 ")) && HeadClient.Received.Contains(TEXT("Content-Length: 26\r\n")) && HeadClient.Received.Contains(TEXT("Vary: Accept-Encoding, Origin\r\n")) && HeadClient.Received.EndsWith(TEXT("\r\n\r\n")));
			if (bCapture) { TestTrue(TEXT("Representation HEAD saved"), HeadClient.SaveWireCapture(CaptureDirectory, TEXT("representation-head"))); }
		}

		// Canonical response fields and JSON or text error metadata
		const FHttpRouteHandle ResponseMetadataRoute = Router->BindRoute(
			FHttpPath(TEXT("/response-content-type")),
			EHttpServerRequestVerbs::VERB_GET,
			FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
			{
				if (Request.QueryParams.Contains(TEXT("json_err")))
				{
					OnComplete(FHttpServerResponse::Error(EHttpServerResponseCodes::BadRequest, TEXT("httpserver.test.invalid_input"), TEXT("invalid payload")));
					return true;
				}
				if (Request.QueryParams.Contains(TEXT("text_err")))
				{
					TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("plain text error")), TEXT("text/plain"));
					Response->Code = EHttpServerResponseCodes::Forbidden;
					OnComplete(MoveTemp(Response));
					return true;
				}
				TUniquePtr<FHttpServerResponse> Response = FHttpServerResponse::Create(FString(TEXT("{\"status\":\"ok\"}")), TEXT("application/json"));
				Response->Headers.Add(TEXT("Cache-Control"), { TEXT("no-store") });
				OnComplete(MoveTemp(Response));
				return true;
			}));
		ON_SCOPE_EXIT { Router->UnbindRoute(ResponseMetadataRoute); };

		const struct
		{
			const TCHAR* Path;
			const TCHAR* StatusPrefix;
			const TCHAR* ExpectedHeader;
			const TCHAR* CaptureName;
		} ResponseMetadataCases[] = {
			{ TEXT("/response-content-type"), TEXT("HTTP/1.1 200 "), TEXT("Content-Type: application/json;charset=utf-8\r\n"), TEXT("response-canonical-json") },
			{ TEXT("/response-content-type?json_err=1"), TEXT("HTTP/1.1 400 "), TEXT("Content-Type: application/json;charset=utf-8\r\n"), TEXT("response-error-json") },
			{ TEXT("/response-content-type?text_err=1"), TEXT("HTTP/1.1 403 "), TEXT("Content-Type: text/plain;charset=utf-8\r\n"), TEXT("response-error-text") },
		};
		for (const auto& Case : ResponseMetadataCases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			const FString Request = FString::Printf(TEXT("GET %s HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), Case.Path);
			TestTrue(Case.CaptureName, Client.Connect(Port) && Client.SendRaw(Request));
			TestTrue(Case.CaptureName, PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); }) && Client.Received.StartsWith(Case.StatusPrefix) && Client.Received.Contains(Case.ExpectedHeader) && Client.Received.Contains(TEXT("Content-Length: ")));
			if (bCapture) { TestTrue(Case.CaptureName, Client.SaveWireCapture(CaptureDirectory, Case.CaptureName)); }
		}

		// Method dispatch and OPTIONS and CONNECT controls
		const FHttpRouteHandle MethodRoute = Router->BindRoute(
			FHttpPath(TEXT("/request-methods")),
			EHttpServerRequestVerbs::VERB_POST | EHttpServerRequestVerbs::VERB_PUT | EHttpServerRequestVerbs::VERB_DELETE | EHttpServerRequestVerbs::VERB_TRACE | EHttpServerRequestVerbs::VERB_OPTIONS,
			FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
			{
				if (Request.Verb == EHttpServerRequestVerbs::VERB_OPTIONS)
				{
					TUniquePtr<FHttpServerResponse> Response = MakeUnique<FHttpServerResponse>();
					Response->Code = EHttpServerResponseCodes::Ok;
					Response->Headers.Add(TEXT("Allow"), { TEXT("POST, PUT, DELETE, TRACE, OPTIONS") });
					OnComplete(MoveTemp(Response));
					return true;
				}
				if (Request.Verb == EHttpServerRequestVerbs::VERB_TRACE)
				{
					OnComplete(FHttpServerResponse::Create(FString(TEXT("TRACE /request-methods HTTP/1.1\r\nHost: localhost\r\n")), TEXT("message/http")));
					return true;
				}
				const FUTF8ToTCHAR BodyText(reinterpret_cast<const ANSICHAR*>(Request.Body.GetData()), Request.Body.Num());
				OnComplete(FHttpServerResponse::Create(FString::Printf(TEXT("verb=%u body=%s"), static_cast<uint32>(Request.Verb), *FString::ConstructFromPtrSize(BodyText.Get(), BodyText.Length())), TEXT("text/plain")));
				return true;
			}));
		ON_SCOPE_EXIT { Router->UnbindRoute(MethodRoute); };

		const struct
		{
			const TCHAR* CaptureName;
			const TCHAR* Request;
			const TCHAR* StatusPrefix;
		} MethodCases[] = {
			{ TEXT("method-post"), TEXT("POST /request-methods HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\nConnection: close\r\n\r\npost"), TEXT("HTTP/1.1 200 ") },
			{ TEXT("method-put"), TEXT("PUT /request-methods HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\nConnection: close\r\n\r\nput"), TEXT("HTTP/1.1 200 ") },
			{ TEXT("method-delete"), TEXT("DELETE /request-methods HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("HTTP/1.1 200 ") },
			{ TEXT("method-trace"), TEXT("TRACE /request-methods HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("HTTP/1.1 200 ") },
			{ TEXT("method-options-path"), TEXT("OPTIONS /request-methods HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("HTTP/1.1 200 ") },
			{ TEXT("method-options-asterisk"), TEXT("OPTIONS * HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"), TEXT("HTTP/1.1 404 ") },
			{ TEXT("method-connect-rejected"), TEXT("CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\nConnection: close\r\n\r\n"), TEXT("HTTP/1.1 404 ") },
		};
		for (const auto& Case : MethodCases)
		{
			FHttpWireTestClient Client;
			Client.bCaptureWireBytes = bCapture;
			TestTrue(Case.CaptureName, Client.Connect(Port) && Client.SendRaw(Case.Request));
			TestTrue(Case.CaptureName, PumpHttpWireUntil(Pump, [&Client]() { return Client.Receive(); }) && Client.Received.StartsWith(Case.StatusPrefix));
			if (bCapture) { TestTrue(Case.CaptureName, Client.SaveWireCapture(CaptureDirectory, Case.CaptureName)); }
		}

		// Authority selection and mismatched transport rejection
		AddExpectedErrorPlain(TEXT("errors.com.epicgames.httpserver.misdirected_request"), EAutomationExpectedErrorFlags::Contains, 1);
		const FDelegateHandle Preprocessor = Router->RegisterRequestPreprocessor(FHttpRequestHandler::CreateLambda([](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
		{
			if (!Request.FullPath.GetPath().StartsWith(TEXT("/request-authority")))
			{
				return false;
			}
			const TArray<FString>* HostValues = Request.Headers.Find(TEXT("host"));
			const FString ObservedHost = HostValues && !HostValues->IsEmpty() ? (*HostValues)[0] : FString();
			OnComplete(FHttpServerResponse::Create(FString::Printf(TEXT("host=%s path=%s"), *ObservedHost, *Request.FullPath.GetPath()), TEXT("text/plain")));
			return true;
		}));
		ON_SCOPE_EXIT { Router->UnregisterRequestPreprocessor(Preprocessor); };

		{
			FHttpWireTestClient AbsClient;
			AbsClient.bCaptureWireBytes = bCapture;
			TestTrue(TEXT("Request authority absolute-form sends"), AbsClient.Connect(Port) && AbsClient.SendRaw(TEXT("GET http://authority.example:8080/request-authority HTTP/1.1\r\nHost: ignored.example\r\nConnection: close\r\n\r\n")));
			TestTrue(TEXT("Request authority absolute-form replaces Host with authority"), PumpHttpWireUntil(Pump, [&AbsClient]() { return AbsClient.Receive(); }) && AbsClient.Received.StartsWith(TEXT("HTTP/1.1 200 ")) && AbsClient.Received.EndsWith(TEXT("\r\n\r\nhost=authority.example:8080 path=/request-authority")));
			if (bCapture) { TestTrue(TEXT("Request authority absolute-form saved"), AbsClient.SaveWireCapture(CaptureDirectory, TEXT("request-authority-absolute-form"))); }

			FHttpWireTestClient MisdirectedClient;
			MisdirectedClient.bCaptureWireBytes = bCapture;
			TestTrue(TEXT("Mismatched scheme sends"), MisdirectedClient.Connect(Port) && MisdirectedClient.SendRaw(TEXT("GET https://authority.example/request-authority HTTP/1.1\r\nHost: authority.example\r\nConnection: close\r\n\r\n")));
			TestTrue(TEXT("Mismatched scheme returns 421"), PumpHttpWireUntil(Pump, [&MisdirectedClient]() { return MisdirectedClient.Receive(); }) && MisdirectedClient.Received.StartsWith(TEXT("HTTP/1.1 421 ")));
			if (bCapture) { TestTrue(TEXT("Mismatched 421 saved"), MisdirectedClient.SaveWireCapture(CaptureDirectory, TEXT("request-authority-mismatched-scheme-421"))); }
		}

		// FDateTime maps two-digit years to the 1900s and cannot represent leap seconds.
		{
			const struct
			{
				const TCHAR* Name;
				const TCHAR* Format;
				const TCHAR* Input;
				int32 RfcExpectedYear;
				int32 ExpectedParsedYear;
			} DateProbes[] = {
				{ TEXT("imf_fixdate_1994"), TEXT("IMF-fixdate"), TEXT("Sun, 06 Nov 1994 08:49:37 GMT"), 1994, 1994 },
				{ TEXT("imf_fixdate_2026"), TEXT("IMF-fixdate"), TEXT("Sun, 13 Dec 2026 12:00:00 GMT"), 2026, 2026 },
				{ TEXT("rfc850_1994"), TEXT("RFC-850"), TEXT("Sunday, 06-Nov-94 08:49:37 GMT"), 1994, 1994 },
				{ TEXT("rfc850_2026_window"), TEXT("RFC-850"), TEXT("Sunday, 13-Dec-26 12:00:00 GMT"), 2026, 1926 },
				{ TEXT("rfc850_1970_boundary"), TEXT("RFC-850"), TEXT("Thursday, 01-Jan-70 00:00:00 GMT"), 1970, 1970 },
				{ TEXT("asctime_single_digit_day"), TEXT("asctime"), TEXT("Sun Nov  6 08:49:37 1994"), 1994, 1994 },
				{ TEXT("asctime_two_digit_day"), TEXT("asctime"), TEXT("Wed Nov 16 08:49:37 1994"), 1994, 1994 },
				{ TEXT("imf_leap_second"), TEXT("IMF-fixdate-leap"), TEXT("Thu, 31 Dec 1998 23:59:60 GMT"), 1998, 0 },
			};
			FString Json = TEXT("{\n  \"probe\": \"FDateTime::ParseHttpDate\",\n  \"rfc_reference\": \"RFC 9110 Section 5.6.7\",\n  \"cases\": [\n");
			for (int32 Index = 0; Index < UE_ARRAY_COUNT(DateProbes); ++Index)
			{
				const auto& Probe = DateProbes[Index];
				FDateTime Parsed;
				const bool bParsed = FDateTime::ParseHttpDate(Probe.Input, Parsed);
				TestEqual(Probe.Name, bParsed ? Parsed.GetYear() : 0, Probe.ExpectedParsedYear);
				const bool bMatchesRfcYear = bParsed && Parsed.GetYear() == Probe.RfcExpectedYear;
				const FString ParsedIso = bParsed ? Parsed.ToIso8601() : TEXT("");
				Json += FString::Printf(
					TEXT("    {\"name\":\"%s\",\"format\":\"%s\",\"input\":\"%s\",\"parsed\":%s,\"parsed_year\":%d,\"parsed_iso8601\":\"%s\",\"rfc_expected_year\":%d,\"matches_rfc9110_year\":%s}%s\n"),
					Probe.Name,
					Probe.Format,
					Probe.Input,
					bParsed ? TEXT("true") : TEXT("false"),
					bParsed ? Parsed.GetYear() : 0,
					*ParsedIso,
					Probe.RfcExpectedYear,
					bMatchesRfcYear ? TEXT("true") : TEXT("false"),
					(Index + 1 < UE_ARRAY_COUNT(DateProbes)) ? TEXT(",") : TEXT(""));
			}
			Json += TEXT("  ]\n}\n");
			if (bCapture)
			{
				TestTrue(TEXT("HTTP date probe JSON saved"), FFileHelper::SaveStringToFile(Json, *FPaths::Combine(CaptureDirectory, TEXT("http-date-probe.json")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
			}
		}

		// Compare pipelined callbacks with interim and final response order on the wire
		{
			TArray<FString> TraceEvents;
			int32 Sequence = 0;
			const FHttpRouteHandle PipelinedResponseRoute = Router->BindRoute(
				FHttpPath(TEXT("/pipelined-responses")),
				EHttpServerRequestVerbs::VERB_GET,
				FHttpRequestHandler::CreateLambda([&TraceEvents, &Sequence](const FHttpServerRequest& Request, const FHttpResultCallback& OnComplete)
				{
					const FString ReqId = Request.QueryParams.FindRef(TEXT("id"));
					TraceEvents.Add(FString::Printf(TEXT("{\"seq\":%d,\"event\":\"dispatch\",\"id\":\"%s\"}"), ++Sequence, *ReqId));
					if (ReqId == TEXT("1"))
					{
						TUniquePtr<FHttpServerResponse> Interim = MakeUnique<FHttpServerResponse>();
						Interim->Code = static_cast<EHttpServerResponseCodes>(103);
						Interim->Headers.Add(TEXT("Link"), { TEXT("</style.css>; rel=preload; as=style") });
						TraceEvents.Add(FString::Printf(TEXT("{\"seq\":%d,\"event\":\"callback_interim\",\"id\":\"%s\",\"status\":103}"), ++Sequence, *ReqId));
						OnComplete(MoveTemp(Interim));

						TUniquePtr<FHttpServerResponse> Final = FHttpServerResponse::Create(FString(TEXT("first-final")), TEXT("text/plain"));
						TraceEvents.Add(FString::Printf(TEXT("{\"seq\":%d,\"event\":\"callback_final\",\"id\":\"%s\",\"status\":200}"), ++Sequence, *ReqId));
						OnComplete(MoveTemp(Final));
					}
					else
					{
						TUniquePtr<FHttpServerResponse> Final = FHttpServerResponse::Create(FString(TEXT("second-final")), TEXT("text/plain"));
						TraceEvents.Add(FString::Printf(TEXT("{\"seq\":%d,\"event\":\"callback_final\",\"id\":\"%s\",\"status\":200}"), ++Sequence, *ReqId));
						OnComplete(MoveTemp(Final));
					}
					return true;
				}));
			ON_SCOPE_EXIT { Router->UnbindRoute(PipelinedResponseRoute); };

			FHttpWireTestClient PipeClient;
			PipeClient.bCaptureWireBytes = bCapture;
			const FString PipelinedRequests =
				TEXT("GET /pipelined-responses?id=1 HTTP/1.1\r\nHost: localhost\r\n\r\n")
				TEXT("GET /pipelined-responses?id=2 HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
			if (!TestTrue(TEXT("Pipelined requests send"), PipeClient.Connect(Port) && PipeClient.SendRaw(PipelinedRequests)))
			{
				return;
			}
			const bool bComplete = PumpHttpWireUntil(Pump, [&PipeClient]() { return PipeClient.Receive(); });
			const int32 Pos103 = PipeClient.Received.Find(TEXT("HTTP/1.1 103 "));
			const int32 PosFirst = PipeClient.Received.Find(TEXT("first-final"));
			const int32 PosSecond = PipeClient.Received.Find(TEXT("second-final"));
			const int32 FirstStatus = PipeClient.Received.Find(TEXT("HTTP/1.1 200 "));
			const int32 SecondStatus = PipeClient.Received.Find(TEXT("HTTP/1.1 200 "), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
			TestTrue(TEXT("Pipelined interim and final responses arrive in order"), bComplete && Pos103 != INDEX_NONE && Pos103 < FirstStatus && FirstStatus < PosFirst && PosFirst < SecondStatus && SecondStatus < PosSecond);
			if (bCapture)
			{
				TestTrue(TEXT("Pipelined response wire capture saved"), PipeClient.SaveWireCapture(CaptureDirectory, TEXT("pipelined-interim-final")));
				FString TraceJson = TEXT("{\n  \"capture\": \"pipelined-interim-final\",\n  \"wire_offsets\": {");
				TraceJson += FString::Printf(TEXT("\"status_103\":%d,\"first_final_body\":%d,\"second_final_body\":%d},\n"), Pos103, PosFirst, PosSecond);
				TraceJson += TEXT("  \"events\": [\n");
				for (int32 Index = 0; Index < TraceEvents.Num(); ++Index)
				{
					TraceJson += FString::Printf(TEXT("    %s%s\n"), *TraceEvents[Index], (Index + 1 < TraceEvents.Num()) ? TEXT(",") : TEXT(""));
				}
				TraceJson += TEXT("  ]\n}\n");
				TestTrue(TEXT("Pipelined response callback order JSON saved"), FFileHelper::SaveStringToFile(TraceJson, *FPaths::Combine(CaptureDirectory, TEXT("pipelined-response-callback-order.json")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
			}
		}
	});
}

#endif
