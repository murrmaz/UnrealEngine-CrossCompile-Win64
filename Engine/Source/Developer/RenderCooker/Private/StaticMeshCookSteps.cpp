// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Brings what static mesh loads and builds need to a cook process that links RenderCooker without Engine (Engine has its own).

#if !WITH_ENGINE && WITH_EDITOR

#include "CoreGlobals.h"
#include "Engine/StaticMeshMinLODSettings.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MainLoop.h"
#include "MainLoopContext.h"
#include "MainLoopStepIds.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/Optional.h"
#include "RenderCooker/StaticMeshCookStepIds.h"
#include "StaticMeshLODSettingsRegistration.h"

namespace UE::Cook
{

// The project settings that static meshes read while they load, build and cook.
class FStaticMeshCookSettings
{
public:
	FStaticMeshCookSettings()
		: LODSettings(GetTargetPlatformManagerRef())
	{
		// A property of UEngine, which this process doesn't have.
		GConfig->GetBool(TEXT("/Script/Engine.Engine"), TEXT("UseStaticMeshMinLODPerQualityLevels"), bMinLODPerQualityLevels, GEngineIni);
		UE::StaticMesh::FStaticMeshMinLODSettings::SetPerQualityLevelSetting(&bMinLODPerQualityLevels);
	}

	~FStaticMeshCookSettings()
	{
		UE::StaticMesh::FStaticMeshMinLODSettings::ClearPerQualityLevelSetting(&bMinLODPerQualityLevels);
	}

	UE_NONCOPYABLE(FStaticMeshCookSettings);

private:
	FStaticMeshLODSettingsRegistration LODSettings;
	bool bMinLODPerQualityLevels = false;
};

static void AddStaticMeshSettings(MainLoop::FContext& Context)
{
	Context.Add<TOptional<FStaticMeshCookSettings>>(Steps::StaticMeshSettings).Emplace();
}

// The context destroys its objects after every exit step, and the LOD settings must go while the target platforms are still
// loaded. No mesh may still build: a build reads the settings without a lock. Mesh builds are synchronous without Engine.
static void ClearStaticMeshSettings(MainLoop::FContext& Context)
{
	if (TOptional<FStaticMeshCookSettings>* Settings = Context.Find<TOptional<FStaticMeshCookSettings>>(Steps::StaticMeshSettings))
	{
		Settings->Reset();
	}
}

static MainLoop::FAutoStep GAddStaticMeshSettings({
	.Id = Steps::StaticMeshSettings,
	.Function = AddStaticMeshSettings,
	.Requires = { MainLoop::Steps::CoreUObject },
	.After = { MainLoop::Steps::UObjectRegistration, MainLoop::Steps::PluginsConfigure, MainLoop::Steps::ConsoleVariables },
}, nullptr);

static MainLoop::FAutoStep GClearStaticMeshSettings({
	.Id = Steps::StaticMeshSettings,
	.Phase = MainLoop::EPhase::Exit,
	.Function = ClearStaticMeshSettings,
	.Before = { MainLoop::Steps::Modules },
}, nullptr);

} // namespace UE::Cook

#endif // !WITH_ENGINE && WITH_EDITOR
