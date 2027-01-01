// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RHIDefinitions.h"
#include "StaticMeshRenderData.h"

#define UE_API ENGINE_API

#if WITH_EDITOR
struct FStaticMeshRenderDataBuildData;
#endif

namespace UE::StaticMesh
{
	/** Engine's half of FStaticMeshRenderData: whether the editor shows a Nanite fallback mesh as the platform would have it. */
	struct FRenderDataEngine
	{
#if WITH_EDITOR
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
