// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/SkeletalMeshBoneMap.h"

#include "Serialization/Archive.h"

FArchive& operator<<(FArchive& Ar, FSkelMeshBoneMap& BoneMap)
{
	if (Ar.IsLoading())
	{
		TArray<FBoneIndexType> Bones;
		Ar << Bones;
		BoneMap = FSkelMeshBoneMap(MoveTemp(Bones));
	}
	else if (BoneMap.Storage.IsValid())
	{
		Ar << BoneMap.Storage->Bones;
	}
	else
	{
		TArray<FBoneIndexType> EmptyBones;
		Ar << EmptyBones;
	}

	return Ar;
}
