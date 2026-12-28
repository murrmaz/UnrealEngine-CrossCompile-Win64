// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "DataStorage/Handles.h"
#include "DataStorage/MapKey.h"
#include "DataStorage/Queries/Conditions.h"
#include "DataStorage/Queries/Description.h"
#include "Delegates/Delegate.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Framework/Views/ITypedTableView.h"
#include "IContentBrowserSingleton.h"
#include "Internationalization/Text.h"
#include "Math/Color.h"
#include "Misc/Optional.h"
#include "Styling/SlateColor.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Textures/SlateIcon.h"
#include "UObject/NameTypes.h"

class FMenuBuilder;
class SWidget;
struct FAssetData;
struct FCollectionRef;

namespace UE::Editor::ContentBrowser
{
	// The filter and the look of a badge of the search box of a view, such as the badge "type:material"
	struct UE_INTERNAL FSearchFilter
	{
		// Returns true for a row which matches the badge. A badge in "not(...)" hides the rows which match. Set this or Conditions
		TFunction<bool(DataStorage::RowHandle Row)> PassesFilter;

		// True if PassesFilter only reads TEDS, or guards what it writes, so the view can test rows with it on worker threads, many at
		// once, while the game thread waits. A search of millions of rows then takes a few frames
		bool bCanTestOnAnyThread = false;

		// The conditions of the rows which match the badge, such as the tag of a kind of row. Set this or PassesFilter.
		// The view adds Conditions to the FConditions of QueryDescription when all are true:
		// - QueryDescription has no All, Any or None conditions, only FConditions or none
		// - Each badge of the same key, outside "not(...)", has Conditions
		// - The FConditions of QueryDescription and of the added badges hold at most 12 columns
		// Else the view tests Conditions for each row. For the query, Conditions holds no dynamic column with a name and no column
		// which QueryDescription selects.
		// The view keeps the result of each row test while the row stays listed, until OnItemsChanged names the row, so broadcast
		// OnItemsChanged for a change which the test reads, such as a new tag
		TOptional<DataStorage::Queries::FConditions> Conditions;

		FText ToolTip;

		// The color of the bar at the start of the badge. Unset uses the grey of the view
		TOptional<FLinearColor> Color;
	};

	DECLARE_MULTICAST_DELEGATE_OneParam(FOnItemsChanged, TConstArrayView<DataStorage::RowHandle> /*ChangedItems*/);

	/*
	 * Init Params used by the view (SNavigableContentView) displayed in place of the legacy Content Browser when this content source is active
	 */
	struct FTableViewerInitParams
	{
		struct UE_INTERNAL FHierarchyParams
		{
			// The relation that links a row to its parent row. Must be valid. Register it with bEnableSubjectChangedColumn,
			// so the navigation tree updates when a row moves to a new parent. Broadcast OnItemsChanged for a moved row too, so a
			// search tests it again
			DataStorage::RelationTypeHandle NavigationHierarchy = DataStorage::InvalidRelationTypeHandle;

			// The conditions that determine what rows are navigable. The navigation tree shows them, and
			// a double-click on one opens it. Must not be empty
			DataStorage::Queries::FConditions NavigableConditions;

			// The mapping domain of RootLocationKey
			FName RootLocationDomain;

			// The key of the root row whose content is shown. The tree does not show this row, and the user
			// cannot navigate above it. Must be mapped
			DataStorage::FMapKey RootLocationKey;

			// The heading shown above the navigation tree. No heading if left empty
			FText TreeTitle;

			// The heading of the navigable rows with FReadOnlyNavigableRowTag, which show in their own section below the others
			FText ReadOnlyTreeTitle;

			// The tint of the folder icon in the navigation tree, for a navigable row without an FSlateColorColumn
			FSlateColor NavigableRowColor = FSlateColor::UseForeground();

			// The name of the root row in the navigation tree and the breadcrumb. "All" if left empty
			FText RootDisplayName;

			// The name of the navigable rows in the Settings menu. "Folders" if left empty
			FText NavigableRowsDisplayName;

			// Returns the items which a location lists beside its children in NavigationHierarchy, for rows which cannot join that
			// relation. A navigable item is a location too, which the view asks again. The view calls it on the game thread: for every
			// location below the root when it opens, when OnItemsChanged names no item, and on each read of a palette; for each location
			// which OnItemsChanged names and each location below it; and when it lists the children of a location. When an answer
			// changes, broadcast OnItemsChanged with the changed items and their locations, or with a removed location. Give each item one location: the view shows an item which two locations list
			// in one of them at most. Select these items in QueryDescription too, so the search, the badges and the collections find them.
			// Leave unset when a location lists only its children
			TFunction<TArray<DataStorage::RowHandle>(DataStorage::RowHandle Location)> FindExtraItems;
		};

		struct UE_INTERNAL FColumnParams
		{
			// The TEDS column type shown in this column. Its cell constructor in CellWidgetPurpose makes the cell, and gives the sort and
			// the search of the column
			TWeakObjectPtr<const UScriptStruct> Type;

			// Hides the column in the Column view until the user shows it
			bool bHiddenInColumnView = false;

			// Hides the column in the List view until the user shows it
			bool bHiddenInListView = false;

			// If false, the column is always visible and cannot be hidden
			bool bCanBeHidden = true;
		};

		// The defaulted members copy the deprecated members with no deprecation warning
		PRAGMA_DISABLE_DEPRECATION_WARNINGS
		FTableViewerInitParams() = default;
		FTableViewerInitParams(const FTableViewerInitParams&) = default;
		FTableViewerInitParams(FTableViewerInitParams&&) = default;
		FTableViewerInitParams& operator=(const FTableViewerInitParams&) = default;
		FTableViewerInitParams& operator=(FTableViewerInitParams&&) = default;
		~FTableViewerInitParams() = default;
		PRAGMA_ENABLE_DEPRECATION_WARNINGS

		// The query that populates the table viewer. With a hierarchy, the table viewer shows the rows of this query
		// that are children of the current navigable row. Include the navigable rows in this query to show them too.
		DataStorage::FQueryDescription QueryDescription;

		// Return true to hide the given item from the view, regardless of the query. The view runs the test again when its rows
		// change, for the items which OnItemsChanged names, and, while it lists the items of all the levels, at most every half
		// second. Leave unset to show all items
		UE_INTERNAL TFunction<bool(DataStorage::RowHandle Row)> ExcludedItems;

		// The columns shown in the table viewer
		UE_DEPRECATED(6.0, "Use ColumnParams.")
		TArray<TWeakObjectPtr<const UScriptStruct>> Columns;

		// The columns of both the List and Column Views, in the order they will show. Unless NameColumn specifies a column, the first
		// column of this array is considered the Name Column
		UE_INTERNAL TArray<FColumnParams> ColumnParams;

		// The column which gives the name of each row. The view shows this name in the paths, the breadcrumb and the default details
		// panel, and sorts the rows
		// and the navigation tree by it. The tiles and the tree show the label of the ContentBrowser.Item.Label purpose instead. Leave
		// unset to use the first column of ColumnParams. The column must be in ColumnParams, and its cell constructor must give a
		// searcher, and a sorter which puts the navigable rows first. A name must not hold a '/', which the view puts between the
		// names of a path
		UE_INTERNAL TWeakObjectPtr<const UScriptStruct> NameColumn;

		// The widget purpose used by the List and the Column views to display the widgets in the cells
		DataStorage::IUiProvider::FPurposeID CellWidgetPurpose;

		// The widget purpose used by the Grid view to display the tile of each row. The default purpose, ContentBrowser.TileLabel,
		// makes the whole tile, not only its label
		UE_INTERNAL DataStorage::IUiProvider::FPurposeID TileWidgetPurpose = DataStorage::IUiProvider::FPurposeInfo("ContentBrowser", "TileLabel", NAME_None).GeneratePurposeID();

		// The table view type to use, currently only supports list and tile
		UE_DEPRECATED(6.0, "Use InitialViewMode.")
		ETableViewMode::Type TableViewMode = ETableViewMode::Type::List;

		// The initial view mode of the table viewer
		UE_INTERNAL EAssetViewType::Type InitialViewMode = EAssetViewType::Column;

		// Shows the menu of the view settings (view type, thumbnail sizes), and turns on what they control: Ctrl+wheel zoom, the
		// thumbnail size of the rows of the List and the Column views and their row tooltips. The view saves its view type and sizes
		// only with it
		UE_INTERNAL bool bShowViewSettings = false;

		// The navigation tree shown beside the table viewer. The table viewer is flat when this is unset
		UE_INTERNAL TOptional<FHierarchyParams> Hierarchy;
	};

	/*
	 * A Content Source is a construct that can customize the look and behavior of the content browser through TEDS (Editor Data Storage) intended
	 * to replace the legacy asset specific content browser.
	 * Currently supports displaying an STedsTableViewer driven by a query specified by the content source in place of the legacy content browser
	 * layout and widgets
	 * Content Sources can be registered with IContentBrowserSingleton which will cause them to be displayed in a vertical toolbar next to the
	 * Content Browser allowing a user to select and activate them.
	 *
	 * The view saves the shown lines of the details panel by item type, ignoring case, so two types which differ only in case share them.
	 *
	 * NOTE: This API is experimental and subject to change
	 */
	class IContentSource
	{
	public:
		virtual ~IContentSource() = default;

		// Get the internal name of the content source
		virtual FName GetName() = 0;

		// Get the user facing name of the content source
		virtual FText GetDisplayName() = 0;

		// Get an icon representing the content source
		virtual FSlateIcon GetIcon() = 0;

		// Get the init params used by the TEDS Table Viewer when this content source is active
		virtual void GetAssetViewInitParams(FTableViewerInitParams& OutInitParams) = 0;

		// Called when this content source is switched in
		virtual void OnContentSourceEnabled() {}

		// Called when this content source is swapped out
		virtual void OnContentSourceDisabled() {}

		// Runs when a non-navigable row is double-clicked, and on the Open button of the default details of a row. A double-click on a
		// navigable row navigates to it. Returns true if the content source opened the row, else the Open button opens the asset of
		// the row in its editor
		UE_INTERNAL virtual bool OnItemDoubleClicked(DataStorage::RowHandle Row)
		{
			return false;
		}

		// Adds the entries of the right-click menu of the rows selected at the moment of the click, navigable rows included.
		// Returns true if it added an entry. No menu shows when nothing is added
		UE_INTERNAL virtual bool FillItemContextMenu(FMenuBuilder& MenuBuilder, TConstArrayView<DataStorage::RowHandle> SelectedRows)
		{
			return false;
		}

		// The name of the tool menu which creates content: the menu of the Add button of the view, of a right-click in the empty view, and
		// the Create entries of the menu of a single folder. Its context holds a UContentSourceAddNewMenuContext. The view shows the Add
		// button only for a registered menu. None for no Add menu
		UE_INTERNAL virtual FName GetAddNewMenuName() const
		{
			return NAME_None;
		}

		// Gives the asset which a drag of Row out of the view carries, such as into a viewport. Returns false to use the asset data
		// column of the row, if it has one
		UE_INTERNAL virtual bool GetDragAssetData(DataStorage::RowHandle Row, FAssetData& OutAssetData) const
		{
			return false;
		}

		// Returns the path key under which the views save a folder, such as "/Verse.org/Colors/", for the Content Browser folder with the
		// package path PackagePath, such as "/Game/Maps". Empty for a folder the content source does not show
		UE_INTERNAL virtual FString GetFolderPathKey(FStringView PackagePath) const
		{
			return FString();
		}

		// Returns the rows of the items of the content source in the static collection. Leaves out a line of the collection which names no
		// row of the content source. The view reads the collection again on an update event of the collection, and on OnItemsChanged with
		// no row, so broadcast OnItemsChanged with no row when a line of the collection gets its row after the update event
		UE_INTERNAL virtual TArray<DataStorage::RowHandle> GetRowsInCollection(const FCollectionRef& Collection) const
		{
			return {};
		}

		// Adds the items of the given rows to the static collection, and leaves out a row which a collection cannot hold. Returns true if the
		// collection changed, else false with OutError set when the collection gives an error or can hold none of the rows. The default holds
		// no row in a collection, and returns false with no error
		UE_INTERNAL virtual bool AddRowsToCollection(const FCollectionRef& Collection, TConstArrayView<DataStorage::RowHandle> Rows, int32* OutNumAdded = nullptr, FText* OutError = nullptr) const
		{
			return false;
		}

		// Removes the items of the given rows from the static collection, and leaves out a row which a collection cannot hold. Returns true if
		// the collection changed, else false with OutError set when the collection gives an error or can hold none of the rows. The default holds
		// no row in a collection, and returns false with no error
		UE_INTERNAL virtual bool RemoveRowsFromCollection(const FCollectionRef& Collection, TConstArrayView<DataStorage::RowHandle> Rows, int32* OutNumRemoved = nullptr, FText* OutError = nullptr) const
		{
			return false;
		}

		// Returns the search which the view shows for the dynamic collection, or unset to show its saved search as it is
		UE_INTERNAL virtual TOptional<FString> GetSearchTextOfCollection(const FCollectionRef& Collection) const
		{
			return {};
		}

		// The content sources bar puts a separator between consecutive sources of different groups
		UE_INTERNAL virtual FName GetSourceBarGroup() const
		{
			return NAME_None;
		}

		// The color of the source, which the content sources bar shows as a line on the left of its button
		UE_INTERNAL virtual TOptional<FLinearColor> GetSourceBarColor() const
		{
			return {};
		}

		// Whether the content sources bar shows the button of the source smaller than the others
		UE_INTERNAL virtual bool HasCompactSourceBarButton() const
		{
			return false;
		}

		// Returns the words which the search box suggests while the user types a query: the query keys for an empty Key, such as
		// "type", else the values of Key, such as "material"
		UE_INTERNAL virtual TArray<FString> GetQuerySuggestions(FStringView Key) const
		{
			return {};
		}

		// Returns the filter menu of the search box, or null for no menu. GetSearchBadges returns the badges which are on, such as
		// "type:material" or "not(type:material)". SetSearchBadges replaces the badges which are on with the given ones
		UE_INTERNAL virtual TSharedPtr<SWidget> MakeFilterMenu(
			TFunction<TArray<FString>()> GetSearchBadges,
			TFunction<void(TConstArrayView<FString> Badges)> SetSearchBadges) const
		{
			return nullptr;
		}

		// Returns the filter of the query Key:Value or Key=Value, such as "type:material" for the key "type" and the value "material", or unset
		// for a key which the content source does not know. For a known key with an unknown value, it can return a filter which matches no
		// row, or unset. A value can be one which GetQuerySuggestions does not list
		UE_INTERNAL virtual TOptional<FSearchFilter> MakeSearchFilter(FStringView Key, FStringView Value) const
		{
			return {};
		}

		// Event to be broadcast on the game thread with the rows which change in place (a value, a tag or the parent), as TEDS doesn't
		// send events for value change inside a column. For a change of another row which the name of a row, a badge or a sort reads,
		// such as the type info row of a class, give the row which the view shows. An empty array means that any row can have changed,
		// such as after a compile. The view then tests its search again, sorts its rows again, and builds the details panel again
		// when it shows one of the rows. Do not broadcast from inside a handler of this event
		UE_INTERNAL FOnItemsChanged& OnItemsChanged()
		{
			return ItemsChangedEvent;
		}

	private:
		FOnItemsChanged ItemsChangedEvent;
	};
}
