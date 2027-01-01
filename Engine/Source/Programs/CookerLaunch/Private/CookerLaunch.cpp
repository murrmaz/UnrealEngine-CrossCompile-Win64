// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Cooker cooks the packages of a project by the book, or as a worker of a multiprocess cook. It links neither Engine nor
// an editor and cooks what the modules of its target can cook.
//
// Cooker <project.uproject> -TargetPlatform=<name> [options of the cook commandlet]

#include "CoreMinimal.h"

#include "Cooker/CookRunner.h"
#include "Cooker/DefaultCookHost.h"
#include "Cooker/PackageDigest.h"
#include "DerivedDataBuild.h"
#include "DerivedDataCache.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Logging/StructuredLog.h"
#include "Misc/App.h"
#include "Misc/ConfigUtilities.h"
#include "Misc/OutputDevice.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Modules/ModuleManager.h"
#include "ProjectUtilities.h"
#include "UObject/ICookInfo.h"

#include <atomic>

#include "MainLoopSteps.inl"

// Not defined by UBT for an engine-module program (bTreatAsEngineModule=true).
#define IMPLEMENT_ENCRYPTION_KEY_REGISTRATION()
#define IMPLEMENT_SIGNING_KEY_REGISTRATION()
IMPLEMENT_PROGRAM_MODULE(CookerLaunch, "Cooker");

namespace
{

// Counts errors forwarded through GLog. FFeedbackContext only records history when IsRunningCommandlet(),
// which is always false when compiled without Engine.
class FCookerErrorCounter final : public FOutputDevice
{
public:
	FCookerErrorCounter()
	{
		GLog->AddOutputDevice(this);
	}

	~FCookerErrorCounter() override
	{
		if (GLog)
		{
			GLog->RemoveOutputDevice(this);
		}
	}

	virtual void Serialize(const TCHAR* V, ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		if (Verbosity == ELogVerbosity::Error)
		{
			NumErrors.fetch_add(1, std::memory_order_relaxed);
		}
	}

	virtual void SerializeRecord(const UE::FLogRecord& Record) override
	{
		if (Record.GetVerbosity() == ELogVerbosity::Error)
		{
			NumErrors.fetch_add(1, std::memory_order_relaxed);
		}
	}

	virtual bool CanBeUsedOnAnyThread() const override { return true; }
	virtual bool CanBeUsedOnMultipleThreads() const override { return true; }

	int32 GetNumErrors() const
	{
		return NumErrors.load(std::memory_order_relaxed);
	}

private:
	std::atomic<int32> NumErrors{ 0 };
};

} // namespace

INT32_MAIN_INT32_ARGC_TCHAR_ARGV()
{
	UE::ProjectUtilities::ParseProjectDirFromCommandline(ArgC, ArgV);
	if (ArgC >= 2 && FPaths::GetExtension(ArgV[1]) == TEXT("uproject"))
	{
		// What the cook writes is named after the project, not after the program.
		FApp::SetProjectName(*FPaths::GetBaseFilename(ArgV[1]));
	}

	using namespace UE::MainLoop;

	// Set before init: modules decide what they start from it.
	PRIVATE_GIsRunningCookCommandlet = true;
	// A cooker never renders, as FApp::CanEverRender documents. Without Engine IsRunningCommandlet() is false, so the null
	// RHI request is what makes CanEverRender() false; loads then skip render resources, such as UMaterial::PostLoad caching
	// shaders for a shader platform that no RHI set. CanEverRenderOrProduceRenderData() stays true.
	FApp::SetNullRHIRequested(true);

	FContext Context(ArgC, ArgV);
	int32 MultiprocessId = 0;
	if (Context.GetValue(TEXT("-MultiprocessId="), MultiprocessId))
	{
		UE::Private::SetMultiprocessId(MultiprocessId);
	}

	FLoop Loop(Context);
	AddProgramSteps(Loop);
	// Start tracking FCookLoadScope package loads once CoreUObject is loaded, before project/plugin startup runs.
	Loop.Add({
		.Id = FStepId("Cooker.CookGlobals"),
		.Function = [](FContext&) { UE::Cook::InitializeCookGlobals(); },
		.Requires = { Steps::CoreUObjectModule },
		.Before = { Steps::CoreUObject, Steps::Project },
	});
	// Engine startup applies the renderer settings of the project ini to their console variables (LaunchAppSteps.inl), which
	// this program does not run. Classes read variables such as r.LegacyLuminanceFactors when their default object is built,
	// so the settings are applied before CoreUObject starts registering classes. Only the renderer sections that the types this
	// cooker holds read are applied; Engine startup applies other sections too.
	Loop.Add({
		.Id = FStepId("Cooker.RendererSettingsCVars"),
		.Function = [](FContext&)
		{
			UE::ConfigUtilities::ApplyCVarSettingsFromIni(TEXT("/Script/Engine.RendererSettings"), *GEngineIni, ECVF_SetByProjectSetting);
			UE::ConfigUtilities::ApplyCVarSettingsFromIni(TEXT("/Script/Engine.RendererOverrideSettings"), *GEngineIni, ECVF_SetByProjectSetting);
		},
		.Requires = { Steps::ConsoleVariables },
		.Before = { Steps::CoreUObject },
	});
	Loop.Require({ FStepId("Cooker.CookGlobals"), FStepId("Cooker.RendererSettingsCVars") });
	Loop.AddRegistered();
	if (!Loop.Init())
	{
		return Context.GetExitCode();
	}
	ON_SCOPE_EXIT
	{
		UE::DerivedData::GetCache().SetShuttingDown();
		UE::DerivedData::GetCache().WaitForIdle();
		RequestEngineExit(TEXT("Cooker Exiting"));
	};

	UE::EditorDomain::IPackageDigestCache::SetDefault();

	FCookerErrorCounter ErrorCounter;

	// Both must be created on the game thread. A CookWorker compiles no global shaders, so without this a texture build on a
	// worker thread can be the first to ask for them.
	UE::DerivedData::GetCache();
	UE::DerivedData::GetBuild();

	UE::Cook::FDefaultCookHost Host;
	const bool bCooked = Context.HasParam(TEXT("CookWorker"))
		? UE::Cook::RunCookWorker(Host, Context.CommandLine)
		: UE::Cook::RunCookByTheBook(Host, Context.CommandLine, GetTargetPlatformManagerRef().GetActiveTargetPlatforms());
	GLog->FlushThreadedLogs();
	return bCooked && ErrorCounter.GetNumErrors() == 0 ? 0 : 1;
}
