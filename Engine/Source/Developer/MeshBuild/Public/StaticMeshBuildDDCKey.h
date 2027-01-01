// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#define UE_API MESHBUILD_API

class FArchive;
struct FMeshNaniteSettings;
struct FMeshRayTracingProxySettings;
struct FMeshReductionSettings;

namespace UE::MeshBuild
{

#if WITH_EDITOR
// Writes the Nanite settings into the derived data keys of static and skeletal meshes, the displacement maps by the id of
// their texture's source art. The bytes are part of the keys, so the order and types here are fixed.
UE_API void SerializeNaniteSettingsForDDC(FArchive& Ar, FMeshNaniteSettings& NaniteSettings, bool bIsNaniteForceEnabled);
#endif

// Writes the reduction settings into the static mesh derived data key. The bytes are part of the key: a change to them
// changes every static mesh key, so the order and types here are fixed.
UE_API void SerializeReductionSettingsForDDC(FArchive& Ar, FMeshReductionSettings& ReductionSettings);

// Writes the ray tracing proxy settings into the static mesh derived data key, for meshes that build a ray tracing
// proxy. The bytes are part of the key, so the order and types here are fixed.
UE_API void SerializeRayTracingProxySettingsForDDC(FArchive& Ar, FMeshRayTracingProxySettings& Settings);

} // namespace UE::MeshBuild

#undef UE_API
