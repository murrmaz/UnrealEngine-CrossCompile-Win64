// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#define UE_API RENDERASSETS_API

enum GPUSkinBoneInfluenceType : int
{
	DefaultBoneInfluence,	// up to 8 bones per vertex
	UnlimitedBoneInfluence	// unlimited bones per vertex
};

/** Decides which skin weight buffers store a variable number of bone influences per vertex, instead of 4 or 8 for every vertex. */
struct FUnlimitedBoneInfluencesSettings
{
	/** Whether any buffer may store a variable number of influences. */
	bool bEnabled = false;

	/** A buffer stores a variable number of influences when a vertex may have more influences than this. */
	uint32 Threshold = 0;

	/** @return the settings this process renders with. Settings of another platform have to come from the caller. */
	static UE_API FUnlimitedBoneInfluencesSettings GetForRunningProcess();

	/** @return whether a buffer whose vertices have up to MaxBoneInfluences influences stores a variable number of them */
	bool UsesUnlimitedBoneInfluences(uint32 MaxBoneInfluences) const
	{
		return bEnabled && MaxBoneInfluences > Threshold;
	}
};

#undef UE_API
