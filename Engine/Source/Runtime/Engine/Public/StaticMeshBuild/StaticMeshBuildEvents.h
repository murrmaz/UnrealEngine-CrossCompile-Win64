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
class FStaticMeshPostLoadContext;
class IStaticMeshComponent;
class ITargetPlatform;

#if WITH_EDITOR
/**
 * The editor build of a static mesh: the steps that UStaticMesh::BatchBuild and the static mesh compiling manager run, with
 * the Engine work that comes around the render data: the collision and navigation data, the render resources, the lighting
 * guid and the components that use the mesh. UStaticMesh keeps its build functions and forwards each one here.
 *
 * UStaticMesh's editor functions forward here through UE::CoreUObject::Partials: PreEditChange, PostEditChangeProperty,
 * IsReadyForFinishDestroy and AppendToClassSchema. PostInitProperties is called after the owner's. The mesh reaches the build
 * in the middle of its own work through IStaticMeshBuildEditorEvents.
 *
 * FStaticMeshDerivedData caches the owner's render data through the derived data cache; this starts the distance field and mesh
 * card builds of render data it cached, through IStaticMeshBuildEditorEvents.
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
	 * Cancels the async build of the owner, and its distance field and mesh card builds. Returns false while an async build
	 * can't be canceled yet.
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

	/** Records whether the cook platform keeps mesh cards, so incremental cooks recook the owner when that changes. */
	virtual void RecordPlatformCookDependencies(UE::Cook::FCookEventContext& CookContext) override;

	/**
	 * Sets the owner's LightingGuid to a hash of the inputs of its static lighting: the key of its running render data, its light
	 * map settings and the shadow casting of its sections. Returns false and keeps the guid when the owner has no render data
	 * cached through the derived data cache. Exported for EditorTests.
	 */
	UE_API bool ComputeDeterministicLightingGuid();

	/** Rebuilds the owner when it has no render data for its current key; called when a mesh it references as a Nanite assembly part was built. */
	virtual void OnNaniteAssemblyReferenceBuilt() override;
	virtual bool HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform) const override;
	virtual void BlockUntilCardRepresentationBuilt() override;
	virtual void BlockUntilDistanceFieldBuilt() override;

	/**
	 * Starts the owner's distance field build and mesh card build for render data that was just cached: from the owner's running
	 * render data, or copied from it into the render data of a cook platform.
	 */
	virtual void BeginDistanceFieldAndCardBuilds(FStaticMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform) override;

	/** Cancels the owner's distance field and mesh card builds, which async tasks run on the render data that is about to be replaced. */
	virtual void CancelDistanceFieldAndCardBuilds() override;
	virtual bool HasOutstandingDistanceFieldOrCardBuilds() const override;

	/**
	 * First step of the owner's post load, on the game thread: locks the async properties, applies the legacy build setting fixes, caches
	 * what the async post load needs in the context and creates the body setup and navigation collision the async post load uses.
	 */
	virtual void BeginPostLoad(FStaticMeshPostLoadContext& Context) override;

	/** Async step of the owner's post load: caches the render data, compacts the materials and fixes the min LOD values. Returns false when the work was canceled, in which case the rest of the post load must be skipped. */
	virtual bool ExecutePostLoad(FStaticMeshPostLoadContext& Context) override;

	/** Last editor-only part of the async post load: fixes the bounds and the LOD conversions, rebuilds the section info map, caches the other platforms' render data and releases the async properties. */
	virtual void FinishExecutePostLoad(FStaticMeshPostLoadContext& Context) override;

private:
	void CheckForMissingShaderModels();
	TWeakPtr<class SNotificationItem> ShaderModelNotificationPtr;
};

#endif // WITH_EDITOR

#undef UE_API
