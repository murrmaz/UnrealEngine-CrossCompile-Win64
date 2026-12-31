// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ContentSourceItemEdits.h"

#include "Algo/AnyOf.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "ContentSourceSync.h"
#include "ContentSources/ContentSourceAddNewMenuContext.h"
#include "ContentSources/IContentSource.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/Notifications/NotificationManager.h"
#include "HAL/PlatformApplicationMisc.h"
#include "Internationalization/LocKeyFuncs.h"
#include "Misc/Optional.h"
#include "SNavigableContentView.h"
#include "Styling/AppStyle.h"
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
		 * Shows a notification of a copy of NumItems items into TargetLocation.
		 * NumItems counts each item given to the edit, even when the edit copies only some of them
		 */
		static void NotifyItemsCopied(const SNavigableContentView& View, int32 NumItems, UE::Editor::DataStorage::RowHandle TargetLocation)
		{
			FNotificationInfo Info(FText::Format(LOCTEXT("ItemsCopied", "{0} {0}|plural(one=item,other=items) copied to '.../{1}'"), NumItems,
				FText::FromString(View.GetItemName(TargetLocation))));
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
				ItemEdits::NotifyItemsCopied(*PinnedView, NumItems, TargetLocation);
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
}

#undef LOCTEXT_NAMESPACE
