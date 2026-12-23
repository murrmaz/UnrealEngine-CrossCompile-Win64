// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Queries/QueryContextCapabilities/ColumnOperations.h"

#include "Algo/AllOf.h"
#include "DataStorage/Debug/Log.h"
#include "HAL/UnrealMemory.h"
#include "TypedElementDatabaseScratchBuffer.h"

namespace UE::Editor::DataStorage::Queries
{
	namespace Private
	{
		// Returns false and skips deleted rows as well as reserved rows that aren't assigned to a table yet. The latter are logged
		// because the change targeting them is lost.
		bool IsRowAlive(const FMassEntityManager& EntityManager, FMassEntityHandle Entity, FStringView Caller)
		{
			if (EntityManager.IsEntityActive(Entity))
			{
				return true;
			}
			else
			{
				if (EntityManager.IsEntityValid(Entity))
				{
					UE_LOGF(LogEditorDataStorage, Verbose, "%.*ls: row %llu is reserved but not yet assigned to a table, dropping the change.",
						Caller.Len(), Caller.GetData(), Entity.AsNumber());
				}
				return false;
			}
		}

		template<typename Allocator = TInlineAllocator<32>>
		void BuildEntityCollections(TArray<FMassArchetypeEntityCollection, Allocator>& Collections,
			const FMassEntityManager& EntityManager, FRowHandleArrayView Rows)
		{
			using EntityHandleArray = TArray<FMassEntityHandle, TInlineAllocator<32>>;
			using EntityArchetypeLookup = TMap<FMassArchetypeHandle, EntityHandleArray, TInlineSetAllocator<32>>;

			EntityArchetypeLookup LookupTable;
			for (RowHandle EntityId : Rows)
			{
				FMassEntityHandle Entity = FMassEntityHandle::FromNumber(EntityId.AsNumber());
				if (EntityManager.IsEntityActive(Entity))
				{
					LookupTable.FindOrAdd(EntityManager.GetArchetypeForEntity(Entity)).Add(Entity);
				}
				else if (EntityManager.IsEntityValid(Entity))
				{
					UE_LOGF(LogEditorDataStorage, Verbose,
						"BuildEntityCollections: row %llu is reserved but not yet assigned to a table, dropping the change.", Entity.AsNumber());
				}
			}

			const FMassArchetypeEntityCollection::EDuplicatesHandling DuplicatesHandling =
				Rows.IsUnique()
					? FMassArchetypeEntityCollection::NoDuplicates
					: FMassArchetypeEntityCollection::FoldDuplicates;

			Collections.Reserve(LookupTable.Num());
			for (const TPair<FMassArchetypeHandle, EntityHandleArray>& ArchetypeAndEntities : LookupTable)
			{
				Collections.Emplace(ArchetypeAndEntities.Key, ArchetypeAndEntities.Value, DuplicatesHandling);
			}
		}

		// Runs BatchChangeCompositionForEntities on all active rows collected from Rows.
		void ApplyBatchComposition(FMassEntityManager& EntityManager, FRowHandleArrayView Rows,
			FMassElementBitSet ElementsToAdd, FMassElementBitSet ElementsToRemove)
		{
			TArray<FMassArchetypeEntityCollection, TInlineAllocator<32>> EntityCollections;
			BuildEntityCollections(EntityCollections, EntityManager, Rows);
			if (!EntityCollections.IsEmpty())
			{
				EntityManager.BatchChangeCompositionForEntities(
					EntityCollections, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
			}
		}

		void InitializeDataColumnsFromColumnData(FMassEntityManager& EntityManager, FRowHandleArrayView Rows,
			TArrayView<FColumnCreationInfo> DataColumns, EDataColumnOwnership Ownership)
		{
			TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

			// Find the first active row to use as the initializer; inactive rows were skipped by
			// BuildEntityCollections inside ApplyBatchComposition and have no fragment memory to write to.
			int32 FirstActiveIndex = Rows.Num();
			for (int32 Index = 0; Index < Rows.Num(); ++Index)
			{
				FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Rows[Index].AsNumber());
				if (IsRowAlive(EntityManager, Entity, TEXTVIEW("InitializeDataColumnsFromColumnData")))
				{
					FirstActiveIndex = Index;
					break;
				}
			}
			if (FirstActiveIndex >= Rows.Num())
			{
				return;
			}

			FMassEntityHandle FirstEntity = FMassEntityHandle::FromNumber(Rows[FirstActiveIndex].AsNumber());
			const bool bMayConsume = Ownership == EDataColumnOwnership::MayConsume;
			const TConstArrayView<RowHandle> CopyRowRange(Rows.GetData() + FirstActiveIndex + 1, Rows.Num() - FirstActiveIndex - 1);

			// Pairs each surviving column with the first row's fragment the remaining rows copy from. Entries the
			// loop below skips are absent from the pairing, so the copy loop cannot read a mismatched source.
			struct FInitializedColumn
			{
				const FColumnCreationInfo* Info = nullptr;
				void* Source = nullptr;
			};
			TArray<FInitializedColumn, TInlineAllocator<8>> InitializedColumns;
			InitializedColumns.Reserve(DataColumns.Num());
			for (const FColumnCreationInfo& Info : DataColumns)
			{
				checkf(Info.ColumnType, TEXT("Column type is required for multi-row data column creation."));
				// Tags share the array with data columns but have no fragment memory, so they are added by the
				// composition change and take no further part here.
				if (!UE::Mass::IsA<FMassFragment>(Info.ColumnType))
				{
					continue;
				}
				FStructView FragmentView = EntityManager.GetFragmentDataStruct(FirstEntity, Info.ColumnType);
				checkf(FragmentView.IsValid(), TEXT("Failed to retrieve fragment memory for type %s."), *Info.ColumnType->GetName());

				// The first active row takes the value and the rows after it get a copy, so without any a move constructor is enough.
				// The first row repeated later in the view resolves to the same fragment and needs no copy.
				checkfSlow(Info.CopyConstructor || (bMayConsume && Info.MoveConstructor && Algo::AllOf(CopyRowRange,
						[FirstRow = Rows[FirstActiveIndex]](RowHandle Row) { return Row == FirstRow; })),
					TEXT("CopyConstructor required for multi-row data column creation, or when the data can't be consumed."));
				ColumnCopyOrMoveCallback Constructor = (bMayConsume && Info.MoveConstructor) ? Info.MoveConstructor : Info.CopyConstructor;
				ConstructOverFragment(*Info.ColumnType, Constructor, FragmentView.GetMemory(), Info.ColumnData);

				InitializedColumns.Add(FInitializedColumn{ &Info, FragmentView.GetMemory() });
			}

			for (RowHandle Row : CopyRowRange)
			{
				FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
				if (!IsRowAlive(EntityManager, Entity, TEXTVIEW("InitializeDataColumnsFromColumnData")))
				{
					continue;
				}
				for (const FInitializedColumn& Column : InitializedColumns)
				{
					// A row repeated in the view resolves to the fragment the value was constructed into, which already holds
					// it. Copying would destroy the source before reading it.
					if (FStructView DestinationView = EntityManager.GetFragmentDataStruct(Entity, Column.Info->ColumnType);
						DestinationView.IsValid() && DestinationView.GetMemory() != Column.Source)
					{
						ConstructOverFragment(
							*Column.Info->ColumnType, Column.Info->CopyConstructor, DestinationView.GetMemory(), Column.Source);
					}
				}
			}
		}
	} // namespace Private

	void ColumnsToBitSets(FMassElementBitSet& Elements, TConstArrayView<const UScriptStruct*> Columns)
	{
		for (const UScriptStruct* ColumnType : Columns)
		{
			Elements.Add(ColumnType);
		}
	}

	void ColumnsToBitSets(FMassElementBitSet& Elements, TConstArrayView<FColumnCreationInfo> Columns)
	{
		for (const FColumnCreationInfo& Column : Columns)
		{
			Elements.Add(Column.ColumnType);
		}
	}

	void InitializeFragmentData(FMassEntityManager& EntityManager, FMassEntityHandle Entity, TArrayView<FColumnCreationInfo> DataColumns)
	{
		for (const FColumnCreationInfo& Info : DataColumns)
		{
			checkf(Info.ColumnType, TEXT("Column type is required for data column initialization."));
			// If ColumnType isn't a Mass fragment the view will be invalid so no need to check for that here.
			FStructView FragmentView = EntityManager.GetFragmentDataStruct(Entity, Info.ColumnType);
			if (FragmentView.IsValid())
			{
				ColumnCopyOrMoveCallback Constructor = Info.MoveConstructor ? Info.MoveConstructor : Info.CopyConstructor;
				ConstructOverFragment(*Info.ColumnType, Constructor, FragmentView.GetMemory(), Info.ColumnData);
			}
		}
	}

	void ConstructOverFragment(const UScriptStruct& ColumnType, ColumnCopyOrMoveCallback Constructor, void* Fragment, void* Source)
	{
		ColumnType.DestroyStruct(Fragment);
		Constructor(ColumnType, Fragment, Source);
	}

	void SecureDataColumnsToScratch(
		UE::Editor::DataStorage::FScratchBuffer& Scratch, TArrayView<FColumnCreationInfo> DataColumns)
	{
		for (FColumnCreationInfo& Info : DataColumns)
		{
			if (Info.bDataSecured)
			{
				continue;
			}
			checkf(Info.ColumnType && Info.CopyConstructor,
				TEXT("Column type and CopyConstructor are required to secure column data in the scratch buffer."));
			void* Storage = Scratch.ReserveStruct(*Info.ColumnType);
			ColumnCopyOrMoveCallback Constructor = Info.MoveConstructor ? Info.MoveConstructor : Info.CopyConstructor;
			Constructor(*Info.ColumnType, Storage, Info.ColumnData);
			Info.ColumnData = Storage;
			Info.bDataSecured = true;
		}
	}

	TArrayView<FColumnCreationInfo> CopyDataColumnsToScratch(
		UE::Editor::DataStorage::FScratchBuffer& Scratch, TConstArrayView<FColumnCreationInfo> DataColumns)
	{
		TArrayView<FColumnCreationInfo> ScratchColumns =
			Scratch.AllocateUninitializedArray<FColumnCreationInfo>(DataColumns.Num());
		FColumnCreationInfo* ScratchPtr = ScratchColumns.GetData();
		for (const FColumnCreationInfo& Info : DataColumns)
		{
			if (Info.bDataSecured)
			{
				// The column data bytes are already in stable storage (secured by SecureFn at commit time).
				// Copy only the FColumnCreationInfo metadata struct (ColumnData pointer, type, callbacks)
				// without re-allocating or re-copying the bytes it points to.
				*ScratchPtr = Info;
			}
			else
			{
				checkf(Info.ColumnType && Info.CopyConstructor,
					TEXT("Column type and CopyConstructor are required for deferred data column creation."));
				void* Storage = Scratch.ReserveStruct(*Info.ColumnType);
				ColumnCopyOrMoveCallback Constructor = Info.MoveConstructor ? Info.MoveConstructor : Info.CopyConstructor;
				Constructor(*Info.ColumnType, Storage, Info.ColumnData);
				ScratchPtr->ColumnType = Info.ColumnType;
				ScratchPtr->ColumnData = Storage;
				ScratchPtr->MoveConstructor = Info.MoveConstructor;
				ScratchPtr->CopyConstructor = Info.CopyConstructor;
				ScratchPtr->bDataSecured = true;
			}
			++ScratchPtr;
		}
		return ScratchColumns;
	}

	TArrayView<RowHandle> CopyRowHandlesToScratch(UE::Editor::DataStorage::FScratchBuffer& Scratch, FRowHandleArrayView Rows)
	{
		TArrayView<RowHandle> ScratchHandles = Scratch.AllocateUninitializedArray<RowHandle>(Rows.Num());
		FMemory::Memcpy(ScratchHandles.GetData(), Rows.GetData(), Rows.Num() * sizeof(RowHandle));
		return ScratchHandles;
	}

	TConstArrayView<const UScriptStruct*> CopyColumnTypesToScratch(
		UE::Editor::DataStorage::FScratchBuffer& Scratch, TConstArrayView<const UScriptStruct*> ColumnTypes)
	{
		TConstArrayView<const UScriptStruct*> Result;
		if (!ColumnTypes.IsEmpty())
		{
			TArrayView<const UScriptStruct*> ScratchTypes = Scratch.AllocateUninitializedArray<const UScriptStruct*>(ColumnTypes.Num());
			FMemory::Memcpy(ScratchTypes.GetData(), ColumnTypes.GetData(), ColumnTypes.NumBytes());
			Result = ScratchTypes;
		}
		return Result;
	}

	//
	// Execute-level free functions
	//

	void ExecuteAddColumns(FMassEntityManager& EntityManager, RowHandle Row, FMassElementBitSet ElementsToAdd)
	{
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (!Private::IsRowAlive(EntityManager, Entity, TEXT("ExecuteAddColumns")))
		{
			return;
		}
		FMassArchetypeCompositionDescriptor AddComposition(MoveTemp(ElementsToAdd));
		EntityManager.AddCompositionToEntity_GetDelta(FMassEntityHandle::FromNumber(Row.AsNumber()), AddComposition);
	}

	void ExecuteAddColumns(FMassEntityManager& EntityManager, FRowHandleArrayView Rows, FMassElementBitSet ElementsToAdd)
	{
		// Reserved-row validation for batch paths is handled inside ApplyBatchComposition via BuildEntityCollections.
		Private::ApplyBatchComposition(EntityManager, Rows, MoveTemp(ElementsToAdd), {});
	}

	void ExecuteAddColumnsWithData(FMassEntityManager& EntityManager, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumns, FMassElementBitSet ZeroInitializedElements)
	{
		// No composition-change API takes a per-fragment initializer, so each fragment is written after
		// the transition. AddFragmentToEntity takes one but handles a single fragment, so it would cost a move per column.
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (!Private::IsRowAlive(EntityManager, Entity, TEXT("ExecuteAddColumnsWithData")))
		{
			return;
		}
		ColumnsToBitSets(ZeroInitializedElements, DataColumns);

		if (ZeroInitializedElements.IsEmpty())
		{
			return;
		}

		// Defer observer notifications until all fragment data is initialized.
		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

		FMassArchetypeCompositionDescriptor AddComposition(MoveTemp(ZeroInitializedElements));
		EntityManager.AddCompositionToEntity_GetDelta(Entity, AddComposition);
		InitializeFragmentData(EntityManager, Entity, DataColumns);
		// ObserverLock destructs here. ResumeExecution then fires all buffered notifications
		// after fragment data is fully constructed.
	}

	void ExecuteAddColumnsWithData(FMassEntityManager& EntityManager, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumns, FMassElementBitSet ZeroInitializedElements,
		EDataColumnOwnership Ownership)
	{
		if (Rows.IsEmpty() || (DataColumns.IsEmpty() && ZeroInitializedElements.IsEmpty()))
		{
			return;
		}

		ColumnsToBitSets(ZeroInitializedElements, DataColumns);

		if (ZeroInitializedElements.IsEmpty())
		{
			return;
		}

		// Defer observer notifications until all fragment data is initialized, matching single-entity behaviour.
		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

		// Reserved-row validation for batch paths is handled inside ApplyBatchComposition via BuildEntityCollections.
		Private::ApplyBatchComposition(EntityManager, Rows, MoveTemp(ZeroInitializedElements), {});
		Private::InitializeDataColumnsFromColumnData(EntityManager, Rows, DataColumns, Ownership);
		// ObserverLock destructs here. ResumeExecution then fires all buffered notifications
		// after fragment data is fully constructed.
	}

	void ExecuteRemoveColumns(FMassEntityManager& EntityManager, RowHandle Row, FMassElementBitSet ElementsToRemove)
	{
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (!Private::IsRowAlive(EntityManager, Entity, TEXT("ExecuteRemoveColumns")))
		{
			return;
		}
		FMassArchetypeCompositionDescriptor RemoveComposition(MoveTemp(ElementsToRemove));
		EntityManager.RemoveCompositionFromEntity(Entity, RemoveComposition);
	}

	void ExecuteRemoveColumns(FMassEntityManager& EntityManager, FRowHandleArrayView Rows, FMassElementBitSet ElementsToRemove)
	{
		// Reserved-row validation for batch paths is handled inside ApplyBatchComposition via BuildEntityCollections.
		Private::ApplyBatchComposition(EntityManager, Rows, {}, MoveTemp(ElementsToRemove));
	}

	void ExecuteAddRemoveColumns(FMassEntityManager& EntityManager, RowHandle Row,
		FMassElementBitSet ElementsToAdd, FMassElementBitSet ElementsToRemove)
	{
		// Mass has no single-entity combined add+remove, so this goes through the batch composition API.
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (!Private::IsRowAlive(EntityManager, Entity, TEXT("ExecuteAddRemoveColumns")))
		{
			return;
		}
		FMassArchetypeEntityCollection EntityCollection(EntityManager.GetArchetypeForEntity(Entity), 
			TConstArrayView<FMassEntityHandle>(&Entity, 1), FMassArchetypeEntityCollection::NoDuplicates);
		TConstArrayView<FMassArchetypeEntityCollection> EntityCollections(&EntityCollection, 1);
		
		EntityManager.BatchChangeCompositionForEntities(
			EntityCollections, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
	}

	void ExecuteAddRemoveColumns(FMassEntityManager& EntityManager, FRowHandleArrayView Rows,
		FMassElementBitSet ElementsToAdd, FMassElementBitSet ElementsToRemove)
	{
		// Reserved-row validation for batch paths is handled inside ApplyBatchComposition via BuildEntityCollections.
		Private::ApplyBatchComposition(EntityManager, Rows, MoveTemp(ElementsToAdd), MoveTemp(ElementsToRemove));
	}

	void ExecuteAddRemoveColumnsWithData(FMassEntityManager& EntityManager, RowHandle Row,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd,
		FMassElementBitSet ZeroInitializedElements, FMassElementBitSet ElementsToRemove)
	{
		// No composition-change API takes a per-fragment initializer, so each fragment is written after the transition.
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (!Private::IsRowAlive(EntityManager, Entity, TEXT("ExecuteAddRemoveColumnsWithData")))
		{
			return;
		}

		ColumnsToBitSets(ZeroInitializedElements, DataColumnsToAdd);

		if (ZeroInitializedElements.IsEmpty() && ElementsToRemove.IsEmpty())
		{
			return;
		}

		// Defer observer notifications until all fragment data is initialized.
		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

		// Mass has no single-entity combined add+remove API, so BatchChangeCompositionForEntities is the
		// only path. The collection is built directly rather than through the lookup table, since the
		// caller has already established the entity is active.
		FMassArchetypeEntityCollection EntityCollection(
			EntityManager.GetArchetypeForEntity(Entity),
			TConstArrayView<FMassEntityHandle>(&Entity, 1),
			FMassArchetypeEntityCollection::NoDuplicates);
		TConstArrayView<FMassArchetypeEntityCollection> EntityCollections(&EntityCollection, 1);
		EntityManager.BatchChangeCompositionForEntities(
			EntityCollections, MoveTemp(ZeroInitializedElements), MoveTemp(ElementsToRemove));

		InitializeFragmentData(EntityManager, Entity, DataColumnsToAdd);
		// ObserverLock destructs here. ResumeExecution then fires all buffered notifications
		// after fragment data is fully constructed.
	}

	void ExecuteAddRemoveColumnsWithData(FMassEntityManager& EntityManager, FRowHandleArrayView Rows,
		TArrayView<FColumnCreationInfo> DataColumnsToAdd,
		FMassElementBitSet ZeroInitializedElements, FMassElementBitSet ElementsToRemove,
		EDataColumnOwnership Ownership)
	{
		if (Rows.IsEmpty())
		{
			return;
		}

		ColumnsToBitSets(ZeroInitializedElements, DataColumnsToAdd);

		if (ZeroInitializedElements.IsEmpty() && ElementsToRemove.IsEmpty())
		{
			return;
		}

		// Defer observer notifications until all fragment data is initialized, matching single-entity behaviour.
		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

		// Reserved-row validation for batch paths is handled inside ApplyBatchComposition via BuildEntityCollections.
		Private::ApplyBatchComposition(EntityManager, Rows, MoveTemp(ZeroInitializedElements), MoveTemp(ElementsToRemove));

		if (!DataColumnsToAdd.IsEmpty())
		{
			Private::InitializeDataColumnsFromColumnData(EntityManager, Rows, DataColumnsToAdd, Ownership);
		}
		// ObserverLock destructs here. ResumeExecution then fires all buffered notifications
		// after fragment data is fully constructed.
	}

} // namespace UE::Editor::DataStorage::Queries
