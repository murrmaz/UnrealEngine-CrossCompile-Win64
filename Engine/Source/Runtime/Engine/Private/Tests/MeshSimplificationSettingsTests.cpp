// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Engine/MeshSimplificationSettings.h"
#include "Engine/ProxyLODMeshSimplificationSettings.h"
#include "Engine/SkeletalMeshSimplificationSettings.h"
#include "Features/IModularFeatures.h"
#include "HAL/IConsoleManager.h"
#include "IMeshReductionManagerModule.h"
#include "IMeshReductionModule.h"
#include "Misc/AutomationTest.h"
#include "Modules/ModuleManager.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMeshSimplificationSettingsReductionModuleNamesTest,
	"System.Engine.MeshSimplificationSettings.ReductionModuleNames",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// Project Settings shows the reduction modules in use: each settings class holds the module the reduction manager picked, which the
// manager also puts in the matching console variable. A configured module that doesn't exist shows as the one picked in its place.
// A Project Settings change takes effect after a restart (ConfigRestartRequired), so the test expects an editor without such a change.
bool FMeshSimplificationSettingsReductionModuleNamesTest::RunTest(const FString& Parameters)
{
	// Already loaded by the settings classes at startup, after MeshUtilities: this only gets the module
	const IMeshReductionManagerModule& Manager = FModuleManager::Get().LoadModuleChecked<IMeshReductionManagerModule>("MeshReductionInterface");
	const TArray<IMeshReductionModule*> ReductionModules = IModularFeatures::Get().GetModularFeatureImplementations<IMeshReductionModule>(IMeshReductionModule::GetModularFeatureName());

	auto CheckModuleName = [this, &ReductionModules](const TCHAR* What, FName ModuleName, const TCHAR* CVarName, const void* InterfaceInUse, TFunctionRef<const void*(IMeshReductionModule&)> GetInterface)
	{
		// The test looks the console variable up by name; the settings classes import it the same way (UDeveloperSettings)
		const IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(CVarName);
		if (!TestNotNull(FString::Printf(TEXT("%s: console variable %s"), What, CVarName), CVar))
		{
			return;
		}

		TestEqual(FString::Printf(TEXT("%s: settings and %s agree"), What, CVarName), ModuleName.ToString(), CVar->GetString());

		// The named module supplies the interface the manager uses; no name means the manager has none
		if (ModuleName.IsNone())
		{
			TestNull(FString::Printf(TEXT("%s: no module, no interface in use"), What), InterfaceInUse);
			return;
		}
		IMeshReductionModule* const* NamedModule = ReductionModules.FindByPredicate([ModuleName](IMeshReductionModule* Module) { return FName(Module->GetName()) == ModuleName; });
		if (TestNotNull(FString::Printf(TEXT("%s: %s is a reduction module"), What, *ModuleName.ToString()), NamedModule))
		{
			TestTrue(FString::Printf(TEXT("%s: %s supplies the interface in use"), What, *ModuleName.ToString()), InterfaceInUse != nullptr && GetInterface(**NamedModule) == InterfaceInUse);
		}
	};

	CheckModuleName(TEXT("Static mesh reduction"), GetDefault<UMeshSimplificationSettings>()->MeshReductionModuleName, TEXT("r.MeshReductionModule"),
		Manager.GetStaticMeshReductionInterface(), [](IMeshReductionModule& Module) -> const void* { return Module.GetStaticMeshReductionInterface(); });
	CheckModuleName(TEXT("Skeletal mesh reduction"), GetDefault<USkeletalMeshSimplificationSettings>()->SkeletalMeshReductionModuleName, TEXT("r.SkeletalMeshReductionModule"),
		Manager.GetSkeletalMeshReductionInterface(), [](IMeshReductionModule& Module) -> const void* { return Module.GetSkeletalMeshReductionInterface(); });
	CheckModuleName(TEXT("Proxy LOD mesh reduction"), GetDefault<UProxyLODMeshSimplificationSettings>()->ProxyLODMeshReductionModuleName, TEXT("r.ProxyLODMeshReductionModule"),
		Manager.GetMeshMergingInterface(), [](IMeshReductionModule& Module) -> const void* { return Module.GetMeshMergingInterface(); });
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
