// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "NavigationTreeDrop.h"

#include "Algo/AllOf.h"
#include "Algo/AnyOf.h"
#include "ContentSourceCollections.h"
#include "DataStorage/Features.h"
#include "DragAndDrop/DropOperationSystem.h"
#include "DragAndDrop/TedsDragDropOp.h"
#include "DragAndDrop/Widgets/WidgetDropHandler.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Framework/Application/SlateApplication.h"
#include "ICollectionContainer.h"
#include "NavigationTreeRowWidget.h"
#include "TedsOperationInput.h"
#include "TedsTableViewerWidgetColumns.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/STedsHierarchyViewer.h"

namespace TedsContentBrowser::Private
{
	/**
	 * The drop of collections dragged in the navigation tree, as in SCollectionView: a drop on a collection makes them its children, and a
	 * drop on the Collections heading, on the heading of a container or below the rows moves them to the top level. During the drag,
	 * FNavigationTreeDropTargetColumn names the row changed by a drop
	 */
	class FCollectionReparentDropHandler final : public UE::Editor::FWidgetDropHandler
	{
	public:
		FCollectionReparentDropHandler(UE::Editor::DataStorage::RowHandle InCollectionsHeadingRow, TWeakPtr<UE::Editor::DataStorage::SHierarchyViewer> InTree,
			TFunction<TSet<UE::Editor::DataStorage::RowHandle>()> InFindHiddenRows)
			: FWidgetDropHandler(nullptr)
			, CollectionsHeadingRow(InCollectionsHeadingRow)
			, Tree(MoveTemp(InTree))
			, FindHiddenRows(MoveTemp(InFindHiddenRows))
		{
		}

		// A new tree, such as after a change of the root, destroys this handler during a drag with no drag leave
		virtual ~FCollectionReparentDropHandler() override
		{
			const TSharedPtr<FDragDropOperation> Operation = FSlateApplication::IsInitialized() ? FSlateApplication::Get().GetDragDroppingContent() : nullptr;
			const bool bOwnsDragFeedback = Operation && CurrentOperation == Operation.Get();
			StopCurrentOperation();
			// As the drag leave of FWidgetDropHandler, so the drag stops showing the feedback of this tree
			if (bOwnsDragFeedback)
			{
				UpdateOperationDecorator(*Operation, {});
			}
		}

		virtual FReply OnDrop(const FGeometry& Geometry, const FDragDropEvent& InputEvent) override
		{
			const FReply Reply = FWidgetDropHandler::OnDrop(Geometry, InputEvent);
			// FWidgetDropHandler stops only a drop which it runs, and no drag leave follows a drop, so a refused drop would keep its
			// input rows until the next drag
			StopCurrentOperation();
			return Reply;
		}

	protected:
		virtual TOptional<FDropResult> Start(UE::Editor::DataStorage::ICoreProvider& InStorage, UDropOperationSystem& DropSystem,
			const FGeometry& Geometry, const FDragDropEvent& InputEvent, FDragDropOperation& Operation) override
		{
			using namespace UE::Editor::DataStorage;

			if (CurrentOperation)
			{
				Stop(InStorage, DropSystem);
			}
			CurrentOperation = &Operation;
			// A drag of rows other than collections gets no drop. The rows are tested before PrepareInput, which adds an input row for each
			// dragged row, such as for each asset of a large drag out of the view
			const FRowHandleArrayView OperationRows = Operation.IsOfType<Widgets::FTedsDragDropOp>()
				? static_cast<const Widgets::FTedsDragDropOp&>(Operation).GetRows() : FRowHandleArrayView();
			auto IsCollection = [&InStorage](RowHandle DraggedRow)
			{
				return FindSourcesTreeCollection(InStorage, DraggedRow).IsSet();
			};
			// A drag with no collection, such as a large drag of assets, ends before the search of the hidden rows
			if (!Algo::AnyOf(OperationRows, IsCollection))
			{
				Stop(InStorage, DropSystem);
				return {};
			}
			// The tree keeps the selection of a row which its search hides, and a row of the tree drags each selected row, so the drop leaves
			// out the rows which the user cannot see, also a hidden row which is no collection. The tree removes them from the drag only after
			// this Start, as Slate sends OnDragEnter to the tree after its children
			const TSet<RowHandle> HiddenRows = FindHiddenRows ? FindHiddenRows() : TSet<RowHandle>();
			TArray<RowHandle> ShownRows;
			for (const RowHandle Row : OperationRows)
			{
				if (!HiddenRows.Contains(Row))
				{
					ShownRows.Add(Row);
				}
			}
			if (ShownRows.IsEmpty() || !Algo::AllOf(ShownRows, IsCollection)
				|| !PrepareInput(InStorage, DropSystem, FRowHandleArrayView(ShownRows, FRowHandleArrayView::EFlags::None)))
			{
				Stop(InStorage, DropSystem);
				return {};
			}
			(void)UpdateParameters(InStorage, Geometry, InputEvent);
			return ResetOperations(InStorage, DropSystem);
		}

		virtual EUpdateParameters UpdateParameters(UE::Editor::DataStorage::ICoreProvider& InStorage, const FGeometry& Geometry,
			const FDragDropEvent& InputEvent) override
		{
			UE::Editor::DataStorage::RowHandle NewTargetRow = UE::Editor::DataStorage::InvalidRowHandle;
			const TSharedPtr<UE::Editor::DataStorage::SHierarchyViewer> PinnedTree = Tree.Pin();
			const UE::Editor::DataStorage::FTableViewerDropInfoColumn* DropInfo = PinnedTree
				? InStorage.GetColumn<UE::Editor::DataStorage::FTableViewerDropInfoColumn>(PinnedTree->GetWidgetRowHandle()) : nullptr;
			if (DropInfo)
			{
				NewTargetRow = DropInfo->DropTarget;
			}
			const bool bIsTargetChanged = NewTargetRow != TargetRow;
			TargetRow = NewTargetRow;
			// A change of the collections during the drag, such as a revision control sync, can make the drop on the same row valid or not
			const bool bIsValidityChanged = FindDropError(InStorage).IsSet() == bIsValidDrop;
			return bIsTargetChanged || bIsValidityChanged ? EUpdateParameters::ResetOperations : EUpdateParameters::NoChanges;
		}

		virtual void Stop(UE::Editor::DataStorage::ICoreProvider& InStorage, UDropOperationSystem& DropSystem) override
		{
			TargetRow = UE::Editor::DataStorage::InvalidRowHandle;
			// SHierarchyViewer removes its drop column at the end of a drag in the same way
			if (const TSharedPtr<UE::Editor::DataStorage::SHierarchyViewer> PinnedTree = Tree.Pin())
			{
				InStorage.ChangeColumns(PinnedTree->GetWidgetRowHandle()).Remove<FNavigationTreeDropTargetColumn>().Commit();
			}
			FWidgetDropHandler::Stop(InStorage, DropSystem);
		}

		virtual FDropResult ResetOperations(UE::Editor::DataStorage::ICoreProvider& InStorage, UDropOperationSystem& DropSystem) override
		{
			const TOptional<FText> Error = FindDropError(InStorage);
			bIsValidDrop = !Error.IsSet();
			// A drop moved to the top level marks the Collections heading, or the heading of the container of the drop
			UE::Editor::DataStorage::RowHandle DropTargetRow = UE::Editor::DataStorage::InvalidRowHandle;
			if (bIsValidDrop)
			{
				DropTargetRow = InStorage.HasColumns<FSourcesTreeCollectionColumn>(TargetRow) ? TargetRow : CollectionsHeadingRow;
			}
			SetDropTargetRow(InStorage, DropTargetRow);
			return { bIsValidDrop, Error.Get(FText::GetEmpty()) };
		}

		virtual int32 ExecuteDrop(UE::Editor::DataStorage::ICoreProvider& InStorage, UDropOperationSystem& DropSystem,
			UE::Editor::DataStorage::FRowHandleArrayView Input) override
		{
			const TOptional<FDropParent> Parent = FindDropParent(InStorage);
			if (!Parent.IsSet() || FindDropError(InStorage).IsSet())
			{
				return 0;
			}
			int32 NumMoved = 0;
			for (const UE::Editor::DataStorage::RowHandle InputRow : Input)
			{
				const TOptional<FCollectionRef> Collection = FindDraggedCollection(InStorage, InputRow);
				if (Collection.IsSet() && Collections::ReparentCollection(Collection.GetValue(), Parent->Collection))
				{
					++NumMoved;
				}
			}
			// The new parent opens to show its new children, as in SCollectionView
			const TSharedPtr<UE::Editor::DataStorage::SHierarchyViewer> PinnedTree = Tree.Pin();
			if (PinnedTree && Parent->Collection.IsSet())
			{
				PinnedTree->SetRowExpansion(TargetRow, true);
			}
			return NumMoved;
		}

	private:
		// Stops the current drag, which removes its input rows, as FWidgetDropHandler removes them only in Stop
		void StopCurrentOperation()
		{
			UE::Editor::DataStorage::ICoreProvider* DropStorage = UE::Editor::DataStorage::GetMutableDataStorageFeature<UE::Editor::DataStorage::ICoreProvider>(
				UE::Editor::DataStorage::StorageFeatureName);
			UDropOperationSystem* DropSystem = DropStorage ? DropStorage->FindFactory<UDropOperationSystem>() : nullptr;
			if (CurrentOperation && DropSystem)
			{
				Stop(*DropStorage, *DropSystem);
			}
		}

		// The new place of the dropped collections: below Collection of Container, or at the top level of Container when Collection is
		// unset. A null Container keeps each collection in its own container
		struct FDropParent
		{
			TSharedPtr<ICollectionContainer> Container;
			TOptional<FCollectionNameType> Collection;
		};

		void SetDropTargetRow(UE::Editor::DataStorage::ICoreProvider& InStorage, UE::Editor::DataStorage::RowHandle DropTargetRow) const
		{
			if (const TSharedPtr<UE::Editor::DataStorage::SHierarchyViewer> PinnedTree = Tree.Pin())
			{
				InStorage.ChangeColumns(PinnedTree->GetWidgetRowHandle()).AddData(FNavigationTreeDropTargetColumn{ .Row = DropTargetRow }).Commit();
			}
		}

		// Returns the collection of the tree row dragged as InputRow
		static TOptional<FCollectionRef> FindDraggedCollection(const UE::Editor::DataStorage::ICoreProvider& InStorage, UE::Editor::DataStorage::RowHandle InputRow)
		{
			return FindSourcesTreeCollection(InStorage, UE::Editor::DataStorage::Operations::Utilities::GetSourceRow(InStorage, InputRow));
		}

		// Returns the new place of the collections dropped on TargetRow, or unset for a row which takes no collection
		TOptional<FDropParent> FindDropParent(const UE::Editor::DataStorage::ICoreProvider& InStorage) const
		{
			if (TargetRow == UE::Editor::DataStorage::InvalidRowHandle)
			{
				return FDropParent();
			}
			if (!InStorage.IsRowAvailable(TargetRow))
			{
				return {};
			}
			if (const FSourcesTreeCollectionColumn* Column = InStorage.GetColumn<FSourcesTreeCollectionColumn>(TargetRow))
			{
				// A collection not created yet cannot be a parent
				if (Column->NewCollection)
				{
					return {};
				}
				FDropParent Parent{ .Container = Column->Container };
				// A row with no collection name is the heading of its container
				if (!Column->Name.IsNone())
				{
					Parent.Collection = FCollectionNameType(Column->Name, Column->ShareType);
				}
				return Parent;
			}
			if (TargetRow == CollectionsHeadingRow)
			{
				return FDropParent();
			}
			return {};
		}

		// Returns the error which stops the drop of the dragged collections on TargetRow, or unset when they can move
		TOptional<FText> FindDropError(const UE::Editor::DataStorage::ICoreProvider& InStorage) const
		{
			const TOptional<FDropParent> Parent = FindDropParent(InStorage);
			if (!Parent.IsSet())
			{
				// The text of FWidgetDropHandler for a drop with no operation
				return NSLOCTEXT("WidgetDropHandler", "Drop_Unsupported", "Drop operation is unsupported.");
			}
			for (const UE::Editor::DataStorage::RowHandle InputRow : InputRows.GetRows())
			{
				const TOptional<FCollectionRef> Collection = FindDraggedCollection(InStorage, InputRow);
				if (!Collection.IsSet())
				{
					continue;
				}
				const ICollectionContainer& Container = Parent->Container ? *Parent->Container : *Collection->Container;
				if (TOptional<FText> Error = Collections::GetReparentError(Collection.GetValue(), Container, Parent->Collection))
				{
					return Error;
				}
			}
			return {};
		}

		UE::Editor::DataStorage::RowHandle CollectionsHeadingRow = UE::Editor::DataStorage::InvalidRowHandle;
		TWeakPtr<UE::Editor::DataStorage::SHierarchyViewer> Tree;
		// Returns the selected rows of Tree which its search hides
		TFunction<TSet<UE::Editor::DataStorage::RowHandle>()> FindHiddenRows;

		// The row under the mouse, or no row below the rows of the tree
		UE::Editor::DataStorage::RowHandle TargetRow = UE::Editor::DataStorage::InvalidRowHandle;
	};

	/**
	 * Passes the drag events of its content to the navigation tree, as a drag over TargetRow, for a copy of a row drawn over the tree such
	 * as a pinned heading
	 */
	class SSourcesTreeDropForwarder final : public SCompoundWidget
	{
	public:
		SLATE_BEGIN_ARGS(SSourcesTreeDropForwarder) {}
			SLATE_DEFAULT_SLOT(FArguments, Content)
		SLATE_END_ARGS()

		void Construct(const FArguments& InArgs, UE::Editor::DataStorage::ICoreProvider& InStorage,
			const TSharedRef<UE::Editor::DataStorage::SHierarchyViewer>& InTree, UE::Editor::DataStorage::RowHandle InTargetRow)
		{
			Storage = &InStorage;
			Tree = InTree;
			TargetRow = InTargetRow;
			ChildSlot
			[
				InArgs._Content.Widget
			];
		}

		virtual ~SSourcesTreeDropForwarder() override
		{
			// The tree rebuilds its pinned headings in its tick, and Slate sends no drag leave to a destroyed widget, so the tree would
			// keep the drag and its drop target after the end of the drag
			const TSharedPtr<SWidget> PinnedTree = Tree.Pin();
			if (bIsDraggedOver && PinnedTree && FSlateApplication::IsInitialized() && FSlateApplication::Get().IsDragDropping())
			{
				PinnedTree->OnDragLeave(FDragDropEvent(FPointerEvent(), FSlateApplication::Get().GetDragDroppingContent()));
			}
		}

		// SWidget
		virtual void OnDragEnter(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override
		{
			bIsDraggedOver = true;
			if (const TSharedPtr<UE::Editor::DataStorage::SHierarchyViewer> PinnedTree = Tree.Pin())
			{
				// The drop target which a row of the tree sets for a drag over it, as STedsTableViewerRow does
				Storage->ChangeColumns(PinnedTree->GetWidgetRowHandle()).AddData(UE::Editor::DataStorage::FTableViewerDropInfoColumn{ .DropTarget = TargetRow }).Commit();
				// SHierarchyViewer makes its drag events protected, and SWidget makes them public
				SWidget& TreeWidget = *PinnedTree;
				TreeWidget.OnDragEnter(MyGeometry, DragDropEvent);
			}
		}

		virtual FReply OnDragOver(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override
		{
			const TSharedPtr<SWidget> PinnedTree = Tree.Pin();
			return PinnedTree ? PinnedTree->OnDragOver(MyGeometry, DragDropEvent) : FReply::Unhandled();
		}

		virtual void OnDragLeave(const FDragDropEvent& DragDropEvent) override
		{
			bIsDraggedOver = false;
			if (const TSharedPtr<SWidget> PinnedTree = Tree.Pin())
			{
				PinnedTree->OnDragLeave(DragDropEvent);
			}
		}

		virtual FReply OnDrop(const FGeometry& MyGeometry, const FDragDropEvent& DragDropEvent) override
		{
			bIsDraggedOver = false;
			const TSharedPtr<SWidget> PinnedTree = Tree.Pin();
			return PinnedTree ? PinnedTree->OnDrop(MyGeometry, DragDropEvent) : FReply::Unhandled();
		}
		// ~SWidget

	private:
		UE::Editor::DataStorage::ICoreProvider* Storage = nullptr;
		TWeakPtr<UE::Editor::DataStorage::SHierarchyViewer> Tree;
		UE::Editor::DataStorage::RowHandle TargetRow = UE::Editor::DataStorage::InvalidRowHandle;

		// True between a drag enter and its drag leave or drop
		bool bIsDraggedOver = false;
	};
}

template <>
struct TWidgetTypeTraits<TedsContentBrowser::Private::SSourcesTreeDropForwarder>
{
	static constexpr bool SupportsInvalidation() { return true; }
};

namespace TedsContentBrowser::Private
{
	TUniquePtr<UE::Editor::FWidgetDropHandler> MakeCollectionDropHandler(UE::Editor::DataStorage::RowHandle CollectionsHeadingRow,
		TWeakPtr<UE::Editor::DataStorage::SHierarchyViewer> Tree, TFunction<TSet<UE::Editor::DataStorage::RowHandle>()> FindHiddenRows)
	{
		return MakeUnique<FCollectionReparentDropHandler>(CollectionsHeadingRow, MoveTemp(Tree), MoveTemp(FindHiddenRows));
	}

	TSharedRef<SWidget> MakeTreeDropForwarder(UE::Editor::DataStorage::ICoreProvider& Storage, const TSharedRef<UE::Editor::DataStorage::SHierarchyViewer>& Tree,
		UE::Editor::DataStorage::RowHandle TargetRow, const TSharedRef<SWidget>& Content)
	{
		return SNew(SSourcesTreeDropForwarder, Storage, Tree, TargetRow)
			[
				Content
			];
	}
}
