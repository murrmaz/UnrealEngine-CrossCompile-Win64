// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Animation/SkinnedMeshDeformerSelection.h"

#include "Animation/MeshDeformer.h"
#include "Animation/MeshDeformerProvider.h"
#include "Components/SkinnedMeshComponent.h"
#include "Engine/SkinnedAsset.h"
#include "Engine/SkinnedAssetCommon.h"
#include "EngineLogs.h"
#include "GPUSkinVertexFactory.h"
#include "HAL/IConsoleManager.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SceneInterface.h"
#include "SkinnedAssetEngineFunctions.h"

extern TAutoConsoleVariable<int32> CVarMeshDeformerMaxLod;

namespace UE::MeshDeformer
{
	FMeshDeformerSet SelectSkinnedMeshDeformers(const FSkinnedMeshDeformerSelectionParams& InParams)
	{
		const FSkeletalMeshRenderData* RenderData = InParams.RenderData;
		const USkinnedAsset* SkinnedAsset = InParams.SkinnedAsset;

		if (!RenderData
			|| !SkinnedAsset
			|| InParams.bNaniteSkinned)
		{
			// In order to select the right deformer, there needs to be a valid mesh and valid render data.
			return FMeshDeformerSet();
		}

		UMeshDeformer* ActiveDeformer = InParams.bUseHostDeformer ? InParams.HostDeformer : SkinnedAsset->GetPartial<FSkinnedAssetEngineFunctions>().GetDefaultMeshDeformer();

		const bool bIsDeformerRequestedByUser = ActiveDeformer != nullptr;

		// If there's no user-specified deformer, find out if we need to set a default deformer for
		// Unlimited Bone Influences.
		const EShaderPlatform ShaderPlatformToCheck = InParams.Scene ? InParams.Scene->GetShaderPlatform() : GShaderPlatformForFeatureLevel[GMaxRHIFeatureLevel];

		const bool bIsDeformerRequiredForUBI = FGPUBaseSkinVertexFactory::GetAlwaysUseDeformerForUnlimitedBoneInfluences(ShaderPlatformToCheck);

		if (!bIsDeformerRequestedByUser)
		{
			bool bShouldStillUseMeshDeformer = false;

			if (InParams.bAlwaysUseMeshDeformer)
			{
				bShouldStillUseMeshDeformer = true;
			}
			else if (bIsDeformerRequiredForUBI)
			{
				for (const FSkeletalMeshLODRenderData& LODRenderData : RenderData->LODRenderData)
				{
					if (LODRenderData.IsDataReady() &&
						LODRenderData.SkinWeightVertexBuffer.GetBoneInfluenceType() == UnlimitedBoneInfluence)
					{
						bShouldStillUseMeshDeformer = true;
						break;
					}
				}
			}

			if (bShouldStillUseMeshDeformer)
			{
				static IMeshDeformerProvider* MeshDeformerProvider = IMeshDeformerProvider::Get();

				if (MeshDeformerProvider)
				{
					IMeshDeformerProvider::FDefaultMeshDeformerSetup Setup;
					Setup.bIsRequestingDeformer = true;

					ActiveDeformer = MeshDeformerProvider->GetDefaultMeshDeformer(Setup);
					if (!ActiveDeformer)
					{
						UE_LOGF(LogSkeletalMesh, Error, "Failed to fetch default mesh deformer for a mesh that requires it: %ls. "
							"Ensure DefaultDeformer is set to a valid Deformer Graph asset in the project settings", *SkinnedAsset->GetPathName());
					}
				}
			}
		}

		if (!ActiveDeformer)
		{
			return FMeshDeformerSet();
		}

		// Currently only one active deformer is supported
		FMeshDeformerSet Result;
		Result.Deformers.Empty(1);
		Result.Deformers.Add(ActiveDeformer);

		const int32 NumRenderLODs = RenderData->LODRenderData.Num();
		const int32 NumLODs = SkinnedAsset->GetLODNum();
		int32 MaxLOD = 0;
		if (InParams.MaxLOD.IsSet())
		{
			MaxLOD = InParams.MaxLOD.GetValue();
		}
		else
		{
			const int32 MaxLODFromCVar = CVarMeshDeformerMaxLod.GetValueOnGameThread();
			MaxLOD = MaxLODFromCVar >= 0 ? MaxLODFromCVar : NumRenderLODs - 1;
		}

		// Every entry of this array will be written by the loop below
		Result.DeformerIndexForLOD.Empty(NumRenderLODs);
		Result.DeformerIndexForLOD.AddUninitialized(NumRenderLODs);

		for (int32 Index = 0; Index < NumRenderLODs; Index++)
		{
			const FSkeletalMeshLODRenderData& LODRenderData = RenderData->LODRenderData[Index];
			const bool bRequiredForUBI = bIsDeformerRequiredForUBI && LODRenderData.SkinWeightVertexBuffer.GetBoneInfluenceType() == UnlimitedBoneInfluence;

			const bool bAllowedByMaxLOD = Index <= MaxLOD;
			// There should be a LODInfo entry for this LOD, but if not, default to allowing the deformer
			const bool bAllowedByLODInfo = Index >= NumLODs || SkinnedAsset->GetLODInfo(Index)->bAllowMeshDeformer;

			// Always enable for UBI requests, conditional if it is either user requested or triggered by AlwaysUseMeshDeformer
			const bool bDeformerEnabledForThisLOD = bRequiredForUBI || ((bIsDeformerRequestedByUser || InParams.bAlwaysUseMeshDeformer) && bAllowedByMaxLOD && bAllowedByLODInfo);
			Result.DeformerIndexForLOD[Index] = bDeformerEnabledForThisLOD ? 0 : INDEX_NONE;
		}

		return Result;
	}
}
