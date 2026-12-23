// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Translation of the reads of the global distance field.

#pragma once

#if WITH_EDITOR

#include "MIR/MIRValues.h"
#include "RHIShaderPlatform.h"

#define UE_API MATERIALBUILD_API

class FMaterialEmitter;

namespace MaterialTranslation
{

// Whether ShaderPlatform renders distance fields. Reads the platform mask RenderUtilsInit fills from an initialized RHI, so it is
// valid in the editor and the game, not in a cooker that runs without Engine.
UE_API bool IsDistanceFieldsEnabled(EShaderPlatform ShaderPlatform);

// The distance from WorldPosition (absolute double3, or camera-relative float3) to the nearest surface of the global
// distance field (float).
UE_API MIR::FValueRef EmitDistanceToNearestSurface(FMaterialEmitter& Em, MIR::FValueRef WorldPosition);

// The gradient of the global distance field at WorldPosition (absolute double3, or camera-relative float3) (float3).
UE_API MIR::FValueRef EmitDistanceFieldGradient(FMaterialEmitter& Em, MIR::FValueRef WorldPosition);

// The ambient occlusion the global distance field approximates at WorldPosition (absolute double3, or camera-relative
// float3) around Normal (float3), the vertex normal if null: NumSteps steps (clamped to 1 to 4) from BaseDistance up to
// Radius, each StepScale (at least 1) times longer than the previous. Radius is read only with more than one step.
UE_API MIR::FValueRef EmitDistanceFieldApproxAO(FMaterialEmitter& Em, MIR::FValueRef WorldPosition, MIR::FValueRef Normal, MIR::FValueRef BaseDistance, MIR::FValueRef Radius, uint32 NumSteps, float StepScale);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
