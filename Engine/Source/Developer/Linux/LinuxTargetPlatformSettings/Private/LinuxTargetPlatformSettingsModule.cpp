// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"
#include "UObject/WeakObjectPtr.h"
#include "ILinuxTargetPlatformSettingsModule.h"
#include "LinuxTargetSettings.h"
#include "LinuxTargetPlatformSettings.h"

#if WITH_ENGINE
#include "CookedEditorTargetPlatformSettings.h"
#endif

#if LINUX_TARGET_WITH_SETTINGS_PAGE
#include "ISettingsModule.h"
#endif


#define LOCTEXT_NAMESPACE "FLinuxTargetPlatformSettingsModule"



/**
 * Module for the Linux target platform settings.
 */
class FLinuxTargetPlatformSettingsModule
	: public ILinuxTargetPlatformSettingsModule
{
public:
	virtual void GetTargetPlatformSettings(TArray<ITargetPlatformSettings*>& TargetPlatforms) override
	{
		// NoEditor TP
		ITargetPlatformSettings* NoEditorTP = new TLinuxTargetPlatformSettings<FLinuxPlatformProperties<false, false, false, false>>();
		TargetPlatforms.Add(NoEditorTP);
		PlatformNameToPlatformSettings.Add(FLinuxPlatformProperties<false, false, false, false>::PlatformName(), NoEditorTP);
		// Editor TP
		ITargetPlatformSettings* EditorTP = new TLinuxTargetPlatformSettings<FLinuxPlatformProperties<true, false, false, false>>();
		TargetPlatforms.Add(EditorTP);
		PlatformNameToPlatformSettings.Add(FLinuxPlatformProperties<true, false, false, false>::PlatformName(), EditorTP);
		// Server TP
		ITargetPlatformSettings* ServerTP = new TLinuxTargetPlatformSettings<FLinuxPlatformProperties<false, true, false, false>>();
		TargetPlatforms.Add(ServerTP);
		PlatformNameToPlatformSettings.Add(FLinuxPlatformProperties<false, true, false, false>::PlatformName(), ServerTP);
		// Client TP
		ITargetPlatformSettings* ClientTP = new TLinuxTargetPlatformSettings<FLinuxPlatformProperties<false, false, true, false>>();
		TargetPlatforms.Add(ClientTP);
		PlatformNameToPlatformSettings.Add(FLinuxPlatformProperties<false, false, true, false>::PlatformName(), ClientTP);

#if WITH_ENGINE
		// currently this TP requires the engine for allowing GameDelegates usage
		bool bSupportCookedEditor;
		if (GConfig->GetBool(TEXT("CookedEditorSettings"), TEXT("bSupportCookedEditor"), bSupportCookedEditor, GGameIni) && bSupportCookedEditor)
		{
			ITargetPlatformSettings* CookedEditorTP = new TCookedEditorTargetPlatformSettings<FLinuxEditorTargetPlatformSettingsParent>();
			ITargetPlatformSettings* CookedCookerTP = new TCookedCookerTargetPlatformSettings<FLinuxEditorTargetPlatformSettingsParent>();
			PlatformSettingsCookedEditor = CookedEditorTP;
			PlatformSettingsCookedCooker = CookedCookerTP;
			TargetPlatforms.Add(CookedEditorTP);
			TargetPlatforms.Add(CookedCookerTP);
		}
#endif
	}

	virtual void GetPlatformSettingsMaps(TMap<FString, ITargetPlatformSettings*>& OutMap) override
	{
		OutMap = PlatformNameToPlatformSettings;
	}

	virtual ITargetPlatformSettings* GetCookedEditorPlatformSettings() override
	{
		return PlatformSettingsCookedEditor;
	}

	virtual ITargetPlatformSettings* GetCookedCookerPlatformSettings() override
	{
		return PlatformSettingsCookedCooker;
	}

public:

	// IModuleInterface interface

	// Deferred to here so the class is linked and config-driven defaults load
	virtual void PostStartupModuleUObjects() override
	{
		TargetSettings = NewObject<ULinuxTargetSettings>(GetTransientPackage(), "LinuxTargetSettings", RF_Standalone);
		TargetSettings->AddToRoot();

#if LINUX_TARGET_WITH_SETTINGS_PAGE
		ISettingsModule* SettingsModule = FModuleManager::GetModulePtr<ISettingsModule>("Settings");

		if (SettingsModule != nullptr)
		{
			SettingsModule->RegisterSettings("Project", "Platforms", "Linux",
				LOCTEXT("TargetSettingsName", "Linux"),
				LOCTEXT("TargetSettingsDescription", "Settings for Linux target platform"),
				TargetSettings
			);
		}
#endif
	}

	virtual void ShutdownModule() override
	{
		// use TargetSettings validity to check if we have run PostStartupModuleUObjects() and created/registered everything
		if (TargetSettings != nullptr)
		{
#if LINUX_TARGET_WITH_SETTINGS_PAGE
			ISettingsModule* SettingsModule = FModuleManager::GetModulePtr<ISettingsModule>("Settings");
		    if (SettingsModule != nullptr)
		    {
			    SettingsModule->UnregisterSettings("Project", "Platforms", "Linux");
		    }
#endif
    
		    if (!GExitPurge)
		    {
			    // If we're in exit purge, this object has already been destroyed
			    TargetSettings->RemoveFromRoot();
		    }
		    TargetSettings = nullptr;
		}
	}

private:
	TMap<FString, ITargetPlatformSettings*> PlatformNameToPlatformSettings;
	ITargetPlatformSettings* PlatformSettingsCookedEditor = nullptr;
	ITargetPlatformSettings* PlatformSettingsCookedCooker = nullptr;

	/** Holds the target settings. */
	ULinuxTargetSettings* TargetSettings = nullptr;
};


#undef LOCTEXT_NAMESPACE


IMPLEMENT_MODULE( FLinuxTargetPlatformSettingsModule, LinuxTargetPlatformSettings);
