// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Subsystems/EditorAssetSubsystem.h"

#include "AssetRegistry/IAssetRegistry.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "AssetToolsModule.h"
#include "Editor.h"
#include "Editor/Transactor.h"
#include "EditorScriptingHelpers.h"
#include "FileHelpers.h"
#include "HAL/FileManager.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Misc/EngineBuildSettings.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopedSlowTask.h"
#include "Modules/ModuleManager.h"
#include "ObjectTools.h"
#include "PackageTools.h"
#include "Templates/ValueOrError.h"
#include "UObject/MetaData.h"
#include "UObject/ObjectRedirector.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(EditorAssetSubsystem)

DEFINE_LOG_CATEGORY_STATIC(LogEditorAssetSubsystem, Log, All);

namespace UE::Editor::Private
{
	int32 AllowSavingAssetsDuringPIE = 0;
}

static FAutoConsoleVariableRef CVarAllowSavingAssetsDuringPIE(
	TEXT("Editor.AllowSavingAssetsDuringPIE"),
	UE::Editor::Private::AllowSavingAssetsDuringPIE,
	TEXT("Allow assets to get saved during PIE through the EditorAssetSubsystem. Set to 0 (default) to disable and 1 to enable this option."),
	ECVF_Default
);

namespace UE::EditorAssetUtils
{
static bool EnsureSavingAllowed()
{
	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return false;
	}
	if (UE::Editor::Private::AllowSavingAssetsDuringPIE == 0 && !EditorScriptingHelpers::CheckIfInEditorAndPIE())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("Saving assets is not supported in play mode. Stop the play session and try again, or set the console variable Editor.AllowSavingAssetsDuringPIE to 1."));
		return false;
	}
	return true;
}

// Whether a package's file is still on disk although the asset registry holds nothing in it. This is
// what a delete or rename leaves when it cannot remove the old file (locked by another process, or not
// openable for delete in source control) yet still reports success. A rename that left a redirector is
// not this case: the registry holds the redirector.
static bool IsPackageFileLeftBehind(FName PackageName)
{
	if (!FPackageName::DoesPackageExist(PackageName.ToString()))
	{
		return false;
	}
	TArray<FAssetData> RemainingAssets;
	IAssetRegistry::GetChecked().GetAssetsByPackageName(PackageName, RemainingAssets, /*bIncludeOnlyOnDiskAssets=*/false);
	return RemainingAssets.IsEmpty();
}

// Deletes the objects and checks their package files are gone, naming the assets the delete refused.
// ForceDeleteObjects counts an object as deleted even when its package file could not be removed, so
// check the files too.
static bool DeleteObjectsAndFiles(const TArray<UObject*>& ObjectsToDelete, const TCHAR* Caller)
{
	TArray<FName> PackageNames;
	TArray<TWeakObjectPtr<UObject>> WeakObjectsToDelete;
	for (UObject* Object : ObjectsToDelete)
	{
		if (Object)
		{
			PackageNames.AddUnique(Object->GetPackage()->GetFName());
			WeakObjectsToDelete.Add(Object);
		}
	}

	const bool bShowConfirmation = false;
	if (ObjectTools::ForceDeleteObjects(ObjectsToDelete, bShowConfirmation) != ObjectsToDelete.Num())
	{
		// A deleted asset loses RF_Public, so the input objects that still have it are ones the delete refused. Objects
		// that were never public, and a reloaded editor world, can't be told apart this way, so they go unnamed.
		constexpr int32 MaxNamesToLog = 10;
		TStringBuilder<512> RefusedNames;
		int32 NumRefused = 0;
		for (const TWeakObjectPtr<UObject>& WeakObject : WeakObjectsToDelete)
		{
			if (const UObject* Object = WeakObject.Get(); Object && Object->HasAnyFlags(RF_Public))
			{
				if (NumRefused < MaxNamesToLog)
				{
					RefusedNames << (NumRefused > 0 ? TEXT(", ") : TEXT("")) << TEXT("'") << Object->GetPathName() << TEXT("'");
				}
				++NumRefused;
			}
		}

		if (NumRefused > MaxNamesToLog)
		{
			RefusedNames << TEXT(" (+") << (NumRefused - MaxNamesToLog) << TEXT(" more)");
		}
		if (NumRefused > 0)
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "%ls failed: These assets were not deleted: %ls. An asset can be in use (release any references a script still holds), read-only on disk, open in an editor that could not be closed, or refused by a delete validator; the log above may give the reason.", Caller, RefusedNames.ToString());
		}
		else
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "%ls failed: The delete reported fewer deleted assets than requested, and the ones not deleted could not be identified. This can happen when one of them is the level open in the editor (which may have been deleted anyway) or is not a public asset; check whether each asset still exists.", Caller);
		}
		return false;
	}

	bool bAllFilesRemoved = true;
	for (const FName PackageName : PackageNames)
	{
		if (IsPackageFileLeftBehind(PackageName))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "%ls failed: The file for package '%ls' could not be removed and is still on disk. It may be locked by another process or not openable for delete in source control.", Caller, *PackageName.ToString());
			bAllFilesRemoved = false;
		}
	}
	return bAllFilesRemoved;
}
}

namespace UE::EditorAssetUtils
{
	struct ErrorTag{};
}

template<typename T>
using TError = TValueOrError<UE::EditorAssetUtils::ErrorTag, T>;

namespace UE::EditorAssetUtils
{
static bool EnsureAssetsLoaded()
{
	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return false;
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	if (IAssetRegistry& AssetRegistry = AssetRegistryModule.Get(); AssetRegistry.IsLoadingAssets())
	{
		if (AssetRegistry.IsSearchAsync() && AssetRegistry.IsSearchAllAssets())
		{
			AssetRegistry.WaitForCompletion();
		}
		else
		{
			AssetRegistry.SearchAllAssets(true /* bSynchronousSearch */);
		}
	}
	return true;
}

// A host that doesn't search all assets at startup only knows the paths it has scanned, so a package that is on disk
// but unknown to the registry is scanned when it is first asked for. PackageName is the package to scan; without it,
// the package is taken from the object path, which names an external object's outer package rather than its own.
static FAssetData GetAssetByObjectPath(IAssetRegistry& AssetRegistry, const FString& ObjectPath, const FString& PackageName = FString())
{
	FAssetData AssetData = AssetRegistry.GetAssetByObjectPath(FSoftObjectPath(ObjectPath));
	if (!AssetData.IsValid() && !AssetRegistry.IsSearchAllAssets())
	{
		// The scan finds the package's file from its name, and skips a package that doesn't exist
		AssetRegistry.ScanFilesSynchronous({ PackageName.IsEmpty() ? FPackageName::ObjectPathToPackageName(ObjectPath) : PackageName });
		AssetData = AssetRegistry.GetAssetByObjectPath(FSoftObjectPath(ObjectPath));
	}
	return AssetData;
}

static void ScanUnsearchedPath(IAssetRegistry& AssetRegistry, const FString& PackagePath)
{
	if (!AssetRegistry.IsSearchAllAssets())
	{
		AssetRegistry.ScanPathsSynchronous({ PackagePath });
	}
}

static TValueOrError<FAssetData, FString> FindAssetDataFromAnyPath(const FString& AnyAssetPath)
{
	FString FailureReason;
	FString ObjectPath = EditorScriptingHelpers::ConvertAnyPathToSubObjectPath(AnyAssetPath, FailureReason);
	if (ObjectPath.IsEmpty())
	{
		return MakeError(FailureReason);
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	FAssetData AssetData = GetAssetByObjectPath(AssetRegistryModule.Get(), ObjectPath);
	if (!AssetData.IsValid())
	{
		ObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(AnyAssetPath, FailureReason);
		if (ObjectPath.IsEmpty())
		{
			return MakeError(FailureReason);
		}

		AssetData = GetAssetByObjectPath(AssetRegistryModule.Get(), ObjectPath);
		if (!AssetData.IsValid())
		{
			return MakeError(FString::Printf(TEXT("The AssetData '%s' could not be found in the Asset Registry."), *ObjectPath));
		}
	}
	
	return MakeValue(AssetData);
}

static TValueOrError<UObject*, FString> LoadAssetFromData(const FAssetData& AssetData)
{
	if (!AssetData.IsValid())
	{
		return MakeError("Asset Data is not valid.");
	}

	UObject* FoundObject = AssetData.GetAsset();
	if (!IsValid(FoundObject))
	{
		return MakeError(FString::Printf(TEXT("The asset '%s' exists but was not able to be loaded."), *AssetData.GetObjectPathString()));
	}
	else if (!FoundObject->IsAsset())
	{
		return MakeError(FString::Printf(TEXT("'%s' is not a valid asset."), *AssetData.GetObjectPathString()));
	}
	return MakeValue(FoundObject);
}

static TValueOrError<UObject*, FString> LoadAssetFromPath(const FString& AssetPath)
{
	TValueOrError<FAssetData, FString> AssetDataResult = FindAssetDataFromAnyPath(AssetPath);
	if (AssetDataResult.HasError())
	{
		return MakeError(AssetDataResult.StealError());
	}
	return LoadAssetFromData(AssetDataResult.GetValue());
}

static TError<FString> IsARegisteredAsset(UObject* Object, bool bAllowSkipBrowsableTestForExternalObject = false)
{
	if (!IsValid(Object))
	{
		return MakeError(TEXT("The Asset is not valid."));
	}

	const bool bCanSkipIsBrowsable = bAllowSkipBrowsableTestForExternalObject && Object->IsPackageExternal();
	if (!bCanSkipIsBrowsable && !ObjectTools::IsObjectBrowsable(Object))
	{
		return MakeError(FString::Printf(TEXT("The object '%s' is not an asset."), *Object->GetName()));
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	FAssetData AssetData = GetAssetByObjectPath(AssetRegistryModule.Get(), Object->GetPathName(), Object->GetPackage()->GetName());
	if (!AssetData.IsValid())
	{
		return MakeError(FString::Printf(TEXT("The AssetData '%s' could not be found in the Asset Registry."), *Object->GetPathName()));
	}

	return MakeValue();
}

static TError<FString> EnumerateAssetsInDirectory(const FString& AnyPathDirectoryPath, bool bRecursive, TArray<FAssetData>& OutResult, FString& OutDirectoryPath)
{
	OutResult.Reset();
	OutDirectoryPath.Reset();

	FString FailureReason;
	OutDirectoryPath = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(AnyPathDirectoryPath, FailureReason);
	if (OutDirectoryPath.IsEmpty())
	{
		return MakeError(FailureReason);
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	ScanUnsearchedPath(AssetRegistryModule.Get(), OutDirectoryPath);
	if (!AssetRegistryModule.Get().GetAssetsByPath(*OutDirectoryPath, OutResult, bRecursive))
	{
		return MakeError(FString::Printf(TEXT("Could not get assets from path '%s'"), *OutDirectoryPath));
	}
	
	return MakeValue();
}

enum class EPackageEnumerationFilter
{
	NoFilter,
	OnlyDirty
};

static TError<FString> EnumeratePackagesInDirectory(const FString& AnyDirectoryPath, EPackageEnumerationFilter EnumerationFilter, bool bRecursive, TArray<UPackage*>& OutResult)
{
	FString ValidDirectoryPath;
	TArray<FAssetData> Assets;
	if (TError<FString> Result = EnumerateAssetsInDirectory(AnyDirectoryPath, bRecursive, Assets, ValidDirectoryPath); Result.HasError())
	{
		return Result;
	}

	if (EnumerationFilter == EPackageEnumerationFilter::OnlyDirty)
	{
		for (const FAssetData& AssetData : Assets)
		{
			// Can't be dirty if not loaded
			if (AssetData.IsAssetLoaded())
			{
				if (UPackage* Package = AssetData.GetPackage(); Package && Package->IsDirty())
				{
					Package->FullyLoad();
					OutResult.AddUnique(Package);
				}
			}
		}
	}
	else
	{
		// load all assets
		for (const FAssetData& AssetData : Assets)
		{
			if (UPackage* Package = AssetData.GetPackage())
			{
				Package->FullyLoad();
				OutResult.AddUnique(Package);
			}
		}
	}
	return MakeValue();
}

struct FDirectoryRenamePaths
{
	FString SourceDirectoryPath;
	FString SourceFilePath;
	FString DestinationDirectoryPath;
	FString DestinationFilePath;
};

static TValueOrError<FDirectoryRenamePaths, FString> GetDirectoryRenamePaths(const FString& SourceDirectoryPath, const FString& DestinationDirectoryPath)
{
	FDirectoryRenamePaths Paths;
	FString FailureReason;
	Paths.SourceDirectoryPath = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(SourceDirectoryPath, FailureReason);
	if (Paths.SourceDirectoryPath.IsEmpty())
	{
		return MakeError(FString::Printf(TEXT("Failed to convert the source path. %s"), *FailureReason));
	}
	// A trailing slash would put a double slash, or no slash, in the path of every asset moved.
	Paths.SourceDirectoryPath.RemoveFromEnd(TEXT("/"));

	Paths.SourceFilePath = FPaths::ConvertRelativePathToFull(UPackageTools::PackageNameToFilename(Paths.SourceDirectoryPath));
	if (Paths.SourceFilePath.IsEmpty())
	{
		return MakeError(FString::Printf(TEXT("Failed to convert the source path '%s' to a full path."), *Paths.SourceDirectoryPath));
	}

	Paths.DestinationDirectoryPath = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(DestinationDirectoryPath, FailureReason);
	if (Paths.DestinationDirectoryPath.IsEmpty())
	{
		return MakeError(FString::Printf(TEXT("Failed to convert the destination path. %s"), *FailureReason));
	}
	Paths.DestinationDirectoryPath.RemoveFromEnd(TEXT("/"));

	Paths.DestinationFilePath = FPaths::ConvertRelativePathToFull(UPackageTools::PackageNameToFilename(Paths.DestinationDirectoryPath));
	if (Paths.DestinationFilePath.IsEmpty())
	{
		return MakeError(FString::Printf(TEXT("Failed to convert the destination path '%s' to a full path."), *Paths.DestinationDirectoryPath));
	}
	
	return MakeValue(Paths);
}

static TError<FString> SetupDirectoryRename(const FDirectoryRenamePaths& Paths)
{
	// If the source directory doesn't exist on disk then it can't be operated on
	if (!IFileManager::Get().DirectoryExists(*Paths.SourceFilePath))
	{
		return MakeError(FString::Printf(TEXT("The source directory '%s' does not exist on disk."), *Paths.SourceFilePath));
	}

	// Create the destination directory if it doesn't already exist
	if (!IFileManager::Get().DirectoryExists(*Paths.DestinationFilePath))
	{
		const bool bTree = true;
		if (!IFileManager::Get().MakeDirectory(*Paths.DestinationFilePath, bTree))
		{
			return MakeError(FString::Printf(TEXT("The destination directory '%s' could not be created."), *Paths.DestinationFilePath));
		}
	}

	return MakeValue();
}

struct FDirectoryRenameAssetPaths
{
	TArray<FAssetData> SourceDirectoryAssetDatas;
	TArray<FString> DestinationDirectoryAssetPaths;
};

static TValueOrError<FDirectoryRenameAssetPaths, FString> GetDirectoryRenameAssetPaths(const FDirectoryRenamePaths& Paths)
{
	FDirectoryRenameAssetPaths AssetPaths;
	
	// Load all assets the directory contains
	// Because we want to rename a directory, we can't rename any files that can't be deleted
	FString OutPath;
	if (TError<FString> Result = EnumerateAssetsInDirectory(Paths.SourceDirectoryPath, true, AssetPaths.SourceDirectoryAssetDatas, OutPath); Result.HasError())
	{
		return MakeError(Result.StealError());
	}
	
	for (const FAssetData& AssetData : AssetPaths.SourceDirectoryAssetDatas)
	{
		FString PackageName = AssetData.PackageName.ToString();
		FString LongPackagePath = FPackageName::GetLongPackagePath(PackageName);

		// Remove source from the object name
		LongPackagePath.MidInline(Paths.SourceDirectoryPath.Len(), MAX_int32, EAllowShrinking::No);

		// Create AssetPath /Game/MyFolder/MyAsset.MyAsset
		FString NewAssetPackageName;
		if (LongPackagePath.IsEmpty())
		{
			NewAssetPackageName = FString::Printf(TEXT("%s/%s.%s"), *Paths.DestinationDirectoryPath, *AssetData.AssetName.ToString(), *AssetData.AssetName.ToString());
		}
		else
		{
			NewAssetPackageName = FString::Printf(TEXT("%s%s/%s.%s"), *Paths.DestinationDirectoryPath, *LongPackagePath, *AssetData.AssetName.ToString(), *AssetData.AssetName.ToString());
		}

		FString FailureReason;
		if (!EditorScriptingHelpers::IsAValidPathForCreateNewAsset(NewAssetPackageName, FailureReason))
		{
			return MakeError(FString::Printf(TEXT("Failed to validate the destination for asset '%s'. %s"), *AssetData.AssetName.ToString(), *FailureReason));
		}
		
		if (FPackageName::DoesPackageExist(NewAssetPackageName))
		{
			return MakeError(FString::Printf(TEXT("Failed to validate the destination for asset '%s'. There's already an asset at the destination."), *NewAssetPackageName));
		}

		// Keep AssetPath /Game/MyFolder
		AssetPaths.DestinationDirectoryAssetPaths.Add(NewAssetPackageName);
	}
	return MakeValue(AssetPaths);
}

template<typename TLessThan>
static void SortAssets(
	TArray<FAssetData>& Assets,
	TLessThan&& Predicate,
	EEditorAssetSortOrder SortOrder
)
{
	switch (SortOrder)
	{
	case EEditorAssetSortOrder::Ascending: Assets.Sort(Predicate); break;
	case EEditorAssetSortOrder::Descending:
		Assets.Sort([&Predicate](const FAssetData& Left, const FAssetData& Right)
		{
			return Predicate(Right, Left);
		});
		break;
	default: checkNoEntry(); break;
	}
}

template<typename TType>
static bool Sort(
	TArray<FAssetData>& Assets,
	FName MetaDataTag,
	TFunctionRef<bool(const FString& TagType, TType& Converted)> Converter,
	EEditorAssetSortOrder SortOrder
	)
{
	TMap<FSoftObjectPath, TType> MetaData;
	MetaData.Reserve(Assets.Num());

	for (const FAssetData& AssetData : Assets)
	{
		const FAssetTagValueRef Value = AssetData.TagsAndValues.FindTag(MetaDataTag);
		TType AssetTagValue;
		if (Value.IsSet() && Converter(Value.GetValue(), AssetTagValue))
		{
			MetaData.Add(AssetData.GetSoftObjectPath(), AssetTagValue);
		}
		else
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "Not all assets have the tag '%ls'", *MetaDataTag.ToString());
			return false;
		}
	}

	SortAssets(Assets, [&MetaData](const FAssetData& Left, const FAssetData& Right)
	{
		return MetaData[Left.GetSoftObjectPath()] <= MetaData[Right.GetSoftObjectPath()]; 
	}, SortOrder);
	return true;
}
}

UEditorAssetSubsystem::UEditorAssetSubsystem()
{
}

void UEditorAssetSubsystem::Initialize(FSubsystemCollectionBase& Collection)
{
	OnExtractAssetFromFile.AddUObject(this, &UEditorAssetSubsystem::CallOnExtractAssetFromFileDynamicArray);
	FCoreUObjectDelegates::OnObjectPreSave.AddUObject(this, &UEditorAssetSubsystem::AddSaveTags);
}

void UEditorAssetSubsystem::Deinitialize()
{
	OnExtractAssetFromFile.RemoveAll(this);
	FCoreUObjectDelegates::OnObjectPreSave.RemoveAll(this);
	AddSaveTagsRegistrationsByClass.Empty();
}

// Load operations

// A wrapper around
//unreal.AssetRegistryHelpers.get_asset(unreal.AssetRegistryHelpers.get_asset_registry().get_asset_by_object_path("/Game/NewDataTable.NewDataTable"))
UObject* UEditorAssetSubsystem::LoadAsset(const FString& AssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return nullptr;
	}
	
	TValueOrError<UObject*, FString> LoadedAssetResult = UE::EditorAssetUtils::LoadAssetFromPath(AssetPath);
	if (LoadedAssetResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "LoadAsset failed: %ls", *LoadedAssetResult.GetError());
		return nullptr;
	}
	return LoadedAssetResult.GetValue();
}

UClass* UEditorAssetSubsystem::LoadBlueprintClass(const FString& AssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return nullptr;
	}

	TValueOrError<UObject*, FString> LoadedAssetResult = UE::EditorAssetUtils::LoadAssetFromPath(AssetPath);
	if (LoadedAssetResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "LoadBlueprintClass failed: %ls", *LoadedAssetResult.GetError());
		return nullptr;
	}

	UBlueprint* Blueprint = Cast<UBlueprint>(LoadedAssetResult.GetValue());
	if (!Blueprint)
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "LoadBlueprintClass failed: The asset is not a Blueprint.");
		return nullptr;
	}
	return Blueprint->GeneratedClass.Get();
}

UObject* UEditorAssetSubsystem::FollowRedirects(UObject* LoadedAsset)
{
	while (UObjectRedirector* Redirector = Cast<UObjectRedirector>(LoadedAsset))
	{
		LoadedAsset = Redirector->DestinationObject;
	}
	return LoadedAsset;
}

FString UEditorAssetSubsystem::GetPathNameForLoadedAsset(UObject* LoadedAsset)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return FString();
	}
	
	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(LoadedAsset, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "GetPathNameForLoadedAsset failed: %ls", *Result.GetError());
	}
	return LoadedAsset->GetPathName();
}

FAssetData UEditorAssetSubsystem::FindAssetData(const FString& AssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;
	
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return FAssetData();
	}

	auto AssetDataResult = UE::EditorAssetUtils::FindAssetDataFromAnyPath(AssetPath);
	if (AssetDataResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "FindAssetData failed: %ls", *AssetDataResult.GetError());
		return FAssetData();
	}
	return AssetDataResult.GetValue();
}

bool UEditorAssetSubsystem::DoesAssetExist(const FString& AssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	FString ObjectPath = EditorScriptingHelpers::ConvertAnyPathToSubObjectPath(AssetPath, FailureReason);
	if (ObjectPath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DoesAssetExist failed: %ls", *FailureReason);
		return false;
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	FAssetData AssetData = UE::EditorAssetUtils::GetAssetByObjectPath(AssetRegistryModule.Get(), ObjectPath);
	if (!AssetData.IsValid())
	{
		ObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(AssetPath, FailureReason);
		if (ObjectPath.IsEmpty())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DoesAssetExist failed: %ls", *FailureReason);
			return false;
		}

		AssetData = UE::EditorAssetUtils::GetAssetByObjectPath(AssetRegistryModule.Get(), ObjectPath);
		if (!AssetData.IsValid())
		{
			return false;
		}
	}

	return true;
}

bool UEditorAssetSubsystem::DoAssetsExist(const TArray<FString>& AssetPaths)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");

	for (const FString& Path : AssetPaths)
	{
		FString ObjectPath = EditorScriptingHelpers::ConvertAnyPathToSubObjectPath(Path, FailureReason);
		if (ObjectPath.IsEmpty())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DoAssetsExist failed: %ls", *FailureReason);
			return false;
		}

		FAssetData AssetData = UE::EditorAssetUtils::GetAssetByObjectPath(AssetRegistryModule.Get(), ObjectPath);
		if (!AssetData.IsValid())
		{
			ObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(Path, FailureReason);
			if (ObjectPath.IsEmpty())
			{
				UE_LOGF(LogEditorAssetSubsystem, Error, "DoAssetsExist failed: %ls", *FailureReason);
				return false;
			}

			AssetData = UE::EditorAssetUtils::GetAssetByObjectPath(AssetRegistryModule.Get(), ObjectPath);
			if (!AssetData.IsValid())
			{
				return false;
			}
		}
	}
	return true;
}

TArray<FString> UEditorAssetSubsystem::FindPackageReferencersForAsset(const FString& AnyAssetPath, bool bLoadAssetsToConfirm)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	TArray<FString> Result;
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return Result;
	}

	FString FailureReason;
	FString AssetPath = EditorScriptingHelpers::ConvertAnyPathToSubObjectPath(AnyAssetPath, FailureReason);
	if (AssetPath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "FindAssetPackageReferencers failed: %ls", *FailureReason);
		return Result;
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	FAssetData AssetData = AssetRegistryModule.Get().GetAssetByObjectPath(FSoftObjectPath(AnyAssetPath));
	if (!AssetData.IsValid())
	{
		FString ObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(AnyAssetPath, FailureReason);
		if (ObjectPath.IsEmpty())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "FindAssetPackageReferencers failed: %ls", *FailureReason);
			return Result;
		}
	}

	// Find the reference in packages. Load them to confirm the reference.
	TArray<FName> PackageReferencers;
	AssetRegistryModule.Get().GetReferencers(*FPackageName::ObjectPathToPackageName(AssetPath), PackageReferencers, UE::AssetRegistry::EDependencyCategory::Package);

	if (bLoadAssetsToConfirm)
	{
		// Load the asset to confirm 
		TValueOrError<UObject*, FString> LoadedAssetResult = UE::EditorAssetUtils::LoadAssetFromPath(AssetPath);
		if (LoadedAssetResult.HasError())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "FindAssetPackageReferencers failed: Could not load asset. %ls", *LoadedAssetResult.GetError());
			return Result;
		}

		// Load the asset referencers to confirm 
		for (FName Referencer : PackageReferencers)
		{
			TValueOrError<UObject*, FString> ReferencerAssetResult = UE::EditorAssetUtils::LoadAssetFromPath(Referencer.ToString());
			if (ReferencerAssetResult.HasError())
			{
				UE_LOGF(LogEditorAssetSubsystem, Warning, "FindAssetPackageReferencers: Not able to confirm reference: %ls", *ReferencerAssetResult.GetError());
				// Add it to the list anyway
				Result.AddUnique(Referencer.ToString());
			}
		}

		// Check what we have in memory (but not in undo memory)
		FReferencerInformationList MemoryReferences;
		{
			if (GEditor && GEditor->Trans)
			{
				GEditor->Trans->DisableObjectSerialization();
			}
			IsReferenced(LoadedAssetResult.GetValue(), GARBAGE_COLLECTION_KEEPFLAGS, EInternalObjectFlags_GarbageCollectionKeepFlags, true, &MemoryReferences);
			if (GEditor && GEditor->Trans)
			{
				GEditor->Trans->EnableObjectSerialization();
			}
		}

		// Check if any references are in the list. Only confirm if the package is referencing it. An inner object of the asset could reference it.
		TArray<FName> ConfirmedReferencers;
		ConfirmedReferencers.Reserve(PackageReferencers.Num());

		for (const FReferencerInformation& RefInfo : MemoryReferences.InternalReferences)
		{
			FName PackageName = RefInfo.Referencer->GetPackage()->GetFName();
			if (PackageReferencers.Contains(PackageName))
			{
				ConfirmedReferencers.AddUnique(PackageName);
			}
		}
		for (const FReferencerInformation& RefInfo : MemoryReferences.ExternalReferences)
		{
			FName PackageName = RefInfo.Referencer->GetPackage()->GetFName();
			if (PackageReferencers.Contains(PackageName))
			{
				ConfirmedReferencers.AddUnique(PackageName);
			}
		}
		
		PackageReferencers.Empty();
		PackageReferencers = MoveTemp(ConfirmedReferencers);
	}

	// Copy the list. Result may already have Map packages.
	Result.Reserve(PackageReferencers.Num());
	for (FName PackagePath : PackageReferencers)
	{
		Result.Add(PackagePath.ToString());
	}

	return Result;
}

bool UEditorAssetSubsystem::ConsolidateAssets(UObject* AssetToConsolidateTo, const TArray<UObject*>& AssetsToConsolidate)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	if (AssetsToConsolidate.Num() == 0)
	{
		UE_LOGF(LogEditorAssetSubsystem, Warning, "ConsolidateAssets: No assets to consolidate.");
		return false;
	}
	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(AssetToConsolidateTo); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "ConsolidateAssets failed: Asset to consolidate to is not registered. %ls", *Result.GetError());
		return false;
	}

	TArray<UObject*> ToConsolidationObjects;
	ToConsolidationObjects.Reserve(AssetsToConsolidate.Num());
	for (UObject* Object : AssetsToConsolidate)
	{
		if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(Object); Result.HasError())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "ConsolidateAssets failed: Asset '%ls' to consolidate is not registered. %ls", *Object->GetName(), *Result.GetError());
			return false;
		}
		if (AssetToConsolidateTo->GetClass() != Object->GetClass())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "ConsolidateAssets failed: The asset '%ls' doesn't have the same class as the AssetToConsolidateTo.", *Object->GetName());
			return false;
		}
		ToConsolidationObjects.Add(Object);
	}

	// Perform the object consolidation
	const bool bShowDeleteConfirmation = false;
	ObjectTools::FConsolidationResults ConsResults = ObjectTools::ConsolidateObjects(AssetToConsolidateTo, ToConsolidationObjects, bShowDeleteConfirmation);

	// If the consolidation went off successfully with no failed objects
	if (ConsResults.DirtiedPackages.Num() > 0 && ConsResults.FailedConsolidationObjs.Num() == 0)
	{
		const bool bOnlyIfIsDirty = false;
		UEditorLoadingAndSavingUtils::SavePackages(ObjectPtrDecay(ConsResults.DirtiedPackages), bOnlyIfIsDirty);
	}
	// If the consolidation resulted in failed (partially consolidated) objects, do not save, and inform the user no save attempt was made
	else if (ConsResults.FailedConsolidationObjs.Num() > 0)
	{
		UE_LOGF(LogEditorAssetSubsystem, Warning, "ConsolidateAssets: Not all objects could be consolidated, no save has occurred");
		return false;
	}

	return true;
}

TArray<FString> UEditorAssetSubsystem::FixupRedirectors(const TArray<FString>& RedirectorPaths, bool bDeleteRedirectors)
{
	// Runs unattended so the engine's redirector-fixup report modal is suppressed; a scripted caller
	// has no UI to service it.
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	// Guard first, like the other entry points in this subsystem: the fixup loads packages and saves
	// referencers, which must not happen outside the editor or during PIE. Echo the inputs back as
	// unfixed rather than returning empty: nothing was fixed up, and an empty result would be
	// indistinguishable from success and let a caller delete still-referenced redirectors.
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return RedirectorPaths;
	}

	// Load each path. Load generically with LOAD_NoRedirects (a normal load would follow a redirector to
	// its target) so a genuine load failure can be told apart from a path that is simply not a redirector.
	// A path that cannot be resolved or loaded is reported as not fixed up rather than silently dropped,
	// or a still-referenced redirector could be deleted with its referencers left dangling.
	//
	// Capture each redirector's path string now, while it is freshly loaded and alive. The fixup below
	// loads and unloads packages (which can trigger garbage collection) and deletes the fixed-up
	// redirectors, so afterwards the pointers are used only as map keys (identity), never dereferenced.
	TArray<UObjectRedirector*> Redirectors;
	TMap<UObjectRedirector*, FString> PathByRedirector;
	TArray<FString> Unfixed;
	for (const FString& Path : RedirectorPaths)
	{
		FString FailureReason;
		const FString ObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(Path, FailureReason);
		if (ObjectPath.IsEmpty())
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "FixupRedirectors: '%ls' could not be resolved to an asset and is reported as not fixed up. %ls", *Path, *FailureReason);
			Unfixed.Add(Path);
			continue;
		}
		UObject* Object = LoadObject<UObject>(nullptr, *ObjectPath, nullptr, LOAD_NoRedirects);
		if (!Object)
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "FixupRedirectors: '%ls' could not be loaded and is reported as not fixed up.", *Path);
			Unfixed.Add(ObjectPath);
		}
		else if (UObjectRedirector* Redirector = Cast<UObjectRedirector>(Object))
		{
			if (!PathByRedirector.Contains(Redirector))
			{
				Redirectors.Add(Redirector);
				PathByRedirector.Add(Redirector, FSoftObjectPath(Redirector).ToString());
			}
		}
		// A path that loads but is not a redirector has nothing to fix up.
	}

	if (!Redirectors.IsEmpty())
	{
		// FixupReferencersForScript runs without any interactive UI and authoritatively reports the
		// redirectors it could not fully fix up. An unset result means it could not run at all (e.g.
		// source control was unavailable) and none of the inputs were fixed up.
		const TOptional<TArray<UObjectRedirector*>> FixupResult = FModuleManager::LoadModuleChecked<FAssetToolsModule>(TEXT("AssetTools"))
			.Get().FixupReferencersForScript(Redirectors, bDeleteRedirectors);
		const TArray<UObjectRedirector*>& Failed = FixupResult.IsSet() ? FixupResult.GetValue() : Redirectors;
		Unfixed.Reserve(Unfixed.Num() + Failed.Num());
		for (UObjectRedirector* Redirector : Failed)
		{
			if (const FString* CapturedPath = PathByRedirector.Find(Redirector))
			{
				Unfixed.Add(*CapturedPath);
			}
		}
	}

	return Unfixed;
}

// Delete operations

bool UEditorAssetSubsystem::DeleteLoadedAsset(UObject* AssetToDelete)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(AssetToDelete, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DeleteLoadedAsset failed: Asset is not registered. %ls", *Result.GetError());
		return false;
	}

	TArray<UObject*> AssetsToDelete;
	AssetsToDelete.Add(AssetToDelete);
	return UE::EditorAssetUtils::DeleteObjectsAndFiles(AssetsToDelete, TEXT("DeleteLoadedAsset"));
}

bool UEditorAssetSubsystem::DeleteLoadedAssets(const TArray<UObject*>& AssetsToDelete)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	for (UObject* Asset : AssetsToDelete)
	{
		if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(Asset, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "DeleteLoadedAssets failed: An asset is not registered. %ls", *Result.GetError());
			return false;
		}
	}
	
	return UE::EditorAssetUtils::DeleteObjectsAndFiles(AssetsToDelete, TEXT("DeleteLoadedAssets"));
}

bool UEditorAssetSubsystem::DeleteAsset(const FString& AssetPathToDelete)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	TValueOrError<UObject*, FString> AssetToDeleteResult = UE::EditorAssetUtils::LoadAssetFromPath(AssetPathToDelete);
	if (AssetToDeleteResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DeleteAsset failed: Could not find the source asset. %ls", *AssetToDeleteResult.GetError());
		return false;
	}

	TArray<UObject*> AssetsToDelete;
	AssetsToDelete.Add(AssetToDeleteResult.GetValue());
	return UE::EditorAssetUtils::DeleteObjectsAndFiles(AssetsToDelete, TEXT("DeleteAsset"));
}

bool UEditorAssetSubsystem::DeleteDirectory(const FString& DirectoryPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	FString ValidDirectoryPath = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(DirectoryPath, FailureReason);
	if (ValidDirectoryPath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DeleteDirectory failed: Could not convert the path. %ls", *FailureReason);
		return false;
	}

	FString FilePath = FPaths::ConvertRelativePathToFull(UPackageTools::PackageNameToFilename(ValidDirectoryPath + TEXT("/")));
	if (FilePath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DeleteDirectory failed: Could not convert the path '%ls' to a full path.", *ValidDirectoryPath);
		return false;
	}

	TArray<FAssetData> AssetDatas;
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	UE::EditorAssetUtils::ScanUnsearchedPath(AssetRegistryModule.Get(), ValidDirectoryPath);
	if (!AssetRegistryModule.Get().GetAssetsByPath(*ValidDirectoryPath, AssetDatas, true))
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DeleteDirectory failed: Could not get asset data for the directory '%ls'", *ValidDirectoryPath);
		return false;
	}

	// Load all assets
	TArray<UObject*> LoadedAssets;
	LoadedAssets.Reserve(AssetDatas.Num());
	for (const FAssetData& AssetData : AssetDatas)
	{
		TValueOrError<UObject*, FString> LoadedObjectResult = UE::EditorAssetUtils::LoadAssetFromData(AssetData);
		if (LoadedObjectResult.HasError())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DeleteDirectory failed: Some assets couldn't be loaded. %ls", *LoadedObjectResult.GetError());
			return false;
		}
		LoadedAssets.Add(LoadedObjectResult.GetValue());
	}

	if (!UE::EditorAssetUtils::DeleteObjectsAndFiles(LoadedAssets, TEXT("DeleteDirectory")))
	{
		return false;
	}

	// Remove the path from the Asset Registry
	if (!AssetRegistryModule.Get().RemovePath(ValidDirectoryPath))
	{
		UE_LOGF(LogEditorAssetSubsystem, Warning, "DeleteDirectory: Could not remove the directory from the Asset Registry.");
	}

	// Delete the directory from the drive
	if (!ObjectTools::DeleteEmptyFolderFromDisk(ValidDirectoryPath))
	{
		UE_LOGF(LogEditorAssetSubsystem, Warning, "DeleteDirectory: Could not remove the directory but its contained assets have been removed.");
		return false;
	}

	return true;
}

// Duplicate operations

namespace UE::EditorAssetUtils
{
	UObject* DuplicateAsset(UObject* SourceObject, const FString& DestinationAssetPath)
	{
		check(SourceObject);
		if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
		{
			return nullptr;
		}

		FString FailureReason;
		FString DestinationObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(DestinationAssetPath, FailureReason);
		if (DestinationObjectPath.IsEmpty())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateAsset failed: The destination asset path '%ls' is not valid. %ls", *DestinationAssetPath, *FailureReason);
			return nullptr;
		}

		if (!EditorScriptingHelpers::IsAValidPathForCreateNewAsset(DestinationObjectPath, FailureReason))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateAsset failed: The destination path '%ls' is not valid. %ls", *DestinationObjectPath, *FailureReason);
			return nullptr;
		}

		// No current name: a copy is a new asset, so it needs an allowed name even if it keeps the source's.
		if (!EditorScriptingHelpers::IsAllowedNewAssetName(DestinationObjectPath, FailureReason))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateAsset failed: The destination name '%ls' is not allowed. %ls", *DestinationObjectPath, *FailureReason);
			return nullptr;
		}

		// when IAssetTools::DuplicateAsset fails, it opens a modal, so check beforehand
		if (FPackageName::DoesPackageExist(DestinationObjectPath))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateAsset failed: The asset at the path '%ls' already exists.", *DestinationObjectPath);
			return nullptr;
		}

		FString DestinationLongPackagePath = FPackageName::GetLongPackagePath(DestinationObjectPath);
		FString DestinationObjectName = FPackageName::ObjectPathToObjectName(DestinationObjectPath);

		// duplicate asset
		FAssetToolsModule& Module = FModuleManager::GetModuleChecked<FAssetToolsModule>("AssetTools");
		UObject* DuplicatedAsset = Module.Get().DuplicateAsset(DestinationObjectName, DestinationLongPackagePath, SourceObject);

		return DuplicatedAsset;
	}
}

UObject* UEditorAssetSubsystem::DuplicateLoadedAsset(UObject* SourceAsset, const FString& DestinationAssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	FString FailureReason;

	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(SourceAsset); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateAsset failed: Asset is not registered. %ls", *Result.GetError());
		return nullptr;
	}

	return UE::EditorAssetUtils::DuplicateAsset(SourceAsset, DestinationAssetPath);
}

UObject* UEditorAssetSubsystem::DuplicateAsset(const FString& SourceAssetPath, const FString& DestinationAssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	FString FailureReason;
	
	TValueOrError<UObject*, FString> SourceObjectResult = UE::EditorAssetUtils::LoadAssetFromPath(SourceAssetPath);
	if (SourceObjectResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateAsset failed: Could not find the source asset. %ls", *SourceObjectResult.GetError());
		return nullptr;
	}

	return UE::EditorAssetUtils::DuplicateAsset(SourceObjectResult.GetValue(), DestinationAssetPath);
}

bool UEditorAssetSubsystem::DuplicateDirectory(const FString& SourceDirectoryPath, const FString& DestinationDirectoryPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	TValueOrError<UE::EditorAssetUtils::FDirectoryRenamePaths, FString> PathsResult = UE::EditorAssetUtils::GetDirectoryRenamePaths(SourceDirectoryPath, DestinationDirectoryPath);
	if (PathsResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateDirectory failed: Could not duplicate directory. %ls", *PathsResult.GetError());
		return false;
	}
	if (TError<FString> Result = UE::EditorAssetUtils::SetupDirectoryRename(PathsResult.GetValue()); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateDirectory failed: Could not duplicate directory. %ls", *Result.GetError());
		return false;
	}
	TValueOrError<UE::EditorAssetUtils::FDirectoryRenameAssetPaths, FString> AssetPathsResult = UE::EditorAssetUtils::GetDirectoryRenameAssetPaths(PathsResult.GetValue());
	if (AssetPathsResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DuplicateDirectory failed: Could not duplicate directory. %ls", *AssetPathsResult.GetError());
        return false;
	}

	// Prepare data
	bool bHaveAFailedAsset = false;
	UE::EditorAssetUtils::FDirectoryRenameAssetPaths& AssetPaths = AssetPathsResult.GetValue();
	if (AssetPaths.SourceDirectoryAssetDatas.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Log, "DuplicateDirectory: No assets to duplicate.");
	}
	
	FAssetToolsModule& Module = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools");
	for (int32 Index = 0; Index < AssetPaths.SourceDirectoryAssetDatas.Num(); ++Index)
	{
		UObject* DuplicatedAsset = Module.Get().DuplicateAsset(AssetPaths.SourceDirectoryAssetDatas[Index].AssetName.ToString(), FPackageName::GetLongPackagePath(AssetPaths.DestinationDirectoryAssetPaths[Index]), AssetPaths.SourceDirectoryAssetDatas[Index].GetAsset());
		if (DuplicatedAsset == nullptr)
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "DuplicateDirectory failed: Could not duplicate object '%ls'", *AssetPaths.SourceDirectoryAssetDatas[Index].GetObjectPathString());
			bHaveAFailedAsset = true;
		}
	}

	// Make sure the Asset Registry knows about the new directory
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	AssetRegistryModule.Get().AddPath(PathsResult.GetValue().DestinationDirectoryPath);

	return !bHaveAFailedAsset;
}

// Rename operations

namespace UE::EditorAssetUtils
{
	bool RenameLoadedAsset(UObject* SourceObject, const FString& DestinationAssetPath)
	{
		check(SourceObject);
		if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
		{
			return false;
		}

		FString FailureReason;
		FString DestinationObjectPath = EditorScriptingHelpers::ConvertAnyPathToObjectPath(DestinationAssetPath, FailureReason);
		if (DestinationObjectPath.IsEmpty())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: The destination asset path '%ls' is not valid. %ls", *DestinationAssetPath, *FailureReason);
			return false;
		}

		if (!EditorScriptingHelpers::IsAValidPathForCreateNewAsset(DestinationObjectPath, FailureReason))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: The destination path '%ls' is not valid. %ls", *DestinationObjectPath, *FailureReason);
			return false;
		}

		if (!EditorScriptingHelpers::IsAllowedNewAssetName(DestinationObjectPath, FailureReason, SourceObject->GetName()))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: The destination name '%ls' is not allowed. %ls", *DestinationObjectPath, *FailureReason);
			return false;
		}

		// IAssetTools::Rename will do this check, but will suggest another location via a modal
		if (FPackageName::DoesPackageExist(DestinationObjectPath))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: The destination path '%ls' already exists.", *DestinationAssetPath);
			return false;
		}

		FString DestinationLongPackagePath = FPackageName::GetLongPackagePath(DestinationObjectPath);
		FString DestinationObjectName = FPackageName::ObjectPathToObjectName(DestinationObjectPath);

		// rename asset
		TArray<FAssetRenameData> AssetToRename;
		AssetToRename.Add(FAssetRenameData(SourceObject, DestinationLongPackagePath, DestinationObjectName));

		const FName SourcePackageName = SourceObject->GetPackage()->GetFName();

		FAssetToolsModule& Module = FModuleManager::GetModuleChecked<FAssetToolsModule>("AssetTools");
		if (!Module.Get().RenameAssets(AssetToRename))
		{
			return false;
		}

		// RenameAssets reports success even when it could not remove the old file.
		if (IsPackageFileLeftBehind(SourcePackageName))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: The asset was renamed but the file for package '%ls' could not be removed and is still on disk. It may be locked by another process or not openable for delete in source control.", *SourcePackageName.ToString());
			return false;
		}
		return true;
	}
}

bool UEditorAssetSubsystem::RenameLoadedAsset(UObject* SourceAsset, const FString& DestinationAssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	FString FailureReason;
	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(SourceAsset); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: Asset is not registered. %ls", *Result.GetError());
		return false;
	}

	return UE::EditorAssetUtils::RenameLoadedAsset(SourceAsset, DestinationAssetPath);
}

bool UEditorAssetSubsystem::RenameAsset(const FString& SourceAssetPath, const FString& DestinationAssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;
	
	TValueOrError<UObject*, FString> SourceObjectResult = UE::EditorAssetUtils::LoadAssetFromPath(SourceAssetPath);
	if (SourceObjectResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RenameAsset failed: Could not find the source asset. %ls", *SourceObjectResult.GetError());
		return false;
	}

	return UE::EditorAssetUtils::RenameLoadedAsset(SourceObjectResult.GetValue(), DestinationAssetPath);
}

bool UEditorAssetSubsystem::RenameDirectory(const FString& SourceDirectoryPath, const FString& DestinationDirectoryPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	TValueOrError<UE::EditorAssetUtils::FDirectoryRenamePaths, FString> PathsResult = UE::EditorAssetUtils::GetDirectoryRenamePaths(SourceDirectoryPath, DestinationDirectoryPath);
	if (PathsResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RenameDirectory failed: Could not rename directory. %ls", *PathsResult.GetError());
		return false;
	}
	if (TError<FString> Result = UE::EditorAssetUtils::SetupDirectoryRename(PathsResult.GetValue()); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RenameDirectory failed: Could not rename directory. %ls", *Result.GetError());
		return false;
	}
	TValueOrError<UE::EditorAssetUtils::FDirectoryRenameAssetPaths, FString> AssetPathsResult = UE::EditorAssetUtils::GetDirectoryRenameAssetPaths(PathsResult.GetValue());
	if (AssetPathsResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RenameDirectory failed: Could not rename directory. %ls", *AssetPathsResult.GetError());
		return false;
	}

	// Prepare data
	if (AssetPathsResult.GetValue().SourceDirectoryAssetDatas.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Log, "RenameDirectory. No assets to rename.");
	}
	
	const int32 NumAssetsToRename = AssetPathsResult.GetValue().SourceDirectoryAssetDatas.Num();
	if (NumAssetsToRename > 0)
	{
		TArray<FAssetRenameData> AssetsToRename;
		AssetsToRename.Reserve(NumAssetsToRename);

		FScopedSlowTask SlowTask((float)NumAssetsToRename, NSLOCTEXT("EditorUtilities", "RenameDirectorySlowTaskLabel", "Renaming directory and assets."));
		for (int32 Index = 0; Index < AssetPathsResult.GetValue().SourceDirectoryAssetDatas.Num(); ++Index)
		{
			// Try to load the asset, since if it has not previously been loaded, the rename process will fail to resolve the object in AssetRenameManager
			TValueOrError<UObject*, FString> LoadResult = UE::EditorAssetUtils::LoadAssetFromData(AssetPathsResult.GetValue().SourceDirectoryAssetDatas[Index]);
			if (LoadResult.HasError())
			{
				UE_LOGF(LogEditorAssetSubsystem, Error, "RenameDirectory failed: Some assets couldn't be renamed. %ls", *LoadResult.GetError());
				return false;
			}

			AssetsToRename.Add(FAssetRenameData(AssetPathsResult.GetValue().SourceDirectoryAssetDatas[Index].GetSoftObjectPath(), FSoftObjectPath(AssetPathsResult.GetValue().DestinationDirectoryAssetPaths[Index])));
			SlowTask.EnterProgressFrame(1.f);
		}

		// Rename the assets
		FAssetToolsModule& Module = FModuleManager::GetModuleChecked<FAssetToolsModule>("AssetTools");
		if (!Module.Get().RenameAssets(AssetsToRename))
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RenameDirectory failed: Could not rename the assets.");
			return false;
		}
	}

	// Delete the old directory
	if (!ObjectTools::DeleteEmptyFolderFromDisk(PathsResult.GetValue().SourceDirectoryPath))
	{
		UE_LOGF(LogEditorAssetSubsystem, Warning, "RenameDirectory: Could not delete the original directory but the assets have been renamed.");
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	AssetRegistryModule.Get().RemovePath(PathsResult.GetValue().SourceDirectoryPath);
	AssetRegistryModule.Get().AddPath(PathsResult.GetValue().DestinationDirectoryPath);
	return true;
}

bool UEditorAssetSubsystem::SetDirtyFlag(UObject* Object, const bool bDirtyState)
{
	if (!IsValid(Object) || !Object->IsAsset())
	{
		return false;
	}
	UPackage* Pkg = Object->GetOutermost();
	if (!Pkg || Pkg == GetTransientPackage() || Pkg->ContainsMap())
	{
		return false;
	}
	bool bOldDirtyValue = Pkg->IsDirty();
	if (bOldDirtyValue != bDirtyState)
	{
		//If we need to change the state, return true if the state has change to the one specified
		Pkg->SetDirtyFlag(bDirtyState);
		return bDirtyState == Pkg->IsDirty();
	}
	return true;
}

// Checkout operations
 
 namespace UE::EditorAssetUtils
 {
 	bool Checkout(const TArray<UPackage*>& Packages)
 	{
 		if (Packages.Num() > 0)
 		{
 			// Checkout without a prompt
 			TArray<UPackage*>* PackagesCheckedOut = nullptr;
 			const bool bErrorIfAlreadyCheckedOut = false;
 			ECommandResult::Type Result = FEditorFileUtils::CheckoutPackages(Packages, PackagesCheckedOut, bErrorIfAlreadyCheckedOut);
 			return Result == ECommandResult::Succeeded;
 		}
 		return true;
 	}
 }

bool UEditorAssetSubsystem::CheckoutLoadedAsset(UObject* AssetToCheckout)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(AssetToCheckout, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "CheckoutLoadedAsset failed: Asset is not registered. %ls", *Result.GetError());
		return false;
	}

	TArray<UPackage*> Packages;
	Packages.Add(AssetToCheckout->GetPackage()); // Fully load and check out is done in FEditorFileUtils::CheckoutPackages

	return UE::EditorAssetUtils::Checkout(Packages);
}

bool UEditorAssetSubsystem::CheckoutLoadedAssets(const TArray<UObject*>& AssetsToCheckout)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	TArray<UPackage*> Packages;
	Packages.Reserve(AssetsToCheckout.Num());
	for (UObject* AssetToCheckout: AssetsToCheckout)
	{
		if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(AssetToCheckout, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "CheckoutLoadedAssets: An asset is not registered. %ls", *Result.GetError());
			continue;
		}
		Packages.Add(AssetToCheckout->GetPackage());
	}

	return UE::EditorAssetUtils::Checkout(Packages);
}

bool UEditorAssetSubsystem::CheckoutAsset(const FString& AssetsToCheckout)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	TValueOrError<UObject*, FString> LoadedAssetResult = UE::EditorAssetUtils::LoadAssetFromPath(AssetsToCheckout);
	if (LoadedAssetResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "CheckoutAsset failed: Could not load asset: %ls", *LoadedAssetResult.GetError());
		return false;
	}

	TArray<UPackage*> Packages;
	Packages.Add(LoadedAssetResult.GetValue()->GetPackage()); // Fully loading and checking out is done in UEditorLoadingAndSavingUtils::SavePackages

	return UE::EditorAssetUtils::Checkout(Packages);
}

bool UEditorAssetSubsystem::CheckoutDirectory(const FString& DirectoryPath, bool bRecursive)
{
	using UE::EditorAssetUtils::EPackageEnumerationFilter;
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return false;
	}

	TArray<UPackage*> Packages;
	if (TError<FString> Result = UE::EditorAssetUtils::EnumeratePackagesInDirectory(DirectoryPath, EPackageEnumerationFilter::NoFilter, bRecursive, Packages); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "CheckoutAssets failed: Could not get packages in directory. %ls", *Result.GetError());
		return false;
	}

	return UE::EditorAssetUtils::Checkout(Packages);
}

// Save operations

bool UEditorAssetSubsystem::SaveLoadedAsset(UObject* AssetToSave, bool bOnlyIfIsDirty)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureSavingAllowed() || !UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(AssetToSave, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "SaveLoadedAsset failed: Asset is not registered. %ls", *Result.GetError());
		return false;
	}

	TArray<UPackage*> Packages;
	Packages.Add(AssetToSave->GetPackage()); // Fully loading and checking out is done in UEditorLoadingAndSavingUtils::SavePackages

	// Save without a prompt
	return UEditorLoadingAndSavingUtils::SavePackages(Packages, bOnlyIfIsDirty);
}

bool UEditorAssetSubsystem::SaveLoadedAssets(const TArray<UObject*>& AssetsToSave, bool bOnlyIfIsDirty)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureSavingAllowed() || !UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	TArray<UPackage*> Packages;
	Packages.Reserve(AssetsToSave.Num());
	for (UObject* AssetToSave : AssetsToSave)
	{
		if (TError<FString> Result = UE::EditorAssetUtils::IsARegisteredAsset(AssetToSave, true/*bAllowSkipBrowsableTestForExternalObject*/); Result.HasError())
		{
			UE_LOGF(LogEditorAssetSubsystem, Warning, "SaveLoadedAsset: An asset is not registered. %ls", *Result.GetError());
		}
		else
		{
			Packages.Add(AssetToSave->GetPackage());
		}
	}

	// Save without a prompt
	return UEditorLoadingAndSavingUtils::SavePackages(Packages, bOnlyIfIsDirty);
}

bool UEditorAssetSubsystem::SaveAsset(const FString& AssetsToSave, bool bOnlyIfIsDirty)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureSavingAllowed() || !UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	TValueOrError<UObject*, FString> LoadedAssetResult = UE::EditorAssetUtils::LoadAssetFromPath(AssetsToSave);
	if (LoadedAssetResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "SaveAsset failed: Could not load asset: %ls", *LoadedAssetResult.GetError());
		return false;
	}

	TArray<UPackage*> Packages;
	Packages.Add(LoadedAssetResult.GetValue()->GetPackage()); // Fully load and check out is done in UEditorLoadingAndSavingUtils::SavePackages

	// Save without a prompt
	return UEditorLoadingAndSavingUtils::SavePackages(Packages, bOnlyIfIsDirty);
}

int32 UEditorAssetSubsystem::GetAssetFilenameLengthForCooking(const FString& AssetPath)
{
	const FString PackagePath = FPackageName::ObjectPathToPackageName(AssetPath);
	return FAssetToolsModule::GetModule().Get().GetPackageLengthForCooking(PackagePath, FEngineBuildSettings::IsInternalBuild());
}

int32 UEditorAssetSubsystem::GetLoadedAssetFilenameLengthForCooking(const UObject* Asset)
{
	if (Asset)
	{
		return FAssetToolsModule::GetModule().Get().GetPackageLengthForCooking(Asset->GetPackage()->GetName(), FEngineBuildSettings::IsInternalBuild());
	}
	return 0;
}

bool UEditorAssetSubsystem::SaveDirectory(const FString& DirectoryPath, bool bOnlyIfIsDirty, bool bRecursive)
{
	using UE::EditorAssetUtils::EPackageEnumerationFilter;
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureSavingAllowed() || !UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}
	
	TArray<UPackage*> Packages;
	const EPackageEnumerationFilter PackageFilter = bOnlyIfIsDirty ? EPackageEnumerationFilter::OnlyDirty : EPackageEnumerationFilter::NoFilter;
	if (TError<FString> Result = UE::EditorAssetUtils::EnumeratePackagesInDirectory(DirectoryPath, PackageFilter, bRecursive, Packages); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "SaveDirectory failed: Could not save. %ls", *Result.GetError());
		return false;
	}

	// Save without a prompt
	return UEditorLoadingAndSavingUtils::SavePackages(Packages, bOnlyIfIsDirty);
}

// Directory operations

bool UEditorAssetSubsystem::DoesDirectoryExist(const FString& DirectoryPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	FString DirectoryPackageName = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(DirectoryPath, FailureReason);
	if (DirectoryPackageName.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DoesDirectoryExist failed: Could not convert path: %ls", *FailureReason);
		return false;
	}
	
	// First check the Asset Registry's cache
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	if (AssetRegistryModule.Get().PathExists(DirectoryPackageName))
	{
		return true;
	}

	// Get the on-disk path
	FString FilePath = FPaths::ConvertRelativePathToFull(UPackageTools::PackageNameToFilename(DirectoryPackageName + TEXT("/")));
	if (FilePath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DoesDirectoryExist failed: Could not convert path '%ls' to a full path.", *DirectoryPackageName);
		return false;
	}
	// If it's not cached, check if it's on disk
	if (IFileManager::Get().DirectoryExists(*FilePath))
	{
		// Cache it in the Asset Registry if it exists
		AssetRegistryModule.Get().AddPath(DirectoryPackageName);
		return true;
	}
	return false;
}

bool UEditorAssetSubsystem::DoesDirectoryContainAssets(const FString& DirectoryPath, bool bRecursive)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	FString DirectoryPackageName = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(DirectoryPath, FailureReason);
	if (DirectoryPackageName.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DoesDirectoryContainAssets failed: Could not convert path: %ls", *FailureReason);
		return false;
	}

	FString FilePath = FPaths::ConvertRelativePathToFull(UPackageTools::PackageNameToFilename(DirectoryPackageName + TEXT("/")));
	if (FilePath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "DoesDirectoryContainAssets failed: Could not convert path '%ls' to a full path.", *DirectoryPackageName);
		return false;
	}

	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	return AssetRegistryModule.Get().HasAssets(*DirectoryPackageName, bRecursive);
}

bool UEditorAssetSubsystem::MakeDirectory(const FString& DirectoryPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return false;
	}

	FString FailureReason;
	FString DirectoryPackageName = EditorScriptingHelpers::ConvertAnyPathToLongPackagePath(DirectoryPath, FailureReason);
	if (DirectoryPackageName.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "MakeDirectory failed: Could not convert the path '%ls'. %ls", *DirectoryPath, *FailureReason);
		return false;
	}

	FString FilePath = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(DirectoryPackageName + TEXT("/")));
	if (FilePath.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "MakeDirectory failed: Could not convert the path '%ls' to a full path.", *DirectoryPackageName);
		return false;
	}

	// If the folder has not yet been created, create it before we try to add it to the AssetRegistry.
	if (!IFileManager::Get().DirectoryExists(*FilePath))
	{
		const bool bTree = true;
		if (IFileManager::Get().MakeDirectory(*FilePath, bTree))
		{
			// Add to the AssetRegistry cache
			FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
			AssetRegistryModule.Get().AddPath(DirectoryPackageName);
			return true;
		}
	}
	
	return false;
}

// List operations

TArray<FString> UEditorAssetSubsystem::ListAssets(const FString& DirectoryPath, bool bRecursive, bool bIncludeFolder)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	TArray<FString> AssetPaths;
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return AssetPaths;
	}

	TArray<FAssetData> AssetDatas;
	FString DirectoryPackageName;
	
	// if there is a valid asset data (i.e. path belongs to a file)
	if (TValueOrError<FAssetData, FString> AssetDataResult = UE::EditorAssetUtils::FindAssetDataFromAnyPath(DirectoryPath); AssetDataResult.HasValue() && AssetDataResult.GetValue().IsValid())
	{
		AssetDatas.Add(AssetDataResult.GetValue());
	}
	// path may belong to a directory
	else if (TError<FString> Result = UE::EditorAssetUtils::EnumerateAssetsInDirectory(DirectoryPath, bRecursive, AssetDatas, DirectoryPackageName); Result.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "ListAssets failed: Could not enumerate assets in directory '%ls'. %ls", *DirectoryPath, *Result.GetError());
		return AssetPaths;
	}

	if (AssetDatas.Num() > 0)
	{
		AssetPaths.Reserve(AssetDatas.Num());
		for (const FAssetData& AssetData : AssetDatas)
		{
			AssetPaths.Add(AssetData.GetObjectPathString());
		}
	}

	if (bIncludeFolder && !DirectoryPackageName.IsEmpty())
	{
		TArray<FString> SubPaths;
		FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(FName("AssetRegistry"));
		AssetRegistryModule.Get().GetSubPaths(DirectoryPackageName, SubPaths, bRecursive);

		for (const FString& SubPath : SubPaths)
		{
			if (SubPath.Contains(DirectoryPath) && SubPath != DirectoryPath)
			{
				AssetPaths.Add(SubPath + TEXT('/'));
			}
		}
	}

	AssetPaths.Sort();
	return AssetPaths;
}

TArray<FString> UEditorAssetSubsystem::ListAssetsByTagValue(FName TagName, const FString& TagValue)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	TArray<FString> Result;
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return Result;
	}

	if (TagName == NAME_None)
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "ListAssetsByTagValue failed: The empty tag '' is not valid.");
		return Result;
	}

	TMultiMap<FName, FString> TagValues;
	TagValues.Add(TagName, TagValue);

	TArray<FAssetData> FoundAssets;
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry");
	if (!AssetRegistryModule.Get().GetAssetsByTagValues(TagValues, FoundAssets))
	{
		UE_LOGF(LogEditorAssetSubsystem, Warning, "ListAssetsByTagValue failed: Could not get assets with given tag values.");
		return Result;
	}

	for (const FAssetData& AssetData : FoundAssets)
	{
		FString ObjectPathStr = AssetData.PackageName.ToString();
		Result.Add(ObjectPathStr);
	}

	return Result;
}

TMap<FName, FString> UEditorAssetSubsystem::GetTagValues(const FString& AssetPath)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	TMap<FName, FString> Result;
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return Result;
	}
	
	TValueOrError<FAssetData, FString> AssetDataResult = UE::EditorAssetUtils::FindAssetDataFromAnyPath(AssetPath);
	if (AssetDataResult.HasError())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "GetTagValues failed: Could not get Asset Data. %ls", *AssetDataResult.GetError());
		return Result;
	}

	for (TPair<FName, FAssetTagValueRef> Itt : AssetDataResult.GetValue().TagsAndValues)
	{
		Result.Add(Itt.Key, Itt.Value.AsString());
	}
	return Result;
}

TMap<FName, FString> UEditorAssetSubsystem::GetMetadataTagValues(UObject* Object)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	TMap<FName, FString> Result;
	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return Result;
	}
#if WITH_EDITORONLY_DATA
	if (Object)
	{
		TMap<FName, FString>* TagValues = FMetaData::GetMapForObject(Object);
		if (TagValues != nullptr)
		{
			return *TagValues;
		}
	}
	else
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "GetMetadataTagValues failed: Object is null.");
	}
#endif // WITH_EDITORONLY_DATA
	return Result;
}

FString UEditorAssetSubsystem::GetMetadataTag(UObject* Object, FName Tag)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return FString();
	}

#if WITH_EDITORONLY_DATA
	if (!Object)
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "GetMetadataTag failed: Object is null.");
		return FString();
	}
	return Object->GetPackage()->GetMetaData().GetValue(Object, Tag);
#else
	return FString();
#endif // WITH_EDITORONLY_DATA
}

void UEditorAssetSubsystem::SetMetadataTag(UObject* Object, FName Tag, const FString& Value)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return;
	}

#if WITH_EDITORONLY_DATA
	if (!Object)
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "SetMetadataTag failed: Object is null.");
		return;
	}
	Object->Modify();
	Object->GetPackage()->GetMetaData().SetValue(Object, Tag, *Value);
#endif // WITH_EDITORONLY_DATA
}

void UEditorAssetSubsystem::RemoveMetadataTag(UObject* Object, FName Tag)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	if (!EditorScriptingHelpers::CheckIfInEditor())
	{
		return;
	}

#if WITH_EDITORONLY_DATA
	if (!Object)
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RemoveMetadataTag failed: Object is null.");
		return;
	}
	Object->Modify();
	Object->GetPackage()->GetMetaData().RemoveValue(Object, Tag);
#endif // WITH_EDITORONLY_DATA
}

bool UEditorAssetSubsystem::RegisterAddSaveTags(TSubclassOf<UObject> AssetClass, const TArray<FName>& Tags, FOnGetAddSaveTagsDynamic Delegate)
{
	if (!AssetClass)
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RegisterAddSaveTags failed: AssetClass is null.");
		return false;
	}
	if (!Delegate.IsBound())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RegisterAddSaveTags failed: Delegate is not bound.");
		return false;
	}

	TSet<FName> TagSet;
	for (const FName Tag : Tags)
	{
		if (Tag.IsNone())
		{
			UE_LOGF(LogEditorAssetSubsystem, Error, "RegisterAddSaveTags failed: A tag for '%ls' is None.", *AssetClass->GetPathName());
			return false;
		}
		TagSet.Add(Tag);
	}
	if (TagSet.IsEmpty())
	{
		UE_LOGF(LogEditorAssetSubsystem, Error, "RegisterAddSaveTags failed: No tags were given for '%ls'.", *AssetClass->GetPathName());
		return false;
	}

	RemoveDeadAddSaveTagsRegistrations();

	FAddSaveTagsRegistration& Registration = AddSaveTagsRegistrationsByClass.FindOrAdd(AssetClass.Get()).Emplace_GetRef();
	Registration.RegistrationOrder = NextAddSaveTagsRegistrationOrder++;
	Registration.Tags = MoveTemp(TagSet);
	Registration.Delegate = MoveTemp(Delegate);
	return true;
}

bool UEditorAssetSubsystem::UnregisterAddSaveTags(TSubclassOf<UObject> AssetClass, const TArray<FName>& Tags)
{
	TArray<FAddSaveTagsRegistration>* Registrations = AssetClass ? AddSaveTagsRegistrationsByClass.Find(AssetClass.Get()) : nullptr;
	if (!Registrations)
	{
		return false;
	}

	bool bRemovedAny = false;
	Registrations->RemoveAll([&Tags, &bRemovedAny](FAddSaveTagsRegistration& Registration)
	{
		for (const FName Tag : Tags)
		{
			bRemovedAny |= Registration.Tags.Remove(Tag) > 0;
		}
		return Registration.Tags.IsEmpty();
	});
	if (Registrations->IsEmpty())
	{
		AddSaveTagsRegistrationsByClass.Remove(AssetClass.Get());
	}
	return bRemovedAny;
}

namespace UE::EditorAssetSubsystem::Private
{
	template <typename RegistrationType>
	FString JoinTags(const RegistrationType& Registration)
	{
		return FString::JoinBy(Registration.Tags, TEXT(", "), [](const FName Tag) { return Tag.ToString(); });
	}

	template <typename RegistrationType>
	void RemoveRegistrationsWithDestroyedCallbacks(const UClass& AssetClass, TArray<RegistrationType>& Registrations)
	{
		Registrations.RemoveAll([&AssetClass](const RegistrationType& Registration)
		{
			if (Registration.Delegate.IsBound())
			{
				return false;
			}
			UE_LOGF(LogEditorAssetSubsystem, Warning, "RegisterAddSaveTags: Tags '%ls' for '%ls' are no longer added because the callback's object was destroyed.",
				*JoinTags(Registration), *AssetClass.GetPathName());
			return true;
		});
	}
}

void UEditorAssetSubsystem::RemoveDeadAddSaveTagsRegistrations()
{
	using namespace UE::EditorAssetSubsystem::Private;
	for (auto It = AddSaveTagsRegistrationsByClass.CreateIterator(); It; ++It)
	{
		const UClass* AssetClass = It.Key().ResolveObjectPtr();
		if (!AssetClass)
		{
			for (const FAddSaveTagsRegistration& Registration : It.Value())
			{
				UE_LOGF(LogEditorAssetSubsystem, Warning, "RegisterAddSaveTags: Tags '%ls' are no longer added because their asset class was destroyed.", *JoinTags(Registration));
			}
			It.RemoveCurrent();
			continue;
		}
		RemoveRegistrationsWithDestroyedCallbacks(*AssetClass, It.Value());
		if (It.Value().IsEmpty())
		{
			It.RemoveCurrent();
		}
	}
}

void UEditorAssetSubsystem::AddSaveTags(UObject* Object, FObjectPreSaveContext SaveContext)
{
#if WITH_EDITORONLY_DATA
	if (AddSaveTagsRegistrationsByClass.IsEmpty() || SaveContext.IsProceduralSave() || SaveContext.IsFromAutoSave() || !Object || !Object->IsAsset())
	{
		return;
	}

	UPackage* Package = Object->GetPackage();
	if (FPackageName::IsTempPackage(Package->GetName()))
	{
		return;
	}

	// Copied, as a callback can register or unregister tags. Those changes take effect from the next save.
	TArray<FAddSaveTagsRegistration, TInlineAllocator<4>> Calls;
	for (const UClass* Class = Object->GetClass(); Class; Class = Class->GetSuperClass())
	{
		TArray<FAddSaveTagsRegistration>* Registrations = AddSaveTagsRegistrationsByClass.Find(Class);
		if (!Registrations)
		{
			continue;
		}
		UE::EditorAssetSubsystem::Private::RemoveRegistrationsWithDestroyedCallbacks(*Class, *Registrations);
		if (Registrations->IsEmpty())
		{
			AddSaveTagsRegistrationsByClass.Remove(Class);
			continue;
		}
		Calls.Append(*Registrations);
	}
	Calls.Sort([](const FAddSaveTagsRegistration& A, const FAddSaveTagsRegistration& B) { return A.RegistrationOrder < B.RegistrationOrder; });

	FMetaData& MetaData = Package->GetMetaData();
	for (const FAddSaveTagsRegistration& Call : Calls)
	{
		if (!Call.Delegate.IsBound())
		{
			continue;
		}
		const FEditorAssetAddSaveTags SaveTags = Call.Delegate.Execute(Object);

		for (const TPair<FName, FString>& TagValue : SaveTags.Values)
		{
			if (Call.Tags.Contains(TagValue.Key))
			{
				MetaData.SetValue(Object, TagValue.Key, *TagValue.Value);
			}
			else
			{
				UE_LOGF(LogEditorAssetSubsystem, Warning, "RegisterAddSaveTags callback for '%ls' returned tag '%ls', which it did not register. The tag is ignored.",
					*Object->GetPathName(), *TagValue.Key.ToString());
			}
		}
	}
#endif // WITH_EDITORONLY_DATA
}


void UEditorAssetSubsystem::AddOnExtractAssetFromFile(FOnExtractAssetFromFileDynamic Delegate)
{
	OnExtractAssetFromFileDynamicArray.Add(Delegate);
}

void UEditorAssetSubsystem::RemoveOnExtractAssetFromFile(FOnExtractAssetFromFileDynamic Delegate)
{
	OnExtractAssetFromFileDynamicArray.Remove(Delegate);
}

void UEditorAssetSubsystem::CallOnExtractAssetFromFileDynamicArray(
	const TArray<FString>& Files,
	TArray<FAssetData>& OutAssetDataArray)
{
	TArray<FAssetData> LocalArray;
	for (FOnExtractAssetFromFileDynamic& Delegate : OnExtractAssetFromFileDynamicArray)
	{
		Delegate.ExecuteIfBound(Files, LocalArray);
		OutAssetDataArray += LocalArray;
		LocalArray.Reset();
	}
}

TArray<FAssetData> UEditorAssetSubsystem::GetAllAssetsByMetaDataTags(
	const TSet<FName>& RequiredTags,
	const TSet<UClass*>& AllowedClasses
	)
{
	UE::FUnattendedScriptScope UnattendedScriptGuard;

	TArray<FAssetData> Result;
	if (!UE::EditorAssetUtils::EnsureAssetsLoaded())
	{
		return Result;
	}
	
	FARFilter Filter;
	Filter.TagsAndValues.Reserve(RequiredTags.Num());
	for (FName RequiredTag : RequiredTags)
	{
		Filter.TagsAndValues.Add(RequiredTag);
	}
	Filter.ClassPaths.Reserve(RequiredTags.Num());
	for (UClass* AllowedClass : AllowedClasses)
	{
		Filter.ClassPaths.Add(FTopLevelAssetPath(AllowedClass));
	}

	IAssetRegistry::Get()->GetAssets(Filter, Result);
	return Result;
}

bool UEditorAssetSubsystem::SortByMetaData(
	TArray<FAssetData>& Assets,
	FName MetaDataTag,
	EEditorAssetMetaDataSortType MetaDataType,
	EEditorAssetSortOrder SortOrder
	)
{
	using namespace UE::EditorAssetUtils;
	switch (MetaDataType)
	{
	case EEditorAssetMetaDataSortType::String:
		return Sort<FString>(Assets, MetaDataTag, [](const FString& String, FString& Result){ Result = String; return true; }, SortOrder);
	case EEditorAssetMetaDataSortType::Numeric:
		return Sort<double>(Assets, MetaDataTag, [](const FString& String, double& Result)
		{
			if (String.IsNumeric())
			{
				Result = FCString::Atod(*String);
				return true;
			}
			return false;
		}, SortOrder);
	case EEditorAssetMetaDataSortType::DateTime:
		return Sort<FDateTime>(Assets, MetaDataTag, [](const FString& String, FDateTime& Result){ return FDateTime::Parse(String, Result); }, SortOrder);
	default:
		checkNoEntry();
		return false;
	}
}

