// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if !WITH_ENGINE

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Misc/CoreMiscDefines.h"
#include "StaticMeshLODGroup.h"
#include "Templates/UniquePtr.h"

#define UE_API MESHBUILD_API

class ITargetPlatformManagerModule;
class ITargetPlatformSettings;

/**
 * Owns the static mesh LOD settings of target platforms in a program without Engine, where the platforms don't have their own.
 * The platforms return them from GetStaticMeshLODSettings for as long as this object exists.
 *
 * Create it before the first static mesh is loaded, and destroy it after all mesh builds have finished and before the target
 * platform modules are unloaded. The platforms are read without a lock while meshes load and build. A platform can be in only
 * one registration at a time.
 */
class FStaticMeshLODSettingsRegistration
{
public:
	/**
	 * Registers every platform of the manager, the running one included, with the settings in its config. Platforms with the same
	 * ini name share them. Platforms that the manager finds later, when it is invalidated, are registered then.
	 */
	UE_API explicit FStaticMeshLODSettingsRegistration(ITargetPlatformManagerModule& InPlatformManager);

	/** Registers one platform with the given settings. */
	UE_API FStaticMeshLODSettingsRegistration(ITargetPlatformSettings& Platform, FStaticMeshLODSettings LODSettings);

	UE_API ~FStaticMeshLODSettingsRegistration();

	UE_NONCOPYABLE(FStaticMeshLODSettingsRegistration);

private:
	/** Registers the manager's platforms that aren't registered yet. */
	void RegisterNewPlatforms();

	/** Null when only one given platform is registered. */
	ITargetPlatformManagerModule* PlatformManager = nullptr;
	/** Held by pointer, because the platforms keep the addresses while entries are added. */
	TMap<FString, TUniquePtr<FStaticMeshLODSettings>> LODSettingsByIniName;
	/** The platforms to clear. Of target platforms that share one settings object, only one entry is in here. */
	TArray<ITargetPlatformSettings*> RegisteredPlatforms;
};

#undef UE_API

#endif // !WITH_ENGINE
