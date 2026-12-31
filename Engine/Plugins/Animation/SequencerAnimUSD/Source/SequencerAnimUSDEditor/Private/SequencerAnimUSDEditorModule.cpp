// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreGlobals.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "Modules/ModuleInterface.h"
#include "Modules/ModuleManager.h"
#include "SequencerAnimUSDLibrary.h"
#include "SequencerAnimUSDLog.h"
#include "ToolsetCore/ToolsetRegistration.h"
#include "UnrealUSDWrapper.h"
#include "USDAnimSequencerMenus.h"
#include "USDMemory.h"

DEFINE_LOG_CATEGORY(LogSequencerAnimUSD);

class FSequencerAnimUSDEditorModule : public IModuleInterface
{
public:
	virtual void StartupModule() override
	{
		RegisterUsdSchemas();
		LibraryToolsetRegistration.Emplace(USequencerAnimUSDLibrary::StaticClass());
		if (GIsEditor && !IsRunningCommandlet())
		{
			Menus.Register();
		}
	}

	virtual void ShutdownModule() override
	{
		Menus.Unregister();
		LibraryToolsetRegistration.Reset();
	}

private:
	/** Registers the plugin's sequencerAnim USD schema plugin with USD. */
	void RegisterUsdSchemas()
	{
		const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT(UE_PLUGIN_NAME));
		if (!Plugin.IsValid())
		{
			UE_LOGF(LogSequencerAnimUSD, Error, "Could not find the %hs plugin, so its USD schemas are not registered", UE_PLUGIN_NAME);
			return;
		}

		const FString UsdPluginsDir = FPaths::ConvertRelativePathToFull(
			FPaths::Combine(Plugin->GetBaseDir(), TEXT("Resources"), TEXT("UsdResources"), TEXT("Plugins")));
		const TArray<FString> RegisteredPlugins = UnrealUSDWrapper::RegisterPlugins(UsdPluginsDir);
		UE_LOGF(LogSequencerAnimUSD, Log, "Registered USD plugins [%ls] from '%ls'", *FString::Join(RegisteredPlugins, TEXT(", ")), *UsdPluginsDir);
	}

	UE::SequencerAnimUSD::FSequencerMenus Menus;

	/** Exposes the library's AICallable functions as MCP tools. */
	TOptional<UE::Toolset::FToolsetRegistration> LibraryToolsetRegistration;
};

IMPLEMENT_MODULE_USD(FSequencerAnimUSDEditorModule, SequencerAnimUSDEditor);
