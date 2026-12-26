// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#include "SolarisModule.h"
#include "Algo/Transform.h"
#include "Async/Fundamental/Oversubscription.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AutoRTFM.h"
#include "Containers/UnrealString.h"
#include "Containers/VersePath.h"
#include "CoreMinimal.h"
#include "CoreGlobalsInternal.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "VerseIterationScope.h"
#include "HAL/UnrealMemory.h"
#include "HAL/PlatformOutputDevices.h"
#include "IO/IoChunkId.h"
#include "IO/IoDispatcher.h"
#include "IO/IoStatus.h"
#include "IO/PackageId.h"
#include "Interfaces/IPluginManager.h"
#include "Interfaces/IProjectManager.h"
#include "Internationalization/Regex.h"
#include "Logging/LogMacros.h"
#include "Misc/App.h"
#include "Misc/AssertionMacros.h"
#include "Misc/CoreDelegates.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/PathViews.h"
#include "Misc/VarArgs.h"
#include "Misc/EngineBuildSettings.h"
#include "Misc/EngineVersion.h"
#include "Modules/ModuleManager.h"
#include "ProfilingDebugging/CsvProfiler.h"
#include "ProjectDescriptor.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
// For Verse runtime error reporting functionality
#include "GenericPlatform/GenericPlatformCrashContext.h"

#include "PropertyReference.h"
#include "UObject/CoreRedirects.h"
#include "UObject/VerseStringProperty.h"
#include "SolarisCVars.h"
#include "SolarisLeaderboards.h"
#include "SolarisPersistence.h"
#include "SolarisRuntime.h"
#include "SolarisSettings.h"
#include "SolarisUtilLibrary.h"
#include "SolBuildDiagnostic_Internal.h"
#include "ISolarisEngineHooks.h"
#include "VerseFallbackContentScope.h"
#include "VersePackagePaths.h"
#include "VerseProjectTypes.h"
#include "VerseScope.h"
#include "Verse/VerseUObjectBinding.h"
#include "uLang/SourceProject/UploadedAtFNVersion.h"
#include "VerseVMEngineEnvironment.h"
#include "VerseVM/VVMDiagnostic.h"
#include "VerseVM/VVMNames.h"
#include "VerseVM/VVMPackageName.h"
#include "VerseVM/VVMSession.h"
#include "VerseVM/VVMCVars.h"
#include "VerseVM/VVMVerseClass.h"
#include "VerseVM/VVMVerseStruct.h"
#include "VVMULangUtils.h"

#if WITH_VERSE_COMPILER
#include "SolarisIde.h"
#include "SolFileSystemBroker.h"
#include "SolIdeDataSource.h"
#include "SolIdeSourceProject.h"
#include "SolPImplUtils.h"
#include "uLang/Parser/VerseGrammar.h"
#include "uLang/SourceProject/PackageRole.h"
#include "uLang/SourceProject/SourceFileProject.h"
#include "uLang/SourceProject/SourceDataProject.h"
#include "uLang/SourceProject/SourceProject.h"
#include "uLang/SourceProject/SourceProjectUtils.h"
#include "uLang/SourceProject/SourceProjectWriter.h"
#include "uLang/SourceProject/VerseVersion.h"
#include "uLang/Toolchain/Toolchain.h"
#include "uLang/SemanticAnalyzer/SemanticAnalyzer.h"
#include "uLangVplModule.h"
#include "VerseAssetReflectionPass.h"
#include "VerseAssetCookRequests.h"
#include "VerseAssetTypes.h"
#include "VerseBuildCookScope.h"
#include <string>
#endif // WITH_VERSE_COMPILER

#include "VerseDigest.h"
#include "VerseScriptReflection.h"
#include "VerseInteropTypes.h"
#include "VerseRuntimeTypeProperty.h"
#include "VerseAsset.h"
#include "VerseAssetsConfig.h"
#include "IVerseNativeModule.h"
#include "VerseVM/VVMRuntimeError.h"

#include "SolarisVerseBuildGate.h"

#include "uLang/Common/Algo/Cases.h"
#include "uLang/Common/Common.h"
#include "uLang/Common/Misc/Optional.h"
#include "uLang/Common/Text/FilePathUtils.h"
#include "uLang/Common/Text/UTF8StringBuilder.h"
#include "uLang/Parser/ReservedSymbols.h"
#include "ULangUE.h"
#include "ULangUEUtils.h"
#include "SolarisLogging.h"

CSV_DEFINE_CATEGORY(Verse, true);

void FSolarisModule::NotifyGameFeaturePluginPreMounting(const FString& PluginName)
{
	MountingGameFeaturePlugins.Add(PluginName);
}

void FSolarisModule::NotifyGameFeaturePluginPostMounting(const FString& PluginName)
{
	MountingGameFeaturePlugins.Remove(PluginName);
}

void FSolarisModule::NotifyGameFeaturePluginRegistering(const FString& PluginName)
{
	// A Game Feature Plugin's config is layered in while it mounts, which is over by the time it registers, and
	// registering is where its Verse gets compiled. Reading the allowlist any later than this misses it entirely.
	GetMutableDefault<USolarisGameSettings>()->RefreshAllowlist();

	TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(PluginName);
	if (ensureMsgf(Plugin.IsValid(), TEXT("%s was not a valid plugin!"), *PluginName))
	{
		checkf(!MountingGameFeaturePlugins.Contains(PluginName), TEXT("A GameFeaturePlugin: %s is currently being registered, but we have not yet finished mounting it!"), *PluginName);
		OnNewPluginMounted(*Plugin);
	}
}

void FSolarisModule::NotifyGameFeaturePluginUnregistering(const FString& PluginName)
{
	using namespace ::Verse::Names;

	AutoRTFM::UnreachableIfClosed();

	TSharedRef<ISolarisRuntime> SolarisRuntime = GetRuntime();
	FStringView PluginNameView(PluginName);

	// The plugin's content package can refer to its VNI and assets packages, so they are all released together
	TArray<FName, TInlineAllocator<4>> VersePackageNames;

	// TODO: Should VerseNative be responsible for this, or should Solaris be more responsible for VNI?
	TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(*PluginName);
	if (Plugin.IsValid())
	{
		for (const FModuleDescriptor& Module : Plugin->GetDescriptor().Modules)
		{
			const TStringBuilder<DefaultNameLength> VersePackageModuleName =
				GetVersePackageNameForVni(PluginNameView, FStringView(Module.Name.ToString()));
			if (VersePackageModuleName.Len() > 0)
			{
				VersePackageNames.Emplace(VersePackageModuleName);
			}
		}
	}

	VersePackageNames.Emplace(GetVersePackageNameForContent(PluginNameView));

	// NOTE: We make sure that we also unload the other corresponding package so that
	// we don't trip the `ensure` in `GameFeaturePluginStateMachine` when its update loop calls `VerifyAssetsUnloaded`.
	VersePackageNames.Emplace(GetVersePackageNameForAssets(PluginNameView));

	SolarisRuntime->ReleasePackage(VersePackageNames);
}

#if WITH_VERSE_COMPILER
/* FSolarisUEToolchain
 *****************************************************************************/

FSolarisUEToolchain::FSolarisUEToolchain(TSharedPtr<FSolarisRuntime> InRuntime)
#if WITH_VERSE_BPVM
	: Assembler(::MoveTemp(InRuntime))
#endif
{
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
#if WITH_EDITOR

/******************************************************************************
 * When running in -ValkyrieSource mode, the server needs to be able to compile
 * the verse code for all plugins itself. Because the server does not load all
 * asset data (e.g., it skips parts of material data that are generally only
 * required by the client and the cooker) it is not possible for the server to
 * generate the asset manifest itself. To solve this, the editor (in
 * -ValkyrieSource mode only) generates the asset manifest, dependent packages list,
 * and class imports list and writes them out for the server to read.
 ******************************************************************************/
struct FPersistedIntermediateFileData
{
	uLang::CUTF8String AssetManifest;
	TSet<uLang::CUTF8String> DependencyPackages;
	TSet<FSoftObjectPath> ClassImports;

	struct Paths
	{
		FString PackageName;
		FString AssetManifestPath;
		FString DependencyPackagesPath;
		FString ClassImportsPath;
	};
};

static bool FillFilePathsForIntermediateData(uLang::CSourcePackage& SourcePackage, FPersistedIntermediateFileData::Paths& OutFilePaths)
{
	const FString SourcePackageDir = FULangConversionUtils::ULangStrToFString(SourcePackage.GetDirPath());

	const TCHAR* AssetManifestFileName = TEXT("AssetManifest.verse.generated");
	const TCHAR* DependencyPackagesFileName = TEXT("DependencyPackages.txt.generated");
	const TCHAR* ClassImportsFileName = TEXT("ClassImports.txt.generated");

	OutFilePaths.PackageName = FULangConversionUtils::ULangStrToFString(SourcePackage.GetName());
	if (!SourcePackageDir.IsEmpty())
	{
		// Mirrors the inaccessible IVkContentServiceInterface::GetSEWIntermediatePluginStorageDir
		FString IntermediateModuleDir = FPaths::ProjectIntermediateDir() / TEXT("SEW") / OutFilePaths.PackageName;

		OutFilePaths.AssetManifestPath = IntermediateModuleDir / AssetManifestFileName;
		OutFilePaths.DependencyPackagesPath = IntermediateModuleDir / DependencyPackagesFileName;
		OutFilePaths.ClassImportsPath = IntermediateModuleDir / ClassImportsFileName;
		return true;
	}
	else
	{
		UE_LOGF(LogSolaris, Warning, "Unable to find directory for %ls", *OutFilePaths.PackageName);
		return false;
	}
}

static bool TryLoadIntermediateFileData(const FPersistedIntermediateFileData::Paths& FilePaths, FPersistedIntermediateFileData& OutFileData)
{
	FString AssetManifestDir;

	bool bSucceeded = true;
	FString FileBuffer;
	if (FFileHelper::LoadFileToString(FileBuffer, *FilePaths.AssetManifestPath))
	{
		OutFileData.AssetManifest = FULangConversionUtils::FStringToULangStr(FileBuffer);
	}
	else
	{
		// We always write the manifest even if empty so we should always be able to load it
		UE_LOGF(LogSolaris, Warning, "Unable to load asset manifest from %ls.", *FilePaths.AssetManifestPath);
		bSucceeded = false;
	}
	TArray<FString> FileBufferArray;
	if (bSucceeded && FFileHelper::LoadFileToStringArray(FileBufferArray, *FilePaths.DependencyPackagesPath))
	{
		for (const FString& Line : FileBufferArray)
		{
			if (!Line.IsEmpty())
			{
				OutFileData.DependencyPackages.Add(FULangConversionUtils::FStringToULangStr(FString(Line)));
			}
		}
	}
	else
	{
		UE_LOGF(LogSolaris, Warning, "Unable to load dependency package list from %ls.", *FilePaths.DependencyPackagesPath);
		bSucceeded = false;
	}

	FileBufferArray.Empty();
	if (bSucceeded && FFileHelper::LoadFileToStringArray(FileBufferArray, *FilePaths.ClassImportsPath))
	{
		for (const FString& Line : FileBufferArray)
		{
			if (!Line.IsEmpty())
			{
				OutFileData.ClassImports.Add(FSoftObjectPath(FString(Line)));
			}
		}
	}
	else
	{
		UE_LOGF(LogSolaris, Warning, "Unable to load class imports list from %ls.", *FilePaths.ClassImportsPath);
		bSucceeded = false;
	}

	if (bSucceeded)
	{
		UE_LOGF(LogSolaris, Log, "Loaded dependencies, class imports, and manifest files for %ls", *FilePaths.PackageName);
	}

	return bSucceeded;
}

static bool SaveIntermediateFileData(const FPersistedIntermediateFileData::Paths& FilePaths, const FPersistedIntermediateFileData& IntermediateData)
{
	if (!FFileHelper::SaveStringToFile(FULangConversionUtils::ULangStrToFString(IntermediateData.AssetManifest), *FilePaths.AssetManifestPath))
	{
		UE_LOGF(LogSolaris, Warning, "Failed to save asset manifest to %ls", *FilePaths.AssetManifestPath);
		return false;
	}

	TArray<FString> OutputArray;
	OutputArray.Reserve(IntermediateData.ClassImports.Num());
	for (const FSoftObjectPath& SoftPath : IntermediateData.ClassImports)
	{
		OutputArray.Add(SoftPath.ToString());
	}

	if (!FFileHelper::SaveStringArrayToFile(OutputArray, *FilePaths.ClassImportsPath))
	{
		UE_LOGF(LogSolaris, Warning, "Failed to save class imports to %ls", *FilePaths.ClassImportsPath);
		return false;
	}

	OutputArray.Empty(IntermediateData.DependencyPackages.Num());
	for (const uLang::CUTF8String& Dependency : IntermediateData.DependencyPackages)
	{
		OutputArray.Add(FULangConversionUtils::ULangStrToFString(Dependency));
	}

	if (!FFileHelper::SaveStringArrayToFile(OutputArray, *FilePaths.DependencyPackagesPath))
	{
		UE_LOGF(LogSolaris, Warning, "Failed to save dependency package paths to %ls", *FilePaths.DependencyPackagesPath);
		return false;
	}

	UE_LOGF(LogSolaris, Log, "Successfully saved asset manifest, class imports, and dependency packages for %ls", *FilePaths.PackageName);
	return true;
}
#endif // WITH_EDITOR

static void SetPackageSettingsFromSourcePackageSettings(uLang::CSourcePackage::SSettings* OutPackageSettings, const FVersePackageSettings* SourcePackageSettings)
{
	// Sanity check that these three sets of enums can in fact be directly converted via integer cast

	static_assert((int)uLang::EVerseScope::PublicAPI == (int)::EVerseScope::PublicAPI);
	static_assert((int)uLang::EVerseScope::InternalAPI == (int)::EVerseScope::InternalAPI);
	static_assert((int)uLang::EVerseScope::PublicUser == (int)::EVerseScope::PublicUser);
	static_assert((int)uLang::EVerseScope::InternalUser == (int)::EVerseScope::InternalUser);

	static_assert((int)uLang::EPackageRole::Source == (int)EVersePackageRole::Source);
	static_assert((int)uLang::EPackageRole::External == (int)EVersePackageRole::External);
	static_assert((int)uLang::EPackageRole::GeneralCompatConstraint == (int)EVersePackageRole::GeneralCompatConstraint);
	static_assert((int)uLang::EPackageRole::PersistenceCompatConstraint == (int)EVersePackageRole::PersistenceCompatConstraint);
	static_assert((int)uLang::EPackageRole::PersistenceSoftCompatConstraint == (int)EVersePackageRole::PersistenceSoftCompatConstraint);

	static_assert((int)uLang::EAssetAccessSpecifier::Private == (int)EVerseAssetAccessSpecifier::Private);
	static_assert((int)uLang::EAssetAccessSpecifier::EpicInternal == (int)EVerseAssetAccessSpecifier::EpicInternal);

	OutPackageSettings->_VersePath = SourcePackageSettings->_VersePath;
	OutPackageSettings->_VerseScope = static_cast<uLang::EVerseScope>(SourcePackageSettings->_VerseScope);
	OutPackageSettings->_DependencyPackages = SourcePackageSettings->_DependencyPackages;
	OutPackageSettings->_Role = static_cast<uLang::EPackageRole>(SourcePackageSettings->_VersePackageRole);
	OutPackageSettings->_bTreatModulesAsImplicit = SourcePackageSettings->_bTreatModulesAsImplicit;
	OutPackageSettings->_VniDestDir = SourcePackageSettings->_VniDestDir;
	OutPackageSettings->_VerseVersion = SourcePackageSettings->_VerseVersion;
	OutPackageSettings->_UploadedAtFNVersion = SourcePackageSettings->_UploadedAtFNVersion;
	OutPackageSettings->_bAllowExperimental = SourcePackageSettings->_bAllowExperimental;
	OutPackageSettings->_bEnableSceneGraph = SourcePackageSettings->_bEnableSceneGraph;
	OutPackageSettings->_bEnableSceneGraphAnimation = SourcePackageSettings->_bEnableSceneGraphAnimation;
	OutPackageSettings->_bEnableSkeletalMeshAsComponent = SourcePackageSettings->_bEnableSkeletalMeshAsComponent;
	OutPackageSettings->_bEnableAssetRedirectorReflection = SourcePackageSettings->_bEnableAssetRedirectorReflection;
	OutPackageSettings->_DefaultAssetAccessSpecifier = static_cast<uLang::EAssetAccessSpecifier>(SourcePackageSettings->_DefaultAssetAccessSpecifier);
	OutPackageSettings->_AdditionalScopedAccessPaths = SourcePackageSettings->_AdditionalScopedAccessPaths;
	OutPackageSettings->_bDefsInClassesInAssetManifests = SourcePackageSettings->_bDefsInClassesInAssetManifests;
	OutPackageSettings->_bEnableVNI = SourcePackageSettings->_bEnableVNI;
	OutPackageSettings->_RootModuleScopes = SourcePackageSettings->_VerseRootModuleScopes;
}

static void SetPackageDescFromSourcePackageDesc(uLang::SPackageDesc* OutPackageDesc, const FVersePackageDesc* SourcePackageDesc)
{
	OutPackageDesc->_Name = SourcePackageDesc->_Name;
	OutPackageDesc->_PublicName = SourcePackageDesc->_PublicName;
	OutPackageDesc->_DirPath = SourcePackageDesc->_DirPath;
	SetPackageSettingsFromSourcePackageSettings(&OutPackageDesc->_Settings, &SourcePackageDesc->_Settings);
}

static void SetPackageSettingsFromSourcePackageSettingsForUpload(uLang::CSourcePackage::SSettings* OutPackageSettings, const FVersePackageContainerSettings* SourcePackageSettings)
{
	// Sanity check that these two sets of enums can in fact be directly converted via integer cast

	static_assert((int)uLang::EVerseScope::PublicAPI == (int)::EVersePackageScope::PublicAPI);
	static_assert((int)uLang::EVerseScope::InternalAPI == (int)::EVersePackageScope::InternalAPI);
	static_assert((int)uLang::EVerseScope::PublicUser == (int)::EVersePackageScope::PublicUser);
	static_assert((int)uLang::EVerseScope::InternalUser == (int)::EVersePackageScope::InternalUser);

	static_assert((int)uLang::EAssetAccessSpecifier::Private == (int)EVersePackageAssetAccessSpecifier::Private);
	static_assert((int)uLang::EAssetAccessSpecifier::EpicInternal == (int)EVersePackageAssetAccessSpecifier::EpicInternal);

	OutPackageSettings->_VersePath = FULangConversionUtils::FStringToULangStr(SourcePackageSettings->VersePath);
	OutPackageSettings->_VerseScope = uLang::EVerseScope(SourcePackageSettings->VerseScope);
	for (const FString& DependencyPackage : SourcePackageSettings->DependencyPackages)
	{
		OutPackageSettings->_DependencyPackages.Add(FULangConversionUtils::FStringToULangStr(DependencyPackage));
	}
	OutPackageSettings->_Role = uLang::EPackageRole::Source;
	if (!SourcePackageSettings->VniDestDir.IsEmpty())
	{
		OutPackageSettings->_VniDestDir = FULangConversionUtils::FStringToULangStr(SourcePackageSettings->VniDestDir);
	}
	OutPackageSettings->_VerseVersion = SourcePackageSettings->VerseVersion.IsSet()
		? uLang::TOptional<uint32_t>{SourcePackageSettings->VerseVersion.GetValue()}
		: uLang::TOptional<uint32_t>{};
	OutPackageSettings->_bAllowExperimental = SourcePackageSettings->bAllowExperimental;
	OutPackageSettings->_bEnableSceneGraph = SourcePackageSettings->bEnableSceneGraph;
	OutPackageSettings->_bEnableSceneGraphAnimation = SourcePackageSettings->bEnableSceneGraphAnimation;
	OutPackageSettings->_bEnableSkeletalMeshAsComponent = SourcePackageSettings->bEnableSkeletalMeshAsComponent;
	OutPackageSettings->_bEnableAssetRedirectorReflection = SourcePackageSettings->bEnableAssetRedirectorReflection;
	OutPackageSettings->_DefaultAssetAccessSpecifier = uLang::EAssetAccessSpecifier(SourcePackageSettings->DefaultAssetAccessSpecifier);
	for (const FString& ScopedAccessPath : SourcePackageSettings->AdditionalScopedAccessPaths)
	{
		OutPackageSettings->_AdditionalScopedAccessPaths.Add(FULangConversionUtils::FStringToULangStr(ScopedAccessPath));
	}
	OutPackageSettings->_bEnableVNI = SourcePackageSettings->bEnableVNI;
	for (const FString& VerseRootModuleScope : SourcePackageSettings->VerseRootModuleScopes)
	{
		OutPackageSettings->_RootModuleScopes.Add(FULangConversionUtils::FStringToULangStr(VerseRootModuleScope));
	}
}

static void SetPackageDescFromSourcePackageDescForUpload(uLang::SPackageDesc* OutPackageDesc, const FVersePackageContainer* SourcePackageDesc)
{
	OutPackageDesc->_Name = FULangConversionUtils::FStringToULangStr(SourcePackageDesc->Name);
	OutPackageDesc->_DirPath = FULangConversionUtils::FStringToULangStr(SourcePackageDesc->DirPath);
	SetPackageSettingsFromSourcePackageSettingsForUpload(&OutPackageDesc->_Settings, &SourcePackageDesc->Settings);
}

static void SetPackageSettingsForUploadFromPackageSettings(FVersePackageContainerSettings& OutPackageSettings, const FVersePackageSettings& SourcePackageSettings)
{
	// Sanity check that these two sets of enums can in fact be directly converted via integer cast

	static_assert((int)EVersePackageScope::PublicAPI == (int)::EVerseScope::PublicAPI);
	static_assert((int)EVersePackageScope::InternalAPI == (int)::EVerseScope::InternalAPI);
	static_assert((int)EVersePackageScope::PublicUser == (int)::EVerseScope::PublicUser);
	static_assert((int)EVersePackageScope::InternalUser == (int)::EVerseScope::InternalUser);

	static_assert((int)EVersePackageAssetAccessSpecifier::Private == (int)EVerseAssetAccessSpecifier::Private);
	static_assert((int)EVersePackageAssetAccessSpecifier::EpicInternal == (int)EVerseAssetAccessSpecifier::EpicInternal);

	OutPackageSettings.VersePath = FULangConversionUtils::ULangStrToFString(SourcePackageSettings._VersePath);
	OutPackageSettings.VerseScope = EVersePackageScope(SourcePackageSettings._VerseScope);
	OutPackageSettings.VerseRole = SourcePackageSettings._VersePackageRole;
	for (const Verse::CUTF8String& DependencyPackage : SourcePackageSettings._DependencyPackages)
	{
		OutPackageSettings.DependencyPackages.Add(FULangConversionUtils::ULangStrToFString(DependencyPackage));
	}
	if (SourcePackageSettings._VniDestDir.IsSet())
	{
		OutPackageSettings.VniDestDir = FULangConversionUtils::ULangStrToFString(SourcePackageSettings._VniDestDir.GetValue());
	}
	if (SourcePackageSettings._VerseVersion.IsSet())
	{
		OutPackageSettings.VerseVersion = SourcePackageSettings._VerseVersion.GetValue();
	}
	OutPackageSettings.bAllowExperimental = SourcePackageSettings._bAllowExperimental;
	OutPackageSettings.bEnableSceneGraph = SourcePackageSettings._bEnableSceneGraph;
	OutPackageSettings.bEnableSceneGraphAnimation = SourcePackageSettings._bEnableSceneGraphAnimation;
	OutPackageSettings.bEnableSkeletalMeshAsComponent = SourcePackageSettings._bEnableSkeletalMeshAsComponent;
	OutPackageSettings.bEnableAssetRedirectorReflection = SourcePackageSettings._bEnableAssetRedirectorReflection;
	OutPackageSettings.DefaultAssetAccessSpecifier = EVersePackageAssetAccessSpecifier(SourcePackageSettings._DefaultAssetAccessSpecifier);
	for (const Verse::CUTF8String& ScopedAccessPath : SourcePackageSettings._AdditionalScopedAccessPaths)
	{
		OutPackageSettings.AdditionalScopedAccessPaths.Add(FULangConversionUtils::ULangStrToFString(ScopedAccessPath));
	}
	OutPackageSettings.bEnableVNI = SourcePackageSettings._bEnableVNI;
	for (const Verse::CUTF8String& VerseRootModuleScope : SourcePackageSettings._VerseRootModuleScopes)
	{
		OutPackageSettings.VerseRootModuleScopes.Add(FULangConversionUtils::ULangStrToFString(VerseRootModuleScope));
	}
}

static void SetPackageDescForUploadFromPackageDesc(FVersePackageContainer& OutPackageDesc, const FVersePackageDesc& SourcePackageDesc)
{
	OutPackageDesc.Name = FULangConversionUtils::ULangStrToFString(SourcePackageDesc._Name);
	OutPackageDesc.DirPath = FULangConversionUtils::ULangStrToFString(SourcePackageDesc._DirPath);
	OutPackageDesc.PackageType = SourcePackageDesc._PackageType;
	OutPackageDesc.bEnableVerseAssetReflection = SourcePackageDesc._bEnableVerseAssetReflection;
	SetPackageSettingsForUploadFromPackageSettings(OutPackageDesc.Settings, SourcePackageDesc._Settings);
}

#endif // WITH_VERSE_COMPILER

/* FSolarisModule
 *****************************************************************************/
void FSolarisModule::StartupModule()
{
	uLangUE::Initialize();
#if WITH_VERSE_COMPILER
	Verse::ScriptReflection::Startup();
#endif
	Verse::FallbackContentScope::Startup();

	// Load the interop module
	IVerseNativeModule& NativeModule = IVerseNativeModule::Get();

	FCoreDelegates::OnAllModuleLoadingPhasesComplete.AddRaw(this, &FSolarisModule::OnAllModuleLoadingPhasesComplete);
#if WITH_VERSE_BPVM
	PostGarbageCollectDelegateHandle = FCoreUObjectDelegates::GetPostGarbageCollect().AddStatic(&USolarisUtilLibrary::FlushCallSiteCaches);
#endif
#if WITH_VERSE_BPVM
	Verse::FDiagnosticDelegates::CallstackProvider.BindRaw(this, &FSolarisModule::GetDebugCallstack);
#endif

	// NOTE: (yiliang.siew) This is so that we can capture the session ID broadcast either by UE or other games for servers
	// when we want to associate server logs to Verse runtime events.
	FCoreDelegates::GameSessionIDChanged.AddRaw(this, &FSolarisModule::OnGameSessionIDChanged);

	// Create runtime object
	SolRuntime = MakeShared<FSolarisRuntime>();

	Leaderboards = MakeShared<FSolarisLeaderboards>();

	Persistence = MakeShared<FSolarisPersistence>();

	VerseVMEngineEnvironment = MakeShared<FVerseVMEngineEnvironment>();

#if WITH_VERSE_COMPILER
	// Instantiate our custom compiler passes
	ToolchainPasses.Emplace(SolRuntime);
	KnownAssetTypes = Verse::Assets::FKnownAssetTypes::MakeInstance();
#endif // WITH_VERSE_COMPILER

	// Switch debugging on if desired
#if WITH_EDITOR || defined(FORTNITE_CONTENT_WORKER_BUILD)
	bool bAllowDebugging = true;
#else
	bool bAllowDebugging = GIsServer;
#endif
	AllowDebugging(bAllowDebugging); // Only editor, content worker and server builds allow debugging.

#if !WITH_EDITORONLY_DATA && WITH_VERSE_COMPILER
	// Cooked builds record their cooked digest and generated type UPackages up front, for Verse Hot Reload to load later
	bShouldGatherCookedVersePackagesForHotReload = true;
#endif

	// Initialize our cached list of Verse plugins
	TArray<TSharedRef<IPlugin>> EnabledMountedPluginsWithVerse = IPluginManager::Get().GetEnabledPluginsWithVerse();
	VerseMountedPlugins.Reserve(EnabledMountedPluginsWithVerse.Num());
	for (const TSharedRef<IPlugin>& Plugin : EnabledMountedPluginsWithVerse)
	{
		DeferPluginToHandleWhenGatheringCompletes(Plugin);
	}

	// Listen to JIT/purge requests for VNI modules
	// When WITH_VERSE_COMPILER, wait for SolarisCompilerModule to load before listening for JIT requests.
#if !WITH_VERSE_COMPILER
	NativeModule.RegisterVniPackageJitDelegate(IVerseNativeModule::FVniPackageJitDelegate::CreateRaw(this, &FSolarisModule::JitVniPackages));
#endif
	NativeModule.RegisterVniPackagePurgeDelegate(IVerseNativeModule::FVniPackagePurgeDelegate::CreateRaw(this, &FSolarisModule::PurgeVniPackage));

	IPluginManager& PluginManager = IPluginManager::Get();
	PluginManager.OnNewPluginContentMounted().AddRaw(this, &FSolarisModule::OnNewPluginMounted);
	PluginManager.OnPluginUnmounted().AddRaw(this, &FSolarisModule::OnPluginUnmounted);

#if WITH_EDITOR
	UE::Cook::FDelegates::ModifyCook.AddRaw(this, &FSolarisModule::ModifyCook);
#endif

	bIsDuplicatingPlugin = false;

	// A batched plugin load finished: drain everything it held into one build.
	OnAllHoldsReleasedDelegateHandle = FSolarisVerseBuildGate::OnAllHoldsReleased.AddLambda([this]()
		{
			TryHandlingDeferredPlugins();
		});
}

void FSolarisModule::ShutdownModule()
{
	Verse::FallbackContentScope::Shutdown();
#if WITH_VERSE_COMPILER
	Verse::ScriptReflection::Shutdown();
#endif
	// NOTE: (yiliang.siew) This warning is currently only intended to be emitted in contexts that that a Verse build
	// must have happend for the output of the process to be valid.
#if defined(FORTNITE_CONTENT_WORKER_BUILD) && FORTNITE_CONTENT_WORKER_BUILD == 1
	static constexpr bool bShouldCheckDeferredPluginsWereBuilt = true;
#else
	static const bool bShouldCheckDeferredPluginsWereBuilt = IsRunningCookCommandlet() || IsRunningCookOnTheFly();
#endif
	if (bShouldCheckDeferredPluginsWereBuilt && !DeferredPluginsToHandle.IsEmpty())
	{
		TStringBuilder<256> ErrMsg;
		ErrMsg.Append("The following plugins were scheduled to be considered for Verse compilation, but never did:\n");
		for (const TSharedRef<IPlugin>& Plugin : DeferredPluginsToHandle)
		{
			ErrMsg.Appendf(TEXT("%s\n"), *Plugin->GetName());
		}
		// TODO: (yiliang.siew) This should be a blocking error message but is temporarily a warning for now. See: https://jira.it.epicgames.com/browse/FORT-896012
		UE_LOGF(LogSolaris, Warning, "%ls", *ErrMsg);
	}
	if (OnAllHoldsReleasedDelegateHandle.IsValid())
	{
		FSolarisVerseBuildGate::OnAllHoldsReleased.Remove(OnAllHoldsReleasedDelegateHandle);
		OnAllHoldsReleasedDelegateHandle.Reset();
	}

	FCoreDelegates::OnAllModuleLoadingPhasesComplete.RemoveAll(this);
#if WITH_VERSE_BPVM
	FCoreUObjectDelegates::GetPostGarbageCollect().Remove(PostGarbageCollectDelegateHandle);
#endif
	FCoreDelegates::GameSessionIDChanged.RemoveAll(this);

#if WITH_VERSE_BPVM
	Verse::FDiagnosticDelegates::CallstackProvider.Unbind();
#endif

	FPackageName::OnContentPathMounted().RemoveAll(this);
	FPackageName::OnContentPathDismounted().RemoveAll(this);

	if (IVerseNativeModule* NativeModule = IVerseNativeModule::GetPtr())
	{
		NativeModule->UnregisterVniPackageJitDelegate();
		NativeModule->UnregisterVniPackagePurgeDelegate();
	}

#if WITH_VERSE_COMPILER
	RuntimeErrorReportPipe.WaitUntilEmpty();
	KnownAssetTypes.Reset();
	ToolchainPasses.Reset();
#endif // WITH_VERSE_COMPILER

	CachedAllVersePackages.Reset();

	VerseVMEngineEnvironment.Reset();

	SolRuntime.Reset();

	Leaderboards.Reset();

	Persistence.Reset();

	// Deinitialize uLang core
	uLangUE::DeInitialize();
}

TSharedRef<ISolarisRuntime> FSolarisModule::GetRuntime() const
{
	return SolRuntime.ToSharedRef();
}

TSharedRef<ISolarisLeaderboards> FSolarisModule::GetLeaderboards() const
{
	return Leaderboards.ToSharedRef();
}

TSharedRef<Verse::IVersePersistence> FSolarisModule::GetPersistence() const
{
	return Persistence.ToSharedRef();
}


#if WITH_VERSE_COMPILER
TSharedRef<ISolarisIde> FSolarisModule::MakeDevEnvironment(const FSolIdeConfig& Config) const
{
	return MakeShared<FSolarisIde>(Config, SolRuntime.ToSharedRef());
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
// The asset registry learns of a Verse file added to or removed from disk through its directory watcher, some time
// after the change. A build started before then (an agent that writes source with file tools and builds at once, say)
// would compile the files the registry last saw: it fails on a file that is gone and leaves out a new one without a
// word, and for a file removed and written again it takes the classes the file declares away from the Blueprints
// derived from them. So the registry is told of the difference before its list is used. Returns whether it was.
static bool SyncAssetRegistryVerseFilesWithDisk(IAssetRegistry& AssetRegistry, const FString& PackagePath, const FString& DirectoryOnDisk, const TArray<FName>& KnownVerseFiles)
{
	int32 NumAdded = 0;
	int32 NumRemoved = 0;
	const TSet<FName> Known(KnownVerseFiles);
	// The name the asset registry has for a file on disk, or none when the file is not under PackagePath. For a file
	// outside every mounted content root the conversion (with AllowDots) succeeds and hands back the relative filename,
	// and VerseCreated asserts on a path that does not start with a slash, so such a file must not reach the registry.
	const auto ToRegistryName = [&PackagePath](const FString& Filename) -> FName
	{
		FString PackageName;
		FStringView RelativePath;
		if (FPackageName::TryConvertFilenameToLongPackageName(Filename, PackageName, /*OutFailureReason*/ nullptr, FPackageName::EConvertFlags::AllowDots)
			&& FPathViews::TryMakeChildPathRelativeTo(PackageName, PackagePath, RelativePath))
		{
			return FName(*(PackageName + FPaths::GetExtension(Filename, /*bIncludeDot*/ true)));
		}
		return NAME_None;
	};
	for (const FName& KnownFile : KnownVerseFiles)
	{
		const FString KnownFileString = KnownFile.ToString();
		FStringView RelativePath;
		if (FPathViews::TryMakeChildPathRelativeTo(KnownFileString, PackagePath, RelativePath))
		{
			const FString Filename = FPaths::Combine(DirectoryOnDisk, FString(RelativePath));
			if (!IFileManager::Get().FileExists(*Filename) && ToRegistryName(Filename) == KnownFile && AssetRegistry.VerseDeleted(Filename))
			{
				++NumRemoved;
			}
		}
	}
	TArray<FString> FilesOnDisk;
	IFileManager::Get().FindFilesRecursive(FilesOnDisk, *DirectoryOnDisk, TEXT("*.verse"), /*Files*/ true, /*Directories*/ false);
	for (const FString& Filename : FilesOnDisk)
	{
		const FName RegistryName = ToRegistryName(Filename);
		if (!RegistryName.IsNone() && !Known.Contains(RegistryName) && AssetRegistry.VerseCreated(Filename))
		{
			++NumAdded;
		}
	}
	if (NumAdded > 0 || NumRemoved > 0)
	{
		UE_LOGF(LogSolaris, Display, "Verse files under %ls changed on disk since the asset registry last saw them: %d added, %d removed.", *PackagePath, NumAdded, NumRemoved);
	}
	return NumAdded > 0 || NumRemoved > 0;
}

TOptional<TSharedRef<ISolIdeSourceProject>> FSolarisModule::CreateProjectSource(
	const TCHAR* ProjectName,
	EBuildMode BuildMode,
	const TSharedRef<ISolarisIdeDiagnostics>& IdeDiagnostics,
	const FVerseProjectContainer* PackagesToOverwriteForHotReload /*= nullptr*/) const
{
	TSharedRef<FVersePackages> VersePackages = GetAllVersePackages(PackagesToOverwriteForHotReload ? *PackagesToOverwriteForHotReload : FVerseProjectContainer{});
	return CreateProjectSource(ProjectName, VersePackages->Packages, BuildMode, IdeDiagnostics, PackagesToOverwriteForHotReload);
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
TOptional<TSharedRef<ISolIdeSourceProject>> FSolarisModule::CreateVniProjectSource(
	const TCHAR* ProjectName,
	TArrayView<const FVniPackageDesc*> RootPackages,
	const TSharedRef<ISolarisIdeDiagnostics>& IdeDiagnostics) const
{
	const TArray<FVersePackageDesc> Packages = GatherAllVniPackages(RootPackages);

	return CreateProjectSource(ProjectName, Packages, EBuildMode::Incremental, IdeDiagnostics);
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
TOptional<TSharedRef<ISolIdeSourceProject>> FSolarisModule::GetProjectSource(
	const FString& ProjectFilePath,
	const TSharedRef<ISolarisIdeDiagnostics>& IdeDiagnostics) const
{
	// Load project and handle errors that might occur
	const FString FullProjectFilePath = FPaths::ConvertRelativePathToFull(ProjectFilePath);

	uLang::TSRef<uLang::CDiagnostics> Diagnostics = CreateDiagnostics(IdeDiagnostics);

	uLang::TSRef<uLang::CSourceProject> SourceProject = uLang::TSRef<uLang::CSourceFileProject>::New(FULangConversionUtils::FStringToULangStr(FullProjectFilePath), GetVerseFileHandler(), Diagnostics);
	if (Diagnostics->HasErrors())
	{
		return TOptional<TSharedRef<ISolIdeSourceProject>>();
	}

	return TOptional<TSharedRef<ISolIdeSourceProject>>(MakeShared<FSolIdeSourceProject>(SourceProject));
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
namespace BuildStatisticsReplay
{

AUTORTFM_DISABLE static void EmitCount(ISolarisIdeDiagnostics& Sink, uLang::EBuildEvent Event, uint32_t Count)
{
	if (Count > 0)
	{
		Sink.OnBuildStatistic({Event, Count});
	}
}

/// Re-emits cached statistics as the events a live compile would have broadcast. One event carries the whole
/// count, since consumers accumulate the payload rather than count events.
AUTORTFM_DISABLE static void Emit(ISolarisIdeDiagnostics& Sink, const uLang::SBuildStatistics& Statistics)
{
	EmitCount(Sink, uLang::EBuildEvent::FunctionDefinition, Statistics.NumFunctions);
	EmitCount(Sink, uLang::EBuildEvent::ClassDefinition, Statistics.NumClasses);
	EmitCount(Sink, uLang::EBuildEvent::TopLevelDefinition, Statistics.NumTopLevelDefinitions);
	EmitCount(Sink, uLang::EBuildEvent::PredictsFunctionDefinition, Statistics.NumPredictsFunctions);
	EmitCount(Sink, uLang::EBuildEvent::PredictsVarDefinition, Statistics.NumPredictsVars);

	for (const uLang::CUTF8String& Name : Statistics.UsesOfExperimentalDefinitions)
	{
		Sink.OnBuildStatistic({uLang::EBuildEvent::UseOfExperimentalDefinition, Name});
	}
	for (const uLang::CUTF8String& Name : Statistics.UsesOfDeprecatedDefinitions)
	{
		Sink.OnBuildStatistic({uLang::EBuildEvent::UseOfDeprecatedDefinition, Name});
	}
	for (const uLang::CUTF8String& Name : Statistics.UsesOfDiscontinuedDefinitions)
	{
		Sink.OnBuildStatistic({uLang::EBuildEvent::UseOfDiscontinuedDefinition, Name});
	}
}
} // namespace BuildStatisticsReplay

int FSolarisModule::IncrementalizeProjectSource(const TSharedRef<ISolIdeSourceProject>& SourceProject, const uLang::SBuildParams& BuildParams, const EBuildMode BuildMode, FIncrementalizeOutcome* OutOutcome, ISolarisIdeDiagnostics* CachedDiagnosticsSink, const bool bReplayCachedStatistics) const
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisModule::IncrementalizeProjectSource);

	auto RecordOutcome = [OutOutcome](FName PackageName, EPackageIncrementalOutcome Outcome)
		{
			if (OutOutcome)
			{
				OutOutcome->PackageOutcomes.Add(PackageName, Outcome);
			}
		};

	TSharedRef<FSolIdeSourceProject> ResolvedProject = Solaris_Private::ResolveIdeSourceProject(SourceProject);
	uLang::TSRef<uLang::CSourceProject> Project = ResolvedProject->GetProject();
	int NumPackagesToCompile = 0;
	TArray<FName> SkippedPackageNames;
#if WITH_VERSE_VM
	const int32 UseFingerprintsValue = false;
#else
	const int32 UseFingerprintsValue = Verse::CVarUseIncrementalBuildFingerprints.GetValueOnAnyThread();
#endif

	// TODO: (yiliang.siew) If there are any compat constraint packages at all:
	// If fingerprints are on:
	// Check if any of the compat constraint packages have different/invalidated fingerprints
	// If so, invalidate all user packages + the corresponding compat constraint package fingerprints (so that they all recompile from source)
	// (if A-Published and B-Published exist and only A-Published is invalidated, then only invalidate A + B + A-Published)

	for (int32 PackageIndex = 0; PackageIndex < Project->_Packages.Num(); ++PackageIndex)
	{
		const uLang::TSPtr<uLang::CSourcePackage>& SourcePackage = Project->_Packages[PackageIndex]._Package;

		// NOTE: (yiliang.siew) Refresh the digest from the compiled package registry.
		FindDigestsForPackage(*SourcePackage);

		FName PackageName(*SourcePackage->GetName());
		bool bNeedRebuild = true;
		uLang::FSolFingerprint CurrentFingerprint;
		uLang::FSolFingerprint LastBuildFingerprint;
		if (UseFingerprintsValue && BuildMode == EBuildMode::Incremental) // TODO: (yiliang.siew) Then we can remove this.
		{
			if (SolRuntime->IsCompiled(PackageName) == Verse::EVersePackageCompiled::Loaded)
			{
				// Compiled packages loaded from disk can't be rebuilt
				bNeedRebuild = false;
				RecordOutcome(PackageName, EPackageIncrementalOutcome::WillBeSkippedLoaded);
			}
			else
			{
				LastBuildFingerprint = SolRuntime->GetLastBuildFingerprint(PackageName, BuildParams);
				CurrentFingerprint = SourcePackage->GetFingerprint();

				bNeedRebuild = LastBuildFingerprint == uLang::FSolFingerprint::Zero	// Has this package ever been compiled?
							|| LastBuildFingerprint != CurrentFingerprint;			// Has this package changed since last compile?
			}
		}
		else
		{
			// TODO: (yiliang.siew) In this branch, more aggressive - any compat constraint package being present means a full rebuild
			// of all user source packages and all compat constraint packages regardless of state in the CPR.
			bNeedRebuild = !IsPackageExternal(PackageName, BuildMode);
		}
		
		// Avoid recompiling VNI packages except on load - 
		// IsCompiled==None means not-yet-deployed (must build to register bindings)
		const bool bIsVniPackage = SourcePackage->GetSettings()._VniDestDir.IsSet();
		if (bIsVniPackage)
		{
			// A VNI package that generates no types reports None even after it was built, so also trust a matching fingerprint from this session's build
			const bool bIsDeployed = SolRuntime->IsCompiled(PackageName) != Verse::EVersePackageCompiled::None;
			const bool bIsBuiltAndUnchanged = LastBuildFingerprint != uLang::FSolFingerprint::Zero && LastBuildFingerprint == CurrentFingerprint;
			bNeedRebuild = !bIsDeployed && !bIsBuiltAndUnchanged;
		}

		// Mark already compiled packages as external so they won't get compiled again
		// In this scenario if we don't mark a package as external, the compiler will obliterate (VERSE_DEAD) that package's generated types but the package won't be recompiled
		// and we'll end up with references to instances of VERSE_DEAD classes from other packages that were also not recompiled but had their digests cooked.
		if (SourcePackage->GetSettings()._Role == uLang::EPackageRole::Source)
		{
			if (bNeedRebuild)
			{
				++NumPackagesToCompile;

				UE_CLOGF(UseFingerprintsValue, LogSolaris, Verbose, "Package %ls will be compiled. Current Fingerprint=%ls, Last Build Fingerprint=%ls",
					*FULangConversionUtils::ULangStrToFString(SourcePackage->GetName()),
					*FULangConversionUtils::ULangStrToFString(CurrentFingerprint.ToCUTF8String()),
					*FULangConversionUtils::ULangStrToFString(LastBuildFingerprint.ToCUTF8String()));
				RecordOutcome(PackageName, EPackageIncrementalOutcome::WillBeCompiled);
			}
			else
			{
				checkf(SourcePackage->_Digest.IsSet(), TEXT("Encountered external Verse package `%s` without a digest."), *PackageName.ToString()); // When we get here there must be a digest
				SourcePackage->SetRole(uLang::EPackageRole::External);
				RecordOutcome(PackageName, EPackageIncrementalOutcome::WillBeSkippedExternal);

				// The package is not compiled again, so semantic analysis will not diagnose it again either.
				if (CachedDiagnosticsSink)
				{
					TArray<FSolDiagnostic> CachedDiagnostics;
					SolRuntime->GetPackageBuildDiagnostics(PackageName, CachedDiagnostics);
					for (const FSolDiagnostic& Diagnostic : CachedDiagnostics)
					{
						CachedDiagnosticsSink->OnBuildDiagnostic(Diagnostic);
					}

					// Statistics are handled after the loop, once it is known whether this build compiles anything.
					SkippedPackageNames.Add(PackageName);
				}
			}
		}
		else
		{
			RecordOutcome(PackageName, EPackageIncrementalOutcome::Ignored);
		}
	}

	// Only when the build compiles nothing; otherwise External packages already count via their digests.
	if (bReplayCachedStatistics && NumPackagesToCompile == 0 && CachedDiagnosticsSink)
	{
		for (const FName SkippedPackageName : SkippedPackageNames)
		{
			uLang::SBuildStatistics CachedStatistics;
			if (SolRuntime->GetPackageBuildStatistics(SkippedPackageName, CachedStatistics))
			{
				BuildStatisticsReplay::Emit(*CachedDiagnosticsSink, CachedStatistics);
			}
		}
	}

	return NumPackagesToCompile;
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER

static const TCHAR* const SnapshotBuildVersionFileName = TEXT("Snapshot.buildversion");

AUTORTFM_DISABLE static FString GetSnapshotBuildVersion()
{
	return FString::Printf(TEXT("%s|%s"), FApp::GetBuildVersion(), *FEngineVersion::Current().ToString());
}

AUTORTFM_DISABLE static bool ShouldSnapshotPackage(const uLang::CSourceProject::SPackage& Package, const FSolarisRuntime& Runtime)
{
	const uLang::CSourcePackage& SourcePackage = *Package._Package;
	const uLang::CSourcePackage::SSettings& Settings = SourcePackage.GetSettings();
	// NOTE: (yiliang.siew) Only write out packages that you could conceivably have edited. For framework packages in uncooked editors this means only non-native (i.e. no `.native.verse`) packages.
	const bool bIsEditablePackage = (!uLang::IsAPIScope(Settings._VerseScope) || !Settings._VniDestDir.IsSet())
		&& !Package._bReadonly // NOTE: (yiliang.siew) Don't write out asset reflection package since that's not editable by the user
		&& Settings._Role != uLang::ConstraintPackageRole
		&& Runtime.IsCompiled(FName(*SourcePackage.GetName())) != Verse::EVersePackageCompiled::Loaded;
	return bIsEditablePackage;
}

void FSolarisModule::CombineUserSnapshotWithCookedPackages(const TSharedRef<ISolIdeSourceProject>& SourceProject, const TSharedRef<ISolIdeSourceProject>& SnapshotProject)
{
	const TSharedRef<FSolIdeSourceProject> SolIdeSourceProject = Solaris_Private::ResolveIdeSourceProject(SourceProject);

	// NOTE: (yiliang.siew) Combine the snapshot source project with the packages from the original project that are not snapshotted
	// (cooked packages, VNI framework packages and generated packages), while maintaining the order that they were originally in.
	// This ensures that we only compile packages whose sources could actually have been modified and do not rely on stale snapshotted packages.
	uLang::TArray<uLang::CSourceProject::SPackage> CurrentSnapshotPackages;
	const uLang::TSRef<uLang::CSourceProject>& CurrentProject = SolIdeSourceProject->GetProject();
	CurrentSnapshotPackages.Reserve(CurrentProject->_Packages.Num());
	for (const uLang::CSourceProject::SPackage& ExistingPackage : CurrentProject->_Packages)
	{
		if (!ShouldSnapshotPackage(ExistingPackage, *SolRuntime))
		{
			CurrentSnapshotPackages.Add(ExistingPackage);
		}
	}
	if (CurrentSnapshotPackages.Num() > 0)
	{
		CurrentSnapshotPackages.Append(SnapshotProject->GetProject()->_Packages);  // Add the existing user packages now to combine them
		SnapshotProject->GetProject()->_Packages = CurrentSnapshotPackages;
	}
}

TOptional<TSharedRef<ISolIdeSourceProject>> FSolarisModule::CreateSnapshot(const TSharedRef<ISolIdeSourceProject> SourceProject, const FString& SnapshotBasePath)
{
	VERSE_ITERATION_SCOPE(SolarisModule_CreateSnapshot);

	const TSharedRef<FSolIdeSourceProject> SolIdeSourceProject = Solaris_Private::ResolveIdeSourceProject(SourceProject);
	const uLang::CSourceFileProject* const MaybeSourceFileProject = SolIdeSourceProject->GetProject().As<uLang::CSourceFileProject>();

	if (MaybeSourceFileProject)
	{
		uLang::CUTF8String ResultProjectPath;
		uLang::TSRef<uLang::CDiagnostics> SnapshotDiagnostics = uLang::TSRef<uLang::CDiagnostics>::New();
		uLang::CSourceProjectWriter Writer(GetVerseFileHandler(), SnapshotDiagnostics);
		// NOTE: (yiliang.siew) For rollback compiles, we write out only the sources of non-native Verse packages that could have been actually edited.
		uLang::TSRef<uLang::CSourceProject> SourcesProject = uLang::TSRef<uLang::CSourceProject>::New(*SolIdeSourceProject->GetProject());
		SourcesProject->_Packages.RemoveAll([this](const uLang::CSourceProject::SPackage& Package)
		{
			return !ShouldSnapshotPackage(Package, *SolRuntime);
		});
		const FString FullSnapshotBasePath = FPaths::ConvertRelativePathToFull(SnapshotBasePath);
		const FString SnapshotBuildVersionFilePath = FPaths::Combine(FullSnapshotBasePath, SnapshotBuildVersionFileName);
		if (IFileManager::Get().Delete(*SnapshotBuildVersionFilePath, /*RequireExists*/ false, /*EvenReadOnly*/ true, /*Quiet*/ true)
			&& Writer.WriteProject(*SourcesProject, FULangConversionUtils::FStringToULangStr(FullSnapshotBasePath), &ResultProjectPath, uLang::CSourceProjectWriter::EWriteFlags::Sources))
		{
			const FString FullProjectFilePath = FPaths::ConvertRelativePathToFull(FULangConversionUtils::ULangStrToFString(ResultProjectPath));
			uLang::TSRef<uLang::CSourceProject> SnapshotProject = uLang::TSRef<uLang::CSourceFileProject>::New(FULangConversionUtils::FStringToULangStr(FullProjectFilePath), GetVerseFileHandler(), SnapshotDiagnostics);
			TSharedRef<ISolIdeSourceProject> SolSnapshotProject = MakeShared<FSolIdeSourceProject>(SnapshotProject);
			if (!SnapshotDiagnostics->HasErrors()
				&& FFileHelper::SaveStringToFile(GetSnapshotBuildVersion(), *SnapshotBuildVersionFilePath))
			{
				return TOptional<TSharedRef<ISolIdeSourceProject>>(SolSnapshotProject);
			}
		}
	}

	return TOptional<TSharedRef<ISolIdeSourceProject>>();
}

bool FSolarisModule::IsSnapshotValid(const FString& SnapshotBasePath) const
{
	FString BuildVersion;
	const bool bDoesBuildMatch = FFileHelper::LoadFileToString(BuildVersion, *FPaths::Combine(FPaths::ConvertRelativePathToFull(SnapshotBasePath), SnapshotBuildVersionFileName))
		&& BuildVersion == GetSnapshotBuildVersion();
	return bDoesBuildMatch;
}

void FSolarisModule::CacheKnownAssetTypes()
{
	if (ensure(KnownAssetTypes))
	{
		KnownAssetTypes->Refresh(*SolRuntime);
	}
}

void FSolarisModule::RegisterAssetReflectionOverride(Verse::AssetReflection::IOverride* Override)
{
	if (ensure(KnownAssetTypes))
	{
		KnownAssetTypes->RegisterAssetReflectionOverride(Override);
	}
}

void FSolarisModule::UnregisterAssetReflectionOverride(Verse::AssetReflection::IOverride* Override)
{
	if (ensure(KnownAssetTypes))
	{
		KnownAssetTypes->UnregisterAssetReflectionOverride(Override);
	}
}

void FSolarisModule::RegisterInstancedAssetReflection(Verse::AssetReflection::IInstancedAsset* InstancedAsset)
{
	if (ensure(KnownAssetTypes))
	{
		KnownAssetTypes->RegisterInstancedAssetReflection(InstancedAsset);
	}
}

void FSolarisModule::UnregisterInstancedAssetReflection(Verse::AssetReflection::IInstancedAsset* InstancedAsset)
{
	if (ensure(KnownAssetTypes))
	{
		KnownAssetTypes->UnregisterInstancedAssetReflection(InstancedAsset);
	}
}

TOptional<ISolarisModule::FAssetManifestResult> FSolarisModule::GenerateAssetManifest(const FAssetData& Asset) const
{
	return GenerateAssetManifest(MakeConstArrayView(&Asset, 1));
}

TOptional<ISolarisModule::FAssetManifestResult> FSolarisModule::GenerateAssetManifest(TConstArrayView<FAssetData> Assets) const
{
	if (!KnownAssetTypes || Assets.IsEmpty())
	{
		return {};
	}

	const FName MountPoint = FPackageName::GetPackageMountPoint(Assets[0].PackageName.ToString());
	if (MountPoint.IsNone())
	{
		return {};
	}
	for (const FAssetData& Asset : Assets)
	{
		if (!Asset.IsValid() || FPackageName::GetPackageMountPoint(Asset.PackageName.ToString()) != MountPoint)
		{
			return {};
		}
	}
	const FString MountPointName = MountPoint.ToString();

	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(MountPointName);
	if (!Plugin.IsValid())
	{
		return {};
	}
	const FPluginDescriptor& Descriptor = Plugin->GetDescriptor();

	uLang::CSourcePackage::SSettings Settings;
	Settings._VersePath = FULangConversionUtils::FStringToULangStr(Descriptor.VersePath);
	Settings._VerseScope = static_cast<uLang::EVerseScope>(Descriptor.VerseScope);
	if (Descriptor.VerseVersion.IsSet())
	{
		Settings._VerseVersion = Descriptor.VerseVersion.GetValue();
	}
	Settings._bEnableSceneGraph = Descriptor.bEnableSceneGraph;
	Settings._bEnableSceneGraphAnimation = Descriptor.bEnableSceneGraphAnimation;
	Settings._bEnableSkeletalMeshAsComponent = Descriptor.bEnableSkeletalMeshAsComponent;
	Settings._bEnableAssetRedirectorReflection = Descriptor.bEnableVerseAssetRedirectorReflection;
	Settings._DefaultAssetAccessSpecifier = static_cast<uLang::EAssetAccessSpecifier>(Descriptor.DefaultVerseAssetAccessSpecifier);
	for (const FString& ScopedAccessPath : Descriptor.AdditionalVerseScopedAccessPaths)
	{
		Settings._AdditionalScopedAccessPaths.Add(FULangConversionUtils::FStringToULangStr(ScopedAccessPath));
	}
	Settings._bDefsInClassesInAssetManifests = Descriptor.bCanContainVerse;
	for (const FString& VerseRootModuleScope : Descriptor.VerseRootModuleScopes)
	{
		Settings._RootModuleScopes.Add(FULangConversionUtils::FStringToULangStr(VerseRootModuleScope));
	}

	const uLang::CUTF8String PackageName = FULangConversionUtils::FStringToULangStr(MountPointName);
	const bool bRequiresInternalAPI = Verse::FPackageName::PackageRequiresInternalAPI(PackageName.AsCString(), static_cast<EVersePackageScope>(Descriptor.VerseScope));

	FAssetManifestResult Result;
	const Verse::AssetReflection::FScopedReflectionPass ReflectionPass(Assets);
	Result.Manifest = KnownAssetTypes->GenerateAssetManifest(TArray<FAssetData>(Assets), PackageName, Settings, bRequiresInternalAPI, Result.DependencyPackages, Result.ClassImports, Result.DigestNotes);
	return Result;
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
TSharedRef<IVersaTilesIde> FSolarisModule::MakeVplIde(const uLang::CUTF8String& ProjectFilePath, const uLang::CUTF8String& Document, const uLang::EVersaTilesIdeLayout InDisplayType, const TSharedRef<SDockTab>& ConstructUnderMajorTab, const FVisualVerseBuildDelegates& Config, const TSharedPtr<SWindow> ConstructUnderWindow) const
{
	return IULangVplModule::Get().MakeVplIdeWidget(ProjectFilePath, Document, InDisplayType, ConstructUnderMajorTab, Config, ConstructUnderWindow);
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
TSharedRef<IVplHost> FSolarisModule::MakeVplFromDataSource(const TSharedRef<ISolIdeDataSource>& InDataSource) const
{
	TSharedRef<FSolIdeDataSource> DataSource = Solaris_Private::ResolveIdeDataSource(InDataSource);
	return IULangVplModule::Get().MakeVplWidget(DataSource);
}
#endif // WITH_VERSE_COMPILER

#if WITH_VERSE_COMPILER
TSharedRef<SWidget> FSolarisModule::Dev_MakeVstTreeFromDataSource(const TSharedRef<ISolIdeDataSource>& InDataSource) const
{
	TSharedRef<FSolIdeDataSource> DataSource = Solaris_Private::ResolveIdeDataSource(InDataSource);
	return IULangVplModule::Get().MakeVstTreeWidget(DataSource);
}
#endif // WITH_VERSE_COMPILER

FSolarisModule::FOnVersePluginMountedEvent& FSolarisModule::OnVersePluginMounted()
{
	return OnVersePluginMountedEvent;
}

FSolarisModule::FOnVersePluginDismountedEvent& FSolarisModule::OnVersePluginDismounted()
{
	return OnVersePluginDismountedEvent;
}

FSolarisModule::FOnEntitlementsLinkedEvent& FSolarisModule::OnEntitlementsLinked()
{
	return OnEntitlementsLinkedEvent;
}

#if WITH_VERSE_COMPILER
void FSolarisModule::RegisterOnRequestVniJitDelegate(FSolarisModule::FOnRequestVniJit Delegate)
{
	OnRequestVniJitDelegate = Delegate;
	IVerseNativeModule::Get().RegisterVniPackageJitDelegate(IVerseNativeModule::FVniPackageJitDelegate::CreateRaw(this, &FSolarisModule::JitVniPackages));
}
void FSolarisModule::UnregisterOnRequestVniJitDelegate()
{
	OnRequestVniJitDelegate.Unbind();
}

FSolarisModule::FOnRequestVerseBuildDelegate& FSolarisModule::OnRequestVerseBuild()
{
	return OnRequestVerseBuildDelegate;
}
#endif  // WITH_VERSE_COMPILER

void FSolarisModule::AllowDebugging(bool bAllow)
{
	SolRuntime->AllowDebugging(bAllow);
}

bool FSolarisModule::IsDebuggingAllowed() const
{
	return SolRuntime->IsDebuggingAllowed();
}

#if WITH_VERSE_BPVM
bool FSolarisModule::GetDebugCallstack(
	Verse::FAddDiagnosticEntry&& AddDiagnosticEntry,
	const Verse::ECallstackOptions Options,
	const FFrame* StackFrame) const
{
	TSharedPtr<FVersePackages> VersePackages;
	if (!EnumHasAnyFlags(Options, Verse::ECallstackOptions::UseRelativeSourcePaths))
	{
		VersePackages = GetAllVersePackages(); // make sure the collection of packages has been refreshed
	}
	return SolRuntime->GetDebugCallstack(MoveTemp(AddDiagnosticEntry), [VersePackages](FName VersePackageName, const uLang::CUTF8String& PackageRelativePath) -> uLang::CUTF8String
		{
			// A snippet on a different drive from its package is stored absolute.
			if (!uLang::FilePathUtils::IsPathRelative(PackageRelativePath))
			{
				return PackageRelativePath;
			}
			FVersePackageDesc* const* Package = VersePackages->Lookup.Find(VersePackageName);
			return Package != nullptr ? uLang::CUTF8String("%s/%s", *(*Package)->_DirPath, *PackageRelativePath) : uLang::CUTF8String();
		}, Options, StackFrame);
}

#endif

#if WITH_VERSE_COMPILER
/** Runs CrashReportClient on the report in LogStorageTempFolder, waits for it to finish, then deletes the folder. Returns whether the report was sent. */
static bool UploadVerseRuntimeErrorReport(const FString& LogStorageTempFolder, const FString& ReportGuid, const FString& ReportAsXmlString)
{
	IFileManager& FileManager = IFileManager::Get();

	// NOTE: (yiliang.siew) If you're debugging the Crash Reporter client itself, you might need to change the enum to point at your build flavour of Crash Reporter.
#if PLATFORM_WINDOWS	// On Windows, we don't have the `-Shipping` suffix, so we do this custom logic here. Refer to `WindowsPlatformCrashContext.cpp`.
	const FString PlatformName = FPlatformProcess::GetBinariesSubdirectory();
	FString CrashReportClientPath = FPaths::EngineDir() / FString::Printf(TEXT("Binaries/%s/%s"), *PlatformName, TEXT("CrashReportClient"));
	CrashReportClientPath = FPaths::ConvertRelativePathToFull(CrashReportClientPath);
	FPaths::MakePlatformFilename(CrashReportClientPath);
	CrashReportClientPath += TEXT(".exe");
#else
	// This follows what we ship. Refer to `UnixPlatformCrashContext.cpp`.
	FString CrashReportClientPath = FPaths::ConvertRelativePathToFull(FPlatformProcess::GenerateApplicationPath(TEXT("CrashReportClient"), EBuildConfiguration::Development));
#endif  // PLATFORM_WINDOWS
	// NOTE: (yiliang.siew) No need to send `CrashGUID`/`AppName` since we're manually writing in the report that we're sending.
	const FString CrashReportClientArgs = FString::Printf(TEXT("-NoAnalytics -ImplicitSend -Unattended -CleanCrashReports -nullrhi \"%s\""), *LogStorageTempFolder);
	UE_LOGF(LogSolaris, Verbose, "Submitting Verse runtime error crash report: %ls %ls...", *CrashReportClientPath, *CrashReportClientArgs);
	FProcHandle CrashReporterProcHandle = FPlatformProcess::CreateProc(*CrashReportClientPath, *CrashReportClientArgs, true, false, false, nullptr, 0, nullptr, nullptr);
	bool bReported = false;
	if (CrashReporterProcHandle.IsValid())
	{
		constexpr double CrashReporterTimeoutSeconds = 60.0;
		constexpr double CrashReporterPollIntervalSeconds = 0.05;
		// Let the scheduler run another background worker while this one waits on CrashReportClient.
		LowLevelTasks::FOversubscriptionScope OversubscriptionScope;
		const bool bExited = FPlatformProcess::WaitForProcWithTimeout(CrashReporterProcHandle, CrashReporterTimeoutSeconds, CrashReporterPollIntervalSeconds);
		int32 CrashReporterReturnCode = 0;
		if (!bExited)
		{
			UE_LOGF(LogSolaris, Warning, "CrashReportClient did not finish within %g seconds; terminating it. The Verse runtime error event may not have been reported.", CrashReporterTimeoutSeconds);
			FPlatformProcess::TerminateProc(CrashReporterProcHandle, /*KillTree*/ true);
		}
		else if (!FPlatformProcess::GetProcReturnCode(CrashReporterProcHandle, &CrashReporterReturnCode))
		{
			UE_LOGF(LogSolaris, Warning, "CrashReportClient finished but its exit code could not be retrieved; the Verse runtime error event is not considered reported.");
		}
		else if (CrashReporterReturnCode != 0)
		{
			UE_LOGF(LogSolaris, Warning, "CrashReportClient finished with exit code %d; the Verse runtime error event may not have been reported.", CrashReporterReturnCode);
		}
		else
		{
			bReported = true;
			UE_LOGF(LogSolaris, Verbose, "Successfully reported Verse runtime error event to Crash Reporter.");
		}

		if (!bReported)
		{
			UE_LOGF(LogSolaris, Warning, "Verse runtime error report:\n"
				"--------------------------------------------------------------------------------\n"
				"Report GUID: %ls\n"
				"CrashReportClient invocation: %ls %ls\n"
				"\n"
				"%ls\n"
				"--------------------------------------------------------------------------------",
				*ReportGuid, *CrashReportClientPath, *CrashReportClientArgs, *ReportAsXmlString);
		}
		FPlatformProcess::CloseProc(CrashReporterProcHandle);
	}
	else
	{
		UE_LOGF(LogSolaris, Warning, "Could not start crash report client using: %ls %ls; skipping reporting of Verse runtime error event!", *CrashReportClientPath, *CrashReportClientArgs);
	}

	if (!FileManager.DeleteDirectory(*LogStorageTempFolder, /*bRequireExists*/ false, /*bTree*/ true))
	{
		UE_LOGF(LogSolaris, Warning, "Failed to clean up temporary directory: %ls!", *LogStorageTempFolder);
	}

	return bReported;
}
#endif // WITH_VERSE_COMPILER

bool FSolarisModule::ReportVerseRuntimeErrorToCrashReporter(
	const Verse::ERuntimeDiagnostic Diagnostic,
	const FText& Message,
	const TArray<TPair<FString, FString>>& AdditionalRuntimeProperties,
	const TArray<TPair<FString, FString>>& AdditionalRuntimeSections,
	const TArray<TPair<FString, FString>>& AdditionalGameDataProperties,
	const TArray<TPair<FString, FString>>& AdditionalGameDataSections,
	const FString& RuntimeErrorText)
{
	// This writes files and launches CrashReportClient, which can't be rolled back, so it must run in the open.
	if (AutoRTFM::IsClosed())
	{
		UE_LOGF(LogSolaris, Warning, "A Verse runtime error report was requested inside a transaction; skipping reporting to Crash Reporter.");
		return false;
	}

	// NOTE: (yiliang.siew) If a debugger is attached, presume that a developer is currently debugging the server
	// in a non-production environment and thus we don't want to spam analytics/Crash Reporter with spurious reports,
	// potentially muddling our analytics.
	const ISolarisModule::EReportVerseRuntimeErrors ReportVerseRuntimeErrors = static_cast<ISolarisModule::EReportVerseRuntimeErrors>(Verse::CVarReportVerseRuntimeErrors.GetValueOnAnyThread());
	switch (ReportVerseRuntimeErrors)
	{
		case ISolarisModule::EReportVerseRuntimeErrors::Never:
			UE_LOGF(LogSolaris, Verbose, "`Verse.Diagnostics.ReportVerseRuntimeErrors` was set to skip reporting of Verse runtime error to Crash Reporter.");
			return true;
		case ISolarisModule::EReportVerseRuntimeErrors::WhenNoDebuggerAttached:
			if (FPlatformMisc::IsDebuggerPresent())
			{
				UE_LOGF(LogSolaris, Display, "Detected a debugger was attached; skipping reporting of Verse runtime error to Crash Reporter.");
				return true;
			}
			break;
		case ISolarisModule::EReportVerseRuntimeErrors::GenerateCrashReportOnly:
			UE_LOGF(LogSolaris, Display, "`Verse.Diagnostics.ReportVerseRuntimeErrors` was set to only generate a crash report; skipping reporting of Verse runtime error to Crash Reporter.");
			[[fallthrough]];
		case ISolarisModule::EReportVerseRuntimeErrors::Always:
			[[fallthrough]];
		default:
			break;
	}

#if WITH_VERSE_COMPILER
	const bool bUploadInBackground = Verse::CVarUploadVerseRuntimeErrorReportsInBackground.GetValueOnAnyThread();
	const int32 MaxPendingReports = Verse::CVarMaxPendingVerseRuntimeErrorReports.GetValueOnAnyThread();
	if (ReportVerseRuntimeErrors != ISolarisModule::EReportVerseRuntimeErrors::GenerateCrashReportOnly
		&& bUploadInBackground && MaxPendingReports > 0 && NumPendingRuntimeErrorReports.load() >= MaxPendingReports)
	{
		UE_LOGF(LogSolaris, Warning, "%d Verse runtime error reports are already waiting to upload; skipping reporting of this one to Crash Reporter.", MaxPendingReports);
		return false;
	}

	// This should be the same as the FN release version in the format: `++Fortnite+Release-28.20-CL-31373665`.
	// We log the CL number too since it might be helpful for reproducing a runtime error from a specific version
	// of the Verse compiler.
	const TCHAR* BuildVersion = FApp::GetBuildVersion();
	ISolarisModule& SolarisModule = ISolarisModule::Get();

	// NOTE: (yiliang.siew) This generic string should _not_ contain any code-specific information, because this is meant to
	// be used in contexts where it may not be legal to store EGPI within. Edit this information with caution!
	const FString GenericVerseRuntimeErrorString = FString::Printf(TEXT("%s"), ANSI_TO_TCHAR(Verse::GetRuntimeDiagnosticInfo(Diagnostic).Description));
	const FString VerseRuntimeErrorString = Verse::AsFormattedString(Diagnostic, Message);

	const bool bRuntimeErrorTextAvailable = !RuntimeErrorText.IsEmpty();
	if (!bRuntimeErrorTextAvailable)
	{
		UE_LOGF(LogSolaris, Warning, "Could not generate a portable callstack hash for Verse runtime error.");
	}

	// As a fallback, empty runtime-error text is hashed as if it were GenericVerseRuntimeErrorString.
	const FString& HashSource = bRuntimeErrorTextAvailable ? RuntimeErrorText : GenericVerseRuntimeErrorString;
	FSHA1 Sha;
	FSHAHash Hash;
	Sha.UpdateWithString(*HashSource, HashSource.Len());
	Sha.Final();
	Sha.GetHash(Hash.Hash);
	const TOptional<FString> PortableCallstackHash = Hash.ToString();

	// Crash Report client basically requires us to write the XML crash report to disk and then run the client executable, passing it as an argument.
	// Unfortunate, but we follow the existing convention here.
	const FString ReportGuid = FGuid::NewGuid().ToString();
	SolarisModule.OnVerseRuntimeErrorGUIDCreated.Broadcast(ReportGuid);
	const FString LogStorageTempFolder = FPaths::ConvertRelativePathToFull(FPaths::Combine(*FPaths::ProjectSavedDir(), TEXT("VerseRuntimeErrors"), ReportGuid));
	IFileManager& FileManager = IFileManager::Get();
	if (!FileManager.MakeDirectory(*LogStorageTempFolder, /*Tree*/ true))
	{
		UE_LOGF(LogSolaris, Error, "Unable to create directory: %ls. Check that the volume has sufficient disk space and/or permissions to do so. Verse runtime error event will not be reported to CrashReporter as a result.", *LogStorageTempFolder);
		return false;
	}

	// NOTE: (yiliang.siew) We're storing the log file with the crash since it could provide important context for
	// internal developers as to what happened to trigger the runtime error, even though we're not exposing this to end-users.
	FString AbsoluteLogFilename = FPlatformOutputDevices::GetAbsoluteLogFilename();
	AbsoluteLogFilename = FileManager.ConvertToAbsolutePathForExternalAppForWrite(*AbsoluteLogFilename);
	const bool bShouldIncludeEngineLog = Verse::CVarIncludeServerLogWithVerseRuntimeEvents->GetBool() && FileManager.FileExists(*AbsoluteLogFilename);

	// NOTE: (yiliang.siew) Refer to `GenericPlatformCrashContext.cpp` for the names of these fields and why they're being used.
	// We're not relying on the `NCached` stuff for this because the machinery for `ReportEvent` is more suited to capturing
	// data (like hardware statistics) that we don't want to expose to creators - we want to curate the information we expose to
	// them very tightly. That's why we're manually formatting the report to send off to Crash Reporter here.
	FString ReportAsXmlString;
	FGenericCrashContext::AddHeader(ReportAsXmlString);
	FGenericCrashContext::BeginSection(ReportAsXmlString, FGenericCrashContext::RuntimePropertiesTag);
	{
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::CrashVersionTag, static_cast<int32>(ECrashDescVersions::VER_3_CrashContext));
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::ExecutionGuidTag, *FGenericCrashContext::ExecutionGuid.ToString());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::CrashGuidTag, *ReportGuid);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsEnsureTag, false);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsStallTag, false);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsAssertTag, false);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::CrashTypeTag, FGenericCrashContext::GetCrashTypeString(ECrashContextType::VerseRuntimeError));
		// This is the string that will get shown to end-users in the creator portal/content service. This is strictly controlled to have no possible
		// way to leak any EGPI, and should not deviate from the strings defined in `VERSE_RUNTIME_GLITCH_ENUM_DIAGNOSTICS`.
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::ErrorMessageTag, *GenericVerseRuntimeErrorString);
		// This is the non-public string that is visible in CrashReporter. This can be more detailed.
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::CrashReporterMessageTag, *VerseRuntimeErrorString);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::AttendedStatusTag, ::AttendedStatusToString(EUnattendedStatus::Unattended));
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::SecondsSinceStartTag, FPlatformTime::Seconds() - GStartTime);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::GameNameTag, FGenericCrashContext::GetGameName());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::BuildVersionTag, BuildVersion);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsRequestingExitTag, false);
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::ProcessIdTag, FPlatformProcess::GetCurrentProcessId());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsInternalBuildTag, FEngineBuildSettings::IsInternalBuild());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsPerforceBuildTag, FEngineBuildSettings::IsPerforceBuild());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsWithDebugInfoTag, FApp::GetIsWithDebugInfo());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::IsSourceDistributionTag, FEngineBuildSettings::IsSourceDistribution());
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::GameSessionIdTag, CurrentGameSessionId);

		if (bShouldIncludeEngineLog)
		{
			FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::LogFilePathTag, AbsoluteLogFilename);
		}

		// NOTE: (yiliang.siew) Verse callstacks are already portable since they are platform-independent.
		FGenericCrashContext::BeginSection(ReportAsXmlString, FGenericCrashContext::CallStackTag);
		{
			FGenericCrashContext::AppendEscapedXMLString(ReportAsXmlString, RuntimeErrorText);
		}
		FGenericCrashContext::EndSection(ReportAsXmlString, FGenericCrashContext::CallStackTag);
		FGenericCrashContext::BeginSection(ReportAsXmlString, FGenericCrashContext::PortableCallStackTag);
		{
			FGenericCrashContext::AppendEscapedXMLString(ReportAsXmlString, RuntimeErrorText);
		}
		FGenericCrashContext::EndSection(ReportAsXmlString, FGenericCrashContext::PortableCallStackTag);
		// NOTE: (yiliang.siew) In this case, our portable callstack and normal callstack are one and the same, so we don't need to add it again.
		// However, we add the hash for help in categorizing the callstacks.
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, FGenericCrashContext::PortableCallStackHashTag, PortableCallstackHash.Get(""));
	}
	{
		for (const TPair<FString, FString>& Pair : AdditionalRuntimeProperties)
		{
			FGenericCrashContext::AddCrashProperty(ReportAsXmlString, *Pair.Key, *Pair.Value);
		}

		for (const TPair<FString, FString>& Pair : AdditionalRuntimeSections)
		{
			FGenericCrashContext::BeginSection(ReportAsXmlString, *Pair.Key);
			{
				FGenericCrashContext::AppendEscapedXMLString(ReportAsXmlString, Pair.Value);
			}
			FGenericCrashContext::EndSection(ReportAsXmlString, *Pair.Key);
		}
	}
	FGenericCrashContext::EndSection(ReportAsXmlString, FGenericCrashContext::RuntimePropertiesTag);

	// NOTE: (yiliang.siew) Now come the non-standard Crash Reporter fields. These will not have the same benefits as fields
	// that are part of the standard template, since ElasticSearch search filters will treat all values as strings regardless
	// of their actual type.
	FGenericCrashContext::BeginSection(ReportAsXmlString, TEXT("GameData"));
	{
		FGenericCrashContext::AddCrashProperty(ReportAsXmlString, Verse::GenericCrashContextVerseRuntimeErrorCodeTag, Verse::GetRuntimeDiagnosticInfo(Diagnostic).Name);

		for (const TPair<FString, FString>& Pair : AdditionalGameDataProperties)
		{
			FGenericCrashContext::AddCrashProperty(ReportAsXmlString, *Pair.Key, *Pair.Value);
		}

		for (const TPair<FString, FString>& Pair : AdditionalGameDataSections)
		{
			FGenericCrashContext::BeginSection(ReportAsXmlString, *Pair.Key);
			{
				FGenericCrashContext::AppendEscapedXMLString(ReportAsXmlString, Pair.Value);
			}
			FGenericCrashContext::EndSection(ReportAsXmlString, *Pair.Key);
		}
	}
	
	FGenericCrashContext::EndSection(ReportAsXmlString, TEXT("GameData"));

	FGenericCrashContext::AddFooter(ReportAsXmlString);

	const FString LogFilename = FPaths::Combine(LogStorageTempFolder, FGenericCrashContext::CrashContextRuntimeXMLNameW);
	UE_LOGF(LogSolaris, Verbose, "Saving Verse runtime error report XML at: %ls.", *LogFilename);
	if (!FFileHelper::SaveStringToFile(ReportAsXmlString, *LogFilename, FFileHelper::EEncodingOptions::AutoDetect, &FileManager, FILEWRITE_AllowRead))
	{
		UE_LOGF(LogSolaris, Error, "Unable to write XML report at: %ls. Check that the volume has sufficient disk space and/or permissions to do so. Verse runtime error event will not be reported to CrashReporter as a result.", *LogFilename);
		return false;
	}

	// NOTE: (yiliang.siew) It seems like the `CrashReportClient.ini` file is required in order for it to successfully submit the crash report.
	const TCHAR* CrashConfigFilePath = FGenericCrashContext::GetCrashConfigFilePath();
	if (FileManager.FileExists(CrashConfigFilePath))
	{
		const FString CrashConfigFilename = FPaths::GetCleanFilename(CrashConfigFilePath);
		const FString CrashConfigDstAbsolute = FPaths::Combine(*LogStorageTempFolder, *CrashConfigFilename);
		if (FileManager.Copy(*CrashConfigDstAbsolute, CrashConfigFilePath, /*bReplace*/true, /*bEvenIfReadOnly*/true) != ECopyResult::COPY_OK)
		{
			UE_LOGF(LogSolaris, Warning, "Failed to copy crash config: %ls to: %ls.", *CrashConfigFilename, *CrashConfigDstAbsolute);
		}
	}
	else
	{
		UE_LOGF(LogSolaris, Warning, "Unable to retrieve crash config file.");
	}

	if (bShouldIncludeEngineLog)
	{
		const FString AbsoluteLogCleanFilename = FPaths::GetCleanFilename(AbsoluteLogFilename);
		const FString AbsoluteLogDstAbsolute = FPaths::Combine(*LogStorageTempFolder, *AbsoluteLogCleanFilename);
		// NOTE: (yiliang.siew) We do need to allow the log file to be written to here while copying it,
		// because we're doing so in-process while the log file is technically still open.
		bool bCopySuccess = false;
		{
			FPlatformOutputDevices::GetLog()->Flush();  // We want to force the logfile to have the latest logging information before copying it
			bCopySuccess = FileManager.Copy(*AbsoluteLogDstAbsolute,
											*AbsoluteLogFilename,
											/*bReplace*/ true,
											/*bEvenIfReadOnly*/ true,
											/*Attributes*/false,
											/*FCopyProgress*/nullptr,
											/*ReadFlags*/ FILEREAD_AllowWrite) == ECopyResult::COPY_OK;
		}
		if (!bCopySuccess)
		{
			UE_LOGF(LogSolaris, Warning, "Failed to copy log file: %ls to: %ls.", *AbsoluteLogFilename, *AbsoluteLogDstAbsolute);
		}
	}

	if (ReportVerseRuntimeErrors == ISolarisModule::EReportVerseRuntimeErrors::GenerateCrashReportOnly)
	{
		return true;
	}

	if (!bUploadInBackground)
	{
		return UploadVerseRuntimeErrorReport(LogStorageTempFolder, ReportGuid, ReportAsXmlString);
	}

	// Upload on a background task so the caller doesn't wait on CrashReportClient.
	++NumPendingRuntimeErrorReports;
	RuntimeErrorReportPipe.Launch(TEXT("UploadVerseRuntimeErrorReport"), [this, LogStorageTempFolder, ReportGuid, ReportAsXmlString = MoveTemp(ReportAsXmlString)]()
	{
		UploadVerseRuntimeErrorReport(LogStorageTempFolder, ReportGuid, ReportAsXmlString);
		--NumPendingRuntimeErrorReports;
	}, UE::Tasks::ETaskPriority::BackgroundNormal);
	return true;
#else  // No Verse compiler, can't report Verse runtime errors!
	UE_LOGF(LogSolaris, Warning, "A Verse runtime error occurred: %ls. No other information was available; skipping reporting of event to Crash Reporter!", *Verse::AsFormattedString(Diagnostic, Message));
	return false;
#endif	  // WITH_VERSE_COMPILER
}

void FSolarisModule::AddPluginToDenyList(const FString& PluginName)
{
	PluginDenyList.Add(PluginName);
	InvalidateCachedAllVersePackages();
}

void FSolarisModule::RemovePluginFromDenyList(const FString& PluginName)
{
	PluginDenyList.Remove(PluginName);
	InvalidateCachedAllVersePackages();
}

void FSolarisModule::SetIsDuplicatingPlugin(const bool bInIsDuplicatingPlugin)
{
	bIsDuplicatingPlugin = bInIsDuplicatingPlugin;
}

bool FSolarisModule::IsDuplicatingPlugin() const
{
	return bIsDuplicatingPlugin;
}


#if WITH_VERSE_COMPILER
const uLang::TSRef<FSolFileSystemBroker>& FSolarisModule::GetVerseFileHandler() const
{
	if (!VerseFileHandler)
	{
		VerseFileHandler.SetNew();
	}

	return VerseFileHandler.AsRef();
}
#endif // WITH_VERSE_COMPILER

static bool LoadFileToJson(const TCHAR* Filename, TSharedPtr<FJsonObject>& JsonObject)
{
	FString Text;
	if (!FFileHelper::LoadFileToString(Text, Filename))
	{
		return false;
	}
	TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
	if (!FJsonSerializer::Deserialize(Reader, JsonObject))
	{
		return false;
	}
	return true;
}

// The FN version at which sourceproperties.json with build version began to be written as part of upload.
static constexpr uint32 DefaultUploadedAtFNVersion = 2630;

// This should kept in sync with `ContentWorkerShared.GetVerseVersionArg`.
static uint32 ParseBuildVersion(FString BuildVersion)
{
	// A string major derived from a dashed release yields that release's version: "release-44-00-beta" and "23-00-uefn" are 4400 and 2300
	// (previously 0). Kept in sync with FormatVerseVersion in ValkyrieContentWorkerTasks.Shared.cs. The parser below is unchanged, so the
	// coerced "<major><minor>-suffix" form (4400-ltdd) and content uploaded from limited and preflight builds keep the version they have.
	FString Major;
	if (BuildVersion.Split(TEXT("."), &Major, nullptr))
	{
		static const FRegexPattern ReleaseMajorPattern{TEXT("^(?:pf-)?(?:release-)?(\\d+)-(\\d\\d)(?:-|$)"), ERegexPatternFlags::CaseInsensitive};
		FRegexMatcher ReleaseMajorMatcher{ReleaseMajorPattern, Major};
		if (ReleaseMajorMatcher.FindNext())
		{
			return FCString::Atoi(*ReleaseMajorMatcher.GetCaptureGroup(1)) * 100 + FCString::Atoi(*ReleaseMajorMatcher.GetCaptureGroup(2));
		}
	}

	static const FRegexPattern BuildVersionPattern{TEXT("([^\\d.]*(\\d+)[^\\d.]*)\\.(\\d\\d?)\\.\\d+")};
	FRegexMatcher BuildVersionMatcher{BuildVersionPattern, BuildVersion};
	if (!BuildVersionMatcher.FindNext())
	{
		return VerseFN::UploadedAtFNVersion::Latest;
	}
	FString SourceVersionMajor = BuildVersionMatcher.GetCaptureGroup(1);
	auto VerseVersionMain = static_cast<uint32>(FCString::Atoi(*BuildVersionMatcher.GetCaptureGroup(2)));
	auto VerseVersionMinor = static_cast<uint32>(FCString::Atoi(*BuildVersionMatcher.GetCaptureGroup(3)));
	auto First = *SourceVersionMajor;
	std::remove_const_t<std::remove_pointer_t<decltype(First)>>* Last;
	FCString::Strtoi(First, &Last, 10);
	if (Last == First)
	{
		VerseVersionMinor = 99;
	}
	return VerseVersionMain * 100 + VerseVersionMinor;
}

static uint32 ReadBuildVersion(FVersePackageDesc& Package)
{
	FString SourcePropertiesFile = FULangConversionUtils::ULangStrToFString(Package._DirPath) / TEXT("..") / TEXT("sourceproperties.json");
	TSharedPtr<FJsonObject> SourcePropertiesObject;
	if (!LoadFileToJson(*SourcePropertiesFile, SourcePropertiesObject))
	{
		return DefaultUploadedAtFNVersion;
	}
	const TSharedPtr<FJsonObject>* BuildObject;
	if (!SourcePropertiesObject->TryGetObjectField(TEXT("build"), BuildObject))
	{
		return DefaultUploadedAtFNVersion;
	}
	FString VersionString;
	if (!(*BuildObject)->TryGetStringField(TEXT("version"), VersionString))
	{
		return DefaultUploadedAtFNVersion;
	}
	return ParseBuildVersion(VersionString);
}

static void UpdateCachedPackageVersePath(FVersePackageDesc& Package, const TMap<uLang::CUTF8String, const uLang::TArray<uLang::CUTF8String>*>& DependencyPackageMap)
{
	if (Package._Settings._VersePackageRole != uLang::Cases<
		EVersePackageRole::GeneralCompatConstraint,
		EVersePackageRole::PersistenceCompatConstraint,
		EVersePackageRole::PersistenceSoftCompatConstraint>)
	{
		return;
	}
	FString ApiFile = FULangConversionUtils::ULangStrToFString(Package._DirPath) / TEXT("..") / TEXT("public") / TEXT("api.json");
	TSharedPtr<FJsonObject> ApiObject;
	if (!LoadFileToJson(*ApiFile, ApiObject))
	{
		return;
	}
	uint32 VerseVersion;
	if (!ApiObject->TryGetNumberField(TEXT("verseVersion"), VerseVersion))
	{
		return;
	}
	FString VersePath;
	if (!ApiObject->TryGetStringField(TEXT("versePath"), VersePath))
	{
		return;
	}
	const TArray<TSharedPtr<FJsonValue>>* VerseDependencies;
	if (!ApiObject->TryGetArrayField(TEXT("verseDependencies"), VerseDependencies))
	{
		return;
	}
	TSet<uLang::CUTF8String> DependencyPackageSet;
	// Initialize from current `_DependencyPackages`, which is initially made up
	// of available VNI packages, though after the first run of
	// `UpdateCachedPackageVersePath` will remain the transitive closure of
	// depenencies assuming `public/api.json` does not change.
	for (const auto& DependencyPackage : Package._Settings._DependencyPackages)
	{
		DependencyPackageSet.Add(DependencyPackage);
	}
	for (const auto& VerseDependency : *VerseDependencies)
	{
		FString DependencyPackage;
		if (!VerseDependency->TryGetString(DependencyPackage))
		{
			return;
		}
		uLang::CUTF8String DependencyPackageName = FULangConversionUtils::FStringToULangStr(::MoveTemp(DependencyPackage));
		// Add transitive closure of immediate dependency.
		auto DependencyPackageDependencies = DependencyPackageMap.Find(DependencyPackageName);
		if (!DependencyPackageDependencies)
		{
			// Not a Verse package.
			continue;
		}
		DependencyPackageSet.Add(DependencyPackageName);
		for (const uLang::CUTF8String& DependencyPackageDependency : **DependencyPackageDependencies)
		{
			DependencyPackageSet.Add(DependencyPackageDependency);
		}
	}
	uLang::TArray<uLang::CUTF8String> DependencyPackages;
	DependencyPackages.Reserve(DependencyPackageSet.Num());
	for (const auto& DependencyPackage : DependencyPackageSet)
	{
		DependencyPackages.Add(DependencyPackage);
	}
	uint32 UploadedAtFNVersion = ReadBuildVersion(Package);
	Package._Settings._VerseVersion = VerseVersion;
	Package._Settings._UploadedAtFNVersion = UploadedAtFNVersion;
	const uLang::CUTF8String PublishedVersePath = FULangConversionUtils::FStringToULangStr(VersePath);
	if (PublishedVersePath != Package._Settings._VersePath && Package._Settings._VerseRootModuleScopes.Num() > 0)
	{
		UE_LOGF(LogSolaris, Display, "Clearing the Verse root module scopes of compatibility package %ls: its published Verse path %ls differs from the current Verse path %ls.",
			*FULangConversionUtils::ULangStrToFString(Package._Name), *VersePath, *FULangConversionUtils::ULangStrToFString(Package._Settings._VersePath));
		Package._Settings._VerseRootModuleScopes.Empty();
	}
	Package._Settings._VersePath = PublishedVersePath;
	Package._Settings._DependencyPackages = ::MoveTemp(DependencyPackages);
}

static void UpdateCachedPackageVersePaths(TArray<FVersePackageDesc>& Packages)
{
	if (Verse::CVarCreateCompatConstraintPackages.GetValueOnAnyThread())
	{
		TMap<uLang::CUTF8String, const uLang::TArray<uLang::CUTF8String>*> DependencyPackageMap;
		for (const FVersePackageDesc& Package : Packages)
		{
			DependencyPackageMap.Add(Package._Name, &Package._Settings._DependencyPackages);
		}
		for (FVersePackageDesc& Package : Packages)
		{
			UpdateCachedPackageVersePath(Package, DependencyPackageMap);
		}
	}
}

void FSolarisModule::RefreshAdditionalOverriddenDependencies(FVersePluginContentInfo& MountedPlugin) const
{
	// Fetch the new collection of dependencies if the delegate is bound
	TSet<TSharedRef<IPlugin>> NewAdditionalOverriddenDependencies;
	if (RequestPluginOverriddenDependenciesDelegate.IsBound())
	{
		TOptional<TArray<TSharedRef<IPlugin>>> PluginOverriddenDependencies = RequestPluginOverriddenDependenciesDelegate.Execute(MountedPlugin.Plugin);
		if (PluginOverriddenDependencies.IsSet())
		{
			NewAdditionalOverriddenDependencies = TSet<TSharedRef<IPlugin>>(PluginOverriddenDependencies.GetValue());
		}
	}

	// If the collections have changed, then save the new collection and invalidate the cache
	if (NewAdditionalOverriddenDependencies.Num() != MountedPlugin.AdditionalOverriddenDependencies.Num() ||
		!NewAdditionalOverriddenDependencies.Includes(MountedPlugin.AdditionalOverriddenDependencies))
	{
		Swap(MountedPlugin.AdditionalOverriddenDependencies, NewAdditionalOverriddenDependencies);
		InvalidateCachedAllVersePackages();
	}
}

TSharedRef<FSolarisModule::FVersePackages> FSolarisModule::GetAllVersePackages(const FVerseProjectContainer& InPackagesToRecompile) const
{
	return AutoRTFM::Open([&]
	{
		// Refresh the possible additional overridden dependencies for all plugins.  We do this prior to checking the cache since it will invalidate
		// the cache if a change is detected.
		for (FVersePluginContentInfo& MountedPlugin : VerseMountedPlugins)
		{
			RefreshAdditionalOverriddenDependencies(MountedPlugin);
		}

		// If the cache is dirty or we are force recompiling packages, then refresh the cache
		if (!CachedAllVersePackages.IsValid() || InPackagesToRecompile.Packages.Num() > 0)
		{
			TArray<FVersePackageDesc> Packages = GatherAllVersePackages(InPackagesToRecompile);
			TMap<FName, FVersePackageDesc*> Lookup;
			Lookup.Reserve(Packages.Num());
			for (FVersePackageDesc& Package : Packages)
			{
				Lookup.Emplace(FName(*Package._Name), &Package);
			}
			UpdateCachedPackageVersePaths(Packages);
			CachedAllVersePackages = MakeShared<FVersePackages>(MoveTemp(Packages), MoveTemp(Lookup));
		}
		return CachedAllVersePackages.ToSharedRef();
	});
}

void FSolarisModule::OnAllModuleLoadingPhasesComplete()
{
	bAllModuleLoadingPhasesComplete = true;

#if WITH_VERSE_COMPILER
	CacheKnownAssetTypes();  // TODO: (yiliang.siew) This might need to also be deferred in the future but for now this doesn't seem to be affected.
#endif  // WITH_VERSE_COMPILER

	// We also need to call this here, because potentially Asset Registry gathering operations _might_ have completed
	// before all modules were loaded, and thus skipped from execution; we still want them to execute.
	TryHandlingDeferredPlugins();
}

void FSolarisModule::OnGameSessionIDChanged(const FString& SessionId)
{
	CurrentGameSessionId = SessionId;
}

#if WITH_EDITOR
void FSolarisModule::ModifyCook(UE::Cook::ICookInfo& CookInfo, TArray<UE::Cook::FPackageCookRule>& CookRules)
{
	FString DLCNAME;
	if (!FParse::Value(FCommandLine::Get(), TEXT("DLCNAME="), DLCNAME))
	{
		return;
	}
#if WITH_VERSE_COMPILER
	// Packages asset reflection reads cook only by request; the cook still skips those outside the plugin, base game included.
	TStringBuilder<128> DLCMountPoint;
	DLCMountPoint << TEXT('/') << DLCNAME << TEXT('/');
	const TSet<FName> RequestedPackageNames = Verse::AssetReflection::TakeRequestedCookPackages();
	int32 NumInPlugin = 0;
	FNameBuilder PackageNameBuilder;
	CookRules.Reserve(CookRules.Num() + RequestedPackageNames.Num());
	for (const FName PackageName : RequestedPackageNames)
	{
		CookRules.Add({ .PackageName = PackageName, .InstigatorName = "VerseAssetReflection", .CookRule = UE::Cook::EPackageCookRule::AddToCook });
		PackageNameBuilder.Reset();
		PackageName.AppendString(PackageNameBuilder);
		if (PackageNameBuilder.ToView().StartsWith(DLCMountPoint.ToView()))
		{
			++NumInPlugin;
		}
	}
	UE_LOGF(LogSolaris, Display, "Asset reflection asked the cook for %d packages, %d of them in plugin '%ls'.",
		RequestedPackageNames.Num(), NumInPlugin, *DLCNAME);

	// The Verse build creates the plugin's Verse packages inside FVerseBuildCookScope, so the cook does not see them as
	// startup packages; request them so they cook even when no cooked package imports them.
	const FStringView DLCNameView(DLCNAME);
	const TStringBuilder<Verse::Names::DefaultNameLength> ContentPackagePath = Verse::Names::GetUPackagePathForContent(DLCNameView);
	const TStringBuilder<Verse::Names::DefaultNameLength> AssetsPackagePath = Verse::Names::GetUPackagePathForAssets(DLCNameView);
	const FName VersePackageNames[] =
	{
		FName(ContentPackagePath.ToView()),
		FName(AssetsPackagePath.ToView()),
	};
	for (const FName VersePackageName : VersePackageNames)
	{
		if (FindObjectFast<UPackage>(nullptr, VersePackageName))
		{
			CookRules.Add({ .PackageName = VersePackageName, .InstigatorName = "VerseBuild", .CookRule = UE::Cook::EPackageCookRule::AddToCook });
		}
		else
		{
			UE_LOGF(LogSolaris, Display, "Verse package '%ls' for plugin '%ls' is not in memory; not adding it to the cook.",
				*VersePackageName.ToString(), *DLCNAME);
		}
	}
#endif // WITH_VERSE_COMPILER

	for (const FVersePluginContentInfo& MountedPlugin : VerseMountedPlugins)
	{
		TSharedRef<IPlugin> Plugin = MountedPlugin.Plugin;
		// If this plugin corresponds to a FAB asset
		if (Plugin->CanContainVerse())
		{
			continue;
		}
		if (!Plugin->CanContainContent())
		{
			continue;
		}
		if (!Plugin->GetDescriptor().bEnableVerseAssetReflection)
		{
			continue;
		}
		// that is not the plugin to be cooked
		if (Plugin->GetName() == DLCNAME)
		{
			continue;
		}
		const FName AssetPackageName{Verse::Names::GetUPackagePathForAssets(FStringView(Plugin->GetName()))};
		// do not cook the package corresponding to the asset manifest.  It is
		// cooked when the FAB asset plugin is cooked, but the Verse compiler
		// must still generate UPackages, UClasses, etc. when the FAB asset
		// plugin is used as a dependency such that linking succeeds.
		CookRules.Add({
			.PackageName = AssetPackageName,
			.InstigatorName = "Solaris",
			.CookRule = UE::Cook::EPackageCookRule::NeverCook
		});
	}
}
#endif

FSolarisModule::FVersePluginContentInfo* FSolarisModule::FindMountedPlugin(const TSharedRef<IPlugin>& Plugin)
{
	return VerseMountedPlugins.FindByPredicate([&Plugin](const FVersePluginContentInfo& V)
	{
		return V.Plugin == Plugin;
	});
}

#if WITH_VERSE_COMPILER
TSharedPtr<FSolBuildResults> FSolarisModule::RequestVerseBuild()
{
	if (OnRequestVerseBuild().IsBound())
	{
		return OnRequestVerseBuild().Execute();
	}
	else
	{
		return nullptr;
	}
}
#endif  // WITH_VERSE_COMPILER

bool FSolarisModule::HasStaleContentBindings() const
{
#if WITH_VERSE_COMPILER
	// The binding state is not transactional, and reading it changes nothing.
	bool bHasStaleBindings = false;
	UE_AUTORTFM_OPEN{ bHasStaleBindings = Verse::ScriptReflection::HasStaleBindings(); };
	return bHasStaleBindings;
#else
	return false;
#endif
}

bool FSolarisModule::IsVerseBuildCurrentlyDeferred() const
{
	return !DeferredPluginsToHandle.IsEmpty();
}

void FSolarisModule::SetShouldScheduleBuild(const bool InbShouldScheduleBuild)
{
	bShouldScheduleBuild = InbShouldScheduleBuild;
}

void FSolarisModule::TryHandlingDeferredPlugins(const TSharedPtr<IPlugin>& MaybePlugin, TFunction<void(const TSharedRef<FSolBuildResults>&)> CallbackToExecuteAfterBuild)
{
	/*
	  We execute the deferred callbacks in batches, in the following order:

	  - First, we gather all the cooked data assets and add their UPackages to `CookedVersePackagesForHotReload`.
	    This is used later for hot reload.

	  - Second, we iterate the cooked data for packages to determine if they have cooked Verse digests/classes, which
		indicate that they contain the cooked Verse bytecode. This allows us to set the package flag indicating so
		appropriately, which is important for the compiler to recognize how to treat them during compilation.  As part
		of this, we add plugins that need to be cached to the compiled package registry before any builds. This is
		because during later Verse builds, we need those enabled mounted plugins to be in the cache in order to add
		package redirects to.

	  - Finally, we consolidate building each Verse plugin incrementally as one build request. Today, that just means
		firing off one incremental build alone since "building for a plugin being requested" just means firing off a
		Verse incremental build that encompasses all the packages. The "incremental" nature of the build is handled when
		the packages are compiled and saved into the global package cache.  If we switch how incremental Verse
		compilation works, then this will need to be updated.
	 */

	// Add the post-Verse-build callback to be executed, either immediately if the build does not get deferred, or for
	// later on, when this function is run again.
	if (CallbackToExecuteAfterBuild)
	{
		DeferredPostBuildCallbacksToExecute.Add(MoveTemp(CallbackToExecuteAfterBuild));
	}

	if (!bAllModuleLoadingPhasesComplete)
	{
		if (MaybePlugin.IsValid())
		{
			UE_LOGF(LogSolaris, Log, "Cannot process deferred plugin: %ls yet, since not all modules have finished their loading phases!", *MaybePlugin->GetName());
		}
		else
		{
			UE_LOGF(LogSolaris, Log, "Cannot process deferred plugins yet, since not all modules have finished their loading phases!");
		}
		return;
	}
	else if (FSolarisVerseBuildGate::IsHeld())
	{
		// Performance workaround for SOL-7834
		// A batched plugin load is in progress; defer so its plugins coalesce into one build (for builtin loads or content pushes). The holder completes before anything consumes the types.
		if (MaybePlugin.IsValid())
		{
			UE_LOGF(LogSolaris, Log, "Cannot process deferred plugin: %ls yet since a batched plugin load is in progress.", *MaybePlugin->GetName());
		}
		else
		{
			UE_LOGF(LogSolaris, Log, "Cannot process deferred plugins yet since a batched plugin load is in progress.");
		}
		return;
	}

	// In the content worker, wait to build until the cook target plugin has been registered.
	// It should be correct to remove this check, but slower due to performing more incremental builds.
	// It will be necessary to replace this check with something more general to support multi-project cooks.
	if (MaybePlugin)
	{
		const TCHAR* CommandLineValue = FCommandLine::Get();
		FString DLCName;
		if (FParse::Value(CommandLineValue, TEXT("DLCNAME="), DLCName) && MaybePlugin->GetName() != DLCName)
		{
			return;
		}
	}

#if WITH_VERSE_COMPILER
	if (bShouldGatherCookedVersePackagesForHotReload)
	{
		SolRuntime->GatherCookedVersePackagesForHotReload();
		bShouldGatherCookedVersePackagesForHotReload = false;
	}
#endif	  // WITH_VERSE_COMPILER

	// When framework plugins are compiled from source, they must use UploadedAtFNVersion = Latest.
	// User plugins, and the framework digests they depend on, must instead use the plugin's compatibility version.
	if (Verse::CVarForceCompileFramework.GetValueOnAnyThread())
	{
		IVerseNativeModule& VerseNative = IVerseNativeModule::Get();

		TArray<TSharedRef<IPlugin>> APIPlugins;
		for (auto It = DeferredPluginsToHandle.CreateIterator(); It; ++It)
		{
			if ((*It)->GetDescriptor().VerseScope == uLang::Cases<EVerseScope::PublicAPI, EVerseScope::InternalAPI> ||
				VerseNative.DoesPluginContainVniPackages(FName((*It)->GetName())))
			{
				APIPlugins.Add(MoveTemp(*It));
				It.RemoveCurrent();
			}
		}

		if (APIPlugins.Num() != 0)
		{
			InvalidateCachedAllVersePackages();
			for (const TSharedRef<IPlugin>& CurrentPlugin : APIPlugins)
			{
				FindOrAddMountedPlugin(CurrentPlugin);
			}

#if WITH_VERSE_COMPILER
			TGuardValue<int32> GuardUploadedAtFNVersion = ISolarisModule::GuardUploadedAtFNVersionForFrameworkCompile();
			RequestVerseBuild();
#endif
		}
	}

	bool bAllPluginsAreCooked = true;
	if (DeferredPluginsToHandle.Num() != 0)
	{
		InvalidateCachedAllVersePackages();
		for (const TSharedRef<IPlugin>& CurrentPlugin : DeferredPluginsToHandle)
		{
			bAllPluginsAreCooked &= FindCookedVerseContent(CurrentPlugin);
		}
		UpdateTotalPackageSizeCsvStats(DeferredPluginsToHandle, /*bMounted*/ true);
		DeferredPluginsToHandle.Empty();
	}

	// With the UObject binding on, the project's Content folder is looked at once, with the first plugins: it is mounted
	// from the start and never unmounts.
	if (!bProjectContentChecked && UE::Private::GIsVerseUObjectBindingActive && FApp::HasProjectName())
	{
		bProjectContentChecked = true;
		InvalidateCachedAllVersePackages();
		bProjectContentHasCookedVerse = FindCookedVerseContent(FStringView(ProjectContentMountPointName));
	}
#if WITH_VERSE_COMPILER
	if (bShouldScheduleBuild)
	{
		bShouldScheduleBuild = false;

		if (WITH_EDITORONLY_DATA || (Verse::CVarForceCompileFramework.GetValueOnAnyThread() && !bAllPluginsAreCooked))
		{
			TSharedPtr<FSolBuildResults> BuildResults = RequestVerseBuild();
			const TSharedRef<FSolBuildResults> BuildResultsRef = BuildResults.ToSharedRef();
			// NOTE: (yiliang.siew) In case the callback in question happens to trigger any code (e.g. a plugin load)
			// cause us to re-enter this function, we don't want to re-execute the callback.
			TArray<TFunction<void(const TSharedRef<FSolBuildResults>&)>> TmpDeferredPostBuildCallbacksToExecute(MoveTemp(DeferredPostBuildCallbacksToExecute));
			for (const TFunction<void(const TSharedRef<FSolBuildResults>&)>& Callback : TmpDeferredPostBuildCallbacksToExecute)
			{
				Callback(BuildResultsRef);
			}
		}
	}
#endif	  // WITH_VERSE_COMPILER
}

FSolarisModule::FVersePluginContentInfo* FSolarisModule::FindOrAddMountedPlugin(const TSharedRef<IPlugin>& Plugin)
{
	// Get or create a PluginContentInfo from the VerseMountedPlugins list.

	FVersePluginContentInfo* PluginContentInfo = FindMountedPlugin(Plugin);

	if (!PluginContentInfo)
	{
		FString PublishedContentDirectory = FVersePackagePaths::GetPublishedContentDir(GetPluginPublishedVerseFilesDir(Plugin));
		if (FPaths::IsRelative(PublishedContentDirectory))
		{
			PublishedContentDirectory = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir(), PublishedContentDirectory);
		}

		FString PublishedAssetsDirectory = FVersePackagePaths::GetPublishedAssetsDir(GetPluginPublishedVerseFilesDir(Plugin));
		if (FPaths::IsRelative(PublishedAssetsDirectory))
		{
			PublishedAssetsDirectory = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir(), PublishedAssetsDirectory);
		}

		VerseMountedPlugins.Emplace(
			Plugin,
			::MoveTemp(PublishedContentDirectory),
			::MoveTemp(PublishedAssetsDirectory),
			/*bHasCookedVerseContent*/ false);

		PluginContentInfo = &VerseMountedPlugins.Last();
	}

	return PluginContentInfo;
}

bool FSolarisModule::FindCookedVerseContent(const TSharedRef<IPlugin>& Plugin)
{
	FVersePluginContentInfo* PluginContentInfo = FindOrAddMountedPlugin(Plugin);
	PluginContentInfo->bHasCookedVerseContent = FindCookedVerseContent(FStringView(Plugin->GetName()));
	return PluginContentInfo->bHasCookedVerseContent;
}

bool FSolarisModule::FindCookedVerseContent(FStringView MountPointName)
{
	const FString MountPointNameString(MountPointName);

	// Scan for cooked content or asset classes. Cooked VNI classes are processed separately.

	TStringBuilder<Verse::Names::DefaultNameLength> PackageName = Verse::Names::GetUPackagePathForContent(MountPointName);
	TStringBuilder<Verse::Names::DefaultNameLength> AssetPackageName = Verse::Names::GetUPackagePathForAssets(MountPointName);

	TArray<FString, TFixedAllocator<2>> PackageNames;
	PackageNames.Add(FString(PackageName));
	PackageNames.Add(FString(AssetPackageName));

	bool bHasCookedVerseContent = false;
	TArray<FString, TFixedAllocator<2>> CookedPackageNames;
	for (const FString& Package : PackageNames)
	{
		if (FPackageName::DoesPackageExist(Package))
		{
			bHasCookedVerseContent = true;
			CookedPackageNames.Add(Package);
		}
	}

	// User projects are always considered to have Verse content whether or not they have .verse files.
	// This lets us generate an asset manifest for projects with assets but no Verse code (yet).
	//
	// Ensure this possibly-empty package is registered.
	//
	// TODO(SOL-7873): Enable asset reflection without this extra empty package.
	if (bHasCookedVerseContent)
	{
		TStringBuilder<Verse::Names::DefaultNameLength> VersePackageName = Verse::Names::GetVersePackageNameForContent(MountPointName);
		SolRuntime->AddEmptyPackage(FName(VersePackageName));
	}

	// Save the cooked classes to the package registry so they will be available for future builds.
	// TODO: Load these packages asynchronously.

	if (!GIsEditor)
	{
		bool bPopulate = false;
		if (Verse::CVarPopulateCompiledPackageRegistry.GetValueOnAnyThread())
		{
			bPopulate = true;
		}
		else
		{
			FString PluginsString = Verse::CVarPopulateCompiledPackageRegistryPlugins.GetValueOnAnyThread();
			TArray<FString> PluginsArray;
			PluginsString.ParseIntoArray(PluginsArray, TEXT(","));
			bPopulate = PluginsArray.Contains(MountPointNameString);
		}

		if (bPopulate)
		{
			UE_LOGF(LogSolaris, Display, "Populating compiled package registry for %ls", *MountPointNameString);
		}
		else
		{
			UE_LOGF(LogSolaris, Display, "Population of compiled package registry skipped for %ls", *MountPointNameString);
			return bHasCookedVerseContent;
		}
	}
	for (const FString& CookedPackageName : CookedPackageNames)
	{
		UPackage* Package = FindPackage(nullptr, *CookedPackageName);
		if (Package)
		{
			Package->FullyLoad();
		}
		else
		{
			Package = LoadPackage(nullptr, *CookedPackageName, LOAD_None);
		}
		if (Package)
		{
			SolRuntime->AddCompiledUPackage(Package);
		}
	}

	return bHasCookedVerseContent;
}

void FSolarisModule::RemoveMountedPlugin(const TSharedRef<IPlugin>& Plugin)
{
	int32 FoundIndex = VerseMountedPlugins.IndexOfByPredicate([Find = Plugin](const FVersePluginContentInfo& V) {return V.Plugin == Find; });

	if (ensure(FoundIndex != INDEX_NONE))
	{
		VerseMountedPlugins.RemoveAt(FoundIndex);
		UpdateTotalPackageSizeCsvStats(MakeArrayView(&Plugin, 1), /*bMounted*/ false);
	}
}

void FSolarisModule::UpdateTotalPackageSizeCsvStats(TConstArrayView<TSharedRef<IPlugin>> ChangedPlugins, bool bMounted) const
{
#if CSV_PROFILER_STATS
	auto GetUncompressedPackageSize = [](FStringView PackageName) -> uint64
	{
		TIoStatusOr<uint64> ChunkSize = FIoDispatcher::Get().GetSizeForChunk(CreatePackageDataChunkId(FPackageId::FromName(FName(PackageName))));
		return ChunkSize.IsOk() ? ChunkSize.ValueOrDie() : 0;
	};

	uint64 TotalContentPackageBytes = 0;
	uint64 TotalAssetsPackageBytes = 0;
	for (const FVersePluginContentInfo& MountedPlugin : VerseMountedPlugins)
	{
		const FStringView MountPointName(MountedPlugin.Plugin->GetName());
		TotalContentPackageBytes += GetUncompressedPackageSize(Verse::Names::GetUPackagePathForContent(MountPointName));
		TotalAssetsPackageBytes += GetUncompressedPackageSize(Verse::Names::GetUPackagePathForAssets(MountPointName));
	}
	static TCsvPersistentCustomStat<float>* TotalContentPackageMBStat = FCsvProfiler::Get()->GetOrCreatePersistentCustomStatFloat("TotalContentPackageMB", CSV_CATEGORY_INDEX(Verse));
	static TCsvPersistentCustomStat<float>* TotalAssetsPackageMBStat = FCsvProfiler::Get()->GetOrCreatePersistentCustomStatFloat("TotalAssetsPackageMB", CSV_CATEGORY_INDEX(Verse));
	const float TotalContentPackageMB = float(TotalContentPackageBytes) / (1024.0f * 1024.0f);
	const float TotalAssetsPackageMB = float(TotalAssetsPackageBytes) / (1024.0f * 1024.0f);
	TotalContentPackageMBStat->Set(TotalContentPackageMB);
	TotalAssetsPackageMBStat->Set(TotalAssetsPackageMB);

	const float TotalVersePackageMB = TotalContentPackageMB + TotalAssetsPackageMB;
	// Fixed-width columns keep consecutive lines aligned; 51 is the length of a GUID mount point's `_Verse/Assets` package name
	// and the friendly name after it says which module the GUID is.
	auto LogChangedPackageSize = [&GetUncompressedPackageSize, bMounted, TotalVersePackageMB](const IPlugin& Plugin, const TCHAR* PackageName, const TCHAR* Category, float CategoryTotalMB)
	{
		const float PackageMB = float(GetUncompressedPackageSize(PackageName)) / (1024.0f * 1024.0f);
		// Skips packages that would print as 0.00MB
		if (PackageMB >= 0.005f)
		{
			UE_LOGF(LogSolaris, Log, "[%6.2fMB] [%ls total %6.2fMB] [Verse total %6.2fMB] %ls %-51ls %ls",
				PackageMB, Category, CategoryTotalMB, TotalVersePackageMB,
				bMounted ? TEXT("mounted  ") : TEXT("unmounted"), PackageName, *Plugin.GetFriendlyName());
		}
	};
	for (const TSharedRef<IPlugin>& Plugin : ChangedPlugins)
	{
		const FStringView MountPointName(Plugin->GetName());
		TStringBuilder<Verse::Names::DefaultNameLength> ContentPackageName = Verse::Names::GetUPackagePathForContent(MountPointName);
		TStringBuilder<Verse::Names::DefaultNameLength> AssetsPackageName = Verse::Names::GetUPackagePathForAssets(MountPointName);
		LogChangedPackageSize(*Plugin, *ContentPackageName, TEXT("Content"), TotalContentPackageMB);
		LogChangedPackageSize(*Plugin, *AssetsPackageName, TEXT("Assets "), TotalAssetsPackageMB);
	}
#endif
}

void FSolarisModule::OnNewPluginMounted(IPlugin& Plugin)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("FSolarisModule::OnNewPluginMounted");
#if WITH_ENGINE
	// Game Feature Plugins get this callback twice: once when mounted, and again when registered.
	// A pre-registration GFP is not ready to be built because the Asset Registry may not have finished scanning its content.
	if (MountingGameFeaturePlugins.Contains(Plugin.GetName()))
	{
		return;
	}
#endif

	// TODO: (yiliang.siew) We should just make it so that making a plugin that cannot contain Verse content but still
	// has asset reflection enabled is a UBT error, otherwise there is really no point of this flag.
	if (Plugin.CanContainVerse())
	{
        // Broadcast before possible compilation to allow any listeners to
        // update state upon which compilation is dependent.  In particular,
        // `FSolarisLoadCompilerModule`'s `bDLCMounted` flag affects
        // compilation behavior.
		OnVersePluginMountedEvent.Broadcast(Plugin);

		const TSharedRef<IPlugin>& SharedPlugin = Plugin.AsShared();

		// See the comment at the beginning of `TryHandlingDeferredPlugins` for details on what's happening here.
		DeferPluginToHandleWhenGatheringCompletes(SharedPlugin);
	}
}

void FSolarisModule::OnPluginUnmounted(IPlugin& Plugin)
{
	// NOTE: (yiliang.siew) If a plugin is unmounted before we have had a chance to process it from a previously-deferred enqueue operation,
	// we don't want to process that plugin later on, so remove it as well from the queue right away.
	if (const uint32 Index = DeferredPluginsToHandle.IndexOfByPredicate([Find = &Plugin](const TSharedRef<IPlugin>& V) { return &V.Get() == Find; }); Index != INDEX_NONE)
	{
		DeferredPluginsToHandle.RemoveAt(Index);
	}
	if (VerseMountedPlugins.IndexOfByPredicate([Find = &Plugin](const FVersePluginContentInfo& V) {return &V.Plugin.Get() == Find; }) != INDEX_NONE)
	{
		GetPersistence()->OnPersistentMapsReleased().Broadcast();
		InvalidateCachedAllVersePackages();
		OnVersePluginDismountedEvent.Broadcast(Plugin);
		RemoveMountedPlugin(Plugin.AsShared());
	}
}

void FSolarisModule::ResetPersistence()
{
	Persistence->OnPersistentMapsReleased().Broadcast();
}

void FSolarisModule::InvalidateCachedAllVersePackages() const
{
	CachedAllVersePackages.Reset();
}

TArray<FVersePackageDesc> FSolarisModule::GatherAllVersePackages(const FVerseProjectContainer& InPackagesToRecompile) const
{
	using namespace ::Verse::Names;

	IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
	const double StartTime = FPlatformTime::Seconds();

	TArray<FVersePackageDesc> Packages = GatherAllVniPackages();

	struct FMountPointRecord
	{
		FString VersePath;
		FString PublicName; // What Verse authors see where the package name is shown, when it is not the name itself
		FString VerseDirectory;
		FString PublishedContentDirectory;
		FString PublishedAssetsDirectory;
		TSet<uLang::CUTF8String> PublishedAssetsDependencyPackages;
		TSet<uLang::CUTF8String> DependencyPackages; // Transitive closure of dependencies
		TSet<TSharedRef<IPlugin>> PluginDependencies; // Plugins that this mount point is dependent on
		TOptional<uint32> VerseVersion;
		EVerseScope::Type VerseScope = EVerseScope::PublicUser;
		// TODO: (yiliang.siew) Have these be bitflags instead since there's going to be potentially hundreds of mount point records.
		bool bPublished = false;
		bool bHasVerseContent = false;
		bool bIsExperimentalVersion;
		bool bEnableVerseAssetReflection = false;
		bool bIsLoaded = false; // If this mount point is loaded (i.e. active)
		bool bIsDependencyOfLoaded = false; // If this mount point is, directly or indirectly, a dependency of a loaded mount point
		bool bClosureComputed = false;
		bool bEnableSceneGraph = false;
		bool bEnableSceneGraphAnimation = false;
		bool bEnableSkeletalMeshAsComponent = false;
		bool bEnableAssetRedirectorReflection = false;
		EVerseAssetAccessSpecifier::Type DefaultAssetAccessSpecifier = EVerseAssetAccessSpecifier::Private;
		uLang::TArray<uLang::CUTF8String> AdditionalScopedAccessPaths;
		bool bDefsInClassesInAssetManifests = true;
		bool bHasCookedVerseContent = false;
		uLang::TArray<uLang::CUTF8String> VerseRootModuleScopes;
	};
	TMap<FString, FMountPointRecord> MountPointRecords;
	MountPointRecords.Reserve(VerseMountedPlugins.Num() + 1);

	struct FApiMountPoint
	{
		FString Name;
		EVerseScope::Type VerseScope;
	};
	TArray<FApiMountPoint> ApiMountPoints;
	ApiMountPoints.Reserve(VerseMountedPlugins.Num() + 1);

	// Keep track of all packages with InternalAPI VerseScope for efficient lookup
	TSet<uLang::CUTF8String> InternalAPIPackageNames;
	InternalAPIPackageNames.Reserve(VerseMountedPlugins.Num() + 1);
	for (const FVersePackageDesc& PackageDesc : Packages)
	{
		if (PackageDesc._Settings._VerseScope == EVerseScope::InternalAPI)
		{
			InternalAPIPackageNames.Add(PackageDesc._Name);
		}
	}

	// Determine if we are cooking a specific plugin
	bool bHasDLCOrFastCook = false;
	FString DLCOrFastCookPluginName;
	if (FParse::Value(FCommandLine::Get(), TEXT("DLCNAME="), DLCOrFastCookPluginName))
	{
		bHasDLCOrFastCook = true;
	}
	else if (FParse::Param(FCommandLine::Get(), TEXT("FastCook")))
	{
		FParse::Value(FCommandLine::Get(), TEXT("FastCookPlugin="), DLCOrFastCookPluginName);
		bHasDLCOrFastCook = true;
	}

	TSet<FString> GFPsToCook;
	Verse::ISolarisEngineHooks::Get().GetPluginsToCook(GFPsToCook);
	if (GFPsToCook.Num())
	{
		bHasDLCOrFastCook = true;
	}

	// Legacy CVar to set bEnableAssetRedirectorReflection globally.
	const bool bEnableAssetClassRedirectors = Verse::CVarEnableAssetClassRedirectors.GetValueOnAnyThread();

	IPluginManager& PluginManager = IPluginManager::Get();

	const USolarisGameSettings* Settings = GetDefault<USolarisGameSettings>();

	// Always treat user projects as having Verse content whether or not they have .verse files.
	// This lets us generate an asset manifest for projects with assets but no Verse code (yet).
	//
	// We can't just check for PublicUser alone, because otherwise-empty plugins that (reasonably!)
	// don't set a VerseScope, e.g. Solaris, default to PublicUser.
	//
	// TODO(SOL-7873): Enable asset reflection without this extra empty package.
	auto IsImplicitlyValidVerseDirectory = [](const FPluginDescriptor& Descriptor)
	{
		return Descriptor.VerseScope == uLang::Cases<EVerseScope::PublicUser, EVerseScope::InternalUser> && Descriptor.bEnableVerseAssetReflection;
	};
	auto NeedsVerseFilesQuery = [this, &IsImplicitlyValidVerseDirectory](const FVersePluginContentInfo& MountedPlugin)
	{
		return !PluginDenyList.Contains(MountedPlugin.Plugin->GetName())
			&& !MountedPlugin.bHasCookedVerseContent
			&& !IsImplicitlyValidVerseDirectory(MountedPlugin.Plugin->GetDescriptor());
	};
	// AssetRegistry.HasVerseFiles expects mounted paths without a trailing slash
	auto GetVerseFilesQueryPath = [](const IPlugin& Plugin)
	{
		FString MountedAssetPath = Plugin.GetMountedAssetPath();
		MountedAssetPath.RemoveFromEnd(TEXT("/"), ESearchCase::CaseSensitive);
		return MountedAssetPath;
	};

	// With the UObject binding on (verse.UObjectBinding), the project's Content folder is a Verse package too, found the
	// way a plugin's is: by the .verse files under it. UE spells the project's content root `Game`, so that is the package
	// name, as UBT names the Verse mount point of a project module (UHTExecution.GetVerseMountPointForModule). The
	// project's own name is the Verse path and the public name, which is what Verse authors see.
	const bool bHasProjectContent = UE::Private::GIsVerseUObjectBindingActive && FApp::HasProjectName();
	const FString ProjectContentAssetPath = FString::Printf(TEXT("/%s"), ProjectContentMountPointName);
	const bool bNeedsProjectVerseFilesQuery = bHasProjectContent && !bProjectContentHasCookedVerse;

	if (bShouldAssetRegistryScanPaths)
	{
		// Make sure the assets for all content packages have been completely scanned before we proceed.
		// ScanPathsSynchronous will not rescan directories that have already been scanned, but each call has a fixed
		// cost, so scan them all in a single call rather than one call per package.
		TArray<FString> PathsToScan;
		PathsToScan.Reserve(VerseMountedPlugins.Num() + 1);
		for (const FVersePluginContentInfo& MountedPlugin : VerseMountedPlugins)
		{
			if (NeedsVerseFilesQuery(MountedPlugin))
			{
				PathsToScan.Add(GetVerseFilesQueryPath(*MountedPlugin.Plugin));
			}
		}
		if (bNeedsProjectVerseFilesQuery)
		{
			PathsToScan.Add(ProjectContentAssetPath);
		}
		if (!PathsToScan.IsEmpty())
		{
			AssetRegistry.ScanPathsSynchronous(PathsToScan);
		}
	}

	// Then handle all plugin content
	for (const FVersePluginContentInfo& MountedPlugin : VerseMountedPlugins)
	{
		const TSharedRef<IPlugin> Plugin = MountedPlugin.Plugin;
		const FString& PluginName = Plugin->GetName();

		if (PluginDenyList.Contains(PluginName))
		{
			continue;
		}

		bool bIsLoaded = true;
		const FPluginDescriptor& Descriptor = Plugin->GetDescriptor();
		const bool bIsPluginWeAreCooking = PluginName.Equals(DLCOrFastCookPluginName, ESearchCase::IgnoreCase) || GFPsToCook.Contains(PluginName);
		if (Descriptor.bExplicitlyLoaded && (!bHasDLCOrFastCook || !bIsPluginWeAreCooking))
		{
			// We are cooking a DLC or fast cook plugin and this plugin is not the one we are cooking. If it is not already mounted then we can just ignore it
			bIsLoaded = FPackageName::MountPointExists(Plugin->GetMountedAssetPath());
		}

		bool bHasVerseContent = false;
		FString PackageVerseDirectory = Plugin->GetContentDir();

		if (MountedPlugin.bHasCookedVerseContent)
		{
			bHasVerseContent = true;
		}
		else
		{
			bool bIsValidVerseDirectory = IsImplicitlyValidVerseDirectory(Descriptor);
			if (!bIsValidVerseDirectory)
			{
				// Scanned above, since NeedsVerseFilesQuery is true for this plugin
				FString MountedAssetPath = GetVerseFilesQueryPath(*Plugin);

				// A plugin that allowlists assets has Verse content even with no .verse files of its own.
				bIsValidVerseDirectory = AssetRegistry.HasVerseFiles(FName(MountedAssetPath), true)
					|| (Descriptor.bCanContainContent && Descriptor.bEnableVerseAssetReflection && Settings->UsesReflectionAllowlist(PluginName));
			}

			if (bIsValidVerseDirectory)
			{
				bHasVerseContent = true;
			}
		}

		if (bHasVerseContent)
		{
			// NOTE: (YiLiangSiew) Force the directory to be an absolute path. This is because the `.vproject` file
			// with relative paths becomes a problem (i.e. relative to engine executable running? Or `.vproject` folder location?)
			// when running other things like VV later on.
			if (FPaths::IsRelative(PackageVerseDirectory))
			{
				PackageVerseDirectory = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir(), PackageVerseDirectory);
			}
		}
		else
		{
			PackageVerseDirectory.Empty();
		}

		// NOTE: (yiliang.siew) Account for if the package is explicitly specified as a package to be considered for inclusion.
		if (!bHasVerseContent && !Plugin->GetVersePath().IsEmpty())
		{
			// TODO: Could speed this linear search up by using a map of packages instead. But generally we expect this array to be small (1 package)
			// for the current use case of hot-reloading. This will change with multi-library projects.
			for (const FVersePackageContainer& InPackage: InPackagesToRecompile.Packages)
			{
				if (InPackage.Settings.VersePath == Plugin->GetVersePath())
				{
					bHasVerseContent = true;
					break;
				}
			}
		}

		bool bPublished = false;
		FString PublishedContentDirectory;
		FString PublishedAssetsDirectory;
		TSet<uLang::CUTF8String> PublishedAssetsDependencyPackages;
		if (Verse::CVarCreateCompatConstraintPackages.GetValueOnAnyThread() && bHasVerseContent && Descriptor.VerseScope == EVerseScope::PublicUser)
		{
			bPublished = true;
			PublishedContentDirectory = MountedPlugin.PublishedContentDirectory;
			PublishedAssetsDirectory = MountedPlugin.PublishedAssetsDirectory;
		}

		TSet<TSharedRef<IPlugin>> CurrentPluginDependencies;
		for (const FPluginReferenceDescriptor& CurrentDependencyDescriptor : Descriptor.Plugins)
		{
			// TODO: (yiliang.siew) Need to re-visit this.
			// Consider all plugins when searching for the dependency (not just enabled plugins), since if it's
			// disabled, presumably it's getting loaded at some other point, otherwise we would hit an error later on
			// during linking/assembly that might not get caught during semantic analysis.
			const TSharedPtr<IPlugin> CurrentDependency = PluginManager.FindPluginFromDescriptor(CurrentDependencyDescriptor);
			if (CurrentDependency)
			{
				CurrentPluginDependencies.Add(CurrentDependency.ToSharedRef());
			}
			else
			{
				UE_LOGF(LogSolaris, Log, "The plugin: %ls is not valid even though its descriptor is specified as a dependency of %ls; it will be skipped!", *CurrentDependencyDescriptor.Name, *Descriptor.FriendlyName);
			}
		}
		// Also find out if this plugin has any additional overridden dependencies and add them.
		if (MountedPlugin.AdditionalOverriddenDependencies.Num() > 0)
		{
			CurrentPluginDependencies.Reserve(MountedPlugin.AdditionalOverriddenDependencies.Num() + Descriptor.Plugins.Num());
			CurrentPluginDependencies.Append(MountedPlugin.AdditionalOverriddenDependencies);
		}
		else
		{
			CurrentPluginDependencies.Reserve(Descriptor.Plugins.Num());
		}

		// Find all VNI dependencies for this mount point
		TSet<uLang::CUTF8String> VniDependencyPackages;
		VniDependencyPackages.Reserve(Packages.Num());
		uLang::CUTF8String MountPointNameUTF8 = FULangConversionUtils::FStringToULangStr(PluginName);
		for (const FVersePackageDesc& VniPackage : Packages)
		{
			bool bAddThisDependency = bHasVerseContent && (Descriptor.VerseScope == EVerseScope::InternalUser || (Descriptor.VerseScope == EVerseScope::PublicUser && VniPackage._Settings._VerseScope == EVerseScope::PublicAPI));
			if (!bAddThisDependency)
			{
				// Is this VNI module nested under this mount point?
				uLang::CUTF8StringView PackageMountPointName, PackageCppModuleName;
				uLang::FilePathUtils::SplitPath(VniPackage._Name, PackageMountPointName, PackageCppModuleName);
				bAddThisDependency = (PackageMountPointName == MountPointNameUTF8);
				if (!bAddThisDependency)
				{
					FString PackageMountPointString = FULangConversionUtils::ULangStrToFString(PackageMountPointName);
					if (Verse::Names::IsEngineMountPoint(PackageMountPointString))
					{
						// Every plugin implicitly depends on Engine; only PublicUser is restricted from InternalAPI packages.
						bAddThisDependency = (Descriptor.VerseScope != EVerseScope::PublicUser)
							|| (VniPackage._Settings._VerseScope == EVerseScope::PublicAPI);
					}
					else if (TSharedPtr<IPlugin> PackagePlugin = PluginManager.FindPlugin(PackageMountPointString))
					{
						bAddThisDependency = CurrentPluginDependencies.Contains(PackagePlugin.ToSharedRef());
					}
				}
			}
			if (bAddThisDependency)
			{
				VniDependencyPackages.Add(VniPackage._Name);
				for (const uLang::CUTF8String& VniDependency : VniPackage._Settings._DependencyPackages)
				{
					if (!bHasVerseContent || Descriptor.VerseScope != EVerseScope::PublicUser || !InternalAPIPackageNames.Contains(VniDependency))
					{
						VniDependencyPackages.Add(VniDependency);
					}
				}
			}
			PublishedAssetsDependencyPackages.Add(VniPackage._Name);
			for (const uLang::CUTF8String& VniDependency : VniPackage._Settings._DependencyPackages)
			{
				PublishedAssetsDependencyPackages.Add(VniDependency);
			}
		}

		uLang::TArray<uLang::CUTF8String> AdditionalScopedAccessPaths;
		AdditionalScopedAccessPaths.Reserve(Descriptor.AdditionalVerseScopedAccessPaths.Num());
		for (const FString& ScopedAccessPath : Descriptor.AdditionalVerseScopedAccessPaths)
		{
			AdditionalScopedAccessPaths.Add(FULangConversionUtils::FStringToULangStr(ScopedAccessPath));
		}

		uLang::TArray<uLang::CUTF8String> VerseRootModuleScopes;
		VerseRootModuleScopes.Reserve(Descriptor.VerseRootModuleScopes.Num());
		Algo::Transform(Descriptor.VerseRootModuleScopes, VerseRootModuleScopes, [](const FString& VerseRootModuleScope)
		{
			return FULangConversionUtils::FStringToULangStr(VerseRootModuleScope);
		});

		// Add mount point to list
		MountPointRecords.Add(
			PluginName,
			{
				.VersePath = Descriptor.VersePath,
				.VerseDirectory = PackageVerseDirectory,
				.PublishedContentDirectory = PublishedContentDirectory,
				.PublishedAssetsDirectory = PublishedAssetsDirectory,
				.PublishedAssetsDependencyPackages = MoveTemp(PublishedAssetsDependencyPackages),
				.DependencyPackages = MoveTemp(VniDependencyPackages),
				.PluginDependencies = MoveTemp(CurrentPluginDependencies),
				.VerseVersion = Descriptor.VerseVersion,
				.VerseScope = Descriptor.VerseScope,
				.bPublished = bPublished,
				.bHasVerseContent = bHasVerseContent,
				.bIsExperimentalVersion = Descriptor.bIsExperimentalVersion,
				.bEnableVerseAssetReflection = Descriptor.bEnableVerseAssetReflection,
				.bIsLoaded = bIsLoaded,
				.bIsDependencyOfLoaded = false,
				.bClosureComputed = false,
				.bEnableSceneGraph = Descriptor.bEnableSceneGraph,
				.bEnableSceneGraphAnimation = Descriptor.bEnableSceneGraphAnimation,
				.bEnableSkeletalMeshAsComponent = Descriptor.bEnableSkeletalMeshAsComponent,
				.bEnableAssetRedirectorReflection = bEnableAssetClassRedirectors || Descriptor.bEnableVerseAssetRedirectorReflection,
				.DefaultAssetAccessSpecifier = Descriptor.DefaultVerseAssetAccessSpecifier,
				.AdditionalScopedAccessPaths = MoveTemp(AdditionalScopedAccessPaths),
				.bDefsInClassesInAssetManifests = Descriptor.bCanContainVerse,
				.bHasCookedVerseContent = MountedPlugin.bHasCookedVerseContent,
				.VerseRootModuleScopes = MoveTemp(VerseRootModuleScopes)
			});

		// Add to list of public API mount points if it is
		if ((Descriptor.VerseScope == EVerseScope::PublicAPI || Descriptor.VerseScope == EVerseScope::InternalAPI) && bHasVerseContent && bIsLoaded)
		{
			ApiMountPoints.Add({ .Name = PluginName, .VerseScope = Descriptor.VerseScope });
		}

		// Add to list of internal API packages if it is
		if (Descriptor.VerseScope == EVerseScope::InternalAPI)
		{
			InternalAPIPackageNames.Add(MountPointNameUTF8);
		}
	}

	// Then the project's Content folder; see ProjectContentAssetPath above.
	if (bHasProjectContent)
	{
		const FString ProjectName = FApp::GetProjectName();

		// Scanned above, since bNeedsProjectVerseFilesQuery was true for it
		const bool bHasVerseContent = bProjectContentHasCookedVerse || AssetRegistry.HasVerseFiles(FName(*ProjectContentAssetPath), true);
		FString PackageVerseDirectory;
		if (bHasVerseContent)
		{
			PackageVerseDirectory = FPaths::ConvertRelativePathToFull(FPaths::ProjectContentDir());
			PackageVerseDirectory.RemoveFromEnd(TEXT("/"), ESearchCase::CaseSensitive);
		}

		// The project may use anything it has enabled: every mounted Verse plugin is a dependency, and as an InternalUser
		// package so is every VNI package, which is the rule the plugin loop applies to that scope.
		TSet<TSharedRef<IPlugin>> ProjectPluginDependencies;
		ProjectPluginDependencies.Reserve(VerseMountedPlugins.Num());
		for (const FVersePluginContentInfo& MountedPlugin : VerseMountedPlugins)
		{
			if (!PluginDenyList.Contains(MountedPlugin.Plugin->GetName()))
			{
				ProjectPluginDependencies.Add(MountedPlugin.Plugin);
			}
		}
		TSet<uLang::CUTF8String> VniDependencyPackages;
		if (bHasVerseContent)
		{
			VniDependencyPackages.Reserve(Packages.Num());
			for (const FVersePackageDesc& VniPackage : Packages)
			{
				VniDependencyPackages.Add(VniPackage._Name);
				for (const uLang::CUTF8String& VniDependency : VniPackage._Settings._DependencyPackages)
				{
					VniDependencyPackages.Add(VniDependency);
				}
			}
		}

		MountPointRecords.Add(
			FString(ProjectContentMountPointName),
			{
				.VersePath = FString::Printf(TEXT("/%s"), *ProjectName),
				.PublicName = ProjectName,
				.VerseDirectory = PackageVerseDirectory,
				.DependencyPackages = MoveTemp(VniDependencyPackages),
				.PluginDependencies = MoveTemp(ProjectPluginDependencies),
				.VerseScope = EVerseScope::InternalUser,
				.bHasVerseContent = bHasVerseContent,
				.bIsExperimentalVersion = false,
				.bIsLoaded = true,
				.bDefsInClassesInAssetManifests = true,
				.bHasCookedVerseContent = bProjectContentHasCookedVerse
			});
	}

	// Recursively compute the transitive closure of the dependencies of a given mount point
	auto ComputeAllDependenciesForMountPointFn = [&MountPointRecords, &ApiMountPoints, &InternalAPIPackageNames](FMountPointRecord& MountPoint, auto&& ComputeAllDependenciesForMountPointFn2) -> TSet<uLang::CUTF8String>
	{
		if (!MountPoint.bClosureComputed)
		{
			MountPoint.bClosureComputed = true;

			auto AddDependency = [&MountPoint, &MountPointRecords, &InternalAPIPackageNames, &ComputeAllDependenciesForMountPointFn2](const FString& DependencyMountPointName)
			{
				FMountPointRecord* DependencyMountPoint = MountPointRecords.Find(DependencyMountPointName);
				if (DependencyMountPoint)
				{
					DependencyMountPoint->bIsDependencyOfLoaded |= (MountPoint.bIsLoaded || MountPoint.bIsDependencyOfLoaded);
					if (!DependencyMountPoint->VersePath.IsEmpty() && (DependencyMountPoint->bHasVerseContent || DependencyMountPoint->bEnableVerseAssetReflection))
					{
						const uLang::CUTF8String DependencyMountPointNameUTF8 = FULangConversionUtils::FStringToULangStr(DependencyMountPointName);
						if (MountPoint.VerseScope != EVerseScope::PublicUser || !InternalAPIPackageNames.Contains(DependencyMountPointNameUTF8))
						{
							MountPoint.DependencyPackages.Add(DependencyMountPointNameUTF8);
						}
					}
					TSet<uLang::CUTF8String> AllDependencies = ComputeAllDependenciesForMountPointFn2(*DependencyMountPoint, ComputeAllDependenciesForMountPointFn2);
					if (MountPoint.VerseScope == EVerseScope::PublicUser)
					{
						for (const uLang::CUTF8String& Dependency : AllDependencies)
						{
							if (!InternalAPIPackageNames.Contains(Dependency))
							{
								MountPoint.DependencyPackages.Add(Dependency);
							}
						}
					}
					else
					{
						MountPoint.DependencyPackages.Append(MoveTemp(AllDependencies));
					}
				}
			};

			// Add recursive dependencies for each PluginDependency
			for (const TSharedRef<IPlugin>& PluginDependency : MountPoint.PluginDependencies)
			{
				AddDependency(PluginDependency->GetName());
			}

			// Add recursive dependencies for each API plugin if requested
			if (MountPoint.bHasVerseContent
				&& (MountPoint.VerseScope == EVerseScope::PublicUser || MountPoint.VerseScope == EVerseScope::InternalUser))
			{
				for (const FApiMountPoint& ApiMountPoint : ApiMountPoints)
				{
					if (MountPoint.VerseScope == EVerseScope::InternalUser
						|| (MountPoint.VerseScope == EVerseScope::PublicUser && ApiMountPoint.VerseScope == EVerseScope::PublicAPI))
					{
						AddDependency(ApiMountPoint.Name);
					}
				}
			}
		}

		return MountPoint.DependencyPackages;
	};

	// Compute transitive closure of dependencies of each mount point
	Packages.Reserve(Packages.Num() + MountPointRecords.Num());
	for (TTuple<FString, FMountPointRecord>& MountPointRecord : MountPointRecords)
	{
		if (MountPointRecord.Value.VersePath.IsEmpty())
		{
			continue;
		}
		if (!MountPointRecord.Value.bHasVerseContent)
		{
			continue;
		}
		if (!MountPointRecord.Value.bIsLoaded && !MountPointRecord.Value.bIsDependencyOfLoaded)
		{
			continue;
		}

		// `DependencyPackages` is initially just the set of VNI packages
		// that may be depended upon.
		uLang::TArray<uLang::CUTF8String> VniDependencyPackages;
		for (const uLang::CUTF8String& DependencyPackage : MountPointRecord.Value.DependencyPackages)
		{
			VniDependencyPackages.Add(DependencyPackage);
		}
		// Convert set of dependencies to array
		TSet<uLang::CUTF8String> DependencyPackagesSet = ComputeAllDependenciesForMountPointFn(MountPointRecord.Value, ComputeAllDependenciesForMountPointFn);
		uLang::TArray<uLang::CUTF8String> DependencyPackages;
		DependencyPackages.Reserve(DependencyPackagesSet.Num());
		for (const uLang::CUTF8String& DependencyPackage : DependencyPackagesSet)
		{
			DependencyPackages.Add(DependencyPackage);
		}

		uLang::TOptional<uint32_t> PackageVerseVersion = MountPointRecord.Value.VerseVersion.IsSet()
			? uLang::TOptional<uint32_t>{MountPointRecord.Value.VerseVersion.GetValue()}
			: uLang::TOptional<uint32_t>{};

		Packages.Add({
			._Name = FULangConversionUtils::FStringToULangStr(MountPointRecord.Key),
			._PublicName = FULangConversionUtils::FStringToULangStr(MountPointRecord.Value.PublicName),
			._DirPath = FULangConversionUtils::FStringToULangStr(MountPointRecord.Value.VerseDirectory),
			._Settings = {
				._VersePath = FULangConversionUtils::FStringToULangStr(MountPointRecord.Value.VersePath),
				._VerseScope = MountPointRecord.Value.VerseScope,
				// A package that has cooked Verse bytecode + digest is treated as an external package by default.
				// The exception here is the implicit `Assets` package created for asset reflection, which will
				// have a generated asset manifest (which is put into the package as a Verse source snippet), but still
				// also have cooked Verse content and an asset digest that's generated from the asset manifest.
				._VersePackageRole = MountPointRecord.Value.bHasCookedVerseContent ? EVersePackageRole::External : EVersePackageRole::Source,
				._VerseVersion = PackageVerseVersion,
				._UploadedAtFNVersion = {},
				._DependencyPackages = DependencyPackages,
				._VniDestDir = {},
				._bAllowExperimental = IsExperimentalAllowed(MountPointRecord.Value.bIsExperimentalVersion, MountPointRecord.Value.VerseScope),
				._bEnableSceneGraph = MountPointRecord.Value.bEnableSceneGraph,
				._bEnableSceneGraphAnimation = MountPointRecord.Value.bEnableSceneGraphAnimation,
				._bEnableSkeletalMeshAsComponent = MountPointRecord.Value.bEnableSkeletalMeshAsComponent,
				._bEnableAssetRedirectorReflection = MountPointRecord.Value.bEnableAssetRedirectorReflection,
				._DefaultAssetAccessSpecifier = MountPointRecord.Value.DefaultAssetAccessSpecifier,
				._AdditionalScopedAccessPaths = MountPointRecord.Value.AdditionalScopedAccessPaths,
				._bDefsInClassesInAssetManifests = MountPointRecord.Value.bDefsInClassesInAssetManifests,
				._VerseRootModuleScopes = MountPointRecord.Value.VerseRootModuleScopes
			},
			._PackageType = EVersePackageType::Content,
			._bEnableVerseAssetReflection = MountPointRecord.Value.bEnableVerseAssetReflection
			});

		if (MountPointRecord.Value.bPublished)
		{
			FString PublishedPackageName(GetVersePackageNameForPublishedContent(FStringView(MountPointRecord.Key)));
			FString PublishedAssetsPackageName(GetVersePackageNameForAssets(FStringView(PublishedPackageName)));

			// Initialize the published content package with the available
			// VNI dependencies.  Additional dependencies for both the
			// content-related package and assets-related package are added
			// when the published plugin's `public/api.json` is processed.
			uLang::TArray<uLang::CUTF8String> PublishedPackageDependencies = VniDependencyPackages;
			PublishedPackageDependencies.Add(FULangConversionUtils::FStringToULangStr(PublishedAssetsPackageName));

			// Add compat constraint for published content.
			Packages.Add({
				._Name = FULangConversionUtils::FStringToULangStr(PublishedPackageName),
				._DirPath = FULangConversionUtils::FStringToULangStr(*MountPointRecord.Value.PublishedContentDirectory),
				._Settings = {
					._VersePath = FULangConversionUtils::FStringToULangStr(MountPointRecord.Value.VersePath),
					._VerseScope = MountPointRecord.Value.VerseScope,
					._VersePackageRole = EVersePackageRole::PersistenceCompatConstraint,
					._VerseVersion = PackageVerseVersion,
					._UploadedAtFNVersion = {},
					._DependencyPackages = PublishedPackageDependencies,
					._VniDestDir = {},
					._bAllowExperimental = IsExperimentalAllowed(false, MountPointRecord.Value.VerseScope), // Initially just `VniDependencyPackages` and `PublishedAssetsPackageName`.
					._bEnableSceneGraph = MountPointRecord.Value.bEnableSceneGraph,
					._bEnableSceneGraphAnimation = MountPointRecord.Value.bEnableSceneGraphAnimation,
					._bEnableSkeletalMeshAsComponent = MountPointRecord.Value.bEnableSkeletalMeshAsComponent,
					._bEnableAssetRedirectorReflection = MountPointRecord.Value.bEnableAssetRedirectorReflection,
					._DefaultAssetAccessSpecifier = MountPointRecord.Value.DefaultAssetAccessSpecifier,
					._AdditionalScopedAccessPaths = MountPointRecord.Value.AdditionalScopedAccessPaths,
					._bDefsInClassesInAssetManifests = true,
					._VerseRootModuleScopes = MountPointRecord.Value.VerseRootModuleScopes
				},
				._PackageType = EVersePackageType::PublishedContent,
				._bEnableVerseAssetReflection = false
				});

			uLang::TArray<uLang::CUTF8String> PublishedAssetsDependencyPackages;
			for (const uLang::CUTF8String& DependencyPackage : MountPointRecord.Value.PublishedAssetsDependencyPackages)
			{
				PublishedAssetsDependencyPackages.Add(DependencyPackage);
			}

			// Add compat constraint for asset manifest digest.  This must
			// be a separate package because it requires `InternalUser`
			// Verse scope and `_bTreatModulesAsImplicit`.
			Packages.Add({
				._Name = FULangConversionUtils::FStringToULangStr(PublishedAssetsPackageName),
				._DirPath = FULangConversionUtils::FStringToULangStr(*MountPointRecord.Value.PublishedAssetsDirectory),
				._Settings = {
					._VersePath = FULangConversionUtils::FStringToULangStr(MountPointRecord.Value.VersePath),
					._VerseScope = EVerseScope::InternalUser,
					._VersePackageRole = EVersePackageRole::PersistenceCompatConstraint,
					._VerseVersion = PackageVerseVersion,
					._UploadedAtFNVersion = {},
					._bTreatModulesAsImplicit = true,
					._DependencyPackages = PublishedAssetsDependencyPackages,
					._VniDestDir = {},
					._bAllowExperimental = IsExperimentalAllowed(true, EVerseScope::InternalUser),
					._bEnableSceneGraph = MountPointRecord.Value.bEnableSceneGraph,
					._bEnableSceneGraphAnimation = MountPointRecord.Value.bEnableSceneGraphAnimation,
					._bEnableSkeletalMeshAsComponent = MountPointRecord.Value.bEnableSkeletalMeshAsComponent,
					._bEnableAssetRedirectorReflection = MountPointRecord.Value.bEnableAssetRedirectorReflection,
					._DefaultAssetAccessSpecifier = MountPointRecord.Value.DefaultAssetAccessSpecifier,
					._AdditionalScopedAccessPaths = MountPointRecord.Value.AdditionalScopedAccessPaths,
					._bDefsInClassesInAssetManifests = true,
					._VerseRootModuleScopes = MountPointRecord.Value.VerseRootModuleScopes
				},
				._PackageType = EVersePackageType::PublishedContent,
				._bEnableVerseAssetReflection = false
				});
		}
	}

	const double ElapsedTime = FPlatformTime::Seconds() - StartTime;
	UE_LOGF(LogSolaris, Log, "FSolarisModule::GatherAllVersePackages() took %.1f ms", ElapsedTime * 1000);
	return Packages;
}

TArray<FVersePackageDesc> FSolarisModule::GatherAllVniPackages() const
{
	TArray<FVersePackageDesc> Result;
	TArray<const FVniPackageDesc*> AllVniPackages = IVerseNativeModule::Get().GetAllVniPackages();
	Result.Reserve(AllVniPackages.Num());
	for (const FVniPackageDesc* VniPackage : AllVniPackages)
	{
		Result.Add(ConvertVniPackage(VniPackage));
	}

	return Result;
}

#if WITH_VERSE_COMPILER
TArray<FVersePackageDesc> FSolarisModule::GatherAllVniPackages(TArrayView<const FVniPackageDesc*> RootPackages) const
{
	IVerseNativeModule& NativeModule = IVerseNativeModule::Get();

	// Compute transitive closure of dependencies, both public and private
	TSet<const FVniPackageDesc*> AllDependencies;
	AllDependencies.Reserve(128);
	auto RecurseDependenciesFn = [&AllDependencies, &NativeModule](const FVniPackageDesc* Package, auto&& RecurseDependenciesFn) -> void
	{
		if (!AllDependencies.Contains(Package))
		{
			AllDependencies.Add(Package);

			for (int32 Index = 0; Index < Package->NumDependencies; ++Index)
			{
				// Find descriptor for the associated Verse package
				const FVniPackageName& DependencyName = Package->Dependencies[Index];
				const FVniPackageDesc* DependencyPackage = NativeModule.FindVniPackage(DependencyName.CppModuleName);
				if (ensureAlwaysMsgf(DependencyPackage, TEXT("Failed to find VNI package descriptor for module `%s`. Did the module fail to load?"), DependencyName.CppModuleName))
				{
					RecurseDependenciesFn(DependencyPackage, RecurseDependenciesFn);
				}
			}
		}
	};
	for (const FVniPackageDesc* RootPackage : RootPackages)
	{
		RecurseDependenciesFn(RootPackage, RecurseDependenciesFn);
	}

	// Convert the package descriptors to an array of FVersePackageDesc
	TArray<FVersePackageDesc> Packages;
	Packages.Reserve(AllDependencies.Num());
	for (const FVniPackageDesc* DependencyPackage : AllDependencies)
	{
		// And add to source project package list
		Packages.Add(ConvertVniPackage(DependencyPackage));
	}

	return Packages;
}
#endif // WITH_VERSE_COMPILER

FVersePackageDesc FSolarisModule::ConvertVniPackage(const FVniPackageDesc* VniPackage) const
{
	uLang::TArray<uLang::CUTF8String> AllDependencies;
	AllDependencies.Reserve(VniPackage->NumDependencies);
	for (int32 Index = 0; Index < VniPackage->NumDependencies; ++Index)
	{
		const FVniPackageName& DependencyName = VniPackage->Dependencies[Index];
		AllDependencies.Add(FULangConversionUtils::FStringToULangStr(FString(DependencyName.MountPointName) / FString(DependencyName.CppModuleName)));
	}

	FString VerseDirectoryPath = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir(), VniPackage->VerseDirectoryPath);

#if WITH_VERSE_COMPILER
	// The compiler needs absolute package directories; with an empty BaseDir, -VerseBaseDir gives the base where the platform can't.
	if (FPaths::IsRelative(VerseDirectoryPath))
	{
		FString VerseBaseDir;
		if (FParse::Value(FCommandLine::Get(), TEXT("VerseBaseDir="), VerseBaseDir))
		{
			VerseDirectoryPath = FPaths::ConvertRelativePathToFull(VerseBaseDir, VniPackage->VerseDirectoryPath);
		}
		else
		{
			VerseDirectoryPath = IFileManager::Get().ConvertToAbsolutePathForExternalAppForRead(*VerseDirectoryPath);
		}
	}
#endif

	if (!IsValidVerseDirectory(VerseDirectoryPath))
	{
		// If the VerseDirectoryPath for this package does not exist, it's possible that the plugin
		// was redirected from a Restricted folder during stage.
		FString MountPoint = FString::Printf(TEXT("/%s/"), VniPackage->Name.MountPointName);

		FString MountPointPath;
		if (FPackageName::TryConvertLongPackageNameToFilename(MountPoint, MountPointPath))
		{
			// Remove Content/ SubDirectory from mount point path
			MountPointPath.RemoveFromEnd(TEXT("/Content/"));

			const int32 PredicateIndex = VerseDirectoryPath.Find(TEXT("/Source"), ESearchCase::IgnoreCase, ESearchDir::FromEnd);
			if (PredicateIndex != INDEX_NONE)
			{
				VerseDirectoryPath = FPaths::ConvertRelativePathToFull(MountPointPath / (*VerseDirectoryPath + PredicateIndex));
			}
		}
	}

	return {
		._Name = FULangConversionUtils::FStringToULangStr(FString(VniPackage->Name.MountPointName) / FString(VniPackage->Name.CppModuleName)),
		._PublicName = {FULangConversionUtils::TCharToULangStr(VniPackage->PublicName)},
		._DirPath = FULangConversionUtils::FStringToULangStr(VerseDirectoryPath),
		._Settings = {
			._VersePath = FULangConversionUtils::TCharToULangStr(VniPackage->VersePath),
			._VerseScope = VniPackage->VerseScope,
			._VersePackageRole = EVersePackageRole::Source,
			._VerseVersion = uLang::TOptional<uint32_t>{},
			._UploadedAtFNVersion = {},
			._DependencyPackages = AllDependencies,
			._VniDestDir = FULangConversionUtils::TCharToULangStr(VniPackage->Name.CppModuleName),
			._bAllowExperimental = false,
			._bEnableSceneGraph = false,
			._bEnableSceneGraphAnimation = false,
			._bEnableSkeletalMeshAsComponent = false,
			._bEnableAssetRedirectorReflection = false,
			._DefaultAssetAccessSpecifier = EVerseAssetAccessSpecifier::Private,
			._bEnableVNI = VniPackage->bEnableVNI,
		},
		._PackageType = EVersePackageType::VNI,
		._bEnableVerseAssetReflection = false
	};
}

#if WITH_VERSE_COMPILER
bool HasValkyrieSourceCommandLineSwitch()
{
	static bool bValkyrieSource = FParse::Param(FCommandLine::Get(), TEXT("ValkyrieSource"));
	return bValkyrieSource;
}

TOptional<TSharedRef<ISolIdeSourceProject>> FSolarisModule::CreateProjectSource(
	const TCHAR* ProjectName,
	const TArray<FVersePackageDesc>& InPackages,
	EBuildMode BuildMode,
	const TSharedRef<ISolarisIdeDiagnostics>& IdeDiagnostics,
	const FVerseProjectContainer* PackagesToOverwriteForHotReload /*= nullptr*/) const
{
	using namespace ::Verse::Names;

	VERSE_ITERATION_SCOPE(SolarisModule_CreateProjectSource);

	TSet<FString> PackageNamesToOverwriteForHotReload;
	if (PackagesToOverwriteForHotReload)
	{
		PackageNamesToOverwriteForHotReload.Reserve(PackagesToOverwriteForHotReload->Packages.Num());
		for (const FVersePackageContainer& PackageToOverwrite : PackagesToOverwriteForHotReload->Packages)
		{
			PackageNamesToOverwriteForHotReload.Add(PackageToOverwrite.Name);
		}
	}
	const bool bHasPackagesToOverwriteForHotReload = !PackageNamesToOverwriteForHotReload.IsEmpty();
	auto IsOverwritten = [&PackageNamesToOverwriteForHotReload](const FVersePackageDesc& PackageDesc)
	{
		return PackageNamesToOverwriteForHotReload.Contains(FULangConversionUtils::ULangStrToFString(PackageDesc._Name));
	};

	IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();
	const USolarisGameSettings* Settings = GetDefault<USolarisGameSettings>();

#if WITH_VERSE_VM
	const int32 UseFingerprintsValue = false;
#else
	const int32 UseFingerprintsValue = Verse::CVarUseIncrementalBuildFingerprints.GetValueOnAnyThread();
#endif

	// translate the Packages array to the compiler's data structures
	uLang::TArray<uLang::SPackageDesc> ConvertedPackages;
	ConvertedPackages.Reserve(InPackages.Num());
	TArray<const FVersePackageDesc*> Packages;
	Packages.Reserve(InPackages.Num());

	// We need Asset Registry to have actually begun scanning to be able to use it. Unless we're running a cooked build where AR is already cooked
	const bool bUseAssetRegistryToFindVerseSnippets = UE::AssetRegistry::ShouldSearchAllAssetsAtStart() || FPlatformProperties::RequiresCookedData();
	bool bProjectRequiresInternalAPI = false;

	if (bUseAssetRegistryToFindVerseSnippets && bShouldAssetRegistryScanPaths)
	{
		// Make sure the assets for all content packages have been completely scanned before we proceed.
		// ScanPathsSynchronous will not rescan directories that have already been scanned, but each call has a fixed
		// cost, so scan them all in a single call rather than one call per package.
		TArray<FString> PathsToScan;
		for (const FVersePackageDesc& PackageDesc : InPackages)
		{
			if (PackageDesc._PackageType == EVersePackageType::Content && !(bHasPackagesToOverwriteForHotReload && IsOverwritten(PackageDesc)))
			{
				PathsToScan.Add(FString::Format(TEXT("/{0}"), { *PackageDesc._Name }));
			}
		}
		if (!PathsToScan.IsEmpty())
		{
			AssetRegistry.ScanPathsSynchronous(PathsToScan);
		}
	}

	for (const FVersePackageDesc& PackageDesc : InPackages)
	{
		// This is a _project-level_ determination that we're making.
		bProjectRequiresInternalAPI |= Verse::FPackageName::PackageRequiresInternalAPI(PackageDesc._Name.AsCString(), static_cast<EVersePackageScope>(PackageDesc._Settings._VerseScope));

		if (bHasPackagesToOverwriteForHotReload && IsOverwritten(PackageDesc))
		{
			continue;
		}
		Packages.Add(&PackageDesc);

		uLang::SPackageDesc ConvertedPackageDesc = {};
		SetPackageDescFromSourcePackageDesc(&ConvertedPackageDesc, &PackageDesc);

		// For content packages, ask the asset registry to find the source files for us since it is scanning each content folder anyway
		if (bUseAssetRegistryToFindVerseSnippets && PackageDesc._PackageType == EVersePackageType::Content)
		{
			FString MaybeAssetPath = FString::Format(TEXT("/{0}"), { *PackageDesc._Name });

			// Gather absolute file paths of Verse files and add to the package descriptor
			TArray<FName> VerseFiles;
			AssetRegistry.GetVerseFilesByPath(*MaybeAssetPath, VerseFiles, true);
			if (UE::Private::GIsVerseUObjectBindingActive && GIsEditor && IsInGameThread()
				&& SyncAssetRegistryVerseFilesWithDisk(AssetRegistry, MaybeAssetPath, FULangConversionUtils::ULangStrToFString(ConvertedPackageDesc._DirPath), VerseFiles))
			{
				VerseFiles.Reset();
				AssetRegistry.GetVerseFilesByPath(*MaybeAssetPath, VerseFiles, true);
			}
			// NOTE: (yiliang.siew) Need to gate by UploadedAtFNVersion to not consider `*.*.verse` files in older versions of UEFN,
			// since the Asset Registry switch shipped with this behaviour.
			// TODO: (yiliang.siew) Might need to gate on when we actually switched to using the asset registry in the first place.
			if (!VerseFN::UploadedAtFNVersion::EnforceSnippetNameValidity(PackageDesc._Settings._UploadedAtFNVersion.Get(FSolarisIde::GetVerseUploadedAtFNVersion())))
			{
				for (uint32 Index = VerseFiles.Num(); Index-- > 0;)
				{
					FString Path;
					FString Filename;
					FString Extension;
					FPaths::Split(VerseFiles[Index].ToString(), Path, Filename, Extension);
					if (Filename.Contains("."))
					{
						VerseFiles.RemoveAt(Index);
					}
				}
			}

			ConvertedPackageDesc._FilePaths.Emplace();
			ConvertedPackageDesc._FilePaths->Reserve(VerseFiles.Num());
			for (const FName& FilePath : VerseFiles)
			{
				const FString FilePathString = FilePath.ToString();
				FStringView RelPath;
				if (FPathViews::TryMakeChildPathRelativeTo(FilePathString, MaybeAssetPath, RelPath))
				{
					ConvertedPackageDesc._FilePaths->Add(uLang::CUTF8String("%s/%s", ConvertedPackageDesc._DirPath.AsCString(), FULangConversionUtils::FStringToULangStr(FString(RelPath)).AsCString()));
				}
			}
			UE_LOGF(LogSolaris, Verbose, "Verse package %ls: %d source files under %ls in %ls", *FULangConversionUtils::ULangStrToFString(PackageDesc._Name), ConvertedPackageDesc._FilePaths->Num(), *MaybeAssetPath, *FULangConversionUtils::ULangStrToFString(ConvertedPackageDesc._DirPath));
		}

		ConvertedPackages.Add(Move(ConvertedPackageDesc));
	}

	// Read the files from disk and assemble a source project
	uLang::TSRef<uLang::CDiagnostics> BuildDiagnostics = CreateDiagnostics(IdeDiagnostics);
	uLang::TSRef<uLang::CSourceFileProject> SourceProject = uLang::TSRef<uLang::CSourceFileProject>::New(
		FULangConversionUtils::TCharToULangStr(ProjectName),
		GetVerseFileHandler(),
		ConvertedPackages,
		BuildDiagnostics,
		HasValkyrieSourceCommandLineSwitch());
	if (BuildDiagnostics->HasErrors())
	{
		UE_LOGF(LogSolaris, Warning, "Failed to generate Verse project from packages.");
		return TOptional<TSharedRef<ISolIdeSourceProject>>();
	}

	if (PackagesToOverwriteForHotReload)
	{
		auto ResolveModuleForRelativeVersePath = [](uLang::TSRef<uLang::CSourceModule> Module, const uLang::CUTF8String& RelativeVersePath, const uLang::TSRef<uLang::CDiagnostics>& Diagnostics)
		{
			uLang::CUTF8String ModuleDirPath;
			uLang::FilePathUtils::ForeachPartOfPath(RelativeVersePath, [&Module, &ModuleDirPath, &RelativeVersePath, &Diagnostics](const uLang::CUTF8StringView& Part)
			{
				auto FindOrAddSubmodule = [](uLang::TSRef<uLang::CSourceModule>& RootModule, const uLang::CUTF8StringView& ModuleName, const uLang::CUTF8String& ModuleFilePath)
				{
					uLang::TOptional<uLang::TSRef<uLang::CSourceModule>> Submodule = RootModule->_Submodules.FindByKey(ModuleName);
					if (!Submodule)
					{
						Submodule = uLang::TSRef<uLang::CSourceModule>(uLang::TSRef<uLang::CSourceFileModule>::New(ModuleName, ModuleFilePath));
						RootModule->_Submodules.Add(*Submodule);
					}
					return *Submodule;
				};
				if (Part.IsFilled()) // If the path component is relative, just check the next component of the path.
				{
					if (Part == ".." || Part == ".")
					{
						return;
					}
					if (uLang::CSourceFileProject::IsValidModuleName(Part))
					{
						ModuleDirPath = uLang::CUTF8String("%s%s/", *ModuleDirPath, *uLang::CUTF8String(Part));
						Module = FindOrAddSubmodule(Module, Part, ModuleDirPath);
					}
					else
					{
						Diagnostics->AppendGlitch({
							uLang::EDiagnostic::ErrSystem_InvalidModuleName,
							uLang::CUTF8String("The relative Verse path `%s` contains disallowed characters that would lead to the invalid module name `%s`.", *RelativeVersePath, *uLang::CUTF8String(Part)) });
					}
				}
			});
			return Module;
		};

		// Construct in-memory Verse packages from additional package descs.
		for (const FVersePackageContainer& OverwritePackageDesc : PackagesToOverwriteForHotReload->Packages)
		{
			uLang::SPackageDesc ConvertedPackageDesc;
			SetPackageDescFromSourcePackageDescForUpload(&ConvertedPackageDesc, &OverwritePackageDesc);

			uLang::CSourceProject::SPackage& AdditionalPackage = SourceProject->_Packages.AddDefaulted_GetRef();
			AdditionalPackage._Package = uLang::TSRef<uLang::CSourceDataPackage>::New(ConvertedPackageDesc._Name, ConvertedPackageDesc._DirPath, ConvertedPackageDesc._Settings);
			AdditionalPackage._bValkyrieSource = HasValkyrieSourceCommandLineSwitch();

			// We first build up the map for any `.vmodule` files that are within this package so that we can look it up later for source files.
			uLang::TMap<uLang::CUTF8String, uLang::CUTF8String> ModuleMap;
			TArray<FVerseSourceFile> SourceFilesOnly;
			SourceFilesOnly.Reserve(OverwritePackageDesc.SourceFiles.Num());
			for (const FVerseSourceFile& SourceFile : OverwritePackageDesc.SourceFiles)
			{
				static const FString ModuleExtFString = FULangConversionUtils::ULangStrToFString(uLang::ModuleExt);
				if (SourceFile.Filename.EndsWith(ModuleExtFString))
				{
					const uLang::CUTF8String ModuleFilePath = FULangConversionUtils::FStringToULangStr(SourceFile.Filename);
					const uLang::CUTF8String RelativeModuleFilePath = uLang::FilePathUtils::ConvertFullPathToRelative(ModuleFilePath, ConvertedPackageDesc._DirPath);
					uLang::CUTF8StringView ModuleDirectoryPath = {};
					uLang::CUTF8StringView ModuleFileName = {};
					uLang::FilePathUtils::SplitPath(RelativeModuleFilePath, ModuleDirectoryPath, ModuleFileName, /*bIncludeDirEndSlash*/false);
					const uLang::CUTF8StringView ModuleName = ModuleFileName.SubViewTrimEnd(uLang::ModuleExt.ByteLen());
					ModuleMap.Insert(ModuleDirectoryPath, ModuleName);
				}
				else
				{
					SourceFilesOnly.Add(SourceFile);
				}
			}

			for (const FVerseSourceFile& SourceFile : SourceFilesOnly)
			{
				uLang::CUTF8String SourceCode(SourceFile.GetSourceCodeSize(), [&SourceFile](uLang::UTF8Char* Memory)
					{
						TArrayView<uint8> MemoryView((uint8*)Memory, SourceFile.GetSourceCodeSize());
						SourceFile.GetSourceCode(MemoryView);
					});

				const uLang::CUTF8String SourceFilePath = FULangConversionUtils::FStringToULangStr(SourceFile.Filename);
				const uLang::CUTF8String SourceFileDirectoryPath = uLang::FilePathUtils::GetDirectory(SourceFilePath);
				const uLang::CUTF8String RelativeFilePath = uLang::FilePathUtils::ConvertFullPathToRelative(SourceFilePath, ConvertedPackageDesc._DirPath);
				const uLang::CUTF8String RelativeDirectoryPath = uLang::FilePathUtils::GetDirectory(RelativeFilePath);
				const uLang::CUTF8String* PtrModuleName = nullptr;
				PtrModuleName = ModuleMap.Find(RelativeDirectoryPath);
				uLang::TSRef<uLang::CSourceModule> Module = ResolveModuleForRelativeVersePath(
					AdditionalPackage._Package->_RootModule,
					PtrModuleName ? *PtrModuleName : uLang::FilePathUtils::GetDirectory(RelativeFilePath),
					BuildDiagnostics);
				Module->AddSnippet(
					uLang::TSRef<uLang::CSourceDataSnippet>::New(FULangConversionUtils::FStringToULangStr(SourceFile.Filename), MoveTemp(SourceCode)));
			}
		}
	}

	auto ShouldRunAssetReflection = [&Packages, &PackagesToOverwriteForHotReload](int32 DescIndex, bool& OutEnableAssetRedirectorReflection)
	{
		if (DescIndex < Packages.Num())
		{
			const FVersePackageDesc& PackageDesc = *Packages[DescIndex];
			OutEnableAssetRedirectorReflection = PackageDesc._Settings._bEnableAssetRedirectorReflection;
			return (PackageDesc._PackageType == EVersePackageType::Content
				&& PackageDesc._bEnableVerseAssetReflection);
		}
		else
		{
			// Package descs for additional packages
			checkf(PackagesToOverwriteForHotReload != nullptr, TEXT("Package index %d out of bounds of provided packages list and no Additionalpackages provided"), DescIndex);
			const FVersePackageContainer& PackageDesc = PackagesToOverwriteForHotReload->Packages[DescIndex - Packages.Num()];
			OutEnableAssetRedirectorReflection = PackageDesc.Settings.bEnableAssetRedirectorReflection;
			return (PackageDesc.PackageType == EVersePackageType::Content
				&& PackageDesc.bEnableVerseAssetReflection);
		}
	};

	{
		TRACE_CPUPROFILER_EVENT_SCOPE(FSolarisModule::CollectDigestsAndAssetManifests);

#if WITH_EDITOR || WITH_EDITORONLY_DATA
		const bool bShouldReuseAssetManifest = false;
#else
		const bool bShouldReuseAssetManifest = GIsServer;
#endif

		// Local struct to manage the state around AssetManifest/AssetPackage creation
		struct FAssetManifestContext
		{
			uLang::CSourcePackage* AssetPackage;
			uLang::CUTF8String AssetManifest;
			TSet<FSoftObjectPath> ClassImports;
			uLang::CUTF8String AssetDigestNotes;
			TSet<uLang::CUTF8String> DependencyPackages;
#if WITH_VERSE_VM
			TOptional<Verse::FImportAsDependencies> ImportAsDependencies;
#endif
		};

		TArray<uLang::CUTF8String> AssetPackages;
		TMap<uLang::CUTF8String, FAssetManifestContext> PackagesWithAssets;

		// Add in-memory asset manifests if present, otherwise generate one if appropriate
		int32 DescIndex = 0;
		for (int32 Index = 0; Index < SourceProject->_Packages.Num(); ++Index, ++DescIndex)
		{
			uLang::CSourcePackage& Package = *SourceProject->_Packages[Index]._Package;

			// At this stage, the package should have no digests
			// If there is one, it means it was found in the source directory - we don't allow that
			if (Package._Digest.IsSet())
			{
				BuildDiagnostics->AppendGlitch({
					uLang::EDiagnostic::ErrSystem_UnexpectedDigestFile,
					uLang::CUTF8String("Found spurious digest file `%s` in source directory of package `%s`.", *Package._Digest->_Snippet->GetPath(), *Package.GetName()) });
			}

			// Now check if there's an in-memory digest present for this package.
			FindDigestsForPackage(Package);

			// Should we run asset reflection on this package?
			bool bEnableAssetRedirectorReflection = false;
			if (ShouldRunAssetReflection(DescIndex, bEnableAssetRedirectorReflection))
			{
				FString PackageName = FULangConversionUtils::ULangStrToFString(Package.GetName());
				FString AssetPackageName(GetVersePackageNameForAssets(FStringView(PackageName)));
				FName AssetPackageFName(AssetPackageName);

				bool bAddAssetPackage = false;
				uLang::EPackageRole AssetPackageRole = uLang::EPackageRole::Source;
				FAssetManifestContext AssetManifestContext;

				bool bReuseAssetManifest;
				if (!UseFingerprintsValue)
				{
					// When not using fingerprints, if we already have an external
					// package we should use it as is (compiled or loaded).
					bReuseAssetManifest = IsPackageExternal(AssetPackageFName, BuildMode);
				}
				else
				{
					// When using fingerprints, always generate the asset manifest unless the package was loaded
					// in which case it can't change and we can skip asset manifest generation
					bReuseAssetManifest = SolRuntime->IsCompiled(AssetPackageFName) == Verse::EVersePackageCompiled::Loaded;
				}

				if (bReuseAssetManifest)
				{
					if (!SolRuntime->TryGetManifest(AssetPackageFName, AssetManifestContext.AssetManifest, &AssetManifestContext.DependencyPackages, nullptr))
					{
						BuildDiagnostics->AppendGlitch({
							uLang::EDiagnostic::ErrToolchain_Internal,
							uLang::CUTF8String("Cannot reuse Verse asset package `%s`: its cached manifest is missing.", TCHAR_TO_UTF8(*AssetPackageName)) });
						return {};
					}

					bAddAssetPackage = true;
					AssetPackageRole = uLang::EPackageRole::External;
				}
				else
				{
					// No, generate fresh one
					TArray<FAssetData> BinaryAssets;
					const FVersePackageContainer* PackageDesc = DescIndex < Packages.Num() ? nullptr : &PackagesToOverwriteForHotReload->Packages[DescIndex - Packages.Num()];

					if (!PackageDesc)
					{
						FString MaybeAssetPath = FString::Format(TEXT("/{0}"), { *PackageName });
						// In case we've not called ScanPathsSynchronous do it now
						if (bShouldAssetRegistryScanPaths && !bUseAssetRegistryToFindVerseSnippets)
						{
							// In case an asynchronous asset search is currently going on, make sure the assets for this plugin have been completely scanned before we proceeed
							// ScanPathsSynchronous will return early if the directory has already been scanned
							AssetRegistry.ScanPathsSynchronous({ MaybeAssetPath });
						}

						// A plugin that allowlists assets reflects those and nothing else.
						if (Settings->UsesReflectionAllowlist(PackageName))
						{
							Settings->AppendAllowlistedAssets(PackageName, BinaryAssets);
						}
						else
						{
							// If there are assets present for this package, insert a dependent package that contains the asset references
							AssetRegistry.GetAssetsByPath(*MaybeAssetPath, BinaryAssets, true /*bRecursive*/, false /*bIncludeOnlyOnDiskAssets*/);

							// Ensure that redirectors are considered as valid binary assets
							if (bEnableAssetRedirectorReflection)
							{
								FARFilter Filter;
								Filter.bRecursivePaths = true;
								Filter.ClassPaths.Add(UObjectRedirector::StaticClass()->GetClassPathName());
								Filter.PackagePaths.Emplace(*MaybeAssetPath);
								AssetRegistry.GetAssets(Filter, BinaryAssets);
							}
						}

						for (FAssetData& Asset : BinaryAssets)
						{
							FCoreRedirectObjectName RedirectedName = FCoreRedirects::GetRedirectedName(ECoreRedirectFlags::Type_Class, Asset.AssetClassPath);
							if (RedirectedName.IsValid())
							{
								Asset.AssetClassPath = FTopLevelAssetPath(RedirectedName.PackageName, RedirectedName.ObjectName);
							}

						}
					}
					else
					{
						// Get the assets list from the additional package because its plugin may currently be unloaded in which case scanning the AssetRegistry will not find any assets
						BinaryAssets = PackageDesc->Assets;
#if WITH_VERSE_VM
						AssetManifestContext.ImportAsDependencies = PackageDesc->AssetImportAsDependencies;
#endif
					}

					if (bShouldReuseAssetManifest)
					{
#if WITH_VERSE_VM
						const Verse::FAssetManifest* PackageAssetManifest = PackageDesc ? PackageDesc->AssetManifest.GetPtrOrNull() : nullptr;
						if (PackageAssetManifest && !PackageAssetManifest->Code.IsEmpty())
						{
							AssetManifestContext.AssetManifest = FULangConversionUtils::FUtf8StringToULangStr(PackageAssetManifest->Code);
							AssetManifestContext.DependencyPackages.Reserve(PackageAssetManifest->DependencyPackages.Num());
							for (const FUtf8String& DependencyPackage : PackageAssetManifest->DependencyPackages)
							{
								AssetManifestContext.DependencyPackages.Add(FULangConversionUtils::FUtf8StringToULangStr(DependencyPackage));
							}
							AssetManifestContext.ClassImports = TSet<FSoftObjectPath>(PackageAssetManifest->ClassImports);
						}
						else
#endif
						if (!BinaryAssets.IsEmpty())
						{
							SolRuntime->TryGetManifest(AssetPackageFName, AssetManifestContext.AssetManifest, &AssetManifestContext.DependencyPackages, &AssetManifestContext.ClassImports);
						}
					}

					if (!BinaryAssets.IsEmpty() && AssetManifestContext.AssetManifest.IsEmpty())
					{
#if WITH_EDITOR
						FPersistedIntermediateFileData FileData;
						if (IsRunningDedicatedServer() && FParse::Param(FCommandLine::Get(), TEXT("ValkyrieSource")))
						{
							FPersistedIntermediateFileData::Paths FilePaths;
							if (FillFilePathsForIntermediateData(Package, FilePaths))
							{
								if (TryLoadIntermediateFileData(FilePaths, FileData))
								{
									AssetManifestContext.AssetManifest = MoveTemp(FileData.AssetManifest);
									AssetManifestContext.DependencyPackages = MoveTemp(FileData.DependencyPackages);
									AssetManifestContext.ClassImports = MoveTemp(FileData.ClassImports);
								}
								else
								{
									UE_LOGF(LogSolaris, Warning, "Failed to load intermediate data for %ls", *PackageName);
								}
							}
							else
							{
								UE_LOGF(LogSolaris, Warning, "Failed to locate intermediate data for %ls", *PackageName);
							}
						}
#endif
						if (AssetManifestContext.AssetManifest.IsEmpty())
						{
							const Verse::AssetReflection::FScopedReflectionPass ReflectionPass(BinaryAssets);
#if WITH_EDITOR && WITH_VERSE_COMPILER
							const FVerseBuildCookScope ReflectionCookScope;
#endif
							AssetManifestContext.AssetManifest = KnownAssetTypes->GenerateAssetManifest(BinaryAssets, Package.GetName(), Package.GetSettings(), bProjectRequiresInternalAPI, AssetManifestContext.DependencyPackages, AssetManifestContext.ClassImports, AssetManifestContext.AssetDigestNotes);
						}
#if WITH_EDITOR
						if (GIsEditor && FParse::Param(FCommandLine::Get(), TEXT("ValkyrieSource")))
						{
							FPersistedIntermediateFileData::Paths FilePaths;
							if (FillFilePathsForIntermediateData(Package, FilePaths))
							{
								FileData.AssetManifest = AssetManifestContext.AssetManifest;
								FileData.DependencyPackages = AssetManifestContext.DependencyPackages;
								FileData.ClassImports = AssetManifestContext.ClassImports;
								SaveIntermediateFileData(FilePaths, FileData);
							}
						}
#endif
					}

					if (AssetManifestContext.AssetManifest.IsFilled())
					{
						bAddAssetPackage = true;

						if (!UseFingerprintsValue)
						{
							SolRuntime->ResetDigests(AssetPackageFName);
							SolRuntime->AddDigestNotes(AssetPackageFName, AssetManifestContext.AssetDigestNotes);
							// VerseVM carries the asset manifest on the new VPackage instead of the compiled package registry.
#if WITH_VERSE_BPVM
							SolRuntime->AddManifest(AssetPackageFName, AssetManifestContext.AssetManifest, AssetManifestContext.DependencyPackages, AssetManifestContext.ClassImports);
#endif
						}
					}
					else
					{
						SolRuntime->ResetManifest(AssetPackageFName);
					}
				}

				if (bAddAssetPackage)
				{
					uLang::CUTF8String AssetPackageNameLang = FULangConversionUtils::FStringToULangStr(*AssetPackageName);
					AssetPackages.Add(AssetPackageNameLang);

					Package.AddDependencyPackage(AssetPackageNameLang);

					// Create and configure new package
					uLang::CSourceProject::SPackage& AssetPackage = SourceProject->_Packages.InsertDefaulted_GetRef(++Index);

					FString AssetManifestPath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVerseAssetManifestFilePath(ProjectName, PackageName));
					uLang::CUTF8String AssetManifestDir = FULangConversionUtils::FStringToULangStr(FPaths::GetPath(AssetManifestPath));
					AssetPackage._bReadonly = true; // mark asset packages as read only as there is no meaningful way to edit them in memory
					AssetPackage._bValkyrieSource = HasValkyrieSourceCommandLineSwitch();
					AssetPackage._Package = uLang::TSRef<uLang::CSourceDataPackage>::New(AssetPackageNameLang, AssetManifestDir, Package.GetSettings());
					AssetPackage._Package->SetTreatDefinitionsAsImplicit(true); // So that submodule definitions' attributes can be specified by module macros in the main package
					AssetPackage._Package->SetRole(AssetPackageRole);
					// The parsed VST snippet does not retain the original manifest text.
					AssetPackage._Package->_AssetManifest = AssetManifestContext.AssetManifest;
					AssetPackage._Package->_AssetManifestClassImports.Reserve(AssetManifestContext.ClassImports.Num());
					for (const FSoftObjectPath& ClassImport : AssetManifestContext.ClassImports)
					{
						AssetPackage._Package->_AssetManifestClassImports.Add(FULangConversionUtils::FStringToULangStr(ClassImport.ToString()));
					}
#if WITH_VERSE_VM
					if (AssetManifestContext.ImportAsDependencies.IsSet())
					{
						Verse::uLangUtils::ConvertImportAsDependenciesToULang(*AssetManifestContext.ImportAsDependencies, *AssetPackage._Package);
					}
#endif
					AssetPackage._Package->_RootModule->AddSnippet(
						uLang::TSRef<uLang::CSourceDataSnippet>::New(FULangConversionUtils::FStringToULangStr(AssetManifestPath), uLang::CUTF8String(AssetManifestContext.AssetManifest)));

					uLang::TArray<uLang::CUTF8String> DependencyPackageNames;
					DependencyPackageNames.Reserve(AssetManifestContext.DependencyPackages.Num());
					for (const uLang::CUTF8String& DependencyPackage : AssetManifestContext.DependencyPackages)
					{
						DependencyPackageNames.Add(DependencyPackage);
					}
					AssetPackage._Package->SetDependencyPackages(MoveTemp(DependencyPackageNames));

					// Give user packages access to epic_internal definitions such as the MakeAsset() function
					if (AssetPackage._Package->GetSettings()._VerseScope == uLang::EVerseScope::PublicUser)
					{
						AssetPackage._Package->SetVerseScope(uLang::EVerseScope::InternalUser);
					}

					AssetManifestContext.AssetPackage = AssetPackage._Package;
					PackagesWithAssets.Add(Package.GetName(), MoveTemp(AssetManifestContext));

					// If we were told to load the package as external, fetch its digest, otherwise
					// let the source asset package's fingerprint be generated from the snippet text exclusively
					if(AssetPackageRole != uLang::EPackageRole::Source)
					{
						FindDigestsForPackage(*AssetPackage._Package);
					}
				}
			}
		}

		// Propagate the dependencies on the asset packages to those packages that need it
		for (int32 Index = 0; Index < SourceProject->_Packages.Num(); ++Index)
		{
			uLang::CSourcePackage& Package = *SourceProject->_Packages[Index]._Package;

			// We are only adding dependencies on code packages
			if (AssetPackages.Contains(Package.GetName()))
			{
				continue;
			}

			TSet<uLang::CUTF8String> NewAssetDependencies;

			// From all the package dependencies we gather those dependencies that have asset packages
			for (const uLang::CUTF8String& PackageDependency : Package.GetSettings()._DependencyPackages)
			{
				if (const FAssetManifestContext* AssetManifestContext = PackagesWithAssets.Find(PackageDependency))
				{
					NewAssetDependencies.Add(AssetManifestContext->AssetPackage->GetName());
				}
			}

			for (const uLang::CUTF8String& AssetPackageDependency : NewAssetDependencies)
			{
				if (!Package.GetSettings()._DependencyPackages.Contains(AssetPackageDependency))
				{
					Package.AddDependencyPackage(AssetPackageDependency);
				}
			}
		}

		// UE modules imported as `using { /Script/<Module> }` by the source packages join the project as declaration-only
		// packages synthesized from their reflection data. See VerseScriptReflection.h. Like any other external package
		// they must be known to the compiled package registry before the build runs.
		for (const FName ScriptPackageName : Verse::ScriptReflection::AddScriptPackagesToProject(*SourceProject))
		{
			SolRuntime->AddEmptyPackage(ScriptPackageName);
		}

		// Each package's dialect follows from what it reaches: BPVerse if it depends, directly or through other packages, on
		// one of the reflection packages just added (which are born BPVerse), Standard otherwise. Settled before the
		// fingerprints below so that they include it: a package is rebuilt when its imports flip its dialect.
		SourceProject->ApplyPackageDialects(uLang::EVerseDialect::Standard);

		if (UseFingerprintsValue)
		{
			uLang::TSPtr<uLang::FSolFingerprintDiagnostics> FingerprintDiagnostics = nullptr;
			if (UseFingerprintsValue > 1 /*Enabled with Diagnostics*/)
			{
				FingerprintDiagnostics = uLang::TSPtr<uLang::FSolFingerprintDiagnostics>::New();
			}
			uLang::TSPtr<uLang::ISolFingerprintGenerator> Generator = uLang::TSPtr<FBlake3FingerprintGenerator>::New(FingerprintDiagnostics);

			// Calculate the fingerprints for all packages in the project
			SourceProject->GeneratePackageFingerprints(Generator.AsRef());

			// Refresh the BPVM registry cache when the generated asset package changes.
			for (TPair<uLang::CUTF8String, FAssetManifestContext>& Pair : PackagesWithAssets)
			{
				FAssetManifestContext& AssetManifestContext = Pair.Value;
				uLang::CSourcePackage* AssetPackage = AssetManifestContext.AssetPackage;
				const FName AssetPackageFName(AssetPackage->GetName().AsCString());

				// If we loaded the package from disk, skip as we can't recompile it nor do we want to
				// reset its digest since there might not be a build with the package fingerprint yet.
				if (SolRuntime->IsCompiled(AssetPackageFName) == Verse::EVersePackageCompiled::Loaded)
				{
					continue;
				}

				uLang::FSolFingerprint AssetPackageFingerprint = AssetPackage->GetFingerprint();
				uLang::FSolFingerprint LastBuildAssetPackageFingerprint = SolRuntime->GetLastBuildFingerprint(AssetPackageFName, uLang::SBuildParams{ ._bGenerateDigests = true, ._bGenerateCode = false});
				check(AssetPackageFingerprint != uLang::FSolFingerprint::Zero);
				if (AssetPackageFingerprint != LastBuildAssetPackageFingerprint)
				{
					SolRuntime->ResetDigests(AssetPackageFName);
					SolRuntime->AddDigestNotes(AssetPackageFName, MoveTemp(AssetManifestContext.AssetDigestNotes));
#if WITH_VERSE_BPVM
					SolRuntime->AddManifest(AssetPackageFName, MoveTemp(AssetManifestContext.AssetManifest), MoveTemp(AssetManifestContext.DependencyPackages), MoveTemp(AssetManifestContext.ClassImports));
#endif
				}
			}

			// All packages in the project should now have a fingerprint
			for (int32 Index = 0; Index < SourceProject->_Packages.Num(); ++Index)
			{
				uLang::CSourcePackage& Package = *SourceProject->_Packages[Index]._Package;
				UE_CLOGF(Package.GetFingerprint() == uLang::FSolFingerprint::Zero, LogSolaris, Warning, "Package `%ls` does not have a fingerprint set.", *FULangConversionUtils::ULangStrToFString(Package.GetName()));
			}
		}
	}

	return TOptional<TSharedRef<ISolIdeSourceProject>>(MakeShared<FSolIdeSourceProject>(SourceProject));
}

AUTORTFM_DISABLE static uLang::TSRef<uLang::CSourceDataSnippet> MakeDigestSnippet(const uLang::CUTF8String& VersePath, const FString& ProjectName, const TArray<uint8>& DigestCode, const FName VersePackageName)
{
	uLang::CUTF8String DigestCodeString(DigestCode.Num(), [&DigestCode](uLang::UTF8Char* Memory)
		{
			FMemory::Memcpy(Memory, DigestCode.GetData(), DigestCode.Num());
		});
	const uLang::TOptional<uLang::CUTF8String> BuiltInBaseName = GetBuiltInBaseName(VersePath);
	const FString MaybeBuiltInBaseName = BuiltInBaseName ? FULangConversionUtils::ULangStrToFString(*BuiltInBaseName) : "";

	const FString DigestPath = FPaths::ConvertRelativePathToFull(FVersePackagePaths::GetDefaultVerseDigestFilePath(MaybeBuiltInBaseName, *ProjectName, VersePackageName.ToString()));
	return uLang::TSRef<uLang::CSourceDataSnippet>::New(FULangConversionUtils::FStringToULangStr(DigestPath), MoveTemp(DigestCodeString));
}

static uLang::TArray<uLang::CUTF8String> MakeDependencyPackageArrayFromNames(const TArray<FName>& DependencyPackageNames)
{
	uLang::TArray<uLang::CUTF8String> DependencyPackages;
	for (FName DependencyPackageName : DependencyPackageNames)
	{
		DependencyPackages.Add(FULangConversionUtils::FNameToULangStr(DependencyPackageName));
	}
	return DependencyPackages;
}

void FSolarisModule::FindDigestsForPackage(uLang::CSourcePackage& Package) const
{
	const FName PackageName = *Package.GetName();
	const FName PublicName(*Package.GetPublicName());
	const bool bIsVNIPackage = Package.GetSettings()._VniDestDir.IsSet();
	
	// NOTE: (yiliang.siew) We do not want to create a naming conflict between a VNI package's and its normal content package digests.
	FName DigestName = *(PackageName.ToString().Replace(TEXT("/"), TEXT("-")));
	if (!PublicName.IsNone())
	{
		DigestName = bIsVNIPackage ? *FString::Printf(TEXT("%s-vni"), *PublicName.ToString()) : PublicName;
	}
	if (TOptional<FVersionedDigestCode> DigestCode = SolRuntime->GetDigestCodeForPackage(PackageName))
	{
		Package._Digest.Emplace(uLang::CSourcePackage::SVersionedDigest{
			MakeDigestSnippet(Package.GetSettings()._VersePath, DigestCode->ProjectName, DigestCode->Code, DigestName),
			DigestCode->EffectiveVerseVersion,
			MakeDependencyPackageArrayFromNames(DigestCode->DependencyPackageNames)});
	}
}

void FSolarisModule::SetLastBuildFingerprintsForProject(const uLang::TSRef<uLang::CSourceProject>& SourceProject, const uLang::SBuildParams& BuildParams)
{
	for (int32 Index = 0; Index < SourceProject->_Packages.Num(); ++Index)
	{
		uLang::CSourcePackage& Package = *SourceProject->_Packages[Index]._Package;

		const uLang::FSolFingerprint& PackageFingerprint = Package.GetFingerprint();
		if (PackageFingerprint == uLang::FSolFingerprint::Zero)
		{
			continue;
		}

		FName PackageName(*Package.GetName());
		SolRuntime->SetLastBuildFingerprint(PackageName, PackageFingerprint, BuildParams);
	}
}

void FSolarisModule::ResetIncrementalState()
{
	SolRuntime->ReleaseAllCompiledPackages();
}

bool FSolarisModule::IsPackageExternal(FName VersePackageName, EBuildMode BuildMode) const
{
	const Verse::EVersePackageCompiled IsCompiled = SolRuntime->IsCompiled(VersePackageName);
	return IsCompiled == Verse::EVersePackageCompiled::Loaded || (IsCompiled == Verse::EVersePackageCompiled::Compiled && BuildMode == EBuildMode::Incremental);
}
#endif // WITH_VERSE_COMPILER

void FSolarisModule::JitVniPackages(TArrayView<const FVniPackageDesc*> PackageDescs, IVerseNativeModule::EVniJitTask Task)
{
	InvalidateCachedAllVersePackages();

	if (Task == IVerseNativeModule::EVniJitTask::Build)
	{
		const double StartTime = FPlatformTime::Seconds();

		TArray<int32, TInlineAllocator<1>> LoadRequests;
		LoadRequests.Reserve(PackageDescs.Num());

#if WITH_VERSE_COMPILER
		TArray<const FVniPackageDesc*, TInlineAllocator<1>> BuildRequests;
		BuildRequests.Reserve(PackageDescs.Num());
#endif

		bool bSuccess = true;
		for (const FVniPackageDesc* PackageDesc : PackageDescs)
		{
			const FVniPackageName& Name = PackageDesc->Name;
			TStringBuilder<Verse::Names::DefaultNameLength> PackageName = Verse::Names::GetUPackagePathForVni<TCHAR>(Name.MountPointName, Name.CppModuleName);

			const bool bForceCompile = Verse::CVarForceCompileFramework.GetValueOnAnyThread() || Verse::CVarForceCompileVniPackages.GetValueOnAnyThread();
			FPackagePath PackagePath = FPackagePath::FromPackageNameChecked(PackageName);
			if (!bForceCompile && FPackageName::DoesPackageExist(PackagePath))
			{
				UE_LOGF(LogSolaris, Log, "Loading VNI package %ls", *PackageName);

				int32 RequestId = LoadPackageAsync(PackagePath, NAME_None,
					FLoadPackageAsyncDelegate::CreateLambda([this, &bSuccess] AUTORTFM_OPEN (const FName& LoadedPackageName, UPackage* LoadedPackage, EAsyncLoadingResult::Type Result) {
						if (Result == EAsyncLoadingResult::Succeeded)
						{
							SolRuntime->AddCompiledUPackage(LoadedPackage);
						}
						else
						{
							UE_LOGF(LogSolaris, Warning, "VNI package `%ls` failed to load.", *LoadedPackageName.ToString());
							bSuccess = false;
						}
					}));
				LoadRequests.Add(RequestId);
			}
			else
			{
#if WITH_VERSE_COMPILER
				UE_LOGF(LogSolaris, Log, "Compiling VNI package %ls", *PackageName);

				BuildRequests.Add(PackageDesc);
#else
				if (bForceCompile)
				{
					UE_LOGF(LogSolaris, Warning, "Compilation of VNI package `%ls` was requested but Verse compiler is unavailable.", *PackageName);
				}
				else
				{
					UE_LOGF(LogSolaris, Warning, "VNI package `%ls` was not found.", *PackageName);
				}
#endif
			}
		}

		if (!LoadRequests.IsEmpty())
		{
			FlushAsyncLoading(LoadRequests);
		}
#if WITH_VERSE_COMPILER
		if (!BuildRequests.IsEmpty())
		{
			bSuccess &= OnRequestVniJitDelegate.Execute(BuildRequests, Task);
		}
#endif

		const double ElapsedTime = FPlatformTime::Seconds() - StartTime;
		TStringBuilder<0> PackageString;
		const TCHAR* Separator = TEXT("");
		for (const FVniPackageDesc* PackageDesc : PackageDescs)
		{
			PackageString.Appendf(TEXT("%s`%s/%s`"), Separator, PackageDesc->Name.MountPointName, PackageDesc->Name.CppModuleName);
			Separator = TEXT(", ");
		}
		UE_LOGF(LogSolaris, Display, "Verse VNI JIT compile of package(s) %ls finished in %.1f ms: %ls.", *PackageString, ElapsedTime * 1000, bSuccess ? TEXT("SUCCESS") : TEXT("FAILED"));
	}
	else if (Task == IVerseNativeModule::EVniJitTask::ReLink)
	{
#if WITH_VERSE_COMPILER
		OnRequestVniJitDelegate.Execute({}, Task);
#endif
	}
	else
	{
		check(false);
	}
}

void FSolarisModule::PurgeVniPackage(const FVniPackageDesc* VniPackage)
{
	using namespace ::Verse::Names;

	InvalidateCachedAllVersePackages();

	FName PackageName(GetVersePackageNameForVni(
		FStringView(VniPackage->Name.MountPointName), FStringView(VniPackage->Name.CppModuleName)));
	SolRuntime->ReleasePackage({ PackageName });
}

bool FSolarisModule::IsValidVerseDirectory(const FString& DirectoryPath) const
{
	IFileManager& FileManager = IFileManager::Get();
	if (!FileManager.DirectoryExists(*DirectoryPath))
	{
		return false;
	}

	class FIsValidVerseDirectoryVisitor : public IPlatformFile::FDirectoryVisitor
	{
	public:
		FIsValidVerseDirectoryVisitor() : IPlatformFile::FDirectoryVisitor(EDirectoryVisitorFlags::ThreadSafe) { }
		virtual bool Visit(const TCHAR* FilePath, bool bIsDirectory) override
		{
			if (!bIsDirectory)
			{
				const FString Extension = FPaths::GetExtension(FilePath);
				if (!Extension.IsEmpty() && (Extension.Equals(TEXT("verse"), ESearchCase::IgnoreCase) || Extension.Equals(TEXT("vmodule"), ESearchCase::IgnoreCase)))
				{
					return false; // Stop = yes, we found something
				}
			}

			return true; // Continue = no, nothing found so far
		}
	} IsValidVerseDirectoryVisitor;

	return !FileManager.IterateDirectoryRecursively(*DirectoryPath, IsValidVerseDirectoryVisitor);
}

FOnIsExperimentalAllowed& FSolarisModule::OnIsExperimentalAllowed()
{
	return IsExperimentalAllowedDelegate;
};

FOnRequestPluginOverriddenDependencies& FSolarisModule::OnRequestPluginOverriddenDependencies()
{
	return RequestPluginOverriddenDependenciesDelegate;
};

void FSolarisModule::UpdatePluginOverriddenDependencies(const TSharedRef<IPlugin>& Plugin)
{
	// NOTE: This API probably isn't needed anymore.  When we fetch all packages, we will refresh the
	// dependencies for all projects.
	// NOTE: (yiliang.siew) Currently, this is used by UEFN to notify us that we have a plugin that just has had
	// its dependencies updated. If this optional is not set, it means that "no dependencies have been overridden".
	// These are not a statically-known set of dependencies and can change at _any_ time, which is why this exists.
	FVersePluginContentInfo* MountedPlugin = FindMountedPlugin(Plugin);
	if (ensureMsgf(MountedPlugin, TEXT("The plugin: %s was requested to have its dependencies overridden for, but it is not a plugin that contains Verse!"), *Plugin->GetName()))
	{
		RefreshAdditionalOverriddenDependencies(*MountedPlugin);
	}
}

FString FSolarisModule::GetPluginPublishedVerseFilesDir(const TSharedRef<IPlugin>& Plugin) const
{
	FString Dir;
	if (GetPluginPublishedVerseFilesDirDelegate.IsBound())
	{
		Dir = GetPluginPublishedVerseFilesDirDelegate.Execute(Plugin);
	}

	if (Dir.IsEmpty())
	{
		Dir = Plugin->GetBaseDir();
	}
	return Dir;
}

FOnGetPluginPublishedVerseFilesDir& FSolarisModule::OnGetPluginPublishedVerseFilesDir()
{
	return GetPluginPublishedVerseFilesDirDelegate;
}

const FString& FSolarisModule::GetCurrentSessionId()
{
	return CurrentGameSessionId;
}

void FSolarisModule::DeferPluginToHandleWhenGatheringCompletes(const TSharedRef<IPlugin>& Plugin)
{
	bShouldScheduleBuild = true;
	DeferredPluginsToHandle.Emplace(Plugin);
	TryHandlingDeferredPlugins(Plugin.ToSharedPtr());
}

bool FSolarisModule::IsExperimentalAllowed(bool bIsExperimentalPluginVersion, EVerseScope::Type PluginVerseScope) const
{
#if defined(UE_DEFAULT_ALLOW_VERSE_EXPERIMENTAL) && !UE_DEFAULT_ALLOW_VERSE_EXPERIMENTAL
	return
		bIsExperimentalPluginVersion ||
		(PluginVerseScope == uLang::Cases<EVerseScope::PublicUser, EVerseScope::InternalUser>
		 && (IsExperimentalAllowedDelegate.IsBound() ? IsExperimentalAllowedDelegate.Execute() : false));
#else
	return true;
#endif
}

#if WITH_VERSE_COMPILER
void FSolarisModule::GetVersePackages(FVerseProjectContainer& OutPackages, const TFunctionRef<bool(FVersePackageContainer&)>& Filter, const FVerseProjectContainer& InPackagesToRecompile)
{
	TSharedRef<FVersePackages> AllVersePackages = GetAllVersePackages(InPackagesToRecompile);
	for (const FVersePackageDesc& Desc : AllVersePackages->Packages)
	{
		FVersePackageContainer PackageContainer;
		SetPackageDescForUploadFromPackageDesc(PackageContainer, Desc);
		PackageContainer.DirPath = FPaths::ConvertRelativePathToFull(PackageContainer.DirPath);
		if (Filter(PackageContainer))
		{
			OutPackages.Packages.Emplace(MoveTemp(PackageContainer));
		}
	}
}
#endif // WITH_VERSE_COMPILER

IMPLEMENT_MODULE(FSolarisModule, Solaris);
