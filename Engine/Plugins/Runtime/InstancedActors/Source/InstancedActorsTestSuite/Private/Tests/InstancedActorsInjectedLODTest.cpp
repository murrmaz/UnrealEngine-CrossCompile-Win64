// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "InstancedActorsInjectedTestFixture.h"
#include "InstancedActorsCommands.h"
#include "InstancedActorsRepresentationSubsystem.h"
#include "InstancedActorsSettingsTypes.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMeshActor.h"
#include "MassLODSubsystem.h"
#include "MassRepresentationFragments.h"
#include "Mass/EntityManager.h"
#include "Mass/EntityView.h"
#include "Mass/Executor.h"
#include "Mass/ProcessingContext.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

namespace UE::InstancedActorsTestSuite::Private
{
IMPLEMENT_COMPLEX_AUTOMATION_TEST(FInstancedActorsInjectedLODTest, "System.InstancedActors.Injected.AppendLOD", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

void FInstancedActorsInjectedLODTest::GetTests(TArray<FString>& OutBeautifiedNames, TArray<FString>& OutTestCommands) const
{
	for (const TCHAR* Name : { TEXT("Detailed"), TEXT("NonHydratingDetailed"), TEXT("Low"), TEXT("Off"),
		TEXT("CoalescedAppends"), TEXT("TransitionWithAppend"), TEXT("DestroyedSuffix"), TEXT("Restart"),
		TEXT("ClientLow"), TEXT("RemoveAllInjected"), TEXT("CookedCounterIndependence"), TEXT("FreedViewerSlot") })
	{
		OutBeautifiedNames.Add(Name);
		OutTestCommands.Add(Name);
	}
}

bool FInstancedActorsInjectedLODTest::RunTest(const FString& Parameters)
{
	const bool bCookedCounterIndependence = Parameters == TEXT("CookedCounterIndependence");
	// a viewer slot that UMassLODSubsystem has freed sits at the world's origin, so this case puts the instances there
	const bool bFreedViewerSlot = Parameters == TEXT("FreedViewerSlot");
	const FVector ManagerLocation = bFreedViewerSlot ? FVector::ZeroVector : FVector(10000, 0, 0);
	FTestConsoleVariable EnableAdds(TEXT("IA.EnableExperimentalInstanceInjection"));
	EnableAdds.Set(bCookedCounterIndependence ? TEXT("0") : TEXT("1"));
	FTestConsoleVariable DeferSpawning(TEXT("IA.DeferSpawnEntities"));
	DeferSpawning.Set(TEXT("1"));
	FTestConsoleVariable DeferRemoval(TEXT("IA.DeferRuntimeRemoveInstancesEntityDestruction"));
	DeferRemoval.Set(TEXT("0"));
	FTestConsoleVariable BatchLOD(TEXT("IA.BatchedStationaryLODEnabled"));
	BatchLOD.Set(TEXT("1"));
	FTestConsoleVariable Hydration(TEXT("IA.EnableCanHydrateLogic"));
	Hydration.Set(TEXT("1"));
	FTestConsoleVariable DetailedOverride(TEXT("IA.debug.DetailedLevelDistanceOverride"));
	DetailedOverride.Set(TEXT("0"));
	FTestConsoleVariable MeshDistanceScale(TEXT("r.StaticMeshLODDistanceScale"));
	MeshDistanceScale.Set(TEXT("1"));
	TGuardValue<uint64> FrameCounter(GFrameCounter, GFrameCounter);

	FInjectedTestWorld TestWorld(*this);
	if (!TestWorld.Create()) { return false; }
	UWorld* World = TestWorld.GetWorld();
	auto* Manager = World->SpawnActor<AInstancedActorsInjectedTestManager>();
	if (!TestNotNull(TEXT("The manager exists"), Manager)) { return false; }
	Manager->SetActorLocation(ManagerLocation);
	UInstancedActorsData& Cooked = Manager->GetOrCreateActorInstanceData(bCookedCounterIndependence ? AInstancedActorsInjectedTestMeshActor::StaticClass() : AActor::StaticClass(), FInstancedActorsTagSet(), false);
	Cooked.AddInstance(FTransform::Identity, false);
	Cooked.SetupLoadedInstances();
	Manager->SetupLoadedInstances();

	const bool bClient = Parameters.StartsWith(TEXT("Client"));
	AInstancedActorsInjectedTestManager* SourceManager = Manager;
	TStrongObjectPtr<UInstancedActorsInjectedTestData> Received;
	if (bClient)
	{
		Manager->SetRole(ROLE_SimulatedProxy);
		SourceManager = World->SpawnActor<AInstancedActorsInjectedTestManager>();
		UInstancedActorsData& SourceCooked = SourceManager->GetOrCreateActorInstanceData(AActor::StaticClass(), FInstancedActorsTagSet(), false);
		SourceCooked.SetupLoadedInstances();
		SourceManager->SetupLoadedInstances();
		Received.Reset(NewObject<UInstancedActorsInjectedTestData>(Manager));
		Manager->OnSubobjectCreatedFromReplication(Received.Get());
	}
	if (!TestWorld.BeginPlay()) { return false; }
	Manager->RequestRegistration();
	UInstancedActorsSubsystem* Subsystem = Manager->GetInstancedActorSubsystem();
	if (!TestNotNull(TEXT("The subsystem exists"), Subsystem)) { return false; }
	Subsystem->Tick(0.0f);
	const TArray<FMassEntityHandle> CookedEntities = Cooked.Entities;
	const TSubclassOf<AActor> SourceClass = AInstancedActorsInjectedTestMeshActor::StaticClass();
	FSharedStruct Settings = Subsystem->GetOrCompileSettingsForActorClass(SourceClass);
	Settings.Get<FInstancedActorsSettings>().MaxActorDistance = Parameters == TEXT("NonHydratingDetailed") ? 0.0f : 1.0f;
	Settings.Get<FInstancedActorsSettings>().DetailedRepresentationLODDistance = 1000.0f;
	Settings.Get<FInstancedActorsSettings>().bControlPhysicsState = false;

	int32 Requested = 0;
	auto Append = [&](int32 Count)
	{
		for (int32 Index = 0; Index < Count; ++Index)
		{
			TestTrue(TEXT("Authority accepts injected records"), SourceManager->InjectActorInstance(SourceClass, FTransform(FVector(0, Requested++ * 10, 0)), false).IsValid());
		}
		if (bClient)
		{
			UInstancedActorsData* Source = SourceManager->GetAllInstanceData().Last();
			CopyAndDeliverInjectedSource(*Received, *Source);
			CopyAndDeliverInjectedTransforms(*Received, *Source);
		}
		Subsystem->Tick(0.0f);
	};
	if (!bCookedCounterIndependence) { Append(1); }
	auto* Data = Cast<UInstancedActorsInjectedTestData>(Manager->GetAllInstanceData().Last());
	if (!TestNotNull(TEXT("Target data is available"), Data) || !TestEqual(TEXT("First entity materialized"), Data->Entities.Num(), 1)) { return false; }
	ON_SCOPE_EXIT { Data->LODChangedCallback = nullptr; };

	FMassEntityManager& EntityManager = Manager->GetMassEntityManagerChecked();
	auto NumSlotsWithLOD = [&]() -> int32
	{
		int32 NumSlots = INDEX_NONE;
		EntityManager.ForEachSharedFragment<FInstancedActorsDataSharedFragment>([&](const FInstancedActorsDataSharedFragment& Shared)
		{
			if (Shared.InstanceData == Data) { NumSlots = Shared.NumEntitySlotsCoveredByBulkLOD; }
		});
		return NumSlots;
	};
	Data->LowLODDrawDistance = 2000.0f;
	Data->MaxDrawDistance = 4000.0f;
	UMassLODSubsystem* LODSubsystem = World->GetSubsystem<UMassLODSubsystem>();
	auto* Viewer = World->SpawnActor<AStaticMeshActor>();
	Viewer->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
	EInstancedActorsBulkLOD ExpectedLOD = EInstancedActorsBulkLOD::Detailed;
	if (Parameters == TEXT("Low") || Parameters == TEXT("ClientLow") || bCookedCounterIndependence)
	{
		ExpectedLOD = EInstancedActorsBulkLOD::Low;
	}
	if (Parameters == TEXT("Off") || bFreedViewerSlot) { ExpectedLOD = EInstancedActorsBulkLOD::Off; }
	auto PlaceViewer = [&](EInstancedActorsBulkLOD LOD)
	{
		const float Offset = LOD == EInstancedActorsBulkLOD::Detailed ? 500.0f : LOD == EInstancedActorsBulkLOD::Medium ? 1500.0f : LOD == EInstancedActorsBulkLOD::Low ? 2500.0f : 5500.0f;
		Viewer->SetActorLocation(ManagerLocation + FVector(Offset, 0, 0));
	};
	PlaceViewer(ExpectedLOD);
	AStaticMeshActor* NearViewer = nullptr;
	if (bFreedViewerSlot)
	{
		NearViewer = World->SpawnActor<AStaticMeshActor>();
		NearViewer->GetStaticMeshComponent()->SetMobility(EComponentMobility::Movable);
		NearViewer->SetActorLocation(ManagerLocation + FVector(500.0f, 0, 0));
		LODSubsystem->RegisterActorViewer(*NearViewer);
	}
	LODSubsystem->RegisterActorViewer(*Viewer);

	TArray<TStrongObjectPtr<UMassProcessor>> Processors;
	for (const TCHAR* Path : { TEXT("/Script/InstancedActors.InstancedActorsRuntimeRemovalProcessor"),
		TEXT("/Script/InstancedActors.InstancedActorsStationaryLODBatchProcessor"),
		TEXT("/Script/MassLOD.MassLODDistanceCollectorProcessor"),
		TEXT("/Script/MassRepresentation.MassDistanceLODProcessor"),
		TEXT("/Script/InstancedActors.InstancedActorsVisualizationProcessor"),
		TEXT("/Script/MassRepresentation.MassStationaryISMSwitcherProcessor") })
	{
		UClass* Class = FindObject<UClass>(nullptr, Path);
		if (!TestNotNull(TEXT("Production processor exists"), Class)) { return false; }
		UMassProcessor* Processor = NewObject<UMassProcessor>(World, Class);
		Processors.Emplace(Processor);
		Processor->CallInitialize(TNotNull<UObject*>(World), EntityManager.AsShared());
	}
	auto TickLOD = [&]
	{
		++GFrameCounter;
		World->TimeSeconds += 0.1;
		LODSubsystem->GetSynchronizedViewers();
		UInstancedActorsRepresentationSubsystem* Representation = World->GetSubsystem<UInstancedActorsRepresentationSubsystem>();
		Representation->BeginVisualChanges();
		for (const auto& Processor : Processors)
		{
			UE::Mass::FProcessingContext ProcessingContext(EntityManager);
			UE::Mass::Executor::Run(*Processor, ProcessingContext);
		}
		Representation->EndVisualChanges();
	};
	auto CountISMs = [&]
	{
		int32 Count = 0;
		Data->ForEachVisualization([&](uint8, const FInstancedActorsVisualizationInfo& Info)
		{
			for (const auto& Component : Info.ISMComponents) { Count += Component->GetInstanceCount(); }
			return true;
		});
		return Count;
	};
	auto CheckRepresentation = [&](int32 ExpectedVisible, bool bCheckProgress = true)
	{
		TestEqual(TEXT("Bulk LOD matches the stationary viewer"), Data->GetBulkLOD(), ExpectedLOD);
		if (bCheckProgress) { TestEqual(TEXT("Only injected data tracks slot coverage"), NumSlotsWithLOD(), Data->IsInjectedInstanceData() ? Data->Entities.Num() : 0); }
		TestEqual(TEXT("Real ISM population matches surviving visible instances"), CountISMs(), ExpectedVisible);
		for (FMassEntityHandle Entity : Data->Entities)
		{
			if (!Entity.IsValid()) { continue; }
			const FMassEntityView View(EntityManager, Entity);
			TestTrue(TEXT("Entity received a valid Mass LOD"), View.GetFragmentData<FMassRepresentationLODFragment>().LOD != EMassLOD::Max);
			TestEqual(TEXT("Representation is initialized"), View.GetFragmentData<FMassRepresentationFragment>().CurrentRepresentation, ExpectedLOD == EInstancedActorsBulkLOD::Off ? EMassRepresentationType::None : EMassRepresentationType::StaticMeshInstance);
			const bool bDetailed = ExpectedLOD == EInstancedActorsBulkLOD::Detailed && Data->CanHydrate();
			TestEqual(TEXT("Detailed processor tags match the source mode"), EntityManager.GetArchetypeComposition(EntityManager.GetArchetypeForEntityUnsafe(Entity)).GetElementsBitSet().HasAll(UE::InstancedActors::GetDetailedLODTags()), bDetailed);
		}
	};

	if (bCookedCounterIndependence)
	{
		TestFalse(TEXT("Cooked counter independence uses cooked data"), Data->IsInjectedInstanceData());
		TickLOD();
		CheckRepresentation(1);
		if (HasAnyErrors()) { return false; }
		const int32 InitialNotifications = Data->LODChangeCount;
		auto SetCoverage = [&](int32 Count)
		{
			EntityManager.ForEachSharedFragment<FInstancedActorsDataSharedFragment>([&](FInstancedActorsDataSharedFragment& Shared)
			{
				if (Shared.InstanceData == Data) { Shared.NumEntitySlotsCoveredByBulkLOD = Count; }
			});
		};
		const FMassEntityHandle Entity = Data->Entities[0];
		EntityManager.GetFragmentDataChecked<FMassRepresentationLODFragment>(Entity).LOD = EMassLOD::Medium;
		SetCoverage(0);
		World->TimeSeconds += 20.0;
		TickLOD();
		TestEqual(TEXT("Unchanged cooked LOD does not replay entity work"), EntityManager.GetFragmentDataChecked<FMassRepresentationLODFragment>(Entity).LOD.GetValue(), EMassLOD::Medium);
		TestEqual(TEXT("Cooked processing does not advance injected coverage counter"), NumSlotsWithLOD(), 0);
		TestEqual(TEXT("Unchanged LOD does not notify again"), Data->LODChangeCount, InitialNotifications);

		const int32 StaleCoverage = Data->Entities.Num() + 7;
		SetCoverage(StaleCoverage);
		ExpectedLOD = EInstancedActorsBulkLOD::Off;
		PlaceViewer(ExpectedLOD);
		World->TimeSeconds += 20.0;
		TickLOD();
		CheckRepresentation(0, false);
		TestEqual(TEXT("The transition updates the cooked entity"), EntityManager.GetFragmentDataChecked<FMassRepresentationLODFragment>(Entity).LOD.GetValue(), EMassLOD::Off);
		TestEqual(TEXT("A cooked transition ignores the injected coverage counter"), NumSlotsWithLOD(), StaleCoverage);
		TestEqual(TEXT("The transition notifies once"), Data->LODChangeCount, InitialNotifications + 1);
		return !HasAnyErrors();
	}

	if (bFreedViewerSlot)
	{
		// a viewer gets its slot when the viewers are synchronized, and can only be unregistered after that
		++GFrameCounter;
		LODSubsystem->GetSynchronizedViewers();
		LODSubsystem->UnregisterActorViewer(*NearViewer);
		++GFrameCounter;
		const bool bHasFreedSlot = LODSubsystem->GetSynchronizedViewers().ContainsByPredicate([](const FViewerInfo& ViewerInfo) { return !ViewerInfo.Handle.IsValid(); });
		TestTrue(TEXT("The unregistered viewer leaves a freed slot behind"), bHasFreedSlot);
	}
	TickLOD();
	CheckRepresentation(ExpectedLOD == EInstancedActorsBulkLOD::Off ? 0 : 1, false);
	if (HasAnyErrors()) { return false; }
	const int32 InitialNotifications = Data->LODChangeCount;
	TestEqual(TEXT("Initial source LOD notifies once"), InitialNotifications, 1);
	const FMassEntityHandle PrefixEntity = Data->Entities[0];

	if (Parameters == TEXT("RemoveAllInjected"))
	{
		const int32 NumSlots = Data->Entities.Num();
		TestEqual(TEXT("Injected data tracks the original slots"), NumSlotsWithLOD(), NumSlots);
		DeferRemoval.Set(TEXT("1"));
		Data->RuntimeRemoveAllInstances();
		Data->RuntimeRemoveAllInstances();
		TestEqual(TEXT("Repeated removal preserves stable slots"), Data->Entities.Num(), NumSlots);
		for (FMassEntityHandle Entity : Data->Entities) { TestFalse(TEXT("Removed slots no longer expose entity handles"), Entity.IsValid()); }
		TestTrue(TEXT("The old entity remains alive until the removal processor runs"), EntityManager.IsEntityValid(PrefixEntity));
		World->TimeSeconds += 20.0;
		TickLOD();
		TestFalse(TEXT("The real removal processor destroys the old entity"), EntityManager.IsEntityValid(PrefixEntity));
		CheckRepresentation(0);
		TestEqual(TEXT("Removal does not invent a source LOD transition"), Data->LODChangeCount, InitialNotifications);
		Append(1);
		TickLOD();
		CheckRepresentation(1);
		TestEqual(TEXT("Appending after removal preserves the old slot"), Data->Entities.Num(), NumSlots + 1);
		return !HasAnyErrors();
	}
	if (Parameters == TEXT("Restart"))
	{
		Manager->RouteEndPlay(EEndPlayReason::RemovedFromWorld);
		TestEqual(TEXT("Teardown resets LOD progress"), NumSlotsWithLOD(), 0);
		RestartManager(*Manager);
		Subsystem->Tick(0.0f);
		TestEqual(TEXT("Restart begins without inherited LOD progress"), NumSlotsWithLOD(), 0);
		TickLOD();
		TestEqual(TEXT("Server level removal retains the injected population"), Data->NumValidInstances, uint16(1));
		TestEqual(TEXT("Restart restores the retained representation"), CountISMs(), ExpectedLOD == EInstancedActorsBulkLOD::Off ? 0 : 1);
	}
	Append(2);
	if (Parameters == TEXT("CoalescedAppends")) { Append(2); }
	if (Parameters == TEXT("DestroyedSuffix"))
	{
		Data->DestroyInstance(FInstancedActorsInstanceIndex(1));
	}
	if (Parameters == TEXT("TransitionWithAppend"))
	{
		ExpectedLOD = EInstancedActorsBulkLOD::Low;
		PlaceViewer(ExpectedLOD);
	}
	TestEqual(TEXT("Appending does not claim LOD processing"), NumSlotsWithLOD(), 1);
	TickLOD();
	const int32 ExpectedVisible = ExpectedLOD == EInstancedActorsBulkLOD::Off ? 0 : Requested - (Parameters == TEXT("DestroyedSuffix") ? 1 : 0);
	CheckRepresentation(ExpectedVisible);
	const int32 ExpectedNotifications = InitialNotifications + (Parameters == TEXT("TransitionWithAppend") || Parameters == TEXT("Restart") ? 1 : 0);
	TestEqual(TEXT("Append does not report a fake bulk LOD transition"), Data->LODChangeCount, ExpectedNotifications);
	if (Parameters != TEXT("Restart")) { TestTrue(TEXT("Append retains the original entity"), Data->Entities[0] == PrefixEntity); }
	TestTrue(TEXT("Cooked entity mappings are unchanged outside restart"), Parameters == TEXT("Restart") || Cooked.Entities == CookedEntities);
	World->TimeSeconds += 20.0;
	TickLOD();
	CheckRepresentation(ExpectedVisible);
	TestEqual(TEXT("Repeated evaluation does not notify again"), Data->LODChangeCount, ExpectedNotifications);
	return !HasAnyErrors();
}
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
