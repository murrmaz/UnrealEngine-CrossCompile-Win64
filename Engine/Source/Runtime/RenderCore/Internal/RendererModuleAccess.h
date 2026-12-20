// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "RendererInterface.h"

#define UE_API RENDERCORE_API

namespace UE::RenderCore::Private
{
	/** Returns the renderer module that is set, or else the one the create function makes; fatal if neither is available. Exported for the RenderCore low-level tests, which compare module pointers. */
	UE_API IRendererModule* GetOrCreateRendererModule();
}

#undef UE_API
