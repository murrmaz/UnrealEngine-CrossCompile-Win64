// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "CoreTypes.h"
#include "Engine/StaticMesh.h"
#include "Templates/Function.h"
#include "UObject/Interface.h"
#include "UObject/ObjectMacros.h"

#include "StaticMeshBuildEditorEvents.generated.h"

#define UE_API RENDERASSETS_API

namespace UE::StaticMesh::Private
{
	// Bump when the rule for keeping card data changes. It's in the class schema, so incremental cooks recook every static mesh.
	inline constexpr int32 StaticMeshCardRepresentationForCookVersion = 1;
}

#if WITH_EDITOR
class FStaticMeshBuildContext;
class FStaticMeshPostLoadContext;
class FStaticMeshRenderData;
class IStaticMeshComponent;
class ITargetPlatform;
enum EShaderPlatform : uint16;
namespace UE::Cook { class FCookEventContext; }

UINTERFACE(MinimalAPI, ScriptPackage=Engine, meta=(CannotImplementInterfaceInBlueprint))
class UStaticMeshBuildEditorEvents : public UInterface
{
	GENERATED_BODY()
};

/**
 * Editor build steps interleaved with a mesh's own work, implemented by its build partial.
 * The source model and derived data partials can be present independently of the build partial. Without the latter
 * the mesh loads synchronously and keeps its running render data, and render data cached for it, for any platform, gets
 * no distance fields and no mesh cards.
 */
class IStaticMeshBuildEditorEvents
{
	GENERATED_BODY()

public:
	/** The mesh's build partial or the stateless defaults when that partial isn't linked. */
	static UE_API IStaticMeshBuildEditorEvents& Get(UStaticMesh* Mesh);
	static UE_API const IStaticMeshBuildEditorEvents& Get(const UStaticMesh* Mesh);

	virtual void BeginPostLoad(FStaticMeshPostLoadContext& Context) {}
	/** A canceled build returns false to stop the rest of the post load. */
	virtual bool ExecutePostLoad(FStaticMeshPostLoadContext& Context) { return true; }
	virtual void FinishExecutePostLoad(FStaticMeshPostLoadContext& Context) {}
	virtual void OnNaniteAssemblyReferenceBuilt() {}
	UE_API virtual bool HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform) const;

	/**
	 * Builds the meshes of a batch: UStaticMesh::BatchBuild calls it on the class default object, since it builds a set of meshes.
	 * Without the build partial, nothing is built and a warning says so.
	 */
	UE_API virtual void BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, const UStaticMesh::FBuildParameters& BuildParameters, TFunction<bool(UStaticMesh*)> InProgressCallback);
	/** First step of building the mesh, on the game thread. Context is null for a build that isn't async. */
	virtual void BeginBuild(FStaticMeshBuildContext* Context) {}
	/** Builds the mesh's render data. Returns whether the render data changed. */
	virtual bool ExecuteBuild(const UStaticMesh::FBuildParameters& BuildParameters) { return false; }
	/** Last step of building the mesh, on the game thread. */
	virtual void FinishBuild(const TArray<IStaticMeshComponent*>& InAffectedComponents, bool bHasRenderDataChanged, bool bShouldComputeExtendedBounds) {}

	/** Records the target platform's mesh card setting as a cook dependency, while the mesh cooks. The derived data partial records its ray tracing setting. */
	virtual void RecordPlatformCookDependencies(UE::Cook::FCookEventContext& CookContext) {}

	/** Waits for the mesh's card representation build, if one is running. */
	virtual void BlockUntilCardRepresentationBuilt() {}
	/** Waits for the mesh's distance field build, if one is running. */
	virtual void BlockUntilDistanceFieldBuilt() {}

	/**
	 * Starts the mesh's distance field and mesh card builds for render data that was just cached for the target platform:
	 * the mesh's own render data, or the render data of a cook platform. The defaults start nothing.
	 */
	virtual void BeginDistanceFieldAndCardBuilds(FStaticMeshRenderData& RenderData, const ITargetPlatform* TargetPlatform) {}
	/** Cancels the mesh's distance field and mesh card builds, which read the render data, before that render data is replaced. */
	virtual void CancelDistanceFieldAndCardBuilds() {}
	/** Whether a distance field or mesh card build of the mesh is still outstanding. */
	virtual bool HasOutstandingDistanceFieldOrCardBuilds() const { return false; }
};
#endif

#undef UE_API
