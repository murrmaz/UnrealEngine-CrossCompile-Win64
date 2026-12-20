// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

UE_DEPRECATED_HEADER(6.0, "Only the removed legacy mesh paint tools used MeshVertexPaintingTool.h.")

#include "Engine/HitResult.h"
#include "MeshPaintingToolsetTypes.h"
#include "MeshPaintToolTypes.h"

PRAGMA_DISABLE_DEPRECATION_WARNINGS
struct UE_DEPRECATED(6.0, "Only the removed legacy mesh paint tools used this.") FPaintRayResults
{
	FMeshPaintParameters Params;
	FHitResult BestTraceResult;
};
PRAGMA_ENABLE_DEPRECATION_WARNINGS
