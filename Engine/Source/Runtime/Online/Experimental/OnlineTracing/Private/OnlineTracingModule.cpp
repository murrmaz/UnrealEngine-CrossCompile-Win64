// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "Online/Trace/TracingInstaller.h"
#include "Online/Trace/TracingModuleAccess.h"

namespace UE::Online::Trace
{

/**
 * Installs tracing at startup. Not reloadable: the provider stays installed, and its code must stay loaded for a late
 * End().
 */
class FOnlineTracingModule final : public IModuleInterface
{
public:
	virtual bool SupportsDynamicReloading() override
	{
		return false;
	}

	virtual void StartupModule() override
	{
		Installer.Startup();
	}

	virtual void ShutdownModule() override
	{
		Installer.Shutdown();
	}

	FTracingInstaller& GetInstaller()
	{
		return Installer;
	}

private:
	FTracingProcessHost Host;
	/** Failure replay never reaches the provider through this object, which exit frees. */
	FTracingInstaller Installer{ Host, GetProcessTracingReplayEntry() };
};

#if UE_ONLINE_TRACING_TEST_SEAMS
namespace
{
	thread_local int32 NumModuleLookupsOnThisThread = 0;
}

int32 GetNumModuleTracingInstallerLookupsOnThisThread()
{
	return NumModuleLookupsOnThisThread;
}
#endif

FTracingInstaller* GetModuleTracingInstaller()
{
#if UE_ONLINE_TRACING_TEST_SEAMS
	++NumModuleLookupsOnThisThread;
#endif
	// Only once loaded: the integration's calls never load the module.
	FOnlineTracingModule* const Module = FModuleManager::GetModulePtr<FOnlineTracingModule>(TEXT("OnlineTracing"));
	return Module ? &Module->GetInstaller() : nullptr;
}

} // UE::Online::Trace

IMPLEMENT_MODULE(UE::Online::Trace::FOnlineTracingModule, OnlineTracing);
