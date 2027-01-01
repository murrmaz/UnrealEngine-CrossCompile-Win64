// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreMinimal.h"
#include "GenericMacTargetPlatformSettings.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/ITargetPlatformSettingsModule.h"
#include "Modules/ModuleManager.h"
#include "MacTargetSettings.h"
#include "XcodeProjectSettings.h"
#include "UObject/Package.h"
#include "UObject/WeakObjectPtr.h"
#include "IMacTargetPlatformSettingsModule.h"

#if WITH_ENGINE
#include "CookedEditorTargetPlatformSettings.h"
#endif

#if MAC_TARGET_WITH_SETTINGS_PAGE
#include "ISettingsModule.h"
#endif

#define LOCTEXT_NAMESPACE "FMacTargetPlatformSettingsModule"

/**
 * Module for Mac as a target platform settings
 */
class FMacTargetPlatformSettingsModule
	: public IMacTargetPlatformSettingsModule
{
public:
	virtual void GetTargetPlatformSettings(TArray<ITargetPlatformSettings*>& TargetPlatforms) override
	{
		// Game TP
		ITargetPlatformSettings* GameTP = new TGenericMacTargetPlatformSettings<false, false, false>();
		TargetPlatforms.Add(GameTP);
		PlatformNameToPlatformSettings.Add(FMacPlatformProperties<false, false, false>::PlatformName(), GameTP);
		// Editor TP
		ITargetPlatformSettings* EditorTP = new TGenericMacTargetPlatformSettings<true, false, false>();
		TargetPlatforms.Add(EditorTP);
		PlatformNameToPlatformSettings.Add(FMacPlatformProperties<true, false, false>::PlatformName(), EditorTP);
		// Server TP
		ITargetPlatformSettings* ServerTP = new TGenericMacTargetPlatformSettings<false, true, false>();
		TargetPlatforms.Add(ServerTP);
		PlatformNameToPlatformSettings.Add(FMacPlatformProperties<false, true, false>::PlatformName(), ServerTP);
		// Client TP
		ITargetPlatformSettings* ClientTP = new TGenericMacTargetPlatformSettings<false, false, true>();
		TargetPlatforms.Add(ClientTP);
		PlatformNameToPlatformSettings.Add(FMacPlatformProperties<false, false, true>::PlatformName(), ClientTP);
        
#if WITH_ENGINE && COOKEDEDITOR_WITH_MACTARGETPLATFORM
        // currently this TP requires the engine for allowing GameDelegates usage
        bool bSupportCookedEditor;
        if (GConfig->GetBool(TEXT("CookedEditorSettings"), TEXT("bSupportCookedEditor"), bSupportCookedEditor, GGameIni) && bSupportCookedEditor)
        {
			ITargetPlatformSettings* CookedEditorTP = new TCookedEditorTargetPlatformSettings<FMacEditorTargetPlatformSettingsParent>();
			ITargetPlatformSettings* CookedCookerTP = new TCookedCookerTargetPlatformSettings<FMacEditorTargetPlatformSettingsParent>();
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

	// Begin IModuleInterface interface

	// Deferred to here so the classes are linked and config-driven defaults load; see IModuleInterface.
	virtual void PostStartupModuleUObjects() override
	{
#if WITH_ENGINE
		TargetSettings = NewObject<UMacTargetSettings>(GetTransientPackage(), "MacTargetSettings", RF_Standalone);
		TargetSettings->AddToRoot();

		ProjectSettings = NewObject<UXcodeProjectSettings>(GetTransientPackage(), "XcodeProjectSettings", RF_Standalone);
		ProjectSettings->AddToRoot();

#if MAC_TARGET_WITH_SETTINGS_PAGE
		ISettingsModule* SettingsModule = FModuleManager::GetModulePtr<ISettingsModule>("Settings");

		if (SettingsModule != nullptr)
		{
			SettingsModule->RegisterSettings("Project", "Platforms", "Mac",
				LOCTEXT("MacTargetSettingsName", "Mac"),
				LOCTEXT("MacTargetSettingsDescription", "Settings and resources for Mac platform"),
				TargetSettings
			);
			SettingsModule->RegisterSettings("Project", "Platforms", "Xcode",
				LOCTEXT("XcodeProjectSettingsName", "Xcode Projects"),
				LOCTEXT("XcodeProjectSettingsDescription", "Settings for Xcode projects"),
				ProjectSettings
			);
		}
#endif
#endif
	}

	virtual void ShutdownModule() override
	{
#if WITH_ENGINE
		// use TargetSettings validity to check if we have run PostStartupModuleUObjects() and created/registered everything
		if (TargetSettings != nullptr)
		{
#if MAC_TARGET_WITH_SETTINGS_PAGE
		    ISettingsModule* SettingsModule = FModuleManager::GetModulePtr<ISettingsModule>("Settings");
    
		    if (SettingsModule != nullptr)
		    {
			    SettingsModule->UnregisterSettings("Project", "Platforms", "Mac");
			    SettingsModule->UnregisterSettings("Project", "Platforms", "Xcode");
		    }
#endif
    
		    if (!GExitPurge)
		    {
			    // If we're in exit purge, this object has already been destroyed
			    TargetSettings->RemoveFromRoot();
			    ProjectSettings->RemoveFromRoot();
		    }
		    TargetSettings = nullptr;
		    ProjectSettings = nullptr;
		}
#endif
	}

	// End IModuleInterface interface


private:
	TMap<FString, ITargetPlatformSettings*> PlatformNameToPlatformSettings;
	ITargetPlatformSettings* PlatformSettingsCookedEditor = nullptr;
	ITargetPlatformSettings* PlatformSettingsCookedCooker = nullptr;

	// Holds the target settings.
	UMacTargetSettings* TargetSettings = nullptr;

	UXcodeProjectSettings* ProjectSettings = nullptr;
};


#undef LOCTEXT_NAMESPACE


IMPLEMENT_MODULE( FMacTargetPlatformSettingsModule, MacTargetPlatformSettings);
