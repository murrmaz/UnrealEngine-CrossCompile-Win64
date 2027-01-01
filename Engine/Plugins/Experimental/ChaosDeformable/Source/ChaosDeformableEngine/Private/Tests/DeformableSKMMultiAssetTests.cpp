// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "ChaosDeformable/DeformableAsset.h"
#include "ChaosDeformable/DeformableComponentAdapter.h"
#include "ChaosDeformable/DeformableSKMClothingAsset.h"
#include "ChaosDeformable/DeformableSKMClothingSimulation.h"
#include "ChaosDeformableBase/DeformableSKMClothingAssetBase.h"
#include "ClothingAssetBase.h"
#include "ClothingSimulationInstance.h"
#include "ClothingSimulationInterface.h"
#include "ClothingSystemRuntimeTypes.h"
#include "Components/SkeletalMeshComponent.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Engine/SkeletalMesh.h"
#include "GameFramework/Actor.h"
#include "Misc/ScopeExit.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "SkinnedMeshComponentScopes.h"
#include "Tests/DeformableEngineTestUtils.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"

// A skeletal mesh section bound to one Clothing Data that carries one or several deformable asset models: the SKM bridge simulates every asset
// model in one proxy and solver, recomposing them into the section's single simulation group in bind order.
namespace UE::Chaos::Deformable::Private::SKMMultiAssetTests
{
	using namespace UE::Chaos::Deformable::Private::EngineTestUtils;
	using UE::Chaos::Deformable::FSKMDeformableSimulation;
	using UE::Chaos::Deformable::IDeformableComponentAdapter;

	constexpr float PieceSeparation = 200.f;
	constexpr int32 NumSimulatedFrames = 30;
	constexpr float MinExpectedMove = 10.f;

	/** Append an asset model for Asset; AssetModels has no public adder, the details panel edits the array through reflection too. */
	bool AddAssetModel(FAutomationTestBase& Test, UDeformableSKMClothingAssetBase& ClothingAsset, const UDeformableAsset* Asset)
	{
		FArrayProperty* const Property = FindFProperty<FArrayProperty>(UDeformableSKMClothingAssetBase::StaticClass(), FName("AssetModels"));
		if (!Test.TestNotNull(TEXT("AssetModels property"), Property))
		{
			return false;
		}
		FScriptArrayHelper Helper(Property, Property->ContainerPtrToValuePtr<void>(&ClothingAsset));
		const int32 Index = Helper.AddValue();
		reinterpret_cast<FDeformableSKMClothingAssetModel*>(Helper.GetRawPtr(Index))->Asset = Asset;
		ClothingAsset.OnAssetChanged(/*bReregisterComponents =*/ false, /*bForceInvalidate =*/ true);  // Resolves the new entry's model index
		return Test.TestTrue(TEXT("The added asset model resolves its simulation model"), ClothingAsset.GetSimulationModelIndex(Index) != INDEX_NONE);
	}

	/** Bind the clothing data to LOD0 section 0 the way the Persona section clothing picker does, the rebuild restores it from the section user data. */
	bool BindToFirstSection(FAutomationTestBase& Test, USkeletalMesh& Mesh, UDeformableSKMClothingAsset& ClothingAsset)
	{
		FSkeletalMeshEngineData& EngineData = Mesh.GetPartial<FSkeletalMeshEngineData>();
		EngineData.AddClothingAsset(&ClothingAsset);
		{
			FScopedSkeletalMeshPostEditChange ScopedPostEditChange(&Mesh);
			// Through the base interface, the clothing data keeps its overrides protected
			if (!Test.TestTrue(TEXT("Clothing data binds to LOD0 section 0"), static_cast<UClothingAssetBase&>(ClothingAsset).BindToSkeletalMesh(&Mesh, 0, 0, 0)))
			{
				return false;
			}
			FSkeletalMeshLODModel& LODModel = Mesh.GetImportedModel()->LODModels[0];
			FSkelMeshSourceSectionUserData& SectionUserData = LODModel.UserSectionsData.FindOrAdd(LODModel.Sections[0].OriginalDataSectionIndex);
			SectionUserData.CorrespondClothAssetIndex = (int16)EngineData.GetMeshClothingAssets().Find(&ClothingAsset);
			SectionUserData.ClothingData.AssetGuid = ClothingAsset.GetAssetGuid();
			SectionUserData.ClothingData.AssetLodIndex = 0;
		}
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ &Mesh });
		return Test.TestTrue(TEXT("The mesh has active clothing at LOD0"), Mesh.HasActiveClothingAssetsForLOD(0));
	}

	/** Simulate NumAssetModels cloth grids as the asset models of one Clothing Data on a SkeletalCube section, checking the roster, groups and fall. */
	bool RunSKMSimulation(FAutomationTestBase& Test, int32 NumAssetModels)
	{
		FDeformableTestScene Scene;
		if (!Scene.CreateWorld(Test))
		{
			return false;
		}
		TArray<UDeformableAsset*> Assets;
		for (int32 AssetIndex = 0; AssetIndex < NumAssetModels; ++AssetIndex)
		{
			FClothGridParams Piece;
			Piece.Origin = FVector3f((float)AssetIndex * PieceSeparation, 0.f, 0.f);
			UDeformableAsset* const Asset = Scene.AddAsset(Test, { Piece });
			if (!Asset)
			{
				return false;
			}
			Assets.Add(Asset);
		}
		const USkeletalMesh* const SourceMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
		if (!Test.TestNotNull(TEXT("SkeletalCube"), SourceMesh))
		{
			return false;
		}

		// Transient copy, binding rebuilds the target mesh
		const TStrongObjectPtr<USkeletalMesh> Mesh(DuplicateObject<USkeletalMesh>(SourceMesh, GetTransientPackage()));
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh.Get() });
		UDeformableSKMClothingAsset* const ClothingAsset = NewObject<UDeformableSKMClothingAsset>(Mesh.Get(), FName("MultiAssetClothingData"));
		ClothingAsset->SetAsset(Assets[0]);
		for (int32 AssetIndex = 1; AssetIndex < NumAssetModels; ++AssetIndex)
		{
			if (!AddAssetModel(Test, *ClothingAsset, Assets[AssetIndex]))
			{
				return false;
			}
		}
		if (!Test.TestEqual(TEXT("Clothing data asset models"), ClothingAsset->GetNumAssetModels(), NumAssetModels) || !BindToFirstSection(Test, *Mesh, *ClothingAsset))
		{
			return false;
		}

		// The component only creates its clothing simulations in a world that simulates physics
		Scene.GetWorld()->bShouldSimulatePhysics = true;
		AActor* const Owner = Scene.GetWorld()->SpawnActor<AActor>();
		if (!Test.TestNotNull(TEXT("Owner actor"), Owner))
		{
			return false;
		}
		USkeletalMeshComponent* const Component = NewObject<USkeletalMeshComponent>(Owner);
		Component->SetSkeletalMeshAsset(Mesh.Get());
		Component->bWaitForParallelClothTask = true;  // Required by GetCurrentClothingData_GameThread
		Component->VisibilityBasedAnimTickOption = EVisibilityBasedAnimTickOption::AlwaysTickPoseAndRefreshBones;  // Nothing renders the test world
		Owner->SetRootComponent(Component);
		Component->RegisterComponent();
		ON_SCOPE_EXIT
		{
			if (Component->IsRegistered())
			{
				Component->UnregisterComponent();  // Before the scene destroys the world
			}
		};

		const TArray<FClothingSimulationInstance>& Instances = Component->GetClothingSimulationInstances();
		if (!Test.TestEqual(TEXT("One clothing simulation instance"), Instances.Num(), 1)
			|| !Test.TestTrue(TEXT("The instance uses the deformable SKM factory"), Instances[0].GetClothingSimulationFactory() && Instances[0].GetClothingSimulationFactory()->IsA<UDeformableSKMClothingSimulationFactory>())
			|| !Test.TestNotNull(TEXT("Clothing simulation"), Instances[0].GetClothingSimulation()))
		{
			return false;
		}
		const IClothingSimulationInterface& Simulation = *Instances[0].GetClothingSimulation();
		const IDeformableComponentAdapter& Adapter = static_cast<const FSKMDeformableSimulation&>(Simulation);

		const TArray<const UDeformableAsset*> Roster = Adapter.GetAssets();
		bool bRosterHasAllAssets = Roster.Num() == NumAssetModels;
		for (const UDeformableAsset* const Asset : Assets)
		{
			bRosterHasAllAssets &= Roster.Contains(Asset);
		}
		Test.TestTrue(FString::Printf(TEXT("The roster holds every asset (%d entries)"), Roster.Num()), bRosterHasAllAssets);
		Test.TestTrue(TEXT("The solver settings come from the first asset model"), Adapter.GetSolverConfigAsset() == Assets[0]);
		Test.TestEqual(TEXT("Every asset model simulates in the one proxy"), Simulation.GetNumCloths(), NumAssetModels);

		TArray<IDeformableComponentAdapter::FSimulationGroupDescriptor> Groups;
		Adapter.GatherSimulationGroups(Groups);
		if (Test.TestEqual(TEXT("One simulation group for the section"), Groups.Num(), 1))
		{
			const TArray<TPair<const UDeformableAsset*, int32>>& Models = Groups[0].AssetModels;
			bool bInBindOrder = Models.Num() == NumAssetModels;
			for (int32 ModelIndex = 0; bInBindOrder && ModelIndex < NumAssetModels; ++ModelIndex)
			{
				bInBindOrder = Models[ModelIndex].Key == Assets[ModelIndex];
			}
			Test.TestTrue(TEXT("The group recomposes the asset models in bind order"), bInBindOrder);
		}

		auto TickAndGetPositions = [&Scene, Component](int32 NumFrames)
			{
				for (int32 Frame = 0; Frame < NumFrames; ++Frame)
				{
					Scene.Tick(1);
					Component->WaitForExistingParallelClothSimulation_GameThread();
				}
				const TMap<int32, FClothSimulData>& Data = Component->GetCurrentClothingData_GameThread();
				return Data.Num() == 1 ? TArray<FVector3f>(Data.CreateConstIterator().Value().Positions) : TArray<FVector3f>();
			};

		const TArray<FVector3f> Start = TickAndGetPositions(1);
		const TArray<FVector3f> End = TickAndGetPositions(NumSimulatedFrames);
		if (!Test.TestEqual(TEXT("Simulation data positions are the asset models concatenated"), Start.Num(), NumAssetModels * NumParticles)
			|| !Test.TestEqual(TEXT("Same position count after the simulated frames"), End.Num(), Start.Num()))
		{
			return false;
		}
		Test.TestTrue(TEXT("Positions are finite after the simulated frames"), ArePositionsFinite(End));
		const TConstArrayView<FVector3f> StartView(Start);
		const TConstArrayView<FVector3f> EndView(End);
		for (int32 ModelIndex = 0; ModelIndex < NumAssetModels; ++ModelIndex)
		{
			const FVector3f StartCentroid = GetPositionsCentroid(StartView.Mid(ModelIndex * NumParticles, NumParticles));
			const FVector3f EndCentroid = GetPositionsCentroid(EndView.Mid(ModelIndex * NumParticles, NumParticles));
			const float Move = (EndCentroid - StartCentroid).Size();
			// The simulation data is in the reference bone space, so the fall is measured as a distance instead of along z
			Test.AddInfo(FString::Printf(TEXT("Asset model %d centroid (%.1f, %.1f, %.1f) -> (%.1f, %.1f, %.1f)"), ModelIndex,
				StartCentroid.X, StartCentroid.Y, StartCentroid.Z, EndCentroid.X, EndCentroid.Y, EndCentroid.Z));
			Test.TestTrue(FString::Printf(TEXT("Asset model %d falls (centroid moves %.1f cm over %d frames, expected > %.0f cm)"),
				ModelIndex, Move, NumSimulatedFrames, MinExpectedMove), Move > MinExpectedMove);
		}
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDeformableSKMOneAssetModelTest, "ChaosDeformable.Component.SKM.MultiAsset.OneAssetModelBaseline",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FDeformableSKMOneAssetModelTest::RunTest(const FString& Parameters)
{
	return UE::Chaos::Deformable::Private::SKMMultiAssetTests::RunSKMSimulation(*this, 1);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FDeformableSKMTwoAssetModelsOneSectionTest, "ChaosDeformable.Component.SKM.MultiAsset.TwoAssetModelsOneSection",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FDeformableSKMTwoAssetModelsOneSectionTest::RunTest(const FString& Parameters)
{
	return UE::Chaos::Deformable::Private::SKMMultiAssetTests::RunSKMSimulation(*this, 2);
}

#endif  // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
