// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "UObject/Package.h"

/** Makes a mesh to merge in tests, with one triangle in each LOD, skinned to a single bone. */
inline USkeletalMesh* MakeMergeSourceMesh(
	USkeleton* Skeleton,
	const FReferenceSkeleton& RefSkeleton,
	const TArray<TArray<FBoneIndexType>>& PerLODBoneMaps,
	const TArray<uint16>& PerLODWeightedMapSlot,
	bool bUnified)
{
	USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
	Mesh->SetRefSkeleton(RefSkeleton);
	Mesh->CalculateInvRefMatrices();
	Mesh->GetMaterials().Add(FSkeletalMaterial(nullptr));
	Mesh->AllocateResourceForRendering();

	FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering();
	const bool bNeedsCPUAccess = true;
	const bool bUse16BitBoneIndex = false;
	const TArray<uint32> TriangleIndices = { 0, 1, 2 };

	for (int32 LODIdx = 0; LODIdx < PerLODBoneMaps.Num(); ++LODIdx)
	{
		Mesh->AddLODInfo();

		FSkeletalMeshLODRenderData* LOD = new FSkeletalMeshLODRenderData();
		LOD->StaticVertexBuffers.PositionVertexBuffer.Init(3, bNeedsCPUAccess);
		LOD->StaticVertexBuffers.StaticMeshVertexBuffer.Init(3, 1, bNeedsCPUAccess);
		LOD->MultiSizeIndexContainer.RebuildIndexBuffer(sizeof(uint16), TriangleIndices);

		TArray<FSkinWeightInfo> Weights;
		Weights.SetNumZeroed(3);
		for (FSkinWeightInfo& Weight : Weights)
		{
			Weight.InfluenceBones[0] = PerLODWeightedMapSlot[LODIdx];
			Weight.InfluenceWeights[0] = MAX_uint16;
		}

		LOD->SkinWeightVertexBuffer.SetMaxBoneInfluences(1);
		LOD->SkinWeightVertexBuffer.SetUse16BitBoneIndex(bUse16BitBoneIndex);
		LOD->SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);
		LOD->SkinWeightVertexBuffer = Weights;

		FSkelMeshRenderSection& Section = LOD->RenderSections.AddDefaulted_GetRef();
		Section.MaterialIndex = 0;
		Section.BaseVertexIndex = 0;
		Section.NumVertices = 3;
		Section.BaseIndex = 0;
		Section.NumTriangles = 1;
		Section.MaxBoneInfluences = 1;
		Section.bUnifiedBoneMap = bUnified;
		Section.BoneMap = FSkelMeshBoneMap(PerLODBoneMaps[LODIdx]);

		LOD->ActiveBoneIndices = PerLODBoneMaps[LODIdx];
		LOD->RequiredBones = PerLODBoneMaps[LODIdx];
		RenderData->LODRenderData.Add(LOD);
	}

	if (bUnified)
	{
		RenderData->InitUnifiedBoneMapFromLODs();
	}

	return Mesh;
}

#endif // WITH_DEV_AUTOMATION_TESTS
