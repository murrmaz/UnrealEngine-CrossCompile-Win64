// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Containers/UnrealString.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIRCommon.h"
#include "UObject/NameTypes.h"

#define UE_API MATERIALBUILD_API

class UMaterialExpression;
class UMaterialExpressionTextureSample;
class UObject;
enum EMaterialSamplerType : int;
struct FExpressionInput;
struct FMaterialParameterMetadata;

// Shared expression-building helpers used by material expression Build() implementations in MaterialBuild and Engine.
namespace MaterialTranslation
{

// The value of the pin of the attribute at AttributeIndex of MaterialAttributes, an output of Break or Get Material
// Attributes. SubsurfaceColor is stored as a float4 whose w the material fills with the subsurface profile, but its pin is
// the float3 color, like the legacy translator.
UE_API MIR::FValueRef ReadMaterialAttributePin(FMaterialEmitter& Em, MIR::FValueRef MaterialAttributes, int32 AttributeIndex);

// Emits the type default of the MaterialAttributes attribute at AttributeIndex, ignoring the legacy special defaults
// applied when constructing a MaterialAttributes value. Custom outputs are left unset by construction, so use this
// where a value is needed.
UE_API MIR::FValueRef EmitMaterialAttributeTypeDefault(FMaterialEmitter& Em, int32 AttributeIndex);

// Compatibility mode: what a conditional replace gives when one of its inputs has no value, following the legacy compiler op.
enum class EConditionalReplaceNullInput
{
	NoValue,    // No value, like the legacy GenericSwitch.
	UseDefault, // Default when Replace has no value, otherwise no value.
	UseOther,   // The input that has a value, if any.
};

// Outputs a branch on the external code ExternalCodeIdentifier between the value of Replace, when it is true, and the value of Default.
// NullInput says what is output when one of the inputs has no value.
UE_API void EmitExternalCodeConditionalReplace(FMaterialEmitter& Em, FName ExternalCodeIdentifier, FExpressionInput& Default, FExpressionInput& Replace, EConditionalReplaceNullInput NullInput = EConditionalReplaceNullInput::NoValue);

// Outputs the value of Default, for a conditional replace whose condition is known to be false. Replace is still built, so the
// common type of the inputs is consistent.
UE_API void EmitFalseConditionalReplace(FMaterialEmitter& Em, FExpressionInput& Default, FExpressionInput& Replace);

// Emits the value of the material parameter Expr is, with the metadata of the parameter and Options. Reports an error
// and returns it when Expr has no parameter value.
UE_API MIR::FValueRef BuildParameterValue(FMaterialEmitter& Em, UMaterialExpression* Expr, const FMaterialEmitter::FParameterParams& Options = {});

// Gets the metadata of the material parameter Expr is into OutMetadata, with the overrides of the parameter applied.
// Reports an error and returns it when Expr has no parameter value, otherwise returns an invalid value.
UE_API MIR::FValueRef GetMaterialExpressionParameterMetadata(FMaterialEmitter& Em, UMaterialExpression* Expr, FMaterialParameterMetadata& OutMetadata);

// Outputs the particle SubUV sample of TextureValue for Expr: a sample at the first sub-image's coordinates, blended
// with a sample at the second's when bBlend. DummyDependency, when valid, is a value the first coordinates depend on.
UE_API void BuildParticleSubUV(FMaterialEmitter& Em, UMaterialExpressionTextureSample* Expr, MIR::FValueRef TextureValue, EMaterialSamplerType SamplerType, bool bBlend, MIR::FValueRef DummyDependency);

// Outputs Op applied to the values of the inputs A and B, whose constants ConstA and ConstB stand in for an input that is not connected.
UE_API void BuildBinaryOperatorWithDefaults(FMaterialEmitter& Em, MIR::EOperator Op, const FExpressionInput* A, float ConstA, const FExpressionInput* B, float ConstB);

// Outputs the ternary Op applied to the values of the inputs A, B and C, with ConstA, ConstB and ConstC standing in for an input that is not connected.
UE_API void BuildTernaryOperatorWithDefaults(FMaterialEmitter& Em, MIR::EOperator Op, const FExpressionInput* A, float ConstA, const FExpressionInput* B, float ConstB, const FExpressionInput* C, float ConstC);

// Gets the value of Input, checked to be arithmetic, for a trigonometric function with the given Period: the value scaled by
// 2 * Pi / Period, or unscaled when Period is not positive.
UE_API MIR::FValueRef GetTrigonometricInputWithPeriod(FMaterialEmitter& Em, const FExpressionInput* Input, float Period);

// Appends the packages that Object's package depends on but that do not exist on disk, e.g. a material function that
// failed to load. Appends nothing if there are none. Slow, only call when reporting an error.
UE_API void AppendMissingPackageDependencies(const UObject* Object, FString& InOutMessage);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
