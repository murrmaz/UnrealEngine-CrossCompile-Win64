// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Engine/StaticMeshBuildEditorEvents.h"

#if WITH_EDITOR
#include "Engine/StaticMesh.h"
#include "RenderAssetsLogs.h"
#include "RenderUtils.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshRenderData.h"
#include "Templates/Casts.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(StaticMeshBuildEditorEvents)

#if WITH_EDITOR
IStaticMeshBuildEditorEvents& IStaticMeshBuildEditorEvents::Get(UStaticMesh* Mesh)
{
	if (IStaticMeshBuildEditorEvents* Events = Cast<IStaticMeshBuildEditorEvents>(Mesh))
	{
		return *Events;
	}
	// The interface defaults are how a mesh behaves without an Engine build partial, as in a game target without Engine.
	// They are valid states rather than errors, and the build paths already warn, so they don't assert.
	static struct FNoBuildEvents final : IStaticMeshBuildEditorEvents {} Defaults;
	return Defaults;
}

const IStaticMeshBuildEditorEvents& IStaticMeshBuildEditorEvents::Get(const UStaticMesh* Mesh)
{
	return Get(const_cast<UStaticMesh*>(Mesh));
}

bool IStaticMeshBuildEditorEvents::HasNaniteFallbackMesh(const FStaticMeshRenderData& RenderData, EShaderPlatform ShaderPlatform) const
{
	check(RenderData.NaniteData->HasValidNaniteData());
	return AreNaniteFallbackMeshesEnabledForPlatform(ShaderPlatform) || RenderData.NaniteData->HasNaniteFallbackMesh();
}

void IStaticMeshBuildEditorEvents::BatchBuild(const TArray<UStaticMesh*>& InStaticMeshes, const UStaticMesh::FBuildParameters& BuildParameters, TFunction<bool(UStaticMesh*)> InProgressCallback)
{
	if (!InStaticMeshes.IsEmpty())
	{
		UE_LOGF(LogStaticMesh, Warning, "This target has no static mesh build: %d static meshes were not built.", InStaticMeshes.Num());
	}
}
#endif
