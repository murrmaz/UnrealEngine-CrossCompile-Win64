// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SNavigableContentView.h"

#include "QueryStack/AllLevelQueryResultsNode.h"
#include "QueryStack/ChangedRowsNode.h"
#include "QueryStack/ExtraItemsNode.h"
#include "QueryStack/FolderRowsNode.h"
#include "QueryStack/RowSearchNode.h"
#include "ContentBrowserItemWidgets.h"
#include "ContentBrowserNewItem.h"
#include "Elements/Columns/TypedElementLabelColumns.h"
#include "ContentBrowserTileViewWidget.h"
#include "CollectionManagerModule.h"
#include "ContentSourceCollectionMenus.h"
#include "ContentSourceCollections.h"
#include "ContentSourceFavorites.h"
#include "ContentSourceSearch.h"
#include "ICollectionContainer.h"
#include "ICollectionManager.h"
#include "Palettes/ContentSourcePalettes.h"
#include "ITedsTableViewer.h"
#include "NavigableContentViewPanels.h"
#include "NavigableContentViewSettings.h"
#include "TedsAssetDataColumns.h"
#include "TedsAssetDataHelper.h"
#include "TedsAssetDataWidgetColumns.h"
#include "IContentBrowserSingleton.h"
#include "TedsContentBrowserModule.h"
#include "TedsQueryNode.h"
#include "TedsRowArrayNode.h"
#include "TedsRowFilterNode.h"
#include "TedsRowMergeNode.h"
#include "TedsRowOrderInversionNode.h"
#include "TedsRowQueryResultsNode.h"
#include "TedsRowSortNode.h"
#include "TedsTableViewerColumn.h"
#include "TedsTableViewerUtils.h"
#include "TedsTableViewerWidgetColumns.h"
#include "Algo/AllOf.h"
#include "Async/ParallelFor.h"
#include "Algo/AnyOf.h"
#include "Algo/NoneOf.h"
#include "Algo/Compare.h"
#include "Algo/Reverse.h"
#include "Algo/StableSort.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "Misc/ScopeRWLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Settings/ContentBrowserSettings.h"
#include "Columns/SlateDelegateColumns.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "DataStorage/Features.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Elements/Columns/TypedElementSlateWidgetColumns.h"
#include "Elements/Columns/TypedElementUIColumns.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Framework/TypedElementQueryContext.h"
#include "Elements/Framework/TypedElementSearcher.h"
#include "Elements/Framework/TypedElementSorter.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Commands/UICommandList.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "HAL/PlatformTime.h"
#include "Input/DragAndDrop.h"
#include "Internationalization/LocKeyFuncs.h"
#include "Layout/WidgetPath.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateTypes.h"
#include "Styling/StyleColors.h"
#include "Templates/UnrealTemplate.h"
#include "Textures/SlateIcon.h"
#include "SPositiveActionButton.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Styling/SlateStyleRegistry.h"
#include "ToolMenu.h"
#include "ToolMenus.h"
#include "Widgets/Layout/SSpacer.h"
#include "Widgets/Notifications/SProgressBar.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/STedsTableViewer.h"
#include "Widgets/STedsTileViewer.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Views/SHeaderRow.h"

#define LOCTEXT_NAMESPACE "NavigableContentView"

namespace TedsContentBrowser::Private
{
	using namespace UE::Editor::DataStorage;

	// The header padding of SContentBrowserSourceTreeArea
	const FMargin SourceTreeHeaderPadding(10.f, 4.f);

	// The title of the header of an area of a side panel. The header of SContentBrowserSourceTreeArea is 32 high with its padding
	TSharedRef<SWidget> MakeAreaHeaderTitle(const FText& Title)
	{
		constexpr float HeaderHeight = 32.f;
		return SNew(SBox)
			.HeightOverride(HeaderHeight - SourceTreeHeaderPadding.GetTotalSpaceAlong<Orient_Vertical>())
			.VAlign(VAlign_Center)
			[
				SNew(STextBlock)
				.Text(Title)
				.Font(FAppStyle::Get().GetFontStyle("NormalFontBold"))
			];
	}

	// The splitter style of SContentBrowser
	static const FSplitterStyle* GetContentBrowserSplitterStyle()
	{
		const ISlateStyle* ContentBrowserStyle = FSlateStyleRegistry::FindSlateStyle("ContentBrowser");
		return ContentBrowserStyle
			? &ContentBrowserStyle->GetWidgetStyle<FSplitterStyle>("ContentBrowser.Splitter")
			: &FAppStyle::Get().GetWidgetStyle<FSplitterStyle>("Splitter");
	}

	// A brush of the style of SContentBrowser
	static const FSlateBrush* GetContentBrowserBrush(FName Name)
	{
		const ISlateStyle* ContentBrowserStyle = FSlateStyleRegistry::FindSlateStyle("ContentBrowser");
		return ContentBrowserStyle ? ContentBrowserStyle->GetBrush(Name) : FAppStyle::GetNoBrush();
	}

	// The smallest sizes which decide where the details go and which their size keeps: the width of the details right of the items,
	// the width of the items, and the height of the details below the items, as the details beside their preview
	constexpr float DetailsMinWidth = 250.f;
	constexpr float ItemsMinWidth = 300.f;
	constexpr float DetailsMinHeight = 160.f;

	// The smallest width of the Filters panel, as in SContentBrowser
	constexpr float FiltersMinWidth = 95.f;

	// The most entries NavigationHistory keeps, the limit of FHistoryManager
	constexpr int32 MaxHistoryEntries = 300;

	// Returns true for a view type which the view shows: Tile, List or Column
	static bool IsShownViewType(EAssetViewType::Type ViewType)
	{
		return ViewType == EAssetViewType::Tile || ViewType == EAssetViewType::List || ViewType == EAssetViewType::Column;
	}

	// The most rows BuildPathFromRoot walks up, far deeper than a real folder tree. A corrupt hierarchy can hold a cycle, and TEDS
	// limits its own walks of a hierarchy for the same reason
	constexpr int32 MaxPathDepth = 1024;

	// The key of FAssetTextFilter for the path
	const FName PathSearchKey(TEXT("Path"));

	// The longest time a new search keeps the rows of the last one, before it shows its partial rows
	constexpr double MaxHeldRowsSeconds = 0.5;

	// The time of a frame which the sort or the filter of the rows of a search takes, as SAssetView filters. A search can list millions
	// of rows, whose sort in the default 2 ms of a frame takes many seconds
	constexpr double SearchFrameMilliseconds = 15.0;

	// The largest edge length of a Huge thumbnail in the Grid view, the MaxThumbnailSize of SAssetView for Huge
	constexpr float HugeTileMaxThumbnailSize = 160.f;

	// The search text which each view kept at its destruction, by SettingsName. It is not saved to disk
	TMap<FName, FString> KeptSearchTexts;

	// Returns the header row of a table viewer of the List or the Column view, which the table viewer does not expose
	TSharedPtr<SHeaderRow> FindHeaderRow(const TSharedRef<SWidget>& Widget)
	{
		static const FName HeaderRowType(TEXT("SHeaderRow"));
		if (Widget->GetType() == HeaderRowType)
		{
			return StaticCastSharedRef<SHeaderRow>(Widget);
		}
		FChildren* Children = Widget->GetChildren();
		for (int32 Index = 0; Children && Index < Children->Num(); ++Index)
		{
			if (TSharedPtr<SHeaderRow> HeaderRow = FindHeaderRow(Children->GetChildAt(Index)))
			{
				return HeaderRow;
			}
		}
		return nullptr;
	}

	/**
	 * Passes on the rows of the last query stack until its parent is done searching and sorting, so a change of the search
	 * doesn't show the partial and unsorted rows of each frame of the new search
	 */
	class FHeldRowsNode final : public UE::Editor::DataStorage::QueryStack::IRowNode
	{
	public:
		FHeldRowsNode(TSharedPtr<IRowNode> InParent, UE::Editor::DataStorage::FRowHandleArrayView HeldRows, TFunction<bool()> InIsParentBusy)
			: Rows(HeldRows)
			, Parent(MoveTemp(InParent))
			, IsParentBusy(MoveTemp(InIsParentBusy))
			, HoldEndSeconds(FPlatformTime::Seconds() + MaxHeldRowsSeconds)
			, Revision(UninitializedRevisionId + 1)
		{
		}

		// IRowNode
		virtual RevisionId GetRevision() const override
		{
			return Revision;
		}

		virtual void VisitParents(ParentListCallback Callback) override
		{
			Callback(Parent);
		}

		virtual UE::Editor::DataStorage::FRowHandleArrayView GetRows() const override
		{
			return Rows.GetRows();
		}

		virtual UE::Editor::DataStorage::FRowHandleArray& GetMutableRows() override
		{
			return Rows;
		}
		// ~IRowNode

	protected:
		// IRowNode
		virtual void Update(FTimespan AllottedTime) override
		{
			if (bIsHolding)
			{
				const bool bIsParentReady = Parent->GetRevision() != UninitializedRevisionId && !IsParentBusy();
				if (!bIsParentReady && FPlatformTime::Seconds() < HoldEndSeconds)
				{
					return;
				}
				bIsHolding = false;
			}
			if (Parent->GetRevision() != ParentRevision)
			{
				ParentRevision = Parent->GetRevision();
				Rows = UE::Editor::DataStorage::FRowHandleArray(Parent->GetRows());
				++Revision;
			}
		}
		// ~IRowNode

	private:
		UE::Editor::DataStorage::FRowHandleArray Rows;
		TSharedPtr<IRowNode> Parent;
		TFunction<bool()> IsParentBusy;
		double HoldEndSeconds = 0.0;
		bool bIsHolding = true;
		RevisionId ParentRevision = UninitializedRevisionId;
		RevisionId Revision = UninitializedRevisionId;
	};

	/** Returns the function which starts the inline rename of a row in the view of WeakView */
	static TFunction<void(RowHandle)> MakeBeginRenameItem(const TWeakPtr<SNavigableContentView>& WeakView)
	{
		return [WeakView](RowHandle Row)
		{
			if (const TSharedPtr<SNavigableContentView> View = WeakView.Pin())
			{
				View->BeginRenameItem(Row);
			}
		};
	}
}

void SNavigableContentView::Construct(const FArguments& Arguments)
{
	using namespace UE::Editor::DataStorage;
	Storage = Arguments._Storage;
	ContentSource = Arguments._ContentSource;
	checkf(Storage, TEXT("SNavigableContentView reads every row through the data storage, so Storage must be set."));
	checkf(ContentSource, TEXT("SNavigableContentView opens the items through the content source, so ContentSource must be set."));
	FavoritesSourceName = ContentSource->GetName();
	if (const TedsContentBrowser::Private::Palettes::FPaletteContentSource* Palette = TedsContentBrowser::Private::Palettes::FPaletteContentSource::Find(ContentSource.Get()))
	{
		PaletteId = Palette->GetPaletteId();
		PaletteKind = Palette->GetKind();
		FavoritesSourceName = Palette->GetBaseSourceName();
	}
	else
	{
		TedsContentBrowser::Private::Favorites::ImportContentBrowserFolderFavorites(*ContentSource);
	}
	QueryDescription = Arguments._QueryDescription;
	if (QueryDescription.Conditions.IsSet() && !QueryDescription.Conditions->IsCompiled())
	{
		QueryDescription.Conditions->Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
	}
	ExcludedItems = Arguments._ExcludedItems;
	Hierarchy = Arguments._Hierarchy;
	// Only the Tile, List and Column views have a table viewer, so another type, such as Custom, opens the Column view
	ViewType = TedsContentBrowser::Private::IsShownViewType(Arguments._InitialViewType) ? Arguments._InitialViewType : EAssetViewType::Column;
	bShowViewSettings = Arguments._ShowViewSettings;
	SettingsName = Arguments._SettingsName;
	ContentBrowserName = Arguments._ContentBrowserName;
	Columns = Arguments._Columns;
	CellWidgetPurpose = Arguments._CellWidgetPurpose;
	TileWidgetPurpose = Arguments._TileWidgetPurpose;
	NameColumn = Arguments._NameColumn.IsValid() || Columns.IsEmpty() ? Arguments._NameColumn : Columns[0].Type;
	TArray<FName> ListHiddenColumnNames;
	TArray<FName> ColumnHiddenColumnNames;
	for (const UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams& Column : Columns)
	{
		// The saved name of a table viewer column, from FTedsTableViewerColumn::GetSavedName, which matches one column type
		const FName ColumnName = Column.Type.IsValid() ? FName(Column.Type->GetPathName()) : NAME_None;
		if (Column.bHiddenInListView)
		{
			ListHiddenColumnNames.Add(ColumnName);
		}
		if (Column.bHiddenInColumnView)
		{
			ColumnHiddenColumnNames.Add(ColumnName);
		}
	}
	HiddenColumnNames = {
		{ EAssetViewType::List, MoveTemp(ListHiddenColumnNames) },
		{ EAssetViewType::Column, MoveTemp(ColumnHiddenColumnNames) } };
	FindColumnSearchersAndNameSorter();
	// Without a name, the breadcrumbs and the typed paths are empty, and a word of the search matches no row
	ensureMsgf(!Hierarchy.IsSet() || !NameSearchers.IsEmpty(), TEXT("SNavigableContentView reads the name of each row through the searchers of NameColumn, so a view with a hierarchy needs a name column, the first of Columns or NameColumn, with a cell constructor which gives a searcher."));
	Search = MakeShared<TedsContentBrowser::Private::FContentSourceSearch>(ContentSource.ToSharedRef(), *Storage);
	if (IsPalette())
	{
		ReadPaletteContents();
		PaletteContentsChangedHandle = TedsContentBrowser::Private::Palettes::OnPaletteContentsChanged().AddSPLambda(this, [this](FName ChangedPaletteId)
		{
			if (ChangedPaletteId == PaletteId)
			{
				ReadPaletteContents();
				UpdateShownRowsKeepingSelection();
			}
		});
	}
	// Before OnSearchBadgesChanged has a handler, so the saved badges do not save the settings again
	LoadSettings();
	Search->OnSearchTextChanged.AddSPLambda(this, [this]()
	{
		UpdateUnsavedPaletteSearch();
		UpdateHighlightText();
		UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
	});
	Search->OnSearchBadgesChanged.AddSPLambda(this, [this]()
	{
		UpdateUnsavedPaletteSearch();
		SaveSettings();
		UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
	});
	UContentBrowserSettings::OnSettingChanged().AddSP(this, &SNavigableContentView::OnContentBrowserSettingChanged);
	UNavigableContentViewSettings::Get()->OnFavoritesChanged.AddSPLambda(this, [this](FName ContentSourceName)
	{
		if (ContentSourceName == FavoritesSourceName)
		{
			UpdateFavoriteRows();
		}
	});
	ContentSource->OnItemsChanged().AddSP(this, &SNavigableContentView::OnContentSourceItemsChanged);
	ItemCommands = TedsContentBrowser::Private::MakeItemEditCommands(SharedThis(this),
		[WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this))]()
		{
			const TSharedPtr<SNavigableContentView> View = WeakView.Pin();
			TArray<RowHandle> Rows = View ? View->GetSelectedRows() : TArray<RowHandle>();
			Rows.Remove(View ? View->NewItemRow : InvalidRowHandle);
			return Rows;
		},
		TedsContentBrowser::Private::MakeBeginRenameItem(SharedThis(this)));

	if (!Hierarchy.IsSet())
	{
		RestoreSessionState();
		TableViewer = MakeTableViewer();
		ChildSlot
		[
			MakeContentPanel()
		];
		return;
	}

	checkf(Storage->IsValidRelationType(Hierarchy->NavigationHierarchy), TEXT("SNavigableContentView walks the navigation tree through NavigationHierarchy, so it must be a valid relation type."));
	checkf(!Hierarchy->NavigableConditions.IsEmpty(), TEXT("SNavigableContentView shows the rows that match NavigableConditions in the navigation tree, so the conditions must not be empty."));
	Hierarchy->NavigableConditions.Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));

	RootLocation = Storage->LookupMappedRow(Hierarchy->RootLocationDomain, Hierarchy->RootLocationKey);
	// The view is not built yet, so no handler of OnExtraItemLocationsChanged is bound
	UpdateExtraItemLocations({});
	CurrentPath = BuildPathFromRoot(RootLocation);
	if (!CurrentPath.IsEmpty())
	{
		CurrentFolders = { RootLocation };
		NavigationHistory.Add({ .FolderPaths = GetItemPaths(CurrentFolders), .Folders = CurrentFolders });
		HistoryIndex = 0;
		// A palette lists the items of all the levels, with no current folder
		if (!IsPalette())
		{
			RestoreSavedFolders(GetSavedFolderPaths());
		}
	}
	RestoreSessionState();
	RegisterFavoriteObserver();
	UpdateFavoriteRows();

	TableViewer = MakeTableViewer();
	ChildSlot
	[
		IsPalette() ? MakeContentPanel() : MakeHierarchyView()
	];
}

SNavigableContentView::~SNavigableContentView()
{
	if (PendingSelectionTicker.IsValid())
	{
		FTSTicker::RemoveTicker(PendingSelectionTicker);
	}
	if (FavoriteRowsUpdateTicker.IsValid())
	{
		FTSTicker::RemoveTicker(FavoriteRowsUpdateTicker);
	}
	TedsContentBrowser::Private::Palettes::OnPaletteContentsChanged().Remove(PaletteContentsChangedHandle);
	UnbindCollectionEvents();
	if (!SettingsName.IsNone() && UObjectInitialized())
	{
		UNavigableContentViewSettings::Get()->SaveConfig();
	}
	// The data storage can shut down before a Content Browser tab, and the panels read the paths of the rows
	using namespace UE::Editor::DataStorage;
	if (GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName) == Storage)
	{
		RemoveNewItemRow(/*bUpdatesRows=*/ false);
		SaveSessionState();
		if (FavoriteObserver != InvalidQueryHandle)
		{
			Storage->UnregisterQuery(FavoriteObserver);
		}
	}
}

void SNavigableContentView::RegisterFavoriteObserver()
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	// The processor of UContentSourceFavoritesFactory removes the tag once the item row of a favorite is gone. UpdateFavoriteRows adds
	// the tag itself, so the addition needs no observer
	FavoriteObserver = Storage->RegisterQuery(
		Select(
			TEXT("SNavigableContentView: Hide a favorite whose item row is gone"),
			FObserver(FObserver::EEvent::Remove, FFavoriteTag::StaticStruct()).SetExecutionMode(EExecutionMode::GameThread),
			[this, ContentSourceName = FavoritesSourceName](IQueryContext&, RowHandle, const FContentSourceFavoriteColumn& Favorite)
			{
				if (Favorite.ContentSourceName == ContentSourceName)
				{
					RequestFavoriteRowsUpdate();
				}
			})
		.Compile());
}

const TArray<UE::Editor::DataStorage::RowHandle>& SNavigableContentView::GetFavoriteRows() const
{
	return FavoriteRows;
}

const TArray<UE::Editor::DataStorage::RowHandle>& SNavigableContentView::GetFavoriteEntryRows() const
{
	return FavoriteEntryRows;
}

bool SNavigableContentView::IsFavorite(UE::Editor::DataStorage::RowHandle Row) const
{
	return FavoriteRows.Contains(Row);
}

void SNavigableContentView::ToggleFavorite(UE::Editor::DataStorage::RowHandle Row)
{
	using namespace TedsContentBrowser::Private;

	if (!CanBeFavorites({ Row }))
	{
		return;
	}
	const TArray<FString> PathKeys = GetFavoritePathKeys({ Row });
	const FName ContentSourceName = FavoritesSourceName;
	// The click acts on the state which the star shows
	if (IsFavorite(Row))
	{
		Favorites::RemoveFavorites(*Storage, ContentSourceName, PathKeys);
	}
	else
	{
		Favorites::AddFavorites(ContentSourceName, PathKeys);
	}
}

void SNavigableContentView::MoveFavorite(UE::Editor::DataStorage::RowHandle DroppedRow, UE::Editor::DataStorage::RowHandle TargetRow, bool bBelow)
{
	using namespace TedsContentBrowser::Private;

	if (DroppedRow == TargetRow || !FavoriteRows.Contains(DroppedRow) || !FavoriteRows.Contains(TargetRow))
	{
		return;
	}
	const FName ContentSourceName = FavoritesSourceName;
	TArray<FString> PathKeys = Favorites::GetPathKeys(ContentSourceName);
	// A favorite which got a new path since the last update is not found, and the next update gives it its new path
	const FString DroppedPathKey = GetItemPathKey(DroppedRow);
	const int32 DroppedIndex = Favorites::FindPathKey(PathKeys, DroppedPathKey);
	if (DroppedIndex == INDEX_NONE)
	{
		return;
	}
	PathKeys.RemoveAt(DroppedIndex);
	const int32 TargetIndex = Favorites::FindPathKey(PathKeys, GetItemPathKey(TargetRow));
	if (TargetIndex == INDEX_NONE)
	{
		return;
	}
	PathKeys.Insert(DroppedPathKey, TargetIndex + (bBelow ? 1 : 0));
	Favorites::SetPathKeys(ContentSourceName, MoveTemp(PathKeys));
}

void SNavigableContentView::UpdateFavoriteRows()
{
	using namespace UE::Editor::DataStorage;
	using namespace TedsContentBrowser::Private;

	// A view with no hierarchy has no paths and no Favorites list
	if (!Hierarchy.IsSet())
	{
		return;
	}
	const FName ContentSourceName = FavoritesSourceName;
	const TArray<FString> OldPathKeys = Favorites::GetPathKeys(ContentSourceName);
	// A favorite holds a location, so a key with no final '/' names the location at its path
	TArray<FString> PathKeys;
	for (const FString& OldPathKey : OldPathKeys)
	{
		FString PathKey = OldPathKey.IsEmpty() || OldPathKey.EndsWith(TEXT("/")) ? OldPathKey : OldPathKey + TEXT("/");
		if (Favorites::FindPathKey(PathKeys, PathKey) == INDEX_NONE)
		{
			PathKeys.Add(MoveTemp(PathKey));
		}
	}
	TArray<RowHandle> NewFavoriteRows;
	TArray<RowHandle> NewFavoriteEntryRows;
	for (FString& PathKey : PathKeys)
	{
		const RowHandle FavoriteRow = Favorites::FindOrAddFavoriteRow(*Storage, ContentSourceName, PathKey);
		FTypedElementRowReferenceColumn* Reference = Storage->GetColumn<FTypedElementRowReferenceColumn>(FavoriteRow);
		if (!Reference)
		{
			continue;
		}
		const FString ItemPathKey = Storage->IsRowAvailable(Reference->Row) ? GetItemPathKey(Reference->Row) : FString();
		const bool bIsRenamed = !ItemPathKey.IsEmpty()
			&& !ItemPathKey.Equals(PathKey, ESearchCase::CaseSensitive)
			&& Favorites::FindPathKey(PathKeys, ItemPathKey) == INDEX_NONE;
		if (bIsRenamed)
		{
			// A row renamed or moved in place keeps its favorite, at its place in the order of the user
			Favorites::SetFavoriteRowPathKey(*Storage, ContentSourceName, PathKey, ItemPathKey);
			PathKey = ItemPathKey;
		}
		else if (!ItemPathKey.Equals(PathKey, ESearchCase::CaseSensitive))
		{
			// The row of the favorite is gone, such as after a compile which replaced the rows of the content source, or has the path of
			// another favorite. The row of the path takes its place, once the content source has one
			// The Favorites list hides a row which the view does not list, so the favorite keeps such a row only when its key has no other
			const TArray<RowHandle> ItemRows = FindItemsByPathKey({ PathKey });
			const RowHandle ListedRow = PickListedRow(ItemRows);
			Reference->Row = ListedRow != InvalidRowHandle ? ListedRow : (ItemRows.IsEmpty() ? InvalidRowHandle : ItemRows[0]);
		}
		else if (!IsListedAndNotExcluded(Reference->Row))
		{
			// The row of the favorite keeps its path, but the Favorites list hides it, such as after a hide of the row. Another row of the
			// key which the list shows takes its place
			if (const RowHandle ListedRow = PickListedRow(FindItemsByPathKey({ PathKey })); ListedRow != InvalidRowHandle)
			{
				Reference->Row = ListedRow;
			}
		}
		// The change of the columns of the favorite row moves its columns, so the item row is read before it
		const RowHandle ItemRow = Reference->Row;
		// A favorite row has the tag only while its item row exists, so a query of the favorites by the tag finds no missing item
		if (Storage->IsRowAvailable(ItemRow))
		{
			Storage->ChangeColumns(FavoriteRow).AddZeroed<FFavoriteTag>().Commit();
			// The Favorites list shows only a row which the view lists, as each table viewer hides a row with FHideRowFromUITag
			if (IsListedAndNotExcluded(ItemRow) && !NewFavoriteRows.Contains(ItemRow))
			{
				NewFavoriteRows.Add(ItemRow);
				NewFavoriteEntryRows.Add(FavoriteRow);
			}
		}
		else
		{
			Storage->ChangeColumns(FavoriteRow).Remove<FFavoriteTag>().Commit();
		}
	}

	if (NewFavoriteRows != FavoriteRows || NewFavoriteEntryRows != FavoriteEntryRows)
	{
		FavoriteRows = MoveTemp(NewFavoriteRows);
		FavoriteEntryRows = MoveTemp(NewFavoriteEntryRows);
		OnFavoritesChanged.Broadcast();
	}
	const bool bIsAnyRenamed = !Algo::Compare(PathKeys, OldPathKeys, [](const FString& A, const FString& B)
	{
		return A.Equals(B, ESearchCase::CaseSensitive);
	});
	if (bIsAnyRenamed)
	{
		// Each view of the content source updates its favorites again, this one included, and finds the renames done
		Favorites::SetPathKeys(ContentSourceName, MoveTemp(PathKeys));
	}
}

bool SNavigableContentView::CanBeFavorites(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const
{
	return !Rows.IsEmpty() && !GetFavoritePathKeys(Rows).IsEmpty() && Algo::AllOf(Rows, [this](UE::Editor::DataStorage::RowHandle Row)
	{
		return IsNavigableRow(Row);
	});
}

TArray<FString> SNavigableContentView::GetFavoritePathKeys(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const
{
	TArray<FString> PathKeys;
	for (const UE::Editor::DataStorage::RowHandle Row : Rows)
	{
		FString PathKey = Row == RootLocation ? FString() : GetItemPathKey(Row);
		if (PathKey.IsEmpty())
		{
			return {};
		}
		PathKeys.Add(MoveTemp(PathKey));
	}
	return PathKeys;
}

void SNavigableContentView::RequestFavoriteRowsUpdate()
{
	if (!FavoriteRowsUpdateTicker.IsValid())
	{
		FavoriteRowsUpdateTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSPLambda(this, [this](float)
		{
			FavoriteRowsUpdateTicker.Reset();
			UpdateFavoriteRows();
			return false;
		}));
	}
}

EAssetViewType::Type SNavigableContentView::GetViewType() const
{
	return ViewType;
}

void SNavigableContentView::SetViewType(EAssetViewType::Type InViewType)
{
	if (InViewType == ViewType || !TedsContentBrowser::Private::IsShownViewType(InViewType))
	{
		return;
	}
	TArray<UE::Editor::DataStorage::RowHandle> SelectedRows = GetSelectedAndPendingRows();
	// The next List or Column view takes the sorts of the headers
	if (TableViewer && ViewType != EAssetViewType::Tile)
	{
		HeaderSorts = ReadHeaderSorts(TableViewer.ToSharedRef());
	}

	ViewType = InViewType;
	SaveSettings();
	TableViewer = MakeTableViewer();
	TableViewerBox->SetContent(TableViewer ? TableViewer->AsWidget() : SNullWidget::NullWidget);

	// The new table viewer keeps the selection, as SAssetView does
	SelectRowsOnNextTick(MoveTemp(SelectedRows));
}

EThumbnailSize SNavigableContentView::GetThumbnailSize() const
{
	return ThumbnailSizes.FindChecked(ViewType);
}

void SNavigableContentView::SetThumbnailSize(EThumbnailSize InThumbnailSize)
{
	if (InThumbnailSize == GetThumbnailSize())
	{
		return;
	}
	ThumbnailSizes.Add(ViewType, InThumbnailSize);
	SaveSettings();
	UpdateThumbnailSizeColumns();
}

void SNavigableContentView::UpdateThumbnailSizeColumns()
{
	using namespace UE::Editor::DataStorage;

	if (!TableViewer)
	{
		return;
	}
	const RowHandle WidgetRow = TableViewer->GetWidgetRowHandle();
	if (FThumbnailSizeColumn_Experimental* ThumbnailSizeColumn = Storage->GetColumn<FThumbnailSizeColumn_Experimental>(WidgetRow))
	{
		ThumbnailSizeColumn->ThumbnailSize = GetThumbnailSize();
	}
	if (FSizeValueColumn_Experimental* SizeValueColumn = Storage->GetColumn<FSizeValueColumn_Experimental>(WidgetRow))
	{
		SizeValueColumn->SizeValue = GetThumbnailSizeValue();
	}
	// The lists read the item size only on a refresh, so the scroll bars keep the old size until then, as in SAssetView::RefreshList
	if (ViewType == EAssetViewType::Tile)
	{
		StaticCastSharedPtr<STedsTileViewer>(TableViewer)->RequestListRefresh();
	}
	else
	{
		StaticCastSharedPtr<STedsTableViewer>(TableViewer)->RequestListRefresh();
	}
	// A tile shows its name in another place at the Tiny size, so an inline rename moves there
	TedsContentBrowser::Private::NotifyInlineRenameChanged();
}

void SNavigableContentView::ResizeThumbnails(int32 SizeSteps)
{
	const int32 NewThumbnailSize = FMath::Clamp(static_cast<int32>(GetThumbnailSize()) + SizeSteps, 0, static_cast<int32>(EThumbnailSize::MAX) - 1);
	SetThumbnailSize(static_cast<EThumbnailSize>(NewThumbnailSize));
}

void SNavigableContentView::ZoomThumbnails(int32 WheelDirection, bool bIsShiftDown)
{
	// The steps of SAssetView::OnMouseWheel: a whole size in the List and Column views or with Shift, else a smooth zoom
	// of the Grid view, which goes to the next size after 0.4 of a size past the end
	if (bIsShiftDown || ViewType != EAssetViewType::Tile)
	{
		ResizeThumbnails(WheelDirection);
		return;
	}
	const float ZoomDelta = static_cast<float>(WheelDirection) * 0.4f;
	if ((ZoomScale == 1.f && ZoomDelta > 0.f) || (ZoomScale == 0.f && ZoomDelta < 0.f))
	{
		const EThumbnailSize OldThumbnailSize = GetThumbnailSize();
		ResizeThumbnails(ZoomDelta > 0.f ? 1 : -1);
		if (GetThumbnailSize() != OldThumbnailSize)
		{
			ZoomScale = ZoomDelta > 0.f ? 0.f : 1.f;
		}
	}
	else
	{
		ZoomScale = FMath::Clamp(ZoomScale + ZoomDelta, 0.f, 1.f);
	}
	SaveSettings();
	UpdateThumbnailSizeColumns();
}

float SNavigableContentView::GetThumbnailSizeValue() const
{
	if (ViewType != EAssetViewType::Tile)
	{
		return TedsAssetDataHelper::ThumbnailSizeToBoxSize(GetThumbnailSize(), ETableViewMode::List);
	}
	// The size range of each thumbnail size of SAssetView::UpdateThumbnailSizeValue: up to the next size, and up to 160 for Huge
	const EThumbnailSize ThumbnailSize = GetThumbnailSize();
	const float MinSize = TedsAssetDataHelper::ThumbnailSizeToBoxSize(ThumbnailSize, ETableViewMode::Tile);
	const float MaxSize = ThumbnailSize == EThumbnailSize::Huge
		? TedsContentBrowser::Private::HugeTileMaxThumbnailSize
		: TedsAssetDataHelper::ThumbnailSizeToBoxSize(static_cast<EThumbnailSize>(static_cast<int32>(ThumbnailSize) + 1), ETableViewMode::Tile);
	return FMath::Lerp(MinSize, MaxSize, ZoomScale);
}

static void LoadSearchPills(TedsContentBrowser::Private::FContentSourceSearch& Search, const TArray<FNavigableContentViewSearchPill>& SavedPills)
{
	TArray<TedsContentBrowser::Private::FSearchPillDesc> Pills;
	for (const FNavigableContentViewSearchPill& SavedPill : SavedPills)
	{
		Pills.Add({ .Queries = SavedPill.Queries, .bIsActive = SavedPill.bIsActive });
	}
	Search.SetSearchPills(Pills);
}

static TArray<FNavigableContentViewSearchPill> MakeSavedSearchPills(const TedsContentBrowser::Private::FContentSourceSearch& Search, bool bOnlyActive = false)
{
	TArray<FNavigableContentViewSearchPill> SavedPills;
	for (const TedsContentBrowser::Private::FSearchPillDesc& Pill : Search.GetSearchPillDescs())
	{
		if (Pill.bIsActive || !bOnlyActive)
		{
			FNavigableContentViewSearchPill& SavedPill = SavedPills.AddDefaulted_GetRef();
			SavedPill.Queries = Pill.Queries;
			SavedPill.bIsActive = Pill.bIsActive;
		}
	}
	return SavedPills;
}

void SNavigableContentView::LoadSettings()
{
	if (SettingsName.IsNone())
	{
		return;
	}
	const FNavigableContentViewSavedSettings* Saved = UNavigableContentViewSettings::Get()->Views.Find(SettingsName);
	// The palettes of a Content Browser share their thumbnail sizes
	const FNavigableContentViewSavedSettings* SavedThumbnails = UNavigableContentViewSettings::Get()->Views.Find(GetThumbnailSettingsName());
	if (!SavedThumbnails || SavedThumbnails->Version != FNavigableContentViewSavedSettings::CurrentVersion)
	{
		SavedThumbnails = Saved;
	}
	auto LoadThumbnailSizes = [this, &SavedThumbnails]()
	{
		for (TPair<EAssetViewType::Type, EThumbnailSize>& ViewTypeSize : ThumbnailSizes)
		{
			const FNavigableContentViewTypeSettings* SavedViewType = SavedThumbnails->ViewTypes.Find(ViewTypeSize.Key);
			if (SavedViewType
				&& SavedViewType->ThumbnailSize >= 0
				&& SavedViewType->ThumbnailSize < static_cast<int32>(EThumbnailSize::MAX))
			{
				ViewTypeSize.Value = static_cast<EThumbnailSize>(SavedViewType->ThumbnailSize);
			}
		}
		ZoomScale = FMath::Clamp(SavedThumbnails->ZoomScale, 0.f, 1.f);
	};
	// Settings of another version, such as from a newer editor, keep the defaults until the view saves its own
	if (!Saved || Saved->Version != FNavigableContentViewSavedSettings::CurrentVersion)
	{
		// A new palette still takes the shared sizes
		if (bShowViewSettings && SavedThumbnails && SavedThumbnails->Version == FNavigableContentViewSavedSettings::CurrentVersion)
		{
			LoadThumbnailSizes();
		}
		return;
	}

	// The hidden columns and the Grid sort have no view settings, so a content source with no settings menu keeps its view type
	// and its sizes, which its user cannot change
	bShowSourcesPanel = Saved->bShowSourcesPanel;
	bShowDetailsPanel = Saved->bShowDetailsPanel;
	bFiltersVertical = Saved->bFiltersVertical;
	bFavoritesSectionExpanded = Saved->bFavoritesSectionExpanded;
	bTreeSectionExpanded = Saved->bTreeSectionExpanded;
	bReadOnlyTreeSectionExpanded = Saved->bReadOnlyTreeSectionExpanded;
	bCollectionsSectionExpanded = Saved->bCollectionsSectionExpanded;
	SourcesPanelWidth = Saved->SourcesPanelWidth;
	FiltersPanelWidth = Saved->FiltersPanelWidth;
	DetailsPanelSize = Saved->DetailsPanelSize;
	PinnedQueries = Saved->PinnedQueries;
	// The toggles of the sources tree set these settings in a view with no settings menu too
	bShowFavorites = Saved->bShowFavorites;
	bShowDependencies = Saved->bShowDependencies;
	bShowCollections = Saved->bShowCollections;
	if (!bShowViewSettings)
	{
		for (TPair<EAssetViewType::Type, TArray<FName>>& ViewTypeColumns : HiddenColumnNames)
		{
			if (const FNavigableContentViewTypeSettings* SavedViewType = Saved->ViewTypes.Find(ViewTypeColumns.Key))
			{
				ViewTypeColumns.Value = SavedViewType->HiddenColumnNames;
			}
		}
		bSortGridDescending = Saved->bSortGridDescending;
		if (!IsSearchPalette())
		{
			Search->SetSearchBadges(Saved->SearchQueries, Saved->InactiveSearchQueries);
			LoadSearchPills(*Search, Saved->SearchPills);
		}
		return;
	}

	// A value out of range, such as one from a newer editor, keeps the current one, as in SAssetView::LoadSettings
	if (Saved->ViewType >= EAssetViewType::List && Saved->ViewType <= EAssetViewType::Column)
	{
		ViewType = static_cast<EAssetViewType::Type>(Saved->ViewType);
	}
	LoadThumbnailSizes();
	for (TPair<EAssetViewType::Type, TArray<FName>>& ViewTypeColumns : HiddenColumnNames)
	{
		if (const FNavigableContentViewTypeSettings* SavedViewType = Saved->ViewTypes.Find(ViewTypeColumns.Key))
		{
			ViewTypeColumns.Value = SavedViewType->HiddenColumnNames;
		}
	}
	bSortGridDescending = Saved->bSortGridDescending;
	bShowFolders = Saved->bShowFolders;
	bShowAllFolder = Saved->bShowAllFolder;
	// The search of a palette comes from the palette
	if (!IsSearchPalette())
	{
		Search->SetSearchBadges(Saved->SearchQueries, Saved->InactiveSearchQueries);
		LoadSearchPills(*Search, Saved->SearchPills);
	}
}

void SNavigableContentView::SaveSettings()
{
	if (SettingsName.IsNone())
	{
		return;
	}

	FNavigableContentViewSavedSettings Saved;
	Saved.Version = FNavigableContentViewSavedSettings::CurrentVersion;
	Saved.ViewType = ViewType;
	for (const TPair<EAssetViewType::Type, EThumbnailSize>& ViewTypeSize : ThumbnailSizes)
	{
		Saved.ViewTypes.FindOrAdd(ViewTypeSize.Key).ThumbnailSize = static_cast<int32>(ViewTypeSize.Value);
	}
	for (const TPair<EAssetViewType::Type, TArray<FName>>& ViewTypeColumns : HiddenColumnNames)
	{
		Saved.ViewTypes.FindOrAdd(ViewTypeColumns.Key).HiddenColumnNames = ViewTypeColumns.Value;
	}
	Saved.ZoomScale = ZoomScale;
	Saved.bSortGridDescending = bSortGridDescending;
	Saved.bShowFolders = bShowFolders;
	Saved.bShowFavorites = bShowFavorites;
	Saved.bShowDependencies = bShowDependencies;
	Saved.bShowCollections = bShowCollections;
	Saved.bShowAllFolder = bShowAllFolder;
	Saved.bShowSourcesPanel = bShowSourcesPanel;
	Saved.bShowDetailsPanel = bShowDetailsPanel;
	Saved.bFiltersVertical = bFiltersVertical;
	Saved.bFavoritesSectionExpanded = bFavoritesSectionExpanded;
	Saved.bTreeSectionExpanded = bTreeSectionExpanded;
	Saved.bReadOnlyTreeSectionExpanded = bReadOnlyTreeSectionExpanded;
	Saved.bCollectionsSectionExpanded = bCollectionsSectionExpanded;
	Saved.SourcesPanelWidth = SourcesPanelWidth;
	Saved.FiltersPanelWidth = FiltersPanelWidth;
	Saved.DetailsPanelSize = DetailsPanelSize;
	if (!IsSearchPalette())
	{
		// The badges of the user, not the badges of an active dynamic collection
		Saved.SearchQueries = StashedUserSearch.IsSet() ? StashedUserSearch->Queries : Search->GetSearchBadgeQueries();
		Saved.InactiveSearchQueries = StashedUserSearch.IsSet() ? StashedUserSearch->InactiveQueries : Search->GetInactiveSearchBadgeQueries();
		Saved.SearchPills = MakeSavedSearchPills(*Search);
	}
	Saved.PinnedQueries = PinnedQueries;
	if (NavigationHistory.IsValidIndex(HistoryIndex))
	{
		Saved.CurrentFolderPaths = GetHistoryFolderPaths(HistoryIndex);
	}

	const FName ThumbnailSettingsName = GetThumbnailSettingsName();
	if (ThumbnailSettingsName != SettingsName)
	{
		FNavigableContentViewSavedSettings& SavedThumbnails = UNavigableContentViewSettings::Get()->Views.FindOrAdd(ThumbnailSettingsName);
		SavedThumbnails.Version = FNavigableContentViewSavedSettings::CurrentVersion;
		for (const TPair<int32, FNavigableContentViewTypeSettings>& SavedViewType : Saved.ViewTypes)
		{
			SavedThumbnails.ViewTypes.FindOrAdd(SavedViewType.Key).ThumbnailSize = SavedViewType.Value.ThumbnailSize;
		}
		SavedThumbnails.ZoomScale = ZoomScale;
	}
	UNavigableContentViewSettings::Get()->Views.Add(SettingsName, MoveTemp(Saved));
}

FName SNavigableContentView::GetThumbnailSettingsName() const
{
	if (!IsPalette() || SettingsName.IsNone())
	{
		return SettingsName;
	}
	// SettingsName is the source name, after the Content Browser name and a '.' if any
	FString Name = SettingsName.ToString();
	Name.RemoveFromEnd(ContentSource->GetName().ToString());
	return FName(Name + TEXT("Palettes"));
}

void SNavigableContentView::SaveSessionState()
{
	if (SettingsName.IsNone())
	{
		return;
	}
	OnSaveSessionState.Broadcast(*this);
	if (!IsSearchPalette())
	{
		TedsContentBrowser::Private::KeptSearchTexts.Add(SettingsName, StashedUserSearch.IsSet() ? StashedUserSearch->Text : Search->GetSearchText().ToString());
	}
}

TArray<FString> SNavigableContentView::GetSavedFolderPaths() const
{
	const FNavigableContentViewSavedSettings* Saved = SettingsName.IsNone()
		? nullptr
		: UNavigableContentViewSettings::Get()->Views.Find(SettingsName);
	return Saved && Saved->Version == FNavigableContentViewSavedSettings::CurrentVersion ? Saved->CurrentFolderPaths : TArray<FString>();
}

void SNavigableContentView::RestoreSavedFolders(TArray<FString> SavedFolderPaths)
{
	if (SavedFolderPaths.IsEmpty() || !NavigationHistory.IsValidIndex(HistoryIndex))
	{
		return;
	}
	// The current entry of the history holds the saved paths. A content source can add its rows after the view is made, so
	// OnNavigableRowsChanged goes to the folders of the entry once the tree has them
	NavigationHistory[HistoryIndex] = { .FolderPaths = MoveTemp(SavedFolderPaths) };
	TArray<UE::Editor::DataStorage::RowHandle> Folders = ResolveHistoryFolders(HistoryIndex);
	if (Folders.IsEmpty())
	{
		// A saved location which is hidden, gone or not added yet. The entry keeps its paths with no rows, so OnNavigableRowsChanged
		// goes to the location once the tree lists it, and moves the view to the location above it meanwhile
		Folders = { FindLocationAbovePath(NavigationHistory[HistoryIndex].FolderPaths[0]) };
	}
	else
	{
		NavigationHistory[HistoryIndex].Folders = Folders;
	}
	CurrentPath = BuildPathFromRoot(Folders[0]);
	CurrentFolders = MoveTemp(Folders);
}

void SNavigableContentView::RestoreSessionState()
{
	const FString* SearchText = SettingsName.IsNone() || IsSearchPalette() ? nullptr : TedsContentBrowser::Private::KeptSearchTexts.Find(SettingsName);
	if (SearchText && !SearchText->IsEmpty())
	{
		Search->SetSearchText(FText::FromString(*SearchText));
	}
}

FName SNavigableContentView::GetSettingsName() const
{
	return SettingsName;
}

UE::Editor::DataStorage::ICoreProvider& SNavigableContentView::GetStorage() const
{
	return *Storage;
}

const TOptional<UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams>& SNavigableContentView::GetHierarchy() const
{
	return Hierarchy;
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::GetRootLocation() const
{
	return RootLocation;
}

TSharedPtr<const UE::Editor::DataStorage::FColumnSorterInterface> SNavigableContentView::GetNameSorter() const
{
	return NameSorter;
}

const TSharedPtr<UE::Editor::ContentBrowser::IContentSource>& SNavigableContentView::GetContentSource() const
{
	return ContentSource;
}

bool SNavigableContentView::ShowsDetailsPanel() const
{
	return DetailsSplitter && bShowViewSettings && bShowDetailsPanel;
}

bool SNavigableContentView::ShowsSourcesPanel() const
{
	return bShowSourcesPanel;
}

void SNavigableContentView::ToggleSourcesPanel()
{
	SetShowSetting(bShowSourcesPanel, !bShowSourcesPanel);
}

void SNavigableContentView::ToggleDetailsPanel()
{
	SetShowSetting(bShowDetailsPanel, !bShowDetailsPanel);
}

bool SNavigableContentView::HasFiltersPanel() const
{
	// The view builds the panels for a hierarchy, after the search panel. A palette shows no panels
	return Hierarchy.IsSet() && !IsPalette();
}

bool SNavigableContentView::ShowsFiltersPanel() const
{
	return HasFiltersPanel() && bFiltersVertical;
}

void SNavigableContentView::AddFilterDisplaySection(FMenuBuilder& MenuBuilder)
{
	// The Filter Display section of the filter menu of SFilterList
	MenuBuilder.BeginSection("FilterBarDisplay", LOCTEXT("FilterListDisplaySection", "Filter Display"));
	auto AddLayoutEntry = [this, &MenuBuilder](bool bVertical, const FText& Label, const FText& ToolTip)
	{
		MenuBuilder.AddMenuEntry(
			Label,
			ToolTip,
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateSP(this, &SNavigableContentView::SetFiltersVertical, bVertical),
				FCanExecuteAction(),
				FIsActionChecked::CreateSPLambda(this, [this, bVertical]()
				{
					return bFiltersVertical == bVertical;
				})),
			NAME_None,
			EUserInterfaceActionType::RadioButton);
	};
	AddLayoutEntry(false, LOCTEXT("FilterListHorizontalLayout", "Horizontal"), LOCTEXT("FilterListHorizontalLayoutToolTip", "Swap to a Horizontal layout for the filter bar"));
	AddLayoutEntry(true, LOCTEXT("FilterListVerticalLayout", "Vertical"), LOCTEXT("FilterListVerticalLayoutToolTip", "Swap to a vertical layout for the filter bar"));
	MenuBuilder.EndSection();
}

void SNavigableContentView::SetFiltersVertical(bool bVertical)
{
	if (bFiltersVertical == bVertical)
	{
		return;
	}
	bFiltersVertical = bVertical;
	SaveSettings();
	UpdatePanelsShown();
}

TConstArrayView<FString> SNavigableContentView::GetPinnedQueries() const
{
	return PinnedQueries;
}

bool SNavigableContentView::IsQueryPinned(FStringView Query) const
{
	const FString QueryText = Search->GetQueryText(Query).Get(FString(Query));
	return PinnedQueries.ContainsByPredicate([&QueryText](const FString& Pinned) { return Pinned.Equals(QueryText, ESearchCase::IgnoreCase); });
}

void SNavigableContentView::SetPinnedQueries(TConstArrayView<FString> Queries)
{
	TArray<FString> NewQueries;
	for (const FString& Query : Queries)
	{
		// "not(type:mesh)" pins "type:mesh", and a text which is no query is dropped
		const TOptional<FString> QueryText = Search->GetQueryText(Query);
		if (QueryText && !NewQueries.ContainsByPredicate([&QueryText](const FString& Other) { return Other.Equals(*QueryText, ESearchCase::IgnoreCase); }))
		{
			NewQueries.Add(*QueryText);
		}
	}
	if (NewQueries == PinnedQueries)
	{
		return;
	}
	PinnedQueries = MoveTemp(NewQueries);
	SaveSettings();
	OnPinnedQueriesChanged.Broadcast();
}

void SNavigableContentView::PinFilter(FStringView Query)
{
	TArray<FString> Queries = PinnedQueries;
	Queries.Add(FString(Query));
	SetPinnedQueries(Queries);
}

void SNavigableContentView::UnpinFilter(FStringView Query)
{
	const FString QueryText = Search->GetQueryText(Query).Get(FString(Query));
	TArray<FString> Queries = PinnedQueries;
	Queries.RemoveAll([&QueryText](const FString& Pinned) { return Pinned.Equals(QueryText, ESearchCase::IgnoreCase); });
	SetPinnedFilters(Queries);
}

void SNavigableContentView::SetPinnedFilters(TConstArrayView<FString> Queries)
{
	const TArray<FString> OldQueries = PinnedQueries;
	SetPinnedQueries(Queries);
	for (const FString& Old : OldQueries)
	{
		// The badge of an unpinned query stays while the search of the active dynamic collection holds the query
		if (!IsQueryPinned(Old) && !IsCollectionSearchQuery(Old))
		{
			Search->RemoveSearchBadge(Search->FindSearchBadge(Old));
		}
	}
	for (const FString& New : PinnedQueries)
	{
		if (OldQueries.ContainsByPredicate([&New](const FString& Old) { return Old.Equals(New, ESearchCase::IgnoreCase); }))
		{
			continue;
		}
		const int32 BadgeIndex = Search->FindSearchBadge(New);
		if (BadgeIndex == INDEX_NONE)
		{
			Search->AddSearchBadge(New);
		}
		else if (!Search->GetSearchBadges()[BadgeIndex].bIsActive)
		{
			Search->ToggleSearchBadge(BadgeIndex);
		}
	}
	// The search of the user comes back after a dynamic collection, so it takes the same changes of its pinned badges
	if (StashedUserSearch.IsSet())
	{
		auto ContainsQuery = [this](TConstArrayView<FString> Queries, const FString& Query)
		{
			const FString QueryText = Search->GetQueryText(Query).Get(Query);
			return Queries.ContainsByPredicate([this, &QueryText](const FString& Other)
			{
				return Search->GetQueryText(Other).Get(Other).Equals(QueryText, ESearchCase::IgnoreCase);
			});
		};
		auto IsUnpinned = [this, &OldQueries, &ContainsQuery](const FString& Query)
		{
			return ContainsQuery(OldQueries, Query) && !IsQueryPinned(Query);
		};
		StashedUserSearch->Queries.RemoveAll(IsUnpinned);
		StashedUserSearch->InactiveQueries.RemoveAll(IsUnpinned);
		// A new pin turns on its badge, as in the search shown
		for (const FString& New : PinnedQueries)
		{
			if (ContainsQuery(OldQueries, New))
			{
				continue;
			}
			// The pinned query takes the place of a stashed query of the same text, such as an inactive not(type:mesh) for type:mesh
			auto MatchesNew = [&ContainsQuery, &New](const FString& Query)
			{
				return ContainsQuery(MakeArrayView(&New, 1), Query);
			};
			StashedUserSearch->InactiveQueries.RemoveAll(MatchesNew);
			StashedUserSearch->Queries.RemoveAll(MatchesNew);
			StashedUserSearch->Queries.Add(New);
		}
		// SetPinnedQueries saved the settings before this change of the search which they save
		SaveSettings();
	}
}

TSharedRef<SWidget> SNavigableContentView::MakePinnedFilterMenu()
{
	const TWeakPtr<SNavigableContentView> WeakView = SharedThis(this);
	return Search->MakeFilterMenu(
		[WeakView]()
		{
			const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
			return PinnedView ? TArray<FString>(PinnedView->GetPinnedQueries()) : TArray<FString>();
		},
		[WeakView](TConstArrayView<FString> Queries)
		{
			if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin())
			{
				PinnedView->SetPinnedFiltersFromMenu(Queries);
			}
		});
}

void SNavigableContentView::SetPinnedFiltersFromMenu(TConstArrayView<FString> Queries)
{
	TArray<FString> ShowingQueries;
	for (const FString& Query : Queries)
	{
		bool bHidesRows = false;
		if (Search->GetQueryText(Query, &bHidesRows) && !bHidesRows)
		{
			ShowingQueries.Add(Query);
		}
	}
	SetPinnedFilters(ShowingQueries);
}

bool SNavigableContentView::ShowsAllFolder() const
{
	return bShowAllFolder;
}

const TArray<UE::Editor::DataStorage::RowHandle>& SNavigableContentView::GetCurrentFolders() const
{
	return CurrentFolders;
}

void SNavigableContentView::SetActiveCollection(const FCollectionRef& Collection)
{
	const bool bIsAlreadyActive = ActiveCollection.IsSet() && ActiveCollection.GetValue() == Collection;
	if (!Hierarchy.IsSet() || IsPalette() || !Collection.IsValid() || bIsAlreadyActive)
	{
		return;
	}
	SaveSelectionInHistory();
	bSelectionIsOfCollection = true;
	UnbindCollectionEvents();
	ActiveCollection = Collection;
	ActiveDynamicQuery.Reset();
	CollectionSearchQueries.Reset();
	BindCollectionEvents();
	// The current entry of the navigation history keeps its locations, so Back and the next view go to them
	CurrentPath.Reset();
	CurrentFolders.Reset();
	ClearSelection();
	SelectRowsOnNextTick({});
	ApplyActiveCollection();
	UpdateViewsForCurrentPath();
	OnActiveCollectionChanged.Broadcast();
}

void SNavigableContentView::ReturnFromActiveCollection()
{
	if (!ActiveCollection.IsSet())
	{
		return;
	}
	TArray<UE::Editor::DataStorage::RowHandle> Locations = NavigationHistory.IsValidIndex(HistoryIndex) ? ResolveHistoryFolders(HistoryIndex) : TArray<UE::Editor::DataStorage::RowHandle>();
	if (Locations.IsEmpty())
	{
		Locations = { RootLocation };
	}
	NavigateToFolders(MoveTemp(Locations));
}

const TOptional<FCollectionRef>& SNavigableContentView::GetActiveCollection() const
{
	return ActiveCollection;
}

FString SNavigableContentView::MakeDynamicCollectionQuery() const
{
	// Leaves out the active pills and the pinned filters, as the Content Browser saves no filter of its filter bar in a search, and
	// ApplyActiveCollection keeps the pinned filters apart from the search of a collection
	const FString BadgeQueries = Search->JoinSearchBadgeQueries(GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ true));
	TArray<FString> Words = { BadgeQueries, Search->GetFilteringSearchText() };
	Words.RemoveAll([](const FString& Word) { return Word.TrimStartAndEnd().IsEmpty(); });
	const FString Query = FString::Join(Words, TEXT(" "));
	// The old Content Browser reads a saved search with the same filter, which stops the editor on a word of NAME_SIZE characters, and
	// an empty query turns off the save entries
	return TedsContentBrowser::Private::FRowTextSearch::IsReadableSearchText(Query) ? Query : FString();
}

void SNavigableContentView::ApplyActiveCollection()
{
	if (!ActiveCollection.IsSet())
	{
		return;
	}
	const FCollectionRef& Collection = ActiveCollection.GetValue();
	ECollectionStorageMode::Type StorageMode = ECollectionStorageMode::Static;
	Collection.Container->GetCollectionStorageMode(Collection.Name, Collection.Type, StorageMode);
	if (StorageMode == ECollectionStorageMode::Static)
	{
		ActiveDynamicQuery.Reset();
		CollectionSearchQueries.Reset();
		RestoreUserSearch();
		return;
	}
	FString SavedQuery;
	Collection.Container->GetDynamicQueryText(Collection.Name, Collection.Type, SavedQuery);
	// A change of the collection which keeps its saved search, such as a new color, keeps the edits of the user to the search box. The
	// content source can convert the same saved search to another text later, such as after the scan of its items
	if (ActiveDynamicQuery.IsSet() && ActiveDynamicQuery->Equals(SavedQuery, ESearchCase::CaseSensitive))
	{
		return;
	}
	ActiveDynamicQuery = SavedQuery;
	const FString QueryText = ContentSource->GetSearchTextOfCollection(Collection).Get(SavedQuery);
	// The search of the user is kept aside only once, so a change from one active dynamic collection to another still gives it back, as in
	// SContentBrowser::SourcesChanged
	if (!StashedUserSearch.IsSet())
	{
		StashedUserSearch = FUserSearch{
			.Text = Search->GetSearchText().ToString(),
			.bIsTyping = Search->IsTyping(),
			.Queries = Search->GetSearchBadgeQueries(),
			.InactiveQueries = Search->GetInactiveSearchBadgeQueries() };
	}
	// The search goes in as if the user typed it, so each query of the content source becomes a badge. It goes in with no other badge
	// first, so a search saved from the collection keeps a query of the collection which a pinned filter also holds
	TArray<FString> PinnedBadgeQueries = Search->GetSearchBadgeQueries();
	TArray<FString> InactivePinnedBadgeQueries = Search->GetInactiveSearchBadgeQueries();
	Search->SetSearchBadges({}, {});
	Search->CommitSearchText(FText::FromString(QueryText));
	const TArray<FString> CollectionBadgeQueries = Search->GetSearchBadgeQueries();
	CollectionSearchQueries.Reset();
	for (const FString& Query : CollectionBadgeQueries)
	{
		CollectionSearchQueries.Add(Search->GetQueryText(Query).Get(Query));
	}
	// The pinned filters and the pills of the Filters panel keep their state, as SContentBrowser keeps its filter bar for a dynamic
	// collection. A badge of the collection replaces the pinned badge of its query
	auto IsLeftOut = [this](const FString& Query) { return !IsQueryPinned(Query) || IsCollectionSearchQuery(Query); };
	PinnedBadgeQueries.RemoveAll(IsLeftOut);
	InactivePinnedBadgeQueries.RemoveAll(IsLeftOut);
	PinnedBadgeQueries.Append(CollectionBadgeQueries);
	Search->SetSearchBadges(PinnedBadgeQueries, InactivePinnedBadgeQueries);
}

bool SNavigableContentView::IsCollectionSearchQuery(FStringView Query) const
{
	const FString QueryText = Search->GetQueryText(Query).Get(FString(Query));
	return CollectionSearchQueries.ContainsByPredicate([&QueryText](const FString& CollectionQuery) { return CollectionQuery.Equals(QueryText, ESearchCase::IgnoreCase); });
}

void SNavigableContentView::RestoreUserSearch()
{
	if (!StashedUserSearch.IsSet())
	{
		return;
	}
	const FUserSearch UserSearch = MoveTemp(StashedUserSearch.GetValue());
	StashedUserSearch.Reset();
	Search->SetSearchBadges(UserSearch.Queries, UserSearch.InactiveQueries);
	// A committed text filters with its trailing words, which a typed text leaves out until the user finishes them
	if (UserSearch.bIsTyping)
	{
		Search->SetSearchText(FText::FromString(UserSearch.Text));
	}
	else
	{
		Search->CommitSearchText(FText::FromString(UserSearch.Text));
	}
}

bool SNavigableContentView::SearchesAllItems() const
{
	return Hierarchy.IsSet() && (ActiveCollection.IsSet() || IsPalette());
}

bool SNavigableContentView::IsStaticCollectionActive() const
{
	if (!ActiveCollection.IsSet())
	{
		return false;
	}
	ECollectionStorageMode::Type StorageMode = ECollectionStorageMode::Static;
	return ActiveCollection->Container->GetCollectionStorageMode(ActiveCollection->Name, ActiveCollection->Type, StorageMode)
		&& StorageMode == ECollectionStorageMode::Static;
}

ECollectionRecursionFlags::Flags SNavigableContentView::GetActiveCollectionRecursionMode() const
{
	return Hierarchy.IsSet() && bShowFolders ? ECollectionRecursionFlags::Self : ECollectionRecursionFlags::SelfAndChildren;
}

void SNavigableContentView::ClearActiveCollection()
{
	if (!ActiveCollection.IsSet())
	{
		return;
	}
	UnbindCollectionEvents();
	ActiveCollection.Reset();
	ActiveDynamicQuery.Reset();
	CollectionSearchQueries.Reset();
	RestoreUserSearch();
	OnActiveCollectionChanged.Broadcast();
}

void SNavigableContentView::BindCollectionEvents()
{
	if (!ActiveCollection.IsSet())
	{
		return;
	}
	ICollectionContainer& Container = *ActiveCollection->Container;
	auto IsActive = [this](const ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection)
	{
		return ActiveCollection.IsSet() && ActiveCollection->Container.Get() == &ChangedContainer
			&& ActiveCollection->Name == Collection.Name && ActiveCollection->Type == Collection.Type;
	};
	// The items of a child collection show too while GetActiveCollectionRecursionMode lists the children
	auto ShowsItemsOf = [this, IsActive](const ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection)
	{
		return IsActive(ChangedContainer, Collection) || (ActiveCollection.IsSet()
			&& (GetActiveCollectionRecursionMode() & ECollectionRecursionFlags::Children)
			&& TedsContentBrowser::Private::Collections::IsSelfOrChild(ActiveCollection.GetValue(), ChangedContainer, Collection));
	};
	auto ApplyContents = [this]()
	{
		// A dynamic collection shows the results of the search box, which ApplyActiveCollection changes only for a new saved search
		const bool bWasDynamic = ActiveDynamicQuery.IsSet();
		ApplyActiveCollection();
		if (!bWasDynamic || !ActiveDynamicQuery.IsSet())
		{
			UpdateShownRowsKeepingSelection();
		}
	};
	// A collection file changed on disk can name a new parent, which takes a shown child out of the active collection before this event
	Container.OnCollectionUpdated().AddSPLambda(this, [this, ShowsItemsOf, ApplyContents](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection)
	{
		const bool bWasShown = ActiveCollection.IsSet() && ActiveCollection->Container.Get() == &ChangedContainer && ListedCollections.Contains(Collection);
		if (bWasShown || ShowsItemsOf(ChangedContainer, Collection))
		{
			ApplyContents();
		}
	});
	// A collection file found on disk can be a child with items
	Container.OnCollectionCreated().AddSPLambda(this, [this, ApplyContents](ICollectionContainer&, const FCollectionNameType&)
	{
		if (GetActiveCollectionRecursionMode() & ECollectionRecursionFlags::Children)
		{
			ApplyContents();
		}
	});
	Container.OnAssetsAddedToCollection().AddSPLambda(this, [ShowsItemsOf, ApplyContents](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection, TConstArrayView<FSoftObjectPath>)
	{
		if (ShowsItemsOf(ChangedContainer, Collection))
		{
			ApplyContents();
		}
	});
	Container.OnAssetsRemovedFromCollection().AddSPLambda(this, [ShowsItemsOf, ApplyContents](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection, TConstArrayView<FSoftObjectPath>)
	{
		if (ShowsItemsOf(ChangedContainer, Collection))
		{
			ApplyContents();
		}
	});
	// A child collection which moves in or out of the active collection adds or removes its items, so the view tests both parents
	Container.OnCollectionReparented().AddSPLambda(this, [ShowsItemsOf, ApplyContents](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection,
		const TOptional<FCollectionNameType>& OldParent, const TOptional<FCollectionNameType>& NewParent)
	{
		if ((OldParent.IsSet() && ShowsItemsOf(ChangedContainer, OldParent.GetValue())) || (NewParent.IsSet() && ShowsItemsOf(ChangedContainer, NewParent.GetValue())))
		{
			ApplyContents();
		}
	});
	Container.OnCollectionRenamed().AddSPLambda(this, [this, IsActive](ICollectionContainer& ChangedContainer, const FCollectionNameType& OldCollection, const FCollectionNameType& NewCollection)
	{
		if (IsActive(ChangedContainer, OldCollection))
		{
			ActiveCollection = FCollectionRef(ActiveCollection->Container, NewCollection);
			OnActiveCollectionChanged.Broadcast();
		}
	});
	// A destroyed collection has no parent to test, so any destroyed collection reads the items again while the children show
	Container.OnCollectionDestroyed().AddSPLambda(this, [this, IsActive, ApplyContents](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection)
	{
		if (IsActive(ChangedContainer, Collection))
		{
			ReturnFromActiveCollection();
		}
		else if (GetActiveCollectionRecursionMode() & ECollectionRecursionFlags::Children)
		{
			ApplyContents();
		}
	});
	FCollectionManagerModule::GetModule().Get().OnCollectionContainerDestroyed().AddSPLambda(this, [this](const TSharedRef<ICollectionContainer>& DestroyedContainer)
	{
		if (ActiveCollection.IsSet() && ActiveCollection->Container == DestroyedContainer)
		{
			ReturnFromActiveCollection();
		}
	});
}

void SNavigableContentView::UnbindCollectionEvents()
{
	if (!ActiveCollection.IsSet())
	{
		return;
	}
	ICollectionContainer& Container = *ActiveCollection->Container;
	// The collection manager can shut down before a Content Browser tab
	if (FCollectionManagerModule::IsModuleAvailable())
	{
		FCollectionManagerModule::GetModule().Get().OnCollectionContainerDestroyed().RemoveAll(this);
	}
	Container.OnCollectionUpdated().RemoveAll(this);
	Container.OnCollectionCreated().RemoveAll(this);
	Container.OnAssetsAddedToCollection().RemoveAll(this);
	Container.OnAssetsRemovedFromCollection().RemoveAll(this);
	Container.OnCollectionReparented().RemoveAll(this);
	Container.OnCollectionRenamed().RemoveAll(this);
	Container.OnCollectionDestroyed().RemoveAll(this);
}

FSlateColor SNavigableContentView::GetNavigableRowColor() const
{
	return Hierarchy.IsSet() ? Hierarchy->NavigableRowColor : FSlateColor::UseForeground();
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::GetSelectedRows() const
{
	TArray<UE::Editor::DataStorage::RowHandle> SelectedRows;
	if (TableViewer)
	{
		TableViewer->ForEachSelectedRow([&SelectedRows](UE::Editor::DataStorage::RowHandle Row)
		{
			SelectedRows.Add(Row);
		});
	}
	return SelectedRows;
}

bool SNavigableContentView::IsSelected(UE::Editor::DataStorage::RowHandle Row) const
{
	return TableViewer && TableViewer->IsSelected(Row);
}

void SNavigableContentView::ClearSelection()
{
	if (TableViewer)
	{
		TableViewer->ClearSelection();
	}
}

FReply SNavigableContentView::OnMouseWheel(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent)
{
	// The table viewer scrolls on a wheel without Ctrl only, so a Ctrl+wheel over it comes here
	if (bShowViewSettings
		&& MouseEvent.IsControlDown()
		&& MouseEvent.GetWheelDelta() != 0.f
		&& TableViewerBox.IsValid()
		&& TableViewerBox->GetTickSpaceGeometry().IsUnderLocation(MouseEvent.GetScreenSpacePosition()))
	{
		ZoomThumbnails(MouseEvent.GetWheelDelta() > 0.f ? 1 : -1, MouseEvent.IsShiftDown());
		return FReply::Handled();
	}
	return SCompoundWidget::OnMouseWheel(MyGeometry, MouseEvent);
}

TSharedRef<TedsContentBrowser::Private::FContentSourceSearch> SNavigableContentView::GetSearch() const
{
	return Search.ToSharedRef();
}

void SNavigableContentView::FindColumnSearchersAndNameSorter()
{
	using namespace UE::Editor::DataStorage;

	IUiProvider* StorageUi = GetMutableDataStorageFeature<IUiProvider>(UiFeatureName);
	if (!StorageUi)
	{
		return;
	}
	const RowHandle CellPurposeRow = StorageUi->FindPurpose(CellWidgetPurpose);
	for (const UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams& Column : Columns)
	{
		if (!Column.Type.IsValid())
		{
			continue;
		}
		TArray<TWeakObjectPtr<const UScriptStruct>> ColumnTypes = { Column.Type };
		// The first constructor only, as the table viewer picks one cell constructor for each column
		StorageUi->CreateWidgetConstructors(
			CellPurposeRow,
			IUiProvider::EMatchApproach::LongestMatch,
			ColumnTypes,
			FMetaDataView(),
			[this, StorageUi, &Column](IUiProvider::FWidgetConstructorPtr Constructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
			{
				TArray<TSharedPtr<const FColumnSearcherInterface>> Searchers = Constructor->ConstructColumnSearchers(Storage, StorageUi, FMetaDataView());
				if (Column.Type == NameColumn)
				{
					NameSearchers = Searchers;
					const TArray<TSharedPtr<const FColumnSorterInterface>> Sorters = Constructor->ConstructColumnSorters(Storage, StorageUi, FMetaDataView());
					NameSorter = Sorters.IsEmpty() ? nullptr : Sorters[0];
				}
				// The header of a column shows the display name of its column type, so a key of the search text names a column as its
				// header shows it
				ColumnTypesBySearchKey.FindOrAdd(FName(Column.Type->GetDisplayNameText().ToString())).Add(Column.Type);
				ColumnSearchersByType.Add(Column.Type, MoveTemp(Searchers));
				return false;
			});
	}
}

TedsContentBrowser::Private::FContentSourceRowTree SNavigableContentView::GetRowTree() const
{
	check(Hierarchy.IsSet());
	return { .Storage = *Storage, .Hierarchy = *Hierarchy, .RootLocation = RootLocation, .NameSearchers = NameSearchers, .ExtraItemLocations = &ExtraItemLocations };
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::UpdateExtraItemLocations(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
{
	using namespace UE::Editor::DataStorage;

	if (!Hierarchy.IsSet() || !Hierarchy->FindExtraItems)
	{
		return {};
	}
	TMap<RowHandle, RowHandle> Locations;
	if (ChangedItems.IsEmpty())
	{
		Locations = GetRowTree().FindExtraItemLocations(RootLocation);
	}
	else
	{
		using FRowTree = TedsContentBrowser::Private::FContentSourceRowTree;
		const FRowTree OldTree = GetRowTree();
		// Returns true for a location which the walk from RootLocation reaches in Tree: each row of its path below RootLocation is navigable
		auto IsReachedIn = [this](const FRowTree& Tree, RowHandle Location)
		{
			const TArray<RowHandle> Path = Tree.BuildPathFromRoot(Location);
			return !Path.IsEmpty() && Algo::AllOf(MakeArrayView(Path).RightChop(1), [this](RowHandle Row) { return IsNavigableRow(Row); });
		};
		// The content source passes each changed item with its location, so the view asks again only the locations in ChangedItems
		TArray<RowHandle> ChangedLocations;
		// A removed row, or a row on the path of an extra item which left RootLocation or stopped being navigable, takes extra items away
		bool bCanLoseItems = false;
		for (const RowHandle Row : ChangedItems)
		{
			if (Row == RootLocation || (IsNavigableRow(Row) && !BuildPathFromRoot(Row).IsEmpty()))
			{
				ChangedLocations.AddUnique(Row);
			}
			// A moved extra item can name only its new location, so its old location is asked again too
			const RowHandle* OldLocation = ExtraItemLocations.Find(Row);
			if (OldLocation)
			{
				ChangedLocations.AddUnique(*OldLocation);
			}
			const bool bIsOnItemPath = ExtraItemPathRows.Contains(Row);
			bCanLoseItems |= (OldLocation || bIsOnItemPath) && (!Storage->IsRowAssigned(Row) || (bIsOnItemPath && !IsReachedIn(OldTree, Row)));
		}
		if (ChangedLocations.IsEmpty() && !bCanLoseItems)
		{
			return {};
		}
		Locations = ExtraItemLocations;
		// The items of every changed location go before the walks below, so an item which moved between two of them takes its new
		// location. Each navigable item takes its own items with it
		TArray<RowHandle> RemovedItems;
		TArray<RowHandle> PendingLocations = ChangedLocations;
		TSet<RowHandle> EmptiedLocations;
		while (!PendingLocations.IsEmpty())
		{
			const RowHandle PendingLocation = PendingLocations.Pop(EAllowShrinking::No);
			bool bIsAlreadyEmptied = false;
			EmptiedLocations.Add(PendingLocation, &bIsAlreadyEmptied);
			const TArray<RowHandle>* OldItems = bIsAlreadyEmptied ? nullptr : ExtraItemsByLocation.Find(PendingLocation);
			for (const RowHandle Item : OldItems ? *OldItems : TArray<RowHandle>())
			{
				Locations.Remove(Item);
				RemovedItems.Add(Item);
				PendingLocations.Add(Item);
			}
		}
		for (const RowHandle Row : ChangedLocations)
		{
			// A removed location lists nothing. An extra item which its location no longer lists went with the items of that location,
			// unless it moved into NavigationHierarchy, where its own items stay
			const bool bIsDroppedItem = ExtraItemLocations.Contains(Row) && !Locations.Contains(Row)
				&& Storage->GetRelationObject(Hierarchy->NavigationHierarchy, Row) == InvalidRowHandle;
			if (!Storage->IsRowAssigned(Row) || bIsDroppedItem)
			{
				continue;
			}
			TMap<RowHandle, RowHandle> FoundLocations;
			if (ExtraItemPathRows.Contains(Row))
			{
				// The record holds the extra items of the other locations below Row, so only Row is asked, and each navigable item is
				// walked down
				for (const RowHandle Item : Hierarchy->FindExtraItems(Row))
				{
					if (Storage->IsRowAvailable(Item) && !FoundLocations.Contains(Item))
					{
						FoundLocations.Add(Item, Row);
						if (IsNavigableRow(Item))
						{
							FoundLocations.Append(OldTree.FindExtraItemLocations(Item));
						}
					}
				}
			}
			else
			{
				// The record holds no extra item below Row, such as for a location which moved below RootLocation, so the walk goes down
				// each location below it
				FoundLocations = OldTree.FindExtraItemLocations(Row);
			}
			for (const TPair<RowHandle, RowHandle>& ItemLocation : FoundLocations)
			{
				// An item which another location lists keeps that location, as in FindExtraItemLocations
				if (!Locations.Contains(ItemLocation.Key))
				{
					Locations.Add(ItemLocation.Key, ItemLocation.Value);
				}
			}
		}
		// An extra item which its location no longer lists can hold the location of other extra items below it
		bCanLoseItems |= Algo::AnyOf(RemovedItems, [&Locations](RowHandle Item) { return !Locations.Contains(Item); });
		if (bCanLoseItems)
		{
			// Each extra item which is gone, or whose location the walk from RootLocation no longer reaches, goes
			const FRowTree Tree = { .Storage = *Storage, .Hierarchy = *Hierarchy, .RootLocation = RootLocation, .NameSearchers = NameSearchers,
				.ExtraItemLocations = &Locations };
			for (bool bHasRemovedItems = true; bHasRemovedItems;)
			{
				bHasRemovedItems = false;
				// The items of one location share its result, which a removal changes, so each pass tests the locations again
				TMap<RowHandle, bool> IsReachedByLocation;
				for (TMap<RowHandle, RowHandle>::TIterator It = Locations.CreateIterator(); It; ++It)
				{
					const bool* bCachedIsReached = IsReachedByLocation.Find(It.Value());
					const bool bIsReached = bCachedIsReached ? *bCachedIsReached : IsReachedByLocation.Add(It.Value(), IsReachedIn(Tree, It.Value()));
					if (!Storage->IsRowAssigned(It.Key()) || !bIsReached)
					{
						It.RemoveCurrent();
						bHasRemovedItems = true;
					}
				}
			}
		}
	}
	TArray<RowHandle> MovedItems;
	if (!Locations.OrderIndependentCompareEqual(ExtraItemLocations))
	{
		for (const TPair<RowHandle, RowHandle>& ItemLocation : Locations)
		{
			const RowHandle* OldLocation = ExtraItemLocations.Find(ItemLocation.Key);
			if (!OldLocation || *OldLocation != ItemLocation.Value)
			{
				MovedItems.Add(ItemLocation.Key);
			}
		}
		for (const TPair<RowHandle, RowHandle>& ItemLocation : ExtraItemLocations)
		{
			if (!Locations.Contains(ItemLocation.Key))
			{
				MovedItems.Add(ItemLocation.Key);
			}
		}
		ExtraItemLocations = MoveTemp(Locations);
		ExtraItemsByLocation.Reset();
		for (const TPair<RowHandle, RowHandle>& ItemLocation : ExtraItemLocations)
		{
			ExtraItemsByLocation.FindOrAdd(ItemLocation.Value).Add(ItemLocation.Key);
		}
	}
	// A location which moved keeps its extra items and names itself, so the rows of the paths are read again when a row of a path changes
	const bool bCanMovePaths = !MovedItems.IsEmpty() || ChangedItems.IsEmpty()
		|| Algo::AnyOf(ChangedItems, [this](RowHandle Row) { return ExtraItemPathRows.Contains(Row); });
	if (bCanMovePaths)
	{
		ExtraItemPathRows.Reset();
		const TedsContentBrowser::Private::FContentSourceRowTree Tree = GetRowTree();
		for (const TPair<RowHandle, TArray<RowHandle>>& LocationItems : ExtraItemsByLocation)
		{
			ExtraItemPathRows.Append(Tree.BuildPathFromRoot(LocationItems.Key));
		}
	}
	return MovedItems;
}

FString SNavigableContentView::GetItemName(UE::Editor::DataStorage::RowHandle Row) const
{
	return TedsContentBrowser::Private::ReadCellText(*Storage, NameSearchers, Row);
}

TArray<SNavigableContentView::FColumnText> SNavigableContentView::GetColumnTexts(UE::Editor::DataStorage::RowHandle Row) const
{
	TArray<FColumnText> ColumnTexts;
	for (const UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams& Column : Columns)
	{
		if (!Column.Type.IsValid() || Column.Type == NameColumn)
		{
			continue;
		}
		const TArray<TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>>* Searchers = ColumnSearchersByType.Find(Column.Type);
		ColumnTexts.Add({
			.Id = FName(Column.Type->GetPathName()),
			.Label = Column.Type->GetDisplayNameText(),
			.Value = Searchers ? TedsContentBrowser::Private::ReadCellText(*Storage, *Searchers, Row) : FString() });
	}
	return ColumnTexts;
}

TOptional<uint32> SNavigableContentView::FindSearchedFolderWordMask(UE::Editor::DataStorage::RowHandle Folder,
	const TedsContentBrowser::Private::FRowTextSearch& TextSearch) const
{
	// The masks go with the search text which made them
	const bool bIsFrozen = bAreSearchedFolderPathsFrozen;
	if (bIsFrozen && MaskedTextSearch == &TextSearch)
	{
		if (const uint32* Known = SearchedFolderWordMasks.Find(Folder))
		{
			return *Known;
		}
	}
	// The path of the folder, as GetSearchedItemPath gives it to a row below it. A row below no root gives no path, which no word matches
	const TOptional<FString> FolderPath = FindSearchedFolderPath(Folder, 0);
	if (!FolderPath.IsSet())
	{
		return {};
	}
	const uint32 Mask = TextSearch.FindPlainWords(FolderPath.GetValue());
	if (!bIsFrozen)
	{
		FWriteScopeLock WriteLock(SearchedFolderPathsLock);
		if (MaskedTextSearch != &TextSearch)
		{
			SearchedFolderWordMasks.Reset();
			MaskedTextSearch = &TextSearch;
		}
		SearchedFolderWordMasks.Add(Folder, Mask);
	}
	return Mask;
}

FString SNavigableContentView::GetSearchedItemPath(UE::Editor::DataStorage::RowHandle Row, const FString& RowName) const
{
	using namespace UE::Editor::DataStorage;

	if (!Hierarchy.IsSet())
	{
		return FString();
	}
	if (Row == RootLocation)
	{
		return TEXT("/");
	}
	// As GetItemPath: the names below RootLocation, which the folders above Row give once for all their rows
	const TOptional<FString> FolderPath = FindSearchedFolderPath(GetParentRow(Row), 0);
	return FolderPath.IsSet() ? FolderPath.GetValue() + TEXT('/') + RowName : FString();
}

TOptional<FString> SNavigableContentView::FindSearchedFolderPath(UE::Editor::DataStorage::RowHandle Folder, int32 Depth) const
{
	using namespace UE::Editor::DataStorage;

	// CacheSearchedFolderPaths added the folders of the rows which the workers read, and nothing writes until it runs again, so the
	// workers read with no lock. A folder which it missed gets its path with no cache
	const bool bIsFrozen = bAreSearchedFolderPathsFrozen;
	if (bIsFrozen)
	{
		if (const TOptional<FString>* Known = SearchedFolderPaths.Find(Folder))
		{
			return *Known;
		}
	}
	else
	{
		// The search reads the paths on worker threads too
		FReadScopeLock ReadLock(SearchedFolderPathsLock);
		if (const TOptional<FString>* Known = SearchedFolderPaths.Find(Folder))
		{
			return *Known;
		}
	}
	TOptional<FString> Path;
	if (Folder == RootLocation)
	{
		Path = FString();
	}
	// A folder above an item, such as a row inside an asset, gives no path, as GetItemPath
	else if (Folder != InvalidRowHandle && Depth < TedsContentBrowser::Private::MaxPathDepth && IsNavigableRow(Folder))
	{
		const TOptional<FString> ParentPath = FindSearchedFolderPath(GetParentRow(Folder), Depth + 1);
		if (ParentPath.IsSet())
		{
			Path = ParentPath.GetValue() + TEXT('/') + GetItemName(Folder);
		}
	}
	if (!bIsFrozen)
	{
		FWriteScopeLock WriteLock(SearchedFolderPathsLock);
		SearchedFolderPaths.Add(Folder, Path);
	}
	return Path;
}

FString SNavigableContentView::GetItemPath(UE::Editor::DataStorage::RowHandle Row) const
{
	using namespace UE::Editor::DataStorage;

	const TArray<RowHandle> Path = Hierarchy.IsSet() ? BuildPathFromRoot(Row) : TArray<RowHandle>();
	if (Path.IsEmpty())
	{
		return FString();
	}
	if (Path.Num() == 1)
	{
		return TEXT("/");
	}
	TStringBuilder<256> PathText;
	for (int32 Index = 1; Index < Path.Num(); ++Index)
	{
		if (Index < Path.Num() - 1 && !IsNavigableRow(Path[Index]))
		{
			return FString();
		}
		PathText << TEXT('/') << GetItemName(Path[Index]);
	}
	return FString(PathText);
}

void SNavigableContentView::StartEditingPath()
{
	if (Hierarchy.IsSet() && !CurrentPath.IsEmpty())
	{
		OnEditPathRequested.Broadcast();
	}
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::GetHistoryFolders() const
{
	TArray<UE::Editor::DataStorage::RowHandle> Folders;
	for (int32 Index = NavigationHistory.Num() - 1; Index >= 0; --Index)
	{
		const TArray<UE::Editor::DataStorage::RowHandle> EntryFolders = ResolveHistoryFolders(Index);
		if (!EntryFolders.IsEmpty())
		{
			Folders.AddUnique(EntryFolders[0]);
		}
	}
	return Folders;
}

void SNavigableContentView::NavigateToPath(FStringView Path)
{
	using namespace UE::Editor::DataStorage;

	if (!Hierarchy.IsSet())
	{
		return;
	}
	// A path with a final '/' names the location before it, as the copied path of a location
	const bool bNamesLocation = Path.Len() > 1 && Path.EndsWith(TEXT('/'));
	if (bNamesLocation)
	{
		Path.LeftChopInline(1);
	}
	// One walk for the locations and the items, as a name of the same case goes before a name of another case, of either kind
	const TArray<RowHandle> MatchedRows = FindRowsByPath(Path, bNamesLocation ? TedsContentBrowser::Private::EChildRowKind::Folder
		: TedsContentBrowser::Private::EChildRowKind::FolderFirst);
	if (MatchedRows.Num() == 1 && MatchedRows[0] == RootLocation)
	{
		BrowseToRows({ RootLocation });
		return;
	}
	const TArray<RowHandle> Locations = MatchedRows.FilterByPredicate([this](RowHandle Row) { return IsNavigableRow(Row); });
	if (const RowHandle Location = PickListedRow(Locations); Location != InvalidRowHandle)
	{
		BrowseToRows({ Location });
		return;
	}
	if (const TArray<RowHandle> Items = MatchedRows.FilterByPredicate([this](RowHandle Row) { return !IsNavigableRow(Row) && IsListedAndNotExcluded(Row); }); !Items.IsEmpty())
	{
		BrowseToRows(Items);
		return;
	}
	// The view lists no row at Path when the location at Path is hidden, and NavigateToFolders then goes to the deepest location above it.
	// A location which the content source excludes stays out of reach, as in BrowseToRows
	const RowHandle* HiddenLocation = Locations.FindByPredicate([this](RowHandle Row) { return !(ExcludedItems && ExcludedItems(Row)); });
	if (HiddenLocation)
	{
		NavigateToFolders({ *HiddenLocation });
	}
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::FindItemsByPathKey(TConstArrayView<FString> Keys) const
{
	if (!Hierarchy.IsSet())
	{
		return {};
	}
	return GetRowTree().FindItemsByPathKey(Keys);
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::FindLocationByPath(FStringView Path) const
{
	using namespace UE::Editor::DataStorage;

	const TArray<RowHandle> MatchedRows = FindRowsByPath(Path, TedsContentBrowser::Private::EChildRowKind::Folder);
	if (MatchedRows.Num() == 1 && MatchedRows[0] == RootLocation)
	{
		return RootLocation;
	}
	return PickListedRow(MatchedRows);
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::AddLocationsOfSamePaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Locations) const
{
	using namespace UE::Editor::DataStorage;

	TArray<RowHandle> AllLocations;
	for (const RowHandle Location : Locations)
	{
		AllLocations.AddUnique(Location);
		if (Location == RootLocation || !Hierarchy.IsSet())
		{
			continue;
		}
		// FindRowsByPath also finds a location with another case, which is another location in a content source with case-sensitive names
		const FString Path = GetItemPath(Location);
		for (const RowHandle PathRow : FindRowsByPath(Path, TedsContentBrowser::Private::EChildRowKind::Folder))
		{
			if (IsListedLocation(PathRow) && GetItemPath(PathRow).Equals(Path, ESearchCase::CaseSensitive))
			{
				AllLocations.AddUnique(PathRow);
			}
		}
	}
	return AllLocations;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::FindRowsByPath(FStringView Path, TedsContentBrowser::Private::EChildRowKind LastNameKind) const
{
	using namespace UE::Editor::DataStorage;
	using TedsContentBrowser::Private::EChildRowKind;

	if (!Hierarchy.IsSet() || !Path.StartsWith(TEXT('/')) || !Storage->IsRowAssigned(RootLocation))
	{
		return {};
	}
	if (Path == TEXTVIEW("/"))
	{
		return { RootLocation };
	}
	TArray<FString> PathLabels;
	FString(Path.RightChop(1)).ParseIntoArray(PathLabels, TEXT("/"), /*InCullEmpty=*/ false);
	// Two locations of one name in one location, such as a child and an extra item, hold their own rows, so each name of the path can
	// match several rows
	TArray<RowHandle> MatchedRows = { RootLocation };
	for (int32 LabelIndex = 0; LabelIndex < PathLabels.Num() && !MatchedRows.IsEmpty(); ++LabelIndex)
	{
		const bool bIsFollowedBySlash = LabelIndex < PathLabels.Num() - 1;
		MatchedRows = FindChildRowsByName(MatchedRows, PathLabels[LabelIndex], bIsFollowedBySlash ? EChildRowKind::Folder : LastNameKind);
	}
	return MatchedRows;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::FindListedItemsByPath(FStringView Path) const
{
	return FindRowsByPath(Path, TedsContentBrowser::Private::EChildRowKind::Item).FilterByPredicate([this](UE::Editor::DataStorage::RowHandle Row)
	{
		return IsListedAndNotExcluded(Row);
	});
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::PickListedRow(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const
{
	return Hierarchy.IsSet() ? GetRowTree().PickListedRow(Rows, ExcludedItems, QueryDescription) : UE::Editor::DataStorage::InvalidRowHandle;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::FindChildRowsByName(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, const FString& Name, TedsContentBrowser::Private::EChildRowKind Kind) const
{
	return GetRowTree().FindChildRowsByName(Rows, Name, Kind);
}

void SNavigableContentView::BrowseToRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
{
	using namespace UE::Editor::DataStorage;

	if (!Hierarchy.IsSet())
	{
		return;
	}
	TArray<RowHandle> Items;
	for (const RowHandle Row : Rows)
	{
		if (!Storage->IsRowAssigned(Row) || BuildPathFromRoot(Row).IsEmpty())
		{
			continue;
		}
		if (Row == RootLocation || IsListedLocation(Row))
		{
			NavigateTo(Row);
			return;
		}
		if (IsListedAndNotExcluded(Row))
		{
			Items.Add(Row);
		}
	}
	if (Items.IsEmpty())
	{
		return;
	}
	// The items of one path can sit in two locations of that path, such as a child and an extra location of one name
	TArray<RowHandle> Locations;
	for (const RowHandle Item : Items)
	{
		Locations.AddUnique(GetParentRow(Item));
	}
	TurnOffFiltersHidingRows(Items);
	NavigateToFolders(MoveTemp(Locations));
	SelectRowsOnNextTick(MoveTemp(Items));
}

void SNavigableContentView::TurnOffFiltersHidingRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
{
	// The search of the user comes back first, so the filters turned off below are the ones of the user, not of a dynamic collection
	ClearActiveCollection();
	if (const TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> TextSearch = MakeTextSearch())
	{
		const bool bHidesRow = Algo::AnyOf(Rows, [this, &TextSearch](UE::Editor::DataStorage::RowHandle Row)
		{
			return !TextSearch->Matches(ReadRowSearchText(Row, *TextSearch));
		});
		if (bHidesRow)
		{
			Search->CommitSearchText(FText::GetEmpty());
		}
	}
	for (const UE::Editor::DataStorage::RowHandle Row : Rows)
	{
		Search->TurnOffSearchBadgesHidingRow(Row);
	}
}

FString SNavigableContentView::GetItemPathKey(UE::Editor::DataStorage::RowHandle Row) const
{
	return Hierarchy.IsSet() ? GetRowTree().GetItemPathKey(Row) : FString();
}

TArray<FString> SNavigableContentView::GetItemPaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const
{
	TArray<FString> Paths;
	for (const UE::Editor::DataStorage::RowHandle Row : Rows)
	{
		FString Path = Storage->IsRowAssigned(Row) ? GetItemPath(Row) : FString();
		if (!Path.IsEmpty())
		{
			Paths.Add(MoveTemp(Path));
		}
	}
	return Paths;
}

TArray<FString> SNavigableContentView::GetPathKeysToResolve(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const
{
	using namespace UE::Editor::DataStorage;

	TArray<FString> PathKeys;
	PathKeys.Reserve(Rows.Num());
	// The path keys of Rows, with their case
	TSet<FString, FLocKeySetFuncs> RowsPathKeys;
	for (const RowHandle Row : Rows)
	{
		FString& PathKey = PathKeys.Add_GetRef(GetItemPathKey(Row));
		if (!PathKey.IsEmpty())
		{
			RowsPathKeys.Add(PathKey);
		}
	}
	if (RowsPathKeys.IsEmpty())
	{
		return PathKeys;
	}
	// Each item of the path keys which Rows does not hold makes the key shared, also an item which the view hides, as a refresh can show
	// it. The rows of Rows count apart from the walk, as the view keeps an extra item which the content source no longer gives until its
	// next OnItemsChanged. A row which the content source adds during the walk, such as a module which replaces a virtual module of the
	// same path, counts too, as no data tells it from another item: a menu then opens on nothing, and a new click finds the new row. The
	// one walk for all the path keys runs once at a menu open or a drag start
	const TArray<FString> CountedPathKeys = RowsPathKeys.Array();
	const TSet<RowHandle> RowSet(Rows);
	const TMap<RowHandle, RowHandle> PathExtraItemLocations = FindPathExtraItemLocations(CountedPathKeys);
	TedsContentBrowser::Private::FContentSourceRowTree Tree = GetRowTree();
	Tree.ExtraItemLocations = &PathExtraItemLocations;
	TSet<FString, FLocKeySetFuncs> SharedPathKeys;
	for (const RowHandle Row : Tree.FindItemsByPathKey(CountedPathKeys))
	{
		if (!RowSet.Contains(Row))
		{
			SharedPathKeys.Add(Tree.GetItemPathKey(Row));
		}
	}
	for (FString& PathKey : PathKeys)
	{
		if (SharedPathKeys.Contains(PathKey))
		{
			PathKey.Reset();
		}
	}
	return PathKeys;
}

TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> SNavigableContentView::FindPathExtraItemLocations(TConstArrayView<FString> PathKeys) const
{
	using namespace UE::Editor::DataStorage;

	TMap<RowHandle, RowHandle> PathExtraItemLocations = GetRowTree().FindExtraItemLocationsOnPaths(PathKeys);
	for (TPair<RowHandle, RowHandle>& ItemLocation : PathExtraItemLocations)
	{
		// An extra item which two locations list keeps the location which the view knows, as GetItemPathKey gives, unless the refresh
		// removed that location
		const RowHandle* KnownLocation = ExtraItemLocations.Find(ItemLocation.Key);
		if (KnownLocation && Storage->IsRowAvailable(*KnownLocation))
		{
			ItemLocation.Value = *KnownLocation;
		}
	}
	return PathExtraItemLocations;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::ResolveRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, TConstArrayView<FString> PathKeys) const
{
	using namespace UE::Editor::DataStorage;

	// The number of rows of Rows for each path key with its case, as two items can share a path key, and the path keys with a row which
	// still exists
	TMap<FString, int32, FDefaultSetAllocator, FLocKeyMapFuncs<int32>> PathKeyCounts;
	TSet<FString, FLocKeySetFuncs> PathKeysWithRow;
	TSet<FString, FLocKeySetFuncs> GonePathKeys;
	for (int32 Index = 0; Index < Rows.Num(); ++Index)
	{
		++PathKeyCounts.FindOrAdd(PathKeys[Index]);
		if (Storage->IsRowAvailable(Rows[Index]))
		{
			PathKeysWithRow.Add(PathKeys[Index]);
		}
		else
		{
			GonePathKeys.Add(PathKeys[Index]);
		}
	}
	if (!GonePathKeys.IsEmpty() && !Hierarchy.IsSet())
	{
		return {};
	}
	// The refusals which need no walk come first, as a walk down the gone path keys can read many rows, such as the items of a large
	// selection in one location
	for (int32 Index = 0; Index < Rows.Num(); ++Index)
	{
		if (Storage->IsRowAvailable(Rows[Index]))
		{
			// A row which lives under another path key holds an item which was renamed or moved, and another item can have taken its old path.
			// A live row with an empty path key stays whatever its current path key, as it still holds the item of Rows, and no row of Rows
			// is found again by an empty path key
			if (!PathKeys[Index].IsEmpty() && !GetItemPathKey(Rows[Index]).Equals(PathKeys[Index], ESearchCase::CaseSensitive))
			{
				return {};
			}
		}
		// The root, a row with no path and a row of GetPathKeysToResolve which shares its path key with another item have an empty path
		// key, so their item is gone with their row. The path key is the same for each item of one path, so the rows of a key stand for all
		// its items. While one row of the key still exists, the other items of the key can hold an item which Rows never held
		else if (PathKeys[Index].IsEmpty() || PathKeysWithRow.Contains(PathKeys[Index]))
		{
			return {};
		}
	}
	// The rows of each gone path key which IsListedAndNotExcluded accepts
	TMap<FString, TArray<RowHandle>, FDefaultSetAllocator, FLocKeyMapFuncs<TArray<RowHandle>>> GonePathKeyRows;
	if (!GonePathKeys.IsEmpty())
	{
		const TArray<FString> GonePathKeyArray = GonePathKeys.Array();
		const TMap<RowHandle, RowHandle> PathExtraItemLocations = FindPathExtraItemLocations(GonePathKeyArray);
		TedsContentBrowser::Private::FContentSourceRowTree Tree = GetRowTree();
		Tree.ExtraItemLocations = &PathExtraItemLocations;
		for (const RowHandle Row : Tree.FindItemsByPathKey(GonePathKeyArray))
		{
			if (IsListedAndNotExcluded(Tree, Row))
			{
				GonePathKeyRows.FindOrAdd(Tree.GetItemPathKey(Row)).Add(Row);
			}
		}
	}
	TArray<RowHandle> ResolvedRows;
	TSet<RowHandle> AddedRows;
	TSet<FString, FLocKeySetFuncs> ResolvedPathKeys;
	auto AddResolvedRow = [&ResolvedRows, &AddedRows](RowHandle Row)
	{
		bool bIsAdded = false;
		AddedRows.Add(Row, &bIsAdded);
		if (!bIsAdded)
		{
			ResolvedRows.Add(Row);
		}
	};
	for (int32 Index = 0; Index < Rows.Num(); ++Index)
	{
		if (Storage->IsRowAvailable(Rows[Index]))
		{
			AddResolvedRow(Rows[Index]);
			continue;
		}
		bool bIsResolved = false;
		ResolvedPathKeys.Add(PathKeys[Index], &bIsResolved);
		if (bIsResolved)
		{
			continue;
		}
		// When the number of items differs, the other items of the key can hold an item which Rows never held
		const TArray<RowHandle>* KeyRows = GonePathKeyRows.Find(PathKeys[Index]);
		if (!KeyRows || KeyRows->Num() != PathKeyCounts.FindChecked(PathKeys[Index]))
		{
			return {};
		}
		for (const RowHandle KeyRow : *KeyRows)
		{
			AddResolvedRow(KeyRow);
		}
	}
	return ResolvedRows;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::ResolveHistoryFolders(int32 Index) const
{
	using namespace UE::Editor::DataStorage;

	const FHistoryEntry& Entry = NavigationHistory[Index];
	TArray<RowHandle> Folders;
	for (int32 FolderIndex = 0; FolderIndex < Entry.FolderPaths.Num(); ++FolderIndex)
	{
		const RowHandle Folder = ResolveHistoryFolder(Index, FolderIndex);
		if (Folder != InvalidRowHandle)
		{
			Folders.AddUnique(Folder);
		}
	}
	// The paths of the entry name each location of a path once, as NavigateToFolders goes to all of them
	return AddLocationsOfSamePaths(Folders);
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::ResolveHistoryFolder(int32 Index, int32 FolderIndex) const
{
	using namespace UE::Editor::DataStorage;

	const FHistoryEntry& Entry = NavigationHistory[Index];
	const FString& Path = Entry.FolderPaths[FolderIndex];
	// The path tells a row which a compile replaced, or a handle which a new row took, from the row of the entry. The rows of the
	// entry are in the order of its paths only while it has a row for each path
	const RowHandle EntryRow = Entry.Folders.Num() == Entry.FolderPaths.Num() ? Entry.Folders[FolderIndex] : InvalidRowHandle;
	const bool bIsEntryRowAtPath = IsFolderInTree(EntryRow) && GetItemPath(EntryRow).Equals(Path, ESearchCase::CaseSensitive);
	const RowHandle Folder = bIsEntryRowAtPath ? EntryRow : FindLocationByPath(Path);
	// FindLocationByPath also finds a folder with another case, which is another folder in a content source with case-sensitive names
	if (IsFolderInTree(Folder) && GetItemPath(Folder).Equals(Path, ESearchCase::CaseSensitive))
	{
		return Folder;
	}
	// A folder which a content source renamed or moved keeps its row
	return IsFolderInTree(EntryRow) ? EntryRow : InvalidRowHandle;
}

TArray<FString> SNavigableContentView::GetHistoryFolderPaths(int32 Index) const
{
	using namespace UE::Editor::DataStorage;

	const FHistoryEntry& Entry = NavigationHistory[Index];
	TArray<FString> Paths;
	for (int32 FolderIndex = 0; FolderIndex < Entry.FolderPaths.Num(); ++FolderIndex)
	{
		const RowHandle Folder = ResolveHistoryFolder(Index, FolderIndex);
		FString Path = Folder != InvalidRowHandle ? GetItemPath(Folder) : Entry.FolderPaths[FolderIndex];
		// With the case, as two folders of a content source can have names which differ only by case
		const bool bIsListed = Paths.ContainsByPredicate([&Path](const FString& ListedPath)
		{
			return ListedPath.Equals(Path, ESearchCase::CaseSensitive);
		});
		if (!bIsListed)
		{
			Paths.Add(MoveTemp(Path));
		}
	}
	return Paths;
}

FReply SNavigableContentView::OnKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent)
{
	const bool bIsEditPathChord = (InKeyEvent.GetKey() == EKeys::L && InKeyEvent.IsControlDown())
		|| (InKeyEvent.GetKey() == EKeys::F4 && !InKeyEvent.IsControlDown());
	if (bIsEditPathChord && Hierarchy.IsSet())
	{
		StartEditingPath();
		return FReply::Handled();
	}
	// A refresh can remove the row of the inline rename with no OnItemsChanged after it, so a key press also ends the inline rename of a
	// removed row
	EndItemRenameOfHiddenRow();
	// Runs the item commands only for a key press while the item list has the focus and no inline rename is open, so Delete in a text box
	// of the Details panel deletes no item
	if (TableViewer && TableViewer->AsWidget()->HasFocusedDescendants() && !HasInlineRename())
	{
		AskItemEditsAgain();
		if (ItemCommands->ProcessCommandBindings(InKeyEvent))
		{
			return FReply::Handled();
		}
	}
	return SCompoundWidget::OnKeyDown(MyGeometry, InKeyEvent);
}

void SNavigableContentView::OnDragEnter(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
{
	TedsContentBrowser::Private::RecordDragPathKeys(*this, DragDropEvent);
}

FReply SNavigableContentView::OnDragOver(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
{
	return ItemDropTarget.DragOver(*this, DragDropEvent, [this, &DragDropEvent]() { return FindDropLocation(DragDropEvent); });
}

FReply SNavigableContentView::OnDrop(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
{
	return ItemDropTarget.Drop(SharedThis(this), *this, DragDropEvent, [this, &DragDropEvent]() { return FindDropLocation(DragDropEvent); });
}

void SNavigableContentView::OnDragLeave(const FDragDropEvent& DragDropEvent)
{
	ItemDropTarget.DragLeave(DragDropEvent);
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::FindDropLocation(const FDragDropEvent& DragDropEvent)
{
	using namespace UE::Editor::DataStorage;

	// The view also holds the navigation tree and the panels, and only a drop on the item list goes to the current location
	const FWidgetPath* EventPath = DragDropEvent.GetEventPath();
	if (!TableViewer || !EventPath || !EventPath->ContainsWidget(&TableViewer->AsWidget().Get()))
	{
		return InvalidRowHandle;
	}
	// The item list also holds its column header and its scroll bars, which show no item and no location, so a drop on them has no target.
	// SAssetView sends a drop there to its current folder
	static const FName HeaderRowType(TEXT("SHeaderRow"));
	static const FName ScrollBarType(TEXT("SScrollBar"));
	for (int32 Index = 0; Index < EventPath->Widgets.Num(); ++Index)
	{
		const FName WidgetType = EventPath->Widgets[Index].Widget->GetType();
		if (WidgetType == HeaderRowType || WidgetType == ScrollBarType)
		{
			return InvalidRowHandle;
		}
	}
	const RowHandle Row = ItemDropTarget.FindRowUnderDrag(*Storage, TableViewer->GetWidgetRowHandle(), DragDropEvent);
	if (IsNavigableRow(Row))
	{
		return Row;
	}
	// A drop on an item or on the empty part of the item list goes to the current location, as in SAssetView. A palette lists the items of
	// several locations, and its current location is a root which the palette does not show
	return (IsPalette() || CurrentFolders.IsEmpty()) ? InvalidRowHandle : CurrentFolders[0];
}

bool SNavigableContentView::IsListedBelowCurrentFolders(UE::Editor::DataStorage::RowHandle Row) const
{
	using namespace UE::Editor::DataStorage;

	if (!Hierarchy.IsSet() || !Storage->IsRowAssigned(Row) || Row == RootLocation || Storage->HasColumns<FHideRowFromUITag>(Row))
	{
		return false;
	}
	// The user is in the current locations, so only the locations below the deepest current location above the row can hide it. The rows
	// of a location share its result, which ListedFolders keeps
	TArray<RowHandle, TInlineAllocator<16>> Folders;
	bool bIsListed = false;
	for (RowHandle Folder = GetParentRow(Row);; Folder = GetParentRow(Folder))
	{
		if (Folder == InvalidRowHandle)
		{
			bIsListed = false;
			break;
		}
		// A location near the top of a walk which stops here can be close enough to a current location, so no result is kept
		if (Folders.Num() >= TedsContentBrowser::Private::MaxPathDepth)
		{
			return false;
		}
		if (const bool* bKnown = ListedFolders.Find(Folder))
		{
			bIsListed = *bKnown;
			break;
		}
		if (Folder == RootLocation || CurrentFolders.Contains(Folder))
		{
			// The query of a content source with extra items holds the rows of every location, so a row which reaches RootLocation before
			// one of CurrentFolders is listed only by a search of all the items, such as the search of a dynamic collection
			bIsListed = CurrentFolders.Contains(Folder) || SearchesAllItems();
			ListedFolders.Add(Folder, bIsListed);
			break;
		}
		Folders.Add(Folder);
	}
	// From the folder nearest the known one down to the parent of Row, each folder lists its rows if it is a shown navigable row
	for (int32 Index = Folders.Num() - 1; Index >= 0; --Index)
	{
		const RowHandle Folder = Folders[Index];
		bIsListed = bIsListed && IsNavigableRow(Folder) && !Storage->HasColumns<FHideRowFromUITag>(Folder);
		ListedFolders.Add(Folder, bIsListed);
	}
	return bIsListed;
}

bool SNavigableContentView::IsListedInFolder(UE::Editor::DataStorage::RowHandle Row) const
{
	return Hierarchy.IsSet() && GetRowTree().IsListedInFolder(Row);
}

bool SNavigableContentView::IsListedAndNotExcluded(UE::Editor::DataStorage::RowHandle Row) const
{
	return Hierarchy.IsSet() && IsListedAndNotExcluded(GetRowTree(), Row);
}

bool SNavigableContentView::IsListedAndNotExcluded(const TedsContentBrowser::Private::FContentSourceRowTree& Tree, UE::Editor::DataStorage::RowHandle Row) const
{
	return Tree.IsListedInFolder(Row) && !(ExcludedItems && ExcludedItems(Row)) && Tree.IsShownByQuery(Row, QueryDescription);
}

bool SNavigableContentView::IsListedLocation(UE::Editor::DataStorage::RowHandle Row) const
{
	return IsNavigableRow(Row) && IsListedAndNotExcluded(Row);
}

void SNavigableContentView::OnContentSourceItemsChanged(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
{
	TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(ChangedItems.IsEmpty() ? TEXT("[TedsContentBrowser] OnContentSourceItemsChanged all") : TEXT("[TedsContentBrowser] OnContentSourceItemsChanged some"));
	AskItemEditsAgain();
	// Ends the rename when a refresh removes the row of the inline rename, which then has no item to rename
	EndItemRenameOfHiddenRow();
	// The walks up below read the locations of the extra items after the change
	const TArray<UE::Editor::DataStorage::RowHandle> MovedExtraItems = UpdateExtraItemLocations(ChangedItems);
	// The path of a row holds the names of the folders above it, so a renamed folder changes the path of each row below it, which a
	// search text reads. A row inside an item gives no path, so a changed item, such as a new asset with rows inside it, changes no path
	// and the search tests only the changed rows again, not the millions of rows of a search of all the levels
	// A folder whose path or listing the search keeps changes them too, even with no child, or once it is no longer a folder
	const bool bCanChangePaths = ChangedItems.IsEmpty()
		|| (Hierarchy.IsSet() && Algo::AnyOf(ChangedItems, [this](UE::Editor::DataStorage::RowHandle Row)
		{
			if (IsNavigableRow(Row) && !GetChildRows(Row).IsEmpty())
			{
				return true;
			}
			FReadScopeLock ReadLock(SearchedFolderPathsLock);
			return SearchedFolderPaths.Contains(Row) || ListedFolders.Contains(Row);
		}));
	// A row which the view does not show needs no sort, unless its name is in the paths of the shown rows. A change which shows a new
	// row changes the rows of the filters, which sorts them again
	if (ChangedRows && (bCanChangePaths || TedsContentBrowser::Private::IsAnyRowChanged(ChangedItems, TConstArrayView<UE::Editor::DataStorage::RowHandle>(ChangedRows->GetRows()))))
	{
		ChangedRows->MarkValuesChanged();
	}
	// A changed row can move below an item or a hidden folder with no change of the rows of all the levels
	if (bCanChangePaths)
	{
		bAreSearchedFolderPathsFrozen = false;
		SearchedFolderPaths.Reset();
		SearchedFolderWordMasks.Reset();
		MaskedTextSearch = nullptr;
	}
	if (AllLevelRows && (bCanChangePaths || TedsContentBrowser::Private::IsAnyRowChanged(ChangedItems, TConstArrayView<UE::Editor::DataStorage::RowHandle>(AllLevelRows->GetRows()))))
	{
		ListedFolders.Reset();
		AllLevelRows->MarkValuesChanged();
	}
	// A changed row can pass ExcludedItems differently, or move to another parent, which keeps its table
	if (QueryRows && (ChangedItems.IsEmpty() || TedsContentBrowser::Private::IsAnyRowChanged(ChangedItems, TConstArrayView<UE::Editor::DataStorage::RowHandle>(QueryRows->GetRows()))))
	{
		QueryRows->MarkValuesChanged();
	}
	// A changed location or row can move rows below or out of the current locations, which keeps their tables
	if (BelowLocationsQueryRows && (bCanChangePaths || TedsContentBrowser::Private::IsAnyRowChanged(ChangedItems, TConstArrayView<UE::Editor::DataStorage::RowHandle>(BelowLocationsQueryRows->GetRows()))))
	{
		BelowLocationsQueryRows->MarkValuesChanged();
	}
	for (const TSharedPtr<TedsContentBrowser::Private::FAllLevelQueryResultsNode>& QueryResults : AllLevelQueryResults)
	{
		QueryResults->RequestRefresh();
	}
	// A changed folder can list or hide the rows below it, which the search tests again
	bAreSearchedFolderPathsFrozen = false;
	if (bCanChangePaths)
	{
		ListedFolders.Reset();
	}
	// A changed value can show or hide a row in a search, and in each earlier search which the search refines
	for (const TSharedPtr<TedsContentBrowser::Private::FRowSearchNode>& ChainedSearch : SearchChain)
	{
		ChainedSearch->RetestRows(bCanChangePaths ? TConstArrayView<UE::Editor::DataStorage::RowHandle>() : ChangedItems);
	}
	// A content source can rename a favorite item or a folder above it in place, which changes its path with no change of the
	// navigation tree, replace all its rows, such as with a compile, which gives the favorite of a missing row its row back, or give a
	// hidden favorite the value which shows it. The favorites are a few rows of the user, so each change updates all of them, on the
	// next tick, as the update writes the favorite rows and a handler of OnItemsChanged writes nothing to TEDS
	RequestFavoriteRowsUpdate();
	// A folder renamed in place keeps its row, so each entry of the history takes the new path of the folder, and Back does not go to
	// another folder which takes the old path later. With no named row, a compile can have replaced the rows, and a new row can have
	// the handle of an entry, so the entries keep their paths
	if (!ChangedItems.IsEmpty())
	{
		for (FHistoryEntry& Entry : NavigationHistory)
		{
			for (int32 FolderIndex = 0; FolderIndex < Entry.Folders.Num() && Entry.Folders.Num() == Entry.FolderPaths.Num(); ++FolderIndex)
			{
				const UE::Editor::DataStorage::RowHandle Folder = Entry.Folders[FolderIndex];
				const TArray<UE::Editor::DataStorage::RowHandle> FolderPath = IsFolderInTree(Folder) ? BuildPathFromRoot(Folder) : TArray<UE::Editor::DataStorage::RowHandle>();
				if (Algo::AnyOf(FolderPath, [ChangedItems](UE::Editor::DataStorage::RowHandle Row) { return ChangedItems.Contains(Row); }))
				{
					Entry.FolderPaths[FolderIndex] = GetItemPath(Folder);
				}
			}
		}
	}
	// A current folder renamed in place gets its new path saved, as the next view opens it by its path
	if (NavigationHistory.IsValidIndex(HistoryIndex))
	{
		const TArray<FString> SavedFolderPaths = GetSavedFolderPaths();
		const TArray<FString> FolderPaths = GetHistoryFolderPaths(HistoryIndex);
		const bool bIsSaved = Algo::Compare(SavedFolderPaths, FolderPaths, [](const FString& A, const FString& B)
		{
			return A.Equals(B, ESearchCase::CaseSensitive);
		});
		if (!bIsSaved)
		{
			SaveSettings();
		}
	}
	// The picked items of a palette are found by their paths, so they are found again
	if (IsPalette() && PalettePathKeys.IsSet())
	{
		UpdateShownRowsKeepingSelection();
	}
	// The list of a static collection is made again for a change of one of its rows, or of a location which can hide a row below it. A
	// line of the collection which names no row yet gets its row with a change of all the rows, or with an update event of the collection
	if (IsStaticCollectionActive())
	{
		// An extra item can lose its location with no change of its own row, such as when the content source names only a removed location.
		// A moved extra location moves the rows below it too, which MovedExtraItems does not hold, so any moved extra item makes the list
		// again. A removed location has no columns left, so it reads as an item
		// A location which stops being navigable keeps its children, which bCanChangePaths does not test, and it hides the rows below it.
		// ListedCollectionPathRows holds such a location, as a move of a listed row or of a location above it changes that row, which makes
		// the list and ListedCollectionPathRows again
		const bool bIsCollectionChanged = bCanChangePaths || !MovedExtraItems.IsEmpty()
			|| Algo::AnyOf(ChangedItems, [this](UE::Editor::DataStorage::RowHandle Row) { return ListedCollectionPathRows.Contains(Row); });
		if (bIsCollectionChanged)
		{
			UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
		}
	}
	// The navigation tree can run OnNavigableRowsChanged at once for a moved extra location, which resolves the history by its paths,
	// so the broadcast comes after the history takes the new paths
	if (!MovedExtraItems.IsEmpty())
	{
		OnExtraItemLocationsChanged.Broadcast();
	}
	// A location which the content source hides keeps its row and stays navigable, which changes no row of the navigation tree. A row
	// which is gone is left to OnNavigableRowsChanged of the tree, as a compile can replace the rows of the current path later
	const bool bIsCurrentLocationHidden = Algo::AnyOf(CurrentFolders, [this](UE::Editor::DataStorage::RowHandle Folder)
	{
		return Algo::AnyOf(MakeArrayView(BuildPathFromRoot(Folder)).RightChop(1), [this](UE::Editor::DataStorage::RowHandle PathRow)
		{
			return Storage->IsRowAssigned(PathRow) && Storage->HasColumns<FHideRowFromUITag>(PathRow);
		});
	});
	if (bIsCurrentLocationHidden)
	{
		OnNavigableRowsChanged();
	}
	OnItemsChanged.Broadcast(ChangedItems);
}

void SNavigableContentView::OnContentBrowserSettingChanged(FName PropertyName)
{
	// The Content Browser settings broadcast NAME_None for a change from PostEditChange, so the view compares the setting which its
	// search reads instead of the name
	const bool bSearchesPaths = Hierarchy.IsSet() && GetDefault<UContentBrowserSettings>()->GetIncludeAssetPaths();
	if (TableViewer && !Search->GetSearchText().IsEmpty() && bSearchesPaths != bShownRowsSearchPaths)
	{
		UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
	}
}

void SNavigableContentView::UpdateHighlightText()
{
	if (TableViewer)
	{
		UE::Editor::DataStorage::TableViewerUtils::SetHighlightText(Storage, TableViewer->GetWidgetRowHandle(), FText::FromString(Search->GetFilteringSearchText()));
	}
}

namespace TedsContentBrowser::Private
{
	/**
	 * Returns true if each row which matches NewText matches OldText too, so a search of NewText can test only the rows of OldText:
	 * each word of OldText is in a word of NewText, as when a letter is typed at the end. A word matches as a part of the name or the
	 * path, so a longer word matches fewer rows. A text with an operator, a quote, a key or a wildcard gives false
	 */
	static bool NarrowsSearchText(const FString& OldText, const FString& NewText)
	{
		// The test compares each old word with each new word on the game thread. Past this many pairs, the view searches all the rows
		// again on the worker threads, so a search of thousands of words does not stall the editor
		constexpr int32 MaxComparedWordPairs = 64 * 1024;
		TArray<FString> OldWords;
		TArray<FString> NewWords;
		return FRowTextSearch::SplitPlainWords(OldText, OldWords) && FRowTextSearch::SplitPlainWords(NewText, NewWords)
			&& !OldText.Equals(NewText, ESearchCase::IgnoreCase)
			&& static_cast<int64>(OldWords.Num()) * NewWords.Num() <= MaxComparedWordPairs
			&& Algo::AllOf(OldWords, [&NewWords](const FString& OldWord)
			{
				return Algo::AnyOf(NewWords, [&OldWord](const FString& NewWord) { return NewWord.Contains(OldWord, ESearchCase::IgnoreCase); });
			});
	}
}

TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> SNavigableContentView::AddQueryRowsNode(TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> Rows)
{
	// The row filters below test every row, so they test the rows again only when the queries of AllLevelQueryResults run, at most
	// every RefreshIntervalSeconds, or when their tables change, as for a row which gets a tag. A filter can read values which change
	// with no change of the rows, so each run of a query tests the rows again
	QueryRows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(Rows, FSimpleDelegate(),
		[Storage = Storage, QueryResults = AllLevelQueryResults]()
		{
			uint64 Hash = 0;
			for (const TSharedPtr<TedsContentBrowser::Private::FAllLevelQueryResultsNode>& Results : QueryResults)
			{
				Hash = (Hash ^ Storage->CalculateQueryTablesTopologyHash(Results->GetQuery())) * 0x100000001B3ull;
				Hash = (Hash ^ Results->GetRefreshCount()) * 0x100000001B3ull;
			}
			return Hash;
		});
	return QueryRows.ToSharedRef();
}

bool SNavigableContentView::CanSearchTestColumns(const TedsContentBrowser::Private::FRowTextSearch& TextSearch) const
{
	for (const TPair<FName, TArray<TWeakObjectPtr<const UScriptStruct>>>& KeyColumns : ColumnTypesBySearchKey)
	{
		if (TextSearch.CanTestColumn(KeyColumns.Key))
		{
			return true;
		}
	}
	return Hierarchy.IsSet() && TextSearch.CanTestColumn(TedsContentBrowser::Private::PathSearchKey);
}

void SNavigableContentView::CacheSearchedFolderPaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
	const TedsContentBrowser::Private::FRowTextSearch* TextSearch) const
{
	using namespace UE::Editor::DataStorage;

	bAreSearchedFolderPathsFrozen = false;
	// The parent of each row from TEDS on worker threads, which nothing writes meanwhile
	TArray<RowHandle> Parents;
	Parents.SetNumUninitialized(Rows.Num());
	// The rows whose folder has no path or no word mask of TextSearch yet, which the game thread adds below
	TBitArray<> IsFolderMissing(false, Rows.Num());
	const bool bChecksFolders = Hierarchy.IsSet() && TextSearch && TextSearch->SearchesPaths();
	const bool bUsesWordMasks = bChecksFolders && !TextSearch->GetPlainWords().IsEmpty() && MaskedTextSearch == TextSearch;
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] PrepareRows Parallel");
	ParallelFor(TEXT("NavigableContentViewSearchRows"), Rows.Num(), 256,
		[this, Rows, &Parents, &IsFolderMissing, bChecksFolders, bUsesWordMasks](int32 Index)
	{
		Parents[Index] = Hierarchy.IsSet() ? GetParentRow(Rows[Index]) : InvalidRowHandle;
		if (bChecksFolders && !(bUsesWordMasks ? SearchedFolderWordMasks.Contains(Parents[Index]) : SearchedFolderPaths.Contains(Parents[Index])))
		{
			IsFolderMissing[Index].AtomicSet(true);
		}
	});
	if (!Hierarchy.IsSet() || !TextSearch || !TextSearch->SearchesPaths())
	{
		bAreSearchedFolderPathsFrozen = true;
		return;
	}
	// Each missing folder once: the rows of a chunk share a few hundred folders, which the earlier chunks of the search mostly added
	const bool bAddsWordMasks = !TextSearch->GetPlainWords().IsEmpty();
	TSet<RowHandle> MissingFolders;
	// The iterator keeps a reference to its bits, so they live outside the loop
	const TBitArray<> FoldersToVisit = bUsesWordMasks || !bAddsWordMasks ? IsFolderMissing : TBitArray<>(true, Rows.Num());
	for (TConstSetBitIterator<> It(FoldersToVisit); It; ++It)
	{
		MissingFolders.Add(Parents[It.GetIndex()]);
	}
	TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(*FString::Printf(TEXT("[TedsContentBrowser] PrepareRows Folders %d of %d masks=%d"),
		MissingFolders.Num(), IsFolderMissing.CountSetBits(), bUsesWordMasks ? 1 : 0));
	// The paths on the game thread, which mostly come from the earlier searches, then the words of each path on worker threads
	TArray<RowHandle> FolderRows = MissingFolders.Array();
	TArray<TOptional<FString>> FolderPaths;
	FolderPaths.Reserve(FolderRows.Num());
	for (const RowHandle Folder : FolderRows)
	{
		FolderPaths.Add(FindSearchedFolderPath(Folder, 0));
	}
	if (bAddsWordMasks)
	{
		TArray<uint32> Masks;
		Masks.SetNumZeroed(FolderRows.Num());
		ParallelFor(TEXT("NavigableContentViewSearchFolderWords"), FolderRows.Num(), 64, [&FolderPaths, &Masks, TextSearch](int32 Index)
		{
			if (FolderPaths[Index].IsSet())
			{
				Masks[Index] = TextSearch->FindPlainWords(FolderPaths[Index].GetValue());
			}
		});
		if (MaskedTextSearch != TextSearch)
		{
			SearchedFolderWordMasks.Reset();
			MaskedTextSearch = TextSearch;
		}
		for (int32 Index = 0; Index < FolderRows.Num(); ++Index)
		{
			// A folder below no root gives no path, which FindSearchedFolderWordMask gives with no mask
			if (FolderPaths[Index].IsSet())
			{
				SearchedFolderWordMasks.Add(FolderRows[Index], Masks[Index]);
			}
		}
	}
	// The search reads the paths of these rows on worker threads with no lock, until the next change of SearchedFolderPaths
	bAreSearchedFolderPathsFrozen = true;
}

TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> SNavigableContentView::MakeTextSearch() const
{
	return MakeTextSearch(Search->GetFilteringSearchText());
}

TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> SNavigableContentView::MakeTextSearch(const FString& FilteringSearchText) const
{
	if (FilteringSearchText.IsEmpty())
	{
		return nullptr;
	}
	const bool bSearchesPaths = Hierarchy.IsSet() && GetDefault<UContentBrowserSettings>()->GetIncludeAssetPaths();
	return MakeShared<const TedsContentBrowser::Private::FRowTextSearch>(FilteringSearchText, bSearchesPaths);
}

TSharedRef<TedsContentBrowser::Private::FRowSearchNode> SNavigableContentView::MakeSearchNode(TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> Rows,
	TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> TextSearch, TedsContentBrowser::Private::FSearchBadgeFilters BadgeFilters)
{
	using namespace UE::Editor::DataStorage;

	const bool bTestsBadgesInParallel = BadgeFilters.HasRowFilters() && BadgeFilters.CanTestOnAnyThread();
	TFunction<bool(RowHandle)> PassesBadges;
	if (BadgeFilters.HasRowFilters())
	{
		PassesBadges = [BadgeFilters = MoveTemp(BadgeFilters)](RowHandle Row)
		{
			return BadgeFilters.PassesFilters(Row);
		};
	}
	TFunction<TedsContentBrowser::Private::FRowSearchText(RowHandle)> ReadSearchedText;
	if (TextSearch)
	{
		// The search node calls ReadSearchedText in the updates of the table viewer of this view, which wait for the worker threads of
		// ReadRowTextInParallel below
		ReadSearchedText = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), TextSearch](RowHandle Row)
		{
			const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
			return PinnedView ? PinnedView->ReadRowSearchText(Row, *TextSearch) : TedsContentBrowser::Private::FRowSearchText();
		};
	}
	const TSharedRef<TedsContentBrowser::Private::FRowSearchNode> Node = MakeShared<TedsContentBrowser::Private::FRowSearchNode>(Rows, *Storage, TextSearch, MoveTemp(ReadSearchedText), MoveTemp(PassesBadges));
	// The name and the path only read TEDS once the paths of the locations are cached. The text of a column can come from a cell
	// constructor which keeps caches, so a search which tests a column reads on the game thread. The searchers of the name column,
	// which GetItemName calls on worker threads, must only read TEDS
	const bool bReadsTextInParallel = TextSearch && !CanSearchTestColumns(*TextSearch);
	if (bReadsTextInParallel || (!TextSearch && bTestsBadgesInParallel))
	{
		Node->ReadRowTextInParallel([WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), TextSearch](TConstArrayView<RowHandle> SearchedRows)
		{
			if (const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin(); PinnedView && TextSearch)
			{
				PinnedView->CacheSearchedFolderPaths(SearchedRows, TextSearch.Get());
			}
		}, bTestsBadgesInParallel);
	}
	return Node;
}

TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> SNavigableContentView::MakeItemListQueryStack(const TArray<UE::Editor::DataStorage::RowHandle>& InPickedRows, bool bKeepsPickedOrder)
{
	using namespace UE::Editor::DataStorage;
	using namespace TedsContentBrowser::Private;

	// Picked rows come from no query, so each badge of the user tests them
	FSearchBadgeFilters UserBadges = Search->MakeSearchBadgeFilters(QueryDescription, /*bFilterInQuery*/ false);
	AllLevelRows.Reset();
	QueryRows.Reset();
	BelowLocationsQueryRows.Reset();
	BelowLocationsFilter.Reset();
	AllLevelQueryResults.Reset();
	SearchNode.Reset();
	SearchChain.Reset();
	// A palette shows each item picked by the user, even in a hidden location. The key of a picked item also gives each other row of its
	// path, so the rows which the view hides everywhere go, such as a row which the query leaves out. A collection shows only the items
	// which its content source shows in a location. A palette and a collection hold items, not locations
	TArray<RowHandle> PickedRows = InPickedRows;
	PickedRows.RemoveAll([this](RowHandle Row)
	{
		return (Hierarchy.IsSet() && IsNavigableRow(Row))
			|| (ExcludedItems && ExcludedItems(Row))
			|| (Hierarchy.IsSet() && !GetRowTree().IsShownByQuery(Row, QueryDescription))
			|| (ActiveCollection.IsSet() ? !IsListedInFolder(Row) : Storage->HasColumns<FHideRowFromUITag>(Row));
	});
	FRowHandleArray PickedArray;
	PickedArray.Append(PickedRows, FRowHandleArray::EFlags::IsUnique);
	TSharedRef<QueryStack::FRowArrayNode> PickedNode = MakeShared<QueryStack::FRowArrayNode>(MoveTemp(PickedArray));
	// A new array node has the uninitialized revision, which the nodes after it never read
	PickedNode->MarkDirty();
	TSharedRef<QueryStack::IRowNode> Rows = PickedNode;
	if (ActiveCollection.IsSet())
	{
		// Repeating keeps the rows which are both in the collection and in the results of the query of the content source. The merge
		// sorts every row of the query, and the query has no relation condition, so it runs again only when one of its tables gains or
		// loses a row
		const TSharedRef<QueryStack::FQueryNode> QueryNode = MakeShared<QueryStack::FQueryNode>(*Storage, QueryDescription);
		const TSharedRef<QueryStack::IRowNode> QueryResults = MakeShared<QueryStack::FRowQueryResultsNode>(*Storage, QueryNode,
			QueryStack::FRowQueryResultsNode::ESyncActions::RefreshOnUpdate);
		Rows = MakeShared<QueryStack::FRowMergeNode>(TArray<TSharedPtr<QueryStack::IRowNode>>({ PickedNode, QueryResults }), QueryStack::FRowMergeNode::EMergeApproach::Repeating);
	}
	const TSharedPtr<const FRowTextSearch> UserTextSearch = MakeTextSearch();
	bShownRowsSearchPaths = UserTextSearch && UserTextSearch->SearchesPaths();
	if (UserTextSearch || UserBadges.HasRowFilters())
	{
		Rows = MakeShared<FChangedRowsNode>(Rows, FSimpleDelegate());
		SearchNode = MakeSearchNode(Rows, UserTextSearch, MoveTemp(UserBadges));
		SearchChain.Add(SearchNode);
		Rows = SearchNode.ToSharedRef();
	}
	ChangedRows = MakeShared<FChangedRowsNode>(Rows, FSimpleDelegate::CreateSPLambda(this, [this]()
	{
		EndItemRenameOfHiddenRow();
		OnShownRowsChanged.Broadcast();
	}));
	Rows = ChangedRows.ToSharedRef();
	NameSortNode.Reset();
	if (NameSorter && !bKeepsPickedOrder)
	{
		NameSortNode = MakeShared<QueryStack::FRowSortNode>(*Storage, Rows, NameSorter);
		Rows = NameSortNode.ToSharedRef();
		if (ViewType == EAssetViewType::Tile && bSortGridDescending)
		{
			Rows = MakeShared<QueryStack::FRowOrderInversionNode>(Rows, /*bInIsEnabled=*/ true);
		}
	}
	return Rows;
}

TedsContentBrowser::Private::FRowSearchText SNavigableContentView::ReadRowSearchText(
	UE::Editor::DataStorage::RowHandle Row,
	const TedsContentBrowser::Private::FRowTextSearch& TextSearch) const
{
	TedsContentBrowser::Private::FRowSearchText RowText;
	RowText.Name = GetItemName(Row);
	if (TextSearch.SearchesPaths())
	{
		// The rows of a folder share the words which its path matches, so a search of words reads no path for each row
		TOptional<uint32> FolderWordMask;
		if (!TextSearch.GetPlainWords().IsEmpty() && Hierarchy.IsSet() && Row != RootLocation)
		{
			FolderWordMask = FindSearchedFolderWordMask(GetParentRow(Row), TextSearch);
		}
		if (FolderWordMask.IsSet())
		{
			RowText.FolderWordMask = FolderWordMask;
		}
		else
		{
			RowText.Path = GetSearchedItemPath(Row, RowText.Name);
		}
	}
	for (const TPair<FName, TArray<TWeakObjectPtr<const UScriptStruct>>>& KeyColumns : ColumnTypesBySearchKey)
	{
		if (TextSearch.CanTestColumn(KeyColumns.Key))
		{
			// One text for each column of the key, so a value in the second column with this display name matches too
			for (const TWeakObjectPtr<const UScriptStruct>& ColumnType : KeyColumns.Value)
			{
				// A column with no text has no value, so "Size!=1" leaves out a row with no size, as an asset with no tag in SAssetView
				FString ColumnText = TedsContentBrowser::Private::ReadCellText(*Storage, ColumnSearchersByType.FindChecked(ColumnType), Row);
				if (!ColumnText.IsEmpty())
				{
					RowText.ColumnTexts.Emplace(KeyColumns.Key, MoveTemp(ColumnText));
				}
			}
		}
	}
	// The path of the view, for a content source with no Path column, as the Path key of SAssetView
	const bool bTestsViewPath = Hierarchy.IsSet()
		&& !ColumnTypesBySearchKey.Contains(TedsContentBrowser::Private::PathSearchKey)
		&& TextSearch.CanTestColumn(TedsContentBrowser::Private::PathSearchKey);
	if (bTestsViewPath)
	{
		RowText.ColumnTexts.Emplace(TedsContentBrowser::Private::PathSearchKey, TextSearch.SearchesPaths() ? RowText.Path : GetSearchedItemPath(Row, RowText.Name));
	}
	return RowText;
}

bool SNavigableContentView::IsSearching() const
{
	// The search tests the rows of BelowLocationsFilter, which come over several frames. IsFiltering is false while a pass waits to
	// start, such as the first pass, which waits one update, so the progress is read, as it is set for a waiting pass too
	return (BelowLocationsFilter && BelowLocationsFilter->GetFilterProgress().IsSet())
		|| Algo::AnyOf(SearchChain, [](const TSharedPtr<TedsContentBrowser::Private::FRowSearchNode>& ChainedSearch)
		{
			return ChainedSearch->IsSearching();
		});
}

bool SNavigableContentView::IsSearchingOrSorting() const
{
	return IsSearching() || (NameSortNode && NameSortNode->IsSorting());
}

TOptional<float> SNavigableContentView::GetSearchProgress() const
{
	// A search which refines another ends after it
	float Progress = SearchNode ? SearchNode->GetProgress() : 1.f;
	if (const TOptional<float> FilterProgress = BelowLocationsFilter ? BelowLocationsFilter->GetFilterProgress() : TOptional<float>())
	{
		Progress = FMath::Min(Progress, FilterProgress.GetValue());
	}
	for (const TSharedPtr<TedsContentBrowser::Private::FRowSearchNode>& ChainedSearch : SearchChain)
	{
		Progress = FMath::Min(Progress, ChainedSearch->GetProgress());
	}
	return Progress;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::GetSelectedAndPendingRows() const
{
	TArray<UE::Editor::DataStorage::RowHandle> SelectedRows = PendingSelectedRows;
	if (TableViewer)
	{
		TableViewer->ForEachSelectedRow([&SelectedRows](UE::Editor::DataStorage::RowHandle Row)
		{
			SelectedRows.AddUnique(Row);
		});
	}
	return SelectedRows;
}

void SNavigableContentView::UpdateShownRowsKeepingSelection(bool bHoldsLastRows)
{
	if (!TableViewer)
	{
		return;
	}
	TArray<UE::Editor::DataStorage::RowHandle> SelectedRows = GetSelectedAndPendingRows();
	const TSharedPtr<UE::Editor::DataStorage::QueryStack::IRowNode> LastRows = ShownRows;
	UpdateShownRows();
	// The table viewer keeps the last rows until the new search and sort end, so the list does not empty on each typed letter
	if (bHoldsLastRows && LastRows && !LastRows->GetRows().IsEmpty())
	{
		ShownRows = MakeShared<TedsContentBrowser::Private::FHeldRowsNode>(ShownRows, LastRows->GetRows(),
			[WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), Sorting = NameSortNode]()
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				return (PinnedView && PinnedView->IsSearching()) || (Sorting && Sorting->IsSorting());
			});
	}
	TableViewer->SetQueryStack(ShownRows);
	// The table viewer drops each selected row which the new query stack has not listed yet, such as during a search over several
	// frames, so the selection waits for the rows, as SAssetView selects its items again after each sort
	SelectRowsOnNextTick(MoveTemp(SelectedRows));
}

void SNavigableContentView::SelectRowsOnNextTick(TArray<UE::Editor::DataStorage::RowHandle> Rows)
{
	const bool bCancelsPendingSelection = PendingSelectionTicker.IsValid();
	if (bCancelsPendingSelection)
	{
		FTSTicker::RemoveTicker(PendingSelectionTicker);
		PendingSelectionTicker.Reset();
	}
	PendingSelectedRows = MoveTemp(Rows);
	if (PendingSelectedRows.IsEmpty())
	{
		// The selection changes which the cancelled ticker made, or which it held back, broadcast nothing
		if (bCancelsPendingSelection)
		{
			OnSelectionChanged.Broadcast();
		}
		return;
	}
	// The ticker tries again on the next ticks until the table viewer lists the rows, for a query which takes more than one
	// tick, and stops MaxTicks after the end of the search and the sort, which list the rows late
	constexpr int32 MaxTicks = 30;
	PendingSelectionTicker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSPLambda(this, [this, TicksLeft = MaxTicks](float) mutable
	{
		bool bAreRowsSelected = true;
		bool bIsScrolled = false;
		if (TableViewer)
		{
			for (const UE::Editor::DataStorage::RowHandle Row : PendingSelectedRows)
			{
				if (Storage->IsRowAvailable(Row) && !TableViewer->IsSelected(Row))
				{
					// Selects only a listed row, as the next refresh of the table viewer drops each selected row not in its list
					const bool bIsListed = ShownRows && ShownRows->GetRows().Contains(Row);
					if (bIsListed)
					{
						TableViewer->SetSelection(Row, /*bSelected=*/ true, ESelectInfo::Direct);
						// As SAssetView scrolls to the first item which it syncs to. The table viewer may have refreshed already, as after
						// a view switch, and then only the direct scroll reaches the row
						if (!bIsScrolled)
						{
							TableViewer->ScrollIntoView(Row);
							TableViewer->ScrollIntoViewAfterRefresh(Row);
							bIsScrolled = true;
						}
					}
					bAreRowsSelected &= bIsListed && TableViewer->IsSelected(Row);
				}
			}
		}
		if (!IsSearchingOrSorting())
		{
			--TicksLeft;
		}
		// The held rows of a changed search keep the row selected until the new rows replace them, which can drop it
		const bool bTryAgain = IsSearchingOrSorting() || (!bAreRowsSelected && TicksLeft > 0);
		if (!bTryAgain)
		{
			PendingSelectedRows.Reset();
			PendingSelectionTicker.Reset();
			// The selection changes which the ticker made broadcast nothing, so the panels learn the selection now
			OnSelectionChanged.Broadcast();
		}
		return bTryAgain;
	}));
}

FReply SNavigableContentView::OnPreviewMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent)
{
	// A click in the table viewer replaces the selection which waits for its rows
	if (TableViewerBox && TableViewerBox->GetTickSpaceGeometry().IsUnderLocation(MouseEvent.GetScreenSpacePosition()))
	{
		SelectRowsOnNextTick({});
	}
	return FReply::Unhandled();
}

FReply SNavigableContentView::OnPreviewKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent)
{
	if (TableViewer && TableViewer->AsWidget()->HasFocusedDescendants())
	{
		SelectRowsOnNextTick({});
	}
	return FReply::Unhandled();
}

FText SNavigableContentView::GetSearchHintText() const
{
	// A palette has no current folder to show, only its own name
	if (IsPalette())
	{
		return FText::Format(LOCTEXT("SearchFolderHint", "Search {0}"), ContentSource->GetDisplayName());
	}
	if (ActiveCollection.IsSet())
	{
		return FText::Format(LOCTEXT("SearchFolderHint", "Search {0}"), FText::FromName(ActiveCollection->Name));
	}
	if (CurrentFolders.IsEmpty())
	{
		return LOCTEXT("SearchHint", "Search");
	}
	// Each shown folder, as the hint of SContentBrowser for the selected folders of SPathView
	TArray<FText> FolderLabels;
	for (const UE::Editor::DataStorage::RowHandle Folder : CurrentFolders)
	{
		FolderLabels.Add(GetCrumbLabel(Folder));
	}
	return FText::Format(LOCTEXT("SearchFolderHint", "Search {0}"), FText::Join(LOCTEXT("SearchFolderSeparator", ", "), FolderLabels));
}

FText SNavigableContentView::FormatItemCountText(int32 ItemCount, int32 SelectedCount)
{
	// The texts of SAssetView::GetAssetCountText
	if (SelectedCount == 0)
	{
		return ItemCount == 1
			? LOCTEXT("AssetCountLabelSingular", "1 item")
			: FText::Format(LOCTEXT("AssetCountLabelPlural", "{0} items"), FText::AsNumber(ItemCount));
	}
	return ItemCount == 1
		? FText::Format(LOCTEXT("AssetCountLabelSingularPlusSelection", "1 item ({0} selected)"), FText::AsNumber(SelectedCount))
		: FText::Format(LOCTEXT("AssetCountLabelPluralPlusSelection", "{0} items ({1} selected)"), FText::AsNumber(ItemCount), FText::AsNumber(SelectedCount));
}

FText SNavigableContentView::GetItemCountText() const
{
	int32 SelectedCount = 0;
	if (TableViewer)
	{
		TableViewer->ForEachSelectedRow([&SelectedCount](UE::Editor::DataStorage::RowHandle)
		{
			++SelectedCount;
		});
	}
	return FormatItemCountText(ShownRows ? ShownRows->GetRows().Num() : 0, SelectedCount);
}

TSharedPtr<UE::Editor::DataStorage::ITableViewer> SNavigableContentView::MakeTableViewer()
{
	using namespace UE::Editor::DataStorage;

	TSharedPtr<ITableViewer> NewTableViewer;
	switch (ViewType)
	{
		case EAssetViewType::List:
		case EAssetViewType::Column:
			NewTableViewer = MakeListTableViewer();
			break;
		case EAssetViewType::Tile:
		{
			using UE::Editor::ContentBrowser::FTedsContentBrowserViewExtender;
			UpdateShownRows();
			NewTableViewer = SNew(STedsTileViewer)
				.QueryStack(ShownRows)
				.WidgetPurpose(TileWidgetPurpose)
				.SelectionMode(ESelectionMode::Multi)
				.ItemAlignment(EListItemAlignment::LeftAligned)
				.TileStyle(&FAppStyle::Get().GetWidgetStyle<FTableRowStyle>("ContentBrowser.AssetListView.TileTableRow"))
				.GenerateRowToolTip(true)
				// A drag carries the assets of the selected rows, such as into a viewport
				.AllowDragging(true)
				.OnDragDetected(this, &SNavigableContentView::OnTileDragDetected)
				.ItemWidth(TAttribute<float>::CreateSPLambda(this, [this]()
				{
					return GetThumbnailSizeValue() + FTedsContentBrowserViewExtender::TedsTileViewWidthPadding;
				}))
				.ItemHeight(TAttribute<float>::CreateSPLambda(this, [this]()
				{
					// A tiny tile has no name area, as in FTedsContentBrowserViewExtender. The tile of a content source has a name area of
					// two lines, in place of the name area of SAssetTileItem
					const float NameAreaHeight = GetThumbnailSize() == EThumbnailSize::Tiny
						? 0.f
						: FTedsContentBrowserViewExtender::TedsTileViewTypeNameHeight
							- FContentBrowserTileViewWidgetConstructor::GetNameAreaHeight(/*bIsContentSourceView=*/ false)
							+ FContentBrowserTileViewWidgetConstructor::GetNameAreaHeight(/*bIsContentSourceView=*/ true);
					return GetThumbnailSizeValue() + NameAreaHeight + FTedsContentBrowserViewExtender::TedsTileViewHeightPadding;
				}));
			break;
		}
		default:
			ensureMsgf(false, TEXT("SNavigableContentView supports only the Tile, the List and the Column view types."));
			break;
	}

	if (NewTableViewer)
	{
		const RowHandle WidgetRow = NewTableViewer->GetWidgetRowHandle();
		// The favorite star of a tile reads and toggles the favorites of the view
		Storage->ChangeColumns(WidgetRow).AddData(MakeViewParamsColumn(), FNavigableContentViewColumn{ .View = SharedThis(this) }).Commit();
		// The size of the thumbnails of the view. The cells of a list without view settings keep their own size
		if (ViewType == EAssetViewType::Tile || bShowViewSettings)
		{
			Storage->ChangeColumns(WidgetRow)
				.AddData(FThumbnailSizeColumn_Experimental{ .ThumbnailSize = GetThumbnailSize() },
					FSizeValueColumn_Experimental{ .SizeValue = GetThumbnailSizeValue() })
				.Commit();
		}
		TableViewerUtils::SetHighlightText(Storage, WidgetRow, FText::FromString(Search->GetFilteringSearchText()));
		BindTableViewerDoubleClick(WidgetRow);
		BindTableViewerSelectionChanged(WidgetRow);
		BindContextMenu(NewTableViewer.ToSharedRef());
	}
	return NewTableViewer;
}

TSharedRef<UE::Editor::DataStorage::ITableViewer> SNavigableContentView::MakeListTableViewer()
{
	using namespace UE::Editor::DataStorage;

	TArray<TWeakObjectPtr<const UScriptStruct>> ColumnTypes;
	TArray<TSharedPtr<FColumnMetaData>> ColumnMetaData;
	for (const UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams& Column : Columns)
	{
		ColumnTypes.Add(Column.Type);
		if (!Column.bCanBeHidden && Column.Type.IsValid())
		{
			const TSharedRef<FColumnMetaData> CannotBeHiddenMetaData = MakeShared<FColumnMetaData>(Column.Type.Get(), FColumnMetaData::EFlags::None);
			CannotBeHiddenMetaData->AddImmutableData(ColumnCanBeHiddenName, false);
			ColumnMetaData.Add(CannotBeHiddenMetaData);
		}
	}

	// The header shows the arrow of the sort which ApplyHeaderSorts gives a new table viewer only when it reads the sort state of the
	// column, as a header which was not clicked shows no arrow
	const TSharedPtr<UE::Editor::DataStorage::FMetaData> GenericMetaData = MakeShared<UE::Editor::DataStorage::FMetaData>();
	GenericMetaData->AddImmutableData("bPersistManualSort", true);

	UpdateShownRows();
	const TSharedRef<STedsTableViewer> NewTableViewer = SNew(STedsTableViewer)
		.QueryStack(ShownRows)
		.CellWidgetPurpose(CellWidgetPurpose)
		.Columns(MoveTemp(ColumnTypes))
		.GenericMetaData(GenericMetaData)
		.ColumnMetaData(MoveTemp(ColumnMetaData))
		.ListSelectionMode(ESelectionMode::Multi)
		// The rows of a content source without view settings keep the height and the tooltips of their own widgets
		.GenerateRowToolTip(bShowViewSettings)
		.ItemHeight(bShowViewSettings ? TAttribute<float>::CreateSP(this, &SNavigableContentView::GetThumbnailSizeValue) : TAttribute<float>())
		.ItemPadding(bShowViewSettings
			? TAttribute<FMargin>::CreateSPLambda(this, [this]()
			{
				return TedsAssetDataHelper::ThumbnailSizeToPadding(GetThumbnailSize());
			})
			: TAttribute<FMargin>(FMargin(0.f)))
		.HiddenColumnNames(HiddenColumnNames.FindRef(ViewType))
		.OnHiddenColumnsChanged(FSimpleDelegate::CreateSPLambda(this, [this]()
		{
			// Only the table viewer of the current view type shows columns to hide
			HiddenColumnNames.Add(ViewType, StaticCastSharedPtr<STedsTableViewer>(TableViewer)->GetHiddenColumnNames());
			SaveSettings();
		}));
	ApplyHeaderSorts(NewTableViewer, HeaderSorts);
	return NewTableViewer;
}

TArray<TedsContentBrowser::Private::FHeaderColumnSort> SNavigableContentView::ReadHeaderSorts(const TSharedRef<UE::Editor::DataStorage::ITableViewer>& Viewer)
{
	TArray<TedsContentBrowser::Private::FHeaderColumnSort> Sorts;
	const TSharedPtr<SHeaderRow> HeaderRow = TedsContentBrowser::Private::FindHeaderRow(Viewer->AsWidget());
	if (!HeaderRow)
	{
		return Sorts;
	}
	for (const SHeaderRow::FColumn& Column : HeaderRow->GetColumns())
	{
		const EColumnSortMode::Type Mode = Column.SortMode.Get();
		if (Mode != EColumnSortMode::None)
		{
			Sorts.Add({ .ColumnId = Column.ColumnId, .Priority = Column.SortPriority.Get(), .Mode = Mode });
		}
	}
	// The primary sort first, as it resets the secondary sort
	Algo::StableSortBy(Sorts, &TedsContentBrowser::Private::FHeaderColumnSort::Priority);
	return Sorts;
}

void SNavigableContentView::ApplyHeaderSorts(const TSharedRef<UE::Editor::DataStorage::ITableViewer>& Viewer, TConstArrayView<TedsContentBrowser::Private::FHeaderColumnSort> Sorts)
{
	const TSharedPtr<SHeaderRow> HeaderRow = Sorts.IsEmpty() ? nullptr : TedsContentBrowser::Private::FindHeaderRow(Viewer->AsWidget());
	if (!HeaderRow)
	{
		return;
	}
	for (const TedsContentBrowser::Private::FHeaderColumnSort& Sort : Sorts)
	{
		// The columns of both views come from the same column types, so they have the same ids. A column with several sorters sorts by
		// its first sorter
		for (const SHeaderRow::FColumn& Column : HeaderRow->GetColumns())
		{
			if (Column.ColumnId == Sort.ColumnId)
			{
				Column.OnSortModeChanged.ExecuteIfBound(Sort.Priority, Sort.ColumnId, Sort.Mode);
				break;
			}
		}
	}
}

void SNavigableContentView::UpdateShownRows()
{
	using namespace UE::Editor::DataStorage;

	ShownRows = MakeTableViewerQueryStack();
}

UE::Editor::DataStorage::FRowHandleArrayView SNavigableContentView::GetShownRows() const
{
	return ShownRows ? ShownRows->GetRows() : UE::Editor::DataStorage::FRowHandleArrayView();
}

uint32 SNavigableContentView::GetShownRowsRevision() const
{
	return ShownRows ? ShownRows->GetRevision() : 0;
}

TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> SNavigableContentView::MakeTableViewerQueryStack()
{
	TRACE_CPUPROFILER_EVENT_SCOPE_STR("[TedsContentBrowser] MakeTableViewerQueryStack");
	using namespace UE::Editor::DataStorage;

	// The last search, which a narrower search refines
	const TSharedPtr<TedsContentBrowser::Private::FRowSearchNode> LastSearchNode = SearchNode;
	const TSharedPtr<TedsContentBrowser::Private::FChangedRowsNode> LastQueryRows = QueryRows;
	const TSharedPtr<TedsContentBrowser::Private::FChangedRowsNode> LastBelowLocationsQueryRows = BelowLocationsQueryRows;
	const TSharedPtr<QueryStack::FRowFilterNode> LastBelowLocationsFilter = BelowLocationsFilter;
	TArray<TSharedPtr<TedsContentBrowser::Private::FAllLevelQueryResultsNode>> LastAllLevelQueryResults = MoveTemp(AllLevelQueryResults);
	TArray<TSharedPtr<TedsContentBrowser::Private::FRowSearchNode>> LastSearchChain = MoveTemp(SearchChain);
	NameSortNode.Reset();
	SearchNode.Reset();
	SearchChain.Reset();
	AllLevelRows.Reset();
	QueryRows.Reset();
	BelowLocationsQueryRows.Reset();
	BelowLocationsFilter.Reset();
	AllLevelQueryResults.Reset();
	ChangedRows.Reset();
	ListedFolders.Reset();
	// The paths of the folders stay for the next searches, below the same root: a project has hundreds of thousands of folders. The
	// masks go with the words of a search
	bAreSearchedFolderPathsFrozen = false;
	if (SearchedFolderPathsRoot != RootLocation)
	{
		SearchedFolderPaths.Reset();
		SearchedFolderPathsRoot = RootLocation;
	}
	SearchedFolderWordMasks.Reset();
	MaskedTextSearch = nullptr;
	// A search text past the limits of the filter matches no row, so the view reads no row
	if (!TedsContentBrowser::Private::FRowTextSearch::IsReadableSearchText(Search->GetFilteringSearchText()))
	{
		return MakeShared<QueryStack::FRowArrayNode>();
	}
	if (IsPalette() && Hierarchy.IsSet() && PalettePathKeys.IsSet())
	{
		// Known limitation: a path key which two items share gives both, as the palette saves no more than the path key of the picked item
		return MakeItemListQueryStack(FindItemsByPathKey(*PalettePathKeys), /*bKeepsPickedOrder=*/ true);
	}
	// A static collection has no order, so the view sorts it by name, as SAssetView
	ListedCollectionRows.Reset();
	ListedCollectionPathRows.Reset();
	ListedCollections.Reset();
	if (IsStaticCollectionActive() && Hierarchy.IsSet())
	{
		ListedCollectionRows = TedsContentBrowser::Private::Collections::GetRows(*ContentSource, ActiveCollection.GetValue(), GetActiveCollectionRecursionMode());
		// The walk up from a row stops at the first row which an earlier walk added, as the rows above it are in the set too. The stop
		// also ends a cycle of a corrupt hierarchy
		for (const RowHandle Row : ListedCollectionRows)
		{
			bool bIsAlreadyInSet = false;
			for (RowHandle Current = Row; Current != InvalidRowHandle && !bIsAlreadyInSet; Current = GetParentRow(Current))
			{
				ListedCollectionPathRows.Add(Current, &bIsAlreadyInSet);
			}
		}
		ListedCollections = TedsContentBrowser::Private::Collections::GetListedCollections(ActiveCollection.GetValue(), GetActiveCollectionRecursionMode());
		return MakeItemListQueryStack(ListedCollectionRows, /*bKeepsPickedOrder=*/ false);
	}
	// A dynamic collection and a palette with no picked item are saved searches of the items of all the levels below the root, so they
	// run the search of the root, and a longer search refines the last one
	const bool bSearchesAllItems = SearchesAllItems();
	const TArray<RowHandle> SearchedLocations = !bSearchesAllItems ? CurrentFolders
		: (Storage->IsRowAssigned(RootLocation) ? TArray<RowHandle>({ RootLocation }) : TArray<RowHandle>());
	// A relation condition with InvalidRowHandle matches every row, so the view shows no row with no current folder, such as while the
	// root is not mapped
	if (Hierarchy.IsSet() && SearchedLocations.IsEmpty())
	{
		return MakeShared<QueryStack::FRowArrayNode>();
	}

	const TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> TextSearch = MakeTextSearch();
	bShownRowsSearchPaths = TextSearch && TextSearch->SearchesPaths();
	TedsContentBrowser::Private::FSearchBadgeFilters BadgeFilters = Search->MakeSearchBadgeFilters(QueryDescription);
	// A search, or a badge which shows its rows, lists the rows of all the levels below the current folders, as SAssetView does.
	// Badges which only hide rows keep the rows of the current folders
	const bool bListsAllLevels = Hierarchy.IsSet() && (bSearchesAllItems || TextSearch.IsValid() || Search->HasShowingSearchBadge());
	FQueryDescription Query = QueryDescription;
	// The badges with conditions filter in the query, so TEDS tests each table once
	if (BadgeFilters.QueryConditions.IsSet())
	{
		Query.Conditions = Query.Conditions.IsSet()
			? Query.Conditions.GetValue() && BadgeFilters.QueryConditions.GetValue()
			: BadgeFilters.QueryConditions.GetValue();
		Query.Conditions->Compile(Queries::FEditorStorageQueryConditionCompileContext(Storage));
	}
	// The query of a folder runs again on each update, because a row can pass ExcludedItems with no change in its table. The query of
	// all the levels can hold every row, so it runs again only for a change
	auto MakeQueryResults = [this, bListsAllLevels](FQueryDescription FolderQuery) -> TSharedPtr<QueryStack::IRowNode>
	{
		const TSharedRef<QueryStack::FQueryNode> QueryNode = MakeShared<QueryStack::FQueryNode>(*Storage, MoveTemp(FolderQuery));
		if (bListsAllLevels)
		{
			return AllLevelQueryResults.Add_GetRef(MakeShared<TedsContentBrowser::Private::FAllLevelQueryResultsNode>(*Storage, QueryNode));
		}
		return MakeShared<QueryStack::FRowQueryResultsNode>(*Storage, QueryNode, QueryStack::FRowQueryResultsNode::ESyncActions::ForceRefreshOnUpdate);
	};
	// A DescendantOf condition leaves out the extra items, which have no parent in NavigationHierarchy. So the query of all the levels of
	// a content source with extra items is the query of the root, which runs once, and IsListedBelowCurrentFolders keeps the rows below
	// the current locations
	const bool bQueriesEveryLocation = bListsAllLevels && Hierarchy->FindExtraItems;
	TArray<TSharedPtr<QueryStack::IRowNode>> FolderRows;
	if (Hierarchy.IsSet())
	{
		// The rows of each current folder, as SAssetView shows the items of each selected folder
		// The children of a folder are few, and a relation condition tests each row of the tables of the query
		const bool bListsChildren = !bListsAllLevels && TedsContentBrowser::Private::FFolderRowsNode::CanListRowsOf(Query);
		// The extra items are rows of the query too, as IContentSource asks, so the query of all the levels lists them. The badges which
		// hide rows test the extra items in the search node of the current locations
		const bool bListsExtraItems = Hierarchy->FindExtraItems && !bListsAllLevels;
		if (bQueriesEveryLocation)
		{
			FolderRows.Add(MakeQueryResults(Query));
		}
		else
		{
			for (const RowHandle Folder : SearchedLocations)
			{
				if (bListsExtraItems)
				{
					// The view keeps the extra items of each location, which OnItemsChanged updates, so no update asks the content source
					auto FindExtraItems = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this))](RowHandle Location)
					{
						const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
						const TArray<RowHandle>* Items = PinnedView ? PinnedView->ExtraItemsByLocation.Find(Location) : nullptr;
						return Items ? *Items : TArray<RowHandle>();
					};
					// The node tests only the conditions of Query. IContentSource asks the content source to select its extra items in the rest of Query
					FolderRows.Add(MakeShared<TedsContentBrowser::Private::FExtraItemsNode>(*Storage, MoveTemp(FindExtraItems), Folder,
						Query.Conditions.IsSet() && Query.Conditions->IsCompiled() ? Query.Conditions : NullOpt));
				}
				if (bListsChildren)
				{
					FolderRows.Add(MakeShared<TedsContentBrowser::Private::FFolderRowsNode>(*Storage, Hierarchy->NavigationHierarchy, Folder, Query.Conditions));
					continue;
				}
				FQueryDescription FolderQuery = Query;
				if (!bListsAllLevels)
				{
					FolderQuery.RelationConditions.Add({ .RelationType = Hierarchy->NavigationHierarchy, .Role = FQueryDescription::ERelationRole::Subject, .TargetRow = Folder });
				}
				// Each row below the root is a descendant of the root, and IsListedBelowCurrentFolders leaves out the other rows of the query.
				// A DescendantOf condition walks up the parents of each row of the tables, which costs seconds for millions of rows
				else if (Folder != RootLocation)
				{
					FolderQuery.DescendantOfConditions.Add({ .RelationType = Hierarchy->NavigationHierarchy, .ReferenceRow = Folder });
				}
				FolderRows.Add(MakeQueryResults(MoveTemp(FolderQuery)));
			}
		}
	}
	else
	{
		FolderRows.Add(MakeQueryResults(MoveTemp(Query)));
	}
	TSharedRef<QueryStack::IRowNode> Rows = FolderRows[0].ToSharedRef();
	if (FolderRows.Num() > 1)
	{
		// Unique, because a search in a folder and in a folder inside it finds the rows of the inner folder twice
		Rows = MakeShared<QueryStack::FRowMergeNode>(FolderRows, QueryStack::FRowMergeNode::EMergeApproach::Unique);
	}
	// The search keeps the result of each row while the row stays in the rows above it, so it tests only new rows, and the rows which
	// OnContentSourceItemsChanged names
	auto AddSearchNode = [this, &TextSearch, &BadgeFilters](TSharedRef<QueryStack::IRowNode>& InOutRows)
	{
		SearchNode = MakeSearchNode(InOutRows, TextSearch, MoveTemp(BadgeFilters));
		SearchChain.Add(SearchNode);
		InOutRows = SearchNode.ToSharedRef();
	};
	const bool bHasSearch = TextSearch || BadgeFilters.HasRowFilters();
	// A search which narrows the last one, as for each letter typed at the end, tests only the rows of the last search, whose node
	// stays above it with its query and its badges, and keeps following their changes
	const FString FilteringSearchText = Search->GetFilteringSearchText();
	TArray<FString> BadgeQueries = Search->GetSearchBadgeQueries();
	BadgeQueries.Append(Search->GetActiveSearchPillKeys());
	const bool bSearchesPaths = TextSearch && TextSearch->SearchesPaths();
	// Each search of the chain keeps a result for each row of the search below it. A new search joins the chain while the chain keeps at
	// most three results for each row of the query, else the search starts again from the rows of the query and tests all of them. Each
	// letter typed usually matches fewer rows, so only a long text which keeps matching most rows starts again
	auto KeepsFewSearchResults = [&LastSearchChain, &LastQueryRows]()
	{
		int64 ChainRowCount = 0;
		for (const TSharedPtr<TedsContentBrowser::Private::FRowSearchNode>& ChainNode : LastSearchChain)
		{
			ChainRowCount += ChainNode->GetRows().Num();
		}
		return ChainRowCount <= 2 * static_cast<int64>(LastQueryRows->GetRows().Num());
	};
	const bool bRefinesLastSearch = bListsAllLevels && TextSearch && LastSearchNode && LastQueryRows
		&& KeepsFewSearchResults() && RefinedFolders == SearchedLocations && RefinedBadgeQueries == BadgeQueries && bRefinedSearchesPaths == bSearchesPaths
		&& TedsContentBrowser::Private::NarrowsSearchText(RefinedSearchText, FilteringSearchText);
	RefinedSearchText = bListsAllLevels && bHasSearch ? FilteringSearchText : FString();
	RefinedFolders = SearchedLocations;
	RefinedBadgeQueries = BadgeQueries;
	bRefinedSearchesPaths = bSearchesPaths;
	if (bRefinesLastSearch)
	{
		QueryRows = LastQueryRows;
		BelowLocationsQueryRows = LastBelowLocationsQueryRows;
		BelowLocationsFilter = LastBelowLocationsFilter;
		AllLevelQueryResults = MoveTemp(LastAllLevelQueryResults);
		SearchChain = MoveTemp(LastSearchChain);
		Rows = LastSearchNode.ToSharedRef();
		BadgeFilters = TedsContentBrowser::Private::FSearchBadgeFilters();
		AddSearchNode(Rows);
	}
	else if (bListsAllLevels)
	{
		Rows = AddQueryRowsNode(Rows);
		// The query of the root holds the rows of every location, and the walk up from a row reads the result of its parent, which
		// IsListedBelowCurrentFolders keeps. So the rows below the current locations are kept before the search, which reads the text of
		// far fewer rows. The search of the root keeps most rows, so it tests the matched rows only, below
		if (bQueriesEveryLocation && bHasSearch && !SearchedLocations.Contains(RootLocation))
		{
			// The query of the root runs again with the same rows every half second or more, so the filter tests the rows again only
			// when they or their tables change, or when OnContentSourceItemsChanged names a row of the query
			BelowLocationsQueryRows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(Rows, FSimpleDelegate(),
				[Storage = Storage, QueryResults = AllLevelQueryResults]()
				{
					uint64 Hash = 0;
					for (const TSharedPtr<TedsContentBrowser::Private::FAllLevelQueryResultsNode>& Results : QueryResults)
					{
						Hash = (Hash ^ Storage->CalculateQueryTablesTopologyHash(Results->GetQuery())) * 0x100000001B3ull;
					}
					return Hash;
				});
			BelowLocationsFilter = MakeShared<QueryStack::FRowFilterNode>(Storage,
				BelowLocationsQueryRows,
				[WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this))](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
				{
					const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
					return !PinnedView || PinnedView->IsListedBelowCurrentFolders(Context.GetCurrentRow());
				});
			// The query of the root can hold millions of rows, so the filter tests them over several frames, and IsSearching stays true
			// until the filter ends
			BelowLocationsFilter->SetMaxFrameDuration(FTimespan::FromMilliseconds(TedsContentBrowser::Private::SearchFrameMilliseconds));
			Rows = BelowLocationsFilter.ToSharedRef();
		}
		// The rows of all the levels can be every row of the content source, and a search keeps few of them, so the row filters below
		// test only the rows of the search. Each filter tests one row at a time, so the order gives the same rows
		if (bHasSearch)
		{
			AddSearchNode(Rows);
		}
	}
	// The rows of a search of all the levels can be millions, which each publish of the search gives again, so the search tests the
	// matched rows with the costly filters once, and keeps their results. The filters of the columns of a row stay after the search:
	// they are cheap, and see a new tag, which no event names. A search which refines another gets the rows which the other tested
	const bool bFiltersInSearch = bListsAllLevels && bHasSearch;
	if (bFiltersInSearch && !bRefinesLastSearch && SearchNode)
	{
		SearchNode->SetPostTest([WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), ExcludedItems = ExcludedItems](RowHandle Row)
		{
			const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
			return PinnedView && (!ExcludedItems || !ExcludedItems(Row)) && PinnedView->IsListedBelowCurrentFolders(Row);
		});
	}
	if (ExcludedItems && !bFiltersInSearch)
	{
		Rows = MakeShared<QueryStack::FRowFilterNode>(Storage,
			Rows,
			[ExcludedItems = ExcludedItems](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
			{
				return !ExcludedItems(Context.GetCurrentRow());
			});
	}
	// The table viewer hides these rows too, so the item count leaves them out
	Rows = MakeShared<QueryStack::FRowFilterNode>(Storage,
		Rows,
		[](Queries::TConstQueryContext<Queries::CurrentRowInfo, Queries::CurrentTableInfo> Context)
		{
			return !Context.CurrentTableHasColumns<FHideRowFromUITag>();
		});
	// A collection and a palette hold items, so their search of all the items lists no location
	if (Hierarchy.IsSet() && (!bShowFolders || bSearchesAllItems))
	{
		Rows = MakeShared<QueryStack::FRowFilterNode>(Storage,
			Rows,
			[WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this))](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				return !PinnedView || !PinnedView->IsNavigableRow(Context.GetCurrentRow());
			});
	}
	if (bListsAllLevels && !bFiltersInSearch)
	{
		// The rows of all the levels also hold the rows inside an item and the rows of a hidden folder, which no folder of the view
		// lists. The filter walks the paths only when the rows change, or when OnContentSourceItemsChanged names a row which can move a
		// row below an item or a hidden folder. It keeps the result of each folder for the rows below it until then
		AllLevelRows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(Rows, FSimpleDelegate::CreateSPLambda(this, [this]()
		{
			ListedFolders.Reset();
		}));
		Rows = MakeShared<QueryStack::FRowFilterNode>(Storage,
			AllLevelRows.ToSharedRef(),
			[WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this))](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
			{
				const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
				return !PinnedView || PinnedView->IsListedBelowCurrentFolders(Context.GetCurrentRow());
			});
	}
	if (bHasSearch && !bListsAllLevels)
	{
		Rows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(Rows, FSimpleDelegate());
		AddSearchNode(Rows);
	}
	// The new item goes past the search, and sorts by its default name with the other rows, as the old Content Browser places a new asset
	if (Storage->IsRowAvailable(NewItemRow))
	{
		FRowHandleArray NewItemArray;
		NewItemArray.Add(NewItemRow);
		TSharedRef<QueryStack::FRowArrayNode> NewItemNode = MakeShared<QueryStack::FRowArrayNode>(MoveTemp(NewItemArray));
		NewItemNode->MarkDirty();
		const TSharedPtr<QueryStack::IRowNode> Parents[] = { NewItemNode, Rows };
		Rows = MakeShared<QueryStack::FRowMergeNode>(Parents, QueryStack::FRowMergeNode::EMergeApproach::Append);
	}
	// The query gives its rows a new revision on each update, and a new revision starts the sort again, so a sort which takes more
	// than one update would never end. The sort runs again only when the rows change, or when OnContentSourceItemsChanged names a
	// shown row
	ChangedRows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(Rows, FSimpleDelegate::CreateSPLambda(this, [this]()
	{
		EndItemRenameOfHiddenRow();
		OnShownRowsChanged.Broadcast();
	}));
	Rows = ChangedRows.ToSharedRef();
	// The flat views sort by name too, as SAssetView
	if (NameSorter)
	{
		NameSortNode = MakeShared<QueryStack::FRowSortNode>(*Storage, Rows, NameSorter, FTimespan::FromMilliseconds(TedsContentBrowser::Private::SearchFrameMilliseconds));
		Rows = NameSortNode.ToSharedRef();
		// Descending reverses the whole order, the folders last, as SAssetView
		if (ViewType == EAssetViewType::Tile && bSortGridDescending)
		{
			Rows = MakeShared<QueryStack::FRowOrderInversionNode>(Rows, /*bInIsEnabled=*/ true);
		}
	}
	return Rows;
}

void SNavigableContentView::BindTableViewerDoubleClick(UE::Editor::DataStorage::RowHandle WidgetRow)
{
	using namespace UE::Editor::DataStorage;
	if (FWidgetDoubleClickedColumn* DoubleClickedColumn = Storage->GetColumn<FWidgetDoubleClickedColumn>(WidgetRow))
	{
		DoubleClickedColumn->OnMouseButtonDoubleClick = MakeShared<FWidgetDoubleClickedColumn::FOnMouseButtonDoubleClick>();
		DoubleClickedColumn->OnMouseButtonDoubleClick->BindSPLambda(this, [this](FTedsRowHandle Row)
		{
			if (IsNavigableRow(Row))
			{
				NavigateTo(Row);
			}
			else
			{
				ContentSource->OnItemDoubleClicked(Row);
			}
		});
	}
}

void SNavigableContentView::BindTableViewerSelectionChanged(UE::Editor::DataStorage::RowHandle WidgetRow)
{
	using namespace UE::Editor::DataStorage;
	if (FTableViewerSelectionChangedColumn* SelectionChangedColumn = Storage->GetColumn<FTableViewerSelectionChangedColumn>(WidgetRow))
	{
		if (!SelectionChangedColumn->OnSelectionChanged)
		{
			SelectionChangedColumn->OnSelectionChanged = MakeShared<FSimpleMulticastDelegate>();
		}
		SelectionChangedColumn->OnSelectionChanged->AddSPLambda(this, [this]()
		{
			// The selection of the table viewer changes on each row which SelectRowsOnNextTick selects, so the panels wait for
			// the last one
			if (!PendingSelectionTicker.IsValid())
			{
				OnSelectionChanged.Broadcast();
			}
		});
	}
}

void SNavigableContentView::BindContextMenu(const TSharedRef<UE::Editor::DataStorage::ITableViewer>& Viewer)
{
	using namespace UE::Editor::DataStorage;
	if (FWidgetContextMenuColumn* ContextMenuColumn = Storage->GetColumn<FWidgetContextMenuColumn>(Viewer->GetWidgetRowHandle()))
	{
		ContextMenuColumn->OnContextMenuOpening = MakeShared<FOnContextMenuOpening>();
		ContextMenuColumn->OnContextMenuOpening->BindSPLambda(this, [this, WeakViewer = TWeakPtr<ITableViewer>(Viewer)]() -> TSharedPtr<SWidget>
		{
			const TSharedPtr<ITableViewer> PinnedViewer = WeakViewer.Pin();
			if (!PinnedViewer)
			{
				return nullptr;
			}
			TArray<RowHandle, TInlineAllocator<8>> SelectedRows;
			PinnedViewer->ForEachSelectedRow([&SelectedRows](RowHandle Row)
			{
				SelectedRows.Add(Row);
			});
			AskItemEditsAgain();
			return MakeItemContextMenu(SelectedRows);
		});
	}
}

TSharedPtr<SWidget> SNavigableContentView::MakeItemContextMenu(TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows,
	TFunction<void(UE::Editor::DataStorage::RowHandle)> BeginRename)
{
	using namespace TedsContentBrowser::Private;

	// The commands edit the items of SelectedRows, not the selection at the time of the click, as the selection can change while the menu
	// is open. A refresh can
	// replace the rows of the items meanwhile, so after each change of the items the commands find the rows of the same items again, and
	// edit no row when one of the items is gone
	struct FMenuRows
	{
		TArray<UE::Editor::DataStorage::RowHandle> SelectedRows;
		TArray<FString> PathKeys;
		TArray<UE::Editor::DataStorage::RowHandle> ResolvedRows;
		uint32 ItemEditRevision = 0;
	};
	const TSharedRef<FMenuRows> MenuRows = MakeShared<FMenuRows>();
	MenuRows->SelectedRows = SelectedRows;
	MenuRows->ResolvedRows = SelectedRows;
	MenuRows->ItemEditRevision = ItemEditRevision;
	MenuRows->PathKeys = GetPathKeysToResolve(SelectedRows);
	// GetPathKeysToResolve asks the content source for its extra items, and the content source can replace rows then, so the menu shows
	// the entries of the new rows
	if (!Algo::AllOf(SelectedRows, [this](UE::Editor::DataStorage::RowHandle Row) { return Storage->IsRowAvailable(Row); }))
	{
		MenuRows->ResolvedRows = ResolveRows(SelectedRows, MenuRows->PathKeys);
		if (MenuRows->ResolvedRows.IsEmpty())
		{
			return nullptr;
		}
	}
	const TArray<UE::Editor::DataStorage::RowHandle> ItemRows = MenuRows->ResolvedRows;
	auto GetMenuRows = [WeakView = TWeakPtr<const SNavigableContentView>(SharedThis(this)), MenuRows]()
	{
		const TSharedPtr<const SNavigableContentView> View = WeakView.Pin();
		// A refresh can remove a row with no OnItemsChanged after it, which keeps the same ItemEditRevision, so the rows are checked too
		const bool bAreRowsOutOfDate = View && (View->ItemEditRevision != MenuRows->ItemEditRevision
			|| !Algo::AllOf(MenuRows->ResolvedRows, [&View](UE::Editor::DataStorage::RowHandle Row) { return View->Storage->IsRowAvailable(Row); }));
		if (bAreRowsOutOfDate)
		{
			MenuRows->ItemEditRevision = View->ItemEditRevision;
			MenuRows->ResolvedRows = View->ResolveRows(MenuRows->SelectedRows, MenuRows->PathKeys);
		}
		return MenuRows->ResolvedRows;
	};
	const TSharedPtr<FUICommandList> MenuCommands = MakeItemEditCommands(SharedThis(this), MoveTemp(GetMenuRows),
		BeginRename ? MoveTemp(BeginRename) : MakeBeginRenameItem(SharedThis(this)));

	if (ItemRows.IsEmpty())
	{
		return MakeAddNewMenu();
	}
	const UE::Editor::DataStorage::RowHandle ListWidgetRow = TableViewer ? TableViewer->GetWidgetRowHandle() : UE::Editor::DataStorage::InvalidRowHandle;
	if (ItemRows.Contains(NewItemRow) || Algo::AnyOf(ItemRows, [this, ListWidgetRow](UE::Editor::DataStorage::RowHandle Row)
		{
			return TedsContentBrowser::Private::FindInlineRename(*Storage, ListWidgetRow, Row).IsValid();
		}))
	{
		return nullptr;
	}

	// One folder adds new items in it, as the folder menu of the Content Browser
	if (ItemRows.Num() == 1 && IsNavigableRow(ItemRows[0]))
	{
		if (UToolMenu* Menu = GenerateAddNewMenu({ ItemRows[0] }, MenuCommands))
		{
			FToolMenuSection ItemSection;
			ItemSection.InitSection("ItemEntries", FText::GetEmpty(), FToolMenuInsert());
			// A legacy section builds its own sections
			ItemSection.Construct.NewToolMenuDelegateLegacy = FNewToolMenuDelegateLegacy::CreateLambda(
				[WeakView = TWeakPtr<const SNavigableContentView>(SharedThis(this)), Rows = ItemRows](FMenuBuilder& MenuBuilder, UToolMenu*)
				{
					if (const TSharedPtr<const SNavigableContentView> View = WeakView.Pin())
					{
						View->FillItemEntries(MenuBuilder, Rows);
					}
				});
			// A generated menu keeps the order of its sections
			Menu->Sections.Insert(MoveTemp(ItemSection), 0);
			return UToolMenus::Get()->GenerateWidget(Menu);
		}
	}
	FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, MenuCommands);
	return FillItemEntries(MenuBuilder, ItemRows) ? MenuBuilder.MakeWidget() : TSharedPtr<SWidget>();
}

bool SNavigableContentView::FillItemEntries(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) const
{
	using namespace TedsContentBrowser::Private;

	bool bHasEntry = ContentSource->FillItemContextMenu(MenuBuilder, SelectedRows);
	const TArray<FString> PathKeys = GetFavoritePathKeys(SelectedRows);
	if (CanBeFavorites(SelectedRows))
	{
		// One entry, as in the folder menu of the Content Browser: Remove when every selected row shows its star, else Add, which adds the
		// rows which are no favorite yet. The entry keeps the paths, because a compile can replace the rows while the menu is open
		const FName ContentSourceName = FavoritesSourceName;
		const bool bAreAllFavorites = Algo::AllOf(SelectedRows, [this](UE::Editor::DataStorage::RowHandle Row)
		{
			return IsFavorite(Row);
		});
		MenuBuilder.BeginSection("Favorites", LOCTEXT("FavoritesSection", "Favorites"));
		MenuBuilder.AddMenuEntry(
			bAreAllFavorites ? LOCTEXT("RemoveFromFavorites", "Remove from Favorites") : LOCTEXT("AddToFavorites", "Add to Favorites"),
			bAreAllFavorites
				? LOCTEXT("RemoveFromFavoritesToolTip", "Removes the selection from the favorites.")
				: LOCTEXT("AddToFavoritesToolTip", "Adds the selection to the favorites."),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Star"),
			FUIAction(FExecuteAction::CreateLambda([ContentSourceName, PathKeys, bAreAllFavorites]()
			{
				if (bAreAllFavorites)
				{
					// The data storage can shut down while the menu is open
					if (UE::Editor::DataStorage::ICoreProvider* Storage = UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(UE::Editor::DataStorage::StorageFeatureName))
					{
						Favorites::RemoveFavorites(*Storage, ContentSourceName, PathKeys);
					}
				}
				else
				{
					Favorites::AddFavorites(ContentSourceName, PathKeys);
				}
			})),
			bAreAllFavorites ? FName("RemoveFromFavorites") : FName("AddToFavorites"));
		MenuBuilder.EndSection();
		bHasEntry = true;
	}
	if (!GetFavoritePathKeys(SelectedRows).IsEmpty())
	{
		AddPaletteMenuEntries(MenuBuilder, SelectedRows);
		AddCollectionMenuEntries(MenuBuilder, SelectedRows);
		bHasEntry = true;
	}
	return bHasEntry;
}

TSharedPtr<SWidget> SNavigableContentView::MakeAddNewMenu() const
{
	UToolMenu* Menu = GenerateAddNewMenu(GetCurrentFolders());
	return Menu ? UToolMenus::Get()->GenerateWidget(Menu) : TSharedPtr<SWidget>();
}

UToolMenu* SNavigableContentView::GenerateAddNewMenu(TArray<UE::Editor::DataStorage::RowHandle> Folders, const TSharedPtr<FUICommandList>& Commands) const
{
	using namespace UE::Editor::ContentBrowser;

	const FName MenuName = ContentSource->GetAddNewMenuName();
	UToolMenus* ToolMenus = UToolMenus::TryGet();
	// Without a folder, the new item would show nowhere
	if (Folders.IsEmpty() || MenuName.IsNone() || !ToolMenus || !ToolMenus->IsMenuRegistered(MenuName))
	{
		return nullptr;
	}

	UContentSourceAddNewMenuContext* Context = NewObject<UContentSourceAddNewMenuContext>();
	const UE::Editor::DataStorage::RowHandle TargetFolder = Folders[0];
	Context->CurrentFolders = MoveTemp(Folders);
	Context->BeginNewItem = [WeakView = TWeakPtr<SNavigableContentView>(ConstCastSharedRef<SNavigableContentView>(SharedThis(this))), TargetFolder](FNewItemRequest Request)
	{
		const TSharedPtr<SNavigableContentView> View = WeakView.Pin();
		if (!View)
		{
			return;
		}
		// The content source writes in the folder of the menu, so the item shows nowhere else
		if (!View->Storage->IsRowAvailable(TargetFolder))
		{
			return;
		}
		const TArray<UE::Editor::DataStorage::RowHandle>& CurrentFolders = View->GetCurrentFolders();
		if (CurrentFolders.IsEmpty() || CurrentFolders[0] != TargetFolder)
		{
			View->NavigateTo(TargetFolder);
		}
		View->BeginNewItem(MoveTemp(Request));
	};

	UToolMenu* Menu = ToolMenus->GenerateMenu(MenuName, FToolMenuContext(Commands, TSharedPtr<FExtender>(), Context));
	const bool bHasEntry = Menu && Algo::AnyOf(Menu->Sections, [](const FToolMenuSection& Section)
	{
		return !Section.Blocks.IsEmpty();
	});
	return bHasEntry ? Menu : nullptr;
}

void SNavigableContentView::BeginRenameItem(UE::Editor::DataStorage::RowHandle Row)
{
	using namespace UE::Editor::DataStorage;
	using TedsContentBrowser::Private::FNewItem;

	// The inline rename shows in the label of Row in the item list, so a row which a search or a refresh took out of the list has no rename
	if (!TableViewer || !ShownRows || !ShownRows->GetRows().Contains(Row) || !ContentSource->CanRenameItem(Row, /*NewName=*/ nullptr))
	{
		return;
	}
	RemoveNewItemRow(/*bUpdatesRows=*/ true);
	const TSharedRef<FNewItem> Item = MakeShared<FNewItem>();
	Item->DefaultName = GetItemName(Row);
	Item->CurrentName = Item->DefaultName;
	Item->VerifyName = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), Row](const FString& Name, FText& OutError)
	{
		const TSharedPtr<SNavigableContentView> View = WeakView.Pin();
		return View && TedsContentBrowser::Private::VerifyRenameName(*View, Row, Name, OutError);
	};
	// The inline rename ends before the rename runs, so the label shows the item again when the content source lists the renamed item
	Item->Commit = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), Row, DefaultName = Item->DefaultName](const FString& Name)
	{
		if (const TSharedPtr<SNavigableContentView> View = WeakView.Pin())
		{
			View->EndItemRename();
			// A rename to the same name changes no item, so the item is selected again, as after a cancel
			if (Name.Equals(DefaultName, ESearchCase::CaseSensitive))
			{
				View->SelectRowsOnNextTick({ Row });
			}
			TedsContentBrowser::Private::RenameItem(*View, Row, Name);
		}
	};
	// Selects the item again after a cancelled rename, as SAssetView does
	Item->Cancel = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), Row]()
	{
		if (const TSharedPtr<SNavigableContentView> View = WeakView.Pin())
		{
			View->EndItemRename();
			View->SelectRowsOnNextTick({ Row });
		}
	};
	// An open inline rename ends first, so its text box cannot commit once the new one replaces it
	EndItemRename();
	Storage->ChangeColumns(TableViewer->GetWidgetRowHandle()).AddData(FContentBrowserInlineRenameColumn{ .Row = Row, .ItemRow = Row, .Item = Item }).Commit();
	TedsContentBrowser::Private::NotifyInlineRenameChanged();
	// A selected row keeps its details in the Details panel while the inline rename has the focus, so the view clears the selection and
	// the pending selection
	SelectRowsOnNextTick({});
	TableViewer->ClearSelection();
	TableViewer->ScrollIntoView(Row);
}

void SNavigableContentView::EndItemRename()
{
	using namespace UE::Editor::DataStorage;

	const RowHandle WidgetRow = TableViewer ? TableViewer->GetWidgetRowHandle() : InvalidRowHandle;
	const FContentBrowserInlineRenameColumn* Column = Storage->IsRowAvailable(WidgetRow) ? Storage->GetColumn<FContentBrowserInlineRenameColumn>(WidgetRow) : nullptr;
	if (!Column)
	{
		return;
	}
	// The inline rename loses the focus when it goes, and bIsDone keeps that lost focus from a rename
	if (Column->Item)
	{
		Column->Item->bIsDone = true;
	}
	Storage->ChangeColumns(WidgetRow).Remove<FContentBrowserInlineRenameColumn>().Commit();
	TedsContentBrowser::Private::NotifyInlineRenameChanged();
}

void SNavigableContentView::EndItemRenameOfHiddenRow()
{
	using namespace UE::Editor::DataStorage;

	const RowHandle WidgetRow = TableViewer ? TableViewer->GetWidgetRowHandle() : InvalidRowHandle;
	const FContentBrowserInlineRenameColumn* Column = Storage->IsRowAvailable(WidgetRow) ? Storage->GetColumn<FContentBrowserInlineRenameColumn>(WidgetRow) : nullptr;
	if (!Column)
	{
		return;
	}
	// ChangedRows lists the rows of the item list before the sort, which only orders them. A new ChangedRows lists no row until its first
	// update
	const bool bIsListed = ChangedRows
		&& (ChangedRows->GetRevision() == QueryStack::IRowNode::UninitializedRevisionId || ChangedRows->GetRows().Contains(Column->Row));
	if (!Storage->IsRowAvailable(Column->Row) || !bIsListed)
	{
		EndItemRename();
	}
}

bool SNavigableContentView::HasInlineRename() const
{
	const UE::Editor::DataStorage::RowHandle WidgetRow = TableViewer ? TableViewer->GetWidgetRowHandle() : UE::Editor::DataStorage::InvalidRowHandle;
	return Storage->IsRowAvailable(NewItemRow) || (Storage->IsRowAvailable(WidgetRow) && Storage->HasColumns<FContentBrowserInlineRenameColumn>(WidgetRow));
}

uint32 SNavigableContentView::GetItemEditRevision() const
{
	return ItemEditRevision;
}

void SNavigableContentView::AskItemEditsAgain()
{
	++ItemEditRevision;
}

void SNavigableContentView::BeginNewItem(UE::Editor::ContentBrowser::FNewItemRequest Request)
{
	using namespace UE::Editor::DataStorage;
	using TedsContentBrowser::Private::FNewItem;

	RemoveNewItemRow(/*bUpdatesRows=*/ false);
	EndItemRename();
	const TableHandle Table = Storage->FindTable(UContentBrowserNewItemFactory::TableName);
	if (Table == InvalidTableHandle || !TableViewer)
	{
		return;
	}

	const TSharedRef<FNewItem> Item = MakeShared<FNewItem>();
	Item->DefaultName = Request.DefaultName;
	Item->CurrentName = Request.DefaultName;
	Item->Icon = Request.Icon;
	Item->VerifyName = MoveTemp(Request.VerifyName);
	// The row goes before Create, so the view is back to its rows when the content source lists the created item
	Item->Commit = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this)), Create = MoveTemp(Request.Create)](const FString& Name)
	{
		if (const TSharedPtr<SNavigableContentView> View = WeakView.Pin())
		{
			View->RemoveNewItemRow(/*bUpdatesRows=*/ true);
		}
		if (Create)
		{
			Create(Name);
		}
	};
	Item->Cancel = [WeakView = TWeakPtr<SNavigableContentView>(SharedThis(this))]()
	{
		if (const TSharedPtr<SNavigableContentView> View = WeakView.Pin())
		{
			View->RemoveNewItemRow(/*bUpdatesRows=*/ true);
		}
	};

	NewItemRow = Storage->AddRow(Table);
	NewItemFolderKey = CurrentFolders.IsEmpty() ? FString() : GetItemPathKey(CurrentFolders[0]);
	Storage->AddColumn(NewItemRow, FTypedElementLabelColumn{ .Label = Item->DefaultName });
	Storage->AddColumn(NewItemRow, FContentBrowserNewItemColumn{ .Item = Item });
	// A selected row keeps its details in the Details panel while the inline rename has the focus, so the view clears the selection and
	// the pending selection
	SelectRowsOnNextTick({});
	TableViewer->ClearSelection();
	UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
	// The deferred scroll of the table viewer reaches only a selected row, so the view scrolls once the row is listed, past a search
	// A few more ticks after, as the table viewer reads the rows on its own tick
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSPLambda(this, [this, Row = NewItemRow, TicksLeft = 30, ListedTicksLeft = 3](float) mutable
	{
		if (Row != NewItemRow || !TableViewer)
		{
			return false;
		}
		if (ShownRows && ShownRows->GetRows().Contains(Row))
		{
			TableViewer->ScrollIntoView(Row);
			return --ListedTicksLeft > 0; //-V547 The mutable lambda keeps its count between ticks
		}
		return IsSearchingOrSorting() || --TicksLeft > 0;
	}));
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::GetNewItemRow() const
{
	return Storage->IsRowAvailable(NewItemRow) ? NewItemRow : UE::Editor::DataStorage::InvalidRowHandle;
}

void SNavigableContentView::RemoveNewItemRow(bool bUpdatesRows)
{
	using namespace UE::Editor::DataStorage;

	if (NewItemRow == InvalidRowHandle)
	{
		return;
	}
	const RowHandle Row = NewItemRow;
	NewItemRow = InvalidRowHandle;
	if (Storage->IsRowAvailable(Row))
	{
		// The inline rename loses the focus when its row goes, and bIsDone keeps that lost focus from a commit of the name
		if (FContentBrowserNewItemColumn* Column = Storage->GetColumn<FContentBrowserNewItemColumn>(Row); Column && Column->Item)
		{
			Column->Item->bIsDone = true;
		}
		Storage->RemoveRow(Row);
	}
	if (bUpdatesRows)
	{
		UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
	}
}

void SNavigableContentView::AddCollectionMenuEntries(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) const
{
	using namespace TedsContentBrowser::Private;

	if (IsPalette())
	{
		return;
	}
	// A collection holds items, not locations
	TArray<UE::Editor::DataStorage::RowHandle> ItemRows(SelectedRows);
	ItemRows.RemoveAll([this](UE::Editor::DataStorage::RowHandle Row) { return IsNavigableRow(Row); });
	// Remove From needs a selected item which the active collection holds itself: the menu of a favorite in the sources tree also comes
	// here, and with Show Folders off the view also lists the items of the child collections
	const TSet<UE::Editor::DataStorage::RowHandle> HeldRows = IsStaticCollectionActive()
		? TSet<UE::Editor::DataStorage::RowHandle>(ContentSource->GetRowsInCollection(ActiveCollection.GetValue())) : TSet<UE::Editor::DataStorage::RowHandle>();
	const bool bCanRemoveFromCollection = ItemRows.ContainsByPredicate([&HeldRows](UE::Editor::DataStorage::RowHandle Row)
	{
		return HeldRows.Contains(Row);
	});
	const bool bCanManageCollections = Collections::CanManageCollections();
	if (ItemRows.IsEmpty() || (!bCanManageCollections && !bCanRemoveFromCollection))
	{
		return;
	}
	// The entries of FAssetContextMenu
	MenuBuilder.BeginSection("Collections", LOCTEXT("CollectionsSection", "Collections"));
	if (bCanManageCollections)
	{
		Collections::AddManageCollectionsEntry(MenuBuilder, ContentSource.ToSharedRef(), ItemRows);
	}
	if (bCanRemoveFromCollection)
	{
		MenuBuilder.AddMenuEntry(
			FText::Format(NSLOCTEXT("ContentBrowser", "RemoveFromCollectionFmt", "Remove From {0}"), FText::FromName(ActiveCollection->Name)),
			NSLOCTEXT("ContentBrowser", "RemoveFromCollection_ToolTip", "Removes the selected item from the current collection."),
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateLambda([ContentSource = ContentSource.ToSharedRef(), Collection = ActiveCollection.GetValue(), ItemRows]()
				{
					Collections::RemoveRowsFromCollection(*ContentSource, Collection, ItemRows);
				}),
				// As FAssetContextMenu::CanExecuteRemoveFromCollection
				FCanExecuteAction::CreateLambda([Collection = ActiveCollection.GetValue()]()
				{
					return !Collection.Container->IsReadOnly(Collection.Type);
				})));
	}
	MenuBuilder.EndSection();
}

void SNavigableContentView::AddPaletteMenuEntries(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) const
{
	using namespace TedsContentBrowser::Private;

	// A palette lists items, so folders are left out
	TArray<FString> PathKeys = GetFavoritePathKeys(SelectedRows);
	PathKeys.RemoveAll([](const FString& PathKey) { return PathKey.EndsWith(TEXT("/")); });
	if (PathKeys.IsEmpty())
	{
		return;
	}
	const FName BaseSource = FavoritesSourceName;
	MenuBuilder.BeginSection("Palettes", LOCTEXT("PalettesSection", "Palettes"));
	MenuBuilder.AddMenuEntry(
		LOCTEXT("SaveSelectionAsPalette", "Save Selection as Palette..."),
		LOCTEXT("SaveSelectionAsPaletteToolTip", "Makes a palette of the selected items, in the content sources bar."),
		FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Plus"),
		FUIAction(FExecuteAction::CreateLambda([BaseSource, PathKeys]()
		{
			FString Name;
			if (Palettes::PromptForName(LOCTEXT("NewPaletteTitle", "New Palette"), LOCTEXT("NewPaletteName", "My Palette"), Name))
			{
				Palettes::CreatePalette(BaseSource, Name, {}, FString(), PathKeys);
			}
		})));
	const TArray<FContentSourcePalette> PickedPalettes = Palettes::GetPickedPalettes(BaseSource);
	if (!PickedPalettes.IsEmpty())
	{
		MenuBuilder.AddSubMenu(
			LOCTEXT("AddToPalette", "Add to Palette"),
			LOCTEXT("AddToPaletteToolTip", "Adds the selected items to a palette of picked items."),
			FNewMenuDelegate::CreateLambda([PickedPalettes, PathKeys, CurrentPaletteId = PaletteId](FMenuBuilder& SubMenu)
			{
				for (const FContentSourcePalette& Palette : PickedPalettes)
				{
					if (Palette.Id == CurrentPaletteId)
					{
						continue;
					}
					SubMenu.AddMenuEntry(FText::FromString(Palette.DisplayName), FText(), FSlateIcon(),
						FUIAction(FExecuteAction::CreateLambda([PaletteId = Palette.Id, PathKeys]()
						{
							Palettes::AddToPalette(PaletteId, PathKeys);
						})));
				}
			}));
	}
	if (IsPalette() && PalettePathKeys.IsSet())
	{
		const bool bIsRecent = PaletteKind == Palettes::EPaletteKind::Recent;
		MenuBuilder.AddMenuEntry(
			bIsRecent ? LOCTEXT("RemoveFromRecent", "Remove from Recent") : LOCTEXT("RemoveFromPalette", "Remove from Palette"),
			FText(),
			FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Delete"),
			FUIAction(FExecuteAction::CreateLambda([bIsRecent, BaseSource, CurrentPaletteId = PaletteId, PathKeys]()
			{
				if (bIsRecent)
				{
					Palettes::RemoveRecent(BaseSource, PathKeys);
				}
				else
				{
					Palettes::RemoveFromPalette(CurrentPaletteId, PathKeys);
				}
			})));
	}
	MenuBuilder.EndSection();
}

void SNavigableContentView::ReadPaletteContents()
{
	using namespace TedsContentBrowser::Private;

	const TOptional<Palettes::FPaletteContents> Contents = Palettes::GetContents(PaletteId);
	PalettePathKeys = Contents.IsSet() ? Contents->PathKeys : TOptional<TArray<FString>>();
	if (!Contents.IsSet() || !IsSearchPalette())
	{
		return;
	}
	TGuardValue<bool> ReadingGuard(bIsReadingPaletteSearch, true);
	// The saved search first, for the form the search gives its queries
	Search->SetSearchBadges(Contents->SearchQueries, {});
	LoadSearchPills(*Search, Contents->SearchPills);
	Search->CommitSearchText(FText::FromString(Contents->SearchText));
	SavedPaletteQueries = Search->GetActiveSearchBadgeQueries();
	SavedPaletteQueries.Sort();
	SavedPaletteText = Search->GetFilteringSearchText();
	SavedPalettePills = MakeSavedSearchPills(*Search);
	if (const Palettes::FUnsavedPaletteSearch* Unsaved = Palettes::FindUnsavedSearch(PaletteId))
	{
		Search->SetSearchBadges(Unsaved->SearchQueries, Unsaved->InactiveSearchQueries);
		LoadSearchPills(*Search, Unsaved->SearchPills);
		Search->SetSearchText(FText::FromString(Unsaved->EditedText));
	}
}

bool SNavigableContentView::IsSearchPalette() const
{
	return IsPalette() && PaletteKind == TedsContentBrowser::Private::Palettes::EPaletteKind::Custom && !PalettePathKeys.IsSet();
}

void SNavigableContentView::UpdateUnsavedPaletteSearch()
{
	using namespace TedsContentBrowser::Private;

	if (bIsReadingPaletteSearch || !IsSearchPalette())
	{
		return;
	}
	TArray<FString> Queries = Search->GetActiveSearchBadgeQueries();
	FString Text = Search->GetFilteringSearchText();
	TArray<FNavigableContentViewSearchPill> Pills = MakeSavedSearchPills(*Search);
	Queries.Sort();
	if (Queries == SavedPaletteQueries && Text.Equals(SavedPaletteText, ESearchCase::CaseSensitive) && Pills == SavedPalettePills)
	{
		Palettes::SetUnsavedSearch(PaletteId, {});
		return;
	}
	Palettes::SetUnsavedSearch(PaletteId, Palettes::FUnsavedPaletteSearch{
		.SearchQueries = Search->GetSearchBadgeQueries(),
		.InactiveSearchQueries = Search->GetInactiveSearchBadgeQueries(),
		.SearchText = MoveTemp(Text),
		.EditedText = Search->GetSearchText().ToString(),
		.SearchPills = MoveTemp(Pills) });
}

TArray<FString> SNavigableContentView::GetBadgeQueriesToSave(bool bLeavesOutPinnedQueries) const
{
	using namespace UE::Editor::DataStorage;

	auto IsSaved = [this, bLeavesOutPinnedQueries](FStringView Query) { return !bLeavesOutPinnedQueries || !IsQueryPinned(Query) || IsCollectionSearchQuery(Query); };
	TArray<FString> Queries = Search->GetActiveSearchBadgeQueries();
	Queries.RemoveAll([&IsSaved](const FString& Query) { return !IsSaved(Query); });
	// A path which hides its rows sets no scope, nor a pinned path left out. An active collection sets no location either, as
	// SContentBrowser saves only the search text while a collection shows
	const bool bHasPath = Algo::AnyOf(Search->GetSearchBadges(), [&IsSaved](const TedsContentBrowser::Private::FSearchBadgeQuery& Badge)
	{
		return Badge.bIsActive && !Badge.bHidesRows && Badge.Key.Equals(TEXT("path"), ESearchCase::IgnoreCase) && IsSaved(Badge.GetQueryText());
	});
	if (bHasPath || !ContentSource || !NavigationHistory.IsValidIndex(HistoryIndex) || ActiveCollection.IsSet())
	{
		return Queries;
	}
	TArray<FString> PathQueries;
	for (int32 FolderIndex = 0; FolderIndex < NavigationHistory[HistoryIndex].FolderPaths.Num(); ++FolderIndex)
	{
		const RowHandle Folder = ResolveHistoryFolder(HistoryIndex, FolderIndex);
		if (Folder == InvalidRowHandle)
		{
			continue;
		}
		// The root lists every row, so the palette needs no path
		const FString FolderPath = GetItemPath(Folder);
		if (FolderPath == TEXT("/"))
		{
			return Queries;
		}
		// Only a path which matches the folder itself, as a folder of the tree, such as All, can have no path in the content source
		const TOptional<UE::Editor::ContentBrowser::FSearchFilter> PathFilter = !FolderPath.IsEmpty()
			? ContentSource->MakeSearchFilter(TEXTVIEW("path"), FolderPath) : TOptional<UE::Editor::ContentBrowser::FSearchFilter>();
		if (PathFilter.IsSet() && PathFilter->PassesFilter && PathFilter->PassesFilter(Folder))
		{
			PathQueries.AddUnique(TEXT("path:") + FolderPath);
		}
	}
	Queries.Append(MoveTemp(PathQueries));
	return Queries;
}

TSharedRef<SWidget> SNavigableContentView::MakeSaveSearchMenu()
{
	FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
	MenuBuilder.BeginSection("NewPalette", LOCTEXT("NewPaletteMenuHeading", "New Palette"));
	MenuBuilder.AddMenuEntry(
		LOCTEXT("SaveAsPalette", "Save as Palette"),
		LOCTEXT("SaveAsPaletteToolTip", "Save this search as a palette in the content sources bar"),
		FSlateIcon(),
		FUIAction(FExecuteAction::CreateSP(this, &SNavigableContentView::SaveSearchAsPalette)));
	MenuBuilder.EndSection();
	TedsContentBrowser::Private::Collections::AddSaveSearchEntries(MenuBuilder, MakeDynamicCollectionQuery(),
		[WeakThis = TWeakPtr<SNavigableContentView>(SharedThis(this))](const TedsContentBrowser::Private::Collections::FNewCollection& NewCollection)
		{
			if (const TSharedPtr<SNavigableContentView> PinnedThis = WeakThis.Pin())
			{
				// The new collection is named in the tree, so the Sources panel and its Collections section show, as SContentBrowser opens
				// its collection view
				PinnedThis->SetShowSetting(PinnedThis->bShowSourcesPanel, true);
				PinnedThis->SetShowsCollections(true);
				PinnedThis->OnSearchSavedAsCollection.Broadcast(NewCollection);
			}
		});
	return MenuBuilder.MakeWidget();
}

void SNavigableContentView::SaveSearchAsPalette()
{
	using namespace TedsContentBrowser::Private;

	TArray<FString> Queries = GetBadgeQueriesToSave(/*bLeavesOutPinnedQueries=*/ false);
	FString Text = Search->GetFilteringSearchText();
	TArray<FNavigableContentViewSearchPill> Pills = MakeSavedSearchPills(*Search, /*bOnlyActive*/ true);
	FString DefaultName = Text;
	if (DefaultName.IsEmpty())
	{
		DefaultName = !Pills.IsEmpty() ? Search->MakeSearchPillName(Pills[0].Queries) : (!Queries.IsEmpty() ? Queries.Last() : FString());
	}
	FString Name;
	if (Palettes::PromptForName(LOCTEXT("NewPaletteTitle", "New Palette"), FText::FromString(DefaultName), Name))
	{
		Palettes::CreatePalette(FavoritesSourceName, Name, MoveTemp(Queries), MoveTemp(Text), {}, MoveTemp(Pills));
	}
}

FReply SNavigableContentView::OnTileDragDetected(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent)
{
	using namespace UE::Editor::DataStorage;

	TArray<FAssetData> Assets;
	TArray<RowHandle> AssetRows;
	TedsContentBrowser::Private::FContentSourceDraggedRows DraggedRows;
	for (const RowHandle Row : GetSelectedRows())
	{
		FAssetData AssetData;
		if (!ContentSource->GetDragAssetData(Row, AssetData))
		{
			const FAssetDataColumn_Experimental* AssetColumn = Storage->GetColumn<FAssetDataColumn_Experimental>(Row);
			AssetData = AssetColumn ? AssetColumn->AssetData : FAssetData();
		}
		if (AssetData.IsValid())
		{
			Assets.Add(MoveTemp(AssetData));
			AssetRows.Add(Row);
		}
		// A location, or an item with no asset data, drags its row and its name, so a drop on a location of the content source moves or
		// copies it, as in SAssetView. A view with no hierarchy has no location to drop on
		else if (Hierarchy.IsSet())
		{
			(IsNavigableRow(Row) ? DraggedRows.LocationNames : DraggedRows.ItemNames).Add(FText::FromString(GetItemName(Row)));
		}
		else
		{
			continue;
		}
		DraggedRows.Rows.Add(Row);
	}
	if (DraggedRows.Rows.IsEmpty())
	{
		return FReply::Unhandled();
	}
	DraggedRows.PathKeys = GetPathKeysToResolve(DraggedRows.Rows);
	return FReply::Handled().BeginDragDrop(TedsContentBrowser::Private::MakeContentSourceDragDropOp(
		MoveTemp(Assets), FavoritesSourceName, GetFavoritePathKeys(AssetRows), MoveTemp(DraggedRows)));
}

TSharedRef<SWidget> SNavigableContentView::MakeHierarchyView()
{
	using namespace TedsContentBrowser::Private;

	const FPanelWidgets DetailsWidgets = MakePanel(UNavigableContentViewPanelFactory::GetDetailsPanelPurpose());
	DetailsPanel = DetailsWidgets.Panel;
	DetailsPanelContent = DetailsWidgets.Container;
	const FPanelWidgets FiltersWidgets = MakePanel(UNavigableContentViewPanelFactory::GetFiltersPanelPurpose());
	FiltersPanel = FiltersWidgets.Panel;
	// Under a header, as the areas of the Sources panel
	FiltersPanelContent = SNew(SBorder)
		.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
		.Padding(2.f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			[
				SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
				.Padding(SourceTreeHeaderPadding)
				[
					MakeAreaHeaderTitle(LOCTEXT("FiltersHeader", "Filters"))
				]
			]
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			[
				SNew(SBorder)
				.BorderImage(FAppStyle::GetBrush("Brushes.Recessed"))
				[
					FiltersWidgets.Container
				]
			]
		];
	const TSharedRef<SWidget> SourcesPanel = MakeSourcesPanel();
	ContentPanelWidget = MakeContentPanel();

	// The splitter of SContentBrowser: the Sources and Filters panels keep their widths, which only a drag changes, and the items take
	// the rest. The widths are saved once at the end of a drag, as OnSlotResized runs on each move of the mouse
	const FSplitterStyle* SplitterStyle = GetContentBrowserSplitterStyle();
	SAssignNew(PanelsSplitter, SSplitter)
		.Style(SplitterStyle)
		.PhysicalSplitterHandleSize(2.f)
		.HitDetectionSplitterHandleSize(8.f)
		.OnSplitterFinishedResizing(this, &SNavigableContentView::SaveSettings)
		+ SSplitter::Slot()
		.Resizable(true)
		.SizeRule(SSplitter::SizeToContent)
		.OnSlotResized_Lambda([this](float NewSize)
		{
			SourcesPanelWidth = NewSize;
		})
		[
			SNew(SBox)
			.WidthOverride_Lambda([this]()
			{
				return FOptionalSize(SourcesPanelWidth);
			})
			.Visibility_Lambda([this]()
			{
				return ShowsSourcesPanel() ? EVisibility::Visible : EVisibility::Collapsed;
			})
			[
				SourcesPanel
			]
		]
		+ SSplitter::Slot()
		.MinSize(TedsContentBrowser::Private::FiltersMinWidth)
		.Resizable(true)
		.SizeRule(SSplitter::SizeToContent)
		.OnSlotResized_Lambda([this](float NewSize)
		{
			FiltersPanelWidth = NewSize;
		})
		[
			SNew(SBox)
			.WidthOverride_Lambda([this]()
			{
				return FOptionalSize(FiltersPanelWidth);
			})
			.Visibility_Lambda([this]()
			{
				return ShowsFiltersPanel() ? EVisibility::Visible : EVisibility::Collapsed;
			})
			[
				FiltersPanelContent.ToSharedRef()
			]
		]
		+ SSplitter::Slot()
		.Value(1.f)
		[
			ContentPanelWidget.ToSharedRef()
		];

	// The details right of the other panels, or below them in a view too narrow for both
	SAssignNew(DetailsSplitter, SSplitter)
		.Orientation(bIsDetailsBelow ? Orient_Vertical : Orient_Horizontal)
		.Style(SplitterStyle)
		.PhysicalSplitterHandleSize(2.f)
		.HitDetectionSplitterHandleSize(8.f)
		.OnSplitterFinishedResizing(this, &SNavigableContentView::SaveSettings)
		+ SSplitter::Slot()
		.Value(1.f - DetailsPanelSize)
		[
			PanelsSplitter.ToSharedRef()
		]
		+ SSplitter::Slot()
		.Value_Lambda([this]()
		{
			return DetailsPanelSize;
		})
		.OnSlotResized_Lambda([this](float NewSize)
		{
			DetailsPanelSize = NewSize;
		})
		.MinSize(TAttribute<float>::CreateSPLambda(this, [this]()
		{
			return bIsDetailsBelow ? DetailsMinHeight : GetDetailsMinWidth();
		}))
		[
			SNew(SBox)
			.Visibility_Lambda([this]()
			{
				return ShowsDetailsPanel() ? EVisibility::Visible : EVisibility::Collapsed;
			})
			[
				DetailsPanelContent.ToSharedRef()
			]
		];
	// The panels were built before the splitters, which can show them
	UpdatePanelsShown();
	return SNew(SBox)
		.Visibility(this, &SNavigableContentView::GetHierarchyViewVisibility)
		[
			DetailsSplitter.ToSharedRef()
		];
}

TSharedRef<SWidget> SNavigableContentView::MakeSourcesPanel()
{
	const FPanelWidgets NavigationTreeWidgets = MakePanel(UNavigableContentViewPanelFactory::GetNavigationTreePanelPurpose());
	NavigationTreePanel = NavigationTreeWidgets.Panel;
	// The sources panel border of SContentBrowser
	return SNew(SBorder)
		.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
		.Padding(2.f)
		[
			NavigationTreeWidgets.Container
		];
}

bool SNavigableContentView::IsSourcesSectionExpanded(ESourcesSection Section) const
{
	switch (Section)
	{
	case ESourcesSection::Favorites:
		return bFavoritesSectionExpanded;
	case ESourcesSection::Tree:
		return bTreeSectionExpanded;
	case ESourcesSection::ReadOnlyTree:
		return bReadOnlyTreeSectionExpanded;
	case ESourcesSection::Collections:
		return bCollectionsSectionExpanded;
	}
	return true;
}

void SNavigableContentView::ToggleSourcesSection(ESourcesSection Section)
{
	bool* bExpanded = &bFavoritesSectionExpanded;
	switch (Section)
	{
	case ESourcesSection::Favorites:
		break;
	case ESourcesSection::Tree:
		bExpanded = &bTreeSectionExpanded;
		break;
	case ESourcesSection::ReadOnlyTree:
		bExpanded = &bReadOnlyTreeSectionExpanded;
		break;
	case ESourcesSection::Collections:
		bExpanded = &bCollectionsSectionExpanded;
		break;
	}
	*bExpanded = !*bExpanded;
	SaveSettings();
}

void SNavigableContentView::SetSourcesSectionExpanded(ESourcesSection Section, bool bExpanded)
{
	if (IsSourcesSectionExpanded(Section) != bExpanded)
	{
		ToggleSourcesSection(Section);
	}
}

float SNavigableContentView::GetDetailsMinWidth() const
{
	const float ButtonsWidth = DetailsPanelContent ? DetailsPanelContent->GetDesiredSize().X : 0.f;
	return FMath::Max(ButtonsWidth, TedsContentBrowser::Private::DetailsMinWidth);
}

bool SNavigableContentView::IsDetailsBelowForWidth(float Width) const
{
	// The items take what the details and the shown left panels leave
	const float ItemsWidth = Width - GetDetailsMinWidth() - (ShowsSourcesPanel() ? SourcesPanelWidth : 0.f) - (ShowsFiltersPanel() ? FiltersPanelWidth : 0.f);
	return ItemsWidth < TedsContentBrowser::Private::ItemsMinWidth;
}

void SNavigableContentView::UpdatePanelsShown()
{
	const bool bIsFiltersPanelShown = ShowsFiltersPanel();
	if (bIsFiltersPanelShown != bWasFiltersPanelShown)
	{
		bWasFiltersPanelShown = bIsFiltersPanelShown;
		OnFiltersPanelShownChanged.Broadcast();
	}
	const bool bIsDetailsPanelShown = ShowsDetailsPanel();
	if (bIsDetailsPanelShown != bWasDetailsPanelShown)
	{
		bWasDetailsPanelShown = bIsDetailsPanelShown;
		OnDetailsPanelShownChanged.Broadcast();
	}
}

SNavigableContentView::FPanelWidgets SNavigableContentView::MakePanel(const UE::Editor::DataStorage::IUiProvider::FPurposeID& Purpose)
{
	using namespace UE::Editor::DataStorage;

	IUiProvider* StorageUi = GetMutableDataStorageFeature<IUiProvider>(UiFeatureName);
	if (!StorageUi)
	{
		return { .Container = SNullWidget::NullWidget };
	}
	IUiProvider::FWidgetConstructorPtr PanelConstructor;
	StorageUi->CreateWidgetConstructors(StorageUi->FindPurpose(Purpose), FMetaDataView(),
		[&PanelConstructor](IUiProvider::FWidgetConstructorPtr Constructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>>)
		{
			PanelConstructor = MoveTemp(Constructor);
			return false;
		});
	if (!PanelConstructor)
	{
		return { .Container = SNullWidget::NullWidget };
	}
	// The widget table removes the widget row with its widget
	const RowHandle WidgetRow = Storage->AddRow(StorageUi->GetWidgetTable());
	Storage->ChangeColumns(WidgetRow).AddData(FNavigableContentViewColumn{ .View = SharedThis(this) }).Commit();
	const TSharedPtr<SWidget> Container = StorageUi->ConstructWidget(WidgetRow, *PanelConstructor, FMetaDataView());
	if (!Container)
	{
		Storage->RemoveRow(WidgetRow);
		return { .Container = SNullWidget::NullWidget };
	}
	const FTypedElementSlateWidgetReferenceColumn* WidgetReference = Storage->GetColumn<FTypedElementSlateWidgetReferenceColumn>(WidgetRow);
	return { .Container = Container.ToSharedRef(), .Panel = WidgetReference ? WidgetReference->Widget : TWeakPtr<SWidget>() };
}

TSharedRef<SWidget> SNavigableContentView::MakeContentPanel()
{
	using namespace UE::Editor::DataStorage;

	SAssignNew(TableViewerBox, SBox)
	[
		TableViewer ? TableViewer->AsWidget() : SNullWidget::NullWidget
	];

	TSharedRef<SVerticalBox> ContentPanel = SNew(SVerticalBox);
	// A palette has no folders to go to
	const bool bShowsNavigation = Hierarchy.IsSet() && !IsPalette();
	const bool bHasToolbar = bShowsNavigation || bShowViewSettings;
	if (bHasToolbar)
	{
		TSharedRef<SHorizontalBox> Toolbar = SNew(SHorizontalBox);
		// The Add button of SContentBrowser, which a content source has no access to: SContentBrowser shows it with the Project
		// content source only
		const FName AddNewMenuName = ContentSource->GetAddNewMenuName();
		if (bShowsNavigation && !AddNewMenuName.IsNone() && UToolMenus::Get()->IsMenuRegistered(AddNewMenuName))
		{
			Toolbar->AddSlot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(0.f, 0.f, 8.f, 0.f)
				[
					SNew(SPositiveActionButton)
					.Icon(FAppStyle::Get().GetBrush("Icons.Plus"))
					.Text(LOCTEXT("AddButton", "Add"))
					.ToolTipText(LOCTEXT("AddButtonToolTip", "Create new content in the current folder."))
					.OnGetMenuContent_Lambda([this]() -> TSharedRef<SWidget>
					{
						if (const TSharedPtr<SWidget> Menu = MakeAddNewMenu())
						{
							return Menu.ToSharedRef();
						}
						FMenuBuilder EmptyMenu(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
						EmptyMenu.AddMenuEntry(LOCTEXT("NothingToAdd", "Nothing to add here"), FText::GetEmpty(), FSlateIcon(),
							FUIAction(FExecuteAction(), FCanExecuteAction::CreateLambda([]() { return false; })));
						return EmptyMenu.MakeWidget();
					})
				];
		}
		if (bShowsNavigation)
		{
			// The Back and Forward buttons of SContentBrowser, left of the navigation bar
			auto AddHistoryButton = [this, &Toolbar](int32 Direction, FName IconName)
			{
				Toolbar->AddSlot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					[
						SNew(SButton)
						.ButtonStyle(FAppStyle::Get(), "SimpleButton")
						.ToolTipText_Lambda([this, Direction]()
						{
							return GetHistoryToolTip(Direction);
						})
						.IsEnabled_Lambda([this, Direction]()
						{
							return Direction < 0 ? CanGoBack() : CanGoForward();
						})
						.OnClicked_Lambda([this, Direction]()
						{
							Direction < 0 ? GoBack() : GoForward();
							return FReply::Handled();
						})
						[
							SNew(SImage)
							.Image(FAppStyle::Get().GetBrush(IconName))
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
					];
			};
			AddHistoryButton(-1, TEXT("Icons.CircleArrowLeft"));
			AddHistoryButton(1, TEXT("Icons.CircleArrowRight"));
			const FPanelWidgets NavigationBarWidgets = MakePanel(UNavigableContentViewPanelFactory::GetNavigationBarPanelPurpose());
			NavigationBarPanel = NavigationBarWidgets.Panel;
			Toolbar->AddSlot()
				.FillWidth(1.f)
				.VAlign(VAlign_Center)
				.Padding(8.f, 0.f, 0.f, 0.f)
				[
					NavigationBarWidgets.Container
				];
		}
		else
		{
			Toolbar->AddSlot()
				.FillWidth(1.f)
				[
					SNew(SSpacer)
				];
		}
		// The toggles of the Sources and Details panels
		if (bShowViewSettings && HasFiltersPanel())
		{
			auto AddPanelToggle = [this, &Toolbar](const FSlateBrush* HideIcon, const FSlateBrush* ShowIcon, TFunction<bool()> IsShown, TFunction<void()> Toggle, FText HideToolTip, FText ShowToolTip)
			{
				Toolbar->AddSlot()
					.AutoWidth()
					.VAlign(VAlign_Center)
					[
						SNew(SButton)
						.ButtonStyle(FAppStyle::Get(), "SimpleButton")
						.ToolTipText_Lambda([IsShown, HideToolTip, ShowToolTip]()
						{
							return IsShown() ? HideToolTip : ShowToolTip;
						})
						.OnClicked_Lambda([Toggle]()
						{
							Toggle();
							return FReply::Handled();
						})
						[
							SNew(SImage)
							.Image_Lambda([IsShown, HideIcon, ShowIcon]()
							{
								return IsShown() ? HideIcon : ShowIcon;
							})
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
					];
			};
			AddPanelToggle(TedsContentBrowser::Private::GetContentBrowserBrush("ContentBrowser.Sources.PanelIcon.Opened"), TedsContentBrowser::Private::GetContentBrowserBrush("ContentBrowser.Sources.PanelIcon.Closed"),
				[this]() { return ShowsSourcesPanel(); },
				[this]() { ToggleSourcesPanel(); },
				LOCTEXT("HideSourcesPanelToolTip", "Hide Sources panel"),
				LOCTEXT("ShowSourcesPanelToolTip", "Show Sources panel"));
			AddPanelToggle(TedsContentBrowser::Private::GetContentBrowserBrush("ContentBrowser.Details.PanelIcon.Opened"), TedsContentBrowser::Private::GetContentBrowserBrush("ContentBrowser.Details.PanelIcon.Closed"),
				[this]() { return ShowsDetailsPanel(); },
				[this]() { ToggleDetailsPanel(); },
				LOCTEXT("HideDetailsPanelToolTip", "Hide Details panel"),
				LOCTEXT("ShowDetailsPanelToolTip", "Show Details panel"));
		}
		// The Dock in Layout button of the drawer of SContentBrowser
		if (!ContentBrowserName.IsNone() && IContentBrowserSingleton::Get().IsContentBrowserDrawer(ContentBrowserName))
		{
			Toolbar->AddSlot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					SNew(SButton)
					.ButtonStyle(FAppStyle::Get(), "SimpleButton")
					.ToolTipText(LOCTEXT("DockInLayout_Tooltip", "Docks this content browser in the current layout, showing the content source of the drawer.\nThe drawer will still be usable as a temporary browser."))
					.OnClicked_Lambda([]()
					{
						IContentBrowserSingleton::Get().DockContentBrowserDrawer();
						return FReply::Handled();
					})
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot()
						.AutoWidth()
						.VAlign(VAlign_Center)
						.Padding(4.f, 0.f)
						[
							SNew(SImage)
							.Image(FAppStyle::Get().GetBrush("Icons.Layout"))
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
						+ SHorizontalBox::Slot()
						.VAlign(VAlign_Center)
						.Padding(4.f, 0.f)
						[
							SNew(STextBlock)
							.Text(LOCTEXT("DockInLayout", "Dock in Layout"))
							.ColorAndOpacity(FSlateColor::UseForeground())
						]
					]
				];
		}
		if (bShowViewSettings)
		{
			Toolbar->AddSlot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				[
					// The view options button of SContentBrowser: the gear icon only
					SNew(SComboButton)
					.ComboButtonStyle(&FAppStyle::Get().GetWidgetStyle<FComboButtonStyle>("SimpleComboButtonWithIcon"))
					.OnGetMenuContent(this, &SNavigableContentView::MakeSettingsMenu)
					.HasDownArrow(false)
					.ToolTipText(LOCTEXT("SettingsButtonToolTip", "View Options"))
					.ButtonContent()
					[
						SNew(SImage)
						.Image(FAppStyle::Get().GetBrush("Icons.Settings"))
						.ColorAndOpacity(FSlateColor::UseForeground())
					]
				];
		}
		ContentPanel->AddSlot()
			.AutoHeight()
			.Padding(3.f, 4.f, 3.f, 0.f)
			[
				Toolbar
			];
	}
	const FPanelWidgets SearchWidgets = MakePanel(UNavigableContentViewPanelFactory::GetSearchPanelPurpose());
	SearchPanel = SearchWidgets.Panel;
	// The paddings of SContentBrowser: its toolbar border (3, 4), the rows of its toolbar 2 apart, and its asset view 2 from the sides
	ContentPanel->AddSlot()
		.AutoHeight()
		.Padding(3.f, bHasToolbar ? 2.f : 4.f, 3.f, 4.f)
		[
			// The search panel shows the buttons of MakeSearchButtons after its search box
			SearchWidgets.Panel.IsValid() ? SearchWidgets.Container : MakeSearchButtons()
		];
	// The progress bar of SAssetView above its items, while the search tests the rows
	ContentPanel->AddSlot()
		.AutoHeight()
		.Padding(2.f, 0.f)
		[
			SNew(SBox)
			.Visibility_Lambda([this]()
			{
				return IsSearching() ? EVisibility::SelfHitTestInvisible : EVisibility::Collapsed;
			})
			.HeightOverride(2.f)
			[
				SNew(SProgressBar)
				.Percent(this, &SNavigableContentView::GetSearchProgress)
				.BorderPadding(FVector2D(0.f, 0.f))
			]
		];
	ContentPanel->AddSlot()
		.FillHeight(1.f)
		.Padding(2.f, 0.f)
		[
			TableViewerBox.ToSharedRef()
		];
	// The item count at the bottom of SContentBrowser, with its paddings
	ContentPanel->AddSlot()
		.AutoHeight()
		.Padding(0.f, 2.f, 0.f, 0.f)
		[
			SNew(SBorder)
			.BorderImage(FAppStyle::GetBrush("Brushes.Panel"))
			.Padding(3.f)
			[
				SNew(SBox)
				.Padding(4.f, 0.f, 4.f, 0.f)
				[
					SNew(STextBlock)
					.Text(this, &SNavigableContentView::GetItemCountText)
				]
			]
		];
	return ContentPanel;
}

TSharedRef<SWidget> SNavigableContentView::MakeSearchButtons()
{
	return SNew(SHorizontalBox)
		// Switches between Grid and List, which the Settings menu also sets. A narrow view hides it so the search box keeps its width
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(4.f, 0.f, 0.f, 0.f)
		[
			SNew(SButton)
			.ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.Visibility_Lambda([this]()
			{
				constexpr float MinWidthForViewTypes = 520.f;
				return bShowViewSettings && !IsPalette() && GetTickSpaceGeometry().GetLocalSize().X >= MinWidthForViewTypes
					? EVisibility::Visible : EVisibility::Collapsed;
			})
			.ToolTipText_Lambda([this]()
			{
				return ViewType == EAssetViewType::Tile ? LOCTEXT("SwitchToListViewToolTip", "Switch to the List view")
					: LOCTEXT("SwitchToGridViewToolTip", "Switch to the Grid view");
			})
			.OnClicked_Lambda([this]()
			{
				SetViewType(ViewType == EAssetViewType::Tile ? EAssetViewType::List : EAssetViewType::Tile);
				return FReply::Handled();
			})
			[
				// The view a click switches to
				SNew(SImage)
				.Image_Lambda([this]()
				{
					return ViewType == EAssetViewType::Tile ? FAppStyle::GetBrush("DetailsView.EditRawProperties") : TedsContentBrowser::Private::GetContentBrowserBrush("ContentBrowser.GridViewIcon");
				})
				.ColorAndOpacity(FSlateColor::UseForeground())
			]
		]
		// The Sort button of the Content Browser after the search box, only in the Grid view, which has no column headers
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(4.f, 0.f, 0.f, 0.f)
		[
			SNew(SComboButton)
			.Visibility_Lambda([this]()
			{
				return (NameSorter && ViewType == EAssetViewType::Tile) ? EVisibility::Visible : EVisibility::Collapsed;
			})
			.ComboButtonStyle(&FAppStyle::Get().GetWidgetStyle<FComboButtonStyle>("SimpleComboButton"))
			.ToolTipText(LOCTEXT("SortButtonToolTip", "Sort the items"))
			.OnGetMenuContent(this, &SNavigableContentView::MakeSortMenu)
			.ButtonContent()
			[
				SNew(SImage)
				.Image_Lambda([this]()
				{
					return FAppStyle::GetBrush(bSortGridDescending ? "Icons.SortUp" : "Icons.SortDown");
				})
				.ColorAndOpacity(FSlateColor::UseForeground())
			]
		]
		// Saves the changed search of the palette of the view. A palette always shows it, enabled while its search has unsaved changes
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(4.f, 0.f, 0.f, 0.f)
		[
			SNew(SButton)
			.ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.ToolTipText_Lambda([this]()
			{
				return TedsContentBrowser::Private::Palettes::FindUnsavedSearch(PaletteId)
					? LOCTEXT("SavePaletteSearchToolTip", "Save the changes to the search of this palette")
					: LOCTEXT("PaletteSearchSavedToolTip", "The search of this palette has no unsaved changes");
			})
			.Visibility_Lambda([this]()
			{
				return IsSearchPalette() ? EVisibility::Visible : EVisibility::Collapsed;
			})
			// A search with nothing in it lists picked items, so it is not saved
			.IsEnabled_Lambda([this]()
			{
				return TedsContentBrowser::Private::Palettes::CanSaveUnsavedSearch(PaletteId);
			})
			.OnClicked_Lambda([this]()
			{
				TedsContentBrowser::Private::Palettes::SaveUnsavedSearch(PaletteId);
				return FReply::Handled();
			})
			[
				SNew(SImage)
				.Image_Lambda([this]()
				{
					return FAppStyle::Get().GetBrush(TedsContentBrowser::Private::Palettes::FindUnsavedSearch(PaletteId) ? "Icons.SaveChanged" : "Icons.Save");
				})
				.ColorAndOpacity(FSlateColor::UseForeground())
			]
		]
		// Saves the search as a palette of the content sources bar or as a dynamic collection, as the save search menu of SContentBrowser
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(4.f, 0.f, 0.f, 0.f)
		[
			SNew(SComboButton)
			.ComboButtonStyle(&FAppStyle::Get().GetWidgetStyle<FComboButtonStyle>("SimpleComboButton"))
			.HasDownArrow(false)
			.ToolTipText(LOCTEXT("SaveSearchToolTip", "Save this search as a palette in the content sources bar, or as a dynamic collection"))
			.Visibility_Lambda([this]()
			{
				const bool bShows = Hierarchy.IsSet() && !IsPalette()
					&& (!Search->GetFilteringSearchText().IsEmpty() || !Search->GetActiveSearchBadgeQueries().IsEmpty()
						|| !Search->GetActiveSearchPillKeys().IsEmpty());
				return bShows ? EVisibility::Visible : EVisibility::Collapsed;
			})
			.OnGetMenuContent(this, &SNavigableContentView::MakeSaveSearchMenu)
			.ButtonContent()
			[
				SNew(SImage)
				.Image(FAppStyle::Get().GetBrush("Icons.Save"))
				.ColorAndOpacity(FSlateColor::UseForeground())
			]
		]
		// Puts back the saved search of the palette of the view
		+ SHorizontalBox::Slot()
		.AutoWidth()
		.VAlign(VAlign_Center)
		.Padding(2.f, 0.f, 0.f, 0.f)
		[
			SNew(SButton)
			.ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.ToolTipText(LOCTEXT("RevertPaletteSearchToolTip", "Drop the changes to the search of this palette"))
			.Visibility_Lambda([this]()
			{
				return IsSearchPalette() && TedsContentBrowser::Private::Palettes::FindUnsavedSearch(PaletteId)
					? EVisibility::Visible : EVisibility::Collapsed;
			})
			.OnClicked_Lambda([this]()
			{
				TedsContentBrowser::Private::Palettes::RevertUnsavedSearch(PaletteId);
				return FReply::Handled();
			})
			[
				SNew(SImage)
				.Image(FAppStyle::Get().GetBrush("Icons.Refresh"))
				.ColorAndOpacity(FSlateColor::UseForeground())
			]
		];
}

TSharedRef<SWidget> SNavigableContentView::MakeSortMenu()
{
	// The texts of SAssetView::PopulateSortingButtonMenu. Size is left out, because IContentSource gives no size of a row.
	// Name is the only option, so its entry only shows that it is selected
	FMenuBuilder MenuBuilder(/*bShouldCloseWindowAfterMenuSelection*/ true, nullptr);
	MenuBuilder.BeginSection("SortBy", LOCTEXT("SortByHeading", "Sort By"));
	MenuBuilder.AddMenuEntry(
		LOCTEXT("SortByOptionLabel_Name", "Name"),
		FText::Format(LOCTEXT("SortByOptionTooltip", "Sorts the items by {0}"), LOCTEXT("SortByOptionLabel_Name", "Name")),
		FSlateIcon(),
		FUIAction(FExecuteAction(), FCanExecuteAction(), FIsActionChecked::CreateLambda([]()
		{
			return true;
		})),
		NAME_None,
		EUserInterfaceActionType::RadioButton);
	MenuBuilder.EndSection();

	MenuBuilder.BeginSection("SortType", LOCTEXT("SortTypeHeading", "Sort Type"));
	auto AddSortTypeEntry = [this, &MenuBuilder](bool bDescending, const FText& Label, const FText& ToolTip)
	{
		MenuBuilder.AddMenuEntry(
			Label,
			ToolTip,
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateSP(this, &SNavigableContentView::SetSortGridDescending, bDescending),
				FCanExecuteAction(),
				FIsActionChecked::CreateSPLambda(this, [this, bDescending]()
				{
					return bSortGridDescending == bDescending;
				})),
			NAME_None,
			EUserInterfaceActionType::RadioButton);
	};
	AddSortTypeEntry(false, LOCTEXT("SortTypeAscending", "Ascending"), LOCTEXT("SortTypeAscendingTooltip", "Sort the items in Ascending order"));
	AddSortTypeEntry(true, LOCTEXT("SortTypeDescending", "Descending"), LOCTEXT("SortTypeDescendingTooltip", "Sort the items in Descending order"));
	MenuBuilder.EndSection();
	return MenuBuilder.MakeWidget();
}

void SNavigableContentView::SetSortGridDescending(bool bDescending)
{
	if (bSortGridDescending == bDescending)
	{
		return;
	}
	bSortGridDescending = bDescending;
	UpdateShownRowsKeepingSelection(/*bHoldsLastRows=*/ true);
	SaveSettings();
}

TSharedRef<SWidget> SNavigableContentView::MakeSettingsMenu()
{
	FMenuBuilder MenuBuilder(/*bShouldCloseWindowAfterMenuSelection*/ true, nullptr);

	// The entries and the texts of the View Type section of the settings menu of SAssetView
	MenuBuilder.BeginSection("AssetViewType", LOCTEXT("ViewTypeHeading", "View Type"));
	auto AddViewTypeEntry = [this, &MenuBuilder](EAssetViewType::Type EntryViewType, const FText& Label, const FText& ToolTip)
	{
		MenuBuilder.AddMenuEntry(
			Label,
			ToolTip,
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateSP(this, &SNavigableContentView::SetViewType, EntryViewType),
				FCanExecuteAction(),
				FIsActionChecked::CreateSPLambda(this, [this, EntryViewType]()
				{
					return ViewType == EntryViewType;
				})),
			NAME_None,
			EUserInterfaceActionType::RadioButton);
	};
	AddViewTypeEntry(EAssetViewType::Tile, LOCTEXT("GridViewType", "Grid"), LOCTEXT("GridViewTypeToolTip", "View assets as tiles in a grid."));
	AddViewTypeEntry(EAssetViewType::List, LOCTEXT("ListViewType", "List"), LOCTEXT("ListViewTypeToolTip", "View assets in a list with thumbnails."));
	AddViewTypeEntry(EAssetViewType::Column, LOCTEXT("ColumnViewType", "Column"), LOCTEXT("ColumnViewTypeToolTip", "View assets in a list with columns of details."));
	MenuBuilder.EndSection();

	// The Thumbnails section of the settings menu of SAssetView, with the sizes of the current view type
	MenuBuilder.BeginSection("AssetThumbnails", LOCTEXT("ThumbnailsHeading", "Thumbnails"));
	MenuBuilder.AddSubMenu(
		LOCTEXT("ThumbnailSizeMenu", "Thumbnail Size"),
		LOCTEXT("ThumbnailSizeMenuToolTip", "Adjust the size of thumbnails."),
		FNewMenuDelegate::CreateSPLambda(this, [this](FMenuBuilder& SubMenuBuilder)
		{
			for (int32 SizeIndex = 0; SizeIndex < static_cast<int32>(EThumbnailSize::MAX); ++SizeIndex)
			{
				const EThumbnailSize EntryThumbnailSize = static_cast<EThumbnailSize>(SizeIndex);
				SubMenuBuilder.AddMenuEntry(
					TedsAssetDataHelper::ThumbnailSizeToDisplayName(EntryThumbnailSize),
					FText::GetEmpty(),
					FSlateIcon(),
					FUIAction(
						FExecuteAction::CreateSP(this, &SNavigableContentView::SetThumbnailSize, EntryThumbnailSize),
						FCanExecuteAction(),
						FIsActionChecked::CreateSPLambda(this, [this, EntryThumbnailSize]()
						{
							return GetThumbnailSize() == EntryThumbnailSize;
						})),
					NAME_None,
					EUserInterfaceActionType::RadioButton);
			}
		}));
	MenuBuilder.EndSection();

	if (Hierarchy.IsSet())
	{
		// The panels of SContentBrowser: its Sources Panel entry, then the details, which SContentBrowser has not
		if (!IsPalette())
		{
			MenuBuilder.BeginSection("PanelsShow", LOCTEXT("ShowPanelsHeading", "Panels"));
			AddShowEntry(MenuBuilder, LOCTEXT("ToggleSourcesView_NewStyle", "Sources Panel"), LOCTEXT("ToggleSourcesView_Tooltip", "Show or hide the sources panel"),
				bShowSourcesPanel);
			AddShowEntry(MenuBuilder, LOCTEXT("ToggleDetailsPanel", "Details"), LOCTEXT("ToggleDetailsPanelToolTip", "Show or hide the details of the selected items"),
				bShowDetailsPanel);
			MenuBuilder.EndSection();
		}

		// The entries and the texts of the Show section of SAssetView and SContentBrowser, in a section for the Sources panel and a
		// section for the view
		MenuBuilder.BeginSection("SourcesPanelShow", LOCTEXT("ShowInSourcesPanelHeading", "Show in Sources Panel"));
		AddShowEntry(MenuBuilder, LOCTEXT("ShowFavorites", "Favorites"), LOCTEXT("ShowFavoritesToolTip", "Show the favorite folders in the view?"), bShowFavorites);
		const FText DependenciesName = GetDependenciesDisplayName();
		AddShowEntry(MenuBuilder, DependenciesName,
			FText::Format(LOCTEXT("ShowDependenciesToolTipFormat", "Show {0} in the sources panel?"), DependenciesName), bShowDependencies);
		AddShowEntry(MenuBuilder, LOCTEXT("ShowCollections", "Collections"), LOCTEXT("ShowCollectionsToolTip", "Show the collections in the sources panel?"),
			bShowCollections);
		const FText RootName = GetRootDisplayName();
		AddShowEntry(MenuBuilder, FText::Format(LOCTEXT("ShowRootFolderFormat", "{0} Folder"), RootName),
			FText::Format(LOCTEXT("ShowRootFolderToolTipFormat", "Show the {0} folder in the sources panel?"), RootName), bShowAllFolder);
		MenuBuilder.EndSection();

		MenuBuilder.BeginSection("AssetViewShow", LOCTEXT("ShowInViewHeading", "Show in View"));
		const FText FoldersName = GetNavigableRowsDisplayName();
		AddShowEntry(MenuBuilder, FoldersName, FText::Format(LOCTEXT("ShowFoldersToolTipFormat", "Show {0} in the view as well as assets?"), FoldersName), bShowFolders);
		MenuBuilder.EndSection();

		if (HasFiltersPanel())
		{
			AddFilterDisplaySection(MenuBuilder);
		}
	}

	// The Search Path entry of SAssetView, which toggles the same setting of the Content Browser. Search Type Names is left out,
	// because the type is a column of the content source, which its key searches, and Search Collection Names, because the search has
	// no key of the collections
	if (Hierarchy.IsSet())
	{
		MenuBuilder.BeginSection("AssetViewSearch", LOCTEXT("SearchHeading", "Search"));
		MenuBuilder.AddMenuEntry(
			LOCTEXT("IncludeAssetPathOption", "Search Path"),
			LOCTEXT("IncludeAssetPathOptionTooltip", "Include entire path in search criteria?"),
			FSlateIcon(),
			FUIAction(
				FExecuteAction::CreateLambda([]()
				{
					UContentBrowserSettings* ContentBrowserSettings = GetMutableDefault<UContentBrowserSettings>();
					ContentBrowserSettings->SetIncludeAssetPaths(!ContentBrowserSettings->GetIncludeAssetPaths());
					ContentBrowserSettings->PostEditChange();
				}),
				FCanExecuteAction(),
				FIsActionChecked::CreateLambda([]()
				{
					return GetDefault<UContentBrowserSettings>()->GetIncludeAssetPaths();
				})),
			NAME_None,
			EUserInterfaceActionType::ToggleButton);
		MenuBuilder.EndSection();
	}

	return MenuBuilder.MakeWidget();
}

void SNavigableContentView::AddShowEntry(FMenuBuilder& MenuBuilder, const FText& Label, const FText& ToolTip, bool& bShowSetting)
{
	MenuBuilder.AddMenuEntry(
		Label,
		ToolTip,
		FSlateIcon(),
		FUIAction(
			FExecuteAction::CreateSPLambda(this, [this, &bShowSetting]()
			{
				SetShowSetting(bShowSetting, !bShowSetting);
			}),
			FCanExecuteAction(),
			FIsActionChecked::CreateSPLambda(this, [&bShowSetting]()
			{
				return bShowSetting;
			})),
		NAME_None,
		EUserInterfaceActionType::ToggleButton);
}

void SNavigableContentView::SetShowSetting(bool& bShowSetting, bool bShow)
{
	if (bShowSetting == bShow)
	{
		return;
	}
	bShowSetting = bShow;
	SaveSettings();
	if (&bShowSetting == &bShowFolders)
	{
		UpdateShownRowsKeepingSelection();
	}
	UpdatePanelsShown();
	OnShowSettingChanged.Broadcast();
}

FContentSourceViewParamsColumn SNavigableContentView::MakeViewParamsColumn() const
{
	FContentSourceViewParamsColumn ViewParamsColumn;
	if (Hierarchy.IsSet())
	{
		ViewParamsColumn.NavigableConditions = Hierarchy->NavigableConditions;
		ViewParamsColumn.NavigableRowColor = Hierarchy->NavigableRowColor;
		ViewParamsColumn.RootRow = RootLocation;
		ViewParamsColumn.RootDisplayName = GetRootDisplayName();
	}
	return ViewParamsColumn;
}

void SNavigableContentView::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
{
	using namespace UE::Editor::DataStorage;
	SCompoundWidget::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);

	if (!Hierarchy.IsSet())
	{
		return;
	}

	// A view too narrow for the details and the items side by side puts the details below the items. The rule reads only the width,
	// which the place of the details doesn't change
	const float Width = AllottedGeometry.GetLocalSize().X;
	if (DetailsSplitter && Width > 0.f)
	{
		const bool bDetailsBelow = IsDetailsBelowForWidth(Width);
		if (bDetailsBelow != bIsDetailsBelow)
		{
			bIsDetailsBelow = bDetailsBelow;
			DetailsSplitter->SetOrientation(bIsDetailsBelow ? Orient_Vertical : Orient_Horizontal);
		}
	}

	const RowHandle MappedRoot = Storage->LookupMappedRow(Hierarchy->RootLocationDomain, Hierarchy->RootLocationKey);
	if (MappedRoot != RootLocation)
	{
		// The first root of a view which was made before its root, read before NavigateTo saves the root as the current folder
		const TArray<FString> SavedFolderPaths = NavigationHistory.IsEmpty() ? GetSavedFolderPaths() : TArray<FString>();
		RootLocation = MappedRoot;
		if (!UpdateExtraItemLocations({}).IsEmpty())
		{
			OnExtraItemLocationsChanged.Broadcast();
		}
		OnRootChanged.Broadcast();
		NavigateTo(RootLocation);
		if (!SavedFolderPaths.IsEmpty())
		{
			RestoreSavedFolders(SavedFolderPaths);
			UpdateViewsForCurrentPath();
		}
		UpdateFavoriteRows();
	}
}

void SNavigableContentView::OnNavigableRowsChanged()
{
	using namespace UE::Editor::DataStorage;

	// The path of a favorite can change with no change of its tag, such as a favorite which references a row moved to a new folder
	UpdateFavoriteRows();

	if (CurrentPath.IsEmpty())
	{
		return;
	}

	// A compile can replace the rows of the current folders, so the view stays on the folders at the paths of the current entry
	// of the history
	if (NavigationHistory.IsValidIndex(HistoryIndex))
	{
		TArray<RowHandle> EntryFolders = ResolveHistoryFolders(HistoryIndex);
		const bool bIsCurrentFolderAtPath = !EntryFolders.IsEmpty()
			&& GetItemPath(EntryFolders[0]).Equals(NavigationHistory[HistoryIndex].FolderPaths[0], ESearchCase::CaseSensitive);
		if (bIsCurrentFolderAtPath && EntryFolders != CurrentFolders)
		{
			// The entry keeps the new rows, so NavigateToFolders adds no entry for the same folders
			NavigationHistory[HistoryIndex].Folders = EntryFolders;
			NavigateToFolders(MoveTemp(EntryFolders));
			return;
		}
		// The saved locations which RestoreSavedFolders could not find yet keep their entry, so the view stays on the location above
		// them with no new entry of the history
		if (EntryFolders.IsEmpty() && NavigationHistory[HistoryIndex].Folders.IsEmpty())
		{
			const RowHandle LocationAbove = FindLocationAbovePath(NavigationHistory[HistoryIndex].FolderPaths[0]);
			if (CurrentFolders != TArray<RowHandle>({ LocationAbove }))
			{
				CurrentPath = BuildPathFromRoot(LocationAbove);
				CurrentFolders = { LocationAbove };
				UpdateViewsForCurrentPath();
			}
			else
			{
				OnNavigationTreeChanged.Broadcast();
			}
			return;
		}
	}

	// The navigable rows have changed: a row can be gone, no longer navigable, hidden, or under a new parent. We stay on the
	// deepest row of CurrentPath that is still navigable, at its new place if it moved. RootLocation stays, even when it
	// does not match NavigableConditions.
	TArray<RowHandle> Folders = FindFoldersInTree(CurrentPath, CurrentFolders);
	if (Folders != CurrentFolders || BuildPathFromRoot(Folders[0]) != CurrentPath)
	{
		NavigateToFolders(MoveTemp(Folders));
	}
	else
	{
		// A folder can get its first child folder, which gives its crumb a menu
		OnNavigationTreeChanged.Broadcast();
	}
}

bool SNavigableContentView::IsFolderInTree(UE::Editor::DataStorage::RowHandle Row) const
{
	using namespace UE::Editor::DataStorage;

	const TArray<RowHandle> Path = Storage->IsRowAssigned(Row) ? BuildPathFromRoot(Row) : TArray<RowHandle>();
	return !Path.IsEmpty() && Algo::AllOf(MakeArrayView(Path).RightChop(1), [this](RowHandle PathRow)
	{
		return Storage->IsRowAssigned(PathRow) && IsNavigableRow(PathRow) && !Storage->HasColumns<FHideRowFromUITag>(PathRow);
	});
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::FindFoldersInTree(TConstArrayView<UE::Editor::DataStorage::RowHandle> Path,
	TConstArrayView<UE::Editor::DataStorage::RowHandle> Folders) const
{
	using namespace UE::Editor::DataStorage;

	TArray<RowHandle> FoldersInTree = { RootLocation };
	for (int32 Index = Path.Num() - 1; Index > 0; --Index)
	{
		if (IsFolderInTree(Path[Index]))
		{
			FoldersInTree[0] = Path[Index];
			break;
		}
	}
	for (const RowHandle Folder : Folders.RightChop(1))
	{
		if (IsFolderInTree(Folder))
		{
			FoldersInTree.AddUnique(Folder);
		}
	}
	return FoldersInTree;
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::FindLocationAbovePath(FStringView Path) const
{
	using namespace UE::Editor::DataStorage;

	int32 SlashIndex = INDEX_NONE;
	while (Path.FindLastChar(TEXT('/'), SlashIndex) && SlashIndex > 0)
	{
		Path.LeftInline(SlashIndex);
		const RowHandle Location = FindLocationByPath(Path);
		if (IsFolderInTree(Location) && FStringView(GetItemPath(Location)).Equals(Path, ESearchCase::CaseSensitive))
		{
			return Location;
		}
	}
	return RootLocation;
}

void SNavigableContentView::NavigateTo(UE::Editor::DataStorage::RowHandle Row)
{
	NavigateToFolders({ Row });
}

void SNavigableContentView::NavigateToFolders(TArray<UE::Editor::DataStorage::RowHandle> Folders)
{
	// Two locations of one path, such as a child and an extra location of one name, are one location for the user, so the view lists the
	// items of both
	Folders = AddLocationsOfSamePaths(Folders);
	SaveSelectionInHistory();
	// TurnOffFiltersHidingRows can clear the active collection before this navigation, so the flag tells the selection of a collection
	const bool bWasInCollection = bSelectionIsOfCollection;
	bSelectionIsOfCollection = false;
	ClearActiveCollection();
	// The search of the user comes back with a selection of the items of the collection, which the new locations do not keep
	if (bWasInCollection)
	{
		SelectRowsOnNextTick({});
	}
	CurrentPath = Folders.IsEmpty() ? TArray<UE::Editor::DataStorage::RowHandle>() : BuildPathFromRoot(Folders[0]);
	// The navigation tree lists no hidden location, so the view never shows the rows of one and goes to the deepest location above it
	if (!CurrentPath.IsEmpty() && !Algo::AllOf(Folders, [this](UE::Editor::DataStorage::RowHandle Folder) { return IsFolderInTree(Folder); }))
	{
		Folders = FindFoldersInTree(CurrentPath, Folders);
		CurrentPath = BuildPathFromRoot(Folders[0]);
	}
	CurrentFolders = CurrentPath.IsEmpty() ? TArray<UE::Editor::DataStorage::RowHandle>() : MoveTemp(Folders);

	const bool bIsNewPlace = !CurrentFolders.IsEmpty()
		&& (!NavigationHistory.IsValidIndex(HistoryIndex) || NavigationHistory[HistoryIndex].Folders != CurrentFolders);
	if (bIsNewPlace)
	{
		// Every step stays in the history, unlike FHistoryManager which drops the entries after the current one: after a
		// Back, the folders passed on the way back are added again, then the new folder. See GoBack
		for (int32 Index = NavigationHistory.Num() - 2; Index >= HistoryIndex; --Index)
		{
			FHistoryEntry PassedEntry = NavigationHistory[Index];
			NavigationHistory.Add(MoveTemp(PassedEntry));
		}
		NavigationHistory.Add({ .FolderPaths = GetItemPaths(CurrentFolders), .Folders = CurrentFolders });
		if (NavigationHistory.Num() > TedsContentBrowser::Private::MaxHistoryEntries)
		{
			NavigationHistory.RemoveAt(0, NavigationHistory.Num() - TedsContentBrowser::Private::MaxHistoryEntries);
		}
		HistoryIndex = NavigationHistory.Num() - 1;
	}
	UpdateViewsForCurrentPath();
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::KeepCurrentFoldersFirst(TConstArrayView<UE::Editor::DataStorage::RowHandle> Folders) const
{
	TArray<UE::Editor::DataStorage::RowHandle> SortedFolders;
	for (const UE::Editor::DataStorage::RowHandle CurrentFolder : CurrentFolders)
	{
		if (Folders.Contains(CurrentFolder))
		{
			SortedFolders.Add(CurrentFolder);
		}
	}
	for (const UE::Editor::DataStorage::RowHandle Folder : Folders)
	{
		SortedFolders.AddUnique(Folder);
	}
	return SortedFolders;
}

void SNavigableContentView::NavigateToHistoryIndex(int32 Index)
{
	SaveSelectionInHistory();
	bSelectionIsOfCollection = false;
	ClearActiveCollection();
	HistoryIndex = Index;
	// FindHistoryIndex gives an entry with a folder in the navigation tree
	TArray<UE::Editor::DataStorage::RowHandle> Folders = ResolveHistoryFolders(Index);
	NavigationHistory[Index].Folders = Folders;
	CurrentPath = BuildPathFromRoot(Folders[0]);
	CurrentFolders = MoveTemp(Folders);
	if (TableViewer)
	{
		TableViewer->ClearSelection();
	}
	UpdateViewsForCurrentPath();
	SelectRowsOnNextTick(FindItemsByPathKey(NavigationHistory[Index].SelectedRowKeys));
}

void SNavigableContentView::SaveSelectionInHistory()
{
	// A selection in a collection does not belong to the locations of the history entry
	if (!TableViewer || !NavigationHistory.IsValidIndex(HistoryIndex) || bSelectionIsOfCollection)
	{
		return;
	}
	// A selection which the table viewer has not shown yet is still the selection of the entry
	TArray<UE::Editor::DataStorage::RowHandle> SelectedRows;
	if (PendingSelectionTicker.IsValid())
	{
		SelectedRows = PendingSelectedRows;
	}
	else
	{
		TableViewer->ForEachSelectedRow([&SelectedRows](UE::Editor::DataStorage::RowHandle Row)
		{
			SelectedRows.Add(Row);
		});
	}
	NavigationHistory[HistoryIndex].SelectedRowKeys.Reset();
	for (const UE::Editor::DataStorage::RowHandle SelectedRow : SelectedRows)
	{
		if (FString Key = GetItemPathKey(SelectedRow); !Key.IsEmpty())
		{
			NavigationHistory[HistoryIndex].SelectedRowKeys.Add(MoveTemp(Key));
		}
	}
}

void SNavigableContentView::UpdateViewsForCurrentPath()
{
	// The new item would be created in the last folder. A refresh which replaces the folder row keeps it
	if (CurrentFolders.IsEmpty() || GetItemPathKey(CurrentFolders[0]) != NewItemFolderKey)
	{
		RemoveNewItemRow(/*bUpdatesRows=*/ false);
	}
	if (TableViewer)
	{
		UpdateShownRows();
		TableViewer->SetQueryStack(ShownRows);
	}
	// The next view opens at the current folders, as SContentBrowser opens at its last selected paths
	SaveSettings();
	OnCurrentFoldersChanged.Broadcast();
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::BuildPathFromRoot(UE::Editor::DataStorage::RowHandle Row) const
{
	return GetRowTree().BuildPathFromRoot(Row);
}

bool SNavigableContentView::IsNavigableRow(UE::Editor::DataStorage::RowHandle Row) const
{
	return Hierarchy.IsSet() && GetRowTree().IsNavigableRow(Row);
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::GetChildRows(UE::Editor::DataStorage::RowHandle Row) const
{
	return GetRowTree().GetChildRows(Row);
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::GetParentRow(UE::Editor::DataStorage::RowHandle Row) const
{
	return GetRowTree().GetParentRow(Row);
}

const TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>& SNavigableContentView::GetExtraItemLocations() const
{
	return ExtraItemLocations;
}

TArray<UE::Editor::DataStorage::RowHandle> SNavigableContentView::GetChildLocations(UE::Editor::DataStorage::RowHandle Row) const
{
	using namespace UE::Editor::DataStorage;

	// The child locations of each location of the path of Row, as the view lists the items of all of them
	TArray<RowHandle> Locations;
	for (const RowHandle Location : AddLocationsOfSamePaths({ Row }))
	{
		for (const RowHandle Child : GetChildRows(Location))
		{
			if (IsListedLocation(Child))
			{
				Locations.AddUnique(Child);
			}
		}
	}
	TBitArray<> ExtraItemFlags;
	ExtraItemFlags.Reserve(Locations.Num());
	for (const RowHandle Location : Locations)
	{
		ExtraItemFlags.Add(Storage->GetRelationObject(Hierarchy->NavigationHierarchy, Location) == InvalidRowHandle);
	}
	// Two locations of one name lead to the same path, so the breadcrumb lists that path once, with a child of the hierarchy before an
	// extra item, as PickListedRow takes. A name compares with its case, as two names of another case are two paths in a content source
	// with case-sensitive names
	TSet<FString, FLocKeySetFuncs> TakenNames;
	TBitArray<> PickedFlags(false, Locations.Num());
	for (const bool bPicksExtraItems : { false, true })
	{
		for (int32 Index = 0; Index < Locations.Num(); ++Index)
		{
			if (ExtraItemFlags[Index] != bPicksExtraItems)
			{
				continue;
			}
			bool bIsNameTaken = false;
			TakenNames.Add(GetItemName(Locations[Index]), &bIsNameTaken);
			PickedFlags[Index] = !bIsNameTaken;
		}
	}
	TArray<RowHandle> PickedLocations;
	for (int32 Index = 0; Index < Locations.Num(); ++Index)
	{
		if (PickedFlags[Index])
		{
			PickedLocations.Add(Locations[Index]);
		}
	}
	return PickedLocations;
}

int32 SNavigableContentView::FindHistoryIndex(int32 Direction) const
{
	// Back from a collection goes to the locations which the view showed before it, which are the current entry
	const int32 FirstIndex = ActiveCollection.IsSet() && Direction < 0 ? HistoryIndex : HistoryIndex + Direction;
	for (int32 Index = FirstIndex; NavigationHistory.IsValidIndex(Index); Index += Direction)
	{
		// After a removal of the current folder, the view goes to another row, which can also be the entry before. An entry with
		// one of its folders left goes to that folder, as SContentBrowser selects the paths of an entry which still exist
		const TArray<UE::Editor::DataStorage::RowHandle> Folders = ResolveHistoryFolders(Index);
		if (!Folders.IsEmpty() && Folders != CurrentFolders)
		{
			return Index;
		}
	}
	return INDEX_NONE;
}

bool SNavigableContentView::CanGoBack() const
{
	return FindHistoryIndex(-1) != INDEX_NONE;
}

bool SNavigableContentView::CanGoForward() const
{
	return FindHistoryIndex(1) != INDEX_NONE;
}

void SNavigableContentView::GoBack()
{
	const int32 Index = FindHistoryIndex(-1);
	if (Index != INDEX_NONE)
	{
		NavigateToHistoryIndex(Index);
	}
}

void SNavigableContentView::GoForward()
{
	const int32 Index = FindHistoryIndex(1);
	if (Index != INDEX_NONE)
	{
		NavigateToHistoryIndex(Index);
	}
}

FText SNavigableContentView::GetHistoryToolTip(int32 Direction) const
{
	const int32 Index = FindHistoryIndex(Direction);
	if (Index == INDEX_NONE)
	{
		return FText::GetEmpty();
	}
	const FText Label = GetCrumbLabel(ResolveHistoryFolders(Index)[0]);
	return Direction < 0
		? FText::Format(LOCTEXT("HistoryBackTooltipFmt", "Back to {0}"), Label)
		: FText::Format(LOCTEXT("HistoryForwardTooltipFmt", "Forward to {0}"), Label);
}

FReply SNavigableContentView::HandleThumbMouseButton(const FPointerEvent& MouseEvent)
{
	if (!Hierarchy.IsSet())
	{
		return FReply::Unhandled();
	}
	if (MouseEvent.GetEffectingButton() == EKeys::ThumbMouseButton)
	{
		GoBack();
		return FReply::Handled();
	}
	if (MouseEvent.GetEffectingButton() == EKeys::ThumbMouseButton2)
	{
		GoForward();
		return FReply::Handled();
	}
	return FReply::Unhandled();
}

FReply SNavigableContentView::OnMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent)
{
	return HandleThumbMouseButton(MouseEvent);
}

FReply SNavigableContentView::OnMouseButtonDoubleClick(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent)
{
	// A fast second press of a thumb button comes as a double click, as in SContentBrowser
	return HandleThumbMouseButton(MouseEvent);
}

FText SNavigableContentView::GetCrumbLabel(UE::Editor::DataStorage::RowHandle Row) const
{
	return Row == RootLocation ? GetRootDisplayName() : FText::FromString(GetItemName(Row));
}

UE::Editor::DataStorage::RowHandle SNavigableContentView::FindCrumbRow(FStringView Path) const
{
	// Two locations of one name in one location, such as a child and an extra item, share a path, which FindLocationByPath resolves to one
	// of them. The breadcrumb shows the path of the current folder, so its rows go first
	if (!CurrentFolders.IsEmpty())
	{
		for (const UE::Editor::DataStorage::RowHandle Row : BuildPathFromRoot(CurrentFolders[0]))
		{
			if (Path.Equals(GetItemPath(Row), ESearchCase::CaseSensitive))
			{
				return Row;
			}
		}
	}
	return FindLocationByPath(Path);
}

FText SNavigableContentView::GetRootDisplayName() const
{
	return Hierarchy.IsSet() && !Hierarchy->RootDisplayName.IsEmpty() ? Hierarchy->RootDisplayName : LOCTEXT("AllFolder", "All");
}

FText SNavigableContentView::GetDependenciesDisplayName() const
{
	return Hierarchy.IsSet() && !Hierarchy->ReadOnlyTreeTitle.IsEmpty() ? Hierarchy->ReadOnlyTreeTitle : LOCTEXT("ReadOnlyDisplayName", "Read-Only");
}

FText SNavigableContentView::GetNavigableRowsDisplayName() const
{
	return Hierarchy.IsSet() && !Hierarchy->NavigableRowsDisplayName.IsEmpty() ? Hierarchy->NavigableRowsDisplayName : LOCTEXT("FoldersDisplayName", "Folders");
}

EVisibility SNavigableContentView::GetHierarchyViewVisibility() const
{
	return Storage->IsRowAssigned(RootLocation) ? EVisibility::Visible : EVisibility::Collapsed;
}

#undef LOCTEXT_NAMESPACE
