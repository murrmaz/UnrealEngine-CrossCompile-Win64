// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SContentSourceNavigationTree.h"

#include "QueryStack/ChangedRowsNode.h"

#include "Algo/AllOf.h"
#include "Algo/AnyOf.h"
#include "Algo/Compare.h"
#include "CollectionManagerModule.h"
#include "Columns/SlateDelegateColumns.h"
#include "ContentBrowserNewItem.h"
#include "ContentSourceCollectionMenus.h"
#include "ContentSourceCollections.h"
#include "ContentSourceFavorites.h"
#include "ContentSourceItemEdits.h"
#include "ContentSources/Columns/ContentSourcesColumns.h"
#include "DataStorage/Features.h"
#include "DragAndDrop/TedsDragDropOp.h"
#include "DragAndDrop/Widgets/WidgetDropHandler.h"
#include "Elements/Columns/TypedElementMiscColumns.h"
#include "Elements/Framework/TypedElementQueryBuilder.h"
#include "Elements/Framework/TypedElementQueryContext.h"
#include "Elements/Framework/TypedElementRowHandleArray.h"
#include "Elements/Framework/TypedElementSorter.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Elements/Interfaces/TypedElementDataStorageUiInterface.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "HierarchyViewerIntefaces.h"
#include "ICollectionContainer.h"
#include "Internationalization/LocKeyFuncs.h"
#include "ICollectionManager.h"
#include "ICollectionSource.h"
#include "InputCoreTypes.h"
#include "ISourceControlModule.h"
#include "ISourceControlProvider.h"
#include "NavigationTreeDrop.h"
#include "NavigationTreeRowWidget.h"
#include "QueryStack/HierarchyAncestorsNode.h"
#include "Styling/AppStyle.h"
#include "Styling/SegmentedControlStyle.h"
#include "TedsQueryNode.h"
#include "TedsRowArrayNode.h"
#include "TedsRowFilterNode.h"
#include "TedsRowMergeNode.h"
#include "TedsRowQueryResultsNode.h"
#include "TedsRowSortNode.h"
#include "TedsTableViewerColumn.h"
#include "TedsTableViewerUtils.h"
#include "TedsTableViewerWidgetColumns.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBar.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/SOverlay.h"
#include "Widgets/STedsHierarchyViewer.h"

#define LOCTEXT_NAMESPACE "ContentSourceNavigationTree"

namespace TedsContentBrowser::Private
{
	/**
	 * The parents of the rows of the navigation tree: the navigation hierarchy of the view, with a heading above the rows below the root,
	 * one for the read-only rows and one for the others, a heading above the favorites, and a heading above the collections, with each
	 * child collection below its parent
	 */
	class FSourcesTreeHierarchyData final : public UE::Editor::DataStorage::IHierarchyViewerDataInterface
	{
	public:
		FSourcesTreeHierarchyData(UE::Editor::DataStorage::RelationTypeHandle InRelation, UE::Editor::DataStorage::RowHandle InRoot,
			TConstArrayView<UE::Editor::DataStorage::RowHandle> InSectionRows, bool bInShowsAllFolder,
			TSharedRef<const TArray<UE::Editor::DataStorage::RowHandle>> InCollectionOrder,
			TSharedRef<const FMergedTreeLocations> InMergedLocations, TWeakPtr<const SNavigableContentView> InView)
			: Relation(InRelation)
			, RelationData(InRelation)
			, Root(InRoot)
			, SectionRows(InSectionRows)
			, bShowsAllFolder(bInShowsAllFolder)
			, CollectionOrder(MoveTemp(InCollectionOrder))
			, MergedLocations(MoveTemp(InMergedLocations))
			, View(MoveTemp(InView))
		{
		}

		virtual UE::Editor::DataStorage::RowHandle GetParent(const UE::Editor::DataStorage::ICoreProvider& Storage,
			UE::Editor::DataStorage::RowHandle Row) const override
		{
			using namespace UE::Editor::DataStorage;
			using ESourcesSection = SNavigableContentView::ESourcesSection;
			if (SectionRows.Contains(Row) || Storage.HasColumns<FSourcesTreeSectionColumn>(Row))
			{
				return InvalidRowHandle;
			}
			if (Storage.HasColumns<FContentSourceFavoriteColumn>(Row))
			{
				return SectionRows[static_cast<int32>(ESourcesSection::Favorites)];
			}
			if (const FSourcesTreeCollectionColumn* Collection = Storage.GetColumn<FSourcesTreeCollectionColumn>(Row))
			{
				return Storage.IsRowAvailable(Collection->ParentRow) ? Collection->ParentRow : SectionRows[static_cast<int32>(ESourcesSection::Collections)];
			}
			if (Row == Root)
			{
				return SectionRows[static_cast<int32>(ESourcesSection::Tree)];
			}
			RowHandle Parent = Storage.GetRelationObject(Relation, Row);
			// An extra item has no parent in the relation, so the view gives its location
			if (Parent == InvalidRowHandle)
			{
				if (const TSharedPtr<const SNavigableContentView> PinnedView = View.Pin())
				{
					Parent = PinnedView->GetParentRow(Row);
				}
			}
			if (const RowHandle* ShownLocation = MergedLocations->ShownLocations.Find(Parent))
			{
				Parent = *ShownLocation;
			}
			if (Parent != Root)
			{
				return Parent;
			}
			// The read-only rows are not in the All folder
			if (Storage.HasColumns<FReadOnlyNavigableRowTag>(Row))
			{
				return SectionRows[static_cast<int32>(ESourcesSection::ReadOnlyTree)];
			}
			return bShowsAllFolder ? Root : SectionRows[static_cast<int32>(ESourcesSection::Tree)];
		}

		// A heading has no rows of the hierarchy below it, so Shift+click on its arrow expands only the heading. A collection has its
		// child collections below it
		virtual void WalkDepthFirst(const UE::Editor::DataStorage::ICoreProvider& Storage, UE::Editor::DataStorage::RowHandle Row,
			UE::Editor::DataStorage::ICoreProvider::FHierarchyIterationCallback VisitFn,
			UE::Editor::DataStorage::ICoreProvider::ETraversalOrder TraversalOrder) const override
		{
			if (Storage.HasColumns<FSourcesTreeCollectionColumn>(Row))
			{
				TMap<UE::Editor::DataStorage::RowHandle, TArray<UE::Editor::DataStorage::RowHandle>> ChildRows;
				for (const UE::Editor::DataStorage::RowHandle CollectionRow : *CollectionOrder)
				{
					if (const FSourcesTreeCollectionColumn* Collection = Storage.GetColumn<FSourcesTreeCollectionColumn>(CollectionRow))
					{
						ChildRows.FindOrAdd(Collection->ParentRow).Add(CollectionRow);
					}
				}
				WalkCollectionsDepthFirst(Storage, ChildRows, UE::Editor::DataStorage::InvalidRowHandle, Row, VisitFn, TraversalOrder);
			}
			else if (!Storage.HasColumns<FSourcesTreeSectionColumn>(Row) && !Storage.HasColumns<FContentSourceFavoriteColumn>(Row))
			{
				const TSharedPtr<const SNavigableContentView> PinnedView = View.Pin();
				if (PinnedView && PinnedView->GetHierarchy().IsSet() && PinnedView->GetHierarchy()->FindExtraItems)
				{
					TSet<UE::Editor::DataStorage::RowHandle> Visited;
					WalkLocationsDepthFirst(Storage, *PinnedView, Visited, GetParent(Storage, Row), Row, VisitFn, TraversalOrder);
				}
				else
				{
					RelationData.WalkDepthFirst(Storage, Row, VisitFn, TraversalOrder);
				}
			}
		}

	private:
		// Walks the children of NavigationHierarchy and the extra items of the view, which the relation does not hold
		void WalkLocationsDepthFirst(const UE::Editor::DataStorage::ICoreProvider& Storage, const SNavigableContentView& PinnedView,
			TSet<UE::Editor::DataStorage::RowHandle>& Visited, UE::Editor::DataStorage::RowHandle Parent, UE::Editor::DataStorage::RowHandle Row,
			const UE::Editor::DataStorage::ICoreProvider::FHierarchyIterationCallback& VisitFn,
			UE::Editor::DataStorage::ICoreProvider::ETraversalOrder TraversalOrder) const
		{
			bool bIsAlreadyVisited = false;
			Visited.Add(Row, &bIsAlreadyVisited);
			if (bIsAlreadyVisited)
			{
				return;
			}
			const bool bIsPreOrder = TraversalOrder == UE::Editor::DataStorage::ICoreProvider::ETraversalOrder::PreOrder;
			if (bIsPreOrder)
			{
				VisitFn(Storage, Parent, Row);
			}
			// A merged location shows below the location of its path which the tree shows, with its children
			TArray<UE::Editor::DataStorage::RowHandle> Children = PinnedView.GetChildRows(Row);
			for (TMultiMap<UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle>::TConstKeyIterator It = MergedLocations->ByShownLocation.CreateConstKeyIterator(Row); It; ++It)
			{
				Children.Append(PinnedView.GetChildRows(It.Value()));
			}
			for (const UE::Editor::DataStorage::RowHandle Child : Children)
			{
				if (!MergedLocations->ShownLocations.Contains(Child))
				{
					WalkLocationsDepthFirst(Storage, PinnedView, Visited, Row, Child, VisitFn, TraversalOrder);
				}
			}
			if (!bIsPreOrder)
			{
				VisitFn(Storage, Parent, Row);
			}
		}

		void WalkCollectionsDepthFirst(const UE::Editor::DataStorage::ICoreProvider& Storage,
			const TMap<UE::Editor::DataStorage::RowHandle, TArray<UE::Editor::DataStorage::RowHandle>>& ChildRows, UE::Editor::DataStorage::RowHandle Parent,
			UE::Editor::DataStorage::RowHandle Row, const UE::Editor::DataStorage::ICoreProvider::FHierarchyIterationCallback& VisitFn,
			UE::Editor::DataStorage::ICoreProvider::ETraversalOrder TraversalOrder) const
		{
			const bool bIsPreOrder = TraversalOrder == UE::Editor::DataStorage::ICoreProvider::ETraversalOrder::PreOrder;
			if (bIsPreOrder)
			{
				VisitFn(Storage, Parent, Row);
			}
			if (const TArray<UE::Editor::DataStorage::RowHandle>* Children = ChildRows.Find(Row))
			{
				for (const UE::Editor::DataStorage::RowHandle Child : *Children)
				{
					WalkCollectionsDepthFirst(Storage, ChildRows, Row, Child, VisitFn, TraversalOrder);
				}
			}
			if (!bIsPreOrder)
			{
				VisitFn(Storage, Parent, Row);
			}
		}

	private:
		UE::Editor::DataStorage::RelationTypeHandle Relation;
		UE::Editor::DataStorage::FRelationTypeHierarchyViewerData RelationData;
		UE::Editor::DataStorage::RowHandle Root;
		TArray<UE::Editor::DataStorage::RowHandle> SectionRows;
		bool bShowsAllFolder = false;
		TSharedRef<const TArray<UE::Editor::DataStorage::RowHandle>> CollectionOrder;
		// The locations which the tree shows in place of other locations of their path, from SContentSourceNavigationTree::MergedLocations
		TSharedRef<const FMergedTreeLocations> MergedLocations;
		// The view which gives the parent and the children of each extra item
		TWeakPtr<const SNavigableContentView> View;
	};

	// Sorts the headings in the order of their sections and the collections in their order
	class FSourcesTreeOrderSorter final : public UE::Editor::DataStorage::FColumnSorterInterface
	{
	public:
		virtual ESortType GetSortType() const override { return ESortType::ComparativeSort; }
		virtual FText GetShortName() const override { return FText::GetEmpty(); }
		virtual FName GetIdentifier() const override { return TEXT("TedsContentBrowser.SourcesTreeOrder"); }

		virtual int32 Compare(const UE::Editor::DataStorage::ICoreProvider& InStorage, UE::Editor::DataStorage::RowHandle Left,
			UE::Editor::DataStorage::RowHandle Right) const override
		{
			const int32 LeftOrder = GetOrder(InStorage, Left);
			const int32 RightOrder = GetOrder(InStorage, Right);
			return LeftOrder == RightOrder ? 0 : (LeftOrder < RightOrder ? -1 : 1);
		}

		virtual int32 CachedCompare(const UE::Editor::DataStorage::ICoreProvider& InStorage, UE::Editor::DataStorage::RowHandle Left,
			UE::Editor::DataStorage::FScratchEntry, UE::Editor::DataStorage::RowHandle Right, UE::Editor::DataStorage::FScratchEntry) const override
		{
			return Compare(InStorage, Left, Right);
		}

		virtual UE::Editor::DataStorage::FPrefixInfo CalculatePrefix(const UE::Editor::DataStorage::ICoreProvider&,
			UE::Editor::DataStorage::RowHandle, uint32) const override
		{
			return {};
		}

		virtual UE::Editor::DataStorage::FPrefixInfo CachedCalculatePrefix(const UE::Editor::DataStorage::ICoreProvider&,
			UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::FScratchEntry, uint32) const override
		{
			return {};
		}

		virtual const UScriptStruct* GetScratchType() const override { return nullptr; }

		virtual void CacheRows(const UE::Editor::DataStorage::ICoreProvider&, TConstArrayView<UE::Editor::DataStorage::RowHandle>,
			FStructArrayView) const override
		{
		}

	private:
		static int32 GetOrder(const UE::Editor::DataStorage::ICoreProvider& InStorage, UE::Editor::DataStorage::RowHandle Row)
		{
			if (const FSourcesTreeSectionColumn* Section = InStorage.GetColumn<FSourcesTreeSectionColumn>(Row))
			{
				return Section->Order;
			}
			const FSourcesTreeCollectionColumn* Collection = InStorage.GetColumn<FSourcesTreeCollectionColumn>(Row);
			return Collection ? Collection->Order : MAX_int32;
		}
	};

	// The paths of the expanded folders of the navigation tree of the last closed view of each settings name. The next view with the
	// same name expands them, so the tree stays the same after a switch to another content source and back. It holds paths, not rows,
	// because a compile can replace the rows while no view exists
	static TMap<FName, TArray<FString>> ExpandedTreePathsBySettingsName;

	// The icon of each section, by section index
	static const FName SectionIconNames[] = { FName("Icons.Star"), FName("Icons.Package"), FName("Icons.Link"), FName("ContentBrowser.Collections") };

	void SContentSourceNavigationTree::Construct(const FArguments& InArgs, const TSharedRef<SNavigableContentView>& InView)
	{
		using namespace UE::Editor::DataStorage;

		View = InView;
		Storage = &InView->GetStorage();
		CollectionCommands->MapAction(FGenericCommands::Get().Rename, FUIAction(
			FExecuteAction::CreateSPLambda(this, [this]() { RequestCollectionRename(FindRenamableCollectionRow()); }),
			FCanExecuteAction::CreateSPLambda(this, [this]() { return Storage->IsRowAvailable(FindRenamableCollectionRow()); })));
		ItemCommands = MakeItemEditCommands(InView,
			[WeakThis = TWeakPtr<SContentSourceNavigationTree>(SharedThis(this))]()
			{
				const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin();
				return PinnedThis ? PinnedThis->GetSelectedItemRows() : TArray<RowHandle>();
			},
			MakeBeginItemRename());
		const bool bHasKeptExpansion = !InView->GetSettingsName().IsNone()
			&& ExpandedTreePathsBySettingsName.RemoveAndCopyValue(InView->GetSettingsName(), PendingExpandedTreePaths);
		// The first view of the editor session shows the folders below the All folder, so the tree does not start as one closed row
		if (!bHasKeptExpansion && InView->ShowsAllFolder())
		{
			PendingExpandedTreePaths.Add(InView->GetItemPath(InView->GetRootLocation()));
		}
		InView->OnSaveSessionState.AddSP(this, &SContentSourceNavigationTree::SaveExpandedTreePaths);
		InView->OnCurrentFoldersChanged.AddSP(this, &SContentSourceNavigationTree::SelectCurrentFoldersInTree);
		InView->OnShowSettingChanged.AddSP(this, &SContentSourceNavigationTree::OnShowSettingChanged);
		InView->OnRootChanged.AddSP(this, &SContentSourceNavigationTree::RebuildNavigationTree);
		InView->OnExtraItemLocationsChanged.AddSP(this, &SContentSourceNavigationTree::UpdateExtraLocationRows);
		// A row which moves below or out of a navigable extra item names itself in OnItemsChanged, as IContentSource asks. Other changes,
		// such as the save of an item, leave the rows below the navigable extra items as they are
		InView->OnItemsChanged.AddSPLambda(this, [this](TConstArrayView<UE::Editor::DataStorage::RowHandle> ChangedItems)
		{
			EndItemRenameOfRemovedRow();
			const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
			const bool bMovesExtraLocationRows = ChangedItems.IsEmpty() || (PinnedView && PinnedView->GetHierarchy().IsSet()
				&& ChangedItems.ContainsByPredicate([this, &PinnedView](UE::Editor::DataStorage::RowHandle Row)
				{
					// An extra item which becomes navigable keeps its location, so the view broadcasts no OnExtraItemLocationsChanged
					const bool bIsExtraLocationRow = ExtraLocationParents.Contains(Row) || MergedLocations->ShownLocations.Contains(Row);
					const bool bChangesNavigability = PinnedView->GetExtraItemLocations().Contains(Row) && PinnedView->IsNavigableRow(Row) != bIsExtraLocationRow;
					// A location which gets or loses the name of an extra location of its parent changes the merged locations, as a removed
					// location which the tree shows in place of a merged location
					return bIsExtraLocationRow || bChangesNavigability || MergedLocations->ByShownLocation.Contains(Row)
						|| (PinnedView->IsNavigableRow(Row) && !PinnedView->GetExtraItemLocations().IsEmpty());
				}));
			if (bMovesExtraLocationRows)
			{
				UpdateExtraLocationRows();
			}
			// A location renamed in place keeps its row and its table, so the query of the tree gives the same rows, and the search tests
			// the new name only in a new query stack
			const bool bCanRenameLocation = !SearchText.IsEmpty() && PinnedView && PinnedView->GetHierarchy().IsSet() && NavigationTree
				&& (ChangedItems.IsEmpty() || ChangedItems.ContainsByPredicate([&PinnedView](UE::Editor::DataStorage::RowHandle Row)
				{
					return PinnedView->IsNavigableRow(Row);
				}));
			if (bCanRenameLocation)
			{
				NavigationTreeRows = MakeNavigationTreeQueryStack(*PinnedView);
				NavigationTree->SetQueryStack(NavigationTreeRows);
			}
		});
		InView->OnFavoritesChanged.AddSP(this, &SContentSourceNavigationTree::UpdateFavoriteRows);
		InView->OnActiveCollectionChanged.AddSP(this, &SContentSourceNavigationTree::SelectCurrentFoldersInTree);
		InView->OnSearchSavedAsCollection.AddSP(this, &SContentSourceNavigationTree::ShowNewCollection);

		// A heading row for each section, which only this tree shows
		const TableHandle SectionTable = Storage->FindTable(UNavigationTreeRowWidgetFactory::SectionTableName);
		for (int32 SectionIndex = 0; SectionIndex < UE_ARRAY_COUNT(SectionRows); ++SectionIndex)
		{
			const ESourcesSection Section = static_cast<ESourcesSection>(SectionIndex);
			SectionRows[SectionIndex] = SectionTable != InvalidTableHandle ? Storage->AddRow(SectionTable) : InvalidRowHandle;
			if (SectionRows[SectionIndex] != InvalidRowHandle)
			{
				const TWeakPtr<SContentSourceNavigationTree> WeakThis = SharedThis(this);
				// Only the Collections heading has an add button, as the collections header of SContentBrowser
				TSharedPtr<const TFunction<TSharedRef<SWidget>()>> MakeAddMenu;
				FText AddButtonToolTip;
				if (Section == ESourcesSection::Collections)
				{
					MakeAddMenu = MakeShared<const TFunction<TSharedRef<SWidget>()>>([WeakThis]()
					{
						const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin();
						return PinnedThis ? PinnedThis->MakeAddCollectionMenu() : SNullWidget::NullWidget;
					});
					AddButtonToolTip = LOCTEXT("AddCollectionButtonTooltip", "Add a collection.");
				}
				Storage->ChangeColumns(SectionRows[SectionIndex]).AddData(FSourcesTreeSectionColumn{
					.GetTitle = MakeShared<const TFunction<FText()>>([WeakThis, Section]()
					{
						const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin();
						return PinnedThis ? PinnedThis->GetSectionTitle(Section) : FText::GetEmpty();
					}),
					.LeadingIconName = SectionIconNames[SectionIndex],
					.IconName = Section == ESourcesSection::ReadOnlyTree ? FName("Icons.Lock") : NAME_None,
					.Order = SectionIndex,
					.MakeAddMenu = MoveTemp(MakeAddMenu),
					.AddButtonToolTip = MoveTemp(AddButtonToolTip) }).Commit();
			}
		}
		SectionRowsNode = MakeShared<QueryStack::FRowArrayNode>();
		FavoriteRowsNode = MakeShared<QueryStack::FRowArrayNode>();
		CollectionRowsNode = MakeShared<QueryStack::FRowArrayNode>();
		ExtraLocationRowsNode = MakeShared<QueryStack::FRowArrayNode>();
		UpdateFavoriteRows();
		UpdateExtraLocationRows();
		ICollectionManager& CollectionManager = FCollectionManagerModule::GetModule().Get();
		CollectionManager.OnCollectionContainerCreated().AddSP(this, &SContentSourceNavigationTree::OnCollectionContainersChanged);
		CollectionManager.OnCollectionContainerDestroyed().AddSP(this, &SContentSourceNavigationTree::OnCollectionContainersChanged);
		BindCollectionContainerEvents();
		ISourceControlModule& SourceControl = ISourceControlModule::Get();
		SourceControlProviderChangedHandle = SourceControl.RegisterProviderChanged(FSourceControlProviderChanged::FDelegate::CreateSP(this, &SContentSourceNavigationTree::OnSourceControlProviderChanged));
		BindSourceControlStateChanged(SourceControl.GetProvider());
		Collections::QueueContainerStatusUpdate();
		UpdateCollectionRows();
		UpdateSectionRows();

		SAssignNew(TreeScrollBar, SScrollBar);
		SAssignNew(NavigationTreeBox, SBox)
		[
			MakeNavigationTree()
		];
		// The Favorites, Dependencies and Collections settings of the Show in Sources Panel section of the Settings menu, in the look of
		// SSegmentedControl, whose multiple selection needs Shift or Ctrl
		const FSegmentedControlStyle& ToggleStyle = FAppStyle::Get().GetWidgetStyle<FSegmentedControlStyle>("SegmentedControl");
		const TSharedRef<SHorizontalBox> SectionToggles = SNew(SHorizontalBox);
		auto AddSettingToggle = [this, &SectionToggles](const FCheckBoxStyle* Style, FName IconName, TFunction<FText()> GetName,
			bool (SNavigableContentView::*IsShown)() const, void (SNavigableContentView::*SetShown)(bool))
		{
			// On the panel background, with a gap between the buttons
			SectionToggles->AddSlot()
			.AutoWidth()
			.Padding(SectionToggles->NumSlots() > 0 ? FMargin(2.f, 0.f, 0.f, 0.f) : FMargin(0.f))
			[
				SNew(SCheckBox)
				.Style(Style)
				.Padding(FMargin(4.f, 2.f))
				.ToolTipText_Lambda([GetName]()
				{
					return FText::Format(LOCTEXT("SectionToggleToolTip", "Show or hide {0}"), GetName());
				})
				.IsChecked_Lambda([this, IsShown]()
				{
					const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
					return PinnedView && (PinnedView.Get()->*IsShown)() ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
				})
				.OnCheckStateChanged_Lambda([this, SetShown](ECheckBoxState State)
				{
					if (const TSharedPtr<SNavigableContentView> PinnedView = View.Pin())
					{
						(PinnedView.Get()->*SetShown)(State == ECheckBoxState::Checked);
					}
				})
				[
					SNew(SImage)
					.Image(FAppStyle::GetBrush(IconName))
					.ColorAndOpacity(FSlateColor::UseForeground())
				]
			];
		};
		AddSettingToggle(&ToggleStyle.FirstControlStyle, SectionIconNames[static_cast<int32>(ESourcesSection::Favorites)],
			[this]() { return GetSectionTitle(ESourcesSection::Favorites); }, &SNavigableContentView::ShowsFavorites, &SNavigableContentView::SetShowsFavorites);
		AddSettingToggle(&ToggleStyle.ControlStyle, SectionIconNames[static_cast<int32>(ESourcesSection::ReadOnlyTree)],
			[this]() { return GetSectionTitle(ESourcesSection::ReadOnlyTree); }, &SNavigableContentView::ShowsDependencies, &SNavigableContentView::SetShowsDependencies);
		AddSettingToggle(&ToggleStyle.LastControlStyle, SectionIconNames[static_cast<int32>(ESourcesSection::Collections)],
			[this]() { return GetSectionTitle(ESourcesSection::Collections); }, &SNavigableContentView::ShowsCollections, &SNavigableContentView::SetShowsCollections);
		// The section toggles and the search of the tree, then the tree with its pinned headings
		ChildSlot
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			.AutoHeight()
			.Padding(2.f, 2.f, 2.f, 4.f)
			[
				// Clips the toggles when the panel is narrower than the row
				SNew(SHorizontalBox)
				.Clipping(EWidgetClipping::ClipToBounds)
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				[
					SAssignNew(SearchBox, SSearchBox)
					.HintText(LOCTEXT("SearchHint", "Search Sources"))
					.OnTextChanged_Lambda([this](const FText& Text)
					{
						SetSearchText(Text.ToString());
					})
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(4.f, 0.f, 0.f, 0.f)
				[
					SectionToggles
				]
			]
			+ SVerticalBox::Slot()
			.FillHeight(1.f)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				[
					SNew(SOverlay)
					+ SOverlay::Slot()
					[
						NavigationTreeBox.ToSharedRef()
					]
					+ SOverlay::Slot()
					.VAlign(VAlign_Top)
					[
						SAssignNew(TopHeadingStack, SVerticalBox)
					]
					+ SOverlay::Slot()
					.VAlign(VAlign_Bottom)
					[
						SAssignNew(BottomHeadingStack, SVerticalBox)
					]
				]
				+ SHorizontalBox::Slot()
				.AutoWidth()
				[
					TreeScrollBar.ToSharedRef()
				]
			]
		];
	}

	SContentSourceNavigationTree::~SContentSourceNavigationTree()
	{
		// The collection manager can shut down before a Content Browser tab
		if (FCollectionManagerModule::IsModuleAvailable())
		{
			ICollectionManager& CollectionManager = FCollectionManagerModule::GetModule().Get();
			CollectionManager.OnCollectionContainerCreated().RemoveAll(this);
			CollectionManager.OnCollectionContainerDestroyed().RemoveAll(this);
		}
		UnbindCollectionContainerEvents();
		// The revision control module can shut down before a Content Browser tab, as SCollectionView tests
		if (ISourceControlModule* SourceControl = ISourceControlModule::GetPtr())
		{
			SourceControl->GetProvider().UnregisterSourceControlStateChanged_Handle(SourceControlStateChangedHandle);
			SourceControl->UnregisterProviderChanged(SourceControlProviderChangedHandle);
		}
		if (Storage)
		{
			for (const UE::Editor::DataStorage::RowHandle SectionRow : SectionRows)
			{
				if (Storage->IsRowAvailable(SectionRow))
				{
					Storage->RemoveRow(SectionRow);
				}
			}
			for (const UE::Editor::DataStorage::RowHandle CollectionRow : *CollectionOrder)
			{
				if (Storage->IsRowAvailable(CollectionRow))
				{
					Storage->RemoveRow(CollectionRow);
				}
			}
		}
	}

	void SContentSourceNavigationTree::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
	{
		SCompoundWidget::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);
		// A row of NavigationTree takes the release which ends a press with no drag, also outside the tree, so the tree sees the release only
		// in the pressed buttons
		if (bCanStartTreeDrag && !FSlateApplication::Get().GetPressedMouseButtons().Contains(EKeys::LeftMouseButton))
		{
			bCanStartTreeDrag = false;
		}
		UpdatePinnedHeadings();
		if (bCollectionRowsUpdateQueued)
		{
			UpdateCollectionRows();
		}
		OpenCreatedCollection();
		if (bCollectionStatusUpdateQueued)
		{
			UpdateCollectionStatuses();
		}
		// The view saves the expansion of each heading. A heading expanded in the tree saves it, and a change of the view expands the heading
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView || !NavigationTree || !NavigationTreeRows || !SearchText.IsEmpty())
		{
			return;
		}
		// A heading with no row below it yet, as before the rows of the tree come, cannot stay expanded in the tree, which is no
		// collapse by the user
		const bool bHasTreeRows = NavigationTreeRows->GetRows().Num() > SectionRowsNode->GetRows().Num() + FavoriteRowsNode->GetRows().Num() + CollectionOrder->Num();
		for (int32 SectionIndex = 0; SectionIndex < UE_ARRAY_COUNT(SectionRows); ++SectionIndex)
		{
			const ESourcesSection Section = static_cast<ESourcesSection>(SectionIndex);
			bool bHasSectionRows = bHasTreeRows && bSectionHasRows[SectionIndex];
			if (Section == ESourcesSection::Favorites)
			{
				bHasSectionRows = !FavoriteRowsNode->GetRows().IsEmpty();
			}
			else if (Section == ESourcesSection::Collections)
			{
				bHasSectionRows = !CollectionOrder->IsEmpty();
			}
			if (!bHasSectionRows || !NavigationTreeRows->GetRows().Contains(SectionRows[SectionIndex]))
			{
				continue;
			}
			const bool bTreeExpanded = NavigationTree->IsRowExpanded(SectionRows[SectionIndex]);
			const bool bViewExpanded = PinnedView->IsSourcesSectionExpanded(Section);
			if (SyncedSectionExpansion[SectionIndex].IsSet() && bTreeExpanded != SyncedSectionExpansion[SectionIndex].GetValue())
			{
				PinnedView->SetSourcesSectionExpanded(Section, bTreeExpanded);
				SyncedSectionExpansion[SectionIndex] = bTreeExpanded;
			}
			else if (!SyncedSectionExpansion[SectionIndex].IsSet() || bViewExpanded != bTreeExpanded)
			{
				NavigationTree->SetRowExpansion(SectionRows[SectionIndex], bViewExpanded);
				SyncedSectionExpansion[SectionIndex] = bViewExpanded;
			}
		}
	}

	TOptional<SContentSourceNavigationTree::ESourcesSection> SContentSourceNavigationTree::GetSection(UE::Editor::DataStorage::RowHandle Row) const
	{
		if (!HierarchyData || !Storage)
		{
			return {};
		}
		constexpr int32 MaxPathDepth = 1024;
		for (int32 Depth = 0; Storage->IsRowAvailable(Row) && Depth < MaxPathDepth; ++Depth)
		{
			const int32 SectionIndex = MakeArrayView(SectionRows).IndexOfByKey(Row);
			if (SectionIndex != INDEX_NONE)
			{
				return static_cast<ESourcesSection>(SectionIndex);
			}
			Row = HierarchyData->GetParent(*Storage, Row);
		}
		return {};
	}

	FText SContentSourceNavigationTree::GetSectionTitle(ESourcesSection Section) const
	{
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		const UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams* Hierarchy = PinnedView ? PinnedView->GetHierarchy().GetPtrOrNull() : nullptr;
		FText Title;
		switch (Section)
		{
		case ESourcesSection::Favorites:
			Title = LOCTEXT("FavoritesSection", "Favorites");
			break;
		case ESourcesSection::Tree:
			Title = Hierarchy && !Hierarchy->TreeTitle.IsEmpty() ? Hierarchy->TreeTitle : LOCTEXT("TreeSection", "Folders");
			break;
		case ESourcesSection::ReadOnlyTree:
			Title = PinnedView ? PinnedView->GetDependenciesDisplayName() : FText::GetEmpty();
			break;
		case ESourcesSection::Collections:
			Title = LOCTEXT("CollectionsSection", "Collections");
			break;
		}
		const int32 SectionIndex = static_cast<int32>(Section);
		if (SearchText.IsEmpty() || SectionIndex < 0 || SectionIndex >= static_cast<int32>(UE_ARRAY_COUNT(SectionMatchCounts)))
		{
			return Title;
		}
		return FText::Format(LOCTEXT("SectionWithMatches", "{0} ({1})"), Title, FText::AsNumber(SectionMatchCounts[SectionIndex]));
	}

	bool SContentSourceNavigationTree::HasTreeRows() const
	{
		return NavigationTreeRows.IsValid() && !NavigationTreeRows->GetRows().IsEmpty();
	}

	bool SContentSourceNavigationTree::IsSourcesRow(UE::Editor::DataStorage::RowHandle Row) const
	{
		return MakeArrayView(SectionRows).Contains(Row) || Storage->HasColumns<FContentSourceFavoriteColumn>(Row)
			|| Storage->HasColumns<FSourcesTreeCollectionColumn>(Row);
	}

	UE::Editor::DataStorage::RowHandle SContentSourceNavigationTree::GetTargetRow(UE::Editor::DataStorage::RowHandle Row) const
	{
		if (Storage->HasColumns<FContentSourceFavoriteColumn>(Row))
		{
			const FTypedElementRowReferenceColumn* Reference = Storage->GetColumn<FTypedElementRowReferenceColumn>(Row);
			return Reference ? Reference->Row : UE::Editor::DataStorage::InvalidRowHandle;
		}
		return Row;
	}

	void SContentSourceNavigationTree::UpdateFavoriteRows()
	{
		// The view points a favorite at another item after OnItemsChanged, on its next update
		EndItemRenameOfRemovedRow();
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		const bool bShowsFavorites = PinnedView && PinnedView->ShowsFavorites();
		const TArray<UE::Editor::DataStorage::RowHandle> NewRows = bShowsFavorites ? PinnedView->GetFavoriteEntryRows() : TArray<UE::Editor::DataStorage::RowHandle>();
		// The favorites keep the order of the user, which FRowHandleArray::IsSame does not compare
		UE::Editor::DataStorage::FRowHandleArray& Rows = FavoriteRowsNode->GetMutableRows();
		if (!Algo::Compare(TConstArrayView<UE::Editor::DataStorage::RowHandle>(Rows.GetRows()), NewRows))
		{
			Rows.Reset();
			for (const UE::Editor::DataStorage::RowHandle Row : NewRows)
			{
				Rows.Add(Row);
			}
			FavoriteRowsNode->MarkDirty();
		}
	}

	void SContentSourceNavigationTree::UpdateExtraLocationRows()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		TMap<RowHandle, RowHandle> NewParents;
		TMap<RowHandle, RowHandle> NewShownLocations;
		if (PinnedView && PinnedView->GetHierarchy().IsSet())
		{
			const RelationTypeHandle Relation = PinnedView->GetHierarchy()->NavigationHierarchy;
			const RowHandle RootLocation = PinnedView->GetRootLocation();
			const TMap<RowHandle, RowHandle>& ExtraItemLocations = PinnedView->GetExtraItemLocations();
			TMultiMap<RowHandle, RowHandle> ExtraLocationsByLocation;
			for (const TPair<RowHandle, RowHandle>& ItemLocation : ExtraItemLocations)
			{
				if (PinnedView->IsNavigableRow(ItemLocation.Key))
				{
					ExtraLocationsByLocation.Add(ItemLocation.Value, ItemLocation.Key);
				}
			}
			// Two locations of one name in one shown location lead to the same path, which is one location for the user, so the tree shows
			// one of them, with the children of all, as the view lists the items of all. A child of the hierarchy of the shown location goes
			// first, as in GetChildLocations, so each merged location is an extra location or a row below one. A name compares with its
			// case, as two names of another case are two paths in a content source with case-sensitive names. A read-only row below the
			// root shows in the read-only section, so it merges only with the read-only rows
			TMap<TPair<RowHandle, bool>, TMap<FString, RowHandle, FDefaultSetAllocator, FLocKeyMapFuncs<RowHandle>>> ShownLocationsByName;
			TSet<RowHandle> NamedLocations;
			auto FindShownLocation = [this, &PinnedView, Relation, RootLocation, &ShownLocationsByName, &NamedLocations](RowHandle Location, RowHandle Child)
			{
				auto MakeNameKey = [this, Location, RootLocation](RowHandle Row)
				{
					return TPair<RowHandle, bool>(Location, Location == RootLocation && Storage->HasColumns<FReadOnlyNavigableRowTag>(Row));
				};
				bool bIsNamed = false;
				NamedLocations.Add(Location, &bIsNamed);
				if (!bIsNamed)
				{
					Storage->ForEachRelationSubject(Relation, Location, [&PinnedView, &ShownLocationsByName, &MakeNameKey](RowHandle HierarchyChild)
					{
						if (PinnedView->IsListedLocation(HierarchyChild))
						{
							ShownLocationsByName.FindOrAdd(MakeNameKey(HierarchyChild)).FindOrAdd(PinnedView->GetItemName(HierarchyChild), HierarchyChild);
						}
					});
				}
				return ShownLocationsByName.FindOrAdd(MakeNameKey(Child)).FindOrAdd(PinnedView->GetItemName(Child), Child);
			};
			// The walk starts at the extra locations of the locations which the query of the descendants of the root finds
			auto IsBelowExtraLocation = [this, &ExtraItemLocations, Relation](RowHandle Row)
			{
				constexpr int32 MaxPathDepth = 1024;
				for (int32 Depth = 0; Row != InvalidRowHandle && Depth < MaxPathDepth; ++Depth)
				{
					if (ExtraItemLocations.Contains(Row))
					{
						return true;
					}
					Row = Storage->GetRelationObject(Relation, Row);
				}
				return false;
			};
			// Each row with the location which the tree shows as its parent. A navigable extra item can have navigable children in
			// NavigationHierarchy, which no descendant of the root holds. A hidden location keeps its children here, as the query of the
			// descendants of the root keeps the children of a hidden child
			TArray<TPair<RowHandle, RowHandle>> PendingRows;
			for (const TPair<RowHandle, RowHandle>& ExtraLocation : ExtraLocationsByLocation)
			{
				if (!IsBelowExtraLocation(ExtraLocation.Key))
				{
					PendingRows.Emplace(ExtraLocation.Value, ExtraLocation.Key);
				}
			}
			TSet<RowHandle> VisitedRows;
			while (!PendingRows.IsEmpty())
			{
				const TPair<RowHandle, RowHandle> RowParent = PendingRows.Pop(EAllowShrinking::No);
				const RowHandle Row = RowParent.Key;
				const RowHandle Parent = RowParent.Value;
				// A corrupt hierarchy can hold a cycle, which the walk visits once
				bool bIsVisited = false;
				VisitedRows.Add(Row, &bIsVisited);
				if (bIsVisited)
				{
					continue;
				}
				const bool bCanMerge = PinnedView->IsListedLocation(Row) && Storage->GetRelationObject(Relation, Row) != Parent;
				const RowHandle ShownLocation = bCanMerge ? FindShownLocation(Parent, Row) : Row;
				if (ShownLocation == Row)
				{
					NewParents.Add(Row, Parent);
				}
				else
				{
					NewShownLocations.Add(Row, ShownLocation);
				}
				// The children of a merged location show below the location which the tree shows in its place
				Storage->ForEachRelationSubject(Relation, Row, [&PinnedView, &PendingRows, ShownLocation](RowHandle Child)
				{
					if (PinnedView->IsNavigableRow(Child))
					{
						PendingRows.Emplace(Child, ShownLocation);
					}
				});
				for (TMultiMap<RowHandle, RowHandle>::TConstKeyIterator It = ExtraLocationsByLocation.CreateConstKeyIterator(Row); It; ++It)
				{
					PendingRows.Emplace(It.Value(), ShownLocation);
				}
			}
		}
		const bool bChangesMergedLocations = !NewShownLocations.OrderIndependentCompareEqual(MergedLocations->ShownLocations);
		MergedLocations->ByShownLocation.Reset();
		for (const TPair<RowHandle, RowHandle>& ShownLocation : NewShownLocations)
		{
			MergedLocations->ByShownLocation.Add(ShownLocation.Value, ShownLocation.Key);
		}
		MergedLocations->ShownLocations = MoveTemp(NewShownLocations);
		// A row which moves to another parent or to another section keeps its row, so the parents and the read-only rows are compared too
		TSet<RowHandle> NewReadOnlyRows;
		for (const TPair<RowHandle, RowHandle>& RowParent : NewParents)
		{
			if (Storage->HasColumns<FReadOnlyNavigableRowTag>(RowParent.Key))
			{
				NewReadOnlyRows.Add(RowParent.Key);
			}
		}
		if (!NewParents.OrderIndependentCompareEqual(ExtraLocationParents) || !NewReadOnlyRows.Includes(ReadOnlyExtraLocations)
			|| NewReadOnlyRows.Num() != ReadOnlyExtraLocations.Num() || bChangesMergedLocations)
		{
			// The tree reads the parent of a row again only in a new query stack, and the children of a merged location get a new parent
			bool bMovesKeptRow = bChangesMergedLocations;
			for (TMap<RowHandle, RowHandle>::TConstIterator It = NewParents.CreateConstIterator(); It && !bMovesKeptRow; ++It)
			{
				const RowHandle* OldParent = ExtraLocationParents.Find(It.Key());
				bMovesKeptRow = OldParent && (*OldParent != It.Value() || NewReadOnlyRows.Contains(It.Key()) != ReadOnlyExtraLocations.Contains(It.Key()));
			}
			// A row which leaves the extra locations for NavigationHierarchy stays shown, below another parent
			const RelationTypeHandle Relation = PinnedView && PinnedView->GetHierarchy().IsSet() ? PinnedView->GetHierarchy()->NavigationHierarchy : InvalidRelationTypeHandle;
			for (TMap<RowHandle, RowHandle>::TConstIterator It = ExtraLocationParents.CreateConstIterator(); It && !bMovesKeptRow && Relation != InvalidRelationTypeHandle; ++It)
			{
				bMovesKeptRow = !NewParents.Contains(It.Key()) && Storage->IsRowAvailable(It.Key())
					&& Storage->GetRelationObject(Relation, It.Key()) != InvalidRowHandle;
			}
			// A row which leaves NavigationHierarchy for the extra locations stays shown too, below another parent. The tree shows it
			// already, which a new row is not
			if (!bMovesKeptRow && NavigationTreeRows)
			{
				TSet<RowHandle> AddedRows;
				for (const TPair<RowHandle, RowHandle>& RowParent : NewParents)
				{
					if (!ExtraLocationParents.Contains(RowParent.Key))
					{
						AddedRows.Add(RowParent.Key);
					}
				}
				if (!AddedRows.IsEmpty())
				{
					bMovesKeptRow = Algo::AnyOf(NavigationTreeRows->GetRows(), [&AddedRows](RowHandle Row) { return AddedRows.Contains(Row); });
				}
			}
			ExtraLocationParents = MoveTemp(NewParents);
			ReadOnlyExtraLocations = MoveTemp(NewReadOnlyRows);
			TArray<RowHandle> NewRows;
			ExtraLocationParents.GenerateKeyArray(NewRows);
			FRowHandleArray& Rows = ExtraLocationRowsNode->GetMutableRows();
			Rows = FRowHandleArray();
			Rows.Append(NewRows, FRowHandleArray::EFlags::IsUnique);
			ExtraLocationRowsNode->MarkDirty();
			// The tree reads the parent of a row only when the shown location rows change. A filter, such as the Dependencies setting, can
			// hide each added or removed row, so a kept row which moved to another parent or section gets a new query stack
			if (bMovesKeptRow && PinnedView && NavigationTree)
			{
				NavigationTreeRows = MakeNavigationTreeQueryStack(*PinnedView);
				NavigationTree->SetQueryStack(NavigationTreeRows);
			}
		}
		// The headings count the extra items of the root. A filter, such as the Dependencies setting, can hide each added or removed row,
		// which then runs no OnNavigableRowsChanged
		UpdateSectionRows();
	}

	void SContentSourceNavigationTree::UpdateSectionRows()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView || !PinnedView->GetHierarchy().IsSet())
		{
			return;
		}
		// A heading with a title always shows, so a read-only row never waits for its heading as a row with no parent above the
		// headings. With no title, the read-only heading shows once there are read-only rows, and the other heading beside it. The
		// Favorites and Dependencies settings hide their sections
		const UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams& Hierarchy = PinnedView->GetHierarchy().GetValue();
		bool& bHasReadOnlyRows = bSectionHasRows[static_cast<int32>(ESourcesSection::ReadOnlyTree)];
		bool& bHasOtherRows = bSectionHasRows[static_cast<int32>(ESourcesSection::Tree)];
		bHasReadOnlyRows = false;
		bHasOtherRows = false;
		if (Storage->IsRowAvailable(PinnedView->GetRootLocation()))
		{
			auto CountRootChild = [this, &PinnedView, &bHasReadOnlyRows, &bHasOtherRows](RowHandle Row)
			{
				const bool bIsReadOnly = Storage->HasColumns<FReadOnlyNavigableRowTag>(Row);
				bHasReadOnlyRows |= bIsReadOnly;
				bHasOtherRows |= !bIsReadOnly && PinnedView->IsNavigableRow(Row);
			};
			Storage->ForEachRelationSubject(Hierarchy.NavigationHierarchy, PinnedView->GetRootLocation(), CountRootChild);
			for (const TPair<RowHandle, RowHandle>& ItemLocation : PinnedView->GetExtraItemLocations())
			{
				if (ItemLocation.Value == PinnedView->GetRootLocation())
				{
					CountRootChild(ItemLocation.Key);
				}
			}
		}
		const bool bShowsReadOnlyHeading = bHasReadOnlyRows || !Hierarchy.ReadOnlyTreeTitle.IsEmpty();
		const bool bShowsSection[] = {
			PinnedView->ShowsFavorites(),
			bShowsReadOnlyHeading || !Hierarchy.TreeTitle.IsEmpty(),
			bShowsReadOnlyHeading && PinnedView->ShowsDependencies(),
			// The heading shows even with no collection, as the Collections area of SContentBrowser
			bHasVisibleCollectionContainers && PinnedView->ShowsCollections() };
		FRowHandleArray NewRows;
		for (int32 SectionIndex = 0; SectionIndex < UE_ARRAY_COUNT(SectionRows); ++SectionIndex)
		{
			if (bShowsSection[SectionIndex])
			{
				NewRows.Add(SectionRows[SectionIndex]);
			}
		}
		FRowHandleArray& Rows = SectionRowsNode->GetMutableRows();
		if (!Rows.IsSame(NewRows))
		{
			Rows = MoveTemp(NewRows);
			SectionRowsNode->MarkDirty();
		}
	}

	void SContentSourceNavigationTree::SaveExpandedTreePaths(const SNavigableContentView& InView)
	{
		ExpandedTreePathsBySettingsName.Add(InView.GetSettingsName(), FindExpandedTreePaths(InView));
	}

	TSharedRef<SWidget> SContentSourceNavigationTree::MakeNavigationTree()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView || !PinnedView->GetHierarchy().IsSet())
		{
			return SNullWidget::NullWidget;
		}
		bShowsAllFolder = PinnedView->ShowsAllFolder();
		bShowsDependencies = PinnedView->ShowsDependencies();
		HierarchyData = MakeShared<FSourcesTreeHierarchyData>(PinnedView->GetHierarchy()->NavigationHierarchy, PinnedView->GetRootLocation(),
			MakeArrayView(SectionRows), bShowsAllFolder, CollectionOrder, MergedLocations, PinnedView);
		NavigationTreeRows = MakeNavigationTreeQueryStack(*PinnedView);
		SAssignNew(NavigationTree, SHierarchyViewer, HierarchyData)
			.AllNodeProvider(NavigationTreeRows)
			.HeaderRowVisibility(EVisibility::Collapsed)
			.ExternalScrollbar(TreeScrollBar)
			.ExpanderPlacement(EHierarchyViewerExpanderPlacement::BeforeRowContent)
			// The indent and the margin of the expander arrow of SPathView, the defaults of SExpanderArrow
			.ExpanderIndentAmount(10.f)
			.ExpanderPadding(FMargin(0.f))
			// The parents of the current folder in the parent selection color, as in SPathView. A click on a highlighted parent
			// selects it, which goes to it
			.HighlightParentNodesForSelection(true)
			// Several folders, as in SPathView. The table viewer shows the rows of each
			.ListSelectionMode(ESelectionMode::Multi)
			// A selected folder stays selected inside a collapsed folder, as in SPathView, so the view keeps its rows
			.AllowInvisibleItemSelection(true)
			.ExpandNewRows(false)
			// The same tooltips as the rows of the table viewer
			.GenerateRowToolTip(true)
			.OnSelectionChanged(this, &SContentSourceNavigationTree::OnNavigationTreeSelectionChanged)
			.OnModelChanged(this, &SContentSourceNavigationTree::OnNavigableRowsChanged);
		NavigationTree->SetDropHandler(MakeCollectionDropHandler(SectionRows[static_cast<int32>(ESourcesSection::Collections)], NavigationTree,
			[WeakThis = TWeakPtr<SContentSourceNavigationTree>(SharedThis(this))]()
			{
				const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin();
				return PinnedThis ? PinnedThis->FindSelectedRowsHiddenBySearch() : TSet<UE::Editor::DataStorage::RowHandle>();
			}));
		// Expand or collapse the folder on a double click, as in SPathView. The expansion toggle of STableRow runs only for an
		// unhandled double click, and STedsTreeView handles each one through this column
		if (FWidgetDoubleClickedColumn* DoubleClickedColumn = Storage->GetColumn<FWidgetDoubleClickedColumn>(NavigationTree->GetWidgetRowHandle()))
		{
			DoubleClickedColumn->OnMouseButtonDoubleClick = MakeShared<FWidgetDoubleClickedColumn::FOnMouseButtonDoubleClick>();
			DoubleClickedColumn->OnMouseButtonDoubleClick->BindSPLambda(this, [this](FTedsRowHandle Row)
			{
				NavigationTree->SetRowExpansion(Row, !NavigationTree->IsRowExpanded(Row));
			});
		}
		if (FWidgetRowScrolledIntoView* ScrolledIntoViewColumn = Storage->GetColumn<FWidgetRowScrolledIntoView>(NavigationTree->GetWidgetRowHandle()))
		{
			ScrolledIntoViewColumn->OnItemScrolledIntoView = MakeShared<FWidgetRowScrolledIntoView::FOnItemScrolledIntoView>();
			ScrolledIntoViewColumn->OnItemScrolledIntoView->BindSPLambda(this, [this](FTedsRowHandle Row, const TSharedPtr<ITableRow>&)
			{
				OnTreeRowScrolledIntoView(Row);
			});
		}
		// The open state of each folder, as the folder icon reads it: a current folder, or a folder expanded in the tree. The
		// FExpandedInUITag of a UI row misses an expansion made before the row has its UI row
		Storage->ChangeColumns(NavigationTree->GetWidgetRowHandle()).AddData(PinnedView->MakeViewParamsColumn(), FNavigationTreeFolderOpenColumn{
			.IsFolderOpen = MakeShared<const TFunction<bool(RowHandle)>>(
				[WeakTree = TWeakPtr<SHierarchyViewer>(NavigationTree), WeakView = View](RowHandle Row)
				{
					const TSharedPtr<SNavigableContentView> CurrentView = WeakView.Pin();
					if (CurrentView && CurrentView->GetCurrentFolders().Contains(Row))
					{
						return true;
					}
					const TSharedPtr<SHierarchyViewer> Tree = WeakTree.Pin();
					return Tree && Tree->IsRowExpanded(Row);
				}),
			.IsNavigable = MakeShared<const TFunction<bool(RowHandle)>>([WeakView = View](RowHandle Row)
				{
					const TSharedPtr<SNavigableContentView> CurrentView = WeakView.Pin();
					return CurrentView && CurrentView->IsNavigableRow(Row);
				}) }).Commit();
		// The menu of the items of the selected rows: the item of a favorite, and no heading
		if (FWidgetContextMenuColumn* ContextMenuColumn = Storage->GetColumn<FWidgetContextMenuColumn>(NavigationTree->GetWidgetRowHandle()))
		{
			ContextMenuColumn->OnContextMenuOpening = MakeShared<FOnContextMenuOpening>();
			ContextMenuColumn->OnContextMenuOpening->BindSPLambda(this, [this]() -> TSharedPtr<SWidget>
			{
				const TSharedPtr<SNavigableContentView> CurrentView = View.Pin();
				if (!CurrentView || !NavigationTree)
				{
					return nullptr;
				}
				TArray<FCollectionRef> SelectedCollections;
				NavigationTree->ForEachSelectedRow([this, &SelectedCollections](RowHandle Row)
				{
					if (const TOptional<FCollectionRef> Collection = FindSourcesTreeCollection(*Storage, Row))
					{
						SelectedCollections.Add(Collection.GetValue());
					}
				});
				if (!SelectedCollections.IsEmpty())
				{
					const TWeakPtr<SContentSourceNavigationTree> WeakThis = SharedThis(this);
					return Collections::MakeCollectionMenu(SelectedCollections, CollectionCommands,
						[WeakThis](const Collections::FNewCollection& NewCollection)
						{
							if (const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin())
							{
								PinnedThis->ShowNewCollection(NewCollection);
							}
						});
				}
				const TArray<RowHandle> SelectedRows = GetSelectedItemRows();
				if (SelectedRows.IsEmpty())
				{
					return nullptr;
				}
				CurrentView->AskItemEditsAgain();
				return CurrentView->MakeItemContextMenu(SelectedRows, MakeBeginItemRename());
			});
		}
		UE::Editor::DataStorage::TableViewerUtils::SetHighlightText(Storage, NavigationTree->GetWidgetRowHandle(), FText::FromString(SearchText));

		// The tree shows one widget for each row, as STedsTileViewer shows its tiles, and not a widget for a column, because the
		// navigable rows of a content source can have any columns
		if (IUiProvider* StorageUi = GetMutableDataStorageFeature<IUiProvider>(UiFeatureName))
		{
			StorageUi->CreateWidgetConstructors(
				StorageUi->FindPurpose(UNavigationTreeRowWidgetFactory::GetWidgetPurpose()),
				FMetaDataView(),
				[this](IUiProvider::FWidgetConstructorPtr RowWidgetConstructor, TConstArrayView<TWeakObjectPtr<const UScriptStruct>> /*MatchedColumns*/)
				{
					NavigationTree->AddCustomRowWidget(MakeShared<FTedsTableViewerColumn>(TEXT("NavigationTreeRow"), RowWidgetConstructor));
					return false;
				});
		}
		return NavigationTree.ToSharedRef();
	}

	TSharedRef<UE::Editor::DataStorage::QueryStack::IRowNode> SContentSourceNavigationTree::MakeNavigationTreeQueryStack(const SNavigableContentView& InView)
	{
		using namespace UE::Editor::DataStorage;

		const UE::Editor::ContentBrowser::FTableViewerInitParams::FHierarchyParams& Hierarchy = InView.GetHierarchy().GetValue();
		const RowHandle RootLocation = InView.GetRootLocation();
		SearchMatchRows.Reset();
		// IsDescendantOf with InvalidRowHandle matches every row, so a tree with no root shows no row. OnRootChanged builds the tree
		// again when the root comes
		if (!Storage->IsRowAssigned(RootLocation))
		{
			return MakeShared<QueryStack::FRowArrayNode>();
		}
		// Each part of the tree has its own rows: the headings, the favorites, the collections and the locations. A change of one part
		// searches and sorts only the rows of that part. The headings, the favorites and the collections come in their order
		TSharedRef<QueryStack::IRowNode> HeadingRows = SectionRowsNode.ToSharedRef();
		TSharedRef<QueryStack::IRowNode> FavoriteRows = FavoriteRowsNode.ToSharedRef();
		TSharedRef<QueryStack::IRowNode> CollectionRows = CollectionRowsNode.ToSharedRef();
		// RefreshOnUpdate, because ForceRefreshOnUpdate rebuilds the tree and runs OnNavigableRowsChanged every frame
		TSharedRef<QueryStack::IRowNode> LocationRows = MakeShared<QueryStack::FRowQueryResultsNode>(*Storage,
			MakeShared<QueryStack::FQueryNode>(*Storage,
				Queries::Select()
					.Where(Hierarchy.NavigableConditions && Queries::IsDescendantOf(Hierarchy.NavigationHierarchy, RootLocation))
					.Compile()),
			QueryStack::FRowQueryResultsNode::ESyncActions::RefreshOnUpdate);
		if (Hierarchy.FindExtraItems)
		{
			LocationRows = MakeShared<QueryStack::FRowMergeNode>(
				TArray<TSharedPtr<QueryStack::IRowNode>>({ LocationRows, ExtraLocationRowsNode }),
				QueryStack::FRowMergeNode::EMergeApproach::Append);
		}
		if (bShowsAllFolder)
		{
			// The root, as the "All" folder of SPathView, above the rows below it
			FRowHandleArray RootRow;
			RootRow.Add(RootLocation);
			LocationRows = MakeShared<QueryStack::FRowMergeNode>(
				TArray<TSharedPtr<QueryStack::IRowNode>>({ LocationRows, MakeShared<QueryStack::FRowArrayNode>(MoveTemp(RootRow)) }),
				QueryStack::FRowMergeNode::EMergeApproach::Append);
		}
		// The search and the Dependencies setting can hide a new or removed location, which changes no row of the tree. The view still
		// needs OnNavigableRowsChanged for it, as for a location of its current path, so the location rows below get a new revision for it
		const TSharedRef<TedsContentBrowser::Private::FChangedRowsNode> AllLocationRows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(LocationRows, FSimpleDelegate());
		LocationRows = AllLocationRows;
		if (!bShowsDependencies)
		{
			// The Dependencies setting hides the rows of the read-only section. UpdateSectionRows hides its heading
			LocationRows = MakeShared<QueryStack::FRowFilterNode>(Storage, LocationRows,
				[WeakThis = TWeakPtr<SContentSourceNavigationTree>(SharedThis(this))](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
				{
					const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin();
					return !PinnedThis || PinnedThis->GetSection(Context.GetCurrentRow()) != ESourcesSection::ReadOnlyTree;
				});
		}
		if (!SearchText.IsEmpty())
		{
			// Returns true if the name of the location holds the search
			auto MatchesLocation = [Text = SearchText](const SNavigableContentView& PinnedView, RowHandle Row)
			{
				// A text with '/', such as "Creative/Devices", matches the end of the path. The name holds the last part of it, which is
				// checked first, so few rows build their path
				int32 SlashIndex = INDEX_NONE;
				if (!Text.FindLastChar(TEXT('/'), SlashIndex))
				{
					return PinnedView.GetItemName(Row).Contains(Text);
				}
				const FString LastPart = Text.RightChop(SlashIndex + 1);
				if (!PinnedView.GetItemName(Row).StartsWith(LastPart))
				{
					return false;
				}
				const FString Path = PinnedView.GetItemPath(Row);
				const int32 MatchIndex = Path.Find(Text, ESearchCase::IgnoreCase, ESearchDir::FromEnd);
				return MatchIndex != INDEX_NONE && Path.Len() - MatchIndex - Text.Len() < PinnedView.GetItemName(Row).Len() + 1;
			};
			const TSharedRef<QueryStack::IRowNode> FavoriteMatches = MakeShared<QueryStack::FRowFilterNode>(Storage, FavoriteRows,
				[WeakView = View, Storage = Storage, MatchesLocation](Queries::TConstQueryContext<Queries::CurrentRowInfo>, const FTypedElementRowReferenceColumn& Reference)
				{
					const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
					return PinnedView && Storage->IsRowAvailable(Reference.Row) && MatchesLocation(*PinnedView, Reference.Row);
				});
			const TSharedRef<QueryStack::IRowNode> CollectionMatches = MakeShared<QueryStack::FRowFilterNode>(Storage, CollectionRows,
				[Text = SearchText](Queries::TConstQueryContext<Queries::CurrentRowInfo>, const FSourcesTreeCollectionColumn& Collection)
				{
					return !Collection.Name.IsNone() && Collection.Name.ToString().Contains(Text);
				});
			const TSharedRef<QueryStack::IRowNode> LocationMatches = MakeShared<QueryStack::FRowFilterNode>(Storage, LocationRows,
				[WeakView = View, MatchesLocation](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
				{
					const TSharedPtr<SNavigableContentView> PinnedView = WeakView.Pin();
					return PinnedView && MatchesLocation(*PinnedView, Context.GetCurrentRow());
				});
			SearchMatchRows = { FavoriteMatches, CollectionMatches, LocationMatches };
			// Each match with its parents, up to its heading
			const TSharedRef<QueryStack::IRowNode> FavoriteShownRows = MakeShared<QueryStack::FHierarchyAncestorsNode>(*Storage, HierarchyData, FavoriteMatches);
			const TSharedRef<QueryStack::IRowNode> CollectionShownRows = MakeShared<QueryStack::FHierarchyAncestorsNode>(*Storage, HierarchyData, CollectionMatches);
			const TSharedRef<QueryStack::IRowNode> LocationShownRows = MakeShared<QueryStack::FHierarchyAncestorsNode>(*Storage, HierarchyData, LocationMatches);
			// Returns the headings of Rows, or the other rows when bKeepsHeadings is false
			auto FilterHeadings = [this](const TSharedRef<QueryStack::IRowNode>& Rows, bool bKeepsHeadings) -> TSharedRef<QueryStack::IRowNode>
			{
				return MakeShared<QueryStack::FRowFilterNode>(Storage, Rows,
					[SectionRows = TArray<RowHandle>(MakeArrayView(SectionRows)), bKeepsHeadings](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
					{
						return SectionRows.Contains(Context.GetCurrentRow()) == bKeepsHeadings;
					});
			};
			// A search lists the parents after their rows, so the headings and the collections sort again by their order. A favorite has
			// no parent but its heading, so the favorites keep their order
			// The headings of each part are merged, as the rows of the locations can be hundreds of thousands, which a merge of unique
			// rows sorts
			const TSharedRef<FSourcesTreeOrderSorter> OrderSorter = MakeShared<FSourcesTreeOrderSorter>();
			const TSharedRef<QueryStack::IRowNode> ShownHeadings = MakeShared<QueryStack::FRowMergeNode>(
				TArray<TSharedPtr<QueryStack::IRowNode>>({ FilterHeadings(FavoriteShownRows, /*bKeepsHeadings*/ true),
					FilterHeadings(CollectionShownRows, /*bKeepsHeadings*/ true), FilterHeadings(LocationShownRows, /*bKeepsHeadings*/ true) }),
				QueryStack::FRowMergeNode::EMergeApproach::Unique);
			HeadingRows = MakeShared<QueryStack::FRowSortNode>(*Storage, ShownHeadings, OrderSorter);
			FavoriteRows = FilterHeadings(FavoriteShownRows, /*bKeepsHeadings*/ false);
			CollectionRows = MakeShared<QueryStack::FRowSortNode>(*Storage, FilterHeadings(CollectionShownRows, /*bKeepsHeadings*/ false), OrderSorter);
			LocationRows = FilterHeadings(LocationShownRows, /*bKeepsHeadings*/ false);
		}
		// The location rows are sorted again only when they change, because RefreshOnUpdate runs the query again only when a table
		// of the query gains or loses a row. A location row which changes its name in place keeps its old position until then. A new
		// FReadOnlyNavigableRowTag moves the row to another table, which moves it in the rows, so it sorts again. The query runs again
		// for each new row of its tables, and the sort of hundreds of thousands of folders takes seconds, so the same rows keep their order.
		// The tree also runs OnNavigableRowsChanged only when the rows change, also the rows hidden by the search or the Dependencies setting
		LocationRows = MakeShared<TedsContentBrowser::Private::FChangedRowsNode>(LocationRows, FSimpleDelegate(),
			[AllLocationRows]() { return static_cast<uint64>(AllLocationRows->GetRevision()); });
		if (const TSharedPtr<const FColumnSorterInterface> NameSorter = InView.GetNameSorter())
		{
			LocationRows = MakeShared<QueryStack::FRowSortNode>(*Storage, LocationRows, NameSorter);
		}
		// The rows with no parent show in the order of this merge, as the sections order them. The locations of a content source with no
		// heading of its locations have no parent, so they come before the Collections heading
		auto FilterCollectionsHeading = [this](const TSharedRef<QueryStack::IRowNode>& Rows, bool bKeepsCollectionsHeading) -> TSharedRef<QueryStack::IRowNode>
		{
			return MakeShared<QueryStack::FRowFilterNode>(Storage, Rows,
				[CollectionsHeading = SectionRows[static_cast<int32>(ESourcesSection::Collections)], bKeepsCollectionsHeading](Queries::TConstQueryContext<Queries::CurrentRowInfo> Context)
				{
					return (Context.GetCurrentRow() == CollectionsHeading) == bKeepsCollectionsHeading;
				});
		};
		return MakeShared<QueryStack::FRowMergeNode>(TArray<TSharedPtr<QueryStack::IRowNode>>({ FilterCollectionsHeading(HeadingRows, /*bKeepsCollectionsHeading*/ false),
				FavoriteRows, LocationRows, FilterCollectionsHeading(HeadingRows, /*bKeepsCollectionsHeading*/ true), CollectionRows }),
			QueryStack::FRowMergeNode::EMergeApproach::Append);
	}

	void SContentSourceNavigationTree::SetSearchText(const FString& Text)
	{
		const FString NewText = Text.TrimStartAndEnd();
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (NewText == SearchText || !PinnedView || !NavigationTree)
		{
			return;
		}
		const bool bWasSearching = !SearchText.IsEmpty();
		SearchText = NewText;
		NavigationTreeRows = MakeNavigationTreeQueryStack(*PinnedView);
		NavigationTree->SetQueryStack(NavigationTreeRows);
		UE::Editor::DataStorage::TableViewerUtils::SetHighlightText(Storage, NavigationTree->GetWidgetRowHandle(), FText::FromString(SearchText));
		if (bWasSearching && SearchText.IsEmpty())
		{
			// The rows open before the search stay open, and the others close again
			for (const UE::Editor::DataStorage::RowHandle Row : SearchExpandedRows)
			{
				NavigationTree->SetRowExpansion(Row, false);
			}
			SearchExpandedRows.Reset();
			SelectCurrentFoldersInTree();
		}
	}

	void SContentSourceNavigationTree::RebuildNavigationTree()
	{
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView)
		{
			return;
		}
		// A new tree, because a tree collapses each row which it gets after its first rows, such as the root for the All folder.
		// OnNavigableRowsChanged expands the rows again once the new tree has them
		PendingExpandedTreePaths = FindExpandedTreePaths(*PinnedView);
		if (PinnedView->ShowsAllFolder())
		{
			PendingExpandedTreePaths.AddUnique(PinnedView->GetItemPath(PinnedView->GetRootLocation()));
		}
		// The collection rows stay across the new tree, so they are kept as rows
		PendingExpandedCollectionRows.Reset();
		if (NavigationTree)
		{
			for (const UE::Editor::DataStorage::RowHandle Row : *CollectionOrder)
			{
				if (NavigationTree->IsRowExpanded(Row))
				{
					PendingExpandedCollectionRows.Add(Row);
				}
			}
		}
		for (TOptional<bool>& Synced : SyncedSectionExpansion)
		{
			Synced.Reset();
		}
		// The rebuild destroys the inline rename of a new collection with the old tree, so the row of the new collection goes too, as the user
		// can no longer name it
		if (NewCollectionRow != UE::Editor::DataStorage::InvalidRowHandle)
		{
			NewCollectionRow = UE::Editor::DataStorage::InvalidRowHandle;
			bCollectionRowsUpdateQueued = true;
		}
		NavigationTreeBox->SetContent(MakeNavigationTree());
		// A pinned heading forwards its drops to the tree which made it, so the next update makes the headings again
		TopPinnedSections.Reset();
		BottomPinnedSections.Reset();
		for (const TSharedPtr<SVerticalBox>& Stack : { TopHeadingStack, BottomHeadingStack })
		{
			if (Stack)
			{
				Stack->ClearChildren();
			}
		}
	}

	void SContentSourceNavigationTree::UpdatePinnedHeadings()
	{
		using namespace UE::Editor::DataStorage;

		TArray<int32> NewTop;
		TArray<int32> NewBottom;
		const int32 NumRows = NavigationTree && TreeScrollBar ? NavigationTree->GetNumDisplayedRows() : 0;
		if (NumRows > 0)
		{
			// The section and the displayed index of each heading. The rows have one height, so the scroll bar gives the shown rows
			TArray<TPair<int32, int32>, TInlineAllocator<NumSections>> Headings;
			int32 Index = 0;
			NavigationTree->ForEachDisplayedRow([this, &Headings, &Index](RowHandle Row, int32 Depth)
			{
				const int32 SectionIndex = Depth == 0 ? MakeArrayView(SectionRows).IndexOfByKey(Row) : INDEX_NONE;
				if (SectionIndex != INDEX_NONE)
				{
					Headings.Emplace(SectionIndex, Index);
				}
				++Index;
			});
			const float FirstShown = TreeScrollBar->DistanceFromTop() * static_cast<float>(NumRows);
			const float NumShown = TreeScrollBar->ThumbSizeFraction() * static_cast<float>(NumRows);
			for (int32 Order = 0; Order < Headings.Num(); ++Order)
			{
				// Each pinned heading covers one row, so a heading pins once it reaches the headings pinned before or after it
				const float Position = static_cast<float>(Headings[Order].Value) - FirstShown;
				if (Position < static_cast<float>(Order))
				{
					NewTop.Add(Headings[Order].Key);
				}
				else if (Position > NumShown - static_cast<float>(Headings.Num() - Order))
				{
					NewBottom.Add(Headings[Order].Key);
				}
			}
		}
		auto UpdateStack = [this](const TSharedPtr<SVerticalBox>& Stack, TArray<int32>& Pinned, TArray<int32>&& NewPinned)
		{
			if (!Stack || Pinned == NewPinned)
			{
				return;
			}
			Pinned = MoveTemp(NewPinned);
			Stack->ClearChildren();
			for (const int32 SectionIndex : Pinned)
			{
				Stack->AddSlot()
				.AutoHeight()
				[
					MakePinnedHeading(SectionIndex)
				];
			}
		};
		UpdateStack(TopHeadingStack, TopPinnedSections, MoveTemp(NewTop));
		UpdateStack(BottomHeadingStack, BottomPinnedSections, MoveTemp(NewBottom));
	}

	TSharedRef<SWidget> SContentSourceNavigationTree::MakePinnedHeading(int32 SectionIndex)
	{
		using namespace UE::Editor::DataStorage;

		const RowHandle SectionRow = SectionRows[SectionIndex];
		const FSourcesTreeSectionColumn* Section = Storage->GetColumn<FSourcesTreeSectionColumn>(SectionRow);
		if (!Section || !NavigationTree)
		{
			return SNullWidget::NullWidget;
		}
		// The copy covers its heading row, so the copy passes its drags to the tree and shows the drop target as the row does
		const RowHandle TreeWidgetRow = NavigationTree->GetWidgetRowHandle();
		const TSharedRef<SWidget> Heading = SNew(SBorder)
			.BorderImage(FAppStyle::GetBrush("Brushes.Header"))
			.Padding(FMargin(0.f, 0.f, 2.f, 0.f))
			.Cursor(EMouseCursor::Hand)
			.OnMouseButtonDown_Lambda([this, SectionRow](const FGeometry&, const FPointerEvent& MouseEvent)
			{
				if (MouseEvent.GetEffectingButton() != EKeys::LeftMouseButton || !NavigationTree)
				{
					return FReply::Unhandled();
				}
				NavigationTree->SetRowExpansion(SectionRow, !NavigationTree->IsRowExpanded(SectionRow));
				NavigationTree->ScrollIntoView(SectionRow);
				return FReply::Handled();
			})
			[
				SNew(SHorizontalBox)
				// The arrow of the heading row, at the indent of SExpanderArrow
				+ SHorizontalBox::Slot()
				.AutoWidth()
				.VAlign(VAlign_Center)
				.Padding(0.f, 0.f, 2.f, 0.f)
				[
					SNew(SImage)
					.Image_Lambda([this, SectionRow]()
					{
						return FAppStyle::GetBrush(NavigationTree && NavigationTree->IsRowExpanded(SectionRow) ? "TreeArrow_Expanded" : "TreeArrow_Collapsed");
					})
					.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				]
				// The border and the height of the cell of the heading row, after its arrow
				+ SHorizontalBox::Slot()
				.FillWidth(1.f)
				[
					SNew(SBorder)
					.BorderImage(MakeDropTargetBorder(Storage, TreeWidgetRow, SectionRow))
					.Padding(0.f)
					[
						SNew(SBox)
						.HeightOverride(SourcesSectionHeadingHeight)
						.VAlign(VAlign_Center)
						[
							MakeSourcesSectionHeading(*Section)
						]
					]
				]
			];
		return MakeTreeDropForwarder(*Storage, NavigationTree.ToSharedRef(), SectionRow, Heading);
	}

	void SContentSourceNavigationTree::OnShowSettingChanged()
	{
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView)
		{
			return;
		}
		UpdateFavoriteRows();
		UpdateCollectionRows();
		UpdateSectionRows();
		// OnNavigableRowsChanged selects the current row once the tree has its new rows
		if (PinnedView->ShowsAllFolder() != bShowsAllFolder || PinnedView->ShowsDependencies() != bShowsDependencies)
		{
			RebuildNavigationTree();
		}
	}

	TArray<FString> SContentSourceNavigationTree::FindExpandedTreePaths(const SNavigableContentView& InView) const
	{
		// The pending paths wait for their folders, such as while the root is not mapped yet, and stay for the next tree and the next view.
		// The path of a removed folder stays too, so the folder opens again when a compile adds it back
		TArray<FString> ExpandedPaths = PendingExpandedTreePaths;
		if (!NavigationTree.IsValid() || !NavigationTreeRows.IsValid())
		{
			return ExpandedPaths;
		}
		for (const UE::Editor::DataStorage::RowHandle Row : NavigationTreeRows->GetRows())
		{
			// A row which the search opened is not kept
			if (IsSourcesRow(Row) || SearchExpandedRows.Contains(Row))
			{
				continue;
			}
			FString Path = NavigationTree->IsRowExpanded(Row) ? InView.GetItemPath(Row) : FString();
			// The names of a content source can be case-sensitive, and FString == is not
			const bool bIsNewPath = !Path.IsEmpty() && !ExpandedPaths.ContainsByPredicate([&Path](const FString& ExpandedPath)
			{
				return ExpandedPath.Equals(Path, ESearchCase::CaseSensitive);
			});
			if (bIsNewPath)
			{
				ExpandedPaths.Add(MoveTemp(Path));
			}
		}
		return ExpandedPaths;
	}

	void SContentSourceNavigationTree::OnNavigableRowsChanged()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		UpdateSectionRows();
		if (NavigationTreeRows)
		{
			PendingExpandedCollectionRows.RemoveAll([this](RowHandle Row)
			{
				if (!NavigationTreeRows->GetRows().Contains(Row))
				{
					return !Storage->IsRowAvailable(Row);
				}
				NavigationTree->SetRowExpansion(Row, true);
				return true;
			});
		}
		ScrollToPendingRenameRow();
		OpenCreatedCollection();
		if (PinnedView && !PendingExpandedTreePaths.IsEmpty() && HasTreeRows())
		{
			// Keeps each path which the content source did not add yet, or which the tree does not show yet, for a later update
			PendingExpandedTreePaths.RemoveAll([this, &PinnedView](const FString& Path)
			{
				// FindLocationByPath also finds a folder with another case, which is another folder in a content source with case-sensitive names.
				// Two locations of one path, such as a child and an extra location, show the same name, so the expansion goes to one of them
				const RowHandle Row = PinnedView->FindLocationByPath(Path);
				if (Row == InvalidRowHandle || !PinnedView->GetItemPath(Row).Equals(Path, ESearchCase::CaseSensitive))
				{
					return false;
				}
				NavigationTree->SetRowExpansion(Row, true);
				return true;
			});
		}
		if (!SearchText.IsEmpty() && NavigationTreeRows)
		{
			// Each row which the search shows is open, so the matches show below their parents
			FMemory::Memzero(SectionMatchCounts);
			for (const RowHandle Row : NavigationTreeRows->GetRows())
			{
				if (!NavigationTree->IsRowExpanded(Row))
				{
					NavigationTree->SetRowExpansion(Row, true);
					SearchExpandedRows.Add(Row);
				}
			}
			for (const TSharedPtr<UE::Editor::DataStorage::QueryStack::IRowNode>& Matches : SearchMatchRows)
			{
				for (const RowHandle Row : Matches->GetRows())
				{
					if (const TOptional<ESourcesSection> Section = GetSection(Row))
					{
						++SectionMatchCounts[static_cast<int32>(Section.GetValue())];
					}
				}
			}
		}
		if (PinnedView)
		{
			PinnedView->OnNavigableRowsChanged();
		}
		// The view can keep its current folders, which the new rows of the tree show as selected
		SelectCurrentFoldersInTree();
	}

	void SContentSourceNavigationTree::OnNavigationTreeSelectionChanged(UE::Editor::DataStorage::RowHandle Row, ESelectInfo::Type SelectInfo)
	{
		using namespace UE::Editor::DataStorage;

		// The list view gives the first row of its selection, not the clicked one, so the clicked row is the one row new to the selection.
		// A Shift+click can add several rows, which name no clicked row, so it opens no collection and toggles no heading
		TSet<RowHandle> SelectedTreeRows;
		NavigationTree->ForEachSelectedRow([&SelectedTreeRows](RowHandle SelectedRow)
		{
			SelectedTreeRows.Add(SelectedRow);
		});
		RowHandle ClickedRow = Row;
		int32 NumNewRows = 0;
		for (const RowHandle SelectedRow : SelectedTreeRows)
		{
			if (!LastSelectedTreeRows.Contains(SelectedRow))
			{
				ClickedRow = SelectedRow;
				++NumNewRows;
			}
		}
		if (NumNewRows > 1)
		{
			ClickedRow = InvalidRowHandle;
		}
		LastSelectedTreeRows = MoveTemp(SelectedTreeRows);
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (bSuppressTreeSelectionNavigation || !PinnedView)
		{
			return;
		}
		TArray<RowHandle> Folders;
		TArray<RowHandle> SelectedItems;
		TArray<RowHandle> SelectedSections;
		TOptional<FCollectionRef> ClickedCollection;
		TOptional<FCollectionRef> SelectedCollection;
		const TOptional<FCollectionRef> ActiveCollection = PinnedView->GetActiveCollection();
		bool bIsActiveCollectionSelected = false;
		NavigationTree->ForEachSelectedRow([&](RowHandle SelectedRow)
		{
			if (MakeArrayView(SectionRows).Contains(SelectedRow))
			{
				SelectedSections.Add(SelectedRow);
				return;
			}
			// The heading of a collection container opens or closes as a heading of a section
			if (const FSourcesTreeCollectionColumn* Collection = Storage->GetColumn<FSourcesTreeCollectionColumn>(SelectedRow))
			{
				if (Collection->Name.IsNone())
				{
					SelectedSections.Add(SelectedRow);
				}
				else
				{
					const TOptional<FCollectionRef> Selected = FindSourcesTreeCollection(*Storage, SelectedRow);
					bIsActiveCollectionSelected |= Selected.IsSet() && ActiveCollection.IsSet() && Selected.GetValue() == ActiveCollection.GetValue();
					if (SelectedRow == ClickedRow)
					{
						ClickedCollection = Selected;
					}
					else if (!SelectedCollection.IsSet())
					{
						SelectedCollection = Selected;
					}
				}
				return;
			}
			const RowHandle Target = GetTargetRow(SelectedRow);
			if (!Storage->IsRowAvailable(Target))
			{
				return;
			}
			// A favorite item goes to its folder, with the item selected, as a click on it in the Favorites list of SContentBrowser
			if (Target != SelectedRow && !PinnedView->IsNavigableRow(Target))
			{
				if (PinnedView->IsListedInFolder(Target))
				{
					Folders.AddUnique(PinnedView->GetParentRow(Target));
					SelectedItems.AddUnique(Target);
				}
				return;
			}
			Folders.AddUnique(Target);
		});
		// A click on a heading opens or closes its section
		if (!SelectedSections.IsEmpty())
		{
			TGuardValue<bool> SelectionGuard(bSuppressTreeSelectionNavigation, true);
			for (const RowHandle SectionRow : SelectedSections)
			{
				NavigationTree->SetSelection(SectionRow, /*bSelected=*/ false, ESelectInfo::Direct);
				if (SectionRow == ClickedRow)
				{
					NavigationTree->SetRowExpansion(SectionRow, !NavigationTree->IsRowExpanded(SectionRow));
				}
			}
		}
		// A click on a collection makes it the active collection, as in SContentBrowser
		if (ClickedCollection.IsSet())
		{
			PinnedView->SetActiveCollection(ClickedCollection.GetValue());
			return;
		}
		// A Ctrl+click which deselects the active collection shows another selected collection, as the view shows one collection
		if (SelectedCollection.IsSet() && ActiveCollection.IsSet() && !bIsActiveCollectionSelected)
		{
			PinnedView->SetActiveCollection(SelectedCollection.GetValue());
			return;
		}
		// The view keeps its folders while a Ctrl+click deselects the last selected one
		if (Folders.IsEmpty())
		{
			return;
		}
		{
			// A click while a collection is active leaves the collection first, before the view has its new locations
			TGuardValue<bool> NavigationGuard(bIsNavigatingFromTree, true);
			PinnedView->TurnOffFiltersHidingRows(SelectedItems);
			PinnedView->NavigateToFolders(PinnedView->KeepCurrentFoldersFirst(Folders));
		}
		if (!SelectedItems.IsEmpty())
		{
			PinnedView->ClearSelection();
			PinnedView->SelectRowsOnNextTick(MoveTemp(SelectedItems));
		}
	}

	void SContentSourceNavigationTree::SelectCurrentFoldersInTree()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!PinnedView || !NavigationTree.IsValid())
		{
			return;
		}

		TGuardValue<bool> SelectionGuard(bSuppressTreeSelectionNavigation, true);
		// A view with an active collection has no current location. The locations leave the selection, so a click on the last location
		// selects it again and goes back to it. The other selected collections stay, as a Ctrl+click which deselects the active collection shows one of them
		const RowHandle CollectionRow = PinnedView->GetActiveCollection().IsSet() ? FindCollectionRow(PinnedView->GetActiveCollection().GetValue()) : InvalidRowHandle;
		if (Storage->IsRowAvailable(CollectionRow))
		{
			TArray<RowHandle, TInlineAllocator<8>> LocationRows;
			NavigationTree->ForEachSelectedRow([this, &LocationRows](RowHandle Row)
			{
				if (!FindSourcesTreeCollection(*Storage, Row).IsSet())
				{
					LocationRows.Add(Row);
				}
			});
			for (const RowHandle Row : LocationRows)
			{
				NavigationTree->SetSelection(Row, /*bSelected=*/ false, ESelectInfo::Direct);
			}
			NavigationTree->SetSelection(CollectionRow, /*bSelected=*/ true, ESelectInfo::Direct);
			return;
		}
		// A click on a row of the tree keeps the clicked row selected while the view has no location yet
		if (PinnedView->GetActiveCollection().IsSet() || PinnedView->GetCurrentFolders().IsEmpty())
		{
			if (!bIsNavigatingFromTree)
			{
				NavigationTree->ClearSelection();
			}
			return;
		}

		const TArray<RowHandle>& CurrentFolders = PinnedView->GetCurrentFolders();
		const RowHandle RootLocation = PinnedView->GetRootLocation();
		const bool bShowAllFolder = PinnedView->ShowsAllFolder();
		// The parents of the current folders open once for each change of the folders or of their paths. A parent closed by the user
		// therefore stays closed when the rows of the tree change, a moved folder shows in its new parent, and a folder which a compile
		// replaces at the same path shows in the new row of its parent, which starts closed
		TArray<FString> CurrentFolderPaths;
		CurrentFolderPaths.Reserve(CurrentFolders.Num());
		for (const UE::Editor::DataStorage::RowHandle Folder : CurrentFolders)
		{
			CurrentFolderPaths.Add(PinnedView->GetItemPath(Folder));
		}
		// The names of a content source can be case-sensitive, and FString == is not
		const bool bExpandsParents = CurrentFolders != ParentsExpandedFolders
			|| !Algo::Compare(
				CurrentFolderPaths,
				ParentsExpandedFolderPaths,
				[](const FString& Path, const FString& OtherPath)
				{
					return Path.Equals(OtherPath, ESearchCase::CaseSensitive);
				});
		if (HasTreeRows())
		{
			ParentsExpandedFolders = CurrentFolders;
			ParentsExpandedFolderPaths = MoveTemp(CurrentFolderPaths);
		}
		// A selected favorite of a current location, or of an item in a current location, stays selected in place of the location. A click
		// on a favorite therefore keeps the favorite selected, and the shortcuts of the tree edit the item of the favorite
		auto FindFavoriteLocation = [this, &PinnedView](RowHandle Favorite)
		{
			const RowHandle Target = GetTargetRow(Favorite);
			return PinnedView->IsNavigableRow(Target) ? Target : PinnedView->GetParentRow(Target);
		};
		TArray<RowHandle> KeptFavorites;
		NavigationTree->ForEachSelectedRow([this, &CurrentFolders, &KeptFavorites, &FindFavoriteLocation](RowHandle SelectedRow)
		{
			if (SelectedRow != GetTargetRow(SelectedRow) && CurrentFolders.Contains(FindFavoriteLocation(SelectedRow)))
			{
				KeptFavorites.Add(SelectedRow);
			}
		});
		// SetSelection does not deselect the previous folder, which would then show as selected instead of as a parent
		NavigationTree->ClearSelection();
		for (const RowHandle Favorite : KeptFavorites)
		{
			NavigationTree->SetSelection(Favorite, /*bSelected=*/ true, ESelectInfo::Direct);
		}
		for (const RowHandle CurrentFolder : CurrentFolders)
		{
			// The view goes to each location of a path, and the tree selects the one row which it shows for them
			const RowHandle Folder = MergedLocations->ShownLocations.FindRef(CurrentFolder, CurrentFolder);
			// The root is in the tree only as the All folder
			const bool bHasSelectedFavorite = KeptFavorites.ContainsByPredicate([&FindFavoriteLocation, Folder](RowHandle Favorite) { return FindFavoriteLocation(Favorite) == Folder; });
			if ((Folder == RootLocation && !bShowAllFolder) || bHasSelectedFavorite)
			{
				continue;
			}
			const TArray<RowHandle> Path = PinnedView->BuildPathFromRoot(Folder);
			if (bExpandsParents && Path.Num() > (bShowAllFolder ? 1 : 2))
			{
				NavigationTree->ExpandWithParents(Path[Path.Num() - 2]);
			}
			NavigationTree->SetSelection(Folder, /*bSelected=*/ true, ESelectInfo::Direct);
		}
		// A click in the tree keeps the tree where it is, so a Ctrl+click on a far folder does not scroll back to the first folder. A
		// change of the rows of the tree keeps it where the user scrolled it, as it keeps the parents which the user closed
		if (bExpandsParents && !bIsNavigatingFromTree && (CurrentFolders[0] != RootLocation || bShowAllFolder))
		{
			NavigationTree->ScrollIntoView(MergedLocations->ShownLocations.FindRef(CurrentFolders[0], CurrentFolders[0]));
		}
	}

	FReply SContentSourceNavigationTree::OnKeyDown(const FGeometry& MyGeometry, const FKeyEvent& InKeyEvent)
	{
		if (CollectionCommands->ProcessCommandBindings(InKeyEvent))
		{
			return FReply::Handled();
		}
		EndItemRenameOfRemovedRow();
		// Runs the item commands only for a key press while the tree has the focus and no inline rename is open, as in the item list, so a key
		// press in the search box edits no item
		const bool bIsRenaming = NavigationTree && Storage->HasColumns<FContentBrowserInlineRenameColumn>(NavigationTree->GetWidgetRowHandle());
		if (NavigationTree && NavigationTree->AsWidget()->HasFocusedDescendants() && !bIsRenaming)
		{
			if (const TSharedPtr<SNavigableContentView> PinnedView = View.Pin())
			{
				PinnedView->AskItemEditsAgain();
			}
			if (ItemCommands->ProcessCommandBindings(InKeyEvent))
			{
				return FReply::Handled();
			}
		}
		return SCompoundWidget::OnKeyDown(MyGeometry, InKeyEvent);
	}

	FReply SContentSourceNavigationTree::OnPreviewMouseButtonDown(const FGeometry& MyGeometry, const FPointerEvent& MouseEvent)
	{
		// A row of NavigationTree starts its drag itself, so the tree knows its own drag only by the press which starts it
		bCanStartTreeDrag = MouseEvent.GetEffectingButton() == EKeys::LeftMouseButton;
		return SCompoundWidget::OnPreviewMouseButtonDown(MyGeometry, MouseEvent);
	}

	void SContentSourceNavigationTree::OnDragEnter(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
	{
		// Slate sends OnDragEnter to the widgets which start a drag before it sends any other drag event, wherever the cursor is, so the drag
		// of the tree leaves out the rows which the user cannot see before a drop target outside the tree reads it
		const TSharedPtr<UE::Editor::DataStorage::Widgets::FTedsDragDropOp> Operation = DragDropEvent.GetOperationAs<UE::Editor::DataStorage::Widgets::FTedsDragDropOp>();
		if (bCanStartTreeDrag && Operation)
		{
			RemoveRowsHiddenBySearch(*Operation);
		}
		bCanStartTreeDrag = false;
	}

	FReply SContentSourceNavigationTree::OnDragOver(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
	{
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		return PinnedView
			? ItemDropTarget.DragOver(*PinnedView, DragDropEvent, [this, &DragDropEvent]() { return FindDropLocation(DragDropEvent); })
			: FReply::Unhandled();
	}

	FReply SContentSourceNavigationTree::OnDrop(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent)
	{
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		return PinnedView
			? ItemDropTarget.Drop(SharedThis(this), *PinnedView, DragDropEvent, [this, &DragDropEvent]() { return FindDropLocation(DragDropEvent); })
			: FReply::Unhandled();
	}

	void SContentSourceNavigationTree::OnDragLeave(const FDragDropEvent& DragDropEvent)
	{
		ItemDropTarget.DragLeave(DragDropEvent);
	}

	UE::Editor::DataStorage::RowHandle SContentSourceNavigationTree::FindDropLocation(const FDragDropEvent& DragDropEvent)
	{
		if (!NavigationTree)
		{
			return UE::Editor::DataStorage::InvalidRowHandle;
		}
		const UE::Editor::DataStorage::RowHandle Target = GetTargetRow(ItemDropTarget.FindRowUnderDrag(*Storage, NavigationTree->GetWidgetRowHandle(), DragDropEvent));
		return IsSourcesRow(Target) ? UE::Editor::DataStorage::InvalidRowHandle : Target;
	}

	TArray<UE::Editor::DataStorage::RowHandle> SContentSourceNavigationTree::GetSelectedItemRows() const
	{
		TArray<UE::Editor::DataStorage::RowHandle> ItemRows;
		if (NavigationTree)
		{
			// The tree keeps the selection of a row which its search hides, and a key press or a menu must not edit an item which the user cannot see
			const TSet<UE::Editor::DataStorage::RowHandle> HiddenRows = FindSelectedRowsHiddenBySearch();
			TSet<UE::Editor::DataStorage::RowHandle> AddedRows;
			NavigationTree->ForEachSelectedRow([this, &ItemRows, &HiddenRows, &AddedRows](UE::Editor::DataStorage::RowHandle Row)
			{
				if (!NavigationTreeRows || HiddenRows.Contains(Row))
				{
					return;
				}
				const UE::Editor::DataStorage::RowHandle Target = GetTargetRow(Row);
				if (IsSourcesRow(Target) || !Storage->IsRowAvailable(Target))
				{
					return;
				}
				bool bIsAdded = false;
				AddedRows.Add(Target, &bIsAdded);
				if (!bIsAdded)
				{
					ItemRows.Add(Target);
				}
			});
		}
		return ItemRows;
	}

	void SContentSourceNavigationTree::RemoveRowsHiddenBySearch(UE::Editor::DataStorage::Widgets::FTedsDragDropOp& Operation) const
	{
		using namespace UE::Editor::DataStorage;

		if (!NavigationTree || !NavigationTreeRows)
		{
			return;
		}
		// A row of NavigationTree drags each selected tree row once. A press in the tree can start no drag, and a later drag from another
		// widget, such as the item list, then holds other rows
		TSet<RowHandle> SelectedRows;
		NavigationTree->ForEachSelectedRow([&SelectedRows](RowHandle Row)
		{
			SelectedRows.Add(Row);
		});
		const FRowHandleArrayView DraggedRows = Operation.GetRows();
		if (DraggedRows.Num() != SelectedRows.Num() || !Algo::AllOf(DraggedRows, [&SelectedRows](RowHandle Row) { return SelectedRows.Contains(Row); }))
		{
			return;
		}
		Operation.GetRowArray().Remove(FindSelectedRowsHiddenBySearch().Array());
	}

	TSet<UE::Editor::DataStorage::RowHandle> SContentSourceNavigationTree::FindSelectedRowsHiddenBySearch() const
	{
		using namespace UE::Editor::DataStorage;

		TSet<RowHandle> HiddenRows;
		if (!NavigationTree || !NavigationTreeRows)
		{
			return HiddenRows;
		}
		NavigationTree->ForEachSelectedRow([&HiddenRows](RowHandle Row)
		{
			HiddenRows.Add(Row);
		});
		// The rows of the tree are in no order of their handles, so one walk over them takes out the shown rows, which is faster than a search
		// of the rows for each selected row
		for (const RowHandle ShownRow : NavigationTreeRows->GetRows())
		{
			if (HiddenRows.IsEmpty())
			{
				break;
			}
			HiddenRows.Remove(ShownRow);
		}
		return HiddenRows;
	}

	void SContentSourceNavigationTree::BeginItemRename(UE::Editor::DataStorage::RowHandle ItemRow)
	{
		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		UE::Editor::DataStorage::RowHandle TreeRow = UE::Editor::DataStorage::InvalidRowHandle;
		if (NavigationTree)
		{
			NavigationTree->ForEachSelectedRow([this, ItemRow, &TreeRow](UE::Editor::DataStorage::RowHandle Row)
			{
				if (GetTargetRow(Row) == ItemRow)
				{
					TreeRow = Row;
				}
			});
		}
		// A refresh can replace the selected tree row while a right-click menu is open, and the menu then gives the new item row
		if (TreeRow == UE::Editor::DataStorage::InvalidRowHandle && NavigationTreeRows)
		{
			for (const UE::Editor::DataStorage::RowHandle Row : NavigationTreeRows->GetRows())
			{
				if (GetTargetRow(Row) == ItemRow)
				{
					TreeRow = Row;
					break;
				}
			}
		}
		if (!PinnedView || TreeRow == UE::Editor::DataStorage::InvalidRowHandle || !PinnedView->GetContentSource()->CanRenameItem(ItemRow, /*NewName=*/ nullptr))
		{
			return;
		}
		const TSharedRef<FNewItem> Item = MakeShared<FNewItem>();
		Item->DefaultName = PinnedView->GetItemName(ItemRow);
		Item->CurrentName = Item->DefaultName;
		Item->VerifyName = [WeakView = View, ItemRow](const FString& Name, FText& OutError)
		{
			const TSharedPtr<SNavigableContentView> CurrentView = WeakView.Pin();
			return CurrentView && TedsContentBrowser::Private::VerifyRenameName(*CurrentView, ItemRow, Name, OutError);
		};
		// Ends the inline rename before the rename runs, as in the item list
		Item->Commit = [WeakThis = TWeakPtr<SContentSourceNavigationTree>(SharedThis(this)), WeakView = View, ItemRow](const FString& Name)
		{
			if (const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin())
			{
				PinnedThis->EndItemRename();
			}
			if (const TSharedPtr<SNavigableContentView> CurrentView = WeakView.Pin())
			{
				TedsContentBrowser::Private::RenameItem(*CurrentView, ItemRow, Name);
			}
		};
		Item->Cancel = [WeakThis = TWeakPtr<SContentSourceNavigationTree>(SharedThis(this))]()
		{
			if (const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin())
			{
				PinnedThis->EndItemRename();
			}
		};
		// An open inline rename ends first, so its text box cannot commit once the new one replaces it
		EndItemRename();
		Storage->ChangeColumns(NavigationTree->GetWidgetRowHandle()).AddData(FContentBrowserInlineRenameColumn{ .Row = TreeRow, .ItemRow = ItemRow, .Item = Item }).Commit();
		NotifyInlineRenameChanged();
		// A selected row can be below a collapsed row, and only a visible row gets the inline rename, as for the rename of a collection
		NavigationTree->ExpandWithParents(HierarchyData->GetParent(*Storage, TreeRow));
		NavigationTree->ScrollIntoView(TreeRow);
	}

	TFunction<void(UE::Editor::DataStorage::RowHandle)> SContentSourceNavigationTree::MakeBeginItemRename()
	{
		return [WeakThis = TWeakPtr<SContentSourceNavigationTree>(SharedThis(this))](UE::Editor::DataStorage::RowHandle ItemRow)
		{
			if (const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin())
			{
				PinnedThis->BeginItemRename(ItemRow);
			}
		};
	}

	void SContentSourceNavigationTree::EndItemRenameOfRemovedRow()
	{
		// A refresh can remove the tree row or the item row of the inline rename with no commit and no cancel. It can also point a favorite
		// row at another item which has the same path key, and the inline rename then shows on the row of an item which it does not rename
		const FContentBrowserInlineRenameColumn* Rename = NavigationTree ? Storage->GetColumn<FContentBrowserInlineRenameColumn>(NavigationTree->GetWidgetRowHandle()) : nullptr;
		if (Rename && (!Storage->IsRowAvailable(Rename->Row) || !Storage->IsRowAvailable(Rename->ItemRow) || GetTargetRow(Rename->Row) != Rename->ItemRow))
		{
			EndItemRename();
		}
	}

	void SContentSourceNavigationTree::EndItemRename()
	{
		if (NavigationTree)
		{
			// The inline rename loses the focus when it goes, and bIsDone keeps that lost focus from a rename
			if (const FContentBrowserInlineRenameColumn* Column = Storage->GetColumn<FContentBrowserInlineRenameColumn>(NavigationTree->GetWidgetRowHandle()); Column && Column->Item)
			{
				Column->Item->bIsDone = true;
			}
			Storage->ChangeColumns(NavigationTree->GetWidgetRowHandle()).Remove<FContentBrowserInlineRenameColumn>().Commit();
			NotifyInlineRenameChanged();
		}
	}

	UE::Editor::DataStorage::RowHandle SContentSourceNavigationTree::FindRenamableCollectionRow() const
	{
		if (!NavigationTree)
		{
			return UE::Editor::DataStorage::InvalidRowHandle;
		}
		TArray<FCollectionRef, TInlineAllocator<2>> SelectedCollections;
		UE::Editor::DataStorage::RowHandle CollectionRow = UE::Editor::DataStorage::InvalidRowHandle;
		NavigationTree->ForEachSelectedRow([this, &SelectedCollections, &CollectionRow](UE::Editor::DataStorage::RowHandle Row)
		{
			if (const TOptional<FCollectionRef> Collection = FindSourcesTreeCollection(*Storage, Row))
			{
				SelectedCollections.Add(Collection.GetValue());
				CollectionRow = Row;
			}
		});
		const bool bIsOneChangeable = SelectedCollections.Num() == 1 && Collections::CanChangeCollection(SelectedCollections[0]);
		return bIsOneChangeable ? CollectionRow : UE::Editor::DataStorage::InvalidRowHandle;
	}

	void SContentSourceNavigationTree::UpdateCollectionRows()
	{
		using namespace UE::Editor::DataStorage;

		bCollectionRowsUpdateQueued = false;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		TArray<TSharedPtr<ICollectionContainer>> Containers;
		if (PinnedView)
		{
			FCollectionManagerModule::GetModule().Get().GetVisibleCollectionContainers(Containers);
		}
		bHasVisibleCollectionContainers = !Containers.IsEmpty();
		// A view with no hierarchy shows no tree, so it makes no collection row
		if (!PinnedView || !PinnedView->ShowsCollections() || !PinnedView->GetHierarchy().IsSet())
		{
			Containers.Reset();
		}

		const TArray<RowHandle> OldOrder = *CollectionOrder;
		using FCollectionRowKey = TTuple<const ICollectionContainer*, FName, ECollectionShareType::Type>;
		TMap<FCollectionRowKey, RowHandle> OldRows;
		TArray<RowHandle> OldParents;
		TArray<RowHandle> RowsToRemove;
		for (const RowHandle Row : OldOrder)
		{
			const FSourcesTreeCollectionColumn* Collection = Storage->GetColumn<FSourcesTreeCollectionColumn>(Row);
			OldParents.Add(Collection ? Collection->ParentRow : InvalidRowHandle);
			// The row of a new collection stays while the user names it, and has no collection to match
			if (Collection && Collection->NewCollection)
			{
				if (Row != NewCollectionRow)
				{
					RowsToRemove.Add(Row);
				}
			}
			else if (Collection)
			{
				OldRows.Add(FCollectionRowKey(Collection->Container.Get(), Collection->Name, Collection->ShareType), Row);
			}
			else
			{
				RowsToRemove.Add(Row);
			}
		}
		// The revision control state of the file of a new collection row, as in SCollectionView, as the state cache can have no state for it
		TArray<FCollectionRef> CollectionsToRefresh;
		// Reuses the row of a collection which still exists, else adds a row
		auto FindOrAddCollectionRow = [this, &OldRows, &CollectionsToRefresh](const TSharedPtr<ICollectionContainer>& Container, FName Name, ECollectionShareType::Type ShareType)
		{
			RowHandle Row = InvalidRowHandle;
			if (OldRows.RemoveAndCopyValue(FCollectionRowKey(Container.Get(), Name, ShareType), Row))
			{
				return Row;
			}
			Row = AddCollectionRow(FSourcesTreeCollectionColumn{ .Container = Container, .Name = Name, .ShareType = ShareType });
			if (Row != InvalidRowHandle && !Name.IsNone())
			{
				CollectionsToRefresh.Emplace(Container, Name, ShareType);
			}
			return Row;
		};

		CollectionOrder->Reset();
		FSourcesTreeCollectionColumn* NewCollectionColumn = Storage->IsRowAvailable(NewCollectionRow) ? Storage->GetColumn<FSourcesTreeCollectionColumn>(NewCollectionRow) : nullptr;
		bool bIsNewCollectionShown = false;
		// A heading for each container while there are several, as the areas of SContentBrowser
		const bool bShowsContainerHeadings = Containers.Num() > 1;
		for (const TSharedPtr<ICollectionContainer>& Container : Containers)
		{
			const RowHandle ContainerRow = bShowsContainerHeadings ? FindOrAddCollectionRow(Container, NAME_None, ECollectionShareType::CST_All) : InvalidRowHandle;
			if (ContainerRow != InvalidRowHandle)
			{
				CollectionOrder->Add(ContainerRow);
			}
			// A new collection shows first below its parent while the user names it
			const bool bHasNewCollection = NewCollectionColumn && NewCollectionColumn->NewCollection && NewCollectionColumn->Container == Container;
			if (bHasNewCollection)
			{
				CollectionOrder->Add(NewCollectionRow);
				bIsNewCollectionShown = true;
			}
			TMap<FCollectionNameType, RowHandle> RowsByCollection;
			for (const FCollectionNameType& Collection : Collections::GetShownCollections(*Container))
			{
				const RowHandle Row = FindOrAddCollectionRow(Container, Collection.Name, Collection.Type);
				if (Row != InvalidRowHandle)
				{
					RowsByCollection.Add(Collection, Row);
					CollectionOrder->Add(Row);
				}
			}
			// The parents are set once each collection has its row, because a parent can sort after its child. Two collections which are
			// the parents of each other, in files edited by hand, reach no heading and show in no row, as in SCollectionView, which lists
			// the collections from the top level down
			for (const TPair<FCollectionNameType, RowHandle>& CollectionRow : RowsByCollection)
			{
				const TOptional<FCollectionNameType> Parent = Container->GetParentCollection(CollectionRow.Key.Name, CollectionRow.Key.Type);
				const RowHandle* ParentRow = Parent.IsSet() ? RowsByCollection.Find(Parent.GetValue()) : nullptr;
				if (FSourcesTreeCollectionColumn* Column = Storage->GetColumn<FSourcesTreeCollectionColumn>(CollectionRow.Value))
				{
					Column->ParentRow = ParentRow ? *ParentRow : ContainerRow;
				}
			}
			if (bHasNewCollection)
			{
				const TOptional<FCollectionNameType>& Parent = NewCollectionColumn->NewCollection->ParentCollection;
				const RowHandle* ParentRow = Parent.IsSet() ? RowsByCollection.Find(Parent.GetValue()) : nullptr;
				NewCollectionColumn->ParentRow = ParentRow ? *ParentRow : ContainerRow;
			}
		}
		// The new collection goes when the view stops showing its container
		if (NewCollectionRow != InvalidRowHandle && !bIsNewCollectionShown)
		{
			RowsToRemove.Add(NewCollectionRow);
			NewCollectionRow = InvalidRowHandle;
		}
		for (int32 Index = 0; Index < CollectionOrder->Num(); ++Index)
		{
			const RowHandle Row = (*CollectionOrder)[Index];
			if (FSourcesTreeCollectionColumn* Column = Storage->GetColumn<FSourcesTreeCollectionColumn>(Row))
			{
				Column->Order = Index;
				// The heading of a container has the default color. GetColor gives a new collection the default color too, as its container
				// has no color for it
				Column->Color = Column->Name.IsNone() ? FLinearColor::White : Collections::GetColor(FCollectionRef(Column->Container, Column->Name, Column->ShareType));
			}
		}
		for (const TPair<FCollectionRowKey, RowHandle>& OldRow : OldRows)
		{
			RowsToRemove.Add(OldRow.Value);
		}
		for (const RowHandle Row : RowsToRemove)
		{
			if (Storage->IsRowAvailable(Row))
			{
				Storage->RemoveRow(Row);
			}
		}
		UpdateCollectionStatuses();
		Collections::QueueStatusUpdate(CollectionsToRefresh);

		bool bIsOrderOrParentChanged = OldOrder != *CollectionOrder;
		for (int32 Index = 0; Index < OldOrder.Num() && !bIsOrderOrParentChanged; ++Index)
		{
			const FSourcesTreeCollectionColumn* Collection = Storage->GetColumn<FSourcesTreeCollectionColumn>(OldOrder[Index]);
			bIsOrderOrParentChanged = !Collection || Collection->ParentRow != OldParents[Index];
		}
		if (!bIsOrderOrParentChanged)
		{
			return;
		}
		FRowHandleArray& Rows = CollectionRowsNode->GetMutableRows();
		Rows.Reset();
		for (const RowHandle Row : *CollectionOrder)
		{
			Rows.Add(Row);
		}
		// The same rows with a new order or a new parent, as after a rename, also build the tree again
		CollectionRowsNode->MarkDirty();
	}

	void SContentSourceNavigationTree::OnCollectionContainersChanged(const TSharedRef<ICollectionContainer>& ChangedContainer)
	{
		UnbindCollectionContainerEvents();
		BindCollectionContainerEvents();
		// The rename of a collection reads the revision control state of its container, which a new container does not have yet
		Collections::QueueContainerStatusUpdate();
		UpdateCollectionRows();
		UpdateSectionRows();
	}

	void SContentSourceNavigationTree::UpdateCollectionStatuses()
	{
		bCollectionStatusUpdateQueued = false;
		for (const UE::Editor::DataStorage::RowHandle Row : *CollectionOrder)
		{
			const TOptional<FCollectionRef> Collection = FindSourcesTreeCollection(*Storage, Row);
			if (FSourcesTreeCollectionColumn* Column = Collection.IsSet() ? Storage->GetColumn<FSourcesTreeCollectionColumn>(Row) : nullptr)
			{
				Column->StatusWarning = Collections::GetStatusWarning(Collections::GetStatus(Collection.GetValue()));
			}
		}
	}

	void SContentSourceNavigationTree::UpdateCollectionStatusesOnNextTick()
	{
		bCollectionStatusUpdateQueued = true;
	}

	void SContentSourceNavigationTree::BindSourceControlStateChanged(ISourceControlProvider& Provider)
	{
		SourceControlStateChangedHandle = Provider.RegisterSourceControlStateChanged_Handle(FSourceControlStateChanged::FDelegate::CreateSP(this, &SContentSourceNavigationTree::UpdateCollectionStatusesOnNextTick));
	}

	void SContentSourceNavigationTree::OnSourceControlProviderChanged(ISourceControlProvider& OldProvider, ISourceControlProvider& NewProvider)
	{
		OldProvider.UnregisterSourceControlStateChanged_Handle(SourceControlStateChangedHandle);
		BindSourceControlStateChanged(NewProvider);
		UpdateCollectionStatuses();
		// The new provider has no state for the files of the collections yet, so it reads them, as in SCollectionView
		TArray<FCollectionRef> CollectionsToRefresh;
		for (const UE::Editor::DataStorage::RowHandle Row : *CollectionOrder)
		{
			if (const TOptional<FCollectionRef> Collection = FindSourcesTreeCollection(*Storage, Row))
			{
				CollectionsToRefresh.Add(Collection.GetValue());
			}
		}
		Collections::QueueStatusUpdate(CollectionsToRefresh);
		Collections::QueueContainerStatusUpdate();
	}

	void SContentSourceNavigationTree::BindCollectionContainerEvents()
	{
		FCollectionManagerModule::GetModule().Get().GetCollectionContainers(BoundCollectionContainers);
		for (const TSharedPtr<ICollectionContainer>& Container : BoundCollectionContainers)
		{
			Container->OnIsHiddenChanged().AddSPLambda(this, [this](ICollectionContainer&, bool bIsHidden)
			{
				// QueueContainerStatusUpdate skips the hidden containers, so a shown container gets its state now
				if (!bIsHidden)
				{
					Collections::QueueContainerStatusUpdate();
				}
				UpdateCollectionRows();
				UpdateSectionRows();
			});
			// A sync or a save creates, deletes, updates or moves many collections in one frame, so Tick updates the rows once. An updated
			// collection file can have a new parent
			auto QueueRowsUpdate = [this]()
			{
				bCollectionRowsUpdateQueued = true;
			};
			Container->OnCollectionCreated().AddSPLambda(this, [QueueRowsUpdate](ICollectionContainer&, const FCollectionNameType&) { QueueRowsUpdate(); });
			Container->OnCollectionDestroyed().AddSPLambda(this, [QueueRowsUpdate](ICollectionContainer&, const FCollectionNameType&) { QueueRowsUpdate(); });
			Container->OnCollectionUpdated().AddSPLambda(this, [QueueRowsUpdate](ICollectionContainer&, const FCollectionNameType&) { QueueRowsUpdate(); });
			Container->OnCollectionReparented().AddSPLambda(this,
				[QueueRowsUpdate](ICollectionContainer&, const FCollectionNameType&, const TOptional<FCollectionNameType>&, const TOptional<FCollectionNameType>&)
				{
					QueueRowsUpdate();
				});
			// A change of the items saves the collection file, which changes its revision control status, as in SCollectionView
			auto RefreshStatus = [this](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection)
			{
				Collections::QueueStatusUpdate({ FCollectionRef(ChangedContainer.AsShared(), Collection) });
				UpdateCollectionStatusesOnNextTick();
			};
			Container->OnAssetsAddedToCollection().AddSPLambda(this, [RefreshStatus](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection, TConstArrayView<FSoftObjectPath>)
			{
				RefreshStatus(ChangedContainer, Collection);
			});
			Container->OnAssetsRemovedFromCollection().AddSPLambda(this, [RefreshStatus](ICollectionContainer& ChangedContainer, const FCollectionNameType& Collection, TConstArrayView<FSoftObjectPath>)
			{
				RefreshStatus(ChangedContainer, Collection);
			});
			// The row of a renamed collection takes the new name, so the tree keeps its expansion and its selection
			Container->OnCollectionRenamed().AddSPLambda(this,
				[this](ICollectionContainer& RenamedContainer, const FCollectionNameType& OldCollection, const FCollectionNameType& NewCollection)
				{
					for (const UE::Editor::DataStorage::RowHandle Row : *CollectionOrder)
					{
						FSourcesTreeCollectionColumn* Collection = Storage->GetColumn<FSourcesTreeCollectionColumn>(Row);
						if (Collection && !Collection->NewCollection && Collection->Container.Get() == &RenamedContainer
							&& Collection->Name == OldCollection.Name && Collection->ShareType == OldCollection.Type)
						{
							Collection->Name = NewCollection.Name;
							Collection->ShareType = NewCollection.Type;
							break;
						}
					}
					// A new child collection keeps its parent under the new name, so its commit creates it below that parent
					FSourcesTreeCollectionColumn* NewColumn = Storage->IsRowAvailable(NewCollectionRow) ? Storage->GetColumn<FSourcesTreeCollectionColumn>(NewCollectionRow) : nullptr;
					if (NewColumn && NewColumn->NewCollection && NewColumn->Container.Get() == &RenamedContainer
						&& NewColumn->NewCollection->ParentCollection.IsSet() && NewColumn->NewCollection->ParentCollection.GetValue() == OldCollection)
					{
						Collections::FNewCollection RenamedParent = *NewColumn->NewCollection;
						RenamedParent.ParentCollection = NewCollection;
						NewColumn->NewCollection = MakeShared<const Collections::FNewCollection>(MoveTemp(RenamedParent));
					}
					UpdateCollectionRows();
					// The search of the tree tests the new name, and the active collection selects its row again
					CollectionRowsNode->MarkDirty();
					SelectCurrentFoldersInTree();
				});
		}
	}

	void SContentSourceNavigationTree::UnbindCollectionContainerEvents()
	{
		for (const TSharedPtr<ICollectionContainer>& Container : BoundCollectionContainers)
		{
			Container->OnIsHiddenChanged().RemoveAll(this);
			Container->OnCollectionCreated().RemoveAll(this);
			Container->OnCollectionDestroyed().RemoveAll(this);
			Container->OnCollectionUpdated().RemoveAll(this);
			Container->OnCollectionReparented().RemoveAll(this);
			Container->OnCollectionRenamed().RemoveAll(this);
			Container->OnAssetsAddedToCollection().RemoveAll(this);
			Container->OnAssetsRemovedFromCollection().RemoveAll(this);
		}
		BoundCollectionContainers.Reset();
	}

	UE::Editor::DataStorage::RowHandle SContentSourceNavigationTree::FindCollectionRow(const FCollectionRef& Collection) const
	{
		for (const UE::Editor::DataStorage::RowHandle Row : *CollectionOrder)
		{
			const TOptional<FCollectionRef> RowCollection = FindSourcesTreeCollection(*Storage, Row);
			if (RowCollection.IsSet() && RowCollection.GetValue() == Collection)
			{
				return Row;
			}
		}
		return UE::Editor::DataStorage::InvalidRowHandle;
	}

	UE::Editor::DataStorage::RowHandle SContentSourceNavigationTree::AddCollectionRow(FSourcesTreeCollectionColumn&& Collection)
	{
		using namespace UE::Editor::DataStorage;

		const TableHandle Table = Storage->FindTable(UNavigationTreeRowWidgetFactory::CollectionTableName);
		if (Table == InvalidTableHandle)
		{
			return InvalidRowHandle;
		}
		const RowHandle Row = Storage->AddRow(Table);
		Collection.OnRenameRequested = MakeShared<FOnCollectionRenameRequested>();
		Collection.OnNameCommitted = MakeShared<FOnCollectionNameCommitted>(FOnCollectionNameCommitted::CreateSPLambda(this,
			[this, Row](const FText& Name, ETextCommit::Type CommitType)
			{
				CommitCollectionName(Row, Name, CommitType);
			}));
		Storage->ChangeColumns(Row).AddData(MoveTemp(Collection)).Commit();
		return Row;
	}

	void SContentSourceNavigationTree::RequestCollectionRename(UE::Editor::DataStorage::RowHandle Row)
	{
		PendingRenameRow = Row;
		ScrollToPendingRenameRow();
	}

	void SContentSourceNavigationTree::ScrollToPendingRenameRow()
	{
		if (!Storage->IsRowAvailable(PendingRenameRow))
		{
			PendingRenameRow = UE::Editor::DataStorage::InvalidRowHandle;
			return;
		}
		if (NavigationTree && HierarchyData && NavigationTreeRows && NavigationTreeRows->GetRows().Contains(PendingRenameRow))
		{
			NavigationTree->ExpandWithParents(HierarchyData->GetParent(*Storage, PendingRenameRow));
			NavigationTree->ScrollIntoView(PendingRenameRow);
		}
	}

	void SContentSourceNavigationTree::OnTreeRowScrolledIntoView(UE::Editor::DataStorage::RowHandle Row)
	{
		if (Row != PendingRenameRow)
		{
			return;
		}
		const FSourcesTreeCollectionColumn* Collection = Storage->IsRowAvailable(Row) ? Storage->GetColumn<FSourcesTreeCollectionColumn>(Row) : nullptr;
		const TSharedPtr<FOnCollectionRenameRequested> OnRenameRequested = Collection ? Collection->OnRenameRequested : nullptr;
		const bool bIsRenaming = OnRenameRequested && OnRenameRequested->IsBound() && OnRenameRequested->Execute();
		// The rename cannot start while a widget has the mouse capture, so the tree scrolls to the row again, which calls this on the next
		// frame
		if (!bIsRenaming && FSlateApplication::Get().HasAnyMouseCaptor() && NavigationTree)
		{
			NavigationTree->ScrollIntoView(Row);
			return;
		}
		PendingRenameRow = UE::Editor::DataStorage::InvalidRowHandle;
		// A new collection which the user cannot name goes, such as a shared collection after a loss of revision control
		if (!bIsRenaming && Row == NewCollectionRow)
		{
			NewCollectionRow = UE::Editor::DataStorage::InvalidRowHandle;
			bCollectionRowsUpdateQueued = true;
		}
	}

	void SContentSourceNavigationTree::ShowNewCollection(const Collections::FNewCollection& NewCollection)
	{
		if (!NewCollection.Container)
		{
			return;
		}
		// The new collection replaces a created collection which waits for its row
		CreatedCollection.Reset();
		// The new row replaces the row of an earlier new collection, which UpdateCollectionRows removes
		NewCollectionRow = AddCollectionRow(FSourcesTreeCollectionColumn{
			.Container = NewCollection.Container,
			.Name = NewCollection.DefaultName,
			.ShareType = NewCollection.ShareType,
			.NewCollection = MakeShared<const Collections::FNewCollection>(NewCollection) });
		ClearSearchWhichHides(NewCollection.DefaultName.ToString());
		UpdateCollectionRows();
		RequestCollectionRename(NewCollectionRow);
	}

	void SContentSourceNavigationTree::CommitCollectionName(UE::Editor::DataStorage::RowHandle Row, const FText& Name, ETextCommit::Type CommitType)
	{
		const FSourcesTreeCollectionColumn* Collection = Storage->IsRowAvailable(Row) ? Storage->GetColumn<FSourcesTreeCollectionColumn>(Row) : nullptr;
		if (!Collection)
		{
			return;
		}
		// Escape cancels the name. While the name is selected, the first Escape only clears the selection, as in SCollectionTreeItem, which
		// uses the same SInlineEditableTextBlock
		const bool bIsCanceled = CommitType == ETextCommit::OnCleared;
		const FString NewName = Name.ToString();
		if (const TSharedPtr<const Collections::FNewCollection> NewCollection = Collection->NewCollection)
		{
			// The collection gets its own row once created, so the next update of the rows removes the row of the new collection
			if (Row == NewCollectionRow)
			{
				NewCollectionRow = UE::Editor::DataStorage::InvalidRowHandle;
			}
			bCollectionRowsUpdateQueued = true;
			CreatedCollection = bIsCanceled ? TOptional<FCollectionRef>() : Collections::CreateCollection(*NewCollection, FName(NewName));
			if (CreatedCollection.IsSet())
			{
				ClearSearchWhichHides(NewName);
			}
			return;
		}
		const TOptional<FCollectionRef> RenamedCollection = FindSourcesTreeCollection(*Storage, Row);
		if (!bIsCanceled && RenamedCollection.IsSet() && Collections::RenameCollection(RenamedCollection.GetValue(), NewName))
		{
			ClearSearchWhichHides(NewName);
		}
	}

	void SContentSourceNavigationTree::OpenCreatedCollection()
	{
		using namespace UE::Editor::DataStorage;

		const TSharedPtr<SNavigableContentView> PinnedView = View.Pin();
		if (!CreatedCollection.IsSet() || !PinnedView || !NavigationTree || !HierarchyData || !NavigationTreeRows || bCollectionRowsUpdateQueued)
		{
			return;
		}
		const RowHandle Row = FindCollectionRow(CreatedCollection.GetValue());
		// A collection which the tree does not show stays closed, such as a collection of a container which the view no longer shows
		if (Row == InvalidRowHandle)
		{
			CreatedCollection.Reset();
			return;
		}
		// OnNavigableRowsChanged calls this again once the tree has the row
		if (!NavigationTreeRows->GetRows().Contains(Row))
		{
			return;
		}
		const FCollectionRef Collection = CreatedCollection.GetValue();
		CreatedCollection.Reset();
		PinnedView->SetActiveCollection(Collection);
		NavigationTree->ExpandWithParents(HierarchyData->GetParent(*Storage, Row));
		NavigationTree->ScrollIntoView(Row);
	}

	void SContentSourceNavigationTree::ClearSearchWhichHides(const FString& CollectionName)
	{
		// As SCollectionView, so the new or renamed collection stays in sight
		if (!SearchText.IsEmpty() && !CollectionName.Contains(SearchText) && SearchBox)
		{
			SearchBox->SetText(FText::GetEmpty());
			SetSearchText(FString());
		}
	}

	TSharedRef<SWidget> SContentSourceNavigationTree::MakeAddCollectionMenu() const
	{
		FMenuBuilder MenuBuilder(/*bInShouldCloseWindowAfterMenuSelection=*/ true, /*InCommandList=*/ nullptr);
		const TWeakPtr<SContentSourceNavigationTree> WeakThis = ConstCastSharedRef<SContentSourceNavigationTree>(SharedThis(this));
		const Collections::FNewCollectionCallback OnNewCollectionPicked = [WeakThis](const Collections::FNewCollection& NewCollection)
		{
			if (const TSharedPtr<SContentSourceNavigationTree> PinnedThis = WeakThis.Pin())
			{
				PinnedThis->ShowNewCollection(NewCollection);
			}
		};
		TArray<TSharedPtr<ICollectionContainer>> Containers;
		FCollectionManagerModule::GetModule().Get().GetVisibleCollectionContainers(Containers);
		// With no container which the user can change, the menu is empty. SContentBrowser hides its add button then, but the heading
		// builds its add button once, with the heading row
		Containers.RemoveAll([](const TSharedPtr<ICollectionContainer>& Container)
		{
			return Container->IsReadOnly(ECollectionShareType::CST_All);
		});
		if (Containers.Num() == 1)
		{
			Collections::AddNewCollectionEntries(MenuBuilder, Containers[0].ToSharedRef(), ECollectionStorageMode::Static, OnNewCollectionPicked);
			return MenuBuilder.MakeWidget();
		}
		// A submenu for each container, as each area of SContentBrowser has its own add button
		for (const TSharedPtr<ICollectionContainer>& Container : Containers)
		{
			MenuBuilder.AddSubMenu(
				Container->GetCollectionSource()->GetTitle(),
				FText::GetEmpty(),
				FNewMenuDelegate::CreateLambda([Container = Container.ToSharedRef(), OnNewCollectionPicked](FMenuBuilder& SubMenu)
				{
					Collections::AddNewCollectionEntries(SubMenu, Container, ECollectionStorageMode::Static, OnNewCollectionPicked);
				}));
		}
		return MenuBuilder.MakeWidget();
	}
}

#undef LOCTEXT_NAMESPACE
