// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CollectionManagerTypes.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Math/Color.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"

class ICollectionContainer;

namespace UE::Editor::ContentBrowser
{
	class IContentSource;
}

/** The Content Browser collections in the views of the content sources. The content source reads and writes its items in a collection */
namespace TedsContentBrowser::Private::Collections
{
	/** Returns the given collection, then, with the given recursion mode of the children, its child collections at every level */
	TArray<FCollectionNameType> GetListedCollections(const FCollectionRef& Collection, ECollectionRecursionFlags::Flags RecursionMode);

	/**
	 * Returns the rows of the items of the given content source in the static collection, each row once. With the given recursion mode
	 * of the children, also returns the rows of the child collections at every level
	 */
	TArray<UE::Editor::DataStorage::RowHandle> GetRows(
		const UE::Editor::ContentBrowser::IContentSource& ContentSource,
		const FCollectionRef& Collection,
		ECollectionRecursionFlags::Flags RecursionMode);

	/** Returns the collections of the given container which the collection list of the Content Browser shows, sorted by name */
	TArray<FCollectionNameType> GetShownCollections(const ICollectionContainer& Container);

	/** Returns true if the given collection is the given parent collection, or a child collection of it at any level */
	bool IsSelfOrChild(const FCollectionRef& ParentCollection, const ICollectionContainer& Container, const FCollectionNameType& Collection);

	/** Removes the items of the given rows of the given content source from the static collection, and shows the error of a failed change */
	void RemoveRowsFromCollection(const UE::Editor::ContentBrowser::IContentSource& ContentSource, const FCollectionRef& Collection, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);

	/** A collection which a menu entry asks for, created once the user names it */
	struct FNewCollection
	{
		TSharedPtr<ICollectionContainer> Container;
		ECollectionShareType::Type ShareType = ECollectionShareType::CST_Local;
		ECollectionStorageMode::Type StorageMode = ECollectionStorageMode::Static;

		/** The search of a dynamic collection */
		FString DynamicQuery;

		/** The parent collection, or unset for a collection at the top level */
		TOptional<FCollectionNameType> ParentCollection;

		/** The free name which the user changes in the rename in place */
		FName DefaultName;
	};

	/**
	 * Creates the given new collection with the given name. Returns the collection. Shows each error, and returns unset when the
	 * collection cannot be created
	 */
	TOptional<FCollectionRef> CreateCollection(const FNewCollection& NewCollection, FName Name);

	/** The revision control state of a collection, as the collection list of the Content Browser shows it */
	enum class EStatus : uint8
	{
		UpToDate,
		OutOfDate,
		CheckedOutByAnotherUser,
		Conflicted,
		MissingSourceControl,
		HasLocalChanges,
	};

	/** Returns the revision control state of the collection */
	EStatus GetStatus(const FCollectionRef& Collection);

	/** Asks the revision control provider for the state of the files of the given collections */
	void QueueStatusUpdate(TConstArrayView<FCollectionRef> Collections);

	/** Returns the warning of the given status, as the collection list of the Content Browser shows it, or an empty text for UpToDate */
	FText GetStatusWarning(EStatus Status);

	/** Returns the color of the collection, or the default color of the collections of the Content Browser */
	FLinearColor GetColor(const FCollectionRef& Collection);

	/** Returns true if the given container writes the collections of the given share type, with their files under revision control */
	bool CanUseShareType(const ICollectionContainer& Container, ECollectionShareType::Type ShareType);

	/**
	 * Returns true if the given collection can be renamed, recolored or moved to another share type: its container writes it, and a
	 * shared or a private collection has its files under revision control, as in SCollectionView. The collection menus call
	 * ForceContainerStatusUpdate when they open, and QueueContainerStatusUpdate updates the state for the actions before the first menu
	 */
	bool CanChangeCollection(const FCollectionRef& Collection);

	/** Queues an update of the revision control state read by CanChangeCollection, for each visible collection container */
	void QueueContainerStatusUpdate();

	/**
	 * Reads the revision control state read by CanChangeCollection from the server for each given container, as FCollectionContextMenu
	 * does when a menu opens
	 */
	void ForceContainerStatusUpdate(TConstArrayView<TSharedPtr<ICollectionContainer>> Containers);

	/** Returns true if the given collection of the given container has the given storage mode */
	bool HasStorageMode(ICollectionContainer& Container, const FCollectionNameType& Collection, ECollectionStorageMode::Type StorageMode);

	/** Shows the given error of a failed change of a collection in a notification, unless the error is empty */
	void ShowError(const FText& Error);

	/** Renames the collection to the given name. Returns true when the collection has the new name, else shows the error of a failed rename */
	bool RenameCollection(const FCollectionRef& Collection, const FString& NewName);

	/**
	 * Returns the error which stops a move of the given collection below the given parent collection of the given container, or to the
	 * top level of the container when the parent collection is unset. Returns unset when the move can be done
	 */
	TOptional<FText> GetReparentError(const FCollectionRef& Collection, const ICollectionContainer& Container, const TOptional<FCollectionNameType>& ParentCollection);

	/**
	 * Moves the given collection below the given parent collection, or to the top level of its container when the parent collection is
	 * unset. Returns true when the collection moved, else shows the error of the failed move
	 */
	bool ReparentCollection(const FCollectionRef& Collection, const TOptional<FCollectionNameType>& ParentCollection);

}
