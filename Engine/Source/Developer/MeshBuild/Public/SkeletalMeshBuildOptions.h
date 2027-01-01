// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Engine/SkeletalMeshBuildSettings.h"
#include "MeshBuild.h"

class ITargetPlatform;

/** How a LOD model of a skeletal mesh is built. Usually filled from the build settings of the LOD. */
struct FSkeletalMeshBuildOptions
{
	int32 BoneInfluenceLimit = 0;
	bool bRemoveDegenerateTriangles = false;
	bool bComputeNormals = true;
	bool bComputeTangents = true;
	bool bUseMikkTSpace = false;
	bool bComputeWeightedNormals = false;
	bool bCacheOptimize = true;
	bool bKeepPolygons = false;
	FOverlappingThresholds OverlappingThresholds;
	const ITargetPlatform* TargetPlatform = nullptr;

	void FillOptions(const FSkeletalMeshBuildSettings& SkeletalMeshBuildSettings)
	{
		OverlappingThresholds.ThresholdPosition = SkeletalMeshBuildSettings.ThresholdPosition;
		OverlappingThresholds.ThresholdTangentNormal = SkeletalMeshBuildSettings.ThresholdTangentNormal;
		OverlappingThresholds.ThresholdUV = SkeletalMeshBuildSettings.ThresholdUV;
		OverlappingThresholds.MorphThresholdPosition = SkeletalMeshBuildSettings.MorphThresholdPosition;
		BoneInfluenceLimit = SkeletalMeshBuildSettings.BoneInfluenceLimit;
		bComputeNormals = SkeletalMeshBuildSettings.bRecomputeNormals;
		bComputeTangents = SkeletalMeshBuildSettings.bRecomputeTangents;
		bUseMikkTSpace = SkeletalMeshBuildSettings.bUseMikkTSpace;
		bComputeWeightedNormals = SkeletalMeshBuildSettings.bComputeWeightedNormals;
		bRemoveDegenerateTriangles = SkeletalMeshBuildSettings.bRemoveDegenerates;
	}
};
