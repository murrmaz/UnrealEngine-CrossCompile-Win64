// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "Input/Reply.h"
#include "Internationalization/Text.h"
#include "Misc/Optional.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"

class FDragDropEvent;
class FDragDropOperation;
class FMenuBuilder;
class FUICommandList;
class SNavigableContentView;
class SWidget;
struct FSlateBrush;

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
}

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

	/**
	 * Adds the Move Here and Copy Here entries of a drop of Rows on TargetLocation to MenuBuilder, under the extension hooks MoveHere and
	 * CopyHere, if the content source of View can move or copy one of Rows there. An entry which cannot run is disabled. Each entry checks the
	 * items again when the user picks it, and shows in a notification the reason of each item which it skips. Returns false and adds nothing
	 * when neither edit can run
	 * @param PathKeys The path key of each of Rows from SNavigableContentView::GetPathKeysToResolve, which finds a row again after a refresh
	 * replaced it. Empty reads the path keys of Rows from View
	 */
	bool AddMoveCopyEntries(FMenuBuilder& MenuBuilder, const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
		UE::Editor::DataStorage::RowHandle TargetLocation, TConstArrayView<FString> PathKeys = {});

	/**
	 * Records the path key of each row of the drag of Event, if the drag carries no path key, View lists each of its rows and no view recorded
	 * them yet. A TEDS list or tree drags its rows with no path key, and a drop target of any view finds the rows again by these path keys
	 * after a refresh of the content source replaced them. Call it as the drag enters View, which Slate does first for the view which starts
	 * the drag
	 */
	void RecordDragPathKeys(const SNavigableContentView& View, const FDragDropEvent& Event);

	/** The drop target for the items of a content source on a location of its view. A drop opens a menu with Move Here and Copy Here */
	class FItemDropTarget final
	{
	public:
		/**
		 * Returns Handled and shows on the decorator of the drag what a drop on the location of FindTargetLocation does, if the drag holds rows
		 * listed in View and the content source of View can move or copy one of them there or gives a reason. Else returns Unhandled and
		 * restores the default tooltip of the decorator
		 */
		FReply DragOver(const SNavigableContentView& View, const FDragDropEvent& Event, TFunctionRef<UE::Editor::DataStorage::RowHandle()> FindTargetLocation);

		/**
		 * Opens the menu of Move Here and Copy Here at the cursor when the content source can move or copy the dragged rows to the location of
		 * FindTargetLocation. Returns Unhandled for a drop which DragOver does not handle, or a drop over another widget than the last DragOver
		 */
		FReply Drop(const TSharedRef<SWidget>& MenuParent, const SNavigableContentView& View, const FDragDropEvent& Event,
			TFunctionRef<UE::Editor::DataStorage::RowHandle()> FindTargetLocation);

		/** Restores the default tooltip of the decorator after DragOver changed it, and forgets the location of the last DragOver */
		void DragLeave(const FDragDropEvent& Event);

		/**
		 * Returns the row under the cursor of Event in the table viewer of ViewerWidgetRow, else InvalidRowHandle. Call it on each DragOver, so
		 * a Drop finds the row after the table viewer removed its drop target
		 */
		UE::Editor::DataStorage::RowHandle FindRowUnderDrag(const UE::Editor::DataStorage::ICoreProvider& Storage,
			UE::Editor::DataStorage::RowHandle ViewerWidgetRow, const FDragDropEvent& Event);

	private:
		/** A drag over a location: the rows of the drag, and whether the content source can move or copy them into the location */
		struct FItemDrop
		{
			TWeakPtr<FDragDropOperation> Operation;
			uint32 ItemEditRevision = 0;
			TArray<UE::Editor::DataStorage::RowHandle> DraggedRows;
			/** The rows which Operation drags, with the path key of each when the drag has them, from which DraggedRows comes */
			TArray<UE::Editor::DataStorage::RowHandle> OperationRows;
			TArray<FString> OperationPathKeys;
			UE::Editor::DataStorage::RowHandle TargetLocation = UE::Editor::DataStorage::InvalidRowHandle;
			/** The text and the icon of the decorator of the drag over the location: what a drop does, else why no item can go there */
			FText ToolTip;
			const FSlateBrush* ToolTipIcon = nullptr;
			/** Whether a row of the drag is gone and has a path key, which a later search can find again after a refresh */
			bool bCanFindRowsAgain = false;
			/** The time of the search of DraggedRows, in seconds of FPlatformTime */
			double SearchSeconds = 0.0;
			/** The innermost widget under the cursor at the last DragOver */
			TWeakPtr<SWidget> HoveredWidget;
		};

		void ResetToolTip(const FDragDropEvent& Event);

		/**
		 * Returns the drop of the rows of Event on the location of FindTargetLocation, else null. Asks the content source again only when the
		 * location or the edit revision of View changes, or a dragged row is gone, because a drag calls DragOver on each move of the mouse. A
		 * search which found no row runs again while bCanFindRowsAgain is true: at most every half second, else at once for a drop when
		 * bIsDrop is true
		 */
		FItemDrop* FindDrop(const SNavigableContentView& View, const FDragDropEvent& Event, TFunctionRef<UE::Editor::DataStorage::RowHandle()> FindTargetLocation,
			bool bIsDrop);

		TOptional<FItemDrop> LastDrop;
		bool bShowsToolTip = false;

		/** The widget under the cursor at the last FindRowUnderDrag, with its viewer and the row found */
		TWeakPtr<SWidget> LastHoveredWidget;
		UE::Editor::DataStorage::RowHandle LastViewerWidgetRow = UE::Editor::DataStorage::InvalidRowHandle;
		UE::Editor::DataStorage::RowHandle LastRowUnderDrag = UE::Editor::DataStorage::InvalidRowHandle;
	};
}
