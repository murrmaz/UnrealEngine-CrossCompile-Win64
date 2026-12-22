// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#if WITH_EDITOR

#include "Containers/ContainersFwd.h"
#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "MaterialQualityLevel.h"
#include "MIR/MIRCommon.h"
#include "RHIFeatureLevel.h"
#include "Templates/FunctionFwd.h"
#include "Templates/RefCounting.h"
#include "UObject/ObjectPtr.h"

#define UE_API MATERIALBUILD_API

class FMaterial;
class FMaterialCompilationOutput;
class FMaterialShaderMapId;
class ITargetPlatform;
class UMaterialExpression;
namespace MIR { class FModule; }
namespace UE::Tasks { class FCancellationToken; }
struct FMaterialInsights;
struct FShaderCompilerEnvironment;
struct FSharedShaderCompilerEnvironment;
struct FStaticParameterSet;

// Parameters for translating a material graph to MIR and/or HLSL.
struct FTranslateMaterialParams
{
	// The material being translated. Drives platform, blend mode, preview state, and profile.
	FMaterial* Material = nullptr;

	const ITargetPlatform* TargetPlatform = nullptr;
	ERHIFeatureLevel::Type FeatureLevel = ERHIFeatureLevel::Num;
	EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num;
	const FStaticParameterSet* StaticParameters = nullptr;

	// Preview expression when translating a material graph node preview; null otherwise.
	UMaterialExpression* PreviewExpression = nullptr;

	// Output pin index on PreviewExpression to source the preview value from. Unused when PreviewExpression is null.
	int32 PreviewOutputIndex = 0;

	// Writes the preview value raw, without gamma encoding and clamp (FMaterial::IsMaterialGraphPreviewLinear).
	bool bPreviewLinear = false;

	// Required by TranslateMaterialToHLSL for path dispatch and the legacy translator.
	const FMaterialShaderMapId* ShaderMapId = nullptr;

	// Mirrors FMaterial::AllowPixelDepthOffset.
	bool bAllowPixelDepthOffset = true;

	// Receives MIR and HLSL translation diagnostics; null means insights are not collected.
	FMaterialInsights* TargetInsights = nullptr;

	// Optional; if non-null, populated with error strings and offending expressions on failure.
	// Honoured by the MIR path only. The legacy translator writes errors to FMaterial directly.
	TArray<FString>* OutCompileErrors = nullptr;
	TArray<TObjectPtr<UMaterialExpression>>* OutErrorExpressions = nullptr;

	// Broadens translation to type check branches that the target configuration would not select.
	bool bValidationMode = false;

	// Forces the translation DDC off for this call.
	bool bForceDisableTranslationDDC = false;

	// Translates the material layer palette of the material whether the shader platform can run it or not.
	// Only used for tests.
	bool bForceMaterialLayerDispatch = false;

	// Runs the legacy compatibility pass even when the material has no unsaved edits. Set by data validation.
	bool bForceLegacyCompatibilityValidation = false;

	// Optional; cancelling it stops a MIR translation between two of its steps. Any thread can cancel it. The legacy
	// translator does not read it.
	const UE::Tasks::FCancellationToken* CancellationToken = nullptr;
};

// Used to translate a generated Material MIR module into the material HLSL shader.
struct FMaterialIRToHLSLTranslation
{
	// HLSL stores vertex interpolators in at most sixteen float2 pages.
	static constexpr int32 NumVertexInterpolatorSlotsPerPage = 2;
	static constexpr int32 MaxNumVertexInterpolatorPages = 16;
	static_assert(NumVertexInterpolatorSlotsPerPage == 2, "Material HLSL vertex interpolator pages must match float2 TexCoords.");

	// The Material IR module, which contains the intermediate representation of the material graph.
	const MIR::FModule* Module{};

	// The material being translated.
	const FMaterial* Material{};

	// The set of static parameters assignments.
	const FStaticParameterSet* StaticParameters{};

	// The translation target platform.
	const ITargetPlatform* TargetPlatform{};

	// Optional destination for LWC usage stats.
	FMaterialCompilationOutput* LWCUsageOutput{};

	// Executes the translation process, filling the material shader template parameters in OutShaderParameters and configuring OutEnvironment for shader compilation.
	// After this call, interpolate the MaterialTemplate shader with the list of parameters to get the final HLSL shader.
	// Exported for Engine's material translation test harness.
	UE_API void Run(TMap<FString, FString>& OutShaderParameters, FShaderCompilerEnvironment& OutEnvironment);
};

namespace MaterialTranslation
{

// How a translation ended.
enum class EMaterialTranslationResult : uint8
{
	Succeeded,

	// The translation failed. The errors it reported are in the Out arrays of the params.
	Failed,

	// Params.CancellationToken was cancelled before the translation completed. No error is reported, as the translation
	// did not get to find them all.
	Cancelled,
};

// Builds the MIR module for the given material (expression graph and root outputs) without running module analysis,
// HLSL lowering, or publishing feedback to the material. Returns true on success.
UE_API bool BuildMaterialToMIR(const FTranslateMaterialParams& Params, MIR::FModule& OutModule);

// Builds the MIR module for the given material. OutCompilationOutput is set only when it succeeds; otherwise OutModule
// holds what was built before the translation stopped.
// On failure, any non-null Out* arrays in Params are populated with error details.
UE_API EMaterialTranslationResult TranslateMaterialToMIR(const FTranslateMaterialParams& Params, MIR::FModule& OutModule, FMaterialCompilationOutput& OutCompilationOutput);

// Builds HLSL for the given material, using either the MIR or legacy path based on
// Params.ShaderMapId->bUsingNewHLSLGenerator. The legacy translator is Engine's, reached through
// IMaterialBuildEngineHost::TranslateMaterialToHLSLLegacy; it is never cancelled.
// Populates OutCompilationOutput and OutMaterialEnvironment (including the generated Material.ush) when it succeeds.
UE_API EMaterialTranslationResult TranslateMaterialToHLSL(const FTranslateMaterialParams& Params, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment);

// Translates Material for ShaderMapId through TranslateMaterialToHLSL, reporting errors on the material. Outside a cook, the
// material's insights are replaced with this translation's when the material writes insights and the editor displays its
// shader platform (or the material captures insights on any platform).
UE_API bool TranslateMaterial(FMaterial& Material, const FMaterialShaderMapId& ShaderMapId, const FStaticParameterSet& StaticParameters, const ITargetPlatform* TargetPlatform, FMaterialCompilationOutput& OutCompilationOutput, TRefCountPtr<FSharedShaderCompilerEnvironment>& OutMaterialEnvironment);

// Caches every owner of an editor bulk recompile (preview platform switch, quality change), typically one UMaterial
// or UMaterialInstance each, with their translation DDC lookups batched.
// The first NumLeadingOwners (default materials) are cached completely before the rest begin.
UE_API void CacheMaterialsForBulkRecompile(int32 NumOwners, int32 NumLeadingOwners, TFunctionRef<void(int32 OwnerIndex)> BeginOwner, TFunctionRef<void(int32 OwnerIndex)> FinishOwner);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
