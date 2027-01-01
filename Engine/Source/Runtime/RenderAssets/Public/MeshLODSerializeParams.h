// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/Platform.h"
#include "UObject/NameTypes.h"

/**
 * What the owning mesh decided for serializing one LOD, for every mesh type whose LODs can be cooked out, inlined or streamed.
 * The owner fills it; the LOD resources only read it.
 */
struct FMeshLODSerializeParams
{
	/** Owner name, for logging. */
	FName OwnerName;

	/** Class data strip flags. Each mesh type has its own flags. */
	uint8 ClassDataStripFlags = 0;

	/** Written when saving; when loading, the archive's values replace these. */
	bool bIsLODCookedOut = false;
	bool bInlined = false;

#if WITH_EDITOR
	/** Cooking, and the LOD is below the target platform's min LOD. */
	bool bCookBelowMinLOD = false;

	/** Cooking: the number of optional LODs the platform allows, and this LOD's index among them. */
	int32 MaxNumOptionalLODs = 0;
	int32 OptionalLODIdx = 0;
#endif
};
