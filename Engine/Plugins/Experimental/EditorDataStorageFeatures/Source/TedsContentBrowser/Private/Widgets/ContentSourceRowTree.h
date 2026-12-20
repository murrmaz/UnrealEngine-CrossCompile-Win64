// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Handles.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
	class FColumnSearcherInterface;
}

namespace TedsContentBrowser::Private
{
	/** The kind of row which FContentSourceRowTree::FindChildRowByName returns */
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

		/** Returns the rows from RootLocation down to Row, or none for a row below no root */
		TArray<UE::Editor::DataStorage::RowHandle> BuildPathFromRoot(UE::Editor::DataStorage::RowHandle Row) const;

		bool IsNavigableRow(UE::Editor::DataStorage::RowHandle Row) const;

		TArray<UE::Editor::DataStorage::RowHandle> GetChildRows(UE::Editor::DataStorage::RowHandle Row) const;

		FString GetItemName(UE::Editor::DataStorage::RowHandle Row) const;

		/** Returns the child of Row of the kind Kind named Name, with the same case first, or InvalidRowHandle */
		UE::Editor::DataStorage::RowHandle FindChildRowByName(UE::Editor::DataStorage::RowHandle Row, const FString& Name, EChildRowKind Kind) const;

		/** Returns the key of Row for saved data, from the names of its path (MakeItemPathKey), or empty */
		FString GetItemPathKey(UE::Editor::DataStorage::RowHandle Row) const;

		/** Returns the rows of Keys from GetItemPathKey, each a folder or an item as its key says, with the case of its key */
		TArray<UE::Editor::DataStorage::RowHandle> FindItemsByPathKey(TConstArrayView<FString> Keys) const;

		/** Returns true if a folder lists Row: each row of its path below RootLocation is a navigable row, and none is hidden */
		bool IsListedInFolder(UE::Editor::DataStorage::RowHandle Row) const;
	};
}
