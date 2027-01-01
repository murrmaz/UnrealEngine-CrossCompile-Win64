// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CollectionManagerTypes.h"
#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "DataStorage/Handles.h"
#include "Delegates/IDelegateInstance.h"
#include "Framework/Commands/UICommandList.h"
#include "SNavigableContentView.h"
#include "Templates/SharedPointer.h"
#include "Types/SlateEnums.h"
#include "UObject/NameTypes.h"
#include "Widgets/ContentSourceItemEdits.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SCompoundWidget.h"

class FNavigableContentViewSpec;
class ICollectionContainer;
class ISourceControlProvider;
class SBox;
class SScrollBar;
class SSearchBox;
class SVerticalBox;
struct FSourcesTreeCollectionColumn;

namespace UE::Editor::DataStorage
{
	class ICoreProvider;
	class SHierarchyViewer;

	namespace QueryStack
	{
		class FRowArrayNode;
		class IRowNode;
	}

	namespace Widgets
	{
		class FTedsDragDropOp;
	}
}

namespace TedsContentBrowser::Private
{
	class FSourcesTreeHierarchyData;

	/**
	 * The locations which the navigation tree shows as another location of their path, such as an extra location of the name of a child
	 * location. The tree shows the children of both below the shown location
	 */
	struct FMergedTreeLocations
	{
		/** The location which the tree shows in place of each merged location */
		TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> ShownLocations;
		/** The merged locations of each location which the tree shows in their place */
		TMultiMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> ByShownLocation;
	};

	/**
	 * The navigation tree of SNavigableContentView, in the sources panel: one tree with a heading for each section, the favorites, the
	 * navigable rows below the root of the view, as the path view of SContentBrowser, the rows below a navigable row with
	 * FReadOnlyNavigableRowTag, and the collections of the visible collection containers. A click on a navigable row goes to it, and
	 * a Ctrl+click goes to several rows. A click on a collection makes it the active collection. A search above the tree shows the rows
	 * whose names match it in every section, with their parents
	 */
	class SContentSourceNavigationTree final : public SCompoundWidget
	{
	public:
		using ESourcesSection = SNavigableContentView::ESourcesSection;

		SLATE_BEGIN_ARGS(SContentSourceNavigationTree) {}
		SLATE_END_ARGS()

		void Construct(const FArguments& InArgs, const TSharedRef<SNavigableContentView>& InView);

		virtual ~SContentSourceNavigationTree() override;

		// SWidget
		virtual void Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime) override;
		virtual FReply OnKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent) override;
		virtual FReply OnPreviewMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent) override;
		virtual void OnDragEnter(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override;
		// A drop of items of the content source on a location of the tree opens the Move Here and Copy Here menu, as in SPathView
		virtual FReply OnDragOver(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override;
		virtual FReply OnDrop(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override;
		virtual void OnDragLeave(const FDragDropEvent& DragDropEvent) override;
		// ~SWidget

		// Shows only the rows whose names contain Text, with their parents, expanded. An empty text shows every row, with the expansion
		// from before the search
		void SetSearchText(const FString& Text);

		// Returns the section whose heading is above Row, or unset for a row with no heading above it
		TOptional<ESourcesSection> GetSection(UE::Editor::DataStorage::RowHandle Row) const;

	private:
		// The tests read the tree and click its rows
		friend class ::FNavigableContentViewSpec;

		// Makes NavigationTree, which shows the rows of MakeNavigationTreeQueryStack
		TSharedRef<SWidget> MakeNavigationTree();

		// Returns a new query stack for the tree: the headings, the favorites and the navigable rows below the root of InView, or the
		// rows which match the search with their parents
		TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> MakeNavigationTreeQueryStack(const SNavigableContentView& InView);

		// Replaces the tree by a new tree with the same expanded rows
		void RebuildNavigationTree();

		bool HasTreeRows() const;

		// Returns true for a heading row, a favorite row or a collection row, which only this tree has
		bool IsSourcesRow(UE::Editor::DataStorage::RowHandle Row) const;

		// Returns the item row of a favorite row, and Row for another row
		UE::Editor::DataStorage::RowHandle GetTargetRow(UE::Editor::DataStorage::RowHandle Row) const;

		// Returns the item rows of the selected tree rows. A favorite row gives its item row, and a heading or a collection row gives none
		TArray<UE::Editor::DataStorage::RowHandle> GetSelectedItemRows() const;

		// Removes from Operation each selected tree row which the search of the tree hides, as GetSelectedItemRows leaves them out, if
		// Operation drags the selected tree rows, as the drag of a row of the tree does
		void RemoveRowsHiddenBySearch(UE::Editor::DataStorage::Widgets::FTedsDragDropOp& Operation) const;

		// Returns the selected tree rows which the search of the tree hides
		TSet<UE::Editor::DataStorage::RowHandle> FindSelectedRowsHiddenBySearch() const;

		// Starts the inline rename of ItemRow in place of the name of its selected tree row, else of the first tree row which shows ItemRow, as
		// F2 does in SPathView. A valid name renames ItemRow. Does nothing when no tree row is ItemRow or a favorite of ItemRow, or when the
		// content source cannot rename ItemRow
		void BeginItemRename(UE::Editor::DataStorage::RowHandle ItemRow);

		// Returns the function which calls BeginItemRename while the tree exists
		TFunction<void(UE::Editor::DataStorage::RowHandle)> MakeBeginItemRename();

		// Ends the inline rename with no rename, and puts the label back in the tree row
		void EndItemRename();

		// Calls EndItemRename when a refresh removed the row of the inline rename or its item
		void EndItemRenameOfRemovedRow();

		// Returns the location under the cursor of a drag. A favorite row gives its location. Returns InvalidRowHandle for a heading, a
		// collection row, or no row
		UE::Editor::DataStorage::RowHandle FindDropLocation(const FDragDropEvent& DragDropEvent);

		// Returns the heading of Section, with the number of rows which match the search
		FText GetSectionTitle(ESourcesSection Section) const;

		// Updates the favorite rows and the headings which the tree shows
		void UpdateFavoriteRows();
		void UpdateSectionRows();

		// Updates the navigable extra items of the view which the tree shows, and the navigable rows below them
		void UpdateExtraLocationRows();

		// Makes a row for each collection of the visible collection containers while the view shows the collections, and for each container
		// while there are several. A collection which still exists keeps its row, so the tree keeps its expansion
		void UpdateCollectionRows();

		// Binds the events of each collection container which change the collection rows, or removes them
		void BindCollectionContainerEvents();
		void UnbindCollectionContainerEvents();

		// Binds the events of the containers again when the collection manager adds or removes one, and updates the collection rows
		void OnCollectionContainersChanged(const TSharedRef<ICollectionContainer>& ChangedContainer);

		// Updates the revision control status of each collection row, as SCollectionView::UpdateCollectionItemStatus
		void UpdateCollectionStatuses();

		// Updates the status of each collection row on the next tick, so a burst of revision control state changes updates them once, as in
		// SCollectionView
		void UpdateCollectionStatusesOnNextTick();

		// Binds the state changes of the given revision control provider, which change the status of the collection rows
		void BindSourceControlStateChanged(ISourceControlProvider& Provider);
		void OnSourceControlProviderChanged(ISourceControlProvider& OldProvider, ISourceControlProvider& NewProvider);

		// Adds a row with the given column, of a collection or of the heading of a container, and binds the name commit of the row
		UE::Editor::DataStorage::RowHandle AddCollectionRow(FSourcesTreeCollectionColumn&& Collection);

		// Returns the row of the given collection, or no row while the tree does not show it
		UE::Editor::DataStorage::RowHandle FindCollectionRow(const FCollectionRef& Collection) const;

		// Starts the rename of the collection of the given row in that row, once the tree has scrolled the row into view
		void RequestCollectionRename(UE::Editor::DataStorage::RowHandle Row);

		// Scrolls PendingRenameRow into view once the tree has the row, as the tree scrolls only to the rows which it has
		void ScrollToPendingRenameRow();

		// Starts the rename of PendingRenameRow when the tree has scrolled it into view, as SCollectionView does
		void OnTreeRowScrolledIntoView(UE::Editor::DataStorage::RowHandle Row);

		// Returns the row of the one selected collection when the user can rename it, else no row
		UE::Editor::DataStorage::RowHandle FindRenamableCollectionRow() const;

		// Shows the given new collection in a row at the top of its parent, and starts the rename of its name, as in SCollectionView
		void ShowNewCollection(const Collections::FNewCollection& NewCollection);

		// Renames the collection of the given row to the given name. The row of a new collection creates the collection with the name, or
		// goes when the user cancels the name
		void CommitCollectionName(UE::Editor::DataStorage::RowHandle Row, const FText& Name, ETextCommit::Type CommitType);

		// Clears the search of the tree when it hides a collection of the given name
		void ClearSearchWhichHides(const FString& CollectionName);

		// Opens CreatedCollection and scrolls the tree to its row once the tree has the row, as SCollectionView does after a create
		void OpenCreatedCollection();

		// Returns the menu of the add button of the Collections heading, which creates a static collection
		TSharedRef<SWidget> MakeAddCollectionMenu() const;

		// Rebuilds the tree when the view shows or hides its root as the All folder, and shows or hides the favorites
		void OnShowSettingChanged();

		// Returns the paths of the rows of NavigationTree which are expanded, including the rows below a collapsed row, and each path of
		// PendingExpandedTreePaths
		TArray<FString> FindExpandedTreePaths(const SNavigableContentView& InView) const;

		// Keeps the paths of the expanded rows for the next view of the settings name of the view
		void SaveExpandedTreePaths(const SNavigableContentView& InView);

		// Expands the rows of PendingExpandedTreePaths once the tree has its rows, and tells the view that the navigable rows changed
		void OnNavigableRowsChanged();

		// Goes to the rows selected in the tree. A selected heading collapses or expands its section instead
		void OnNavigationTreeSelectionChanged(UE::Editor::DataStorage::RowHandle Row, ESelectInfo::Type SelectInfo);

		void SelectCurrentFoldersInTree();

		// Pins each heading scrolled above the tree to its top, and each heading below it to its bottom
		void UpdatePinnedHeadings();

		// The copy of a heading which stays above or below the rows. A click opens or closes the section and scrolls to its heading
		TSharedRef<SWidget> MakePinnedHeading(int32 SectionIndex);

		TWeakPtr<SNavigableContentView> View;

		UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;

		TSharedPtr<UE::Editor::DataStorage::SHierarchyViewer> NavigationTree;

		// The rows of NavigationTree, from MakeNavigationTreeQueryStack
		TSharedPtr<UE::Editor::DataStorage::QueryStack::IRowNode> NavigationTreeRows;

		// The parents of the rows of the tree, with the headings above the rows of their sections
		TSharedPtr<FSourcesTreeHierarchyData> HierarchyData;

		static constexpr int32 NumSections = 4;
		static_assert(NumSections == static_cast<int32>(ESourcesSection::Collections) + 1, "NumSections must count each value of ESourcesSection");

		// The heading row of each section, in the order of ESourcesSection
		UE::Editor::DataStorage::RowHandle SectionRows[NumSections] = {};
		// The headings, the favorite rows and the collection rows which the tree shows
		TSharedPtr<UE::Editor::DataStorage::QueryStack::FRowArrayNode> SectionRowsNode;
		TSharedPtr<UE::Editor::DataStorage::QueryStack::FRowArrayNode> FavoriteRowsNode;
		TSharedPtr<UE::Editor::DataStorage::QueryStack::FRowArrayNode> CollectionRowsNode;
		// The navigable extra items of the view and the navigable rows below them, which the query of the locations does not find
		TSharedPtr<UE::Editor::DataStorage::QueryStack::FRowArrayNode> ExtraLocationRowsNode;
		// The parent of each row of ExtraLocationRowsNode
		TMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle> ExtraLocationParents;
		// The rows of ExtraLocationRowsNode with FReadOnlyNavigableRowTag, which show in the read-only section
		TSet<UE::Editor::DataStorage::RowHandle> ReadOnlyExtraLocations;
		// The locations which share their path with another location of their shown parent, which the tree shows in their place
		TSharedRef<FMergedTreeLocations> MergedLocations = MakeShared<FMergedTreeLocations>();

		// The collection rows by container, each container heading before its collections, then by name
		TSharedRef<TArray<UE::Editor::DataStorage::RowHandle>> CollectionOrder = MakeShared<TArray<UE::Editor::DataStorage::RowHandle>>();

		// The containers bound by BindCollectionContainerEvents
		TArray<TSharedPtr<ICollectionContainer>> BoundCollectionContainers;

		// The handles of BindSourceControlStateChanged and of the change of the revision control provider
		FDelegateHandle SourceControlStateChangedHandle;
		FDelegateHandle SourceControlProviderChangedHandle;

		// True when UpdateCollectionStatusesOnNextTick was called after the last update of the status of the collection rows
		bool bCollectionStatusUpdateQueued = false;

		// True when a collection changed after the last update of the collection rows, which Tick then updates
		bool bCollectionRowsUpdateQueued = false;

		// True while a collection container is visible, which shows the Collections heading
		bool bHasVisibleCollectionContainers = false;

		// The Rename command of the collection rows, for its shortcut and its menu entry, as in SCollectionView
		TSharedRef<FUICommandList> CollectionCommands = MakeShared<FUICommandList>();

		// The item edit commands for the rows of GetSelectedItemRows
		TSharedRef<FUICommandList> ItemCommands = MakeShared<FUICommandList>();

		FItemDropTarget ItemDropTarget;

		// The collection row which waits for the tree to scroll it into view to start a rename
		UE::Editor::DataStorage::RowHandle PendingRenameRow = UE::Editor::DataStorage::InvalidRowHandle;

		// The row of the new collection which the user names, from ShowNewCollection, or no row
		UE::Editor::DataStorage::RowHandle NewCollectionRow = UE::Editor::DataStorage::InvalidRowHandle;

		// The collection created by the commit of a name, which the tree opens once it has its row
		TOptional<FCollectionRef> CreatedCollection;

		// The rows selected in the tree at the last change of its selection
		TSet<UE::Editor::DataStorage::RowHandle> LastSelectedTreeRows;

		// The rows of each part of the tree which match the search, before their parents are added
		TArray<TSharedPtr<UE::Editor::DataStorage::QueryStack::IRowNode>> SearchMatchRows;

		// The number of rows which match the search in each section
		int32 SectionMatchCounts[NumSections] = {};

		// True for a section with a row below the root, from UpdateSectionRows. Favorites and collections are counted by FavoriteRowsNode
		// and CollectionOrder
		bool bSectionHasRows[NumSections] = {};

		// Holds NavigationTree, which RebuildNavigationTree replaces
		TSharedPtr<SBox> NavigationTreeBox;

		// The scroll bar of the tree, which places the pinned headings
		TSharedPtr<SScrollBar> TreeScrollBar;

		// The headings pinned above and below the rows, by section index
		TSharedPtr<SVerticalBox> TopHeadingStack;
		TSharedPtr<SVerticalBox> BottomHeadingStack;
		TArray<int32> TopPinnedSections;
		TArray<int32> BottomPinnedSections;

		TSharedPtr<SSearchBox> SearchBox;
		FString SearchText;

		// The rows which the search expanded, which it collapses again once it is cleared
		TSet<UE::Editor::DataStorage::RowHandle> SearchExpandedRows;

		// The expansion of each heading which the view saved, as the tree last showed it
		TOptional<bool> SyncedSectionExpansion[NumSections];

		// The paths of the rows which OnNavigableRowsChanged expands once NavigationTree has its rows
		TArray<FString> PendingExpandedTreePaths;

		// The collection rows which OnNavigableRowsChanged expands once the tree made by RebuildNavigationTree has them
		TArray<UE::Editor::DataStorage::RowHandle> PendingExpandedCollectionRows;

		// The current folders of the view, and their paths, when SelectCurrentFoldersInTree last opened their parents in a tree with rows
		TArray<UE::Editor::DataStorage::RowHandle> ParentsExpandedFolders;
		TArray<FString> ParentsExpandedFolderPaths;

		// True while NavigationTree shows the root of the view as the All folder
		bool bShowsAllFolder = false;

		// The Dependencies setting of the view when the tree was made, which hides the read-only rows
		bool bShowsDependencies = true;

		// True while this widget sets the tree selection itself, so the selection change does not navigate again
		bool bSuppressTreeSelectionNavigation = false;

		// True while a selection in the tree changes the current folders
		bool bIsNavigatingFromTree = false;

		// True from a press of the left button in the tree until its release, or until the drag of that press enters the tree
		bool bCanStartTreeDrag = false;
	};
}

template <>
struct TWidgetTypeTraits<TedsContentBrowser::Private::SContentSourceNavigationTree>
{
	static constexpr bool SupportsInvalidation() { return true; }
};
