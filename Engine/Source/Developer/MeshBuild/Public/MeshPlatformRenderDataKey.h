// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Set.h"
#include "Containers/UnrealString.h"

#define UE_API MESHBUILD_API

#if WITH_EDITOR
class ITargetPlatform;

/** The derived data key a mesh's render data was cached under and the platforms that use it. Doesn't depend on the mesh type. */
struct FMeshPlatformRenderDataKey
{
	enum class EMatch
	{
		/** The platform needs other render data. */
		None,
		/** The platform's key is the key of this render data. */
		SameKey,
		/** The platform already uses this render data, but its key has changed since. */
		KeyChanged,
	};

	/** The derived data key the render data was cached under. */
	FString DerivedDataKey;

	/** The platforms that use the render data. There may be more than one when platforms share the same key. */
	TSet<const ITargetPlatform*> SupportedPlatforms;

	/**
	 * Decides whether a platform can use the render data, and adds the platform to SupportedPlatforms when the keys are the same.
	 * Exported for tests.
	 * @param PlatformKey The platform's current derived data key.
	 * @param bKeepWhenKeyChanges Whether a platform that already uses the render data gets KeyChanged instead of None when its key
	 * has changed. A cook keeps the render data, because it may have saved some of it already; the editor builds it again.
	 */
	UE_API EMatch Match(const ITargetPlatform& Platform, const FString& PlatformKey, bool bKeepWhenKeyChanges);
};
#endif // WITH_EDITOR

#undef UE_API
