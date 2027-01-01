// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The renderer settings of a project that decide which mesh data a cook makes, in a cooker without Engine.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR

#include "HAL/IConsoleManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ConfigUtilities.h"
#include "RenderCookerTestShaders.h"
#include "TestHarness.h"

#include <catch2/generators/catch_generators.hpp>

namespace UE::Cook::Tests
{

namespace
{
	// Applies r.MeshStreaming and r.RayTracing from a renderer settings section, the way the cooker applies the project's.
	// The section is in a file of its own, so the other renderer settings of the test process keep their values.
	struct FScopedRendererSettings
	{
		explicit FScopedRendererSettings(bool bEnabled)
		{
			const TCHAR* Value = bEnabled ? TEXT("True") : TEXT("False");
			FConfigFile File;
			File.CombineFromBuffer(FString::Printf(TEXT("[/Script/Engine.RendererSettings]\nr.MeshStreaming=%s\nr.RayTracing=%s\n"), Value, Value), Filename);
			GConfig->Add(Filename, File);
			UE::ConfigUtilities::ApplyCVarSettingsFromIni(TEXT("/Script/Engine.RendererSettings"), *Filename, ECVF_SetByProjectSetting);
		}

		~FScopedRendererSettings()
		{
			GConfig->Remove(Filename);
			for (const TCHAR* Name : { TEXT("r.MeshStreaming"), TEXT("r.RayTracing") })
			{
				if (IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name))
				{
					Variable->Unset(ECVF_SetByProjectSetting);
				}
			}
		}

		UE_NONCOPYABLE(FScopedRendererSettings);

		const FString Filename = TEXT("RendererSettingsCookTests.ini");
	};
}

// Catches: a variable that only Engine or Renderer registers. The cooker then finds no variable, whatever the project sets,
// and cooks streamed mesh LODs for a project that turned them off, or no ray tracing data for one that turned it on.
TEST_CASE("RenderCooker::RendererSettings::The project's mesh streaming and ray tracing settings reach the cooker", "[RenderCooker][RendererSettings]")
{
	const bool bEnabled = GENERATE(true, false);
	CAPTURE(bEnabled);
	FScopedRendererSettings Settings(bEnabled);

	IConsoleVariable* MeshStreaming = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MeshStreaming"));
	CHECK(MeshStreaming);
	if (MeshStreaming)
	{
		CHECK(MeshStreaming->GetInt() == (bEnabled ? 1 : 0));
	}

	IConsoleVariable* RayTracing = IConsoleManager::Get().FindConsoleVariable(TEXT("r.RayTracing"));
	CHECK(RayTracing);
	if (RayTracing)
	{
		CHECK(RayTracing->GetInt() == (bEnabled ? 1 : 0));
	}

	// The target platform is what a mesh build asks
	ITargetPlatform* TargetPlatform = GetTestTargetPlatform();
	REQUIRE(TargetPlatform);
	CHECK(TargetPlatform->UsesRayTracing() == bEnabled);
}

// Catches: a default other than off, or lost flags. A project that sets neither gets no streamed mesh LODs and no
// ray tracing data.
TEST_CASE("RenderCooker::RendererSettings::Mesh streaming and ray tracing are off by default", "[RenderCooker][RendererSettings]")
{
	for (const TCHAR* Name : { TEXT("r.MeshStreaming"), TEXT("r.RayTracing") })
	{
		CAPTURE(Name);
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(Name);
		REQUIRE(Variable);
		CHECK(Variable->GetDefaultValue() == TEXT("0"));
		CHECK(Variable->TestFlags(ECVF_ReadOnly));
		CHECK(Variable->TestFlags(ECVF_RenderThreadSafe));
	}
}

} // namespace UE::Cook::Tests

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION && WITH_EDITOR
