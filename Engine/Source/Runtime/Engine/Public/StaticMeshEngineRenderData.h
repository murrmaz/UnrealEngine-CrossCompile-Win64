// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RHIDefinitions.h"
#include "StaticMeshRenderData.h"

#define UE_API ENGINE_API

class UStaticMesh;
#if WITH_EDITOR
class FArchive;
class ITargetPlatform;
struct FStaticMeshLODSerializeParams;
struct FStaticMeshRenderDataBuildData;
#endif

namespace UE::StaticMesh
{
	/**
	 * Engine's half of FStaticMeshRenderData and its ray tracing proxy, which live in RenderAssets: the editor's build and cook
	 * decisions that need Engine's mesh build settings or the static mesh's source models. A friend of those types.
	 * FStaticMeshRenderData's own members serialize, init and release it, and reach this through the mesh's build partial
	 * (IStaticMeshBuildEditorEvents). The vertex factories are RenderScene's (FStaticMeshRenderResources).
	 */
	struct FRenderDataEngine
	{
#if WITH_EDITOR
		/** Resolve all per-section settings. */
		static UE_API void ResolveSectionInfo(FStaticMeshRenderData& RenderData, UStaticMesh* Owner);

		/** Update LOD-SECTION uv densities. */
		static void ComputeUVDensities(FStaticMeshRenderData& RenderData, UStaticMesh* Mesh);

		/**
		 * Fills the cook decisions for serializing one LOD of the mesh's render data: the class strip flags, whether the LOD is cooked out,
		 * inlined or below the platform's min LOD, the ray tracing strip and the optional LOD count. Leaves the other fields as they are.
		 */
		static void GetLODSerializeParams(FArchive& Ar, UStaticMesh* Owner, int32 LODIndex, FStaticMeshLODSerializeParams& InOutParams);

		/** Gives the min LOD the mesh's cooked data for a desktop platform keeps for mobile. Returns false when the cooked data keeps none. */
		static bool GetCookedMobileMinLODIdx(const UStaticMesh* Owner, const ITargetPlatform* TargetPlatform, int32& OutMinMobileLODIdx);

		/**
		 * Replaces the render data's Nanite data and the Nanite build data in BuildData, the build data of this render data, with empty
		 * ones, the state a fresh build starts from, so nothing of a discarded cache record survives. References into the old ones go stale.
		 */
		static UE_API void ResetNaniteData(FStaticMeshRenderData& RenderData, FStaticMeshRenderDataBuildData& BuildData);

		/**
		 * Fallback meshes are always available in the editor, so this emulates the value for the platform: true when the
		 * platform builds fallback meshes or the build data of this render data says the mesh forces one. For a render data
		 * that wasn't cached through the derived data cache (null BuildData or no derived data key), the render data's own
		 * flag decides instead.
		 */
		static UE_API bool HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform, const FStaticMeshRenderDataBuildData* BuildData);
#endif
	};
}

#undef UE_API
