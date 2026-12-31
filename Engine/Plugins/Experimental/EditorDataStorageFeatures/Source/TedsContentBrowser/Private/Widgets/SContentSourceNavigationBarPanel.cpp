// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SContentSourceNavigationBarPanel.h"

#include "Algo/AnyOf.h"
#include "Containers/Set.h"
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
		// A content source can rename a location of the current path in place, which changes no row of the navigation tree
		InView->OnItemsChanged.AddSPLambda(this, [this](TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
		{
			if (CanChangeCrumbs(ChangedItems))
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
					// The bar drops the crumbs after the one clicked, so a path which leads nowhere needs the crumbs again. Crumbs still holds
					// the dropped crumbs, and RebuildBreadcrumbs skips a rebuild while Crumbs equals the new crumbs, so Crumbs goes first
					Crumbs.Reset();
					if (const TSharedPtr<SNavigableContentView> PinnedView = View.Pin())
					{
						PinnedView->BrowseToRows({ PinnedView->FindCrumbRow(Path) });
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
						const bool bIsRowAtPath = !PinnedView->FindRowsByPath(Path).IsEmpty();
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

	bool SContentSourceNavigationBarPanel::CanChangeCrumbs(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems) const
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView)
		{
			return false;
		}
		// The menu of a crumb lists the child locations of every location of its path, so a new location counts by the path of its
		// parent. A removed location has no parent left, so it counts as a row of Crumbs. A change of an item, such as a save, rebuilds
		// nothing, as GetChildLocations asks the content source for the extra items of each crumb
		return ChangedItems.IsEmpty() || Algo::AnyOf(ChangedItems, [this, &PinnedView](RowHandle Row)
		{
			const bool bIsRowOfCrumbs = Algo::AnyOf(Crumbs, [Row](const FCrumb& Crumb) { return Crumb.Row == Row || Crumb.ChildLocations.Contains(Row); });
			if (bIsRowOfCrumbs)
			{
				return true;
			}
			if (!PinnedView->IsNavigableRow(Row))
			{
				return false;
			}
			const FString ParentPath = PinnedView->GetItemPath(PinnedView->GetParentRow(Row));
			return !ParentPath.IsEmpty() && Algo::AnyOf(Crumbs, [&ParentPath](const FCrumb& Crumb) { return Crumb.Path.Equals(ParentPath, ESearchCase::CaseSensitive); });
		});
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
		const RowHandle ParentRow = ParentPath.IsEmpty() ? RootLocation : PinnedView->FindLocationByPath(ParentPath);
		if (ParentRow != RootLocation && !PinnedView->IsNavigableRow(ParentRow))
		{
			return Suggestions;
		}
		TArray<FString> ChildPaths;
		for (const RowHandle Child : PinnedView->GetChildLocations(ParentRow))
		{
			FString ChildPath = PinnedView->GetItemPath(Child);
			if (ChildPath.StartsWith(Text, ESearchCase::IgnoreCase))
			{
				ChildPaths.Add(MoveTemp(ChildPath));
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
		TArray<RowHandle> Locations = PinnedView->GetChildLocations(PinnedView->FindCrumbRow(Path));
		// By name, as SContentBrowser::OnGetCrumbDelimiterContent
		Locations.Sort([&PinnedView](RowHandle A, RowHandle B)
		{
			return PinnedView->GetItemName(A) < PinnedView->GetItemName(B);
		});
		for (const RowHandle Location : Locations)
		{
			// The menu stays open while the crumbs stay the same. A location replaced meanwhile leaves its path to its new row, so an entry
			// goes to its row while the view lists it, else to the location of its path. An entry with neither is disabled, such as the
			// entry of a location which a filter hides meanwhile
			auto FindTarget = [MenuView = PinnedView.Get(), Location, LocationPath = PinnedView->GetItemPath(Location)]()
			{
				return MenuView->IsListedLocation(Location) ? Location : MenuView->FindLocationByPath(LocationPath);
			};
			MenuBuilder.AddMenuEntry(
				FText::FromString(PinnedView->GetItemName(Location)),
				FText::GetEmpty(),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), TEXT("Icons.FolderClosed")),
				FUIAction(
					FExecuteAction::CreateSPLambda(PinnedView.ToSharedRef(), [MenuView = PinnedView.Get(), FindTarget]()
					{
						if (const RowHandle Target = FindTarget(); Target != InvalidRowHandle)
						{
							MenuView->BrowseToRows({ Target });
						}
					}),
					FCanExecuteAction::CreateSPLambda(PinnedView.ToSharedRef(), [FindTarget]() { return FindTarget() != InvalidRowHandle; })));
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
		TArray<FCrumb> NewCrumbs;
		// The name of the active collection, as the breadcrumb of SContentBrowser. Its empty path leads nowhere
		if (const TOptional<FCollectionRef>& Collection = PinnedView->GetActiveCollection(); Collection.IsSet())
		{
			NewCrumbs.Add({ .Label = FText::FromName(Collection->Name) });
		}
		else if (const TArray<RowHandle>& CurrentFolders = PinnedView->GetCurrentFolders(); !CurrentFolders.IsEmpty())
		{
			// The view stays on a removed location until the navigation tree reports it, then goes to the location above it, which
			// rebuilds the crumbs. The bar keeps the crumbs of the removed location until then
			const TArray<RowHandle> CrumbRows = PinnedView->BuildPathFromRoot(CurrentFolders[0]);
			if (CrumbRows.IsEmpty() || !PinnedView->GetStorage().IsRowAssigned(CurrentFolders[0]))
			{
				return;
			}
			for (const RowHandle Row : CrumbRows)
			{
				TArray<RowHandle> ChildLocations = PinnedView->GetChildLocations(Row);
				TArray<FString> ChildNames;
				for (const RowHandle Child : ChildLocations)
				{
					ChildNames.Add(PinnedView->GetItemName(Child));
				}
				// The content source gives the child rows in no set order, and the menu sorts its entries
				ChildNames.Sort([](const FString& A, const FString& B) { return A.Compare(B, ESearchCase::CaseSensitive) < 0; });
				NewCrumbs.Add({
					.Row = Row,
					.Label = PinnedView->GetCrumbLabel(Row),
					.Path = PinnedView->GetItemPath(Row),
					.ChildLocations = MoveTemp(ChildLocations),
					.ChildNames = MoveTemp(ChildNames) });
			}
		}
		// A new crumb closes the open menu of an arrow, so the bar keeps its crumbs while they show the same. Crumbs takes the new rows
		// anyway, as CanChangeCrumbs reads them
		const bool bShowsSame = Algo::Compare(NewCrumbs, Crumbs, [](const FCrumb& A, const FCrumb& B) { return A.ShowsSameAs(B); });
		Crumbs = MoveTemp(NewCrumbs);
		if (bShowsSame)
		{
			return;
		}
		NavigationBar->ClearPaths();
		for (const FCrumb& Crumb : Crumbs)
		{
			NavigationBar->PushPath(Crumb.Label, Crumb.Path, !Crumb.ChildNames.IsEmpty());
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
