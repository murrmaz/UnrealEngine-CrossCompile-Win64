// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"
#include "Misc/Optional.h"

#define UE_API ENGINE_API

class FArchive;
class FSkeletalMeshLODRenderData;
class FSkeletalMeshRenderData;
class USkinnedAsset;
struct FSkeletalMeshLODSerializeParams;
struct FSkelMeshRenderSectionSerializeParams;

/** Serializes skeletal mesh render data and inits its resources, with inputs read from the settings of the asset that owns it. */
namespace UE::SkeletalMeshRenderData
{

/**
 * Serialize to/from the specified archive.
 *
 * For derived data stored under a key from USkinnedAsset::BuildDerivedDataKey, bDerivedDataHasWireframe says whether the mesh's build version has the
 * wireframe of polygons. Without a value the version of the archive decides, and the key has to cover the data format by other means.
 */
UE_API void Serialize(FSkeletalMeshRenderData& RenderData, FArchive& Ar, USkinnedAsset& Owner, TOptional<bool> bDerivedDataHasWireframe = {});

/** Serializes the part of a LOD that might be streamed. */
UE_API void SerializeStreamedLOD(FSkeletalMeshLODRenderData& LODRenderData, FArchive& Ar, USkinnedAsset& Owner, int32 LODIndex, bool bNeedsCPUAccess, TOptional<bool> bDerivedDataHasWireframe = {});

/** Returns what sections are serialized with, for an asset that saves them without their LOD. */
UE_API FSkelMeshRenderSectionSerializeParams GetSectionSerializeParams(const FArchive& Ar, TOptional<bool> bDerivedDataHasWireframe = {});

/** Returns what a LOD is serialized with. */
FSkeletalMeshLODSerializeParams GetLODSerializeParams(const FArchive& Ar, const USkinnedAsset& Owner, int32 LODIndex, bool bNeedsCPUAccess, TOptional<bool> bDerivedDataHasWireframe = {});

/** Returns whether the buffers of a LOD stay in CPU memory after their render resources are initialized. */
bool NeedsCPUAccess(const USkinnedAsset& Owner, int32 LODIndex);

/** Returns whether the buffers of all LODs stay in CPU memory, whatever their asset needs. This supports merging of skeletal meshes. */
bool ShouldForceKeepCPUResources();

/** Initializes the rendering resources, unless they already are. */
UE_API void InitResources(FSkeletalMeshRenderData& RenderData, bool bNeedsVertexColors, const USkinnedAsset& Owner);

/** Releases the rendering resources, if they are initialized. */
UE_API void ReleaseResources(FSkeletalMeshRenderData& RenderData);

#if WITH_EDITOR
/** Populates the LOD's inline morph target metadata from the owner's imported model, in the order of the owner's morph target names. */
UE_API void SyncMorphTargetMetadata(FSkeletalMeshLODRenderData& LODRenderData, const USkinnedAsset& Owner, int32 LODIndex);
#endif

} // namespace UE::SkeletalMeshRenderData

#undef UE_API
