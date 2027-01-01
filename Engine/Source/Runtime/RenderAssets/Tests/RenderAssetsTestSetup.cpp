// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Starts the process the tests in this folder share: the object system, without Engine, an RHI or a render thread.
// A test executable built from a target such as an editor starts the process itself, and has room for one global setup only.

#if WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION

#include "DataDrivenShaderPlatformInfo.h"
#include "Misc/Optional.h"
#include "TestRunner.h"

#include <catch2/catch_test_macros.hpp>
#define UE_MAINLOOP_PROJECT_STEPS 0
#include "MainLoopSteps.inl"

namespace UE::RenderAssets::Tests
{

static TOptional<MainLoop::FContext> GContext;
static TOptional<MainLoop::FLoop> GLoop;

} // namespace UE::RenderAssets::Tests

GROUP_BEFORE_GLOBAL(Catch::DefaultGroup)
{
	using namespace UE::MainLoop;
	using namespace UE::RenderAssets::Tests;

	GContext.Emplace(TEXTVIEW("-unattended"));
	GLoop.Emplace(*GContext);
	GLoop->Add(GetProcessSteps());
	GLoop->Add(GetCoreSteps());
	GLoop->Add(GetCoreUObjectSteps());
	GLoop->Require({ Steps::Config, Steps::Threads, Steps::ConsoleVariables, Steps::UObjectRegistration });
	verify(GLoop->Init());

	// What RHIInit reads before the first shader platform query
	FGenericDataDrivenShaderPlatformInfo::Initialize();
}

GROUP_AFTER_GLOBAL(Catch::DefaultGroup)
{
	using namespace UE::RenderAssets::Tests;

	GLoop.Reset();
	GContext.Reset();
}

#endif // WITH_LOW_LEVEL_TESTS && UE_LLT_WITH_OWN_TEST_INITIALIZATION
