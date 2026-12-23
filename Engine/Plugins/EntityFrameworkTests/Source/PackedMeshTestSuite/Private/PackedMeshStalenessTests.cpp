// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// =========================================================================================================================================================================================================================
// Packed mesh staleness - Test Suite (SceneGraph.PackedMesh.Staleness)
//
// What happens when part static meshes change (materials, slots, bounds, collision, builds) after bake.
// Fixture: Game test world, FPackedMeshBuilder bakes slotted meshes, then the part meshes are edited.
//
// Tests (55):
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | Group | Test                                                                                                              | What it verifies                                          | World     | Packed mesh        |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 1     | Baseline.LeavesMeshDefaultsLiveWhileTheVerseSnapshotIncludesThem                                                  | Fresh bake -> defaults not overrides, kept in snapshot    | Game      | Builder, transient |
// | 1     | Baseline.RendersTheBakedMaterialOnEverySlot                                                                       | Fresh bake in scene -> 3 slots render baked materials     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 2     | CollisionChanged.RebuildsTheBodiesWhenTheBodySetupChanges                                                         | Box added to part body setup -> bodies hit at new box     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 3     | MeshNoLongerResolves.SkipsTheBatchWithoutCrashing                                                                 | Batch mesh nulled -> state exists, no proxy, no crash     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 4     | StaleVerseOverride.ResolvesNoSlotForAnOverrideOnAMaterialThePartNoLongerUses                                      | M_Bark override, default -> Snow: Snow drawn, bake kept   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 5     | CompilingAtRegistration.ShowsTheBatchOnceItsMeshHasCompiled                                                       | Part rebuilding at add -> no proxy, then proxy+bodies     | Game      | Builder, transient |
// | 5     | CompilingAtRegistration.KeepsThePartBoundsLockedUntilItsBuildCompletesOnTheGameThread                             | Async part rebuild, batch off -> bounds locked till read  | Game      | Builder, transient |
// | 5     | CompilingAtRegistration.AddsABatchWhosePartCompletesItsBuildWhileTheBatchIsAdded                                  | Slot swap+rescale mid-add -> override, bounds follow      | Game      | Builder, transient |
// | 5     | CompilingAtRegistration.AddsAnInitializedBatchWhosePartCompletesItsBuildWhileTheBatchIsAdded                      | Part rebuild during add -> override paints Leaves slot    | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 6     | ObjectCache.RegistersEachBatchAsADependentOfItsPartMesh                                                           | Batch in scene -> 1 cache dependent; 0 after shutdown     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 7     | DefaultMaterialReassigned.RendersTheNewDefaultAndLeavesTheVerseSnapshotUntouched                                  | Slot 0 default -> Snow: renders Snow, snapshot unchanged  | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 8     | SlotsReordered.FollowsTheLiveSlotOrderWhenNoSlotIsOverridden                                                      | Slots 0/1 swapped, no override -> each slot renders own   | Game      | Builder, transient |
// | 8     | SlotsReordered.KeepsAnExplicitOverrideOnTheSlotOfThatNameAfterTheSlotsAreReordered                                | Slots swapped -> Leaves override stays on Leaves slot     | Game      | Builder, transient |
// | 8     | SlotsReordered.IgnoresASlotRename                                                                                 | Slot 0 renamed -> rendering and snapshot unchanged        | Game      | Builder, transient |
// | 8     | SlotsReordered.KeepsAnOverrideOnARenamedSlot                                                                      | Overridden slot renamed -> override kept via slot index   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 9     | SlotCountChanged.RendersAnAppendedSlotWithTheLiveDefaultAndCannotOverrideIt                                       | 4th slot appended -> live default, warns, no override     | Game      | Builder, transient |
// | 9     | SlotCountChanged.LeavesADanglingTableEntryWhenASlotIsRemoved                                                      | Slot removed -> table keeps 3 entries, 2 slots render     | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 10    | SourceDigest.IsRecordedAtBakeAndMatchesTheLiveMesh                                                                | Fresh bake -> digest set and matches mesh, not stale      | Game      | Builder, transient |
// | 10    | SourceDigest.IsRecordedEvenWhenThePartWasStillCompilingAtBake                                                     | Part compiling at bake -> waits, digest+bounds finished   | Game      | Builder, transient |
// | 10    | SourceDigest.ReportsABatchWhoseDefaultMaterialChanged                                                             | Slot 0 default -> Snow: batch stale, 1 validation warn    | Game      | Builder, transient |
// | 10    | SourceDigest.ReportsABatchWhoseGeometryChanged                                                                    | Part rescaled 2x after bake -> batch reported stale       | Game      | Builder, transient |
// | 10    | SourceDigest.RefreshFromPartsClearsTheReportAndFollowsTheParts                                                    | Material+scale change, refresh -> not stale, all synced   | Game      | Builder, transient |
// | 10    | SourceDigest.RefreshFromPartsKeepsAnExplicitOverrideOnItsSlotName                                                 | Slots swapped, refresh -> override moves with Leaves      | Game      | Builder, transient |
// | 10    | SourceDigest.DoesNotReportABatchStaleWhenOnlyTheDerivedDataKeyChanges                                             | Only DDC key changed -> digest equal, not stale           | Game      | Builder, transient |
// | 10    | SourceDigest.KeepsAnOverrideOnTheLeavesSlotAfterARefreshShiftsItsPosition                                         | Refresh shifts Leaves unique index -> override kept       | Game      | Builder, transient |
// | 10    | SourceDigest.PreservesABatchsOverrideAcrossARefreshWhileItsMeshWasTemporarilyNull                                 | Refresh while batch mesh null -> override survives        | Game      | Builder, transient |
// | 10    | SourceDigest.ReportsAStaleBatchThroughIsDataValidEvenWhileThePartIsStillCompiling                                 | Stale + part compiling -> IsDataValid still warns once    | Game      | Builder, transient |
// | 10    | SourceDigest.ReportsAMissingBatchMeshThroughIsDataValid                                                           | Batch mesh nulled -> IsDataValid warns once               | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 11    | BoundsChanged.FollowsTheLiveMeshBoundsWhileTheAssetKeepsTheBakedBox                                               | Part rescaled 2x -> live bounds grow, baked box kept      | Game      | Builder, transient |
// | 11    | BoundsChanged.KeepsTheFallbackBoundsOfAComponentDisabledAfterItsPartGrewInTheWorld                                | Part rescaled 2x in world, disable -> fallback is grown   | Game      | Builder, transient |
// | 11    | BoundsChanged.KeepsTheFallbackBoundsOfAComponentDisabledAfterARefreshFromParts                                    | Part rescaled, refresh, disable -> fallback is grown      | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 12    | SlotResolution.KeepsEachOverrideOnItsOwnSlotWhenTwoSlotsShareAName                                                | Two slots named Wood -> override stays on slot 1          | Game      | Builder, transient |
// | 12    | SlotResolution.KeepsEachOverrideOnItsOwnSlotWhenSlotNamesAreNone                                                  | All slot names None -> override stays on slot 1           | Game      | Builder, transient |
// | 12    | SlotResolution.DoesNotHandASlotByPositionTheOverrideAnotherSlotClaimsByName                                       | Wood to slot 1, slot 0 renamed -> override on Wood only   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 13    | SameNamedMaterialsAcrossParts.KeepsASurvivingMaterialsSlotNameAndOverrideWhenASameNamedMaterialElsewhereIsRemoved | Same-named A removed, refresh -> B keeps name+override    | Game      | Builder, transient |
// | 13    | SameNamedMaterialsAcrossParts.DoesNotHandANewMaterialTheNameFreedByARemovedMaterialInTheSameRefresh               | A replaced by C, refresh -> C gets fresh name, no leak    | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 14    | RenderStateDuringCompile.TakesAMaterialChangeOnABatchWhosePartIsCompiling                                         | Material override while part compiles -> applied after    | Game      | Builder, transient |
// | 14    | RenderStateDuringCompile.TakesAnAppearanceChangeOnABatchWhosePartIsCompiling                                      | Custom depth set while part compiles -> applied after     | Game      | Builder, transient |
// | 14    | RenderStateDuringCompile.TakesAnAppearanceChangeOnAStaticMeshComponentWhoseMeshIsCompiling                        | Custom depth on plain static mesh, mesh compiling -> ok   | Game      | N/A                |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 15    | PhysicsDeferral.GivesABatchWhosePartCompilesAtRegistrationItsBodiesOnADedicatedServer                             | DS, part compiling at add -> no state, bodies after       | Game (DS) | Builder, transient |
// | 15    | PhysicsDeferral.PutsTheBodiesAtTheNewPoseWhenTheEntityMovedWhileThePartCompiled                                   | Entity moved while part compiles -> bodies at new pose    | Game      | Builder, transient |
// | 15    | PhysicsDeferral.HonoursQueryCollisionTurnedOffWhileThePartCompiled                                                | Queryable off while part compiles -> not hit after        | Game      | Builder, transient |
// | 15    | PhysicsDeferral.HonoursQueryCollisionTurnedOnWhileThePartCompiled                                                 | Queryable on while part compiles -> hit after             | Game      | Builder, transient |
// | 15    | PhysicsDeferral.CreatesTheBodiesOfADeferredBatchWhosePartCompletesItsBuildWhileTheComponentEntersThePhysicsScene  | Part build completes mid-add -> deferred batch collides   | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 16    | SynchronousBuild.RefreshesTheSlotMaterialsAfterASynchronousBuild                                                  | Slots swapped, sync Build -> override follows Leaves      | Game      | Builder, transient |
// | 16    | SynchronousBuild.RebuildsTheBodiesAfterASynchronousBuild                                                          | Box added to body setup, sync Build -> new box hit        | Game      | Builder, transient |
// | 16    | SynchronousBuild.RefreshesTheComponentBoundsAfterASynchronousBuild                                                | Part rescaled 2x, sync Build -> batch+entity bounds grow  | Game      | Builder, transient |
// | 16    | SynchronousBuild.RefreshesTheBoundsOfADisabledComponentAfterASynchronousBuild                                     | Disabled, part rescaled, sync Build -> bounds follow      | Game      | Builder, transient |
// | 16    | SynchronousBuild.StopsListeningToAPartMarkedAsGarbageWhenTheBatchIsDestroyed                                      | Disabled, part garbage, entity shut down -> no listener   | Game      | Builder, transient |
// | 16    | SynchronousBuild.RebuildsTheBodiesOfAComponentGatedOutOfRenderingAfterASynchronousBuild                           | Render-gated, box added, sync Build -> bodies hit new box | Game      | Builder, transient |
// | 16    | SynchronousBuild.RefreshesTheComponentBoundsOfABatchGatedOutByItsOwnDetailModeAfterASynchronousBuild              | Batch own detail gate, rescaled, sync Build -> grows      | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 17    | Warnings.LogsTheSlotCountWarningOncePerPackedMeshAndBatchNotPerComponent                                          | Slot appended, 2 entities share asset -> 1 warning        | Game      | Builder, transient |
// | 17    | Warnings.ReWarnsOfTheSlotCountMismatchAfterItIsResolvedAndRecurs                                                  | Slot drift, restore, drift again -> warns twice           | Game      | Builder, transient |
// | 17    | Warnings.ReWarnsOfTheUnresolvedMaterialPropertyAfterItIsResolvedAndRecurs                                         | Unresolved prop report cache -> re-warns after resolve    | Game      | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
// | 18    | Refresh.KeepsAnOverrideOnTheLeavesSlotAfterARefreshOnADedicatedServer                                             | DS refresh shifts Leaves index -> override follows        | Game (DS) | Builder, transient |
// +-------+-------------------------------------------------------------------------------------------------------------------+-----------------------------------------------------------+-----------+--------------------+
//
// =========================================================================================================================================================================================================================

#include "Bounded.h"
#include "Components/ComponentInterfaces.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Entity.h"
#include "EntityTestUtils.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "PackedMesh.h"
#include "PackedMeshBuilder.h"
#include "PackedMeshRetiredRenderStates.h"
#include "PackedMeshTestHelpers.h"
#include "MeshEntityComponent.h"
#include "Misc/AutomationTest.h"
#include "StaticMeshEngineData.h"
#include "TransformEntityComponent.h"
#include "VersePackedMesh.h"
#include "Assets/AssetTypes.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "MeshEntityComponentImpl.h"
#include "Misc/DataValidation.h"
#include "Misc/Guid.h"
#include "Misc/ScopedCVar.h"
#include "Misc/ScopeExit.h"
#include "ObjectCacheContext.h"
#include "PhysicsEngine/BodySetup.h"
#include "PrimitiveSceneProxyDesc.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshCompiler.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "Engine/StaticMeshSourceData.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#include "StaticMeshEditorData.h"
#endif

#if WITH_AUTOMATION_WORKER && WITH_EDITOR

namespace FPackedMeshStalenessTests
{
	using namespace UE::PackedMeshTests;

	/** What a part edit must leave alone on a packed mesh: the Verse-facing unique materials and their slot names, every batch's slot table, and the bake identity. */
	struct FBakeSnapshot
	{
		TArray<UMaterialInterface*> UniqueMaterials;
		TArray<FName> UniqueMaterialSlotNames;
		TArray<int32> MaterialSlotToUniqueMaterial;
		FGuid BuildId;

		bool operator==(const FBakeSnapshot& Other) const
		{
			return UniqueMaterials == Other.UniqueMaterials && UniqueMaterialSlotNames == Other.UniqueMaterialSlotNames && MaterialSlotToUniqueMaterial == Other.MaterialSlotToUniqueMaterial && BuildId == Other.BuildId;
		}
	};

	static FBakeSnapshot TakeBakeSnapshot(const UPackedMesh& PackedMesh)
	{
		FBakeSnapshot Snapshot;
		for (const TObjectPtr<UMaterialInterface>& Material : PackedMesh.UniqueMaterials)
		{
			Snapshot.UniqueMaterials.Add(Material.Get());
		}
		Snapshot.UniqueMaterialSlotNames = PackedMesh.UniqueMaterialSlotNames;
		for (const FPackedMeshBatch& Batch : PackedMesh.Batches)
		{
			Snapshot.MaterialSlotToUniqueMaterial.Append(Batch.MaterialSlotToUniqueMaterial);
		}
		Snapshot.BuildId = PackedMesh.BuildId;
		return Snapshot;
	}

	BEGIN_DEFINE_SPEC(FPackedMeshStalenessSpec, "SceneGraph.PackedMesh.Staleness", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		TUniquePtr<FEntityTestHelpers::FScopedAsyncStaticMeshCompilation> AsyncCompilation;
		TUniquePtr<FScopedCVar<int32>> WorldDetailModeCVar;
		UWorld* World = nullptr;
		FPackedMeshEntity PackedMeshEntity;
		UMaterialInterface* BarkMaterial = nullptr;
		UMaterialInterface* LeavesMaterial = nullptr;
		UMaterialInterface* MossMaterial = nullptr;
		UMaterialInterface* SnowMaterial = nullptr;

		/** Named material instance of the engine default material, so a resolved material is identifiable by name. */
		UMaterialInterface* MakeMaterial(const TCHAR* Name)
		{
			UMaterialInstanceConstant* Material = NewObject<UMaterialInstanceConstant>(World, Name, RF_Transient);
			Material->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(UMaterial::GetDefaultMaterial(MD_Surface));
			return Material;
		}

		/** Same-named material instance under a caller-chosen outer, so two materials sharing a name still have different paths. */
		UMaterialInterface* MakeMaterialUnder(UObject* Outer, const TCHAR* Name)
		{
			UMaterialInstanceConstant* Material = NewObject<UMaterialInstanceConstant>(Outer, Name, RF_Transient);
			Material->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(UMaterial::GetDefaultMaterial(MD_Surface));
			return Material;
		}

		/** One instance of each mesh at the origin, no explicit material overrides, outered to the world. */
		UPackedMesh* BuildPackedMeshFrom(TConstArrayView<UStaticMesh*> Meshes)
		{
			FPackedMeshBuildInput Input;
			for (UStaticMesh* Mesh : Meshes)
			{
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = Mesh;
				Instance.Transform = FTransform::Identity;
			}
			return FPackedMeshBuilder::Build(Input, GetTransientPackage());
		}

		/** Index of the live slot named SlotName, or INDEX_NONE if the mesh no longer has one. */
		int32 SlotIndexByName(UStaticMesh* Mesh, FName SlotName)
		{
			return Mesh->GetStaticMaterials().IndexOfByPredicate([SlotName](const FStaticMaterial& Slot)
			{
				return Slot.MaterialSlotName == SlotName;
			});
		}

		/** Batch render states in packed mesh batch order. */
		TArray<IStaticMeshComponent*> GetBatchStates()
		{
			TArray<IStaticMeshComponent*> States;
			if (PackedMeshEntity.MeshComponent != nullptr)
			{
				ForEachStaticMeshInterface(*PackedMeshEntity.MeshComponent, [&States](IStaticMeshComponent& State)
				{
					States.Add(&State);
				});
			}
			return States;
		}

		/** Materials the batch on Mesh currently renders with, one per used-material index (UStaticMesh::GetUsedMaterials semantics). */
		TArray<UMaterialInterface*> GetRenderedMaterials(UStaticMesh* Mesh)
		{
			TArray<UMaterialInterface*> Materials;
			for (IStaticMeshComponent* State : GetBatchStates())
			{
				if (State->GetStaticMesh() == Mesh)
				{
					if (IPrimitiveComponent* Primitive = State->GetPrimitiveComponentInterface())
					{
						Primitive->GetUsedMaterials(Materials);
					}
					break;
				}
			}
			return Materials;
		}

		/** The scene proxy of batch BatchIndex, or null while it has none. */
		const FPrimitiveSceneProxy* GetBatchProxy(int32 BatchIndex)
		{
			return UE::PackedMeshTests::GetBatchSceneProxy(*PackedMeshEntity.MeshComponent, BatchIndex);
		}

		/**
		 * Before an edit, checks that the proxy of batch BatchIndex draws PartMesh and, when SlotIndex is given, draws DrawnMaterial and not
		 * OtherMaterial in the sections that render that slot, so the same check after the edit is known to tell the old proxy from the new one.
		 */
		void TestBatchProxyDraws(int32 BatchIndex, const UStaticMesh* PartMesh, int32 SlotIndex = INDEX_NONE, const UMaterialInterface* DrawnMaterial = nullptr, const UMaterialInterface* OtherMaterial = nullptr)
		{
			if (UE::PackedMeshTests::HasSceneProxies())
			{
				const FPrimitiveSceneProxy* Proxy = GetBatchProxy(BatchIndex);
				TestNotNull(TEXT("The batch has a proxy before the edit"), Proxy);
				if (Proxy != nullptr)
				{
					TestTrue(TEXT("The proxy draws the part mesh before the edit"), UE::PackedMeshTests::DrawsPartMesh(*Proxy, PartMesh));
					if (SlotIndex != INDEX_NONE)
					{
						TestTrue(TEXT("The proxy draws the original material in the slot before the edit"), UE::PackedMeshTests::DrawsMaterialInSlot(*Proxy, SlotIndex, DrawnMaterial));
						TestFalse(TEXT("The proxy does not draw the material the edit introduces in the slot before the edit"), UE::PackedMeshTests::DrawsMaterialInSlot(*Proxy, SlotIndex, OtherMaterial));
					}
				}
			}
		}

		/**
		 * A slot left on its mesh default reads that default from the live mesh, so it reports the right material even when the batch
		 * kept drawing with a stale proxy. With a renderer, this checks that the proxy of batch BatchIndex was rebuilt by the edit, by
		 * what it draws rather than by its address: the recreate render state context destroys the old proxy and flushes rendering before
		 * the new one is created, so the new proxy can reuse the old address. The proxy has to draw the part mesh (a non-Nanite proxy holds
		 * the render data a build replaced) and, when SlotIndex is given, ExpectedMaterial in the sections that render that slot.
		 */
		void TestBatchProxyRebuilt(int32 BatchIndex, const UStaticMesh* PartMesh, int32 SlotIndex = INDEX_NONE, const UMaterialInterface* ExpectedMaterial = nullptr)
		{
			if (UE::PackedMeshTests::HasSceneProxies())
			{
				const FPrimitiveSceneProxy* Proxy = GetBatchProxy(BatchIndex);
				TestNotNull(TEXT("The batch has a proxy after the edit"), Proxy);
				if (Proxy != nullptr)
				{
					TestTrue(TEXT("The rebuilt proxy draws the part mesh"), UE::PackedMeshTests::DrawsPartMesh(*Proxy, PartMesh));
					if (SlotIndex != INDEX_NONE)
					{
						TestTrue(TEXT("The rebuilt proxy draws the expected material in the slot"), UE::PackedMeshTests::DrawsMaterialInSlot(*Proxy, SlotIndex, ExpectedMaterial));
					}
				}
			}
		}

		/** Batches that actually reached the scene, as opposed to batch states that merely exist. */
		int32 CountBatchProxies()
		{
			int32 Count = 0;
			for (IStaticMeshComponent* State : GetBatchStates())
			{
				IPrimitiveComponent* Primitive = State->GetPrimitiveComponentInterface();
				if (Primitive != nullptr && Primitive->GetSceneProxy() != nullptr)
				{
					++Count;
				}
			}
			return Count;
		}

		/** CountBatchProxies for NumBatchesInScene batches in the scene: none of them gets a proxy where the scene is null. */
		int32 ExpectedProxies(int32 NumBatchesInScene)
		{
			return UE::PackedMeshTests::HasSceneProxies() ? NumBatchesInScene : 0;
		}

		/** Bounds the batch on Mesh reports to the scene. */
		FBoxSphereBounds GetBatchBounds(UStaticMesh* Mesh)
		{
			for (IStaticMeshComponent* State : GetBatchStates())
			{
				if (State->GetStaticMesh() == Mesh)
				{
					if (IPrimitiveComponent* Primitive = State->GetPrimitiveComponentInterface())
					{
						return Primitive->GetBounds();
					}
				}
			}
			return FBoxSphereBounds(ForceInit);
		}

		/** Number of batch render states the static mesh object cache reports as dependents of Mesh. */
		int32 CountObjectCacheDependents(UStaticMesh* Mesh)
		{
			int32 Count = 0;
			FObjectCacheContextScope Scope;
			for (IStaticMeshComponent* Dependent : Scope.GetContext().GetStaticMeshComponents(Mesh))
			{
				if (Dependent != nullptr)
				{
					++Count;
				}
			}
			return Count;
		}

		void AddToScene()
		{
			UE::PackedMeshTests::AddToScene(PackedMeshEntity, *World);
		}

		void TickWorld(int32 NumFrames)
		{
			UE::PackedMeshTests::TickWorld(*World, NumFrames);
		}

		/** Same three-section source as MakeSlottedMesh, but with caller-chosen slot names, for slot-name collision cases. */
		UStaticMesh* MakeMeshWithSlotNames(const TCHAR* Name, FName Slot0Name, FName Slot1Name, FName Slot2Name)
		{
			UStaticMesh* Mesh = MakeSlottedMesh(*World, Name, BarkMaterial, LeavesMaterial, MossMaterial);
			if (Mesh == nullptr)
			{
				return nullptr;
			}

			TArray<FStaticMaterial> StaticMaterials = Mesh->GetStaticMaterials();
			StaticMaterials[0].MaterialSlotName = Slot0Name;
			StaticMaterials[1].MaterialSlotName = Slot1Name;
			StaticMaterials[2].MaterialSlotName = Slot2Name;
			Mesh->SetStaticMaterials(StaticMaterials);
			FinishBuild(Mesh);
			return Mesh;
		}

		/** Detached entity whose mesh_component draws Mesh through the plain static mesh implementation. */
		FPackedMeshEntity MakeStaticMeshEntity(UStaticMesh* Mesh)
		{
			FPackedMeshEntity Result;
			Result.Entity = NewObject<verse::entity>(World, NAME_None, RF_Transient);
			verse::transform_component* TransformComponent = NewObject<verse::transform_component>(Result.Entity, NAME_None, RF_Transient);
			Result.MeshComponent = NewObject<verse::mesh_component>(Result.Entity, NAME_None, RF_Transient);
			verse::mesh* MeshAsset = NewObject<verse::mesh>(Result.MeshComponent, NAME_None, RF_Transient);
			MeshAsset->SetAssetPath(Mesh->GetPathName());
			Result.MeshComponent->Mesh.Init(MeshAsset, Result.MeshComponent);

			TArray<TNotNull<verse::component*>, TInlineAllocator<2>> Components;
			Components.Add(TransformComponent);
			Components.Add(Result.MeshComponent);
			Result.Entity->AddComponentsNative(Components);
			return Result;
		}

		/** The render state drawing Mesh, or null. */
		IPrimitiveComponent* FindPrimitiveOf(UStaticMesh* Mesh)
		{
			for (IStaticMeshComponent* State : GetBatchStates())
			{
				if (State->GetStaticMesh() == Mesh)
				{
					return State->GetPrimitiveComponentInterface();
				}
			}
			return nullptr;
		}

		/**
		 * Whether the scene proxy description the render state last built asks for custom depth. Every mesh_component render
		 * state is an FMeshEntityComponentImpl, and the description is rebuilt from the component each time a proxy is created.
		 */
		bool DescribesCustomDepth(IPrimitiveComponent* Primitive)
		{
			return Primitive != nullptr && static_cast<FMeshEntityComponentImpl*>(Primitive)->GetSceneProxyDesc().bRenderCustomDepth;
		}

		/** Starts the rebuild a build-setting edit triggers, without waiting for it. */
		void StartRebuild(UStaticMesh* Mesh, const FVector& BuildScale)
		{
			Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = BuildScale;
			Mesh->PostEditChange();
		}

		/**
		 * Waits for the build worker without ticking, which leaves the build done on its worker but not yet completed on the
		 * game thread: the state it stays in until the editor's next asset compilation tick. False on timeout.
		 */
		bool WaitForBuildWorker(UStaticMesh* Mesh)
		{
			const double Deadline = FPlatformTime::Seconds() + 120.0;
			while (!Mesh->IsAsyncTaskComplete())
			{
				if (FPlatformTime::Seconds() > Deadline)
				{
					return false;
				}
				FPlatformProcess::Sleep(0.001f);
			}
			return true;
		}

		/** Reports the skip and returns false when static mesh compilation cannot run asynchronously, which a spec observing a rebuild in flight needs. */
		bool CanObserveRebuildInFlight()
		{
			if (!AsyncCompilation->IsActive())
			{
				AddInfo(TEXT("Skipped: static mesh compilation cannot run asynchronously here"));
				return false;
			}
			return true;
		}
	END_DEFINE_SPEC(FPackedMeshStalenessSpec)

	void FPackedMeshStalenessSpec::Define()
	{
		BeforeEach([this]()
		{
			// Specs that watch a rebuild in flight need static mesh compilation to be asynchronous.
			AsyncCompilation = MakeUnique<FEntityTestHelpers::FScopedAsyncStaticMeshCompilation>();
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			BarkMaterial = MakeMaterial(TEXT("M_Bark"));
			LeavesMaterial = MakeMaterial(TEXT("M_Leaves"));
			MossMaterial = MakeMaterial(TEXT("M_Moss"));
			SnowMaterial = MakeMaterial(TEXT("M_Snow"));
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
		});

		AfterEach([this]()
		{
			UE::PackedMeshTests::Shutdown(PackedMeshEntity, *World);
			PackedMeshEntity = FPackedMeshEntity();
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();
			WorldDetailModeCVar.Reset();
			AsyncCompilation.Reset();
		});

		Describe("Baseline", [this]()
		{
			It("LeavesMeshDefaultsLiveWhileTheVerseSnapshotIncludesThem", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Slotted mesh built"), Mesh);
				ENTITY_TEST_EQUAL(TEXT("Mesh has three slots"), 3, Mesh->GetStaticMaterials().Num());

				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());
				ENTITY_TEST_EQUAL(TEXT("One table entry per slot"), 3, PackedMesh->Batches[0].MaterialSlotToUniqueMaterial.Num());
				ENTITY_TEST_EQUAL(TEXT("Every mesh default is a unique material"), 3, PackedMesh->UniqueMaterials.Num());
				// No instance carried an explicit override, so every slot keeps following the mesh default; the Verse-facing
				// snapshot still lists those defaults so the generated class has a field for each.
				for (int32 UniqueIndex : PackedMesh->Batches[0].MaterialSlotToUniqueMaterial)
				{
					ENTITY_TEST_EQUAL(TEXT("A slot that used the mesh default is not baked as an override"), INDEX_NONE, UniqueIndex);
				}
				ENTITY_TEST_TRUE(TEXT("Slot names come from the material assets"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")) != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("Mesh slot names are not Verse slot names"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("Bark")) == INDEX_NONE);
			});

			It("RendersTheBakedMaterialOnEverySlot", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();

				const TArray<UMaterialInterface*> Materials = GetRenderedMaterials(Mesh);
				ENTITY_TEST_EQUAL(TEXT("Three rendered materials"), 3, Materials.Num());
				ENTITY_TEST_TRUE(TEXT("Bark is rendered"), Materials.Contains(BarkMaterial));
				ENTITY_TEST_TRUE(TEXT("Leaves is rendered"), Materials.Contains(LeavesMaterial));
				ENTITY_TEST_TRUE(TEXT("Moss is rendered"), Materials.Contains(MossMaterial));
			});
		});

		Describe("CollisionChanged", [this]()
		{
			It("RebuildsTheBodiesWhenTheBodySetupChanges", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);

				FHitResult BaselineHit;
				ENTITY_TEST_TRUE(TEXT("The baked bodies are hit at the origin"), SweepDownAt(*World, FVector2D(0.0, 0.0), BaselineHit));

				UBodySetup* BodySetup = Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
				ENTITY_TEST_NOT_NULL(TEXT("The mesh has a body setup"), BodySetup);
				FKBoxElem NewBox(100.0f, 100.0f, 100.0f);
				NewBox.Center = FVector(500.0, 0.0, 0.0);
				BodySetup->AggGeom.BoxElems.Add(NewBox);
				BodySetup->InvalidatePhysicsData();
				BodySetup->CreatePhysicsMeshes();
				FinishBuild(Mesh);
				TickWorld(2);

				ENTITY_TEST_EQUAL(TEXT("The live body setup carries the new box"), 1, Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.BoxElems.Num());
				FHitResult NewBoxHit;
				const bool bHitNewBox = SweepDownAt(*World, FVector2D(500.0, 0.0), NewBoxHit);
				ENTITY_TEST_TRUE(TEXT("The bodies follow the new shape once the mesh has recompiled"), bHitNewBox);
			});
		});

		Describe("MeshNoLongerResolves", [this]()
		{
			It("SkipsTheBatchWithoutCrashing", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("One batch"), 1, PackedMesh->Batches.Num());

				// A deleted part resolves to null on load; nulling the hard reference reproduces that state in memory.
				PackedMesh->Batches[0].Mesh = nullptr;

				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);

				const int32 States = CountPrimitives(*PackedMeshEntity.MeshComponent);
				const int32 Proxies = CountBatchProxies();
				ENTITY_TEST_EQUAL(TEXT("The batch state still exists"), 1, States);
				ENTITY_TEST_EQUAL(TEXT("The batch reaches no scene proxy"), 0, Proxies);
			});
		});

		Describe("StaleVerseOverride", [this]()
		{
			It("ResolvesNoSlotForAnOverrideOnAMaterialThePartNoLongerUses", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);

				// The Verse material field M_Bark reaches slot 0 through the unique material that slot's default maps to.
				const int32 BarkIndex = PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark"));
				ENTITY_TEST_TRUE(TEXT("The bake has a field for the Bark default"), BarkIndex != INDEX_NONE);
				UMaterialInterface* OverrideMaterial = MakeMaterial(TEXT("M_Override"));
				PackedMeshEntity.MeshComponent->SetMaterial(MakeVerseMaterial(*PackedMeshEntity.MeshComponent, OverrideMaterial), BarkIndex);
				TickWorld(1);
				ENTITY_TEST_TRUE(TEXT("The override on M_Bark paints slot 0 while Bark is its default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == OverrideMaterial);
				const FBakeSnapshot BakeBeforeEdit = TakeBakeSnapshot(*PackedMesh);

				TickWorld(1);
				TestBatchProxyDraws(0, Mesh, 0, OverrideMaterial, SnowMaterial);
				ReassignSlotMaterial(Mesh, 0, SnowMaterial);
				TickWorld(2);
				TestBatchProxyRebuilt(0, Mesh, 0, SnowMaterial);

				ENTITY_TEST_TRUE(TEXT("Slot 0 renders its new live default, which no field names"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The part edit leaves the bake alone"), TakeBakeSnapshot(*PackedMesh) == BakeBeforeEdit);
				ENTITY_TEST_TRUE(TEXT("The new default's name resolves to nothing"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Snow")) == INDEX_NONE);
			});
		});

		Describe("CompilingAtRegistration", [this]()
		{
			It("ShowsTheBatchOnceItsMeshHasCompiled", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);

				FStaticMeshSourceModel& SourceModel = Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0);
				SourceModel.BuildSettings.BuildScale3D = FVector(1.5, 1.5, 1.5);
				Mesh->PostEditChange();
				const bool bWasCompiling = Mesh->IsCompiling();

				// Sampled right after registration, before any tick, so compilation cannot have finished in between.
				AddToScene();
				const bool bStillCompilingAfterRegistration = Mesh->IsCompiling();
				const int32 ProxiesWhileCompiling = CountBatchProxies();

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);
				const int32 ProxiesAfterCompilation = CountBatchProxies();

				ENTITY_TEST_TRUE(TEXT("The mesh was still compiling when the entity registered"), bWasCompiling);
				ENTITY_TEST_TRUE(TEXT("Registering the entity leaves the part compiling"), bStillCompilingAfterRegistration);
				ENTITY_TEST_EQUAL(TEXT("No scene proxy while the mesh compiles"), 0, ProxiesWhileCompiling);
				ENTITY_TEST_EQUAL(TEXT("Compilation finishing brings the batch in"), ExpectedProxies(1), ProxiesAfterCompilation);
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("Bodies exist once the mesh has compiled"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("KeepsThePartBoundsLockedUntilItsBuildCompletesOnTheGameThread", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Slotted mesh built"), Mesh);
				const FVector BakedExtent = Mesh->GetBounds().BoxExtent;
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_EQUAL(TEXT("The batch reached the scene"), ExpectedProxies(1), CountBatchProxies());

				// A disabled component keeps its batch states, and with them their registration as dependents of the part.
				PackedMeshEntity.MeshComponent->Disable();
				ENTITY_TEST_EQUAL(TEXT("The removed batch is still a dependent of its part"), 1, CountObjectCacheDependents(Mesh));

				int32 BoundsPublished = 0;
				const FDelegateHandle BoundsHandle = Mesh->GetOnExtendedBoundsChanged().AddLambda([&BoundsPublished](const FBoxSphereBounds&)
				{
					++BoundsPublished;
				});
				ON_SCOPE_EXIT
				{
					Mesh->GetOnExtendedBoundsChanged().Remove(BoundsHandle);
				};

				// A build that can compute its bounds up front publishes them before it goes async and unlocks them.
				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_EQUAL(TEXT("The build did not publish bounds when it started"), 0, BoundsPublished);
				ENTITY_TEST_TRUE(TEXT("The build worker finished"), WaitForBuildWorker(Mesh));
				ENTITY_TEST_TRUE(TEXT("The build still has to complete on the game thread"), Mesh->IsCompiling());

				ENTITY_TEST_EQUAL(TEXT("The material list is readable"), 3, Mesh->GetStaticMaterials().Num());
				ENTITY_TEST_TRUE(TEXT("Reading the material list does not complete the build"), Mesh->IsCompiling());

				const FVector RebuiltExtent = Mesh->GetBounds().BoxExtent;
				ENTITY_TEST_FALSE(TEXT("Reading the bounds completes the build"), Mesh->IsCompiling());
				ENTITY_TEST_EQUAL(TEXT("The bounds were published once, when the build completed"), 1, BoundsPublished);
				ENTITY_TEST_TRUE(TEXT("The bounds describe the rebuilt mesh"), RebuiltExtent.X > BakedExtent.X * 1.25);

				// With the part idle again, adding the batch back takes the ordinary path.
				PackedMeshEntity.MeshComponent->Enable();
				TickWorld(1);
				ENTITY_TEST_EQUAL(TEXT("The batch is back in the scene"), ExpectedProxies(1), CountBatchProxies());
			});

			It("AddsABatchWhosePartCompletesItsBuildWhileTheBatchIsAdded", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FBox BakedBounds = PackedMesh->LocalBounds;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_EQUAL(TEXT("The batch reached the scene"), ExpectedProxies(1), CountBatchProxies());

				// A disabled component keeps its batch states, and with them their registration as dependents of the part.
				PackedMeshEntity.MeshComponent->Disable();
				ENTITY_TEST_EQUAL(TEXT("The removed batch is still a dependent of its part"), 1, CountObjectCacheDependents(Mesh));

				// One build both moves the Leaves slot to index 0 and grows the part.
				TArray<FStaticMaterial> Swapped = Mesh->GetStaticMaterials();
				Swap(Swapped[0], Swapped[1]);
				Mesh->SetStaticMaterials(Swapped);
				int32 BoundsPublished = 0;
				const FDelegateHandle BoundsHandle = Mesh->GetOnExtendedBoundsChanged().AddLambda([&BoundsPublished](const FBoxSphereBounds&)
				{
					++BoundsPublished;
				});
				ON_SCOPE_EXIT
				{
					Mesh->GetOnExtendedBoundsChanged().Remove(BoundsHandle);
				};
				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_EQUAL(TEXT("The part keeps its bounds locked for the whole build"), 0, BoundsPublished);
				ENTITY_TEST_TRUE(TEXT("The build worker finished"), WaitForBuildWorker(Mesh));
				ENTITY_TEST_TRUE(TEXT("The build still has to complete on the game thread"), Mesh->IsCompiling());

				PackedMeshEntity.MeshComponent->Enable();

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The batch is back in the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_TRUE(TEXT("The override follows the Leaves slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The Bark slot renders its live default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == BarkMaterial);
				ENTITY_TEST_TRUE(TEXT("The batch bounds follow the rebuilt part"), GetBatchBounds(Mesh).BoxExtent.X > BakedBounds.GetExtent().X * 1.25);
				ENTITY_TEST_TRUE(TEXT("The component bounds follow the rebuilt part"), UE::SceneGraphAPI::GetSelfGlobalBounds(PackedMeshEntity.Entity).GetExtent().X > BakedBounds.GetExtent().X * 1.25);
			});

			It("AddsAnInitializedBatchWhosePartCompletesItsBuildWhileTheBatchIsAdded", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				// Initialized while the part is idle, so the batch states exist before the build starts.
				FEntityAutomationAccess::NotifyInitialize(PackedMeshEntity.Entity, World);

				int32 BoundsPublished = 0;
				const FDelegateHandle BoundsHandle = Mesh->GetOnExtendedBoundsChanged().AddLambda([&BoundsPublished](const FBoxSphereBounds&)
				{
					++BoundsPublished;
				});
				ON_SCOPE_EXIT
				{
					Mesh->GetOnExtendedBoundsChanged().Remove(BoundsHandle);
				};
				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_EQUAL(TEXT("The part keeps its bounds locked for the whole build"), 0, BoundsPublished);
				ENTITY_TEST_TRUE(TEXT("The build worker finished"), WaitForBuildWorker(Mesh));
				ENTITY_TEST_TRUE(TEXT("The build still has to complete on the game thread"), Mesh->IsCompiling());

				FEntityAutomationAccess::NotifyAddedToScene(PackedMeshEntity.Entity, World);

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The batch is in the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_TRUE(TEXT("The override paints the Leaves slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);
			});
		});

		Describe("ObjectCache", [this]()
		{
			It("RegistersEachBatchAsADependentOfItsPartMesh", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);

				ENTITY_TEST_EQUAL(TEXT("One batch render state exists"), 1, GetBatchStates().Num());
				ENTITY_TEST_EQUAL(TEXT("One dependent per batch that uses the part mesh"), 1, CountObjectCacheDependents(Mesh));

				// Batch states are deleted with the implementation, so the cache must not keep their addresses.
				UE::PackedMeshTests::Shutdown(PackedMeshEntity, *World);
				ENTITY_TEST_EQUAL(TEXT("No dependent once the entity is gone"), 0, CountObjectCacheDependents(Mesh));
			});
		});
		Describe("DefaultMaterialReassigned", [this]()
		{
			It("RendersTheNewDefaultAndLeavesTheVerseSnapshotUntouched", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				const FBakeSnapshot BakeBeforeEdit = TakeBakeSnapshot(*PackedMesh);

				TickWorld(1);
				TestBatchProxyDraws(0, Mesh, 0, BarkMaterial, SnowMaterial);
				ReassignSlotMaterial(Mesh, 0, SnowMaterial);
				TickWorld(2);
				TestBatchProxyRebuilt(0, Mesh, 0, SnowMaterial);

				ENTITY_TEST_TRUE(TEXT("The live mesh default is the new material"), Mesh->GetMaterial(0) == SnowMaterial);
				const TArray<UMaterialInterface*> Materials = GetRenderedMaterials(Mesh);
				ENTITY_TEST_TRUE(TEXT("The batch renders the new default"), Materials.Contains(SnowMaterial));
				ENTITY_TEST_TRUE(TEXT("The batch no longer renders the old default"), !Materials.Contains(BarkMaterial));
				ENTITY_TEST_TRUE(TEXT("The part edit leaves the bake alone"), TakeBakeSnapshot(*PackedMesh) == BakeBeforeEdit);
				ENTITY_TEST_TRUE(TEXT("The Verse snapshot still names the baked material"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")) != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("The Verse snapshot does not name the new material"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Snow")) == INDEX_NONE);
			});
		});

		Describe("SlotsReordered", [this]()
		{
			It("FollowsTheLiveSlotOrderWhenNoSlotIsOverridden", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();

				// Section 0 keeps carrying material index 0, but slot 0 is now the Leaves slot.
				TickWorld(1);
				TestBatchProxyDraws(0, Mesh, 0, BarkMaterial, LeavesMaterial);
				TArray<FStaticMaterial> Swapped = Mesh->GetStaticMaterials();
				Swap(Swapped[0], Swapped[1]);
				Mesh->SetStaticMaterials(Swapped);
				FinishBuild(Mesh);
				TickWorld(2);
				TestBatchProxyRebuilt(0, Mesh, 0, LeavesMaterial);

				ENTITY_TEST_TRUE(TEXT("Slot 0 is now the Leaves slot"), Mesh->GetStaticMaterials()[0].MaterialSlotName == FName(TEXT("Leaves")));
				ENTITY_TEST_TRUE(TEXT("Slot 0 default is now the Leaves material"), Mesh->GetMaterial(0) == LeavesMaterial);

				const TArray<UMaterialInterface*> Materials = GetRenderedMaterials(Mesh);
				ENTITY_TEST_EQUAL(TEXT("Still three rendered materials"), 3, Materials.Num());
				const int32 BarkSlot = SlotIndexByName(Mesh, TEXT("Bark"));
				const int32 LeavesSlot = SlotIndexByName(Mesh, TEXT("Leaves"));
				ENTITY_TEST_TRUE(TEXT("Both slots exist on the live mesh"), BarkSlot != INDEX_NONE && LeavesSlot != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("The live Bark slot renders Bark"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, BarkSlot) == BarkMaterial);
				ENTITY_TEST_TRUE(TEXT("The live Leaves slot renders Leaves"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, LeavesSlot) == LeavesMaterial);
			});

			It("KeepsAnExplicitOverrideOnTheSlotOfThatNameAfterTheSlotsAreReordered", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				ENTITY_TEST_TRUE(TEXT("The override is baked against the Leaves slot"), PackedMesh->Batches[0].MaterialSlotToUniqueMaterial.IsValidIndex(1) && PackedMesh->Batches[0].MaterialSlotToUniqueMaterial[1] != INDEX_NONE);

				// Leaves moves from slot 1 to slot 0; an override applied by index would now paint the Bark surface.
				TickWorld(1);
				TestBatchProxyDraws(0, Mesh, 0, BarkMaterial, SnowMaterial);
				TArray<FStaticMaterial> Swapped = Mesh->GetStaticMaterials();
				Swap(Swapped[0], Swapped[1]);
				Mesh->SetStaticMaterials(Swapped);
				FinishBuild(Mesh);
				TickWorld(2);
				TestBatchProxyRebuilt(0, Mesh, 0, SnowMaterial);

				const int32 BarkSlot = SlotIndexByName(Mesh, TEXT("Bark"));
				const int32 LeavesSlot = SlotIndexByName(Mesh, TEXT("Leaves"));
				ENTITY_TEST_TRUE(TEXT("Both slots exist on the live mesh"), BarkSlot != INDEX_NONE && LeavesSlot != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("The override still paints the Leaves surface"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, LeavesSlot) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The Bark surface keeps its live default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, BarkSlot) == BarkMaterial);
			});

			It("IgnoresASlotRename", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				const FBakeSnapshot BakeBeforeEdit = TakeBakeSnapshot(*PackedMesh);

				TArray<FStaticMaterial> Renamed = Mesh->GetStaticMaterials();
				Renamed[0].MaterialSlotName = TEXT("Trunk");
				Mesh->SetStaticMaterials(Renamed);
				FinishBuild(Mesh);
				TickWorld(2);

				const TArray<UMaterialInterface*> Materials = GetRenderedMaterials(Mesh);
				ENTITY_TEST_TRUE(TEXT("Rendering is unchanged by a slot rename"), Materials.Contains(BarkMaterial) && Materials.Contains(LeavesMaterial));
				ENTITY_TEST_TRUE(TEXT("The Verse snapshot is unchanged by a slot rename"), TakeBakeSnapshot(*PackedMesh) == BakeBeforeEdit);
			});

			It("KeepsAnOverrideOnARenamedSlot", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 0, SnowMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_TRUE(TEXT("The override paints slot 0 before the rename"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == SnowMaterial);

				TArray<FStaticMaterial> Renamed = Mesh->GetStaticMaterials();
				Renamed[0].MaterialSlotName = TEXT("Trunk");
				Mesh->SetStaticMaterials(Renamed);
				FinishBuild(Mesh);
				TickWorld(2);

				// The slot count is unchanged, so resolution falls back to the slot index instead of losing the override.
				ENTITY_TEST_TRUE(TEXT("The override still paints the renamed slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == SnowMaterial);
			});
		});

		Describe("SlotCountChanged", [this]()
		{
			It("RendersAnAppendedSlotWithTheLiveDefaultAndCannotOverrideIt", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();

				AddExpectedMessage(TEXT("was baked against 3 material slots"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
				const FBakeSnapshot BakeBeforeEdit = TakeBakeSnapshot(*PackedMesh);
				TickWorld(1);
				TestBatchProxyDraws(0, Mesh);
				TArray<FStaticMaterial> Appended = Mesh->GetStaticMaterials();
				Appended.Add(FStaticMaterial(SnowMaterial, TEXT("Snow"), TEXT("Snow")));
				Mesh->SetStaticMaterials(Appended);
				FinishBuild(Mesh);
				TickWorld(2);
				// No section renders the appended slot, so the materials drawn do not change; the rebuilt mesh render data is what the new proxy holds.
				TestBatchProxyRebuilt(0, Mesh);

				ENTITY_TEST_EQUAL(TEXT("Mesh now has four slots"), 4, Mesh->GetStaticMaterials().Num());
				ENTITY_TEST_TRUE(TEXT("The part edit leaves the bake alone"), TakeBakeSnapshot(*PackedMesh) == BakeBeforeEdit);
				ENTITY_TEST_EQUAL(TEXT("The baked table still covers only three slots"), 3, PackedMesh->Batches[0].MaterialSlotToUniqueMaterial.Num());
				ENTITY_TEST_TRUE(TEXT("The appended material is not an overridable unique slot"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Snow")) == INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("The appended slot renders its own live default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 3) == SnowMaterial);
			});

			It("LeavesADanglingTableEntryWhenASlotIsRemoved", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();

				AddExpectedMessage(TEXT("was baked against 3 material slots"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
				TArray<FStaticMaterial> Shortened = Mesh->GetStaticMaterials();
				Shortened.RemoveAt(2);
				Mesh->SetStaticMaterials(Shortened);
				FinishBuild(Mesh);
				TickWorld(2);

				ENTITY_TEST_EQUAL(TEXT("Mesh now has two slots"), 2, Mesh->GetStaticMaterials().Num());
				ENTITY_TEST_EQUAL(TEXT("The baked table still has three entries"), 3, PackedMesh->Batches[0].MaterialSlotToUniqueMaterial.Num());
				ENTITY_TEST_TRUE(TEXT("Slot 0 renders the Bark default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == BarkMaterial);
				ENTITY_TEST_TRUE(TEXT("Slot 1 renders the Leaves default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == LeavesMaterial);
			});
		});

		Describe("SourceDigest", [this]()
		{
			It("IsRecordedAtBakeAndMatchesTheLiveMesh", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				const FPackedMeshSourceDigest& Digest = PackedMesh->Batches[0].SourceDigest;
				ENTITY_TEST_TRUE(TEXT("The digest is recorded at bake time"), Digest.IsSet());
				ENTITY_TEST_EQUAL(TEXT("One slot name per mesh slot"), 3, Digest.SlotNames.Num());
				ENTITY_TEST_TRUE(TEXT("Slot names are the mesh slot names"), Digest.SlotNames[0] == FName(TEXT("Bark")) && Digest.SlotNames[1] == FName(TEXT("Leaves")));
				ENTITY_TEST_TRUE(TEXT("Default material paths are recorded"), Digest.DefaultMaterials.Num() == 3 && Digest.DefaultMaterials[0] == FSoftObjectPath(BarkMaterial));

				TArray<int32> Stale;
				PackedMesh->FindStaleBatches(Stale);
				ENTITY_TEST_EQUAL(TEXT("Nothing is stale right after the bake"), 0, Stale.Num());
				FDataValidationContext Context;
				PackedMesh->IsDataValid(Context);
				ENTITY_TEST_EQUAL(TEXT("Validation has nothing to say"), 0u, Context.GetNumWarnings());
			});

			It("IsRecordedEvenWhenThePartWasStillCompilingAtBake", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				// A rebuild is kicked off right before the bake and deliberately not waited for.
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(1.5, 1.5, 1.5);
				Mesh->PostEditChange();
				const bool bWasCompiling = Mesh->IsCompiling();
				ENTITY_TEST_TRUE(TEXT("The part was still compiling when the bake started"), bWasCompiling);

				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ENTITY_TEST_TRUE(TEXT("The bake waited for the part to finish compiling"), !Mesh->IsCompiling());
				ENTITY_TEST_TRUE(TEXT("The digest is recorded"), PackedMesh->Batches[0].SourceDigest.IsSet());
				ENTITY_TEST_TRUE(TEXT("The digest describes the finished build"), PackedMesh->Batches[0].SourceDigest.MeshBounds == Mesh->GetBounds().GetBox());
				ENTITY_TEST_TRUE(TEXT("The baked bounds describe the finished build"), PackedMesh->LocalBounds.GetExtent().Equals(Mesh->GetBounds().BoxExtent));

				TArray<int32> Stale;
				PackedMesh->FindStaleBatches(Stale);
				ENTITY_TEST_EQUAL(TEXT("Nothing is stale right after the bake"), 0, Stale.Num());
			});

			It("ReportsABatchWhoseDefaultMaterialChanged", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ReassignSlotMaterial(Mesh, 0, SnowMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				TArray<int32> Stale;
				PackedMesh->FindStaleBatches(Stale);
				ENTITY_TEST_TRUE(TEXT("The batch on the changed mesh is reported"), Stale.Num() == 1 && Stale[0] == 0);
				FDataValidationContext Context;
				PackedMesh->IsDataValid(Context);
				ENTITY_TEST_EQUAL(TEXT("Validation warns once per stale batch"), 1u, Context.GetNumWarnings());
			});

			It("ReportsABatchWhoseGeometryChanged", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				FinishBuild(Mesh);

				TArray<int32> Stale;
				PackedMesh->FindStaleBatches(Stale);
				ENTITY_TEST_EQUAL(TEXT("The batch on the rebuilt mesh is reported"), 1, Stale.Num());
			});

			It("RefreshFromPartsClearsTheReportAndFollowsTheParts", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				const FBox BakedBounds = PackedMesh->LocalBounds;
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ReassignSlotMaterial(Mesh, 0, SnowMaterial);
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);

				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				TArray<int32> Stale;
				PackedMesh->FindStaleBatches(Stale);
				ENTITY_TEST_EQUAL(TEXT("Nothing is stale after the refresh"), 0, Stale.Num());
				ENTITY_TEST_TRUE(TEXT("The Verse snapshot now names the new default"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Snow")) != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("The Verse snapshot dropped the material no slot uses"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")) == INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("The baked bounds follow the rebuilt mesh"), PackedMesh->LocalBounds.GetExtent().X > BakedBounds.GetExtent().X * 1.5);
				ENTITY_TEST_TRUE(TEXT("The batch bounds follow the rebuilt mesh"), PackedMesh->Batches[0].LocalBounds.GetExtent().X > BakedBounds.GetExtent().X * 1.5);
				// The refresh marks the package dirty; test packed meshes live in a transient world package, which never reports dirty.
			});

			It("RefreshFromPartsKeepsAnExplicitOverrideOnItsSlotName", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial);
				TArray<FStaticMaterial> Swapped = Mesh->GetStaticMaterials();
				Swap(Swapped[0], Swapped[1]);
				Mesh->SetStaticMaterials(Swapped);
				FinishBuild(Mesh);

				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				const FPackedMeshBatch& Batch = PackedMesh->Batches[0];
				ENTITY_TEST_TRUE(TEXT("Slot names follow the live order"), Batch.MaterialSlotNames.Num() == 3 && Batch.MaterialSlotNames[0] == FName(TEXT("Leaves")) && Batch.MaterialSlotNames[1] == FName(TEXT("Bark")));
				const int32 SnowIndex = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The override moved with the Leaves slot to index 0"), SnowIndex != INDEX_NONE && Batch.MaterialSlotToUniqueMaterial[0] == SnowIndex);
				ENTITY_TEST_EQUAL(TEXT("The Bark slot stays on its live default"), INDEX_NONE, Batch.MaterialSlotToUniqueMaterial[1]);
			});

			It("DoesNotReportABatchStaleWhenOnlyTheDerivedDataKeyChanges", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FPackedMeshSourceDigest BakedDigest = PackedMesh->Batches[0].SourceDigest;
				const FString BakedDerivedDataKey = Mesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey();

				// Re-deriving the same mesh under automation testing salts its DerivedDataKey without touching any authored data.
				Mesh->BuildCacheAutomationTestGuid = FGuid::NewGuid();
				FinishBuild(Mesh);

				FPackedMeshSourceDigest LiveDigest;
				ENTITY_TEST_TRUE(TEXT("The live digest can be computed"), UPackedMesh::ComputeSourceDigest(*Mesh, LiveDigest));
				ENTITY_TEST_TRUE(TEXT("The derived data key actually changed"), Mesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey() != BakedDerivedDataKey);
				ENTITY_TEST_TRUE(TEXT("Slot names are unchanged"), LiveDigest.SlotNames == BakedDigest.SlotNames);
				ENTITY_TEST_TRUE(TEXT("Default materials are unchanged"), LiveDigest.DefaultMaterials == BakedDigest.DefaultMaterials);
				ENTITY_TEST_TRUE(TEXT("Bounds are unchanged"), LiveDigest.MeshBounds.Equals(BakedDigest.MeshBounds, KINDA_SMALL_NUMBER));

				TArray<int32> Stale;
				PackedMesh->FindStaleBatches(Stale);
				ENTITY_TEST_EQUAL(TEXT("A derived-data-only rebuild is not reported stale"), 0, Stale.Num());
			});

			It("KeepsAnOverrideOnTheLeavesSlotAfterARefreshShiftsItsPosition", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_EQUAL(TEXT("Three unique materials to start"), 3, PackedMesh->UniqueMaterials.Num());

				const int32 LeavesIndex = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
				ENTITY_TEST_TRUE(TEXT("Leaves slot exists"), LeavesIndex != INDEX_NONE);
				verse::material* SnowOverride = MakeVerseMaterial(*PackedMeshEntity.MeshComponent, SnowMaterial);
				PackedMeshEntity.MeshComponent->SetMaterial(SnowOverride, LeavesIndex);
				TickWorld(2);
				ENTITY_TEST_TRUE(TEXT("The override paints the Leaves surface before the refresh"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);

				// A material that sorts before every existing default enters the unique list and pushes Leaves to a new position.
				UMaterialInterface* AcornMaterial = MakeMaterial(TEXT("AAA_Acorn"));
				TickWorld(1);
				TestBatchProxyDraws(0, Mesh, 2, MossMaterial, AcornMaterial);
				ReassignSlotMaterial(Mesh, 2, AcornMaterial);
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				const int32 LeavesIndexAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
				ENTITY_TEST_TRUE(TEXT("Leaves moved to a new unique index"), LeavesIndexAfterRefresh != INDEX_NONE && LeavesIndexAfterRefresh != LeavesIndex);
				TickWorld(2);
				TestBatchProxyRebuilt(0, Mesh, 2, AcornMaterial);

				ENTITY_TEST_TRUE(TEXT("The component's override moved to the new Leaves index"), PackedMeshEntity.MeshComponent->GetMaterial(LeavesIndexAfterRefresh) == SnowOverride);
				ENTITY_TEST_NULL(TEXT("The material now at the old Leaves index has no override"), PackedMeshEntity.MeshComponent->GetMaterial(LeavesIndex));
				ENTITY_TEST_TRUE(TEXT("The override still paints the Leaves surface after the refresh moved its unique index"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The Bark surface keeps its own default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == BarkMaterial);
			});

			It("PreservesABatchsOverrideAcrossARefreshWhileItsMeshWasTemporarilyNull", [this]()
			{
				UStaticMesh* MeshA = MakeSlottedMesh(*World, TEXT("SM_TreeA"), BarkMaterial, LeavesMaterial, MossMaterial);
				UStaticMesh* MeshB = MakeSlottedMesh(*World, TEXT("SM_TreeB"), BarkMaterial, LeavesMaterial, MossMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh A built"), MeshA);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh B built"), MeshB);

				FPackedMeshBuildInput Input;
				FPackedMeshBuildInput::FInstance& InstanceA = Input.Instances.AddDefaulted_GetRef();
				InstanceA.Mesh = MeshA;
				InstanceA.Transform = FTransform::Identity;
				InstanceA.MaterialOverrides.SetNum(MeshA->GetStaticMaterials().Num());
				InstanceA.MaterialOverrides[1] = SnowMaterial;
				FPackedMeshBuildInput::FInstance& InstanceB = Input.Instances.AddDefaulted_GetRef();
				InstanceB.Mesh = MeshB;
				InstanceB.Transform = FTransform(FQuat::Identity, FVector(500.0, 0.0, 0.0));
				UPackedMesh* PackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("Two batches"), 2, PackedMesh->Batches.Num());

				const int32 BatchA = PackedMesh->Batches[0].Mesh == MeshA ? 0 : 1;
				const int32 SnowIndex = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("A's override baked to a unique index on the Leaves slot"), SnowIndex != INDEX_NONE && PackedMesh->Batches[BatchA].MaterialSlotToUniqueMaterial[1] == SnowIndex);

				// A deleted part resolves to null on load; nulling the hard reference reproduces that state in memory.
				PackedMesh->Batches[BatchA].Mesh = nullptr;
				ReassignSlotMaterial(MeshB, 0, SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));

				PackedMesh->Batches[BatchA].Mesh = MeshA;
				const int32 ResolvedIndex = PackedMesh->Batches[BatchA].ResolveUniqueMaterial(*MeshA, 1);
				ENTITY_TEST_TRUE(TEXT("A still resolves its original override material once its mesh is restored"), PackedMesh->UniqueMaterials.IsValidIndex(ResolvedIndex) && PackedMesh->UniqueMaterials[ResolvedIndex] == SnowMaterial);
			});

			It("ReportsAStaleBatchThroughIsDataValidEvenWhileThePartIsStillCompiling", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				ReassignSlotMaterial(Mesh, 0, SnowMaterial);
				TArray<int32> StaleAfterFirstChange;
				PackedMesh->FindStaleBatches(StaleAfterFirstChange);
				ENTITY_TEST_EQUAL(TEXT("The part is genuinely stale after the first change"), 1, StaleAfterFirstChange.Num());

				// A second change is kicked off and deliberately not waited for, so the part is still compiling when validation runs.
				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				Mesh->PostEditChange();
				ENTITY_TEST_TRUE(TEXT("The part is compiling when validation runs"), Mesh->IsCompiling());

				FDataValidationContext Context;
				PackedMesh->IsDataValid(Context);
				ENTITY_TEST_EQUAL(TEXT("IsDataValid still reports the batch stale instead of silently passing"), 1u, Context.GetNumWarnings());
			});

			It("ReportsAMissingBatchMeshThroughIsDataValid", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				// A deleted part resolves to null on load; nulling the hard reference reproduces that state in memory.
				PackedMesh->Batches[0].Mesh = nullptr;

				FDataValidationContext Context;
				PackedMesh->IsDataValid(Context);
				ENTITY_TEST_EQUAL(TEXT("A missing part is reported instead of silently passing"), 1u, Context.GetNumWarnings());
			});
		});

		Describe("BoundsChanged", [this]()
		{
			It("FollowsTheLiveMeshBoundsWhileTheAssetKeepsTheBakedBox", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				const FBox BakedBounds = PackedMesh->LocalBounds;
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();

				FStaticMeshSourceModel& SourceModel = Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0);
				SourceModel.BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				TickWorld(2);

				ENTITY_TEST_TRUE(TEXT("The live mesh bounds grew"), Mesh->GetBounds().BoxExtent.X > BakedBounds.GetExtent().X * 1.5);
				// The asset is never rewritten in place; the baked box stays as the answer for anything that reads the asset before registration.
				ENTITY_TEST_TRUE(TEXT("The baked packed mesh bounds are unchanged"), PackedMesh->LocalBounds.GetExtent().Equals(BakedBounds.GetExtent()));
				ENTITY_TEST_TRUE(TEXT("The baked batch bounds are unchanged"), PackedMesh->Batches[0].LocalBounds.GetExtent().Equals(BakedBounds.GetExtent()));
				ENTITY_TEST_TRUE(TEXT("The primitive reports the live box to the scene"), GetBatchBounds(Mesh).BoxExtent.X > BakedBounds.GetExtent().X * 1.5);
				ENTITY_TEST_TRUE(TEXT("The entity reports the live local bounds"), UE::SceneGraphAPI::GetSelfLocalBounds(PackedMeshEntity.Entity).GetExtent().X > BakedBounds.GetExtent().X * 1.5);
			});

			It("KeepsTheFallbackBoundsOfAComponentDisabledAfterItsPartGrewInTheWorld", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FBox BakedBounds = PackedMesh->LocalBounds;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				TickWorld(2);

				FBoundedBox InWorldBox;
				PackedMeshEntity.MeshComponent->GetBoundedLocalBox(InWorldBox);
				ENTITY_TEST_TRUE(TEXT("The in-world bounds follow the grown part"), FBoundedBox::ToFBox(InWorldBox).GetExtent().X > BakedBounds.GetExtent().X * 1.5);

				// Disabling takes the implementation out of the world, so GetBoundedLocalBox answers from the cached fallback.
				PackedMeshEntity.MeshComponent->Disable();
				FBoundedBox FallbackBox;
				PackedMeshEntity.MeshComponent->GetBoundedLocalBox(FallbackBox);
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback matches the grown bounds"), FBoundedBox::ToFBox(FallbackBox).Equals(FBoundedBox::ToFBox(InWorldBox), 1.0));
			});

			It("KeepsTheFallbackBoundsOfAComponentDisabledAfterARefreshFromParts", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FBox BakedBounds = PackedMesh->LocalBounds;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				FinishBuild(Mesh);
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				TickWorld(2);

				FBoundedBox InWorldBox;
				PackedMeshEntity.MeshComponent->GetBoundedLocalBox(InWorldBox);
				ENTITY_TEST_TRUE(TEXT("The in-world bounds follow the refreshed packed mesh"), FBoundedBox::ToFBox(InWorldBox).GetExtent().X > BakedBounds.GetExtent().X * 1.5);

				PackedMeshEntity.MeshComponent->Disable();
				FBoundedBox FallbackBox;
				PackedMeshEntity.MeshComponent->GetBoundedLocalBox(FallbackBox);
				ENTITY_TEST_TRUE(TEXT("The out-of-world fallback matches the refreshed bounds"), FBoundedBox::ToFBox(FallbackBox).Equals(FBoundedBox::ToFBox(InWorldBox), 1.0));
			});
		});

		Describe("SlotResolution", [this]()
		{
			It("KeepsEachOverrideOnItsOwnSlotWhenTwoSlotsShareAName", [this]()
			{
				UStaticMesh* Mesh = MakeMeshWithSlotNames(TEXT("SM_TreeDuplicateNames"), TEXT("Wood"), TEXT("Wood"), TEXT("Metal"));
				ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
				ENTITY_TEST_TRUE(TEXT("Slots 0 and 1 share a name"), Mesh->GetStaticMaterials()[0].MaterialSlotName == Mesh->GetStaticMaterials()[1].MaterialSlotName);

				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const int32 SnowIndex = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The override baked to a unique index"), SnowIndex != INDEX_NONE);

				const int32 ResolvedSlot0 = PackedMesh->Batches[0].ResolveUniqueMaterial(*Mesh, 0);
				const int32 ResolvedSlot1 = PackedMesh->Batches[0].ResolveUniqueMaterial(*Mesh, 1);
				ENTITY_TEST_EQUAL(TEXT("Slot 0 was never overridden"), INDEX_NONE, ResolvedSlot0);
				ENTITY_TEST_EQUAL(TEXT("Slot 1 still resolves to its own override, not slot 0's"), SnowIndex, ResolvedSlot1);

				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_TRUE(TEXT("Slot 1 renders the override"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("Slot 0 renders its own mesh default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == BarkMaterial);
				ENTITY_TEST_TRUE(TEXT("Slot 2 renders its own mesh default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 2) == MossMaterial);

				// RefreshFromParts rebuilds the table from the live slots the same way a bake does, so the name
				// collision that loses the override at bake time has to be checked again after a refresh.
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				const int32 SnowIndexAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The override survives the refresh"), SnowIndexAfterRefresh != INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("The table still carries the override on slot 1 after the refresh"), SnowIndexAfterRefresh, PackedMesh->Batches[0].MaterialSlotToUniqueMaterial[1]);
				ENTITY_TEST_TRUE(TEXT("Slot 0 does not pick up the override after the refresh"), PackedMesh->Batches[0].MaterialSlotToUniqueMaterial[0] != SnowIndexAfterRefresh);
			});

			It("KeepsEachOverrideOnItsOwnSlotWhenSlotNamesAreNone", [this]()
			{
				UStaticMesh* Mesh = MakeMeshWithSlotNames(TEXT("SM_TreeNoSlotNames"), NAME_None, NAME_None, NAME_None);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
				ENTITY_TEST_TRUE(TEXT("Slot names are all None"), Mesh->GetStaticMaterials()[0].MaterialSlotName.IsNone() && Mesh->GetStaticMaterials()[1].MaterialSlotName.IsNone() && Mesh->GetStaticMaterials()[2].MaterialSlotName.IsNone());

				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const int32 SnowIndex = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The override baked to a unique index"), SnowIndex != INDEX_NONE);

				const int32 ResolvedSlot1 = PackedMesh->Batches[0].ResolveUniqueMaterial(*Mesh, 1);
				ENTITY_TEST_EQUAL(TEXT("Slot 1 still resolves to its own override even though every slot name is None"), SnowIndex, ResolvedSlot1);

				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_TRUE(TEXT("Slot 1 renders the override"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("Slot 0 renders its own mesh default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == BarkMaterial);
				ENTITY_TEST_TRUE(TEXT("Slot 2 renders its own mesh default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 2) == MossMaterial);
			});

			It("DoesNotHandASlotByPositionTheOverrideAnotherSlotClaimsByName", [this]()
			{
				UStaticMesh* Mesh = MakeMeshWithSlotNames(TEXT("SM_TreeShiftedNames"), TEXT("Wood"), TEXT("Leaves"), TEXT("Metal"));
				ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
				UPackedMesh* PackedMesh = BuildPackedMeshWithOverride(*World, Mesh, 0, SnowMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const int32 SnowIndex = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The override baked against the Wood slot"), SnowIndex != INDEX_NONE && PackedMesh->Batches[0].MaterialSlotToUniqueMaterial[0] == SnowIndex);

				// Wood moves to slot 1, and slot 0 takes a name the bake never saw, so only its position ties it to the bake.
				TArray<FStaticMaterial> Renamed = Mesh->GetStaticMaterials();
				Renamed[0].MaterialSlotName = TEXT("Fresh");
				Renamed[1].MaterialSlotName = TEXT("Wood");
				Mesh->SetStaticMaterials(Renamed);
				FinishBuild(Mesh);

				ENTITY_TEST_EQUAL(TEXT("The Wood slot keeps its override by name"), SnowIndex, PackedMesh->Batches[0].ResolveUniqueMaterial(*Mesh, 1));
				ENTITY_TEST_EQUAL(TEXT("The renamed slot does not take the override the Wood slot claims"), INDEX_NONE, PackedMesh->Batches[0].ResolveUniqueMaterial(*Mesh, 0));

				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				const int32 SnowIndexAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The override survives the refresh"), SnowIndexAfterRefresh != INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("The refresh bakes the override on the Wood slot"), SnowIndexAfterRefresh, PackedMesh->Batches[0].MaterialSlotToUniqueMaterial[1]);
				ENTITY_TEST_EQUAL(TEXT("The refresh does not bake it on the renamed slot too"), INDEX_NONE, PackedMesh->Batches[0].MaterialSlotToUniqueMaterial[0]);
			});
		});

		Describe("SameNamedMaterialsAcrossParts", [this]()
		{
			It("KeepsASurvivingMaterialsSlotNameAndOverrideWhenASameNamedMaterialElsewhereIsRemoved", [this]()
			{
				// Two different material assets that both happen to be named M_Bark, the way /A/M_Bark and /B/M_Bark would collide.
				const FString PackageRoot = FString::Printf(TEXT("/Temp/PackedMeshStalenessTests/%s"), *FGuid::NewGuid().ToString());
				UPackage* PackageA = CreatePackage(*(PackageRoot / TEXT("A")));
				UPackage* PackageB = CreatePackage(*(PackageRoot / TEXT("B")));
				UMaterialInterface* MaterialA = MakeMaterialUnder(PackageA, TEXT("M_Bark"));
				UMaterialInterface* MaterialB = MakeMaterialUnder(PackageB, TEXT("M_Bark"));
				UMaterialInterface* OverrideForA = SnowMaterial;
				UMaterialInterface* OverrideForB = MakeMaterial(TEXT("M_Frost"));

				UStaticMesh* MeshA = MakeSlottedMesh(*World, TEXT("SM_TreeA"), MaterialA, LeavesMaterial, MossMaterial);
				UStaticMesh* MeshB = MakeSlottedMesh(*World, TEXT("SM_TreeB"), MaterialB, LeavesMaterial, MossMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh A built"), MeshA);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh B built"), MeshB);

				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ MeshA, MeshB });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const int32 BatchA = PackedMesh->Batches[0].Mesh == MeshA ? 0 : 1;
				const int32 BatchB = 1 - BatchA;

				// The path sort gives the two same-named materials adjacent suffixed names before anything is removed.
				const int32 IndexA = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialA);
				const int32 IndexB = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialB);
				ENTITY_TEST_TRUE(TEXT("Both same-named materials are unique entries"), IndexA != INDEX_NONE && IndexB != INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("The first material by path keeps the bare name"), IndexA, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")));
				ENTITY_TEST_EQUAL(TEXT("The second material by path gets the suffixed name"), IndexB, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark_1")));

				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				PackedMeshEntity.MeshComponent->SetMaterial(MakeVerseMaterial(*PackedMeshEntity.MeshComponent, OverrideForA), IndexA);
				PackedMeshEntity.MeshComponent->SetMaterial(MakeVerseMaterial(*PackedMeshEntity.MeshComponent, OverrideForB), IndexB);
				TickWorld(2);
				ENTITY_TEST_TRUE(TEXT("A's override paints A's Bark slot before the removal"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchA, 0) == OverrideForA);
				ENTITY_TEST_TRUE(TEXT("B's override paints B's Bark slot before the removal"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchB, 0) == OverrideForB);

				// A mesh change removes /A/M_Bark: A's Bark slot now defaults to the same material as B.
				ReassignSlotMaterial(MeshA, 0, MaterialB);
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				TickWorld(2);

				const int32 IndexBAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialB);
				ENTITY_TEST_TRUE(TEXT("B's material is still a unique entry"), IndexBAfterRefresh != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("A's material is gone from the unique set"), PackedMesh->UniqueMaterials.IndexOfByKey(MaterialA) == INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("The survivor keeps its own slot name instead of taking the freed bare name"), IndexBAfterRefresh, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark_1")));
				ENTITY_TEST_TRUE(TEXT("The bare name is not reassigned to the survivor"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")) == INDEX_NONE);

				ENTITY_TEST_TRUE(TEXT("B's own override still paints B's Bark slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchB, 0) == OverrideForB);
				ENTITY_TEST_FALSE(TEXT("A's override did not leak onto B's Bark slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchB, 0) == OverrideForA);
			});

			It("DoesNotHandANewMaterialTheNameFreedByARemovedMaterialInTheSameRefresh", [this]()
			{
				// /A/M_Bark is removed and /C/M_Bark is added in the same refresh: C must not take A's freed bare
				// name, or the still-live remap of A's old override would land on C instead of dropping cleanly.
				const FString PackageRoot = FString::Printf(TEXT("/Temp/PackedMeshStalenessTests/FreedName/%s"), *FGuid::NewGuid().ToString());
				UPackage* PackageA = CreatePackage(*(PackageRoot / TEXT("A")));
				UPackage* PackageB = CreatePackage(*(PackageRoot / TEXT("B")));
				UPackage* PackageC = CreatePackage(*(PackageRoot / TEXT("C")));
				UMaterialInterface* MaterialA = MakeMaterialUnder(PackageA, TEXT("M_Bark"));
				UMaterialInterface* MaterialB = MakeMaterialUnder(PackageB, TEXT("M_Bark"));
				UMaterialInterface* MaterialC = MakeMaterialUnder(PackageC, TEXT("M_Bark"));
				UMaterialInterface* OverrideForA = SnowMaterial;

				UStaticMesh* MeshA = MakeSlottedMesh(*World, TEXT("SM_TreeA"), MaterialA, LeavesMaterial, MossMaterial);
				UStaticMesh* MeshB = MakeSlottedMesh(*World, TEXT("SM_TreeB"), MaterialB, LeavesMaterial, MossMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh A built"), MeshA);
				ENTITY_TEST_NOT_NULL(TEXT("Mesh B built"), MeshB);

				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ MeshA, MeshB });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const int32 BatchA = PackedMesh->Batches[0].Mesh == MeshA ? 0 : 1;

				// Same starting point as the survivor case: A gets the bare name, B gets the suffixed one.
				const int32 IndexA = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialA);
				const int32 IndexB = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialB);
				ENTITY_TEST_TRUE(TEXT("Both same-named materials are unique entries"), IndexA != INDEX_NONE && IndexB != INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("A keeps the bare name before the refresh"), IndexA, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")));
				ENTITY_TEST_EQUAL(TEXT("B gets the suffixed name before the refresh"), IndexB, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark_1")));

				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				PackedMeshEntity.MeshComponent->SetMaterial(MakeVerseMaterial(*PackedMeshEntity.MeshComponent, OverrideForA), IndexA);
				TickWorld(2);
				ENTITY_TEST_TRUE(TEXT("A's override paints A's Bark slot before the refresh"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchA, 0) == OverrideForA);

				// A's part is repointed at a brand-new material C that was never part of this packed mesh before,
				// removing A and adding C in the same refresh.
				TickWorld(1);
				TestBatchProxyDraws(BatchA, MeshA, 0, OverrideForA, MaterialC);
				ReassignSlotMaterial(MeshA, 0, MaterialC);
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				TickWorld(2);
				TestBatchProxyRebuilt(BatchA, MeshA, 0, MaterialC);

				const int32 IndexCAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialC);
				const int32 IndexBAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(MaterialB);
				ENTITY_TEST_TRUE(TEXT("C's material is a unique entry"), IndexCAfterRefresh != INDEX_NONE);
				ENTITY_TEST_TRUE(TEXT("A's material is gone from the unique set"), PackedMesh->UniqueMaterials.IndexOfByKey(MaterialA) == INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("B's slot name is unaffected"), IndexBAfterRefresh, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark_1")));
				ENTITY_TEST_TRUE(TEXT("The bare name freed by A is not reused for C in this refresh"), PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark")) == INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("C gets its own fresh name instead of A's freed one"), IndexCAfterRefresh, PackedMesh->GetUniqueMaterialSlotIndex(TEXT("M_Bark_2")));

				ENTITY_TEST_TRUE(TEXT("C renders its own default material"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchA, 0) == MaterialC);
				ENTITY_TEST_FALSE(TEXT("A's override did not leak onto C's slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, BatchA, 0) == OverrideForA);
			});
		});

		Describe("RenderStateDuringCompile", [this]()
		{
			It("TakesAMaterialChangeOnABatchWhosePartIsCompiling", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				IPrimitiveComponent* Primitive = FindPrimitiveOf(Mesh);
				ENTITY_TEST_NOT_NULL(TEXT("The batch exists"), Primitive);

				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_FALSE(TEXT("The rebuild took the batch out of the scene"), Primitive->IsRenderStateCreated());
				ENTITY_TEST_TRUE(TEXT("The build worker finished"), WaitForBuildWorker(Mesh));
				ENTITY_TEST_TRUE(TEXT("The build still has to complete on the game thread"), Mesh->IsCompiling());

				// The worker has released the material list by now, so resolving the new override does not complete the build.
				const int32 LeavesUnique = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
				ENTITY_TEST_TRUE(TEXT("Leaves is a unique material"), LeavesUnique != INDEX_NONE);
				PackedMeshEntity.MeshComponent->SetMaterial(MakeVerseMaterial(*PackedMeshEntity.MeshComponent, SnowMaterial), LeavesUnique);
				TickWorld(1);
				ENTITY_TEST_FALSE(TEXT("The frame consumed the render state request"), Primitive->IsRenderStateDirty());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The batch is back in the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_TRUE(TEXT("The Leaves slot renders the new material"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);
			});

			It("TakesAnAppearanceChangeOnABatchWhosePartIsCompiling", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				IPrimitiveComponent* Primitive = FindPrimitiveOf(Mesh);
				ENTITY_TEST_NOT_NULL(TEXT("The batch exists"), Primitive);
				ENTITY_TEST_FALSE(TEXT("The baked batch does not ask for custom depth"), DescribesCustomDepth(Primitive));

				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_FALSE(TEXT("The rebuild took the batch out of the scene"), Primitive->IsRenderStateCreated());
				ENTITY_TEST_TRUE(TEXT("The build worker finished"), WaitForBuildWorker(Mesh));
				ENTITY_TEST_TRUE(TEXT("The build still has to complete on the game thread"), Mesh->IsCompiling());

				// An appearance change reads nothing from the part, so nothing completes the build before the frame.
				PackedMeshEntity.MeshComponent->SetRenderCustomDepth(true);
				TickWorld(1);
				ENTITY_TEST_FALSE(TEXT("The frame consumed the render state request"), Primitive->IsRenderStateDirty());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The batch is back in the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_FALSE(TEXT("The batch is clean"), Primitive->IsRenderStateDirty());
				ENTITY_TEST_TRUE(TEXT("The batch renders with custom depth"), DescribesCustomDepth(Primitive));
			});

			It("TakesAnAppearanceChangeOnAStaticMeshComponentWhoseMeshIsCompiling", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				if (!UE::PackedMeshTests::CanInspectSceneProxies(*this))
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakeStaticMeshEntity(Mesh);
				AddToScene();
				TickWorld(1);
				IPrimitiveComponent* Primitive = FindPrimitiveOf(Mesh);
				ENTITY_TEST_NOT_NULL(TEXT("The static mesh render state exists"), Primitive);
				ENTITY_TEST_EQUAL(TEXT("The static mesh render state is a dependent of its mesh"), 1, CountObjectCacheDependents(Mesh));
				ENTITY_TEST_EQUAL(TEXT("The static mesh reached the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_FALSE(TEXT("The static mesh does not ask for custom depth"), DescribesCustomDepth(Primitive));

				// No reading of the mesh stands between this change and the frame, so the phase of the build does not matter.
				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_FALSE(TEXT("The rebuild took the render state out of the scene"), Primitive->IsRenderStateCreated());
				PackedMeshEntity.MeshComponent->SetRenderCustomDepth(true);
				TickWorld(1);
				ENTITY_TEST_FALSE(TEXT("The frame consumed the render state request"), Primitive->IsRenderStateDirty());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The static mesh is back in the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_TRUE(TEXT("The static mesh renders with custom depth"), DescribesCustomDepth(Primitive));
			});
		});

		Describe("PhysicsDeferral", [this]()
		{
			It("GivesABatchWhosePartCompilesAtRegistrationItsBodiesOnADedicatedServer", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);

				// A world without a net driver only reports the dedicated server net mode as a play-in-editor world.
				const TEnumAsByte<EWorldType::Type> PreviousWorldType = World->WorldType;
				World->WorldType = EWorldType::PIE;
				World->SetPlayInEditorInitialNetMode(NM_DedicatedServer);
				ON_SCOPE_EXIT
				{
					UE::PackedMeshTests::Shutdown(PackedMeshEntity, *World);
					World->SetPlayInEditorInitialNetMode(NM_Standalone);
					World->WorldType = PreviousWorldType;
				};
				ENTITY_TEST_TRUE(TEXT("The world runs as a dedicated server"), World->GetNetMode() == NM_DedicatedServer);

				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_TRUE(TEXT("The part is compiling when the entity registers"), Mesh->IsCompiling());
				AddToScene();
				ENTITY_TEST_EQUAL(TEXT("A dedicated server creates no batch render state"), 0, CountPrimitives(*PackedMeshEntity.MeshComponent));

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The batch collides once its part has compiled"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("PutsTheBodiesAtTheNewPoseWhenTheEntityMovedWhileThePartCompiled", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The baked bodies are hit at the origin"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				verse::transform_component* TransformComponent = PackedMeshEntity.Entity->GetComponentByType<verse::transform_component>();
				ENTITY_TEST_NOT_NULL(TEXT("The entity has a transform"), TransformComponent);
				TransformComponent->SetGlobalFTransform(FTransform(FQuat::Identity, FVector(0.0, 5000.0, 0.0)));
				TickWorld(1);
				ENTITY_TEST_TRUE(TEXT("The move was processed while the part was still compiling"), Mesh->IsCompiling());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);

				ENTITY_TEST_TRUE(TEXT("The bodies are hit at the new pose"), SweepDownAt(*World, FVector2D(0.0, 5000.0), Hit));
				ENTITY_TEST_FALSE(TEXT("No body is left at the old pose"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("HonoursQueryCollisionTurnedOffWhileThePartCompiled", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);
				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The baked bodies answer queries"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				PackedMeshEntity.MeshComponent->SetQueryable(Eaccessor{}, false);
				ENTITY_TEST_TRUE(TEXT("The change was made while the part was still compiling"), Mesh->IsCompiling());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);

				ENTITY_TEST_FALSE(TEXT("The rebuilt bodies no longer answer queries"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("HonoursQueryCollisionTurnedOnWhileThePartCompiled", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				PackedMeshEntity.MeshComponent->SetQueryable(Eaccessor{}, false);
				TickWorld(2);
				FHitResult Hit;
				ENTITY_TEST_FALSE(TEXT("Bodies that do not answer queries are not hit"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));

				StartRebuild(Mesh, FVector(1.5, 1.5, 1.5));
				PackedMeshEntity.MeshComponent->SetQueryable(Eaccessor{}, true);
				ENTITY_TEST_TRUE(TEXT("The change was made while the part was still compiling"), Mesh->IsCompiling());

				FStaticMeshCompilingManager::Get().FinishCompilation({ Mesh });
				TickWorld(2);

				ENTITY_TEST_TRUE(TEXT("The rebuilt bodies answer queries"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});

			It("CreatesTheBodiesOfADeferredBatchWhosePartCompletesItsBuildWhileTheComponentEntersThePhysicsScene", [this]()
			{
				if (!CanObserveRebuildInFlight())
				{
					return;
				}
				UStaticMesh* CompilingMesh = MakeSlottedMesh(*World, TEXT("SM_TreeCompiling"), BarkMaterial, LeavesMaterial, MossMaterial);
				UStaticMesh* IdleMesh = MakeSlottedMesh(*World, TEXT("SM_TreeIdle"), BarkMaterial, LeavesMaterial, MossMaterial);
				ENTITY_TEST_NOT_NULL(TEXT("Compiling part built"), CompilingMesh);
				ENTITY_TEST_NOT_NULL(TEXT("Idle part built"), IdleMesh);
				FPackedMeshBuildInput Input;
				FPackedMeshBuildInput::FInstance& CompilingInstance = Input.Instances.AddDefaulted_GetRef();
				CompilingInstance.Mesh = CompilingMesh;
				CompilingInstance.Transform = FTransform::Identity;
				FPackedMeshBuildInput::FInstance& IdleInstance = Input.Instances.AddDefaulted_GetRef();
				IdleInstance.Mesh = IdleMesh;
				IdleInstance.Transform = FTransform(FQuat::Identity, FVector(1000.0, 0.0, 0.0));
				UPackedMesh* PackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ENTITY_TEST_EQUAL(TEXT("One batch per part"), 2, PackedMesh->Batches.Num());
				const int32 CompilingBatchIndex = PackedMesh->Batches[0].Mesh == CompilingMesh ? 0 : 1;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);

				StartRebuild(CompilingMesh, FVector(1.5, 1.5, 1.5));
				ENTITY_TEST_TRUE(TEXT("The build worker finished"), WaitForBuildWorker(CompilingMesh));
				ENTITY_TEST_TRUE(TEXT("The build still has to complete on the game thread"), CompilingMesh->IsCompiling());

				// Completes the build right after the deferred batch's physics state is added, which is where reading the body
				// setup of a later batch completes it when that batch shares the part.
				bool bCompletedWhileEntering = false;
				UE::SceneGraph::PackedMesh::SetPhysicsStateCreatedCallbackForTest([CompilingMesh, CompilingBatchIndex, &bCompletedWhileEntering](int32 BatchIndex)
				{
					if (BatchIndex == CompilingBatchIndex && CompilingMesh->IsCompiling())
					{
						FStaticMeshCompilingManager::Get().FinishCompilation({ CompilingMesh });
						bCompletedWhileEntering = true;
					}
				});
				ON_SCOPE_EXIT
				{
					UE::SceneGraph::PackedMesh::SetPhysicsStateCreatedCallbackForTest(nullptr);
				};
				AddToScene();
				ENTITY_TEST_TRUE(TEXT("The build completed while the component entered the physics scene"), bCompletedWhileEntering);
				TickWorld(2);

				FHitResult Hit;
				ENTITY_TEST_TRUE(TEXT("The batch of the idle part collides"), SweepDownAt(*World, FVector2D(1000.0, 0.0), Hit));
				ENTITY_TEST_TRUE(TEXT("The deferred batch gets its bodies from the build that completed meanwhile"), SweepDownAt(*World, FVector2D(0.0, 0.0), Hit));
			});
		});

		Describe("SynchronousBuild", [this]()
		{
			It("RefreshesTheSlotMaterialsAfterASynchronousBuild", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshWithOverride(*World, Mesh, 1, SnowMaterial));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				ENTITY_TEST_TRUE(TEXT("The override paints the Leaves slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == SnowMaterial);

				// Leaves moves to slot 0. An error list makes the build synchronous, the way mesh import builds.
				TickWorld(1);
				TestBatchProxyDraws(0, Mesh, 0, BarkMaterial, SnowMaterial);
				TArray<FStaticMaterial> Swapped = Mesh->GetStaticMaterials();
				Swap(Swapped[0], Swapped[1]);
				Mesh->SetStaticMaterials(Swapped);
				TArray<FText> BuildErrors;
				Mesh->Build(false, &BuildErrors);
				ENTITY_TEST_FALSE(TEXT("The build completed synchronously"), Mesh->IsCompiling());
				TickWorld(2);
				TestBatchProxyRebuilt(0, Mesh, 0, SnowMaterial);

				ENTITY_TEST_EQUAL(TEXT("The batch is back in the scene"), ExpectedProxies(1), CountBatchProxies());
				ENTITY_TEST_TRUE(TEXT("The override follows the Leaves slot"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 0) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The Bark slot renders its live default"), GetRenderedSlotMaterial(*PackedMeshEntity.MeshComponent, 0, 1) == BarkMaterial);
			});

			It("RebuildsTheBodiesAfterASynchronousBuild", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);
				FHitResult BaselineHit;
				ENTITY_TEST_TRUE(TEXT("The baked bodies are hit at the origin"), SweepDownAt(*World, FVector2D(0.0, 0.0), BaselineHit));

				UBodySetup* BodySetup = Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
				ENTITY_TEST_NOT_NULL(TEXT("The mesh has a body setup"), BodySetup);
				FKBoxElem NewBox(100.0f, 100.0f, 100.0f);
				NewBox.Center = FVector(500.0, 0.0, 0.0);
				BodySetup->AggGeom.BoxElems.Add(NewBox);
				BodySetup->InvalidatePhysicsData();
				BodySetup->CreatePhysicsMeshes();
				TArray<FText> BuildErrors;
				Mesh->Build(false, &BuildErrors);
				ENTITY_TEST_FALSE(TEXT("The build completed synchronously"), Mesh->IsCompiling());
				TickWorld(2);

				ENTITY_TEST_EQUAL(TEXT("The live body setup carries the new box"), 1, Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup()->AggGeom.BoxElems.Num());
				FHitResult NewBoxHit;
				ENTITY_TEST_TRUE(TEXT("The bodies follow the new shape after a synchronous build"), SweepDownAt(*World, FVector2D(500.0, 0.0), NewBoxHit));
			});

			It("RefreshesTheComponentBoundsAfterASynchronousBuild", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FBox BakedBounds = PackedMesh->LocalBounds;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				TArray<FText> BuildErrors;
				Mesh->Build(false, &BuildErrors);
				ENTITY_TEST_FALSE(TEXT("The build completed synchronously"), Mesh->IsCompiling());
				TickWorld(2);

				const FBox BatchBox = GetBatchBounds(Mesh).GetBox();
				ENTITY_TEST_TRUE(TEXT("The batch bounds follow the rebuilt part"), BatchBox.GetExtent().X > BakedBounds.GetExtent().X * 1.5);
				// Bounds queries on the entity read the implementation's cached box rather than the batches' own boxes.
				const FBox ComponentBox = UE::SceneGraphAPI::GetSelfGlobalBounds(PackedMeshEntity.Entity);
				ENTITY_TEST_TRUE(TEXT("The component bounds follow the rebuilt part"), ComponentBox.GetExtent().X > BakedBounds.GetExtent().X * 1.5);
				ENTITY_TEST_TRUE(TEXT("The component bounds match the batch's live box"), ComponentBox.GetExtent().Equals(BatchBox.GetExtent(), 1.0) && ComponentBox.GetCenter().Equals(BatchBox.GetCenter(), 1.0));
			});

			// The batch of a component that is out of the world is no dependent of its part in the editor's object cache, so a
			// synchronous build of the part, which only reaches the dependents registered there, has to be picked up some other way.
			It("RefreshesTheBoundsOfADisabledComponentAfterASynchronousBuild", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FBox BakedBounds = PackedMesh->LocalBounds;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				PackedMeshEntity.MeshComponent->Disable();

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				TArray<FText> BuildErrors;
				Mesh->Build(false, &BuildErrors);
				ENTITY_TEST_FALSE(TEXT("The build completed synchronously"), Mesh->IsCompiling());

				PackedMeshEntity.MeshComponent->Enable();
				TickWorld(2);
				const FBox ComponentBox = UE::SceneGraphAPI::GetSelfGlobalBounds(PackedMeshEntity.Entity);
				ENTITY_TEST_TRUE(TEXT("The component bounds follow the part rebuilt while it was disabled"), ComponentBox.GetExtent().X > BakedBounds.GetExtent().X * 1.5);
			});

			// A part marked as garbage can be revived (an undone delete) and build again, so a batch destroyed in between must
			// not leave its listener behind on it.
			It("StopsListeningToAPartMarkedAsGarbageWhenTheBatchIsDestroyed", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(1);
				PackedMeshEntity.MeshComponent->Disable();
				ENTITY_TEST_TRUE(TEXT("The batch of the disabled component listens to the builds of its part"), Mesh->OnPostMeshBuild().IsBound());

				Mesh->MarkAsGarbage();
				UE::PackedMeshTests::Shutdown(PackedMeshEntity, *World);
				Mesh->ClearGarbage();
				ENTITY_TEST_FALSE(TEXT("The destroyed batch no longer listens to the builds of its revived part"), Mesh->OnPostMeshBuild().IsBound());
			});

			It("RebuildsTheBodiesOfAComponentGatedOutOfRenderingAfterASynchronousBuild", [this]()
			{
				WorldDetailModeCVar = MakeUnique<FScopedCVar<int32>>(TEXT("r.DetailMode"), 0);
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				PackedMeshEntity = MakePackedMeshEntity(*World, BuildPackedMeshFrom({ Mesh }));
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				PackedMeshEntity.MeshComponent->SetDetailMode(Edetail_mode::Epic);
				AddToScene();
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The detail mode keeps the batch out of the scene"), 0, CountBatchProxies());
				FHitResult BaselineHit;
				ENTITY_TEST_TRUE(TEXT("The baked bodies are hit at the origin"), SweepDownAt(*World, FVector2D(0.0, 0.0), BaselineHit));

				UBodySetup* BodySetup = Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
				ENTITY_TEST_NOT_NULL(TEXT("The mesh has a body setup"), BodySetup);
				FKBoxElem NewBox(100.0f, 100.0f, 100.0f);
				NewBox.Center = FVector(500.0, 0.0, 0.0);
				BodySetup->AggGeom.BoxElems.Add(NewBox);
				BodySetup->InvalidatePhysicsData();
				BodySetup->CreatePhysicsMeshes();
				TArray<FText> BuildErrors;
				Mesh->Build(false, &BuildErrors);
				ENTITY_TEST_FALSE(TEXT("The build completed synchronously"), Mesh->IsCompiling());
				TickWorld(2);

				FHitResult NewBoxHit;
				ENTITY_TEST_TRUE(TEXT("The bodies follow the new shape after a synchronous build"), SweepDownAt(*World, FVector2D(500.0, 0.0), NewBoxHit));
			});

			// A batch its own detail mode keeps out of the scene stays in the world, so the build reaches it, but the render state
			// a synchronous build creates once the part's bounds are final is not created for it.
			It("RefreshesTheComponentBoundsOfABatchGatedOutByItsOwnDetailModeAfterASynchronousBuild", [this]()
			{
				WorldDetailModeCVar = MakeUnique<FScopedCVar<int32>>(TEXT("r.DetailMode"), 0);
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				FPackedMeshBuildInput Input;
				FSoftISMComponentDescriptor Descriptor;
				Descriptor.DetailMode = DM_Epic;
				FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
				Instance.Mesh = Mesh;
				Instance.Transform = FTransform::Identity;
				Instance.DescriptorIndex = Input.AddDescriptor(Descriptor);
				UPackedMesh* PackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				const FBox BakedBounds = PackedMesh->LocalBounds;
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);
				AddToScene();
				TickWorld(2);
				ENTITY_TEST_EQUAL(TEXT("The batch's own detail mode keeps it out of the scene"), 0, CountBatchProxies());

				Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0, 2.0, 2.0);
				TArray<FText> BuildErrors;
				Mesh->Build(false, &BuildErrors);
				ENTITY_TEST_FALSE(TEXT("The build completed synchronously"), Mesh->IsCompiling());
				TickWorld(2);

				const FBox ComponentBox = UE::SceneGraphAPI::GetSelfGlobalBounds(PackedMeshEntity.Entity);
				ENTITY_TEST_TRUE(TEXT("The component bounds follow the rebuilt part"), ComponentBox.GetExtent().X > BakedBounds.GetExtent().X * 1.5);
			});
		});

		Describe("Warnings", [this]()
		{
			It("LogsTheSlotCountWarningOncePerPackedMeshAndBatchNotPerComponent", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				// Two independent entities render the same packed mesh, the way a Packed Level Actor or PCG scatter would.
				UE::PackedMeshTests::FPackedMeshEntity First = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), First.MeshComponent);
				UE::PackedMeshTests::FPackedMeshEntity Second = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Second.MeshComponent);
				UE::PackedMeshTests::AddToScene(First, *World);
				UE::PackedMeshTests::AddToScene(Second, *World);
				ON_SCOPE_EXIT
				{
					UE::PackedMeshTests::Shutdown(First, *World);
					UE::PackedMeshTests::Shutdown(Second, *World);
				};
				TickWorld(1);

				AddExpectedMessage(TEXT("was baked against 3 material slots"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);
				TArray<FStaticMaterial> Appended = Mesh->GetStaticMaterials();
				Appended.Add(FStaticMaterial(SnowMaterial, TEXT("Snow"), TEXT("Snow")));
				Mesh->SetStaticMaterials(Appended);
				FinishBuild(Mesh);
				TickWorld(2);

				TArray<FAutomationExpectedMessage> Messages;
				GetExpectedMessages(Messages, /*IncludeSuppressed=*/true, ELogVerbosity::Warning);
				const int32 MessageIndex = Messages.IndexOfByPredicate([](const FAutomationExpectedMessage& Message)
				{
					return Message.MessagePatternString == TEXT("was baked against 3 material slots");
				});
				ENTITY_TEST_TRUE(TEXT("The expected message was tracked"), MessageIndex != INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("One warning line covers both components sharing the batch"), 1, Messages.IsValidIndex(MessageIndex) ? Messages[MessageIndex].ActualNumberOfOccurrences : -1);
			});

			It("ReWarnsOfTheSlotCountMismatchAfterItIsResolvedAndRecurs", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				UE::PackedMeshTests::FPackedMeshEntity Subject = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				UE::PackedMeshTests::AddToScene(Subject, *World);
				ON_SCOPE_EXIT
				{
					UE::PackedMeshTests::Shutdown(Subject, *World);
				};
				TickWorld(1);

				AddExpectedMessage(TEXT("was baked against 3 material slots"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, -1);

				// Drift the slot count, then restore it, then drift it again; a cache that never clears on resolution
				// would only warn on the first drift and stay silent on the second.
				TArray<FStaticMaterial> WithAppendedSlot = Mesh->GetStaticMaterials();
				WithAppendedSlot.Add(FStaticMaterial(SnowMaterial, TEXT("Snow"), TEXT("Snow")));
				Mesh->SetStaticMaterials(WithAppendedSlot);
				FinishBuild(Mesh);
				TickWorld(2);

				TArray<FStaticMaterial> BackToBaseline = Mesh->GetStaticMaterials();
				BackToBaseline.SetNum(3);
				Mesh->SetStaticMaterials(BackToBaseline);
				FinishBuild(Mesh);
				TickWorld(2);

				TArray<FStaticMaterial> WithAppendedSlotAgain = Mesh->GetStaticMaterials();
				WithAppendedSlotAgain.Add(FStaticMaterial(SnowMaterial, TEXT("Snow"), TEXT("Snow")));
				Mesh->SetStaticMaterials(WithAppendedSlotAgain);
				FinishBuild(Mesh);
				TickWorld(2);

				TArray<FAutomationExpectedMessage> Messages;
				GetExpectedMessages(Messages, /*IncludeSuppressed=*/true, ELogVerbosity::Warning);
				const int32 MessageIndex = Messages.IndexOfByPredicate([](const FAutomationExpectedMessage& Message)
				{
					return Message.MessagePatternString == TEXT("was baked against 3 material slots");
				});
				ENTITY_TEST_TRUE(TEXT("The expected message was tracked"), MessageIndex != INDEX_NONE);
				ENTITY_TEST_EQUAL(TEXT("The mismatch warns again after being resolved and recurring"), 2, Messages.IsValidIndex(MessageIndex) ? Messages[MessageIndex].ActualNumberOfOccurrences : -1);
			});

			It("ReWarnsOfTheUnresolvedMaterialPropertyAfterItIsResolvedAndRecurs", [this]()
			{
				// The property comes from a Verse class generated against a specific bake, so reaching the cache through
				// a live property would need a fixture built against that bake; the hook drives the same cache the real
				// call site does, without needing one.
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);

				const FName PropertyName(TEXT("Bark"));
				ENTITY_TEST_TRUE(TEXT("An unresolved property warns the first time"), UE::SceneGraph::PackedMesh::ShouldReportUnresolvedMaterialPropertyForTest(*PackedMesh, PropertyName, /*bUnresolved=*/true));
				ENTITY_TEST_FALSE(TEXT("The same unresolved property does not warn again"), UE::SceneGraph::PackedMesh::ShouldReportUnresolvedMaterialPropertyForTest(*PackedMesh, PropertyName, /*bUnresolved=*/true));
				ENTITY_TEST_FALSE(TEXT("Once resolved, the property is quiet"), UE::SceneGraph::PackedMesh::ShouldReportUnresolvedMaterialPropertyForTest(*PackedMesh, PropertyName, /*bUnresolved=*/false));
				ENTITY_TEST_TRUE(TEXT("A cache that never cleared on resolution would stay silent here"), UE::SceneGraph::PackedMesh::ShouldReportUnresolvedMaterialPropertyForTest(*PackedMesh, PropertyName, /*bUnresolved=*/true));
			});
		});

		Describe("Refresh", [this]()
		{
			It("KeepsAnOverrideOnTheLeavesSlotAfterARefreshOnADedicatedServer", [this]()
			{
				UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
				UPackedMesh* PackedMesh = BuildPackedMeshFrom({ Mesh });
				PackedMeshEntity = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), PackedMeshEntity.MeshComponent);

				// A world without a net driver only reports the dedicated server net mode as a play-in-editor world.
				const TEnumAsByte<EWorldType::Type> PreviousWorldType = World->WorldType;
				World->WorldType = EWorldType::PIE;
				World->SetPlayInEditorInitialNetMode(NM_DedicatedServer);
				ON_SCOPE_EXIT
				{
					UE::PackedMeshTests::Shutdown(PackedMeshEntity, *World);
					World->SetPlayInEditorInitialNetMode(NM_Standalone);
					World->WorldType = PreviousWorldType;
				};
				ENTITY_TEST_TRUE(TEXT("The world runs as a dedicated server"), World->GetNetMode() == NM_DedicatedServer);

				AddToScene();
				ENTITY_TEST_EQUAL(TEXT("A dedicated server creates no batch render state"), 0, CountPrimitives(*PackedMeshEntity.MeshComponent));
				TickWorld(1);

				const int32 LeavesIndex = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
				ENTITY_TEST_TRUE(TEXT("Leaves slot exists"), LeavesIndex != INDEX_NONE);
				PackedMeshEntity.MeshComponent->SetMaterial(MakeVerseMaterial(*PackedMeshEntity.MeshComponent, SnowMaterial), LeavesIndex);

				// A material that sorts before every existing default enters the unique list and pushes Leaves to a new position.
				UMaterialInterface* AcornMaterial = MakeMaterial(TEXT("AAA_Acorn"));
				ReassignSlotMaterial(Mesh, 2, AcornMaterial);
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
				const int32 LeavesIndexAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
				ENTITY_TEST_TRUE(TEXT("Leaves moved to a new unique index"), LeavesIndexAfterRefresh != INDEX_NONE && LeavesIndexAfterRefresh != LeavesIndex);

				verse::material* OverrideAtNewIndex = PackedMeshEntity.MeshComponent->GetMaterial(LeavesIndexAfterRefresh);
				ENTITY_TEST_TRUE(TEXT("The override followed the Leaves slot to its new unique index on the dedicated server"), OverrideAtNewIndex != nullptr && OverrideAtNewIndex->GetMaterialInterface() == SnowMaterial);
			});
		});
	}
}

#endif // WITH_AUTOMATION_WORKER && WITH_EDITOR
