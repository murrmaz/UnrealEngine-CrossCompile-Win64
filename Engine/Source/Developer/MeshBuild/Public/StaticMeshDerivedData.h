// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshDerivedDataEvents.h"
#include "StaticMeshRenderDataBuildData.h"
#include "Templates/Function.h"

#include "StaticMeshDerivedData.generated.h"

#define UE_API MESHBUILD_API

#if WITH_EDITOR
class FStaticMeshLODGroup;
class FStaticMeshLODSettings;
class FStaticMeshRenderData;
class ITargetPlatform;
struct FAppendToClassSchemaContext;
struct FResourceSizeEx;
namespace UE::Cook { enum class ECookEvent : uint32; class FCookEventContext; }

/**
 * The derived data of a static mesh's render data: caches the owner's render data through the derived data cache, for the
 * running platform and for cook platforms, and keeps what that produces, the build data of the owner's running render data
 * and the render data cached for cook platforms other than the running one. Both belong to the running render data they were
 * made with: UStaticMesh::SetRenderData drops them before it replaces it, through IStaticMeshDerivedDataEvents. It also makes the
 * decisions that saving render data needs, for the cache and for a cook: the section settings, the LOD screen sizes and which LODs
 * are stripped, inlined or streamed.
 *
 * UStaticMesh's cooked platform data functions, its cook events and IsReadyForFinishDestroy forward here through UE::CoreUObject::Partials. The
 * Engine work around the render data, its distance field and mesh card builds, is reached through
 * IStaticMeshBuildEditorEvents, and its vertex factories are freed through FStaticMeshRenderResources in RenderScene.
 *
 * Code outside UStaticMesh reads them as Mesh->GetPartial<FStaticMeshDerivedData>().X().
 */
UPARTIAL(UStaticMesh)
struct FStaticMeshDerivedData : public IStaticMeshDerivedDataEvents
{
	GENERATED_BODY()

	virtual ~FStaticMeshDerivedData() = default;

	/**
	 * Returns the render data of the owner for the target platform: the running render data when its key matches, otherwise one
	 * of the render data cached for cook platforms. Caches the render data for the platform, through the derived data cache, and
	 * keeps it when it isn't there yet.
	 */
	FStaticMeshRenderData& GetPlatformStaticMeshRenderData(const ITargetPlatform* Platform);
	virtual FStaticMeshRenderData* BuildPlatformRenderData(const ITargetPlatform* Platform) override { return &GetPlatformStaticMeshRenderData(Platform); }

	/** Drops the Nanite bulk data of the owner's render data for the platform, unless the cook commandlet runs and the platforms may share it. */
	void ClearCachedCookedPlatformData(const ITargetPlatform* TargetPlatform);

	/** Frees the render data that was cached for platforms other than the running one, and drops the Nanite bulk data of the owner's render data. */
	void ClearAllCachedCookedPlatformData();

	/** Returns whether the owner's render data for the platform is ready to cook: no compile or distance field build is outstanding and the Nanite bulk data is loaded. Rebuilds the render data when the Nanite data can't be recovered from the derived data cache. True for an owner without render data: there is nothing to wait for, and its save fails. */
	bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform);

	/**
	 * Cancels the async build of the owner and drops the build data before the render data is freed with the mesh, since the
	 * Nanite build data may be loading streaming pages into it. Returns false while an async build can't be canceled yet.
	 */
	bool IsReadyForFinishDestroy();

	/** Caches the owner's render data for the running platform, replacing and releasing the previous render data. */
	UE_API void CacheDerivedData();

	/** Caches the owner's current running render data for the platform, through the derived data cache, and keeps its build data. The render data is expected to be new and empty. */
	UE_API void CacheRunningRenderData(const ITargetPlatform* TargetPlatform, const FStaticMeshLODSettings& LODSettings);

	/** Caches the owner's render data for every active target platform other than the running one, then frees it again to save memory. */
	UE_API void PrepareDerivedDataForActiveTargetPlatforms();

	/**
	 * Returns the build data of a render data the owner holds: its running render data or one cached for a cook platform.
	 * Null for any other render data.
	 */
	UE_API virtual const FStaticMeshRenderDataBuildData* FindBuildData(const FStaticMeshRenderData& RenderData) const override;

	/** Returns the derived data key of the owner's running render data; empty when it wasn't cached through the derived data cache. */
	UE_API const FString& GetRenderDataDerivedDataKey() const;

	/** Returns the estimated compressed size of the owner's running render data, including the Nanite data; 0 when it isn't known. */
	UE_API uint64 GetEstimatedCompressedSize() const;

	/** Returns the estimated compressed size of the Nanite data of the owner's running render data, streaming and non-streaming included; 0 when it isn't known. */
	UE_API uint64 GetEstimatedNaniteCompressedSize() const;

	/** Calls Visitor on each render data cached for a cook platform other than the running one, the most recently cached first. */
	UE_API void ForEachCachedPlatformRenderData(TFunctionRef<void(FStaticMeshRenderData&)> Visitor);

	/** The key and raw hash the Nanite streaming pages of a render data the owner holds were cached under; false for any other render data. */
	UE_API virtual bool GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const override;

	/** Adds the size of the render data cached for cook platforms other than the running one. */
	UE_API virtual void GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const override;

	/**
	 * Drops the build data of the running render data and the render data cached for cook platforms. UStaticMesh::SetRenderData
	 * calls this before it replaces the running render data, and IsReadyForFinishDestroy before the render data is freed with
	 * the mesh, since the Nanite build data may be loading streaming pages into the running render data.
	 */
	UE_API virtual void ResetRunningRenderDataBuildData() override;

	/** Resolves the per-section settings and the LOD screen sizes of a render data of the owner from the owner's settings and source models. */
	virtual void ResolveSectionInfo(FStaticMeshRenderData& RenderData) override;

	/**
	 * Fills the cook decisions for serializing one LOD of the owner's render data: the class strip flags, whether the LOD is cooked out,
	 * inlined or below the platform's min LOD, the ray tracing strip and the optional LOD count. Leaves the other fields as they are.
	 */
	virtual void GetLODSerializeParams(FArchive& Ar, int32 LODIndex, FStaticMeshLODSerializeParams& InOutParams) override;

	/** Gives the min LOD the owner's cooked data for a desktop platform keeps for mobile. Returns false when the cooked data keeps none. */
	virtual bool GetCookedMobileMinLODIdx(const ITargetPlatform* TargetPlatform, int32& OutMinMobileLODIdx) const override;

	/**
	 * Makes a loaded mesh ready to cook without a build partial. Updates the owner's LOD group settings when the project does that at
	 * load, fixes its material slot names, prepares its source data and gives it an empty running render data: only the render data
	 * of the cook platforms is built. Logs an error when the mesh needs a change that only a build partial's post-load makes: cooked
	 * without it, the mesh could differ from the one an editor cooks.
	 */
	virtual void PrepareLoadedMeshForCook() override;

	/** Brings the settings of a loaded owner up to date before anything builds: its LOD group settings, when the project updates them at load, and its material slot names. */
	UE_API void PrepareSettingsForBuild();

	/** Returns whether the owner was saved before its extended bounds were stored with it, so they have to be computed from its render data. */
	UE_API bool NeedsExtendedBounds() const;

	/** Adds the render data version, which invalidates cooked static meshes when it changes, unless the build partial of the class adds it. */
	static void AppendToClassSchema(FAppendToClassSchemaContext& Context);

	/** Records whether the cook platform uses ray tracing, so incremental cooks recook the owner when that changes. */
	void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext);

private:
	/**
	 * Brings the owner's source data into the form the derived data key and the build read: converts legacy source data and caches
	 * the triangle and vertex counts of its LODs and its Nanite assembly references.
	 */
	void PrepareSourceForBuild();

	/** Logs an error when a section of the built render data has no valid material slot in the owner's section info. A build partial fills in the section info after the first build; without one, the section would cook with a wrong material. */
	void CheckSectionInfoForCook(const FStaticMeshRenderData& RenderData) const;

	/** The build data of a render data the owner holds, for the caching to update; null for any other render data. */
	FStaticMeshRenderDataBuildData* FindMutableBuildData(const FStaticMeshRenderData& RenderData);

	/** The build data of the owner's running render data. */
	FStaticMeshRenderDataBuildData RunningBuildData;

	/** The render data cached for cook platforms other than the running one, the most recently cached first. */
	TArray<FStaticMeshPlatformRenderData> CachedPlatformRenderData;
};

namespace UE::StaticMesh
{
	/**
	 * Caches the render data of a static mesh for the target platform through the derived data cache, building it
	 * when the cache has no usable entry, then starts the owner's distance field and mesh card builds for it.
	 * RenderData is filled in place and is expected to be empty. Nothing is started when the caching is cancelled
	 * or fails, or when the owner is a Nanite landscape. To cache the owner's running render data and keep its build
	 * data on the owner, use FStaticMeshDerivedData::CacheRunningRenderData instead. Without Engine's build partial of the mesh
	 * the render data gets no distance fields and no mesh cards. Exported for tests.
	 *
	 * @param RenderData The render data to fill; it is either the owner's own render data or the render data of a cook platform.
	 * @param BuildData The build data of RenderData: receives the key it was cached under, the attempt count and the estimated size.
	 * @param TargetPlatform The platform to build the render data for.
	 * @param Owner The static mesh the render data belongs to.
	 * @param LODSettings The LOD settings of the platform, used to resolve the owner's LOD group.
	 */
	UE_API void CacheRenderData(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData, const ITargetPlatform* TargetPlatform, UStaticMesh* Owner, const FStaticMeshLODSettings& LODSettings);

	/**
	 * Sets a per-process salt that is appended to every static mesh derived data key, so otherwise identical builds get
	 * different keys. Determinism investigation tools use it so each iteration reruns the builder instead of returning
	 * cached data. Pass an empty salt to clear it. Diagnostic use only: the salted entries are never read again, so pair
	 * it with -DDC=Cold to keep the local cache clean.
	 */
	UE_API void SetDiagnosticDDCKeySalt(FStringView Salt);

	/** Returns the salt set by SetDiagnosticDDCKeySalt, or an empty string when none is set. */
	UE_API FString GetDiagnosticDDCKeySalt();
}

namespace UE::Private::StaticMesh
{
	/** Returns the derived data cache key of the static mesh render data that the mesh builds for the target platform and LOD group. */
	UE_API FString BuildStaticMeshDerivedDataKey(const ITargetPlatform* TargetPlatform, UStaticMesh* Mesh, const FStaticMeshLODGroup& LODGroup);
}
#endif // WITH_EDITOR

#undef UE_API
