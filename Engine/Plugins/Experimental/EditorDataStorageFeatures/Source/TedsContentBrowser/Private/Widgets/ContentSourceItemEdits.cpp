// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceItemEdits.h"

#include "Algo/AllOf.h"
#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "ContentSourceFavorites.h"
#include "ContentSourceSync.h"
#include "ContentSources/ContentSourceAddNewMenuContext.h"
#include "ContentSources/IContentSource.h"
#include "DragAndDrop/DecoratedDragDropOp.h"
#include "DragAndDrop/TedsDragDropOp.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Elements/Columns/TypedElementSlateWidgetColumns.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "HAL/PlatformTime.h"
#include "Input/DragAndDrop.h"
#include "Input/Events.h"
#include "Internationalization/LocKeyFuncs.h"
#include "Layout/WidgetPath.h"
#include "Misc/Optional.h"
#include "Palettes/ContentSourcePalettes.h"
#include "SNavigableContentView.h"
#include "Styling/AppStyle.h"
#include "TedsTableViewerUtils.h"
#include "TedsTableViewerWidgetColumns.h"
#include "Textures/SlateIcon.h"
#include "Widgets/Notifications/SNotificationList.h"

#define LOCTEXT_NAMESPACE "ContentSourceItemEdits"

namespace TedsContentBrowser::Private
{
	namespace ItemEdits
	{
		/** The answers of the content source for the rows of the commands, until the rows or the edit revision of the view change */
		struct FEditChecks
		{
			TArray<UE::Editor::DataStorage::RowHandle> Rows;
			uint32 ItemEditRevision = 0;
			TOptional<bool> CanRename;
			TOptional<bool> CanDuplicate;
			TOptional<bool> CanDelete;

			void Update(TArray<UE::Editor::DataStorage::RowHandle> NewRows, uint32 NewItemEditRevision)
			{
				if (NewRows != Rows || NewItemEditRevision != ItemEditRevision)
				{
					Rows = MoveTemp(NewRows);
					ItemEditRevision = NewItemEditRevision;
					CanRename.Reset();
					CanDuplicate.Reset();
					CanDelete.Reset();
				}
			}
		};

		static FString FindDuplicateName(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row, const TSet<FString>& NamesInUse)
		{
			const FString Name = View.GetItemName(Row);
			int32 DigitsStart = Name.Len();
			while (DigitsStart > 0 && FChar::IsDigit(Name[DigitsStart - 1]))
			{
				--DigitsStart;
			}
			// A copy of Rock2 is Rock3, a copy of Rock05 is Rock06, and a copy of 123 is 123_2, as in UAssetToolsImpl::CreateUniqueAssetName.
			// A number too long for an int64 counts as no number
			constexpr int32 MaxDigits = 18;
			const bool bHasNumber = DigitsStart > 0 && Name.Len() - DigitsStart <= MaxDigits;
			const FString Base = bHasNumber ? Name.Left(DigitsStart) : (DigitsStart == 0 ? Name + TEXT("_") : Name);
			const FString Digits = bHasNumber ? Name.RightChop(DigitsStart) : FString();
			int64 Number = (bHasNumber && !Digits.IsEmpty()) ? FCString::Atoi64(*Digits) : (DigitsStart == 0 ? 1 : 0);
			constexpr int32 MaxNames = 100;
			for (int32 Index = 0; Index < MaxNames; ++Index)
			{
				++Number;
				FString Suffix = LexToString(Number);
				while (Suffix.Len() < Digits.Len())
				{
					Suffix.InsertAt(0, TEXT('0'));
				}
				FString Candidate = Base + Suffix;
				if (!NamesInUse.Contains(Candidate) && View.GetContentSource()->CanDuplicateItem(Row, &Candidate))
				{
					return Candidate;
				}
			}
			return FString();
		}

		static void NotifyEditError(const FText& Reason)
		{
			FNotificationInfo Info(Reason);
			Info.ExpireDuration = 5.0f;
			FSlateNotificationManager::Get().AddNotification(Info);
		}

		/** Shows each distinct reason of Reasons in a notification, as NotifyEditError */
		static void NotifyEditErrors(TConstArrayView<FText> Reasons)
		{
			TSet<FString> ShownReasons;
			for (const FText& Reason : Reasons)
			{
				bool bIsShown = false;
				ShownReasons.Add(Reason.ToString(), &bIsShown);
				if (!bIsShown)
				{
					NotifyEditError(Reason);
				}
			}
		}

		/** The rows of an edit which the content source accepts, and the reasons of the other rows */
		struct FCheckedRows
		{
			TArray<UE::Editor::DataStorage::RowHandle> Accepted;
			TArray<FText> Reasons;
		};

		/** Returns the rows of Rows which CanEdit accepts, and the reason of each other row which has one */
		static FCheckedRows CheckEachRow(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
			TFunctionRef<bool(UE::Editor::DataStorage::RowHandle Row, FText* OutReason)> CanEdit)
		{
			FCheckedRows Checked;
			for (const UE::Editor::DataStorage::RowHandle Row : Rows)
			{
				FText Reason;
				if (CanEdit(Row, &Reason))
				{
					Checked.Accepted.Add(Row);
				}
				else if (!Reason.IsEmpty())
				{
					Checked.Reasons.Add(MoveTemp(Reason));
				}
			}
			return Checked;
		}

		/**
		 * Returns true if Source can move the item of Row into TargetLocation, or copy it there when bIsMove is false. Otherwise, returns false
		 * with the reason in OutReason
		 */
		static bool CanMoveOrCopyItem(const UE::Editor::ContentBrowser::IContentSource& Source, UE::Editor::DataStorage::RowHandle Row,
			UE::Editor::DataStorage::RowHandle TargetLocation, bool bIsMove, FText* OutReason)
		{
			return bIsMove ? Source.CanMoveItem(Row, TargetLocation, OutReason) : Source.CanCopyItem(Row, TargetLocation, OutReason);
		}

		/** Returns the rows of Rows which Source can move into TargetLocation, or copy there when bIsMove is false, and the reasons of the others */
		static FCheckedRows CheckMoveOrCopyRows(const UE::Editor::ContentBrowser::IContentSource& Source, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
			UE::Editor::DataStorage::RowHandle TargetLocation, bool bIsMove)
		{
			return CheckEachRow(Rows, [&Source, TargetLocation, bIsMove](UE::Editor::DataStorage::RowHandle Row, FText* OutReason)
			{
				return CanMoveOrCopyItem(Source, Row, TargetLocation, bIsMove, OutReason);
			});
		}

		/**
		 * Returns true if the content source of View can move one of Rows into TargetLocation, or copy one there when bIsMove is false.
		 * Otherwise, returns false with the first reason in OutReason
		 */
		static bool CanMoveOrCopyAnyRow(const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
			UE::Editor::DataStorage::RowHandle TargetLocation, bool bIsMove, FText& OutReason)
		{
			const UE::Editor::ContentBrowser::IContentSource& Source = *View.GetContentSource();
			OutReason = FText();
			// The entries of the menu need one row only, and each entry checks every row again when it runs
			for (const UE::Editor::DataStorage::RowHandle Row : Rows)
			{
				FText Reason;
				if (CanMoveOrCopyItem(Source, Row, TargetLocation, bIsMove, &Reason))
				{
					OutReason = FText();
					return true;
				}
				if (OutReason.IsEmpty())
				{
					OutReason = MoveTemp(Reason);
				}
			}
			return false;
		}

		/**
		 * Calls OnSourceChanged once when the edit of Result has changed the data of its items, and OnEnded when the edit ends. Notifies the user
		 * of the reason of each failure. OnSourceChanged and OnEnded can be empty
		 */
		static void FollowItemEdit(const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult>& Result, TFunction<void()> OnSourceChanged,
			TFunction<void(const UE::Editor::ContentBrowser::FItemEditResult& EndedResult)> OnEnded)
		{
			using UE::Editor::ContentBrowser::EItemEditStatus;
			using UE::Editor::ContentBrowser::FItemEditResult;

			const TSharedRef<bool> bIsSourceChanged = MakeShared<bool>(false);
			auto HandleStatus = [bIsSourceChanged, OnSourceChanged = MoveTemp(OnSourceChanged), OnEnded = MoveTemp(OnEnded)](const FItemEditResult& EditResult)
			{
				const EItemEditStatus Status = EditResult.GetStatus();
				if (EditResult.HasChangedSource() && !*bIsSourceChanged)
				{
					*bIsSourceChanged = true;
					if (OnSourceChanged)
					{
						OnSourceChanged();
					}
				}
				if ((Status == EItemEditStatus::RowChangeFailed || Status == EItemEditStatus::Failed) && !EditResult.GetError().IsEmpty())
				{
					NotifyEditError(EditResult.GetError());
				}
				if (EditResult.HasEnded() && OnEnded)
				{
					OnEnded(EditResult);
				}
			};
			// The content source can set the status before the function which runs the edit returns, so HandleStatus reads the current status first
			HandleStatus(*Result);
			if (!Result->HasEnded())
			{
				Result->OnStatusChanged().AddLambda(MoveTemp(HandleStatus));
			}
		}

		/**
		 * Selects in View the rows of the edit of Result once the edit has ended. Selects no row when the edit had the status RowChangeFailed, or
		 * when View no longer shows the locations or the collection which it showed at the start of the edit
		 */
		static void SelectRowsWhenEnded(SNavigableContentView& View, const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult>& Result)
		{
			const TWeakPtr<SNavigableContentView> WeakView = StaticCastSharedRef<SNavigableContentView>(View.AsShared());
			// After RowChangeFailed, Done can come much later while the user works elsewhere, so the view selects no row of that edit
			const TSharedRef<bool> bHasRowChangeFailed = MakeShared<bool>(Result->GetStatus() == UE::Editor::ContentBrowser::EItemEditStatus::RowChangeFailed);
			Result->OnStatusChanged().AddLambda([bHasRowChangeFailed](const UE::Editor::ContentBrowser::FItemEditResult& ChangedResult)
			{
				*bHasRowChangeFailed |= ChangedResult.GetStatus() == UE::Editor::ContentBrowser::EItemEditStatus::RowChangeFailed;
			});
			FollowItemEdit(Result, /*OnSourceChanged=*/ nullptr, [WeakView, bHasRowChangeFailed, StartLocations = View.GetCurrentFolders(),
				StartCollection = View.GetActiveCollection()](const UE::Editor::ContentBrowser::FItemEditResult& EndedResult)
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				// The user can open another location or collection while the edit runs, and the view then stays where the user went. Each
				// collection has no current location
				const bool bHasViewMoved = PinnedView && (PinnedView->GetCurrentFolders() != StartLocations || PinnedView->GetActiveCollection() != StartCollection);
				if (!PinnedView || *bHasRowChangeFailed || bHasViewMoved)
				{
					return;
				}
				const TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows = EndedResult.GetRows();
				// ShowSyncedRows opens a single location, so a location listed in a current location is selected in place instead
				if (Rows.Num() == 1 && PinnedView->GetHierarchy().IsSet() && PinnedView->IsNavigableRow(Rows[0])
					&& StartLocations.Contains(PinnedView->GetParentRow(Rows[0])))
				{
					PinnedView->ClearSelection();
					PinnedView->SelectRowsOnNextTick({ Rows[0] });
					return;
				}
				ShowSyncedRows(*PinnedView, Rows);
			});
		}

		/**
		 * Shows a notification of a move of NumItems items into TargetLocation, or of a copy when bIsMove is false.
		 * NumItems counts each item given to the edit, as the drop of the old Content Browser does, even when the edit moves or copies only
		 * some of them
		 */
		static void NotifyItemsMovedOrCopied(const SNavigableContentView& View, bool bIsMove, int32 NumItems, UE::Editor::DataStorage::RowHandle TargetLocation)
		{
			const FText Format = bIsMove
				? LOCTEXT("ItemsMoved", "{0} {0}|plural(one=item,other=items) moved to '.../{1}'")
				: LOCTEXT("ItemsCopied", "{0} {0}|plural(one=item,other=items) copied to '.../{1}'");
			FNotificationInfo Info(FText::Format(Format, NumItems, View.GetCrumbLabel(TargetLocation)));
			Info.ExpireDuration = 3.0f;
			FSlateNotificationManager::Get().AddNotification(Info);
		}

		/** Returns false with the reason in OutError when Name is empty or Row is gone */
		static bool VerifyNameAndRow(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row, const FString& Name, FText& OutError)
		{
			if (Name.IsEmpty())
			{
				OutError = LOCTEXT("EmptyName", "Type a name.");
				return false;
			}
			// An inline rename stays open over frames, and a refresh of the content source can remove its item meanwhile
			if (!View.GetStorage().IsRowAvailable(Row))
			{
				OutError = LOCTEXT("ItemGone", "The item changed while its name was edited. Press Escape, then try again.");
				return false;
			}
			return true;
		}

		/** Returns the innermost widget under the cursor of Event, else null */
		static TSharedPtr<SWidget> FindHoveredWidget(const FDragDropEvent& Event)
		{
			const FWidgetPath* EventPath = Event.GetEventPath();
			return EventPath && EventPath->Widgets.Num() > 0 ? EventPath->Widgets.Last().Widget.ToSharedPtr() : nullptr;
		}

		/** The rows of a drag of a content source, with the path key of each row when the drag carries them */
		struct FDraggedRows
		{
			TArray<UE::Editor::DataStorage::RowHandle> Rows;
			TArray<FString> PathKeys;
		};

		/** Returns the rows which Operation drags, with their path keys when Operation carries them, else no row */
		static FDraggedRows ReadDraggedRows(const SNavigableContentView& View, const FDragDropOperation& Operation)
		{
			using namespace UE::Editor::DataStorage;

			FDraggedRows Dragged;
			// A palette drags the rows of its base content source, so a view of that content source takes them
			auto ReadSourceRows = [&View, &Dragged](FName BaseSource, const FContentSourceDraggedRows& DraggedRows)
			{
				if (BaseSource == View.GetFavoritesSourceName())
				{
					Dragged.Rows = DraggedRows.Rows;
					Dragged.PathKeys = DraggedRows.PathKeys;
				}
			};
			if (Operation.IsOfType<FContentSourceAssetDragDropOp>())
			{
				const FContentSourceAssetDragDropOp& SourceOperation = static_cast<const FContentSourceAssetDragDropOp&>(Operation);
				ReadSourceRows(SourceOperation.GetBaseSource(), SourceOperation.GetDraggedRows());
			}
			else if (Operation.IsOfType<FContentSourceRowDragDropOp>())
			{
				const FContentSourceRowDragDropOp& SourceOperation = static_cast<const FContentSourceRowDragDropOp&>(Operation);
				ReadSourceRows(SourceOperation.GetBaseSource(), SourceOperation.GetDraggedRows());
			}
			else if (Operation.IsOfType<Widgets::FTedsDragDropOp>())
			{
				// The navigation tree drags a favorite as its favorite row, which FTypedElementRowReferenceColumn links to the location row. A
				// selection of a favorite and of its location drags that location once
				const ICoreProvider& Storage = View.GetStorage();
				TSet<RowHandle> AddedRows;
				for (const RowHandle Row : static_cast<const Widgets::FTedsDragDropOp&>(Operation).GetRows())
				{
					const FTypedElementRowReferenceColumn* Reference = Storage.HasColumns<FContentSourceFavoriteColumn>(Row)
						? Storage.GetColumn<FTypedElementRowReferenceColumn>(Row) : nullptr;
					const RowHandle DraggedRow = Reference ? Reference->Row : Row;
					bool bIsAdded = false;
					AddedRows.Add(DraggedRow, &bIsAdded);
					if (!bIsAdded)
					{
						Dragged.Rows.Add(DraggedRow);
					}
				}
			}
			return Dragged;
		}

		/** The path keys of the rows of the last drag which entered a view and carries no path key */
		struct FKnownDragPathKeys
		{
			TWeakPtr<FDragDropOperation> Operation;
			/** The base content source of the view which listed the rows, else NAME_None */
			FName SourceName;
			TArray<FString> PathKeys;
			/** The base content sources of the views which list not all the rows, so their next entries read no row */
			TArray<FName> RefusedSourceNames;
		};

		/** Returns the path keys of RecordDragPathKeys. The views of all content sources share them, as a drag can go from one view to another */
		static FKnownDragPathKeys& GetKnownDragPathKeys()
		{
			static FKnownDragPathKeys KnownDragPathKeys;
			return KnownDragPathKeys;
		}

		/** Returns the path keys of Dragged, else the path keys which RecordDragPathKeys recorded for Operation in a view of the content source of View */
		static TConstArrayView<FString> FindDragPathKeys(const SNavigableContentView& View, const FDragDropOperation& Operation, const FDraggedRows& Dragged)
		{
			if (!Dragged.PathKeys.IsEmpty())
			{
				return Dragged.PathKeys;
			}
			const FKnownDragPathKeys& Known = GetKnownDragPathKeys();
			const bool bIsKnown = Known.Operation.HasSameObject(&Operation) && !Known.SourceName.IsNone() && Known.SourceName == View.GetFavoritesSourceName();
			return bIsKnown ? TConstArrayView<FString>(Known.PathKeys) : TConstArrayView<FString>();
		}

		/**
		 * Returns the rows of Dragged if each is listed in a location of View, else no row. A refresh of the content source can replace the
		 * dragged rows during the drag, and PathKeys, the path key of each row of Dragged, find the rows again
		 */
		static TArray<UE::Editor::DataStorage::RowHandle> FindDraggedItemRows(const SNavigableContentView& View, const FDraggedRows& Dragged,
			TConstArrayView<FString> PathKeys)
		{
			using namespace UE::Editor::DataStorage;

			TArray<RowHandle> Rows = Dragged.Rows;
			// ResolveRows also refuses a row which a rename or a move gave another path key, as the menu of the drop does. It also refuses an extra
			// item given by the content source before the OnItemsChanged of its refresh, as View knows no path key of that item until then. That
			// OnItemsChanged makes FItemDropTarget check the drag again
			if (PathKeys.Num() == Rows.Num())
			{
				Rows = View.ResolveRows(Rows, PathKeys);
			}
			// A TEDS list or tree drags its rows with FTedsDragDropOp, and the rows of another viewer, such as the actors of the outliner, are in no
			// location of the view. IsListedInFolder walks up through the extra items of the view, so a hidden location above an extra item hides
			// it too. A row which ResolveRows found in place of a gone row passed its own listed check, which reads the new extra items before
			// GetExtraItemLocations holds them
			const TSet<RowHandle> DraggedRows(Dragged.Rows);
			const bool bAreItemRows = !Rows.IsEmpty() && Algo::AllOf(Rows, [&View, &DraggedRows](RowHandle Row)
			{
				return View.GetStorage().IsRowAvailable(Row) && (!DraggedRows.Contains(Row) || View.IsListedInFolder(Row));
			});
			if (!bAreItemRows)
			{
				Rows.Reset();
			}
			return Rows;
		}
	}

	bool VerifyRenameName(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row, const FString& Name, FText& OutError)
	{
		// The current name of the item is valid, and RenameItem renames nothing for it
		return ItemEdits::VerifyNameAndRow(View, Row, Name, OutError)
			&& (Name.Equals(View.GetItemName(Row), ESearchCase::CaseSensitive) || View.GetContentSource()->CanRenameItem(Row, &Name, &OutError));
	}

	void RenameItem(SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row, const FString& Name)
	{
		if (!Name.Equals(View.GetItemName(Row), ESearchCase::CaseSensitive))
		{
			ItemEdits::SelectRowsWhenEnded(View, View.GetContentSource()->RenameItem(Row, Name));
		}
	}

	FString MakeItemPathText(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row)
	{
		FString Path = View.GetItemPath(Row);
		// A location and an item can share a path, so the path of a location ends with a '/', as the path key of a location. The root is
		// "/" already
		if (!Path.IsEmpty() && View.IsNavigableRow(Row) && !Path.EndsWith(TEXT("/")))
		{
			Path.AppendChar(TEXT('/'));
		}
		return Path;
	}

	FString MakeItemPathsText(const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		TArray<FString> Paths;
		for (const UE::Editor::DataStorage::RowHandle Row : Rows)
		{
			FString Path = MakeItemPathText(View, Row);
			if (!Path.IsEmpty())
			{
				Paths.Add(MoveTemp(Path));
			}
		}
		return FString::Join(Paths, LINE_TERMINATOR);
	}

	void PasteItemPaths(const SNavigableContentView& View, const FString& Text)
	{
		using namespace UE::Editor::DataStorage;

		if (View.GetCurrentFolders().IsEmpty())
		{
			return;
		}
		TArray<FString> Lines;
		Text.ParseIntoArrayLines(Lines);
		// The item paths of Lines in their order, each once, and the number of lines of each, with its case. A location path ends with a
		// '/', and only items are pasted
		TArray<FString> Paths;
		TMap<FString, int32, FDefaultSetAllocator, FLocKeyMapFuncs<int32>> LineCounts;
		TArray<FText> Reasons;
		TArray<FString> LocationPaths;
		for (FString& Line : Lines)
		{
			if (Line.EndsWith(TEXT("/")))
			{
				LocationPaths.AddUnique(MoveTemp(Line));
				continue;
			}
			int32& LineCount = LineCounts.FindOrAdd(Line);
			if (LineCount == 0)
			{
				Paths.Add(MoveTemp(Line));
			}
			++LineCount;
		}
		// One notification for each kind of skip, which lists the paths, so a long text shows no flood of notifications
		if (!LocationPaths.IsEmpty())
		{
			Reasons.Add(FText::Format(LOCTEXT("PastedLocationError", "Paste copies items only, so it skips the copied {0}|plural(one=location,other=locations) {1}."),
				LocationPaths.Num(), FText::FromString(FString::Join(LocationPaths, TEXT(", ")))));
		}
		TArray<FString> MissingPaths;
		TArray<RowHandle> Rows;
		for (const FString& Path : Paths)
		{
			// FindListedItemsByPath also finds an item with another case, which is another item in a content source with case-sensitive names
			const TArray<RowHandle> PathRows = View.FindListedItemsByPath(Path).FilterByPredicate([&View, &Path](RowHandle Row)
			{
				return View.GetItemPath(Row).Equals(Path, ESearchCase::CaseSensitive);
			});
			// Each item of one path copies the same line, so the lines of a path stand for all its items, or for none when their number
			// differs. Known limitation: after a copy of two items of one path, the delete of one of them and the add of another item at that
			// path, the lines stand for the new item too
			if (PathRows.IsEmpty())
			{
				MissingPaths.Add(Path);
				continue;
			}
			const int32 LineCount = LineCounts.FindChecked(Path);
			if (PathRows.Num() != LineCount)
			{
				Reasons.Add(FText::Format(LOCTEXT("PastedPathCountError", "Cannot paste {0}: {1} {1}|plural(one=item has,other=items have) this path, and the copied text names it {2} {2}|plural(one=time,other=times)."),
					FText::FromString(Path), PathRows.Num(), LineCount));
				continue;
			}
			Rows.Append(PathRows);
		}
		if (!MissingPaths.IsEmpty())
		{
			Reasons.Add(FText::Format(LOCTEXT("PastedMissingPathError", "Cannot paste {1}: no item has {0}|plural(one=this path,other=these paths)."),
				MissingPaths.Num(), FText::FromString(FString::Join(MissingPaths, TEXT(", ")))));
		}
		ItemEdits::NotifyEditErrors(Reasons);
		if (Rows.IsEmpty())
		{
			return;
		}
		const RowHandle TargetLocation = View.GetCurrentFolders()[0];
		const UE::Editor::ContentBrowser::IContentSource& Source = *View.GetContentSource();
		const ItemEdits::FCheckedRows Checked = ItemEdits::CheckEachRow(Rows, [&Source, TargetLocation](RowHandle Row, FText* OutReason)
		{
			return Source.CanCopyItem(Row, TargetLocation, OutReason);
		});
		ItemEdits::NotifyEditErrors(Checked.Reasons);
		if (Checked.Accepted.IsEmpty())
		{
			return;
		}
		const TWeakPtr<const SNavigableContentView> WeakView = StaticCastSharedRef<const SNavigableContentView>(View.AsShared());
		ItemEdits::FollowItemEdit(Source.BulkCopyItems(Checked.Accepted, TargetLocation), [WeakView, NumItems = Checked.Accepted.Num(), TargetLocation]()
		{
			if (const TSharedPtr<const SNavigableContentView> PinnedView = WeakView.Pin())
			{
				ItemEdits::NotifyItemsMovedOrCopied(*PinnedView, /*bIsMove=*/ false, NumItems, TargetLocation);
			}
		}, /*OnEnded=*/ nullptr);
	}

	TSharedRef<FUICommandList> MakeItemEditCommands(const TSharedRef<SNavigableContentView>& View,
		TFunction<TArray<UE::Editor::DataStorage::RowHandle>()> GetRows, TFunction<void(UE::Editor::DataStorage::RowHandle)> BeginRename)
	{
		using ItemEdits::FEditChecks;

		const TSharedRef<FUICommandList> Commands = MakeShared<FUICommandList>();
		const TSharedRef<FEditChecks> Checks = MakeShared<FEditChecks>();
		const TWeakPtr<SNavigableContentView> WeakView = View;
		auto PinViewAndUpdateChecks = [WeakView, Checks, GetRows]() -> TSharedPtr<SNavigableContentView>
		{
			TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
			if (PinnedView)
			{
				Checks->Update(GetRows(), PinnedView->GetItemEditRevision());
			}
			return PinnedView;
		};

		Commands->MapAction(FGenericCommands::Get().Rename,
			FExecuteAction::CreateLambda([GetRows, BeginRename = MoveTemp(BeginRename)]()
			{
				const TArray<UE::Editor::DataStorage::RowHandle> Rows = GetRows();
				if (Rows.Num() == 1)
				{
					BeginRename(Rows[0]);
				}
			}),
			FCanExecuteAction::CreateLambda([PinViewAndUpdateChecks, Checks]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = PinViewAndUpdateChecks();
				if (PinnedView && !Checks->CanRename.IsSet())
				{
					Checks->CanRename = Checks->Rows.Num() == 1 && PinnedView->GetContentSource()->CanRenameItem(Checks->Rows[0], /*NewName=*/ nullptr);
				}
				return PinnedView && Checks->CanRename.GetValue();
			}));

		Commands->MapAction(FGenericCommands::Get().Duplicate,
			FExecuteAction::CreateLambda([WeakView, GetRows]()
			{
				if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin())
				{
					DuplicateItems(*PinnedView, GetRows());
				}
			}),
			FCanExecuteAction::CreateLambda([PinViewAndUpdateChecks, Checks]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = PinViewAndUpdateChecks();
				if (PinnedView && !Checks->CanDuplicate.IsSet())
				{
					const UE::Editor::ContentBrowser::IContentSource& Source = *PinnedView->GetContentSource();
					Checks->CanDuplicate = Algo::AnyOf(Checks->Rows, [&Source](UE::Editor::DataStorage::RowHandle Row)
					{
						return Source.CanDuplicateItem(Row, /*NewName=*/ nullptr);
					});
				}
				return PinnedView && Checks->CanDuplicate.GetValue();
			}));

		Commands->MapAction(FGenericCommands::Get().Delete,
			FExecuteAction::CreateLambda([WeakView, GetRows]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				if (!PinnedView)
				{
					return;
				}
				const UE::Editor::ContentBrowser::IContentSource& Source = *PinnedView->GetContentSource();
				const ItemEdits::FCheckedRows Checked = ItemEdits::CheckEachRow(GetRows(), [&Source](UE::Editor::DataStorage::RowHandle Row, FText* OutReason)
				{
					return Source.CanDeleteItem(Row, OutReason);
				});
				ItemEdits::NotifyEditErrors(Checked.Reasons);
				if (!Checked.Accepted.IsEmpty())
				{
					ItemEdits::FollowItemEdit(Source.BulkDeleteItems(Checked.Accepted), /*OnSourceChanged=*/ nullptr, /*OnEnded=*/ nullptr);
				}
			}),
			FCanExecuteAction::CreateLambda([PinViewAndUpdateChecks, Checks]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = PinViewAndUpdateChecks();
				if (PinnedView && !Checks->CanDelete.IsSet())
				{
					const UE::Editor::ContentBrowser::IContentSource& Source = *PinnedView->GetContentSource();
					Checks->CanDelete = Algo::AnyOf(Checks->Rows, [&Source](UE::Editor::DataStorage::RowHandle Row) { return Source.CanDeleteItem(Row); });
				}
				return PinnedView && Checks->CanDelete.GetValue();
			}));

		Commands->MapAction(FGenericCommands::Get().Copy,
			FExecuteAction::CreateLambda([WeakView, GetRows]()
			{
				if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin())
				{
					const FString PathsText = MakeItemPathsText(*PinnedView, GetRows());
					if (!PathsText.IsEmpty())
					{
						FPlatformApplicationMisc::ClipboardCopy(*PathsText);
					}
				}
			}),
			// A view with no hierarchy gives no path to its rows, so Ctrl+C goes on to the parent widgets. The check reads the first row only, as
			// such a view gives no path to any of its rows
			FCanExecuteAction::CreateLambda([WeakView, GetRows]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				const TArray<UE::Editor::DataStorage::RowHandle> Rows = GetRows();
				return PinnedView && !Rows.IsEmpty() && !PinnedView->GetItemPath(Rows[0]).IsEmpty();
			}));

		Commands->MapAction(FGenericCommands::Get().Paste,
			FExecuteAction::CreateLambda([WeakView]()
			{
				if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin())
				{
					FString ClipboardText;
					FPlatformApplicationMisc::ClipboardPaste(ClipboardText);
					PasteItemPaths(*PinnedView, ClipboardText);
				}
			}),
			FCanExecuteAction::CreateLambda([WeakView]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				return PinnedView && !PinnedView->GetCurrentFolders().IsEmpty();
			}));

		return Commands;
	}

	FString FindDuplicateName(const SNavigableContentView& View, UE::Editor::DataStorage::RowHandle Row)
	{
		return ItemEdits::FindDuplicateName(View, Row, TSet<FString>());
	}

	void DuplicateItems(SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		using namespace UE::Editor::DataStorage;

		const UE::Editor::ContentBrowser::IContentSource& Source = *View.GetContentSource();
		const ItemEdits::FCheckedRows Checked = ItemEdits::CheckEachRow(Rows, [&Source](RowHandle Row, FText* OutReason)
		{
			return Source.CanDuplicateItem(Row, /*NewName=*/ nullptr, OutReason);
		});
		ItemEdits::NotifyEditErrors(Checked.Reasons);
		// A view of the picked items of a palette cannot list a copy, so the copy of one item also takes a free name at once
		if (Checked.Accepted.Num() == 1 && !View.ListsPalettePickedItems())
		{
			const RowHandle Row = Checked.Accepted[0];
			UE::Editor::ContentBrowser::FNewItemRequest Request;
			Request.DefaultName = FindDuplicateName(View, Row);
			// With no free name among the names tried, the inline rename starts with the name of the item and shows the reason of the content source
			if (Request.DefaultName.IsEmpty())
			{
				Request.DefaultName = View.GetItemName(Row);
			}
			// The copy goes in the location of its item, so the view opens that location for the inline rename. A view with no hierarchy has
			// no locations
			const RowHandle ParentRow = View.GetHierarchy().IsSet() ? View.GetParentRow(Row) : InvalidRowHandle;
			if (View.GetStorage().IsRowAvailable(ParentRow) && !View.GetCurrentFolders().Contains(ParentRow))
			{
				View.NavigateToFolders({ ParentRow });
			}
			Request.Icon = FSlateIcon(FAppStyle::GetAppStyleSetName(),
				View.IsNavigableRow(Row) ? "ContentBrowser.ListViewFolderIcon" : "ContentBrowser.ColumnViewAssetIcon");
			const TWeakPtr<SNavigableContentView> WeakView = StaticCastSharedRef<SNavigableContentView>(View.AsShared());
			Request.VerifyName = [WeakView, Row](const FString& Name, FText& OutError)
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				return PinnedView && ItemEdits::VerifyNameAndRow(*PinnedView, Row, Name, OutError)
					&& PinnedView->GetContentSource()->CanDuplicateItem(Row, &Name, &OutError);
			};
			Request.Create = [WeakView, Row](const FString& Name)
			{
				if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin())
				{
					ItemEdits::SelectRowsWhenEnded(*PinnedView, PinnedView->GetContentSource()->DuplicateItem(Row, Name));
				}
			};
			View.BeginNewItem(MoveTemp(Request));
			return;
		}

		// The content source lists a new copy only later. Therefore NamesInUseByLocation holds the names of the copies picked here, and
		// FindDuplicateName skips them. A view with no hierarchy keeps all the names under InvalidRowHandle
		TMap<RowHandle, TSet<FString>> NamesInUseByLocation;
		TArray<FString> NamesWithNoCopy;
		TArray<RowHandle> RowsToCopy;
		TArray<FString> NewNames;
		for (const RowHandle Row : Checked.Accepted)
		{
			TSet<FString>& NamesInUse = NamesInUseByLocation.FindOrAdd(View.GetHierarchy().IsSet() ? View.GetParentRow(Row) : InvalidRowHandle);
			FString Name = ItemEdits::FindDuplicateName(View, Row, NamesInUse);
			if (Name.IsEmpty())
			{
				NamesWithNoCopy.Add(FString::Printf(TEXT("'%s'"), *View.GetItemName(Row)));
			}
			else
			{
				RowsToCopy.Add(Row);
				NamesInUse.Add(Name);
				NewNames.Add(MoveTemp(Name));
			}
		}
		if (!RowsToCopy.IsEmpty())
		{
			const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> Result = View.GetContentSource()->BulkDuplicateItems(RowsToCopy, NewNames);
			// A copy is no picked item, so a view of the picked items of a palette cannot select the copy
			if (View.ListsPalettePickedItems())
			{
				ItemEdits::FollowItemEdit(Result, /*OnSourceChanged=*/ nullptr, /*OnEnded=*/ nullptr);
			}
			else
			{
				ItemEdits::SelectRowsWhenEnded(View, Result);
			}
		}
		if (!NamesWithNoCopy.IsEmpty())
		{
			ItemEdits::NotifyEditError(FText::Format(LOCTEXT("NoDuplicateName", "No copy of {0}: each name tried for the copy is taken."),
				FText::FromString(FString::Join(NamesWithNoCopy, TEXT(", ")))));
		}
	}

	bool AddMoveCopyEntries(FMenuBuilder& MenuBuilder, const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
		UE::Editor::DataStorage::RowHandle TargetLocation, TConstArrayView<FString> PathKeys)
	{
		TArray<UE::Editor::DataStorage::RowHandle> MenuRows(Rows);
		const TArray<FString> MenuPathKeys = PathKeys.Num() == MenuRows.Num() ? TArray<FString>(PathKeys) : View.GetPathKeysToResolve(MenuRows);
		const TArray<UE::Editor::DataStorage::RowHandle> CurrentRows = View.ResolveRows(MenuRows, MenuPathKeys);
		FText MoveReason;
		FText CopyReason;
		const bool bCanMove = ItemEdits::CanMoveOrCopyAnyRow(View, CurrentRows, TargetLocation, /*bIsMove=*/ true, MoveReason);
		const bool bCanCopy = ItemEdits::CanMoveOrCopyAnyRow(View, CurrentRows, TargetLocation, /*bIsMove=*/ false, CopyReason);
		if (!bCanMove && !bCanCopy)
		{
			return false;
		}
		// The tooltip of a disabled entry gives the reason of the content source, else a fixed text, as a content source can refuse with no reason
		if (MoveReason.IsEmpty())
		{
			MoveReason = LOCTEXT("DragDropMoveRefused", "The dragged items cannot move to this location.");
		}
		if (CopyReason.IsEmpty())
		{
			CopyReason = LOCTEXT("DragDropCopyRefused", "The dragged items cannot be copied to this location.");
		}
		MenuBuilder.BeginSection("MoveCopy", FText::Format(LOCTEXT("MoveCopyMenuHeading_Fmt", "Move/Copy to {0}"), View.GetCrumbLabel(TargetLocation)));
		const TWeakPtr<const SNavigableContentView> WeakView = StaticCastSharedRef<const SNavigableContentView>(View.AsShared());
		// A refresh of the content source can replace the rows while the menu is open, so each entry finds the rows again with ResolveRows, as
		// the right-click menu does. The target resolves alone, as ResolveRows gives each row once and the target can be a dragged row too
		const FString TargetPathKey = View.GetPathKeysToResolve({ TargetLocation })[0];
		auto AddEntry = [&MenuBuilder, &WeakView, &MenuRows, &MenuPathKeys, TargetLocation, &TargetPathKey](FName Name, const FText& Label, const FText& ToolTip,
			bool bIsMove, bool bCanRun, const FText& Reason)
		{
			MenuBuilder.AddMenuEntry(Label, bCanRun ? ToolTip : Reason, FSlateIcon(), FUIAction(
				FExecuteAction::CreateLambda([WeakView, bIsMove, MenuRows, MenuPathKeys, TargetLocation, TargetPathKey]()
				{
					const TSharedPtr<const SNavigableContentView> PinnedView = WeakView.Pin();
					if (!PinnedView)
					{
						return;
					}
					const TArray<UE::Editor::DataStorage::RowHandle> Rows = PinnedView->ResolveRows(MenuRows, MenuPathKeys);
					const TArray<UE::Editor::DataStorage::RowHandle> Targets = PinnedView->ResolveRows({ TargetLocation }, { TargetPathKey });
					// The items can change while the menu is open, so the entry checks each item again
					const UE::Editor::ContentBrowser::IContentSource& RunSource = *PinnedView->GetContentSource();
					const ItemEdits::FCheckedRows Checked = Targets.Num() == 1
						? ItemEdits::CheckMoveOrCopyRows(RunSource, Rows, Targets[0], bIsMove) : ItemEdits::FCheckedRows();
					ItemEdits::NotifyEditErrors(Checked.Reasons);
					if (Checked.Accepted.IsEmpty())
					{
						// ResolveRows returns no row when a dragged item or the target is gone, so the check gives no reason and the
						// notification shows a fixed text
						if (Checked.Reasons.IsEmpty())
						{
							ItemEdits::NotifyEditError(LOCTEXT("DropChanged", "The dragged items or the target changed while the menu was open."));
						}
						return;
					}
					const UE::Editor::DataStorage::RowHandle RunTarget = Targets[0];
					const TSharedRef<UE::Editor::ContentBrowser::FItemEditResult> Result = bIsMove
						? RunSource.BulkMoveItems(Checked.Accepted, RunTarget) : RunSource.BulkCopyItems(Checked.Accepted, RunTarget);
					ItemEdits::FollowItemEdit(Result, [WeakView, bIsMove, NumItems = Checked.Accepted.Num(), RunTarget]()
					{
						if (const TSharedPtr<const SNavigableContentView> ChangedView = WeakView.Pin())
						{
							ItemEdits::NotifyItemsMovedOrCopied(*ChangedView, bIsMove, NumItems, RunTarget);
						}
					}, /*OnEnded=*/ nullptr);
				}),
				FCanExecuteAction::CreateLambda([bCanRun]() { return bCanRun; })), Name);
		};
		AddEntry("MoveHere", LOCTEXT("DragDropMove", "Move Here"),
			LOCTEXT("DragDropMoveTooltip", "Move the dragged items to this location."),
			/*bIsMove=*/ true, bCanMove, MoveReason);
		AddEntry("CopyHere", LOCTEXT("DragDropCopy", "Copy Here"),
			LOCTEXT("DragDropCopyTooltip", "Copy the dragged items to this location."),
			/*bIsMove=*/ false, bCanCopy, CopyReason);
		MenuBuilder.EndSection();
		return true;
	}

	UE::Editor::DataStorage::RowHandle FItemDropTarget::FindRowUnderDrag(const UE::Editor::DataStorage::ICoreProvider& Storage,
		UE::Editor::DataStorage::RowHandle ViewerWidgetRow, const FDragDropEvent& Event)
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SWidget> HoveredWidget = ItemEdits::FindHoveredWidget(Event);
		// A row of a list or a tree sets the drop target of its viewer as the drag enters it
		if (const FTableViewerDropInfoColumn* DropInfo = Storage.GetColumn<FTableViewerDropInfoColumn>(ViewerWidgetRow))
		{
			LastHoveredWidget = HoveredWidget;
			LastViewerWidgetRow = ViewerWidgetRow;
			LastRowUnderDrag = DropInfo->DropTarget;
			return DropInfo->DropTarget;
		}
		if (!HoveredWidget)
		{
			return InvalidRowHandle;
		}
		// The table viewer removes its drop target in its own OnDrop, before the OnDrop of the widgets around it, so a drop reads the row of
		// the last drag over the same widget. The same widget shows the same row, as a list or a tile view gives no row widget to another item
		// (SListView::GenerateWidgetForItem)
		if (LastHoveredWidget.Pin() == HoveredWidget && LastViewerWidgetRow == ViewerWidgetRow)
		{
			return LastRowUnderDrag;
		}
		// A tile sets no drop target, so FindRowUnderDrag searches the widgets of the tiles, once for each widget which the cursor enters
		const FWidgetPath* EventPath = Event.GetEventPath();
		TSet<const SWidget*> WidgetsUnderDrag;
		for (int32 Index = 0; Index < EventPath->Widgets.Num(); ++Index)
		{
			WidgetsUnderDrag.Add(&EventPath->Widgets[Index].Widget.Get());
		}
		auto IsUnderDrag = [&WidgetsUnderDrag](const ICoreProvider& Context, RowHandle WidgetRow)
		{
			const FTypedElementSlateWidgetReferenceColumn* WidgetColumn = Context.GetColumn<FTypedElementSlateWidgetReferenceColumn>(WidgetRow);
			const TSharedPtr<SWidget> Widget = WidgetColumn ? WidgetColumn->Widget.Pin() : nullptr;
			return Widget && WidgetsUnderDrag.Contains(Widget.Get());
		};
		const FHierarchyHandle WidgetHierarchy = Storage.FindHierarchyByName(TableViewerUtils::GetWidgetHierarchyName());
		RowHandle Found = InvalidRowHandle;
		Storage.IterateChildren(WidgetHierarchy, ViewerWidgetRow, [&IsUnderDrag, &Found](const ICoreProvider& Context, RowHandle TileWidgetRow)
		{
			if (!IsUnderDrag(Context, TileWidgetRow))
			{
				return true;
			}
			const FTypedElementRowReferenceColumn* Reference = Context.GetColumn<FTypedElementRowReferenceColumn>(TileWidgetRow);
			Found = Reference ? Reference->Row : InvalidRowHandle;
			return false;
		});
		LastHoveredWidget = HoveredWidget;
		LastViewerWidgetRow = ViewerWidgetRow;
		LastRowUnderDrag = Found;
		return Found;
	}

	namespace ItemEdits
	{
		/** The text and the icon of the decorator of a drag over a location */
		struct FDropToolTip
		{
			FText Text;
			const FSlateBrush* Icon = nullptr;
		};

		/**
		 * Returns the decorator of a drag of DraggedRows over TargetLocation, with the texts of the old Content Browser
		 * (DragDropHandler.cpp ValidateGenericDragEvent): what a drop does with the items of Moves and Copies, else why no item can go there.
		 * Returns an empty text when no item can go there and the content source gives no reason, as a content source with no move and no
		 * copy, so the drag keeps its own decorator, such as for a drop in a viewport
		 */
		static FDropToolTip MakeDropToolTip(const SNavigableContentView& View, TConstArrayView<UE::Editor::DataStorage::RowHandle> DraggedRows,
			UE::Editor::DataStorage::RowHandle TargetLocation, const FCheckedRows& Moves, const FCheckedRows& Copies)
		{
			const bool bCanMove = !Moves.Accepted.IsEmpty();
			const bool bCanCopy = !Copies.Accepted.IsEmpty();
			if (!bCanMove && !bCanCopy)
			{
				FText Reason;
				if (DraggedRows.Num() == 1 && DraggedRows[0] == TargetLocation)
				{
					Reason = LOCTEXT("OnDragLocationOverItself", "Cannot move or copy a location onto itself");
				}
				else if (!Moves.Reasons.IsEmpty() || !Copies.Reasons.IsEmpty())
				{
					Reason = !Moves.Reasons.IsEmpty() ? Moves.Reasons[0] : Copies.Reasons[0];
				}
				else
				{
					return {};
				}
				return { .Text = MoveTemp(Reason), .Icon = FAppStyle::GetBrush("Graph.ConnectorFeedback.Error") };
			}
			auto MakeMoveOrCopyText = [&View](const FText& Verb, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
			{
				const FText FirstItemName = FText::FromString(View.GetItemName(Rows[0]));
				return Rows.Num() > 1
					? FText::Format(LOCTEXT("OnDragItemsOverLocation_MultipleItems", "{0} '{1}' and {2} {2}|plural(one=other,other=others)"), Verb, FirstItemName, Rows.Num() - 1)
					: FText::Format(LOCTEXT("OnDragItemsOverLocation_SingularItems", "{0} '{1}'"), Verb, FirstItemName);
			};
			const FText MoveVerb = LOCTEXT("DragAndDropMove", "Move");
			const FText CopyVerb = LOCTEXT("DragAndDropCopy", "Copy");
			FText MoveOrCopyText;
			if (bCanMove && bCanCopy && Moves.Accepted != Copies.Accepted)
			{
				// Move Here and Copy Here take different items, so the text names the items of each, where the old Content Browser names the
				// items of both as one
				MoveOrCopyText = FText::Format(LOCTEXT("OnDragItemsOverLocation_MoveAndCopy", "{0}\n{1}"),
					MakeMoveOrCopyText(MoveVerb, Moves.Accepted), MakeMoveOrCopyText(CopyVerb, Copies.Accepted));
			}
			else if (bCanMove && bCanCopy)
			{
				MoveOrCopyText = MakeMoveOrCopyText(LOCTEXT("DragAndDropMoveOrCopy", "Move or copy"), Moves.Accepted);
			}
			else
			{
				MoveOrCopyText = bCanMove ? MakeMoveOrCopyText(MoveVerb, Moves.Accepted) : MakeMoveOrCopyText(CopyVerb, Copies.Accepted);
			}
			TSet<UE::Editor::DataStorage::RowHandle> MovedOrCopiedRows(Moves.Accepted);
			MovedOrCopiedRows.Append(Copies.Accepted);
			const int32 NumIgnoredRows = IntCastChecked<int32>(Algo::CountIf(DraggedRows, [&MovedOrCopiedRows](UE::Editor::DataStorage::RowHandle Row)
			{
				return !MovedOrCopiedRows.Contains(Row);
			}));
			if (NumIgnoredRows > 0)
			{
				return { .Text = FText::Format(LOCTEXT("OnDragItemsOverLocation_SomeInvalidItems", "{0}\n\n{1} {1}|plural(one=item,other=items) will be ignored as they cannot be moved or copied"),
					MoveOrCopyText, NumIgnoredRows), .Icon = FAppStyle::GetBrush("Graph.ConnectorFeedback.OKWarn") };
			}
			return { .Text = MoveTemp(MoveOrCopyText), .Icon = FAppStyle::GetBrush("Graph.ConnectorFeedback.OK") };
		}
	}

	void RecordDragPathKeys(const SNavigableContentView& View, const FDragDropEvent& Event)
	{
		const TSharedPtr<FDragDropOperation> Operation = Event.GetOperation();
		if (!Operation)
		{
			return;
		}
		ItemEdits::FKnownDragPathKeys& Known = ItemEdits::GetKnownDragPathKeys();
		if (!Known.Operation.HasSameObject(Operation.Get()))
		{
			Known = { .Operation = Operation };
		}
		// A drag can enter a view many times, and the rows of a large drag, such as the actors of the outliner, are read once for each content
		// source
		const FName SourceName = View.GetFavoritesSourceName();
		if (!Known.SourceName.IsNone() || Known.RefusedSourceNames.Contains(SourceName))
		{
			return;
		}
		const ItemEdits::FDraggedRows Dragged = ItemEdits::ReadDraggedRows(View, *Operation);
		// Only the view of the content source of the rows lists them, and gives their path keys
		const bool bListsRows = Dragged.PathKeys.IsEmpty() && !Dragged.Rows.IsEmpty() && Algo::AllOf(Dragged.Rows, [&View](UE::Editor::DataStorage::RowHandle Row)
		{
			return View.GetStorage().IsRowAvailable(Row) && View.IsListedInFolder(Row);
		});
		if (!bListsRows)
		{
			Known.RefusedSourceNames.Add(SourceName);
			return;
		}
		Known.SourceName = SourceName;
		Known.PathKeys = View.GetPathKeysToResolve(Dragged.Rows);
	}

	FReply FItemDropTarget::DragOver(const SNavigableContentView& View, const FDragDropEvent& Event, TFunctionRef<UE::Editor::DataStorage::RowHandle()> FindTargetLocation)
	{
		const TSharedPtr<FDecoratedDragDropOp> Operation = Event.GetOperationAs<FDecoratedDragDropOp>();
		const FItemDrop* ItemDrop = FindDrop(View, Event, FindTargetLocation, /*bIsDrop=*/ false);
		if (LastDrop)
		{
			LastDrop->HoveredWidget = ItemEdits::FindHoveredWidget(Event);
		}
		if (!Operation || !ItemDrop)
		{
			ResetToolTip(Event);
			return FReply::Unhandled();
		}
		// Another drop target, such as the sources tree inside the view, can set or reset the tooltip between two calls, so each call sets it
		Operation->SetToolTip(ItemDrop->ToolTip, ItemDrop->ToolTipIcon);
		bShowsToolTip = true;
		return FReply::Handled();
	}

	FReply FItemDropTarget::Drop(const TSharedRef<SWidget>& MenuParent, const SNavigableContentView& View, const FDragDropEvent& Event,
		TFunctionRef<UE::Editor::DataStorage::RowHandle()> FindTargetLocation)
	{
		const bool bHasLastDrop = LastDrop && LastDrop->Operation.HasSameObject(Event.GetOperation().Get());
		// A refresh can put another row under a cursor which does not move, and Slate sends the next DragOver only after it draws that row. The
		// same widget shows the same row, as a list or a tile view makes a new row widget for each new item and gives no row widget to another
		// item (SListView::GenerateWidgetForItem)
		if (bHasLastDrop && LastDrop->HoveredWidget.Pin() != ItemEdits::FindHoveredWidget(Event))
		{
			DragLeave(Event);
			return FReply::Unhandled();
		}
		// FindTargetLocation runs again, as the view can go to another location after the last DragOver, which changes the location of a drop
		// on the empty item list
		const FItemDrop* ItemDrop = FindDrop(View, Event, FindTargetLocation, /*bIsDrop=*/ true);
		if (!ItemDrop)
		{
			DragLeave(Event);
			return FReply::Unhandled();
		}
		// ClearPathKeys keeps the dragged items out of Recent, as a move or a copy inside the content source is not a use of the items
		if (const TSharedPtr<FContentSourceAssetDragDropOp> SourceOperation = Event.GetOperationAs<FContentSourceAssetDragDropOp>())
		{
			SourceOperation->ClearPathKeys();
		}
		// When neither a move nor a copy can run, Drop opens no menu, as the decorator of the drag already shows the reason
		FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
		// The menu finds the rows again from the rows and the path keys of the drag, as the path key of a row which the content source gave
		// before its OnItemsChanged is unknown to View
		const bool bHasOperationPathKeys = !ItemDrop->OperationPathKeys.IsEmpty();
		if (AddMoveCopyEntries(MenuBuilder, View, bHasOperationPathKeys ? ItemDrop->OperationRows : ItemDrop->DraggedRows, ItemDrop->TargetLocation,
			bHasOperationPathKeys ? ItemDrop->OperationPathKeys : TArray<FString>()))
		{
			FSlateApplication::Get().PushMenu(MenuParent, FWidgetPath(), MenuBuilder.MakeWidget(), FSlateApplication::Get().GetCursorPos(),
				FPopupTransitionEffect(FPopupTransitionEffect::ContextMenu));
		}
		ResetToolTip(Event);
		LastDrop.Reset();
		return FReply::Handled();
	}

	void FItemDropTarget::DragLeave(const FDragDropEvent& Event)
	{
		ResetToolTip(Event);
		LastDrop.Reset();
	}

	void FItemDropTarget::ResetToolTip(const FDragDropEvent& Event)
	{
		if (bShowsToolTip)
		{
			if (const TSharedPtr<FDecoratedDragDropOp> Operation = Event.GetOperationAs<FDecoratedDragDropOp>())
			{
				Operation->ResetToDefaultToolTip();
			}
			bShowsToolTip = false;
		}
	}

	FItemDropTarget::FItemDrop* FItemDropTarget::FindDrop(const SNavigableContentView& View, const FDragDropEvent& Event,
		TFunctionRef<UE::Editor::DataStorage::RowHandle()> FindTargetLocation, bool bIsDrop)
	{
		const TSharedPtr<FDragDropOperation> Operation = Event.GetOperation();
		if (!Operation)
		{
			return nullptr;
		}
		const uint32 ItemEditRevision = View.GetItemEditRevision();
		// A refresh can remove a row with no OnItemsChanged after it, which keeps the same ItemEditRevision, so the rows are checked too. A
		// search which found no row for a gone row with a path key runs again, as the new rows of the refresh can come later. A drop searches
		// at once, as the user waits on the drop and a later search cannot open the menu
		const double Seconds = FPlatformTime::Seconds();
		const bool bIsDropOutOfDate = !LastDrop || !LastDrop->Operation.HasSameObject(Operation.Get()) || LastDrop->ItemEditRevision != ItemEditRevision
			|| !Algo::AllOf(LastDrop->DraggedRows, [&View](UE::Editor::DataStorage::RowHandle Row) { return View.GetStorage().IsRowAvailable(Row); })
			|| (LastDrop->DraggedRows.IsEmpty() && LastDrop->bCanFindRowsAgain && (bIsDrop || Seconds >= LastDrop->SearchSeconds + 0.5));
		if (bIsDropOutOfDate)
		{
			const ItemEdits::FDraggedRows Dragged = ItemEdits::ReadDraggedRows(View, *Operation);
			const TConstArrayView<FString> PathKeys = ItemEdits::FindDragPathKeys(View, *Operation, Dragged);
			bool bHasGoneRowWithPathKey = false;
			if (PathKeys.Num() == Dragged.Rows.Num())
			{
				for (int32 Index = 0; Index < Dragged.Rows.Num(); ++Index)
				{
					bHasGoneRowWithPathKey |= !View.GetStorage().IsRowAvailable(Dragged.Rows[Index]) && !PathKeys[Index].IsEmpty();
				}
			}
			LastDrop = FItemDrop{ .Operation = Operation, .ItemEditRevision = ItemEditRevision, .DraggedRows = ItemEdits::FindDraggedItemRows(View, Dragged, PathKeys),
				.OperationRows = Dragged.Rows, .OperationPathKeys = PathKeys.Num() == Dragged.Rows.Num() ? TArray<FString>(PathKeys) : TArray<FString>(),
				.bCanFindRowsAgain = bHasGoneRowWithPathKey, .SearchSeconds = Seconds };
		}
		const UE::Editor::DataStorage::RowHandle TargetLocation = LastDrop->DraggedRows.IsEmpty() ? UE::Editor::DataStorage::InvalidRowHandle : FindTargetLocation();
		// The root can list items with no navigable columns on it, as FContentSourceRowTree lists the children of the root
		const bool bIsLocation = View.IsNavigableRow(TargetLocation) || (TargetLocation != UE::Editor::DataStorage::InvalidRowHandle && TargetLocation == View.GetRootLocation());
		if (!bIsLocation)
		{
			LastDrop->TargetLocation = UE::Editor::DataStorage::InvalidRowHandle;
			return nullptr;
		}
		if (LastDrop->TargetLocation != TargetLocation)
		{
			LastDrop->TargetLocation = TargetLocation;
			const ItemEdits::FCheckedRows Moves = ItemEdits::CheckMoveOrCopyRows(*View.GetContentSource(), LastDrop->DraggedRows, TargetLocation, /*bIsMove=*/ true);
			const ItemEdits::FCheckedRows Copies = ItemEdits::CheckMoveOrCopyRows(*View.GetContentSource(), LastDrop->DraggedRows, TargetLocation, /*bIsMove=*/ false);
			const ItemEdits::FDropToolTip ToolTip = ItemEdits::MakeDropToolTip(View, LastDrop->DraggedRows, TargetLocation, Moves, Copies);
			LastDrop->ToolTip = ToolTip.Text;
			LastDrop->ToolTipIcon = ToolTip.Icon;
		}
		return LastDrop->ToolTip.IsEmpty() ? nullptr : &LastDrop.GetValue();
	}
}

#undef LOCTEXT_NAMESPACE
