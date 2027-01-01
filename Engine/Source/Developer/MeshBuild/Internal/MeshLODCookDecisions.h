// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"

#if WITH_EDITOR
#include "Templates/FunctionFwd.h"
#include "UObject/NameTypes.h"

#define UE_API MESHBUILD_API

class ITargetPlatform;
struct FMeshLODSerializeParams;
struct FPerPlatformInt;
struct FPerQualityLevelInt;

// The cook's decisions about the LODs of a mesh. They take plain values, so that every mesh type can use them: the mesh type
// reads the values from its own settings. Exported for tests.
namespace UE::MeshBuild
{

/** The settings of a mesh and its platform that decide how one of its LODs is serialized. */
struct FMeshLODCookSettings
{
	/** False when the mesh is saved or loaded without cooking. Then no LOD is below the min LOD. */
	bool bIsCooking = false;

	/** The mesh's min LOD on the cook platform. Only read when cooking. */
	int32 MinLODIdx = 0;

	/** The mesh streams its LODs on the platform. */
	bool bEnableLODStreaming = false;

	/** The LOD is cooked out even when it isn't below the min LOD, for example because Nanite replaces it. */
	bool bAlwaysCookOut = false;

	/** The LOD isn't cooked out when it is below the min LOD, for example because Nanite reads its sections. */
	bool bKeepBelowMinLOD = false;

	/** The number of LODs that may stream, and how many below the min LOD may be cooked as optional. */
	int32 MaxNumStreamedLODs = 0;
	int32 MaxNumOptionalLODs = 0;
};

/**
 * Decides whether the LOD is below the min LOD, cooked out or inlined, and its place among the optional LODs. Leaves the other
 * fields of OutParams as they are.
 *
 * @param GetNumLODs Returns the mesh's LOD count. Only called for a LOD that may stream, since counting can build the platform's render data.
 */
UE_API void DecideLODSerializeParams(int32 LODIndex, const FMeshLODCookSettings& Settings, TFunctionRef<int32()> GetNumLODs, FMeshLODSerializeParams& OutParams);

/** Returns the min LOD on the cook platform, from the quality levels the platform supports or from the platform's own value. */
UE_API int32 GetPlatformMinLODIdx(const ITargetPlatform& TargetPlatform, const FPerPlatformInt& PlatformMinLOD, const FPerQualityLevelInt& QualityLevelMinLOD, bool bUseQualityLevels);

/** Returns whether data cooked for a platform of the group keeps the min LOD of mobile, for a desktop game that runs with a mobile feature level. */
UE_API bool ShouldCookMobileMinLOD(FName PlatformGroupName, bool bStripBelowMinLOD, bool bKeepMobileMinLODOnDesktop);

/** Returns the mobile min LOD as desktop data stores it: relative to the desktop min LOD, and in the range of the uint8 it is applied as. */
UE_API int32 GetRelativeMobileMinLODIdx(int32 MobileMinLODIdx, int32 DesktopMinLODIdx);

} // namespace UE::MeshBuild

#undef UE_API
#endif // WITH_EDITOR
