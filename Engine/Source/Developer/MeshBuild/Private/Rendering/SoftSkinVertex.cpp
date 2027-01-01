// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SoftSkinVertex.h"

#if WITH_EDITOR

#include "BoneIndices.h"
#include "PackedNormal.h"
#include "RenderAssetsLogs.h"
#include "Serialization/Archive.h"
#include "SkeletalMeshTypes.h"
#include "UObject/AnimObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

/**
* Serializer
*
* @param Ar - archive to serialize with
* @param V - vertex to serialize
* @return archive that was used
*/
FArchive& operator<<(FArchive& Ar, FSoftSkinVertex& V)
{
	Ar << V.Position;

	if (Ar.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::IncreaseNormalPrecision)
	{
		FDeprecatedSerializedPackedNormal Temp;
		Ar << Temp;
		V.TangentX = Temp;
		Ar << Temp;
		V.TangentY = Temp;
		Ar << Temp;
		V.TangentZ = Temp;
	}
	else
	{
		Ar << V.TangentX << V.TangentY << V.TangentZ;
	}

	for (int32 UVIdx = 0; UVIdx < MAX_TEXCOORDS; ++UVIdx)
	{
		Ar << V.UVs[UVIdx];
	}

	Ar << V.Color;

	if (Ar.IsLoading())
	{
		FMemory::Memzero(V.InfluenceBones);
		FMemory::Memzero(V.InfluenceWeights);
	}

	// All bone indices come before the weights, in the order of the members: TArray::BulkSerialize needs the same layout as in memory
	const bool bBeforeIncreaseBoneIndexLimitPerChunk = Ar.CustomVer(FAnimObjectVersion::GUID) < FAnimObjectVersion::IncreaseBoneIndexLimitPerChunk;
	for (uint32 InfluenceIndex = 0; InfluenceIndex < MAX_INFLUENCES_PER_STREAM; InfluenceIndex++)
	{
		if (Ar.IsLoading() && bBeforeIncreaseBoneIndexLimitPerChunk)
		{
			uint8 BoneIndex = 0;
			Ar << BoneIndex;
			V.InfluenceBones[InfluenceIndex] = BoneIndex;
		}
		else
		{
			Ar << V.InfluenceBones[InfluenceIndex];
		}
	}

	if (Ar.UEVer() >= VER_UE4_SUPPORT_8_BONE_INFLUENCES_SKELETAL_MESHES)
	{
		for (uint32 InfluenceIndex = MAX_INFLUENCES_PER_STREAM; InfluenceIndex < EXTRA_BONE_INFLUENCES; InfluenceIndex++)
		{
			if (Ar.IsLoading() && bBeforeIncreaseBoneIndexLimitPerChunk)
			{
				uint8 BoneIndex = 0;
				Ar << BoneIndex;
				V.InfluenceBones[InfluenceIndex] = BoneIndex;
			}
			else
			{
				Ar << V.InfluenceBones[InfluenceIndex];
			}
		}
	}

	if (Ar.CustomVer(FAnimObjectVersion::GUID) >= FAnimObjectVersion::UnlimitedBoneInfluences)
	{
		for (uint32 InfluenceIndex = EXTRA_BONE_INFLUENCES; InfluenceIndex < MAX_TOTAL_INFLUENCES; InfluenceIndex++)
		{
			Ar << V.InfluenceBones[InfluenceIndex];
		}
	}

	if (!Ar.IsLoading() || Ar.CustomVer(FUE5MainStreamObjectVersion::GUID) >= FUE5MainStreamObjectVersion::IncreasedSkinWeightPrecision)
	{
		for (uint32 InfluenceIndex = 0; InfluenceIndex < MAX_TOTAL_INFLUENCES; InfluenceIndex++)
		{
			Ar << V.InfluenceWeights[InfluenceIndex];
		}
	}
	else
	{
		uint32 MaxInfluences = MAX_INFLUENCES_PER_STREAM;
		if (Ar.CustomVer(FAnimObjectVersion::GUID) >= FAnimObjectVersion::UnlimitedBoneInfluences)
		{
			MaxInfluences = MAX_TOTAL_INFLUENCES;
		}
		else if (Ar.UEVer() >= VER_UE4_SUPPORT_8_BONE_INFLUENCES_SKELETAL_MESHES)
		{
			MaxInfluences = EXTRA_BONE_INFLUENCES;
		}

		uint8 OldInfluence = 0;
		for (uint32 InfluenceIndex = 0; InfluenceIndex < MaxInfluences; InfluenceIndex++)
		{
			Ar << OldInfluence;
			V.InfluenceWeights[InfluenceIndex] = (static_cast<uint16>(OldInfluence) << 8) | OldInfluence;
		}
	}

	return Ar;
}

static_assert(sizeof(uint16) == sizeof(FBoneIndexType));

uint16 FSoftSkinVertex::GetMaximumWeight() const
{
	uint16 MaxInfluenceWeight = 0;

	for (int32 Index = 0; Index < MAX_TOTAL_INFLUENCES; Index++)
	{
		const uint16 Weight = InfluenceWeights[Index];

		if (Weight > MaxInfluenceWeight)
		{
			MaxInfluenceWeight = Weight;
		}
	}

	return MaxInfluenceWeight;
}

void FSoftSkinVertex::RemapToUnifiedBones(TConstArrayView<uint16> BoneMap, const FSkeletalMeshUnifiedBoneIndices& UnifiedBoneIndices)
{
	check(UnifiedBoneIndices.IsValid());

	for (int32 InfluenceIndex = 0; InfluenceIndex < MAX_TOTAL_INFLUENCES; ++InfluenceIndex)
	{
		const int32 LocalBoneIndex = InfluenceBones[InfluenceIndex];
		if (LocalBoneIndex >= BoneMap.Num())
		{
			UE_LOGF(LogSkeletalMesh, Error,
				UTF8TEXT("RemapToUnifiedBones: LocalBoneIndex %d >= BoneMap.Num() %d (influence %d, weight %d). ")
					 UTF8TEXT("Vertex references a BoneMap slot that doesn't exist — likely bone reduction ")
					 UTF8TEXT("shrunk the BoneMap without remapping all vertex indices."),
				LocalBoneIndex, BoneMap.Num(), InfluenceIndex, (int32)InfluenceWeights[InfluenceIndex]);
			InfluenceBones[InfluenceIndex] = 0;
			InfluenceWeights[InfluenceIndex] = 0;
			continue;
		}

		const int32 SkeletonBoneIndex = BoneMap[LocalBoneIndex];
		if (!UnifiedBoneIndices.IsSkeletonIndexInRange(SkeletonBoneIndex))
		{
			UE_LOGF(LogSkeletalMesh, Error,
				"RemapToUnifiedBones: skeleton bone %d is past the last bone of the unified map",
				SkeletonBoneIndex);
			InfluenceBones[InfluenceIndex] = 0;
			InfluenceWeights[InfluenceIndex] = 0;
			continue;
		}

		const uint16 UnifiedIndex = UnifiedBoneIndices.GetSkeletonToUnifiedIndex(SkeletonBoneIndex);
		if (UnifiedIndex == 0xFFFF && InfluenceWeights[InfluenceIndex] != 0)
		{
			UE_LOGF(LogSkeletalMesh, Error,
				UTF8TEXT("RemapToUnifiedBones: skeleton bone %d (from BoneMap[%d]) has no unified mapping ")
					 UTF8TEXT("but vertex has non-zero weight %d — vertex references a bone not in the unified map."),
				SkeletonBoneIndex, LocalBoneIndex, (int32)InfluenceWeights[InfluenceIndex]);
			InfluenceBones[InfluenceIndex] = 0;
			InfluenceWeights[InfluenceIndex] = 0;
			continue;
		}

		InfluenceBones[InfluenceIndex] = UnifiedIndex;
	}
}

#endif // WITH_EDITOR
