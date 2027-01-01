// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Deprecated forwarders kept for two engine versions. OutfitAssetUtility.h isn't included since it warns when included, so the definitions carry the export.
#include "Animation/ReferenceSkeletonModifier.h"
#include "ChaosDeformableBase/DeformableRenderDataMerge.h"
#include "ChaosLog.h"
#include "ReferenceSkeleton.h"

namespace UE::Chaos::OutfitAsset
{
	CHAOSOUTFITASSETENGINE_API int32 MergeBoneToSkeleton(const int32 BoneIndex, const FReferenceSkeleton& InSkeleton, FReferenceSkeleton& InOutSkeleton)
	{
		const FName BoneName = InSkeleton.GetBoneName(BoneIndex);
		const int32 ParentBoneIndex = InSkeleton.GetParentIndex(BoneIndex);
		const int32 ExistingBoneIndex = InOutSkeleton.FindBoneIndex(BoneName);

		if (ParentBoneIndex == INDEX_NONE)  // Merging root bones
		{
			constexpr int32 RootBoneIndex = 0;  // A root bone always exists at index 0 (actually created in the UChaosOutfit::Init() function)
			const FName ExistingRootBoneName = InOutSkeleton.GetBoneName(RootBoneIndex);

			if (ExistingBoneIndex != INDEX_NONE)  // This root bone has already been merged
			{
				UE_CLOGF(ExistingRootBoneName != BoneName,  // Warn if this bone is not the root in the existing hierarchy
					LogChaos, Warning, "Root bone [%ls] is no longer root bone in the merged hierarchy.", *BoneName.ToString());

				return ExistingBoneIndex;
			}
			else  // The existing root bone has a different name and must be renamed (this also allows for the UChaosOutfit::Init() "Root" name to be changed if required)
			{
				FReferenceSkeletonModifier ReferenceSkeletonModifier(InOutSkeleton, nullptr);
				ReferenceSkeletonModifier.Rename(ExistingRootBoneName, BoneName);

				UE_LOGF(LogChaos, Display, "Root bone name updated from [%ls] to [%ls].", *ExistingRootBoneName.ToString(), *BoneName.ToString());

				return RootBoneIndex;
			}
		}
		else  // Merging non root bones
		{
			const FName ParentBoneName = InSkeleton.GetBoneName(ParentBoneIndex);
			const int32 ExistingParentBoneIndex = InOutSkeleton.FindBoneIndex(ParentBoneName);
			checkf(ExistingParentBoneIndex != INDEX_NONE, TEXT("Parent bones must always be merged first before their children."));

			if (ExistingBoneIndex != INDEX_NONE)  // This bone has already been merged
			{
				UE_CLOGF(ExistingParentBoneIndex != InOutSkeleton.GetParentIndex(ExistingBoneIndex),  // Warn if the found bone parent's position doesn't match the original parent bone name's position
					LogChaos, Warning, "Bone [%ls] has already been merged to an Outfit but with a different hierarchy for its parent [%ls].", *BoneName.ToString(), *ParentBoneName.ToString());

				return ExistingBoneIndex;
			}
			else  // This bone hasn't been merged yet, add it as a new bone under its merged parent
			{
				FReferenceSkeletonModifier ReferenceSkeletonModifier(InOutSkeleton, nullptr);

				FMeshBoneInfo MeshBoneInfo;
#if WITH_EDITORONLY_DATA
				MeshBoneInfo.ExportName = BoneName.ToString();
#endif
				MeshBoneInfo.Name = BoneName;
				MeshBoneInfo.ParentIndex = ExistingParentBoneIndex;
				ReferenceSkeletonModifier.Add(MeshBoneInfo, InSkeleton.GetRefBonePose()[BoneIndex]);

				return ReferenceSkeletonModifier.FindBoneIndex(BoneName);
			}
		}
	}

	CHAOSOUTFITASSETENGINE_API TArray<int32> GetChildren(const TArray<FMeshBoneInfo>& MeshBoneInfos, const int32 ParentIndex)
	{
		TArray<int32> Children;
		for (int32 Index = 0; Index < MeshBoneInfos.Num(); ++Index)
		{
			const FMeshBoneInfo& MeshBoneInfo = MeshBoneInfos[Index];
			if (MeshBoneInfo.ParentIndex == ParentIndex)
			{
				Children.Emplace(Index);
			}
		}
		return Children;
	}

	CHAOSOUTFITASSETENGINE_API void LogHierarchy(const TArray<FMeshBoneInfo>& MeshBoneInfos, const int32 ParentIndex, int32 Indent)
	{
		auto MakeIndentString = [](const int32 Indent) -> FString
			{
				FString IndentString;
				for (int32 Index = 0; Index < Indent; ++Index)
				{
					IndentString += TEXT("   ");
				}
				return IndentString;
			};

		const FString IndentString = MakeIndentString(Indent);

		for (const int32 ChildIndex : GetChildren(MeshBoneInfos, ParentIndex))
		{
			const FString IndentedName = IndentString + MeshBoneInfos[ChildIndex].Name.ToString();

			UE_LOGF(LogChaos, VeryVerbose, "%d - %ls", ChildIndex, *IndentedName);

			LogHierarchy(MeshBoneInfos, ChildIndex, Indent + 1);
		}
	}

	CHAOSOUTFITASSETENGINE_API void MergeSkeletons(const FReferenceSkeleton& InSkeleton, FReferenceSkeleton& InOutSkeleton, TArray<int32>& OutBoneMap)
	{
		// The old merge always renamed the root
		DeformableAssetBase::MergeSkeletons(InSkeleton, InOutSkeleton, OutBoneMap, /*bCanRenameRoot =*/ true);
	}

	CHAOSOUTFITASSETENGINE_API TArray<uint32> GetIndices(const FMultiSizeIndexContainer& MultiSizeIndexContainer, int32 VertexOffset)
	{
		return DeformableAssetBase::GetIndices(MultiSizeIndexContainer, VertexOffset);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FVector3f> GetPositions(const FPositionVertexBuffer& PositionVertexBuffer)
	{
		return DeformableAssetBase::GetPositions(PositionVertexBuffer);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FVector4f> GetTangents(const FStaticMeshVertexBuffer& StaticMeshVertexBuffer, int Axis)
	{
		return DeformableAssetBase::GetTangents(StaticMeshVertexBuffer, Axis);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FVector2f> GetVertexUVs(const FStaticMeshVertexBuffer& StaticMeshVertexBuffer, const uint32 MaxTexCoords)
	{
		return DeformableAssetBase::GetVertexUVs(StaticMeshVertexBuffer, MaxTexCoords);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FSkinWeightInfo> GetSkinWeights(const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const bool bUse16BitBoneWeight)
	{
		return DeformableAssetBase::GetSkinWeights(SkinWeightVertexBuffer, bUse16BitBoneWeight);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FSkinWeightInfo> GetSkinWeights(const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const bool bUse16BitBoneWeight, const TArray<int32>* const BoneMap)
	{
		TArray<FSkinWeightInfo> SkinWeights = DeformableAssetBase::GetSkinWeights(SkinWeightVertexBuffer, bUse16BitBoneWeight);
		if (BoneMap)
		{
			const uint32 MaxBoneInfluences = SkinWeightVertexBuffer.GetMaxBoneInfluences();
			for (FSkinWeightInfo& SkinWeight : SkinWeights)
			{
				for (uint32 InfluenceIndex = 0; InfluenceIndex < MaxBoneInfluences; ++InfluenceIndex)
				{
					SkinWeight.InfluenceBones[InfluenceIndex] = (*BoneMap)[SkinWeight.InfluenceBones[InfluenceIndex]];
				}
			}
		}
		return SkinWeights;
	}

	CHAOSOUTFITASSETENGINE_API TArray<FColor> GetVertexColors(const FStaticMeshVertexBuffers& StaticMeshVertexBuffers)
	{
		return DeformableAssetBase::GetVertexColors(StaticMeshVertexBuffers);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FMeshToMeshVertData> GetClothMappingData(const TArray<FSkelMeshRenderSection>& RenderSections, const TArray<FGuid>* AssetGuids)
	{
		return DeformableAssetBase::GetClothMappingData(RenderSections, AssetGuids);
	}

	CHAOSOUTFITASSETENGINE_API TArray<FClothBufferIndexMapping> GetClothBufferIndexMappings(
		const FSkeletalMeshVertexClothBuffer& ClothVertexBuffer,
		const TArray<FSkelMeshRenderSection>& RenderSections,
		const int32 VertexOffset,
		const TArray<FGuid>* AssetGuids)
	{
		return DeformableAssetBase::GetClothBufferIndexMappings(ClothVertexBuffer, RenderSections, VertexOffset, AssetGuids);
	}

	CHAOSOUTFITASSETENGINE_API void MergeBones(const FReferenceSkeleton& ReferenceSkeleton, const TArray<int32>& BoneMap, const TArray<FBoneIndexType>& BoneIndices, TArray<FBoneIndexType>& OutBoneIndices)
	{
		DeformableAssetBase::MergeBones(ReferenceSkeleton, BoneMap, BoneIndices, OutBoneIndices);
	}
}  // namespace UE::Chaos::OutfitAsset
