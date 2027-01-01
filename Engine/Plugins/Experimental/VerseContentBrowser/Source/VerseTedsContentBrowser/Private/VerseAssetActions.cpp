// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VerseAssetActions.h"

#include "VerseCodeActions.h"
#include "VerseExtraItems.h"
#include "VerseFileUtils.h"

#include "Algo/AnyOf.h"
#include "AssetDeleteModel.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "AssetViewUtils.h"
#include "AudioDevice.h"
#include "AudioDeviceManager.h"
#include "ContentBrowserDataSource.h"
#include "ContentBrowserDataSubsystem.h"
#include "ContentBrowserItem.h"
#include "ContentBrowserItemPath.h"
#include "ContentBrowserModule.h"
#include "DataStorage/Features.h"
#include "Editor.h"
#include "Editor/EditorEngineDelegates.h"
#include "Editor/Transactor.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Engine/LevelStreaming.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "IContentBrowserDataModule.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "ISourceControlState.h"
#include "LevelInstance/LevelInstanceLevelStreaming.h"
#include "Misc/MessageDialog.h"
#include "Misc/ScopeExit.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "ObjectTools.h"
#include "PackageTools.h"
#include "Settings/EditorProjectSettings.h"
#include "SourceControlHelpers.h"
#include "SourceControlOperations.h"
#include "UObject/Package.h"
#include "VerseCodeModel.h"
#include "VerseCodeModelSubsystem.h"

#define LOCTEXT_NAMESPACE "VerseAssetActions"

DEFINE_LOG_CATEGORY_STATIC(LogVerseAssetActions, Log, All);

namespace VerseContentBrowser
{
	namespace Private
	{
		/** Returns the virtual path of the Content Browser folder at the full path Folder, or none */
		static FName FindFolderVirtualPath(const FString& Folder)
		{
			UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem();
			FString PackagePath;
			FName VirtualPath;
			if (ContentBrowserData && FPackageName::TryConvertFilenameToLongPackageName(Folder, PackagePath))
			{
				ContentBrowserData->Legacy_TryConvertPackagePathToVirtualPaths(FName(PackagePath), [&VirtualPath](FName Path)
				{
					VirtualPath = Path;
					return false;
				});
			}
			return VirtualPath;
		}

		/** Returns true when the part ItemData of a Content Browser item holds the asset of Item, or the folder of Item for an item with no asset */
		static bool IsPartOfItem(const FContentBrowserItemData& ItemData, const FVerseEditItem& Item)
		{
			UContentBrowserDataSource* DataSource = ItemData.GetOwnerDataSource();
			if (!DataSource)
			{
				return false;
			}
			if (Item.Asset.IsValid())
			{
				FAssetData AssetData;
				return DataSource->Legacy_TryGetAssetData(ItemData, AssetData) && AssetData.GetSoftObjectPath() == Item.Asset.GetSoftObjectPath();
			}
			FString DiskPath;
			if (!DataSource->GetItemPhysicalPath(ItemData, DiskPath))
			{
				return false;
			}
			return IsSameFolder(DiskPath, Item.Folder);
		}

		/**
		 * Returns the Content Browser item of the asset or of the folder of Item, or an invalid item. Another data source can show another
		 * item at the same virtual path, so the item keeps only the parts which hold that asset or that folder
		 */
		static FContentBrowserItem FindContentBrowserItem(const FVerseEditItem& Item)
		{
			UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem();
			if (!ContentBrowserData)
			{
				return FContentBrowserItem();
			}
			FName VirtualPath;
			if (Item.Asset.IsValid())
			{
				ContentBrowserData->Legacy_TryConvertAssetDataToVirtualPaths(Item.Asset, /*bUseFolderPaths*/ false, [&VirtualPath](FName Path)
				{
					VirtualPath = Path;
					return false;
				});
			}
			else if (!Item.Folder.IsEmpty())
			{
				VirtualPath = FindFolderVirtualPath(Item.Folder);
			}
			FContentBrowserItem FoundItem;
			if (VirtualPath.IsNone())
			{
				return FoundItem;
			}
			const EContentBrowserItemTypeFilter TypeFilter = Item.Asset.IsValid() ? EContentBrowserItemTypeFilter::IncludeFiles : EContentBrowserItemTypeFilter::IncludeFolders;
			ContentBrowserData->EnumerateItemsAtPath(VirtualPath, TypeFilter, [&Item, &FoundItem](FContentBrowserItemData&& ItemData)
			{
				if (!IsPartOfItem(ItemData, Item))
				{
					return true;
				}
				if (FoundItem.IsValid())
				{
					FoundItem.Append(ItemData);
				}
				else
				{
					FoundItem = FContentBrowserItem(MoveTemp(ItemData));
				}
				return true;
			});
			return FoundItem;
		}

		/** Returns true when each data source of Item can delete its part of Item, else false with the reason of the first one which cannot */
		static bool CanDeleteEachPart(const FContentBrowserItem& Item, FText* OutReason = nullptr)
		{
			// FContentBrowserItem::CanDelete is true when one data source can delete its part, and the delete of the folder then goes on with the
			// .verse files of a folder refused by another data source
			for (const FContentBrowserItemData& ItemData : Item.GetInternalItems())
			{
				UContentBrowserDataSource* DataSource = ItemData.GetOwnerDataSource();
				if (!DataSource || !DataSource->CanDeleteItem(ItemData, OutReason))
				{
					return false;
				}
			}
			return true;
		}

		/**
		 * Returns true when each data source of Item can rename its part of Item to NewName, else false with the reason of the first one which
		 * cannot. A null NewName checks only the item. As for a delete, FContentBrowserItem::CanRename is true when one data source can rename
		 * its part, and the rename of the folder then goes on with the .verse files of a folder refused by another data source
		 */
		static bool CanRenameEachPart(const FContentBrowserItem& Item, const FString* NewName, FText* OutReason)
		{
			UContentBrowserDataSubsystem* ContentBrowserData = IContentBrowserDataModule::Get().GetSubsystem();
			// As in FContentBrowserItem::CanRename, a name check also checks the folders which the Content Browser hides while empty
			const TSharedPtr<IContentBrowserHideFolderIfEmptyFilter> HideFolderIfEmptyFilter = NewName && ContentBrowserData ? ContentBrowserData->CreateHideFolderIfEmptyFilter() : nullptr;
			for (const FContentBrowserItemData& ItemData : Item.GetInternalItems())
			{
				UContentBrowserDataSource* DataSource = ItemData.GetOwnerDataSource();
				if (!DataSource || !DataSource->CanRenameItem(ItemData, NewName, HideFolderIfEmptyFilter.Get(), OutReason))
				{
					return false;
				}
			}
			return true;
		}

		/** Returns the Content Browser item of Item, or an invalid item with the reason */
		static FContentBrowserItem FindContentBrowserItem(const FVerseEditItem& Item, FText& OutReason)
		{
			FContentBrowserItem ContentBrowserItem = FindContentBrowserItem(Item);
			if (!ContentBrowserItem.IsValid())
			{
				OutReason = FText::Format(LOCTEXT("NoContentBrowserItem", "Cannot find ``{0}`` in the Content Browser."), FText::FromString(Item.Name));
			}
			return ContentBrowserItem;
		}

		/** Returns the package path of the folder at the full path Folder, such as /MyGame/Props, or an empty string for a folder of no mount point */
		static FString FindFolderPackagePath(const FString& Folder)
		{
			FString PackagePath;
			return FPackageName::TryConvertFilenameToLongPackageName(Folder, PackagePath) ? PackagePath : FString();
		}

		/** Returns the assets of the folder at the full path Folder and of the folders below it, redirectors included */
		static TArray<FAssetData> FindFolderAssets(const FString& Folder)
		{
			const FString PackagePath = FindFolderPackagePath(Folder);
			TArray<FAssetData> Assets;
			if (!PackagePath.IsEmpty())
			{
				IAssetRegistry::GetChecked().GetAssetsByPath(FName(PackagePath), Assets, /*bRecursive=*/ true);
			}
			return Assets;
		}

		/**
		 * Returns true when the folder at the full path Folder, or a folder below it, holds an asset other than a redirector, in the asset
		 * registry or as a package file on disk. The engine removes a deleted asset from the asset registry before it deletes its file, and
		 * source control can keep the file
		 */
		static bool HoldsAssets(const FString& Folder)
		{
			auto IsNoRedirector = [](const FAssetData& Asset) { return !Asset.IsRedirector(); };
			if (FindFolderAssets(Folder).ContainsByPredicate(IsNoRedirector))
			{
				return true;
			}
			TArray<FString> PackageFiles;
			FPackageName::FindPackagesInDirectory(PackageFiles, Folder);
			return PackageFiles.ContainsByPredicate([&IsNoRedirector](const FString& PackageFile)
			{
				FString PackageName;
				TArray<FAssetData> Assets;
				if (FPackageName::TryConvertFilenameToLongPackageName(PackageFile, PackageName))
				{
					IAssetRegistry::GetChecked().GetAssetsByPackageName(FName(PackageName), Assets);
				}
				return Assets.IsEmpty() || Assets.ContainsByPredicate(IsNoRedirector);
			});
		}

		/**
		 * Returns true with the reason when Objects hold a world which the editor uses, as the delete of that world would break the editor. A
		 * copy of ObjectTools::ContainsWorldInUse with no log, as UnrealEd does not export it
		 */
		static bool ContainsWorldInUse(const TArray<UObject*>& Objects, FText& OutReason)
		{
			TArray<const UWorld*> WorldsToDelete;
			for (const UObject* Object : Objects)
			{
				if (const UWorld* World = Cast<UWorld>(Object))
				{
					WorldsToDelete.AddUnique(World);
				}
			}
			if (WorldsToDelete.IsEmpty())
			{
				return false;
			}
			TArray<const UWorld*> ActiveWorlds;
			// A level instance loads a copy of its source world, so the world to delete may not be the one in use
			TSet<FName> StreamedWorldPackageNames;
			// A level instance which unloads no longer shows the world it loaded, so the check cannot tell if that world is one to delete, and it
			// refuses the delete of each level until the unload ends, as ObjectTools::ContainsWorldInUse does
			bool bLevelInstanceUnloading = false;
			for (const FWorldContext& WorldContext : GEditor->GetWorldContexts())
			{
				const UWorld* World = WorldContext.World();
				if (!World)
				{
					continue;
				}
				ActiveWorlds.AddUnique(World);
				for (const ULevelStreaming* StreamingLevel : World->GetStreamingLevels())
				{
					if (!StreamingLevel)
					{
						continue;
					}
					StreamedWorldPackageNames.Add(StreamingLevel->GetWorldAssetPackageFName());
					if (StreamingLevel->IsA<ULevelStreamingLevelInstance>() && StreamingLevel->HasLoadedLevel() && !StreamingLevel->GetLoadedLevel())
					{
						bLevelInstanceUnloading = true;
					}
					const UWorld* StreamingWorld = StreamingLevel->GetLoadedLevel() ? Cast<UWorld>(StreamingLevel->GetLoadedLevel()->GetOuter()) : nullptr;
					if (StreamingWorld)
					{
						ActiveWorlds.AddUnique(StreamingWorld);
						// An instanced package was loaded from the file of the original package
						const FPackagePath& LoadedPath = StreamingWorld->GetPackage()->GetLoadedPath();
						if (!LoadedPath.IsEmpty())
						{
							StreamedWorldPackageNames.Add(LoadedPath.GetPackageFName());
						}
					}
				}
			}
			for (const UWorld* World : WorldsToDelete)
			{
				if (ActiveWorlds.Contains(World) || StreamedWorldPackageNames.Contains(World->GetPackage()->GetFName()))
				{
					OutReason = NSLOCTEXT("UnrealEd", "DeleteFailedWorldInUse", "Unable to delete level while it is open");
					return true;
				}
			}
			if (bLevelInstanceUnloading)
			{
				OutReason = NSLOCTEXT("UnrealEd", "DeleteFailedLevelInstanceUnloading", "Unable to delete a level instance while it is unloading. Try again once it has finished.");
				return true;
			}
			return false;
		}

		/** Stop each sound of the editor, as the editor cannot delete a sound which plays, such as a sound in a preview. A copy of a step of ObjectTools::DeleteItems */
		static void StopEditorSounds()
		{
			GEditor->ClearPreviewComponents();
			FAudioDeviceManager* AudioDeviceManager = GEditor->GetAudioDeviceManager();
			if (!AudioDeviceManager)
			{
				return;
			}
			AudioDeviceManager->UpdateActiveAudioDevices(false);
			const int32 NumAudioDevices = AudioDeviceManager->GetNumActiveAudioDevices();
			for (int32 DeviceIndex = 0; DeviceIndex < NumAudioDevices; ++DeviceIndex)
			{
				if (FAudioDevice* AudioDevice = AudioDeviceManager->GetAudioDeviceRaw(DeviceIndex))
				{
					AudioDevice->StopAllSounds();
				}
			}
		}

		/** Returns true when the asset of Asset can change the Verse program, as a Verse definition links to it */
		static bool MayChangeVerseProgram(const FAssetData& Asset)
		{
			using namespace UE::Editor::DataStorage;

			ICoreProvider* Storage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName);
			return !Storage || FVerseExtraItems::GetShared(*Storage)->MayHaveVerseDefinition(Asset);
		}

		/**
		 * Returns the reason why the delete cannot take Asset, an asset which can change the Verse program, while a Verse build runs or the
		 * editor plays, else an empty text
		 */
		static FText FindVerseBuildError(const FAssetData& Asset)
		{
			// As for an item of the menu, the Verse build after the delete of an asset of the Verse program cannot run while a Verse build runs
			// or the editor plays, and the delete of another asset runs as in the old Content Browser
			if (!MayChangeVerseProgram(Asset))
			{
				return FText();
			}
			const UVerseCodeModelSubsystem* CodeModelSubsystem = UVerseCodeModelSubsystem::Get();
			if (CodeModelSubsystem && CodeModelSubsystem->GetCodeModel().GetState() == EVerseCodeModelState::Building)
			{
				return FText::Format(LOCTEXT("AddedAssetBuildRuns", "Cannot delete ``{0}`` while the Verse build runs."), FText::FromName(Asset.AssetName));
			}
			if (GEditor && (GEditor->PlayWorld || GEditor->bIsSimulatingInEditor))
			{
				return FText::Format(LOCTEXT("AddedAssetWhilePlaying", "Cannot delete ``{0}`` while the editor plays."), FText::FromName(Asset.AssetName));
			}
			return FText();
		}

		/** Returns the reason why the delete of the item Name cannot delete the file at the full path File, with the packages and the plugins of Sources, else an empty text */
		static FText FindFileDeleteError(const FString& File, const FString& Name, const FVerseEditSources& Sources)
		{
			const FDiskEditCheck Check = CheckDiskEdit(File, EDiskEditScope::Path, Sources.Packages, Sources.Plugins);
			return Check.Block == EDiskEditBlock::None ? FText() : MakeDiskEditError(GetVerseEditVerb(EVerseEditKind::Delete), Name, Check);
		}

		/**
		 * Run the checks of ObjectTools::DeleteItems on Objects, which it runs before its dialog, and add the objects which the engine deletes
		 * with them, such as the bookmarks of a level. An added object takes the checks of the Verse Browser with the packages and the plugins
		 * of Sources, and an added asset which can change the Verse program goes to OutReflectedAssets. Returns Failed with the reason when a
		 * check refuses the delete
		 */
		static EVerseAssetLoadResult CheckObjectsToDelete(TArray<UObject*>& Objects, const FVerseEditSources& Sources, TArray<FSoftObjectPath>& OutReflectedAssets, FText& OutReason)
		{
			const int32 NumObjects = Objects.Num();
			ObjectTools::AddExtraObjectsToDelete(Objects);
			// A level of World Partition adds one external package for each of its actors, in a few folders, so each folder of external
			// packages takes the check once
			TSet<FString> CheckedExternalFolders;
			for (int32 Index = NumObjects; Index < Objects.Num(); ++Index)
			{
				const UObject* Object = Objects[Index];
				const FAssetData Asset = Object->IsAsset() ? FAssetData(Object) : FAssetData();
				FText Reason = Asset.IsValid() ? FindVerseBuildError(Asset) : FText();
				// A package which is not on disk yet has no file to delete
				FString PackageFile;
				if (Reason.IsEmpty() && FPackageName::DoesPackageExist(Object->GetOutermost()->GetName(), &PackageFile))
				{
					FString PathToCheck = FPaths::ConvertRelativePathToFull(PackageFile);
					bool bIsChecked = false;
					if (Object->IsA<UPackage>())
					{
						PathToCheck = FPaths::GetPath(PathToCheck);
						CheckedExternalFolders.Add(PathToCheck, &bIsChecked);
					}
					if (!bIsChecked)
					{
						Reason = FindFileDeleteError(PathToCheck, Object->GetName(), Sources);
					}
				}
				if (!Reason.IsEmpty())
				{
					OutReason = MoveTemp(Reason);
					return EVerseAssetLoadResult::Failed;
				}
				if (Asset.IsValid() && MayChangeVerseProgram(Asset))
				{
					OutReflectedAssets.AddUnique(Asset.GetSoftObjectPath());
				}
			}
			StopEditorSounds();
			FCanDeleteAssetResult CanDeleteResult;
			FEditorDelegates::OnAssetsCanDelete.Broadcast(Objects, CanDeleteResult);
			if (!CanDeleteResult.Get())
			{
				OutReason = NSLOCTEXT("UnrealEd", "CannotDelete", "Cannot currently delete selected objects. See log for details.");
				return EVerseAssetLoadResult::Failed;
			}
			TArray<UPackage*> Packages;
			for (const UObject* Object : Objects)
			{
				Packages.AddUnique(Object->GetOutermost());
			}
			// The engine asks the user to load each package fully, so a false is a cancel, as ObjectTools::DeleteItems ends with no message
			if (!UPackageTools::HandleFullyLoadingPackages(Packages, NSLOCTEXT("UnrealEd", "Delete", "Delete")))
			{
				return EVerseAssetLoadResult::Cancelled;
			}
			FOnPreDestructiveAssetActionArgs PreDestructiveArgs(Objects, EDestructiveAssetActions::AssetDelete);
			FEditorDelegates::OnPreDestructiveAssetActionWithArgs.Broadcast(PreDestructiveArgs);
			if (!PreDestructiveArgs.Result.bSuccess)
			{
				OutReason = FText::FromString(PreDestructiveArgs.Result.ErrorMessage);
				return EVerseAssetLoadResult::Failed;
			}
			if (ContainsWorldInUse(Objects, OutReason))
			{
				return EVerseAssetLoadResult::Failed;
			}
			// Each system drops its own references to the assets, so the dialog does not list them
			UE::Editor::Assets::OnAssetsPreDelete.Broadcast(Objects);
			return EVerseAssetLoadResult::Loaded;
		}

		/**
		 * Returns the reason why the delete cannot take Asset, an asset which no item of the delete holds, such as an asset added in the delete
		 * dialog or a localized variant, else an empty text. Such an asset takes the checks of the menu of the Verse Browser, with the packages
		 * and the plugins of Sources
		 */
		static FText FindAssetDeleteError(const FAssetData& Asset, const FVerseEditSources& Sources)
		{
			const FVerseEditItem Item{ .Kind = EVerseEditItemKind::Asset, .Name = Asset.AssetName.ToString(), .Asset = Asset };
			FText Reason;
			const FContentBrowserItem ContentBrowserItem = FindContentBrowserItem(Item, Reason);
			if (!ContentBrowserItem.IsValid() || !CanDeleteEachPart(ContentBrowserItem, &Reason))
			{
				return Reason.IsEmpty() ? FText::Format(LOCTEXT("AddedAssetRefused", "Cannot delete ``{0}``."), FText::FromString(Item.Name)) : Reason;
			}
			if (FText BuildError = FindVerseBuildError(Asset); !BuildError.IsEmpty())
			{
				return BuildError;
			}
			// The checks of the menu of the Verse Browser, such as a read-only package, read the disk path of the asset
			FString PackageFile;
			if (!FPackageName::DoesPackageExist(Asset.PackageName.ToString(), &PackageFile))
			{
				return MakeDiskEditError(GetVerseEditVerb(EVerseEditKind::Delete), Item.Name, FDiskEditCheck{ .Block = EDiskEditBlock::NoRoot });
			}
			return FindFileDeleteError(FPaths::ConvertRelativePathToFull(PackageFile), Item.Name, Sources);
		}

		/**
		 * Add the localized variants of InOutAssets to InOutAssets, as the old Content Browser does. Returns Cancelled when the user cancels the
		 * dialog of the engine, and Failed with the reason when FindAssetDeleteError refuses a variant with Sources
		 */
		static EVerseAssetLoadResult AddLocalizedVariants(TArray<FAssetData>& InOutAssets, const FVerseEditSources& Sources, FText& OutReason)
		{
			if (InOutAssets.IsEmpty())
			{
				return EVerseAssetLoadResult::Loaded;
			}
			// AddExtraLocalizedVariantsToDelete appends the assets it gets to its output, so the output starts empty
			TArray<FAssetData> AssetsWithVariants;
			if (!ObjectTools::AddExtraLocalizedVariantsToDelete(InOutAssets, AssetsWithVariants))
			{
				return EVerseAssetLoadResult::Cancelled;
			}
			for (const FAssetData& Asset : AssetsWithVariants)
			{
				if (InOutAssets.Contains(Asset))
				{
					continue;
				}
				if (FText Reason = FindAssetDeleteError(Asset, Sources); !Reason.IsEmpty())
				{
					OutReason = MoveTemp(Reason);
					return EVerseAssetLoadResult::Failed;
				}
				InOutAssets.Add(Asset);
			}
			return EVerseAssetLoadResult::Loaded;
		}
	} // namespace Private

	FVerseAssetDelete::FVerseAssetDelete(TArray<FVerseEditItem> InItems, FVerseEditSources InSources)
		: Items(MoveTemp(InItems))
		, Sources(MoveTemp(InSources))
	{
	}

	EVerseAssetLoadResult FVerseAssetDelete::LoadAssets(FText& OutReason)
	{
		DeleteModel.Reset();
		ReflectedAssets.Reset();
		AddedAssets.Reset();
		CheckedObjects.Reset();
		PackagesWithNoAsset.Reset();
		// A data source can refuse the delete of an item since the check of the menu, such as after a change of the source control state
		for (const FVerseEditItem& Item : Items)
		{
			const FContentBrowserItem ContentBrowserItem = Private::FindContentBrowserItem(Item, OutReason);
			if (!ContentBrowserItem.IsValid() || !Private::CanDeleteEachPart(ContentBrowserItem, &OutReason))
			{
				return EVerseAssetLoadResult::Failed;
			}
		}
		TArray<FAssetData> ItemAssets;
		TArray<FAssetData> FolderAssets;
		for (const FVerseEditItem& Item : Items)
		{
			if (!Item.Folder.IsEmpty())
			{
				for (const FAssetData& Asset : Private::FindFolderAssets(Item.Folder))
				{
					FolderAssets.AddUnique(Asset);
				}
			}
			else if (const FAssetData Asset = Item.Asset.IsValid() ? IAssetRegistry::GetChecked().GetAssetByObjectPath(Item.Asset.GetSoftObjectPath()) : FAssetData(); Asset.IsValid())
			{
				ItemAssets.AddUnique(Asset);
			}
		}
		// The old Content Browser adds the localized variants of the assets of a folder (AssetViewUtils::DeleteFolders), and of an asset when
		// the project settings ask for it (ObjectTools::DeleteAssets). The engine shows its own dialog for a cancel or an error
		const UEditorProjectAssetSettings* Settings = GetDefault<UEditorProjectAssetSettings>();
		const int32 FolderAssetCount = FolderAssets.Num();
		const int32 ItemAssetCount = ItemAssets.Num();
		EVerseAssetLoadResult VariantsResult = Private::AddLocalizedVariants(FolderAssets, Sources, OutReason);
		if (VariantsResult == EVerseAssetLoadResult::Loaded && (!Settings || Settings->bRenameLocalizedVariantsAlongsideSourceAsset))
		{
			VariantsResult = Private::AddLocalizedVariants(ItemAssets, Sources, OutReason);
		}
		if (VariantsResult != EVerseAssetLoadResult::Loaded)
		{
			return VariantsResult;
		}
		// An asset of a folder can have a Verse definition, as a variant and an asset added in the dialog can, and no item tells that its
		// delete changes the Verse program, such as an asset in the folder of a virtual module. AddLocalizedVariants checked the variants,
		// which it adds after the assets of the items
		for (const FAssetData& Asset : MakeArrayView(FolderAssets).Left(FolderAssetCount))
		{
			if (FText BuildError = Private::FindVerseBuildError(Asset); !BuildError.IsEmpty())
			{
				OutReason = MoveTemp(BuildError);
				return EVerseAssetLoadResult::Failed;
			}
		}
		AddedAssets.Append(TConstArrayView<FAssetData>(FolderAssets).RightChop(FolderAssetCount));
		AddedAssets.Append(TConstArrayView<FAssetData>(ItemAssets).RightChop(ItemAssetCount));
		const TConstArrayView<FAssetData> AssetsOfNoItem[] = { FolderAssets, TConstArrayView<FAssetData>(ItemAssets).RightChop(ItemAssetCount) };
		for (const TConstArrayView<FAssetData> Assets : AssetsOfNoItem)
		{
			for (const FAssetData& Asset : Assets)
			{
				if (Private::MayChangeVerseProgram(Asset))
				{
					ReflectedAssets.AddUnique(Asset.GetSoftObjectPath());
				}
			}
		}
		TArray<UObject*> Objects;
		if (!FolderAssets.IsEmpty())
		{
			// As AssetViewUtils::DeleteFolders, the delete of a folder goes on only when each of its assets loads
			const AssetViewUtils::FLoadAssetsSettings LoadSettings{ .bFollowRedirectors = false, .bLoadWorldPartitionMaps = true, .bLoadAllExternalObjects = true };
			const AssetViewUtils::ELoadAssetsResult LoadResult = AssetViewUtils::LoadAssetsIfNeeded(FolderAssets, Objects, LoadSettings);
			if (LoadResult == AssetViewUtils::ELoadAssetsResult::Cancelled)
			{
				return EVerseAssetLoadResult::Cancelled;
			}
			// A load can skip an object of the package of an asset, such as the class made by a Blueprint. The load can also give the package or
			// the outer of an asset in place of the asset, so each asset is tested on its own
			bool bHasLoadedEachAsset = true;
			for (const FAssetData& Asset : FolderAssets)
			{
				if (UObject* Object = Asset.FastGetAsset(/*bLoad=*/ false))
				{
					Objects.AddUnique(Object);
				}
				else
				{
					bHasLoadedEachAsset = false;
				}
			}
			if (LoadResult != AssetViewUtils::ELoadAssetsResult::Success || !bHasLoadedEachAsset)
			{
				OutReason = LOCTEXT("AssetsNotLoaded", "Cannot delete the selected items: some of their assets do not load. The Output Log gives the reason.");
				return EVerseAssetLoadResult::Failed;
			}
		}
		for (const FAssetData& Asset : ItemAssets)
		{
			// As ObjectTools::DeleteAssets, an asset whose class is gone does not load, and its package goes as a whole
			if (UObject* Object = Asset.GetAsset({ ULevel::LoadAllExternalObjectsTag }))
			{
				Objects.AddUnique(Object);
			}
			else if (UPackage* Package = Asset.IsUAsset() && FPackageName::DoesPackageExist(Asset.PackageName.ToString()) ? FindPackage(nullptr, *Asset.PackageName.ToString()) : nullptr)
			{
				if (!PackagesWithNoAsset.ContainsByPredicate([Package](const TStrongObjectPtr<UPackage>& Listed) { return Listed.Get() == Package; }))
				{
					PackagesWithNoAsset.Emplace(Package);
				}
			}
		}
		if (Objects.IsEmpty())
		{
			return EVerseAssetLoadResult::Loaded;
		}
		const EVerseAssetLoadResult CheckResult = Private::CheckObjectsToDelete(Objects, Sources, ReflectedAssets, OutReason);
		if (CheckResult != EVerseAssetLoadResult::Loaded)
		{
			return CheckResult;
		}
		for (const UObject* Object : Objects)
		{
			CheckedObjects.Add(Object);
		}
		// The model runs a garbage collection, which can remove an object of Objects
		DeleteModel = MakeShared<FAssetDeleteModel>(Objects);
		return EVerseAssetLoadResult::Loaded;
	}

	EVerseAssetLoadResult FVerseAssetDelete::AddAssets(TConstArrayView<FAssetData> Assets, FText& OutReason)
	{
		TArray<FText> Reasons;
		TArray<UObject*> Objects;
		TArray<FSoftObjectPath> ObjectAssets;
		TArray<FAssetData> LoadedAssets;
		for (const FAssetData& Asset : Assets)
		{
			const FText Reason = Private::FindAssetDeleteError(Asset, Sources);
			if (!Reason.IsEmpty())
			{
				Reasons.Add(Reason);
			}
			// As the first assets of the delete, a level loads with its external objects, such as the actors of a World Partition map
			else if (UObject* Object = Asset.GetAsset({ ULevel::LoadAllExternalObjectsTag }))
			{
				Objects.AddUnique(Object);
				LoadedAssets.Add(Asset);
				if (Private::MayChangeVerseProgram(Asset))
				{
					ObjectAssets.Add(Asset.GetSoftObjectPath());
				}
			}
			else
			{
				Reasons.Add(FText::Format(LOCTEXT("AddedAssetNotLoaded", "Cannot delete ``{0}``: it does not load. The Output Log gives the reason."), FText::FromName(Asset.AssetName)));
			}
		}
		if (!Objects.IsEmpty())
		{
			// The added assets take the same checks as the first ones, such as a level which the editor shows
			FText CheckReason;
			const EVerseAssetLoadResult CheckResult = Private::CheckObjectsToDelete(Objects, Sources, ObjectAssets, CheckReason);
			if (CheckResult == EVerseAssetLoadResult::Cancelled)
			{
				return CheckResult;
			}
			if (CheckResult == EVerseAssetLoadResult::Failed)
			{
				Reasons.Add(CheckReason);
			}
			else
			{
				for (UObject* Object : Objects)
				{
					DeleteModel->AddObjectToDelete(Object);
					CheckedObjects.Add(Object);
				}
				AddedAssets.Append(LoadedAssets);
				for (const FSoftObjectPath& AssetPath : ObjectAssets)
				{
					ReflectedAssets.AddUnique(AssetPath);
				}
			}
		}
		OutReason = FText::Join(FText::FromString(TEXT("\n")), Reasons);
		return Reasons.IsEmpty() ? EVerseAssetLoadResult::Loaded : EVerseAssetLoadResult::Failed;
	}

	FText FVerseAssetDelete::FindAddedAssetError() const
	{
		for (const FAssetData& Asset : AddedAssets)
		{
			if (FText Reason = Private::FindAssetDeleteError(Asset, Sources); !Reason.IsEmpty())
			{
				return Reason;
			}
		}
		return FText();
	}

	FVerseAssetDeleteResult FVerseAssetDelete::Run(const FVerseAssetDeleteChoice& Choice)
	{
		FVerseAssetDeleteResult Result;
		if (DeleteModel.IsValid())
		{
			// The steps of the buttons of the delete dialog of the old Content Browser (SDeleteAssetsDialog)
			if (Choice.Action != EVerseAssetDeleteAction::ReplaceReferences && DeleteModel->IsAnythingReferencedInMemoryByUndo())
			{
				GEditor->Trans->Reset(LOCTEXT("DeleteSelectedItem", "Delete Selected Item"));
			}
			if (Choice.bDeleteSourceFiles && DeleteModel->HasAnySourceContentFilesToDelete())
			{
				DeleteModel->DeleteSourceContentFiles();
			}
			// The delete of the engine adds objects to the delete again, such as the bookmarks of a level, and asks the user again. An object
			// added then had no check of the Verse Browser and is not in the dialog, so the delete refuses it: Delete then deletes the other
			// objects, and Force Delete, which checks the objects as one batch, deletes none
			const FDelegateHandle CanDeleteHandle = FEditorDelegates::OnAssetsCanDelete.AddLambda([this](const TArray<UObject*>& Objects, FCanDeleteAssetResult& OutResult)
			{
				for (const UObject* Object : Objects)
				{
					if (Object && !CheckedObjects.Contains(Object))
					{
						UE_LOGF(LogVerseAssetActions, Warning, "'%ls' is not deleted: the engine added it to the delete after the delete dialog.", *Object->GetPathName());
						OutResult.Set(false);
					}
				}
			});
			ON_SCOPE_EXIT
			{
				FEditorDelegates::OnAssetsCanDelete.Remove(CanDeleteHandle);
			};
			switch (Choice.Action)
			{
			case EVerseAssetDeleteAction::Delete:
				DeleteModel->DoDelete();
				break;
			case EVerseAssetDeleteAction::ForceDelete:
				DeleteModel->DoForceDelete();
				break;
			case EVerseAssetDeleteAction::ReplaceReferences:
				// DoReplaceReferences asserts when the asset does not load
				if (Choice.ReplaceReferencesWith.IsValid() && Choice.ReplaceReferencesWith.GetAsset())
				{
					DeleteModel->DoReplaceReferences(Choice.ReplaceReferencesWith);
				}
				else
				{
					FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("ReplacementNotLoaded", "Cannot replace the references with ``{0}``: it does not load. The Output Log gives the reason."),
						FText::FromName(Choice.ReplaceReferencesWith.AssetName)));
				}
				break;
			}
			Result.bHasDeleted = DeleteModel->GetDeletedObjectCount() > 0;
		}
		TArray<UPackage*> Packages;
		TArray<FString> PackageNames;
		for (const TStrongObjectPtr<UPackage>& Package : PackagesWithNoAsset)
		{
			Packages.Add(Package.Get());
			PackageNames.Add(Package->GetName());
		}
		// The reference check of the cleanup counts the hold of PackagesWithNoAsset as a reference
		PackagesWithNoAsset.Reset();
		if (!Packages.IsEmpty())
		{
			// The cleanup skips a package with a reference, and can leave a file which source control or a read-only flag keeps
			ObjectTools::CleanupAfterSuccessfulDelete(Packages, /*bPerformReferenceCheck=*/ true);
			Result.bHasDeleted |= Algo::AnyOf(PackageNames, [](const FString& PackageName) { return !FPackageName::DoesPackageExist(PackageName); });
		}
		// An asset outside the items can go with the delete model or as a package whose class is gone. Replace References leaves a redirector
		// in place of a deleted asset
		Result.bHasDeletedReflectedAssets = ReflectedAssets.ContainsByPredicate([](const FSoftObjectPath& AssetPath)
		{
			const FAssetData Asset = IAssetRegistry::GetChecked().GetAssetByObjectPath(AssetPath);
			return !Asset.IsValid() || Asset.IsRedirector();
		});
		// The delete of the assets can wait for a dialog of source control, and a link above a package can change meanwhile
		ForgetResolvedRoots();
		// The engine removes a folder only when it holds no file, so the .verse files of a folder go first, once no asset stays in it
		TArray<FContentBrowserItemPath> DeletedFolderPaths;
		for (const FVerseEditItem& Item : Items)
		{
			const FString PackagePath = Item.Folder.IsEmpty() ? FString() : Private::FindFolderPackagePath(Item.Folder);
			if (PackagePath.IsEmpty() || Private::HoldsAssets(Item.Folder))
			{
				continue;
			}
			// The disk can change while the assets go, so the folder takes the check of its delete again right before its files go
			if (const FDiskEditCheck Check = CheckDiskEdit(Item.Folder, EDiskEditScope::FolderTree, Sources.Packages, Sources.Plugins); Check.Block != EDiskEditBlock::None)
			{
				FMessageDialog::Open(EAppMsgType::Ok, MakeDiskEditError(GetVerseEditVerb(EVerseEditKind::Delete), Item.Name, Check));
				continue;
			}
			const int32 NumFiles = FVerseCodeActions::FindFolderFiles(Item.Folder).Num();
			const bool bIsDone = FVerseCodeActions::DeleteFolderFiles(Item.Folder);
			const int32 NumFilesLeft = FVerseCodeActions::FindFolderFiles(Item.Folder).Num();
			if (NumFilesLeft > 0)
			{
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("FolderFilesStay", "``{0}`` is deleted, but some of its .verse files stay on disk. The Output Log gives the reason."),
					FText::FromString(Item.Name)));
			}
			else if (!bIsDone)
			{
				FMessageDialog::Open(EAppMsgType::Ok, FText::Format(LOCTEXT("FolderFilesNotMarked", "``{0}`` is deleted, but source control could not mark its .verse files for delete. The Output Log gives the reason."),
					FText::FromString(Item.Name)));
			}
			Result.bHasDeletedVerseFiles |= NumFilesLeft < NumFiles;
			Result.bHasDeleted |= NumFilesLeft < NumFiles;
			DeletedFolderPaths.Add(FContentBrowserItemPath(PackagePath, EContentBrowserPathType::Internal));
		}
		if (!DeletedFolderPaths.IsEmpty())
		{
			// As the asset data source of the old Content Browser (ContentBrowserAssetData::DeleteAssetFolderItems) and ObjectTools::DeleteItems
			FModuleManager::LoadModuleChecked<FContentBrowserModule>(TEXT("ContentBrowser")).GetOnDeleteFolders().Broadcast(DeletedFolderPaths);
			for (const FContentBrowserItemPath& FolderPath : DeletedFolderPaths)
			{
				if (ObjectTools::DeleteEmptyFolderFromDisk(FolderPath.GetInternalPathString()))
				{
					IAssetRegistry::GetChecked().RemovePath(FolderPath.GetInternalPathString());
					Result.bHasDeleted = true;
				}
			}
		}
		// A folder is deleted only when it is gone from the disk. A file which no delete reads, such as a file of another type or a file in a
		// folder which the editor cannot list, keeps the folder
		for (const FVerseEditItem& Item : Items)
		{
			if (!Item.Folder.IsEmpty() && !IFileManager::Get().DirectoryExists(*Item.Folder))
			{
				Result.DeletedFolders.Add(Item.Folder);
			}
		}
		// A delete with Replace References leaves a redirector in place of the asset
		for (const FVerseEditItem& Item : Items)
		{
			const FAssetData Asset = Item.Folder.IsEmpty() && Item.Asset.IsValid() ? IAssetRegistry::GetChecked().GetAssetByObjectPath(Item.Asset.GetSoftObjectPath()) : FAssetData();
			if (Asset.IsValid() && !Asset.IsRedirector())
			{
				Result.AssetsLeft.Add(Item.Name);
			}
		}
		return Result;
	}

	TSharedPtr<FVerseAssetDelete> MakeAssetDelete(TConstArrayView<FVerseEditItem> Items, const FVerseEditSources& Sources, FText& OutReason)
	{
		for (const FVerseEditItem& Item : Items)
		{
			const FContentBrowserItem ContentBrowserItem = Private::FindContentBrowserItem(Item, OutReason);
			if (!ContentBrowserItem.IsValid() || !Private::CanDeleteEachPart(ContentBrowserItem, &OutReason))
			{
				return nullptr;
			}
		}
		return MakeShared<FVerseAssetDelete>(TArray<FVerseEditItem>(Items), Sources);
	}

	bool FolderHoldsAssets(const FString& Folder)
	{
		return Private::HoldsAssets(Folder);
	}

	bool FolderHoldsReflectedAssets(const FString& Folder)
	{
		return Private::FindFolderAssets(Folder).ContainsByPredicate([](const FAssetData& Asset) { return !Asset.IsRedirector() && Private::MayChangeVerseProgram(Asset); });
	}

	FString GetAssetVerseSuffix(const FVerseEditItem& Item)
	{
		const FString AssetName = Item.Asset.AssetName.ToString();
		return Item.Asset.IsValid() && Item.Name.StartsWith(AssetName, ESearchCase::CaseSensitive) ? Item.Name.RightChop(AssetName.Len()) : FString();
	}

	FString MakeAssetName(const FVerseEditItem& Item, const FString& NewName)
	{
		const FString VerseSuffix = GetAssetVerseSuffix(Item);
		return !VerseSuffix.IsEmpty() && NewName.EndsWith(VerseSuffix, ESearchCase::CaseSensitive) ? NewName.LeftChop(VerseSuffix.Len()) : NewName;
	}

	TOptional<FText> FindFolderFileLockError(TConstArrayView<FString> Folders, const FText& Verb, const FString& Name)
	{
		if (!ISourceControlModule::Get().IsEnabled())
		{
			return {};
		}
		TSet<FString> FileSet;
		for (const FString& Folder : Folders)
		{
			for (const FAssetData& Asset : Private::FindFolderAssets(Folder))
			{
				FileSet.Add(USourceControlHelpers::PackageFilename(Asset.PackageName.ToString()));
			}
			// The move of the .verse files marks the old files for delete after it writes the new ones, and a refused mark would leave the old
			// files in the depot beside the new ones
			FileSet.Append(FVerseCodeActions::FindFolderFiles(Folder));
		}
		const TArray<FString> Files = FileSet.Array();
		if (Files.IsEmpty())
		{
			return {};
		}
		// The same rule as FAssetRenameManager, which leaves each such asset out of a rename, and fails the rename when the states cannot be read.
		// The update runs on its own, as a GetState with ForceUpdate gives the kept states also when the update fails
		ISourceControlProvider& Provider = ISourceControlModule::Get().GetProvider();
		TArray<FSourceControlStateRef> States;
		if (Provider.Execute(ISourceControlOperation::Create<FUpdateStatus>(), Files) != ECommandResult::Succeeded
			|| Provider.GetState(Files, States, EStateCacheUsage::Use) != ECommandResult::Succeeded)
		{
			return FText::Format(LOCTEXT("AssetStatesUnknown", "Cannot {0} ``{1}``: source control did not give the state of its files. Try again."), Verb, FText::FromString(Name));
		}
		for (const FSourceControlStateRef& State : States)
		{
			if (State->IsSourceControlled() && State->IsCheckedOutOther())
			{
				return FText::Format(LOCTEXT("AssetCheckedOutByOther", "Cannot {0} ``{1}``: ``{2}`` is checked out by another user."),
					Verb, FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(State->GetFilename())));
			}
			if (State->IsSourceControlled() && !State->IsCurrent())
			{
				return FText::Format(LOCTEXT("AssetNotCurrent", "Cannot {0} ``{1}``: ``{2}`` is out of date. Sync it, then try again."),
					Verb, FText::FromString(Name), FText::FromString(FPaths::GetCleanFilename(State->GetFilename())));
			}
		}
		return {};
	}

	TFunction<bool()> MakeAssetRename(const FVerseEditItem& Item, const FString& NewName, FText& OutReason)
	{
		const FString AssetName = Item.Asset.IsValid() ? MakeAssetName(Item, NewName) : NewName;
		const FContentBrowserItem ContentBrowserItem = Private::FindContentBrowserItem(Item, OutReason);
		if (!ContentBrowserItem.IsValid() || !Private::CanRenameEachPart(ContentBrowserItem, NewName.IsEmpty() ? nullptr : &AssetName, &OutReason))
		{
			return {};
		}
		const FString NewFolder = (Item.Folder.IsEmpty() || NewName.IsEmpty()) ? FString() : FPaths::GetPath(Item.Folder) / NewName;
		if (!NewFolder.IsEmpty() && IFileManager::Get().DirectoryExists(*NewFolder))
		{
			OutReason = FText::Format(LOCTEXT("FolderExists", "Cannot rename ``{0}``: the folder ``{1}`` already exists on disk."), FText::FromString(Item.Name), FText::FromString(NewName));
			return {};
		}
		return [Item, AssetName, NewFolder]()
		{
			// The disk and the Content Browser can change between the check and the run, such as while the inline rename waits for a name
			FText Reason;
			const FContentBrowserItem CurrentItem = Private::FindContentBrowserItem(Item, Reason);
			if (!CurrentItem.IsValid() || !Private::CanRenameEachPart(CurrentItem, &AssetName, &Reason))
			{
				UE_CLOGF(!Reason.IsEmpty(), LogVerseAssetActions, Warning, "%ls", *Reason.ToString());
				return false;
			}
			// A data source of .verse files, such as the one of the Verse Explorer, can move them with the folder, with no word to the asset
			// registry and the open Verse text editors
			const TArray<FString> OldFilePaths = NewFolder.IsEmpty() ? TArray<FString>() : FVerseCodeActions::FindFolderFiles(Item.Folder);
			const bool bIsRenamed = CurrentItem.Rename(AssetName);
			FVerseCodeActions::NotifyFolderFilesMoved(OldFilePaths, Item.Folder, NewFolder);
			if (!bIsRenamed)
			{
				// FAssetRenameManager renames the asset and fails the rename when another asset of the rename fails, such as a localized variant
				// of the asset, and the Verse names of the asset then change as for a full rename. A name compares with its case, as an FName does
				// not, for a rename which changes only the letter case
				if (!NewFolder.IsEmpty() || !Item.Asset.IsValid())
				{
					return false;
				}
				const FSoftObjectPath NewAssetPath(FTopLevelAssetPath(FName(Item.Asset.PackagePath.ToString() / AssetName), FName(AssetName)));
				const FAssetData NewAsset = IAssetRegistry::GetChecked().GetAssetByObjectPath(NewAssetPath);
				return NewAsset.IsValid() && !NewAsset.IsRedirector() && NewAsset.AssetName.ToString().Equals(AssetName, ESearchCase::CaseSensitive);
			}
			// AssetViewUtils::RenameFolder returns true also when an asset stays in the old folder. Therefore the .verse files move only when the
			// old folder holds no asset. A data source of .verse files can move them with the folder first, and the caller then tells the user
			// that only part of the module is renamed
			if (NewFolder.IsEmpty() || Private::HoldsAssets(Item.Folder))
			{
				return NewFolder.IsEmpty();
			}
			// The assets have their new folder already, and the caller tells the user of the .verse files which stay
			return FVerseCodeActions::MoveFolderFiles(Item.Folder, NewFolder);
		};
	}
} // namespace VerseContentBrowser

#undef LOCTEXT_NAMESPACE
