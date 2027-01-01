// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "HAL/IConsoleManager.h"
#include "TestHarness.h"

// Catches: a program without Engine that ignores the project settings of Nanite foliage, because nothing in it registers their variables.
TEST_CASE("RenderCore::NaniteSettings::The project settings that change mesh data exist", "[RenderCore][Nanite]")
{
	for (const TCHAR* Name : { TEXT("r.Nanite.Foliage"), TEXT("r.Nanite.AllowAssemblies"), TEXT("r.Nanite.AllowVoxels"), TEXT("r.Nanite.AllowCurves") })
	{
		INFO(Name);
		CHECK(IConsoleManager::Get().FindTConsoleVariableDataInt(Name) != nullptr);
	}
}

#endif
