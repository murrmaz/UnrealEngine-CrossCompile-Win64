// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Exporter/PVExportHelper.h"

#include <atomic>

#include "AssetViewUtils.h"
#include "DynamicWindImportData.h"
#include "IAssetTools.h"
#include "MaterialDomain.h"
#include "PCGCommon.h"
#include "PCGData.h"
#include "PCGDefaultExecutionSource.h"
#include "PCGGraph.h"
#include "PCGGraphExecutionInspection.h"
#include "PCGNode.h"
#include "PCGPin.h"
#include "ProceduralVegetation.h"
#include "ProceduralVegetationModule.h"
#include "RenderUtils.h"
#include "SkeletalMeshAttributes.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshResources.h"
#include "UDynamicMesh.h"

#include "Animation/Skeleton.h"

#include "AssetRegistry/AssetData.h"

#include "AssetUtils/MeshDescriptionUtil.h"

#include "Async/ParallelFor.h"

#include "Containers/Map.h"

#include "DataTypes/PVMeshData.h"

#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "DynamicMesh/DynamicVertexSkinWeightsAttribute.h"

#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshSourceData.h"

#include "Exporter/PVAssetHelpers.h"

#include "Facades/PVBoneFacade.h"
#include "Facades/PVPlantFacade.h"
#include "Facades/PVPointFacade.h"

#include "Graph/PCGStackContext.h"

#include "HAL/PlatformTLS.h"

#include "Helpers/PVAttributesHelper.h"
#include "Helpers/PVMeshBuffer.h"
#include "Helpers/PVPlantTraversalHelper.h"
#include "Helpers/PVUtilities.h"

#include "Materials/Material.h"

#include "Misc/NamePermissionList.h"
#include "Misc/OutputDeviceRedirector.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"

#include "Nodes/PVExportSettings.h"

#include "Params/PVExportParams.h"

#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"

#include "ProfilingDebugging/CpuProfilerTrace.h"

#include "UObject/NameTypes.h"
#include "UObject/UObjectGlobals.h"

#include "Utils/PVAttributes.h"

#define LOCTEXT_NAMESPACE "PVExportHelper"

namespace PV::Export::Internal
{
	int32 GetMaxMaterialID(const UE::Geometry::FDynamicMesh3& InMesh)
	{
		if (!InMesh.HasAttributes() || !InMesh.Attributes()->HasMaterialID())
		{
			return INDEX_NONE;
		}

		const UE::Geometry::FDynamicMeshMaterialAttribute& MaterialIDs = *InMesh.Attributes()->GetMaterialID();

		int32 MaxMaterialID = INDEX_NONE;
		for (const int32 TriangleID : InMesh.TriangleIndicesItr())
		{
			MaxMaterialID = FMath::Max(MaxMaterialID, MaterialIDs.GetValue(TriangleID));
		}
		return MaxMaterialID;
	}

	TArray<FSoftObjectPath> ResolveMaterialSlots(const TConstArrayView<FSoftObjectPath> InMaterialPaths, const int32 InMaxMaterialID)
	{
		TObjectPtr<UMaterialInterface> DefaultMaterial = UMaterial::GetDefaultMaterial(MD_Surface);
		if (!DefaultMaterial)
		{
			DefaultMaterial = LoadObject<UMaterialInterface>(nullptr, TEXT("/Engine/EngineMaterials/WorldGridMaterial.WorldGridMaterial"));
		}
		check(DefaultMaterial);

		const FSoftObjectPath DefaultMaterialPath(DefaultMaterial);

		const int32 MinNumSlots = FMath::Max(InMaxMaterialID + 1, 1);

		TArray<FSoftObjectPath> Slots;
		Slots.Reserve(FMath::Max(InMaterialPaths.Num(), MinNumSlots));
		for (const FSoftObjectPath& MaterialPath : InMaterialPaths)
		{
			const TObjectPtr<UMaterialInterface> Material = MaterialPath.IsNull()
				? nullptr
				: LoadObject<UMaterialInterface>(nullptr, *MaterialPath.ToString(), nullptr, LOAD_NoWarn | LOAD_Quiet);
			Slots.Add(Material ? MaterialPath : DefaultMaterialPath);
		}

		for (int32 SlotIndex = Slots.Num(); SlotIndex < MinNumSlots; ++SlotIndex)
		{
			Slots.Add(DefaultMaterialPath);
		}
		return Slots;
	}

	void GetMeshMaterials(const TObjectPtr<UObject> InMeshObject, TArray<FSoftObjectPath>& OutMaterials)
	{
		if (const TObjectPtr<UStaticMesh> StaticMesh = Cast<UStaticMesh>(InMeshObject))
		{
			OutMaterials.Reserve(OutMaterials.Num() + StaticMesh->GetStaticMaterials().Num());
			for (const FStaticMaterial& StaticMaterial : StaticMesh->GetStaticMaterials())
			{
				OutMaterials.Add(StaticMaterial.MaterialInterface);
			}
		}
		else if (const TObjectPtr<USkeletalMesh> SkeletalMesh = Cast<USkeletalMesh>(InMeshObject))
		{
			OutMaterials.Reserve(OutMaterials.Num() + SkeletalMesh->GetMaterials().Num());
			for (const FSkeletalMaterial& SkeletalMaterial : SkeletalMesh->GetMaterials())
			{
				OutMaterials.Add(SkeletalMaterial.MaterialInterface);
			}
		}
	}

	TSharedPtr<FMeshDescription> GetMeshDescriptionFromMesh(const TObjectPtr<UObject> MeshObject, TArray<FSoftObjectPath>& Materials)
	{
		if (!MeshObject)
		{
			return nullptr;
		}

		FMeshBuildSettings TempBuildSettings;

		TSharedPtr<FMeshDescription> MeshDescription = MakeShared<FMeshDescription>();
		if (const TObjectPtr<UStaticMesh> StaticMesh = Cast<UStaticMesh>(MeshObject))
		{
			if (StaticMesh->IsNaniteEnabled() && StaticMesh->GetPartial<FStaticMeshEditorData>().IsHiResMeshDescriptionValid())
			{
				TempBuildSettings = StaticMesh->GetPartial<FStaticMeshEditorData>().GetHiResSourceModel().BuildSettings;
				StaticMesh->GetPartial<FStaticMeshEditorData>().CloneHiResMeshDescription(*MeshDescription);
			}
			else if (StaticMesh->GetPartial<FStaticMeshEditorData>().IsMeshDescriptionValid(0))
			{
				TempBuildSettings = StaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(0).BuildSettings;
				StaticMesh->GetPartial<FStaticMeshEditorData>().CloneMeshDescription(0, *MeshDescription);
			}
			if (MeshDescription)
			{
				GetMeshMaterials(MeshObject, Materials);
			}
		}
		else if (const TObjectPtr<USkeletalMesh> SkeletalMesh = Cast<USkeletalMesh>(MeshObject))
		{
			if (SkeletalMesh->IsValidLODIndex(0))
			{
				const FSkeletalMeshBuildSettings& SkeletalBuildSettings = SkeletalMesh->GetSourceModel(0).BuildSettings;
				TempBuildSettings.bRecomputeNormals = SkeletalBuildSettings.bRecomputeNormals;
				TempBuildSettings.bRecomputeTangents = SkeletalBuildSettings.bRecomputeTangents;
				TempBuildSettings.bUseMikkTSpace = SkeletalBuildSettings.bUseMikkTSpace;
				TempBuildSettings.bComputeWeightedNormals = SkeletalBuildSettings.bComputeWeightedNormals;
				TempBuildSettings.bRemoveDegenerates = SkeletalBuildSettings.bRemoveDegenerates;
				SkeletalMesh->CloneMeshDescription(0, *MeshDescription);
			}
			if (MeshDescription)
			{
				GetMeshMaterials(MeshObject, Materials);
			}
		}

		UE::MeshDescription::InitializeAutoGeneratedAttributes(*MeshDescription, &TempBuildSettings);

		return MeshDescription;
	}

	bool GetFoliageInstances(
		const FManagedArrayCollection& InRefinedSkeleton,
		const FManagedArrayCollection& InOriginalSkeleton,
		TArray<FSoftObjectPath>& OutFoliagePaths,
		TArray<TArray<FTransform>>& OutInstanceTransforms,
		const TArray<Facades::FBoneNode>* const InBones,
		TArray<TArray<int32>>* OutInstancesParentBones,
		TArray<TArray<int32>>* OutInstanceIDs
	)
	{
		const Facades::FFoliageFacade FoliageFacade(InRefinedSkeleton);
		const FFoliageMeshPathAttributeConstView FoliageMeshPaths = FFoliageMeshPathAttribute::FindAttribute(InRefinedSkeleton);
		const FFoliageNameIDAttributeConstView FoliageNameID = FFoliageNameIDAttribute::FindAttribute(InRefinedSkeleton);

		if (!FoliageMeshPaths.IsValid() || !FoliageNameID.IsValid())
		{
			return false;
		}

		const FFoliageBranchIDAttributeConstView FoliageBranchID = FFoliageBranchIDAttribute::FindAttribute(InRefinedSkeleton);
		const FFoliageLengthFromRootAttributeConstView FoliageLengthFromRoot = FFoliageLengthFromRootAttribute::FindAttribute(InRefinedSkeleton);

		const bool bCanResolveParentBones = FoliageBranchID.IsValid() && FoliageLengthFromRoot.IsValid();
		UE_CLOGF(!bCanResolveParentBones && InBones != nullptr, LogProceduralVegetation, Warning,
			"Foliage carries no branch id or length from root, so its instances cannot be parented to a bone.");

		const FPointLengthFromRootAttributeConstView PointLengthFromRoot = FPointLengthFromRootAttribute::FindAttribute(InOriginalSkeleton);

		const FFoliageInstanceIDAttributeConstView FoliageInstanceIDs = FFoliageInstanceIDAttribute::FindAttribute(InRefinedSkeleton);

		if (InBones != nullptr && OutInstancesParentBones != nullptr
			&& (!FoliageBranchID.IsValid() || !FoliageLengthFromRoot.IsValid() || !PointLengthFromRoot.IsValid()))
		{
			return false;
		}

		OutFoliagePaths.Reserve(FoliageMeshPaths.Num());
		OutInstanceTransforms.Reserve(FoliageMeshPaths.Num());

		if (OutInstancesParentBones)
		{
			OutInstancesParentBones->Reserve(FoliageMeshPaths.Num());
		}
		if (OutInstanceIDs)
		{
			OutInstanceIDs->Reserve(FoliageMeshPaths.Num());
		}

		// Instances that resolve no bone still need an entry, so that the parent bones stay parallel with
		// the transforms; callers index the two in lockstep.
		const int32 FallbackParentBone = (InBones && !InBones->IsEmpty()) ? (*InBones)[0].BoneIndex : INDEX_NONE;

		const bool bHasPointAnchors = PointLengthFromRoot.IsValid();
		UE_CLOGF(!bHasPointAnchors && InBones != nullptr, LogProceduralVegetation, Warning,
			"The original skeleton carries no point length from root, so foliage instances will be parented to their nearest bone.");

		for (int32 FoliageIndex = 0; FoliageIndex < FoliageMeshPaths.Num(); ++FoliageIndex)
		{
			TObjectPtr<UObject> MeshObject = LoadObject<UObject>(nullptr, *FoliageMeshPaths[FoliageIndex], {}, LOAD_NoWarn | LOAD_Quiet);
			if (MeshObject == nullptr || !(MeshObject->IsA<UStaticMesh>() || MeshObject->IsA<USkeletalMesh>()))
			{
				continue;
			}

			OutFoliagePaths.Add(MeshObject);
			TArray<FTransform> InstanceTransforms;
			TArray<int32> ParentBones;
			TArray<int32> InstanceIDs;
			for (int32 FoliageInstanceIndex = 0; FoliageInstanceIndex < FoliageNameID.Num(); ++FoliageInstanceIndex)
			{
				if (FoliageIndex != FoliageNameID[FoliageInstanceIndex])
				{
					continue;
				}

				const FTransform Transform = FoliageFacade.GetFoliageTransform(FoliageInstanceIndex);
				if (FMath::Abs(Transform.GetScale3D().X) <= UE_KINDA_SMALL_NUMBER)
				{
					continue;
				}
				InstanceTransforms.Add(Transform);

				if (OutInstanceIDs)
				{
					InstanceIDs.Add(FoliageInstanceIDs.IsValid() ? FoliageInstanceIDs[FoliageInstanceIndex] : INDEX_NONE);
				}

				if (InBones && OutInstancesParentBones && bCanResolveParentBones)
				{
					const int32 BranchIndex = FoliageBranchID[FoliageInstanceIndex];
					const float FoliageLFR = FoliageLengthFromRoot[FoliageInstanceIndex];
					bool bBoneIDAssigned = false;

					bool bGreaterThanLastPoint = false;
					int32 LastBoneIndex = INDEX_NONE;

					for (int32 BoneIndex = 0; bHasPointAnchors && BoneIndex < InBones->Num(); ++BoneIndex)
					{
						const Facades::FBoneNode& Bone = (*InBones)[BoneIndex];
						if (Bone.BranchIndex != BranchIndex || !PointLengthFromRoot.IsValidIndex(Bone.PointIndex))
						{
							continue;
						}

						bGreaterThanLastPoint = false;

						if (FoliageLFR < PointLengthFromRoot[Bone.PointIndex])
						{
							if (Bone.ParentBoneIndex != INDEX_NONE)
							{
								const int32 ParentPointIndex = (*InBones)[Bone.ParentBoneIndex].PointIndex;
								if (PointLengthFromRoot.IsValidIndex(ParentPointIndex) && FoliageLFR >= PointLengthFromRoot[ParentPointIndex])
								{
									ParentBones.Add(Bone.ParentBoneIndex);
									bBoneIDAssigned = true;
									break;
								}
							}
							else
							{
								ParentBones.Add(BoneIndex);
								bBoneIDAssigned = true;
								break;
							}
						}
						else
						{
							bGreaterThanLastPoint = true;
							LastBoneIndex = BoneIndex;
						}
					}
					if (bGreaterThanLastPoint && LastBoneIndex != INDEX_NONE)
					{
						ParentBones.Add(LastBoneIndex);
						bBoneIDAssigned = true;
					}

					if (!bBoneIDAssigned)
					{
						float MinBoneDistance = TNumericLimits<float>::Max();
						int32 AssignedBoneIndex = INDEX_NONE;
						for (int32 BoneIndex = 0; BoneIndex < InBones->Num(); ++BoneIndex)
						{
							const Facades::FBoneNode& Bone = (*InBones)[BoneIndex];
							const double Distance = FVector::Dist(Bone.AbsolutePosition, Transform.GetLocation());
							if (Distance <= MinBoneDistance)
							{
								MinBoneDistance = Distance;
								AssignedBoneIndex = BoneIndex;
							}
						}
						if (AssignedBoneIndex != INDEX_NONE)
						{
							ParentBones.Add(AssignedBoneIndex);
						}
						else
						{
							ParentBones.Add(FallbackParentBone);
							UE_LOGF(LogProceduralVegetation, Error, "No Bone could be assigned to Foliage Instance %d",
								FoliageInstanceIndex);
						}
					}
				}
			}
			OutInstanceTransforms.Add(MoveTemp(InstanceTransforms));
			if (OutInstancesParentBones)
			{
				OutInstancesParentBones->Add(MoveTemp(ParentBones));
			}
			if (OutInstanceIDs)
			{
				OutInstanceIDs->Add(MoveTemp(InstanceIDs));
			}
		}

		return true;
	}

	void AppendFoliagePaletteMaterials(const FManagedArrayCollection& InRefinedSkeleton, TArray<FSoftObjectPath>& OutMaterialSlots)
	{
		const FFoliageMeshPathAttributeConstView FoliageMeshPaths = FFoliageMeshPathAttribute::FindAttribute(InRefinedSkeleton);

		if (!FoliageMeshPaths.IsValid())
		{
			return;
		}

		TArray<FSoftObjectPath> MeshMaterials;
		for (int32 FoliageIndex = 0; FoliageIndex < FoliageMeshPaths.Num(); ++FoliageIndex)
		{
			const TObjectPtr<UObject> MeshObject = LoadObject<UObject>(nullptr, *FoliageMeshPaths[FoliageIndex], {}, LOAD_NoWarn | LOAD_Quiet);

			MeshMaterials.Reset();
			GetMeshMaterials(MeshObject, MeshMaterials);
			for (const FSoftObjectPath& MaterialPath : MeshMaterials)
			{
				if (!MaterialPath.IsNull())
				{
					OutMaterialSlots.AddUnique(MaterialPath);
				}
			}
		}
	}

	EMeshSkinWeightsResult ApplyMeshSkinWeights(
		const UE::Geometry::FDynamicMesh3& InMesh,
		const int32 InVertexOffset,
		const int32 InNumBones,
		PV::Export::FPVMeshBuffer& InOutBuffer,
		int32& OutNumUnskinnedVertices
	)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::Internal::ApplyMeshSkinWeights);

		OutNumUnskinnedVertices = 0;

		check(InOutBuffer.NumVertices() >= InVertexOffset + InMesh.VertexCount());

		const UE::Geometry::FDynamicMeshVertexSkinWeightsAttribute* const SkinWeights = InMesh.HasAttributes()
			? InMesh.Attributes()->GetSkinWeightsAttribute(FSkeletalMeshAttributes::DefaultSkinWeightProfileName)
			: nullptr;
		if (SkinWeights == nullptr)
		{
			return EMeshSkinWeightsResult::Missing;
		}

		std::atomic<int32> NumUnskinnedVertices = 0;
		const auto SetVertexWeights = [SkinWeights, InNumBones, &InOutBuffer, &NumUnskinnedVertices]
			(const int32 InVertexID, const int32 InBufferIndex)
			{
				UE::AnimationCore::FBoneWeights Weights;
				SkinWeights->GetValue(InVertexID, Weights);

				if (Weights.Num() == 0)
				{
					NumUnskinnedVertices.fetch_add(1, std::memory_order_relaxed);
					return;
				}

				for (int32 WeightIndex = 0; WeightIndex < Weights.Num(); ++WeightIndex)
				{
					if (Weights[WeightIndex].GetBoneIndex() >= InNumBones)
					{
						NumUnskinnedVertices.fetch_add(1, std::memory_order_relaxed);
						return;
					}
				}
				InOutBuffer.SetVertexBoneWeights(InBufferIndex, Weights.ToArrayView());
			};

		if (InMesh.IsCompactV())
		{
			ParallelFor(
				InMesh.VertexCount(),
				[&SetVertexWeights, InVertexOffset](const int32 VertexID)
					{
						SetVertexWeights(VertexID, InVertexOffset + VertexID);
					}
			);
		}
		else
		{
			TArray<int32> VertexIDs;
			VertexIDs.Reserve(InMesh.VertexCount());
			for (const int32 VertexID : InMesh.VertexIndicesItr())
			{
				VertexIDs.Add(VertexID);
			}

			ParallelFor(
				VertexIDs.Num(),
				[&SetVertexWeights, &VertexIDs, InVertexOffset](const int32 Index)
					{
						SetVertexWeights(VertexIDs[Index], InVertexOffset + Index);
					}
			);
		}

		OutNumUnskinnedVertices = NumUnskinnedVertices.load(std::memory_order_relaxed);

		return OutNumUnskinnedVertices > 0 ? EMeshSkinWeightsResult::PartiallyApplied : EMeshSkinWeightsResult::Applied;
	}

	void AddCollisionToStaticMesh(const UE::Geometry::FDynamicMesh3& InMesh, const TObjectPtr<UStaticMesh> ExportMesh)
	{
		// TODO: Create 2 convex elements. One for trunk, one for canopy (child branches end points)
		UBodySetup* BodySetup = ExportMesh->GetPartial<FStaticMeshEngineData>().GetBodySetup();
		if (!BodySetup)
		{
			BodySetup = NewObject<UBodySetup>(ExportMesh);
		}
		else
		{
			BodySetup->RemoveSimpleCollision();
		}

		TArray<FVector> Vertices;
		Vertices.Reserve(InMesh.VertexCount());
		for (const int32 VertexID : InMesh.VertexIndicesItr())
		{
			Vertices.Add(InMesh.GetVertex(VertexID));
		}

		FKConvexElem ConvexElem;
		ConvexElem.VertexData = MoveTemp(Vertices);
		ConvexElem.UpdateElemBox();
		BodySetup->AggGeom.ConvexElems.Add(ConvexElem);

		BodySetup->bHasCookedCollisionData = true;
		BodySetup->InvalidatePhysicsData();
		BodySetup->CreatePhysicsMeshes();

		ExportMesh->GetPartial<FStaticMeshEngineData>().SetBodySetup(BodySetup);
	}

	void SetupPhysicAsset(
		const FManagedArrayCollection& Collection,
		const EPVCollisionGeneration& CollisionGeneration,
		UPhysicsAsset* PhysicsAsset,
		TConstArrayView<Facades::FBoneNode> InBones
	)
	{
		if (!PhysicsAsset)
		{
			UE_LOGF(LogProceduralVegetation, Warning, "No physics asset specified to create physics bodies");
			return;
		}

		TArray<TObjectPtr<USkeletalBodySetup>> SkeletalBodySetups;

		TArray<Facades::FBoneNode> ReducedBones;
		const Facades::FBoneFacade BoneFacade = Facades::FBoneFacade(Collection);
		const Facades::FPointFacade PointFacade = Facades::FPointFacade(Collection);
		const Facades::FPlantFacade PlantFacade = Facades::FPlantFacade(Collection);

		BoneFacade.CreateBoneData(ReducedBones, /*InReductionStrength=*/1.0f, /*InMaxBoneArcLength=*/0.0f);

		TArray<int32> BoneIndexByPoint;
		BoneIndexByPoint.Init(INDEX_NONE, PointFacade.GetElementCount());
		for (int32 BoneIndex = 0; BoneIndex < InBones.Num(); ++BoneIndex)
		{
			if (BoneIndexByPoint.IsValidIndex(InBones[BoneIndex].PointIndex))
			{
				BoneIndexByPoint[InBones[BoneIndex].PointIndex] = BoneIndex;
			}
		}

		for (const Facades::FBoneNode& Node : ReducedBones)
		{
			USkeletalBodySetup* BodySetup = NewObject<USkeletalBodySetup>(PhysicsAsset);

			const int32 MappedBoneIndex = BoneIndexByPoint.IsValidIndex(Node.PointIndex)
				? BoneIndexByPoint[Node.PointIndex]
				: INDEX_NONE;
			if (!InBones.IsValidIndex(MappedBoneIndex))
			{
				UE_LOGF(LogProceduralVegetation, Log, "MappedBone not found for BodySetup");
				continue;
			}

			const Facades::FBoneNode& MappedBone = InBones[MappedBoneIndex];
			if (!InBones.IsValidIndex(MappedBone.ParentBoneIndex))
			{
				UE_LOGF(LogProceduralVegetation, Log, "MappedBone parent not found for BodySetup");
				continue;
			}

			const bool bTrunk = PlantFacade.IsTrunkIndex(Node.BranchIndex);

			if (bTrunk || CollisionGeneration == EPVCollisionGeneration::AllGenerations)
			{
				BodySetup->BoneName = MappedBone.BoneName;

				FKSphylElem Element;

				FVector BasePosition = Node.AbsolutePosition;
				float Radius = PointFacade.GetPointScale(Node.PointIndex);
				if (ReducedBones.IsValidIndex(Node.ParentBoneIndex))
				{
					BasePosition = ReducedBones[Node.ParentBoneIndex].AbsolutePosition;
					const int32 ParentPointIndex = ReducedBones[Node.ParentBoneIndex].PointIndex;
					if (ParentPointIndex != INDEX_NONE)
					{
						Radius = PointFacade.GetPointScale(ParentPointIndex);
					}
				}

				const float Length = FVector::Dist(Node.AbsolutePosition, BasePosition);
				Element.Length = Length;
				Element.Radius = Radius * 1.25f;

				FVector Direction = (BasePosition - Node.AbsolutePosition);
				Direction.Normalize();

				FVector Axis = FVector::UpVector;
				FQuat Quat = FQuat::FindBetween(Axis, Direction);

				Element.Center = Direction * Length * 0.5;
				Element.Rotation = Quat.Rotator();

				if (Element.Length > 0)
				{
					BodySetup->AggGeom.SphylElems.Add(Element);
					BodySetup->CollisionTraceFlag = CTF_UseSimpleAsComplex;
					BodySetup->CreatePhysicsMeshes();
					SkeletalBodySetups.Add(BodySetup);
				}
			}
		}

		PhysicsAsset->SkeletalBodySetups = SkeletalBodySetups;
		PhysicsAsset->UpdateBodySetupIndexMap();
		PhysicsAsset->UpdateBoundsBodiesArray();
	}

	TArray<int32> ComputeBranchSimulationGroups(const FManagedArrayCollection& InSkeleton)
	{
		using namespace PV::PlantTraversalHelper;

		const FPointScaleAttributeConstView PointScales = FPointScaleAttribute::FindAttribute(InSkeleton);
		const FBranchPointsAttributeConstView BranchPoints = FBranchPointsAttribute::FindAttribute(InSkeleton);
		const FBranchParentNumberAttributeConstView BranchParentNumbers = FBranchParentNumberAttribute::FindAttribute(InSkeleton);
		const FBranchNumberAttributeConstView BranchNumbers = FBranchNumberAttribute::FindAttribute(InSkeleton);

		TArray<int32> SimulationGroups;
		if (!ValidateAttributeCollection(PointScales, BranchPoints, BranchParentNumbers, BranchNumbers))
		{
			UE_LOGF(LogProceduralVegetation, Warning,
				"The skeleton carries no branch topology to group for wind, so the exported mesh gets no wind joints.");
			return SimulationGroups;
		}

		const int32 NumBranches = BranchPoints.Num();

		TArray<float> BranchRootScales;
		BranchRootScales.Reserve(NumBranches);

		TBitArray<> PointlessBranches(false, NumBranches);

		float MinScale = TNumericLimits<float>::Max();
		float MaxScale = TNumericLimits<float>::Min();

		int32 NumPointlessBranches = 0;
		for (int32 BranchIndex = 0; BranchIndex < NumBranches; ++BranchIndex)
		{
			if (BranchPoints[BranchIndex].IsEmpty())
			{
				++NumPointlessBranches;
				PointlessBranches[BranchIndex] = true;
				BranchRootScales.Add(0.0f);
				continue;
			}

			const float RootScale =
				AttributesHelper::GetBranchPointScale(PointScales, BranchPoints, BranchParentNumbers, BranchIndex, 0);
			BranchRootScales.Add(RootScale);

			MinScale = FMath::Min(MinScale, RootScale);
			MaxScale = FMath::Max(MaxScale, RootScale);
		}

		UE_CLOGF(NumPointlessBranches > 0, LogProceduralVegetation, Warning,
			"%i of %i branches carry no points, so they take the thinnest wind simulation group.",
			NumPointlessBranches, NumBranches);

		const UE::Math::TVector2<float> InputRange(MinScale, MaxScale);
		const UE::Math::TVector2<float> OutputRange(1.0f, 0.0f);
		for (int32 BranchIndex = 0; BranchIndex < NumBranches; ++BranchIndex)
		{
			BranchRootScales[BranchIndex] = PointlessBranches[BranchIndex]
				? OutputRange.X
				: FMath::GetMappedRangeValueClamped(InputRange, OutputRange, BranchRootScales[BranchIndex]);
		}

		const FBranchNumberToIndexTable BranchNumberToIndex(BranchNumbers);
		for (int32 BranchIndex = 0; BranchIndex < NumBranches; ++BranchIndex)
		{
			if (PointlessBranches[BranchIndex])
			{
				continue;
			}

			const int32 ParentIndex = GetBranchParentIndex(BranchParentNumbers, BranchNumberToIndex, BranchIndex);
			if (BranchRootScales.IsValidIndex(ParentIndex) && ParentIndex > 0 && !PointlessBranches[ParentIndex])
			{
				BranchRootScales[ParentIndex] = FMath::Min(BranchRootScales[BranchIndex], BranchRootScales[ParentIndex]);
			}
		}

		SimulationGroups.Reserve(NumBranches);
		for (const float RootScale : BranchRootScales)
		{
			SimulationGroups.Add(FMath::RoundToInt32(RootScale * 2.0f));
		}

		return SimulationGroups;
	}

	TArray<FJointRadiusProfile> ComputeJointRadiusProfiles(
		const FManagedArrayCollection& InSkeleton,
		const TConstArrayView<PV::Facades::FBoneNode> InBones
	)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(PV::Export::Internal::ComputeJointRadiusProfiles);

		using namespace PV::PlantTraversalHelper;

		constexpr float CmToM = 0.01f;

		TArray<FJointRadiusProfile> Profiles;

		const FPointEffectiveRadiusAttributeConstView EffectiveRadii = FPointEffectiveRadiusAttribute::FindAttribute(InSkeleton);
		const FBranchRootEffectiveRadiusAttributeConstView BranchRootEffectiveRadii =
			FBranchRootEffectiveRadiusAttribute::FindAttribute(InSkeleton);
		const FPointScaleAttributeConstView PointScales = FPointScaleAttribute::FindAttribute(InSkeleton);
		const FPointLengthFromRootAttributeConstView LengthFromRoot = FPointLengthFromRootAttribute::FindAttribute(InSkeleton);
		const FBranchPointsAttributeConstView BranchPoints = FBranchPointsAttribute::FindAttribute(InSkeleton);
		const FBranchParentNumberAttributeConstView BranchParentNumbers = FBranchParentNumberAttribute::FindAttribute(InSkeleton);

		if (!ValidateAttributeCollection(PointScales, LengthFromRoot, BranchPoints, BranchParentNumbers))
		{
			UE_LOGF(LogProceduralVegetation, Warning,
				"The skeleton carries no ring data to profile, so the exported wind joints get no authored structural radius.");
			return Profiles;
		}

		// A branch's ring 0 shares its point index with the parent ring it fuses to.
		const auto ResolveBranchRootRadiusM =
			[&BranchRootEffectiveRadii, &PointScales, &BranchPoints, &BranchParentNumbers](const int32 InBranchIndex) -> float
			{
				if (BranchRootEffectiveRadii.IsValidIndex(InBranchIndex) && BranchRootEffectiveRadii[InBranchIndex] > 0.0f)
				{
					return BranchRootEffectiveRadii[InBranchIndex] * CmToM;
				}

				// The fallback extrapolation is calibrated to ring spacing, so it over-extrapolates on the canonical skeleton.
				return AttributesHelper::GetBranchPointScale(
					PointScales, BranchPoints, BranchParentNumbers, InBranchIndex, 0) * CmToM;
			};

		// A present EffectiveRadius attribute can still hold zero, so select on the value, not the index.
		const auto ResolveAuthoredRadiusM = [&EffectiveRadii, &PointScales](const int32 InPointIndex) -> float
			{
				const float EffectiveCm = EffectiveRadii.IsValidIndex(InPointIndex) ? EffectiveRadii[InPointIndex] : 0.0f;
				const float ScaleCm = PointScales.IsValidIndex(InPointIndex) ? PointScales[InPointIndex] : 0.0f;
				return (EffectiveCm > 0.0f ? EffectiveCm : ScaleCm) * CmToM;
			};

		TArray<int32> BranchLocalIndexByPoint;
		BranchLocalIndexByPoint.Init(INDEX_NONE, PointScales.Num());
		for (int32 BranchIndex = 0; BranchIndex < BranchPoints.Num(); ++BranchIndex)
		{
			const TArray<int32>& BranchPointIndices = BranchPoints[BranchIndex];
			for (int32 LocalIndex = 0; LocalIndex < BranchPointIndices.Num(); ++LocalIndex)
			{
				if (BranchLocalIndexByPoint.IsValidIndex(BranchPointIndices[LocalIndex]))
				{
					BranchLocalIndexByPoint[BranchPointIndices[LocalIndex]] = LocalIndex;
				}
			}
		}

		// A junction ring belongs to both branches it joins, so the cached local index only stands in for a search once confirmed.
		const auto FindBranchLocalIndex =
			[&BranchPoints, &BranchLocalIndexByPoint](const int32 InBranchIndex, const int32 InPointIndex) -> int32
			{
				const TArray<int32>& BranchPointIndices = BranchPoints[InBranchIndex];
				const int32 CachedIndex = BranchLocalIndexByPoint.IsValidIndex(InPointIndex)
					? BranchLocalIndexByPoint[InPointIndex]
					: INDEX_NONE;

				return (BranchPointIndices.IsValidIndex(CachedIndex) && BranchPointIndices[CachedIndex] == InPointIndex)
					? CachedIndex
					: BranchPointIndices.Find(InPointIndex);
			};

		// RecreateOriginalSkeleton orders branch points by length from root, so the next ring along is the next strictly longer entry.
		const auto FindNextPointIndex =
			[&BranchPoints, &LengthFromRoot, &FindBranchLocalIndex](const int32 InBranchIndex, const int32 InPointIndex) -> int32
			{
				const int32 LocalIndex = FindBranchLocalIndex(InBranchIndex, InPointIndex);
				if (LocalIndex == INDEX_NONE || !LengthFromRoot.IsValidIndex(InPointIndex))
				{
					return INDEX_NONE;
				}

				const TArray<int32>& BranchPointIndices = BranchPoints[InBranchIndex];
				for (int32 NextLocalIndex = LocalIndex + 1; NextLocalIndex < BranchPointIndices.Num(); ++NextLocalIndex)
				{
					const int32 CandidatePointIndex = BranchPointIndices[NextLocalIndex];
					if (LengthFromRoot.IsValidIndex(CandidatePointIndex)
						&& LengthFromRoot[CandidatePointIndex] > LengthFromRoot[InPointIndex])
					{
						return CandidatePointIndex;
					}
				}

				return INDEX_NONE;
			};

		Profiles.Reserve(InBones.Num());

		int32 NumBonesWithoutProfile = 0;
		for (const PV::Facades::FBoneNode& Bone : InBones)
		{
			FJointRadiusProfile& Profile = Profiles.AddDefaulted_GetRef();

			if (Bone.PointIndex == INDEX_NONE
				|| !BranchPoints.IsValidIndex(Bone.BranchIndex)
				|| !InBones.IsValidIndex(Bone.ParentBoneIndex))
			{
				++NumBonesWithoutProfile;
				continue;
			}

			const auto AddSample = [&Profile](const float InDistanceM, const float InRadiusM)
				{
					if (!FMath::IsFinite(InDistanceM) || !FMath::IsFinite(InRadiusM) || InRadiusM <= 0.0f)
					{
						return;
					}

					if (!Profile.SampleDistancesM.IsEmpty() && InDistanceM <= Profile.SampleDistancesM.Last())
					{
						return;
					}

					Profile.SampleDistancesM.Add(InDistanceM);
					Profile.RadiusSamplesM.Add(InRadiusM);
				};

			const PV::Facades::FBoneNode& ParentBone = InBones[Bone.ParentBoneIndex];
			const int32 NextPointIndex = FindNextPointIndex(Bone.BranchIndex, Bone.PointIndex);

			int32 StartPointIndex = INDEX_NONE;
			int32 EndPointIndex = INDEX_NONE;
			bool bParentInSameBranch = false;

			if (LengthFromRoot.IsValidIndex(Bone.PointIndex))
			{
				bParentInSameBranch = ParentBone.BranchIndex == Bone.BranchIndex
					&& ParentBone.PointIndex != INDEX_NONE
					&& LengthFromRoot.IsValidIndex(ParentBone.PointIndex);

				if (bParentInSameBranch)
				{
					StartPointIndex = ParentBone.PointIndex;
					EndPointIndex = Bone.PointIndex;
				}
				else if (NextPointIndex != INDEX_NONE)
				{
					StartPointIndex = Bone.PointIndex;
					EndPointIndex = NextPointIndex;
				}
			}

			// A bone whose parent sits on another branch grows out of a junction, so its section starts at the fused root ring.
			const bool bBranchRoot = StartPointIndex != INDEX_NONE && !bParentInSameBranch;

			float RadiusStartM = 0.0f;
			float RadiusEndM = 0.0f;

			if (StartPointIndex != INDEX_NONE && EndPointIndex != INDEX_NONE)
			{
				const float AuthoredSpanM = FMath::Max(LengthFromRoot[EndPointIndex] - LengthFromRoot[StartPointIndex], 0.0f);

				if (bBranchRoot)
				{
					const float BindSpanM = FVector::Distance(Bone.AbsolutePosition, ParentBone.AbsolutePosition) * CmToM;
					Profile.SegmentLengthM = (BindSpanM > UE_KINDA_SMALL_NUMBER) ? BindSpanM : AuthoredSpanM;
				}
				else
				{
					Profile.SegmentLengthM = AuthoredSpanM;
				}

				RadiusStartM = bBranchRoot
					? ResolveBranchRootRadiusM(Bone.BranchIndex)
					: ResolveAuthoredRadiusM(StartPointIndex);

				// The branch-root segment ends at the bone, not at the next ring that only proves the bone is off the tip.
				RadiusEndM = ResolveAuthoredRadiusM(Bone.PointIndex);
			}

			if (FMath::IsFinite(Profile.SegmentLengthM) && Profile.SegmentLengthM > 0.0f)
			{
				if (!bBranchRoot)
				{
					const TArray<int32>& BranchPointIndices = BranchPoints[Bone.BranchIndex];
					const float StartDistanceM = LengthFromRoot[StartPointIndex];
					const float EndDistanceM = StartDistanceM + Profile.SegmentLengthM;
					const int32 StartLocalIndex = FindBranchLocalIndex(Bone.BranchIndex, StartPointIndex);

					for (int32 LocalIndex = FMath::Max(StartLocalIndex, 0); LocalIndex < BranchPointIndices.Num(); ++LocalIndex)
					{
						const int32 PointIndex = BranchPointIndices[LocalIndex];
						if (!LengthFromRoot.IsValidIndex(PointIndex))
						{
							continue;
						}

						if (LengthFromRoot[PointIndex] > EndDistanceM)
						{
							break;
						}

						if (LengthFromRoot[PointIndex] >= StartDistanceM)
						{
							AddSample(LengthFromRoot[PointIndex] - StartDistanceM, ResolveAuthoredRadiusM(PointIndex));
						}
					}
				}

				if (Profile.RadiusSamplesM.Num() < 2)
				{
					Profile.SampleDistancesM.Reset(2);
					Profile.RadiusSamplesM.Reset(2);
					AddSample(0.0f, RadiusStartM);
					AddSample(Profile.SegmentLengthM, RadiusEndM);
				}
			}
			else
			{
				// A bone never sits on a child branch's fused ring 0, so only a branch's root bone starts at the junction radius.
				const float OwnRadiusM = ResolveAuthoredRadiusM(Bone.PointIndex);
				const float FallbackEndRadiusM = (OwnRadiusM > 0.0f) ? OwnRadiusM : ResolveBranchRootRadiusM(Bone.BranchIndex);
				const float FallbackStartRadiusM = bParentInSameBranch
					? FallbackEndRadiusM
					: ResolveBranchRootRadiusM(Bone.BranchIndex);

				const float SpanM = (NextPointIndex != INDEX_NONE)
					? LengthFromRoot[NextPointIndex] - LengthFromRoot[Bone.PointIndex]
					: FVector::Distance(Bone.AbsolutePosition, ParentBone.AbsolutePosition) * CmToM;

				if (FallbackEndRadiusM > 0.0f && SpanM > UE_KINDA_SMALL_NUMBER)
				{
					Profile.SegmentLengthM = SpanM;
					AddSample(0.0f, FallbackStartRadiusM);
					AddSample(SpanM, FallbackEndRadiusM);
				}
			}

			if (Profile.RadiusSamplesM.Num() < 2)
			{
				Profile.SegmentLengthM = 0.0f;
				Profile.SampleDistancesM.Reset();
				Profile.RadiusSamplesM.Reset();
				++NumBonesWithoutProfile;
			}
		}

		UE_CLOGF(NumBonesWithoutProfile > 0, LogProceduralVegetation, Warning,
			"%i of %i bones carry no usable authored radius data, so their wind sections are derived from the mesh instead.",
			NumBonesWithoutProfile, InBones.Num());

		return Profiles;
	}

	void BuildWindImportData(
		FDynamicWindSkeletalImportData& OutImportData,
		const TConstArrayView<int32> InBranchSimulationGroups,
		const TConstArrayView<PV::Facades::FBoneNode> InBones,
		const TConstArrayView<FJointRadiusProfile> InJointRadiusProfiles
	)
	{
		OutImportData.Joints.Reset(InBones.Num());

		for (int32 BoneIndex = 0; BoneIndex < InBones.Num(); ++BoneIndex)
		{
			const PV::Facades::FBoneNode& Bone = InBones[BoneIndex];
			if (!InBranchSimulationGroups.IsValidIndex(Bone.BranchIndex))
			{
				continue;
			}

			FDynamicWindJointImportData& Joint = OutImportData.Joints.AddDefaulted_GetRef();
			Joint.JointName = Bone.BoneName;
			Joint.SimulationGroupIndex = InBranchSimulationGroups[Bone.BranchIndex];

			if (InJointRadiusProfiles.IsValidIndex(BoneIndex))
			{
				const FJointRadiusProfile& Profile = InJointRadiusProfiles[BoneIndex];
				Joint.AuthoredSegmentLengthM = Profile.SegmentLengthM;
				Joint.AuthoredSampleDistancesM = Profile.SampleDistancesM;
				Joint.AuthoredRadiusSamplesM = Profile.RadiusSamplesM;
			}
		}
	}

	FFoliageBoneTable BuildFoliageBoneTable(
		const int32 InNumPlantBones,
		const TArray<TArray<FTransform>>& InInstanceTransforms,
		const TArray<TArray<int32>>& InParentBones,
		const TArray<TArray<int32>>& InInstanceIDs
	)
	{
		check(InInstanceTransforms.Num() == InParentBones.Num());

		int32 NumInstances = 0;
		for (const TArray<int32>& EntryParents : InParentBones)
		{
			NumInstances += EntryParents.Num();
		}

		FFoliageBoneTable Table;
		Table.ParentBones.Reserve(NumInstances);
		Table.Transforms.Reserve(NumInstances);
		Table.BoneByInstanceID.Reserve(NumInstances);

		bool bAllIdentified = NumInstances > 0;
		for (int32 EntryIndex = 0; EntryIndex < InParentBones.Num(); ++EntryIndex)
		{
			const TArray<int32>& EntryParents = InParentBones[EntryIndex];
			const TArray<FTransform>& EntryTransforms = InInstanceTransforms[EntryIndex];
			check(EntryTransforms.Num() == EntryParents.Num());

			for (int32 InstanceIndex = 0; InstanceIndex < EntryParents.Num(); ++InstanceIndex)
			{
				const int32 BoneIndex = InNumPlantBones + Table.ParentBones.Num();
				Table.ParentBones.Add(EntryParents[InstanceIndex]);

				Table.Transforms.Add(EntryTransforms[InstanceIndex]);

				const int32 InstanceID = InInstanceIDs.IsValidIndex(EntryIndex)
					&& InInstanceIDs[EntryIndex].IsValidIndex(InstanceIndex)
					? InInstanceIDs[EntryIndex][InstanceIndex]
					: INDEX_NONE;

				if (InstanceID == INDEX_NONE || Table.BoneByInstanceID.Contains(InstanceID))
				{
					bAllIdentified = false;
					continue;
				}
				Table.BoneByInstanceID.Add(InstanceID, BoneIndex);
			}
		}

		Table.bAllIdentified = bAllIdentified;
		return Table;
	}

	TArray<FTransform> BuildPlantBoneWorldTransforms(const TConstArrayView<Facades::FBoneNode> InBoneNodes)
	{
		TArray<FTransform> PlantBoneWorldTransforms;
		PlantBoneWorldTransforms.SetNum(InBoneNodes.Num());

		for (const Facades::FBoneNode& BoneNode : InBoneNodes)
		{
			FTransform BoneTransform = BoneNode.BoneTransform;
			if (BoneNode.ParentBoneIndex != INDEX_NONE)
			{
				BoneTransform = BoneTransform * FTransform(InBoneNodes[BoneNode.ParentBoneIndex].AbsolutePosition);
			}
			PlantBoneWorldTransforms[BoneNode.BoneIndex] = BoneTransform;
		}

		return PlantBoneWorldTransforms;
	}

	void SeedChainBones(
		const TConstArrayView<Facades::FBoneNode> InBoneNodes,
		const TConstArrayView<FTransform> InPlantBoneTransforms,
		const FFoliageBoneTable& InFoliageBones,
		FPVMeshBuffer& OutBuffer
	)
	{
		check(InPlantBoneTransforms.Num() == InBoneNodes.Num());

		const int32 NumPlantBones = InBoneNodes.Num();
		OutBuffer.SetNumBones(NumPlantBones + InFoliageBones.Num());

		for (const Facades::FBoneNode& BoneNode : InBoneNodes)
		{
			OutBuffer.SetBoneName(BoneNode.BoneIndex, BoneNode.BoneName.ToString());
			OutBuffer.SetBoneParent(BoneNode.BoneIndex, BoneNode.ParentBoneIndex);
			OutBuffer.SetBoneTransform(BoneNode.BoneIndex, InPlantBoneTransforms[BoneNode.BoneIndex]);
		}

		for (int32 FoliageBoneIndex = 0; FoliageBoneIndex < InFoliageBones.Num(); ++FoliageBoneIndex)
		{
			const int32 BoneIndex = NumPlantBones + FoliageBoneIndex;
			OutBuffer.SetBoneName(BoneIndex, FString::Printf(TEXT("Foliage_%d"), BoneIndex));
			OutBuffer.SetBoneParent(BoneIndex, InFoliageBones.ParentBones[FoliageBoneIndex]);
			OutBuffer.SetBoneTransform(BoneIndex, InFoliageBones.Transforms[FoliageBoneIndex]);
		}
	}

	int32 ResolveFoliageInstanceBones(
		const FFoliageBoneTable& InTable,
		const int32 InNumPlantBones,
		TArray<TArray<FTransform>>& InOutInstanceTransforms,
		const TArray<TArray<int32>>& InInstanceIDs,
		TArray<TArray<int32>>& OutInstanceBones
	)
	{
		OutInstanceBones.Reset();
		OutInstanceBones.SetNum(InOutInstanceTransforms.Num());

		int32 NumInstances = 0;
		for (const TArray<FTransform>& EntryTransforms : InOutInstanceTransforms)
		{
			NumInstances += EntryTransforms.Num();
		}

		const bool bCanBindByOrdinal = !InTable.bAllIdentified && NumInstances == InTable.Num();

		int32 NumDropped = 0;
		int32 FlatOrdinal = 0;
		for (int32 EntryIndex = 0; EntryIndex < InOutInstanceTransforms.Num(); ++EntryIndex)
		{
			TArray<FTransform>& EntryTransforms = InOutInstanceTransforms[EntryIndex];
			TArray<int32>& EntryBones = OutInstanceBones[EntryIndex];
			EntryBones.Reserve(EntryTransforms.Num());

			int32 NumKept = 0;
			for (int32 InstanceIndex = 0; InstanceIndex < EntryTransforms.Num(); ++InstanceIndex, ++FlatOrdinal)
			{
				const int32 InstanceID = InInstanceIDs.IsValidIndex(EntryIndex)
					&& InInstanceIDs[EntryIndex].IsValidIndex(InstanceIndex)
					? InInstanceIDs[EntryIndex][InstanceIndex]
					: INDEX_NONE;

				int32 BoneIndex = INDEX_NONE;
				if (const int32* const Found = InTable.BoneByInstanceID.Find(InstanceID))
				{
					BoneIndex = *Found;
				}
				else if (bCanBindByOrdinal && FlatOrdinal < InTable.Num())
				{
					BoneIndex = InNumPlantBones + FlatOrdinal;
				}

				if (BoneIndex == INDEX_NONE)
				{
					++NumDropped;
					continue;
				}

				EntryTransforms[NumKept++] = MoveTemp(EntryTransforms[InstanceIndex]);
				EntryBones.Add(BoneIndex);
			}

			EntryTransforms.SetNum(NumKept, EAllowShrinking::No);
		}

		return NumDropped;
	}

	int32 ResolveFoliageBindBones(
		const FFoliageBoneTable& InTable,
		const int32 InNumPlantBones,
		const bool bInCreateDedicatedBones,
		const TArray<TArray<int32>>& InInstanceParentBones,
		const TArray<TArray<int32>>& InInstanceIDs,
		TArray<TArray<FTransform>>& InOutInstanceTransforms,
		TArray<TArray<int32>>& OutBindBones
	)
	{
		if (!bInCreateDedicatedBones)
		{
			OutBindBones = InInstanceParentBones;
			return 0;
		}

		return ResolveFoliageInstanceBones(InTable, InNumPlantBones, InOutInstanceTransforms, InInstanceIDs, OutBindBones);
	}
}

namespace PV::Export::Internal
{
	TArray<UPCGNode*> GetExportNodes(const UProceduralVegetationGraph& Graph)
	{
		TArray<UPCGNode*> ExportNodes;
		for (UPCGNode* Node : Graph.GetNodes())
		{
			if (Node && Cast<UPVExportSettings>(Node->GetSettings()))
			{
				ExportNodes.Add(Node);
			}
		}
		return ExportNodes;
	}

	FString DescribeExportNodes(const TArray<UPCGNode*>& ExportNodes)
	{
		if (ExportNodes.IsEmpty())
		{
			return TEXT("It has no Export nodes.");
		}

		TArray<FString> NodeNames;
		for (const UPCGNode* Node : ExportNodes)
		{
			NodeNames.Add(Node->GetName());
		}
		return FString::Printf(TEXT("Its Export nodes: %s."), *FString::Join(NodeNames, TEXT(", ")));
	}

	// Lists the same packages FPVExporter::ValidateExportEntries does.
	TArray<FString> GetExportPackageNames(const FPVExportParams& Params)
	{
		TArray<FString> PackageNames = { Params.GetOutputMeshPackagePath() };
		if (Params.ExportMeshType == EPVExportMeshType::SkeletalMesh)
		{
			PackageNames.Add(Params.GetOutputSkeletonPackagePath());
			if (Params.IsCollisionEnable())
			{
				PackageNames.Add(Params.GetOutputPhysicsAssetPackagePath());
			}
		}
		return PackageNames;
	}

	// Copies of the samples point into PVE's own plugin content, so engine content and engine plugins are refused.
	bool CanExportTo(const FString& FolderPath, FString& OutReason)
	{
		if (AssetViewUtils::IsEngineFolder(FolderPath, /*bIncludePlugins=*/true))
		{
			OutReason = TEXT("it's in engine content or an engine plugin. Choose a project folder, e.g. under /Game");
			return false;
		}
		if (!IAssetTools::Get().GetWritableFolderPermissionList()->PassesStartsWithFilter(FStringView(FolderPath)))
		{
			OutReason = TEXT("this editor doesn't allow writing there. Choose a writable project folder");
			return false;
		}
		return true;
	}

	// The same existence test PVE's export makes before it replaces an asset (PV::Utilities::GetValidAssetPath).
	TArray<FString> FindExistingPackages(const TArray<FString>& PackageNames)
	{
		TArray<FString> ExistingPackageNames;
		for (const FString& PackageName : PackageNames)
		{
			if (FindPackage(nullptr, *PackageName) || FPackageName::DoesPackageExist(PackageName))
			{
				ExistingPackageNames.Add(PackageName);
			}
		}
		return ExistingPackageNames;
	}

	TArray<FString> PredictWrittenPackageNames(const FPVExportParams& Params)
	{
		TArray<FString> PackageNames = GetExportPackageNames(Params);
		if (Params.ReplacePolicy != EPVAssetReplacePolicy::Append)
		{
			return PackageNames;
		}

		// The name PV::Utilities::GetValidAssetPath gives a destination that already exists.
		const TArray<FString> ExistingPackageNames = FindExistingPackages(PackageNames);
		for (FString& PackageName : PackageNames)
		{
			if (ExistingPackageNames.Contains(PackageName))
			{
				FString UniquePackageName;
				FString UniqueAssetName;
				IAssetTools::Get().CreateUniqueAssetName(PackageName, FString(), UniquePackageName, UniqueAssetName);
				PackageName = MoveTemp(UniquePackageName);
			}
		}
		return PackageNames;
	}

	bool CheckOverwrite(const FExportTarget& Target, bool bOverwriteExisting, FString& OutError)
	{
		if (bOverwriteExisting || Target.Params.ReplacePolicy != EPVAssetReplacePolicy::Replace)
		{
			return true;
		}

		const TArray<FString> ExistingPackageNames = FindExistingPackages(GetExportPackageNames(Target.Params));
		if (ExistingPackageNames.IsEmpty())
		{
			return true;
		}

		OutError = FString::Printf(TEXT("Export node '%s' would replace existing assets: %s. Pass bOverwriteExisting to replace them, or export to another folder with ExportWithSettings."),
			*Target.NodeName, *FString::Join(ExistingPackageNames, TEXT(", ")));
		return false;
	}

	// The checks FPVExporter::ValidateExportEntries makes, plus the folder guard, the overwrite check and the names Append
	// will give. Keep them in step with FPVExporter until both use one export core.
	bool CheckExportTargets(const TArray<FExportTarget>& Targets, bool bOverwriteExisting, FString& OutError)
	{
		// Keyed like FPVExporter's destinations.
		TMap<FName, FString> NodeNameByPackageName;
		for (const FExportTarget& Target : Targets)
		{
			// The guard comes first, so a protected folder is always reported as such. An empty folder is left to Validate.
			FString Reason;
			const FString& FolderPath = Target.Params.ContentBrowserFolder.Path;
			if (!FolderPath.IsEmpty() && !CanExportTo(FolderPath, Reason))
			{
				OutError = FString::Printf(TEXT("Export node '%s' can't export to '%s': %s."), *Target.NodeName, *FolderPath, *Reason);
				return false;
			}
			if (!Target.Params.Validate(Reason))
			{
				OutError = FString::Printf(TEXT("Export node '%s' has an invalid destination: %s"), *Target.NodeName, *Reason);
				return false;
			}
			if (!CheckOverwrite(Target, bOverwriteExisting, OutError))
			{
				return false;
			}

			for (const FString& PackageName : PredictWrittenPackageNames(Target.Params))
			{
				const FName PackageKey(*PackageName);
				if (const FString* OtherNodeName = NodeNameByPackageName.Find(PackageKey))
				{
					OutError = FString::Printf(TEXT("Export nodes '%s' and '%s' would both write '%s'. Give each node its own Mesh Name or Content Browser Folder."),
						**OtherNodeName, *Target.NodeName, *PackageName);
					return false;
				}
				NodeNameByPackageName.Add(PackageKey, Target.NodeName);
			}
		}
		return true;
	}

	// Read the way the PVE editor reads an Export node's input (FPVEditor::GetDataFromPin), from the root of the execution.
	const UPVMeshData* FindExportNodeMesh(UPCGDefaultExecutionSource& ExecutionSource, UPCGNode& Node)
	{
		const UPCGPin* InPin = Node.GetInputPin(PCGPinConstants::DefaultInputLabel);
		if (!InPin)
		{
			return nullptr;
		}

		FPCGStack Stack;
		Stack.PushFrame(&ExecutionSource);
		Stack.PushFrame(ExecutionSource.GetGraph());
		Stack.PushFrame(&Node);
		Stack.PushFrame(InPin);

		const UPVMeshData* MeshData = nullptr;
		ExecutionSource.GetExecutionState().GetInspection().InspectData(Stack, [&MeshData](const FPCGDataCollection& DataCollection)
		{
			MeshData = DataCollection.TaggedData.IsEmpty() ? nullptr : Cast<UPVMeshData>(DataCollection.TaggedData[0].Data);
		});
		return MeshData;
	}

	FNaniteExportSupport GetNaniteExportSupport()
	{
		// The checks ExportVegetationAsMesh and the mesh builders use to decide whether Nanite, Nanite foliage and voxels are kept.
		FNaniteExportSupport Support;
		Support.bNaniteSupported = PV::Utilities::IsNaniteSupported();
		Support.bNaniteFoliageSupported = Support.bNaniteSupported && NaniteAssembliesSupported();
		Support.bNaniteVoxelsSupported = Support.bNaniteSupported && NaniteVoxelsSupported();
		return Support;
	}

	TArray<FString> GatherNaniteWarnings(const FPVExportParams& Params, const FNaniteExportSupport& Support, int32 NumLODs, bool bHasFoliage)
	{
		TArray<FString> Warnings;
		if (!Params.bEnableNanite)
		{
			return Warnings;
		}

		const FString MeshName = Params.MeshName.ToString();
		const bool bMergesFoliage = bHasFoliage && Params.bCreateNaniteFoliage && !Support.bNaniteFoliageSupported;
		if (!Support.bNaniteSupported)
		{
			Warnings.Add(FString::Printf(TEXT("\"%s\" was written without Nanite: this project's default RHI doesn't support Nanite.%s"),
				*MeshName, bMergesFoliage ? TEXT(" Its foliage was merged into the mesh.") : TEXT("")));
			return Warnings;
		}

		if (bMergesFoliage)
		{
			Warnings.Add(FString::Printf(TEXT("The foliage of \"%s\" was merged into the mesh: Nanite Foliage isn't enabled in Project Settings. Enable it and restart the editor to keep Nanite foliage."), *MeshName));
		}
		// The mesh builders (FStaticMeshBuilder, FSkeletalMeshBuilder) drop Voxelize here and only log it.
		if (Params.NaniteShapePreservation == ENaniteShapePreservation::Voxelize && !Support.bNaniteVoxelsSupported)
		{
			Warnings.Add(FString::Printf(TEXT("\"%s\" was built without Voxelize shape preservation: voxels aren't enabled in this project. Enable Nanite Foliage in Project Settings, or set r.Nanite.AllowVoxels=1, and restart the editor."), *MeshName));
		}
		if (NumLODs > 1)
		{
			Warnings.Add(FString::Printf(TEXT("Nanite is on, so only LOD 0 of the %d LODs of \"%s\" was written. To also export the whole chain without Nanite, split it with a LOD Tier Splitter node."), NumLODs, *MeshName));
		}
		return Warnings;
	}

	// Like PCG's FScopedCallOutputDevice, only the creating thread is listened to, so work running elsewhere isn't mixed in.
	FExportErrorCapture::FExportErrorCapture()
		: ThreadId(FPlatformTLS::GetCurrentThreadId())
	{
		GLog->AddOutputDevice(this);
	}

	FExportErrorCapture::~FExportErrorCapture()
	{
		GLog->RemoveOutputDevice(this);
	}

	bool FExportErrorCapture::CanBeUsedOnMultipleThreads() const
	{
		return true;
	}

	void FExportErrorCapture::Serialize(const TCHAR* Message, ELogVerbosity::Type Verbosity, const FName& Category)
	{
		if ((Verbosity & ELogVerbosity::VerbosityMask) == ELogVerbosity::Error && FPlatformTLS::GetCurrentThreadId() == ThreadId && Errors.Num() < MaxErrors)
		{
			Errors.Add(Message);
		}
	}
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
