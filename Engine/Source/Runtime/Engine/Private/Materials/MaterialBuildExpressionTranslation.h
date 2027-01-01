// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "UObject/ObjectMacros.h"

#if WITH_EDITOR
#include "Materials/MaterialExpressionAbs.h"
#include "Materials/MaterialExpressionAbsorptionMediumMaterialOutput.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionAntialiasedTextureMask.h"
#include "Materials/MaterialExpressionAppendVector.h"
#include "Materials/MaterialExpressionArccosine.h"
#include "Materials/MaterialExpressionArccosineFast.h"
#include "Materials/MaterialExpressionArcsine.h"
#include "Materials/MaterialExpressionArcsineFast.h"
#include "Materials/MaterialExpressionArctangent.h"
#include "Materials/MaterialExpressionArctangent2.h"
#include "Materials/MaterialExpressionArctangent2Fast.h"
#include "Materials/MaterialExpressionArctangentFast.h"
#include "Materials/MaterialExpressionBentNormalCustomOutput.h"
#include "Materials/MaterialExpressionBindlessSwitch.h"
#include "Materials/MaterialExpressionBlackBody.h"
#include "Materials/MaterialExpressionBlendMaterialAttributes.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionBumpOffset.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionCeil.h"
#include "Materials/MaterialExpressionChannelMaskParameter.h"
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionClearCoatNormalCustomOutput.h"
#include "Materials/MaterialExpressionClip.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionCollectionTransform.h"
#include "Materials/MaterialExpressionColorRamp.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionConstantBiasScale.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionCosine.h"
#include "Materials/MaterialExpressionCrossProduct.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDBufferTexture.h"
#include "Materials/MaterialExpressionDDX.h"
#include "Materials/MaterialExpressionDDY.h"
#include "Materials/MaterialExpressionDataDrivenShaderPlatformInfoSwitch.h"
#include "Materials/MaterialExpressionDecalDerivative.h"
#include "Materials/MaterialExpressionDecalMipmapLevel.h"
#include "Materials/MaterialExpressionDepthFade.h"
#include "Materials/MaterialExpressionDeriveNormalZ.h"
#include "Materials/MaterialExpressionDesaturation.h"
#include "Materials/MaterialExpressionDistance.h"
#include "Materials/MaterialExpressionDistanceFieldApproxAO.h"
#include "Materials/MaterialExpressionDistanceFieldGradient.h"
#include "Materials/MaterialExpressionDistanceToNearestSurface.h"
#include "Materials/MaterialExpressionDivide.h"
#include "Materials/MaterialExpressionDotProduct.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionExponential.h"
#include "Materials/MaterialExpressionExponential2.h"
#include "Materials/MaterialExpressionExternalCodeBase.h"
#include "Materials/MaterialExpressionFeatureLevelSwitch.h"
#include "Materials/MaterialExpressionFirstPersonOutput.h"
#include "Materials/MaterialExpressionFloatToUInt.h"
#include "Materials/MaterialExpressionFloor.h"
#include "Materials/MaterialExpressionFmod.h"
#include "Materials/MaterialExpressionFontSample.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionFrac.h"
#include "Materials/MaterialExpressionFresnel.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionGIReplace.h"
#include "Materials/MaterialExpressionGenericConstant.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionHairColor.h"
#include "Materials/MaterialExpressionHsvToRgb.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionIfThenElse.h"
#include "Materials/MaterialExpressionInverseLinearInterpolate.h"
#include "Materials/MaterialExpressionLength.h"
#include "Materials/MaterialExpressionLightmassReplace.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionLogarithm.h"
#include "Materials/MaterialExpressionLogarithm10.h"
#include "Materials/MaterialExpressionLogarithm2.h"
#include "Materials/MaterialExpressionLoop.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMaterialProxyReplace.h"
#include "Materials/MaterialExpressionMax.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionMin.h"
#include "Materials/MaterialExpressionModulo.h"
#include "Materials/MaterialExpressionMotionVectorWorldOffsetOutput.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionNaniteReplace.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionNoise.h"
#include "Materials/MaterialExpressionNormalize.h"
#include "Materials/MaterialExpressionOneMinus.h"
#include "Materials/MaterialExpressionOutlineLerp.h"
#include "Materials/MaterialExpressionPanner.h"
#include "Materials/MaterialExpressionParticleSubUV.h"
#include "Materials/MaterialExpressionParticleSubUVProperties.h"
#include "Materials/MaterialExpressionPathTracingBufferTexture.h"
#include "Materials/MaterialExpressionPathTracingQualitySwitch.h"
#include "Materials/MaterialExpressionPathTracingRayTypeSwitch.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionPower.h"
#include "Materials/MaterialExpressionPreviousFrameSwitch.h"
#include "Materials/MaterialExpressionQualitySwitch.h"
#include "Materials/MaterialExpressionRayTracingQualitySwitch.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionReflectionCapturePassSwitch.h"
#include "Materials/MaterialExpressionRequiredSamplersSwitch.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialExpressionRgbToHsv.h"
#include "Materials/MaterialExpressionRotateAboutAxis.h"
#include "Materials/MaterialExpressionRotator.h"
#include "Materials/MaterialExpressionRound.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureOutput.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureReplace.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSample.h"
#include "Materials/MaterialExpressionSRGBColorToWorkingColorSpace.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionScalarBlueNoise.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSceneColor.h"
#include "Materials/MaterialExpressionSceneDepth.h"
#include "Materials/MaterialExpressionSceneDepthWithoutWater.h"
#include "Materials/MaterialExpressionSceneTexture.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionShaderStageSwitch.h"
#include "Materials/MaterialExpressionShadingModel.h"
#include "Materials/MaterialExpressionShadingPathSwitch.h"
#include "Materials/MaterialExpressionShadowReplace.h"
#include "Materials/MaterialExpressionSign.h"
#include "Materials/MaterialExpressionSine.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionSmoothStep.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Materials/MaterialExpressionSphereMask.h"
#include "Materials/MaterialExpressionSphericalParticleOpacity.h"
#include "Materials/MaterialExpressionSquareRoot.h"
#include "Materials/MaterialExpressionStaticBool.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticComponentMaskParameter.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionStep.h"
#include "Materials/MaterialExpressionSubsurfaceMediumMaterialOutput.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionSwitch.h"
#include "Materials/MaterialExpressionTangent.h"
#include "Materials/MaterialExpressionTangentOutput.h"
#include "Materials/MaterialExpressionTemporalResponsivenessOutput.h"
#include "Materials/MaterialExpressionTemporalSobol.h"
#include "Materials/MaterialExpressionTextureCollection.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectFromCollection.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureProperty.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter2DArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterCubeArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterSubUV.h"
#include "Materials/MaterialExpressionTextureSampleParameterVolume.h"
#include "Materials/MaterialExpressionTextureSampleTranslation.h"
#include "Materials/MaterialExpressionThinTranslucentMaterialOutput.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionTranslation.h"
#include "Materials/MaterialExpressionTranslucentShadowBlurRadius.h"
#include "Materials/MaterialExpressionTruncate.h"
#include "Materials/MaterialExpressionTruncateLWC.h"
#include "Materials/MaterialExpressionUserSceneTexture.h"
#include "Materials/MaterialExpressionVectorNoise.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionVertexTangentWS.h"
#include "Materials/MaterialExpressionVirtualTextureFeatureSwitch.h"
#include "Materials/MaterialExpressionVolumetricAdvancedMaterialOutput.h"
#endif // WITH_EDITOR

#include "MaterialBuildExpressionTranslation.generated.h"

class FMaterialCompiler;
class FMaterialEmitter;
struct FSubstrateMaterialInfo;
struct FSubstrateOperator;
struct FSubstrateTranslatorDataInterface;

// The legacy translation of MaterialBuild's expression classes, which needs Engine's legacy compiler. The bodies are in
// MaterialExpressions.cpp.

#if WITH_EDITOR

UPARTIAL(UMaterialExpressionDistanceFieldApproxAO)
struct FMaterialExpressionDistanceFieldApproxAOTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDistanceFieldGradient)
struct FMaterialExpressionDistanceFieldGradientTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDistanceToNearestSurface)
struct FMaterialExpressionDistanceToNearestSurfaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMaterialCacheFieldParameter)
struct FMaterialExpressionMaterialCacheFieldParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNeuralNetworkInput)
struct FMaterialExpressionNeuralNetworkInputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNeuralNetworkOutput)
struct FMaterialExpressionNeuralNetworkOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSpeedTree)
struct FMaterialExpressionSpeedTreeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNoise)
struct FMaterialExpressionNoiseTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSobol)
struct FMaterialExpressionSobolTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTemporalSobol)
struct FMaterialExpressionTemporalSobolTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVectorNoise)
struct FMaterialExpressionVectorNoiseTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionAbs)
struct FMaterialExpressionAbsTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMakeMaterialAttributes)
struct FMaterialExpressionMakeMaterialAttributesTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionBreakMaterialAttributes)
struct FMaterialExpressionBreakMaterialAttributesTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionBlendMaterialAttributes)
struct FMaterialExpressionBlendMaterialAttributesTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionIf)
struct FMaterialExpressionIfTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionIfThenElse)
struct FMaterialExpressionIfThenElseTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionInverseLinearInterpolate)
struct FMaterialExpressionInverseLinearInterpolateTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionClip)
struct FMaterialExpressionClipTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionConstant2Vector)
struct FMaterialExpressionConstant2VectorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionConstant4Vector)
struct FMaterialExpressionConstant4VectorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionConstantBiasScale)
struct FMaterialExpressionConstantBiasScaleTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionGenericConstant)
struct FMaterialExpressionGenericConstantTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLoop)
struct FMaterialExpressionLoopTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLoopIteration)
struct FMaterialExpressionLoopIterationTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCeil)
struct FMaterialExpressionCeilTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCameraPositionWS)
struct FMaterialExpressionCameraPositionWSTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionReflectionVectorWS)
struct FMaterialExpressionReflectionVectorWSTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionScreenPosition)
struct FMaterialExpressionScreenPositionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPixelDepth)
struct FMaterialExpressionPixelDepthTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLocalPosition)
struct FMaterialExpressionLocalPositionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionWorldPosition)
struct FMaterialExpressionWorldPositionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionObjectPositionWS)
struct FMaterialExpressionObjectPositionWSTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionActorPositionWS)
struct FMaterialExpressionActorPositionWSTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionViewProperty)
struct FMaterialExpressionViewPropertyTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionViewSize)
struct FMaterialExpressionViewSizeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSceneTexelSize)
struct FMaterialExpressionSceneTexelSizeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionEyeAdaptation)
struct FMaterialExpressionEyeAdaptationTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionEyeAdaptationInverse)
struct FMaterialExpressionEyeAdaptationInverseTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLightVector)
struct FMaterialExpressionLightVectorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDepthOfFieldFunction)
struct FMaterialExpressionDepthOfFieldFunctionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDistanceCullFade)
struct FMaterialExpressionDistanceCullFadeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPostVolumeUserFlagTest)
struct FMaterialExpressionPostVolumeUserFlagTestTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMapARPassthroughCameraUV)
struct FMaterialExpressionMapARPassthroughCameraUVTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLightmapUVs)
struct FMaterialExpressionLightmapUVsTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPrecomputedAOMask)
struct FMaterialExpressionPrecomputedAOMaskTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionAtmosphericFogColor)
struct FMaterialExpressionAtmosphericFogColorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereLightIlluminance)
struct FMaterialExpressionSkyAtmosphereLightIlluminanceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround)
struct FMaterialExpressionSkyAtmosphereLightIlluminanceOnGroundTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereLightDirection)
struct FMaterialExpressionSkyAtmosphereLightDirectionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereLightDiskLuminance)
struct FMaterialExpressionSkyAtmosphereLightDiskLuminanceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereViewLuminance)
struct FMaterialExpressionSkyAtmosphereViewLuminanceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereAerialPerspective)
struct FMaterialExpressionSkyAtmosphereAerialPerspectiveTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyAtmosphereDistantLightScatteredLuminance)
struct FMaterialExpressionSkyAtmosphereDistantLightScatteredLuminanceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMainDirectionalLight)
struct FMaterialExpressionMainDirectionalLightTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSkyLightEnvMapSample)
struct FMaterialExpressionSkyLightEnvMapSampleTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRound)
struct FMaterialExpressionRoundTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSign)
struct FMaterialExpressionSignTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTruncate)
struct FMaterialExpressionTruncateTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTruncateLWC)
struct FMaterialExpressionTruncateLWCTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFmod)
struct FMaterialExpressionFmodTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionModulo)
struct FMaterialExpressionModuloTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionExponential)
struct FMaterialExpressionExponentialTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionExponential2)
struct FMaterialExpressionExponential2Translation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLogarithm)
struct FMaterialExpressionLogarithmTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLogarithm2)
struct FMaterialExpressionLogarithm2Translation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLogarithm10)
struct FMaterialExpressionLogarithm10Translation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSquareRoot)
struct FMaterialExpressionSquareRootTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionAdd)
struct FMaterialExpressionAddTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionAppendVector)
struct FMaterialExpressionAppendVectorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionClamp)
struct FMaterialExpressionClampTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionComponentMask)
struct FMaterialExpressionComponentMaskTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionConstant)
struct FMaterialExpressionConstantTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionConstant3Vector)
struct FMaterialExpressionConstant3VectorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCosine)
struct FMaterialExpressionCosineTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArccosine)
struct FMaterialExpressionArccosineTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArccosineFast)
struct FMaterialExpressionArccosineFastTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArcsine)
struct FMaterialExpressionArcsineTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArcsineFast)
struct FMaterialExpressionArcsineFastTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArctangent)
struct FMaterialExpressionArctangentTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArctangentFast)
struct FMaterialExpressionArctangentFastTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArctangent2)
struct FMaterialExpressionArctangent2Translation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionArctangent2Fast)
struct FMaterialExpressionArctangent2FastTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTangent)
struct FMaterialExpressionTangentTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCrossProduct)
struct FMaterialExpressionCrossProductTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSceneColor)
struct FMaterialExpressionSceneColorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSceneDepth)
struct FMaterialExpressionSceneDepthTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSceneDepthWithoutWater)
struct FMaterialExpressionSceneDepthWithoutWaterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSceneTexture)
struct FMaterialExpressionSceneTextureTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionUserSceneTexture)
struct FMaterialExpressionUserSceneTextureTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDepthFade)
struct FMaterialExpressionDepthFadeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDecalDerivative)
struct FMaterialExpressionDecalDerivativeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDBufferTexture)
struct FMaterialExpressionDBufferTextureTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDDX)
struct FMaterialExpressionDDXTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDDY)
struct FMaterialExpressionDDYTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDistance)
struct FMaterialExpressionDistanceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLength)
struct FMaterialExpressionLengthTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMax)
struct FMaterialExpressionMaxTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMin)
struct FMaterialExpressionMinTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPanner)
struct FMaterialExpressionPannerTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSine)
struct FMaterialExpressionSineTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSmoothStep)
struct FMaterialExpressionSmoothStepTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionStep)
struct FMaterialExpressionStepTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTime)
struct FMaterialExpressionTimeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDivide)
struct FMaterialExpressionDivideTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDotProduct)
struct FMaterialExpressionDotProductTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionExternalCodeBase)
struct FMaterialExpressionExternalCodeBaseTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDesaturation)
struct FMaterialExpressionDesaturationTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSRGBColorToWorkingColorSpace)
struct FMaterialExpressionSRGBColorToWorkingColorSpaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFloatToUInt)
struct FMaterialExpressionFloatToUIntTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionUIntToFloat)
struct FMaterialExpressionUIntToFloatTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRotator)
struct FMaterialExpressionRotatorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRotateAboutAxis)
struct FMaterialExpressionRotateAboutAxisTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSphereMask)
struct FMaterialExpressionSphereMaskTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionBumpOffset)
struct FMaterialExpressionBumpOffsetTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTransform)
struct FMaterialExpressionTransformTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTransformPosition)
struct FMaterialExpressionTransformPositionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionBlackBody)
struct FMaterialExpressionBlackBodyTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDeriveNormalZ)
struct FMaterialExpressionDeriveNormalZTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionHsvToRgb)
struct FMaterialExpressionHsvToRgbTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRgbToHsv)
struct FMaterialExpressionRgbToHsvTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionScalarBlueNoise)
struct FMaterialExpressionScalarBlueNoiseTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCameraVectorWS)
struct FMaterialExpressionCameraVectorWSTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionObjectLocalBounds)
struct FMaterialExpressionObjectLocalBoundsTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionBounds)
struct FMaterialExpressionBoundsTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPreSkinnedLocalBounds)
struct FMaterialExpressionPreSkinnedLocalBoundsTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionObjectOrientation)
struct FMaterialExpressionObjectOrientationTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPerInstanceRandom)
struct FMaterialExpressionPerInstanceRandomTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPerInstanceFadeAmount)
struct FMaterialExpressionPerInstanceFadeAmountTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPerInstanceCustomData)
struct FMaterialExpressionPerInstanceCustomDataTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPerInstanceCustomData3Vector)
struct FMaterialExpressionPerInstanceCustomData3VectorTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPrimitiveData)
struct FMaterialExpressionPrimitiveDataTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDecalMipmapLevel)
struct FMaterialExpressionDecalMipmapLevelTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSphericalParticleOpacity)
struct FMaterialExpressionSphericalParticleOpacityTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleSubUV)
struct FMaterialExpressionParticleSubUVTranslation : public FMaterialExpressionTextureSampleTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleSubUVProperties)
struct FMaterialExpressionParticleSubUVPropertiesTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleColor)
struct FMaterialExpressionParticleColorTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticlePositionWS)
struct FMaterialExpressionParticlePositionWSTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleRadius)
struct FMaterialExpressionParticleRadiusTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleRelativeTime)
struct FMaterialExpressionParticleRelativeTimeTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleMotionBlurFade)
struct FMaterialExpressionParticleMotionBlurFadeTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleRandom)
struct FMaterialExpressionParticleRandomTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleDirection)
struct FMaterialExpressionParticleDirectionTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleSpeed)
struct FMaterialExpressionParticleSpeedTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleSize)
struct FMaterialExpressionParticleSizeTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionParticleSpriteRotation)
struct FMaterialExpressionParticleSpriteRotationTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCollectionParameter)
struct FMaterialExpressionCollectionParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCollectionTransform)
struct FMaterialExpressionCollectionTransformTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureCollection)
struct FMaterialExpressionTextureCollectionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureCollectionParameter)
struct FMaterialExpressionTextureCollectionParameterTranslation : public FMaterialExpressionTextureCollectionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureObjectFromCollection)
struct FMaterialExpressionTextureObjectFromCollectionTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFresnel)
struct FMaterialExpressionFresnelTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNormalize)
struct FMaterialExpressionNormalizeTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPixelNormalWS)
struct FMaterialExpressionPixelNormalWSTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFloor)
struct FMaterialExpressionFloorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionBindlessSwitch)
struct FMaterialExpressionBindlessSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDataDrivenShaderPlatformInfoSwitch)
struct FMaterialExpressionDataDrivenShaderPlatformInfoSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFeatureLevelSwitch)
struct FMaterialExpressionFeatureLevelSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPathTracingBufferTexture)
struct FMaterialExpressionPathTracingBufferTextureTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPathTracingQualitySwitch)
struct FMaterialExpressionPathTracingQualitySwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPathTracingRayTypeSwitch)
struct FMaterialExpressionPathTracingRayTypeSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPreviousFrameSwitch)
struct FMaterialExpressionPreviousFrameSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionQualitySwitch)
struct FMaterialExpressionQualitySwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;

private:
	FExpressionInput* GetEffectiveInput(FMaterialCompiler* Compiler);
};

UPARTIAL(UMaterialExpressionRayTracingQualitySwitch)
struct FMaterialExpressionRayTracingQualitySwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionReflectionCapturePassSwitch)
struct FMaterialExpressionReflectionCapturePassSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRequiredSamplersSwitch)
struct FMaterialExpressionRequiredSamplersSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionShaderStageSwitch)
struct FMaterialExpressionShaderStageSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionShadingPathSwitch)
struct FMaterialExpressionShadingPathSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;

private:
	FExpressionInput* GetEffectiveInput(FMaterialCompiler* Compiler);
};

UPARTIAL(UMaterialExpressionSwitch)
struct FMaterialExpressionSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVirtualTextureFeatureSwitch)
struct FMaterialExpressionVirtualTextureFeatureSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFrac)
struct FMaterialExpressionFracTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFunctionInput)
struct FMaterialExpressionFunctionInputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;

private:
	/** Compiles the input's Preview connection, or its PreviewValue when Preview is not connected. */
	int32 CompilePreviewValue(FMaterialCompiler* Compiler);
};

UPARTIAL(UMaterialExpressionFunctionOutput)
struct FMaterialExpressionFunctionOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLinearInterpolate)
struct FMaterialExpressionLinearInterpolateTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMaterialFunctionCall)
struct FMaterialExpressionMaterialFunctionCallTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;

	/**
	 * Links the called function's inputs to the call's inputs and enters the call's parameter scope. Compiler may be null
	 * when only marching the graph, e.g. to gather the Substrate topology. Undo with UnlinkFunctionFromCaller.
	 */
	void LinkFunctionIntoCaller(FMaterialCompiler* Compiler);
	void UnlinkFunctionFromCaller(FMaterialCompiler* Compiler);

	/** Enters and leaves the call's parameter scope in Compiler, for layer and blend calls. Does nothing for a null Compiler or a global call. */
	void PushParameterOwner(FMaterialCompiler* Compiler);
	void PopParameterOwner(FMaterialCompiler* Compiler);
};

UPARTIAL(UMaterialExpressionMultiply)
struct FMaterialExpressionMultiplyTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNamedRerouteDeclaration)
struct FMaterialExpressionNamedRerouteDeclarationTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNamedRerouteUsage)
struct FMaterialExpressionNamedRerouteUsageTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionOneMinus)
struct FMaterialExpressionOneMinusTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionPower)
struct FMaterialExpressionPowerTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionReroute)
struct FMaterialExpressionRerouteTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSaturate)
struct FMaterialExpressionSaturateTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionScalarParameter)
struct FMaterialExpressionScalarParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionGIReplace)
struct FMaterialExpressionGIReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionLightmassReplace)
struct FMaterialExpressionLightmassReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMaterialProxyReplace)
struct FMaterialExpressionMaterialProxyReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionNaniteReplace)
struct FMaterialExpressionNaniteReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRuntimeVirtualTextureReplace)
struct FMaterialExpressionRuntimeVirtualTextureReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionShadowReplace)
struct FMaterialExpressionShadowReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionStaticBool)
struct FMaterialExpressionStaticBoolTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionStaticBoolParameter)
struct FMaterialExpressionStaticBoolParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionStaticComponentMaskParameter)
struct FMaterialExpressionStaticComponentMaskParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionStaticSwitch)
struct FMaterialExpressionStaticSwitchTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;

protected:
	FExpressionInput* GetEffectiveInput(FMaterialCompiler* Compiler);
};

UPARTIAL(UMaterialExpressionStaticSwitchParameter)
struct FMaterialExpressionStaticSwitchParameterTranslation : public FMaterialExpressionStaticBoolParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual void GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex) override;
	virtual FSubstrateOperator* SubstrateGenerateMaterialTopologyTree(FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex) override;

protected:
	FExpressionInput* GetEffectiveInput(FMaterialCompiler* Compiler);
};

UPARTIAL(UMaterialExpressionSubtract)
struct FMaterialExpressionSubtractTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureCoordinate)
struct FMaterialExpressionTextureCoordinateTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureObject)
struct FMaterialExpressionTextureObjectTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

/**
 * The legacy translation of UMaterialExpressionTextureSampleParameter and its subclasses. The subclasses' own Compile
 * overrides check their inputs and then call this one.
 */
UPARTIAL(UMaterialExpressionTextureSampleParameter)
struct FMaterialExpressionTextureSampleParameterTranslation : public FMaterialExpressionTextureSampleTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

// The subclasses of UMaterialExpressionTextureSampleParameter, after the translation they override.

UPARTIAL(UMaterialExpressionAntialiasedTextureMask)
struct FMaterialExpressionAntialiasedTextureMaskTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureObjectParameter)
struct FMaterialExpressionTextureObjectParameterTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureSampleParameterCube)
struct FMaterialExpressionTextureSampleParameterCubeTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureSampleParameter2DArray)
struct FMaterialExpressionTextureSampleParameter2DArrayTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureSampleParameterCubeArray)
struct FMaterialExpressionTextureSampleParameterCubeArrayTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureSampleParameterSubUV)
struct FMaterialExpressionTextureSampleParameterSubUVTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureSampleParameterVolume)
struct FMaterialExpressionTextureSampleParameterVolumeTranslation : public FMaterialExpressionTextureSampleParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVectorParameter)
struct FMaterialExpressionVectorParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionAbsorptionMediumMaterialOutput)
struct FMaterialExpressionAbsorptionMediumMaterialOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionOutlineLerp)
struct FMaterialExpressionOutlineLerpTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCustom)
struct FMaterialExpressionCustomTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVertexInterpolator)
struct FMaterialExpressionVertexInterpolatorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;

	/** Compiles the input as the custom output AssignedInterpolatorIndex, which Compile then reads. Returns its code, or INDEX_NONE. */
	int32 CompileInput(FMaterialCompiler* Compiler, int32 AssignedInterpolatorIndex);
};

UPARTIAL(UMaterialExpressionBentNormalCustomOutput)
struct FMaterialExpressionBentNormalCustomOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionClearCoatNormalCustomOutput)
struct FMaterialExpressionClearCoatNormalCustomOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFirstPersonOutput)
struct FMaterialExpressionFirstPersonOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMotionVectorWorldOffsetOutput)
struct FMaterialExpressionMotionVectorWorldOffsetOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRuntimeVirtualTextureOutput)
struct FMaterialExpressionRuntimeVirtualTextureOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionShadingModel)
struct FMaterialExpressionShadingModelTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSingleLayerWaterMaterialOutput)
struct FMaterialExpressionSingleLayerWaterMaterialOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSubsurfaceMediumMaterialOutput)
struct FMaterialExpressionSubsurfaceMediumMaterialOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTangentOutput)
struct FMaterialExpressionTangentOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTemporalResponsivenessOutput)
struct FMaterialExpressionTemporalResponsivenessOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionThinTranslucentMaterialOutput)
struct FMaterialExpressionThinTranslucentMaterialOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTranslucentShadowBlurRadius)
struct FMaterialExpressionTranslucentShadowBlurRadiusTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVolumetricAdvancedMaterialOutput)
struct FMaterialExpressionVolumetricAdvancedMaterialOutputTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVertexColor)
struct FMaterialExpressionVertexColorTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVertexNormalWS)
struct FMaterialExpressionVertexNormalWSTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionVertexTangentWS)
struct FMaterialExpressionVertexTangentWSTranslation : public FMaterialExpressionExternalCodeBaseTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFontSample)
struct FMaterialExpressionFontSampleTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionFontSampleParameter)
struct FMaterialExpressionFontSampleParameterTranslation : public FMaterialExpressionFontSampleTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionHairAttributes)
struct FMaterialExpressionHairAttributesTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionHairColor)
struct FMaterialExpressionHairColorTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMeshPaintTextureReplace)
struct FMaterialExpressionMeshPaintTextureReplaceTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRecordTextureStreamingInfo)
struct FMaterialExpressionRecordTextureStreamingInfoTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionRuntimeVirtualTextureSample)
struct FMaterialExpressionRuntimeVirtualTextureSampleTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSparseVolumeTextureObject)
struct FMaterialExpressionSparseVolumeTextureObjectTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSparseVolumeTextureObjectParameter)
struct FMaterialExpressionSparseVolumeTextureObjectParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSparseVolumeTextureSample)
struct FMaterialExpressionSparseVolumeTextureSampleTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionTextureProperty)
struct FMaterialExpressionTexturePropertyTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionChannelMaskParameter)
struct FMaterialExpressionChannelMaskParameterTranslation : public FMaterialExpressionVectorParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionColorRamp)
struct FMaterialExpressionColorRampTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionConvert)
struct FMaterialExpressionConvertTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionCurveAtlasRowParameter)
struct FMaterialExpressionCurveAtlasRowParameterTranslation : public FMaterialExpressionScalarParameterTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDoubleVectorParameter)
struct FMaterialExpressionDoubleVectorParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionDynamicParameter)
struct FMaterialExpressionDynamicParameterTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionGetMaterialAttributes)
struct FMaterialExpressionGetMaterialAttributesTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionMaterialAttributeLayers)
struct FMaterialExpressionMaterialAttributeLayersTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

UPARTIAL(UMaterialExpressionSetMaterialAttributes)
struct FMaterialExpressionSetMaterialAttributesTranslation : public FMaterialExpressionTranslation
{
	GENERATED_BODY()

	virtual int32 Compile(FMaterialCompiler* Compiler, int32 OutputIndex) override;
	virtual int32 CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex) override;
};

#endif // WITH_EDITOR
