// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CollectionManagerTypes.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "ContentSourceCollections.h"
#include "DataStorage/Handles.h"
#include "Misc/Optional.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"

class FMenuBuilder;
class FUICommandList;
class ICollectionContainer;
class SWidget;

namespace UE::Editor::ContentBrowser
{
	class IContentSource;
}

/** The menus of the Content Browser collections in the views of the content sources, with the entries and the labels of SCollectionView */
namespace TedsContentBrowser::Private::Collections
{
	/** Called with the new collection of the picked menu entry, which the user then names */
	using FNewCollectionCallback = TFunction<void(const FNewCollection& NewCollection)>;

	/**
	 * Adds the entries "Shared Collection", "Private Collection" and "Local Collection" under the heading "New <StorageMode> Collection",
	 * or "New <StorageMode> Child Collection" with a parent collection. Each entry calls the given callback with a new collection of the
	 * given storage mode in the given container, below the given parent collection when set. A dynamic collection saves the given query
	 */
	void AddNewCollectionEntries(
		FMenuBuilder& MenuBuilder,
		const TSharedRef<ICollectionContainer>& Container,
		ECollectionStorageMode::Type StorageMode,
		FNewCollectionCallback OnNewCollectionPicked,
		const FString& DynamicQuery = FString(),
		const TOptional<FCollectionNameType>& ParentCollection = {});

	/**
	 * Adds the entries which save the given query as a new dynamic collection, or over the search of an existing dynamic collection, for
	 * each visible collection container which the user can change. Several containers get a submenu each. A new collection is passed to
	 * the given callback
	 */
	void AddSaveSearchEntries(FMenuBuilder& MenuBuilder, const FString& Query, FNewCollectionCallback OnNewCollectionPicked);

	/** Returns true while a visible collection container which the user can change has a collection */
	bool CanManageCollections();

	/**
	 * Adds the Manage Collections submenu of the right-click menu of the items of the given rows of the given content source, as in the
	 * Content Browser: a check box for each static collection, checked when the collection holds every item. A click on a checked
	 * collection removes the items, and a click on another one adds them
	 */
	void AddManageCollectionsEntry(FMenuBuilder& MenuBuilder, const TSharedRef<const UE::Editor::ContentBrowser::IContentSource>& ContentSource, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);

	/**
	 * Returns the right-click menu of the given collections. Its Rename entry runs the FGenericCommands Rename command of the given command
	 * list, and a new child collection is passed to the given callback
	 */
	TSharedRef<SWidget> MakeCollectionMenu(TConstArrayView<FCollectionRef> Collections, TSharedRef<const FUICommandList> Commands, FNewCollectionCallback OnNewCollectionPicked);
}
