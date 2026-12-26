// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "StaticMeshLODSettingsRegistration.h"

#if !WITH_ENGINE

#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Interfaces/ITargetPlatformSettings.h"

FStaticMeshLODSettingsRegistration::FStaticMeshLODSettingsRegistration(ITargetPlatformManagerModule& InPlatformManager)
	: PlatformManager(&InPlatformManager)
{
	PlatformManager->GetOnTargetPlatformsInvalidatedDelegate().AddRaw(this, &FStaticMeshLODSettingsRegistration::RegisterNewPlatforms);
	RegisterNewPlatforms();
}

FStaticMeshLODSettingsRegistration::FStaticMeshLODSettingsRegistration(ITargetPlatformSettings& Platform, FStaticMeshLODSettings LODSettings)
{
	const TUniquePtr<FStaticMeshLODSettings>& Owned = LODSettingsByIniName.Add(Platform.IniPlatformName(), MakeUnique<FStaticMeshLODSettings>(MoveTemp(LODSettings)));
	Platform.RegisterStaticMeshLODSettings(Owned.Get());
	RegisteredPlatforms.Add(&Platform);
}

FStaticMeshLODSettingsRegistration::~FStaticMeshLODSettingsRegistration()
{
	if (PlatformManager)
	{
		PlatformManager->GetOnTargetPlatformsInvalidatedDelegate().RemoveAll(this);
	}
	for (ITargetPlatformSettings* Platform : RegisteredPlatforms)
	{
		Platform->RegisterStaticMeshLODSettings(nullptr);
	}
}

void FStaticMeshLODSettingsRegistration::RegisterNewPlatforms()
{
	const auto Register = [this](ITargetPlatformSettings* Platform)
	{
		TUniquePtr<FStaticMeshLODSettings>& LODSettings = LODSettingsByIniName.FindOrAdd(Platform->IniPlatformName());
		if (!LODSettings)
		{
			LODSettings = MakeUnique<FStaticMeshLODSettings>();
			LODSettings->Initialize(Platform);
		}
		Platform->RegisterStaticMeshLODSettings(LODSettings.Get());
		RegisteredPlatforms.Add(Platform);
	};

	// The settings objects first: several target platforms can share one, which can only be registered once
	for (ITargetPlatformSettings* Platform : PlatformManager->GetTargetPlatformSettings())
	{
		if (!RegisteredPlatforms.Contains(Platform))
		{
			Register(Platform);
		}
	}
	// A custom platform module can create settings objects that the manager doesn't list. They are reached through their platform.
	for (ITargetPlatform* Platform : PlatformManager->GetTargetPlatforms())
	{
		if (!Platform->GetRegisteredStaticMeshLODSettings())
		{
			Register(Platform);
		}
	}
}

#endif // !WITH_ENGINE
