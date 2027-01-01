// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#include "Rendering/MorphTargetData.h"
#include "Serialization/MemoryArchive.h"

#define UE_API ENGINE_API

class USkeletalMesh;
class UStaticMesh;


#if WITH_EDITOR
class FSkeletalMeshModel;

/**
* Data to cache serialization results for async asset building
*/
struct FFinishBuildMorphTargetData
{
	struct FMorphBuildEntry
	{
		FName MorphTargetName = NAME_None;
		TArray<FMorphTargetLODModel> MorphLODModels;
	};

	virtual ~FFinishBuildMorphTargetData() = default;

	/** Load morph target data in exact DDC [0..N-1] order */
	UE_API virtual void LoadFromMemoryArchive(FMemoryArchive& Ar);

	/** Save morph target data in exact DDC [0..N-1] order from MorphTargetNames and per-LOD MorphTargets maps */
	UE_API static void SaveFromLODModels(
		FMemoryArchive& Ar,
		TConstArrayView<FName> MorphTargetNames,
		const FSkeletalMeshModel& SkelMeshModel,
		int32 MinLODCount = 0);

	/** Returns true when LoadFromMemoryArchive populated build entries from DDC. */
	bool HasMorphBuildEntries() const
	{
		return bApplyMorphTargetsData;
	}

	/** Returns the ordered morph build entries loaded from DDC. */
	TConstArrayView<FMorphBuildEntry> GetMorphBuildEntries() const
	{
		return MorphBuildEntries;
	}

	/** Apply serialized data to skeletal mesh in game thread */
	UE_API virtual void ApplyEditorData(USkeletalMesh* SkeletalMesh, bool bIsSerializeSaving) const;

protected:
	bool bApplyMorphTargetsData = false;
	TArray<FMorphBuildEntry> MorphBuildEntries;
};
#endif

#undef UE_API
