// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/IndirectArray.h"
#include "Rendering/NaniteInterface.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "RHIDefinitions.h"
#include "Templates/FunctionFwd.h"

#define UE_API ENGINE_API

struct FMeshUVChannelInfo;
struct FResourceSizeEx;
namespace Nanite { struct FNaniteMeshDataStats; }

/** What the owning asset decided for serializing the render data of the whole mesh. */
struct FSkeletalMeshRenderDataSerializeParams
{
	/** Cooked data for desktop has the min LOD of mobile, as a bias to the desktop min LOD. The bias is only read when saving. */
	bool bSerializeMobileMinLOD = false;
	int32 MobileMinLODBias = 0;

	/** Loading data cooked for the editor: the first LOD to use. */
	int32 MinLODIndex = 0;

	bool bSupportRayTracing = true;
};

/**
 * The render data of a skeletal mesh. It doesn't know its asset: the functions in SkeletalMeshRenderDataInputs.h serialize it and
 * init its resources with the asset's settings, and those in SkeletalMeshRenderDataBuild.h build it.
 */
class FSkeletalMeshRenderData
{
public:
	/** Per-LOD render data. */
	TIndirectArray<FSkeletalMeshLODRenderData> LODRenderData;

	/** Nanite resource data. */
	TPimplPtr<Nanite::FResources> NaniteResourcesPtr;

#if WITH_EDITORONLY_DATA
	/** Diagnostic per-category GPU byte breakdown of the built Nanite data. Null when the build didn't fill it, for example after a DDC load. */
	TPimplPtr<Nanite::FNaniteMeshDataStats> NaniteMeshDataStats;
#endif

	/** True if rhi resources are initialized */
	bool bReadyForStreaming;

	/** Const after serialization. */
	uint8 NumInlinedLODs;

	/** Const after serialization. */
	uint8 NumNonOptionalLODs;

	/** [RenderThread] Index of the most detailed valid LOD. */
	uint8 CurrentFirstLODIdx;

	/** [GameThread/RenderThread] Future value of CurrentFirstLODIdx. */
	uint8 PendingFirstLODIdx;

	/** Runtime LOD bias modifier for this skeletal mesh */
	uint8 LODBiasModifier;

	/** Whether ray tracing acceleration structures should be created for this mesh. Decided by the owning asset. */
	bool bSupportRayTracing;

	/** Optional, name of the owning skeletal mesh */
	FName OwnerName = NAME_None;

#if RHI_RAYTRACING
	RayTracing::FGeometryGroupHandle RayTracingGeometryGroupHandle;
#endif

#if WITH_EDITORONLY_DATA
	/** UV data used for streaming accuracy debug view modes. In sync for rendering thread */
	TArray<FMeshUVChannelInfo> UVChannelDataPerMaterial;

	/** The derived data key associated with this render data. */
	FString DerivedDataKey;

	/** The next cached derived data in the list. */
	TUniquePtr<class FSkeletalMeshRenderData> NextCachedRenderData;
#endif

	UE_API FSkeletalMeshRenderData();
	UE_API ~FSkeletalMeshRenderData();

#if WITH_EDITOR
	/** Replaces the UV data of the materials, one entry per material, on the render thread when it can already read them. */
	UE_API void SyncUVChannelData(TArray<FMeshUVChannelInfo>&& InUVChannelDataPerMaterial);
#endif

	/**
	 * Serialize to/from the specified archive.
	 *
	 * @param Owner The object the bulk data belongs to
	 * @param GetLODParams Called for each LOD, right before it is serialized
	 * @param OnSkinWeightProfilesLoaded Called for each LOD that loads skin weight profiles, before their render resources exist
	 */
	void Serialize(
		FArchive& Ar,
		UObject* Owner,
		const FSkeletalMeshRenderDataSerializeParams& Params,
		TFunctionRef<FSkeletalMeshLODSerializeParams(int32 LODIndex)> GetLODParams,
		TFunctionRef<void(int32 LODIndex, FSkinWeightProfilesData& SkinWeightProfilesData)> OnSkinWeightProfilesLoaded);

	/**
	 * Initializes the rendering resources of the LODs. The caller inits the Nanite resources first, since streaming can start once this is done.
	 *
	 * @param DebugName The owning asset, for the debug names of ray tracing geometry
	 * @param GetLODOwnerName Returns the owning asset and LOD, for resource tracking
	 */
	void InitLODResources(bool bNeedsVertexColors, FName DebugName, TFunctionRef<FName(int32 LODIndex)> GetLODOwnerName);

	/** Releases the rendering resources of the LODs. The caller releases the Nanite resources. */
	void ReleaseLODResources();

	/** Return the resource size */
	UE_API void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize);

	/** Initializes the static ray tracing geometry for the specified LOD (if necessary). */
	UE_API void InitStaticRayTracingGeometry(int32 LODIndex);

	/** Releases the static ray tracing geometry for the specified LOD (if it's the last reference). */
	UE_API void ReleaseStaticRayTracingGeometry(int32 LODIndex);

	/** Get the estimated memory overhead of buffers marked as NeedsCPUAccess. */
	UE_API SIZE_T GetCPUAccessMemoryOverhead() const;

	/** Returns the number of bone influences per vertex. */
	UE_API uint32 GetNumBoneInfluences() const;

	/** Returns the number of bone influences per vertex starting at MinLODIdx. */
	UE_API uint32 GetNumBoneInfluences(int32 MinLODIdx) const;

	/** Return first valid LOD index starting at MinLODIdx. */
	UE_API int32 GetFirstValidLODIdx(int32 MinLODIdx) const;

	/** Return the last LOD index with vertices, or INDEX_NONE. */
	UE_API int32 GetLastValidLODIdx() const;

	/** Return the pending first LODIdx that can be used. */
	inline int32 GetPendingFirstLODIdx(int32 MinLODIdx) const
	{
		return GetFirstValidLODIdx(FMath::Max<int32>(PendingFirstLODIdx, MinLODIdx));
	}

	/** Check if any render section casts shadows */
	UE_API bool AnyRenderSectionCastsShadows(int32 MinLODIdx) const;

	/** 
	 * Return the pending first LOD that can be used for rendering starting at MinLODIdx.
	 * This takes into account the streaming status from PendingFirstLODIdx, 
	 * and MinLODIdx is expected to be USkeletalMesh::MinLOD, which is platform specific.
	 */
	inline const FSkeletalMeshLODRenderData* GetPendingFirstLOD(int32 MinLODIdx) const
	{
		const int32 PendingFirstIdx = GetPendingFirstLODIdx(MinLODIdx);
		return PendingFirstIdx == INDEX_NONE ? nullptr : &LODRenderData[PendingFirstIdx];
	}

	bool IsInitialized() const
	{
		return bInitialized;
	}

	bool HasUnifiedBoneMap() const
	{
		return !UnifiedBoneMap.IsEmpty();
	}

	TConstArrayView<FBoneIndexType> GetUnifiedBoneMap() const
	{
		return UnifiedBoneMap;
	}

	/** Sets the unified bone map of a mesh that is being built. Its sections must be built with the same map. */
	void SetUnifiedBoneMap(const FSkelMeshBoneMap& InUnifiedBoneMap)
	{
		UnifiedBoneMap = InUnifiedBoneMap;
	}

	/** Populate the shared unified bone map from LOD sections and alias every section to it. */
	UE_API void InitUnifiedBoneMapFromLODs();

	/** Remaps bone indices across all LOD sections, keeping unified bone maps shared. */
	UE_API void RemapBoneMaps(TFunctionRef<FBoneIndexType(FBoneIndexType)> RemapFunc);

	UE_API bool HasValidNaniteData() const;

	UE_API bool IsLODDataReady() const;

private:
	/** When populated, all sections share the same unified bone map across LODs. */
	FSkelMeshBoneMap UnifiedBoneMap;

	/** Count the number of LODs that are inlined and not streamable. Starting from the last LOD and stopping at the first non inlined LOD. */
	int32 GetNumNonStreamingLODs() const;
	/** Count the number of LODs that not optional and guarantied to be installed. Starting from the last LOD and stopping at the first optional LOD. */
	int32 GetNumNonOptionalLODs() const;

	/** True if the resource has been initialized. */
	bool bInitialized = false;
};

#undef UE_API
