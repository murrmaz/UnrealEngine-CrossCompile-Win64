// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Internationalization/Text.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"

class FUICommandList;
class SNavigableContentView;

namespace TedsContentBrowser::Private
{
	/**
	 * Returns the Rename, Duplicate, Delete, Copy and Paste commands of FGenericCommands for the rows of GetRows. Rename calls BeginRename for
	 * one row, and Duplicate calls DuplicateItems. Duplicate and Delete run when the content source accepts one of the rows. Delete deletes
	 * the items which the content source accepts, and shows the reason of each other item in a notification. Copy puts the paths of the rows
	 * on the clipboard, and Paste calls PasteItemPaths. Each check and each run of a command calls GetRows
	 */
	TSharedRef<FUICommandList> MakeItemEditCommands(const TSharedRef<SNavigableContentView>& View,
		TFunction<TArray<UE::Editor::DataStorage::RowHandle>()> GetRows, TFunction<void(UE::Editor::DataStorage::RowHandle)> BeginRename);

	/**
	 * Returns the first name for a copy of the item of Row which the content source of View accepts. The name ends with the last number of
	 * the item name plus one (Rock3 for Rock2, Rock1 for Rock). Returns an empty string when the content source accepts none of the first
	 * 100 names
	 */
	FString FindDuplicateName(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row);

	/**
	 * Returns true if Name is the current name of the item of Row, or if the content source of View can rename the item to Name. Otherwise,
	 * returns false with the reason in OutError
	 */
	bool VerifyRenameName(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row, const FString& Name, FText& OutError);

	/**
	 * Renames the item of Row to Name through the content source of View, then selects the renamed item in View when the rename is Done. Does
	 * nothing when Name is the current name of the item
	 */
	void RenameItem(SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row, const FString& Name);

	/** Returns the path of Row, with a final '/' for a location, or empty for a row with no path */
	FString MakeItemPathText(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row);

	/** Returns MakeItemPathText of each of Rows which has a path, one path on each line */
	FString MakeItemPathsText(const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);

	/**
	 * Copies the items at the paths of Text, one path on each line, into the first current location of View. Skips a line with a final '/',
	 * the path of a location. Copies the items which share a path only when Text has that path once for each of them. Shows in a
	 * notification each skipped path, with a path which no item has, and the reason of each item which the content source cannot copy there
	 */
	void PasteItemPaths(const SNavigableContentView& View, const FString& Text);

	/**
	 * Duplicates the items of Rows which the content source of View accepts, and shows the reason of each other item in a notification. For
	 * one item, opens the location of the item when View does not show that location, then starts an
	 * inline rename for the name of the copy. For several items, or in a view of the picked items of a palette, copies each item at once with
	 * the name of FindDuplicateName
	 */
	void DuplicateItems(SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);
}
