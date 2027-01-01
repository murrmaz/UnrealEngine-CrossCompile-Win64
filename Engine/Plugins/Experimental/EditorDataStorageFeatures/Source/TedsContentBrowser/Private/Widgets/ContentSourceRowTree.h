// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Handles.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
	class FColumnSearcherInterface;
}

namespace TedsContentBrowser::Private
{
	/** The kind of row which FContentSourceRowTree::FindChildRowsByName returns */
	enum class EChildRowKind : uint8
	{
		Folder,
		Item,
		// A folder, else an item, for the last name of a path, which names a folder and an item of the same name alike
		FolderFirst,
	};

	/** Returns the text of the first of Searchers which gives one for Row */
	FString ReadCellText(
		const UE::Editor::DataStorage::ICoreProvider& Storage,
		TConstArrayView<TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>> Searchers,
		UE::Editor::DataStorage::RowHandle Row);

	/** The navigation tree of a content source with a hierarchy: the paths, names and path keys of its rows */
	struct FContentSourceRowTree
	{
		UE::Editor::DataStorage::ICoreProvider& Storage;
		const UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams& Hierarchy;
		UE::Editor::DataStorage::RowHandle RootLocation;
		// The searchers of the name column
		TConstArrayView<TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>> NameSearchers;
		// The location of each item of FindExtraItems of Hierarchy, or null for a tree which walks only down to these items
		const TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>* ExtraItemLocations = nullptr;

		/** Returns the rows from RootLocation down to Row, or none for a row below no root */
		TArray<UE::Editor::DataStorage::RowHandle> BuildPathFromRoot(UE::Editor::DataStorage::RowHandle Row) const;

		/** Returns the parent of Row in NavigationHierarchy, else the location of Row as an extra item, else InvalidRowHandle */
		UE::Editor::DataStorage::RowHandle GetParentRow(UE::Editor::DataStorage::RowHandle Row) const;

		bool IsNavigableRow(UE::Editor::DataStorage::RowHandle Row) const;

		/**
		 * Returns true if Row is a location, or an item which matches the conditions of Query, as a location lists its items. Each item
		 * matches a Query with no conditions. The tree shows a location by NavigableConditions of Hierarchy, so Query does not test it.
		 * Compile the conditions of Query first
		 */
		bool IsShownByQuery(UE::Editor::DataStorage::RowHandle Row, const UE::Editor::DataStorage::FQueryDescription& Query) const;

		/** Returns the children of Row in NavigationHierarchy, then the extra items of a location when the hierarchy has FindExtraItems. Call on the game thread */
		TArray<UE::Editor::DataStorage::RowHandle> GetChildRows(UE::Editor::DataStorage::RowHandle Row) const;

		FString GetItemName(UE::Editor::DataStorage::RowHandle Row) const;

		/** Returns the children of Rows of the kind Kind named Name in the same case, or in any case when none has the same case */
		TArray<UE::Editor::DataStorage::RowHandle> FindChildRowsByName(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, const FString& Name, EChildRowKind Kind) const;

		/** Returns the key of Row for saved data, from the names of its path (MakeItemPathKey), or empty */
		FString GetItemPathKey(UE::Editor::DataStorage::RowHandle Row) const;

		/**
		 * Returns the rows of Keys from GetItemPathKey, each a folder or an item as its key says, with the case of its key. A key which two
		 * rows share gives both
		 */
		TArray<UE::Editor::DataStorage::RowHandle> FindItemsByPathKey(TConstArrayView<FString> Keys) const;

		/**
		 * Returns the first row of Rows which IsListedInFolder accepts and which neither ExcludedItems nor Query hides, a row of
		 * NavigationHierarchy before an extra item. Rows are rows of one path, such as a child and an extra item of one name, which a
		 * content source can give. InvalidRowHandle when none is listed
		 */
		UE::Editor::DataStorage::RowHandle PickListedRow(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
			const TFunction<bool(UE::Editor::DataStorage::RowHandle)>& ExcludedItems, const UE::Editor::DataStorage::FQueryDescription& Query) const;

		/**
		 * Returns the location of each extra item on the paths of Keys from GetItemPathKey, from a walk down the names of each key, or none
		 * when the hierarchy has no FindExtraItems. Call on the game thread
		 */
		TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> FindExtraItemLocationsOnPaths(TConstArrayView<FString> Keys) const;

		/**
		 * Returns true if a folder lists Row: each row of its path below RootLocation is a navigable row, none is hidden, and
		 * BuildPathFromRoot gives the path
		 */
		bool IsListedInFolder(UE::Editor::DataStorage::RowHandle Row) const;

		/**
		 * IsListedInFolder, which keeps in InOutLocationDepths the number of rows from each location of the walk up to RootLocation, or
		 * INDEX_NONE for a location which lists no row, so the test of the other rows of these locations reads it and walks no further up
		 */
		bool IsListedInFolder(UE::Editor::DataStorage::RowHandle Row, TMap<UE::Editor::DataStorage::RowHandle, int32>& InOutLocationDepths) const;

		/**
		 * Asks FindExtraItems of Hierarchy for Location, each navigable row below it and each navigable extra item. Returns the location of
		 * each extra item. Call on the game thread
		 */
		TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> FindExtraItemLocations(UE::Editor::DataStorage::RowHandle Location) const;

	private:
		/** The rows which the names of a path key match, and the location of each extra item on their paths */
		struct FPathKeyMatch
		{
			TArray<UE::Editor::DataStorage::RowHandle> Rows;
			TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> ExtraItemLocations;
		};

		/** The children of each location which the walks of one call listed, by name */
		struct FChildRowsByName;

		/**
		 * Returns the rows which the names of Key match, each a folder or an item as Key says, with their case. InOutChildRows, when set,
		 * keeps the children of each location of the walk, so the walks of the other keys of one call list each location once
		 */
		FPathKeyMatch MatchPathKey(const FString& Key, FChildRowsByName* InOutChildRows) const;
	};
}
