// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#if WITH_EDITOR

#include "Containers/Array.h"
#include "Containers/IndirectArray.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "MaterialQualityLevel.h"
#include "MaterialShared.h"
#include "Materials/MaterialDefinitions.h"
#include "Materials/MaterialProperty.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "MIR/MIRCommon.h"
#include "RHIFeatureLevel.h"
#include "RHIShaderPlatform.h"
#include "Templates/Tuple.h"
#include "Templates/UniquePtr.h"
#include "UObject/NameTypes.h"

#define UE_API MATERIALBUILD_API

class FMaterialShaderMapId;
class ITargetPlatform;
class UMaterialExpression;
class UMaterialExpressionCustomOutput;
class UMaterialInterface;
class UTextureCollection;
class UMaterialParameterCollection;
struct FMaterialInsights;
struct FStaticParameterSet;
namespace MIR {	struct FFunctionGraph; }

// What a material module is generated for: the material, its effective settings and the translation target. Read by
// the graph build, the material emitter and the module analysis.
struct FMaterialModuleParams
{
	// Material interface providing the source expressions and parameter values.
	UMaterialInterface* MaterialInterface{};

	// Translation target.
	EShaderPlatform ShaderPlatform = SP_NumPlatforms;
	const ITargetPlatform* TargetPlatform{};
	ERHIFeatureLevel::Type FeatureLevel = ERHIFeatureLevel::Num;
	EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num;

	// Effective settings of the FMaterial being translated. They can differ from the UMaterial's, through material
	// instance overrides and derived translations such as material baking, which renders any material as a surface.
	EBlendMode BlendMode = BLEND_MAX;
	EMaterialDomain MaterialDomain{};

	// Shading models and whether they come from the material expression graph. Lightmass exports render unlit, and
	// material bakes default lit, unless Substrate is enabled.
	FMaterialShadingModelField ShadingModels;
	bool bIsShadingModelFromMaterialExpression = false;

	// Whether a material bake converts the world space normals and tangents it outputs to tangent space.
	bool bBakeNormalsToTangentSpace = false;

	// Mirrors FMaterial::AllowPixelDepthOffset, combined with the platform gate.
	bool bAllowPixelDepthOffset = true;

	// Static parameter overrides used to specialize the material graph.
	const FStaticParameterSet* StaticParameters{};

	// Shader map id the module is translated for, if any. Its usage selects material bake and Lightmass exports, and its
	// static switches decide which forced-dynamic switches build as dynamic branches, so the module always matches the
	// id it is cached under.
	const FMaterialShaderMapId* ShaderMapId{};

	// Optional expression whose output is built as a material graph node preview, and the output pin to preview.
	UMaterialExpression* PreviewExpression{};
	int32 PreviewOutputIndex = 0;

	// Whether the previewed output is a Substrate material (UMaterialExpression::IsResultSubstrateMaterial). Whoever fills
	// in these settings asks on the game thread: the query reads what the legacy translator binds to the inputs of
	// material functions while it translates, so the translation itself never asks.
	bool bPreviewExpressionIsSubstrate = false;

	// Writes the preview value raw, without gamma encoding and clamp.
	bool bPreviewLinear = false;

	// Whether expression translation reproduces the legacy translator's behavior.
	bool bCompatibilityMode = true;

	// When an expression loop is found, rebuild the on-demand expressions with several outputs on it once per requested
	// output instead of reporting it, and restart. An expression built for a single output can then request only the
	// variant of its inputs that output needs (see FMaterialEmitter::GetRequestedOutput and GetVariant), which lets
	// graphs whose loop only exists at the granularity of whole values build.
	bool bBreakLoopsPerOutput = false;

	// Whether the FMaterial being translated is a preview material.
	bool bIsPreviewMaterial = false;

	// Type-checks all quality branches instead of only the selected quality level.
	bool bValidationMode = false;

	// Translates the material layer palette of the material whether the shader platform can run it or not.
	bool bForceMaterialLayerDispatch = false;

	// Custom output expressions to build into the module.
	TArray<UMaterialExpressionCustomOutput*> CustomOutputExpressions;

	// Optional material insights to populate.
	FMaterialInsights* TargetInsights{};

	// Returns the shading models of ShadingModels the target platform compiles, unlit for a node preview.
	UE_API FMaterialShadingModelField GetPlatformShadingModels() const;

	// Returns the shading models the Substrate conversion of the material gives a BSDF to.
	UE_API FMaterialShadingModelField GetSubstrateShadingModels() const;
};

// The entry points of a material module, declared by the material graph builder.
struct FMaterialEntryPoints
{
	// Evaluate the material attributes in each stage.
	int32 VertexStage = INDEX_NONE;
	int32 PixelStage = INDEX_NONE;
	int32 ComputeStage = INDEX_NONE;

	// Vertex factories call world position offset and the custom vertex interpolators separately from the other vertex
	// attributes, and at different times, so these are evaluated in entry points of their own.
	int32 WorldPositionOffset = INDEX_NONE;
	int32 VertexInterpolators = INDEX_NONE;

	// Returns the entry point evaluating the material attributes in the given stage.
	int32 GetStageEntryPoint(MIR::EStage Stage) const
	{
		switch (Stage)
		{
			case MIR::Stage_Vertex: return VertexStage;
			case MIR::Stage_Pixel: return PixelStage;
			case MIR::Stage_Compute: return ComputeStage;
			default: checkNoEntry(); return INDEX_NONE;
		}
	}
};

// Material specific data of a MIR module, stored in the module user data. It holds the settings of the material
// translation target and everything the translation of a material produces beyond the IR graph: the compilation
// output, the values of the material properties, shader environment defines, etc.
struct FMaterialModuleData
{
	// Returns the material data of Module, creating it the first time it is requested.
	UE_API static FMaterialModuleData& Get(MIR::FModule& Module);

	// Returns the material data of Module, which must have been created already.
	UE_API static const FMaterialModuleData& Get(const MIR::FModule& Module);

	// Creates the root table data, which registers into the uniform table of CompilationOutput.
	FMaterialModuleData();
	UE_NONCOPYABLE(FMaterialModuleData);

	/*----------------------------------- Target settings ----------------------------------*/

	// The settings of FMaterialModuleParams read by the externs and the HLSL generation, see FMaterialEmitter::Initialize().

	// The material interface being translated.
	UMaterialInterface* MaterialInterface{};

	// Target shader platform.
	EShaderPlatform ShaderPlatform = SP_NumPlatforms;

	// Target feature level.
	ERHIFeatureLevel::Type FeatureLevel = ERHIFeatureLevel::Num;

	// Target blend mode, separate from UMaterial's as it may be overridden in a UMaterialInstance.
	EBlendMode BlendMode = BLEND_MAX;

	// Target material domain, separate from UMaterial's as derived translations such as material baking override it.
	EMaterialDomain MaterialDomain{};

	// Whether this module was translated in legacy-translator compatibility mode.
	bool bCompatibilityMode = true;

	/*------------------------------------ Translation output ------------------------------*/

	// The entry points of the module.
	FMaterialEntryPoints EntryPoints;

	// CustomizedUV vertex outputs, which start dead and are marked live when a later stage reads the matching texture
	// coordinate.
	MIR::FRootOutput* CustomizedUVOutputs[MP_NumCustomizedUVs] = {};

	// TexCoords used in the pixel/compute stages. The highest set bit defines the interpolated span,
	// and each clear bit identifies a page available to custom vertex interpolators.
	uint32 InterpolatedTexCoordsMask{};

	// Number of texture coordinates used by the material in the vertex stage.
	int32 NumVertexTexCoords{};

	// Specific Substrate data that needs to be handled in a specific way today when emitting back shader code from IR.
	struct FSubstrateData
	{
		FString PixelMembersDeclarationHLSL;
		FString PixelInputInitializerValuesHLSL;
		FString TreeHLSL;
	};

	// Compilation output data.
	FMaterialCompilationOutput CompilationOutput;

	// Environment define names for shader compilation.
	TSet<FName> EnvironmentDefines;

	// Integer environment defines for shader compilation.
	TMap<FName, int32> IntegerEnvironmentDefines;

	// Parameter collections the analyzed values read, in the order shaders index them.
	TArray<UMaterialParameterCollection*> ParameterCollections;

	// Shading models used by the material.
	FMaterialShadingModelField ShadingModelsFromCompilation;

	// Substrate compiled data.
	FSubstrateData SubstrateData;

	// Shader settings of a volumetric advanced material output expression, which become shader defines of volume materials.
	struct FVolumetricAdvancedOutput
	{
		bool bEvaluatePhaseOncePerSample = false;
		bool bGrayScaleMaterial = false;
		bool bRayMarchVolumeShadow = false;
		bool bClampMultiScatteringContribution = false;
		bool bConservativeDensity = false;
		bool bGroundContribution = false;
		uint32 MultiScatteringApproximationOctaveCount = 0;
	};

	// The volumetric advanced material output expressions the module built, keyed by expression because a traversal
	// restart can build an expression again. Volume materials support only one.
	TMap<const UMaterialExpression*, FVolumetricAdvancedOutput> VolumetricAdvancedOutputs;

	// State used in the final calculation of the material compilation output.
	bool bUsesVertexPosition = false;
	bool bUsesSceneDepth = false;
	bool bPotentiallyManipulateTexCoords = false;

	// The final value assigned to each concrete material property.
	MIR::FValue* PropertyValues[MP_MaterialAttributes] = {};

	// Returns true if the given property has a non default value.  Similar to FHLSLMaterialTranslator::IsMaterialPropertyUsed.
	UE_API bool IsMaterialPropertyUsed(EMaterialProperty Property) const;

	// Returns whether the roughness is the constant one, which the shaders have a fast path for.
	bool IsFullyRough() const;

	// Flags a shading model as used by this material.
	void AddShadingModel(EMaterialShadingModel ShadingModel);

/*---------------------------------- Uniform table data ----------------------------------*/

	// The table data of a uniform table gathers the parameters, textures and preshader of the code reading it.
	// The root table data is the material's. Each other one is bound to the graph function whose code reads it.

	// Returns the table data of every uniform table, indexed by FMaterialUniformTableData::GetIndex().
	TIndirectArray<FMaterialUniformTableData>& GetAllUniformTableData() { return AllUniformTableData; }
	TIndirectArray<FMaterialUniformTableData> const& GetAllUniformTableData() const { return AllUniformTableData; }

	// Returns the table data of the material's root uniforms.
	UE_API FMaterialUniformTableData& GetRootUniformTableData();
	UE_API FMaterialUniformTableData const& GetRootUniformTableData() const;

	// Returns the table data of the given MIR uniform table, which must have one.
	FMaterialUniformTableData& GetUniformTableData(MIR::FUniformTableId InTable);
	FMaterialUniformTableData const& GetUniformTableData(MIR::FUniformTableId InTable) const;

	// Adds InTableData for the uniforms of the graph function InFunction of InOutModule, declared on the new MIR uniform
	// table InTable, and returns it. Sets the table of the entry point of InFunction, and the uniforms emitted until
	// EndFunctionUniformTableData register in InTableData. No other function may be bound.
	UE_API FMaterialUniformTableData& BeginFunctionUniformTableData(MIR::FModule& InOutModule, MIR::FFunctionGraph const& InFunction, TUniquePtr<FMaterialUniformTableData> InTableData, MIR::FUniformTableId InTable);

	// Ends the binding of InFunction, which must be the bound function. The uniforms emitted next register in the root.
	UE_API void EndFunctionUniformTableData(MIR::FModule const& InModule, MIR::FFunctionGraph const& InFunction);

	// Returns the table data the uniforms emitted now register in: the one of the bound function, else the root.
	FMaterialUniformTableData& GetActiveUniformTableData() { return AllUniformTableData[ActiveUniformTableDataIndex]; }

	// Returns the table data that declared the uniform value InUniform, null if none did.
	UE_API FMaterialUniformTableData const* FindUniformTableData(MIR::FValue const* InUniform) const;

	// Returns the source of InUniform in whichever table data declared it, null if none did.
	FMaterialUniformSource const* FindUniformSource(MIR::FValue const* InUniform) const;

private:
	// The table data of the uniform tables of the module. The first is the root.
	TIndirectArray<FMaterialUniformTableData> AllUniformTableData;

	// The index of the table data the uniforms emitted now register in, see GetActiveUniformTableData().
	int32 ActiveUniformTableDataIndex = 0;
};

namespace MaterialTranslation
{

// Requests the precision Property declares on Value, the value a root output of Property reads.
// The request is OR'd into the precision flags, so Full wins when the value is requested both ways.
// Uniforms are left alone, their precision comes from the EMaterialFloatPrecisionMode of the material.
void RequestMaterialPropertyPrecision(MIR::FValueRef Value, EMaterialProperty Property);

} // namespace MaterialTranslation

#undef UE_API

#endif // WITH_EDITOR
