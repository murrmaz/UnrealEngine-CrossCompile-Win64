// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#if WITH_EDITOR

#include "DerivedDataCacheKey.h"

#define UE_API MESHBUILD_API

class ITargetPlatform;
class UStaticMesh;

namespace UE::StaticMesh
{

/**
 * Computes the cache key for a static mesh's Nanite build record (bucket "NaniteMesh"; the bucket
 * and the record's value ids are in MeshBuild's StaticMeshNaniteCacheIds.h).
 * Returns false when the mesh does not use the Nanite build for this platform — Nanite disabled,
 * or a non-Nanite target whose fallback and ray tracing proxy are unreduced — in which case no
 * record exists and the monolithic key carries no Nanite contribution.
 *
 * The key covers everything that shapes the Nanite build output: the builder version, the input
 * mesh description identities (LOD0 and hi-res), the Nanite settings, the LOD0 build settings
 * and section material indices baked into the build, and, for assemblies, the same inputs of
 * every referenced part (parts are rebuilt from part source data). Requires Nanite assembly
 * references to be cached (UStaticMesh::HasCachedNaniteAssemblyReferences) and must only be
 * called once key inputs are frozen, i.e. after the pre-build normalization block in
 * FStaticMeshDerivedData::CacheDerivedData. Exported for tests.
 */
UE_API bool TryMakeNaniteMeshCacheKey(const ITargetPlatform* TargetPlatform, const UStaticMesh* Mesh, DerivedData::FCacheKey& OutKey);

} // namespace UE::StaticMesh

#undef UE_API

#endif // WITH_EDITOR
