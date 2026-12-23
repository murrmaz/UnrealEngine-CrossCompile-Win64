// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TypedElementDatabaseEnvironment.h"

#include "Mass/CommandBuffer.h"
#include "Templates/UnrealTemplate.h"
#include "TypedElementDatabase.h"
#include "TypedElementDataStorageProfilingMacros.h"

namespace UE::Editor::DataStorage
{
	FEnvironment::FEnvironment(UEditorDataStorage& InDataStorage,
		FMassEntityManager& InMassEntityManager, FMassProcessingPhaseManager& InMassPhaseManager)
		: DirectDeferredCommands(*this)
		, TableManager(InDataStorage, InMassEntityManager, DynamicColumnGenerator)
		, MappingTable(InDataStorage)
		, Queries(DynamicColumnGenerator, InDataStorage)
		, MementoSystem(InDataStorage, TableManager)
		, ScopeSystem(InDataStorage)
		, ValueTagManager(InMassEntityManager, DynamicColumnGenerator)
		, ActiveCommandQueue(CommandQueues)
		, MassEntityManager(InMassEntityManager)
		, MassPhaseManager(InMassPhaseManager)
		, SharedMassCommandBuffer(MakeShared<FMassCommandBuffer>())
	{
		DynamicColumnGenerator.SetQueryStore(Queries);
	}

	FEnvironment::~FEnvironment()
	{
		DirectDeferredCommands.ClearCommands();
	}

	Legacy::FCommandBuffer& FEnvironment::GetDirectDeferredCommands()
	{
		return DirectDeferredCommands;
	}

	const Legacy::FCommandBuffer& FEnvironment::GetDirectDeferredCommands() const
	{
		return DirectDeferredCommands;
	}

	FMappingTable& FEnvironment::GetMappingTable()
	{
		return MappingTable;
	}

	const FMappingTable& FEnvironment::GetMappingTable() const
	{
		return MappingTable;
	}

	FScratchBuffer& FEnvironment::GetScratchBuffer()
	{
		return ScratchBuffer;
	}

	const FScratchBuffer& FEnvironment::GetScratchBuffer() const
	{
		return ScratchBuffer;
	}

	FExtendedQueryStore& FEnvironment::GetQueryStore()
	{
		return Queries;
	}

	const FExtendedQueryStore& FEnvironment::GetQueryStore() const
	{
		return Queries;
	}

	Queries::FStagedColumnRegistry& FEnvironment::GetStagedColumnRegistry()
	{
		return StagedColumnRegistry;
	}

	const Queries::FStagedColumnRegistry& FEnvironment::GetStagedColumnRegistry() const
	{
		return StagedColumnRegistry;
	}

	FMementoSystem& FEnvironment::GetMementoSystem()
	{
		return MementoSystem;
	}

	const FMementoSystem& FEnvironment::GetMementoSystem() const
	{
		return MementoSystem;
	}

	FScopeSystem& FEnvironment::GetScopeSystem()
	{
		return ScopeSystem;
	}

	const FScopeSystem& FEnvironment::GetScopeSystem() const
	{
		return ScopeSystem;
	}

	FMassEntityManager& FEnvironment::GetMassEntityManager()
	{
		return MassEntityManager;
	}

	const FMassEntityManager& FEnvironment::GetMassEntityManager() const
	{
		return MassEntityManager;
	}

	FTedsHierarchyRegistrar& FEnvironment::GetHierarchyRegistrar()
	{
		return HierarchyInterface;
	}

	const FTedsHierarchyRegistrar& FEnvironment::GetHierarchyRegistrar() const
	{
		return HierarchyInterface;
	}

	FTedsRelationAdapter& FEnvironment::GetRelationAdapter()
	{
		return RelationAdapter;
	}

	const FTedsRelationAdapter& FEnvironment::GetRelationAdapter() const
	{
		return RelationAdapter;
	}

	FTedsHierarchicalRelationManager& FEnvironment::GetHierarchicalRelationManager()
	{
		return HierarchicalRelationManager;
	}

	const FTedsHierarchicalRelationManager& FEnvironment::GetHierarchicalRelationManager() const
	{
		return HierarchicalRelationManager;
	}

	FMassProcessingPhaseManager& FEnvironment::GetMassPhaseManager()
	{
		return MassPhaseManager;
	}

	const FMassProcessingPhaseManager& FEnvironment::GetMassPhaseManager() const
	{
		return MassPhaseManager;
	}

	TSharedPtr<FMassCommandBuffer> FEnvironment::GetSharedMassCommandBuffer()
	{
		return SharedMassCommandBuffer;
	}

	TSharedPtr<const FMassCommandBuffer> FEnvironment::GetSharedMassCommandBuffer() const
	{
		return SharedMassCommandBuffer;
	}

	FTableManager& FEnvironment::GetTableManager()
	{
		return TableManager;
	}

	const FTableManager& FEnvironment::GetTableManager() const
	{
		return TableManager;
	}

	FDynamicColumnGenerator& FEnvironment::GetDynamicColumnGenerator()
	{
		return DynamicColumnGenerator;
	}

	const FDynamicColumnGenerator& FEnvironment::GetDynamicColumnGenerator() const
	{
		return DynamicColumnGenerator;
	}

	FConstSharedStruct FEnvironment::GenerateValueTag(const FValueTag& Tag, const FName& Value)
	{
		return ValueTagManager.GenerateValueTag(Tag, Value);
	}

	const UScriptStruct* FEnvironment::GenerateColumnType(const FValueTag& Tag)
	{
		return ValueTagManager.GenerateColumnType(Tag);
	}

	void FEnvironment::NextUpdateCycle()
	{
		Queries.UpdateActivatableQueries();
		FlushDeferred();
		StagedColumnRegistry.ReleaseBlocks();
		ScratchBuffer.BatchDelete();

		UpdateCycleId++;
	}

	uint64 FEnvironment::GetUpdateCycleId() const
	{
		return UpdateCycleId;
	}

	void FEnvironment::PushCommands(TConstArrayView<const FEnvironmentCommand> Commands)
	{
		TUniqueLock<FTransactionallySafeMutex> Lock(CommandQueueMutex);
		ActiveCommandQueue->Append(Commands);
	}

	void FEnvironment::FlushDeferred()
	{
		checkf(IsInGameThread(), TEXT("Flushing is not safe to run concurrently, the double buffer assumes a single flusher."));
		checkf(!bIsFlushingCommands, TEXT("FlushDeferred was re-entered while a flush was already in progress."));
		TGuardValue<bool> FlushScope(bIsFlushingCommands, true);

		// Cleared when a flush leaves commands in the entity manager's own buffer, so they don't keep this loop running.
		bool bCanFlushEntityManagerBuffer = true;

		while (true)
		{
			TSharedPtr<FMassCommandBuffer> MassCommandBuffer = GetSharedMassCommandBuffer();
			// Observers delivered outside a phase leave their commands in the entity manager's own buffer, which is flushed along
			// with the shared one, so rows they add are also assigned before staged ops reach them.
			const bool bFlushMassCommandBuffer = (MassCommandBuffer.IsValid() && MassCommandBuffer->HasPendingCommands())
				|| (bCanFlushEntityManagerBuffer && MassEntityManager.Defer().HasPendingCommands());
			const bool bFlushStagedColumns = !StagedColumnRegistry.IsEmpty();
			const bool bHasKnownPendingFlushes = bFlushMassCommandBuffer || bFlushStagedColumns ||
				DynamicColumnGenerator.HasPendingQueryStoreNotifications();

			TArray<FEnvironmentCommand>* ProcessingQueue;
			{
				TUniqueLock<FTransactionallySafeMutex> Lock(CommandQueueMutex);
				if (!bHasKnownPendingFlushes && ActiveCommandQueue->IsEmpty())
				{
					return;
				}
				ProcessingQueue = ActiveCommandQueue;
				ActiveCommandQueue = (ActiveCommandQueue == &(CommandQueues[0]))
					? &(CommandQueues[1])
					: &(CommandQueues[0]);
			}

			// The Mass command buffer goes first so rows created earlier in the phase are assigned to a table
			// before staged ops are applied to them. Staged ops change composition immediately rather than
			// through queued commands, so nothing they produce needs a flush later in this same pass.
			if (bFlushMassCommandBuffer)
			{
				// Normally also drains the entity manager's own buffer, even when the shared one is empty, but not when Mass refuses
				// the flush or hits its iteration limit.
				MassEntityManager.FlushCommands(GetSharedMassCommandBuffer());
				bCanFlushEntityManagerBuffer = !MassEntityManager.Defer().HasPendingCommands();
			}
			if (bFlushStagedColumns)
			{
				StagedColumnRegistry.FlushAll(*this, ScratchBuffer);
			}
			if (!ProcessingQueue->IsEmpty())
			{
				TEDS_EVENT_SCOPE("Environment::FlushDeferred: Run commands");
				for (FEnvironmentCommand& Command : *ProcessingQueue)
				{
					TEDS_EVENT_SCOPE_TEXT(Command.DebugName ? Command.DebugName : TEDS_EVENT_PREFIX TEXT("Environment command"));
					Command.CommandFunction(Command.CommandData);
				}
			}
			ProcessingQueue->SetNum(0, EAllowShrinking::No);

			// Drained after all commands have run, so columns those commands generated are announced in
			// this same iteration rather than waiting for the next one.
			DynamicColumnGenerator.DrainPendingQueryStoreNotifications();
		}
	}
} // namespace UE::Editor::DataStorage
