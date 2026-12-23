// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Queries/StagedColumnRegistry.h"

#include <atomic>

#include "Algo/Compare.h"
#include "Algo/NoneOf.h"
#include "Async/ParallelFor.h"
#include "Async/UniqueLock.h"
#include "AutoRTFM.h"
#include "DataStorage/Features.h"
#include "DataStorage/RowHandle.h"
#include "DataStorage/RowSort.h"
#include "Elements/Framework/ColumnOperationBuilder.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTLS.h"
#include "Mass/EntityUtils.h"
#include "Misc/MemStack.h"
#include "Queries/QueryContextCapabilities/ColumnManagement.h"
#include "Queries/QueryContextCapabilities/ColumnOperations.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "TypedElementDatabaseCommandBuffer.h"
#include "TypedElementDatabaseEnvironment.h"
#include "TypedElementDatabaseScratchBuffer.h"
#include "TypedElementDataStorageProfilingMacros.h"

static TAutoConsoleVariable<int32> CVarStagedColumnRegistryBatchThreshold(
	TEXT("TEDS.Feature.StagedColumnRegistry.BatchThreshold"), 8,
	TEXT("Minimum number of pending rows in FStagedColumnRegistry before FlushAll uses batch "
		"composition change. Below this threshold the per-row path is used instead."));

TRACE_DECLARE_INT_COUNTER(COUNTER_StagedColumnRegistry_FlushAllEntries, TEXT("TedsCore/StagedColumnRegistry/FlushAll/Entries"));

namespace UE::Editor::DataStorage::Queries
{
	namespace Private
	{
		struct FCompositionKey
		{
			const FMassElementBitSet* ElementsToAdd = nullptr;
			const FMassElementBitSet* ElementsToRemove = nullptr;
			uint32 PrecalculatedHash = 0;

			bool operator==(const FCompositionKey& Other) const
			{
				return *ElementsToAdd == *Other.ElementsToAdd && *ElementsToRemove == *Other.ElementsToRemove;
			}

			friend uint32 GetTypeHash(const FCompositionKey& Key)
			{
				return Key.PrecalculatedHash;
			}
		};

		/** The column lists of a staged record. Records with equal lists share one FStagedColumnSet during a flush. */
		struct FStagedColumnLists
		{
			TConstArrayView<FColumnCreationInfo> DataColumns;
			TConstArrayView<const UScriptStruct*> ZeroInitColumns;
			TConstArrayView<const UScriptStruct*> RemoveColumns;
		};

		/** The element bits for one set of staged columns, converted once per flush for every record staging those columns. */
		struct FStagedColumnSet
		{
			/** The lists of the first record staging these columns. */
			FStagedColumnLists Columns;
			FMassElementBitSet ElementsToAdd;
			FMassElementBitSet ElementsToRemove;
		};

		struct FStagedColumnSetKeyFuncs : BaseKeyFuncs<FStagedColumnSet, FStagedColumnLists>
		{
			static const FStagedColumnLists& GetSetKey(const FStagedColumnSet& Set)
			{
				return Set.Columns;
			}

			static bool Matches(const FStagedColumnLists& Columns, const FStagedColumnLists& Other)
			{
				return Algo::CompareBy(Columns.DataColumns, Other.DataColumns, &FColumnCreationInfo::ColumnType)
					&& Algo::Compare(Columns.ZeroInitColumns, Other.ZeroInitColumns)
					&& Algo::Compare(Columns.RemoveColumns, Other.RemoveColumns);
			}

			static uint32 GetKeyHash(const FStagedColumnLists& Columns)
			{
				// The list sizes keep the same type in different lists, such as an add and a remove, from hashing the same.
				uint32 Hash = HashCombineFast(GetTypeHash(Columns.DataColumns.Num()), GetTypeHash(Columns.ZeroInitColumns.Num()));
				Hash = HashCombineFast(Hash, GetTypeHash(Columns.RemoveColumns.Num()));
				for (const FColumnCreationInfo& Column : Columns.DataColumns)
				{
					Hash = HashCombineFast(Hash, GetTypeHash(Column.ColumnType));
				}
				for (const UScriptStruct* Column : Columns.ZeroInitColumns)
				{
					Hash = HashCombineFast(Hash, GetTypeHash(Column));
				}
				for (const UScriptStruct* Column : Columns.RemoveColumns)
				{
					Hash = HashCombineFast(Hash, GetTypeHash(Column));
				}
				return Hash;
			}
		};

		/** Nothing is removed during a flush, so a set's id stays valid as sets are added and serves as a record's BitsIndex. */
		using FStagedColumnSets = TSet<FStagedColumnSet, FStagedColumnSetKeyFuncs, TInlineSetAllocator<16>>;
	} // namespace Private

	FStagedColumnRegistry::FStagedColumnRegistry()
		: TlsSlot(FPlatformTLS::AllocTlsSlot())
	{
		static_assert(sizeof(FRecordBlock) <= RecordBlockSize);
		static_assert(sizeof(FRecordBlock) <= FScratchBuffer::MaxAllocationSize());
		static_assert(sizeof(FRelationRecordBlock) <= RecordBlockSize);
		checkf(FPlatformTLS::IsValidTlsSlot(TlsSlot), TEXT("FStagedColumnRegistry could not allocate a TLS slot."));
	}

	FStagedColumnRegistry::~FStagedColumnRegistry()
	{
		FPlatformTLS::FreeTlsSlot(TlsSlot);
	}

	void FStagedColumnRegistry::Stage(FScratchBuffer& Scratch, RowHandle Row, const FColumnOperationState& Ops)
	{
		FStagedRecord& Record = AddRecord(Scratch);
		Record.SingleRow = Row;
		// Records never move once added to a block, so the view can point into the record itself.
		Record.Rows = TConstArrayView<RowHandle>(&Record.SingleRow, 1);
		Record.DataColumns = CopyDataColumnsToScratch(Scratch, Ops.DataColumns);
		Record.ZeroInitColumns = CopyColumnTypesToScratch(Scratch, Ops.ZeroInitColumns);
		Record.RemoveColumns = CopyColumnTypesToScratch(Scratch, Ops.RemoveColumns);
		Record.OperationFlags = Ops.OperationFlags;
		Record.bOverridesRemovals = false;
	}

	void FStagedColumnRegistry::Stage(FScratchBuffer& Scratch, FRowHandleArrayView Rows, const FColumnOperationState& Ops)
	{
		if (!Rows.IsEmpty())
		{
			FStagedRecord& Record = AddRecord(Scratch);
			Record.SingleRow = InvalidRowHandle;
			Record.Rows = CopyRowHandlesToScratch(Scratch, Rows);
			Record.DataColumns = CopyDataColumnsToScratch(Scratch, Ops.DataColumns);
			// Every row shares one secured value, and FlushAll fans the entries out with ParallelFor, so the order is undefined
			// and no entry can be the last reader. InitializeFragmentData prefers MoveConstructor whenever one is set, so
			// clearing it is what forces each entry to copy.
			for (FColumnCreationInfo& Info : Record.DataColumns)
			{
				Info.MoveConstructor = nullptr;
			}
			Record.ZeroInitColumns = CopyColumnTypesToScratch(Scratch, Ops.ZeroInitColumns);
			Record.RemoveColumns = CopyColumnTypesToScratch(Scratch, Ops.RemoveColumns);
			Record.OperationFlags = Ops.OperationFlags;
			Record.bOverridesRemovals = false;
		}
	}

	void FStagedColumnRegistry::StageLeaveStamp(FScratchBuffer& Scratch, FRowHandleArrayView Rows, const UScriptStruct* Column)
	{
		FStagedRecord& Record = AddRecord(Scratch);
		Record.Rows = CopyRowHandlesToScratch(Scratch, Rows);
		Record.DataColumns = {};
		Record.ZeroInitColumns = CopyColumnTypesToScratch(Scratch, MakeConstArrayView(&Column, 1));
		Record.RemoveColumns = {};
		Record.SingleRow = InvalidRowHandle;
		Record.OperationFlags = EColumnOperationFlags::HasZeroInit;
		Record.bOverridesRemovals = true;
	}

	void FStagedColumnRegistry::StageRelations(FScratchBuffer& Scratch, TConstArrayView<RowHandle> Rows,
		TConstArrayView<FRelationToLeave> RelationsToLeave, TConstArrayView<FRelationToCreate> RelationsToCreate)
	{
		if (!Rows.IsEmpty() && (!RelationsToLeave.IsEmpty() || !RelationsToCreate.IsEmpty()))
		{
			AddRelationRecord(Scratch) = FStagedRelationRecord
			{
				.Rows = Rows,
				.RelationsToLeave = RelationsToLeave,
				.RelationsToCreate = RelationsToCreate
			};
		}
	}

	bool FStagedColumnRegistry::IsEmpty() const
	{
		checkf(IsInGameThread(), TEXT("FStagedColumnRegistry::IsEmpty has to be called from the game thread."));

		UE::TUniqueLock Lock(StandInsLock);
		return Algo::NoneOf(StandIns,
			[](const TUniquePtr<FThreadStandIn>& StandIn)
			{
				// A block kept from the previous flush stays empty until the thread stages again.
				return (StandIn->NewestBlock != nullptr && StandIn->NewestBlock->Num > 0)
					|| (StandIn->NewestRelationBlock != nullptr && StandIn->NewestRelationBlock->Num > 0);
			});
	}

	void FStagedColumnRegistry::FlushAll(FEnvironment& Environment, FScratchBuffer& Scratch)
	{
		// FlushAll runs on the game thread outside phase execution, reached through FEnvironment::FlushDeferred when the
		// outermost call scope closes, at phase finalization and at the end of the update cycle.
		checkf(IsInGameThread(), TEXT("FStagedColumnRegistry::FlushAll has to be called from the game thread."));

		// The staged scopes leave their relations before the staged column changes are applied and create them afterwards, so the rows
		// have the relation's tag by then. Changes that observers stage while the relations are left are collected with the staged
		// column changes of this pass. Changes staged after that wait for the next pass of the flush loop. The relation records and the
		// prepared relation changes live on the mem stack until they're applied.
		FMemMark Mark(FMemStack::Get());
		TConstArrayView<FStagedRelationRecord> RelationRecords = TakeRelationRecords();
		// The lookup only fails after the data storage is unregistered at shutdown, and the relation changes are dropped then.
		ICoreProvider* Provider = !RelationRecords.IsEmpty() ? GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName) : nullptr;
		FTedsRelationAdapter& RelationAdapter = Environment.GetRelationAdapter();
		// The relation changes prepared for this flush. Each round below combines the creations of the rounds before it with its own
		// changes, so the last round's result holds every creation to apply. Most flushes have one round.
		FTedsRelationAdapter::FPreparedRelationChanges RelationChanges;
		// The staged column changes give the rows and the other rows of the new pairs their changed columns, so one observer lock
		// holds those notifications until the pairs exist, as a direct column change with relations does. Only additive
		// notifications are held.
		TSharedPtr<FMassObserverManager::FObserverLock> ObserverLock;
		if (Provider)
		{
			ObserverLock = Environment.GetMassEntityManager().GetOrMakeObserversLock();
			// Leaving a pair destroys its relation row, whose removal observers run right away and can stage relation changes of
			// their own. Their column changes are collected with this pass's, so their relation changes are taken in another round
			// here instead of in the next pass, which would add a row's relation tag before its pair exists. They were staged after the
			// earlier rounds' changes, so the creations those rounds hold are combined with them, and a later leave or exclusive
			// creation on a row still wins.
			do
			{
				RelationChanges =
					RelationAdapter.PrepareStagedRelationChanges(Environment, *Provider, RelationRecords, RelationChanges.Creations);
				FTedsRelationAdapter::FRowStamps LeaveStamps;
				RelationAdapter.ApplyStagedLeaves(Environment, *Provider, RelationChanges, LeaveStamps);
				// The rows that left a pair get their changed columns with their other staged column changes below, so they move once. Leaving
				// a pair is a newer change than the ones removing its changed column would clear, so a removal staged next to it doesn't win.
				FTedsRelationAdapter::ForEachStampedColumn(LeaveStamps,
					[this, &Scratch](const UScriptStruct* Column, FRowHandleArrayView StampedRows)
					{
						StageLeaveStamp(Scratch, StampedRows, Column);
					});
				RelationRecords = TakeRelationRecords();
			}
			while (!RelationRecords.IsEmpty());

			// The other row of each new pair gets the relation's tag and its changed column with its other staged column changes, so it
			// moves once. It's decided once every round is combined rather than when the scope staged, so a row that's still reserved, or a
			// creation a later change on the same row dropped, doesn't get the tag without a pair. The checks match CreateRelationForRows.
			const FRelationToCreate* LastStaged = nullptr;
			for (const FTedsRelationAdapter::FStagedCreation& Create : RelationChanges.Creations)
			{
				const FRelationToCreate& Relation = *Create.Relation;
				const bool bSameAsLast = LastStaged && LastStaged->RelationType == Relation.RelationType
					&& LastStaged->Match == Relation.Match && LastStaged->OtherRow == Relation.OtherRow;
				const UScriptStruct* RelationTag = RelationAdapter.GetRelationTag(Relation.RelationType);
				if (!bSameAsLast && RelationTag && Create.Row != Relation.OtherRow && Provider->IsRowAssigned(Create.Row)
					&& Provider->IsRowAssigned(Relation.OtherRow))
				{
					FColumnOperationState Ops;
					Ops.ZeroInitColumns.Add(RelationTag);
					const UScriptStruct* OtherRowChanged = Relation.Match == ERelationMatch::SubjectOf
						? RelationAdapter.GetObjectChangedColumn(Relation.RelationType)
						: RelationAdapter.GetSubjectChangedColumn(Relation.RelationType);
					if (OtherRowChanged)
					{
						Ops.ZeroInitColumns.Add(OtherRowChanged);
					}
					Ops.OperationFlags = EColumnOperationFlags::HasZeroInit;
					Stage(Scratch, Relation.OtherRow, Ops);
					LastStaged = &Relation;
				}
			}
		}

		// Remove observers fire synchronously during the composition changes below and may stage further ops. CollectEntries has
		// already copied every record out and emptied the blocks, so those ops overwrite the old records in place, and the flush
		// loop picks them up on its next pass.
#if DO_CHECK
		// The collection check uses a shared atomic, so it is disabled in closed transactions.
		if (!AutoRTFM::IsClosed())
		{
			bIsCollecting.store(true, std::memory_order_relaxed);
		}
#endif
		TArrayView<FStagedColumnEntry> ActiveEntryView = CollectEntries(Scratch);
#if DO_CHECK
		if (!AutoRTFM::IsClosed())
		{
			bIsCollecting.store(false, std::memory_order_relaxed);
		}
#endif
		const int32 ActiveEntries = ActiveEntryView.Num();
		if (ActiveEntries > 0)
		{
			TEDS_EVENT_SCOPE("StagedColumnRegistry::FlushAll");
			TRACE_COUNTER_SET(COUNTER_StagedColumnRegistry_FlushAllEntries, ActiveEntries);
			ApplyEntries(Environment.GetMassEntityManager(), Environment.GetDirectDeferredCommands(), ActiveEntryView);
		}

		// Creations are only prepared when Provider was found, which the static analysis cannot follow.
		if (Provider && !RelationChanges.Creations.IsEmpty())
		{
			RelationAdapter.ApplyStagedCreations(Environment, *Provider, RelationChanges);
		}
	}

	void FStagedColumnRegistry::ApplyEntries(FMassEntityManager& EntityManager, Legacy::FCommandBuffer& DeferredCommands,
		TArrayView<FStagedColumnEntry> Entries)
	{
		checkf(IsInGameThread(), TEXT("FStagedColumnRegistry::ApplyEntries has to be called from the game thread."));

		// A row that is still reserved gets the same treatment as a direct call on a reserved row. Data goes through the row-view
		// overloads because those register it as shared, and a batch scope hands several rows the same secured value.
		auto QueueReservedRow = [&DeferredCommands](FStagedColumnEntry& Entry)
		{
			const RowHandle Row{ Entry.Entity.AsNumber() };
			if (!Entry.DataColumns.IsEmpty())
			{
				// The data column types are added through the data columns, which leaves the zero-initialized ones.
				FMassElementBitSet ZeroInit = MoveTemp(Entry.ElementsToAdd);
				for (const FColumnCreationInfo& Info : Entry.DataColumns)
				{
					ZeroInit.Remove(Info.ColumnType);
				}
				const FRowHandleArrayView RowView(&Row, 1, FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique);
				if (Entry.ElementsToRemove.IsEmpty())
				{
					DeferredCommands.Queue_AddColumnsWithDataCommand(RowView, Entry.DataColumns, MoveTemp(ZeroInit));
				}
				else
				{
					DeferredCommands.Queue_AddRemoveColumnsWithDataCommand(
						RowView, Entry.DataColumns, MoveTemp(ZeroInit), MoveTemp(Entry.ElementsToRemove));
				}
			}
			else if (!Entry.ElementsToAdd.IsEmpty() && !Entry.ElementsToRemove.IsEmpty())
			{
				DeferredCommands.Queue_AddRemoveColumnsCommand(
					TConstArrayView<RowHandle>(&Row, 1), MoveTemp(Entry.ElementsToAdd), MoveTemp(Entry.ElementsToRemove));
			}
			else if (!Entry.ElementsToAdd.IsEmpty())
			{
				DeferredCommands.Queue_AddColumnsCommand(Row, MoveTemp(Entry.ElementsToAdd));
			}
			else if (!Entry.ElementsToRemove.IsEmpty())
			{
				DeferredCommands.Queue_RemoveColumnsCommand(Row, MoveTemp(Entry.ElementsToRemove));
			}
		};

		if (Entries.Num() < CVarStagedColumnRegistryBatchThreshold.GetValueOnGameThread())
		{
			// One lock for the whole loop, so observers see the same state here as on the batch path below
			// rather than firing between rows.
			TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();
			for (FStagedColumnEntry& Entry : Entries)
			{
				if (EntityManager.IsEntityActive(Entry.Entity))
				{
					FColumnManagementContextCapability::ApplyColumnOps(EntityManager, FTedsRowHandle{ Entry.Entity.AsNumber() },
						Entry.DataColumns, MoveTemp(Entry.ElementsToAdd), MoveTemp(Entry.ElementsToRemove));
				}
				else if (EntityManager.IsEntityValid(Entry.Entity))
				{
					QueueReservedRow(Entry);
				}
				Entry.Reset();
			}
			return;
		}

		// Group entries by composition change signature so each table transition fires once per group.
		// FCompositionKey holds pointers into Entries (stable during flush) to avoid copying bitsets on lookup.
		using GroupMapTable = TMap<Private::FCompositionKey, TArray<FStagedColumnEntry*, TInlineAllocator<32>>>;
		GroupMapTable GroupMap;

		{
			auto GroupEntry = [Entries, &EntityManager](GroupMapTable& Groups, int32 Index)
			{
				FStagedColumnEntry& Entry = Entries[Index];
				if (!EntityManager.IsEntityActive(Entry.Entity))
				{
					return EntityManager.IsEntityValid(Entry.Entity);
				}

				const uint32 ElementsHash = HashCombineFast(GetTypeHash(Entry.ElementsToAdd), GetTypeHash(Entry.ElementsToRemove));
				Groups.FindOrAdd(Private::FCompositionKey
					{
						&Entry.ElementsToAdd,
						&Entry.ElementsToRemove,
						ElementsHash
					}).Add(&Entry);
				return false;
			};

			bool bHasReservedRows = false;
			if (AutoRTFM::IsClosed())
			{
				for (int32 Index = 0; Index < Entries.Num(); ++Index)
				{
					bHasReservedRows |= GroupEntry(GroupMap, Index);
				}
			}
			else
			{
				TArray<GroupMapTable> ThreadLocalGroupMaps;
				std::atomic<bool> bHasReservedRowsAtomic = false;
				ParallelForWithTaskContext(TEXT("FStagedColumnRegistry::FlushAll: Distributed hash calculations"), ThreadLocalGroupMaps, Entries.Num(), 64,
					[&GroupEntry, &bHasReservedRowsAtomic](GroupMapTable& Groups, int32 Index)
					{
						if (GroupEntry(Groups, Index))
						{
							bHasReservedRowsAtomic.store(true, std::memory_order_relaxed);
						}
					});
				bHasReservedRows = bHasReservedRowsAtomic.load(std::memory_order_relaxed);

				for (GroupMapTable& ThreadLocalGroup : ThreadLocalGroupMaps)
				{
					for (TPair<Private::FCompositionKey, TArray<FStagedColumnEntry*, TInlineAllocator<32>>>& Pair : ThreadLocalGroup)
					{
						GroupMap.FindOrAdd(Pair.Key).Append(MoveTemp(Pair.Value));
					}
				}
			}

			// The command buffer isn't thread-safe, so reserved rows are queued here rather than inside the parallel pass.
			if (bHasReservedRows)
			{
				for (FStagedColumnEntry& Entry : Entries)
				{
					if (!EntityManager.IsEntityActive(Entry.Entity) && EntityManager.IsEntityValid(Entry.Entity))
					{
						QueueReservedRow(Entry);
					}
				}
			}
		}

		TSharedRef<FMassObserverManager::FObserverLock> ObserverLock = EntityManager.GetOrMakeObserversLock();

		TArray<FMassEntityHandle, TInlineAllocator<32>> EntityHandles;
		TArray<FMassArchetypeEntityCollection> EntityCollections;
		for (TPair<Private::FCompositionKey, TArray<FStagedColumnEntry*, TInlineAllocator<32>>>& GroupPair : GroupMap)
		{
			EntityHandles.Reset();
			EntityCollections.Reset();

			const Private::FCompositionKey& Key = GroupPair.Key;
			TArray<FStagedColumnEntry*, TInlineAllocator<32>>& GroupEntries = GroupPair.Value;

			EntityHandles.Reserve(GroupEntries.Num());
			for (FStagedColumnEntry* Entry : GroupEntries)
			{
				EntityHandles.Add(Entry->Entity);
			}

			UE::Mass::Utils::CreateEntityCollections(EntityManager, EntityHandles, FMassArchetypeEntityCollection::NoDuplicates, EntityCollections);
			EntityManager.BatchChangeCompositionForEntities(EntityCollections, *Key.ElementsToAdd, *Key.ElementsToRemove);
		}

		ParallelFor(TEXT("FStagedColumnRegistry::FlushAll: Data init and entry reset"), Entries.Num(), 64,
			[Entries, &EntityManager](int32 Index)
			{
				FStagedColumnEntry& Entry = Entries[Index];
				if (EnumHasAnyFlags(Entry.OperationFlags, EColumnOperationFlags::HasData) &&
					EntityManager.IsEntityActive(Entry.Entity))
				{
					InitializeFragmentData(EntityManager, Entry.Entity, Entry.DataColumns);
				}
				// Reset while the entry is hot in cache rather than in a separate Reset() pass.
				Entry.Reset();
			}, EParallelForFlags::Unbalanced);
		// Unbalanced because entries without data skip InitializeFragmentData, making those tasks
		// much faster than tasks that need to write fragment memory.
	}

	TConstArrayView<FStagedColumnRegistry::FStagedRelationRecord> FStagedColumnRegistry::TakeRelationRecords()
	{
		checkf(IsInGameThread(), TEXT("FStagedColumnRegistry::TakeRelationRecords has to be called from the game thread."));

		TArrayView<FStagedRelationRecord> Records;
		// The relation records are taken in a pass of their own, before CollectEntries collects the column records. In between, the rows
		// that leave a pair have their changed columns staged, so they're applied in the same change as the other staged columns. Taking
		// the relation records along with the column records would leave those for the next pass of the flush loop, which moves the rows
		// again.
		UE::TUniqueLock Lock(StandInsLock);
#if DO_CHECK
		// The collection check uses a shared atomic, so it is disabled in closed transactions.
		if (!AutoRTFM::IsClosed())
		{
			bIsCollecting.store(true, std::memory_order_relaxed);
		}
#endif
		int32 NumRecords = 0;
		for (const TUniquePtr<FThreadStandIn>& StandIn : StandIns)
		{
			for (const FRelationRecordBlock* Block = StandIn->NewestRelationBlock; Block; Block = Block->Previous)
			{
				NumRecords += Block->Num;
			}
		}

		if (NumRecords > 0)
		{
			static_assert(std::is_trivially_destructible_v<FStagedRelationRecord>, "Popping the mem stack doesn't destruct the records.");
			static_assert(std::is_trivially_copyable_v<FStagedRelationRecord>, "The records are copied to the mem stack with Memcpy.");
			Records = TArrayView<FStagedRelationRecord>(
				New<FStagedRelationRecord>(FMemStack::Get(), NumRecords, alignof(FStagedRelationRecord)), NumRecords);
			// Each thread's blocks are linked newest first, so its records are written from the back of its range to keep them in the
			// order the thread staged them.
			FStagedRelationRecord* ThreadEnd = Records.GetData();
			for (TUniquePtr<FThreadStandIn>& StandIn : StandIns)
			{
				for (const FRelationRecordBlock* Block = StandIn->NewestRelationBlock; Block; Block = Block->Previous)
				{
					ThreadEnd += Block->Num;
				}
				FStagedRelationRecord* Destination = ThreadEnd;
				for (const FRelationRecordBlock* Block = StandIn->NewestRelationBlock; Block; Block = Block->Previous)
				{
					Destination -= Block->Num;
					FMemory::Memcpy(Destination, Block->Records, Block->Num * sizeof(FStagedRelationRecord));
				}
				// The newest block is kept for the thread's next records, the same as the column records.
				if (FRelationRecordBlock* NewestBlock = StandIn->NewestRelationBlock)
				{
					NewestBlock->Num = 0;
					NewestBlock->Previous = nullptr;
				}
			}
		}
#if DO_CHECK
		if (!AutoRTFM::IsClosed())
		{
			bIsCollecting.store(false, std::memory_order_relaxed);
		}
#endif
		return Records;
	}

	void FStagedColumnRegistry::ReleaseBlocks()
	{
		checkf(IsInGameThread(), TEXT("FStagedColumnRegistry::ReleaseBlocks has to be called from the game thread."));

		UE::TUniqueLock Lock(StandInsLock);
		for (TUniquePtr<FThreadStandIn>& StandIn : StandIns)
		{
			checkf(!StandIn->NewestBlock || StandIn->NewestBlock->Num == 0,
				TEXT("FStagedColumnRegistry released its record blocks while records were still staged."));
			checkf(!StandIn->NewestRelationBlock || StandIn->NewestRelationBlock->Num == 0,
				TEXT("FStagedColumnRegistry released its relation record blocks while relation changes were still staged."));
			StandIn->NewestBlock = nullptr;
			StandIn->NewestRelationBlock = nullptr;
		}
	}

	void FStagedColumnRegistry::FStagedColumnEntry::Reset()
	{
		DataColumns.Reset();
		OperationFlags = EColumnOperationFlags::None;
		ElementsToAdd.Reset();
		ElementsToRemove.Reset();
		Entity = {};
	}

	FStagedColumnRegistry::FThreadStandIn& FStagedColumnRegistry::GetThreadStandIn()
	{
		FThreadStandIn* StandIn = static_cast<FThreadStandIn*>(FPlatformTLS::GetTlsValue(TlsSlot));
		// A newly allocated slot reads as null on every thread, which is what tells a thread it has no stand-in yet.
		if (!StandIn)
		{
			UE::TUniqueLock Lock(StandInsLock);
			StandIn = StandIns.Emplace_GetRef(MakeUnique<FThreadStandIn>()).Get();
			FPlatformTLS::SetTlsValue(TlsSlot, StandIn);
		}
		return *StandIn;
	}

	FStagedColumnRegistry::FStagedRecord& FStagedColumnRegistry::AddRecord(FScratchBuffer& Scratch)
	{
#if DO_CHECK
		if (!AutoRTFM::IsClosed())
		{
			checkf(!bIsCollecting.load(std::memory_order_relaxed),
				TEXT("Columns were staged while FStagedColumnRegistry was collecting staged records."));
		}
#endif

		FThreadStandIn& StandIn = GetThreadStandIn();
		FRecordBlock* Block = StandIn.NewestBlock;
		if (!Block || Block->Num == RecordBlockCapacity)
		{
			FRecordBlock* NewBlock = Scratch.AllocateUninitialized<FRecordBlock>();
			NewBlock->Previous = Block;
			NewBlock->Num = 0;
			StandIn.NewestBlock = NewBlock;
			Block = NewBlock;
		}
		return Block->Records[Block->Num++];
	}

	FStagedColumnRegistry::FStagedRelationRecord& FStagedColumnRegistry::AddRelationRecord(FScratchBuffer& Scratch)
	{
#if DO_CHECK
		if (!AutoRTFM::IsClosed())
		{
			checkf(!bIsCollecting.load(std::memory_order_relaxed),
				TEXT("Relation changes were staged while FStagedColumnRegistry was collecting staged records."));
		}
#endif

		FThreadStandIn& StandIn = GetThreadStandIn();
		FRelationRecordBlock* Block = StandIn.NewestRelationBlock;
		if (!Block || Block->Num == RelationRecordBlockCapacity)
		{
			FRelationRecordBlock* NewBlock = Scratch.AllocateUninitialized<FRelationRecordBlock>();
			NewBlock->Previous = Block;
			NewBlock->Num = 0;
			StandIn.NewestRelationBlock = NewBlock;
			Block = NewBlock;
		}
		return Block->Records[Block->Num++];
	}

	TArrayView<FStagedColumnRegistry::FStagedColumnEntry> FStagedColumnRegistry::CollectEntries(FScratchBuffer& Scratch)
	{
		TEDS_EVENT_SCOPE("StagedColumnRegistry::CollectEntries");

		// The row records and the sort buffer come from the scratch buffer, so a loading spike doesn't stay allocated after the
		// scratch buffer recycles.
		TArrayView<FRowRecord> RowRecords;
		// Converting a column type to its bit registers the type the first time, which isn't safe while the merge below runs in
		// parallel. So every distinct set of staged columns is converted here once and the merge only combines the results.
		Private::FStagedColumnSets ColumnSets;
		{
			UE::TUniqueLock Lock(StandInsLock);

			// First count the rows across every thread's records, so the row records can be allocated in one go.
			int32 NumRowRecords = 0;
			for (const TUniquePtr<FThreadStandIn>& StandIn : StandIns)
			{
				for (const FRecordBlock* Block = StandIn->NewestBlock; Block; Block = Block->Previous)
				{
					for (const FStagedRecord& Record : TConstArrayView<FStagedRecord>(Block->Records, Block->Num))
					{
						NumRowRecords += Record.Rows.Num();
					}
				}
			}

			// Next is pairing every staged row with the record it came from and giving each record its column set, after which each
			// thread's blocks are handed back. Each thread's records are paired newest first, so the sort below keeps them in that order
			// within a row.
			if (NumRowRecords > 0)
			{
				RowRecords = Scratch.AllocateUninitializedArray<FRowRecord>(NumRowRecords);
			}
			FRowRecord* NextRowRecord = RowRecords.GetData();
			Private::FStagedColumnLists PreviousColumns;
			int32 PreviousBitsIndex = INDEX_NONE;
			for (TUniquePtr<FThreadStandIn>& StandIn : StandIns)
			{
				for (FRecordBlock* Block = StandIn->NewestBlock; Block; Block = Block->Previous)
				{
					for (int32 RecordIndex = Block->Num - 1; RecordIndex >= 0; --RecordIndex)
					{
						FStagedRecord& Record = Block->Records[RecordIndex];
						const Private::FStagedColumnLists Columns
						{
							.DataColumns = Record.DataColumns,
							.ZeroInitColumns = Record.ZeroInitColumns,
							.RemoveColumns = Record.RemoveColumns
						};
						// A scope that stages per row leaves a run of records with the same columns, which skips the lookup.
						if (PreviousBitsIndex == INDEX_NONE || !Private::FStagedColumnSetKeyFuncs::Matches(Columns, PreviousColumns))
						{
							const uint32 Hash = Private::FStagedColumnSetKeyFuncs::GetKeyHash(Columns);
							FSetElementId SetId = ColumnSets.FindIdByHash(Hash, Columns);
							if (!SetId.IsValidId())
							{
								Private::FStagedColumnSet NewSet{ .Columns = Columns };
								ColumnsToBitSets(NewSet.ElementsToAdd, Columns.DataColumns);
								ColumnsToBitSets(NewSet.ElementsToAdd, Columns.ZeroInitColumns);
								ColumnsToBitSets(NewSet.ElementsToRemove, Columns.RemoveColumns);
								SetId = ColumnSets.AddByHash(Hash, MoveTemp(NewSet));
							}
							PreviousColumns = Columns;
							PreviousBitsIndex = SetId.AsInteger();
						}
						Record.BitsIndex = PreviousBitsIndex;
						for (RowHandle Row : Record.Rows)
						{
							*NextRowRecord = FRowRecord{ .Row = Row, .Record = &Record };
							++NextRowRecord;
						}
					}
				}
				// The newest block is kept for the thread's next records. Its current records stay intact until the merge below
				// has read them, because nothing stages during collection, and the merge copies out everything an entry needs.
				if (FRecordBlock* NewestBlock = StandIn->NewestBlock)
				{
					NewestBlock->Num = 0;
					NewestBlock->Previous = nullptr;
				}
			}
		}

		int32 NumEntries = 0;
		const int32 NumRowRecords = RowRecords.Num();
		if (NumRowRecords > 0)
		{
			// Next is sorting by row, so all records for one row end up next to each other.
			// The sort is stable, which keeps each thread's newest record first within a row. The buffer only comes from Scratch
			// when the sort needs one.
			TArrayView<FRowRecord> SortBuffer;
			if (NumRowRecords >= GetRowSortRadixThreshold())
			{
				SortBuffer = Scratch.AllocateUninitializedArray<FRowRecord>(NumRowRecords);
			}
			SortByRow(RowRecords, SortBuffer, &FRowRecord::Row);

			// Next is finding where each row's run of records starts. Every run becomes one entry.
			RunStarts.Reset();
			RowHandle PreviousRow = RowRecords[0].Row;
			RunStarts.Add(0);
			int32 Index = 0;
			for (const FRowRecord& RowRecord : RowRecords)
			{
				if (RowRecord.Row != PreviousRow)
				{
					RunStarts.Add(Index);
					PreviousRow = RowRecord.Row;
				}
				++Index;
			}
			NumEntries = RunStarts.Num();
			// Closes the last run, so every entry can read the start of the next one.
			RunStarts.Add(NumRowRecords);

			// Entries past the previous flush's count are default constructed, the rest were reset when that flush finished.
			if (Entries.Num() < NumEntries)
			{
				Entries.SetNum(NumEntries);
			}

			// Each run holds every record for one row and merges into its own entry, so runs merge in parallel without locks.
			// Additions and removals accumulate as bits, and a data column staged more than once for the row keeps the first
			// value found. That is the last value staged by one of the threads, with no defined order between threads.
			ParallelFor(TEXT("FStagedColumnRegistry::FlushAll: Merge staged records"), NumEntries, 64,
				[this, RowRecords, &ColumnSets](int32 EntryIndex)
				{
					FStagedColumnEntry& Entry = Entries[EntryIndex];
					const int32 RunStart = RunStarts[EntryIndex];
					const TConstArrayView<FRowRecord> Run(RowRecords.GetData() + RunStart, RunStarts[EntryIndex + 1] - RunStart);
					Entry.Entity = FMassEntityHandle::FromNumber(Run[0].Row.AsNumber());
					bool bHasLeaveStamps = false;
					for (const FRowRecord& RowRecord : Run)
					{
						const FStagedRecord& Record = *RowRecord.Record;
						const Private::FStagedColumnSet& Set = ColumnSets[FSetElementId::FromInteger(Record.BitsIndex)];
						Entry.ElementsToAdd += Set.ElementsToAdd;
						Entry.ElementsToRemove += Set.ElementsToRemove;
						Entry.OperationFlags |= Record.OperationFlags;
						bHasLeaveStamps |= Record.bOverridesRemovals;
						for (const FColumnCreationInfo& Incoming : Record.DataColumns)
						{
							const bool bAlreadyStaged = Entry.DataColumns.ContainsByPredicate(
								[ColumnType = Incoming.ColumnType](const FColumnCreationInfo& Info)
								{
									return Info.ColumnType == ColumnType;
								});
							if (!bAlreadyStaged)
							{
								Entry.DataColumns.Add(Incoming);
							}
						}
					}
					// The leave stamps are taken back out of the removals once all of them are in.
					if (bHasLeaveStamps)
					{
						for (const FRowRecord& RowRecord : Run)
						{
							if (RowRecord.Record->bOverridesRemovals)
							{
								Entry.ElementsToRemove -= ColumnSets[FSetElementId::FromInteger(RowRecord.Record->BitsIndex)].ElementsToAdd;
							}
						}
					}
				});
		}
		return TArrayView<FStagedColumnEntry>(Entries.GetData(), NumEntries);
	}

} // namespace UE::Editor::DataStorage::Queries
