// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Misc/Guid.h"

#define UE_API RENDERASSETS_API

/** Serialization version for the overlapping vertices that the sections of an imported skeletal mesh store. */
struct FOverlappingVerticesCustomVersion
{
	enum Type
	{
		// Before this version was added
		BeforeCustomVersionWasAdded = 0,
		// Sections store their overlapping vertices
		DetectOVerlappingVertices = 1,
		// -----<new versions can be added above this line>-------------------------------------------------
		VersionPlusOne,
		LatestVersion = VersionPlusOne - 1
	};

	// The GUID for this custom version number
	UE_API const static FGuid GUID;

private:
	FOverlappingVerticesCustomVersion() {}
};

#undef UE_API
