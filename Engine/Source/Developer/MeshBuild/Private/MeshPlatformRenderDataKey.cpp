// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPlatformRenderDataKey.h"

#if WITH_EDITOR
FMeshPlatformRenderDataKey::EMatch FMeshPlatformRenderDataKey::Match(const ITargetPlatform& Platform, const FString& PlatformKey, bool bKeepWhenKeyChanges)
{
	if (DerivedDataKey == PlatformKey)
	{
		SupportedPlatforms.Add(&Platform);
		return EMatch::SameKey;
	}
	return bKeepWhenKeyChanges && SupportedPlatforms.Contains(&Platform) ? EMatch::KeyChanged : EMatch::None;
}
#endif // WITH_EDITOR
