// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshBuildEditorEvents.h"
#include "StaticMeshResources.h"
#include "Templates/Function.h"

#include "StaticMeshBuildEvents.generated.h"

#define UE_API ENGINE_API

class FStaticMeshBuildContext;
class FStaticMeshLODGroup;
class FStaticMeshLODSettings;
class FStaticMeshPostLoadContext;
class IStaticMeshComponent;
class ITargetPlatform;
struct FStaticMeshRenderDataBuildData;

#if WITH_EDITOR
/**
 * The editor build of a static mesh: the steps that UStaticMesh::BatchBuild and the static mesh compiling manager run, with
 * the Engine work that comes around the render data: the collision and navigation data, the render resources, the lighting
 * guid and the components that use the mesh. UStaticMesh keeps its build functions and forwards each one here.
 *
 * UStaticMesh's editor functions forward here through UE::CoreUObject::Partials: PreEditChange, PostEditChangeProperty,
 * IsReadyForFinishDestroy, the cooked platform data functions and AppendToClassSchema. PostInitProperties is called after the
 * owner's. The mesh reaches the build in the middle of its own work through IStaticMeshBuildEditorEvents.
 *
 * It caches the owner's render data through the derived data cache and keeps what that produces, the build data of the running
 * render data and the render data cached for cook platforms, in FStaticMeshDerivedData.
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
	virtual void GetLODSerializeParams(FArchive& Ar, int32 LODIndex, FStaticMeshLODSerializeParams& InOutParams) override;
	virtual bool GetCookedMobileMinLODIdx(const ITargetPlatform* TargetPlatform, int32& OutMinMobileLODIdx) const override;
	virtual void BlockUntilCardRepresentationBuilt() override;
	virtual void BlockUntilDistanceFieldBuilt() override;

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

private:
	void CheckForMissingShaderModels();
	TWeakPtr<class SNotificationItem> ShaderModelNotificationPtr;
};

namespace UE::StaticMesh
{
	/**
	 * Caches the render data of a static mesh for the target platform through the derived data cache, building it
	 * when the cache has no usable entry, then starts the owner's distance field and mesh card builds for it.
	 * RenderData is filled in place and is expected to be empty. Nothing is started when the caching is cancelled
	 * or fails, or when the owner is a Nanite landscape. To cache the owner's running render data and keep its build
	 * data on the owner, use FStaticMeshBuildEvents::CacheRunningRenderData instead.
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
