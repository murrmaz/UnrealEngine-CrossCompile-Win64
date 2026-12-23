// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Assets/AssetTypes.h"
#include "Bounded.h"
#include "Components/ComponentInterfaces.h"
#include "CoreGlobals.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "EntityTypes.h"
#include "ExecutionManager.h"
#include "MeshEntityComponent.h"
#include "MeshEntityComponentImpl.h"
#include "Misc/AutomationTest.h"
#include "Misc/ScopedCVar.h"
#include "SceneGraphMassCVarNames.h"
#include "StaticMeshCompiler.h"
#include "TransformEntityComponent.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "Engine/StaticMeshSourceData.h"
#include "StaticMeshEditorData.h"
#endif

#if WITH_AUTOMATION_WORKER && WITH_EDITOR

namespace FMeshComponentBoundsTests
{
	BEGIN_DEFINE_SPEC(FMeshComponentBoundsSpec, "SceneGraph.MeshComponent.Bounds", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		TUniquePtr<FEntityTestHelpers::FScopedAsyncStaticMeshCompilation> AsyncCompilation;
		TUniquePtr<FScopedCVar<int32>> WorldDetailModeCVar;
		TUniquePtr<FScopedCVar<bool>> MassRenderingCVar;
		UWorld* World = nullptr;
		UStaticMesh* Mesh = nullptr;
		verse::entity* Entity = nullptr;
		verse::mesh_component* MeshComponent = nullptr;

		/** A transient copy of the engine cube, so a test can change its build settings and rebuild it. */
		UStaticMesh* MakeRebuildableMesh()
		{
			UStaticMesh* Source = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Cube.Cube"));
			if (Source == nullptr)
			{
				return nullptr;
			}

			UStaticMesh* Copy = DuplicateObject<UStaticMesh>(Source, World, TEXT("SM_BoundsTestCube"));
			Copy->SetFlags(RF_Transient);
			FinishBuild(Copy);
			return Copy;
		}

		/** Starts the rebuild a build-setting edit triggers, without waiting for it. */
		static void StartRebuild(UStaticMesh* InMesh, const FVector& BuildScale)
		{
			InMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = BuildScale;
			InMesh->PostEditChange();
		}

		static void FinishBuild(UStaticMesh* InMesh)
		{
			InMesh->PostEditChange();
			FStaticMeshCompilingManager::Get().FinishCompilation({ InMesh });
		}

		/** An entity with a transform and a mesh_component drawing InMesh, initialized and added to the scene. */
		void MakeEntity(UStaticMesh* InMesh)
		{
			Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Entity, NAME_None, RF_Transient);
			MeshComponent = NewObject<verse::mesh_component>(Entity, NAME_None, RF_Transient);
			verse::mesh* MeshAsset = NewObject<verse::mesh>(MeshComponent, NAME_None, RF_Transient);
			MeshAsset->SetAssetPath(InMesh->GetPathName());
			MeshComponent->Mesh.Init(MeshAsset, MeshComponent);

			TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
			Components.Add(TransformComponent);
			Components.Add(MeshComponent);
			Entity->AddComponentsNative(Components);

			FEntityAutomationAccess::NotifyInitialize(Entity, World);
			FEntityAutomationAccess::NotifyAddedToScene(Entity, World);
		}

		void TickWorld(int32 NumFrames)
		{
			for (int32 Frame = 0; Frame < NumFrames; ++Frame)
			{
				// Tick functions run at most once per GFrameCounter, and the ExecutionManager and the end-of-frame render
				// proxy updates hang off the engine loop, which a test world never reaches.
				++GFrameCounter;
				World->Tick(LEVELTICK_All, 0.016f);
				FExecutionManager::Get().Execute();
				World->SendAllEndOfFrameUpdates();
			}
		}

		FBox GetLocalBox() const
		{
			FBoundedBox BoundedBox;
			MeshComponent->GetBoundedLocalBox(BoundedBox);
			return FBoundedBox::ToFBox(BoundedBox);
		}

		FBox GetGlobalBox() const
		{
			FBoundedBox BoundedBox;
			MeshComponent->GetBoundedGlobalBox(BoundedBox);
			return FBoundedBox::ToFBox(BoundedBox);
		}

		/** False, with an info line, when static mesh compilation stays synchronous so there is no rebuild in flight to observe. */
		bool CanObserveRebuildInFlight()
		{
			if (!AsyncCompilation->IsActive())
			{
				AddInfo(TEXT("Skipped: static mesh compilation cannot run asynchronously here"));
				return false;
			}
			return true;
		}
	END_DEFINE_SPEC(FMeshComponentBoundsSpec)

	void FMeshComponentBoundsSpec::Define()
	{
		BeforeEach([this]()
		{
			// These specs check the static mesh implementation, which a mesh_component only gets with Mass rendering off.
			MassRenderingCVar = MakeUnique<FScopedCVar<bool>>(UE::SceneGraphConfig::MassRenderingEnabledCVarName, false);
			// The specs below catch a rebuild in flight, which only exists while static mesh compilation is async.
			AsyncCompilation = MakeUnique<FEntityTestHelpers::FScopedAsyncStaticMeshCompilation>();
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
		});

		AfterEach([this]()
		{
			// A failed expectation returns early, possibly with a rebuild still in flight.
			if (Mesh != nullptr && Mesh->IsCompiling())
			{
				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
			}
			if (Entity != nullptr)
			{
				FEntityTestHelpers::RemoveTedsEntityData(Entity);
				FEntityAutomationAccess::Shutdown(Entity, World);
			}
			Entity = nullptr;
			MeshComponent = nullptr;
			Mesh = nullptr;
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();
			WorldDetailModeCVar.Reset();
			AsyncCompilation.Reset();
			MassRenderingCVar.Reset();
		});

		Describe("OutOfWorldFallback", [this]()
		{
			It("FollowsAMeshThatGrewWhileTheComponentWasInTheWorld", [this]()
			{
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FBox OriginalBox = GetLocalBox();

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				TickWorld(2);
				const FBox InWorldBox = GetLocalBox();
				ENTITY_TEST_TRUE(TEXT("The in-world bounds follow the grown mesh"), InWorldBox.GetExtent().X > OriginalBox.GetExtent().X * 1.5);

				// Disabling takes the implementation out of the world, so GetBoundedLocalBox answers from the cached fallback.
				MeshComponent->Disable();
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback matches the grown bounds"), GetLocalBox().Equals(InWorldBox, 1.0));
			});

			It("FollowsAMeshThatGrewWhenTheDetailModeCullsTheComponent", [this]()
			{
				WorldDetailModeCVar = MakeUnique<FScopedCVar<int32>>(TEXT("r.DetailMode"), 0);
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FBox OriginalBox = GetLocalBox();

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				TickWorld(2);
				const FBox InWorldBox = GetLocalBox();
				ENTITY_TEST_TRUE(TEXT("The in-world bounds follow the grown mesh"), InWorldBox.GetExtent().X > OriginalBox.GetExtent().X * 1.5);

				MeshComponent->SetDetailMode(Edetail_mode::Epic);
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback matches the grown bounds"), GetLocalBox().Equals(InWorldBox, 1.0));
			});

			It("FollowsAMeshThatGrewWhenTheComponentLeavesTheScene", [this]()
			{
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FBox OriginalBox = GetLocalBox();

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				TickWorld(2);
				const FBox InWorldBox = GetLocalBox();
				ENTITY_TEST_TRUE(TEXT("The in-world bounds follow the grown mesh"), InWorldBox.GetExtent().X > OriginalBox.GetExtent().X * 1.5);

				FEntityAutomationAccess::NotifyRemovingFromScene(Entity, World);
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback matches the grown bounds"), GetLocalBox().Equals(InWorldBox, 1.0));
			});

			It("KeepsTheLastBuiltBoundsWhenTheComponentIsDisabledWhileItsMeshCompiles", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FBox BuiltBox = GetLocalBox();

				StartRebuild(Mesh, FVector(2.0, 2.0, 2.0));
				ENTITY_TEST_TRUE(TEXT("The mesh is still compiling"), Mesh->IsCompiling());
				const IPrimitiveComponent* Primitive = MeshComponent->GetImplementationAs<FMeshEntityComponentImpl>();
				ENTITY_TEST_NOT_NULL(TEXT("The static implementation is a single render primitive"), Primitive);
				ENTITY_TEST_FALSE(TEXT("The rebuild took the render state out of the scene"), Primitive->IsRenderStateCreated());

				MeshComponent->Disable();
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback keeps the last built bounds"), GetLocalBox().Equals(BuiltBox, 1.0));
			});

			It("AnswersFromTheFallbackInsteadOfTheRenderStateWhileTheMeshCompiles", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FBox BuiltBox = GetLocalBox();

				StartRebuild(Mesh, FVector(2.0, 2.0, 2.0));
				ENTITY_TEST_TRUE(TEXT("The mesh is still compiling"), Mesh->IsCompiling());
				const IPrimitiveComponent* Primitive = MeshComponent->GetImplementationAs<FMeshEntityComponentImpl>();
				ENTITY_TEST_NOT_NULL(TEXT("The static implementation is a single render primitive"), Primitive);
				ENTITY_TEST_FALSE(TEXT("The rebuild took the render state out of the scene"), Primitive->IsRenderStateCreated());

				// The query answers with the bounds the mesh was last built with.
				ENTITY_TEST_TRUE(TEXT("The in-world query answers with the last built bounds while the mesh compiles"), GetLocalBox().Equals(BuiltBox, 1.0));
			});

			It("AgreesBetweenLocalAndGlobalBoundsWhileAMeshRebuiltInTheWorldCompilesAgain", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FBox OriginalBox = GetLocalBox();

				// The first rebuild completes while the component is in the world.
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				TickWorld(2);
				const FBox GrownBox = GetLocalBox();
				ENTITY_TEST_TRUE(TEXT("The in-world bounds follow the grown mesh"), GrownBox.GetExtent().X > OriginalBox.GetExtent().X * 1.5);

				StartRebuild(Mesh, FVector(3.0, 3.0, 3.0));
				ENTITY_TEST_TRUE(TEXT("The mesh is compiling again"), Mesh->IsCompiling());
				ENTITY_TEST_TRUE(TEXT("The local bounds are the last built ones"), GetLocalBox().Equals(GrownBox, 1.0));
				ENTITY_TEST_TRUE(TEXT("The global bounds agree with the local ones at an identity transform"), GetGlobalBox().Equals(GetLocalBox(), 1.0));

				MeshComponent->Disable();
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback keeps the last built bounds"), GetLocalBox().Equals(GrownBox, 1.0));
			});
		});

		Describe("RenderOffset", [this]()
		{
			It("LeavesTheGlobalBoundsAtTheTransform", [this]()
			{
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				const FMeshEntityComponentImpl* Impl = MeshComponent->GetImplementationAs<FMeshEntityComponentImpl>();
				ENTITY_TEST_NOT_NULL(TEXT("The static implementation is a single render primitive"), Impl);
				const IPrimitiveComponent* Primitive = Impl;
				verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
				ENTITY_TEST_NOT_NULL(TEXT("The entity has a transform"), TransformComponent);
				const FBox SimulatedBox = GetGlobalBox();
				ENTITY_TEST_TRUE(TEXT("The render state's bounds start where the transform is"), Primitive->GetBounds().GetBox().Equals(SimulatedBox, 1.0));

				FEntityTestHelpers::FScopedRenderOffsetHandler Handler(*World);
				Handler.Drawn = TransformComponent;
				Handler.Simulated = TransformComponent->GetGlobalFTransform();
				Handler.Offset = FVector(300.0, 0.0, 0.0);
				TransformComponent->SignalRenderTransformChanged();
				TickWorld(1);

				ENTITY_TEST_TRUE(TEXT("The mesh is drawn where the handler says"), MeshComponent->GetRenderTransform().GetLocation().Equals(Handler.Simulated.GetLocation() + Handler.Offset));
				ENTITY_TEST_TRUE(TEXT("The render state's bounds moved there, on the transform's signal alone"), Primitive->GetBounds().GetBox().Equals(SimulatedBox.ShiftBy(Handler.Offset), 1.0));
				ENTITY_TEST_TRUE(TEXT("The global bounds stay where the transform is"), GetGlobalBox().Equals(SimulatedBox, 1.0));

				Handler.Drawn = nullptr;
				TransformComponent->SignalRenderTransformChanged();
				TickWorld(1);

				ENTITY_TEST_TRUE(TEXT("The render state's bounds are back where the transform is, on the transform's signal alone"), Primitive->GetBounds().GetBox().Equals(SimulatedBox, 1.0));
			});

			It("KeepsARenderTransformOverride", [this]()
			{
				Mesh = MakeRebuildableMesh();
				ENTITY_TEST_NOT_NULL(TEXT("Mesh created"), Mesh);
				MakeEntity(Mesh);
				TickWorld(1);
				verse::transform_component* TransformComponent = Entity->GetComponentByType<verse::transform_component>();
				ENTITY_TEST_NOT_NULL(TEXT("The entity has a transform"), TransformComponent);

				const FTransform Override(FVector(0.0, 1000.0, 0.0));
				MeshComponent->SetRenderTransformOverride(Override);
				FEntityTestHelpers::FScopedRenderOffsetHandler Handler(*World);
				Handler.Drawn = TransformComponent;
				Handler.Simulated = TransformComponent->GetGlobalFTransform();
				Handler.Offset = FVector(300.0, 0.0, 0.0);

				ENTITY_TEST_TRUE(TEXT("The mesh is drawn where the override says, not where the handler draws the entity"), MeshComponent->GetRenderTransform().GetLocation().Equals(Override.GetLocation()));
			});
		});
	}
}

#endif // WITH_AUTOMATION_WORKER && WITH_EDITOR
