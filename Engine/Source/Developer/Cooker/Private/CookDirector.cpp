// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	CookDirector.cpp: handles polite cook requests via network ;)
=============================================================================*/

#include "Cooker/CookDirector.h"

#include "Algo/AllOf.h"
#include "Algo/AnyOf.h"
#include "Algo/Find.h"
#include "Algo/Heapify.h"
#include "Algo/HeapPop.h"
#include "Algo/HeapPush.h"
#include "Algo/HeapRemoveAt.h"
#include "Algo/RandomShuffle.h"
#include "Algo/Sort.h"
#include "Algo/Unique.h"
#include "Async/EventCount.h"
#include "Async/InheritedGuardValue.h"
#include "AssetRegistry/AssetRegistryHelpers.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetRegistry/AssetRegistryState.h"
#include "AssetRegistry/ParallelSort.h"
#include "Async/Async.h"
#include "Async/ParallelFor.h"
#include "Commandlets/AssetRegistryGenerator.h"
#include "Containers/DirectoryTree.h"
#include "Containers/RingBuffer.h"
#include "Containers/StripedSet.h"
#include "Cooker/AsyncIODelete.h"
#include "Cooker/BaseGameAssetRegistry.h"
#include "Cooker/CookActivePackage.h"
#include "Cooker/CookAssetRegistryAccessTracker.h"
#include "Cooker/CookConfigAccessTracker.h"
#include "Cooker/CookCoordinator.h"
#include "Cooker/CookDependency.h"
#include "Cooker/CookDiagnostics.h"
#include "Cooker/CookGarbageCollect.h"
#include "Cooker/CookGenerationHelper.h"
#include "Cooker/CookGlobalDependencies.h"
#include "Cooker/CookImportsChecker.h"
#include "Cooker/CookArtifact.h"
#include "Cooker/CookLogPrivate.h"
#include "Cooker/CookOnTheFlyServerInterface.h"
#include "Cooker/CookPackageData.h"
#include "Cooker/CookPackagePreloader.h"
#include "Cooker/CookPlatformManager.h"
#include "Cooker/CookProfilingPrivate.h"
#include "Cooker/CookRequestCluster.h"
#include "Cooker/CookRequests.h"
#include "Cooker/CookRuntimeDependencyCache.h"
#include "Cooker/CookSandbox.h"
#include "Cooker/CookSavePackage.h"
#include "Cooker/CookSavePackageContext.h"
#include "Cooker/CookInternalsAccess.h"
#include "Cooker/CookTypes.h"
#include "Cooker/CookWorkerClient.h"
#include "Cooker/DiffPackageWriter.h"
#include "Cooker/GlobalCookArtifact.h"
#include "Cooker/ICookHost.h"
#include "Cooker/PackageDigest.h"
#include "Cooker/SelectorFileArtifact.h"
#include "LocalizationCookArtifact.h"
#include "Cooker/IncrementalValidatePackageWriter.h"
#include "Cooker/IoStoreCookOnTheFlyRequestManager.h"
#include "Cooker/LooseCookedPackageWriter.h"
#include "Cooker/MPCollector.h"
#include "Cooker/NetworkFileCookOnTheFlyRequestManager.h"
#include "Cooker/PackageTracker.h"
#include "Cooker/StallDetector.h"
#include "Cooker/ValidationCookArtifact.h"
#include "Cooker/WorkerRequestsLocal.h"
#include "Cooker/WorkerRequestsRemote.h"
#include "CookerSettings.h"
#include "CookMetadata.h"
#include "CookOnTheFlyNetServer.h"
#include "CookPackageSplitter.h"
#include "CoreGlobals.h"
#include "DerivedDataCache.h"
#include "Dom/JsonObject.h"
#include "GenericPlatform/GenericPlatformCrashContext.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTrackerUMR.h"
#include "HAL/MemoryMisc.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformFileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Hash/xxhash.h"
#include "INetworkFileServer.h"
#include "INetworkFileSystemModule.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Common/TargetPlatformSettingsBase.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Internationalization/Culture.h"
#include "Internationalization/PackageLocalizationManager.h"
#include "IPAddress.h"
#include "LayeredCookArtifactView.h"
#include "CookLocalizationChunkDataGenerator.h"
#include "LockFile.h"
#include "Logging/MessageLog.h"
#include "Logging/TokenizedMessage.h"
#include "LooseFilesCookArtifactView.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ConfigUtilities.h"
#include "Misc/CoreDelegates.h"
#include "Misc/DataValidation.h"
#include "Misc/FileHelper.h"
#include "Misc/LocalTimestampDirectoryVisitor.h"
#include "Misc/NetworkVersion.h"
#include "Misc/PackageAccessTrackingOps.h"
#include "Misc/PackageName.h"
#include "Misc/PackagePath.h"
#include "Misc/PathViews.h"
#include "Misc/RedirectCollector.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "PlatformInfo.h"
#include "ProfilingDebugging/CookStats.h"
#include "ProfilingDebugging/PlatformFileTrace.h"
#include "ProfilingDebugging/ResourceSize.h"
#include "ProjectDescriptor.h"
#include "Serialization/ArchiveCountMem.h"
#include "Serialization/ArchiveUObject.h"
#include "Serialization/ArrayReader.h"
#include "Serialization/ArrayWriter.h"
#include "Serialization/CompactBinarySerialization.h"
#include "Serialization/CompactBinaryWriter.h"
#include "Settings/ProjectPackagingSettings.h"
#include "Stats/StatsSystem.h"
#include "String/Find.h"
#include "String/ParseLines.h"
#include "String/ParseTokens.h"
#include "Templates/GuardValueAccessors.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/ArchiveCookContext.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/LinkerLoad.h"
#include "UObject/LinkerLoadImportBehavior.h"
#include "UObject/MetaData.h"
#include "UObject/ObjectSaveContext.h"
#include "Tasks/TickingPipe.h"
#include "UObject/Package.h"
#include "UObject/ReferenceChainSearch.h"
#include "UObject/SavePackage.h"
#include "UObject/SavePackageInternal.h"
#include "UObject/UObjectIterator.h"
#include "UserGeneratedContentLocalization.h"
#include "ZenCookArtifactView.h"
#include "ZenStoreWriter.h"

#define LOCTEXT_NAMESPACE "Cooker"

LLM_DEFINE_TAG(Cooker);

int32 GCookProgressDisplay = (int32)ECookProgressDisplayMode::RemainingPackages;
static FAutoConsoleVariableRef CVarCookDisplayMode(
	TEXT("cook.displaymode"),
	GCookProgressDisplay,
	TEXT("Controls the display for cooker logging of packages:\n")
	TEXT("  0: No display\n")
	TEXT("  1: Display the Count of packages remaining\n")
	TEXT("  2: Display each package by Name\n")
	TEXT("  3: Display Names and Count\n")
	TEXT("  4: Display the Instigator of each package\n")
	TEXT("  5: Display Instigators and Count\n")
	TEXT("  6: Display Instigators and Names\n")
	TEXT("  7: Display Instigators and Names and Count\n"),
	ECVF_Default);

float GCookProgressUpdateTime = 2.0f;
static FAutoConsoleVariableRef CVarCookDisplayUpdateTime(
	TEXT("cook.display.updatetime"),
	GCookProgressUpdateTime,
	TEXT("Controls the time before the cooker will send a new progress message.\n"),
	ECVF_Default);

float GCookProgressDiagnosticTime = 30.0f;
static FAutoConsoleVariableRef CVarCookDisplayDiagnosticTime(
	TEXT("Cook.display.diagnostictime"),
	GCookProgressDiagnosticTime,
	TEXT("Controls the time between cooker diagnostics messages.\n"),
	ECVF_Default);

float GCookProgressRepeatTime = 5.0f;
static FAutoConsoleVariableRef CVarCookDisplayRepeatTime(
	TEXT("cook.display.repeattime"),
	GCookProgressRepeatTime,
	TEXT("Controls the time before the cooker will repeat the same progress message.\n"),
	ECVF_Default);

float GCookProgressRetryBusyTime = 0.01f;
static FAutoConsoleVariableRef CVarCookRetryBusyTime(
	TEXT("Cook.retrybusytime"),
	GCookProgressRetryBusyTime,
	TEXT("Controls the time between retry attempts at save and load when the save and load queues are busy and there is no other work to do.\n"),
	ECVF_Default);

float GCookProgressWarnBusyTime = 120.0f;
static FAutoConsoleVariableRef CVarCookDisplayWarnBusyTime(
	TEXT("Cook.display.warnbusytime"),
	GCookProgressWarnBusyTime,
	TEXT("Controls the time before the cooker will issue a warning that there is a deadlock in a busy queue.\n"),
	ECVF_Default);

static int32 GCookTimeCVarControl = 0;
static FAutoConsoleVariableRef CVarCookTimeCVarControl(
	TEXT("cook.cvarcontrol"),
	GCookTimeCVarControl,
	TEXT("Controls how cvars for other platforms are managed during cooking:\n"
		"0: Completely disabled\n"
		"1: Redirects CVars for the cooking platform to the cooking DP\n"
		"2: Performs mode 1, and will also update the active value of any CVar flagged with ECVF_Preview to match the platform/DP value\n"
		"2: Same as mode 2, except it will update ALL CVars, not just ECVF_Preview CVars\n"
		"NOTE: CURRENTLY any non-zero mode will also enable redirecting a ShaderPlatform to the cooking platform"),
	ECVF_Default);


namespace UE::Cook
{

////////////////////////////////////////////////////////////////
/// Cook on the fly server
///////////////////////////////////////////////////////////////
// Keep the old behavior of cooking all by default until we implement good feedback in the editor about the missing setting
static bool bCookAllByDefault = true;
static FAutoConsoleVariableRef CookAllByDefaultCVar(
	TEXT("Cook.CookAllByDefault"),
	bCookAllByDefault,
	TEXT("When FilesInPath is empty. Cook all packages by default."));

/**
 * Frees the read buffers held by Package's linker. FlushCache only drops buffers; the linker stays attached and a later
 * read (lazy bulk data, lazily created exports) reissues the file read and gets the same bytes. Skipped while any load
 * is in progress on this thread so an EndLoad in flight keeps its buffers until it flushes them itself.
 */
static void FlushPackageLoaderCache(UPackage* Package)
{
	if (!Package || !IsInGameThread() || IsLoading())
	{
		return;
	}
	if (FLinkerLoad* Linker = Package->GetLinker())
	{
		Linker->FlushCache();
	}
}

static bool bAllowMultithreadedSave = false;
static FAutoConsoleVariableRef AllowMultithreadedSaveCVar(
	TEXT("Cook.AllowMultithreadedSave"),
	bAllowMultithreadedSave,
	TEXT("When enabled, some part of the save will be multithreaded."));

static bool bDLCReportExternalGenerators = true;
static FAutoConsoleVariableRef DLCReportExternalGeneratorsCVar(
	TEXT("Cook.DLC.ReportExternalGenerators"),
	bDLCReportExternalGenerators,
	TEXT("In a plugin-only DLC cook, ask the CookPackageSplitters for the generators outside of the plugin that packages in ")
	TEXT("the plugin need (ICookPackageSplitter::ReportExternalGenerators), and split those generators when the packages ")
	TEXT("are cooked. When disabled, generators outside of the plugin are not cooked."));

/**
 * Collect the external generators reported by ReportExternalGenerators into OutExternalGenerators, without duplicates.
 * Generators that do not exist are not added; they are added to OutMissingGenerators, unique and sorted.
 * Nothing is reported if !bEnabled.
 */
static void CollectExternalGenerators(bool bEnabled,
	TFunctionRef<void(TMultiMap<FName, FName>&)> ReportExternalGenerators,
	TFunctionRef<bool(FName)> DoesGeneratorExist,
	TMultiMap<FName, FName>& OutExternalGenerators, TArray<FName>& OutMissingGenerators)
{
	OutExternalGenerators.Reset();
	OutMissingGenerators.Reset();
	if (!bEnabled)
	{
		return;
	}

	TMultiMap<FName, FName> Reported;
	ReportExternalGenerators(Reported);
	TMap<FName, bool> GeneratorExists;
	for (const TPair<FName, FName>& Pair : Reported)
	{
		bool* bExists = GeneratorExists.Find(Pair.Value);
		if (!bExists)
		{
			bExists = &GeneratorExists.Add(Pair.Value, DoesGeneratorExist(Pair.Value));
		}
		if (*bExists)
		{
			OutExternalGenerators.AddUnique(Pair.Key, Pair.Value);
		}
	}
	for (const TPair<FName, bool>& Pair : GeneratorExists)
	{
		if (!Pair.Value)
		{
			OutMissingGenerators.Add(Pair.Key);
		}
	}
	Algo::Sort(OutMissingGenerators, FNameLexicalLess());
}

/* helper structs functions
 *****************************************************************************/

static void ConditionalWaitOnCommandFile(FStringView GateName, TFunctionRef<void (const TCHAR*, int32)> CommandHandler = [](const TCHAR*, int32){});

static void WritePreContentInitEndSignal();

/**
 * Uses the FMessageLog to log a message
 * 
 * @param Message to log
 * @param Severity of the message
 */
void LogCookerMessage( const FString& MessageText, EMessageSeverity::Type Severity)
{
	FMessageLog MessageLog("LogCook");

	TSharedRef<FTokenizedMessage> Message = FTokenizedMessage::Create(Severity);

	Message->AddToken( FTextToken::Create( FText::FromString(MessageText) ) );
	MessageLog.AddMessage(Message);

	MessageLog.Notify(FText(), EMessageSeverity::Warning, false);
}

template <typename FunctionType, typename... ArgTypes>
static void CallArtifacts(const FCookDirector& Cooker, FunctionType Function, ArgTypes&&... Args)
{
	Cooker.ForEachArtifact([&](ICookArtifact& Artifact) { (Artifact.*Function)(Args...); });
}

//////////////////////////////////////////////////////////////////////////
// Cook on the fly server interface adapter

class FCookDirector::FCookOnTheFlyServerInterface final
	: public ICookOnTheFlyServer
{
public:
	FCookOnTheFlyServerInterface(FCookDirector& InCooker)
		: Cooker(InCooker)
	{
	}

	virtual ~FCookOnTheFlyServerInterface()
	{
	}

	virtual FString GetSandboxDirectory() const override
	{
		return Cooker.SandboxFile->GetSandboxDirectory();
	}

	virtual const ITargetPlatform* AddPlatform(FName PlatformName, bool& bOutAlreadyInitialized) override
	{
		FPlatformManager::FReadScopeLock PlatformScopeLock(Cooker.PlatformManager->ReadLockPlatforms());
		const ITargetPlatform* TargetPlatform = AddPlatformInternal(PlatformName);
		if (!TargetPlatform)
		{
			UE_CLOGF(!IsEngineExitRequested(), LogCook, Warning, "Trying to add invalid platform '%ls' on the fly", *PlatformName.ToString());
			bOutAlreadyInitialized = false;
			return nullptr;
		}

		bOutAlreadyInitialized = Cooker.PlatformManager->HasSessionPlatform(TargetPlatform);
		Cooker.PlatformManager->AddRefCookOnTheFlyPlatform(PlatformName, Cooker);

		return TargetPlatform;
	}

	virtual void RemovePlatform(FName PlatformName) override
	{
		FPlatformManager::FReadScopeLock PlatformScopeLock(Cooker.PlatformManager->ReadLockPlatforms());
		Cooker.PlatformManager->ReleaseCookOnTheFlyPlatform(PlatformName);
	}

	virtual bool IsSchedulerThread() const override
	{
		return IsInGameThread();
	}

	virtual void GetUnsolicitedFiles(const FName& PlatformName, const FString& Filename, const bool bIsCookable, TArray<FString>& OutUnsolicitedFiles) override
	{
		FPlatformManager::FReadScopeLock PlatformsScopeLock(Cooker.PlatformManager->ReadLockPlatforms());
		const ITargetPlatform* TargetPlatform = AddPlatformInternal(PlatformName);
		if (!TargetPlatform)
		{
			UE_LOGF(LogCook, Warning, "Trying to get unsolicited files on the fly for an invalid platform '%ls'",
					*PlatformName.ToString());
			return;
		}
		Cooker.GetCookOnTheFlyUnsolicitedFiles(TargetPlatform, PlatformName.ToString(), OutUnsolicitedFiles, Filename, bIsCookable);
	}

	virtual bool EnqueueCookRequest(FCookPackageRequest CookPackageRequest) override
	{
		FPlatformManager::FReadScopeLock PlatformsScopeLock(Cooker.PlatformManager->ReadLockPlatforms());
		const ITargetPlatform* TargetPlatform = AddPlatformInternal(CookPackageRequest.PlatformName);
		if (!TargetPlatform)
		{
			UE_LOGF(LogCook, Warning, "Trying to cook package on the fly for invalid platform '%ls'",
					*CookPackageRequest.PlatformName.ToString());
			return false;
		}

		FName StandardFileName(*FPaths::CreateStandardFilename(CookPackageRequest.Filename));
		UE_LOGF(LogCook, Verbose, "Enqueing cook request, Filename='%ls', Platform='%ls'", *CookPackageRequest.Filename, *CookPackageRequest.PlatformName.ToString());
		FFilePlatformRequest Request(StandardFileName, EInstigator::CookOnTheFly, TargetPlatform, MoveTemp(CookPackageRequest.CompletionCallback));
		Request.SetUrgent(true);
		Cooker.WorkerRequests->AddCookOnTheFlyRequest(MoveTemp(Request));

		return true;
	};

	virtual void MarkPackageDirty(const FName& PackageName) override
	{
		Cooker.WorkerRequests->AddCookOnTheFlyCallback([this, PackageName]()
			{
				FPackageData* PackageData = Cooker.PackageDatas->FindPackageDataByPackageName(PackageName);
				if (!PackageData)
				{
					return;
				}
				if (PackageData->IsInProgress())
				{
					return;
				}
				if (!PackageData->HasAnyCookedPlatform())
				{
					return;
				}
				PackageData->ClearCookResults();
			});
	}

	virtual ICookedPackageWriter& GetPackageWriter(const ITargetPlatform* TargetPlatform) override
	{
		return GetPackageWriterInternal(TargetPlatform);
	}

private:

	const ITargetPlatform* AddPlatformInternal(const FName& PlatformName)
	{
		const FPlatformData* PlatformData = Cooker.PlatformManager->GetPlatformDataByName(PlatformName);
		if (!PlatformData)
		{
			UE_LOGF(LogCook, Warning, "Target platform %ls wasn't found.", *PlatformName.ToString());
			return nullptr;
		}

		ITargetPlatform* TargetPlatform = PlatformData->TargetPlatform;

		if (PlatformData->bIsSandboxInitialized)
		{
			return TargetPlatform;
		}

		if (IsInGameThread())
		{
			Cooker.AddCookOnTheFlyPlatformFromGameThread(TargetPlatform);
			return TargetPlatform;
		}

		// This runs on a connection thread. Once exit has been requested the game thread no longer services these
		// callbacks, and shutdown has to be able to join this thread, so never wait on a callback that cannot run.
		if (IsEngineExitRequested())
		{
			return nullptr;
		}

		struct FAddPlatformRequest
		{
			FEventRef Completed;
			ITargetPlatform* TargetPlatform = nullptr;
		};
		// Heap state, because the wait below can give up while the callback is still queued.
		TSharedRef<FAddPlatformRequest> Request = MakeShared<FAddPlatformRequest>();
		Request->TargetPlatform = TargetPlatform;
		Cooker.WorkerRequests->AddCookOnTheFlyCallback([this, Request]()
			{
				Cooker.AddCookOnTheFlyPlatformFromGameThread(Request->TargetPlatform);
				Request->Completed->Trigger();
			});

		while (!Request->Completed->Wait(100))
		{
			if (IsEngineExitRequested())
			{
				return nullptr;
			}
		}
		return TargetPlatform;
	}

	ICookedPackageWriter& GetPackageWriterInternal(const ITargetPlatform* TargetPlatform)
	{
		if (IsInGameThread())
		{
			return Cooker.FindOrCreatePackageWriter(TargetPlatform);
		}

		FEventRef Event;
		ICookedPackageWriter* PackageWriter = nullptr;
		Cooker.WorkerRequests->AddCookOnTheFlyCallback([this, &Event, &TargetPlatform, &PackageWriter]()
			{
				PackageWriter = &Cooker.FindOrCreatePackageWriter(TargetPlatform);
				check(PackageWriter);
				Event->Trigger();
			});

		Event->Wait();
		return *PackageWriter;
	}
	FCookDirector& Cooker;
};

/* FCookDirector functions
 *****************************************************************************/

FCookDirector::FCookDirector(ICookHost& InHost, FCookEnvironment InEnvironment)
	: Host(InHost),
	Environment(MoveTemp(InEnvironment)),
	CurrentCookMode(ECookMode::CookOnTheFly),
	CookFlags(ECookInitializationFlags::None),
	AssetRegistry(nullptr)
{
}

FCookDirector::~FCookDirector()
{
	// PackageDatas is only valid if Initialize was called.
	if (PackageDatas.IsValid())
	{
		UE::CookAssetRegistryAccessTracker::FCookAssetRegistryAccessTracker::Get().Shutdown();
	}

	ShutdownCookOnTheFly();

	ClearPackageStoreContexts();

	FCoreDelegates::TSOnFConfigCreated().RemoveAll(this);
	FCoreDelegates::TSOnFConfigDeleted().RemoveAll(this);
	FCoreUObjectDelegates::GetPreGarbageCollectDelegate().RemoveAll(this);
	FCoreUObjectDelegates::GetPostGarbageCollect().RemoveAll(this);
	FCoreUObjectDelegates::PackageCreatedForLoad.RemoveAll(this);
	GetTargetPlatformManager()->GetOnTargetPlatformsInvalidatedDelegate().RemoveAll(this);

	// PackageDatas uses *this from its destructor; destruct it before we destruct anything it can depend on.
	PackageDatas.Reset();

	FBaseGameAssetRegistry::ClearGlobalPreloads();
}

bool FCookDirector::StartCookOnTheFly(FCookOnTheFlyStartupOptions InCookOnTheFlyOptions)
{
	CallArtifacts(*this, &ICookArtifact::OnStartCookOnTheFly);

	LLM_SCOPE_BYTAG(Cooker);
#if WITH_COTF
	check(IsCookOnTheFlyMode());
	//GetDerivedDataCacheRef().WaitForQuiescence(false);

#if PROFILE_NETWORK
	NetworkRequestEvent = FPlatformProcess::GetSynchEventFromPool();
#endif

	FBeginCookContext BeginContext = CreateBeginCookOnTheFlyContext(InCookOnTheFlyOptions);
	CreateSandboxFile(BeginContext);

	CookOnTheFlyServerInterface = MakeUnique<FCookDirector::FCookOnTheFlyServerInterface>(*this);
	WorkerRequests->InitializeCookOnTheFly();

	// Precreate the map of all possible target platforms so we can access the collection of existing platforms in a threadsafe manner
	// Each PlatformData in the map will be uninitialized until we call AddCookOnTheFlyPlatform for the platform
	ITargetPlatformManagerModule& TPM = GetTargetPlatformManagerRef();
	for (const ITargetPlatform* TargetPlatform : TPM.GetTargetPlatforms())
	{
		PlatformManager->CreatePlatformData(*this, TargetPlatform);
	}
	PlatformManager->SetArePlatformsPrepopulated(true);

	LoadBeginCookConfigSettings(BeginContext);

	GRedirectCollector.OnStartupPackageLoadComplete();

	for (ITargetPlatform* TargetPlatform : InCookOnTheFlyOptions.TargetPlatforms)
	{
		AddCookOnTheFlyPlatformFromGameThread(TargetPlatform);
	}

	UE_LOGF(LogCook, Display, "Starting '%ls' cook-on-the-fly server",
		IsUsingZenStore() ? TEXT("Zen") : TEXT("Network File"));

	FCookOnTheFlyNetworkServerOptions NetworkServerOptions;
	NetworkServerOptions.Protocol = CookOnTheFlyOptions->bPlatformProtocol ? ECookOnTheFlyNetworkServerProtocol::Platform : ECookOnTheFlyNetworkServerProtocol::Tcp;
	NetworkServerOptions.Port = CookOnTheFlyOptions->Port;
	if (!InCookOnTheFlyOptions.TargetPlatforms.IsEmpty())
	{
		NetworkServerOptions.TargetPlatforms = InCookOnTheFlyOptions.TargetPlatforms;
	}
	else
	{
		NetworkServerOptions.TargetPlatforms = TPM.GetTargetPlatforms();
	}

	ICookOnTheFlyNetworkServerModule& CookOnTheFlyNetworkServerModule = FModuleManager::LoadModuleChecked<ICookOnTheFlyNetworkServerModule>(TEXT("CookOnTheFlyNetServer"));
	CookOnTheFlyNetworkServer = CookOnTheFlyNetworkServerModule.CreateServer(NetworkServerOptions);

	CookOnTheFlyNetworkServer->OnClientConnected().AddLambda([this](ICookOnTheFlyClientConnection& Connection)
		{
			if (Connection.GetTargetPlatform())
			{
				bool bAlreadyInitialized = false;
				CookOnTheFlyServerInterface->AddPlatform(Connection.GetPlatformName(), bAlreadyInitialized);
			}
		});

	CallArtifacts(*this, &ICookArtifact::OnCookOnTheFlyNetworkServerCreated);

	if (IsUsingZenStore())
	{
		CookOnTheFlyRequestManager = MakeIoStoreCookOnTheFlyRequestManager(*CookOnTheFlyServerInterface, AssetRegistry, CookOnTheFlyNetworkServer.ToSharedRef());
	}
	else
	{
		CookOnTheFlyRequestManager = MakeNetworkFileCookOnTheFlyRequestManager(*CookOnTheFlyServerInterface, CookOnTheFlyNetworkServer.ToSharedRef());
	}

	if (CookOnTheFlyNetworkServer->Start())
	{
		TArray<TSharedPtr<FInternetAddr>> ListenAddresses;
		if (!CookOnTheFlyNetworkServer->GetAddressList(ListenAddresses))
		{
			UE_LOGF(LogCook, Fatal, "Unable to get any ListenAddresses for Unreal Network file server!");
		}

		if (ListenAddresses.Num() > 0)
		{
			UE_LOGF(LogCook, Display, "Unreal Network File Server is ready for client connections on %ls!", *ListenAddresses[0]->ToString(true));
		}
	}
	else
	{
		UE_LOGF(LogCook, Fatal, "Failed starting Unreal Network file server!");
	}
	InitializePollables();

	const bool bInitialized = CookOnTheFlyRequestManager->Initialize();

	BroadcastCookStarted();

	return bInitialized;
#else
	return false;
#endif
}

/** Target platforms read their [TargetPlatformCustomConfig] CustomConfig only when created, for the -TargetPlatform platforms */
static void WarnAboutUnappliedTargetCustomConfigs(TConstArrayView<ITargetPlatform*> TargetPlatforms)
{
	for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
	{
		const FString CustomConfig = UE::TargetPlatform::GetUnappliedTargetCustomConfig(*TargetPlatform);
		if (!CustomConfig.IsEmpty())
		{
			UE_LOGF(LogCook, Warning, "Cooking %ls without its CustomConfig %ls, which is applied only to platforms given by -TargetPlatform when the process starts.",
				*TargetPlatform->PlatformName(), *CustomConfig);
		}
	}
}

void FCookDirector::AddCookOnTheFlyPlatformFromGameThread(ITargetPlatform* TargetPlatform)
{
	FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
	check(PlatformData != nullptr); // should have been checked by the caller
	if (PlatformData->bIsSandboxInitialized)
	{
		return;
	}

	FBeginCookContext BeginContext = CreateAddPlatformContext(TargetPlatform);
	WarnAboutUnappliedTargetCustomConfigs(BeginContext.TargetPlatforms);

	// Initialize systems and settings that the rest of AddCookOnTheFlyPlatformFromGameThread depends on
	// Functions in this section are ordered and can depend on the functions before them
	FindOrCreateSaveContexts(BeginContext.TargetPlatforms);
	LoadBeginCookIncrementalFlags(BeginContext);

	// Initialize systems referenced by later stages or that need to start early for async performance
	// Functions in this section must not need to read/write the SandboxDirectory or MemoryCookedPackages
	// Functions in this section are not dependent upon each other and can be ordered arbitrarily or for async performance
	RefreshPlatformAssetRegistries(BeginContext.TargetPlatforms);

	// Clear the sandbox directory, or preserve it and populate incremental cooks
	// Clear in-memory CookedPackages, or preserve them and cook incrementally in-process
	BeginCookSandbox(BeginContext);

	// Initialize systems that need to write files to the sandbox directory, for consumption later in AddCookOnTheFlyPlatformFromGameThread
	// Functions in this section are not dependent upon each other and can be ordered arbitrarily or for async performance
	CallArtifacts(*this, &ICookArtifact::OnBeginCookOnTheFly, BeginContext);
	// SaveAssetRegistry is done in CookByTheBookFinished for CBTB, but we need at the start of CookOnTheFly to send
	// as startup information to connecting clients
	// We copy the data from the global AssetRegistry since we don't have the up to date data from AssetRegistry
	// saves yet. 
	PlatformData->RegistryGenerator->InitializeAssetRegistryForCookOnTheFly(
		PlatformData->AssetRegistryDevelopmentSaveOptions);
	PlatformData->RegistryGenerator->SaveAssetRegistry(GetSandboxAssetRegistryFilename(), true, false,
		TSet<FName>(), PlatformData->AssetRegistryDevelopmentSaveOptions);
	// Clients read the development asset registry as soon as they connect, so wait for its write here.
	PlatformData->RegistryGenerator->FinishSavingDevelopmentAssetRegistry();

	// Initialize systems that nothing in AddCookOnTheFlyPlatformFromGameThread references
	// Functions in this section are not dependent upon each other and can be ordered arbitrarily or for async performance
	BeginCookPackageWriters(BeginContext);
}

void FCookDirector::StartCookOnTheFlySessionFromGameThread(ITargetPlatform* TargetPlatform)
{
	const bool bIsFirstPlatform = PlatformManager->GetNumSessionPlatforms() == 0;
	if (bIsFirstPlatform)
	{
		InitializeSession();
	}
	PlatformManager->AddSessionPlatform(*this, TargetPlatform);

	CalculateGlobalDependenciesHashes();

	TargetPlatform->InitializeForCook();
	ResetCook({ TPair<const ITargetPlatform*,bool>{TargetPlatform, true /* bResetResults */} });

	// Block on the AssetRegistry as late as possible (e.g. here, when the session starts). This is mostly for startup
	// performance, but it would also break behavior if we tried to do it during EngineStartup, because it needs all
	// plugins loaded.
	BlockOnAssetRegistry(TConstArrayView<FString>());
	FAssetRegistryGenerator::UpdateAssetManagerDatabase(Host.GetAssetRegistryGeneratorHost(), *this);

	if (bIsFirstPlatform)
	{
		FDelegates::ConfigureCookSession.Broadcast(*this);
	}

	if (CookOnTheFlyRequestManager)
	{
		FName PlatformName(*TargetPlatform->PlatformName());
		CookOnTheFlyRequestManager->OnSessionStarted(PlatformName, bFirstCookInThisProcess);
	}
}

void FCookDirector::OnTargetPlatformsInvalidated()
{
	check(IsInGameThread());
	TMap<ITargetPlatform*, ITargetPlatform*> Remap = PlatformManager->RemapTargetPlatforms();

	PackageDatas->RemapTargetPlatforms(Remap);
	PackageTracker->RemapTargetPlatforms(Remap);
	WorkerRequests->RemapTargetPlatforms(Remap);
	for (TUniquePtr<FRequestCluster>& Cluster : PackageDatas->GetRequestQueue().GetRequestClusters())
	{
		Cluster->RemapTargetPlatforms(Remap);
	}
	for (FDiscoveryQueueElement& Element : PackageDatas->GetRequestQueue().GetDiscoveryQueue())
	{
		Element.ReachablePlatforms.RemapTargetPlatforms(Remap);
	}

	if (PlatformManager->GetArePlatformsPrepopulated())
	{
		for (const ITargetPlatform* TargetPlatform : GetTargetPlatformManager()->GetTargetPlatforms())
		{
			PlatformManager->CreatePlatformData(*this, TargetPlatform);
		}
	}
}

} // namespace UE::Cook

/*----------------------------------------------------------------------------
	FArchiveFindReferences.
----------------------------------------------------------------------------*/
/**
 * Archive for gathering all the object references to other objects
 */
class FArchiveFindReferences : public FArchiveUObject
{
private:
	/**
	 * I/O function.  Called when an object reference is encountered.
	 *
	 * @param	Obj		a pointer to the object that was encountered
	 */
	FArchive& operator<<( UObject*& Obj ) override
	{
		if( Obj )
		{
			FoundObject( Obj );
		}
		return *this;
	}

	virtual FArchive& operator<< (struct FSoftObjectPtr& Value) override
	{
		if ( Value.Get() )
		{
			Value.Get()->Serialize( *this );
		}
		return *this;
	}
	virtual FArchive& operator<< (struct FSoftObjectPath& Value) override
	{
		if ( Value.ResolveObject() )
		{
			Value.ResolveObject()->Serialize( *this );
		}
		return *this;
	}


	void FoundObject( UObject* Object )
	{
		if ( RootSet.Find(Object) == NULL )
		{
			if ( Exclude.Find(Object) == INDEX_NONE )
			{
				// remove this check later because don't want this happening in development builds
				//check(RootSetArray.Find(Object)==INDEX_NONE);

				RootSetArray.Add( Object );
				RootSet.Add(Object);
				Found.Add(Object);
			}
		}
	}


	/**
	 * list of Outers to ignore;  any objects encountered that have one of
	 * these objects as an Outer will also be ignored
	 */
	TArray<UObject*> &Exclude;

	/** list of objects that have been found */
	TSet<UObject*> &Found;
	
	/** the objects to display references to */
	TArray<UObject*> RootSetArray;
	/** Reflection of the rootsetarray */
	TSet<UObject*> RootSet;

public:

	/**
	 * Constructor
	 * 
	 * @param	inOutputAr		archive to use for logging results
	 * @param	inOuter			only consider objects that do not have this object as its Outer
	 * @param	inSource		object to show references for
	 * @param	inExclude		list of objects that should be ignored if encountered while serializing SourceObject
	 */
	FArchiveFindReferences( TSet<UObject*> InRootSet, TSet<UObject*> &inFound, TArray<UObject*> &inExclude )
		: Exclude(inExclude)
		, Found(inFound)
		, RootSet(InRootSet)
	{
		ArIsObjectReferenceCollector = true;
		this->SetIsSaving(true);

		for ( UObject* Object : RootSet )
		{
			RootSetArray.Add( Object );
		}
		
		// loop through all the objects in the root set and serialize them
		for ( int RootIndex = 0; RootIndex < RootSetArray.Num(); ++RootIndex )
		{
			UObject* SourceObject = RootSetArray[RootIndex];

			// quick sanity check
			check(SourceObject);
			check(SourceObject->IsValidLowLevel());

			SourceObject->Serialize( *this );
		}

	}

	/**
	 * Returns the name of the Archive.  Useful for getting the name of the package a struct or object
	 * is in when a loading error occurs.
	 *
	 * This is overridden for the specific Archive Types
	 **/
	virtual FString GetArchiveName() const override { return TEXT("FArchiveFindReferences"); }
};

namespace UE::Cook
{

void FCookDirector::GetDependentPackages(const TSet<UPackage*>& RootPackages, TSet<FName>& FoundPackages)
{
	TSet<FName> RootPackageFNames;
	for (const UPackage* RootPackage : RootPackages)
	{
		RootPackageFNames.Add(RootPackage->GetFName());
	}


	GetDependentPackages(RootPackageFNames, FoundPackages);

}


void FCookDirector::GetDependentPackages( const TSet<FName>& RootPackages, TSet<FName>& FoundPackages )
{
	TArray<FName> FoundPackagesArray;
	for (const FName& RootPackage : RootPackages)
	{
		FoundPackagesArray.Add(RootPackage);
		FoundPackages.Add(RootPackage);
	}

	int FoundPackagesCounter = 0;
	while ( FoundPackagesCounter < FoundPackagesArray.Num() )
	{
		TArray<FName> PackageDependencies;
		if (AssetRegistry->GetDependencies(FoundPackagesArray[FoundPackagesCounter], PackageDependencies, UE::AssetRegistry::EDependencyCategory::Package) == false)
		{
			UE_LOGF(LogCook, Error, "Unable to find package %ls in asset registry.  Can't generate cooked asset registry", *FoundPackagesArray[FoundPackagesCounter].ToString());
		}
		++FoundPackagesCounter;
		for ( const FName& OriginalPackageDependency : PackageDependencies )
		{
			// check(PackageDependency.ToString().StartsWith(TEXT("/")));
			FName PackageDependency = OriginalPackageDependency;
			FString PackageDependencyString = PackageDependency.ToString();

			FText OutReason;
			const bool bIncludeReadOnlyRoots = true; // Dependency packages are often script packages (read-only)
			if (!FPackageName::IsValidLongPackageName(PackageDependencyString, bIncludeReadOnlyRoots, &OutReason))
			{
				const FText FailMessage = FText::Format(LOCTEXT("UnableToGeneratePackageName", "Unable to generate long package name for {0}. {1}"),
					FText::FromString(PackageDependencyString), OutReason);

				LogCookerMessage(FailMessage.ToString(), EMessageSeverity::Warning);
				continue;
			}
			else if (FPackageName::IsScriptPackage(PackageDependencyString) || FPackageName::IsMemoryPackage(PackageDependencyString))
			{
				continue;
			}

			if ( FoundPackages.Contains(PackageDependency) == false )
			{
				FoundPackages.Add(PackageDependency);
				FoundPackagesArray.Add( PackageDependency );
			}
		}
	}

}

bool FCookDirector::ContainsMap(const FName& PackageName) const
{
	TArray<FAssetData> Assets;
	ensure(AssetRegistry->GetAssetsByPackageName(PackageName, Assets, true /* IncludeOnlyDiskAssets */));

	for (const FAssetData& Asset : Assets)
	{
		UClass* AssetClass = Asset.GetClass();
		if (Host.IsMapClass(AssetClass))
		{
			return true;
		}
	}
	return false;
}

bool FCookDirector::IsCookByTheBookMode() const
{
	return UE::Cook::IsCookByTheBookMode(CurrentCookMode);
}

bool FCookDirector::IsCoordinatorCookByTheBook() const
{
	return UE::Cook::IsCookByTheBookMode(CoordinatorCookMode);
}

bool FCookDirector::IsUsingZenStore() const
{
	return bZenStore;
}

bool FCookDirector::HasOplogAttachments() const
{
	return bZenStore || Environment.CreatePackageWriter;
}

bool FCookDirector::IsUsingIoStore() const
{
	const UProjectPackagingSettings* const PackagingSettings = GetDefault<UProjectPackagingSettings>();
	return PackagingSettings->bUseIoStore;
}

bool FCookDirector::IsCookOnTheFlyMode() const
{
	return UE::Cook::IsCookOnTheFlyMode(CurrentCookMode);
}

bool FCookDirector::IsCoordinatorCookOnTheFly() const
{
	return UE::Cook::IsCookOnTheFlyMode(CoordinatorCookMode);
}

bool FCookDirector::IsCookWorkerMode() const
{
	return UE::Cook::IsCookWorkerMode(CurrentCookMode);
}

ECookPhase FCookDirector::GetCookPhase() const
{
	return !bKickedBuildDependencies ? ECookPhase::Cook : ECookPhase::BuildDependencies;
}

void FCookDirector::SetCookPhase(ECookPhase TargetPhase)
{
	switch (TargetPhase)
	{
	case ECookPhase::Cook:
		bKickedBuildDependencies = false;
		break;
	case ECookPhase::BuildDependencies:
		bKickedBuildDependencies = true;
		break;
	default:
		checkNoEntry();
		break;
	}
}

bool FCookDirector::IsUsingLegacyCookOnTheFlyScheduling() const
{
	return CookOnTheFlyRequestManager && CookOnTheFlyRequestManager->ShouldUseLegacyScheduling();
}

bool FCookDirector::IsCreatingReleaseVersion()
{
	return !CookByTheBookOptions->CreateReleaseVersion.IsEmpty();
}

bool FCookDirector::IsCookingDLC() const
{
	// we are cooking DLC when the DLC name is setup
	return !CookByTheBookOptions->DlcName.IsEmpty();
}

bool FCookDirector::IsCookingDLCPluginOnly() const
{
	return IsCookingDLC() && CookByTheBookOptions->bDlcPluginOnly;
}

bool FCookDirector::IsCookingAgainstFixedBase() const
{
	return IsCookingDLC() && CookByTheBookOptions->bCookAgainstFixedBase;
}

bool FCookDirector::ShouldPopulateFullAssetRegistry() const
{
	return IsCookWorkerMode() || !IsCookingDLC() || CookByTheBookOptions->bDlcLoadMainAssetRegistry;
}

FString FCookDirector::GetBaseDirectoryForDLC() const
{
	TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(CookByTheBookOptions->DlcName);
	if (Plugin.IsValid())
	{
		return Plugin->GetBaseDir();
	}

	return FPaths::ProjectPluginsDir() / CookByTheBookOptions->DlcName;
}

FString FCookDirector::GetMountedAssetPathForDLC() const
{
	return GetMountedAssetPathForPlugin(CookByTheBookOptions->DlcName);
}

FString FCookDirector::GetMountedAssetPathForPlugin(const FString& InPluginName)
{
	TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(InPluginName);
	if (Plugin.IsValid())
	{
		return Plugin->GetMountedAssetPath();
	}

	return FString::Printf(TEXT("/%s/"), *InPluginName);
}

FString FCookDirector::GetContentDirectoryForDLC() const
{
	return GetBaseDirectoryForDLC() / TEXT("Content");
}

FString FCookDirector::GetMetadataDirectory() const
{
	FString ProjectOrPluginRoot = !IsCookingDLC() ? FPaths::ProjectDir() : GetBaseDirectoryForDLC();
	return ProjectOrPluginRoot / TEXT("Metadata");
}

} // namespace UE::Cook

COREUOBJECT_API extern void SetOutputCookingWarnings(bool bValue);
COREUOBJECT_API extern bool GetOutputCookingWarnings();

namespace UE::Cook
{

void FCookDirector::WaitForRequests(int TimeoutMs)
{
	WorkerRequests->WaitForCookOnTheFlyEvents(TimeoutMs);
}

bool FCookDirector::HasRemainingWork() const
{ 
	return WorkerRequests->HasExternalRequests() ||
		PackageDatas->GetMonitor().GetNumInProgress() > 0;
}

bool FCookDirector::RequestPackage(const FName& StandardFileName, const TArrayView<const ITargetPlatform* const>& TargetPlatforms, const bool bForceFrontOfQueue)
{
	if (IsCookOnTheFlyMode())
	{
		bCookOnTheFlyExternalRequests = true;
		for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
		{
			AddCookOnTheFlyPlatformFromGameThread(const_cast<ITargetPlatform*>(TargetPlatform));
			PlatformManager->AddRefCookOnTheFlyPlatform(FName(*TargetPlatform->PlatformName()), *this);
		}
	}

	FFilePlatformRequest Request(StandardFileName, EInstigator::RequestPackageFunction, TargetPlatforms);
	Request.SetUrgent(bForceFrontOfQueue);
	WorkerRequests->AddPublicInterfaceRequest(MoveTemp(Request), bForceFrontOfQueue);
	return true;
}

bool FCookDirector::RequestPackage(const FName& StandardPackageFName, const bool bForceFrontOfQueue)
{
	check(!IsCookOnTheFlyMode()); // Invalid to call RequestPackage without a list of TargetPlatforms if we are in CookOnTheFly
	return RequestPackage(StandardPackageFName, PlatformManager->GetSessionPlatforms(), bForceFrontOfQueue);
}

uint32 FCookDirector::TickCookByTheBook(const float TimeSlice, ETickFlags TickFlags)
{
	check(IsCookByTheBookMode());

	LLM_SCOPE_BYTAG(Cooker);
	COOK_STAT(FScopedDurationTimer TickTimer(DetailedCookStats::TickCookOnTheSideTimeSec));
	FTickStackData StackData(TimeSlice, TickFlags);

	TickMainCookLoop(StackData);

	CookByTheBookOptions->CookTime += StackData.Timer.GetTickTimeTillNow();
	// Make sure no UE_SCOPED_HIERARCHICAL_COOKTIMERs are around CookByTheBookFinished or CancelCookByTheBook, as those functions delete memory for them
	if (StackData.bCookCancelled)
	{
		CancelCookByTheBook();
	}
	else if (IsInSession() && StackData.bCookComplete)
	{
		UpdateDisplay(StackData, true /* bForceDisplay */);
		CookByTheBookFinished();
	}
	return StackData.ResultFlags;
}

void FCookDirector::RunCookList(ECookListOptions CookListOptions)
{
	TGuardValue<bool> SetRunCookListMode(bCookListMode, true);

	FTickStackData StackData(MAX_flt, ETickFlags::None);
	PumpExternalRequests(StackData.Timer);
	ProcessUnsolicitedPackages();
	FRequestQueue& RequestQueue = PackageDatas->GetRequestQueue();
	while (RequestQueue.HasRequestsToExplore())
	{
		int32 NumPushed;
		PumpRequests(StackData, NumPushed);
	}

	TArray<FPackageData*> ReportedDatas;
	PackageDatas->LockAndEnumeratePackageDatas([&ReportedDatas, CookListOptions](FPackageData* PackageData)
	{
		bool bIncludePackage;
		if (EnumHasAnyFlags(CookListOptions, ECookListOptions::ShowRejected))
		{
			bIncludePackage = PackageData->HasInstigatorAny(EReachability::TargetAll);
			if (bIncludePackage)
			{
				// Skip printing out a message for external actors
				TStringBuilder<256> PackageNameStr(InPlace, PackageData->GetPackageName());
				if (INDEX_NONE != UE::String::FindFirst(PackageNameStr, FPackagePath::GetExternalActorsFolderName()) ||
					INDEX_NONE != UE::String::FindFirst(PackageNameStr, FPackagePath::GetExternalObjectsFolderName()))
				{
					bIncludePackage = false;
				}
			}
		}
		else
		{
			bIncludePackage = PackageData->IsInProgress() || PackageData->HasAnyCookedPlatform();
		}
		if (bIncludePackage)
		{
			ReportedDatas.Add(PackageData);
		}
	});
	Algo::Sort(ReportedDatas, [](FPackageData* A, FPackageData* B)
	{
		return A->GetPackageName().LexicalLess(B->GetPackageName());
	});

	bool bShowInstigators = (GCookProgressDisplay & (int32)ECookProgressDisplayMode::Instigators) != 0;
	for (FPackageData* PackageData : ReportedDatas)
	{
		bool bRejected = !PackageData->IsInProgress() && !PackageData->HasAnyCookedPlatform();
		UE_LOGF(LogCookList, Display, "%ls%ls%ls%ls",
			bRejected ? TEXT("Rejected: ") : TEXT(""),
			*WriteToString<256>(PackageData->GetPackageName()),
			bShowInstigators ? TEXT(", Instigator: ") : TEXT(""),
			bShowInstigators ? *PackageData->GetInstigatorAny(EReachability::TargetAll).ToString() : TEXT(""));
	}

	// -CookList stops early and never reaches CookByTheBookFinishedInternal, which is where the incremental
	// modified-package diagnostics are normally written. Flush them here so a -CookList run produces the
	// diagnostic file (which packages an incremental cook would recook, and why) without performing the cook.
	WriteIncrementallyModifiedDiagnostics();
}

uint32 FCookDirector::TickCookOnTheFly(const float TimeSlice, ETickFlags TickFlags)
{
	check(IsCookOnTheFlyMode());

	LLM_SCOPE_BYTAG(Cooker);
	COOK_STAT(FScopedDurationTimer TickTimer(DetailedCookStats::TickCookOnTheSideTimeSec));
	FTickStackData StackData(TimeSlice, TickFlags);

	TickNetwork();
	TickMainCookLoop(StackData);

	return StackData.ResultFlags;
}

uint32 FCookDirector::TickCookWorker()
{
	check(IsCookWorkerMode());

	LLM_SCOPE_BYTAG(Cooker);
	FTickStackData StackData(MAX_flt, ETickFlags::None);

	TickMainCookLoop(StackData);
	if (StackData.bCookCancelled)
	{
		CancelAllQueues();
		// Make sure no UE_SCOPED_HIERARCHICAL_COOKTIMERs are around ShutdownCookSession, as ShutdownCookSession deletes memory for them
		ShutdownCookSession();
		SetIdleStatus(StackData, EIdleStatus::Done);
	}

	return StackData.ResultFlags;
}

void FCookDirector::TickMainCookLoop(FTickStackData& StackData)
{
	if (!IsInSession())
	{
		return;
	}
	// Set the soft time limit to spend pumping any action at 30s, so we periodically check for pollables
	// This is useful on CookWorkers to poll the CookClientWorker and check for CookCoordinator shutdown.
	constexpr float MaxActionTimeSlice = 30.f;
	StackData.Timer.SetActionTimeSlice(FMath::Min(StackData.Timer.GetTickTimeSlice(), MaxActionTimeSlice));

	UE_SCOPED_HIERARCHICAL_COOKTIMER(TickMainCookLoop);
	bool bContinueTick = true;
	while (bContinueTick && (!IsEngineExitRequested() || IsCookByTheBookMode()))
	{
		TickCookStatus(StackData);

		ECookAction CookAction = DecideNextCookAction(StackData);
		int32 NumPushed;
		bool bBusy;
		switch (CookAction)
		{
		case ECookAction::Request:
			PumpRequests(StackData, NumPushed);
			if (NumPushed > 0)
			{
				SetLoadBusy(false);
			}
			break;
		case ECookAction::Load: [[fallthrough]];
		case ECookAction::LoadLimited:
		{
			uint32 CurrentLoadQueueLength = CookAction == ECookAction::Load ? 0 : DesiredLoadQueueLength;
			PumpLoads(StackData, CurrentLoadQueueLength, NumPushed, bBusy);
			SetLoadBusy(bBusy && NumPushed == 0); // Mark as busy if pump was blocked and we did not make any progress
			if (NumPushed > 0)
			{
				SetSaveBusy(false, 0);
			}
			break;
		}
		case ECookAction::Save: [[fallthrough]];
		case ECookAction::SaveLimited:
		{
			uint32 CurrentSaveQueueLength = CookAction == ECookAction::Save ? 0 : DesiredSaveQueueLength;
			int32 NumAsyncWorkRetired;
			PumpSaves(StackData, CurrentSaveQueueLength, NumPushed, bBusy, NumAsyncWorkRetired);
			// Mark save as busy if pump was blocked and we have no more work we can do in pumpsaves.
			// Also report NumAsyncWorkRetired for status that cares about whether we are making some progress.
			SetSaveBusy(bBusy && NumPushed == 0, NumAsyncWorkRetired);
			break;
		}
		case ECookAction::Poll:
			PumpPollables(StackData, false /* bIsIdle */);
			break;
		case ECookAction::PollIdle:
			PumpPollables(StackData, true /* bIsIdle */);
			break;
		case ECookAction::KickBuildDependencies:
			KickBuildDependencies(StackData);
			break;
		case ECookAction::WaitForAsync:
			WaitForAsync(StackData);
			break;
		case ECookAction::YieldTick:
			bContinueTick = false;
			break;
		case ECookAction::Done:
			bContinueTick = false;
			StackData.bCookComplete = true;
			break;
		default:
			check(false);
			break;
		}
	}
}

void FCookDirector::TickCookStatus(FTickStackData& StackData)
{
	UE_SCOPED_COOKTIMER(TickCookStatus);

	double CurrentTime = FPlatformTime::Seconds();
	StackData.LoopStartTime = CurrentTime;
	StackData.Timer.SetActionStartTime(CurrentTime);
	if (LastCookableObjectTickTime + TickCookableObjectsFrameTime <= CurrentTime)
	{
		UE_SCOPED_COOKTIMER(TickCookableObjects);
		Host.TickCookObjects(static_cast<float>(CurrentTime - LastCookableObjectTickTime), false /* bTickComplete */);
		LastCookableObjectTickTime = CurrentTime;
	}

	UpdateDisplay(StackData, false /* bForceDisplay */);
	ProcessAsyncLoading(false, false, 0.0f);
	ProcessUnsolicitedPackages();
	PumpAsyncCommitCompletes();
	LogHandler->FlushIncrementalCookLogs();
	PumpExternalRequests(StackData.Timer);
}

void FCookDirector::SetSaveBusy(bool bInBusy, int32 NumAsyncWorkRetired)
{
	if (!bInBusy)
	{
		if (bSaveBusy)
		{
			bSaveBusy = false;
			SaveBusyStartTimeSeconds = MAX_flt;
			SaveBusyRetryTimeSeconds = MAX_flt;
			SaveBusyWarnTimeSeconds = MAX_flt;
			// Whenever we set Save back to non-busy, reset the counter for how many busy reports with an
			// idle shadercompiler we need before we issue a warning
			bShaderCompilerWasActiveOnPreviousBusyReport = true;
		}
		return;
	}

	const double CurrentTime = FPlatformTime::Seconds();
	if (!bSaveBusy)
	{
		bSaveBusy = true;
		SaveBusyStartTimeSeconds = CurrentTime;
		SaveBusyWarnTimeSeconds = CurrentTime + GCookProgressWarnBusyTime;
	}
	SaveBusyRetryTimeSeconds = CurrentTime + CookProgressRetryBusyPeriodSeconds;

	if (NumAsyncWorkRetired)
	{
		// Some progress was made so reset the warning time, and the start time in case we later issue a warning.
		SaveBusyStartTimeSeconds = CurrentTime;
		SaveBusyWarnTimeSeconds = CurrentTime + GCookProgressWarnBusyTime;
	}

	if (CurrentTime >= SaveBusyWarnTimeSeconds)
	{
		// Compiler users - classes using the shader compiler - can take multiple minutes to be compiled due to long
		// queues and long compile times, so we do not issue a warning when they are the only objects holding us up,
		// so long as the shadercompiler reports it is working on them.
		bool bShaderCompilerIsActive = HasArtifactAsyncWork();
		bool bBusyCompilationUsersAreExpected = bShaderCompilerIsActive ||
			// Even if the ShaderCompilerManager is not currently compiling, it might shortly begin or have recently finished.
			// Issue a warning for blocked compiler users only if there are two reports in a row where the compiler is not active
			bShaderCompilerWasActiveOnPreviousBusyReport;
		bShaderCompilerWasActiveOnPreviousBusyReport = bShaderCompilerIsActive;

		// Issue a status update. For each UObject we're still waiting on, check whether the long duration is expected using type-specific checks
		// Make the status update a warning if the long duration is not reported as expected.
		TArray<UObject*> NonExpectedObjects;
		TSet<UPackage*> NonExpectedPackages;
		TArray<UObject*> ExpectedObjects;
		TSet<UPackage*> ExpectedPackages;
		FPackageDataQueue& SaveQueue = PackageDatas->GetSaveQueue();
		TArray<UClass*> CompilationUsers({
			FindObject<UClass>(nullptr, TEXT("/Script/Engine.MaterialInterface")),
			FindObject<UClass>(nullptr, TEXT("/Script/Niagara.NiagaraScript")),
			FindObject<UClass>(nullptr, TEXT("/Script/Niagara.NiagaraSystem"))
		});

		PackageDatas->ForEachPendingCookedPlatformData(
		[&CompilationUsers, &ExpectedObjects, &ExpectedPackages, &NonExpectedObjects, &NonExpectedPackages, bBusyCompilationUsersAreExpected]
		(const FPendingCookedPlatformData& Data)
		{
			UObject* Object = Data.Object.Get();
			if (!Object)
			{
				return;
			}
			bool bCompilationUser = false;
			for (UClass* CompilationUserClass : CompilationUsers)
			{
				if (Object->IsA(CompilationUserClass))
				{
					bCompilationUser = true;
					break;
				}
			}
			if (bCompilationUser && bBusyCompilationUsersAreExpected)
			{
				ExpectedObjects.Add(Object);
				ExpectedPackages.Add(Object->GetPackage());
			}
			else
			{
				NonExpectedObjects.Add(Object);
				NonExpectedPackages.Add(Object->GetPackage());
			}
		});
		TArray<UPackage*> RemovePackages;
		for (UPackage* Package : ExpectedPackages)
		{
			if (NonExpectedPackages.Contains(Package))
			{
				RemovePackages.Add(Package);
			}
		}
		for (UPackage* Package : RemovePackages)
		{
			ExpectedPackages.Remove(Package);
		}
			
		bool bExpectedDueToSlowBuildOperations = !ExpectedObjects.IsEmpty() && NonExpectedObjects.IsEmpty();
			
		FString Message = FString::Printf(TEXT("Cooker has been blocked from saving the current packages for %.0f seconds."),
			(float)CurrentTime - SaveBusyStartTimeSeconds);
		ELogVerbosity::Type MessageSeverity = ELogVerbosity::Display;
		if (!bExpectedDueToSlowBuildOperations)
		{
			MessageSeverity = CookerIdleWarningSeverity;
		}
#if !NO_LOGGING
		UE::Logging::DynamicLog(__FILE__, __LINE__, LogCook, MessageSeverity, /*ProgramCounter*/ nullptr, "%ls", *Message);
#endif

		int DisplayCount = 0;
		const int DisplayMax = 10;
		if (NonExpectedPackages.Num() + ExpectedPackages.Num() > 0)
		{
			UE_LOGF(LogCook, Display, "%d packages in the savequeue: ", SaveQueue.Num());
			for (TSet<UPackage*>* PackageSet : { &NonExpectedPackages, &ExpectedPackages })
			{
				for (UPackage* Package : *PackageSet)
				{
					if (DisplayCount == DisplayMax)
					{
						UE_LOGF(LogCook, Display, "    ...");
						break;
					}
					UE_LOGF(LogCook, Display, "    %ls", *Package->GetName());
					++DisplayCount;
				}
			}
			if (DisplayCount == 0)
			{
				UE_LOGF(LogCook, Display, "    <None>");
			}

			UE_LOGF(LogCook, Display, "%d objects that have not yet returned true from IsCachedCookedPlatformDataLoaded:",
				PackageDatas->GetPendingCookedPlatformDataNum());
			DisplayCount = 0;
			for (TArray<UObject*>* ObjectArray : { &NonExpectedObjects, &ExpectedObjects })
			{
				for (UObject* Object : *ObjectArray)
				{
					if (DisplayCount == DisplayMax)
					{
						UE_LOGF(LogCook, Display, "    ...");
						break;
					}
					UE_LOGF(LogCook, Display, "    %ls", *Object->GetFullName());

					TStringBuilder<2048> AdditionalDebugInfo;
					FDelegates::PackageBlocked.Broadcast(Object, AdditionalDebugInfo);
					UE::String::ParseTokens(AdditionalDebugInfo.ToView(), TEXT('\n'),
						[](FStringView Line)
						{
							UE_LOGF(LogCook, Display, "        %.*ls", Line.Len(), Line.GetData());
						}, UE::String::EParseTokensOptions::SkipEmpty);

					++DisplayCount;
				}
			}
			if (DisplayCount == 0)
			{
				UE_LOGF(LogCook, Display, "    <None>");
			}
		}
		else if (SaveQueue.Num() > 0)
		{
			UE_LOGF(LogCook, Display, "%d packages in the savequeue: ", SaveQueue.Num());
			for (FPackageData* PackageData : SaveQueue)
			{
				if (DisplayCount == DisplayMax)
				{
					UE_LOGF(LogCook, Display, "    ...");
					break;
				}
				FString GeneratorText;
				if (PackageData->GetGenerationHelper())
				{
					GeneratorText = TEXT(" (Generator)");
				}
				else if (PackageData->GetParentGenerationHelper())
				{
					GeneratorText = TEXT(" (Generated)");
				}
				UE_LOGF(LogCook, Display, "    %ls%ls: %ls",
					*PackageData->GetPackageName().ToString(), *GeneratorText, LexToString(PackageData->GetSaveSubState()));
				++DisplayCount;
			}
		}

		SaveBusyWarnTimeSeconds = CurrentTime + GCookProgressWarnBusyTime;
			
		FDelegates::CookSaveIdle.Broadcast(
			*this, SaveQueue.Num(), PackageDatas->GetPendingCookedPlatformDataNum(), bExpectedDueToSlowBuildOperations);
	}
}

void FCookDirector::SetLoadBusy(bool bInLoadBusy)
{
	if (bLoadBusy != bInLoadBusy)
	{
		bLoadBusy = bInLoadBusy;
		if (bLoadBusy)
		{
			const double CurrentTime = FPlatformTime::Seconds();
			LoadBusyStartTimeSeconds = CurrentTime;
			LoadBusyRetryTimeSeconds = CurrentTime + CookProgressRetryBusyPeriodSeconds;
			LoadBusyWarnTimeSeconds = CurrentTime + GCookProgressWarnBusyTime;
		}
		else
		{
			LoadBusyStartTimeSeconds = MAX_flt;
			LoadBusyRetryTimeSeconds = MAX_flt;
			LoadBusyWarnTimeSeconds = MAX_flt;
		}
	}
	else if (bLoadBusy)
	{
		const double CurrentTime = FPlatformTime::Seconds();
		LoadBusyRetryTimeSeconds = CurrentTime + CookProgressRetryBusyPeriodSeconds;
		if (CurrentTime >= LoadBusyWarnTimeSeconds)
		{
			int DisplayCount = 0;
			const int DisplayMax = 10;
			FLoadQueue& LoadQueue = PackageDatas->GetLoadQueue();
#if !NO_LOGGING
			UE::Logging::DynamicLog(__FILE__, __LINE__, LogCook, CookerIdleWarningSeverity, /*ProgramCounter*/ nullptr,
				"Cooker has been blocked from loading the current packages for %.0f seconds. %d packages in the loadqueue.",
				(float)(CurrentTime - LoadBusyStartTimeSeconds), LoadQueue.Num());
#endif
			UE_LOGF(LogCook, Display, "%d packages in ReadyForLoads:", LoadQueue.ReadyForLoads.Num());
			DisplayCount = 0;
			for (TRefCountPtr<FPackagePreloader>& Preloader : LoadQueue.ReadyForLoads)
			{
				FPackageData& PackageData(Preloader->GetPackageData());
				if (DisplayCount++ == DisplayMax)
				{
					UE_LOGF(LogCook, Display, "    ...");
					break;
				}
				UE_LOGF(LogCook, Display, "    %ls: %ls", 
					*PackageData.GetPackageName().ToString(), LexToString(PackageData.GetState()));
			}

			UE_LOGF(LogCook, Display, "%d packages in Inbox:", LoadQueue.Inbox.Num());
			DisplayCount = 0;
			for (FPackageData* PackageData : LoadQueue.Inbox)
			{
				if (DisplayCount++ == DisplayMax)
				{
					UE_LOGF(LogCook, Display, "    ...");
					break;
				}
				UE_LOGF(LogCook, Display, "    %ls",
					*PackageData->GetPackageName().ToString());
			}

			TArray<TRefCountPtr<FPackagePreloader>> PoppedPendingKicks;
			while (!LoadQueue.PendingKicks.IsEmpty())
			{
				PoppedPendingKicks.Add(LoadQueue.PendingKicks.PopFront());
			}
			UE_LOGF(LogCook, Display, "%d packages in PendingKicks:", PoppedPendingKicks.Num());
			DisplayCount = 0;
			for (TRefCountPtr<FPackagePreloader>& Preloader : PoppedPendingKicks)
			{
				FPackageData& PackageData(Preloader->GetPackageData());
				if (DisplayCount++ == DisplayMax)
				{
					UE_LOGF(LogCook, Display, "    ...");
					break;
				}
				UE_LOGF(LogCook, Display, "    %ls",
					*PackageData.GetPackageName().ToString());
			}
			for (TRefCountPtr<FPackagePreloader>& Preloader : PoppedPendingKicks)
			{
				LoadQueue.PendingKicks.Add(Preloader);
			}
			
			UE_LOGF(LogCook, Display, "%d packages in ActivePreloads:", LoadQueue.ActivePreloads.Num());
			DisplayCount = 0;
			for (TRefCountPtr<FPackagePreloader>& Preloader : LoadQueue.ActivePreloads)
			{
				FPackageData& PackageData(Preloader->GetPackageData());
				if (DisplayCount++ == DisplayMax)
				{
					UE_LOGF(LogCook, Display, "    ...");
					break;
				}
				FString BlockerReason;
				TRefCountPtr<FPackagePreloader> Blocker;
				Preloader->PumpLoadsIsReadyToLeavePreload(&Blocker, &BlockerReason);
				if (!Blocker)
				{
					BlockerReason = TEXT("UnknownReasonStillInPreload: No Blocker found");
				}
				else
				{
					BlockerReason = FString::Printf(TEXT("Waiting on %s: %s"),
						*Blocker->GetPackageData().GetPackageName().ToString(), *BlockerReason);
				}

				UE_LOGF(LogCook, Display, "    %ls: %ls",
					*PackageData.GetPackageName().ToString(), *BlockerReason);
			}
			LoadBusyWarnTimeSeconds = CurrentTime + GCookProgressWarnBusyTime;
			
			FDelegates::CookLoadIdle.Broadcast(*this, LoadQueue.Num());
		}
	}
}

void FCookDirector::SetIdleStatus(FTickStackData& StackData, EIdleStatus InStatus)
{
	if (InStatus == EIdleStatus::Active)
	{
		PhaseTransitionFence = -1;
	}

	if (InStatus == IdleStatus)
	{
		return;
	}

	IdleStatusStartTime = StackData.LoopStartTime;
	IdleStatusLastReportTime = IdleStatusStartTime;
	IdleStatus = InStatus;
}

void FCookDirector::UpdateDisplay(FTickStackData& StackData, bool bForceDisplay)
{
	const double CurrentTime = StackData.LoopStartTime;
	const double DeltaProgressDisplayTime = CurrentTime - LastProgressDisplayTime;
	if (!bForceDisplay && DeltaProgressDisplayTime < DisplayUpdatePeriodSeconds)
	{
		return;
	}

	int32 CookedCountWitness = PackageDatas->GetNumCooked();
	int32 PendingCountWitness = WorkerRequests->GetNumExternalRequests()
		+ PackageDatas->GetMonitor().GetNumInProgress();
	if (bForceDisplay ||
		(DeltaProgressDisplayTime >= GCookProgressUpdateTime && PendingCountWitness != 0 &&
			(LastCookedPackagesCount != CookedCountWitness || LastCookPendingCount != PendingCountWitness
				|| DeltaProgressDisplayTime > GCookProgressRepeatTime)))
	{
		const int32 CookedPackagesCount = PackageDatas->GetNumCooked()
			- PackageDatas->GetNumCooked(ECookResult::NeverCookPlaceholder) - PackageDataFromOtherCooksNum;
		int32 CookPendingCount = WorkerRequests->GetNumExternalRequests()
			+ PackageDatas->GetMonitor().GetNumInProgress();
		// When a RequestCluster is doing a graph search, it marks uncookable packages as to-be-demoted, and
		// incrementally skippable packages as cooked, but those packages remain in the request state until the cluster
		// search is complete so we still count them as inprogress. Subtract them from the inprogress count.
		for (const TUniquePtr<FRequestCluster>& Cluster : PackageDatas->GetRequestQueue().GetRequestClusters())
		{
			CookPendingCount -= Cluster->GetPackagesToMarkNotInProgress();
		}
		UE_CLOGF(!(StackData.TickFlags & ETickFlags::HideProgressDisplay)
			&& (GCookProgressDisplay & (int32)ECookProgressDisplayMode::RemainingPackages),
			LogCook, Display,
			"Cooked packages %d Packages Remain %d Total %d",
			CookedPackagesCount, CookPendingCount, CookedPackagesCount + CookPendingCount);

		FDelegates::CookUpdateDisplay.Broadcast(*this, CookedPackagesCount, CookPendingCount);

		LastCookedPackagesCount = CookedCountWitness;
		LastCookPendingCount = PendingCountWitness;
		LastProgressDisplayTime = CurrentTime;
	}
	const double DeltaDiagnosticsDisplayTime = CurrentTime - LastDiagnosticsDisplayTime;
	if (bForceDisplay || DeltaDiagnosticsDisplayTime > GCookProgressDiagnosticTime)
	{
		uint32 OpenFileHandles = 0;
#if PLATFORMFILETRACE_ENABLED
		OpenFileHandles = FPlatformFileTrace::GetOpenFileHandleCount();
#endif
		bool bCookOnTheFlyShouldDisplay = false;
		if (IsCookOnTheFlyMode())
		{
			// Dump stats in CookOnTheFly, but only if there is new data
			static uint64 LastNumLoadedAndSaved = 0;
			if (StatLoadedPackageCount + StatSavedPackageCount != LastNumLoadedAndSaved)
			{
				bCookOnTheFlyShouldDisplay = true;
				LastNumLoadedAndSaved = StatLoadedPackageCount + StatSavedPackageCount;
			}
		}
		if (!IsCookOnTheFlyMode() || bCookOnTheFlyShouldDisplay)
		{
			if (!(StackData.TickFlags & ETickFlags::HideProgressDisplay) && (GCookProgressDisplay != (int32)ECookProgressDisplayMode::Nothing))
			{
				const FPlatformMemoryStats MemoryStats = FPlatformMemory::GetStats();
				UE_LOGF(LogCook, Display, "Cook Diagnostics: OpenFileHandles=%d, VirtualMemory=%lldMiB, VirtualMemoryAvailable=%lldMiB",
					OpenFileHandles,
					MemoryStats.UsedVirtual / 1024 / 1024,
					MemoryStats.AvailableVirtual / 1024 / 1024
				);
				if (Coordinator)
				{
					Coordinator->UpdateDisplayDiagnostics();
				}
			}
		}
		if (bCookOnTheFlyShouldDisplay)
		{
			DumpStats();
		}

		LastDiagnosticsDisplayTime = CurrentTime;

	}
}

FString FCookDirector::GetCookSettingsForMemoryLogText() const
{
	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	return FString::Printf(
		TEXT("\n\tMemoryMaxUsedVirtual %lldMiB")
		TEXT("\n\tMemoryMaxUsedPhysical %lldMiB")
		TEXT("\n\tMemoryMinFreeVirtual %lldMiB")
		TEXT("\n\tMemoryMinFreePhysical %lldMiB")
		TEXT("\n\tMemoryTriggerGCAtPressureLevel %s")
		TEXT("\n\tSoftGCMemoryUseTrigger %s%s")
		TEXT("\n\tSoftGCTimeBudgetTrigger %s%s"),
		MemoryMaxUsedVirtual / 1024 / 1024, MemoryMaxUsedPhysical / 1024 / 1024,
		MemoryMinFreeVirtual / 1024 / 1024, MemoryMinFreePhysical / 1024 / 1024,
		*LexToString(MemoryTriggerGCAtPressureLevel),
		(bUseSoftGC && SoftGCStartNumerator > 0) ? TEXT("enabled") : TEXT("disabled"),
		(bUseSoftGC && SoftGCStartNumerator > 0) ? *FString::Printf(TEXT(" (%d/%d)"), SoftGCStartNumerator, SoftGCDenominator) : TEXT(""),
		(bUseSoftGC && SoftGCTimeFractionBudget > 0) ? TEXT("enabled") : TEXT("disabled"),
		(bUseSoftGC && SoftGCTimeFractionBudget > 0) ? *FString::Printf(TEXT(" (%.3g budget, %.0fs min period)"),
			SoftGCTimeFractionBudget, SoftGCMinimumPeriodSeconds) : TEXT("")
	);
	PRAGMA_ENABLE_DEPRECATION_WARNINGS
}

namespace Pollable
{
constexpr double TimePeriodNever = MAX_flt / 2;
constexpr int32 ExpectedMaxNum = 10; // Used to size inline arrays

}

FCookDirector::FPollable::FPollable(const TCHAR* InDebugName, float InPeriodSeconds, float InPeriodIdleSeconds,
	FCookDirector::FPollFunction&& InFunction)
	: DebugName(InDebugName)
	, PollFunction(MoveTemp(InFunction))
	, NextTimeIdleSeconds(0)
	, PeriodSeconds(InPeriodSeconds)
	, PeriodIdleSeconds(InPeriodIdleSeconds)
{
	check(DebugName);
}

FCookDirector::FPollable::FPollable(const TCHAR* InDebugName, EManualTrigger,
	FCookDirector::FPollFunction&& InFunction)
	: DebugName(InDebugName)
	, PollFunction(MoveTemp(InFunction))
	, NextTimeIdleSeconds(MAX_flt)
	, PeriodSeconds(Pollable::TimePeriodNever)
	, PeriodIdleSeconds(Pollable::TimePeriodNever)
{
	check(DebugName);
}

FCookDirector::FPollableQueueKey::FPollableQueueKey(FPollable* InPollable)
	: FPollableQueueKey(TRefCountPtr<FPollable>(InPollable))
{
}
FCookDirector::FPollableQueueKey::FPollableQueueKey(const TRefCountPtr<FPollable>& InPollable)
	: FPollableQueueKey(TRefCountPtr<FPollable>(InPollable))
{
}
FCookDirector::FPollableQueueKey::FPollableQueueKey(TRefCountPtr<FPollable>&& InPollable)
	: Pollable(MoveTemp(InPollable))
{
	if (Pollable->PeriodSeconds < Pollable::TimePeriodNever)
	{
		NextTimeSeconds = 0;
	}
	else
	{
		NextTimeSeconds = MAX_flt;
	}
}

void FCookDirector::FPollable::Trigger(FCookDirector& Cooker)
{
	FScopeLock PollablesScopeLock(&Cooker.PollablesLock);
	if (Cooker.bPollablesInTick)
	{
		FPollableQueueKey DeferredTrigger(this);
		DeferredTrigger.NextTimeSeconds = 0.;
		Cooker.PollablesDeferredTriggers.Add(MoveTemp(DeferredTrigger));
		return;
	}

	TriggerInternal(Cooker);
}

void FCookDirector::FPollable::TriggerInternal(FCookDirector& Cooker)
{
	FPollableQueueKey* KeyInQueue = Cooker.Pollables.FindByPredicate(
		[this](const FPollableQueueKey& Existing) { return Existing.Pollable.GetReference() == this; });
	if (ensure(KeyInQueue))
	{
		// CA_ASSUME is temporarily required because static analysis is not recognizing the if condition.
		CA_ASSUME(KeyInQueue != nullptr);
		FPollableQueueKey LocalQueueKey;
		LocalQueueKey.Pollable = MoveTemp(KeyInQueue->Pollable);
		// If the top of the heap is already triggered, put this after the top of the heap to
		// avoid excessive triggering causing starvation for other pollables
		// Note that the top of the heap might be this. Otherwise put this at the top of the
		// heap by setting its time to CurrentTime
		double CurrentTime = FPlatformTime::Seconds();
		double TimeAfterHeapTop = Cooker.Pollables[0].NextTimeSeconds + .001f;
		LocalQueueKey.NextTimeSeconds = FMath::Min(CurrentTime, TimeAfterHeapTop);
		this->NextTimeIdleSeconds = LocalQueueKey.NextTimeSeconds;

		int32 Index = UE_PTRDIFF_TO_INT32(KeyInQueue - Cooker.Pollables.GetData());
		Algo::HeapRemoveAt(Cooker.Pollables, Index);
		Cooker.Pollables.Pop(EAllowShrinking::No);
		Cooker.Pollables.Add(MoveTemp(LocalQueueKey));
		Algo::HeapPush(Cooker.Pollables);
		Cooker.PollNextTimeSeconds = 0;
		Cooker.PollNextTimeIdleSeconds = 0;
	}
}

void FCookDirector::FPollable::RunNow(FCookDirector& Cooker)
{
	FScopeLock PollablesScopeLock(&Cooker.PollablesLock);

	FTickStackData StackData(MAX_flt, ETickFlags::None);
	PollFunction(StackData);

	double CurrentTime = FPlatformTime::Seconds();
	if (Cooker.bPollablesInTick)
	{
		FPollableQueueKey DeferredTrigger(this);
		DeferredTrigger.NextTimeSeconds = CurrentTime;
		Cooker.PollablesDeferredTriggers.Add(MoveTemp(DeferredTrigger));
		return;
	}

	RunNowInternal(Cooker, CurrentTime);
}

void FCookDirector::FPollable::RunNowInternal(FCookDirector & Cooker, double TimeLastRun)
{
	FPollableQueueKey* KeyInQueue = Cooker.Pollables.FindByPredicate(
		[this](const FPollableQueueKey& Existing) { return Existing.Pollable.GetReference() == this; });
	if (ensure(KeyInQueue))
	{
		// CA_ASSUME is temporarily required because static analysis is not recognizing the if condition.
		CA_ASSUME(KeyInQueue != nullptr);
		FPollableQueueKey LocalQueueKey;
		LocalQueueKey.Pollable = MoveTemp(KeyInQueue->Pollable);
		LocalQueueKey.NextTimeSeconds = TimeLastRun + this->PeriodSeconds;
		this->NextTimeIdleSeconds = TimeLastRun + this->PeriodIdleSeconds;

		int32 Index = UE_PTRDIFF_TO_INT32(KeyInQueue - Cooker.Pollables.GetData());
		Cooker.PollNextTimeSeconds = FMath::Min(LocalQueueKey.NextTimeSeconds, Cooker.PollNextTimeSeconds);
		Cooker.PollNextTimeIdleSeconds = FMath::Min(this->NextTimeIdleSeconds, Cooker.PollNextTimeIdleSeconds);
		Algo::HeapRemoveAt(Cooker.Pollables, Index);
		Cooker.Pollables.Pop(EAllowShrinking::No);
		Cooker.Pollables.Add(MoveTemp(LocalQueueKey));
		Algo::HeapPush(Cooker.Pollables);
	}
}

void FCookDirector::FPollable::RunDuringPump(FTickStackData& StackData, double& OutNewCurrentTime, double& OutNextTimeSeconds)
{
	PollFunction(StackData);
	OutNewCurrentTime = FPlatformTime::Seconds();
	OutNextTimeSeconds = OutNewCurrentTime + PeriodSeconds;
	NextTimeIdleSeconds = OutNewCurrentTime + PeriodIdleSeconds;
}

void FCookDirector::PumpPollables(FTickStackData& StackData, bool bIsIdle)
{
	UE_SCOPED_HIERARCHICAL_COOKTIMER(PumpPollables);
	{
		FScopeLock PollablesScopeLock(&PollablesLock);
		bPollablesInTick = true;
	}

	int32 NumPollables = Pollables.Num();
	if (NumPollables == 0)
	{
		PollNextTimeSeconds = MAX_flt;
		PollNextTimeIdleSeconds = MAX_flt;
		return;
	}

	double CurrentTime = StackData.LoopStartTime;
	if (!bIsIdle)
	{
		// To avoid an infinite loop, we keep the popped pollables in a separate list to readd afterwards
		// rather than readding them as soon as we know their new time
		TArray<FPollableQueueKey, TInlineAllocator<Pollable::ExpectedMaxNum>> PoppedQueueKeys;
		while (!Pollables.IsEmpty() && Pollables[0].NextTimeSeconds <= CurrentTime)
		{
			Algo::HeapPop(Pollables);
			FPollableQueueKey QueueKey = Pollables.Pop(EAllowShrinking::No);
			QueueKey.Pollable->RunDuringPump(StackData, CurrentTime, QueueKey.NextTimeSeconds);
			PoppedQueueKeys.Add(MoveTemp(QueueKey));
			if (StackData.Timer.IsActionTimeUp(CurrentTime))
			{
				break;
			}
		}
		for (FPollableQueueKey& QueueKey: PoppedQueueKeys)
		{
			Pollables.Add(MoveTemp(QueueKey));
			Algo::HeapPush(Pollables);
		}
		PollNextTimeSeconds = Pollables[0].NextTimeSeconds;
		// We don't know the real value of PollNextTimeIdleSeconds because we didn't look at the entire heap.
		// Mark that it needs to run next time we're idle, which will also make it recalculate PollNextTimeIdleSeconds
		PollNextTimeIdleSeconds = 0;
	}
	else
	{
		// Since Idle times are not heap sorted, we have to look at all elements in the heap.
		bool bUpdated = false;
		PollNextTimeSeconds = MAX_flt;
		PollNextTimeIdleSeconds = MAX_flt;
		int32 PollIndex = 0;
		for (; PollIndex < NumPollables; ++PollIndex)
		{
			FPollableQueueKey& QueueKey= Pollables[PollIndex];
			if (QueueKey.Pollable->NextTimeIdleSeconds <= CurrentTime)
			{
				QueueKey.Pollable->RunDuringPump(StackData, CurrentTime, QueueKey.NextTimeSeconds);
				bUpdated = true;
			}
			PollNextTimeSeconds = FMath::Min(QueueKey.NextTimeSeconds, PollNextTimeSeconds);
			PollNextTimeIdleSeconds = FMath::Min(QueueKey.Pollable->NextTimeIdleSeconds, PollNextTimeIdleSeconds);
			if (StackData.Timer.IsActionTimeUp(CurrentTime))
			{
				break;
			}
		}
		// If we early exited, finish calculating PollNextTimeSeconds from the remaining members we didn't reach
		for (;PollIndex < NumPollables; ++PollIndex)
		{
			FPollableQueueKey& QueueKey = Pollables[PollIndex];
			PollNextTimeSeconds = FMath::Min(QueueKey.NextTimeSeconds, PollNextTimeSeconds);
			PollNextTimeIdleSeconds = FMath::Min(QueueKey.Pollable->NextTimeIdleSeconds, PollNextTimeIdleSeconds);
		}
		if (bUpdated)
		{
			Algo::Heapify(Pollables);
		}
	}

	{
		FScopeLock PollablesScopeLock(&PollablesLock);
		for (FPollableQueueKey& QueueKey : PollablesDeferredTriggers)
		{
			if (QueueKey.NextTimeSeconds == 0)
			{
				QueueKey.Pollable->TriggerInternal(*this);
			}
			else
			{
				QueueKey.Pollable->RunNowInternal(*this, QueueKey.NextTimeSeconds);
			}
		}
		PollablesDeferredTriggers.Reset();
		bPollablesInTick = false;
	}
}

TRefCountPtr<FCookDirector::FPollable> FCookDirector::CreatePollableLLM()
{
#if ENABLE_LOW_LEVEL_MEM_TRACKER
	if (FLowLevelMemTracker::Get().IsEnabled())
	{
		float PeriodSeconds = 120.0f;
		FParse::Value(FCommandLine::Get(), TEXT("-CookLLMPeriod="), PeriodSeconds);
		return TRefCountPtr<FPollable>(new FPollable(TEXT("LLM"), PeriodSeconds, PeriodSeconds,
			[](FTickStackData&) { FLowLevelMemTracker::Get().UpdateStatsPerFrame(); }));
	}
#endif
	return TRefCountPtr<FPollable>();
}

TRefCountPtr<FCookDirector::FPollable> FCookDirector::CreatePollableLLM_UMR()
{
#if defined(LLM_UMR_ENABLED) && LLM_UMR_MEMORY_CHECKS_ENABLED
	LLM_UMR(
		if (UE::LLM::UMR::IsUMREnabled())
		{
			float PeriodSeconds = 0.25f;
			FParse::Value(FCommandLine::Get(), TEXT("-CookLLMUMRPeriod="), PeriodSeconds);
			return TRefCountPtr<FPollable>(new FPollable(TEXT("LLM_UMR"), PeriodSeconds, PeriodSeconds,
				[](FTickStackData&) { UE::LLM::UMR::FlushErrorReports(); }));
		}
	)
#endif
	return nullptr;
}

TRefCountPtr<FCookDirector::FPollable> FCookDirector::CreatePollableTriggerGC()
{
	bool bTestCook = IsCookFlagSet(ECookInitializationFlags::TestCook);

	// Collect statistics every 2 minutes even if we are not tracking time between garbage collects
	float PeriodSeconds = 120.f;
	float IdlePeriodSeconds = 120.f;
	constexpr float SecondsPerPackage = .01f;
	if (bTestCook)
	{
		PeriodSeconds = FMath::Min(PeriodSeconds, 50 * SecondsPerPackage);
	}
	if (PackagesPerGC > 0)
	{
		// PackagesPerGC is usually used only to debug; max memory counts are commonly used instead
		// Since it's not commonly used, we make a concession to support it: we check on a timer rather than checking after every saved package.
		// For large values, check less frequently.
		PeriodSeconds = FMath::Min(PeriodSeconds, PackagesPerGC * SecondsPerPackage);
	}
	if (IsCookOnTheFlyMode())
	{
		PeriodSeconds = FMath::Min(PeriodSeconds, 10.f);
		IdlePeriodSeconds = FMath::Min(IdlePeriodSeconds, 0.1f);
	}
	IdlePeriodSeconds = FMath::Min(IdlePeriodSeconds, PeriodSeconds);

	return TRefCountPtr<FPollable>(new FPollable(TEXT("TimeForGC"), PeriodSeconds, IdlePeriodSeconds,
		[this](FTickStackData& StackData) { PollGarbageCollection(StackData); }));
}

void FStatHistoryInt::Initialize(int64 InitialValue)
{
	Maximum = Minimum = InitialValue;
}

void FStatHistoryInt::AddInstance(int64 CurrentValue)
{
	Maximum = FMath::Max(CurrentValue, Maximum);
	Minimum = FMath::Min(CurrentValue, Minimum);
}

static void ProcessDeferredCommands(FCookDirector& Cooker, ICookHost& Host)
{
#if OUTPUT_COOKTIMING
	TOptional<FScopedDurationTimer> CBTBScopedDurationTimer;
	if (!Cooker.IsCookOnTheFlyMode())
	{
		CBTBScopedDurationTimer.Emplace(DetailedCookStats::TickLoopProcessDeferredCommandsTimeSec);
	}
#endif
	UE_SCOPED_COOKTIMER(ProcessDeferredCommands);

#if PLATFORM_MAC
	// On Mac we need to process Cocoa events so that the console window for CookDirector is interactive
	FPlatformApplicationMisc::PumpMessages(true);
#endif

	// update task graph
	FTaskGraphInterface::Get().ProcessThreadUntilIdle(ENamedThreads::GameThread);

	Host.ExecDeferredCommands();
}

static void CBTBTickCommandletStats()
{
	UE_SCOPED_COOKTIMER_AND_DURATION(CookByTheBook_TickCommandletStats, DetailedCookStats::TickLoopTickCommandletStatsTimeSec);
	UE::Stats::FStats::TickCommandletStats();
}

static void TickAssetRegistry()
{
	UE_SCOPED_COOKTIMER(CookByTheBook_TickAssetRegistry);
	FAssetRegistryModule::TickAssetRegistry(-1.0f);
}

void FCookDirector::InitializePollables()
{
	UE_SCOPED_COOKTIMER(InitializePollables);

	Pollables.Reset();

	QueuedCancelPollable = new FPollable(TEXT("QueuedCancel"), FPollable::EManualTrigger(), [this](FTickStackData& StackData) { PollQueuedCancel(StackData); });
	Pollables.Emplace(QueuedCancelPollable);
	Pollables.Emplace(new FPollable(TEXT("AssetRegistry"), 60.f, 5.f, [](FTickStackData&) { TickAssetRegistry(); }));
	if (TRefCountPtr<FPollable> Pollable = CreatePollableTriggerGC())
	{
		Pollables.Emplace(MoveTemp(Pollable));
	}
	Pollables.Emplace(new FPollable(TEXT("ProcessDeferredCommands"), 60.f, 5.f, [this](FTickStackData&) { ProcessDeferredCommands(*this, Host); }));
	CallArtifacts(*this, &ICookArtifact::AddPollables);
	if (TRefCountPtr<FPollable> Pollable = CreatePollableLLM())
	{
		Pollables.Emplace(MoveTemp(Pollable));
	}
	if (TRefCountPtr<FPollable> Pollable = CreatePollableLLM_UMR())
	{
		Pollables.Emplace(MoveTemp(Pollable));
	}
	if (!IsCookOnTheFlyMode())
	{
		Pollables.Emplace(new FPollable(TEXT("CommandletStats"), 60.f, 5.f, [](FTickStackData&) { CBTBTickCommandletStats(); }));
	}
	else
	{
		Pollables.Emplace(new FPollable(TEXT("RequestManager"), 0.5f, 0.5f, [this](FTickStackData&) { TickRequestManager(); }));
	}
	if (Coordinator)
	{
		CoordinatorPollable = new FPollable(TEXT("CookCoordinator"), 1.0f, 1.0f, [this](FTickStackData& StackData) { Coordinator->TickFromSchedulerThread(); });
		Pollables.Add(FPollableQueueKey(CoordinatorPollable));
	}
	if (CookWorkerClient)
	{
		Pollables.Emplace(new FPollable(TEXT("CookWorkerClient"), 1.0f, 1.0f, [this](FTickStackData& StackData) { CookWorkerClient->TickFromSchedulerThread(StackData); }));
	}
	Algo::Heapify(Pollables);

	PollNextTimeSeconds = 0.;
	PollNextTimeIdleSeconds = 0.;
}

void FCookDirector::WaitForAsync(FTickStackData& StackData)
{
	// Sleep until the next time that DecideNextCookAction will find work to do, up to a maximum of WaitForAsyncSleepSeconds
	UE_SCOPED_HIERARCHICAL_COOKTIMER(WaitForAsync);
	double CurrentTime = FPlatformTime::Seconds();
	double SleepDuration = WaitForAsyncSleepSeconds;
	SleepDuration = FMath::Min(SleepDuration, StackData.Timer.GetActionEndTimeSeconds() - CurrentTime);
	SleepDuration = FMath::Min(SleepDuration, PollNextTimeIdleSeconds - CurrentTime);
	SleepDuration = FMath::Min(SleepDuration, SaveBusyRetryTimeSeconds - CurrentTime);
	SleepDuration = FMath::Min(SleepDuration, LoadBusyRetryTimeSeconds - CurrentTime);
	SleepDuration = FMath::Max(SleepDuration, 0);
	FPlatformProcess::Sleep(static_cast<float>(SleepDuration));
}

FCookDirector::ECookAction FCookDirector::DecideNextCookAction(FTickStackData& StackData)
{
	if (StackData.ResultFlags & COSR_YieldTick)
	{
		// Yielding on demand does not impact idle status
		return ECookAction::YieldTick;
	}

	double CurrentTime = StackData.LoopStartTime;
	if (StackData.Timer.IsTickTimeUp(CurrentTime))
	{
		// Timeup does not impact idle status
		return ECookAction::YieldTick;
	}
	else if (CurrentTime >= PollNextTimeSeconds)
	{
		// Polling does not impact idle status
		return ECookAction::Poll;
	}

	FRequestQueue& RequestQueue = PackageDatas->GetRequestQueue();
	if (RequestQueue.HasRequestsToExplore())
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::Request;
	}

	FPackageDataMonitor& Monitor = PackageDatas->GetMonitor();

	// If we have any packages with urgency higher than EUrgency::Normal, pump their states first, if not busy,
	// before pumping any lower-urgency states.
	for (EUrgency UrgencyLevel = EUrgency::Max; UrgencyLevel > EUrgency::Normal;
		UrgencyLevel = static_cast<EUrgency>(static_cast<uint32>(UrgencyLevel) - 1))
	{
		if (Monitor.GetNumUrgent(UrgencyLevel) > 0)
		{
			static_assert(static_cast<uint32>(EPackageState::Count) == 7, "Need to handle every state here.");
			bool bSaveHasUrgent = Monitor.GetNumUrgent(EPackageState::SaveActive, UrgencyLevel) > 0;
			if (!bSaveBusy && bSaveHasUrgent)
			{
				SetIdleStatus(StackData, EIdleStatus::Active);
				return ECookAction::Save;
			}
			bool bLoadHasUrgent = Monitor.GetNumUrgent(EPackageState::Load, UrgencyLevel) > 0;
			if (!bLoadBusy && bLoadHasUrgent)
			{
				SetIdleStatus(StackData, EIdleStatus::Active);
				return ECookAction::Load;
			}
			if (Monitor.GetNumUrgent(EPackageState::Request, UrgencyLevel) > 0)
			{
				SetIdleStatus(StackData, EIdleStatus::Active);
				return ECookAction::Request;
			}
			if (UrgencyLevel == EUrgency::Blocking && bSaveHasUrgent)
			{
				SetIdleStatus(StackData, EIdleStatus::Active);
				return ECookAction::Save;
			}
			if (UrgencyLevel == EUrgency::Blocking && bLoadHasUrgent)
			{
				SetIdleStatus(StackData, EIdleStatus::Active);
				return ECookAction::Load;
			}

			// For the the remaining states, nothing to do
			// EPackageState::AssignedToWorker
			// EPackageState::SaveStalledAssignedToWorker
			// EPackageState::SaveStalledRetracted

			// fall through and do the next lower level of urgency
		}
	}

	static_assert(static_cast<uint32>(EPackageState::Count) == 7, "Need to handle every state here.");
	int32 NumSaves = PackageDatas->GetSaveQueue().Num();
	bool bSaveAvailable = ((!bSaveBusy) & (NumSaves > 0)) != 0;
	if (bSaveAvailable & (NumSaves > static_cast<int32>(DesiredSaveQueueLength)))
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::SaveLimited;
	}

	int32 NumLoads = PackageDatas->GetLoadQueue().Num();
	bool bLoadAvailable = ((!bLoadBusy) & (NumLoads > 0)) != 0;
	if (bLoadAvailable & (NumLoads > static_cast<int32>(DesiredLoadQueueLength)))
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::LoadLimited;
	}

	if (!RequestQueue.IsReadyRequestsEmpty())
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::Request;
	}

	if (bSaveAvailable)
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::Save;
	}

	if (bLoadAvailable)
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::Load;
	}

	if (NumSaves > 0 && CurrentTime >= SaveBusyRetryTimeSeconds)
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::Save;
	}
	if (NumLoads > 0 && CurrentTime >= LoadBusyRetryTimeSeconds)
	{
		SetIdleStatus(StackData, EIdleStatus::Active);
		return ECookAction::Load;
	}

	if (PackageDatas->GetMonitor().GetNumInProgress() > 0)
	{
		if (CurrentTime >= PollNextTimeIdleSeconds)
		{
			// Polling does not impact idle status
			return ECookAction::PollIdle;
		}
		else if (IsCookOnTheFlyMode())
		{
			SetIdleStatus(StackData, EIdleStatus::Idle);
			return ECookAction::YieldTick;
		}
		else
		{
			SetIdleStatus(StackData, EIdleStatus::Idle);
			return ECookAction::WaitForAsync;
		}
	}

	if (IsCookByTheBookMode() && GetCookPhase() != ECookPhase::BuildDependencies)
	{
		// In MPCook, we need to wait for any late-arrival discovery messages before we can know that we have finished
		// all work for the Cook phase. Send a fence to the CookWorkers and wait for their acknowledgement to be sure
		// that we received all messages they had in progress. We only need to insert a new fence if there have been
		// messages sent to CookWorkers since the last fence we created. (Note this also provides an optimization in
		// empty cooks: no messages have been sent so we do not need to wait, which lets us skip having to wait for
		// the CookWorkers to start up, which might take minutes.)
		if (Coordinator && Coordinator->HasSentActions())
		{
			InsertPhaseTransitionFence();
			Coordinator->ClearHasSentActions();
		}

		bool bCompleted;
		PumpPhaseTransitionFence(bCompleted);
		if (!bCompleted)
		{
			SetIdleStatus(StackData, EIdleStatus::Idle);
			return ECookAction::WaitForAsync;
		}

		return ECookAction::KickBuildDependencies;
	}

	if (IsCookOnTheFlyMode() || IsCookWorkerMode())
	{
		// These modes are not done until a manual trigger, so continue polling idle
		if (CurrentTime >= PollNextTimeIdleSeconds)
		{
			// Polling does not impact idle status
			return ECookAction::PollIdle;
		}
		if (IsCookOnTheFlyMode())
		{
			SetIdleStatus(StackData, EIdleStatus::Done);
			return ECookAction::Done;
		}
		else
		{
			SetIdleStatus(StackData, EIdleStatus::Idle);
			return ECookAction::WaitForAsync;
		}
	}

	// We're in the CookComplete phase, pump the special cases in this phase
	// and return WaitForAsync until they are complete
	if (Coordinator)
	{
		bool bCompleted;
		Coordinator->PumpCookComplete(bCompleted);
		if (!bCompleted)
		{
			// Continue polling idle
			if (CurrentTime >= PollNextTimeIdleSeconds)
			{
				// Polling does not impact idle status
				return ECookAction::PollIdle;
			}

			SetIdleStatus(StackData, EIdleStatus::Idle);
			return ECookAction::WaitForAsync;
		}
	}

	SetIdleStatus(StackData, EIdleStatus::Done);
	return ECookAction::Done;
}

int32 FCookDirector::NumMultiprocessLocalWorkerAssignments() const
{
	if (!Coordinator.IsValid())
	{
		return 0;
	}
	FPackageDataMonitor& Monitor = PackageDatas->GetMonitor();
	int32 Result = WorkerRequests->GetNumExternalRequests() +
		PackageDatas->GetRequestQueue().Num() +
		PackageDatas->GetLoadQueue().Num() +
		PackageDatas->GetSaveQueue().Num();
	for (const TUniquePtr<FRequestCluster>& Cluster : PackageDatas->GetRequestQueue().GetRequestClusters())
	{
		Result -= Cluster->GetPackagesToMarkNotInProgress();
	}
	return Result;
}

void FCookDirector::PumpExternalRequests(const FCookerTimer& CookerTimer)
{
	if (!WorkerRequests->HasExternalRequests())
	{
		return;
	}
	UE_SCOPED_COOKTIMER(PumpExternalRequests);

	TArray<FFilePlatformRequest> BuildRequests;
	TArray<FSchedulerCallback> SchedulerCallbacks;
	EExternalRequestType RequestType;
	while (!CookerTimer.IsActionTimeUp())
	{
		BuildRequests.Reset();
		SchedulerCallbacks.Reset();
		RequestType = WorkerRequests->DequeueNextCluster(SchedulerCallbacks, BuildRequests);
		if (RequestType == EExternalRequestType::None)
		{
			// No more requests to process
			break;
		}
		else if (RequestType == EExternalRequestType::Callback)
		{
			// An array of TickCommands to process; execute through them all
			for (FSchedulerCallback& SchedulerCallback : SchedulerCallbacks)
			{
				SchedulerCallback();
			}
		}
		else
		{
			check(RequestType == EExternalRequestType::Cook && BuildRequests.Num() > 0);
#if PROFILE_NETWORK
			if (NetworkRequestEvent)
			{
				NetworkRequestEvent->Trigger();
			}
#endif
			bool bRequestsAreUrgent = IsCookOnTheFlyMode() && IsUsingLegacyCookOnTheFlyScheduling();

			// ExternalRequests usually occur only at the beginning of cook. We create them as a TargetCooked cluster
			// rather than a TargetStaged cluster, so that we can do an initial exploration and queue up a lot of work
			// to do without having to wait for SavePackage results to complete to give us edges to explore.
			TRingBuffer<TUniquePtr<FRequestCluster>>& RequestClusters
				= PackageDatas->GetRequestQueue().GetRequestClusters();
			RequestClusters.Add(MakeUnique<FRequestCluster>(*this, MoveTemp(BuildRequests)));
		}
	}
}

bool FCookDirector::TryCreateRequestCluster(FPackageData& PackageData)
{
	check(PackageData.IsInProgress()); // This should only be called from Pump functions, and only on in-progress Packages
	// Test DesiredReachability=TargetCooked rather than TargetAll; packages can be visited for TargetStaged
	// even while in another state; we only need to demote and restart if we are missing a visit to TargetCooked
	// or Build reachability.
	const EReachability DesiredReachability = GetCookPhase() == ECookPhase::Cook
		? EReachability::TargetCooked : EReachability::Build;
	if (!PackageData.AreAllReachablePlatformsVisitedByCluster(DesiredReachability))
	{
		PackageData.SendToState(EPackageState::Request, ESendFlags::QueueAdd, EStateChangeReason::Discovered);
		return true;
	}
	return false;
}

void FCookDirector::PumpRequests(FTickStackData& StackData, int32& OutNumPushed)
{
	UE_SCOPED_HIERARCHICAL_COOKTIMER(PumpRequests);

	OutNumPushed = 0;
	FRequestQueue& RequestQueue = PackageDatas->GetRequestQueue();
	TPackageDataMap<ESuppressCookReason>& RestartedRequests = RequestQueue.GetRestartedRequests();
	TRingBuffer<FDiscoveryQueueElement>& DiscoveryQueue = RequestQueue.GetDiscoveryQueue();
	TRingBuffer<FPackageData*>& BuildDependencyDiscoveryQueue = RequestQueue.GetBuildDependencyDiscoveryQueue();
	TRingBuffer<TUniquePtr<FRequestCluster>>& RequestClusters = RequestQueue.GetRequestClusters();
	const FCookerTimer& CookerTimer = StackData.Timer;

	// First pump all requestclusters and unclustered/discovered requests that need to create a requestcluster
	for (;;)
	{
		// We completely finish the first cluster before moving on to new or remaining clusters.
		// This prevents the problem of an infinite loop due to having two clusters steal a PackageData
		// back and forth from each other.
		if (!RequestClusters.IsEmpty())
		{
			FRequestCluster& RequestCluster = *RequestClusters.First();
			bool bComplete = false;
			RequestCluster.Process(CookerTimer, bComplete);
			if (bComplete)
			{
				TArray<FPackageData*> RequestsToLoad;
				TArray<TPair<FPackageData*, ESuppressCookReason>> RequestsToDemote;
				TMap<FPackageData*, TArray<FPackageData*>> RequestGraph;
				RequestCluster.ClearAndDetachOwnedPackageDatas(RequestsToLoad, RequestsToDemote, RequestGraph);
				// Some packages might be reachable only on the CookerLoadingPlatform, or on previous cooked packages,
				// because they are excluded on the newly reachable platform.
				// Demote any packages that do not have any platforms needing cooking.
				for (FPackageData*& PackageData : RequestsToLoad)
				{
					check(PackageData->GetState() == EPackageState::Request);
					if (PackageData->GetPlatformsNeedingCommitNumAny(GetCookPhase()) == 0)
					{
						ESuppressCookReason SuppressCookReason = PackageData->HasAnyCookedPlatform() ? ESuppressCookReason::AlreadyCooked :
							ESuppressCookReason::NotReachableOnTarget;
						RequestsToDemote.Add(TPair<FPackageData*,ESuppressCookReason>(PackageData, SuppressCookReason));
						PackageData = nullptr; // Do not RemoveSwap; need to maintain order of the other elements in the list
					}
				}
				RequestsToLoad.Remove(nullptr);
				AssignRequests(RequestsToLoad, RequestQueue, MoveTemp(RequestGraph));
				for (TPair<FPackageData*, ESuppressCookReason>& Pair : RequestsToDemote)
				{
					DemoteToIdle(*Pair.Key, ESendFlags::QueueAdd, Pair.Value);
				}
				OnRequestClusterCompleted(RequestCluster);
				RequestClusters.PopFront(); // RequestCluster reference is now invalidated
			}
		}
		else if (!RestartedRequests.IsEmpty())
		{
			EReachability ClusterReachability = GetCookPhase() == ECookPhase::Cook
				? EReachability::TargetCooked
				: EReachability::Build;
			RequestClusters.Add(MakeUnique<FRequestCluster>(*this, MoveTemp(RestartedRequests), ClusterReachability));
			RestartedRequests.Empty();
		}
		else if (!DiscoveryQueue.IsEmpty())
		{
			if (GetCookPhase() == ECookPhase::Cook)
			{
				// In ERequiredReachability::TargetPlatform we only queue discovered TargetStaged dependencies, to
				// avoid wasting time cooking TargetCooked dependencies that turn out not to be needed. These
				// TargetStaged dependencies come from SavePackage and a few other special cases. In other
				// reachabilities TargetStaged is unused and we queue TargetCooked dependencies.
				TUniquePtr<FRequestCluster> Cluster =
					RequiredReachability == ERequiredReachability::TargetPlatform
					? MakeUnique<FRequestCluster>(*this, FRequestCluster::TargetStagedQueue, DiscoveryQueue)
					: MakeUnique<FRequestCluster>(*this, DiscoveryQueue);
				if (Cluster->NeedsProcessing())
				{
					RequestClusters.Add(MoveTemp(Cluster));
				}
			}
			else
			{
				UE_LOGF(LogCook, Warning,
					"Packages were added to the runtime discovery queue after starting BuildDependencies phase. Ignoring them."
					" The first added package: %ls",
					*DiscoveryQueue.First().PackageData->GetPackageName().ToString());
				DiscoveryQueue.Empty();
			}
		}
		else if (!BuildDependencyDiscoveryQueue.IsEmpty())
		{
			if (GetCookPhase() == ECookPhase::Cook)
			{
				UE_LOGF(LogCook, Error,
					"Packages were added to the build dependency discovery queue before starting BuildDependencies phase. Ignoring them."
					" The first added package: %ls",
					*BuildDependencyDiscoveryQueue.First()->GetPackageName().ToString());
				BuildDependencyDiscoveryQueue.Empty();
			}
			else
			{
				TUniquePtr<FRequestCluster> Cluster = MakeUnique<FRequestCluster>(*this,
					FRequestCluster::BuildDependencyQueue, BuildDependencyDiscoveryQueue);
				if (Cluster->NeedsProcessing())
				{
					RequestClusters.Add(MoveTemp(Cluster));
				}
			}
		}
		else
		{
			break;
		}

		if (CookerTimer.IsActionTimeUp())
		{
			return;
		}
	}

	// After all clusters have been processed, pull a batch of readyrequests into the load state
	COOK_STAT(DetailedCookStats::PeakRequestQueueSize = FMath::Max(DetailedCookStats::PeakRequestQueueSize,
		static_cast<int32>(RequestQueue.ReadyRequestsNum())));
	uint32 NumInBatch = 0;
	while (!RequestQueue.IsReadyRequestsEmpty() && NumInBatch < RequestBatchSize)
	{
		FPackageData* PackageData = RequestQueue.PopReadyRequest();
		check(PackageData->GetState() == EPackageState::Request);
		FPoppedPackageDataScope Scope(*PackageData);
		if (TryCreateRequestCluster(*PackageData))
		{
			continue;
		}
		if (PackageData->IsGenerated() && !CookWorkerClient)
		{
			// We only need to check for this on the CookCoordinator (or in SPCook), because it is at the start of making
			// every package active. CookWorkers do not have the information they need to check for this.
			// 
			// Generated packages cannot be requested before their generator queues them for some generators,
			// because some generators require that they save on the same CooKWorker as the generator
			// (EGeneratedRequiresGenerator::Save) and we don't know that assignment yet, and some generators require
			// that the generator run BeginCacheCookedPlatformData before calling ShouldSplit
			// (RequiresCachedCookedPlatformDataBeforeSplit).
			// Generated packages being queued before their generator queues them can occur during IncrementalValidate
			// incremental cooks: if the generator is up to date, the incremental cook will explore the generator and
			// all of its generated packages, but IncrementalValidate will decide they need to be cooked and will queue
			// them for cooking all at the same time.
			TRefCountPtr<FGenerationHelper> ParentGenerationHelper = PackageData->GetOrFindParentGenerationHelper();
			if (!CookWorkerClient &&
				(!ParentGenerationHelper || !ParentGenerationHelper->GetCoordinatorAPI().HasStartedQueueGeneratedPackages()))
			{
				// If the generated package's generator has not yet called QueueGeneratedPackages, temporarily demote the
				// generated package back to Idle; it will be requeued during QueueGeneratedPackages. Also reset its
				// exploration (which resets its reachability as well), so that we don't early exit from that upcoming
				// QueueDiscoveredPackage call.
				PackageData->ResetExploration(EReachability::TargetAll);
				DemoteToIdle(*PackageData, ESendFlags::QueueAdd, ESuppressCookReason::NotYetReadyForRequest);
				continue;
			}
		}
		if (PackageData->GetPlatformsNeedingCommitNumAny(GetCookPhase()) == 0)
		{
			ESuppressCookReason SuppressCookReason = PackageData->HasAnyCommittedPlatforms()
				? ESuppressCookReason::AlreadyCooked : ESuppressCookReason::NotReachableOnTarget;
			DemoteToIdle(*PackageData, ESendFlags::QueueAdd, SuppressCookReason);
			continue;
		}
		PackageData->SendToState(EPackageState::Load, ESendFlags::QueueAdd, EStateChangeReason::Requested);
		++NumInBatch;
	}
	OutNumPushed += NumInBatch;
	if (DiscoveryQueue.IsEmpty() && RequestClusters.IsEmpty() && RestartedRequests.IsEmpty())
	{
		RequestQueue.NotifyRequestFencePassed(*PackageDatas);
	}
}

void FCookDirector::AssignRequests(TArrayView<FPackageData*> Requests, FRequestQueue& RequestQueue,
	TMap<FPackageData*, TArray<FPackageData*>>&& RequestGraph)
{
	if (Coordinator)
	{
		int32 NumRequests = Requests.Num();
		if (NumRequests == 0)
		{
			return;
		}
		TArray<FWorkerId> Assignments;
		Coordinator->AssignRequests(Requests, Assignments, MoveTemp(RequestGraph));
		check(Assignments.Num() == NumRequests);

		// The Input RequestQueue is in LeafToRoot order, but we want to save in RootToLeaf order,
		// so reverse iterate. This is only important for the Assignment.IsLocal case; the other two
		// cases go into order-independent containers.
		for (int32 Index = NumRequests - 1; Index >= 0; --Index)
		{
			FPackageData* PackageData = Requests[Index];
			FWorkerId Assignment = Assignments[Index];
			if (Assignment.IsInvalid())
			{
				DemoteToIdle(*PackageData, ESendFlags::QueueAdd, ESuppressCookReason::MultiprocessAssignmentError);
			}
			else if (Assignment.IsLocal())
			{
				RequestQueue.AddReadyRequest(PackageData);
			}
			else
			{
				EPackageState NewState = PackageData->IsInStateProperty(EPackageStateProperty::Saving)
					? EPackageState::SaveStalledAssignedToWorker
					: EPackageState::AssignedToWorker;
				PackageData->SendToState(NewState, ESendFlags::QueueAdd, EStateChangeReason::Requested);
				PackageData->SetWorkerAssignment(Assignment);
			}
		}
	}
	else
	{
		TArray<FPackageData*> Shuffled;
		if (bRandomizeCookOrder)
		{
			Shuffled = Requests;
			Algo::RandomShuffle(Shuffled);
			Requests = Shuffled;
		}

		// The Input RequestQueue is in LeafToRoot order, but we want to save in RootToLeaf order,
		// so reverse iterate.
		for (FPackageData* PackageData : ReverseIterate(Requests))
		{
			RequestQueue.AddReadyRequest(PackageData);
		}
	}
}

void FCookDirector::NotifyRemovedFromWorker(FPackageData& PackageData)
{
	check(Coordinator);
	Coordinator->RemoveFromWorker(PackageData);
}

void FCookDirector::DemoteToIdle(FPackageData& PackageData, ESendFlags SendFlags,
	ESuppressCookReason Reason)
{
	if (PackageData.IsInProgress())
	{
		WorkerRequests->ReportDemotion(PackageData, Reason);

		bool bHasCookResult = PackageData.HasAllCookedPlatforms(PlatformManager->GetSessionPlatforms(), true /* bIncludeFailed */);

		// If per-package display is on, write a log statement explaining that the package was reachable but skipped.
		bool bPrintDiagnostic = !bCookListMode &
			!!((GCookProgressDisplay & ((int32)ECookProgressDisplayMode::Instigators | (int32)ECookProgressDisplayMode::PackageNames)));

		// Suppress the message if it's a temporary demotion
		bPrintDiagnostic &= (Reason != ESuppressCookReason::NotYetReadyForRequest);
		// Suppress the message in cases that cause large spam like NotInCurrentPlugin for DLC cooks.
		bPrintDiagnostic &= (Reason != ESuppressCookReason::NotInCurrentPlugin);
		// Incremental cooks: suppress the diagnostic for packages that were incrementally skipped
		bPrintDiagnostic &= !bHasCookResult;
		if (bPrintDiagnostic && IsCookingDLC() && Reason == ESuppressCookReason::AlreadyCooked && LogCook.GetVerbosity() < ELogVerbosity::Verbose)
		{
			bPrintDiagnostic = false;
		}

		if (bPrintDiagnostic)
		{
			TStringBuilder<256> PackageNameStr(InPlace, PackageData.GetPackageName());

			// ExternalActors: Do not send a message for every NeverCook external Actor package; too much spam
			if ((Reason == ESuppressCookReason::NeverCook) || (Reason == ESuppressCookReason::NotReachableOnTarget))
			{
				bPrintDiagnostic &= UE::String::FindFirst(PackageNameStr.ToView(),
					FPackagePath::GetExternalActorsFolderName(), ESearchCase::IgnoreCase) == INDEX_NONE;
				bPrintDiagnostic &= UE::String::FindFirst(PackageNameStr.ToView(),
					FPackagePath::GetExternalObjectsFolderName(), ESearchCase::IgnoreCase) == INDEX_NONE;
			}

			// Reachability: Suppress the diagnostic that were found via cookload reference traversal but are not reachable on the target platforms
			bPrintDiagnostic &= (PackageData.HasInstigatorAny(EReachability::TargetAll) || Reason != ESuppressCookReason::NotReachableOnTarget);

			if (bPrintDiagnostic)
			{
				UE_CLOGF((GCookProgressDisplay & (int32)ECookProgressDisplayMode::Instigators), LogCook, Display,
					"Cooking %ls, Instigator: { %ls } -> Rejected (%ls)", *PackageNameStr,
					*(PackageData.GetInstigatorAny(EReachability::TargetAll).ToString()), LexToString(Reason));
				UE_CLOGF(GCookProgressDisplay & (int32)ECookProgressDisplayMode::PackageNames, LogCook, Display,
					"Cooking %ls -> Rejected (%ls)", *PackageNameStr, LexToString(Reason));
			}
		}

		// If the package is demoted without a cookresult, store the suppressed reason
		if (!bHasCookResult)
		{
			PackageData.SetSuppressCookReason(Reason);
		}

		// The package is not going to reach SavePackage in this process, so clear and stop recording save-time debug
		// data for it. Temporary SuppressCook reasons are exceptions: the package can be requested or reassigned to
		// this process again, so do not clear and stop for them.
		if (Reason != ESuppressCookReason::NotYetReadyForRequest
			&& Reason != ESuppressCookReason::RetractedByCoordinator
			&& Reason != ESuppressCookReason::NotReachableOnTarget)
		{
			DebugRecordCompletedPackage(PackageData);
		}
	}
	PackageData.SendToState(EPackageState::Idle, SendFlags, ConvertToStateChangeReason(Reason));
}

void FCookDirector::DemoteToRequest(FPackageData& PackageData, ESendFlags SendFlags,
	ESuppressCookReason Reason)
{
	if (!PackageData.IsInProgress())
	{
		return;
	}

	UE_LOGF(LogCook, Display, "DemoteToRequest: Package %ls was sent back to request state, with reason %ls.",
		*WriteToString<256>(PackageData.GetPackageName()), LexToString(Reason));
	WorkerRequests->ReportDemotion(PackageData, Reason);
	if (CookWorkerClient)
	{
		PackageData.SendToState(EPackageState::Idle, SendFlags, ConvertToStateChangeReason(Reason));
	}
	else
	{
		EnumRemoveFlags(SendFlags, ESendFlags::QueueAdd);
		TPackageDataMap<ESuppressCookReason>& RestartedRequests = PackageDatas->GetRequestQueue().GetRestartedRequests();
		PackageData.SendToState(EPackageState::Request, SendFlags, ConvertToStateChangeReason(Reason));
		RestartedRequests.Add(&PackageData, Reason);
	}
}

void FCookDirector::PromoteToSaveComplete(FPackageData& PackageData, ESendFlags SendFlags)
{
	if (!PackageData.IsInProgress())
	{
		UE_LOGF(LogCook, Error, "Package %ls is in PromoteToSaveComplete but is not in progress.",
			*PackageData.GetPackageName().ToString());
		FDebug::DumpStackTraceToLog(ELogVerbosity::Warning);
		return;
	}
	WorkerRequests->ReportPromoteToSaveComplete(PackageData);
	DebugRecordCompletedPackage(PackageData);
	PackageData.SendToState(EPackageState::Idle, SendFlags, EStateChangeReason::Saved);
}

void FCookDirector::DebugRecordCompletedPackage(FPackageData& PackageData)
{
	if (!bRuntimeDependenciesDebug)
	{
		return;
	}
	PackageDatas->FindOrAddDebugPackageData(PackageData.GetPackageName(),
		[](FDebugPackageData& DebugData)
		{
			DebugData.bMaybeWillFirstTimeSave = false;
			DebugData.DiscoveredRuntimeDependencies.Empty();
		});
	if (Coordinator)
	{
		Coordinator->RecordDebugCommittedPackage(PackageData.GetPackageName());
	}
}

void FCookDirector::PumpLoads(FTickStackData& StackData, uint32 DesiredQueueLength, int32& OutNumPushed, bool& bOutBusy)
{
	FLoadQueue& LoadQueue = PackageDatas->GetLoadQueue();
	FPackageDataMonitor& Monitor = PackageDatas->GetMonitor();
	bool bIsBlockingUrgencyInProgress = Monitor.GetNumUrgent(EUrgency::Blocking) > 0;
	OutNumPushed = 0;
	bOutBusy = false;

	TSet<FPackageData*>& InProgress = LoadQueue.InProgress;
	TSet<TRefCountPtr<FPackagePreloader>>& ActivePreloads = LoadQueue.ActivePreloads;
	TRingBuffer<TRefCountPtr<FPackagePreloader>>& ReadyForLoads = LoadQueue.ReadyForLoads;

	if (bIsBlockingUrgencyInProgress && !Monitor.GetNumUrgent(EPackageState::Load, EUrgency::Blocking))
	{
		return;
	}

	// Process loads until we reduce the queue size down to the desired size or we hit the max number of loads per batch
	// We do not want to load too many packages without saving because if we hit the memory limit and GC every package
	// we load will have to be loaded again
	while (InProgress.Num() > static_cast<int32>(DesiredQueueLength) && OutNumPushed < LoadBatchSize)
	{
		if (StackData.Timer.IsActionTimeUp())
		{
			return;
		}
		if (bIsBlockingUrgencyInProgress && !Monitor.GetNumUrgent(EPackageState::Load, EUrgency::Blocking))
		{
			return;
		}
		COOK_STAT(DetailedCookStats::PeakLoadQueueSize = FMath::Max(DetailedCookStats::PeakLoadQueueSize, InProgress.Num()));

		if (!ReadyForLoads.IsEmpty())
		{
			TRefCountPtr<FPackagePreloader> Preloader = ReadyForLoads.PopFrontValue();
			FPackageData& PackageData(Preloader->GetPackageData());
			if (PackageData.GetState() == EPackageState::Load)
			{
				// A PackageData is in the load state, and we are done with preloading its imports
				// and are ready to load it.
				// Call extra code to add logging and state-transitioning the package out of load.
				int32 NumPushed;
				LoadPackageInQueue(PackageData, StackData.ResultFlags, NumPushed);
				OutNumPushed += NumPushed;
			}
			else
			{
				// The PackagePreloader is done preloading and needs to be loaded, but its PackageData
				// is in some other state. Just do minimum amount of work to load the package.
				// Note that generated packages do not come through here; they are never added because
				// they are not in any other package's import tree.
				if (PackageData.IsGenerated())
				{
					UE_LOGF(LogCook, Warning,
						"Package %ls is generated but is ReadyForLoad when not in load state. State == %ls, PreloaderState == %ls, CountFromRequestedLoads == %d.",
						*WriteToString<256>(PackageData.GetPackageName()), LexToString(PackageData.GetState()),
						LexToString(Preloader->GetState()), Preloader->GetCountFromRequestedLoads());
				}
				UPackage* UnusedPackage;
				LoadPackageForCooking(PackageData, UnusedPackage, Preloader->GetPreloadReferencer());
				Preloader->PumpLoadsMarkLoadAttemptComplete();
			}

			ProcessUnsolicitedPackages(); // May add new packages into LoadInbox
#if ENABLE_LOW_LEVEL_MEM_TRACKER
			FLowLevelMemTracker::Get().UpdateStatsPerFrame();
#endif
			if (PumpHasExceededMaxMemory(StackData.ResultFlags))
			{
				return;
			}
			continue;
		}

		// Process all values in the inbox until it is empty or we run out of time. Adding values from the inbox may
		// change the front of the PendingKicks priority queue.
		while (FPackagePreloader::PumpLoadsTryStartInboxPackage(*this))
		{
			// Work was done in while condition
			if (StackData.Timer.IsActionTimeUp())
			{
				return;
			}
		}

		// Kick preloads until we run out of preload budget
		while (FPackagePreloader::PumpLoadsTryKickPreload(*this))
		{
			// Work was done in while condition
		}

		// Poll all active preloads
		for (TSet<TRefCountPtr<FPackagePreloader>>::TIterator Iter(ActivePreloads); Iter; ++Iter)
		{
			TRefCountPtr<FPackagePreloader>& IterPreloader = *Iter;
			if (IterPreloader->PumpLoadsIsReadyToLeavePreload())
			{
				TRefCountPtr<FPackagePreloader> Preloader(IterPreloader);
				Iter.RemoveCurrent();
				Preloader->SendToState(EPreloaderState::ReadyForLoad, ESendFlags::QueueAdd);
			}
		}

		// If we did not find any packages ready to load then report the load queue is busy waiting for preloads
		if (ReadyForLoads.IsEmpty())
		{
			bOutBusy = true;
			break;
		}
	}
}

void FCookDirector::LoadPackageInQueue(FPackageData& PackageData, uint32& ResultFlags, int32& OutNumPushed)
{
	UPackage* LoadedPackage = nullptr;
	OutNumPushed = 0;
	TRefCountPtr<FPackagePreloader> Preloader = PackageData.CreatePackagePreloader(nullptr /* InPreloadReferencer */);
	check(Preloader->GetState() == EPreloaderState::ReadyForLoad);

	FName PackageFileName(PackageData.GetFileName());
	if (!PackageData.IsGenerated())
	{
		bool bLoadFullySuccessful = LoadPackageForCooking(PackageData, LoadedPackage, Preloader->GetPreloadReferencer());
		// Mark the load attempt complete before we do any state transition of the PackageData.
		Preloader->PumpLoadsMarkLoadAttemptComplete();
		if (!bLoadFullySuccessful)
		{
			ResultFlags |= COSR_ErrorLoadingPackage;
			UE_LOGF(LogCook, Verbose, "Not cooking package %ls", *PackageFileName.ToString());
			RejectPackageToLoad(PackageData, ESuppressCookReason::LoadError);
			return;
		}
		check(LoadedPackage != nullptr && LoadedPackage->IsFullyLoaded());

		if (LoadedPackage->GetFName() != PackageData.GetPackageName())
		{
			// The PackageName is not the name that we loaded. This can happen due to CoreRedirects.
			// We refuse to cook requests for packages that no longer exist in PumpExternalRequests, but it is possible
			// that a CoreRedirect exists from a (externally requested or requested as a reference) package that still exists.
			// Mark the original PackageName as cooked for all platforms and send a request to cook the new FileName
			FPackageData& OtherPackageData = PackageDatas->AddPackageDataByPackageNameChecked(LoadedPackage->GetFName());
			UE_LOGF(LogCook, Verbose, "Request for %ls received going to save %ls", *PackageFileName.ToString(),
				*OtherPackageData.GetFileName().ToString());
			// Queue as a Staged edge: this is the package the original request resolves to, so it inherits the
			// original's claim on being cooked and staged. It cannot arrive through the initial RequestCluster
			// because only the pre-redirect name is in the FFilePlatformRequests.
			QueueDiscoveredPackage(OtherPackageData,
				FInstigator(EInstigator::CoreRedirect, PackageData.GetPackageName()),
				EDiscoveredPlatformSet::CopyFromInstigator, EDiscoveredEdgeType::Staged);

			PackageData.SetPlatformsCooked(PlatformManager->GetSessionPlatforms(), ECookResult::Succeeded);
			RejectPackageToLoad(PackageData, ESuppressCookReason::Redirected);
			return;
		}
	}
	else
	{
		// Generated packages do not use the preload, so go ahead and mark it complete now. As with regular packages,
		// we need to mark it complete before any state transitions of the PackageData.
		Preloader->PumpLoadsMarkLoadAttemptComplete();
		TRefCountPtr<FGenerationHelper> GenerationHelper = PackageData.TryCreateValidParentGenerationHelper();
		if (!GenerationHelper)
		{
			UE_LOGF(LogCook, Error,
				"Package %ls is a generated package, but ParentGenerator '%ls' is not a generator package. The generated package cannot be loaded.",
				*PackageFileName.ToString(), *PackageData.GetParentGenerator().ToString());
			RejectPackageToLoad(PackageData, ESuppressCookReason::OrphanedGenerated);
			return;
		}
		if (!GenerationHelper->TryReportGenerationManifest())
		{
			RejectPackageToLoad(PackageData, ESuppressCookReason::OrphanedGenerated);
			return;
		}
		FCookGenerationInfo* Info = GenerationHelper->FindInfo(PackageData);
		if (!Info)
		{
			UE_LOGF(LogCook, Error,
				"Package %ls is a generated package but its generator does not have a record of it. It can not be loaded.",
				*PackageFileName.ToString());
			TArray<FString> GeneratedNames;
			for (FCookGenerationInfo& ExistingInfo : GenerationHelper->GetPackagesToGenerate())
			{
				GeneratedNames.Add(ExistingInfo.GetPackageName());
			}
			GeneratedNames.Sort();
			TStringBuilder<1024> GeneratedNamesListStr;
			constexpr int32 MaxCount = 10;
			int32 Count = 0;
			for (const FString& GeneratedName : GeneratedNames)
			{
				if (Count++ >= MaxCount)
				{
					GeneratedNamesListStr << TEXT("\n\t...");
					break;
				}
				GeneratedNamesListStr << TEXT("\n\t") << GeneratedName;
			}
			UE_LOGF(LogCook, Display, "The generator has %d generated packages, but %ls is not one of them:%ls",
				GeneratedNames.Num(), *WriteToString<256>(PackageData.GetPackageName()), *GeneratedNamesListStr);
			RejectPackageToLoad(PackageData, ESuppressCookReason::OrphanedGenerated);
			return;
		}

		LoadedPackage = GenerationHelper->TryCreateGeneratedPackage(*Info, true /* bResetToEmpty */);
		if (!LoadedPackage)
		{
			RejectPackageToLoad(PackageData, ESuppressCookReason::LoadError);
			return;
		}
	}

	if (PackageData.GetPlatformsNeedingCommitNumAny(GetCookPhase()) == 0)
	{
		// Already cooked. This can happen if we needed to load a package that was previously cooked and garbage collected because it is a loaddependency of a new request.
		// Send the package back to idle, nothing further to do with it.
		DemoteToIdle(PackageData, ESendFlags::QueueAddAndRemove, ESuppressCookReason::AlreadyCooked);
		return;
	}

	if (ValidateSourcePackage(PackageData, LoadedPackage) == EDataValidationResult::Invalid)
	{
		if (ValidationArtifact)
		{
			ValidationArtifact->MarkPackageRequiresFullValidation(LoadedPackage->GetFName());
		}

		if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::ValidationErrorsAreFatal))
		{
			UE_LOGF(LogCook, Error, "%ls failed validation", *LoadedPackage->GetName());

			PackageData.SetPlatformsCooked(PlatformManager->GetSessionPlatforms(), ECookResult::Failed);
			RejectPackageToLoad(PackageData, ESuppressCookReason::ValidationError);
			return;
		}

		UE_LOGF(LogCook, Warning, "%ls failed validation", *LoadedPackage->GetName());
	}

	PostLoadPackageFixup(PackageData, LoadedPackage);
	if (!IsCookOnTheFlyMode())
	{
		// EndLoad already flushed the linker; validation and fixup above can read through it again.
		FlushPackageLoaderCache(LoadedPackage);
	}
	PackageData.SetPackage(LoadedPackage);
	PackageData.CreateLoadDependencies();
	PackageData.SendToState(EPackageState::SaveActive, ESendFlags::QueueAddAndRemove, EStateChangeReason::Loaded);
	++OutNumPushed;
}

void FCookDirector::RejectPackageToLoad(FPackageData& PackageData, ESuppressCookReason Reason)
{
	DemoteToIdle(PackageData, ESendFlags::QueueAddAndRemove, Reason);
}

EDataValidationResult FCookDirector::ValidateSourcePackage(FPackageData& PackageData, UPackage* Package)
{
	UE_SCOPED_HIERARCHICAL_COOKTIMER_AND_DURATION(ValidateSourcePackage, DetailedCookStats::ValidationTimeSec);

	// Don't validate packages if validation is disabled
	if (!EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::RunAssetValidation | ECookByTheBookOptions::RunMapValidation))
	{
		return EDataValidationResult::NotValidated;
	}

	// Don't validate packages generated during cook
	if (PackageData.IsGenerated())
	{
		return EDataValidationResult::NotValidated;
	}

	// Don't validate packages that are already cooked
	if (Package->HasAnyPackageFlags(PKG_Cooked))
	{
		return EDataValidationResult::NotValidated;
	}

	FNameBuilder PackageName(Package->GetFName());
	const FStringView ContentRootName = FPackageName::SplitPackageNameRoot(PackageName.ToView(), nullptr);

	// Don't validate Verse packages, as the Verse compiler handles that
	if (FPackageName::IsVersePackage(PackageName.ToView()))
	{
		return EDataValidationResult::NotValidated;
	}

	// When cooking DLC, don't validate anything outside of the DLC plugin
	if (IsCookingDLC() && ContentRootName != CookByTheBookOptions->DlcName)
	{
		return EDataValidationResult::NotValidated;
	}

	// When cooking a project, don't validate any engine content as it may not pass the project specific validators
	if (FApp::HasProjectName())
	{
		if (ContentRootName == TEXTVIEW("Engine"))
		{
			return EDataValidationResult::NotValidated;
		}
		if (TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(ContentRootName);
			Plugin && Plugin->GetLoadedFrom() == EPluginLoadedFrom::Engine)
		{
			return EDataValidationResult::NotValidated;
		}
	}

	// Don't validate packages that won't actually be cooked
	{
		if (!Host.VerifyCanCookPackage(this, Package->GetFName(), /*bLogError*/false))
		{
			return EDataValidationResult::NotValidated;
		}

		bool bShouldCookForAnyPlatform = false;
		for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
		{
			if (Host.ShouldCookForPlatform(Package, TargetPlatform))
			{
				if (const TSet<FName>* NeverCookPackages = PackageTracker->PlatformSpecificNeverCookPackages.Find(TargetPlatform);
					!NeverCookPackages || !NeverCookPackages->Contains(Package->GetFName()))
				{
					bShouldCookForAnyPlatform = true;
					break;
				}
			}
		}
		if (!bShouldCookForAnyPlatform)
		{
			return EDataValidationResult::NotValidated;
		}
	}

#if DEBUG_COOKONTHEFLY 
	UE_LOGF(LogCook, Display, "Validating package %ls", *PackageName);
#endif

	const bool bLogErrorsAsWarnings = !EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::ValidationErrorsAreFatal);
	EDataValidationResult FinalValidationResult = EDataValidationResult::NotValidated;

	UObject* Map = Package->HasAnyPackageFlags(PKG_ContainsMap) ? Host.FindMap(Package) : nullptr;
	const bool bRunCleanupWorld = Map && Host.BeginMapValidation(Map);

	// Run asset validation if requested
	if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::RunAssetValidation) && FDelegates::ValidateSourcePackage.IsBound())
	{
		FCookLoadScope CookLoadScope(ECookLoadType::EditorOnly);
		
		TArray<FAssetData> ExternalObjects = GetExternalObjectsForPackageValidation(Package->GetFName(), Map != nullptr);
		if (ValidationArtifact)
		{
			ValidationArtifact->FilterExternalPackagesToValidate(Package->GetFName(), ExternalObjects);
		}

		FMessageLogScopedOverride AssetCheckLogOverride(UE::DataValidation::MessageLogName);
		if (bLogErrorsAsWarnings)
		{
			AssetCheckLogOverride.RemapMessageSeverity(EMessageSeverity::Error, EMessageSeverity::Warning);
		}

		TGuardValue<bool> LogErrorsAsWarnings(GWarn->TreatErrorsAsWarnings, GWarn->TreatErrorsAsWarnings || bLogErrorsAsWarnings);

		FDataValidationContext ValidationContext(IsRunningCookCommandlet(), EDataValidationUsecase::Save, ExternalObjects);
		const EDataValidationResult ValidationResult = FDelegates::ValidateSourcePackage.Execute(Package, ValidationContext);
		FinalValidationResult = CombineDataValidationResults(FinalValidationResult, ValidationResult);
	}

	// Run map validation if requested
	if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::RunMapValidation) && Map)
	{
		static const FName NAME_MapCheck = "MapCheck";

		FMessageLogScopedOverride MapCheckLogOverride(NAME_MapCheck);
		if (bLogErrorsAsWarnings)
		{
			MapCheckLogOverride.RemapMessageSeverity(EMessageSeverity::Error, EMessageSeverity::Warning);
		}

		TGuardValue<bool> LogErrorsAsWarnings(GWarn->TreatErrorsAsWarnings, GWarn->TreatErrorsAsWarnings || bLogErrorsAsWarnings);

		Host.CheckMap(Map);
		
		FMessageLog MapCheckLog(NAME_MapCheck);
		if (MapCheckLog.NumMessages(EMessageSeverity::Error) > 0)
		{
			FinalValidationResult = EDataValidationResult::Invalid;
		}
	}

	if (bRunCleanupWorld)
	{
		Host.EndMapValidation(Map);
	}

	return FinalValidationResult;
}

void FCookDirector::QueueDiscoveredPackage(FPackageData& PackageData,
	FInstigator&& Instigator, FDiscoveredPlatformSet&& ReachablePlatforms,
	EDiscoveredEdgeType EdgeType)
{
	QueueDiscoveredPackage(PackageData, MoveTemp(Instigator), MoveTemp(ReachablePlatforms), EdgeType,
		EUrgency::Normal, nullptr /* ParentGenerationHelper */);
}

void FCookDirector::QueueDiscoveredPackage(FPackageData& PackageData,
	FInstigator&& Instigator, FDiscoveredPlatformSet&& ReachablePlatforms,
	EDiscoveredEdgeType EdgeType, EUrgency Urgency,
	FGenerationHelper* ParentGenerationHelper)
{
	TArray<const ITargetPlatform*, TInlineAllocator<ExpectedMaxNumPlatforms>> BufferPlatforms;
	// In ERequiredReachability::TargetPlatform we only QueueForDiscovery on discovered TargetStaged
	// dependencies, from SavePackage and a few other special cases. In other reachabilities TargetStaged
	// is unused and we queue and search TargetCooked. TargetAll handles both of those cases.
	EReachability DiscoveredReachability =
		Instigator.Category == EInstigator::BuildDependency ? EReachability::Build : EReachability::TargetAll;
	TConstArrayView<const ITargetPlatform*> DiscoveredPlatforms = ReachablePlatforms.GetPlatformsAny(*this,
		&Instigator, TConstArrayView<const ITargetPlatform*>(), DiscoveredReachability, BufferPlatforms);
	if (Instigator.Category != EInstigator::ForceExplorableSaveTimeSoftDependency &&
		PackageData.IsReachableAllPlatformsAllReachability(DiscoveredReachability, DiscoveredPlatforms))
	{
		// Not a new discovery; ignore
		return;
	}

	if (PackageData.IsGenerated() && !EnumHasAnyFlags(DiscoveredReachability, EReachability::TargetAll))
	{
		// We don't allow Reachability types other than the Target types for generated packages because they
		// should be unnecessary, and it would add complexity to handle them. QueueDiscoveredPackage calls from
		// CookSavePackage (or anywhere) are supposed to be skipped for generated packages for reachability other
		// than Runtime; log a warning if one occurs and early-exit.
		UE_LOGF(LogCook, Warning,
			"QueueDiscoveredPackage called for generated package %ls, with DiscoveredReachability bits == 0x%x and Instigator == %ls. "
			"Generated packages are only supposed to be reported as discoverable for EReachability::TargetAll. Ignoring the report.",
			*PackageData.GetPackageName().ToString(), (uint32)DiscoveredReachability, *Instigator.ToString());
		return;
	}

	if (RequiredReachability == ERequiredReachability::TargetPlatform
		&& EdgeType == EDiscoveredEdgeType::Cooked
		// BuildDependency discoveries drive the Build search, which this reachability does not change.
		&& EnumHasAnyFlags(DiscoveredReachability, EReachability::TargetAll))
	{
		// In TargetPlatform reachability, we only queue for discovery TargetStaged references - references that are
		// made from the output of SavePackage and so should be staged - but the caller has specified this is merely
		// a TargetCooked reference, from e.g. AssetRegistry dependencies. Ignore the reference.
		if (bRuntimeDependenciesDebug && !Instigator.Referencer.IsNone())
		{
			FPackageData* ReferencerData = PackageDatas->FindPackageDataByPackageName(Instigator.Referencer);
			if (ReferencerData)
			{
				DebugRecordDiscoveredPackage(PackageData, *ReferencerData, Instigator);
			}
		}
		return;
	}

	WorkerRequests->QueueDiscoveredPackage(*this, PackageData, MoveTemp(Instigator), MoveTemp(ReachablePlatforms),
		Urgency, ParentGenerationHelper);
}

void FCookDirector::QueueDiscoveredPackageOnCoordinator(FPackageData& PackageData,
	FInstigator&& Instigator, FDiscoveredPlatformSet&& ReachablePlatforms,
	EUrgency Urgency)
{
	if (CookOnTheFlyRequestManager)
	{
		if (PackageData.IsGenerated())
		{
			CookOnTheFlyRequestManager->OnPackageGenerated(PackageData.GetPackageName());
		}
		if (!CookOnTheFlyRequestManager->ShouldUseLegacyScheduling())
		{
			return;
		}
	}

	if (CookByTheBookOptions->bSkipHardReferences &&
		(Instigator.Category != EInstigator::GeneratedPackage))
	{
		// -cooksinglepackage: the cook is deliberately not allowed to grow, with the exception of generated
		// packages, they are effectively part of the requested package.
		return;
	}

	// Whether a discovery belongs in the TargetStaged search is decided by the EDiscoveredEdgeType its caller
	// passed to QueueDiscoveredPackage, which drops it there if it does not. Anything that reaches this point has
	// already passed that test, including reports relayed from a CookWorker, which the worker filtered before
	// sending.
	PackageData.QueueAsDiscovered(MoveTemp(Instigator), MoveTemp(ReachablePlatforms), Urgency);
}

void FCookDirector::OnRemoveSessionPlatform(const ITargetPlatform* TargetPlatform, int32 RemovedIndex)
{
	for (FDiscoveryQueueElement& Element : PackageDatas->GetRequestQueue().GetDiscoveryQueue())
	{
		Element.ReachablePlatforms.OnRemoveSessionPlatform(TargetPlatform, RemovedIndex);
	}
	for (TUniquePtr<FRequestCluster>& Cluster : PackageDatas->GetRequestQueue().GetRequestClusters())
	{
		Cluster->OnRemoveSessionPlatform(TargetPlatform);
	}
	PackageDatas->OnRemoveSessionPlatform(TargetPlatform);
	WorkerRequests->OnRemoveSessionPlatform(TargetPlatform);
}

void FCookDirector::OnBeforePlatformAddedToSession(const ITargetPlatform* TargetPlatform)
{
	for (TUniquePtr<FRequestCluster>& Cluster : PackageDatas->GetRequestQueue().GetRequestClusters())
	{
		Cluster->OnBeforePlatformAddedToSession(TargetPlatform);
	}
}

void FCookDirector::OnPlatformAddedToSession(const ITargetPlatform* TargetPlatform)
{
	for (FDiscoveryQueueElement& Element : PackageDatas->GetRequestQueue().GetDiscoveryQueue())
	{
		Element.ReachablePlatforms.OnPlatformAddedToSession(TargetPlatform);
	}
}

void FCookDirector::TickNetwork()
{
	// Only CookOnTheFly handles network requests
	// It is not safe to call PruneUnreferencedSessionPlatforms in CookByTheBook because StartCookByTheBook does not AddRef its session platforms
	check(IsCookOnTheFlyMode());
	if (IsInSession())
	{
		if (!bCookOnTheFlyExternalRequests)
		{
			PlatformManager->PruneUnreferencedSessionPlatforms(*this);
		}
	}
	else
	{
		// Process callbacks in case there is a callback pending that needs to create a session
		TArray<FSchedulerCallback> Callbacks;
		if (WorkerRequests->DequeueSchedulerCallbacks(Callbacks))
		{
			for (FSchedulerCallback& Callback : Callbacks)
			{
				Callback();
			}
		}
	}
}

EPollStatus FCookDirector::QueueGeneratedPackages(FGenerationHelper& GenerationHelper,
	FPackageData& PackageData)
{
	FCookGenerationInfo& Info = GenerationHelper.GetOwnerInfo();

	UPackage* Owner = PackageData.GetPackage();
	FName OwnerName = Owner->GetFName();
	if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_QueueGeneratedPackages)
	{
		// Get the Target reachability of the generator so we know whether to mark the instigator of the generated packages
		// as TargetAll or merely TargetCooked. Generated packages must be cooked at once on all session platforms; read
		// its reachability from the first session platform.
		FPackagePlatformData* ReachabilityPlatform = !PlatformManager->GetSessionPlatforms().IsEmpty() ?
			GenerationHelper.GetOwner().FindPlatformData(PlatformManager->GetSessionPlatforms()[0])
			: nullptr;
		EReachability GeneratorTargetReachability = ReachabilityPlatform ? ReachabilityPlatform->GetReachability()
			: EReachability::TargetAll;
		GeneratorTargetReachability = EnumHasAnyFlags(GeneratorTargetReachability, EReachability::TargetStaged)
			? EReachability::TargetAll : EReachability::TargetCooked;

		GenerationHelper.StartQueueGeneratedPackages(*this);
		for (const FCookGenerationInfo& ChildInfo: GenerationHelper.GetPackagesToGenerate())
		{
			FPackageData* ChildPackageData = ChildInfo.PackageData;
			// Set the Instigator now rather than delaying it until the discovery queue is processed.
			ChildPackageData->SetInstigator(GenerationHelper, GeneratorTargetReachability,
				FInstigator(EInstigator::GeneratedPackage, OwnerName));
			// The urgency of generated packages must be at least as high as the generator to satisfy the contract of 
			// making the generator urgent. By default they are High urgency rather than Normal so that they are saved 
			// quickly, so that we release the memory used by their generator for them.
			EUrgency Urgency = PackageData.GetUrgency() > EUrgency::High ? PackageData.GetUrgency() : EUrgency::High;

			// Queue the package for cooking. Use a Staged edge because a generated package is not a reference the
			// generator happens to make, it is part of the generator's own cook output, and the generator's cook
			// is incomplete without it.
			QueueDiscoveredPackage(*ChildPackageData,
				FInstigator(ChildPackageData->GetInstigatorAny(GeneratorTargetReachability)),
				EDiscoveredPlatformSet::CopyFromInstigator, EDiscoveredEdgeType::Staged, Urgency,
				&GenerationHelper);
		}
		GenerationHelper.EndQueueGeneratedPackages(*this);
	}
	return EPollStatus::Success;
}

EPollStatus FCookDirector::PrepareSaveGenerationPackage(FGenerationHelper& GenerationHelper,
	FPackageData& PackageData, FCookerTimer& Timer, bool bPrecaching)
{
	FCookGenerationInfo* InfoPtr = GenerationHelper.FindInfo(PackageData);
	if (!InfoPtr)
	{
		UE_LOGF(LogCook, Error, "Generated package %ls is missing its generation data and cannot be saved.",
			*PackageData.GetPackageName().ToString());
		return EPollStatus::Error;
	}
	FCookGenerationInfo& Info(*InfoPtr);

	if (PackageData.GetSaveSubState() <= ESaveSubState::CheckForIsGenerated)
	{
		// We cannot proceed with Populate,PreSave,Save,PostSave on the generator until after
		// QueuedGeneratedPackagesFencePassed, because we might discover during processing of that fence that we are
		// not allowed to save the generator package.
		if (Info.IsGenerator() && !GenerationHelper.IsQueuedGeneratedPackagesFencePassed())
		{
			return EPollStatus::Incomplete;
		}
	}

	// If we moved a FPendingCookedPlatformData object between generator and a generated package, wait for it
	// to complete before we allow the generator or moved generated package to proceed. For simplicity, we currently
	// block all generated packages from proceeding rather than keeping track of which ones have the pending objects.
	if (GenerationHelper.HasBlockingPendingCookedPlatformDataObjects())
	{
		return EPollStatus::Incomplete;
	}

	if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_PreMoveCookedPlatformData_WaitingForIsLoaded)
	{
		// Both Generator packages and Generated packages should wait for all IsCachedCookedPlatformData
		// to finish before they start BeginCache calls on the objects to move.
		if (PackageData.GetNumPendingCookedPlatformData() > 0)
		{
			return EPollStatus::Incomplete;
		}

		// If generator should not save until after generated, stall it here
		if (Info.IsGenerator()
			&& FGenerationHelper::IsGeneratedSavedFirst()
			// Splitters that declare DoesGeneratedRequireGenerator=Save ignore the global setting and
			// never wait for generated to save
			&& GenerationHelper.DoesGeneratedRequireGenerator() <
				ICookPackageSplitter::EGeneratedRequiresGenerator::Save)
		{
			if (GenerationHelper.IsWaitingForQueueResults())
			{
				return EPollStatus::Incomplete;
			}
			for (FCookGenerationInfo& GeneratedInfo : GenerationHelper.GetPackagesToGenerate())
			{
				if (GeneratedInfo.PackageData->IsInProgress())
				{
					return EPollStatus::Incomplete;
				}
			}
		}

		// If generated should not save until after generator, stall it here
		if (!Info.IsGenerator()
			&& (FGenerationHelper::IsGeneratorSavedFirst()
			// Splitters that declare DoesGeneratedRequireGenerator=Save ignore the global setting and
			// always wait for the generator to save
				|| GenerationHelper.DoesGeneratedRequireGenerator() >= 
					ICookPackageSplitter::EGeneratedRequiresGenerator::Save))
		{
			if (GenerationHelper.GetOwner().IsInProgress())
			{
				return EPollStatus::Incomplete;
			}
		}
		PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_PreMoveCookedPlatformData_WaitingForIsLoaded);
	}

	// GeneratedPackagesForPopulate is used by multiple steps, recreate it when needed each time we come in to this function
	TArray<ICookPackageSplitter::FGeneratedPackageForPopulate> GeneratedPackagesForPopulate;
	if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_FinishCacheObjectsToMove)
	{
		if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_BeginCacheObjectsToMove)
		{
			EPollStatus Result = BeginCacheObjectsToMove(GenerationHelper, Info, Timer, GeneratedPackagesForPopulate);
			if (Result != EPollStatus::Success)
			{
				return Result;
			}
			PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_BeginCacheObjectsToMove);
		}
		check(PackageData.GetSaveSubState() <= ESaveSubState::Generation_FinishCacheObjectsToMove);
		if (PackageData.GetNumPendingCookedPlatformData() > 0 ||
			GenerationHelper.HasBlockingPendingCookedPlatformDataObjects())
		{
			return EPollStatus::Incomplete;
		}
		bool bFoundNewObjects;
		EPollStatus Result = Info.RefreshPackageObjects(GenerationHelper, PackageData.GetPackage(), bFoundNewObjects,
			ESaveSubState::Generation_BeginCacheObjectsToMove);
		if (Result != EPollStatus::Success)
		{
			return Result;
		}
		if (bFoundNewObjects)
		{
			// Call this function recursively to reexecute CallBeginCacheOnObjects in BeginCacheObjectsToMove.
			// Note that RefreshPackageObjects checked for too many recursive calls and ErrorExited if so.
			return PrepareSaveGenerationPackage(GenerationHelper, PackageData, Timer, bPrecaching);
		}
		PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_FinishCacheObjectsToMove);
	}

	if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_CallPreSave)
	{
		if (bPrecaching)
		{
			// We're not allowed to PreSave when precaching, because we want to avoid garbagecollection in between
			// PreSaving and PostSaving the package, so we need to not PreSave until we're ready to save.
			return EPollStatus::Incomplete;
		}

		EPollStatus Result;
		if (Info.IsGenerator())
		{
			Result = PreSaveGeneratorPackage(PackageData, GenerationHelper, Info, GeneratedPackagesForPopulate);
		}
		else
		{
			Result = TryPreSaveGeneratedPackage(GenerationHelper, Info);
		}
		if (Result != EPollStatus::Success)
		{
			return Result;
		}
		PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_CallPreSave);
	}

	if (PackageData.GetSaveSubState() <= ESaveSubState::LastCookedPlatformData_WaitingForIsLoaded)
	{
		if (PackageData.GetSaveSubState() <= ESaveSubState::LastCookedPlatformData_CallingBegin)
		{
			EPollStatus Result = BeginCachePostMove(GenerationHelper, Info, Timer);
			if (Result != EPollStatus::Success)
			{
				return Result;
			}
			PackageData.SetSaveSubStateComplete(ESaveSubState::LastCookedPlatformData_CallingBegin);
		}
		check(PackageData.GetSaveSubState() <= ESaveSubState::LastCookedPlatformData_WaitingForIsLoaded);
		if (PackageData.GetNumPendingCookedPlatformData() > 0)
		{
			return EPollStatus::Incomplete;
		}
		bool bFoundNewObjects;
		EPollStatus Result = Info.RefreshPackageObjects(GenerationHelper, PackageData.GetPackage(), bFoundNewObjects,
			ESaveSubState::LastCookedPlatformData_CallingBegin);
		if (Result != EPollStatus::Success)
		{
			return Result;
		}
		if (bFoundNewObjects)
		{
			// Call this function recursively to reexecute CallBeginCacheOnObjects in BeginCachePostMove
			// Note that RefreshPackageObjects checked for too many recursive calls and ErrorExited if so.
			return PrepareSaveGenerationPackage(GenerationHelper, PackageData, Timer, bPrecaching);
		}

		PackageData.SetSaveSubStateComplete(ESaveSubState::LastCookedPlatformData_WaitingForIsLoaded);
	}
	check(PackageData.GetSaveSubState() == ESaveSubState::ReadyForSave);

	return EPollStatus::Success;
}

EPollStatus FCookDirector::BeginCacheObjectsToMove(FGenerationHelper& GenerationHelper,
	FCookGenerationInfo& Info, FCookerTimer& Timer,
	TArray<ICookPackageSplitter::FGeneratedPackageForPopulate>& GeneratedPackagesForPopulate)
{
	FPackageData& PackageData(*Info.PackageData);
	UPackage* Package = PackageData.GetPackage();
	if (!Package)
	{
		UE_LOGF(LogCook, Error,
			"CookPackageSplitter is missing package during BeginCacheObjectsToMove. PackageName: %ls.",
			*PackageData.GetPackageName().ToString());
		return EPollStatus::Error;
	}

	if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_CallObjectsToMove)
	{
		bool bGeneratedRequiresGeneratorPopulate = GenerationHelper.DoesGeneratedRequireGenerator()
			>= ICookPackageSplitter::EGeneratedRequiresGenerator::Populate;
		if (Info.IsGenerator() || bGeneratedRequiresGeneratorPopulate)
		{
			bool bPopulateCallAllowed = bGeneratedRequiresGeneratorPopulate ||
				(Info.IsGenerator() && GenerationHelper.IsSaveGenerator());
			if (!GenerationHelper.TryCallPopulateGeneratorPackage(GeneratedPackagesForPopulate, bPopulateCallAllowed))
			{
				return EPollStatus::Error;
			}
		}
		TArray<UObject*> ObjectsToMove;
		if (Info.IsGenerator())
		{
			ObjectsToMove.Reserve(GenerationHelper.GetOwnerObjectsToMove().Num());
			for (const FWeakObjectPtr& ObjectToMove : GenerationHelper.GetOwnerObjectsToMove())
			{
				UObject* Object = ObjectToMove.Get();
				if (Object)
				{
					ObjectsToMove.Add(Object);
				}
			}
		}
		else
		{
			if (!GenerationHelper.TryCallPopulateGeneratedPackage(Info, ObjectsToMove))
			{
				return EPollStatus::Error;
			}
		}

		Info.TakeOverCachedObjectsAndAddMoved(GenerationHelper, PackageData.GetCachedObjectsInOuter(), ObjectsToMove);
		PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_CallObjectsToMove);
	}

	EPollStatus Result = CallBeginCacheOnObjects(PackageData, Package, PackageData.GetCachedObjectsInOuter(),
		PackageData.GetCookedPlatformDataNextIndex(), Timer);
	if (Result != EPollStatus::Success)
	{
		return Result;
	}
	return EPollStatus::Success;
}

EPollStatus FCookDirector::PreSaveGeneratorPackage(FPackageData& PackageData,
	FGenerationHelper& GenerationHelper, FCookGenerationInfo& Info,
	TArray<ICookPackageSplitter::FGeneratedPackageForPopulate>& GeneratedPackagesForPopulate)
{
	UPackage* Package = PackageData.GetPackage();
	ICookPackageSplitter* Splitter = GenerationHelper.GetCookPackageSplitterInstance();
	UObject* SplitDataObject = GenerationHelper.FindOrLoadSplitDataObject();
	if (!Package || !Splitter || !SplitDataObject)
	{
		UE_LOGF(LogCook, Error, "CookPackageSplitter is missing %ls during PreSaveGeneratorPackage. PackageName: %ls.",
			(!Package ? TEXT("Package") : (!Splitter ? TEXT("Splitter") : TEXT("SplitDataObject"))),
			*PackageData.GetPackageName().ToString());
		return EPollStatus::Error;
	}

	if (!TryConstructGeneratedPackagesForPopulate(PackageData, GenerationHelper, GeneratedPackagesForPopulate))
	{
		UE_LOGF(LogCook, Error, "PackageSplitter unexpected failure: could not Construct GeneratedPackagesForPopulate. Splitter=%ls",
			*GenerationHelper.GetSplitDataObjectName().ToString());
		return EPollStatus::Error;
	}

	CookPackageSplitter::FPopulateContextData PopulateData;
	// By Contract we do not call PreSaveGeneratorPackage if not saving generator, but we execute the rest of this
	// function so that other GenerationHelper code can rely on the support tasks for the PreSave being done.
	if (GenerationHelper.IsSaveGenerator())
	{
		FScopedCookActivePackage ScopedActivePackage(GenerationHelper.GetOwner().GetPackageName(),
#if UE_WITH_OBJECT_HANDLE_TRACKING
			PackageAccessTrackingOps::NAME_CookerBuildObject
#else
			FName()
#endif
		);
		TGuardValueAccessors<bool> ScopedIsCookerLoadingPackage(UE::GetIsCookerLoadingPackage, UE::SetIsCookerLoadingPackage, true);

		ICookPackageSplitter::FPopulateContext PopulateContext(PopulateData);
		PopulateData.OwnerPackage = Package;
		PopulateData.OwnerObject = SplitDataObject;
		PopulateData.GeneratedPackages = GeneratedPackagesForPopulate;

		PRAGMA_DISABLE_DEPRECATION_WARNINGS;
		bool bPreSaveSucceeded = Splitter->PreSaveGeneratorPackage(PopulateData.OwnerPackage, PopulateData.OwnerObject,
			GeneratedPackagesForPopulate, PopulateData.KeepReferencedPackages);
		Splitter->WarnIfDeprecatedVirtualNotCalled(TEXT("PreSaveGeneratorPackage"));
		PRAGMA_ENABLE_DEPRECATION_WARNINGS;
		bPreSaveSucceeded = Splitter->PreSaveGeneratorPackage(PopulateContext) && bPreSaveSucceeded;
		if (!bPreSaveSucceeded)
		{
			UE_LOGF(LogCook, Error, "PackageSplitter returned false from PreSaveGeneratorPackage. Splitter=%ls",
				*GenerationHelper.GetSplitDataObjectName().ToString());
			return EPollStatus::Error;
		}
	}
	Info.AddKeepReferencedPackages(GenerationHelper, PopulateData.KeepReferencedPackages);

	return EPollStatus::Success;
}

bool FCookDirector::TryConstructGeneratedPackagesForPopulate(FPackageData& PackageData, FGenerationHelper& GenerationHelper,
	TArray<ICookPackageSplitter::FGeneratedPackageForPopulate>& GeneratedPackagesForPopulate)
{
	if (GeneratedPackagesForPopulate.Num() > 0)
	{
		// Already constructed, save time by early exiting
		return true;
	}

	// We need to find or (create empty stub packages for) each of the PackagesToGenerate so that PreSaveGeneratorPackage
	// can refer to them to create hardlinks in the cooked Generator package.
	TArrayView<FCookGenerationInfo> PackagesToGenerate = GenerationHelper.GetPackagesToGenerate();
	GeneratedPackagesForPopulate.Reserve(PackagesToGenerate.Num());
	for (FCookGenerationInfo& Info : PackagesToGenerate)
	{
		ICookPackageSplitter::FGeneratedPackageForPopulate& SplitterData = GeneratedPackagesForPopulate.Emplace_GetRef();
		SplitterData.RelativePath = Info.RelativePath;
		SplitterData.GeneratedRootPath = Info.GeneratedRootPath;
		SplitterData.bCreatedAsMap = Info.IsCreateAsMap();
		SplitterData.Package = GenerationHelper.TryCreateGeneratedPackage(Info, false /* bResetToEmpty */);
		if (!SplitterData.Package)
		{
			return false;
		}
	}
	return true;
}

EPollStatus FCookDirector::BeginCachePostMove(FGenerationHelper& GenerationHelper,
	FCookGenerationInfo& Info, FCookerTimer& Timer)
{
	FPackageData& PackageData(*Info.PackageData);
	UPackage* Package = PackageData.GetPackage();
	ICookPackageSplitter* Splitter = GenerationHelper.GetCookPackageSplitterInstance();
	UObject* SplitDataObject = GenerationHelper.FindOrLoadSplitDataObject();
	if (!Package || !Splitter || !SplitDataObject)
	{
		UE_LOGF(LogCook, Error, "CookPackageSplitter is missing %ls during BeginCachePostMove. PackageName: %ls.",
			(!Package ? TEXT("Package") : (!Splitter ? TEXT("Splitter") : TEXT("SplitDataObject"))),
			*PackageData.GetPackageName().ToString());
		return EPollStatus::Error;
	}

	if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_CallGetPostMoveObjects)
	{
		bool bFoundNewObjects;
		EPollStatus Result = Info.RefreshPackageObjects(GenerationHelper, Package, bFoundNewObjects,
			ESaveSubState::Last);
		if (Result != EPollStatus::Success)
		{
			return Result;
		}
		PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_CallGetPostMoveObjects);
	}

	EPollStatus Result = CallBeginCacheOnObjects(PackageData, Package, PackageData.GetCachedObjectsInOuter(),
		PackageData.GetCookedPlatformDataNextIndex(), Timer);
	if (PackageData.GetNumPendingCookedPlatformData() > 0 &&
		!GenerationHelper.GetCookPackageSplitterInstance()->UseInternalReferenceToAvoidGarbageCollect() &&
		!Info.HasIssuedUndeclaredMovedObjectsWarning())
	{
		UObject* FirstPendingObject = nullptr;
		FString FirstPendingObjectName;
		PackageDatas->ForEachPendingCookedPlatformData([&PackageData, &FirstPendingObject, &FirstPendingObjectName]
		(const FPendingCookedPlatformData& Pending)
		{
			if (&Pending.PackageData == &PackageData)
			{
				FString ObjectName = Pending.Object.IsValid() ? Pending.Object.Get()->GetPathName() : TEXT("");
				if (ObjectName.Len() && (!FirstPendingObject || ObjectName < FirstPendingObjectName))
				{
					FirstPendingObject = Pending.Object.Get();
					FirstPendingObjectName = MoveTemp(ObjectName);
				}
			}
		});
		UE_LOGF(LogCook, Warning,
			"CookPackageSplitter created or moved objects during %ls that are not yet ready to save. This will cause an error if garbage collection runs before the package is saved.\n"
			"Change the splitter's %ls to construct new objects and declare existing objects that will be moved from other packages.\n"
			"SplitterObject: %ls%ls\n"
			"NumPendingObjects: %d, FirstPendingObject: %ls",
			Info.IsGenerator() ? TEXT("PreSaveGeneratorPackage") : TEXT("PreSaveGeneratedPackage"),
			Info.IsGenerator() ? TEXT("PopulateGeneratorPackage") : TEXT("PopulateGeneratedPackage"),
			*SplitDataObject->GetFullName(),
			Info.IsGenerator() ? TEXT("") : *FString::Printf(TEXT("\nGeneratedPackage: %s"), *PackageData.GetPackageName().ToString()),
			PackageData.GetNumPendingCookedPlatformData(),
			FirstPendingObject ? *FirstPendingObject->GetFullName() : TEXT("<unknown>"));
		Info.SetHasIssuedUndeclaredMovedObjectsWarning(true);
	}
	if (Result != EPollStatus::Success)
	{
		return Result;
	}

	return EPollStatus::Success;
}

EPollStatus FCookDirector::TryPreSaveGeneratedPackage(FGenerationHelper& GenerationHelper,
	FCookGenerationInfo& GeneratedInfo)
{
	FPackageData& GeneratedPackageData = *GeneratedInfo.PackageData;
	const FString GeneratedPackageName = GeneratedPackageData.GetPackageName().ToString();
	UPackage* OwnerPackage = GenerationHelper.FindOrLoadOwnerPackage(*this);
	if (!OwnerPackage)
	{
		UE_LOGF(LogCook, Error,
			"TryPreSaveGeneratedPackage: could not load ParentGeneratorPackage %ls for GeneratedPackage %ls",
			*GenerationHelper.GetOwner().GetPackageName().ToString(), *GeneratedPackageName);
		return EPollStatus::Error;
	}
	UPackage* GeneratedPackage = GeneratedPackageData.GetPackage();
	check(GeneratedPackage); // We would have been kicked out of save if the package were gone

	UObject* OwnerObject = GenerationHelper.FindOrLoadSplitDataObject();
	if (!OwnerObject)
	{
		UE_LOGF(LogCook, Error,
			"TryPreSaveGeneratedPackage could not find the original splitting object. Generated package can not be created. Splitter=%ls, Generated=%ls.",
			*GenerationHelper.GetSplitDataObjectName().ToString(), *GeneratedPackageName);
		return EPollStatus::Error;
	}

	ICookPackageSplitter* Splitter = GenerationHelper.GetCookPackageSplitterInstance();

	// Call the CookPackageSplitterInstance's PreSave hook for the package and pass name and other information about
	// the GeneratedPackage so the splitter can properly setup any internal reference to this package (e.g.
	// SoftObjectPath to the package).
	ICookPackageSplitter::FGeneratedPackageForPopulate GeneratedPackagePopulateData;
	GeneratedPackagePopulateData.RelativePath = GeneratedInfo.RelativePath;
	GeneratedPackagePopulateData.GeneratedRootPath = GeneratedInfo.GeneratedRootPath;
	GeneratedPackagePopulateData.Package = GeneratedPackage;
	GeneratedPackagePopulateData.bCreatedAsMap = GeneratedInfo.IsCreateAsMap();
	CookPackageSplitter::FPopulateContextData PopulateData;
	{
		FScopedCookActivePackage ScopedActivePackage(GenerationHelper.GetOwner().GetPackageName(),
#if UE_WITH_OBJECT_HANDLE_TRACKING
			PackageAccessTrackingOps::NAME_CookerBuildObject
#else
			FName()
#endif
		);
		TGuardValueAccessors<bool> ScopedIsCookerLoadingPackage(UE::GetIsCookerLoadingPackage, UE::SetIsCookerLoadingPackage, true);

		ICookPackageSplitter::FPopulateContext PopulateContext(PopulateData);
		PopulateData.OwnerPackage = OwnerPackage;
		PopulateData.OwnerObject = OwnerObject;
		PopulateData.TargetGeneratedPackage = &GeneratedPackagePopulateData;

		PRAGMA_DISABLE_DEPRECATION_WARNINGS;
		bool bPreSaveSucceeded = Splitter->PreSaveGeneratedPackage(PopulateData.OwnerPackage, PopulateData.OwnerObject,
			*PopulateData.TargetGeneratedPackage, PopulateData.KeepReferencedPackages);
		Splitter->WarnIfDeprecatedVirtualNotCalled(TEXT("PreSaveGeneratedPackage"));
		PRAGMA_ENABLE_DEPRECATION_WARNINGS;
		bPreSaveSucceeded = Splitter->PreSaveGeneratedPackage(PopulateContext) && bPreSaveSucceeded;
		if (!bPreSaveSucceeded)
		{
			UE_LOGF(LogCook, Error, "PackageSplitter returned false from PreSaveGeneratedPackage. Splitter=%ls, Generated=%ls.",
				*GenerationHelper.GetSplitDataObjectName().ToString(), *GeneratedPackageName);
			return EPollStatus::Error;
		}
	}
	GeneratedInfo.AddKeepReferencedPackages(GenerationHelper, PopulateData.KeepReferencedPackages);
	GeneratedInfo.BuildResultDependencies.Append(MoveTemp(PopulateData.BuildResultDependencies));

	bool bPackageIsMap = GeneratedPackage->ContainsMap();
	if (bPackageIsMap != GeneratedInfo.IsCreateAsMap())
	{
		UE_LOGF(LogCook, Error,
			"PackageSplitter specified generated package is %ls in ReportGenerationManifest, but then in PreSaveGeneratedPackage created it as %ls. Splitter=%ls, Generated=%ls.",
			(GeneratedInfo.IsCreateAsMap() ? TEXT("map") : TEXT("uasset")), (bPackageIsMap ? TEXT("map") : TEXT("uasset")),
			*GenerationHelper.GetSplitDataObjectName().ToString(), *GeneratedPackageName);
		return EPollStatus::Error;
	}

	return EPollStatus::Success;
}

EPollStatus FCookDirector::PrepareSave(FPackageData& PackageData,
	FCookerTimer& Timer, bool bPrecaching, ESuppressCookReason& OutDemotionRequestedReason)
{
	EPollStatus Result = EPollStatus::Incomplete;
	OutDemotionRequestedReason = ESuppressCookReason::NotSuppressed;
	if (PackageData.GetSaveSubState() == ESaveSubState::ReadyForSave)
	{
		Result = EPollStatus::Success;
	}
	else if (PackageData.HasPrepareSaveFailed())
	{
		Result = EPollStatus::Error;
	}
	else
	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER_AND_DURATION(PrepareSave, DetailedCookStats::TickCookOnTheSidePrepareSaveTimeSec);
		Result = PrepareSaveInternal(PackageData, Timer, bPrecaching, OutDemotionRequestedReason);
		if (Result == EPollStatus::Error)
		{
			PackageData.SetHasPrepareSaveFailed(true);
		}
	}

	if (Result == EPollStatus::Success && PackageData.GetIsCookLast())
	{
		// No longer urgent
		PackageData.SetUrgency(EUrgency::Normal, ESendFlags::QueueAddAndRemove);
		// Mark it as still not ready if there are non-cook-last packages still in progress
		if (PackageDatas->GetMonitor().GetNumInProgress() - PackageDatas->GetMonitor().GetNumCookLast() > 0)
		{
			Result = EPollStatus::Incomplete;
		}
		else
		{
			UE_LOGF(LogCook, Display, "CookLast: All other packages cooked. Releasing %ls.", *PackageData.GetPackageName().ToString());
		}
	}

	return Result;
}

EPollStatus FCookDirector::PrepareSaveInternal(FPackageData& PackageData,
	FCookerTimer& Timer, bool bPrecaching, ESuppressCookReason& OutDemotionRequestedReason)
{
#if DEBUG_COOKONTHEFLY
	UE_LOGF(LogCook, Display, "Caching objects for package %ls", *PackageData.GetPackageName().ToString());
#endif
	UPackage* Package = PackageData.GetPackage();
	check(Package && Package->IsFullyLoaded());
	check(PackageData.GetState() == EPackageState::SaveActive);
	TRefCountPtr<FGenerationHelper> GenerationHelper;

	if (PackageData.GetSaveSubState() < ESaveSubState::CheckForIsGenerated)
	{
		if (PackageData.GetSaveSubState() <= ESaveSubState::StartSave)
		{
			if (PackageData.GetNumPendingCookedPlatformData() > 0)
			{
				// A previous Save was started and demoted after some calls to BeginCacheForCookedPlatformData
				// occurred, and some of those objects have still not returned true for
				// IsCachedCookedPlatformDataLoaded. We were keeping them around to call Clear on them after they
				// return true from IsCachedCooked before we call Begin on them again. But depending on their state
				// after a garbage collect, they might now never return true. So rather than blocking the BeginCache
				// calls, clear the cancel manager and call BeginCache on them again even though they never returned
				// true from IsCached. The contract for BeginCacheCookedPlatformData and
				// IsCachedCookedPlatformDataLoaded includes the provision that is valid for the cooker to call
				// BeginCacheCookedPlatformData multiple times before IsCachedCookedPlatformData is returns true, and
				// the object should remain in a valid state (possibly reset to the beginning of its async work)
				// afterwards and still eventually return true from a future IsCachedCookedPlatformData call.
				PackageDatas->ClearCancelManager(PackageData);
				if (PackageData.GetNumPendingCookedPlatformData() > 0)
				{
					UE_LOGF(LogCook, Error,
						"CookerBug: Package %ls is blocked from entering save due to GetNumPendingCookedCookedPlatformData() == %d.",
						*PackageData.GetPackageName().ToString(), PackageData.GetNumPendingCookedPlatformData());
					return EPollStatus::Error;
				}
			}
			PackageData.SetSaveSubStateComplete(ESaveSubState::StartSave);
		}

		if (PackageData.GetSaveSubState() <= ESaveSubState::FirstCookedPlatformData_CreateObjectCache)
		{
			PackageData.CreateObjectCache();
			PackageData.SetSaveSubStateComplete(ESaveSubState::FirstCookedPlatformData_CreateObjectCache);
		}

		if (PackageData.GetSaveSubState() <= ESaveSubState::FirstCookedPlatformData_CallingBegin)
		{
			// Note that we cache cooked data for all requested platforms, rather than only for the requested platforms that have not cooked yet.  This allows
			// us to avoid the complexity of needing to cancel the Save and keep track of the old list of uncooked platforms whenever the cooked platforms change
			// while PrepareSave is active.
			// Currently this does not cause significant cost since saving new platforms with some platforms already saved is a rare operation.

			int32& CookedPlatformDataNextIndex = PackageData.GetCookedPlatformDataNextIndex();
			if (CookedPlatformDataNextIndex < 0)
			{
				if (!BuildDefinitions->TryRemovePendingBuilds(PackageData.GetPackageName()))
				{
					// Builds are in progress; wait for them to complete
					return EPollStatus::Incomplete;
				}
				CookedPlatformDataNextIndex = 0;
			}

			TArray<FCachedObjectInOuter>& CachedObjectsInOuter = PackageData.GetCachedObjectsInOuter();
			EPollStatus Result = CallBeginCacheOnObjects(PackageData, Package, CachedObjectsInOuter,
				CookedPlatformDataNextIndex, Timer);
			if (Result != EPollStatus::Success)
			{
				return Result;
			}

			PackageData.SetSaveSubStateComplete(ESaveSubState::FirstCookedPlatformData_CallingBegin);
		}

		if (PackageData.GetSaveSubState() <= ESaveSubState::FirstCookedPlatformData_CheckForGeneratorAfterWaitingForIsLoaded)
		{
			bool bCookedPlatformDataIsLoaded = PackageData.GetNumPendingCookedPlatformData() == 0;
			bool bWaitingForIsLoaded = PackageData.GetSaveSubState() > ESaveSubState::FirstCookedPlatformData_CheckForGenerator;
			if (bWaitingForIsLoaded && !bCookedPlatformDataIsLoaded)
			{
				return EPollStatus::Incomplete;
			}

			// Check for whether the Package has a Splitter and initialize its list if so
			// The GenerationHelper might have already been created by a child generated package;
			// or it might have been created and not initialized by incremental cook startup.
			// If not created or initialized, try looking for it
			bool bNeedWaitForIsLoaded = false;
			GenerationHelper = PackageData.TryCreateValidGenerationHelper(bCookedPlatformDataIsLoaded, bNeedWaitForIsLoaded);
			if (!GenerationHelper && bNeedWaitForIsLoaded)
			{
				// bNeedWaitForIsLoaded can only be set to true if we pass in !bCookedPlatformDataIsLoaded, and that can only happen
				// if !bWaitingForIsLoaded, due to the early exit above.
				check(!bWaitingForIsLoaded);
				PackageData.SetSaveSubState(ESaveSubState::FirstCookedPlatformData_CheckForGeneratorAfterWaitingForIsLoaded);
				return EPollStatus::Incomplete;
			}
			PackageData.SetSaveSubStateComplete(ESaveSubState::FirstCookedPlatformData_CheckForGeneratorAfterWaitingForIsLoaded);
		}
		else
		{
			GenerationHelper = PackageData.GetGenerationHelperIfValid();
		}

		if (GenerationHelper)
		{
			if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_TryReportGenerationManifest)
			{
				// Keep it referenced even if we are only precaching, so we do not recreate it
				GenerationHelper->SetKeepForGeneratorSaveAllPlatforms();
				if (bPrecaching)
				{
					// Do not proceed to ReportGenerationManifest when precaching; do that only when we're ready to save the package
					return EPollStatus::Incomplete;
				}
				else
				{
					// TODO_COOKGENERATIONHELPER: We don't currently support separate cooking for one platform but not
					// another for a generated package, see the class comment on FGenerationHelper. Therefore if any
					// platform is unreachable, send this package back to the request state to add the other platforms.
					TConstArrayView<const ITargetPlatform*> SessionPlatforms = PlatformManager->GetSessionPlatforms();
					EReachability CurrentReachability = GetCookPhase() == ECookPhase::Cook
						? EReachability::TargetCooked : EReachability::Build;
					if (!PackageData.IsReachableAllPlatformsAnyReachability(CurrentReachability, SessionPlatforms))
					{
						OutDemotionRequestedReason = ESuppressCookReason::GeneratedPackageNeedsRequestUpdate;
						return EPollStatus::Incomplete;
					}

					if (!GenerationHelper->TryReportGenerationManifest())
					{
						return EPollStatus::Error;
					}
					GenerationHelper->StartOwnerSave();
					PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_TryReportGenerationManifest);
				}
			}

			if (PackageData.GetSaveSubState() <= ESaveSubState::Generation_QueueGeneratedPackages)
			{
				EPollStatus Result = QueueGeneratedPackages(*GenerationHelper, PackageData);
				if (Result != EPollStatus::Success)
				{
					return Result;
				}
				PackageData.SetSaveSubStateComplete(ESaveSubState::Generation_QueueGeneratedPackages);
			}
		}
		else
		{
			PackageData.SetSaveSubState(ESaveSubState::CheckForIsGenerated);
		}
	}
	else
	{
		GenerationHelper = PackageData.GetGenerationHelperIfValid();
	}

	if (PackageData.GetSaveSubState() < ESaveSubState::ReadyForSave)
	{
		if (GenerationHelper)
		{
			EPollStatus Result = PrepareSaveGenerationPackage(*GenerationHelper, PackageData, Timer, bPrecaching);
			if (Result != EPollStatus::Success)
			{
				return Result;
			}
		}
		else if (PackageData.IsGenerated())
		{
			TRefCountPtr<FGenerationHelper> ParentGenerationHelper = PackageData.GetParentGenerationHelper();
			if (!ParentGenerationHelper || !ParentGenerationHelper->IsValid())
			{
				UE_LOGF(LogCook, Error, "Generated package %ls %ls ParentGenerator package %ls and cannot be saved.",
					(!ParentGenerationHelper ? TEXT("is missing its") : TEXT("has an invalid")),
					*PackageData.GetPackageName().ToString(), *PackageData.GetParentGenerator().ToString());
				return EPollStatus::Error;
			}

			EPollStatus Result = PrepareSaveGenerationPackage(*ParentGenerationHelper, PackageData, Timer, bPrecaching);
			if (Result != EPollStatus::Success)
			{
				return Result;
			}
		}
		else
		{
			if (PackageData.GetSaveSubState() <= ESaveSubState::CheckForIsGenerated)
			{
				// Skip over the LastCookedPlatformData_CallingBegin state; we only need to enter that state if
				// RefreshObjectCache finds some new objects, and for this block (non-generation packages that reach
				// CheckForIsGenerated for the first time) we have not called RefreshObjectCache yet.
				PackageData.SetSaveSubState(ESaveSubState::LastCookedPlatformData_WaitingForIsLoaded);
			}

			if (PackageData.GetSaveSubState() <= ESaveSubState::LastCookedPlatformData_CallingBegin)
			{
				int32& CookedPlatformDataNextIndex = PackageData.GetCookedPlatformDataNextIndex();
				TArray<FCachedObjectInOuter>& CachedObjectsInOuter = PackageData.GetCachedObjectsInOuter();
				EPollStatus Result = CallBeginCacheOnObjects(PackageData, Package, CachedObjectsInOuter,
					CookedPlatformDataNextIndex, Timer);
				if (Result != EPollStatus::Success)
				{
					return Result;
				}
				PackageData.SetSaveSubStateComplete(ESaveSubState::LastCookedPlatformData_CallingBegin);
			}

			if (PackageData.GetSaveSubState() <= ESaveSubState::LastCookedPlatformData_WaitingForIsLoaded)
			{
				if (PackageData.GetNumPendingCookedPlatformData() > 0)
				{
					return EPollStatus::Incomplete;
				}
				bool bFoundNewObjects;
				EPollStatus Result = PackageData.RefreshObjectCache(bFoundNewObjects);
				if (Result != EPollStatus::Success)
				{
					return Result;
				}
				if (bFoundNewObjects)
				{
					PackageData.SetSaveSubState(ESaveSubState::LastCookedPlatformData_CallingBegin);
					// Call this function recursively to immediately reexecute CallBeginCacheOnObjects.
					// Note that RefreshObjectCache checked for too many recursive calls and ErrorExited if so.
					return PrepareSaveInternal(PackageData, Timer, bPrecaching, OutDemotionRequestedReason);
				}
				else
				{
					PackageData.SetSaveSubStateComplete(ESaveSubState::LastCookedPlatformData_WaitingForIsLoaded);
				}
			}
		}
	}

	check(PackageData.GetSaveSubState() == ESaveSubState::ReadyForSave);
	check(PackageData.GetNumPendingCookedPlatformData() == 0);
	return EPollStatus::Success;
}

EPollStatus FCookDirector::CallBeginCacheOnObjects(FPackageData& PackageData,
	UPackage* Package, TArray<FCachedObjectInOuter>& Objects, int32& NextIndex, FCookerTimer& Timer)
{
	check(Package);

	TArray<const ITargetPlatform*, TInlineAllocator<ExpectedMaxNumPlatforms>> TargetPlatforms;
	PackageData.GetCachedObjectsInOuterPlatforms(TargetPlatforms);

	FCachedObjectInOuter* ObjectsData = Objects.GetData();
	int NumObjects = Objects.Num();
	for (; NextIndex < NumObjects; ++NextIndex)
	{
		UObject* Obj = ObjectsData[NextIndex].Object.Get();
		if (!Obj)
		{
			// Objects can be marked as pending kill even without a garbage collect, and our weakptr.get will return
			// null for them, so we have to always check the WeakPtr before using it.
			// Treat objects that have been marked as pending kill or deleted as no-longer-required for
			// BeginCacheForCookedPlatformData and ClearAllCachedCookedPlatformData
			// In case the weakptr is merely pendingkill, set it to null explicitly so we don't think that we've called
			// BeginCacheForCookedPlatformData on it if it gets unmarked pendingkill later
			ObjectsData[NextIndex].Object = nullptr;
			continue;
		}
		FCachedCookedPlatformDataState& CCPDState = PackageDatas->GetCachedCookedPlatformDataObjects().FindOrAdd(Obj);
		CCPDState.AddRefFrom(&PackageData);

		for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
		{
			ECachedCookedPlatformDataEvent& ExistingEvent =
				CCPDState.PlatformStates.FindOrAdd(TargetPlatform, ECachedCookedPlatformDataEvent::None);
			if (ExistingEvent != ECachedCookedPlatformDataEvent::None)
			{
				continue;
			}

			static UClass* const MaterialClass = FindObject<UClass>(nullptr, TEXT("/Script/Engine.MaterialInterface"));
			if (Obj->IsA(MaterialClass))
			{
				if (GetNumRemainingArtifactAsyncJobs() + 1 > MaxConcurrentShaderJobs)
				{
#if DEBUG_COOKONTHEFLY
					UE_LOGF(LogCook, Display, "Delaying shader compilation of material %ls", *Obj->GetFullName());
#endif
					return EPollStatus::Incomplete;
				}
			}

			const FName ClassFName = Obj->GetClass()->GetFName();
			int32* CurrentAsyncCache = CurrentAsyncCacheForType.Find(ClassFName);
			if (CurrentAsyncCache != nullptr)
			{
				if (*CurrentAsyncCache < 1)
				{
					return EPollStatus::Incomplete;
				}
				*CurrentAsyncCache -= 1;
			}

			RouteBeginCacheForCookedPlatformData(PackageData, Obj, TargetPlatform, &ExistingEvent);
			if (RouteIsCachedCookedPlatformDataLoaded(PackageData, Obj, TargetPlatform, &ExistingEvent))
			{
				if (CurrentAsyncCache)
				{
					*CurrentAsyncCache += 1;
				}
			}
			else
			{
				bool bNeedsResourceRelease = CurrentAsyncCache != nullptr;
				PackageDatas->AddPendingCookedPlatformData(FPendingCookedPlatformData(Obj, TargetPlatform,
					PackageData, bNeedsResourceRelease, *this));
				TRefCountPtr<FGenerationHelper> GenerationHelper = PackageData.GetGenerationHelper();
				if (GenerationHelper)
				{
					GenerationHelper->OnAddPendingCookedPlatformData(*this, PackageData, Obj);
				}
			}

			if (Timer.IsActionTimeUp())
			{
#if DEBUG_COOKONTHEFLY
				UE_LOGF(LogCook, Display, "Object %ls took too long to cache", *Obj->GetFullName());
#endif
				return EPollStatus::Incomplete;
			}
		}
	}

	return EPollStatus::Success;
}

void FCookDirector::ReleaseCookedPlatformData(FPackageData& PackageData,
	EStateChangeReason ReleaseSaveReason, EPackageState NewState)
{
	TRefCountPtr<FGenerationHelper> GenerationHelper = PackageData.GetGenerationHelper();
	if (!GenerationHelper)
	{
		GenerationHelper = PackageData.GetParentGenerationHelper();
	}
	FCookGenerationInfo* GenerationInfo = (GenerationHelper && GenerationHelper->IsInitialized()) ?
		GenerationHelper->FindInfo(PackageData) : nullptr;

	// For every BeginCacheForCookedPlatformData call we made we need to call ClearAllCachedCookedPlatformData
	// No need to check for CookedPlatformData if in the StartSave state; we can not have any in that case
	if (PackageData.GetSaveSubState() > ESaveSubState::StartSave)
	{
		if (ReleaseSaveReason == EStateChangeReason::Completed)
		{
			// Since we have completed CookedPlatformData, we know we called BeginCacheForCookedPlatformData on all
			// objects in the package, and none are pending
			UE_SCOPED_HIERARCHICAL_COOKTIMER(ClearAllCachedCookedPlatformData);
			for (FCachedObjectInOuter& CachedObjectInOuter : PackageData.GetCachedObjectsInOuter())
			{
				UObject* Object = CachedObjectInOuter.Object.Get();
				if (Object)
				{
					FPendingCookedPlatformData::ClearCachedCookedPlatformData(Object, PackageData,
						true /* bCompletedSuccesfully */);
				}
			}
		}
		else
		{
			// This is a slower but more general flow that can handle releasing whether or not we called SavePackage
			// Note that even after we return from this function, some objects with pending IsCachedCookedPlatformDataLoaded
			// calls may still exist for this Package in PendingCookedPlatformDatas
			// and this PackageData may therefore still have GetNumPendingCookedPlatformData > 0
			// We have only called BeginCacheForCookedPlatformData on Object,Platform pairs up to GetCookedPlatformDataNextIndex.
			// Further, some of those calls might still be pending.

			// Find all pending BeginCacheForCookedPlatformData for this FPackageData
			TMap<UObject*, TArray<FPendingCookedPlatformData*>> PendingObjects;
			PackageDatas->ForEachPendingCookedPlatformData(
				[&PendingObjects, &PackageData](FPendingCookedPlatformData& PendingCookedPlatformData)
				{
					if (&PendingCookedPlatformData.PackageData == &PackageData && !PendingCookedPlatformData.PollIsComplete())
					{
						UObject* Object = PendingCookedPlatformData.Object.Get();
						check(Object); // Otherwise PollIsComplete would have returned true
						check(!PendingCookedPlatformData.bHasReleased); // bHasReleased should be false since PollIsComplete returned false
						PendingObjects.FindOrAdd(Object).Add(&PendingCookedPlatformData);
					}
				});


			// Iterate over all objects in the FPackageData up to GetCookedPlatformDataNextIndex
			TArray<FCachedObjectInOuter>& CachedObjects = PackageData.GetCachedObjectsInOuter();
			for (int32 ObjectIndex = 0; ObjectIndex < PackageData.GetCookedPlatformDataNextIndex(); ++ObjectIndex)
			{
				UObject* Object = CachedObjects[ObjectIndex].Object.Get();
				if (!Object)
				{
					continue;
				}
				TArray<FPendingCookedPlatformData*>* PendingDatas = PendingObjects.Find(Object);
				if (!PendingDatas || PendingDatas->Num() == 0)
				{
					// No pending BeginCacheForCookedPlatformData calls for this object; clear it now.
					FPendingCookedPlatformData::ClearCachedCookedPlatformData(Object, PackageData,
						false /* bCompletedSuccesfully */);
				}
				else
				{
					// For any pending Objects, we add a CancelManager to the FPendingCookedPlatformData to call
					// ClearAllCachedCookedPlatformData when the pending Object,Platform pairs for that object completes.
					FPendingCookedPlatformDataCancelManager* CancelManager = new FPendingCookedPlatformDataCancelManager();
					CancelManager->NumPendingPlatforms = PendingDatas->Num();
					for (FPendingCookedPlatformData* PendingCookedPlatformData : *PendingDatas)
					{
						// We never start a new package until after clearing the previous cancels, so all of the
						// FPendingCookedPlatformData for the PlatformData we are cancelling can not have been cancelled before.
						// We would leak the CancelManager if we overwrote it here.
						check(PendingCookedPlatformData->CancelManager == nullptr);
						// If bHasReleased on the PendingCookedPlatformData were already true, we would leak the CancelManager
						// because the PendingCookedPlatformData would never call Release on it.
						check(!PendingCookedPlatformData->bHasReleased);
						PendingCookedPlatformData->CancelManager = CancelManager;
					}
				}
			}
		}

		PackageData.ClearCookedPlatformData();
	}

	if (GenerationInfo)
	{
		GenerationHelper->ResetSaveState(*GenerationInfo, PackageData.GetPackage(), ReleaseSaveReason, NewState);
	}

	if (ReleaseSaveReason != EStateChangeReason::RecreateObjectCache)
	{
		if (!IsCookOnTheFlyMode())
		{
			UPackage* Package = PackageData.GetPackage();
			if (Package && Package->GetLinker())
			{
				// Loaders and their handles can have large buffers held in process memory and in the system file cache from the
				// data that was loaded.  Keeping this for the lifetime of the cook is costly, so we try and unload it here.
				Package->GetLinker()->FlushCache();
			}
		}
	}

	PackageData.SetSaveSubState(ESaveSubState::StartSave);
}

bool FCookDirector::LoadPackageForCooking(FPackageData& PackageData, UPackage*& OutPackage,
	FPackageData* PreloadReferencer)
{
	UE_SCOPED_HIERARCHICAL_COOKTIMER_AND_DURATION(LoadPackageForCooking, DetailedCookStats::TickCookOnTheSideLoadPackagesTimeSec);
	FScopedCookActivePackage ScopedActivePackage(PackageData.GetPackageName(), NAME_None);

	FString PackageName = PackageData.GetPackageName().ToString();
	OutPackage = FindObject<UPackage>(nullptr, *PackageName);

	FString FileName(PackageData.GetFileName().ToString());
#if DEBUG_COOKONTHEFLY
	UE_LOGF(LogCook, Display, "Processing request %ls", *FileName);
#endif
	TOptional<TInheritedGuardValueAccessors<GetOutputCookingWarnings, SetOutputCookingWarnings>> OutputCookingWarningsGuard;
	if (!PackageData.HasBeenLoadedForCooking())
	{
		PackageData.SetHasBeenLoadedForCooking(true);
		OutputCookingWarningsGuard.Emplace(IsCookFlagSet(ECookInitializationFlags::OutputVerboseCookerWarnings));
	}

	bool bSuccess = true;
	//  if the package is not yet fully loaded then fully load it
	if (!IsValid(OutPackage) || !OutPackage->IsFullyLoaded())
	{
		bool bWasPartiallyLoaded = OutPackage != nullptr;
		TGuardValueAccessors<bool> ScopedIsCookerLoadingPackage(UE::GetIsCookerLoadingPackage, UE::SetIsCookerLoadingPackage, true);
		UPackage* LoadedPackage;
		{
			LLM_SCOPE(ELLMTag::Untagged); // Reset the scope so that untagged memory in the package shows up as Untagged rather than Cooker
#if ENABLE_COOK_STATS
			++DetailedCookStats::NumRequestedLoads;
#endif
			// If we're loading for a PreloadReferencer, declare that referencer to the PackageTracker. Otherwise, we
			// are loading the package per se to save it, so declare the package as being referenced by the
			// NAME_EnginePackage; we look for this in ProcessUnsolicitedPackages so we can avoid adding an error
			// for the package being loaded without a referencer.
			FName ReferencerName = PreloadReferencer ? PreloadReferencer->GetPackageName() : NAME_EnginePackage;
			UE_TRACK_REFERENCING_PACKAGE_SCOPED(ReferencerName, PackageAccessTrackingOps::NAME_Load);
			LoadedPackage = LoadPackage(nullptr, *FileName, LOAD_None);
		}
		if (IsValid(LoadedPackage) && LoadedPackage->IsFullyLoaded())
		{
			OutPackage = LoadedPackage;

			if (bWasPartiallyLoaded)
			{
				// If fully loading has caused a blueprint to be regenerated, make sure we eliminate all meta data outside the package
				FMetaData& MetaData = LoadedPackage->GetMetaData();
				MetaData.RemoveMetaDataOutsidePackage(LoadedPackage);
			}
		}
		else
		{
			bSuccess = false;
		}

		++this->StatLoadedPackageCount;
	}
#if DEBUG_COOKONTHEFLY
	else
	{
		UE_LOGF(LogCook, Display, "Package already loaded %ls avoiding reload", *FileName);
	}
#endif

	if (!bSuccess)
	{
		LogCookerMessage(FString::Printf(TEXT("Error loading %s!"), *FileName), EMessageSeverity::Error);
	}
	return bSuccess;
}

void FCookDirector::ProcessUnsolicitedPackages(TArray<FName>* OutDiscoveredPackageNames,
	TMap<FName, FInstigator>* OutInstigators)
{
	if (GetCookPhase() != ECookPhase::Cook)
	{
		// We no longer add unsolicited packages to the cook when we have started committing build dependencies
		return;
	}

	auto AddToOutDiscovered = [OutDiscoveredPackageNames, OutInstigators](FPackageData* PackageData, const FInstigator& Instigator)
		{
			if (OutDiscoveredPackageNames)
			{
				if (!PackageData->IsInProgress())
				{
					FInstigator& Existing = OutInstigators->FindOrAdd(PackageData->GetPackageName());
					if (Existing.Category == EInstigator::InvalidCategory)
					{
						OutDiscoveredPackageNames->Add(PackageData->GetPackageName());
						Existing = Instigator;
					}
				}
			}
		};

	TArray<FPackageStreamEvent> PackageStream = PackageTracker->GetPackageStream();
	const bool bFlushLoadedPackageLoaders = !IsCookOnTheFlyMode() && IsInGameThread()
		&& !IsLoading();
	for (FPackageStreamEvent& PackageStreamEvent : PackageStream)
	{
		FName PackageName = PackageStreamEvent.PackageName;
		FInstigator& Instigator = PackageStreamEvent.Instigator;
		if (PackageStreamEvent.EventType == EPackageStreamEvent::InstancedPackageEndLoad)
		{
			continue;
		}
		check(PackageStreamEvent.EventType == EPackageStreamEvent::PackageLoad);

		if (Instigator.Referencer == NAME_EnginePackage)
		{
			// A load by the cooker, expected, no need to queue it as discovered.
			continue;
		}
		FPackageData* PackageData = PackageDatas->TryAddPackageDataByPackageName(PackageName);
		if (bFlushLoadedPackageLoaders
			&& (!PackageData || !PackageData->IsInStateProperty(EPackageStateProperty::Saving)))
		{
			// EndLoad flushed this package's linker, but reads after it (its referencer's PostLoad, validation or
			// save) can refill the buffers. A package in a save state keeps its buffers for the rest of its save.
			FlushPackageLoaderCache(FindObjectFast<UPackage>(nullptr, PackageName));
		}
		if (!PackageData)
		{
			// Some types of packages are non-cookable, and we ignore the loadevent of them: scriptpackages,
			// instanced load packages.
			continue;
		}
		if (PackageData->IsGenerated())
		{
			continue; // Generated packages are queued separately (with the correct instigator) in QueueGeneratedPackages
		}
		if (PackageData->GetState() == EPackageState::Request)
		{
			// A request that waits behind unloaded ones keeps this package in memory until its turn.
			PackageDatas->GetRequestQueue().PromoteLoadedReadyRequest(PackageData);
		}

		FPackageData* Referencer = nullptr;
		FName InstancedLeafLoadedName;
		if (!Instigator.Referencer.IsNone())
		{
			// Packages loaded by an instanced package referencer need to redirect the Instigator to be the Instigator of
			// the instanced package load, merged with the Instigator category based on the whether the loaded package is
			// a recorded dependency of the instanced package's LoadPath package.
			TRefCountPtr<const FPackageStreamInstancedPackage> Instance
				= PackageTracker->FindInstancedPackage(Instigator.Referencer);
			if (Instance)
			{
				InstancedLeafLoadedName = Instance->PackageName;
				Instigator.Referencer = Instance->Instigator.Referencer;
				if (Instigator.Category == EInstigator::Unsolicited)
				{
					using namespace UE::AssetRegistry;
					const EDependencyProperty* DependencyProperty = Instance->Dependencies.Find(PackageName);
					if (DependencyProperty)
					{
						Instigator.Category = EnumHasAnyFlags(*DependencyProperty, EDependencyProperty::Game)
							? EInstigator::HardDependency : EInstigator::EditorOnlyLoad;
					}
				}
				Instigator.Category = FPackageTracker::MergeReferenceCategories(
					Instance->Instigator.Category, Instigator.Category);
			}
			Referencer = PackageDatas->FindPackageDataByPackageName(Instigator.Referencer);
		}

		if (Instigator.Category == EInstigator::EditorOnlyLoad)
		{
			// This load was expected so we do not need to add a hidden dependency for it.
			// If we are allowing editor-only references, queue the package for cooking because it was loaded; it may have been
			// skipped during CookRequestCluster traversal.
			if (RequiredReachability == ERequiredReachability::Editor)
			{
				// Queue as a Cooked edge, because an editor-only load is not referenced by the cooked output.
				QueueDiscoveredPackage(*PackageData, FInstigator(Instigator),
					EDiscoveredPlatformSet::CopyFromInstigator, EDiscoveredEdgeType::Cooked);
				AddToOutDiscovered(PackageData, Instigator);
			}
			continue;
		}

		AddToOutDiscovered(PackageData, Instigator);
		TStringBuilder<256> PackageNameStr(InPlace, PackageData->GetPackageName());

		if (!Referencer)
		{
			// Package loads after cook startup that were requested outside of a package operation are a bug unless
			// marked from code as EInstigator::EditorOnlyLoad using an
			// FCookLoadScope Scope(ECookLoadType::EditorOnly). Report it as a bug and add it to the cook.
			// TODO: Incremental cook will not include these packages; add it?
			if (Instigator.Category != EInstigator::StartupPackage &&
				Instigator.Category != EInstigator::StartupPackageCookLoadScope &&
				Instigator.Category != EInstigator::StartupSoftObjectPath)
			{
#if !NO_LOGGING
				if (!LogCook.IsSuppressed(UnexpectedLoadWarningSeverity) && RequiredReachability != ERequiredReachability::TargetPlatform)
				{
					UE::Logging::DynamicLog(__FILE__, __LINE__, LogCook, UnexpectedLoadWarningSeverity, /*ProgramCounter*/ nullptr,
						"UnexpectedLoad: Package %ls was loaded outside of any cook operation on a referencer package; we don't know why it was loaded. "
						"Adding it to the current cook, but it will possibly not be found in future incremental cooks.",
						*PackageNameStr);
				}
#endif
			}

			if (Instigator.Category == EInstigator::StartupPackage ||
				Instigator.Category == EInstigator::StartupPackageCookLoadScope)
			{
				// Queue as a Staged edge because Startup packages count as one of the inputs of the staged graph search.
				QueueDiscoveredPackage(*PackageData, FInstigator(Instigator),
					EDiscoveredPlatformSet::CopyFromInstigator, EDiscoveredEdgeType::Staged);
			}
			else
			{
				// Queue as a Cooked edge because a StartupSoftObjectPath, or a load with no referencer, is a load event,
				// not a reference from any cooked package.
				QueueDiscoveredPackage(*PackageData, FInstigator(Instigator),
					EDiscoveredPlatformSet::CopyFromInstigator, EDiscoveredEdgeType::Cooked);
			}

			continue;
		}

		if (RequiredReachability == ERequiredReachability::TargetPlatform)
		{
			// Packages loaded from another package are ignored in TargetPlatform reachability. We only report
			// packages for cooking and staging that are reported by SavePackage.
			if (bRuntimeDependenciesDebug)
			{
				// If it is an unsolicited dependency but comes from a hard import, then the UsedInGame cook would
				// not include it below so we should not record it here as a discovered package.
				if (Instigator.Category != EInstigator::Unsolicited ||
					!AssetRegistry->ContainsDependency(Instigator.Referencer, PackageName,
					UE::AssetRegistry::EDependencyCategory::Package, UE::AssetRegistry::EDependencyQuery::Hard))
				{
					DebugRecordDiscoveredPackage(*PackageData, *Referencer, Instigator);
				}
			}
			continue;
		}

		if (Instigator.Category != EInstigator::ForceExplorableSaveTimeSoftDependency
			&& PackageTracker->NeverCookPackageList.Contains(PackageData->GetPackageName())
			&& (INDEX_NONE != UE::String::FindFirst(PackageNameStr,
				FPackagePath::GetExternalActorsFolderName(), ESearchCase::IgnoreCase)
				|| INDEX_NONE != UE::String::FindFirst(PackageNameStr,
					FPackagePath::GetExternalObjectsFolderName(), ESearchCase::IgnoreCase)))
		{
			// COOKREACHABILITY_TODO: WorldPartition should mark these loads as ForceExplorableSaveTimeSoftDependency
			// rather than needing to use a naming convention. We should also mark them once, during Save, rather than
			// marking them and reexploring them every time they are loaded. 
			Instigator.Category = EInstigator::ForceExplorableSaveTimeSoftDependency;
		}

		// If we have already reported this discovery from the same referencer, at the same or lower edge priority,
		// then there is no need to report it again so early exit to skip some unnecessary work.
		TMap<FPackageData*, EInstigator>* DiscoveredDependencies = Referencer->GetDiscoveredDependencies(
			nullptr /* PlatformAgnosticTargetPlatform */);
		if (DiscoveredDependencies)
		{
			EInstigator* ExistingInstigator = DiscoveredDependencies->Find(PackageData);
			if (ExistingInstigator)
			{
				if (Instigator.Category != EInstigator::ForceExplorableSaveTimeSoftDependency 
					|| *ExistingInstigator == EInstigator::ForceExplorableSaveTimeSoftDependency)
				{
					continue;
				}
			}
		}

		if (Instigator.Category == EInstigator::Unsolicited)
		{
			// If it comes from an import that was declared to the assetregistry, then it is expected, and
			// CookRequestCluster already handled or will handle adding it if necessary, and we can ignore it here.
			if (AssetRegistry->ContainsDependency(Instigator.Referencer, PackageName,
				UE::AssetRegistry::EDependencyCategory::Package, UE::AssetRegistry::EDependencyQuery::Hard))
			{
				continue;
			}

			// Otherwise, it is a bug; unsolicited loads are not allowed. Report it, and add it as a
			// discovered dependency.
			FString DescriptionOfReferencer;
			if (InstancedLeafLoadedName.IsNone())
			{
				DescriptionOfReferencer = Instigator.Referencer.ToString();
			}
			else
			{
				DescriptionOfReferencer = FString::Printf(TEXT("%s (an instanced package load triggered by %s)"),
					*InstancedLeafLoadedName.ToString(), *Instigator.Referencer.ToString());
			}
#if !NO_LOGGING
			if (!LogCook.IsSuppressed(UnexpectedLoadWarningSeverity))
			{
				UE::Logging::DynamicLog(__FILE__, __LINE__, LogCook, UnexpectedLoadWarningSeverity, /*ProgramCounter*/ nullptr,
					"UnexpectedLoad: TargetPackage %ls was unexpectededly loaded during the cook of SourcePackage %ls; it was not declared as a hard dependency (aka Import) of the SourcePackage. "
					"We have to conservatively add this package to the cook, but it might not be needed at runtime. "
					"Declare the TargetPackage as an import during editor save of the SourcePackage, or mark up its load with FCookLoadScope to specify whether it is runtime or editoronly.",
					*PackageNameStr, *DescriptionOfReferencer);
			}
#endif
		}

		// Queue as a Cooked edge, because a package loaded during another package's cook is a load event, not
		// evidence that the cooked bytes reference it. If it really is referenced, SavePackage reports it and it
		// arrives as a Staged edge through ReportCookedRuntimeReferencesOnCoordinator instead.
		Referencer->AddDiscoveredDependency(EDiscoveredPlatformSet::CopyFromInstigator, PackageData, Instigator.Category);
		QueueDiscoveredPackage(*PackageData, MoveTemp(Instigator), EDiscoveredPlatformSet::CopyFromInstigator,
			EDiscoveredEdgeType::Cooked);
	}
}

void FCookDirector::PumpSaves(FTickStackData& StackData, uint32 DesiredQueueLength,
	int32& OutNumPushed, bool& bOutBusy, int32& OutNumAsyncWorkRetired)
{
	if (GetCookPhase() == ECookPhase::Cook)
	{
		PumpRuntimeSaves(StackData, DesiredQueueLength, OutNumPushed, bOutBusy, OutNumAsyncWorkRetired);
	}
	else
	{
		// After we enter the build dependencies phase, we no longer save packages,
		// we just commit them with dependencies but no cooked data.
		PumpBuildDependencySaves(StackData, DesiredQueueLength, OutNumPushed, bOutBusy, OutNumAsyncWorkRetired);
	}
}

} // namespace UE::Cook

// Some objects might be created during multithreaded save and we need to
// remove the async flag when we're done otherwise they would leak for the duration
// of the whole cook. By using this method, we make sure that we're robust against
// any new regression that would be causing a leak otherwise.
// We might want to report these as warnings/errors in the future so they get fixed.
struct FSaveAsyncFlagRemoverScope : public FUObjectArray::FUObjectCreateListener
{
	TStripedSet<8, const UObjectBase*> NewObjects;

	FSaveAsyncFlagRemoverScope()
	{
		GUObjectArray.AddUObjectCreateListener(this);
	}
	
	~FSaveAsyncFlagRemoverScope()
	{
		GUObjectArray.RemoveUObjectCreateListener(this);

		NewObjects.ForEach([](const UObjectBase* ObjectBase)
		{
			UObject* Object = const_cast<UObject*>(static_cast<const UObject*>(ObjectBase));
			if (Object->HasAnyInternalFlags(EInternalObjectFlags::Async))
			{
				UE_LOGF(LogCook, Log, "Removing async flag after saving on %ls", *Object->GetFullName());
				Object->ClearInternalFlags(EInternalObjectFlags::Async);
			}
		});
	}

	virtual void NotifyUObjectCreated(const class UObjectBase* Object, int32 Index) override
	{
		if (UE::IsSavingPackage())
		{
			NewObjects.Add(Object);
		}
	}

	virtual void OnUObjectArrayShutdown() override {};
};

namespace UE::Cook
{

void FCookDirector::PumpRuntimeSaves(FTickStackData& StackData, uint32 DesiredQueueLength,
	int32& OutNumPushed, bool& bOutBusy, int32& OutNumAsyncWorkRetired)
{
	FSaveAsyncFlagRemoverScope SaveAsyncFlagRemoverScope;
	TArray<UE::Tasks::TTask<TSharedPtr<FSaveCookedPackageContext>>> SaveTasks;

	OutNumPushed = 0;
	OutNumAsyncWorkRetired = 0;
	bOutBusy = false;
	
	// save as many packages as we can during our time slice
	FPackageDataQueue& SaveQueue = PackageDatas->GetSaveQueue();

	auto FinishPackage =
		[this, &SaveQueue, &OutNumPushed](FSaveCookedPackageContext& Context)
		{
			FPackageData& PackageData = Context.PackageData;

			if (Context.bHasTimeOut)
			{
				// Timeouts can occur because of new objects created during the save, so we need to update our object cache,
				// so we call ReleaseCookedPlatformData and ClearObjectCache to clear it and recache on next attempt.
				check(PackageData.GetState() == EPackageState::SaveActive);
				// TODO: ReleaseCookedPlatformData is not valid for resetting the objectcache for a generator or generated
				// package; we need to add a function to handle it on the GenerationHelper
				check(!PackageData.GetGenerationHelper() && !PackageData.GetParentGenerationHelper());
				ReleaseCookedPlatformData(PackageData, EStateChangeReason::RecreateObjectCache, EPackageState::SaveActive);
				PackageData.ClearObjectCache();
				if (PackageData.GetUrgency() > EUrgency::Normal)
				{
					SaveQueue.AddFront(&PackageData);
				}
				else
				{
					SaveQueue.Add(&PackageData);
				}
				return;
			}

			ReleaseCookedPlatformData(PackageData,
				!Context.bHasRetryErrorCode ? EStateChangeReason::Completed : EStateChangeReason::DoneForNow,
				EPackageState::Idle);
			PromoteToSaveComplete(PackageData, ESendFlags::QueueAdd);

			// The package was retired out of the save queue. Timed-out packages return early above and are
			// re-queued instead, so they must not count as forward progress for save-busy detection.
			++OutNumPushed;

			// Plot a graph point in LLM as each package finishes its save, so per-package memory costs
			// (e.g. the spike from saving a world) are visible rather than being averaged into a single
			// per-Pump sample.
#if ENABLE_LOW_LEVEL_MEM_TRACKER
			FLowLevelMemTracker::Get().UpdateStatsPerFrame();
#endif
		};

	UE_SCOPED_HIERARCHICAL_COOKTIMER(SavingPackages);
	check(IsInGameThread());
	ON_SCOPE_EXIT
	{
		// Drain the engine-wide async-save pipe until every launched save task is done.
		for (auto& Task : SaveTasks)
		{
			UE::SavePackageUtilities::PumpAsyncSavePipeUntilCompleted(Task);
			FinishPackage(*Task.GetResult());
		}

		PumpHasExceededMaxMemory(StackData.ResultFlags);
	};

	const uint32 OriginalPackagesToSaveCount = SaveQueue.Num();
	uint32 HandledCount = 0;
	TArray<const ITargetPlatform*, TInlineAllocator<ExpectedMaxNumPlatforms>> PlatformsForPackage;
	COOK_STAT(DetailedCookStats::PeakSaveQueueSize = FMath::Max(DetailedCookStats::PeakSaveQueueSize, SaveQueue.Num()));
	while (SaveQueue.Num() > static_cast<int32>(DesiredQueueLength))
	{
		FPackageData& PackageData(*SaveQueue.PopFrontValue());
		if (TryCreateRequestCluster(PackageData))
		{
			continue;
		}

		FPoppedPackageDataScope PoppedScope(PackageData);
		UPackage* Package = PackageData.GetPackage();

		check(Package != nullptr);
		++HandledCount;

#if DEBUG_COOKONTHEFLY
		UE_LOGF(LogCook, Display, "Processing save for package %ls", *Package->GetName());
#endif

		// Cook only the session platforms that have not yet been cooked for the given package
		PackageData.GetPlatformsNeedingCommitAny(GetCookPhase(), PlatformsForPackage);
		if (PlatformsForPackage.Num() == 0)
		{
			// We've already saved all possible platforms for this package; this should not be possible.
			// All places that add a package to the save queue check for existence of incomplete platforms before adding
			UE_LOGF(LogCook, Warning, "Package '%ls' in SaveQueue has no more platforms left to cook; this should not be possible!", *PackageData.GetFileName().ToString());
			DemoteToIdle(PackageData, ESendFlags::QueueAdd, ESuppressCookReason::AlreadyCooked);
			++OutNumPushed;
			continue;
		}

		bool bShouldExitPump = false;
		if (IsCookOnTheFlyMode())
		{
			if (IsUsingLegacyCookOnTheFlyScheduling() && PackageData.GetUrgency() != EUrgency::Blocking)
			{
				if (WorkerRequests->HasExternalRequests() || PackageDatas->GetMonitor().GetNumUrgent(EUrgency::Blocking) > 0)
				{
					bShouldExitPump = true;
				}
				if (StackData.Timer.IsActionTimeUp())
				{
					// our timeslice is up
					bShouldExitPump = true;
				}
			}
			// Otherwise save the requested package as fast as we can because the client is waiting on it.
			// Until we are blocked on async work, ignore the timer.
		}
		else // !IsCookOnTheFlyMode
		{
			if (StackData.Timer.IsActionTimeUp())
			{
				// our timeslice is up
				bShouldExitPump = true;
			}
		}
		if (bShouldExitPump)
		{
			SaveQueue.AddFront(&PackageData);
			return;
		}

		// Release any completed pending CookedPlatformDatas, so that slots in the per-class limits on calls to BeginCacheForCookedPlatformData are freed up for new objects to use
		bool bForce = IsCookOnTheFlyMode();
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(PollPendingCookedPlatformDatas);
			int32 NumAsyncWorkRetired;
			PackageDatas->PollPendingCookedPlatformDatas(bForce, LastCookableObjectTickTime, NumAsyncWorkRetired);
			OutNumAsyncWorkRetired += NumAsyncWorkRetired;
		}

		// If BeginCacheCookPlatformData is not ready then postpone the package, exit, or wait for it as appropriate
		ESuppressCookReason DemotionReason;
		EPollStatus PrepareSaveStatus = PrepareSave(PackageData, StackData.Timer, false /* bPrecaching */, DemotionReason);
		if (PrepareSaveStatus != EPollStatus::Success)
		{
			if (PrepareSaveStatus == EPollStatus::Error)
			{
				check(PackageData.HasPrepareSaveFailed()); // Should have been set by PrepareSave; we rely on this for cleanup
				ReleaseCookedPlatformData(PackageData, EStateChangeReason::SaveError, EPackageState::Idle);
				PackageData.SetPlatformsCooked(PlatformsForPackage, ECookResult::Failed);
				DemoteToIdle(PackageData, ESendFlags::QueueAdd, ESuppressCookReason::SaveError);
				++OutNumPushed;
				continue;
			}
			if (DemotionReason != ESuppressCookReason::NotSuppressed)
			{
				DemoteToRequest(PackageData, ESendFlags::QueueAdd, DemotionReason);
				++OutNumPushed;
				continue;
			}

			// GC is required
			if (PackageData.IsPrepareSaveRequiresGC())
			{
				// We consume the requiresGC; it will not trigger GC again unless set again
				PackageData.SetIsPrepareSaveRequiresGC(false);
				StackData.ResultFlags |= COSR_RequiresGC | COSR_YieldTick;
				SaveQueue.AddFront(&PackageData);
				return;
			}

			// Can we postpone?
			if (PackageData.GetUrgency() != EUrgency::Blocking)
			{
				bool HasCheckedAllPackagesAreCached = HandledCount >= OriginalPackagesToSaveCount;
				if (!HasCheckedAllPackagesAreCached)
				{
					SaveQueue.Add(&PackageData);
					continue;
				}
			}
			else
			{
				// Move the PackageData to the end of the urgent packages in the SaveQueue but before all of
				// the non-urgent packages.
				TArray<FPackageData*> UrgentSaves;
				TArray<FPackageData*> NonUrgentSaves;
				UrgentSaves.Reserve(SaveQueue.Num());
				NonUrgentSaves.Reserve(SaveQueue.Num());
				for (FPackageData* Next : SaveQueue)
				{
					((Next->GetUrgency() == EUrgency::Blocking) ? &UrgentSaves : &NonUrgentSaves)->Add(Next);
				}
				// We don't have a count of the Original number of urgent packages, so just keep cycling through all
				// blocked urgent packages up to OriginalPackagesToSaveCount times. But abort that cycling if there are
				// no other urgent packages left in the SaveQueue.
				bool HasCheckedAllPackagesAreCached = HandledCount >= OriginalPackagesToSaveCount || UrgentSaves.Num() == 0;
				if (!HasCheckedAllPackagesAreCached)
				{
					SaveQueue.Reset();
					for (FPackageData* Next : UrgentSaves)
					{
						SaveQueue.Add(Next);
					}
					SaveQueue.Add(&PackageData);
					for (FPackageData* Next : NonUrgentSaves)
					{
						SaveQueue.Add(Next);
					}
					continue;
				}
			}

			// Should we wait?
			if (PackageData.GetUrgency() == EUrgency::Blocking)
			{
				UE_SCOPED_HIERARCHICAL_COOKTIMER(WaitingForCachedCookedPlatformData);
				do
				{
					// PrepareSave might block on pending CookedPlatformDatas, and it might block on resources held by other
					// CookedPlatformDatas. Calling PollPendingCookedPlatformDatas should handle pumping all of those.
					if (!PackageDatas->GetPendingCookedPlatformDataNum())
					{
						// We're waiting on something other than pendingcookedplatformdatas; this loop does not yet handle
						// updating anything else, so break out
						break;
					}
					// sleep for a bit
					FPlatformProcess::Sleep(0.0f);
					// Poll the results again and check whether we are now done
					int32 NumAsyncWorkRetired;
					PackageDatas->PollPendingCookedPlatformDatas(true, LastCookableObjectTickTime, NumAsyncWorkRetired);
					OutNumAsyncWorkRetired += NumAsyncWorkRetired;
					PrepareSaveStatus = PrepareSave(PackageData, StackData.Timer, false /* bPrecaching */,
						DemotionReason);
				} while (!StackData.Timer.IsActionTimeUp() && PrepareSaveStatus == EPollStatus::Incomplete
					&& DemotionReason == ESuppressCookReason::NotSuppressed
					&& PackageData.GetUrgency() == EUrgency::Blocking);
			}
			// If we couldn't postpone or wait, then we need to exit and try again later
			if (PrepareSaveStatus != EPollStatus::Success)
			{
				StackData.ResultFlags |= COSR_WaitingOnCache;
				bOutBusy = true;
				SaveQueue.AddFront(&PackageData);
				return;
			}
		}
		check(PrepareSaveStatus == EPollStatus::Success); // We are not allowed to save until PrepareSave succeeds.  We should have early exited above if it didn't

		// precache the next few packages
		if (!IsCookOnTheFlyMode() && SaveQueue.Num() != 0)
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(PrecachePlatformDataForNextPackage);
			const int32 NumberToPrecache = 2;
			int32 LeftToPrecache = NumberToPrecache;
			for (FPackageData* NextData : SaveQueue)
			{
				if (LeftToPrecache == 0)
				{
					break;
				}

				--LeftToPrecache;
				PrepareSave(*NextData, StackData.Timer, /*bPrecaching*/ true, DemotionReason);
			}
		}

		if (TRefCountPtr<FGenerationHelper> GenerationHelper = PackageData.GetGenerationHelper();
			GenerationHelper && !GenerationHelper->IsSaveGenerator())
		{
			// The CookPackageSplitter requested that no package be saved for the generator. But we still need to
			// commit it without a save to record its dependencies in the oplog.
			FSaveCookedPackageContext Context(*this, PackageData, PlatformsForPackage, StackData, EReachability::TargetAll);
			Context.LogRejectedSave(TEXTVIEW("!bCookSaveGeneratorPackage"));
			CommitUncookedPackage(Context);
			FinishPackage(Context);
		}
		else if (bAllowMultithreadedSave)
		{
			SaveTasks.Add(
				SaveCookedPackageAsync(MakeShared<FSaveCookedPackageContext>(*this, PackageData, PlatformsForPackage, StackData, EReachability::TargetAll))
				);
		}
		else
		{
			FSaveCookedPackageContext Context(*this, PackageData, PlatformsForPackage, StackData, EReachability::TargetAll);
			SaveCookedPackage(Context);
			FinishPackage(Context);
		}
	}
}

void FCookDirector::PumpBuildDependencySaves(FTickStackData& StackData, uint32 DesiredQueueLength,
	int32& OutNumPushed, bool& bOutBusy, int32& OutNumAsyncWorkRetired)
{
	OutNumPushed = 0;
	bOutBusy = false;
	OutNumAsyncWorkRetired = 0;

	UE_SCOPED_HIERARCHICAL_COOKTIMER(SavingPackages);
	check(IsInGameThread());
	ON_SCOPE_EXIT
	{
		PumpHasExceededMaxMemory(StackData.ResultFlags);
	};

	// Commit as many packages as we can during our time slice
	FPackageDataQueue& SaveQueue = PackageDatas->GetSaveQueue();
	TArray<const ITargetPlatform*, TInlineAllocator<ExpectedMaxNumPlatforms>> PlatformsForPackage;
	COOK_STAT(DetailedCookStats::PeakSaveQueueSize = FMath::Max(DetailedCookStats::PeakSaveQueueSize, SaveQueue.Num()));
	while (SaveQueue.Num() > static_cast<int32>(DesiredQueueLength))
	{
		FPackageData& PackageData(*SaveQueue.PopFrontValue());
		if (TryCreateRequestCluster(PackageData))
		{
			continue;
		}

		FPoppedPackageDataScope PoppedScope(PackageData);
		UPackage* Package = PackageData.GetPackage();

		check(Package != nullptr);

		// Commit only the session platforms that are requested and have not yet been committed
		PackageData.GetPlatformsNeedingCommitAny(GetCookPhase(), PlatformsForPackage);
		if (PlatformsForPackage.Num() == 0)
		{
			// We've already committed all possible platforms for this package; this should not be possible.
			// All places that add a package to the save queue check for existence of incomplete platforms before adding
			UE_LOGF(LogCook, Warning, "Package '%ls' in SaveQueue has no more platforms left to commit; this should not be possible!",
				*PackageData.GetFileName().ToString());
			DemoteToIdle(PackageData, ESendFlags::QueueAdd, ESuppressCookReason::AlreadyCooked);
			++OutNumPushed;
			continue;
		}

		if (StackData.Timer.IsActionTimeUp())
		{
			SaveQueue.AddFront(&PackageData);
			return;
		}

		FSaveCookedPackageContext Context(*this, PackageData, PlatformsForPackage, StackData, EReachability::Build);
		CommitUncookedPackage(Context);
		if (Context.bHasTimeOut)
		{
			// Timeouts can occur because of new objects created during the save, so we need to update our object cache,
			// so we call ReleaseCookedPlatformData and ClearObjectCache to clear it and recache on next attempt.
			check(PackageData.GetState() == EPackageState::SaveActive);
			SaveQueue.Add(&PackageData);
			continue;
		}

		PromoteToSaveComplete(PackageData, ESendFlags::QueueAdd);
		++OutNumPushed;
#if ENABLE_LOW_LEVEL_MEM_TRACKER
		FLowLevelMemTracker::Get().UpdateStatsPerFrame();
#endif
	}
}

void FCookDirector::InsertPhaseTransitionFence()
{
	if (!Coordinator)
	{
		return;
	}

	PhaseTransitionFence = Coordinator->InsertBroadcastFence();
}

void FCookDirector::PumpPhaseTransitionFence(bool& bOutComplete)
{
	if (!Coordinator || PhaseTransitionFence == -1)
	{
		bOutComplete = true;
		return;
	}

	TArray<FWorkerId> PendingWorkers;
	if (Coordinator->IsBroadcastFencePassed(PhaseTransitionFence, &PendingWorkers))
	{
		bOutComplete = true;
		PhaseTransitionFence = -1;
		return;
	}

	double CurrentTime = FPlatformTime::Seconds();
	constexpr float ReportPeriod = 60.f;
	if (IdleStatusLastReportTime + ReportPeriod < CurrentTime)
	{
		TStringBuilder<256> WorkerStr;
		for (FWorkerId WorkerId: PendingWorkers)
		{
			WorkerStr << Coordinator->GetDisplayName(WorkerId) << TEXT(", ");
		}
		check(WorkerStr.Len() >= 0);
		WorkerStr.RemoveSuffix(2); // Remove ", "

		UE_LOGF(LogCook, Display,
			"Waiting on MPCook fence, but { %ls } has not responded to a heartbeat request for %.1f seconds. Continuing to wait...",
			*WorkerStr, CurrentTime - IdleStatusStartTime);
		IdleStatusLastReportTime = CurrentTime;
	}

	bOutComplete = false;
}

void FCookDirector::KickBuildDependencies(FTickStackData& StackData)
{
	check(!IsCookWorkerMode()); // KickBuildDependencies should only be called on the Coordinator or in SPCook.
	if (Coordinator)
	{
		Coordinator->BroadcastMessage(FCoordinatorEventMessage(ECoordinatorEvent::KickBuildDependencies));
	}
	SetCookPhase(ECookPhase::BuildDependencies);

	if (!bDependencyTrackingEnabled)
	{
		// Uncooked BuildDependencies are committed only to record their dependencies for later incremental cooks.
		return;
	}

	// Switch to turn off the commit of uncooked build dependencies, in case it causes a performance problem.
	constexpr bool bCommitUncookedBuildDependenciesEnabled = true;
	if (!bCommitUncookedBuildDependenciesEnabled)
	{
		return;
	}

	FRequestQueue& RequestQueue = PackageDatas->GetRequestQueue();
	// KickBuildDependencies is only called when !RequestQueue.HasRequestsToExplore(). We rely on that and give a warning
	// during BuildDependencies phase if it is ever non-empty.
	check(RequestQueue.GetDiscoveryQueue().IsEmpty());

	TArray<FPackageData*> BuildPackages;
	PackageDatas->LockAndEnumeratePackageDatas([&BuildPackages](FPackageData* PackageData)
		{
			// KickBuildDependencies is only called when no packages are in progress.
			check(!PackageData->IsInProgress());
			for (const TPair<const ITargetPlatform*, FPackagePlatformData>& PlatformPair :
				PackageData->GetPlatformDatas())
			{
				const FPackagePlatformData& PlatformData = PlatformPair.Value;
				if (PlatformData.IsReachable(EReachability::Build) && !PlatformData.IsCommitted())
				{
					BuildPackages.Add(PackageData);
					break;
				}
			}
		});
	if (!BuildPackages.IsEmpty())
	{
		UE_LOGF(LogCook, Display, "UncookedBuildDependencies: Queueing %d packages for load-only commit.", BuildPackages.Num());
		PackageDatas->GetRequestQueue().GetBuildDependencyDiscoveryQueue().MoveAppendRange(BuildPackages.GetData(), BuildPackages.Num());
	}
}

void FCookDirector::PostLoadPackageFixup(FPackageData& PackageData, UPackage* Package)
{
	if (Package->ContainsMap() == false)
	{
		return;
	}
	UObject* Map = Host.FindMap(Package);
	if (!Map)
	{
		return;
	}

	UE_SCOPED_HIERARCHICAL_COOKTIMER(PostLoadPackageFixup);
	UE_TRACK_REFERENCING_PACKAGE_SCOPED(Package, PackageAccessTrackingOps::NAME_PostLoad);

	Host.FixupLoadedMap(Map);

	if (IsCoordinatorCookOnTheFly() || CookByTheBookOptions->bSkipSoftReferences)
	{
		return;
	}

	// Collect world composition tile packages to cook. Called even in RequiredReachability::TargetPlatform in
	// case some map needs this function called to cook correctly.
	TArray<FString> NewPackagesToCook;
	Host.CollectMapTilesToCook(Map, NewPackagesToCook);

	if (RequiredReachability != ERequiredReachability::TargetPlatform)
	{
		FName OwnerName = Package->GetFName();
		for (const FString& PackageName : NewPackagesToCook)
		{
			FPackageData* NewPackageData = PackageDatas->TryAddPackageDataByPackageName(FName(*PackageName));
			if (NewPackageData)
			{
				// Queue as a Cooked reference because an editor-side tile list is not a reference reported from the
				// world's cooked output.
				QueueDiscoveredPackage(*NewPackageData, FInstigator(EInstigator::Dependency, OwnerName),
					EDiscoveredPlatformSet::CopyFromInstigator,
					EDiscoveredEdgeType::Cooked);
			}
		}
	}
}

bool FCookDirector::IsInSession() const
{
	return bSessionRunning;
}

void FCookDirector::ShutdownCookOnTheFly()
{
	if (CookOnTheFlyRequestManager.IsValid())
	{
		UE_LOGF(LogCook, Display, "Shutting down cook on the fly server");
		// Shutting down the request manager joins the connection threads, which hangs if one is still waiting on a queued request.
		CallArtifacts(*this, &ICookArtifact::OnStopCookOnTheFlyRequests);
		CookOnTheFlyRequestManager->Shutdown();
		CookOnTheFlyRequestManager.Reset();

		// Tear the network server down here, while this object is intact. Left to the destructor, a client that
		// reconnects during exit could still be served a RecompileShaders request by a connection thread after the
		// members that handler touches had been destroyed.
		CookOnTheFlyNetworkServer.Reset();

		ShutdownCookSession();
		CallArtifacts(*this, &ICookArtifact::OnShutdownCookOnTheFly);
	}
}

uint32 FCookDirector::GetPackagesPerGC() const
{
	return PackagesPerGC;
}

uint32 FCookDirector::GetPackagesPerPartialGC() const
{
	return MaxNumPackagesBeforePartialGC;
}

double FCookDirector::GetIdleTimeToGC() const
{
	if (IsCookOnTheFlyMode())
	{
		// For COTF we want to release open linker file handles promptly but still give some time for new requests to come in
		return 0.5;
	}
	else
	{
		return IdleTimeToGC;
	}
}

void FCookDirector::TickRequestManager()
{
	if (CookOnTheFlyRequestManager)
	{
		CookOnTheFlyRequestManager->Tick();
	}
}

class FDiffModeUtils
{
public:
	enum class EDiffMode
	{
		None,
		DiffOnly,
		IncrementalValidate,
		IncrementalValidatePhase1,
		IncrementalValidatePhase2,
	};

	void InitializePackageWriter(FCookDirector& Cooker, ICookedPackageWriter*& CookedPackageWriter,
		const FString& ResolvedMetadataPath, FDeterminismManager* InDeterminismManager,
		const ITargetPlatform* TargetPlatform)
	{
		Initialize();
		if (DiffMode == EDiffMode::None)
		{
			bAllowWrite.Emplace(true);
			return;
		}

		bool bCurrentWriterAllowWrite = true;
		ICookedPackageWriter::FCookCapabilities Capabilities = CookedPackageWriter->GetCookCapabilities();
		if (!Capabilities.bDiffModeSupported)
		{
			// All current PackageWriters support bDiffModeSupported; log a fatal error in case a new one is added.
			UE_LOGF(LogCook, Fatal, 
				"A DiffMode was enabled, but the current PackageWriter has bDiffModeSupported=false.");
		}

		// Wrap the incoming writer inside the feature-specific-functionality writer
		FIncrementalValidatePackageWriter* IncrementalValidatePackageWriter = nullptr;
		switch (DiffMode)
		{
		case EDiffMode::DiffOnly:
			CookedPackageWriter = new FDiffPackageWriter(Cooker, TUniquePtr<ICookedPackageWriter>(CookedPackageWriter),
				InDeterminismManager, FDiffPackageWriter::EReportingMode::OutputPackageSummary, TargetPlatform);
			bCurrentWriterAllowWrite = false;
			break;
		case EDiffMode::IncrementalValidate:
			IncrementalValidatePackageWriter = new FIncrementalValidatePackageWriter(Cooker,
				TUniquePtr<ICookedPackageWriter>(CookedPackageWriter), FIncrementalValidatePackageWriter::EPhase::AllInOnePhase,
				ResolvedMetadataPath, InDeterminismManager, TargetPlatform);
			break;
		case EDiffMode::IncrementalValidatePhase1:
			IncrementalValidatePackageWriter = new FIncrementalValidatePackageWriter(Cooker,
				TUniquePtr<ICookedPackageWriter>(CookedPackageWriter), FIncrementalValidatePackageWriter::EPhase::Phase1,
				ResolvedMetadataPath, InDeterminismManager, TargetPlatform);
			break;
		case EDiffMode::IncrementalValidatePhase2:
			IncrementalValidatePackageWriter = new FIncrementalValidatePackageWriter(Cooker,
				TUniquePtr<ICookedPackageWriter>(CookedPackageWriter), FIncrementalValidatePackageWriter::EPhase::Phase2,
				ResolvedMetadataPath, InDeterminismManager, TargetPlatform);
			break;
		default:
			checkNoEntry();
			break;
		}

		if (IncrementalValidatePackageWriter)
		{
			CookedPackageWriter = IncrementalValidatePackageWriter;
			bCurrentWriterAllowWrite = !IncrementalValidatePackageWriter->IsReadOnly();
		}
		if (!bAllowWrite.IsSet())
		{
			bAllowWrite.Emplace(bCurrentWriterAllowWrite);
		}
	}

	bool IsDeterminismDebug() const
	{
		switch (DiffMode)
		{
		case EDiffMode::None: return false;
		case EDiffMode::DiffOnly: return true;
		case EDiffMode::IncrementalValidate: return true;
		case EDiffMode::IncrementalValidatePhase1: return true;
		case EDiffMode::IncrementalValidatePhase2: return true;
		default:
			checkNoEntry();
			return false;
		}
	}

	bool IsFullBuildAllowed() const
	{
		// We require that bAllowWrite has been set - which is done during FindOrCreatePackageWriter - before
		// IsFullBuildAllowed is read.
		check(bAllowWrite.IsSet());
		return *bAllowWrite;
	}

	void Initialize()
	{
		if (bInitialized)
		{
			return;
		}

		DiffMode = EDiffMode::None;
		const TCHAR* CommandLine = FCommandLine::Get();
		auto EnsureMutualExclusion = [this]()
		{
			if (DiffMode != EDiffMode::None)
			{
				UE_LOGF(LogCook, Fatal, "-DiffOnly, and -IncrementalValidate* are mutually exclusive.");
			}
		};

		if (FParse::Param(CommandLine, TEXT("DIFFONLY")))
		{
			EnsureMutualExclusion();
			DiffMode = EDiffMode::DiffOnly;
		}
		if (FParse::Param(CommandLine, TEXT("IncrementalValidate")))
		{
			EnsureMutualExclusion();
			DiffMode = EDiffMode::IncrementalValidate;
		}
		if (FParse::Param(CommandLine, TEXT("IncrementalValidatePhase1")))
		{
			EnsureMutualExclusion();
			DiffMode = EDiffMode::IncrementalValidatePhase1;
		}
		if (FParse::Param(CommandLine, TEXT("IncrementalValidatePhase2")))
		{
			EnsureMutualExclusion();
			DiffMode = EDiffMode::IncrementalValidatePhase2;
		}
		bInitialized = true;
	}

	bool IsDiffModeActive() const
	{
		return DiffMode != EDiffMode::None;
	}

	bool IsIncrementallyModifiedDiagnostics() const
	{
		switch (DiffMode)
		{
		case EDiffMode::None: return false;
		case EDiffMode::DiffOnly: return false;
		case EDiffMode::IncrementalValidate: return true;
		case EDiffMode::IncrementalValidatePhase1: return true;
		case EDiffMode::IncrementalValidatePhase2: return true;
		default:
			checkNoEntry();
			return false;
		}
	}

private:
	bool bInitialized = false;
	EDiffMode DiffMode = EDiffMode::None;
	TOptional<bool> bAllowWrite;
};

void FCookDirector::RecordExternalActorDependencies(TConstArrayView<FName> ExternalActorDependencies)
{
	if (IsCookWorkerMode())
	{
		// The dependencies will be replicated to the CookCoordinator during ReportPromoteToSaveComplete
		return;
	}

	// External actors are a special case in the cooker, and they are only referenced through the
	// WorldPartitionCookPackageSplitter. They are marked as NeverCook, but we need to add them to the cook results so
	// we can detect whether they change in incremental cooks. The splitter has passed in its list of
	// ExternalActorDependencies; add them to the list of cooked packages stored in the AssetRegistry.
	for (FName DependencyName : ExternalActorDependencies)
	{
		FPackageData* DependencyData = PackageDatas->TryAddPackageDataByPackageName(DependencyName);
		if (DependencyData)
		{
			for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
			{
				IAssetRegistryReporter& Reporter = *PlatformManager->GetPlatformData(TargetPlatform)->RegistryReporter;

				DependencyData->SetPlatformCooked(TargetPlatform, ECookResult::NeverCookPlaceholder);
				Reporter.UpdateAssetRegistryData(DependencyName, nullptr /* Package */,
					ECookResult::NeverCookPlaceholder, nullptr /* SavePackageResult */,
					TOptional<TArray<FAssetData>>(), TOptional<FAssetPackageData>(), TOptional<TArray<FAssetDependency>>(),
					*this);
			}
		}
	}
}

bool FCookDirector::HasArtifactAsyncWork() const
{
	for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
	{
		if (Artifact->HasAsyncWork())
		{
			return true;
		}
	}
	return false;
}

int32 FCookDirector::GetNumRemainingArtifactAsyncJobs() const
{
	int32 NumJobs = 0;
	for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
	{
		NumJobs += Artifact->GetNumRemainingAsyncJobs();
	}
	return NumJobs;
}

void FCookDirector::ProcessArtifactAsyncResults(float TimeSlice)
{
	for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
	{
		Artifact->ProcessAsyncResults(TimeSlice);
	}
}

void FCookDirector::OnMachineResourcesChanged(int32 NumCores, int32 NumCoresIncludingHyperthreads)
{
	for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
	{
		Artifact->OnMachineResourcesChanged(NumCores, NumCoresIncludingHyperthreads);
	}
}

void FCookDirector::GetArtifactCookStats(FJsonObject& Stats) const
{
	for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
	{
		Artifact->GetCookStats(Stats);
	}
}

void FCookDirector::ForEachArtifact(TFunctionRef<void(ICookArtifact&)> Function) const
{
	// By index: an artifact may register another one while it is called.
	for (int32 Index = 0; Index < CookArtifacts.Num(); ++Index)
	{
		Function(*CookArtifacts[Index]);
	}
}

void FCookDirector::Initialize( ECookMode DesiredCookMode, ECookInitializationFlags InCookFlags, const FString &InOutputDirectoryOverride )
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCookDirector::Initialize);
	LLM_SCOPE_BYTAG(Cooker);

	// The cooker does not support running during the editor IDE. It modifies packages and runs for long periods
	// of time without allowing the engine to update messages for a user, and it does not handle many events that
	// the editor sends such as OnObjectPropertyChanged.
	check(!GIsEditor || IsRunningCommandlet());

	CurrentCookMode = DesiredCookMode;
	CookFlags = InCookFlags;

	PackageDatas = MakeUnique<FPackageDatas>(*this);
	PlatformManager = MakeUnique<FPlatformManager>();
	PackageTracker = MakeUnique<FPackageTracker>(*this);
	DiffModeHelper = MakeUnique<FDiffModeUtils>();
	BuildDefinitions = MakeUnique<FBuildDefinitions>();
	SharedLooseFilesCookArtifactReader = MakeShared<FLooseFilesCookArtifactView>();
	AllContextArtifactReader = MakeUnique<FLayeredCookArtifactView>();
	AllContextArtifactReader->AddLayer(SharedLooseFilesCookArtifactReader.ToSharedRef());
	CookByTheBookOptions = MakeUnique<FCookByTheBookOptions>();
	CookOnTheFlyOptions = MakeUnique<FCookOnTheFlyOptions>();
	AssetRegistry = IAssetRegistry::Get();
	GCDiagnosticContext = MakeUnique<FCookGCDiagnosticContext>();
	StallDetector = MakeUnique<FStallDetector>();
	LogHandler.Reset(CreateLogHandler(*this));

	GlobalArtifact = new FGlobalCookArtifact(*this);
	TRefCountPtr<ICookArtifact> RefCounter(GlobalArtifact);
	RegisterArtifact(GlobalArtifact);
	// We keep a raw pointer and rely on RegisterArtifact holding the reference.
	check(RefCounter.GetRefCount() > 1);

	if (!IsCookWorkerMode())
	{
		FSelectorFileArtifact* SelectorFileArtifact = new FSelectorFileArtifact();
		TRefCountPtr<ICookArtifact> SelectorFileRefCounter(SelectorFileArtifact);
		RegisterArtifact(SelectorFileArtifact);
		check(SelectorFileRefCounter.GetRefCount() > 1);

		WorkerRequests.Reset(new FWorkerRequestsLocal());
		RuntimeDependencyCache = MakeUnique<FRuntimeDependencyCache>();
	}
	else
	{
		check(WorkerRequests); // Caller should have constructed
	}
	FAutoCookArtifact::RegisterAll(*this);
	CoordinatorCookMode = WorkerRequests->GetCoordinatorCookMode(*this);
	if (IsCookByTheBookMode())
	{
		bool bLaunchedByEditor = Host.WasLaunchedByEditor();
		int32 CookProcessCount=-1;
		bool bSetByCommandLine = FParse::Value(FCommandLine::Get(), TEXT("-CookProcessCount="), CookProcessCount);
		if (CookProcessCount < 0 && bLaunchedByEditor)
		{
			GConfig->GetInt(TEXT("CookSettings"), TEXT("CookProcessCountFromEditor"), CookProcessCount, GEditorIni);
		}
		if (CookProcessCount < 0)
		{
			GConfig->GetInt(TEXT("CookSettings"), TEXT("CookProcessCount"), CookProcessCount, GEditorIni);
		}
		CookProcessCount = FMath::Max(1, CookProcessCount);
		if (CookProcessCount > FWorkerId::GetMaxCookWorkerCount())
		{
			// We could clamp it and continue on, but it's not clear what to clamp it to. If they ask for
			// 1 billion by accidental typo in the ini, what should we set it to?
			UE_LOGF(LogCook, Fatal, "Invalid CookProcessCount=%d, maximum value is %d.",
				CookProcessCount, FWorkerId::GetMaxCookWorkerCount());
		}
		if (CookProcessCount > 1)
		{
			Coordinator = MakeUnique<FCookCoordinator>(*this, CookProcessCount, bSetByCommandLine);
			if (!Coordinator->IsMultiprocessAvailable())
			{
				Coordinator.Reset();
			}
		}
		else
		{
			UE_LOGF(LogCook, Display, "CookProcessCount=%d. CookMultiprocess is disabled and the cooker is running as a single process.",
				CookProcessCount);
		}
	}

	InitializeTls();
	FPlatformManager::InitializeTls();

	LoadInitializeConfigSettings(InOutputDirectoryOverride);

	CookProgressRetryBusyPeriodSeconds = GCookProgressRetryBusyTime;
	if (IsCookOnTheFlyMode())
	{
		// Remove sleeps when waiting on async operations and otherwise idle; busy wait instead to minimize latency
		CookProgressRetryBusyPeriodSeconds = 0.0f;
	}
	DisplayUpdatePeriodSeconds = FMath::Min(GCookProgressRepeatTime, FMath::Min(GCookProgressUpdateTime, GCookProgressDiagnosticTime));

	PollNextTimeSeconds = MAX_flt;
	PollNextTimeIdleSeconds = MAX_flt;

	CurrentAsyncCacheForType = MaxAsyncCacheForType;
	// CookWorker and CookByTheBook do not initialize tracking until BlockOnStartupPackages (after
	// BlockOnAssetRegistry), so that they get the exact list of StartupPackages, but CookOnTheFly does not wait for
	// those so this is the only opportunity it has.
	if (IsCookOnTheFlyMode())
	{
		TSet<FName> StartupPackages;
		PackageTracker->InitializeTracking(StartupPackages);
		NumPackagesHistory.Initialize(PackageTracker->NumLoadedPackages());
		CookByTheBookOptions->StartupPackages = MoveTemp(StartupPackages);
	}

	IdleStatus = EIdleStatus::Done;
	IdleStatusStartTime = FPlatformTime::Seconds();
	IdleStatusLastReportTime = IdleStatusStartTime;

	// It is perfectly safe to allow preloading in any environment whenever async loading is active
	// since we won't try to deal with linkers directly, we'll use proper calls to LoadPackageAsync in the preloader.
	if (IsAsyncLoadingMultithreaded())
	{
		bPreloadingEnabled = true;
	}
	else 
	{
		if (!IsCookOnTheFlyMode() &&
			FPlatformMisc::SupportsMultithreadedFileHandles() && // Preloading moves file handles between threads
			!GAllowCookedDataInEditorBuilds // // Use of preloaded files is not yet implemented when GAllowCookedDataInEditorBuilds is on, see FLinkerLoad::CreateLoader
			)
		{
			bPreloadingEnabled = true;
			FLinkerLoad::SetPreloadingEnabled(true);
		}
	}

	// Prepare a map of SplitDataClass to FRegisteredCookPackageSplitter* for TryGetRegisteredCookPackageSplitter to use
	RegisteredSplitDataClasses.Reset();
	Private::FRegisteredCookPackageSplitter::ForEach([this](Private::FRegisteredCookPackageSplitter* RegisteredCookPackageSplitter)
	{
		UClass* SplitDataClass = RegisteredCookPackageSplitter->GetSplitDataClass();
		for (TObjectIterator<UClass> ClassIt; ClassIt; ++ClassIt)
		{
			if (ClassIt->IsChildOf(SplitDataClass) && !ClassIt->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
			{
				RegisteredSplitDataClasses.Add(SplitDataClass, RegisteredCookPackageSplitter);
			}
		}
	});

	FCoreUObjectDelegates::GetPreGarbageCollectDelegate().AddRaw(this, &FCookDirector::PreGarbageCollect);
	FCoreUObjectDelegates::GetPostGarbageCollect().AddRaw(this, &FCookDirector::PostGarbageCollect);

	GetTargetPlatformManager()->GetOnTargetPlatformsInvalidatedDelegate().AddRaw(this, &FCookDirector::OnTargetPlatformsInvalidated);

	UE::CookAssetRegistryAccessTracker::FCookAssetRegistryAccessTracker::Get().Init();
}

void FCookDirector::InitializeAtFirstSession()
{
	UE::EditorDomain::UtilsCookInitialize();
	Dependency::Private::CookInitialize();
}

void FCookDirector::LoadInitializeConfigSettings(const FString& InOutputDirectoryOverride)
{
	FInitializeConfigSettings Settings;
	WorkerRequests->GetInitializeConfigSettings(*this, InOutputDirectoryOverride, Settings);
	SetInitializeConfigSettings(MoveTemp(Settings));
}

void FInitializeConfigSettings::LoadLocal(const FString& InOutputDirectoryOverride)
{
	OutputDirectoryOverride = InOutputDirectoryOverride;

	MaxConcurrentShaderJobs = FPlatformMisc::NumberOfCores() * 4; // TODO: document why number of cores * 4 is a good default
	GConfig->GetInt(TEXT("CookSettings"), TEXT("MaxConcurrentShaderJobs"), MaxConcurrentShaderJobs, GEditorIni);

	PackagesPerGC = 500;
	int32 ConfigPackagesPerGC = 0;
	if (GConfig->GetInt( TEXT("CookSettings"), TEXT("PackagesPerGC"), ConfigPackagesPerGC, GEditorIni ))
	{
		// Going unsigned. Make negative values 0
		PackagesPerGC = ConfigPackagesPerGC > 0 ? ConfigPackagesPerGC : 0;
	}

	IdleTimeToGC = 20.0;
	GConfig->GetDouble( TEXT("CookSettings"), TEXT("IdleTimeToGC"), IdleTimeToGC, GEditorIni );

	auto ReadMemorySetting = [](const TCHAR* SettingName, uint64& TargetVariable)
	{
		int32 ValueInMB = 0;
		if (GConfig->GetInt(TEXT("CookSettings"), SettingName, ValueInMB, GEditorIni))
		{
			ValueInMB = FMath::Max(ValueInMB, 0);
			TargetVariable = ValueInMB * 1024LL * 1024LL;
			return true;
		}
		return false;
	};

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	MemoryMaxUsedVirtual = 0;
	MemoryMaxUsedPhysical = 0;
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	MemoryMinFreeVirtual = 0;
	MemoryMinFreePhysical = 0;
	bUseSoftGC = false;
	SoftGCStartNumerator = 5;
	SoftGCDenominator = 10;

	PRAGMA_DISABLE_DEPRECATION_WARNINGS
	ReadMemorySetting(TEXT("MemoryMaxUsedVirtual"), MemoryMaxUsedVirtual);
	ReadMemorySetting(TEXT("MemoryMaxUsedPhysical"), MemoryMaxUsedPhysical);

	if (MemoryMaxUsedVirtual != 0)
	{
		UE_LOGF(LogCook, Warning, "Setting MemoryMaxUsedVirtual will be deprecated in future version. Please remove it from the settings files."
			"On systems with too little memory to load the minimum set required to cook some packages, frequent garbage collection will stall progress, "
			"we now detect this stall and terminate the cook with an assertion rather than the previous behavior of MemoryMaxUsedVirtual, "
			"which would terminate it with an OutOfMemory message.")
	}

	if (MemoryMaxUsedPhysical != 0)
	{
		UE_LOGF(LogCook, Warning, "Setting MemoryMaxUsedPhysical will be deprecated in future version. Please remove it from the settings files."
			"On systems with too little memory to load the minimum set required to cook some packages, frequent garbage collection will stall progress, "
			"we now detect this stall and terminate the cook with an assertion rather than the previous behavior of MemoryMaxUsedPhysical, "
			"which would terminate it with an OutOfMemory message.")
	}
	PRAGMA_ENABLE_DEPRECATION_WARNINGS

	ReadMemorySetting(TEXT("MemoryMinFreeVirtual"), MemoryMinFreeVirtual);
	ReadMemorySetting(TEXT("MemoryMinFreePhysical"), MemoryMinFreePhysical);
	FString ConfigText(TEXT("None"));
	GConfig->GetString(TEXT("CookSettings"), TEXT("MemoryTriggerGCAtPressureLevel"), ConfigText, GEditorIni);
	if (!LexTryParseString(MemoryTriggerGCAtPressureLevel, ConfigText))
	{
		UE_LOGF(LogCook, Error, "Unrecognized value \"%ls\" for MemoryTriggerGCAtPressureLevel. Expected None or Critical.",
			*ConfigText);
	}
	GConfig->GetBool(TEXT("CookSettings"), TEXT("bUseSoftGC"), bUseSoftGC, GEditorIni);
	GConfig->GetInt(TEXT("CookSettings"), TEXT("SoftGCStartNumerator"), SoftGCStartNumerator, GEditorIni);
	GConfig->GetInt(TEXT("CookSettings"), TEXT("SoftGCDenominator"), SoftGCDenominator, GEditorIni);
	GConfig->GetFloat(TEXT("CookSettings"), TEXT("SoftGCTimeFractionBudget"), SoftGCTimeFractionBudget, GEditorIni);
	GConfig->GetFloat(TEXT("CookSettings"), TEXT("SoftGCMinimumPeriodSeconds"), SoftGCMinimumPeriodSeconds, GEditorIni);

	MemoryExpectedFreedToSpreadRatio = 0.10f;
	GConfig->GetFloat(TEXT("CookSettings"), TEXT("MemoryExpectedFreedToSpreadRatio"),
		MemoryExpectedFreedToSpreadRatio, GEditorIni);

	MinFreeUObjectIndicesBeforeGC = 100000;
	GConfig->GetInt(TEXT("CookSettings"), TEXT("MinFreeUObjectIndicesBeforeGC"), MinFreeUObjectIndicesBeforeGC, GEditorIni);
	MinFreeUObjectIndicesBeforeGC = FMath::Max(MinFreeUObjectIndicesBeforeGC, 0);

	MaxNumPackagesBeforePartialGC = 400;
	GConfig->GetInt(TEXT("CookSettings"), TEXT("MaxNumPackagesBeforePartialGC"), MaxNumPackagesBeforePartialGC, GEditorIni);

	GConfig->ForEachValueInSection(TEXT("CookPlatformDataCacheSettings"), GEditorIni,
		[this](FName EntryName, const FString& Value)
		{
			int32 ReadValue = FCString::Atoi(*Value);
			int32 Count = FMath::Max(2, ReadValue);
			MaxAsyncCacheForType.Add(EntryName, Count);
		});

	bRandomizeCookOrder = FParse::Param(FCommandLine::Get(), TEXT("RANDOMPACKAGEORDER")) ||
		(FParse::Param(FCommandLine::Get(), TEXT("DIFFONLY")) && !FParse::Param(FCommandLine::Get(), TEXT("DIFFNORANDCOOK")));
}

static EMPCookGeneratorSplit ParseMPCookGeneratorSplitFromString(const FString& Text)
{
	if (Text.IsEmpty() || Text == TEXTVIEW("AnyWorker"))
	{
		return EMPCookGeneratorSplit::AnyWorker;
	}
	else if (Text == TEXTVIEW("AllOnSameWorker"))
	{
		return EMPCookGeneratorSplit::AllOnSameWorker;
	}
	if (Text == TEXTVIEW("SomeOnSameWorker"))
	{
		return EMPCookGeneratorSplit::SomeOnSameWorker;
	}
	if (Text == TEXTVIEW("NoneOnSameWorker"))
	{
		return EMPCookGeneratorSplit::NoneOnSameWorker;
	}
	else
	{
		UE_LOGF(LogCook, Error,
			"Invalid value -MPCookGeneratorSplit=%ls. Valid values: { AnyWorker, AllOnSameWorker, SomeOnSameWorker, NoneOnSameWorker }.",
			*Text);
		return EMPCookGeneratorSplit::AnyWorker;
	}
}

namespace CVarControl
{
	void UpdateCVars(FBeginCookContext& BeginContext, FName OverrideDeviceProfileName, int32 OverrideCookCVarControl)
	{
		static FName CookTimeCVarTag("CookTimeCVars");

		const int32 CookTimeCVarControl = (OverrideCookCVarControl >= 0 && OverrideCookCVarControl <= 3) ? OverrideCookCVarControl : GCookTimeCVarControl;
		if (CookTimeCVarControl == 2 || CookTimeCVarControl == 3 || !OverrideDeviceProfileName.IsNone())
		{
			checkf(BeginContext.TargetPlatforms.Num() == 1, TEXT("When using Cook.CVarControl in mode 2 or 3, or specifying a device profile override, only a single TargetPlatform may be cooked at once."));
		}

		// in case we had cooked before on this run, reset everything
		IConsoleManager::Get().UnsetAllConsoleVariablesWithTag(CookTimeCVarTag);

#if ALLOW_OTHER_PLATFORM_CONFIG
		// hook up some global mappings
		// @todo clear out existing mappings for each Invalidate?
		for (const ITargetPlatform* Platform : BeginContext.TargetPlatforms)
		{
			FName PlatformName = *Platform->IniPlatformName();
			FName DPName = OverrideDeviceProfileName.IsNone() ? *Platform->CookingDeviceProfileName() : OverrideDeviceProfileName;

			if (CookTimeCVarControl != 0)
			{
				// register that when we cook for this platform, we will want to use the given DP when looking up CVar values
				// if it matches the platform, we don't set it, because that's the default, so don't actually do anything special
				if (DPName != PlatformName)
				{
					ConsoleVariablePlatformMapping::RegisterPlatformToDeviceProfileMapping(PlatformName, DPName);
				}
			}
			if (CookTimeCVarControl == 2)
			{
				IConsoleManager::Get().StompPlatformCVars(PlatformName, DPName.ToString(), CookTimeCVarTag, ECVF_SetByCode, ECVF_Preview, ECVF_Cheat);
			}
			else if (CookTimeCVarControl == 3)
			{
				IConsoleManager::Get().StompPlatformCVars(PlatformName, DPName.ToString(), CookTimeCVarTag, ECVF_SetByCode, ECVF_Default, ECVF_Default);
			}

			if (CookTimeCVarControl != 0)
			{
				CallArtifacts(BeginContext.Cooker, &ICookArtifact::RegisterPlatformCVarMappings, Platform);
			}
		}
#endif
	}
}

void FCookDirector::SetInitializeConfigSettings(FInitializeConfigSettings&& Settings)
{
	Settings.MoveToLocal(*this);

	// For preload to actually be able to pipeline with load/batch, we need both RequestBatchSize
	// and MaxPreloadAllocated to be bigger than LoadBatchSize so that we won't consume all preloads
	// for every iteration.
	DesiredSaveQueueLength = 8;
	
	// Best preloading performance is achieved when all the loading parameters have the same value
	// and that value is high enough to get multithreaded async loading using all cores.
	if (IsAsyncLoadingMultithreaded())
	{
		DesiredLoadQueueLength = 128;
		LoadBatchSize = DesiredLoadQueueLength;
		RequestBatchSize = DesiredLoadQueueLength * 2;
		MaxPreloadAllocated = DesiredLoadQueueLength * 2;
	}
	else
	{
		MaxPreloadAllocated = 32;
		DesiredLoadQueueLength = 8;
		LoadBatchSize = 16;
		RequestBatchSize = 32;
	}

	WaitForAsyncSleepSeconds = 1.0f;


	// See if there are any plugins that need to be remapped for the sandbox
	const FProjectDescriptor* Project = IProjectManager::Get().GetCurrentProject();
	if (Project != nullptr)
	{
		PluginsToRemap = IPluginManager::Get().GetEnabledPlugins();
		TArray<FString> AdditionalPluginDirs = Project->GetAdditionalPluginDirectories();
		// Remove all plugins that are not in the additional directories. Plugins not in additional directories
		// are under ProjectRoot or EngineRoot and do not need remapping.
		for (int32 Index = PluginsToRemap.Num() - 1; Index >= 0; Index--)
		{
			bool bRemove = true;
			for (const FString& PluginDir : AdditionalPluginDirs)
			{
				// If this plugin is in a directory that needs remapping
				if (PluginsToRemap[Index]->GetBaseDir().StartsWith(PluginDir))
				{
					bRemove = false;
					break;
				}
			}
			if (bRemove)
			{
				PluginsToRemap.RemoveAt(Index);
			}
		}
	}

	if (SoftGCTimeFractionBudget > 0)
	{
		SoftGCHistory.Reset(new FSoftGCHistory());
	}

	// The rest of this function parses config settings that are reparsed on every CookCoordinator and CookWorker rather than
	// being replicated from CookCoordinator to CookWorker


	const TCHAR* CommandLine = FCommandLine::Get();

	// Parse -cookshow... flags
	bool bShowRemaining = !!(GCookProgressDisplay & (int32)ECookProgressDisplayMode::RemainingPackages);
	bool bShowPackageNames = !!(GCookProgressDisplay & (int32)ECookProgressDisplayMode::PackageNames);
	bool bShowInstigators = !!(GCookProgressDisplay & (int32)ECookProgressDisplayMode::Instigators);
	ParseBoolParamOrValue(CommandLine, TEXT("cookshowremaining"), bShowRemaining);
	ParseBoolParamOrValue(CommandLine, TEXT("cookshowpackagenames"), bShowPackageNames);
	ParseBoolParamOrValue(CommandLine, TEXT("cookshowinstigators"), bShowInstigators);
	GCookProgressDisplay = 0;
	GCookProgressDisplay |= bShowRemaining ? (int32)ECookProgressDisplayMode::RemainingPackages : 0;
	GCookProgressDisplay |= bShowPackageNames ? (int32)ECookProgressDisplayMode::PackageNames : 0;
	GCookProgressDisplay |= bShowInstigators ? (int32)ECookProgressDisplayMode::Instigators : 0;

	// Report the memory settings
	UE_LOGF(LogCook, Display, "CookSettings for Memory:%ls", *GetCookSettingsForMemoryLogText());

	ParseCookFilters();

	bCallIsCachedOnSaveCreatedObjects = FParse::Param(CommandLine, TEXT("CallIsCachedOnSaveCreatedObjects"));

	ProjectCookIncrementalVersion = FGuid(0, 0, 0, 0);
	FString GuidText;
	if (GConfig->GetString(TEXT("CookSettings"), TEXT("ProjectCookIncrementalVersion"), GuidText, GEditorIni))
	{
		if (!FGuid::Parse(GuidText, ProjectCookIncrementalVersion))
		{
			UE_LOGF(LogCook, Error,
				"Invalid config setting Editor.ini:[CookSettings]:ProjectCookIncrementalVersion=%ls. Expected a hexadecimal guid string: ProjectCookIncrementalVersion=A0C50A4C-3305-4AB1-A401-66635AEFDD7F. FGuid(0,0,0,0) will be used instead.",
				*GuidText);
		}
	}

	bSkipSave = FParse::Param(CommandLine, TEXT("CookSkipSave"));

	FString Severity;
	GConfig->GetString(TEXT("CookSettings"), TEXT("CookerIdleWarningSeverity"), Severity, GEditorIni);
	CookerIdleWarningSeverity = ParseLogVerbosityFromString(Severity);
	GConfig->GetString(TEXT("CookSettings"), TEXT("UnexpectedLoadWarningSeverity"), Severity, GEditorIni);
	UnexpectedLoadWarningSeverity = ParseLogVerbosityFromString(Severity);

	bCookFastStartup = FParse::Param(CommandLine, TEXT("cookfaststartup"));

	const UProjectPackagingSettings* PackagingSettings = Cast<UProjectPackagingSettings>(UProjectPackagingSettings::StaticClass()->GetDefaultObject());
	if (PackagingSettings->bTreatWarningsAsErrorsOnCook)
	{
		GWarn->TreatWarningsAsErrors = true;
	}

	FString GeneratorSplit;
	GConfig->GetString(TEXT("CookSettings"), TEXT("MPCookGeneratorSplit"), GeneratorSplit, GEditorIni);
	FParse::Value(CommandLine, TEXT("-MPCookGeneratorSplit="), GeneratorSplit);
	MPCookGeneratorSplit = ParseMPCookGeneratorSplitFromString(GeneratorSplit);

	bDeterminismDebug = FParse::Param(CommandLine, TEXT("cookdeterminism")) ||
		FParse::Param(CommandLine, TEXT("diffonlybase"));

	FParse::Value(CommandLine, TEXT("-CookCVarControl="), OverrideCookCVarControl);
	FParse::Value(CommandLine, TEXT("-DeviceProfile="), OverrideDeviceProfileName);

	bIncrementallyModifiedDiagnostics = FParse::Param(CommandLine, TEXT("CookIncrementallyModifiedDiagnostics"))
		|| FParse::Param(CommandLine, TEXT("Cook.Diagnostic.Modified"));

	bCookingDLCBaseGamePlugin = FParse::Param(CommandLine, TEXT("CookingDLCBaseGamePlugin"));
}

void FCookDirector::ParseCookFilters()
{
	CookFilterIncludedClasses.Empty();
	CookFilterIncludedAssetClasses.Empty();
	bCookFilter = false;
	if (!IsCookByTheBookMode())
	{
		return;
	}

	ParseCookFilters(TEXT("cookincludeclass"), TEXT("contain an object"), CookFilterIncludedClasses);
	ParseCookFilters(TEXT("cookincludeassetclass"), TEXT("contain an asset"), CookFilterIncludedAssetClasses);
}

void FCookDirector::ParseCookFilters(const TCHAR* Parameter, const TCHAR* Message, TSet<FName>& OutFilterClasses)
{
	FString IncludeClassesString;
	TStringBuilder<256> FullParameter(InPlace, TEXT("-"), Parameter, TEXT("="));
	if (FParse::Value(FCommandLine::Get(), *FullParameter, IncludeClassesString))
	{
		TArray<FString> IncludeClasses;
		TConstArrayView<const TCHAR*> Delimiters = GetCommandLineDelimiterStrs();
		IncludeClassesString.ParseIntoArray(IncludeClasses, Delimiters.GetData(), Delimiters.Num(),
			true /* bCullEmpty */);
		TArray<FTopLevelAssetPath> RootNames;
		for (FString& IncludeClassString : IncludeClasses)
		{
			FTopLevelAssetPath ClassPath;
			if (!UClass::IsShortTypeName(IncludeClassString))
			{
				ClassPath.TrySetPath(IncludeClassString);
			}
			else
			{
				ClassPath = UClass::TryConvertShortTypeNameToPathName<UClass>(IncludeClassString);
			}
			if (!ClassPath.IsValid())
			{
				UE_LOGF(LogCook, Error, "%ls: Could not convert string '%ls' into a class path. Ignoring it.",
					Parameter, *IncludeClassString);
				continue;
			}
			UClass* IncludedClass = FindObject<UClass>(nullptr, *ClassPath.ToString());
			if (!IncludedClass)
			{
				UE_LOGF(LogCook, Error, "%ls: Could not find class with ClassPath '%ls'. Ignoring it.",
					Parameter, *IncludeClassString);
				continue;
			}
			FTopLevelAssetPath NormalizedClassPath(IncludedClass);
			RootNames.Add(NormalizedClassPath);
			OutFilterClasses.Add(FName(*NormalizedClassPath.ToString()));
		}
		if (!RootNames.IsEmpty())
		{
			TSet<FTopLevelAssetPath> DerivedClassNames;
			AssetRegistry->GetDerivedClassNames(RootNames, TSet<FTopLevelAssetPath>() /* ExcludedClassNames */,
				DerivedClassNames);
			for (const FTopLevelAssetPath& NormalizedClassPath : DerivedClassNames)
			{
				OutFilterClasses.Add(FName(*NormalizedClassPath.ToString()));
			}

			UE_LOGF(LogCook, Display, "%ls: Only cooking packages that %ls with class in { %ls }",
				Parameter, Message, *TStringBuilder<256>().Join(RootNames, TEXTVIEW(", ")));
			bCookFilter = true;
		}
	}
}

bool FCookDirector::TryInitializeCookWorker()
{
	FCoordinatorConnectionInfo ConnectInfo;
	if (!ConnectInfo.TryParseCommandLine())
	{
		return false;
	}
	CookWorkerClient = MakeUnique<FCookWorkerClient>(*this);
	TUniquePtr<FWorkerRequestsRemote> RemoteTasks = MakeUnique<FWorkerRequestsRemote>(*this);
	if (!CookWorkerClient->TryConnect(MoveTemp(ConnectInfo)))
	{
		return false;
	}
	WorkerRequests.Reset(RemoteTasks.Release());
	Initialize(ECookMode::CookWorker, CookWorkerClient->GetCookInitializationFlags(), FString());
	StartCookAsCookWorker();
	return true;
}

void FCookDirector::InitializeSession()
{
	UE_SCOPED_COOKTIMER(InitializeSession);
	if (!bFirstCookInThisProcessInitialized)
	{
		// This is the first cook; set bFirstCookInThisProcess=true for the entire cook until SetBeginCookConfigSettings is called to mark the second cook
		bFirstCookInThisProcessInitialized = true;
		bFirstCookInThisProcess = true;
	}
	else
	{
		// We have cooked before; set bFirstCookInThisProcess=false
		bFirstCookInThisProcess = false;
	}

	if (bFirstCookInThisProcess)
	{
		InitializeAtFirstSession();
	}

	NumObjectsHistory.Initialize(GUObjectArray.GetObjectArrayNumMinusAvailable());
	VirtualMemoryHistory.Initialize(FPlatformMemory::GetStats().UsedVirtual);
	SetCookPhase(ECookPhase::Cook);
	InitialRequestCount = 0;
}

FInstigator FCookDirector::GetInstigator(FName PackageName) const
{
	return GetInstigatorAny(PackageName, EReachability::All);
}

FInstigator FCookDirector::GetInstigatorAny(FName PackageName, EReachability Reachability) const
{
	FPackageData* PackageData = PackageDatas->FindPackageDataByPackageName(PackageName);
	if (!PackageData)
	{
		return FInstigator(EInstigator::NotYetRequested);
	}
	return PackageData->GetInstigatorAny(Reachability);
}

TArray<FInstigator> FCookDirector::GetInstigatorChain(FName PackageName) const
{
	TArray<FInstigator> Result;
	TSet<FName> NamesOnChain;
	NamesOnChain.Add(PackageName);

	for (;;)
	{
		FPackageData* PackageData = PackageDatas->FindPackageDataByPackageName(PackageName);
		if (!PackageData)
		{
			Result.Add(FInstigator(EInstigator::NotYetRequested));
			return Result;
		}
		const FInstigator& Last = Result.Add_GetRef(PackageData->GetInstigatorAny(EReachability::All));
		bool bGetNext = false;
		switch (Last.Category)
		{
			case EInstigator::Dependency: bGetNext = true; break;
			case EInstigator::HardDependency: bGetNext = true; break;
			case EInstigator::HardEditorOnlyDependency: bGetNext = true; break;
			case EInstigator::SoftDependency: bGetNext = true; break;
			case EInstigator::Unsolicited: bGetNext = true; break;
			case EInstigator::EditorOnlyLoad: bGetNext = true; break;
			case EInstigator::SaveTimeHardDependency: bGetNext = true; break;
			case EInstigator::SaveTimeSoftDependency: bGetNext = true; break;
			case EInstigator::ForceExplorableSaveTimeSoftDependency: bGetNext = true; break;
			case EInstigator::GeneratedPackage: bGetNext = true; break;
			case EInstigator::BuildDependency: bGetNext = true; break;
			case EInstigator::CoreRedirect: bGetNext = true; break;
			default: break;
		}
		if (!bGetNext)
		{
			return Result;
		}
		PackageName = Last.Referencer;
		if (PackageName.IsNone())
		{
			return Result;
		}
		bool bAlreadyExists = false;
		NamesOnChain.Add(PackageName, &bAlreadyExists);
		if (bAlreadyExists)
		{
			return Result;
		}
	}
}

ECookType FCookDirector::GetCookType() const
{
	if (IsCoordinatorCookByTheBook())
	{
		return ECookType::ByTheBook;
	}
	else
	{
		check(this->IsCoordinatorCookOnTheFly());
		return ECookType::OnTheFly;
	}
}

ERequiredReachability FCookDirector::GetRequiredReachability() const
{
	return RequiredReachability;
}

ECookingDLC FCookDirector::GetCookingDLC() const
{
	if (!IsCookingDLC())
	{
		return ECookingDLC::No;
	}
	if (bCookingDLCBaseGamePlugin)
	{
		// Temporary solution to support ExperimentalFeature MultiProductBuild: separate cooks that will be welded
		// together into the basegame BuildLayer should not be treated as the legacy idea of DLC. We plan to change
		// this later into a new concept - BuildLayers - and replace the ECookingDLC API with functions that read
		// properties about the BuildLayer being cooked from project-specific code in AssetManager.
		return ECookingDLC::No;
	}
	return ECookingDLC::Yes;
}

FString FCookDirector::GetDLCName() const
{
	return CookByTheBookOptions->DlcName;
}

FString FCookDirector::GetBasedOnReleaseVersion() const
{
	if (!IsCookingDLC() && CookByTheBookOptions->CreateReleaseVersion.IsEmpty())
	{
		return FString();
	}
	return CookByTheBookOptions->BasedOnReleaseVersion;
}

FString FCookDirector::GetCreateReleaseVersion() const
{
	return CookByTheBookOptions->CreateReleaseVersion;
}

EProcessType FCookDirector::GetProcessType() const
{
	if (IsCookWorkerMode())
	{
		return EProcessType::Worker;
	}
	else if (Coordinator)
	{
		return EProcessType::Coordinator;
	}
	else
	{
		return EProcessType::SingleProcess;
	}
}

ECookValidationOptions FCookDirector::GetCookValidationOptions() const
{
	ECookValidationOptions ValidationOptions = ECookValidationOptions::None;
	if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::RunAssetValidation))
	{
		ValidationOptions |= ECookValidationOptions::RunAssetValidation;
	}
	if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::RunMapValidation))
	{
		ValidationOptions |= ECookValidationOptions::RunMapValidation;
	}
	if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::ValidationErrorsAreFatal))
	{
		ValidationOptions |= ECookValidationOptions::ValidationErrorsAreFatal;
	}
	return ValidationOptions;
}

bool FCookDirector::IsIncremental() const
{
	// TODO: For simplicity, we provide a single bool for all platforms in multiprocess cooks
	// But it is not currently guaranteed that they all have the same value; add enforcement of
	// that in CookByTheBookStarted.
	if (!PlatformManager || PlatformManager->GetNumSessionPlatforms() == 0)
	{
		return false;
	}
	const ITargetPlatform* TargetPlatform = PlatformManager->GetSessionPlatforms()[0];
	FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
	return !PlatformData->bFullBuild;
}

TArray<const ITargetPlatform*> FCookDirector::GetSessionPlatforms() const
{
	// ICookInfo promises an empty array outside of a session, which includes CookOnTheFly before any platform has
	// been requested. FPlatformManager::GetSessionPlatforms asserts in that state, so check for a session first.
	if (!PlatformManager || !IsInSession())
	{
		return TArray<const ITargetPlatform*>();
	}
	return PlatformManager->GetSessionPlatforms();
}

FString FCookDirector::GetCookOutputFolder(const ITargetPlatform* TargetPlatform) const
{
	if (!SandboxFile || !PlatformManager || !TargetPlatform)
	{
		return FString();
	}
	if (!PlatformManager->HasSessionPlatform(TargetPlatform))
	{
		return FString();
	}
	FString Result = SandboxFile->GetSandboxDirectory(TargetPlatform->PlatformName());
	FPaths::MakeStandardFilename(Result);
	return Result;
}

FString FCookDirector::GetCookMetadataOutputFolderInternal(const ITargetPlatform* TargetPlatform) const
{
	if (!SandboxFile || !TargetPlatform)
	{
		return FString();
	}

	return ConvertToFullSandboxPath(GetMetadataDirectory(), true, TargetPlatform->PlatformName());
}

FString FCookDirector::GetCookMetadataOutputFolder(const ITargetPlatform* TargetPlatform) const
{
	if (!PlatformManager || !PlatformManager->HasSessionPlatform(TargetPlatform))
	{
		return FString();
	}

	return GetCookMetadataOutputFolderInternal(TargetPlatform);
}

void FCookDirector::RegisterCollector(IMPCollector* Collector, EProcessType ProcessType)
{
	TRefCountPtr<IMPCollector> DeleteIfUnusedAndCallerHasNoReference(Collector);
	if (Coordinator)
	{
		if (ProcessType == EProcessType::Coordinator || ProcessType == EProcessType::AllMPCook)
		{
			Coordinator->Register(Collector);
		}
	}
	else if (CookWorkerClient)
	{
		if (ProcessType == EProcessType::Worker || ProcessType == EProcessType::AllMPCook)
		{
			CookWorkerClient->Register(Collector);
		}
	}
}

void FCookDirector::UnregisterCollector(IMPCollector* Collector)
{
	TRefCountPtr<IMPCollector> DeleteIfCallerHasNoReference(Collector);
	if (Coordinator)
	{
		Coordinator->Unregister(Collector);
	}
	else if (CookWorkerClient)
	{
		CookWorkerClient->Unregister(Collector);
	}
}

void FCookDirector::RegisterArtifact(ICookArtifact* Artifact)
{
	if (!Artifact)
	{
		return;
	}

	TRefCountPtr<ICookArtifact> DeleteIfCallerHasNoReference(Artifact);
	if (IsCookWorkerMode() && !Artifact->RegisterOnCookWorker())
	{
		// Artifacts need to specify if used on CookWorkers
		return;
	}

	FString ArtifactName = Artifact->GetArtifactName();
	if (ArtifactName.IsEmpty())
	{
		UE_LOGF(LogCook, Error, "RegisterArtifact called with empty GetArtifactName(), which is invalid. Ignoring the Artifact.");
		FDebug::DumpStackTraceToLog(ELogVerbosity::Display);
		return;
	}

	for (TRefCountPtr<ICookArtifact>& Existing : CookArtifacts)
	{
		if (Existing->GetArtifactName() == ArtifactName)
		{
			if (Existing != Artifact)
			{
				UE_LOGF(LogCook, Error,
					"RegisterArtifact Called with already existing ArtifactName \"%ls\". ArtifactNames must be unique. Ignoring the artifact.",
					*ArtifactName);
				FDebug::DumpStackTraceToLog(ELogVerbosity::Display);
			}
			return;
		}
	}
	CookArtifacts.Add(Artifact);
}

void FCookDirector::UnregisterArtifact(ICookArtifact* Artifact)
{
	if (!Artifact)
	{
		return;
	}
	TRefCountPtr<ICookArtifact> RefCountPtr(Artifact);
	CookArtifacts.Remove(RefCountPtr);
}

void FCookDirector::GetCulturesToCook(TArray<FString>& OutCulturesToCook) const
{
	if (CookByTheBookOptions)
	{
		OutCulturesToCook.Append(CookByTheBookOptions->AllCulturesToCook);
	}
}

EPackageWriterResult FCookDirector::CookerBeginCacheForCookedPlatformData(
	UE::PackageWriter::Private::FBeginCacheForCookedPlatformDataInfo& Info)
{
	return SavePackageBeginCacheForCookedPlatformData(Info.PackageName,
		Info.TargetPlatform, Info.SaveableObjects, Info.SaveFlags);
}

void FCookDirector::RegisterDeterminismHelper(ICookedPackageWriter* PackageWriter,
	UObject* SourceObject, const TRefCountPtr<IDeterminismHelper>& DeterminismHelper)
{
	if (!IsDeterminismDebug())
	{
		return;
	}
	FCookSavePackageContext* PackageWriterContext = nullptr;
	for (FCookSavePackageContext* Context : SavePackageContexts)
	{
		if (Context->PackageWriter == PackageWriter)
		{
			PackageWriterContext = Context;
			break;
		}
	}
	if (!PackageWriterContext || !PackageWriterContext->DeterminismManager)
	{
		return;
	}
	PackageWriterContext->DeterminismManager->RegisterDeterminismHelper(SourceObject, DeterminismHelper);
}

bool FCookDirector::IsDeterminismDebug() const
{
	return bDeterminismDebug || DiffModeHelper->IsDeterminismDebug();
}

void FCookDirector::WriteFileOnCoordinator(const UE::PackageWriter::Private::FWriteFileData& FileData,
	FMD5& AccumulatedHash, const TRefCountPtr<FPackageHashes>& PackageHashes,
	IPackageWriter::EWriteOptions WriteOptions)
{
	// This function can be called from Async threads, so we can only call cooker functions that are threadsafe;
	// many cooker functions are read/write only from scheduler thread.
	if (CookWorkerClient || Coordinator)
	{
		FString CookRoot;
		FStringView RelPath;
		const ITargetPlatform* TargetPlatform = nullptr;
		FString TargetFileNameAbsPath = FPaths::ConvertRelativePathToFull(FileData.Filename);

		{
			FPlatformManager::FReadScopeLock PlatformScopeLock(PlatformManager->ReadLockPlatforms());
			PlatformManager->EnumerateSessionPlatforms(
				[&CookRoot, &RelPath, &TargetPlatform, &TargetFileNameAbsPath, this]
				(const ITargetPlatform* IterTargetPlatform)
				{
					if (!TargetPlatform)
					{
						CookRoot = FPaths::ConvertRelativePathToFull(GetCookOutputFolder(IterTargetPlatform));
						if (FPathViews::TryMakeChildPathRelativeTo(TargetFileNameAbsPath, CookRoot, RelPath))
						{
							TargetPlatform = IterTargetPlatform;
						}
					}
				});
		}

		if (!TargetPlatform)
		{
			UE_LOGF(LogCook, Error,
				"Output file requested during cooking from CookAdditionalFilesOverride was invalid. "
				"Output files must be under the platform's cooked root output, such as %ls. "
				"File %ls is not under the cooked root for any platform being cooked. The file will be missing from the cooked output.",
				!CookRoot.IsEmpty() ? *CookRoot : TEXT("<UnknownBecauseNoSessionPlatforms>"),
				*FileData.Filename);
			return;
		}
		FString FileTransferRoot = FPaths::Combine(CookRoot, MPCookTransferRootRelPath);
		FString TempFileName = FPaths::CreateTempFilename(*FileTransferRoot);

		UE::PackageWriter::Private::FWriteFileData TempFileData = FileData;
		TempFileData.Filename = TempFileName;
		UE::PackageWriter::Private::HashAndWrite(TempFileData, AccumulatedHash, PackageHashes, WriteOptions);
		if (CookWorkerClient)
		{
			CookWorkerClient->ReportFileTransfer(TempFileName, FileData.Filename);
		}
		else
		{
			Coordinator->ReportFileTransferFromLocalWorker(TempFileName, FileData.Filename);
		}
	}
	else
	{
		UE::PackageWriter::Private::HashAndWrite(FileData, AccumulatedHash, PackageHashes, WriteOptions);
	}
}

ICookSandbox* FCookDirector::GetCookSandbox()
{
	return SandboxFile.Get();
}

void FCookDirector::DumpStats()
{
	UE_LOGF(LogCook, Display, "IntStats:");
	UE_LOGF(LogCook, Display, "  %ls=%d", TEXT("LoadPackage"), this->StatLoadedPackageCount);
	UE_LOGF(LogCook, Display, "  %ls=%d", TEXT("SavedPackage"), this->StatSavedPackageCount);

	OutputHierarchyTimers();
#if PROFILE_NETWORK
	UE_LOGF(LogCook, Display, "Network Stats \n"
		"TimeTillRequestStarted %f\n"
		"TimeTillRequestForfilled %f\n"
		"TimeTillRequestForfilledError %f\n"
		"WaitForAsyncFilesWrites %f\n",
		TimeTillRequestStarted,
		TimeTillRequestForfilled,
		TimeTillRequestForfilledError,

		WaitForAsyncFilesWrites);
#endif
}

uint32 FCookDirector::NumConnections() const
{
	int Result= 0;
	for ( int i = 0; i < NetworkFileServers.Num(); ++i )
	{
		INetworkFileServer *NetworkFileServer = NetworkFileServers[i];
		if ( NetworkFileServer )
		{
			Result += NetworkFileServer->NumConnections();
		}
	}
	return Result;
}

FString FCookDirector::GetOutputDirectoryOverride(FBeginCookContext& BeginContext) const
{
	FString OutputDirectory = OutputDirectoryOverride;
	// Output directory override.	
	if (OutputDirectory.Len() <= 0)
	{
		if ( IsCookingDLC() )
		{
			check( !IsCoordinatorCookOnTheFly() );
			OutputDirectory = FPaths::Combine(*GetBaseDirectoryForDLC(), TEXT("Saved"), TEXT("Cooked"), TEXT("[Platform]"));
		}
		else
		{
			// Full path so that the sandbox wrapper doesn't try to re-base it under Sandboxes
			OutputDirectory = FPaths::Combine(*FPaths::ProjectDir(), TEXT("Saved"), TEXT("Cooked"), TEXT("[Platform]"));
		}
		
		OutputDirectory = FPaths::ConvertRelativePathToFull(OutputDirectory);
	}
	else if (!OutputDirectory.Contains(TEXT("[Platform]"), ESearchCase::IgnoreCase, ESearchDir::FromEnd) )
	{
		// Output directory needs to contain [Platform] token to be able to cook for multiple targets.
		if ( !IsCoordinatorCookOnTheFly() )
		{
			checkf(BeginContext.TargetPlatforms.Num() == 1,
				TEXT("If OutputDirectoryOverride is provided when cooking multiple platforms, it must include [Platform] in the text, to be replaced with the name of each of the requested Platforms.") );
		}
		else
		{
			// In cook on the fly mode we always add a [Platform] subdirectory rather than requiring the command-line user to include it in their path it because we assume they 
			// don't know which platforms they are cooking for up front
			OutputDirectory = FPaths::Combine(*OutputDirectory, TEXT("[Platform]"));
		}
	}
	FPaths::NormalizeDirectoryName(OutputDirectory);

	return OutputDirectory;
}

FString FCookDirector::GetCookSettingsFileName(const ITargetPlatform* TargetPlatform,
	const FString& ArtifactName) const
{
	check(!ArtifactName.IsEmpty());
	FString LeafName = ArtifactName != TEXT("global")
		? FString::Printf(TEXT("CookedSettings_%s.txt"), *ArtifactName)
		: TEXT("CookedSettings.txt");
	return GetCookMetadataOutputFolderInternal(TargetPlatform) / LeafName;
}

FConfigFile FCookDirector::LoadCookSettings(const ITargetPlatform* TargetPlatform, const FString& ArtifactName)
{
	UE::ConfigAccessTracking::FIgnoreScope IgnoreScope;
	FConfigFile Result;
	FString CookSettingsFileName = GetCookSettingsFileName(TargetPlatform, ArtifactName);
	TUniquePtr<FArchive> Reader;
	Reader.Reset(FindOrCreateCookArtifactReader(TargetPlatform).CreateFileReader(*CookSettingsFileName));
	if (Reader)
	{
		FString CookSettingsFileContents;
		if (FFileHelper::LoadFileToString(CookSettingsFileContents, *Reader.Get()))
		{
			Result.ProcessInputFileContents(CookSettingsFileContents, CookSettingsFileName);
		}
	}
	return Result;
}

void FCookDirector::SaveCookSettings(const FConfigFile& ConfigFile, const ITargetPlatform* TargetPlatform,
	const FString& ArtifactName) const
{
	UE::ConfigAccessTracking::FIgnoreScope IgnoreScope;
	FString SettingsFileName = GetCookSettingsFileName(TargetPlatform, ArtifactName);

	if (ConfigFile.IsEmpty())
	{
		IFileManager::Get().Delete(*SettingsFileName, false /* bRequireExists */);
	}
	else
	{
		// Use ConfigFile.WriteToString instead of Write because Write applies suppressions specific to GConfig and Dirty.
		FString Text;
		// TODO: Change WriteToString to be a const function.
		const_cast<FConfigFile&>(ConfigFile).WriteToString(Text);
		FFileHelper::SaveStringToFile(Text, *SettingsFileName);
	}
}

void FCookDirector::OnRequestClusterCompleted(const FRequestCluster& RequestCluster)
{
}

void FCookDirector::ReportCookedRuntimeReferencesOnCoordinator(FPackageData& Referencer,
	const ITargetPlatform* TargetPlatform,
	TArray<TPair<FPackageData*, EInstigator>>&& RuntimeReferences)
{
	check(!IsCookWorkerMode());

	if (RequiredReachability == ERequiredReachability::TargetPlatform)
	{
		// Record the edges before queuing discovered packages; the cluster created for QueueDiscoveredPackages
		// might want to use the edges.
		TArray<FPackageData*> TargetDependencies;
		TargetDependencies.Reserve(RuntimeReferences.Num());
		for (const TPair<FPackageData*, EInstigator>& Reference : RuntimeReferences)
		{
			TargetDependencies.Add(Reference.Key);
		}
		RuntimeDependencyCache->AddEntry(&Referencer, TargetPlatform, MoveTemp(TargetDependencies));
	}

	if (!RuntimeReferences.IsEmpty())
	{
		TConstArrayView<const ITargetPlatform*> ReachablePlatforms(&TargetPlatform, 1);
		for (const TPair<FPackageData*, EInstigator>& Reference : RuntimeReferences)
		{
			// Queue as a Staged reference, because these are the runtime references SavePackage reported for the
			// referencer, which are the defining edges of the TargetStaged search.
			QueueDiscoveredPackage(*Reference.Key, FInstigator(Reference.Value, Referencer.GetPackageName()),
				FDiscoveredPlatformSet(ReachablePlatforms), EDiscoveredEdgeType::Staged);
		}
	}
}

void FCookDirector::OnOplogCommitComplete(const UE::PackageStoreWriter::FCommitEventArgs& EventArgs)
{
	// Called from the PackageWriter's asynchronous commit path, on an arbitrary thread.
	FScopeLock ScopeLock(&AsyncCommitCompleteLock);
	AsyncCommitCompleteReports.Emplace(EventArgs.PlatformName, EventArgs.PackageName);
}

void FCookDirector::PumpAsyncCommitCompletes()
{
	TArray<TPair<FName, FName>> Reports;
	{
		FScopeLock ScopeLock(&AsyncCommitCompleteLock);
		if (AsyncCommitCompleteReports.IsEmpty())
		{
			return;
		}
		Swap(Reports, AsyncCommitCompleteReports);
	}

	// Reports are only collected on the coordinator, which is also the only process with a RuntimeDependencyCache.
	// CookWorker clients respond to the AsyncCommit complete by unlocking the sending of their PackageSaved message
	// rather than storing a report for PumpAsyncCommitCompletes.
	check(RuntimeDependencyCache);
	for (const TPair<FName, FName>& Report : Reports)
	{
		const FPlatformData* PlatformData = PlatformManager->GetPlatformDataByName(Report.Key);
		FPackageData* PackageData = PackageDatas->FindPackageDataByPackageName(Report.Value);
		if (!PackageData || !PlatformData)
		{
			UE_CLOGF(!PackageData, LogCook, Error,
				"OnOplogCommitComplete received an event for unrecognized PackageData '%ls'",
				*Report.Value.ToString());
			UE_CLOGF(!PlatformData, LogCook, Error,
				"OnOplogCommitComplete received an event for unrecognized TargetPlatform '%ls'",
				*Report.Key.ToString());
			continue;
		}
		RuntimeDependencyCache->OnEntryCommittedToOplog(PackageData, PlatformData->TargetPlatform);
	}
}

FAsyncIODelete& FCookDirector::GetAsyncIODelete()
{
	if (AsyncIODelete)
	{
		return *AsyncIODelete;
	}

	FString SharedDeleteRoot = GetSandboxDirectory(TEXT("_Del"));
	FPaths::NormalizeDirectoryName(SharedDeleteRoot);
	AsyncIODelete = MakeUnique<FAsyncIODelete>(SharedDeleteRoot);
	return *AsyncIODelete;
}

void FCookDirector::PopulateCookedPackages(TArrayView<const ITargetPlatform* const> TargetPlatforms)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCookDirector::PopulateCookedPackages);
	checkf(!IsCookWorkerMode(), TEXT("Calling PopulateCookedPackages should be impossible in a CookWorker."));

	COOK_STAT(DetailedCookStats::NumPackagesIncrementallySkipped = 0);
	COOK_STAT(DetailedCookStats::NumPackagesIncrementallyModifiedByClass.Empty());
	for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
	{
		FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
		FAssetRegistryGenerator& PlatformAssetRegistry = *(PlatformData->RegistryGenerator);
		FCookSavePackageContext& CookSavePackageContext = FindOrCreateSaveContext(TargetPlatform);
		ICookedPackageWriter& PackageWriter = *CookSavePackageContext.PackageWriter;
		UE_LOGF(LogCook, Display, "Populating cooked package(s) from %ls package store on platform '%ls'",
			*CookSavePackageContext.WriterDebugName, *TargetPlatform->PlatformName());

		TUniquePtr<FAssetRegistryState> PreviousAssetRegistry(GlobalArtifact->DetachAssetRegistry(TargetPlatform));
		if (!PreviousAssetRegistry)
		{
			UE_LOGF(LogCook, Error, "Could not load PreviousAssetRegistry, which is unexpected when cooking incrementally. Abandoning incremental cook and executing a full cook.");
			continue;
		}
		int32 NumPreviousPackages;
		PackageWriter.PopulateOplog(*PreviousAssetRegistry, NumPreviousPackages);
		if (NumPreviousPackages == 0)
		{
			UE_LOGF(LogCook, Display, "Found %d cooked package(s) in package store.", NumPreviousPackages);
			continue;
		}

		// Out-of-datedness of the previous packages is tested by FRequestCluster using the TargetDomainKey (which
		// is built from dependencies), so we do not need to test it here.
		TMap<FName, FAssetRegistryGenerator::FGeneratorPackageInfo> PreviousGeneratorPackages;
		int32 NumNeverCookPlaceHolderPackages;
		PlatformAssetRegistry.ReportGeneratorPackages(*PreviousAssetRegistry, PreviousGeneratorPackages,
			NumNeverCookPlaceHolderPackages);

		// Do not show NeverCookPlaceholder packages in the package counts
		NumPreviousPackages -= NumNeverCookPlaceHolderPackages;
		NumPreviousPackages = FMath::Max(0, NumPreviousPackages);
		UE_LOGF(LogCook, Display, "Found %d cooked package(s) in package store.", NumPreviousPackages);

		for (TPair<FName, FAssetRegistryGenerator::FGeneratorPackageInfo> Pair : PreviousGeneratorPackages)
		{
			FPackageData* Generator = PackageDatas->TryAddPackageDataByPackageName(Pair.Key);
			if (!Generator)
			{
				UE_LOGF(LogCook, Display,
					"Previous cook results returned a record for generator package %ls, but that package can no longer be found; its generated packages will not be removed from cook results. Run a full cook to remove them.",
					*Pair.Key.ToString());
				continue;
			}
			TRefCountPtr<FGenerationHelper> GenerationHelper = Generator->CreateUninitializedGenerationHelper();
			GenerationHelper->SetPreviousGeneratedPackages(TargetPlatform, MoveTemp(Pair.Value.Generated));
		}

		PlatformAssetRegistry.SetPreviousAssetRegistry(MoveTemp(PreviousAssetRegistry));
	}
}

} // namespace UE::Cook

const FString ExtractPackageNameFromObjectPath( const FString ObjectPath )
{
	// get the path 
	int32 Beginning = ObjectPath.Find(TEXT("'"), ESearchCase::CaseSensitive);
	if ( Beginning == INDEX_NONE )
	{
		return ObjectPath;
	}
	int32 End = ObjectPath.Find(TEXT("."), ESearchCase::CaseSensitive, ESearchDir::FromStart, Beginning + 1);
	if (End == INDEX_NONE )
	{
		End = ObjectPath.Find(TEXT("'"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Beginning + 1);
	}
	if ( End == INDEX_NONE )
	{
		// one more use case is that the path is "Class'Path" example "OrionBoostItemDefinition'/Game/Misc/Boosts/XP_1Win" dunno why but this is actually dumb
		if ( ObjectPath[Beginning+1] == '/' )
		{
			return ObjectPath.Mid(Beginning+1);
		}
		return ObjectPath;
	}
	return ObjectPath.Mid(Beginning + 1, End - Beginning - 1);
}

#if ASSET_REGISTRY_STATE_DUMPING_ENABLED
void DumpAssetRegistryForCooker(IAssetRegistry* AssetRegistry)
{
	FString DumpDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() + TEXT("Reports/AssetRegistryStatePages"));
	// CookWorkers inherit -DumpAssetRegistry from the CookCoordinator; without a per-process directory each of them would
	// delete and rewrite the CookCoordinator's dump.
	const int32 MultiprocessId = UE::GetMultiprocessId();
	if (MultiprocessId != 0)
	{
		DumpDir += FString::Printf(TEXT("_Worker%d"), MultiprocessId);
	}
	IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
	FAsyncIODelete DeleteReportDir(DumpDir + TEXT("_Del"));
	DeleteReportDir.DeleteDirectory(DumpDir);
	PlatformFile.CreateDirectoryTree(*DumpDir);
	TArray<FString> Pages;
	TArray<FString> Arguments({ TEXT("ObjectPath"),TEXT("PackageName"),TEXT("Path"),TEXT("Class"),
		TEXT("DependencyDetails"), TEXT("PackageData"), TEXT("LegacyDependencies"), TEXT("AssetTags") });
	AssetRegistry->DumpState(Arguments, Pages, 10000 /* LinesPerPage */);
	int PageIndex = 0;
	TStringBuilder<256> FileName;
	for (FString& PageText : Pages)
	{
		FileName.Reset();
		FileName.Appendf(TEXT("%s_%05d.txt"), *(DumpDir / TEXT("Page")), PageIndex++);
		PageText.ToLowerInline();
		FFileHelper::SaveStringToFile(PageText, *FileName);
	}
}
#endif


namespace UE::Cook
{

void FCookDirector::BlockOnAssetRegistry(TConstArrayView<FString> CommandlinePackages)
{
	if (!bFirstCookInThisProcess)
	{
		return;
	}
	TRACE_CPUPROFILER_EVENT_SCOPE(FCookDirector::BlockOnAssetRegistry);
	COOK_STAT(FScopedDurationTimer TickTimer(DetailedCookStats::BlockOnAssetRegistryTimeSec));

	bool bAssetGatherCompleted = true;
	UE_LOGF(LogCook, Display, "Waiting for Asset Registry");
	// Blocking on the AssetRegistry has to be done on the game thread since some AssetManager functions require it
	check(IsInGameThread());
	if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::SkipHardReferences) &&
		!CommandlinePackages.IsEmpty() &&
		bCookFastStartup)
	{
		TArray<FString> PackageNames;
		for (const FString& FileNameOrPackageName : CommandlinePackages)
		{
			FString PackageName;
			if (FPackageName::TryConvertFilenameToLongPackageName(FileNameOrPackageName, PackageName))
			{
				PackageNames.Add(MoveTemp(PackageName));
			}
		}
		AssetRegistry->ScanFilesSynchronous(PackageNames);
		bAssetGatherCompleted = false;
	}
	else if (ShouldPopulateFullAssetRegistry())
	{
		// Trigger or wait for completion the primary AssetRegistry scan.
		// Additionally scan any cook-specific paths from ini
		TArray<FString> ScanPaths;
		GConfig->GetArray(TEXT("AssetRegistry"), TEXT("PathsToScanForCook"), ScanPaths, GEngineIni);
		AssetRegistry->ScanPathsSynchronous(ScanPaths);
		if (AssetRegistry->IsSearchAsync() && AssetRegistry->IsSearchAllAssets())
		{
			AssetRegistry->WaitForCompletion();
		}
		else
		{
			AssetRegistry->SearchAllAssets(true /* bSynchronousSearch */);
		}
	}
	else if (IsCookingDLC())
	{
		TArray<FString> ScanPaths;
		ScanPaths.Add(FString::Printf(TEXT("/%s/"), *CookByTheBookOptions->DlcName));
		AssetRegistry->ScanPathsSynchronous(ScanPaths);
		AssetRegistry->WaitForCompletion();
	}
	FPackageDatas::OnAssetRegistryGenerated(*AssetRegistry);

#if ASSET_REGISTRY_STATE_DUMPING_ENABLED
	if (FParse::Param(FCommandLine::Get(), TEXT("DumpAssetRegistry")))
	{
		DumpAssetRegistryForCooker(AssetRegistry);
	}
#endif

	if (bAssetGatherCompleted)
	{
		AssetRegistry->ClearGathererCache();
	}
#if ENABLE_LOW_LEVEL_MEM_TRACKER
	FLowLevelMemTracker::Get().UpdateStatsPerFrame();
#endif
}

void FCookDirector::RefreshPlatformAssetRegistries(const TArrayView<const ITargetPlatform* const>& TargetPlatforms)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FCookDirector::RefreshPlatformAssetRegistries);

	for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
	{
		FName PlatformName = FName(*TargetPlatform->PlatformName());

		FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
		IAssetRegistryReporter* RegistryReporter = PlatformData->RegistryReporter.Get();
		if (!RegistryReporter)
		{
			if (!IsCookWorkerMode())
			{
				PlatformData->RegistryGenerator = MakeUnique<FAssetRegistryGenerator>(Host.GetAssetRegistryGeneratorHost(), TargetPlatform);
				PlatformData->RegistryReporter = MakeUnique<FAssetRegistryReporterLocal>(*PlatformData->RegistryGenerator);
				PlatformData->RegistryGenerator->Initialize();
			}
			else
			{
				PlatformData->RegistryReporter = MakeUnique<FAssetRegistryReporterRemote>(*CookWorkerClient, TargetPlatform);
			}
			RegistryReporter = PlatformData->RegistryReporter.Get();
		}
	}
}

void FCookDirector::BlockOnStartupPackages()
{
	// This function must be called after BlockOnAssetRegistry, because systems that subscribe to the AssetRegistry's
	// OnFilesLoaded can load further packages.
	FlushAsyncLoading();

	// CookWorker and CookByTheBook InitializeTracking after BlockOnAssetRegistry and FlushAsyncLoading to get the
	// exact list of StartupPackages. Tracking persists across cooks in the same process, so only the first cook
	// initializes it.
	check(IsCookByTheBookMode() || IsCookWorkerMode());
	if (bFirstCookInThisProcess)
	{
		TSet<FName> StartupPackages;
		PackageTracker->InitializeTracking(StartupPackages);
		NumPackagesHistory.Initialize(PackageTracker->NumLoadedPackages());
		CookByTheBookOptions->StartupPackages = MoveTemp(StartupPackages);
	}
}

void FCookDirector::GenerateLongPackageNames(TArray<FName>& FilesInPath, TMap<FName, FInstigator>& Instigators)
{
	TSet<FName> FilesInPathSet;
	TArray<FName> FilesInPathReverse;
	TMap<FName, FInstigator> NewInstigators;
	FilesInPathSet.Reserve(FilesInPath.Num());
	FilesInPathReverse.Reserve(FilesInPath.Num());
	NewInstigators.Reserve(Instigators.Num());

	for (int32 FileIndex = 0; FileIndex < FilesInPath.Num(); FileIndex++)
	{
		const FName& FileInPathFName = FilesInPath[FilesInPath.Num() - FileIndex - 1];
		const FString& FileInPath = FileInPathFName.ToString();
		FInstigator& Instigator = Instigators.FindChecked(FileInPathFName);
		if (FPackageName::IsValidLongPackageName(FileInPath))
		{
			bool bIsAlreadyAdded;
			FilesInPathSet.Add(FileInPathFName, &bIsAlreadyAdded);
			if (!bIsAlreadyAdded)
			{
				FilesInPathReverse.Add(FileInPathFName);
				NewInstigators.Add(FileInPathFName, MoveTemp(Instigator));
			}
			else
			{
				// Iterating in reverse: a duplicate here was requested earlier, and the first request's instigator wins
				NewInstigators[FileInPathFName] = MoveTemp(Instigator);
			}
		}
		else
		{
			FString LongPackageName;
			FPackageName::EErrorCode FailureReason;
			bool bFound = FPackageName::TryConvertToMountedPath(FileInPath, nullptr /* LocalPath */, &LongPackageName,
				nullptr /* ObjectName */, nullptr /* SubObjectName */, nullptr /* Extension */,
				nullptr /* FlexNameType */, &FailureReason);
			if (!bFound && FPackageName::IsShortPackageName(FileInPath))
			{
				TArray<FName> LongPackageNames;
				AssetRegistry->GetPackagesByName(FileInPath, LongPackageNames);
				if (LongPackageNames.Num() == 1)
				{
					bFound = true;
					LongPackageName = LongPackageNames[0].ToString();
				}
			}

			if (bFound)
			{
				const FName LongPackageFName(*LongPackageName);
				bool bIsAlreadyAdded;
				FilesInPathSet.Add(LongPackageFName, &bIsAlreadyAdded);
				if (!bIsAlreadyAdded)
				{
					FilesInPathReverse.Add(LongPackageFName);
					NewInstigators.Add(LongPackageFName, MoveTemp(Instigator));
				}
				else
				{
					NewInstigators[LongPackageFName] = MoveTemp(Instigator);
				}
			}
			else
			{
				LogCookerMessage(FString::Printf(TEXT("Unable to generate long package name, %s. %s"), *FileInPath,
					*FPackageName::FormatErrorAsString(FileInPath, FailureReason)), EMessageSeverity::Warning);
			}
		}
	}
	FilesInPath.Empty(FilesInPathReverse.Num());
	FilesInPath.Append(FilesInPathReverse);
	Swap(Instigators, NewInstigators);
}

void FCookDirector::AddFlexPathToCook(TArray<FName>& InOutFilesToCook,
	TMap<FName, FInstigator>& InOutInstigators,
	const FString& InFlexPath, const FInstigator& Instigator) const
{
	FString FlexPath(InFlexPath);
	// Convert \ to / so that IsShortPackageName works.
	// We can still interpret the path as a filepath even with \ converted to /
	FlexPath.ReplaceCharInline('\\', '/');
	if (FPackageName::IsShortPackageName(FlexPath))
	{
		TArray<FName> LongPackageNames;
		AssetRegistry->GetPackagesByName(FlexPath, LongPackageNames);
		if (LongPackageNames.IsEmpty())
		{
			LogCookerMessage(FString::Printf(TEXT("Unable to find package for path `%s`."), *InFlexPath),
				EMessageSeverity::Warning);
		}
		else if (LongPackageNames.Num() > 1)
		{
			constexpr int32 MaxMessageLen = 256;
			TStringBuilder<256> Message;
			Message.Appendf(
				TEXT("Multiple packages found for path `%s`; it will not be added. Specify the full LongPackageName. Packages found:"),
				*InFlexPath);
			for (FName LongPackageName : LongPackageNames)
			{
				Message << TEXT("\n\t");
				if (Message.Len() >= MaxMessageLen)
				{
					Message << TEXT("...");
					break;
				}
				else
				{
					Message << LongPackageName;
				}
			}
			LogCookerMessage(FString(*Message), EMessageSeverity::Warning);
		}
		else
		{
			AddFileToCook(InOutFilesToCook, InOutInstigators, LongPackageNames[0].ToString(), Instigator);
		}
	}
	else
	{
		FString PackageName;
		if (!FPackageName::TryConvertFilenameToLongPackageName(FlexPath, PackageName))
		{
			LogCookerMessage(FString::Printf(TEXT("Unable to find package for path `%s`."), *InFlexPath),
				EMessageSeverity::Warning);
			return;
		}
		AddFileToCook(InOutFilesToCook, InOutInstigators, PackageName, Instigator);
	}
}

void FCookDirector::AddFileToCook( TArray<FName>& InOutFilesToCook,
	TMap<FName, FInstigator>& InOutInstigators,
	const FString &InFilename, const FInstigator& Instigator) const
{ 
	if (!FPackageName::IsScriptPackage(InFilename) && !FPackageName::IsMemoryPackage(InFilename))
	{
		FName InFilenameName = FName(*InFilename);
		if (InFilenameName.IsNone())
		{
			return;
		}

		FInstigator& ExistingInstigator = InOutInstigators.FindOrAdd(InFilenameName);
		if (ExistingInstigator.Category == EInstigator::InvalidCategory)
		{
			InOutFilesToCook.Add(InFilenameName);
			ExistingInstigator = Instigator;
		}
	}
}

void FCookDirector::RegisterValidationCookArtifact()
{
	if (ValidationArtifact)
	{
		UnregisterArtifact(ValidationArtifact);
		ValidationArtifact = nullptr;
	}

	check(!ValidationArtifact);
	ValidationArtifact = new FValidationCookArtifact(*this);
	TRefCountPtr<ICookArtifact> RefCounter(ValidationArtifact);
	RegisterArtifact(ValidationArtifact);
	// We keep a raw pointer and rely on RegisterArtifact holding the reference.
	check(RefCounter.GetRefCount() > 1);
}

} // namespace UE::Cook

const TCHAR* GCookRequestUsageMessage = TEXT(
	"By default, the cooker does not cook any packages. Packages must be requested by one of the following methods.\n"
	"All transitive dependencies of a requested package are also cooked. Packages can be specified by LocalFilename/Filepath\n"
	"or by LongPackagename/LongPackagePath.\n"
	"	RecommendedMethod:\n"
	"		Use the AssetManager's default behavior of PrimaryAssetTypesToScan rules\n"
	"			Engine.ini:[/Script/Engine.AssetManagerSettings]:+PrimaryAssetTypesToScan\n"
	"	Commandline:\n"
	"		-package=<PackageName>\n"
	"			Request the given package.\n"
	"		-cookdir=<PackagePath>\n"
	"			Request all packages in the given directory.\n"
	"		-mapinisection=<SectionNameInEditorIni>	\n"
	"			Specify an ini section of packages to cook, in the style of AlwaysCookMaps.\n"
	"		-EDLCookFilters=<EDLObjectPath1>+<EDLObjectPath2>+... \n"
	"			Specify EDL object paths to cook exclusively, skipping all other EDLs used by the base map and the base map itself.\n"
	"	Ini:\n"
	"		Editor.ini\n"
	"			[AlwaysCookMaps]\n"
	"				+Map=<PackageName>\n"
	"					; Request the package on every cook. Repeatable.\n"
	"			[AllMaps]\n"
	"				+Map=<PackageName>\n"
	"					; Request the package on default cooks. Not used if commandline, AlwaysCookMaps, or MapsToCook are present.\n"
	"		Game.ini\n"
	"			[/Script/UnrealEd.ProjectPackagingSettings]\n"
	"				+MapsToCook=(FilePath=\"<PackageName>\")\n"
	"					; Request the package in default cooks. Repeatable.\n"
	"					; Not used if commandline packages or AlwaysCookMaps are present.\n"
	"				DirectoriesToAlwaysCook=(Path=\"<PackagePath>\")\n"
	"					; Request the array of packages in every cook. Repeatable.\n"
	"				bCookAll=true\n"
	"					; \n"
	"		Engine.ini\n"
	"			[/Script/EngineSettings.GameMapsSettings]\n"
	"				GameDefaultMap=<PackageName>\n"
	"				; And other default types; see GameMapsSettings.\n"
	"			[/Script/Engine.WorldPartitionSettings]\n"
	"				; Specify EDL object paths to cook exclusively, skipping all other EDLs used by the base map and the base map itself.\n"
	"				+EDLCookFilters=<EDLObjectPath>\n"
	"	C++API\n"
	"		FAssetManager::ModifyCook\n"
	"			// Subclass FAssetManager (Engine.ini:[/Script/Engine.Engine]:AssetManagerClassName) and override this hook.\n"
	"           // The default AssetManager behavior cooks all packages specified by PrimaryAssetTypesToScan rules from ini.\n"
	"		FGameDelegates::Get().GetModifyCookDelegate()\n"
	"			// Subscribe to this delegate during your module startup. (Will be deprecated in the future, use UE::Cook::FDelegates::ModifyCook instead).\n"
	"       UE::Cook::FDelegates::ModifyCook\n"
	"           // Subscribe to this delegate during your module startup.\n"
	"		ITargetPlatform::GetExtraPackagesToCook\n"
	"			// Override this hook on a given TargetPlatform.\n"
);

namespace UE::Cook
{

/**
 * Return an AddToCook rule for each package in PackagesToCook and a NeverCook rule for each package in
 * PackagesToNeverCook. A package that is in both lists gets the NeverCook rule.
 */
static TMap<FName, FPackageCookRule> MakePackageCookRuleMap(TConstArrayView<FName> PackagesToCook,
	TConstArrayView<FName> PackagesToNeverCook)
{
	TMap<FName, FPackageCookRule> CookRules;
	CookRules.Reserve(PackagesToCook.Num() + PackagesToNeverCook.Num());
	for (FName PackageName : PackagesToCook)
	{
		FPackageCookRule& Rule = CookRules.FindOrAdd(PackageName);
		Rule.PackageName = PackageName;
		Rule.CookRule = EPackageCookRule::AddToCook;
	}
	for (FName PackageName : PackagesToNeverCook)
	{
		FPackageCookRule& Rule = CookRules.FindOrAdd(PackageName);
		Rule.PackageName = PackageName;
		Rule.CookRule = EPackageCookRule::NeverCook;
	}
	return CookRules;
}

/** Set the lists to the names of the packages that have an AddToCook rule and a NeverCook rule in CookRules. */
static void GetPackagesFromCookRuleMap(const TMap<FName, FPackageCookRule>& CookRules, TArray<FName>& OutPackagesToCook,
	TArray<FName>& OutPackagesToNeverCook)
{
	OutPackagesToCook.Reset();
	OutPackagesToNeverCook.Reset();
	for (const TPair<FName, FPackageCookRule>& Pair : CookRules)
	{
		if (Pair.Key.IsNone())
		{
			continue;
		}
		if (Pair.Value.CookRule == EPackageCookRule::AddToCook)
		{
			OutPackagesToCook.Add(Pair.Key);
		}
		else if (Pair.Value.CookRule == EPackageCookRule::NeverCook)
		{
			OutPackagesToNeverCook.Add(Pair.Key);
		}
	}
}

void FCookDirector::CollectFilesToCook(TArray<FName>& FilesInPath, TMap<FName, FInstigator>& Instigators,
	const TArray<FString>& CookMaps, const TArray<FString>& InCookDirectories,
	const TArray<FString> &IniMapSections, ECookByTheBookOptions FilesToCookFlags, const TArrayView<const ITargetPlatform* const>& TargetPlatforms,
	const TMap<FName, TArray<FName>>& GameDefaultObjects)
{
	UE_SCOPED_HIERARCHICAL_COOKTIMER(CollectFilesToCook);

	if (FParse::Param(FCommandLine::Get(), TEXT("helpcookusage")))
	{
		UE::String::ParseLines(GCookRequestUsageMessage, [](FStringView Line)
			{
				UE_LOGF(LogCook, Warning, "%.*ls", Line.Len(), Line.GetData());
			});
	}
	UProjectPackagingSettings* PackagingSettings = Cast<UProjectPackagingSettings>(UProjectPackagingSettings::StaticClass()->GetDefaultObject());

	bool bCookAll = (!!(FilesToCookFlags & ECookByTheBookOptions::CookAll)) || PackagingSettings->bCookAll;
	bool bMapsOnly = (!!(FilesToCookFlags & ECookByTheBookOptions::MapsOnly)) || PackagingSettings->bCookMapsOnly;
	bool bNoDev = !!(FilesToCookFlags & ECookByTheBookOptions::NoDevContent);

	int32 PreviousFilesInPathNum = FilesInPath.Num();
	int32 NumFilesAddedByCommandLineOrGameCallback = 0;

	struct FNameWithInstigator
	{
		FInstigator Instigator;
		FName Name;
	};
	TArray<FNameWithInstigator> CookDirectories;
	for (const FString& InCookDirectory : InCookDirectories)
	{
		FName InCookDirectoryName(*InCookDirectory);
		CookDirectories.Add(FNameWithInstigator{
			FInstigator(EInstigator::CommandLineDirectory, InCookDirectoryName), InCookDirectoryName });
	}
	
	if (!IsCookingDLC() && 
		!(FilesToCookFlags & ECookByTheBookOptions::NoAlwaysCookMaps))
	{

		{
			TArray<FString> MapList;
			// Add the default map section
			Host.LoadMapListFromIni(TEXT("AlwaysCookMaps"), MapList);

			for (int32 MapIdx = 0; MapIdx < MapList.Num(); MapIdx++)
			{
				UE_LOGF(LogCook, Verbose, "Maplist contains %ls ", *MapList[MapIdx]);
				AddFileToCook(FilesInPath, Instigators, MapList[MapIdx], EInstigator::AlwaysCookMap);
			}
		}


		bool bFoundMapsToCook = CookMaps.Num() > 0;

		{
			TArray<FString> MapList;
			for (const FString& IniMapSection : IniMapSections)
			{
				UE_LOGF(LogCook, Verbose, "Loading map ini section %ls", *IniMapSection);
				MapList.Reset();
				Host.LoadMapListFromIni(*IniMapSection, MapList);
				FName MapSectionName(*IniMapSection);
				for (const FString& MapName : MapList)
				{
					UE_LOGF(LogCook, Verbose, "Maplist contains %ls", *MapName);
					AddFileToCook(FilesInPath, Instigators, MapName,
						FInstigator(EInstigator::IniMapSection, MapSectionName));
					bFoundMapsToCook = true;
				}
			}
		}

		// If we didn't find any maps look in the project settings for maps
		if (bFoundMapsToCook == false)
		{
			for (const FFilePath& MapToCook : PackagingSettings->MapsToCook)
			{
				UE_LOGF(LogCook, Verbose, "Maps to cook list contains %ls", *MapToCook.FilePath);
				AddFileToCook(FilesInPath, Instigators, MapToCook.FilePath, EInstigator::PackagingSettingsMapToCook);
				bFoundMapsToCook = true;
			}
		}

		// If we didn't find any maps, cook the AllMaps section
		if (bFoundMapsToCook == false)
		{
			UE_LOGF(LogCook, Verbose, "Loading default map ini section AllMaps");
			TArray<FString> AllMapsSection;
			Host.LoadMapListFromIni(TEXT("AllMaps"), AllMapsSection);
			for (const FString& MapName : AllMapsSection)
			{
				UE_LOGF(LogCook, Verbose, "Maplist contains %ls", *MapName);
				AddFileToCook(FilesInPath, Instigators, MapName, EInstigator::IniAllMaps);
			}
		}

		// Also append any cookdirs from the project ini files; these dirs are relative to the game content directory or start with a / root
		{
			for (const FDirectoryPath& DirToCook : PackagingSettings->DirectoriesToAlwaysCook)
			{
				FString LocalPath;
				if (FPackageName::TryConvertGameRelativePackagePathToLocalPath(DirToCook.Path, LocalPath))
				{
					UE_LOGF(LogCook, Verbose, "Loading directory to always cook %ls", *DirToCook.Path);
					FName LocalPathFName(*LocalPath);
					CookDirectories.Add(FNameWithInstigator{ FInstigator(EInstigator::DirectoryToAlwaysCook, LocalPathFName), LocalPathFName });
				}
				else
				{
					UE_LOGF(LogCook, Warning, "'ProjectSettings -> Directories to never cook -> Directories to always cook' has invalid element '%ls'", *DirToCook.Path);
				}
			}
		}
	}

	TSet<FName> ScratchNewFiles;
	TArray<FName> ScratchRemoveFiles;
	auto UpdateInstigators = [&FilesInPath, &Instigators, &ScratchNewFiles, &ScratchRemoveFiles]
	(const FInstigator& InInstigator, int32* NumFilesCounter)
	{
		ScratchNewFiles.Reset();
		ScratchNewFiles.Reserve(FilesInPath.Num());
		for (FName FileInPath : FilesInPath)
		{
			ScratchNewFiles.Add(FileInPath);
			FInstigator& Existing = Instigators.FindOrAdd(FileInPath);
			if (Existing.Category == EInstigator::InvalidCategory)
			{
				Existing = InInstigator;
				if (NumFilesCounter)
				{
					++(*NumFilesCounter);
				}
			}
		}
		ScratchRemoveFiles.Reset();
		for (const TPair<FName, FInstigator>& Pair : Instigators)
		{
			if (!ScratchNewFiles.Contains(Pair.Key))
			{
				ScratchRemoveFiles.Add(Pair.Key);
			}
		}
		for (FName RemoveFile : ScratchRemoveFiles)
		{
			Instigators.Remove(RemoveFile);
		}
	};

	for (const FString& CurrEntry : CookMaps)
	{
		AddFlexPathToCook(FilesInPath, Instigators, CurrEntry, EInstigator::CommandLinePackage);
	}

	if (!(FilesToCookFlags & ECookByTheBookOptions::SkipSoftReferences)
		&& !(FilesToCookFlags & ECookByTheBookOptions::NoGameAlwaysCookPackages))
	{
		for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
		{
			TargetPlatform->GetExtraPackagesToCook(FilesInPath);
		}
		UpdateInstigators(EInstigator::TargetPlatformExtraPackagesToCook, nullptr);
	}

	if (!(FilesToCookFlags & ECookByTheBookOptions::SkipSoftReferences))
	{
		const FString ExternalMountPointName(TEXT("/Game/"));
		for (const FNameWithInstigator& CurrEntry : CookDirectories)
		{
			TArray<FString> Files;
			FString DirectoryName = CurrEntry.Name.ToString();
			IFileManager::Get().FindFilesRecursive(Files, *DirectoryName, *(FString(TEXT("*")) + FPackageName::GetAssetPackageExtension()), true, false);
			for (int32 Index = 0; Index < Files.Num(); Index++)
			{
				FString StdFile = Files[Index];
				FPaths::MakeStandardFilename(StdFile);
				AddFileToCook(FilesInPath, Instigators, StdFile, CurrEntry.Instigator);

				// this asset may not be in our currently mounted content directories, so try to mount a new one now
				FString LongPackageName;
				if (!FPackageName::IsValidLongPackageName(StdFile) && !FPackageName::TryConvertFilenameToLongPackageName(StdFile, LongPackageName))
				{
					FPackageName::RegisterMountPoint(ExternalMountPointName, DirectoryName);
				}
			}
		}
	}

	NumFilesAddedByCommandLineOrGameCallback += FilesInPath.Num() - PreviousFilesInPathNum;
	PreviousFilesInPathNum = FilesInPath.Num();

	if (!(FilesToCookFlags & ECookByTheBookOptions::NoDefaultMaps))
	{
		for (const auto& GameDefaultSet : GameDefaultObjects)
		{
			if (GameDefaultSet.Key == FName(TEXT("ServerDefaultMap")) && !IsCookFlagSet(ECookInitializationFlags::IncludeServerMaps))
			{
				continue;
			}

			for (FName PackagePath : GameDefaultSet.Value)
			{
				TArray<FAssetData> Assets;
				if (!AssetRegistry->GetAssetsByPackageName(PackagePath, Assets))
				{
					const FText ErrorMessage = FText::Format(LOCTEXT("GameMapSettingsMissing",
						"{0} contains a path to a missing asset '{1}'. "
						"The intended asset will fail to load in a packaged build. "
						"Select the intended asset again in Project Settings to fix this issue."),
						FText::FromName(GameDefaultSet.Key), FText::FromName(PackagePath));
					LogCookerMessage(ErrorMessage.ToString(), EMessageSeverity::Error);
				}
				else
				{
					TArray<const FAssetData*, TInlineAllocator<1>> AssetPtrs;
					AssetPtrs.Reserve(Assets.Num());
					for (const FAssetData& AssetData : Assets)
					{
						AssetPtrs.Add(&AssetData);
					}
					const FAssetData* PrimaryAssetData = UE::AssetRegistry::GetMostImportantAsset(AssetPtrs);
					if (PrimaryAssetData && PrimaryAssetData->IsRedirector())
					{
						const FText ErrorMessage = FText::Format(LOCTEXT("GameMapSettingsRedirectorDetected",
							"{0} contains a redirected reference '{1}'. "
							"The intended asset will fail to load in a packaged build. "
							"Select the intended asset again in Project Settings to fix this issue."),
							FText::FromName(GameDefaultSet.Key), FText::FromName(PackagePath));
						LogCookerMessage(ErrorMessage.ToString(), EMessageSeverity::Error);
					}
				}

				AddFileToCook(FilesInPath, Instigators, PackagePath.ToString(),
					FInstigator(EInstigator::GameDefaultObject, GameDefaultSet.Key));
			}
		}
	}

	if (!(FilesToCookFlags & ECookByTheBookOptions::NoInputPackages))
	{
		TArray<FString> InputPackages;
		Host.GetInputPackages(InputPackages);
		for (const FString& InputPackage : InputPackages)
		{
			AddFileToCook(FilesInPath, Instigators, InputPackage, EInstigator::InputSettingsIni);
		}
	}

	// Preserve legacy behavior: the legacy definition of "packages added by commandline or game callback" - to decide
	// whether we need to apply bCookAll below - does not include GameDefaultObjects or InputPackages.
	// So update PreviousFilesInPathNum without adding the delta to NumFilesAddedByCommandLineOrGameCallback.
	PreviousFilesInPathNum = FilesInPath.Num();

	// Call the ModifyCook delegates (almost) last, after adding all other sources of packages, so that they can see
	// and modify the complete list of what the ProjectPackagingSettings and CommandLine specified should be cooked.
	// The one exception is the legacy bCookAll behaivor, which needs to take into account whether the delegates
	// added anything to be cooked.
	if (!(FilesToCookFlags & ECookByTheBookOptions::NoGameAlwaysCookPackages))
	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER_AND_DURATION(CookModificationDelegate, DetailedCookStats::GameCookModificationDelegateTimeSec);

		TArray<FName> PackagesToNeverCook;

		// allow the AssetManager to fill out the asset registry, as well as get a list of objects to always cook
		TMap<FName, FPackageCookRule> AssetManagerCookRules = MakePackageCookRuleMap(FilesInPath, PackagesToNeverCook);
		Host.ModifyCook(*this, AssetManagerCookRules);
		GetPackagesFromCookRuleMap(AssetManagerCookRules, FilesInPath, PackagesToNeverCook);
		UpdateInstigators(EInstigator::AssetManagerModifyCook, &NumFilesAddedByCommandLineOrGameCallback);

		// allow game or plugins to fill out the asset registry, as well as get a list of objects to always cook
		if (Host.BroadcastModifyCookDelegate(TargetPlatforms, FilesInPath, PackagesToNeverCook))
		{
			UpdateInstigators(EInstigator::ModifyCookDelegate, &NumFilesAddedByCommandLineOrGameCallback);
		}

		FCookInfoModifyCookDelegate& CookInfoModifyCook = FDelegates::ModifyCook;
		TArray<FPackageCookRule> CookRules;
		if (CookInfoModifyCook.IsBound())
		{
			CookInfoModifyCook.Broadcast(*this, CookRules);
			for (FPackageCookRule& CookRule : CookRules)
			{
				if (CookRule.PackageName.IsNone())
				{
					continue;
				}
				switch (CookRule.CookRule)
				{
				case EPackageCookRule::None:
					break;
				case EPackageCookRule::AddToCook:
				{
					FInstigator& Existing = Instigators.FindOrAdd(CookRule.PackageName);
					if (Existing.Category == EInstigator::InvalidCategory)
					{
						Existing = FInstigator(EInstigator::ModifyCookDelegate, CookRule.InstigatorName);
					}
					FilesInPath.Add(CookRule.PackageName);
					++NumFilesAddedByCommandLineOrGameCallback;
					break;
				}
				case EPackageCookRule::NeverCook:
					PackagesToNeverCook.Add(CookRule.PackageName);
					break;
				// case EPackageCookRule::IgnoreStartupPackage:
				// To implement IgnoreStartupPackage, we will need to pass in StartupPackages, and
				// delay the calculation of ProcessSoftObjectPathPackageList.
				default:
					checkNoEntry();
					break;
				}
			}
			UpdateInstigators(EInstigator::ModifyCookDelegate, nullptr);
		}

		for (FName NeverCookPackage : PackagesToNeverCook)
		{
			FName PackageName;
			if (PackageDatas->TryGetNamesByFlexName(NeverCookPackage, &PackageName, nullptr, true /* bRequireExists */))
			{
				PackageTracker->NeverCookPackageList.Add(PackageName);
			}
		}
	}

	if (IsCookingDLC())
	{
		TArray<FName> PackagesToNeverCook;
		TMap<FName, FPackageCookRule> AssetManagerCookRules = MakePackageCookRuleMap(FilesInPath, PackagesToNeverCook);
		Host.ModifyDLCCook(*this, AssetManagerCookRules);
		GetPackagesFromCookRuleMap(AssetManagerCookRules, FilesInPath, PackagesToNeverCook);
		UpdateInstigators(EInstigator::AssetManagerModifyDLCCook, &NumFilesAddedByCommandLineOrGameCallback);

		for (FName NeverCookPackage : PackagesToNeverCook)
		{
			FName PackageName;
			if (PackageDatas->TryGetNamesByFlexName(NeverCookPackage, &PackageName, nullptr, true /* bRequireExists */))
			{
				PackageTracker->NeverCookPackageList.Add(PackageName);
			}
		}

		if (IsCookingDLCPluginOnly())
		{
			TArray<FName> MissingGenerators;
			CollectExternalGenerators(bDLCReportExternalGenerators,
				[this](TMultiMap<FName, FName>& OutReported)
				{
					Private::FRegisteredCookPackageSplitter::ForEach(
						[this, &OutReported](Private::FRegisteredCookPackageSplitter* RegisteredSplitter)
						{
							RegisteredSplitter->ReportExternalGenerators(CookByTheBookOptions->DlcName, OutReported);
						});
				},
				[this](FName GeneratorPackageName)
				{
					return PackageDatas->TryAddPackageDataByPackageName(GeneratorPackageName, true /* bRequireExists */) != nullptr;
				},
				ExternalGeneratorsForPackages, MissingGenerators);
			for (FName GeneratorPackageName : MissingGenerators)
			{
				UE_LOGF(LogCook, Display,
					"ExternalGenerator %ls skipped: packages in %ls need it as a generator, but it does not exist in this cook, so the packages it would generate for them are not cooked.",
					*GeneratorPackageName.ToString(), *CookByTheBookOptions->DlcName);
			}
		}
	}

	// NumFilesAddedByCommandLineOrGameCallback for the ModifyCook delegates was incremented by UpdateInstigators,
	// so don't update it here, but do update the other accumulator PreviousFilesInPathNum.
	PreviousFilesInPathNum = FilesInPath.Num();

	// If no packages were explicitly added by command line or game callback, add all maps
	if (!(FilesToCookFlags & ECookByTheBookOptions::SkipSoftReferences)
		&& !(FilesToCookFlags & ECookByTheBookOptions::NoGameAlwaysCookPackages))
	{
		if (bCookAll || (bCookAllByDefault && NumFilesAddedByCommandLineOrGameCallback == 0))
		{
			TArray<FString> Tokens;
			Tokens.Empty(2);
			Tokens.Add(FString("*") + FPackageName::GetAssetPackageExtension());
			Tokens.Add(FString("*") + FPackageName::GetMapPackageExtension());

			for (int32 TokenIndex = 0; TokenIndex < Tokens.Num(); TokenIndex++)
			{
				TArray<FString> TokenFiles;
				if (!Host.FindProjectPackages(Tokens[TokenIndex], bMapsOnly, bNoDev, TokenFiles))
				{
					UE_LOGF(LogCook, Display, "No packages found for parameter %i: '%ls'", TokenIndex, *Tokens[TokenIndex]);
					continue;
				}

				for (int32 TokenFileIndex = 0; TokenFileIndex < TokenFiles.Num(); ++TokenFileIndex)
				{
					AddFileToCook(FilesInPath, Instigators, TokenFiles[TokenFileIndex], EInstigator::FullDepotSearch);
				}
			}
		}
		else if (NumFilesAddedByCommandLineOrGameCallback == 0)
		{
			LogCookerMessage(TEXT("No package requests specified on -run=Cook commandline or ini. ")
				TEXT("Set the flag 'Edit->Project Settings->Project/Packaging->Packaging/Advanced->Cook Everything in the Project Content Directory'. ")
				TEXT("Or launch 'UnrealEditor -run=cook -helpcookusage' to see all package request options."), EMessageSeverity::Warning);
		}
	}
}

bool FCookDirector::IsCookByTheBookRunning() const
{
	return IsCookByTheBookMode() && IsInSession();
}

FString FCookDirector::GetSandboxDirectory( const FString& PlatformName ) const
{
	return SandboxFile->GetSandboxDirectory(PlatformName);
}

FString FCookDirector::ConvertToFullSandboxPath( const FString &FileName, bool bForWrite ) const
{
	check(SandboxFile);
	return SandboxFile->ConvertToFullSandboxPath(FileName, bForWrite);
}

FString FCookDirector::ConvertToFullSandboxPath( const FString &FileName, bool bForWrite, const FString& PlatformName ) const
{
	check(SandboxFile);
	return SandboxFile->ConvertToFullPlatformSandboxPath(FileName, bForWrite, PlatformName);
}

FString FCookDirector::GetSandboxAssetRegistryFilename()
{
	if (IsCookingDLC())
	{
		check(IsCoordinatorCookByTheBook());
		const FString Filename = FPaths::Combine(*GetBaseDirectoryForDLC(), GetAssetRegistryFilename());
		return ConvertToFullSandboxPath(*Filename, true);
	}

	static const FString RegistryFilename = FPaths::ProjectDir() / GetAssetRegistryFilename();
	return ConvertToFullSandboxPath(*RegistryFilename, true);
}

FString FCookDirector::GetCookedAssetRegistryFilename(const FString& PlatformName)
{
	const FString CookedAssetRegistryFilename = GetSandboxAssetRegistryFilename().Replace(TEXT("[Platform]"), *PlatformName);
	return CookedAssetRegistryFilename;
}

FString FCookDirector::GetCookedCookMetadataFilename(const ITargetPlatform* TargetPlatform)
{
	return GetCookMetadataOutputFolderInternal(TargetPlatform) / GetCookMetadataFilename();
}

FString FCookDirector::GetSandboxCachedEditorThumbnailsFilename()
{
	if (IsCookingDLC())
	{
		check(IsCoordinatorCookByTheBook());
		const FString Filename = FPaths::Combine(*GetBaseDirectoryForDLC(), Host.GetCachedEditorThumbnailsFilename());
		return ConvertToFullSandboxPath(*Filename, true);
	}

	static const FString CachedEditorThumbnailsFilename = FPaths::ProjectDir() / Host.GetCachedEditorThumbnailsFilename();
	return ConvertToFullSandboxPath(*CachedEditorThumbnailsFilename, true);
}

void FCookDirector::WriteCookMetadata(const ITargetPlatform* InTargetPlatform, uint64 InDevelopmentAssetRegistryHash)
{
	FString PlatformNameString = InTargetPlatform->PlatformName();

	//
	// Write the plugin hierarchy for the plugins enabled. Technically for a DLC cook we aren't cooking all plugins,
	// however there's not a direct way to narrow the list (e.g. enabled by default + dlc plugins is too narrow), 
	// so we just always write the entire set.
	//
	TArray<TSharedRef<IPlugin>> EnabledPlugins = IPluginManager::Get().GetEnabledPlugins();
	// Plugin discovery order varies between runs; the table and its indices are written in name order.
	Algo::Sort(EnabledPlugins, [](const TSharedRef<IPlugin>& A, const TSharedRef<IPlugin>& B)
	{
		const int32 Order = A->GetName().Compare(B->GetName(), ESearchCase::IgnoreCase);
		return Order != 0 ? Order < 0 : A->GetName().Compare(B->GetName(), ESearchCase::CaseSensitive) < 0;
	});

	// NOTE: We can't use IsEnabledForPlugin because it has an issue with the AllowTargets list where preventing a plugin on
	// a target at the uproject level doesn't get overridden by a dependent plugins' reference. This manifests as packages
	// on disk during stage existing but the plugin isn't in the cook manifest. I wasn't able to find a way to fix this
	// with the current plugin system, so we include all enabled plugins.

	constexpr int32 AdditionalPseudoPlugins = 2; // /Engine and /Game.
	if (IntFitsIn<uint16>(EnabledPlugins.Num() + AdditionalPseudoPlugins) == false)
	{
		UE_LOGF(LogCook, Warning, "Number of plugins exceeds 64k, unable to write cook metadata file (count = %d)", EnabledPlugins.Num() + AdditionalPseudoPlugins);
	}
	else
	{
		TArray<FCookMetadataPluginEntry> PluginsToAdd;
		TMap<FString, uint16> IndexForPlugin;
		TArray<uint16> PluginChildArray;

		PluginsToAdd.AddDefaulted(EnabledPlugins.Num());
		uint16 AddIndex = 0;
		for (TSharedRef<IPlugin>& EnabledPlugin : EnabledPlugins)
		{
			FCookMetadataPluginEntry& NewEntry = PluginsToAdd[AddIndex];
			NewEntry.Name = EnabledPlugin->GetName();
			IndexForPlugin.Add(NewEntry.Name, AddIndex);
			AddIndex++;
		}

		TArray<FString> BoolCustomFieldsList;
		TArray<FString> StringCustomFieldsList;
		TArray<FString> PerPlatformBoolCustomFieldsList;
		TArray<FString> PerPlatformStringCustomFieldsList;
		GConfig->GetArray(TEXT("CookMetadataCustomPluginFields"), TEXT("BoolFields"), BoolCustomFieldsList, GEditorIni);		
		GConfig->GetArray(TEXT("CookMetadataCustomPluginFields"), TEXT("StringFields"), StringCustomFieldsList, GEditorIni);
		GConfig->GetArray(TEXT("CookMetadataCustomPluginFields"), TEXT("PerPlatformBoolFields"), PerPlatformBoolCustomFieldsList, GEditorIni);
		GConfig->GetArray(TEXT("CookMetadataCustomPluginFields"), TEXT("PerPlatformStringFields"), PerPlatformStringCustomFieldsList, GEditorIni);

		// Get the names as a unique list for indexing the names for serialization
		TArray<FString> CustomFieldNames;
		TArray<ECookMetadataCustomFieldType> CustomFieldTypes;
		TMap<FString, uint8> CustomFieldNameIndex;
		{
			auto GetNames = [&CustomFieldNameIndex, &CustomFieldNames, &CustomFieldTypes](const TArray<FString>& FieldList, ECookMetadataCustomFieldType FieldType)
			{
				for (const FString& FieldName : FieldList)
				{
					uint8& FoundAtIndex = CustomFieldNameIndex.FindOrAdd(FieldName, MAX_uint8);
					if (FoundAtIndex == MAX_uint8)
					{
						CustomFieldNames.Add(FieldName);
						CustomFieldTypes.Add(FieldType);
						FoundAtIndex = (uint8)(CustomFieldNames.Num() - 1);
					}
				}
			};

			GetNames(BoolCustomFieldsList, ECookMetadataCustomFieldType::Bool);
			GetNames(StringCustomFieldsList, ECookMetadataCustomFieldType::String);
			GetNames(PerPlatformBoolCustomFieldsList, ECookMetadataCustomFieldType::Bool);
			GetNames(PerPlatformStringCustomFieldsList, ECookMetadataCustomFieldType::String);
		}

		if (CustomFieldNames.Num() > 255)
		{
			// Sanity check integer limits - should never hit this, but if we do all bets are off.
			UE_LOGF(LogCook, Warning, "Number of custom plugin fields exceeds 255 (count = %d), custom fields will be incorrect!", CustomFieldNames.Num());
		}

		// Add the /Engine and /Game pseudo plugins. These are placeholders for holding size information when unrealpak runs.
		const uint16 EnginePluginIndex = (uint16)PluginsToAdd.Num();
		{
			FCookMetadataPluginEntry& EnginePseudoPlugin = PluginsToAdd.AddDefaulted_GetRef();
			EnginePseudoPlugin.Name = TEXT("Engine");
			EnginePseudoPlugin.Type = ECookMetadataPluginType::EnginePseudo;
		}
		const uint16 GamePluginIndex = (uint16)PluginsToAdd.Num();
		{
			FCookMetadataPluginEntry& GamePseudoPlugin = PluginsToAdd.AddDefaulted_GetRef();
			GamePseudoPlugin.Name = TEXT("Game");
			GamePseudoPlugin.Type = ECookMetadataPluginType::GamePseudo;
		}

		// Construct the dependency list.
		TArray<uint16> RootPlugins;
		for (TSharedRef<IPlugin>& EnabledPlugin : EnabledPlugins)
		{
			uint16 SelfIndex = IndexForPlugin[EnabledPlugin->GetName()];
			FCookMetadataPluginEntry& Entry = PluginsToAdd[SelfIndex];
			Entry.Type = ECookMetadataPluginType::Normal;

			// We detect if this would overflow below and cancel the write - so while this could store
			// bogus data, it won't get saved.
			Entry.DependencyIndexStart = (uint32)PluginChildArray.Num();

			if (EnabledPlugin->IsRootPlugin())
			{
				Entry.Type = ECookMetadataPluginType::Root;
				RootPlugins.Add(SelfIndex);
			}

			const FPluginDescriptor& Descriptor = EnabledPlugin->GetDescriptor();
			// Pull in any custom fields the project wants to pass on.
			auto CheckForCustomFields = [&Descriptor, &PlatformNameString, &EnabledPlugin, &Entry, &CustomFieldNameIndex](bool bIsBool, bool bIsPerPlatform, const TArray<FString>& FieldNames)
			{
				for (const FString& FieldName : FieldNames)
				{
					FCookMetadataPluginEntry::CustomFieldVariantType FieldValue;
			
					bool bHasField = false;

					if (bIsBool)
					{
						bool bPlatformAgnosticValue = false;
						bHasField = Descriptor.CachedJson->TryGetBoolField(FieldName, bPlatformAgnosticValue);
						FieldValue.Set<bool>(bPlatformAgnosticValue);
					}
					else
					{
						FString PlatformAgnosticString;
						bHasField = Descriptor.CachedJson->TryGetStringField(FieldName, PlatformAgnosticString);
						FieldValue.Set<FString>(MoveTemp(PlatformAgnosticString));
					}

					if (bIsPerPlatform)
					{
						// If the field is marked as per-platform, then it has a field with the same name except
						// prepended with PerPlatform. Inside that is an array of objects with Platform and Value
						// to specify the override for specific platforms.
						bool bHasPerPlatform = false;

						const TArray<TSharedPtr<FJsonValue>>* Array;
						if (Descriptor.CachedJson->TryGetArrayField(TEXT("PerPlatform") + FieldName, Array))
						{
							bHasPerPlatform = true;

							for (const TSharedPtr<FJsonValue>& Value : *Array)
							{
								const TSharedPtr<FJsonObject>& ValueObject = Value->AsObject();
								if (ValueObject.IsValid())
								{
									FString OverridePlatformName;
									if (!ValueObject->TryGetStringField(TEXT("Platform"), OverridePlatformName))
									{
										UE_LOGF(LogCook, Error, "Unable to get Platform field from PerPlatform%ls array in plugin %ls json.", *FieldName, *EnabledPlugin->GetName());
										continue;
									}

									if (OverridePlatformName == PlatformNameString)
									{
										bool bGotOverride = false;

										if (bIsBool)
										{
											bool bPlatformValue = false;
											bGotOverride = ValueObject->TryGetBoolField(TEXT("Value"), bPlatformValue);
											FieldValue.Set<bool>(bPlatformValue);
										}
										else
										{
											FString PlatformString;
											bGotOverride = ValueObject->TryGetStringField(TEXT("Value"), PlatformString);
											FieldValue.Set<FString>(MoveTemp(PlatformString));
										}

										if (!bGotOverride)
										{
											UE_LOGF(LogCook, Error, "Unable to get Value field from PerPlatform%ls array in plugin %ls json for platform %ls", *FieldName, *EnabledPlugin->GetName(), *PlatformNameString);
											continue;
										}
										bHasField = true;
									}
								}
							}
						} // end if the plugin has overrides

						// If the field has a per platform value, but no value for this platform in either the
						// agnostic or the specific area, then we fill it with default values so it's still
						// present in the output, even if it's just default values.
						if (bHasPerPlatform && !bHasField)
						{
							bHasField = true;
							if (bIsBool)
							{
								FieldValue.Set<bool>(false);
							}
							else
							{
								FieldValue.Set<FString>(FString());
							}
						}
					} // end if field is per platform

					if (bHasField)
					{
						Entry.CustomFields.Add(CustomFieldNameIndex[FieldName], FieldValue);
					}
				} // end each field name

			}; // end local lambda

			CheckForCustomFields(true, false, BoolCustomFieldsList);
			CheckForCustomFields(true, true, PerPlatformBoolCustomFieldsList);
			CheckForCustomFields(false, false, StringCustomFieldsList);
			CheckForCustomFields(false, true, PerPlatformStringCustomFieldsList);

			for (FPluginReferenceDescriptor ChildPlugin : Descriptor.Plugins)
			{
				if (uint16* ChildIndex = IndexForPlugin.Find(ChildPlugin.Name); ChildIndex != nullptr)
				{
					PluginChildArray.Add(*ChildIndex);
				}
				else
				{
					UE_LOGF(LogCook, Display, "Dependent plugin \"%ls\" referenced by \"%ls\" wasn't found in enabled plugins list when creating cook metadata file... skipping", *ChildPlugin.Name, *Descriptor.FriendlyName);
				}
			}

			//
			// We've created two pseudo plugins Engine and Game, however no one depends on them explicitly.
			// In order to facilitate the size computations, we inject artificial dependencies based on where
			// the plugin was loaded from.
			PluginChildArray.Add(EnginePluginIndex);
			if (EnabledPlugin->GetLoadedFrom() == EPluginLoadedFrom::Project)
			{
				PluginChildArray.Add(GamePluginIndex);
			}

			Entry.DependencyIndexEnd = (uint32)PluginChildArray.Num();
		}

		// Also ensure Game depends on Engine.
		PluginsToAdd[GamePluginIndex].DependencyIndexStart = (uint32)PluginChildArray.Num();
		PluginChildArray.Add(EnginePluginIndex);
		PluginsToAdd[GamePluginIndex].DependencyIndexEnd = (uint32)PluginChildArray.Num();

		FCookMetadataState MetadataState;
		FCookMetadataPluginHierarchy PluginHierarchy;


		PluginHierarchy.PluginsEnabledAtCook = MoveTemp(PluginsToAdd);
		PluginHierarchy.PluginDependencies = MoveTemp(PluginChildArray);
		PluginHierarchy.RootPlugins = MoveTemp(RootPlugins);

		for (int32 FieldIndex = 0; FieldIndex < CustomFieldNames.Num(); FieldIndex++)
		{
			FCookMetadataPluginHierarchy::FCustomFieldEntry& NewEntry = PluginHierarchy.CustomFieldEntries.AddDefaulted_GetRef();
			NewEntry.Name = MoveTemp(CustomFieldNames[FieldIndex]);
			NewEntry.Type = CustomFieldTypes[FieldIndex];
		}

		// Sanity check we assigned plugin types
		for (FCookMetadataPluginEntry& Entry : PluginHierarchy.PluginsEnabledAtCook)
		{
			if (Entry.Type == ECookMetadataPluginType::Unassigned)
			{
				UE_LOGF(LogCook, Warning, "Found unassigned plugin type in cook metadata generation: %ls", *Entry.Name);
			}
		}

		MetadataState.SetPluginHierarchyInfo(MoveTemp(PluginHierarchy));
		MetadataState.SetAssociatedDevelopmentAssetRegistryHash(InDevelopmentAssetRegistryHash);

		MetadataState.SetPlatformAndBuildVersion(PlatformNameString, FApp::GetBuildVersion());
		MetadataState.SetHordeJobId(FPlatformMisc::GetEnvironmentVariable(TEXT("UE_HORDE_JOBID")));

		MetadataState.SaveToFile(GetCookedCookMetadataFilename(InTargetPlatform));
	}
}

void FCookDirector::WriteReferencedSet(const ITargetPlatform* InTargetPlatform, TArray<FName>&& CookedPackageNames)
{
	const FString MetadataFilename = GetCookMetadataOutputFolderInternal(InTargetPlatform) / GetReferencedSetFilename();

	Algo::ParallelSort(CookedPackageNames, FNameLexicalLess());

	TStringBuilder<256> OplogKeyStr;
	auto NormalizeOplogKey = [&OplogKeyStr](FName PackageName)
		{
			OplogKeyStr.Reset();
			OplogKeyStr << PackageName;
			for (TCHAR& C : MakeArrayView(OplogKeyStr))
			{
				C = FChar::ToLower(C);
			}
			return OplogKeyStr.ToView();
		};
	constexpr FStringView VersionStr(TEXTVIEW("# Version 1"));
	int32 CombinedLength = VersionStr.Len() + CookedPackageNames.Num() * UE_ARRAY_COUNT(LINE_TERMINATOR);
	for (FName PackageName : CookedPackageNames)
	{
		CombinedLength += PackageName.GetStringLength();
	}
	FString CombinedString;
	CombinedString.Reserve(CombinedLength);
	CombinedString += VersionStr;
	for (FName PackageName : CookedPackageNames)
	{
		CombinedString += LINE_TERMINATOR;
		CombinedString += NormalizeOplogKey(PackageName);
	}
	FFileHelper::SaveStringToFile(CombinedString, *MetadataFilename,
		FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

} // namespace UE::Cook

/**
 * Write the ReferencesOfUncooked object as an op in the oplog. If LooseFilename is non-empty, also write it to that
 * file, because AppendOp is a noop for loose cooks and UnrealPak instead reads the object from the file.
 */
static void WriteReferencesOfUncooked(ICookedPackageWriter& CookWriter, const FString& LooseFilename,
	const TMultiMap<FName, FName>& ReferencesOfUncooked, bool bValid)
{
	FCbWriter Writer;
	Writer.BeginObject();
	constexpr int32 Version = 1;
	Writer << "Version" << Version;
	Writer << "IsValid" << bValid;
	Writer.BeginArray("ReferencesOfUncooked");
	TArray<TPair<FName, FName>> Pairs = ReferencesOfUncooked.Array();
	Pairs.Sort([](const TPair<FName, FName>& A, const TPair<FName, FName>& B)
		{
			int32 Diff = A.Key.Compare(B.Key);
			if (Diff != 0)
			{
				return Diff < 0;
			}
			return A.Value.LexicalLess(B.Value);
		});
	for (const TPair<FName, FName>& Pair : Pairs)
	{
		Writer.BeginObject();
		Writer << "Source" << Pair.Key;
		Writer << "Target" << Pair.Value;
		Writer.EndObject();
	}
	Writer.EndArray();
	Writer.EndObject();
	FCbObject Object = Writer.Save().AsObject();

	if (!LooseFilename.IsEmpty())
	{
		TUniquePtr<FArchive> FileWriter(IFileManager::Get().CreateFileWriter(*LooseFilename));
		bool bWritten = false;
		if (FileWriter)
		{
			SaveCompactBinary(*FileWriter, Object);
			bWritten = FileWriter->Close();
		}
		UE_CLOGF(!bWritten, LogCook, Error, "Failed to write ReferencesOfUncooked file %ls.", *LooseFilename);
	}

	CookWriter.AppendOp(FName("Cook.ReferencesOfUncooked"), MoveTemp(Object));
}

namespace UE::Cook
{

void FCookDirector::CookByTheBookFinished()
{
	UE_LOGF(LogCook, Display, "---- Finalisation: Start ----");
	{
		// Add a timer around most of CookByTheBookFinished, but the timer can not exist during or after
		// ShutdownCookSession because it deletes memory for the timers
		UE_SCOPED_HIERARCHICAL_COOKTIMER(CookByTheBookFinished);
		CookByTheBookFinishedInternal();
	}

	for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
	{
		// Read-only cooks do not modify CookSettings; keep state from the previous cook even if it indicates a crash.
		if (!FindOrCreateSaveContext(TargetPlatform).PackageWriterCapabilities.bReadOnly)
		{
			ClearCookInProgressFlagFromGlobalCookSettings(TargetPlatform);
		}
	}
	ShutdownCookSession();
	UE_LOGF(LogCook, Display, "---- Finalisation: End ----");
	UE_LOGF(LogCook, Display, "Done!");
}

void FCookDirector::WriteIncrementallyModifiedDiagnostics()
{
	if (PlatformManager->GetSessionPlatforms().IsEmpty() || !IncrementallyModifiedDiagnostics)
	{
		return;
	}

	const ITargetPlatform* TargetPlatform = PlatformManager->GetSessionPlatforms()[0];
	FString DiagnosticsDir;
	if (GIsBuildMachine)
	{
		DiagnosticsDir = FPaths::Combine(*FPaths::EngineDir(), TEXT("Programs"), TEXT("AutomationTool"), TEXT("Saved"), TEXT("Logs"), TargetPlatform->PlatformName());
	}
	else
	{
		DiagnosticsDir = GetCookMetadataOutputFolderInternal(TargetPlatform);
	}
	IncrementallyModifiedDiagnostics->WriteFinal(DiagnosticsDir);
}

void FCookDirector::DisplayStagedInstigators()
{
	const TArray<const ITargetPlatform*>& SessionPlatforms = PlatformManager->GetSessionPlatforms();
	// Reachability is tracked per platform but the instigators are per package, so ask about the session platforms
	// as a group: a package counts as staged if any session platform staged it.
	auto IsStaged = [&SessionPlatforms](const FPackageData& PackageData)
	{
		for (const ITargetPlatform* TargetPlatform : SessionPlatforms)
		{
			const FPackagePlatformData* PlatformData = PackageData.FindPlatformData(TargetPlatform);
			if (PlatformData && PlatformData->IsReachableAny(EReachability::TargetStaged))
			{
				return true;
			}
		}
		return false;
	};

	// Only packages whose two instigators disagree should be reported; we already logged during SavePackage the
	// instigator for the case where they agree.
	TArray<FPackageData*> Mismatched;
	PackageDatas->LockAndEnumeratePackageDatas(
		[&SessionPlatforms, &Mismatched](FPackageData* PackageData)
		{
			if (!PackageData->HasAnyCookedPlatforms(SessionPlatforms, false /* bIncludeFailed */))
			{
				return;
			}
			const FInstigator& StagedInstigator = PackageData->GetInstigatorAny(EReachability::TargetStaged);
			const FInstigator& CookedInstigator = PackageData->GetInstigatorAny(EReachability::TargetCooked);
			if (StagedInstigator.Category != CookedInstigator.Category
				|| StagedInstigator.Referencer != CookedInstigator.Referencer)
			{
				Mismatched.Add(PackageData);
			}
		});

	Mismatched.Sort([](const FPackageData& A, const FPackageData& B)
	{
		return A.GetPackageName().Compare(B.GetPackageName()) < 0;
	});

	for (FPackageData* PackageData : Mismatched)
	{
		FName PackageName = PackageData->GetPackageName();
		if (IsStaged(*PackageData))
		{
			UE_LOGF(LogCook, Display, "Staging %ls, StagedInstigator: { %ls }",
				*PackageName.ToString(),
				*PackageData->GetInstigatorAny(EReachability::TargetStaged).ToString());
			continue;
		}

		const FInstigator& CookedInstigator = PackageData->GetInstigatorAny(EReachability::TargetCooked);
		const FPackageData* InstigatorPackageData = !CookedInstigator.Referencer.IsNone()
			? PackageDatas->FindPackageDataByPackageName(CookedInstigator.Referencer)
			: nullptr;
		if (InstigatorPackageData && IsStaged(*InstigatorPackageData))
		{
			UE_LOGF(LogCook, Display, "Not Staging %ls, CookInstigator suppressed its reference to it.",
				*PackageName.ToString());
		}
		else
		{
			UE_LOGF(LogCook, Display, "Not Staging %ls, its CookInstigator was not staged.",
				*PackageName.ToString());
		}
	}
}

void FCookDirector::CookByTheBookFinishedInternal()
{
	UE_LOGF(LogCookStatus, Display, "FinishedInternal: Start");

	check(IsInGameThread());
	check(IsCookByTheBookMode());
	check(IsInSession());
	check(PackageDatas->GetRequestQueue().IsEmpty());
	check(PackageDatas->GetRequestQueue().GetDiscoveryQueue().IsEmpty());
	check(PackageDatas->GetRequestQueue().GetBuildDependencyDiscoveryQueue().IsEmpty());
	check(PackageDatas->GetAssignedToWorkerSet().IsEmpty());
	check(PackageDatas->GetLoadQueue().IsEmpty());
	check(PackageDatas->GetSaveQueue().IsEmpty());
	check(PackageDatas->GetSaveStalledSet().IsEmpty());

	if ((GCookProgressDisplay & (int32)ECookProgressDisplayMode::Instigators)
		&& RequiredReachability == ERequiredReachability::TargetPlatform)
	{
		DisplayStagedInstigators();
	}

	TArray<FPackageData*> DanglingGenerationHelpers;
	PackageDatas->LockAndEnumeratePackageDatas([&DanglingGenerationHelpers](FPackageData* PackageData)
		{
			TRefCountPtr<FGenerationHelper> GenerationHelper = PackageData->GetGenerationHelper();
			if (GenerationHelper)
			{
				// One reason it might still be around is the keepforincremental flag, if it was in the oplog but never
				// cooked. Clear that flag now and then retest whether it is still referenced.
				GenerationHelper->ClearKeepForIncrementalAllPlatforms();
				GenerationHelper.SafeRelease();
				if (PackageData->GetGenerationHelper())
				{
					DanglingGenerationHelpers.Add(PackageData);
				}
			}
		});
	for (FPackageData* PackageData : DanglingGenerationHelpers)
	{
		TRefCountPtr<FGenerationHelper> GenerationHelper = PackageData->GetGenerationHelper();
		if (GenerationHelper)
		{
			GenerationHelper->DiagnoseWhyNotShutdown();
			if (GenerationHelper->IsInitialized())
			{
				GenerationHelper->ForceUninitialize();
			}
		}
	};

	{
		UE_SCOPED_COOKTIMER(TickCookableObjects);
		const double CurrentTime = FPlatformTime::Seconds();
		Host.TickCookObjects(static_cast<float>(CurrentTime - LastCookableObjectTickTime), true /* bTickComplete */);
		LastCookableObjectTickTime = CurrentTime;
	}

	UE_LOGF(LogCookStatus, Display, "Waiting for AsyncFileWrites");
	UPackage::WaitForAsyncFileWrites();

	UE_LOGF(LogCookStatus, Display, "Waiting for BuildDefinitions");
	BuildDefinitions->Wait();
	
	UE_LOGF(LogCookStatus, Display, "Waiting for DDC");
	UE::DerivedData::GetCache().SetShuttingDown();
	UE::DerivedData::GetCache().WaitForIdle();
	
	bool bSaveAssetRegistry = !FParse::Param(FCommandLine::Get(), TEXT("SkipSaveAssetRegistry"));
	// if we are cooking DLC, the DevelopmentAR isn't needed - it's used when making DLC against shipping, so there's no need to make it
	// again, as we don't make DLC against DLC (but allow an override just in case)
	bool bSaveDevelopmentAssetRegistry = !FParse::Param(FCommandLine::Get(), TEXT("NoSaveDevAR"));
	bool bForceNoFilterAssetsFromAssetRegistry = IsForceNoFilterAssetsFromAssetRegistry();
	bool bSaveManifests = true;
	bool bSaveCookerOpenOrder = true;
	// SkipSaveAssetRegistry skips some other optional artifacts, because it is used as a
	// "cook for testing purposes quickly" flag. They also have dependencies on each other in the current code.
	if (!bSaveAssetRegistry)
	{
		bSaveDevelopmentAssetRegistry = false;
		bSaveManifests = false;
		bSaveCookerOpenOrder = false;
	}

	// Save modified asset registry with all streaming chunk info generated during cook
	const FString SandboxRegistryFilename = GetSandboxAssetRegistryFilename();

	if (bSaveAssetRegistry)
	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER(ChunkGeneration);

		RegisterLocalizationChunkDataGenerator();
		CallArtifacts(*this, &ICookArtifact::OnEndCookRegisterChunkDataGenerators);

		for (auto ChunkGeneratorFactory : IChunkDataGenerator::GetChunkDataGeneratorFactories())
		{
			for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
			{
				FAssetRegistryGenerator& RegistryGenerator = *(PlatformManager->GetPlatformData(TargetPlatform)->RegistryGenerator);
				RegistryGenerator.RegisterChunkDataGenerator(ChunkGeneratorFactory(*this));
			}
		}
	}

	UE_LOGF(LogCookStatus, Display, "Collecting cook information for all platforms");

	struct FEndCookPlatformData
	{
		TSet<FName> CookedPackageNames;
		TArray<FPackageData*> CookedPackageDatas;
		TArray<FPackageData*> IgnorePackageDatas;
		/** Packages in IgnorePackageDatas that were cooked but are excluded from staging by TargetPlatformReachability. */
		TSet<FName> CookedNotStagedPackageNames;
	};
	TArray<FEndCookPlatformData> EndCookPlatformDatas;
	EndCookPlatformDatas.SetNum(PlatformManager->GetSessionPlatforms().Num());

	CallArtifacts(*this, &ICookArtifact::OnEndCookBeforeCollect);

	int32 PlatformIndex = 0;
	for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
	{
		FEndCookPlatformData& EndCookPlatformData = EndCookPlatformDatas[PlatformIndex++];
		FCookSavePackageContext& SaveContext = FindOrCreateSaveContext(TargetPlatform);
		if (SaveContext.PackageWriterCapabilities.bReadOnly)
		{
			continue;
		}

		FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
		FAssetRegistryGenerator& Generator = *PlatformData->RegistryGenerator;

		TArray<FPackageData*>& CookedPackageDatas = EndCookPlatformData.CookedPackageDatas;
		TArray<FPackageData*>& IgnorePackageDatas = EndCookPlatformData.IgnorePackageDatas;

		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(CalculateReferencedSet);

			PackageDatas->GetCommittedPackagesForPlatform(TargetPlatform, CookedPackageDatas, IgnorePackageDatas);

			const int32 NumCookSucceeded = CookedPackageDatas.Num();
			if (RequiredReachability == ERequiredReachability::TargetPlatform)
			{
				// The TargetCooked search decided what to cook; only the TargetStaged search decides what is
				// referenced. Move everything the target search never reached over to IgnorePackageDatas, which is
				// reported below as EPackageReferenceType::Cook: the package keeps its oplog entry and a refreshed
				// last-reference date, so the next cook can still reuse its incremental results and its
				// DiscoveredDependencies, but it is left out of staging, the AssetRegistry and the manifests.
				for (TArray<FPackageData*>::TIterator Iter(CookedPackageDatas); Iter; ++Iter)
				{
					FPackageData* PackageData = *Iter;
					const FPackagePlatformData* PackagePlatformData = PackageData->FindPlatformData(TargetPlatform);
					if (!PackagePlatformData || !PackagePlatformData->IsReachable(EReachability::TargetStaged))
					{
						Iter.RemoveCurrentSwap();
						IgnorePackageDatas.Add(PackageData);
						EndCookPlatformData.CookedNotStagedPackageNames.Add(PackageData->GetPackageName());
					}
				}
			}
			if (RequiredReachability == ERequiredReachability::UsedInGame ||
				RequiredReachability == ERequiredReachability::TargetPlatform)
			{
				// Logged in RequiredReachability UsedInGame+ modes so that we can easily compare what gets staged
				// between the modes.
				UE_LOGF(LogCook, Display,
					"TargetPlatformReachability: %ls: %d cook-succeeded, %d in the referenced set, %d demoted to cook-only.",
					*TargetPlatform->PlatformName(), NumCookSucceeded, CookedPackageDatas.Num(),
					NumCookSucceeded - CookedPackageDatas.Num());
			}

			if (IsCookingDLC())
			{
				// We need to add the packages cooked (or incrementally skipped) in this session into the new
				// AssetRegistry, but need to not add the cooked-elsewhere (e.g. basegame cooked) packages into it. So
				// we remove them from CookedPackageDatas and add them to IgnorePackageDatas.
				for (TArray<FPackageData*>::TIterator Iter(CookedPackageDatas); Iter; ++Iter)
				{
					FPackageData* PackageData = *Iter;
					FPackagePlatformData& PackagePlatformData = PackageData->FindOrAddPlatformData(TargetPlatform);
					if (PackagePlatformData.GetWhereCooked() != EWhereCooked::ThisSession)
					{
						Iter.RemoveCurrentSwap();
						IgnorePackageDatas.Add(PackageData);
					}
				}
			}
		}

		// Call UpdateOplogPackages on all Cook Artifacts. We have to do it at this point to handle shader libraries
		// correctly. FShaderLibraryCookArtifact needs UpdateOplogPackages called after FinishPopulateShaderLibrary,
		// so that it has all of its data loaded and ready to be pruned. But it has to do this pruning before any calls
		// to FinalizeChunkIds or SaveShaderLibrary; those functions need to write out the pruned version of the data.
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(CookArtifacts.UpdateOplogPackages);
			using namespace UE::Cook::Artifact;
			FUpdateOplogPackagesContext OplogContext(*this);
			OplogContext.TargetPlatform = TargetPlatform;
			for (FPackageData* PackageData : CookedPackageDatas)
			{
				FOplogPackageData& Data = OplogContext.OplogPackages.FindOrAdd(PackageData->GetPackageName());
				Data.ReferenceType = EPackageReferenceType::Stage;
				const FPackagePlatformData& PackagePlatformData = PackageData->FindOrAddPlatformData(TargetPlatform);
				Data.bIncrementallyCooked = !PackagePlatformData.IsIncrementallySkipped();
			}
			for (FPackageData* PackageData : IgnorePackageDatas)
			{
				FOplogPackageData& Data = OplogContext.OplogPackages.FindOrAdd(PackageData->GetPackageName());
				Data.ReferenceType = EPackageReferenceType::Cook;
				const FPackagePlatformData& PackagePlatformData = PackageData->FindOrAddPlatformData(TargetPlatform);
				Data.bIncrementallyCooked = !PackagePlatformData.IsIncrementallySkipped();
			}

			// Call UpdateLastReferenceDateAndPruneStaleOps to remove any stale ops from the oplog, and then
			// add all of the ops in the oplog to OplogContext.OplogPackages, if they do not already exist.
			SaveContext.PackageWriter->UpdateLastReferenceDateAndPruneStaleOps(OplogContext);
			for (FName PackageName : SaveContext.PackageWriter->GetOplogPackageNames())
			{
				// We rely on ReferenceType being initialized to EPackageReferenceType::Unreferenced for newly added
				// elements. In that case, calling FindOrAdd is sufficient to add the entry we need because we only
				// need to add entries for any non-referenced-set packages; all of the referenced-set packages were
				// added in the for (PackageData : CookedPackageDatas) loop above.
				OplogContext.OplogPackages.FindOrAdd(PackageName);
			}

			for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
			{
				if (bDependencyTrackingEnabled || Artifact == GlobalArtifact)
				{
					Artifact->UpdateOplogPackages(OplogContext);
				}
			}
		}
	}

	if (RequiredReachability == ERequiredReachability::TargetPlatform)
	{
		// Report whether or not the cache was evicted as expected, reducing peak memory use.
		UE_LOGF(LogCook, Display,
			"TargetPlatformReachability: RuntimeDependencyCache: %d inserted, %d evicted, %d peak packages, %d remaining%hs.",
			RuntimeDependencyCache->GetNumInserted(), RuntimeDependencyCache->GetNumEvicted(),
			RuntimeDependencyCache->GetPeakNum(), RuntimeDependencyCache->Num(),
			RuntimeDependencyCache->IsKeepingEntries()
				? " (-Cook.KeepRuntimeDependencyCache: eviction disabled)" : "");
		// Report diagnostics about staged edges that were encountered (or failed to correctly be encountered) only
		// after the package was originally saved. Resolved must equal cache + oplog + missing, and missing must be
		// zero - any missing is an invariant violation that silently drops part of the referenced set.
		UE_CLOGF(RuntimeDependencyCacheUsedMissingNum > 0, LogCook, Error,
			"TargetPlatformReachability: %d committed packages could not supply their runtime dependencies to the "
			"TargetStaged search. The referenced set is incomplete.", RuntimeDependencyCacheUsedMissingNum);
		UE_LOGF(LogCook, Display,
			"TargetPlatformReachability: retroactive target edges: %d resolved (%d from the cache, %d from the oplog, "
			"%d missing).",
			RuntimeDependencyCacheUsedNum, RuntimeDependencyCacheUsedFromCacheNum,
			RuntimeDependencyCacheUsedFromOplogNum, RuntimeDependencyCacheUsedMissingNum);
	}

	CallArtifacts(*this, &ICookArtifact::OnEndCookAfterCollect);

	PlatformIndex = 0;
	for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
	{
		FEndCookPlatformData& EndCookPlatformData = EndCookPlatformDatas[PlatformIndex++];
		FCookSavePackageContext& SaveContext = FindOrCreateSaveContext(TargetPlatform);
		if (SaveContext.PackageWriterCapabilities.bReadOnly)
		{
			continue;
		}

		FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
		FAssetRegistryGenerator& Generator = *PlatformData->RegistryGenerator;

		FString PlatformNameString = TargetPlatform->PlatformName();

		TArray<FPackageData*>& CookedPackageDatas = EndCookPlatformData.CookedPackageDatas;
		TArray<FPackageData*>& IgnorePackageDatas = EndCookPlatformData.IgnorePackageDatas;
		TSet<FName>& CookedPackageNames = EndCookPlatformData.CookedPackageNames;
		TSet<FName> IgnorePackageNames;
		CookedPackageNames.Reserve(CookedPackageDatas.Num());
		for (FPackageData* PackageData : CookedPackageDatas)
		{
			CookedPackageNames.Add(PackageData->GetPackageName());
		}
		IgnorePackageNames.Reserve(IgnorePackageDatas.Num());
		for (FPackageData* PackageData : IgnorePackageDatas)
		{
			IgnorePackageNames.Add(PackageData->GetPackageName());
		}
	
		if (bSaveManifests || bSaveAssetRegistry)
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(GeneratorPreSave);

			// Make changes to all AssetPackageDatas to record data from the cook
			// PackageHashes are guaranteed finished by UPackage::WaitForAsyncFileWrites(), which is called above.
			TMap<FName, TRefCountPtr<FPackageHashes>>& AllPackageHashes = SaveContext.PackageWriter->GetPackageHashes();
			for (TPair<FName, TRefCountPtr<FPackageHashes>>& HashSet : AllPackageHashes)
			{
				FAssetPackageData* AssetPackageData = Generator.GetAssetPackageData(HashSet.Key);

				// Add the package hashes to the relevant AssetPackageDatas.
				TRefCountPtr<FPackageHashes>& PackageHashes = HashSet.Value;
				AssetPackageData->CookedHash = PackageHashes->PackageHash;
				Move(AssetPackageData->ChunkHashes, PackageHashes->ChunkHashes);

				// Mark that the Assets in the cooked files are from the IoDispatcher.
				// This assumes that all cooked files are loaded by the IoDispatcher, which is the case for the primary 
				// supported workflow, but it is possible that a developer could choose to stage to loose files, in which case
				// IoDispatcher would be incorrect.
				// TODO: Modify the package location in the cooked asset registry when staging to loose files.
				AssetPackageData->SetPackageLocation(FPackageName::EPackageLocationFilter::IoDispatcher);
			}

			Generator.PreSave(CookedPackageNames);
		}

		if (bSaveManifests)
		{
			{
				UE_SCOPED_HIERARCHICAL_COOKTIMER(BuildChunkManifest);
				Generator.FinalizeChunkIDs(CookedPackageNames, IgnorePackageNames,
					EndCookPlatformData.CookedNotStagedPackageNames, *SandboxFile,
					CookByTheBookOptions->bGenerateStreamingInstallManifests, CookByTheBookOptions->StartupPackages,
					PlatformData->AssetRegistryDevelopmentSaveOptions);
			}
			{
				UE_SCOPED_HIERARCHICAL_COOKTIMER(SaveManifests);
				if (!Generator.SaveManifests(*SandboxFile, *this))
				{
					UE_LOGF(LogCook, Warning, "Failed to save chunk manifest");
				}

				int64 ExtraFlavorChunkSize;
				if (FParse::Value(FCommandLine::Get(), TEXT("ExtraFlavorChunkSize="), ExtraFlavorChunkSize) && ExtraFlavorChunkSize > 0)
				{
					// ExtraFlavor is a legacy term for this override; etymology unknown. Override the chunksize specified by the platform,
					// and write the manifest files created with that chunksize into a separate subdirectory.
					const TCHAR* ManifestSubDir = TEXT("ExtraFlavor");
					if (!Generator.SaveManifests(*SandboxFile, *this, ExtraFlavorChunkSize, ManifestSubDir))
					{
						UE_LOGF(LogCook, Warning, "Failed to save chunk manifest");
					}
				}
			}
		}

		if (bSaveAssetRegistry)
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(SaveAssetRegistry);
			Generator.SaveAssetRegistry(SandboxRegistryFilename, bSaveDevelopmentAssetRegistry,
				bForceNoFilterAssetsFromAssetRegistry, CookedPackageNames,
				PlatformData->AssetRegistryDevelopmentSaveOptions);
		}

		if (bSaveManifests || bSaveAssetRegistry)
		{
			Generator.PostSave();
		}

		if (bSaveCookerOpenOrder)
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(WriteCookerOpenOrder);
			// The open order lists loose cooked files in the sandbox; a Zen store cook has none.
			if (!IsUsingZenStore())
			{
				Generator.WriteCookerOpenOrder(*SandboxFile);
			}
		}

		CallArtifacts(*this, &ICookArtifact::OnEndCookSavePlatform, TargetPlatform);

		if (FParse::Param(FCommandLine::Get(), TEXT("fastcook")))
		{
			FFileHelper::SaveStringToFile(FString(), *(GetSandboxDirectory(PlatformNameString) / TEXT("fastcook.txt")));
		}

		// The development asset registry has been writing on a task since SaveAssetRegistry. The cook metadata needs
		// its hash and the release-version copy below needs the file, so join it here. A noop when !bSaveAssetRegistry:
		// no task was started and the hash stays 0.
		uint64 DevelopmentAssetRegistryHash = 0;
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(FinishSavingDevelopmentAssetRegistry);
			DevelopmentAssetRegistryHash = Generator.FinishSavingDevelopmentAssetRegistry();
		}

		// Write cook metadata file for each platform
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(WriteCookMetadata);
			WriteCookMetadata(TargetPlatform, DevelopmentAssetRegistryHash);
		}

		if (bSaveAssetRegistry && IsCreatingReleaseVersion())
		{
			const FString VersionedRegistryPath = FBaseGameAssetRegistry::GetCreateReleaseVersionAssetRegistryPath(
				CookByTheBookOptions->CreateReleaseVersion, PlatformNameString);
			IFileManager::Get().MakeDirectory(*VersionedRegistryPath, true);
			const FString VersionedRegistryFilename = VersionedRegistryPath / GetAssetRegistryFilename();
			const FString CookedAssetRegistryFilename = SandboxRegistryFilename.Replace(TEXT("[Platform]"), *PlatformNameString);
			IFileManager::Get().Copy(*VersionedRegistryFilename, *CookedAssetRegistryFilename, true, true);

			// Also copy development registry if it exists
			FString DevelopmentAssetRegistryRelativePath = FString::Printf(TEXT("Metadata/%s"), GetDevelopmentAssetRegistryFilename());
			const FString DevVersionedRegistryFilename = VersionedRegistryFilename.Replace(TEXT("AssetRegistry.bin"), *DevelopmentAssetRegistryRelativePath);
			const FString DevCookedAssetRegistryFilename = CookedAssetRegistryFilename.Replace(TEXT("AssetRegistry.bin"), *DevelopmentAssetRegistryRelativePath);
			IFileManager::Get().Copy(*DevVersionedRegistryFilename, *DevCookedAssetRegistryFilename, true, true);

			// Also copy cook metadata if it exists; DLC plugin-only cooks read its list of enabled plugins.
			const FString VersionedCookMetadataFilename = VersionedRegistryPath / TEXT("Metadata") / GetCookMetadataFilename();
			IFileManager::Get().Copy(*VersionedCookMetadataFilename, *GetCookedCookMetadataFilename(TargetPlatform), true, true);
		}

		// Write ReferencedSet for use by staging and zen commands on incremental cook oplogs: they use only the ops
		// referenced by the most recent cook.
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(WriteReferencedSet);
			WriteReferencedSet(TargetPlatform, CookedPackageNames.Array());
		}
	}

	WriteIncrementallyModifiedDiagnostics();

	CallArtifacts(*this, &ICookArtifact::OnEndCookShutdown);

	if (CookByTheBookOptions->bGenerateDependenciesForMaps)
	{
		UE_LOGF(LogCookStatus, Display, "Generating dependencies for maps");

		UE_SCOPED_HIERARCHICAL_COOKTIMER(GenerateMapDependencies);
		for (const ITargetPlatform* Platform : PlatformManager->GetSessionPlatforms())
		{
			if (FindOrCreateSaveContext(Platform).PackageWriterCapabilities.bReadOnly)
			{
				continue;
			}

			TMap<FName, TSet<FName>> MapDependencyGraph = BuildMapDependencyGraph(Platform);
			WriteMapDependencyGraph(Platform, MapDependencyGraph);
		}
	}


	if (FParse::Param(FCommandLine::Get(), TEXT("CachedEditorThumbnails")))
	{
		UE_LOGF(LogCookStatus, Display, "Generating editor thumbnails");
		GenerateCachedEditorThumbnails();
	}

	// Accumulate the per-thread CookImportsCheckers
	FCookImportsChecker CookImportsChecker = FCookImportsChecker::AccumulateAndClear();

	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER(FinalizePackageStore);
		UE_LOGF(LogCook, Display, "Finalize package store(s)...");
		PlatformIndex = 0;
		for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
		{
			FEndCookPlatformData& EndCookPlatformData = EndCookPlatformDatas[PlatformIndex++];
			FinalizePackageStore(TargetPlatform, EndCookPlatformData.CookedPackageNames, &CookImportsChecker);
		}
	}

	UE_LOGF(LogCookStatus, Display, "FinishedInternal: Done");
}

bool FCookDirector::IsForceNoFilterAssetsFromAssetRegistry()
{
	if (IsCoordinatorCookByTheBook())
	{
		return IsCookingDLC() ? !FParse::Param(FCommandLine::Get(), TEXT("ApplyFiltersToDLCAssetRegistry")) : false;
	}
	else
	{
		return false;
	}
}

void FCookDirector::ShutdownCookSession()
{
	FCookImportsChecker::Shutdown();

	if (Coordinator)
	{
		Coordinator->ShutdownCookSession();
	}

	if (IsCookByTheBookMode())
	{
		// CookWorkers report false for IsCookByTheBookMode; they are CookWorker mode. They need to shutdown in a
		// custom manner, which we do in the else if below.
		check(!CookWorkerClient);
		UnregisterCookByTheBookDelegates();

		// Process-wide settings are restored here rather than in CookByTheBookFinished so that a cancelled cook
		// restores them too. CookWorkers restore them in CookAsCookWorkerFinished.
		CallArtifacts(*this, &ICookArtifact::OnShutdownCookByTheBook);

		PrintFinishStats();
		OutputHierarchyTimers();
		if (PlatformManager->GetSessionPlatforms().Num() > 0 &&
			PlatformManager->GetPlatformData(PlatformManager->GetSessionPlatforms()[0])->bAllowIncrementalResults)
		{
			OutputIncrementalCookStats();
		}
		PrintDetailedCookStats();

		// BroadcastCookFinished needs to be called before clearing the session data, so that subscribers
		// can access information about the session such as DLCName.
		BroadcastCookFinished();
	}
	else if (IsCookOnTheFlyMode())
	{
		BroadcastCookFinished();
	}
	else if (CookWorkerClient)
	{
		CookAsCookWorkerFinished();
		// CookAsCookWorkerFinished is responsible for calling BroadcastCookFinished.
	}

	for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
	{
		if (FCookSavePackageContext* Context = FindSaveContext(TargetPlatform))
		{
			Context->BaseGameAssetRegistry.SafeRelease();
		}
	}
	FBaseGameAssetRegistry::ClearGlobalPreloads();

	CookByTheBookOptions->ClearSessionData();
	PlatformManager->ClearSessionPlatforms(*this);
	ClearHierarchyTimers();
	ExternalGeneratorsForPackages.Empty();
}

void FCookDirector::PrintFinishStats()
{
	const float TotalCookTime = (float)(FPlatformTime::Seconds() - CookByTheBookOptions->CookStartTime);
	if (IsCookByTheBookMode())
	{
		UE_LOGF(LogCook, Display, "Cook by the book total time in tick %fs total time %f", CookByTheBookOptions->CookTime, TotalCookTime);
	}
	else if (IsCookWorkerMode())
	{
		UE_LOGF(LogCook, Display, "CookWorker total time %f", TotalCookTime);
	}

	// Suppress NumPackagesIncrementallySkipped display if the PackageWriter is modifying what gets skipped
	bool bReportIncrementalSkips = true;
	int32 ReportedNumPackagesIncrementallySkipped = DetailedCookStats::NumPackagesIncrementallySkipped;
	const ITargetPlatform* FirstTargetPlatform = PlatformManager->GetSessionPlatforms().IsEmpty() ? nullptr :
		PlatformManager->GetSessionPlatforms()[0];
	if (FirstTargetPlatform)
	{
		if (FindOrCreateSaveContext(FirstTargetPlatform).PackageWriterCapabilities.bOverridesPackageModificationStatus)
		{
			bReportIncrementalSkips = false;
			ReportedNumPackagesIncrementallySkipped = 0;
		}
	}
	int32 ReportedNumCooked = PackageDatas->GetNumCooked(ECookResult::Succeeded)
		- ReportedNumPackagesIncrementallySkipped - PackageDataFromOtherCooksNum;
	int32 ReportedTotalPackages = PackageDatas->GetNumCooked()
		- PackageDatas->GetNumCooked(ECookResult::NeverCookPlaceholder) - PackageDataFromOtherCooksNum;

	const FPlatformMemoryStats MemStats = FPlatformMemory::GetStats();
	UE_LOGF(LogCook, Display, "Peak Used virtual %llu MiB Peak Used physical %llu MiB", MemStats.PeakUsedVirtual / 1024 / 1024, MemStats.PeakUsedPhysical / 1024 / 1024);

	COOK_STAT(UE_LOGF(LogCook, Display,
		"Packages Cooked: %d,%ls Packages Skipped by Platform: %d, Total Packages: %d",
		ReportedNumCooked,
		(bReportIncrementalSkips
			? *FString::Printf(TEXT(" Packages Incrementally Skipped: %d,"), ReportedNumPackagesIncrementallySkipped)
			: TEXT("")),
		PackageDatas->GetNumCooked(ECookResult::Failed),
		ReportedTotalPackages
	));
}

void FCookDirector::PrintDetailedCookStats()
{
	CallArtifacts(*this, &ICookArtifact::PrintDetailedCookStats);

	COOK_STAT(
		{
			double Now = FPlatformTime::Seconds();
			if (DetailedCookStats::CookStartTime <= 0.)
			{
				DetailedCookStats::CookStartTime = GStartTime;
			}
			DetailedCookStats::CookWallTimeSec = Now - GStartTime - DetailedCookStats::WaitOnCommandFileTimeSec;
			DetailedCookStats::StartupWallTimeSec = DetailedCookStats::CookStartTime - GStartTime;
			DetailedCookStats::SendLogCookStats(*this);
		});
}

TMap<FName, TSet<FName>> FCookDirector::BuildMapDependencyGraph(const ITargetPlatform* TargetPlatform)
{
	TMap<FName, TSet<FName>> MapDependencyGraph;

	TArray<FPackageData*> PlatformCookedPackages;
	TArray<FPackageData*> FailedPackages;
	PackageDatas->GetCommittedPackagesForPlatform(TargetPlatform, PlatformCookedPackages, FailedPackages);

	// assign chunks for all the map packages
	for (const FPackageData* const CookedPackage : PlatformCookedPackages)
	{
		FName Name = CookedPackage->GetPackageName();

		if (!ContainsMap(Name))
		{
			continue;
		}

		TSet<FName> DependentPackages;
		TSet<FName> Roots; 

		Roots.Add(Name);

		GetDependentPackages(Roots, DependentPackages);

		MapDependencyGraph.Add(Name, DependentPackages);
	}
	return MapDependencyGraph;
}

void FCookDirector::WriteMapDependencyGraph(const ITargetPlatform* TargetPlatform, TMap<FName, TSet<FName>>& MapDependencyGraph)
{
	FString MapDependencyGraphFile = FPaths::ProjectDir() / TEXT("MapDependencyGraph.json");
	// dump dependency graph. 
	FString DependencyString;
	DependencyString += "{";
	for (auto& Ele : MapDependencyGraph)
	{
		TSet<FName>& Deps = Ele.Value;
		FName MapName = Ele.Key;
		DependencyString += TEXT("\t\"") + MapName.ToString() + TEXT("\" : \n\t[\n ");
		for (FName& Val : Deps)
		{
			DependencyString += TEXT("\t\t\"") + Val.ToString() + TEXT("\",\n");
		}
		DependencyString.RemoveFromEnd(TEXT(",\n"));
		DependencyString += TEXT("\n\t],\n");
	}
	DependencyString.RemoveFromEnd(TEXT(",\n"));
	DependencyString += "\n}";

	FString CookedMapDependencyGraphFilePlatform = ConvertToFullSandboxPath(MapDependencyGraphFile, true).Replace(TEXT("[Platform]"), *TargetPlatform->PlatformName());
	FFileHelper::SaveStringToFile(DependencyString, *CookedMapDependencyGraphFilePlatform, FFileHelper::EEncodingOptions::ForceUnicode);
}

void FCookDirector::GenerateCachedEditorThumbnails()
{
	UE_SCOPED_HIERARCHICAL_COOKTIMER(GenerateCachedEditorThumbnails);
	for (const ITargetPlatform* Platform : PlatformManager->GetSessionPlatforms())
	{
		// CachedEditorThumbnails only make sense for data used in the editor
		if (Platform->PlatformName() != TEXT("WindowsClient"))
		{
			continue;
		}

		const FString CachedEditorThumbnailsFilename = GetSandboxCachedEditorThumbnailsFilename();
		UE_LOGF(LogCook, Display, "Generating %ls", *CachedEditorThumbnailsFilename);

		// Gather public assets
		// We don't need thumbnails for private assets because they aren't visible in the editor
		TArray<FAssetData> PublicAssets;
		{
			TArray<FPackageData*> CookedPackages;
			{
				TArray<FPackageData*> FailedPackages;
				PackageDatas->GetCommittedPackagesForPlatform(Platform, CookedPackages, FailedPackages);
			}

			for (const FPackageData* const CookedPackage : CookedPackages)
			{
				if (CookedPackage->GetWasCookedThisSession())
				{
					TArray<FAssetData> Assets;
					ensure(AssetRegistry->GetAssetsByPackageName(CookedPackage->GetPackageName(), Assets, /*bIncludeOnlyDiskAssets=*/true));

					for (FAssetData& Asset : Assets)
					{
						if (Asset.GetAssetAccessSpecifier() != EAssetAccessSpecifier::Private)
						{
							UE_LOGF(LogCook, Verbose, "Adding thumbnail for '%ls'", *Asset.GetObjectPathString());
							PublicAssets.Add(MoveTemp(Asset));
						}
					}
				}
			}
		}

		// Write CachedEditorThumbnails.bin file
		if (!PublicAssets.IsEmpty())
		{
			Host.SaveEditorThumbnails(CachedEditorThumbnailsFilename, PublicAssets);
		}
	}
}

void FCookDirector::QueueCancelCookByTheBook()
{
	if (IsCookByTheBookMode() && IsInSession())
	{
		QueuedCancelPollable->Trigger(*this);
	}
}

void FCookDirector::PollQueuedCancel(FTickStackData& StackData)
{
	StackData.bCookCancelled = true;
	StackData.ResultFlags |= COSR_YieldTick;
}

void FCookDirector::CancelCookByTheBook()
{
	check(IsCookByTheBookMode());
	check(IsInGameThread());
	if (IsInSession())
	{
		CancelAllQueues();
		ShutdownCookSession();
		FTickStackData StackData(MAX_flt, ETickFlags::None);
		SetIdleStatus(StackData, EIdleStatus::Done);
	} 
}

void FCookDirector::ClearAllCookedData()
{
	checkf(!IsInSession(), TEXT("We do not handle removing SessionPlatforms, so ClearAllCookedData must not be called while in a cook session"));

	// if we are going to clear the cooked packages it is conceivable that we will recook the packages which we just cooked 
	// that means it's also conceivable that we will recook the same package which currently has an outstanding async write request
	UPackage::WaitForAsyncFileWrites();

	PackageTracker->UnsolicitedCookedPackages.Empty();
	PackageDatas->ClearCookedPlatforms();
	ClearPackageStoreContexts();
}

void FCookDirector::CancelAllQueues()
{
	// Discard the external build requests, but execute any pending SchedulerCallbacks since these might have important teardowns
	TArray<FSchedulerCallback> SchedulerCallbacks;
	TArray<FFilePlatformRequest> UnusedRequests;
	WorkerRequests->DequeueAllExternal(SchedulerCallbacks, UnusedRequests);
	for (FSchedulerCallback& SchedulerCallback : SchedulerCallbacks)
	{
		SchedulerCallback();
	}

	// Remove all elements from all Queues and send them to Idle
	FPackageDataQueue& SaveQueue = PackageDatas->GetSaveQueue();
	while (!SaveQueue.IsEmpty())
	{
		DemoteToIdle(*SaveQueue.PopFrontValue(), ESendFlags::QueueAdd, ESuppressCookReason::CookCanceled);
	}
	FLoadQueue& LoadQueue = PackageDatas->GetLoadQueue();
	FRequestQueue& RequestQueue = PackageDatas->GetRequestQueue();
	TArray<FPackageData*> DatasInStatesWithTSet;
	DatasInStatesWithTSet.Reset(LoadQueue.Num()
		+ PackageDatas->GetAssignedToWorkerSet().Num()
		+ PackageDatas->GetSaveStalledSet().Num()
		+ RequestQueue.GetRestartedRequests().Num());
	for (FPackageData* PackageData : LoadQueue)
	{
		DatasInStatesWithTSet.Add(PackageData);
	}
	for (FPackageData* PackageData : PackageDatas->GetAssignedToWorkerSet())
	{
		DatasInStatesWithTSet.Add(PackageData);
	}
	for (FPackageData* PackageData : PackageDatas->GetSaveStalledSet())
	{
		DatasInStatesWithTSet.Add(PackageData);
	}
	for (TPair<FPackageData*, ESuppressCookReason>& Pair : RequestQueue.GetRestartedRequests())
	{
		DatasInStatesWithTSet.Add(Pair.Key);
	}
	for (FPackageData* PackageData : DatasInStatesWithTSet)
	{
		DemoteToIdle(*PackageData, ESendFlags::QueueAddAndRemove, ESuppressCookReason::CookCanceled);
	}
	RequestQueue.GetDiscoveryQueue().Empty();
	RequestQueue.GetBuildDependencyDiscoveryQueue().Empty();
	TRingBuffer<TUniquePtr<FRequestCluster>>& RequestClusters = RequestQueue.GetRequestClusters();
	for (TUniquePtr<FRequestCluster>& RequestCluster : RequestClusters)
	{
		TArray<FPackageData*> RequestsToLoad;
		TArray<TPair<FPackageData*, ESuppressCookReason>> RequestsToDemote;
		TMap<FPackageData*, TArray<FPackageData*>> UnusedRequestGraph;
		RequestCluster->ClearAndDetachOwnedPackageDatas(RequestsToLoad, RequestsToDemote, UnusedRequestGraph);
		for (FPackageData* PackageData : RequestsToLoad)
		{
			DemoteToIdle(*PackageData, ESendFlags::QueueAdd, ESuppressCookReason::CookCanceled);
		}
		for (TPair<FPackageData*, ESuppressCookReason>& Pair : RequestsToDemote)
		{
			DemoteToIdle(*Pair.Key, ESendFlags::QueueAdd, ESuppressCookReason::CookCanceled);
		}
	}
	RequestClusters.Empty();

	while (!RequestQueue.IsReadyRequestsEmpty())
	{
		DemoteToIdle(*RequestQueue.PopReadyRequest(), ESendFlags::QueueAdd, ESuppressCookReason::CookCanceled);
	}

	SetLoadBusy(false);
	SetSaveBusy(false, 0);
}


void FCookDirector::ClearPlatformCookedData(const ITargetPlatform* TargetPlatform)
{
	if (!TargetPlatform)
	{
		return;
	}
	if (!SandboxFile)
	{
		// We cannot get the PackageWriter without it, and we do not have anything to clear if it has not been created
		return;
	}
	ResetCook({ TPair<const ITargetPlatform*,bool>{TargetPlatform, true /* bResetResults */}});

	FindOrCreatePackageWriter(TargetPlatform).RemoveCookedPackages();
}

void FCookDirector::ResetCook(TConstArrayView<TPair<const ITargetPlatform*, bool>> TargetPlatforms)
{
	PackageDatas->LockAndEnumeratePackageDatas([TargetPlatforms](FPackageData* PackageData)
	{
		PackageData->FindOrAddPlatformData(CookerLoadingPlatformKey).ResetExploration(EReachability::All);

		for (const TPair<const ITargetPlatform*, bool>& Pair : TargetPlatforms)
		{
			const ITargetPlatform* TargetPlatform = Pair.Key;
			FPackagePlatformData* PlatformData = PackageData->FindPlatformData(TargetPlatform);
			if (PlatformData)
			{
				bool bResetResults = Pair.Value;
				PlatformData->ResetExploration(EReachability::All);
				if (bResetResults)
				{
					PackageData->ClearCookResults(TargetPlatform);
				}
			}
		}

		PackageData->SetSuppressCookReason(ESuppressCookReason::NotSuppressed);
		PackageData->SetLeafToRootRank(MAX_uint32);
	});

	PackageDatas->ResetLeafToRootRank();

	TArray<FName> PackageNames;
	for (const TPair<const ITargetPlatform*, bool>& Pair : TargetPlatforms)
	{
		const ITargetPlatform* TargetPlatform = Pair.Key;
		bool bResetResults = Pair.Value;
		if (bResetResults)
		{
			PackageNames.Reset();
			PackageTracker->UnsolicitedCookedPackages.GetPackagesForPlatformAndRemove(TargetPlatform, PackageNames);
		}
	}
}

void FCookDirector::ClearCachedCookedPlatformDataForPlatform(const ITargetPlatform* TargetPlatform)
{
	if (TargetPlatform)
	{
		for (TObjectIterator<UObject> It; It; ++It)
		{
			It->ClearCachedCookedPlatformData(TargetPlatform);
		}
	}
}

void FCookDirector::CreateSandboxFile(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(CreateSandboxFile);
	// Output directory override. This directory depends on whether we are cooking dlc, so we cannot
	// create the sandbox until after StartCookByTheBook or StartCookOnTheFly
	FString OutputDirectory = GetOutputDirectoryOverride(BeginContext);
	check(!OutputDirectory.IsEmpty());
	check((SandboxFile == nullptr) == SandboxFileOutputDirectory.IsEmpty());

	if (SandboxFile)
	{
		if (SandboxFileOutputDirectory == OutputDirectory)
		{
			return;
		}
		ClearAllCookedData(); // Does not delete files on disk, only deletes in-memory data
		SandboxFile.Reset();
	}

	// Filename lookups in the cooker must Use this SandboxFile to do path conversion to properly handle sandbox paths
	// (outside of standard paths in particular).
	SandboxFile.Reset(new FCookSandbox(OutputDirectory, PluginsToRemap));
	SandboxFileOutputDirectory = OutputDirectory;

}

void FCookDirector::LoadBeginCookConfigSettings(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(LoadBeginCookConfigSettings);
	FBeginCookConfigSettings Settings;
	WorkerRequests->GetBeginCookConfigSettings(*this, BeginContext, Settings);
	SetBeginCookConfigSettings(BeginContext, MoveTemp(Settings));
}

struct FDependencyTrackingConfigParser
{
	void Parse();

	// Input parameters
	bool bInIssueLogs = false;
	TOptional<bool> bInUsingZenStore;

	// Output environment settings
	bool bOutDependencyTrackingEnabled = true;
};

void FDependencyTrackingConfigParser::Parse()
{
	// TODO: Parse bIsUsingZenStore in this function from config and commandline, so that we can have a more accurate result
	// for bDependencyTrackingEnabled for callers that don't know the value of bInUsingZenStore.
	if (bInUsingZenStore.IsSet() && !*bInUsingZenStore)
	{
		// Incremental cook uses TargetDomain storage of dependencies which is only implemented in ZenStore
		UE_CLOGF(bInIssueLogs, LogCook, Display,
			"INCREMENTAL COOK DEPENDENCIES: Disabled. Incremental Cook Dependencies are disabled because the cooker is not using ZenStore, "
			"and we do not yet support storage of Incremental Cook dependency data with loose cooked packages. "
			"Every cook will be a full cook.");
		bOutDependencyTrackingEnabled = false;
		return;
	}

	bOutDependencyTrackingEnabled = true;
	FParse::Bool(FCommandLine::Get(), TEXT("-Cook.DependencyTracking="), bOutDependencyTrackingEnabled);
	if (bOutDependencyTrackingEnabled)
	{
		UE_CLOGF(bInIssueLogs, LogCook, Display, "INCREMENTAL COOK DEPENDENCIES: Enabled.");
	}
	else
	{
		UE_CLOGF(bInIssueLogs, LogCook, Display,
			"INCREMENTAL COOK DEPENDENCIES: Disabled. Incremental Cook Dependencies are disabled by -Cook.DependencyTracking=false. "
			"Every cook will be a full cook.");
	}
}
bool IsDependencyTrackingEnabled()
{
	FDependencyTrackingConfigParser Parser;
	Parser.Parse();
	return Parser.bOutDependencyTrackingEnabled;
}

void FBeginCookConfigSettings::LoadLocal(FBeginCookContext& BeginContext)
{
	FDependencyTrackingConfigParser Parser;
	Parser.bInIssueLogs= true;
	Parser.bInUsingZenStore.Emplace(BeginContext.Cooker.HasOplogAttachments());
	Parser.Parse();
	bDependencyTrackingEnabled = Parser.bOutDependencyTrackingEnabled;

	const TCHAR* CommandLine = FCommandLine::Get();
	bCookIncrementalAllowAllClasses = FParse::Param(CommandLine, TEXT("CookIncrementalAllowAllClasses"));

	LoadNeverCookLocal(BeginContext);

	// LoadRequiredReachability must come after FDependencyTrackingConfigParser assignments above, those fields
	// are used for validation.
	LoadRequiredReachabilityLocal(BeginContext);

	LoadCookImportsCheckerEnabledLocal(BeginContext);

	for (const ITargetPlatform* TargetPlatform : BeginContext.TargetPlatforms)
	{
		FConfigFile PlatformEngineIni;
		FConfigCacheIni::LoadLocalIniFile(PlatformEngineIni, TEXT("Engine"), true, *TargetPlatform->IniPlatformName());

		bool bLegacyBulkDataOffsets = false;
		PlatformEngineIni.GetBool(TEXT("Core.System"), TEXT("LegacyBulkDataOffsets"), bLegacyBulkDataOffsets);
		if (bLegacyBulkDataOffsets)
		{
			UE_LOGF(LogCook, Warning, "Engine.ini:[Core.System]:LegacyBulkDataOffsets is no longer supported in UE5. The intended use was to reduce patch diffs, but UE5 changed cooked bytes in every package for other reasons, so removing support for this flag does not cause additional patch diffs.");
		}
	}
}

void FCookDirector::SetBeginCookConfigSettings(FBeginCookContext& BeginContext, FBeginCookConfigSettings&& Settings)
{
	RequiredReachability = Settings.RequiredReachability;
	bDependencyTrackingEnabled = Settings.bDependencyTrackingEnabled;
	if (RuntimeDependencyCache) // Null on CookWorkers
	{
		RuntimeDependencyCache->SetKeepEntries(Settings.bKeepRuntimeDependencyCache);
	}
	bCookIncrementalAllowAllClasses = Settings.bCookIncrementalAllowAllClasses;
	bRuntimeDependenciesDebug = Settings.bRuntimeDependenciesDebug;
	FGenerationHelper::SetBeginCookConfigSettings();
	SetNeverCookPackageConfigSettings(BeginContext, Settings);
	WarnAboutUnappliedTargetCustomConfigs(BeginContext.TargetPlatforms);
	CVarControl::UpdateCVars(BeginContext, OverrideDeviceProfileName, OverrideCookCVarControl);

	bCookImportsCheckerEnabled = Settings.bCookImportsCheckerEnabled;

	DiffModeHelper->Initialize();
}

void FBeginCookConfigSettings::LoadCookImportsCheckerEnabledLocal(FBeginCookContext& BeginContext)
{
	FCookDirector& Cooker = BeginContext.Cooker;
	Cooker.DiffModeHelper->Initialize();

	// True by default if available, can be disabled from commandline.
	bool bCookImportsCheckerAvailable = !Cooker.bCookFilter && !Cooker.DiffModeHelper->IsDiffModeActive()
		&& Cooker.IsCoordinatorCookByTheBook();
	if (FParse::Param(FCommandLine::Get(), TEXT("DisableEDLCookChecker")))
	{
		// Legacy alias for -Cook.ImportsChecker=false.
		bCookImportsCheckerEnabled = false;
	}
	else if (FParse::Bool(FCommandLine::Get(), TEXT("-Cook.ImportsChecker="), bCookImportsCheckerEnabled))
	{
		if (bCookImportsCheckerEnabled && !bCookImportsCheckerAvailable)
		{
			UE_LOGF(LogCook, Error,
				"-Cook.ImportsChecker=true was requested, but it is not available. "
				"bCookFilter=%d, IsDiffModeActive=%d, IsCoordinatorCookByTheBook=%d.",
				(int32)Cooker.bCookFilter, (int32)Cooker.DiffModeHelper->IsDiffModeActive(),
				(int32)Cooker.IsCoordinatorCookByTheBook());
			bCookImportsCheckerEnabled = false;
		}
	}
	else
	{
		bCookImportsCheckerEnabled = bCookImportsCheckerAvailable;
	}
}

void FBeginCookConfigSettings::LoadNeverCookLocal(FBeginCookContext& BeginContext)
{
	NeverCookPackageList.Reset();
	PlatformSpecificNeverCookPackages.Reset();

	TArrayView<const FString> ExtraNeverCookDirectories;
	if (BeginContext.StartupOptions)
	{
		ExtraNeverCookDirectories = BeginContext.StartupOptions->NeverCookDirectories;
	}
	for (FName NeverCookPackage : BeginContext.Cooker.GetNeverCookPackageNames(ExtraNeverCookDirectories))
	{
		NeverCookPackageList.Add(NeverCookPackage);
	}

	// use temp list of UBT platform strings to discover PlatformSpecificNeverCookPackages
	if (BeginContext.TargetPlatforms.Num())
	{
		TArray<FString> UBTPlatformStrings;
		UBTPlatformStrings.Reserve(BeginContext.TargetPlatforms.Num());
		for (const ITargetPlatform* Platform : BeginContext.TargetPlatforms)
		{
			FString UBTPlatformName;
			Platform->GetPlatformInfo().UBTPlatformName.ToString(UBTPlatformName);
			UBTPlatformStrings.Emplace(MoveTemp(UBTPlatformName));
		}

		BeginContext.Cooker.DiscoverPlatformSpecificNeverCookPackages(BeginContext.TargetPlatforms, UBTPlatformStrings, *this);
	}
}

void FCookDirector::SetNeverCookPackageConfigSettings(FBeginCookContext& BeginContext, FBeginCookConfigSettings& Settings)
{
	FThreadSafeSet<FName>& NeverCookPackageList = PackageTracker->NeverCookPackageList;
	NeverCookPackageList.Empty();
	for (FName PackageName : Settings.NeverCookPackageList)
	{
		NeverCookPackageList.Add(PackageName);
	}
	PackageTracker->PlatformSpecificNeverCookPackages = MoveTemp(Settings.PlatformSpecificNeverCookPackages);
}

void FCookDirector::LoadBeginCookIncrementalFlags(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(LoadBeginCookIncrementalFlags);
	WorkerRequests->GetBeginCookIncrementalFlags(*this, BeginContext);
}

void FCookDirector::LoadBeginCookIncrementalFlagsLocal(FBeginCookContext& BeginContext)
{
	const TCHAR* CommandLine = FCommandLine::Get();
	const bool bIsDiffOnly = FParse::Param(CommandLine, TEXT("DIFFONLY"));
	// When running with incrementalvalidate without allowwrite, we have a contract with our user that
	// we will not wipe their state, even if we find that an incremental build is not normally allowed.
	// Abort the cook in that case instead.
	const bool bFullBuildAllowed = DiffModeHelper->IsFullBuildAllowed();

	bool bDefaultIncremental = true;
	GConfig->GetBool(TEXT("CookSettings"), TEXT("CookIncrementalDefaultIncremental"), bDefaultIncremental, GEditorIni);

	bool bForceRecook = !bDefaultIncremental;
	bool bForceRecookCommandLineArgPresent = false;
	FString Text;
	// -Iterate and -Iterative are aliases of -CookIncremental.
	for (const TCHAR* IncrementalSwitch : { TEXT("CookIncremental"), TEXT("Iterate"), TEXT("Iterative") })
	{
		if (FParse::Param(CommandLine, IncrementalSwitch))
		{
			bForceRecook = false;
			bForceRecookCommandLineArgPresent = true;
		}
		if (FParse::Value(CommandLine, *WriteToString<32>(TEXT("-"), IncrementalSwitch, TEXT("=")), Text))
		{
			bool bValue = true;
			LexFromString(bValue, Text);
			bForceRecook = !bValue;
			bForceRecookCommandLineArgPresent = true;
		}
	}
	if (FParse::Param(CommandLine, TEXT("fullcook")) || FParse::Param(CommandLine, TEXT("forcerecook")))
	{
		bForceRecook = true;
		bForceRecookCommandLineArgPresent = true;
	}
	ForceRecookPackages.Empty();
	if (FParse::Value(CommandLine, TEXT("-forcerecook="), Text, false /* bShouldStopOnSeparator */))
	{
		TArray<FStringView, TInlineAllocator<4>> ForceRecookTokens;
		UE::String::ParseTokensMultiple(Text, GetCommandLineDelimiterChars(), ForceRecookTokens,
			UE::String::EParseTokensOptions::SkipEmpty | UE::String::EParseTokensOptions::Trim);
		if (ForceRecookTokens.IsEmpty())
		{
			UE_LOGF(LogCook, Fatal,
				"Invalid commandline argument: \"-ForceRecook=\". -ForceRecook must be given a value or must be provided without an equals as shorthand for -ForceRecook=true.");
		}
		bool bForceRecookPackagesSpecified = false;
		for (FStringView Token : ForceRecookTokens)
		{
			bool bTokenValue = false;
			if (TryParseBool(Token, bTokenValue))
			{
				if (ForceRecookTokens.Num() > 1)
				{
					UE_LOGF(LogCook, Fatal,
						"-ForceRecook=%ls looks like a multiple value assignment of forcerecook values (to e.g. force the recook of specified packages). "
						"%.*ls was interpreted as a boolean value. Boolean value settings must not be provided when multiple values are provided to -ForceRecook=.",
						*Text, Token.Len(), Token.GetData());
				}
				bForceRecook = bTokenValue;
				bForceRecookCommandLineArgPresent = true;
			}
			else if (Token == TEXTVIEW("CommandLine") || Token == TEXTVIEW("<CommandLine>"))
			{
				UE_LOGF(LogCook, Display,
					"-ForceRecook=CommandLine was specified. All -package= and -map= package inputs on commandline will be force recooked.");
				BeginContext.bForceRecookCommandLinePackages = true;
				bForceRecookPackagesSpecified = true;
			}
			else
			{
				TStringBuilder<256> LongPackageName;
				FPackageData* PackageData = nullptr;
				if (FPackageName::TryConvertFilenameToLongPackageName(Token, LongPackageName))
				{
					PackageData = PackageDatas->TryAddPackageDataByPackageName(FName(LongPackageName.ToView()));
				}
				if (PackageData)
				{
					ForceRecookPackages.Add(PackageData->GetPackageName());
					bForceRecookPackagesSpecified = true;
				}
				else
				{
					UE_LOGF(LogCook, Fatal,
						"Unrecognized token '%.*ls' passed to -ForceRecook=%ls. Valid values are true|false|CommandLine|<LongPackageName>|<PackageFileName>, with multiple values separated by '+'.",
						Token.Len(), Token.GetData(), *Text);
				}
			}
		}
		if (bForceRecookPackagesSpecified)
		{
			// Requesting a recook of specific packages implies an incremental cook of all other packages.
			bForceRecook = false;
			bForceRecookCommandLineArgPresent = true;
		}
	}
	ForceRecookChance = 0.f;
	if (FParse::Value(CommandLine, TEXT("-cook.debug.forcerecookchance="), ForceRecookChance))
	{
		ForceRecookChance = FMath::Clamp(ForceRecookChance, 0.f, 1.f);
	}

	const bool bIncrementalRequested = !bForceRecook;

	for (FBeginCookContextPlatform& PlatformContext : BeginContext.PlatformContexts)
	{
		const ITargetPlatform* TargetPlatform = PlatformContext.TargetPlatform;
		FPlatformData* PlatformData = PlatformContext.PlatformData;
		for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
		{
			FCookArtifactsCurrentSettings& CurrentSettings
				= PlatformContext.CookArtifactsCurrentSettings.FindOrAdd(Artifact.GetReference());
			CurrentSettings.Settings = Artifact->CalculateCurrentSettings(*this, TargetPlatform);
		}
		PlatformContext.bHasMemoryResults = PlatformData->bIsSandboxInitialized;

		if (bIsDiffOnly || CookByTheBookOptions->bCookList)
		{
			if (bIsDiffOnly)
			{
				UE_LOGF(LogCook, Display,
					"INCREMENTAL COOK: cooking incrementally due to -DiffOnly flag. Keeping previously cooked packages for platform %ls and cooking into memory buffers.",
					*TargetPlatform->PlatformName());
			}
			else
			{
				UE_LOGF(LogCook, Display,
					"READ-ONLY COOK: -CookList was specified. Keeping previously cooked packages for platform %ls and listing packages without saving them.",
					*TargetPlatform->PlatformName());
			}
			// When looking for deterministic cooking differences in cooked packages, don't delete the packages on disk.
			// A cooklist likewise must not modify the previous output.
			PlatformContext.bFullBuild = false;
			PlatformContext.bAllowIncrementalResults = false;
			PlatformContext.bClearMemoryResults = true;
			PlatformContext.bPopulateMemoryResultsFromDiskResults = false;
		}
		else
		{
			bool bIncrementalAllowed = true;
			if (!bIncrementalRequested && !PlatformData->bIsSandboxInitialized)
			{
				if (!bDefaultIncremental && !bForceRecookCommandLineArgPresent)
				{
					UE_LOGF(LogCook, Display,
						"FULL COOK: Incremental Cooks are disabled by default in Editor.ini:[CookSettings]:CookIncrementalDefaultIncremental=false, and commandline did not specify -forcerecook=false. "
						"Deleting previously cooked packages for platform %ls and recooking all packages discovered in the current cook.",
						*TargetPlatform->PlatformName());
				}
				else
				{
					UE_LOGF(LogCook, Display,
						"FULL COOK: -forcerecook=true (or an equivalent) was specified. Deleting previously cooked packages for platform %ls and recooking all packages discovered in the current cook.",
						*TargetPlatform->PlatformName());
				}
				bIncrementalAllowed = false;
			}

			if (bIncrementalAllowed && !bDependencyTrackingEnabled)
			{
				UE_LOGF(LogCook, Display,
					"FULL COOK: -cookincremental was specified, but Incremental Cook Dependencies are disabled and so cookincremental is not supported. Deleting previously cooked packages for platform %ls and recooking all packages discovered in the current cook.",
					*TargetPlatform->PlatformName());
				bIncrementalAllowed = false;
			}

			if (bIncrementalAllowed)
			{
				UE::ConfigAccessTracking::FIgnoreScope IgnoreScope;
				for (const TRefCountPtr<ICookArtifact>& Artifact: CookArtifacts)
				{
					FString ArtifactName = Artifact->GetArtifactName();
					FConfigFile Previous = LoadCookSettings(TargetPlatform, ArtifactName);
					FCookArtifactsCurrentSettings& Current
						= PlatformContext.CookArtifactsCurrentSettings.FindChecked(Artifact.GetReference());
					FString PreviousFileName = GetCookSettingsFileName(TargetPlatform, ArtifactName);

					Artifact::FCompareSettingsContext Context(*this,
						FindOrCreateCookArtifactReader(TargetPlatform),
						Previous, Current.Settings, PreviousFileName);
					Context.TargetPlatform = TargetPlatform;
					Artifact->CompareSettings(Context);

					Current.bRequestInvalidate = Context.IsRequestInvalidate();
					if (!Context.IsRequestFullRecook())
					{
						continue;
					}

					UE_LOGF(LogCook, Display,
						"FULL COOK: -cookincremental was specified, but %ls settings have changed and all previously cooked packages are invalidated. Deleting previously cooked packages for platform %ls and recooking all packages discovered in the current cook.",
						*ArtifactName, *TargetPlatform->PlatformName());
					bIncrementalAllowed = false;
					break;
				}
			}

			if (bIncrementalAllowed)
			{
				UE_LOGF(LogCook, Display,
					"INCREMENTAL COOK: Global settings are still valid. Keeping previously cooked packages for platform %ls and cooking only packages that have been modified.",
					*TargetPlatform->PlatformName());
				PlatformContext.bFullBuild = false;
				PlatformContext.bAllowIncrementalResults = true;
				PlatformContext.bClearMemoryResults = false;
				PlatformContext.bPopulateMemoryResultsFromDiskResults = !PlatformContext.bHasMemoryResults;
			}
			else
			{
				PlatformContext.bFullBuild = true;
				PlatformContext.bAllowIncrementalResults = false;
				PlatformContext.bClearMemoryResults = true;
				PlatformContext.bPopulateMemoryResultsFromDiskResults = false;
			}
		}
		PlatformData->bFullBuild = PlatformContext.bFullBuild;
		PlatformData->bAllowIncrementalResults = PlatformContext.bAllowIncrementalResults;
		PlatformData->bOwnsOplog = PlatformContext.bOwnsOplog;

		COOK_STAT(DetailedCookStats::IsIncrementalCook = IsIncremental());
		
		if (PlatformData->bFullBuild && !bFullBuildAllowed)
		{
			UE_LOGF(LogCook, Fatal,
				"INCREMENTAL COOK: A diffonly cook mode was specified (-diffonly or -incrementalvalidate), "
				"and we guarantee state will not be wiped. But an incremental cook was found to not be possible (see logs above). Aborting the cook.");
		}
	}
}

void FBeginCookConfigSettings::LoadRequiredReachabilityLocal(FBeginCookContext& BeginContext)
{
	const TCHAR* CommandLine = FCommandLine::Get();
	ERequiredReachability ParsedRequiredReachability = ERequiredReachability::Count;
	FString ParamText;
	if (FParse::Value(CommandLine, TEXT("-Cook.RequiredReachability="), ParamText))
	{
		if (!TryParseRequiredReachability(ParamText, ParsedRequiredReachability))
		{
			UE_LOGF(LogCook, Error,
				"Invalid commandline argument for -Cook.RequiredReachability=%ls. Valid values are:%ls",
				*ParamText, GetRequiredReachabilityValidValuesDisplayText());
		}
	}
	if (ParsedRequiredReachability == ERequiredReachability::Count)
	{
		bool bSkipOnlyEditorOnly = false;
		bool bSkipOnlyEditorOnlyParamExists = false;
		ParseBoolParamOrValue(CommandLine, TEXT("SkipOnlyEditorOnly"), bSkipOnlyEditorOnly, &bSkipOnlyEditorOnlyParamExists);
		if (bSkipOnlyEditorOnlyParamExists)
		{
			UE_LOGF(LogCook, Warning,
				"-SkipOnlyEditorOnly=false is no longer fully supported; its behavior has changed, see the 6.0 release notes. "
				"The remaining functionality is activated by -Cook.RequiredReachability=Editor, and includes only the ability to follow declared editoronly references. "
				"Unexpected loads are no longer added to the cook. Change your commandline argument -Cook.RequiredReachability=<Value>. "
				"<Value> is Editor for the remaining functionality of SkipOnlyEditorOnly=false or UsedInGame for SkipOnlyEditorOnly=true.");
			if (!bSkipOnlyEditorOnly)
			{
				ParsedRequiredReachability = ERequiredReachability::Editor;
			}
		}
	}
	if (ParsedRequiredReachability == ERequiredReachability::Count)
	{
		if (GConfig->GetString(TEXT("CookSettings"), TEXT("RequiredReachability"), ParamText, GEditorIni))
		{
			if (!TryParseRequiredReachability(ParamText, ParsedRequiredReachability))
			{
				UE_LOGF(LogCook, Error,
					"Invalid config value Editor.ini:[CookSettings]:RequiredReachability=%ls. Valid values are:%ls",
					*ParamText, GetRequiredReachabilityValidValuesDisplayText());
			}
		}
	}
	if (ParsedRequiredReachability == ERequiredReachability::Count)
	{
		bool bSkipOnlyEditorOnly = false;
		if (GConfig->GetBool(TEXT("CookSettings"), TEXT("SkipOnlyEditorOnly"), bSkipOnlyEditorOnly, GEditorIni))
		{
			UE_LOGF(LogCook, Warning,
				"Editor.ini:[CookSettings]:SkipOnlyEditorOnly=false is no longer fully supported; its behavior has changed, see the 6.0 release notes. "
				"The remaining functionality is activated by Editor.ini:[CookSettings]:RequiredReachability=Editor and includes only the ability to follow declared editoronly references. "
				"Unexpected loads are no longer added to the cook. Change your Editor.ini:[CookSettings]:SkipOnlyEditorOnly=false setting to RequiredReachability=<Value>. "
				"<Value> is Editor for the remaining functionality of SkipOnlyEditorOnly=false or UsedInGame for SkipOnlyEditorOnly=true.");
			if (!bSkipOnlyEditorOnly)
			{
				ParsedRequiredReachability = ERequiredReachability::Editor;
			}
		}
	}
	if (ParsedRequiredReachability == ERequiredReachability::Count)
	{
		ParsedRequiredReachability = BeginContext.Cooker.RequiredReachability; // Take the default from FCookDirector's header.
	}
	bool bParsedRuntimeDependenciesDebug = FParse::Param(CommandLine, TEXT("Cook.Diagnostic.TargetPlatformReachability"));
	if (bParsedRuntimeDependenciesDebug)
	{
		ParsedRequiredReachability = ERequiredReachability::TargetPlatform;
	}

	if (ParsedRequiredReachability != ERequiredReachability::TargetPlatform)
	{
		// Nothing further to validate.
	}
	else if (!bDependencyTrackingEnabled)
	{
		UE_LOGF(LogCook, Display,
			"Cook.RequiredReachability downgraded to UsedInGame because dependency tracking is not enabled.");
		ParsedRequiredReachability = ERequiredReachability::UsedInGame;
	}
	else if (BeginContext.Cooker.bSkipSave)
	{
		UE_LOGF(LogCook, Display,
			"Cook.RequiredReachability downgraded to UsedInGame because -SkipSave is enabled.");
		ParsedRequiredReachability = ERequiredReachability::UsedInGame;
	}
	else if (BeginContext.Cooker.IsCookOnTheFlyMode())
	{
		UE_LOGF(LogCook, Display,
			"Cook.RequiredReachability downgraded to UsedInGame because the cooker is running in CookOnTheFly mode.");
		ParsedRequiredReachability = ERequiredReachability::UsedInGame;
	}
	if (ParsedRequiredReachability != ERequiredReachability::TargetPlatform && bParsedRuntimeDependenciesDebug)
	{
		bParsedRuntimeDependenciesDebug = false;
		UE_LOGF(LogCook, Fatal,
			"-Cook.Diagnostic.TargetPlatformReachability can not be enabled because TargetPlatform RequiredReachability is not available. Terminating the cook.");
	}
	RequiredReachability = ParsedRequiredReachability;
	bRuntimeDependenciesDebug = bParsedRuntimeDependenciesDebug;

	UE_LOGF(LogCook, Display, "Cook.RequiredReachability = %ls", LexToString(RequiredReachability));
	if (bRuntimeDependenciesDebug)
	{
		UE_LOGF(LogCook, Display, "-Cook.Diagnostic.TargetPlatformReachability is enabled; diagnostics will be written for where TargetPlatform reachability differs from UsedInGame.");
	}

	bKeepRuntimeDependencyCache = FParse::Param(CommandLine, TEXT("Cook.KeepRuntimeDependencyCache"));
	FParse::Bool(CommandLine, TEXT("-Cook.KeepRuntimeDependencyCache="), bKeepRuntimeDependencyCache);
	if (bKeepRuntimeDependencyCache)
	{
		UE_LOGF(LogCook, Display, "-Cook.KeepRuntimeDependencyCache is set.");
	}
}

void FCookDirector::ExpandAppliedReachabilityForPermissiveCooks(EReachability& InOutReachability)
{
	if (RequiredReachability != ERequiredReachability::TargetPlatform
		&& EnumHasAnyFlags(InOutReachability, EReachability::TargetAll))
	{
		// When running ERequiredReachability::Editor (or legacy UsedInGame) cooks, TargetStaged connections are
		// set equal to TargetCooked connections; we keep every source of references. Set both target bits if either
		// was requested.
		InOutReachability |= EReachability::TargetAll;
	}
}

void FCookDirector::BeginCookSandbox(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(BeginCookSandbox);

#if OUTPUT_COOKTIMING
	double CleanSandboxTime = 0.0;
#endif
	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER_AND_DURATION(CleanSandbox, CleanSandboxTime);
		TArray<TPair<const ITargetPlatform*, bool>, TInlineAllocator<ExpectedMaxNumPlatforms>> ResetPlatforms;
		TArray<const ITargetPlatform*, TInlineAllocator<ExpectedMaxNumPlatforms>> PopulatePlatforms;
		TArray<const ITargetPlatform*, TInlineAllocator<ExpectedMaxNumPlatforms>> AlreadyCookedPlatforms;
		for (FBeginCookContextPlatform& PlatformContext : BeginContext.PlatformContexts)
		{
			const ITargetPlatform* TargetPlatform = PlatformContext.TargetPlatform;
			FPlatformData* PlatformData = PlatformContext.PlatformData;
			FCookSavePackageContext& SavePackageContext = FindOrCreateSaveContext(TargetPlatform);
			ICookedPackageWriter& PackageWriter = *SavePackageContext.PackageWriter;
			ICookedPackageWriter::FCookInfo CookInfo;
			CookInfo.CookMode = IsCoordinatorCookOnTheFly() ? ICookedPackageWriter::FCookInfo::CookOnTheFlyMode : ICookedPackageWriter::FCookInfo::CookByTheBookMode;
			CookInfo.bFullBuild = PlatformContext.bFullBuild;
			CookInfo.bOwnsOplog = PlatformContext.bOwnsOplog;
			CookInfo.bReadOnly = SavePackageContext.PackageWriterCapabilities.bReadOnly;
			PackageWriter.Initialize(CookInfo);
			// Refresh PackageWriterCapabilities because they can change during Initialize
			SavePackageContext.RefreshCapabilities(*this);
			const bool bReadOnly = SavePackageContext.PackageWriterCapabilities.bReadOnly;

			ICookArtifactView& Reader = *SavePackageContext.ArtifactReader;
			bool bCleanBuild = CookInfo.bFullBuild && CookInfo.bOwnsOplog;
			Reader.Initialize(bCleanBuild);

			if (PlatformContext.bOwnsOplog && !bReadOnly)
			{
				check(!IsCookWorkerMode());
				checkf(SandboxFile, TEXT("Cannot begin cooking to a sandbox until after CreateSandboxFile has been called from a StartCook function."));
				// Clean the Manifest directory even on incremental cooks; it is written from scratch each time
				// But only do this if we own the output directory
				PlatformData->RegistryGenerator->CleanManifestDirectories(*SandboxFile, *this);
			}

			if (PlatformContext.bPopulateMemoryResultsFromDiskResults)
			{
				PopulatePlatforms.Add(TargetPlatform);
			}
			else if (PlatformContext.bHasMemoryResults && !PlatformContext.bClearMemoryResults)
			{
				AlreadyCookedPlatforms.Add(TargetPlatform);
			}
			bool bResetResults = PlatformContext.bHasMemoryResults && PlatformContext.bClearMemoryResults;
			ResetPlatforms.Emplace(TargetPlatform, bResetResults);
			// A read-only cook neither cleans artifacts nor records its settings: the next real cook must compare
			// against the settings of the output that is actually on disk.
			if (PlatformContext.bOwnsOplog && !bReadOnly)
			{
				check(!IsCookWorkerMode());
				for (const TRefCountPtr<ICookArtifact>& Artifact: CookArtifacts)
				{
					FCookArtifactsCurrentSettings& Current
						= PlatformContext.CookArtifactsCurrentSettings.FindChecked(Artifact.GetReference());
					FString ArtifactName = Artifact->GetArtifactName();

					if (PlatformContext.bFullBuild)
					{
						Artifact->OnFullRecook(TargetPlatform);
					}
					else if (Current.bRequestInvalidate)
					{
						UE_LOGF(LogCook, Display,
							"COOKINCREMENTAL: CLEARING ARTIFACT: -cookincremental was specified, but %ls settings have changed and the artifact is invalidated. Deleting the artifact; it will be reconstructed from the packags that cook during this session.",
							*ArtifactName);
						Artifact->OnInvalidate(TargetPlatform);
					}
					if (bDependencyTrackingEnabled || Artifact == GlobalArtifact)
					{
						SaveCookSettings(Current.Settings, TargetPlatform, ArtifactName);
					}
				}
			}

			PlatformData->bIsSandboxInitialized = true;
		}

		ResetCook(ResetPlatforms);
		if (PopulatePlatforms.Num())
		{
			PopulateCookedPackages(PopulatePlatforms);
		}
		else if (AlreadyCookedPlatforms.Num())
		{
			// Set the NumPackagesIncrementallySkipped field to include all of the already CookedPackages
			COOK_STAT(DetailedCookStats::NumPackagesIncrementallySkipped = 0);
			// TODO: Initializing NumPackagesIncrementallyModifiedByClass is not yet implemented in this path (cooking
			// multiple times in editor process) because we plan to deprecate this path soon.
			const ITargetPlatform* TargetPlatform = AlreadyCookedPlatforms[0];
			PackageDatas->LockAndEnumeratePackageDatas([TargetPlatform](FPackageData* PackageData)
			{
				if (PackageData->HasCookedPlatform(TargetPlatform, true /* bIncludeFailed */))
				{
					COOK_STAT(++DetailedCookStats::NumPackagesIncrementallySkipped);
				}
			});
		}
	}

#if OUTPUT_COOKTIMING
	FString PlatformNames;
	for (const ITargetPlatform* Target : BeginContext.TargetPlatforms)
	{
		PlatformNames += Target->PlatformName() + TEXT(" ");
	}
	PlatformNames.TrimEndInline();
	UE_LOGF(LogCook, Display, "Sandbox cleanup took %5.3f seconds for platforms %ls", CleanSandboxTime, *PlatformNames);
#endif
}

FCookSavePackageContext* FCookDirector::CreateSaveContext(const ITargetPlatform* TargetPlatform)
{
	checkf(SandboxFile, TEXT("SaveContexts cannot be created until after CreateSandboxFile has been called from a StartCook function."));

	const FString RootPathSandbox = ConvertToFullSandboxPath(FPaths::RootDir(), true);
	const FString PlatformString = TargetPlatform->PlatformName();
	const FString ResolvedRootPath = RootPathSandbox.Replace(TEXT("[Platform]"), *PlatformString);
	const FString ResolvedMetadataPath = GetCookMetadataOutputFolderInternal(TargetPlatform);

	TUniquePtr<FDeterminismManager> DeterminismManager;
	TSharedPtr<ICookArtifactView> CookArtifactReader = nullptr;
	ICookedPackageWriter* PackageWriter = nullptr;
	FString WriterDebugName;
	DiffModeHelper->Initialize();
	if (bDeterminismDebug || DiffModeHelper->IsDeterminismDebug())
	{
		DeterminismManager = MakeUnique<FDeterminismManager>();
	}
	if ((bIncrementallyModifiedDiagnostics || DiffModeHelper->IsIncrementallyModifiedDiagnostics())
		&& !IncrementallyModifiedDiagnostics
		&& !IsCookWorkerMode())
	{
		IncrementallyModifiedDiagnostics = MakeUnique<FIncrementallyModifiedDiagnostics>();
	}

	if (Environment.CreatePackageWriter)
	{
		CookArtifactReader = SharedLooseFilesCookArtifactReader;
		PackageWriter = Environment.CreatePackageWriter(TargetPlatform);
		PackageWriter->SetCooker(this);
		WriterDebugName = TEXT("Environment");
	}
	else if (IsUsingZenStore())
	{
		TSharedRef<FLayeredCookArtifactView> LayeredReader = MakeShared<FLayeredCookArtifactView>();
		TSharedRef<FZenCookArtifactView> ZenReader = MakeShared<FZenCookArtifactView>(ResolvedRootPath, ResolvedMetadataPath, TargetPlatform);
		LayeredReader->AddLayer(SharedLooseFilesCookArtifactReader.ToSharedRef());
		LayeredReader->AddLayer(ZenReader);
		AllContextArtifactReader->AddLayer(ZenReader);
		CookArtifactReader = LayeredReader;
		FZenStoreWriter* ZenWriter = new FZenStoreWriter(ResolvedRootPath, ResolvedMetadataPath, TargetPlatform, LayeredReader);
		ZenWriter->SetCooker(this);
		if (!IsCookWorkerMode())
		{
			// Commits are tracked with this subscriber only on the coordinator; CookWorkers track and wait for their
			// commits via a call to FPackageWriterMPCollector.ClientTickPackage -> WriteMPCookMessageForPackage in 
			// FCookWorkerClient.ReportPackageMessage.
			ZenWriter->OnCommit().AddLambda([this](const UE::PackageStoreWriter::FCommitEventArgs& EventArgs)
				{
					OnOplogCommitComplete(EventArgs);
				});
		}
		// Reader InitializeConnection must come after writer InitializeConnection: it uses data written by that function,
		// and for a sharded cook it connects to the shard the coordinator establishes there.
		ZenWriter->InitializeConnection(/*bIsCookCoordinator*/ !IsCookWorkerMode());
		ZenReader->InitializeConnection();
		PackageWriter = ZenWriter;
		WriterDebugName = TEXT("ZenStore");
	}
	else
	{
		// CookWorkers use the writer that their director already validated.
		if (!IsCookWorkerMode())
		{
			bool bAllowLooseCookedPackageWriter = false;
			GConfig->GetBool(TEXT("CookSettings"), TEXT("AllowLooseCookedPackageWriter"), bAllowLooseCookedPackageWriter, GEditorIni);
			FParse::Bool(FCommandLine::Get(), TEXT("-Cook.AllowLooseCookedPackageWriter="), bAllowLooseCookedPackageWriter);
			if (!bAllowLooseCookedPackageWriter)
			{
				UE_LOGF(LogCook, Fatal,
					"This cook is configured to write loose files with LooseCookedPackageWriter rather than writing to ZenStore. "
					"LooseCookedPackageWriter is soft-deprecated and will be removed in a future release. "
					"To cook to ZenStore, remove -SkipZenStore from the commandline and either pass -ZenStore or set bUseZenStore=true and "
					"bUseIoStore=true in Game.ini:[/Script/UnrealEd.ProjectPackagingSettings]. "
					"To continue using LooseCookedPackageWriter until it is removed, set "
					"Editor.ini:[CookSettings]:AllowLooseCookedPackageWriter=true or pass -Cook.AllowLooseCookedPackageWriter=true "
					"on the commandline.");
			}
		}

		CookArtifactReader = SharedLooseFilesCookArtifactReader;
		PackageWriter = new FLooseCookedPackageWriter(ResolvedRootPath, ResolvedMetadataPath, TargetPlatform,
			GetAsyncIODelete(), *SandboxFile, SharedLooseFilesCookArtifactReader.ToSharedRef());
		PackageWriter->SetCooker(this);
		WriterDebugName = TEXT("LooseCookedPackageWriter");
	}

	DiffModeHelper->InitializePackageWriter(*this, PackageWriter, ResolvedMetadataPath, DeterminismManager.Get(), TargetPlatform);

	// Setup save package settings (i.e. validation)
	TSet<IPlugin*> EnabledPlugins;
	TArray<TSharedRef<IPlugin>> EnabledPluginRefPtrs;

	FSavePackageSettings SavePackageSettings = FSavePackageSettings::GetDefaultSettings();
	{
		// Setup Import Validation for suppressed module native classes
		TSet<FName> DisabledNativeScriptPackages;
		for (TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPlugins())
		{
			if (TargetPlatform->IsEnabledForPlugin(Plugin.Get()))
			{
				bool bExists;
				EnabledPlugins.Add(&Plugin.Get(), &bExists);
				if (!bExists)
				{
					EnabledPluginRefPtrs.Add(Plugin);
				}
			}
			else
			{
				for (const FModuleDescriptor& Module : Plugin->GetDescriptor().Modules)
				{
					DisabledNativeScriptPackages.Add(FPackageName::GetModuleScriptPackageName(Module.Name));
				}
			}
		}

		SavePackageSettings.AddExternalImportValidation([SuppressedNativeScriptPackages = MoveTemp(DisabledNativeScriptPackages), TargetPlatform, this](const FImportsValidationContext& ValidationContext)
			{
				for (const TObjectPtr<UObject>& Object : ValidationContext.Imports)
				{
					if (Object->IsNative() && SuppressedNativeScriptPackages.Contains(Object->GetPackage()->GetFName()))
					{
						FInstigator Instigator = GetInstigatorAny(ValidationContext.Package->GetFName(), EReachability::TargetAll);
						bool bIsError = true;
						if (Instigator.Category == EInstigator::StartupPackage || Instigator.Category == EInstigator::ModifyCookDelegate)
						{
							// StartupPackages might be around just because of the editor;
							// if they're not available on client, ignore them without error
							bIsError = false;
						}
						else if (Instigator.Category == EInstigator::StartupSoftObjectPath)
						{
							// Startup soft paths can come from editor-only config (Interchange pipeline stacks, for example);
							// the instigator records only the first reason, so this is an error only if a package refers to it.
							TArray<FName> Referencers;
							AssetRegistry->GetReferencers(ValidationContext.Package->GetFName(), Referencers,
								UE::AssetRegistry::EDependencyCategory::Package, UE::AssetRegistry::EDependencyQuery::Game);
							Referencers.Remove(ValidationContext.Package->GetFName());
							bIsError = !Referencers.IsEmpty();
						}

						if (Object->IsA<UClass>())
						{
							if (bIsError)
							{
								// If you receive this message in a package that you do want to cook, you can remove the object of the
								// unavailable class by overriding UObject::NeedsLoadForTargetPlatform on that class to return false.
								UE_ASSET_LOG(LogCook, Error, ValidationContext.Package, TEXT("Failed to cook %s for platform %s. It imports class %s, which is in a module that is not available on the platform."),
									*ValidationContext.Package->GetName(), *TargetPlatform->PlatformName(), *Object->GetPathName());
								return ESavePackageResult::ValidatorError;
							}
							else
							{
								UE_ASSET_LOG(LogCook, Display, ValidationContext.Package, TEXT("Skipping package %s for platform %s. It imports class %s, which is in a module that is not available on the platform."),
									*ValidationContext.Package->GetName(), *TargetPlatform->PlatformName(), *Object->GetPathName());
								return ESavePackageResult::ValidatorSuppress;
							}
						}
						else
						{
							if (bIsError)
							{
								// If you receive this message in a package that you do want to cook, you can remove the reference to the missing object
								// marking the property holding reference as editor-only, or otherwise failing to serialize it, or nulling it out during PreSave
								// and restoring it during PostSave.
								UE_ASSET_LOG(LogCook, Error, ValidationContext.Package, TEXT("Failed to cook %s for platform %s. It imports type '%s', which is in a module that is not available on the platform."),
									*ValidationContext.Package->GetName(), *TargetPlatform->PlatformName(), *Object->GetFullName());
								return ESavePackageResult::ValidatorError;
							}
							else
							{
								UE_ASSET_LOG(LogCook, Display, ValidationContext.Package, TEXT("Skipping package %s for platform %s. It imports type '%s', which is in a module that is not available on the platform."),
									*ValidationContext.Package->GetName(), *TargetPlatform->PlatformName(), *Object->GetFullName());
								return ESavePackageResult::ValidatorSuppress;
							}
						}
					}
				}
				return ESavePackageResult::Success;
			});
	}

	FCookSavePackageContext* Context = new FCookSavePackageContext(TargetPlatform, CookArtifactReader, PackageWriter, WriterDebugName, MoveTemp(SavePackageSettings),
		MoveTemp(DeterminismManager));
	Context->RefreshCapabilities(*this);
	Context->EnabledPlugins = MoveTemp(EnabledPlugins);
	Context->EnabledPluginRefPtrs = MoveTemp(EnabledPluginRefPtrs);
	return Context;

}

void FCookSavePackageContext::RefreshCapabilities(const FCookDirector& Cooker)
{
	PackageWriterCapabilities = PackageWriter->GetCookCapabilities();
	// -cooklist has no read-only writer of its own; mark the capabilities so every read-only guard applies to it.
	PackageWriterCapabilities.bReadOnly |= Cooker.CookByTheBookOptions->bCookList;
}

const TSet<IPlugin*>* FCookDirector::GetEnabledPlugins(const ITargetPlatform* TargetPlatform) const
{
	const FCookSavePackageContext* Context = FindSaveContext(TargetPlatform);
	if (Context)
	{
		return &Context->EnabledPlugins;
	}
	return nullptr;
}

ICookedPackageWriter::FCookCapabilities FCookDirector::GetCookCapabilities(const ITargetPlatform* TargetPlatform) const
{
	const ICookedPackageWriter* PackageWriter = FindPackageWriter(TargetPlatform);
	return PackageWriter ? PackageWriter->GetCookCapabilities() : ICookedPackageWriter::FCookCapabilities();
}

void FCookDirector::FinalizePackageStore(const ITargetPlatform* TargetPlatform, const TSet<FName>& CookedPackageNames,
	FCookImportsChecker* CookImportsChecker)
{
	FPlatformData* PlatformData = PlatformManager->GetPlatformData(TargetPlatform);
	FCookSavePackageContext& SaveContext = FindOrCreateSaveContext(TargetPlatform);
	ICookedPackageWriter& CookWriter = *SaveContext.PackageWriter;
	ICookedPackageWriter::FCookInfo CookInfo;
	CookInfo.CookMode = IsCoordinatorCookOnTheFly() ? ICookedPackageWriter::FCookInfo::CookOnTheFlyMode : ICookedPackageWriter::FCookInfo::CookByTheBookMode;
	CookInfo.bFullBuild = PlatformData->bFullBuild;
	CookInfo.bOwnsOplog = PlatformData->bOwnsOplog;
	CookInfo.bReadOnly = SaveContext.PackageWriterCapabilities.bReadOnly;

	if (GetCookingDLC() == ECookingDLC::Yes && CookInfo.bOwnsOplog)
	{
		CalculateReferencedPlugins(TargetPlatform, CookedPackageNames, CookInfo.ReferencedPlugins.Emplace());
	}

	if (CookInfo.bOwnsOplog && !CookInfo.bReadOnly)
	{
		if (CookImportsChecker)
		{
			FinalizeCookImportsChecker(TargetPlatform, CookWriter, *CookImportsChecker);
		}

		// Collect end-of-cook metadata from artifacts and the asset manager.
		Artifact::FStoreDataInOplogContext StoreDataContext;
		StoreDataContext.TargetPlatform = TargetPlatform;
		for (const TRefCountPtr<ICookArtifact>& Artifact : CookArtifacts)
		{
			Artifact->StoreDataInOplog(StoreDataContext);
		}
		for (Artifact::FStoreDataInOplogContext::FEntry& AdditionalOp : StoreDataContext.Entries)
		{
			CookWriter.AppendOp(AdditionalOp.Key, AdditionalOp.Value);
		}
	}
	CookWriter.EndCook(CookInfo);
}

void FCookDirector::CalculateReferencedPlugins(const ITargetPlatform* TargetPlatform,
	const TSet<FName>& CookedPackageNames, ICookedPackageWriter::FReferencedPluginsInfo& OutReferencedPluginsInfo)
{
	OutReferencedPluginsInfo.bReferencesEngine = false;
	OutReferencedPluginsInfo.bReferencesGame = false;
	OutReferencedPluginsInfo.ReferencedPlugins.Reset();

	IPluginManager& PluginManager = IPluginManager::Get();

	FString PluginNameStr;
	PluginNameStr.Reserve(256);
	for (FName PackageName : CookedPackageNames)
	{
		TStringBuilder<FName::StringBufferSize> PackageNameStr(InPlace, PackageName);
		if (PackageNameStr.Len() == 0 || (*PackageNameStr)[0] != '/')
		{
			continue;
		}
		FStringView MountName(PackageNameStr);
		MountName.RightChopInline(1);
		int32 SecondSlashIndex;
		if (!MountName.FindChar('/', SecondSlashIndex))
		{
			continue;
		}
		MountName.LeftInline(SecondSlashIndex);

		if (MountName == TEXT("Engine"))
		{
			OutReferencedPluginsInfo.bReferencesEngine = true;
			continue;
		}
		if (MountName == TEXT("Game"))
		{
			OutReferencedPluginsInfo.bReferencesGame = true;
			continue;
		}
		TSharedPtr<IPlugin> Plugin = PluginManager.FindPlugin(MountName);
		if (Plugin)
		{
			PluginNameStr.Reset();
			PluginNameStr.Append(MountName);
			OutReferencedPluginsInfo.ReferencedPlugins.Add(PluginNameStr);
		}
	}

	if (GetCookingDLC() == ECookingDLC::No)
	{
		// For basegame cooks, mark that they reference Engine and Game even if they
		// contain no packages, so that they stage the non-package Engine and Game files.
		OutReferencedPluginsInfo.bReferencesEngine = true;
		OutReferencedPluginsInfo.bReferencesGame = true;
	}
}

void FCookDirector::ClearPackageStoreContexts()
{
	if (AllContextArtifactReader)
	{
		AllContextArtifactReader->EmptyLayers();
		AllContextArtifactReader->AddLayer(SharedLooseFilesCookArtifactReader.ToSharedRef());
	}
	for (FCookSavePackageContext* Context : SavePackageContexts)
	{
		delete Context;
	}

	SavePackageContexts.Empty();
}

void FCookDirector::DiscoverPlatformSpecificNeverCookPackages(
	const TArrayView<const ITargetPlatform* const>& TargetPlatforms, const TArray<FString>& UBTPlatformStrings,
	FBeginCookConfigSettings& Settings) const
{
	TArray<const ITargetPlatform*> PluginUnsupportedTargetPlatforms;
	TArray<FAssetData> PluginAssets;
	FARFilter PluginARFilter;
	FString PluginPackagePath;

	TArray<TSharedRef<IPlugin>> AllContentPlugins = IPluginManager::Get().GetEnabledPluginsWithContent();
	for (TSharedRef<IPlugin> Plugin : AllContentPlugins)
	{
		const FPluginDescriptor& Descriptor = Plugin->GetDescriptor();

		// we are only interested in plugins that does not support all platforms
		if (Descriptor.SupportedTargetPlatforms.Num() == 0 && !Descriptor.bHasExplicitPlatforms)
		{
			continue;
		}

		// find any unsupported target platforms for this plugin
		PluginUnsupportedTargetPlatforms.Reset();
		for (int32 I = 0, Count = TargetPlatforms.Num(); I < Count; ++I)
		{
			if (!Descriptor.SupportedTargetPlatforms.Contains(UBTPlatformStrings[I]))
			{
				PluginUnsupportedTargetPlatforms.Add(TargetPlatforms[I]);
			}
		}

		// if there are unsupported target platforms,
		// then add all packages for this plugin for these platforms to the PlatformSpecificNeverCookPackages map
		if (PluginUnsupportedTargetPlatforms.Num() > 0)
		{
			PluginPackagePath.Reset(127);
			PluginPackagePath.AppendChar(TEXT('/'));
			PluginPackagePath.Append(Plugin->GetName());

			PluginARFilter.bRecursivePaths = true;
			PluginARFilter.bIncludeOnlyOnDiskAssets = true;
			PluginARFilter.PackagePaths.Reset(1);
			PluginARFilter.PackagePaths.Emplace(*PluginPackagePath);

			PluginAssets.Reset();
			AssetRegistry->GetAssets(PluginARFilter, PluginAssets);

			for (const ITargetPlatform* TargetPlatform: PluginUnsupportedTargetPlatforms)
			{
				TSet<FName>& NeverCookPackages = Settings.PlatformSpecificNeverCookPackages.FindOrAdd(TargetPlatform);
				for (const FAssetData& Asset : PluginAssets)
				{
					NeverCookPackages.Add(Asset.PackageName);
				}
			}
		}
	}
}

void FCookDirector::StartCookByTheBook( const FCookByTheBookStartupOptions& CookByTheBookStartupOptions )
{
	TOptional<FCookByTheBookStartupOptions> ModifiedStartupOptions;
	bool bAbort = false;

	const FCookByTheBookStartupOptions& EffectiveStartupOptions = BlockOnPrebootCookGate(bAbort,
		CookByTheBookStartupOptions,
		ModifiedStartupOptions);

	if (bAbort)
	{
		return;
	}

	UE_LOGF(LogCook, Display, "---- Post Content Initialisation: Start ----");
	FDelegates::CookPostContentStart.Broadcast(*this);
	UE_SCOPED_COOKTIMER(StartCookByTheBook);
	LLM_SCOPE_BYTAG(Cooker);
	check(IsInGameThread());
	check(IsCookByTheBookMode());

	// Initialize systems and settings that the rest of StartCookByTheBook depends on
	// Functions in this section are ordered and can depend on the functions before them
	InitializeSession();
	FBeginCookContext BeginContext = CreateBeginCookByTheBookContext(EffectiveStartupOptions);
	BlockOnAssetRegistry(BeginContext.StartupOptions->CookMaps);
	BeginCookCoordinator(BeginContext, EStartCookByTheBookCheckPoint::PostBlockOnAssetRegistry);
	CreateSandboxFile(BeginContext);
	LoadBeginCookConfigSettings(BeginContext);
	SelectSessionPlatforms(BeginContext);
	CallArtifacts(*this, &ICookArtifact::OnSessionPlatformsSelected, BeginContext);
	FDelegates::ConfigureCookSession.Broadcast(*this);
	CalculateGlobalDependenciesHashes();
	RegisterValidationCookArtifact();
	LoadBeginCookIncrementalFlags(BeginContext);
	CallArtifacts(*this, &ICookArtifact::OnBeginCookSettingsLoaded, BeginContext);

	// Initialize systems referenced by later stages or that need to start early for async performance
	// Functions in this section must not need to read/write the SandboxDirectory or MemoryCookedPackages
	// Functions in this section are not dependent upon each other and can be ordered arbitrarily or for async performance
	CallArtifacts(*this, &ICookArtifact::OnBeginCookStartAsyncWork, BeginContext);
	RefreshPlatformAssetRegistries(BeginContext.TargetPlatforms); // Required by BeginCookSandbox stage
	InitializeAllCulturesToCook(BeginContext.StartupOptions->CookCultures);

	// Clear the sandbox directory, or preserve it and populate incremental cooks
	// Clear in-memory CookedPackages, or preserve them and cook incrementally in-process
	BeginCookSandbox(BeginContext);

	// Initialize systems that need to write files to the sandbox directory, for consumption later in StartCookByTheBook
	// Functions in this section are not dependent upon each other and can be ordered arbitrarily or for async performance
	CallArtifacts(*this, &ICookArtifact::OnBeginCookSandboxReady, BeginContext);

	// The AssetManager reads the session's settings and platforms from the cooker, so this is called after they are
	// loaded. It loads packages that have to be recorded as startup packages, so it is called before
	// BlockOnStartupPackages.
	FAssetRegistryGenerator::UpdateAssetManagerDatabase(Host.GetAssetRegistryGeneratorHost(), *this);

	// Packages loaded before this point are recorded as startup packages; do it as late as possible to avoid wasting
	// time. GenerateInitialRequests below consumes the list.
	BlockOnStartupPackages();

	// Functions in this section can depend on functions before this section but not on each other,
	// and can be ordered arbitrarily or for async performance.
	BeginCookCookImportsChecker(BeginContext);
	BeginCookPackageWriters(BeginContext);
	CallArtifacts(*this, &ICookArtifact::OnBeginCookPackageWritersReady, BeginContext);
	GenerateInitialRequests(BeginContext);
	CompileDLCLocalization(BeginContext);
	GenerateLocalizationReferences();
	InitializePollables();
	RecordDLCPackagesFromBaseGame(BeginContext);
	RegisterCookByTheBookDelegates();

	// Functions in this section can depend on functions before this section but not on each other,
	// and can be ordered arbitrarily or for async performance.
	BeginCookCoordinator(BeginContext, EStartCookByTheBookCheckPoint::PostComplete);

	// BroadcastCookStarted by contract is sent after all internal CookByTheBookStarted is complete.
	UE_LOGF(LogCook, Display, "---- Post Content Initialisation: End ----");
	BroadcastCookStarted();
}

namespace Private
{

/**
 * Resolves the target platform names from the cook command file and makes them the process-wide active target
 * platforms. Fails if any name is unknown or unavailable (e.g. its SDK failed validation).
 *
 * The active target platforms are updated by rewriting -TargetPlatform= on the command line and invalidating the
 * TargetPlatformManager. CookWorkers inherit the coordinator's command line and reject session platforms that differ
 * from their active target platforms, however TPM.Invalidate is needed for other engine systems such as shader compilation 
 * and mesh builds that use TPM's GetActiveTargetPlatforms
 */
static bool TryApplyCommandFileTargetPlatforms(TConstArrayView<FString> PlatformNames,
	TArray<ITargetPlatform*>& OutTargetPlatforms)
{
	ITargetPlatformManagerModule& TPM = GetTargetPlatformManagerRef();
	OutTargetPlatforms.Reset();

	for (const FString& PlatformName : PlatformNames)
	{
		ITargetPlatform* TargetPlatform = TPM.FindTargetPlatform(PlatformName);
		if (!TargetPlatform)
		{
			UE_LOGF(LogCook, Error, "Unknown or unavailable target platform '%ls' in cook command file.", *PlatformName);
			return false;
		}
		OutTargetPlatforms.AddUnique(TargetPlatform);
	}

	if (OutTargetPlatforms.IsEmpty())
	{
		UE_LOGF(LogCook, Error, "No target platforms specified in cook command file TargetPlatform token.");
		return false;
	}

	const TArray<ITargetPlatform*>& ActiveTargetPlatforms = TPM.GetActiveTargetPlatforms();
	bool bMatchesActiveTargetPlatforms = true;
	for (int32 Index = 0; Index < OutTargetPlatforms.Num(); ++Index)
	{
		if (!ActiveTargetPlatforms.Contains(OutTargetPlatforms[Index]))
		{
			bMatchesActiveTargetPlatforms = false;
			break;
		}
	}
	
	// This is so that we can avoid doing an unnecessary TPM.Invalidate() 
	if (bMatchesActiveTargetPlatforms && ActiveTargetPlatforms.Num() == OutTargetPlatforms.Num())
	{
		return true;
	}

	TArray<FString> ResolvedPlatformNames;
	for (const ITargetPlatform* TargetPlatform : OutTargetPlatforms)
	{
		ResolvedPlatformNames.Add(TargetPlatform->PlatformName());
	}

	if (!TrySetCommandLineValue(TEXT("TargetPlatform="), FString::Join(ResolvedPlatformNames, TEXT("+"))))
	{
		return false;
	}

	TPM.Invalidate();

	// Invalidate rediscovers the platforms, which can replace the instances found above (see RemapTargetPlatforms).
	OutTargetPlatforms.Reset();
	for (const FString& PlatformName : ResolvedPlatformNames)
	{
		ITargetPlatform* TargetPlatform = TPM.FindTargetPlatform(PlatformName);
		if (!TargetPlatform)
		{
			UE_LOGF(LogCook, Error, "Target platform '%ls' is no longer available after invalidating the target platforms.", *PlatformName);
			OutTargetPlatforms.Reset();
			return false;
		}
		OutTargetPlatforms.Add(TargetPlatform);
	}

	TStringBuilder<256> ActivePlatformNames;
	for (const ITargetPlatform* TargetPlatform : TPM.GetActiveTargetPlatforms())
	{
		if (ActivePlatformNames.Len() > 0)
		{
			ActivePlatformNames << TEXT('+');
		}
		ActivePlatformNames << TargetPlatform->PlatformName();
	}
	UE_LOGF(LogCook, Display, "Active target platforms after applying the cook command file: %ls", *ActivePlatformNames);

	return true;
}

} // namespace Private

const FCookDirector::FCookByTheBookStartupOptions& FCookDirector::BlockOnPrebootCookGate(bool& bOutAbortCook,
	const FCookByTheBookStartupOptions& CookByTheBookStartupOptions,
	TOptional<FCookByTheBookStartupOptions>& ModifiedStartupOptions)
{
	const FCookByTheBookStartupOptions* EffectiveStartupOptions = &CookByTheBookStartupOptions;
	bOutAbortCook = false;
	
	if (IsCookByTheBookMode())
	{
		UE_LOGF(LogCook, Display, "---- Pre Content Initialisation: End ----");
		WritePreContentInitEndSignal();
		FDelegates::CookPreContentInitEnd.Broadcast(*this);
		ConditionalWaitOnCommandFile(TEXTVIEW("Cook"),
			[this, &CookByTheBookStartupOptions, &ModifiedStartupOptions, &EffectiveStartupOptions, &bOutAbortCook] (const TCHAR* CommandContents, int32 CommandContentsLen)
		{
			auto HandleToken =
				[this, &CookByTheBookStartupOptions, &ModifiedStartupOptions, &EffectiveStartupOptions, &bOutAbortCook] (FStringView Token)
				{
					const FStringView PackageToken(TEXT("-Package="));

					auto MarkModified = [&ModifiedStartupOptions, &EffectiveStartupOptions, &CookByTheBookStartupOptions]()
						{
							if (!ModifiedStartupOptions.IsSet())
							{
								ModifiedStartupOptions.Emplace(CookByTheBookStartupOptions);
								EffectiveStartupOptions = &ModifiedStartupOptions.GetValue();
							}
						};

					if (Token == TEXT("-CookAbort"))
					{
						UE_LOGF(LogCook, Display, "Received CookAbort token in cook command file, exiting cook.");
						bOutAbortCook = true;
					}
					else if (Token == TEXT("-FastExit"))
					{
						FCommandLine::Append(TEXT(" -FastExit"));
					}
					else if (Token.StartsWith(PackageToken))
					{
						MarkModified();

						UE::String::ParseTokens(Token.RightChop(PackageToken.Len()), TEXT('+'),
							[&ModifiedStartupOptions](FStringView PackageToken)
							{
								ModifiedStartupOptions->CookMaps.Add(FString(PackageToken));

								UE_LOGF(LogCook, Display, "Received Package token in cook command file, adding package '%.*ls' to cook workload.", PackageToken.Len(), PackageToken.GetData());
							}, UE::String::EParseTokensOptions::SkipEmpty);
					}
					else if (Token.StartsWith(TEXTVIEW("-DLCName=")))
					{
						MarkModified();

						int32 TokenIndex = 0;
						Token.FindChar(TEXT('='), TokenIndex);
						ModifiedStartupOptions->DLCName = Token.RightChop(TokenIndex+1);
						UE_LOGF(LogCook, Display, "Updated DLCName=%ls", *ModifiedStartupOptions->DLCName);
					}
					else if (Token.StartsWith(TEXTVIEW("-RunAssetValidation")))
					{
						MarkModified();

						ModifiedStartupOptions->CookOptions |= ECookByTheBookOptions::RunAssetValidation;
						UE_LOGF(LogCook, Display, "RunAssetValidation enabled");
					}
					else if (Token.StartsWith(TEXTVIEW("-ValidationErrorsAreFatal")))
					{
						MarkModified();

						ModifiedStartupOptions->CookOptions |= ECookByTheBookOptions::ValidationErrorsAreFatal;
						UE_LOGF(LogCook, Display, "ValidationErrorsAreFatal enabled");
					}
					else if (Token.StartsWith(TEXTVIEW("-dpcvar")) || Token.StartsWith(TEXT("-ForceDPCVars=")))
					{
						// TODO: multiprocess cook will not get cvar changes
						int32 TokenIndex = 0;
						Token.FindChar(TEXT('='), TokenIndex);
						const FString CVarParam{ Token.RightChop(TokenIndex + 1) };
						TArray<FString> CVars;
						CVarParam.ParseIntoArray(CVars, TEXT(","), true);
						for (const FString& CVarValueKey : CVars)
						{
							FString CVarKey, CVarValue;
							if (CVarValueKey.Split(TEXT("="), &CVarKey, &CVarValue))
							{
								IConsoleVariable* ConsoleVariable = IConsoleManager::Get().FindConsoleVariable(*CVarKey);
								if (ConsoleVariable)
								{
									ConsoleVariable->Set(*CVarValue, ECVF_SetByCode);
									UE_LOGF(LogCook, Display, "Set CVar %ls", *CVarValueKey);
								}
								else
								{
									UE_LOGF(LogCook, Display, "Failed to find cvar '%ls'", *CVarKey);
								}
							}
							else
							{
								UE_LOGF(LogCook, Warning, "Failed to parse cvar from:%ls", *CVarValueKey);
							}
						}
					}
					else if (Token.StartsWith(TEXTVIEW("-ini:")))
					{
						const FString TokenValue{ Token };
						TArray<FString> Tokens;
						TokenValue.ParseIntoArray(Tokens, TEXT(":"), true); //-ini:IniName:[Section1]:Key=Value
						if (Tokens.Num() == 4)
						{
							FConfigBranch* Branch = GConfig->FindBranch(*Tokens[1], TEXT(""));
							if (Branch)
							{
								static const FName CookCmdOverrideName = TEXT("CookCommand");
								UE::DynamicConfig::PerformDynamicConfig(CookCmdOverrideName, [Tokens, Branch](FConfigModificationTracker* ChangeTracker)
									{
										const FString ConfigString = Tokens[2] + TEXT("\n") + Tokens[3];
										// to force reloading cvars through -ini
										ChangeTracker->CVars.Add(TEXT("ConsoleVariables")).CVarPriority = (int)ECVF_SetByHotfix;
										Branch->AddDynamicLayerStringToHierarchy(Tokens[1], ConfigString, CookCmdOverrideName, DynamicLayerPriority::Hotfix, ChangeTracker);
									});
							}
							else
							{
								UE_LOGF(LogCook, Warning, "Failed to find config file:%ls", *Tokens[1]);
							}
						}
						else
						{
							UE_LOGF(LogCook, Warning, "Failed to parse ini from:%ls", *TokenValue);
						}
					}
					else if (Host.HandleCookCommand(Token))
					{
						// Do nothing - handled by the asset manager
					}
					else if (Token.StartsWith(TEXTVIEW("-ZenStore")))
					{
						MarkModified();
						ModifiedStartupOptions->CookOptions |= ECookByTheBookOptions::ZenStore;
					}
					else if (Token.StartsWith(TEXTVIEW("-SkipZenStore")))
					{
						MarkModified();
						ModifiedStartupOptions->CookOptions &= ~ECookByTheBookOptions::ZenStore;
					}
					else if (Token.StartsWith(TEXTVIEW("-CookIncremental")))
					{
						FCommandLine::Append(TEXT(" -CookIncremental"));
					}
					else if (Token.StartsWith(TEXTVIEW("-GameFeaturesetName=")))
					{
						// Replaced rather than appended: readers take the first match, so a game feature set on the prewarmed
						// engine's command line would otherwise win over the ticket's.
						FString NewGameFeaturesetName(Token.RightChop(TEXTVIEW("-GameFeaturesetName=").Len()));
						NewGameFeaturesetName.TrimQuotesInline();
						if (TrySetCommandLineValue(TEXT("GameFeaturesetName="), NewGameFeaturesetName))
						{
							UE_LOGF(LogCook, Display, "Received GameFeaturesetName token in cook command file, using game feature set '%ls'.",
								*NewGameFeaturesetName);
						}
						else
						{
							UE_LOGF(LogCook, Error, "Invalid GameFeaturesetName token in cook command file: %.*ls, exiting cook.", Token.Len(), Token.GetData());
							bOutAbortCook = true;
						}
					}
					else if (Token.StartsWith(TEXTVIEW("-PostContentOptionsFile")))
					{
						FString TokenValue = " ";
						TokenValue.Append(Token);
						FCommandLine::Append(*TokenValue);
					}
					else if (Token.StartsWith(TEXTVIEW("-TargetPlatform=")))
					{
						TArray<FString> PlatformNames;
						FString(Token.RightChop(TEXTVIEW("-TargetPlatform=").Len())).ParseIntoArray(PlatformNames, TEXT("+"), true);

						TArray<ITargetPlatform*> TargetPlatforms;
						if (Private::TryApplyCommandFileTargetPlatforms(PlatformNames, TargetPlatforms))
						{
							MarkModified();
							ModifiedStartupOptions->TargetPlatforms = MoveTemp(TargetPlatforms);
							for (const ITargetPlatform* TargetPlatform : ModifiedStartupOptions->TargetPlatforms)
							{
								UE_LOGF(LogCook, Display, "Received TargetPlatform token in cook command file, cooking for '%ls'.", *TargetPlatform->PlatformName());
							}
						}
						else
						{
							UE_LOGF(LogCook, Error, "Invalid TargetPlatform token in cook command file: %.*ls, exiting cook.", Token.Len(), Token.GetData());
							bOutAbortCook = true;
						}
					}
					else if (Token.StartsWith(TEXTVIEW("-OutputDir=")))
					{
						FString NewOutputDirectory(Token.RightChop(TEXTVIEW("-OutputDir=").Len()));
						NewOutputDirectory.TrimQuotesInline();
						if (!NewOutputDirectory.IsEmpty()
							&& TrySetCommandLineValue(TEXT("OutputDir="), NewOutputDirectory))
						{
							OutputDirectoryOverride = MoveTemp(NewOutputDirectory);
							UE_LOGF(LogCook, Display, "Received OutputDir token in cook command file, cooking to '%ls'.", *OutputDirectoryOverride);
						}
						else
						{
							UE_LOGF(LogCook, Error, "Invalid OutputDir token in cook command file: %.*ls, exiting cook.", Token.Len(), Token.GetData());
							bOutAbortCook = true;
						}
					}
					else if (Token.StartsWith(TEXTVIEW("-CacheShaderFormat=")))
					{
						// An empty value removes the startup engine's -CacheShaderFormat, so all of the target's formats are cached.
						// GetCmdLineFilterShaderFormats caches the switch on first use, but it is only called from
						// BeginCacheForCookedPlatformData, which does not run before this gate.
						FString NewShaderFormat(Token.RightChop(TEXTVIEW("-CacheShaderFormat=").Len()));
						NewShaderFormat.TrimQuotesInline();
						if (TrySetCommandLineValue(TEXT("CacheShaderFormat="), NewShaderFormat))
						{
							if (NewShaderFormat.IsEmpty())
							{
								UE_LOGF(LogCook, Display, "Received empty CacheShaderFormat token in cook command file, caching all shader formats.");
							}
							else
							{
								UE_LOGF(LogCook, Display, "Received CacheShaderFormat token in cook command file, caching shader format '%ls'.",
									*NewShaderFormat);
							}
						}
						else
						{
							UE_LOGF(LogCook, Error, "Invalid CacheShaderFormat token in cook command file: %.*ls, exiting cook.", Token.Len(), Token.GetData());
							bOutAbortCook = true;
						}
					}
					else if (Token.StartsWith(TEXTVIEW("-ExperimentalSettingsFile=")))
					{
						FString NewExperimentalSettingsFile(Token.RightChop(TEXTVIEW("-ExperimentalSettingsFile=").Len()));
						NewExperimentalSettingsFile.TrimQuotesInline();
						if (!NewExperimentalSettingsFile.IsEmpty()
							&& TrySetCommandLineValue(TEXT("ExperimentalSettingsFile="), NewExperimentalSettingsFile))
						{
							UE_LOGF(LogCook, Display, "Received ExperimentalSettingsFile token in cook command file: '%ls'.", *NewExperimentalSettingsFile);
						}
						else
						{
							UE_LOGF(LogCook, Error, "Invalid ExperimentalSettingsFile token in cook command file: %.*ls, exiting cook.", Token.Len(), Token.GetData());
							bOutAbortCook = true;
						}
					}
					else
					{
						UE_LOGF(LogCook, Warning, "Ignoring unknown/unsupported token in cook command file: %.*ls", Token.Len(), Token.GetData());
					}
				};

			// FParse::Token keeps a quoted value in one token, e.g. -OutputDir="C:/Path With Spaces" with its quotes intact.
			// Escapes are off so backslashes in Windows paths are kept as is.
			const TCHAR* Stream = CommandContents;
			const TCHAR* StreamEnd = CommandContents + CommandContentsLen;
			FString Token;
			while (Stream < StreamEnd && *Stream)
			{
				if (FParse::Token(Stream, Token, /*bUseEscape=*/ false))
				{
					HandleToken(Token);
				}
			}
		});
	}

	return *EffectiveStartupOptions;
}

FBeginCookContext FCookDirector::CreateBeginCookByTheBookContext(const FCookByTheBookStartupOptions& StartupOptions)
{
	UE_SCOPED_COOKTIMER(CreateBeginCookByTheBookContext);
	FBeginCookContext BeginContext(*this);

	BeginContext.StartupOptions = &StartupOptions;
	const ECookByTheBookOptions& CookOptions = StartupOptions.CookOptions;
	bZenStore = !!(CookOptions & ECookByTheBookOptions::ZenStore);
	if (bZenStore)
	{
		bool bFallbackToLooseFileWriter = false;
		GConfig->GetBool(TEXT("CookSettings"), TEXT("FallbackToLooseFileWriter"), bFallbackToLooseFileWriter, GEditorIni);
		if (bFallbackToLooseFileWriter && !FZenStoreWriter::CanUse())
		{
			UE_LOGF(LogCook, Warning, "Zen storage not available, falling back to loose files");
			bZenStore = false;
		}
	}
	CookByTheBookOptions->StartupOptions = CookOptions;
	CookByTheBookOptions->CookTime = 0.0f;
	CookByTheBookOptions->CookStartTime = FPlatformTime::Seconds();
	CookByTheBookOptions->bGenerateStreamingInstallManifests = StartupOptions.bGenerateStreamingInstallManifests;
	CookByTheBookOptions->bGenerateDependenciesForMaps = StartupOptions.bGenerateDependenciesForMaps;
	CookByTheBookOptions->BasedOnReleaseVersion = StartupOptions.BasedOnReleaseVersion;
	CookByTheBookOptions->CreateReleaseVersion = StartupOptions.CreateReleaseVersion;
	CookByTheBookOptions->bSkipHardReferences = !!(CookOptions & ECookByTheBookOptions::SkipHardReferences);
	CookByTheBookOptions->bSkipSoftReferences = !!(CookOptions & ECookByTheBookOptions::SkipSoftReferences);
	CookByTheBookOptions->bCookSoftPackageReferences = FParse::Param(FCommandLine::Get(), TEXT("CookSoftPackageReferences"));
	CookByTheBookOptions->bCookAgainstFixedBase = !!(CookOptions & ECookByTheBookOptions::CookAgainstFixedBase);
	CookByTheBookOptions->bDlcLoadMainAssetRegistry = !!(CookOptions & ECookByTheBookOptions::DlcLoadMainAssetRegistry);
	CookByTheBookOptions->bErrorOnEngineContentUse = StartupOptions.bErrorOnEngineContentUse;
	CookByTheBookOptions->bAllowUncookedAssetReferences = FParse::Param(FCommandLine::Get(), TEXT("AllowUncookedAssetReferences"));
	CookByTheBookOptions->bCookList = StartupOptions.bCookList;
	CookByTheBookOptions->DlcName = StartupOptions.DLCName;
	CookByTheBookOptions->bDlcPluginOnly = FParse::Param(FCommandLine::Get(), TEXT("DlcPluginOnly"));
	if (CookByTheBookOptions->bSkipHardReferences && !CookByTheBookOptions->bSkipSoftReferences)
	{
		UE_LOGF(LogCook, Display, "Setting bSkipSoftReferences to true since bSkipHardReferences is true and skipping hard references requires skipping soft references.");
		CookByTheBookOptions->bSkipSoftReferences = true;
	}

	BeginContext.TargetPlatforms = StartupOptions.TargetPlatforms;
	// Sort by name rather than by pointer so the session platform order, and every decision that uses the first
	// session platform, is the same from one cook to the next.
	Algo::Sort(BeginContext.TargetPlatforms, [](const ITargetPlatform* A, const ITargetPlatform* B)
		{
			return A->PlatformName() < B->PlatformName();
		});
	BeginContext.TargetPlatforms.SetNum(Algo::Unique(BeginContext.TargetPlatforms));

	BeginContext.PlatformContexts.SetNum(BeginContext.TargetPlatforms.Num());
	for (int32 Index = 0; Index < BeginContext.TargetPlatforms.Num(); ++Index)
	{
		BeginContext.PlatformContexts[Index].TargetPlatform = BeginContext.TargetPlatforms[Index];
		// PlatformContext.PlatformData is currently null and is set in SelectSessionPlatforms
	}

	TArray<FWeakObjectPtr>& SessionStartupObjects = CookByTheBookOptions->SessionStartupObjects;
	SessionStartupObjects.Reset();
	for (FThreadSafeObjectIterator Iter; Iter; ++Iter)
	{
		SessionStartupObjects.Emplace(*Iter);
	}
	SessionStartupObjects.Shrink();

	return BeginContext;
}

FBeginCookContext FCookDirector::CreateBeginCookOnTheFlyContext(const FCookOnTheFlyStartupOptions& Options)
{
	bZenStore = Options.bZenStore;
	CookOnTheFlyOptions->Port = Options.Port;
	CookOnTheFlyOptions->bPlatformProtocol = Options.bPlatformProtocol;
	return FBeginCookContext(*this);
}

FBeginCookContext FCookDirector::CreateAddPlatformContext(ITargetPlatform* TargetPlatform)
{
	FBeginCookContext BeginContext(*this);

	BeginContext.TargetPlatforms.Add(TargetPlatform);

	FBeginCookContextPlatform& PlatformContext = BeginContext.PlatformContexts.Emplace_GetRef();
	PlatformContext.TargetPlatform = TargetPlatform;
	PlatformContext.PlatformData = &PlatformManager->CreatePlatformData(*this, TargetPlatform);

	return BeginContext;
}

void FCookDirector::StartCookAsCookWorker()
{
	UE_SCOPED_COOKTIMER(StartCookWorker);
	LLM_SCOPE_BYTAG(Cooker);
	check(IsInGameThread());
	check(IsCookWorkerMode());

	// Initialize systems and settings that the rest of StartCookAsCookWorker depends on
	// Functions in this section are ordered and can depend on the functions before them
	InitializeSession();
	FBeginCookContext BeginContext = CreateCookWorkerContext();
	// MPCOOKTODO: Load serialized AssetRegistry from Coordinator
	BlockOnAssetRegistry(TConstArrayView<FString>());
	CreateSandboxFile(BeginContext);
	LoadBeginCookConfigSettings(BeginContext);
	SelectSessionPlatforms(BeginContext);
	CallArtifacts(*this, &ICookArtifact::OnSessionPlatformsSelected, BeginContext);
	FDelegates::ConfigureCookSession.Broadcast(*this);
	CalculateGlobalDependenciesHashes();
	LoadBeginCookIncrementalFlags(BeginContext);
	CallArtifacts(*this, &ICookArtifact::OnBeginCookSettingsLoaded, BeginContext);
	CookWorkerClient->DoneWithInitialSettings();

	// Initialize systems referenced by later stages or that need to start early for async performance
	CallArtifacts(*this, &ICookArtifact::OnBeginCookStartAsyncWork, BeginContext);
	RefreshPlatformAssetRegistries(BeginContext.TargetPlatforms); // Required by BeginCookSandbox stage

	// Clear in-memory CookedPackages, or preserve them and cook incrementally in-process. We do not modify the
	// CookedPackages on disk, because that was already done as necessary by the Coordinator
	BeginCookSandbox(BeginContext);

	// Packages loaded before this point are recorded as startup packages; do it as late as possible to avoid wasting
	// time, but in the same phase as on the Coordinator so that we get about the same list.
	BlockOnStartupPackages();

	// Initialize systems that nothing in StartCookAsCookWorker references
	// Functions in this section are not dependent upon each other and can be ordered arbitrarily or for async performance
	BeginCookCookImportsChecker(BeginContext);
	BeginCookPackageWriters(BeginContext);
	GRedirectCollector.OnStartupPackageLoadComplete();
	InitializePollables();
	if (IsCoordinatorCookByTheBook())
	{
		RegisterCookByTheBookDelegates();
	}
	CallArtifacts(*this, &ICookArtifact::OnBeginCookSandboxReady, BeginContext);
	BroadcastCookStarted();
}

void FCookDirector::LogCookWorkerStats()
{
	if (IsCoordinatorCookByTheBook())
	{
		PrintFinishStats();
		OutputHierarchyTimers();
		PrintDetailedCookStats();
	}
}

void FCookDirector::CookAsCookWorkerFinished()
{
	if (CookWorkerClient->HasRunFinished())
	{
		return;
	}
	CookWorkerClient->SetHasRunFinished(true);

	{
		UE_SCOPED_COOKTIMER(TickCookableObjects);
		const double CurrentTime = FPlatformTime::Seconds();
		Host.TickCookObjects(static_cast<float>(CurrentTime - LastCookableObjectTickTime), true /* bCookComplete */);
		LastCookableObjectTickTime = CurrentTime;
	}

	CallArtifacts(*this, &ICookArtifact::OnFinishCookWorker);
	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER(FinalizePackageStore);
		UE_LOGF(LogCook, Display, "Finalize package store(s)...");
		for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
		{
			FinalizePackageStore(TargetPlatform, TSet<FName>(), nullptr /* CookImportsChecker */);
		}
	}

	CallArtifacts(*this, &ICookArtifact::OnShutdownCookWorker);

	LogCookWorkerStats();
	BroadcastCookFinished();
	CookWorkerClient->FlushLogs();
}

/**
 * Append up to NumToRetract of the retractable ReadyRequests to OutRetractionPackages, used when
 * cook.MPCook.ProactiveRetraction is enabled. Packages with no UPackage in memory come first, so the receiver does
 * not repeat loads this process already did. Each is followed by its hard dependencies that are also unloaded
 * ReadyRequests, so a package and its dependencies move together and are not loaded in both processes. Seeds are
 * taken from the end of the queue, the work this process would reach last.
 */
template <typename IsRetractableType>
static void AppendGroupedRetractionCandidates(IAssetRegistry& AssetRegistry, TConstArrayView<FPackageData*> ReadyRequests,
	const IsRetractableType& IsRetractable, int32 NumToRetract, TArray<FName>& OutRetractionPackages)
{
	TMap<FName, int32> UnloadedCandidateIndices;
	UnloadedCandidateIndices.Reserve(ReadyRequests.Num());
	TArray<FPackageData*> LoadedCandidates;
	for (int32 Index = 0; Index < ReadyRequests.Num(); ++Index)
	{
		FPackageData* PackageData = ReadyRequests[Index];
		if (!IsRetractable(PackageData))
		{
			continue;
		}
		if (FindObjectFast<UPackage>(nullptr, PackageData->GetPackageName()))
		{
			LoadedCandidates.Add(PackageData);
		}
		else
		{
			UnloadedCandidateIndices.Add(PackageData->GetPackageName(), Index);
		}
	}

	TBitArray<> Visited(false, ReadyRequests.Num());
	TArray<FName> Stack;
	TArray<FName> Dependencies;
	for (int32 SeedIndex = ReadyRequests.Num() - 1;
		SeedIndex >= 0 && OutRetractionPackages.Num() < NumToRetract; --SeedIndex)
	{
		FName SeedName = ReadyRequests[SeedIndex]->GetPackageName();
		if (Visited[SeedIndex] || !UnloadedCandidateIndices.Contains(SeedName))
		{
			continue;
		}
		Visited[SeedIndex] = true;
		Stack.Reset();
		Stack.Add(SeedName);
		while (!Stack.IsEmpty() && OutRetractionPackages.Num() < NumToRetract)
		{
			FName PackageName = Stack.Pop(EAllowShrinking::No);
			OutRetractionPackages.Add(PackageName);
			Dependencies.Reset();
			AssetRegistry.GetDependencies(PackageName, Dependencies, UE::AssetRegistry::EDependencyCategory::Package,
				UE::AssetRegistry::EDependencyQuery::Hard);
			for (FName Dependency : Dependencies)
			{
				if (const int32* DependencyIndex = UnloadedCandidateIndices.Find(Dependency))
				{
					if (!Visited[*DependencyIndex])
					{
						Visited[*DependencyIndex] = true;
						Stack.Add(Dependency);
					}
				}
			}
		}
	}

	for (int32 Index = LoadedCandidates.Num() - 1;
		Index >= 0 && OutRetractionPackages.Num() < NumToRetract; --Index)
	{
		OutRetractionPackages.Add(LoadedCandidates[Index]->GetPackageName());
	}
}

void FCookDirector::GetPackagesToRetract(int32 NumToRetract, TArray<FName>& OutRetractionPackages)
{
	OutRetractionPackages.Reset(NumToRetract);
	if (OutRetractionPackages.Num() >= NumToRetract)
	{
		return;
	}

	auto IsRetractable = [this](FPackageData* PackageData)
	{
		if (PackageData->GetWorkerAssignmentConstraint().IsValid())
		{
			// Don't send back Packages that are constrained to this worker. Doing so will just
			// cause the CookCoordinator to send it back to us, and this can cause the cooker to crash
			// on WorldPartition packages, if we abort them and then try to restart them later.
			return false;
		}
		if (PackageData->IsGenerated())
		{
			if (PackageData->DoesGeneratedRequireGenerator() >= ICookPackageSplitter::EGeneratedRequiresGenerator::Save
				|| MPCookGeneratorSplit == EMPCookGeneratorSplit::AllOnSameWorker)
			{
				// With EGeneratedRequiresGenerator::Save or the AllOnSameWorker setting, GeneratedPackages are
				// constrained to this worker.
				return false;
			}
		}
		if (FGenerationHelper* GenerationHelper = PackageData->GetGenerationHelper())
		{
			if (PackageData->GetSaveSubState() >= ESaveSubState::Generation_QueueGeneratedPackages)
			{
				if (GenerationHelper->DoesGeneratedRequireGenerator()
					>= ICookPackageSplitter::EGeneratedRequiresGenerator::Save
					||
					MPCookGeneratorSplit != EMPCookGeneratorSplit::AnyWorker)
				{
					// With EGeneratedRequiresGenerator::Save or with any MPCookGeneratorSplit setting other than
					// AnyWorker, we make assignment decisions based on the worker that saved and queued the generator
					// package. We do not track queuing separately; we assume it happened on the worker that saved the
					// package. Therefore, do not allow retraction of a generator package if it has already entered
					// the QueueGeneratedPackages state.
					return false;
				}
			}
		}
		return true;
	};
	auto AddPackageIfPossibleAndReportDone = [&OutRetractionPackages, NumToRetract, &IsRetractable](FPackageData* PackageData)
	{
		if (OutRetractionPackages.Num() >= NumToRetract)
		{
			return true;
		}
		if (!IsRetractable(PackageData))
		{
			return false;
		}
		OutRetractionPackages.Add(PackageData->GetPackageName());
		return OutRetractionPackages.Num() >= NumToRetract;
	};

	FRequestQueue& RequestQueue = PackageDatas->GetRequestQueue();
	if (IsProactiveRetractionEnabled())
	{
		TArray<FPackageData*> ReadyRequests;
		ReadyRequests.Reserve(RequestQueue.ReadyRequestsNum());
		RequestQueue.EnumerateReadyRequests([&ReadyRequests](FPackageData* PackageData)
			{
				ReadyRequests.Add(PackageData);
			});
		AppendGroupedRetractionCandidates(*AssetRegistry, ReadyRequests, IsRetractable, NumToRetract,
			OutRetractionPackages);
	}
	else
	{
		// Requests whose package is in memory here go last: the process that receives them has to load them again.
		for (FPackageDataSortedSet* Requests : { &RequestQueue.GetReadyRequestsUrgent(),
			&RequestQueue.GetReadyRequestsNormal(), &RequestQueue.GetReadyRequestsLoaded() })
		{
			for (FPackageData* PackageData : *Requests)
			{
				if (AddPackageIfPossibleAndReportDone(PackageData))
				{
					break;
				}
			}
		}
	}
	if (OutRetractionPackages.Num() >= NumToRetract)
	{
		return;
	}

	// Send back loadstate packages that have not started loading before sending back any that have.
	FLoadQueue& LoadQueue = PackageDatas->GetLoadQueue();
	for (FPackageData* PackageData : LoadQueue)
	{
		TRefCountPtr<FPackagePreloader> Preloader = PackageData->GetPackagePreloader();
		if (!(Preloader && (Preloader->IsPackageLoaded() || Preloader->GetState() >= EPreloaderState::ActivePreload)))
		{
			if (AddPackageIfPossibleAndReportDone(PackageData))
			{
				return;
			}
		}
	}
	for (FPackageData* PackageData : LoadQueue)
	{
		TRefCountPtr<FPackagePreloader> Preloader = PackageData->GetPackagePreloader();
		if (Preloader && (Preloader->IsPackageLoaded() || Preloader->GetState() >= EPreloaderState::ActivePreload))
		{
			if (AddPackageIfPossibleAndReportDone(PackageData))
			{
				return;
			}
		}
	}
	// Send back savestate packages that have not started saving before sending back any that have.
	for (FPackageData* PackageData : PackageDatas->GetSaveQueue())
	{
		if (PackageData->GetSaveSubState() <= ESaveSubState::StartSave)
		{
			if (AddPackageIfPossibleAndReportDone(PackageData))
			{
				return;
			}
		}
	}
	for (FPackageData* PackageData : PackageDatas->GetSaveQueue())
	{
		if (PackageData->GetSaveSubState() > ESaveSubState::StartSave)
		{
			if (AddPackageIfPossibleAndReportDone(PackageData))
			{
				return;
			}
		}
	}
}

void FCookDirector::ShutdownCookAsCookWorker()
{
	if (IsCoordinatorCookByTheBook())
	{
		UnregisterCookByTheBookDelegates();
	}
	if (IsInSession())
	{
		ShutdownCookSession();
	}
}

FBeginCookContext FCookDirector::CreateCookWorkerContext()
{
	FBeginCookContext BeginContext(*this);
	*CookByTheBookOptions = CookWorkerClient->ConsumeCookByTheBookOptions();
	bZenStore = CookWorkerClient->GetInitializationIsZenStore();
	CookByTheBookOptions->CookTime = 0.0f;
	CookByTheBookOptions->CookStartTime = FPlatformTime::Seconds();
	*CookOnTheFlyOptions = CookWorkerClient->ConsumeCookOnTheFlyOptions();
	BeginContext.TargetPlatforms = CookWorkerClient->GetTargetPlatforms();

	TArray<ITargetPlatform*> UniqueTargetPlatforms = BeginContext.TargetPlatforms;
	Algo::Sort(UniqueTargetPlatforms);
	UniqueTargetPlatforms.SetNum(Algo::Unique(UniqueTargetPlatforms));
	checkf(UniqueTargetPlatforms.Num() == BeginContext.TargetPlatforms.Num(), TEXT("List of TargetPlatforms received from Coordinator was not unique."));

	BeginContext.PlatformContexts.SetNum(BeginContext.TargetPlatforms.Num());
	for (int32 Index = 0; Index < BeginContext.TargetPlatforms.Num(); ++Index)
	{
		BeginContext.PlatformContexts[Index].TargetPlatform = BeginContext.TargetPlatforms[Index];
		// PlatformContext.PlatformData is currently null and is set in SelectSessionPlatforms
	}

	TArray<FWeakObjectPtr>& SessionStartupObjects = CookByTheBookOptions->SessionStartupObjects;
	SessionStartupObjects.Reset();
	for (FThreadSafeObjectIterator Iter; Iter; ++Iter)
	{
		SessionStartupObjects.Emplace(*Iter);
	}
	SessionStartupObjects.Shrink();

	return BeginContext;
}

void FCookDirector::GenerateInitialRequests(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(GenerateInitialRequests);
	TArray<ITargetPlatform*>& TargetPlatforms = BeginContext.TargetPlatforms;
	TMap<FName, FName> StartupSoftObjectPackageReferencers;
	if (!CookByTheBookOptions->bSkipSoftReferences)
	{
		TSet<FName> PackagesFromRedirectCollector;
		// Get the list of soft references, for both empty package and all startup packages
		GRedirectCollector.ProcessSoftObjectPathPackageList(NAME_None, false, PackagesFromRedirectCollector);
		for (FName PackageName : PackagesFromRedirectCollector)
		{
			StartupSoftObjectPackageReferencers.Add(PackageName, NAME_None);
		}

		for (FName StartupPackage : CookByTheBookOptions->StartupPackages)
		{
			PackagesFromRedirectCollector.Empty();
			GRedirectCollector.ProcessSoftObjectPathPackageList(StartupPackage, false, PackagesFromRedirectCollector);
			for (FName PackageName : PackagesFromRedirectCollector)
			{
				StartupSoftObjectPackageReferencers.Add(PackageName, StartupPackage);
			}
		}
	}
	GRedirectCollector.OnStartupPackageLoadComplete();

	TMap<FName, TArray<FName>> GameDefaultObjects;
	Host.GetGameDefaultObjects(TargetPlatforms, GameDefaultObjects);

	// Strip out the default maps from SoftObjectPaths collected from startup packages. They will be added to the cook if necessary by CollectFilesToCook.
	for (const TTuple<FName, TArray<FName>>& GameDefaultSet : GameDefaultObjects)
	{
		for (FName AssetName : GameDefaultSet.Value)
		{
			StartupSoftObjectPackageReferencers.Remove(AssetName);
		}
	}
	// Strip out missing packages from SoftObjectPaths collected from startup packages.
	for (TMap<FName,FName>::TIterator It = StartupSoftObjectPackageReferencers.CreateIterator(); It; ++It)
	{
		const FName PackageName = It.Key();
		if (PackageName.IsNone() || PackageDatas->GetFileNameByPackageName(PackageName).IsNone())
		{
			It.RemoveCurrent();
		}
	}

	TArray<FString> CookMaps = BeginContext.StartupOptions->CookMaps;
	TArray<FString> CookFirstPackages;
	TArray<FString> CookLastPackages;
	FString Text;
	TConstArrayView<const TCHAR*> CommandLineDelimiters = GetCommandLineDelimiterStrs();
	if (FParse::Param(FCommandLine::Get(), TEXT("CookFirst")))
	{
		CookFirstPackages.Append(CookMaps);
	}
	if (FParse::Value(FCommandLine::Get(), TEXT("-CookFirst="), Text))
	{
		TArray<FString> Array;
		Text.ParseIntoArray(Array, CommandLineDelimiters.GetData(), CommandLineDelimiters.Num(), true);
		CookFirstPackages.Append(Array);
		CookMaps.Append(Array);
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("CookLast")))
	{
		CookLastPackages.Append(CookMaps);
	}
	if (FParse::Value(FCommandLine::Get(), TEXT("-CookLast="), Text))
	{
		TArray<FString> Array;
		Text.ParseIntoArray(Array, CommandLineDelimiters.GetData(), CommandLineDelimiters.Num(), true);
		CookLastPackages.Append(Array);
		CookMaps.Append(Array);
	}
	if (FParse::Value(FCommandLine::Get(), TEXT("-CookReferencersOf="), Text))
	{
		TArray<FString> Array;
		Text.ParseIntoArray(Array, CommandLineDelimiters.GetData(), CommandLineDelimiters.Num(), true);
		for (FString& PackageName : Array)
		{
			CookMaps.Add(PackageName);
			TArray<FName> Referencers;
			AssetRegistry->GetReferencers(FName(FStringView(PackageName)), Referencers);
			for (FName Referencer : Referencers)
			{
				CookMaps.Add(Referencer.ToString());
			}
		}
	}
	if (FParse::Value(FCommandLine::Get(), TEXT("-CookPackageDir="), Text))
	{
		TArray<FString> Array;
		Text.ParseIntoArray(Array, CommandLineDelimiters.GetData(), CommandLineDelimiters.Num(), true);
		FARFilter Filter;
		Filter.bRecursivePaths = true;
		// search in all paths specified
		for (FString& PackageDir : Array)
		{
			Filter.PackagePaths.Add(*PackageDir);
		}

		// add each discovered package to the list of packages to cook
		TArray<FAssetData> FoundAssets;
		AssetRegistry->GetAssets(Filter, FoundAssets);
		for (FAssetData& AssetData : FoundAssets)
		{
			// add path to package, not any asset within
			CookMaps.AddUnique(AssetData.GetSoftObjectPath().GetLongPackageName());
		}
	}
	if (BeginContext.bForceRecookCommandLinePackages)
	{
		for (const FString& CookMap : CookMaps)
		{
			ForceRecookPackages.Add(FName(CookMap));
		}
	}


	TArray<FName> FilesInPath;
	TMap<FName, FInstigator> FilesInPathInstigators;
	const TArray<FString>& CookDirectories = BeginContext.StartupOptions->CookDirectories;
	const TArray<FString>& IniMapSections = BeginContext.StartupOptions->IniMapSections;
	ECookByTheBookOptions CookOptions = CookByTheBookOptions->StartupOptions;
	CollectFilesToCook(FilesInPath, FilesInPathInstigators, CookMaps, CookDirectories, IniMapSections, CookOptions, TargetPlatforms, GameDefaultObjects);

	// Add soft/hard startup references after collecting requested files and handling empty requests
	// TODO: When we add a way for projects to change to NoStartupPackages by default, we will need to allow packages
	// that have ECookLoadType::UsedInGame even if the project has opted out of StartupPackages. So we will need to
	// call ProcessUnsolicitedPackages here even if the project has opted out of StartupPackages, and inside it
	// skip the StartupPackages but keep the StartupPackageCookLoadScope packages.
	// We will also need a separate container for StartupCookLoadScopeSoftObjectPackages, so we
	// can add the SoftObjectPaths required by those packages.
	if (!CookByTheBookOptions->bSkipHardReferences && !EnumHasAnyFlags(CookOptions, ECookByTheBookOptions::NoStartupPackages))
	{
		ProcessUnsolicitedPackages(&FilesInPath, &FilesInPathInstigators);
	}
	else
	{
		// Clear the list of startup packages currently held by the packagetracker so that we don't see them when we
		// ProcessUnsolicitedPackages to find hard references used by the first requested package we load.
		(void)PackageTracker->GetPackageStream();
	}
	if (!CookByTheBookOptions->bSkipSoftReferences && !EnumHasAnyFlags(CookOptions, ECookByTheBookOptions::NoStartupPackages))
	{
		for (TPair<FName,FName> SoftObjectReferencerPair : StartupSoftObjectPackageReferencers)
		{
			AddFileToCook(FilesInPath, FilesInPathInstigators, SoftObjectReferencerPair.Key.ToString(),
				FInstigator(EInstigator::StartupSoftObjectPath, SoftObjectReferencerPair.Value));
		}
	}

	if (FilesInPath.Num() == 0)
	{
		LogCookerMessage(FString::Printf(TEXT("No files found to cook.")), EMessageSeverity::Warning);
	}

	{
		UE_SCOPED_HIERARCHICAL_COOKTIMER(GenerateLongPackageName);
		GenerateLongPackageNames(FilesInPath, FilesInPathInstigators);
	}
	TSet<FName> CookFirstOrLastPackages;
	TMap<FString, TOptional<bool>> CookFirstOrLastPackagesInputs;
	for (const FString& PackageName : CookFirstPackages)
	{
		CookFirstOrLastPackagesInputs.Add(PackageName, TOptional<bool>(true));
	}
	for (const FString& PackageName : CookLastPackages)
	{
		TOptional<bool>& IsCookFirst = CookFirstOrLastPackagesInputs.FindOrAdd(PackageName);
		if (IsCookFirst.IsSet() && IsCookFirst.GetValue())
		{
			UE_LOGF(LogCook, Error, "-CookFirst and -CookLast are mutually exclusive. Ignoring -CookLast for %ls.",
				*PackageName);
		}
		else
		{
			IsCookFirst.Emplace(false);
		}
	}
	if (!CookFirstOrLastPackagesInputs.IsEmpty())
	{
		for (const TPair<FString, TOptional<bool>>& Pair : CookFirstOrLastPackagesInputs)
		{
			bool bCookLast = !Pair.Value.GetValue();
			FString LongPackageName;
			if (FPackageName::TryConvertFilenameToLongPackageName(Pair.Key, LongPackageName))
			{
				FName LongPackageFName(*LongPackageName);
				CookFirstOrLastPackages.Add(LongPackageFName);
				if (bCookLast)
				{
					FPackageData* PackageDataToDelay = PackageDatas->TryAddPackageDataByPackageName(LongPackageFName);
					if (PackageDataToDelay)
					{
						PackageDataToDelay->SetIsCookLast(true);
					}
				}
			}
		}
	}
	bool bCookFirstOrLast = !CookFirstOrLastPackages.IsEmpty();

	// add all the files to the cook list for the requested platforms
	for (FName PackageName : FilesInPath)
	{
		if (PackageName.IsNone())
		{
			continue;
		}

		const FName PackageFileFName = PackageDatas->GetFileNameByPackageName(PackageName);

		FInstigator& Instigator = FilesInPathInstigators.FindChecked(PackageName);
		if (!PackageFileFName.IsNone())
		{
			FFilePlatformRequest Request(PackageFileFName, MoveTemp(Instigator), TargetPlatforms);
			Request.SetUrgent(bCookFirstOrLast && CookFirstOrLastPackages.Contains(PackageName));
			WorkerRequests->AddStartCookByTheBookRequest(MoveTemp(Request));
		}
		else if (!FLinkerLoad::IsKnownMissingPackage(PackageName))
		{
			LogCookerMessage(FString::Printf(TEXT("Unable to find package for cooking %s. Instigator: { %s }."),
				*PackageName.ToString(), *Instigator.ToString()),
				EMessageSeverity::Warning);
		}
	}
	InitialRequestCount = WorkerRequests->GetNumExternalRequests();

	const FString& BasedOnReleaseVersion = CookByTheBookOptions->BasedOnReleaseVersion;
	const FString& CreateReleaseVersion = CookByTheBookOptions->CreateReleaseVersion;
	if (!IsCookingDLC() && !BasedOnReleaseVersion.IsEmpty())
	{
		// if we are based on a release and we are not cooking dlc then we should always be creating a new one (note that we could be creating the same one we are based on).
		// note that we might erroneously enter here if we are generating a patch instead and we accidentally passed in BasedOnReleaseVersion to the cooker instead of to unrealpak
		UE_CLOGF(CreateReleaseVersion.IsEmpty(), LogCook, Fatal, "-BasedOnReleaseVersion must be used together with either -dlcname or -CreateReleaseVersion.");

		// if we are creating a new Release then we need cook all the packages which are in the previous release (as well as the new ones)
		for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
		{
			// if we are based of a cook and we are creating a new one we need to make sure that at least all the old packages are cooked as well as the new ones
			FBaseGameAssetRegistry BaseGameRegistry;
			BaseGameRegistry.SetFileName(FBaseGameAssetRegistry::GetBasedOnReleaseVersionAssetRegistryPath(
				BasedOnReleaseVersion, TargetPlatform->PlatformName()) / GetAssetRegistryFilename());
			if (!IFileManager::Get().FileExists(*BaseGameRegistry.GetFileName()))
			{
				ensureMsgf(false, TEXT("Unable to find AssetRegistry results from cook of previous version. Expected to find file %s.\n")
				TEXT("This prevents us from running validation that all files cooked in the previous release are also added to the current release."),
					*BaseGameRegistry.GetFileName());
			}
			else
			{
				const bool bVerifyPackagesExist = true;
				const bool bSkipUncookedPackages = false;
				BaseGameRegistry.LoadPackageDatas(*this, bVerifyPackagesExist, bSkipUncookedPackages,
					nullptr /* RequestedPackages */);
			}

			TArray<const ITargetPlatform*, TInlineAllocator<1>> RequestPlatforms;
			RequestPlatforms.Add(TargetPlatform);
			for (const FConstructPackageData& PackageData : BaseGameRegistry.GetPackageDatas())
			{
				WorkerRequests->AddStartCookByTheBookRequest(
					FFilePlatformRequest(PackageData.NormalizedFileName,
						EInstigator::PreviousAssetRegistry, RequestPlatforms));
			}
		}
	}

	if (CookByTheBookOptions->bCookList)
	{
		WorkerRequests->LogAllRequestedFiles();
	}
}

void FCookDirector::BeginCookPackageWriters(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(BeginCookPackageWriters);
	for (FBeginCookContextPlatform& Context : BeginContext.PlatformContexts)
	{
		ICookedPackageWriter::FCookInfo CookInfo;
		CookInfo.CookMode = IsCoordinatorCookOnTheFly() ? ICookedPackageWriter::FCookInfo::CookOnTheFlyMode : ICookedPackageWriter::FCookInfo::CookByTheBookMode;
		CookInfo.bFullBuild = Context.bFullBuild;
		CookInfo.bOwnsOplog = Context.bOwnsOplog;
		CookInfo.bReadOnly = FindOrCreateSaveContext(Context.TargetPlatform).PackageWriterCapabilities.bReadOnly;

		FindOrCreatePackageWriter(Context.TargetPlatform).BeginCook(CookInfo);
	}
}

void FCookDirector::SelectSessionPlatforms(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(SelectSessionPlatforms);
	PlatformManager->SelectSessionPlatforms(*this, BeginContext.TargetPlatforms);

	FindOrCreateSaveContexts(BeginContext.TargetPlatforms);
	for (FBeginCookContextPlatform& PlatformContext : BeginContext.PlatformContexts)
	{
		PlatformContext.PlatformData = PlatformManager->GetPlatformData(PlatformContext.TargetPlatform);
		PlatformContext.TargetPlatform->InitializeForCook();
	}
}

void FCookDirector::CalculateGlobalDependenciesHashes()
{
	UE_SCOPED_COOKTIMER(CalculateGlobalDependenciesHashes);
	const TArray<const ITargetPlatform*>& Platforms = PlatformManager->GetSessionPlatforms();
	for (const ITargetPlatform* Platform : Platforms)
	{
		CalculateGlobalDependenciesHash(Platform, RequiredReachability,
			IsCookFlagSet(ECookInitializationFlags::Unversioned), true /* bEnableLogging */);
	}
}

void FCookDirector::BeginCookCoordinator(FBeginCookContext& BeginContext,
	EStartCookByTheBookCheckPoint Checkpoint)
{
	UE_SCOPED_COOKTIMER(BeginCookCoordinator);
	if (Coordinator)
	{
		Coordinator->StartCook(BeginContext, Checkpoint);
	}
}

/** CookMultiprocess collector for FCookImportsChecker data. */
class FCookImportsMPCollector : public IMPCollector
{
public:
	explicit FCookImportsMPCollector(const ITargetPlatform* InCheckerPlatform)
		: CheckerPlatform(InCheckerPlatform)
	{
	}

	virtual FGuid GetMessageType() const override { return MessageType; }
	virtual const TCHAR* GetDebugName() const override { return TEXT("FCookImportsMPCollector"); }

	virtual void ClientTickPackage(FMPCollectorClientTickPackageContext& Context) override;
	virtual void ServerReceiveMessage(FMPCollectorServerMessageContext& Context, FCbObjectView Message) override;

	static FGuid MessageType;

private:
	/** The one platform that the CookImportsChecker records. */
	const ITargetPlatform* CheckerPlatform = nullptr;
};
FGuid FCookImportsMPCollector::MessageType(TEXT("0164FD08F6884F6A82D2D00F8F70B182"));

void FCookImportsMPCollector::ClientTickPackage(FMPCollectorClientTickPackageContext& Context)
{
	FCbWriter Writer;
	if (FCookImportsChecker::TryMovePackageRecordToCompactBinary(Context.GetPackageName(), Writer))
	{
		// The CookCoordinator receives a platform message only if it accepts this CookWorker's result for the platform.
		// When it does not, the process whose result it accepts provides the package's data.
		Context.AddPlatformMessage(CheckerPlatform, Writer.Save().AsObject());
	}
}

void FCookImportsMPCollector::ServerReceiveMessage(FMPCollectorServerMessageContext& Context, FCbObjectView Message)
{
	FCookImportsChecker::AddPackageRecordFromCompactBinary(Context.GetTargetPlatform(), Context.GetPackageName(),
		Message.AsFieldView());
}

bool FCookDirector::IsCookImportsCheckerEnabled() const
{
	return bCookImportsCheckerEnabled;
}

void FCookDirector::BeginCookCookImportsChecker(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(BeginCookCookImportsChecker);
	if (!IsCoordinatorCookByTheBook())
	{
		return;
	}
	if (PlatformManager->GetSessionPlatforms().IsEmpty())
	{
		return;
	}
	if (!IsCookImportsCheckerEnabled())
	{
		UE_CLOGF(!IsCookWorkerMode(), LogCook, Display, "CookImportsChecker is disabled.");
		return;
	}
	// The checker records one platform. In a DLC cook, FinalizeCookImportsChecker writes results only for a platform
	// that has a base-game AssetRegistry, so prefer platforms that have one. Among those, prefer a platform that is
	// not server-only: clients are the platforms that load with EDL and that stage the ReferencesOfUncooked list to
	// trim soft references. CookWorkers make the same choice from the same settings and files.
	const TArray<const ITargetPlatform*>& SessionPlatforms = PlatformManager->GetSessionPlatforms();
	const ITargetPlatform* CheckerPlatform = SessionPlatforms[0];
	if (SessionPlatforms.Num() > 1)
	{
		FString DevelopmentAssetRegistryPlatformOverride;
		const bool bPlatformsMayLackBaseGameRegistry = IsCookingDLC()
			&& !FParse::Value(FCommandLine::Get(), TEXT("DevelopmentAssetRegistryPlatformOverride="),
				DevelopmentAssetRegistryPlatformOverride);
		int32 BestScore = -1;
		for (const ITargetPlatform* TargetPlatform : SessionPlatforms)
		{
			bool bHasBaseGameRegistry = true;
			if (bPlatformsMayLackBaseGameRegistry)
			{
				FString FileName;
				TArray<FString> AttemptedNames;
				bHasBaseGameRegistry = FBaseGameAssetRegistry::TryGetBaseGameAssetRegistryFilename(*this,
					TargetPlatform->PlatformName(), FileName, AttemptedNames);
			}
			const int32 Score = (bHasBaseGameRegistry ? 2 : 0) + (TargetPlatform->IsServerOnly() ? 0 : 1);
			if (Score > BestScore)
			{
				BestScore = Score;
				CheckerPlatform = TargetPlatform;
			}
		}
	}
	if (!IsCookWorkerMode())
	{
		if (SessionPlatforms.Num() == 1)
		{
			UE_LOGF(LogCook, Display, "CookImportsChecker is enabled.");
		}
		else
		{
			UE_LOGF(LogCook, Display, "CookImportsChecker is enabled, but is recording platform %ls only.",
				*CheckerPlatform->PlatformName());
		}
	}
	FCookImportsChecker::StartSavingCookImportsInfoForVerification(CheckerPlatform, IsCookWorkerMode()
		? ECookImportsRecordDestination::CookCoordinator : ECookImportsRecordDestination::ThisProcess);
	if (Coordinator)
	{
		Coordinator->Register(new FCookImportsMPCollector(CheckerPlatform));
	}
	else if (CookWorkerClient)
	{
		CookWorkerClient->Register(new FCookImportsMPCollector(CheckerPlatform));
	}
}

void FCookDirector::FinalizeCookImportsChecker(const ITargetPlatform* TargetPlatform,
	ICookedPackageWriter& CookWriter, FCookImportsChecker& CookImportsChecker)
{
	bool bValid = IsCookImportsCheckerEnabled()
		&& (!IsCookingDLC() || FindOrCreateSaveContext(TargetPlatform).BaseGameAssetRegistry)
		&& CookImportsChecker.HasTargetPlatform(TargetPlatform);
	const FString LooseFilename = IsUsingZenStore()
		? FString()
		: GetCookMetadataOutputFolderInternal(TargetPlatform) / TEXT("Cook.ReferencesOfUncooked.cb");

	if (bValid)
	{
		if (IsCookingDLCPluginOnly())
		{
			// We skipped the load of the basegame's AssetRegistry because we wanted to save time; we only allowed
			// cooking of packages in the plugin. But we still allowed runtime references of packages from elsewhere,
			// and those were collected by CookImportsChecker. Get a list of those referenced packages, and record their
			// WhereCooked information if present in the basegame's AssetRegistry, loading the basegame AssetRegistry
			// as cheaply as possible, or if they are in a plugin dependency that will be cooked separately. Only after
			// setting that up should we call Verify and WriteReferencesOfUncooked.
			TSet<FName> UncookedPackages = CookImportsChecker.GetReferencedUncookedPackages(*this, TargetPlatform);
			if (!UncookedPackages.IsEmpty())
			{
				SelectivelyRecordDLCPackagesFromBaseGame(UncookedPackages, TargetPlatform);
				RecordDLCPackagesFromPluginDependencies(UncookedPackages, TargetPlatform);
			}
		}

		bool bFullReferencesExpected = !(CookByTheBookOptions->StartupOptions & ECookByTheBookOptions::SkipHardReferences);
		CookImportsChecker.Verify(*this, TargetPlatform, bFullReferencesExpected);

		TMultiMap<FName, FName> References = CookImportsChecker.GetReferencesOfUncookedPackages(*this, TargetPlatform);
		WriteReferencesOfUncooked(CookWriter, LooseFilename, References, bValid);
	}
	else
	{
		// Always write the artifact, but write an empty list and report invalid in the cases where we don't have data.
		WriteReferencesOfUncooked(CookWriter, LooseFilename, TMultiMap<FName, FName>(), bValid);
	}
}

void FCookDirector::RegisterCookByTheBookDelegates()
{
	UE_SCOPED_COOKTIMER(RecordCookByTheBookDelegates);
	FCoreUObjectDelegates::PackageCreatedForLoad.AddRaw(this, &FCookDirector::MaybeMarkPackageAsAlreadyLoaded);
}

void FCookDirector::UnregisterCookByTheBookDelegates()
{
	FCoreUObjectDelegates::PackageCreatedForLoad.RemoveAll(this);
}

TArray<FName> FCookDirector::GetNeverCookPackageNames(TArrayView<const FString> ExtraNeverCookDirectories) const
{
	TArray<FString> NeverCookDirectories(ExtraNeverCookDirectories);

	auto AddDirectoryPathArray = [&NeverCookDirectories](const TArray<FDirectoryPath>& DirectoriesToNeverCook, const TCHAR* SettingName)
	{
		for (const FDirectoryPath& DirToNotCook : DirectoriesToNeverCook)
		{
			FString LocalPath;
			if (FPackageName::TryConvertGameRelativePackagePathToLocalPath(DirToNotCook.Path, LocalPath))
			{
				NeverCookDirectories.Add(LocalPath);
			}
			else
			{
				// An unmounted directory that we try to add to nevercook settings is not an error case; since the
				// directory is unmounted nothing in it can be cooked. And no plugins should be loading after the first
				// call to this function (which is after CookCommandlet::Main or after editor startup), so we shouldn't
				// have the problem of a plugin possibly loading later. So downgrade this warning message to verbose.
				UE_LOGF(LogCook, Verbose, "'%ls' has invalid element '%ls'", SettingName, *DirToNotCook.Path);
			}
		}

	};
	const UProjectPackagingSettings* const PackagingSettings = GetDefault<UProjectPackagingSettings>();

	if (IsCoordinatorCookByTheBook())
	{
		// Respect the packaging settings nevercook directories for CookByTheBook
		AddDirectoryPathArray(PackagingSettings->DirectoriesToNeverCook, TEXT("ProjectSettings -> Project -> Packaging -> Directories to never cook"));
		AddDirectoryPathArray(PackagingSettings->TestDirectoriesToNotSearch, TEXT("ProjectSettings -> Project -> Packaging -> Test directories to not search"));
	}

	// For all modes, never cook External Actors; they are handled by the parent map
	FString ExternalActorsFolderName = FPackagePath::GetExternalActorsFolderName();
	FString ExternalObjectsFolderName = FPackagePath::GetExternalObjectsFolderName();
	FString FullExternalPath;
	for (const TCHAR* ProjectFolder : { TEXT("/Game/"), TEXT("/Engine/") })
	{
		for (const FString* ExternalFolderName : { &ExternalActorsFolderName, &ExternalObjectsFolderName })
		{
			FullExternalPath = FPaths::Combine(FString(ProjectFolder), *ExternalFolderName);
			NeverCookDirectories.Add(MoveTemp(FullExternalPath));
		}
	}
	for (TSharedRef<IPlugin>& Plugin : IPluginManager::Get().GetEnabledPluginsWithContent())
	{
		for (const FString* ExternalFolderName : { &ExternalActorsFolderName, &ExternalObjectsFolderName })
		{
			FullExternalPath = FPaths::Combine(Plugin->GetMountedAssetPath(), *ExternalFolderName);
			NeverCookDirectories.Add(MoveTemp(FullExternalPath));
		}
	}

	TArray<FName> NeverCookPackages;
	if (AssetRegistry->IsSearchAllAssets() && !AssetRegistry->IsLoadingAssets())
	{
		TDirectoryTree<int32> NeverCookDirectoryTree;
		for (const FString& LocalDirectory : NeverCookDirectories)
		{
			FString PackagePath;
			if (FPackageName::TryConvertFilenameToLongPackageName(LocalDirectory, PackagePath))
			{
				NeverCookDirectoryTree.FindOrAdd(PackagePath);
			}
		}

		FRWLock Lock;
		AssetRegistry->EnumerateAllPackages(
			[&NeverCookPackages, &NeverCookDirectoryTree, &Lock](FName PackageName, const FAssetPackageData& PackageData)
			{
				FNameBuilder PackageNameBuilder(PackageName);
				if (NeverCookDirectoryTree.ContainsPathOrParent(PackageNameBuilder))
				{
					FWriteScopeLock ScopeLock(Lock);
					NeverCookPackages.Add(PackageName);
				}
			}, UE::AssetRegistry::EEnumeratePackagesFlags::Parallel);
	}
	else
	{
		// CookOnTheFly in editor calls this function at editorstartup, before the AssetRegistry has loaded.
		// Rather than blocking on the AssetRegistry now, fallback to scanning the directories on disk
		// TODO: Change CookOnTheFlyStartup in the editor to delay most of its startup until the AssetRegistry has
		// finished loading so we can block on the AssetRegistry before calling this function.
		bool bUseDirectoryScanFallback = true;

		if (EnumHasAnyFlags(CookByTheBookOptions->StartupOptions, ECookByTheBookOptions::SkipHardReferences) &&
			bCookFastStartup)
		{
			// When using -cooksinglepackagenorefs, skip the calculation of NeverCook packages since it requires
			// waiting for the full AssetRegistry scan
			bUseDirectoryScanFallback = false;
		}

		if (bUseDirectoryScanFallback)
		{
			TArray<FString> ResultFilePathsToNeverCook;
			FPackageName::FindPackagesInDirectories(ResultFilePathsToNeverCook, NeverCookDirectories);
			NeverCookPackages.Reserve(ResultFilePathsToNeverCook.Num());
			FString PackageName;
			for (FString& FilePath : ResultFilePathsToNeverCook)
			{
				if (FPackageName::TryConvertFilenameToLongPackageName(FilePath, PackageName))
				{
					NeverCookPackages.Add(FName(PackageName));
				}
			}
		}
	}

	return NeverCookPackages;
}

/* FCookDirector callbacks
 *****************************************************************************/

void FCookDirector::MaybeMarkPackageAsAlreadyLoaded(UPackage *Package)
{
	check(IsCoordinatorCookByTheBook());

	// if the package is already fully loaded then we are not going to mark it up anyway
	if ( Package->IsFullyLoaded() )
	{
		return;
	}

	bool bShouldMarkAsAlreadyProcessed = false;

	TArray<const ITargetPlatform*> CookedPlatforms;
	FPackageData* PackageData = PackageDatas->FindPackageDataByPackageName(Package->GetFName());
	if (!PackageData)
	{
		return;
	}
	FName StandardName = PackageData->GetFileName();
	// MPCOOKTODO: Mark it as fastload if its saving on another worker
	if (PackageData->HasAnyCookedPlatform())
	{
		bShouldMarkAsAlreadyProcessed = PackageData->HasAllCookedPlatforms(PlatformManager->GetSessionPlatforms(), true /* bIncludeFailed */);

		if (IsCookFlagSet(ECookInitializationFlags::LogDebugInfo))
		{
			FString Platforms;
			for (const TPair<const ITargetPlatform*, FPackagePlatformData>& Pair : PackageData->GetPlatformDatas())
			{
				if (Pair.Key != CookerLoadingPlatformKey && Pair.Value.IsCookAttempted())
				{
					Platforms += TEXT(" ");
					Platforms += Pair.Key->PlatformName();
				}
			}
			if (!bShouldMarkAsAlreadyProcessed)
			{
				UE_LOGF(LogCook, Display, "Reloading package %ls slowly because it wasn't cooked for all platforms %ls.", *StandardName.ToString(), *Platforms);
			}
			else
			{
				UE_LOGF(LogCook, Display, "Marking %ls as reloading for cooker because it's been cooked for platforms %ls.", *StandardName.ToString(), *Platforms);
			}
		}
	}

	check(IsInGameThread());
	if (bShouldMarkAsAlreadyProcessed)
	{
		if (Package->IsFullyLoaded() == false)
		{
			Package->SetPackageFlags(PKG_ReloadingForCooker);
		}
	}
}

} // namespace UE::Cook

static void AppendExistingPackageSidecarFiles(const FString& PackageSandboxFilename, const FString& PackageStandardFilename, TArray<FString>& OutPackageSidecarFiles)
{
	const TCHAR* const PackageSidecarExtensions[] =
	{
		TEXT(".uexp"),
		// TODO: re-enable this once the client-side of the NetworkPlatformFile isn't prone to becoming overwhelmed by slow writing of unsolicited files
		//TEXT(".ubulk"),
		//TEXT(".uptnl"),
		//TEXT(".m.ubulk")
	};

	for (const TCHAR* PackageSidecarExtension : PackageSidecarExtensions)
	{
		const FString SidecarSandboxFilename = FPathViews::ChangeExtension(PackageSandboxFilename, PackageSidecarExtension);
		if (IFileManager::Get().FileExists(*SidecarSandboxFilename))
		{
			OutPackageSidecarFiles.Add(FPathViews::ChangeExtension(PackageStandardFilename, PackageSidecarExtension));
		}
	}
}

namespace UE::Cook
{

void FCookDirector::GetCookOnTheFlyUnsolicitedFiles(const ITargetPlatform* TargetPlatform, const FString& PlatformName, TArray<FString>& UnsolicitedFiles, const FString& Filename, bool bIsCookable)
{
	UPackage::WaitForAsyncFileWrites();

	if (bIsCookable)
		AppendExistingPackageSidecarFiles(ConvertToFullSandboxPath(*Filename, true, PlatformName), Filename, UnsolicitedFiles);

	TArray<FName> UnsolicitedFilenames;
	PackageTracker->UnsolicitedCookedPackages.GetPackagesForPlatformAndRemove(TargetPlatform, UnsolicitedFilenames);

	for (const FName& UnsolicitedFile : UnsolicitedFilenames)
	{
		FString StandardFilename = UnsolicitedFile.ToString();
		FPaths::MakeStandardFilename(StandardFilename);

		// check that the sandboxed file exists... if it doesn't then don't send it back
		// this can happen if the package was saved but the async writer thread hasn't finished writing it to disk yet

		FString SandboxFilename = ConvertToFullSandboxPath(*StandardFilename, true, PlatformName);
		if (IFileManager::Get().FileExists(*SandboxFilename))
		{
			UnsolicitedFiles.Add(StandardFilename);
			if (FPackageName::IsPackageExtension(*FPaths::GetExtension(StandardFilename, true)))
				AppendExistingPackageSidecarFiles(SandboxFilename, StandardFilename, UnsolicitedFiles);
		}
		else
		{
			UE_LOGF(LogCook, Warning, "Unsolicited file doesn't exist in sandbox, ignoring %ls", *StandardFilename);
		}
	}
}


ICookArtifactView& FCookDirector::FindOrCreateCookArtifactReader(
	const ITargetPlatform* TargetPlatform)
{
	return *FindOrCreateSaveContext(TargetPlatform).ArtifactReader;
}

const ICookArtifactView* FCookDirector::FindCookArtifactReader(
	const ITargetPlatform* TargetPlatform) const
{
	const FCookSavePackageContext* Context = FindSaveContext(TargetPlatform);
	return Context ? Context->ArtifactReader.Get() : nullptr;
}

ICookedPackageWriter& FCookDirector::FindOrCreatePackageWriter(const ITargetPlatform* TargetPlatform)
{
	return *FindOrCreateSaveContext(TargetPlatform).PackageWriter;
}

const ICookedPackageWriter* FCookDirector::FindPackageWriter(const ITargetPlatform* TargetPlatform) const
{
	const FCookSavePackageContext* Context = FindSaveContext(TargetPlatform);
	return Context ? Context->PackageWriter : nullptr;
}

void FCookDirector::FindOrCreateSaveContexts(TConstArrayView<const ITargetPlatform*> TargetPlatforms)
{
	for (const ITargetPlatform* TargetPlatform : TargetPlatforms)
	{
		FCookSavePackageContext& SaveContext = FindOrCreateSaveContext(TargetPlatform);
		// An existing SaveContext may be from an earlier cook session in this process; capabilities may change
		// between sessions.
		SaveContext.RefreshCapabilities(*this);
	}
}

FCookSavePackageContext& FCookDirector::FindOrCreateSaveContext(const ITargetPlatform* TargetPlatform)
{
	for (FCookSavePackageContext* Context : SavePackageContexts)
	{
		if (Context->SaveContext.TargetPlatform == TargetPlatform)
		{
			return *Context;
		}
	}
	return *SavePackageContexts.Add_GetRef(CreateSaveContext(TargetPlatform));
}

const FCookSavePackageContext* FCookDirector::FindSaveContext(const ITargetPlatform* TargetPlatform) const
{
	return const_cast<FCookDirector*>(this)->FindSaveContext(TargetPlatform);
}

FCookSavePackageContext* FCookDirector::FindSaveContext(const ITargetPlatform* TargetPlatform)
{
	for (FCookSavePackageContext* Context : SavePackageContexts)
	{
		if (Context->SaveContext.TargetPlatform == TargetPlatform)
		{
			return Context;
		}
	}
	return nullptr;
}

void FCookDirector::InitializeAllCulturesToCook(TConstArrayView<FString> CookCultures)
{
	UE_SCOPED_COOKTIMER(InitializeAllCulturesToCook);
	CookByTheBookOptions->AllCulturesToCook.Reset();

	TArray<FString> AllCulturesToCook(CookCultures);
	for (const FString& CultureName : CookCultures)
	{
		const TArray<FString> PrioritizedCultureNames = FInternationalization::Get().GetPrioritizedCultureNames(CultureName);
		for (const FString& PrioritizedCultureName : PrioritizedCultureNames)
		{
			AllCulturesToCook.AddUnique(PrioritizedCultureName);
		}
	}
	AllCulturesToCook.Sort();

	CookByTheBookOptions->AllCulturesToCook = MoveTemp(AllCulturesToCook);
}

void FCookDirector::CompileDLCLocalization(FBeginCookContext& BeginContext)
{
	UE_SCOPED_COOKTIMER(CompileDLCLocalization);
	if (!IsCookingDLC())
	{
		return;
	}
	if (!GetDefault<UUserGeneratedContentLocalizationSettings>()->bCompileDLCLocalizationDuringCook)
	{
		UE_LOGF(LogCook, Display, "DLC plugin '%ls' skipped compiling UGC localization as bCompileDLCLocalizationDuringCook is false.", *CookByTheBookOptions->DlcName);
		return;
	}

	if (TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(CookByTheBookOptions->DlcName))
	{
		if (Plugin->GetDescriptor().LocalizationTargets.Num() > 0)
		{
			// Used to validate that we're not loading/compiling invalid cultures during the compile step below
			FUserGeneratedContentLocalizationDescriptor DefaultUGCLocDescriptor;
			DefaultUGCLocDescriptor.InitializeFromProject();

			// Also filter the validation list by the cultures we're cooking against
			DefaultUGCLocDescriptor.CulturesToGenerate.RemoveAll([this](const FString& Culture)
			{
				return !CookByTheBookOptions->AllCulturesToCook.Contains(Culture);
			});

			// Compile UGC localization (if available) for this DLC plugin
			for (const FLocalizationTargetDescriptor& LocalizationTarget : Plugin->GetDescriptor().LocalizationTargets)
			{
				const FString InputContentDirectory = GetContentDirectoryForDLC();
				const FString InputLocalizationTargetDirectory = UserGeneratedContentLocalization::GetLocalizationTargetDirectory(LocalizationTarget.Name, InputContentDirectory);
				for (const FBeginCookContextPlatform& PlatformContext : BeginContext.PlatformContexts)
				{
					const FString PlatformName = PlatformContext.TargetPlatform->PlatformName();
					const FString OutputContentDirectory = ConvertToFullSandboxPath(InputContentDirectory, /*bForWrite*/true, PlatformName);
					const FString OutputLocalizationTargetDirectory = ConvertToFullSandboxPath(InputLocalizationTargetDirectory, /*bForWrite*/true, PlatformName);
					if (UserGeneratedContentLocalization::CompileLocalization(LocalizationTarget.Name, InputLocalizationTargetDirectory, OutputLocalizationTargetDirectory, GetDefault<UUserGeneratedContentLocalizationSettings>()->bValidateDLCLocalizationDuringCook ? &DefaultUGCLocDescriptor : nullptr))
					{
						IPlatformFile& PlatformFile = FPlatformFileManager::Get().GetPlatformFile();
						PlatformFile.IterateDirectoryRecursively(*OutputLocalizationTargetDirectory,
							[this, &PlatformName, &OutputContentDirectory](const TCHAR* Path, bool bIsDirectory) -> bool
							{
								if (!bIsDirectory)
								{
									FString RelativePath = Path;
									FPaths::MakePathRelativeTo(RelativePath, *OutputContentDirectory);
									UE_LOGF(LogCook, Display, "DLC plugin '%ls' UGC localization compile generated '%ls' (%ls).", *CookByTheBookOptions->DlcName, *RelativePath, *PlatformName);
								}
								return true;
							});
					}
				}
			}
		}
		else
		{
			UE_LOGF(LogCook, Display, "DLC plugin '%ls' skipped compiling UGC localization as it has no localization targets.", *CookByTheBookOptions->DlcName);
		}
	}
	else
	{
		UE_LOGF(LogCook, Display, "DLC plugin '%ls' was not known to IPluginManager. UGC localization has not been compiled and will be missing at runtime.", *CookByTheBookOptions->DlcName);
	}
}

void FCookDirector::GenerateLocalizationReferences()
{
	UE_SCOPED_COOKTIMER(GenerateLocalizationReferences);
	CookByTheBookOptions->SourceToLocalizedPackageVariants.Reset();

	// Find all the localized packages and map them back to their source package
	UE_LOGF(LogCook, Display, "Discovering localized assets for cultures: %ls", *FString::Join(CookByTheBookOptions->AllCulturesToCook, TEXT(", ")));

	TArray<FString> RootPaths;
	FPackageName::QueryRootContentPaths(RootPaths);

	FARFilter Filter;
	Filter.bRecursivePaths = true;
	Filter.bIncludeOnlyOnDiskAssets = false;
	Filter.PackagePaths.Reserve(CookByTheBookOptions->AllCulturesToCook.Num() * RootPaths.Num());
	for (const FString& RootPath : RootPaths)
	{
		for (const FString& CultureName : CookByTheBookOptions->AllCulturesToCook)
		{
			// Cook both UE style (eg, "en-US") and Verse style (eg, "en_US") localized assets
			const FString VerseIdentifier = FCulture::CultureNameToVerseIdentifier(CultureName);
			if (CultureName != VerseIdentifier)
			{
				Filter.PackagePaths.Add(*(RootPath / TEXT("L10N") / VerseIdentifier));
			}
			Filter.PackagePaths.Add(*(RootPath / TEXT("L10N") / CultureName));
		}
	}

	TArray<FAssetData> AssetDataForCultures;
	AssetRegistry->GetAssets(Filter, AssetDataForCultures);

	UE_LOGF(LogCook, Display, "Found %d localized assets", AssetDataForCultures.Num());

	TArray<TPair<FName, FName>> FlatData;
	FlatData.SetNum(AssetDataForCultures.Num());

	ParallelFor(AssetDataForCultures.Num(), [&AssetDataForCultures, &FlatData](int32 Index)
	{
		const FAssetData& AssetData = AssetDataForCultures[Index];
		const FName LocalizedPackageName = AssetData.PackageName;
		const FName SourcePackageName = *FPackageName::GetSourcePackagePath(LocalizedPackageName.ToString());
		FlatData[Index] = {SourcePackageName, LocalizedPackageName};
	});
	
	for (const TPair<FName, FName>& Pair: FlatData)
	{
		TArray<FName>& LocalizedPackageNames = CookByTheBookOptions->SourceToLocalizedPackageVariants.FindOrAdd(Pair.Get<0>());
		LocalizedPackageNames.AddUnique(Pair.Get<1>());
	}
}

void FCookDirector::RegisterLocalizationChunkDataGenerator()
{
	check(!IsCookWorkerMode());

	// Localization chunking is disabled when cooking DLC as it produces output that can override the base localization data
	// Localization chunking is disabled when we're not cooking for any languages, as there would be no output generated
	if ((GetCookingDLC() == ECookingDLC::Yes) || CookByTheBookOptions->AllCulturesToCook.IsEmpty())
	{
		return;
	}

	// Get the list of localization targets to chunk, and remove any targets that we've been asked not to stage
	const UProjectPackagingSettings* const PackagingSettings = GetDefault<UProjectPackagingSettings>();
	TArray<FString> LocalizationTargetsToChunk = PackagingSettings->LocalizationTargetsToChunk;
	{
		TArray<FString> BlocklistLocalizationTargets;
		GConfig->GetArray(TEXT("Staging"), TEXT("DisallowedLocalizationTargets"), BlocklistLocalizationTargets, GGameIni);
		if (BlocklistLocalizationTargets.Num() > 0)
		{
			LocalizationTargetsToChunk.RemoveAll([&BlocklistLocalizationTargets](const FString& InLocalizationTarget)
				{
					return BlocklistLocalizationTargets.Contains(InLocalizationTarget);
				});
		}
	}

	// The chunk assignment after the cook reads bChunkPluginLocalizationTargets from the config of the target platform, so read it from there too
	bool bChunkPluginLocalizationTargets = PackagingSettings->bChunkPluginLocalizationTargets;
	for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
	{
		bool bPlatformChunkPluginLocalizationTargets = false;
		if (FConfigCacheIni* PlatformConfig = FConfigCacheIni::ForPlatform(*TargetPlatform->IniPlatformName());
			PlatformConfig && PlatformConfig->GetBool(TEXT("/Script/UnrealEd.ProjectPackagingSettings"), TEXT("bChunkPluginLocalizationTargets"), bPlatformChunkPluginLocalizationTargets, GGameIni))
		{
			bChunkPluginLocalizationTargets |= bPlatformChunkPluginLocalizationTargets;
		}
	}

	// Localization chunking is disabled when there are no localization targets to chunk
	if (LocalizationTargetsToChunk.IsEmpty() && !bChunkPluginLocalizationTargets)
	{
		return;
	}

	// The chunking during the cook processes only the project targets
	if (!LocalizationTargetsToChunk.IsEmpty())
	{
		for (const ITargetPlatform* TargetPlatform : PlatformManager->GetSessionPlatforms())
		{
			FAssetRegistryGenerator& RegistryGenerator = *(PlatformManager->GetPlatformData(TargetPlatform)->RegistryGenerator);
			TSharedRef<FCookLocalizationChunkDataGenerator> LocalizationGenerator =
				MakeShared<FCookLocalizationChunkDataGenerator>(RegistryGenerator.GetPakchunkIndex(PackagingSettings->LocalizationTargetCatchAllChunkId),
					LocalizationTargetsToChunk, CookByTheBookOptions->AllCulturesToCook);
			RegistryGenerator.RegisterChunkDataGenerator(MoveTemp(LocalizationGenerator));
		}
	}

	FLocalizationCookArtifact* LocalizationArtifact = new FLocalizationCookArtifact(CookByTheBookOptions->AllCulturesToCook);
	TRefCountPtr<ICookArtifact> LocalizationRefCounter(LocalizationArtifact);
	RegisterArtifact(LocalizationArtifact);
}

void FCookDirector::RouteBeginCacheForCookedPlatformData(FPackageData& PackageData, UObject* Obj,
	const ITargetPlatform* TargetPlatform, ECachedCookedPlatformDataEvent* ExistingEvent)
{
	LLM_SCOPE_BYTAG(Cooker_CachedPlatformData);
	UE_SCOPED_TEXT_COOKTIMER(*WriteToString<128>(GetClassTraceScope(Obj), TEXT("_BeginCacheForCookedPlatformData")));
	FName PackageName = PackageData.GetPackageName();
	UE_SCOPED_COOK_STAT(PackageName, EPackageEventStatType::BeginCacheForCookedPlatformData);
	
	if (!ExistingEvent)
	{
		FCachedCookedPlatformDataState& CCPDState = PackageDatas->GetCachedCookedPlatformDataObjects().FindOrAdd(Obj);
		CCPDState.AddRefFrom(&PackageData);
		ExistingEvent = &CCPDState.PlatformStates.FindOrAdd(TargetPlatform, ECachedCookedPlatformDataEvent::None);
	}
	if (*ExistingEvent != ECachedCookedPlatformDataEvent::None)
	{
		// BeginCacheForCookedPlatformData was already called; do not call it again
		return;
	}

	// Set scopes for e.g. TObjectPtr reads around the call to BeginCacheForCookedPlatformData.
	// When called from inside an existing tracking scope (e.g. SavePackage), preserve the outer
	// scope's tracking op rather than overriding it with NAME_CookerBuildObject.
	FScopedCookActivePackage ScopedActivePackage(PackageName,
#if UE_WITH_OBJECT_HANDLE_TRACKING
		PackageAccessTracking_Private::FPackageAccessRefScope::GetCurrentThreadScope()
			? NAME_None : PackageAccessTrackingOps::NAME_CookerBuildObject
#else
		FName()
#endif
	);
	Obj->BeginCacheForCookedPlatformData(TargetPlatform);
	*ExistingEvent = ECachedCookedPlatformDataEvent::BeginCacheForCookedPlatformDataCalled;
}

bool FCookDirector::RouteIsCachedCookedPlatformDataLoaded(FPackageData& PackageData, UObject* Obj,
	const ITargetPlatform* TargetPlatform, ECachedCookedPlatformDataEvent* ExistingEvent)
{
	LLM_SCOPE_BYTAG(Cooker_CachedPlatformData);
	UE_SCOPED_TEXT_COOKTIMER(*WriteToString<128>(GetClassTraceScope(Obj), TEXT("_IsCachedCookedPlatformDataLoaded")));
	FName PackageName = PackageData.GetPackageName();
	UE_SCOPED_COOK_STAT(Obj->GetPackage()->GetFName(), EPackageEventStatType::IsCachedCookedPlatformDataLoaded);

	if (!ExistingEvent)
	{
		FCachedCookedPlatformDataState& CCPDState = PackageDatas->GetCachedCookedPlatformDataObjects().FindOrAdd(Obj);
		CCPDState.AddRefFrom(&PackageData);
		ExistingEvent = &CCPDState.PlatformStates.FindOrAdd(TargetPlatform, ECachedCookedPlatformDataEvent::None);
	}

	// Set scopes for e.g. TObjectPtr reads around the call to IsCachedCookedPlatformDataLoaded.
	// When called from inside an existing tracking scope (e.g. SavePackage), preserve the outer
	// scope's tracking op rather than overriding it with NAME_CookerBuildObject.
	FScopedCookActivePackage ScopedActivePackage(PackageName,
#if UE_WITH_OBJECT_HANDLE_TRACKING
		PackageAccessTracking_Private::FPackageAccessRefScope::GetCurrentThreadScope()
			? NAME_None : PackageAccessTrackingOps::NAME_CookerBuildObject
#else
		FName()
#endif
	);

	if (*ExistingEvent != ECachedCookedPlatformDataEvent::BeginCacheForCookedPlatformDataCalled
		&& *ExistingEvent != ECachedCookedPlatformDataEvent::IsCachedCookedPlatformDataLoadedCalled)
	{
		// We are trying to call IsCachedCookedPlatformData on an object without first calling
		// BeginCacheForCookedPlatformData, which is contractually invalid, and it might cause
		// the object to misbehave immediately, or it might just never return true.
		// This can occur when system-specific code reallocates the object out from under us by
		// calling NewObject on an existing object.
		// MaterialInstanceConstants in particual will fail to return true forever if we have not
		// called BeginCacheForCookedPlatformData again after they were reallocated.

		// To handle this reallocation case, call BeginCacheForCookedPlatformData first.
		UE_LOGF(LogCook, Display,
			"%ls was reallocated after BeginCacheForCookedPlatformData and before IsCacheCookedPlatformData returned true. Calling BeginCacheForCookedPlatformData on it again.",
			*Obj->GetFullName());
		Obj->BeginCacheForCookedPlatformData(TargetPlatform);
		*ExistingEvent = ECachedCookedPlatformDataEvent::BeginCacheForCookedPlatformDataCalled;
	}

	bool bResult = Obj->IsCachedCookedPlatformDataLoaded(TargetPlatform);
	if (bResult)
	{
		*ExistingEvent = ECachedCookedPlatformDataEvent::IsCachedCookedPlatformDataLoadedReturnedTrue;
	}
	return bResult;
}

EPackageWriterResult FCookDirector::SavePackageBeginCacheForCookedPlatformData(FName PackageName,
	const ITargetPlatform* TargetPlatform, TConstArrayView<UObject*> SaveableObjects, uint32 SaveFlags)
{
	FPackageData* PackageData = PackageDatas->FindPackageDataByPackageName(PackageName);
	check(PackageData); // This callback is called from a packagesave we initiated, so it should exist

	TArray<FCachedObjectInOuter>& CachedObjectsInOuter = PackageData->GetCachedObjectsInOuter();
	int32& NextIndex = PackageData->GetCookedPlatformDataNextIndex();
	TArray<UObject*> PendingObjects;
	for (UObject* Object : SaveableObjects)
	{
		FCachedCookedPlatformDataState& CCPDState = PackageDatas->GetCachedCookedPlatformDataObjects().FindOrAdd(Object);
		if (!CCPDState.PackageDatas.Contains(PackageData))
		{
			CCPDState.AddRefFrom(PackageData);

			// NextIndex is usually at the end of CachedObjectsInOuter, but in case it is not, insert the new Object 
			// at NextIndex so that we still record that we have not called BeginCache on objects after it. Then increment
			// NextIndex to indicate we have already called (down below) BeginCache on the added object, so that
			// ReleaseCookedPlatformData knows that it needs to call Clear on it.
			check(NextIndex >= 0);
			CachedObjectsInOuter.Insert(FCachedObjectInOuter(Object), NextIndex);
			++NextIndex;
		}

		ECachedCookedPlatformDataEvent& ExistingEvent =
			CCPDState.PlatformStates.FindOrAdd(TargetPlatform, ECachedCookedPlatformDataEvent::None);
		if (ExistingEvent != ECachedCookedPlatformDataEvent::IsCachedCookedPlatformDataLoadedReturnedTrue)
		{
			if (ExistingEvent == ECachedCookedPlatformDataEvent::None)
			{
				RouteBeginCacheForCookedPlatformData(*PackageData, Object, TargetPlatform, &ExistingEvent);
			}
			if (bCallIsCachedOnSaveCreatedObjects)
			{
				// TODO: Enable bCallIsCachedOnSaveCreatedObjects so that we call IsCachedCookedPlatformDataLoaded on all the objects until it
				// returns true. This is required for the BeginCacheForCookedPlatformData contract.
				// Doing so will cause us to return Timeout and retry the save later after the pending objects have completed.
				// We tried enabling this once, but it created knockon bugs: Textures created by landscape were not handling it correctly
				// (which we have subsequently fixed) and MaterialInstanceConstants created by landscape were not handling it correctly (which 
				// we have not yet diagnosed).
				if (!RouteIsCachedCookedPlatformDataLoaded(*PackageData, Object, TargetPlatform, &ExistingEvent))
				{
					PackageDatas->AddPendingCookedPlatformData(FPendingCookedPlatformData(Object, TargetPlatform,
						*PackageData, false /* bNeedsResourceRelease */, *this));
					PendingObjects.Add(Object);
				}
			}
		}
	}

	if (!PendingObjects.IsEmpty())
	{
		constexpr float MaxWaitSeconds = 30.f;
		constexpr float SleepTimeSeconds = 0.010f;
		const double EndTimeSeconds = FPlatformTime::Seconds() + MaxWaitSeconds;
		for (;;)
		{
			UE_SCOPED_HIERARCHICAL_COOKTIMER(PollPendingCookedPlatformDatas);
			// Note that we don't report the NumAsyncWorkRetired value here to the PumpSaves output variable.
			// That reporting is currently only necessary for softlock detection, and since we're in the middle
			// of a save we will already be reporting some progress and don't need to report the additional
			// progress of NumAsyncWorkRetired occurrences.
			int32 NumAsyncWorkRetired;
			PackageDatas->PollPendingCookedPlatformDatas(true /* bForce */, LastCookableObjectTickTime,
				NumAsyncWorkRetired);
			if (PackageData->GetNumPendingCookedPlatformData() == 0)
			{
				break;
			}
			if (SaveFlags & SAVE_AllowTimeout)
			{
				return EPackageWriterResult::Timeout;
			}
			if (FPlatformTime::Seconds() > EndTimeSeconds)
			{
				UObject* Culprit = nullptr;
				for (UObject* Object : PendingObjects)
				{
					FCachedCookedPlatformDataState& CCPDState = PackageDatas->GetCachedCookedPlatformDataObjects().FindOrAdd(Object);
					ECachedCookedPlatformDataEvent& ExistingEvent = CCPDState.PlatformStates.FindOrAdd(TargetPlatform,
						ECachedCookedPlatformDataEvent::None);
					if (ExistingEvent != ECachedCookedPlatformDataEvent::IsCachedCookedPlatformDataLoadedReturnedTrue)
					{
						Culprit = Object;
						break;
					}
				}
				if (!Culprit)
				{
					UE_LOGF(LogCook, Warning,
						"SavePackageBeginCacheForCookedPlatformData Error for package %ls: GetNumPendingCookedPlatformData() != 0 but no Culprit found. Ignoring it and continuing.",
						*PackageName.ToString());
					break;
				}
				UE_LOGF(LogSavePackage, Error, "Save of %ls failed: timed out waiting for IsCachedCookedPlatformDataLoaded on %ls.",
					*PackageName.ToString(), *Culprit->GetFullName());
				return EPackageWriterResult::Error;
			}

			FPlatformProcess::Sleep(SleepTimeSeconds);
		}
	}
	return EPackageWriterResult::Success;
}

void FCookDirector::DebugRecordDiscoveredPackageFromCallstack(FName DependencyName, FName ReferencerName,
	const FInstigator& Instigator)
{
	// Add an instrumented breakpoint here to view the callstack that causes ReferencerName to load the package
	// for DependencyName.
	// We do not record the dependency here because it happens too early to know whether the discovered package is
	// already known.
	// This function can be called from any thread, and often is called from the async loading thread.
}

void FCookDirector::DebugRecordDiscoveredPackage(FPackageData& DependencyData,
	FPackageData& ReferencerData, const FInstigator& Instigator)
{
	PackageDatas->FindOrAddDebugPackageData(ReferencerData.GetPackageName(),
		[&DependencyData](FDebugPackageData& Value)
		{
			if (Value.bMaybeWillFirstTimeSave)
			{
				Value.DiscoveredRuntimeDependencies.Add(DependencyData.GetPackageName());
			}
		});
}

static void WritePreContentInitEndSignal()
{
	FString PreContentInitializationEndSignalPath;
	if (FParse::Value(FCommandLine::Get(), TEXT("-PreContentInitializationEndSignalPath="), PreContentInitializationEndSignalPath))
	{
		if (FFileHelper::SaveStringToFile(FString(), *PreContentInitializationEndSignalPath))
		{
			UE_LOGF(LogCook, Display, "Created Pre Content Initialization End Signal: %ls", *PreContentInitializationEndSignalPath);
		}
		else
		{
			UE_LOGF(LogCook, Error, "Failed to create %ls", *PreContentInitializationEndSignalPath);
		}
	}
}

static
void ConditionalWaitOnCommandFile(FStringView GateName, TFunctionRef<void (const TCHAR*, int32)> CommandHandler)
{
	TStringBuilder<128> ArgPrefix(InPlace, TEXTVIEW("-"), GateName, TEXTVIEW("WaitOnCommandFile="));

	FString WaitOnCommandFile;
	if (!FParse::Value(FCommandLine::Get(), *ArgPrefix, WaitOnCommandFile))
	{
		return;
	}

	UE_LOGF(LogCook, Display, "---- Waiting For Content: Start ----");
	uint64 WaitStartTime = FPlatformTime::Cycles64();
	uint64 LastMessageTime = WaitStartTime;
	FString CommandContents;
	if (!FLockFile::TryReadAndClear(*WaitOnCommandFile, CommandContents))
	{
		UE_LOGF(LogCook, Display, "Waiting for %.*ls command file at %ls...", GateName.Len(), GateName.GetData(), *WaitOnCommandFile);

		while (!FLockFile::TryReadAndClear(*WaitOnCommandFile, CommandContents))
		{
			uint64 LoopTime = FPlatformTime::Cycles64();
			if (FPlatformTime::ToSeconds64(LoopTime - LastMessageTime) > 60.f)
			{
				double TimeSinceWaitStartTime = FPlatformTime::ToSeconds64(LoopTime - WaitStartTime);
				UE_LOGF(LogCook, Display, "Waited %.1fs for %.*ls command file at %ls...", TimeSinceWaitStartTime, GateName.Len(), GateName.GetData(), *WaitOnCommandFile);
				LastMessageTime = LoopTime;
			}
			FPlatformProcess::Sleep(20.f/1000.f);
		}
	}
#if ENABLE_COOK_STATS
	const double WaitTimeSec = FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - WaitStartTime);
	DetailedCookStats::WaitOnCommandFileTimeSec += WaitTimeSec;
	DetailedCookStats::StartCookByTheBookTimeSec -= WaitTimeSec;
#endif

	CommandHandler(*CommandContents, CommandContents.Len());
	UE_LOGF(LogCook, Display, "---- Waiting For Content: End ----");
}

void FCookDirector::BroadcastCookStarted()
{
	UE_SCOPED_COOKTIMER(BroadcastCookStarted);
	FDelegates::CookStarted.Broadcast(*this);
#if ENABLE_LOW_LEVEL_MEM_TRACKER
	FLowLevelMemTracker::Get().UpdateStatsPerFrame();
#endif

	// Register collectors used internally by CookDirector.
	// External systems would do this during CookStarted.Broadcast
	if (GetProcessType() != EProcessType::SingleProcess)
	{
#if UE_WITH_CONFIG_TRACKING
		ConfigCollector = new UE::ConfigAccessTracking::FConfigAccessTrackingCollector();
		RegisterCollector(ConfigCollector);
#endif
	}
}

void FCookDirector::BroadcastCookFinished()
{
	// Unregister collectors used internally by CookDirector.
	if (GetProcessType() != EProcessType::SingleProcess)
	{
#if UE_WITH_CONFIG_TRACKING
		UnregisterCollector(ConfigCollector);
		ConfigCollector.SafeRelease();
#endif
	}

	FDelegates::CookFinished.Broadcast(*this);
}

bool FCookDirector::IsStalled()
{
	return StallDetector->IsStalled(PackageDatas->GetNumCooked(), PackageDatas->GetMonitor().GetNumInProgress());
}

} // namespace UE::Cook

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FCookCollectExternalGeneratorsTest,
	"System.Core.Cooker.CollectExternalGenerators",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FCookCollectExternalGeneratorsTest::RunTest(const FString& Parameters)
{
	const FName EDLA(TEXT("/MyPlugin/EDL/EDL_A"));
	const FName EDLB(TEXT("/MyPlugin/EDL/EDL_B"));
	const FName MapA(TEXT("/BasePlugin/Maps/MapA"));
	const FName MapB(TEXT("/BasePlugin/Maps/MapB"));
	const FName MissingMap(TEXT("/UnmountedPlugin/Maps/Missing"));
	int32 NumReportCalls = 0;
	auto Report = [&NumReportCalls, EDLA, EDLB, MapA, MapB, MissingMap](TMultiMap<FName, FName>& OutReported)
	{
		++NumReportCalls;
		OutReported.Add(EDLA, MapB);
		OutReported.Add(EDLA, MapA);
		OutReported.Add(EDLA, MapA);
		OutReported.Add(EDLB, MissingMap);
		OutReported.Add(EDLB, MapA);
	};
	auto Exists = [MissingMap](FName PackageName)
	{
		return PackageName != MissingMap;
	};

	TMultiMap<FName, FName> ExternalGenerators;
	ExternalGenerators.Add(EDLA, MissingMap);
	TArray<FName> Missing = { MapA };
	UE::Cook::CollectExternalGenerators(false, Report, Exists, ExternalGenerators, Missing);
	TestEqual(TEXT("Disabled: splitters are not asked"), NumReportCalls, 0);
	TestTrue(TEXT("Disabled: no external generators, previous output reset"), ExternalGenerators.IsEmpty() && Missing.IsEmpty());

	UE::Cook::CollectExternalGenerators(true, Report, Exists, ExternalGenerators, Missing);
	TestEqual(TEXT("Enabled: splitters are asked once"), NumReportCalls, 1);
	TArray<FName> GeneratorsOfA;
	ExternalGenerators.MultiFind(EDLA, GeneratorsOfA);
	Algo::Sort(GeneratorsOfA, FNameLexicalLess());
	TestEqual(TEXT("Enabled: a package keeps each of its existing generators once"), GeneratorsOfA, TArray<FName>({ MapA, MapB }));
	TArray<FName> GeneratorsOfB;
	ExternalGenerators.MultiFind(EDLB, GeneratorsOfB);
	TestEqual(TEXT("Enabled: a generator that does not exist is not added"), GeneratorsOfB, TArray<FName>({ MapA }));
	TestEqual(TEXT("Enabled: the generators that do not exist are reported once"), Missing, TArray<FName>({ MissingMap }));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS

#undef LOCTEXT_NAMESPACE
