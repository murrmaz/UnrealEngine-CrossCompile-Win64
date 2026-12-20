// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "EngineLogs.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshConsoleVariables.h"
#include "Misc/ScopedSlowTask.h"
#include "UObject/UObjectAnnotation.h"

#if WITH_EDITORONLY_DATA
#include "StaticMeshBuildGlobals.h"
#endif

namespace UE::DerivedData { struct FCacheKey; }

class FArchive;
class ITargetPlatform;

#if WITH_EDITORONLY_DATA
namespace UE::StaticMesh::Private
{

/** The static meshes loaded from a package that predates the removal of zero triangle sections, defined in StaticMesh.cpp. */
extern FUObjectAnnotationSparseBool GStaticMeshesThatNeedMaterialFixup;

} // namespace UE::StaticMesh::Private
#endif

#if WITH_EDITOR

/** Returns the version string that every static mesh derived data key starts with. */
const FString& GetStaticMeshDerivedDataVersion();

namespace StaticMeshDerivedDataTimings
{
	/** Cycles spent fetching static mesh render data from the derived data cache. */
	extern int64 GetCycles;

	/** Cycles spent building static mesh render data that was not in the derived data cache. */
	extern int64 BuildCycles;
}

namespace UE::StaticMesh::Private
{

/** Returns whether the cooked data of this mesh for this platform omits the Nanite fallback mesh. */
bool ShouldStripNaniteFallbackMesh(const ITargetPlatform* TargetPlatform, const UStaticMesh* StaticMesh);

/** Returns the class data strip flags for one LOD of the mesh, decided by the cook settings. */
uint8 GenerateLODClassStripFlags(FArchive& Ar, UStaticMesh* OwnerStaticMesh, int32 Index);

/** Returns the derived data cache key of the static mesh render data for a key suffix from BuildStaticMeshDerivedDataKeySuffix. */
FString BuildStaticMeshDerivedDataKey(const FString& KeySuffix);

/** Returns the key suffix that identifies every input of the render data build; OutNaniteMeshKey, if given, receives the chained Nanite mesh record key, or an empty key when the mesh has no Nanite build. */
FString BuildStaticMeshDerivedDataKeySuffix(const ITargetPlatform* TargetPlatform, UStaticMesh* Mesh, const FStaticMeshLODGroup& LODGroup, UE::DerivedData::FCacheKey* OutNaniteMeshKey = nullptr);

/** Returns the derived data cache key of one LOD's render buffers for a key suffix from BuildStaticMeshDerivedDataKeySuffix. */
FString BuildStaticMeshLODDerivedDataKey(const FString& KeySuffix, int32 LODIdx);

/**
 * Caches the render data of a static mesh for the target platform through the derived data cache, building it when
 * the cache has no usable entry. This does not start the distance field or mesh card builds; that is left to
 * UE::StaticMesh::CacheRenderData, which calls this first.
 *
 * @param RenderData The render data to fill, expected to be empty.
 * @param BuildData The build data of the render data: receives its key, attempt count and estimated size.
 * @param TargetPlatform The platform to build the render data for.
 * @param Owner The static mesh the render data belongs to.
 * @param LODSettings The LOD settings of the platform, used to resolve the owner's LOD group.
 * @return true when the render data was cached and the caller should go on with the work that needs it; false when the
 *         owner is cooked, the build failed or was cancelled, or the engine is exiting or the owner is a Nanite landscape.
 */
bool CacheRenderDataBuild(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData, const ITargetPlatform* TargetPlatform, UStaticMesh* Owner, const FStaticMeshLODSettings& LODSettings);

/** Shows a slow task dialog with the message and logs it, for the duration of a static mesh build or save. */
class FStaticMeshStatusMessageContext : public FScopedSlowTask
{
public:
	explicit FStaticMeshStatusMessageContext(const FText& InMessage)
		: FScopedSlowTask(0, InMessage)
	{
		UE_LOGF(LogStaticMesh,Display,"%ls",*InMessage.ToString());
		MakeDialog();
	}
};

} // namespace UE::StaticMesh::Private

#endif // WITH_EDITOR
