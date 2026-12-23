// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Queries/QueryContextCapabilities/ColumnManagement.h"

#include "Algo/Unique.h"
#include "DataStorage/Features.h"
#include "DataStorage/RowSort.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Mass/Commands.h"
#include "Mass/EntityManager.h"
#include "Mass/ExecutionContext.h"
#include "Misc/MemStack.h"
#include "Queries/DirectContextEnvironment.h"
#include "Queries/ProcessorContextEnvironment.h"
#include "Elements/Framework/TypedElementRowHandleArray.h"
#include "Queries/QueryContextCapabilities/ColumnOperations.h"
#include "Queries/StagedColumnRegistry.h"
#include "Relations/EditorDataStorageRelationsImplementation.h"
#include "TypedElementDatabase.h"
#include "TypedElementDatabaseCommandBuffer.h"
#include "TypedElementDatabaseEnvironment.h"

namespace UE::Editor::DataStorage::Queries
{
	namespace Private
	{
		/**
		 * Stages the column changes on the target rows, and leaving and creating relations. The leaves are applied before the staged
		 * column changes and the creations after them. The flush gives the other row of each new pair the relation's column and
		 * changed column with the staged column changes, so that change merges with the other changes staged on that row.
		 */
		template<typename TTarget>
		void StageColumnOperation(FEnvironment& Environment, const TTarget& Target, FColumnOperationState& State)
		{
			const FRowHandleArrayView TargetRows = ToRowHandleArrayView(Target);

			FScratchBuffer& Scratch = Environment.GetScratchBuffer();
			SecureOperationDataToScratch(Scratch, State);
			// Leaving a pair has no columns of its own to stage. The rows' changed columns are staged once the flush knows which pairs they
			// leave.
			if (!State.DataColumns.IsEmpty() || !State.ZeroInitColumns.IsEmpty() || !State.RemoveColumns.IsEmpty())
			{
				Environment.GetStagedColumnRegistry().Stage(Scratch, Target, State);
			}
			FRelationChanges::StageRelationChanges(Environment, TargetRows, State.RelationsToLeave, State.RelationsToCreate);
		}

		using FUniqueRowStorage = TArray<RowHandle, TInlineAllocator<8, TMemStackAllocator<>>>;

		/** Rows with each row once. Rows that may repeat a row are sorted and deduplicated into Storage, on the caller's mark. */
		FRowHandleArrayView MakeUniqueRows(FRowHandleArrayView Rows, FUniqueRowStorage& Storage)
		{
			if (Rows.IsUnique())
			{
				return Rows;
			}
			Storage.Append(Rows.GetData(), Rows.Num());
			SortByRow(MakeArrayView(Storage), [](RowHandle Row)
				{
					return Row;
				});
			Storage.SetNum(Algo::Unique(Storage), EAllowShrinking::No);
			return FRowHandleArrayView(Storage, FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique);
		}

		/**
		 * Applies a column operation that leaves or creates relations, from the direct API or from the command a query callback queued for
		 * it. The rows leave their pairs first, which gives the other participants their changed column. The rows' own column changes
		 * follow, which include the relation's column, the rows' changed column for every relation to create and their changed column
		 * for every role they left a pair in. The relations are created last, which gives the other row of each the relation's column and
		 * its changed column.
		 */
		void ApplyColumnListsWithRelations(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
			const FColumnOperationLists& Operation)
		{
			FEnvironment& StorageEnvironment = *Environment.Environment;
			UEditorDataStorage& Provider = *Environment.DirectContext;
			FTedsRelationAdapter& RelationAdapter = StorageEnvironment.GetRelationAdapter();
			// The arrays below grow into the mem stack, which is freed when the mark goes out of scope.
			FMemMark Mark(FMemStack::Get());
			// One lock for the whole operation, so observers of the changed columns only run once the pairs they were added for exist.
			// The command a query callback queues needs it here as well, as the Mass flush doesn't hold one across its commands.
			TSharedRef<FMassObserverManager::FObserverLock> ObserverLock =
				StorageEnvironment.GetMassEntityManager().GetOrMakeObserversLock();
			TArray<const UScriptStruct*, TInlineAllocator<8, TMemStackAllocator<>>> ZeroInitColumns(Operation.ZeroInitColumns);
			TArray<const UScriptStruct*, TInlineAllocator<8, TMemStackAllocator<>>> RemoveColumns(Operation.RemoveColumns);
			// Leaving a pair destroys its relation row and the column change moves the rows to other tables, both before the values are
			// read, and a value may have been moved out of one of those rows. A query callback and a builder scope secure their values
			// when they commit, so a direct call's values are moved onto the mem stack here. The caller's pointers are kept to restore.
			TArray<TPair<FColumnCreationInfo*, void*>, TInlineAllocator<8, TMemStackAllocator<>>> SecuredValues;
			auto SecureValues = [&SecuredValues](TArrayView<FColumnCreationInfo> DataColumns, const bool bMarkSecured)
			{
				for (FColumnCreationInfo& Info : DataColumns)
				{
					if (!Info.bDataSecured)
					{
						checkf(Info.ColumnType && (Info.MoveConstructor || Info.CopyConstructor),
							TEXT("Column type and a move or copy constructor are required to secure column data."));
						void* Storage = FMemStack::Get().Alloc(Info.ColumnType->GetStructureSize(), Info.ColumnType->GetMinAlignment());
						(Info.MoveConstructor ? Info.MoveConstructor : Info.CopyConstructor)(*Info.ColumnType, Storage, Info.ColumnData);
						SecuredValues.Emplace(&Info, Info.ColumnData);
						Info.ColumnData = Storage;
						Info.bDataSecured = bMarkSecured;
					}
				}
			};
			// The rows' own entries are all distinct. They aren't marked as secured, as the command queued for a reserved row would then
			// keep this value, which is destroyed below, instead of copying it.
			SecureValues(Operation.DataColumns, false);
			// One relation row data view can be passed to several relations, so an entry is marked to be secured once and have the
			// caller's pointer restored. The relation rows are created right away, so nothing queues these values.
			for (const FRelationToCreate& Relation : Operation.RelationsToCreate)
			{
				SecureValues(Relation.RelationRowDataColumns, true);
			}

			// The relations are left and created once per row, as a pair can only be made once. The column changes take the rows as they
			// are.
			FUniqueRowStorage UniqueRowStorage;
			const FRowHandleArrayView UniqueRows = MakeUniqueRows(Rows, UniqueRowStorage);

			// Leaving a pair is a newer change than the ones removing its changed column would clear, so the rows that left one keep
			// the column even when the same change removes it.
			// A changed column only some of the rows get that the column change also removes, with the rows to add it to after it.
			struct FStampAfterColumnChange
			{
				const UScriptStruct* Column;
				TArray<RowHandle, TMemStackAllocator<>> Rows;
			};
			TArray<FStampAfterColumnChange, TInlineAllocator<2, TMemStackAllocator<>>> StampsAfterColumnChange;
			if (!Operation.RelationsToLeave.IsEmpty())
			{
				FTedsRelationAdapter::FRowStamps LeaveStamps;
				RelationAdapter.LeaveRelations(StorageEnvironment, Provider, UniqueRows, Operation.RelationsToLeave, LeaveStamps);
				if (!LeaveStamps.IsEmpty())
				{
					// A changed column every row gets joins the column change, so the rows move once. One that only some of the rows get
					// is added to those right away, which moves them once more.
					const int32 NumRows = UniqueRows.Num();
					FTedsRelationAdapter::ForEachStampedColumn(LeaveStamps,
						[&ZeroInitColumns, &RemoveColumns, &StampsAfterColumnChange, &Provider, NumRows](const UScriptStruct* Column,
							FRowHandleArrayView StampedRows)
						{
							if (StampedRows.Num() == NumRows)
							{
								ZeroInitColumns.Add(Column);
								RemoveColumns.Remove(Column);
							}
							else if (!RemoveColumns.Contains(Column))
							{
								Provider.AddColumns(StampedRows, MakeConstArrayView(&Column, 1));
							}
							else
							{
								StampsAfterColumnChange.Add({ Column, TArray<RowHandle, TMemStackAllocator<>>(StampedRows.GetData(),
									StampedRows.Num()) });
							}
						});
				}
			}

			// The column changes are applied directly, as this runs from the direct API or from a command while the data storage flushes.
			const EColumnOperationFlags Flags = (Operation.DataColumns.IsEmpty() ? EColumnOperationFlags::None : EColumnOperationFlags::HasData)
				| (ZeroInitColumns.IsEmpty() ? EColumnOperationFlags::None : EColumnOperationFlags::HasZeroInit)
				| (RemoveColumns.IsEmpty() ? EColumnOperationFlags::None : EColumnOperationFlags::HasRemoves);
			// No relations are passed on, so this only changes the columns.
			ApplyColumnChanges(Environment, Rows, Flags,
				FColumnOperationLists
				{
					.DataColumns = Operation.DataColumns,
					.ZeroInitColumns = ZeroInitColumns,
					.RemoveColumns = RemoveColumns
				});

			for (const FStampAfterColumnChange& Stamp : StampsAfterColumnChange)
			{
				constexpr FRowHandleArrayView::EFlags SortedUnique =
					FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique;
				Provider.AddColumns(FRowHandleArrayView(Stamp.Rows, SortedUnique), MakeConstArrayView(&Stamp.Column, 1));
			}

			if (!Operation.RelationsToCreate.IsEmpty())
			{
				RelationAdapter.CreateRelations(StorageEnvironment, Provider, UniqueRows, Operation.RelationsToCreate);
			}

			for (const TPair<FColumnCreationInfo*, void*>& Value : SecuredValues)
			{
				Value.Key->ColumnType->DestroyStruct(Value.Key->ColumnData);
				Value.Key->ColumnData = Value.Value;
				Value.Key->bDataSecured = false;
			}
		}
	} // namespace Private

	//
	// FColumnManagementContextCapability: capability API
	//

	void FColumnManagementContextCapability::AddColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, ZeroInitializedColumns);
		if (Elements.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteAddColumns(EntityManager, Row, MoveTemp(Elements));
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddColumnsCommand(Row, MoveTemp(Elements));
		}
	}

	void FColumnManagementContextCapability::AddColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumns)
	{
		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteAddColumnsWithData(EntityManager, Row, DataColumns, {});
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddColumnsWithDataCommand(Row, DataColumns, {});
		}
	}

	void FColumnManagementContextCapability::AddColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, ZeroInitializedColumns);
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteAddColumnsWithData(EntityManager, Row, DataColumns, MoveTemp(Elements));
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddColumnsWithDataCommand(
				Row, DataColumns, MoveTemp(Elements));
		}
	}

	void FColumnManagementContextCapability::AddColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, ZeroInitializedColumns);
		if (Elements.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FRowSplit Split(EntityManager, Rows);
		if (!Split.ActiveRows.IsEmpty())
		{
			ExecuteAddColumns(EntityManager, Split.GetActiveView(), Elements);
		}
		if (!Split.DeferredRows.IsEmpty())
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
				Split.DeferredRows, MoveTemp(Elements), {});
		}
	}

	void FColumnManagementContextCapability::AddColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumns)
	{
		// The overload this forwards to opens its own FActiveCallScope after the empty-input early-out. Opening
		// one here as well would flush on an empty call and nest a second scope on every other call.
		AddColumns(Environment, Rows, DataColumns, {});
	}

	void FColumnManagementContextCapability::AddColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		if (Rows.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		FMassElementBitSet ZeroInitElements;
		ColumnsToBitSets(ZeroInitElements, ZeroInitializedColumns);

		const FRowSplit Split(EntityManager, Rows);
		const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
		const EDataColumnOwnership Ownership =
			bHasDeferredRows ? EDataColumnOwnership::SourceShared : EDataColumnOwnership::MayConsume;

		if (!Split.ActiveRows.IsEmpty())
		{
			if (!DataColumns.IsEmpty())
			{
				ExecuteAddColumnsWithData(EntityManager, Split.GetActiveView(), DataColumns,
					bHasDeferredRows ? ZeroInitElements : MoveTemp(ZeroInitElements), Ownership);
			}
			else if (!ZeroInitElements.IsEmpty())
			{
				ExecuteAddColumns(EntityManager, Split.GetActiveView(),
					bHasDeferredRows ? ZeroInitElements : MoveTemp(ZeroInitElements));
			}
		}
		if (bHasDeferredRows)
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddColumnsWithDataCommand(
				Split.GetDeferredView(), DataColumns, MoveTemp(ZeroInitElements));
		}
	}

	void FColumnManagementContextCapability::RemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TConstArrayView<const UScriptStruct*> Columns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, Columns);
		if (Elements.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteRemoveColumns(EntityManager, Row, MoveTemp(Elements));
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_RemoveColumnsCommand(Row, MoveTemp(Elements));
		}
	}

	void FColumnManagementContextCapability::RemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<const UScriptStruct*> Columns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, Columns);
		if (Elements.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FRowSplit Split(EntityManager, Rows);
		if (!Split.ActiveRows.IsEmpty())
		{
			ExecuteRemoveColumns(EntityManager, Split.GetActiveView(), Elements);
		}
		if (!Split.DeferredRows.IsEmpty())
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
				Split.DeferredRows, {}, MoveTemp(Elements));
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FMassElementBitSet ElementsToAdd;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ElementsToAdd, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		if (ElementsToAdd.IsEmpty() && ElementsToRemove.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteAddRemoveColumns(EntityManager, Row, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
				TConstArrayView<RowHandle>(&Row, 1), MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteAddRemoveColumnsWithData(EntityManager, Row, DataColumnsToAdd, {}, MoveTemp(ElementsToRemove));
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Legacy::FCommandBuffer& CommandBuffer = Environment.Environment->GetDirectDeferredCommands();
			CommandBuffer.Queue_AddColumnsWithDataCommand(Row, DataColumnsToAdd, {});
			if (!ElementsToRemove.IsEmpty())
			{
				CommandBuffer.Queue_RemoveColumnsCommand(Row, MoveTemp(ElementsToRemove));
			}
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FDirectContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		FMassElementBitSet ZeroInitElements;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ZeroInitElements, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (EntityManager.IsEntityActive(Entity))
		{
			ExecuteAddRemoveColumnsWithData(EntityManager, Row, DataColumnsToAdd, MoveTemp(ZeroInitElements), MoveTemp(ElementsToRemove));
		}
		else if (EntityManager.IsEntityValid(Entity))
		{
			Legacy::FCommandBuffer& CommandBuffer = Environment.Environment->GetDirectDeferredCommands();
			CommandBuffer.Queue_AddColumnsWithDataCommand(Row, DataColumnsToAdd, MoveTemp(ZeroInitElements));
			if (!ElementsToRemove.IsEmpty())
			{
				CommandBuffer.Queue_RemoveColumnsCommand(Row, MoveTemp(ElementsToRemove));
			}
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FMassElementBitSet ElementsToAdd;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ElementsToAdd, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		if (ElementsToAdd.IsEmpty() && ElementsToRemove.IsEmpty())
		{
			return;
		}

		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		const FRowSplit Split(EntityManager, Rows);
		if (!Split.ActiveRows.IsEmpty())
		{
			ExecuteAddRemoveColumns(EntityManager, Split.GetActiveView(), ElementsToAdd, ElementsToRemove);
		}
		if (!Split.DeferredRows.IsEmpty())
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
				Split.DeferredRows, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);

		const FRowSplit Split(EntityManager, Rows);
		const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
		const EDataColumnOwnership Ownership =
			bHasDeferredRows ? EDataColumnOwnership::SourceShared : EDataColumnOwnership::MayConsume;

		if (!Split.ActiveRows.IsEmpty())
		{
			ExecuteAddRemoveColumnsWithData(EntityManager, Split.GetActiveView(), DataColumnsToAdd, {},
				bHasDeferredRows ? ElementsToRemove : MoveTemp(ElementsToRemove), Ownership);
		}
		if (bHasDeferredRows)
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddRemoveColumnsWithDataCommand(
				Split.GetDeferredView(), DataColumnsToAdd, {}, MoveTemp(ElementsToRemove));
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
		FMassEntityManager& EntityManager = Environment.Environment->GetMassEntityManager();
		FMassElementBitSet ZeroInitElements;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ZeroInitElements, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);

		const FRowSplit Split(EntityManager, Rows);
		const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
		const EDataColumnOwnership Ownership =
			bHasDeferredRows ? EDataColumnOwnership::SourceShared : EDataColumnOwnership::MayConsume;

		if (!Split.ActiveRows.IsEmpty())
		{
			ExecuteAddRemoveColumnsWithData(EntityManager, Split.GetActiveView(), DataColumnsToAdd,
				bHasDeferredRows ? ZeroInitElements : MoveTemp(ZeroInitElements),
				bHasDeferredRows ? ElementsToRemove : MoveTemp(ElementsToRemove), Ownership);
		}
		if (bHasDeferredRows)
		{
			Environment.Environment->GetDirectDeferredCommands().Queue_AddRemoveColumnsWithDataCommand(
				Split.GetDeferredView(), DataColumnsToAdd, MoveTemp(ZeroInitElements), MoveTemp(ElementsToRemove));
		}
	}

	//
	// FColumnManagementContextCapability: processor context, data column path
	//

	void FColumnManagementContextCapability::AddColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumns)
	{
		AddColumns(Environment, Row, DataColumns, {});
	}

	void FColumnManagementContextCapability::AddColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		TArrayView<FColumnCreationInfo> ScratchColumns =
			CopyDataColumnsToScratch(Environment.Environment.GetScratchBuffer(), DataColumns);
		FMassElementBitSet ZeroInit;
		ColumnsToBitSets(ZeroInit, ZeroInitializedColumns);
		FEnvironment* StorageEnvironment = &Environment.Environment;
		Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
			[StorageEnvironment, Row, ScratchColumns, ZeroInit = MoveTemp(ZeroInit)](FMassEntityManager& Manager) mutable
			{
				const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
				if (Manager.IsEntityActive(Entity))
				{
					ExecuteAddColumnsWithData(Manager, Row, ScratchColumns, MoveTemp(ZeroInit));
				}
				else if (Manager.IsEntityValid(Entity))
				{
					StorageEnvironment->GetDirectDeferredCommands().Queue_AddColumnsWithDataCommand(
						Row, ScratchColumns, MoveTemp(ZeroInit));
				}
			});
	}

	void FColumnManagementContextCapability::AddColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumns)
	{
		AddColumns(Environment, Rows, DataColumns, {});
	}

	void FColumnManagementContextCapability::AddColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumns, TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		TArrayView<FColumnCreationInfo> ScratchColumns =
			CopyDataColumnsToScratch(Environment.Environment.GetScratchBuffer(), DataColumns);
		FRowHandleArray RowHandles(Rows);
		FMassElementBitSet ZeroInit;
		ColumnsToBitSets(ZeroInit, ZeroInitializedColumns);
		FEnvironment* StorageEnvironment = &Environment.Environment;
		Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
			[StorageEnvironment, RowHandles = MoveTemp(RowHandles), ScratchColumns, ZeroInit = MoveTemp(ZeroInit)]
			(FMassEntityManager& Manager) mutable
			{
				const FRowSplit Split(Manager, RowHandles.GetRows());
				const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
				if (!Split.ActiveRows.IsEmpty())
				{
					ExecuteAddColumnsWithData(Manager, Split.GetActiveView(), ScratchColumns,
						bHasDeferredRows ? ZeroInit : MoveTemp(ZeroInit),
						bHasDeferredRows ? EDataColumnOwnership::SourceShared : EDataColumnOwnership::MayConsume);
				}
				if (bHasDeferredRows)
				{
					StorageEnvironment->GetDirectDeferredCommands().Queue_AddColumnsWithDataCommand(
						Split.GetDeferredView(), ScratchColumns, MoveTemp(ZeroInit));
				}
			});
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		AddRemoveColumns(Environment, Row, DataColumnsToAdd, {}, ColumnsToRemove);
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		TArrayView<FColumnCreationInfo> ScratchColumns =
			CopyDataColumnsToScratch(Environment.Environment.GetScratchBuffer(), DataColumnsToAdd);
		FMassElementBitSet ZeroInit;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ZeroInit, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		FEnvironment* StorageEnvironment = &Environment.Environment;
		Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
			[StorageEnvironment, Row, ScratchColumns, ZeroInit = MoveTemp(ZeroInit), ElementsToRemove = MoveTemp(ElementsToRemove)]
			(FMassEntityManager& Manager) mutable
			{
				const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
				if (Manager.IsEntityActive(Entity))
				{
					ExecuteAddRemoveColumnsWithData(Manager, Row, ScratchColumns, MoveTemp(ZeroInit), MoveTemp(ElementsToRemove));
				}
				else if (Manager.IsEntityValid(Entity))
				{
					Legacy::FCommandBuffer& CommandBuffer = StorageEnvironment->GetDirectDeferredCommands();
					CommandBuffer.Queue_AddColumnsWithDataCommand(Row, ScratchColumns, MoveTemp(ZeroInit));
					if (!ElementsToRemove.IsEmpty())
					{
						CommandBuffer.Queue_RemoveColumnsCommand(Row, MoveTemp(ElementsToRemove));
					}
				}
			});
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		AddRemoveColumns(Environment, Rows, DataColumnsToAdd, {}, ColumnsToRemove);
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd, TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd,
		TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		TArrayView<FColumnCreationInfo> ScratchColumns =
			CopyDataColumnsToScratch(Environment.Environment.GetScratchBuffer(), DataColumnsToAdd);
		FRowHandleArray RowHandles(Rows);
		FMassElementBitSet ZeroInit;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ZeroInit, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		FEnvironment* StorageEnvironment = &Environment.Environment;
		Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
			[StorageEnvironment, RowHandles = MoveTemp(RowHandles), ScratchColumns,
				ZeroInit = MoveTemp(ZeroInit), ElementsToRemove = MoveTemp(ElementsToRemove)](FMassEntityManager& Manager) mutable
			{
				const FRowSplit Split(Manager, RowHandles.GetRows());
				const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
				if (!Split.ActiveRows.IsEmpty())
				{
					ExecuteAddRemoveColumnsWithData(Manager, Split.GetActiveView(), ScratchColumns,
						bHasDeferredRows ? ZeroInit : MoveTemp(ZeroInit),
						bHasDeferredRows ? ElementsToRemove : MoveTemp(ElementsToRemove),
						bHasDeferredRows ? EDataColumnOwnership::SourceShared : EDataColumnOwnership::MayConsume);
				}
				if (bHasDeferredRows)
				{
					StorageEnvironment->GetDirectDeferredCommands().Queue_AddRemoveColumnsWithDataCommand(
						Split.GetDeferredView(), ScratchColumns, MoveTemp(ZeroInit), MoveTemp(ElementsToRemove));
				}
			});
	}

	//
	// FColumnManagementContextCapability: processor context, zero-init path
	//

	void FColumnManagementContextCapability::AddColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, ZeroInitializedColumns);
		if (!Elements.IsEmpty())
		{
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredAddCommand>(
				[StorageEnvironment, Row, Elements = MoveTemp(Elements)](FMassEntityManager& Manager) mutable
				{
					const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
					if (Manager.IsEntityActive(Entity))
					{
						ExecuteAddColumns(Manager, Row, MoveTemp(Elements));
					}
					else if (Manager.IsEntityValid(Entity))
					{
						StorageEnvironment->GetDirectDeferredCommands().Queue_AddColumnsCommand(Row, MoveTemp(Elements));
					}
				});
		}
	}

	void FColumnManagementContextCapability::AddColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, ZeroInitializedColumns);
		if (!Elements.IsEmpty())
		{
			FRowHandleArray RowHandles(Rows);
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredAddCommand>(
				[StorageEnvironment, RowHandles = MoveTemp(RowHandles), Elements = MoveTemp(Elements)](FMassEntityManager& Manager) mutable
				{
					const FRowSplit Split(Manager, RowHandles.GetRows());
					const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
					if (!Split.ActiveRows.IsEmpty())
					{
						ExecuteAddColumns(Manager, Split.GetActiveView(), bHasDeferredRows ? Elements : MoveTemp(Elements));
					}
					if (bHasDeferredRows)
					{
						StorageEnvironment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
							Split.DeferredRows, MoveTemp(Elements), {});
					}
				});
		}
	}

	void FColumnManagementContextCapability::RemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TConstArrayView<const UScriptStruct*> Columns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, Columns);
		if (!Elements.IsEmpty())
		{
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredRemoveCommand>(
				[StorageEnvironment, Row, Elements = MoveTemp(Elements)](FMassEntityManager& Manager) mutable
				{
					const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
					if (Manager.IsEntityActive(Entity))
					{
						ExecuteRemoveColumns(Manager, Row, MoveTemp(Elements));
					}
					else if (Manager.IsEntityValid(Entity))
					{
						StorageEnvironment->GetDirectDeferredCommands().Queue_RemoveColumnsCommand(Row, MoveTemp(Elements));
					}
				});
		}
	}

	void FColumnManagementContextCapability::RemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<const UScriptStruct*> Columns)
	{
		FMassElementBitSet Elements;
		ColumnsToBitSets(Elements, Columns);
		if (!Elements.IsEmpty())
		{
			FRowHandleArray RowHandles(Rows);
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredRemoveCommand>(
				[StorageEnvironment, RowHandles = MoveTemp(RowHandles), Elements = MoveTemp(Elements)](FMassEntityManager& Manager) mutable
				{
					const FRowSplit Split(Manager, RowHandles.GetRows());
					const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
					if (!Split.ActiveRows.IsEmpty())
					{
						ExecuteRemoveColumns(Manager, Split.GetActiveView(), bHasDeferredRows ? Elements : MoveTemp(Elements));
					}
					if (bHasDeferredRows)
					{
						StorageEnvironment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
							Split.DeferredRows, {}, MoveTemp(Elements));
					}
				});
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FProcessorContextEnvironment& Environment, RowHandle Row,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FMassElementBitSet ElementsToAdd;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ElementsToAdd, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		if (!ElementsToAdd.IsEmpty() || !ElementsToRemove.IsEmpty())
		{
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
				[StorageEnvironment, Row, ElementsToAdd = MoveTemp(ElementsToAdd), ElementsToRemove = MoveTemp(ElementsToRemove)]
				(FMassEntityManager& Manager) mutable
				{
					const FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
					if (Manager.IsEntityActive(Entity))
					{
						ExecuteAddRemoveColumns(Manager, Row, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
					}
					else if (Manager.IsEntityValid(Entity))
					{
						StorageEnvironment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
							TConstArrayView<RowHandle>(&Row, 1), MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
					}
				});
		}
	}

	void FColumnManagementContextCapability::AddRemoveColumns(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		TConstArrayView<const UScriptStruct*> ZeroInitializedColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
	{
		FMassElementBitSet ElementsToAdd;
		FMassElementBitSet ElementsToRemove;
		ColumnsToBitSets(ElementsToAdd, ZeroInitializedColumnsToAdd);
		ColumnsToBitSets(ElementsToRemove, ColumnsToRemove);
		if (!ElementsToAdd.IsEmpty() || !ElementsToRemove.IsEmpty())
		{
			FRowHandleArray RowHandles(Rows);
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
				[StorageEnvironment, RowHandles = MoveTemp(RowHandles), ElementsToAdd = MoveTemp(ElementsToAdd),
					ElementsToRemove = MoveTemp(ElementsToRemove)](FMassEntityManager& Manager) mutable
				{
					const FRowSplit Split(Manager, RowHandles.GetRows());
					const bool bHasDeferredRows = !Split.DeferredRows.IsEmpty();
					if (!Split.ActiveRows.IsEmpty())
					{
						ExecuteAddRemoveColumns(Manager, Split.GetActiveView(),
							bHasDeferredRows ? ElementsToAdd : MoveTemp(ElementsToAdd),
							bHasDeferredRows ? ElementsToRemove : MoveTemp(ElementsToRemove));
					}
					if (bHasDeferredRows)
					{
						StorageEnvironment->GetDirectDeferredCommands().Queue_AddRemoveColumnsCommand(
							Split.DeferredRows, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
					}
				});
		}
	}

	void FColumnManagementContextCapability::ApplyColumnOps(FMassEntityManager& EntityManager, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumns, FMassElementBitSet ElementsToAdd, FMassElementBitSet ElementsToRemove)
	{
		// The caller has already folded the data and zero-initialized column types into ElementsToAdd. The
		// cases below run from the widest operation to the narrowest so each row takes the cheapest entry
		// point that covers it, data columns first because those need a second pass over the fragments.
		const bool bHasData = !DataColumns.IsEmpty();
		const bool bHasAdds = !ElementsToAdd.IsEmpty();
		const bool bHasRemoves = !ElementsToRemove.IsEmpty();

		if (bHasData && bHasRemoves)
		{
			ExecuteAddRemoveColumnsWithData(EntityManager, Row, DataColumns, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
		}
		else if (bHasData)
		{
			ExecuteAddColumnsWithData(EntityManager, Row, DataColumns, MoveTemp(ElementsToAdd));
		}
		else if (bHasAdds && bHasRemoves)
		{
			ExecuteAddRemoveColumns(EntityManager, Row, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
		}
		else if (bHasAdds)
		{
			ExecuteAddColumns(EntityManager, Row, MoveTemp(ElementsToAdd));
		}
		else
		{
			ExecuteRemoveColumns(EntityManager, Row, MoveTemp(ElementsToRemove));
		}
	}

	FBuilderScope FColumnManagementContextCapability::CreateStagedBuilderScope(IContextEnvironment& Environment, RowHandle Row)
	{
		auto DispatchFn = [](void* ContextPtr, const RowHandle& TargetRow, FColumnOperationState& State)
		{
			IContextEnvironment* Env = static_cast<IContextEnvironment*>(ContextPtr);
			Private::StageColumnOperation(*Env->GetEnvironment(), TargetRow, State);
		};
		auto SecureFn = [](void* ContextPtr, FColumnOperationState& State)
		{
			IContextEnvironment* Env = static_cast<IContextEnvironment*>(ContextPtr);
			SecureOperationDataToScratch(Env->GetEnvironment()->GetScratchBuffer(), State);
		};
		return FBuilderScope{&Environment, DispatchFn, Row, SecureFn};
	}

	FBatchBuilderScope FColumnManagementContextCapability::CreateStagedBuilderScope(IContextEnvironment& Environment, FRowHandleArrayView Rows)
	{
		auto DispatchFn = [](void* ContextPtr, const FRowHandleArrayView& TargetRows, FColumnOperationState& State)
		{
			IContextEnvironment* Env = static_cast<IContextEnvironment*>(ContextPtr);
			Private::StageColumnOperation(*Env->GetEnvironment(), TargetRows, State);
		};
		auto SecureFn = [](void* ContextPtr, FColumnOperationState& State)
		{
			IContextEnvironment* Env = static_cast<IContextEnvironment*>(ContextPtr);
			SecureOperationDataToScratch(Env->GetEnvironment()->GetScratchBuffer(), State);
		};
		return FBatchBuilderScope{&Environment, DispatchFn, Rows, SecureFn};
	}

	void Private::ApplyColumnChangesWithRelations(FDirectContextEnvironment& Environment, FRowHandleArrayView Rows,
		const FColumnOperationLists& Operation)
	{
		if (!Rows.IsEmpty())
		{
			UEditorDataStorage::FActiveCallScope ActiveScope(*Environment.DirectContext);
			Private::ApplyColumnListsWithRelations(Environment, Rows, Operation);
		}
	}

	void Private::ApplyColumnChangesWithRelations(FProcessorContextEnvironment& Environment, FRowHandleArrayView Rows,
		const FColumnOperationLists& Operation)
	{
		if (!Rows.IsEmpty())
		{
			// Everything the command reads is copied to the scratch buffer, as the callback's values are gone by the time it runs.
			FScratchBuffer& Scratch = Environment.Environment.GetScratchBuffer();
			// The copy keeps the rows' guarantees. Rows that may repeat are sorted and deduplicated in the copy, so the command
			// doesn't copy them again to leave and create each row's relations once.
			const TArrayView<RowHandle> ScratchRowData = CopyRowHandlesToScratch(Scratch, Rows);
			int32 NumScratchRows = ScratchRowData.Num();
			if (!Rows.IsUnique())
			{
				// From TEDS.Feature.RowSort.RadixSortThreshold rows on, the sort takes its buffer from the mem stack, which the mark frees.
				FMemMark Mark(FMemStack::Get());
				SortByRow(ScratchRowData, [](RowHandle Row)
					{
						return Row;
					});
				NumScratchRows = Algo::Unique(ScratchRowData);
			}
			const FRowHandleArrayView::EFlags SortedFlag = (Rows.IsSorted() || !Rows.IsUnique())
				? FRowHandleArrayView::EFlags::IsSorted
				: FRowHandleArrayView::EFlags::None;
			const FRowHandleArrayView ScratchRows(ScratchRowData.GetData(), NumScratchRows,
				SortedFlag | FRowHandleArrayView::EFlags::IsUnique);
			const Private::FColumnOperationLists ScratchOperation
			{
				.DataColumns = Operation.DataColumns.IsEmpty()
					? TArrayView<FColumnCreationInfo>()
					: CopyDataColumnsToScratch(Scratch, Operation.DataColumns),
				.ZeroInitColumns = CopyColumnTypesToScratch(Scratch, Operation.ZeroInitColumns),
				.RemoveColumns = CopyColumnTypesToScratch(Scratch, Operation.RemoveColumns),
				.RelationsToLeave = Operation.RelationsToLeave.IsEmpty()
					? TConstArrayView<FRelationToLeave>()
					: FRelationChanges::CopyRelationsToLeaveToScratch(Scratch, Operation.RelationsToLeave),
				.RelationsToCreate = Operation.RelationsToCreate.IsEmpty()
					? TConstArrayView<FRelationToCreate>()
					: FRelationChanges::CopyRelationsToCreateToScratch(Scratch, Operation.RelationsToCreate)
			};

			// One command, so the operation moves each row once like any other column change from a callback. Commands run on the game
			// thread while the data storage flushes, so the provider is looked up there rather than where it's queued.
			FEnvironment* StorageEnvironment = &Environment.Environment;
			Environment.MassContext.Defer().PushCommand<FMassDeferredChangeCompositionCommand>(
				[StorageEnvironment, ScratchRows, ScratchOperation](FMassEntityManager&)
				{
					// The lookup only fails after the data storage is unregistered at shutdown. The environment is being torn down
					// then, so the change is dropped.
					if (ICoreProvider* Provider = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName))
					{
						// UEditorDataStorage is the only provider, and it owns the environment the command was queued from.
						UEditorDataStorage& Storage = static_cast<UEditorDataStorage&>(*Provider);
						checkSlow(&Storage.GetEnvironment() == StorageEnvironment);
						FDirectContextEnvironment DirectEnvironment(*StorageEnvironment, Storage);
						Private::ApplyColumnListsWithRelations(DirectEnvironment, ScratchRows, ScratchOperation);
					}
				});
		}
	}

} // namespace UE::Editor::DataStorage::Queries
