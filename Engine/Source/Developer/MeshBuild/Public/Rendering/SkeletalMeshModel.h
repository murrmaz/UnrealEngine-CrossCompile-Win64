// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "CoreMinimal.h"
#include "Containers/IndirectArray.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshReductionSourceData.h"

#define UE_API MESHBUILD_API

class FSkeletalMeshLODModel;
class FArchive;

/** What loading a model saved by an old version needs to know about the mesh that owns it. Not used for other content, or for saving. */
struct FSkeletalMeshModelLegacyLoadInputs
{
	/** Whether the owner has vertex colors */
	bool bHasVertexColors = false;

	/** For each LOD, whether it has been simplified. A LOD that isn't in the array counts as simplified */
	TArray<bool> HasLODBeenSimplified;
};

/**
* Imported resources for a skeletal mesh.
*/
class FSkeletalMeshModel
{
public:
	/** GUID to indicate this version of data. Needs to change when modifications are made to model, so that derived data is regenerated. */
	FGuid SkeletalMeshModelGUID;
	/** If this GUID was generated from a hash of the data, or randomly generated when it was changed */
	bool bGuidIsHash;

	/** Per-LOD data. */
	TIndirectArray<FSkeletalMeshLODModel> LODModels;

	/** Default constructor. */
	UE_API FSkeletalMeshModel();

#if WITH_EDITOR
	/** Creates a new GUID for this Model */
	UE_API void GenerateNewGUID();

	/** 
	 *	Util to regenerate a GUID for this Model based on hashing its data 
	 *	Used by old content, rather than a random new GUID.
	 */
	UE_API void GenerateGUIDFromHash(UObject* Owner);

	/** Get current GUID Id as a string, for DDC key */
	UE_API FString GetIdString() const;

	UE_API void SyncronizeLODUserSectionsData();

	UE_API FString GetLODModelIdString() const;

	UE_API void EmptyOriginalReductionSourceMeshData();
	
	/* When user reduce an imported LOD with itself (BaseLOD == TargetLOD), we need to store some imported model data so we can reduce again from the same data.*/
	/* We do not need to store such a data, since we can use the USkeletalMesh::MeshEditorDataObject which have the imported data */
	TArray<FReductionBaseSkeletalMeshBulkData*> OriginalReductionSourceMeshData_DEPRECATED;

	/* When user reduce an imported LOD with itself (BaseLOD == TargetLOD), we need to store the geometry count (vertex count and triangle count).
	We use this data to query if the reduction is active when the reduction criterion is an absolute vertex/triangle number*/
	TArray<FInlineReductionCacheData> InlineReductionCacheDatas;
#endif

	/** Serialize to/from the specified archive.. */
	UE_API void Serialize(FArchive& Ar, UObject* Owner, const FSkeletalMeshModelLegacyLoadInputs& LegacyLoadInputs);

	void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize);

private:
	void SerializeLODModels(FArchive& Ar, UObject* Owner, bool bOwnerHasVertexColors);
};

#undef UE_API

#endif // WITH_EDITOR