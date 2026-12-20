// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#define UE_API MESHPAINTINGCORE_API

namespace UE::MeshPaintingCore
{
	/** Lets every registered adapter factory release the globals its adapters share. Call once no adapter is in use. */
	UE_API void CleanupAdapterGlobals();
}

#undef UE_API
