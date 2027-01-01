// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshEntityDeformerHostTests.h"

#include "Assets/AssetTypes.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "EntityTypes.h"
#include "MeshEntityComponent.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopedCVar.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedMeshTestUtils.h"
#include "TransformEntityComponent.h"
#include "UObject/UObjectGlobals.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshEntityDeformerHostTests)

#if WITH_AUTOMATION_WORKER && WITH_EDITOR

// A skinned mesh_component runs the default deformer of its mesh when SceneGraph.Mesh.MeshDeformers is set.
// Without a renderer no mesh object is created, so the tests check the instance the host creates and releases.
namespace FMeshEntityDeformerHostTests
{
	BEGIN_DEFINE_SPEC(FMeshEntityDeformerHostSpec, "SceneGraph.MeshComponent.DeformerHost", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		TUniquePtr<FScopedCVar<bool>> MeshDeformersCVar;
		UWorld* World = nullptr;
		USkeletalMesh* SkeletalMesh = nullptr;
		UMeshDeformer* PreviousDefaultDeformer = nullptr;
		UMeshEntityDeformerHostTestDeformer* Deformer = nullptr;
		verse::entity* Entity = nullptr;
		verse::mesh_component* MeshComponent = nullptr;

		// An entity with a transform and a mesh_component drawing the skeletal cube, initialized and added to the scene.
		void MakeEntity(bool bMeshDeformers)
		{
			MeshDeformersCVar = MakeUnique<FScopedCVar<bool>>(TEXT("SceneGraph.Mesh.MeshDeformers"), bMeshDeformers);

			Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Entity, NAME_None, RF_Transient);
			MeshComponent = NewObject<verse::mesh_component>(Entity, NAME_None, RF_Transient);
			verse::mesh* MeshAsset = NewObject<verse::mesh>(MeshComponent, NAME_None, RF_Transient);
			MeshAsset->SetAssetPath(SkeletalMesh->GetPathName());
			MeshComponent->Mesh.Init(MeshAsset, MeshComponent);

			TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
			Components.Add(TransformComponent);
			Components.Add(MeshComponent);
			Entity->AddComponentsNative(Components);

			FEntityAutomationAccess::NotifyInitialize(Entity, World);
			FEntityAutomationAccess::NotifyAddedToScene(Entity, World);
		}

		// The instance the mesh_component runs at LOD 0, read through the skinned test utils.
		UMeshDeformerInstance* GetHostInstance() const
		{
			return MeshComponent ? UE::EntitySkeletalAnimation::FSkinnedMeshTestUtils::GetMeshDeformerInstanceForLOD(*MeshComponent, 0) : nullptr;
		}
	END_DEFINE_SPEC(FMeshEntityDeformerHostSpec)

	void FMeshEntityDeformerHostSpec::Define()
	{
		BeforeEach([this]()
		{
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
			SkeletalMesh = LoadObject<USkeletalMesh>(nullptr, TEXT("/Engine/EngineMeshes/SkeletalCube.SkeletalCube"));
			if (SkeletalMesh)
			{
				Deformer = NewObject<UMeshEntityDeformerHostTestDeformer>(GetTransientPackage(), NAME_None, RF_Transient);
				FSkeletalMeshEngineData& MeshEngineData = SkeletalMesh->GetPartial<FSkeletalMeshEngineData>();
				PreviousDefaultDeformer = MeshEngineData.GetDefaultMeshDeformer();
				MeshEngineData.SetDefaultMeshDeformer(Deformer);
			}
		});

		AfterEach([this]()
		{
			if (Entity != nullptr)
			{
				FEntityTestHelpers::RemoveTedsEntityData(Entity);
				FEntityAutomationAccess::Shutdown(Entity, World);
			}
			if (SkeletalMesh != nullptr)
			{
				SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetDefaultMeshDeformer(PreviousDefaultDeformer);
			}
			Entity = nullptr;
			MeshComponent = nullptr;
			Deformer = nullptr;
			PreviousDefaultDeformer = nullptr;
			SkeletalMesh = nullptr;
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();
			MeshDeformersCVar.Reset();
		});

		It("CreatesNoInstanceWhenTheCVarIsOff", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("Skeletal cube loaded"), SkeletalMesh);
			MakeEntity(false);
			ENTITY_TEST_EQUAL(TEXT("The deformer is not asked for an instance"), 0, Deformer->NumCreateInstanceCalls);
			ENTITY_TEST_NULL(TEXT("The host runs no instance"), GetHostInstance());
		});

		It("CreatesTheDefaultDeformerInstanceOnTheMeshComponent", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("Skeletal cube loaded"), SkeletalMesh);
			MakeEntity(true);
			ENTITY_TEST_EQUAL(TEXT("One instance is created"), 1, Deformer->NumCreateInstanceCalls);
			ENTITY_TEST_TRUE(TEXT("The mesh_component hosts it"), Deformer->LastHost == MeshComponent);
			ENTITY_TEST_TRUE(TEXT("The host runs it at LOD 0"), GetHostInstance() == Deformer->LastInstance);
		});

		It("CreatesNoInstanceForAMeshWithoutADefaultDeformer", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("Skeletal cube loaded"), SkeletalMesh);
			SkeletalMesh->GetPartial<FSkeletalMeshEngineData>().SetDefaultMeshDeformer(nullptr);
			MakeEntity(true);
			ENTITY_TEST_EQUAL(TEXT("The deformer is not asked for an instance"), 0, Deformer->NumCreateInstanceCalls);
			ENTITY_TEST_NULL(TEXT("The host runs no instance"), GetHostInstance());
		});

		It("ReleasesTheInstanceWhenRemovedFromTheScene", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("Skeletal cube loaded"), SkeletalMesh);
			MakeEntity(true);
			UMeshEntityDeformerHostTestInstance* Instance = Deformer->LastInstance;
			ENTITY_TEST_NOT_NULL(TEXT("An instance is created"), Instance);

			// Counted from here, as render state changes before the removal can also release them.
			const int32 NumReleasesBeforeRemoval = Instance->NumReleaseResourcesCalls;
			FEntityAutomationAccess::NotifyRemovingFromScene(Entity, World);
			ENTITY_TEST_TRUE(TEXT("Its resources are released"), Instance->NumReleaseResourcesCalls > NumReleasesBeforeRemoval);
			ENTITY_TEST_NULL(TEXT("The host runs no instance"), GetHostInstance());
		});
	}
}

#endif // WITH_AUTOMATION_WORKER && WITH_EDITOR
