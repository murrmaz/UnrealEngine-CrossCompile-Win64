// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "MainLoopStep.h"

// The ids of the steps that let a cook process without Engine cook static meshes (Private/StaticMeshCookSteps.cpp).
namespace UE::Cook::Steps
{
	// The project's static mesh settings are in place, so meshes can load and build. Its exit step clears them.
	inline constexpr MainLoop::FStepId StaticMeshSettings("StaticMeshSettings");
}
