// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "StaticMeshResources.h"
#include "Templates/Function.h"
#include "Templates/UniquePtr.h"

#include "StaticMeshBuildEvents.generated.h"

#define UE_API ENGINE_API

class FStaticMeshBuildContext;
class FStaticMeshNaniteBuildData;
class FStaticMeshPostLoadContext;
class IStaticMeshComponent;
class ITargetPlatform;
struct FResourceSizeEx;

#if WITH_EDITOR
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
	FStaticMeshRenderDataBuildData(FStaticMeshRenderDataBuildData&&);
	FStaticMeshRenderDataBuildData& operator=(FStaticMeshRenderDataBuildData&&);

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

	/** Copies the data that has to persist when the render data is cached again for the same platform: the key, the platforms and the attempt count. Exported for EditorTests. */
	UE_API void CopyCacheRetryData(const FStaticMeshRenderDataBuildData& Other);

	/**
	 * Returns whether the editor reports a fallback mesh for a platform that doesn't build fallback meshes: the mesh's fallback
	 * setting when the render data was cached through the derived data cache, otherwise bDerivedDataHasFallbackMesh, the
	 * render data's own flag (a render data cooked for the editor has no setting to emulate from).
	 */
	bool EmulatesNaniteFallbackMesh(bool bDerivedDataHasFallbackMesh) const;
};

/** A render data cached for a cook platform other than the running one, with its build data. */
struct FStaticMeshPlatformRenderData
{
	TUniquePtr<FStaticMeshRenderData> RenderData;
	/** Declared after RenderData so that it is destroyed first. */
	FStaticMeshRenderDataBuildData BuildData;
};

/**
 * The editor build of a static mesh: the steps that UStaticMesh::BatchBuild and the static mesh compiling manager run, with
 * the Engine work that comes around the render data: the collision and navigation data, the render resources, the lighting
 * guid and the components that use the mesh. UStaticMesh keeps its build functions and forwards each one here.
 *
 * UStaticMesh's editor functions forward here through UE::CoreUObject::Partials: PreEditChange, PostEditChangeProperty,
 * IsReadyForFinishDestroy, the cooked platform data functions and AppendToClassSchema. PostInitProperties is called after the
 * owner's. The mesh reaches the build in the middle of its own work through IStaticMeshBuildEditorEvents.
 *
 * It also holds the build data of the owner's running render data and the render data cached for cook platforms. Both belong
 * to the running render data they were made with: UStaticMesh::SetRenderData drops them before it replaces it.
 */
UPARTIAL(UStaticMesh)
struct FStaticMeshBuildEvents : public IStaticMeshBuildEditorEvents
{
	GENERATED_BODY()

	virtual ~FStaticMeshBuildEvents() = default;

	/** On the class default object, loads the modules and initializes the statics of the derived data key on the game thread, before other threads use them. */
	void PostInitProperties();

	/**
	 * Before an edit: stalls for the async build of the owner and of the meshes reading from it, cancels its distance field and
	 * mesh card builds, releases its render resources and destroys the render state of the components that use it. The owner
	 * calls this before Super's Modify records the mesh.
	 */
	void PreEditChange(FProperty* PropertyAboutToChange);

	/** After an edit: applies the changed setting to the owner and its collision, rebuilds the owner and tells its components when the navigation collision changed. */
	void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent);

	/**
	 * Cancels the async build of the owner and drops the build data before the render data is freed with the mesh, since the
	 * Nanite build data may be loading streaming pages into it. Returns false while an async build can't be canceled yet.
	 */
	bool IsReadyForFinishDestroy();

	/** Adds the render data version, the Nanite builder version and the mesh card and distance field constants, which invalidate cooked static meshes when they change. */
	static void AppendToClassSchema(FAppendToClassSchemaContext& Context);

	/**
	 * Builds the render data of the meshes that can be built, asynchronously where the compiling manager allows it.
	 * UStaticMesh::BatchBuild calls this on the class default object, since it builds a set of meshes rather than one.
	 */
	virtual void BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, const UStaticMesh::FBuildParameters& BuildParameters, TFunction<bool(UStaticMesh*)> InProgressCallback) override;

	/** First step of building the owner, on the game thread: prepares the collision and releases the render resources. Context is null for a build that isn't async. */
	virtual void BeginBuild(FStaticMeshBuildContext* Context) override;

	/** Builds the owner's render data, collision and navigation data. Returns whether the render data changed. */
	virtual bool ExecuteBuild(const UStaticMesh::FBuildParameters& BuildParameters) override;

	/** Last step of building the owner, on the game thread: creates the render resources and updates the components that use it. */
	virtual void FinishBuild(const TArray<IStaticMeshComponent*>& InAffectedComponents, bool bHasRenderDataChanged, bool bShouldComputeExtendedBounds) override;

	/** The key and raw hash the Nanite streaming pages of a render data the owner holds were cached under; false for any other render data. */
	virtual bool GetNaniteStreamingDDCKey(const FStaticMeshRenderData& RenderData, UE::DerivedData::FCacheKeyProxy& OutKey, FIoHash& OutRawHash) const override;

	/**
	 * Records whether the cook platform uses ray tracing and keeps mesh cards, which decide what the owner's cooked data
	 * keeps, so incremental cooks recook it when they change.
	 */
	virtual void RecordPlatformCookDependencies(UE::Cook::FCookEventContext& CookContext) override;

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

	/** Returns whether the owner's render data for the platform is ready to cook: no compile or distance field build is outstanding and the Nanite bulk data is loaded. Rebuilds the render data when the Nanite data can't be recovered from the derived data cache. */
	bool IsCachedCookedPlatformDataLoaded(const ITargetPlatform* TargetPlatform);

	/** Caches the owner's render data for the running platform, replacing and releasing the previous render data. */
	UE_API void CacheDerivedData();

	/** Caches the owner's current running render data for the platform, through the derived data cache, and keeps its build data. The render data is expected to be new and empty. */
	UE_API void CacheRunningRenderData(const ITargetPlatform* TargetPlatform, const FStaticMeshLODSettings& LODSettings);

	/** Caches the owner's render data for every active target platform other than the running one, then frees it again to save memory. */
	UE_API void PrepareDerivedDataForActiveTargetPlatforms();

	/**
	 * Sets the owner's LightingGuid to a hash of the inputs of its static lighting: the key of its running render data, its light
	 * map settings and the shadow casting of its sections. Returns false and keeps the guid when the owner has no render data
	 * cached through the derived data cache. Exported for EditorTests.
	 */
	UE_API bool ComputeDeterministicLightingGuid();

	/** Rebuilds the owner when it has no render data for its current key; called when a mesh it references as a Nanite assembly part was built. */
	virtual void OnNaniteAssemblyReferenceBuilt() override;
	virtual void ResolveSectionInfo(FStaticMeshRenderData& RenderData) override;
	virtual bool HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform) const override;

	/**
	 * First step of the owner's post load, on the game thread: locks the async properties, applies the legacy build setting fixes, caches
	 * what the async post load needs in the context and creates the body setup and navigation collision the async post load uses.
	 */
	virtual void BeginPostLoad(FStaticMeshPostLoadContext& Context) override;

	/** First step of the owner's BuildFromMeshDescriptions: cancels the distance field and mesh card builds, which read the render data it replaces. */
	virtual void BeginBuildFromMeshDescriptions() override;

	/** Async step of the owner's post load: caches the render data, compacts the materials and fixes the min LOD values. Returns false when the work was canceled, in which case the rest of the post load must be skipped. */
	virtual bool ExecutePostLoad(FStaticMeshPostLoadContext& Context) override;

	/** Last editor-only part of the async post load: fixes the bounds and the LOD conversions, rebuilds the section info map, caches the other platforms' render data and releases the async properties. */
	virtual void FinishExecutePostLoad(FStaticMeshPostLoadContext& Context) override;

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

	/** Calls Visitor on each render data cached for a cook platform other than the running one, the most recently cached first. Exported for EditorTests. */
	UE_API void ForEachCachedPlatformRenderData(TFunctionRef<void(FStaticMeshRenderData&)> Visitor);

	/** Adds the size of the render data cached for cook platforms other than the running one. */
	virtual void GetCachedPlatformRenderDataResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const override;

	/**
	 * Drops the build data of the running render data and the render data cached for cook platforms. UStaticMesh::SetRenderData
	 * calls this before it replaces the running render data, and UStaticMesh::IsReadyForFinishDestroy once the async build is
	 * canceled and before the render data is freed, since the Nanite build data may be loading streaming pages into the
	 * running render data.
	 */
	virtual void ResetRunningRenderDataBuildData() override;

private:
	void CheckForMissingShaderModels();
	TWeakPtr<class SNotificationItem> ShaderModelNotificationPtr;

	/** Returns the build data of a render data the owner holds; null for any other render data. */
	FStaticMeshRenderDataBuildData* FindBuildDataForWrite(const FStaticMeshRenderData& RenderData);

	/** The build data of the owner's running render data. */
	FStaticMeshRenderDataBuildData RunningBuildData;

	/** The render data cached for cook platforms other than the running one, the most recently cached first. */
	TArray<FStaticMeshPlatformRenderData> CachedPlatformRenderData;
};
#endif // WITH_EDITOR

#undef UE_API
