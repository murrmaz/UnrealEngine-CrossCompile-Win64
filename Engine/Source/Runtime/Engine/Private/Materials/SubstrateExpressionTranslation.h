// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/ObjectMacros.h"

#if WITH_EDITOR
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "Materials/MaterialExpressionTranslation.h"
#endif

#include "SubstrateExpressionTranslation.generated.h"

class FMaterialCompiler;
struct FSubstrateMaterialInfo;
struct FSubstrateOperator;
struct FSubstrateTranslatorDataInterface;

// The legacy translation of the Substrate expression classes: Compile, CompilePreview, the Substrate material info and the
// Substrate topology. The bodies are in MaterialExpressionSubstrate.cpp.

#if WITH_EDITOR

UPARTIAL(UMaterialExpressionSubstrateBSDF)
struct FMaterialExpressionSubstrateBSDFTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateShadingModels)
struct FMaterialExpressionSubstrateShadingModelsTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	static int32 CompileCommon(class FMaterialCompiler* Compiler,
		FExpressionInput& BaseColor, FExpressionInput& Specular, FExpressionInput& Metallic, FExpressionInput& Roughness, FExpressionInput& EmissiveColor,
		FExpressionInput& Opacity, FExpressionInput& SubSurfaceColor, FExpressionInput& ClearCoat, FExpressionInput& ClearCoatRoughness,
		FExpressionInput& ShadingModel, TEnumAsByte<enum EMaterialShadingModel> ShadingModelOverride,
		FExpressionInput& TransmittanceColor, FExpressionInput& ThinTranslucentSurfaceCoverage,
		FExpressionInput& WaterScatteringCoefficients, FExpressionInput& WaterAbsorptionCoefficients, FExpressionInput& WaterPhaseG, FExpressionInput& ColorScaleBehindWater,
		const bool bHasAnisotropy, FExpressionInput& Anisotropy,
		FExpressionInput& Normal, FExpressionInput& Tangent,
		FExpressionInput& ClearCoatNormal, FExpressionInput& CustomTangent,
		const bool bHasSSS, USubsurfaceProfile* SSSProfile,
		const class UMaterialEditorOnlyData* EditorOnlyData = nullptr /*Used to provide default values from the root node pins*/);

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateSlabBSDF)
struct FMaterialExpressionSubstrateSlabBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateSimpleClearCoatBSDF)
struct FMaterialExpressionSubstrateSimpleClearCoatBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateVolumetricFogCloudBSDF)
struct FMaterialExpressionSubstrateVolumetricFogCloudBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	static int32 CompileCommon(class FMaterialCompiler* Compiler,
		FExpressionInput& Albedo, FExpressionInput& Extinction, FExpressionInput& EmissiveColor, FExpressionInput& AmbientOcclusion,
		bool bEmissiveOnly,
		const class UMaterialEditorOnlyData* EditorOnlyData = nullptr /*Used to provide default values from the root node pins*/);

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateUnlitBSDF)
struct FMaterialExpressionSubstrateUnlitBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateHairBSDF)
struct FMaterialExpressionSubstrateHairBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateEyeBSDF)
struct FMaterialExpressionSubstrateEyeBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateSingleLayerWaterBSDF)
struct FMaterialExpressionSubstrateSingleLayerWaterBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateLightFunction)
struct FMaterialExpressionSubstrateLightFunctionTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	static int32 CompileCommon(class FMaterialCompiler* Compiler,
		FExpressionInput& Color,
		const class UMaterialEditorOnlyData* EditorOnlyData = nullptr);

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateToonBSDF)
struct FMaterialExpressionSubstrateToonBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateVolumetric6AxisBSDF)
struct FMaterialExpressionSubstrateVolumetric6AxisBSDFTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstratePostProcess)
struct FMaterialExpressionSubstratePostProcessTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	static int32 CompileCommon(class FMaterialCompiler* Compiler,
		FExpressionInput& Color, FExpressionInput& Opacity,
		const class UMaterialEditorOnlyData* EditorOnlyData = nullptr);

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateUI)
struct FMaterialExpressionSubstrateUITranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	static int32 CompileCommon(class FMaterialCompiler* Compiler,
		FExpressionInput& Color, FExpressionInput& Opacity,
		const class UMaterialEditorOnlyData* EditorOnlyData = nullptr);

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateConvertToDecal)
struct FMaterialExpressionSubstrateConvertToDecalTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateConvertMaterialAttributes)
struct FMaterialExpressionSubstrateConvertMaterialAttributesTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;

	static int32 CompileCommon(class FMaterialCompiler* Compiler, int32 OutputIndex,
		const uint64 CachedConnectedMaterialAttributesInputs, FMaterialAttributesInput& MaterialAttributes, enum EMaterialShadingModel ShadingModelOverride,
		FExpressionInput& WaterScatteringCoefficients, FExpressionInput& WaterAbsorptionCoefficients, FExpressionInput& WaterPhaseG, FExpressionInput& ColorScaleBehindWater,
		const bool bHasSSS, USubsurfaceProfile* SSSProfile,
		FExpressionInput& ClearCoatNormal, FExpressionInput& CustomTangent);

	static int32 CompileDefaultSlab(FMaterialCompiler* Compiler, int32 EmissiveOverride);
	static int32 CompileDefaultSlab(FMaterialCompiler* Compiler, FVector3f EmissiveOverride = FVector3f::Zero());
};

UPARTIAL(UMaterialExpressionSubstrateHorizontalMixing)
struct FMaterialExpressionSubstrateHorizontalMixingTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateVerticalLayering)
struct FMaterialExpressionSubstrateVerticalLayeringTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateAdd)
struct FMaterialExpressionSubstrateAddTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateWeight)
struct FMaterialExpressionSubstrateWeightTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateSelect)
struct FMaterialExpressionSubstrateSelectTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateMetallicCorrection)
struct FMaterialExpressionSubstrateMetallicCorrectionTranslation : public FMaterialExpressionSubstrateBSDFTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateTransmittanceToMFP)
struct FMaterialExpressionSubstrateTransmittanceToMFPTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0)
struct FMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0Translation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateHazinessToSecondaryRoughness)
struct FMaterialExpressionSubstrateHazinessToSecondaryRoughnessTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateThinFilm)
struct FMaterialExpressionSubstrateThinFilmTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateToonProfileParameter)
struct FMaterialExpressionSubstrateToonProfileParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubstrateSelectToonProfile)
struct FMaterialExpressionSubstrateSelectToonProfileTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

#endif // WITH_EDITOR
