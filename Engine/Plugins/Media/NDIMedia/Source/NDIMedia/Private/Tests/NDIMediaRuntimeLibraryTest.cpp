// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "HAL/PlatformProcess.h"
#include "NDIMediaAPI.h"
#include "NDIMediaModule.h"
#include "Tests/NDIMediaTestRuntime.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FNDIMediaRuntimeLibraryLoadedTwiceTest, "System.Plugins.NDIMedia.RuntimeLibrary.LoadedTwice", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FNDIMediaRuntimeLibraryLoadedTwiceTest::RunTest(const FString& Parameters)
{
	const TSharedPtr<FNDIMediaRuntimeLibrary> Library = UE::NDIMedia::Tests::GetLoadedRuntimeOrSkip(*this);
	if (!Library)
	{
		return true;
	}

	// A change of the runtime library settings can give a path to the library already in use.
	{
		const FNDIMediaRuntimeLibrary SecondLibrary(Library->LibraryPath);
		TestTrue(TEXT("The library in use loads a second time"), SecondLibrary.IsLoaded());
		TestTrue(TEXT("Both are the same library"), SecondLibrary.LibHandle == Library->LibHandle);
	}

	// Asked through the platform, since a call into a library that was unloaded would crash.
	const bool bIsStillLoaded = FPlatformProcess::GetDllExport(Library->LibHandle, TEXT("NDIlib_v5_load")) != nullptr;
	TestTrue(TEXT("The library in use stays loaded when the second one is released"), bIsStillLoaded);
	if (bIsStillLoaded)
	{
		TestTrue(TEXT("The library in use still gives its version"), Library->Lib->version != nullptr && Library->Lib->version() != nullptr);
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
