// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BoneIndices.h"
#include "Containers/Array.h"
#include "UObject/NameTypes.h"

#if WITH_EDITOR

class FSkeletalMeshImportData;
struct FImportedSkinWeightProfileData;
struct FMorphTargetLODModel;

/** Restores the parts of a LOD's import data that old assets stored only in the LOD model. */
namespace UE::SkeletalMesh::Private
{
	/** Adds a morph target of a LOD model to the LOD's import data. InVertexMap maps the LOD model's vertices to import points. */
	void AddMorphTarget(FSkeletalMeshImportData& ImportData, const FName InMorphTargetName, const FMorphTargetLODModel& InMorphTargetModel, const TArray<uint32>& InVertexMap);

	/** Adds a skin weight profile of a LOD model to the LOD's import data. InVertexMap maps the LOD model's vertices to import points. */
	void AddSkinWeightProfile(FSkeletalMeshImportData& ImportData, const FName InProfileName, const FImportedSkinWeightProfileData& InProfileData, const TArray<int32>& InVertexMap, const TArray<FBoneIndexType>& InBoneIndexMap);
}

#endif // WITH_EDITOR
