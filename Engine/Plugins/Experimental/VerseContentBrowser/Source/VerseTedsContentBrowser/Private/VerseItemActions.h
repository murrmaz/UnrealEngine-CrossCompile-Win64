// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AssetRegistry/AssetData.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "Containers/VersePath.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Misc/Optional.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "VerseReadOnlyDomains.h"

enum class EVerseCodeModelState : uint8;
namespace UE::Editor::DataStorage { class ICoreProvider; }

/**
 * The edits of the items of the Verse content source. An asset or a module with a folder uses the asset actions of the old Content Browser,
 * such as MakeAssetDelete. A Verse definition or an inline module uses FVerseCodeActions. After a rename, the favorites and the collection
 * items move to the new Verse path. An edit which changes the Verse program starts the Verse build
 */
namespace VerseContentBrowser
{
	/** The kinds of edit of the Verse content source, with the names of the old Content Browser */
	enum class EVerseEditKind : uint8
	{
		Rename,
		Delete,
	};

	/** An edit of items of the Verse content source */
	struct FVerseEdit
	{
		EVerseEditKind Kind = EVerseEditKind::Delete;

		/** The rows of the items to edit, before the edit. A rename takes one row */
		TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows;

		/** The name after a rename. Empty to check the rename with no name */
		FString NewName;
	};

	/** The run of an edit of the Verse content source, which updates Result until the edit ends */
	using FVerseEditRun = TFunction<void(const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult>& Result)>;

	/** What an item of the Verse content source is, for an edit */
	enum class EVerseEditItemKind : uint8
	{
		Domain,
		/** A module of a folder, such as the folder Props of a plugin */
		FolderModule,
		/** A module declared in a .verse file, such as `Props := module:` */
		InlineModule,
		/** A folder which holds only extra assets, such as Maps */
		VirtualModule,
		/** A class, an interface or a struct of a .verse file */
		VerseDefinition,
		/** An asset: a reflected asset, its _asset variable, or an extra asset */
		Asset,
	};

	/** An item of the Verse content source for an edit. FVerseEditItem holds paths and not rows, because a Verse build replaces the rows */
	struct FVerseEditItem
	{
		EVerseEditItemKind Kind = EVerseEditItemKind::Asset;

		/** The Verse name of the item, such as Rock_asset */
		FString Name;

		/** The Verse path of the item, such as /MyGame/Props/Rock */
		FString VersePath;

		FAssetData Asset;

		/**
		 * The full path of the folder of a domain, a folder module or a virtual module. Empty for the other kinds. An edit takes one item for
		 * each folder of a module with folders in several plugins
		 */
		FString Folder;

		/** Whether the asset has no Verse definition (such as a level). An edit of an extra asset does not change the Verse program */
		bool bIsExtraAsset = false;
	};

	/** The Verse packages, the Verse plugins and the state of the Verse Code Model for the checks of the edits */
	struct FVerseEditSources
	{
		/** The packages of the Verse compiler, and the plugins with no package yet, as the Add menu finds the folder of a module */
		TArray<FVersePackagePath> Packages;

		/** The plugins with content and a Verse path */
		TArray<FVersePackagePath> Plugins;

		/** Unset only before the Verse Code Model subsystem starts or after it stops */
		TOptional<EVerseCodeModelState> CodeModelState;

		/** The Verse paths of the edits of the Verse Code Model which are not on disk, from FindUnsavedVersePaths */
		TArray<UE::Core::FVersePath> UnsavedVersePaths;
	};

	/** A Verse path before and after an edit */
	struct FVersePathChange
	{
		FString OldVersePath;
		FString NewVersePath;

		/** Whether the item is a module. A change of a module also changes the paths below the module */
		bool bIsModule = false;
	};

	/** Returns the verb of EditKind, such as delete, for the reasons of the edits */
	FText GetVerseEditVerb(EVerseEditKind EditKind);

	/**
	 * Returns the Verse packages and plugins and the state and the unsaved edits of the Verse Code Model. The result is cached for the current frame, because a
	 * menu checks many edits in one frame
	 */
	const FVerseEditSources& GatherVerseEditSources();

	/**
	 * Returns the FVerseEditItem of Row, or unset for a row which no edit takes (such as a function). A module with a folder on disk is a
	 * folder module, and a module with no folder is an inline module
	 */
	TOptional<FVerseEditItem> MakeVerseEditItem(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row,
		const FVerseEditSources& Sources);

	/**
	 * Returns why no edit of EditKind can run on Item, else unset. The reasons are:
	 * - no Verse package or plugin of the project holds Item
	 * - Item is read-only
	 * - Item is a domain or the root of a plugin
	 * - Item is a module which holds the root of a plugin
	 * The checks of each kind of edit come after these checks
	 */
	TOptional<FText> FindSharedEditError(const FVerseEditItem& Item, EVerseEditKind EditKind, const FVerseEditSources& Sources);

	/**
	 * Returns why the item of Row cannot take NewName in a rename, else unset. Checks the item as FindSharedEditError does, then the name. The
	 * checks of the item which read the disk run only in MakeVerseItemEdit, as the inline rename checks each new name as the user types it
	 */
	TOptional<FText> FindRenameNameError(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row, const FString& NewName);

	/**
	 * Returns the items which an edit of EditKind of Items changes: drops each item which another item of Items covers, such as the variable
	 * Rock_asset beside its class Rock, or an item inside a module of Items, and gives a module one item for each editable folder. Unset, with
	 * the reason in OutReason, when a Verse package of such a folder has legacy .vmodule files
	 */
	TOptional<TArray<FVerseEditItem>> FindItemsToEdit(TArray<FVerseEditItem> Items, EVerseEditKind EditKind, const FVerseEditSources& Sources, FText& OutReason);

	/** Returns the edit of the Verse content source for Edit, or an empty function with the reason in OutReason */
	FVerseEditRun MakeVerseItemEdit(const UE::Editor::DataStorage::ICoreProvider& Storage, const FVerseEdit& Edit, FText* OutReason);

	/**
	 * Returns VersePath after Change: the new Verse path of Change for its old Verse path, or for a path below it when Change is a module, else
	 * an empty string. The domain matches in any case, and each other level with its case
	 */
	FString RenameVersePath(FStringView VersePath, const FVersePathChange& Change);

	/**
	 * Replace the old Verse path of Change with its new Verse path in each static collection which the user can edit, on the next frame. A
	 * collection keeps a Verse path for an item with no asset, and the engine rename of an asset does not update that Verse path
	 */
	void RenameCollectionVersePaths(const FVersePathChange& Change);
} // namespace VerseContentBrowser
