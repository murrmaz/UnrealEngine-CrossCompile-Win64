// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshEngineRenderData.h"

#if WITH_EDITOR
#include "DataDrivenShaderPlatformInfo.h"
#include "StaticMeshNaniteBuildData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshRenderDataBuildData.h"
#endif

#if WITH_EDITOR
bool UE::StaticMesh::FRenderDataEngine::HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform, const FStaticMeshRenderDataBuildData* BuildData)
{
	checkf(RenderData.NaniteData->HasValidNaniteData(), TEXT("Should only call HasNaniteFallbackMesh(...) if HasValidNaniteData() returns true."));

	// fallback meshes are always available in editor
	// so here we emulate the value for the requested platform
	if (AreNaniteFallbackMeshesEnabledForPlatform(ShaderPlatform))
	{
		return true;
	}

	// A render data that isn't the mesh's has no fallback setting to emulate from, so its own derived data decides.
	return BuildData ? BuildData->EmulatesNaniteFallbackMesh(RenderData.NaniteData->HasNaniteFallbackMesh()) : RenderData.NaniteData->HasNaniteFallbackMesh();
}
#endif // WITH_EDITOR
