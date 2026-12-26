// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "UObject/Interface.h"
#include "UObject/ObjectMacros.h"

#include "StaticMeshRenderResources.generated.h"

class FStaticMeshRenderData;
struct FStaticMeshRayTracingProxy;

UINTERFACE(MinimalAPI, meta=(CannotImplementInterfaceInBlueprint))
class UStaticMeshRenderResources : public UInterface
{
	GENERATED_BODY()
};

/**
 * The render resources of a static mesh's render data that need more than RenderAssets: the vertex factories of its LODs and of its
 * ray tracing proxy, and its Nanite resources. A partial of UStaticMesh implements it, and FStaticMeshRenderData reaches it with
 * Cast<IStaticMeshRenderResources>(Mesh). Every call is about render data of that mesh: the running one or one it cached for a cook
 * platform. Without the partial, the render data has its buffers only.
 */
class IStaticMeshRenderResources
{
	GENERATED_BODY()

public:
	/**
	 * Initializes the vertex factories of the render data's LODs, making them on first use, and its Nanite resources.
	 * FStaticMeshRenderData::InitResources calls it on the game thread, after the LOD buffers and before the ray tracing proxy's LODs.
	 */
	virtual void InitLODRenderResources(FStaticMeshRenderData& RenderData) = 0;

	/**
	 * Initializes the vertex factories of the ray tracing proxy's own LODs, making them on first use; nothing when the proxy uses the
	 * rendering LODs. FStaticMeshRenderData::InitResources calls it after it initializes the proxy's LODs.
	 */
	virtual void InitRayTracingProxyRenderResources(FStaticMeshRenderData& RenderData) = 0;

	/**
	 * Releases the vertex factories of the ray tracing proxy and of the LODs, which are not freed. FStaticMeshRenderData::ReleaseResources
	 * calls it first, before it releases the buffers they read.
	 */
	virtual void ReleaseVertexFactoryResources(FStaticMeshRenderData& RenderData) = 0;

	/** Releases the Nanite resources. FStaticMeshRenderData::ReleaseResources calls it last, after the ray tracing geometry group. */
	virtual void ReleaseNaniteRenderResources(FStaticMeshRenderData& RenderData) = 0;

	/** Frees the vertex factories of the render data and of its ray tracing proxy, once the render data is released. */
	virtual void FreeVertexFactories(FStaticMeshRenderData& RenderData) = 0;

	/** Frees a released proxy's own vertex factories before replacing its LODs. */
	virtual void FreeVertexFactories(FStaticMeshRayTracingProxy& RayTracingProxy) = 0;
};
