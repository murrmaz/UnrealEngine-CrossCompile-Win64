// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CollectionManagerTypes.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/Ticker.h"
#include "Containers/UnrealString.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "ContentSources/ContentSourceAddNewMenuContext.h"
#include "ContentSources/IContentSource.h"
#include "DataStorage/Handles.h"
#include "DataStorage/Queries/Description.h"
#include "Delegates/Delegate.h"
#include "HAL/CriticalSection.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "IContentBrowserSingleton.h"
#include "Input/Reply.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "Misc/Optional.h"
#include "Palettes/ContentSourcePalettes.h"
#include "Widgets/ContentSourceItemEdits.h"
#include "Widgets/ContentSourceRowTree.h"
#include "Styling/SlateColor.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "UObject/WeakObjectPtr.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Views/ColumnSortMode.h"

#include <atomic>

class FMenuBuilder;
class FNavigableContentViewSpec;
class FUICommandList;
class SBox;
class SSplitter;
class SWidget;
class UScriptStruct;
class UToolMenu;
enum class EThumbnailSize : uint8;

namespace UE::Editor::DataStorage
{
	class FColumnSearcherInterface;
	class FColumnSorterInterface;
	class ICoreProvider;
	class ITableViewer;

	namespace QueryStack
	{
		class FRowFilterNode;
		class FRowSortNode;
		class IRowNode;
	}
}

namespace TedsContentBrowser::Private
{
	class FAllLevelQueryResultsNode;
	class FChangedRowsNode;
	class FContentSourceSearch;
	class FRowSearchNode;
	class FRowTextSearch;
	struct FRowSearchText;
	struct FSearchBadgeFilters;

	namespace Collections
	{
		struct FNewCollection;
	}

	/** The sort of one column of the header of the List or the Column view */
	struct FHeaderColumnSort
	{
		FName ColumnId;
		EColumnSortPriority::Type Priority = EColumnSortPriority::Primary;
		EColumnSortMode::Type Mode = EColumnSortMode::Ascending;
	};

	/** Returns true if the value of one of Rows can have changed with ChangedItems, the rows of IContentSource::OnItemsChanged */
	inline bool IsAnyRowChanged(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems, TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
	{
		if (ChangedItems.IsEmpty())
		{
			return true;
		}
		// Rows can be every shown row of a view, so the changed rows go in a set first
		const TSet<UE::Editor::DataStorage::RowHandle> ChangedRows(ChangedItems);
		return Rows.ContainsByPredicate([&ChangedRows](UE::Editor::DataStorage::RowHandle Row)
		{
			return ChangedRows.Contains(Row);
		});
	}
}

class SNavigableContentView;

template <>
struct TWidgetTypeTraits<SNavigableContentView>
{
	static constexpr bool SupportsInvalidation() { return true; }
};

/**
 * Widget to show the rows of a content source in a table viewer. When the content source has a hierarchy, it also builds
 * a navigation tree on the left, and the table viewer shows the child rows of the current folders. The settings menu picks the
 * view type, as in SAssetView: Grid (tiles), List (larger thumbnails) or Column. The List and the Column views show the columns
 * of the content source, each view with its own hidden columns. The navigation bar, the navigation tree, the Favorites list, the
 * details panel and the search box are panels which the view makes through the purposes of UNavigableContentViewPanelFactory
 */
class SNavigableContentView : public SCompoundWidget
{
public:
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnSaveSessionState, const SNavigableContentView& /* View */);
	DECLARE_MULTICAST_DELEGATE_OneParam(FOnSearchSavedAsCollection, const TedsContentBrowser::Private::Collections::FNewCollection& /* NewCollection */);

	SLATE_BEGIN_ARGS(SNavigableContentView)
		: _InitialViewType(EAssetViewType::Column)
		, _ShowViewSettings(false)
		, _CellWidgetPurpose(UE::Editor::DataStorage::IUiProvider::FPurposeInfo("General", "Cell", NAME_None).GeneratePurposeID())
		, _TileWidgetPurpose(UE::Editor::DataStorage::IUiProvider::FPurposeInfo("ContentBrowser", "TileLabel", NAME_None).GeneratePurposeID())
		, _Storage(nullptr)
		{}
		// The view type shown until the user picks another: Tile, List or Column
		SLATE_ARGUMENT(EAssetViewType::Type, InitialViewType)

		// Adds the Settings menu, which picks the view type and the thumbnail size, and the name column of the List and the
		// Column views
		SLATE_ARGUMENT(bool, ShowViewSettings)

		// The key of the settings of the view in UNavigableContentViewSettings, unique to each Content Browser tab and content source. The
		// view loads its settings on construction and saves them on each change. None saves nothing
		SLATE_ARGUMENT(FName, SettingsName)

		// The instance name of the Content Browser which shows the view, for its Dock in Layout button. None shows none
		SLATE_ARGUMENT(FName, ContentBrowserName)

		// The columns shown by the List and the Column views, in their order
		SLATE_ARGUMENT(TArray<UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams>, Columns)

		// The column whose cell constructor gives the name of each row. Unset uses the first of Columns
		SLATE_ARGUMENT(TWeakObjectPtr<const UScriptStruct>, NameColumn)

		// The widget purpose used by the List and the Column views to display the widgets in the cells
		SLATE_ARGUMENT(UE::Editor::DataStorage::IUiProvider::FPurposeID, CellWidgetPurpose)

		// The widget purpose used by the Grid view to display the tile of each row
		SLATE_ARGUMENT(UE::Editor::DataStorage::IUiProvider::FPurposeID, TileWidgetPurpose)

		SLATE_ARGUMENT(UE::Editor::DataStorage::ICoreProvider*, Storage)

		// The query that populates the table viewer. With a hierarchy, the table viewer shows the rows of this query
		// that are children of the current navigable row. Include the navigable rows in this query to show them too.
		SLATE_ARGUMENT(UE::Editor::DataStorage::FQueryDescription, QueryDescription)

		// The navigation tree to show beside the table viewer. The view is flat when this is unset.
		SLATE_ARGUMENT(TOptional<UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams>, Hierarchy)

		// Returns true to hide a row of QueryDescription. When unset, the table viewer shows every row
		SLATE_ARGUMENT(TFunction<bool(UE::Editor::DataStorage::RowHandle)>, ExcludedItems)

		// The content source of the view, which opens the items and fills their context menu. Must be set
		SLATE_ARGUMENT(TSharedPtr<UE::Editor::ContentBrowser::IContentSource>, ContentSource)
	SLATE_END_ARGS()

	void Construct(const FArguments& Arguments);

	virtual ~SNavigableContentView() override;

	EAssetViewType::Type GetViewType() const;

	// Shows the rows in a new table viewer of the given view type: Tile, List or Column
	void SetViewType(EAssetViewType::Type InViewType);

	// Returns the thumbnail size of the current view type. Each view type has its own
	EThumbnailSize GetThumbnailSize() const;

	void SetThumbnailSize(EThumbnailSize InThumbnailSize);

	// Makes the thumbnails SizeSteps sizes larger, or smaller for a negative SizeSteps, from Tiny to Huge
	void ResizeThumbnails(int32 SizeSteps);

	// Zooms the thumbnails for one notch of Ctrl+mouse wheel, up for a WheelDirection of 1 and down for -1, as SAssetView: a
	// smooth zoom in the Grid view, a whole size in the List and Column views or with Shift
	void ZoomThumbnails(int32 WheelDirection, bool bIsShiftDown);

	// Asks the navigation bar to replace the breadcrumb by a text box with the path of the current folder, as SNavigationBar does.
	// Does nothing without a hierarchy
	void StartEditingPath();

	// Returns the path of Row from the root, such as "/Fruits/Apple", each name after a '/', or "/" for the root. Empty for a row
	// outside the tree, or inside an item, which the view does not show
	FString GetItemPath(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns true if TextSearch names a column key, as "Type=mesh"
	bool CanSearchTestColumns(const TedsContentBrowser::Private::FRowTextSearch& TextSearch) const;

	// Adds the paths of the folders of Rows to SearchedFolderPaths, and their word masks for TextSearch, so the search can read the
	// paths of Rows on worker threads
	void CacheSearchedFolderPaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
		const TedsContentBrowser::Private::FRowTextSearch* TextSearch) const;

	// The words of the plain words of TextSearch which the path of Folder matches, from SearchedFolderWordMasks. Unset for a folder
	// below no root
	TOptional<uint32> FindSearchedFolderWordMask(UE::Editor::DataStorage::RowHandle Folder,
		const TedsContentBrowser::Private::FRowTextSearch& TextSearch) const;

	// GetItemPath of Row, whose name is RowName, with the paths of the folders above it from SearchedFolderPaths
	FString GetSearchedItemPath(UE::Editor::DataStorage::RowHandle Row, const FString& RowName) const;

	// The path of Folder in SearchedFolderPaths, which it adds with the folders above it. Unset for a folder below no root
	TOptional<FString> FindSearchedFolderPath(UE::Editor::DataStorage::RowHandle Folder, int32 Depth) const;

	// Returns the location at Path, a path such as GetItemPath returns, by a walk from the root through the child locations with each name.
	// Of two locations at Path, PickListedRow picks one, as they are one location for the user. InvalidRowHandle when the view lists no
	// location at Path
	UE::Editor::DataStorage::RowHandle FindLocationByPath(FStringView Path) const;

	// Returns Locations, each followed by the other locations of its path which the view lists, such as a child and an extra location of
	// one name
	TArray<UE::Editor::DataStorage::RowHandle> AddLocationsOfSamePaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Locations) const;

	// Returns each row at Path of a walk from the root through the child rows with each name, also a row which the view does not list. Of
	// a location and an item with the same name, the walk takes the location, unless LastNameKind is Item
	TArray<UE::Editor::DataStorage::RowHandle> FindRowsByPath(FStringView Path,
		TedsContentBrowser::Private::EChildRowKind LastNameKind = TedsContentBrowser::Private::EChildRowKind::FolderFirst) const;

	// Returns each item at Path which IsListedAndNotExcluded accepts, from the walk of FindRowsByPath, with no location
	TArray<UE::Editor::DataStorage::RowHandle> FindListedItemsByPath(FStringView Path) const;

	// Goes to the location at Path, else to the items of FindListedItemsByPath, as BrowseToRows. A Path with a final '/' names only a
	// location. For a hidden location at Path, goes to the deepest location above it which the navigation tree lists. Does nothing when no
	// row is at Path
	void NavigateToPath(FStringView Path);

	// Goes to the first location of Rows, else to the locations of the items of Rows with each item selected, after
	// TurnOffFiltersHidingRows for them. Skips each row other than the root which IsListedAndNotExcluded rejects, such as a location with
	// FHideRowFromUITag
	void BrowseToRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);

	// Clears the search text if it hides one of Rows, and turns off each badge which hides one of them, so the table viewer lists
	// them, as SContentBrowser clears its filters before it selects an asset
	void TurnOffFiltersHidingRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows);

	// Goes to the folders before or after the current ones in the navigation history, as the Back and Forward buttons of
	// SContentBrowser. A folder which left the navigation tree since is skipped. Unlike SContentBrowser, a new folder after a Back
	// keeps every step: A, A/B, A/B/C, Back to A/B, then A/B/D gives the history A, A/B, A/B/C, A/B, A/B/D
	void GoBack();
	void GoForward();

	bool CanGoBack() const;
	bool CanGoForward() const;

	// The functions below serve the panels of the view, which UNavigableContentViewPanelFactory registers

	UE::Editor::DataStorage::ICoreProvider& GetStorage() const;

	const TSharedPtr<UE::Editor::ContentBrowser::IContentSource>& GetContentSource() const;

	// True for the view of a palette of the content sources bar, which lists the items of its palette with no navigation tree
	bool IsPalette() const { return !PaletteId.IsNone(); }

	// Returns true when the view lists the picked items of a palette. The view filters its rows by the picked items only with a hierarchy
	bool ListsPalettePickedItems() const { return IsPalette() && Hierarchy.IsSet() && PalettePathKeys.IsSet(); }

	// The content source whose favorites the view shows: the base content source of a palette
	FName GetFavoritesSourceName() const { return FavoritesSourceName; }

	// True for the view of a palette of a saved search, whose search the user edits, then saves or reverts
	bool IsSearchPalette() const;

	const TOptional<UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams>& GetHierarchy() const;

	// Returns the row mapped to the RootLocationKey of the hierarchy, which the navigation tree shows only as the All folder
	UE::Editor::DataStorage::RowHandle GetRootLocation() const;

	// Returns the key of the settings of the view in UNavigableContentViewSettings, or None for a view which saves nothing
	FName GetSettingsName() const;

	// Returns the first sorter of the name column, or null without a sorter for the name column
	TSharedPtr<const UE::Editor::DataStorage::FColumnSorterInterface> GetNameSorter() const;

	// Returns true if the navigation tree shows the root as the All folder, a setting of the Settings menu
	bool ShowsAllFolder() const;

	// Returns true if the details panel shows: its toolbar toggle is on, in a view with the Settings menu
	bool ShowsDetailsPanel() const;

	// Returns true if the Sources panel shows: its toolbar toggle is on
	bool ShowsSourcesPanel() const;

	// The toolbar toggles of the Sources and Details panels, which save the setting
	void ToggleSourcesPanel();
	void ToggleDetailsPanel();

	// Returns true if the Filters panel shows the filters of the search: the Filter Display is Vertical. The search box then shows no
	// badge
	bool ShowsFiltersPanel() const;

	// Returns true if the view has a Filters panel, which a view with no hierarchy and a palette have not
	bool HasFiltersPanel() const;

	// The sections of the navigation tree, under the headings which collapse them
	enum class ESourcesSection : uint8
	{
		Favorites,
		Tree,
		ReadOnlyTree,
		Collections,
	};

	bool IsSourcesSectionExpanded(ESourcesSection Section) const;

	// Collapses or expands the section, and saves it
	void ToggleSourcesSection(ESourcesSection Section);
	void SetSourcesSectionExpanded(ESourcesSection Section, bool bExpanded);

	// Returns true while the Favorites show setting shows the favorites
	bool ShowsFavorites() const { return bShowFavorites; }
	void SetShowsFavorites(bool bShow) { SetShowSetting(bShowFavorites, bShow); }

	// Returns true while the Dependencies show setting shows the section of the read-only rows in the navigation tree
	bool ShowsDependencies() const { return bShowDependencies; }
	void SetShowsDependencies(bool bShow) { SetShowSetting(bShowDependencies, bShow); }

	// Returns true while the Collections show setting shows the collections in the navigation tree
	bool ShowsCollections() const { return bShowCollections; }
	void SetShowsCollections(bool bShow) { SetShowSetting(bShowCollections, bShow); }

	// Returns the ReadOnlyTreeTitle of Hierarchy, or "Read-Only", the name of the read-only section and of its setting
	FText GetDependenciesDisplayName() const;

	// The queries pinned to the Filters panel, such as "type:mesh", with no "not(...)"
	TConstArrayView<FString> GetPinnedQueries() const;

	bool IsQueryPinned(FStringView Query) const;

	// Pins Query, on or off as it is
	void PinFilter(FStringView Query);

	// Unpins Query and removes its badge
	void UnpinFilter(FStringView Query);

	// Pins Queries in place of the pinned queries, turning on the newly pinned ones and removing the badges of the unpinned ones
	void SetPinnedFilters(TConstArrayView<FString> Queries);

	// The filter menu of the content source over the pinned queries: checking pins, unchecking unpins
	TSharedRef<SWidget> MakePinnedFilterMenu();

	// Pins Queries from the filter menu, which turns a checked entry into its hiding query on a second click. A hiding query unpins
	void SetPinnedFiltersFromMenu(TConstArrayView<FString> Queries);

	// The search of the view, its text and its badges, which its search panel shows
	TSharedRef<TedsContentBrowser::Private::FContentSourceSearch> GetSearch() const;

	// Returns Grid or List, the Sort button of the Grid view and the buttons which save the search as a palette, which the search panel
	// shows after its search box
	TSharedRef<SWidget> MakeSearchButtons();

	// Returns the hint of the search box, such as "Search Colors, Meshes" for the current folders Colors and Meshes
	FText GetSearchHintText() const;

	// Returns the locations which the table viewer shows the rows of, as the selection of SPathView: the current location first,
	// then the other locations selected in the navigation tree. Empty without a current location, and while a collection is active
	const TArray<UE::Editor::DataStorage::RowHandle>& GetCurrentFolders() const;

	// Makes the given collection the active collection. The view shows its items in place of the current locations until it goes to a
	// location, and a dynamic collection puts its search in the search box. Does nothing in a palette or in a view with no hierarchy
	void SetActiveCollection(const FCollectionRef& Collection);

	// Returns the collection which the view shows, or unset while it shows its current locations
	const TOptional<FCollectionRef>& GetActiveCollection() const;

	// Returns the search of the view as the search of a new dynamic collection: its active badges, its search text, and a path query for
	// each current location. The pills of the Filters panel stay out. Empty for a search past the limits of
	// FRowTextSearch::IsReadableSearchText
	FString MakeDynamicCollectionQuery() const;

	// Walks up the NavigationHierarchy from the given row. Returns the chain from RootLocation down to that row, both included.
	// Returns an empty array if the row is outside RootLocation (a row moved out of it), or while the RootLocationKey of Hierarchy is
	// not mapped
	TArray<UE::Editor::DataStorage::RowHandle> BuildPathFromRoot(UE::Editor::DataStorage::RowHandle Row) const;

	bool IsNavigableRow(UE::Editor::DataStorage::RowHandle Row) const;

	// Adds the row of a new item with an inline rename, sorted by its default name with the other rows, as the old Content Browser names a
	// new asset. A valid name calls Request.Create,
	// Escape or a click elsewhere with an invalid name cancels. Replaces the pending new item, which a change of folder also cancels
	void BeginNewItem(UE::Editor::ContentBrowser::FNewItemRequest Request);

	// The row of the pending new item, else InvalidRowHandle
	UE::Editor::DataStorage::RowHandle GetNewItemRow() const;

	// Starts the inline rename of Row in place of its name, as F2 does in the old Content Browser. A valid name renames the item of Row, and
	// Escape selects Row again. Does nothing when the item list does not show Row, or when the content source cannot rename its item. The
	// inline rename ends when the item list no longer shows Row
	void BeginRenameItem(UE::Editor::DataStorage::RowHandle Row);

	// Returns a number which changes on each OnItemsChanged of the content source and on each AskItemEditsAgain. A new number makes the
	// earlier answers of the Can functions of the item edits out of date
	uint32 GetItemEditRevision() const;

	// Makes the shortcuts and the menus of the item edits call the Can functions again. A content source can change its answers while its
	// items stay the same
	void AskItemEditsAgain();

	// Returns the key of Row from MakeItemPathKey, which the selections of the history hold. Empty for the root and for a row with no
	// path
	FString GetItemPathKey(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the path key of each of Rows for ResolveRows, from GetItemPathKey. Empty for a row whose path key another item shares when
	// Rows does not hold that item, also an item which the view hides, as the path key cannot tell the two items apart
	TArray<FString> GetPathKeysToResolve(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const;

	// Returns the current row of each item of Rows, with PathKeys as the path keys of Rows from GetPathKeysToResolve: the same row while
	// its path key is the same. Once every row of a path key is gone, returns each row of that path key which IsListedAndNotExcluded
	// accepts, when their number is the number of rows of that path key in Rows, with an extra item which the content source gives before
	// its next OnItemsChanged. Returns an empty array when one of Rows lives under another path key, when a row with an empty path key is
	// gone, when a row is gone while another row of its path key still exists, or when the numbers differ
	TArray<UE::Editor::DataStorage::RowHandle> ResolveRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, TConstArrayView<FString> PathKeys) const;

	// Returns the name of Row, from the searchers of NameColumn
	FString GetItemName(UE::Editor::DataStorage::RowHandle Row) const;

	// The text of a row in one column, as the Column view shows it
	struct FColumnText
	{
		// The path of the TEDS column type of the column, the same in every language
		FName Id;

		// The display name of the column
		FText Label;

		FString Value;
	};

	// Returns the text of Row in each column of Columns but NameColumn, in their order, as the Column view shows them
	TArray<FColumnText> GetColumnTexts(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the immediate child rows of the given row, based on the NavigationHierarchy, then its extra items
	TArray<UE::Editor::DataStorage::RowHandle> GetChildRows(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the parent of the given row in the NavigationHierarchy, else the location which lists the row as an extra item
	UE::Editor::DataStorage::RowHandle GetParentRow(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the location of each item of FindExtraItems of the hierarchy below RootLocation
	const TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>& GetExtraItemLocations() const;

	// Returns the child rows of Row and of the other locations of its path which IsListedLocation accepts, one for each name with its case:
	// the first child of the navigation hierarchy with that name, else the first extra item with that name
	TArray<UE::Editor::DataStorage::RowHandle> GetChildLocations(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the rows which the table viewer shows, in the order of the table viewer
	UE::Editor::DataStorage::FRowHandleArrayView GetShownRows() const;

	// Returns the revision of GetShownRows, which also changes when the view replaces the rows which it held during a search
	uint32 GetShownRowsRevision() const;

	// Returns true while the search tests rows or the name sort runs
	bool IsSearchingOrSorting() const;

	// Returns the name of the given row, or GetRootDisplayName for RootLocation
	FText GetCrumbLabel(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the row of the breadcrumb at Path: the row of the path of the current folder with the path Path, else FindLocationByPath of
	// Path
	UE::Editor::DataStorage::RowHandle FindCrumbRow(FStringView Path) const;

	// Returns the first folder of each entry of the navigation history, the latest first, each folder once
	TArray<UE::Editor::DataStorage::RowHandle> GetHistoryFolders() const;

	// Makes Folders the current folders and adds them to the navigation history. The first folder is the one of the breadcrumb
	void NavigateToFolders(TArray<UE::Editor::DataStorage::RowHandle> Folders);

	// Returns Folders with the current folders among them first, in their order, so the breadcrumb stays on its folder while it
	// stays selected, as SPathView keeps its first selected path
	TArray<UE::Editor::DataStorage::RowHandle> KeepCurrentFoldersFirst(TConstArrayView<UE::Editor::DataStorage::RowHandle> Folders) const;

	// If a row of the current path is gone, is no longer navigable or has moved, navigates to the deepest row of the path that is
	// still navigable, at its new place. Drops the other current folders which left the tree. The navigation tree calls it when its
	// rows change
	void OnNavigableRowsChanged();

	// Returns the NavigableRowColor of the hierarchy, or the foreground color without a hierarchy
	FSlateColor GetNavigableRowColor() const;

	// Returns true for a row which a folder of the navigation tree lists: Row and each row between the root and Row have no
	// FHideRowFromUITag, and each row between them is a folder. False for the root, for a row outside the navigation tree and for a
	// row inside an item
	bool IsListedInFolder(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns true for a row which IsListedInFolder accepts, ExcludedItems keeps and IsShownByQuery accepts, as the item list and the
	// Favorites list show it
	bool IsListedAndNotExcluded(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns true if Row is navigable and IsListedAndNotExcluded accepts it
	bool IsListedLocation(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the first row of Rows which IsListedAndNotExcluded accepts, a row of the navigation hierarchy before an extra item. Rows are
	// rows of one path, such as a child and an extra item of one name, which a content source can give. InvalidRowHandle when the view
	// lists none
	UE::Editor::DataStorage::RowHandle PickListedRow(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const;

	// Returns the item rows of the favorites of the content source which the view shows, in the order of the user. Every view of the
	// content source shares its favorites
	const TArray<UE::Editor::DataStorage::RowHandle>& GetFavoriteRows() const;

	// Returns the rows of the favorites table of GetFavoriteRows, in the same order, which the navigation tree shows
	const TArray<UE::Editor::DataStorage::RowHandle>& GetFavoriteEntryRows() const;

	bool IsFavorite(UE::Editor::DataStorage::RowHandle Row) const;

	// Adds Row to the favorites of the content source, or removes it when it is a favorite. Does nothing for a row which CanBeFavorites
	// rejects, such as an item or the root
	void ToggleFavorite(UE::Editor::DataStorage::RowHandle Row);

	// Whether the user can add Rows to the favorites: folders only, as items go in palettes
	bool CanBeFavorites(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const;

	// Moves the favorite DroppedRow above TargetRow, or below it when bBelow is true, and saves the new order of the favorites
	void MoveFavorite(UE::Editor::DataStorage::RowHandle DroppedRow, UE::Editor::DataStorage::RowHandle TargetRow, bool bBelow);

	// Returns the right-click menu of SelectedRows: the entries of FillItemEntries, then, for one folder, its Add menu. With no selected
	// row, returns MakeAddNewMenu. Returns null for a menu with no entry, and when SelectedRows holds the row of the inline rename. The
	// item edit commands of the menu edit the items of SelectedRows, and edit no item when one of them is gone.
	// BeginRename starts the inline rename of a row, and defaults to BeginRenameItem
	TSharedPtr<SWidget> MakeItemContextMenu(TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows,
		TFunction<void(UE::Editor::DataStorage::RowHandle)> BeginRename = nullptr);

	// Adds the entries of IContentSource::FillItemContextMenu, then Add to Favorites or Remove from Favorites and the palette entries.
	// Returns true if it added an entry
	bool FillItemEntries(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) const;

	// Returns the widget of GenerateAddNewMenu for the current folders. Null for a menu with no entry
	TSharedPtr<SWidget> MakeAddNewMenu() const;

	// Returns the Add menu of the content source (IContentSource::GetAddNewMenuName) for Folders. Its new items open in the first of
	// Folders, which the view browses to first. Null when the menu is not registered or has no entry. Commands runs each entry of a
	// legacy section which names a command
	UToolMenu* GenerateAddNewMenu(TArray<UE::Editor::DataStorage::RowHandle> Folders, const TSharedPtr<FUICommandList>& Commands = nullptr) const;

	// Removes the row of the pending new item, which then creates nothing. Shows the rows again when bUpdatesRows is true
	void RemoveNewItemRow(bool bUpdatesRows);

	// Returns the rows selected in the table viewer, in no order
	TArray<UE::Editor::DataStorage::RowHandle> GetSelectedRows() const;

	bool IsSelected(UE::Editor::DataStorage::RowHandle Row) const;

	void ClearSelection();

	// Selects Rows in the table viewer once it lists them, over the next ticks. A table viewer gets its rows on a tick after a new
	// query stack, and drops a selection made before
	void SelectRowsOnNextTick(TArray<UE::Editor::DataStorage::RowHandle> Rows);

	// Builds the right-click menu of Viewer, the table viewer or the navigation tree, from its selected rows
	void BindContextMenu(const TSharedRef<UE::Editor::DataStorage::ITableViewer>& Viewer);

	// Returns the FContentSourceViewParamsColumn of the widget row of a view, so the widgets of its rows can read it
	FContentSourceViewParamsColumn MakeViewParamsColumn() const;

	// Broadcasts the rows of IContentSource::OnItemsChanged, after the view tests its search again and sorts its rows again
	UE::Editor::ContentBrowser::FOnItemsChanged OnItemsChanged;

	// Broadcasts after the selection of the table viewer changes, once SelectRowsOnNextTick selected all its rows
	FSimpleMulticastDelegate OnSelectionChanged;

	// Broadcasts after the current locations change, also when a collection becomes active
	FSimpleMulticastDelegate OnCurrentFoldersChanged;

	// Broadcasts after the active collection changes, or after no collection is active
	FSimpleMulticastDelegate OnActiveCollectionChanged;

	// Broadcasts the new dynamic collection picked in the save menu of the search, so the navigation tree shows it for the user to name
	FOnSearchSavedAsCollection OnSearchSavedAsCollection;

	// Broadcasts after the rows of GetFavoriteRows change
	FSimpleMulticastDelegate OnFavoritesChanged;

	// Broadcasts after the rows of GetShownRows change
	FSimpleMulticastDelegate OnShownRowsChanged;

	// Broadcasts after the rows of the navigation tree change while the current folders stay
	FSimpleMulticastDelegate OnNavigationTreeChanged;

	// Broadcasts on StartEditingPath, for the navigation bar
	FSimpleMulticastDelegate OnEditPathRequested;

	// Broadcasts after a setting of the Show section of the Settings menu changes
	FSimpleMulticastDelegate OnShowSettingChanged;

	// Broadcasts after ShowsFiltersPanel changes
	FSimpleMulticastDelegate OnFiltersPanelShownChanged;

	// Broadcasts after ShowsDetailsPanel changes
	FSimpleMulticastDelegate OnDetailsPanelShownChanged;

	// Broadcasts after the pinned queries change
	FSimpleMulticastDelegate OnPinnedQueriesChanged;

	// Broadcasts after the RootLocationKey of the hierarchy is mapped to another row, before the view goes to that row
	FSimpleMulticastDelegate OnRootChanged;

	// Broadcasts after GetExtraItemLocations changes
	FSimpleMulticastDelegate OnExtraItemLocationsChanged;

	// Broadcasts in the destructor of the view, so each panel saves its state for the next view of the settings name while the rows
	// still have their paths. Takes the view as an argument, as a weak pointer to a view cannot be pinned in its destructor
	FOnSaveSessionState OnSaveSessionState;

protected:
	//~ Begin SWidget Interface
	virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override;
	// Ctrl+mouse wheel over the table viewer changes the thumbnail size, as in SAssetView
	virtual FReply OnMouseWheel(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override;
	// Ctrl+L or F4 edits the path, as the Edit Path command of the Content Browser. F2, Ctrl+D, Delete and Ctrl+C run on the selected items, and Ctrl+V pastes into the current location
	virtual FReply OnKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent) override;
	// Slate sends OnDragEnter first to the widgets which start a drag, so the drag of a row of the item list or of the sources tree gets the
	// path keys of its rows while the rows live
	virtual void OnDragEnter(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override;
	// A drop of items of the content source on the item list opens the Move Here and Copy Here menu for the location under the cursor, else
	// for the current location, as in SAssetView
	virtual FReply OnDragOver(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override;
	virtual FReply OnDrop(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override;
	virtual void OnDragLeave(const FDragDropEvent& DragDropEvent) override;
	// The mouse thumb buttons go back and forward, as in SContentBrowser
	virtual FReply OnMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override;
	virtual FReply OnMouseButtonDoubleClick(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override;
	virtual FReply OnPreviewMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override;
	virtual FReply OnPreviewKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent) override;
	//~ End SWidget Interface

private:
	friend class ::FNavigableContentViewSpec;

	// Finds the searchers of the cell constructor of each column in CellWidgetPurpose, and the sorter of NameColumn
	void FindColumnSearchersAndNameSorter();

	// The navigation tree of the rows, for a view with a hierarchy
	TedsContentBrowser::Private::FContentSourceRowTree GetRowTree() const;

	// IsListedAndNotExcluded, with the locations of the extra items of Tree
	bool IsListedAndNotExcluded(const TedsContentBrowser::Private::FContentSourceRowTree& Tree, UE::Editor::DataStorage::RowHandle Row) const;

	// Updates ExtraItemLocations with FContentSourceRowTree::FindExtraItemLocations below each location of ChangedItems, or below
	// RootLocation for no changed item. Returns the extra items which gained, lost or changed their location, for which the caller
	// broadcasts OnExtraItemLocationsChanged
	TArray<UE::Editor::DataStorage::RowHandle> UpdateExtraItemLocations(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems);

	// Returns true for a row which the search of all the levels below the current locations lists: one of CurrentFolders above it, or
	// RootLocation for SearchesAllItems, no FHideRowFromUITag on the row, and only navigable rows with no FHideRowFromUITag between them
	bool IsListedBelowCurrentFolders(UE::Editor::DataStorage::RowHandle Row) const;

	// Updates the search on a change of the content source, and broadcasts OnItemsChanged
	void OnContentSourceItemsChanged(TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems);

	// Updates the search of the rows on a change of the Content Browser settings, such as the search of the paths
	void OnContentBrowserSettingChanged(FName PropertyName);

	// Shows the search text in the names of the table viewer
	void UpdateHighlightText();

	// Returns the text search of the search text, or null for an empty search text
	TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> MakeTextSearch() const;

	// Returns Text in the search syntax of SAssetView, or null for an empty text
	TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> MakeTextSearch(const FString& Text) const;

	// Returns the search of TextSearch and BadgeFilters on Rows, which keeps the result of each row while the row stays in Rows
	TSharedRef<TedsContentBrowser::Private::FRowSearchNode> MakeSearchNode(TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> Rows,
		TSharedPtr<const TedsContentBrowser::Private::FRowTextSearch> TextSearch, TedsContentBrowser::Private::FSearchBadgeFilters BadgeFilters);

	// Returns the rows of a palette or of a static collection, InPickedRows, with the search of the user. A static collection shows only
	// the rows which its content source shows in a location. bKeepsPickedOrder keeps the order of InPickedRows, else the rows are sorted
	// by name
	TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> MakeItemListQueryStack(const TArray<UE::Editor::DataStorage::RowHandle>& InPickedRows, bool bKeepsPickedOrder);

	// Reads the items of the palette again, and puts its unsaved search, else its saved search, in the search of the view
	void ReadPaletteContents();

	// Records the search of the view as the unsaved search of its palette, or clears it when it matches the saved search
	void UpdateUnsavedPaletteSearch();

	// Saves the search of the view as a new palette
	void SaveSearchAsPalette();

	// Returns the menu of the save button of the search: Save as Palette, then the entries which save the search as a dynamic collection
	TSharedRef<SWidget> MakeSaveSearchMenu();

	// Returns the queries of the active badges which a new palette or dynamic collection saves, with a path badge for each current
	// location, as the search lists the rows below them, unless a saved badge already sets a path or a collection is active. Leaves out the
	// queries of the pinned filters when bLeavesOutPinnedQueries is set, but not a query which the search of the active dynamic
	// collection holds
	TArray<FString> GetBadgeQueriesToSave(bool bLeavesOutPinnedQueries) const;

	// Returns true if the saved search of the active dynamic collection holds Query, such as "type:mesh" or "not(type:mesh)"
	bool IsCollectionSearchQuery(FStringView Query) const;

	// Adds the palette entries of the right-click menu of SelectedRows: save them as a palette, add them to one, remove them from this one
	void AddPaletteMenuEntries(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) const;

	// Adds the collection entries of the right-click menu of SelectedRows: Manage Collections, and Remove From the active static collection
	void AddCollectionMenuEntries(FMenuBuilder& MenuBuilder, TConstArrayView<UE::Editor::DataStorage::RowHandle> SelectedRows) const;

	// Puts the search of the user back for the active static collection, or puts the search of the active dynamic collection in the search
	// box
	void ApplyActiveCollection();

	// Returns true while the active collection is a static collection
	bool IsStaticCollectionActive() const;

	// Returns true while the view lists the items of all the levels below RootLocation, for a dynamic collection or a palette
	bool SearchesAllItems() const;

	// Returns the collections which give the items of the active static collection: also its child collections in a view with no
	// hierarchy, or while the view hides the locations in its item list, as SAssetView
	ECollectionRecursionFlags::Flags GetActiveCollectionRecursionMode() const;

	// Goes from the active collection to the locations of the current entry of the navigation history, else to the root
	void ReturnFromActiveCollection();

	// Makes no collection active, and gives the search of the user back
	void ClearActiveCollection();

	// Puts back the search which the user had before a dynamic collection replaced it
	void RestoreUserSearch();

	// Binds the events of the container of ActiveCollection which change what the view shows, or removes them
	void BindCollectionEvents();
	void UnbindCollectionEvents();

	// Starts a drag of the selected rows: the assets of the rows which have one, such as into a viewport, and every row, which a drop on a
	// location of the content source moves or copies. A drop which a target takes adds the rows with an asset to Recent
	FReply OnTileDragDetected(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent);

	// Returns the location of the item list under the cursor of a drag, else the first current location, else InvalidRowHandle
	UE::Editor::DataStorage::RowHandle FindDropLocation(const FDragDropEvent& DragDropEvent);

	// Returns the text of Row which TextSearch tests: its name, its path when the search tests paths, and the text of each column
	// which the search names
	TedsContentBrowser::Private::FRowSearchText ReadRowSearchText(
		UE::Editor::DataStorage::RowHandle Row,
		const TedsContentBrowser::Private::FRowTextSearch& TextSearch) const;

	// Returns true while the search tests rows
	bool IsSearching() const;


	// Returns the fraction of the rows which the search tested
	TOptional<float> GetSearchProgress() const;

	// Updates ShownRows and keeps the selected rows selected once the new rows list them. With bHoldsLastRows, as for a change of the
	// search, it shows the last rows until the new search and sort end
	void UpdateShownRowsKeepingSelection(bool bHoldsLastRows = false);

	// Returns the selected rows of the table viewer, and the rows which wait for SelectRowsOnNextTick
	TArray<UE::Editor::DataStorage::RowHandle> GetSelectedAndPendingRows() const;

	// Returns the item count at the bottom of the view, as SAssetView::GetAssetCountText
	FText GetItemCountText() const;
	static FText FormatItemCountText(int32 ItemCount, int32 SelectedCount);

	// The widgets of a panel which MakePanel makes: Container holds the panel, and Panel is the widget which its constructor makes
	struct FPanelWidgets
	{
		TSharedRef<SWidget> Container;
		TWeakPtr<SWidget> Panel;
	};

	// Returns the panel of the view made by the constructor of Purpose, on a widget row with an FNavigableContentViewColumn
	FPanelWidgets MakePanel(const UE::Editor::DataStorage::IUiProvider::FPurposeID& Purpose);

	// Returns the search panel, the progress bar, the table viewer and the item count, below the Back and Forward buttons and the
	// navigation bar of a view with a hierarchy and the Settings menu with ShowViewSettings
	TSharedRef<SWidget> MakeContentPanel();

	TSharedRef<SWidget> MakeSettingsMenu();

	// Adds a toggle of the Show section of the Settings menu for bShowSetting, a member of this view
	void AddShowEntry(FMenuBuilder& MenuBuilder, const FText& Label, const FText& ToolTip, bool& bShowSetting);

	// Sets bShowSetting, a member of this view, saves it, and shows the rows again
	void SetShowSetting(bool& bShowSetting, bool bShow);

	// Returns the menu of the Sort button of the Grid view, as SAssetView::PopulateSortingButtonMenu
	TSharedRef<SWidget> MakeSortMenu();

	void SetSortGridDescending(bool bDescending);

	// Returns a new table viewer of ViewType, populated by ShownRows
	TSharedPtr<UE::Editor::DataStorage::ITableViewer> MakeTableViewer();

	// Returns the table viewer of the List view or the Column view, with the columns of the content source
	TSharedRef<UE::Editor::DataStorage::ITableViewer> MakeListTableViewer();

	// Returns the sorts of the header of a table viewer of the List or the Column view, the primary sort first
	static TArray<TedsContentBrowser::Private::FHeaderColumnSort> ReadHeaderSorts(const TSharedRef<UE::Editor::DataStorage::ITableViewer>& Viewer);

	// Sorts the header of a table viewer of the List or the Column view by Sorts, as a click on each header does
	static void ApplyHeaderSorts(const TSharedRef<UE::Editor::DataStorage::ITableViewer>& Viewer, TConstArrayView<TedsContentBrowser::Private::FHeaderColumnSort> Sorts);

	// Returns the edge length of a thumbnail of the current view type, in slate units
	float GetThumbnailSizeValue() const;

	// Gives the thumbnail size and its edge length to the widget row of the table viewer, which its thumbnails read
	void UpdateThumbnailSizeColumns();

	// Reads the settings saved under SettingsName in UNavigableContentViewSettings, and keeps the current ones if none are saved
	void LoadSettings();

	// Writes the current settings under SettingsName in UNavigableContentViewSettings, in memory only, as SContentBrowser::SaveSettings
	// writes GConfig. The destructor writes them to disk
	void SaveSettings();

	// The saved settings which hold the thumbnail sizes: one entry for all the palettes of a Content Browser, else SettingsName
	FName GetThumbnailSettingsName() const;

	// Broadcasts OnSaveSessionState, and keeps the search text for the next view of SettingsName in this editor session. Not saved to
	// disk
	void SaveSessionState();

	// Returns the saved current folders of SettingsName, the current folder first
	TArray<FString> GetSavedFolderPaths() const;

	// Goes to SavedFolderPaths, from the current entry of the history, once the navigation tree lists them, and to the location above
	// the first of them until then
	void RestoreSavedFolders(TArray<FString> SavedFolderPaths);

	// Restores the search text which SaveSessionState kept for SettingsName
	void RestoreSessionState();

	// Replaces ShownRows with a new query stack from MakeTableViewerQueryStack
	void UpdateShownRows();

	// Returns a new query stack for the table viewer: the rows of QueryDescription below each current folder, or every row of
	// QueryDescription without a hierarchy, without ExcludedItems, sorted by name, in reverse in the Grid view with
	// bSortGridDescending
	TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> MakeTableViewerQueryStack();

	// Sets QueryRows to a node after Rows, the results of AllLevelQueryResults, and returns it
	TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> AddQueryRowsNode(TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> Rows);

	void BindTableViewerDoubleClick(UE::Editor::DataStorage::RowHandle WidgetRow);

	// Broadcasts OnSelectionChanged for each change of the selection of the table viewer which SelectRowsOnNextTick does not make
	void BindTableViewerSelectionChanged(UE::Editor::DataStorage::RowHandle WidgetRow);

	// Returns the content panel in the splitters of the panels: the Sources and Filters panels on its left, the details on its right
	// or below it
	TSharedRef<SWidget> MakeHierarchyView();

	// Returns the smallest width of the details panel: the width of its buttons, and at least DetailsMinWidth
	float GetDetailsMinWidth() const;

	// Returns true if the details go below the items of a view Width wide: right of the items at its minimum width, the details would
	// leave them less than ItemsMinWidth beside the shown left panels
	bool IsDetailsBelowForWidth(float Width) const;

	// Returns the Sources panel: the navigation tree, whose headings hold the favorites and the sections of the folders
	TSharedRef<SWidget> MakeSourcesPanel();

	// The Filter Display section of the Settings menu, whose Vertical layout shows the Filters panel
	void AddFilterDisplaySection(FMenuBuilder& MenuBuilder);

	void SetFiltersVertical(bool bVertical);

	// Broadcasts OnFiltersPanelShownChanged and OnDetailsPanelShownChanged for the panels which were shown or hidden
	void UpdatePanelsShown();

	// Replaces the pinned queries, each as its query text, with no duplicate, and saves them
	void SetPinnedQueries(TConstArrayView<FString> Queries);

	// Registers the observer of the removal of FFavoriteTag from a favorite row, once its item row is gone
	void RegisterFavoriteObserver();

	// Points each favorite row of the content source at the row of its path, renames the favorite of a row which got a new path, tags
	// the favorite rows whose item row exists, and broadcasts OnFavoritesChanged when the shown favorites changed
	void UpdateFavoriteRows();

	// Returns the path key of each of Rows, or an empty array when one of Rows cannot be a favorite: the root, or a row with no path
	TArray<FString> GetFavoritePathKeys(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const;

	// Runs UpdateFavoriteRows on the next tick of the core ticker, once for all the changes of a frame
	void RequestFavoriteRowsUpdate();

	// Navigates to the given row
	void NavigateTo(UE::Editor::DataStorage::RowHandle Row);

	// Shows the current folders in the table viewer, saves them, and broadcasts OnCurrentFoldersChanged
	void UpdateViewsForCurrentPath();

	// Returns true for the root, and for a navigable row with only navigable rows between it and the root, none of them hidden with
	// FHideRowFromUITag
	bool IsFolderInTree(UE::Editor::DataStorage::RowHandle Row) const;

	// Returns the deepest row of Path in the navigation tree, or the root, then each other row of Folders in the tree
	TArray<UE::Editor::DataStorage::RowHandle> FindFoldersInTree(TConstArrayView<UE::Editor::DataStorage::RowHandle> Path,
		TConstArrayView<UE::Editor::DataStorage::RowHandle> Folders) const;

	// Returns the deepest location of the navigation tree above Path, with the case of Path, or the root
	UE::Editor::DataStorage::RowHandle FindLocationAbovePath(FStringView Path) const;

	// Returns the child rows of Rows of Kind with Name in the same case, or in any case when none has the same case
	TArray<UE::Editor::DataStorage::RowHandle> FindChildRowsByName(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows, const FString& Name, TedsContentBrowser::Private::EChildRowKind Kind) const;

	// Returns the rows of Keys from GetItemPathKey, each a folder or an item as its key says, with the case of its key. A key which two
	// rows share gives both
	TArray<UE::Editor::DataStorage::RowHandle> FindItemsByPathKey(TConstArrayView<FString> Keys) const;

	// Returns the location of each extra item on the paths of PathKeys, from a walk down each path key, with the location which the view
	// knows for an extra item which two locations list. A content source can replace an extra item before the OnItemsChanged which
	// updates ExtraItemLocations, and the walk finds the new row
	TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> FindPathExtraItemLocations(TConstArrayView<FString> PathKeys) const;

	// Returns the index of the nearest entry of NavigationHistory in the Direction (-1 for back, 1 for forward) from HistoryIndex
	// whose first folder is still in the navigation tree, with other folders than the current ones, or INDEX_NONE
	int32 FindHistoryIndex(int32 Direction) const;

	// Returns the folders of the entry of NavigationHistory at Index which are in the navigation tree: each row of the entry while it
	// keeps its path, else the row found by the path
	TArray<UE::Editor::DataStorage::RowHandle> ResolveHistoryFolders(int32 Index) const;

	// Returns the folder of the path at FolderIndex of the entry of NavigationHistory at Index, as ResolveHistoryFolders finds it, or an
	// invalid row
	UE::Editor::DataStorage::RowHandle ResolveHistoryFolder(int32 Index, int32 FolderIndex) const;

	// Returns the paths of the folders of the entry of NavigationHistory at Index: the path now of each folder which the view finds,
	// else the saved path, so a folder which the content source did not add yet keeps its place
	TArray<FString> GetHistoryFolderPaths(int32 Index) const;

	// Returns the path of each row of Rows which has one
	TArray<FString> GetItemPaths(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows) const;

	// Goes to the entry of NavigationHistory at Index without adding an entry, and selects the rows which were selected there
	void NavigateToHistoryIndex(int32 Index);

	// Keeps the rows selected in the table viewer in the current entry of the history, for a later Back or Forward
	void SaveSelectionInHistory();

	// Goes back or forward for a thumb button of the mouse. Returns Unhandled for another button
	FReply HandleThumbMouseButton(const FPointerEvent& MouseEvent);

	// Returns the tooltip of the Back or the Forward button, such as "Back to Colors"
	FText GetHistoryToolTip(int32 Direction) const;

	// Returns the RootDisplayName of Hierarchy, or "All", the name of the root folder of SPathView
	FText GetRootDisplayName() const;

	// Returns the NavigableRowsDisplayName of Hierarchy, or "Folders"
	FText GetNavigableRowsDisplayName() const;

	// Hides the view while RootLocation is not an assigned row, so the user cannot browse the rows of a removed root
	EVisibility GetHierarchyViewVisibility() const;

private:
	UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;

	TSharedPtr<UE::Editor::ContentBrowser::IContentSource> ContentSource;

	EAssetViewType::Type ViewType = EAssetViewType::Column;

	bool bShowViewSettings = false;

	FName SettingsName;

	FName ContentBrowserName;

	// The thumbnail size of each view type, with the defaults of SAssetView
	TMap<EAssetViewType::Type, EThumbnailSize> ThumbnailSizes = {
		{ EAssetViewType::Tile, EThumbnailSize::Medium },
		{ EAssetViewType::List, EThumbnailSize::Medium },
		{ EAssetViewType::Column, EThumbnailSize::Tiny } };

	// The hidden columns of the List and the Column views
	TMap<EAssetViewType::Type, TArray<FName>> HiddenColumnNames;

	// The sorts of the header of the last List or Column view, which the next one takes, as the sort manager of SAssetView outlives
	// its list
	TArray<TedsContentBrowser::Private::FHeaderColumnSort> HeaderSorts;

	// The direction of the Sort button of the Grid view. The List and Column views sort by their headers
	bool bSortGridDescending = false;

	// The settings of the Show section of the Settings menu, as in SAssetView and SContentBrowser
	bool bShowFolders = true;
	bool bShowFavorites = true;
	bool bShowDependencies = true;
	bool bShowCollections = true;
	// Shows the root as the All folder of the navigation tree
	bool bShowAllFolder = false;

	// The sections of the navigation tree
	bool bFavoritesSectionExpanded = true;
	bool bTreeSectionExpanded = true;
	bool bReadOnlyTreeSectionExpanded = true;
	bool bCollectionsSectionExpanded = true;

	// The toggles of the panels, and the Filter Display
	bool bShowSourcesPanel = true;
	bool bShowDetailsPanel = false;
	bool bFiltersVertical = false;

	// The widths of the Sources and Filters panels, and the share of the details in their splitter
	float SourcesPanelWidth = 230.f;
	float FiltersPanelWidth = 180.f;
	float DetailsPanelSize = 0.25f;

	// The splitter of the Sources panel, the Filters panel and the items, and the splitter of those and the details, whose orientation
	// Tick sets
	TSharedPtr<SSplitter> PanelsSplitter;
	TSharedPtr<SSplitter> DetailsSplitter;
	bool bIsDetailsBelow = false;

	// The content panel and the content of each side panel
	TSharedPtr<SWidget> ContentPanelWidget;
	TSharedPtr<SWidget> FiltersPanelContent;
	TSharedPtr<SWidget> DetailsPanelContent;

	// The last values of ShowsFiltersPanel and ShowsDetailsPanel, which UpdatePanelsShown compares
	bool bWasFiltersPanelShown = false;
	bool bWasDetailsPanelShown = false;

	// See GetPinnedQueries
	TArray<FString> PinnedQueries;

	// The place of the Grid thumbnails between the smallest and the largest edge length of the thumbnail size, from 0 to 1, as
	// SAssetView::ZoomScale
	float ZoomScale = 0.f;

	TArray<UE::Editor::ContentBrowser::FTableViewerInitParams::FColumnParams> Columns;

	TWeakObjectPtr<const UScriptStruct> NameColumn;

	UE::Editor::DataStorage::IUiProvider::FPurposeID CellWidgetPurpose;

	UE::Editor::DataStorage::IUiProvider::FPurposeID TileWidgetPurpose;

	// The searchers of the cell constructor of NameColumn, which give the name of a row
	TArray<TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>> NameSearchers;

	// The column types of each key of the search text, the display name of the column type, as the header of the column shows it
	TMap<FName, TArray<TWeakObjectPtr<const UScriptStruct>>> ColumnTypesBySearchKey;

	// The searchers of the cell constructor of each column
	TMap<TWeakObjectPtr<const UScriptStruct>, TArray<TSharedPtr<const UE::Editor::DataStorage::FColumnSearcherInterface>>> ColumnSearchersByType;

	// The search text and the badges. Shared, because the filter menu of the search panel binds to it
	TSharedPtr<TedsContentBrowser::Private::FContentSourceSearch> Search;

	// The sorter of the cell constructor of NameColumn, which sorts the rows by name. Null when the constructor has none
	TSharedPtr<const UE::Editor::DataStorage::FColumnSorterInterface> NameSorter;

	TOptional<UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams> Hierarchy;

	// The row mapped to the RootLocationKey of Hierarchy. The tree does not show this row, and the user cannot
	// navigate above it.
	UE::Editor::DataStorage::RowHandle RootLocation = UE::Editor::DataStorage::InvalidRowHandle;

	// The location of each item of FindExtraItems of Hierarchy, for the walks up, which the relation cannot give. Written only by
	// UpdateExtraItemLocations
	TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> ExtraItemLocations;

	// The extra items of each location of ExtraItemLocations, which the item list shows. Written only by UpdateExtraItemLocations
	TMap<UE::Editor::DataStorage::RowHandle, TArray<UE::Editor::DataStorage::RowHandle>> ExtraItemsByLocation;

	// The rows of the paths from RootLocation to the locations of ExtraItemsByLocation. Written only by UpdateExtraItemLocations
	TSet<UE::Editor::DataStorage::RowHandle> ExtraItemPathRows;

	UE::Editor::DataStorage::FQueryDescription QueryDescription;

	TFunction<bool(UE::Editor::DataStorage::RowHandle)> ExcludedItems;

	TSharedPtr<UE::Editor::DataStorage::ITableViewer> TableViewer;

	// The rows of the table viewer
	TSharedPtr<UE::Editor::DataStorage::QueryStack::IRowNode> ShownRows;

	// The name sort of ShownRows. Null without NameSorter
	TSharedPtr<UE::Editor::DataStorage::QueryStack::FRowSortNode> NameSortNode;

	// True if the search of ShownRows tests the paths, from the Content Browser setting
	bool bShownRowsSearchPaths = false;

	// The node of ShownRows which tests the search text and the badges. Null while neither filters the rows
	TSharedPtr<TedsContentBrowser::Private::FRowSearchNode> SearchNode;

	// SearchNode, after the nodes of the earlier searches which it refines, first to last
	TArray<TSharedPtr<TedsContentBrowser::Private::FRowSearchNode>> SearchChain;

	// The search text, current folders and badges of the last search of all the levels, which a narrower search refines
	FString RefinedSearchText;
	TArray<UE::Editor::DataStorage::RowHandle> RefinedFolders;
	TArray<FString> RefinedBadgeQueries;
	bool bRefinedSearchesPaths = false;

	// The rows of all the levels below the current folder, while a search lists them. Null otherwise
	TSharedPtr<TedsContentBrowser::Private::FChangedRowsNode> AllLevelRows;

	// The query results of all the levels, before the row filters, while a search lists them. Null otherwise
	TSharedPtr<TedsContentBrowser::Private::FChangedRowsNode> QueryRows;

	// The query results of all the levels which the filter of the rows below the current locations tests, while a search of a location
	// of a content source with extra items lists them. Null otherwise
	TSharedPtr<TedsContentBrowser::Private::FChangedRowsNode> BelowLocationsQueryRows;

	// The filter of BelowLocationsQueryRows which keeps the rows below the current locations. Null with no BelowLocationsQueryRows
	TSharedPtr<UE::Editor::DataStorage::QueryStack::FRowFilterNode> BelowLocationsFilter;

	// The query results nodes of all the levels, while a search lists them
	TArray<TSharedPtr<TedsContentBrowser::Private::FAllLevelQueryResultsNode>> AllLevelQueryResults;

	// For each folder above the rows which IsListedBelowCurrentFolders tested since the rows of all the levels changed: true if the
	// folder lists its rows
	mutable TMap<UE::Editor::DataStorage::RowHandle, bool> ListedFolders;

	// The path of each folder above the rows which the search read, until a change of the content source can rename a folder. A search
	// reads the path of each row, and the rows of a folder share its path. A folder which moves with no OnItemsChanged keeps its path
	mutable TMap<UE::Editor::DataStorage::RowHandle, TOptional<FString>> SearchedFolderPaths;
	mutable FRWLock SearchedFolderPathsLock;

	// The root of the paths of SearchedFolderPaths
	UE::Editor::DataStorage::RowHandle SearchedFolderPathsRoot = UE::Editor::DataStorage::InvalidRowHandle;

	// The words of MaskedTextSearch which the path of each folder in SearchedFolderPaths matches
	mutable TMap<UE::Editor::DataStorage::RowHandle, uint32> SearchedFolderWordMasks;
	mutable const TedsContentBrowser::Private::FRowTextSearch* MaskedTextSearch = nullptr;

	// True while the search reads SearchedFolderPaths on worker threads after CacheSearchedFolderPaths, which reads it with no lock
	mutable std::atomic<bool> bAreSearchedFolderPathsFrozen = false;

	// The rows above the name sort of ShownRows, which give the rows a new revision for a value changed in place
	TSharedPtr<TedsContentBrowser::Private::FChangedRowsNode> ChangedRows;

	// Holds the widget of TableViewer, which SetViewType replaces
	TSharedPtr<SBox> TableViewerBox;

	// The panels which MakePanel built for the purposes of UNavigableContentViewPanelFactory, which the tests read
	TWeakPtr<SWidget> DetailsPanel;
	TWeakPtr<SWidget> FiltersPanel;
	TWeakPtr<SWidget> NavigationBarPanel;
	TWeakPtr<SWidget> NavigationTreePanel;
	TWeakPtr<SWidget> SearchPanel;

	// The rows which SelectRowsOnNextTick selects once the table viewer lists them
	TArray<UE::Editor::DataStorage::RowHandle> PendingSelectedRows;

	FTSTicker::FDelegateHandle PendingSelectionTicker;

	// Ends the inline rename of BeginRenameItem, which then renames nothing
	void EndItemRename();

	// Ends the inline rename of BeginRenameItem when the item list no longer shows its row, as after a search or a refresh
	void EndItemRenameOfHiddenRow();

	// Returns true while the item list shows a new item or an inline rename
	bool HasInlineRename() const;

	// The row of BeginNewItem, first in ShownRows while it lives
	UE::Editor::DataStorage::RowHandle NewItemRow = UE::Editor::DataStorage::InvalidRowHandle;

	// The item edit commands for the rows selected in the item list
	TSharedRef<FUICommandList> ItemCommands = MakeShared<FUICommandList>();

	// The number returned by GetItemEditRevision
	uint32 ItemEditRevision = 0;

	TedsContentBrowser::Private::FItemDropTarget ItemDropTarget;

	// The path key of the current folder of NewItemRow, which keeps the row when a refresh replaces the folder row
	FString NewItemFolderKey;

	// The rows of GetFavoriteRows and of GetFavoriteEntryRows
	TArray<UE::Editor::DataStorage::RowHandle> FavoriteRows;
	TArray<UE::Editor::DataStorage::RowHandle> FavoriteEntryRows;

	// The observer of RegisterFavoriteObserver
	UE::Editor::DataStorage::QueryHandle FavoriteObserver = UE::Editor::DataStorage::InvalidQueryHandle;

	// The ticker of RequestFavoriteRowsUpdate, while an update waits
	FTSTicker::FDelegateHandle FavoriteRowsUpdateTicker;

	// The rows from RootLocation (first entry) down to the current folder (last entry). Empty while the RootLocationKey of Hierarchy
	// is not mapped
	TArray<UE::Editor::DataStorage::RowHandle> CurrentPath;

	// The folders which the table viewer shows the rows of, as the selected folders of SPathView: the current folder first, then the
	// other folders selected in the navigation tree. Empty while CurrentPath is empty
	TArray<UE::Editor::DataStorage::RowHandle> CurrentFolders;

	// An entry of the history keeps paths, because a compile can replace the rows of a content source while the view is open
	struct FHistoryEntry
	{
		// The paths of the current folders of the entry, the folder of the breadcrumb first
		TArray<FString> FolderPaths;
		// The rows of FolderPaths when the view went to them, which ResolveHistoryFolders uses while they keep their paths
		TArray<UE::Editor::DataStorage::RowHandle> Folders;
		// The path keys (GetItemPathKey) of the last selection of the table viewer, saved while the folders of the entry were the
		// current folders
		TArray<FString> SelectedRowKeys;
	};

	// The folders the view went to, oldest first. HistoryIndex is the entry of the current folders
	TArray<FHistoryEntry> NavigationHistory;
	int32 HistoryIndex = INDEX_NONE;

	// The palette of the view, or None
	FName PaletteId;
	TedsContentBrowser::Private::Palettes::EPaletteKind PaletteKind = TedsContentBrowser::Private::Palettes::EPaletteKind::Custom;
	FName FavoritesSourceName;

	// True while ReadPaletteContents sets the search, which is no change of the user
	bool bIsReadingPaletteSearch = false;

	// The saved search of the palette as the search writes it, sorted, such as "not(<specifier>:abstract)" for "<specifier>!=abstract"
	TArray<FString> SavedPaletteQueries;
	FString SavedPaletteText;
	TArray<FNavigableContentViewSearchPill> SavedPalettePills;

	// The listed items of the palette, for Recent and a palette of picked items
	TOptional<TArray<FString>> PalettePathKeys;

	FDelegateHandle PaletteContentsChangedHandle;

	// The collection which the view shows, or unset while it shows its current locations
	TOptional<FCollectionRef> ActiveCollection;

	// True while the table viewer shows the selection of a collection, also once the collection is cleared before a navigation
	bool bSelectionIsOfCollection = false;

	// The saved search of the active dynamic collection, when the view last put it in its search. Unset for a static collection
	TOptional<FString> ActiveDynamicQuery;

	// The query of each badge which the saved search of the active dynamic collection made, such as "type:mesh", with no "not(...)"
	TArray<FString> CollectionSearchQueries;

	// The rows of the active static collection which the item list was made with
	TArray<UE::Editor::DataStorage::RowHandle> ListedCollectionRows;

	// The rows of ListedCollectionRows and the locations above them, when the item list was made
	TSet<UE::Editor::DataStorage::RowHandle> ListedCollectionPathRows;

	// The active static collection and the child collections which gave ListedCollectionRows
	TArray<FCollectionNameType> ListedCollections;

	// The search of the user, kept aside while a dynamic collection fills the search box
	struct FUserSearch
	{
		FString Text;
		bool bIsTyping = false;
		TArray<FString> Queries;
		TArray<FString> InactiveQueries;
	};
	TOptional<FUserSearch> StashedUserSearch;
};
