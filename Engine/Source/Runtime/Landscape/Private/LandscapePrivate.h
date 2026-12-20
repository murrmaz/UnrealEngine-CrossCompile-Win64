// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Stats/Stats.h"


LANDSCAPE_API DECLARE_LOG_CATEGORY_EXTERN(LogLandscape, Log, All);
LANDSCAPE_API DECLARE_LOG_CATEGORY_EXTERN(LogLandscapeBP, Display, All);
LANDSCAPE_API DECLARE_LOG_CATEGORY_EXTERN(LogGrass, Log, All);

#define GRASS_DEBUG_LOG(...) UE_LOGF(LogGrass, Verbose, __VA_ARGS__)

#if WITH_EDITOR
namespace UE::Landscape::Private
{
	/**
	 * Whether the object comes from a cooked package: one cooked for the editor, or an automatic optional package of a cook, which is
	 * cooked without being cooked for the editor. Also true for a landscape proxy loaded from a cooked package, and for the objects it
	 * outers, after the proxy is moved into another package (e.g. by a cook package splitter).
	 * Cooked landscape data has no source to rebuild collision or textures from, and can't be edited.
	 */
	bool IsCookedForEditor(const UObject& InObject);
}
#endif // WITH_EDITOR

/**
 * Landscape stats
 */
DECLARE_CYCLE_STAT_EXTERN(TEXT("Dynamic Draw Time"), STAT_LandscapeDynamicDrawTime, STATGROUP_Landscape, );
DECLARE_CYCLE_STAT_EXTERN(TEXT("Render SetMesh Draw Time VS"), STAT_LandscapeVFDrawTimeVS, STATGROUP_Landscape, );
DECLARE_CYCLE_STAT_EXTERN(TEXT("Render SetMesh Draw Time PS"), STAT_LandscapeVFDrawTimePS, STATGROUP_Landscape, );

DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Regenerate Layers DrawCalls"), STAT_LandscapeLayersRegenerateDrawCalls, STATGROUP_Landscape, );
DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Processed Triangles"), STAT_LandscapeTriangles, STATGROUP_Landscape, );
DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("Render Passes"), STAT_LandscapeComponentRenderPasses, STATGROUP_Landscape, );
DECLARE_DWORD_COUNTER_STAT_EXTERN(TEXT("DrawCalls"), STAT_LandscapeDrawCalls, STATGROUP_Landscape, );
