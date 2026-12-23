// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// ==================================================================================================================================================================================================
// Packed mesh materials - Test Suite (SceneGraph.PackedMesh.Materials)
//
// Material slots, SetMaterial overrides, in-place rebuild remapping and refresh-from-parts undo/redo.
// Fixtures are cube packed meshes in a game world; undo tests use standalone assets.
// Group 5 is its own spec, FPackedMeshMaterialUndoSpec, in the editor context only: undo and redo need GEditor's transaction buffer.
//
// Tests (12):
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
// | Group | Test                                                                                          | What it verifies                                         | World | Packed mesh         |
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
// | 1     | Slots.ExposesOneSlotPerUniqueMaterial                                                         | 2 unique materials -> 2 component slots and slot names   | Game  | Builder, transient  |
// | 1     | Slots.BatchesStartWithTheirBakedMaterials                                                     | Added to scene -> batches use default and override       | Game  | Builder, transient  |
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
// | 2     | SetMaterial.MarksOnlyReferencingBatchesDirty                                                  | SetMaterial on override slot -> only that batch dirty    | Game  | Builder, transient  |
// | 2     | SetMaterial.SwapsTheMaterialInEveryReferencingBatchAfterTheFlush                              | Override slot set to default -> both batches use default | Game  | Builder, transient  |
// | 2     | SetMaterial.SwapsTheMaterialWhenSetOnASlotThatResolvedThroughTheMeshDefault                   | Set default slot -> fallback batch swaps, override kept  | Game  | Builder, transient  |
// | 2     | SetMaterial.KeepsAReplacedMaterialAliveUntilTheProxyThatDrawsItIsRebuilt                      | Replace, GC -> kept; rebuild, GC -> released             | Game  | Builder, transient  |
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
// | 3     | RebuildInPlace.KeepsAnOverrideOnItsMaterialWhenTheRebuildAddsASameNamedMaterialThatSortsFirst | Rebuild adds same-name material first -> override stays  | Game  | Builder, transient  |
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
// | 4     | RefreshFromPartsUndo.CreatesAStandalonePackedMeshTransactionalLikeAFactoryMadeAsset           | Standalone build -> public, standalone, transactional    | Game  | Builder, standalone |
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
// | 5     | RefreshFromPartsUndo.RestoresTheAssetAndTheLiveBatchesOnUndoAndRedoOfARefresh                 | Refresh, undo, redo -> asset and overrides restored      | Game  | Builder, standalone |
// | 5     | RefreshFromPartsUndo.LosesAnOverrideOnAMaterialTheRefreshRemovedEvenAfterTheUndo              | Refresh drops Moss, undo -> Moss override not restored   | Game  | Builder, standalone |
// | 5     | RefreshFromPartsUndo.ReleasesTheMaterialSnapshotsOfOverridesARefreshAndItsUndoAndRedoRemap    | Refresh, undo, redo remaps -> no snapshot left behind    | Game  | Builder, standalone |
// | 5     | RefreshFromPartsUndo.UndoesARefreshOfAStandalonePackedMeshSavedWithoutTheTransactionalFlag    | Non-transactional asset refresh -> undo restores it      | Game  | Builder, standalone |
// +-------+-----------------------------------------------------------------------------------------------+----------------------------------------------------------+-------+---------------------+
//
// ==================================================================================================================================================================================================

#include "Assets/AssetTypes.h"
#include "Components/ComponentInterfaces.h"
#include "Engine/CollisionProfile.h"
#include "Engine/EngineTypes.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "EntityTestUtils.h"
#include "EntityTypes.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/IMaterial.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialRenderProxy.h"
#include "NaniteSceneProxy.h"
#include "PackedMesh.h"
#include "PackedMeshBuilder.h"
#include "PackedMeshTestHelpers.h"
#include "MeshEntityComponent.h"
#include "Misc/AutomationTest.h"
#include "Misc/Guid.h"
#include "Misc/ScopeExit.h"
#include "PhysicsEngine/BodyInstance.h"
#include "PrimitiveSceneProxy.h"
#include "StaticMeshSceneProxy.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

#if WITH_AUTOMATION_WORKER && WITH_EDITOR

// UnrealEd is only a private dependency of this module when Target.bBuildEditor, so these includes
// must stay below the guard to keep this file compiling for non-editor targets.
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Engine/StaticMeshSourceData.h"
#include "ScopedTransaction.h"
#include "StaticMeshEditorData.h"

#if WITH_EDITOR
#include "Materials/MaterialInstanceConstantBuildData.h"
#endif

namespace FPackedMeshMaterialTests
{
	using namespace UE::PackedMeshTests;

	/** Every field a refresh from parts rewrites, plus the bulk arrays and descriptor it must leave alone, as they stood at one point. */
	struct FPackedMeshSnapshot
	{
		explicit FPackedMeshSnapshot(const UPackedMesh& PackedMesh)
			: Batches(PackedMesh.Batches)
			, UniqueMaterials(PackedMesh.UniqueMaterials)
			, UniqueMaterialSlotNames(PackedMesh.UniqueMaterialSlotNames)
			, LocalBounds(PackedMesh.LocalBounds)
		{
		}

		TArray<FPackedMeshBatch> Batches;
		TArray<TObjectPtr<UMaterialInterface>> UniqueMaterials;
		TArray<FName> UniqueMaterialSlotNames;
		FBox LocalBounds;
	};

	/** Names of the parts of PackedMesh that differ from Snapshot; empty when everything matches. */
	static FString DescribeDifference(const UPackedMesh& PackedMesh, const FPackedMeshSnapshot& Snapshot)
	{
		TArray<FString> Differences;
		if (PackedMesh.UniqueMaterials != Snapshot.UniqueMaterials)
		{
			Differences.Add(TEXT("unique materials"));
		}
		if (PackedMesh.UniqueMaterialSlotNames != Snapshot.UniqueMaterialSlotNames)
		{
			Differences.Add(TEXT("unique material slot names"));
		}
		if (PackedMesh.LocalBounds != Snapshot.LocalBounds)
		{
			Differences.Add(TEXT("packed mesh bounds"));
		}
		if (PackedMesh.Batches.Num() != Snapshot.Batches.Num())
		{
			Differences.Add(TEXT("batch count"));
			return FString::Join(Differences, TEXT(", "));
		}

		for (int32 BatchIndex = 0; BatchIndex < PackedMesh.Batches.Num(); ++BatchIndex)
		{
			const FPackedMeshBatch& Live = PackedMesh.Batches[BatchIndex];
			const FPackedMeshBatch& Expected = Snapshot.Batches[BatchIndex];
			TArray<const TCHAR*> BatchDifferences;
			if (Live.MaterialSlotToUniqueMaterial != Expected.MaterialSlotToUniqueMaterial)
			{
				BatchDifferences.Add(TEXT("slot table"));
			}
			if (Live.MaterialSlotNames != Expected.MaterialSlotNames)
			{
				BatchDifferences.Add(TEXT("slot names"));
			}
			if (Live.LocalBounds != Expected.LocalBounds)
			{
				BatchDifferences.Add(TEXT("bounds"));
			}
			if (Live.SourceDigest != Expected.SourceDigest)
			{
				BatchDifferences.Add(TEXT("source digest"));
			}
			bool bTransformsMatch = Live.TransformPrecision == Expected.TransformPrecision && Live.CompressedTransforms.Num() == Expected.CompressedTransforms.Num() && Live.FullTransforms.Num() == Expected.FullTransforms.Num();
			for (int32 Index = 0; bTransformsMatch && Index < Live.CompressedTransforms.Num(); ++Index)
			{
				bTransformsMatch = Live.CompressedTransforms[Index].Equals(Expected.CompressedTransforms[Index], 0.0f);
			}
			for (int32 Index = 0; bTransformsMatch && Index < Live.FullTransforms.Num(); ++Index)
			{
				bTransformsMatch = Live.FullTransforms[Index].Equals(Expected.FullTransforms[Index], 0.0);
			}
			if (!bTransformsMatch)
			{
				BatchDifferences.Add(TEXT("transforms"));
			}
			if (Live.PerInstanceCustomData != Expected.PerInstanceCustomData)
			{
				BatchDifferences.Add(TEXT("custom data"));
			}
			if (Live.PerInstanceRandomIDs != Expected.PerInstanceRandomIDs)
			{
				BatchDifferences.Add(TEXT("random ids"));
			}
			if (!(Live.Descriptor == Expected.Descriptor))
			{
				BatchDifferences.Add(TEXT("descriptor"));
			}
			// The per-channel responses live in a transient container rebuilt from the serialized array, which a descriptor
			// comparison does not read.
			if (Live.Descriptor.BodyInstance.GetResponseToChannel(ECC_Pawn) != Expected.Descriptor.BodyInstance.GetResponseToChannel(ECC_Pawn) || Live.Descriptor.BodyInstance.GetResponseToChannel(ECC_WorldStatic) != Expected.Descriptor.BodyInstance.GetResponseToChannel(ECC_WorldStatic))
			{
				BatchDifferences.Add(TEXT("collision responses"));
			}
			if (!BatchDifferences.IsEmpty())
			{
				Differences.Add(FString::Printf(TEXT("batch %d (%s)"), BatchIndex, *FString::Join(BatchDifferences, TEXT(", "))));
			}
		}
		return FString::Join(Differences, TEXT(", "));
	}

	/**
	 * Named material instance of the engine default material, so a resolved material is identifiable by name. Outered to
	 * Outer, which lets two materials share a name.
	 */
	static UMaterialInterface* MakeNamedMaterial(UObject& Outer, const TCHAR* Name)
	{
		UMaterialInstanceConstant* Material = NewObject<UMaterialInstanceConstant>(&Outer, Name, RF_Transient);
		Material->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(UMaterial::GetDefaultMaterial(MD_Surface));
		return Material;
	}

	/**
	 * One instance of Mesh with custom data and an explicit per-channel collision response, built into its own package
	 * the way a converted asset is, so an undo also covers the bulk arrays and the descriptor's transient response
	 * container, not only the tables a refresh rewrites.
	 */
	static UPackedMesh* BuildStandalonePackedMesh(UStaticMesh* Mesh)
	{
		FPackedMeshBuildInput Input;
		FPackedMeshBuildInput::FInstance& Instance = Input.Instances.AddDefaulted_GetRef();
		Instance.Mesh = Mesh;
		Instance.Transform = FTransform::Identity;
		Instance.CustomData = { 0.25f, 0.75f };
		FSoftISMComponentDescriptor Descriptor;
		Descriptor.bUseDefaultCollision = false;
		Descriptor.BodyInstance.SetCollisionProfileName(UCollisionProfile::BlockAll_ProfileName);
		Descriptor.BodyInstance.SetResponseToChannel(ECC_Pawn, ECR_Ignore);
		Instance.DescriptorIndex = Input.AddDescriptor(Descriptor);
		UPackage* Package = CreatePackage(*FString::Printf(TEXT("/Temp/PackedMeshMaterialTests/PM_Undo_%s"), *FGuid::NewGuid().ToString()));
		return FPackedMeshBuilder::Build(Input, Package, FName("PM_Undo"));
	}

	BEGIN_DEFINE_SPEC(FPackedMeshMaterialSpec, "SceneGraph.PackedMesh.Materials", EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		UWorld* World = nullptr;
		FPackedMeshEntity Subject;
		UMaterialInterface* OverrideMaterial = nullptr;
		UMaterialInterface* CubeDefault = nullptr;

		/**
		 * Deterministic bake order sorts buckets by explicit-material path, and a real asset path always sorts before
		 * the "None" of an unset slot, so the overridden bucket lands first: batch 0 is the cube overridden with a
		 * distinct material, batch 1 is the cube left on its default material. Two unique materials.
		 */
		void MakeTwoMaterialSubject()
		{
			FPackedMeshBuildInput Input;
			FPackedMeshBuildInput::FInstance& Plain = Input.Instances.AddDefaulted_GetRef();
			Plain.Mesh = LoadCube();
			Plain.Transform = FTransform(FQuat::Identity, FVector(0.0, 0.0, 0.0));
			FPackedMeshBuildInput::FInstance& Overridden = Input.Instances.AddDefaulted_GetRef();
			Overridden.Mesh = LoadCube();
			Overridden.Transform = FTransform(FQuat::Identity, FVector(300.0, 0.0, 0.0));
			Overridden.MaterialOverrides.Add(OverrideMaterial);
			UPackedMesh* PackedMesh = FPackedMeshBuilder::Build(Input, GetTransientPackage());
			Subject = MakePackedMeshEntity(*World, PackedMesh);
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);

			ENTITY_TEST_TRUE(TEXT("Fixture materials are distinct"), CubeDefault != OverrideMaterial);
			ENTITY_TEST_EQUAL(TEXT("Two unique materials"), 2, Subject.PackedMesh->UniqueMaterials.Num());
		}

		IPrimitiveComponent* FindPrimitiveUsing(UMaterialInterface* Material)
		{
			IPrimitiveComponent* Found = nullptr;
			ForEachPrimitive(*Subject.MeshComponent, [&Found, Material](IPrimitiveComponent& Primitive)
			{
				TArray<UMaterialInterface*> Used;
				Primitive.GetUsedMaterials(Used);
				if (Used.Contains(Material))
				{
					Found = &Primitive;
				}
			});
			return Found;
		}
	END_DEFINE_SPEC(FPackedMeshMaterialSpec)

	void FPackedMeshMaterialSpec::Define()
	{
		BeforeEach([this]()
		{
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			OverrideMaterial = LoadSphere()->GetMaterial(0);
			CubeDefault = LoadCube()->GetMaterial(0);
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
		});

		AfterEach([this]()
		{
			Shutdown(Subject, *World);
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();
		});

		Describe("Slots", [this]()
		{
			It("ExposesOneSlotPerUniqueMaterial", [this]()
			{
				MakeTwoMaterialSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				ENTITY_TEST_EQUAL(TEXT("Component cache sized to the unique materials"), 2, Subject.MeshComponent->GetUENumMaterials());
				ENTITY_TEST_EQUAL(TEXT("Slot names are index-parallel"), 2, Subject.PackedMesh->UniqueMaterialSlotNames.Num());
			});

			It("BatchesStartWithTheirBakedMaterials", [this]()
			{
				MakeTwoMaterialSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				ENTITY_TEST_NOT_NULL(TEXT("A batch uses the cube default"), FindPrimitiveUsing(CubeDefault));
				ENTITY_TEST_NOT_NULL(TEXT("A batch uses the override"), FindPrimitiveUsing(OverrideMaterial));
			});
		});

		Describe("SetMaterial", [this]()
		{
			It("MarksOnlyReferencingBatchesDirty", [this]()
			{
				MakeTwoMaterialSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 1);

				IPrimitiveComponent* OverrideBatch = FindPrimitiveUsing(OverrideMaterial);
				IPrimitiveComponent* DefaultBatch = FindPrimitiveUsing(CubeDefault);
				ENTITY_TEST_NOT_NULL(TEXT("Override batch found"), OverrideBatch);
				ENTITY_TEST_NOT_NULL(TEXT("Default batch found"), DefaultBatch);
				ENTITY_TEST_TRUE(TEXT("Batches are distinct"), OverrideBatch != DefaultBatch);
				ENTITY_TEST_FALSE(TEXT("Override batch clean before"), OverrideBatch->IsRenderStateDirty());
				ENTITY_TEST_FALSE(TEXT("Default batch clean before"), DefaultBatch->IsRenderStateDirty());

				const int32 OverrideSlot = Subject.PackedMesh->UniqueMaterials.IndexOfByKey(OverrideMaterial);
				ENTITY_TEST_TRUE(TEXT("Override slot exists"), OverrideSlot != INDEX_NONE);
				Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, CubeDefault), OverrideSlot);

				ENTITY_TEST_TRUE(TEXT("Override batch dirty after material swap"), OverrideBatch->IsRenderStateDirty());
				ENTITY_TEST_FALSE(TEXT("Default batch untouched"), DefaultBatch->IsRenderStateDirty());
			});

			It("SwapsTheMaterialInEveryReferencingBatchAfterTheFlush", [this]()
			{
				MakeTwoMaterialSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 1);

				const int32 OverrideSlot = Subject.PackedMesh->UniqueMaterials.IndexOfByKey(OverrideMaterial);
				ENTITY_TEST_TRUE(TEXT("Override slot exists"), OverrideSlot != INDEX_NONE);
				Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, CubeDefault), OverrideSlot);
				TickWorld(*World, 2);

				ENTITY_TEST_TRUE(TEXT("Component reports the override in the slot"), Subject.MeshComponent->GetUEMaterial(OverrideSlot) == CubeDefault);
				ENTITY_TEST_NULL(TEXT("No batch uses the override material any more"), FindPrimitiveUsing(OverrideMaterial));
				int32 NumUsingDefault = 0;
				ForEachPrimitive(*Subject.MeshComponent, [&NumUsingDefault, this](IPrimitiveComponent& Primitive)
				{
					TArray<UMaterialInterface*> Used;
					Primitive.GetUsedMaterials(Used);
					NumUsingDefault += Used.Contains(CubeDefault) ? 1 : 0;
				});
				ENTITY_TEST_EQUAL(TEXT("Both batches now use the default"), 2, NumUsingDefault);
			});

			It("SwapsTheMaterialWhenSetOnASlotThatResolvedThroughTheMeshDefault", [this]()
			{
				// Batch 1 carries no explicit override, so its only slot resolves to CubeDefault through the
				// mesh-default fallback rather than through an entry in its own override table. Batch 0 already
				// carries an explicit override on that slot, baked to a separate unique material.
				MakeTwoMaterialSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 1);
				ENTITY_TEST_TRUE(TEXT("Batch 0 starts on the override"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 0) == OverrideMaterial);
				ENTITY_TEST_TRUE(TEXT("Batch 1 starts on the cube default"), GetRenderedSlotMaterial(*Subject.MeshComponent, 1, 0) == CubeDefault);

				// A third material, distinct from both the cube default and batch 0's override, so batch 0 still
				// rendering the override cannot be mistaken for it having picked up the new default-slot material.
				UMaterialInstanceConstant* ReplacementMaterialInstance = NewObject<UMaterialInstanceConstant>(World, TEXT("MI_Replacement"), RF_Transient);
				ReplacementMaterialInstance->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(UMaterial::GetDefaultMaterial(MD_Surface));
				UMaterialInterface* ReplacementMaterial = ReplacementMaterialInstance;
				ENTITY_TEST_TRUE(TEXT("Fixture materials are distinct"), ReplacementMaterial != OverrideMaterial && ReplacementMaterial != CubeDefault);

				const int32 DefaultSlot = Subject.PackedMesh->UniqueMaterials.IndexOfByKey(CubeDefault);
				ENTITY_TEST_TRUE(TEXT("Default slot exists"), DefaultSlot != INDEX_NONE);
				if (HasSceneProxies())
				{
					const FPrimitiveSceneProxy* BatchProxyBefore = GetBatchSceneProxy(*Subject.MeshComponent, 1);
					ENTITY_TEST_NOT_NULL(TEXT("Batch 1 had a proxy before the swap"), BatchProxyBefore);
					ENTITY_TEST_TRUE(TEXT("Batch 1's proxy draws the cube default before the swap"), DrawsMaterial(*BatchProxyBefore, CubeDefault));
				}
				Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, ReplacementMaterial), DefaultSlot);
				TickWorld(*World, 2);

				// The rendered slot material is read from the batch's state, not from its proxy, so with a renderer the proxy has to be
				// shown to draw the new material, or a batch still drawing the old one would pass.
				if (HasSceneProxies())
				{
					const FPrimitiveSceneProxy* BatchProxyAfter = GetBatchSceneProxy(*Subject.MeshComponent, 1);
					ENTITY_TEST_NOT_NULL(TEXT("Batch 1 has a proxy after the swap"), BatchProxyAfter);
					ENTITY_TEST_TRUE(TEXT("Batch 1's proxy draws the new material"), DrawsMaterial(*BatchProxyAfter, ReplacementMaterial));
					ENTITY_TEST_FALSE(TEXT("Batch 1's proxy no longer draws the cube default"), DrawsMaterial(*BatchProxyAfter, CubeDefault));
				}
				ENTITY_TEST_TRUE(TEXT("Batch 1 follows the new material through the same fallback slot"), GetRenderedSlotMaterial(*Subject.MeshComponent, 1, 0) == ReplacementMaterial);
				ENTITY_TEST_TRUE(TEXT("Batch 0 keeps rendering the override through its own table entry"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 0) == OverrideMaterial);
			});

			It("KeepsAReplacedMaterialAliveUntilTheProxyThatDrawsItIsRebuilt", [this]()
			{
				MakeTwoMaterialSubject();
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 1);
				const int32 OverrideSlot = Subject.PackedMesh->UniqueMaterials.IndexOfByKey(OverrideMaterial);
				ENTITY_TEST_TRUE(TEXT("Override slot exists"), OverrideSlot != INDEX_NONE);

				// Transient materials nothing but the component references, so a garbage collection reclaims the one it lets go of.
				const TWeakObjectPtr<UMaterialInterface> FirstMaterial = MakeNamedMaterial(*World, TEXT("M_First"));
				Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, FirstMaterial.Get()), OverrideSlot);
				TickWorld(*World, 1);
				ENTITY_TEST_TRUE(TEXT("Batch 0 renders the first material"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 0) == FirstMaterial.Get());
				const FPrimitiveSceneProxy* ProxyDrawingFirst = GetBatchSceneProxy(*Subject.MeshComponent, 0);
				if (HasSceneProxies())
				{
					ENTITY_TEST_NOT_NULL(TEXT("Batch 0 has a proxy drawing the first material"), ProxyDrawingFirst);
				}

				// The proxy keeps drawing the first material until the end of the frame rebuilds it.
				Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, MakeNamedMaterial(*World, TEXT("M_Second"))), OverrideSlot);
				ENTITY_TEST_TRUE(TEXT("Batch 0 resolves the second material"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 0) != FirstMaterial.Get());
				if (HasSceneProxies())
				{
					ENTITY_TEST_TRUE(TEXT("Batch 0 still has the proxy drawing the first material"), GetBatchSceneProxy(*Subject.MeshComponent, 0) == ProxyDrawingFirst);
				}
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
				ENTITY_TEST_TRUE(TEXT("The first material survives a garbage collection while the proxy drawing it lives"), FirstMaterial.IsValid());

				TickWorld(*World, 1);
				CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS, true);
				ENTITY_TEST_FALSE(TEXT("The first material is released once the proxy that drew it is rebuilt"), FirstMaterial.IsValid());
			});
		});

		Describe("RebuildInPlace", [this]()
		{
			It("KeepsAnOverrideOnItsMaterialWhenTheRebuildAddsASameNamedMaterialThatSortsFirst", [this]()
			{
				// The component moves its overrides across a rebuild by slot name, so a newcomer that sorts ahead of a
				// surviving material of the same name must not take over that name, or the override would move onto it.
				const FString PackageRoot = FString::Printf(TEXT("/Temp/PackedMeshMaterialTests/%s"), *FGuid::NewGuid().ToString());
				UPackage* PackageA = CreatePackage(*(PackageRoot / TEXT("A")));
				UPackage* PackageZ = CreatePackage(*(PackageRoot / TEXT("Z")));
				PackageA->SetFlags(RF_Transient);
				PackageZ->SetFlags(RF_Transient);
				UMaterialInterface* BarkA = MakeNamedMaterial(*PackageA, TEXT("Bark"));
				UMaterialInterface* BarkZ = MakeNamedMaterial(*PackageZ, TEXT("Bark"));
				UMaterialInterface* SnowMaterial = MakeNamedMaterial(*World, TEXT("M_Snow"));

				const FTransform Transforms[] = { FTransform::Identity };
				const TObjectPtr<UMaterialInterface> ZOverrides[] = { BarkZ };
				UPackedMesh* PackedMesh = BuildPackedMesh(World, LoadCube(), Transforms, ZOverrides);
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				Subject = MakePackedMeshEntity(*World, PackedMesh);
				ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
				AddToScene(Subject, *World);
				TickWorld(*World, 1);
				const int32 ZIndexBefore = PackedMesh->UniqueMaterials.IndexOfByKey(BarkZ);
				ENTITY_TEST_TRUE(TEXT("Bark slot exists"), ZIndexBefore != INDEX_NONE);
				Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, SnowMaterial), ZIndexBefore);
				TickWorld(*World, 2);

				FPackedMeshBuildInput NewInput;
				FPackedMeshBuildInput::FInstance& WithA = NewInput.Instances.AddDefaulted_GetRef();
				WithA.Mesh = LoadCube();
				WithA.Transform = FTransform(FQuat::Identity, FVector(300.0, 0.0, 0.0));
				WithA.MaterialOverrides.Add(BarkA);
				FPackedMeshBuildInput::FInstance& WithZ = NewInput.Instances.AddDefaulted_GetRef();
				WithZ.Mesh = LoadCube();
				WithZ.Transform = FTransform::Identity;
				WithZ.MaterialOverrides.Add(BarkZ);
				ENTITY_TEST_TRUE(TEXT("Rebuild reports success"), FPackedMeshBuilder::RebuildInPlace(NewInput, *PackedMesh));
				TickWorld(*World, 2);

				const int32 AIndex = PackedMesh->UniqueMaterials.IndexOfByKey(BarkA);
				const int32 ZIndex = PackedMesh->UniqueMaterials.IndexOfByKey(BarkZ);
				ENTITY_TEST_TRUE(TEXT("The newcomer sorts ahead of the surviving material"), AIndex != INDEX_NONE && ZIndex != INDEX_NONE && AIndex < ZIndex);
				ENTITY_TEST_TRUE(TEXT("The override stays on the surviving material"), Subject.MeshComponent->GetUEMaterial(ZIndex) == SnowMaterial);
				ENTITY_TEST_TRUE(TEXT("The newcomer does not inherit the override"), Subject.MeshComponent->GetUEMaterial(AIndex) != SnowMaterial);
			});
		});

		Describe("RefreshFromPartsUndo", [this]()
		{
			It("CreatesAStandalonePackedMeshTransactionalLikeAFactoryMadeAsset", [this]()
			{
				UPackedMesh* PackedMesh = BuildStandalonePackedMesh(LoadCube());
				ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
				ON_SCOPE_EXIT
				{
					PackedMesh->ClearFlags(RF_Standalone);
				};
				ENTITY_TEST_TRUE(TEXT("Still a public standalone asset"), PackedMesh->HasAllFlags(RF_Public | RF_Standalone));
				ENTITY_TEST_TRUE(TEXT("Transactional, so an edit to it can be undone"), PackedMesh->HasAnyFlags(RF_Transactional));
			});
		});
	}

	BEGIN_DEFINE_SPEC(FPackedMeshMaterialUndoSpec, "SceneGraph.PackedMesh.Materials.RefreshFromPartsUndo", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
		TUniquePtr<FEntityTestHelpers::FEntityTestContext> TestContext;
		UWorld* World = nullptr;
		FPackedMeshEntity Subject;
	END_DEFINE_SPEC(FPackedMeshMaterialUndoSpec)

	void FPackedMeshMaterialUndoSpec::Define()
	{
		BeforeEach([this]()
		{
			TestContext = MakeUnique<FEntityTestHelpers::FEntityTestContext>(EWorldType::Game);
			World = TestContext->TestWorld;
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(true);
		});

		AfterEach([this]()
		{
			Shutdown(Subject, *World);
			UE::SceneGraphUtil::SetIsTestingRuntimeFlow(false);
			World = nullptr;
			TestContext.Reset();
		});

		It("RestoresTheAssetAndTheLiveBatchesOnUndoAndRedoOfARefresh", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("The editor owns a transaction buffer"), GEditor);
			// Only this test's transaction may be on the buffer, so the undo below reverts it and nothing else.
			GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh undo test")));

			UMaterialInterface* BarkMaterial = MakeNamedMaterial(*World, TEXT("M_Bark"));
			UMaterialInterface* LeavesMaterial = MakeNamedMaterial(*World, TEXT("M_Leaves"));
			UMaterialInterface* MossMaterial = MakeNamedMaterial(*World, TEXT("M_Moss"));
			UMaterialInterface* SnowMaterial = MakeNamedMaterial(*World, TEXT("M_Snow"));
			UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
			ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
			UPackedMesh* PackedMesh = BuildStandalonePackedMesh(Mesh);
			ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
			ON_SCOPE_EXIT
			{
				// The buffer references the packed mesh, and a standalone asset is only collected once it stops being standalone.
				GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh undo test teardown")));
				Shutdown(Subject, *World);
				PackedMesh->ClearFlags(RF_Standalone);
			};
			ENTITY_TEST_TRUE(TEXT("The batch carries the explicit Pawn response the undo must keep"), PackedMesh->Batches[0].Descriptor.BodyInstance.GetResponseToChannel(ECC_Pawn) == ECR_Ignore);

			Subject = MakePackedMeshEntity(*World, PackedMesh);
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
			AddToScene(Subject, *World);
			TickWorld(*World, 1);
			const int32 LeavesIndex = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
			ENTITY_TEST_TRUE(TEXT("Leaves slot exists"), LeavesIndex != INDEX_NONE);
			Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, SnowMaterial), LeavesIndex);
			const int32 MossIndex = PackedMesh->UniqueMaterials.IndexOfByKey(MossMaterial);
			ENTITY_TEST_TRUE(TEXT("Moss slot exists"), MossIndex != INDEX_NONE);
			UMaterialInterface* FrostMaterial = MakeNamedMaterial(*World, TEXT("M_Frost"));
			Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, FrostMaterial), MossIndex);
			TickWorld(*World, 2);
			ENTITY_TEST_TRUE(TEXT("The override paints the Leaves surface before the refresh"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 1) == SnowMaterial);

			// A material that sorts before every other one enters the unique list and pushes Leaves to a new index, and
			// the larger rebuild moves the bounds and the digest as well.
			UMaterialInterface* AcornMaterial = MakeNamedMaterial(*World, TEXT("AAA_Acorn"));
			Mesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings.BuildScale3D = FVector(2.0);
			ReassignSlotMaterial(Mesh, 2, AcornMaterial);
			TickWorld(*World, 2);

			const FPackedMeshSnapshot BeforeRefresh(*PackedMesh);
			const bool bWasDirtyBeforeRefresh = PackedMesh->GetPackage()->IsDirty();
			{
				const FScopedTransaction Transaction(FText::FromString(TEXT("Refresh packed mesh")));
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
			}
			TickWorld(*World, 2);

			const FPackedMeshSnapshot AfterRefresh(*PackedMesh);
			const int32 LeavesIndexAfterRefresh = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
			ENTITY_TEST_TRUE(TEXT("The refresh moved Leaves to a new unique index"), LeavesIndexAfterRefresh != INDEX_NONE && LeavesIndexAfterRefresh != LeavesIndex);
			ENTITY_TEST_FALSE(TEXT("The refresh changed the asset"), DescribeDifference(*PackedMesh, BeforeRefresh).IsEmpty());
			ENTITY_TEST_TRUE(TEXT("The override followed Leaves to its new index"), Subject.MeshComponent->GetUEMaterial(LeavesIndexAfterRefresh) == SnowMaterial);
			for (int32 Index = 0; Index < Subject.MeshComponent->GetUENumMaterials(); ++Index)
			{
				ENTITY_TEST_TRUE(TEXT("The refresh dropped the override on Moss along with the material"), Subject.MeshComponent->GetUEMaterial(Index) != FrostMaterial);
			}

			ENTITY_TEST_TRUE(TEXT("The refresh can be undone"), GEditor->UndoTransaction());
			TickWorld(*World, 2);
			const FString UndoDifference = DescribeDifference(*PackedMesh, BeforeRefresh);
			if (!UndoDifference.IsEmpty())
			{
				AddError(FString::Printf(TEXT("Undo left the asset unlike it was before the refresh: %s"), *UndoDifference));
				return;
			}
			TArray<int32> StaleBatches;
			PackedMesh->FindStaleBatches(StaleBatches);
			ENTITY_TEST_EQUAL(TEXT("Undo makes the batch stale again, since its part still differs from the restored digest"), 1, StaleBatches.Num());
			ENTITY_TEST_EQUAL(TEXT("Undo restores the package dirty state"), bWasDirtyBeforeRefresh, PackedMesh->GetPackage()->IsDirty());
			ENTITY_TEST_EQUAL(TEXT("After undo the component cache matches the restored unique materials"), PackedMesh->UniqueMaterials.Num(), Subject.MeshComponent->GetUENumMaterials());
			ENTITY_TEST_TRUE(TEXT("Undo moves the override back to the Leaves index"), Subject.MeshComponent->GetUEMaterial(LeavesIndex) == SnowMaterial);
			// Any later material edit re-resolves every batch from the component cache; this one sets the material its
			// slot already renders, so only a cache that did not follow the undo can change what is drawn.
			const int32 BarkIndex = PackedMesh->UniqueMaterials.IndexOfByKey(BarkMaterial);
			ENTITY_TEST_TRUE(TEXT("Bark slot exists"), BarkIndex != INDEX_NONE);
			Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, BarkMaterial), BarkIndex);
			TickWorld(*World, 2);
			ENTITY_TEST_TRUE(TEXT("After undo the override still paints the Leaves surface"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 1) == SnowMaterial);

			ENTITY_TEST_TRUE(TEXT("The refresh can be redone"), GEditor->RedoTransaction());
			TickWorld(*World, 2);
			const FString RedoDifference = DescribeDifference(*PackedMesh, AfterRefresh);
			if (!RedoDifference.IsEmpty())
			{
				AddError(FString::Printf(TEXT("Redo left the asset unlike it was after the refresh: %s"), *RedoDifference));
				return;
			}
			PackedMesh->FindStaleBatches(StaleBatches);
			ENTITY_TEST_EQUAL(TEXT("Redo clears the staleness again"), 0, StaleBatches.Num());
			ENTITY_TEST_TRUE(TEXT("Redo dirties the package again"), PackedMesh->GetPackage()->IsDirty());
			ENTITY_TEST_EQUAL(TEXT("After redo the component cache matches the refreshed unique materials"), PackedMesh->UniqueMaterials.Num(), Subject.MeshComponent->GetUENumMaterials());
			ENTITY_TEST_TRUE(TEXT("Redo moves the override to the refreshed Leaves index"), Subject.MeshComponent->GetUEMaterial(LeavesIndexAfterRefresh) == SnowMaterial);
			ENTITY_TEST_TRUE(TEXT("Redo moves the Bark edit made after the undo along with its slot"), Subject.MeshComponent->GetUEMaterial(PackedMesh->UniqueMaterials.IndexOfByKey(BarkMaterial)) == BarkMaterial);
			ENTITY_TEST_TRUE(TEXT("After redo the override still paints the Leaves surface"), GetRenderedSlotMaterial(*Subject.MeshComponent, 0, 1) == SnowMaterial);
		});

		// Known limit: a refresh drops the override on a material it removes from the unique materials, and the component
		// cache keeps nothing an undo could bring back.
		It("LosesAnOverrideOnAMaterialTheRefreshRemovedEvenAfterTheUndo", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("The editor owns a transaction buffer"), GEditor);
			// Only this test's transaction may be on the buffer, so the undo below reverts it and nothing else.
			GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh undo limit test")));

			UMaterialInterface* BarkMaterial = MakeNamedMaterial(*World, TEXT("M_Bark"));
			UMaterialInterface* LeavesMaterial = MakeNamedMaterial(*World, TEXT("M_Leaves"));
			UMaterialInterface* MossMaterial = MakeNamedMaterial(*World, TEXT("M_Moss"));
			UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
			ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
			UPackedMesh* PackedMesh = BuildStandalonePackedMesh(Mesh);
			ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
			ON_SCOPE_EXIT
			{
				GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh undo limit test teardown")));
				Shutdown(Subject, *World);
				PackedMesh->ClearFlags(RF_Standalone);
			};

			Subject = MakePackedMeshEntity(*World, PackedMesh);
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
			AddToScene(Subject, *World);
			TickWorld(*World, 1);
			const int32 MossIndex = PackedMesh->UniqueMaterials.IndexOfByKey(MossMaterial);
			ENTITY_TEST_TRUE(TEXT("Moss slot exists"), MossIndex != INDEX_NONE);
			UMaterialInterface* FrostMaterial = MakeNamedMaterial(*World, TEXT("M_Frost"));
			Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, FrostMaterial), MossIndex);
			TickWorld(*World, 2);
			ENTITY_TEST_TRUE(TEXT("The override is on Moss before the refresh"), Subject.MeshComponent->GetUEMaterial(MossIndex) == FrostMaterial);

			// Replacing Moss on the part drops it from the unique materials, along with the override that sits on it.
			ReassignSlotMaterial(Mesh, 2, MakeNamedMaterial(*World, TEXT("AAA_Acorn")));
			TickWorld(*World, 2);
			{
				const FScopedTransaction Transaction(FText::FromString(TEXT("Refresh packed mesh")));
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
			}
			TickWorld(*World, 2);
			ENTITY_TEST_FALSE(TEXT("The refresh removed Moss from the unique materials"), PackedMesh->UniqueMaterials.Contains(MossMaterial));

			ENTITY_TEST_TRUE(TEXT("The refresh can be undone"), GEditor->UndoTransaction());
			TickWorld(*World, 2);
			ENTITY_TEST_TRUE(TEXT("Undo puts Moss back at its unique index"), PackedMesh->UniqueMaterials.IsValidIndex(MossIndex) && PackedMesh->UniqueMaterials[MossIndex] == MossMaterial);
			ENTITY_TEST_NULL(TEXT("An override on a material the refresh removed does not come back with the undo"), Subject.MeshComponent->GetUEMaterial(MossIndex));
		});

		It("ReleasesTheMaterialSnapshotsOfOverridesARefreshAndItsUndoAndRedoRemap", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("The editor owns a transaction buffer"), GEditor);
			GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh snapshot test")));

			UMaterialInterface* BarkMaterial = MakeNamedMaterial(*World, TEXT("M_Bark"));
			UMaterialInterface* LeavesMaterial = MakeNamedMaterial(*World, TEXT("M_Leaves"));
			UMaterialInterface* MossMaterial = MakeNamedMaterial(*World, TEXT("M_Moss"));
			UMaterialInterface* SnowMaterial = MakeNamedMaterial(*World, TEXT("M_Snow"));
			UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
			ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
			UPackedMesh* PackedMesh = BuildStandalonePackedMesh(Mesh);
			ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
			ON_SCOPE_EXIT
			{
				GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh snapshot test teardown")));
				Shutdown(Subject, *World);
				PackedMesh->ClearFlags(RF_Standalone);
			};

			Subject = MakePackedMeshEntity(*World, PackedMesh);
			ENTITY_TEST_NOT_NULL(TEXT("The packed mesh entity is created"), Subject.MeshComponent);
			AddToScene(Subject, *World);
			TickWorld(*World, 1);
			const int32 LeavesIndexBefore = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
			ENTITY_TEST_TRUE(TEXT("Leaves slot exists"), LeavesIndexBefore != INDEX_NONE);
			const int32 MossIndexBefore = PackedMesh->UniqueMaterials.IndexOfByKey(MossMaterial);
			ENTITY_TEST_TRUE(TEXT("Moss slot exists"), MossIndexBefore != INDEX_NONE);
			verse::material* SnowWrapper = MakeVerseMaterial(*Subject.MeshComponent, SnowMaterial);
			Subject.MeshComponent->SetMaterial(SnowWrapper, LeavesIndexBefore);
			verse::material* FrostWrapper = MakeVerseMaterial(*Subject.MeshComponent, MakeNamedMaterial(*World, TEXT("M_Frost")));
			Subject.MeshComponent->SetMaterial(FrostWrapper, MossIndexBefore);
			TickWorld(*World, 2);

			// Replacing Moss on the part drops the unique material the Frost override sits on, and a material that sorts
			// first moves Leaves, with the Snow override, to a new index; the undo and the redo each remap the cache again.
			ReassignSlotMaterial(Mesh, 2, MakeNamedMaterial(*World, TEXT("AAA_Acorn")));
			TickWorld(*World, 2);
			{
				const FScopedTransaction Transaction(FText::FromString(TEXT("Refresh packed mesh")));
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
			}
			TickWorld(*World, 2);
			ENTITY_TEST_TRUE(TEXT("The refresh can be undone"), GEditor->UndoTransaction());
			TickWorld(*World, 2);
			ENTITY_TEST_TRUE(TEXT("The refresh can be redone"), GEditor->RedoTransaction());
			TickWorld(*World, 2);
			const int32 LeavesIndex = PackedMesh->UniqueMaterials.IndexOfByKey(LeavesMaterial);
			ENTITY_TEST_TRUE(TEXT("The Snow override followed Leaves through every remap"), LeavesIndex != INDEX_NONE && Subject.MeshComponent->GetUEMaterial(LeavesIndex) == SnowMaterial);

			Subject.MeshComponent->SetMaterial(MakeVerseMaterial(*Subject.MeshComponent, BarkMaterial), LeavesIndex);

			// The component holds neither wrapper any more, so a new asset path on either is no longer a change under a live
			// snapshot. A registration any remap left behind makes SetAssetPath raise an ensure, which fails the test.
			FrostWrapper->SetAssetPath(BarkMaterial->GetPathName());
			SnowWrapper->SetAssetPath(BarkMaterial->GetPathName());
		});

		It("UndoesARefreshOfAStandalonePackedMeshSavedWithoutTheTransactionalFlag", [this]()
		{
			ENTITY_TEST_NOT_NULL(TEXT("The editor owns a transaction buffer"), GEditor);
			GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh undo test")));

			UMaterialInterface* BarkMaterial = MakeNamedMaterial(*World, TEXT("M_Bark"));
			UMaterialInterface* LeavesMaterial = MakeNamedMaterial(*World, TEXT("M_Leaves"));
			UMaterialInterface* MossMaterial = MakeNamedMaterial(*World, TEXT("M_Moss"));
			UStaticMesh* Mesh = MakeSlottedMesh(*World, TEXT("SM_Tree"), BarkMaterial, LeavesMaterial, MossMaterial);
			ENTITY_TEST_NOT_NULL(TEXT("Mesh built"), Mesh);
			UPackedMesh* PackedMesh = BuildStandalonePackedMesh(Mesh);
			ENTITY_TEST_NOT_NULL(TEXT("Packed mesh built"), PackedMesh);
			ON_SCOPE_EXIT
			{
				GEditor->ResetTransaction(FText::FromString(TEXT("PackedMesh refresh undo test teardown")));
				PackedMesh->ClearFlags(RF_Standalone);
			};
			// The flag is saved with the asset, so a packed mesh saved before standalone assets were created transactional loads without it.
			PackedMesh->ClearFlags(RF_Transactional);

			ReassignSlotMaterial(Mesh, 0, MakeNamedMaterial(*World, TEXT("M_Snow")));
			const FPackedMeshSnapshot BeforeRefresh(*PackedMesh);
			{
				const FScopedTransaction Transaction(FText::FromString(TEXT("Refresh packed mesh")));
				ENTITY_TEST_TRUE(TEXT("Refresh reports work done"), FPackedMeshBuilder::RefreshFromParts(*PackedMesh));
			}
			ENTITY_TEST_FALSE(TEXT("The refresh changed the asset"), DescribeDifference(*PackedMesh, BeforeRefresh).IsEmpty());

			ENTITY_TEST_TRUE(TEXT("The refresh can be undone"), GEditor->UndoTransaction());
			const FString UndoDifference = DescribeDifference(*PackedMesh, BeforeRefresh);
			if (!UndoDifference.IsEmpty())
			{
				AddError(FString::Printf(TEXT("Undo left the asset unlike it was before the refresh: %s"), *UndoDifference));
			}
		});
	}
}

#endif // WITH_AUTOMATION_WORKER && WITH_EDITOR
