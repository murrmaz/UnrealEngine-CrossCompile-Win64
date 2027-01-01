// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "CoreTypes.h"

#define UE_API MESHBUILD_API

class UObject;
struct FMeshDescription;
struct FMeshBuildSettings;
struct FOverlappingCorners;

namespace UE::MeshBuild
{
	// Build a render mesh description with BuildSettings. Updates RenderMeshDescription in place and
	// fills OutOverlappingCorners with the overlapping-corner data computed during the build.
	// Owner is the static mesh. The lightmap UV indices in BuildSettings are corrected to channels that exist.
	UE_API void SetupRenderMeshDescription(FMeshBuildSettings& BuildSettings, UObject* Owner, FMeshDescription& RenderMeshDescription, bool bForNanite, bool bNeedTangents, FOverlappingCorners& OutOverlappingCorners);
}

#undef UE_API
