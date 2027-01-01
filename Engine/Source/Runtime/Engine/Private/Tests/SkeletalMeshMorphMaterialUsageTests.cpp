// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Animation/MorphTarget.h"
#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/World.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "MeshDescription.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderingThread.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshSceneProxy.h"
#include "SkinnedAssetCompiler.h"
#include "Tests/AutomationCommon.h"
#include "UObject/Package.h"

namespace UE::SkeletalMesh::MorphMaterialUsageTests
{
	/** Reads the material a proxy section draws with. Never instantiated. */
	struct FProxySectionAccess : FSkeletalMeshSceneProxy
	{
		static IMaterial* GetSectionMaterial(const FSkeletalMeshSceneProxy& Proxy, int32 LODIndex, int32 SectionIndex)
		{
			const auto LODSectionsMember = &FProxySectionAccess::LODSections;
			return (Proxy.*LODSectionsMember)[LODIndex].SectionElements[SectionIndex].Material;
		}
	};

	static UMaterial* MakeSkeletalMeshMaterial(bool bUsedWithMorphTargets)
	{
		UMaterial* Material = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
		const bool bUsedWithSkeletalMesh = true;
		Material->SetUsageByFlag(MATUSAGE_SkeletalMesh, bUsedWithSkeletalMesh);
		Material->SetUsageByFlag(MATUSAGE_MorphTargets, bUsedWithMorphTargets);
		Material->bAutomaticallySetUsageInEditor = false;
		Material->PostEditChange();
		return Material;
	}

	/** Two quads weighted to one bone, each in its own section: section N uses material slot N. */
	static USkeletalMesh* MakeTwoSectionMesh(TArray<FSkeletalMaterial>&& Materials)
	{
		const FName RootBoneName(TEXT("Root"));
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		{
			FReferenceSkeletonModifier Modifier(Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		FReferenceSkeleton RefSkeleton;
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		FMeshDescription MeshDescription;
		FSkeletalMeshAttributes Attributes(MeshDescription);
		Attributes.Register();

		const FBoneID BoneID = Attributes.CreateBone();
		Attributes.GetBoneNames().Set(BoneID, RootBoneName);
		Attributes.GetBoneParentIndices().Set(BoneID, INDEX_NONE);
		Attributes.GetBonePoses().Set(BoneID, FTransform::Identity);

		TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
		TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();
		const FVector2f Corners[] = { FVector2f(0.0f, 0.0f), FVector2f(1.0f, 0.0f), FVector2f(0.0f, 1.0f), FVector2f(1.0f, 1.0f) };
		const int32 NumSections = 2;
		for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
		{
			const FName SlotName = Materials[SectionIndex].ImportedMaterialSlotName;
			const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
			Attributes.GetPolygonGroupMaterialSlotNames().Set(PolygonGroupID, SlotName);

			TArray<FVertexInstanceID, TFixedAllocator<4>> Instances;
			for (const FVector2f& Corner : Corners)
			{
				const FVertexID VertexID = MeshDescription.CreateVertex();
				Positions[VertexID] = FVector3f(Corner.X * 10.0f + SectionIndex * 20.0f, Corner.Y * 10.0f, 0.0f);

				const FVertexInstanceID InstanceID = MeshDescription.CreateVertexInstance(VertexID);
				UVs.Set(InstanceID, 0, Corner);
				Normals[InstanceID] = FVector3f(0.0f, 0.0f, 1.0f);
				Tangents[InstanceID] = FVector3f(1.0f, 0.0f, 0.0f);
				BinormalSigns[InstanceID] = 1.0f;
				Instances.Add(InstanceID);
			}

			MeshDescription.CreateTriangle(PolygonGroupID, { Instances[0], Instances[3], Instances[1] });
			MeshDescription.CreateTriangle(PolygonGroupID, { Instances[0], Instances[2], Instances[3] });
		}

		FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
		const UE::AnimationCore::FBoneWeight RootWeight(0, 1.0f);
		for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
		{
			SkinWeights.Set(VertexID, MakeArrayView(&RootWeight, 1));
		}

		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		Mesh->PreEditChange(nullptr);
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		Mesh->SetRefSkeleton(RefSkeleton);
		Mesh->CalculateInvRefMatrices();
		Mesh->SetMaterials(MoveTemp(Materials));

		FSkeletalMeshLODInfo& LODInfo = Mesh->AddLODInfo();
		LODInfo.BuildSettings.bRecomputeNormals = false;
		LODInfo.BuildSettings.bRecomputeTangents = false;
		Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());
		Mesh->CreateMeshDescription(0, MoveTemp(MeshDescription));
		Mesh->CommitMeshDescription(0);
		Mesh->PostEditChange();
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
		return Mesh;
	}

	enum class EMorphOrder
	{
		RemappedSectionOnly,
		RemappedSectionAfterMorphUsageSection,
	};

	/**
	 * Section 0 draws slot 0 and section 1 draws slot 2 through the LOD material map. Slots 0 and 1 have the morph target usage, slot 2 doesn't,
	 * so only a morph that reaches section 1 makes it fall back.
	 */
	static bool RunRemappedSectionCase(FAutomationTestBase& Test, EMorphOrder MorphOrder)
	{
		if (!FApp::CanEverRender())
		{
			Test.AddInfo(TEXT("Skipped: this process doesn't render."));
			return true;
		}

		const bool bUsedWithMorphTargets = true;
		const bool bNotUsedWithMorphTargets = false;
		UMaterial* MaterialWithMorphUsage = MakeSkeletalMeshMaterial(bUsedWithMorphTargets);
		UMaterial* MaterialWithoutMorphUsage = MakeSkeletalMeshMaterial(bNotUsedWithMorphTargets);
		TArray<FSkeletalMaterial> Materials;
		Materials.Emplace(MaterialWithMorphUsage, FName(TEXT("Slot0")), FName(TEXT("Slot0")));
		Materials.Emplace(MaterialWithMorphUsage, FName(TEXT("Slot1")), FName(TEXT("Slot1")));
		Materials.Emplace(MaterialWithoutMorphUsage, FName(TEXT("Remapped")), FName(TEXT("Remapped")));
		USkeletalMesh* Mesh = MakeTwoSectionMesh(MoveTemp(Materials));
		const int32 LODIndex = 0;
		if (!Test.TestEqual(TEXT("The generated mesh has two sections"), Mesh->GetResourceForRendering()->LODRenderData[LODIndex].RenderSections.Num(), 2))
		{
			return false;
		}

		Mesh->GetLODInfo(LODIndex)->LODMaterialMap = { 0, 2 };
		Mesh->SetMorphTargetNames({ FName("MorphUsageSectionMorph"), FName("RemappedSectionMorph") });
		TArray<FMorphTargetLODRenderMetadata>& MorphMetadata = Mesh->GetResourceForRendering()->LODRenderData[LODIndex].MorphTargetMetadata;
		MorphMetadata.SetNum(2);
		MorphMetadata[0].SectionIndices = { 0 };
		MorphMetadata[0].NumDeltas = 1;
		MorphMetadata[1].SectionIndices = { 1 };
		MorphMetadata[1].NumDeltas = 1;

		FTestWorldWrapper WorldWrapper;
		if (!WorldWrapper.CreateTestWorld(EWorldType::Editor))
		{
			Test.AddError(TEXT("Failed to create the test world."));
			return false;
		}

		UWorld* World = WorldWrapper.GetTestWorld();
		USkeletalMeshComponent* Component = NewObject<USkeletalMeshComponent>(World, NAME_None, RF_Transient);
		Component->SetSkeletalMeshAsset(Mesh);
		Component->RegisterComponentWithWorld(World);
		World->SendAllEndOfFrameUpdates();
		FlushRenderingCommands();

		const FPrimitiveSceneProxy* SceneProxy = Component->SceneProxy;
		if (!Test.TestTrue(TEXT("The component renders with a skeletal mesh proxy"), SceneProxy && !SceneProxy->IsNaniteMesh()))
		{
			Component->UnregisterComponent();
			return false;
		}

		const FSkeletalMeshSceneProxy* Proxy = static_cast<const FSkeletalMeshSceneProxy*>(SceneProxy);
		IMaterial* RemappedBeforeMorph = nullptr;
		ENQUEUE_RENDER_COMMAND(GetSectionMaterialBeforeMorph)([Proxy, LODIndex, &RemappedBeforeMorph](FRHICommandListImmediate&)
		{
			RemappedBeforeMorph = FProxySectionAccess::GetSectionMaterial(*Proxy, LODIndex, 1);
		});
		FlushRenderingCommands();

		if (MorphOrder == EMorphOrder::RemappedSectionAfterMorphUsageSection)
		{
			Component->ActiveMorphTargets.Add(0, 0);
			Component->UpdateMorphMaterialUsageOnProxy();
			FlushRenderingCommands();
		}

		Component->ActiveMorphTargets.Add(1, 0);
		Component->UpdateMorphMaterialUsageOnProxy();
		FlushRenderingCommands();

		IMaterial* MorphUsageWithMorph = nullptr;
		IMaterial* RemappedWithMorph = nullptr;
		ENQUEUE_RENDER_COMMAND(GetSectionMaterialsWithMorph)([Proxy, LODIndex, &MorphUsageWithMorph, &RemappedWithMorph](FRHICommandListImmediate&)
		{
			MorphUsageWithMorph = FProxySectionAccess::GetSectionMaterial(*Proxy, LODIndex, 0);
			RemappedWithMorph = FProxySectionAccess::GetSectionMaterial(*Proxy, LODIndex, 1);
		});
		FlushRenderingCommands();

		UMaterial* DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
		Test.TestTrue(TEXT("The remapped section draws its remapped material before morphing"), RemappedBeforeMorph == MaterialWithoutMorphUsage);
		Test.TestTrue(TEXT("The morphed remapped section falls back to the default material"), RemappedWithMorph == DefaultMaterial);
		Test.TestTrue(TEXT("The section whose material has the morph target usage keeps it"), MorphUsageWithMorph == MaterialWithMorphUsage);

		Component->ActiveMorphTargets.Reset();
		Component->UnregisterComponent();
		return true;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshMorphMaterialUsageRemapTest, "System.Engine.SkeletalMesh.MorphMaterialUsage.RemappedSectionMaterialFallsBackWithoutMorphUsage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshMorphMaterialUsageRemapTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMesh::MorphMaterialUsageTests;
	return RunRemappedSectionCase(*this, EMorphOrder::RemappedSectionOnly);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSkeletalMeshMorphMaterialUsageLaterMorphTest, "System.Engine.SkeletalMesh.MorphMaterialUsage.MaterialReachedByLaterMorphFallsBack",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshMorphMaterialUsageLaterMorphTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMesh::MorphMaterialUsageTests;
	return RunRemappedSectionCase(*this, EMorphOrder::RemappedSectionAfterMorphUsageSection);
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
