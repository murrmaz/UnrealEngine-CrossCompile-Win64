// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "TypedElementDatabase.h"

#include <cinttypes>
#include "DataStorage/Features.h"
#include "DataStorage/Debug/Log.h"
#include "Relations/EditorDataStorageRelationColumns.h"
#include "Relations/EditorDataStorageRelationsImplementation.h"
#include "Editor.h"
#include "Elements/Interfaces/TypedElementDataStorageFactory.h"
#include "Elements/Interfaces/TypedElementDataStorageInterface.h"
#include "Engine/World.h"
#include "GlobalLock.h"
#include "Math/UnrealMathUtility.h"
#include "MassEntityEditorSubsystem.h"
#include "Mass/EntityManager.h"
#include "Mass/EntityRelations.h"
#include "Mass/ArchetypeCompositionTypes.h"
#include "Mass/RelationManager.h"
#include "Mass/Processor.h"
#include "MassSubsystemAccess.h"
#include "Processors/TypedElementProcessorAdaptors.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "ProfilingDebugging/CountersTrace.h"
#include "Stats/Stats.h"
#include "TickTaskManagerInterface.h"
#include "Queries/DirectContextEnvironment.h"
#include "Queries/QueryContextCapabilities/ColumnManagement.h"
#include "TypedElementDatabaseEnvironment.h"
#include "TypedElementDataStorageProfilingMacros.h"
#include "TypedElementUtils.h"
#include "UObject/UObjectIterator.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(TypedElementDatabase)

#if COUNTERSTRACE_ENABLED

DECLARE_STATS_GROUP(TEXT("Editor Data Storage (Core)"), STATGROUP_TedsCore, STATCAT_Advanced);

DECLARE_FLOAT_COUNTER_STAT(TEXT("Coop task time (ms)"), STAT_TedsCore_CoopTaskTimeMs, STATGROUP_TedsCore);
TRACE_DECLARE_FLOAT_COUNTER(COUNTER_TedsCore_CoopTaskTimeMs, TEXT("TedsCore/Tick/CoopTaskTimeMs"));

#endif

const FName UEditorDataStorage::TickGroupName_Default(TEXT("Default"));
const FName UEditorDataStorage::TickGroupName_PreUpdate(TEXT("PreUpdate"));
const FName UEditorDataStorage::TickGroupName_Update(TEXT("Update"));
const FName UEditorDataStorage::TickGroupName_PostUpdate(TEXT("PostUpdate"));
const FName UEditorDataStorage::TickGroupName_SyncWidget(TEXT("SyncWidgets"));
const FName UEditorDataStorage::TickGroupName_SyncExternalToDataStorage(TEXT("SyncExternalToDataStorage"));
const FName UEditorDataStorage::TickGroupName_SyncDataStorageToExternal(TEXT("SyncDataStorageToExternal"));

FAutoConsoleCommandWithOutputDevice PrintQueryCallbacksConsoleCommand(
	TEXT("TEDS.PrintQueryCallbacks"),
	TEXT("Prints out a list of all processors."),
	FConsoleCommandWithOutputDeviceDelegate::CreateLambda([](FOutputDevice& Output)
		{
			using namespace UE::Editor::DataStorage;
			if (ICoreProvider* DataStorage = GetMutableDataStorageFeature<ICoreProvider>(StorageFeatureName))
			{
				DataStorage->DebugPrintQueryCallbacks(Output);
			}
		}));

FAutoConsoleCommandWithOutputDevice PrintSupportedColumnsConsoleCommand(
	TEXT("TEDS.PrintSupportedColumns"),
	TEXT("Prints out a list of available Data Storage columns."),
	FConsoleCommandWithOutputDeviceDelegate::CreateLambda([](FOutputDevice& Output)
		{
			Output.Log(TEXT("The Editor Data Storage supports the following columns:"));

			for (TObjectIterator<const UScriptStruct> It; It; ++It)
			{
				if (UE::Mass::IsA<FMassFragment>(*It) || UE::Mass::IsA<FMassTag>(*It))
				{
					int32 StructureSize = It->GetStructureSize();
					if (StructureSize >= 1024 * 1024)
					{
						Output.Logf(TEXT("    [%6.2f mib] %s"), static_cast<float>(StructureSize) / (1024.0f * 1024.0f), *It->GetFullName());
					}
					else if (StructureSize >= 1024)
					{
						Output.Logf(TEXT("    [%6.2f kib] %s"), static_cast<float>(StructureSize) / 1024.0f, *It->GetFullName());
					}
					else
					{
						Output.Logf(TEXT("    [%6i b  ] %s"), StructureSize, *It->GetFullName());
					}
				}
			}
			Output.Log(TEXT("End of Typed Elements Data Storage supported column list."));
		}));

static TAutoConsoleVariable<int32> CooperativeTasks_TargetFrameRate(TEXT("TEDS.Feature.CooperativeTasks.TargetFrameRate"), 60,
	TEXT("TEDS runs additional cooperative background tasks with the time that is left at the end of a frame. Adjust this value to set "
		"how much TEDS considers as available time. Clamped between 16 and 120 fps."));

static TAutoConsoleVariable<float> CooperativeTasks_MinTimePerFrameMs(TEXT("TEDS.Feature.CooperativeTasks.MinTimePerFrameMs"), 2.0f,
	TEXT("The minimal amount of time in milliseconds that TEDS will spend guaranteed on cooperative tasks."));

static TAutoConsoleVariable<float> CooperativeTasks_MinTimePerTaskMs(TEXT("TEDS.Feature.CooperativeTasks.MinTimePerTaskMs"), 1.0f,
	TEXT("The minimal amount of time in milliseconds that needs to remain for TEDS to consider running another cooperative task."));

static TAutoConsoleVariable<float> CooperativeTasks_ReportThresholdMs(TEXT("TEDS.Feature.CooperativeTasks.ReportThresholdMs"), 1.0f,
	TEXT("The maximum amount of time in milliseconds that cooperative tasks are allowed to go over their allotted time before they're reported."));

static TAutoConsoleVariable<int32> CooperativeTasks_MaxIdleFrames(TEXT("TEDS.Feature.CooperativeTasks.MaxIdleFrames"), 5,
	TEXT("The maximum number of frames the cooperative task scheduler will remain idle during low frame rates before starting to call tasks ")
	TEXT("again with the minimum time per task. This allows the editor to recover from spikes and avoids moving to emergency execution for ")
	TEXT("smaller interruptions due to for instance OS threading changes, but prevents cooperative tasks from starving."));

static TAutoConsoleVariable<bool> TableMemoryReclaim_Enabled(TEXT("TEDS.Feature.TableMemoryReclaim.Enabled"), true,
	TEXT("Releases the container capacity of empty tables once the capacity they keep in total exceeds ")
	TEXT("TEDS.Feature.TableMemoryReclaim.BudgetMiB."));

static TAutoConsoleVariable<int32> TableMemoryReclaim_BudgetMiB(TEXT("TEDS.Feature.TableMemoryReclaim.BudgetMiB"), 16,
	TEXT("Container capacity, in MiB, that empty tables may keep in total before the least recently emptied ones release theirs. ")
	TEXT("0 releases on every drain, negative values count as 0."));

namespace UE::Editor::DataStorage::Private
{
	struct ColumnsToBitSetsResult
	{
		bool bMustUpdateFragments = false;
		bool bMustUpdateTags = false;
		
		bool MustUpdate() const { return bMustUpdateFragments || bMustUpdateTags; }
	};

	void ColumnsToBitSets(TConstArrayView<const UScriptStruct*> Columns, FMassElementBitSet& Elements)
	{
		for (const UScriptStruct* ColumnType : Columns)
		{
			Elements.Add(ColumnType);
		}
	}

	FMassElementBitSet ColumnsToBitSets(TConstArrayView<const UScriptStruct*> Columns)
	{
		FMassElementBitSet Result;
		ColumnsToBitSets(Columns, Result);
		return Result;
	}

	ColumnsToBitSetsResult ColumnsToBitSets(TConstArrayView<const UScriptStruct*> Columns, FMassFragmentBitSet& Fragments, FMassTagBitSet& Tags)
	{
		ColumnsToBitSetsResult Result;

		for (const UScriptStruct* ColumnType : Columns)
		{
			if (UE::Mass::IsA<FMassFragment>(ColumnType))
			{
				Fragments.Add(ColumnType);
				Result.bMustUpdateFragments = true;
			}
			else if (UE::Mass::IsA<FMassTag>(ColumnType))
			{
				Tags.Add(ColumnType);
				Result.bMustUpdateTags = true;
			}
		}
		return Result;
	}
} // namespace UE::Editor::DataStorage::Private

UEditorDataStorage::FActiveCallScope::FActiveCallScope(const UEditorDataStorage& Owner)
	: Owner(Owner)
{
	Owner.ActiveCallsCount++;
}

UEditorDataStorage::FActiveCallScope::~FActiveCallScope()
{
	// A single counted call means this scope is the outermost one. Flush while it is still counted, as clearing
	// it first would let an FActiveCallScope opened by a command see a count of zero and flush again on scope exit.
	if (Owner.HasSingleActiveCall())
	{
		Owner.Environment->FlushDeferred();
	}
	Owner.ActiveCallsCount--;
}

UEditorDataStorage::~UEditorDataStorage()
{
	UE_LOGF(LogEditorDataStorage, Log, "Destroyed TEDS Core.");
}

void UEditorDataStorage::Initialize()
{
	using namespace UE::Editor::DataStorage;

	UE_LOGF(LogEditorDataStorage, Log, "Initializing TEDS Core.");

	UMassEntityEditorSubsystem* Mass = UMassEntityEditorSubsystem::Get();
	check(Mass);
	OnPreMassTickHandle = Mass->GetOnPreTickDelegate().AddUObject(this, &UEditorDataStorage::OnPreMassTick);
	OnPostMassTickHandle = Mass->GetOnPostTickDelegate().AddUObject(this, &UEditorDataStorage::OnPostMassTick);

	ActiveEditorEntityManager = Mass->GetMutableEntityManager();
	ActiveEditorPhaseManager = Mass->GetMutablePhaseManager();
	if (ActiveEditorEntityManager && ActiveEditorPhaseManager)
	{
		Environment = MakeShared<FEnvironment>(*this, *ActiveEditorEntityManager, *ActiveEditorPhaseManager);
		ContextEnvironment.Environment = Environment.Get();
		ContextEnvironment.DirectContext = this;
		
		RegisterCooperativeUpdate("TEDS Row Compaction", ECooperativeTaskPriority::Low,
			[WeakEntityManager = ActiveEditorEntityManager.ToWeakPtr()](FTimespan TimeAllowance)
			{
				if (TSharedPtr<FMassEntityManager> EntityManager = WeakEntityManager.Pin())
				{
					EntityManager->DoEntityCompaction(TimeAllowance.GetTotalSeconds());
				}
			});

		ApplyTableMemoryReclaimSettings();
		OnTableMemoryReclaimEnabledChangedHandle = TableMemoryReclaim_Enabled->OnChangedDelegate().AddWeakLambda(this,
			[this](IConsoleVariable*)
			{
				ApplyTableMemoryReclaimSettings();
			});
		OnTableMemoryReclaimBudgetChangedHandle = TableMemoryReclaim_BudgetMiB->OnChangedDelegate().AddWeakLambda(this,
			[this](IConsoleVariable*)
			{
				ApplyTableMemoryReclaimSettings();
			});

		using PhaseType = std::underlying_type_t<EQueryTickPhase>;
		for (PhaseType PhaseId = 0; PhaseId < static_cast<PhaseType>(EQueryTickPhase::Max); ++PhaseId)
		{
			EQueryTickPhase Phase = static_cast<EQueryTickPhase>(PhaseId);
			EMassProcessingPhase MassPhase = FTypedElementQueryProcessorData::MapToMassProcessingPhase(Phase);

			ActiveEditorPhaseManager->GetOnPhaseStart(MassPhase).AddLambda(
				[this, Phase](float DeltaTime)
				{
					PreparePhase(Phase, DeltaTime);
				});

			ActiveEditorPhaseManager->GetOnPhaseEnd(MassPhase).AddLambda(
				[this, Phase](float DeltaTime)
				{
					FinalizePhase(Phase, DeltaTime);
				});

			// Update external source to TEDS at the start of the phase.
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::SyncExternalToDataStorage),
				Phase, {}, {}, EExecutionMode::Threaded);
			
			// Default group.
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::Default),
				Phase, {}, GetQueryTickGroupName(EQueryTickGroups::SyncExternalToDataStorage), EExecutionMode::Threaded);

			// Order the update groups.
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::PreUpdate),
				Phase, {}, GetQueryTickGroupName(EQueryTickGroups::Default), EExecutionMode::Threaded);
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::Update),
				Phase, {}, GetQueryTickGroupName(EQueryTickGroups::PreUpdate), EExecutionMode::Threaded);
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::PostUpdate),
				Phase, {}, GetQueryTickGroupName(EQueryTickGroups::Update), EExecutionMode::Threaded);

			// After everything has processed sync the data in TEDS to external sources.
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::SyncDataStorageToExternal),
				Phase, {}, GetQueryTickGroupName(EQueryTickGroups::PostUpdate), EExecutionMode::Threaded);

			// Update any widgets with data from TEDS.
			RegisterTickGroup(GetQueryTickGroupName(EQueryTickGroups::SyncWidgets),
				Phase, {}, GetQueryTickGroupName(EQueryTickGroups::PostUpdate), EExecutionMode::GameThread /* Needs main thread*/);
		}
	}

	UE_LOGF(LogEditorDataStorage, Log, "Initialized TEDS Core.");
}

void UEditorDataStorage::PostInitialize()
{
}

void UEditorDataStorage::SetFactories(TConstArrayView<UClass*> FactoryClasses)
{
	Factories.Reserve(FactoryClasses.Num());

	UClass* BaseFactoryType = UEditorDataStorageFactory::StaticClass();

	for (UClass* FactoryClass : FactoryClasses)
	{
		if (FactoryClass->HasAnyClassFlags(CLASS_Abstract))
		{
			continue;
		}
		if (!FactoryClass->IsChildOf(BaseFactoryType))
		{
			continue;
		}
		UEditorDataStorageFactory* Factory = NewObject<UEditorDataStorageFactory>(this, FactoryClass, NAME_None, EObjectFlags::RF_Transient);
		Factories.Add(FFactoryTypePair
			{
				.Type = FactoryClass,
				.Instance = Factory
			});
	}

	Factories.StableSort(
	[](const FFactoryTypePair& Lhs, const FFactoryTypePair& Rhs)
	{
		return Lhs.Instance->GetOrder() < Rhs.Instance->GetOrder();
	});
	
	for (FFactoryTypePair& Factory : Factories)
	{
		Factory.Instance->PreRegister(*this);
	}
}

void UEditorDataStorage::ResetFactories()
{
	for (int32 Index = Factories.Num() - 1; Index >= 0; --Index)
	{
		const FFactoryTypePair& Factory = Factories[Index];
		Factory.Instance->PreShutdown(*this);
	}
	Factories.Empty();
}

UEditorDataStorage::FactoryIterator UEditorDataStorage::CreateFactoryIterator()
{
	return UEditorDataStorage::FactoryIterator(this);
}

UEditorDataStorage::FactoryConstIterator UEditorDataStorage::CreateFactoryIterator() const
{
	return UEditorDataStorage::FactoryConstIterator(this);
}

const UEditorDataStorageFactory* UEditorDataStorage::FindFactory(const UClass* FactoryType) const
{
	for (const FFactoryTypePair& Factory : Factories)
	{
		if (Factory.Type == FactoryType)
		{
			return Factory.Instance;
		}
	}
	return nullptr;
}

UEditorDataStorageFactory* UEditorDataStorage::FindFactory(const UClass* FactoryType)
{
	return const_cast<UEditorDataStorageFactory*>(static_cast<const UEditorDataStorage*>(this)->FindFactory(FactoryType));
}

void UEditorDataStorage::Deinitialize()
{
	UE_LOGF(LogEditorDataStorage, Log, "De-initializing TEDS Core.");

	checkf(Factories.IsEmpty(), TEXT("ResetFactories should have been called before deinitialized"));

	Reset();

	UE_LOGF(LogEditorDataStorage, Log, "De-initialized TEDS Core.");
}

void UEditorDataStorage::OnPreMassTick(float DeltaTime)
{
	checkf(IsAvailable(), TEXT("Typed Element Database was ticked while it's not ready."));

	ActiveCallsCount++;

	// Done here so the new mode and the processor's thread affinity both land before any phase starts. Kept inside the
	// counted region so a resolver that reads the data storage can't become the outermost call and flush commands early.
	if (bQueryExecutionModesDirty && Environment && ActiveEditorPhaseManager)
	{
		bQueryExecutionModesDirty = false;
		Environment->GetQueryStore().RefreshExecutionModes(*ActiveEditorPhaseManager);
	}

	OnUpdateDelegate.Broadcast();
	// Process pending commands after other systems have had a chance to update. Other systems may have executed work needed
	// to complete pending work.
	Environment->GetDirectDeferredCommands().ProcessCommands();
}

void UEditorDataStorage::OnPostMassTick(float DeltaTime)
{
	checkf(IsAvailable(), TEXT("Typed Element Database was ticked while it's not ready."));
	
	Environment->NextUpdateCycle();
	ActiveCallsCount--;

	OnUpdateCompletedDelegate.Broadcast();

	TickCooperativeTasks();
}

TSharedPtr<FMassEntityManager> UEditorDataStorage::GetActiveMutableEditorEntityManager()
{
	return ActiveEditorEntityManager;
}

TSharedPtr<const FMassEntityManager> UEditorDataStorage::GetActiveEditorEntityManager() const
{
	return ActiveEditorEntityManager;
}



void UEditorDataStorage::BatchReserveRows(int32 Count, TFunctionRef<void(UE::Editor::DataStorage::RowHandle)> ReservationCallback)
{
	if (ActiveEditorEntityManager)
	{
		TArrayView<FMassEntityHandle> ReservedEntities = Environment->GetScratchBuffer().AllocateZeroInitializedArray<FMassEntityHandle>(Count);
		ActiveEditorEntityManager->BatchReserveEntities(ReservedEntities);

		for (FMassEntityHandle ReservedEntity : ReservedEntities)
		{
			ReservationCallback(FTedsRowHandle{ ReservedEntity.AsNumber() });
		}
	}
}

void UEditorDataStorage::BatchReserveRows(TArrayView<UE::Editor::DataStorage::RowHandle> ReservedRows)
{
	using namespace UE::Editor::DataStorage;

	if (ActiveEditorEntityManager)
	{
		ActiveEditorEntityManager->BatchReserveEntities(RowsToMassEntitiesConversion(ReservedRows));
	}
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::AddRow(UE::Editor::DataStorage::TableHandle Table)
{
	using namespace UE::Editor::DataStorage;

#if DO_CHECK
	checkf(ActiveEditorEntityManager.IsValid() && Environment.IsValid(),
		TEXT("Attempting to add a row to the editor data storage before it has been fully initialized."));
	const FTableInfoView TableInfo = Environment->GetTableManager().GetInfo(Table);
	checkf(TableInfo.Type != ETableType::Invalid, TEXT("Attempting to add a row to a non-existing table."));
	checkf(!TableInfo.IdTag->IsChildOf(FMassRelation::StaticStruct()),
		TEXT("Attempting to add a row to a relation table. Use CreateRelation or BatchCreateRelations instead."));
#endif
	FActiveCallScope Scope(*this);
	return FTedsRowHandle{ ActiveEditorEntityManager->CreateEntity(Environment->GetTableManager().GetArchetype(Table)).AsNumber() };
	

}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::AddRow(UE::Editor::DataStorage::TableHandle Table,
	UE::Editor::DataStorage::RowCreationCallbackRef OnCreated)
{
	using namespace UE::Editor::DataStorage;

#if DO_CHECK
	checkf(ActiveEditorEntityManager.IsValid() && Environment.IsValid(),
		TEXT("Attempting to add a row to the editor data storage before it has been fully initialized."));
	const FTableInfoView TableInfo = Environment->GetTableManager().GetInfo(Table);
	checkf(TableInfo.Type != ETableType::Invalid, TEXT("Attempting to add a row to a non-existing table."));
	checkf(!TableInfo.IdTag->IsChildOf(FMassRelation::StaticStruct()),
		TEXT("Attempting to add a row to a relation table. Use CreateRelation or BatchCreateRelations instead."));
#endif

	FActiveCallScope Scope(*this);

	TArray<FMassEntityHandle> Entity;
	Entity.Reserve(1);
	TSharedRef<FMassEntityManager::FEntityCreationContext> Context =
		ActiveEditorEntityManager->BatchCreateEntities(Environment->GetTableManager().GetArchetype(Table), 1, Entity);

	checkf(!Entity.IsEmpty(), TEXT("Add row tried to create a new row but none were provided by the backend."));
	RowHandle Result{ Entity[0].AsNumber() };
	OnCreated(FTedsRowHandle{ Entity[0].AsNumber() });
	return Result;
}

bool UEditorDataStorage::AddRow(UE::Editor::DataStorage::RowHandle ReservedRow, UE::Editor::DataStorage::TableHandle Table)
{
	using namespace UE::Editor::DataStorage;

#if DO_CHECK
	checkf(ActiveEditorEntityManager.IsValid() && Environment.IsValid(),
		TEXT("Attempting to add a row to the editor data storage before it has been fully initialized."));
	const FTableInfoView TableInfo = Environment->GetTableManager().GetInfo(Table);
	checkf(TableInfo.Type != ETableType::Invalid, TEXT("Attempting to add a row to a non-existing table."));
	checkf(!TableInfo.IdTag->IsChildOf(FMassRelation::StaticStruct()),
		TEXT("Attempting to add a row to a relation table. Use CreateRelation or BatchCreateRelations instead."));
	checkf(!IsRowAssigned(ReservedRow), TEXT("Attempting to assign a table to row that already has a table assigned."));
#endif

	FActiveCallScope Scope(*this);
	ActiveEditorEntityManager->BuildEntity(
		FMassEntityHandle::FromNumber(ReservedRow.AsNumber()), 
		Environment->GetTableManager().GetArchetype(Table));
		
	return true;
}

bool UEditorDataStorage::AddRow(UE::Editor::DataStorage::RowHandle ReservedRow, UE::Editor::DataStorage::TableHandle Table,
	UE::Editor::DataStorage::RowCreationCallbackRef OnCreated)
{
	using namespace UE::Editor::DataStorage;

#if DO_CHECK
	checkf(ActiveEditorEntityManager.IsValid() && Environment.IsValid(),
		TEXT("Attempting to add a row to the editor data storage before it has been fully initialized."));
	const FTableInfoView TableInfo = Environment->GetTableManager().GetInfo(Table);
	checkf(TableInfo.Type != ETableType::Invalid, TEXT("Attempting to add a row to a non-existing table."));
	checkf(!TableInfo.IdTag->IsChildOf(FMassRelation::StaticStruct()),
		TEXT("Attempting to add a row to a relation table. Use CreateRelation or BatchCreateRelations instead."));
#endif

	FActiveCallScope Scope(*this);
	TSharedRef<FMassEntityManager::FEntityCreationContext> Context =
		ActiveEditorEntityManager->BatchCreateReservedEntities(
			Environment->GetTableManager().GetArchetype(Table), 
			{ FMassEntityHandle::FromNumber(ReservedRow.AsNumber()) });

	OnCreated(ReservedRow);
	return true;
}

bool UEditorDataStorage::BatchAddRow(
	UE::Editor::DataStorage::TableHandle Table, int32 Count, UE::Editor::DataStorage::RowCreationCallbackRef OnCreated)
{
	using namespace UE::Editor::DataStorage;

#if DO_CHECK
	checkf(ActiveEditorEntityManager.IsValid() && Environment.IsValid(),
		TEXT("Attempting to batch add rows to the editor data storage before it has been fully initialized."));
	const FTableInfoView TableInfo = Environment->GetTableManager().GetInfo(Table);
	checkf(TableInfo.Type != ETableType::Invalid, TEXT("Attempting to add rows to a non-existing table."));
	checkf(!TableInfo.IdTag->IsChildOf(FMassRelation::StaticStruct()),
		TEXT("Attempting to add rows to a relation table. Use CreateRelation or BatchCreateRelations instead."));
#endif

	FActiveCallScope Scope(*this);

	TArray<FMassEntityHandle> Entities;
	Entities.Reserve(Count);
	TSharedRef<FMassEntityManager::FEntityCreationContext> Context = 
		ActiveEditorEntityManager->BatchCreateEntities(Environment->GetTableManager().GetArchetype(Table), Count, Entities);
		
	for (FMassEntityHandle Entity : Entities)
	{
		OnCreated(FTedsRowHandle{ Entity.AsNumber() });
	}

	return true;
}

bool UEditorDataStorage::BatchAddRow(UE::Editor::DataStorage::TableHandle Table,
	TConstArrayView<UE::Editor::DataStorage::RowHandle> ReservedHandles, UE::Editor::DataStorage::RowCreationCallbackRef OnCreated)
{
	using namespace UE::Editor::DataStorage;

#if DO_CHECK
	checkf(ActiveEditorEntityManager.IsValid() && Environment.IsValid(),
		TEXT("Attempting to batch add rows to the editor data storage before it has been fully initialized."));
	const FTableInfoView TableInfo = Environment->GetTableManager().GetInfo(Table);
	checkf(TableInfo.Type != ETableType::Invalid, TEXT("Attempting to add rows to a non-existing table."));
	checkf(!TableInfo.IdTag->IsChildOf(FMassRelation::StaticStruct()),
		TEXT("Attempting to add rows to a relation table. Use CreateRelation or BatchCreateRelations instead."));
#endif

	FActiveCallScope Scope(*this);

	TSharedRef<FMassEntityManager::FEntityCreationContext> Context =
		ActiveEditorEntityManager->BatchCreateReservedEntities(
			Environment->GetTableManager().GetArchetype(Table), 
			RowsToMassEntitiesConversion(ReservedHandles));

	for (RowHandle Entity : ReservedHandles)
	{
		OnCreated(Entity);
	}

	return true;
}


void UEditorDataStorage::BatchRemoveRows(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows)
{
	using namespace UE::Editor::DataStorage;

	if (ActiveEditorEntityManager)
	{
		FActiveCallScope Scope(*this);
		ActiveEditorEntityManager->BatchDestroyEntities(RowsToMassEntitiesConversion(Rows));
		Environment->GetMappingTable().MarkDirty();
	}
}

void UEditorDataStorage::RemoveAllRowsWithColumns(TConstArrayView<const UScriptStruct*> Columns)
{
	if (ActiveEditorEntityManager)
	{
		FMassFragmentRequirements Requirements;
		Requirements.Initialize(ActiveEditorEntityManager.ToSharedRef());
		for (const UScriptStruct* Column : Columns)
		{
			if (Column)
			{
				if (Column->IsChildOf(FEditorDataStorageTag::StaticStruct()))
				{
					Requirements.AddTagRequirement(*Column, EMassFragmentPresence::All);
				}
				else
				{
					Requirements.AddRequirement(Column, EMassFragmentAccess::None, EMassFragmentPresence::All);
				}
			}
		}

		TArray<FMassArchetypeHandle> MatchingArchetypes;
		ActiveEditorEntityManager->GetMatchingArchetypes(Requirements, MatchingArchetypes);
		
		if (!MatchingArchetypes.IsEmpty())
		{
			FActiveCallScope Scope(*this);
			
			TArray<FMassArchetypeEntityCollection> Collections;
			Collections.Reserve(MatchingArchetypes.Num());
			for (FMassArchetypeHandle& Archetype : MatchingArchetypes)
			{
				FMassArchetypeEntityCollection Collection(Archetype);
				Collections.Add(MoveTemp(Collection));
			}

			ActiveEditorEntityManager->BatchDestroyEntityChunks(Collections);

			Environment->GetMappingTable().MarkDirty();
		}
	}
}

bool UEditorDataStorage::IsRowAvailable(UE::Editor::DataStorage::RowHandle Row) const
{
	return ActiveEditorEntityManager ? UE::Editor::DataStorage::Legacy::FCommandBuffer::Execute_IsRowAvailable(*ActiveEditorEntityManager, Row) : false;
}

bool UEditorDataStorage::IsRowAssigned(UE::Editor::DataStorage::RowHandle Row) const
{
	return ActiveEditorEntityManager ? UE::Editor::DataStorage::Legacy::FCommandBuffer::Execute_IsRowAssigned(*ActiveEditorEntityManager, Row) : false;
}

bool UEditorDataStorage::IsRowAvailableUnsafe(UE::Editor::DataStorage::RowHandle Row) const
{
	return UE::Editor::DataStorage::Legacy::FCommandBuffer::Execute_IsRowAvailable(*ActiveEditorEntityManager, Row);
}

bool UEditorDataStorage::IsRowAssignedUnsafe(UE::Editor::DataStorage::RowHandle Row) const
{
	return UE::Editor::DataStorage::Legacy::FCommandBuffer::Execute_IsRowAssigned(*ActiveEditorEntityManager, Row);
}

void UEditorDataStorage::FilterRowsBy(UE::Editor::DataStorage::FRowHandleArray& Result,  UE::Editor::DataStorage::FRowHandleArrayView Input, 
	EFilterOptions Options, UE::Editor::DataStorage::Queries::TConstQueryFunction<bool>& Filter) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Editor::DataStorage::Queries;

	if (ActiveEditorEntityManager && Environment && !Input.IsEmpty())
	{
		struct FQueryResult : TResult<bool>
		{
			FRowHandleArray& Result;
			bool bAcceptedResult;

			explicit FQueryResult(FRowHandleArray& Result, bool bAcceptedResult)
				: Result(Result)
				, bAcceptedResult(bAcceptedResult)
			{}

			virtual void Add(RowHandle Row, bool bResultValue) override
			{
				if (bResultValue == bAcceptedResult)
				{
					Result.Add(Row);
				}
			}
		};

		const bool bAcceptedResult = !EnumHasAnyFlags(Options, EFilterOptions::InvertFilter);
		constexpr EFunctionCallConfig CallingFlags = 
			EFunctionCallConfig::VerifyColumns | 
			EFunctionCallConfig::ContinueOnIncompleteRow |
			EFunctionCallConfig::VerifyCapabilityCompatibility |
			EFunctionCallConfig::ReportCapabilityCompatibility;

		FConstDirectContextEnvironment LocalContextEnvironment(*Environment, *this);
		QueryContext_ConstDirectApi Context(LocalContextEnvironment);
		for (RowHandle Row : Input)
		{
			LocalContextEnvironment.SetBatch(FRowHandleArrayView(&Row, 1, 
				FRowHandleArrayView::EFlags::IsSorted | FRowHandleArrayView::EFlags::IsUnique));
			FQueryResult QueryResult(Result, bAcceptedResult);
			if (Filter.Call<CallingFlags>(QueryResult, Context, LocalContextEnvironment) == EFlowControl::Break)
			{
				break;
			}
		}
	}
}

void UEditorDataStorage::AddColumnData(UE::Editor::DataStorage::RowHandle Row, const UScriptStruct* ColumnType,
	const UE::Editor::DataStorage::ColumnCreationCallbackRef Initializer,
	UE::Editor::DataStorage::ColumnCopyOrMoveCallback Relocator)
{
	if (ActiveEditorEntityManager && UE::Mass::IsA<FMassFragment>(ColumnType))
	{
		using namespace UE::Editor::DataStorage;

		// Construct the data into scratch so FColumnCreationInfo can carry it into the capability.
		// The Relocator acts as both MoveConstructor and CopyConstructor since AddColumnData was
		// always single-row and makes no distinction between move and copy for deferred transport.
		void* ScratchData = Environment->GetScratchBuffer().ReserveStruct(*ColumnType);
		Initializer(ScratchData, *ColumnType);

		FColumnCreationInfo Info
		{
			.ColumnType = ColumnType,
			.ColumnData = ScratchData,
			.MoveConstructor = Relocator,
			.CopyConstructor = Relocator,
			.bDataSecured = true
		};

		Queries::FDirectContextEnvironment DirectCallContext(*Environment, *this);
		Queries::FColumnManagementContextCapability::AddColumns(
			DirectCallContext, Row, TArrayView<FColumnCreationInfo>(&Info, 1));
	}
}

const void* UEditorDataStorage::GetColumnData(UE::Editor::DataStorage::RowHandle Row, const UScriptStruct* ColumnType) const
{
	FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
	if (ActiveEditorEntityManager && UE::Mass::IsA<FMassFragment>(ColumnType))
	{
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			FStructView Column = ActiveEditorEntityManager->GetFragmentDataStruct(Entity, ColumnType);
			if (Column.IsValid())
			{
				return Column.GetMemory();
			}
		}
		else if (ActiveEditorEntityManager->IsEntityValid(Entity) && ActiveEditorEntityManager->IsEntityReserved(Entity))
		{
			return Environment->GetDirectDeferredCommands().GetQueuedDataColumn(Row, ColumnType);
		}
	}
	return nullptr;
}

void* UEditorDataStorage::GetColumnData(UE::Editor::DataStorage::RowHandle Row, const UScriptStruct* ColumnType)
{
	return const_cast<void*>(static_cast<const UEditorDataStorage*>(this)->GetColumnData(Row, ColumnType));
}

void UEditorDataStorage::AddColumn(UE::Editor::DataStorage::RowHandle Row, const UE::Editor::DataStorage::FValueTag& Tag, const FName& InValue)
{
	if (ActiveEditorEntityManager)
	{
		const FConstSharedStruct SharedStruct = Environment->GenerateValueTag(Tag, InValue);

		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			FActiveCallScope Scope(*this);
			UE::Editor::DataStorage::Legacy::FCommandBuffer::Execute_AddSharedColumnCommand(*ActiveEditorEntityManager, Row, SharedStruct);
		}
	}
}

void UEditorDataStorage::RemoveColumn(UE::Editor::DataStorage::RowHandle Row, const UE::Editor::DataStorage::FValueTag& Tag)
{
	if (ActiveEditorEntityManager)
	{
		const UScriptStruct* ValueTagType = Environment->GenerateColumnType(Tag);
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			FActiveCallScope Scope(*this);
			UE::Editor::DataStorage::Legacy::FCommandBuffer::Execute_RemoveSharedColumnCommand(*ActiveEditorEntityManager, Row, *ValueTagType);
		}
	}
}

void UEditorDataStorage::BatchAddRemoveColumns(TConstArrayView<UE::Editor::DataStorage::RowHandle> Rows,
	TConstArrayView<const UScriptStruct*> ColumnsToAdd, TConstArrayView<const UScriptStruct*> ColumnsToRemove)
{
	using namespace UE::Editor::DataStorage;
	if (ActiveEditorEntityManager && Environment)
	{
		Queries::FDirectContextEnvironment DirectCallContext(*Environment, *this);
		Queries::FColumnManagementContextCapability::AddRemoveColumns(
			DirectCallContext, FRowHandleArrayView(Rows, FRowHandleArrayView::EFlags::None), ColumnsToAdd, ColumnsToRemove);
	}
}

bool UEditorDataStorage::HasColumns(UE::Editor::DataStorage::RowHandle Row, TConstArrayView<const UScriptStruct*> ColumnTypes) const
{
	if (ActiveEditorEntityManager)
	{
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			bool bHasAllColumns = true;
			FMassArchetypeHandle Archetype = ActiveEditorEntityManager->GetArchetypeForEntity(Entity);
			const FMassArchetypeCompositionDescriptor& Composition = ActiveEditorEntityManager->GetArchetypeComposition(Archetype);

			const UScriptStruct* const* ColumnTypesEnd = ColumnTypes.end();
			for (const UScriptStruct* const* ColumnType = ColumnTypes.begin(); ColumnType != ColumnTypesEnd && bHasAllColumns; ++ColumnType)
			{
				if (UE::Mass::IsA<FMassFragment>(*ColumnType) || UE::Mass::IsA<FMassTag>(*ColumnType))
				{
					bHasAllColumns = Composition.GetElementsBitSet().Contains(*ColumnType);
				}
				else
				{
					return false;
				}
			}
			return bHasAllColumns;
		}
		else if (ActiveEditorEntityManager->IsEntityValid(Entity) && ActiveEditorEntityManager->IsEntityReserved(Entity))
		{
			bool bHasAllColumns = true;
			const UE::Editor::DataStorage::Legacy::FCommandBuffer& CommandBuffer = Environment->GetDirectDeferredCommands();
			const UScriptStruct* const* ColumnTypesEnd = ColumnTypes.end();
			for (const UScriptStruct* const* ColumnType = ColumnTypes.begin(); ColumnType != ColumnTypesEnd && bHasAllColumns; ++ColumnType)
			{
				bHasAllColumns = CommandBuffer.HasColumn(Row, *ColumnType);
			}
			return bHasAllColumns;
		}
	}
	return false;
}

bool UEditorDataStorage::HasColumns(UE::Editor::DataStorage::RowHandle Row, TConstArrayView<TWeakObjectPtr<const UScriptStruct>> ColumnTypes) const
{
	if (ActiveEditorEntityManager)
	{
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			bool bHasAllColumns = true;
			FMassArchetypeHandle Archetype = ActiveEditorEntityManager->GetArchetypeForEntity(Entity);
			const FMassArchetypeCompositionDescriptor& Composition = ActiveEditorEntityManager->GetArchetypeComposition(Archetype);

			const TWeakObjectPtr<const UScriptStruct>* ColumnTypesEnd = ColumnTypes.end();
			for (const TWeakObjectPtr<const UScriptStruct>* WeakColumnType = ColumnTypes.begin(); WeakColumnType != ColumnTypesEnd && bHasAllColumns; ++WeakColumnType)
			{
				if (const UScriptStruct* ColumnType = WeakColumnType->Get())
				{
					if (UE::Mass::IsA<FMassFragment>(ColumnType) || UE::Mass::IsA<FMassTag>(ColumnType))
					{
						bHasAllColumns = Composition.GetElementsBitSet().Contains(ColumnType);
						continue;
					}
				}
				return false;
			}
			return bHasAllColumns;
		}
		else if (ActiveEditorEntityManager->IsEntityValid(Entity) && ActiveEditorEntityManager->IsEntityReserved(Entity))
		{
			bool bHasAllColumns = true;
			const UE::Editor::DataStorage::Legacy::FCommandBuffer& CommandBuffer = Environment->GetDirectDeferredCommands();
			const TWeakObjectPtr<const UScriptStruct>* ColumnTypesEnd = ColumnTypes.end();
			for (const TWeakObjectPtr<const UScriptStruct>* ColumnType = ColumnTypes.begin(); ColumnType != ColumnTypesEnd && bHasAllColumns; ++ColumnType)
			{
				// It's ok if ColumnType is null since it's not de-referenced, only used as a hash.
				bHasAllColumns = CommandBuffer.HasColumn(Row, ColumnType->Get());
			}
			return bHasAllColumns;
		}
		else
		{
			return false;
		}
	}
	return false;
}

void UEditorDataStorage::ListColumns(UE::Editor::DataStorage::RowHandle Row, UE::Editor::DataStorage::ColumnListCallbackRef Callback) const
{
	if (ActiveEditorEntityManager)
	{
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			FMassArchetypeHandle Archetype = ActiveEditorEntityManager->GetArchetypeForEntity(Entity);
			const FMassArchetypeCompositionDescriptor& Composition = ActiveEditorEntityManager->GetArchetypeComposition(Archetype);
			
			auto CallbackWrapper = [&Callback](const UScriptStruct* ColumnType)
				{
					if (ColumnType)
					{
						Callback(*ColumnType);
					}
					return true;
				};
			Composition.GetElementsBitSet().ExportTypes(CallbackWrapper);
		}
		else if (ActiveEditorEntityManager->IsEntityValid(Entity) && ActiveEditorEntityManager->IsEntityReserved(Entity))
		{
			Environment->GetDirectDeferredCommands().ListColumns(Row, Callback);
		}
	}
}

void UEditorDataStorage::ListColumns(UE::Editor::DataStorage::RowHandle Row, UE::Editor::DataStorage::ColumnListWithDataCallbackRef Callback)
{
	if (ActiveEditorEntityManager)
	{
		FMassEntityHandle Entity = FMassEntityHandle::FromNumber(Row.AsNumber());
		if (ActiveEditorEntityManager->IsEntityActive(Entity))
		{
			FMassArchetypeHandle Archetype = ActiveEditorEntityManager->GetArchetypeForEntity(Entity);
			const FMassArchetypeCompositionDescriptor& Composition = ActiveEditorEntityManager->GetArchetypeComposition(Archetype);

			// @todo consider a unified path for FMassElementBitSet
			Composition.Get<FMassFragmentBitSet>().ExportTypes(
				[this, &Callback, Entity](const UScriptStruct* ColumnType)
				{
					if (ColumnType)
					{
						Callback(ActiveEditorEntityManager->GetFragmentDataStruct(Entity, ColumnType).GetMemory(), *ColumnType);
					}
					return true;
				});
			Composition.Get<FMassTagBitSet>().ExportTypes(
				[&Callback](const UScriptStruct* ColumnType)
				{
					if (ColumnType)
					{
						Callback(nullptr, *ColumnType);
					}
					return true;
				});

		}
		else if (ActiveEditorEntityManager->IsEntityValid(Entity) && ActiveEditorEntityManager->IsEntityReserved(Entity))
		{
			Environment->GetDirectDeferredCommands().ListColumns(Row, Callback);
		}
	}
}

bool UEditorDataStorage::MatchesColumns(UE::Editor::DataStorage::RowHandle Row, const UE::Editor::DataStorage::Queries::FConditions& Conditions) const
{
	if (ActiveEditorEntityManager)
	{
		checkf(Conditions.IsCompiled(), TEXT("Query Conditions must be compiled before they can be used"));

		TArray<TWeakObjectPtr<const UScriptStruct>> Columns;
		
		ListColumns(Row, [&Columns](const UScriptStruct& InColumn)
		{
			Columns.Add(&InColumn);
		});
		
		return Conditions.Verify(Columns);
	}
	return false;
}


UE::Editor::DataStorage::FHierarchyHandle UEditorDataStorage::RegisterHierarchy(
	const UE::Editor::DataStorage::FHierarchyRegistrationParams& Params)
{
	return Environment->GetHierarchyRegistrar().RegisterHierarchy(this, Params);
}

UE::Editor::DataStorage::FHierarchyHandle UEditorDataStorage::FindHierarchyByName(const FName& InName) const
{
	return Environment->GetHierarchyRegistrar().FindHierarchyByName(InName);
}

bool UEditorDataStorage::IsValidHierarchyHandle(UE::Editor::DataStorage::FHierarchyHandle Handle) const
{
	return Environment->GetHierarchyRegistrar().GetAccessInterface(Handle) != nullptr;
}

const UScriptStruct* UEditorDataStorage::GetChildTagType(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->GetChildTagType();
	}
	return nullptr;
}

const UScriptStruct* UEditorDataStorage::GetParentTagType(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->GetParentTagType();
	}
	return nullptr;
}

const UScriptStruct* UEditorDataStorage::GetHierarchyDataColumnType(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->GetHierarchyDataColumnType();
	}
	return nullptr;
}

const UScriptStruct* UEditorDataStorage::GetParentChangedColumnType(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->GetParentChangedColumnType();
	}
	return nullptr;
}

const UScriptStruct* UEditorDataStorage::GetUnresolvedParentColumnType(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->GetUnresolvedParentColumnType();
	}
	return nullptr;
}

void UEditorDataStorage::ResolveHierarchy(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle)
{
	Environment->GetHierarchyRegistrar().ResolveHierarchy(*this, InHierarchyHandle);
}

void UEditorDataStorage::ListHierarchyNames(TFunctionRef<void(const FName& HierarchyName)> Callback) const
{
	Environment->GetHierarchyRegistrar().ListHierarchyNames(Callback);
}

void UEditorDataStorage::SetParentRow(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle, UE::Editor::DataStorage::RowHandle Target,
	UE::Editor::DataStorage::RowHandle Parent)
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		AccessInterface->SetParentRow(this, Target, Parent);
	}
}

void UEditorDataStorage::SetUnresolvedParent(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle, UE::Editor::DataStorage::RowHandle Target,
	UE::Editor::DataStorage::FMapKey ParentId, FName MappingDomain)
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		AccessInterface->SetUnresolvedParent(this, Target, ParentId, MappingDomain);
	}
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::GetParentRow(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle,
	UE::Editor::DataStorage::RowHandle Target) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->GetParentRow(this, Target);
	}
	return UE::Editor::DataStorage::InvalidRowHandle;
}

TFunction<UE::Editor::DataStorage::RowHandle(const void*, const UScriptStruct*)> UEditorDataStorage::CreateParentExtractionFunction(
	UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->CreateParentExtractionFunction();
	}
	return [](const void*, const UScriptStruct*) { return UE::Editor::DataStorage::InvalidRowHandle; };
}

bool UEditorDataStorage::HasChildren(UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle, UE::Editor::DataStorage::RowHandle Row) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->HasChildren(*this, Row);
	}
	return false;
}

void UEditorDataStorage::WalkDepthFirst(
	UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle,
	UE::Editor::DataStorage::RowHandle Row,
	FHierarchyIterationCallback VisitFn,
	ETraversalOrder TraversalOrder) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->WalkDepthFirst(*this, Row, MoveTemp(VisitFn), TraversalOrder);
	}
}

bool UEditorDataStorage::IterateChildren(
	UE::Editor::DataStorage::FHierarchyHandle InHierarchyHandle,
	UE::Editor::DataStorage::RowHandle Row,
	TFunctionRef<bool(const ICoreProvider& Context, UE::Editor::DataStorage::RowHandle Child)> VisitFn) const
{
	if (const UE::Editor::DataStorage::FTedsHierarchyAccessInterface* AccessInterface = Environment->GetHierarchyRegistrar().GetAccessInterface(InHierarchyHandle))
	{
		return AccessInterface->IterateChildren(*this, Row, MoveTemp(VisitFn));
	}
	return false;
}

//
// Relations Interface Implementation
//

UE::Editor::DataStorage::RelationTypeHandle UEditorDataStorage::RegisterRelationType(
	const UE::Editor::DataStorage::FRelationRegistrationParams& Params)
{
	using namespace UE::Editor::DataStorage;

	if (!ActiveEditorEntityManager)
	{
		return InvalidRelationTypeHandle;
	}

	// The type and its queries already exist, and setting it up again would reset its interval version.
	const RelationTypeHandle ExistingHandle = Environment->GetRelationAdapter().FindRelationType(Params.Name);
	if (ExistingHandle != InvalidRelationTypeHandle)
	{
		return ExistingHandle;
	}

	const RelationTypeHandle Handle = Environment->GetRelationAdapter().RegisterRelationType(
		*ActiveEditorEntityManager, Environment->GetTableManager(), Params);

	if (Handle == InvalidRelationTypeHandle)
	{
		return InvalidRelationTypeHandle;
	}

	if (Params.Traits.HierarchyMode != EHierarchyMode::Disabled)
	{
		using namespace UE::Editor::DataStorage::Queries;

		const EHierarchyMode Mode = Params.Traits.HierarchyMode;
		FTedsHierarchicalRelationManager& HierarchyManager = Environment->GetHierarchicalRelationManager();
		HierarchyManager.RegisterHierarchyMode(Handle, Mode, Params.Traits.IntervalGap, Params.Traits.Object.bExclusive,
			Environment->GetRelationAdapter().GetRelationTag(Handle));

		// Destruction policies remove relation rows without going through DestroyRelation, so their hierarchy metadata is cleaned up here.
		// CleanUp and Cascade remove the relation rows of a removed participant. Orphan doesn't remove them yet, so they never get here.
		// One observer per metadata column serves every hierarchical type of that mode.
		if (HierarchyManager.ClaimRemovalObserver(Mode))
		{
			const bool bIntervalEncoded = Mode == EHierarchyMode::IntervalEncoded;
			const UScriptStruct* MetadataStruct = bIntervalEncoded
				? FIntervalEncodedHierarchyMetadata::StaticStruct()
				: FWalkOnlyHierarchyMetadata::StaticStruct();

			struct FRemovedHierarchyRelation
			{
				RowHandle Subject;
				RowHandle Object;
				RowHandle RelationRow;
			};

			RegisterQuery(
				Select(
					bIntervalEncoded ? TEXT("Remove IntervalEncoded hierarchy metadata") : TEXT("Remove WalkOnly hierarchy metadata"),
					FObserver(FObserver::EEvent::Remove, MetadataStruct),
					[this, Mode](IQueryContext& Context, const RowHandle* Rows)
					{
						// All rows of a batch share a table. A relation row carries its own relation tag and the tag of each relation it
						// takes part in, so more than one type can match. Only the type a row belongs to has it mapped, and
						// HandleRelationRowRemoved leaves the others alone.
						const TConstArrayView<FTedsHierarchicalRelationManager::FTypeTag> TypeTags =
							Environment->GetHierarchicalRelationManager().GetTypeTags(Mode);
						TArrayView<FRemovedHierarchyRelation> RemovedRelations;
						for (const FTedsHierarchicalRelationManager::FTypeTag& TypeTag : TypeTags)
						{
							if (Context.HasColumn(TypeTag.Tag))
							{
								if (RemovedRelations.IsEmpty())
								{
									const FMassRelationFragment* Relation =
										static_cast<const FMassRelationFragment*>(Context.GetColumn(FMassRelationFragment::StaticStruct()));
									const int32 RowCount = static_cast<int32>(Context.GetRowCount());
									RemovedRelations =
										Environment->GetScratchBuffer().AllocateUninitializedArray<FRemovedHierarchyRelation>(RowCount);
									const RowHandle* RowIt = Rows;
									for (FRemovedHierarchyRelation& RemovedRelation : RemovedRelations)
									{
										RemovedRelation.Subject = RowHandle{ Relation->Subject.AsNumber() };
										RemovedRelation.Object = RowHandle{ Relation->Object.AsNumber() };
										RemovedRelation.RelationRow = *RowIt;
										++Relation;
										++RowIt;
									}
								}

								// Deferred until the removal is flushed, so the relation data the manager reads is settled. Commands
								// queued earlier in the same flush still see the orphaned rows numbered under their former ancestors.
								Context.PushCommand([this, Type = TypeTag.Type, RemovedRelations]()
								{
									FTedsHierarchicalRelationManager& Manager = Environment->GetHierarchicalRelationManager();
									for (const FRemovedHierarchyRelation& RemovedRelation : RemovedRelations)
									{
										Manager.HandleRelationRowRemoved(
											*this, Type, RemovedRelation.Subject, RemovedRelation.Object, RemovedRelation.RelationRow);
									}
								});
							}
						}
					})
				.ReadOnly(FMassRelationFragment::StaticStruct())
				.Compile());
		}
	}

	// Generate optional change-notification columns and register FrameEnd cleanup processors.
	auto GenerateAndRegisterCleanup = [this, Handle](bool bEnable, const UScriptStruct* TemplateType, const FName& Identifier)
		-> const UScriptStruct*
	{
		using namespace UE::Editor::DataStorage::Queries;
		if (!bEnable)
		{
			return nullptr;
		}
		const UScriptStruct* Column = GenerateDynamicColumnType(*TemplateType, Identifier);
		if (Column)
		{
			// Remove the change column from all matching rows at FrameEnd.
			RegisterQuery(
				Select(
					*FString::Printf(TEXT("Cleanup RelationChanged %s"), *Identifier.ToString()),
					FPhaseAmble(FPhaseAmble::ELocation::Postamble, EQueryTickPhase::FrameEnd),
					[Column](IQueryContext& Context, const RowHandle* Rows)
					{
						Context.RemoveColumns(
							TConstArrayView<RowHandle>(Rows, Context.GetRowCount()),
							{Column});
					})
				.Where()
					.All(Column)
				.Compile());
		}
		return Column;
	};

	const UScriptStruct* SubjectChanged = GenerateAndRegisterCleanup(
		Params.bEnableSubjectChangedColumn,
		FTedsRelationSubjectChanged_Template::StaticStruct(),
		Params.Name);
	const UScriptStruct* ObjectChanged = GenerateAndRegisterCleanup(
		Params.bEnableObjectChangedColumn,
		FTedsRelationObjectChanged_Template::StaticStruct(),
		Params.Name);

	if (SubjectChanged || ObjectChanged)
	{
		Environment->GetRelationAdapter().SetChangedColumns(Handle, SubjectChanged, ObjectChanged);
	}

	// Stamps the change columns on the participants that are still alive whenever a relation row is removed. That includes rows removed
	// by a destruction policy when a participant is destroyed, which don't go through DestroyRelation. Rows removed by DestroyRelation
	// are stamped again here, which doesn't change anything.
	if (SubjectChanged || ObjectChanged)
	{
		using namespace UE::Editor::DataStorage::Queries;

		const UScriptStruct* RelationTag = Environment->GetRelationAdapter().GetRelationTag(Handle);
		// The relation tag is also added to participant rows, so the relation fragment is required to only match relation rows.
		RegisterQuery(
			Select(
				*FString::Printf(TEXT("Relation destroyed %s"), *Params.Name.ToString()),
				FObserver(FObserver::EEvent::Remove, RelationTag),
				[SubjectChanged, ObjectChanged](IQueryContext& Context, const RowHandle* Rows)
				{
					const FMassRelationFragment* Relations = static_cast<const FMassRelationFragment*>(Context.GetColumn(FMassRelationFragment::StaticStruct()));
					if (!Relations)
					{
						return;
					}
					FRowHandleArray Subjects;
					FRowHandleArray Objects;
					const int32 RowCount = Context.GetRowCount();
					for (int32 Index = 0; Index < RowCount; ++Index)
					{
						const RowHandle Subject{ Relations[Index].Subject.AsNumber() };
						const RowHandle Object{ Relations[Index].Object.AsNumber() };
						if (SubjectChanged && Context.IsRowAssigned(Subject))
						{
							Subjects.Add(Subject);
						}
						if (ObjectChanged && Context.IsRowAssigned(Object))
						{
							Objects.Add(Object);
						}
					}
					if (!Subjects.IsEmpty())
					{
						FBatchBuilderScope Scope = Context.CreateStagedBuilderScope(Subjects.GetRows());
						Context.ChangeColumns(Scope).AddZeroed(SubjectChanged).Commit();
					}
					if (!Objects.IsEmpty())
					{
						FBatchBuilderScope Scope = Context.CreateStagedBuilderScope(Objects.GetRows());
						Context.ChangeColumns(Scope).AddZeroed(ObjectChanged).Commit();
					}
				})
			.ReadOnly(FMassRelationFragment::StaticStruct())
			.Compile());
	}

	return Handle;
}

bool UEditorDataStorage::IsValidRelationType(UE::Editor::DataStorage::RelationTypeHandle Type) const
{
	if (!ActiveEditorEntityManager)
	{
		return false;
	}

	return Environment->GetRelationAdapter().IsValidRelationType(Type);
}

const UE::Editor::DataStorage::FTedsRelationTraits* UEditorDataStorage::GetRelationTypeTraits(
	UE::Editor::DataStorage::RelationTypeHandle Type) const
{
	if (!ActiveEditorEntityManager)
	{
		return nullptr;
	}

	return Environment->GetRelationAdapter().GetTraits(Type);
}

void UEditorDataStorage::ListRelationTypes(
	TFunctionRef<void(UE::Editor::DataStorage::RelationTypeHandle, const FName&)> Callback) const
{
	if (ActiveEditorEntityManager)
	{
		Environment->GetRelationAdapter().ListTypes(Callback);
	}
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::CreateRelation(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	UE::Editor::DataStorage::RowHandle Object)
{
	if (ActiveEditorEntityManager)
	{
		// Observers of the relation's columns can queue changes, which are applied before this returns.
		FActiveCallScope Scope(*this);
		return Environment->GetRelationAdapter().CreateRelation(*Environment, *this, Type, Subject, Object);
	}
	else
	{
		return UE::Editor::DataStorage::InvalidRowHandle;
	}
}

void UEditorDataStorage::BatchCreateRelations(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	TConstArrayView<UE::Editor::DataStorage::RowHandle> Subjects,
	TConstArrayView<UE::Editor::DataStorage::RowHandle> Objects,
	TArray<UE::Editor::DataStorage::RowHandle>* OutRelationRows)
{
	// An empty batch opens no call scope, as the outermost scope flushes the work staged so far.
	if (ActiveEditorEntityManager && !Subjects.IsEmpty() && !Objects.IsEmpty())
	{
		FActiveCallScope Scope(*this);
		Environment->GetRelationAdapter().CreateRelations(
			*Environment, *this, Type, Subjects, Objects, UE::Editor::DataStorage::FTedsRelationAdapter::FCreationParams(), OutRelationRows);
	}
	else if (OutRelationRows)
	{
		OutRelationRows->Reset();
	}
}

bool UEditorDataStorage::DestroyRelation(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	UE::Editor::DataStorage::RowHandle Object)
{
	if (ActiveEditorEntityManager)
	{
		FActiveCallScope Scope(*this);
		return Environment->GetRelationAdapter().DestroyRelation(*Environment, *this, Type, Subject, Object);
	}
	else
	{
		return false;
	}
}

bool UEditorDataStorage::HasRelation(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	UE::Editor::DataStorage::RowHandle Object) const
{
	if (!ActiveEditorEntityManager)
	{
		return false;
	}

	// Mass's RelationManager treats entity handles as valid; returning early
	// for unassigned rows avoids asking about relations on entities that do
	// not yet (or no longer) exist.
	if (!IsRowAssigned(Subject) || !IsRowAssigned(Object))
	{
		return false;
	}

	// Guard: Mass populates RelationData lazily on first CreateRelationInstance.
	if (!Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return false;
	}
	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	return ActiveEditorEntityManager->GetRelationManager().IsSubjectOfRelation(
		MassHandle, FMassEntityHandle::FromNumber(Subject.AsNumber()), FMassEntityHandle::FromNumber(Object.AsNumber()));
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::FindRelation(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	UE::Editor::DataStorage::RowHandle Object) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Mass;

	if (!ActiveEditorEntityManager)
	{
		return InvalidRowHandle;
	}
	
	// Mass's RelationManager treats entity handles as valid; returning early
	// for unassigned rows avoids asking about relations on entities that do
	// not yet (or no longer) exist.
	if (!IsRowAssigned(Subject) || !IsRowAssigned(Object))
	{
		return InvalidRowHandle;
	}
	
	FTedsRelationAdapter& RelationAdapter = Environment->GetRelationAdapter();
	if (!RelationAdapter.HasMassRelationData(Type))
	{
		return InvalidRowHandle;
	}
	
	// The same lookup DestroyRelation uses, so an orphaned pair whose object row was removed doesn't match the row that reused it.
	const FMassEntityHandle MassRelation = ActiveEditorEntityManager->GetRelationManager().FindRelationInstance(
		RelationAdapter.GetMassHandle(Type), FMassEntityHandle::FromNumber(Subject.AsNumber()), FMassEntityHandle::FromNumber(Object.AsNumber()));
	return MassRelation.IsValid() ? FTedsRowHandle{ MassRelation.AsNumber() } : InvalidRowHandle;
}

UE::Editor::DataStorage::FResolvedRelationResult UEditorDataStorage::ResolveRelation(
	UE::Editor::DataStorage::RowHandle RelationRow) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Mass;
	
	if (!ActiveEditorEntityManager || !IsRowAssigned(RelationRow))
	{
		return {};
	}
	
	if (const FMassRelationFragment* Relation = ActiveEditorEntityManager->GetFragmentDataPtr<FMassRelationFragment>(FMassEntityHandle::FromNumber(RelationRow.AsNumber())))
	{
		const RowHandle Subject{ Relation->Subject.AsNumber() };
		const RowHandle Object{ Relation->Object.AsNumber() };
		
		if (IsRowAvailable(Subject) && IsRowAvailable(Object))
		{
			return FResolvedRelationResult {
				.Subject = Subject,
				.Object = Object
			};
		}
	}
	return {};
}

void UEditorDataStorage::ForEachRelationBySubject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	TFunctionRef<void(UE::Editor::DataStorage::RowHandle Relation, UE::Editor::DataStorage::RowHandle Object)> Callback) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Mass;
	
	if (!ActiveEditorEntityManager || !IsRowAssigned(Subject))
	{
		return;
	}
	
	FTedsRelationAdapter& RelationAdapter = Environment->GetRelationAdapter();
	if (!RelationAdapter.HasMassRelationData(Type))
	{
		return;
	}
	
	FRelationData& RelationData = ActiveEditorEntityManager->GetRelationManager().GetRelationDataChecked(RelationAdapter.GetMassHandle(Type));
	if (FRelationData::FRelationInstanceData* SubjectData = RelationData.RoleMap.Find(FMassEntityHandle::FromNumber(Subject.AsNumber())))
	{
		for (const FMassRelationRoleInstanceHandle& RelationInstanceHandle : (*SubjectData)[ERelationRole::Object])
		{
			const FMassEntityHandle MassRelation = RelationInstanceHandle.GetRelationEntityHandle(*ActiveEditorEntityManager);
			const FMassEntityHandle MassObject = RelationInstanceHandle.GetRoleEntityHandle(*ActiveEditorEntityManager);
			Callback(FTedsRowHandle{ MassRelation.AsNumber() }, FTedsRowHandle{ MassObject.AsNumber() });
		}
	}
}

void UEditorDataStorage::ForEachRelationByObject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Object,
	TFunctionRef<void(UE::Editor::DataStorage::RowHandle Relation, UE::Editor::DataStorage::RowHandle Subject)> Callback) const
{
	using namespace UE::Editor::DataStorage;
	using namespace UE::Mass;
	
	if (!ActiveEditorEntityManager || !IsRowAssigned(Object))
	{
		return;
	}
	
	FTedsRelationAdapter& RelationAdapter = Environment->GetRelationAdapter();
	if (!RelationAdapter.HasMassRelationData(Type))
	{
		return;
	}
	
	FRelationData& RelationData = ActiveEditorEntityManager->GetRelationManager().GetRelationDataChecked(RelationAdapter.GetMassHandle(Type));
	if (FRelationData::FRelationInstanceData* ObjectData = RelationData.RoleMap.Find(FMassEntityHandle::FromNumber(Object.AsNumber())))
	{
		for (const FMassRelationRoleInstanceHandle& RelationInstanceHandle : (*ObjectData)[ERelationRole::Subject])
		{
			const FMassEntityHandle MassRelation = RelationInstanceHandle.GetRelationEntityHandle(*ActiveEditorEntityManager);
			const FMassEntityHandle MassSubject = RelationInstanceHandle.GetRoleEntityHandle(*ActiveEditorEntityManager);
			Callback(FTedsRowHandle{ MassRelation.AsNumber() }, FTedsRowHandle{ MassSubject.AsNumber() });
		}
	}
}

bool UEditorDataStorage::HasRelationObject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject) const
{
	using namespace UE::Editor::DataStorage;
	if (!ActiveEditorEntityManager || !Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return false;
	}
	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	return ActiveEditorEntityManager->GetRelationManager().HasRelationObjects(
		MassHandle, FMassEntityHandle::FromNumber(Subject.AsNumber()));
}

bool UEditorDataStorage::HasRelationSubject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Object) const
{
	using namespace UE::Editor::DataStorage;
	if (!ActiveEditorEntityManager || !Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return false;
	}
	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	return ActiveEditorEntityManager->GetRelationManager().HasRelationSubjects(
		MassHandle, FMassEntityHandle::FromNumber(Object.AsNumber()));
}

void UEditorDataStorage::GetRelationObjects(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	TArray<UE::Editor::DataStorage::RowHandle>& OutObjects) const
{
	using namespace UE::Editor::DataStorage;
	OutObjects.Reset();

	if (!ActiveEditorEntityManager)
	{
		return;
	}

	if (!Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return;
	}
	// Append straight into OutObjects rather than through a temporary Mass array. A subject has few
	// objects, so this costs no extra growth, and callers that reuse OutObjects don't allocate at all.
	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	ActiveEditorEntityManager->GetRelationManager().ForEachRelationObject(
		MassHandle, FMassEntityHandle::FromNumber(Subject.AsNumber()),
		[&OutObjects](FMassEntityHandle Handle)
		{
			OutObjects.Add(FTedsRowHandle{ Handle.AsNumber() });
		});
}

void UEditorDataStorage::GetRelationSubjects(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Object,
	TArray<UE::Editor::DataStorage::RowHandle>& OutSubjects) const
{
	using namespace UE::Editor::DataStorage;
	OutSubjects.Reset();

	if (!ActiveEditorEntityManager)
	{
		return;
	}

	if (!Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return;
	}
	// Append straight into OutSubjects rather than through a temporary Mass array. Callers that reuse
	// OutSubjects don't allocate at all; for a new array, growth replaces the temporary array's allocation.
	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	ActiveEditorEntityManager->GetRelationManager().ForEachRelationSubject(
		MassHandle, FMassEntityHandle::FromNumber(Object.AsNumber()),
		[&OutSubjects](FMassEntityHandle Handle)
		{
			OutSubjects.Add(FTedsRowHandle{ Handle.AsNumber() });
		});
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::GetRelationObject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject) const
{
	using namespace UE::Editor::DataStorage;

	// Visit the objects in place instead of copying them into temporary arrays: this is called for
	// every parent lookup, so it shouldn't allocate. For relations with an exclusive Object there's at
	// most one object; otherwise keep the first one, as before.
	RowHandle Result = InvalidRowHandle;
	ForEachRelationObject(Type, Subject, [&Result](RowHandle Object)
		{
			if (Result == InvalidRowHandle)
			{
				Result = Object;
			}
		});
	return Result;
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::GetRelationSubject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Object) const
{
	using namespace UE::Editor::DataStorage;

	// Visit the subjects in place instead of copying them into temporary arrays. For relations with an
	// exclusive Subject there's at most one subject; otherwise keep the first one, as before.
	RowHandle Result = InvalidRowHandle;
	ForEachRelationSubject(Type, Object, [&Result](RowHandle Subject)
		{
			if (Result == InvalidRowHandle)
			{
				Result = Subject;
			}
		});
	return Result;
}

bool UEditorDataStorage::IsDescendantOf(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Descendant,
	UE::Editor::DataStorage::RowHandle Ancestor,
	bool bIncludeSelf) const
{
	if (!ActiveEditorEntityManager)
	{
		return false;
	}

	const bool bExclusiveObject = Environment->GetRelationAdapter().HasExclusiveObject(Type);
	return Environment->GetHierarchicalRelationManager().IsDescendantOf(*this, Type, Descendant, Ancestor, bIncludeSelf, bExclusiveObject);
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::GetHierarchyRoot(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Row) const
{
	if (!ActiveEditorEntityManager)
	{
		return UE::Editor::DataStorage::InvalidRowHandle;
	}

	return Environment->GetHierarchicalRelationManager().GetHierarchyRoot(*this, Type, Row);
}

int32 UEditorDataStorage::GetHierarchyDepth(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Row) const
{
	if (!ActiveEditorEntityManager)
	{
		return 0;
	}

	return Environment->GetHierarchicalRelationManager().GetHierarchyDepth(*this, Type, Row);
}

void UEditorDataStorage::GetDescendants(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Ancestor,
	TArray<UE::Editor::DataStorage::RowHandle>& OutDescendants) const
{
	if (!ActiveEditorEntityManager)
	{
		OutDescendants.Reset();
		return;
	}

	// A revisit is only a cycle on tree-shaped types; elsewhere it is a descendant shared between several objects.
	const bool bAssertOnRevisit = Environment->GetRelationAdapter().HasExclusiveObject(Type);
	Environment->GetHierarchicalRelationManager().GetDescendants(*this, Type, Ancestor, bAssertOnRevisit, OutDescendants);
}

void UEditorDataStorage::GetAncestors(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Descendant,
	TArray<UE::Editor::DataStorage::RowHandle>& OutAncestors) const
{
	if (!ActiveEditorEntityManager)
	{
		OutAncestors.Reset();
		return;
	}

	Environment->GetHierarchicalRelationManager().GetAncestors(*this, Type, Descendant, OutAncestors);
}

void UEditorDataStorage::TraverseDescendants(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle StartRow,
	FRelationTraversalCallback Callback,
	ETraversalOrder Order,
	int32 MaxDepth) const
{
	if (!ActiveEditorEntityManager)
	{
		return;
	}

	// A revisit is only a cycle on tree-shaped types; elsewhere it is a descendant shared between several objects.
	const bool bAssertOnRevisit = Environment->GetRelationAdapter().HasExclusiveObject(Type);
	Environment->GetHierarchicalRelationManager().TraverseDescendants(*this, Type, StartRow, bAssertOnRevisit, Callback, Order, MaxDepth);
}

void UEditorDataStorage::ForEachRelationObject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Subject,
	TFunctionRef<void(UE::Editor::DataStorage::RowHandle)> Callback) const
{
	using namespace UE::Editor::DataStorage;

	if (!ActiveEditorEntityManager)
	{
		return;
	}

	if (!Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return;
	}

	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	ActiveEditorEntityManager->GetRelationManager().ForEachRelationObject(
		MassHandle, FMassEntityHandle::FromNumber(Subject.AsNumber()),
		[&Callback](FMassEntityHandle MassHandle)
		{
			Callback(FTedsRowHandle{ MassHandle.AsNumber() });
		});
}

void UEditorDataStorage::ForEachRelationSubject(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Object,
	TFunctionRef<void(UE::Editor::DataStorage::RowHandle)> Callback) const
{
	using namespace UE::Editor::DataStorage;

	if (!ActiveEditorEntityManager)
	{
		return;
	}

	if (!Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return;
	}

	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	ActiveEditorEntityManager->GetRelationManager().ForEachRelationSubject(
		MassHandle, FMassEntityHandle::FromNumber(Object.AsNumber()),
		[&Callback](FMassEntityHandle MassHandle)
		{
			Callback(FTedsRowHandle{ MassHandle.AsNumber() });
		});
}

void UEditorDataStorage::TraverseAncestors(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Descendant,
	TFunctionRef<bool(UE::Editor::DataStorage::RowHandle, int32)> Callback) const
{
	using namespace UE::Editor::DataStorage;

	constexpr int32 MaxAncestorWalkDepth = 65536;
	RowHandle Current = GetRelationObject(Type, Descendant);
	int32 Depth = 1;
	while (Current != InvalidRowHandle && Depth < MaxAncestorWalkDepth)
	{
		if (!Callback(Current, Depth))
		{
			break;
		}
		Current = GetRelationObject(Type, Current);
		++Depth;
	}
}

int32 UEditorDataStorage::ComputeDescendantCount(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Ancestor) const
{
	int32 Count = 0;
	TraverseDescendants(Type, Ancestor,
		[&Count](UE::Editor::DataStorage::RowHandle, UE::Editor::DataStorage::RowHandle, int32)
		{
			++Count;
		});
	return Count;
}

bool UEditorDataStorage::HasRelationSubjects(
	UE::Editor::DataStorage::RelationTypeHandle Type,
	UE::Editor::DataStorage::RowHandle Object) const
{
	using namespace UE::Editor::DataStorage;

	if (!ActiveEditorEntityManager || !Environment->GetRelationAdapter().HasMassRelationData(Type))
	{
		return false;
	}

	const UE::Mass::FTypeHandle MassHandle = Environment->GetRelationAdapter().GetMassHandle(Type);
	return ActiveEditorEntityManager->GetRelationManager().HasRelationSubjects(
		MassHandle, FMassEntityHandle::FromNumber(Object.AsNumber()));
}

void UEditorDataStorage::RegisterTickGroup(
	FName GroupName, UE::Editor::DataStorage::EQueryTickPhase Phase, FName BeforeGroup, FName AfterGroup, UE::Editor::DataStorage::EExecutionMode ExecutionMode)
{
	Environment->GetQueryStore().RegisterTickGroup(GroupName, Phase, BeforeGroup, AfterGroup, ExecutionMode);
}

void UEditorDataStorage::UnregisterTickGroup(FName GroupName, UE::Editor::DataStorage::EQueryTickPhase Phase)
{
	Environment->GetQueryStore().UnregisterTickGroup(GroupName, Phase);
}

UE::Editor::DataStorage::QueryHandle UEditorDataStorage::RegisterQuery(UE::Editor::DataStorage::FQueryDescription&& Query)
{
	return (ActiveEditorEntityManager && ActiveEditorPhaseManager)
		? Environment->GetQueryStore().RegisterQuery(MoveTemp(Query), *Environment, *ActiveEditorEntityManager, *ActiveEditorPhaseManager).Packed()
		: UE::Editor::DataStorage::InvalidQueryHandle;
}

void UEditorDataStorage::UnregisterQuery(UE::Editor::DataStorage::QueryHandle Query)
{
	if (ActiveEditorEntityManager && ActiveEditorPhaseManager)
	{
		const UE::Editor::DataStorage::FExtendedQueryStore::Handle StorageHandle(Query);
		Environment->GetQueryStore().UnregisterQuery(StorageHandle, *ActiveEditorEntityManager, *ActiveEditorPhaseManager);
	}
}

const UE::Editor::DataStorage::FQueryDescription& UEditorDataStorage::GetQueryDescription(UE::Editor::DataStorage::QueryHandle Query) const
{
	const UE::Editor::DataStorage::FExtendedQueryStore::Handle StorageHandle(Query);
	return Environment->GetQueryStore().GetQueryDescription(StorageHandle);
}

void UEditorDataStorage::RefreshQueryExecutionModes()
{
	bQueryExecutionModesDirty = true;
}

uint64 UEditorDataStorage::CalculateQueryTablesTopologyHash(UE::Editor::DataStorage::QueryHandle Query) const
{
	const UE::Editor::DataStorage::FExtendedQueryStore::Handle StorageHandle(Query);
	return Environment->GetQueryStore().CalculateQueryTablesTopologyHash(StorageHandle);
}

FName UEditorDataStorage::GetQueryTickGroupName(UE::Editor::DataStorage::EQueryTickGroups Group) const
{
	using namespace UE::Editor::DataStorage;

	switch (Group)
	{
		case EQueryTickGroups::Default:
			return TickGroupName_Default;
		case EQueryTickGroups::PreUpdate:
			return TickGroupName_PreUpdate;
		case EQueryTickGroups::Update:
			return TickGroupName_Update;
		case EQueryTickGroups::PostUpdate:
			return TickGroupName_PostUpdate;
		case EQueryTickGroups::SyncExternalToDataStorage:
			return TickGroupName_SyncExternalToDataStorage;
		case EQueryTickGroups::SyncDataStorageToExternal:
			return TickGroupName_SyncDataStorageToExternal;
		case EQueryTickGroups::SyncWidgets:
			return TickGroupName_SyncWidget;
		default:
			checkf(false, TEXT("EQueryTickGroups value %i can't be translated to a group name by this Data Storage backend."), static_cast<int>(Group));
			return NAME_None;
	}
}

UE::Editor::DataStorage::FQueryResult UEditorDataStorage::RunQuery(UE::Editor::DataStorage::QueryHandle Query)
{
	using namespace UE::Editor::DataStorage;
	TRACE_CPUPROFILER_EVENT_SCOPE(TEDS.RunQuery);

	if (ActiveEditorEntityManager)
	{
		// There's no need to scope this because this version of the query isn't running anything that could change tables.
		const FExtendedQueryStore::Handle StorageHandle(Query);
		return Environment->GetQueryStore().RunQuery(*ActiveEditorEntityManager, StorageHandle);
	}
	else
	{
		return FQueryResult();
	}
}

UE::Editor::DataStorage::FQueryResult UEditorDataStorage::RunQuery(
	UE::Editor::DataStorage::QueryHandle Query, UE::Editor::DataStorage::DirectQueryCallbackRef Callback)
{
	using namespace UE::Editor::DataStorage;

	TRACE_CPUPROFILER_EVENT_SCOPE(TEDS.RunQuery);

	if (ActiveEditorEntityManager)
	{
		FActiveCallScope Scope(*this);
		const FExtendedQueryStore::Handle StorageHandle(Query);
		return Environment->GetQueryStore().RunQuery(*ActiveEditorEntityManager, *Environment, StorageHandle, 
			EDirectQueryExecutionFlags::Default, Callback);
	}
	else
	{
		return FQueryResult();
	}
}

UE::Editor::DataStorage::FQueryResult UEditorDataStorage::RunQuery(
	UE::Editor::DataStorage::QueryHandle Query, UE::Editor::DataStorage::EDirectQueryExecutionFlags InFlags,
	UE::Editor::DataStorage::DirectQueryCallbackRef Callback)
{
	using namespace UE::Editor::DataStorage;

	TRACE_CPUPROFILER_EVENT_SCOPE(TEDS.RunQuery);

	if (ActiveEditorEntityManager)
	{
		FActiveCallScope Scope(*this);
		const FExtendedQueryStore::Handle StorageHandle(Query);
		return Environment->GetQueryStore().RunQuery(*ActiveEditorEntityManager, *Environment, StorageHandle, InFlags, Callback);
	}
	else
	{
		return FQueryResult();
	}
}

UE::Editor::DataStorage::FQueryResult UEditorDataStorage::RunQuery(
	UE::Editor::DataStorage::QueryHandle Query,
	UE::Editor::DataStorage::ERunQueryFlags InFlags,
	const UE::Editor::DataStorage::Queries::TQueryFunction<void>& Callback)
{
	using namespace UE::Editor::DataStorage;

	TRACE_CPUPROFILER_EVENT_SCOPE(TEDS.RunQuery);

	if (ActiveEditorEntityManager)
	{
		FActiveCallScope Scope(*this); 
		return Environment->GetQueryStore().RunQuery(*ActiveEditorEntityManager, *Environment,
			FExtendedQueryStore::Handle(Query), InFlags, Callback);
	}
	else
	{
		return FQueryResult();
	}
}

UE::Editor::DataStorage::FQueryResult UEditorDataStorage::RunQuery(
	UE::Editor::DataStorage::QueryHandle Query,
	UE::Editor::DataStorage::ERunQueryFlags InFlags,
	const UE::Editor::DataStorage::Queries::TConstQueryFunction<void>& Callback) const
{
	using namespace UE::Editor::DataStorage;

	TRACE_CPUPROFILER_EVENT_SCOPE(TEDS.RunQuery);

	if (ActiveEditorEntityManager)
	{
		FActiveCallScope Scope(*this);
		return Environment->GetQueryStore().RunQuery(*ActiveEditorEntityManager, *Environment,
			FExtendedQueryStore::Handle(Query), InFlags, Callback);
	}
	else
	{
		return FQueryResult();
	}
}

void UEditorDataStorage::ActivateQueries(FName ActivationName)
{
	if (ActiveEditorEntityManager)
	{
		Environment->GetQueryStore().ActivateQueries(ActivationName);
	}
}

UE::Editor::DataStorage::RowHandle UEditorDataStorage::LookupMappedRow(
	const FName& Domain, const UE::Editor::DataStorage::FMapKeyView& Key) const
{
	return Environment->GetMappingTable().Lookup(UE::Editor::DataStorage::EGlobalLockScope::Public, Domain, Key);
}

void UEditorDataStorage::MapRow(const FName& Domain, UE::Editor::DataStorage::FMapKey Key, UE::Editor::DataStorage::RowHandle Row)
{
	Environment->GetMappingTable().Map(UE::Editor::DataStorage::EGlobalLockScope::Public, Domain, MoveTemp(Key), Row);
}

void UEditorDataStorage::BatchMapRows(
	const FName& Domain, TArrayView<TPair<UE::Editor::DataStorage::FMapKey, UE::Editor::DataStorage::RowHandle>> MapRowPairs)
{
	Environment->GetMappingTable().BatchMap(UE::Editor::DataStorage::EGlobalLockScope::Public, Domain, MapRowPairs);
}

void UEditorDataStorage::RemapRow(
	const FName& Domain, const UE::Editor::DataStorage::FMapKeyView& OriginalKey, UE::Editor::DataStorage::FMapKey NewKey)
{
	Environment->GetMappingTable().Remap(UE::Editor::DataStorage::EGlobalLockScope::Public, Domain, OriginalKey, MoveTemp(NewKey));
}

void UEditorDataStorage::RemoveRowMapping(
	const FName& Domain, const UE::Editor::DataStorage::FMapKeyView& Key)
{
	Environment->GetMappingTable().Remove(UE::Editor::DataStorage::EGlobalLockScope::Public, Domain, Key);
}

UE::Editor::DataStorage::FTypedElementOnDataStorageUpdate& UEditorDataStorage::OnUpdate()
{
	return OnUpdateDelegate;
}

UE::Editor::DataStorage::FTypedElementOnDataStorageUpdate& UEditorDataStorage::OnUpdateCompleted()
{
	return OnUpdateCompletedDelegate;
}

void UEditorDataStorage::RegisterCooperativeUpdate(const FName& TaskName, ECooperativeTaskPriority Priority, FOnCooperativeUpdate Callback)
{
	checkf(!bRunningCooperativeUpdate, TEXT("Cooperative tasks can't be added to TEDS during the cooperative task update."));

	uint8 OrderValue;
	// This distribution means that if there's one high, one medium and one low task the high task would be called twice as often as the
	// medium task and four times as often the low priority task. These numbers are skewed if there's a different number of task per
	// priority, but no matter how many tasks there are, on average high will be more frequent than medium and medium more frequently
	// called than low.
	// As an example, if there's 2 high, 5 medium and 3 low tasks than a 1000 iterations will be distributed as:
	//		2 High:   total 247 calls, avg. 123.5 calls
	//		5 Medium: total 529 calls, avg. 105.8 calls
	//		3 Low :	  total 224 calls, avg.  74.7 calls
	// So while there are 529 medium tasks executed compared to only 247 high tasks, because there are 5 medium and only 2 high task, the
	// high task occur with higher frequency than medium tasks.
	switch (Priority)
	{
	case ECooperativeTaskPriority::High:
		// Don't go below 1 because that practically means it's always set to 0. If Medium is set to 2 it means they'll effectively have 
		// the same priority because they'll both constantly be ping-pong-ing around 0 and 1.
		OrderValue = 2;
		break;
	case ECooperativeTaskPriority::Medium:
		OrderValue = 4;
		break;
	case ECooperativeTaskPriority::Low:
		[[fallthrough]];
	default:
		OrderValue = 8;
		break;
	}

	// Just add to the back of the queue as the task will eventually bubble up and 
	// land in its correct position.
	CooperativeTasks.Add(FCooperativeTask
		{
			.Callback = MoveTemp(Callback),
			.Name = TaskName,
			.OrderResetValue = OrderValue,
			.Order = OrderValue
		});
}

void UEditorDataStorage::UnregisterCooperativeUpdate(const FName& TaskName)
{
	checkf(!bRunningCooperativeUpdate, TEXT("Cooperative tasks can't be removed from TEDS during the cooperative task update."));

	if (uint32 Index = CooperativeTasks.IndexOfByPredicate([&TaskName](const FCooperativeTask& Task) { return Task.Name == TaskName; });
		Index != INDEX_NONE)
	{
		// Maintain order as the order needed to make sure tasks are ordered in the correct order.
		CooperativeTasks.RemoveAt(Index);
	}
}

void UEditorDataStorage::TickCooperativeTasks()
{
	// The minimum amount of time of time that will be spend each tick on cooperative tasks. A cap is set on the minimum
	// time spend processing tasks each frame to avoid situations where the editor goes over frame budget for prolonged
	// periods, causing the tasks to not be run. This can be detrimental if any of the tasks are needed to speed up
	// the editor like garbage collection tasks.
	const FTimespan MinTimePerTick = FTimespan::FromMilliseconds(CooperativeTasks_MinTimePerFrameMs.GetValueOnGameThread());
	// Minimum amount of time that needs to be left in order for a task to run. This is to prevent there being a few
	// nanoseconds left that are used by a task that takes several milliseconds. Without continuous analysis this
	// value is a guess. Capped at the per tick minimum so every tick has room for at least one task.
	const FTimespan MinTimePerTask = FMath::Clamp(
		FTimespan::FromMilliseconds(CooperativeTasks_MinTimePerTaskMs.GetValueOnGameThread()), FTimespan::Zero(), MinTimePerTick);
	// The expected duration per frame.
	int64 TargetFrameRate = FMath::Clamp(CooperativeTasks_TargetFrameRate.GetValueOnGameThread(), 16, 120);
	const FTimespan TargetFrameDuration = FTimespan::FromMilliseconds(1000.0 / static_cast<double>(TargetFrameRate));
	// The amount of time a task has to go over the allotted time before it's reported.
	const FTimespan OverBudgetReportThreshold = FTimespan::FromMilliseconds(CooperativeTasks_ReportThresholdMs.GetValueOnGameThread());

	if (!CooperativeTasks.IsEmpty())
	{
		TEDS_EVENT_SCOPE("Tick time sliced tasks");

		bRunningCooperativeUpdate = true;

		// Don't count the time from last frame spend in cooperative tasks because that's part of the time that needs
		// to be distributed again.
		FTimespan LastFrameDuration(
			FTimespan::FromSeconds(FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - CooperativeTickStartTime)) + 
			LastFrameCooperativeTickDuration);

		FTimespan RemainingTime;
		if (LastFrameDuration < (TargetFrameDuration - MinTimePerTick))
		{
			// There's time left to do cooperative tasks
			RemainingTime = TargetFrameDuration - LastFrameDuration;
			CooperativeTaskIdleFrameCount = 0;
		}
		else
		{
			// There's no time left to do work;
			if (CooperativeTaskIdleFrameCount < CooperativeTasks_MaxIdleFrames.GetValueOnGameThread())
			{
#if COUNTERSTRACE_ENABLED
				SET_FLOAT_STAT(STAT_TedsCore_CoopTaskTimeMs, 0.0);
				TRACE_COUNTER_SET(COUNTER_TedsCore_CoopTaskTimeMs, 0.0);
#endif
				LastFrameCooperativeTickDuration = 0;
				bRunningCooperativeUpdate = false;
				CooperativeTickStartTime = FPlatformTime::Cycles64();
				CooperativeTaskIdleFrameCount++;
				return;
			}
			else
			{
				RemainingTime = MinTimePerTick;
			}
		}

#if COUNTERSTRACE_ENABLED
		double RemainingTimeMs = RemainingTime.GetTotalMilliseconds();
		SET_FLOAT_STAT(STAT_TedsCore_CoopTaskTimeMs, RemainingTimeMs);
		TRACE_COUNTER_SET(COUNTER_TedsCore_CoopTaskTimeMs, RemainingTimeMs);
#endif
		
		// Update the priorities. This causes all tasks to eventually float to the top so even low priority tasks
		// get to run on occasion.
		for (FCooperativeTask& Task : CooperativeTasks)
		{
			Task.Order = Task.Order > 0 ? Task.Order - 1 : Task.Order;
			Task.bHasRun = false;
		}

		int32 CurrentTaskIndex = 0;
		
		uint64 ProcessingStartTime = FPlatformTime::Cycles64();
		LastFrameCooperativeTickDuration = 0;
		while (CurrentTaskIndex < CooperativeTasks.Num() && LastFrameCooperativeTickDuration <= RemainingTime - MinTimePerTask)
		{
			FCooperativeTask& CurrentTask = CooperativeTasks[CurrentTaskIndex];
			// Make sure that tasks aren't run multiple times per frame and eat up cycles from lower priority tasks
			if (!CurrentTask.bHasRun)
			{
				TRACE_CPUPROFILER_EVENT_SCOPE_TEXT(
					*FString::Printf(TEXT("[TEDS] Tick time sliced tasks: '%s'"), *CurrentTask.Name.ToString()));

				// Measure only the task specifically going over time, not the cost of any bookkeeping.
				uint64 TaskStartTime = FPlatformTime::Cycles64();
				// Only the time earlier tasks left is handed out, so the tasks together stay within the remaining time.
				const FTimespan TaskTimeAllowance = RemainingTime - LastFrameCooperativeTickDuration;

				CurrentTask.Callback(TaskTimeAllowance);
				CurrentTask.Order = CurrentTask.OrderResetValue;
				CurrentTask.bHasRun = true;

				FTimespan TaskDuration(FTimespan::FromSeconds(FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - TaskStartTime)));
				if (TaskDuration > TaskTimeAllowance + OverBudgetReportThreshold)
				{
					// Report this as verbose and not a warning because it's expected that when the frame behaves erratic during loading or
					// under heavy load this can trigger for even well behaving tasks. It's also possible that the OS takes control away from
					// the editor for a while to give other programs a chance to run which can also cause spikes. This becomes useful if there's
					// a pattern of frequent runs going over budget.
					UE_LOGF(LogEditorDataStorage, Verbose, "Time sliced task: '%ls' took %.2fms, but was allotted %.2fms",
						*CurrentTask.Name.ToString(), TaskDuration.GetTotalMilliseconds(), TaskTimeAllowance.GetTotalMilliseconds());
				}

				// Find the new slot to put the processed task in by bubbling it up the queue.
				for (int32 Index = CurrentTaskIndex + 1; Index < CooperativeTasks.Num(); Index++)
				{
					if (CooperativeTasks[Index - 1].Order >= CooperativeTasks[Index].Order)
					{
						Swap(CooperativeTasks[Index - 1], CooperativeTasks[Index]);
					}
					else
					{
						break;
					}
				}
			}
			else
			{
				CurrentTaskIndex++;
			}

			LastFrameCooperativeTickDuration = FTimespan::FromSeconds(FPlatformTime::ToSeconds64(FPlatformTime::Cycles64() - ProcessingStartTime));
		}

		bRunningCooperativeUpdate = false;

		CooperativeTickStartTime = FPlatformTime::Cycles64();
	}
}

bool UEditorDataStorage::IsAvailable() const
{
	return bool(ActiveEditorEntityManager);
}

void* UEditorDataStorage::GetExternalSystemAddress(UClass* Target)
{
	if (Target && Target->IsChildOf<USubsystem>())
	{
		return FMassSubsystemAccess::FetchSubsystemInstance(/*World=*/nullptr, Target);
	}
	return nullptr;
}

bool UEditorDataStorage::SupportsExtension(FName Extension) const
{
	return false;
}

void UEditorDataStorage::ListExtensions(TFunctionRef<void(FName)> Callback) const
{
}

bool UEditorDataStorage::HasSingleActiveCall() const
{
	return ActiveCallsCount == 1;
}

void UEditorDataStorage::PreparePhase(UE::Editor::DataStorage::EQueryTickPhase Phase, float DeltaTime)
{
	using namespace UE::Editor::DataStorage;

	if (ActiveEditorEntityManager)
	{
		{
			// The preamble queries are all run on the game thread. While this is true it's safe to take a global write lock.
			// If there's a performance loss because this lock is held too long, the work in RunPhasePreambleQueries can be split
			// into a step that runs the queries and uses a shared lock and one that executes the command buffer with an exclusive lock.
			FScopedExclusiveLock Lock(EGlobalLockScope::Public);
			Environment->GetQueryStore().RunPhasePreambleQueries(*ActiveEditorEntityManager, *Environment, Phase, DeltaTime);
		}
		// During the processing of queries no mutation can happen to the structure of the database, just fields being updated. As such
		// it's safe to only take a shared lock
		// TODO: This requires Mass to tell TEDS it's about to flush its deferred commands.
		// FGlobalLock::InternalSharedLock();
	}
}

void UEditorDataStorage::FinalizePhase(UE::Editor::DataStorage::EQueryTickPhase Phase, float DeltaTime)
{
	using namespace UE::Editor::DataStorage;

	if (ActiveEditorEntityManager)
	{
		// During the processing of queries no mutation can happen to the structure of the database, just fields being updated. As such
		// it's safe to only take a shared lock
		// TODO: This requires Mass to tell TEDS it's about to flush its deferred commands. Right now this gets called after the
		// deferred commands are run, which require exclusive access.
		//FGlobalLock::InternalSharedUnlock();

		// The preamble queries are all run on the game thread. While this is true it's safe to take a global write lock.
		// If there's a performance loss because this lock is held too long, the work in RunPhasePostambleQueries can be split
		// into a step that runs the queries and uses a shared lock and one that executes the command buffer with an exclusive lock.
		FScopedExclusiveLock Lock(EGlobalLockScope::Public);
		Environment->GetQueryStore().RunPhasePostambleQueries(*ActiveEditorEntityManager, *Environment, Phase, DeltaTime);

		// Process interval rebalancing for hierarchical relations at the end of each frame.
		// This is lightweight when there are no tagged rows (just a query that returns empty).
		if (Phase == EQueryTickPhase::FrameEnd )
		{
			Environment->GetHierarchicalRelationManager().ProcessRebalancing(*this);
		}

		// Flush the work that was deferred during the phase. The tick's own active call is deliberately left
		// counted, as clearing it would let an FActiveCallScope opened by a command flush again on scope exit.
		checkf(HasSingleActiveCall(), TEXT("Phase finalization expected only the tick's own active call."));
		Environment->FlushDeferred();
	}
}

void UEditorDataStorage::Reset()
{
	UE_LOGF(LogEditorDataStorage, Log, "Resetting TEDS Core.");

	if (UMassEntityEditorSubsystem* Mass = UMassEntityEditorSubsystem::Get())
	{
		Mass->GetOnPostTickDelegate().Remove(OnPostMassTickHandle);
		Mass->GetOnPreTickDelegate().Remove(OnPreMassTickHandle);
	}
	OnPostMassTickHandle.Reset();
	OnPreMassTickHandle.Reset();

	UnregisterCooperativeUpdate("TEDS Row Compaction");

	TableMemoryReclaim_Enabled->OnChangedDelegate().Remove(OnTableMemoryReclaimEnabledChangedHandle);
	TableMemoryReclaim_BudgetMiB->OnChangedDelegate().Remove(OnTableMemoryReclaimBudgetChangedHandle);
	OnTableMemoryReclaimEnabledChangedHandle.Reset();
	OnTableMemoryReclaimBudgetChangedHandle.Reset();
	if (ActiveEditorEntityManager)
	{
		ActiveEditorEntityManager->ClearArchetypeMemoryReclaimOverride();
	}

	if (ActiveEditorEntityManager && ActiveEditorPhaseManager)
	{
		Environment->GetQueryStore().Clear(*ActiveEditorEntityManager.Get(), *ActiveEditorPhaseManager.Get());
		Environment->GetTableManager().Clear();
	}
	
	// Cleared before the environment is released. These are observing pointers, so a call arriving after this point
	// faults on a null environment instead of reading one that's been deleted.
	ContextEnvironment = {};

	checkf(Environment.IsUnique(), TEXT("UEditorDataStorage should hold the last reference to the Environment and be the one to delete it."));
	Environment.Reset();

	ActiveEditorPhaseManager.Reset();
	ActiveEditorEntityManager.Reset();

	UE_LOGF(LogEditorDataStorage, Log, "Reset TEDS Core.");
}

void UEditorDataStorage::ApplyTableMemoryReclaimSettings()
{
	// Applying trims the editor manager's archetypes, which only the game thread may mutate
	if (ensureMsgf(IsInGameThread(), TEXT("TEDS.Feature.TableMemoryReclaim settings must be changed on the game thread"))
		&& ActiveEditorEntityManager)
	{
		ActiveEditorEntityManager->SetArchetypeMemoryReclaimOverride(TableMemoryReclaim_Enabled.GetValueOnGameThread()
			, static_cast<int64>(TableMemoryReclaim_BudgetMiB.GetValueOnGameThread()) * 1024 * 1024);
	}
}

TSharedPtr<UE::Editor::DataStorage::FEnvironment> UEditorDataStorage::GetEnvironmentPtr()
{
	return Environment;
}

TSharedPtr<const UE::Editor::DataStorage::FEnvironment> UEditorDataStorage::GetEnvironmentPtr() const
{
	return Environment;
}

UE::Editor::DataStorage::FEnvironment& UEditorDataStorage::GetEnvironment()
{
	checkf(Environment, TEXT("Unable to retrieve the environment before TEDS Core has been initialized."));
	return *Environment;
}

const UE::Editor::DataStorage::FEnvironment& UEditorDataStorage::GetEnvironment() const
{
	checkf(Environment, TEXT("Unable to retrieve the environment before TEDS Core has been initialized."));
	return *Environment;
}

void UEditorDataStorage::DebugPrintQueryCallbacks(FOutputDevice& Output)
{
	Environment->GetQueryStore().DebugPrintQueryCallbacks(Output);
}

void UEditorDataStorage::AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector)
{
	Super::AddReferencedObjects(InThis, Collector);

	UEditorDataStorage* Database = static_cast<UEditorDataStorage*>(InThis);

	for (auto& FactoryPair : Database->Factories)
	{
		Collector.AddReferencedObject(FactoryPair.Instance);
		Collector.AddReferencedObject(FactoryPair.Type);
	}
}
