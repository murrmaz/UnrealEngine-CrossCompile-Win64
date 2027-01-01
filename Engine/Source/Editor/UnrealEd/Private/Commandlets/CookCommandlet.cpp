// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	CookCommandlet.cpp: Commandlet for cooking content
=============================================================================*/

#include "Commandlets/CookCommandlet.h"

#include "AssetRegistry/AssetRegistryModule.h"
#include "Async/TaskGraphInterfaces.h"
#include "AutoRTFM.h"
#include "Cooker/CookDirector.h"
#include "Cooker/CookImportsChecker.h"
#include "Cooker/EditorCookHost.h"
#include "Cooker/CookProfilingPrivate.h"
#include "Cooker/CookRunner.h"
#include "Cooker/CookTypes.h"
#include "Editor.h"
#include "EngineGlobals.h"
#include "GameDelegates.h"
#include "GlobalShader.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/MemoryBase.h"
#include "HAL/MemoryMisc.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformFileManager.h"
#include "INetworkFileSystemModule.h"
#include "IPlatformFileSandboxWrapper.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Logging/StructuredLog.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/FileHelper.h"
#include "Misc/LocalTimestampDirectoryVisitor.h"
#include "Misc/MessageDialog.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "Misc/RedirectCollector.h"
#include "Modules/ModuleManager.h"
#include "ODSCServerCommandlet.h"
#include "PackageHelperFunctions.h"
#include "ProfilingDebugging/CookStats.h"
#include "Serialization/ArrayWriter.h"
#include "Settings/ProjectPackagingSettings.h"
#include "Stats/StatsMisc.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/MetaData.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UObjectIterator.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(CookCommandlet)
DEFINE_LOG_CATEGORY_STATIC(LogCookCommandlet, Log, All);

UCookCommandlet::UCookCommandlet( const FObjectInitializer& ObjectInitializer )
	: Super(ObjectInitializer)
{

	LogToConsole = false;
}

bool UCookCommandlet::CookOnTheFly( FGuid InstanceId, int32 Port, int32 Timeout, bool bForceClose, const TArray<ITargetPlatform*>& TargetPlatforms)
{
	UE::Cook::FEditorCookHost Host;
	TUniquePtr<UE::Cook::FCookDirector> Cooker = MakeUnique<UE::Cook::FCookDirector>(Host);

	using UE::Cook::ECookInitializationFlags;
	ECookInitializationFlags CookFlags = ECookInitializationFlags::None;
	CookFlags |= bSkipEditorContent ? ECookInitializationFlags::SkipEditorContent : ECookInitializationFlags::None;
	CookFlags |= bUnversioned ? ECookInitializationFlags::Unversioned : ECookInitializationFlags::None;
	CookFlags |= bCookEditorOptional ? ECookInitializationFlags::CookEditorOptional : ECookInitializationFlags::None;
	Cooker->Initialize( UE::Cook::ECookMode::CookOnTheFly, CookFlags );

	UE::Cook::FCookDirector::FCookOnTheFlyStartupOptions CookOnTheFlyStartupOptions;
	CookOnTheFlyStartupOptions.Port = Port;
	CookOnTheFlyStartupOptions.bZenStore = !Switches.Contains(TEXT("SkipZenStore"));
	CookOnTheFlyStartupOptions.bPlatformProtocol = Switches.Contains(TEXT("PlatformProtocol"));
	CookOnTheFlyStartupOptions.TargetPlatforms = TargetPlatforms;

	if (Cooker->StartCookOnTheFly(MoveTemp(CookOnTheFlyStartupOptions)) == false)
	{
		return false;
	}

	FDateTime LastConnectionTime = FDateTime::UtcNow();
	bool bHadConnection = false;

	while (!IsEngineExitRequested())
	{
		uint32 TickResults = Cooker->TickCookOnTheFly(/*TimeSlice =*/MAX_flt,
			ShowProgress ? UE::Cook::ETickFlags::None : UE::Cook::ETickFlags::HideProgressDisplay);
		ConditionalCollectGarbage(TickResults, *Cooker);

		if (!Cooker->HasRemainingWork() && !IsEngineExitRequested())
		{
			// handle server timeout
			if (InstanceId.IsValid() || bForceClose)
			{
				if (Cooker->NumConnections() > 0)
				{
					bHadConnection = true;
					LastConnectionTime = FDateTime::UtcNow();
				}

				if ((FDateTime::UtcNow() - LastConnectionTime) > FTimespan::FromSeconds(Timeout))
				{
					uint32 Result = FMessageDialog::Open(EAppMsgType::YesNo, NSLOCTEXT("UnrealEd", "FileServerIdle", "The file server did not receive any connections in the past 3 minutes. Would you like to shut it down?"));

					if (Result == EAppReturnType::No && !bForceClose)
					{
						LastConnectionTime = FDateTime::UtcNow();
					}
					else
					{
						RequestEngineExit(TEXT("Cook file server idle"));
					}
				}
				else if (bHadConnection && (Cooker->NumConnections() == 0) && bForceClose) // immediately shut down if we previously had a connection and now do not
				{
					RequestEngineExit(TEXT("Cook file server lost last connection"));
				}
			}

			Cooker->WaitForRequests(100 /* timeoutMs */);
		}
	}

	Cooker->ShutdownCookOnTheFly();
	return true;
}

/* UCommandlet interface
 *****************************************************************************/

int32 UCookCommandlet::Main(const FString& CmdLineParams)
{
#if WITH_VERSE_VM
	AutoRTFM::ForTheRuntime::SetAutoRTFMRuntime(AutoRTFM::ForTheRuntime::EAutoRTFMEnabledState::AutoRTFM_Enabled);
#else
	AutoRTFM::ForTheRuntime::SetAutoRTFMRuntime(AutoRTFM::ForTheRuntime::EAutoRTFMEnabledState::AutoRTFM_Disabled);
#endif

	COOK_STAT(DetailedCookStats::CookStartTime = FPlatformTime::Seconds());
	Params = CmdLineParams;
	ParseCommandLine(*Params, Tokens, Switches);

	// The cook never edits individual config layers, so release the per-file static layer command streams
	// that editor builds retain by default for every branch. Branches created before the commandlet mode was
	// known during boot were defaulted to FullReplay; this downgrades them (see FConfigBranch constructor).
	int32 ExplicitConfigReplayMethod;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ConfigReplayMethod="), ExplicitConfigReplayMethod))
	{
		GConfig->DowngradeAllBranchReplayMethods(EBranchReplayMethod::DynamicLayerReplay);
	}

	bCookOnTheFly = Switches.Contains(TEXT("COOKONTHEFLY"));   // Prototype cook-on-the-fly server
	bCookAll = Switches.Contains(TEXT("COOKALL"));   // Cook everything
	bUnversioned = Switches.Contains(TEXT("UNVERSIONED"));   // Save all cooked packages without versions. These are then assumed to be current version on load. This is dangerous but results in smaller patch sizes.
	bCookEditorOptional = Switches.Contains(TEXT("EDITOROPTIONAL")); // Produce the optional editor package data alongside the cooked data.
	bGenerateStreamingInstallManifests = Switches.Contains(TEXT("MANIFESTS"));   // Generate manifests for building streaming install packages
	bSkipEditorContent = Switches.Contains(TEXT("SKIPEDITORCONTENT")); // This won't save out any packages in Engine/Content/Editor*
	bErrorOnEngineContentUse = Switches.Contains(TEXT("ERRORONENGINECONTENTUSE"));
	// Both can be given as -<switch> or as -<switch>=<name of package>.
	auto HasSwitchWithOptionalValue = [this](FStringView SwitchKey) -> bool
	{
		return Switches.ContainsByPredicate([SwitchKey](const FString& Switch) -> bool
			{
				return Switch.StartsWith(SwitchKey)
					&& (Switch.Len() == SwitchKey.Len() || Switch[SwitchKey.Len()] == TEXT('='));
			});
	};
	bCookSinglePackage = HasSwitchWithOptionalValue(TEXTVIEW("cooksinglepackagenorefs"));
	bKeepSinglePackageRefs = HasSwitchWithOptionalValue(TEXTVIEW("cooksinglepackage")); // This is a legacy parameter; it's a minor misnomer since singlepackage implies norefs, but we want to avoiding changing the behavior
	bCookSinglePackage = bCookSinglePackage || bKeepSinglePackageRefs;
	bVerboseCookerWarnings = Switches.Contains(TEXT("verbosecookerwarnings"));
	bPartialGC = Switches.Contains(TEXT("Partialgc"));
	ShowErrorCount = !Switches.Contains(TEXT("DIFFONLY")) && !Switches.Contains(TEXT("NoErrorSummary"));
	ShowProgress = !Switches.Contains(TEXT("DIFFONLY"));
	bFastCook = Switches.Contains(TEXT("FastCook"));

	COOK_STAT(DetailedCookStats::IsCookAll = bCookAll);
	COOK_STAT(DetailedCookStats::IsCookOnTheFly = bCookOnTheFly);
	COOK_STAT(DetailedCookStats::IsFastCook = bFastCook);
	COOK_STAT(DetailedCookStats::IsUnversioned = bUnversioned);

	COOK_STAT(DetailedCookStats::CookProject = FApp::GetProjectName());

	COOK_STAT(FParse::Value(*Params, TEXT("CookCultures="), DetailedCookStats::CookCultures));
	COOK_STAT(FParse::Value(*Params, TEXT("CookLabel="), DetailedCookStats::CookLabel));

	ITargetPlatformManagerModule& TPM = GetTargetPlatformManagerRef();

	if (Switches.Contains(TEXT("ODSC")))
	{
		// ODSC does not cook, so its own commandlet serves it.
		// The strong pointer keeps the object alive across the garbage collections that the server runs.
		TStrongObjectPtr<UODSCServerCommandlet> ODSCServerCommandlet(NewObject<UODSCServerCommandlet>(GetTransientPackage()));
		return ODSCServerCommandlet->Main(CmdLineParams);
	}

	if ( bCookOnTheFly )
	{
		// In cook on the fly, if the user did not provide a targetplatform on the commandline, then we do not intialize any platforms up front; we wait for the first connection.
		// TPM.GetActiveTargetPlatforms defaults to the currently running platform (e.g. Windows, with editor) in the no-target case, so we need to only call GetActiveTargetPlatforms
		// if targetplatform was on the commandline
		FString Unused;
		TArray<ITargetPlatform*> TargetPlatforms;
		if (FParse::Value(FCommandLine::Get(), TEXT("TARGETPLATFORM="), Unused))
		{
			TargetPlatforms = TPM.GetActiveTargetPlatforms();
		}

		// parse instance identifier
		FString InstanceIdString;
		bool bForceClose = Switches.Contains(TEXT("FORCECLOSE"));

		int32 Port = UE::Cook::FCookDirector::FCookOnTheFlyStartupOptions::DefaultPort;
		if (!FParse::Value(*Params, TEXT("port="), Port))
		{
			Port = UE::Cook::FCookDirector::FCookOnTheFlyStartupOptions::DefaultPort;
		}

		FGuid InstanceId;
		if (FParse::Value(*Params, TEXT("InstanceId="), InstanceIdString))
		{
			if (FGuid::Parse(InstanceIdString, InstanceId) && InstanceId.IsValid())
			{
				Port = UE::Cook::FCookDirector::FCookOnTheFlyStartupOptions::AnyPort;
			}
			else
			{
				UE_LOGF(LogCookCommandlet, Warning, "Invalid InstanceId on command line: %ls", *InstanceIdString);
			}
		}

		int32 Timeout = 180;
		if (!FParse::Value(*Params, TEXT("timeout="), Timeout))
		{
			Timeout = 180;
		}

		CookOnTheFly( InstanceId, Port, Timeout, bForceClose, TargetPlatforms);
	}
	else if (Switches.Contains(TEXT("COOKWORKER")))
	{
		CookAsCookWorker();
	}
	else
	{
		CookByTheBook(TPM.GetActiveTargetPlatforms());
	}
	return 0;
}

bool UCookCommandlet::CookByTheBook(const TArray<ITargetPlatform*>& Platforms)
{
	UE::Cook::FEditorCookHost Host;
	return UE::Cook::RunCookByTheBook(Host, Params, Platforms);
}

bool UCookCommandlet::CookAsCookWorker()
{
	UE::Cook::FEditorCookHost Host;
	return UE::Cook::RunCookWorker(Host, Params);
}

void UCookCommandlet::ConditionalCollectGarbage(uint32 TickResults, UE::Cook::FCookDirector& Cooker)
{
	UE::Cook::ConditionalCollectGarbage(TickResults, Cooker, bPartialGC);
}
