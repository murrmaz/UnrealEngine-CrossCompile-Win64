// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Misc/CoreDelegates.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingProvider.h"
#include "SpanTestUtils.h"
#include "TestDeclarations.h"
#include "TestHarness.h"
#include "TracingInstallTestUtils.h"

// The module's lifecycle after install: the modules it loads once the engine is up, and shutdown.

namespace UE::Online::Trace
{

TEST_CASE("Lifecycle - shutdown stops listening, then latches, disabling every scope; the provider stays installed", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider* const Provider = Install.Installer.GetProvider();
	REQUIRE(Provider != nullptr);
	REQUIRE(OnlineTracingTestScope.IsEnabled());
	REQUIRE_FALSE(Provider->IsShutDown());
	CHECK(FCoreDelegates::ApplicationWillDeactivateDelegate.IsBoundToObject(&Install.Installer));

	Install.Installer.Shutdown();
	CHECK(Provider->IsShutDown());
	CHECK(Provider->IsTracingEnabled());
	CHECK(GetTraceProvider() == Provider);
	CHECK(Install.Installer.GetProvider() == Provider);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(Provider->ShouldEnableScope(OnlineTracingTestScope));
	CHECK_FALSE(FCoreDelegates::OnAllModuleLoadingPhasesComplete.IsBoundToObject(&Install.Installer));
	CHECK_FALSE(FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Install.Installer));
	CHECK_FALSE(FCoreDelegates::ApplicationWillDeactivateDelegate.IsBoundToObject(&Install.Installer));

	const FSpanContext Parent = TestUtils::MakeContext(30, ETraceFlags::Sampled);
	const FOwnedSpan Span = StartSpan(OnlineTracingTestScope, "AfterShutdown", { .Parent = Parent });
	CHECK(TestUtils::IsSameContext(Span.GetContext(), Parent));
	CHECK(Provider->GetNumDroppedSpans() == 0);
}

TEST_CASE("Lifecycle - shutdown is safe to call twice: the second call changes nothing", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider* const Provider = Install.Installer.GetProvider();
	REQUIRE(Provider != nullptr);
	Install.Installer.Shutdown();
	Install.Installer.Shutdown();
	CHECK(Provider->IsShutDown());
	CHECK(GetTraceProvider() == Provider);
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	CHECK_FALSE(FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Install.Installer));
}

TEST_CASE("Lifecycle - the shutdown latch is not the kill switch: turning the switch off and on again enables no scope", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.StartupWithTestScope();
	FTracingProvider* const Provider = Install.Installer.GetProvider();
	REQUIRE(Provider != nullptr);
	Install.Installer.Shutdown();
	const bool bEnabledAtShutdown = Provider->IsTracingEnabled();

	for (const bool bTracingEnabled : { false, true })
	{
		Install.Host.bTracingEnabled = bTracingEnabled;
		FTracingInstallerTestAccess::ConfigSectionsChanged(Install.Installer, Install.Host.LiveConfigFile, { TEXT("OnlineTracing") });
		CHECK(Provider->IsShutDown());
		CHECK(Provider->IsTracingEnabled() == bEnabledAtShutdown);
		CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
	}
	RefreshTraceScopes();
	CHECK_FALSE(OnlineTracingTestScope.IsEnabled());
}

TEST_CASE("Lifecycle - started while the engine loads its startup modules, loads each module the [OnlineTracing] section lists once they are all loaded, with one Warning for one that fails", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.ModulesToLoad = { TEXT("FirstIntegration"), TEXT("MissingIntegration"), TEXT("SecondIntegration") };
	Install.Host.FailingModules.Add(TEXT("MissingIntegration"));
	Install.Startup();
	REQUIRE(Install.Installer.GetProvider() != nullptr);
	CHECK(FCoreDelegates::OnAllModuleLoadingPhasesComplete.IsBoundToObject(&Install.Installer));
	CHECK(Install.Host.LoadedModules.Num() == 0);

	TestUtils::FScopedWarningCapture Warnings;
	FTracingInstallerTestAccess::ModuleLoadingComplete(Install.Installer);
	CHECK(Install.Host.LoadedModules == Install.Host.ModulesToLoad);
	REQUIRE(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Installer][listed_module_load_failed] Module=[MissingIntegration]")) == 1);
	CHECK(Warnings.GetCategories()[0] == LogOnlineTracing.GetCategoryName());
}

TEST_CASE("Lifecycle - started after the engine loaded its startup modules, loads each listed module once startup has returned and listens for no module loading", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.bEngineStartupModuleLoadingComplete = true;
	Install.Host.ModulesToLoad = { TEXT("FirstIntegration"), TEXT("MissingIntegration") };
	Install.Host.FailingModules.Add(TEXT("MissingIntegration"));
	TestUtils::FScopedWarningCapture Warnings;
	Install.Startup();
	REQUIRE(Install.Installer.GetProvider() != nullptr);
	// Deferred out of StartupModule, so the modules it loads take load orders after OnlineTracing's and shut down
	// first.
	CHECK(Install.Host.LoadedModules.IsEmpty());
	REQUIRE(Install.Host.NumDeferred == 1);
	Install.Host.RunDeferred();
	CHECK(Install.Host.LoadedModules == Install.Host.ModulesToLoad);
	CHECK(Warnings.GetLines().Num() == 1);
	CHECK(Warnings.CountLinesWith(TEXT("[Installer][listed_module_load_failed] Module=[MissingIntegration]")) == 1);
	CHECK_FALSE(FCoreDelegates::OnAllModuleLoadingPhasesComplete.IsBoundToObject(&Install.Installer));
	CHECK(FCoreDelegates::TSOnConfigSectionsChanged().IsBoundToObject(&Install.Installer));
}

TEST_CASE("Lifecycle - started late and shut down before its deferred load runs, loads no module and drops the deferred call", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.bEngineStartupModuleLoadingComplete = true;
	Install.Host.ModulesToLoad = { TEXT("FirstIntegration") };
	Install.Startup();
	REQUIRE(Install.Installer.GetProvider() != nullptr);
	REQUIRE(Install.Host.NumDeferred == 1);
	Install.Installer.Shutdown();
	CHECK(Install.Host.NumDeferredCancelled == 1);
	CHECK_FALSE(Install.Host.HasDeferred());
	CHECK(Install.Host.LoadedModules.IsEmpty());
}

TEST_CASE("Lifecycle - once every startup phase is done, the kill switch is read again, so a plugin config merged at boot is applied", "[OnlineTracing][Lifecycle][KillSwitch]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Startup();
	FTracingProvider& Provider = Install.GetInstalledProvider();
	REQUIRE(Provider.IsTracingEnabled());
	// A boot-time plugin merge sets the switch off and broadcasts nothing.
	Install.Host.bTracingEnabled = false;
	FTracingInstallerTestAccess::ModuleLoadingComplete(Install.Installer);
	CHECK_FALSE(Provider.IsTracingEnabled());
	Install.Host.bTracingEnabled = true;
	FTracingInstallerTestAccess::ModuleLoadingComplete(Install.Installer);
	CHECK(Provider.IsTracingEnabled());
}

TEST_CASE("Lifecycle - a boot that installed nothing loads no module and shuts down cleanly", "[OnlineTracing][Lifecycle]")
{
	TestUtils::FScopedTracingInstall Install;
	Install.Host.BootConfig.bEnabled = false;
	Install.Host.ModulesToLoad = { TEXT("FirstIntegration") };
	Install.Startup();
	REQUIRE(Install.Installer.GetProvider() == nullptr);
	CHECK_FALSE(FCoreDelegates::OnAllModuleLoadingPhasesComplete.IsBoundToObject(&Install.Installer));
	FTracingInstallerTestAccess::ModuleLoadingComplete(Install.Installer);
	CHECK(Install.Host.LoadedModules.Num() == 0);
	Install.Installer.Shutdown();
	CHECK(GetTraceProvider() == nullptr);
}

} // UE::Online::Trace
