// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "StaticMeshRenderData.h"
#include "Templates/UniquePtr.h"

#define UE_API MESHBUILD_API

#if WITH_EDITOR
class FStaticMeshNaniteBuildData;
class ITargetPlatform;

/**
 * What caching a static mesh render data through the derived data cache produces next to the render data, for the editor
 * and the cook: the key it was cached under, the platforms that use it, the attempt count, the estimated size and the
 * build output of the Nanite data.
 *
 * Its Nanite build data may be loading streaming pages into the resources of the render data it belongs to, and its
 * destructor waits for that load: destroy or replace the build data before the render data it was made with.
 */
struct FStaticMeshRenderDataBuildData
{
	UE_API FStaticMeshRenderDataBuildData();
	UE_API ~FStaticMeshRenderDataBuildData();
	UE_API FStaticMeshRenderDataBuildData(FStaticMeshRenderDataBuildData&&);
	UE_API FStaticMeshRenderDataBuildData& operator=(FStaticMeshRenderDataBuildData&&);

	/**
	 * Build output of the Nanite data: the cache state of its streaming pages, the size estimates, the byte breakdown and
	 * the fallback setting the editor emulates. Never null, except in a moved-from object. Include
	 * StaticMeshNaniteBuildData.h for the full type.
	 */
	TUniquePtr<FStaticMeshNaniteBuildData> NaniteBuildData;

	/** The derived data key the render data was cached under. */
	FString DerivedDataKey;

	/** The platforms that use the render data. There may be more than one when platforms share the same key. */
	TSet<const ITargetPlatform*> SupportedPlatforms;

	/** The number of times the render data was cached. Used to log errors when it is cached repeatedly. */
	int32 NumCacheAttempts = 0;

	/** Estimate of the total compressed size of the render data, including the Nanite data. */
	uint64 EstimatedCompressedSize = 0;

	/** Copies the data that has to persist when the render data is cached again for the same platform: the key, the platforms and the attempt count. */
	UE_API void CopyCacheRetryData(const FStaticMeshRenderDataBuildData& Other);

	/**
	 * Returns whether the editor reports a fallback mesh for a platform that doesn't build fallback meshes: the mesh's fallback
	 * setting when the render data was cached through the derived data cache, otherwise bDerivedDataHasFallbackMesh, the
	 * render data's own flag (a render data cooked for the editor has no setting to emulate from).
	 */
	UE_API bool EmulatesNaniteFallbackMesh(bool bDerivedDataHasFallbackMesh) const;
};

/** A render data cached for a cook platform other than the running one, with its build data. */
struct FStaticMeshPlatformRenderData
{
	TUniquePtr<FStaticMeshRenderData> RenderData;
	/** Declared after RenderData so that it is destroyed first. */
	FStaticMeshRenderDataBuildData BuildData;
};
#endif // WITH_EDITOR

#undef UE_API
