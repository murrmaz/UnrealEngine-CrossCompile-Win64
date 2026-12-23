// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SContentSourceNavigationBarPanel.h"

#include "Containers/Set.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "SContentSourceNavigationBar.h"
#include "SNavigableContentView.h"
#include "Styling/AppStyle.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"

namespace TedsContentBrowser::Private
{
	void SContentSourceNavigationBarPanel::Construct(const FArguments& InArgs, const TSharedRef<SNavigableContentView>& InView)
	{
		View = InView;
		InView->OnCurrentFoldersChanged.AddSP(this, &SContentSourceNavigationBarPanel::RebuildBreadcrumbs);
		InView->OnNavigationTreeChanged.AddSP(this, &SContentSourceNavigationBarPanel::RebuildBreadcrumbs);
		InView->OnActiveCollectionChanged.AddSP(this, &SContentSourceNavigationBarPanel::RebuildBreadcrumbs);
		// A content source can rename a folder of the current path in place, which changes no row of the navigation tree
		InView->OnItemsChanged.AddSPLambda(this, [this](TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
		{
			const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
			const bool bShowsChangedItem = PinnedView
				&& !PinnedView->GetCurrentFolders().IsEmpty()
				&& IsAnyRowChanged(ChangedItems, PinnedView->BuildPathFromRoot(PinnedView->GetCurrentFolders()[0]));
			if (bShowsChangedItem)
			{
				RebuildBreadcrumbs();
			}
		});
		InView->OnEditPathRequested.AddSP(this, &SContentSourceNavigationBarPanel::StartEditingPath);

		ChildSlot
		[
			SNew(SBox)
			// The height of the path box of the toolbar of SContentBrowser
			.HeightOverride(24.f)
			[
				// The navigation bar of SContentBrowser, with its paddings
				SAssignNew(NavigationBar, SContentSourceNavigationBar)
				.BreadcrumbButtonContentPadding(FMargin(2.f, 0.f, 2.f, -1.f))
				.OnPathClicked_Lambda([this](const FString& Path)
				{
					// The bar drops the crumbs after the one clicked, so a path which leads nowhere needs the crumbs again
					if (const TSharedPtr<SNavigableContentView> PinnedView = View.Pin())
					{
						PinnedView->BrowseToRow(PinnedView->FindItemByPath(Path));
					}
					RebuildBreadcrumbs();
				})
				.GetPathMenuContent(this, &SContentSourceNavigationBarPanel::MakeCrumbMenu)
				.GetComboOptions(this, &SContentSourceNavigationBarPanel::GetRecentPaths)
				.OnNavigateToPath_Lambda([this](const FString& Path, bool bIsTypedPath)
				{
					if (const TSharedPtr<SNavigableContentView> PinnedView = View.Pin())
					{
						// A typed path can have spaces around it. A path of the history or of the suggestions keeps the spaces of its names
						const bool bIsRowAtPath = PinnedView->FindItemByPath(Path) != UE::Editor::DataStorage::InvalidRowHandle;
						PinnedView->NavigateToPath(bIsTypedPath && !bIsRowAtPath ? Path.TrimStartAndEnd() : Path);
					}
				})
				.OnCompletePrefix(this, &SContentSourceNavigationBarPanel::GetPathSuggestions)
				.OnGetEditPathAsText_Lambda([](const FString& Path)
				{
					return FText::FromString(Path);
				})
			]
		];
		RebuildBreadcrumbs();
	}

	TArray<FNavigationBarComboOption> SContentSourceNavigationBarPanel::GetPathSuggestions(const FString& Text) const
	{
		using namespace UE::Editor::DataStorage;

		TArray<FNavigationBarComboOption> Suggestions;
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		int32 LastSlashIndex = INDEX_NONE;
		if (!PinnedView || !PinnedView->GetHierarchy().IsSet() || !Text.FindLastChar(TEXT('/'), LastSlashIndex))
		{
			return Suggestions;
		}
		const FString ParentPath = Text.Left(LastSlashIndex);
		const RowHandle RootLocation = PinnedView->GetRootLocation();
		const RowHandle ParentRow = ParentPath.IsEmpty() ? RootLocation : PinnedView->FindItemByPath(ParentPath);
		if (ParentRow != RootLocation && !PinnedView->IsNavigableRow(ParentRow))
		{
			return Suggestions;
		}
		TArray<FString> ChildPaths;
		for (const RowHandle Child : PinnedView->GetChildRows(ParentRow))
		{
			// The navigation tree hides a row with FHideRowFromUITag, as each table viewer does
			if (PinnedView->IsNavigableRow(Child) && !PinnedView->GetStorage().HasColumns<FHideRowFromUITag>(Child))
			{
				FString ChildPath = PinnedView->GetItemPath(Child);
				if (ChildPath.StartsWith(Text, ESearchCase::IgnoreCase))
				{
					ChildPaths.Add(MoveTemp(ChildPath));
				}
			}
		}
		ChildPaths.Sort();
		for (FString& ChildPath : ChildPaths)
		{
			Suggestions.Emplace(FText::FromString(ChildPath), MoveTemp(ChildPath));
		}
		return Suggestions;
	}

	TArray<FNavigationBarComboOption> SContentSourceNavigationBarPanel::GetRecentPaths() const
	{
		using namespace UE::Editor::DataStorage;

		TArray<FNavigationBarComboOption> RecentPaths;
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView)
		{
			return RecentPaths;
		}
		// As many as the recent paths of SContentBrowser
		constexpr int32 MaxRecentPaths = 20;
		for (const RowHandle Row : PinnedView->GetHistoryFolders())
		{
			const FString Path = PinnedView->GetStorage().IsRowAssigned(Row) ? PinnedView->GetItemPath(Row) : FString();
			if (Path.IsEmpty())
			{
				continue;
			}
			RecentPaths.Emplace(FText::FromString(Path), Path);
			if (RecentPaths.Num() == MaxRecentPaths)
			{
				break;
			}
		}
		return RecentPaths;
	}

	TSharedRef<SWidget> SContentSourceNavigationBarPanel::MakeCrumbMenu(const FString& Path) const
	{
		using namespace UE::Editor::DataStorage;

		FMenuBuilder MenuBuilder(/*bShouldCloseWindowAfterMenuSelection*/ true, nullptr);
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView)
		{
			return MenuBuilder.MakeWidget();
		}
		TArray<TPair<FString, RowHandle>> Folders;
		for (const RowHandle Child : PinnedView->GetChildRows(PinnedView->FindItemByPath(Path)))
		{
			// The folders which the navigation tree shows, as GetPathSuggestions lists them
			if (PinnedView->IsNavigableRow(Child) && !PinnedView->GetStorage().HasColumns<FHideRowFromUITag>(Child))
			{
				Folders.Emplace(PinnedView->GetItemName(Child), Child);
			}
		}
		// By name, as SContentBrowser::OnGetCrumbDelimiterContent
		Folders.Sort([](const TPair<FString, RowHandle>& A, const TPair<FString, RowHandle>& B)
		{
			return A.Key < B.Key;
		});
		for (const TPair<FString, RowHandle>& Folder : Folders)
		{
			MenuBuilder.AddMenuEntry(
				FText::FromString(Folder.Key),
				FText::GetEmpty(),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), TEXT("Icons.FolderClosed")),
				FUIAction(FExecuteAction::CreateSP(PinnedView.ToSharedRef(), &SNavigableContentView::BrowseToRow, Folder.Value)));
		}
		// The menu of a folder with many folders stays short, as in SContentBrowser
		return SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.MaxHeight(400.f)
			[
				MenuBuilder.MakeWidget()
			];
	}

	void SContentSourceNavigationBarPanel::RebuildBreadcrumbs()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView || !NavigationBar)
		{
			return;
		}
		NavigationBar->ClearPaths();
		// The name of the active collection, as the breadcrumb of SContentBrowser. Its empty path leads nowhere
		if (const TOptional<FCollectionRef>& Collection = PinnedView->GetActiveCollection(); Collection.IsSet())
		{
			NavigationBar->PushPath(FText::FromName(Collection->Name), FString(), /*bHasChildren=*/ false);
			return;
		}
		const TArray<RowHandle>& CurrentFolders = PinnedView->GetCurrentFolders();
		if (CurrentFolders.IsEmpty())
		{
			return;
		}
		for (const RowHandle Row : PinnedView->BuildPathFromRoot(CurrentFolders[0]))
		{
			NavigationBar->PushPath(PinnedView->GetCrumbLabel(Row), PinnedView->GetItemPath(Row), PinnedView->HasNavigableChildRows(Row));
		}
	}

	void SContentSourceNavigationBarPanel::StartEditingPath()
	{
		if (NavigationBar)
		{
			NavigationBar->StartEditingPath();
		}
	}
}
