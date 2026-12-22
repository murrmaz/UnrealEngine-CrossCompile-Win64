// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RL5Module.h"

#include "DNA3Module.h"
#include "Engine/Engine.h"
#include "HAL/IConsoleManager.h"
#include "Misc/OutputDevice.h"
#include "Modules/ModuleManager.h"
#include "RL5ImageExtension.h"
#include "RL5Residency.h"
#include "RL5Settings.h"
#include "RL5SharedRig.h"
#include "UObject/UObjectBase.h"
#include "UObject/UObjectGlobals.h"

#if WITH_EDITOR
#include "AssetCompilingManager.h"
#include "RL5CompilingManager.h"
#endif

DEFINE_LOG_CATEGORY(LogRL5);

FRL5Module::FRL5Module() = default;

FRL5Module::~FRL5Module() = default;

void FRL5Module::StartupModule()
{
	ImageExtension = MakeUnique<FRL5ImageExtension>();
	FDNA3Module::Get().RegisterImageExtension(ImageExtension.Get());
#if WITH_EDITOR
	CompilingManager = MakePimpl<UE::RL5Module::Private::FRigCompilingManager>();
	FAssetCompilingManager::Get().RegisterManager(CompilingManager.Get());
#endif
	GetDefault<URL5Settings>()->SetConsoleVariableDefaults();
	ListResidenciesCommand = IConsoleManager::Get().RegisterConsoleCommand(
		TEXT("a.RigLogic5.ListResidencies"),
		TEXT("Prints one line a DNA3 asset's residency: its asset, policies, representation, the finest LOD in use and the finest LOD resident."),
		FConsoleCommandWithOutputDeviceDelegate::CreateLambda([](FOutputDevice& Output)
		{
			if (URL5SharedRigs* Rigs = GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr)
			{
				Rigs->ListResidencies(&Output);
			}
		}),
		ECVF_Default);
}

// At engine exit, past the subsystem's Deinitialize, no world ticks and the plugin holds no residency - a node's Bind holds one for its
// call alone - so the release left is a node's Bind between that wait and this one, which this one ends ahead of the
// pipe's own end with this object.
void FRL5Module::ShutdownModule()
{
	if (ListResidenciesCommand != nullptr)
	{
		IConsoleManager::Get().UnregisterConsoleObject(ListResidenciesCommand);
		ListResidenciesCommand = nullptr;
	}
	// A residency's task in flight reads the image extension, so the tasks end ahead of it. The subsystem stands here only
	// where this module is unloaded or abandoned ahead of its Deinitialize; at engine exit GEngine is null or its
	// subsystems are gone, or the object system was purged ahead of module unload, which may leave GEngine naming a freed
	// engine.
	if (URL5SharedRigs* Rigs = UObjectInitialized() && GEngine != nullptr ? GEngine->GetEngineSubsystem<URL5SharedRigs>() : nullptr)
	{
		Rigs->WaitForTasks();
	}
	FRL5Residency::WaitForReleases();
	if (FDNA3Module* DNA3Module = FDNA3Module::GetIfLoaded())
	{
		DNA3Module->UnregisterImageExtension(ImageExtension.Get());
	}
	ImageExtension.Reset();
#if WITH_EDITOR
	FAssetCompilingManager::Get().UnregisterManager(CompilingManager.Get());
	CompilingManager.Reset();
#endif
}

bool FRL5Module::SupportsDynamicReloading()
{
	return false;
}

// UE_MODULE_NAME is this module's own name, given by the build.
UE::Tasks::FPipe& FRL5Module::GetReleasePipe()
{
	return FModuleManager::GetModuleChecked<FRL5Module>(UE_MODULE_NAME).ReleasePipe;
}

#if WITH_EDITOR
UE::RL5Module::Private::FRigCompilingManager& FRL5Module::GetCompilingManager()
{
	return *FModuleManager::GetModuleChecked<FRL5Module>(UE_MODULE_NAME).CompilingManager;
}
#endif

IMPLEMENT_MODULE(FRL5Module, RL5Module)
