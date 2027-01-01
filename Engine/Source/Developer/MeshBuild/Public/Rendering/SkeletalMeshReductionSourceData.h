// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Rendering/MorphTargetData.h"
#include "Serialization/BulkData.h"

#define UE_API MESHBUILD_API

class FSkeletalMeshLODModel;

/**
* Bulk data storage for raw ImportModel. This structure is deprecated, we now only store the original vertex and triangle count, see FInlineReductionCacheData.
*/
struct FReductionBaseSkeletalMeshBulkData
{
	/** Internally store bulk data as bytes. */
	FByteBulkData BulkData;

	//The custom version when this was load
	FCustomVersionContainer SerializeLoadingCustomVersionContainer;
	FPackageFileVersion UEVersion;
	int32 LicenseeUEVersion = 0;
	bool bUseSerializeLoadingCustomVersion = false;

	uint32 CacheLODVertexNumber = MAX_uint32;
	uint32 CacheLODTriNumber = MAX_uint32;

	/*
	 * Caching those value since this is a slow operation to load the bulk data to retrieve the original geometry information
	 */
	void CacheGeometryInfo(const FSkeletalMeshLODModel& SourceLODModel);

public:
	/** Default constructor. Exported for the tests in Engine. */
	UE_API FReductionBaseSkeletalMeshBulkData();

	/* Static function helper to serialize an array of reduction data. Exported for the tests in Engine. */
	UE_API static void Serialize(FArchive& Ar, TArray<FReductionBaseSkeletalMeshBulkData*>& ReductionBaseSkeletalMeshDatas, UObject* Owner, bool bOwnerHasVertexColors);

	/** Serialization. */
	void Serialize(class FArchive& Ar, class UObject* Owner, bool bOwnerHasVertexColors);

	/** Store a new raw mesh in the bulk data. */
	void SaveReductionData(FSkeletalMeshLODModel& BaseLODModel, TMap<FString, TArray<FMorphTargetDelta>>& BaseLODMorphTargetData, UObject* Owner, bool bOwnerHasVertexColors);

	/** Load the raw mesh from bulk data. */
	UE_API void LoadReductionData(FSkeletalMeshLODModel& BaseLODModel, TMap<FString, TArray<FMorphTargetDelta>>& BaseLODMorphTargetData, UObject* Owner, bool bOwnerHasVertexColors);

	/** Return the number of vertices and triangles store in this bulk data. */
	void GetGeometryInfo(uint32& LODVertexNumber, uint32& LODTriNumber, UObject* Owner, bool bOwnerHasVertexColors);

	FByteBulkData& GetBulkData() { return BulkData; }

	/** Empty the bulk data. */
	void EmptyBulkData() { BulkData.RemoveBulkData(); }

	/** Returns true if no bulk data is available for this mesh. */
	inline bool IsEmpty() const { return BulkData.GetBulkDataSize() == 0; }
};

struct FInlineReductionCacheData
{
	uint32 CacheLODVertexCount = MAX_uint32;
	uint32 CacheLODTriCount = MAX_uint32;

	/*
	 * Caching those value since this is a slow operation to load the bulk data to retrieve the original geometry information
	 */
	UE_API void SetCacheGeometryInfo(const FSkeletalMeshLODModel& SourceLODModel);

	UE_API void SetCacheGeometryInfo(uint32 LODVertexCount, uint32 LODTriCount);

	/** Return the cache count of vertices and triangles. */
	UE_API void GetCacheGeometryInfo(uint32& LODVertexCount, uint32& LODTriCount) const;
};

inline FArchive& operator<<(FArchive& Ar, FInlineReductionCacheData& InlineReductionCacheData)
{
	Ar << InlineReductionCacheData.CacheLODVertexCount;
	Ar << InlineReductionCacheData.CacheLODTriCount;
	return Ar;
}

#undef UE_API

#endif // WITH_EDITOR
