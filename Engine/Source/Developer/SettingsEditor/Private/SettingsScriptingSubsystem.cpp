// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SettingsScriptingSubsystem.h"

#include "Framework/Docking/TabManager.h"
#include "HAL/FileManager.h"
#include "Internationalization/Text.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/NamePermissionList.h"
#include "Misc/Paths.h"
#include "SettingsEditorLogs.h"
#include "SourceControlHelpers.h"
#include "SSettingsEditorCheckoutNotice.h"
#include "UObject/Class.h"
#include "UObject/Object.h"
#include "UObject/Package.h"
#include "UObject/Stack.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SettingsScriptingSubsystem)

namespace UE::SettingsEditor::Private
{
	// Raises inside a script call; a native caller gets the message in the log.
	void RaiseScriptError(const FString& Message)
	{
		if (FFrame::GetThreadLocalTopStackFrame() != nullptr)
		{
			UKismetSystemLibrary::RaiseScriptError(Message);
		}
		else
		{
			UE_LOGF(LogSettingsEditor, Error, "%ls", *Message);
		}
	}

	// The file the Project Settings editor saves the object's class to.
	FString GetConfigObjectFilename(const UObject& ConfigObject)
	{
		const UClass* ConfigClass = ConfigObject.GetClass();
		if (ConfigClass->HasAnyClassFlags(CLASS_DefaultConfig))
		{
			return ConfigObject.GetDefaultConfigFilename();
		}
		if (ConfigClass->HasAnyClassFlags(CLASS_GlobalUserConfig))
		{
			return ConfigObject.GetGlobalUserConfigFilename();
		}
		if (ConfigClass->HasAnyClassFlags(CLASS_ProjectUserConfig))
		{
			return ConfigObject.GetProjectUserConfigFilename();
		}

		// UObject::SaveConfig writes to the GConfig branch, which a known config such as Engine names without a path.
		const FString ConfigName = ConfigClass->GetConfigName();
		const FConfigBranch* Branch = GConfig != nullptr ? GConfig->FindBranch(*ConfigName, ConfigName) : nullptr;
		if (Branch == nullptr || Branch->IniPath.IsEmpty())
		{
			return ConfigName;
		}
		return Branch->IniPath;
	}

	// The section UObject::SaveConfig writes the object's own config properties to. As in SaveConfig, a class default
	// object uses its class's section even when the class is perobjectconfig.
	FString GetConfigObjectSectionName(UObject& ConfigObject)
	{
		FString Section;
		if (ConfigObject.GetClass()->HasAnyClassFlags(CLASS_PerObjectConfig) && !ConfigObject.HasAnyFlags(RF_ClassDefaultObject))
		{
			const UObject* Outermost = ConfigObject.GetOutermost();
			const FString PathName = Outermost == GetTransientPackage() ? ConfigObject.GetName() : ConfigObject.GetPathName(Outermost);
			Section = PathName + TEXT(" ") + ConfigObject.GetClass()->GetName();
			ConfigObject.OverridePerObjectConfigSection(Section);
		}
		else
		{
			Section = ConfigObject.GetClass()->GetPathName();
			ConfigObject.OverrideConfigSection(Section);
		}
		return Section;
	}

	// A file in Saved/Config only keeps the sections its [SectionsToSave] lists, unless it allows every section
	// (Base.ini turns that off), so SaveConfig would drop any other section without an error.
	bool IsConfigSectionSaved(const FString& ConfigName, const FString& SectionName)
	{
		const FConfigBranch* Branch = GConfig != nullptr ? GConfig->FindBranch(*ConfigName, ConfigName) : nullptr;
		if (Branch == nullptr || Branch->InMemoryFile.bCanSaveAllSections)
		{
			return true;
		}

		const FConfigSection* SectionsToSave = Branch->InMemoryFile.FindSection(TEXT("SectionsToSave"));
		if (SectionsToSave == nullptr)
		{
			return true;
		}

		TArray<FConfigValue> SavedSections;
		SectionsToSave->MultiFind(TEXT("Section"), SavedSections);
		for (const FConfigValue& SavedSection : SavedSections)
		{
			if (SavedSection.GetValueForWriting() == SectionName)
			{
				return true;
			}
		}
		return false;
	}

	// Applies ReadOnlyAction to a read-only file with the helpers the Project Settings editor uses. On failure,
	// OutReason says why.
	bool MakeConfigFileWritable(const FString& Filename, EConfigFileReadOnlyAction ReadOnlyAction, FString& OutReason)
	{
		if (ReadOnlyAction == EConfigFileReadOnlyAction::Fail)
		{
			OutReason = TEXT("the file is read-only; check it out, or pass ReadOnlyAction MakeWritable or CheckOut");
			return false;
		}

		if (ReadOnlyAction == EConfigFileReadOnlyAction::CheckOut)
		{
			if (!USourceControlHelpers::IsAvailable())
			{
				OutReason = TEXT("the file is read-only and source control is not available to check it out");
				return false;
			}

			FText CheckOutError;
			if (!SettingsHelpers::CheckOutOrAddFile(Filename, /*bForceSourceControlUpdate*/ true, /*ShowErrorInNotification*/ false, &CheckOutError))
			{
				// The helper gives no message when source control has no state for the file.
				OutReason = CheckOutError.IsEmpty()
					? FString(TEXT("the file is read-only and source control has no state for it to check it out"))
					: FString::Printf(TEXT("the file is read-only and could not be checked out: %s"), *CheckOutError.ToString());
				return false;
			}

			if (!IFileManager::Get().IsReadOnly(*Filename))
			{
				return true;
			}
		}

		if (!SettingsHelpers::MakeWritable(Filename, /*ShowErrorInNotification*/ false))
		{
			OutReason = TEXT("the file is read-only and its read-only flag could not be cleared");
			return false;
		}
		return true;
	}
}

FString USettingsScriptingSubsystem::SaveToConfigFile(UObject* ConfigObject, EConfigFileReadOnlyAction ReadOnlyAction)
{
	using namespace UE::SettingsEditor::Private;

	if (ConfigObject == nullptr)
	{
		RaiseScriptError(TEXT("SaveToConfigFile: ConfigObject is null."));
		return FString();
	}

	const UClass* ConfigClass = ConfigObject->GetClass();
	if (!ConfigClass->HasAnyClassFlags(CLASS_Config))
	{
		RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: cannot save '%s': its class '%s' is not a config class."),
			*ConfigObject->GetPathName(), *ConfigClass->GetName()));
		return FString();
	}

	const FString Filename = GetConfigObjectFilename(*ConfigObject);
	const FString FullFilename = FPaths::ConvertRelativePathToFull(Filename);

	// Writing a Default ini is what the Project Settings editor does, so an editor that hides it doesn't let scripts do it either.
	if (ConfigClass->HasAnyClassFlags(CLASS_DefaultConfig) && !FGlobalTabmanager::Get()->GetTabPermissionList()->PassesFilter(FName("ProjectSettings")))
	{
		RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: cannot save '%s' to '%s': Project Settings aren't available in this editor."),
			*ConfigObject->GetPathName(), *FullFilename));
		return FString();
	}

	const bool bSavesThroughGConfig = !ConfigClass->HasAnyClassFlags(CLASS_DefaultConfig | CLASS_GlobalUserConfig | CLASS_ProjectUserConfig);
	if (GConfig == nullptr || (bSavesThroughGConfig && GConfig->AreFileOperationsDisabled()))
	{
		RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: cannot save '%s' to '%s': config file writes are disabled."),
			*ConfigObject->GetPathName(), *FullFilename));
		return FString();
	}

	if (bSavesThroughGConfig)
	{
		const FString SectionName = GetConfigObjectSectionName(*ConfigObject);
		if (!IsConfigSectionSaved(ConfigClass->GetConfigName(), SectionName))
		{
			RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: cannot save '%s' to '%s': the file only keeps the sections listed in its [SectionsToSave], and [%s] is not one of them."),
				*ConfigObject->GetPathName(), *FullFilename, *SectionName));
			return FString();
		}
	}

	const bool bFileExisted = FPaths::FileExists(Filename);
	if (bFileExisted && IFileManager::Get().IsReadOnly(*Filename))
	{
		FString Reason;
		if (!MakeConfigFileWritable(FullFilename, ReadOnlyAction, Reason))
		{
			RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: cannot save '%s' to '%s': %s."),
				*ConfigObject->GetPathName(), *FullFilename, *Reason));
			return FString();
		}
	}

	// The calls FSettingsSection::Save makes, except that SaveConfig leaves the class defaults unchanged.
	if (ConfigClass->HasAnyClassFlags(CLASS_DefaultConfig))
	{
		if (!ConfigObject->TryUpdateDefaultConfigFile(Filename, /*bWarnIfFail*/ false))
		{
			RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: cannot save '%s' to '%s': the file is read-only."),
				*ConfigObject->GetPathName(), *FullFilename));
			return FString();
		}
	}
	else if (ConfigClass->HasAnyClassFlags(CLASS_GlobalUserConfig))
	{
		ConfigObject->UpdateGlobalUserConfigFile();
	}
	else if (ConfigClass->HasAnyClassFlags(CLASS_ProjectUserConfig))
	{
		ConfigObject->UpdateProjectUserConfigFile();
	}
	else
	{
		ConfigObject->SaveConfig(CPF_Config, nullptr, GConfig, /*bAllowCopyToDefaultObject*/ false);
	}

	if (bFileExisted || !FPaths::FileExists(Filename))
	{
		return FullFilename;
	}

	UE_LOGF(LogSettingsEditor, Display, "SaveToConfigFile: created '%ls'.", *FullFilename);

	// Like the Project Settings editor, put a new Default ini in source control next to the project's other config files.
	if (ReadOnlyAction == EConfigFileReadOnlyAction::CheckOut && ConfigClass->HasAnyClassFlags(CLASS_DefaultConfig) && USourceControlHelpers::IsAvailable())
	{
		FText AddError;
		if (!SettingsHelpers::CheckOutOrAddFile(FullFilename, /*bForceSourceControlUpdate*/ true, /*ShowErrorInNotification*/ false, &AddError))
		{
			RaiseScriptError(FString::Printf(TEXT("SaveToConfigFile: saved '%s' to the new file '%s', but could not mark it for add: %s"),
				*ConfigObject->GetPathName(), *FullFilename, AddError.IsEmpty() ? TEXT("source control has no state for it.") : *AddError.ToString()));
		}
	}
	return FullFilename;
}
