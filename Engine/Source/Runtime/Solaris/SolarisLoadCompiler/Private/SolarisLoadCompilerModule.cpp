// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SolarisLoadCompilerModule.h"
#include "AutoRTFM.h"

#if WITH_VERSE_COMPILER
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"

#include "Containers/Utf8String.h"
#include "CoreGlobals.h"

#include "HAL/PlatformTime.h"

#include "Logging/LogMacros.h"

#include "Misc/App.h"
#include "Misc/Paths.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "VerseBuildCookScope.h"
#include "VerseIterationScope.h"
#include "Misc/FileHelper.h"
#include "Misc/CoreMisc.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopedSlowTask.h"
#include "Internationalization/Text.h"

#include "rapidjson/writer.h"

#include "UObject/ICookInfo.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"

#include "uLang/CompilerPasses/CompilerTypes.h"
#include "uLang/VerseLocalizationGen.h"
#if WITH_EDITOR
	#include "Interfaces/ITargetPlatform.h"
	#include "Interfaces/ITargetPlatformManagerModule.h"
	#include "Misc/DataDrivenPlatformInfoRegistry.h"
#endif

#include "ISolarisModule.h" // for MakeDevEnvironment(), GetPackageSource()
#include "ISolarisRuntime.h"
#include "ISolarisIde.h"
#include "IVerseNativeModule.h"
#include "SolarisCVars.h"
#include "SolBuildResults.h"
#include "SolBuildDiagnostic.h"
#include "VersePackageSet.h"
#include "VerseExportMetadataLogging.h"
#include "uLangVplModule.h"
#include "VerseInteropTypes.h"
#include "Verse/VerseUObjectBinding.h"
#include "VersePackagePaths.h"
#include "uLang/Toolchain/ProgramBuildManager.h"
#include "uLang/Diagnostics/Glitch.h"
#include "ULangUEUtils.h"
#include "uLang/SourceProject/VerseVersion.h"
#include "uLang/SourceProject/SourceProject.h"
#include "uLang/SourceProject/SourceProjectUtils.h"
#include "VerseVM/VVMCVars.h"
#include "VerseVM/VVMNames.h"
#include "VerseVM/VVMPackageName.h"
#include "VVMBuildDiagnostic.h"

LLM_DEFINE_TAG(Verse_Compiler);
DEFINE_LOG_CATEGORY_STATIC(LogSolLoadCompiler, Log, All);

#define LOCTEXT_NAMESPACE "SolarisLoadCompilerModule"

/* FSolarisLoadCompilerModule
 *****************************************************************************/

namespace Private
{
	struct FSolBuildResultsFactory;

	// Whether a source snapshot holds the same Verse source as the project it was made from: for each of the snapshot's
	// packages, the project's package of that name has the same snippets, each taken as its text, so that neither file
	// paths nor order count. The snapshot's packages are the ones a rollback can restore, those a user could have edited
	// (FSolarisModule::CreateSnapshot); a package of the project the snapshot left out, a cooked, framework or generated
	// one, has no source to roll back and is not compared. A snapshot thus compares equal to the project it was made from
	// until that project's source changes.
	AUTORTFM_DISABLE static bool HaveSameSource(const ISolIdeSourceProject& Snapshot, const ISolIdeSourceProject& Project)
	{
		auto GatherSource = [] AUTORTFM_DISABLE (const uLang::CSourcePackage& Package)
		{
			TSet<FString> Source;
			Package._RootModule->VisitAll([&Source] AUTORTFM_DISABLE (const uLang::CSourceModule& Module)
			{
				for (const uLang::TSRef<uLang::ISourceSnippet>& Snippet : Module._SourceSnippets)
				{
					uLang::TOptional<uLang::CUTF8String> Text = Snippet->GetText();
					if (Text.IsSet())
					{
						Source.Add(FULangConversionUtils::ULangStrToFString(*Text));
					}
				}
				return true;
			});
			return Source;
		};
		for (const uLang::CSourceProject::SPackage& SnapshotPackage : Snapshot.GetProject()->_Packages)
		{
			const FString PackageName = FULangConversionUtils::ULangStrToFString(SnapshotPackage._Package->GetName());
			const uLang::CSourcePackage* ProjectPackage = nullptr;
			for (const uLang::CSourceProject::SPackage& Candidate : Project.GetProject()->_Packages)
			{
				if (FULangConversionUtils::ULangStrToFString(Candidate._Package->GetName()) == PackageName)
				{
					ProjectPackage = Candidate._Package.Get();
					break;
				}
			}
			if (!ProjectPackage)
			{
				return false;
			}
			const TSet<FString> SnapshotSource = GatherSource(*SnapshotPackage._Package);
			const TSet<FString> ProjectSource = GatherSource(*ProjectPackage);
			if (SnapshotSource.Num() != ProjectSource.Num() || !SnapshotSource.Includes(ProjectSource))
			{
				return false;
			}
		}
		return true;
	}

	// A switch rather than a call because plugin mounting compiles Verse before any commandlet runs.
	static bool ShouldSkipRuntimeArtifacts()
	{
		return IsRunningCommandlet() && FParse::Param(FCommandLine::Get(), TEXT("VerseSkipRuntimeArtifacts"));
	}

	static bool ShouldGenerateAutoRTFMBytecode()
	{
#if WITH_EDITOR
		if (!IsRunningCookCommandlet() || AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled())
		{
			return true;
		}

		const TArray<ITargetPlatform*>& ActiveTargetPlatforms = GetTargetPlatformManagerRef().GetActiveTargetPlatforms();

		// nb: windows targets are excluded from this optimization due to cross-cook data sharing of
		//     client data with the editor
		static const FName WindowsPlatformName{TEXT("Windows")};

		return ActiveTargetPlatforms.Num() != 1
			|| ActiveTargetPlatforms[0]->GetPlatformInfo().IniPlatformName == WindowsPlatformName
			|| ActiveTargetPlatforms[0]->IsServerOnly();
#else
		return true;
#endif
	}
}

/**
 * Individual module, as compile-on-load has to be explicitly timed (prior to 
 * level/asset load/serialization), and of the module dependencies that this requires.
 * This is a tickable object, because it implements a mini-state machine that handles orchestrating Verse builds
 * cooperatively with the Asset Registry and GameFeaturePlugin systems.
 */
class FSolarisLoadCompilerModule final : public ISolarisLoadCompilerModule
{
	friend struct Private::FSolBuildResultsFactory;

public:
	AUTORTFM_DISABLE FSolarisLoadCompilerModule();

private:
	//~ Begin IModuleInterface interface
	AUTORTFM_DISABLE virtual void StartupModule() override;
	AUTORTFM_DISABLE virtual void ShutdownModule() override;
	//~ End IModuleInterface interface

	//~ Begin ISolarisLoadCompilerModule interface
	virtual void SetCurrentProject(const FString& ProjectName) override;
	virtual FOnBuildStarted& OnBuildStarted() override { return BuildStarted_Delegate; }
	virtual FOnBuildDiagnostic& OnBuildDiagnostic() override { return BuildDiagnostic_Delegate; }
	virtual FOnBuildStatistic& OnBuildStatistic() override { return BuildStatistic_Delegate; }
	virtual FOnBuildDiagnostic& OnBuildAssetsDigestDiagnostic() override { return BuildAssetsDigestDiagnostic_Delegate; }
	virtual FOnBuildComplete& OnBuildComplete() override { return BuildComplete_Delegate; }
	virtual FOnBuildStarted& OnBuildAssetDigestStarted() override { return BuildAssetDigestStarted_Delegate; }
	virtual FOnBuildAssetDigestComplete& OnBuildAssetDigestComplete() override { return BuildAssetDigestComplete_Delegate; }
	virtual FOnExportedMetadataReady& OnExportedMetadataReady() override { return ExportedMetadataReady_Delegate; }
	virtual FOnDeprecatedDefinitionUsageReady& OnDeprecatedDefinitionUsageReady() override { return DeprecatedDefinitionUsageReady_Delegate; }
	virtual const TSharedPtr<ISolIdeSourceProject>& GetSourceProject() const override { return SourceProject; }
	AUTORTFM_DISABLE virtual TSharedPtr<FSolBuildResults> RequestRebuild(FBuildParams Params) override;
	AUTORTFM_DISABLE virtual void FinishLinkingForHotReload() override;
	AUTORTFM_DISABLE virtual TSharedPtr<FSolBuildResults> RequestRebuildAssetDigest() override;
	virtual void ScheduleBuild(TFunction<void(const TSharedRef<FSolBuildResults>&)> CallbackToExecuteAfterBuild = {}) override;
	virtual TSharedRef<FSolBuildResults> GetLastResults() const override;
	virtual TSharedPtr<ISolarisRuntime> GetWorkingRuntime() const override;
	virtual TSharedPtr<ISolarisIde> GetEditorIde() const override{ return EditorIde; }
	virtual bool HasLinkOnLoadCompleted() const override { return bLinkOnLoadComplete; }
	virtual bool HasAllModuleLoadingPhaseCompleted() const override { return ISolarisModule::Get().HaveAllModuleLoadingPhasesCompleted(); }
	virtual TArray<FName> GetUsedPluginDependencies(const FName PluginName) const override;
	virtual TArray<FName> GetUsedAssetDependencies(const FName PluginName) const override;
	virtual bool IsAssetPackageReachableFrom(const FName PluginName, const FName AssetPackageName) const override;
	virtual TSet<FPrimaryAssetId> GetPreloadAssetDependencies(const FName PluginName) const override;
	virtual TSharedPtr<const UE::VersePackage::IAssetUsageGraph> GetAssetUsage(const FName VersePackageName) const override;
	virtual void DenyBuilds() override;
	virtual void AllowBuilds() override;
	virtual bool IsBuildingAllowed() const override;
	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetLocalizationInfo(const uLang::CUTF8String& ProjectName) override;
	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetStringInfo(const uLang::CUTF8String& ProjectName) override;
	virtual void NotifyUseOfExperimentalFeature() override;
	virtual void NotifyUseOfDeprecatedFeature(FUtf8String QualifiedDefinitionName) override;
	virtual void NotifyUseOfDiscontinuedFeature(FUtf8String QualifiedDefinitionName) override;
	virtual const FDeprecatedVerseTypeUsageMarker* FindDeprecatedVerseTypeUsageMarker(const FTopLevelAssetPath& ReflectedTypePath) override;
	virtual void ForEachDeprecatedVerseTypeUsageMarker(TFunctionRef<void(const FTopLevelAssetPath& ReflectedTypePath, const FDeprecatedVerseTypeUsageMarker& Marker)> Visitor) override;
	virtual void SetDiagnosticsToSuppress(TArray<uint16>&& ReferenceCodes) override;
	virtual bool IsDiagnosticSuppressed(uint16 ReferenceCode) const override;
	//~ End ISolarisLoadCompilerModule interface

	AUTORTFM_DISABLE bool JitVniPackages(TArrayView<const FVniPackageDesc*> PackageDescs, IVerseNativeModule::EVniJitTask Task);
	AUTORTFM_DISABLE void BuildAllPackages(const TSharedRef<FSolBuildResults>& BuildResults, FBuildParams Params);
	void DumpMissingEntitlements(const FSolBuildResults&);
	void DumpMissingEntitlementsToFile(const FSolBuildResults&, const FString& FilePath);
	void DumpCompileDiagnostics(const TSharedRef<FSolBuildResults>& BuildResults);
	AUTORTFM_DISABLE void SignalExportedMetadataReady();
	void QueueDeprecatedDefinitionUsageBroadcast(const TSharedRef<FSolBuildResults>& BuildResults);
	void AccumulateVerseDeprecatedDefinitionUsage(const TSharedRef<FSolBuildResults>& BuildResults);
	AUTORTFM_DISABLE void DumpErrors(const TSharedRef<FSolBuildResults>& BuildResults);
	AUTORTFM_DISABLE int32 BuildAllPackagesInternal(const TSharedRef<FSolBuildResults>& BuildResults, FBuildParams Params);
	AUTORTFM_DISABLE void BuildAssetDigestInternal(const TSharedRef<FSolBuildResults>& BuildResults);
	AUTORTFM_DISABLE bool TryLink(const TSharedRef<FSolBuildResults>& BuildResults, bool bRequireCompleteLink);
	void OnNewPluginMounted(IPlugin& InPlugin);
	AUTORTFM_DISABLE void OnVersePluginDismounted(const IPlugin& InPlugin);

	AUTORTFM_DISABLE TSharedPtr<FSolBuildResults> RunRecompileIncremental();
	const TCHAR* GetCurrentProjectName() const;
	AUTORTFM_DISABLE void IngestDeprecatedVerseTypeUsageMarkers(const FSolBuildResults& BuildResults);
	AUTORTFM_DISABLE void IngestPersistentWeakMaps(FSolBuildResults& BuildResults);

	/** Frees what the last Verse build left that this process will not read again. */
	AUTORTFM_DISABLE void ReleaseVerseBuildMemory();

	FString CurrentProjectName;

	TSharedPtr<ISolarisIde> EditorIde;
	TSharedPtr<ISolIdeSourceProject> SourceProject;
	TSharedPtr<ISolIdeSourceProject> SnapshotSourceProject;
	
#if WITH_EDITOR
	FDelegateHandle CookFinishedHandle;
	FDelegateHandle ExportedMetadataCookFinishedHandle;
	FDelegateHandle DeprecatedDefinitionUsageCookFinishedHandle;
#endif

	int32 LatestBuildId = VERSE_INVALID_BUILD_ID;
	
	/// This is used to reference count how many times Verse builds are being denied.
	int32 NumOfBuildBarriers = 0;

	/// A pointer to the internal state for the compiler diagnostics that is active for the current Verse build request.
	TSharedPtr<FSolBuildResults> ActiveResults;

	/// The previously-compiled diagnostics for a prior Verse build request.
	TSharedRef<FSolBuildResults> LastResults;
	
	TArray<uint16> BuildDiagnosticsToSuppress;
	FOnBuildStarted BuildStarted_Delegate;
	FOnBuildDiagnostic BuildDiagnostic_Delegate;
	FOnBuildStatistic BuildStatistic_Delegate;
	FOnBuildDiagnostic BuildAssetsDigestDiagnostic_Delegate;
	FOnBuildComplete BuildComplete_Delegate;
	FOnBuildStarted BuildAssetDigestStarted_Delegate;
	FOnBuildAssetDigestComplete BuildAssetDigestComplete_Delegate;
	FOnExportedMetadataReady ExportedMetadataReady_Delegate;
	FOnDeprecatedDefinitionUsageReady DeprecatedDefinitionUsageReady_Delegate;
	
	bool bLinkOnLoadComplete = false;
	/// Set from outside a Verse compile: something in the level uses an experimental definition.
	bool bUsesNonVerseExperimentalDefinition = false;

	/// Serialized (non-Verse) @deprecated/@discontinued usage: asset/level references to such a Verse type,
	/// reported via NotifyUseOf{Deprecated,Discontinued}Feature and read live (via `this`) at cook-finished.
	bool bUsesSerializedDeprecatedDefinition = false;
	TSet<FUtf8String> UsedSerializedDeprecatedDefinitions;
	bool bUsesSerializedDiscontinuedDefinition = false;
	TSet<FUtf8String> UsedSerializedDiscontinuedDefinitions;

	/// Verse-source usage, unioned across every build in the cook: each build's BuildStatistics only covers what
	/// it compiled, so capturing a single build undercounts (a trailing no-op build would zero it). Read live too.
	TSet<FUtf8String> AccumulatedVerseDeprecatedDefinitions;
	TSet<FUtf8String> AccumulatedVerseDiscontinuedDefinitions;

	/// Predicted-cooked-name -> classification for every @deprecated/@discontinued Verse type definition
	/// (user, digest and external packages alike), recorded by the semantic analyzer as definitions are
	/// compiled and unioned across builds: an incremental build's statistics only cover the packages it
	/// recompiled, so replacing would drop markers for untouched packages. Ingestion runs for every build
	/// (editor save-time scans need the markers too, not just cooks); the map stays bounded by the
	/// deprecated type surface, so per-session growth is negligible.
	TMap<FTopLevelAssetPath, FDeprecatedVerseTypeUsageMarker> DeprecatedVerseTypeUsageMarkers;
	// Lifetime: the sets above (and bUsesNonVerseExperimentalDefinition / DLCPluginMounted) are never reset - the
	// design assumes one cook per process (content worker / DLC commandlet), matching experimental. (FORT-910320.)

	// `true` if and only if DLCNAME command-line flag is specified AND a
	// plugin matching that name has been mounted.
	FString DLCPluginMounted;

	TSharedPtr<uLang::TMap<uLang::CUTF8String, uLang::TArray<uLang::FSolLocalizationInfo>>> LocalizationInfo;
	TSharedPtr<uLang::TMap<uLang::CUTF8String, uLang::TArray<uLang::FSolLocalizationInfo>>> StringInfo;
};

namespace Private
{
struct AUTORTFM_DISABLE FSolBuildResultsFactory
{
	FSolBuildResultsFactory(FSolarisLoadCompilerModule& InCompiler, ESolBuildRequestType InBuildRequestType)
		: Compiler(InCompiler)
		, BuildResults(MakeShared<FSolBuildResults>(Compiler, ++Compiler.LatestBuildId, InBuildRequestType))
	{
		ensureMsgf(!InCompiler.ActiveResults, TEXT("Encountered pre-existing active build result! This indicates that multiple compilations are happening concurrently without the prior build result being cleared first!"));
		Compiler.LastResults = BuildResults;
		Compiler.ActiveResults = BuildResults;

		// Inform our listeners that we are about to start a build
		if (InBuildRequestType == ESolBuildRequestType::Build)
		{
			Compiler.BuildStarted_Delegate.Broadcast(BuildResults);
		}
	}

	// Reading the weak maps goes through `ISolarisIde`, which is AutoRTFM-disabled. Every site that builds a
	// factory is disabled already, so this only makes the existing constraint explicit.
	~FSolBuildResultsFactory()
	{
		// Union this build's deprecated-type markers before anyone reacts to the completed build.
		Compiler.IngestDeprecatedVerseTypeUsageMarkers(*BuildResults);
		Compiler.IngestPersistentWeakMaps(*BuildResults);

		// Inform our listeners that the build has finished
		if (Compiler.ActiveResults)
		{
			if (Compiler.ActiveResults->BuildRequestType == ESolBuildRequestType::Build)
			{
				VERSE_ITERATION_SCOPE(BuildComplete_Broadcast);
				Compiler.BuildComplete_Delegate.Broadcast(Get());
			}
			BuildResults->AssetDigestIde.Reset();
			Compiler.ActiveResults.Reset();
		}
	}

	TSharedRef<FSolBuildResults> Get() const
	{
		return BuildResults;
	}

private:
	FSolarisLoadCompilerModule& Compiler;
	TSharedRef<FSolBuildResults> BuildResults;
};
}

FSolarisLoadCompilerModule::FSolarisLoadCompilerModule()
	: CurrentProjectName()
	, LastResults(MakeShared<FSolBuildResults>())
	, DLCPluginMounted("")
{
}

void FSolarisLoadCompilerModule::StartupModule()
{
	LLM_SCOPE_BYTAG(Verse_Compiler);

	ISolarisModule& SolarisModule = ISolarisModule::Get();
#if WITH_EDITORONLY_DATA
	IPluginManager& PluginManager = IPluginManager::Get();
	PluginManager.OnNewPluginContentMounted().AddRaw(this, &FSolarisLoadCompilerModule::OnNewPluginMounted);
	SolarisModule.OnVersePluginDismounted().AddRaw(this, &FSolarisLoadCompilerModule::OnVersePluginDismounted);
#endif // WITH_EDITORONLY_DATA
#if WITH_VERSE_COMPILER
	SolarisModule.RegisterOnRequestVniJitDelegate(ISolarisModule::FOnRequestVniJit::CreateRaw(this, &FSolarisLoadCompilerModule::JitVniPackages));
	SolarisModule.OnRequestVerseBuild().BindRaw(this, &FSolarisLoadCompilerModule::RunRecompileIncremental);
#endif // WITH_VERSE_COMPILER

	// TODO: Extend this beyond WITH_VERSE_VM. This is limited to the VM for 42.40.
#if WITH_VERSE_VM || defined(__INTELLISENSE__)
	if (GIsEditor)
#endif
	{
		ESolIdeFlags IdeFlags = ESolIdeFlags::WithPackageUsage;
		if (Verse::CVarUseAssetUsage.GetValueOnAnyThread())
		{
			IdeFlags |= ESolIdeFlags::WithAssetUsage;
		}
		// Publish-context only - skip the tree-walk during local UEFN edits.
		if (IsRunningCookCommandlet() && Verse::CVarUseDefinitionUsageTelemetry.GetValueOnAnyThread())
		{
			IdeFlags |= ESolIdeFlags::WithDefinitionUsageTelemetry;
		}
		if (Verse::CVarUseExportMetadata.GetValueOnAnyThread())
		{
			IdeFlags |= ESolIdeFlags::WithVerseExportMetadata;
			UE_LOGF(LogVerseExportMetadata, Display,
				"[VerseExportMetadataInjection] Enabled at startup via Verse.UseExportMetadata. "
				"Set the CVar to false and restart to disable.");
		}
		EditorIde = ISolarisModule::Get().MakeDevEnvironment({ IdeFlags });

		IULangVplModule::Get().SetDevEnv(EditorIde.ToSharedRef());
	}
}

void FSolarisLoadCompilerModule::ShutdownModule()
{
	if (ISolarisModule::IsAvailable())
	{
		ISolarisModule& SolarisModule = ISolarisModule::Get();
#if WITH_EDITORONLY_DATA
		SolarisModule.OnVersePluginMounted().RemoveAll(this);
		SolarisModule.OnVersePluginDismounted().RemoveAll(this);
#endif // WITH_EDITORONLY_DATA
#if WITH_VERSE_COMPILER
		SolarisModule.UnregisterOnRequestVniJitDelegate();
		SolarisModule.OnRequestVerseBuild().Unbind();
#endif	  // WITH_VERSE_COMPILER
	}
#if WITH_EDITOR
	if (CookFinishedHandle.IsValid())
	{
		UE::Cook::FDelegates::CookFinished.Remove(CookFinishedHandle);
		CookFinishedHandle.Reset();
	}
	if (ExportedMetadataCookFinishedHandle.IsValid())
	{
		UE::Cook::FDelegates::CookFinished.Remove(ExportedMetadataCookFinishedHandle);
		ExportedMetadataCookFinishedHandle.Reset();
	}
	if (DeprecatedDefinitionUsageCookFinishedHandle.IsValid())
	{
		UE::Cook::FDelegates::CookFinished.Remove(DeprecatedDefinitionUsageCookFinishedHandle);
		DeprecatedDefinitionUsageCookFinishedHandle.Reset();
	}
#endif
	EditorIde.Reset();
}

void FSolarisLoadCompilerModule::SetCurrentProject(const FString& ProjectName)
{
	AutoRTFM::UnreachableIfClosed();

	LLM_SCOPE_BYTAG(Verse_Compiler);

	CurrentProjectName = ProjectName;

	const FString SnapshotSourceBasePath = FVersePackagePaths::GetDefaultVerseSnapshotSavedDir(GetCurrentProjectName());
	const FString ProjectFilePath =
		FPaths::Combine(SnapshotSourceBasePath, GetCurrentProjectName())
		+ FULangConversionUtils::ULangStrToFString(uLang::ProjectExt);

	TOptional<TSharedRef<ISolIdeSourceProject>> MaybeSnapshot;
	if (ISolarisModule::Get().IsSnapshotValid(SnapshotSourceBasePath))
	{
		MaybeSnapshot = ISolarisModule::Get().GetProjectSource(
			ProjectFilePath,
			MakeNoLoggingIdeDiagnostics());
	}
	if (MaybeSnapshot)
	{
		SnapshotSourceProject = MaybeSnapshot.GetValue();
	}
	else
	{
		SnapshotSourceProject.Reset();
	}
}

TSharedPtr<FSolBuildResults> FSolarisLoadCompilerModule::RequestRebuild(FBuildParams Params)
{
	if (NumOfBuildBarriers > 0)
	{
		return TSharedPtr<FSolBuildResults>();
	}

	// Let in-flight loads finish while the classes this build replaces are still live; otherwise their instances
	// complete loading on the dead classes and their Verse init is skipped. Editor builds only: a session's
	// hot-reload build compiles while its new content is still loading on purpose, commandlets build before
	// loading content, and a full flush from inside the loader or while loading is suspended is fatal.
	if (Verse::CVarFlushAsyncLoadingBeforeBuild.GetValueOnAnyThread()
		&& GIsEditor
		&& !IsRunningCommandlet()
		&& Params.LinkMode != ELinkMode::StartLinkingForHotReload
		&& IsAsyncLoading()
		&& !IsInAsyncLoadingThread()
		&& !IsAsyncLoadingSuspended())
	{
		const double FlushStartSeconds = FPlatformTime::Seconds();
		FlushAsyncLoading();
		UE_LOGF(LogSolLoadCompiler, Display, "Waited %.2f s for in-flight async loads before the Verse build", FPlatformTime::Seconds() - FlushStartSeconds);
	}

	if (ISolarisModule::Get().IsVerseBuildCurrentlyDeferred())
	{
		UE_LOGF(LogSolLoadCompiler, Display,
			"A request was made to execute a Verse build immediately, but there are already one or more Verse-enabled plugins being queued to be handled before a subsequent build operation "
			"will be executed. The Versebuild will still execute immediately, but this indicates potential for a race condition to occur!");
	}

	Private::FSolBuildResultsFactory Factory(*this, ESolBuildRequestType::Build);
	BuildAllPackages(Factory.Get(), Params);
	return Factory.Get();
}

void FSolarisLoadCompilerModule::FinishLinkingForHotReload()
{
	Private::FSolBuildResultsFactory Factory(*this, ESolBuildRequestType::Build);
	TSharedRef<FSolBuildResults> BuildResults = Factory.Get();
	BuildResults->bSuccess = TryLink(BuildResults, true);
	if (BuildResults->bSuccess && ISolarisModule::Get().HaveAllModuleLoadingPhasesCompleted())
	{
		bLinkOnLoadComplete = true;
	}
}

TSharedPtr<FSolBuildResults> FSolarisLoadCompilerModule::RequestRebuildAssetDigest()
{
	if (NumOfBuildBarriers > 0)
	{
		return TSharedPtr<FSolBuildResults>();
	}

	Private::FSolBuildResultsFactory Factory(*this, ESolBuildRequestType::BuildAssetDigest);
	BuildAssetDigestInternal(Factory.Get());
	return Factory.Get();
}

void FSolarisLoadCompilerModule::ScheduleBuild(TFunction<void(const TSharedRef<FSolBuildResults>&)> CallbackToExecuteAfterBuild)
{
	if (NumOfBuildBarriers > 0)
	{
		// TODO: (yiliang.siew) Should combine the build barriers with the scheduling setup as well.
		// Right now we are dropping the callback to execute if this case gets hit, which matches the existing behaviour
		// (where the build would be aborted anyway.)
		return;
	}

	// First, check that all the queued operations for builds have already completed or if not, finish them.
	ISolarisModule::Get().SetShouldScheduleBuild(true);
	ISolarisModule::Get().TryHandlingDeferredPlugins(nullptr, MoveTemp(CallbackToExecuteAfterBuild));
}

TSharedRef<FSolBuildResults> FSolarisLoadCompilerModule::GetLastResults() const
{
	return LastResults;
}

TSharedPtr<ISolarisRuntime> FSolarisLoadCompilerModule::GetWorkingRuntime() const
{
	return ISolarisModule::Get().GetRuntime();
}

TArray<FName> FSolarisLoadCompilerModule::GetUsedPluginDependencies(const FName PluginName) const
{
	TArray<FName> PluginDependencies;
	GetWorkingRuntime()->GetPackagePluginDependencies(PluginName, PluginDependencies);
	return PluginDependencies;
}

TArray<FName> FSolarisLoadCompilerModule::GetUsedAssetDependencies(const FName PluginName) const
{
	using namespace UE::VersePackage;
	using namespace ::Verse::Names;

	TArray<FName> AssetsDependencies;
	GetWorkingRuntime()->ForEachSoftObjectPathReachableFrom(FPackageSet(GetVersePackageNameForContent(PluginName)),
		[&AssetsDependencies](const FSoftObjectPath& Path) { AddAssetPackageOfSortedPath(AssetsDependencies, Path); });
	return AssetsDependencies;
}

bool FSolarisLoadCompilerModule::IsAssetPackageReachableFrom(const FName PluginName, const FName AssetPackageName) const
{
	using namespace UE::VersePackage;
	using namespace ::Verse::Names;

	return GetWorkingRuntime()->
		IsAssetPackageReachableFrom(FPackageSet(GetVersePackageNameForContent(PluginName)), AssetPackageName);
}

TSet<FPrimaryAssetId> FSolarisLoadCompilerModule::GetPreloadAssetDependencies(const FName PluginName) const
{
	using namespace ::Verse::Names;

	TSet<FPrimaryAssetId> PreloadDependencies;
	GetWorkingRuntime()->GetPackagePreloadDependencies(GetVersePackageNameForContent(PluginName), PreloadDependencies);
	return PreloadDependencies;
}

TSharedPtr<const UE::VersePackage::IAssetUsageGraph> FSolarisLoadCompilerModule::GetAssetUsage(const FName VersePackageName) const
{
	return GetWorkingRuntime()->GetPackageAssetUsage(VersePackageName);
}

void FSolarisLoadCompilerModule::DenyBuilds()
{
	++NumOfBuildBarriers;
	return;
}

void FSolarisLoadCompilerModule::AllowBuilds()
{
	if (!ensure(--NumOfBuildBarriers >= 0))
	{
		NumOfBuildBarriers = 0;
	}
}

bool FSolarisLoadCompilerModule::IsBuildingAllowed() const
{
	return NumOfBuildBarriers <= 0;
}

const uLang::TArray<uLang::FSolLocalizationInfo>* FSolarisLoadCompilerModule::GetLocalizationInfo(const uLang::CUTF8String& Name)
{
	if (!LocalizationInfo)
	{
		return nullptr;
	}
	return LocalizationInfo->Find(Name);
}

const uLang::TArray<uLang::FSolLocalizationInfo>* FSolarisLoadCompilerModule::GetStringInfo(const uLang::CUTF8String& Name)
{
	if (!StringInfo)
	{
		return nullptr;
	}
	return StringInfo->Find(Name);
}

bool FSolarisLoadCompilerModule::JitVniPackages(TArrayView<const FVniPackageDesc*> PackageDescs, IVerseNativeModule::EVniJitTask Task)
{
	LLM_SCOPE_BYTAG(Verse_Compiler);

	ISolarisModule& SolarisModule = ISolarisModule::Get();

	const bool bForceCompileFramework = Verse::CVarForceCompileFramework.GetValueOnAnyThread();
	if (bForceCompileFramework)
	{
		for (const FVniPackageDesc* PackageDesc : PackageDescs)
		{
			check((PackageDesc->VerseScope != uLang::Cases<EVerseScope::PublicUser, EVerseScope::InternalUser>));
		}
	}
	TGuardValue<int32> GuardUploadedAtFNVersion = ISolarisModule::GuardUploadedAtFNVersionForFrameworkCompile(bForceCompileFramework);

	bool bSuccess = true;
	if (Task == IVerseNativeModule::EVniJitTask::Build)
	{
		Private::FSolBuildResultsFactory Factory(*this, ESolBuildRequestType::JitVniPackage);

		// Make a source project from the package and its dependencies
		// Force load dependency modules
		TSharedRef<ISolarisIdeDiagnostics> IdeDiagnostics = Factory.Get()->MakeBuildDiagnostics();
		TOptional<TSharedRef<ISolIdeSourceProject>> MaybeSourceProject = SolarisModule.CreateVniProjectSource(
			GetCurrentProjectName(),
			PackageDescs,
			IdeDiagnostics);
		if (!MaybeSourceProject)
		{
			return false;
		}

		// Mark existing packages as external so they will not be rebuilt
		FSolIdeBuildSettings BuildSettings{
			.LinkSettings = uLang::SBuildParams::ELinkParam::Default,
			.bGenerateDigests = true,
			.bGenerateCode = true,
			.bGenerateAutoRTFMBytecode = Private::ShouldGenerateAutoRTFMBytecode(),
			.bGenerateAutoRTFMBytecodeForBPVerse = false};
		uLang::SBuildParams BuildParams{
			._bGenerateDigests = BuildSettings.bGenerateDigests,
			._bGenerateCode = BuildSettings.bGenerateCode,
			._bGenerateAutoRTFMBytecode = BuildSettings.bGenerateAutoRTFMBytecode};
		if (SolarisModule.IncrementalizeProjectSource(*MaybeSourceProject, BuildParams))
		{
			// Compile
			TSharedPtr<ISolarisIde> VniIde = SolarisModule.MakeDevEnvironment({});
			VniIde->SetSourceProject(*MaybeSourceProject);
			bSuccess = VniIde->BuildAll(BuildSettings, IdeDiagnostics);
		}
	}
	else // Task == IVerseNativeModule::EVniJitTask::ReLink
	{
		Private::FSolBuildResultsFactory Factory(*this, ESolBuildRequestType::JitVniPackage);
		bSuccess = TryLink(Factory.Get(), true);
		ensureAlwaysMsgf(bSuccess, TEXT("Linking of VNI JIT compile failed but must succeed so they are immediately usable."));
	}

	return bSuccess;
}

static TOptional<uint8> GetExitOnVerseFailureReturnCode()
{
	if (FParse::Param(FCommandLine::Get(), TEXT("ExitFailureOnVerseCompileFailure")))
	{
		return EXIT_FAILURE;
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ExitSuccessOnVerseCompileFailure")))
	{
		if (Verse::bExitFailureOnVerseCompileFailure)
		{
			return EXIT_FAILURE;
		}
		return EXIT_SUCCESS;
	}
	return {};
}

void FSolarisLoadCompilerModule::BuildAllPackages(const TSharedRef<FSolBuildResults>& BuildResults, FBuildParams Params)
{
	using namespace ::Verse::Names;

#if WITH_EDITOR && WITH_VERSE_COMPILER
	const FVerseBuildCookScope BuildCookScope;
#endif
	const uint32 NumPackagesCompiled = BuildAllPackagesInternal(BuildResults, Params);

	DumpMissingEntitlements(*BuildResults);
	DumpCompileDiagnostics(BuildResults);
	QueueDeprecatedDefinitionUsageBroadcast(BuildResults);
	SignalExportedMetadataReady();
	FString AssetDigestFileName;
	FString PluginName;
	if (FParse::Value(FCommandLine::Get(), TEXT("VerseAssetDigestFile="), AssetDigestFileName) &&
		(FParse::Value(FCommandLine::Get(), TEXT("DLCNAME="), PluginName) || FParse::Value(FCommandLine::Get(), TEXT("FastCookPlugin="), PluginName)))
	{
		ISolarisModule& Module = ISolarisModule::Get();
		FVerseProjectContainer Project;
		Module.GetVersePackages(Project, [&PluginName](FVersePackageContainer& Package)
		{
			return
				Package.Name == PluginName &&
				Package.Settings.VerseScope == EVersePackageScope::PublicUser &&
				Package.PackageType == EVersePackageType::Content;
		});
		const TArray<FVersePackageContainer>& Packages = Project.Packages;
		if (!Packages.IsEmpty())
		{
			ULANG_ASSERT(Packages.Num() == 1);
			const FVersePackageContainer& UserPackage = Packages[0];
			const FName AssetsPackageName(GetVersePackageNameForAssets(FStringView(UserPackage.Name)));
			TSharedPtr<ISolarisRuntime> Runtime = GetWorkingRuntime();
			ULANG_ASSERT(Runtime);
			if (TOptional<FVersionedDigestCode> DigestCode = Runtime->GetDigestCodeForPackage(AssetsPackageName))
			{
				if (!FFileHelper::SaveArrayToFile(DigestCode->Code, *AssetDigestFileName))
				{
					BuildResults->bSuccess = false;
				}
			}
		}
	}
	
	// Do not exit until after at least building DLC.  If DLC is not specified, don't exit here.
	if (!DLCPluginMounted.IsEmpty())
	{
		// NOTE: (yiliang.siew) In the Content Worker, this should _always_ be indicative of a problem , because we're
		// explicitly attempting to cook a given plugin (by virtue of passing the `DLCNAME` argument). Even if we later
		// add functionality to know if a user GFP needs to be recompiled for incremental purposes by checking if the
		// Verse sources have changed, we _always_ want to recook in the Content Worker regardless since the way we
		// generate bytecode in general might have been updated, etc. that necessitates a re-cook anyway.
		if (NumPackagesCompiled == 0)
		{
			// TODO: (yiliang.siew) Make this an error and block the content worker only if we know that the packages do contain Verse.
			// Otherwise asset-only plugins (like for FAB assets) will incorrectly trigger this check.
			UE_LOGF(LogSolLoadCompiler, Verbose, "Since no Verse packages were compiled, the user GameFeaturePlugin: %ls will not have any Verse cooked for it!", *DLCPluginMounted);
		}

		DumpErrors(BuildResults);

		// Command line argument that forces the engine to exit if verse compilation fails. This is useful for processing commandlets like the cooker where it doesn't make sense
		// to continue if the scripts have failed to compile
		if (!BuildResults->bSuccess)
		{
			if (auto ReturnCode = GetExitOnVerseFailureReturnCode())
			{
				if (ReturnCode == EXIT_SUCCESS)
				{
					UE_LOGF(LogSolLoadCompiler, Display, "Forcing exit after Verse compilation failure due to command line parameter");
				}
				else
				{
					UE_LOGF(LogSolLoadCompiler, Error, "Forcing exit after Verse compilation failure due to command line parameter");
				}
				FPlatformMisc::RequestExitWithStatus(/*Force=*/ true, /*ReturnCode=*/ *ReturnCode);
			}
		}

		// Command line argument that forces the engine to exit immediately after verse compilation completes. This is useful for cases where we are only interested in compiling
		// verse and not continuing with subsequent processing. An example of this would be some kind of verse compilation test commandlet that just wants to create the
		// generated class objects and then exit immediately.
		if (FParse::Param(FCommandLine::Get(), TEXT("ExitAfterVerseCompile")))
		{
			if (!BuildResults->bSuccess)
			{
				UE_LOGF(LogSolLoadCompiler, Error, "Forcing exit after Verse compilation failure due to command line parameter -ExitAfterVerseCompile");
				FPlatformMisc::RequestExitWithStatus(/*Force=*/ true, /*ReturnCode=*/ EXIT_FAILURE);
			}
			else
			{
				UE_LOGF(LogSolLoadCompiler, Display, "Forcing exit after successful Verse compilation due to command line parameter -ExitAfterVerseCompile");
				FPlatformMisc::RequestExitWithStatus(/*Force=*/ true, /*ReturnCode=*/ EXIT_SUCCESS);
			}
		}
	}
}

namespace {
struct FArchiveUtf8Stream
{
	using Ch = FUtf8String::ElementType;

	void Put(Ch Arg)
	{
		char Char = static_cast<char>(Arg);
		Archive << Char;
	}

	void Flush()
	{
		Archive.Flush();
	}

	FArchive& Archive;
};

using FArchiveUtf8Writer = rapidjson::Writer<
	FArchiveUtf8Stream,
	rapidjson::UTF8<FArchiveUtf8Stream::Ch>,
	rapidjson::UTF8<FArchiveUtf8Stream::Ch>,
	rapidjson::CrtAllocator,
	rapidjson::kWriteNanAndInfFlag>;
}

void FSolarisLoadCompilerModule::DumpMissingEntitlements(const FSolBuildResults& BuildResults)
{
	FString MissingEntitlementsPath;
	if (!FParse::Value(FCommandLine::Get(), TEXT("VerseMissingEntitlementsFile="), MissingEntitlementsPath))
	{
		return;
	}
	DumpMissingEntitlementsToFile(BuildResults, MissingEntitlementsPath);
}

void FSolarisLoadCompilerModule::DumpMissingEntitlementsToFile(const FSolBuildResults& BuildResults, const FString& MissingEntitlementsPath)
{
	TUniquePtr<FArchive> MissingEntitlementsArchive{IFileManager::Get().CreateFileWriter(*MissingEntitlementsPath, 0)};
	if (!MissingEntitlementsArchive)
	{
		UE_LOGF(LogSolLoadCompiler, Error, "Failed to open '%ls' for writing.", *MissingEntitlementsPath);
		return;
	}
	FArchiveUtf8Stream Stream{*MissingEntitlementsArchive};
	FArchiveUtf8Writer Writer{Stream};
	Writer.StartObject();
	Writer.Key(UTF8TEXT("version"));
	Writer.Int64(0);
	Writer.Key(UTF8TEXT("missingEntitlements"));
	Writer.StartArray();
	for (const FUtf8String& MissingEntitlement : BuildResults.BuildStatistics.MissingEntitlements)
	{
		Writer.String(*MissingEntitlement, MissingEntitlement.Len());
	}
	Writer.EndArray();
	Writer.EndObject();
	MissingEntitlementsArchive->Close();
	if (MissingEntitlementsArchive->IsError())
	{
		UE_LOGF(LogSolLoadCompiler, Error, "Failed to write '%ls': MissingEntitlementsArchive->IsError() == true.", *MissingEntitlementsPath);
	}
	if (MissingEntitlementsArchive->IsCriticalError())
	{
		UE_LOGF(LogSolLoadCompiler, Error, "Failed to write '%ls': MissingEntitlementsArchive->IsCriticalError() == true.", *MissingEntitlementsPath);
	}
}

void FSolarisLoadCompilerModule::SignalExportedMetadataReady()
{
#if WITH_EDITOR
	// see notes in DumpCompileDiagnostics: the following the same pattern to implement this on-finished-cooking DLC event
	if (DLCPluginMounted.IsEmpty())
	{
		return;
	}
	if (!IsRunningCookCommandlet())
	{
		return;
	}
	if (ExportedMetadataCookFinishedHandle.IsValid())
	{
		// Replace any previously queued callback, so that we only fire the event once with the latest data
		UE::Cook::FDelegates::CookFinished.Remove(ExportedMetadataCookFinishedHandle);
	}
	ExportedMetadataCookFinishedHandle = UE::Cook::FDelegates::CookFinished.AddLambda(
		[this](UE::Cook::ICookInfo& CookInfo)
		{
			// Unregister ourselves so we only run once
			ON_SCOPE_EXIT
			{
				UE::Cook::FDelegates::CookFinished.Remove(ExportedMetadataCookFinishedHandle);
				ExportedMetadataCookFinishedHandle.Reset();
			};
			// CookFinished fires for every cook type; restrict cook commandlets like DumpCompileDiagnostics does.
			if (CookInfo.GetCookType() != UE::Cook::ECookType::ByTheBook)
			{
				return;
			}

			const TSharedPtr<ISolarisRuntime> Runtime = GetWorkingRuntime();
			if (!Runtime.IsValid())
			{
				UE_LOGF(LogSolLoadCompiler, Warning, "No working Verse runtime at cook finish; exported-metadata event not broadcast.");
				return;
			}
			ExportedMetadataReady_Delegate.Broadcast(CookInfo.GetDLCName(), Runtime->GetAllExportedMetadata());
		});
#endif
}

void FSolarisLoadCompilerModule::AccumulateVerseDeprecatedDefinitionUsage(const TSharedRef<FSolBuildResults>& BuildResults)
{
	// Each build's BuildStatistics only covers the packages it compiled, so accumulate rather than capture.
	AccumulatedVerseDeprecatedDefinitions.Append(BuildResults->BuildStatistics.UsedDeprecatedDefinitions);
	AccumulatedVerseDiscontinuedDefinitions.Append(BuildResults->BuildStatistics.UsedDiscontinuedDefinitions);
}

void FSolarisLoadCompilerModule::QueueDeprecatedDefinitionUsageBroadcast(const TSharedRef<FSolBuildResults>& BuildResults)
{
#if WITH_EDITOR
	// Same conditions as DumpCompileDiagnostics, minus the -VerseCompileDiagnosticsFile= requirement.
	if (DLCPluginMounted.IsEmpty())
	{
		return;
	}
	if (!IsRunningCookCommandlet())
	{
		return;
	}
	AccumulateVerseDeprecatedDefinitionUsage(BuildResults);
	if (DeprecatedDefinitionUsageCookFinishedHandle.IsValid())
	{
		// The lambda reads every set live, so re-registering cannot change what it reports.
		return;
	}
	DeprecatedDefinitionUsageCookFinishedHandle = UE::Cook::FDelegates::CookFinished.AddLambda(
		[this](UE::Cook::ICookInfo& CookInfo)
		{
			ON_SCOPE_EXIT
			{
				UE::Cook::FDelegates::CookFinished.Remove(DeprecatedDefinitionUsageCookFinishedHandle);
				DeprecatedDefinitionUsageCookFinishedHandle.Reset();
			};
			// CookFinished fires for every cook type.
			if (CookInfo.GetCookType() != UE::Cook::ECookType::ByTheBook)
			{
				return;
			}

			const FVerseDeprecatedDefinitionUsage Usage
			{
				AccumulatedVerseDeprecatedDefinitions,
				AccumulatedVerseDiscontinuedDefinitions,
				UsedSerializedDeprecatedDefinitions,
				UsedSerializedDiscontinuedDefinitions
			};
			DeprecatedDefinitionUsageReady_Delegate.Broadcast(CookInfo.GetDLCName(), Usage);
		});
#endif // WITH_EDITOR
}

void FSolarisLoadCompilerModule::DumpCompileDiagnostics(const TSharedRef<FSolBuildResults>& BuildResults)
{
	using namespace ::Verse::Names;

#if WITH_EDITOR
	FString CompileDiagnosticsFileName;
	if (!FParse::Value(FCommandLine::Get(), TEXT("VerseCompileDiagnosticsFile="), CompileDiagnosticsFileName))
	{
		return;
	}
	// NOTE: (yiliang.siew) This ensures that we only add this on-finished-cooking lambda when we have actually compiled the project
	// in question, so as to avoid writing out unrelated `CompileDiagnostics.json` files when we compile things like the `FortniteGame` project on startup,
	// which does not include the sources that are actually being cooked.
	// We also check for `bUsesNonVerseExperimentalDefinition`, which is set outside of the Verse compiler itself, so that we still write out
	// this `CompileDiagnostics.json` file even if there are no Verse packages that were actually compiled, but instances of
	// experimental classes are still present in the level that flip said bit.
	if (DLCPluginMounted.IsEmpty())
	{
		return;
	}
	if (!IsRunningCookCommandlet())
	{
		return;
	}
	AccumulateVerseDeprecatedDefinitionUsage(BuildResults);
	// Defer writing out the compile diagnostics metadata file until cooking is complete.
	// This give things other than Verse compilation a chance to call FSolarisLoadCompiler::NotifyUseOfExperimentalFeature.
	if (CookFinishedHandle.IsValid())
	{
		// Replace any previously queued callback, so that we only write the file once with the latest data
		UE::Cook::FDelegates::CookFinished.Remove(CookFinishedHandle);
	}
	CookFinishedHandle = UE::Cook::FDelegates::CookFinished.AddLambda(
		[this,
		 CompileDiagnosticsFileName = MoveTemp(CompileDiagnosticsFileName),
		 DLCPluginName = DLCPluginMounted,
		 NumEntitlementSubclasses = BuildResults->BuildStatistics.NumEntitlementSubclasses,
		 UsedExperimentalDefinitions = BuildResults->BuildStatistics.UsedExperimentalDefinitions,
		 NumPackagesCompiled = BuildResults->NumPackagesCompiled]
		(UE::Cook::ICookInfo& CookInfo)
		{
			// Unregister ourselves so we only run once
			ON_SCOPE_EXIT
			{
				UE::Cook::FDelegates::CookFinished.Remove(CookFinishedHandle);
				CookFinishedHandle.Reset();
			};

			if (CookInfo.GetCookType() != UE::Cook::ECookType::ByTheBook)
			{
				return;
			}
			
			TUniquePtr<FArchive> CompileDiagnosticsFile{IFileManager::Get().CreateFileWriter(*CompileDiagnosticsFileName, 0)};
			if (!CompileDiagnosticsFile)
			{
				UE_LOGF(LogSolLoadCompiler, Error, "Failed to open '%ls' for writing.", *CompileDiagnosticsFileName);
				return;
			}

			// Read the weak maps from the compiled package registry.
			// The registry outlives a single build, so an incremental build that recompiled none of the
			// packages declaring weak maps still reports the real totals. It also outlives a single project:
			// this file describes the DLC being cooked, so ask only for that plugin's Verse package rather
			// than for every package this process happens to have compiled.
			TArray<FName> PersistentWeakMaps;
			TArray<FName> PersistentExternalWriteWeakMaps;
			const bool bGotWeakMaps = ISolarisModule::Get().GetRuntime()->GetPackagePersistentWeakMaps(
				GetVersePackageNameForContent(*DLCPluginName),
				PersistentWeakMaps,
				PersistentExternalWriteWeakMaps);

			if (bGotWeakMaps)
			{
				UE_LOGF(LogSolLoadCompiler, Verbose, "Verse persistence for '%ls': %d persistent weak map(s), %d of them externally writable.",
					*DLCPluginName,
					PersistentWeakMaps.Num(),
					PersistentExternalWriteWeakMaps.Num());
			}
			else
			{
				UE_LOGF(LogSolLoadCompiler, Verbose, "We did not find any info for DLCPluginName '%ls', will write 0 weak map counts for this package.",
					*DLCPluginName);
			}

			if (UE_LOG_ACTIVE(LogSolLoadCompiler, Verbose))
			{
				for (const FName& PersistentWeakMap : PersistentWeakMaps)
				{
					UE_LOGF(LogSolLoadCompiler, Verbose, "  %ls%ls", *PersistentWeakMap.ToString(),
						PersistentExternalWriteWeakMaps.Contains(PersistentWeakMap) ? TEXT(" (external write)") : TEXT(""));
				}
			}

			FArchiveUtf8Stream Stream{*CompileDiagnosticsFile};
			FArchiveUtf8Writer Writer{Stream};
			Writer.StartObject();
			Writer.Key(UTF8TEXT("version"));
			Writer.Int64(0);
			Writer.Key(UTF8TEXT("numPersistentWeakMaps"));
			Writer.Int64(PersistentWeakMaps.Num());
			Writer.Key(UTF8TEXT("numPersistentExternalWriteWeakMaps"));
			Writer.Int64(PersistentExternalWriteWeakMaps.Num());
			Writer.Key(UTF8TEXT("persistentWeakMaps"));
			Writer.StartArray();
			for (const FName& N : PersistentWeakMaps)
			{
				FUtf8String S = N.ToUtf8String();
				Writer.String(*S, S.Len());
			}
			Writer.EndArray();
			Writer.Key(UTF8TEXT("persistentExternalWriteWeakMaps"));
			Writer.StartArray();
			for (const FName& N : PersistentExternalWriteWeakMaps)
			{
				FUtf8String S = N.ToUtf8String();
				Writer.String(*S, S.Len());
			}
			Writer.EndArray();
			Writer.Key(UTF8TEXT("numProductSubclasses"));
			Writer.Int64(NumPackagesCompiled > 0 ? NumEntitlementSubclasses : 0);
			Writer.Key(UTF8TEXT("bUsesExperimentalDefinition"));
			Writer.Bool(bUsesNonVerseExperimentalDefinition || !UsedExperimentalDefinitions.IsEmpty());
			Writer.Key(UTF8TEXT("bUsesNonVerseExperimentalDefinition"));
			Writer.Bool(bUsesNonVerseExperimentalDefinition);
			Writer.Key(UTF8TEXT("usedVerseExperimentalDefinitions"));
			Writer.StartArray();
			for (const FUtf8String& UsedExperimentalDefinition : UsedExperimentalDefinitions)
			{
				Writer.String(*UsedExperimentalDefinition, UsedExperimentalDefinition.Len());
			}
			Writer.EndArray();
			Writer.Key(UTF8TEXT("bUsesDeprecatedDefinition"));
			Writer.Bool(bUsesSerializedDeprecatedDefinition || !AccumulatedVerseDeprecatedDefinitions.IsEmpty());
			Writer.Key(UTF8TEXT("bUsesSerializedDeprecatedDefinition"));
			Writer.Bool(bUsesSerializedDeprecatedDefinition);
			Writer.Key(UTF8TEXT("usedVerseDeprecatedDefinitions"));
			Writer.StartArray();
			for (const FUtf8String& UsedDeprecatedDefinition : AccumulatedVerseDeprecatedDefinitions)
			{
				Writer.String(*UsedDeprecatedDefinition, UsedDeprecatedDefinition.Len());
			}
			Writer.EndArray();
			Writer.Key(UTF8TEXT("usedSerializedDeprecatedDefinitions"));
			Writer.StartArray();
			for (const FUtf8String& UsedSerializedDeprecatedDefinition : UsedSerializedDeprecatedDefinitions)
			{
				Writer.String(*UsedSerializedDeprecatedDefinition, UsedSerializedDeprecatedDefinition.Len());
			}
			Writer.EndArray();
			Writer.Key(UTF8TEXT("bUsesDiscontinuedDefinition"));
			Writer.Bool(bUsesSerializedDiscontinuedDefinition || !AccumulatedVerseDiscontinuedDefinitions.IsEmpty());
			Writer.Key(UTF8TEXT("bUsesSerializedDiscontinuedDefinition"));
			Writer.Bool(bUsesSerializedDiscontinuedDefinition);
			Writer.Key(UTF8TEXT("usedVerseDiscontinuedDefinitions"));
			Writer.StartArray();
			for (const FUtf8String& UsedDiscontinuedDefinition : AccumulatedVerseDiscontinuedDefinitions)
			{
				Writer.String(*UsedDiscontinuedDefinition, UsedDiscontinuedDefinition.Len());
			}
			Writer.EndArray();
			Writer.Key(UTF8TEXT("usedSerializedDiscontinuedDefinitions"));
			Writer.StartArray();
			for (const FUtf8String& UsedSerializedDiscontinuedDefinition : UsedSerializedDiscontinuedDefinitions)
			{
				Writer.String(*UsedSerializedDiscontinuedDefinition, UsedSerializedDiscontinuedDefinition.Len());
			}
			Writer.EndArray();
			Writer.EndObject();

			// Always explicitly close to catch errors from flush/close
			CompileDiagnosticsFile->Close();
			if (CompileDiagnosticsFile->IsError())
			{
				UE_LOGF(LogSolLoadCompiler, Error, "Failed to write '%ls': CompileDiagnosticsFile->IsError() == true.", *CompileDiagnosticsFileName);
			}
			if (CompileDiagnosticsFile->IsCriticalError())
			{
				UE_LOGF(LogSolLoadCompiler, Error, "Failed to write '%ls': CompileDiagnosticsFile->IsCriticalError() == true.", *CompileDiagnosticsFileName);
			}
		});
#endif // WITH_EDITOR
}

static void WriteIntPoint(auto& Writer, const FIntPoint& Arg)
{
	Writer.StartObject();
	Writer.Key(UTF8TEXT("x"));
	Writer.Int64(Arg.X);
	Writer.Key(UTF8TEXT("y"));
	Writer.Int64(Arg.Y);
	Writer.EndObject();
}

static void WriteDiagnosticInfo(auto& Writer, const Verse::FDiagnosticInfo& Info)
{
	Writer.StartObject();
	Writer.Key(UTF8TEXT("message"));
	Writer.String(reinterpret_cast<const FUtf8String::ElementType*>(TCHAR_TO_UTF8(*Info.Message)));
	Writer.EndObject();
}

static void WriteDiagnosticLocus(auto& Writer, const Verse::FDiagnosticLocus Locus)
{
	Writer.StartObject();
	Writer.Key(UTF8TEXT("filePath"));
	Writer.String(reinterpret_cast<const FUtf8String::ElementType*>(TCHAR_TO_UTF8(*Locus.FilePath)));
	Writer.Key(UTF8TEXT("rowSpan"));
	WriteIntPoint(Writer, Locus.RowSpan);
	Writer.Key(UTF8TEXT("colSpan"));
	WriteIntPoint(Writer, Locus.ColSpan);
	Writer.EndObject();
}

void FSolarisLoadCompilerModule::DumpErrors(const TSharedRef<FSolBuildResults>& BuildResults)
{
#if WITH_EDITOR
	FString FileName;
	if (!FParse::Value(FCommandLine::Get(), TEXT("VerseErrorDiagnosticsFile="), FileName))
	{
		return;
	}
	if (DLCPluginMounted.IsEmpty())
	{
		return;
	}
	TUniquePtr<FArchive> Archive{IFileManager::Get().CreateFileWriter(*FileName, 0)};
	if (!Archive)
	{
		UE_LOGF(LogSolLoadCompiler, Error, "Failed to open '%ls' for writing.", *FileName);
		return;
	}

	FArchiveUtf8Stream Stream{*Archive};
	FArchiveUtf8Writer Writer{Stream};
	Writer.StartObject();
	Writer.Key(UTF8TEXT("version"));
	Writer.Int64(0);
	Writer.Key(UTF8TEXT("errors"));
	Writer.StartArray();
	for (const FSolDiagnostic& Diagnostic : BuildResults->BuildDiagnostics)
	{
		if (!Diagnostic.IsBuildFailure())
		{
			continue;
		}
		Writer.StartObject();
		Writer.Key(UTF8TEXT("info"));
		WriteDiagnosticInfo(Writer, Diagnostic.Info);
		Writer.Key(UTF8TEXT("location"));
		WriteDiagnosticLocus(Writer, Diagnostic.Location);
		Writer.EndObject();
	}
	Writer.EndArray();
	Writer.EndObject();

	// Always explicitly close to catch errors from flush/close
	Archive->Close();
	if (Archive->IsError())
	{
		UE_LOGF(LogSolLoadCompiler, Error, "Failed to write '%ls': Archive->IsError() == true.", *FileName);
	}
	if (Archive->IsCriticalError())
	{
		UE_LOGF(LogSolLoadCompiler, Error, "Failed to write '%ls': Archive->IsCriticalError() == true.", *FileName);
	}
#endif // WITH_EDITOR
}

int32 FSolarisLoadCompilerModule::BuildAllPackagesInternal(const TSharedRef<FSolBuildResults>& BuildResults, FBuildParams Params)
{
	LLM_SCOPE_BYTAG(Verse_Compiler);
	VERSE_ITERATION_SCOPE(SolarisLoadCompiler_BuildAllPackages);

	if (NumOfBuildBarriers > 0)
	{
		BuildResults->bSuccess = false;
		return 0;
	}

	ISolarisModule& SolarisModule = ISolarisModule::Get();

	// Below we may elide the build if there are no actual packages to compile, but it's still important that we
	// Do some basic maintenance of the editor state. For example, we still want to update the BuildId since we've
	// potentially already established the build number elsewhere and also fire both the build-startedand 
	// build-completed delegates because there is a lot of unknown state changes that may live on the other side of
	// the callbacks.

	const double StartTime = FPlatformTime::Seconds();

	// NOTE: (yiliang.siew) If the previous build was from a rollback compile against an older Verse snapshot, perform the
	// build fresh rather than relying on any cached artifacts.
	if (GetLastResults()->bIsBuildFromSnapshot)
	{
		SolarisModule.InvalidateCachedAllVersePackages();
	}

	// Create project and handle errors that might occur
	TSharedRef<ISolarisIdeDiagnostics> IdeDiagnostics = GetExitOnVerseFailureReturnCode() == EXIT_SUCCESS?
		BuildResults->MakeBuildDiagnosticsLogAsSuccess() :
		BuildResults->MakeBuildDiagnostics();
	TOptional<TSharedRef<ISolIdeSourceProject>> MaybeSourceProject = SolarisModule.CreateProjectSource(
		GetCurrentProjectName(),
		Params.BuildMode,
		IdeDiagnostics,
		Params.PackagesToOverwriteForHotReload);

	if (!MaybeSourceProject)
	{
		// Inform our listeners that the project could not be created
		UE_LOGF(LogSolLoadCompiler, Error, "Global Verse compile failed: Could not create project!");
		BuildResults->bSuccess = false;
		return 0;
	}

	// Store project and build if create was successful
	TSharedPtr<ISolarisIde> BuildIde;
#if WITH_VERSE_VM || defined(__INTELLISENSE__)
	const bool bUseEditorIde = GIsEditor;
#else
	const bool bUseEditorIde = true;
#endif
	if (bUseEditorIde)
	{
		SourceProject = *MaybeSourceProject;

		// NOTE: (yiliang.siew) Ensure that we always have a valid `ISolarisIde` pointer since the Verse Explorer
		// requires it to initialize, and the tab for it can be left open in the UI layout on startup which does
		// not require an incremental build when the editor launches.
		check(EditorIde);

		BuildIde = EditorIde;
	}
	else
	{
		BuildIde = ISolarisModule::Get().MakeDevEnvironment({});
	}
	BuildIde->SetSourceProject(*MaybeSourceProject);
	BuildResults->bAssetUsageGraphed = EnumHasAnyFlags(BuildIde->GetConfig().Flags, ESolIdeFlags::WithAssetUsage);

	const uLang::SBuildParams::ELinkParam LinkParam = Params.LinkMode == ELinkMode::Complete ? uLang::SBuildParams::ELinkParam::RequireComplete : uLang::SBuildParams::ELinkParam::Default;
	
	// Without the AutoRTFM runtime the generated code is never executed transactionally.
	const bool bSkipRuntimeArtifacts = Private::ShouldSkipRuntimeArtifacts();
	const bool bAutoRTFMRuntimeEnabled = AutoRTFM::ForTheRuntime::IsAutoRTFMRuntimeEnabled();
	const bool bDefaultGenerateAutoRTFMBytecode = Private::ShouldGenerateAutoRTFMBytecode();
	const bool bGenerateAutoRTFMBytecode = bDefaultGenerateAutoRTFMBytecode && (!bSkipRuntimeArtifacts || bAutoRTFMRuntimeEnabled);
	if (bSkipRuntimeArtifacts)
	{
		UE_LOGF(LogSolLoadCompiler, Display, "Skipping Verse runtime artifacts: no debug data, AutoRTFM bytecode %s (default %s, AutoRTFM runtime %s).",
			bGenerateAutoRTFMBytecode ? "generated" : "skipped",
			bDefaultGenerateAutoRTFMBytecode ? "generated" : "skipped",
			bAutoRTFMRuntimeEnabled ? "enabled" : "disabled");
	}

	// Each overwritten package replaces its assets package too
	uLang::TArray<uLang::CUTF8String> PackageNamesToOverwriteForHotReload;
	if (Params.PackagesToOverwriteForHotReload)
	{
		for (const FVersePackageContainer& Package : Params.PackagesToOverwriteForHotReload->Packages)
		{
			PackageNamesToOverwriteForHotReload.Add(FULangConversionUtils::FStringToULangStr(Package.Name));
			PackageNamesToOverwriteForHotReload.Add(FULangConversionUtils::FStringToULangStr(FString(Verse::Names::GetVersePackageNameForAssets(FStringView(Package.Name)))));
		}
	}

	// Mark existing packages as external so they will not be rebuilt
	FSolIdeBuildSettings BuildSettings{
		.MaxNumPersistentVars = Verse::CVarMaxNumPersistentVars.GetValueOnAnyThread(),
		.MaxNumConcreteEntitlementSubclasses = Verse::CVarMaxNumConcreteEntitlementSubclasses.GetValueOnAnyThread(),
		.LinkSettings = LinkParam,
		.bGenerateDigests = true,
		.bGenerateCode = true,
		.bGenerateAutoRTFMBytecode = bGenerateAutoRTFMBytecode,
		// BPVerse packages get no AutoRTFM variant: their reflected native calls are not AutoRTFM-instrumented, and the
		// editor never runs them under the AutoRTFM runtime. Standard packages in the same build keep theirs.
		.bGenerateAutoRTFMBytecodeForBPVerse = false,
		.bGenerateDebugData = !bSkipRuntimeArtifacts,
		.PackagesToOverwriteForHotReload = MoveTemp(PackageNamesToOverwriteForHotReload)};
	uLang::SBuildParams BuildParams{
		._bGenerateDigests = BuildSettings.bGenerateDigests,
		._bGenerateCode = BuildSettings.bGenerateCode,
		._bGenerateAutoRTFMBytecode = BuildSettings.bGenerateAutoRTFMBytecode};
	// Passing the diagnostics sink re-emits what each package cached as it is marked external, so packages
	// this build skips still report their warnings. Also covers the build that compiles nothing at all.
	// Editor only: it has already compiled everything by publish time, so the publish build recompiles nothing.
	// The cook starts from an empty registry, and its statistics compose the @experimental publish signal.
	const bool bReplayCachedStatistics = GIsEditor && !IsRunningCommandlet();

	auto RefreshProjectLocalizationInfo = [&]()
	{
		uLang::TSPtr<uLang::CProgramBuildManager> BuildManager = BuildIde->GetBuildManager();
		if (!BuildManager.IsValid())
		{
			return;
		}
		uLang::CUTF8String Name = BuildManager->GetSourceProject()->GetName();
		uLang::TArray<uLang::FSolLocalizationInfo> ProjectLocalizationInfo;
		uLang::TArray<uLang::FSolLocalizationInfo> ProjectStringInfo;
		const TSharedRef<ISolarisRuntime> Runtime = SolarisModule.GetRuntime();
		for (const uLang::CSourceProject::SPackage& Package : BuildManager->GetSourceProject()->_Packages)
		{
			Runtime->GetPackageLocalizationInfo(FULangConversionUtils::ULangStrToFName(Package._Package->GetName()), ProjectLocalizationInfo, ProjectStringInfo);
		}
		BuildManager->TakeLocalizationInfo();
		BuildManager->TakeStringInfo();
		if (!LocalizationInfo)
		{
			LocalizationInfo = MakeShared<uLang::TMap<uLang::CUTF8String, uLang::TArray<uLang::FSolLocalizationInfo>>>();
		}
		LocalizationInfo->Insert(Name, Move(ProjectLocalizationInfo));
		if (!StringInfo)
		{
			StringInfo = MakeShared<uLang::TMap<uLang::CUTF8String, uLang::TArray<uLang::FSolLocalizationInfo>>>();
		}
		StringInfo->Insert(Move(Name), Move(ProjectStringInfo));
	};

	const int NumPackagesToCompile = SolarisModule.IncrementalizeProjectSource(
		*MaybeSourceProject, BuildParams, Params.BuildMode, /*OutOutcome =*/nullptr, &IdeDiagnostics.Get(), bReplayCachedStatistics);

	if (NumPackagesToCompile > 0)
	{
		// Before starting a new incremental build, make sure all previous link tasks complete first
		ensureAlwaysMsgf(TryLink(BuildResults, true), TEXT("We're about to build a new set of Verse packages, but not all previous link tasks have successfully completed."));

		BuildResults->bSuccess = BuildIde->BuildAll(BuildSettings, IdeDiagnostics);

		if (BuildResults->bSuccess)
		{
			RefreshProjectLocalizationInfo();
		}
		else
		{
			// Since the user code compilation failed at least lets generate the asset manifest
			TSharedRef<ISolIdeSourceProject> CloneProject = (*MaybeSourceProject)->MakeShallowCopy();

			CloneProject->Filter((1 << static_cast<std::underlying_type<EVersePackageType>::type>(EVersePackageType::Assets)) |
				(1 << static_cast<std::underlying_type<EVersePackageType>::type>(EVersePackageType::VNI)));

			TSharedRef<ISolarisIde> TempIde = ISolarisModule::Get().MakeDevEnvironment({});

			TempIde->SetSourceProject(CloneProject);

			BuildSettings.LinkSettings = uLang::SBuildParams::ELinkParam::Skip;
			BuildSettings.bGenerateCode = false;
			BuildParams._bGenerateCode = false;

			TSharedRef<ISolarisIdeDiagnostics> IdeAssetDiagnostics = BuildResults->MakeBuildAssetDiagnostics(true);
			if (TempIde->BuildAll(BuildSettings, IdeAssetDiagnostics))
			{
				BuildResults->AssetDigestIde = TempIde;
			}
		}

#if WITH_VERSE_VM || defined(__INTELLISENSE__)
		if (GIsEditor)
#endif
		{
			// Update the persistent source project, and populate with latest digests
			SolarisModule.IncrementalizeProjectSource(*MaybeSourceProject, BuildParams, Params.BuildMode);
		}
	}
	else
	{
		BuildResults->bSuccess = true;
		RefreshProjectLocalizationInfo();
		UE_LOGF(LogSolLoadCompiler, Display, "Global Verse compile finished: No packages found requiring compilation.");
	}

	// TODO: (yiliang.siew) Move this into the normal build statistics.
	const double ElapsedTime = FPlatformTime::Seconds() - StartTime;

	if (NumPackagesToCompile > 0)
	{
		// Log message with some info
		UE_LOGF(LogSolLoadCompiler, Display, "Global Verse compile (%ls, %d packages compiled in %.1f ms) finished: %ls.", 
			Params.BuildMode == ISolarisModule::EBuildMode::All ? TEXT("rebuild all") : TEXT("incremental"), 
			NumPackagesToCompile, 
			ElapsedTime * 1000.0, 
			BuildResults->bSuccess ? TEXT("SUCCESS") : TEXT("FAILED"));

		// Snapshots only need to run when scripts may change during process execution while in the editor.
		if (GIsEditor && !IsRunningCommandlet())
		{
			const FString SnapshotSourceBasePath = FVersePackagePaths::GetDefaultVerseSnapshotSavedDir(GetCurrentProjectName());
			if (BuildResults->bSuccess)
			{
				TOptional<TSharedRef<ISolIdeSourceProject>> MaybeSnapshot = ISolarisModule::Get().CreateSnapshot(SourceProject.ToSharedRef(), SnapshotSourceBasePath);
				if (MaybeSnapshot)
				{
					SnapshotSourceProject = MaybeSnapshot.GetValue();
				}
				else
				{
					SnapshotSourceProject.Reset();
					UE_LOGF(LogSolLoadCompiler, Warning, "Failed to create source snapshot.");
				}
				BuildResults->NumPackagesCompiled = NumPackagesToCompile;
			}
			else
			{
				if (SnapshotSourceProject.IsValid()
					&& SourceProject.IsValid()
					&& !Verse::CVarDisableRollbackOnCompileFailure.GetValueOnAnyThread()
					&& UE::Private::GIsVerseUObjectBindingActive
					&& Private::HaveSameSource(*SnapshotSourceProject, *SourceProject))
				{
					// The source that failed is the last known good source, so what changed is something it depends on
					// and is not Verse: a Blueprint it derives from lost a member, say. Building the snapshot would fail
					// the same way, and dropping it would leave a later failing edit with nothing to roll back to. What the
					// last successful build generated stays in place until the source follows the change.
					UE_LOGF(LogSolLoadCompiler, Display, "No rollback: the last known good source is the source that just failed, so what changed is outside Verse.");
				}
				else if (SnapshotSourceProject.IsValid()
					&& SourceProject.IsValid()
					&& ISolarisModule::Get().IsSnapshotValid(SnapshotSourceBasePath)
					&& !Verse::CVarDisableRollbackOnCompileFailure.GetValueOnAnyThread())
				{
					UE_LOGF(LogSolLoadCompiler, Display, "Attempting to rollback to last known good state...");
					TSharedRef<ISolIdeSourceProject> RollbackProject = SnapshotSourceProject->MakeShallowCopy();
					ISolarisModule::Get().CombineUserSnapshotWithCookedPackages(SourceProject.ToSharedRef(), RollbackProject);
					TSharedPtr<ISolarisIde> EditorIdeForRollback = ISolarisModule::Get().MakeDevEnvironment({});
					EditorIdeForRollback->SetSourceProject(RollbackProject);
					const FSolIdeBuildSettings Settings{
						.MaxNumPersistentVars = Verse::CVarMaxNumPersistentVars.GetValueOnAnyThread(),
						.MaxNumConcreteEntitlementSubclasses = Verse::CVarMaxNumConcreteEntitlementSubclasses.GetValueOnAnyThread(),
						.bGenerateAutoRTFMBytecode = Private::ShouldGenerateAutoRTFMBytecode(),
						.bGenerateAutoRTFMBytecodeForBPVerse = false};
					TSharedRef<ISolarisIdeDiagnostics> RollbackIdeDiagnostics = BuildResults->MakeBuildDiagnosticsLogOnly();
					if (EditorIdeForRollback->BuildAll(Settings, RollbackIdeDiagnostics))
					{
						UE_LOGF(LogSolLoadCompiler, Display, "Rollback complete.");
					}
					else
					{
						SnapshotSourceProject.Reset();
						UE_LOGF(LogSolLoadCompiler, Error, "Rollback failed. Continuing to work in editor may result in data loss.");
					}
					// NOTE: (yiliang.siew) We do not want the rollback build to indicate that future builds do not need to rebuild packages -
					// they should always treat subsequent builds as needing to perform builds "clean" since the user packages most likely have
					// entirely different sources.
					BuildResults->bIsBuildFromSnapshot = true;
				BuildResults->bAssetUsageGraphed = EnumHasAnyFlags(EditorIdeForRollback->GetConfig().Flags, ESolIdeFlags::WithAssetUsage);
				}
				else
				{
					UE_LOGF(LogSolLoadCompiler, Error, "Rollback unavailable. Continuing to work in editor may result in data loss.");
				}
			}
		}
	}

	// Since we require a complete link, bSuccess will only be true if linking completed
	if (BuildResults->bSuccess && SolarisModule.HaveAllModuleLoadingPhasesCompleted() && Params.LinkMode == ELinkMode::Complete)
	{
		bLinkOnLoadComplete = true;
		BuildResults->NumPackagesCompiled = NumPackagesToCompile;
	}

	ReleaseVerseBuildMemory();

	return NumPackagesToCompile;
}

void FSolarisLoadCompilerModule::BuildAssetDigestInternal(const TSharedRef<FSolBuildResults>& BuildResults)
{
	LLM_SCOPE_BYTAG(Verse_Compiler);
	TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisLoadCompilerModule::BuildAssetDigestInternal);

	if (NumOfBuildBarriers > 0)
	{
		BuildResults->bSuccess = false;
		return;
	}

	// Below we may elide the build if there are no actual packages to compile, but it's still important that we
	// Do some basic maintenance of the editor state. For example, we still want to update the BuildId since we've
	// potentially already established the build number elsewhere and also fire both the build-startedand 
	// build-completed delegates because there is a lot of unknown state changes that may live on the other side of
	// the callbacks.

	BuildAssetDigestStarted_Delegate.Broadcast(BuildResults);

	const double StartTime = FPlatformTime::Seconds();

	ISolarisModule& SolarisModule = ISolarisModule::Get();

	// Create project and handle errors that might occur
	const EBuildMode BuildMode = EBuildMode::Incremental;
	TSharedRef<ISolarisIdeDiagnostics> IdeDiagnostics = BuildResults->MakeBuildAssetDiagnostics(false);
	TOptional<TSharedRef<ISolIdeSourceProject>> MaybeSourceProject = SolarisModule.CreateProjectSource(GetCurrentProjectName(), BuildMode, IdeDiagnostics, nullptr);

	if (!MaybeSourceProject)
	{
		// Inform our listeners that the project could not be created
		UE_LOGF(LogSolLoadCompiler, Error, "Verse Asset Digest compile failed: Could not create project!");
		BuildAssetDigestComplete_Delegate.Broadcast(BuildResults, nullptr);
		BuildResults->bSuccess = false;
		return;
	}

	TSharedRef<ISolarisIde> TempIde = SolarisModule.MakeDevEnvironment({});

	// Store project and build if create was successful
	TSharedRef<ISolIdeSourceProject> AssetDigestProject = *MaybeSourceProject;

	AssetDigestProject->Filter((1 << static_cast<std::underlying_type<EVersePackageType>::type>(EVersePackageType::Assets)) |
		(1 << static_cast<std::underlying_type<EVersePackageType>::type>(EVersePackageType::VNI)));

	FSolIdeBuildSettings BuildSettings{
		.MaxNumPersistentVars = Verse::CVarMaxNumPersistentVars.GetValueOnAnyThread(),
		.LinkSettings = uLang::SBuildParams::ELinkParam::Skip,
		.bGenerateDigests = true,
		.bGenerateCode = false,
		.bGenerateAutoRTFMBytecode = Private::ShouldGenerateAutoRTFMBytecode(),
		.bGenerateAutoRTFMBytecodeForBPVerse = false};
	uLang::SBuildParams BuildParams{
		._bGenerateDigests = BuildSettings.bGenerateDigests,
		._bGenerateCode = BuildSettings.bGenerateCode,
		._bGenerateAutoRTFMBytecode = BuildSettings.bGenerateAutoRTFMBytecode};
	
	// Mark existing packages as external so they will not be rebuilt
	const int NumPackagesToCompile = SolarisModule.IncrementalizeProjectSource(AssetDigestProject, BuildParams, BuildMode);
	BuildResults->bSuccess = true;

	if (NumPackagesToCompile > 0)
	{
		TempIde->SetSourceProject(AssetDigestProject);

		BuildResults->bSuccess = TempIde->BuildAll(BuildSettings, IdeDiagnostics);

		// Update the project and populate with latest digests
		SolarisModule.IncrementalizeProjectSource(AssetDigestProject, BuildParams, BuildMode);

		if (BuildResults->bSuccess)
		{
			BuildResults->AssetDigestIde = TempIde;
		}
	}

	BuildAssetDigestComplete_Delegate.Broadcast(BuildResults, AssetDigestProject);
	BuildResults->AssetDigestIde.Reset();

	return;
}

void FSolarisLoadCompilerModule::ReleaseVerseBuildMemory()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisLoadCompilerModule::ReleaseVerseBuildMemory);

	if (!IsRunningCommandlet())
	{
		return;
	}

	// The IDE outlives every build and shares the source project with this module, so both let go.
	// Each build creates a new project, and the snapshot is only used for interactive-editor rollback.
	if (EditorIde && Verse::CVarReleaseCompilationArtifactsAfterBuild.GetValueOnAnyThread())
	{
		UE_LOGF(LogSolLoadCompiler, Display, "Releasing Verse compilation artifacts held by the editor IDE.");
		EditorIde->ReleaseCompilationArtifacts();
		SourceProject.Reset();
		SnapshotSourceProject.Reset();
	}

	if (!Private::ShouldSkipRuntimeArtifacts())
	{
		UE_LOGF(LogSolLoadCompiler, Log, "Keeping pending Verse link tasks: -VerseSkipRuntimeArtifacts was not passed.");
		return;
	}

	TSharedPtr<ISolarisRuntime> Runtime = GetWorkingRuntime();
	if (!Runtime)
	{
		return;
	}

	// The last build's FUObjectGenerator holds the build's state until a complete link; the registry keeps the types.
	UE_LOGF(LogSolLoadCompiler, Display, "Discarding pending Verse link tasks.");
	Runtime->DeleteAllLinkTasks();
}

bool FSolarisLoadCompilerModule::TryLink(const TSharedRef<FSolBuildResults>& BuildResults, bool bRequireCompleteLink)
{
	ISolarisModule& SolarisModule = ISolarisModule::Get();

	if (SolarisModule.GetRuntime()->IsFullyLinked())
	{
		return true;
	}

	TArray<FSolDiagnostic> LinkErrors;

	// We cannot guarantee that all associated C++ modules are loaded by now,
	// so the best we can do is make an attempt at dynamic-linking
	bool bFullyLinked = SolarisModule.GetRuntime()->TryLink(LinkErrors, bRequireCompleteLink);

	// NOTE: This code doesn't use the delegates which also will generate default logging.  This could be a hole in our implementation
	for (FSolDiagnostic& LinkError : LinkErrors)
	{
		BuildResults->BuildDiagnostics.Add(LinkError);
		BuildDiagnostic_Delegate.Broadcast(BuildResults, LinkError);
	}

	return bFullyLinked;
}

void FSolarisLoadCompilerModule::OnNewPluginMounted(IPlugin& Plugin)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("FSolarisLoadCompilerModule::OnNewPluginMounted");
	FString DLCName;
	if (FParse::Value(FCommandLine::Get(), TEXT("DLCNAME="), DLCName) && Plugin.GetName() == DLCName)
	{
		DLCPluginMounted = DLCName;
	}
}

void FSolarisLoadCompilerModule::OnVersePluginDismounted(const IPlugin& InPlugin)
{
	// A Verse plugin is being unloaded, purge compiled Verse code. Its content package can refer to its assets package, so
	// they are released together.
	TStringBuilder<256> StringBuilder;
	StringBuilder << InPlugin.GetName() << "/" << Verse::Names::GetAssetsSubPathForPackageName<TCHAR>();

	const FName VersePackageNames[] = { FName(*InPlugin.GetName()), FName(StringBuilder.ToString()) };
	ISolarisModule::Get().GetRuntime()->ReleasePackage(VersePackageNames);
}

TSharedPtr<FSolBuildResults> FSolarisLoadCompilerModule::RunRecompileIncremental()
{
	FScopedSlowTask Progress(1.f, LOCTEXT("VerseIncrementalCompile", "Incrementally compiling Verse..."));
	// Ceremony to force an update in case we're on the splash screen:
	Progress.Visibility = ESlowTaskVisibility::Important;
	Progress.EnterProgressFrame();
	Progress.ForceRefresh();

	// A new Verse plugin has been loaded, incrementally recompile Verse
	Private::FSolBuildResultsFactory Factory(*this, ESolBuildRequestType::Build);
	TSharedRef<FSolBuildResults> BuildResults = Factory.Get();
	BuildAllPackages(BuildResults, {EBuildMode::Incremental});
	return BuildResults.ToSharedPtr();
}

const TCHAR* FSolarisLoadCompilerModule::GetCurrentProjectName() const
{
	return CurrentProjectName.IsEmpty() ? FApp::GetProjectName() : *CurrentProjectName;
}

void FSolarisLoadCompilerModule::NotifyUseOfExperimentalFeature()
{
	const bool bShouldDumpCompileDiagnostics = !bUsesNonVerseExperimentalDefinition;
	bUsesNonVerseExperimentalDefinition = true;
	if (bShouldDumpCompileDiagnostics)
	{
		DumpCompileDiagnostics(GetLastResults());
	}
}

void FSolarisLoadCompilerModule::NotifyUseOfDeprecatedFeature(FUtf8String QualifiedDefinitionName)
{
	// Re-dump the diagnostics the first time we transition to "uses a non-Verse @deprecated definition"
	// so the file gets written even when no Verse package was compiled (mirrors the experimental case).
	// The name set + bool are read live (via `this`) by the deferred cook-finished lambda, so subsequent
	// names recorded after that first dump are still emitted without re-dumping.
	const bool bShouldDumpCompileDiagnostics = !bUsesSerializedDeprecatedDefinition;
	bUsesSerializedDeprecatedDefinition = true;
	UsedSerializedDeprecatedDefinitions.Add(MoveTemp(QualifiedDefinitionName));
	if (bShouldDumpCompileDiagnostics)
	{
		DumpCompileDiagnostics(GetLastResults());
	}
	// Outside the if: that flag is a one-shot, and this call can bail out before registering.
	QueueDeprecatedDefinitionUsageBroadcast(GetLastResults());
}

void FSolarisLoadCompilerModule::NotifyUseOfDiscontinuedFeature(FUtf8String QualifiedDefinitionName)
{
	// Mirrors NotifyUseOfDeprecatedFeature; see its comment. Routed to the discontinued bucket because the
	// caller determined the DiscontinuedAtFNVersion cutoff has been reached for this cook.
	const bool bShouldDumpCompileDiagnostics = !bUsesSerializedDiscontinuedDefinition;
	bUsesSerializedDiscontinuedDefinition = true;
	UsedSerializedDiscontinuedDefinitions.Add(MoveTemp(QualifiedDefinitionName));
	if (bShouldDumpCompileDiagnostics)
	{
		DumpCompileDiagnostics(GetLastResults());
	}
	QueueDeprecatedDefinitionUsageBroadcast(GetLastResults());
}

const ISolarisLoadCompilerModule::FDeprecatedVerseTypeUsageMarker* FSolarisLoadCompilerModule::FindDeprecatedVerseTypeUsageMarker(const FTopLevelAssetPath& ReflectedTypePath)
{
	return DeprecatedVerseTypeUsageMarkers.Find(ReflectedTypePath);
}

void FSolarisLoadCompilerModule::ForEachDeprecatedVerseTypeUsageMarker(TFunctionRef<void(const FTopLevelAssetPath& ReflectedTypePath, const FDeprecatedVerseTypeUsageMarker& Marker)> Visitor)
{
	for (const TPair<FTopLevelAssetPath, FDeprecatedVerseTypeUsageMarker>& Marker : DeprecatedVerseTypeUsageMarkers)
	{
		Visitor(Marker.Key, Marker.Value);
	}
}

void FSolarisLoadCompilerModule::IngestDeprecatedVerseTypeUsageMarkers(const FSolBuildResults& BuildResults)
{
	const auto Classification = [](const Verse::FBuildStatistics::FDeprecatedTypeMarkerEntry& Entry)
	{
		return Entry.bDiscontinuedAtUploadVersion ? TEXT("Discontinued at the upload version")
			: Entry.bDiscontinuedAtCurrentVersion ? TEXT("Discontinued at the current version")
			: TEXT("Deprecated");
	};
	for (const Verse::FBuildStatistics::FDeprecatedTypeMarkerEntry& Entry : BuildResults.BuildStatistics.DeprecatedTypeMarkers)
	{
		const FDeprecatedVerseTypeUsageMarker Marker{Entry.bDiscontinuedAtUploadVersion, Entry.bDiscontinuedAtCurrentVersion, Entry.QualifiedName};
		if (!Entry.ImportAsPath.IsEmpty())
		{
			// An @import_as type is reflected at the imported path itself. The attribute text is unvalidated
			// at this point, and TrySetPath ensures on a path without a leading '/'.
			const FString ImportAsPath{Entry.ImportAsPath};
			FTopLevelAssetPath ImportedTypePath;
			if (!ImportAsPath.StartsWith(TEXT("/")) || ImportAsPath.EndsWith(TEXT("'")) || !ImportedTypePath.TrySetPath(ImportAsPath))
			{
				const FString QualifiedName{Entry.QualifiedName};
				UE_LOGF(LogSolLoadCompiler, Warning, "Deprecated-type marker %ls names an unusable @import_as path '%ls'",
					*QualifiedName, *ImportAsPath);
				continue;
			}
			UE_LOGF(LogSolLoadCompiler, Verbose, "Deprecated-type marker: %ls (%ls, imported)", *ImportAsPath, Classification(Entry));
			DeprecatedVerseTypeUsageMarkers.Add(ImportedTypePath, Marker);
			continue;
		}
		const FString UPackagePath{Verse::Names::GetUPackagePath(FUtf8StringView{Entry.PackageName})};
		if (UPackagePath.Len() >= NAME_SIZE)
		{
			// Codegen skips such packages entirely (linker glitch), so no UE type exists to mark.
			continue;
		}
		// The module segments of a reflected type's name are joined with '_' for allow-native packages
		// and '-' otherwise, in both VMs: native types are C++ identifiers (which cannot contain '-')
		// and cooked content types use '-' (see FVerseSemanticTypeQuery::GetAssetName,
		// VClass::GetOrCreateNativeType).
		const TCHAR Separator = Entry.bPackageAllowsNative ? TEXT('_') : TEXT('-');
		// Past the separator, both backends derive the object name identically: the package-relative
		// scope path, collapsing a parametric class to its parametric-function scope.
		FString ObjectName{Entry.PackageRelativePath};
		ObjectName.ReplaceCharInline(TEXT('/'), Separator);
		if (ObjectName.IsEmpty() || ObjectName.Len() >= NAME_SIZE)
		{
			continue;
		}
		UE_LOGF(LogSolLoadCompiler, Verbose, "Deprecated-type marker: %ls.%ls (%ls)", *UPackagePath, *ObjectName, Classification(Entry));
		DeprecatedVerseTypeUsageMarkers.Add(FTopLevelAssetPath(FName(*UPackagePath), FName(*ObjectName)), Marker);
	}
	// An empty set here is indistinguishable from "nothing deprecated is referenced" in the telemetry
	// output, so log every build: a zero marker count in a cook log where deprecations exist is the
	// signature of an undercount bug.
	UE_LOGF(LogSolLoadCompiler, Display, "Deprecated-type usage markers after build %d: %d from this build, %d total",
		BuildResults.BuildId, BuildResults.BuildStatistics.DeprecatedTypeMarkers.Num(), DeprecatedVerseTypeUsageMarkers.Num());
}

void FSolarisLoadCompilerModule::IngestPersistentWeakMaps(FSolBuildResults& BuildResults)
{
	// Only do this for Build type builds, the others do not use EditorIde and would either emit irrelevant leftover data or a warning.
	if (BuildResults.BuildRequestType != ESolBuildRequestType::Build)
	{
		return;
	}

	Verse::FBuildStatistics& Statistics = BuildResults.BuildStatistics;
	if (!EditorIde.IsValid()
		|| !EditorIde->GetPersistentWeakMaps(Statistics.PersistentWeakMapsByPackage, Statistics.PersistentExternalWriteWeakMapsByPackage))
	{
		UE_LOGF(LogSolLoadCompiler, Warning,
			"Could not read the persistent weak maps of build %d; anything reporting them will report none.",
			BuildResults.BuildId);
		return;
	}

	TArray<FName> WeakMapsList;
	uint32 NumWeakMaps = 0;
	for (const TPair<FString, TArray<FName>>& Package : Statistics.PersistentWeakMapsByPackage)
	{
		NumWeakMaps += Package.Value.Num();
		if (Package.Value.Num())
		{
			WeakMapsList.Append(Package.Value);
		}
	}
	uint32 NumExternalWriteWeakMaps = 0;
	for (const TPair<FString, TArray<FName>>& Package : Statistics.PersistentExternalWriteWeakMapsByPackage)
	{
		NumExternalWriteWeakMaps += Package.Value.Num();
	}
	Statistics.NumPersistentWeakMaps = NumWeakMaps;
	Statistics.NumPersistentExternalWriteWeakMaps = NumExternalWriteWeakMaps;

	UE_LOGF(LogSolLoadCompiler, Display, "Persistent weak maps after build %d: %u (%u externally writable) across %d package(s) weak_map list:[%ls]",
		BuildResults.BuildId, NumWeakMaps, NumExternalWriteWeakMaps, Statistics.PersistentWeakMapsByPackage.Num(), *FString::JoinBy(WeakMapsList, TEXT(" "), [](FName Name) { return Name.ToString(); }));
}

void FSolarisLoadCompilerModule::SetDiagnosticsToSuppress(TArray<uint16>&& ReferenceCodes)
{
	BuildDiagnosticsToSuppress = MoveTemp(ReferenceCodes);
}

bool FSolarisLoadCompilerModule::IsDiagnosticSuppressed(uint16 ReferenceCode) const
{
	return BuildDiagnosticsToSuppress.Contains(ReferenceCode);
}

#else // WITH_VERSE_COMPILER

// Rudimentary version of FSolarisLoadCompilerModule implementation to satisfy ModuleManager in Client builds
class FSolarisLoadCompilerModule : public ISolarisLoadCompilerModule
{
public:
	FSolarisLoadCompilerModule()
		: LastResults(MakeShared<FSolBuildResults>())
	{
	}

private:

	//~ Begin IModuleInterface interface
	virtual void StartupModule() override
	{
	}
	virtual void ShutdownModule() override
	{
	}
	//~ End IModuleInterface interface

	//~ Begin ISolarisLoadCompilerModule interface
	virtual void SetCurrentProject(const FString& ProjectName) override
	{
	}
	virtual FOnBuildStarted& OnBuildStarted() override
	{
		return BuildStarted_Delegate;
	}
	virtual FOnBuildDiagnostic& OnBuildDiagnostic() override
	{
		return BuildDiagnostic_Delegate;
	}
	virtual FOnBuildStatistic& OnBuildStatistic() override
	{
		return BuildStatistic_Delegate;
	}
	virtual FOnBuildDiagnostic& OnBuildAssetsDigestDiagnostic() override
	{
		return BuildAssetsDigestDiagnostic_Delegate;
	}
	virtual FOnBuildComplete& OnBuildComplete() override
	{
		return BuildComplete_Delegate;
	}
	virtual FOnBuildStarted& OnBuildAssetDigestStarted() override
	{
		return BuildAssetDigestStarted_Delegate;
	}
	virtual FOnBuildAssetDigestComplete& OnBuildAssetDigestComplete() override
	{
		return BuildAssetDigestComplete_Delegate;
	}
	virtual FOnExportedMetadataReady& OnExportedMetadataReady() override
	{
		return ExportedMetadataReady_Delegate;
	}
	virtual FOnDeprecatedDefinitionUsageReady& OnDeprecatedDefinitionUsageReady() override
	{
		return DeprecatedDefinitionUsageReady_Delegate;
	}
	virtual const TSharedPtr<ISolIdeSourceProject>& GetSourceProject() const override
	{
		return SourceProject;
	}
	virtual TSharedPtr<FSolBuildResults> RequestRebuild(FBuildParams Params) override
	{
		return TSharedPtr<FSolBuildResults>();
	}
	virtual void FinishLinkingForHotReload() override
	{
		return;
	}
	virtual TSharedPtr<FSolBuildResults> RequestRebuildAssetDigest() override
	{
		return TSharedPtr<FSolBuildResults>();
	}
	virtual void ScheduleBuild(TFunction<void(const TSharedRef<FSolBuildResults>&)> CallbackToExecuteAfterBuild = {}) override
	{
		return;
	}
	virtual TSharedRef<FSolBuildResults> GetLastResults() const override
	{
		return LastResults;
	}
	virtual TSharedPtr<ISolarisRuntime> GetWorkingRuntime() const override
	{
		return nullptr;
	}
	virtual TSharedPtr<ISolarisIde> GetEditorIde() const override 
	{ 
		return TSharedPtr<ISolarisIde>();
	}
	virtual bool HasLinkOnLoadCompleted() const override 
	{ 
		return false; 
	}
	virtual bool HasAllModuleLoadingPhaseCompleted() const override 
	{ 
		return false; 
	}
	virtual TArray<FName> GetUsedPluginDependencies(const FName PluginName) const override
	{
		return {};
	}
	virtual TArray<FName> GetUsedAssetDependencies(const FName PluginName) const override
	{
		return {};
	}
	virtual bool IsAssetPackageReachableFrom(const FName PluginName, const FName AssetPackageName) const override
	{
		return false;
	}
	virtual TSet<FPrimaryAssetId> GetPreloadAssetDependencies(const FName PluginName) const override
	{
		return {};
	}
	virtual TSharedPtr<const UE::VersePackage::IAssetUsageGraph> GetAssetUsage(const FName VersePackageName) const override
	{
		return nullptr;
	}
	virtual void DenyBuilds() override
	{
	}
	virtual void AllowBuilds() override
	{
	}
	virtual bool IsBuildingAllowed() const override
	{
		return true;
	}

	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetLocalizationInfo(const uLang::CUTF8String& ProjectName) override
	{
		return nullptr;
	}

	virtual const uLang::TArray<uLang::FSolLocalizationInfo>* GetStringInfo(const uLang::CUTF8String& ProjectName) override
	{
		return nullptr;
	}

	virtual void NotifyUseOfExperimentalFeature() override
	{
	}

	virtual void NotifyUseOfDeprecatedFeature(FUtf8String QualifiedDefinitionName) override
	{
	}

	virtual void NotifyUseOfDiscontinuedFeature(FUtf8String QualifiedDefinitionName) override
	{
	}

	virtual const FDeprecatedVerseTypeUsageMarker* FindDeprecatedVerseTypeUsageMarker(const FTopLevelAssetPath& ReflectedTypePath) override
	{
		return nullptr;
	}

	virtual void ForEachDeprecatedVerseTypeUsageMarker(TFunctionRef<void(const FTopLevelAssetPath& ReflectedTypePath, const FDeprecatedVerseTypeUsageMarker& Marker)> Visitor) override
	{
	}

	virtual void SetDiagnosticsToSuppress(TArray<uint16>&& ReferenceCodes) override
	{
	}

	virtual bool IsDiagnosticSuppressed(uint16 ReferenceCode) const override
	{
		return true;
	}
	//~ End ISolarisLoadCompilerModule interface

	TSharedPtr<ISolarisIde> EditorIde;
	TSharedRef<FSolBuildResults> LastResults;
	TSharedPtr<ISolIdeSourceProject> SourceProject;
	TSharedPtr<ISolIdeSourceProject> SnapshotSourceProject;
	FOnBuildStarted BuildStarted_Delegate;
	FOnBuildDiagnostic BuildDiagnostic_Delegate;
	FOnBuildStatistic BuildStatistic_Delegate;
	FOnBuildDiagnostic BuildAssetsDigestDiagnostic_Delegate;
	FOnBuildComplete BuildComplete_Delegate;
	FOnBuildStarted BuildAssetDigestStarted_Delegate;
	FOnBuildAssetDigestComplete BuildAssetDigestComplete_Delegate;
	FOnExportedMetadataReady ExportedMetadataReady_Delegate;
	FOnDeprecatedDefinitionUsageReady DeprecatedDefinitionUsageReady_Delegate;
};

#endif // WITH_VERSE_COMPILER

IMPLEMENT_MODULE(FSolarisLoadCompilerModule, SolarisLoadCompiler);

#undef LOCTEXT_NAMESPACE
