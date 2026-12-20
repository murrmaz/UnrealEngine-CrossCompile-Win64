// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "EditorSubsystem.h"

#include "SettingsScriptingSubsystem.generated.h"

/** What SaveToConfigFile does when the config file it saves to is read-only. */
UENUM(meta = (PythonType))
enum class EConfigFileReadOnlyAction : uint8
{
	/** Raise an error and leave the file unchanged. */
	Fail,
	/** Clear the file's read-only flag without telling source control. */
	MakeWritable,
	/**
	 * Check the file out through source control as the Project Settings editor does, and clear its read-only flag if
	 * the check-out leaves it set. When source control is available, a Default<Config>.ini the save creates is
	 * marked for add.
	 */
	CheckOut,
};

/** Saves settings objects to their config files from scripts. */
UCLASS(MinimalAPI, DisplayName = "Settings Subsystem", meta = (ScriptName = "SettingsSubsystem"))
class USettingsScriptingSubsystem final : public UEditorSubsystem
{
	GENERATED_BODY()

public:
	/**
	 * Writes the config properties of a config class object (UCLASS(config=...), such as a UDeveloperSettings) to the
	 * file its class saves to, as the Project Settings editor does: Default<Config>.ini for defaultconfig classes,
	 * the global or project User<Config>.ini for globaluserconfig and projectuserconfig classes, otherwise
	 * Saved/Config/<Platform>/<Config>.ini. Creates the file when it is missing. Does not change the object or its
	 * class defaults, and records no undo transaction.
	 * Raises with the file path and the reason when the file cannot be written, including when a file in Saved/Config
	 * would drop the object's section because its [SectionsToSave] doesn't list it, and when the editor hides Project
	 * Settings and the file is a Default<Config>.ini.
	 *
	 * @param ConfigObject		The object to save, usually the class default object.
	 * @param ReadOnlyAction	What to do when the file is read-only.
	 * @return The absolute path of the config file. Empty when nothing was written.
	 */
	UFUNCTION(meta = (PythonCallable), Category = "Editor Scripting | Settings")
	SETTINGSEDITOR_API FString SaveToConfigFile(UObject* ConfigObject, EConfigFileReadOnlyAction ReadOnlyAction = EConfigFileReadOnlyAction::Fail);
};
