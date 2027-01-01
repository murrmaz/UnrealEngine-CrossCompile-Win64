// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "GPUSkinPublicDefs.h"
#include "ClothVertBoneData.generated.h"

// Bone data for a vertex
USTRUCT()
struct FClothVertBoneData
{
	GENERATED_BODY()

	FClothVertBoneData()
		: NumInfluences(0)
	{
		FMemory::Memset(BoneIndices, (uint8)INDEX_NONE, sizeof(BoneIndices));
		FMemory::Memset(BoneWeights, 0, sizeof(BoneWeights));
	}

	static const int8 MaxTotalInfluences = MAX_TOTAL_INFLUENCES;

	// Number of influences for this vertex.
	UPROPERTY()
	int32 NumInfluences;

	// Up to MAX_TOTAL_INFLUENCES bone indices that this vert is weighted to
	UPROPERTY()
	uint16 BoneIndices[MaxTotalInfluences];

	// The weights for each entry in BoneIndices
	UPROPERTY()
	float BoneWeights[MaxTotalInfluences];
};

