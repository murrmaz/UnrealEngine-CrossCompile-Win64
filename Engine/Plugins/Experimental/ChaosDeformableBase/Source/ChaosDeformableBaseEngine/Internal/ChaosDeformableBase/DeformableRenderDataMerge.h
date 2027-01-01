// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BoneIndices.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Math/Color.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"
#include "Math/Vector4.h"
#include "Misc/Guid.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Tasks/Task.h"

#define UE_API CHAOSDEFORMABLEBASEENGINE_API

struct FReferenceSkeleton;
struct FSkinWeightInfo;
struct FSkelMeshRenderSection;
struct FMeshToMeshVertData;
struct FClothBufferIndexMapping;
class FMultiSizeIndexContainer;
class FPositionVertexBuffer;
class FStaticMeshVertexBuffer;
struct FStaticMeshVertexBuffers;
class FSkinWeightVertexBuffer;
class FSkeletalMeshVertexClothBuffer;
class FSkeletalMeshLODModel;
class ITargetPlatform;

/**
 * Render data merging shared by the assets assembled from several pieces (outfit and deformable assets).
 */
namespace UE::Chaos::DeformableAssetBase
{
	/**
	 * Merge InSkeleton into InOutSkeleton, and return the InSkeleton to InOutSkeleton bone index map.
	 * @param bCanRenameRoot True for the first source, whose root renames the placeholder root; a later source's differently named root is added under the merged root.
	 */
	UE_API void MergeSkeletons(const FReferenceSkeleton& InSkeleton, FReferenceSkeleton& InOutSkeleton, TArray<int32>& OutBoneMap, bool bCanRenameRoot);

	UE_API TArray<uint32> GetIndices(const FMultiSizeIndexContainer& MultiSizeIndexContainer, int32 VertexOffset = 0);

	UE_API TArray<FVector3f> GetPositions(const FPositionVertexBuffer& PositionVertexBuffer);

	UE_API TArray<FVector4f> GetTangents(const FStaticMeshVertexBuffer& StaticMeshVertexBuffer, int Axis);

	UE_API TArray<FVector2f> GetVertexUVs(const FStaticMeshVertexBuffer& StaticMeshVertexBuffer, const uint32 MaxTexCoords);

	/** Return the skin weights, renormalized from 8 to 16 bits when bUse16BitBoneWeight is set. The bone indices stay section-local. */
	UE_API TArray<FSkinWeightInfo> GetSkinWeights(const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const bool bUse16BitBoneWeight);

	UE_API TArray<FColor> GetVertexColors(const FStaticMeshVertexBuffers& StaticMeshVertexBuffers);

	UE_API TArray<FMeshToMeshVertData> GetClothMappingData(const TArray<FSkelMeshRenderSection>& RenderSections, const TArray<FGuid>* AssetGuids = nullptr);

	UE_API TArray<FClothBufferIndexMapping> GetClothBufferIndexMappings(
		const FSkeletalMeshVertexClothBuffer& ClothVertexBuffer,
		const TArray<FSkelMeshRenderSection>& RenderSections,
		const int32 VertexOffset = 0,
		const TArray<FGuid>* AssetGuids = nullptr);

	UE_API void MergeBones(const FReferenceSkeleton& ReferenceSkeleton, const TArray<int32>& BoneMap, const TArray<FBoneIndexType>& BoneIndices, TArray<FBoneIndexType>& OutBoneIndices);

#if WITH_EDITOR
	/** Convert one LOD of merged render data into a LOD model for the given target platform, conforming the bone influences to the platform limits. */
	void BuildLODModel(FSkeletalMeshLODModel& OutLODModel, const FSkeletalMeshLODRenderData& SourceLODRenderData, const ITargetPlatform* TargetPlatform);
#endif

	/** The LOD buffers read by MergeLODRenderData, shared by FSkeletalMeshLODRenderData and the lighter outfit construction LOD render data. */
	struct FConstLODRenderDataRef
	{
		const TArray<FSkelMeshRenderSection>& RenderSections;
		const FMultiSizeIndexContainer& MultiSizeIndexContainer;
		const FStaticMeshVertexBuffers& StaticVertexBuffers;
		const FSkinWeightVertexBuffer& SkinWeightVertexBuffer;
		const FSkeletalMeshVertexClothBuffer& ClothVertexBuffer;
		const TArray<FBoneIndexType>& ActiveBoneIndices;
		const TArray<FBoneIndexType>& RequiredBones;
		bool bHasHalfEdges;
	};

	/** The LOD buffers written by MergeLODRenderData. */
	struct FLODRenderDataRef
	{
		TArray<FSkelMeshRenderSection>& RenderSections;
		FMultiSizeIndexContainer& MultiSizeIndexContainer;
		FStaticMeshVertexBuffers& StaticVertexBuffers;
		FSkinWeightVertexBuffer& SkinWeightVertexBuffer;
		FSkeletalMeshVertexClothBuffer& ClothVertexBuffer;
		FSkinWeightProfilesData& SkinWeightProfilesData;
		TArray<FBoneIndexType>& ActiveBoneIndices;
		TArray<FBoneIndexType>& RequiredBones;
		bool bHasHalfEdges;
	};

	template<typename LODRenderDataType>
	FConstLODRenderDataRef MakeConstLODRenderDataRef(const LODRenderDataType& LODRenderData)
	{
		return { LODRenderData.RenderSections, LODRenderData.MultiSizeIndexContainer, LODRenderData.StaticVertexBuffers, LODRenderData.SkinWeightVertexBuffer,
			LODRenderData.ClothVertexBuffer, LODRenderData.ActiveBoneIndices, LODRenderData.RequiredBones, LODRenderData.HalfEdgeBuffer.IsCPUDataValid() };
	}

	template<typename LODRenderDataType>
	FLODRenderDataRef MakeLODRenderDataRef(LODRenderDataType& LODRenderData)
	{
		return { LODRenderData.RenderSections, LODRenderData.MultiSizeIndexContainer, LODRenderData.StaticVertexBuffers, LODRenderData.SkinWeightVertexBuffer,
			LODRenderData.ClothVertexBuffer, LODRenderData.SkinWeightProfilesData, LODRenderData.ActiveBoneIndices, LODRenderData.RequiredBones, LODRenderData.HalfEdgeBuffer.IsCPUDataValid() };
	}

	/**
	 * Append one LOD of a piece's render data to the merged LOD render data.
	 * Sections whose clothing data isn't one of AssetGuids are filtered out; a kept section's piece index is PieceIndexOffset plus its index in AssetGuids.
	 * @return True when the merged LOD has half edges, so its half edge buffer must be rebuilt.
	 */
	UE_API bool MergeLODRenderData(
		const FConstLODRenderDataRef& LODRenderData,
		const TArray<FGuid>& AssetGuids,
		const int32 PieceIndexOffset,
		const int32 MaterialOffset,
		const FReferenceSkeleton& ReferenceSkeleton,
		const TArray<int32>& BoneMap,
		const FLODRenderDataRef& OutLODRenderData);

	/** Typed wrapper rebuilding the half edge buffer, whose type differs between the LOD render data types. */
	template<typename InLODRenderDataType, typename OutLODRenderDataType>
	void MergeLODRenderData(
		const InLODRenderDataType& LODRenderData,
		const TArray<FGuid>& AssetGuids,
		const int32 PieceIndexOffset,
		const int32 MaterialOffset,
		const FReferenceSkeleton& ReferenceSkeleton,
		const TArray<int32>& BoneMap,
		OutLODRenderDataType& OutLODRenderData)
	{
		if (MergeLODRenderData(MakeConstLODRenderDataRef(LODRenderData), AssetGuids, PieceIndexOffset, MaterialOffset, ReferenceSkeleton, BoneMap, MakeLODRenderDataRef(OutLODRenderData)))
		{
			OutLODRenderData.HalfEdgeBuffer.CleanUp();
			OutLODRenderData.HalfEdgeBuffer.Init(*OutLODRenderData.MultiSizeIndexContainer.GetIndexBuffer(), OutLODRenderData.StaticVertexBuffers.PositionVertexBuffer);
		}
	}

	/**
	 * Append all LODs of a piece's render data to the merged render data, adding the missing merged LODs.
	 * The merged LOD count is the max across sources; a source with fewer LODs has no sections at the higher LODs.
	 * The LODs are merged in parallel.
	 */
	template<typename InRenderDataType, typename OutRenderDataType>
	void MergeRenderData(
		const InRenderDataType& InRenderData,
		const TArray<FGuid>& AssetGuids,
		const int32 PieceIndexOffset,
		const int32 MaterialOffset,
		const FReferenceSkeleton& ReferenceSkeleton,
		const TArray<int32>& BoneMap,
		OutRenderDataType& OutRenderData)
	{
		using FInLODRenderDataArray = decltype(InRenderData.LODRenderData);
		using FOutLODRenderDataArray = decltype(OutRenderData.LODRenderData);
		using FOutLODRenderData = typename FOutLODRenderDataArray::ElementType;

		const FInLODRenderDataArray& InLODRenderData = InRenderData.LODRenderData;
		FOutLODRenderDataArray& OutLODRenderData = OutRenderData.LODRenderData;

		const int32 NumLODs = InLODRenderData.Num();
		OutLODRenderData.Reserve(NumLODs);
		while (OutLODRenderData.Num() < NumLODs)
		{
			OutLODRenderData.Add(new FOutLODRenderData());
		}

		if (NumLODs > 1)
		{
			// Each task only writes its own LOD
			TArray<UE::Tasks::FTask> PendingTasks;
			PendingTasks.Reserve(NumLODs);
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				PendingTasks.Add(UE::Tasks::Launch(UE_SOURCE_LOCATION, [LODIndex, &InLODRenderData, &AssetGuids, PieceIndexOffset, MaterialOffset, &ReferenceSkeleton, &BoneMap, &OutLODRenderData]()
					{
						MergeLODRenderData(InLODRenderData[LODIndex], AssetGuids, PieceIndexOffset, MaterialOffset, ReferenceSkeleton, BoneMap, OutLODRenderData[LODIndex]);
					}));
			}
			UE::Tasks::Wait(PendingTasks);
		}
		else if (NumLODs == 1)
		{
			MergeLODRenderData(InLODRenderData[0], AssetGuids, PieceIndexOffset, MaterialOffset, ReferenceSkeleton, BoneMap, OutLODRenderData[0]);
		}

		OutRenderData.bSupportRayTracing = OutRenderData.bSupportRayTracing || InRenderData.bSupportRayTracing;

		// All the merged LODs, an earlier source can have more LODs than this one
		OutRenderData.NumInlinedLODs = OutLODRenderData.Num();
		OutRenderData.NumNonOptionalLODs = OutLODRenderData.Num();
	}

	/**
	 * Merge one source asset into a multi-piece asset, once per source: skeleton, pieces (bone indices remapped), materials, and the render data sections of these pieces.
	 * The merged sections' CorrespondClothAssetIndex is their piece index in the whole merged asset, so it matches the simulation groups.
	 * @param OutMergedPieceGuids Appended with the guids of this source's pieces.
	 */
	template<typename PieceType, typename InRenderDataType, typename OutRenderDataType>
	void MergeSourceAsset(
		const FReferenceSkeleton& InReferenceSkeleton,
		const InRenderDataType* const InRenderData,
		TConstArrayView<FSkeletalMaterial> InMaterials,
		TArray<PieceType>&& InPieces,
		FReferenceSkeleton& OutReferenceSkeleton,
		OutRenderDataType* const OutRenderData,
		TArray<FSkeletalMaterial>& OutMaterials,
		TArray<PieceType>& OutPieces,
		TArray<FGuid>& OutMergedPieceGuids)
	{
		TArray<int32> BoneMap;
		MergeSkeletons(InReferenceSkeleton, OutReferenceSkeleton, BoneMap, /*bCanRenameRoot =*/ OutPieces.IsEmpty());

		TArray<FGuid> AssetGuids;
		AssetGuids.Reserve(InPieces.Num());
		for (PieceType& Piece : InPieces)
		{
			Piece.RemapBoneIndices(BoneMap);  // The pieces own their copies, so the remap doesn't touch the source asset
			AssetGuids.Add(Piece.AssetGuid);
		}
		const int32 PieceIndexOffset = OutPieces.Num();  // The pieces already merged come first, so this source's sections are indexed after them
		OutPieces.Append(MoveTemp(InPieces));
		OutMergedPieceGuids.Append(AssetGuids);

		const int32 MaterialOffset = OutMaterials.Num();
		OutMaterials.Append(InMaterials.GetData(), InMaterials.Num());  // TODO: Merge duplicate material slots, see GetOutfitClothCollectionsNode.cpp for the fix up code to update.

		if (InRenderData && OutRenderData)
		{
			MergeRenderData(*InRenderData, AssetGuids, PieceIndexOffset, MaterialOffset, OutReferenceSkeleton, BoneMap, *OutRenderData);
		}
	}
}  // namespace UE::Chaos::DeformableAssetBase

#undef UE_API
