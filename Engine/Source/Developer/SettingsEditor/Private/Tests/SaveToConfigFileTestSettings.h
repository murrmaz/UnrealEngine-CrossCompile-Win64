// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"

#include "SaveToConfigFileTestSettings.generated.h"

// Config classes for the USettingsScriptingSubsystem::SaveToConfigFile tests, one per place a class can save to.
// They share a config name no other class uses, so the tests only touch files they create and delete.

/** Saves to Default<Config>.ini. */
UCLASS(config = SettingsEditorSaveToConfigFileTest, defaultconfig, HideDropdown)
class USaveToConfigFileTestDefaultSettings : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY(config)
	int32 TestValue = 0;
};

/** Saves to the project's User<Config>.ini. */
UCLASS(config = SettingsEditorSaveToConfigFileTest, projectuserconfig, HideDropdown)
class USaveToConfigFileTestProjectUserSettings : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY(config)
	int32 TestValue = 0;
};

/** Saves to Saved/Config/<Platform>/<Config>.ini. */
UCLASS(config = SettingsEditorSaveToConfigFileTest, HideDropdown)
class USaveToConfigFileTestSavedSettings : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY(config)
	int32 TestValue = 0;
};

/** Saves to Saved/Config/<Platform>/<Config>.ini, one section per object. */
UCLASS(config = SettingsEditorSaveToConfigFileTest, perobjectconfig, HideDropdown)
class USaveToConfigFileTestPerObjectSettings : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY(config)
	int32 TestValue = 0;
};
