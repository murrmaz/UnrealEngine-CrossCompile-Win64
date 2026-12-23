// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "HAL/LowLevelMemTracker.h"
#include "IO/IoHash.h"
#include "UnifiedBuffer.h"
#include "RenderGraphDefinitions.h"
#include "SceneManagement.h"
#include "Materials/MaterialInterface.h"
#include "Serialization/BulkData.h"
#include "Misc/MemoryReadStream.h"
#include "NaniteDefinitions.h"
#include "Rendering/NaniteResourceData.h"
#include "NaniteInterface.h"
#include "NaniteStreamingManagerInterface.h"
#include "NaniteVertexFactory.h"
#include "Templates/DontCopy.h"
#include "VertexFactory.h"
#include "Matrix3x4.h"
#include "SkeletalMeshTypes.h"
#include "ProfilingDebugging/RealtimeGPUProfiler.h"

#include "MeshComponentDebugRenderingDefines.h"

#define UE_API ENGINE_API

/** Whether Nanite::FSceneProxy should store data and enable codepaths needed for debug rendering. */
#if PLATFORM_WINDOWS
#define NANITE_ENABLE_DEBUG_RENDERING ENABLE_MESH_COMPONENT_DEBUG_RENDERING
#else
#define NANITE_ENABLE_DEBUG_RENDERING 0
#endif

DECLARE_STATS_GROUP( TEXT("Nanite"), STATGROUP_Nanite, STATCAT_Advanced );

DECLARE_GPU_STAT_NAMED_EXTERN(NaniteStreaming, TEXT("Nanite Streaming"));
DECLARE_GPU_STAT_NAMED_EXTERN(NaniteReadback, TEXT("Nanite Readback"));


namespace UE::DerivedData { struct FCacheKeyProxy; }

struct FMeshNaniteSettings;
class FNaniteVertexFactory;

class FStaticMeshSectionArray;
class FSkelMeshSectionArray;

struct FStaticMeshSection;
struct FSkelMeshSection;

namespace Nanite
{

struct FPageInfo
{
	uint32 GPUPageIndex;
	uint32 NumClusters;
	uint32 RuntimeResourceID;

	bool operator==(const FPageInfo& Other) const
	{
		return GPUPageIndex == Other.GPUPageIndex
			&& NumClusters == Other.NumClusters
			&& RuntimeResourceID == Other.RuntimeResourceID;
	}

	/** Hash function. */
	friend uint32 GetTypeHash(const FPageInfo& In)
	{
		return HashCombine(HashCombine(In.GPUPageIndex, In.NumClusters), In.RuntimeResourceID);
	}
};

struct FInstanceDraw
{
	uint32 InstanceId;
	uint32 ViewId;
};

#if WITH_EDITOR

struct FMeshSkinningData
{
	// Max # of bones used to skin the vertices in this section 
	uint32 MaxBoneInfluences;

	/** Vertex color channel to mask recompute tangents. R=0,G=1,B=2,A=None=3 */
	ESkinVertexColorChannel RecomputeTangentsVertexMaskChannel;

	// The soft vertices of this section.
	TArray<FSoftSkinVertex> SoftVertices;

	/** Map between a vertex index and all vertices that share the same position **/
	TMap<int32, TArray<int32>> OverlappingVertices;

	// The bones which are used by the vertices of this section. Indices of bones in the USkeletalMesh::RefSkeleton array
	TArray<uint16> BoneMap;

	/**
	 * The cloth deformer mapping data to each required cloth LOD.
	 * Raytracing may require a different deformer LOD to the one being simulated/rendered.
	 * The outer array indexes the LOD bias to this LOD. The inner array indexes the vertex mapping data.
	 * For example, if this LODModel is LOD3, then ClothMappingDataLODs[1] will point to defomer data that are using cloth LOD2.
	 * Then ClothMappingDataLODs[2] will point to defomer data that are using cloth LOD1, ...etc.
	 * ClothMappingDataLODs[0] will always point to defomer data that are using the same cloth LOD as this section LOD,
	 * this is convenient for cases where the cloth LOD bias is not known/required.
	 */
	TArray<TArray<FMeshToMeshVertData>> ClothMappingDataLODs;

	/** Clothing data for this section, clothing is only present if ClothingData.IsValid() returns true */
	FClothingSectionData ClothingData;

	// INDEX_NONE if not set
	int16 CorrespondClothAssetIndex;

	/*
	 * The LOD index at which any generated lower quality LODs will include this section.
	 * A value of -1 mean the section will always be include when generating a LOD
	 */
	int32 GenerateUpToLodIndex;

	/*
	 * This represent the original section index in the imported data. The original data is chunk per material,
	 * we use this index to store user section modification. The user cannot change a BONE chunked section data,
	 * since the BONE chunk can be per-platform. Do not use this value to index the Sections array, only the user
	 * section data should be index by this value.
	 */
	int32 OriginalDataSectionIndex;

	/*
	 * If this section was produce because of BONE chunking, the parent section index will be valid.
	 * If the section is not the result of skin vertex chunking, this value will be INDEX_NONE.
	 * Use this value to know if the section was BONE chunked:
	 * if(ChunkedParentSectionIndex != INDEX_NONE) will be true if the section is BONE chunked
	 */
	int32 ChunkedParentSectionIndex;
};

#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA

// The Nanite builder's mesh sections (Nanite/NaniteMeshDataSection.h in MeshBuild, which only builds with editor-only data link).
class FMeshDataSectionArray;

// The static mesh conversions also run when a displaced mesh with editor-only data loads its cooked sections.
UE_API FMeshDataSectionArray BuildMeshSections(const FStaticMeshSectionArray& InSections);
UE_API FStaticMeshSectionArray BuildStaticMeshSections(const FMeshDataSectionArray& InSections);

#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR

UE_API FMeshDataSectionArray BuildMeshSections(const TConstArrayView<const FSkelMeshSection> InSections);
UE_API FSkelMeshSectionArray BuildSkeletalMeshSections(const FMeshDataSectionArray& InSections);

#endif // WITH_EDITOR

/** Serializes the resources, reading the cook setting that sends streamable pages to the optional payload. */
UE_API void SerializeResources(FArchive& Ar, FResources& Resources, UObject* Owner, bool bCooked);

#if WITH_EDITOR
/** Frees the streaming pages of resources that can fetch them again from the derived data cache. */
UE_API void DropBulkData(FResources& Resources);
#endif

} // namespace Nanite

#undef UE_API
