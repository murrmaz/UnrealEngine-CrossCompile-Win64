// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	GPUSkinPublicDefs.h: Public definitions for GPU skinning.
=============================================================================*/

#pragma once

#include "CoreMinimal.h"

/** Max number of bone influences that a single skinned vert can have. */
#define MAX_TOTAL_INFLUENCES		12

/** Number of bone influences when using extra bone influences. */
#define EXTRA_BONE_INFLUENCES		8

/** Max number of bone influences that a single skinned vert can have per vertex stream. */
#define MAX_INFLUENCES_PER_STREAM	4
