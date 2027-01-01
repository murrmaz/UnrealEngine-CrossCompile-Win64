// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/IConsoleManager.h"

#define UE_API RENDERASSETS_API

namespace UE::MeshStreaming::Private
{

/**
 * r.MeshStreaming: whether the project streams the LODs of static and skeletal meshes. The streaming manager reads it at
 * runtime, and mesh builds read it to choose between streamed and inlined LODs, also in a cooker without Engine.
 */
extern UE_API TAutoConsoleVariable<int32> CVarMeshStreaming;

} // namespace UE::MeshStreaming::Private

#undef UE_API
