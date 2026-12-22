// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InstancedActorsInjectedTestFixture.h"
#include "InstancedActorsRepresentationSubsystem.h"
#include "InstancedActorsSettingsTypes.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Containers/BitArray.h"
#include "Engine/StaticMesh.h"
#include "MassActorSubsystem.h"
#include "MassCommonFragments.h"
#include "MassEntityTemplateRegistry.h"
#include "MassRepresentationTypes.h"
#include "MassSpawnerSubsystem.h"
#include "Mass/EntityManager.h"
#include "Mass/ExecutionContext.h"
#include "Mass/ObserverManager.h"
#include "Mass/ObserverNotificationTypes.h"
#include "Subsystems/SubsystemCollection.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace UE::InstancedActorsTestSuite::Private
{
IMPLEMENT_COMPLEX_AUTOMATION_TEST(FInstancedActorsInjectedOwnedSpawningTest, "System.InstancedActors.Injected.OwnedSpawning", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FInstancedActorsInjectedOwnedSpawningTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	for (const TCHAR* Name : { TEXT("RepeatedBatches"), TEXT("SparseMultiChunk"), TEXT("AllDestroyedBatch"),
		TEXT("ObserverRemoval"), TEXT("RemovedPrefixRestart"), TEXT("RemovedSlot"), TEXT("ScalingIgnored"),
		TEXT("ComponentRouting"), TEXT("CookedScaledHolesMultiChunk"), TEXT("CookedAllInvalid") })
	{
		OutBeautifiedNames.Add(Name);
		OutTestCommands.Add(Name);
	}
}

bool FInstancedActorsInjectedOwnedSpawningTest::RunTest(const FString& Parameters)
{
	FTestConsoleVariable DeferSpawning(TEXT("IA.DeferSpawnEntities"));
	DeferSpawning.Set(TEXT("1"));
	FTestConsoleVariable ReleaseTemplates(TEXT("IA.EnableReleasingEntityTemplatesAndExemplarActors"));
	ReleaseTemplates.Set(TEXT("1"));
	const bool bDeferredRemoval = Parameters == TEXT("ObserverRemoval");
	FTestConsoleVariable DeferRemoval(TEXT("IA.DeferRuntimeRemoveInstancesEntityDestruction"));
	DeferRemoval.Set(bDeferredRemoval ? TEXT("1") : TEXT("0"));

	FInjectedTestWorld TestWorld(*this);
	if (!TestWorld.Create()) { return false; }
	UWorld* World = TestWorld.GetWorld();
	auto* Manager = World->SpawnActor<AInstancedActorsInjectedTestManager>();
	if (!TestNotNull(TEXT("The existing manager is available"), Manager)) { return false; }
	const FTransform ManagerTransform(FRotator(10, 45, 20), FVector(1000, -2000, 3000), FVector(2));
	Manager->SetActorTransform(ManagerTransform);

	if (Parameters.StartsWith(TEXT("Cooked")))
	{
		const bool bScaled = Parameters == TEXT("CookedScaledHolesMultiChunk");
		const int32 NumSlots = bScaled ? 4096 : 8;
		auto& CookedData = *CastChecked<UInstancedActorsInjectedTestData>(&Manager->GetOrCreateActorInstanceData(AActor::StaticClass(), FInstancedActorsTagSet(), false));
		CookedData.bAddGuidFragment = true;
		TArray<FTransform> CookedInput;
		TArray<FInstancedActorsInstanceHandle> Handles;
		for (int32 Index = 0; Index < NumSlots; ++Index)
		{
			CookedInput.Add(FTransform(FRotator(0, Index % 180, 0), FVector(Index * 10, 20, 30), FVector(1.5)));
			Handles.Add(CookedData.AddInstance(CookedInput.Last(), false));
		}
		TArray<int32> ExpectedIndices;
		for (int32 Index = 0; Index < NumSlots; ++Index)
		{
			const bool bRemoved = !bScaled || Index % 4 == 0 || Index % 4 == 3;
			if (bRemoved) { TestTrue(TEXT("Cooked removal leaves an empty source slot"), CookedData.RemoveInstance(Handles[Index])); }
			else { ExpectedIndices.Add(Index); }
		}
		if (bScaled) { ExpectedIndices.SetNum(ExpectedIndices.Num() / 2); }
		CookedData.SetupLoadedInstances();
		Manager->SetupLoadedInstances();
		if (!TestWorld.BeginPlay()) { return false; }
		UInstancedActorsSubsystem* Subsystem = UInstancedActorsSubsystem::Get(World);
		if (!TestNotNull(TEXT("The subsystem is available"), Subsystem)) { return false; }
		FSharedStruct SharedSettings = Subsystem->GetOrCompileSettingsForActorClass(AActor::StaticClass());
		FInstancedActorsSettings& Settings = SharedSettings.Get<FInstancedActorsSettings>();
		Settings.bOverride_ScaleEntityCount = true;
		Settings.ScaleEntityCount = bScaled ? 0.5f : 1.0f;
		Manager->RequestRegistration();
		FMassEntityManager& EntityManager = Manager->GetMassEntityManagerChecked();
		Subsystem->Tick(0.0f);
		if (!TestTrue(TEXT("Cooked startup completes"), Manager->HasSpawnedEntities())) { return false; }
		TestEqual(TEXT("Cooked density determines the spawn count"), int32(CookedData.NumValidInstances), ExpectedIndices.Num());
		if (ExpectedIndices.IsEmpty()) { TestTrue(TEXT("An empty population bypasses entity creation"), CookedData.Entities.IsEmpty()); }
		else if (TestEqual(TEXT("Cooked spawning retains the full slot range"), CookedData.Entities.Num(), NumSlots))
		{
			for (int32 Index = 0; Index < NumSlots; ++Index)
			{
				const bool bExpected = ExpectedIndices.Contains(Index);
				if (TestEqual(TEXT("Removed and density excluded slots remain empty"), EntityManager.IsEntityValid(CookedData.Entities[Index]), bExpected) && bExpected)
				{
					const FInstancedActorsFragment& Fragment = EntityManager.GetFragmentDataChecked<FInstancedActorsFragment>(CookedData.Entities[Index]);
					TestEqual(TEXT("Cooked filtering preserves absolute slot indices"), Fragment.InstanceIndex.GetIndex(), Index);
					TestTrue(TEXT("Cooked filtering uses the matching source transform"), EntityManager.GetFragmentDataChecked<FTransformFragment>(CookedData.Entities[Index]).GetTransform().Equals(CookedInput[Index] * ManagerTransform));
				}
			}
		}
		TestTrue(TEXT("Cooked spawning releases the working transforms"), CookedData.InstanceTransforms.IsEmpty());
		return !HasAnyErrors();
	}

	auto* Cooked = CastChecked<UInstancedActorsInjectedTestData>(&Manager->GetOrCreateActorInstanceData(AActor::StaticClass(), FInstancedActorsTagSet(), false));
	Cooked->AddInstance(FTransform(FVector(100, 200, 300)), false);
	Cooked->SetupLoadedInstances();
	Manager->SetupLoadedInstances();
	if (!TestWorld.BeginPlay()) { return false; }
	Manager->RequestRegistration();
	UInstancedActorsSubsystem* Subsystem = Manager->GetInstancedActorSubsystem();
	if (!TestNotNull(TEXT("The manager is registered"), Subsystem)) { return false; }
	Subsystem->Tick(0.0f);
	if (!TestTrue(TEXT("The manager has started before requesting the injected source"), Manager->HasSpawnedEntities())) { return false; }

	const TArray<FMassEntityHandle> CookedEntities = Cooked->Entities;
	if (Parameters == TEXT("ComponentRouting")) { Manager->SetCookedAllocationCursor(100); }
	const uint16 CookedCursor = Manager->GetCookedAllocationCursor();
	const TSubclassOf<AActor> SourceClass = AInstancedActorsInjectedTestSourceActor::StaticClass();
	const int32 RecordCount = Parameters == TEXT("SparseMultiChunk") ? 4099 : 5;
	TArray<FTransform> Input;
	for (int32 Index = 0; Index < RecordCount; ++Index) { Input.Add(FTransform(FVector(Index * 10, 20, 30))); }
	FInstancedActorsInstanceIndex FirstRecord;
	auto* Data = Cast<UInstancedActorsInjectedTestData>(Manager->SeedInjectedTransforms(SourceClass, FInstancedActorsTagSet(), Input, FirstRecord));
	if (!TestNotNull(TEXT("The source is created lazily after startup"), Data)) { return false; }
	Data->bAddGuidFragment = true;
	if (!TestTrue(TEXT("The injected source initializes"), Manager->TryInitializeInjectedInstanceData(*Data))) { return false; }
	FMassEntityManager& EntityManager = Manager->GetMassEntityManagerChecked();

	if (Parameters == TEXT("ScalingIgnored"))
	{
		FSharedStruct Settings = Subsystem->GetOrCompileSettingsForActorClass(SourceClass);
		Settings.Get<FInstancedActorsSettings>().bOverride_ScaleEntityCount = true;
		Settings.Get<FInstancedActorsSettings>().ScaleEntityCount = 0.0f;
	}

	TStrongObjectPtr<UInstancedActorsInjectedTestObserver> Observer(NewObject<UInstancedActorsInjectedTestObserver>(World));
	ON_SCOPE_EXIT { Observer->Observe = nullptr; };
	int32 ObservedCount = 0;
	int32 ObservedChunks = 0;
	int32 ExpectedSlots = 0;
	int32 ExpectedValid = 0;
	TBitArray<> DestroyedSlots(false, RecordCount);
	TArray<FMassEntityHandle> ObservedEntities;
	auto CheckEntity = [&](FMassEntityHandle Entity, int32 Index)
	{
		const FInstancedActorsFragment& Fragment = EntityManager.GetFragmentDataChecked<FInstancedActorsFragment>(Entity);
		TestTrue(TEXT("The entity refers to this injected source"), Fragment.InstanceData == Data);
		TestEqual(TEXT("The entity keeps its absolute record index"), Fragment.InstanceIndex.GetIndex(), Index);
		TestTrue(TEXT("The entity is stored in its matching slot"), Data->Entities[Index] == Entity);
		TestTrue(TEXT("The entity uses the manager transformed source record"), EntityManager.GetFragmentDataChecked<FTransformFragment>(Entity).GetTransform().Equals(Input[Index] * ManagerTransform));
		const int32 Slot = Manager->GetAllInstanceData().Find(Data);
		const FActorInstanceHandle Expected = FActorInstanceHandle::MakeDehydratedActorHandle(*Manager, FInstancedActorsInstanceIndex::BuildCompositeIndex(Slot, Index));
		TestTrue(TEXT("The actor handle addresses the published source slot"), EntityManager.GetFragmentDataChecked<FMassActorInstanceFragment>(Entity).Handle == Expected);
		TestEqual(TEXT("The optional GUID fragment uses the record index"), EntityManager.GetFragmentDataChecked<FMassGuidFragment>(Entity).Guid.D, uint32(Index));
	};
	Observer->Observe = [&](FMassExecutionContext& Context)
	{
		++ObservedChunks;
		TestEqual(TEXT("Observers see the committed slot count"), int32(Data->NumInstances), ExpectedSlots);
		TestEqual(TEXT("Observers see the batch population count"), int32(Data->NumValidInstances), ExpectedValid);
		for (FMassExecutionContext::FEntityIterator It = Context.CreateEntityIterator(); It; ++It)
		{
			const int32 Index = Context.GetFragmentView<FInstancedActorsFragment>()[It].InstanceIndex.GetIndex();
			if (TestTrue(TEXT("Observers only see live records in the consumed range"), Index >= 0 && Index < ExpectedSlots && (Index >= DestroyedSlots.Num() || !DestroyedSlots[Index])))
			{
				CheckEntity(Context.GetEntity(It), Index);
			}
			ObservedEntities.Add(Context.GetEntity(It));
			++ObservedCount;
		}
		if (Parameters == TEXT("ObserverRemoval") && ExpectedSlots == 2)
		{
			const FInstancedActorsInstanceIndex Removed(0);
			Data->RuntimeRemoveInstances(MakeArrayView(&Removed, 1));
		}
	};
	EntityManager.GetObserverManager().AddObserverInstance(FInstancedActorsFragment::StaticStruct(), EMassObservedOperationFlags::Add, Observer.Get());
	auto Spawn = [&](int32 Count, int32 NumDestroyed = 0)
	{
		ExpectedSlots = Data->NumInstances + Count;
		ExpectedValid = Data->NumValidInstances + Count - NumDestroyed;
		const int32 Before = ObservedCount;
		TestTrue(TEXT("Production code owns batch allocation and spawning"), Manager->TrySpawnPendingInjectedInstances(*Data, Count));
		TestEqual(TEXT("Creation observers finish before return"), ObservedCount - Before, Count - NumDestroyed);
	};
	Spawn(2);
	if (Parameters == TEXT("ObserverRemoval"))
	{
		TestFalse(TEXT("Observer removal invalidated slot zero"), Data->GetEntity(FInstancedActorsInstanceIndex(0)).IsValid());
		TestTrue(TEXT("Slot one survived observer removal"), EntityManager.IsEntityValid(Data->GetEntity(FInstancedActorsInstanceIndex(1))));
		Observer->Observe = nullptr;
		RunRemovalProcessor(*Manager);
		TestFalse(TEXT("Removal processor destroyed the entity removed by the observer"), EntityManager.IsEntityValid(ObservedEntities[0]));
		return !HasAnyErrors();
	}
	if (Parameters == TEXT("SparseMultiChunk") || Parameters == TEXT("AllDestroyedBatch"))
	{
		const TArray<FMassEntityHandle> Prefix = Data->Entities;
		for (int32 Index = 2; Index < RecordCount; ++Index)
		{
			if (Parameters == TEXT("AllDestroyedBatch") || Index % 2 == 0 || Index == RecordCount - 1)
			{
				DestroyedSlots[Index] = true;
				Data->DestroyInstance(FInstancedActorsInstanceIndex(Index));
			}
		}
		const int32 ChunksBefore = ObservedChunks;
		Spawn(RecordCount - 2, DestroyedSlots.CountSetBits());
		if (Parameters == TEXT("SparseMultiChunk")) { TestGreaterThan(TEXT("The sparse suffix spans multiple Mass chunks"), ObservedChunks - ChunksBefore, 1); }
		else { TestEqual(TEXT("An entirely destroyed batch bypasses the initializer"), ObservedChunks, ChunksBefore); }
		if (!TestEqual(TEXT("Destroyed trailing records still have slots"), Data->Entities.Num(), RecordCount)) { return false; }
		TestEqual(TEXT("All records are consumed even when destroyed"), int32(Data->NumInstances), RecordCount);
		TestEqual(TEXT("Only surviving records contribute to the population"), int32(Data->NumValidInstances), RecordCount - DestroyedSlots.CountSetBits());
		for (int32 Index = 0; Index < RecordCount; ++Index)
		{
			if (Index < Prefix.Num()) { TestTrue(TEXT("Sparse appends preserve the existing prefix"), Data->Entities[Index] == Prefix[Index]); }
			if (DestroyedSlots[Index]) { TestFalse(TEXT("Destroyed slots remain empty"), Data->Entities[Index].IsValid()); }
			else if (TestTrue(TEXT("Every surviving slot has a live entity"), EntityManager.IsEntityValid(Data->Entities[Index]))) { CheckEntity(Data->Entities[Index], Index); }
		}
		TestFalse(TEXT("Consumed sparse records cannot spawn again"), Manager->TrySpawnPendingInjectedInstances(*Data, 1));
		return !HasAnyErrors();
	}
	if (Parameters == TEXT("RemovedPrefixRestart"))
	{
		Observer->Observe = nullptr;
		const TArray<FMassEntityHandle> OldEntities = Data->Entities;
		const TArray<FInstancedActorsInstanceIndex> Removed = { FInstancedActorsInstanceIndex(0), FInstancedActorsInstanceIndex(1) };
		Data->RuntimeRemoveInstances(Removed);
		const int32 BatchHooksBeforeRestart = Data->BatchHookCount;
		Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld);
		for (FMassEntityHandle Entity : OldEntities) { TestFalse(TEXT("EndPlay owns injected entity destruction"), EntityManager.IsEntityValid(Entity)); }
		TestEqual(TEXT("Despawn restores only the materialized prefix"), Data->InstanceTransforms.Num(), 2);
		TestEqual(TEXT("Pending records survive teardown"), Data->GetInjectedLocalTransforms().Num(), RecordCount);
		RestartManager(*Manager);
		Subsystem->Tick(0.0f);
		if (!TestTrue(TEXT("The same manager restarts"), Manager->HasSpawnedEntities())) { return false; }
		TestEqual(TEXT("Restart drains every retained record"), int32(Data->NumInstances), RecordCount);
		TestEqual(TEXT("Server level removal retains the injected population"), int32(Data->NumValidInstances), RecordCount - 2);
		TestEqual(TEXT("Restart skips OnSpawnEntities when the entire restored prefix was removed"), Data->SpawnCount, 0);
		TestEqual(TEXT("Restart drains pending suffix through the batch hook"), Data->BatchHookCount, BatchHooksBeforeRestart + 1);
		TestEqual(TEXT("Removed records retain their slots"), Data->Entities.Num(), RecordCount);
		for (int32 Index = 0; Index < Data->Entities.Num(); ++Index)
		{
			if (Index < 2) { TestFalse(TEXT("Removed slots stay empty after restart"), Data->Entities[Index].IsValid()); }
			else { TestTrue(TEXT("Retained records respawn with new entities"), EntityManager.IsEntityValid(Data->Entities[Index]) && !OldEntities.Contains(Data->Entities[Index])); }
		}
		Input.Add(FTransform(FVector(-50, 100, 200)));
		TestTrue(TEXT("New append after restart reuses the same source"), Manager->SeedInjectedTransforms(SourceClass, FInstancedActorsTagSet(), MakeArrayView(Input).Right(1), FirstRecord) == Data);
		TestEqual(TEXT("New index follows the retained population"), FirstRecord.GetIndex(), RecordCount);
		Subsystem->Tick(0.0f);
		TestEqual(TEXT("Later append notifies the batch hook"), Data->BatchHookCount, BatchHooksBeforeRestart + 2);
		TestEqual(TEXT("Later append does not replay OnSpawnEntities"), Data->SpawnCount, 0);
	}
	else
	{
		if (Parameters == TEXT("RemovedSlot"))
		{
			const FInstancedActorsInstanceIndex Removed(0);
			const FMassEntityHandle RemovedEntity = Data->Entities[0];
			Data->RuntimeRemoveInstances(MakeArrayView(&Removed, 1));
			TestFalse(TEXT("The existing removal path destroys the injected entity"), EntityManager.IsEntityValid(RemovedEntity));
		}
		const TArray<FMassEntityHandle> FirstEntities = Data->Entities;
		Spawn(RecordCount - 2);
		for (int32 Index = 0; Index < FirstEntities.Num(); ++Index) { TestTrue(TEXT("Later batches preserve earlier entity handles"), Data->Entities[Index] == FirstEntities[Index]); }
		if (Parameters == TEXT("RemovedSlot")) { TestFalse(TEXT("The next batch does not reuse a removed slot"), Data->Entities[0].IsValid()); }
		TestFalse(TEXT("Fully materialized records are not replayed"), Manager->TrySpawnPendingInjectedInstances(*Data, 1));
		TestEqual(TEXT("All materialized records have slots"), Data->NumInstances, uint16(RecordCount));
		TestEqual(TEXT("Only surviving materialized instances are counted"), Data->NumValidInstances, uint16(RecordCount - (Parameters == TEXT("RemovedSlot") ? 1 : 0)));
		TestTrue(TEXT("Injected spawning preserves cooked entity mappings"), Cooked->Entities == CookedEntities);
		TestEqual(TEXT("The internal batch primitive does not call the whole population hook"), Data->SpawnCount, 0);
		if (Parameters == TEXT("RepeatedBatches"))
		{
			Input.Add(FTransform(FVector(-100, 200, 300)));
			TestTrue(TEXT("A later append reuses the same source"), Manager->SeedInjectedTransforms(SourceClass, FInstancedActorsTagSet(), MakeArrayView(Input).Right(1), FirstRecord) == Data);
			Spawn(1);
		}
	}
	Observer->Observe = nullptr;
	if (Parameters == TEXT("ComponentRouting"))
	{
		FTestConsoleVariable Hydration(TEXT("IA.InstantHydrationViaPhysicsQueriesEnabled"));
		Hydration.Set(TEXT("1"));
		auto* Representation = World->GetSubsystem<UInstancedActorsRepresentationSubsystem>();
		UStaticMesh* Mesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
		if (!TestNotNull(TEXT("The representation subsystem exists"), Representation) || !TestNotNull(TEXT("The fixture mesh exists"), Mesh)) { return false; }
		const int32 DataSlot = Manager->GetAllInstanceData().Find(Data);
		TestEqual(TEXT("The injected source is published after cooked data"), DataSlot, 1);
		TestEqual(TEXT("The injected persistent ID differs from its slot"), Data->GetInstanceDataID(), uint16(100));
		TStrongObjectPtr<UInstancedStaticMeshComponent> Component(NewObject<UInstancedStaticMeshComponent>(Manager));
		Component->SetStaticMesh(Mesh);
		FStaticMeshInstanceVisualizationDesc Desc;
		Desc.Meshes.AddDefaulted_GetRef().Mesh = Mesh;
		const FStaticMeshInstanceVisualizationDescHandle VisualHandle = Representation->AddVisualDescWithISMComponent(Desc, *Component);
		const int32 NumVisualizations = Data->GetVisualizationCount();
		ON_SCOPE_EXIT
		{
			if (Manager->GetTestComponentSlot(*Component) != INDEX_NONE) { Manager->UnregisterInstanceDatasComponent(*Component); }
			Data->ClearTestCollisionMapping(NumVisualizations);
			if (VisualHandle.IsValid()) { Representation->RemoveVisualDesc(VisualHandle); }
			Component->DestroyComponent();
		};
		const FMassISMCSharedData* SharedData = Representation->GetISMCSharedDataForInstancedStaticMesh(Component.Get());
		if (!TestNotNull(TEXT("The component has representation shared data"), SharedData)) { return false; }
		Data->SetTestCollisionMapping(*Component, SharedData->GetComponentInstanceIdTouchCounter(), 3);
		const TArray<TObjectPtr<UInstancedStaticMeshComponent>> Components = { Component.Get() };
		Manager->RegisterInstanceDatasComponents(*Data, Components);
		const int32 RegisteredSlot = Manager->GetTestComponentSlot(*Component);
		TestEqual(TEXT("Published injected components store the manager slot"), RegisteredSlot, DataSlot);
		TestTrue(TEXT("Persistent source lookup is unchanged"), Manager->FindInstanceDataByID(100) == Data);
		if (RegisteredSlot == DataSlot)
		{
			const int32 CompositeIndex = Manager->ConvertCollisionIndexToInstanceIndex(1, Component.Get());
			TestEqual(TEXT("Component routing packs the published slot and instance"), CompositeIndex, FInstancedActorsInstanceIndex::BuildCompositeIndex(DataSlot, 3));
			const FActorInstanceHandle Expected = FActorInstanceHandle::MakeDehydratedActorHandle(*Manager, CompositeIndex);
			TestTrue(TEXT("Component routing agrees with the spawned actor handle"), EntityManager.GetFragmentDataChecked<FMassActorInstanceFragment>(Data->Entities[3]).Handle == Expected);
			TestEqual(TEXT("An empty collision mapping remains invalid"), Manager->ConvertCollisionIndexToInstanceIndex(0, Component.Get()), INDEX_NONE);
		}
		Manager->UnregisterInstanceDatasComponent(*Component);
		TestEqual(TEXT("Unregistration removes injected component routing"), Manager->ConvertCollisionIndexToInstanceIndex(1, Component.Get()), INDEX_NONE);
	}
	TestEqual(TEXT("The cooked allocation cursor is unchanged"), Manager->GetCookedAllocationCursor(), CookedCursor);
	TestTrue(TEXT("The materialization buffer is empty while spawned"), Data->InstanceTransforms.IsEmpty());
	const TArray<FMassEntityHandle> FinalEntities = Data->Entities;
	const int32 FinalSlots = Data->NumInstances;
	Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld);
	TestTrue(TEXT("Normal EndPlay clears all injected entity mappings"), Data->Entities.IsEmpty());
	TestEqual(TEXT("Normal EndPlay restores the allocated slot range"), Data->InstanceTransforms.Num(), FinalSlots);
	for (FMassEntityHandle Entity : FinalEntities) { if (Entity.IsValid()) { TestFalse(TEXT("EndPlay destroys injected entities"), EntityManager.IsEntityValid(Entity)); } }
	return !HasAnyErrors();
}

IMPLEMENT_COMPLEX_AUTOMATION_TEST(FInstancedActorsInjectedRequestTest, "System.InstancedActors.Injected.Requests", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FInstancedActorsInjectedRequestTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	for (const TCHAR* Name : { TEXT("ObserverLock"), TEXT("ProcessingScope"),
		TEXT("Reentry"), TEXT("EndPlayPending"), TEXT("InitializeEndPlay"), TEXT("ObserverEndPlay"),
		TEXT("Migration"), TEXT("Reactivation"), TEXT("TemplateReadiness") })
	{
		OutBeautifiedNames.Add(Name);
		OutTestCommands.Add(Name);
	}
}

bool FInstancedActorsInjectedRequestTest::RunTest(const FString& Parameters)
{
	FTestConsoleVariable DeferSpawning(TEXT("IA.DeferSpawnEntities"));
	DeferSpawning.Set(TEXT("1"));
	FTestConsoleVariable ReleaseTemplates(TEXT("IA.EnableReleasingEntityTemplatesAndExemplarActors"));
	ReleaseTemplates.Set(TEXT("1"));

	FInjectedTestWorld TestWorld(*this);
	if (!TestWorld.Create()) { return false; }
	UWorld* World = TestWorld.GetWorld();
	auto* Manager = World->SpawnActor<AInstancedActorsInjectedTestManager>();
	if (!TestNotNull(TEXT("The existing manager is available"), Manager)) { return false; }
	auto* Cooked = CastChecked<UInstancedActorsInjectedTestData>(&Manager->GetOrCreateActorInstanceData(AActor::StaticClass(), FInstancedActorsTagSet(), false));
	Cooked->AddInstance(FTransform(FVector(100, 200, 300)), false);
	Cooked->SetupLoadedInstances();
	Manager->SetupLoadedInstances();
	if (!TestWorld.BeginPlay()) { return false; }
	UInstancedActorsSubsystem* Subsystem = UInstancedActorsSubsystem::Get(World);
	if (!TestNotNull(TEXT("The subsystem is available"), Subsystem)) { return false; }
	Manager->RequestRegistration();
	Subsystem->Tick(0.0f);
	if (!TestTrue(TEXT("The manager starts before the source is requested"), Manager->HasSpawnedEntities())) { return false; }

	const TSubclassOf<AActor> SourceClass = AInstancedActorsInjectedTestSourceActor::StaticClass();
	const TArray<FTransform> Input = { FTransform(FVector(-10000, 20, 30)), FTransform(FVector(20000, 40, 50)) };
	FInstancedActorsInstanceIndex FirstRecord;
	auto* Data = Cast<UInstancedActorsInjectedTestData>(Manager->SeedInjectedTransforms(SourceClass, FInstancedActorsTagSet(), Input, FirstRecord));
	if (!TestNotNull(TEXT("The source is created lazily"), Data)) { return false; }
	ON_SCOPE_EXIT { Data->InitializeCallback = nullptr; };

	TestTrue(TEXT("The request is recorded"), Manager->RequestSpawnPendingInjectedInstances(*Data));
	TestTrue(TEXT("Repeated requests coalesce"), Manager->RequestSpawnPendingInjectedInstances(*Data));
	TestTrue(TEXT("The owning subsystem can schedule pending work"), Subsystem->RequestDeferredInjectedInstanceWork(*Manager));
	FMassEntityManager& EntityManager = Manager->GetMassEntityManagerChecked();

	UInstancedActorsInjectedTestData* BlockedData = nullptr;
	const bool bObserverLock = Parameters == TEXT("ObserverLock");
	if (bObserverLock || Parameters == TEXT("ProcessingScope"))
	{
		BlockedData = Cast<UInstancedActorsInjectedTestData>(Manager->SeedInjectedTransforms(AInstancedActorsInjectedTestReplacementActor::StaticClass(), FInstancedActorsTagSet(), Input, FirstRecord));
		if (!TestNotNull(TEXT("The second pending source exists"), BlockedData)) { return false; }
		if (!TestTrue(TEXT("The second source initializes before the blocked pass"), Manager->TryInitializeInjectedInstanceData(*BlockedData))) { return false; }
		TestTrue(TEXT("The initialized source also retains a spawn request"), Manager->RequestSpawnPendingInjectedInstances(*BlockedData));
	}
	auto VerifyBlockedPass = [&]
	{
		for (int32 Index = 0; Index < 3; ++Index)
		{
			Subsystem->Tick(0.0f);
			Manager->ExecutePendingInjectedInstanceWork(*Subsystem);
			for (UInstancedActorsInjectedTestData* PendingData : { Data, BlockedData })
			{
				TestFalse(TEXT("Direct initialization cannot bypass the blocked pass"), Manager->TryInitializeInjectedInstanceData(*PendingData));
				TestFalse(TEXT("Direct spawning cannot bypass the blocked pass"), Manager->TrySpawnPendingInjectedInstances(*PendingData, 2));
				TestEqual(TEXT("Blocked passes consume no records"), PendingData->NumInstances, uint16(0));
			}
		}
		TestEqual(TEXT("Blocked passes defer new initialization"), Data->InitializeCount, 0);
		TestEqual(TEXT("Blocked passes preserve existing initialization"), BlockedData->InitializeCount, 1);
		TestTrue(TEXT("Blocked requests remain pending"), Manager->HasPendingInjectedInstanceWork());
	};
	if (bObserverLock)
	{
		TSharedPtr<FMassObserverManager::FObserverLock> Lock = EntityManager.GetOrMakeObserversLock();
		TestTrue(TEXT("Removal delivery allows synchronous mutation while creation observers still wait"), EntityManager.CanMutateSynchronously());
		VerifyBlockedPass();
	}
	if (Parameters == TEXT("ProcessingScope"))
	{
		auto Scope = EntityManager.NewProcessingScope();
		VerifyBlockedPass();
	}
	if (Parameters == TEXT("TemplateReadiness"))
	{
		const FMassEntityTemplateID MissingID = FMassEntityTemplateIDFactory::Make(FGuid::NewGuid());
		TSharedRef<FMassEntityTemplateID> RegisteredID = MakeShared<FMassEntityTemplateID>();
		Data->InitializeCallback = [Data, MissingID, RegisteredID]
		{
			*RegisteredID = Data->EntityTemplateID;
			Data->EntityTemplateID = MissingID;
		};
		const bool bInitialized = Manager->TryInitializeInjectedInstanceData(*Data);
		Data->InitializeCallback = nullptr;
		Data->EntityTemplateID = *RegisteredID;
		TestFalse(TEXT("Initialization checks template readiness after callbacks"), bInitialized);
		for (const FMassEntityTemplateID TemplateID : { FMassEntityTemplateID(), MissingID })
		{
			TGuardValue<FMassEntityTemplateID> TemplateGuard(Data->EntityTemplateID, TemplateID);
			TestFalse(TEXT("An unavailable template cannot report initialized"), Manager->TryInitializeInjectedInstanceData(*Data));
			TestFalse(TEXT("An unavailable template cannot spawn"), Manager->TrySpawnPendingInjectedInstances(*Data, 1));
			Subsystem->Tick(0.0f);
			TestTrue(TEXT("Unavailable templates retain requested work"), Manager->HasPendingInjectedInstanceWork());
			TestEqual(TEXT("Unavailable templates consume no records"), Data->NumInstances, uint16(0));
		}
	}

	UInstancedActorsInjectedTestData* OtherData = nullptr;
	if (Parameters == TEXT("Reentry"))
	{
		OtherData = CastChecked<UInstancedActorsInjectedTestData>(Manager->SeedInjectedTransforms(AInstancedActorsInjectedTestReplacementActor::StaticClass(), FInstancedActorsTagSet(), Input, FirstRecord));
		Data->InitializeCallback = [&]
		{
			TestTrue(TEXT("Callbacks can retain another source request"), Manager->RequestSpawnPendingInjectedInstances(*OtherData));
			TestTrue(TEXT("Callbacks can repeat this request"), Manager->RequestSpawnPendingInjectedInstances(*Data));
			Manager->ExecutePendingInjectedInstanceWork(*Subsystem);
			Subsystem->Tick(0.0f);
			TestEqual(TEXT("Direct draining and nested ticks do not reenter initialization"), Data->InitializeCount, 1);
			TestEqual(TEXT("Other sources wait until this initialization returns"), OtherData->InitializeCount, 0);
		};
	}

	TGuardValue<TWeakObjectPtr<UWorld>> CreationWorldGuard(UInstancedActorsInjectedTestSubsystem::CreationWorld, TWeakObjectPtr<UWorld>(World));
	const bool bExternalSubsystem = Parameters == TEXT("Migration") || Parameters == TEXT("Reactivation");
	ON_SCOPE_EXIT { if (bExternalSubsystem) { FSubsystemCollectionBase::DeactivateExternalSubsystem(UInstancedActorsInjectedTestSubsystem::StaticClass()); } };
	if (bExternalSubsystem)
	{
		FSubsystemCollectionBase::ActivateExternalSubsystem(UInstancedActorsInjectedTestSubsystem::StaticClass());
		auto* Target = World->GetSubsystem<UInstancedActorsInjectedTestSubsystem>();
		if (!TestNotNull(TEXT("Migration target exists"), Target)) { return false; }
		TestTrue(TEXT("Late discovery migrates the manager"), Manager->GetInstancedActorSubsystem() == Target);
		TestFalse(TEXT("A previous subsystem cannot schedule the manager"), Subsystem->RequestDeferredInjectedInstanceWork(*Manager));
		Manager->ExecutePendingInjectedInstanceWork(*Subsystem);
		TestTrue(TEXT("Wrong subsystem draining retains pending work"), Manager->HasPendingInjectedInstanceWork());
		Subsystem->Tick(0.0f);
		TestEqual(TEXT("The old subsystem cannot consume injection requests"), Data->NumInstances, uint16(0));
		if (Parameters == TEXT("Reactivation"))
		{
			FSubsystemCollectionBase::DeactivateExternalSubsystem(UInstancedActorsInjectedTestSubsystem::StaticClass());
			TestTrue(TEXT("Deactivation retains manager owned requests"), Manager->HasPendingInjectedInstanceWork());
			TestFalse(TEXT("Deactivation removes registration"), Manager->GetManagerHandle().IsValid());
			FSubsystemCollectionBase::ActivateExternalSubsystem(UInstancedActorsInjectedTestSubsystem::StaticClass());
			Target = World->GetSubsystem<UInstancedActorsInjectedTestSubsystem>();
			if (!TestNotNull(TEXT("The subsystem reactivates"), Target)) { return false; }
		}
		Subsystem = Target;
	}
	if (Parameters == TEXT("EndPlayPending"))
	{
		Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld);
		Subsystem->Tick(0.0f);
		TestTrue(TEXT("EndPlay retains the outstanding request"), Manager->HasPendingInjectedInstanceWork());
		TestFalse(TEXT("Stopped managers reject new requests"), Manager->RequestSpawnPendingInjectedInstances(*Data));
		TestFalse(TEXT("Stopped managers cannot be scheduled"), Subsystem->RequestDeferredInjectedInstanceWork(*Manager));
		RestartManager(*Manager);
	}
	if (Parameters == TEXT("InitializeEndPlay")) { Data->InitializeCallback = [&] { Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld); }; }

	TStrongObjectPtr<UInstancedActorsInjectedTestObserver> Observer(NewObject<UInstancedActorsInjectedTestObserver>(World));
	ON_SCOPE_EXIT { Observer->Observe = nullptr; };
	int32 ObservedCount = 0;
	Observer->Observe = [&](FMassExecutionContext& Context)
	{
		for (FMassExecutionContext::FEntityIterator It = Context.CreateEntityIterator(); It; ++It)
		{
			const FInstancedActorsFragment& Fragment = Context.GetFragmentView<FInstancedActorsFragment>()[It];
			if (Fragment.InstanceData != Data) { continue; }
			++ObservedCount;
			const int32 Index = Fragment.InstanceIndex.GetIndex();
			TestTrue(TEXT("Observers see the installed mapping"), Data->Entities[Index] == Context.GetEntity(It));
		}
		if (Parameters == TEXT("ObserverEndPlay")) { Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld); }
	};
	EntityManager.GetObserverManager().AddObserverInstance(FInstancedActorsFragment::StaticStruct(), EMassObservedOperationFlags::Add, Observer.Get());
	Subsystem->Tick(0.0f);
	Data->InitializeCallback = nullptr;
	if (Parameters == TEXT("InitializeEndPlay"))
	{
		TestTrue(TEXT("Initialization teardown retains unconsumed work"), Manager->HasPendingInjectedInstanceWork());
		TestEqual(TEXT("Initialization teardown spawns no injected entities"), ObservedCount, 0);
		RestartManager(*Manager);
		Subsystem->Tick(0.0f);
	}
	if (Parameters == TEXT("ObserverEndPlay"))
	{
		Observer->Observe = nullptr;
		EntityManager.FlushCommands();
		TestFalse(TEXT("A completed batch is consumed even when observers stop the manager"), Manager->HasPendingInjectedInstanceWork());
		TestTrue(TEXT("Observer teardown clears the spawned mappings"), Data->Entities.IsEmpty());
		TestFalse(TEXT("Observer teardown leaves registration removed"), Manager->GetManagerHandle().IsValid());
		Subsystem->Tick(0.0f);
		TestEqual(TEXT("The stopped registration does not replay the batch"), ObservedCount, 2);
		return !HasAnyErrors();
	}
	if (Parameters == TEXT("Reentry") && TestNotNull(TEXT("The reentry source exists"), OtherData))
	{
		TestEqual(TEXT("The previously accepted batch is drained once"), OtherData->NumInstances, uint16(2));
		Subsystem->Tick(0.0f);
		TestEqual(TEXT("The callback request spawns without caller retry"), OtherData->NumInstances, uint16(2));
	}
	TestEqual(TEXT("The requested batch spawns automatically"), Data->NumInstances, uint16(2));
	TestEqual(TEXT("The injected creation observers ran exactly once"), ObservedCount, 2);
	TestFalse(TEXT("Satisfied requests are consumed"), Manager->HasPendingInjectedInstanceWork());
	if (BlockedData)
	{
		TestEqual(TEXT("The initialized source resumes without resubmission"), BlockedData->NumInstances, uint16(2));
		TestEqual(TEXT("Resuming reuses the initialized template"), BlockedData->InitializeCount, 1);
	}
	const TArray<FMassEntityHandle> FirstEntities = Data->Entities;
	Subsystem->Tick(0.0f);
	TestTrue(TEXT("Later ticks do not replay completed requests"), Data->Entities == FirstEntities);
	return !HasAnyErrors();
}

IMPLEMENT_COMPLEX_AUTOMATION_TEST(FInstancedActorsInjectedBatchHookTest, "System.InstancedActors.Injected.BatchHook", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FInstancedActorsInjectedBatchHookTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	for (const TCHAR* Name : { TEXT("Authority"), TEXT("ObserverDespawn"),
		TEXT("HookDespawn"), TEXT("HookRemove"), TEXT("HookInject"),
		TEXT("Client"), TEXT("ClientTimingBeforeReplicatedState"), TEXT("ClientHookTeardownSkipsReplicatedState") })
	{
		OutBeautifiedNames.Add(Name);
		OutTestCommands.Add(Name);
	}
}

bool FInstancedActorsInjectedBatchHookTest::RunTest(const FString& Parameters)
{
	FTestConsoleVariable EnableInjection(TEXT("IA.EnableExperimentalInstanceInjection"));
	EnableInjection.Set(TEXT("1"));
	FTestConsoleVariable DeferSpawning(TEXT("IA.DeferSpawnEntities"));
	DeferSpawning.Set(TEXT("1"));
	FTestConsoleVariable ReleaseTemplates(TEXT("IA.EnableReleasingEntityTemplatesAndExemplarActors"));
	ReleaseTemplates.Set(TEXT("1"));
	FTestConsoleVariable DeferRemoval(TEXT("IA.DeferRuntimeRemoveInstancesEntityDestruction"));
	DeferRemoval.Set(TEXT("1"));

	int32 EnsureCount = 0;
	FScopedEnsureHandler EnsureGuard([&EnsureCount](const FEnsureHandlerArgs&) { ++EnsureCount; return false; });

	FInjectedTestWorld TestWorld(*this, true);
	if (!TestWorld.Create()) { return false; }
	UWorld* World = TestWorld.GetWorld();
	const bool bClient = Parameters.StartsWith(TEXT("Client"));
	auto* Manager = World->SpawnActor<AInstancedActorsInjectedTestManager>();
	if (!TestNotNull(TEXT("The manager is spawned"), Manager)) { return false; }
	if (bClient) { Manager->SetRole(ROLE_SimulatedProxy); }
	UInstancedActorsData& Cooked = Manager->GetOrCreateActorInstanceData(AActor::StaticClass(), FInstancedActorsTagSet(), false);
	Cooked.AddInstance(FTransform(FVector(100, 200, 300)), false);
	Cooked.SetupLoadedInstances();
	Manager->SetupLoadedInstances();
	if (!TestWorld.BeginPlay()) { return false; }
	Manager->RequestRegistration();
	UInstancedActorsSubsystem* Subsystem = UInstancedActorsSubsystem::Get(World);
	if (!TestNotNull(TEXT("The subsystem exists"), Subsystem)) { return false; }
	Subsystem->Tick(0.0f);
	if (!TestTrue(TEXT("The manager has started"), Manager->HasSpawnedEntities())) { return false; }
	FMassEntityManager& EntityManager = Manager->GetMassEntityManagerChecked();

	if (bClient)
	{
		TStrongObjectPtr<UInstancedActorsInjectedTestData> Data(NewObject<UInstancedActorsInjectedTestData>(Manager));
		Manager->OnSubobjectCreatedFromReplication(Data.Get());
		DeliverInjectedSource(*Data, 1, 1);
		const TArray<FTransform> Received = { FTransform(FVector(1000, 0, 0)), FTransform(FVector(2000, 0, 0)), FTransform(FVector(3000, 0, 0)) };
		DeliverInjectedTransforms(*Data, 0, MakeArrayView(Received).Left(2));

		if (Parameters == TEXT("ClientTimingBeforeReplicatedState") || Parameters == TEXT("ClientHookTeardownSkipsReplicatedState"))
		{
			AActor* ReplicatedActor = World->SpawnActor<AActor>();
			if (!TestNotNull(TEXT("The replicated actor exists"), ReplicatedActor)) { return false; }
			ReplicatedActor->SetRole(ROLE_SimulatedProxy);
			Data->SetReplicatedActor(FInstancedActorsInstanceIndex(0), *ReplicatedActor);
			Data->GetMutableInstanceDeltaList().SetCurrentLifecyclePhaseIndex(FInstancedActorsInstanceIndex(0), 2);
			struct FHookState
			{
				int32 DeltaCalls = 0;
				int32 DeltaCallsAtHook = -1;
				bool bActorLinkedAtHook = true;
				bool bNestedMaterializeBlockedAtHook = false;
			};
			const TSharedRef<FHookState> State = MakeShared<FHookState>();
			Data->ApplyDeltaCallback = [State] { ++State->DeltaCalls; };
			Data->BatchHookCallback = [State, Manager, Subsystem, Parameters, HookData = Data.Get(), HookEntityManager = &EntityManager]
			{
				State->DeltaCallsAtHook = State->DeltaCalls;
				// Verify reentrant materialization stays blocked while ActivationState is Initializing
				TStrongObjectPtr<UInstancedActorsInjectedTestData> Probe(NewObject<UInstancedActorsInjectedTestData>(Manager));
				Manager->OnSubobjectCreatedFromReplication(Probe.Get());
				DeliverInjectedSource(*Probe, 2, 2);
				Subsystem->Tick(0.0f);
				State->bNestedMaterializeBlockedAtHook = !Manager->GetAllInstanceData().IsValidIndex(2) || Manager->GetAllInstanceData()[2] == nullptr;
				Manager->OnSubobjectDestroyFromReplication(Probe.Get());
				const FMassEntityHandle Entity = HookData->GetEntity(FInstancedActorsInstanceIndex(0));
				State->bActorLinkedAtHook = Entity.IsValid() && HookEntityManager->GetFragmentDataChecked<FMassActorFragment>(Entity).IsValid();
				if (Parameters == TEXT("ClientHookTeardownSkipsReplicatedState"))
				{
					Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld);
				}
			};
			ON_SCOPE_EXIT { Data->ApplyDeltaCallback = nullptr; Data->BatchHookCallback = nullptr; };

			Subsystem->Tick(0.0f);
			TestEqual(TEXT("The client batch hook ran once"), Data->BatchHookCount, 1);
			TestEqual(TEXT("Replicated deltas have not applied when the client batch hook runs"), State->DeltaCallsAtHook, 0);
			TestFalse(TEXT("Cached replicated actors are not linked when the client batch hook runs"), State->bActorLinkedAtHook);
			TestTrue(TEXT("Manager is still initializing when the client batch hook runs"), State->bNestedMaterializeBlockedAtHook);

			if (Parameters == TEXT("ClientHookTeardownSkipsReplicatedState"))
			{
				TestEqual(TEXT("Hook teardown skips ApplyReplicatedStateAfterBatchSpawn"), State->DeltaCalls, 0);
				TestTrue(TEXT("Hook teardown cleared entities"), Data->Entities.IsEmpty());
				TestFalse(TEXT("Hook teardown did not link the cached actor"), World->GetSubsystem<UMassActorSubsystem>()->GetEntityHandleFromActor(ReplicatedActor).IsValid());
			}
			else
			{
				TestEqual(TEXT("Replicated deltas apply after the client batch hook returns"), State->DeltaCalls, 1);
				TestTrue(TEXT("Cached replicated actor links after the client batch hook returns"), EntityManager.GetFragmentDataChecked<FMassActorFragment>(Data->Entities[0]).Get() == ReplicatedActor);
				TestTrue(TEXT("Manager stays started after the batch finishes"), Manager->HasSpawnedEntities());
			}
			TestEqual(TEXT("No ensure was reached"), EnsureCount, 0);
			return !HasAnyErrors();
		}

		Subsystem->Tick(0.0f);
		if (!TestEqual(TEXT("The received batch is materialized"), Data->Entities.Num(), 2)) { return false; }
		TestEqual(TEXT("The received batch notifies once"), Data->BatchHookCount, 1);
		TestEqual(TEXT("Received batches do not replay the whole population hook"), Data->SpawnCount, 0);
		DeliverInjectedTransforms(*Data, 2, MakeArrayView(Received).Right(1));
		Subsystem->Tick(0.0f);
		TestEqual(TEXT("A later received batch spawns"), Data->Entities.Num(), 3);
		TestEqual(TEXT("A later received batch notifies once more"), Data->BatchHookCount, 2);
		if (Data->BoundsAtBatchHook.Num() == 2) { TestTrue(TEXT("Bounds include the later received batch when it notifies"), Data->BoundsAtBatchHook[1].IsInsideOrOn(Received[2].GetLocation())); }
		TestEqual(TEXT("No ensure was reached"), EnsureCount, 0);
		return !HasAnyErrors();
	}

	TArray<FTransform> Input;
	for (int32 Index = 0; Index < 4; ++Index) { Input.Add(FTransform(FVector(10000 + Index * 1000, -20000, 30))); }
	FInstancedActorsInstanceIndex FirstRecord;
	auto* Data = Cast<UInstancedActorsInjectedTestData>(Manager->SeedInjectedTransforms(AInstancedActorsInjectedTestSourceActor::StaticClass(), FInstancedActorsTagSet(), Input, FirstRecord));
	if (!TestNotNull(TEXT("The injected source is created"), Data)) { return false; }
	if (!TestTrue(TEXT("The injected source initializes"), Manager->TryInitializeInjectedInstanceData(*Data))) { return false; }

	if (Parameters == TEXT("Authority"))
	{
		TestTrue(TEXT("The first batch spawns"), Manager->TrySpawnPendingInjectedInstances(*Data, 2));
		if (!TestEqual(TEXT("The first batch notifies once"), Data->BatchHookCount, 1)) { return false; }
		TestTrue(TEXT("Bounds include the first batch when it notifies"), Data->BoundsAtBatchHook[0].IsInsideOrOn(Input[0].GetLocation()) && Data->BoundsAtBatchHook[0].IsInsideOrOn(Input[1].GetLocation()));
		TestEqual(TEXT("The batch entities are mapped when it notifies"), Data->EntitySlotsAtBatchHook[0], 2);
		TestTrue(TEXT("The second batch spawns"), Manager->TrySpawnPendingInjectedInstances(*Data, 2));
		if (!TestEqual(TEXT("The second batch notifies once more"), Data->BatchHookCount, 2)) { return false; }
		TestTrue(TEXT("Bounds include the second batch when it notifies"), Data->BoundsAtBatchHook[1].IsInsideOrOn(Input[3].GetLocation()));
		TestEqual(TEXT("Batches do not replay the whole population hook"), Data->SpawnCount, 0);
		TestEqual(TEXT("No ensure was reached"), EnsureCount, 0);
		return !HasAnyErrors();
	}

	if (Parameters.StartsWith(TEXT("Hook")))
	{
		const TSharedRef<FInstancedActorsInstanceHandle> Reentrant = MakeShared<FInstancedActorsInstanceHandle>();
		Data->BatchHookCallback = [Manager, Data, Parameters, Reentrant]
		{
			if (Parameters == TEXT("HookDespawn")) { Manager->DespawnAllEntities(); }
			if (Parameters == TEXT("HookRemove"))
			{
				const FInstancedActorsInstanceIndex Removed(0);
				Data->RuntimeRemoveInstances(MakeArrayView(&Removed, 1));
			}
			if (Parameters == TEXT("HookInject"))
			{
				*Reentrant = Manager->InjectActorInstance(AInstancedActorsInjectedTestSourceActor::StaticClass(), FTransform(FVector(15000, -20000, 30)), false);
			}
		};
		ON_SCOPE_EXIT { Data->BatchHookCallback = nullptr; };
		if (Parameters == TEXT("HookInject")) { AddExpectedMessage(TEXT("initializing=1"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1); }
		TestTrue(TEXT("The batch is consumed"), Manager->TrySpawnPendingInjectedInstances(*Data, 2));
		Data->BatchHookCallback = nullptr;
		EntityManager.FlushCommands();
		TestEqual(TEXT("The hook ran once"), Data->BatchHookCount, 1);
		if (Parameters == TEXT("HookDespawn"))
		{
			TestFalse(TEXT("Teardown in the hook is not undone"), Manager->HasSpawnedEntities());
			TestTrue(TEXT("Teardown in the hook clears the mappings"), Data->Entities.IsEmpty());
			TestFalse(TEXT("No batch spawns after teardown in the hook"), Manager->TrySpawnPendingInjectedInstances(*Data, 2));
		}
		else
		{
			TestTrue(TEXT("The manager stays started"), Manager->HasSpawnedEntities());
			if (Parameters == TEXT("HookInject")) { TestFalse(TEXT("Injection from the batch hook is rejected while spawning"), Reentrant->IsValid()); }
			TestTrue(TEXT("The next batch spawns after the hook"), Manager->TrySpawnPendingInjectedInstances(*Data, 2));
			TestEqual(TEXT("Expected valid instances survive"), int32(Data->NumValidInstances), Parameters == TEXT("HookRemove") ? 3 : 4);
		}
		TestEqual(TEXT("No ensure was reached"), EnsureCount, 0);
		return !HasAnyErrors();
	}

	TStrongObjectPtr<UInstancedActorsInjectedTestObserver> Observer(NewObject<UInstancedActorsInjectedTestObserver>(World));
	ON_SCOPE_EXIT { Observer->Observe = nullptr; };
	Observer->Observe = [Manager](FMassExecutionContext&) { Manager->DespawnAllEntities(); };
	EntityManager.GetObserverManager().AddObserverInstance(FInstancedActorsFragment::StaticStruct(), EMassObservedOperationFlags::Add, Observer.Get());
	const int32 SpawnCountBefore = Data->SpawnCount;
	TestTrue(TEXT("The batch is consumed"), Manager->TrySpawnPendingInjectedInstances(*Data, 2));
	Observer->Observe = nullptr;
	EntityManager.FlushCommands();
	TestEqual(TEXT("A batch torn down by a creation observer does not notify"), Data->BatchHookCount, 0);
	TestEqual(TEXT("Teardown does not replay the whole population hook"), Data->SpawnCount, SpawnCountBefore);
	TestTrue(TEXT("Teardown clears the mappings"), Data->Entities.IsEmpty());
	TestEqual(TEXT("No ensure was reached"), EnsureCount, 0);
	return !HasAnyErrors();
}
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
