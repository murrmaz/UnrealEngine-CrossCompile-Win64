// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SourceControlHelpers.h"
#include "Algo/AnyOf.h"
#include "Algo/Transform.h"
#include "AssetRegistry/AssetData.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AsyncFunctionResult/AsyncFunctionResultUtils.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/Ticker.h"
#include "UObject/IsSavingPackageIgnoreScope.h"
#include "Templates/ValueOrError.h"
#include "HAL/PlatformTime.h"
#include "ISourceControlChangelist.h"
#include "ISourceControlChangelistState.h"
#include "ISourceControlRevision.h"
#include "ISourceControlState.h"
#include "SourceControlHost.h"
#include "SourceControlSubmitOverride.h"
#include "SourceControlToolPathPermissions.h"
#include "HAL/FileManager.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Paths.h"
#include "Internationalization/Text.h"
#include "Misc/ConfigContext.h"
#include "Misc/ScopedSlowTask.h"
#include "ISourceControlOperation.h"
#include "SourceControlOperations.h"
#include "ISourceControlProvider.h"
#include "ISourceControlModule.h"
#include "ISourceControlLabel.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Linker.h"
#include "UObject/Package.h"
#include "UObject/Stack.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UObjectGlobals.h"
#include "Misc/PackageName.h"
#include "Misc/PathViews.h"
#include "Logging/MessageLog.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Internationalization/PackageLocalizationUtil.h"
#include "ToolsetCore/ToolsetPermissionProvider.h"
#include "Virtualization/VirtualizationSystem.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SourceControlHelpers)

#if WITH_EDITOR
#include "Misc/PackagePath.h"
#include "UObject/LinkerInstancingContext.h"
#if WITH_ENGINE
#include "AnalyticsEventAttribute.h"
#endif
#endif

FSourceControlMarkFilesForAddDelegate& GetSourceControlMarkFilesForAddDelegate()
{
	static FSourceControlMarkFilesForAddDelegate Delegate;
	return Delegate;
}

FSourceControlDeleteObjectsDelegate& GetSourceControlDeleteObjectsDelegate()
{
	static FSourceControlDeleteObjectsDelegate Delegate;
	return Delegate;
}

FSourceControlReloadPackagesDelegate& GetSourceControlReloadPackagesDelegate()
{
	static FSourceControlReloadPackagesDelegate Delegate;
	return Delegate;
}

FSourceControlBeginBookmarkScopeDelegate& GetSourceControlBeginBookmarkScopeDelegate()
{
	static FSourceControlBeginBookmarkScopeDelegate Delegate;
	return Delegate;
}

FSourceControlBeginAssetEditorReloadScopeDelegate& GetSourceControlBeginAssetEditorReloadScopeDelegate()
{
	static FSourceControlBeginAssetEditorReloadScopeDelegate Delegate;
	return Delegate;
}

FSourceControlCanDeleteAssetsDelegate& GetSourceControlCanDeleteAssetsDelegate()
{
	static FSourceControlCanDeleteAssetsDelegate Delegate;
	return Delegate;
}

FSourceControlFolderPermissionListDelegate& GetSourceControlFolderPermissionListDelegate()
{
	static FSourceControlFolderPermissionListDelegate Delegate;
	return Delegate;
}

#define LOCTEXT_NAMESPACE "SourceControlHelpers"

namespace SourceControlHelpersInternal
{

/*
 * Status info set by LogError() and USourceControlHelpers methods if an error occurs
 * regardless whether their bSilent is set or not.
 * Should be empty if there is was no error.
 * @see	USourceControlHelpers::LastErrorMsg(), LogError()
 */
FText LastErrorText;

/* Store error and write to Log if bSilent is false. */
inline void LogError(const FText& ErrorText, bool bSilent)
{
	LastErrorText = ErrorText;

	if (!bSilent)
	{
		FMessageLog("SourceControl").Error(LastErrorText);
	}
}

/* Return provider if ready to go, else return nullptr. */
ISourceControlProvider* VerifySourceControl(bool bSilent)
{
	ISourceControlModule& SCModule = ISourceControlModule::Get();

	if (!SCModule.IsEnabled())
	{
		// Login can temporarily disable the module while the provider is still enabled.
		LogError(SCModule.GetProvider().IsEnabled()
			? LOCTEXT("SourceControlDisabled", "Revision control is not enabled.")
			: LOCTEXT("SourceControlOff", "Revision control is disabled or not configured. Check the provider settings under Revision Control > Connect to Revision Control."), bSilent);

		return nullptr;
	}

	ISourceControlProvider* Provider = &SCModule.GetProvider();

	if (!Provider->IsAvailable())
	{
		LogError(LOCTEXT("SourceControlServerUnavailable", "Revision control server is currently not available."), bSilent);

		return nullptr;
	}

	// Clear the last error text if there hasn't been an error (yet).
	LastErrorText = FText::GetEmpty();

	return Provider;
}


/*
 * Converts specified file to fully qualified file path that is compatible with source control.
 *
 * @param	InFile		File string - can be either fully qualified path, relative path, long package name, asset path or export text path (often stored on clipboard)
 * @param	bSilent		if false then write out any error info to the Log. Any error text can be retrieved by LastErrorMsg() regardless.
 * @return	Fully qualified file path to use with source control or "" if conversion unsuccessful.
 */
FString ConvertFileToQualifiedPath(const FString& InFile, bool bSilent, bool bAllowDirectories = false, const TCHAR* AssociatedExtension = nullptr)
{
	// Converted to qualified file path
	FString SCFile;

	if (InFile.IsEmpty())
	{
		LogError(LOCTEXT("UnspecifiedFile", "File not specified"), bSilent);

		return SCFile;
	}

	// Accepted forms, in the order they are tried. Examples assume the project is in D:/Proj and the current drive is C:.
	//
	// Export text path (often stored on clipboard): unwrapped to its object path, then handled as one.
	//  - AnimSequence'/Game/Anims/Idle.Idle'           -> D:/Proj/Content/Anims/Idle.uasset
	//
	// Asset object path: only when the object name matches the package name and no subobject follows. Never resolves to a directory.
	//  - /Game/Anims/Idle.Idle                          -> D:/Proj/Content/Anims/Idle.uasset
	//  - /Game/Maps/Arena.Arena                         -> D:/Proj/Content/Maps/Arena.umap
	//  - /Game/Maps/Arena.Arena:PersistentLevel.Actor   -> not accepted (an external actor is saved in its own package); treated as a rooted file path
	//  - /Engine/Config/Base.ini                        -> not accepted (name differs from "Base"); treated as a rooted file path
	//
	// Long package name: the package file on disk. When there is none, the predicted file: AssociatedExtension if given, else .umap
	// for a loaded map, else .uasset. With bAllowDirectories, a path that maps to an existing directory gives that directory.
	//  - /Game/Anims/Idle                               -> D:/Proj/Content/Anims/Idle.uasset
	//  - /Game/Anims                                    -> D:/Proj/Content/Anims/ (bAllowDirectories only, otherwise D:/Proj/Content/Anims.uasset)
	//
	// Absolute file or directory path: returned unchanged. A rooted path without a drive stays relative to the current drive.
	//  - D:\Proj\Config\DefaultGame.ini                 -> D:\Proj\Config\DefaultGame.ini
	//  - /Engine/Config/Base.ini                        -> /Engine/Config/Base.ini (that is, C:/Engine/Config/Base.ini)
	//
	// Relative file path: the first that exists relative to the process directory, then the project directory, else relative to the engine directory.
	//  - Config/DefaultGame.ini                         -> D:/Proj/Config/DefaultGame.ini
	//  - Content\Anims\Idle.uasset                      -> D:/Proj/Content/Anims/Idle.uasset

	SCFile = InFile;

	// Is ExportTextPath (often stored in Clipboard) form?
	//  - i.e. AnimSequence'/Game/Mannequin/Animations/ThirdPersonIdle.ThirdPersonIdle'
	if (SCFile[SCFile.Len() - 1] == '\'')
	{
		SCFile = FPackageName::ExportTextPathToObjectPath(SCFile);
	}

	// Is asset object path form? See the accepted forms above for why only an asset named after its package, without a subobject, counts.
	//  - i.e. /Game/Mannequin/Animations/ThirdPersonIdle.ThirdPersonIdle
	bool bIsObjectPath = false;
	if (SCFile[0] == TEXT('/'))
	{
		FStringView PackageName;
		FStringView PathWithinPackage;
		FPackageName::ObjectPathSplitFirstName(SCFile, PackageName, PathWithinPackage);

		FStringView AssetName;
		FStringView SubObjectPath;
		FPackageName::ObjectPathSplitFirstName(PathWithinPackage, AssetName, SubObjectPath);

		if (!AssetName.IsEmpty()
			&& SubObjectPath.IsEmpty()
			&& AssetName.Equals(FPathViews::GetBaseFilename(PackageName), ESearchCase::IgnoreCase)
			&& FPackageName::IsValidLongPackageName(PackageName, /*bIncludeReadOnlyRoots*/false))
		{
			SCFile = FString(PackageName);
			bIsObjectPath = true;
		}
	}

	// Package paths
	if (SCFile[0] == TEXT('/') && FPackageName::IsValidLongPackageName(SCFile, /*bIncludeReadOnlyRoots*/false))
	{
		// Assume it is a package
		bool bPackage = true;

		// Try to get filename by finding it on disk
		if (!FPackageName::DoesPackageExist(SCFile, &SCFile))
		{
			// First do the conversion without any extension set, as this will allow us to test whether the path represents an existing directory rather than an asset
			const FString PackageName = SCFile;
			if (FPackageName::TryConvertLongPackageNameToFilename(PackageName, SCFile))
			{
				// An object path names an asset, even when a directory shares its name
				if (bAllowDirectories && !bIsObjectPath && FPaths::DirectoryExists(SCFile))
				{
					// This path mapped to a known directory, so ensure it ends in a slash
					SCFile /= FString();
				}
				else if (AssociatedExtension)
				{
					// Just use the requested extension
					SCFile += AssociatedExtension;
				}
				else
				{
					// The package does not exist on disk, see if we can find it in memory and predict the file extension
					// FindPackage asserts during a save; the package is only read here, never serialized into the saving package.
					UE::FIsSavingPackageIgnoreScope IsSavingPackageIgnoreScope;
					UPackage* Package = FindPackage(nullptr, *PackageName);
					SCFile += (Package && Package->ContainsMap() ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension());
				}
			}
			else
			{
				bPackage = false;
			}
		}

		if (bPackage)
		{
			SCFile = FPaths::ConvertRelativePathToFull(SCFile);

			return SCFile;
		}
	}

	// Assume it is a qualified or relative file path

	// Could normalize it
	//FPaths::NormalizeFilename(SCFile);

	if (!FPaths::IsRelative(SCFile))
	{
		return SCFile;
	}

	// Qualify based on process base directory.
	// Something akin to "C:/Epic/UE/Engine/Binaries/Win64/" as a current path.
	SCFile = FPaths::ConvertRelativePathToFull(InFile);

	if (FPaths::FileExists(SCFile) || (bAllowDirectories && FPaths::DirectoryExists(SCFile)))
	{
		return SCFile;
	}

	// Qualify based on project directory.
	SCFile = FPaths::ConvertRelativePathToFull(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()), InFile);

	if (FPaths::FileExists(SCFile) || (bAllowDirectories && FPaths::DirectoryExists(SCFile)))
	{
		return SCFile;
	}

	// Qualify based on Engine directory
	SCFile = FPaths::ConvertRelativePathToFull(FPaths::ConvertRelativePathToFull(FPaths::EngineDir()), InFile);

	return SCFile;
}


/**
 * Converts specified files to fully qualified file paths that are compatible with source control.
 *
 * @param	InFiles			File strings - can be either fully qualified path, relative path, long package name, asset name or export text path (often stored on clipboard)
 * @param	OutFilePaths	Fully qualified file paths to use with source control or "" if conversion unsuccessful.
 * @param	bSilent			if false then write out any error info to the Log. Any error text can be retrieved by LastErrorMsg() regardless.
 * @return	true if all files successfully converted, false if any had errors
 */
bool ConvertFilesToQualifiedPaths(const TArray<FString>& InFiles, TArray<FString>& OutFilePaths, bool bSilent, bool bAllowDirectories = false)
{
	uint32 SkipNum = 0u;

	for (const FString& File : InFiles)
	{
		FString SCFile = ConvertFileToQualifiedPath(File, bSilent, bAllowDirectories);

		if (SCFile.IsEmpty())
		{
			SkipNum++;
		}
		else
		{
			OutFilePaths.Add(MoveTemp(SCFile));
		}
	}

	if (SkipNum)
	{
		FFormatNamedArguments Arguments;
		Arguments.Add(TEXT("SkipNum"), FText::AsNumber(SkipNum));
		LogError(FText::Format(LOCTEXT("FilesSkipped", "During conversion to qualified file paths, {SkipNum} files were skipped!"), Arguments), bSilent);

		return false;
	}

	return true;
}

void RunQueryFileStates(TConstArrayView<FString> InFiles, EConcurrency::Type InConcurrencyType, bool bSilent, bool bUseSourceControlStateCache, TFunction<void(FSourceControlState)> FileStateCallback)
{
	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);
	if (!Provider)
	{
		return;
	}

	TArray<FString> SCFilesToUpdate;
	for (const FString& File : InFiles)
	{
		// Determine file type and ensure it is in form source control wants
		FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(File, bSilent);

		if (SCFile.IsEmpty())
		{
			// Improper or invalid SCC state
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("InFile"), FText::FromString(File));
			SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotResolveFilepath", "Could not resolve file path for '{InFile}'."), Arguments), bSilent);
			continue;
		}
		SCFilesToUpdate.Emplace(MoveTemp(SCFile));
	}

	auto SetStatusAndRunCallback = [](const TArray<FString>& InFilesToUpdate, const ISourceControlProvider* Provider, const TFunction<void(FSourceControlState)>& InCallbackFn)
	{
		TArray<FSourceControlStateRef> SCStates;
		const_cast<ISourceControlProvider*>(Provider)->GetState(InFilesToUpdate, SCStates, EStateCacheUsage::Use);

		for (const FSourceControlStatePtr SCState : SCStates)
		{
			FSourceControlState State;
			State.SetFromStatus(SCState);
			InCallbackFn(State);
		}
	};

	if (!bUseSourceControlStateCache)
	{
		// Make sure we update the modified state of the files (Perforce requires this
		// since can be a more expensive test).
		TSharedRef<FUpdateStatus> UpdateStatusOperation = ISourceControlOperation::Create<FUpdateStatus>();
		UpdateStatusOperation->SetUpdateModifiedState(true);

		ISourceControlModule::Get().GetProvider().Execute(
			UpdateStatusOperation,
			SCFilesToUpdate,
			InConcurrencyType,
			FSourceControlOperationComplete::CreateLambda([FileStateCallback, Provider, SCFilesToUpdate, SetStatusAndRunCallback, bSilent](const FSourceControlOperationRef& InOperation, ECommandResult::Type InResult)
			{
				if (InResult != ECommandResult::Succeeded)
				{
					const TArray<FText>& ErrorMessages = InOperation->GetResultInfo().ErrorMessages;
					LogError(ErrorMessages.IsEmpty()
						? LOCTEXT("RefreshFileStatesFailed", "Could not refresh the source control status of the files.")
						: FText::Join(FText::FromString(TEXT("\n")), ErrorMessages), bSilent);

					for (const FString& File : SCFilesToUpdate)
					{
						FSourceControlState InvalidState;
						InvalidState.Filename = File;
						FileStateCallback(InvalidState);
					}
					return;
				}
				SetStatusAndRunCallback(SCFilesToUpdate, Provider, FileStateCallback);
			}));
	}
	else
	{
		SetStatusAndRunCallback(SCFilesToUpdate, Provider, FileStateCallback);
	}
}

#if WITH_EDITOR
/**
 * Reverting a renamed asset removes its branched package from disk, leaving the redirector at its old name dangling.
 * Returns the absolute filenames, with forward slashes, of those redirectors and, for renamed levels, of their external actors and objects, so they can be reverted along with the given files.
 */
TArray<FString> CollectDependentPackagesForRevert(TConstArrayView<FString> PackagesToRevert)
{
	ISourceControlProvider& SourceControlProvider = ISourceControlModule::Get().GetProvider();
	IAssetRegistry& AssetRegistry = IAssetRegistry::GetChecked();

	// Gather packages and map packages that are about to be reverted.
	TSet<FString> PackageNamesToRevert;
	TSet<FString> MapPackageNamesToRevert;
	for (const FString& PackageToRevert : PackagesToRevert)
	{
		FString PackageName;
		if (FPackageName::TryConvertFilenameToLongPackageName(PackageToRevert, PackageName))
		{
			// Package names have no extension, so find their file.
			const FString PackageExtension = FPackageName::IsValidLongPackageName(PackageToRevert)
				? FPaths::GetExtension(USourceControlHelpers::PackageFilename(PackageName))
				: FPaths::GetExtension(PackageToRevert);
			if (FPackageName::IsMapPackageExtension(*PackageExtension))
			{
				MapPackageNamesToRevert.Add(PackageName);
			}

			PackageNamesToRevert.Add(MoveTemp(PackageName));
		}
	}

	// Deleted files are neither on disk nor in the asset registry, so look for them in the cached states, gathered once as that walks the whole cache.
	// Deleted files are included even where the provider doesn't let users revert them, as they're the moved actors and objects of the level being restored.
	const TArray<FSourceControlStateRef> RevertableStates = MapPackageNamesToRevert.IsEmpty()
		? TArray<FSourceControlStateRef>()
		: SourceControlProvider.GetCachedStateByPredicate([](const FSourceControlStateRef& State) { return State->CanRevert() || State->IsDeleted(); });

	// Renaming a level again doesn't resave the redirector at its previous name, leaving a chain of redirectors, so follow added redirectors as well.
	TArray<FString> DependentPackageFilenames;
	TArray<FString> PackageNamesToCheck = PackageNamesToRevert.Array();
	for (int32 Index = 0; Index < PackageNamesToCheck.Num(); ++Index)
	{
		const FString PackageName = PackageNamesToCheck[Index];

		// Is it added?
		const FString PackageFilename = USourceControlHelpers::PackageFilename(PackageName);
		FSourceControlStatePtr SourceControlState = SourceControlProvider.GetState(PackageFilename, EStateCacheUsage::Use);
		if (!SourceControlState.IsValid() || !SourceControlState->IsAdded())
		{
			continue;
		}

		// Is it being referenced by a redirector that can be reverted?
		TArray<FName> ReferencerPackageFNames;
		if (!AssetRegistry.GetReferencers(FName(PackageName), ReferencerPackageFNames, UE::AssetRegistry::EDependencyCategory::Package, UE::AssetRegistry::EDependencyQuery::Hard))
		{
			continue;
		}

		for (FName ReferencerPackageFName : ReferencerPackageFNames)
		{
			TArray<FAssetData> ReferencerAssets;
			AssetRegistry.GetAssetsByPackageName(ReferencerPackageFName, ReferencerAssets);
			if (!Algo::AnyOf(ReferencerAssets, [](const FAssetData& Asset) { return Asset.IsRedirector(); }))
			{
				continue;
			}

			const FString ReferencerPackageName = ReferencerPackageFName.ToString();
			const FString ReferencerPackageFilename = USourceControlHelpers::PackageFilename(ReferencerPackageName);
			FSourceControlStatePtr ReferencerSourceControlState = SourceControlProvider.GetState(ReferencerPackageFilename, EStateCacheUsage::Use);
			if (!ReferencerSourceControlState.IsValid() || !ReferencerSourceControlState->CanRevert())
			{
				continue;
			}

			// A redirector that is reverted already, e.g. selected along with the renamed package, still needs its external packages collected below.
			if (!PackageNamesToRevert.Contains(ReferencerPackageName))
			{
				PackageNamesToRevert.Add(ReferencerPackageName);
				PackageNamesToCheck.Add(ReferencerPackageName);
				DependentPackageFilenames.Add(ReferencerPackageFilename);
			}

			// Renaming a level also moves its external actors and objects, adding them under the new level's folders and deleting them from the old level's.
			if (MapPackageNamesToRevert.Contains(PackageName))
			{
				MapPackageNamesToRevert.Add(ReferencerPackageName);
				for (const FString& LevelPackageName : { PackageName, ReferencerPackageName })
				{
					FString MountPoint, Path, ShortName;
					if (!FPackageName::SplitLongPackageName(LevelPackageName, MountPoint, Path, ShortName))
					{
						continue;
					}

					for (const TCHAR* ExternalFolderName : { FPackagePath::GetExternalActorsFolderName(), FPackagePath::GetExternalObjectsFolderName() })
					{
						const FString ExternalDirectory = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(MountPoint + ExternalFolderName + TEXT("/") + Path + ShortName));
						for (const FSourceControlStateRef& ExternalState : RevertableStates)
						{
							const FString& ExternalPackageFilename = ExternalState->GetFilename();
							if (!FPathViews::IsParentPathOf(ExternalDirectory, ExternalPackageFilename))
							{
								continue;
							}

							FString ExternalPackageName;
							if (FPackageName::TryConvertFilenameToLongPackageName(ExternalPackageFilename, ExternalPackageName))
							{
								if (!PackageNamesToRevert.Contains(ExternalPackageName))
								{
									PackageNamesToRevert.Add(MoveTemp(ExternalPackageName));
									DependentPackageFilenames.Add(FPaths::ConvertRelativePathToFull(ExternalPackageFilename));
								}
							}
						}
					}
				}
			}
		}
	}
	return DependentPackageFilenames;
}
#endif // WITH_EDITOR

}  // namespace SourceControlHelpersInternal


TArray<FName> USourceControlHelpers::GetToolsToHide_Implementation(const TScriptInterface<IToolsetPermissionProvider>& Provider) const
{
#if WITH_EDITOR
	if (Provider.GetInterface() && !Provider->IsRestricted())
	{
		return {};
	}

	TArray<FName> HiddenTools = {
		// The restricted editor handles syncing, submitting, branches and changelists itself.
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Sync),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, SubmitChanges),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, SubmitChangelist),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, RestoreAsLatest),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, CreateBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, DeleteBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, RestoreBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, PushBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, SwitchBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, MergeBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListBranches),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryBranch),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, CreateChangelist),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, MoveFilesToChangelist),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, EditChangelistDescription),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ShelveChangelist),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, UnshelveChangelist),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, DeleteShelvedFiles),
		// Download, load or delete files at any path on disk.
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Download),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, LoadAssetFromFile),
		GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Delete),
	};

	// Without folder lists to check paths against, the tools that take a path are hidden too.
	if (!UE::SourceControl::Private::ToolPathPermissions::IsActive())
	{
		HiddenTools.Append({
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, GetAssetSourceControlState),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListAssetRevisions),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, LoadAssetRevision),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryStates),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryHistory),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryChangedFiles),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryFileLocations),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryWorkspaceRevision),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryRevisionOrder),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Add),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, CheckOut),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Resolve),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ResolveComplete),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ResolveMine),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ResolveTheirs),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, Revert),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, RevertUnchanged),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryProvider),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, ListSubmittedChangelists),
			GET_FUNCTION_NAME_CHECKED(USourceControlHelpers, QueryChangelistDetails),
		});
	}
	return HiddenTools;
#else
	// Toolsets only exist in editor builds.
	return {};
#endif
}

FString USourceControlHelpers::CurrentProvider()
{
	// Note that if there is no provider there is still a dummy default provider object
	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();

	return Provider.GetName().ToString();
}


bool USourceControlHelpers::IsEnabled()
{
	return ISourceControlModule::Get().IsEnabled();
}


bool USourceControlHelpers::IsAvailable()
{
	ISourceControlModule& SCModule = ISourceControlModule::Get();

	return SCModule.IsEnabled() && SCModule.GetProvider().IsAvailable();
}


FText USourceControlHelpers::LastErrorMsg()
{
	return SourceControlHelpersInternal::LastErrorText;
}


bool USourceControlHelpers::SyncFile(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent, /*bAllowDirectories*/true);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	if (Provider->Execute(ISourceControlOperation::Create<FSync>(), SCFile) == ECommandResult::Succeeded)
	{
		return true;
	}

	// Only error info after this point

	FFormatNamedArguments Arguments;
	Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
	Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));

	SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("SyncFailed", "Failed to sync file '{InFile}' ({SCFile})."), Arguments), bSilent);
	return false;
}


bool USourceControlHelpers::SyncFiles(const TArray<FString>& InFiles, bool bSilent)
{
	// If we have nothing to process, exit immediately 
	if (InFiles.IsEmpty())
	{
		return true;
	}

	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	TArray<FString> FilePaths;

	// Even if some files were skipped, still apply to the others
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, FilePaths, bSilent, /*bAllowDirectories*/true);

	// Less error checking and info is made for multiple files than the single file version.
	// This multi-file version could be made similarly more sophisticated.
	ECommandResult::Type Result = Provider->Execute(ISourceControlOperation::Create<FSync>(), FilePaths);

	return !bFilesSkipped && (Result == ECommandResult::Succeeded);
}

void LogCheckoutFailure(const FString& InFile, const FString& SCFile, FSourceControlStatePtr SCState, bool bCheckoutFailed, bool bSilent)
{
	FString SimultaneousCheckoutUser;
	FFormatNamedArguments Arguments;
	Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
	Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));

	if (bCheckoutFailed)
	{
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CheckoutFailed", "Failed to check out file '{InFile}' ({SCFile})."), Arguments), bSilent);
	}
	else if (!SCState->IsSourceControlled())
	{
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("NotSourceControlled", "Could not check out the file '{InFile}' because it is not under revision control ({SCFile})."), Arguments), bSilent);
	}
	else if (!SCState->IsCurrent())
	{
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("NotAtHeadRevision", "File '{InFile}' is not at head revision ({SCFile})."), Arguments), bSilent);
	}
	else if (SCState->IsCheckedOutOther(&(SimultaneousCheckoutUser)))
	{
		Arguments.Add(TEXT("SimultaneousCheckoutUser"), FText::FromString(SimultaneousCheckoutUser));
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("SimultaneousCheckout", "File '{InFile}' is checked out by another ({SimultaneousCheckoutUser}) ({SCFile})."), Arguments), bSilent);
	}
	else
	{
		// Improper or invalid SCC state
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotDetermineState", "Could not determine revision control state of file '{InFile}' ({SCFile})."), Arguments), bSilent);
	}
}

bool USourceControlHelpers::CheckOutFile(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	FSourceControlStatePtr SCState = Provider->GetState(SCFile, EStateCacheUsage::ForceUpdate);

	if (!SCState.IsValid())
	{
		LogCheckoutFailure(InFile, SCFile, SCState, false, bSilent);
		return false;
	}

	if (SCState->IsCheckedOut() || SCState->IsAdded())
	{
		// Already checked out or opened for add
		return true;
	}

	bool bCheckOutFailed = false;

	if (SCState->CanCheckout())
	{
		if (Provider->Execute(ISourceControlOperation::Create<FCheckOut>(), SCFile) == ECommandResult::Succeeded)
		{
			return true;
		}

		bCheckOutFailed = true;
	}

	LogCheckoutFailure(InFile, SCFile, SCState, bCheckOutFailed, bSilent);

	return false;
}

bool USourceControlHelpers::CheckOutFiles(const TArray<FString>& InFiles, bool bSilent)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	// Determine file type and ensure it is in form source control wants
	// Even if some files were skipped, still apply to the others
	TArray<FString> SCFiles;
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, SCFiles, bSilent);
	const int32 NumFiles = SCFiles.Num();

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);
	if (!Provider)
	{
		// Error or can't communicate with source control
		return false;
	}

	TArray<FSourceControlStateRef> SCStates;
	Provider->GetState(SCFiles, SCStates, EStateCacheUsage::ForceUpdate);

	TArray<FString> SCFilesToCheckout;
	bool bCannotCheckoutAtLeastOneFile = false;
	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		FString SCFile = SCFiles[Index];
		FSourceControlStateRef SCState = SCStates[Index];

		// Less error checking and info is made for multiple files than the single file version.
		// This multi-file version could be made similarly more sophisticated.
		if (!SCState->IsCheckedOut() && !SCState->IsAdded())
		{
			if (SCState->CanCheckout())
			{
				SCFilesToCheckout.Add(SCFile);
			}
			else
			{
				bCannotCheckoutAtLeastOneFile = true;
				LogCheckoutFailure(InFiles[Index], SCFile, SCState, false, bSilent);
			}
		}
	}

	bool bSuccess = !bFilesSkipped && !bCannotCheckoutAtLeastOneFile;
	if (bSuccess && SCFilesToCheckout.Num())
	{
		bSuccess = Provider->Execute(ISourceControlOperation::Create<FCheckOut>(), SCFilesToCheckout) == ECommandResult::Succeeded;
	}

	return bSuccess;
}


bool USourceControlHelpers::CheckOutOrAddFile(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	FSourceControlStatePtr SCState = Provider->GetState(SCFile, EStateCacheUsage::ForceUpdate);

	if (!SCState.IsValid())
	{
		// Improper or invalid SCC state
		FFormatNamedArguments Arguments;
		Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
		Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotDetermineState", "Could not determine revision control state of file '{InFile}' ({SCFile})."), Arguments), bSilent);

		return false;
	}

	if (SCState->IsCheckedOut() || SCState->IsAdded())
	{
		// Already checked out or opened for add
		return true;
	}

	// Stuff single file in array for functions that require array
	TArray<FString> FilesToBeCheckedOut;
	FilesToBeCheckedOut.Add(SCFile);

	if (SCState->CanCheckout())
	{
		if (Provider->Execute(ISourceControlOperation::Create<FCheckOut>(), FilesToBeCheckedOut) != ECommandResult::Succeeded)
		{
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
			Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
			SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CheckoutFailed", "Failed to check out file '{InFile}' ({SCFile})."), Arguments), bSilent);

			return false;
		}

		return true;
	}

	bool bAddFail = false;

	if (!SCState->IsSourceControlled())
	{
		if (Provider->Execute(ISourceControlOperation::Create<FMarkForAdd>(), FilesToBeCheckedOut) == ECommandResult::Succeeded)
		{
			return true;
		}

		bAddFail = true;;
	}

	FString SimultaneousCheckoutUser;
	FFormatNamedArguments Arguments;
	Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
	Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));

	if (bAddFail)
	{
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("AddFailed", "Failed to add file '{InFile}' to revision control ({SCFile})."), Arguments), bSilent);
	}
	else if (!SCState->IsCurrent())
	{
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("NotAtHeadRevision", "File '{InFile}' is not at head revision ({SCFile})."), Arguments), bSilent);
	}
	else if (SCState->IsCheckedOutOther(&(SimultaneousCheckoutUser)))
	{
		Arguments.Add(TEXT("SimultaneousCheckoutUser"), FText::FromString(SimultaneousCheckoutUser));
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("SimultaneousCheckout", "File '{InFile}' is checked out by another ({SimultaneousCheckoutUser}) ({SCFile})."), Arguments), bSilent);
	}
	else
	{
		// Improper or invalid SCC state
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotDetermineState", "Could not determine revision control state of file '{InFile}' ({SCFile})."), Arguments), bSilent);
	}

	return false;
}

bool USourceControlHelpers::CheckOutOrAddFiles(const TArray<FString>& InFiles, bool bSilent)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	// Determine file type and ensure it is in form source control wants
	// Even if some files were skipped, still apply to the others
	TArray<FString> SCFiles;
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, SCFiles, bSilent);
	const int32 NumFiles = SCFiles.Num();

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);
	if (!Provider)
	{
		// Error or can't communicate with source control
		return false;
	}

	TArray<FSourceControlStateRef> SCStates;
	Provider->GetState(SCFiles, SCStates, EStateCacheUsage::ForceUpdate);

	TArray<FString> SCFilesToAdd;
	TArray<FString> SCFilesToCheckout;
	bool bCannotAddAtLeastOneFile = false;
	bool bCannotCheckoutAtLeastOneFile = false;
	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		FString SCFile = SCFiles[Index];
		FSourceControlStateRef SCState = SCStates[Index];

		// Less error checking and info is made for multiple files than the single file version.
		// This multi-file version could be made similarly more sophisticated.
		if (!SCState->IsCheckedOut() && !SCState->IsAdded())
		{
			if (!SCState->IsSourceControlled())
			{
				if (SCState->CanAdd())
				{
					SCFilesToAdd.Add(SCFile);
				}
				else
				{
					bCannotAddAtLeastOneFile = true;
				}
			}
			else
			{
				if (SCState->CanCheckout())
				{
					SCFilesToCheckout.Add(SCFile);
				}
				else
				{
					bCannotCheckoutAtLeastOneFile = true;
				}
			}
		}
	}

	bool bSuccess = !bFilesSkipped && !bCannotCheckoutAtLeastOneFile && !bCannotAddAtLeastOneFile;
	if (SCFilesToAdd.Num())
	{
		bSuccess &= Provider->Execute(ISourceControlOperation::Create<FMarkForAdd>(), SCFilesToAdd) == ECommandResult::Succeeded;
	}

	if (SCFilesToCheckout.Num())
	{
		bSuccess &= Provider->Execute(ISourceControlOperation::Create<FCheckOut>(), SCFilesToCheckout) == ECommandResult::Succeeded;
	}

	return bSuccess;
}

bool USourceControlHelpers::MarkFileForAdd(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	// Mark for add now if needed
	FSourceControlStatePtr SCState = Provider->GetState(SCFile, EStateCacheUsage::Use);

	if (!SCState.IsValid())
	{
		// Improper or invalid SCC state
		FFormatNamedArguments Arguments;
		Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
		Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotDetermineState", "Could not determine revision control state of file '{InFile}' ({SCFile})."), Arguments), bSilent);

		return false;
	}

	// Add if necessary
	if (SCState->IsUnknown() || (!SCState->IsSourceControlled() && !SCState->IsAdded()))
	{
		if (Provider->Execute(ISourceControlOperation::Create<FMarkForAdd>(), SCFile) != ECommandResult::Succeeded)
		{
			FFormatNamedArguments Arguments;
			Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
			Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
			SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("MarkForAddFailed", "Failed to add file '{InFile}' to revision control ({SCFile})."), Arguments), bSilent);

			return false;
		}
	}

	return true;
}


bool USourceControlHelpers::MarkFilesForAdd(const TArray<FString>& InFiles, bool bSilent)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	TArray<FString> FilePaths;

	// Even if some files were skipped, still apply to the others
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, FilePaths, bSilent);

	// Less error checking and info is made for multiple files than the single file version.
	// This multi-file version could be made similarly more sophisticated.
	ECommandResult::Type Result = Provider->Execute(ISourceControlOperation::Create<FMarkForAdd>(), FilePaths);

	return !bFilesSkipped && (Result == ECommandResult::Succeeded);
}


bool USourceControlHelpers::MarkFileForDelete(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		// Error or can't communicate with source control
		// Could erase it anyway, though keeping it for now.
		return false;
	}

	FSourceControlStatePtr SCState = Provider->GetState(SCFile, EStateCacheUsage::ForceUpdate);

	if (!SCState.IsValid())
	{
		// Improper or invalid SCC state
		FFormatNamedArguments Arguments;
		Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
		Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotDetermineState", "Could not determine revision control state of file '{InFile}' ({SCFile})."), Arguments), bSilent);

		return false;
	}

	if (SCState->IsSourceControlled())
	{
		bool bAdded = SCState->IsAdded();

		if (bAdded || SCState->IsCheckedOut())
		{
			if (Provider->Execute(ISourceControlOperation::Create<FRevert>(), SCFile) != ECommandResult::Succeeded)
			{
				FFormatNamedArguments Arguments;
				Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
				Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
				SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotRevert", "Could not revert revision control state of file '{InFile}' ({SCFile})."), Arguments), bSilent);

				return false;
			}
		}

		if (!bAdded)
		{
			// Was previously added to source control so mark it for delete
			if (Provider->Execute(ISourceControlOperation::Create<FDelete>(), SCFile) != ECommandResult::Succeeded)
			{
				FFormatNamedArguments Arguments;
				Arguments.Add(TEXT("InFile"), FText::FromString(InFile));
				Arguments.Add(TEXT("SCFile"), FText::FromString(SCFile));
				SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotDelete", "Could not delete file '{InFile}' from revision control ({SCFile})."), Arguments), bSilent);

				return false;
			}
		}
	}

	// Delete file if it still exists
	IFileManager& FileManager = IFileManager::Get();

	if (FileManager.FileExists(*SCFile))
	{
		// Just a regular file not tracked by source control so erase it.
		// Don't bother checking if it exists since Delete doesn't care.
		return FileManager.Delete(*SCFile, false, true);
	}
	else
	{
		return true; 
	}
}


bool USourceControlHelpers::MarkFilesForDelete(const TArray<FString>& InFiles, bool bSilent)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	// Determine file type and ensure it is in form source control wants
	// Even if some files were skipped, still apply to the others
	TArray<FString> SCFiles;
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, SCFiles, bSilent);
	const int32 NumFiles = SCFiles.Num();

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);
	if (!Provider)
	{
		// Error or can't communicate with source control
		// Could erase the files anyway, though keeping them for now.
		return false;
	}

	TArray<FSourceControlStateRef> SCStates;
	Provider->GetState(SCFiles, SCStates, EStateCacheUsage::ForceUpdate);

	TArray<FString> SCFilesToRevert;
	TArray<FString> SCFilesToMarkForDelete;
	bool bCannotDeleteAtLeastOneFile = false;
	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		FString SCFile = SCFiles[Index];
		FSourceControlStateRef SCState = SCStates[Index];

		// Less error checking and info is made for multiple files than the single file version.
		// This multi-file version could be made similarly more sophisticated.
		if (SCState->IsSourceControlled())
		{
			bool bAdded = SCState->IsAdded();
			if (bAdded || SCState->IsCheckedOut())
			{
				SCFilesToRevert.Add(SCFile);
			}

			if (!bAdded)
			{
				if (SCState->CanDelete())
				{
					SCFilesToMarkForDelete.Add(SCFile);
				}
				else
				{
					bCannotDeleteAtLeastOneFile = true;
				}
			}
		}
	}

	bool bSuccess = !bFilesSkipped && !bCannotDeleteAtLeastOneFile;
	if (SCFilesToRevert.Num())
	{
		bSuccess &= Provider->Execute(ISourceControlOperation::Create<FRevert>(), SCFilesToRevert) == ECommandResult::Succeeded;
	}

	if (SCFilesToMarkForDelete.Num())
	{
		bSuccess &= Provider->Execute(ISourceControlOperation::Create<FDelete>(), SCFilesToMarkForDelete) == ECommandResult::Succeeded;
	}

	// Delete remaining files if they still exist : 
	IFileManager& FileManager = IFileManager::Get();
	for (FString SCFile : SCFiles)
	{
		if (FileManager.FileExists(*SCFile))
		{
			// Just a regular file not tracked by source control so erase it.
			// Don't bother checking if it exists since Delete doesn't care.
			bSuccess &= FileManager.Delete(*SCFile, false, true);
		}
	}

	return bSuccess;
}


bool USourceControlHelpers::RevertFile(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	// Revert file regardless of whether it has had any changes made
	ECommandResult::Type Result = Provider->Execute(ISourceControlOperation::Create<FRevert>(), SCFile);

	return Result == ECommandResult::Succeeded;
}

#if WITH_EDITOR
bool USourceControlHelpers::ApplyOperationAndReloadPackages(const TArray<FString>& InFilenames,	const TFunctionRef<bool(const TArray<FString>&)>& InOperation, bool bReloadWorld, bool bInteractive)
{
#if WITH_ENGINE
	const double TimeStarted = FPlatformTime::Seconds();

	double TimeTakenFlush = 0;
	double TimeTakenReload = 0;
	double TimeTakenOperation = 0;
	double TimeTakenUnload = 0;

	TArray<FString> PackageNames;
	TArray<FString> PackageFilenames;
	TArray<FString> FilteredPackages;
	TArray<FString> NotFoundPackages;
	TArray<UPackage*> UnlinkPackages;

	/** 
	 * This is necessary to cover an edge case where the user reverts a deleted Level file.
	 * In that case PackageFilename_Internal() will not be able to resolve to the correct extension
	 * as the file is deleted and the package cannot be inspected
	 */
	TMap<FString, FString> MapPackageNamesToFilenames;

	bool bSuccess = false;

	// Normalize packagenames and filenames
	for (const FString& Filename : InFilenames)
	{
		FString Result;
		
		if (FPackageName::TryConvertFilenameToLongPackageName(Filename, Result))
		{
			FString Extension = FPaths::GetExtension(Filename);
			if (Extension == TEXT("umap"))
			{
				MapPackageNamesToFilenames.Add(Result, Filename);
			}

			PackageNames.Add(MoveTemp(Result));
		}
		else
		{
			PackageNames.Add(Filename);
		}
	}

	// If bReloadWorld=false, remove packages if they are loaded external packages or world
	// If bReloadWorld=true, include world packages to reload
	TSet<UPackage*> UniqueLoadedPackages;
	PackageNames.RemoveAll([&FilteredPackages, &UniqueLoadedPackages, &NotFoundPackages, &UnlinkPackages, bReloadWorld](const FString& PackageName) -> bool
	{
		UPackage* Package = FindPackage(NULL, *PackageName);
		
		if (Package != nullptr)
		{
			if (ISourceControlHost::Get().IsWorldPackage(Package))
			{
				if (!bReloadWorld)
				{
					FilteredPackages.Emplace(PackageName);
					return true; // remove the package
				}
			}
			else if (UObject* Asset = Package->FindAssetInPackage())
			{
				if (Asset->IsPackageExternal())
				{
					UPackage* WorldPackage = ISourceControlHost::Get().GetWorldPackage(Asset);
					const bool bIsAssetPartOfWorld = WorldPackage != nullptr;
					// In case this is an explicit world object/actor reload or just an external object unload/detach it 
					if (bReloadWorld || !bIsAssetPartOfWorld)
					{
						// detach linker on the object
						UnlinkPackages.Emplace(Package);

						// track its world for reloading - not the object package itself
						if (bIsAssetPartOfWorld)
						{
							UniqueLoadedPackages.Add(WorldPackage);
						}

						return false;
					}
					else
					{
						FilteredPackages.Emplace(PackageName);
						return true; // remove the package
					}
				}
			}

			UniqueLoadedPackages.Add(Package);
		}
		else
		{
			NotFoundPackages.Add(PackageName);
		}

		return false; // do not remove the package
	});

	if (!FilteredPackages.IsEmpty())
	{
		TStringBuilder<2048> Builder;
		Builder.Join(FilteredPackages, TEXT(", "));
		const FString Packages = *Builder;

		UE_LOGF(LogSourceControl, Warning, "This operation could not complete on the following map or external packages, please unload them before retrying : %ls", *Packages);
		return false;
	}

	// Reverting may reintroduce some packages, so we need to ensure they're picked up...
	if (!NotFoundPackages.IsEmpty() && bReloadWorld)
	{
		const FString& ExternalActorsFolderName = FPackagePath::GetExternalActorsFolderName();
		const FString& ExternalObjectsFolderName = FPackagePath::GetExternalObjectsFolderName();

		TArray<FString> ExternalFolderNames;
		ExternalFolderNames.Add(ExternalActorsFolderName);
		ExternalFolderNames.Add(ExternalObjectsFolderName);

		// Gather the ExternalPaths in which we're reintroducing packages...
		TSet<FString> NotFoundExternalPaths;
		for (const FString& ExternalFolderName : ExternalFolderNames)
		{
			for (const FString& PackageName : NotFoundPackages)
			{
				int32 Index = PackageName.Find(ExternalFolderName);
				if (Index != INDEX_NONE)
				{
					// Format: /<MountPoint>/__External<xxxxx>__/<Path/To/Level>/<X or XX>/<YY>/<Hash>
					// Result: /<MountPoint>/__External<xxxxx>__/<Path/To/Level>
					// The level may be in a subfolder, so strip the fixed hash segments rather than cutting at the first slash.

					FStringView ExternalPath(PackageName);

					int32 SlashIndex = INDEX_NONE;
					for (int32 HashSegment = 0; HashSegment < 3 && ExternalPath.FindLastChar(TEXT('/'), SlashIndex); ++HashSegment)
					{
						ExternalPath.LeftInline(SlashIndex);
					}

					if (ExternalPath.Len() > Index + ExternalFolderName.Len())
					{
						NotFoundExternalPaths.Add(FString(ExternalPath));
					}
				}
			}
		}

		// See if any of the loaded levels stores their external actors in any of those paths...
		ISourceControlHost::Get().GetWorldPackagesUsingExternalPaths(NotFoundExternalPaths, UniqueLoadedPackages);

		// ...or load them as dynamic imports from under their own path (e.g. entities saved as external files)
		ISourceControlHost::Get().GetWorldPackagesUsingDynamicImports(NotFoundPackages, UniqueLoadedPackages);
	}

	// Prepare the packages to be reverted...
	TArray<UPackage*> LoadedPackages = UniqueLoadedPackages.Array();

	// Make sure they are unlinked...
	UnlinkPackages.Append(LoadedPackages);
	if (UnlinkPackages.Num() > 0)
	{
		const double TimeStartedFlush = FPlatformTime::Seconds();

		TArray<UObject*> PackagesToResetLoaders;
		TArray<int32> PendingPackageRequestIds;
		PackagesToResetLoaders.Reserve(UnlinkPackages.Num());
		PendingPackageRequestIds.Reserve(UnlinkPackages.Num());
		for (UPackage* Package : UnlinkPackages)
		{
			PackagesToResetLoaders.Emplace(Package);

			if (!Package->IsFullyLoaded() && FPackageName::DoesPackageExist(Package->GetName()))
			{
				const int32 RequestId = LoadPackageAsync(Package->GetName(), FLoadPackageAsyncOptionalParams{ .PackagePriority = INT32_MAX });
				if (RequestId != INDEX_NONE)
				{
					PendingPackageRequestIds.Emplace(RequestId);
				}
			}
		}

		if (PendingPackageRequestIds.Num() > 0)
		{
			FlushAsyncLoading(PendingPackageRequestIds);
		}

		ResetLoaders(PackagesToResetLoaders);

		TimeTakenFlush = FPlatformTime::Seconds() - TimeStartedFlush;
	}

	for (int32 PackageIndex = 0; PackageIndex < PackageNames.Num(); PackageIndex++)
	{
		if (MapPackageNamesToFilenames.Contains(PackageNames[PackageIndex]))
		{
			PackageFilenames.Add(MapPackageNamesToFilenames[PackageNames[PackageIndex]]);
		}
		else
		{
			PackageFilenames.Add(PackageFilename(PackageNames[PackageIndex]));
		}
	}

	// Apply Operation
	{
		const double TimeStartedOperation = FPlatformTime::Seconds();

		bSuccess = InOperation(PackageFilenames);

		TimeTakenOperation = FPlatformTime::Seconds() - TimeStartedOperation;
	}

	// Reverting may have deleted some packages, so we need to delete those and unload them rather than re-load them...
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	TArray<TWeakObjectPtr<UObject>> ObjectsMissingOnDisk;
	LoadedPackages.RemoveAll([&](UPackage* InPackage) -> bool
		{
			const FString PackageExtension = InPackage->ContainsMap() ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension();
			const FString PackageFilename = FPackageName::LongPackageNameToFilename(InPackage->GetName(), PackageExtension);
			if (!FPaths::FileExists(PackageFilename))
			{
				TArray<FAssetData> Assets;
				AssetRegistryModule.Get().GetAssetsByPackageName(*InPackage->GetName(), Assets);

				for (const FAssetData& Asset : Assets)
				{
					if (UObject* ObjectToDelete = Asset.FastGetAsset())
					{
						ObjectsMissingOnDisk.Add(ObjectToDelete);
					}
				}
				return true; // remove package
			}
			return false; // keep package
		});

	// Hot-reload the new packages...
	if (LoadedPackages.Num() > 0)
	{
		const double TimeStartedReload = FPlatformTime::Seconds();

		// Bookmark save/restore is editor functionality; the editor binds it so this module needn't depend on UnrealEd.
		TSharedPtr<void> BookmarkScoped = GetSourceControlBeginBookmarkScopeDelegate().IsBound()
			? GetSourceControlBeginBookmarkScopeDelegate().Execute() : nullptr;
		TSharedPtr<void> AssetEditorReloadScoped = GetSourceControlBeginAssetEditorReloadScopeDelegate().IsBound()
			? GetSourceControlBeginAssetEditorReloadScopeDelegate().Execute() : nullptr;
		FScopedSlowTask SlowTaskScoped(1.f, NSLOCTEXT("SourceControl", "Reload", "Reloading..."));
		SlowTaskScoped.MakeDialog();
		SlowTaskScoped.EnterProgressFrame(1.f);
		SlowTaskScoped.ForceRefresh();

		// Split into world and non-world packages and reload them separately.
		TArray<UPackage*> LoadedWorldPackages;
		TArray<UPackage*> LoadedNonWorldPackages;
		LoadedWorldPackages.Reserve(LoadedPackages.Num());
		LoadedNonWorldPackages.Reserve(LoadedPackages.Num());

		for (UPackage* Package : LoadedPackages)
		{
			if (ISourceControlHost::Get().IsWorldPackage(Package))
			{
				LoadedWorldPackages.Add(Package);
			}
			else
			{
				LoadedNonWorldPackages.Add(Package);
			}
		}

		// Reload non world package(s).
		if (LoadedNonWorldPackages.Num() > 0)
		{
			FText OutReloadErrorMsg;
			GetSourceControlReloadPackagesDelegate().ExecuteIfBound(LoadedNonWorldPackages, OutReloadErrorMsg, bInteractive);
			if (!OutReloadErrorMsg.IsEmpty())
			{
				UE_LOGF(LogSourceControl, Warning, "%ls", *OutReloadErrorMsg.ToString());
			}
		}

		// Reload world package(s).
		if (LoadedWorldPackages.Num() > 0)
		{
			FText OutReloadErrorMsg;
			GetSourceControlReloadPackagesDelegate().ExecuteIfBound(LoadedWorldPackages, OutReloadErrorMsg, bInteractive);
			if (!OutReloadErrorMsg.IsEmpty())
			{
				UE_LOGF(LogSourceControl, Warning, "%ls", *OutReloadErrorMsg.ToString());
			}
		}

		TimeTakenReload = FPlatformTime::Seconds() - TimeStartedReload;
	}

	// A world reload might have already deleted some objects, so check which missing ones are still valid.
	TArray<UObject*> ObjectsToDelete;
	if (ObjectsMissingOnDisk.Num() > 0)
	{
		for (TWeakObjectPtr<UObject> Object : ObjectsMissingOnDisk)
		{
			if (UObject* ObjectToDelete = Object.Get())
			{
				ObjectsToDelete.Add(ObjectToDelete);
			}
		}
	}

	// Delete and Unload assets...
	if (ObjectsToDelete.Num() > 0)
	{
		const double TimeStartedUnload = FPlatformTime::Seconds();

		const int32 NumDeleted = GetSourceControlDeleteObjectsDelegate().IsBound()
			? GetSourceControlDeleteObjectsDelegate().Execute(ObjectsToDelete) : 0;
		if (NumDeleted != ObjectsToDelete.Num())
		{
			UE_LOGF(LogSourceControl, Warning, "Failed to unload some assets.");
		}

		TimeTakenUnload = FPlatformTime::Seconds() - TimeStartedUnload;
	}


	// Re-cache the SCC state...
	ISourceControlModule::Get().GetProvider().Execute(ISourceControlOperation::Create<FUpdateStatus>(), PackageFilenames, EConcurrency::Asynchronous);

	// Log timings...
	const double TimeTaken = FPlatformTime::Seconds() - TimeStarted;
	if (TimeTaken > 1.f)
	{
		TStringBuilder<512> TimingMessage;
		TimingMessage.Appendf(TEXT("ApplyOperationAndReloadPackages on %d file(s) took %.3fs"), InFilenames.Num(), TimeTaken);
		if (TimeTakenOperation > 0)
		{
			TimingMessage.Appendf(TEXT(" - operation: %.3fs"), TimeTakenOperation);
		}
		if (TimeTakenReload > 0)
		{
			TimingMessage.Appendf(TEXT(" - reload: %.3fs"), TimeTakenReload);
		}
		if (TimeTakenFlush > 0)
		{
			TimingMessage.Appendf(TEXT(" - flush: %.3fs"), TimeTakenFlush);
		}
		if (TimeTakenUnload > 0)
		{
			TimingMessage.Appendf(TEXT(" - unload: %.3fs"), TimeTakenUnload);
		}
		if (bReloadWorld)
		{
			TimingMessage.Appendf(TEXT(" - ReloadWorld"));
		}
		UE_LOGF(LogSourceControl, Log, "%ls", *TimingMessage);

		TArray<FAnalyticsEventAttribute> Attributes;
		Attributes.Emplace(TEXT("Duration.Seconds"), TimeTaken);
		Attributes.Emplace(TEXT("Duration.Seconds.Operation"), TimeTakenOperation);
		Attributes.Emplace(TEXT("Duration.Seconds.Reload"), TimeTakenReload);
		Attributes.Emplace(TEXT("Duration.Seconds.Flush"), TimeTakenFlush);
		Attributes.Emplace(TEXT("Duration.Seconds.Unload"), TimeTakenUnload);
		ISourceControlHost::Get().RecordAnalyticsEvent("Editor.Usage.SourceControl.ApplyOperationAndReloadPackages", Attributes);
	}

	return bSuccess;
#else
	// Packages are only reloaded when there is an engine to reload them into.
	return InOperation(InFilenames);
#endif
}

TArray<FString> USourceControlHelpers::GetSourceControlLocations(const bool bContentOnly)
{
	TArray<FString> SourceControlLocations;

	TArray<FSourceControlProjectInfo> CustomProjects = ISourceControlModule::Get().GetCustomProjects();
	if (CustomProjects.IsEmpty())
	{
		TArray<FString> RootPaths;
		FPackageName::QueryRootContentPaths(RootPaths);
		for (const FString& RootPath : RootPaths)
		{
			const FString RootPathOnDisk = FPackageName::LongPackageNameToFilename(RootPath);
			SourceControlLocations.Add(FPaths::ConvertRelativePathToFull(RootPathOnDisk));
		}

		if (!bContentOnly)
		{
			SourceControlLocations.Add(FPaths::ConvertRelativePathToFull(FPaths::ProjectConfigDir()));
			SourceControlLocations.Add(FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()));
		}
	}
	else
	{
		for (FSourceControlProjectInfo& ProjectInfo : CustomProjects)
		{
			for (FString& ContentDir : ProjectInfo.ContentDirectories)
			{
				SourceControlLocations.Add(FPaths::ConvertRelativePathToFull(MoveTemp(ContentDir)));
			}
			if (!bContentOnly)
			{
				SourceControlLocations.Add(FPaths::ConvertRelativePathToFull(MoveTemp(ProjectInfo.ProjectDirectory)));
			}
		}
	}

	return SourceControlLocations;
}

static bool ListRevertablePackages(TArray<FString>& OutRevertablePackageFiles)
{
	if (!ISourceControlModule::Get().IsEnabled() || !ISourceControlModule::Get().GetProvider().IsAvailable())
	{
		return false;
	}

	// Update status for all packages
	TArray<FString> ContentLocations = USourceControlHelpers::GetSourceControlLocations(/*bContentOnly*/true);
	
	ISourceControlProvider& SourceControlProvider = ISourceControlModule::Get().GetProvider();
	if (SourceControlProvider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), ContentLocations) != ECommandResult::Succeeded)
	{
		return false;
	}

	// Get a list of all the revertable packages from the cache
	SourceControlProvider.GetCachedStateByPredicate(
		[&OutRevertablePackageFiles, &ContentLocations](const FSourceControlStateRef& State)
		{
			if (State->IsAdded() || State->IsModified() || State->IsDeleted() || State->IsConflicted() || State->CanCheckIn() || State->IsCheckedOut() || State->CanRevert())
			{
				const FString& Filename = State->GetFilename();
				const FString Extension = FPaths::GetExtension(Filename);

				const bool bIsPackage = FPackageName::IsPackageExtension(*Extension);
				const bool bIsContent = Algo::AnyOf(ContentLocations, [&Filename](const FString& Location) { return FPathViews::IsParentPathOf(Location, Filename); });
				if (bIsPackage && bIsContent)
				{
					OutRevertablePackageFiles.Add(Filename);
				}
			}

			return false;
		}
	);

	return true;
}

bool USourceControlHelpers::RevertAllChangesAndReloadWorld()
{
	TArray<FString> PackageFilesToReload;
	ListRevertablePackages(PackageFilesToReload);

	return RevertAndReloadPackages(PackageFilesToReload, /*bRevertAll=*/true, /*bReloadWorld=*/true);
}

bool USourceControlHelpers::RevertAndReloadPackages(const TArray<FString>& InPackagesToRevert, bool bRevertAll, bool bReloadWorld)
{
	TArray<FString> PackagesToRevert;
	PackagesToRevert.Append(InPackagesToRevert);
	PackagesToRevert.Append(SourceControlHelpersInternal::CollectDependentPackagesForRevert(PackagesToRevert));

	auto RevertOperation = [bRevertAll](const TArray<FString>& InPackagesToRevert) -> bool
	{
		auto OperationCompleteCallback = FSourceControlOperationComplete::CreateLambda([InPackagesToRevert](const FSourceControlOperationRef& Operation, ECommandResult::Type InResult)
		{
			if (Operation->GetName() == TEXT("Revert"))
			{
				TSharedRef<FRevert> RevertOperation = StaticCastSharedRef<FRevert>(Operation);
				ISourceControlModule::Get().GetOnFilesDeleted().Broadcast(RevertOperation->GetDeletedFiles());

				// The revert may have caused added files to return to an uncontrolled state when not deleting newly added files
				// Handle that here, and return any newly uncontrolled files to the default uncontrolled changelist so they're not left in limbo
				if (GIsEditor && !RevertOperation->ShouldDeleteNewFiles())
				{
					TArray<FSourceControlStateRef> SCStates;
					if (ISourceControlModule::Get().GetProvider().GetState(InPackagesToRevert, SCStates, EStateCacheUsage::ForceUpdate) == ECommandResult::Succeeded)
					{
						TArray<FString> NewlyUncontrolledFiles;
						for (const FSourceControlStateRef& SCState : SCStates)
						{
							if (!SCState->IsSourceControlled())
							{
								NewlyUncontrolledFiles.Add(SCState->GetFilename());
							}
						}

						if (NewlyUncontrolledFiles.Num() > 0)
						{
							FScopedDisableSourceControl DisableSourceControl;
							GetSourceControlMarkFilesForAddDelegate().ExecuteIfBound(NewlyUncontrolledFiles);
						}
					}
				}
			}
		});

		auto RevertOperation = ISourceControlOperation::Create<FRevert>();

		if (bRevertAll)
		{
			RevertOperation->SetRevertAll(true);
		}

		return ISourceControlModule::Get().GetProvider().Execute(RevertOperation, InPackagesToRevert, EConcurrency::Synchronous, OperationCompleteCallback) == ECommandResult::Succeeded;
	};

	return ApplyOperationAndReloadPackages(PackagesToRevert,RevertOperation, bReloadWorld);
}
#endif //!WITH_EDITOR

bool USourceControlHelpers::RevertFiles(const TArray<FString>& InFiles,	bool bSilent)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	// Determine file type and ensure they are in form source control wants
	// Even if some files were skipped, still apply to the others
	TArray<FString> SCFiles;
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, SCFiles, bSilent);
	const int32 NumFiles = SCFiles.Num();

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);
	if (!Provider)
	{
		// Error or can't communicate with source control
		return false;
	}

	TArray<FSourceControlStateRef> SCStates;
	Provider->GetState(SCFiles, SCStates, EStateCacheUsage::ForceUpdate);

	TArray<FString> SCFilesToRevert;
	for (int32 Index = 0; Index < NumFiles; ++Index)
	{
		FString SCFile = SCFiles[Index];
		FSourceControlStateRef SCState = SCStates[Index];

		// Less error checking and info is made for multiple files than the single file version.
		// This multi-file version could be made similarly more sophisticated.
		if (SCState->CanRevert())
		{
			SCFilesToRevert.Add(SCFile);
		}
	}

	bool bSuccess = !bFilesSkipped;
	if (SCFilesToRevert.Num())
	{
		bSuccess &= Provider->Execute(ISourceControlOperation::Create<FRevert>(), SCFilesToRevert) == ECommandResult::Succeeded;
	}

	return bSuccess;
}


bool USourceControlHelpers::RevertUnchangedFile(const FString& InFile, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	// Only revert file if they haven't had any changes made

	// Stuff single file in array for functions that require array
	TArray<FString> InFiles;
	InFiles.Add(SCFile);

	RevertUnchangedFiles(*Provider, InFiles);

	// Assume it succeeded
	return true;
}


bool USourceControlHelpers::RevertUnchangedFiles(const TArray<FString>& InFiles, bool bSilent)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	// Determine file types and ensure they are in form source control wants
	TArray<FString> FilePaths;
	SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, FilePaths, bSilent);

	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	// Less error checking and info is made for multiple files than the single file version.
	// This multi-file version could be made similarly more sophisticated.

	// Only revert files if they haven't had any changes made
	RevertUnchangedFiles(*Provider, FilePaths);

	// Assume it succeeded
	return true;
}


bool USourceControlHelpers::CheckInFile(const FString& InFile, const FString& InDescription, bool bSilent, bool bKeepCheckedOut)
{
	// Determine file type and ensure it is in form source control wants
	FString SCFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InFile, bSilent);

	if (SCFile.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	TSharedRef<FCheckIn> CheckInOp = ISourceControlOperation::Create<FCheckIn>();
	CheckInOp->SetDescription(FText::FromString(InDescription));

	CheckInOp->SetKeepCheckedOut(bKeepCheckedOut);

	ECommandResult::Type Result = Provider->Execute(CheckInOp, SCFile);

	return Result == ECommandResult::Succeeded;
}


bool USourceControlHelpers::CheckInFiles(const TArray<FString>& InFiles, const FString& InDescription, bool bSilent, bool bKeepCheckedOut)
{
	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	TArray<FString> FilePaths;

	// Even if some files were skipped, still apply to the others
	bool bFilesSkipped = !SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, FilePaths, bSilent);

	// Less error checking and info is made for multiple files than the single file version.
	// This multi-file version could be made similarly more sophisticated.
	TSharedRef<FCheckIn> CheckInOp = ISourceControlOperation::Create<FCheckIn>();
	CheckInOp->SetDescription(FText::FromString(InDescription));

	CheckInOp->SetKeepCheckedOut(bKeepCheckedOut);

	ECommandResult::Type Result = Provider->Execute(CheckInOp, FilePaths);

	return !bFilesSkipped && (Result == ECommandResult::Succeeded);
}


bool USourceControlHelpers::CopyFile(const FString& InSourcePath, const FString& InDestPath, bool bSilent)
{
	// Determine file type and ensure it is in form source control wants
	FString SCSource = SourceControlHelpersInternal::ConvertFileToQualifiedPath(InSourcePath, bSilent);

	if (SCSource.IsEmpty())
	{
		return false;
	}

	// Determine file type and ensure it is in form source control wants
	FString SCSourcExt(FPaths::GetExtension(SCSource, true));
	FString SCDest(SourceControlHelpersInternal::ConvertFileToQualifiedPath(InDestPath, bSilent, /*bAllowDirectories*/false, *SCSourcExt));

	if (SCDest.IsEmpty())
	{
		return false;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);

	if (!Provider)
	{
		return false;
	}

	TSharedRef<FCopy> CopyOp = ISourceControlOperation::Create<FCopy>();
	CopyOp->SetDestination(SCDest);

	ECommandResult::Type Result = Provider->Execute(CopyOp, SCSource);

	return Result == ECommandResult::Succeeded;
}

TArray<FSourceControlState> USourceControlHelpers::QueryFileStates(const TArray<FString> InFiles, bool bSilent, bool bUseSourceControlStateCache)
{
	TArray<FSourceControlState> States;

	SourceControlHelpersInternal::RunQueryFileStates(InFiles, EConcurrency::Synchronous, bSilent, bUseSourceControlStateCache,
		[&States](FSourceControlState FileStateOut)
		{
			States.Emplace(MoveTemp(FileStateOut));
		});

	return States;
}

FSourceControlState USourceControlHelpers::QueryFileState(const FString& InFile, bool bSilent, bool bUseSourceControlStateCache)
{
	FSourceControlState State;
	State.Filename = InFile;
	SourceControlHelpersInternal::RunQueryFileStates(TArray<FString> {InFile}, EConcurrency::Synchronous, bSilent, bUseSourceControlStateCache,
		[&State](FSourceControlState FileStateOut)
		{
			State = MoveTemp(FileStateOut);
		});

	return State;
}

void USourceControlHelpers::AsyncQueryFileStates(FQueryFileStateDelegate FileStateCallback, TArray<FString> InFiles, bool bSilent)
{
	bool constexpr bUseCachedSourceControlState = false;
	SourceControlHelpersInternal::RunQueryFileStates(InFiles, EConcurrency::Asynchronous, bSilent, bUseCachedSourceControlState,
		[FileStateCallback](FSourceControlState InState)
		{
			FileStateCallback.ExecuteIfBound(InState);
		});
}

void USourceControlHelpers::AsyncQueryFileState(FQueryFileStateDelegate FileStateCallback, const FString& InFile, bool bSilent)
{
	AsyncQueryFileStates(FileStateCallback, TArray<FString> {InFile}, bSilent);
}

bool USourceControlHelpers::GetFileHistoryInDateRange(const TArray<FString>& InFiles, const FDateTime& InStartDate, const FDateTime& InEndDate, TArray<FSourceControlFileRevision>& OutRevisions, bool bSilent)
{
	OutRevisions.Reset();

	TMap<FString, TArray<TSharedRef<ISourceControlRevision>>> RevisionsPerFile;
	const bool bSuccess = GetFileHistoryInDateRange(InFiles, InStartDate, InEndDate, RevisionsPerFile, bSilent);

	for (const TPair<FString, TArray<TSharedRef<ISourceControlRevision>>>& FileRevisions : RevisionsPerFile)
	{
		for (const TSharedRef<ISourceControlRevision>& Revision : FileRevisions.Value)
		{
			OutRevisions.Emplace(*Revision, FileRevisions.Key);
		}
	}

	return bSuccess;
}

bool USourceControlHelpers::GetFileHistoryInDateRange(const TArray<FString>& InFiles, const FDateTime& InStartDate, const FDateTime& InEndDate, TMap<FString, TArray<TSharedRef<ISourceControlRevision>>>& OutRevisions, bool bSilent)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USourceControlHelpers::GetFileHistoryInDateRange);

	OutRevisions.Reset();

	// If we have nothing to process, exit immediately
	if (InFiles.IsEmpty())
	{
		return true;
	}

	// Ensure source control system is up and running
	ISourceControlProvider* Provider = SourceControlHelpersInternal::VerifySourceControl(bSilent);
	if (!Provider)
	{
		// Error or can't communicate with source control
		return false;
	}

	if (InStartDate > InEndDate)
	{
		FFormatNamedArguments Arguments;
		Arguments.Add(TEXT("StartDate"), FText::FromString(InStartDate.ToString()));
		Arguments.Add(TEXT("EndDate"), FText::FromString(InEndDate.ToString()));
		SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("InvalidHistoryDateRange", "Invalid history date range: start date {StartDate} is after end date {EndDate}."), Arguments), bSilent);

		return false;
	}

	TArray<FString> SCFiles;

	SourceControlHelpersInternal::ConvertFilesToQualifiedPaths(InFiles, SCFiles, bSilent);
	if (SCFiles.IsEmpty())
	{
		return false;
	}

	FScopedSlowTask SlowTaskScoped(1.f, LOCTEXT("GatheringFileHistory", "Gathering file history from revision control..."));
	SlowTaskScoped.MakeDialog();
	SlowTaskScoped.EnterProgressFrame(1.f);
	SlowTaskScoped.ForceRefresh();

	TSharedRef<FUpdateStatus> UpdateStatusOperation = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateStatusOperation->SetUpdateHistory(true);

	if (Provider->Execute(UpdateStatusOperation, SCFiles, EConcurrency::Synchronous) != ECommandResult::Succeeded)
	{
		SourceControlHelpersInternal::LogError(LOCTEXT("CouldNotGetFileHistory", "Could not retrieve file history from revision control."), bSilent);

		return false;
	}

	for (const FString& SCFile : SCFiles)
	{
		if (OutRevisions.Contains(SCFile))
		{
			// File was specified more than once
			continue;
		}

		TArray<TSharedRef<ISourceControlRevision>>& FileRevisions = OutRevisions.Add(SCFile);

		// Follow the file back through the branches it originated from, as the history window does
		TSet<FString> VisitedFiles;
		FString FileToQuery = SCFile;
		FDateTime BranchDate = FDateTime::MaxValue();

		while (!FileToQuery.IsEmpty())
		{
			bool bAlreadyVisited = false;
			VisitedFiles.Add(FileToQuery, &bAlreadyVisited);
			if (bAlreadyVisited)
			{
				break;
			}

			// The provider caches the history of branch sources when updating the history of the original files
			FSourceControlStatePtr SCState = Provider->GetState(FileToQuery, EStateCacheUsage::Use);
			FileToQuery.Reset();

			const int32 HistorySize = SCState.IsValid() ? SCState->GetHistorySize() : 0;
			if (HistorySize == 0)
			{
				break;
			}

			for (int32 Index = 0; Index < HistorySize; Index++)
			{
				const TSharedPtr<ISourceControlRevision> Revision = SCState->GetHistoryItem(Index);

				// Revisions of a branch source made after the branch occurred are not part of this file's history
				if (Revision.IsValid() && Revision->GetDate() <= BranchDate && Revision->GetDate() >= InStartDate && Revision->GetDate() <= InEndDate)
				{
					FileRevisions.Add(Revision.ToSharedRef());
				}
			}

			// Check to see if the origin of this file is a branch, and continue with the history from the branch point
			const TSharedPtr<ISourceControlRevision> InitialRevision = SCState->GetHistoryItem(HistorySize - 1);
			if (InitialRevision.IsValid() && InitialRevision->GetDate() > InStartDate)
			{
				const TSharedPtr<ISourceControlRevision> BranchSource = InitialRevision->GetBranchSource();
				if (BranchSource.IsValid())
				{
					FileToQuery = BranchSource->GetFilename();
					BranchDate = FMath::Min(BranchDate, InitialRevision->GetDate());
				}
			}
		}
	}

	return OutRevisions.Num() > 0;
}

namespace
{
	void RaiseScriptError(const FString& Message)
	{
		ISourceControlHost::Get().RaiseScriptError(Message);
	}

	FString WithOperationErrors(const FString& Message, const FSourceControlOperationRef& Operation)
	{
		const TArray<FText>& ErrorMessages = Operation->GetResultInfo().ErrorMessages;
		if (ErrorMessages.IsEmpty())
		{
			return Message;
		}

		FString Result = Message + TEXT(":");
		for (const FText& Error : ErrorMessages)
		{
			Result += TEXT("\n  ") + Error.ToString();
		}
		return Result;
	}

	void FailUnlessComplete(UAsyncFunctionResult& Result, const FString& Error)
	{
		if (!Result.bIsComplete)
		{
			Result.SetError(Error);
		}
	}

	// Git also reports disabled when it cannot find a repository.
	const TCHAR* const SourceControlOffError = TEXT("source control is disabled or not configured; ask the user to check the provider settings under Revision Control > Connect to Revision Control");
	const TCHAR* const SourceControlOfflineError = TEXT("source control is unavailable; call Connect to reconnect");

	/** Returns why the tools cannot use the provider, or an empty string when they can. */
	FString RefuseUnusableProvider(const ISourceControlProvider& Provider)
	{
		if (!Provider.IsEnabled())
		{
			return SourceControlOffError;
		}
		return Provider.IsAvailable() ? FString() : FString(SourceControlOfflineError);
	}

	/**
	 * A synchronous provider command ticks the provider until it answers, and every tick runs the completion of each finished
	 * queued command, including ones that load or validate assets. That is fatal while a package is saving or garbage collection
	 * holds the object hash lock, so read tools do not issue one then. Returns the retryable error, or an empty string when the
	 * command may run.
	 */
	FString RefuseSynchronousCommand(const TCHAR* Subject)
	{
		return UE::IsFindObjectAllowed() ? FString()
			: FString::Printf(TEXT("%s cannot be refreshed while a package is saving or garbage collection is running; retry when it finishes"), Subject);
	}

	/**
	 * A completion runs inside a package save when a synchronous provider command elsewhere ticks the provider. Wraps the
	 * completion of a read whose result touches objects, loads or validators so that it completes with the retryable error then.
	 */
	template <typename SucceededFunc>
	auto RefuseCompletionWhileSaving(const TCHAR* Subject, SucceededFunc OnSucceeded)
	{
		return [Subject, OnSucceeded = MoveTemp(OnSucceeded)](auto& Result, const auto& CompletedOperation)
		{
			if (!UE::IsFindObjectAllowed())
			{
				Result.SetError(FString::Printf(TEXT("%s cannot be completed while a package is saving or garbage collection is running; retry when it finishes"), Subject));
				return;
			}
			OnSucceeded(Result, CompletedOperation);
		};
	}

	template <typename ResultType, typename OperationType, typename SucceededFunc>
	void ExecuteAsync(
		ResultType& Result,
		ISourceControlProvider& Provider,
		const TSharedRef<OperationType>& Operation,
		FSourceControlChangelistPtr Changelist,
		const TArray<FString>& Files,
		const FString& FailureMessage,
		SucceededFunc OnSucceeded)
	{
		const ECommandResult::Type Dispatch = Provider.Execute(
			Operation, Changelist, Files, EConcurrency::Asynchronous,
			FSourceControlOperationComplete::CreateLambda(
				[ResultRef = TStrongObjectPtr<ResultType>(&Result), FailureMessage, OnSucceeded](const FSourceControlOperationRef& CompletedOperation, ECommandResult::Type Outcome)
				{
					if (Outcome != ECommandResult::Succeeded)
					{
						ResultRef->SetError(WithOperationErrors(FailureMessage, CompletedOperation));
						return;
					}
					OnSucceeded(*ResultRef, StaticCastSharedRef<OperationType>(CompletedOperation));
				}));
		if (Dispatch != ECommandResult::Succeeded)
		{
			FailUnlessComplete(Result, FailureMessage);
		}
	}

	void RunWhenAssetRegistryReady(UAsyncFunctionResult& Result, const FString& TimeoutError, TFunction<void()>&& Action)
	{
		constexpr double TimeoutSeconds = 60.0;
		constexpr float PollIntervalSeconds = 0.25f;

		IAssetRegistry* AssetRegistry = IAssetRegistry::Get();
		if (!AssetRegistry || !AssetRegistry->IsLoadingAssets())
		{
			Action();
			return;
		}

		const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
		FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateLambda(
				[ResultRef = TStrongObjectPtr<UAsyncFunctionResult>(&Result), TimeoutError, Action = MoveTemp(Action), Deadline](float)
				{
					IAssetRegistry* Registry = IAssetRegistry::Get();
					if (Registry && Registry->IsLoadingAssets())
					{
						if (FPlatformTime::Seconds() < Deadline)
						{
							return true;
						}
						ResultRef->SetError(TimeoutError);
						return false;
					}
					Action();
					return false;
				}),
			PollIntervalSeconds);
	}

	bool IsExistingAsset(const FString& AssetPath)
	{
		if (AssetPath.IsEmpty())
		{
			return false;
		}
		// Package existence also covers packages the asset registry does not index, such as external actors.
		return FPackageName::DoesPackageExist(FPackageName::ObjectPathToPackageName(AssetPath));
	}

	// Unlike TryConvertFilenameToLongPackageName, fails for a path outside every mounted content root instead of returning it unchanged.
	// Also fails for files that are not packages, such as config files under the mounted /Config/ root.
	bool TryGetMountedPackageName(const FString& FilePath, FString& OutPackageName)
	{
		const FString Extension = FPaths::GetExtension(FilePath, /*bIncludeDot=*/true);
		if (FPackageName::IsPackageExtension(*Extension) || FPackageName::IsTextPackageExtension(*Extension))
		{
			return FPackageName::TryConvertToMountedPath(FilePath, nullptr, &OutPackageName, nullptr, nullptr, nullptr);
		}
		return false;
	}

	ISourceControlProvider* GetChangelistProvider(FString& OutError)
	{
		ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
		if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
		{
			OutError = Refusal;
			return nullptr;
		}
		if (!Provider.UsesChangelists())
		{
			OutError = TEXT("the active source-control provider does not use changelists");
			return nullptr;
		}
		return &Provider;
	}

	bool RefreshChangelists(ISourceControlProvider& Provider, TArray<FSourceControlChangelistRef>& OutChangelists, FString& OutError)
	{
		OutError = RefuseSynchronousCommand(TEXT("Pending changelists"));
		if (!OutError.IsEmpty())
		{
			return false;
		}

		TSharedRef<FUpdatePendingChangelistsStatus> UpdateOp =
			ISourceControlOperation::Create<FUpdatePendingChangelistsStatus>();
		UpdateOp->SetUpdateAllChangelists(true);
		UpdateOp->SetUpdateFilesStates(true);
		UpdateOp->SetUpdateShelvedFilesStates(true);
		if (Provider.Execute(UpdateOp, EConcurrency::Synchronous) != ECommandResult::Succeeded)
		{
			OutError = TEXT("failed to refresh the pending changelists");
			return false;
		}
		OutChangelists = Provider.GetChangelists(EStateCacheUsage::Use);
		return true;
	}

	struct FPendingChangelist
	{
		ISourceControlProvider* Provider = nullptr;
		FSourceControlChangelistPtr Changelist;
		FSourceControlChangelistStatePtr State;
	};

	// State is null when the provider cannot report it; callers that need it check it themselves.
	TValueOrError<FPendingChangelist, FString> ResolvePendingChangelist(const FString& ChangelistId)
	{
		FString ProviderError;
		ISourceControlProvider* Provider = GetChangelistProvider(ProviderError);
		if (!Provider)
		{
			return MakeError(ProviderError);
		}

		TArray<FSourceControlChangelistRef> Changelists;
		FString RefreshError;
		if (!RefreshChangelists(*Provider, Changelists, RefreshError))
		{
			return MakeError(MoveTemp(RefreshError));
		}
		const FSourceControlChangelistRef* Found = Changelists.FindByPredicate(
			[&ChangelistId](const FSourceControlChangelistRef& Candidate)
			{
				return Candidate->GetIdentifier() == ChangelistId;
			});
		if (!Found)
		{
			return MakeError(FString::Printf(TEXT("changelist does not exist: %s"), *ChangelistId));
		}

		FPendingChangelist Pending;
		Pending.Provider = Provider;
		Pending.Changelist = *Found;
		Pending.State = Provider->GetState(*Found, EStateCacheUsage::Use);
		return MakeValue(MoveTemp(Pending));
	}

	bool ValidateChangelistNow(const FSourceControlChangelistRef& Changelist, FSourceControlChangelistValidationResult& OutResult, FString& OutError)
	{
		// Validation loads assets and looks up classes, which is fatal during a package write.
		if (!UE::IsFindObjectAllowed())
		{
			OutError = TEXT("The changelist cannot be validated while a package is saving or garbage collection is running.");
			return false;
		}

		const FSourceControlPreSubmitChangelistValidationExDelegate Validation = ISourceControlModule::Get().GetRegisteredPreSubmitChangelistValidationEx();
		if (!Validation.IsBound())
		{
			OutError = TEXT("no changelist validator is registered");
			return false;
		}

		FSourceControlValidationDelegateResult ValidationResult;
		ValidationResult.bSilent = true;
		Validation.Execute(Changelist, ValidationResult);

		OutResult.Verdict = ValidationResult.Result;
		for (const FText& Error : ValidationResult.Errors)
		{
			OutResult.Errors.Add(Error.ToString());
		}
		for (const FText& Warning : ValidationResult.Warnings)
		{
			OutResult.Warnings.Add(Warning.ToString());
		}
		return true;
	}

	// A clean tracked file has nothing to move, so moving it would silently no-op or fail provider-side; reporting it here gives the caller a clear error.
	bool ResolvePendingFiles(const TArray<FString>& Entries, TArray<FString>& OutLocalFiles, FString& OutError)
	{
		OutLocalFiles.Reset(Entries.Num());
		if (!Entries.IsEmpty())
		{
			OutError = RefuseSynchronousCommand(TEXT("Source control state"));
			if (!OutError.IsEmpty())
			{
				return false;
			}
		}
		for (const FString& Entry : Entries)
		{
			// Checked first, so the error cannot reveal whether a refused file exists.
			const FString LocalFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(Entry, /*bSilent=*/true);
			if (!LocalFile.IsEmpty())
			{
				const TValueOrError<void, FString> PathCheck = UE::SourceControl::Private::ToolPathPermissions::CheckFiles(
					{ LocalFile }, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write, { Entry });
				if (PathCheck.HasError())
				{
					OutError = PathCheck.GetError();
					return false;
				}
			}

			const FSourceControlState State = USourceControlHelpers::QueryFileState(Entry, /*bSilent=*/true);
			if (!State.bIsValid)
			{
				OutError = FString::Printf(
					TEXT("cannot resolve '%s' to a file or query its source-control state"), *Entry);
				return false;
			}
			if (!State.bIsCheckedOut && !State.bIsAdded && !State.bIsDeleted)
			{
				OutError = FString::Printf(
					TEXT("%s has nothing pending to move into a changelist"), *Entry);
				return false;
			}
			OutLocalFiles.Add(State.Filename);
		}
		return true;
	}
}

UAsyncFunctionResultVoid* USourceControlHelpers::Connect()
{
	using namespace UE::AsyncFunctionResult;

	// Unlike the other operations, this one must run while source control is unavailable: that is what it repairs.
	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (!Provider.IsEnabled())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(SourceControlOffError);
	}

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	ExecuteAsync(*AsyncResult, Provider, ISourceControlOperation::Create<FConnect>(), nullptr, TArray<FString>(),
		TEXT("failed to connect to source control"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FConnect>&)
		{
			// A provider can report the connect as succeeded while it stays offline, so check what it reports now.
			if (!ISourceControlModule::Get().GetProvider().IsAvailable())
			{
				Result.SetError(TEXT("connected, but source control is still unavailable"));
				return;
			}
			Result.SetCompleted();
		});

	return AsyncResult;
}

FSourceControlAssetState USourceControlHelpers::GetAssetSourceControlState(const FString& AssetPath)
{
	FSourceControlAssetState Result;
	if (!IsExistingAsset(AssetPath) || !UE::SourceControl::Private::ToolPathPermissions::CanReadPackage(FPackageName::ObjectPathToPackageName(AssetPath)))
	{
		RaiseScriptError(FString::Printf(TEXT("Asset does not exist: '%s'"), *AssetPath));
		return Result;
	}

	if (const FString Refusal = RefuseSynchronousCommand(TEXT("Source control state")); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return Result;
	}

	const FSourceControlState State = QueryFileState(FPackageName::ObjectPathToPackageName(AssetPath), /*bSilent=*/true);
	if (!State.bIsValid)
	{
		const FString Reason = SourceControlHelpersInternal::LastErrorText.IsEmpty()
			? FString(TEXT("the provider returned no state"))
			: SourceControlHelpersInternal::LastErrorText.ToString();
		RaiseScriptError(FString::Printf(TEXT("cannot read the source-control state of '%s': %s"), *AssetPath, *Reason));
		return Result;
	}

	Result.bIsSourceControlled = State.bIsSourceControlled;
	Result.bCanEdit = !State.bIsCheckedOutOther;
	Result.CheckedOutBy = State.CheckedOutOther;
	return Result;
}

UAsyncFunctionResultSourceControlRevisions* USourceControlHelpers::ListAssetRevisions(const FString& AssetPath)
{
	using namespace UE::AsyncFunctionResult;

	if (!IsExistingAsset(AssetPath) || !UE::SourceControl::Private::ToolPathPermissions::CanReadPackage(FPackageName::ObjectPathToPackageName(AssetPath)))
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlRevisions>(FString::Printf(
			TEXT("Asset does not exist: '%s'"), *AssetPath));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlRevisions>(Refusal);
	}

	const FString LocalFilePath = SourceControlHelpersInternal::ConvertFileToQualifiedPath(FPackageName::ObjectPathToPackageName(AssetPath), /*bSilent=*/true);
	if (LocalFilePath.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlRevisions>(FString::Printf(
			TEXT("cannot resolve content path to file: %s"), *AssetPath));
	}

	UAsyncFunctionResultSourceControlRevisions* AsyncResult = NewObject<UAsyncFunctionResultSourceControlRevisions>();

	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetUpdateHistory(true);

	ExecuteAsync(*AsyncResult, Provider, UpdateOp, nullptr, TArray<FString>{ LocalFilePath },
		FString::Printf(TEXT("failed to query source control history for %s"), *AssetPath),
		RefuseCompletionWhileSaving(TEXT("The asset revision list"), [AssetPath, LocalFilePath](UAsyncFunctionResultSourceControlRevisions& Result, const TSharedRef<FUpdateStatus>&)
		{
			FSourceControlStatePtr State = ISourceControlModule::Get().GetProvider().GetState(LocalFilePath, EStateCacheUsage::Use);
			if (!State.IsValid() || State->GetHistorySize() == 0)
			{
				Result.SetError(FString::Printf(TEXT("no checked-in version on file for %s"), *AssetPath));
				return;
			}

			const int32 Count = State->GetHistorySize();
			TArray<FSourceControlRevisionInfo> Revisions;
			Revisions.Reserve(Count);
			for (int32 Index = 0; Index < Count; ++Index)
			{
				TSharedPtr<ISourceControlRevision> Item = State->GetHistoryItem(Index);
				if (!Item.IsValid())
				{
					continue;
				}
				FSourceControlRevisionInfo& Info = Revisions.AddDefaulted_GetRef();
				Info.Revision = Item->GetRevision();
				Info.Changelist = Item->GetCheckInIdentifier();
				Info.UserName = Item->GetUserName();
				Info.Date = Item->GetDate();
				Info.Description = Item->GetDescription();
				Info.Action = Item->GetAction();
			}
			Result.SetValue(MoveTemp(Revisions));
		}));

	return AsyncResult;
}

TArray<FString> USourceControlHelpers::GetCheckedOutAssets()
{
	TArray<FString> Result;

	ISourceControlModule& SourceControlModule = ISourceControlModule::Get();
	if (!SourceControlModule.IsEnabled())
	{
		// Login can temporarily disable the module while the provider is still enabled.
		RaiseScriptError(SourceControlModule.GetProvider().IsEnabled() ? TEXT("source control is not enabled") : SourceControlOffError);
		return Result;
	}
	ISourceControlProvider& Provider = SourceControlModule.GetProvider();

	if (const FString Refusal = RefuseSynchronousCommand(TEXT("Checked out assets")); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return Result;
	}

	// A failed refresh leaves a cache that looks up to date, so fail instead of reporting a possibly stale set.
	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetGetOpenedOnly(true);
	if (Provider.Execute(UpdateOp, EConcurrency::Synchronous) != ECommandResult::Succeeded)
	{
		RaiseScriptError(TEXT("failed to refresh source control status"));
		return Result;
	}

	const TArray<FSourceControlStateRef> OpenedFiles = Provider.GetCachedStateByPredicate(
		[](const FSourceControlStateRef& State)
		{
			return State->IsCheckedOut() || State->IsAdded() || State->IsDeleted() || State->CanCheckIn();
		});

	Result.Reserve(OpenedFiles.Num());
	for (const FSourceControlStateRef& State : OpenedFiles)
	{
		FString PackageName;
		if (TryGetMountedPackageName(State->GetFilename(), PackageName))
		{
			Result.Add(MoveTemp(PackageName));
		}
	}
	return Result;
}

TArray<FSourceControlChangelistInfo> USourceControlHelpers::ListChangelists()
{
	TArray<FSourceControlChangelistInfo> Result;

	FString ProviderError;
	ISourceControlProvider* Provider = GetChangelistProvider(ProviderError);
	if (!Provider)
	{
		RaiseScriptError(ProviderError);
		return Result;
	}

	TArray<FSourceControlChangelistRef> Changelists;
	FString RefreshError;
	if (!RefreshChangelists(*Provider, Changelists, RefreshError))
	{
		RaiseScriptError(RefreshError);
		return Result;
	}
	TArray<FSourceControlChangelistStateRef> States;
	if (Provider->GetState(Changelists, States, EStateCacheUsage::Use) != ECommandResult::Succeeded)
	{
		RaiseScriptError(TEXT("failed to query the state of the pending changelists"));
		return Result;
	}

	Result.Reserve(States.Num());
	for (const FSourceControlChangelistStateRef& State : States)
	{
		const FSourceControlChangelistRef Changelist = State->GetChangelist();
		FSourceControlChangelistInfo& Info = Result.AddDefaulted_GetRef();
		Info.Identifier = Changelist->GetIdentifier();
		Info.Description = State->GetDescriptionText().ToString();
		Info.bIsDefault = Changelist->IsDefault();
		Info.NumFiles = State->GetFilesStatesNum();
	}
	return Result;
}

namespace
{
	FString GetPendingAction(const ISourceControlState& FileState)
	{
		return FileState.IsDeleted() ? TEXT("delete")
			: FileState.IsAdded() ? TEXT("add")
			: FileState.IsCheckedOut() ? TEXT("edit")
			: TEXT("other");
	}
}

TArray<FSourceControlChangelistFileInfo> USourceControlHelpers::GetChangelistFiles(const FString& ChangelistId)
{
	TArray<FSourceControlChangelistFileInfo> Result;

	TValueOrError<FPendingChangelist, FString> Pending = ResolvePendingChangelist(ChangelistId);
	if (Pending.HasError())
	{
		RaiseScriptError(Pending.GetError());
		return Result;
	}

	const FSourceControlChangelistStatePtr& ChangelistState = Pending.GetValue().State;
	if (!ChangelistState.IsValid())
	{
		RaiseScriptError(FString::Printf(TEXT("cannot query the state of changelist %s"), *ChangelistId));
		return Result;
	}

	for (const FSourceControlStateRef& FileState : ChangelistState->GetFilesStates())
	{
		FSourceControlChangelistFileInfo& Info = Result.AddDefaulted_GetRef();
		Info.FilePath = FileState->GetFilename();
		FString PackageName;
		if (TryGetMountedPackageName(Info.FilePath, PackageName))
		{
			Info.ContentPath = MoveTemp(PackageName);
		}
		Info.Action = GetPendingAction(*FileState);
	}
	return Result;
}

UAsyncFunctionResultString* USourceControlHelpers::CreateChangelist(const TArray<FString>& AssetPaths, const FString& Description)
{
	using namespace UE::AsyncFunctionResult;

	if (Description.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(TEXT("description must not be empty"));
	}

	FString ProviderError;
	ISourceControlProvider* Provider = GetChangelistProvider(ProviderError);
	if (!Provider)
	{
		return MakeErrorResult<UAsyncFunctionResultString>(ProviderError);
	}

	TArray<FString> LocalFiles;
	FString FilesError;
	if (!ResolvePendingFiles(AssetPaths, LocalFiles, FilesError))
	{
		return MakeErrorResult<UAsyncFunctionResultString>(FilesError);
	}

	UAsyncFunctionResultString* AsyncResult = NewObject<UAsyncFunctionResultString>();

	TSharedRef<FNewChangelist> NewOp = ISourceControlOperation::Create<FNewChangelist>();
	NewOp->SetDescription(FText::FromString(Description));

	ExecuteAsync(*AsyncResult, *Provider, NewOp, nullptr, TArray<FString>(), TEXT("failed to create new changelist"),
		[LocalFiles](UAsyncFunctionResultString& Result, const TSharedRef<FNewChangelist>& CreatedOp)
		{
			FSourceControlChangelistPtr NewChangelist = CreatedOp->GetNewChangelist();
			if (!NewChangelist.IsValid())
			{
				Result.SetError(TEXT("provider did not return a changelist handle"));
				return;
			}
			const FString ChangelistId = NewChangelist->GetIdentifier();
			if (LocalFiles.IsEmpty())
			{
				Result.SetValue(ChangelistId);
				return;
			}

			// The empty changelist stays in the workspace for the caller to clean up if the move fails.
			ExecuteAsync(Result, ISourceControlModule::Get().GetProvider(), ISourceControlOperation::Create<FMoveToChangelist>(),
				NewChangelist, LocalFiles,
				FString::Printf(TEXT("failed to move files into new changelist %s, which was created and is still empty"), *ChangelistId),
				[ChangelistId](UAsyncFunctionResultString& MoveResult, const TSharedRef<FMoveToChangelist>&)
				{
					MoveResult.SetValue(ChangelistId);
				});
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::MoveFilesToChangelist(const FString& ChangelistId, const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	if (Files.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(TEXT("at least one file required"));
	}

	TValueOrError<FPendingChangelist, FString> Pending = ResolvePendingChangelist(ChangelistId);
	if (Pending.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Pending.GetError());
	}

	TArray<FString> LocalFiles;
	FString FilesError;
	if (!ResolvePendingFiles(Files, LocalFiles, FilesError))
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FilesError);
	}

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	ExecuteAsync(*AsyncResult, *Pending.GetValue().Provider, ISourceControlOperation::Create<FMoveToChangelist>(),
		Pending.GetValue().Changelist, LocalFiles,
		FString::Printf(TEXT("failed to move files into changelist %s"), *ChangelistId),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FMoveToChangelist>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::EditChangelistDescription(const FString& ChangelistId, const FString& Description)
{
	using namespace UE::AsyncFunctionResult;

	if (Description.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(TEXT("description must not be empty"));
	}

	TValueOrError<FPendingChangelist, FString> Pending = ResolvePendingChangelist(ChangelistId);
	if (Pending.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Pending.GetError());
	}

	// Mirrors the Changelists window, which moves the files of a changelist that cannot hold a
	// description (the default Perforce changelist) to a new changelist instead.
	const FSourceControlChangelistStatePtr& ChangelistState = Pending.GetValue().State;
	if (ChangelistState.IsValid() && !ChangelistState->SupportsPersistentDescription())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FString::Printf(
			TEXT("changelist %s cannot hold a description; create a changelist with CreateChangelist and move its files into it with MoveFilesToChangelist (list the changelist's files first)"),
			*ChangelistId));
	}

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	TSharedRef<FEditChangelist> EditOp = ISourceControlOperation::Create<FEditChangelist>();
	EditOp->SetDescription(FText::FromString(Description));

	ExecuteAsync(*AsyncResult, *Pending.GetValue().Provider, EditOp, Pending.GetValue().Changelist, TArray<FString>(),
		FString::Printf(TEXT("failed to update the description of changelist %s"), *ChangelistId),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FEditChangelist>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

namespace
{
	void ValidateChangelistWhenReady(UAsyncFunctionResultSourceControlChangelistValidation& Result, const FString& ChangelistId)
	{
		const TValueOrError<FPendingChangelist, FString> Pending = ResolvePendingChangelist(ChangelistId);
		if (Pending.HasError())
		{
			Result.SetError(Pending.GetError());
			return;
		}

		FSourceControlChangelistValidationResult ValidationResult;
		FString ValidationError;
		if (!ValidateChangelistNow(Pending.GetValue().Changelist.ToSharedRef(), ValidationResult, ValidationError))
		{
			Result.SetError(ValidationError);
			return;
		}
		Result.SetValue(MoveTemp(ValidationResult));
	}
}

UAsyncFunctionResultSourceControlChangelistValidation* USourceControlHelpers::ValidateChangelist(const FString& ChangelistId)
{
	using namespace UE::AsyncFunctionResult;

	if (ChangelistId.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlChangelistValidation>(TEXT("changelist identifier must not be empty"));
	}

	UAsyncFunctionResultSourceControlChangelistValidation* AsyncResult = NewObject<UAsyncFunctionResultSourceControlChangelistValidation>();
	RunWhenAssetRegistryReady(*AsyncResult,
		TEXT("timed out waiting for the asset registry to finish scanning, which validation needs"),
		[ResultRef = TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation>(AsyncResult), ChangelistId]()
		{
			ValidateChangelistWhenReady(*ResultRef, ChangelistId);
		});

	return AsyncResult;
}

#if WITH_EDITOR
namespace
{
	// No files make a provider apply a repository operation to the repository of the project, or to every repository of the workspace.
	TValueOrError<TArray<FString>, FString> ToRepositoryFiles(const FString& Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess Access)
	{
		FString RepositoryDirectory;
		if (!Repository.IsEmpty())
		{
			RepositoryDirectory = FPaths::ConvertRelativePathToFull(Repository);
		}

		// Checked first, so the error cannot reveal whether a refused directory exists.
		const TValueOrError<FString, FString> ResolvedDirectory = UE::SourceControl::Private::ToolPathPermissions::ResolveRepository(RepositoryDirectory, Access);
		if (ResolvedDirectory.HasError())
		{
			return MakeError(ResolvedDirectory.GetError());
		}
		RepositoryDirectory = ResolvedDirectory.GetValue();
		if (RepositoryDirectory.IsEmpty())
		{
			return MakeValue();
		}

		if (!FPaths::DirectoryExists(RepositoryDirectory))
		{
			return MakeError(FString::Printf(TEXT("repository directory does not exist: %s"), *RepositoryDirectory));
		}
		return MakeValue(TArray<FString>{ RepositoryDirectory });
	}

	// Accepts absolute or relative file paths, and content paths. Returns absolute file paths with forward slashes.
	TValueOrError<TArray<FString>, FString> ToLocalFiles(const TArray<FString>& Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess Access)
	{
		if (Files.IsEmpty())
		{
			return MakeError(FString(TEXT("at least one file required")));
		}

		TArray<FString> LocalFiles;
		TArray<FString> UnresolvedFiles;
		for (const FString& File : Files)
		{
			FString LocalFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(File, /*bSilent=*/true);
			if (LocalFile.IsEmpty())
			{
				UnresolvedFiles.Add(File);
			}
			else
			{
				LocalFile = FPaths::ConvertRelativePathToFull(LocalFile);
				FPaths::NormalizeFilename(LocalFile);
				LocalFiles.Add(MoveTemp(LocalFile));
			}
		}
		if (!UnresolvedFiles.IsEmpty())
		{
			return MakeError(FString::Printf(TEXT("cannot resolve these files: %s"), *FString::Join(UnresolvedFiles, TEXT(", "))));
		}

		const TValueOrError<void, FString> PathCheck = UE::SourceControl::Private::ToolPathPermissions::CheckFiles(LocalFiles, Access, Files);
		if (PathCheck.HasError())
		{
			return MakeError(PathCheck.GetError());
		}
		return MakeValue(MoveTemp(LocalFiles));
	}

	// SourceControl doesn't depend on Engine, so worlds are identified by their packages and the host answers for them.
	// Adds the world that owns the external asset's level and, for a sublevel, the level's own world.
	void AddWorldPackagesOfExternalAsset(const UObject* Asset, TSet<const UPackage*>& OutWorldPackages)
	{
		if (const UPackage* OwningWorldPackage = ISourceControlHost::Get().GetWorldPackage(Asset))
		{
			OutWorldPackages.Add(OwningWorldPackage);
		}
		if (const UObject* LevelWorld = Asset->GetOutermostObject(); LevelWorld && LevelWorld != Asset)
		{
			OutWorldPackages.Add(LevelWorld->GetPackage());
		}
	}

	bool IsPackageOfAnyWorld(UPackage* Package, const TSet<const UPackage*>& WorldPackages)
	{
		const ISourceControlHost& Host = ISourceControlHost::Get();
		if (Host.IsWorldPackage(Package))
		{
			if (WorldPackages.Contains(Package))
			{
				return true;
			}
			// A sublevel's map counts for the world that streams it in, which owns its persistent level.
			UObject* World = Package->FindAssetInPackage();
			const UObject* PersistentLevel = World ? FindObjectFast<UObject>(World, NAME_PersistentLevel) : nullptr;
			return PersistentLevel && WorldPackages.Contains(Host.GetWorldPackage(PersistentLevel));
		}
		const UObject* Asset = Package->FindAssetInPackage();
		if (!Asset || !Asset->IsPackageExternal())
		{
			return false;
		}
		TSet<const UPackage*> AssetWorldPackages;
		AddWorldPackagesOfExternalAsset(Asset, AssetWorldPackages);
		return !AssetWorldPackages.Intersect(WorldPackages).IsEmpty();
	}

	enum class EDirtyPackageScope : uint8
	{
		// The files' packages and those of the worlds their reload reloads.
		FilesAndReloadedWorlds,
		// Only the other packages of those worlds, for an operation meant to discard the files' own unsaved changes.
		OtherPackagesOfReloadedWorlds,
	};

	// Reloading packages without prompts silently discards their unsaved changes, so an operation that reloads files fails instead.
	// Reloading an external actor or object reloads its whole world, so the unsaved packages of that world count too.
	TValueOrError<TArray<FString>, FString> ToDirtyPackageNames(const TArray<FString>& Files, EDirtyPackageScope Scope)
	{
		TArray<FString> DirtyPackageNames;
		TSet<const UPackage*> ReloadedWorlds;
		TSet<const UPackage*> FilePackages;
		for (const FString& File : Files)
		{
			FString PackageName;
			if (!FPackageName::TryConvertFilenameToLongPackageName(File, PackageName))
			{
				continue;
			}

			UPackage* Package = FindPackage(nullptr, *PackageName);
			if (!Package)
			{
				continue;
			}

			FilePackages.Add(Package);
			if (ISourceControlHost::Get().IsWorldPackage(Package))
			{
				ReloadedWorlds.Add(Package);
			}
			else if (const UObject* Asset = Package->FindAssetInPackage(); Asset && Asset->IsPackageExternal())
			{
				AddWorldPackagesOfExternalAsset(Asset, ReloadedWorlds);
			}

			if (Scope == EDirtyPackageScope::FilesAndReloadedWorlds && Package->IsDirty())
			{
				DirtyPackageNames.AddUnique(MoveTemp(PackageName));
			}
		}

		if (!ReloadedWorlds.IsEmpty())
		{
			for (TObjectIterator<UPackage> PackageIt; PackageIt; ++PackageIt)
			{
				if (PackageIt->IsDirty()
					&& (Scope == EDirtyPackageScope::FilesAndReloadedWorlds || !FilePackages.Contains(*PackageIt))
					&& IsPackageOfAnyWorld(*PackageIt, ReloadedWorlds))
				{
					DirtyPackageNames.AddUnique(PackageIt->GetName());
				}
			}
		}

		if (!DirtyPackageNames.IsEmpty())
		{
			const TCHAR* const Remedy = Scope == EDirtyPackageScope::OtherPackagesOfReloadedWorlds
				? TEXT("save them first, or revert them in the same call")
				: TEXT("save or revert these packages first");
			return MakeError(FString::Printf(TEXT("the operation would discard unsaved changes; %s: %s"), Remedy,
				*FString::Join(DirtyPackageNames, TEXT(", "))));
		}
		return MakeValue(MoveTemp(DirtyPackageNames));
	}

	TArray<FString> ToFilenames(const TArray<FSourceControlStateRef>& FileStates)
	{
		TArray<FString> Filenames;
		Algo::Transform(FileStates, Filenames,
			[](const FSourceControlStateRef& FileState)
			{
				return FileState->GetFilename();
			});
		return Filenames;
	}

	// The checks shared by the shelve functions, so the script gets a clear error before the provider runs
	TValueOrError<FPendingChangelist, FString> ResolveChangelistForShelving(const FString& ChangelistId, const FSourceControlOperationRef& Operation, const TCHAR* Action)
	{
		if (ChangelistId.IsEmpty())
		{
			return MakeError(FString(TEXT("changelist identifier must not be empty")));
		}

		TValueOrError<FPendingChangelist, FString> Pending = ResolvePendingChangelist(ChangelistId);
		if (Pending.HasError())
		{
			return Pending;
		}
		if (!Pending.GetValue().Provider->CanExecuteOperation(Operation))
		{
			return MakeError(FString::Printf(TEXT("the active source-control provider cannot %s"), Action));
		}
		if (!Pending.GetValue().State.IsValid())
		{
			return MakeError(FString::Printf(TEXT("cannot query the state of changelist %s"), *ChangelistId));
		}
		return Pending;
	}
}

UAsyncFunctionResultVoid* USourceControlHelpers::ShelveChangelist(const FString& ChangelistId)
{
	using namespace UE::AsyncFunctionResult;

	TSharedRef<FShelve> ShelveOp = ISourceControlOperation::Create<FShelve>();
	TValueOrError<FPendingChangelist, FString> Pending = ResolveChangelistForShelving(ChangelistId, ShelveOp, TEXT("shelve"));
	if (Pending.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Pending.GetError());
	}

	// Shelving the default changelist makes some providers create a changelist that the operation does not report
	if (Pending.GetValue().Changelist->IsDefault())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FString::Printf(
			TEXT("changelist %s is the default changelist, which cannot be shelved; create a changelist with CreateChangelist, move the files into it with MoveFilesToChangelist, then shelve that changelist"),
			*ChangelistId));
	}
	if (Pending.GetValue().State->GetFilesStatesNum() == 0)
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FString::Printf(TEXT("changelist %s has no files to shelve"), *ChangelistId));
	}

	// Same description as the Changelists window, some providers write it on the shelf
	ShelveOp->SetDescription(Pending.GetValue().State->GetDescriptionText());

	// Listing the files keeps earlier shelved files, some providers replace the whole shelf when given none
	const TArray<FString> FilesToShelve = ToFilenames(Pending.GetValue().State->GetFilesStates());

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	const FString FailureMessage = FString::Printf(TEXT("failed to shelve changelist %s"), *ChangelistId);
	ExecuteAsync(*AsyncResult, *Pending.GetValue().Provider, ShelveOp, Pending.GetValue().Changelist, FilesToShelve, FailureMessage,
		[FailureMessage](UAsyncFunctionResultVoid& Result, const TSharedRef<FShelve>& CompletedOp)
		{
			// Some providers succeed when only some files went through, with an error for each other file
			if (!CompletedOp->GetResultInfo().ErrorMessages.IsEmpty())
			{
				Result.SetError(WithOperationErrors(FailureMessage, CompletedOp));
				return;
			}
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::UnshelveChangelist(const FString& ChangelistId)
{
	using namespace UE::AsyncFunctionResult;

	check(IsInGameThread());

	TSharedRef<FUnshelve> UnshelveOp = ISourceControlOperation::Create<FUnshelve>();
	TValueOrError<FPendingChangelist, FString> Pending = ResolveChangelistForShelving(ChangelistId, UnshelveOp, TEXT("unshelve"));
	if (Pending.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Pending.GetError());
	}

	const FSourceControlChangelistStatePtr& ChangelistState = Pending.GetValue().State;
	if (ChangelistState->GetShelvedFilesStatesNum() == 0)
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FString::Printf(TEXT("changelist %s has no shelved files"), *ChangelistId));
	}

	const TArray<FString> ShelvedFiles = ToFilenames(ChangelistState->GetShelvedFilesStates());

	// Some providers skip shelved files open for add yet succeed, and the cache misses files opened or reverted outside the editor
	ISourceControlProvider& Provider = *Pending.GetValue().Provider;
	TArray<FSourceControlStateRef> ShelvedFileStates;
	Provider.GetState(ShelvedFiles, ShelvedFileStates, EStateCacheUsage::ForceUpdate);
	TArray<FString> AddedShelvedFiles;
	for (const FSourceControlStateRef& FileState : ShelvedFileStates)
	{
		if (FileState->IsAdded())
		{
			AddedShelvedFiles.Add(FileState->GetFilename());
		}
	}
	if (!AddedShelvedFiles.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FString::Printf(
			TEXT("cannot unshelve changelist %s: these files are open for add, so their shelved version would not replace them; revert them first, then unshelve again:\n  %s"),
			*ChangelistId, *FString::Join(AddedShelvedFiles, TEXT("\n  "))));
	}

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(ShelvedFiles, EDirtyPackageScope::FilesAndReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(DirtyPackagesOrError.GetError());
	}

	// Same path as the Changelists window, so loaded assets release their file locks and reload
	const FSourceControlChangelistPtr& Changelist = Pending.GetValue().Changelist;
	const bool bUnshelved = ApplyOperationAndReloadPackages(ShelvedFiles,
		[&Provider, &UnshelveOp, &Changelist, &ShelvedFiles](const TArray<FString>&)
		{
			return Provider.Execute(UnshelveOp, Changelist, ShelvedFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);

	// Some providers succeed when only some files went through, with an error for each other file
	if (!bUnshelved || !UnshelveOp->GetResultInfo().ErrorMessages.IsEmpty())
	{
		const FSourceControlResultInfo& ResultInfo = UnshelveOp->GetResultInfo();
		TArray<FText> Reasons = ResultInfo.ErrorMessages;
		Reasons.Append(ResultInfo.InfoMessages);

		FString Error = FString::Printf(TEXT("failed to unshelve changelist %s"), *ChangelistId);
		if (!Reasons.IsEmpty())
		{
			Error += TEXT(":");
			for (const FText& Reason : Reasons)
			{
				Error += TEXT("\n  ") + Reason.ToString().TrimEnd();
			}
		}
		Error += TEXT("\nA file that is already open is not replaced by its shelved version; revert it first, then unshelve again.");
		return MakeErrorResult<UAsyncFunctionResultVoid>(Error);
	}

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();
	AsyncResult->SetCompleted();
	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::DeleteShelvedFiles(const FString& ChangelistId)
{
	using namespace UE::AsyncFunctionResult;

	TSharedRef<FDeleteShelved> DeleteShelvedOp = ISourceControlOperation::Create<FDeleteShelved>();
	TValueOrError<FPendingChangelist, FString> Pending = ResolveChangelistForShelving(ChangelistId, DeleteShelvedOp, TEXT("delete shelved files"));
	if (Pending.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Pending.GetError());
	}

	if (Pending.GetValue().State->GetShelvedFilesStatesNum() == 0)
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(FString::Printf(TEXT("changelist %s has no shelved files"), *ChangelistId));
	}

	// Some providers read an empty file list as keeping every shelved file
	const TArray<FString> ShelvedFiles = ToFilenames(Pending.GetValue().State->GetShelvedFilesStates());

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	const FString FailureMessage = FString::Printf(TEXT("failed to delete the shelved files of changelist %s"), *ChangelistId);
	ExecuteAsync(*AsyncResult, *Pending.GetValue().Provider, DeleteShelvedOp, Pending.GetValue().Changelist, ShelvedFiles, FailureMessage,
		[FailureMessage](UAsyncFunctionResultVoid& Result, const TSharedRef<FDeleteShelved>& CompletedOp)
		{
			// Some providers succeed when only some files went through, with an error for each other file
			if (!CompletedOp->GetResultInfo().ErrorMessages.IsEmpty())
			{
				Result.SetError(WithOperationErrors(FailureMessage, CompletedOp));
				return;
			}
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultStringArray* USourceControlHelpers::ListSubmittedChangelists(const FString& Revision, int32 Length, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	if (Length <= 0)
	{
		return MakeErrorResult<UAsyncFunctionResultStringArray>(TEXT("length must be positive"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultStringArray>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultStringArray>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultStringArray* AsyncResult = NewObject<UAsyncFunctionResultStringArray>();

	TSharedRef<FGetSubmittedChangelists> ListOp = ISourceControlOperation::Create<FGetSubmittedChangelists>();
	ListOp->SetPaginationRevisionOffset(Revision);
	ListOp->SetPaginationLimit(Length);

	ExecuteAsync(*AsyncResult, Provider, ListOp, nullptr, RepositoryFiles, TEXT("failed to list the submitted changelists"),
		[](UAsyncFunctionResultStringArray& Result, const TSharedRef<FGetSubmittedChangelists>& CompletedListOp)
		{
			TArray<FString> Identifiers;
			Identifiers.Reserve(CompletedListOp->GetSubmittedChangelists().Num());
			for (const FSourceControlChangelistRef& Changelist : CompletedListOp->GetSubmittedChangelists())
			{
				Identifiers.Add(Changelist->GetIdentifier());
			}
			Result.SetValue(MoveTemp(Identifiers));
		});

	return AsyncResult;
}

UAsyncFunctionResultSourceControlStringMap* USourceControlHelpers::QueryChangelistDetails(const FString& Revision, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	if (Revision.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(TEXT("revision must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultSourceControlStringMap* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStringMap>();

	TSharedRef<FGetChangelistDetails> DetailsOp = ISourceControlOperation::Create<FGetChangelistDetails>(FStringView(Revision));

	ExecuteAsync(*AsyncResult, Provider, DetailsOp, nullptr, RepositoryFiles, FString::Printf(TEXT("failed to query the details of %s"), *Revision),
		[Revision](UAsyncFunctionResultSourceControlStringMap& Result, const TSharedRef<FGetChangelistDetails>& CompletedDetailsOp)
		{
			// Providers report one record per changelist.
			const TArray<TMap<FString, FString>>& Records = CompletedDetailsOp->GetChangelistDetails();
			if (Records.IsEmpty())
			{
				Result.SetError(FString::Printf(TEXT("no details found for %s"), *Revision));
				return;
			}
			Result.SetValue(Records[0]);
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::Add(const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(LocalFilesOrError.GetError());
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	ExecuteAsync(*AsyncResult, Provider, ISourceControlOperation::Create<FMarkForAdd>(), nullptr, LocalFiles,
		TEXT("failed to add the files"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FMarkForAdd>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::CheckOut(const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(LocalFilesOrError.GetError());
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	ExecuteAsync(*AsyncResult, Provider, ISourceControlOperation::Create<FCheckOut>(), nullptr, LocalFiles,
		TEXT("failed to check out the files"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FCheckOut>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::Resolve(const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(LocalFilesOrError.GetError());
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	ExecuteAsync(*AsyncResult, Provider, ISourceControlOperation::Create<FResolve>(), nullptr, LocalFiles,
		TEXT("failed to mark the files resolved"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FResolve>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::ResolveComplete(const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(LocalFilesOrError.GetError());
	}

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	ExecuteAsync(*AsyncResult, Provider, ISourceControlOperation::Create<FResolveComplete>(), nullptr, LocalFilesOrError.GetValue(),
		TEXT("failed to complete the resolution of the conflicts"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FResolveComplete>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::CreateBranch(const FString& BranchName, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	if (BranchName.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(TEXT("branch name must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	TSharedRef<FBranchCreate> Operation = ISourceControlOperation::Create<FBranchCreate>();
	Operation->SetBranchName(BranchName);

	ExecuteAsync(*AsyncResult, Provider, Operation, nullptr, RepositoryFiles, TEXT("failed to create the branch"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FBranchCreate>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::DeleteBranch(const FString& Branch, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	if (Branch.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(TEXT("branch must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	TSharedRef<FBranchDelete> Operation = ISourceControlOperation::Create<FBranchDelete>();
	Operation->SetBranch(Branch);

	ExecuteAsync(*AsyncResult, Provider, Operation, nullptr, RepositoryFiles, TEXT("failed to delete the branch"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FBranchDelete>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::RestoreBranch(const FString& Branch, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	if (Branch.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(TEXT("branch must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	TSharedRef<FBranchRestore> Operation = ISourceControlOperation::Create<FBranchRestore>();
	Operation->SetBranch(Branch);

	ExecuteAsync(*AsyncResult, Provider, Operation, nullptr, RepositoryFiles, TEXT("failed to restore the branch"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FBranchRestore>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultVoid* USourceControlHelpers::PushBranch(const FString& Branch, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultVoid>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultVoid* AsyncResult = NewObject<UAsyncFunctionResultVoid>();

	TSharedRef<FBranchPush> Operation = ISourceControlOperation::Create<FBranchPush>();
	Operation->SetBranch(Branch);

	ExecuteAsync(*AsyncResult, Provider, Operation, nullptr, RepositoryFiles, TEXT("failed to push the branch"),
		[](UAsyncFunctionResultVoid& Result, const TSharedRef<FBranchPush>&)
		{
			Result.SetCompleted();
		});

	return AsyncResult;
}

UAsyncFunctionResultSourceControlStringMap* USourceControlHelpers::ListBranches(const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultSourceControlStringMap* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStringMap>();

	ExecuteAsync(*AsyncResult, Provider, ISourceControlOperation::Create<FBranchList>(), nullptr, RepositoryFiles, TEXT("failed to list the branches"),
		[](UAsyncFunctionResultSourceControlStringMap& Result, const TSharedRef<FBranchList>& CompletedListOp)
		{
			Result.SetValue(CompletedListOp->GetBranches());
		});

	return AsyncResult;
}

UAsyncFunctionResultSourceControlStringMap* USourceControlHelpers::QueryBranch(const FString& Branch, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultSourceControlStringMap* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStringMap>();

	TSharedRef<FBranchInfo> InfoOp = ISourceControlOperation::Create<FBranchInfo>();
	InfoOp->SetBranch(Branch);

	ExecuteAsync(*AsyncResult, Provider, InfoOp, nullptr, RepositoryFiles, TEXT("failed to query the branch"),
		[](UAsyncFunctionResultSourceControlStringMap& Result, const TSharedRef<FBranchInfo>& CompletedInfoOp)
		{
			Result.SetValue(CompletedInfoOp->GetBranchInfo());
		});

	return AsyncResult;
}

UAsyncFunctionResultSourceControlStates* USourceControlHelpers::QueryStates(const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStates>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStates>(LocalFilesOrError.GetError());
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	UAsyncFunctionResultSourceControlStates* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStates>();

	// Like QueryFileStates; Perforce only reports whether a checked out file is modified when asked.
	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetUpdateModifiedState(true);

	ExecuteAsync(*AsyncResult, Provider, UpdateOp, nullptr, LocalFiles,
		TEXT("failed to update the status of the files"),
		RefuseCompletionWhileSaving(TEXT("The file states"), [LocalFiles](UAsyncFunctionResultSourceControlStates& Result, const TSharedRef<FUpdateStatus>&)
		{
			TArray<FSourceControlStateRef> ProviderStates;
			if (ISourceControlModule::Get().GetProvider().GetState(LocalFiles, ProviderStates, EStateCacheUsage::Use) != ECommandResult::Succeeded)
			{
				Result.SetError(TEXT("failed to read the states of the files"));
				return;
			}

			TArray<FSourceControlState> States;
			States.Reserve(ProviderStates.Num());
			for (const FSourceControlStateRef& ProviderState : ProviderStates)
			{
				FSourceControlState& State = States.AddDefaulted_GetRef();
				State.SetFromStatus(ProviderState);
				State.Filename = FPaths::ConvertRelativePathToFull(State.Filename);
				FPaths::NormalizeFilename(State.Filename);
			}
			Result.SetValue(MoveTemp(States));
		}));

	return AsyncResult;
}

UAsyncFunctionResultSourceControlStringMap* USourceControlHelpers::QueryProvider(const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	const TMap<ISourceControlProvider::EStatus, FString> Status = RepositoryFiles.IsEmpty() ? Provider.GetStatus() : Provider.GetStatus(RepositoryFiles[0]);

	TMap<FString, FString> StatusByKey;
	StatusByKey.Reserve(Status.Num());
	for (const TPair<ISourceControlProvider::EStatus, FString>& Entry : Status)
	{
		const TCHAR* Key = nullptr;
		switch (Entry.Key)
		{
			case ISourceControlProvider::EStatus::Enabled:			Key = TEXT("Enabled"); break;
			case ISourceControlProvider::EStatus::Connected:		Key = TEXT("Connected"); break;
			case ISourceControlProvider::EStatus::Port:				Key = TEXT("Port"); break;
			case ISourceControlProvider::EStatus::User:				Key = TEXT("User"); break;
			case ISourceControlProvider::EStatus::Client:			Key = TEXT("Client"); break;
			case ISourceControlProvider::EStatus::Repository:		Key = TEXT("Repository"); break;
			case ISourceControlProvider::EStatus::Remote:			Key = TEXT("Remote"); break;
			case ISourceControlProvider::EStatus::Branch:			Key = TEXT("Branch"); break;
			case ISourceControlProvider::EStatus::Email:			Key = TEXT("Email"); break;
			case ISourceControlProvider::EStatus::ScmVersion:		Key = TEXT("ScmVersion"); break;
			case ISourceControlProvider::EStatus::PluginVersion:	Key = TEXT("PluginVersion"); break;
			case ISourceControlProvider::EStatus::Workspace:		Key = TEXT("Workspace"); break;
			case ISourceControlProvider::EStatus::WorkspacePath:	Key = TEXT("WorkspacePath"); break;
			case ISourceControlProvider::EStatus::Changeset:		Key = TEXT("Changeset"); break;
		}
		if (Key)
		{
			StatusByKey.Add(Key, Entry.Value);
		}
	}

	// The provider reports its status from cached state, so the result completes right away.
	UAsyncFunctionResultSourceControlStringMap* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStringMap>();
	AsyncResult->SetValue(MoveTemp(StatusByKey));
	return AsyncResult;
}

UAsyncFunctionResultSourceControlStringMap* USourceControlHelpers::QueryChangedFiles(const TArray<FString>& Files, const FString& BaseRevision, const FString& TargetRevision)
{
	using namespace UE::AsyncFunctionResult;

	if (BaseRevision.IsEmpty() || TargetRevision.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(TEXT("base and target revisions must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(Refusal);
	}

	// Unlike ToLocalFiles, directories are accepted and no files means the whole workspace.
	TArray<FString> LocalFiles;
	TArray<FString> UnresolvedFiles;
	for (const FString& File : Files)
	{
		FString LocalFile = SourceControlHelpersInternal::ConvertFileToQualifiedPath(File, /*bSilent=*/true, /*bAllowDirectories=*/true);
		if (LocalFile.IsEmpty())
		{
			UnresolvedFiles.Add(File);
			continue;
		}

		LocalFile = FPaths::ConvertRelativePathToFull(LocalFile);
		FPaths::NormalizeFilename(LocalFile);

		// FGetChangedFiles only treats paths ending with a '/' as directories.
		const bool bIsDirectory = File.EndsWith(TEXT("/")) || File.EndsWith(TEXT("\\")) || FPaths::DirectoryExists(LocalFile);
		if (bIsDirectory && !LocalFile.EndsWith(TEXT("/")))
		{
			LocalFile += TEXT("/");
		}
		LocalFiles.Add(MoveTemp(LocalFile));
	}
	if (!UnresolvedFiles.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(FString::Printf(TEXT("cannot resolve these files: %s"), *FString::Join(UnresolvedFiles, TEXT(", "))));
	}

	UAsyncFunctionResultSourceControlStringMap* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStringMap>();

	TSharedRef<FGetChangedFiles> ChangedFilesOp = ISourceControlOperation::Create<FGetChangedFiles>();
	ChangedFilesOp->SetRevisions(BaseRevision, TargetRevision);

	ExecuteAsync(*AsyncResult, Provider, ChangedFilesOp, nullptr, LocalFiles, FString::Printf(TEXT("failed to query the files changed from %s to %s"), *BaseRevision, *TargetRevision),
		[](UAsyncFunctionResultSourceControlStringMap& Result, const TSharedRef<FGetChangedFiles>& CompletedChangedFilesOp)
		{
			TMap<FString, FString> ActionByFile;
			for (const FGetChangedFiles::FChangedFile& ChangedFile : CompletedChangedFilesOp->GetChangedFiles())
			{
				const TCHAR* Action = nullptr;
				switch (ChangedFile.Action)
				{
					// The actions GetPendingAction and revision history report.
					case FGetChangedFiles::EAction::Added:		Action = TEXT("add"); break;
					case FGetChangedFiles::EAction::Modified:	Action = TEXT("edit"); break;
					case FGetChangedFiles::EAction::Deleted:	Action = TEXT("delete"); break;
				}
				if (Action)
				{
					ActionByFile.Add(ChangedFile.Filename, Action);
				}
			}
			Result.SetValue(MoveTemp(ActionByFile));
		});

	return AsyncResult;
}

UAsyncFunctionResultSourceControlStringMap* USourceControlHelpers::QueryFileLocations(const TArray<FString>& Files)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlStringMap>(LocalFilesOrError.GetError());
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	UAsyncFunctionResultSourceControlStringMap* AsyncResult = NewObject<UAsyncFunctionResultSourceControlStringMap>();

	TSharedRef<FWhere> WhereOp = ISourceControlOperation::Create<FWhere>();

	ExecuteAsync(*AsyncResult, Provider, WhereOp, nullptr, LocalFiles, TEXT("failed to locate the files in revision control"),
		[LocalFiles](UAsyncFunctionResultSourceControlStringMap& Result, const TSharedRef<FWhere>& CompletedWhereOp)
		{
			TMap<FString, FString> RemotePathByFile;
			for (const FWhere::FileInfo& FileInfo : CompletedWhereOp->GetFiles())
			{
				FString LocalPath = FPaths::ConvertRelativePathToFull(FileInfo.LocalPath);
				FPaths::NormalizeFilename(LocalPath);
				RemotePathByFile.Add(MoveTemp(LocalPath), FileInfo.RemotePath);
			}

			// A provider can leave out a file it has no mapping for (eg, one outside every repository) rather than fail.
			TArray<FString> UnmappedFiles;
			for (const FString& LocalFile : LocalFiles)
			{
				if (!RemotePathByFile.Contains(LocalFile))
				{
					UnmappedFiles.Add(LocalFile);
				}
			}
			if (!UnmappedFiles.IsEmpty())
			{
				Result.SetError(FString::Printf(TEXT("these files are not in a repository: %s"), *FString::Join(UnmappedFiles, TEXT(", "))));
				return;
			}

			Result.SetValue(MoveTemp(RemotePathByFile));
		});

	return AsyncResult;
}

UAsyncFunctionResultString* USourceControlHelpers::QueryWorkspaceRevision(const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultString* AsyncResult = NewObject<UAsyncFunctionResultString>();

	TSharedRef<FGetWorkspaceRevision> RevisionOp = ISourceControlOperation::Create<FGetWorkspaceRevision>();

	ExecuteAsync(*AsyncResult, Provider, RevisionOp, nullptr, RepositoryFiles, TEXT("failed to query the workspace revision"),
		[](UAsyncFunctionResultString& Result, const TSharedRef<FGetWorkspaceRevision>& CompletedRevisionOp)
		{
			Result.SetValue(CompletedRevisionOp->GetRevision());
		});

	return AsyncResult;
}

UAsyncFunctionResultString* USourceControlHelpers::QueryRevisionOrder(const FString& Revision, const FString& OtherRevision, const FString& Repository)
{
	using namespace UE::AsyncFunctionResult;

	if (Revision.IsEmpty() || OtherRevision.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(TEXT("revisions must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (RepositoryFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(RepositoryFilesOrError.GetError());
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	UAsyncFunctionResultString* AsyncResult = NewObject<UAsyncFunctionResultString>();

	TSharedRef<FCompareRevisions> CompareOp = ISourceControlOperation::Create<FCompareRevisions>();
	CompareOp->SetRevisions(Revision, OtherRevision);

	ExecuteAsync(*AsyncResult, Provider, CompareOp, nullptr, RepositoryFiles, FString::Printf(TEXT("failed to compare %s to %s"), *Revision, *OtherRevision),
		[](UAsyncFunctionResultString& Result, const TSharedRef<FCompareRevisions>& CompletedCompareOp)
		{
			switch (CompletedCompareOp->GetOrder())
			{
				case FCompareRevisions::EOrder::Older:	Result.SetValue(TEXT("older")); break;
				case FCompareRevisions::EOrder::Same:	Result.SetValue(TEXT("same")); break;
				case FCompareRevisions::EOrder::Newer:	Result.SetValue(TEXT("newer")); break;
			}
		});

	return AsyncResult;
}

UAsyncFunctionResultSourceControlRevisions* USourceControlHelpers::QueryHistory(const FString& File)
{
	using namespace UE::AsyncFunctionResult;

	if (File.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlRevisions>(TEXT("file must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlRevisions>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles({ File }, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlRevisions>(LocalFilesOrError.GetError());
	}
	const FString LocalFile = LocalFilesOrError.GetValue()[0];

	UAsyncFunctionResultSourceControlRevisions* AsyncResult = NewObject<UAsyncFunctionResultSourceControlRevisions>();

	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetUpdateHistory(true);

	ExecuteAsync(*AsyncResult, Provider, UpdateOp, nullptr, TArray<FString>{ LocalFile }, FString::Printf(TEXT("failed to query the history of %s"), *LocalFile),
		RefuseCompletionWhileSaving(TEXT("The file history"), [LocalFile](UAsyncFunctionResultSourceControlRevisions& Result, const TSharedRef<FUpdateStatus>&)
		{
			const FSourceControlStatePtr State = ISourceControlModule::Get().GetProvider().GetState(LocalFile, EStateCacheUsage::Use);
			// A provider can report a deleted file's state as unknown while still having its history.
			if (State.IsValid() && (!State->IsUnknown() || State->GetHistorySize() > 0))
			{
				TArray<FSourceControlRevisionInfo> Revisions;
				Revisions.Reserve(State->GetHistorySize());
				for (int32 Index = 0; Index < State->GetHistorySize(); ++Index)
				{
					const TSharedPtr<ISourceControlRevision> Item = State->GetHistoryItem(Index);
					if (Item.IsValid())
					{
						FSourceControlRevisionInfo& Info = Revisions.AddDefaulted_GetRef();
						Info.Revision = Item->GetRevision();
						Info.Changelist = Item->GetCheckInIdentifier();
						Info.UserName = Item->GetUserName();
						Info.Date = Item->GetDate();
						Info.Description = Item->GetDescription();
						Info.Action = Item->GetAction();
					}
				}
				Result.SetValue(MoveTemp(Revisions));
			}
			else
			{
				Result.SetError(FString::Printf(TEXT("failed to read the state of %s"), *LocalFile));
			}
		}));

	return AsyncResult;
}

UAsyncFunctionResultString* USourceControlHelpers::Download(const FString& File, const FString& Revision, const FString& Destination)
{
	using namespace UE::AsyncFunctionResult;

	if (File.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(TEXT("file must not be empty"));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(Refusal);
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles({ File }, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Read);
	if (LocalFilesOrError.HasError())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(LocalFilesOrError.GetError());
	}
	const FString LocalFile = LocalFilesOrError.GetValue()[0];

	FString DestinationFile;
	if (!Destination.IsEmpty())
	{
		DestinationFile = FPaths::ConvertRelativePathToFull(Destination);
		FPaths::NormalizeFilename(DestinationFile);

		// Some providers skip the download when the destination exists, and would return an older revision's contents.
		if (IFileManager::Get().FileExists(*DestinationFile))
		{
			return MakeErrorResult<UAsyncFunctionResultString>(FString::Printf(TEXT("the destination already exists: %s"), *DestinationFile));
		}
	}

	UAsyncFunctionResultString* AsyncResult = NewObject<UAsyncFunctionResultString>();

	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetUpdateHistory(true);

	ExecuteAsync(*AsyncResult, Provider, UpdateOp, nullptr, TArray<FString>{ LocalFile }, FString::Printf(TEXT("failed to query the history of %s"), *LocalFile),
		[LocalFile, Revision, DestinationFile](UAsyncFunctionResultString& Result, const TSharedRef<FUpdateStatus>&)
		{
			const FSourceControlStatePtr State = ISourceControlModule::Get().GetProvider().GetState(LocalFile, EStateCacheUsage::Use);
			const FString RevisionLabel = Revision.IsEmpty() ? FString(TEXT("latest")) : Revision;
			TSharedPtr<ISourceControlRevision> TargetRevision;
			if (State.IsValid() && State->GetHistorySize() > 0)
			{
				TargetRevision = Revision.IsEmpty() ? State->GetHistoryItem(0) : State->FindHistoryRevision(Revision);
			}
			if (!TargetRevision.IsValid())
			{
				Result.SetError(FString::Printf(TEXT("revision '%s' not found in the history of %s"), *RevisionLabel, *LocalFile));
				return;
			}

			if (!DestinationFile.IsEmpty())
			{
				IFileManager::Get().MakeDirectory(*FPaths::GetPath(DestinationFile), /*Tree=*/true);
			}

			// The download blocks; providers only offer revision downloads synchronously for now.
			FString DownloadedFile = DestinationFile;
			if (!TargetRevision->Get(DownloadedFile))
			{
				Result.SetError(FString::Printf(TEXT("failed to download revision '%s' of %s"), *RevisionLabel, *LocalFile));
				return;
			}

			DownloadedFile = FPaths::ConvertRelativePathToFull(DownloadedFile);
			FPaths::NormalizeFilename(DownloadedFile);
			Result.SetValue(DownloadedFile);
		});

	return AsyncResult;
}

namespace
{
	void ValidateChangesWhenReady(UAsyncFunctionResultSourceControlChangelistValidation& Result)
	{
		const TArray<FString> Locations = USourceControlHelpers::GetSourceControlLocations();
		ExecuteAsync(Result, ISourceControlModule::Get().GetProvider(), ISourceControlOperation::Create<FUpdateStatus>(), nullptr, Locations,
			TEXT("failed to update the status of the source control locations"),
			RefuseCompletionWhileSaving(TEXT("Change validation"), [Locations](UAsyncFunctionResultSourceControlChangelistValidation& UpdatedResult, const TSharedRef<FUpdateStatus>&)
			{
				TArray<FSourceControlStateRef> FileStates = ISourceControlModule::Get().GetProvider().GetCachedStateByPredicate(
					[&Locations](const FSourceControlStateRef& State)
					{
						return State->CanCheckIn() && Locations.ContainsByPredicate(
							[&State](const FString& Location)
							{
								return FPaths::IsUnderDirectory(State->GetFilename(), Location);
							});
					});
				if (FileStates.IsEmpty())
				{
					UpdatedResult.SetError(TEXT("there are no changes to validate"));
					return;
				}

				const FSourceControlPreSubmitFilesValidationExDelegate Validation = ISourceControlModule::Get().GetRegisteredPreSubmitFilesValidationEx();
				if (!Validation.IsBound())
				{
					UpdatedResult.SetError(TEXT("no files validator is registered"));
					return;
				}

				FSourceControlValidationDelegateResult ValidationResult;
				ValidationResult.bSilent = true;
				Validation.Execute(FileStates, ValidationResult);

				FSourceControlChangelistValidationResult Verdict;
				Verdict.Verdict = ValidationResult.Result;
				for (const FText& Error : ValidationResult.Errors)
				{
					Verdict.Errors.Add(Error.ToString());
				}
				for (const FText& Warning : ValidationResult.Warnings)
				{
					Verdict.Warnings.Add(Warning.ToString());
				}
				UpdatedResult.SetValue(MoveTemp(Verdict));
			}));
	}
}

UAsyncFunctionResultSourceControlChangelistValidation* USourceControlHelpers::ValidateChanges()
{
	using namespace UE::AsyncFunctionResult;

	if (const FString Refusal = RefuseUnusableProvider(ISourceControlModule::Get().GetProvider()); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultSourceControlChangelistValidation>(Refusal);
	}

	UAsyncFunctionResultSourceControlChangelistValidation* AsyncResult = NewObject<UAsyncFunctionResultSourceControlChangelistValidation>();
	RunWhenAssetRegistryReady(*AsyncResult,
		TEXT("timed out waiting for the asset registry to finish scanning, which validation needs"),
		[ResultRef = TStrongObjectPtr<UAsyncFunctionResultSourceControlChangelistValidation>(AsyncResult)]()
		{
			ValidateChangesWhenReady(*ResultRef);
		});

	return AsyncResult;
}

FString USourceControlHelpers::SubmitChanges(const FString& Description)
{
	check(IsInGameThread());

	if (Description.IsEmpty())
	{
		RaiseScriptError(TEXT("description must not be empty"));
		return FString();
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return FString();
	}

	const TArray<FString> Locations = GetSourceControlLocations();
	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	if (Provider.Execute(UpdateOp, Locations) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to update the status of the source control locations"), UpdateOp));
		return FString();
	}

	const TArray<FSourceControlStateRef> FileStates = Provider.GetCachedStateByPredicate(
		[&Locations](const FSourceControlStateRef& State)
		{
			return State->CanCheckIn() && Locations.ContainsByPredicate(
				[&State](const FString& Location)
				{
					return FPaths::IsUnderDirectory(State->GetFilename(), Location);
				});
		});
	if (FileStates.IsEmpty())
	{
		RaiseScriptError(TEXT("there are no changes to submit"));
		return FString();
	}

	TArray<FString> FilesToSubmit;
	FilesToSubmit.Reserve(FileStates.Num());
	for (const FSourceControlStateRef& State : FileStates)
	{
		FilesToSubmit.Add(State->GetFilename());
	}

	const FSubmitOverrideDelegate& SubmitOverrideDelegate = ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate;
	if (SubmitOverrideDelegate.IsBound())
	{
		SSubmitOverrideParameters Parameters;
		Parameters.Description = Description;
		Parameters.ToSubmit.SetSubtype<TArray<FString>>(FilesToSubmit);

		switch (SubmitOverrideDelegate.Execute(Parameters))
		{
			case FSubmitOverrideReply::Handled:
				return TEXT("Invoked the Submit Tool. The changes are not submitted yet: the user completes the submit there.");

			case FSubmitOverrideReply::Error:
				RaiseScriptError(TEXT("the Submit Tool failed to start; see the log for details"));
				return FString();

			case FSubmitOverrideReply::ProviderNotSupported:
			default:
				break;
		}
	}

	FText SubmitDescription = FText::FromString(Description);
	FText PreSubmitFailure;
	if (!RunPreSubmitSteps(FileStates, SubmitDescription, PreSubmitFailure))
	{
		RaiseScriptError(FString::Printf(TEXT("the changes were not submitted: %s"), *PreSubmitFailure.ToString()));
		return FString();
	}

	TSharedRef<FCheckIn> CheckInOp = ISourceControlOperation::Create<FCheckIn>();
	CheckInOp->SetDescription(SubmitDescription);
	if (Provider.Execute(CheckInOp, FilesToSubmit) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to submit the changes"), CheckInOp));
		return FString();
	}

	return FString::Printf(TEXT("Submitted the changes. %s"), *CheckInOp->GetSuccessMessage().ToString());
}

namespace
{
	void SubmitDirectly(
		UAsyncFunctionResultString& Result,
		ISourceControlProvider& Provider,
		const FSourceControlChangelistPtr& Changelist,
		const FSourceControlChangelistStateRef& ChangelistState,
		const FString& ChangelistId)
	{
		const FString Description = ChangelistState->GetDescriptionText().ToString();
		if (Description.IsEmpty())
		{
			Result.SetError(FString::Printf(
				TEXT("changelist %s has no description; give the changelist a description first"),
				*ChangelistId));
			return;
		}

		// Same pre-submit steps the Changelists window runs before it submits; they may add description tags.
		FText SubmitDescription = FText::FromString(Description);
		FText PreSubmitFailure;
		if (!USourceControlHelpers::RunPreSubmitSteps(ChangelistState->GetFilesStates(), SubmitDescription, PreSubmitFailure))
		{
			Result.SetError(FString::Printf(
				TEXT("changelist %s was not submitted: %s"), *ChangelistId, *PreSubmitFailure.ToString()));
			return;
		}

		TSharedRef<FCheckIn> CheckInOp = ISourceControlOperation::Create<FCheckIn>();
		CheckInOp->SetDescription(SubmitDescription);

		ExecuteAsync(Result, Provider, CheckInOp, Changelist, TArray<FString>(),
			FString::Printf(TEXT("failed to submit changelist %s"), *ChangelistId),
			[ChangelistId](UAsyncFunctionResultString& SubmitResult, const TSharedRef<FCheckIn>& SubmittedOp)
			{
				SubmitResult.SetValue(FString::Printf(
					TEXT("Submitted changelist %s. %s"), *ChangelistId, *SubmittedOp->GetSuccessMessage().ToString()));
			});
	}

	void SubmitChangelistWhenReady(UAsyncFunctionResultString& Result, const FString& ChangelistId)
	{
		const TValueOrError<FPendingChangelist, FString> Pending = ResolvePendingChangelist(ChangelistId);
		if (Pending.HasError())
		{
			Result.SetError(Pending.GetError());
			return;
		}
		ISourceControlProvider& Provider = *Pending.GetValue().Provider;
		const FSourceControlChangelistPtr& Changelist = Pending.GetValue().Changelist;

		// The changelists were just refreshed with their files; a ForceUpdate read would clear them.
		const FSourceControlChangelistStatePtr& ChangelistState = Pending.GetValue().State;
		if (!ChangelistState.IsValid())
		{
			Result.SetError(FString::Printf(
				TEXT("cannot query the state of changelist %s"), *ChangelistId));
			return;
		}
		if (ChangelistState->GetFilesStatesNum() <= 0)
		{
			Result.SetError(FString::Printf(
				TEXT("changelist %s has no files to submit"), *ChangelistId));
			return;
		}

		// The Submit Tool override reports Handled without launching when validation fails, so validate here to report it.
		FSourceControlChangelistValidationResult ValidationResult;
		FString ValidationError;
		if (!ValidateChangelistNow(Changelist.ToSharedRef(), ValidationResult, ValidationError))
		{
			Result.SetError(ValidationError);
			return;
		}
		if (ValidationResult.Verdict != EDataValidationResult::Valid)
		{
			FString Errors;
			for (const FString& Error : ValidationResult.Errors)
			{
				Errors += TEXT("\n  ") + Error;
			}
			if (Errors.IsEmpty())
			{
				Errors = TEXT("\n  validation did not complete, or no validator applied to this changelist");
			}
			Result.SetError(FString::Printf(
				TEXT("changelist %s did not pass validation and was not submitted:%s"),
				*ChangelistId, *Errors));
			return;
		}

		const FSubmitOverrideDelegate& SubmitOverrideDelegate = ISourceControlModule::GetSubmitOverrides().SubmitOverrideDelegate;
		if (SubmitOverrideDelegate.IsBound())
		{
			SSubmitOverrideParameters Parameters;
			Parameters.Description = ChangelistState->GetDescriptionText().ToString();
			Parameters.ToSubmit.SetSubtype<FString>(ChangelistId);

			switch (SubmitOverrideDelegate.Execute(Parameters))
			{
				case FSubmitOverrideReply::Handled:
					Result.SetValue(FString::Printf(
						TEXT("Invoked the Submit Tool for changelist %s. It is not submitted yet: the user completes the submit there."),
						*ChangelistId));
					return;

				case FSubmitOverrideReply::Error:
					Result.SetError(FString::Printf(
						TEXT("the Submit Tool failed to start for changelist %s; see the log for details"),
						*ChangelistId));
					return;

				case FSubmitOverrideReply::ProviderNotSupported:
				default:
					break;
			}
		}

		SubmitDirectly(Result, Provider, Changelist, ChangelistState.ToSharedRef(), ChangelistId);
	}
}

UAsyncFunctionResultString* USourceControlHelpers::SubmitChangelist(const FString& ChangelistId)
{
	using namespace UE::AsyncFunctionResult;

	if (ChangelistId.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(TEXT("changelist identifier must not be empty"));
	}

	UAsyncFunctionResultString* AsyncResult = NewObject<UAsyncFunctionResultString>();
	RunWhenAssetRegistryReady(*AsyncResult,
		TEXT("timed out waiting for the asset registry to finish scanning, which validation needs"),
		[ResultRef = TStrongObjectPtr<UAsyncFunctionResultString>(AsyncResult), ChangelistId]()
		{
			SubmitChangelistWhenReady(*ResultRef, ChangelistId);
		});

	return AsyncResult;
}

TArray<FString> USourceControlHelpers::Sync(const FString& Revision, const FString& Repository)
{
	check(IsInGameThread());

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		RaiseScriptError(RepositoryFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	TSharedRef<FSyncPreview> PreviewOp = ISourceControlOperation::Create<FSyncPreview>();
	PreviewOp->SetRevision(Revision);
	PreviewOp->SetHeadRevisionFlag(Revision.IsEmpty());
	if (Provider.Execute(PreviewOp, RepositoryFiles) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to preview the sync"), PreviewOp));
		return {};
	}
	const TArray<FString>& AffectedFiles = PreviewOp->GetAffectedFiles();

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(AffectedFiles, EDirtyPackageScope::FilesAndReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		RaiseScriptError(DirtyPackagesOrError.GetError());
		return {};
	}

	TSharedRef<FSync> SyncOp = ISourceControlOperation::Create<FSync>();
	SyncOp->SetRevision(Revision);
	SyncOp->SetHeadRevisionFlag(Revision.IsEmpty());

	const bool bSynced = ApplyOperationAndReloadPackages(AffectedFiles,
		[&Provider, &SyncOp, &RepositoryFiles](const TArray<FString>&)
		{
			return Provider.Execute(SyncOp, RepositoryFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bSynced)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to sync"), SyncOp));
		return {};
	}

	return AbsoluteFilenames(AffectedFiles);
}

TArray<FString> USourceControlHelpers::Revert(const TArray<FString>& Files)
{
	check(IsInGameThread());

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		RaiseScriptError(LocalFilesOrError.GetError());
		return {};
	}

	TArray<FString> LocalFiles;
	LocalFiles.Append(LocalFilesOrError.GetValue());
	LocalFiles.Append(SourceControlHelpersInternal::CollectDependentPackagesForRevert(LocalFiles));

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(LocalFiles, EDirtyPackageScope::OtherPackagesOfReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		RaiseScriptError(DirtyPackagesOrError.GetError());
		return {};
	}

	TSharedRef<FRevert> RevertOp = ISourceControlOperation::Create<FRevert>();
	const bool bReverted = ApplyOperationAndReloadPackages(LocalFiles,
		[&Provider, &RevertOp, &LocalFiles](const TArray<FString>&)
		{
			return Provider.Execute(RevertOp, LocalFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bReverted)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to revert the files"), RevertOp));
		return {};
	}

	return LocalFiles;
}

TArray<FString> USourceControlHelpers::RevertUnchanged(const TArray<FString>& Files)
{
	check(IsInGameThread());

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		RaiseScriptError(LocalFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	// Generic rather than FRevertUnchanged, which not every provider supports.
	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetUpdateModifiedState(true);
	if (Provider.Execute(UpdateOp, LocalFiles) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to update the status of the files"), UpdateOp));
		return {};
	}

	TArray<FSourceControlStateRef> States;
	if (Provider.GetState(LocalFiles, States, EStateCacheUsage::Use) != ECommandResult::Succeeded)
	{
		RaiseScriptError(TEXT("failed to read the states of the files"));
		return {};
	}

	TArray<FString> UnchangedFiles;
	for (int32 Index = 0; Index < States.Num(); ++Index)
	{
		if (States[Index]->IsCheckedOut() && !States[Index]->IsModified())
		{
			UnchangedFiles.Add(LocalFiles[Index]);
		}
	}
	if (UnchangedFiles.IsEmpty())
	{
		return {};
	}

	// A soft revert only releases the checkout, so the files on disk and their loaded packages stay as they are.
	TSharedRef<FRevert> RevertOp = ISourceControlOperation::Create<FRevert>();
	RevertOp->SetSoftRevert(true);
	if (Provider.Execute(RevertOp, UnchangedFiles) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to revert the unchanged files"), RevertOp));
		return {};
	}

	return UnchangedFiles;
}

TArray<FString> USourceControlHelpers::ResolveMine(const TArray<FString>& Files)
{
	check(IsInGameThread());

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		RaiseScriptError(LocalFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(LocalFiles, EDirtyPackageScope::FilesAndReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		RaiseScriptError(DirtyPackagesOrError.GetError());
		return {};
	}

	TSharedRef<FResolveMine> ResolveOp = ISourceControlOperation::Create<FResolveMine>();
	const bool bResolved = ApplyOperationAndReloadPackages(LocalFiles,
		[&Provider, &ResolveOp, &LocalFiles](const TArray<FString>&)
		{
			return Provider.Execute(ResolveOp, LocalFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bResolved)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to resolve the files with the local version"), ResolveOp));
		return {};
	}

	return LocalFiles;
}

TArray<FString> USourceControlHelpers::ResolveTheirs(const TArray<FString>& Files)
{
	check(IsInGameThread());

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		RaiseScriptError(LocalFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(LocalFiles, EDirtyPackageScope::FilesAndReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		RaiseScriptError(DirtyPackagesOrError.GetError());
		return {};
	}

	TSharedRef<FResolveTheirs> ResolveOp = ISourceControlOperation::Create<FResolveTheirs>();
	const bool bResolved = ApplyOperationAndReloadPackages(LocalFiles,
		[&Provider, &ResolveOp, &LocalFiles](const TArray<FString>&)
		{
			return Provider.Execute(ResolveOp, LocalFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bResolved)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to resolve the files with the incoming version"), ResolveOp));
		return {};
	}

	return LocalFiles;
}

TArray<FString> USourceControlHelpers::Delete(const TArray<FString>& Files)
{
	check(IsInGameThread());

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> LocalFilesOrError = ToLocalFiles(Files, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (LocalFilesOrError.HasError())
	{
		RaiseScriptError(LocalFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& LocalFiles = LocalFilesOrError.GetValue();

	TArray<FSourceControlStateRef> States;
	if (Provider.GetState(LocalFiles, States, EStateCacheUsage::ForceUpdate) != ECommandResult::Succeeded)
	{
		RaiseScriptError(TEXT("failed to read the states of the files"));
		return {};
	}

	// Providers refuse to mark a file that is opened for add for delete, and CanDelete() does not tell those files apart.
	TArray<FString> AddedFiles;
	for (int32 Index = 0; Index < States.Num(); ++Index)
	{
		if (States[Index]->IsAdded())
		{
			AddedFiles.Add(LocalFiles[Index]);
		}
	}
	if (!AddedFiles.IsEmpty())
	{
		RaiseScriptError(FString::Printf(TEXT("cannot delete files that are opened for add, as they are not in source control yet; revert them, or delete their assets instead:\n  %s"), *FString::Join(AddedFiles, TEXT("\n  "))));
		return {};
	}

	TSharedRef<FDelete> DeleteOp = ISourceControlOperation::Create<FDelete>();
	const bool bDeleted = ApplyOperationAndReloadPackages(LocalFiles,
		[&Provider, &DeleteOp, &LocalFiles](const TArray<FString>&)
		{
			return Provider.Execute(DeleteOp, LocalFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bDeleted)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to delete the files"), DeleteOp));
		return {};
	}

	return LocalFiles;
}

TArray<FString> USourceControlHelpers::SwitchBranch(const FString& Branch, const FString& Repository)
{
	check(IsInGameThread());

	if (Branch.IsEmpty())
	{
		RaiseScriptError(TEXT("branch must not be empty"));
		return {};
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		RaiseScriptError(RepositoryFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	TSharedRef<FBranchSwitchPreview> PreviewOp = ISourceControlOperation::Create<FBranchSwitchPreview>();
	PreviewOp->SetBranch(Branch);
	if (Provider.Execute(PreviewOp, RepositoryFiles) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to preview the branch switch"), PreviewOp));
		return {};
	}
	const TArray<FString>& AffectedFiles = PreviewOp->GetAffectedFiles();

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(AffectedFiles, EDirtyPackageScope::FilesAndReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		RaiseScriptError(DirtyPackagesOrError.GetError());
		return {};
	}

	TSharedRef<FBranchSwitch> SwitchOp = ISourceControlOperation::Create<FBranchSwitch>();
	SwitchOp->SetBranch(Branch);

	const bool bSwitched = ApplyOperationAndReloadPackages(AffectedFiles,
		[&Provider, &SwitchOp, &RepositoryFiles](const TArray<FString>&)
		{
			return Provider.Execute(SwitchOp, RepositoryFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bSwitched)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to switch the branch"), SwitchOp));
		return {};
	}

	return AbsoluteFilenames(AffectedFiles);
}

TArray<FString> USourceControlHelpers::MergeBranch(const FString& Branch, const FString& Repository)
{
	check(IsInGameThread());

	if (Branch.IsEmpty())
	{
		RaiseScriptError(TEXT("branch must not be empty"));
		return {};
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return {};
	}

	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		RaiseScriptError(RepositoryFilesOrError.GetError());
		return {};
	}
	const TArray<FString>& RepositoryFiles = RepositoryFilesOrError.GetValue();

	TSharedRef<FBranchMergePreview> PreviewOp = ISourceControlOperation::Create<FBranchMergePreview>();
	PreviewOp->SetBranch(Branch);
	if (Provider.Execute(PreviewOp, RepositoryFiles) != ECommandResult::Succeeded)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to preview the branch merge"), PreviewOp));
		return {};
	}
	const TArray<FString>& AffectedFiles = PreviewOp->GetAffectedFiles();
	if (AffectedFiles.IsEmpty())
	{
		RaiseScriptError(WithOperationErrors(TEXT("no changes to merge"), PreviewOp));
		return {};
	}

	const TValueOrError<TArray<FString>, FString> DirtyPackagesOrError = ToDirtyPackageNames(AffectedFiles, EDirtyPackageScope::FilesAndReloadedWorlds);
	if (DirtyPackagesOrError.HasError())
	{
		RaiseScriptError(DirtyPackagesOrError.GetError());
		return {};
	}

	TSharedRef<FBranchMerge> MergeOp = ISourceControlOperation::Create<FBranchMerge>();
	MergeOp->SetBranch(Branch);

	const bool bMerged = ApplyOperationAndReloadPackages(AffectedFiles,
		[&Provider, &MergeOp, &RepositoryFiles](const TArray<FString>&)
		{
			return Provider.Execute(MergeOp, RepositoryFiles) == ECommandResult::Succeeded;
		},
		/*bReloadWorld=*/true, /*bInteractive=*/false);
	if (!bMerged)
	{
		RaiseScriptError(WithOperationErrors(TEXT("failed to merge the branch"), MergeOp));
		return {};
	}

	return AbsoluteFilenames(AffectedFiles);
}

void USourceControlHelpers::RestoreAsLatest(const FString& Description, const FString& Repository)
{
	check(IsInGameThread());

	if (Description.IsEmpty())
	{
		RaiseScriptError(TEXT("description must not be empty"));
		return;
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		RaiseScriptError(Refusal);
		return;
	}

	// Without a path, providers may restore every repository of the workspace, so default to the project's.
	// FPaths::ProjectDir is the host project (the UEFN install), not the project under source control.
	const TValueOrError<TArray<FString>, FString> RepositoryFilesOrError = ToRepositoryFiles(Repository.IsEmpty() ? ISourceControlModule::Get().GetSourceControlProjectDir() : Repository, UE::SourceControl::Private::ToolPathPermissions::EPathAccess::Write);
	if (RepositoryFilesOrError.HasError())
	{
		RaiseScriptError(RepositoryFilesOrError.GetError());
		return;
	}

	TSharedRef<FRestore> RestoreOp = ISourceControlOperation::Create<FRestore>();
	RestoreOp->SetDescription(Description);
	if (Provider.Execute(RestoreOp, RepositoryFilesOrError.GetValue()) != ECommandResult::Succeeded)
	{
		FString Error = WithOperationErrors(TEXT("failed to restore the revision as latest"), RestoreOp);
		if (!RestoreOp->GetCheckedOut().IsEmpty())
		{
			Error += FString::Printf(TEXT("; checked out by other users: %s"), *FString::Join(RestoreOp->GetCheckedOut(), TEXT(", ")));
		}
		RaiseScriptError(Error);
	}
}

namespace
{
	TSharedPtr<ISourceControlRevision> FindRevision(const FSourceControlStatePtr& State, const FString& Revision)
	{
		if (!State.IsValid() || State->GetHistorySize() == 0)
		{
			return nullptr;
		}
		if (Revision.IsEmpty())
		{
			return State->GetHistoryItem(0);
		}
		for (int32 Index = 0; Index < State->GetHistorySize(); ++Index)
		{
			TSharedPtr<ISourceControlRevision> Item = State->GetHistoryItem(Index);
			if (Item.IsValid() && Item->GetRevision() == Revision)
			{
				return Item;
			}
		}
		return nullptr;
	}

	void LoadAssetRevisionWhenHistoryReady(
		UAsyncFunctionResultString& Result,
		const FString& AssetPath,
		const FString& Revision,
		const FString& LocalFilePath)
	{
		FSourceControlStatePtr State = ISourceControlModule::Get().GetProvider().GetState(LocalFilePath, EStateCacheUsage::Use);
		if (!State.IsValid() || State->GetHistorySize() == 0)
		{
			Result.SetError(FString::Printf(TEXT("no checked-in version on file for %s"), *AssetPath));
			return;
		}

		TSharedPtr<ISourceControlRevision> TargetRevision = FindRevision(State, Revision);
		if (!TargetRevision.IsValid())
		{
			Result.SetError(FString::Printf(
				TEXT("revision '%s' not found in history for %s"),
				*(Revision.IsEmpty() ? FString(TEXT("latest")) : Revision), *AssetPath));
			return;
		}

		if (!UE::IsFindObjectAllowed())
		{
			Result.SetError(FString::Printf(TEXT("A revision of %s cannot be loaded while a package is saving or garbage collection is running."), *AssetPath));
			return;
		}

		UPackage* Package = USourceControlHelpers::LoadPackageForDiff(TargetRevision);
		if (!Package)
		{
			Result.SetError(FString::Printf(
				TEXT("failed to load package for revision '%s' of %s"),
				*(Revision.IsEmpty() ? FString(TEXT("latest")) : Revision), *AssetPath));
			return;
		}
		UObject* Asset = Package->FindAssetInPackage();
		if (!Asset)
		{
			Result.SetError(FString::Printf(TEXT("package loaded but no asset found for %s"), *AssetPath));
			return;
		}
		Result.SetValue(Asset->GetPathName());
	}
}

UAsyncFunctionResultString* USourceControlHelpers::LoadAssetRevision(const FString& AssetPath, const FString& Revision)
{
	using namespace UE::AsyncFunctionResult;

	const FString PackageName = FPackageName::ObjectPathToPackageName(AssetPath);
	if (AssetPath.IsEmpty() || !FPackageName::DoesPackageExist(PackageName) || !UE::SourceControl::Private::ToolPathPermissions::CanReadPackage(PackageName))
	{
		return MakeErrorResult<UAsyncFunctionResultString>(FString::Printf(
			TEXT("asset does not exist: '%s'"), *AssetPath));
	}

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
	if (const FString Refusal = RefuseUnusableProvider(Provider); !Refusal.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(Refusal);
	}

	const FString LocalFilePath = USourceControlHelpers::PackageFilename(PackageName);
	if (LocalFilePath.IsEmpty())
	{
		return MakeErrorResult<UAsyncFunctionResultString>(FString::Printf(
			TEXT("cannot resolve content path to file: %s"), *AssetPath));
	}

	UAsyncFunctionResultString* AsyncResult = NewObject<UAsyncFunctionResultString>();

	TSharedRef<FUpdateStatus> UpdateOp = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateOp->SetUpdateHistory(true);

	ExecuteAsync(*AsyncResult, Provider, UpdateOp, nullptr, TArray<FString>{ LocalFilePath },
		FString::Printf(TEXT("failed to query source control history for %s"), *AssetPath),
		[AssetPath, Revision, LocalFilePath](UAsyncFunctionResultString& Result, const TSharedRef<FUpdateStatus>&)
		{
			LoadAssetRevisionWhenHistoryReady(Result, AssetPath, Revision, LocalFilePath);
		});

	return AsyncResult;
}

FString USourceControlHelpers::LoadAssetFromFile(const FString& FilePath, const FString& OriginalAssetPath)
{
	if (!UE::IsFindObjectAllowed())
	{
		RaiseScriptError(FString::Printf(TEXT("LoadAssetFromFile: '%s' cannot be loaded while a package is saving or garbage collection is running."), *FilePath));
		return FString();
	}

	const FString Extension = FPaths::GetExtension(FilePath, /*bIncludeDot=*/true);
	if (!FPackageName::IsPackageExtension(*Extension))
	{
		RaiseScriptError(FString::Printf(TEXT("LoadAssetFromFile: '%s' is not a .uasset or .umap file"), *FilePath));
		return FString();
	}
	if (!IFileManager::Get().FileExists(*FilePath))
	{
		RaiseScriptError(FString::Printf(TEXT("LoadAssetFromFile: file does not exist: '%s'"), *FilePath));
		return FString();
	}

	// Package names cannot contain these characters, so the copy gets a sanitized file name.
	// The view excludes the literal's terminator; ReplaceCharInline would otherwise overwrite the string's own.
	FString BaseName = FPaths::GetBaseFilename(FilePath) + TEXT("-");
	for (const TCHAR Char : FStringView(TEXT("#(){}[].")))
	{
		BaseName.ReplaceCharInline(Char, TEXT('-'));
	}
	IFileManager::Get().MakeDirectory(*FPaths::DiffDir(), /*Tree=*/true);
	const FString TempFilePath = FPaths::ConvertRelativePathToFull(
		FPaths::CreateTempFilename(*FPaths::DiffDir(), *BaseName, *Extension));
	// An uncooked package is one file. The .uexp and .ubulk sidecars only exist in cooked output, so this copy is complete.
	if (IFileManager::Get().Copy(*TempFilePath, *FilePath) != COPY_OK)
	{
		RaiseScriptError(FString::Printf(TEXT("LoadAssetFromFile: failed to copy '%s' to '%s'"), *FilePath, *TempFilePath));
		return FString();
	}

	FPackagePath OriginalPackagePath;
	if (!OriginalAssetPath.IsEmpty())
	{
		const FString OriginalPackageName = FPackageName::ObjectPathToPackageName(OriginalAssetPath);
		FPackagePath::TryFromPackageName(*OriginalPackageName, OriginalPackagePath);
	}
	UPackage* Package = LoadPackageForDiff(FPackagePath::FromLocalPath(TempFilePath), OriginalPackagePath);
	UObject* Asset = Package ? Package->FindAssetInPackage() : nullptr;
	if (!Asset)
	{
		RaiseScriptError(FString::Printf(TEXT("LoadAssetFromFile: failed to load an asset from '%s'"), *FilePath));
		return FString();
	}
	return Asset->GetPathName();
}
#endif

bool USourceControlHelpers::GetFilesInDepotAtPath(const FString& Path, TArray<FString>& OutFilesList, bool bIncludeDeleted, bool bSilent, bool bIsFileRegexSearch)
{
	TArray<FString> Paths;
	Paths.Add(Path);
	return GetFilesInDepotAtPaths(Paths, OutFilesList, bIncludeDeleted, bSilent, bIsFileRegexSearch);
}

bool USourceControlHelpers::GetFilesInDepotAtPaths(const TArray<FString>& Paths, TArray<FString>& OutFilesList, bool bIncludeDeleted, bool bSilent, bool bIsFileRegexSearch)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(USourceControlHelpers::GetFilesInDepotAtPaths);

	bool bSuccess = false;
	if (ISourceControlModule::Get().IsEnabled())
	{
		ISourceControlProvider& SourceControlProvider = ISourceControlModule::Get().GetProvider();
		if (SourceControlProvider.IsAvailable())
		{
			TArray<FString> PathsToQuery;
			for (const FString& Path : Paths)
			{
				FString RelativePath;
				FPackageName::TryConvertLongPackageNameToFilename(Path, RelativePath);
				FPaths::RemoveDuplicateSlashes(RelativePath);
				PathsToQuery.Add(RelativePath);
			}

			TSharedRef<FGetFileList> Operation = ISourceControlOperation::Create<FGetFileList>();
			Operation->SetIncludeDeleted(bIncludeDeleted);
			Operation->SetQuiet(bSilent);
			Operation->SetSearchPattern(PathsToQuery);
			if (bIsFileRegexSearch)
			{
				Operation->SetMethodUsed(FGetFileList::EGetFileListMethod::FileRegexSearch);
			}

			ECommandResult::Type Result = SourceControlProvider.Execute(Operation, PathsToQuery, EConcurrency::Synchronous);
			bSuccess = (Result == ECommandResult::Succeeded);

			if (!bSuccess)
			{
				for (const FString& Path : Paths)
				{
					FFormatNamedArguments Arguments;
					Arguments.Add(TEXT("Path"), FText::FromString(Path));
					SourceControlHelpersInternal::LogError(FText::Format(LOCTEXT("CouldNotGetFileList", "Could not get file list at path: {Path}."), Arguments), bSilent);
				}
			}
			else
			{
				OutFilesList = Operation->GetFilesList();
			}
		}
	}
	return bSuccess;
}

static FString PackageFilename_Internal( const FString& InPackageName )
{
	FString Filename = InPackageName;

	// Get the filename by finding it on disk first
	if ( !FPackageName::IsMemoryPackage(InPackageName) && !FPackageName::DoesPackageExist(InPackageName, &Filename) )
	{
		// The package does not exist on disk, see if we can find it in memory and predict the file extension
		// Only do this if the supplied package name is valid
		const bool bIncludeReadOnlyRoots = false;
		if ( FPackageName::IsValidLongPackageName(InPackageName, bIncludeReadOnlyRoots) )
		{
			UPackage* Package = FindPackage(nullptr, *InPackageName);
			// This is a package in memory that has not yet been saved. Determine the extension and convert to a filename, if we do have the package, just assume normal asset extension
			const FString PackageExtension = Package && Package->ContainsMap() ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension();
			Filename = FPackageName::LongPackageNameToFilename(InPackageName, PackageExtension);
		}
	}

	return Filename;
}


FString USourceControlHelpers::PackageFilename( const FString& InPackageName )
{
	return FPaths::ConvertRelativePathToFull(PackageFilename_Internal(InPackageName));
}


FString USourceControlHelpers::PackageFilename( const UPackage* InPackage )
{
	FString Filename;
	if(InPackage != nullptr)
	{
		// Prefer using package loaded path to resolve file name as it properly resolves memory packages
		FString PackageLoadedPath = InPackage->GetLoadedPath().GetPackageName();
		if (!InPackage->GetLoadedPath().IsEmpty() && FPackageName::IsMemoryPackage(PackageLoadedPath))
		{
			const FString PackageExtension = InPackage->ContainsMap() ? FPackageName::GetMapPackageExtension() : FPackageName::GetAssetPackageExtension();
			Filename = FPaths::ConvertRelativePathToFull(FPackageName::LongPackageNameToFilename(PackageLoadedPath, PackageExtension));
		}
		else
		{
			Filename = FPaths::ConvertRelativePathToFull(PackageFilename_Internal(InPackage->GetName()));
		}
	}
	return Filename;
}


TArray<FString> USourceControlHelpers::PackageFilenames( const TArray<UPackage*>& InPackages )
{
	TArray<FString> OutNames;
	OutNames.Reserve(InPackages.Num());

	for (int32 PackageIndex = 0; PackageIndex < InPackages.Num(); PackageIndex++)
	{
		OutNames.Add(FPaths::ConvertRelativePathToFull(PackageFilename(InPackages[PackageIndex])));
	}

	return OutNames;
}


TArray<FString> USourceControlHelpers::PackageFilenames( const TArray<FString>& InPackageNames )
{
	TArray<FString> OutNames;
	OutNames.Reserve(InPackageNames.Num());

	for (int32 PackageIndex = 0; PackageIndex < InPackageNames.Num(); PackageIndex++)
	{
		OutNames.Add(FPaths::ConvertRelativePathToFull(PackageFilename_Internal(InPackageNames[PackageIndex])));
	}

	return OutNames;
}


TArray<FString> USourceControlHelpers::AbsoluteFilenames( const TArray<FString>& InFileNames )
{
	TArray<FString> AbsoluteFiles;
	AbsoluteFiles.Reserve(InFileNames.Num());

	for (const FString& FileName : InFileNames)
	{
		if(!FPaths::IsRelative(FileName))
		{
			AbsoluteFiles.Add(FileName);
		}
		else
		{
			AbsoluteFiles.Add(FPaths::ConvertRelativePathToFull(FileName));
		}

		FPaths::NormalizeFilename(AbsoluteFiles[AbsoluteFiles.Num() - 1]);
	}

	return AbsoluteFiles;
}


void USourceControlHelpers::RevertUnchangedFiles( ISourceControlProvider& InProvider, const TArray<FString>& InFiles )
{
	// Make sure we update the modified state of the files
	TSharedRef<FUpdateStatus> UpdateStatusOperation = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateStatusOperation->SetUpdateModifiedState(true);
	InProvider.Execute(UpdateStatusOperation, InFiles);

	TArray<FString> UnchangedFiles;
	TArray< TSharedRef<ISourceControlState> > OutStates;
	InProvider.GetState(InFiles, OutStates, EStateCacheUsage::Use);

	for(TArray< TSharedRef<ISourceControlState> >::TConstIterator It(OutStates); It; It++)
	{
		TSharedRef<ISourceControlState> SourceControlState = *It;
		if(SourceControlState->IsCheckedOut() && !SourceControlState->IsModified())
		{
			UnchangedFiles.Add(SourceControlState->GetFilename());
		}
	}

	if(UnchangedFiles.Num())
	{
		InProvider.Execute( ISourceControlOperation::Create<FRevert>(), UnchangedFiles );
	}
}


bool USourceControlHelpers::AnnotateFile( ISourceControlProvider& InProvider, const FString& InLabel, const FString& InFile, TArray<FAnnotationLine>& OutLines )
{
	TArray< TSharedRef<ISourceControlLabel> > Labels = InProvider.GetLabels( InLabel );
	if(Labels.Num() > 0)
	{
		TSharedRef<ISourceControlLabel> Label = Labels[0];
		TArray< TSharedRef<ISourceControlRevision> > Revisions;
		Label->GetFileRevisions(InFile, Revisions);
		if(Revisions.Num() > 0)
		{
			TSharedRef<ISourceControlRevision> Revision = Revisions[0];
			if(Revision->GetAnnotated(OutLines))
			{
				return true;
			}
		}
	}

	return false;
}

bool USourceControlHelpers::AnnotateFile( ISourceControlProvider& InProvider, int32 InCheckInIdentifier, const FString& InFile, TArray<FAnnotationLine>& OutLines )
{
	TSharedRef<FUpdateStatus> UpdateStatusOperation = ISourceControlOperation::Create<FUpdateStatus>();
	UpdateStatusOperation->SetUpdateHistory(true);
	if(InProvider.Execute(UpdateStatusOperation, InFile) == ECommandResult::Succeeded)
	{
		FSourceControlStatePtr State = InProvider.GetState(InFile, EStateCacheUsage::Use);
		if(State.IsValid())
		{
			for(int32 HistoryIndex = State->GetHistorySize() - 1; HistoryIndex >= 0; HistoryIndex--)
			{
				// check that the changelist corresponds to this revision - we assume history is in latest-first order
				TSharedPtr<ISourceControlRevision> Revision = State->GetHistoryItem(HistoryIndex);
				if(Revision.IsValid() && Revision->GetCheckInIdentifier() >= InCheckInIdentifier)
				{
					if(Revision->GetAnnotated(OutLines))
					{
						return true;
					}
				}
			}
		}
	}

	return false;
}


bool USourceControlHelpers::CheckoutOrMarkForAdd( const FString& InDestFile, const FText& InFileDescription, const FOnPostCheckOut& OnPostCheckOut, FText& OutFailReason )
{
	bool bSucceeded = true;

	ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();

	// first check for source control check out
	if (ISourceControlModule::Get().IsEnabled())
	{
		FSourceControlStatePtr SourceControlState = Provider.GetState(InDestFile, EStateCacheUsage::ForceUpdate);
		if (SourceControlState.IsValid())
		{
			if (SourceControlState->IsSourceControlled() && SourceControlState->CanCheckout())
				{
					ECommandResult::Type Result = Provider.Execute(ISourceControlOperation::Create<FCheckOut>(), InDestFile);
					bSucceeded = (Result == ECommandResult::Succeeded);
					if (!bSucceeded)
					{
						OutFailReason = FText::Format(LOCTEXT("SourceControlCheckoutError", "Could not check out {0} file."), InFileDescription);
					}
				}
		}
	}

	if (bSucceeded)
	{
		if(OnPostCheckOut.IsBound())
		{
			bSucceeded = OnPostCheckOut.Execute(InDestFile, InFileDescription, OutFailReason);
		}
	}

	// mark for add now if needed
	if (bSucceeded && ISourceControlModule::Get().IsEnabled())
	{
		FSourceControlStatePtr SourceControlState = Provider.GetState(InDestFile, EStateCacheUsage::Use);
		if (SourceControlState.IsValid())
		{
			if (!SourceControlState->IsSourceControlled())
			{
				ECommandResult::Type Result = Provider.Execute(ISourceControlOperation::Create<FMarkForAdd>(), InDestFile);
				bSucceeded = (Result == ECommandResult::Succeeded);
				if (!bSucceeded)
				{
					OutFailReason = FText::Format(LOCTEXT("SourceControlMarkForAddError", "Could not mark {0} file for add."), InFileDescription);
				}
			}
		}
	}

	return bSucceeded;
}


bool USourceControlHelpers::CopyFileUnderSourceControl( const FString& InDestFile, const FString& InSourceFile, const FText& InFileDescription, FText& OutFailReason)
{
	struct Local
	{
		static bool CopyFile(const FString& InDestinationFile, const FText& InFileDesc, FText& OutFailureReason, FString InFileToCopy)
		{
			const bool bReplace = true;
			const bool bEvenIfReadOnly = true;
			bool bSucceeded = (IFileManager::Get().Copy(*InDestinationFile, *InFileToCopy, bReplace, bEvenIfReadOnly) == COPY_OK);
			if (!bSucceeded)
			{
				OutFailureReason = FText::Format(LOCTEXT("ExternalImageCopyError", "Could not overwrite {0} file."), InFileDesc);
			}

			return bSucceeded;
		}
	};

	return CheckoutOrMarkForAdd(InDestFile, InFileDescription, FOnPostCheckOut::CreateStatic(&Local::CopyFile, InSourceFile), OutFailReason);
}

namespace
{
	bool CopyPackage_Internal(UPackage* DestPackage, UPackage* SourcePackage, FCopy::ECopyMethod CopyMethod, EStateCacheUsage::Type StateCacheUsage)
	{
		if (ISourceControlModule::Get().IsEnabled())
		{
			ISourceControlProvider& SourceControlProvider = ISourceControlModule::Get().GetProvider();

			const FString SourceFilename = USourceControlHelpers::PackageFilename(SourcePackage);
			FSourceControlStatePtr SourceControlState = SourceControlProvider.GetState(SourceFilename, StateCacheUsage);
			if (SourceControlState.IsValid() && SourceControlState->IsSourceControlled())
			{
				FString DestinationPath = USourceControlHelpers::PackageFilename(DestPackage);
				FSourceControlStatePtr DestinationState = SourceControlProvider.GetState(DestinationPath, StateCacheUsage);
				TSharedRef<FCopy> CopyOperation = ISourceControlOperation::Create<FCopy>();
				CopyOperation->SetDestination(DestinationPath);
				CopyOperation->CopyMethod = CopyMethod;
				CopyOperation->ResolveMethod = (DestinationState.IsValid() && !DestinationState->CanRevert() && !IFileManager::Get().FileExists(*DestinationPath)) ? FCopy::EResolveMethod::AcceptSource : FCopy::EResolveMethod::AcceptTarget;

				return (SourceControlProvider.Execute(CopyOperation, SourceFilename) == ECommandResult::Succeeded);
			}
		}

		return false;
	}
}

bool USourceControlHelpers::BranchPackage(UPackage* DestPackage, UPackage* SourcePackage, EStateCacheUsage::Type StateCacheUsage)
{
	return CopyPackage_Internal(DestPackage, SourcePackage, FCopy::ECopyMethod::Branch, StateCacheUsage);
}

bool USourceControlHelpers::CopyPackage(UPackage* DestPackage, UPackage* SourcePackage, EStateCacheUsage::Type StateCacheUsage)
{
	return CopyPackage_Internal(DestPackage, SourcePackage, FCopy::ECopyMethod::Add, StateCacheUsage);
}


const FString& USourceControlHelpers::GetSettingsIni()
{
	if (ISourceControlModule::Get().GetUseGlobalSettings())
	{
		return GetGlobalSettingsIni();
	}
	else
	{
		static FString SourceControlSettingsIni;
		if (SourceControlSettingsIni.Len() == 0)
		{
			FConfigContext Context = FConfigContext::ReadIntoGConfig();
			Context.Load(TEXT("SourceControlSettings"), SourceControlSettingsIni);
		}
		return SourceControlSettingsIni;
	}
}


const FString& USourceControlHelpers::GetGlobalSettingsIni()
{
	static FString SourceControlGlobalSettingsIni;
	if (SourceControlGlobalSettingsIni.Len() == 0)
	{
		FConfigContext Context = FConfigContext::ReadIntoGConfig();
		Context.GeneratedConfigDir = FPaths::EngineSavedDir() + TEXT("Config/");
		Context.ProjectConfigDir = (""); // don't load anything from project configs
		Context.Load(TEXT("SourceControlSettings"), SourceControlGlobalSettingsIni);
	}
	return SourceControlGlobalSettingsIni;
}

bool USourceControlHelpers::GetAssetData(const FString& InFileName, TArray<FAssetData>& OutAssets, TArray<FName>* OutDependencies)
{
	FString PackageName;
	if (FPackageName::TryConvertFilenameToLongPackageName(InFileName, PackageName))
	{
		return GetAssetData(InFileName, PackageName, OutAssets, OutDependencies);
	}
	else
	{
		return false;
	}
}

bool USourceControlHelpers::GetAssetDataFromPackage(const FString& PackageName, TArray<FAssetData>& OutAssets, TArray<FName>* OutDependencies)
{
	return GetAssetData(PackageFilename(PackageName), PackageName, OutAssets, OutDependencies);
}

bool USourceControlHelpers::GetAssetData(const FString & InFileName, const FString& InPackageName, TArray<FAssetData>& OutAssets, TArray<FName>* OutDependencies)
{
	const bool bGetDependencies = (OutDependencies != nullptr);
	OutAssets.Reset();
	if (bGetDependencies)
	{
		OutDependencies->Reset();
	}

	// Try the registry first
	FAssetRegistryModule& AssetRegistryModule = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry"));
	AssetRegistryModule.Get().GetAssetsByPackageName(*InPackageName, OutAssets, true);

	if (OutAssets.Num() > 0)
	{
		// Assets are already in the cache, we can query dependencies directly
		if (bGetDependencies)
		{
			UE::AssetRegistry::EDependencyQuery DependencyQuery = UE::AssetRegistry::EDependencyQuery::NoRequirements;
			if (!GetDefault<USourceControlPreferences>()->bEnableValidatingSoftDependencies)
			{
				DependencyQuery = UE::AssetRegistry::EDependencyQuery::Hard;
			}

			AssetRegistryModule.Get().GetDependencies(*InPackageName, *OutDependencies, UE::AssetRegistry::EDependencyCategory::Package, DependencyQuery);
		}

		return true;
	}

	// Filter on improbable file extensions
	EPackageExtension PackageExtension = FPackagePath::ParseExtension(InFileName);

	if (PackageExtension == EPackageExtension::Unspecified ||
		PackageExtension == EPackageExtension::Custom)
	{
		return false;
	}

	// If nothing was done, try to get the data explicitly	
	IAssetRegistry::FLoadPackageRegistryData LoadedData(bGetDependencies);

	AssetRegistryModule.Get().LoadPackageRegistryData(InFileName, LoadedData);
	OutAssets = MoveTemp(LoadedData.Data);

	if (bGetDependencies)
	{
		*OutDependencies = MoveTemp(LoadedData.DataDependencies);
	}	

	return OutAssets.Num() > 0;
}

bool USourceControlHelpers::GetAssetDataFromFileHistory(const FString& InFileName, TArray<FAssetData>& OutAssets, TArray<FName>* OutDependencies, int64 MaxFetchSize)
{
	OutAssets.Reset();

	if (OutDependencies)
	{
		OutDependencies->Reset();
	}

	ISourceControlProvider& SourceControlProvider = ISourceControlModule::Get().GetProvider();
	// Get the SCC state
	FSourceControlStatePtr SourceControlState = SourceControlProvider.GetState(InFileName, EStateCacheUsage::Use);
	if (SourceControlState.IsValid())
	{
		return GetAssetDataFromFileHistory(SourceControlState, OutAssets, OutDependencies, MaxFetchSize);
	}
	else
	{
		return false;
	}
}

bool USourceControlHelpers::GetAssetDataFromFileHistory(FSourceControlStatePtr InSourceControlState, TArray<FAssetData>& OutAssets, TArray<FName>* OutDependencies /* = nullptr */, int64 MaxFetchSize /* = -1 */)
{
	check(InSourceControlState.IsValid());
	OutAssets.Reset();

	if (OutDependencies)
	{
		OutDependencies->Reset();
	}

	// This code is similar to what's done in UAssetToolsImpl::DiffAgainstDepot but we'll force it quiet to prevent recursion issues
	if (InSourceControlState->GetHistorySize() == 0)
	{
		ISourceControlProvider& SourceControlProvider = ISourceControlModule::Get().GetProvider();
		TSharedRef<FUpdateStatus> UpdateStatusOperation = ISourceControlOperation::Create<FUpdateStatus>();
		UpdateStatusOperation->SetUpdateHistory(true);
		UpdateStatusOperation->SetQuiet(true);
		SourceControlProvider.Execute(UpdateStatusOperation, InSourceControlState->GetFilename());
	}

	if (InSourceControlState->GetHistorySize() > 0)
	{
		TSharedPtr<ISourceControlRevision> Revision = InSourceControlState->GetHistoryItem(0);
		check(Revision.IsValid());

		const bool bShouldGetFile = (MaxFetchSize < 0 || MaxFetchSize >(int64)Revision->GetFileSize());

		FString TempFileName;
		if (bShouldGetFile && Revision->Get(TempFileName))
		{
			return GetAssetData(TempFileName, OutAssets, OutDependencies);
		}
	}

	return false;
}

bool USourceControlHelpers::RunPreSubmitSteps(const TArray<FString>& FilesToSubmit, FText& InOutDescription, FText& OutFailureMsg)
{
	if (!UE::Virtualization::IVirtualizationSystem::Get().IsEnabled())
	{
		return true;
	}

	TArray<FSourceControlStateRef> FileStates;
	if (ISourceControlModule::Get().GetProvider().GetState(FilesToSubmit, FileStates, EStateCacheUsage::Use) == ECommandResult::Succeeded)
	{
		return RunPreSubmitSteps(FileStates, InOutDescription, OutFailureMsg);
	}

	OutFailureMsg = NSLOCTEXT("SSourceControlSubmit", "SCC_VA_GetStateFailed", "Failed to resolve the file states from revision control!");
	return false;
}

bool USourceControlHelpers::RunPreSubmitSteps(const TArray<FSourceControlStateRef>& FileStates, FText& InOutDescription, FText& OutFailureMsg)
{
	using namespace UE::Virtualization;

	IVirtualizationSystem& System = IVirtualizationSystem::Get();
	if (!System.IsEnabled())
	{
		return true;
	}

	TArray<FString> FilesToSubmit;
	{
		FilesToSubmit.Reserve(FileStates.Num());
		for (const FSourceControlStateRef& State : FileStates)
		{
			if (State->IsDeleted())
			{
				UE_LOGF(LogVirtualization, Verbose, "Ignoring package marked for delete '%ls'", *State->GetFilename());
				continue;
			}

			if (State->IsIgnored())
			{
				UE_LOGF(LogVirtualization, Verbose, "Ignoring package marked for ignore '%ls'", *State->GetFilename());
				continue;
			}

			FilesToSubmit.Add(State->GetFilename());
		}
	}

	{
		TArray<FText> PayloadErrors;
		TArray<FText> DescriptionTags;

		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		ISourceControlModule::Get().GetOnPreSubmitFinalize().Broadcast(FilesToSubmit, DescriptionTags, PayloadErrors);
		PRAGMA_ENABLE_DEPRECATION_WARNINGS
	}

	EVirtualizationOptions VirtualizationOptions = EVirtualizationOptions::None;

	FVirtualizationResult Result = System.TryVirtualizePackages(FilesToSubmit, VirtualizationOptions);
	if (Result.WasSuccessful())
	{
		FTextBuilder NewDescription;
		NewDescription.AppendLine(InOutDescription);

		for (const FText& Line : Result.DescriptionTags)
		{
			NewDescription.AppendLine(Line);
		}

		InOutDescription = NewDescription.ToText();

		return true;
	}
	else if (System.AllowSubmitIfVirtualizationFailed())
	{
		for (const FText& Error : Result.Errors)
		{
			FMessageLog("SourceControl").Warning(Error);
		}

		// Even though the virtualization process had problems we should continue submitting
		return true;
	}
	else
	{
		for (const FText& Error : Result.Errors)
		{
			FMessageLog("SourceControl").Error(Error);
		}

		OutFailureMsg = NSLOCTEXT("SSourceControlSubmit", "SCC_Virtualization_Failed", "Failed to virtualize the files being submitted!");

		return false;
	}
}

#if WITH_EDITOR
UPackage* USourceControlHelpers::LoadPackageForDiff(TSharedPtr<ISourceControlRevision> Revision)
{
	FString TempFileName;
	if (Revision.IsValid() && Revision->Get(TempFileName))
	{
		// Try and load that package
		const FPackagePath TempPackagePath = FPackagePath::FromLocalPath(TempFileName);
		const FPackagePath OriginalPackagePath = FPackagePath::FromLocalPath(Revision->GetFilename());
		return LoadPackageForDiff(TempPackagePath, OriginalPackagePath);
	}
	return nullptr;
}

UPackage* USourceControlHelpers::LoadPackageForDiff(const FPackagePath& InTempPackagePath, const FPackagePath& InOriginalPackagePath)
{
	// if this is a local asset, load it normally
	if (!FPackageName::IsTempPackage(InTempPackagePath.GetPackageName()))
	{
		return LoadPackage(nullptr, *InTempPackagePath.GetPackageName(), LOAD_None);
	}

	// set up instancing context
	FLinkerInstancingContext Context;
	if (!InOriginalPackagePath.GetLocalFullPath().IsEmpty())
	{
		ISourceControlHost::Get().PrepareLoadForDiff(Context);
		Context.AddPackageMapping(InOriginalPackagePath.GetPackageFName(), InTempPackagePath.GetPackageFName());
	}

	return LoadPackage(nullptr, *InTempPackagePath.GetPackageName(),
		LOAD_ForDiff | LOAD_DisableCompileOnLoad | LOAD_DisableEngineVersionChecks, nullptr, &Context);
}
#endif

FScopedSourceControl::FScopedSourceControl()
{
	bInitSourceControl = !ISourceControlModule::Get().GetProvider().IsAvailable();
	if (bInitSourceControl)
	{
		ISourceControlModule::Get().GetProvider().Init();
	}
}


FScopedSourceControl::~FScopedSourceControl()
{
	if (bInitSourceControl)
	{
		ISourceControlModule::Get().GetProvider().Close();
	}
}


ISourceControlProvider& FScopedSourceControl::GetProvider()
{
	return ISourceControlModule::Get().GetProvider();
}


#undef LOCTEXT_NAMESPACE

