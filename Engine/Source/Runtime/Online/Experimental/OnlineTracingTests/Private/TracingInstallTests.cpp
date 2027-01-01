// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "LogTestUtils.h"
#include "Logging/StructuredLog.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/CoreDelegates.h"
#include "Misc/CoreMisc.h"
#include "Modules/ModuleManager.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/Test/RecordingTraceProvider.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "Templates/UnrealTemplate.h"
#include "TestMacros/Assertions.h"
#include "Tests/EnsureScope.h"
#include "TracingInstallTestUtils.h"

#include <atomic>
#include <type_traits>

// The module's install path: which programs install, the main enable, and what a boot that installs nothing makes.

namespace UE::Online::Trace
{

namespace
{
	/** True when the installer listens to either engine delegate. */
	bool IsListening(const FTracingInstaller& Installer)
	{
		return FCoreDelegates::OnAllModuleLoadingPhasesComplete.IsBoundToObject(&Installer)
			|| FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Installer);
	}

	/** Enables no scope, and counts the scopes it is asked about. */
	class FAskCountingProvider final : public ITraceProvider
	{
	public:
		virtual bool ShouldEnableScope(const FTraceScope& Scope) const override
		{
			NumAsked.fetch_add(1);
			return false;
		}

		virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override
		{
			return MakeSpanHandle(Request.Parent);
		}

		mutable std::atomic<int32> NumAsked = 0;
	};
}

TEST_CASE("Install - a game installs the provider, after configuring the registry with the boot caps", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.Registry.SpanNames = { 16, 512 };
	Install.Host.BootConfig.Registry.ScopeNames = { 4, 64 };
	Install.Host.BootConfig.MaxLiveSpans = 100;
	TestUtils::FScopedWarningCapture Warnings;
	Install.Startup();

	FTracingProvider* const Provider = Install.Installer.GetProvider();
	REQUIRE(Provider != nullptr);
	CHECK(GetTraceProvider() == Provider);
	CHECK(Provider->GetBootConfig().MaxLiveSpans == 100);
	CHECK(Install.Installer.GetBootConfig().MaxLiveSpans == 100);
	REQUIRE(Install.Host.Registry.IsMade());
	CHECK(Install.Host.bRegistryConfigured);
	CHECK(Install.Host.ProviderWhenRegistryConfigured == nullptr);
	CHECK(Install.Host.Registry.Get().GetMaxEntries(ETraceNamePartition::SpanName) == 16);
	CHECK(Install.Host.Registry.Get().GetMaxBytes(ETraceNamePartition::ScopeName) == 64);
	CHECK(IsListening(Install.Installer));
	CHECK(Warnings.GetLines().Num() == 0);
}

TEST_CASE("Install - when the registry was made before Startup, the installer and the provider report its caps, not the boot settings'", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	const FTraceNameRegistry& Made = Install.Host.Registry.Get();
	Install.Host.BootConfig.Registry.SpanNames = { 16, 512 };
	TestUtils::FScopedWarningCapture Warnings;
	Install.Startup();

	FTracingProvider* const Provider = Install.Installer.GetProvider();
	REQUIRE(Provider != nullptr);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][caps_not_applied] MadeBy=[Get]")) == 1);
	const FTraceNameRegistryConfig Defaults;
	CHECK(Made.GetMaxEntries(ETraceNamePartition::SpanName) == Defaults.SpanNames.MaxEntries);
	for (const FTracingBootConfig* const Reported : { &Install.Installer.GetBootConfig(), &Provider->GetBootConfig() })
	{
		CHECK(Reported->Registry.SpanNames.MaxEntries == Defaults.SpanNames.MaxEntries);
		CHECK(Reported->Registry.SpanNames.MaxBytes == Defaults.SpanNames.MaxBytes);
		CHECK(Reported->Registry.ScopeNames.MaxEntries == Defaults.ScopeNames.MaxEntries);
	}
}

TEST_CASE("Install - when the registry was made before Startup, boot caps past the fixed-byte cap are not refused: the made registry's bytes count", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	const FTraceNameRegistry& Made = Install.Host.Registry.Get();
	const FTraceNamePartitionCaps Top = { FTracingBootConfig::RegistryEntriesRange.Max, FTracingBootConfig::RegistryBytesRange.Max };
	FTraceNameRegistryConfig& Asked = Install.Host.BootConfig.Registry;
	Asked.SpanNames = Top;
	Asked.EventNames = Top;
	Asked.AttributeKeys = Top;
	Asked.ErrorCodes = Top;
	Asked.ScopeNames = Top;
	REQUIRE(FTraceNameRegistry::GetAllocatedBytes(Asked) >= FTracingInstallerTestAccess::GetMaxFixedBootBytes());
	TestUtils::FScopedWarningCapture Warnings;
	Install.Startup();

	REQUIRE(Install.Installer.GetProvider() != nullptr);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][caps_not_applied] MadeBy=[Get]")) == 1);
	CHECK(Install.Installer.GetBootConfig().Registry.SpanNames.MaxEntries == Made.GetMaxEntries(ETraceNamePartition::SpanName));
}

TEST_CASE("Install - when the registry was configured before Startup, the installer and the provider report the caps it was made with", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	FTraceNameRegistryConfig Earlier;
	Earlier.SpanNames = { 20, 600 };
	Earlier.ScopeNames = { 6, 100 };
	REQUIRE(Install.Host.Registry.Configure(Earlier));
	Install.Host.BootConfig.Registry.SpanNames = { 16, 512 };
	TestUtils::FScopedWarningCapture Warnings;
	Install.Startup();

	FTracingProvider* const Provider = Install.Installer.GetProvider();
	REQUIRE(Provider != nullptr);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[NameRegistry][caps_not_applied] MadeBy=[Configure]")) == 1);
	for (const FTracingBootConfig* const Reported : { &Install.Installer.GetBootConfig(), &Provider->GetBootConfig() })
	{
		CHECK(Reported->Registry.SpanNames.MaxEntries == 20);
		CHECK(Reported->Registry.SpanNames.MaxBytes == 600);
		CHECK(Reported->Registry.ScopeNames.MaxEntries == 6);
		CHECK(Reported->Registry.ScopeNames.MaxBytes == 100);
	}
}

TEST_CASE("Install - applies the [ConsoleVariables] boot entries before it reads the boot settings, once, whether or not it installs, and notes the read only when it installs", "[OnlineTracing][Install]")
{
	for (const bool bEnabled : { true, false })
	{
		CAPTURE(bEnabled);
		TestUtils::FScopedTracingInstall Install;
		Install.Host.BootConfig.bEnabled = bEnabled;
		Install.Startup();
		const TArray<FString> Installed = { TEXT("ApplyIniBootSettings"), TEXT("ReadBootConfig"), TEXT("NoteBootConfigRead") };
		const TArray<FString> NotInstalled = { TEXT("ApplyIniBootSettings"), TEXT("ReadBootConfig") };
		CHECK(Install.Host.Calls == (bEnabled ? Installed : NotInstalled));
		CHECK((Install.Installer.GetProvider() != nullptr) == bEnabled);
	}
}

TEST_CASE("Install - the editor installs only with InstallInEditor, a commandlet only with InstallInCommandlets, and any other program never", "[OnlineTracing][Install]")
{
	const struct
	{
		ETracingTarget Target;
		bool bInstallInEditor;
		bool bInstallInCommandlets;
		bool bInstalls;
	} Cases[] =
	{
		{ ETracingTarget::Game, false, false, true },
		{ ETracingTarget::Editor, false, false, false },
		{ ETracingTarget::Editor, true, false, true },
		{ ETracingTarget::Editor, false, true, false },
		{ ETracingTarget::Commandlet, false, false, false },
		{ ETracingTarget::Commandlet, false, true, true },
		{ ETracingTarget::Commandlet, true, false, false },
		{ ETracingTarget::Program, false, false, false },
		{ ETracingTarget::Program, true, true, false },
	};
	for (const auto& Case : Cases)
	{
		CAPTURE(static_cast<int32>(Case.Target), Case.bInstallInEditor, Case.bInstallInCommandlets);
		TestUtils::FScopedTracingInstall Install;
		Install.Host.Target = Case.Target;
		Install.Host.BootConfig.bInstallInEditor = Case.bInstallInEditor;
		Install.Host.BootConfig.bInstallInCommandlets = Case.bInstallInCommandlets;
		Install.Startup();
		CHECK((Install.Installer.GetProvider() != nullptr) == Case.bInstalls);
		CHECK((GetTraceProvider() != nullptr) == Case.bInstalls);
		CHECK(Install.Host.Registry.IsMade() == Case.bInstalls);
		CHECK(IsListening(Install.Installer) == Case.bInstalls);
	}
}

TEST_CASE("Install - with the main enable off, the boot config is read and clamped, and it makes no provider or registry and binds no delegate", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.bEnabled = false;
	Install.Host.BootConfig.MaxLiveSpans = -1;
	TestUtils::FScopedWarningCapture Warnings;
	Install.Startup();

	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[BootConfig][setting_out_of_range] Key=[OnlineTracing.MaxLiveSpans], Given=[-1], Used=[0]")) == 1);
	CHECK_FALSE(Install.Installer.GetBootConfig().bEnabled);
	CHECK(Install.Installer.GetBootConfig().MaxLiveSpans == 0);
	CHECK(Install.Installer.GetProvider() == nullptr);
	CHECK(GetTraceProvider() == nullptr);
	CHECK_FALSE(Install.Host.Registry.IsMade());
	CHECK_FALSE(IsListening(Install.Installer));
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Install - at every per-span cap's maximum and the most live spans, the installer lowers MaxLiveSpans until the fixed bytes fit, and logs it once", "[OnlineTracing][Install][FixedBytes]")
{
	TestUtils::FScopedTracingInstall Install;
	FTracingBootConfig& Boot = Install.Host.BootConfig;
	Boot.MaxLiveSpans = FTracingBootConfig::LiveSpansRange.Max;
	Boot.MaxAttributesPerSpan = FTracingBootConfig::AttributesPerSpanRange.Max;
	Boot.MaxEventsPerSpan = FTracingBootConfig::EventsPerSpanRange.Max;
	Boot.MaxAttributesPerEvent = FTracingBootConfig::AttributesPerEventRange.Max;
	Boot.MaxValueBytesPerSpan = FTracingBootConfig::ValueBytesPerSpanRange.Max;
	TestUtils::FScopedWarningCapture Warnings;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	const int32 Used = Provider.GetBootConfig().MaxLiveSpans;
	CAPTURE(Used);
	CHECK(Used > 0);
	CHECK(Used < FTracingBootConfig::LiveSpansRange.Max);
	CHECK(Install.Installer.GetBootConfig().MaxLiveSpans == Used);
	const SIZE_T RegistryBytes = Install.Host.Registry.Get().GetAllocatedBytes();
	CHECK(Provider.GetCappedBytes() + RegistryBytes <= FTracingInstallerTestAccess::GetMaxFixedBootBytes());
	// One more slot would not fit.
	FTracingBootConfig OneMore = Provider.GetBootConfig();
	++OneMore.MaxLiveSpans;
	CHECK(FTracingProvider::GetCappedBytes(OneMore, FTracingProviderConfig().bLogExport) + RegistryBytes > FTracingInstallerTestAccess::GetMaxFixedBootBytes());
	REQUIRE(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(FString::Printf(TEXT("Given=[%d], Used=[%d]"), FTracingBootConfig::LiveSpansRange.Max, Used)) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Installer][boot_bytes_over_budget]")) == 1);
	CHECK(Warnings.CountLinesWith(TEXT("Key=[OnlineTracing.MaxLiveSpans]")) == 1);
	CHECK(Warnings.CountLinesWith(FString::Printf(TEXT("ReplayBufferBytes=[%d]"), Provider.GetBootConfig().ReplayBufferBytes)) == 1);
}

TEST_CASE("Install - at the default caps the fixed bytes fit, so MaxLiveSpans is kept and nothing is logged", "[OnlineTracing][Install][FixedBytes]")
{
	TestUtils::FScopedTracingInstall Install;
	TestUtils::FScopedWarningCapture Warnings;
	Install.StartupWithTestScope();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	CHECK(Provider.GetBootConfig().MaxLiveSpans == FTracingBootConfig().MaxLiveSpans);
	CHECK(Provider.GetCappedBytes() > Provider.GetPoolBytes());
	CHECK(Provider.GetCappedBytes() + Install.Host.Registry.Get().GetAllocatedBytes() <= FTracingInstallerTestAccess::GetMaxFixedBootBytes());
	CHECK(Warnings.GetLines().IsEmpty());
}

TEST_CASE("Install - MaxLiveSpans 0 installs no provider and makes no registry", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.MaxLiveSpans = 0;
	Install.Startup();
	CHECK(Install.Installer.GetProvider() == nullptr);
	CHECK(GetTraceProvider() == nullptr);
	CHECK_FALSE(Install.Host.Registry.IsMade());
	CHECK_FALSE(IsListening(Install.Installer));
}

TEST_CASE("Install - a provider already installed is never replaced: the installer makes none and logs one Warning", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	Test::FRecordingTraceProvider Other;
	REQUIRE(SetTraceProvider(&Other) == nullptr);
	{
		TestUtils::FScopedWarningCapture Warnings;
		Install.Startup();
		CHECK(Warnings.GetLines().Num() == 1);
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][other_provider_installed]")) == 1);
	}
	CHECK(Install.Installer.GetProvider() == nullptr);
	CHECK(GetTraceProvider() == &Other);
	CHECK_FALSE(Install.Host.Registry.IsMade());
	CHECK_FALSE(IsListening(Install.Installer));
	CHECK(SetTraceProvider(nullptr) == &Other);
}

TEST_CASE("Install - the process host reads the running program and the Engine ini", "[OnlineTracing][Install]")
{
	// Its ApplyIniBootSettings and ReadBootConfig are left out: they set console variables and note the read, which
	// are process-wide.
	FTracingProcessHost Host;
	// This test program is neither the editor nor a commandlet, nor a game or a dedicated server.
	REQUIRE_FALSE(GIsEditor);
	REQUIRE_FALSE(IsRunningCommandlet());
	REQUIRE_FALSE(IsRunningGame());
	REQUIRE_FALSE(IsRunningDedicatedServer());
	CHECK(Host.GetTarget() == ETracingTarget::Program);
	CHECK(Host.IsEngineStartupModuleLoadingComplete() == IsEngineStartupModuleLoadingComplete());
	CHECK(Host.IsLiveConfigFile(GEngineIni));
	CHECK_FALSE(Host.IsLiveConfigFile(GEngineIni + TEXT(".other")));
	bool bConfigTracingEnabled = true;
	if (GConfig && GConfig->GetBool(TEXT("OnlineTracing"), TEXT("bTracingEnabled"), bConfigTracingEnabled, GEngineIni))
	{
		SKIP("The Engine ini sets the kill switch, so the default cannot be read.");
	}
	// Its Engine ini sets no kill switch, which is then on.
	CHECK(Host.ReadTracingEnabled());
	CHECK(Host.ReadEnabledScopes().Num() == 0);
}

TEST_CASE("Install - the process host reads the kill switch and the modules to load from the Engine ini", "[OnlineTracing][Install]")
{
	// A config of the test's own stands in for the process's, which this program does not load.
	FConfigCacheIni TestConfig(EConfigCacheType::Temporary);
	TGuardValue<FString> EngineIniGuard(GEngineIni, TEXT("OnlineTracingTestEngine.ini"));
	TestConfig.Add(GEngineIni, FConfigFile());
	TGuardValue<FConfigCacheIni*> ConfigGuard(GConfig, &TestConfig);
	FTracingProcessHost Host;
	CHECK(Host.ReadTracingEnabled());
	CHECK(Host.ReadModulesToLoad().IsEmpty());

	TestConfig.SetBool(TEXT("OnlineTracing"), TEXT("bTracingEnabled"), false, GEngineIni);
	CHECK_FALSE(Host.ReadTracingEnabled());
	// Another file holding the key is not the Engine ini.
	TestConfig.Add(TEXT("OnlineTracingTestOther.ini"), FConfigFile());
	TestConfig.SetBool(TEXT("OnlineTracing"), TEXT("bTracingEnabled"), true, TEXT("OnlineTracingTestOther.ini"));
	CHECK_FALSE(Host.ReadTracingEnabled());

	const TArray<FString> Modules = { TEXT("OnlineTracingTestModuleA"), TEXT("OnlineTracingTestModuleB") };
	TestConfig.SetArray(TEXT("OnlineTracing"), TEXT("ModulesToLoad"), Modules, GEngineIni);
	CHECK(Host.ReadModulesToLoad() == Modules);
}

TEST_CASE("Install - a provider installed while it starts is never replaced, not even for a moment: the installer keeps none and logs one Warning", "[OnlineTracing][Install]")
{
	TestUtils::FScopedTracingInstall Install;
	FAskCountingProvider Other;
	Install.Host.InstallWhileStarting = &Other;
	{
		TestUtils::FScopedWarningCapture Warnings;
		Install.Startup();
		CHECK(Warnings.GetLines().Num() == 1);
		CHECK(Warnings.CountLinesWith(TEXT("[Installer][other_provider_installed]")) == 1);
	}
	CHECK(GetTraceProvider() == &Other);
	// Asked about each scope once, when it was installed: had it been put back, it would have been asked again.
	int32 NumScopes = 0;
	ForEachTraceScope([&NumScopes](const FTraceScope& Scope) { ++NumScopes; });
	CHECK(Other.NumAsked.load() == NumScopes);
	CHECK(Install.Installer.GetProvider() == nullptr);
	CHECK_FALSE(IsListening(Install.Installer));
	CHECK(SetTraceProvider(nullptr) == &Other);
}

TEST_CASE("Install - the test target compiles the seams that befriend the installer's and the registry's test access", "[OnlineTracing][Install]")
{
	// Every test-access friend is declared only under the seams, so a target without them has no way in.
	STATIC_REQUIRE(UE_ONLINE_TRACING_TEST_SEAMS == 1);
	TestUtils::FScopedTracingInstall Install;
	Install.Startup();
	CHECK(FTracingInstallerTestAccess::GetMaxFixedBootBytes() > 0);
	CHECK(Install.Installer.GetProvider() != nullptr);
}

TEST_CASE("Install - the drainer's thread stack is reported beside the pool, outside its fixed bytes: 128 KiB from the process host", "[OnlineTracing][Install][FixedBytes]")
{
	const FTracingProcessHost ProcessHost;
	CHECK(ProcessHost.GetDrainerStackBytes() == 128 * 1024);
	TestUtils::FScopedTracingInstall Install;
	Install.Host.DrainerStackBytes = 64 * 1024;
	Install.StartupWithTestScope();
	CHECK(Install.Installer.GetDrainerStackBytes() == 64 * 1024);
	// The pool and its drain's buffers at the default caps; the drainer's stack and loop are not among them.
	const uint64 FixedBytes = FSpanPool::GetFixedBytes(FTracingBootConfig());
	UE_ONLINE_TRACE_BENCHMARK_LOGFMT(Display, "sizes_at_default_caps", "FixedBytes=[{fixed_bytes}], DrainerStackBytes=[{drainer_stack_bytes}]", FixedBytes, ProcessHost.GetDrainerStackBytes());
	// The estimate counts the allocator's rounding: 1,133,568 where the allocator rounds no size.
	CAPTURE(UE::Private::GMalloc->GetDescriptiveName());
	if (!TestUtils::AllocatorRounds())
	{
		CHECK(FixedBytes == 1133568);
	}
	Install.Installer.Shutdown();
}

/** Binds the process host's deferral to an event the test owns, so no test broadcasts the module manager's. */
struct FTracingProcessHostTestAccess
{
	using FModulesChangedEvent = TTSMulticastDelegate<void(FName ModuleName, EModuleChangeReason ChangeReason)>;

	static void UseModulesChangedEvent(FTracingProcessHost& Host, FModulesChangedEvent& Event)
	{
		Host.ModulesChangedForTest = &Event;
	}

	static FDelegateHandle GetDeferredHandle(const FTracingProcessHost& Host)
	{
		return Host.DeferredHandle;
	}
};

TEST_CASE("Lifecycle - the process host can be neither copied nor moved, so no binding to its address outlives it or leaves it", "[OnlineTracing][Lifecycle]")
{
	STATIC_REQUIRE(std::is_default_constructible_v<FTracingProcessHost>);
	STATIC_REQUIRE_FALSE(std::is_copy_constructible_v<FTracingProcessHost>);
	STATIC_REQUIRE_FALSE(std::is_copy_assignable_v<FTracingProcessHost>);
	STATIC_REQUIRE_FALSE(std::is_move_constructible_v<FTracingProcessHost>);
	STATIC_REQUIRE_FALSE(std::is_move_assignable_v<FTracingProcessHost>);
}

TEST_CASE("Lifecycle - the process host runs a deferred call once, at OnlineTracing's own module-loaded notification on the event it binds, in a process that never ticks", "[OnlineTracing][Lifecycle]")
{
	// Declared first, so it outlives the host, whose destructor unbinds from it.
	FTracingProcessHostTestAccess::FModulesChangedEvent Event;
	FTracingProcessHost Host;
	FTracingProcessHostTestAccess::UseModulesChangedEvent(Host, Event);
	const FName OnlineTracingName(TEXT("OnlineTracing"));
	const FName OtherName(TEXT("OnlineTracingTestsSomeOtherModule"));
	int32 NumRuns = 0;
	Host.Defer([&NumRuns, &Event, OnlineTracingName, OtherName]()
	{
		++NumRuns;
		// The call loads modules, whose own notifications nest inside the one that runs it.
		Event.Broadcast(OnlineTracingName, EModuleChangeReason::ModuleLoaded);
		Event.Broadcast(OtherName, EModuleChangeReason::ModuleLoaded);
	});
	// Bound to the module-changed notification, not to the core ticker, which a commandlet may never tick.
	REQUIRE(Event.IsBound());
	REQUIRE(FTracingProcessHostTestAccess::GetDeferredHandle(Host).IsValid());
	Event.Broadcast(OtherName, EModuleChangeReason::ModuleLoaded);
	Event.Broadcast(OnlineTracingName, EModuleChangeReason::ModuleUnloaded);
	Event.Broadcast(OnlineTracingName, EModuleChangeReason::PluginDirectoryChanged);
	CHECK(NumRuns == 0);
	CHECK(Event.IsBound());
	Event.Broadcast(OnlineTracingName, EModuleChangeReason::ModuleLoaded);
	CHECK(NumRuns == 1);
	CHECK_FALSE(Event.IsBound());
	CHECK_FALSE(FTracingProcessHostTestAccess::GetDeferredHandle(Host).IsValid());
	Event.Broadcast(OnlineTracingName, EModuleChangeReason::ModuleLoaded);
	CHECK(NumRuns == 1);

	// Cancelled, it never runs and leaves no binding.
	Host.Defer([&NumRuns]()
	{
		++NumRuns;
	});
	REQUIRE(Event.IsBound());
	Host.CancelDeferred();
	CHECK_FALSE(Event.IsBound());
	Event.Broadcast(OnlineTracingName, EModuleChangeReason::ModuleLoaded);
	CHECK(NumRuns == 1);
}

TEST_CASE("Lifecycle - a process host destroyed with a deferred call pending cancels it, so no binding outlives it", "[OnlineTracing][Lifecycle]")
{
	FTracingProcessHostTestAccess::FModulesChangedEvent Event;
	{
		FTracingProcessHost Host;
		FTracingProcessHostTestAccess::UseModulesChangedEvent(Host, Event);
		Host.Defer([]()
		{
			FAIL_CHECK("a cancelled deferred call ran");
		});
		REQUIRE(Event.IsBound());
	}
	// Required: had the binding stayed, the broadcast below would call into the destroyed host.
	REQUIRE_FALSE(Event.IsBound());
	Event.Broadcast(FName(TEXT("OnlineTracing")), EModuleChangeReason::ModuleLoaded);
}

TEST_CASE("Install - a second Startup ensures, logs one Warning and changes nothing", "[OnlineTracing][Install]")
{
#if DO_ENSURE
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider* const First = Install.Installer.GetProvider();
	REQUIRE(First != nullptr);
	TestUtils::FScopedWarningCapture Warnings(TEXT("[Installer][startup_repeated]"));
	const TestUtils::FScopedIgnoreDebugger IgnoreDebugger;
	ResetEnsureState();
	CHECK_ENSURE(Install.Installer.Startup());
	CHECK(Install.Installer.GetProvider() == First);
	CHECK(GetTraceProvider() == First);
	CHECK(Warnings.CountLinesWith(TEXT("[Installer][startup_repeated]")) == 1);
#else
	SKIP("Only builds with ensures check a repeated Startup.");
#endif
}

} // UE::Online::Trace
