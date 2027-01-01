// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Starts the process the tests in this folder share: a cooker that links RenderCooker, without Engine, a project or an editor.
// It has no Zen server, so its cooks write loose files.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION

#include "CoreGlobals.h"
#include "HAL/FileManager.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "RenderCooker/ShaderCookStepIds.h"
#include "ShaderCore.h"
#include "TestRunner.h"

#include <catch2/catch_test_macros.hpp>
#define UE_MAINLOOP_PROJECT_STEPS 0
#include "MainLoopSteps.inl"

namespace UE::Cook::Tests
{

static TOptional<MainLoop::FContext> GContext;
static TOptional<MainLoop::FLoop> GLoop;

// The sources of the test shader types (RenderCookerTestShaders.cpp).
static void MapTestShaders(MainLoop::FContext&)
{
	const FString Directory = FPaths::EngineIntermediateDir() / "RenderCookerTests";
	IFileManager::Get().MakeDirectory(*Directory, true);
	verify(FFileHelper::SaveStringToFile(TEXTVIEW(
		"#include \"/Engine/Public/Platform.ush\"\n"
		"void MainVS(in uint VertexId : SV_VertexID, out float4 OutPosition : SV_POSITION) { OutPosition = float4(VertexId, TEST_INDEX, 0, 1); }\n"
		"void MainPS(out float4 OutColor : SV_Target0) { OutColor = TEST_INDEX; }\n"), *(Directory / "Test.usf")));
	AddShaderSourceDirectoryMapping("/RenderCookerTests", Directory);
}

static MainLoop::FAutoStep GMapTestShaders({
	.Id = "RenderCookerTests.MapTestShaders",
	.Function = MapTestShaders,
	.After = { Steps::ShaderSourceDirectories },
	.Before = { Steps::ShaderHashCache },
}, nullptr);

} // namespace UE::Cook::Tests

// The registered steps are taken as the cooker takes them, so RenderCooker brings shader compiling itself. Jobs compile
// in process, and a memory cache keeps the shaders from coming out of a shared one. The process names no default material,
// as a layer 1 game without one does: a new material then loads none. It also targets shader model 6, because a cook for
// platforms without it leaves out the Nanite data of a mesh.
GROUP_BEFORE_GLOBAL(Catch::DefaultGroup)
{
	using namespace UE::MainLoop;
	using namespace UE::Cook::Tests;

	FApp::SetProjectName(TEXT("RenderCookerTests"));
	GContext.Emplace(TEXTVIEW("-unattended -noshaderworker -DDC=(Memory(Type=Memory)) -ini:Editor:[EditorDomain]:CookAttachmentsEnabled=false -Cook.AllowLooseCookedPackageWriter=true -ini:Engine:[/Script/Engine.Engine]:UseStaticMeshMinLODPerQualityLevels=true -ini:Engine:[/Script/WindowsTargetPlatform.WindowsTargetSettings]:+D3D12TargetedShaderFormats=PCD3D_SM6 -ini:Engine:[/Script/RenderAssets.MaterialInterface]:DefaultMaterialName="));
	GLoop.Emplace(*GContext);
	GLoop->Add(GetProcessSteps());
	GLoop->Add(GetCoreSteps());
	GLoop->Add(GetCoreUObjectSteps());
	GLoop->AddRegistered();
	GLoop->Require({ Steps::FileSystem, Steps::Config, Steps::Threads, Steps::ConsoleVariables, Steps::UObjectRegistration });
	verify(GLoop->Init());
	PRIVATE_GIsRunningCookCommandlet = true;
}

GROUP_AFTER_GLOBAL(Catch::DefaultGroup)
{
	using namespace UE::Cook::Tests;

	GLoop.Reset();
	GContext.Reset();
}

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION
