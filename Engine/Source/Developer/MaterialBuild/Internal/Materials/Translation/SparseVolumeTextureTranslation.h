// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Translation of the samples of sparse volume textures.

#pragma once

#if WITH_EDITOR

#include "Materials/Translation/MaterialEmitter.h"

#define UE_API MATERIALBUILD_API

namespace MaterialTranslation
{

// The attribute set AttributeSet (0 for A, 1 for B) of the sparse volume texture Texture at UVW (float3), at the mip Mip
// selects (float4). Only the pixel and compute stages can sample it.
UE_API MIR::FValueRef EmitSparseVolumeTextureSample(FMaterialEmitter& Em, MIR::FValueRef Texture, MIR::FValueRef UVW, const FMaterialEmitter::FTextureSampleMip& Mip, int32 AttributeSet, ESamplerSourceMode SamplerSourceMode);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
