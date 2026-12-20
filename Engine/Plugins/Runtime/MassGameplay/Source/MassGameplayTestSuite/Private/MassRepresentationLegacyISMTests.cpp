// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/Engine.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/IConsoleManager.h"
#include "InstancedStaticMeshDelegates.h"
#include "MassRepresentationSubsystem.h"
#include "MassRepresentationTypes.h"
#include "MassVisualizationComponent.h"
#include "Misc/ScopeExit.h"
#include "WorldPartition/HLOD/HLODInstancedStaticMeshComponent.h"

namespace UE::Mass::Representation::Private::LegacyISMTests
{

struct FScopedDisableMassEngineISMCVar
{
	IConsoleVariable* CVar = nullptr;
	EConsoleVariableFlags PrevSetBy = ECVF_SetByConstructor;
	bool bPrevValue = false;
	bool bHasOverride = false;

	bool Initialize(FAutomationTestBase& Test)
	{
		CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("mass.representation.UseMassEngineISM"));
		if (CVar == nullptr)
		{
			Test.AddError(TEXT("mass.representation.UseMassEngineISM CVar not found"));
			return false;
		}
		bPrevValue = CVar->GetBool();
		PrevSetBy = static_cast<EConsoleVariableFlags>(CVar->GetFlags() & ECVF_SetByMask);
		CVar->Set(false, ECVF_SetByConsole);
		bHasOverride = true;
		return Test.TestFalse(TEXT("mass.representation.UseMassEngineISM disabled for legacy ISMC test"), CVar->GetBool());
	}

	~FScopedDisableMassEngineISMCVar()
	{
		if (CVar != nullptr && bHasOverride)
		{
			CVar->Unset(ECVF_SetByConsole);
			if (PrevSetBy == ECVF_SetByConsole)
			{
				CVar->Set(bPrevValue, ECVF_SetByConsole);
			}
		}
	}
};

struct FScopedMassRepresentationTestWorld
{
	UWorld* World = nullptr;
	FWorldContext* WorldContext = nullptr;

	bool Initialize(FAutomationTestBase& Test)
	{
		if (GEngine == nullptr)
		{
			Test.AddError(TEXT("GEngine is required for MassRepresentation legacy ISM tests"));
			return false;
		}

		constexpr bool bInformEngineOfWorld = false;
		World = UWorld::CreateWorld(EWorldType::Game, bInformEngineOfWorld, TEXT("MassRepLegacyISMTestWorld"));
		if (World == nullptr)
		{
			Test.AddError(TEXT("Failed to create test UWorld"));
			return false;
		}

		WorldContext = &GEngine->CreateNewWorldContext(EWorldType::Game);
		WorldContext->SetCurrentWorld(World);
		World->InitializeActorsForPlay(FURL());
		World->BeginPlay();
		return true;
	}

	~FScopedMassRepresentationTestWorld()
	{
		if (World != nullptr)
		{
			World->EndPlay(EEndPlayReason::Destroyed);
			if (GEngine != nullptr)
			{
				GEngine->DestroyWorldContext(World);
			}
			constexpr bool bInformEngineOfWorld = false;
			World->DestroyWorld(bInformEngineOfWorld);
			World = nullptr;
		}
	}
};

static FStaticMeshInstanceVisualizationDesc MakeSingleMeshDesc(UStaticMesh* Mesh
	, TSubclassOf<UInstancedStaticMeshComponent> ComponentClass
	, const bool bRequiresExternalInstanceIDTracking
	, const FTransform& LocalTransform = FTransform::Identity)
{
	FStaticMeshInstanceVisualizationDesc Desc;
	FMassStaticMeshInstanceVisualizationMeshDesc& MeshDesc = Desc.Meshes.AddDefaulted_GetRef();
	MeshDesc.Mesh = Mesh;
	MeshDesc.ISMComponentClass = ComponentClass;
	MeshDesc.bRequiresExternalInstanceIDTracking = bRequiresExternalInstanceIDTracking;
	MeshDesc.LocalTransform = LocalTransform;
	MeshDesc.MinLODSignificance = 0.0f;
	MeshDesc.MaxLODSignificance = 4.0f;
	return Desc;
}

} // namespace UE::Mass::Representation::Private::LegacyISMTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMassRepresentationMeshDescBackendKeyTest
	, "System.Mass.Representation.LegacyISM.MeshDescEqualityAndBackendKeyCanonicalization"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)
bool FMassRepresentationMeshDescBackendKeyTest::RunTest(const FString& Parameters)
{
	using namespace UE::Mass::Representation::Private::LegacyISMTests;

	FScopedDisableMassEngineISMCVar ScopedCVar;
	if (!ScopedCVar.Initialize(*this))
	{
		return false;
	}

	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UTEST_NOT_NULL(TEXT("Cube mesh"), CubeMesh);

	// 1. operator== distinguishes ISMComponentClass and bRequiresExternalInstanceIDTracking.
	const FStaticMeshInstanceVisualizationDesc DenseDesc =
		MakeSingleMeshDesc(CubeMesh, UInstancedStaticMeshComponent::StaticClass(), /*bRequiresExternalInstanceIDTracking=*/false);
	const FStaticMeshInstanceVisualizationDesc ExternalTrackedDesc =
		MakeSingleMeshDesc(CubeMesh, UInstancedStaticMeshComponent::StaticClass(), /*bRequiresExternalInstanceIDTracking=*/true);
	const FStaticMeshInstanceVisualizationDesc SubclassDesc =
		MakeSingleMeshDesc(CubeMesh, UHLODInstancedStaticMeshComponent::StaticClass(), /*bRequiresExternalInstanceIDTracking=*/false);

	UTEST_FALSE(TEXT("Dense vs ExternalTracked mesh desc are not equal"), DenseDesc.Meshes[0] == ExternalTrackedDesc.Meshes[0]);
	UTEST_FALSE(TEXT("ISMC vs subclass mesh desc are not equal"), DenseDesc.Meshes[0] == SubclassDesc.Meshes[0]);

	FScopedMassRepresentationTestWorld TestWorld;
	if (!TestWorld.Initialize(*this))
	{
		return false;
	}

	UMassRepresentationSubsystem* RepSubsystem = TestWorld.World->GetSubsystem<UMassRepresentationSubsystem>();
	UTEST_NOT_NULL(TEXT("UMassRepresentationSubsystem"), RepSubsystem);
	UTEST_NULL(TEXT("No visualizer before legacy ISMC construction"), RepSubsystem->GetVisualizationComponent());

	const FStaticMeshInstanceVisualizationDescHandle DenseHandle = RepSubsystem->FindOrAddStaticMeshDesc(DenseDesc);
	const FStaticMeshInstanceVisualizationDescHandle ExternalHandle = RepSubsystem->FindOrAddStaticMeshDesc(ExternalTrackedDesc);
	const FStaticMeshInstanceVisualizationDescHandle SubclassHandle = RepSubsystem->FindOrAddStaticMeshDesc(SubclassDesc);

	UTEST_TRUE(TEXT("DenseHandle valid"), DenseHandle.IsValid());
	UTEST_TRUE(TEXT("ExternalHandle valid"), ExternalHandle.IsValid());
	UTEST_TRUE(TEXT("SubclassHandle valid"), SubclassHandle.IsValid());
	UTEST_NOT_EQUAL(TEXT("DenseHandle != ExternalHandle"), DenseHandle.ToIndex(), ExternalHandle.ToIndex());
	UTEST_NOT_EQUAL(TEXT("DenseHandle != SubclassHandle"), DenseHandle.ToIndex(), SubclassHandle.ToIndex());

	// 2. Canonicalized LocalTransform: q vs -q and -0.0 vs +0.0 across different LOD ranges share one ISMC.
	const FQuat Rot = FQuat(FRotator(0.0, 90.0, 0.0)).GetNormalized();
	const FTransform CanonicalTransform(Rot, FVector(0.0, 10.0, 0.0), FVector(1.0, 1.0, 1.0));
	const FTransform NegatedQuatAndZeroTransform(
		FQuat(-Rot.X, -Rot.Y, -Rot.Z, -Rot.W)
		, FVector(-0.0, 10.0, -0.0)
		, FVector(1.0, 1.0, 1.0));

	constexpr bool bRequiresExternalInstanceIDTracking = false;
	FStaticMeshInstanceVisualizationDesc LOD0Desc =
		MakeSingleMeshDesc(CubeMesh, UInstancedStaticMeshComponent::StaticClass(), bRequiresExternalInstanceIDTracking, CanonicalTransform);
	LOD0Desc.Meshes[0].MinLODSignificance = 0.0f;
	LOD0Desc.Meshes[0].MaxLODSignificance = 2.0f;

	FStaticMeshInstanceVisualizationDesc LOD1Desc =
		MakeSingleMeshDesc(CubeMesh, UInstancedStaticMeshComponent::StaticClass(), bRequiresExternalInstanceIDTracking, NegatedQuatAndZeroTransform);
	LOD1Desc.Meshes[0].MinLODSignificance = 2.0f;
	LOD1Desc.Meshes[0].MaxLODSignificance = 4.0f;

	const FStaticMeshInstanceVisualizationDescHandle LOD0Handle = RepSubsystem->FindOrAddStaticMeshDesc(LOD0Desc);
	const FStaticMeshInstanceVisualizationDescHandle LOD1Handle = RepSubsystem->FindOrAddStaticMeshDesc(LOD1Desc);
	UTEST_NOT_EQUAL(TEXT("LOD0Handle != LOD1Handle"), LOD0Handle.ToIndex(), LOD1Handle.ToIndex());

	RepSubsystem->BeginVisualChanges();
	UTEST_NOT_NULL(TEXT("Visualizer lazily spawned for legacy ISMCs"), RepSubsystem->GetVisualizationComponent());

	FISMCSharedDataKey DenseKey;
	FISMCSharedDataKey ExternalKey;
	FISMCSharedDataKey SubclassKey;
	FISMCSharedDataKey LOD0Key;
	FISMCSharedDataKey LOD1Key;
	{
		FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
		auto ExtractFirstKey = [](const FMassLODSignificanceRange* Range) -> FISMCSharedDataKey
		{
			return (Range != nullptr && !Range->StaticMeshRefs.IsEmpty()) ? Range->StaticMeshRefs[0] : FISMCSharedDataKey();
		};
		DenseKey = ExtractFirstKey(Infos[DenseHandle.ToIndex()].GetLODSignificanceRange(0.5f));
		ExternalKey = ExtractFirstKey(Infos[ExternalHandle.ToIndex()].GetLODSignificanceRange(0.5f));
		SubclassKey = ExtractFirstKey(Infos[SubclassHandle.ToIndex()].GetLODSignificanceRange(0.5f));
		LOD0Key = ExtractFirstKey(Infos[LOD0Handle.ToIndex()].GetLODSignificanceRange(0.5f));
		LOD1Key = ExtractFirstKey(Infos[LOD1Handle.ToIndex()].GetLODSignificanceRange(2.5f));
	}

	UTEST_TRUE(TEXT("DenseKey valid"), DenseKey != FISMCSharedDataKey());
	UTEST_TRUE(TEXT("ExternalKey valid"), ExternalKey != FISMCSharedDataKey());
	UTEST_TRUE(TEXT("SubclassKey valid"), SubclassKey != FISMCSharedDataKey());
	UTEST_TRUE(TEXT("LOD0Key valid"), LOD0Key != FISMCSharedDataKey());
	UTEST_TRUE(TEXT("LOD1Key valid"), LOD1Key != FISMCSharedDataKey());

	UTEST_TRUE(TEXT("Dense vs External do not share ISMC"), DenseKey != ExternalKey);
	UTEST_TRUE(TEXT("Dense vs Subclass do not share ISMC"), DenseKey != SubclassKey);
	UTEST_TRUE(TEXT("Equivalent canonicalized transforms share one ISMC across LODs"), LOD0Key == LOD1Key);

	RepSubsystem->EndVisualChanges();

	// 3. Removing one descriptor sharing a canonicalized ISMC keeps its shared data registered until the last referencing descriptor is removed.
	UInstancedStaticMeshComponent* SharedLODISMC = LOD0Key.ResolveObjectPtrEvenIfGarbage();
	UTEST_NOT_NULL(TEXT("SharedLODISMC"), SharedLODISMC);
	RepSubsystem->RemoveVisualDesc(LOD0Handle);
	UTEST_NOT_NULL(TEXT("Shared ISMC data remains alive while LOD1Handle still references it")
		, RepSubsystem->GetISMCSharedDataForInstancedStaticMesh(SharedLODISMC));
	RepSubsystem->RemoveVisualDesc(LOD1Handle);
	UTEST_NULL(TEXT("Shared ISMC data removed once last referencing descriptor is removed")
		, RepSubsystem->GetISMCSharedDataForInstancedStaticMesh(SharedLODISMC));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMassRepresentationExternalIDCustomDataStrideTest
	, "System.Mass.Representation.LegacyISM.ExternalIDSwapRemoveCustomDataStride"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)
bool FMassRepresentationExternalIDCustomDataStrideTest::RunTest(const FString& Parameters)
{
	using namespace UE::Mass::Representation::Private::LegacyISMTests;

	FScopedDisableMassEngineISMCVar ScopedCVar;
	if (!ScopedCVar.Initialize(*this))
	{
		return false;
	}

	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UTEST_NOT_NULL(TEXT("Cube mesh"), CubeMesh);

	FScopedMassRepresentationTestWorld TestWorld;
	if (!TestWorld.Initialize(*this))
	{
		return false;
	}

	UMassRepresentationSubsystem* RepSubsystem = TestWorld.World->GetSubsystem<UMassRepresentationSubsystem>();
	UTEST_NOT_NULL(TEXT("UMassRepresentationSubsystem"), RepSubsystem);

	const FStaticMeshInstanceVisualizationDesc Desc =
		MakeSingleMeshDesc(CubeMesh, UInstancedStaticMeshComponent::StaticClass(), /*bRequiresExternalInstanceIDTracking=*/true);
	const FStaticMeshInstanceVisualizationDescHandle DescHandle = RepSubsystem->FindOrAddStaticMeshDesc(Desc);
	UTEST_TRUE(TEXT("DescHandle valid"), DescHandle.IsValid());

	const FMassEntityHandle EntityA(1, 1);
	const FMassEntityHandle EntityB(2, 1);
	const FMassEntityHandle EntityC(3, 1);

	const TArray<float> FloatsA = { 1.0f, 2.0f, 3.0f, 4.0f };
	const TArray<float> FloatsB = { 5.0f, 6.0f, 7.0f, 8.0f };
	const TArray<float> FloatsC = { 9.0f, 10.0f, 11.0f, 12.0f };

	// Frame 1: add EntityA and EntityB with 4 custom floats each.
	RepSubsystem->BeginVisualChanges();
	{
		FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
		FMassLODSignificanceRange* Range = Infos[DescHandle.ToIndex()].GetLODSignificanceRange(0.5f);
		UTEST_NOT_NULL(TEXT("Range"), Range);
		Range->AddInstance(EntityA, FTransform(FVector(100.0, 0.0, 0.0)));
		Range->AddBatchedCustomDataFloats(FloatsA, {});
		Range->AddInstance(EntityB, FTransform(FVector(200.0, 0.0, 0.0)));
		Range->AddBatchedCustomDataFloats(FloatsB, {});
	}
	RepSubsystem->EndVisualChanges();

	// Frame 2: re-submit duplicate EntityA (index 0) + new EntityC (index 1), forcing swap-remove of index 0 with stride 4.
	RepSubsystem->BeginVisualChanges();
	FISMCSharedDataKey SharedKey;
	{
		FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
		FMassLODSignificanceRange* Range = Infos[DescHandle.ToIndex()].GetLODSignificanceRange(0.5f);
		UTEST_NOT_NULL(TEXT("Range"), Range);
		UTEST_FALSE(TEXT("Range has static mesh refs"), Range->StaticMeshRefs.IsEmpty());
		SharedKey = Range->StaticMeshRefs[0];
		Range->AddInstance(EntityA, FTransform(FVector(100.0, 0.0, 0.0)));
		Range->AddBatchedCustomDataFloats(FloatsA, {});
		Range->AddInstance(EntityC, FTransform(FVector(300.0, 0.0, 0.0)));
		Range->AddBatchedCustomDataFloats(FloatsC, {});
	}
	RepSubsystem->EndVisualChanges();

	UInstancedStaticMeshComponent* ISMC = SharedKey.ResolveObjectPtrEvenIfGarbage();
	UTEST_NOT_NULL(TEXT("ISMC"), ISMC);
	UTEST_EQUAL(TEXT("ISMC has 3 instances"), ISMC->GetInstanceCount(), 3);
	UTEST_EQUAL(TEXT("ISMC NumCustomDataFloats"), ISMC->NumCustomDataFloats, 4);
	UTEST_EQUAL(TEXT("PerInstanceSMCustomData length"), ISMC->PerInstanceSMCustomData.Num(), 12);

	// EntityC is the 3rd instance (index 2); verify all 4 custom floats survived swap-remove intact.
	UTEST_EQUAL(TEXT("EntityC custom float 0"), ISMC->PerInstanceSMCustomData[8], 9.0f);
	UTEST_EQUAL(TEXT("EntityC custom float 1"), ISMC->PerInstanceSMCustomData[9], 10.0f);
	UTEST_EQUAL(TEXT("EntityC custom float 2"), ISMC->PerInstanceSMCustomData[10], 11.0f);
	UTEST_EQUAL(TEXT("EntityC custom float 3"), ISMC->PerInstanceSMCustomData[11], 12.0f);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMassRepresentationSubInstanceIndexBatchingTest
	, "System.Mass.Representation.LegacyISM.SubInstanceIndexBatching"
	, EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)
bool FMassRepresentationSubInstanceIndexBatchingTest::RunTest(const FString& Parameters)
{
	using namespace UE::Mass::Representation::Private::LegacyISMTests;

	FScopedDisableMassEngineISMCVar ScopedCVar;
	if (!ScopedCVar.Initialize(*this))
	{
		return false;
	}

	UStaticMesh* CubeMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
	UTEST_NOT_NULL(TEXT("Cube mesh"), CubeMesh);

	FScopedMassRepresentationTestWorld TestWorld;
	if (!TestWorld.Initialize(*this))
	{
		return false;
	}

	UMassRepresentationSubsystem* RepSubsystem = TestWorld.World->GetSubsystem<UMassRepresentationSubsystem>();
	UTEST_NOT_NULL(TEXT("UMassRepresentationSubsystem"), RepSubsystem);

	const FStaticMeshInstanceVisualizationDesc Desc =
		MakeSingleMeshDesc(CubeMesh, UInstancedStaticMeshComponent::StaticClass(), /*bRequiresExternalInstanceIDTracking=*/false);
	const FStaticMeshInstanceVisualizationDescHandle DescHandle = RepSubsystem->FindOrAddStaticMeshDesc(Desc);
	UTEST_TRUE(TEXT("DescHandle valid"), DescHandle.IsValid());

	const FMassEntityHandle Entity(10, 1);
	const FMassEntityHandle EntityOther(11, 1);
	const FTransform T0(FVector(10.0, 0.0, 0.0));
	const FTransform T1(FVector(20.0, 0.0, 0.0));
	const FTransform T2(FVector(30.0, 0.0, 0.0));
	const FTransform TOther(FVector(40.0, 0.0, 0.0));

	// Frame 1: submit 3 sub-instances (0, 1, 2) for Entity and 1 non-zero sub-instance (1) for EntityOther.
	RepSubsystem->BeginVisualChanges();
	FISMCSharedDataKey SharedKey;
	{
		FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
		FMassInstancedStaticMeshInfo& Info = Infos[DescHandle.ToIndex()];
		const FMassLODSignificanceRange* Range = Info.GetLODSignificanceRange(0.5f);
		UTEST_NOT_NULL(TEXT("Range"), Range);
		UTEST_FALSE(TEXT("Range has static mesh refs"), Range->StaticMeshRefs.IsEmpty());
		SharedKey = Range->StaticMeshRefs[0];
		Info.AddBatchedTransform(Entity, T0, T0, 0.5f, -1.0f, 0u);
		Info.AddBatchedTransform(Entity, T1, T1, 0.5f, -1.0f, 1u);
		Info.AddBatchedTransform(Entity, T2, T2, 0.5f, -1.0f, 2u);
		Info.AddBatchedTransform(EntityOther, TOther, TOther, 0.5f, -1.0f, 1u);
	}
	RepSubsystem->EndVisualChanges();

	UInstancedStaticMeshComponent* ISMC = SharedKey.ResolveObjectPtrEvenIfGarbage();
	UTEST_NOT_NULL(TEXT("ISMC"), ISMC);
	UTEST_EQUAL(TEXT("Frame 1 renders 4 sub-instances"), ISMC->GetInstanceCount(), 4);

	// Frame 2: omit Entity SubInstanceIndex 1 -> auto-pruned from SubInstanceToPrimitiveIdMap.
	RepSubsystem->BeginVisualChanges();
	{
		FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
		FMassInstancedStaticMeshInfo& Info = Infos[DescHandle.ToIndex()];
		Info.AddBatchedTransform(Entity, T0, T0, 0.5f, -1.0f, 0u);
		Info.AddBatchedTransform(Entity, T2, T2, 0.5f, -1.0f, 2u);
		Info.AddBatchedTransform(EntityOther, TOther, TOther, 0.5f, -1.0f, 1u);
	}
	RepSubsystem->EndVisualChanges();

	UTEST_EQUAL(TEXT("Frame 2 prunes omitted sub-instance to 3"), ISMC->GetInstanceCount(), 3);
	bool bFoundT0 = false;
	bool bFoundT2 = false;
	bool bFoundTOther = false;
	for (int32 InstanceIndex = 0; InstanceIndex < ISMC->GetInstanceCount(); ++InstanceIndex)
	{
		FTransform ActualTransform;
		UTEST_TRUE(TEXT("GetInstanceTransform"), ISMC->GetInstanceTransform(InstanceIndex, ActualTransform, /*bWorldSpace=*/true));
		bFoundT0 |= ActualTransform.GetLocation().Equals(T0.GetLocation(), 0.1);
		bFoundT2 |= ActualTransform.GetLocation().Equals(T2.GetLocation(), 0.1);
		bFoundTOther |= ActualTransform.GetLocation().Equals(TOther.GetLocation(), 0.1);
	}
	UTEST_TRUE(TEXT("Entity SubInstanceIndex 0 survived"), bFoundT0);
	UTEST_TRUE(TEXT("Entity SubInstanceIndex 2 survived"), bFoundT2);
	UTEST_TRUE(TEXT("EntityOther SubInstanceIndex 1 survived"), bFoundTOther);

	// Frame 3: explicit RemoveInstance(Entity) with same-frame re-add distinguishes ProcessRemoves from unprocessed-bit pruning.
	// Entity's SubInstanceIndex 0 and 2 must both be removed and re-added, while EntityOther SubInstanceIndex 1 updates in place.
	int32 RemovedEvents = 0;
	int32 AddedEvents = 0;
	{
		const FDelegateHandle DelegateHandle = FInstancedStaticMeshDelegates::OnInstanceIndexUpdated.AddLambda(
			[ISMC, &RemovedEvents, &AddedEvents](
				UInstancedStaticMeshComponent* Component
				, const TArrayView<const FInstancedStaticMeshDelegates::FInstanceIndexUpdateData> IndexUpdates)
			{
				if (Component != ISMC)
				{
					return;
				}
				for (const FInstancedStaticMeshDelegates::FInstanceIndexUpdateData& Update : IndexUpdates)
				{
					if (Update.Type == FInstancedStaticMeshDelegates::EInstanceIndexUpdateType::Removed)
					{
						++RemovedEvents;
					}
					else if (Update.Type == FInstancedStaticMeshDelegates::EInstanceIndexUpdateType::Added)
					{
						++AddedEvents;
					}
				}
			});
		ON_SCOPE_EXIT
		{
			FInstancedStaticMeshDelegates::OnInstanceIndexUpdated.Remove(DelegateHandle);
		};

		RepSubsystem->BeginVisualChanges();
		{
			FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
			FMassInstancedStaticMeshInfo& Info = Infos[DescHandle.ToIndex()];
			Info.RemoveInstance(Entity, 0.5f);
			Info.AddBatchedTransform(Entity, T0, T0, 0.5f, -1.0f, 0u);
			Info.AddBatchedTransform(Entity, T2, T2, 0.5f, -1.0f, 2u);
			Info.AddBatchedTransform(EntityOther, TOther, TOther, 0.5f, -1.0f, 1u);
		}
		RepSubsystem->EndVisualChanges();
	}

	UTEST_EQUAL(TEXT("Frame 3 ProcessRemoves removed both Entity sub-instances only"), RemovedEvents, 2);
	UTEST_EQUAL(TEXT("Frame 3 re-added both Entity sub-instances while keeping EntityOther in place"), AddedEvents, 2);
	UTEST_EQUAL(TEXT("Frame 3 retains 3 total instances"), ISMC->GetInstanceCount(), 3);

	// Frame 4: explicit RemoveInstance clears all remaining sub-instances.
	RepSubsystem->BeginVisualChanges();
	{
		FMassInstancedStaticMeshInfoArrayView Infos = RepSubsystem->GetMutableInstancedStaticMeshInfos();
		FMassInstancedStaticMeshInfo& Info = Infos[DescHandle.ToIndex()];
		Info.RemoveInstance(Entity, 0.5f);
		Info.RemoveInstance(EntityOther, 0.5f);
	}
	RepSubsystem->EndVisualChanges();

	UTEST_EQUAL(TEXT("Frame 4 RemoveInstance removes all sub-instances"), ISMC->GetInstanceCount(), 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
