// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include <atomic>

#include "Async/TransactionallySafeMutex.h"
#include "Containers/Array.h"
#include "DataStorage/CommonTypes.h"
#include "Elements/Framework/ColumnOperationBuilder.h"
#include "Mass/ArchetypeTypes.h"
#include "Mass/EntityHandle.h"
#include "Templates/UniquePtr.h"

struct FMassEntityManager;

namespace UE::Editor::DataStorage
{
	class FEnvironment;
	class FScratchBuffer;
}

namespace UE::Editor::DataStorage::Legacy
{
	class FCommandBuffer;
}

namespace UE::Editor::DataStorage::Queries
{
	/**
	 * Accumulates per-row column operation states across processor invocations within a phase.
	 *
	 * Processors use CreateStagedBuilderScope (on the ColumnManagement capability) to get a
	 * FBuilderScope or FBatchBuilderScope. When the scope destructs it calls Stage to record
	 * the accumulated ops. The registry is flushed and reset at every flush point: phase
	 * completion for processors, and the end of the outermost call for the direct API.
	 *
	 * Staging takes no lock after a thread's first use. Each thread appends records to blocks in the scratch buffer through
	 * its own stand-in, which the registry owns and finds through a TLS slot of its own. FlushAll takes every thread's
	 * blocks, sorts the records by row and merges them into one entry per row. Each thread's newest block is emptied and kept
	 * for its next records until ReleaseBlocks drops it. Additions and removals accumulate, and a
	 * data column staged more than once for a row resolves to the last value staged on one thread. Values staged from
	 * different threads have no defined order.
	 *
	 * FlushAll must not run while threads other than the game thread are staging, which holds at every flush point.
	 *
	 * Relation changes from staged scopes are staged here as well, through the same stand-ins, but aren't merged by row, since a
	 * relation change reaches rows other than its own. TakeRelationRecords hands them over in the order each thread staged them.
	 */
	class FStagedColumnRegistry
	{
	public:
		/** The relation changes of one staged scope. Lives in the scratch buffer, as does everything it points to. */
		struct FStagedRelationRecord
		{
			TConstArrayView<RowHandle> Rows;
			TConstArrayView<FRelationToLeave> RelationsToLeave;
			TConstArrayView<FRelationToCreate> RelationsToCreate;
		};

		FStagedColumnRegistry();
		~FStagedColumnRegistry();

		FStagedColumnRegistry(const FStagedColumnRegistry&) = delete;
		FStagedColumnRegistry& operator=(const FStagedColumnRegistry&) = delete;

		/** Records the ops for Row. The data column values have to already be secured in Scratch. Thread-safe. */
		void Stage(FScratchBuffer& Scratch, RowHandle Row, const FColumnOperationState& Ops);
		/**
		 * Records the same ops for every row in Rows, which are copied into Scratch. The data column values have to already be
		 * secured in Scratch and are shared by all rows. Thread-safe.
		 */
		void Stage(FScratchBuffer& Scratch, FRowHandleArrayView Rows, const FColumnOperationState& Ops);

		/** Records relation changes for the rows. The rows and the relations have to already be in Scratch. Thread-safe. */
		void StageRelations(FScratchBuffer& Scratch, TConstArrayView<RowHandle> Rows, TConstArrayView<FRelationToLeave> RelationsToLeave,
			TConstArrayView<FRelationToCreate> RelationsToCreate);

		/** Returns true if there are no pending ops or relation changes. Game thread only, while no other thread is staging. */
		bool IsEmpty() const;

		/**
		 * Applies all pending per-row ops directly to the environment's Mass entity manager and resets the registry, along with the
		 * staged relation changes through the environment's relation adapter. Rows that are still reserved are queued on the
		 * environment's direct deferred commands instead, the same as a direct column operation on a reserved row. Temporary flush
		 * storage comes from Scratch. Relation changes can only be flushed from the environment's own registry. Game thread only.
		 */
		void FlushAll(FEnvironment& Environment, FScratchBuffer& Scratch);

		/**
		 * Drops the record block each thread keeps between flushes. The blocks come from the scratch buffer, so this has to be
		 * called after the last flush and before the scratch buffer recycles their memory. Game thread only, with nothing staged.
		 */
		void ReleaseBlocks();

	private:
		/** One staged scope. Lives in the scratch buffer, as does everything it points to. */
		struct FStagedRecord
		{
			TConstArrayView<RowHandle> Rows;
			TArrayView<FColumnCreationInfo> DataColumns;
			TConstArrayView<const UScriptStruct*> ZeroInitColumns;
			TConstArrayView<const UScriptStruct*> RemoveColumns;
			RowHandle SingleRow;
			EColumnOperationFlags OperationFlags;
			/** Set on a leave's changed column, which stays on the row when another record of the flush removes it. */
			bool bOverridesRemovals;
			/** Index of the record's element bits during a flush. Set by CollectEntries, so Stage leaves it unset. */
			int32 BitsIndex;
		};

		static constexpr uint32 RecordBlockSize = 16 * 1024;
		static constexpr int32 RecordBlockCapacity =
			static_cast<int32>((RecordBlockSize - sizeof(void*) - sizeof(int32)) / sizeof(FStagedRecord));

		/** A fixed-size block of records in the scratch buffer. A thread's blocks form a list from newest to oldest. */
		struct FRecordBlock
		{
			FRecordBlock* Previous;
			int32 Num;
			FStagedRecord Records[RecordBlockCapacity];
		};

		static constexpr int32 RelationRecordBlockCapacity =
			static_cast<int32>((RecordBlockSize - sizeof(void*) - sizeof(int32)) / sizeof(FStagedRelationRecord));

		/** A fixed-size block of relation records in the scratch buffer, linked from newest to oldest like FRecordBlock. */
		struct FRelationRecordBlock
		{
			FRelationRecordBlock* Previous;
			int32 Num;
			FStagedRelationRecord Records[RelationRecordBlockCapacity];
		};

		/** Per-thread state. Heap allocated and owned by the registry, so a thread can exit without losing what it staged. */
		struct FThreadStandIn
		{
			FRecordBlock* NewestBlock = nullptr;
			FRelationRecordBlock* NewestRelationBlock = nullptr;
		};

		struct FRowRecord
		{
			RowHandle Row;
			const FStagedRecord* Record;
		};

		struct FStagedColumnEntry
		{
			void Reset();

			TArray<FColumnCreationInfo, TInlineAllocator<8>> DataColumns;
			FMassElementBitSet ElementsToAdd;
			FMassElementBitSet ElementsToRemove;
			FMassEntityHandle Entity;
			EColumnOperationFlags OperationFlags = EColumnOperationFlags::None;
		};

		FThreadStandIn& GetThreadStandIn();
		FStagedRecord& AddRecord(FScratchBuffer& Scratch);
		/** Records the changed column a leave gives the rows. A removal of it staged for the same rows doesn't take it off. */
		void StageLeaveStamp(FScratchBuffer& Scratch, FRowHandleArrayView Rows, const UScriptStruct* Column);
		FStagedRelationRecord& AddRelationRecord(FScratchBuffer& Scratch);
		/**
		 * Takes the staged relation changes, a thread's records in the order that thread staged them, copied onto the mem stack, so the
		 * caller keeps an FMemMark open while it uses them. Records from different threads have no defined order. Game thread only, while
		 * no other thread is staging.
		 */
		TConstArrayView<FStagedRelationRecord> TakeRelationRecords();
		/** Takes every thread's blocks and merges their records into Entries, one per row. Returns the entries in use. */
		TArrayView<FStagedColumnEntry> CollectEntries(FScratchBuffer& Scratch);
		/**
		 * Applies the column changes right away, one entry per row, under one observer lock. From the batch threshold on, rows with the
		 * same change move together, one batch per composition change. Rows that are still reserved are queued on DeferredCommands.
		 * Resets the entries. Game thread only.
		 */
		static void ApplyEntries(FMassEntityManager& EntityManager, Legacy::FCommandBuffer& DeferredCommands,
			TArrayView<FStagedColumnEntry> Entries);

		uint32 TlsSlot;
		/** Guards StandIns, which grows the first time a thread stages. Transactionally safe because a flush can run inside an AutoRTFM transaction. */
		mutable UE::FTransactionallySafeMutex StandInsLock;
		TArray<TUniquePtr<FThreadStandIn>> StandIns;

		// Flush working storage, kept between flushes to reuse the allocations.
		TArray<int32> RunStarts;
		TArray<FStagedColumnEntry> Entries;

#if DO_CHECK
		std::atomic<bool> bIsCollecting = false;
#endif
	};

} // namespace UE::Editor::DataStorage::Queries
