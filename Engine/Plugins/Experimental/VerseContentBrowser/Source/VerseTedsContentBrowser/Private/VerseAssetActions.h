// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AssetRegistry/AssetData.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Internationalization/Text.h"
#include "Misc/Optional.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/ObjectKey.h"
#include "UObject/SoftObjectPath.h"
#include "UObject/StrongObjectPtr.h"
#include "VerseItemActions.h"

class FAssetDeleteModel;
class UPackage;

/**
 * Renames and deletes assets and the folders of modules as the old Content Browser does. A .verse file is not an asset, therefore the rename
 * or the delete of a folder module also moves or deletes the .verse files of the folder. The delete runs in two steps around the delete dialog
 * of the Verse Browser
 */
namespace VerseContentBrowser
{
	/** The button of the delete dialog which the user pressed, as in the delete dialog of the old Content Browser */
	enum class EVerseAssetDeleteAction : uint8
	{
		Delete,
		ForceDelete,
		ReplaceReferences,
	};

	/** The choice of the user in the delete dialog */
	struct FVerseAssetDeleteChoice
	{
		EVerseAssetDeleteAction Action = EVerseAssetDeleteAction::Delete;

		/** The asset which takes the references to the deleted assets, for ReplaceReferences */
		FAssetData ReplaceReferencesWith;

		/** Whether the delete also removes the source content files of the deleted assets, such as the .fbx file of a mesh */
		bool bDeleteSourceFiles = false;
	};

	/** What the delete of FVerseAssetDelete removed */
	struct FVerseAssetDeleteResult
	{
		/** Whether the delete removed an asset, a folder or a .verse file */
		bool bHasDeleted = false;

		/** Whether the delete removed a .verse file */
		bool bHasDeletedVerseFiles = false;

		/** The full paths of the folders of the items which the delete removed from the disk */
		TSet<FString> DeletedFolders;

		/** Whether the delete removed an asset of FVerseAssetDelete which is no item and which can change the Verse program */
		bool bHasDeletedReflectedAssets = false;

		/** The names of the asset items which keep their asset after the delete, such as an asset which the engine could not delete */
		TArray<FString> AssetsLeft;
	};

	/** The result of FVerseAssetDelete::LoadAssets */
	enum class EVerseAssetLoadResult : uint8
	{
		Loaded,
		Cancelled,
		Failed,
	};

	/**
	 * The delete of the assets and the folders of items, in two steps around the delete dialog of the Verse Browser: the load of the assets,
	 * then the delete. The steps follow the delete of the old Content Browser (ObjectTools::DeleteItems, AssetViewUtils::DeleteFolders), which
	 * shows its own dialog between them
	 */
	class FVerseAssetDelete
	{
	public:
		FVerseAssetDelete(TArray<FVerseEditItem> InItems, FVerseEditSources InSources);

		/** Load the assets of the items and of their folders, and find what refers to them. Returns Failed with the reason when the engine refuses the delete */
		EVerseAssetLoadResult LoadAssets(FText& OutReason);

		/** Returns the model of the assets to delete for the delete dialog, or null when the items hold no asset */
		const TSharedPtr<FAssetDeleteModel>& GetDeleteModel() const
		{
			return DeleteModel;
		}

		/**
		 * Add Assets to the delete, after the checks of LoadAssets, for Add to Pending Deletes of the delete dialog. Returns Failed with the
		 * reasons of the assets which stay out of the delete
		 */
		EVerseAssetLoadResult AddAssets(TConstArrayView<FAssetData> Assets, FText& OutReason);

		/**
		 * Returns the reason why the delete cannot take an asset which no item holds, such as an asset added in the delete dialog or a localized
		 * variant, else an empty text. The disk can change while the delete dialog waits for the user, so the delete checks these assets again
		 * after the dialog
		 */
		FText FindAddedAssetError() const;

		/** Returns true when the delete holds an asset which is no item and which can change the Verse program */
		bool HasReflectedAssets() const
		{
			return !ReflectedAssets.IsEmpty();
		}

		/**
		 * Delete the assets as Choice says, then the .verse files and the folders of the items. The .verse files of a folder go only when no
		 * asset stays in the folder. Call LoadAssets first
		 */
		FVerseAssetDeleteResult Run(const FVerseAssetDeleteChoice& Choice);

	private:
		TArray<FVerseEditItem> Items;

		/** The packages and the plugins of the edit, for the checks of the assets which no item holds and of the folders before their delete */
		FVerseEditSources Sources;

		/** The model of the loaded assets, or null when the items hold no asset */
		TSharedPtr<FAssetDeleteModel> DeleteModel;

		/**
		 * The assets which are no item and which can change the Verse program: the assets of the folders, the localized variants of the
		 * assets of the items, the assets which the engine adds to a delete, such as the bookmarks of a level, and the assets added in the
		 * delete dialog
		 */
		TArray<FSoftObjectPath> ReflectedAssets;

		/** The localized variants and the assets added in the delete dialog, which no item holds */
		TArray<FAssetData> AddedAssets;

		/** The objects which passed the checks of the delete, as the engine can add objects when it deletes */
		TSet<FObjectKey> CheckedObjects;

		/**
		 * The packages of the assets which do not load as their class is gone, which the delete removes as packages, as ObjectTools::DeleteAssets
		 * does. Held until the delete, as the delete model runs a garbage collection which would drop a package which nothing else holds
		 */
		TArray<TStrongObjectPtr<UPackage>> PackagesWithNoAsset;
	};

	/**
	 * Returns the delete of the assets or the folders of Items, with the packages and the plugins of Sources, or null with the reason when a
	 * data source of the Content Browser refuses it
	 */
	TSharedPtr<FVerseAssetDelete> MakeAssetDelete(TConstArrayView<FVerseEditItem> Items, const FVerseEditSources& Sources, FText& OutReason);

	/**
	 * Returns true when the folder at the full path Folder, or a folder below it, holds an asset other than a redirector, in the asset registry
	 * or as a package file on disk
	 */
	bool FolderHoldsAssets(const FString& Folder);

	/** Returns true when the folder at the full path Folder, or a folder below it, holds an asset which a Verse definition can link to */
	bool FolderHoldsReflectedAssets(const FString& Folder);

	/** Returns the suffix after the asset name in the Verse name of Item, such as _asset in Rock_asset for the asset Rock */
	FString GetAssetVerseSuffix(const FVerseEditItem& Item);

	/** Returns the asset name for NewName after a rename of Item: NewName without the suffix of GetAssetVerseSuffix, such as Stone for Stone_asset */
	FString MakeAssetName(const FVerseEditItem& Item, const FString& NewName);

	/**
	 * Returns why a rename would leave an asset or a .verse file of Folders in its folder, else unset: source control shows the file as checked
	 * out by another user or out of date, or gives no states. Asks source control for the current states, which takes a moment
	 */
	TOptional<FText> FindFolderFileLockError(TConstArrayView<FString> Folders, const FText& Verb, const FString& Name);

	/**
	 * Returns the rename of the asset or of the folder of Item to NewName, or an empty function with the reason in OutReason. With an empty
	 * NewName, only checks that Item can be renamed. The rename returns false when it failed, when the user cancelled it, or when a file of the
	 * folder stays in the old folder
	 */
	TFunction<bool()> MakeAssetRename(const FVerseEditItem& Item, const FString& NewName, FText& OutReason);
} // namespace VerseContentBrowser
