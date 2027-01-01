// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "ChaosDeformableBase/DeformableRenderDataMerge.h"
#include "Animation/ReferenceSkeletonModifier.h"
#include "ReferenceSkeleton.h"
#include "Rendering/ColorVertexBuffer.h"
#include "Rendering/MultiSizeIndexContainer.h"
#include "Rendering/PositionVertexBuffer.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshVertexClothBuffer.h"
#include "Rendering/SkinWeightProfile.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "Rendering/StaticMeshVertexBuffer.h"
#include "StaticMeshVertexBuffers.h"
#if WITH_EDITOR
#include "GPUSkinVertexFactory.h"
#include "MeshBuild.h"
#include "Rendering/SkeletalMeshLODModel.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogChaosDeformableRenderDataMerge, Log, All);

namespace UE::Chaos::DeformableAssetBase
{
	namespace
	{
	// Merge a bone into a new skeleton and return its index in the new skeleton. The new skeleton must already have a root bone.
	int32 MergeBoneToSkeleton(const int32 BoneIndex, const FReferenceSkeleton& InSkeleton, FReferenceSkeleton& InOutSkeleton, const bool bCanRenameRoot)
	{
		const FName BoneName = InSkeleton.GetBoneName(BoneIndex);
		const int32 ParentBoneIndex = InSkeleton.GetParentIndex(BoneIndex);
		const int32 ExistingBoneIndex = InOutSkeleton.FindBoneIndex(BoneName);

		if (ParentBoneIndex == INDEX_NONE)  // Merging root bones
		{
			constexpr int32 RootBoneIndex = 0;  // A root bone always exists at index 0, created when the merged asset is initialized
			const FName ExistingRootBoneName = InOutSkeleton.GetBoneName(RootBoneIndex);

			if (ExistingBoneIndex != INDEX_NONE)  // This root bone has already been merged
			{
				UE_CLOGF(ExistingRootBoneName != BoneName,  // Warn if this bone is not the root in the existing hierarchy
					LogChaosDeformableRenderDataMerge, Warning, "Root bone [%ls] is no longer root bone in the merged hierarchy.", *BoneName.ToString());

				return ExistingBoneIndex;
			}
			else if (bCanRenameRoot)  // The first source renames the placeholder root (this also allows for the default "Root" name to be changed if required)
			{
				FReferenceSkeletonModifier ReferenceSkeletonModifier(InOutSkeleton, nullptr);
				ReferenceSkeletonModifier.Rename(ExistingRootBoneName, BoneName);

				UE_LOGF(LogChaosDeformableRenderDataMerge, Display, "Root bone name updated from [%ls] to [%ls].", *ExistingRootBoneName.ToString(), *BoneName.ToString());

				return RootBoneIndex;
			}
			else  // A later source's root keeps its name under the merged root, since renaming would lose the earlier sources' root bone
			{
				FReferenceSkeletonModifier ReferenceSkeletonModifier(InOutSkeleton, nullptr);

				FMeshBoneInfo MeshBoneInfo;
#if WITH_EDITORONLY_DATA
				MeshBoneInfo.ExportName = BoneName.ToString();
#endif
				MeshBoneInfo.Name = BoneName;
				MeshBoneInfo.ParentIndex = RootBoneIndex;
				const FTransform LocalTransform = InSkeleton.GetRefBonePose()[BoneIndex].GetRelativeTransform(InOutSkeleton.GetRefBonePose()[RootBoneIndex]);
				ReferenceSkeletonModifier.Add(MeshBoneInfo, LocalTransform);

				UE_LOGF(LogChaosDeformableRenderDataMerge, Warning, "Root bone [%ls] differs from the merged root bone [%ls] and has been added under it.", *BoneName.ToString(), *ExistingRootBoneName.ToString());

				return ReferenceSkeletonModifier.FindBoneIndex(BoneName);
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
					LogChaosDeformableRenderDataMerge, Warning, "Bone [%ls] has already been merged but with a different hierarchy for its parent [%ls].", *BoneName.ToString(), *ParentBoneName.ToString());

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

	TArray<int32> GetChildren(const TArray<FMeshBoneInfo>& MeshBoneInfos, const int32 ParentIndex)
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

	void LogHierarchy(const TArray<FMeshBoneInfo>& MeshBoneInfos, const int32 ParentIndex = INDEX_NONE, int32 Indent = 0)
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

			UE_LOGF(LogChaosDeformableRenderDataMerge, VeryVerbose, "%d - %ls", ChildIndex, *IndentedName);

			LogHierarchy(MeshBoneInfos, ChildIndex, Indent + 1);
		}
	}
	}  // namespace

	void MergeSkeletons(const FReferenceSkeleton& InSkeleton, FReferenceSkeleton& InOutSkeleton, TArray<int32>& OutBoneMap, const bool bCanRenameRoot)
	{
		const int32 NumBones = InSkeleton.GetNum();

		OutBoneMap.SetNumZeroed(NumBones);

		TBitArray BonesToProcess(true, NumBones);

		for (;;)
		{
			// Find the first unprocessed bone
			int32 BoneIndex = BonesToProcess.Find(true);
			if (BoneIndex == INDEX_NONE)
			{
				break;
			}

			// Replace by its parent in case they're not already processed (this assumes the bones aren't sorted to be on the safe side)
			for (int32 ParentBoneIndex = InSkeleton.GetParentIndex(BoneIndex);
				ParentBoneIndex != INDEX_NONE && BonesToProcess[ParentBoneIndex];
				ParentBoneIndex = InSkeleton.GetParentIndex(ParentBoneIndex))
			{
				BoneIndex = ParentBoneIndex;
			}

			// Merge the bone
			const int32 NewBoneIndex = MergeBoneToSkeleton(BoneIndex, InSkeleton, InOutSkeleton, bCanRenameRoot);
			OutBoneMap[BoneIndex] = NewBoneIndex;

			// Marked it as processed
			BonesToProcess[BoneIndex] = false;
		}

		UE_LOGF(LogChaosDeformableRenderDataMerge, VeryVerbose, "-------- Reference Skeleton Merging --------");
		LogHierarchy(InOutSkeleton.GetRefBoneInfo());
		UE_LOGF(LogChaosDeformableRenderDataMerge, VeryVerbose, "--------------------------------------------");
		for (int32 Index = 0; Index < OutBoneMap.Num(); ++Index)
		{
			UE_LOGF(LogChaosDeformableRenderDataMerge, VeryVerbose, "%d -> %d", Index, OutBoneMap[Index]);
		}
		UE_LOGF(LogChaosDeformableRenderDataMerge, VeryVerbose, "--------------------------------------------");
	}

	TArray<uint32> GetIndices(const FMultiSizeIndexContainer& MultiSizeIndexContainer, int32 VertexOffset)
	{
		TArray<uint32> IndexBuffer;
		if (MultiSizeIndexContainer.IsIndexBufferValid())
		{
			MultiSizeIndexContainer.GetIndexBuffer(IndexBuffer);
			if (VertexOffset)
			{
				for (uint32& Index : IndexBuffer)
				{
					Index += VertexOffset;
				}
			}
		}
		return IndexBuffer;
	}

	TArray<FVector3f> GetPositions(const FPositionVertexBuffer& PositionVertexBuffer)
	{
		const uint32 NumVertices = PositionVertexBuffer.GetNumVertices();
		TArray<FVector3f> Positions;
		Positions.SetNumUninitialized(NumVertices);
		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			Positions[VertexIndex] = PositionVertexBuffer.VertexPosition(VertexIndex);
		}
		return Positions;
	}

	TArray<FVector4f> GetTangents(const FStaticMeshVertexBuffer& StaticMeshVertexBuffer, int Axis)
	{
		const uint32 NumVertices = StaticMeshVertexBuffer.GetNumVertices();
		TArray<FVector4f> Tangents;
		Tangents.SetNumUninitialized(NumVertices);
		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			switch (Axis)
			{
			default: checkNoEntry();
			case 0: Tangents[VertexIndex] = StaticMeshVertexBuffer.VertexTangentX(VertexIndex); break;
			case 1: Tangents[VertexIndex] = StaticMeshVertexBuffer.VertexTangentY(VertexIndex); break;
			case 2: Tangents[VertexIndex] = StaticMeshVertexBuffer.VertexTangentZ(VertexIndex); break;
			}
		}
		return Tangents;
	}

	TArray<FVector2f> GetVertexUVs(const FStaticMeshVertexBuffer& StaticMeshVertexBuffer, const uint32 MaxTexCoords)
	{
		const uint32 NumVertices = StaticMeshVertexBuffer.GetNumVertices();
		const uint32 NumTexCoords = StaticMeshVertexBuffer.GetNumTexCoords();
		check(NumTexCoords <= MaxTexCoords);

		TArray<FVector2f> VertexUVs;
		VertexUVs.SetNumUninitialized(NumVertices * MaxTexCoords);

		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			for (uint32 UVIndex = 0; UVIndex < NumTexCoords; ++UVIndex)
			{
				VertexUVs[VertexIndex * MaxTexCoords + UVIndex] = StaticMeshVertexBuffer.GetVertexUV(VertexIndex, UVIndex);
			}
			for (uint32 UVIndex = NumTexCoords; UVIndex < MaxTexCoords; ++UVIndex)
			{
				VertexUVs[VertexIndex * MaxTexCoords + UVIndex] = FVector2f::ZeroVector;
			}
		}
		return VertexUVs;
	}

	TArray<FSkinWeightInfo> GetSkinWeights(const FSkinWeightVertexBuffer& SkinWeightVertexBuffer, const bool bUse16BitBoneWeight)
	{
		checkf(SkinWeightVertexBuffer.Use16BitBoneWeight() || !bUse16BitBoneWeight, TEXT("Weights can only be read from 8bit to 8bit, or 8bit to 16bit, but not 16bit to 8bit."));
		const bool bRenormalizeTo16BitBoneWeight = bUse16BitBoneWeight && !SkinWeightVertexBuffer.Use16BitBoneWeight();
		const uint32 MaxBoneInfluences = SkinWeightVertexBuffer.GetMaxBoneInfluences();
		const uint32 NumVertices = SkinWeightVertexBuffer.GetNumVertices();
		TArray<FSkinWeightInfo> SkinWeights;
		SkinWeights.SetNumUninitialized(NumVertices);
		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			FSkinWeightInfo& SkinWeight = SkinWeights[VertexIndex];
			if (!bRenormalizeTo16BitBoneWeight)
			{
				for (uint32 InfluenceIndex = 0; InfluenceIndex < MaxBoneInfluences; ++InfluenceIndex)
				{
					SkinWeight.InfluenceBones[InfluenceIndex] = SkinWeightVertexBuffer.GetBoneIndex(VertexIndex, InfluenceIndex);
					SkinWeight.InfluenceWeights[InfluenceIndex] = SkinWeightVertexBuffer.GetBoneWeight(VertexIndex, InfluenceIndex);
				}
			}
			else
			{
				uint16 TotalInfluenceWeight = 0;
				for (uint32 InfluenceIndex = 0; InfluenceIndex < MaxBoneInfluences; ++InfluenceIndex)
				{
					SkinWeight.InfluenceBones[InfluenceIndex] = SkinWeightVertexBuffer.GetBoneIndex(VertexIndex, InfluenceIndex);
					SkinWeight.InfluenceWeights[InfluenceIndex] = SkinWeightVertexBuffer.GetBoneWeight(VertexIndex, InfluenceIndex) << 8;
					TotalInfluenceWeight += SkinWeight.InfluenceWeights[InfluenceIndex];
				}
				SkinWeight.InfluenceWeights[0] += TNumericLimits<uint16>::Max() - TotalInfluenceWeight;
			}
			// Clear the extra influences in case MaxBoneInfluences is changed
			for (uint32 InfluenceIndex = MaxBoneInfluences; InfluenceIndex < MAX_TOTAL_INFLUENCES; ++InfluenceIndex)
			{
				SkinWeight.InfluenceBones[InfluenceIndex] = 0;
				SkinWeight.InfluenceWeights[InfluenceIndex] = 0;
			}
		}
		return SkinWeights;
	}

	TArray<FColor> GetVertexColors(const FStaticMeshVertexBuffers& StaticMeshVertexBuffers)
	{
		const uint32 NumVertices = StaticMeshVertexBuffers.PositionVertexBuffer.GetNumVertices();
		const FColorVertexBuffer& ColorVertexBuffer = StaticMeshVertexBuffers.ColorVertexBuffer;
		TArray<FColor> VertexColors;
		VertexColors.SetNumUninitialized(NumVertices);
		const bool bHasVertexColors = ColorVertexBuffer.GetAllocatedSize() != 0;
		if (bHasVertexColors)
		{
			check(ColorVertexBuffer.GetNumVertices() == NumVertices);
			for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
			{
				VertexColors[VertexIndex] = ColorVertexBuffer.VertexColor(VertexIndex);
			}
		}
		else
		{
			for (FColor& VertexColor : VertexColors)
			{
				VertexColor = FColor::White;
			}
		}
		return VertexColors;
	}

	TArray<FMeshToMeshVertData> GetClothMappingData(const TArray<FSkelMeshRenderSection>& RenderSections, const TArray<FGuid>* AssetGuids)
	{
		TArray<FMeshToMeshVertData> MappingData;
		int32 NumMappingData = 0;
		for (const FSkelMeshRenderSection& RenderSection : RenderSections)
		{
			if (!AssetGuids ||
				!RenderSection.ClothingData.AssetGuid.IsValid() ||
				AssetGuids->Find(RenderSection.ClothingData.AssetGuid) != INDEX_NONE)
			{
				for (const TArray<FMeshToMeshVertData>& ClothMappingDataLOD : RenderSection.ClothMappingDataLODs)
				{
					NumMappingData += ClothMappingDataLOD.Num();
				}
			}
		}
		MappingData.Reserve(NumMappingData);
		for (const FSkelMeshRenderSection& RenderSection : RenderSections)
		{
			if (!AssetGuids ||
				!RenderSection.ClothingData.AssetGuid.IsValid() ||
				AssetGuids->Find(RenderSection.ClothingData.AssetGuid) != INDEX_NONE)
			{
				for (const TArray<FMeshToMeshVertData>& ClothMappingDataLOD : RenderSection.ClothMappingDataLODs)
				{
					MappingData.Append(ClothMappingDataLOD);
				}
			}
		}
		return MappingData;
	}

	TArray<FClothBufferIndexMapping> GetClothBufferIndexMappings(
		const FSkeletalMeshVertexClothBuffer& ClothVertexBuffer,
		const TArray<FSkelMeshRenderSection>& RenderSections,
		const int32 VertexOffset,
		const TArray<FGuid>* AssetGuids)
	{
		int32 NumRenderSections = 0;
		for (const FSkelMeshRenderSection& RenderSection : RenderSections)
		{
			if (!AssetGuids ||
				!RenderSection.ClothingData.AssetGuid.IsValid() ||
				AssetGuids->Find(RenderSection.ClothingData.AssetGuid) != INDEX_NONE)
			{
				++NumRenderSections;
			}
		}

		TArray<FClothBufferIndexMapping> ClothBufferIndexMappings;
		if (!ClothVertexBuffer.GetClothIndexMapping().Num())
		{
			// Add empty mapping as some of the LOD sections have clothing
			ClothBufferIndexMappings.SetNumZeroed(NumRenderSections);  // FClothBufferIndexMapping has no default constructor
		}
		else
		{
			// Update the mappings index/offset
			for (int32 SectionIndex = 0; SectionIndex < RenderSections.Num(); ++SectionIndex)
			{
				const FSkelMeshRenderSection& RenderSection = RenderSections[SectionIndex];
				if (!AssetGuids ||
					!RenderSection.ClothingData.AssetGuid.IsValid() ||
					AssetGuids->Find(RenderSection.ClothingData.AssetGuid) != INDEX_NONE)
				{
					FClothBufferIndexMapping& ClothBufferIndexMapping = ClothBufferIndexMappings.Add_GetRef(ClothVertexBuffer.GetClothIndexMapping()[SectionIndex]);
					ClothBufferIndexMapping.BaseVertexIndex += VertexOffset;
					ClothBufferIndexMapping.MappingOffset += VertexOffset;
					// LODBiasStride stays the same since the number of mapping for this section hasn't changed
				}
			}
		}
		return ClothBufferIndexMappings;
	}

	void MergeBones(const FReferenceSkeleton& ReferenceSkeleton, const TArray<int32>& BoneMap, const TArray<FBoneIndexType>& BoneIndices, TArray<FBoneIndexType>& OutBoneIndices)
	{
		OutBoneIndices.Reserve(OutBoneIndices.Num() + BoneIndices.Num());
		for (const uint16 BoneIndex : BoneIndices)
		{
			// Out of range bones fall back to the root, like RemapSectionBoneMap
			OutBoneIndices.AddUnique(BoneMap.IsValidIndex(BoneIndex) ? BoneMap[BoneIndex] : 0);
		}
		ReferenceSkeleton.EnsureParentsExistAndSort(OutBoneIndices);
		OutBoneIndices.Shrink();
	}

	namespace
	{
	// Remap a section bone map to the merged skeleton. Bones missing from the bone map fall back to the root bone.
	FSkelMeshBoneMap RemapSectionBoneMap(const TArray<int32>& BoneMap, TConstArrayView<FBoneIndexType> SourceSectionBoneMap)
	{
		TArray<FBoneIndexType> RemappedBoneMap;
		RemappedBoneMap.Reserve(SourceSectionBoneMap.Num());
		for (const FBoneIndexType SourceBoneIndex : SourceSectionBoneMap)
		{
			if (BoneMap.IsValidIndex(SourceBoneIndex))
			{
				RemappedBoneMap.Add(static_cast<FBoneIndexType>(BoneMap[SourceBoneIndex]));
			}
			else
			{
				UE_LOGF(LogChaosDeformableRenderDataMerge, Warning,
					"Section bone %u out of range for the piece reference skeleton (size %d); using root.",
					SourceBoneIndex, BoneMap.Num());
				RemappedBoneMap.Add(0);
			}
		}

		return FSkelMeshBoneMap(MoveTemp(RemappedBoneMap));
	}
	}  // namespace

	bool MergeLODRenderData(
		const FConstLODRenderDataRef& LODRenderData,
		const TArray<FGuid>& AssetGuids,
		const int32 PieceIndexOffset,
		const int32 MaterialOffset,
		const FReferenceSkeleton& ReferenceSkeleton,
		const TArray<int32>& BoneMap,
		const FLODRenderDataRef& OutLODRenderData)
	{
		const uint32 VertexOffset = OutLODRenderData.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices();
		const uint32 NumVertices = VertexOffset + LODRenderData.StaticVertexBuffers.PositionVertexBuffer.GetNumVertices();

		// Merge index buffer
		TArray<uint32> IndexBuffer = GetIndices(OutLODRenderData.MultiSizeIndexContainer);
		const uint32 IndexOffset = IndexBuffer.Num();

		IndexBuffer.Append(GetIndices(LODRenderData.MultiSizeIndexContainer, VertexOffset));

		const uint8 DataTypeSize = (NumVertices < (uint32)TNumericLimits<uint16>::Max()) ? sizeof(uint16) : sizeof(uint32);
		OutLODRenderData.MultiSizeIndexContainer.RebuildIndexBuffer(DataTypeSize, IndexBuffer);

		// Merge positions
		TArray<FVector3f> Positions = GetPositions(OutLODRenderData.StaticVertexBuffers.PositionVertexBuffer);
		Positions.Append(GetPositions(LODRenderData.StaticVertexBuffers.PositionVertexBuffer));
		check(Positions.Num() == NumVertices);

		// Merge tangents
		const bool bUseHighPrecisionTangentBasis =
			OutLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseHighPrecisionTangentBasis() ||
			LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseHighPrecisionTangentBasis();

		TArray<FVector4f> Tangents[3];
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			Tangents[Axis] = GetTangents(OutLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer, Axis);
			Tangents[Axis].Append(GetTangents(LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer, Axis));
			check(Tangents[Axis].Num() == NumVertices);
		}

		// Merge UVs
		const uint32 MaxTexCoords = FMath::Max(
			LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords(),
			OutLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords());
		const bool bUseFullPrecisionUVs =
			OutLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseFullPrecisionUVs() ||
			LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetUseFullPrecisionUVs();

		TArray<FVector2f> VertexUVs = GetVertexUVs(OutLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer, MaxTexCoords);
		VertexUVs.Append(GetVertexUVs(LODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer, MaxTexCoords));
		check(VertexUVs.Num() == NumVertices * MaxTexCoords);

		// TODO: The pieces don't have any vertex attributes yet, merging them is non trivial due to no access to the names

		// Merge vertex colors
		const bool bHasVertexColors = NumVertices && (
			OutLODRenderData.StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize() != 0 ||
			LODRenderData.StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize() != 0);

		TArray<FColor> VertexColors;
		if (bHasVertexColors)
		{
			VertexColors = GetVertexColors(OutLODRenderData.StaticVertexBuffers);
			VertexColors.Append(GetVertexColors(LODRenderData.StaticVertexBuffers));
			check(VertexColors.Num() == NumVertices);
		}

		// Init vertex buffers
		FPositionVertexBuffer& PositionVertexBuffer = OutLODRenderData.StaticVertexBuffers.PositionVertexBuffer;
		FStaticMeshVertexBuffer& StaticMeshVertexBuffer = OutLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer;

		StaticMeshVertexBuffer.SetUseFullPrecisionUVs(bUseFullPrecisionUVs);
		StaticMeshVertexBuffer.SetUseHighPrecisionTangentBasis(bUseHighPrecisionTangentBasis);

		PositionVertexBuffer.Init(NumVertices);
		StaticMeshVertexBuffer.Init(NumVertices, MaxTexCoords);

		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			PositionVertexBuffer.VertexPosition(VertexIndex) = Positions[VertexIndex];
			StaticMeshVertexBuffer.SetVertexTangents(VertexIndex, Tangents[0][VertexIndex], Tangents[1][VertexIndex], Tangents[2][VertexIndex]);
			for (uint32 UVIndex = 0; UVIndex < MaxTexCoords; ++UVIndex)
			{
				StaticMeshVertexBuffer.SetVertexUV(VertexIndex, UVIndex, VertexUVs[VertexIndex * MaxTexCoords + UVIndex]);
			}
		}
		if (bHasVertexColors)
		{
			FColorVertexBuffer& ColorVertexBuffer = OutLODRenderData.StaticVertexBuffers.ColorVertexBuffer;
			ColorVertexBuffer.InitFromColorArray(VertexColors.GetData(), NumVertices);
		}

		// Skin weight buffer
		const bool bNeedsCPUAccess =
			OutLODRenderData.SkinWeightVertexBuffer.GetNeedsCPUAccess() ||
			LODRenderData.SkinWeightVertexBuffer.GetNeedsCPUAccess();
		const uint32 MaxBoneInfluences = FMath::Max(
			OutLODRenderData.SkinWeightVertexBuffer.GetMaxBoneInfluences(),
			LODRenderData.SkinWeightVertexBuffer.GetMaxBoneInfluences());
		const bool bUse16BitBoneIndex =
			OutLODRenderData.SkinWeightVertexBuffer.Use16BitBoneIndex() ||
			LODRenderData.SkinWeightVertexBuffer.Use16BitBoneIndex();
		const bool bUse16BitBoneWeight =
			OutLODRenderData.SkinWeightVertexBuffer.Use16BitBoneWeight() ||
			LODRenderData.SkinWeightVertexBuffer.Use16BitBoneWeight();

		// Skin weight bone indices are section-local, only the section bone maps below are remapped
		TArray<FSkinWeightInfo> SkinWeights = GetSkinWeights(OutLODRenderData.SkinWeightVertexBuffer, bUse16BitBoneWeight);
		SkinWeights.Append(GetSkinWeights(LODRenderData.SkinWeightVertexBuffer, bUse16BitBoneWeight));

		OutLODRenderData.SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);
		OutLODRenderData.SkinWeightVertexBuffer.SetMaxBoneInfluences(MaxBoneInfluences);
		OutLODRenderData.SkinWeightVertexBuffer.SetUse16BitBoneIndex(bUse16BitBoneIndex);
		OutLODRenderData.SkinWeightVertexBuffer.SetUse16BitBoneWeight(bUse16BitBoneWeight);
		OutLODRenderData.SkinWeightVertexBuffer = SkinWeights;  // Assigns the skin weights

		// TODO: The pieces don't have skin weight profiles yet, they will have to be merged once they do
		OutLODRenderData.SkinWeightProfilesData.Init(&OutLODRenderData.SkinWeightVertexBuffer);

		// Merge cloth data
		const bool bHasClothingData = NumVertices && (
			OutLODRenderData.ClothVertexBuffer.GetNumVertices() != 0 ||  // Note GetNumVertices() doesn't return NumVertices because
			LODRenderData.ClothVertexBuffer.GetNumVertices() != 0);      // of the LODBias there could be several mappings per vertex

		if (bHasClothingData)
		{
			TArray<FMeshToMeshVertData> ClothMappingData = GetClothMappingData(OutLODRenderData.RenderSections);
			ClothMappingData.Append(GetClothMappingData(LODRenderData.RenderSections, &AssetGuids));

			// Filtered sections can leave the mappings empty, and ClothVertexBuffer.Init crashes on empty input
			if (ClothMappingData.Num())
			{
				TArray<FClothBufferIndexMapping> ClothIndexMappings =
					GetClothBufferIndexMappings(OutLODRenderData.ClothVertexBuffer, OutLODRenderData.RenderSections);
				ClothIndexMappings.Append(
					GetClothBufferIndexMappings(LODRenderData.ClothVertexBuffer, LODRenderData.RenderSections, VertexOffset, &AssetGuids));

				OutLODRenderData.ClothVertexBuffer.Init(ClothMappingData, ClothIndexMappings);
			}
		}

		// Merge sections
		OutLODRenderData.RenderSections.Reserve(OutLODRenderData.RenderSections.Num() + LODRenderData.RenderSections.Num());

		for (const FSkelMeshRenderSection& RenderSection : LODRenderData.RenderSections)
		{
			const int32 PieceIndex = AssetGuids.Find(RenderSection.ClothingData.AssetGuid);
			if (PieceIndex != INDEX_NONE || !RenderSection.ClothingData.AssetGuid.IsValid())
			{
				FSkelMeshRenderSection& OutRenderSection = OutLODRenderData.RenderSections.AddDefaulted_GetRef();

				OutRenderSection.MaterialIndex = RenderSection.MaterialIndex + MaterialOffset;
				OutRenderSection.BaseIndex = RenderSection.BaseIndex + IndexOffset;
				OutRenderSection.NumTriangles = RenderSection.NumTriangles;
				OutRenderSection.bRecomputeTangent = RenderSection.bRecomputeTangent;
				OutRenderSection.bCastShadow = RenderSection.bCastShadow;
				OutRenderSection.bVisibleInRayTracing = RenderSection.bVisibleInRayTracing;
				OutRenderSection.RecomputeTangentsVertexMaskChannel = RenderSection.RecomputeTangentsVertexMaskChannel;
				OutRenderSection.BaseVertexIndex = RenderSection.BaseVertexIndex + VertexOffset;
				OutRenderSection.ClothMappingDataLODs = RenderSection.ClothMappingDataLODs;
				OutRenderSection.BoneMap = RemapSectionBoneMap(BoneMap, RenderSection.BoneMap);
				OutRenderSection.NumVertices = RenderSection.NumVertices;
				OutRenderSection.MaxBoneInfluences = RenderSection.MaxBoneInfluences;
				OutRenderSection.CorrespondClothAssetIndex = PieceIndex != INDEX_NONE ? PieceIndexOffset + PieceIndex : INDEX_NONE;
				OutRenderSection.ClothingData = RenderSection.ClothingData;
				OutRenderSection.DuplicatedVerticesBuffer.Init(0, TMap<int32, TArray<int32>>());
				OutRenderSection.bDisabled = RenderSection.bDisabled;
			}
		}

		// Update used bone indices
		MergeBones(ReferenceSkeleton, BoneMap, LODRenderData.ActiveBoneIndices, OutLODRenderData.ActiveBoneIndices);
		MergeBones(ReferenceSkeleton, BoneMap, LODRenderData.RequiredBones, OutLODRenderData.RequiredBones);

		// Half edges only read the merged index and position buffers, the caller rebuilds them since their buffer type differs per LOD render data type
		return NumVertices && (OutLODRenderData.bHasHalfEdges || LODRenderData.bHasHalfEdges);
	}

#if WITH_EDITOR
	void BuildLODModel(FSkeletalMeshLODModel& LODModel, const FSkeletalMeshLODRenderData& SourceLODRenderData, const ITargetPlatform* TargetPlatform)
	{
		check(TargetPlatform);

		LODModel.Empty();
		LODModel.MaxImportVertex = 0;
		LODModel.NumTexCoords = SourceLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer.GetNumTexCoords();
		LODModel.NumVertices = 0;

		const TArray<FSkelMeshRenderSection>& SourceSections = SourceLODRenderData.RenderSections;
		const int32 NumSections = SourceSections.Num();
		if (NumSections == 0)
		{
			return;
		}

		// Validate vertex buffers before reading
		const uint32 TotalVertices = SourceLODRenderData.GetNumVertices();
		const FPositionVertexBuffer& PositionBuffer = SourceLODRenderData.StaticVertexBuffers.PositionVertexBuffer;
		const FStaticMeshVertexBuffer& VertexBuffer = SourceLODRenderData.StaticVertexBuffers.StaticMeshVertexBuffer;
		const FColorVertexBuffer& ColorBuffer = SourceLODRenderData.StaticVertexBuffers.ColorVertexBuffer;
		const FSkinWeightVertexBuffer& SkinWeightBuffer = SourceLODRenderData.SkinWeightVertexBuffer;
		if (TotalVertices == 0 ||
			PositionBuffer.GetNumVertices() != TotalVertices ||
			VertexBuffer.GetNumVertices() != TotalVertices ||
			SkinWeightBuffer.GetNumVertices() != TotalVertices)
		{
			UE_LOGF(
				LogChaosDeformableRenderDataMerge,
				Warning,
				"BuildLODModel: skipping LOD with inconsistent vertex buffers (Total=%u, Pos=%u, Vert=%u, Skin=%u).",
				TotalVertices,
				PositionBuffer.GetNumVertices(),
				VertexBuffer.GetNumVertices(),
				SkinWeightBuffer.GetNumVertices());
			return;
		}

		// Platform-specific bone influence limits
		const int32 MaxBoneInfluencesFromUnlimitedBoneInfluences =
			FGPUBaseSkinVertexFactory::GetUnlimitedBoneInfluences(TargetPlatform) ? MAX_TOTAL_INFLUENCES : EXTRA_BONE_INFLUENCES;
		const int32 MaxBoneInfluencesFromPlatformProjectSettings =
			FGPUBaseSkinVertexFactory::GetBoneInfluenceLimitForAsset(0, TargetPlatform);
		const int32 MaxNumInfluences = FMath::Min(MaxBoneInfluencesFromUnlimitedBoneInfluences, MaxBoneInfluencesFromPlatformProjectSettings);

		// Read the global index buffer
		TArray<uint32> SourceIndices = GetIndices(SourceLODRenderData.MultiSizeIndexContainer);
		if (SourceIndices.IsEmpty())
		{
			UE_LOGF(LogChaosDeformableRenderDataMerge, Warning, "BuildLODModel: skipping LOD with empty index buffer.");
			return;
		}

		// Vertex colors are optional; only consume them when the buffer is sized to match the geometry.
		const bool bSourceHasVertexColors =
			ColorBuffer.GetAllocatedSize() != 0 &&
			ColorBuffer.GetNumVertices() == TotalVertices;
		const uint32 NumTexCoords = VertexBuffer.GetNumTexCoords();
		const uint32 SourceMaxBoneInfluences = SkinWeightBuffer.GetMaxBoneInfluences();

		// Build sections
		LODModel.Sections.SetNum(NumSections);

		for (int32 SectionIndex = 0; SectionIndex < NumSections; ++SectionIndex)
		{
			const FSkelMeshRenderSection& SourceSection = SourceSections[SectionIndex];
			FSkelMeshSection& OutSection = LODModel.Sections[SectionIndex];

			OutSection.OriginalDataSectionIndex = SectionIndex;
			OutSection.MaterialIndex = SourceSection.MaterialIndex;
			OutSection.NumTriangles = SourceSection.NumTriangles;
			OutSection.BaseIndex = SourceSection.BaseIndex;
			OutSection.BaseVertexIndex = SourceSection.BaseVertexIndex;
			OutSection.NumVertices = SourceSection.NumVertices;
			OutSection.bRecomputeTangent = SourceSection.bRecomputeTangent;
			OutSection.RecomputeTangentsVertexMaskChannel = SourceSection.RecomputeTangentsVertexMaskChannel;
			OutSection.bCastShadow = SourceSection.bCastShadow;
			OutSection.bVisibleInRayTracing = SourceSection.bVisibleInRayTracing;
			OutSection.bDisabled = SourceSection.bDisabled;
			OutSection.CorrespondClothAssetIndex = SourceSection.CorrespondClothAssetIndex;
			OutSection.ClothingData = SourceSection.ClothingData;
			OutSection.ClothMappingDataLODs = SourceSection.ClothMappingDataLODs;

			// Copy BoneMap directly (already in merged skeleton space)
			OutSection.BoneMap.Reset(SourceSection.BoneMap.Num());
			OutSection.BoneMap.Append(SourceSection.BoneMap.GetData(), SourceSection.BoneMap.Num());

			// Reconstruct FSoftSkinVertex array from vertex buffers
			const uint32 SectionBaseVertex = SourceSection.BaseVertexIndex;
			const int32 SectionNumVertices = SourceSection.NumVertices;
			OutSection.SoftVertices.SetNumUninitialized(SectionNumVertices);

			for (int32 VertexIndex = 0; VertexIndex < SectionNumVertices; ++VertexIndex)
			{
				const uint32 GlobalVertexIndex = SectionBaseVertex + VertexIndex;
				FSoftSkinVertex& SoftVertex = OutSection.SoftVertices[VertexIndex];

				// Position
				SoftVertex.Position = PositionBuffer.VertexPosition(GlobalVertexIndex);

				// Tangents (TangentX is vec3, TangentY is vec3, TangentZ is vec4 with determinant sign in W)
				const FVector4f TangentX = VertexBuffer.VertexTangentX(GlobalVertexIndex);
				const FVector4f TangentZ = VertexBuffer.VertexTangentZ(GlobalVertexIndex);
				SoftVertex.TangentX = FVector3f(TangentX.X, TangentX.Y, TangentX.Z);
				SoftVertex.TangentZ = TangentZ;
				// Reconstruct TangentY from X cross Z, with sign from TangentZ.W
				const FVector3f TangentZVec(TangentZ.X, TangentZ.Y, TangentZ.Z);
				SoftVertex.TangentY = FVector3f::CrossProduct(TangentZVec, SoftVertex.TangentX) * TangentZ.W;

				// UVs
				FMemory::Memzero(SoftVertex.UVs, sizeof(SoftVertex.UVs));
				for (uint32 UVIndex = 0; UVIndex < FMath::Min(NumTexCoords, (uint32)MAX_TEXCOORDS); ++UVIndex)
				{
					SoftVertex.UVs[UVIndex] = VertexBuffer.GetVertexUV(GlobalVertexIndex, UVIndex);
				}

				// Color
				SoftVertex.Color = bSourceHasVertexColors ? ColorBuffer.VertexColor(GlobalVertexIndex) : FColor::White;

				// Bone influences read from skin weight buffer (section-local indices into BoneMap),
				// capped at MAX_TOTAL_INFLUENCES to bound writes into FSoftSkinVertex's fixed-size arrays
				int32 NumNonZeroInfluences = 0;
				const uint32 SourceInfluenceLoopLimit = FMath::Min(SourceMaxBoneInfluences, (uint32)MAX_TOTAL_INFLUENCES);
				for (uint32 InfluenceIndex = 0; InfluenceIndex < SourceInfluenceLoopLimit; ++InfluenceIndex)
				{
					const uint16 BoneIndex = (uint16)SkinWeightBuffer.GetBoneIndex(GlobalVertexIndex, InfluenceIndex);
					const uint16 BoneWeight = SkinWeightBuffer.GetBoneWeight(GlobalVertexIndex, InfluenceIndex);
					if (BoneWeight > 0)
					{
						SoftVertex.InfluenceBones[NumNonZeroInfluences] = BoneIndex;
						SoftVertex.InfluenceWeights[NumNonZeroInfluences] = BoneWeight;
						++NumNonZeroInfluences;
					}
				}
				// Zero remaining influence slots
				for (int32 InfluenceIndex = NumNonZeroInfluences; InfluenceIndex < MAX_TOTAL_INFLUENCES; ++InfluenceIndex)
				{
					SoftVertex.InfluenceBones[InfluenceIndex] = 0;
					SoftVertex.InfluenceWeights[InfluenceIndex] = 0;
				}

				// Apply platform bone influence conforming if needed
				if (NumNonZeroInfluences > MaxNumInfluences)
				{
					// Sort influences by weight (descending), keep only MaxNumInfluences
					TArray<TPair<uint16, uint16>, TInlineAllocator<MAX_TOTAL_INFLUENCES>> SortedInfluences;
					SortedInfluences.Reserve(NumNonZeroInfluences);
					for (int32 InfluenceIndex = 0; InfluenceIndex < NumNonZeroInfluences; ++InfluenceIndex)
					{
						SortedInfluences.Emplace(SoftVertex.InfluenceWeights[InfluenceIndex], SoftVertex.InfluenceBones[InfluenceIndex]);
					}
					SortedInfluences.Sort(
						[](const TPair<uint16, uint16>& Left, const TPair<uint16, uint16>& Right)
						{
							return Left.Key > Right.Key;
						});

					// Keep top MaxNumInfluences and renormalize
					uint32 TotalWeight = 0;
					for (int32 InfluenceIndex = 0; InfluenceIndex < MaxNumInfluences; ++InfluenceIndex)
					{
						SoftVertex.InfluenceBones[InfluenceIndex] = SortedInfluences[InfluenceIndex].Value;
						SoftVertex.InfluenceWeights[InfluenceIndex] = SortedInfluences[InfluenceIndex].Key;
						TotalWeight += SoftVertex.InfluenceWeights[InfluenceIndex];
					}
					for (int32 InfluenceIndex = MaxNumInfluences; InfluenceIndex < MAX_TOTAL_INFLUENCES; ++InfluenceIndex)
					{
						SoftVertex.InfluenceBones[InfluenceIndex] = 0;
						SoftVertex.InfluenceWeights[InfluenceIndex] = 0;
					}
					// Redistribute to sum to max weight
					if (TotalWeight > 0 && TotalWeight != TNumericLimits<uint16>::Max())
					{
						const int32 WeightDiff = (int32)TNumericLimits<uint16>::Max() - (int32)TotalWeight;
						SoftVertex.InfluenceWeights[0] = (uint16)FMath::Clamp(
							(int32)SoftVertex.InfluenceWeights[0] + WeightDiff, 0, (int32)TNumericLimits<uint16>::Max());
					}
				}
			}

			OutSection.CalcMaxBoneInfluences();
			OutSection.CalcUse16BitBoneIndex();

			// Build overlapping vertices map
			const TArray<FSoftSkinVertex>& SoftVertices = OutSection.SoftVertices;
			using FVertexProjectionPair = TPair<float, int32>;
			TArray<FVertexProjectionPair> VertexProjectionPairs;
			VertexProjectionPairs.Reserve(SectionNumVertices);

			// Arbitrary non-axis-aligned projection to bucket spatially nearby vertices for overlap detection.
			// The non-uniform coefficients (summing to 1) avoid aligning with any axis or diagonal,
			// reducing collisions when vertices share one or two coordinates.
			constexpr float ProjectionCoefficientX = 0.30f;
			constexpr float ProjectionCoefficientY = 0.33f;
			constexpr float ProjectionCoefficientZ = 0.37f;

			for (int32 VertexIndex = 0; VertexIndex < SectionNumVertices; ++VertexIndex)
			{
				const FVector3f& Position = SoftVertices[VertexIndex].Position;
				const float ProjectedValue =
					ProjectionCoefficientX * Position.X +
					ProjectionCoefficientY * Position.Y +
					ProjectionCoefficientZ * Position.Z;
				VertexProjectionPairs.Emplace(ProjectedValue, VertexIndex);
			}
			VertexProjectionPairs.Sort(
				[](const FVertexProjectionPair& Left, const FVertexProjectionPair& Right)
				{
					return Left.Key < Right.Key;
				});

			for (int32 Index0 = 0; Index0 < VertexProjectionPairs.Num(); ++Index0)
			{
				const float ProjectedValue0 = VertexProjectionPairs[Index0].Key;
				const int32 VertexIndex0 = VertexProjectionPairs[Index0].Value;
				const FVector3f& Position0 = SoftVertices[VertexIndex0].Position;

				for (int32 Index1 = Index0 + 1;
					Index1 < VertexProjectionPairs.Num() && FMath::Abs(VertexProjectionPairs[Index1].Key - ProjectedValue0) <= UE_THRESH_POINTS_ARE_SAME;
					++Index1)
				{
					const int32 VertexIndex1 = VertexProjectionPairs[Index1].Value;
					const FVector3f& Position1 = SoftVertices[VertexIndex1].Position;

					if (PointsEqual(Position0, Position1))
					{
						OutSection.OverlappingVertices.FindOrAdd(VertexIndex0).Add(VertexIndex1);
						OutSection.OverlappingVertices.FindOrAdd(VertexIndex1).Add(VertexIndex0);
					}
				}
			}

			FSkelMeshSourceSectionUserData::GetSourceSectionUserData(LODModel.UserSectionsData, OutSection);

			LODModel.NumVertices += SectionNumVertices;
		}

		// Copy index buffer
		LODModel.IndexBuffer = MoveTemp(SourceIndices);

		// Build MeshToImportVertexMap
		LODModel.MeshToImportVertexMap.SetNumUninitialized(TotalVertices);
		for (uint32 VertexIndex = 0; VertexIndex < TotalVertices; ++VertexIndex)
		{
			LODModel.MeshToImportVertexMap[VertexIndex] = VertexIndex;
		}
		LODModel.MaxImportVertex = (TotalVertices > 0) ? (int32)(TotalVertices - 1) : 0;
		LODModel.NumTexCoords = FMath::Max(LODModel.NumTexCoords, 1u);

		// Copy ActiveBoneIndices and RequiredBones
		LODModel.ActiveBoneIndices = SourceLODRenderData.ActiveBoneIndices;
		LODModel.RequiredBones = SourceLODRenderData.RequiredBones;
	}
#endif  // WITH_EDITOR
}  // namespace UE::Chaos::DeformableAssetBase
