// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/PlatformProcess.h"
#include "HAL/UnrealMemory.h"
#include "Misc/EngineVersion.h"
#include "Misc/StringOutputDevice.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingIntegration.h"
#include "Online/Trace/TracingModuleAccess.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingResource.h"
#include "Online/Trace/TracingSchema.h"
#include "Online/Trace/TracingStats.h"
#include "Online/Trace/TracingVisibility.h"
#include "SpanPoolTestUtils.h"
#include "SpanTestUtils.h"
#include "LogTestUtils.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

// The integration API and the Resource: the fallback, the one SetTracingResource, the refused host keys, the caps,
// RegisterTracingSchema, and the calls when nothing is installed.

namespace UE::Online::Trace
{

/** Sets a hand-built entry in a Resource, as only the module may: instrumented and project code cannot. */
struct FTracingResourceTestAccess
{
	static void SetEntry(FTracingResource& Resource, FTracingResource::FEntry&& Entry)
	{
		Resource.Set(MoveTemp(Entry));
	}
};

namespace
{
	/** Whether code outside the module can set a hand-built entry. */
	template <typename ResourceType>
	constexpr bool CanSetEntry = requires(ResourceType& Resource, FTracingResource::FEntry&& Entry) { Resource.Set(MoveTemp(Entry)); };
	static_assert(!CanSetEntry<FTracingResource>, "Only the module sets a hand-built entry: a project sets a value through its declared key.");

	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectVersion, "service.version", None, Identifier, 8);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectEnvironment, "deployment.environment.name", None, Enumerated, 16);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectHostName, "host.name", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectHostId, "host.id", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectDeviceId, "device.id", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectHostIp, "host.ip", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectDeviceModel, "device.model.identifier", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectDeviceManufacturer, "device.manufacturer", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectDeviceModelName, "device.model.name", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectSecret, "app.secret", Sensitive, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectPlayer, "app.player", Pii, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectRegion, "app.region", None, Enumerated, 16);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectRegionWider, "app.region", None, Identifier, 64);
	// Named as OnlineTracing's own keys, but not those keys: a case variant, or another class, shape or cap.
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CaseVariantSdkName, "Telemetry.Sdk.Name", Sensitive, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(CaseVariantServiceName, "Service.Name", None, Identifier, 128);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(PiiServiceName, "service.name", Pii, FreeText, 256);

	/** OnlineTracing's own Resource keys, listed by hand. */
	const FAnsiStringView OwnKeyNames[] = { ANSITEXTVIEW("service.name"), ANSITEXTVIEW("service.instance.id"), ANSITEXTVIEW("telemetry.sdk.name"),
		ANSITEXTVIEW("telemetry.sdk.language"), ANSITEXTVIEW("telemetry.sdk.version") };

	/** Whether Text holds Needle anywhere in an entry's name or value of Resource. */
	bool HoldsText(const FTracingResource& Resource, const FString& Needle)
	{
		for (const FTracingResource::FEntry& Entry : Resource.GetEntries())
		{
			if (Entry.Value.Contains(Needle, ESearchCase::CaseSensitive) || FString(Entry.Name).Contains(Needle, ESearchCase::CaseSensitive))
			{
				return true;
			}
		}
		return false;
	}

	/** Whether Text is 32 lowercase hex digits. */
	bool IsInstanceId(const FString& Text)
	{
		if (Text.Len() != 32)
		{
			return false;
		}
		for (const TCHAR Char : Text)
		{
			if (!((Char >= TEXT('0') && Char <= TEXT('9')) || (Char >= TEXT('a') && Char <= TEXT('f'))))
			{
				return false;
			}
		}
		return true;
	}

	FString RequireValue(const FTracingResource& Resource, const FAnsiStringView Name)
	{
		const FString* const Value = Resource.Find(Name);
		REQUIRE(Value != nullptr);
		return *Value;
	}
}

TEST_CASE("Resource - an entry keeps its own copy of its name", "[OnlineTracing][Resource]")
{
	ANSICHAR Name[] = "app.unloaded";
	FTracingResource Resource;
	{
		FTracingResource::FEntry Entry;
		Entry.Name = FAnsiStringView(Name);
		Entry.Value = TEXT("kept");
		FTracingResourceTestAccess::SetEntry(Resource, MoveTemp(Entry));
	}
	const FTracingResource Copy = Resource;
	// As when the module that declared the key unloads.
	FMemory::Memset(Name, 'x', sizeof(Name) - 1);
	CHECK(RequireValue(Resource, "app.unloaded") == TEXT("kept"));
	CHECK(RequireValue(Copy, "app.unloaded") == TEXT("kept"));
	CHECK(Resource.Find(FAnsiStringView(Name)) == nullptr);
}

TEST_CASE("Resource - the install publishes the fallback: the project and target, the sdk keys and a fresh instance id per process", "[OnlineTracing][Resource][Install]")
{
	FString FirstInstance;
	for (int32 Run = 0; Run < 2; ++Run)
	{
		CAPTURE(Run);
		TestUtils::FScopedTracingInstall Install;
		Install.StartupWithTestScope();
		const FTracingResource* const Resource = FTracingProviderTestAccess::GetEffectiveResource(Install.GetInstalledProvider());
		REQUIRE(Resource != nullptr);
		CHECK(RequireValue(*Resource, ANSITEXTVIEW("service.name")) == TEXT("TracingTestProject-Game"));
		CHECK(RequireValue(*Resource, ANSITEXTVIEW("telemetry.sdk.name")) == TEXT("unreal.onlinetracing"));
		CHECK(RequireValue(*Resource, ANSITEXTVIEW("telemetry.sdk.language")) == TEXT("cpp"));
		CHECK(RequireValue(*Resource, ANSITEXTVIEW("telemetry.sdk.version")) == TEXT("5.99.0-123456"));
		const FString Instance = RequireValue(*Resource, ANSITEXTVIEW("service.instance.id"));
		CHECK(IsInstanceId(Instance));
		CHECK(Instance != FirstInstance);
		FirstInstance = Instance;
		CHECK(Resource->GetEntries().Num() == 5);
	}
}

TEST_CASE("Resource - an entry holds its own copy of the key it was given, so a key gone before SetTracingResource still applies", "[OnlineTracing][Resource]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingResource Project;
	TUniquePtr<TAttributeKey<EAttributeType::String>> Given = MakeUnique<TAttributeKey<EAttributeType::String>>(ProjectEnvironment);
	Project.Set(*Given, TEXT("staging"));
	REQUIRE(Project.GetEntries().Num() == 1);
	REQUIRE(Project.GetEntries()[0].DeclaredKey.IsSet());
	REQUIRE(static_cast<const void*>(&*Project.GetEntries()[0].DeclaredKey) != static_cast<const void*>(Given.Get()));
	Given.Reset();
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Install.GetInstalledProvider());
	REQUIRE(Effective != nullptr);
	const FString* const Found = Effective->Find(ANSITEXTVIEW("deployment.environment.name"));
	REQUIRE(Found != nullptr);
	CHECK(*Found == TEXT("staging"));
}

TEST_CASE("Resource - SetTracingResource merges over service.name once, keeps the sdk and instance keys, cuts to caps; a second is refused", "[OnlineTracing][Resource][Integration]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	REQUIRE(FTracingProviderTestAccess::GetEffectiveResource(Provider) != nullptr);
	const FString Instance = RequireValue(*FTracingProviderTestAccess::GetEffectiveResource(Provider), ANSITEXTVIEW("service.instance.id"));
	FTracingResource Project;
	Project.Set(ResourceAttributes::ServiceName, TEXT("MyGame"));
	Project.Set(ResourceAttributes::TelemetrySdkName, TEXT("someone.else"));
	Project.Set(ResourceAttributes::ServiceInstanceId, TEXT("0123456789abcdef0123456789abcdef"));
	Project.Set(ProjectVersion, TEXT("1.2.3-longer-than-eight"));
	Project.Set(ProjectEnvironment, TEXT("live"));
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Resource = FTracingProviderTestAccess::GetEffectiveResource(Provider);
	REQUIRE(Resource != nullptr);
	CHECK(RequireValue(*Resource, ANSITEXTVIEW("service.name")) == TEXT("MyGame"));
	CHECK(RequireValue(*Resource, ANSITEXTVIEW("telemetry.sdk.name")) == TEXT("unreal.onlinetracing"));
	CHECK(RequireValue(*Resource, ANSITEXTVIEW("service.instance.id")) == Instance);
	CHECK(RequireValue(*Resource, ANSITEXTVIEW("service.version")) == TEXT("1.2.3-lo"));
	CHECK(RequireValue(*Resource, ANSITEXTVIEW("deployment.environment.name")) == TEXT("live"));
	CHECK(Warnings.GetLines().IsEmpty());

	FTracingResource Again;
	Again.Set(ResourceAttributes::ServiceName, TEXT("Other"));
	CHECK_FALSE(Install.Installer.SetTracingResource(Again));
	CHECK(RequireValue(*FTracingProviderTestAccess::GetEffectiveResource(Provider), ANSITEXTVIEW("service.name")) == TEXT("MyGame"));
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Integration][resource_already_set] Call=[SetTracingResource]")) == 1);
}

TEST_CASE("Resource - off a dedicated server every host. key and every device. key but the model keys is refused with one line each; a server keeps them", "[OnlineTracing][Resource][Integration]")
{
	for (const bool bServer : { false, true })
	{
		CAPTURE(bServer);
		TestUtils::FScopedWarningCapture Warnings;
		TestUtils::FScopedTracingInstall Install;
		Install.Host.ResourceFallback.bDedicatedServer = bServer;
		Install.StartupWithTestScope();
		FTracingResource Project;
		Project.Set(ProjectHostName, TEXT("box-1"));
		Project.Set(ProjectHostId, TEXT("id-1"));
		Project.Set(ProjectDeviceId, TEXT("device-1"));
		Project.Set(ProjectHostIp, TEXT("10.0.0.1"));
		Project.Set(ProjectDeviceModel, TEXT("model-1"));
		Project.Set(ProjectDeviceManufacturer, TEXT("maker-1"));
		Project.Set(ProjectDeviceModelName, TEXT("name-1"));
		Project.Set(ProjectEnvironment, TEXT("live"));
		CHECK(Install.Installer.SetTracingResource(Project));
		const FTracingResource* const Published = FTracingProviderTestAccess::GetEffectiveResource(Install.GetInstalledProvider());
		REQUIRE(Published != nullptr);
		const FTracingResource& Resource = *Published;
		CHECK((Resource.Find(ANSITEXTVIEW("host.name")) != nullptr) == bServer);
		CHECK((Resource.Find(ANSITEXTVIEW("host.id")) != nullptr) == bServer);
		CHECK((Resource.Find(ANSITEXTVIEW("device.id")) != nullptr) == bServer);
		CHECK((Resource.Find(ANSITEXTVIEW("host.ip")) != nullptr) == bServer);
		// The project supplies the device's model keys on every target.
		CHECK(Resource.Find(ANSITEXTVIEW("device.model.identifier")) != nullptr);
		CHECK(Resource.Find(ANSITEXTVIEW("device.manufacturer")) != nullptr);
		CHECK(Resource.Find(ANSITEXTVIEW("device.model.name")) != nullptr);
		CHECK(Resource.Find(ANSITEXTVIEW("deployment.environment.name")) != nullptr);
		CHECK(Warnings.GetLines().Num() == (bServer ? 0 : 4));
		CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_host_key_off_server] Key=[host.name]")) == (bServer ? 0 : 1));
		CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_host_key_off_server] Key=[device.id]")) == (bServer ? 0 : 1));
		CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_host_key_off_server] Key=[host.ip]")) == (bServer ? 0 : 1));
		CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_host_key_off_server] Key=[device.model")) == 0);
	}
}

TEST_CASE("Resource - a hand-built entry takes its class from its declared key, and one with no declared key is refused with one line", "[OnlineTracing][Resource][Integration]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingResource Project;
	// Names a Sensitive key but claims class None: the declared key decides.
	FTracingResource::FEntry Disguised;
	Disguised.Name = ProjectSecret.GetName();
	Disguised.Sensitivity = EAttributeSensitivity::None;
	Disguised.Shape = ProjectSecret.GetShape();
	Disguised.MaxBytes = ProjectSecret.GetMaxBytes();
	Disguised.Value = TEXT("disguised-secret");
	Disguised.DeclaredKey.Emplace(ProjectSecret);
	FTracingResourceTestAccess::SetEntry(Project, MoveTemp(Disguised));
	FTracingResource::FEntry Undeclared;
	Undeclared.Name = ANSITEXTVIEW("app.undeclared");
	Undeclared.Sensitivity = EAttributeSensitivity::None;
	Undeclared.Value = TEXT("undeclared-value");
	FTracingResourceTestAccess::SetEntry(Project, MoveTemp(Undeclared));
	Project.Set(ProjectEnvironment, TEXT("live"));
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Install.GetInstalledProvider());
	REQUIRE(Effective != nullptr);
	CHECK_FALSE(HoldsText(*Effective, TEXT("disguised-secret")));
	CHECK_FALSE(HoldsText(*Effective, TEXT("undeclared-value")));
	CHECK(Effective->Find(ANSITEXTVIEW("deployment.environment.name")) != nullptr);
	CHECK(Warnings.GetLines().Num() == 2);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_sensitive] Key=[app.secret]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_undeclared] Key=[app.undeclared]")) == 1);
}
TEST_CASE("Integration - RegisterTracingSchema publishes once and a second is refused with one line; the status text reports it", "[OnlineTracing][Integration][Redaction]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	CHECK_FALSE(Provider.IsSchemaReady());
	FTracingSchema Schema;
	Schema.SchemaUrl = TEXT("https://schemas.example.invalid/onlinetracing/2.0.0");
	CHECK(Install.Installer.RegisterTracingSchema(Schema));
	CHECK(Provider.IsSchemaReady());
	CHECK(Provider.GetSchemaUrl() == Schema.SchemaUrl);
	CHECK_FALSE(Install.Installer.RegisterTracingSchema(FTracingSchema()));
	CHECK(Warnings.CountLinesWith(TEXT("[Integration][schema_already_registered] Call=[RegisterTracingSchema]")) == 1);
	CHECK(Warnings.GetLines().Num() == 1);
#if !UE_BUILD_SHIPPING
	FStringOutputDevice Out;
	Install.Installer.WriteStatus(Out);
	CHECK(FString(Out).Contains(TEXT("Schema=[https://schemas.example.invalid/onlinetracing/2.0.0], SchemaReady=[true], Overrides=[0]")));
#endif
}

TEST_CASE("Integration - off the game thread each installer call returns false with one line and changes nothing", "[OnlineTracing][Integration][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	TestUtils::FScopedWarningCapture Warnings;
	FTracingProvider& Provider = Install.GetInstalledProvider();
	bool bResourceSet = true;
	bool bSchemaRegistered = true;
	bool bNetModeSet = true;
	TestUtils::FJoinedThread Worker([&Install, &bResourceSet, &bSchemaRegistered, &bNetModeSet]()
	{
		FTracingResource Project;
		Project.Set(ResourceAttributes::ServiceName, TEXT("FromWorker"));
		bResourceSet = Install.Installer.SetTracingResource(Project);
		bSchemaRegistered = Install.Installer.RegisterTracingSchema(FTracingSchema());
		bNetModeSet = Install.Installer.SetPlayInEditorNetMode(0, ANSITEXTVIEW("Client"));
	});
	Worker.Join();
	CHECK_FALSE(bResourceSet);
	CHECK_FALSE(bSchemaRegistered);
	CHECK_FALSE(bNetModeSet);
	CHECK(RequireValue(*FTracingProviderTestAccess::GetEffectiveResource(Provider), ANSITEXTVIEW("service.name")) == TEXT("TracingTestProject-Game"));
	CHECK_FALSE(Provider.IsSchemaReady());
	FTracingNetModeName NetMode;
	CHECK_FALSE(Provider.FindPlayInEditorNetMode(0, NetMode));
	CHECK(Warnings.GetLines().Num() == 3);
	CHECK(Warnings.CountLinesWith(TEXT("[Integration][call_off_game_thread]")) == 3);
	// On the game thread the same calls still work.
	FTracingResource Project;
	Project.Set(ResourceAttributes::ServiceName, TEXT("FromGame"));
	CHECK(Install.Installer.SetTracingResource(Project));
}

TEST_CASE("Integration - off the game thread each integration function returns false with one Warning before it looks for the module", "[OnlineTracing][Integration][Threads]")
{
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	// The test binary loads no OnlineTracing module: on the game thread each call logs that, at Log, and off it the
	// thread is checked first, so the call never reaches the module object.
	TestUtils::FScopedWarningCapture Warnings;
	bool bResourceSet = true;
	bool bSchemaRegistered = true;
	bool bNetModeSet = false;
	int32 NumWorkerLookups = -1;
	TestUtils::FJoinedThread Worker([&bResourceSet, &bSchemaRegistered, &bNetModeSet, &NumWorkerLookups]()
	{
		const int32 NumLookupsBefore = GetNumModuleTracingInstallerLookupsOnThisThread();
		FTracingResource Project;
		Project.Set(ResourceAttributes::ServiceName, TEXT("FromWorker"));
		bResourceSet = SetTracingResource(Project);
		bSchemaRegistered = RegisterTracingSchema(FTracingSchema());
#if WITH_EDITOR
		bNetModeSet = SetPlayInEditorNetMode(0, ANSITEXTVIEW("Client"));
#endif
		NumWorkerLookups = GetNumModuleTracingInstallerLookupsOnThisThread() - NumLookupsBefore;
	});
	Worker.Join();
	CHECK_FALSE(bResourceSet);
	CHECK_FALSE(bSchemaRegistered);
	CHECK_FALSE(bNetModeSet);
	// The worker never looked the module up.
	CHECK(NumWorkerLookups == 0);
	const int32 NumCalls = WITH_EDITOR ? 3 : 2;
	CHECK(Warnings.GetLines().Num() == NumCalls);
	CHECK(Warnings.CountLinesWith(TEXT("[Integration][call_off_game_thread]")) == NumCalls);
	CHECK(Warnings.CountLinesWith(TEXT("[Integration][call_off_game_thread] Call=[SetTracingResource]")) == 1);
	// On the game thread the same call looks it up once, so the count above can see a lookup.
	const int32 NumLookupsBefore = GetNumModuleTracingInstallerLookupsOnThisThread();
	CHECK_FALSE(RegisterTracingSchema(FTracingSchema()));
	CHECK(GetNumModuleTracingInstallerLookupsOnThisThread() - NumLookupsBefore == 1);
}

TEST_CASE("Integration - with no provider installed each call returns false with a Log line and no Warning", "[OnlineTracing][Integration]")
{
	TestUtils::FScopedLogVerbosity Level(LogOnlineTracing, ELogVerbosity::Log);
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedLogLines NotLoaded(TEXT("[Integration][module_not_loaded]"));
	TestUtils::FScopedLogLines NoProvider(TEXT("[Integration][no_provider]"));
	FTracingResource Project;
	Project.Set(ResourceAttributes::ServiceName, TEXT("MyGame"));
	// The module is not loaded in the test target: the free functions find no installer.
	CHECK_FALSE(SetTracingResource(Project));
	CHECK_FALSE(RegisterTracingSchema(FTracingSchema()));
	{
		// A disabled boot installs no provider.
		TestUtils::FScopedTracingInstall Install;
		Install.Host.BootConfig.bEnabled = false;
		Install.Startup();
		CHECK_FALSE(Install.Installer.SetTracingResource(Project));
		CHECK_FALSE(Install.Installer.RegisterTracingSchema(FTracingSchema()));
	}
	{
		// After shutdown nothing changes either.
		TestUtils::FScopedTracingInstall Install;
		Install.StartupWithTestScope();
		Install.Installer.Shutdown();
		CHECK_FALSE(Install.Installer.SetTracingResource(Project));
		CHECK_FALSE(Install.Installer.RegisterTracingSchema(FTracingSchema()));
		CHECK_FALSE(Install.GetInstalledProvider().IsSchemaReady());
	}
	CHECK(Warnings.GetLines().IsEmpty());
	// One Log line per call, naming it, in the order of the calls.
	const TArray<FString> NotLoadedLines = NotLoaded.CopyLines();
	REQUIRE(NotLoadedLines.Num() == 2);
	CHECK(NotLoadedLines[0].Contains(TEXT("Call=[SetTracingResource]")));
	CHECK(NotLoadedLines[1].Contains(TEXT("Call=[RegisterTracingSchema]")));
	const TArray<FString> NoProviderLines = NoProvider.CopyLines();
	REQUIRE(NoProviderLines.Num() == 4);
	for (int32 Index = 0; Index < NoProviderLines.Num(); ++Index)
	{
		CAPTURE(Index);
		CHECK(NoProviderLines[Index].Contains(Index % 2 == 0 ? TEXT("Call=[SetTracingResource]") : TEXT("Call=[RegisterTracingSchema]")));
	}
}

TEST_CASE("Resource - the process host's sdk version is the engine version with its changelist, and names no branch", "[OnlineTracing][Resource][Install]")
{
	const FTracingProcessHost ProcessHost;
	const FString Version = ProcessHost.ReadResourceFallback().EngineVersion;
	CHECK(Version == FEngineVersion::Current().ToString(EVersionComponent::Changelist));
}

TEST_CASE("Resource - a Sensitive key set by the project never appears in what a sink can read", "[OnlineTracing][Resource][Redaction]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	TestUtils::FScopedWarningCapture Warnings;
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingResource Project;
	Project.Set(ProjectSecret, TEXT("hunter2-secret-value"));
	Project.Set(ProjectEnvironment, TEXT("live"));
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Provider);
	REQUIRE(Effective != nullptr);
	CHECK(Effective->Find(ANSITEXTVIEW("app.secret")) == nullptr);
	CHECK_FALSE(HoldsText(*Effective, TEXT("hunter2")));
	CHECK(Effective->Find(ANSITEXTVIEW("deployment.environment.name")) != nullptr);
	for (const bool bSchema : { false, true })
	{
		if (bSchema)
		{
			REQUIRE(Install.Installer.RegisterTracingSchema(FTracingSchema()));
		}
		for (const ETracingSink Sink : { ETracingSink::Log, ETracingSink::Otlp })
		{
			CAPTURE(bSchema, static_cast<int32>(Sink));
			const FTracingResource* const ForSink = Provider.GetResource(Sink);
			REQUIRE(ForSink != nullptr);
			CHECK(ForSink->Find(ANSITEXTVIEW("app.secret")) == nullptr);
			CHECK_FALSE(HoldsText(*ForSink, TEXT("hunter2")));
			CHECK((ForSink->Find(ANSITEXTVIEW("deployment.environment.name")) != nullptr) == bSchema);
		}
	}
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_sensitive] Key=[app.secret]")) == 1);
}

TEST_CASE("Resource - a case variant of an own key is refused and changes nothing", "[OnlineTracing][Resource][Redaction]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	TestUtils::FScopedWarningCapture Warnings;
	FTracingProvider& Provider = Install.GetInstalledProvider();
	FTracingResource Project;
	Project.Set(CaseVariantSdkName, TEXT("project-sdk"));
	Project.Set(CaseVariantServiceName, TEXT("ProjectCase"));
	Project.Set(PiiServiceName, TEXT("player@example.invalid"));
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Provider);
	REQUIRE(Effective != nullptr);
	CHECK(RequireValue(*Effective, ANSITEXTVIEW("telemetry.sdk.name")) == TEXT("unreal.onlinetracing"));
	CHECK(RequireValue(*Effective, ANSITEXTVIEW("service.name")) == TEXT("TracingTestProject-Game"));
	CHECK(Effective->Find(ANSITEXTVIEW("Telemetry.Sdk.Name")) == nullptr);
	CHECK(Effective->Find(ANSITEXTVIEW("Service.Name")) == nullptr);
	CHECK(Effective->GetEntries().Num() == 5);
	for (const FTracingResource::FEntry& Entry : Effective->GetEntries())
	{
		CAPTURE(FString(Entry.Name));
		CHECK(Entry.Sensitivity == EAttributeSensitivity::None);
		CHECK_FALSE(Entry.Shape == EAttributeShape::FreeText);
	}
	CHECK(Warnings.GetLines().Num() == 3);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_mimics_own] Key=[Telemetry.Sdk.Name]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_mimics_own] Key=[Service.Name]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_mimics_own] Key=[service.name]")) == 1);
}

TEST_CASE("Resource - a project key redeclared with another shape or cap is refused by the registry and counted", "[OnlineTracing][Resource][Registry]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	TestUtils::FScopedWarningCapture Warnings;
	FTracingProvider& Provider = Install.GetInstalledProvider();
	REQUIRE(Install.Host.GetRegistry().RegisterAttributeKey(ProjectRegion).IsValid());
	FTracingResource Project;
	Project.Set(ProjectRegionWider, TEXT("eu-west-wide"));
	Project.Set(ProjectEnvironment, TEXT("live"));
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Provider);
	REQUIRE(Effective != nullptr);
	CHECK(Effective->Find(ANSITEXTVIEW("app.region")) == nullptr);
	CHECK(Effective->Find(ANSITEXTVIEW("deployment.environment.name")) != nullptr);
	// The five own keys and the environment: no entry is made for the refused key.
	CHECK(Effective->GetEntries().Num() == 6);
	FTracingRegistryStats Stats;
	FTracingVisibility::ReadRegistryStats(Install.Host.GetRegistry(), Stats);
	CHECK(Stats.NumKeyConflicts == 1);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Key=[app.region]")) == 1);
}

TEST_CASE("Resource - each sink reads its own Resource: before the schema only OnlineTracing's own keys, and Pii leaves the Log sink under the Shipping rule", "[OnlineTracing][Resource][Redaction]")
{
	for (const bool bShippingRule : { false, true })
	{
		TestUtils::FScopedPoolProvider Provider(TestUtils::FScopedPoolProvider::ESchema::None, [bShippingRule](FTracingProviderConfig& Config)
		{
			Config.bDropPiiFromLog = bShippingRule;
		});
		FTracingProviderTestAccess::PublishFallbackResource(Provider.Get(), TEXT("Project-Game"), TEXT("5.99.0-123456"));
		FTracingResource Project;
		Project.Set(ProjectPlayer, TEXT("player-pii-value"));
		Project.Set(ProjectVersion, TEXT("1.2.3"));
		Project.Set(ProjectSecret, TEXT("hunter2-secret-value"));
		TestUtils::FScopedWarningCapture Warnings;
		REQUIRE(FTracingProviderTestAccess::SetProjectResource(Provider.Get(), Project, /*bDedicatedServer*/ false));
		CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_key_sensitive] Key=[app.secret]")) == 1);
		for (const bool bSchema : { false, true })
		{
			if (bSchema)
			{
				REQUIRE(FTracingProviderTestAccess::PublishSchema(Provider.Get(), FTracingSchema()));
			}
			for (const ETracingSink Sink : { ETracingSink::Log, ETracingSink::Otlp })
			{
				CAPTURE(bShippingRule, bSchema, static_cast<int32>(Sink));
				const FTracingResource* const ForSink = Provider.Get().GetResource(Sink);
				REQUIRE(ForSink != nullptr);
				// Computed by hand: before the schema exactly the five own keys; after it, the project's None key on
				// both sinks and its Pii key on Otlp, and on Log unless the Shipping rule drops it.
				const bool bPiiKept = bSchema && !(bShippingRule && Sink == ETracingSink::Log);
				CHECK(ForSink->GetEntries().Num() == 5 + (bSchema ? 1 : 0) + (bPiiKept ? 1 : 0));
				for (const FAnsiStringView Own : OwnKeyNames)
				{
					CHECK(ForSink->Find(Own) != nullptr);
				}
				CHECK((ForSink->Find(ANSITEXTVIEW("service.version")) != nullptr) == bSchema);
				CHECK((ForSink->Find(ANSITEXTVIEW("app.player")) != nullptr) == bPiiKept);
				CHECK(HoldsText(*ForSink, TEXT("player-pii-value")) == bPiiKept);
				CHECK_FALSE(HoldsText(*ForSink, TEXT("hunter2")));
			}
		}
	}
}

TEST_CASE("Resource - a forked child draws a new instance id of 32 hex digits and publishes it to every sink", "[OnlineTracing][Resource][Fork]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	const FString Parent = RequireValue(*FTracingProviderTestAccess::GetEffectiveResource(Provider), ANSITEXTVIEW("service.instance.id"));
	FTracingInstallerTestAccess::PostFork(Install.Installer, EForkProcessRole::Child);
	const FTracingResource* const Effective = FTracingProviderTestAccess::GetEffectiveResource(Provider);
	REQUIRE(Effective != nullptr);
	const FString Child = RequireValue(*Effective, ANSITEXTVIEW("service.instance.id"));
	CHECK(IsInstanceId(Child));
	CHECK(Child != Parent);
	CHECK(RequireValue(*Effective, ANSITEXTVIEW("service.name")) == TEXT("TracingTestProject-Game"));
	CHECK(Effective->GetEntries().Num() == 5);
	for (const ETracingSink Sink : { ETracingSink::Log, ETracingSink::Otlp })
	{
		CAPTURE(static_cast<int32>(Sink));
		REQUIRE(Provider.GetResource(Sink) != nullptr);
		CHECK(RequireValue(*Provider.GetResource(Sink), ANSITEXTVIEW("service.instance.id")) == Child);
	}
}

namespace
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectMixedHostName, "Host.Name", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ProjectMixedDeviceId, "Device.Id", None, Identifier, 64);
}

TEST_CASE("Resource - off a dedicated server the host. and device. prefixes are refused ignoring case", "[OnlineTracing][Resource][Integration][Privacy]")
{
	TestUtils::FScopedWarningCapture Warnings;
	TestUtils::FScopedTracingInstall Install;
	Install.Host.ResourceFallback.bDedicatedServer = false;
	Install.StartupWithTestScope();
	FTracingResource Project;
	Project.Set(ProjectMixedHostName, TEXT("box-1"));
	Project.Set(ProjectMixedDeviceId, TEXT("device-1"));
	CHECK(Install.Installer.SetTracingResource(Project));
	const FTracingResource* const Published = FTracingProviderTestAccess::GetEffectiveResource(Install.GetInstalledProvider());
	REQUIRE(Published != nullptr);
	CHECK(Published->Find(ANSITEXTVIEW("Host.Name")) == nullptr);
	CHECK(Published->Find(ANSITEXTVIEW("Device.Id")) == nullptr);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_host_key_off_server] Key=[Host.Name]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Provider][resource_host_key_off_server] Key=[Device.Id]")) == 1);
}
} // UE::Online::Trace
