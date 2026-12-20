// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialExpressions.cpp - Material expressions implementation.
=============================================================================*/

#include "Algo/Compare.h"
#include "Algo/Count.h"
#include "Algo/Find.h"
#include "Field/FieldSystemTypes.h"
#include "Materials/MaterialExpressionEditorFunctions.h"
#include "Misc/MessageDialog.h"
#include "Textures/TextureSamplerType.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/LinkerLoad.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include "Internationalization/LocKeyFuncs.h"
#include "UObject/NaniteResearchStreamObjectVersion.h"
#include "Materials/MaterialExpressionChannelMaskParameterColor.h"
#include "UObject/UObjectAnnotation.h"
#include "RenderUtils.h"
#include "SceneManagement.h"
#include "UObject/UObjectIterator.h"
#include "UObject/Package.h"
#include "SubstrateDefinitions.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "MaterialCache/MaterialCache.h"
#include "MaterialDomain.h"
#include "MaterialShared.h"
#include "Materials/MaterialSharedBuild.h"
#include "Materials/MaterialUpdateContext.h"
#include "RHIShaderPlatform.h"
#include "MaterialSharedPrivate.h"
#include "Materials/HLSLMaterialTranslator.h"
#include "Materials/MaterialCookDeterminism.h"
#if WITH_EDITORONLY_DATA
#include "Materials/MaterialBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialFunctionBuildData.h"
#include "Materials/MaterialFunctionInterfaceBuildData.h"
#include "Materials/MaterialInstanceConstantBuildData.h"
#endif
#include "Materials/MaterialExpressionGraphData.h"
#include "Materials/MaterialExpressionMaterialAttributeLayers.h"
#include "Materials/MaterialFunction.h"
#include "Materials/MaterialFunctionHostImpl.h"
#include "Materials/MaterialFunctionMaterialLayer.h"
#include "Materials/MaterialFunctionMaterialLayerBlend.h"
#include "Materials/MaterialFunctionInstance.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Materials/MaterialInstanceSupport.h"
#if WITH_EDITOR
#include "Materials/MaterialLayerSignature.h"
#endif // WITH_EDITOR
#include "Materials/MaterialParameterCollection.h"
#include "Engine/TextureCube.h"
#include "Engine/Texture2DArray.h"
#include "Engine/TextureCubeArray.h"
#include "Engine/TextureCollection.h"
#include "Engine/TextureRenderTarget2DArray.h"
#include "Engine/TextureRenderTargetCube.h"
#include "Engine/SubsurfaceProfile.h"
#include "AssetRegistry/AssetData.h"
#include "Engine/ToonProfile.h"
#include "Serialization/ObjectWriter.h"
#include "Serialization/ObjectReader.h"
#include "VT/RuntimeVirtualTexture.h"
#include "SparseVolumeTexture/SparseVolumeTexture.h"
#include "ProfilingDebugging/LoadTimeTracker.h"
#include "ColorManagement/ColorSpace.h"
#include "Containers/Array.h"
#include "Logging/StructuredLog.h"
#include "ShaderPlatformConfig.h"
#if WITH_EDITOR
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialBuildExpressionTranslation.h"
#include "Materials/MaterialExpressionAbs.h"
#include "Materials/MaterialExpressionActorPositionWS.h"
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
#include "Materials/MaterialExpressionAtmosphericFogColor.h"
#include "Materials/MaterialExpressionBlend.h"
#include "Materials/MaterialExpressionBlendMaterialAttributes.h"
#include "Materials/MaterialExpressionBounds.h"
#include "Materials/MaterialExpressionBreakMaterialAttributes.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionCeil.h"
#include "Materials/MaterialExpressionClamp.h"
#include "Materials/MaterialExpressionClip.h"
#include "Materials/MaterialExpressionCloudLayer.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionCollectionTransform.h"
#include "Materials/MaterialExpressionComment.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant2Vector.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionConstant4Vector.h"
#include "Materials/MaterialExpressionConstantBiasScale.h"
#include "Materials/MaterialExpressionCosine.h"
#include "Materials/MaterialExpressionCrossProduct.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "Materials/MaterialExpressionDDX.h"
#include "Materials/MaterialExpressionDDY.h"
#include "Materials/MaterialExpressionDeltaTime.h"
#include "Materials/MaterialExpressionDepthOfFieldFunction.h"
#include "Materials/MaterialExpressionDistance.h"
#include "Materials/MaterialExpressionDistanceCullFade.h"
#include "Materials/MaterialExpressionDivide.h"
#include "Materials/MaterialExpressionDotProduct.h"
#include "Materials/MaterialExpressionExponential.h"
#include "Materials/MaterialExpressionExponential2.h"
#include "Materials/MaterialExpressionExternalCodeBase.h"
#include "Materials/MaterialExpressionEyeAdaptation.h"
#include "Materials/MaterialExpressionEyeAdaptationInverse.h"
#include "Materials/MaterialExpressionFloor.h"
#include "Materials/MaterialExpressionFmod.h"
#include "Materials/MaterialExpressionFrac.h"
#include "Materials/MaterialExpressionFresnel.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionGIReplace.h"
#include "Materials/MaterialExpressionGenericConstant.h"
#include "Materials/MaterialExpressionIf.h"
#include "Materials/MaterialExpressionIfThenElse.h"
#include "Materials/MaterialExpressionInverseLinearInterpolate.h"
#include "Materials/MaterialExpressionIsFirstPerson.h"
#include "Materials/MaterialExpressionIsOrthographic.h"
#include "Materials/MaterialExpressionLength.h"
#include "Materials/MaterialExpressionLightVector.h"
#include "Materials/MaterialExpressionLightmapUVs.h"
#include "Materials/MaterialExpressionLightmassReplace.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionLocalPosition.h"
#include "Materials/MaterialExpressionLogarithm.h"
#include "Materials/MaterialExpressionLogarithm10.h"
#include "Materials/MaterialExpressionLogarithm2.h"
#include "Materials/MaterialExpressionLoop.h"
#include "Materials/MaterialExpressionMainDirectionalLight.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionMapARPassthroughCameraUV.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionMaterialProxyReplace.h"
#include "Materials/MaterialExpressionMax.h"
#include "Materials/MaterialExpressionMin.h"
#include "Materials/MaterialExpressionModulo.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialExpressionNaniteReplace.h"
#include "Materials/MaterialExpressionNormalize.h"
#include "Materials/MaterialExpressionObjectBounds.h"
#include "Materials/MaterialExpressionObjectLocalBounds.h"
#include "Materials/MaterialExpressionObjectOrientation.h"
#include "Materials/MaterialExpressionObjectPositionWS.h"
#include "Materials/MaterialExpressionObjectRadius.h"
#include "Materials/MaterialExpressionOneMinus.h"
#include "Materials/MaterialExpressionPanner.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionParticleColor.h"
#include "Materials/MaterialExpressionParticleDirection.h"
#include "Materials/MaterialExpressionParticleMotionBlurFade.h"
#include "Materials/MaterialExpressionParticlePositionWS.h"
#include "Materials/MaterialExpressionParticleRadius.h"
#include "Materials/MaterialExpressionParticleRandom.h"
#include "Materials/MaterialExpressionParticleRelativeTime.h"
#include "Materials/MaterialExpressionParticleSize.h"
#include "Materials/MaterialExpressionParticleSpeed.h"
#include "Materials/MaterialExpressionParticleSpriteRotation.h"
#include "Materials/MaterialExpressionPerInstanceCustomData.h"
#include "Materials/MaterialExpressionPerInstanceFadeAmount.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionPostVolumeUserFlagTest.h"
#include "Materials/MaterialExpressionPower.h"
#include "Materials/MaterialExpressionPreSkinnedLocalBounds.h"
#include "Materials/MaterialExpressionPreSkinnedNormal.h"
#include "Materials/MaterialExpressionPreSkinnedPosition.h"
#include "Materials/MaterialExpressionPrecomputedAOMask.h"
#include "Materials/MaterialExpressionPrimitiveData.h"
#include "Materials/MaterialExpressionReflectionVectorWS.h"
#include "Materials/MaterialExpressionReroute.h"
#include "Materials/MaterialExpressionRerouteBase.h"
#include "Materials/MaterialExpressionRound.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureReplace.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSceneTexelSize.h"
#include "Materials/MaterialExpressionScreenPosition.h"
#include "Materials/MaterialExpressionShadowReplace.h"
#include "Materials/MaterialExpressionSign.h"
#include "Materials/MaterialExpressionSine.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightDirection.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightIlluminance.h"
#include "Materials/MaterialExpressionSkyAtmosphereViewLuminance.h"
#include "Materials/MaterialExpressionSkyLightEnvMapSample.h"
#include "Materials/MaterialExpressionSmoothStep.h"
#include "Materials/MaterialExpressionSquareRoot.h"
#include "Materials/MaterialExpressionStaticBool.h"
#include "Materials/MaterialExpressionStaticBoolParameter.h"
#include "Materials/MaterialExpressionStaticComponentMaskParameter.h"
#include "Materials/MaterialExpressionStaticSwitch.h"
#include "Materials/MaterialExpressionStaticSwitchParameter.h"
#include "Materials/MaterialExpressionStep.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionTangent.h"
#include "Materials/MaterialExpressionTextureBase.h"
#include "Materials/MaterialExpressionTextureCollection.h"
#include "Materials/MaterialExpressionTextureCollectionParameter.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionTextureObjectFromCollection.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTextureSample.h"
#include "Materials/MaterialExpressionTextureSampleParameter.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureSampleParameter2DArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterCube.h"
#include "Materials/MaterialExpressionTextureSampleParameterCubeArray.h"
#include "Materials/MaterialExpressionTextureSampleParameterSubUV.h"
#include "Materials/MaterialExpressionTextureSampleTranslation.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTruncate.h"
#include "Materials/MaterialExpressionTruncateLWC.h"
#include "Materials/MaterialExpressionUtils.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionViewProperty.h"
#include "Materials/MaterialExpressionViewSize.h"
#include "Materials/MaterialExpressionVolumetricAdvancedMaterialInput.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialFunctionEditorOnlyData.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/Utility.h"
#include "Shader/ShaderValueCodegen.h"
#endif

#include "Materials/MaterialExpressionChannelMaskParameter.h"
#include "Materials/MaterialExpressionColorRamp.h"
#include "Materials/MaterialExpressionComposite.h"
#include "Materials/MaterialExpressionConvert.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionDistanceFieldsRenderingSwitch.h"
#include "Materials/MaterialExpressionDynamicParameter.h"
#include "Materials/MaterialExpressionFontSignedDistance.h"
#include "Materials/MaterialExpressionFontSample.h"
#include "Materials/MaterialExpressionFontSampleParameter.h"
#include "Materials/MaterialExpressionGetMaterialAttributes.h"
#include "Materials/MaterialExpressionHairAttributes.h"
#include "Materials/MaterialExpressionHairColor.h"
#include "Materials/MaterialExpressionMeshPaintTextureCoordinateIndex.h"
#include "Materials/MaterialExpressionMeshPaintTextureObject.h"
#include "Materials/MaterialExpressionMeshPaintTextureReplace.h"
#include "Materials/MaterialExpressionMaterialCache.h"
#include "Materials/MaterialExpressionMaterialCacheFieldParameter.h"
#include "Materials/MaterialExpressionNeuralPostProcessNode.h"
#include "Materials/MaterialExpressionPinBase.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/MaterialExpressionDoubleVectorParameter.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureCustomData.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSample.h"
#include "Materials/MaterialExpressionRuntimeVirtualTextureSampleParameter.h"
#include "Materials/MaterialExpressionSobol.h"
#include "Materials/MaterialExpressionSpeedTree.h"
#include "Materials/MaterialExpressionTemporalSobol.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionVertexTangentWS.h"
#include "Materials/MaterialExpressionDistanceToNearestSurface.h"
#include "Materials/MaterialExpressionDistanceFieldGradient.h"
#include "Materials/MaterialExpressionDistanceFieldApproxAO.h"
#include "Materials/MaterialExpressionCurveAtlasRowParameter.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialExpressionSamplePhysicsField.h"
#include "Materials/MaterialExpressionSparseVolumeTextureBase.h"
#include "Materials/MaterialExpressionSparseVolumeTextureObject.h"
#include "Materials/MaterialExpressionSparseVolumeTextureSample.h"
#include "Materials/MaterialExpressionRecordTextureStreamingInfo.h"
#include "Materials/MaterialExpressionOperator.h"
#include "Materials/MaterialExpressionAggregate.h"
#include "EditorSupportDelegates.h"
#if WITH_EDITOR
#include "Misc/DataValidation.h"
#include "Misc/TransactionObjectEvent.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Widgets/Notifications/SNotificationList.h"
#include "Serialization/ShaderKeyGenerator.h"
#include "SubstrateMaterial.h"
#include "PostProcess/PostProcessMaterialInputs.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphPin.h"
#include "EdGraph/EdGraphSchema.h"
#include "Editor/IEditorMiscProvider.h"
#include "Editor/IEditorMaterialGraphProvider.h"
#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/MaterialExternalCodeRegistry.h"
#include "Materials/MaterialFunctionInterfaceUtils.h"
#else
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialParameterCollection.h"
#endif //WITH_EDITOR
#include "Materials/MaterialInstanceConstant.h"
#include "Curves/CurveLinearColorAtlas.h"
#include "Curves/CurveLinearColor.h"
#include "Curves/ColorRampPresets.h"
#include "MaterialExpressionSettings.h"
#include "UObject/ObjectEditorOptionalSupport.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

#define SWAP_REFERENCE_TO( ExpressionInput, ToBeRemovedExpression, ToReplaceWithExpression )	\
if( ExpressionInput.Expression == ToBeRemovedExpression )										\
{																								\
	ExpressionInput.Expression = ToReplaceWithExpression;										\
}

#if WITH_EDITOR
static const TCHAR* CPD_UI_ErrorMessage = TEXT("Custom Primitive Data can't be used with the UI material domain.");

static void ThrowSubstrateUnsupportedSwitchNodeError(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, const FString& NodeClassName)
{
	SubstrateTranslatorData.Errorf(FString::Printf(TEXT("%s nodes do not support flowing Substrate data.\nThis is because the Substrate tree representing material topology must be known at translation time.\nBut this node uses branching with usage known at compilation time using #define or at runtime using dynamic branching."), *NodeClassName));
}

/**
 * Helper function that wraps the supplied texture coordinates in the necessary math to transform them for external textures
 *
 * @param Compiler                The compiler to add code to
 * @param TexCoordCodeIndex       Index to the code chunk that supplies the vanilla texture coordinates
 * @param TextureReferenceIndex   Index of the texture within the material (used to access the external texture transform at runtime)
 * @param ParameterName           (Optional) Parameter name of the texture parameter that's assigned to the sample (used to access the external texture transform at runtime)
 * @return Index to a new code chunk that supplies the transformed UV coordinates
 */
int32 CompileExternalTextureCoordinates(FMaterialCompiler* Compiler, const int32 TexCoordCodeIndex, const int32 TextureReferenceIndex, const TOptional<FName> ParameterName = TOptional<FName>())
{
	if (TexCoordCodeIndex == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	const int32 ScaleRotationCode = Compiler->ExternalTextureCoordinateScaleRotation(TextureReferenceIndex, ParameterName);
	const int32 OffsetCode = Compiler->ExternalTextureCoordinateOffset(TextureReferenceIndex, ParameterName);

	return Compiler->RotateScaleOffsetTexCoords(TexCoordCodeIndex, ScaleRotationCode, OffsetCode);
}

/**
 * Compile a texture sample taking into consideration external textures (which may use different sampling code in the shader on some platforms)
 *
 * @param Compiler                The compiler to add code to
 * @param Texture                 UTexture pointer used for the compiler
 * @param TexCoordCodeIndex       Index to the code chunk that supplies the vanilla texture coordinates
 * @param SamplerType             The type of sampler that is to be used
 * @param ParameterName           (Optional) Parameter name of the texture parameter that's assigned to the sample
 * @param MipValue0Index          (Optional) Mip value (0) code index when mips are being used
 * @param MipValue1Index          (Optional) Mip value (1) code index when mips are being used
 * @param MipValueMode            (Optional) Texture MIP value mode
 * @param SamplerSource           (Optional) Sampler source override
 * @return Index to a new code chunk that samples the texture
 */
ENGINE_API int32 CompileTextureSample(
	FMaterialCompiler* Compiler,
	UTexture* Texture,
	int32 TexCoordCodeIndex,
	const EMaterialSamplerType SamplerType,
	const TOptional<FName> ParameterName = TOptional<FName>(),
	const int32 MipValue0Index=INDEX_NONE,
	const int32 MipValue1Index=INDEX_NONE,
	const ETextureMipValueMode MipValueMode=TMVM_None,
	const ESamplerSourceMode SamplerSource=SSM_FromTextureAsset,
	const bool AutomaticViewMipBias=false,
	const ETextureGatherMode GatherMode=TGM_None
	)
{
	int32 TextureReferenceIndex = INDEX_NONE;
	int32 TextureCodeIndex = INDEX_NONE;
	if (SamplerType == SAMPLERTYPE_External)
	{
		// External sampler, so generate the necessary external uniform expression based on whether we're using a parameter name or not
		TextureCodeIndex = ParameterName.IsSet() ? Compiler->ExternalTextureParameter(ParameterName.GetValue(), Texture, TextureReferenceIndex) : Compiler->ExternalTexture(Texture, TextureReferenceIndex);

		// External textures need an extra transform applied to the UV coordinates
		TexCoordCodeIndex = CompileExternalTextureCoordinates(Compiler, TexCoordCodeIndex, TextureReferenceIndex, ParameterName);
	}
	else
	{
		TextureCodeIndex = ParameterName.IsSet() ? Compiler->TextureParameter(ParameterName.GetValue(), Texture, TextureReferenceIndex, SamplerType, SamplerSource) : Compiler->Texture(Texture, TextureReferenceIndex, SamplerType, SamplerSource, MipValueMode);
	}

	return Compiler->TextureSample(
					TextureCodeIndex,
					TexCoordCodeIndex,
					SamplerType,
					MipValue0Index,
					MipValue1Index,
					MipValueMode,
					SamplerSource,
					GatherMode,
					TextureReferenceIndex,
					AutomaticViewMipBias);
}

/**
 * Compile a select "blend" between ShadingModels
 *
 * @param Compiler				The compiler to add code to
 * @param A						Select A if Alpha is less than 0.5f
 * @param B						Select B if Alpha is greater or equal to 0.5f
 * @param Alpha					Bland factor [0..1]
 * @return						Index to a new code chunk
 */
int32 CompileShadingModelBlendFunction(FMaterialCompiler* Compiler, const int32 A, const int32 B, const int32 Alpha)
{
	if (A == INDEX_NONE || B == INDEX_NONE || Alpha == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	const int32 MidPoint = Compiler->Constant(0.5f);

	return Compiler->If(Alpha, MidPoint, B, INDEX_NONE, A, INDEX_NONE);
}
#endif // WITH_EDITOR

int32 CompileSubstrateBlendFunction(FMaterialCompiler* Compiler, const int32 A, const int32 B, const int32 Alpha)
{
	return INDEX_NONE;
}

#if WITH_EDITOR
/**
 * Makes Outputs hold NewOutputs. An array that already holds them is not written at all, so a getter that derives its
 * outputs on every call does not disturb other readers of an expression whose outputs are current.
 */
static void SetExpressionOutputs(TArray<FExpressionOutput>& Outputs, TConstArrayView<FExpressionOutput> NewOutputs)
{
	if (!Algo::Compare(Outputs, NewOutputs, &UE::Materials::IsSameExpressionOutput))
	{
		Outputs.Reset(NewOutputs.Num());
		Outputs.Append(NewOutputs);
	}
}

#endif // WITH_EDITOR

#if WITH_EDITOR

// A non public function to know if a material is a preview material that needs to be unlit.
// This is required for instance when previewing a material function using the UI domain. It needs unlit to fetch the right data and Substrate also uses unlit behind the scene to display that domain.
// Also this is used to maintain the correct MaterialDomain since Substrate can convert that otherwise in RebuildShadingModelField. 
// When in fact we must keep that for the ExpressionPreviewMaterial created from MaterialEditor.cpp for MAterialFunction asset preview for instance.
bool IsPreviewUnlitMaterial(const UMaterial* InMaterial)
{
	IEditorMiscProvider* MiscProvider = GetEditorMiscProvider();
	return InMaterial && InMaterial->MaterialDomain != MD_Surface && InMaterial->bIsPreviewMaterial && MiscProvider && MiscProvider->IsPreviewMaterial(InMaterial);
}

void UE::MaterialBuild::ConnectExpressionToPreviewMaterial(UMaterialExpression* Expression, UMaterial* InMaterial, int32 OutputIndex, TOptional<EMaterialShadingModel> ShadingModelOverride)
{
	// This is used when a node is right clicked and "Start previewing node" is used.
	if (InMaterial && OutputIndex >= 0 && OutputIndex < Expression->Outputs.Num())
	{
		if (Substrate::IsSubstrateEnabled())
		{
			if (Expression->IsResultSubstrateMaterial(0, {}))
			{
				if (IsPreviewUnlitMaterial(InMaterial))
				{
					InMaterial->SetShadingModel(MSM_Unlit);
				}
				else
				{
					InMaterial->SetShadingModel(MSM_DefaultLit);
				}
				InMaterial->bUseMaterialAttributes = false;
				FExpressionInput* MaterialInput = InMaterial->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_FrontMaterial);
				check(MaterialInput);
				Expression->ConnectExpression(MaterialInput, OutputIndex);
			}
			else if (Expression->IsResultMaterialAttributes(0, {}))
			{
				// Propagate material attributes to MaterialAttributes input
				if (!InMaterial->IsShadingModelFromMaterialExpression())
				{
					// Only set DefaultLit if we are not using the special FromMaterialExpression already as this is forbidden by SetShadingModel and Substrate deal with that case.
					InMaterial->SetShadingModel(MSM_DefaultLit);
					InMaterial->bUseMaterialAttributes = false;
				}
				else
				{
					InMaterial->bUseMaterialAttributes = true;
				}
				FExpressionInput* MaterialInput = InMaterial->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_MaterialAttributes);
				check(MaterialInput);
				Expression->ConnectExpression( MaterialInput, OutputIndex );

				// Converte material input into Substrate data
				UMaterialExpressionSubstrateConvertMaterialAttributes* ConvertAttributeNode = NewObject<UMaterialExpressionSubstrateConvertMaterialAttributes>(Expression);
				ConvertAttributeNode->Material = InMaterial;
				ConvertAttributeNode->MaterialAttributes.Connect(OutputIndex, Expression);
				if (IsPreviewUnlitMaterial(InMaterial))
				{
					ConvertAttributeNode->ShadingModelOverride = MSM_Unlit;
				}
				else
				{
					ConvertAttributeNode->ShadingModelOverride = ShadingModelOverride.Get(MSM_DefaultLit);
				}

				// Connect substrate data into material FrontMaterial input
				if (UMaterialEditorOnlyData* MaterialEditorOnlyData = InMaterial->GetEditorOnlyData())
				{
					MaterialEditorOnlyData->FrontMaterial.Connect(0, ConvertAttributeNode);
				}
			}
			else if (ShadingModelOverride.IsSet() && *ShadingModelOverride != MSM_Unlit && !IsPreviewUnlitMaterial(InMaterial))
			{
				if (!InMaterial->IsShadingModelFromMaterialExpression())
				{
					InMaterial->SetShadingModel(*ShadingModelOverride);
				}
				InMaterial->bUseMaterialAttributes = false;

				// Show the value as emissive on a default surface lit with the requested shading model.
				UMaterialExpressionSubstrateShadingModels* ShadingModelsNode = NewObject<UMaterialExpressionSubstrateShadingModels>(Expression);
				ShadingModelsNode->ShadingModelOverride = *ShadingModelOverride;
				ShadingModelsNode->EmissiveColor.Connect(OutputIndex, Expression);

				FExpressionInput* MaterialInput = InMaterial->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_FrontMaterial);
				check(MaterialInput);
				MaterialInput->Connect(0, ShadingModelsNode);
			}
			else
			{
				InMaterial->SetShadingModel(MSM_Unlit);
				UMaterialExpressionSubstrateUnlitBSDF* UnlitBSDF = NewObject<UMaterialExpressionSubstrateUnlitBSDF>(Expression);
				UnlitBSDF->EmissiveColor.Connect(OutputIndex, Expression);

				FExpressionInput* MaterialInput = InMaterial->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_FrontMaterial);
				check(MaterialInput);
				MaterialInput->Connect(0, UnlitBSDF);
			}
		}
		else if(Expression->IsResultMaterialAttributes(0, {}))
		{
			InMaterial->SetShadingModel(ShadingModelOverride.Get(MSM_DefaultLit));
			InMaterial->bUseMaterialAttributes = true;
			FExpressionInput* MaterialInput = InMaterial->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_MaterialAttributes);
			check(MaterialInput);
			Expression->ConnectExpression( MaterialInput, OutputIndex );
		}
		else
		{
			InMaterial->SetShadingModel(ShadingModelOverride.Get(MSM_Unlit));
			InMaterial->bUseMaterialAttributes = false;

			// Connect the selected expression to the emissive node of the expression preview material.  The emissive material is not affected by light which is why its a good choice.
			FExpressionInput* MaterialInput = InMaterial->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(MP_EmissiveColor);
			check(MaterialInput);
			Expression->ConnectExpression( MaterialInput, OutputIndex );
		}
	}
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionTextureSampleTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSample& Sample = GetOwner();
	UMaterialExpression* InputExpression = Sample.TextureObject.GetTracedInput().Expression;

	if (Sample.Texture || InputExpression) // We deal with reroute textures later on in this function..
	{
		int32 TextureReferenceIndex = INDEX_NONE;
		int32 TextureCodeIndex = INDEX_NONE;

		bool bDoAutomaticViewMipBias = Sample.AutomaticViewMipBias;
		if (Sample.AutomaticViewMipBiasValue.GetTracedInput().Expression)
		{
			bool bSucceeded;
			bool bValue = Compiler->GetStaticBoolValue(Sample.AutomaticViewMipBiasValue.Compile(Compiler), bSucceeded);

			if (bSucceeded)
			{
				bDoAutomaticViewMipBias = bValue;
			}
		}

		if (InputExpression)
		{
			TextureCodeIndex = Sample.TextureObject.Compile(Compiler);
		}
		else if (Sample.SamplerType == SAMPLERTYPE_External)
		{
			TextureCodeIndex = Compiler->ExternalTexture(Sample.Texture, TextureReferenceIndex);
		}
		else
		{
			TextureCodeIndex = Compiler->Texture(Sample.Texture, TextureReferenceIndex, Sample.SamplerType, Sample.SamplerSource, Sample.MipValueMode);
		}

		if (TextureCodeIndex == INDEX_NONE)
		{
			// Can't continue without a texture to sample
			return INDEX_NONE;
		}

		EMaterialValueType TextureType = Compiler->GetParameterType(TextureCodeIndex);

		auto CheckForMissingUVWInput = [&Sample, Compiler, TextureType](int32 ExpressionInput) -> TOptional<int32>
		{
			const EMaterialValueType TypesToCheck = EMaterialValueType(MCT_TextureCube | MCT_VolumeTexture | MCT_Texture2DArray | MCT_TextureCubeArray);
			if (ExpressionInput != INDEX_NONE && (TextureType & TypesToCheck) != 0 && !Sample.Coordinates.GetTracedInput().Expression)
			{
				if (TextureType == MCT_TextureCube)
				{
					return UE::Materials::CompilerError(Sample, Compiler, TEXT("UVW input required for cubemap sample"));
				}
				else if (TextureType == MCT_VolumeTexture)
				{
					return UE::Materials::CompilerError(Sample, Compiler, TEXT("UVW input required for volume sample"));
				}
				else if (TextureType == MCT_Texture2DArray)
				{
					return UE::Materials::CompilerError(Sample, Compiler, TEXT("UVW input required for texturearray sample"));
				}
				else if (TextureType == MCT_TextureCubeArray)
				{
					return UE::Materials::CompilerError(Sample, Compiler, TEXT("UVWX input required for texturecubearray sample"));
				}
			}

			return TOptional<int32>();
		};

		auto GetCoordinateIndex = [&Sample, Compiler](int32 ExpressionInput, EMaterialSamplerType EffectiveSamplerType, const TOptional<FName>& EffectiveParameterName)
		{
			int32 CoordinateIndex = Sample.Coordinates.GetTracedInput().Expression ? Sample.Coordinates.Compile(Compiler) : Compiler->TextureCoordinate(Sample.ConstCoordinate, false, false);

			// If the sampler type is an external texture, we have might have a scale/bias to apply to the UV coordinates.
			// Generate that code for the TextureReferenceIndex here so we compile it using the correct texture based on possible reroute textures above
			if (EffectiveSamplerType == SAMPLERTYPE_External)
			{
				CoordinateIndex = CompileExternalTextureCoordinates(Compiler, CoordinateIndex, ExpressionInput, EffectiveParameterName);
			}

			return CoordinateIndex;
		};

		if ((TextureType & MCT_TextureCollection) != 0 && Sample.SamplerSource == SSM_FromTextureAsset)
		{
			return UE::Materials::CompilerError(Sample, Compiler, TEXT("Texture Collections do not provide a sampler, please choose something other than 'From texture asset'"));
		}

		if (TextureType & (MCT_TextureCollection | MCT_TextureMeshPaint))
		{
			// There's no UTexture object to get here

			if (TOptional<int32> MissingError = CheckForMissingUVWInput(TextureCodeIndex))
			{
				return *MissingError;
			}

			const int32 CoordinateIndex = GetCoordinateIndex(TextureReferenceIndex, Sample.SamplerType, {});

			return Compiler->TextureSample(
				TextureCodeIndex,
				CoordinateIndex,
				Sample.SamplerType,
				CompileMipValue0(Compiler),
				CompileMipValue1(Compiler),
				Sample.MipValueMode,
				Sample.SamplerSource,
				Sample.GatherMode,
				TextureReferenceIndex,
				bDoAutomaticViewMipBias);
		}

		UTexture* EffectiveTexture = Sample.Texture;
		EMaterialSamplerType EffectiveSamplerType = Sample.SamplerType;
		TOptional<FName> EffectiveParameterName;
		if (InputExpression)
		{
			if (!Compiler->GetTextureForExpression(TextureCodeIndex, TextureReferenceIndex, EffectiveSamplerType, EffectiveParameterName))
			{
				return UE::Materials::CompilerError(Sample, Compiler, TEXT("Tex input requires a texture value"));
			}
			if (TextureReferenceIndex != INDEX_NONE)
			{
				EffectiveTexture = Cast<UTexture>(Compiler->GetReferencedTexture(TextureReferenceIndex));
			}
		}

		FString SamplerTypeError;
		if (EffectiveTexture && MaterialExpressionUtils::VerifySamplerType(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform(), EffectiveTexture, EffectiveSamplerType, SamplerTypeError))
		{
			if (TOptional<int32> MissingError = CheckForMissingUVWInput(TextureCodeIndex))
			{
				return *MissingError;
			}

			const int32 CoordinateIndex = GetCoordinateIndex(TextureReferenceIndex, EffectiveSamplerType, EffectiveParameterName);

			return Compiler->TextureSample(
				TextureCodeIndex,
				CoordinateIndex,
				EffectiveSamplerType,
				CompileMipValue0(Compiler),
				CompileMipValue1(Compiler),
				Sample.MipValueMode,
				Sample.SamplerSource,
				Sample.GatherMode,
				TextureReferenceIndex,
				bDoAutomaticViewMipBias);
		}
		else
		{
			// TextureObject.Expression is responsible for generating the error message, since it had a nullptr texture value
			return Compiler->Errorf(TEXT("%s"), *SamplerTypeError);
		}
	}
	else
	{
		return UE::Materials::CompilerError(Sample, Compiler, TEXT("Missing input texture"));
	}
}

int32 FMaterialExpressionTextureSampleTranslation::CompileMipValue0(FMaterialCompiler* Compiler)
{
	UMaterialExpressionTextureSample& Sample = GetOwner();
	if (Sample.MipValueMode == TMVM_Derivative)
	{
		if (Sample.CoordinatesDX.GetTracedInput().IsConnected())
		{
			return Sample.CoordinatesDX.Compile(Compiler);
		}
	}
	else if (Sample.MipValue.GetTracedInput().IsConnected())
	{
		return Sample.MipValue.Compile(Compiler);
	}
	else
	{
		return Compiler->Constant(Sample.ConstMipValue);
	}

	return INDEX_NONE;
}

int32 FMaterialExpressionTextureSampleTranslation::CompileMipValue1(FMaterialCompiler* Compiler)
{
	UMaterialExpressionTextureSample& Sample = GetOwner();
	if (Sample.MipValueMode == TMVM_Derivative && Sample.CoordinatesDY.GetTracedInput().IsConnected())
	{
		return Sample.CoordinatesDY.Compile(Compiler);
	}

	return INDEX_NONE;
}

int32 FMaterialExpressionRuntimeVirtualTextureOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRuntimeVirtualTextureOutput& Output = GetOwner();
	int32 Result = INDEX_NONE;
	uint8 OutputAttributeMask = 0;

	Compiler->PushRuntimeVirtualTextureOutput();
	{
		int32 CodeInput = INDEX_NONE;

		// Order of outputs generates function names GetVirtualTextureOutput{index}
		// These must match the function names called in VirtualTextureMaterial.usf
		if (OutputIndex == 0)
		{
			CodeInput = Output.BaseColor.IsConnected() ? Output.BaseColor.Compile(Compiler) : Compiler->Constant3(0.f, 0.f, 0.f);
			OutputAttributeMask |= Output.BaseColor.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::BaseColor) : 0;
		}
		else if (OutputIndex == 1)
		{
			CodeInput = Output.Specular.IsConnected() ? Output.Specular.Compile(Compiler) : Compiler->Constant(0.5f);
			OutputAttributeMask |= Output.Specular.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::Specular) : 0;
		}
		else if (OutputIndex == 2)
		{
			CodeInput = Output.Roughness.IsConnected() ? Output.Roughness.Compile(Compiler) : Compiler->Constant(0.5f);
			OutputAttributeMask |= Output.Roughness.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::Roughness) : 0;
		}
		else if (OutputIndex == 3)
		{
			CodeInput = Output.Normal.IsConnected() ? Output.Normal.Compile(Compiler) : Compiler->Constant3(0.f, 0.f, 1.f);
			OutputAttributeMask |= Output.Normal.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::Normal) : 0;
		}
		else if (OutputIndex == 4)
		{
			CodeInput = Output.WorldHeight.IsConnected() ? Output.WorldHeight.Compile(Compiler) : Compiler->Constant(0.f);
			OutputAttributeMask |= Output.WorldHeight.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::WorldHeight) : 0;
		}
		else if (OutputIndex == 5)
		{
			CodeInput = Output.Opacity.IsConnected() ? Output.Opacity.Compile(Compiler) : Compiler->Constant(1.f);
		}
		else if (OutputIndex == 6)
		{
			CodeInput = Output.Mask.IsConnected() ? Output.Mask.Compile(Compiler) : Compiler->Constant(1.f);
			OutputAttributeMask |= Output.Mask.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::Mask) : 0;
		}
		else if (OutputIndex == 7)
		{
			CodeInput = Output.Displacement.IsConnected() ? Output.Displacement.Compile(Compiler) : Compiler->Constant(0.f);
			OutputAttributeMask |= Output.Displacement.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::Displacement) : 0;
		}
		else if (OutputIndex == 8)
		{
			CodeInput = Output.Mask4.IsConnected() ? Output.Mask4.Compile(Compiler) : Compiler->Constant4(0.f, 0.f, 0.f, 0.f);
			OutputAttributeMask |= Output.Mask4.IsConnected() ? (1 << (uint8)ERuntimeVirtualTextureAttributeType::Mask4) : 0;
		}

		Result = Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
	}
	Compiler->PopRuntimeVirtualTextureOutput(OutputAttributeMask);

	return Result;
}

UMaterialExpressionRuntimeVirtualTextureSample::UMaterialExpressionRuntimeVirtualTextureSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	InitOutputs();
	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
}

bool UMaterialExpressionRuntimeVirtualTextureSample::InitVirtualTextureDependentSettings()
{
	bool bChanged = false;
	if (VirtualTexture != nullptr)
	{
		bChanged |= MaterialType != VirtualTexture->GetMaterialType();
		MaterialType = VirtualTexture->GetMaterialType();
		bChanged |= bSinglePhysicalSpace != VirtualTexture->GetSinglePhysicalSpace();
		bSinglePhysicalSpace = VirtualTexture->GetSinglePhysicalSpace();
		bChanged |= bAdaptive != VirtualTexture->GetAdaptivePageTable();
		bAdaptive = VirtualTexture->GetAdaptivePageTable();
	}
	return bChanged;
}

ESamplerSourceMode UMaterialExpressionRuntimeVirtualTextureSample::GetSamplerSourceMode() const
{
	// Convert texture address mode to matching sampler source mode.
	// Would be better if ESamplerSourceMode had a Mirror enum that we could also use...
	switch (TextureAddressMode)
	{
	case RVTTA_Clamp:
		return SSM_Clamp_WorldGroupSettings;
	case RVTTA_Wrap:
		return SSM_Wrap_WorldGroupSettings;
	case RVTTA_MAX:
		break;
	}
	return SSM_Clamp_WorldGroupSettings;
}

void UMaterialExpressionRuntimeVirtualTextureSample::InitOutputs()
{
	Outputs.Reset();
	
	Outputs.Add(FExpressionOutput(TEXT("BaseColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Specular")));
	Outputs.Add(FExpressionOutput(TEXT("Roughness")));
	Outputs.Add(FExpressionOutput(TEXT("Normal")));
	Outputs.Add(FExpressionOutput(TEXT("WorldHeight")));
	Outputs.Add(FExpressionOutput(TEXT("Mask")));
	Outputs.Add(FExpressionOutput(TEXT("Displacement")));
	Outputs.Add(FExpressionOutput(TEXT("Mask4")));
}

UObject* UMaterialExpressionRuntimeVirtualTextureSample::GetReferencedTexture() const
{
	return VirtualTexture; 
}

FExpressionInput* UMaterialExpressionRuntimeVirtualTextureSample::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: 
		return &Coordinates;
	case 1: 
		return &WorldPosition;
	case 2:
		if (MipValueMode == RVTMVM_MipLevel || MipValueMode == RVTMVM_MipBias)
		{
			return &MipValue;
		}
		else if (MipValueMode == RVTMVM_DerivativeUV || MipValueMode == RVTMVM_DerivativeWorld)
		{
			return &DDX;
		}
		break;
	case 3:
		if (MipValueMode == RVTMVM_DerivativeUV || MipValueMode == RVTMVM_DerivativeWorld)
		{
			return &DDY;
		}
		break;
	}

	return nullptr;
}

FName UMaterialExpressionRuntimeVirtualTextureSample::GetInputName(int32 InputIndex) const
{
	switch (InputIndex)
	{
	case 1:
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	case 2:
		if (MipValueMode == RVTMVM_MipLevel)
		{
			return TEXT("Mip Level");
		}
		if (MipValueMode == RVTMVM_MipBias)
		{
			return TEXT("Mip Bias");
		}
		else if (MipValueMode == RVTMVM_DerivativeUV)
		{
			return TEXT("DDX (UV)");
		}
		else if (MipValueMode == RVTMVM_DerivativeWorld)
		{
			return TEXT("DDX (World)");
		}
		break;
	case 3:
		if (MipValueMode == RVTMVM_DerivativeUV)
		{
			return TEXT("DDY (UV)");
		}
		else if (MipValueMode == RVTMVM_DerivativeWorld)
		{
			return TEXT("DDY (World)");
		}
		break;
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionRuntimeVirtualTextureSample::PostLoad()
{
	Super::PostLoad();

	InitOutputs();
}

bool UMaterialExpressionRuntimeVirtualTextureSample::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		const FString PropertyName = InProperty->GetName();

		if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(UMaterialExpressionRuntimeVirtualTextureSample, bEnableFeedback))
		{
			// We can support disabling feedback for MipLevel mode.
			// We could allow for other modes too, but it's not a good idea to freely expose this option since it makes it easy could break things by accicent.
			// Instead the user has to explicitly set the mip level mode before disabling feedback.
			bIsEditable &= MipValueMode == RVTMVM_MipLevel;
		}
	}
	return bIsEditable;
}

void UMaterialExpressionRuntimeVirtualTextureSample::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Update MaterialType setting to match VirtualTexture
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, VirtualTexture))
	{
		if (VirtualTexture != nullptr)
		{
			InitVirtualTextureDependentSettings();
			FEditorSupportDelegates::ForcePropertyWindowRebuild.Broadcast(this);
		}
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType) || PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MipValueMode))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

bool UMaterialExpressionRuntimeVirtualTextureSample::IsParameter() const
{
	return HasAParameterName() && GetParameterName().IsValid() && !GetParameterName().IsNone();
}

bool UMaterialExpressionRuntimeVirtualTextureSample::ValidateVirtualTextureParameters(FString& OutError, bool& bOutIsVirtualTextureValid) const
{
	bOutIsVirtualTextureValid = VirtualTexture != nullptr;
	if (!bOutIsVirtualTextureValid)
	{
		if (IsParameter())
		{
			OutError = TEXT("Missing input Virtual Texture");
			return false;
		}
	}
	else if (VirtualTexture->GetMaterialType() != MaterialType)
	{
		UEnum const* Enum = StaticEnum<ERuntimeVirtualTextureMaterialType>();
		FString MaterialTypeDisplayName = Enum->GetDisplayNameTextByValue((int64)MaterialType).ToString();
		FString TextureTypeDisplayName = Enum->GetDisplayNameTextByValue((int64)VirtualTexture->GetMaterialType()).ToString();

		OutError = FString::Printf(TEXT("Material type is '%s', should be '%s' to match %s"),
			*MaterialTypeDisplayName,
			*TextureTypeDisplayName,
			*VirtualTexture->GetName());

		bOutIsVirtualTextureValid = false;
	}
	else if (VirtualTexture->GetSinglePhysicalSpace() != bSinglePhysicalSpace)
	{
		OutError = FString::Printf(TEXT("Page table packing is '%d', should be '%d' to match %s"),
			bSinglePhysicalSpace ? 1 : 0,
			VirtualTexture->GetSinglePhysicalSpace() ? 1 : 0,
			*VirtualTexture->GetName());

		bOutIsVirtualTextureValid = false;
	}
	else if ((VirtualTexture->GetAdaptivePageTable()) != bAdaptive)
	{
		OutError = FString::Printf(TEXT("Adaptive page table is '%d', should be '%d' to match %s"),
			bAdaptive ? 1 : 0,
			VirtualTexture->GetAdaptivePageTable() ? 1 : 0,
			*VirtualTexture->GetName());

		bOutIsVirtualTextureValid = false;
	}

	return true;
}

bool UMaterialExpressionRuntimeVirtualTextureSample::GetRVTUnpackProperties(int32 OutputIndex, bool bIsVirtualTextureValid, FRuntimeVirtualTextureUnpackProperties& Output) const
{
	return MaterialExpressionUtils::GetRuntimeVirtualTextureUnpackProperties(MaterialType, OutputIndex, bIsVirtualTextureValid, Output);
}

int32 UMaterialExpressionRuntimeVirtualTextureSample::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// Is this a valid UMaterialExpressionRuntimeVirtualTextureSampleParameter?
	const bool bIsParameter = IsParameter();

	// Check validity of current virtual texture
	FString TextureValidityError;
	bool bIsVirtualTextureValid = false;
	if (!ValidateVirtualTextureParameters(TextureValidityError, bIsVirtualTextureValid))
	{
		Compiler->Error(*TextureValidityError);
		return INDEX_NONE;
	}
	else if (!TextureValidityError.IsEmpty())
	{
		Compiler->Error(*TextureValidityError);
	}

	// Calculate the virtual texture layer and sampling/unpacking functions for this output
	// Fallback to a sensible default value if the output isn't valid for the bound virtual texture
	FRuntimeVirtualTextureUnpackProperties UnpackProperties;
	if (!GetRVTUnpackProperties(OutputIndex, bIsVirtualTextureValid, UnpackProperties))
	{
		return INDEX_NONE;
	}

	if (!UnpackProperties.ConstantVector.IsEmpty())
	{
		switch (UnpackProperties.ConstantVector.Num())
		{
		case 1:
			return Compiler->Constant(UnpackProperties.ConstantVector[0]);
		case 3:
			return Compiler->Constant3(UnpackProperties.ConstantVector[0], UnpackProperties.ConstantVector[1], UnpackProperties.ConstantVector[2]);
		case 4:
			return Compiler->Constant4(UnpackProperties.ConstantVector[0], UnpackProperties.ConstantVector[1], UnpackProperties.ConstantVector[2], UnpackProperties.ConstantVector[3]);
		default:
			checkNoEntry();
		}
	}
	
	const uint32 UnpackTarget = UnpackProperties.UnpackTarget;
	const uint32 UnpackMask = UnpackProperties.UnpackMask;
	const EVirtualTextureUnpackType UnpackType = UnpackProperties.UnpackType;

	// Compile the texture object references
	const int32 TextureLayerCount = URuntimeVirtualTexture::GetLayerCount(MaterialType);
	check(TextureLayerCount <= RuntimeVirtualTexture::MaxTextureLayers);

	int32 TextureCodeIndex[RuntimeVirtualTexture::MaxTextureLayers] = { INDEX_NONE };
	int32 TextureReferenceIndex[RuntimeVirtualTexture::MaxTextureLayers] = { INDEX_NONE };
	for (int32 TexureLayerIndex = 0; TexureLayerIndex < TextureLayerCount; TexureLayerIndex++)
	{
		const int32 PageTableLayerIndex = bSinglePhysicalSpace ? 0 : TexureLayerIndex;

		if (bIsParameter)
		{
			TextureCodeIndex[TexureLayerIndex] = Compiler->VirtualTextureParameter(GetParameterName(), VirtualTexture, TexureLayerIndex, PageTableLayerIndex, TextureReferenceIndex[TexureLayerIndex], SAMPLERTYPE_VirtualMasks);
		}
		else
		{
			TextureCodeIndex[TexureLayerIndex] = Compiler->VirtualTexture(VirtualTexture, TexureLayerIndex, PageTableLayerIndex, TextureReferenceIndex[TexureLayerIndex], SAMPLERTYPE_VirtualMasks);
		}
	}

	// Compile the runtime virtual texture uniforms
	int32 Uniforms[ERuntimeVirtualTextureShaderUniform_Count];
	for (int32 UniformIndex = 0; UniformIndex < ERuntimeVirtualTextureShaderUniform_Count; ++UniformIndex)
	{
		const UE::Shader::EValueType Type = MaterialExpressionUtils::GetRuntimeVirtualTextureUniformType(UniformIndex);
		if (bIsParameter)
		{
			Uniforms[UniformIndex] = Compiler->VirtualTextureUniform(GetParameterName(), TextureReferenceIndex[0], UniformIndex, Type);
		}
		else
		{
			Uniforms[UniformIndex] = Compiler->VirtualTextureUniform(TextureReferenceIndex[0], UniformIndex, Type);
		}
	}

	// Compile the coordinates
	// We use the virtual texture world space transform by default
	int32 CoordinateIndex = INDEX_NONE;

	if (Coordinates.GetTracedInput().Expression != nullptr && WorldPosition.GetTracedInput().Expression != nullptr)
	{
		Compiler->Errorf(TEXT("Only one of 'Coordinates' and 'WorldPosition' can be used"));
	}

	if (Coordinates.GetTracedInput().Expression != nullptr)
	{
		CoordinateIndex = Coordinates.Compile(Compiler);
	}
	else
	{
		int32 WorldPositionIndex = INDEX_NONE;
		if (WorldPosition.GetTracedInput().Expression != nullptr)
		{
			WorldPositionIndex = WorldPosition.Compile(Compiler);
		}
		else
		{
			WorldPositionIndex = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
			ensure(WorldPositionIndex != INDEX_NONE);
		}
		
		if (WorldPositionIndex != INDEX_NONE)
		{
			if (WorldPositionOriginType == EPositionOrigin::Absolute)
			{
				const int32 P0 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform0];
				const int32 P1 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1];
				const int32 P2 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2];
				CoordinateIndex = Compiler->VirtualTextureWorldToUV(WorldPositionIndex, P0, P1, P2, EPositionOrigin::Absolute);
			}
			else if (WorldPositionOriginType == EPositionOrigin::CameraRelative)
			{
				//TODO: optimize by calculating translated world to VT directly.
				//This requires some more work as the transform is currently fed in through a preshader variable, which is cached.
				const int32 AbsWorldPosIndex = Compiler->TransformPosition(EMaterialCommonBasis::MCB_TranslatedWorld, EMaterialCommonBasis::MCB_World, WorldPositionIndex);

				const int32 P0 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform0];
				const int32 P1 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1];
				const int32 P2 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2];
				CoordinateIndex = Compiler->VirtualTextureWorldToUV(AbsWorldPosIndex, P0, P1, P2, EPositionOrigin::Absolute);
			}
			else
			{
				checkNoEntry();
			}
		}
	}
	
	// Compile the mip level for the current mip value mode
	ETextureMipValueMode TextureMipLevelMode = TMVM_None;
	int32 MipValue0Index = INDEX_NONE;
	int32 MipValue1Index = INDEX_NONE;
	const bool bMipValueExpressionValid = MipValue.GetTracedInput().Expression != nullptr;
	if (MipValueMode == RVTMVM_MipLevel)
	{
		TextureMipLevelMode = TMVM_MipLevel;
		MipValue0Index = bMipValueExpressionValid ? MipValue.Compile(Compiler) : Compiler->Constant(0);
	}
	else if (MipValueMode == RVTMVM_MipBias)
	{
		TextureMipLevelMode = TMVM_MipBias;
		MipValue0Index = bMipValueExpressionValid ? MipValue.Compile(Compiler) : Compiler->Constant(0);
	}
	else if (MipValueMode == RVTMVM_DerivativeUV || MipValueMode == RVTMVM_DerivativeWorld)
	{
		if (DDX.GetTracedInput().Expression == nullptr || DDY.GetTracedInput().Expression == nullptr)
		{
			Compiler->Errorf(TEXT("Derivative MipValueMode requires connected DDX and DDY pins."));
		}

		TextureMipLevelMode = TMVM_Derivative;
		const int32 Ddx = DDX.Compile(Compiler);
		const int32 Ddy = DDY.Compile(Compiler);

		if (MipValueMode == RVTMVM_DerivativeUV)
		{
			MipValue0Index = Ddx;
			MipValue1Index = Ddy;
		}
		else if (MipValueMode == RVTMVM_DerivativeWorld)
		{
 			const int32 UDdx = Compiler->Dot(Ddx, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1]);
 			const int32 VDdx = Compiler->Dot(Ddx, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2]);
 			MipValue0Index = Compiler->AppendVector(UDdx, VDdx);

			const int32 UDdy = Compiler->Dot(Ddy, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1]);
			const int32 VDdy = Compiler->Dot(Ddy, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2]);
			MipValue1Index = Compiler->AppendVector(UDdy, VDdy);
		}
	}
	else if (MipValueMode == RVTMVM_RecalculateDerivatives)
	{
		// Calculate derivatives from world position.
		// This is legacy/hidden, and is better implemented in the material graph using RVTMVM_DerivativeWorld.
		TextureMipLevelMode = TMVM_Derivative;
		const int32 WorldPos = Compiler->WorldPosition(WPT_CameraRelative);
		const int32 WorldPositionDdx = Compiler->DDX(WorldPos);
		const int32 UDdx = Compiler->Dot(WorldPositionDdx, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1]);
		const int32 VDdx = Compiler->Dot(WorldPositionDdx, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2]);
		MipValue0Index = Compiler->AppendVector(UDdx, VDdx);
		const int32 WorldPositionDdy = Compiler->DDY(WorldPos);
		const int32 UDdy = Compiler->Dot(WorldPositionDdy, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform1]);
		const int32 VDdy = Compiler->Dot(WorldPositionDdy, Uniforms[ERuntimeVirtualTextureShaderUniform_WorldToUVTransform2]);
		MipValue1Index = Compiler->AppendVector(UDdy, VDdy);
	}

	// We can support disabling feedback for MipLevel mode.
	const bool bForceEnableFeedback = TextureMipLevelMode != TMVM_MipLevel;

	// Compile the texture sample code
	const ESamplerSourceMode SamplerSourceMode = GetSamplerSourceMode();
	const bool bAutomaticMipViewBias = true;
	int32 SampleCodeIndex[RuntimeVirtualTexture::MaxTextureLayers] = { INDEX_NONE };
	for (int32 TexureLayerIndex = 0; TexureLayerIndex < TextureLayerCount; TexureLayerIndex++)
	{
		SampleCodeIndex[TexureLayerIndex] = Compiler->TextureSample(
			TextureCodeIndex[TexureLayerIndex],
			CoordinateIndex, 
			SAMPLERTYPE_VirtualMasks,
			MipValue0Index, MipValue1Index, TextureMipLevelMode, SamplerSourceMode, TGM_None,
			TextureReferenceIndex[TexureLayerIndex],
			bAutomaticMipViewBias, bAdaptive, (bEnableFeedback || bForceEnableFeedback));
	}

	// Compile any unpacking code
	int32 UnpackCodeIndex = INDEX_NONE;
	if (UnpackType != EVirtualTextureUnpackType::None)
	{
		int32 P0 = Uniforms[ERuntimeVirtualTextureShaderUniform_WorldHeightUnpack];
		UnpackCodeIndex = Compiler->VirtualTextureUnpack(SampleCodeIndex[0], SampleCodeIndex[1], SampleCodeIndex[2], P0, UnpackType);
	}
	else
	{
		UnpackCodeIndex = SampleCodeIndex[UnpackTarget] == INDEX_NONE ? INDEX_NONE : Compiler->ComponentMask(SampleCodeIndex[UnpackTarget], UnpackMask & 1, (UnpackMask >> 1) & 1, (UnpackMask >> 2) & 1, (UnpackMask >> 3) & 1);
	}
	return UnpackCodeIndex;
}

void UMaterialExpressionRuntimeVirtualTextureSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Runtime Virtual Texture Sample"));
}

UMaterialExpressionRuntimeVirtualTextureSampleParameter::UMaterialExpressionRuntimeVirtualTextureSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

using UE::Materials::SendPostEditChangeProperty;

bool UMaterialExpressionRuntimeVirtualTextureSampleParameter::SetParameterValue(FName InParameterName, URuntimeVirtualTexture* InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (VirtualTexture != InValue)
		{
			VirtualTexture = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, VirtualTexture));
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionRuntimeVirtualTextureSampleParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

FString UMaterialExpressionRuntimeVirtualTextureSampleParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionRuntimeVirtualTextureSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

void UMaterialExpressionRuntimeVirtualTextureSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Runtime Virtual Texture Sample Param "));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionRuntimeVirtualTextureSampleParameter::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}
#endif

#if WITH_EDITOR

int32 FMaterialExpressionRuntimeVirtualTextureReplaceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRuntimeVirtualTextureReplace& Replace = GetOwner();
	if (!Replace.Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RuntimeVirtualTextureReplace input 'Default'"));
	}

	if (!Replace.VirtualTextureOutput.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RuntimeVirtualTextureReplace input 'VirtualTextureOutput'"));
	}

	return Compiler->IsInRuntimeVirtualTextureOutput() ? Replace.VirtualTextureOutput.Compile(Compiler) : Replace.Default.Compile(Compiler);
}

#endif // WITH_EDITOR

#if WITH_EDITOR

void UMaterialExpressionRuntimeVirtualTextureCustomData::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("RuntimeVirtualTextureCustomData"));
}

#endif // WITH_EDITOR

#if WITH_EDITOR

int32 FMaterialExpressionVirtualTextureFeatureSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionVirtualTextureFeatureSwitch& VirtualTextureFeatureSwitch = GetOwner();
	if (!VirtualTextureFeatureSwitch.Yes.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing VirtualTextureFeatureSwitch input 'Yes'"));
	}

	if (!VirtualTextureFeatureSwitch.No.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing VirtualTextureFeatureSwitch input 'No'"));
	}

	if (UseVirtualTexturing(Compiler->GetShaderPlatform()))
	{
		return VirtualTextureFeatureSwitch.Yes.Compile(Compiler);
	}

	return VirtualTextureFeatureSwitch.No.Compile(Compiler);
}

UMaterialExpressionMeshPaintTextureCoordinateIndex::UMaterialExpressionMeshPaintTextureCoordinateIndex(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionMeshPaintTextureCoordinateIndex::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Mesh Paint Texture Coordinate Index"));
}

void UMaterialExpressionMeshPaintTextureCoordinateIndex::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Get the Mesh Paint Texture UV coordinate index."), 40, OutToolTip);
}

UMaterialExpressionMeshPaintTextureObject::UMaterialExpressionMeshPaintTextureObject(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

int32 FMaterialExpressionExternalCodeBaseTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const TArray<FName>& ExternalCodeIdentifiers = GetOwner().ExternalCodeIdentifiers;

	// Validate output index for given number of code identifiers
	if (ExternalCodeIdentifiers.Num() == 1)
	{
		OutputIndex = 0;
	}
	else if (OutputIndex < 0 || OutputIndex >= ExternalCodeIdentifiers.Num())
	{
		return Compiler->Errorf(TEXT("OutputIndex (%d) out of range, material expression has only %d external code entry/entries"), OutputIndex, ExternalCodeIdentifiers.Num());
	}
	
	// Find identifier in external code registry
	const FMaterialExternalCodeDeclaration* ExternalCode = MaterialExternalCodeRegistry::Get().FindExternalCode(ExternalCodeIdentifiers[OutputIndex]);
	if (!ExternalCode)
	{
		return Compiler->Errorf(TEXT("Missing external code declaration for '%s'"), *ExternalCodeIdentifiers[OutputIndex].ToString());
	}

	return Compiler->ExternalCode(*ExternalCode);
}

#endif

#if WITH_EDITOR

void UMaterialExpressionMeshPaintTextureObject::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Mesh Paint Texture Object"));
}

void UMaterialExpressionMeshPaintTextureObject::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Super::AnalyzeCachedData(Analysis);
	Analysis.GetData().bHasMeshPaintTexture = true;
}

void UMaterialExpressionMeshPaintTextureObject::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Get the Mesh Paint Texture object for feeding to a Texture Sample node."), 40, OutToolTip);
}

EMaterialValueType UMaterialExpressionMeshPaintTextureObject::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Texture2D;
}

UMaterialExpressionMeshPaintTextureReplace::UMaterialExpressionMeshPaintTextureReplace(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionMeshPaintTextureReplace::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Mesh Paint Texture Replace"));
}

void UMaterialExpressionMeshPaintTextureReplace::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Switch between inputs according to whether there is a valid Mesh Paint Texture available to sample."), 40, OutToolTip);
}

int32 UMaterialExpressionMeshPaintTextureReplace::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Default"));
	}
	else if (!MeshPaintTexture.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input MeshPaintTexture"));
	}
	else
	{
		const int32 Arg1 = Default.Compile(Compiler);
		const int32 Arg2 = MeshPaintTexture.Compile(Compiler);
		return Compiler->MeshPaintTextureReplace(Arg1, Arg2);
	}
}

//
//  UMaterialExpressionTextureSampleParameter
//
int32 FMaterialExpressionTextureSampleParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSampleParameter& Parameter = GetOwner();

	FString ErrorMessage;
	if (!Parameter.TextureIsValid(Parameter.Texture, ErrorMessage))
	{
		return UE::Materials::CompilerError(Parameter, Compiler, *ErrorMessage);
	}

	FString SamplerTypeError;
	if (!MaterialExpressionUtils::VerifySamplerType(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform(), Parameter.Texture, Parameter.SamplerType, SamplerTypeError))
	{
		return Compiler->Errorf(TEXT("%s"), *SamplerTypeError);
	}

	if (!Parameter.ParameterName.IsValid() || Parameter.ParameterName.IsNone())
	{
		return FMaterialExpressionTextureSampleTranslation::Compile(Compiler, OutputIndex);
	}

	if (Parameter.Coordinates.GetTracedInput().Expression)
	{
		Compiler->SetPotentiallyManipulateTexCoords();
	}

	return CompileTextureSample(
		Compiler,
		Parameter.Texture,
		Parameter.Coordinates.GetTracedInput().Expression ? Parameter.Coordinates.Compile(Compiler) : Compiler->TextureCoordinate(Parameter.ConstCoordinate, false, false),
		Parameter.SamplerType,
		Parameter.ParameterName,
		CompileMipValue0(Compiler),
		CompileMipValue1(Compiler),
		Parameter.MipValueMode,
		Parameter.SamplerSource,
		Parameter.AutomaticViewMipBias);
}

//
//  UMaterialExpressionTextureObjectParameter
//
int32 FMaterialExpressionTextureObjectParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureObjectParameter& Parameter = GetOwner();

	FString ErrorMessage;
	if (!Parameter.TextureIsValid(Parameter.Texture, ErrorMessage))
	{
		return UE::Materials::CompilerError(Parameter, Compiler, *ErrorMessage);
	}

	// It seems like this error should be checked here, but this can break existing materials, see https://jira.it.epicgames.net/browse/UE-68862
	/*if (!VerifySamplerType(Compiler, (Desc.Len() > 0 ? *Desc : TEXT("TextureObjectParameter")), Texture, SamplerType))
	{
		return INDEX_NONE;
	}*/

	return Parameter.SamplerType == SAMPLERTYPE_External ? Compiler->ExternalTextureParameter(Parameter.ParameterName, Parameter.Texture) : Compiler->TextureParameter(Parameter.ParameterName, Parameter.Texture, Parameter.SamplerType);
}

int32 FMaterialExpressionTextureObjectParameterTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureObjectParameter& Parameter = GetOwner();

	FString ErrorMessage;
	if (!Parameter.TextureIsValid(Parameter.Texture, ErrorMessage))
	{
		return UE::Materials::CompilerError(Parameter, Compiler, *ErrorMessage);
	}

	// Preview the texture object by actually sampling it
	return CompileTextureSample(Compiler, Parameter.Texture, Compiler->TextureCoordinate(0, false, false), Parameter.SamplerType, Parameter.ParameterName);
}

//
//  UMaterialExpressionTextureObject
//
int32 FMaterialExpressionTextureObjectTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureObject& TextureObject = GetOwner();

	if (!TextureObject.Texture)
	{
		return UE::Materials::CompilerError(TextureObject, Compiler, TEXT("Requires valid texture"));
	}

	// It seems like this error should be checked here, but this can break existing materials, see https://jira.it.epicgames.net/browse/UE-68862
	/*if (!VerifySamplerType(Compiler, (Desc.Len() > 0 ? *Desc : TEXT("TextureObject")), Texture, SamplerType))
	{
		return INDEX_NONE;
	}*/

	return TextureObject.SamplerType == SAMPLERTYPE_External ? Compiler->ExternalTexture(TextureObject.Texture) : Compiler->Texture(TextureObject.Texture, TextureObject.SamplerType);
}

int32 FMaterialExpressionTextureObjectTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureObject& TextureObject = GetOwner();

	if (!TextureObject.Texture)
	{
		return UE::Materials::CompilerError(TextureObject, Compiler, TEXT("Requires valid texture"));
	}

	return CompileTextureSample(Compiler, TextureObject.Texture, Compiler->TextureCoordinate(0, false, false), UE::Textures::GetSamplerTypeForTexture(TextureObject.Texture));
}

//
//  UMaterialExpressionTextureProperty
//
UMaterialExpressionTextureProperty::UMaterialExpressionTextureProperty(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = false;
	
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

int32 UMaterialExpressionTextureProperty::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{	
	if (!TextureObject.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("TextureSample> Missing input texture"));
	}

	const int32 TextureCodeIndex = TextureObject.Compile(Compiler);
	if (TextureCodeIndex == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->TextureProperty(TextureCodeIndex, Property);
}

void UMaterialExpressionTextureProperty::GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const
{
	UMaterialExpression *TextureObjectExpression = TextureObject.GetTracedInput().Expression;

	if (TextureObjectExpression && TextureObjectExpression->IsA(UMaterialExpressionTextureBase::StaticClass()))
	{
		UMaterialExpressionTextureBase *TextureExpressionBase = Cast<UMaterialExpressionTextureBase>(TextureObjectExpression);
		if (TextureExpressionBase->Texture)
		{
			Textures.Add(TextureExpressionBase->Texture);
		}
	}
}

uint64 UMaterialExpressionTextureProperty::GetTexturesForceMaterialRecompileHash() const
{
	UMaterialExpression* TextureObjectExpression = TextureObject.GetTracedInput().Expression;
	UMaterialExpressionTextureBase* TextureExpressionBase = Cast<UMaterialExpressionTextureBase>(TextureObjectExpression);

	if (!TextureExpressionBase || !TextureExpressionBase->Texture)
	{
		return 0;
	}

	const EMaterialValueType TextureType = TextureExpressionBase->Texture->GetMaterialType();
	FXxHash64Builder TextureCompileDependencies;
	TextureCompileDependencies.Update(&TextureType, sizeof(TextureType));

	return TextureCompileDependencies.Finalize().Hash;
}

void UMaterialExpressionTextureProperty::GetCaption(TArray<FString>& OutCaptions) const
{
#if WITH_EDITOR
	const UEnum* TexturePropertyEnum = StaticEnum<EMaterialExposedTextureProperty>();
	check(TexturePropertyEnum);

	const FString PropertyDisplayName = TexturePropertyEnum->GetDisplayNameTextByValue(Property).ToString();
#else
	const FString PropertyDisplayName;
#endif

	OutCaptions.Add(PropertyDisplayName);
}

// this define is only used for the following function
#define IF_INPUT_RETURN(Type) if(!InputIndex) return Type; --InputIndex

EMaterialValueType UMaterialExpressionTextureProperty::GetInputValueType(int32 InputIndex)
{
	// TextureObject
	IF_INPUT_RETURN(static_cast<EMaterialValueType>(MCT_Texture | MCT_SparseVolumeTexture));
	return MCT_Unknown;
}
#undef IF_INPUT_RETURN


bool UMaterialExpressionTextureProperty::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	TArray<FString> Captions;
	GetCaption(Captions);
	for (const FString& Caption : Captions)
	{
		if (Caption.Contains(SearchQuery))
		{
			return true;
		}
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

//
//  UMaterialExpressionTextureSampleParameterCube
//
int32 FMaterialExpressionTextureSampleParameterCubeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSampleParameterCube& Parameter = GetOwner();

	if (!Parameter.Coordinates.GetTracedInput().Expression)
	{
		return UE::Materials::CompilerError(Parameter, Compiler, TEXT("Cube sample needs UV input"));
	}

	return FMaterialExpressionTextureSampleParameterTranslation::Compile(Compiler, OutputIndex);
}
#endif // WITH_EDITOR

//
//  UMaterialExpressionTextureSampleParameter2DArray
//
#if WITH_EDITOR
int32 FMaterialExpressionTextureSampleParameter2DArrayTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSampleParameter2DArray& Parameter = GetOwner();

#if PLATFORM_ANDROID
	return UE::Materials::CompilerError(Parameter, Compiler, TEXT("Texture2DArrays not supported on selected platform."));
#endif

	if (!Parameter.Coordinates.GetTracedInput().Expression)
	{
		return UE::Materials::CompilerError(Parameter, Compiler, TEXT("2D array sample needs UVW input"));
	}

	return FMaterialExpressionTextureSampleParameterTranslation::Compile(Compiler, OutputIndex);
}

//
//  UMaterialExpressionTextureSampleParameterCubeArray
//
int32 FMaterialExpressionTextureSampleParameterCubeArrayTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSampleParameterCubeArray& Parameter = GetOwner();

	if (!Parameter.Coordinates.GetTracedInput().Expression)
	{
		return UE::Materials::CompilerError(Parameter, Compiler, TEXT("Cube Array sample needs UV input"));
	}

	return FMaterialExpressionTextureSampleParameterTranslation::Compile(Compiler, OutputIndex);
}

//
//  UMaterialExpressionTextureSampleParameterVolume
//
int32 FMaterialExpressionTextureSampleParameterVolumeTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSampleParameterVolume& Parameter = GetOwner();
	if (!Parameter.Coordinates.GetTracedInput().Expression)
	{
		return UE::Materials::CompilerError(Parameter, Compiler, TEXT("Volume sample needs UVW input"));
	}

	return FMaterialExpressionTextureSampleParameterTranslation::Compile(Compiler, OutputIndex);
}

/** 
 * Performs a SubUV operation, which is doing a texture lookup into a sub rectangle of a texture, and optionally blending with another rectangle.  
 * This supports both sprites and mesh emitters.
 */
static int32 ParticleSubUV(
	FMaterialCompiler* Compiler, 
	int32 TextureIndex, 
	EMaterialSamplerType SamplerType, 
	int32 MipValue0Index,
	int32 MipValue1Index,
	ETextureMipValueMode MipValueMode,
	bool bBlend)
{
	return Compiler->ParticleSubUV(TextureIndex, SamplerType, MipValue0Index, MipValue1Index, MipValueMode, bBlend);
}

/** 
 *	UMaterialExpressionTextureSampleParameterSubUV
 */
int32 FMaterialExpressionTextureSampleParameterSubUVTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureSampleParameterSubUV& Parameter = GetOwner();

	FString ErrorMessage;
	if (!Parameter.TextureIsValid(Parameter.Texture, ErrorMessage))
	{
		return UE::Materials::CompilerError(Parameter, Compiler, *ErrorMessage);
	}

	FString SamplerTypeError;
	if (! MaterialExpressionUtils::VerifySamplerType(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform(), Parameter.Texture, Parameter.SamplerType, SamplerTypeError))
	{
		return Compiler->Errorf(TEXT("%s"), *SamplerTypeError);
	}

	// while this expression does provide a TextureCoordinate input pin, it is, and has always been, ignored.  And only
	// supports using UV0.  Further, in order to support non-vertex fetch implementations we need to be sure to register
	// the use of the first texture slot
	Compiler->TextureCoordinate(0 /*Explit dependency on the 1st uv channel*/, false, false);

	int32 TextureCodeIndex = Compiler->TextureParameter(Parameter.ParameterName, Parameter.Texture, Parameter.SamplerType);
	return ParticleSubUV(Compiler, TextureCodeIndex, Parameter.SamplerType, CompileMipValue0(Compiler), CompileMipValue1(Compiler), Parameter.MipValueMode, Parameter.bBlend);
}

int32 FMaterialExpressionAddTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionAdd& Add = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Add.A.GetTracedInput().Expression ? Add.A.Compile(Compiler) : Compiler->Constant(Add.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Add.B.GetTracedInput().Expression ? Add.B.Compile(Compiler) : Compiler->Constant(Add.ConstB);

	return Compiler->Add(Arg1, Arg2);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionMultiply
//
#if WITH_EDITOR
int32 FMaterialExpressionMultiplyTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMultiply& Multiply = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Multiply.A.GetTracedInput().Expression ? Multiply.A.Compile(Compiler) : Compiler->Constant(Multiply.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Multiply.B.GetTracedInput().Expression ? Multiply.B.Compile(Compiler) : Compiler->Constant(Multiply.ConstB);

	return Compiler->Mul(Arg1, Arg2);
}

#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionDivideTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDivide& Divide = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Divide.A.GetTracedInput().Expression ? Divide.A.Compile(Compiler) : Compiler->Constant(Divide.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Divide.B.GetTracedInput().Expression ? Divide.B.Compile(Compiler) : Compiler->Constant(Divide.ConstB);

	return Compiler->Div(Arg1, Arg2);
}

int32 FMaterialExpressionSubtractTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubtract& Subtract = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Subtract.A.GetTracedInput().Expression ? Subtract.A.Compile(Compiler) : Compiler->Constant(Subtract.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Subtract.B.GetTracedInput().Expression ? Subtract.B.Compile(Compiler) : Compiler->Constant(Subtract.ConstB);

	return Compiler->Sub(Arg1, Arg2);
}

int32 FMaterialExpressionSmoothStepTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSmoothStep& SmoothStep = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = SmoothStep.Min.GetTracedInput().Expression ? SmoothStep.Min.Compile(Compiler) : Compiler->Constant(SmoothStep.ConstMin);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = SmoothStep.Max.GetTracedInput().Expression ? SmoothStep.Max.Compile(Compiler) : Compiler->Constant(SmoothStep.ConstMax);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg3 = SmoothStep.Value.GetTracedInput().Expression ? SmoothStep.Value.Compile(Compiler) : Compiler->Constant(SmoothStep.ConstValue);

	return Compiler->SmoothStep(Arg1, Arg2, Arg3);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionStep
//
#if WITH_EDITOR
int32 FMaterialExpressionStepTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionStep& Step = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Step.Y.GetTracedInput().Expression ? Step.Y.Compile(Compiler) : Compiler->Constant(Step.ConstY);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Step.X.GetTracedInput().Expression ? Step.X.Compile(Compiler) : Compiler->Constant(Step.ConstX);

	return Compiler->Step(Arg1, Arg2);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionInverseLerp
//
#if WITH_EDITOR
int32 FMaterialExpressionInverseLinearInterpolateTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionInverseLinearInterpolate& InverseLerp = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = InverseLerp.A.GetTracedInput().Expression ? InverseLerp.A.Compile(Compiler) : Compiler->Constant(InverseLerp.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = InverseLerp.B.GetTracedInput().Expression ? InverseLerp.B.Compile(Compiler) : Compiler->Constant(InverseLerp.ConstB);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg3 = InverseLerp.Value.GetTracedInput().Expression ? InverseLerp.Value.Compile(Compiler) : Compiler->Constant(InverseLerp.ConstValue);

	int32 Result = Compiler->InvLerp(Arg1, Arg2, Arg3);
	return InverseLerp.bClampResult ? Compiler->Clamp(Result, Compiler->Constant(0.0f), Compiler->Constant(1.0f)) : Result;
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionLinearInterpolate
//
#if WITH_EDITOR
int32 FMaterialExpressionLinearInterpolateTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLinearInterpolate& Lerp = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Lerp.A.GetTracedInput().Expression ? Lerp.A.Compile(Compiler) : Compiler->Constant(Lerp.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Lerp.B.GetTracedInput().Expression ? Lerp.B.Compile(Compiler) : Compiler->Constant(Lerp.ConstB);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg3 = Lerp.Alpha.GetTracedInput().Expression ? Lerp.Alpha.Compile(Compiler) : Compiler->Constant(Lerp.ConstAlpha);

	return Compiler->Lerp(Arg1, Arg2, Arg3);
}

//
//	UMaterialExpressionColorRamp
//
UMaterialExpressionColorRamp::UMaterialExpressionColorRamp(const FObjectInitializer& ObjectInitializer) 
	: Super(ObjectInitializer)
{
#if WITH_EDITOR
	ColorCurve = ObjectInitializer.CreateDefaultSubobject<UCurveLinearColor>(this, TEXT("ColorCurve"));

	// Initialize ColorCurve RGB value showing a white->black gradient. The material editor's "Reset to Default" uses the same preset.
	UE::ColorRampPresets::ApplyBuiltInPreset(UE::ColorRampPresets::Names::WhiteToBlack, ColorCurve->FloatCurves[0], ColorCurve->FloatCurves[1], ColorCurve->FloatCurves[2]);
#endif // WITH_EDITOR
}

void UMaterialExpressionColorRamp::Serialize(FArchive& Ar)
{
	TOptional<TGuardValue<TObjectPtr<UCurveLinearColor>>> ColorCurveGuard;
	if (Ar.IsSaving() && Ar.IsCooking())
	{
		ColorCurveGuard.Emplace(ColorCurve, nullptr);
	}

	Super::Serialize(Ar);
}

void UMaterialExpressionColorRamp::HandleCurvePropertyChanged(UCurveBase* Curve, EPropertyChangeType::Type ChangeType)
{
	if (Material)
	{
		GetPartial<FMaterialExpressionEditorFunctions>().RefreshNode(true);
	}
}

int32 UMaterialExpressionColorRamp::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!ColorCurve)
	{
		return Compiler->Errorf(TEXT("Missing ColorCurve"));
	}

	// If the input is constant, evaluate at compile time.
	if (!Input.GetTracedInput().Expression)
	{
		FLinearColor ColorValue = ColorCurve->GetLinearColorValue(ConstInput);
		return Compiler->Constant4(ColorValue.R, ColorValue.G, ColorValue.B, ColorValue.A);
	}

	// If the input is dynamic, evaluate with translator
	int32 InputCode = Compiler->ComponentMask(Input.Compile(Compiler), true, false, false, false);

	// Helper lambda to evaluate a curve using vectorized multiply–add operations
	auto EvaluateCurve = [Compiler, InputCode](const FRichCurve& Curve) -> int32
		{
			const int32 NumKeys = Curve.Keys.Num();
			switch (NumKeys)
			{
				case 0:
					return Compiler->Constant(0.0f);

				case 1:
					return Compiler->Constant(Curve.Keys[0].Value);

				case 2:
				{
					const float StartTime = Curve.Keys[0].Time;
					const float EndTime = Curve.Keys[1].Time;
					const float StartValue = Curve.Keys[0].Value;
					const float EndValue = Curve.Keys[1].Value;

					int32 TimeDelta = Compiler->Constant(EndTime - StartTime);
					int32 TimeDiff = Compiler->Sub(InputCode, Compiler->Constant(StartTime));
					int32 Fraction = Compiler->Div(TimeDiff, TimeDelta);

					return Compiler->Lerp(Compiler->Constant(StartValue), Compiler->Constant(EndValue), Fraction);
				}
			}

			// Turn input into a vector4
			int32 InValueVec = Compiler->AppendVector(Compiler->AppendVector(InputCode, InputCode), Compiler->AppendVector(InputCode, InputCode));

			int32 Result = Compiler->Constant(Curve.Keys[0].Value);
			int32 i = 0;

			// Use vector operations for segments of 4
			for (; i < NumKeys - 4; i += 4)
			{
				int32 StartTimeVec = Compiler->Constant4(
					Curve.Keys[i].Time,
					Curve.Keys[i + 1].Time,
					Curve.Keys[i + 2].Time,
					Curve.Keys[i + 3].Time
				);
				int32 EndTimeVec = Compiler->Constant4(
					Curve.Keys[i + 1].Time,
					Curve.Keys[i + 2].Time,
					Curve.Keys[i + 3].Time,
					Curve.Keys[i + 4].Time
				);
				int32 StartValueVec = Compiler->Constant4(
					Curve.Keys[i].Value,
					Curve.Keys[i + 1].Value,
					Curve.Keys[i + 2].Value,
					Curve.Keys[i + 3].Value
				);
				int32 EndValueVec = Compiler->Constant4(
					Curve.Keys[i + 1].Value,
					Curve.Keys[i + 2].Value,
					Curve.Keys[i + 3].Value,
					Curve.Keys[i + 4].Value
				);

				int32 TimeDeltaVec = Compiler->Sub(EndTimeVec, StartTimeVec);
				int32 ValueDeltaVec = Compiler->Sub(EndValueVec, StartValueVec);

				int32 TimeDiffVec = Compiler->Sub(InValueVec, StartTimeVec);
				int32 FractionVec = Compiler->Div(TimeDiffVec, TimeDeltaVec);
				int32 SatFractionVec = Compiler->Saturate(FractionVec);

				int32 ContributionVec = Compiler->Mul(ValueDeltaVec, SatFractionVec);
				int32 ContributionSum = Compiler->Dot(ContributionVec, Compiler->Constant4(1.0f, 1.0f, 1.0f, 1.0f));
				Result = Compiler->Add(Result, ContributionSum);
			}

			// Use scalar operations for the remaining keys
			for (; i < NumKeys - 1; i++)
			{
				const float StartTime = Curve.Keys[i].Time;
				const float EndTime = Curve.Keys[i + 1].Time;
				const float StartValue = Curve.Keys[i].Value;
				const float EndValue = Curve.Keys[i + 1].Value;

				int32 TimeDelta = Compiler->Constant(EndTime - StartTime);
				int32 ValueDelta = Compiler->Constant(EndValue - StartValue);

				int32 TimeDiff = Compiler->Sub(InputCode, Compiler->Constant(StartTime));
				int32 Fraction = Compiler->Div(TimeDiff, TimeDelta);
				int32 SatFraction = Compiler->Saturate(Fraction);

				int32 Contribution = Compiler->Mul(ValueDelta, SatFraction);
				Result = Compiler->Add(Result, Contribution);
			}
			return Result;
		};

	int32 Red = EvaluateCurve(ColorCurve->FloatCurves[0]);
	int32 Green = EvaluateCurve(ColorCurve->FloatCurves[1]);
	int32 Blue = EvaluateCurve(ColorCurve->FloatCurves[2]);
	int32 Alpha = EvaluateCurve(ColorCurve->FloatCurves[3]);
	int32 FinalVector = Compiler->AppendVector(Compiler->AppendVector(Red, Green), Compiler->AppendVector(Blue, Alpha));
	return FinalVector;
}

void UMaterialExpressionColorRamp::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Color Ramp"));
}

int32 FMaterialExpressionGenericConstantTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->GenericConstant(GetOwner().GetConstantValue());
}

int32 FMaterialExpressionConstantTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->Constant(GetOwner().R);
}

int32 FMaterialExpressionConstant2VectorTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionConstant2Vector& Constant2Vector = GetOwner();
	return Compiler->Constant2(Constant2Vector.R, Constant2Vector.G);
}

int32 FMaterialExpressionConstant3VectorTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const FLinearColor& Constant = GetOwner().Constant;
	return Compiler->Constant3(Constant.R,Constant.G,Constant.B);
}

int32 FMaterialExpressionConstant4VectorTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const FLinearColor& Constant = GetOwner().Constant;
	return Compiler->Constant4(Constant.R, Constant.G, Constant.B, Constant.A);
}

int32 FMaterialExpressionClampTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionClamp& Clamp = GetOwner();
	if(!Clamp.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Clamp input"));
	}
	else
	{
		const int32 MinIndex = Clamp.Min.GetTracedInput().Expression ? Clamp.Min.Compile(Compiler) : Compiler->Constant(Clamp.MinDefault);
		const int32 MaxIndex = Clamp.Max.GetTracedInput().Expression ? Clamp.Max.Compile(Compiler) : Compiler->Constant(Clamp.MaxDefault);

		if (Clamp.ClampMode == CMODE_Clamp)
		{
			return Compiler->Clamp(Clamp.Input.Compile(Compiler), MinIndex, MaxIndex);
		}
		else if (Clamp.ClampMode == CMODE_ClampMin)
		{
			return Compiler->Max(Clamp.Input.Compile(Compiler), MinIndex);
		}
		else if (Clamp.ClampMode == CMODE_ClampMax)
		{
			return Compiler->Min(Clamp.Input.Compile(Compiler), MaxIndex);
		}
		return INDEX_NONE;
	}
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionSaturate
//
#if WITH_EDITOR
int32 FMaterialExpressionSaturateTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSaturate& Saturate = GetOwner();
	if(!Saturate.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Saturate input"));
	}

	return Compiler->Saturate(Saturate.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionClip
//
#if WITH_EDITOR
int32 FMaterialExpressionClipTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionClip& Clip = GetOwner();
	if (!Clip.Value.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Clip input"));
	}

	const int32 ValueIndex = Clip.Value.Compile(Compiler);
	if (ValueIndex == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	const int32 ThresholdIndex = Clip.Threshold.GetTracedInput().Expression ? Clip.Threshold.Compile(Compiler) : Compiler->Constant(Clip.ConstThreshold);
	if (ThresholdIndex == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->Clip(ValueIndex, ThresholdIndex);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionMin
//
#if WITH_EDITOR
int32 FMaterialExpressionMinTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMin& Min = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Min.A.GetTracedInput().Expression ? Min.A.Compile(Compiler) : Compiler->Constant(Min.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Min.B.GetTracedInput().Expression ? Min.B.Compile(Compiler) : Compiler->Constant(Min.ConstB);

	return Compiler->Min(Arg1, Arg2);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionMax
//
#if WITH_EDITOR
int32 FMaterialExpressionMaxTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMax& Max = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg1 = Max.A.GetTracedInput().Expression ? Max.A.Compile(Compiler) : Compiler->Constant(Max.ConstA);
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 Arg2 = Max.B.GetTracedInput().Expression ? Max.B.Compile(Compiler) : Compiler->Constant(Max.ConstB);

	return Compiler->Max(Arg1, Arg2);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionTextureCoordinate
//

#if WITH_EDITOR
int32 FMaterialExpressionTextureCoordinateTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const UMaterialExpressionTextureCoordinate& Coordinate = GetOwner();
	Compiler->SetPotentiallyManipulateTexCoords();

	// Depending on whether we have U and V scale values that differ, we can perform a multiply by either
	// a scalar or a float2.  These tiling values are baked right into the shader node, so they're always
	// known at compile time.
	if( FMath::Abs( Coordinate.UTiling - Coordinate.VTiling ) > UE_SMALL_NUMBER )
	{
		return Compiler->Mul(Compiler->TextureCoordinate(Coordinate.CoordinateIndex, Coordinate.UnMirrorU, Coordinate.UnMirrorV),Compiler->Constant2(Coordinate.UTiling, Coordinate.VTiling));
	}
	else if(FMath::Abs(1.0f - Coordinate.UTiling) > UE_SMALL_NUMBER)
	{
		return Compiler->Mul(Compiler->TextureCoordinate(Coordinate.CoordinateIndex, Coordinate.UnMirrorU, Coordinate.UnMirrorV),Compiler->Constant(Coordinate.UTiling));
	}
	else
	{
		// Avoid emitting the multiply by 1.0f if possible
		// This should make generated HLSL a bit cleaner, but more importantly will help avoid generating redundant virtual texture stacks
		return Compiler->TextureCoordinate(Coordinate.CoordinateIndex, Coordinate.UnMirrorU, Coordinate.UnMirrorV);
	}
}

int32 FMaterialExpressionDotProductTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDotProduct& DotProduct = GetOwner();
	if(!DotProduct.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing DotProduct input A"));
	}
	else if(!DotProduct.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing DotProduct input B"));
	}
	else
	{
		int32 Arg1 = DotProduct.A.Compile(Compiler);
		int32 Arg2 = DotProduct.B.Compile(Compiler);
		return Compiler->Dot(
			Arg1,
			Arg2
			);
	}
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionCrossProductTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionCrossProduct& CrossProduct = GetOwner();
	if(!CrossProduct.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing CrossProduct input A"));
	}
	else if(!CrossProduct.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing CrossProduct input B"));
	}
	else
	{
		int32 Arg1 = CrossProduct.A.Compile(Compiler);
		int32 Arg2 = CrossProduct.B.Compile(Compiler);
		return Compiler->Cross(
			Arg1,
			Arg2
			);
	}
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionComponentMaskTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionComponentMask& Mask = GetOwner();
	if(!Mask.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing ComponentMask input"));
	}

	return Compiler->ComponentMask(
		Mask.Input.Compile(Compiler),
		Mask.R,
		Mask.G,
		Mask.B,
		Mask.A
		);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionStaticComponentMaskParameter
//
#if WITH_EDITOR
int32 FMaterialExpressionStaticComponentMaskParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionStaticComponentMaskParameter& MaskParameter = GetOwner();
	if(!MaskParameter.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing ComponentMaskParameter input"));
	}
	else
	{
		return Compiler->StaticComponentMask(
			MaskParameter.Input.Compile(Compiler),
			MaskParameter.ParameterName,
			MaskParameter.DefaultR,
			MaskParameter.DefaultG,
			MaskParameter.DefaultB,
			MaskParameter.DefaultA
			);
	}
}

//
//	UMaterialExpressionTime
//
int32 FMaterialExpressionTimeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTime& TimeExpression = GetOwner();
	return TimeExpression.bIgnorePause ? Compiler->RealTime(TimeExpression.bOverride_Period, TimeExpression.Period) : Compiler->GameTime(TimeExpression.bOverride_Period, TimeExpression.Period);
}

int32 FMaterialExpressionCameraVectorWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->CameraVector();
}

int32 FMaterialExpressionCameraPositionWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ViewProperty(MEVP_WorldSpaceCameraPosition);
}

//
//	UMaterialExpressionReflectionVectorWS
//
int32 FMaterialExpressionReflectionVectorWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionReflectionVectorWS& ReflectionVector = GetOwner();
	int32 Result = ReflectionVector.CustomWorldNormal.Compile(Compiler);
	if (ReflectionVector.CustomWorldNormal.Expression)
	{
		// Don't do anything special here in regards to if the Expression is a Reroute node, the compiler will handle properly internally and return INDEX_NONE if rerouted to nowhere.
		return Compiler->ReflectionAboutCustomWorldNormal(Result, ReflectionVector.bNormalizeCustomWorldNormal);
	}
	else
	{
		return Compiler->ReflectionVector();
	}
}

//
//	UMaterialExpressionPanner
//
int32 FMaterialExpressionPannerTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPanner& Panner = GetOwner();
	int32 TimeArg = Panner.Time.GetTracedInput().Expression ? Panner.Time.Compile(Compiler) : Compiler->GameTime(false, 0.0f);
	bool bIsSpeedExpressionValid = Panner.Speed.GetTracedInput().Expression != nullptr;
	int32 SpeedVectorArg = bIsSpeedExpressionValid ? Panner.Speed.Compile(Compiler) : INDEX_NONE;
	int32 SpeedXArg = bIsSpeedExpressionValid ? Compiler->ComponentMask(SpeedVectorArg, true, false, false, false) : Compiler->Constant(Panner.SpeedX);
	int32 SpeedYArg = bIsSpeedExpressionValid ? Compiler->ComponentMask(SpeedVectorArg, false, true, false, false) : Compiler->Constant(Panner.SpeedY);
	int32 Arg1;
	int32 Arg2;
	if (Panner.bFractionalPart)
	{
		// Note: this is to avoid (delay) divergent accuracy issues as GameTime increases.
		// TODO: C++ to calculate its phase via per frame time delta.
		Arg1 = Compiler->PeriodicHint(Compiler->Frac(Compiler->Mul(TimeArg, SpeedXArg)));
		Arg2 = Compiler->PeriodicHint(Compiler->Frac(Compiler->Mul(TimeArg, SpeedYArg)));
	}
	else
	{
		Arg1 = Compiler->PeriodicHint(Compiler->Mul(TimeArg, SpeedXArg));
		Arg2 = Compiler->PeriodicHint(Compiler->Mul(TimeArg, SpeedYArg));
	}

	int32 Arg3 = Panner.Coordinate.GetTracedInput().Expression ? Panner.Coordinate.Compile(Compiler) : Compiler->TextureCoordinate(Panner.ConstCoordinate, false, false);
	return Compiler->Add(
			Compiler->AppendVector(
				Arg1,
				Arg2
				),
			Arg3
			);
}

//
//	UMaterialExpressionRotator
//
int32 FMaterialExpressionRotatorTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRotator& Rotator = GetOwner();
	int32	Cosine = Compiler->Cosine(Compiler->Mul(Rotator.Time.GetTracedInput().Expression ? Rotator.Time.Compile(Compiler) : Compiler->GameTime(false, 0.0f),Compiler->Constant(Rotator.Speed))),
		Sine = Compiler->Sine(Compiler->Mul(Rotator.Time.GetTracedInput().Expression ? Rotator.Time.Compile(Compiler) : Compiler->GameTime(false, 0.0f),Compiler->Constant(Rotator.Speed))),
		RowX = Compiler->AppendVector(Cosine,Compiler->Mul(Compiler->Constant(-1.0f),Sine)),
		RowY = Compiler->AppendVector(Sine,Cosine),
		Origin = Compiler->Constant2(Rotator.CenterX,Rotator.CenterY),
		BaseCoordinate = Rotator.Coordinate.GetTracedInput().Expression ? Rotator.Coordinate.Compile(Compiler) : Compiler->TextureCoordinate(Rotator.ConstCoordinate, false, false);

	const int32 Arg1 = Compiler->Dot(RowX,Compiler->Sub(Compiler->ComponentMask(BaseCoordinate,1,1,0,0),Origin));
	const int32 Arg2 = Compiler->Dot(RowY,Compiler->Sub(Compiler->ComponentMask(BaseCoordinate,1,1,0,0),Origin));

	if(Compiler->GetType(BaseCoordinate) == MCT_Float3)
		return Compiler->AppendVector(
				Compiler->Add(
					Compiler->AppendVector(
						Arg1,
						Arg2
						),
					Origin
					),
				Compiler->ComponentMask(BaseCoordinate,0,0,1,0)
				);
	else
	{
		const int32 ArgOne = Compiler->Dot(RowX,Compiler->Sub(BaseCoordinate,Origin));
		const int32 ArgTwo = Compiler->Dot(RowY,Compiler->Sub(BaseCoordinate,Origin));

		return Compiler->Add(
				Compiler->AppendVector(
					ArgOne,
					ArgTwo
					),
				Origin
				);
	}
}

//
//	UMaterialExpressionSine
//
int32 FMaterialExpressionSineTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSine& Sine = GetOwner();
	if(!Sine.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Sine input"));
	}

	return Compiler->Sine(Sine.Period > 0.0f ? Compiler->Mul(Sine.Input.Compile(Compiler),Compiler->Constant(2.0f * (float)UE_PI / Sine.Period)) : Sine.Input.Compile(Compiler));
}

//
//	UMaterialExpressionCosine
//
int32 FMaterialExpressionCosineTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionCosine& Cosine = GetOwner();
	if(!Cosine.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Cosine input"));
	}

	return Compiler->Cosine(Compiler->Mul(Cosine.Input.Compile(Compiler),Cosine.Period > 0.0f ? Compiler->Constant(2.0f * (float)UE_PI / Cosine.Period) : 0));
}

//
//	UMaterialExpressionTangent
//
int32 FMaterialExpressionTangentTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTangent& Tangent = GetOwner();
	if(!Tangent.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Tangent input"));
	}

	return Compiler->Tangent(Compiler->Mul(Tangent.Input.Compile(Compiler),Tangent.Period > 0.0f ? Compiler->Constant(2.0f * (float)UE_PI / Tangent.Period) : 0));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArcsine
//
#if WITH_EDITOR
int32 FMaterialExpressionArcsineTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArcsine& Arcsine = GetOwner();
	if(!Arcsine.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Arcsine input"));
	}

	return Compiler->Arcsine(Arcsine.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArcsineFast
//
#if WITH_EDITOR
int32 FMaterialExpressionArcsineFastTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArcsineFast& ArcsineFast = GetOwner();
	if(!ArcsineFast.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing ArcsineFast input"));
	}

	return Compiler->ArcsineFast(ArcsineFast.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArccosine
//
#if WITH_EDITOR
int32 FMaterialExpressionArccosineTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArccosine& Arccosine = GetOwner();
	if(!Arccosine.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Arccosine input"));
	}

	return Compiler->Arccosine(Arccosine.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArccosineFast
//
#if WITH_EDITOR
int32 FMaterialExpressionArccosineFastTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArccosineFast& ArccosineFast = GetOwner();
	if(!ArccosineFast.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing ArccosineFast input"));
	}

	return Compiler->ArccosineFast(ArccosineFast.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArctangent
//
#if WITH_EDITOR
int32 FMaterialExpressionArctangentTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArctangent& Arctangent = GetOwner();
	if(!Arctangent.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Arctangent input"));
	}

	return Compiler->Arctangent(Arctangent.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArctangentFast
//
#if WITH_EDITOR
int32 FMaterialExpressionArctangentFastTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArctangentFast& ArctangentFast = GetOwner();
	if(!ArctangentFast.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing ArctangentFast input"));
	}

	return Compiler->ArctangentFast(ArctangentFast.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArctangent2
//
#if WITH_EDITOR
int32 FMaterialExpressionArctangent2Translation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArctangent2& Arctangent2 = GetOwner();
	if(!Arctangent2.Y.GetTracedInput().Expression || !Arctangent2.X.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Arctangent2 input"));
	}

	int32 YResult = Arctangent2.Y.Compile(Compiler);
	int32 XResult = Arctangent2.X.Compile(Compiler);
	return Compiler->Arctangent2(YResult, XResult);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionArctangent2Fast
//
#if WITH_EDITOR
int32 FMaterialExpressionArctangent2FastTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionArctangent2Fast& Arctangent2Fast = GetOwner();
	if(!Arctangent2Fast.Y.GetTracedInput().Expression || !Arctangent2Fast.X.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Arctangent2Fast input"));
	}

	int32 YResult = Arctangent2Fast.Y.Compile(Compiler);
	int32 XResult = Arctangent2Fast.X.Compile(Compiler);
	return Compiler->Arctangent2Fast(YResult, XResult);
}

int32 FMaterialExpressionBumpOffsetTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBumpOffset& BumpOffset = GetOwner();
	if(!BumpOffset.Height.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Height input"));
	}

	return Compiler->Add(
			Compiler->Mul(
				Compiler->ComponentMask(Compiler->TransformVector(MCB_World, MCB_Tangent, Compiler->CameraVector()),1,1,0,0),
				Compiler->Add(
					Compiler->Mul(
						BumpOffset.HeightRatioInput.GetTracedInput().Expression ? Compiler->ForceCast(BumpOffset.HeightRatioInput.Compile(Compiler),MCT_Float1) : Compiler->Constant(BumpOffset.HeightRatio),
						Compiler->ForceCast(BumpOffset.Height.Compile(Compiler),MCT_Float1)
						),
					BumpOffset.HeightRatioInput.GetTracedInput().Expression ? Compiler->Mul(Compiler->Constant(-BumpOffset.ReferencePlane), Compiler->ForceCast(BumpOffset.HeightRatioInput.Compile(Compiler),MCT_Float1)) : Compiler->Constant(-BumpOffset.ReferencePlane * BumpOffset.HeightRatio)
					)
				),
			BumpOffset.Coordinate.GetTracedInput().Expression ? BumpOffset.Coordinate.Compile(Compiler) : Compiler->TextureCoordinate(BumpOffset.ConstCoordinate, false, false)
			);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionAppendVectorTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionAppendVector& Append = GetOwner();
	if(!Append.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing AppendVector input A"));
	}
	else if(!Append.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing AppendVector input B"));
	}
	else
	{
		int32 Arg1 = Append.A.Compile(Compiler);
		int32 Arg2 = Append.B.Compile(Compiler);
		return Compiler->AppendVector(
			Arg1,
			Arg2
			);
	}
}

// -----
int32 FMaterialExpressionMakeMaterialAttributesTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMakeMaterialAttributes& Make = GetOwner();
	int32 Ret = INDEX_NONE;
	UMaterialExpression* Expression = nullptr;

 	static_assert(MP_MAX == 35, 
		"New material properties should be added to the end of the inputs for this expression. \
		The order of properties here should match the material results pins, the make material attriubtes node inputs and the mapping of IO indices to properties in GetMaterialPropertyFromInputOutputIndex().\
		Insertions into the middle of the properties or a change in the order of properties will also require that existing data is fixed up in UE::MaterialBuild::ReorderMaterialAttributeInput().\
		");

	EMaterialProperty Property = FMaterialAttributeDefinitionMap::GetProperty(Compiler->GetMaterialAttribute());
	// We don't worry about reroute nodes in the switch, as we have a test for their validity afterwards.
	switch (Property)
	{
	case MP_BaseColor: Ret = Make.BaseColor.Compile(Compiler); Expression = Make.BaseColor.Expression; break;
	case MP_Metallic: Ret = Make.Metallic.Compile(Compiler); Expression = Make.Metallic.Expression; break;
	case MP_Specular: Ret = Make.Specular.Compile(Compiler); Expression = Make.Specular.Expression; break;
	case MP_Roughness: Ret = Make.Roughness.Compile(Compiler); Expression = Make.Roughness.Expression; break;
	case MP_Anisotropy: Ret = Make.Anisotropy.Compile(Compiler); Expression = Make.Anisotropy.Expression; break;
	case MP_EmissiveColor: Ret = Make.EmissiveColor.Compile(Compiler); Expression = Make.EmissiveColor.Expression; break;
	case MP_Opacity: Ret = Make.Opacity.Compile(Compiler); Expression = Make.Opacity.Expression; break;
	case MP_OpacityMask: Ret = Make.OpacityMask.Compile(Compiler); Expression = Make.OpacityMask.Expression; break;
	case MP_Normal: Ret = Make.Normal.Compile(Compiler); Expression = Make.Normal.Expression; break;
	case MP_Tangent: Ret = Make.Tangent.Compile(Compiler); Expression = Make.Tangent.Expression; break;
	case MP_WorldPositionOffset: Ret = Make.WorldPositionOffset.Compile(Compiler); Expression = Make.WorldPositionOffset.Expression; break;
	case MP_Displacement: Ret = Make.Displacement.Compile(Compiler); Expression = Make.Displacement.Expression; break;
	case MP_SubsurfaceColor: Ret = Make.SubsurfaceColor.Compile(Compiler); Expression = Make.SubsurfaceColor.Expression; break;
	case MP_CustomData0: Ret = Make.ClearCoat.Compile(Compiler); Expression = Make.ClearCoat.Expression; break;
	case MP_CustomData1: Ret = Make.ClearCoatRoughness.Compile(Compiler); Expression = Make.ClearCoatRoughness.Expression; break;
	case MP_AmbientOcclusion: Ret = Make.AmbientOcclusion.Compile(Compiler); Expression = Make.AmbientOcclusion.Expression; break;
	case MP_Refraction: Ret = Make.Refraction.Compile(Compiler); Expression = Make.Refraction.Expression; break;
	case MP_PixelDepthOffset: Ret = Make.PixelDepthOffset.Compile(Compiler); Expression = Make.PixelDepthOffset.Expression; break;
	case MP_ShadingModel: Ret = Make.ShadingModel.Compile(Compiler); Expression = Make.ShadingModel.Expression; break;
	};

	if (Property >= MP_CustomizedUVs0 && Property <= MP_CustomizedUVs7)
	{
		Ret = Make.CustomizedUVs[Property - MP_CustomizedUVs0].Compile(Compiler); Expression = Make.CustomizedUVs[Property - MP_CustomizedUVs0].Expression;
	}

	//If we've connected an expression but its still returned INDEX_NONE, flag the error. This also catches reroute nodes to nowhere.
	if (Expression && INDEX_NONE == Ret)
	{
		Compiler->Errorf(TEXT("Error on property %s"), *FMaterialAttributeDefinitionMap::GetAttributeName(Property));
	}

	return Ret;
}

int32 FMaterialExpressionMakeMaterialAttributesTranslation::CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMakeMaterialAttributes& Make = GetOwner();
	// Material attributes "Compile" will return the value of the current attribute at the top of the compiler stack. By default it is EmissiveColor, so can be just black.
	// Instead we use BaseColor as a better preview representative for material attributes.
	FExpressionInput BaseColorTraced = Make.BaseColor.GetTracedInput();
	UMaterialExpression* BaseColorExpression = Make.BaseColor.Expression;
	if (BaseColorExpression)
	{
		return Make.BaseColor.Compile(Compiler);
	}
	return Compiler->Constant3(0, 0, 0);
}

// -----

int32 FMaterialExpressionBreakMaterialAttributesTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBreakMaterialAttributes& Break = GetOwner();
	UMaterialExpressionBreakMaterialAttributes::BuildPropertyToIOIndexMap();

	// Here we don't care about any multiplex index coming in.
	// We pass through our output index as the multiplex index so the MakeMaterialAttriubtes node at the other end can send us the right data.
	const EMaterialProperty* Property = UMaterialExpressionBreakMaterialAttributes::PropertyToIOIndexMap.FindKey(OutputIndex);

	if (!Property)
	{
		return Compiler->Errorf(TEXT("Tried to compile material attributes?"));
	}
	else
	{
		return Break.MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(*Property));
	}
}
#endif // WITH_EDITOR

// -----

#define GET_SET_MA_MATERIALATTRIBUTESINDEX 0
#if WITH_EDITOR
UMaterialExpressionGetMaterialAttributes::UMaterialExpressionGetMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
#endif

#if WITH_EDITOR
	// Add default output pins
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("MaterialAttributes"), 0, 0, 0, 0, 0));

	CachedInputs.Empty();
	CachedInputs.Push(&MaterialAttributes);
#endif
}

int32 UMaterialExpressionGetMaterialAttributes::CreateOrGetOutputAttribute(EMaterialProperty Attribute)
{
	int32 OutputIndex = INDEX_NONE;
	if (Attribute == MP_MaterialAttributes)
	{
		OutputIndex = GET_SET_MA_MATERIALATTRIBUTESINDEX;
	}
	else
	{
		FGuid AttributeId = FMaterialAttributeDefinitionMap::GetID(Attribute);
		if (AttributeGetTypes.Find(AttributeId, OutputIndex))
		{
			/**
			* Add one to compensate for the AttributeGetTypes list not containing MP_MaterialAttributes
			* It's none trivial to iterate the Outputs list for the matching attribute so this is a simpler solution.
			*/
			OutputIndex++;
		}
		else
		{
			int32 GetTypesIndex = AttributeGetTypes.Add(AttributeId);
			if(GetTypesIndex != INDEX_NONE)
			{
				PreEditChange(nullptr);
				FString AttributeName = FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(AttributeGetTypes[GetTypesIndex], Material).ToString();
				OutputIndex = Outputs.Add(FExpressionOutput(*AttributeName, 0, 0, 0, 0, 0));
			}
		}
	}
	return OutputIndex;
}

int32 UMaterialExpressionGetMaterialAttributes::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// Verify setup
	const int32 NumOutputPins = AttributeGetTypes.Num();
	for (int32 i = 0; i < NumOutputPins; ++i)
	{
		for (int j = i + 1; j < NumOutputPins; ++j)
		{
			if (AttributeGetTypes[i] == AttributeGetTypes[j])
			{
				return Compiler->Errorf(TEXT("Duplicate attribute types."));
			}
		}

		if (FMaterialAttributeDefinitionMap::GetProperty(AttributeGetTypes[i]) == MP_MAX)
		{
			return Compiler->Errorf(TEXT("Property type doesn't exist, needs re-mapping?"));
		}
	}

	// Compile attribute
	int32 Result = INDEX_NONE;

	if (OutputIndex == GET_SET_MA_MATERIALATTRIBUTESINDEX)
	{
		const FGuid AttributeID = Compiler->GetMaterialAttribute();
		Result = MaterialAttributes.CompileWithDefault(Compiler, AttributeID);
	}
	else if (OutputIndex > GET_SET_MA_MATERIALATTRIBUTESINDEX)
	{
		if (OutputIndex > AttributeGetTypes.Num())
		{
			return Compiler->Errorf(TEXT("Requested non-existent pin."));
		}
		Result = MaterialAttributes.CompileWithDefault(Compiler, AttributeGetTypes[OutputIndex-1]);
	}

	return Result;
}

void UMaterialExpressionGetMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("GetMaterialAttributes"));
}

FName UMaterialExpressionGetMaterialAttributes::GetInputName(int32 InputIndex) const
{
	return NAME_None;
}

EMaterialValueType UMaterialExpressionGetMaterialAttributes::GetOutputValueType(int32 OutputIndex)
{
	// Call base class impl to get the type
	EMaterialValueType OutputType = Super::GetOutputValueType(OutputIndex);

	// Override the type if it's a ShadingModel type
	if (OutputIndex > GET_SET_MA_MATERIALATTRIBUTESINDEX && ensure(OutputIndex < AttributeGetTypes.Num() + 1)) // "0th" place is the mandatory MaterialAttribute itself, skip it
	{
		EMaterialValueType PinType = FMaterialAttributeDefinitionMap::GetValueType(AttributeGetTypes[OutputIndex - 1]);
		if (PinType == MCT_ShadingModel)
		{
			OutputType = PinType;
		}
		else if (PinType == MCT_Substrate)
		{
			OutputType = PinType;
		}
	}

	return OutputType;
}

bool UMaterialExpressionGetMaterialAttributes::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{	
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	if (MaterialAttributes.Expression)
	{
		const bool bIsMaterialAttributes = IsResultMaterialAttributes(OutputIndex, RecursionGuard);
		if (!bIsMaterialAttributes && !AttributeGetTypes.IsValidIndex(OutputIndex - 1))
		{
			return false;
		}
		EMaterialValueType OutputType = bIsMaterialAttributes ? MCT_MaterialAttributes : FMaterialAttributeDefinitionMap::GetValueType(AttributeGetTypes[OutputIndex - 1]);
		switch (OutputType)
		{
			case MCT_Substrate: return true;
			case MCT_MaterialAttributes:
			{
				return MaterialAttributes.Expression->IsResultSubstrateMaterial(MaterialAttributes.OutputIndex, RecursionGuard);
			}
			default:break;
		}
	}
	return false;
}

void UMaterialExpressionGetMaterialAttributes::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	if (IsResultSubstrateMaterial(OutputIndex, {}))
	{
		MaterialAttributes.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, MaterialAttributes.OutputIndex);
	}
}

FSubstrateOperator* UMaterialExpressionGetMaterialAttributes::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	if (IsResultSubstrateMaterial(OutputIndex, {}))
	{
		return MaterialAttributes.Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, MaterialAttributes.OutputIndex);
	}
	return nullptr;
}

void UMaterialExpressionGetMaterialAttributes::PreEditChange(FProperty* PropertyAboutToChange)
{
	// Backup attribute array so we can re-connect pins
	PreEditAttributeGetTypes = AttributeGetTypes;

	Super::PreEditChange(PropertyAboutToChange);
}

// Visits the inputs reading from the outputs of Expression, with the object owning each input
static void ForEachInputConnectedTo(UMaterialExpression* Expression, TFunctionRef<void(UObject&, FExpressionInput&)> Visit)
{
	TConstArrayView<TObjectPtr<UMaterialExpression>> OwnerExpressions;
	if (Expression->Material)
	{
		OwnerExpressions = Expression->Material->GetPartial<FMaterialBuildData>().GetExpressions();
	}
	else if (Expression->Function)
	{
		OwnerExpressions = Expression->Function->GetExpressions();
	}

	for (UMaterialExpression* OwnerExpression : OwnerExpressions)
	{
		// Expressions whose class was removed can be null
		if (!OwnerExpression)
		{
			continue;
		}

		for (FExpressionInputIterator It{ OwnerExpression }; It; ++It)
		{
			if (It->Expression == Expression)
			{
				Visit(*OwnerExpression, *It.Input);
			}
		}
	}

	if (Expression->Material)
	{
		for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
		{
			FExpressionInput* Input = Expression->Material->GetPartial<FMaterialBuildData>().GetExpressionInputForProperty(static_cast<EMaterialProperty>(PropertyIndex));
			if (Input && Input->Expression == Expression)
			{
				Visit(*Expression->Material, *Input);
			}
		}
	}
}

/**
 * Matches the pins of a node built from an attribute list across an edit of that list, by attribute rather than by position.
 * Pin 0 is the node's fixed pin and pin i + 1 belongs to attribute i. Pins without a match are INDEX_NONE.
 * EditedAttributeIndex is the element changed from the details panel, or INDEX_NONE, e.g. when a script sets the whole list.
 */
template <typename AttributeType>
static void MatchAttributePins(const TArray<AttributeType>& Attributes, const TArray<AttributeType>& PreEditAttributes, int32 EditedAttributeIndex, TArray<int32>& OutNewToOldPin, TArray<int32>& OutOldToNewPin)
{
	OutNewToOldPin.Init(INDEX_NONE, Attributes.Num() + 1);
	OutOldToNewPin.Init(INDEX_NONE, PreEditAttributes.Num() + 1);
	OutNewToOldPin[0] = 0;
	OutOldToNewPin[0] = 0;
	for (int32 Attribute = 0; Attribute < Attributes.Num(); ++Attribute)
	{
		for (int32 PreEditAttribute = 0; PreEditAttribute < PreEditAttributes.Num(); ++PreEditAttribute)
		{
			if (OutOldToNewPin[PreEditAttribute + 1] == INDEX_NONE && PreEditAttributes[PreEditAttribute] == Attributes[Attribute])
			{
				OutNewToOldPin[Attribute + 1] = PreEditAttribute + 1;
				OutOldToNewPin[PreEditAttribute + 1] = Attribute + 1;
				break;
			}
		}
	}

	// An attribute changed from the details panel keeps its pin and connections
	const int32 EditedPinIndex = EditedAttributeIndex + 1;
	if (Attributes.Num() == PreEditAttributes.Num() && Attributes.IsValidIndex(EditedAttributeIndex) &&
		OutNewToOldPin[EditedPinIndex] == INDEX_NONE && OutOldToNewPin[EditedPinIndex] == INDEX_NONE)
	{
		OutNewToOldPin[EditedPinIndex] = EditedPinIndex;
		OutOldToNewPin[EditedPinIndex] = EditedPinIndex;
	}
}

/**
 * Removes the repeated attributes an edit added, keeping the first ones. Older versions allowed repeats, so an attribute
 * can stay listed as many times as it was before the edit.
 */
template <typename AttributeType>
static void RemoveAddedRepeatedAttributes(UMaterialExpression* Expression, TArray<AttributeType>& Attributes, const TArray<AttributeType>& PreEditAttributes)
{
	const int32 NumAttributes = Attributes.Num();
	TMap<AttributeType, int32> NumKept;
	for (int32 Index = 0; Index < Attributes.Num(); )
	{
		const AttributeType& Attribute = Attributes[Index];
		const int32 NumAllowed = FMath::Max(1, (int32)Algo::Count(PreEditAttributes, Attribute));
		int32& NumKeptForAttribute = NumKept.FindOrAdd(Attribute);
		if (NumKeptForAttribute == NumAllowed)
		{
			Attributes.RemoveAt(Index);
			continue;
		}
		++NumKeptForAttribute;
		++Index;
	}

	if (Attributes.Num() != NumAttributes)
	{
		UE_LOGF(LogMaterial, Warning, "%ls: removed %d repeated attributes, which can't be added.", *Expression->GetPathName(), NumAttributes - Attributes.Num());
	}
}

// Reorders Items to match the new pins, where item i belongs to pin i + FirstPinIndex. Items of new pins are default constructed.
template <typename ItemType>
static void RemapPinItems(TArray<ItemType>& Items, const TArray<int32>& NewToOldPin, int32 FirstPinIndex)
{
	TArray<ItemType> NewItems;
	NewItems.SetNum(NewToOldPin.Num() - FirstPinIndex);
	for (int32 Index = 0; Index < NewItems.Num(); ++Index)
	{
		const int32 OldPinIndex = NewToOldPin[Index + FirstPinIndex];
		if (OldPinIndex != INDEX_NONE && Items.IsValidIndex(OldPinIndex - FirstPinIndex))
		{
			NewItems[Index] = MoveTemp(Items[OldPinIndex - FirstPinIndex]);
		}
	}
	Items = MoveTemp(NewItems);
}

// Moves inputs reading the outputs of Expression to the new output of the same attribute, or disconnects them if it was removed. Changed inputs are recorded for undo.
static void RemapInputsReadingOutputs(UMaterialExpression* Expression, const TArray<int32>& OldToNewPin)
{
	// Skip the scan over the whole material when every existing output kept its position, e.g. when attributes were only appended
	bool bAnyOutputMoved = false;
	for (int32 OldPinIndex = 0; OldPinIndex < OldToNewPin.Num(); ++OldPinIndex)
	{
		if (OldToNewPin[OldPinIndex] != OldPinIndex)
		{
			bAnyOutputMoved = true;
			break;
		}
	}

	if (!bAnyOutputMoved)
	{
		return;
	}

	ForEachInputConnectedTo(Expression, [&OldToNewPin](UObject& Owner, FExpressionInput& Input)
	{
		const int32 NewPinIndex = OldToNewPin.IsValidIndex(Input.OutputIndex) ? OldToNewPin[Input.OutputIndex] : INDEX_NONE;
		if (NewPinIndex == Input.OutputIndex)
		{
			return;
		}

		Owner.Modify();
		if (NewPinIndex == INDEX_NONE)
		{
			Input.Expression = nullptr;
		}
		else
		{
			Input.OutputIndex = NewPinIndex;
		}
	});
}

// Removes the graph pins of removed attributes and points the others at their new position, so that ReconstructNode carries their links over
static void RemapGraphPins(UEdGraphNode* GraphNode, const TArray<int32>& OldToNewPin, EEdGraphPinDirection PinDirection)
{
	GraphNode->Modify();

	// Pins are looked up by position, so collect them all before removing any
	TArray<UEdGraphPin*> OldGraphPins;
	for (int32 OldPinIndex = 0; OldPinIndex < OldToNewPin.Num(); ++OldPinIndex)
	{
		OldGraphPins.Add(GraphNode->GetPinWithDirectionAt(OldPinIndex, PinDirection));
	}

	for (int32 OldPinIndex = 0; OldPinIndex < OldGraphPins.Num(); ++OldPinIndex)
	{
		if (UEdGraphPin* GraphPin = OldGraphPins[OldPinIndex])
		{
			if (OldToNewPin[OldPinIndex] == INDEX_NONE)
			{
				GraphPin->BreakAllPinLinks();
				GraphNode->RemovePin(GraphPin);
			}
			else
			{
				GraphPin->SourceIndex = OldToNewPin[OldPinIndex];
			}
		}
	}
}

static void SetPinName(FExpressionInput& Pin, FName Name)
{
	Pin.InputName = Name;
}

static void SetPinName(FExpressionOutput& Pin, FName Name)
{
	Pin.OutputName = Name;
}

/**
 * Updates Pins after AttributeTypes was edited, so that it holds the material attributes pin followed by one pin per attribute type.
 * Pins follow their attribute type, so connections stay on the same attribute when scripts add, remove or reorder several types at once.
 */
template <typename ExpressionPinType>
static void SyncMaterialAttributePins(UMaterialExpression* Expression, TArray<FGuid>& AttributeTypes, const TArray<FGuid>& PreEditAttributeTypes, int32 EditedAttributeIndex, TArray<ExpressionPinType>& Pins, EEdGraphPinDirection PinDirection)
{
	// Entries added from the details panel are default initialized, so give them a default type. Keep types set by scripts.
	for (FGuid& AttributeID : AttributeTypes)
	{
		if (!AttributeID.IsValid())
		{
			AttributeID = FMaterialAttributeDefinitionMap::GetDefaultID();

			// Attempt to find a valid attribute that's not already listed
			for (const FGuid& VisibleAttributeID : FMaterialAttributeDefinitionMap::GetOrderedVisibleAttributeList())
			{
				if (!PreEditAttributeTypes.Contains(VisibleAttributeID) && !AttributeTypes.Contains(VisibleAttributeID))
				{
					AttributeID = VisibleAttributeID;
					break;
				}
			}
		}
	}

	RemoveAddedRepeatedAttributes(Expression, AttributeTypes, PreEditAttributeTypes);

	// Nothing to update when the edit left the attribute list as it was
	if (AttributeTypes == PreEditAttributeTypes && Pins.Num() == AttributeTypes.Num() + 1)
	{
		return;
	}

	TArray<int32> NewToOldPin;
	TArray<int32> OldToNewPin;
	MatchAttributePins(AttributeTypes, PreEditAttributeTypes, EditedAttributeIndex, NewToOldPin, OldToNewPin);

	RemapPinItems(Pins, NewToOldPin, 0);
	for (int32 PinIndex = 1; PinIndex < Pins.Num(); ++PinIndex)
	{
		SetPinName(Pins[PinIndex], FName(*FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(AttributeTypes[PinIndex - 1], Expression->Material).ToString()));
	}

	if (PinDirection == EGPD_Output)
	{
		RemapInputsReadingOutputs(Expression, OldToNewPin);
	}

	if (UEdGraphNode* GraphNode = Expression->GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		RemapGraphPins(GraphNode, OldToNewPin, PinDirection);
		GraphNode->ReconstructNode();
	}
}

void UMaterialExpressionGetMaterialAttributes::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionGetMaterialAttributes, AttributeGetTypes))
	{
		const int32 EditedAttributeIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
		SyncMaterialAttributePins(this, AttributeGetTypes, PreEditAttributeGetTypes, EditedAttributeIndex, Outputs, EGPD_Output);
	}

	Super::PostEditChangeProperty( PropertyChangedEvent );
}

void UMaterialExpressionGetMaterialAttributes::PostLoad()
{
	Super::PostLoad();

	// Repair serialized attributes: assets can be saved with the output pins out of sync with the attribute list
	if (Outputs.Num() != AttributeGetTypes.Num() + 1)
	{
		UE_LOGF(LogMaterial, Warning, "%ls: output pins (%d) did not match the attribute list (%d) and were rebuilt; check connections to this node.", *GetPathName(), Outputs.Num(), AttributeGetTypes.Num());
		Outputs.SetNum(AttributeGetTypes.Num() + 1);
		if (Outputs[0].OutputName.IsNone())
		{
			Outputs[0] = FExpressionOutput(TEXT("MaterialAttributes"), 0, 0, 0, 0, 0);
		}
	}

	// Make sure all outputs have up to date display names
	for (int i = 1; i < Outputs.Num(); ++i)
	{
		const FString DisplayName = FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(AttributeGetTypes[i - 1], Material).ToString();
		Outputs[i].OutputName = *DisplayName;
	}
}

// -----

UMaterialExpressionSetMaterialAttributes::UMaterialExpressionSetMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Add default input pins
	Inputs.Reset();
	Inputs.Add(FMaterialAttributesInput());
}

uint64 UMaterialExpressionSetMaterialAttributes::GetConnectedInputs() const
{
	uint64 Out = 0ull;
	const int32 NumInputPins = AttributeSetTypes.Num();
	for (int32 PinIndex = 0; PinIndex < NumInputPins; ++PinIndex)
	{
		const uint64 Bitmask = FMaterialAttributeDefinitionMap::GetBitmask(AttributeSetTypes[PinIndex]);
		const EMaterialProperty Property = FMaterialAttributeDefinitionMap::GetProperty(AttributeSetTypes[PinIndex]);
		const FExpressionInput& AttributeInput = Inputs[PinIndex + 1];

		// If Anisotropy has been added to the SetMaterialAttributes list of attributes, but not connected, its input will be set to 0. 
		// This means that the material won't have any anisotropy effect. For this reason we by pass input marking.
		const bool bMarkInputAsConnected = Property != EMaterialProperty::MP_Anisotropy || (Property == EMaterialProperty::MP_Anisotropy && AttributeInput.GetTracedInput().Expression);
		if (bMarkInputAsConnected)
		{
			Out |= Bitmask;
		}
	}
	return Out;
}

int32 UMaterialExpressionSetMaterialAttributes::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex) 
{
	// Verify setup
	const int32 NumInputPins = AttributeSetTypes.Num();
	for (int32 i = 0; i < NumInputPins; ++i)
	{
		for (int j = i + 1; j < NumInputPins; ++j)
		{
			if (AttributeSetTypes[i] == AttributeSetTypes[j])
			{
				return Compiler->Errorf(TEXT("Duplicate attribute types."));
			}
		}

		if (FMaterialAttributeDefinitionMap::GetProperty(AttributeSetTypes[i]) == MP_MAX)
		{
			return Compiler->Errorf(TEXT("Property type doesn't exist, needs re-mapping?"));
		}
	}

	// Compile attribute
	const FGuid CompilingAttributeID = Compiler->GetMaterialAttribute();
	if (CompilingAttributeID == FMaterialAttributeDefinitionMap::GetID(MP_MaterialAttributes))
	{
		int32 Result = INDEX_NONE;
		if (Inputs[GET_SET_MA_MATERIALATTRIBUTESINDEX].GetTracedInput().Expression)
		{
			Result = Inputs[GET_SET_MA_MATERIALATTRIBUTESINDEX].GetTracedInput().Compile(Compiler);
		}
		else
		{
			Result = Compiler->DefaultMaterialAttributes();
		}

		for (int32 PinIndex = 0; PinIndex < AttributeSetTypes.Num(); ++PinIndex)
		{
			const FExpressionInput& AttributeInput = Inputs[PinIndex + 1];
			if (AttributeInput.GetTracedInput().Expression)
			{
				const FGuid& AttributeID = AttributeSetTypes[PinIndex];
				// Only compile code to set attributes of the current shader frequency
				const EShaderFrequency AttributeFrequency = FMaterialAttributeDefinitionMap::GetShaderFrequency(AttributeID);
				if (AttributeFrequency == Compiler->GetCurrentShaderFrequency())
				{
					const int32 AttributeResult = AttributeInput.GetTracedInput().Compile(Compiler);
					if (AttributeResult != INDEX_NONE)
					{
						Result = Compiler->SetMaterialAttribute(Result, AttributeResult, AttributeID);
					}
				}
			}
		}
		return Result;
	}
	else
	{
		FExpressionInput* AttributeInput = nullptr;

		int32 PinIndex;
		if (AttributeSetTypes.Find(CompilingAttributeID, PinIndex))
		{
			checkf(PinIndex + 1 < Inputs.Num(), TEXT("Requested non-existent pin."));
			AttributeInput = &Inputs[PinIndex + 1];
		}

		if (AttributeInput && AttributeInput->GetTracedInput().Expression)
		{
			EMaterialValueType ValueType = FMaterialAttributeDefinitionMap::GetValueType(CompilingAttributeID);
			return Compiler->ValidCast(AttributeInput->GetTracedInput().Compile(Compiler), ValueType);
		}
		else if (Inputs[GET_SET_MA_MATERIALATTRIBUTESINDEX].GetTracedInput().Expression)
		{
			return Inputs[GET_SET_MA_MATERIALATTRIBUTESINDEX].GetTracedInput().Compile(Compiler);
		}

		return FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, CompilingAttributeID);
	}
}

void UMaterialExpressionSetMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SetMaterialAttributes"));
}

void UMaterialExpressionSetMaterialAttributes::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	static const FGuid FirstPersonInterpolationAlphaGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("FirstPersonInterpolationAlpha"));
	static const FGuid TemporalResponsivenessGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("TemporalResponsiveness"));
	static const FGuid MotionVectorWorldOffsetGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("MotionVectorWorldOffset"));

	FMaterialCachedExpressionData& Data = Analysis.GetData();
	for (int32 PinIndex = 0; PinIndex < AttributeSetTypes.Num(); ++PinIndex)
	{
		// For this material attribute pin do we have something connected?
		const FGuid& Guid = AttributeSetTypes[PinIndex];
		const FExpressionInput& AttributeInput = Inputs[PinIndex + 1];
		const EMaterialProperty MaterialProperty = FMaterialAttributeDefinitionMap::GetProperty(Guid);
		if (AttributeInput.Expression)
		{
			Data.SetPropertyConnected(MaterialProperty);
			if (Guid == FirstPersonInterpolationAlphaGuid)
			{
				Data.bHasFirstPersonOutput = true;
			}
			else if (Guid == TemporalResponsivenessGuid)
			{
				Data.bUsesTemporalResponsiveness = true;
			}
			else if (Guid == MotionVectorWorldOffsetGuid)
			{
				Data.bUsesMotionVectorWorldOffset = true;
			}
		}
	}
}

TArrayView<FExpressionInput*> UMaterialExpressionSetMaterialAttributes::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(Inputs.Num());
	for (FExpressionInput& Input : Inputs)
	{
		CachedInputs.Push(&Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionSetMaterialAttributes::GetInput(int32 InputIndex)
{
	return Inputs.IsValidIndex(InputIndex) ? &Inputs[InputIndex] : nullptr;
}

FName UMaterialExpressionSetMaterialAttributes::GetInputName(int32 InputIndex) const
{
	FName Name;

	if (InputIndex == GET_SET_MA_MATERIALATTRIBUTESINDEX)
	{
		Name = *NSLOCTEXT("SetMaterialAttributes", "InputName", "MaterialAttributes").ToString();
	}
	else if (InputIndex > GET_SET_MA_MATERIALATTRIBUTESINDEX)
	{
		Name = *FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(AttributeSetTypes[InputIndex-1], Material).ToString();
	}

	return Name;
}

EMaterialValueType UMaterialExpressionSetMaterialAttributes::GetInputValueType(int32 InputIndex)
{
	EMaterialValueType InputType = MCT_Unknown;

	if (InputIndex == GET_SET_MA_MATERIALATTRIBUTESINDEX)
	{
		InputType = MCT_MaterialAttributes;
	}
	else if(InputIndex > GET_SET_MA_MATERIALATTRIBUTESINDEX && InputIndex < AttributeSetTypes.Num() + 1)
	{
		InputType = FMaterialAttributeDefinitionMap::GetValueType(AttributeSetTypes[InputIndex - 1]);
		if (InputType == MCT_ShadingModel)
		{
			InputType = MCT_ShadingModel;
		}
		else if (InputType == MCT_Substrate)
		{
			InputType = MCT_Substrate;
		}
		else
		{
			InputType = MCT_Float3;
		}
	}

	return InputType;
}

int32 UMaterialExpressionSetMaterialAttributes::CreateOrGetInputAttribute(EMaterialProperty Attribute)
{
	int32 InputsIndex = INDEX_NONE;
	if (Attribute == MP_MaterialAttributes)
	{
		InputsIndex = GET_SET_MA_MATERIALATTRIBUTESINDEX;
	}
	else
	{
		FGuid AttributeId = FMaterialAttributeDefinitionMap::GetID(Attribute);
		if (AttributeSetTypes.Find(AttributeId, InputsIndex))
		{
			/**
			* Add one to compensate for the AttributeGetTypes list not containing MP_MaterialAttributes
			* It's none trivial to iterate the Inputs list for the matching attribute so this is a simpler solution.
			*/
			InputsIndex++;
		}
		else
		{
			int32 SetTypesIndex = AttributeSetTypes.Add(AttributeId);
			if(SetTypesIndex != INDEX_NONE)
			{
				PreEditChange(nullptr);
				InputsIndex = Inputs.Add(FExpressionInput());
				if (Inputs.IsValidIndex(InputsIndex))
				{
					Inputs[InputsIndex].InputName = FName(*FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(AttributeSetTypes[SetTypesIndex], Material).ToString());
				}
			}
		}
	}
	return InputsIndex;
}

bool UMaterialExpressionSetMaterialAttributes::ConnectInputAttribute(EMaterialProperty Attribute, UMaterialExpression* Expression, int32 OutputIndex)
{
	int32 Index = CreateOrGetInputAttribute(Attribute);
	if(Expression && OutputIndex != INDEX_NONE && Inputs.IsValidIndex(Index))
	{
		Inputs[Index].Connect(OutputIndex, Expression);
		return Inputs[Index].IsConnected();
	}
	return false;
}

bool UMaterialExpressionSetMaterialAttributes::GetSubstrateMaterialInputIndex(int32 OutputIndex, int32& InputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	for (InputIndex = Inputs.Num() - 1; InputIndex > GET_SET_MA_MATERIALATTRIBUTESINDEX; InputIndex--)
	{
		if (GetInputValueType(InputIndex) == MCT_Substrate && Inputs[InputIndex].IsConnected())
		{
			return true;
		}
	}

	//MA input is always in position 0
	InputIndex = GET_SET_MA_MATERIALATTRIBUTESINDEX;
	if(GetInputValueType(InputIndex) == MCT_MaterialAttributes && Inputs[InputIndex].IsConnected())
	{
		return Inputs[InputIndex].Expression->IsResultSubstrateMaterial(Inputs[InputIndex].OutputIndex, RecursionGuard);
	}	

	return false;
}

bool UMaterialExpressionSetMaterialAttributes::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	int32 InputIndex = INDEX_NONE;
	return GetSubstrateMaterialInputIndex(OutputIndex, InputIndex, RecursionGuard);
}

void UMaterialExpressionSetMaterialAttributes::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	int32 InputIndex = INDEX_NONE;
	if(GetSubstrateMaterialInputIndex(OutputIndex, InputIndex))
	{
		Inputs[InputIndex].Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, Inputs[InputIndex].OutputIndex);
	}
}

FSubstrateOperator* UMaterialExpressionSetMaterialAttributes::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, UMaterialExpression* Parent, int32 OutputIndex)
{
	int32 InputIndex = INDEX_NONE;
	if (GetSubstrateMaterialInputIndex(OutputIndex, InputIndex))
	{
		return Inputs[InputIndex].Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, Inputs[InputIndex].OutputIndex);
	}
	return nullptr;
}

void UMaterialExpressionSetMaterialAttributes::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Allows assigning values to specific inputs on a material attributes pin. Any unconnected inputs will be unchanged."), 40, OutToolTip);
}

void UMaterialExpressionSetMaterialAttributes::PreEditChange(FProperty* PropertyAboutToChange)
{
	// Backup attribute array so we can re-connect pins
	PreEditAttributeSetTypes = AttributeSetTypes;

	Super::PreEditChange(PropertyAboutToChange);
}

void UMaterialExpressionSetMaterialAttributes::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(UMaterialExpressionSetMaterialAttributes, AttributeSetTypes))
	{
		const int32 EditedAttributeIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
		SyncMaterialAttributePins(this, AttributeSetTypes, PreEditAttributeSetTypes, EditedAttributeIndex, Inputs, EGPD_Input);
	}

	Super::PostEditChangeProperty( PropertyChangedEvent );
}

void UMaterialExpressionSetMaterialAttributes::PostLoad()
{
	Super::PostLoad();

	// Repair serialized attributes: assets can be saved with the input pins out of sync with the attribute list, and consumers index Inputs[PinIndex + 1]
	if (Inputs.Num() != AttributeSetTypes.Num() + 1)
	{
		UE_LOGF(LogMaterial, Warning, "%ls: input pins (%d) did not match the attribute list (%d) and were rebuilt; check connections to this node.", *GetPathName(), Inputs.Num(), AttributeSetTypes.Num());
		Inputs.SetNum(AttributeSetTypes.Num() + 1);
	}

	// Make sure all inputs have up to date display names
	for (int32 i = 1; i < Inputs.Num(); ++i)
	{
		Inputs[i].InputName = FName(*FMaterialAttributeDefinitionMap::GetDisplayNameForMaterial(AttributeSetTypes[i - 1], Material).ToString());
	}
}

int32 UMaterialExpressionSetMaterialAttributes::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// Use the new base color as preview if specified
	int32 InputIndex = 0;
	for (const FGuid& AttributeType : AttributeSetTypes)
	{
		EMaterialProperty MaterialProperty = FMaterialAttributeDefinitionMap::GetProperty(AttributeType);
		if (MaterialProperty == MP_BaseColor && Inputs.Num() > (InputIndex + 1))
		{
			FExpressionInput BaseColorInput = Inputs[InputIndex + 1]; // +1 because first element is always material attribute input

			// Trace the base color expression to use as preview
			FExpressionInput BaseColorTraced = BaseColorInput.GetTracedInput();
			UMaterialExpression* BaseColorExpression = BaseColorTraced.Expression;
			if (BaseColorExpression)
			{
				return BaseColorInput.Compile(Compiler);
			}
		}
		InputIndex++;
	}

	// Otherwise display the one from the material attribute input
	if(Inputs.Num() > 0)
	{
		FExpressionInput MaterialAttributeInput = Inputs[0];
		FExpressionInput MaterialAttributeTraced = MaterialAttributeInput.GetTracedInput();
		UMaterialExpression* MaterialAttributeExpression = MaterialAttributeTraced.Expression;
		if (MaterialAttributeExpression)
		{
			// Material attributes "Compile" will return the value of the current attribute at the top of the compiler stack. By default it is EmissiveColor, so can be just black.
			// Instead we use BaseColor as a better preview representative for material attributes.
			return MaterialAttributeExpression->CompilePreview(Compiler, MaterialAttributeInput.OutputIndex);
		}
	}

	// Otherwise black color
	return Compiler->Constant3(0, 0, 0);
}

#endif // WITH_EDITOR

// -----

#if WITH_EDITOR
static inline bool AllowSkipAlphaComputationForMaterialBlend()
{
	return GAllowSkipAlphaComputationForMaterialBlend;
}

int32 FMaterialExpressionBlendMaterialAttributesTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBlendMaterialAttributes& Blend = GetOwner();
	const FGuid AttributeID = Compiler->GetMaterialAttribute();

	// Blending is optional, can skip on a per-node basis
	EMaterialAttributeBlend::Type BlendType;
	EShaderFrequency AttributeFrequency = FMaterialAttributeDefinitionMap::GetShaderFrequency(AttributeID);

	switch (AttributeFrequency)
	{
	case SF_Vertex:	BlendType = Blend.VertexAttributeBlendType;	break;
	case SF_Pixel:	BlendType = Blend.PixelAttributeBlendType;	break;
	default:
		return Compiler->Errorf(TEXT("Attribute blending for shader frequency %i not implemented."), AttributeFrequency);
	}

	switch (BlendType)
	{
	case EMaterialAttributeBlend::UseA:
	{
		int32 CodeChunk = Blend.A.CompileWithDefault(Compiler, AttributeID);
		return CodeChunk;
	}
	case EMaterialAttributeBlend::UseB:
	{
		int32 CodeChunk = Blend.B.CompileWithDefault(Compiler, AttributeID);
		return CodeChunk;
	}
	default:
		check(BlendType == EMaterialAttributeBlend::Blend);
	}

	// Allow custom blends or fallback to standard interpolation
	int32 ResultA = Blend.A.CompileWithDefault(Compiler, AttributeID);
	int32 ResultB = Blend.B.CompileWithDefault(Compiler, AttributeID);
	if (AllowSkipAlphaComputationForMaterialBlend() && (ResultA == ResultB))
	{
		return ResultA;
	}

	int32 ResultAlpha = Blend.Alpha.Compile(Compiler);

	MaterialAttributeBlendFunction BlendFunction = FMaterialAttributeDefinitionMap::GetBlendFunction(AttributeID);
	if (BlendFunction)
	{
		return BlendFunction(Compiler, ResultA, ResultB, ResultAlpha);
	}
	else
	{
		return Compiler->Lerp(ResultA, ResultB, ResultAlpha);
	}
}

//
//	UMaterialExpressionMaterialAttributeLayers
//
UMaterialExpressionMaterialAttributeLayers::UMaterialExpressionMaterialAttributeLayers(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)	
{
	DefaultLayers.AddDefaultBackgroundLayer();
	
	CachedInputs.Empty();
	CachedInputs.Push(&Input);
}

void UMaterialExpressionMaterialAttributeLayers::PostLoad()
{
	Super::PostLoad();

	for (UMaterialFunctionInterface* Layer : DefaultLayers.Layers)
	{
		if (Layer)
		{
			Layer->ConditionalPostLoad();
		}
	}

	for (UMaterialFunctionInterface* Blend : DefaultLayers.Blends)
	{
		if (Blend)
		{
			Blend->ConditionalPostLoad();
		}
	}

	RebuildLayerGraph(false);
}

void UMaterialExpressionMaterialAttributeLayers::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	RebuildLayerGraph(false);

	// The aggregates decide the pin types and whether the ReadOnly pin exists
	const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, PayloadAggregate) &&
		MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnlyAggregate))
	{
		return;
	}

	// The graph only syncs inputs that have a pin, so the hidden ReadOnly pin would keep its link after the source is deleted.
	// The property edit transaction already holds this node, so undo restores the link.
	if (MemberPropertyName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnlyAggregate) && !ReadOnlyAggregate)
	{
		Modify();
		ReadOnly.Expression = nullptr;
		ReadOnly.OutputIndex = 0;
	}

	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GraphNode->ReconstructNode();
	}
}

UE::MaterialLayers::FLayerSignature UMaterialExpressionMaterialAttributeLayers::GetSignature() const
{
	UE::MaterialLayers::FLayerSignature Signature;
	Signature.Payload = PayloadAggregate;
	Signature.ReadOnly = ReadOnlyAggregate;
	return Signature;
}

bool UMaterialExpressionMaterialAttributeLayers::IsReadOnlyInputActive() const
{
	return ReadOnlyAggregate && ReadOnly.GetTracedInput().Expression;
}

UMaterialExpressionMaterialAttributeLayers* UMaterialExpressionMaterialAttributeLayers::FindInMaterial(UMaterialInterface const* InMaterial)
{
	UMaterial const* BaseMaterial = InMaterial ? InMaterial->GetMaterial() : nullptr;
	if (!BaseMaterial)
	{
		return nullptr;
	}

	for (UMaterialExpression* Expression : BaseMaterial->GetPartial<FMaterialBuildData>().GetExpressions())
	{
		if (UMaterialExpressionMaterialAttributeLayers* LayersExpression = Cast<UMaterialExpressionMaterialAttributeLayers>(Expression))
		{
			return LayersExpression;
		}
	}
	return nullptr;
}
#endif // WITH_EDITOR

#if WITH_EDITOR
void UMaterialExpressionMaterialAttributeLayers::RebuildLayerGraph(bool bReportErrors)
{
	{
		const TArray<UMaterialFunctionInterface*>& Layers = GetLayers();
		const TArray<UMaterialFunctionInterface*>& Blends = GetBlends();
		const TArray<bool>& LayerStates = GetLayerStates();
	
		// Pre-populate callers, we maintain these transient objects to avoid
		// heavy UObject recreation as the graphs are frequently rebuilt
		while (LayerCallers.Num() < Layers.Num())
		{
			LayerCallers.Add(NewObject<UMaterialExpressionMaterialFunctionCall>(GetTransientPackage()));
		}
		while (BlendCallers.Num() < Blends.Num())
		{
			BlendCallers.Add(NewObject<UMaterialExpressionMaterialFunctionCall>(GetTransientPackage()));
		}

		// Reset graph connectivity
		bIsLayerGraphBuilt = false;
		NumActiveLayerCallers = 0;
		NumActiveBlendCallers = 0;

		if (ValidateLayerConfiguration(nullptr, bReportErrors))
		{
			// Initialize layer function callers
			for (int32 LayerIndex = 0; LayerIndex < Layers.Num(); ++LayerIndex)
			{
				if (Layers[LayerIndex] && LayerStates[LayerIndex])
				{
					int32 CallerIndex = NumActiveLayerCallers;
					LayerCallers[CallerIndex]->MaterialFunction = Layers[LayerIndex];
					LayerCallers[CallerIndex]->FunctionParameterInfo.Association = EMaterialParameterAssociation::LayerParameter;
					LayerCallers[CallerIndex]->FunctionParameterInfo.Index = LayerIndex;
					++NumActiveLayerCallers;

					Layers[LayerIndex]->GetInputsAndOutputs(LayerCallers[CallerIndex]->FunctionInputs, LayerCallers[CallerIndex]->FunctionOutputs);
					for (FFunctionExpressionOutput& FunctionOutput : LayerCallers[CallerIndex]->FunctionOutputs)
					{
						LayerCallers[CallerIndex]->Outputs.Add(FunctionOutput.Output);
					}

					// Optional: Single material attributes input, the base input to the stack
					if (LayerCallers[CallerIndex]->FunctionInputs.Num() > 0)
					{
						if (Input.GetTracedInput().Expression)
						{
							LayerCallers[CallerIndex]->FunctionInputs[0].Input = Input;
						}
					}

					// Recursively run through internal functions to allow connection of inputs/outputs
					LayerCallers[CallerIndex]->UpdateFromFunctionResource();
				}
			}

			for (int32 BlendIndex = 0; BlendIndex < Blends.Num(); ++BlendIndex)
			{
				const int32 LayerIndex = BlendIndex + 1;
				if (Layers[LayerIndex] && LayerStates[LayerIndex])
				{
					int32 CallerIndex = NumActiveBlendCallers;
					++NumActiveBlendCallers;

					if (Blends[BlendIndex])
					{
						BlendCallers[CallerIndex]->MaterialFunction = Blends[BlendIndex];
						BlendCallers[CallerIndex]->FunctionParameterInfo.Association = EMaterialParameterAssociation::BlendParameter;
						BlendCallers[CallerIndex]->FunctionParameterInfo.Index = BlendIndex;

						Blends[BlendIndex]->GetInputsAndOutputs(BlendCallers[CallerIndex]->FunctionInputs, BlendCallers[CallerIndex]->FunctionOutputs);
						for (FFunctionExpressionOutput& FunctionOutput : BlendCallers[CallerIndex]->FunctionOutputs)
						{
							BlendCallers[CallerIndex]->Outputs.Add(FunctionOutput.Output);
						}

						// Recursively run through internal functions to allow connection of inputs/ouputs
						BlendCallers[CallerIndex]->UpdateFromFunctionResource();
					}
					else
					{
						// Empty entries for opaque layers
						BlendCallers[CallerIndex]->MaterialFunction = nullptr;
					}
				}
			}

			// Empty out unused callers
			for (int32 CallerIndex = NumActiveLayerCallers; CallerIndex < LayerCallers.Num(); ++CallerIndex)
			{
				LayerCallers[CallerIndex]->MaterialFunction = nullptr;
			}

			for (int32 CallerIndex = NumActiveBlendCallers; CallerIndex < BlendCallers.Num(); ++CallerIndex)
			{
				BlendCallers[CallerIndex]->MaterialFunction = nullptr;
			}

			// Assemble function chain so each layer blends with the previous
			if (NumActiveLayerCallers >= 2 && NumActiveBlendCallers >= 1)
			{
				if (BlendCallers[0]->MaterialFunction)
				{
					FBlendCallerMAInputs Slots = ResolveBlendCallerMAInputs(BlendCallers[0]);
					if (Slots.Bottom) { Slots.Bottom->Input.Connect(0, LayerCallers[0]); }
					if (Slots.Top) { Slots.Top->Input.Connect(0, LayerCallers[1]); }
				}

				for (int32 LayerIndex = 2; LayerIndex < NumActiveLayerCallers; ++LayerIndex)
				{
					if (BlendCallers[LayerIndex - 1]->MaterialFunction)
					{
						// Active blend input is previous blend or direct layer if previous is opaque
						UMaterialExpressionMaterialFunctionCall* BlendInput = BlendCallers[LayerIndex - 2];
						BlendInput = BlendInput->MaterialFunction ? BlendInput : ToRawPtr(LayerCallers[LayerIndex - 1]);

						FBlendCallerMAInputs Slots = ResolveBlendCallerMAInputs(BlendCallers[LayerIndex - 1]);
						if (Slots.Bottom) { Slots.Bottom->Input.Connect(0, BlendInput); }
						if (Slots.Top) { Slots.Top->Input.Connect(0, LayerCallers[LayerIndex]); }
					}
				}
			}
			bIsLayerGraphBuilt = true;
		}
	}	
	
	if (!bIsLayerGraphBuilt && bReportErrors)
	{
		UE_LOGF(LogMaterial, Warning, "Failed to build layer graph for %ls.", Material ? *(Material->GetName()) : TEXT("Unknown"));
	}
}

void UMaterialExpressionMaterialAttributeLayers::OverrideLayerGraph(const FMaterialLayersFunctions* OverrideLayers)
{
	if (ParamLayers != OverrideLayers)
	{
		ParamLayers = OverrideLayers;
		RebuildLayerGraph(false);
	}
}


void UMaterialExpressionMaterialAttributeLayers::LogError(FMaterialCompiler* Compiler, const TCHAR* Format, ...)
{
	TStringBuilder<256> Builder;
	Builder.Append(TEXT("LayerValidation:"));
	va_list Args;
	va_start(Args, Format);
	const TCHAR* ErrorMsg = *Builder.AppendV(Format, Args);
	va_end(Args);

	if (Compiler)
	{
		Compiler->Errorf(TEXT("%s"), ErrorMsg);
	}
	else
	{
		UE_LOGF(LogMaterial, Warning, "%ls", ErrorMsg);
	}
}

UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(UMaterialExpressionMaterialFunctionCall* Blend)
{
	return Blend ? ResolveBlendCallerMAInputs(MakeArrayView(Blend->FunctionInputs)) : FBlendCallerMAInputs{};
}

UMaterialExpressionMaterialAttributeLayers::FBlendCallerMAInputs UMaterialExpressionMaterialAttributeLayers::ResolveBlendCallerMAInputs(TArrayView<FFunctionExpressionInput> BlendFunctionInputs)
{
	const UE::MaterialLayers::FBlendPayloadInputs Inputs = UE::MaterialLayers::ResolveBlendPayloadInputs(BlendFunctionInputs);
	FBlendCallerMAInputs Result;
	Result.Bottom = Inputs.Bottom;
	Result.Top = Inputs.Top;
	return Result;
}

bool UMaterialExpressionMaterialAttributeLayers::ValidateLayerConfiguration(FMaterialCompiler* Compiler, bool bReportErrors)
{
	return ValidateLayerConfiguration(ParamLayers ? *ParamLayers : DefaultLayers, Compiler, bReportErrors);
}

bool UMaterialExpressionMaterialAttributeLayers::ValidateLayerConfiguration(const FMaterialLayersFunctions& InLayers, FMaterialCompiler* Compiler, bool bReportErrors, TArray<FString>* OutErrors) const
{
#define COMPILER_OR_LOG_ERROR(Format, ...)				\
	if (bReportErrors)									\
	{													\
		LogError(Compiler, Format, ##__VA_ARGS__);		\
	}													\
	if (OutErrors)										\
	{													\
		OutErrors->Add(FString::Printf(Format, ##__VA_ARGS__));	\
	}

	const TArray<UMaterialFunctionInterface*>& Layers = InLayers.Layers;
	const TArray<UMaterialFunctionInterface*>& Blends = InLayers.Blends;
	const TArray<bool>& LayerStates = InLayers.EditorOnly.LayerStates;
	const UE::MaterialLayers::FLayerSignature Signature = GetSignature();

	// The read-only input is passed alongside the payload, it does not count towards the payload inputs
	auto CountPayloadInputs = [](UMaterialFunctionInterface* InFunction)
	{
		TArray<UMaterialExpressionFunctionInput*> InputExpressions;
		UE::MaterialBuild::GetAllExpressionsOfType<UMaterialExpressionFunctionInput>(*InFunction, InputExpressions, false);
		return Algo::CountIf(InputExpressions, [](UMaterialExpressionFunctionInput const* InInput)
		{
			return InInput->BlendInputRelevance != EBlendInputRelevance::ReadOnly;
		});
	};

	bool bIsValid = true;
	const int32 NumLayers = Layers.Num();
	const int32 NumBlends = Blends.Num();

	int32 NumActiveLayers = 0;
	int32 NumActiveBlends = 0;

	for (int32 LayerIndex = 0; LayerIndex < NumLayers; ++LayerIndex)
	{
		UMaterialFunctionInterface* Layer = Layers[LayerIndex];
		
		if (Layer)
		{
			if (Layer->GetMaterialFunctionUsage() != EMaterialFunctionUsage::MaterialLayer)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s, not set for layer usage."), LayerIndex, *Layer->GetName());
				bIsValid = false;
			}
			else if (UMaterialFunctionInstance* InstanceLayer = Cast<UMaterialFunctionInstance>(Layer))
			{
				if (!InstanceLayer->Parent)
				{
					COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s, layer instance has no parent set."), LayerIndex, *Layer->GetName());
					bIsValid = false;
				}
			}
			else if (CountPayloadInputs(Layer) > AcceptableNumLayerMAInputs)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s, must have one MaterialAttributes input only."), LayerIndex, *Layer->GetName());
				bIsValid = false;
			}

			FText SignatureError;
			if (!UE::MaterialLayers::MatchesSignature(Layer, Signature, false, SignatureError))
			{
				COMPILER_OR_LOG_ERROR(TEXT("Layer %i, %s: %s"), LayerIndex, *Layer->GetName(), *SignatureError.ToString());
				bIsValid = false;
			}

			if (LayerStates[LayerIndex])
			{
				++NumActiveLayers;
			}
		}
	}

	for (int32 BlendIndex = 0; BlendIndex < NumBlends; ++BlendIndex)
	{
		UMaterialFunctionInterface* Blend = Blends[BlendIndex];
		
		if (Blend)
		{
			if (Blend->GetMaterialFunctionUsage() != EMaterialFunctionUsage::MaterialLayerBlend)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s, not set for layer blend usage."), BlendIndex, *Blend->GetName());
				bIsValid = false;
			}
			else if (UMaterialFunctionInstance* InstanceBlend = Cast<UMaterialFunctionInstance>(Blend))
			{
				if (!InstanceBlend->Parent)
				{
					COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s, layer instance has no parent set."), BlendIndex, *Blend->GetName());
					bIsValid = false;
				}
			}
			else if (CountPayloadInputs(Blend) != AcceptableNumBlendMAInputs)
			{
				COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s, must have two MaterialAttributes inputs."), BlendIndex, *Blend->GetName());
				bIsValid = false;
			}

			FText SignatureError;
			if (!UE::MaterialLayers::MatchesSignature(Blend, Signature, true, SignatureError))
			{
				COMPILER_OR_LOG_ERROR(TEXT("Blend %i, %s: %s"), BlendIndex, *Blend->GetName(), *SignatureError.ToString());
				bIsValid = false;
			}
		}
		
		// Null blends signify an opaque layer so count as valid for the sake of graph validation
		if (Layers[BlendIndex+1] && LayerStates[BlendIndex+1])
		{
			++NumActiveBlends;
		}
	}

	bool bValidGraphLayout = 
		(NumActiveLayers == 0 && NumActiveBlends == 0)		// Pass-through
		|| (NumActiveLayers == 1 && NumActiveBlends == 0)						// Single layer
		|| (NumActiveLayers >= 2 && NumActiveBlends == NumActiveLayers - 1);	// Blend graph

	if (!bValidGraphLayout)
	{
		COMPILER_OR_LOG_ERROR(TEXT("Invalid number of layers (%i) or blends (%i) assigned."), NumActiveLayers, NumActiveBlends);
		bIsValid = false;
	}

	if (Compiler && Compiler->GetCurrentFunctionStackDepth() > 1)
	{
		COMPILER_OR_LOG_ERROR(TEXT("Layer expressions cannot be used within a material function."));
		bIsValid = false;
	}

	return bIsValid;

#undef COMPILER_OR_LOG_ERROR
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
bool UMaterialExpressionMaterialAttributeLayers::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	const TArray<UMaterialFunctionInterface*>& Layers = GetLayers();
	const TArray<UMaterialFunctionInterface*>& Blends = GetBlends();

	for (auto* Layer : Layers)
	{
		if (Layer)
		{		
			if (!Layer->IterateDependentFunctions(Predicate))
			{
				return false;
			}
			if (!Predicate(Layer))
			{
				return false;
			}
		}
	}

	for (auto* Blend : Blends)
	{
		if (Blend)
		{
			if (!Blend->IterateDependentFunctions(Predicate))
			{
				return false;
			}
			if (!Predicate(Blend))
			{
				return false;
			}
		}
	}
	return true;
}

void UMaterialExpressionMaterialAttributeLayers::GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
{
	IterateDependentFunctions([&DependentFunctions](UMaterialFunctionInterface* MaterialFunction) -> bool
	{
		DependentFunctions.AddUnique(MaterialFunction);
		return true;
	});
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
UMaterialFunctionInterface* UMaterialExpressionMaterialAttributeLayers::GetParameterAssociatedFunction(const FHashedMaterialParameterInfo& ParameterInfo) const
{
	check(ParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter);

	// Grab the associated layer or blend
	UMaterialFunctionInterface* LayersFunction = nullptr;

	if (ParameterInfo.Association == EMaterialParameterAssociation::LayerParameter)
	{
		const TArray<UMaterialFunctionInterface*>& Layers = GetLayers();
		if (Layers.IsValidIndex(ParameterInfo.Index))
		{
			LayersFunction = Layers[ParameterInfo.Index];
		}
	}
	else if (ParameterInfo.Association == EMaterialParameterAssociation::BlendParameter)
	{
		const TArray<UMaterialFunctionInterface*>& Blends = GetBlends();
		if (Blends.IsValidIndex(ParameterInfo.Index))
		{
			LayersFunction = Blends[ParameterInfo.Index];
		}
	}

	return LayersFunction;
}

int32 UMaterialExpressionMaterialAttributeLayers::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	static constexpr TCHAR NewTranslatorRequiredError[] = TEXT("Material Attribute Layers: the payload aggregate and the ReadOnly input require the new material translator.");
	if (PayloadAggregate || IsReadOnlyInputActive())
	{
		return Compiler->Errorf(NewTranslatorRequiredError);
	}

	int32 Result = INDEX_NONE;

	const FMaterialLayersFunctions* OverrideLayers = Compiler->GetMaterialLayers();
	OverrideLayerGraph(OverrideLayers);

	// Legacy never passes the read-only data and wires the Input pin into a layer's first input, which may be the read-only one
	auto DeclaresReadOnlyInput = [](TArray<TObjectPtr<UMaterialExpressionMaterialFunctionCall>> const& InCallers, int32 InNumActiveCallers)
	{
		for (int32 CallerIndex = 0; CallerIndex < InNumActiveCallers; ++CallerIndex)
		{
			UMaterialExpressionMaterialFunctionCall* Caller = InCallers[CallerIndex];
			if (Caller->MaterialFunction && UE::MaterialLayers::FindReadOnlyInput(Caller->FunctionInputs))
			{
				return true;
			}
		}
		return false;
	};

	if (DeclaresReadOnlyInput(LayerCallers, NumActiveLayerCallers) || DeclaresReadOnlyInput(BlendCallers, NumActiveBlendCallers))
	{
		Result = Compiler->Errorf(NewTranslatorRequiredError);
	}
	else if (ValidateLayerConfiguration(Compiler, true) && bIsLayerGraphBuilt)
	{
		if (NumActiveBlendCallers > 0 && BlendCallers[NumActiveBlendCallers-1]->MaterialFunction)
		{
			// Multiple blended layers
			Result = BlendCallers[NumActiveBlendCallers-1]->Compile(Compiler, 0);
		}
		else if (NumActiveLayerCallers > 0 && LayerCallers[NumActiveLayerCallers-1]->MaterialFunction)
		{
			// Single layer
			Result = LayerCallers[NumActiveLayerCallers-1]->Compile(Compiler, 0);
		}
		else if (NumActiveLayerCallers == 0)
		{
			// Pass-through
			const FGuid AttributeID = Compiler->GetMaterialAttribute();
			if (Input.GetTracedInput().Expression)
			{
				Result = Input.CompileWithDefault(Compiler, AttributeID);
			}
			else
			{
				Result = FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, AttributeID);
			}
		}
		else
		{
			// Error on unknown mismatch
			Result = Compiler->Errorf(TEXT("Unknown error occurred on validated layers."));
		}
	}
	else
	{
		// Error on unknown mismatch
		Result = Compiler->Errorf(TEXT("Failed to validate layer configuration."));
	}

	OverrideLayerGraph(nullptr);

	return Result;
}

void UMaterialExpressionMaterialAttributeLayers::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Material Attribute Layers"));
}

void UMaterialExpressionMaterialAttributeLayers::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	checkf(Analysis.GetAssociation() == GlobalParameter, TEXT("UMaterialExpressionMaterialAttributeLayers can't be nested"));
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	// Only a single layers expression is allowed/expected...creating additional layer expression will cause a compile error
	if (!Data.bHasMaterialLayers)
	{
		const FMaterialLayersFunctions* LayerOverrides = Analysis.GetLayerOverrides();
		const FMaterialLayersFunctions& Layers = LayerOverrides ? *LayerOverrides : DefaultLayers;
		Analysis.AnalyzeLayerFunctions(Layers);

		// TODO(?) - Layers for MIs are currently duplicated here and in FStaticParameterSet
		Data.bHasMaterialLayers = true;
		Data.MaterialLayers = Layers.GetRuntime();
		Data.EditorOnlyData->MaterialLayers = Layers.EditorOnly;
		FMaterialLayersFunctions::Validate(Data.MaterialLayers, Data.EditorOnlyData->MaterialLayers);
		RebuildLayerGraph(false);
	}
}

void UMaterialExpressionMaterialAttributeLayers::GetExpressionToolTip(TArray<FString>& OutToolTip) 
{
	ConvertToMultilineToolTip(TEXT("Evaluates the active material layer stack and outputs the merged attributes."), 40, OutToolTip);
}

FName UMaterialExpressionMaterialAttributeLayers::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 1)
	{
		return GET_MEMBER_NAME_CHECKED(UMaterialExpressionMaterialAttributeLayers, ReadOnly);
	}
	return NAME_None;
}

FExpressionInput* UMaterialExpressionMaterialAttributeLayers::GetInput(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return &Input;
	}
	if (InputIndex == 1 && ReadOnlyAggregate)
	{
		return &ReadOnly;
	}
	return nullptr;
}

TArrayView<FExpressionInput*> UMaterialExpressionMaterialAttributeLayers::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Push(&Input);
	if (ReadOnlyAggregate)
	{
		CachedInputs.Push(&ReadOnly);
	}
	return CachedInputs;
}

EMaterialValueType UMaterialExpressionMaterialAttributeLayers::GetInputValueType(int32 InputIndex)
{
	// An aggregate pin has no material value type, as on aggregate function inputs
	if (InputIndex == 1 || PayloadAggregate)
	{
		return MCT_Unknown;
	}
	return MCT_MaterialAttributes;
}

EMaterialValueType UMaterialExpressionMaterialAttributeLayers::GetOutputValueType(int32 OutputIndex)
{
	if (PayloadAggregate)
	{
		return MCT_Unknown;
	}
	return Super::GetOutputValueType(OutputIndex);
}

bool UMaterialExpressionMaterialAttributeLayers::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return PayloadAggregate == nullptr;
}

//
//	UMaterialExpressionLayerStack
//
FMaterialLayerInput::FMaterialLayerInput()
	: InputType(FunctionInput_MAX)
{
}

FString FMaterialLayerInput::GetInputName() const
{
	if (InputType == FunctionInput_StaticBool || InputType == FunctionInput_MAX)
	{
		return FString();
	}

	const FString TypeString = UMaterialExpressionFunctionInput::GetInputTypeDisplayName(InputType);
	if (TypeString.IsEmpty())
	{
		return FString();
	}
	return FString::Printf(TEXT("%s (%s)"), *InputName.ToString(), *TypeString);
}

int32 UMaterialExpressionLayerStack::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->Errorf(TEXT("%s"), RemovedError);
}

void UMaterialExpressionLayerStack::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Layer Stack (Removed)"));
}

void UMaterialExpressionLayerStack::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(RemovedError, 40, OutToolTip);
}

FName UMaterialExpressionLayerStack::GetInputName(int32 InputIndex) const
{
	return LayerInputs.IsValidIndex(InputIndex) ? FName(LayerInputs[InputIndex].GetInputName()) : NAME_None;
}

FExpressionInput* UMaterialExpressionLayerStack::GetInput(int32 InputIndex)
{
	return LayerInputs.IsValidIndex(InputIndex) ? &LayerInputs[InputIndex] : nullptr;
}

TArrayView<FExpressionInput*> UMaterialExpressionLayerStack::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(LayerInputs.Num());
	for (FMaterialLayerInput& LayerInput : LayerInputs)
	{
		CachedInputs.Push(&LayerInput);
	}
	return CachedInputs;
}

EMaterialValueType UMaterialExpressionLayerStack::GetInputValueType(int32 InputIndex)
{
	return LayerInputs.IsValidIndex(InputIndex) ? UMaterialExpressionFunctionInput::GetMaterialTypeFromInputType(LayerInputs[InputIndex].InputType) : MCT_Unknown;
}

int32 FMaterialExpressionFloatToUIntTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFloatToUInt& FloatToUInt = GetOwner();
	if (!FloatToUInt.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing FloatToUInt input"));
	}

	int32 Value = FloatToUInt.Input.Compile(Compiler);
	switch (FloatToUInt.Mode)
	{
		case EFloatToIntMode::Truncate: Value = Compiler->Truncate(Value); break;
		case EFloatToIntMode::Floor: Value = Compiler->Floor(Value); break;
		case EFloatToIntMode::Round: Value = Compiler->Round(Value); break;
		case EFloatToIntMode::Ceil: Value = Compiler->Ceil(Value); break;
		default: check(false);
	}
	
	EMaterialValueType Type = Compiler->GetParameterType(Value);
	int NumComponents = GetNumComponents(Type);
	if (NumComponents <= 0 || NumComponents > 4)
	{
		return Compiler->Errorf(TEXT("Input FloatToUInt is not a scalar or vector"));
	}

	static const EMaterialValueType UIntTypes[] = { MCT_UInt1, MCT_UInt2, MCT_UInt3, MCT_UInt4 };
	return Compiler->ForceCast(Value, UIntTypes[NumComponents - 1]);
}


#endif // WITH_EDITOR


// -----
#if WITH_EDITOR
int32 FMaterialExpressionUIntToFloatTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionUIntToFloat& UIntToFloat = GetOwner();
 	if (!UIntToFloat.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing UIntToFloat input"));
	}

	int32 Value = UIntToFloat.Input.Compile(Compiler);
	if (Value == INDEX_NONE)
	{
		return INDEX_NONE;
	}
	EMaterialValueType Type = Compiler->GetParameterType(Value);
	int NumComponents = GetNumComponents(Type);
	if (NumComponents <= 0 || NumComponents > 4)
	{
		return Compiler->Errorf(TEXT("Input FloatToUInt is not a scalar or vector"));
	}

	static const EMaterialValueType FloatTypes[] = { MCT_Float1, MCT_Float2, MCT_Float3, MCT_Float4 };
	return Compiler->ForceCast(Value, FloatTypes[NumComponents - 1]);
}


#endif // WITH_EDITOR


// -----
#if WITH_EDITOR
int32 FMaterialExpressionFloorTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFloor& Floor = GetOwner();
	if(!Floor.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Floor input"));
	}

	return Compiler->Floor(Floor.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionCeilTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionCeil& Ceil = GetOwner();
	if(!Ceil.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Ceil input"));
	}
	return Compiler->Ceil(Ceil.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionRound
//
#if WITH_EDITOR
int32 FMaterialExpressionRoundTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRound& Round = GetOwner();
	if(!Round.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Round input"));
	}
	return Compiler->Round(Round.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionTruncate
//
#if WITH_EDITOR
int32 FMaterialExpressionTruncateTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTruncate& Truncate = GetOwner();
	if(!Truncate.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Truncate input"));
	}
	return Compiler->Truncate(Truncate.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionSign
//
#if WITH_EDITOR
int32 FMaterialExpressionSignTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSign& Sign = GetOwner();
	if(!Sign.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Sign input"));
	}
	return Compiler->Sign(Sign.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionFmod
//
#if WITH_EDITOR
int32 FMaterialExpressionFmodTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFmod& Fmod = GetOwner();
	if (!Fmod.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Fmod input A"));
	}
	if (!Fmod.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Fmod input B"));
	}
	return Compiler->Fmod(Fmod.A.Compile(Compiler), Fmod.B.Compile(Compiler));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionModulo
//
#if WITH_EDITOR
int32 FMaterialExpressionModuloTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionModulo& Modulo = GetOwner();
	if (!Modulo.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Modulo input A"));
	}
	if (!Modulo.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Modulo input B"));
	}
	return Compiler->Modulo(Modulo.A.Compile(Compiler), Modulo.B.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionFracTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFrac& Frac = GetOwner();
	if(!Frac.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Frac input"));
	}

	return Compiler->Frac(Frac.Input.Compile(Compiler));
}

int32 FMaterialExpressionDesaturationTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDesaturation& Desaturation = GetOwner();
	if(!Desaturation.Input.GetTracedInput().Expression)
		return Compiler->Errorf(TEXT("Missing Desaturation input"));

	int32 Color = Compiler->ForceCast(Desaturation.Input.Compile(Compiler), MCT_Float3, MFCF_ExactMatch|MFCF_ReplicateValue),
		Grey = Compiler->Dot(Color,Compiler->Constant3(Desaturation.LuminanceFactors.R,Desaturation.LuminanceFactors.G,Desaturation.LuminanceFactors.B));

	if(Desaturation.Fraction.GetTracedInput().Expression)
		return Compiler->Lerp(Color,Grey,Desaturation.Fraction.Compile(Compiler));
	else
		return Grey;
}

//
//	UMaterialExpressionVectorParameter
//
int32 FMaterialExpressionVectorParameterTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionVectorParameter& Parameter = GetOwner();
	if (Parameter.bUseCustomPrimitiveData)
	{
		if (Parameter.Material && Parameter.Material->MaterialDomain == MD_UI)
		{
			return UE::Materials::CompilerError(Parameter, Compiler, CPD_UI_ErrorMessage);
		}

		return Compiler->CustomPrimitiveData(Parameter.PrimitiveDataIndex, MCT_Float4);
	}
	else
	{
		return Compiler->VectorParameter(Parameter.ParameterName,Parameter.DefaultValue);
	}
}

//
//	UMaterialExpressionDoubleVectorParameter
//
UMaterialExpressionDoubleVectorParameter::UMaterialExpressionDoubleVectorParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("XYZ"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("X"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Y"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Z"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("W"), 1, 0, 0, 0, 1));
#endif // WITH_EDITORONLY_DATA
}

int32 UMaterialExpressionDoubleVectorParameter::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->NumericParameter(EMaterialParameterType::DoubleVector, ParameterName, DefaultValue);
}

void UMaterialExpressionDoubleVectorParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(
		TEXT("Param (%.3g,%.3g,%.3g,%.3g)"),
		DefaultValue.X,
		DefaultValue.Y,
		DefaultValue.Z,
		DefaultValue.W));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
bool UMaterialExpressionDoubleVectorParameter::SetParameterValue(FName InParameterName, FVector4d InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (DefaultValue != InValue)
		{
			DefaultValue = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
			}
		}
		return true;
	}
	return false;
}

void UMaterialExpressionDoubleVectorParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue))
	{
		// Callback into the editor
		FEditorSupportDelegates::NumericParameterDefaultChanged.Broadcast(this, EMaterialParameterType::DoubleVector, ParameterName, DefaultValue);
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

//
//	UMaterialExpressionChannelMaskParameter
//
UMaterialExpressionChannelMaskParameter::UMaterialExpressionChannelMaskParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	bShowMaskColorsOnPin = false;
#endif

	// Default mask to red channel
	DefaultValue = FLinearColor(1.0f, 0.0f, 0.0f, 0.0f);
}

bool UMaterialExpressionChannelMaskParameter::SetParameterValue(FName InParameterName, FLinearColor InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (DefaultValue != InValue)
		{
			// Update value
			DefaultValue = InValue;

			// Update enum
			if (DefaultValue.R > 0.0f)
			{
				MaskChannel = EChannelMaskParameterColor::Red;
			}
			else if (DefaultValue.G > 0.0f)
			{
				MaskChannel = EChannelMaskParameterColor::Green;
			}
			else if (DefaultValue.B > 0.0f)
			{
				MaskChannel = EChannelMaskParameterColor::Blue;
			}
			else
			{
				MaskChannel = EChannelMaskParameterColor::Alpha;
			}

			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
				SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MaskChannel));
			}
		}

		return true;
	}

	return false;
}

void UMaterialExpressionChannelMaskParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();

	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MaskChannel))
	{
		// Update internal value
		switch (MaskChannel)
		{
		case EChannelMaskParameterColor::Red:
			DefaultValue = FLinearColor(1.0f, 0.0f, 0.0f, 0.0f); break;
		case EChannelMaskParameterColor::Green:
			DefaultValue = FLinearColor(0.0f, 1.0f, 0.0f, 0.0f); break;
		case EChannelMaskParameterColor::Blue:
			DefaultValue = FLinearColor(0.0f, 0.0f, 1.0f, 0.0f); break;
		default:
			DefaultValue = FLinearColor(0.0f, 0.0f, 0.0f, 1.0f); break;
		}

		FEditorSupportDelegates::NumericParameterDefaultChanged.Broadcast(this, EMaterialParameterType::Vector, ParameterName, DefaultValue);
	}
	else if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue))
	{
		// If the vector parameter was updated, the enum needs to match and we assert the values are valid
		if (DefaultValue.R > 0.0f)
		{
			MaskChannel = EChannelMaskParameterColor::Red;
			DefaultValue = FLinearColor(1.0f, 0.0f, 0.0f, 0.0f);
		}
		else if (DefaultValue.G > 0.0f)
		{
			MaskChannel = EChannelMaskParameterColor::Green;
			DefaultValue = FLinearColor(0.0f, 1.0f, 0.0f, 0.0f);
		}
		else if (DefaultValue.B > 0.0f)
		{
			MaskChannel = EChannelMaskParameterColor::Blue;
			DefaultValue = FLinearColor(0.0f, 0.0f, 1.0f, 0.0f);
		}
		else
		{
			MaskChannel = EChannelMaskParameterColor::Alpha;
			DefaultValue = FLinearColor(0.0f, 0.0f, 0.0f, 1.0f);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionChannelMaskParameter::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing mask input"));
	}

	int32 Ret = Input.Compile(Compiler);
	Ret = Compiler->ForceCast(Ret, MCT_Float4, MFCF_ForceCast);

	if (Ret != INDEX_NONE)
	{
		// Internally this mask is a simple dot product, the mask is stored as a vector parameter
		int32 Param = Compiler->VectorParameter(ParameterName, DefaultValue);
		Ret = Compiler->Dot(Ret, Param);
	}
	else
	{
		Ret = Compiler->Errorf(TEXT("Failed to compile mask input"));
	}
	
	return Ret;
}

const TCHAR* GetChannelMaskParameterName(TEnumAsByte<EChannelMaskParameterColor::Type> InMaskChannel)
{
	const TCHAR* Output = nullptr;
	switch (InMaskChannel)
	{
	case EChannelMaskParameterColor::Red:
		Output = TEXT("Red"); break;
	case EChannelMaskParameterColor::Green:
		Output = TEXT("Green"); break;
	case EChannelMaskParameterColor::Blue:
		Output = TEXT("Blue"); break;
	case EChannelMaskParameterColor::Alpha:
		Output = TEXT("Alpha"); break;
	default:
		checkf(false, TEXT("Invalid MaskChannel %d"), EnumToUnderlyingType(InMaskChannel)); break;
	}

	return Output;
}

void UMaterialExpressionChannelMaskParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	const TCHAR* MaskName = GetChannelMaskParameterName(MaskChannel);
	OutCaptions.Add(MaskName);
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionChannelMaskParameter::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	const TCHAR* MaskName = GetChannelMaskParameterName(MaskChannel);
	OutToolTip.Add(TEXT("Outputs the selected channel."));
	OutToolTip.Add(TEXT("Note: This does NOT create new permutations."));
	OutToolTip.Add(FString::Printf(TEXT("Current output: %s "), MaskName));
}

//
//	UMaterialExpressionScalarParameter
//
int32 FMaterialExpressionScalarParameterTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionScalarParameter& Parameter = GetOwner();
	if (Parameter.bUseCustomPrimitiveData)
	{
		if (Parameter.Material && Parameter.Material->MaterialDomain == MD_UI)
		{
			return UE::Materials::CompilerError(Parameter, Compiler, CPD_UI_ErrorMessage);
		}

		return Compiler->CustomPrimitiveData(Parameter.PrimitiveDataIndex, MCT_Float);
	}
	else
	{
		return Compiler->ScalarParameter(Parameter.ParameterName,Parameter.DefaultValue);
	}
}
#endif

//
//	UMaterialExpressionStaticSwitchParameter
//
#if WITH_EDITOR
// Helper: Legacy materials may have a static switch with MaterialAttributes on one branch and a
// non-MaterialAttributes value (e.g. scalar constant) on the other. The UI now prevents creating
// such connections, but they can still exist in serialized data. The non-material attributes is 
// evaluated to a MA instance with that value set to each attribute blindly, causing some attributes 
// to mistakenly be considered connected, which leads to invalid shader layouts.
// Instead, when we detect this mismatch, compile the default expression for all attributes, except BaseColor,
// to mantain functionality for existing materials with this issue.
static int32 CompileStaticSwitchBranch(FExpressionInput& ActiveInput, UMaterialExpression* SwitchExpression, int32 OutputIndex, FMaterialCompiler* Compiler)
{
	const FExpressionInput TracedActive = ActiveInput.GetTracedInput();
	const bool bIsResultMaterialAttributes = SwitchExpression->IsResultMaterialAttributes(OutputIndex, {});
	if (bIsResultMaterialAttributes && TracedActive.IsConnected())
	{
		const bool bIsTracedNotMA = !TracedActive.Expression->IsResultMaterialAttributes(TracedActive.OutputIndex, {});
		const FGuid MaterialAttribute = Compiler->GetMaterialAttribute();
		const EMaterialProperty Property = FMaterialAttributeDefinitionMap::GetProperty(Compiler->GetMaterialAttribute());

		if (bIsTracedNotMA && MaterialAttribute.IsValid() && Property != EMaterialProperty::MP_BaseColor)
		{
			return FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MaterialAttribute);
		}
	}
	return ActiveInput.Compile(Compiler);
}

FExpressionInput* FMaterialExpressionStaticSwitchParameterTranslation::GetEffectiveInput(class FMaterialCompiler* Compiler)
{
	UMaterialExpressionStaticSwitchParameter& SwitchParameter = GetOwner();
	bool bSucceeded;
	const bool bValue = Compiler->GetStaticBoolValue(Compiler->StaticBoolParameter(SwitchParameter.ParameterName, SwitchParameter.DefaultValue), bSucceeded);

	//Both A and B must be connected in a parameter.
	if (!SwitchParameter.A.GetTracedInput().IsConnected())
	{
		Compiler->Errorf(TEXT("Missing A input"));
		bSucceeded = false;
	}

	if (!SwitchParameter.B.GetTracedInput().IsConnected())
	{
		Compiler->Errorf(TEXT("Missing B input"));
		bSucceeded = false;
	}

	if (!bSucceeded)
	{
		return nullptr;
	}
	return bValue ? &SwitchParameter.A : &SwitchParameter.B;
}

int32 FMaterialExpressionStaticSwitchParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionStaticSwitchParameter& SwitchParameter = GetOwner();
	if(SwitchParameter.DynamicBranch)
	{
		int32 V = Compiler->DynamicBoolParameter(SwitchParameter.ParameterName, SwitchParameter.DefaultValue);
		if (V != INDEX_NONE)
		{
			return Compiler->DynamicBranch(V, SwitchParameter.A.Compile(Compiler), SwitchParameter.B.Compile(Compiler));
		}
		else
		{
			if (SwitchParameter.DefaultValue)
			{
				return CompileStaticSwitchBranch(SwitchParameter.A, &SwitchParameter, OutputIndex, Compiler);
			}
			else
			{
				return CompileStaticSwitchBranch(SwitchParameter.B, &SwitchParameter, OutputIndex, Compiler);
			}
		}
	}

	FExpressionInput* EffectiveInput = GetEffectiveInput(Compiler);
	if (EffectiveInput)
	{
		return CompileStaticSwitchBranch(*EffectiveInput, &SwitchParameter, OutputIndex, Compiler);
	}
	return INDEX_NONE;
}

void FMaterialExpressionStaticSwitchParameterTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionStaticSwitchParameter& SwitchParameter = GetOwner();
	// SUBSTRATE_TODO: this is incorrect because we should only use A or B based on GetEffectiveInput, but we have no compiler at this stage so we just gather both.
	if (SwitchParameter.A.GetTracedInput().Expression)
	{
		SwitchParameter.A.GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, SwitchParameter.A.OutputIndex);
	}
	if (SwitchParameter.B.GetTracedInput().Expression)
	{
		SwitchParameter.B.GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, SwitchParameter.B.OutputIndex);
	}
}

FSubstrateOperator* FMaterialExpressionStaticSwitchParameterTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionStaticSwitchParameter& SwitchParameter = GetOwner();
	if (SwitchParameter.DynamicBranch != 0)
	{
		SubstrateTranslatorData.Errorf(TEXT("Static Switch nodes processing Substrate data do not support dynamic branching. The compiler must know the topology when translating HLSL (different branches could have different topologies)."));
		return nullptr;
	}

	FExpressionInput* EffectiveInput = GetEffectiveInput(SubstrateTranslatorData.GetCompilerLegacy());
	if (!EffectiveInput || !EffectiveInput->Expression)
	{
		return nullptr;
	}
	return EffectiveInput->Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, EffectiveInput->OutputIndex);
}


//
//	UMaterialExpressionStaticBoolParameter
//
int32 FMaterialExpressionStaticBoolParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionStaticBoolParameter& BoolParameter = GetOwner();
	return BoolParameter.DynamicBranch ? Compiler->DynamicBoolParameter(BoolParameter.ParameterName, BoolParameter.DefaultValue) : Compiler->StaticBoolParameter(BoolParameter.ParameterName, BoolParameter.DefaultValue);
}

int32 FMaterialExpressionStaticBoolParameterTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return INDEX_NONE;
}

//
//	UMaterialExpressionStaticBool
//
int32 FMaterialExpressionStaticBoolTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->StaticBool(GetOwner().Value);
}

int32 FMaterialExpressionStaticBoolTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return INDEX_NONE;
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionStaticSwitch
//
#if WITH_EDITOR

FExpressionInput* FMaterialExpressionStaticSwitchTranslation::GetEffectiveInput(class FMaterialCompiler* Compiler)
{
	UMaterialExpressionStaticSwitch& StaticSwitch = GetOwner();
	bool bValue = StaticSwitch.DefaultValue;
	if (StaticSwitch.Value.GetTracedInput().Expression)
	{
		bool bSucceeded;
		bValue = Compiler->GetStaticBoolValue(StaticSwitch.Value.Compile(Compiler), bSucceeded);
		if (!bSucceeded)
		{
			return nullptr;
		}
	}

	return bValue ? &StaticSwitch.A : &StaticSwitch.B;
}

int32 FMaterialExpressionStaticSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionStaticSwitch& StaticSwitch = GetOwner();
	int32 V = INDEX_NONE;
	if (StaticSwitch.Value.GetTracedInput().Expression)
	{
		V = StaticSwitch.Value.Compile(Compiler);
	}

	if(V != INDEX_NONE && Compiler->GetParameterType(V) == MCT_Bool)
	{
		return Compiler->DynamicBranch(V, StaticSwitch.A.Compile(Compiler), StaticSwitch.B.Compile(Compiler));
	}

	bool bValue = StaticSwitch.DefaultValue;
	if (V != INDEX_NONE)
	{
		bool bSucceeded;
		bValue = Compiler->GetStaticBoolValue(V, bSucceeded);
		if (!bSucceeded)
		{
			return INDEX_NONE;
		}
	}

	FExpressionInput& ActiveInput = bValue ? StaticSwitch.A : StaticSwitch.B;
	return CompileStaticSwitchBranch(ActiveInput, &StaticSwitch, OutputIndex, Compiler);
}

void FMaterialExpressionStaticSwitchTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionStaticSwitch& StaticSwitch = GetOwner();
	// SUBSTRATE_TODO: this is incorrect because we should only use A or B based on GetEffectiveInput, but we have no compiler at this stage so we just gather both.
	if (StaticSwitch.A.GetTracedInput().Expression)
	{
		StaticSwitch.A.GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, StaticSwitch.A.OutputIndex);
	}
	if (StaticSwitch.B.GetTracedInput().Expression)
	{
		StaticSwitch.B.GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, StaticSwitch.B.OutputIndex);
	}
}

FSubstrateOperator* FMaterialExpressionStaticSwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FExpressionInput* EffectiveInput = GetEffectiveInput(SubstrateTranslatorData.GetCompilerLegacy());
	if (!EffectiveInput || !EffectiveInput->Expression)
	{
		return nullptr;
	}
	return EffectiveInput->Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, EffectiveInput->OutputIndex);
}
#endif

//
//	UMaterialExpressionPreviousFrameSwitch
//
#if WITH_EDITOR
int32 FMaterialExpressionPreviousFrameSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPreviousFrameSwitch& PreviousFrameSwitch = GetOwner();
	if (Compiler->IsCurrentlyCompilingForPreviousFrame())
	{
		return PreviousFrameSwitch.PreviousFrame.Compile(Compiler);
	}
	return PreviousFrameSwitch.CurrentFrame.Compile(Compiler);
}
#endif

//
//	UMaterialExpressionQualitySwitch
//
#if WITH_EDITOR
FExpressionInput* FMaterialExpressionQualitySwitchTranslation::GetEffectiveInput(class FMaterialCompiler* Compiler)
{
	UMaterialExpressionQualitySwitch& QualitySwitch = GetOwner();
	const EMaterialQualityLevel::Type QualityLevelToCompile = Compiler->GetQualityLevel();
	if (QualityLevelToCompile != EMaterialQualityLevel::Num)
	{
		check(QualityLevelToCompile < UE_ARRAY_COUNT(QualitySwitch.Inputs));
		FExpressionInput QualityInputTraced = QualitySwitch.Inputs[QualityLevelToCompile].GetTracedInput();
		if (QualityInputTraced.Expression)
		{
			return &QualitySwitch.Inputs[QualityLevelToCompile];
		}
	}
	return &QualitySwitch.Default;
}

int32 FMaterialExpressionQualitySwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionQualitySwitch& QualitySwitch = GetOwner();
	FExpressionInput DefaultTraced = QualitySwitch.Default.GetTracedInput();
	if (!DefaultTraced.Expression)
	{
		return Compiler->Errorf(TEXT("Quality switch missing default input"));
	}

	// Evaluate all inputs during validation to minimize validation permutations.
	if (Compiler->IsValidating())
	{
		QualitySwitch.Default.Compile(Compiler);
		for (uint32 QualityLevelToCompile = 0; QualityLevelToCompile < EMaterialQualityLevel::Num; ++QualityLevelToCompile)
		{
			check(QualityLevelToCompile < UE_ARRAY_COUNT(QualitySwitch.Inputs));
			FExpressionInput QualityInputTraced = QualitySwitch.Inputs[QualityLevelToCompile].GetTracedInput();
			if (QualityInputTraced.Expression && QualityInputTraced.Expression != DefaultTraced.Expression)
			{
				QualitySwitch.Inputs[QualityLevelToCompile].Compile(Compiler);
			}
		}
	}

	FExpressionInput* EffectiveInput = GetEffectiveInput(Compiler);
	check(EffectiveInput);
	return EffectiveInput->Compile(Compiler);
}

void FMaterialExpressionQualitySwitchTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionQualitySwitch& QualitySwitch = GetOwner();
	// SUBSTRATE_TODO: this is incorrect because we should only use a single input based on GetEffectiveInput, but we have no compiler at this stage so we just gather all.
	if (QualitySwitch.Default.GetTracedInput().Expression)
	{
		QualitySwitch.Default.GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, QualitySwitch.Default.OutputIndex);
	}
	for (int i = 0; i < EMaterialQualityLevel::Num; ++i)
	{
		if (QualitySwitch.Inputs[i].GetTracedInput().Expression)
		{
			QualitySwitch.Inputs[i].GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, QualitySwitch.Inputs[i].OutputIndex);
		}
	}
}

FSubstrateOperator* FMaterialExpressionQualitySwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FExpressionInput* EffectiveInput = GetEffectiveInput(SubstrateTranslatorData.GetCompilerLegacy());
	if (!EffectiveInput || !EffectiveInput->Expression)
	{
		return nullptr;
	}
	return EffectiveInput->Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, EffectiveInput->OutputIndex);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionFeatureLevelSwitch
//
#if WITH_EDITOR
int32 FMaterialExpressionFeatureLevelSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFeatureLevelSwitch& FeatureLevelSwitch = GetOwner();
	const ERHIFeatureLevel::Type FeatureLevelToCompile = FeatureLevelSwitch.GetFeatureLevelToCompile(Compiler->GetShaderPlatform(), Compiler->GetFeatureLevel());
	FExpressionInput& FeatureInput = FeatureLevelSwitch.Inputs[FeatureLevelToCompile];

	if (!FeatureLevelSwitch.Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Feature Level switch missing default input"));
	}

	if (FeatureInput.GetTracedInput().Expression)
	{
		return FeatureInput.Compile(Compiler);
	}

	return FeatureLevelSwitch.Default.Compile(Compiler);
}

//
//	UMaterialExpressionDataDrivenShaderPlatformInfoSwitch
//

int32 FMaterialExpressionDataDrivenShaderPlatformInfoSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	FString Error;
	FExpressionInput* EffectiveInput = GetOwner().GetEffectiveInput(Compiler->GetShaderPlatform(), Error);

	if (!EffectiveInput)
	{
		return Compiler->Error(*Error);
	}

	return EffectiveInput->Compile(Compiler);
}

FSubstrateOperator* FMaterialExpressionDataDrivenShaderPlatformInfoSwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	ThrowSubstrateUnsupportedSwitchNodeError(SubstrateTranslatorData, *GetOwner().GetClass()->GetName());
	return nullptr;
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionBindlessSwitch
//

#if WITH_EDITOR

bool IsBindlessEnabledForCompiler(EShaderPlatform ShaderPlatform, EShaderFrequency ShaderFrequency)
{
	const ERHIBindlessConfiguration BindlessConfiguration = FShaderPlatformConfig::GetBindlessConfiguration(ShaderPlatform);
	switch (BindlessConfiguration)
	{
		case ERHIBindlessConfiguration::All:        return true;
		case ERHIBindlessConfiguration::Minimal:    return true;
		case ERHIBindlessConfiguration::RayTracing: return IsRayTracingShaderFrequency(ShaderFrequency);
	}
	return false;
}

static bool IsBindlessEnabledForCompiler(FMaterialCompiler* Compiler)
{
	return IsBindlessEnabledForCompiler(Compiler->GetShaderPlatform(), Compiler->GetCurrentShaderFrequency());
}

int32 FMaterialExpressionBindlessSwitchTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBindlessSwitch& BindlessSwitch = GetOwner();
	if (IsBindlessEnabledForCompiler(Compiler))
	{
		return BindlessSwitch.Bindless.Compile(Compiler);
	}

	return BindlessSwitch.Default.Compile(Compiler);
}

//
// UMaterialExpressionTextureCollection
//

int32 FMaterialExpressionTextureCollectionTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureCollection& Collection = GetOwner();
	const int32 TextureCollectionCodeIndex = Compiler->TextureCollection(Collection.TextureCollection);

	if (OutputIndex == 1)
	{
		return Compiler->TextureCollectionCount(TextureCollectionCodeIndex);
	}

	return TextureCollectionCodeIndex;
}

//
// UMaterialExpressionTextureCollectionParameter
//

int32 FMaterialExpressionTextureCollectionParameterTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureCollectionParameter& Parameter = GetOwner();

	FString ErrorMessage;
	if (!Parameter.TextureCollectionIsValid(Parameter.TextureCollection, ErrorMessage))
	{
		return UE::Materials::CompilerError(Parameter, Compiler, *ErrorMessage);
	}

	const int32 TextureCollectionCodeIndex = Compiler->TextureCollectionParameter(Parameter.ParameterName, Parameter.TextureCollection);

	if (OutputIndex == 1)
	{
		return Compiler->TextureCollectionCount(TextureCollectionCodeIndex);
	}

	return TextureCollectionCodeIndex;
}

//
// UMaterialExpressionTextureObjectFromCollection
//
int32 FMaterialExpressionTextureObjectFromCollectionTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTextureObjectFromCollection& FromCollection = GetOwner();
	int32 TextureCollectionCodeIndex = FromCollection.TextureCollection.GetTracedInput().Expression ? FromCollection.TextureCollection.Compile(Compiler) : Compiler->TextureCollection(FromCollection.TextureCollectionObject);
	int32 IndexIntoCollectionCodeIndex = FromCollection.CollectionIndex.GetTracedInput().Expression ? FromCollection.CollectionIndex.Compile(Compiler) : Compiler->Constant(FromCollection.ConstCollectionIndex);
	int32 TextureFromCollectionCodeIndex = Compiler->TextureFromCollection(
		TextureCollectionCodeIndex,
		IndexIntoCollectionCodeIndex,
		MaterialValueTypeFromTextureCollectionMemberType(FromCollection.TextureType)
	);
	return TextureFromCollectionCodeIndex;
}

//
//	UMaterialExpressionRequiredSamplersSwitch
//
int32 FMaterialExpressionRequiredSamplersSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRequiredSamplersSwitch& RequiredSamplersSwitch = GetOwner();
	const EShaderPlatform ShaderPlatform = Compiler->GetShaderPlatform();
	check(FDataDrivenShaderPlatformInfo::IsValid(ShaderPlatform));
	const bool bCheck = RequiredSamplersSwitch.RequiredSamplers <= FDataDrivenShaderPlatformInfo::GetMaxSamplers(ShaderPlatform);
	if (bCheck)
	{
		return RequiredSamplersSwitch.InputTrue.Compile(Compiler);
	}
	else
	{
		return RequiredSamplersSwitch.InputFalse.Compile(Compiler);
	}
}

#endif // WITH_EDITOR

//
//	UMaterialExpressionShadingPathSwitch
//
#if WITH_EDITOR
FExpressionInput* FMaterialExpressionShadingPathSwitchTranslation::GetEffectiveInput(class FMaterialCompiler* Compiler)
{
	UMaterialExpressionShadingPathSwitch& ShadingPathSwitch = GetOwner();
	ERHIShadingPath::Type ShadingPathToCompile = ShadingPathSwitch.GetShadingPathToCompile(Compiler->GetShaderPlatform(), Compiler->GetFeatureLevel(), Compiler->GetQualityLevel());
	FExpressionInput ShadingPathInput = ShadingPathSwitch.Inputs[ShadingPathToCompile].GetTracedInput();
	if (ShadingPathInput.Expression)
	{
		return &ShadingPathSwitch.Inputs[ShadingPathToCompile];
	}
	return &ShadingPathSwitch.Default;
}

int32 FMaterialExpressionShadingPathSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionShadingPathSwitch& ShadingPathSwitch = GetOwner();
	FExpressionInput DefaultTraced = ShadingPathSwitch.Default.GetTracedInput();
	if (!DefaultTraced.Expression)
	{
		return Compiler->Errorf(TEXT("Shading path switch missing default input"));
	}

	FExpressionInput* EffectiveInput = GetEffectiveInput(Compiler);
	check(EffectiveInput);
	return EffectiveInput->Compile(Compiler);
}

void FMaterialExpressionShadingPathSwitchTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionShadingPathSwitch& ShadingPathSwitch = GetOwner();
	// SUBSTRATE_TODO: this is incorrect because we should only use a single input based on GetEffectiveInput, but we have no compiler at this stage so we just gather all.
	if (ShadingPathSwitch.Default.GetTracedInput().Expression)
	{
		ShadingPathSwitch.Default.GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, ShadingPathSwitch.Default.OutputIndex);
	}
	for (int i = 0; i < ERHIShadingPath::Num; ++i)
	{
		if (ShadingPathSwitch.Inputs[i].GetTracedInput().Expression)
		{
			ShadingPathSwitch.Inputs[i].GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, ShadingPathSwitch.Inputs[i].OutputIndex);
		}
	}
}

FSubstrateOperator* FMaterialExpressionShadingPathSwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FExpressionInput* EffectiveInput = GetEffectiveInput(SubstrateTranslatorData.GetCompilerLegacy());
	if (!EffectiveInput || !EffectiveInput->Expression)
	{
		return nullptr;
	}
	return EffectiveInput->Expression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, EffectiveInput->OutputIndex);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionNormalize
//
#if WITH_EDITOR
int32 FMaterialExpressionNormalizeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionNormalize& Normalize = GetOwner();
	if(!Normalize.VectorInput.GetTracedInput().Expression)
		return Compiler->Errorf(TEXT("Missing Normalize input"));

	int32	V = Normalize.VectorInput.Compile(Compiler);
	return Compiler->Normalize(V);
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionTruncateLWC
//
#if WITH_EDITOR
int32 FMaterialExpressionTruncateLWCTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTruncateLWC& TruncateLWC = GetOwner();
	if (!TruncateLWC.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input"));
	}

	int32 CodeIndex = TruncateLWC.Input.Compile(Compiler);
	return Compiler->TruncateLWC(CodeIndex);
}

UMaterialExpressionVertexColor::UMaterialExpressionVertexColor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));

	bShowOutputNameOnPin = true;

	ApplyChannelNames();
#endif
}

void UMaterialExpressionVertexColor::ApplyChannelNames()
{
	Outputs[1].OutputName = !ChannelNames.R.IsEmpty() ? FName(*ChannelNames.R.ToString()) : NAME_None;
	Outputs[2].OutputName = !ChannelNames.G.IsEmpty() ? FName(*ChannelNames.G.ToString()) : NAME_None;
	Outputs[3].OutputName = !ChannelNames.B.IsEmpty() ? FName(*ChannelNames.B.ToString()) : NAME_None;
	Outputs[4].OutputName = !ChannelNames.A.IsEmpty() ? FName(*ChannelNames.A.ToString()) : NAME_None;
}

void UMaterialExpressionVertexColor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(UMaterialExpressionVertexColor, ChannelNames))
	{
		ApplyChannelNames();

		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionVertexColor::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->VertexColor();
}

void UMaterialExpressionVertexColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Vertex Color"));
}

UMaterialExpressionFontSignedDistance::UMaterialExpressionFontSignedDistance(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Signed Distance"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Smooth Signed Distance"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Pixel Distance Factor"), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Implicit Opacity"), 1, 0, 0, 0, 1));

	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
}

void UMaterialExpressionFontSignedDistance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Font Signed Distance"));
}

int32 FMaterialExpressionParticleColorTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleColor();
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionParticlePositionWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionParticlePositionWS& ParticlePosition = GetOwner();
	return Compiler->ParticlePosition(ParticlePosition.OriginType);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionParticleRadiusTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleRadius();
}

static constexpr int32 DynamicParameterNameCount = 4;

static FString GetDefaultDynamicParameterName(int32 Index)
{
	return FString::Printf(TEXT("Param%d"), Index + 1);
}

// ParamNames is editfixedsize, but that only binds the details panel: scripts and property access can still resize it.
static void NormalizeDynamicParameterNames(TArray<FString>& ParamNames)
{
	ParamNames.SetNum(DynamicParameterNameCount);
	for (int32 Index = 0; Index < DynamicParameterNameCount; ++Index)
	{
		if (ParamNames[Index].IsEmpty())
		{
			ParamNames[Index] = GetDefaultDynamicParameterName(Index);
		}
	}
}

UMaterialExpressionDynamicParameter::UMaterialExpressionDynamicParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;
	bHidePreviewWindow = true;

	NormalizeDynamicParameterNames(ParamNames);

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
}

int32 UMaterialExpressionDynamicParameter::Compile( FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->DynamicParameter(DefaultValue, ParameterIndex);
}

TArray<FExpressionOutput>& UMaterialExpressionDynamicParameter::GetOutputs()
{
	// Python attribute writes can resize ParamNames without a PostEditChangeProperty, so don't assume it was normalized.
	for (int32 Index = 0; Index < DynamicParameterNameCount; ++Index)
	{
		const bool bHasName = ParamNames.IsValidIndex(Index) && !ParamNames[Index].IsEmpty();
		const FName OutputName = bHasName ? FName(*ParamNames[Index]) : FName(*GetDefaultDynamicParameterName(Index));
		if (!Outputs[Index].OutputName.IsEqual(OutputName, ENameCase::CaseSensitive))
		{
			Outputs[Index].OutputName = OutputName;
		}
	}
	return Outputs;
}

int32 UMaterialExpressionDynamicParameter::GetWidth() const
{
	return ME_STD_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}

void UMaterialExpressionDynamicParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Dynamic Parameter"));
}

void UMaterialExpressionDynamicParameter::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	Data.DynamicParameterNames.Empty(ParamNames.Num());
	for (const FString& Name : ParamNames)
	{
		Data.DynamicParameterNames.Add(*Name);
	}
}

bool UMaterialExpressionDynamicParameter::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	for( int32 Index=0;Index<ParamNames.Num();Index++ )
	{
		if( ParamNames[Index].Contains(SearchQuery) )
		{
			return true;
		}
	}

	return Super::MatchesSearchQuery(SearchQuery);
}


void UMaterialExpressionDynamicParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ParamNames))
	{
		NormalizeDynamicParameterNames(ParamNames);

		// Output names are only refreshed by GetOutputs, and lookups by name (e.g. MaterialEditingLibrary) read Outputs directly.
		GetOutputs();

		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}
}

void UMaterialExpressionDynamicParameter::PostLoad()
{
	Super::PostLoad();

	NormalizeDynamicParameterNames(ParamNames);

	// An expression can be saved with output names that differ from ParamNames, when the names were set without an
	// edit notification. Loading brings them up to date, so the first translations to read them do not write them.
	GetOutputs();

	if (GetLinkerUEVersion() < VER_UE4_DYNAMIC_PARAMETER_DEFAULT_VALUE)
	{
		DefaultValue = FLinearColor::Black;//Old data should default to 0.0f;
	}
}

void UMaterialExpressionDynamicParameter::UpdateDynamicParameterProperties()
{
	check(Material);
	for (UMaterialExpression* Expression : Material->GetPartial<FMaterialBuildData>().GetExpressions())
	{
		const UMaterialExpressionDynamicParameter* DynParam = Cast<UMaterialExpressionDynamicParameter>(Expression);
		if (CopyDynamicParameterProperties(DynParam))
		{
			break;
		}
	}
}

bool UMaterialExpressionDynamicParameter::CopyDynamicParameterProperties(const UMaterialExpressionDynamicParameter* FromParam)
{
	if (FromParam && (FromParam != this) && ParameterIndex == FromParam->ParameterIndex)
	{
		ParamNames = FromParam->ParamNames;
		NormalizeDynamicParameterNames(ParamNames);
		DefaultValue = FromParam->DefaultValue;
		return true;
	}
	return false;
}

//
//	MaterialExpressionParticleSubUV
//
int32 FMaterialExpressionParticleSubUVTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionParticleSubUV& Sample = GetOwner();
	// Overriding texture with texture parameter
	TObjectPtr<UTexture> TextureToCompile = Sample.Texture;
	TEnumAsByte<EMaterialSamplerType> SamplerTypeToUse = Sample.SamplerType;
	UMaterialExpression* Override = Sample.TextureObject.GetTracedInput().Expression;
	if (Override)
	{
		if (UMaterialExpressionTextureObject* TextureObjectParameter = Cast<UMaterialExpressionTextureObject>(Override))
		{
			TextureToCompile = TextureObjectParameter->Texture;
			SamplerTypeToUse = TextureObjectParameter->SamplerType;
		}
		else if (UMaterialExpressionTextureObjectParameter* TextureSampleParameter = Cast<UMaterialExpressionTextureObjectParameter>(Override))
		{
			TextureToCompile = TextureSampleParameter->Texture;
			SamplerTypeToUse = TextureSampleParameter->SamplerType;
		}
	}

	if (TextureToCompile)
	{
		FString SamplerTypeError;
		if (!MaterialExpressionUtils::VerifySamplerType(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform(), TextureToCompile, SamplerTypeToUse, SamplerTypeError))
		{
			return Compiler->Errorf(TEXT("%s"), *SamplerTypeError);
		}
		int32 TextureCodeIndex = Compiler->Texture(TextureToCompile, SamplerTypeToUse);
		if (Override)
		{
			TextureCodeIndex = Sample.TextureObject.Compile(Compiler);
		}
		return ParticleSubUV(Compiler, TextureCodeIndex, SamplerTypeToUse, CompileMipValue0(Compiler), CompileMipValue1(Compiler), Sample.MipValueMode, Sample.bBlend);
	}
	else
	{
		return Compiler->Errorf(TEXT("Missing ParticleSubUV input texture"));
	}
}

int32 FMaterialExpressionParticleSubUVPropertiesTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleSubUVProperty(OutputIndex);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionLightVectorTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->LightVector();
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPrimitiveData
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionPrimitiveDataTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const UMaterialExpressionPrimitiveData& PrimitiveData = GetOwner();
	const int32 IdentifierIndex = PrimitiveData.ExternalCodeIdentifiers.IndexOfByKey(PrimitiveData.SelectedPrimitiveProperty);
	if (IdentifierIndex == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("PrimitiveData: identifier '%s' not found in BaseMaterialExpressions.ini"), *PrimitiveData.SelectedPrimitiveProperty.ToString());
	}
	return FMaterialExpressionExternalCodeBaseTranslation::Compile(Compiler, IdentifierIndex);
}

int32 FMaterialExpressionScreenPositionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (OutputIndex == 1)
	{
		return Compiler->GetPixelPosition();
	}
	return Compiler->GetViewportUV();
}

int32 FMaterialExpressionViewPropertyTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	const UMaterialExpressionViewProperty& ViewProperty = GetOwner();

	// To make sure any material that were correctly handling BufferUV != ViewportUV, we just lie to material
	// to make it believe ViewSize == BufferSize, so they are still compatible with SceneTextureLookup().
	// TODO: Remove MEVP_BufferSize, MEVP_ViewportOffset and do this at material load time.
	if (ViewProperty.Property == MEVP_BufferSize)
	{
		return Compiler->ViewProperty(MEVP_ViewSize, OutputIndex == 1);
	}
	else if (ViewProperty.Property == MEVP_ViewportOffset)
	{
		// We don't care about OutputIndex == 1 because doesn't have any meaning and
		// was already returning NaN on unconstrained unique view rendering.
		return Compiler->Constant2(0.0f, 0.0f);
	}

	return Compiler->ViewProperty(ViewProperty.Property, OutputIndex == 1);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionViewSizeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ViewProperty(MEVP_ViewSize);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionSceneTexelSizeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// To make sure any material that were correctly handling BufferUV != ViewportUV, we just lie to material
	// to make it believe ViewSize == BufferSize, so they are still compatible with SceneTextureLookup().
	return Compiler->ViewProperty(MEVP_ViewSize, /* InvProperty = */ true);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionSquareRootTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSquareRoot& SquareRoot = GetOwner();
	if(!SquareRoot.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing square root input"));
	}
	return Compiler->SquareRoot(SquareRoot.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionSRGBColorToWorkingColorSpaceTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSRGBColorToWorkingColorSpace& SRGBColor = GetOwner();
	if (!SRGBColor.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing sRGBColorToWorkingColorSpace input"));
	}

	int32 Color = SRGBColor.Input.Compile(Compiler);
	int32 Result = Color;

	if (!UE::Color::FColorSpace::GetWorking().IsSRGB())
	{
		const UE::Color::FColorSpaceTransform& Transform = UE::Color::FColorSpaceTransform::GetSRGBToWorkingColorSpace();

		const int32 R = Compiler->Dot(Color, Compiler->Constant3((float)Transform.M[0][0], (float)Transform.M[1][0], (float)Transform.M[2][0]));
		const int32 G = Compiler->Dot(Color, Compiler->Constant3((float)Transform.M[0][1], (float)Transform.M[1][1], (float)Transform.M[2][1]));
		const int32 B = Compiler->Dot(Color, Compiler->Constant3((float)Transform.M[0][2], (float)Transform.M[1][2], (float)Transform.M[2][2]));
		Result = Compiler->AppendVector(Compiler->AppendVector(R, G), B);

		EMaterialValueType VectorType = Compiler->GetParameterType(Color);
		if (VectorType & MCT_Float4 || VectorType == MCT_LWCVector4)
		{
			// We preserve the original alpha when applicable
			Result = Compiler->AppendVector(Result, Compiler->ComponentMask(Color, false, false, false, true));
		}
	}

	return Result;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPixelDepth
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionPixelDepthTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// resulting index to compiled code chunk
	// add the code chunk for the pixel's depth
	int32 Result = Compiler->PixelDepth();
	return Result;
}

struct FCompiledSceneAttributeUV
{
	int32 Offset = INDEX_NONE;
	int32 Coordinates = INDEX_NONE;
	bool bUseOffset = false;

	FCompiledSceneAttributeUV(FMaterialCompiler* Compiler, FExpressionInput& Input, EMaterialSceneAttributeInputMode::Type Mode, const FVector2D& ConstInput)
	{
		if (Mode == EMaterialSceneAttributeInputMode::OffsetFraction)
		{
			bUseOffset = true;
			Offset = Input.GetTracedInput().Expression ? Input.Compile(Compiler) : Compiler->Constant2(ConstInput.X, ConstInput.Y);
		}
		else if (Mode == EMaterialSceneAttributeInputMode::Coordinates && Input.GetTracedInput().Expression)
		{
			Coordinates = Input.Compile(Compiler);
		}
	}
};

int32 FMaterialExpressionSceneDepthTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSceneDepth& Expression = GetOwner();
	const FCompiledSceneAttributeUV UV(Compiler, Expression.Input, Expression.InputMode, Expression.ConstInput);
	return Compiler->SceneDepth(UV.Offset, UV.Coordinates, UV.bUseOffset);
}


static int32 CompileSceneTextureOutput(FMaterialCompiler* Compiler, int32 OutputIndex, FExpressionInput& Coordinates, int32 SceneTextureId, bool bFiltered, bool bClamped)
{
	const int32 ViewportUV = Coordinates.GetTracedInput().Expression ? Coordinates.Compile(Compiler) : INDEX_NONE;
	if (OutputIndex == 0 || OutputIndex == 3)
	{
		// Custom HLSL requests output 3 for unused inputs. Register the scene texture without keeping the fetch.
		return Compiler->SceneTextureLookup(ViewportUV, SceneTextureId, bFiltered, bClamped, /*bUnused=*/ OutputIndex == 3);
	}
	if (OutputIndex == 1 || OutputIndex == 2)
	{
		return Compiler->GetSceneTextureViewSize(SceneTextureId, /*InvProperty=*/ OutputIndex == 2);
	}
	return Compiler->Errorf(TEXT("Invalid input parameter"));
}

int32 FMaterialExpressionSceneTextureTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSceneTexture& Expression = GetOwner();
	// Only lower-resolution user textures need clamping to keep filtered UVs inside the valid region.
	return CompileSceneTextureOutput(Compiler, OutputIndex, Expression.Coordinates, Expression.SceneTextureId, Expression.bFiltered, false);
}

int32 FMaterialExpressionUserSceneTextureTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionUserSceneTexture& Expression = GetOwner();
	if (Expression.UserSceneTexture.IsNone())
	{
		return Compiler->Errorf(TEXT("UserSceneTexture missing name -- value must be set to something other than None"));
	}
	const int32 SceneTextureId = Compiler->FindOrAddUserSceneTexture(Expression.UserSceneTexture);
	if (SceneTextureId == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Too many unique UserSceneTexture inputs in the post process material -- max allowed is %d"), kPostProcessMaterialInputCountMax);
	}
	return CompileSceneTextureOutput(Compiler, OutputIndex, Expression.Coordinates, SceneTextureId, Expression.bFiltered, Expression.bClamped);
}

int32 FMaterialExpressionSceneColorTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSceneColor& Expression = GetOwner();
	const FCompiledSceneAttributeUV UV(Compiler, Expression.Input, Expression.InputMode, Expression.ConstInput);
	return Compiler->SceneColor(UV.Offset, UV.Coordinates, UV.bUseOffset);
}

int32 FMaterialExpressionDBufferTextureTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDBufferTexture& Expression = GetOwner();
	int32 ViewportUV = INDEX_NONE;

	if (Expression.Coordinates.GetTracedInput().Expression)
	{
		ViewportUV = Expression.Coordinates.Compile(Compiler);
	}

	return Compiler->DBufferTextureLookup(ViewportUV, Expression.DBufferTextureId);
}

int32 FMaterialExpressionPowerTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPower& Power = GetOwner();
	if(!Power.Base.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Power Base input"));
	}

	int32 Arg1 = Power.Base.Compile(Compiler);
	int32 Arg2 = Power.Exponent.GetTracedInput().Expression ? Power.Exponent.Compile(Compiler) : Compiler->Constant(Power.ConstExponent);
	return Compiler->Power(
		Arg1,
		Arg2
		);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionLengthTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLength& Length = GetOwner();
	if(!Length.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Length input"));
	}

	int32 Index = Length.Input.Compile(Compiler);
	if(Compiler->GetType(Index) == MCT_Float)
	{
		// optimized
		return Compiler->Abs(Index);
	}

	return Compiler->Length(Index);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionHsvToRgbTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionHsvToRgb& HsvToRgb = GetOwner();
	if(!HsvToRgb.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing HSVToRGB input"));
	}

	int32 InputIndex = HsvToRgb.Input.Compile(Compiler);
	EMaterialValueType InputType = Compiler->GetType(InputIndex);
	if(InputType != EMaterialValueType::MCT_Float3 && InputType != EMaterialValueType::MCT_Float4)
	{
		return InputIndex;
	}

	int32 Result = Compiler->HsvToRgb(InputIndex);

	return Result;
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionRgbToHsvTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRgbToHsv& RgbToHsv = GetOwner();
	if(!RgbToHsv.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RGBToHSV input"));
	}

	int32 InputIndex = RgbToHsv.Input.Compile(Compiler);
	EMaterialValueType InputType = Compiler->GetType(InputIndex);
	if(InputType != EMaterialValueType::MCT_Float3 && InputType != EMaterialValueType::MCT_Float4)
	{
		return InputIndex;
	}

	int32 Result = Compiler->RgbToHsv(InputIndex);

	return Result;
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionExponentialTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionExponential& Exponential = GetOwner();
	if(!Exponential.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Exp input"));
	}

	return Compiler->Exponential(Exponential.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionExponential2Translation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionExponential2& Exponential2 = GetOwner();
	if(!Exponential2.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Exp2 input"));
	}

	return Compiler->Exponential2(Exponential2.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionLogarithmTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLogarithm& Logarithm = GetOwner();
	if(!Logarithm.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Log input"));
	}

	return Compiler->Logarithm(Logarithm.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionLogarithm2Translation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLogarithm2& Logarithm2 = GetOwner();
	if(!Logarithm2.X.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Log2 X input"));
	}

	return Compiler->Logarithm2(Logarithm2.X.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionLogarithm10Translation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLogarithm10& Logarithm10 = GetOwner();
	if(!Logarithm10.X.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Log10 X input"));
	}

	return Compiler->Logarithm10(Logarithm10.X.Compile(Compiler));
}

int32 FMaterialExpressionIfTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionIf& If = GetOwner();
	if(!If.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing If A input"));
	}
	if(!If.AGreaterThanB.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing If AGreaterThanB input"));
	}
	if(!If.ALessThanB.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing If ALessThanB input"));
	}

	int32 CompiledA = If.A.Compile(Compiler);
	int32 CompiledB = If.B.GetTracedInput().Expression ? If.B.Compile(Compiler) : Compiler->Constant(If.ConstB);

	if(!IsPrimitiveType(Compiler->GetType(CompiledA)))
	{
		return Compiler->Errorf(TEXT("If input A must be a primitive type."));
	}

	if(!IsPrimitiveType(Compiler->GetType(CompiledB)))
	{
		return Compiler->Errorf(TEXT("If input B must be a primitive type."));
	}

	int32 Arg3 = If.AGreaterThanB.Compile(Compiler);
	int32 Arg4 = If.AEqualsB.GetTracedInput().Expression ? If.AEqualsB.Compile(Compiler) : INDEX_NONE;
	int32 Arg5 = If.ALessThanB.Compile(Compiler);
	int32 ThresholdArg = Compiler->Constant(If.EqualsThreshold);

	if (Arg3 == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Failed to compile AGreaterThanB input."));
	}

	if (Arg5 == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Failed to compile ALessThanB input."));
	}

	return Compiler->If(CompiledA,CompiledB,Arg3,Arg4,Arg5,ThresholdArg);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionOneMinusTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionOneMinus& OneMinus = GetOwner();
	if(!OneMinus.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing 1-x input"));
	}
	return Compiler->Sub(Compiler->Constant(1.0f),OneMinus.Input.Compile(Compiler));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionAbsTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionAbs& Abs = GetOwner();
	int32 Result=INDEX_NONE;

	if( !Abs.Input.GetTracedInput().Expression )
	{
		// an input expression must exist
		Result = Compiler->Errorf( TEXT("Missing Abs input") );
	}
	else
	{
		// evaluate the input expression first and use that as
		// the parameter for the Abs expression
		Result = Compiler->Abs( Abs.Input.Compile(Compiler) );
	}

	return Result;
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTransform
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
int32 FMaterialExpressionTransformTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	using namespace UE::MaterialTranslatorUtils;

	UMaterialExpressionTransform& Transform = GetOwner();
	int32 Result = INDEX_NONE;

	if (!Transform.Input.GetTracedInput().Expression)
	{
		Result = Compiler->Errorf(TEXT("Missing Transform input vector"));
	}
	else
	{
		int32 VecInputIdx = Transform.Input.Compile(Compiler);
		const auto TransformSourceBasis = GetMaterialCommonBasis(Transform.TransformSourceType);
		const auto TransformDestBasis = GetMaterialCommonBasis(Transform.TransformType);
		Result = Compiler->TransformVector(TransformSourceBasis, TransformDestBasis, VecInputIdx);
	}

	return Result;
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTransformPosition
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
int32 FMaterialExpressionTransformPositionTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	using namespace UE::MaterialTranslatorUtils;

	UMaterialExpressionTransformPosition& TransformPosition = GetOwner();
	if(!TransformPosition.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Transform Position input vector"));
	}

	int32 VecInputIdx = TransformPosition.Input.Compile(Compiler);

	FTransformParameters Parameters {};

	if (TransformPosition.TransformSourceType == TRANSFORMPOSSOURCE_PeriodicWorld || TransformPosition.TransformType == TRANSFORMPOSSOURCE_PeriodicWorld)
	{
		Parameters.PeriodicWorldTileSizeIndex = TransformPosition.PeriodicWorldTileSize.IsConnected() ? TransformPosition.PeriodicWorldTileSize.Compile(Compiler) : Compiler->Constant(TransformPosition.ConstPeriodicWorldTileSize);
	}
	if (TransformPosition.TransformSourceType == TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld || TransformPosition.TransformType == TRANSFORMPOSSOURCE_FirstPersonTranslatedWorld)
	{
		Parameters.FirstPersonInterpolationAlphaIndex = TransformPosition.FirstPersonInterpolationAlpha.IsConnected() ? TransformPosition.FirstPersonInterpolationAlpha.Compile(Compiler) : Compiler->Constant(TransformPosition.ConstFirstPersonInterpolationAlpha);
	}

	const auto TransformSourceBasis = GetMaterialCommonBasis(TransformPosition.TransformSourceType);
	const auto TransformDestBasis = GetMaterialCommonBasis(TransformPosition.TransformType);

	return Compiler->TransformPosition(TransformSourceBasis, TransformDestBasis, Parameters, VecInputIdx);
}


///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionComposite
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionComposite::UMaterialExpressionComposite(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	SubgraphName = "Collapsed Nodes";

#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
	Outputs.Reset();
#endif
}

TArray<UMaterialExpressionReroute*> UMaterialExpressionComposite::GetCurrentReroutes() const
{
	TArray<UMaterialExpressionReroute*> RerouteExpressions;
	if (InputExpressions)
	{
		for (const FCompositeReroute& InputReroute : InputExpressions->ReroutePins)
		{
			RerouteExpressions.Add(InputReroute.Expression);
		}
	}
	if (OutputExpressions)
	{
		for (const FCompositeReroute& OutputReroute : OutputExpressions->ReroutePins)
		{
			RerouteExpressions.Add(OutputReroute.Expression);
		}
	}
	return RerouteExpressions;
}

void UMaterialExpressionComposite::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GEditorMaterialGraphProvider->RenameMaterialCompositeBoundGraph(GraphNode, SubgraphName);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

FString UMaterialExpressionComposite::GetEditableName() const
{
	return SubgraphName;
}

void UMaterialExpressionComposite::SetEditableName(const FString& NewName)
{
	SubgraphName = NewName;

	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GEditorMaterialGraphProvider->RenameMaterialCompositeBoundGraph(GraphNode, SubgraphName);
	}
}

/** Gives each pin's reroute expression the pin's name and returns the reroute outputs, in pin order. */
static TArray<FExpressionOutput, TInlineAllocator<8>> GetReroutePinOutputs(TConstArrayView<FCompositeReroute> ReroutePins)
{
	TArray<FExpressionOutput, TInlineAllocator<8>> PinOutputs;
	PinOutputs.Reserve(ReroutePins.Num());
	for (const FCompositeReroute& ReroutePin : ReroutePins)
	{
		if (ReroutePin.Expression)
		{
			FExpressionOutput& RerouteOutput = ReroutePin.Expression->GetOutputs()[0];
			if (!RerouteOutput.OutputName.IsEqual(ReroutePin.Name, ENameCase::CaseSensitive))
			{
				RerouteOutput.OutputName = ReroutePin.Name;
			}
			PinOutputs.Add(RerouteOutput);
		}
	}
	return PinOutputs;
}

TArray<FExpressionOutput>& UMaterialExpressionComposite::GetOutputs()
{
	// OutputExpressions may be null if we are using the default object
	TConstArrayView<FCompositeReroute> OutputPins;
	if (OutputExpressions)
	{
		OutputPins = OutputExpressions->ReroutePins;
	}
	SetExpressionOutputs(Outputs, GetReroutePinOutputs(OutputPins));
	return Outputs;
}

TArrayView<FExpressionInput*> UMaterialExpressionComposite::GetInputsView()
{
	// InputExpressions may be null if we are using the default object
	CachedInputs.Empty();
	if (InputExpressions)
	{
		CachedInputs.Reserve(InputExpressions->ReroutePins.Num());
		for (const FCompositeReroute& ReroutePin : InputExpressions->ReroutePins)
		{
			if (ReroutePin.Expression)
			{
				CachedInputs.Add(ReroutePin.Expression->GetInput(0));
			}
		}
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionComposite::GetInput(int32 InputIndex)
{
	if (InputExpressions && InputExpressions->ReroutePins.IsValidIndex(InputIndex))
	{
		if (InputExpressions->ReroutePins[InputIndex].Expression)
		{
			return InputExpressions->ReroutePins[InputIndex].Expression->GetInput(0);
		}
	}

	return nullptr;
}

FName UMaterialExpressionComposite::GetInputName(int32 InputIndex) const
{
	if (InputExpressions && InputExpressions->ReroutePins.IsValidIndex(InputIndex))
	{
		return InputExpressions->ReroutePins[InputIndex].Name;
	}

	return FName();
}

EMaterialValueType UMaterialExpressionComposite::GetInputValueType(int32 InputIndex)
{
	if (InputExpressions && InputExpressions->ReroutePins.IsValidIndex(InputIndex))
	{
		return InputExpressions->ReroutePins[InputIndex].Expression->GetInputValueType(0);
	}

	check(false);
	return MCT_Float;
}

EMaterialValueType UMaterialExpressionComposite::GetOutputValueType(int32 OutputIndex)
{
	if (OutputExpressions && OutputExpressions->ReroutePins.IsValidIndex(OutputIndex))
	{
		return OutputExpressions->ReroutePins[OutputIndex].Expression->GetOutputValueType(0);
	}

	check(false);
	return MCT_Float;
}

bool UMaterialExpressionComposite::IsExpressionConnected(FExpressionInput* Input, int32 OutputIndex)
{
	if (Input && OutputExpressions && OutputExpressions->ReroutePins.IsValidIndex(OutputIndex))
	{
		return OutputExpressions->ReroutePins[OutputIndex].Expression == Input->Expression;
	}

	return false;
}

void UMaterialExpressionComposite::ConnectExpression(FExpressionInput* Input, int32 OutputIndex)
{
	OutputExpressions->ReroutePins[OutputIndex].Expression->ConnectExpression(Input, 0);
}

void UMaterialExpressionComposite::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(SubgraphName);
}

bool UMaterialExpressionComposite::Modify(bool bAlwaysMarkDirty)
{
	// Modify pin bases so they can update the compilation graph
	if (InputExpressions)
	{
		InputExpressions->ModifyAsSubObject(bAlwaysMarkDirty);
	}

	if (OutputExpressions)
	{
		OutputExpressions->ModifyAsSubObject(bAlwaysMarkDirty);
	}

	return ModifyCompositeOnly(bAlwaysMarkDirty);
}

bool UMaterialExpressionComposite::ModifyCompositeOnly(bool bAlwaysMarkDirty)
{
	return Super::Modify(bAlwaysMarkDirty);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPinBase
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionPinBase::UMaterialExpressionPinBase(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
}

void UMaterialExpressionPinBase::DeleteReroutePins()
{
	Modify();
	for (FCompositeReroute& Reroute : ReroutePins)
	{
		if (Reroute.Expression)
		{
			Reroute.Expression->Modify();
			Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(Reroute.Expression);
			Reroute.Expression->MarkAsGarbage();
		}
		else
		{
			Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(Reroute.Expression);
		}
	}
	ReroutePins.Empty();
}

void UMaterialExpressionPinBase::PreEditChange(FProperty* PropertyAboutToChange)
{
	Super::PreEditChange(PropertyAboutToChange);
	
	if (SubgraphExpression && SubgraphExpression->GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		SubgraphExpression->Modify();
	}

	PreEditRereouteExpresions.Empty();
	for (const FCompositeReroute& Reroute : ReroutePins)
	{
		PreEditRereouteExpresions.Add(Reroute.Expression);
	}
}

void UMaterialExpressionPinBase::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode;
	UEdGraphNode* SubgraphNode = SubgraphExpression ? SubgraphExpression->GetPartial<FMaterialExpressionGraphData>().GraphNode.Get() : nullptr;
	if (PropertyChangedEvent.MemberProperty && GraphNode && SubgraphNode)
	{
		Modify();
		Material->Modify();
		Material->GetEditorOnlyData()->Modify();

		if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayAdd || PropertyChangedEvent.ChangeType == EPropertyChangeType::Duplicate)
		{
			uint32 AddedRerouteIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.Property);
			FCompositeReroute& AddedReroute = ReroutePins[AddedRerouteIndex];

			AddedReroute.Expression = NewObject<UMaterialExpressionReroute>(GetOuter(), UMaterialExpressionReroute::StaticClass(), NAME_None, RF_Transactional);
			AddedReroute.Expression->SubgraphExpression = SubgraphExpression;
			AddedReroute.Expression->Material = Material;
			AddedReroute.Name = AddedReroute.Name.IsNone() ? FName(FString::Printf(TEXT("Pin %u"), AddedRerouteIndex + 1)) : AddedReroute.Name;

			Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().AddExpression(AddedReroute.Expression);
		}
		else if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayRemove)
		{
			uint32 RemovedRerouteIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.Property);
			UMaterialExpression* RemovedReroute = PreEditRereouteExpresions[RemovedRerouteIndex];

			if (RemovedReroute)
			{
				RemovedReroute->Modify();
				Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
				RemovedReroute->MarkAsGarbage();
			}
			else
			{
				Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
			}
		}
		else if (PropertyChangedEvent.ChangeType == EPropertyChangeType::ArrayClear)
		{
			for (UMaterialExpressionReroute* RemovedReroute : PreEditRereouteExpresions)
			{
				if (RemovedReroute)
				{
					RemovedReroute->Modify();
					Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
					RemovedReroute->MarkAsGarbage();
				}
				else
				{
					Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().RemoveExpression(RemovedReroute);
				}
			}
		}

		GraphNode->Modify();
		GraphNode->BreakAllNodeLinks();
		GraphNode->ReconstructNode();

		SubgraphNode->Modify();
		SubgraphNode->BreakAllNodeLinks();
		SubgraphNode->ReconstructNode();

		GEditorMaterialGraphProvider->RelinkMaterialGraphForMaterial(Material);
	}

	PreEditRereouteExpresions.Empty();
	Super::PostEditChangeProperty(PropertyChangedEvent);
	
	if (Material && Material->GetPartial<FMaterialBuildData>().GetExpressionCollection().Expressions.Remove(nullptr))
	{
		UE_LOGF(LogMaterial, Warning, "Null expressions detected in material expressions list after execution of UMaterialExpressionPinBase::PostEditChangeProperty.");
	}
}

TArray<FExpressionOutput>& UMaterialExpressionPinBase::GetOutputs()
{
	// Re-compute output expressions, since we can and do change via code.
	if (PinDirection == EGPD_Output)
	{
		SetExpressionOutputs(Outputs, GetReroutePinOutputs(ReroutePins));
	}
	return Outputs;
}

TArrayView<FExpressionInput*> UMaterialExpressionPinBase::GetInputsView()
{
	CachedInputs.Empty();
	if (PinDirection == EGPD_Input)
	{
		CachedInputs.Reserve(ReroutePins.Num());
		for (const FCompositeReroute& ReroutePin : ReroutePins)
		{
			if (ReroutePin.Expression)
			{
				CachedInputs.Add(ReroutePin.Expression->GetInput(0));
			}
		}
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionPinBase::GetInput(int32 InputIndex)
{
	if (PinDirection == EGPD_Input)
	{
		if (InputIndex >= 0 && InputIndex < ReroutePins.Num())
		{
			if (ReroutePins[InputIndex].Expression)
			{
				return ReroutePins[InputIndex].Expression->GetInput(0);
			}
		}
	}

	return nullptr;
}

FName UMaterialExpressionPinBase::GetInputName(int32 InputIndex) const
{
	if (PinDirection == EGPD_Input)
	{
		if (InputIndex >= 0 && InputIndex < ReroutePins.Num())
		{
			return ReroutePins[InputIndex].Name;
		}
	}

	return FName();
}

EMaterialValueType UMaterialExpressionPinBase::GetInputValueType(int32 InputIndex)
{
	if (InputIndex >= 0 && InputIndex < ReroutePins.Num())
	{
		return PinDirection == EGPD_Input ? ReroutePins[InputIndex].Expression->GetInputValueType(0) : MCT_Float;
	}

	check(false);
	return MCT_Float;
}

EMaterialValueType UMaterialExpressionPinBase::GetOutputValueType(int32 OutputIndex)
{
	if (OutputIndex >= 0 && OutputIndex < ReroutePins.Num())
	{
		return PinDirection == EGPD_Output ? ReroutePins[OutputIndex].Expression->GetOutputValueType(0) : MCT_Float;
	}

	check(false);
	return MCT_Float;
}

bool UMaterialExpressionPinBase::IsExpressionConnected(FExpressionInput* Input, int32 OutputIndex)
{
	if (PinDirection == EGPD_Output && Input && OutputIndex >= 0 && OutputIndex < ReroutePins.Num())
	{
		return ReroutePins[OutputIndex].Expression == Input->Expression;
	}

	return false;
}

void UMaterialExpressionPinBase::ConnectExpression(FExpressionInput* Input, int32 OutputIndex)
{
	if (PinDirection == EGPD_Output && Input && OutputIndex >= 0 && OutputIndex < ReroutePins.Num())
	{
		ReroutePins[OutputIndex].Expression->ConnectExpression(Input, 0);
	}
}

void UMaterialExpressionPinBase::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(PinDirection == EGPD_Output ? "Input" : "Output");
}

bool UMaterialExpressionPinBase::Modify(bool bAlwaysMarkDirty)
{
	if (UMaterialExpressionComposite* Composite = Cast<UMaterialExpressionComposite>(SubgraphExpression))
	{
		Composite->ModifyCompositeOnly(bAlwaysMarkDirty);
	}
	return ModifyAsSubObject(bAlwaysMarkDirty);
}

bool UMaterialExpressionPinBase::ModifyAsSubObject(bool bAlwaysMarkDirty)
{
	// Modify reroute pins so they can update the compilation graph
	for (const FCompositeReroute& ReroutePin : ReroutePins)
	{
		// Reroute pin can not have an expression if just adding new pin.
		if (ReroutePin.Expression)
		{
			ReroutePin.Expression->Modify(bAlwaysMarkDirty);
		}
	}

	return Super::Modify(bAlwaysMarkDirty);
}

int32 FMaterialExpressionFresnelTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFresnel& Fresnel = GetOwner();
	// pow(1 - max(0,Normal dot Camera),Exponent) * (1 - BaseReflectFraction) + BaseReflectFraction
	//
	int32 NormalArg = Fresnel.Normal.GetTracedInput().Expression ? Fresnel.Normal.Compile(Compiler) : Compiler->PixelNormalWS();
	int32 DotArg = Compiler->Dot(NormalArg,Compiler->CameraVector());
	int32 MaxArg = Compiler->Max(Compiler->Constant(0.f),DotArg);
	int32 MinusArg = Compiler->Sub(Compiler->Constant(1.f),MaxArg);
	int32 ExponentArg = Fresnel.ExponentIn.GetTracedInput().Expression ? Fresnel.ExponentIn.Compile(Compiler) : Compiler->Constant(Fresnel.Exponent);
	// Compiler->Power got changed to call PositiveClampedPow instead of ClampedPow
	// Manually implement ClampedPow to maintain backwards compatibility in the case where the input normal is not normalized (length > 1)
	int32 AbsBaseArg = Compiler->Max(Compiler->Abs(MinusArg), Compiler->Constant(UE_KINDA_SMALL_NUMBER));
	int32 PowArg = Compiler->Power(AbsBaseArg,ExponentArg);
	int32 BaseReflectFractionArg = Fresnel.BaseReflectFractionIn.GetTracedInput().Expression ? Fresnel.BaseReflectFractionIn.Compile(Compiler) : Compiler->Constant(Fresnel.BaseReflectFraction);
	int32 ScaleArg = Compiler->Mul(PowArg, Compiler->Sub(Compiler->Constant(1.f), BaseReflectFractionArg));
	
	return Compiler->Add(ScaleArg, BaseReflectFractionArg);
}
#endif // WITH_EDITOR

/*-----------------------------------------------------------------------------
UMaterialExpressionFontSample
-----------------------------------------------------------------------------*/
#if WITH_EDITOR
UMaterialExpressionFontSample::UMaterialExpressionFontSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));

	bCollapsed = false;
#endif
}

int32 UMaterialExpressionFontSample::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 Result = -1;
	if( !Font )
	{
		Result = UE::Materials::CompilerError(*this, Compiler, TEXT("Missing input Font"));
	}
	else if( Font->FontCacheType == EFontCacheType::Runtime )
	{
		Result = UE::Materials::CompilerError(*this, Compiler, *FString::Printf(TEXT("Font '%s' is runtime cached, but only offline cached fonts can be sampled"), *Font->GetName()));
	}
	else if( !Font->Textures.IsValidIndex(FontTexturePage) )
	{
		Result = UE::Materials::CompilerError(*this, Compiler, *FString::Printf(TEXT("Invalid font page %d. Max allowed is %d"), FontTexturePage, Font->Textures.Num()));
	}
	else
	{
		auto [bSuccess, Texture, ExpectedSamplerType, ErrorOutput] = ValidateAndGetTextureSampler(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform());
		if (!bSuccess)
		{
			return Compiler->Error(*ErrorOutput);
		}

		int32 TextureCodeIndex = Compiler->Texture(Texture, ExpectedSamplerType);
		Result = Compiler->TextureSample(
			TextureCodeIndex,
			Compiler->TextureCoordinate(0, false, false),
			ExpectedSamplerType
		);
	}
	return Result;
}

TTuple<bool, UTexture*, EMaterialSamplerType, FString> UMaterialExpressionFontSample::ValidateAndGetTextureSampler(EShaderPlatform ShaderPlatform, const ITargetPlatform* TargetPlatform)
{
	return MaterialExpressionUtils::GetFontPageTexture(Font, FontTexturePage, GEngine ? GEngine->DefaultTexture.Get() : nullptr, ShaderPlatform, TargetPlatform);
}

int32 UMaterialExpressionFontSample::GetWidth() const
{
	return ME_STD_THUMBNAIL_SZ+(ME_STD_BORDER*2);
}

void UMaterialExpressionFontSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Font Sample"));
}

bool UMaterialExpressionFontSample::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if( Font != nullptr && Font->GetName().Contains(SearchQuery) )
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

UObject* UMaterialExpressionFontSample::GetReferencedTexture() const
{
	if (Font && Font->Textures.IsValidIndex(FontTexturePage))
	{
		UTexture* Texture = Font->Textures[FontTexturePage];
		return Texture;
	}

	return nullptr;
}
#endif // WITH_EDITOR

/*-----------------------------------------------------------------------------
UMaterialExpressionFontSampleParameter
-----------------------------------------------------------------------------*/
#if WITH_EDITOR
UMaterialExpressionFontSampleParameter::UMaterialExpressionFontSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

int32 UMaterialExpressionFontSampleParameter::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 Result = -1;
	if( !ParameterName.IsValid() || 
		ParameterName.IsNone() || 
		!Font ||
		!Font->Textures.IsValidIndex(FontTexturePage) )
	{
		Result = UMaterialExpressionFontSample::Compile(Compiler, OutputIndex);
	}
	else 
	{
		auto [bSuccess, Texture, ExpectedSamplerType, ErrorOutput] = ValidateAndGetTextureSampler(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform());
		if (!bSuccess)
		{
			return Compiler->Error(*ErrorOutput);
		}

		int32 TextureCodeIndex = Compiler->TextureParameter(ParameterName, Texture, ExpectedSamplerType);
		Result = Compiler->TextureSample(
			TextureCodeIndex,
			Compiler->TextureCoordinate(0, false, false),
			ExpectedSamplerType
		);
	}
	return Result;
}

void UMaterialExpressionFontSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Font Param")); 
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionFontSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

bool UMaterialExpressionFontSampleParameter::SetParameterValue(FName InParameterName, UFont* InFontValue, int32 InFontPage, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		const bool bFontValueChanged = (Font != InFontValue);
		const bool bFontPageChanged = (FontTexturePage != InFontPage);
		if (bFontValueChanged || bFontPageChanged)
		{
			Font = InFontValue;
			FontTexturePage = InFontPage;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				if (bFontValueChanged)
				{
					SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Font));
				}
				if (bFontPageChanged)
				{
					SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, FontTexturePage));
				}
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionFontSampleParameter::SetDefaultFont()
{
	GEngine->GetMediumFont();
}


bool UMaterialExpressionFontSampleParameter::MatchesSearchQuery( const TCHAR* SearchQuery )
{
	if( ParameterName.ToString().Contains(SearchQuery) )
	{
		return true;
	}

	return Super::MatchesSearchQuery(SearchQuery);
}

FString UMaterialExpressionFontSampleParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionFontSampleParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionLocalPosition
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionLocalPositionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLocalPosition& LocalPosition = GetOwner();
	return Compiler->LocalPosition(LocalPosition.IncludedOffsets, LocalPosition.LocalOrigin);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionWorldPosition
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionWorldPositionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// TODO: should use a separate check box for Including/Excluding Material Shader Offsets
	return Compiler->WorldPosition(GetOwner().WorldPositionShaderOffset);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionObjectPositionWS
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionObjectPositionWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ObjectWorldPosition(GetOwner().OriginType);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionObjectLocalBounds
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionObjectLocalBoundsTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionObjectLocalBounds& ObjectLocalBounds = GetOwner();
	if (ObjectLocalBounds.Material && ObjectLocalBounds.Material->MaterialDomain == MD_DeferredDecal)
	{
		return UE::Materials::CompilerError(ObjectLocalBounds, Compiler, TEXT("Expression not available in the deferred decal material domain."));
	}

	return Compiler->ObjectLocalBounds(OutputIndex);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionBounds
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionBoundsTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBounds& Bounds = GetOwner();
	if (Bounds.Material && Bounds.Material->MaterialDomain == MD_DeferredDecal)
	{
		return UE::Materials::CompilerError(Bounds, Compiler, TEXT("Expression not available in the deferred decal material domain."));
	}

	switch (Bounds.Type)
	{
	case MEILB_ObjectLocal: return Compiler->ObjectLocalBounds(OutputIndex);
	case MEILB_InstanceLocal: return Compiler->InstanceLocalBounds(OutputIndex);
	case MEILB_PreSkinnedLocal: return Compiler->PreSkinnedLocalBounds(OutputIndex);
	default: checkNoEntry();
	}
	return INDEX_NONE;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPreSkinnedLocalBounds
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionPreSkinnedLocalBoundsTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPreSkinnedLocalBounds& PreSkinnedLocalBounds = GetOwner();
	if (PreSkinnedLocalBounds.Material && PreSkinnedLocalBounds.Material->MaterialDomain == MD_DeferredDecal)
	{
		return UE::Materials::CompilerError(PreSkinnedLocalBounds, Compiler, TEXT("Expression not available in the deferred decal material domain."));
	}

	return Compiler->PreSkinnedLocalBounds(OutputIndex);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDistanceCullFade
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionDistanceCullFadeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->DistanceCullFade();
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDistanceFieldsRenderingSwitch
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR

int32 UMaterialExpressionDistanceFieldsRenderingSwitch::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!Yes.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing DistanceFieldsRenderingSwitch input 'Yes'"));
	}

	if (!No.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing DistanceFieldsRenderingSwitch input 'No'"));
	}

	if (!IsMobilePlatform(Compiler->GetShaderPlatform()))
	{
		return (IsUsingDistanceFields(Compiler->GetShaderPlatform()))? Yes.Compile(Compiler) : No.Compile(Compiler);
	}

    if (IsMobileDistanceFieldEnabled(Compiler->GetShaderPlatform()))
    {
        return Yes.Compile(Compiler);
    }

	return No.Compile(Compiler);
}

bool UMaterialExpressionDistanceFieldsRenderingSwitch::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	if (RecursionGuard.Contains(this))
	{
		return false;
	}
	RecursionGuard.Set(this);

	for (FExpressionInputIterator It{ this }; It; ++It)
	{
		if (It->GetTracedInput().Expression && It->Expression->IsResultMaterialAttributes(It->OutputIndex, RecursionGuard))
		{
			return true;
		}
	}
	return false;
}

void UMaterialExpressionDistanceFieldsRenderingSwitch::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceFieldsRenderingSwitch"));
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionActorPositionWS
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionActorPositionWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionActorPositionWS& ActorPosition = GetOwner();
	if (ActorPosition.Material != nullptr && (ActorPosition.Material->MaterialDomain != MD_Surface) && (ActorPosition.Material->MaterialDomain != MD_DeferredDecal) && (ActorPosition.Material->MaterialDomain != MD_Volume))
	{
		return UE::Materials::CompilerError(ActorPosition, Compiler, TEXT("Expression only available in the Surface and Deferred Decal material domains."));
	}

	return Compiler->ActorWorldPosition(ActorPosition.OriginType);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDeriveNormalZ
///////////////////////////////////////////////////////////////////////////////	
#if WITH_EDITOR
int32 FMaterialExpressionDeriveNormalZTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDeriveNormalZ& DeriveNormalZ = GetOwner();
	if(!DeriveNormalZ.InXY.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input normal xy vector whose z should be derived."));
	}

	// z = sqrt(saturate(1 - ( x * x + y * y)));
	int32 InputVector = Compiler->ForceCast(DeriveNormalZ.InXY.Compile(Compiler), MCT_Float2);
	int32 DotResult = Compiler->Dot(InputVector, InputVector);
	int32 InnerResult = Compiler->Sub(Compiler->Constant(1), DotResult);
	int32 SaturatedInnerResult = Compiler->Saturate(InnerResult);
	int32 DerivedZ = Compiler->SquareRoot(SaturatedInnerResult);
	int32 AppendedResult = Compiler->ForceCast(Compiler->AppendVector(InputVector, DerivedZ), MCT_Float3);

	return AppendedResult;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionConstantBiasScale
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionConstantBiasScaleTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionConstantBiasScale& ConstantBiasScale = GetOwner();
	if (!ConstantBiasScale.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing ConstantBiasScale input"));
	}

	return Compiler->Mul(Compiler->Add(Compiler->Constant(ConstantBiasScale.Bias), ConstantBiasScale.Input.Compile(Compiler)), Compiler->Constant(ConstantBiasScale.Scale));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionCustom
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionCustom::UMaterialExpressionCustom(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Description = TEXT("Custom");
	Code = TEXT("// The below expression will get compiled\n// into the output of this node\nfloat3(1, 1, 1)");

	ShowCode = false;

	OutputType = CMOT_Float3;

	Inputs.Add(FCustomInput());
	Inputs[0].InputName = TEXT("");

	bCollapsed = false;
}

int32 UMaterialExpressionCustom::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	TArray<int32> CompiledInputs;

	// We're not using the fixed up code here, just the SceneTextureInfo, which tracks whether the value of SceneTexture / UserSceneTexture input pins are
	// used in the custom HLSL code.  In many cases, the scene textures will be fetched from using SceneTextureLookup, SceneTextureFetch, or *.Fetch calls
	// in the custom HLSL, rather than using the input pin value.  The fixup function has a parser that is aware of HLSL syntax, and able to tokenize out
	// identifiers, and handle symbol sequences (such as Input.ID or Input.Fetch) that will be substituted into SceneTextureFetch calls.
	TArray<int8> SceneTextureInfo;
	TArray<UE::MaterialTranslatorUtils::FCustomHLSLSceneTextureRef> ScannedSceneTextureRefsUnused;
	UE::MaterialTranslatorUtils::CustomExpressionSceneTextureInputFixup(this, *Code, SceneTextureInfo, ScannedSceneTextureRefsUnused);

	for( int32 i=0;i<Inputs.Num();i++ )
	{
		// skip over unnamed inputs
		if( Inputs[i].InputName.IsNone() )
		{
			CompiledInputs.Add(INDEX_NONE);
		}
		else
		{
			if(!Inputs[i].Input.GetTracedInput().Expression)
			{
				return Compiler->Errorf(TEXT("Custom material %s missing input %d (%s)"), *Description, i+1, *Inputs[i].InputName.ToString());
			}

			int32 InputCode;
			if (SceneTextureInfo.Num() && SceneTextureInfo[i] == -1)
			{
				// Scene texture reference, not actually used in the custom HLSL.  The special output index "3" (not present in the user interface) specifies
				// that the scene texture should be compiled into the shader for use by custom HLSL, but the input pin value is not actually used in code, so
				// its expression shouldn't be compiled in.  It's necessary to explicitly remove the input pin's SceneTexture expression, because the SceneColor
				// alpha propagation feature means the SceneTextureLookup function now has a side effect of caching propagated alpha, and the compiler can no
				// longer dead strip calls to that function.  This early removal of the fetch makes stats more accurate as a side bonus.
				FExpressionInput LocalInput = Inputs[i].Input;
				LocalInput.OutputIndex = 3;
				InputCode = LocalInput.Compile(Compiler);
			}
			else
			{
				InputCode = Inputs[i].Input.Compile(Compiler);
			}

			if( InputCode < 0 )
			{
				return InputCode;
			}
			CompiledInputs.Add( InputCode );
		}
	}

	return Compiler->CustomExpression(this, OutputIndex, CompiledInputs);
}

int32 UMaterialExpressionCustom::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	TArray<int32> CompiledInputs;

	TArray<int8> SceneTextureInfo;
	TArray<UE::MaterialTranslatorUtils::FCustomHLSLSceneTextureRef> ScannedSceneTextureRefsUnused;
	UE::MaterialTranslatorUtils::CustomExpressionSceneTextureInputFixup(this, *Code, SceneTextureInfo, ScannedSceneTextureRefsUnused);

	for (int32 i = 0; i < Inputs.Num(); i++)
	{
		if (Inputs[i].InputName.IsNone())
		{
			CompiledInputs.Add(INDEX_NONE);
		}
		else if (!Inputs[i].Input.GetTracedInput().Expression)
		{
			CompiledInputs.Add(Compiler->Constant(0.0f));
		}
		else
		{
			int32 InputCode;
			if (SceneTextureInfo.Num() && SceneTextureInfo[i] == -1)
			{
				// See UMaterialExpressionCustom::Compile
				FExpressionInput LocalInput = Inputs[i].Input;
				LocalInput.OutputIndex = 3;
				InputCode = LocalInput.Compile(Compiler);
			}
			else
			{
				InputCode = Inputs[i].Input.Compile(Compiler);
			}

			if (InputCode < 0)
			{
				return InputCode;
			}
			CompiledInputs.Add(InputCode);
		}
	}

	return Compiler->CustomExpression(this, OutputIndex, CompiledInputs);
}


void UMaterialExpressionCustom::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(Description);
}

void UMaterialExpressionCustom::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	// A custom HLSL node with a MaterialAttributes output can write any attribute and its code
	// cannot be analyzed here, so conservatively treat every property as connected.
	bool bOutputsMaterialAttributes = (OutputType == CMOT_MaterialAttributes);
	for (int32 Idx = 0; !bOutputsMaterialAttributes && Idx < AdditionalOutputs.Num(); ++Idx)
	{
		const FCustomOutput& CustomOutput = AdditionalOutputs[Idx];
		bOutputsMaterialAttributes |= (CustomOutput.OutputType == CMOT_MaterialAttributes);
	}

	if (bOutputsMaterialAttributes)
	{
		FMaterialCachedExpressionData& Data = Analysis.GetData();
		for (int32 PropertyIndex = 0; PropertyIndex < MP_MAX; ++PropertyIndex)
		{
			Data.SetPropertyConnected((EMaterialProperty)PropertyIndex);
		}
	}
}

TArrayView<FExpressionInput*> UMaterialExpressionCustom::GetInputsView()
{
	CachedInputs.Empty();
	CachedInputs.Reserve(Inputs.Num());
	for( int32 i = 0; i < Inputs.Num(); i++ )
	{
		CachedInputs.Add(&Inputs[i].Input);
	}
	return CachedInputs;
}

FExpressionInput* UMaterialExpressionCustom::GetInput(int32 InputIndex)
{
	return Inputs.IsValidIndex(InputIndex) ? &Inputs[InputIndex].Input : nullptr;
}

FName UMaterialExpressionCustom::GetInputName(int32 InputIndex) const
{
	if( InputIndex < Inputs.Num() )
	{
		return Inputs[InputIndex].InputName;
	}
	return NAME_None;
}

void UMaterialExpressionCustom::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// strip any spaces from input name
	FProperty* PropertyThatChanged = PropertyChangedEvent.Property;
	if( PropertyThatChanged && PropertyThatChanged->GetFName() == GET_MEMBER_NAME_CHECKED(FCustomInput, InputName))
	{
		for( FCustomInput& Input : Inputs )
	{
			FString InputName = Input.InputName.ToString();
			if (InputName.ReplaceInline(TEXT(" "),TEXT("")) > 0)
		{
				Input.InputName = *InputName;
			}
		}
	}

	RebuildOutputs();

	const FName PropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (PropertyName == GET_MEMBER_NAME_CHECKED(ThisClass, Inputs) ||
		PropertyName == GET_MEMBER_NAME_CHECKED(ThisClass, AdditionalOutputs))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionCustom::RebuildOutputs()
{
	Outputs.Reset(AdditionalOutputs.Num() + 1);
	if (AdditionalOutputs.Num() == 0)
	{
		bShowOutputNameOnPin = false;
		Outputs.Add(FExpressionOutput(TEXT("")));
	}
	else
	{
		bShowOutputNameOnPin = true;
		Outputs.Add(FExpressionOutput(TEXT("return")));
		for (const FCustomOutput& CustomOutput : AdditionalOutputs)
		{
			if (!CustomOutput.OutputName.IsNone())
			{
				Outputs.Add(FExpressionOutput(CustomOutput.OutputName));
			}
		}
	}
}

EMaterialValueType UMaterialExpressionCustom::GetOutputValueType(int32 OutputIndex)
{
	ECustomMaterialOutputType Type = CMOT_MAX;
	if (OutputIndex == 0)
	{
		Type = OutputType;
	}
	else if (OutputIndex >= 1 && OutputIndex - 1 < AdditionalOutputs.Num())
	{
		Type = AdditionalOutputs[OutputIndex - 1].OutputType;
	}

	switch (Type)
	{
	case CMOT_Float1:
		return MCT_Float;
	case CMOT_Float2:
		return MCT_Float2;
	case CMOT_Float3:
		return MCT_Float3;
	case CMOT_Float4:
		return MCT_Float4;
	case CMOT_MaterialAttributes:
		return MCT_MaterialAttributes;
	default:
		return MCT_Unknown;
	}
}

bool UMaterialExpressionCustom::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return GetOutputValueType(OutputIndex) == MCT_MaterialAttributes;
}

void UMaterialExpressionCustom::GetIncludeFilePaths(TSet<FString>& OutIncludeFilePaths) const
{
	OutIncludeFilePaths.Append(IncludeFilePaths);
}

bool UMaterialExpressionCustom::HasPixelDiscard() const
{
	return ContainsClipInstruction == CMCI_Yes ||
		(ContainsClipInstruction == CMCI_Search && (Code.Contains(TEXT("clip("), ESearchCase::CaseSensitive) || Code.Contains(TEXT("discard"), ESearchCase::CaseSensitive)));
}

void UMaterialExpressionCustom::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);
	FArchive& UnderlyingArchive = Record.GetUnderlyingArchive();

	UnderlyingArchive.UsingCustomVersion(FRenderingObjectVersion::GUID);
	UnderlyingArchive.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	UnderlyingArchive.UsingCustomVersion(FNaniteResearchStreamObjectVersion::GUID);

	// Make a copy of the current code before we change it
	const FString PreFixUp = Code;

	bool bDidUpdate = false;

	if (UnderlyingArchive.UEVer() < VER_UE4_INSTANCED_STEREO_UNIFORM_UPDATE)
	{
		// Look for WorldPosition rename
		if (Code.ReplaceInline(TEXT("Parameters.WorldPosition"), TEXT("Parameters.AbsoluteWorldPosition"), ESearchCase::CaseSensitive) > 0) //DF_TODO
		{
			bDidUpdate = true;
		}
	}
	// Fix up uniform references that were moved from View to Frame as part of the instanced stereo implementation
	else if (UnderlyingArchive.UEVer() < VER_UE4_INSTANCED_STEREO_UNIFORM_REFACTOR)
	{
		// Uniform members that were moved from View to Frame
		static const FString UniformMembers[] = {
			FString("FieldOfViewWideAngles"),
			FString("PrevFieldOfViewWideAngles"),
			FString("ViewRectMin"),
			FString("ViewSizeAndInvSize"),
			FString("BufferSizeAndInvSize"),
			FString("ExposureScale"),
			FString("DiffuseOverrideParameter"),
			FString("SpecularOverrideParameter"),
			FString("NormalOverrideParameter"),
			FString("RoughnessOverrideParameter"),
			FString("PrevFrameGameTime"),
			FString("PrevFrameRealTime"),
			FString("OutOfBoundsMask"),
			FString("WorldCameraMovementSinceLastFrame"),
			FString("CullingSign"),
			FString("NearPlane"),
			FString("GameTime"),
			FString("RealTime"),
			FString("Random"),
			FString("FrameNumber"),
			FString("CameraCut"),
			FString("UseLightmaps"),
			FString("UnlitViewmodeMask"),
			FString("DirectionalLightColor"),
			FString("DirectionalLightDirection"),
			FString("DirectionalLightShadowTransition"),
			FString("DirectionalLightShadowSize"),
			FString("DirectionalLightScreenToShadow"),
			FString("DirectionalLightShadowDistances"),
			FString("UpperSkyColor"),
			FString("LowerSkyColor"),
			FString("TranslucencyLightingVolumeMin"),
			FString("TranslucencyLightingVolumeInvSize"),
			FString("TemporalAAParams"),
			FString("CircleDOFParams"),
			FString("DepthOfFieldFocalDistance"),
			FString("DepthOfFieldScale"),
			FString("DepthOfFieldFocalLength"),
			FString("DepthOfFieldFocalRegion"),
			FString("DepthOfFieldNearTransitionRegion"),
			FString("DepthOfFieldFarTransitionRegion"),
			FString("MotionBlurNormalizedToPixel"),
			FString("GeneralPurposeTweak"),
			FString("DemosaicVposOffset"),
			FString("IndirectLightingColorScale"),
			FString("HDR32bppEncodingMode"),
			FString("AtmosphericFogSunDirection"),
			FString("AtmosphericFogSunPower"),
			FString("AtmosphericFogPower"),
			FString("AtmosphericFogDensityScale"),
			FString("AtmosphericFogDensityOffset"),
			FString("AtmosphericFogGroundOffset"),
			FString("AtmosphericFogDistanceScale"),
			FString("AtmosphericFogAltitudeScale"),
			FString("AtmosphericFogHeightScaleRayleigh"),
			FString("AtmosphericFogStartDistance"),
			FString("AtmosphericFogDistanceOffset"),
			FString("AtmosphericFogSunDiscScale"),
			FString("AtmosphericFogRenderMask"),
			FString("AtmosphericFogInscatterAltitudeSampleNum"),
			FString("AtmosphericFogSunColor"),
			FString("AmbientCubemapTint"),
			FString("AmbientCubemapIntensity"),
			FString("RenderTargetSize"),
			FString("SkyLightParameters"),
			FString("SceneFString(TEXTureMinMax"),
			FString("SkyLightColor"),
			FString("SkyIrradianceEnvironmentMap"),
			FString("MobilePreviewMode"),
			FString("HMDEyePaddingOffset"),
			FString("DirectionalLightShadowFString(TEXTure"),
			FString("SamplerState"),
		};

		const FString ViewUniformName("View.");
		const FString FrameUniformName("Frame.");
		for (const FString& Member : UniformMembers)
		{
			const FString SearchString = FrameUniformName + Member;
			const FString ReplaceString = ViewUniformName + Member;
			if (Code.ReplaceInline(*SearchString, *ReplaceString, ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}
	}

	if (UnderlyingArchive.CustomVer(FRenderingObjectVersion::GUID) < FRenderingObjectVersion::RemovedRenderTargetSize)
	{
		if (Code.ReplaceInline(TEXT("View.RenderTargetSize"), TEXT("View.BufferSizeAndInvSize.xy"), ESearchCase::CaseSensitive) > 0)
		{
			bDidUpdate = true;
		}
	}

	if (UnderlyingArchive.CustomVer(FNaniteResearchStreamObjectVersion::GUID) < FNaniteResearchStreamObjectVersion::LWCTypesInShaders)
	{
		static const TCHAR* UniformMembers[] =
		{
			TEXT("WorldToClip"),
			TEXT("ClipToWorld"),
			TEXT("ScreenToWorld"),
			TEXT("PrevClipToWorld"),
			TEXT("WorldCameraOrigin"),
			TEXT("WorldViewOrigin"),
			TEXT("PrevWorldCameraOrigin"),
			TEXT("PrevWorldViewOrigin"),
			TEXT("PreViewTranslation"),
			TEXT("PrevPreViewTranslation"),
		};

		for (const TCHAR* Member : UniformMembers)
		{
			const FString ViewSearchString = FString("View.") + Member;
			const FString ReplaceString = FString("DFDemote(ResolvedView.") + Member + FString(")");

			if (Code.ReplaceInline(*ViewSearchString, *ReplaceString, ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}

		// We really want to replace all instances of 'View.Member' and 'ResolvedView.Member' with 'DFDemote(ResolvedView.Member)'
		// But since this is just dumb string processing and we're not really attempting to parse HLSL, replacing 'View.Member' will also match 'ResolvedVIEW.Member', and turn it into 'ResolvedDFDemote(ResolvedView.Member)'
		// So we just allow that to happen, and then fix up any instances of 'ResolvedDFDemote' here
		// This is admittedly pretty ugly...if this gets any worse probably need to just add a real HLSL parser here
		if (Code.ReplaceInline(TEXT("ResolvedDFDemote(ResolvedView."), TEXT("DFDemote(ResolvedView."), ESearchCase::CaseSensitive) > 0)
		{
			bDidUpdate = true;
		}

		static const TCHAR* GlobalExpressionsToReplace[] =
		{
			TEXT("GetPrimitiveData(Parameters).WorldToLocal"),
			TEXT("GetPrimitiveData(Parameters).LocalToWorld"),
			TEXT("GetPrimitiveData(Parameters.PrimitiveId).WorldToLocal"),
			TEXT("GetPrimitiveData(Parameters.PrimitiveId).LocalToWorld"),
			TEXT("Parameters.AbsoluteWorldPosition"),
		};
		static const TCHAR* GlobalExpressionsReplacement[] =
		{
			TEXT("GetWorldToLocal(Parameters)"),
			TEXT("GetLocalToWorld(Parameters)"),
			TEXT("GetWorldToLocal(Parameters)"),
			TEXT("GetLocalToWorld(Parameters)"),
			TEXT("GetWorldPosition(Parameters)"),
		};
		
		int NumGlobalExpressionsToReplace = sizeof(GlobalExpressionsToReplace)/sizeof(GlobalExpressionsToReplace[0]);
		for (int Index = 0; Index < NumGlobalExpressionsToReplace; Index++)
		{
			if (Code.ReplaceInline(GlobalExpressionsToReplace[Index], GlobalExpressionsReplacement[Index], ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}

		static const TCHAR* GlobalExpressionsToDemote[] =
		{
			TEXT("GetWorldPosition(Parameters)"),
			TEXT("GetPrevWorldPosition(Parameters)"),
			TEXT("GetObjectWorldPosition(Parameters)"),
			TEXT("GetWorldToLocal(Parameters)"),
			TEXT("GetLocalToWorld(Parameters)")
		};

		for (const TCHAR* Expression : GlobalExpressionsToDemote)
		{
			const FString ReplaceString = FString::Printf(TEXT("WSDemote(%s)"), Expression);
			if (Code.ReplaceInline(Expression, *ReplaceString, ESearchCase::CaseSensitive) > 0)
			{
				bDidUpdate = true;
			}
		}
	}

	// If we made changes, copy the original into the description just in case
	if (bDidUpdate)
	{
		Desc += TEXT("\n*** Original source before expression upgrade ***\n");
		Desc += PreFixUp;
		UE_LOGF(LogMaterial, Log, "Uniform references updated for custom material expression %ls.", *Description);
	}
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSwitch
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSwitch& Switch = GetOwner();
	// if the input is hooked up, use it, otherwise use the internal constant
	int32 CompiledSwitchValue = Switch.SwitchValue.GetTracedInput().Expression ? Switch.SwitchValue.Compile(Compiler) : Compiler->Constant(Switch.ConstSwitchValue);
	int32 CompiledDefault = Switch.Default.GetTracedInput().Expression ? Switch.Default.Compile(Compiler) : Compiler->Constant(Switch.ConstDefault);

	TArray<int32> CompiledInputs;

	for (int32 i = 0; i < Switch.Inputs.Num(); i++)
	{
		if (!Switch.Inputs[i].Input.GetTracedInput().Expression)
		{
			return Compiler->Errorf(TEXT("Texture Multiplexer missing input %d (%s)"), i + 1, *Switch.Inputs[i].InputName.ToString());
		}
		int32 InputCode = Switch.Inputs[i].Input.Compile(Compiler);
		if (InputCode < 0)
		{
			return InputCode;
		}
		CompiledInputs.Add(InputCode);
	}

	return Compiler->Switch(CompiledSwitchValue, CompiledDefault, CompiledInputs);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialFunction bodies that need Engine types, called through the material build host.
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
UMaterialInterface* UE::Materials::Private::MaterialFunction_GetPreviewMaterialImpl(UMaterialFunction& Function)
{
	FMaterialFunctionBuildData& BuildData = Function.GetPartial<FMaterialFunctionBuildData>();
	TObjectPtr<UMaterial>& PreviewMaterial = BuildData.PreviewMaterial;
	if( nullptr == PreviewMaterial )
	{
		PreviewMaterial = NewObject<UMaterial>(&Function, NAME_None, RF_Transient | RF_Public);
		PreviewMaterial->bIsPreviewMaterial = true;

		PreviewMaterial->GetPartial<FMaterialBuildData>().AssignExpressionCollection(BuildData.GetExpressionCollection());
		//Update cached expression data to ensure function calls are populated for resolving the preview
		PreviewMaterial->UpdateCachedExpressionData();

		// Find the output with bLastPreviewed set to true preferably expression.
		UMaterialExpressionFunctionOutput* PreviewOutput = nullptr;
		for (UMaterialExpression* Expression : Function.GetExpressions())
		{
			UMaterialExpressionFunctionOutput* Output = Cast<UMaterialExpressionFunctionOutput>(Expression);
			if (Output && (!PreviewOutput || Output->bLastPreviewed))
			{
				PreviewOutput = Output;
				if (Output->bLastPreviewed)
				{
					break;
				}
			}
		}

		// Set the chosen output as preview.
		if (PreviewOutput != nullptr)
		{
			// Apply Unlit when using a non Surface Domain, similar to UE::MaterialBuild::ConnectExpressionToPreviewMaterial
			const TOptional<EMaterialShadingModel> ShadingModelOverride = BuildData.PreviewMaterialDomain == MD_Surface ? BuildData.GetPreviewShadingModelOverride() : TOptional<EMaterialShadingModel>();
			UE::MaterialBuild::ConnectExpressionToPreviewMaterial(PreviewOutput, PreviewMaterial, 0, ShadingModelOverride);
		}

		PreviewMaterial->MaterialDomain = BuildData.PreviewMaterialDomain;

		//Compile the material.
		PreviewMaterial->PreEditChange(nullptr);
		PreviewMaterial->PostEditChange();
	}
	return PreviewMaterial;
}

void UE::Materials::Private::MaterialFunction_PostEditChangePropertyImpl(UMaterialFunction& Function, FPropertyChangedEvent& PropertyChangedEvent)
{
	// many property changes can require rebuild of graph so always mark as changed
	// not interested in PostEditChange calls though as the graph may have instigated it
	if (PropertyChangedEvent.Property && Function.GetPartial<FMaterialFunctionBuildData>().MaterialGraph)
	{
		GEditorMaterialGraphProvider->NotifyMaterialFunctionGraphChanged(&Function);
	}
}

bool UE::Materials::Private::MaterialFunction_ValidateFunctionUsageImpl(UMaterialFunction& Function, FMaterialCompiler* Compiler, const FFunctionExpressionOutput& Output)
{
	bool bHasValidOutput = true;
	int32 NumInputs = 0;
	int32 NumOutputs = 0;

	const EMaterialFunctionUsage Usage = Function.GetMaterialFunctionUsage();
	if (Usage != EMaterialFunctionUsage::MaterialLayer && Usage != EMaterialFunctionUsage::MaterialLayerBlend)
	{
		return bHasValidOutput;
	}

	for (UMaterialExpression* Expression : Function.GetExpressions())
	{
		if (UMaterialExpressionFunctionInput* InputExpression = Cast<UMaterialExpressionFunctionInput>(Expression))
		{
			if (InputExpression->GetInputValueType(0) == MCT_MaterialAttributes)
			{
				++NumInputs;
			}
		}
		else if (UMaterialExpressionFunctionOutput* OutputExpression = Cast<UMaterialExpressionFunctionOutput>(Expression))
		{
			if (OutputExpression->GetOutputValueType(0) == MCT_MaterialAttributes)
			{
				++NumOutputs;
			}
		}
	}

	if (NumOutputs != AcceptableNumLayerBlendMAOutputs)
	{
		UMaterialExpressionMaterialAttributeLayers::LogError(Compiler, TEXT("Function %s: must have exactly %d Material Attributes type output node. It has %d"), *Function.GetName(), AcceptableNumLayerBlendMAOutputs, NumOutputs);
		bHasValidOutput = false;
	}

	if (Usage == EMaterialFunctionUsage::MaterialLayer && NumInputs > AcceptableNumLayerMAInputs)
	{
		UMaterialExpressionMaterialAttributeLayers::LogError(Compiler, TEXT("Layer %s: can only have up to %d Material Attributes type input node. It has %d"), *Function.GetName(), AcceptableNumLayerMAInputs, NumInputs);
		bHasValidOutput = false;
	}
	else if (Usage == EMaterialFunctionUsage::MaterialLayerBlend && NumInputs != AcceptableNumBlendMAInputs)
	{
		UMaterialExpressionMaterialAttributeLayers::LogError(Compiler, TEXT("Blend %s: must have exactly %d Material Attributes type input node. It has %d"), *Function.GetName(), AcceptableNumBlendMAInputs, NumInputs);
		bHasValidOutput = false;
	}

	return bHasValidOutput;
}

int32 UE::Materials::Private::MaterialFunction_CompileImpl(UMaterialFunction& Function, FMaterialCompiler* Compiler, const FFunctionExpressionOutput& Output)
{
	int32 ReturnValue = INDEX_NONE;

	if (Function.ValidateFunctionUsage(Compiler, Output))
	{
		if (Output.ExpressionOutput->OutputAggregate)
		{
			// A call compiles the output's input directly, so the check in UMaterialExpressionFunctionOutput::Compile is not reached.
			ReturnValue = Compiler->Errorf(TEXT("Function output '%s' declares aggregate '%s', which requires the new material translator."), *Output.ExpressionOutput->OutputName.ToString(), *Output.ExpressionOutput->OutputAggregate->GetName());
		}
		else if (Output.ExpressionOutput->A.GetTracedInput().Expression)
		{
			// Compile the given function output
			ReturnValue = Output.ExpressionOutput->A.Compile(Compiler);
		}
		else
		{
			ReturnValue = Compiler->Errorf(TEXT("Missing function output connection '%s'"), *Output.ExpressionOutput->OutputName.ToString());
		}
	}

	return ReturnValue;
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialFunctionInstance
///////////////////////////////////////////////////////////////////////////////

UMaterialFunctionInstance::UMaterialFunctionInstance(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	PreviewMaterial = nullptr;
	GetPartial<FMaterialFunctionInterfaceBuildData>().ThumbnailInfo = nullptr;
#endif
}

void UMaterialFunctionInstance::SetParent(UMaterialFunctionInterface* NewParent)
{
	Parent = NewParent;
	MaterialFunctionUsage = NewParent->GetMaterialFunctionUsage();
	Base = GetBaseFunction();

#if WITH_EDITOR
	// The new chain can add or remove a final ancestor, for this instance and the ones below it
	EnforceFinal();
	if (GIsEditor && IsInGameThread())
	{
		EnforceFinalOnDescendants();
	}
#endif
}

EMaterialFunctionUsage UMaterialFunctionInstance::GetMaterialFunctionUsage()
{
	UMaterialFunctionInterface* BaseFunction = GetBaseFunction();
	return BaseFunction ? BaseFunction->GetMaterialFunctionUsage() : EMaterialFunctionUsage::Default;
}

UMaterialFunction* UMaterialFunctionInstance::GetBaseFunction(FMFRecursionGuard RecursionGuard)
{
	if (!Parent || RecursionGuard.Contains(this))
	{
		return nullptr;
	}

	RecursionGuard.Set(this);
	return Parent->GetBaseFunction(RecursionGuard);
}

const UMaterialFunction* UMaterialFunctionInstance::GetBaseFunction(FMFRecursionGuard RecursionGuard) const
{
	if (!Parent || RecursionGuard.Contains(this))
	{
		return nullptr;
	}

	RecursionGuard.Set(this);
	return Parent->GetBaseFunction(RecursionGuard);
}

UMaterialFunctionInterface* UMaterialFunctionInstance::GetBaseFunctionInterface()
{
	return GetBaseFunction();
}

const UMaterialFunctionInterface* UMaterialFunctionInstance::GetBaseFunctionInterface() const
{
	return GetBaseFunction();
}

bool UMaterialFunctionInstance::HasStaticPermutationOverrides() const
{
	// Only entries flagged as overrides change shader code
	return StaticSwitchParameterValues.ContainsByPredicate([](FStaticSwitchParameter const& InParameter) { return InParameter.bOverride; })
		|| StaticComponentMaskParameterValues.ContainsByPredicate([](FStaticComponentMaskParameter const& InParameter) { return InParameter.bOverride; });
}

#if WITH_EDITOR
UMaterialFunctionInstance const* UMaterialFunctionInstance::FindFinalInstance() const
{
	// Bounded walk, a corrupt parent chain can loop
	TArray<UMaterialFunctionInstance const*, TInlineAllocator<8>> Visited;
	for (UMaterialFunctionInstance const* Instance = this; Instance && !Visited.Contains(Instance); Instance = Cast<UMaterialFunctionInstance>(Instance->Parent))
	{
		if (Instance->bFinal)
		{
			return Instance;
		}
		Visited.Add(Instance);
	}
	return nullptr;
}

bool UMaterialFunctionInstance::IsFinalOrHasFinalAncestor() const
{
	return FindFinalInstance() != nullptr;
}

UMaterialFunctionInstance const* UMaterialFunctionInstance::FindFinalAncestor() const
{
	UMaterialFunctionInstance const* ParentInstance = Cast<UMaterialFunctionInstance>(Parent);
	return ParentInstance ? ParentInstance->FindFinalInstance() : nullptr;
}

namespace MaterialFunctionInstance_Private
{
	/** Moves the entries of InOutParameters flagged as overrides to OutStashedParameters, or removes them when it is null. */
	template <typename ParameterType>
	static void RemoveStaticOverrides(TArray<ParameterType>& InOutParameters, TArray<ParameterType>* OutStashedParameters)
	{
		for (int32 ParameterIndex = InOutParameters.Num() - 1; ParameterIndex >= 0; --ParameterIndex)
		{
			if (!InOutParameters[ParameterIndex].bOverride)
			{
				continue;
			}
			if (OutStashedParameters)
			{
				OutStashedParameters->Insert(MoveTemp(InOutParameters[ParameterIndex]), 0);
			}
			InOutParameters.RemoveAt(ParameterIndex);
		}
	}

	/** Moves InOutStashedParameters back, replacing the entries InOutParameters has for the same parameters. */
	template <typename ParameterType>
	static void RestoreStaticOverrides(TArray<ParameterType>& InOutParameters, TArray<ParameterType>& InOutStashedParameters)
	{
		for (ParameterType& StashedParameter : InOutStashedParameters)
		{
			InOutParameters.RemoveAll([&StashedParameter](ParameterType const& InParameter) { return InParameter.ParameterInfo == StashedParameter.ParameterInfo; });
			InOutParameters.Add(MoveTemp(StashedParameter));
		}
		InOutStashedParameters.Reset();
	}
}

bool UMaterialFunctionInstance::EnforceFinal()
{
	const bool bHasStash = HasStashedStaticPermutationOverrides();
	if (!FindFinalAncestor())
	{
		if (!bHasStash)
		{
			return false;
		}
		MaterialFunctionInstance_Private::RestoreStaticOverrides(StaticSwitchParameterValues, FinalStashStaticSwitchParameterValues);
		MaterialFunctionInstance_Private::RestoreStaticOverrides(StaticComponentMaskParameterValues, FinalStashStaticComponentMaskParameterValues);
		return true;
	}

	if (!HasStaticPermutationOverrides())
	{
		return false;
	}

	// With overrides already stashed these are new ones written past the editor's locks, they are dropped
	MaterialFunctionInstance_Private::RemoveStaticOverrides(StaticSwitchParameterValues, bHasStash ? nullptr : &FinalStashStaticSwitchParameterValues);
	MaterialFunctionInstance_Private::RemoveStaticOverrides(StaticComponentMaskParameterValues, bHasStash ? nullptr : &FinalStashStaticComponentMaskParameterValues);
	return true;
}

bool UMaterialFunctionInstance::EnforceFinalOnDescendants()
{
	bool bChanged = false;
	for (TObjectIterator<UMaterialFunctionInstance> It(RF_ClassDefaultObject); It; ++It)
	{
		UMaterialFunctionInstance* Candidate = *It;
		if (Candidate == this)
		{
			continue;
		}

		// Bounded walk, a corrupt parent chain can loop
		bool bBelowThis = false;
		TArray<UMaterialFunctionInstance const*, TInlineAllocator<8>> Visited;
		for (UMaterialFunctionInstance const* Ancestor = Cast<UMaterialFunctionInstance>(Candidate->Parent); Ancestor && !bBelowThis && !Visited.Contains(Ancestor); Ancestor = Cast<UMaterialFunctionInstance>(Ancestor->Parent))
		{
			Visited.Add(Ancestor);
			bBelowThis = Ancestor == this;
		}
		if (!bBelowThis)
		{
			continue;
		}

		const bool bHadStashedOverrides = Candidate->HasStashedStaticPermutationOverrides();
		if (!Candidate->EnforceFinal())
		{
			continue;
		}
		bChanged = true;

		if (Candidate->HasStashedStaticPermutationOverrides())
		{
			UE_LOGF(LogMaterial, Warning, "Material function instance '%ls' derives from final '%ls', so its static parameter overrides are blocked.",
				*Candidate->GetPathName(), *GetPathNameSafe(Candidate->FindFinalAncestor()));
		}
		else if (bHadStashedOverrides)
		{
			// Overrides that were put back missed the parameter renames made while they were stashed
			Candidate->UpdateParameterSet();
		}
	}
	return bChanged;
}

bool UMaterialFunctionInstance::HasStashedStaticPermutationOverrides() const
{
	return !FinalStashStaticSwitchParameterValues.IsEmpty() || !FinalStashStaticComponentMaskParameterValues.IsEmpty();
}

bool UMaterialFunctionInstance::IsStaticParameterStashedForFinal(FName InParameterName) const
{
	return FinalStashStaticSwitchParameterValues.ContainsByPredicate([InParameterName](FStaticSwitchParameter const& InParameter) { return InParameter.ParameterInfo.Name == InParameterName; })
		|| FinalStashStaticComponentMaskParameterValues.ContainsByPredicate([InParameterName](FStaticComponentMaskParameter const& InParameter) { return InParameter.ParameterInfo.Name == InParameterName; });
}

bool UMaterialFunctionInstance::ClearStashedStaticPermutationOverrides()
{
	if (!HasStashedStaticPermutationOverrides())
	{
		return false;
	}

	// No recompile, materials already compile this instance without them
	Modify();
	FinalStashStaticSwitchParameterValues.Reset();
	FinalStashStaticComponentMaskParameterValues.Reset();
	return true;
}

bool UMaterialFunctionInstance::IsStaticPermutationAllowed() const
{
	return FindFinalAncestor() == nullptr;
}

namespace MaterialFunctionInstance_Private
{
	/**
	 * Final changes which static overrides the descendants of InInstance may store, so the rule is enforced on the loaded ones
	 * first. Recompiling then bumps its StateId, which is in the shader map id of every material that uses it or a descendant,
	 * and recompiles those materials. Descendants whose overrides are stashed are reported, as they are on load and by data
	 * validation.
	 */
	static void RecompileAfterFinalChange(UMaterialFunctionInstance& InInstance)
	{
		InInstance.EnforceFinalOnDescendants();

		FMaterialUpdateContext UpdateContext;
		InInstance.ForceRecompileForRendering(UpdateContext, nullptr);
	}
}

void UMaterialFunctionInstance::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);

	// The parent and the static parameter arrays are editable properties, an edit of them does not come through SetParent or the editor's apply
	EnforceFinal();

	const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
	if (MemberPropertyName == GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, bFinal) || MemberPropertyName == GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, Parent))
	{
		MaterialFunctionInstance_Private::RecompileAfterFinalChange(*this);
	}
}

void UMaterialFunctionInstance::PostTransacted(const FTransactionObjectEvent& TransactionEvent)
{
	Super::PostTransacted(TransactionEvent);

	// PostEditUndo gets no property change event naming bFinal or Parent, the transaction event does
	if (TransactionEvent.GetEventType() == ETransactionObjectEventType::UndoRedo
		&& (TransactionEvent.GetChangedProperties().Contains(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, bFinal))
			|| TransactionEvent.GetChangedProperties().Contains(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, Parent))))
	{
		MaterialFunctionInstance_Private::RecompileAfterFinalChange(*this);
	}
}

void UMaterialFunctionInstance::GetAssetRegistryTags(FAssetRegistryTagsContext Context) const
{
	Super::GetAssetRegistryTags(Context);

	// Emitted only when true, a missing tag means false, so ordinary function instances carry no extra tag
	if (bFinal)
	{
		Context.AddTag(FAssetRegistryTag(GET_MEMBER_NAME_CHECKED(UMaterialFunctionInstance, bFinal), TEXT("True"), FAssetRegistryTag::TT_Alphabetical));
	}

	// Always emitted, so a missing tag means the asset was saved before the tag existed. Describes this asset alone, overrides
	// stashed for a final ancestor count, they are still authored on it.
	const bool bHasOverrides = HasStaticPermutationOverrides() || HasStashedStaticPermutationOverrides();
	Context.AddTag(FAssetRegistryTag("HasStaticPermutationOverrides", bHasOverrides ? TEXT("True") : TEXT("False"), FAssetRegistryTag::TT_Alphabetical));
}

EDataValidationResult UMaterialFunctionInstance::IsDataValid(FDataValidationContext& Context) const
{
	EDataValidationResult Result = Super::IsDataValid(Context);

	if (HasStashedStaticPermutationOverrides())
	{
		Context.AddError(FText::Format(NSLOCTEXT("MaterialFunctionInstance", "StaticOverrideUnderFinal", "{0} derives from final {1}, so its static parameter overrides are blocked. Clear them with Clear Blocked Overrides in the material function instance editor."),
			FText::FromString(GetPathName()), FText::FromString(GetPathNameSafe(FindFinalAncestor()))));
		Result = EDataValidationResult::Invalid;
	}
	return Result;
}

void UMaterialFunctionInstance::UpdateParameterSet()
{
	// Renames the value of the parameter whose GUID is Guid, if any, to Name.
	auto RenameValue = [](auto& Values, const FGuid& Guid, FName Name)
	{
		for (auto& Value : Values)
		{
			if (Value.ExpressionGUID == Guid)
			{
				Value.ParameterInfo.Name = Name;
				break;
			}
		}
	};

	if (UMaterialFunction* BaseFunction = GetBaseFunction())
	{
		TArray<UMaterialFunctionInterface*> Functions;
		BaseFunction->GetDependentFunctions(Functions);
		Functions.AddUnique(BaseFunction);

		// Loop through all contained parameters and update names as needed
		for (UMaterialFunctionInterface* Function : Functions)
		{
			for (UMaterialExpression* FunctionExpression : Function->GetExpressions())
			{
				if (const UMaterialExpressionScalarParameter* ScalarParameter = Cast<const UMaterialExpressionScalarParameter>(FunctionExpression))
				{
					RenameValue(ScalarParameterValues, ScalarParameter->ExpressionGUID, ScalarParameter->ParameterName);
				}
				else if (const UMaterialExpressionVectorParameter* VectorParameter = Cast<const UMaterialExpressionVectorParameter>(FunctionExpression))
				{
					RenameValue(VectorParameterValues, VectorParameter->ExpressionGUID, VectorParameter->ParameterName);
				}
				else if (const UMaterialExpressionDoubleVectorParameter* DoubleVectorParameter = Cast<const UMaterialExpressionDoubleVectorParameter>(FunctionExpression))
				{
					RenameValue(DoubleVectorParameterValues, DoubleVectorParameter->ExpressionGUID, DoubleVectorParameter->ParameterName);
				}
				else if (const UMaterialExpressionTextureSampleParameter* TextureParameter = Cast<const UMaterialExpressionTextureSampleParameter>(FunctionExpression))
				{
					RenameValue(TextureParameterValues, TextureParameter->ExpressionGUID, TextureParameter->ParameterName);
				}
				else if (const UMaterialExpressionTextureCollectionParameter* TextureCollectionParameter = Cast<const UMaterialExpressionTextureCollectionParameter>(FunctionExpression))
				{
					RenameValue(TextureCollectionParameterValues, TextureCollectionParameter->ExpressionGUID, TextureCollectionParameter->ParameterName);
				}
				else if (const UMaterialExpressionRuntimeVirtualTextureSampleParameter* RuntimeVirtualTextureParameter = Cast<const UMaterialExpressionRuntimeVirtualTextureSampleParameter>(FunctionExpression))
				{
					RenameValue(RuntimeVirtualTextureParameterValues, RuntimeVirtualTextureParameter->ExpressionGUID, RuntimeVirtualTextureParameter->ParameterName);
				}
				else if (const UMaterialExpressionSparseVolumeTextureSampleParameter* SparseVolumeTextureParameter = Cast<const UMaterialExpressionSparseVolumeTextureSampleParameter>(FunctionExpression))
				{
					RenameValue(SparseVolumeTextureParameterValues, SparseVolumeTextureParameter->ExpressionGUID, SparseVolumeTextureParameter->ParameterName);
				}
				else if (const UMaterialExpressionSubstrateToonProfileParameter* ToonBSDFParameter = Cast<const UMaterialExpressionSubstrateToonProfileParameter>(FunctionExpression))
				{
					RenameValue(ToonProfileParameterValues, ToonBSDFParameter->ExpressionGUID, ToonBSDFParameter->ParameterName);
				}
				else if (const UMaterialExpressionFontSampleParameter* FontParameter = Cast<const UMaterialExpressionFontSampleParameter>(FunctionExpression))
				{
					RenameValue(FontParameterValues, FontParameter->ExpressionGUID, FontParameter->ParameterName);
				}
				else if (const UMaterialExpressionStaticBoolParameter* StaticSwitchParameter = Cast<const UMaterialExpressionStaticBoolParameter>(FunctionExpression))
				{
					RenameValue(StaticSwitchParameterValues, StaticSwitchParameter->ExpressionGUID, StaticSwitchParameter->ParameterName);
				}
				else if (const UMaterialExpressionStaticComponentMaskParameter* StaticComponentMaskParameter = Cast<const UMaterialExpressionStaticComponentMaskParameter>(FunctionExpression))
				{
					RenameValue(StaticComponentMaskParameterValues, StaticComponentMaskParameter->ExpressionGUID, StaticComponentMaskParameter->ParameterName);
				}
				else if (FunctionExpression)
				{
					// The parameters an expression declares besides a single one, e.g. those of a UMSL expression.
					TArray<TPair<FName, FMaterialParameterMetadata>> InnerParameters;
					FunctionExpression->GetInnerParameters(InnerParameters);
					for (const TPair<FName, FMaterialParameterMetadata>& Declared : InnerParameters)
					{
						const FGuid& Guid = Declared.Value.ExpressionGuid;
						switch (Declared.Value.Value.Type)
						{
							case EMaterialParameterType::Scalar:
								RenameValue(ScalarParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::Vector:
								RenameValue(VectorParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::DoubleVector:
								RenameValue(DoubleVectorParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::Texture:
								RenameValue(TextureParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::TextureCollection:
								RenameValue(TextureCollectionParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::ParameterCollection:
								RenameValue(ParameterCollectionParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::Font:
								RenameValue(FontParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::RuntimeVirtualTexture:
								RenameValue(RuntimeVirtualTextureParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::SparseVolumeTexture:
								RenameValue(SparseVolumeTextureParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::ToonProfile:
								RenameValue(ToonProfileParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::MaterialCacheField:
								RenameValue(MaterialCacheFieldParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::StaticSwitch:
								RenameValue(StaticSwitchParameterValues, Guid, Declared.Key);
								break;
							case EMaterialParameterType::StaticComponentMask:
								RenameValue(StaticComponentMaskParameterValues, Guid, Declared.Key);
								break;
							default:
								break;
						}
					}
				}
			}
		}
	}
}

void UMaterialFunctionInstance::OverrideMaterialInstanceParameterValues(UMaterialInstance* Instance)
{
	// Dynamic parameters
	Instance->ScalarParameterValues = ScalarParameterValues;
	Instance->VectorParameterValues = VectorParameterValues;
	Instance->DoubleVectorParameterValues = DoubleVectorParameterValues;
	Instance->TextureParameterValues = TextureParameterValues;
	Instance->TextureCollectionParameterValues = TextureCollectionParameterValues;
	Instance->RuntimeVirtualTextureParameterValues = RuntimeVirtualTextureParameterValues;
	Instance->SparseVolumeTextureParameterValues = SparseVolumeTextureParameterValues;
	Instance->ToonProfileParameterValues = ToonProfileParameterValues;
	Instance->FontParameterValues = FontParameterValues;

	// Static parameters
	FStaticParameterSet StaticParametersOverride = Instance->GetStaticParameters();
	StaticParametersOverride.StaticSwitchParameters = StaticSwitchParameterValues;
	StaticParametersOverride.EditorOnly.StaticComponentMaskParameters = StaticComponentMaskParameterValues;
	Instance->UpdateStaticPermutation(StaticParametersOverride);
}

void UMaterialFunctionInstance::UpdateFromFunctionResource()
{
	if (Parent)
	{
		Parent->UpdateFromFunctionResource();
	}
}

void UMaterialFunctionInstance::GetInputsAndOutputs(TArray<struct FFunctionExpressionInput>& OutInputs, TArray<struct FFunctionExpressionOutput>& OutOutputs) const
{
	if (Parent)
	{
		Parent->GetInputsAndOutputs(OutInputs, OutOutputs);
	}
}
#endif // WITH_EDITOR

bool UMaterialFunctionInstance::ValidateFunctionUsage(class FMaterialCompiler* Compiler, const FFunctionExpressionOutput& Output)
{
	return Parent ? Parent->ValidateFunctionUsage(Compiler, Output) : false;
}

#if WITH_EDITORONLY_DATA
void UMaterialFunctionInstance::Serialize(FArchive& Ar)
{
	FGuid OldStateId;
	// catch assets saved without proper StateId
	if (Ar.IsLoading() && Ar.IsPersistent())
	{
		OldStateId = StateId;
		StateId.Invalidate();
	}

	Super::Serialize(Ar);

	if (Ar.IsLoading() && Ar.IsPersistent())
	{
		if (!StateId.IsValid())
		{
			UE_LOGF(LogMaterial, Warning, "%ls was saved without a valid StateId (old asset?). This will cause all materials using it to recompile their shaders on each load - please resave to fix.", *GetName());
			StateId = OldStateId;
		}
	}
}
#endif

void UMaterialFunctionInstance::PostLoad()
{
	Super::PostLoad();

	if (Parent)
	{
		Parent->ConditionalPostLoad();
	}

#if WITH_EDITORONLY_DATA
	for (const FScalarParameterValue& Param : ScalarParameterValues)
	{
		if (UCurveLinearColor* Curve = Cast<UCurveLinearColor>(Param.AtlasData.Curve.Get()))
		{
			Curve->ConditionalPostLoad();
		}

		if (UCurveLinearColorAtlas* Atlas = Cast<UCurveLinearColorAtlas>(Param.AtlasData.Atlas.Get()))
		{
			Atlas->ConditionalPostLoad();
		}
	}
#endif // WITH_EDITORONLY_DATA

	for (const FTextureParameterValue& Param : TextureParameterValues)
	{
		if (UTexture* Texture = Param.ParameterValue)
		{
			Texture->ConditionalPostLoad();
		}
	}

	for (const FTextureCollectionParameterValue& Param : TextureCollectionParameterValues)
	{
		if (UTextureCollection* TextureCollection = Param.ParameterValue)
		{
			TextureCollection->ConditionalPostLoad();
		}
	}

	for (const FFontParameterValue& Param : FontParameterValues)
	{
		if (UFont* Font = Param.FontValue)
		{
			Font->ConditionalPostLoad();
		}
	}

	for (const FRuntimeVirtualTextureParameterValue& Param : RuntimeVirtualTextureParameterValues)
	{
		if (URuntimeVirtualTexture* Texture = Param.ParameterValue)
		{
			Texture->ConditionalPostLoad();
		}
	}

	for (const FSparseVolumeTextureParameterValue& Param : SparseVolumeTextureParameterValues)
	{
		if (USparseVolumeTexture* Texture = Param.ParameterValue)
		{
			Texture->ConditionalPostLoad();
		}
	}

	for (const FToonProfileParameterValue& Param : ToonProfileParameterValues)
	{
		if (UToonProfile* ToonProfile = Param.ParameterValue)
		{
			ToonProfile->ConditionalPostLoad();
		}
	}

#if WITH_EDITOR
	// Same rule as material instances under a final parent, the overrides are stashed and the content is reported
	EnforceFinal();
	if (HasStashedStaticPermutationOverrides())
	{
		UE_LOGF(LogMaterial, Warning, "Material function instance '%ls' derives from final '%ls', so its static parameter overrides are blocked.",
			*GetPathName(), *GetPathNameSafe(FindFinalAncestor()));
	}
#endif // WITH_EDITOR
}

#if WITH_EDITOR
int32 UMaterialFunctionInstance::Compile(class FMaterialCompiler* Compiler, const struct FFunctionExpressionOutput& Output)
{
	return Parent ? Parent->Compile(Compiler, Output) : INDEX_NONE;
}

void UMaterialFunctionInstance::LinkIntoCaller(const TArray<FFunctionExpressionInput>& CallerInputs)
{
	if (Parent)
	{
		Parent->LinkIntoCaller(CallerInputs);
	}
}

void UMaterialFunctionInstance::UnlinkFromCaller()
{
	if (Parent)
	{
		Parent->UnlinkFromCaller();
	}
}
#endif // WITH_EDITOR

#if WITH_EDITORONLY_DATA
bool UMaterialFunctionInstance::IsDependent(UMaterialFunctionInterface* OtherFunction)
{
	return Parent ? Parent->IsDependent(OtherFunction) : false;
}

bool UMaterialFunctionInstance::IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const
{
	if (Parent)
	{
		if (!Parent->IterateDependentFunctions(Predicate))
		{
			return false;
		}
		if (!Predicate(Parent))
		{
			return false;
		}
	}
	return true;
}

void UMaterialFunctionInstance::GetDependentFunctions(TArray<UMaterialFunctionInterface*>& DependentFunctions) const
{
	if (Parent)
	{
		Parent->GetDependentFunctions(DependentFunctions);
		DependentFunctions.AddUnique(Parent);
	}
}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
UMaterialInterface* UMaterialFunctionInstance::GetPreviewMaterial()
{
	if (nullptr == PreviewMaterial)
	{
		PreviewMaterial = NewObject<UMaterialInstanceConstant>((UObject*)GetTransientPackage(), FName("None"), RF_Transient);
	}

	// Update parameters in case they've changed so we get a live preview.
	// Once the preview material is created for a material function instance we never re-create it again
	// so it is important to take parameter updates so thumbnail and preview renders are correct.
	PreviewMaterial->GetPartial<FMaterialInstanceConstantBuildData>().SetParentEditorOnly(Parent ? Parent->GetPreviewMaterial() : nullptr);
	OverrideMaterialInstanceParameterValues(PreviewMaterial);
	PreviewMaterial->PreEditChange(nullptr);
	PreviewMaterial->PostEditChange();

	return PreviewMaterial;
}

void UMaterialFunctionInstance::UpdateInputOutputTypes()
{
	if (Parent)
	{
		Parent->UpdateInputOutputTypes();
	}
}

bool UMaterialFunctionInstance::HasFlippedCoordinates() const
{
	return Parent ? Parent->HasFlippedCoordinates() : false;
}

bool UMaterialFunctionInstance::GetParameterOverrideValue(EMaterialParameterType Type, const FName& ParameterName, FMaterialParameterMetadata& OutResult, FMFRecursionGuard RecursionGuard) const
{
	const FMemoryImageMaterialParameterInfo ParameterInfo(ParameterName);

	bool bResult = false;
	switch (Type)
	{
	case EMaterialParameterType::Scalar: bResult = GameThread_GetParameterValue(ScalarParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::Vector: bResult = GameThread_GetParameterValue(VectorParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::DoubleVector: bResult = GameThread_GetParameterValue(DoubleVectorParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::Texture: bResult = GameThread_GetParameterValue(TextureParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::TextureCollection: bResult = GameThread_GetParameterValue(TextureCollectionParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::RuntimeVirtualTexture: bResult = GameThread_GetParameterValue(RuntimeVirtualTextureParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::SparseVolumeTexture: bResult = GameThread_GetParameterValue(SparseVolumeTextureParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::ToonProfile: bResult = GameThread_GetParameterValue(ToonProfileParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::MaterialCacheField: bResult = GameThread_GetParameterValue(MaterialCacheFieldParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::Font: bResult = GameThread_GetParameterValue(FontParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::StaticSwitch: bResult = GameThread_GetParameterValue(StaticSwitchParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::ParameterCollection: bResult = GameThread_GetParameterValue(ParameterCollectionParameterValues, ParameterInfo, OutResult); break;
	case EMaterialParameterType::StaticComponentMask: bResult = GameThread_GetParameterValue(StaticComponentMaskParameterValues, ParameterInfo, OutResult); break;
	default: checkNoEntry(); break;
	}

	if (!bResult && Parent && !RecursionGuard.Contains(this))
	{
		RecursionGuard.Set(this);
		bResult = Parent->GetParameterOverrideValue(Type, ParameterName, OutResult, RecursionGuard);
	}

	return bResult;
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMaterialFunctionCall
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
void FMaterialExpressionMaterialFunctionCallTranslation::LinkFunctionIntoCaller(FMaterialCompiler* Compiler)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	Call.MaterialFunction->LinkIntoCaller(Call.FunctionInputs);
	PushParameterOwner(Compiler);
}

void FMaterialExpressionMaterialFunctionCallTranslation::UnlinkFunctionFromCaller(FMaterialCompiler* Compiler)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	PopParameterOwner(Compiler);
	Call.MaterialFunction->UnlinkFromCaller();
}

void FMaterialExpressionMaterialFunctionCallTranslation::PushParameterOwner(FMaterialCompiler* Compiler)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	// Update parameter owner when stepping into layer functions.
	// This is an optional step when we only want to march the material graph (e.g. to gather Substrate material topology)
	if (Compiler && Call.FunctionParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
	{
		Compiler->PushParameterOwner(Call.FunctionParameterInfo);
	}
}

void FMaterialExpressionMaterialFunctionCallTranslation::PopParameterOwner(FMaterialCompiler* Compiler)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	if (Compiler && Call.FunctionParameterInfo.Association != EMaterialParameterAssociation::GlobalParameter)
	{
		const FMaterialParameterInfo PoppedParameterInfo = Compiler->PopParameterOwner();
		check(PoppedParameterInfo == Call.FunctionParameterInfo);
	}
}

int32 FMaterialExpressionMaterialFunctionCallTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	if (!Call.MaterialFunction)
	{
		return Compiler->Errorf(TEXT("Missing Material Function"));
	}

	// Verify that all function inputs and outputs are in a valid state to be linked into this material for compiling
	for (int32 i = 0; i < Call.FunctionInputs.Num(); i++)
	{
		if (!Call.FunctionInputs[i].ExpressionInput)
		{
			return Compiler->Errorf(TEXT("Function (%s) call input with index %d is unset."), *Call.MaterialFunction->GetPathName(), i);
		}
	}

	for (int32 i = 0; i < Call.FunctionOutputs.Num(); i++)
	{
		if (!Call.FunctionOutputs[i].ExpressionOutput)
		{
			return Compiler->Errorf(TEXT("Function (%s) call output with index %d is unset."), *Call.MaterialFunction->GetPathName(), i);
		}
	}

	if (!Call.FunctionOutputs.IsValidIndex(OutputIndex))
	{
		return Compiler->Errorf(TEXT("Invalid function (%s) output"), *Call.MaterialFunction->GetPathName());
	}

	// Link the function's inputs into the caller graph before entering
	LinkFunctionIntoCaller(Compiler);

	// Some functions (e.g. layers) don't benefit from re-using state so we locally create one as we did before sharing was added
	FMaterialFunctionCompileState LocalState(&Call);

	// Tell the compiler that we are entering a function
	const int32 ExpressionStackCheckSize = Call.SharedCompileState ? Call.SharedCompileState->ExpressionStack.Num() : 0;
	Compiler->PushFunction(Call.SharedCompileState ? Call.SharedCompileState : &LocalState);

	// Compile the requested output
	const int32 ReturnValue = Call.MaterialFunction->Compile(Compiler, Call.FunctionOutputs[OutputIndex]);

	// Tell the compiler that we are leaving a function
	FMaterialFunctionCompileState* CompileState = Compiler->PopFunction();
	check(!Call.SharedCompileState || CompileState->ExpressionStack.Num() == ExpressionStackCheckSize);

	// Restore the function since we are leaving it
	UnlinkFunctionFromCaller(Compiler);

	return ReturnValue;
}

void FMaterialExpressionMaterialFunctionCallTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	if (OutputIndex >= 0 && OutputIndex < Call.FunctionOutputs.Num() && Call.FunctionOutputs[OutputIndex].ExpressionOutput)
	{
		LinkFunctionIntoCaller(nullptr);
		Call.FunctionOutputs[OutputIndex].ExpressionOutput->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, 0);
		UnlinkFunctionFromCaller(nullptr);
		return;
	}
}

FSubstrateOperator* FMaterialExpressionMaterialFunctionCallTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionMaterialFunctionCall& Call = GetOwner();
	if (OutputIndex >= 0 && OutputIndex < Call.FunctionOutputs.Num() && Call.FunctionOutputs[OutputIndex].ExpressionOutput)
	{
		LinkFunctionIntoCaller(nullptr);
		FMaterialFunctionCompileState LocalState(&Call);
		SubstrateTranslatorData.PushFunction(Call.SharedCompileState ? Call.SharedCompileState : &LocalState);

		FSubstrateOperator* ResultingOperator = Call.FunctionOutputs[OutputIndex].ExpressionOutput->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, Parent, 0);

		SubstrateTranslatorData.PopFunction();
		UnlinkFunctionFromCaller(nullptr);
		return ResultingOperator;
	}
	return nullptr;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFunctionInput
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionFunctionInputTranslation::CompilePreviewValue(FMaterialCompiler* Compiler)
{
	UMaterialExpressionFunctionInput& Input = GetOwner();
	if (Input.Preview.GetTracedInput().Expression)
	{
		int32 ExpressionResult;
		if (Input.Preview.Expression->GetOuter() == Input.GetOuter())
		{
			ExpressionResult = Input.Preview.Compile(Compiler);
		}
		else
		{
			FMaterialFunctionCompileState* FunctionState = Compiler->PopFunction();
			ExpressionResult = Input.Preview.Compile(Compiler);
			Compiler->PushFunction(FunctionState);
		}
		return ExpressionResult;
	}
	else
	{
		const FGuid AttributeID = Compiler->GetMaterialAttribute();

		// Compile PreviewValue if Preview was not connected
		switch (Input.InputType)
		{
		case FunctionInput_Scalar:
			return Compiler->Constant(Input.PreviewValue.X);
		case FunctionInput_Vector2:
			return Compiler->Constant2(Input.PreviewValue.X, Input.PreviewValue.Y);
		case FunctionInput_Vector3:
			return Compiler->Constant3(Input.PreviewValue.X, Input.PreviewValue.Y, Input.PreviewValue.Z);
		case FunctionInput_Vector4:
			return Compiler->Constant4(Input.PreviewValue.X, Input.PreviewValue.Y, Input.PreviewValue.Z, Input.PreviewValue.W);
		case FunctionInput_MaterialAttributes:
		{
			if (AttributeID == FMaterialAttributeDefinitionMap::GetID(MP_EmissiveColor))
			{
				return Compiler->Constant3(Input.PreviewValue.X, Input.PreviewValue.Y, Input.PreviewValue.Z);
			}

			if (!Substrate::IsSubstrateEnabled() || AttributeID != FMaterialAttributeDefinitionMap::GetID(MP_FrontMaterial))
			{
				return FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, AttributeID);
			}
		}
		case FunctionInput_Substrate:
		{
			return UMaterialExpressionSubstrateConvertMaterialAttributes::CompileDefaultSlab(Compiler, FVector3f(Input.PreviewValue.X, Input.PreviewValue.Y, Input.PreviewValue.Z));
		}
		case FunctionInput_Texture2D:
		case FunctionInput_TextureCube:
		case FunctionInput_Texture2DArray:
		case FunctionInput_TextureExternal:
		case FunctionInput_StaticBool:
		case FunctionInput_Bool:
			return Compiler->Errorf(TEXT("Missing Preview connection for function input '%s'"), *Input.InputName.ToString());
		default:
			return Compiler->Errorf(TEXT("Unknown input type"));
		}
	}
}

int32 FMaterialExpressionFunctionInputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFunctionInput& Input = GetOwner();
	const static EMaterialValueType FunctionTypeMapping[FunctionInput_MAX] =
	{
		MCT_Float1,
		MCT_Float2,
		MCT_Float3,
		MCT_Float4,
		MCT_Texture2D,
		MCT_TextureCube,
		MCT_Texture2DArray,
		MCT_VolumeTexture,
		MCT_StaticBool,
		MCT_MaterialAttributes,
		MCT_TextureExternal,
		MCT_Bool,
		MCT_Substrate,
		MCT_Unknown
	};
	check(Input.InputType < FunctionInput_MAX);

	if (Input.InputType == FunctionInput_Aggregate)
	{
		return Compiler->Errorf(TEXT("Function input '%s' is of type Aggregate, which requires the new material translator."), *Input.InputName.ToString());
	}

	// If we are being compiled as part of a material which calls this function
	FExpressionInput* LocalPreviewDuringCompile = Input.PopEffectivePreviewDuringCompile();
	int32 ExpressionResult = INDEX_NONE;
	if (LocalPreviewDuringCompile && LocalPreviewDuringCompile->GetTracedInput().Expression)
	{
		FExpressionInput EffectivePreviewDuringCompileTracedInput = LocalPreviewDuringCompile->GetTracedInput();
		// Stay in this function if we are compiling an expression that is in the current function
		// This can happen if bUsePreviewValueAsDefault is true and the calling material didn't override the input
		if (Input.bUsePreviewValueAsDefault && EffectivePreviewDuringCompileTracedInput.Expression->GetOuter() == Input.GetOuter())
		{
			// Compile the function input
			ExpressionResult = EffectivePreviewDuringCompileTracedInput.Compile(Compiler);
		}
		else
		{
			// Tell the compiler that we are leaving the function
			FMaterialFunctionCompileState* FunctionState = Compiler->PopFunction();

			// Restore the function since we are leaving it
			FunctionState->FunctionCall->GetPartial<FMaterialExpressionMaterialFunctionCallTranslation>().PopParameterOwner(Compiler);

			// Compile the function input
			ExpressionResult = EffectivePreviewDuringCompileTracedInput.Compile(Compiler);

			// Link the function's inputs into the caller graph before entering
			FunctionState->FunctionCall->GetPartial<FMaterialExpressionMaterialFunctionCallTranslation>().PushParameterOwner(Compiler);

			// Tell the compiler that we are re-entering the function
			Compiler->PushFunction(FunctionState);
		}
	}
	else
	{
		if (!LocalPreviewDuringCompile || Input.bUsePreviewValueAsDefault)
		{
			// If we are compiling the function in a preview material, such as when editing the function,
			// Compile the preview value or texture and output a texture object.
			ExpressionResult = CompilePreviewValue(Compiler);
		}
		else
		{
			ExpressionResult = Compiler->Errorf(TEXT("Missing function input '%s'"), *Input.InputName.ToString());
		}
	}

	if (LocalPreviewDuringCompile)
	{
		Input.PushEffectivePreviewDuringCompile(LocalPreviewDuringCompile);
	}

	if (ExpressionResult != INDEX_NONE)
	{
		// Cast to the type that the function author specified
		// This will truncate (float4 -> float3) but not add components (float2 -> float3)
		// Don't change the LWC status of the type
		EMaterialValueType ResultType = FunctionTypeMapping[Input.InputType];
		if (IsLWCType(Compiler->GetParameterType(ExpressionResult)))
		{
			ResultType = MakeLWCType(ResultType);
		}

		ExpressionResult = Compiler->ValidCast(ExpressionResult, ResultType);
	}
	return ExpressionResult;
}

int32 FMaterialExpressionFunctionInputTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFunctionInput& Input = GetOwner();
	if (Input.InputType == FunctionInput_Aggregate)
	{
		return Compiler->Errorf(TEXT("Function input '%s' is of type Aggregate, which requires the new material translator."), *Input.InputName.ToString());
	}

	if (Input.InputType == FunctionInput_Substrate)
	{
		// Compile the SubstrateData output.
		int32 SubstrateDataCodeChunk = Compile(Compiler, OutputIndex);
		// Convert the SubstrateData to a preview color.
		int32 PreviewCodeChunk = Compiler->SubstrateCompilePreview(SubstrateDataCodeChunk);
		return PreviewCodeChunk;
	}

	// Compile the preview value, outputting a float type
	return Compiler->ValidCast(CompilePreviewValue(Compiler), MCT_Float3);
}

void FMaterialExpressionFunctionInputTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionFunctionInput& Input = GetOwner();
	if (Input.IsResultSubstrateMaterial(OutputIndex, {}))
	{
		FExpressionInput* LocalPreviewDuringCompile = Input.PopEffectivePreviewDuringCompile();
		if (LocalPreviewDuringCompile && LocalPreviewDuringCompile->GetTracedInput().Expression)
		{
			LocalPreviewDuringCompile->GetTracedInput().Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, LocalPreviewDuringCompile->OutputIndex);
		}
		else if(Input.Preview.Expression && Input.bUsePreviewValueAsDefault)
		{
			Input.Preview.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, Input.Preview.OutputIndex);
		}

		if (LocalPreviewDuringCompile)
		{
			Input.PushEffectivePreviewDuringCompile(LocalPreviewDuringCompile);
		}

		if (SubstrateMaterialInfo.IsValid())
		{
			return;
		}
	}
	SubstrateMaterialInfo.AddShadingModel(SSM_DefaultLit);
	SubstrateMaterialInfo.AddGuid(Input.MaterialExpressionGuid);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionFunctionOutput
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionFunctionOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFunctionOutput& Output = GetOwner();
	if (!Output.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing function output '%s'"), *Output.OutputName.ToString());
	}
	if (Output.OutputAggregate)
	{
		return Compiler->Errorf(TEXT("Function output '%s' declares aggregate '%s', which requires the new material translator."), *Output.OutputName.ToString(), *Output.OutputAggregate->GetName());
	}
	return Output.A.Compile(Compiler);
}

int32 FMaterialExpressionFunctionOutputTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFunctionOutput& Output = GetOwner();
	if (Output.OutputAggregate)
	{
		return Compiler->Errorf(TEXT("Function output '%s' declares aggregate '%s', which requires the new material translator."), *Output.OutputName.ToString(), *Output.OutputAggregate->GetName());
	}

	FExpressionInput ATraced = Output.A.GetTracedInput();
	UMaterialExpression* AExpression = ATraced.Expression;

	// If this logic is changed, one need to test 
	//  - material function preview on nodes in materials, 
	//  - and in material functions with output node being SubstrateData (a slab) or a color,
	//  - and for material with Surface or UI domain preview.
	//  - This for r.substrate 1 and r.Substrate.ProjectGBufferFormat 0/1.
	if (Substrate::IsSubstrateEnabled() && AExpression && AExpression->IsResultSubstrateMaterial(ATraced.OutputIndex, {}))
	{
		// Compile the SubstrateData output.
		int32 SubstrateDataCodeChunk = Compile(Compiler, ATraced.OutputIndex);
		// Convert the SubstrateData to a preview color.
		return Compiler->SubstrateCompilePreview(SubstrateDataCodeChunk);
	}

	// If this is a material attribute node, let's have it decide of the preview 
	// (instead of using current attribute on the compiler stack which is not a good representative, default to EmissiveColor).
	if (AExpression && AExpression->IsResultMaterialAttributes(ATraced.OutputIndex, {}))
	{
		return AExpression->CompilePreview(Compiler, ATraced.OutputIndex);
	}

	// Default preview value compilation.
	return Compile(Compiler, OutputIndex);
}


//
//	UMaterialExpressionCollectionParameter
//
int32 FMaterialExpressionCollectionParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionCollectionParameter& CollectionParameter = GetOwner();
	UMaterialParameterCollection* Collection = CollectionParameter.Collection;
	int32 ParameterIndex = -1;
	int32 ComponentIndex = -1;

	if (Collection)
	{
		Collection->GetParameterIndex(CollectionParameter.ParameterId, ParameterIndex, ComponentIndex);
	}

	if (ParameterIndex != -1)
	{
		return Compiler->AccessCollectionParameter(Collection, ParameterIndex, ComponentIndex);
	}
	else
	{
		if (!Collection)
		{
			return Compiler->Errorf(TEXT("CollectionParameter has invalid Collection!"));
		}
		else
		{
			return Compiler->Errorf(TEXT("CollectionParameter has invalid parameter %s"), *CollectionParameter.ParameterName.ToString());
		}
	}
}


//
//	UMaterialExpressionCollectionTransform
//
int32 FMaterialExpressionCollectionTransformTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionCollectionTransform& CollectionTransform = GetOwner();
	UMaterialParameterCollection* Collection = CollectionTransform.Collection;
	const FName ParameterName = CollectionTransform.ParameterName;
	const EParameterCollectionTransformType TransformType = CollectionTransform.TransformType;

	if(!CollectionTransform.Input.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("CollectionTransform missing input"));
	}

	int32 InputIndex = CollectionTransform.Input.Compile(Compiler);
	EMaterialValueType InputType = Compiler->GetType(InputIndex);
	if (InputType != MCT_Float3 && InputType != MCT_Float4 && InputType != MCT_LWCVector3 && InputType != MCT_LWCVector4)
	{
		return Compiler->Errorf(TEXT("CollectionTransform requires vector input"));
	}

	if (!Collection)
	{
		return Compiler->Errorf(TEXT("CollectionTransform has invalid Collection!"));
	}

	int32 ParameterIndex = -1;
	int32 ComponentIndex = -1;
	Collection->GetParameterIndex(CollectionTransform.ParameterId, ParameterIndex, ComponentIndex);

	if (ParameterIndex == -1)
	{
		return Compiler->Errorf(TEXT("CollectionTransform has invalid parameter %s"), *ParameterName.ToString());
	}

	if (ComponentIndex != -1)
	{
		return Compiler->Errorf(TEXT("CollectionTransform parameter %s is scalar, vectors are required"), *ParameterName.ToString());
	}

	TStaticArray<int32, 5> CollectionParameters;

	if (TransformType == EParameterCollectionTransformType::Position || TransformType == EParameterCollectionTransformType::Projection)
	{
		if (ParameterIndex + 4 > Collection->GetTotalVectorStorage())
		{
			return Compiler->Errorf(TEXT("CollectionTransform parameter %s requires 4 vectors for Position or Projection matrix"), *ParameterName.ToString());
		}
		else
		{
			for (int32 ParameterOffset = 0; ParameterOffset < 4; ParameterOffset++)
			{
				CollectionParameters[ParameterOffset] = Compiler->AccessCollectionParameter(Collection, ParameterIndex + ParameterOffset, -1);
			}
			CollectionParameters[4] = -1;
		}
	}
	else if (TransformType == EParameterCollectionTransformType::Vector)
	{
		if (ParameterIndex + 3 > Collection->GetTotalVectorStorage())
		{
			return Compiler->Errorf(TEXT("CollectionTransform parameter %s requires 3 vectors for Vector matrix"), *ParameterName.ToString());
		}
		else
		{
			for (int32 ParameterOffset = 0; ParameterOffset < 3; ParameterOffset++)
			{
				CollectionParameters[ParameterOffset] = Compiler->AccessCollectionParameter(Collection, ParameterIndex + ParameterOffset, -1);
			}
			CollectionParameters[3] = -1;
			CollectionParameters[4] = -1;
		}
	}
	else
	{
		if (ParameterIndex + 5 > Collection->GetTotalVectorStorage())
		{
			return Compiler->Errorf(TEXT("CollectionTransform parameter %s requires 5 vectors for LWC Matrix"), *ParameterName.ToString());
		}
		else
		{
			for (int32 ParameterOffset = 0; ParameterOffset < 5; ParameterOffset++)
			{
				CollectionParameters[ParameterOffset] = Compiler->AccessCollectionParameter(Collection, ParameterIndex + ParameterOffset, -1);
			}
			check(TransformType == EParameterCollectionTransformType::LocalToWorld || TransformType == EParameterCollectionTransformType::WorldToLocal);
		}
	}

	return Compiler->CollectionTransform(InputIndex, CollectionParameters, TransformType);
}


//
//	UMaterialExpressionLightmapUVs
//
int32 FMaterialExpressionLightmapUVsTranslation::Compile( FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->LightmapUVs();
}

//
//	UMaterialExpressionAOMaterialMask
//
int32 FMaterialExpressionPrecomputedAOMaskTranslation::Compile( FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->PrecomputedAOMask();
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionLightmassReplace
//
#if WITH_EDITOR
int32 FMaterialExpressionLightmassReplaceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionLightmassReplace& LightmassReplace = GetOwner();
	if (!LightmassReplace.Realtime.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing LightmassReplace input Realtime"));
	}
	else if (!LightmassReplace.Lightmass.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing LightmassReplace input Lightmass"));
	}
	else
	{
		const int32 Arg2 = LightmassReplace.Lightmass.Compile(Compiler);
		if (Compiler->IsLightmassCompiler())
		{
			return Arg2;
		}
		const int32 Arg1 = LightmassReplace.Realtime.Compile(Compiler);
		//only when both of these are real expressions do the actual code.  otherwise various output pins will
		//end up considered 'set' when really we just want a default.  This can cause us to force depth output when we don't want it for example.
		if (Arg1 != INDEX_NONE && Arg2 != INDEX_NONE)
		{
			return Compiler->LightmassReplace(Arg1, Arg2);
		}
		else if (Arg1 != INDEX_NONE)
		{
			return Arg1;
		}
		else if (Arg2 != INDEX_NONE)
		{
			return Arg2;
		}
		return INDEX_NONE;
	}
}

#endif // WITH_EDITOR

//
//	UMaterialExpressionShadowReplace
//
#if WITH_EDITOR
int32 FMaterialExpressionShadowReplaceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionShadowReplace& ShadowReplace = GetOwner();
	if (!ShadowReplace.Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Default"));
	}
	else if (!ShadowReplace.Shadow.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Shadow"));
	}
	else
	{
		const int32 Arg1 = ShadowReplace.Default.Compile(Compiler);
		const int32 Arg2 = ShadowReplace.Shadow.Compile(Compiler);
		return Compiler->ShadowReplace(Arg1, Arg2);
	}
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionShaderStageSwitch
//
#if WITH_EDITOR
int32 FMaterialExpressionShaderStageSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionShaderStageSwitch& ShaderStageSwitch = GetOwner();
	if (!ShaderStageSwitch.PixelShader.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input PixelShader"));
	}
	else if (!ShaderStageSwitch.VertexShader.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input VertexShader"));
	}
	else
	{
		const EShaderFrequency ShaderFrequency = Compiler->GetCurrentShaderFrequency();
		return UMaterialExpressionShaderStageSwitch::ShouldUsePixelShaderInput(ShaderFrequency) ? ShaderStageSwitch.PixelShader.Compile(Compiler) : ShaderStageSwitch.VertexShader.Compile(Compiler);
	}
}
#endif // WITH_EDITOR


//
//	UMaterialExpressionMaterialProxy
//
#if WITH_EDITOR
int32 FMaterialExpressionMaterialProxyReplaceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMaterialProxyReplace& ProxyReplace = GetOwner();
	if (!ProxyReplace.Realtime.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing MaterialProxyReplace input Realtime"));
	}
	else if (!ProxyReplace.MaterialProxy.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing MaterialProxyReplace input MaterialProxy"));
	}
	else
	{
		return Compiler->IsMaterialProxyCompiler() ? ProxyReplace.MaterialProxy.Compile(Compiler) : ProxyReplace.Realtime.Compile(Compiler);
	}
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionGIReplace
//
#if WITH_EDITOR
int32 FMaterialExpressionGIReplaceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionGIReplace& GIReplace = GetOwner();
	FExpressionInput& LocalStaticIndirect = GIReplace.StaticIndirect.GetTracedInput().Expression ? GIReplace.StaticIndirect : GIReplace.Default;
	FExpressionInput& LocalDynamicIndirect = GIReplace.DynamicIndirect.GetTracedInput().Expression ? GIReplace.DynamicIndirect : GIReplace.Default;

	if(!GIReplace.Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing GIReplace input 'Default'"));
	}
	else
	{
		int32 Arg1 = GIReplace.Default.Compile(Compiler);
		int32 Arg2 = LocalStaticIndirect.Compile(Compiler);
		int32 Arg3 = LocalDynamicIndirect.Compile(Compiler);
		return Compiler->GIReplace(Arg1, Arg2, Arg3);
	}
}
#endif // WITH_EDITOR
//
// UMaterialExpressionRayTracingQualitySwitch
//
#if WITH_EDITOR
int32 FMaterialExpressionRayTracingQualitySwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRayTracingQualitySwitch& RayTracingQualitySwitch = GetOwner();
	if (!RayTracingQualitySwitch.Normal.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RayTracingQualitySwitch input 'Normal'"));
	}
	else if (!RayTracingQualitySwitch.RayTraced.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RayTracingQualitySwitch input 'RayTraced'"));
	}
	else
	{
		int32 Arg1 = RayTracingQualitySwitch.Normal.Compile(Compiler);
		int32 Arg2 = FDataDrivenShaderPlatformInfo::GetSupportsRayTracing(Compiler->GetShaderPlatform()) ? RayTracingQualitySwitch.RayTraced.Compile(Compiler) : INDEX_NONE;

		//only when both of these are real expressions do the actual code.  otherwise various output pins will
		//end up considered 'set' when really we just want a default.  This can cause us to force depth output when we don't want it for example.
		if (Arg1 != INDEX_NONE && Arg2 != INDEX_NONE)
		{
			return Compiler->RayTracingQualitySwitchReplace(Arg1, Arg2);
		}
		else if (Arg1 != INDEX_NONE)
		{
			return Arg1;
		}
		else if (Arg2 != INDEX_NONE)
		{
			return Arg2;
		}
		return INDEX_NONE;
	}
}

FSubstrateOperator* FMaterialExpressionRayTracingQualitySwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	ThrowSubstrateUnsupportedSwitchNodeError(SubstrateTranslatorData, *GetOwner().GetClass()->GetName());
	return nullptr;
}
#endif // WITH_EDITOR

//
// UMaterialExpressionPathTracingQualitySwitch
//
#if WITH_EDITOR
int32 FMaterialExpressionPathTracingQualitySwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPathTracingQualitySwitch& PathTracingQualitySwitch = GetOwner();
	if (!PathTracingQualitySwitch.Normal.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing PathTracingQualitySwitch input 'Normal'"));
	}
	else if (!PathTracingQualitySwitch.PathTraced.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing PathTracingQualitySwitch input 'PathTraced'"));
	}
	else
	{
		int32 Arg1 = PathTracingQualitySwitch.Normal.Compile(Compiler);
		int32 Arg2 = PathTracingQualitySwitch.PathTraced.Compile(Compiler);

		//only when both of these are real expressions do the actual code.  otherwise various output pins will
		//end up considered 'set' when really we just want a default.  This can cause us to force depth output when we don't want it for example.
		if (Arg1 != INDEX_NONE && Arg2 != INDEX_NONE)
		{
			return Compiler->PathTracingQualitySwitchReplace(Arg1, Arg2);
		}
		else if (Arg1 != INDEX_NONE)
		{
			return Arg1;
		}
		else if (Arg2 != INDEX_NONE)
		{
			return Arg2;
		}
		return INDEX_NONE;
	}
}

FSubstrateOperator* FMaterialExpressionPathTracingQualitySwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	ThrowSubstrateUnsupportedSwitchNodeError(SubstrateTranslatorData, *GetOwner().GetClass()->GetName());
	return nullptr;
}
#endif // WITH_EDITOR


//
// UMaterialExpressionPathTracingRayTypeSwitch
//
#if WITH_EDITOR
int32 FMaterialExpressionPathTracingRayTypeSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPathTracingRayTypeSwitch& RayTypeSwitch = GetOwner();
	if (!RayTypeSwitch.Main.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing PathTracingRayTypeSwitch input 'Main'"));
	}
	else
	{
		// compile all arguments (its ok if some of these are not connected, the will default to using Main)
		int32 ArgMain = RayTypeSwitch.Main.Compile(Compiler);
		int32 ArgShadow = RayTypeSwitch.Shadow.Compile(Compiler);
		int32 ArgDiffuse = RayTypeSwitch.IndirectDiffuse.Compile(Compiler);
		int32 ArgSpecular = RayTypeSwitch.IndirectSpecular.Compile(Compiler);
		int32 ArgVolume = RayTypeSwitch.IndirectVolume.Compile(Compiler);

		return Compiler->PathTracingRayTypeSwitch(ArgMain, ArgShadow, ArgDiffuse, ArgSpecular, ArgVolume);
	}
}

FSubstrateOperator* FMaterialExpressionPathTracingRayTypeSwitchTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	ThrowSubstrateUnsupportedSwitchNodeError(SubstrateTranslatorData, *GetOwner().GetClass()->GetName());
	return nullptr;
}

int32 FMaterialExpressionPathTracingBufferTextureTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPathTracingBufferTexture& Expression = GetOwner();
	int32 ViewportUV = INDEX_NONE;

	if (Expression.Coordinates.GetTracedInput().Expression)
	{
		ViewportUV = Expression.Coordinates.Compile(Compiler);
	}

	return Compiler->PathTracingBufferTextureLookup(ViewportUV, Expression.PathTracingBufferTextureId);
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionObjectOrientationTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ObjectOrientation();
}
#endif // WITH_EDITOR


#if WITH_EDITOR
int32 FMaterialExpressionRerouteTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionReroute& Reroute = GetOwner();
	// Because we don't want to generate *any* additional instructions, we just forward this request
	// to the node that this input is connected to. If it isn't connected, then the compile will return INDEX_NONE.
	int32 Result = Reroute.Input.Compile(Compiler);
	return Result;
}

int32 FMaterialExpressionRerouteTranslation::CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionReroute& Reroute = GetOwner();
	int32 ResultCodeChunk = Compile(Compiler, OutputIndex);

	if (Reroute.Input.Expression && Reroute.Input.Expression->IsResultSubstrateMaterial(Reroute.Input.OutputIndex, {}))
	{
		ResultCodeChunk = Compiler->SubstrateCompilePreview(ResultCodeChunk);
	}
	return ResultCodeChunk;
}

int32 FMaterialExpressionNamedRerouteDeclarationTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// Just forward to the input
	return GetOwner().Input.Compile(Compiler);
}

int32 FMaterialExpressionNamedRerouteDeclarationTranslation::CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionNamedRerouteDeclaration& Declaration = GetOwner();
	int32 ResultCodeChunk = Compile(Compiler, OutputIndex);

	if (Declaration.Input.Expression && Declaration.Input.Expression->IsResultSubstrateMaterial(Declaration.Input.OutputIndex, {}))
	{
		ResultCodeChunk = Compiler->SubstrateCompilePreview(ResultCodeChunk);
	}
	return ResultCodeChunk;
}

int32 FMaterialExpressionNamedRerouteUsageTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionNamedRerouteUsage& Usage = GetOwner();
	if (!Usage.IsDeclarationValid())
	{
		return Compiler->Errorf(TEXT("Invalid named reroute variable"));
	}
	return Usage.Declaration->Compile(Compiler, OutputIndex);
}

int32 FMaterialExpressionNamedRerouteUsageTranslation::CompilePreview(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionNamedRerouteUsage& Usage = GetOwner();
	int32 ResultCodeChunk = Compile(Compiler, OutputIndex);

	if (Usage.IsDeclarationValid())
	{
		FExpressionInput Input = Usage.Declaration->TraceInputsToRealInput();
		if (Input.Expression && Input.Expression->IsResultSubstrateMaterial(Input.OutputIndex, {}))
		{
			ResultCodeChunk = Compiler->SubstrateCompilePreview(ResultCodeChunk);
		}
	}

	return ResultCodeChunk;
}

int32 FMaterialExpressionRotateAboutAxisTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionRotateAboutAxis& RotateAboutAxis = GetOwner();
	if (!RotateAboutAxis.NormalizedRotationAxis.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RotateAboutAxis input NormalizedRotationAxis"));
	}
	else if (!RotateAboutAxis.RotationAngle.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RotateAboutAxis input RotationAngle"));
	}
	else if (!RotateAboutAxis.PivotPoint.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RotateAboutAxis input PivotPoint"));
	}
	else if (!RotateAboutAxis.Position.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing RotateAboutAxis input Position"));
	}
	else
	{
		const int32 AngleIndex = Compiler->Mul(RotateAboutAxis.RotationAngle.Compile(Compiler), Compiler->Constant(2.0f * (float)UE_PI / RotateAboutAxis.Period));
		const int32 RotationIndex = Compiler->AppendVector(
			Compiler->ForceCast(RotateAboutAxis.NormalizedRotationAxis.Compile(Compiler), MCT_Float3),
			Compiler->ForceCast(AngleIndex, MCT_Float1));

		return Compiler->RotateAboutAxis(
			RotationIndex,
			RotateAboutAxis.PivotPoint.Compile(Compiler),
			RotateAboutAxis.Position.Compile(Compiler));
	}
}

///////////////////////////////////////////////////////////////////////////////
// Static functions so it can be used other material expressions.
///////////////////////////////////////////////////////////////////////////////

/** Does not use length() to allow optimizations. */
static int32 CompileHelperLength( FMaterialCompiler* Compiler, int32 A, int32 B )
{
	int32 Delta = Compiler->Sub(A, B);
	if(Compiler->GetType(A) == MCT_Float && Compiler->GetType(B) == MCT_Float)
	{
		// optimized
		return Compiler->Abs(Delta);
	}
	return Compiler->Length(Delta);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSphereMask
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionSphereMaskTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSphereMask& SphereMask = GetOwner();
	if(!SphereMask.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input A"));
	}
	else if(!SphereMask.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input B"));
	}
	else
	{
		int32 Arg1 = SphereMask.A.Compile(Compiler);
		int32 Arg2 = SphereMask.B.Compile(Compiler);
		int32 Distance = CompileHelperLength(Compiler, Arg1, Arg2);

		int32 ArgInvRadius;
		if(SphereMask.Radius.GetTracedInput().Expression)
		{
			// if the radius input is hooked up, use it
			ArgInvRadius = Compiler->Div(Compiler->Constant(1.0f), Compiler->Max(Compiler->Constant(0.00001f), SphereMask.Radius.Compile(Compiler)));
		}
		else
		{
			// otherwise use the internal constant
			ArgInvRadius = Compiler->Constant(1.0f / FMath::Max(0.00001f, SphereMask.AttenuationRadius));
		}

		int32 NormalizeDistance = Compiler->Mul(Distance, ArgInvRadius);

		int32 ArgInvHardness;
		if(SphereMask.Hardness.GetTracedInput().Expression)
		{
			int32 Softness = Compiler->Sub(Compiler->Constant(1.0f), SphereMask.Hardness.Compile(Compiler));

			// if the radius input is hooked up, use it
			ArgInvHardness = Compiler->Div(Compiler->Constant(1.0f), Compiler->Max(Softness, Compiler->Constant(0.00001f)));
		}
		else
		{
			// Hardness is in percent 0%:soft .. 100%:hard
			// Max to avoid div by 0
			float InvHardness = 1.0f / FMath::Max(1.0f - SphereMask.HardnessPercent * 0.01f, 0.00001f);

			// otherwise use the internal constant
			ArgInvHardness = Compiler->Constant(InvHardness);
		}

		int32 NegNormalizedDistance = Compiler->Sub(Compiler->Constant(1.0f), NormalizeDistance);
		int32 MaskUnclamped = Compiler->Mul(NegNormalizedDistance, ArgInvHardness);
		return Compiler->Saturate(MaskUnclamped);
	}
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSobol
///////////////////////////////////////////////////////////////////////////////

int32 UMaterialExpressionSobol::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 CellInput = Cell.GetTracedInput().Expression ? Cell.Compile(Compiler) : Compiler->Constant2(0.f, 0.f);
	int32 IndexInput = Index.GetTracedInput().Expression ? Index.Compile(Compiler) : Compiler->Constant(ConstIndex);
	int32 SeedInput = Seed.GetTracedInput().Expression ? Seed.Compile(Compiler) : Compiler->Constant2(ConstSeed.X, ConstSeed.Y);
	return Compiler->Sobol(CellInput, IndexInput, SeedInput);
}

void UMaterialExpressionSobol::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Sobol"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTemporalSobol
///////////////////////////////////////////////////////////////////////////////

int32 UMaterialExpressionTemporalSobol::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 IndexInput = Index.GetTracedInput().Expression ? Index.Compile(Compiler) : Compiler->Constant(ConstIndex);
	int32 SeedInput = Seed.GetTracedInput().Expression ? Seed.Compile(Compiler) : Compiler->Constant2(ConstSeed.X, ConstSeed.Y);
	return Compiler->TemporalSobol(IndexInput, SeedInput);
}

void UMaterialExpressionTemporalSobol::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Temporal Sobol"));
}
#endif // WITH_EDITOR

//
//	UMaterialExpressionNaniteReplace
//
#if WITH_EDITOR
int32 FMaterialExpressionNaniteReplaceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionNaniteReplace& NaniteReplace = GetOwner();
	if (!NaniteReplace.Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Default"));
	}
	else if (!NaniteReplace.Nanite.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Nanite"));
	}
	else
	{
		const int32 Arg1 = NaniteReplace.Default.Compile(Compiler);
		const int32 Arg2 = FDataDrivenShaderPlatformInfo::GetSupportsNanite(Compiler->GetShaderPlatform()) ? NaniteReplace.Nanite.Compile(Compiler) : Arg1;
		return Compiler->NaniteReplace(Arg1, Arg2);
	}
}

//
//	UMaterialExpressionMaterialCache
//

UMaterialExpressionMaterialCache::UMaterialExpressionMaterialCache(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	MipValueMode = TMVM_None;

	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
	ConstructFromTag();
}

bool UMaterialExpressionMaterialCache::IsAllowedIn(const UObject* MaterialOrFunction) const
{
	return IsMaterialCacheSupported(GMaxRHIShaderPlatform) && Super::IsAllowedIn(MaterialOrFunction);
}

int32 UMaterialExpressionMaterialCache::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!Outputs.IsValidIndex(OutputIndex))
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Invalid Output Index"));
	}

	// Empty tags are not valid
	if (TagLayout.Layers.IsEmpty())
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Invalid Tag Definition"));
	}

	// Both ends reconstruct a surface distance from the cached normal, so the write fails as loudly as the read
	const FString SurfaceDistanceError = GetMaterialCacheSurfaceDistanceError(TagLayout.Layers);
	if (!SurfaceDistanceError.IsEmpty())
	{
		return Compiler->Errorf(TEXT("%s"), *SurfaceDistanceError);
	}

	// If we're compiling the output's graph, emit the input attributes
	if (Compiler->GetTopCustomOutput() == this)
	{
		// We're sort of mixing concepts here, the "outputs" of this node isn't exactly the same as the number of custom outputs
		// But the translator doesn't differentiate, so, just ignore all custom outputs beyond 0.
		if (IsSample() || OutputIndex != 0)
		{
			return INDEX_NONE;
		}

		int32 AttributeSet = Compiler->DefaultMaterialCacheAttribute(TagLayout);

		for (int32 i = 0; i < Attributes.Num(); i++)
		{
			FMaterialExpressionMaterialCacheAttribute& Attribute = Attributes[i];

			// The cache render derives it from the sample
			if (IsMaterialCacheAttributeDerived(TagAttributes[i].Attribute))
			{
				continue;
			}

			// Unbound inputs is supported, albeit a waste
			if (!Attribute.Input.GetTracedInput().Expression)
			{
				UE_LOGF(LogMaterial, Warning, "Material Cache expression with unbound inputs in '%ls', consider a minimal tag.", Material ? *(Material->GetName()) : TEXT("Unknown"));
				continue;
			}
			
			int32 AttributeIndex = Attribute.Input.Compile(Compiler);

			// May fail for unrelated reasons
			if (AttributeIndex == INDEX_NONE)
			{
				return Compiler->Errorf(TEXT("Failed to compile attribute '%s"), *Attribute.Decoration);
			}

			AttributeIndex = Compiler->ForceCast(AttributeIndex, static_cast<EMaterialValueType>(Attribute.ValueType));

			Compiler->SetMaterialCacheAttribute(TagLayout, AttributeSet, GetPackedAttributeIndex(TagAttributes[i].Name), AttributeIndex);
		}

		// Emit entire set
		return Compiler->MaterialCacheOutput(this, TagLayout, AttributeSet);
	}

	// Where does the source come from?
	int32 FieldOrTagIndex = INDEX_NONE;

	// Position based?
	const bool  bPositionSample = SampleMode == EMaterialCacheSampleMode::Position;
	const int32 PositionIndex   = (bPositionSample && Position.IsConnected()) ? Position.Compile(Compiler) : INDEX_NONE;
	if (bPositionSample && Position.IsConnected() && PositionIndex == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	switch (SampleSource)
	{
		case EMaterialCacheSampleSource::Field:
		{
			// Translator handles it, inferred
			if (BindMode == EMaterialCacheFieldBindMode::Auto)
			{
				break;
			}

			// If global, get the field at a position
			if (BindMode == EMaterialCacheFieldBindMode::Global)
			{
				if (!bPositionSample)
				{
					return UE::Materials::CompilerError(*this, Compiler, TEXT("Bind mode is Global, which resolves a field from a position, but the sample mode is not Position"));
				}

				FieldOrTagIndex = Compiler->MaterialCacheFieldTagAt(PositionIndex);
				break;
			}

			// Otherwise, we must have a field
			if (!Field.IsConnected())
			{
				return UE::Materials::CompilerError(*this, Compiler, TEXT("Sample source is Field, but no field is connected"));
			}

			FieldOrTagIndex = Field.Compile(Compiler);
			break;
		}

		case EMaterialCacheSampleSource::Primitive:
		{
			// If not connected, then inferred
			if (PrimitiveId.IsConnected())
			{
				FieldOrTagIndex = Compiler->MaterialCachePrimitiveTagOffset(PrimitiveId.Compile(Compiler));
			}
			break;
		}

		case EMaterialCacheSampleSource::TagOffset:
		{
			// Must be connected
			if (!TagOffset.IsConnected())
			{
				return UE::Materials::CompilerError(*this, Compiler, TEXT("Sample source is Tag Offset, but no offset is connected"));
			}

			FieldOrTagIndex = TagOffset.Compile(Compiler);
			break;
		}
	}

	const bool bCanAutoResolve = 
		SampleSource == EMaterialCacheSampleSource::Primitive || 
		(SampleSource == EMaterialCacheSampleSource::Field && BindMode == EMaterialCacheFieldBindMode::Auto);
	
	if (FieldOrTagIndex == INDEX_NONE && !bCanAutoResolve)
	{
		return INDEX_NONE;
	}

	int32 UVIndex = INDEX_NONE;

	// Sample or compile UV
	if (bPositionSample)
	{
		UVIndex = Compiler->MaterialCacheFieldUV(FieldOrTagIndex, PositionIndex, bAnalyticField);
	}
	else if (UV.IsConnected())
	{
		UVIndex = UV.Compile(Compiler);
	}
	else
	{
		UVIndex = Compiler->TextureCoordinate(0, false, false);
	}

	if (MipValueMode == TMVM_Derivative && (!CoordinatesDX.IsConnected() || !CoordinatesDY.IsConnected()))
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Mip value mode is Derivative, which requires both DDX(UVs) and DDY(UVs) to be connected"));
	}

	const int32 MipValue0Index = CompileMipValue0(Compiler);
	const int32 MipValue1Index = CompileMipValue1(Compiler);

	if ((MipValueMode != TMVM_None && MipValue0Index == INDEX_NONE) || (MipValueMode == TMVM_Derivative && MipValue1Index == INDEX_NONE))
	{
		return INDEX_NONE;
	}

	// Sample the cached attributes
	int32 AttributeIndex = Compiler->SampleMaterialCache(TagLayout, FieldOrTagIndex, UVIndex, MipValue0Index, MipValue1Index, MipValueMode);
	if (AttributeIndex == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Failed to sample"));
	}

	// Geometric normal pin?
	if (OutputIndex == TagAttributes.Num() && HasGeometricNormalOutput())
	{
		return Compiler->GetMaterialCacheGeometricNormal(TagLayout, AttributeIndex);
	}

	// Pin left over from an older tag?
	if (!TagAttributes.IsValidIndex(OutputIndex))
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Output no longer exists in the tag"));
	}

	const FMaterialCacheAttributeDecl& Output      = TagAttributes[OutputIndex];
	const uint32                       PackedIndex = GetPackedAttributeIndex(Output.Name);

	// Surface distances are reconstructed, not read
	if (Output.Attribute == EMaterialCacheAttribute::SurfaceDistance)
	{
		// Must be position based
		if (!bPositionSample)
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("Surface Distance is measured from the sampled position, so it is only valid when the sample mode is Position"));
		}

		// Dither to hide small quantization errors
		const int32 UVDithered = Compiler->MaterialCacheDitherUV(UVIndex);

		// Point sample the normal so it is the texel the plane was derived from
		const int32 NormalBuffer = Compiler->SampleMaterialCacheAttribute(
			TagLayout,
			FieldOrTagIndex,
			UVDithered,
			FindMaterialCacheLayersPackedAttribute(TagLayout.Layers, EMaterialCacheAttribute::Normal),
			Compiler->Constant(0.0f),
			INDEX_NONE,
			TMVM_MipLevel,
			true
		);

		// Surface Distance requires world space normals, validated above
		const int32 NormalIndex = Compiler->GetMaterialCacheGeometricNormal(TagLayout, NormalBuffer);

		// Sample plane of field
		const int32 PlaneBuffer = Compiler->SampleMaterialCacheAttribute(
			TagLayout,
			FieldOrTagIndex,
			UVDithered,
			PackedIndex,
			Compiler->Constant(0.0f),
			INDEX_NONE,
			TMVM_MipLevel,
			true
		);

		const int32 PlaneIndex = Compiler->GetMaterialCacheAttribute(TagLayout, PlaneBuffer, PackedIndex);

		// Reconstruct
		return Compiler->MaterialCacheSurfaceDistance(FieldOrTagIndex, PositionIndex, UVIndex, NormalIndex, PlaneIndex, Compiler->Constant(SurfaceDistanceFallback));
	}

	// Get the specific attribute
	return Compiler->GetMaterialCacheAttribute(TagLayout, AttributeIndex, PackedIndex);
}

int32 UMaterialExpressionMaterialCache::CompileMipValue0(FMaterialCompiler* Compiler)
{
	switch (MipValueMode)
	{
	case TMVM_MipLevel:
	case TMVM_MipBias:
		return MipValue.IsConnected() ? MipValue.Compile(Compiler) : Compiler->Constant(ConstMipValue);
	case TMVM_Derivative:
		return CoordinatesDX.IsConnected() ? CoordinatesDX.Compile(Compiler) : INDEX_NONE;
	default:
		return INDEX_NONE;
	}
}

int32 UMaterialExpressionMaterialCache::CompileMipValue1(FMaterialCompiler* Compiler)
{
	if (MipValueMode == TMVM_Derivative && CoordinatesDY.IsConnected())
	{
		return CoordinatesDY.Compile(Compiler);
	}

	return INDEX_NONE;
}

void UMaterialExpressionMaterialCache::ConstructFromTag()
{
	Attributes.Reset();
	ConstructLayout();

	// Create output pins
	for (const FMaterialCacheAttributeDecl& Declaration : TagAttributes)
	{
		FMaterialExpressionMaterialCacheAttribute ExpressionAttribute;
		ExpressionAttribute.Decoration = Declaration.Name.ToString() + GetMaterialCacheAttributePinSpaceSuffix(TagLayout, Declaration.Name);
		ExpressionAttribute.ValueType = static_cast<uint8>(GetMaterialCacheAttributeValueType(Declaration.Attribute));
		ExpressionAttribute.Input.InputName = Declaration.Name;
		Attributes.Add(ExpressionAttribute);
	}
}

void UMaterialExpressionMaterialCache::RefreshFromTag()
{
	const TArray<FMaterialExpressionMaterialCacheAttribute> PreviousAttributes = MoveTemp(Attributes);
	ConstructFromTag();

	for (FMaterialExpressionMaterialCacheAttribute& Attribute : Attributes)
	{
		const FName AttributeName = Attribute.Input.InputName;
		const FMaterialExpressionMaterialCacheAttribute* Previous = PreviousAttributes.FindByPredicate([AttributeName](const FMaterialExpressionMaterialCacheAttribute& Candidate)
		{
			return Candidate.Input.InputName == AttributeName;
		});

		if (Previous)
		{
			Attribute.Input = Previous->Input;
		}
	}

	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GraphNode->ReconstructNode();
	}
}

void UMaterialExpressionMaterialCache::ConstructLayout()
{
	UMaterialCacheVirtualTextureTag::GetLayout(Tag, TagAttributes, TagLayout);
}

void UMaterialExpressionMaterialCache::ConstructOutputs()
{
	TArray<FExpressionOutput, TInlineAllocator<16>> NewOutputs;

	for (const FMaterialCacheAttributeDecl& Declaration : TagAttributes)
	{
		const uint8 ComponentCount = GetMaterialCacheAttributeComponentCount(Declaration.Attribute, false);

		const FName OutputName = *(Declaration.Name.ToString() + GetMaterialCacheAttributePinSpaceSuffix(TagLayout, Declaration.Name));

		NewOutputs.Add(FExpressionOutput(
			OutputName,
			1,
			ComponentCount > 0, //-V547
			ComponentCount > 1,
			ComponentCount > 2,
			ComponentCount > 3 //-V547
		));
	}

	// The plane axis packed next to a world space normal
	if (HasGeometricNormalOutput())
	{
		NewOutputs.Add(FExpressionOutput(TEXT("Geometric Normal (WS)"), 1, 1, 1, 1, 0));
	}

	SetExpressionOutputs(Outputs, NewOutputs);
}

bool UMaterialExpressionMaterialCache::HasGeometricNormalOutput() const
{
	return HasMaterialCacheGeometricNormal(TagLayout);
}

TArray<FExpressionOutput>& UMaterialExpressionMaterialCache::GetOutputs()
{
	ConstructOutputs();
	return Outputs;
}

bool UMaterialExpressionMaterialCache::AllowMultipleCustomOutputs()
{
	return true;
}

bool UMaterialExpressionMaterialCache::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);

	if (bIsEditable && InProperty && InProperty->GetFName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConstMipValue))
	{
		bIsEditable = IsSample() && (MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias) && !MipValue.IsConnected();
	}

	return bIsEditable;
}

void UMaterialExpressionMaterialCache::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Tag))
	{
		ConstructFromTag();
		
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	// All four change which pins exist, and auto bind changes what the remaining ones are indexed by
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SampleMode)
		|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SampleSource)
		|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, BindMode)
		|| PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, MipValueMode))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionMaterialCache::PostLoad()
{
	Super::PostLoad();

	ConstructLayout();

	// Tag gained or lost attributes since save? Rebuild the pins, connections follow by name
	if (Attributes.Num() != TagAttributes.Num())
	{
		RefreshFromTag();
	}

	// The tag can also change in ways that keep the attribute count, a rename for one. Loading brings the saved outputs
	// up to date with the tag, so the first translations to read them do not write them.
	ConstructOutputs();
}

uint32 UMaterialExpressionMaterialCache::GetPackedAttributeIndex(FName Name) const
{
	uint32 AttributeIndex = 0;

	for (const FMaterialCacheLayer& Layer : TagLayout.Layers)
	{
		for (const FMaterialCacheAttributeDecl& PackedAttribute : Layer.Attributes)
		{
			if (PackedAttribute.Name == Name)
			{
				return AttributeIndex;
			}

			AttributeIndex++;
		}
	}

	checkf(false, TEXT("Invalid attribute index"));
	return 0;
}

int32 UMaterialExpressionMaterialCache::GetWriteInputAttributeIndex(int32 InputIndex) const
{
	for (int32 i = 0; i < Attributes.Num(); i++)
	{
		// A derived attribute occupies no pin, so everything after it shifts down
		if (TagAttributes.IsValidIndex(i) && IsMaterialCacheAttributeDerived(TagAttributes[i].Attribute))
		{
			continue;
		}

		if (InputIndex-- == 0)
		{
			return i;
		}
	}

	return INDEX_NONE;
}

void UMaterialExpressionMaterialCache::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Material Cache Value"));
}

void UMaterialExpressionMaterialCache::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	FMaterialCachedExpressionData& Data = Analysis.GetData();
	Data.MaterialCacheTags.Add(Tag);

	// Any cache usage allows for sampling
	Data.bSamplesMaterialCache = true;

	// Sample expressions do not output cache data
	Data.bHasMaterialCacheOutput |= !IsSample();

	if (IsSample() && BindMode == EMaterialCacheFieldBindMode::Auto)
	{
		Data.bAutoBindsMaterialCacheField = true;
	}
}

void UMaterialExpressionMaterialCache::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Evaluate an expression in cache-space, subsequent (base pass, shadow, etc.) fetches are a virtual sample"), 40, OutToolTip);
}

EShaderFrequency UMaterialExpressionMaterialCache::GetShaderFrequency(uint32 OutputIndex)
{
	return SF_Pixel;
}

UMaterialExpressionMaterialCache::ESampleInput UMaterialExpressionMaterialCache::GetSampleInput(int32 InputIndex) const
{
	if (!IsSample())
	{
		return ESampleInput::None;
	}

	if (SampleSource != EMaterialCacheSampleSource::Field || BindMode == EMaterialCacheFieldBindMode::Parameter)
	{
		if (InputIndex == 0)
		{
			return ESampleInput::Source;
		}

		InputIndex--;
	}

	if (InputIndex == 0)
	{
		return ESampleInput::Coordinate;
	}

	InputIndex--;

	switch (MipValueMode)
	{
		case TMVM_MipLevel:
		case TMVM_MipBias:
			return InputIndex == 0 ? ESampleInput::MipValue : ESampleInput::None;
		case TMVM_Derivative:
			switch (InputIndex)
			{
				case 0:  return ESampleInput::CoordinateDX;
				case 1:  return ESampleInput::CoordinateDY;
				default: return ESampleInput::None;
			}
		default:
			return ESampleInput::None;
	}
}

EMaterialValueType UMaterialExpressionMaterialCache::GetInputValueType(int32 InputIndex)
{
	if (IsSample())
	{
		switch (GetSampleInput(InputIndex))
		{
		default:
			return MCT_Unknown;
		case ESampleInput::Source:
			return SampleSource == EMaterialCacheSampleSource::Field ? MCT_MaterialCacheField : MCT_UInt;
		case ESampleInput::Coordinate:
			return SampleMode == EMaterialCacheSampleMode::Position ? MCT_Float3 : MCT_Float2;
		case ESampleInput::MipValue:
			return MCT_Float;
		case ESampleInput::CoordinateDX:
		case ESampleInput::CoordinateDY:
			return MCT_Float2;
		}
	}

	const int32 AttributeIndex = GetWriteInputAttributeIndex(InputIndex);
	if (AttributeIndex != INDEX_NONE)
	{
		return static_cast<EMaterialValueType>(Attributes[AttributeIndex].ValueType);
	}

	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionMaterialCache::GetOutputValueType(int32 OutputIndex)
{
	// Geometric normal pin?
	if (OutputIndex == Attributes.Num() && HasGeometricNormalOutput())
	{
		return MCT_Float3;
	}

	if (!Attributes.IsValidIndex(OutputIndex))
	{
		return MCT_Unknown;
	}
	
	return static_cast<EMaterialValueType>(Attributes[OutputIndex].ValueType);
}

FExpressionInput* UMaterialExpressionMaterialCache::GetInput(int32 InputIndex)
{
	if (IsSample())
	{
		switch (GetSampleInput(InputIndex))
		{
		default:
			return nullptr;
		case ESampleInput::Source:
			switch (SampleSource)
			{
				case EMaterialCacheSampleSource::Field:     return &Field;
				case EMaterialCacheSampleSource::Primitive: return &PrimitiveId;
				default:                                    return &TagOffset;
			}
		case ESampleInput::Coordinate:
			// One coordinate pin whose meaning follows the sample mode
			return SampleMode == EMaterialCacheSampleMode::Position ? &Position : &UV;
		case ESampleInput::MipValue:
			return &MipValue;
		case ESampleInput::CoordinateDX:
			return &CoordinatesDX;
		case ESampleInput::CoordinateDY:
			return &CoordinatesDY;
		}
	}

	const int32 AttributeIndex = GetWriteInputAttributeIndex(InputIndex);
	if (AttributeIndex != INDEX_NONE)
	{
		return &Attributes[AttributeIndex].Input;
	}

	return nullptr;
}

bool UMaterialExpressionMaterialCache::IsInputConnectionRequired(int32 InputIndex) const
{
	switch (GetSampleInput(InputIndex))
	{
	case ESampleInput::Source:
		return SampleSource == EMaterialCacheSampleSource::Field
			|| SampleSource == EMaterialCacheSampleSource::TagOffset;
	case ESampleInput::CoordinateDX:
	case ESampleInput::CoordinateDY:
		return true;
	default:
		return false;
	}
}

bool UMaterialExpressionMaterialCache::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return false;
}

FName UMaterialExpressionMaterialCache::GetInputName(int32 InputIndex) const
{
	if (IsSample())
	{
		switch (GetSampleInput(InputIndex))
		{
		default:
			return NAME_None;
		case ESampleInput::Source:
			switch (SampleSource)
			{
			case EMaterialCacheSampleSource::Field:     return TEXT("Field");
			case EMaterialCacheSampleSource::Primitive: return TEXT("Primitive Id");
			default:                                    return TEXT("Tag Offset");
			}
		case ESampleInput::Coordinate:
			return SampleMode == EMaterialCacheSampleMode::Position ? TEXT("Position") : TEXT("UV");
		case ESampleInput::MipValue:
			return MipValueMode == TMVM_MipLevel ? TEXT("MipLevel") : TEXT("MipBias");
		case ESampleInput::CoordinateDX:
			return TEXT("DDX(UVs)");
		case ESampleInput::CoordinateDY:
			return TEXT("DDY(UVs)");
		}
	}
	
	const int32 AttributeIndex = GetWriteInputAttributeIndex(InputIndex);
	if (AttributeIndex != INDEX_NONE)
	{
		return *Attributes[AttributeIndex].Decoration;
	}

	return NAME_None;
}

int32 UMaterialExpressionMaterialCache::GetMaxOutputs() const
{
	return Outputs.Num();
}

int32 UMaterialExpressionMaterialCache::GetNumOutputs() const
{
	return Outputs.Num();
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMaterialCacheFieldParameter
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionMaterialCacheFieldParameter::UMaterialExpressionMaterialCacheFieldParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
	bShowOutputNameOnPin = false;
}

int32 UMaterialExpressionMaterialCacheFieldParameter::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->MaterialCacheFieldParameter(ParameterName, Field);
}

void UMaterialExpressionMaterialCacheFieldParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Material Cache Field Parameter"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

void UMaterialExpressionMaterialCacheFieldParameter::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(
		TEXT("Names a material cache volumetric field, for the MaterialCache node's Field input"),
		40, OutToolTip
	);
}

FString UMaterialExpressionMaterialCacheFieldParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionMaterialCacheFieldParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

void UMaterialExpressionMaterialCacheFieldParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	const bool bAllowDuplicateNameOverride = false;
	ValidateParameterNameInternal(this, Material, bAllowDuplicateNameOverride);
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionBlackBody
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionScalarBlueNoiseTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ScalarBlueNoise();
}

int32 FMaterialExpressionBlackBodyTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBlackBody& BlackBody = GetOwner();
	int32 TempInput = INDEX_NONE;

	if( BlackBody.Temp.GetTracedInput().Expression )
	{
		TempInput = BlackBody.Temp.Compile(Compiler);
	}

	if( TempInput == INDEX_NONE )
	{
		return INDEX_NONE;
	}

	return Compiler->BlackBody( TempInput );
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDistanceToNearestSurface
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
FName UMaterialExpressionDistanceToNearestSurface::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionDistanceToNearestSurface::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionDistanceToNearestSurface::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (Position.GetTracedInput().Expression)
	{
		PositionArg = Position.Compile(Compiler);
	}
	else 
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->DistanceToNearestSurface(PositionArg, WorldPositionOriginType);
}

void UMaterialExpressionDistanceToNearestSurface::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceToNearestSurface"));
}

// Why the global distance field may not be built for a material that samples it, or empty if it should be.  A simplified mirror of the
// renderer's ShouldPrepareGlobalDistanceField taking into account CVars only, ignoring specifics of the platform and what's in the Scene
// (no Scene is available here).
static FText GetGlobalDistanceFieldConfigurationWarning()
{
	static const IConsoleVariable* CVarGlobalDistanceField = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOGlobalDistanceField"));
	static const IConsoleVariable* CVarNecessityCheck = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOGlobalDistanceField.NecessityCheck"));
	static const IConsoleVariable* CVarGIMethod = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DynamicGlobalIlluminationMethod"));
	static const IConsoleVariable* CVarReflectionMethod = IConsoleManager::Get().FindConsoleVariable(TEXT("r.ReflectionMethod"));
	static const IConsoleVariable* CVarLumenHardwareRayTracing = IConsoleManager::Get().FindConsoleVariable(TEXT("r.Lumen.HardwareRayTracing"));
	static const IConsoleVariable* CVarDistanceFieldAO = IConsoleManager::Get().FindConsoleVariable(TEXT("r.DistanceFieldAO"));
	static const IConsoleVariable* CVarAOQuality = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOQuality"));
	static const IConsoleVariable* CVarAOApplyToStaticIndirect = IConsoleManager::Get().FindConsoleVariable(TEXT("r.AOApplyToStaticIndirect"));

	auto GetInt = [](const IConsoleVariable* CVar) { return CVar ? CVar->GetInt() : 0; };

	if (!DoesProjectSupportDistanceFields())
	{
		return LOCTEXT("GlobalDistanceFieldNoProjectSupport", "Mesh distance fields are disabled for this project (r.GenerateMeshDistanceFields 0)");
	}

	if (GetInt(CVarGlobalDistanceField) == 0)
	{
		return LOCTEXT("GlobalDistanceFieldDisabled", "Global distance field is disabled (r.AOGlobalDistanceField 0)");
	}

	// Any nonzero necessity check builds it for materials that use it.
	if (GetInt(CVarNecessityCheck) != 0)
	{
		return FText::GetEmpty();
	}

	// Lumen builds it for software ray tracing.  Must match the conditions of Lumen::UseHardwareRayTracing(), as in FPrimitiveSceneProxy::UpdateVisibleInLumenScene.
	const bool bLumenGI = GetInt(CVarGIMethod) == 1;
	const bool bLumen = bLumenGI || GetInt(CVarReflectionMethod) == 1;
	bool bLumenUsesHardwareRayTracing = false;
#if RHI_RAYTRACING
	bLumenUsesHardwareRayTracing = IsRayTracingEnabled(GMaxRHIShaderPlatform)
		&& CanUseInlineRayTracing(GMaxRHIShaderPlatform)
		&& GetInt(CVarLumenHardwareRayTracing) != 0;
#endif
	if (bLumen && !bLumenUsesHardwareRayTracing)
	{
		return FText::GetEmpty();
	}

	// Distance field AO builds it, but doesn't run alongside Lumen GI.
	if (!bLumenGI && GetInt(CVarDistanceFieldAO) != 0 && GetInt(CVarAOQuality) >= 1)
	{
		if (GetInt(CVarAOApplyToStaticIndirect) != 0)
		{
			return FText::GetEmpty();
		}
		return LOCTEXT("GlobalDistanceFieldNeedsDFAO", "Only renders in Scenes with Distance Field AO and a Skylight\nConsider 'r.AOGlobalDistanceField.NecessityCheck 1' (or 2)");
	}

	return LOCTEXT("GlobalDistanceFieldNeedsSoftwareLumenOrDFAO", "Only renders in Scenes with software Lumen, or Distance Field AO and a Skylight\nConsider 'r.AOGlobalDistanceField.NecessityCheck 1' (or 2)");
}

FText UMaterialExpressionDistanceToNearestSurface::GetConfigurationWarning() const
{
	return GetGlobalDistanceFieldConfigurationWarning();
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDistanceFieldGradient
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
FName UMaterialExpressionDistanceFieldGradient::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionDistanceFieldGradient::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionDistanceFieldGradient::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (Position.GetTracedInput().Expression)
	{
		PositionArg = Position.Compile(Compiler);
	}
	else 
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->DistanceFieldGradient(PositionArg, WorldPositionOriginType);
}

void UMaterialExpressionDistanceFieldGradient::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceFieldGradient"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDistanceFieldApproxAO
///////////////////////////////////////////////////////////////////////////////

FName UMaterialExpressionDistanceFieldApproxAO::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &Position)
	{
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionDistanceFieldApproxAO::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionDistanceFieldApproxAO::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (Position.GetTracedInput().Expression)
	{
		PositionArg = Position.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	int32 NormalArg = INDEX_NONE;

	if (Normal.GetTracedInput().Expression)
	{
		NormalArg = Normal.Compile(Compiler);
	}
	else
	{
		NormalArg = Compiler->VertexNormal();
	}

	int32 BaseDistanceArg = BaseDistance.GetTracedInput().Expression ? BaseDistance.Compile(Compiler) : Compiler->Constant(BaseDistanceDefault);
	int32 RadiusArg = Radius.GetTracedInput().Expression ? Radius.Compile(Compiler) : Compiler->Constant(RadiusDefault);

	return Compiler->DistanceFieldApproxAO(PositionArg, WorldPositionOriginType, NormalArg, BaseDistanceArg, RadiusArg, NumSteps, StepScaleDefault);
}

void UMaterialExpressionDistanceFieldApproxAO::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("DistanceFieldApproxAO"));
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSamplePhysicsVectorField
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
FName UMaterialExpressionSamplePhysicsVectorField::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &WorldPosition)
	{
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionSamplePhysicsVectorField::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionSamplePhysicsVectorField::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (WorldPosition.GetTracedInput().Expression)
	{
		PositionArg = WorldPosition.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->ProcessPhysicsField(PositionArg, WorldPositionOriginType, EFieldOutputType::Field_Output_Vector, static_cast<uint8>(FieldTarget), true);
}

void UMaterialExpressionSamplePhysicsVectorField::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SamplePhysicsVectorField"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionEvalPhysicsVectorField
///////////////////////////////////////////////////////////////////////////////

int32 UMaterialExpressionEvalPhysicsVectorField::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (WorldPosition.GetTracedInput().Expression)
	{
		PositionArg = WorldPosition.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->ProcessPhysicsField(PositionArg, WorldPositionOriginType, EFieldOutputType::Field_Output_Vector, static_cast<uint8>(FieldTarget), false);
}

void UMaterialExpressionEvalPhysicsVectorField::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("EvalPhysicsVectorField"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSamplePhysicsScalarField
///////////////////////////////////////////////////////////////////////////////

FName UMaterialExpressionSamplePhysicsScalarField::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &WorldPosition)
	{
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionSamplePhysicsScalarField::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionSamplePhysicsScalarField::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (WorldPosition.GetTracedInput().Expression)
	{
		PositionArg = WorldPosition.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->ProcessPhysicsField(PositionArg, WorldPositionOriginType, EFieldOutputType::Field_Output_Scalar, static_cast<uint8>(FieldTarget), true);
}

void UMaterialExpressionSamplePhysicsScalarField::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SamplePhysicsScalarField"));
}

//////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionEvalPhysicsScalarField
///////////////////////////////////////////////////////////////////////////////

int32 UMaterialExpressionEvalPhysicsScalarField::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (WorldPosition.GetTracedInput().Expression)
	{
		PositionArg = WorldPosition.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->ProcessPhysicsField(PositionArg, WorldPositionOriginType, EFieldOutputType::Field_Output_Scalar, static_cast<uint8>(FieldTarget), false);
}

void UMaterialExpressionEvalPhysicsScalarField::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("EvalPhysicsScalarField"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSamplePhysicsIntegerField
///////////////////////////////////////////////////////////////////////////////

FName UMaterialExpressionSamplePhysicsIntegerField::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &WorldPosition)
	{
		return UE::MaterialTranslatorUtils::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionSamplePhysicsIntegerField::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionSamplePhysicsIntegerField::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (WorldPosition.GetTracedInput().Expression)
	{
		PositionArg = WorldPosition.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->ProcessPhysicsField(PositionArg, WorldPositionOriginType, EFieldOutputType::Field_Output_Integer, static_cast<uint8>(FieldTarget), true);
}

void UMaterialExpressionSamplePhysicsIntegerField::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SamplePhysicsIntegerField"));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionEvalPhysicsIntegerField
///////////////////////////////////////////////////////////////////////////////

int32 UMaterialExpressionEvalPhysicsIntegerField::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 PositionArg = INDEX_NONE;

	if (WorldPosition.GetTracedInput().Expression)
	{
		PositionArg = WorldPosition.Compile(Compiler);
	}
	else
	{
		PositionArg = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(WorldPositionOriginType));
	}

	return Compiler->ProcessPhysicsField(PositionArg, WorldPositionOriginType, EFieldOutputType::Field_Output_Integer, static_cast<uint8>(FieldTarget), false);
}

void UMaterialExpressionEvalPhysicsIntegerField::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("EvalPhysicsIntegerField"));
}
#endif // WITH_EDITOR



///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDistance
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionDistanceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDistance& Distance = GetOwner();
	if(!Distance.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input A"));
	}
	else if(!Distance.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input B"));
	}
	else
	{
		int32 Arg1 = Distance.A.Compile(Compiler);
		int32 Arg2 = Distance.B.Compile(Compiler);
		return CompileHelperLength(Compiler, Arg1, Arg2);
	}
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 UMaterialExpressionVertexNormalWS::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->VertexNormal();
}

void UMaterialExpressionVertexNormalWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("VertexNormalWS"));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 UMaterialExpressionVertexTangentWS::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->VertexTangent();
}

void UMaterialExpressionVertexTangentWS::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("VertexTangentWS"));
}
#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionPixelNormalWSTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->PixelNormalWS();
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceRandom
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionPerInstanceRandomTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->PerInstanceRandom();
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceFadeAmount
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionPerInstanceFadeAmountTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->PerInstanceFadeAmount();
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceCustomData
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionPerInstanceCustomDataTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPerInstanceCustomData& CustomData = GetOwner();
	int32 DefaultArgument = CustomData.DefaultValue.GetTracedInput().Expression ? CustomData.DefaultValue.Compile(Compiler) : Compiler->Constant(CustomData.ConstDefaultValue);
	return Compiler->PerInstanceCustomData(CustomData.DataIndex, DefaultArgument);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPerInstanceCustomData3Vector
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR

int32 FMaterialExpressionPerInstanceCustomData3VectorTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPerInstanceCustomData3Vector& CustomData = GetOwner();
	int32 DefaultArgument = CustomData.DefaultValue.GetTracedInput().Expression ? CustomData.DefaultValue.Compile(Compiler) : Compiler->Constant3(CustomData.ConstDefaultValue.R, CustomData.ConstDefaultValue.G, CustomData.ConstDefaultValue.B);
	return Compiler->PerInstanceCustomData3Vector(CustomData.DataIndex, DefaultArgument);
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionAntialiasedTextureMask
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
int32 FMaterialExpressionAntialiasedTextureMaskTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionAntialiasedTextureMask& Mask = GetOwner();

	if(!Mask.Texture)
	{
		return Compiler->Errorf(TEXT("UMaterialExpressionAntialiasedTextureMask> Missing input texture"));
	}

	if (Mask.Texture->GetMaterialType() == MCT_TextureVirtual)
	{
		return Compiler->Errorf(TEXT("UMaterialExpressionAntialiasedTextureMask> Virtual textures are not supported"));
	}

	int32 ArgCoord = Mask.Coordinates.Expression ? Mask.Coordinates.Compile(Compiler) : Compiler->TextureCoordinate(Mask.ConstCoordinate, false, false);

	FString ErrorMessage;
	if (!Mask.TextureIsValid(Mask.Texture, ErrorMessage))
	{
		return UE::Materials::CompilerError(Mask, Compiler, *ErrorMessage);
	}

	int32 TextureCodeIndex;

	if (!Mask.ParameterName.IsValid() || Mask.ParameterName.IsNone())
	{
		TextureCodeIndex = Compiler->Texture(Mask.Texture, Mask.SamplerType);
	}
	else
	{
		TextureCodeIndex = Compiler->TextureParameter(Mask.ParameterName, Mask.Texture, Mask.SamplerType);
	}

	FString SamplerTypeError;
	if (! MaterialExpressionUtils::VerifySamplerType(Compiler->GetShaderPlatform(), Compiler->GetTargetPlatform(), Mask.Texture, Mask.SamplerType, SamplerTypeError))
	{
		return Compiler->Errorf(TEXT("%s"), *SamplerTypeError);
	}

	return Compiler->AntialiasedTextureMask(TextureCodeIndex, ArgCoord, Mask.Threshold, Mask.Channel);
}

int32 FMaterialExpressionDecalDerivativeTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->TextureDecalDerivative(OutputIndex == 1);
}

int32 FMaterialExpressionDecalMipmapLevelTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDecalMipmapLevel& Expression = GetOwner();
	if (Expression.Material && Expression.Material->MaterialDomain != MD_DeferredDecal)
	{
		return UE::Materials::CompilerError(Expression, Compiler, TEXT("Node only works for the deferred decal material domain."));
	}
	const int32 TextureSizeInput = Expression.TextureSize.GetTracedInput().Expression
		? Expression.TextureSize.Compile(Compiler)
		: Compiler->Constant2(Expression.ConstWidth, Expression.ConstHeight);
	return TextureSizeInput == INDEX_NONE ? INDEX_NONE : Compiler->TextureDecalMipmapLevel(TextureSizeInput);
}

int32 FMaterialExpressionDepthFadeTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDepthFade& Expression = GetOwner();
	const int32 OpacityIndex = Expression.InOpacity.GetTracedInput().Expression
		? Expression.InOpacity.Compile(Compiler) : Compiler->Constant(Expression.OpacityDefault);
	const int32 FadeDistanceIndex = Compiler->Max(Expression.FadeDistance.GetTracedInput().Expression
		? Expression.FadeDistance.Compile(Compiler) : Compiler->Constant(Expression.FadeDistanceDefault), Compiler->Constant(UE_DELTA));
	int32 PixelDepthIndex = INDEX_NONE;
	if (Compiler->GetFeatureLevel() <= ERHIFeatureLevel::ES3_1)
	{
		// Mobile scene depth is capped at 65500. Keep the full fade interval below that limit.
		PixelDepthIndex = Compiler->Min(Compiler->PixelDepth(), Compiler->Sub(Compiler->Constant(65500.f), FadeDistanceIndex));
	}
	else
	{
		PixelDepthIndex = Compiler->PixelDepth();
	}
	const int32 FadeIndex = Compiler->Saturate(Compiler->Div(Compiler->Sub(Compiler->SceneDepth(INDEX_NONE, INDEX_NONE, false), PixelDepthIndex), FadeDistanceIndex));
	return Compiler->Mul(OpacityIndex, FadeIndex);
}

int32 FMaterialExpressionSphericalParticleOpacityTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSphericalParticleOpacity& Expression = GetOwner();
	const int32 DensityIndex = Expression.Density.GetTracedInput().Expression ? Expression.Density.Compile(Compiler) : Compiler->Constant(Expression.ConstantDensity);
	return Compiler->SphericalParticleOpacity(DensityIndex);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDepthOfFieldFunction
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionDepthOfFieldFunctionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDepthOfFieldFunction& DepthOfFieldFunction = GetOwner();
	int32 DepthInput;

	if(DepthOfFieldFunction.Depth.GetTracedInput().Expression)
	{
		// using the input allows more custom behavior
		DepthInput = DepthOfFieldFunction.Depth.Compile(Compiler);
	}
	else
	{
		// no input means we use the PixelDepth
		DepthInput = Compiler->PixelDepth();
	}

	if(DepthInput == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->DepthOfFieldFunction(DepthInput, DepthOfFieldFunction.FunctionValue);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPostVolumeUserFlagTest
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionPostVolumeUserFlagTestTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionPostVolumeUserFlagTest& PostVolumeUserFlagTest = GetOwner();
	int32 BitIndexCompiled;

	if (PostVolumeUserFlagTest.BitIndex.GetTracedInput().Expression)
	{
		BitIndexCompiled = PostVolumeUserFlagTest.BitIndex.Compile(Compiler);
	}
	else
	{
		BitIndexCompiled = Compiler->Constant((float)PostVolumeUserFlagTest.ConstBitIndex);
	}

	if (BitIndexCompiled == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->PostVolumeUserFlagTestFunction(BitIndexCompiled);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDDX
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionDDXTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDDX& DDX = GetOwner();
	int32 ValueInput = INDEX_NONE;

	if(DDX.Value.GetTracedInput().Expression)
	{
		ValueInput = DDX.Value.Compile(Compiler);
	}

	if(ValueInput == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->DDX(ValueInput);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDDY
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionDDYTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionDDY& DDY = GetOwner();
	int32 ValueInput = INDEX_NONE;

	if(DDY.Value.GetTracedInput().Expression)
	{
		ValueInput = DDY.Value.Compile(Compiler);
	}

	if(ValueInput == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->DDY(ValueInput);
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Particle relative time material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionParticleRelativeTimeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleRelativeTime();
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Particle motion blur fade material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionParticleMotionBlurFadeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleMotionBlurFade();
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Particle motion blur fade material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionParticleRandomTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleRandom();
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Particle direction material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionParticleDirectionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleDirection();
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Particle speed material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionParticleSpeedTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleSpeed();
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Particle size material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionParticleSizeTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleSize();
}

/*------------------------------------------------------------------------------
	Particle sprite rotation material expression.
------------------------------------------------------------------------------*/
int32 FMaterialExpressionParticleSpriteRotationTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->ParticleSpriteRotation();
}
#endif // WITH_EDITOR

/*------------------------------------------------------------------------------
	Atmospheric fog material expression.
------------------------------------------------------------------------------*/
#if WITH_EDITOR
int32 FMaterialExpressionAtmosphericFogColorTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionAtmosphericFogColor& FogColor = GetOwner();
	int32 WorldPositionInput = INDEX_NONE;

	if( FogColor.WorldPosition.GetTracedInput().Expression )
	{
		WorldPositionInput = FogColor.WorldPosition.Compile(Compiler);
	}

	return Compiler->AtmosphericFogColor( WorldPositionInput, FogColor.WorldPositionOriginType );
}

/*------------------------------------------------------------------------------
	SpeedTree material expression.
------------------------------------------------------------------------------*/

int32 UMaterialExpressionSpeedTree::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 GeometryArg = (GeometryInput.GetTracedInput().Expression ? GeometryInput.Compile(Compiler) : Compiler->Constant(GeometryType));
	int32 WindArg = (WindInput.GetTracedInput().Expression ? WindInput.Compile(Compiler) : Compiler->Constant(WindType));
	int32 LODArg = (LODInput.GetTracedInput().Expression ? LODInput.Compile(Compiler) : Compiler->Constant(LODType));
	
	bool bExtraBend = (ExtraBendWS.GetTracedInput().Expression != nullptr);
	int32 ExtraBendArg = (ExtraBendWS.GetTracedInput().Expression ? ExtraBendWS.Compile(Compiler) : Compiler->Constant3(0.0f, 0.0f, 0.0f));
	 
	return Compiler->SpeedTree(GeometryArg, WindArg, LODArg, BillboardThreshold, bAccurateWindVelocities, bExtraBend, ExtraBendArg);
}

void UMaterialExpressionSpeedTree::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SpeedTree"));
}

void UMaterialExpressionSpeedTree::Serialize(FStructuredArchive::FRecord Record)
{
	Super::Serialize(Record);

	if (Record.GetUnderlyingArchive().UEVer() < VER_UE4_SPEEDTREE_WIND_V7)
	{
		// update wind presets for speedtree v7
		switch (WindType)
		{
		case STW_Fastest:
			WindType = STW_Better;
			break;
		case STW_Fast:
			WindType = STW_Palm;
			break;
		case STW_Better:
			WindType = STW_Best;
			break;
		default:
			break;
		}
	}
}

bool UMaterialExpressionSpeedTree::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);

	if (GeometryType == STG_Billboard)
	{
		if (InProperty->GetFName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, LODType))
		{
			bIsEditable = false;
		}
	}
	else
	{
		if (InProperty->GetFName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, BillboardThreshold))
		{
			bIsEditable = false;
		}
	}

	return bIsEditable;
}

#endif

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionEyeAdaptation
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionEyeAdaptationTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->EyeAdaptation();
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionEyeAdaptationInverse
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionEyeAdaptationInverseTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionEyeAdaptationInverse& EyeAdaptationInverse = GetOwner();
	int32 LightValueArg = (EyeAdaptationInverse.LightValueInput.GetTracedInput().Expression ? EyeAdaptationInverse.LightValueInput.Compile(Compiler) : Compiler->Constant3(1.0f,1.0f,1.0f));
	int32 AlphaArg = (EyeAdaptationInverse.AlphaInput.GetTracedInput().Expression ? EyeAdaptationInverse.AlphaInput.Compile(Compiler) : Compiler->Constant(1.0f));

	return Compiler->EyeAdaptationInverse(LightValueArg,AlphaArg);
}

//
// UMaterialExpressionTangentOutput
//
int32 FMaterialExpressionTangentOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTangentOutput& Output = GetOwner();
	if( Output.Input.GetTracedInput().Expression )
	{
		return Compiler->CustomOutput(&Output, OutputIndex, Output.Input.Compile(Compiler));
	}
	else
	{
		return UE::Materials::CompilerError(Output, Compiler, TEXT("Input missing"));
	}
}

///////////////////////////////////////////////////////////////////////////////
// Clear Coat Custom Normal Input
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionClearCoatNormalCustomOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionClearCoatNormalCustomOutput& Output = GetOwner();
	if (Output.Input.GetTracedInput().Expression)
	{
		return Compiler->CustomOutput(&Output, OutputIndex, Output.Input.Compile(Compiler));
	}
	return UE::Materials::CompilerError(Output, Compiler, TEXT("Input missing"));
}

///////////////////////////////////////////////////////////////////////////////
// Bent Normal Output
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionBentNormalCustomOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionBentNormalCustomOutput& Output = GetOwner();
	if (Output.Input.GetTracedInput().Expression)
	{
		return Compiler->CustomOutput(&Output, OutputIndex, Output.Input.Compile(Compiler));
	}
	else
	{
		return UE::Materials::CompilerError(Output, Compiler, TEXT("Input missing"));
	}
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// Vertex to pixel interpolated data handler
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
UMaterialExpressionVertexInterpolator::UMaterialExpressionVertexInterpolator(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("PS"), 0, 0, 0, 0, 0));
	bShowOutputNameOnPin = true;

	InterpolatorIndex = INDEX_NONE;
	InterpolatedType = MCT_Unknown;
	InterpolatorOffset = INDEX_NONE;
}

int32 UMaterialExpressionVertexInterpolator::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (Input.GetTracedInput().Expression)
	{
		if (Compiler->IsVertexInterpolatorBypass())
		{
			// Certain types of compilers don't support vertex interpolators, just evaluate the input directly in that case
			return Input.Compile(Compiler);
		}
		else if (InterpolatorIndex == INDEX_NONE || CompileErrors.Num() > 0)
		{
			// Now this node is confirmed part of the graph, append all errors from the input compilation
			check(CompileErrors.Num() == CompileErrorExpressions.Num());
			for (int32 Error = 0; Error < CompileErrors.Num(); ++Error)
			{
				if (CompileErrorExpressions[Error])
				{
					Compiler->AppendExpressionError(CompileErrorExpressions[Error], *CompileErrors[Error]);
				}
				else
				{
					Compiler->Errorf(*CompileErrors[Error]);
				}
			}
			
			return Compiler->Errorf(TEXT("Failed to compile interpolator input."));
		}
		else
		{
			return Compiler->VertexInterpolator(InterpolatorIndex);
		}
	}
	else
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Input missing"));
	}
}

int32 UMaterialExpressionVertexInterpolator::CompileInput(class FMaterialCompiler* Compiler, int32 AssignedInterpolatorIndex)
{
	int32 Ret = INDEX_NONE;
	InterpolatorIndex = INDEX_NONE;
	InterpolatedType = MCT_Unknown;
	InterpolatorOffset = INDEX_NONE;

	ensure(!Compiler->IsVertexInterpolatorBypass());

	CompileErrors.Empty();
	CompileErrorExpressions.Empty();

	if (Input.GetTracedInput().Expression)
	{
		int32 InternalCode = Input.Compile(Compiler);
		EMaterialValueType Type = Compiler->GetType(InternalCode);
		if (IsLWCType(Type))
		{
			// Don't support LWC interpolators for now
			// Possible to do this with more complex allocation scheme, if we interpolate tile coordinate along with offset
			Type = MakeNonLWCType(Type);
			InternalCode = Compiler->ValidCast(InternalCode, Type);
		}

		Compiler->CustomOutput(this, AssignedInterpolatorIndex, InternalCode);
		InterpolatorIndex = AssignedInterpolatorIndex;
		InterpolatedType = Type;
		Ret = InternalCode;
	}

	return Ret;
}

void UMaterialExpressionVertexInterpolator::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("VertexInterpolator"));
}

void UMaterialExpressionVertexInterpolator::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasVertexInterpolator = true;
}

FExpressionInput* UMaterialExpressionVertexInterpolator::GetInput(int32 InputIndex)
{
	return InputIndex == 0 ? &Input : nullptr;
}

EMaterialValueType UMaterialExpressionVertexInterpolator::GetInputValueType(int32 InputIndex)
{
	// New HLSL generator allows struct interpolators
	return IsUsingNewHLSLGenerator() ? MCT_Unknown : MCT_Float4;
}

EMaterialValueType UMaterialExpressionVertexInterpolator::GetOutputValueType(int32 OutputIndex)
{
	return IsUsingNewHLSLGenerator() ? MCT_Unknown : UMaterialExpression::GetOutputValueType(OutputIndex);
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereLightIlluminance
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereLightIlluminanceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSkyAtmosphereLightIlluminance& Illuminance = GetOwner();
	int32 WorldPositionInput;
	if (Illuminance.WorldPosition.GetTracedInput().Expression)
	{
		WorldPositionInput = Illuminance.WorldPosition.Compile(Compiler);
	}
	else
	{
		WorldPositionInput = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(Illuminance.WorldPositionOriginType));
	}
	return Compiler->SkyAtmosphereLightIlluminance(WorldPositionInput, Illuminance.WorldPositionOriginType, Illuminance.LightIndex);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereLightIlluminanceOnGroundTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->SkyAtmosphereLightIlluminanceOnGround(GetOwner().LightIndex);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereLightDirection
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereLightDirectionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->SkyAtmosphereLightDirection(GetOwner().LightIndex);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereLightDiskLuminance
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereLightDiskLuminanceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSkyAtmosphereLightDiskLuminance& DiskLuminance = GetOwner();
	int32 CosHalfDiskRadiusCodeChunk = INDEX_NONE;
	if (DiskLuminance.DiskAngularDiameterOverride.GetTracedInput().Expression)
	{
		// Convert from apex angle (angular diameter) to cosine of the disk radius.
		CosHalfDiskRadiusCodeChunk = Compiler->Cosine(Compiler->Mul(Compiler->Constant(0.5f * float(UE_PI) / 180.0f), DiskLuminance.DiskAngularDiameterOverride.Compile(Compiler)));
	}
	return Compiler->SkyAtmosphereLightDiskLuminance(DiskLuminance.LightIndex, CosHalfDiskRadiusCodeChunk, DiskLuminance.EnergyConservationForOverridenDiscAngle);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereViewLuminance
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereViewLuminanceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSkyAtmosphereViewLuminance& ViewLuminance = GetOwner();
	int32 WorldDirectionCodeChunk = INDEX_NONE;
	if (ViewLuminance.WorldDirection.GetTracedInput().Expression)
	{
		WorldDirectionCodeChunk = ViewLuminance.WorldDirection.Compile(Compiler);
	}
	return Compiler->SkyAtmosphereViewLuminance(WorldDirectionCodeChunk);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereAerialPerpsective
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereAerialPerspectiveTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSkyAtmosphereAerialPerspective& AerialPerspective = GetOwner();
	int32 WorldPositionInput;
	if (AerialPerspective.WorldPosition.GetTracedInput().Expression)
	{
		WorldPositionInput = AerialPerspective.WorldPosition.Compile(Compiler);
	}
	else
	{
		WorldPositionInput = Compiler->WorldPosition(UE::MaterialTranslatorUtils::GetWorldPositionTypeWithOrigin(AerialPerspective.WorldPositionOriginType));
	}
	return Compiler->SkyAtmosphereAerialPerspective(WorldPositionInput, AerialPerspective.WorldPositionOriginType);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyAtmosphereDistantLightScatteredLuminance
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyAtmosphereDistantLightScatteredLuminanceTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->SkyAtmosphereDistantLightScatteredLuminance();
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMainDirectionalLight
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionMainDirectionalLightTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (OutputIndex == 0)
	{
		return Compiler->MainDirectionalLightIlluminance();
	}
	else if (OutputIndex == 1)
	{
		return Compiler->MainDirectionalLightDirection();
	}
	check(false);
	return INDEX_NONE;
}

//
//  UMaterialExpressionCurveAtlasRowParameter
//
UMaterialExpressionCurveAtlasRowParameter::UMaterialExpressionCurveAtlasRowParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = true;
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 0, 0, 0, 1));
#endif // WITH_EDITORONLY_DATA

}

UObject* UMaterialExpressionCurveAtlasRowParameter::GetReferencedTexture() const
{
	return Atlas;
};

void UMaterialExpressionCurveAtlasRowParameter::GetTexturesForceMaterialRecompile(TArray<UTexture *> &Textures) const
{	
	if (Atlas)
	{
		Textures.AddUnique(Atlas);
	}
}

uint64 UMaterialExpressionCurveAtlasRowParameter::GetTexturesForceMaterialRecompileHash() const
{
	if (!Atlas || !Curve)
	{
		return 0;
	}

	FXxHash64Builder Builder;

	// The base material's baked ScalarParameter DefaultValue = Atlas->GetEditorCurveIndex(Curve).
	// We need to invalidate any time that resolved index could shift, which happens if
	// the CURRENT Curve's row in the atlas changes (curves added / removed / reordered or different Atlas texture).
	int32 CurveIndex = 0;
	if (!Atlas->GetEditorCurveIndex(Curve, CurveIndex))
	{
		return 0;
	}

	Builder.Update(&CurveIndex, sizeof(CurveIndex));
	return Builder.Finalize().Hash;
}

int32 UMaterialExpressionCurveAtlasRowParameter::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// Some error checking. Note that when bUseCustomPrimitiveData is true we don't rely on the Curve at all
	if (Atlas == nullptr && Curve == nullptr)
	{
		if (bUseCustomPrimitiveData)
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("The atlas are not currently set."));
		}
		else
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("The curve and atlas are not currently set."));
		}
	}
	else if (Curve == nullptr && !bUseCustomPrimitiveData)
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("The curve is not currently set."));
	}
	else if (Atlas == nullptr)
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("The atlas is not currently set."));
	}

	int32 CurveIndex = 0;
	int32 Slot = INDEX_NONE;

	// Support for using the Custom Primitive Data to fetch an atlas index if that is chosen
	if (bUseCustomPrimitiveData)
	{
		if (Material && Material->MaterialDomain == MD_UI)
		{
			return UE::Materials::CompilerError(*this, Compiler,CPD_UI_ErrorMessage);
		}

		Slot = Compiler->CustomPrimitiveData(PrimitiveDataIndex, MCT_Float);

		if (Slot == INDEX_NONE)
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("Failed to compile the Custom Primitive Data index code."));
		}
	}
	else if (Curve && Atlas->GetEditorCurveIndex(Curve, CurveIndex))
	{
		// Retrieve the curve index directly from the atlas rather than relying on the scalar parameter defaults
		DefaultValue = (float)CurveIndex;
		Slot = Compiler->ScalarParameter(ParameterName, DefaultValue);

		if (Slot == INDEX_NONE)
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("The curve is not contained within the atlas."));
		}
	}

	// Get Atlas texture object and texture size
	int32 AtlasRef = INDEX_NONE;
	int32 AtlasCode = Compiler->Texture(Atlas, AtlasRef, SAMPLERTYPE_LinearColor, SSM_Clamp_WorldGroupSettings, TMVM_None);
	if (AtlasCode != INDEX_NONE)
	{
		int32 AtlasSize = Compiler->TextureProperty(AtlasCode, TMTM_TextureSize);
		int32 AtlasWidth  = Compiler->ComponentMask(AtlasSize, true, false, false, false);
		int32 AtlasHeight = Compiler->ComponentMask(AtlasSize, false, true, false, false);

		// Calculate UVs from height and slot
		// if the input is hooked up, use it, otherwise use the internal constant
		int32 ArgT;
		if ( InputTime.GetTracedInput().Expression )
		{
			ArgT = InputTime.Compile(Compiler);
		}
		else
		{
			ArgT = Compiler->Constant(0);
		}

		// ArgT is [t] the parameter on the curve
		//	adjust so that [0,1] in t corresponds to the first to last pixel center
		//		(CurveLinearColorAtlas has no mips, so that's not an issue)
		//	Arg1 = (t*(width-1) + 0.5)/width
		int32 Arg1 = Compiler->Div(Compiler->Add( Compiler->Mul(ArgT,Compiler->Sub(AtlasWidth,Compiler->Constant(1.0))) , Compiler->Constant(0.5)),AtlasWidth);
		
		// Arg2 is the curve index
		//	each row of the atlas texture can be a different curve
		//	Arg2 = (index + 0.5)/height so it is centered vertically on a pixel row
		int32 Arg2 = Compiler->Div(Compiler->Add(Slot, Compiler->Constant(0.5)), AtlasHeight);

		int32 UV = Compiler->AppendVector(Arg1, Arg2);

		// Sample texture
		return Compiler->TextureSample(AtlasCode, UV, SAMPLERTYPE_LinearColor, INDEX_NONE, INDEX_NONE, TMVM_None, SSM_Clamp_WorldGroupSettings, TGM_None, AtlasRef, false);
	}
	else
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("There was an error when compiling the texture."));
	}
}

bool UMaterialExpressionCurveAtlasRowParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	float Value = 0.0f;
	if (Atlas && Curve)
	{
		const int32 SlotIndex = Atlas->GetGradientCurves().Find(Curve);
		if (SlotIndex != INDEX_NONE)
		{
			Value = (float)SlotIndex;
		}
		OutMeta.bUsedAsAtlasPosition = true;
		OutMeta.ScalarCurve = Curve;
		OutMeta.ScalarAtlas = Atlas;
	}

	OutMeta.Value = Value;
	OutMeta.ExpressionGuid = ExpressionGUID;
	OutMeta.Group = Group;
	OutMeta.SortPriority = SortPriority;
	return true;
}

bool UMaterialExpressionCurveAtlasRowParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Name == ParameterName &&
		Meta.Value.Type == EMaterialParameterType::Scalar &&
		Meta.bUsedAsAtlasPosition)
	{
		const bool bHasCurveChanged = (Curve != Meta.ScalarCurve.Get());
		const bool bHasAtlasChanged = (Atlas != Meta.ScalarAtlas.Get());
		const bool bHasDefaultValueChanged = (DefaultValue != Meta.Value.AsScalar());
		if (bHasCurveChanged || bHasAtlasChanged || bHasDefaultValueChanged)
		{
			Curve = Meta.ScalarCurve.Get();
			Atlas = Meta.ScalarAtlas.Get();
			DefaultValue = Meta.Value.AsScalar();
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				if (bHasCurveChanged)
				{
					SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Curve));
				}
				if (bHasAtlasChanged)
				{
					SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Atlas));
				}
				if (bHasDefaultValueChanged)
				{
					SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, DefaultValue));
				}
			}
		}

		if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
		{
			Group = Meta.Group;
			SortPriority = Meta.SortPriority;
		}
		return true;
	}
	return Super::SetParameterValue(Name, Meta, Flags);
}

bool UMaterialExpressionCurveAtlasRowParameter::CanEditChange(const FProperty* InProperty) const
{
	if (!Super::CanEditChange(InProperty))
	{
		return false;
	}

	if (InProperty && InProperty->GetFName() ==
		GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, DefaultValue))
	{
		// DefaultValue is always overridden
		return false;
	}

	return true;
}

void UMaterialExpressionCurveAtlasRowParameter::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	const bool bAtlasOrCurveChanged =
		(PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Atlas)) ||
		(PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, Curve));

	if (bAtlasOrCurveChanged)
	{
		int32 SlotIndex = INDEX_NONE;
		if (Atlas && Curve)
		{
			SlotIndex = Atlas->GetGradientCurves().Find(Curve);
		}
		if (SlotIndex != INDEX_NONE)
		{
			DefaultValue = (float)SlotIndex;
		}
		else
		{
			DefaultValue = 0.0f;
		}
	}

	// Refresh DefaultValue node to reflect the value which will be used
	UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode;
	if (bAtlasOrCurveChanged && GraphNode)
	{
		static const FName DefaultValueName =
			GET_MEMBER_NAME_CHECKED(UMaterialExpressionScalarParameter, DefaultValue);

		const int32 NumInputs = CountInputs();
		const TArray<FProperty*> PropertyInputs = GetPartial<FMaterialExpressionEditorFunctions>().GetPropertyInputs();
		for (int32 i = 0; i < PropertyInputs.Num(); ++i)
		{
			if (PropertyInputs[i] && PropertyInputs[i]->GetFName() == DefaultValueName)
			{
				if (UEdGraphPin* Pin = GraphNode->GetPinAt(NumInputs + i))
				{
					Pin->Modify();
					Pin->DefaultValue = GetPartial<FMaterialExpressionEditorFunctions>().GetInputPinDefaultValue(NumInputs + i);
				}
				break;
			}
		}
	}

	// Need to update expression properties before super call (which triggers recompile)
	Super::PostEditChangeProperty(PropertyChangedEvent);
}
#endif


//
// Hair attributes
//

#if WITH_EDITOR
UMaterialExpressionHairAttributes::UMaterialExpressionHairAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("U"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("V"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Length"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Radius"), 1, 0, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Seed"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Tangent"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Root UV"), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("BaseColor"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Roughness"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Depth"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Coverage"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("AuxilaryData"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("AtlasUVs"), 1, 1, 1, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Group Index"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("AO"), 1, 1, 0, 0, 0));
	Outputs.Add(FExpressionOutput(TEXT("Clump ID"), 1, 1, 0, 0, 0));
#endif
}

int32 UMaterialExpressionHairAttributes::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (OutputIndex == 0 || OutputIndex == 1)
	{
		return Compiler->GetHairUV();
	}
	else if (OutputIndex == 2 || OutputIndex == 3)
	{
		return Compiler->GetHairDimensions();
	}
	else if (OutputIndex == 4)
	{
		return Compiler->GetHairSeed();
	}
	else if (OutputIndex == 5)
	{
		return Compiler->GetHairTangent(bUseTangentSpace);
	}
	else if (OutputIndex == 6)
	{
		return Compiler->GetHairRootUV();
	}
	else if (OutputIndex == 7)
	{
		return Compiler->GetHairBaseColor();
	}
	else if (OutputIndex == 8)
	{
		return Compiler->GetHairRoughness();
	}
	else if (OutputIndex == 9)
	{
		return Compiler->GetHairDepth();
	}
	else if (OutputIndex == 10)
	{
		return Compiler->GetHairCoverage();
	}
	else if (OutputIndex == 11)
	{
		return Compiler->GetHairAuxilaryData();
	}
	else if (OutputIndex == 12)
	{
		return Compiler->GetHairAtlasUVs();
	}
	else if (OutputIndex == 13)
	{
		return Compiler->GetHairGroupIndex();
	}
	else if (OutputIndex == 14)
	{
		return Compiler->GetHairAO();
	}
	else if (OutputIndex == 15)
	{
		return Compiler->GetHairClumpID();
	}

	return Compiler->Errorf(TEXT("Invalid input parameter"));
}

void UMaterialExpressionHairAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Hair Attributes"));
}

void UMaterialExpressionHairAttributes::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex == 0)
	{
		OutToolTip.Add(TEXT("The U coordinates of hair. Coordinate along the hair, with 0 being the root and 1 the tip."));
		return;
	}
	else if (OutputIndex == 1)
	{
		OutToolTip.Add(TEXT("The V coordinates of hair. Coordinate across the hair, with 0 being the left and 1 the right."));
		return;
	}
	else if (OutputIndex == 2)
	{
		OutToolTip.Add(TEXT("The length of the current curve. Length from the root to the shading point, in cm."));
		return;
	}
	else if (OutputIndex == 3)
	{
		OutToolTip.Add(TEXT("Radius of the curve at the current position."));
		return;
	}
	else if (OutputIndex == 4)
	{
		OutToolTip.Add(TEXT("Random value in 0 to 1, and uniform along the curve."));
		return;
	}
	else if (OutputIndex == 5)
	{
		OutToolTip.Add(TEXT("Tangent vector aligned in the direction of the curve."));
		return;
	}
	else if (OutputIndex == 6)
	{
		OutToolTip.Add(TEXT("UV of the underlying mesh at the curve's root position."));
		return;
	}
	else if (OutputIndex == 7)
	{
		OutToolTip.Add(TEXT("Per curve's point color."));
		return;
	}
	else if (OutputIndex == 8)
	{
		OutToolTip.Add(TEXT("Per curve's point roughness."));
		return;
	}
	else if (OutputIndex == 9)
	{
		OutToolTip.Add(TEXT("Depth offset. Only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 10)
	{
		OutToolTip.Add(TEXT("Coverage mask value. Only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 11)
	{
		OutToolTip.Add(TEXT("Auxiliary data that is only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 12)
	{
		OutToolTip.Add(TEXT("Cards UVs that are only used for cards and mesh geometry."));
		return;
	}
	else if (OutputIndex == 13)
	{
		OutToolTip.Add(TEXT("The group index of the curve."));
		return;
	}
	else if (OutputIndex == 14)
	{
		OutToolTip.Add(TEXT("Per curve's ambient occlusion."));
		return;
	}
	else if (OutputIndex == 15)
	{
		OutToolTip.Add(TEXT("The clump ID of the curve."));
		return;
	}

	Super::GetConnectorToolTip(InputIndex, INDEX_NONE, OutToolTip);
}
#endif // WITH_EDITOR

//
// Hair Color
//

#if WITH_EDITOR
UMaterialExpressionHairColor::UMaterialExpressionHairColor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Color"), 1, 1, 1, 1, 0));
#endif
}

int32 UMaterialExpressionHairColor::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 MelaninInput = Melanin.GetTracedInput().Expression ? Melanin.Compile(Compiler) : Compiler->Constant(0.5f);
	int32 RednessInput = Redness.GetTracedInput().Expression ? Redness.Compile(Compiler) : Compiler->Constant(0.0f);
	int32 DyeColorInput = DyeColor.GetTracedInput().Expression ? DyeColor.Compile(Compiler) : Compiler->Constant3(1.f,1.f, 1.f);

	return Compiler->GetHairColorFromMelanin(
		MelaninInput,
		RednessInput,
		DyeColorInput);
}

void UMaterialExpressionHairColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Hair Color"));
}
#endif // WITH_EDITOR

//
//  UMaterialExpressionARPassthroughCameraUVs
//
#if WITH_EDITOR
int32 FMaterialExpressionMapARPassthroughCameraUVTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMapARPassthroughCameraUV& MapARPassthroughCameraUV = GetOwner();
	if (!MapARPassthroughCameraUV.Coordinates.GetTracedInput().Expression)
	{
		return UE::Materials::CompilerError(MapARPassthroughCameraUV, Compiler, TEXT("UV input missing"));
	}
	else
	{
		int32 Index = MapARPassthroughCameraUV.Coordinates.Compile(Compiler);
		return Compiler->MapARPassthroughCameraUV(Index);
	}
}
//
//	UMaterialExpressionShadingModel
//
int32 FMaterialExpressionShadingModelTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	// Maybe add the shading model to the material here. Don't forget to clear the material shading model list before compilation though
	return Compiler->ShadingModel(GetOwner().ShadingModel);
}

int32 FMaterialExpressionShadingModelTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->Constant(0.f);
}

int32 FMaterialExpressionSingleLayerWaterMaterialOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSingleLayerWaterMaterialOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	const bool bSubstrate = Substrate::IsSubstrateEnabled();

	if (!Output.ScatteringCoefficients.IsConnected() && !Output.AbsorptionCoefficients.IsConnected() && !Output.PhaseG.IsConnected()
		&& !bSubstrate)
	{
		Compiler->Error(TEXT("No inputs to Single Layer Water Material."));
	}

	// Generates function names GetSingleLayerWaterMaterialOutput{index} used in BasePixelShader.usf.
	if (OutputIndex == 0)
	{
		CodeInput = Output.ScatteringCoefficients.IsConnected() ? Output.ScatteringCoefficients.Compile(Compiler) : Compiler->Constant3(0.f, 0.f, 0.f);
	}
	else if (OutputIndex == 1)
	{
		CodeInput = Output.AbsorptionCoefficients.IsConnected() ? Output.AbsorptionCoefficients.Compile(Compiler) : Compiler->Constant3(0.f, 0.f, 0.f);
	}
	else if (OutputIndex == 2)
	{
		CodeInput = Output.PhaseG.IsConnected() ? Output.PhaseG.Compile(Compiler) : Compiler->Constant(0.f);
	}
	else if (OutputIndex == 3)
	{
		CodeInput = Output.ColorScaleBehindWater.IsConnected() ? Output.ColorScaleBehindWater.Compile(Compiler) : Compiler->Constant(1.f);
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}


///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVolumetricAdvancedMaterialOutput
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionVolumetricAdvancedMaterialOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionVolumetricAdvancedMaterialOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	// Generates function names GetVolumetricAdvanceMaterialOutput{index} used in BasePixelShader.usf.
	if (OutputIndex == 0)
	{
		CodeInput = Output.PhaseG.IsConnected() ? Output.PhaseG.Compile(Compiler) : Compiler->Constant(Output.ConstPhaseG);
	}
	else if (OutputIndex == 1)
	{
		CodeInput = Output.PhaseG2.IsConnected() ? Output.PhaseG2.Compile(Compiler) : Compiler->Constant(Output.ConstPhaseG2);
	}
	else if (OutputIndex == 2)
	{
		CodeInput = Output.PhaseBlend.IsConnected() ? Output.PhaseBlend.Compile(Compiler) : Compiler->Constant(Output.ConstPhaseBlend);
	}
	else if (OutputIndex == 3)
	{
		CodeInput = Output.MultiScatteringContribution.IsConnected() ? Output.MultiScatteringContribution.Compile(Compiler) : Compiler->Constant(Output.ConstMultiScatteringContribution);
	}
	else if (OutputIndex == 4)
	{
		CodeInput = Output.MultiScatteringOcclusion.IsConnected() ? Output.MultiScatteringOcclusion.Compile(Compiler) : Compiler->Constant(Output.ConstMultiScatteringOcclusion);
	}
	else if (OutputIndex == 5)
	{
		CodeInput = Output.MultiScatteringEccentricity.IsConnected() ? Output.MultiScatteringEccentricity.Compile(Compiler) : Compiler->Constant(Output.ConstMultiScatteringEccentricity);
	}
	else if (OutputIndex == 6)
	{
		CodeInput = Output.ConservativeDensity.IsConnected() ? Output.ConservativeDensity.Compile(Compiler) : Compiler->Constant3(1.0f, 1.0f, 1.0f);

		// We force a cast to a float4 because that is what we use behind the scene and is needed by artists in some cases.
		CodeInput = Compiler->ForceCast(CodeInput, MCT_Float4);
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}


///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionVolumetricAdvancedMaterialInput
///////////////////////////////////////////////////////////////////////////////


///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionReflectionCapturePassSwitch
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionReflectionCapturePassSwitchTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionReflectionCapturePassSwitch& ReflectionCapturePassSwitch = GetOwner();
	if (!ReflectionCapturePassSwitch.Default.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Default"));
	}
	else if (!ReflectionCapturePassSwitch.Reflection.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input Reflection"));
	}
	else
	{
		const int32 Arg1 = ReflectionCapturePassSwitch.Default.Compile(Compiler);
		const int32 Arg2 = ReflectionCapturePassSwitch.Reflection.Compile(Compiler);

		return Compiler->ReflectionCapturePassSwitch(Arg1, Arg2);
	}
}


///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionCloudSampleAttribute
///////////////////////////////////////////////////////////////////////////////


/////////////////////////// THIN TRANSLUCENT


int32 FMaterialExpressionThinTranslucentMaterialOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionThinTranslucentMaterialOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	// Generates function names GetSingleLayerWaterMaterialOutput{index} used in BasePixelShader.usf.
	if (OutputIndex == 0)
	{
		CodeInput = Output.TransmittanceColor.IsConnected() ? Output.TransmittanceColor.Compile(Compiler) : Compiler->Constant3(0.5f, 0.5f, 0.5f);
	}
	if (OutputIndex == 1)
	{
		CodeInput = Output.SurfaceCoverage.IsConnected() ? Output.SurfaceCoverage.Compile(Compiler) : Compiler->Constant(1.0f);
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionAbsorptionMediumMaterialOutput
///////////////////////////////////////////////////////////////////////////////
int32 FMaterialExpressionAbsorptionMediumMaterialOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionAbsorptionMediumMaterialOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	if (OutputIndex == 0)
	{
		CodeInput = Output.TransmittanceColor.IsConnected() ? Output.TransmittanceColor.Compile(Compiler) : Compiler->Constant3(1.0f, 1.0f, 1.0f);
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}

int32 FMaterialExpressionSceneDepthWithoutWaterTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSceneDepthWithoutWater& Expression = GetOwner();
	const FCompiledSceneAttributeUV UV(Compiler, Expression.Input, Expression.InputMode, Expression.ConstInput);
	return Compiler->SceneDepthWithoutWater(UV.Offset, UV.Coordinates, UV.bUseOffset, Expression.FallbackDepth);
}

#endif // WITH_EDITOR

#if WITH_EDITOR
int32 FMaterialExpressionIfThenElseTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionIfThenElse& IfThenElse = GetOwner();
	if (!IfThenElse.Condition.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing IfThenElse Condition input"));
	}
	if (!IfThenElse.True.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing IfThenElse True input"));
	}
	if (!IfThenElse.False.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing IfThenElse False input"));
	}

	const bool bIsMaterialAttributes = IfThenElse.IsResultMaterialAttributes(OutputIndex, {});
	if (bIsMaterialAttributes != IfThenElse.False.Expression->IsResultMaterialAttributes(IfThenElse.False.OutputIndex, {}))
	{
		return Compiler->Errorf(TEXT("IfThenElse True and False inputs must both be MaterialAttributes, or neither"));
	}

	const int32 ConditionCode = IfThenElse.Condition.Compile(Compiler);
	if (ConditionCode == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	// Like MIR, a static condition forwards the selected arm untouched, so an unset attribute stays unset and keeps its constant.
	if (Compiler->GetType(ConditionCode) == MCT_StaticBool)
	{
		bool bSucceeded = false;
		const bool bCondition = Compiler->GetStaticBoolValue(ConditionCode, bSucceeded);
		if (!bSucceeded)
		{
			return INDEX_NONE;
		}
		return bCondition ? IfThenElse.True.Compile(Compiler) : IfThenElse.False.Compile(Compiler);
	}

	int32 TrueCode = IfThenElse.True.Compile(Compiler);
	int32 FalseCode = IfThenElse.False.Compile(Compiler);

	// A MaterialAttributes arm returns INDEX_NONE for an attribute it leaves unset, which means that attribute's default.
	// Matches MIR's aggregate default and BlendMaterialAttributes, including the -1 Displacement sentinel.
	if ((TrueCode == INDEX_NONE) != (FalseCode == INDEX_NONE) && bIsMaterialAttributes)
	{
		const int32 DefaultCode = FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, Compiler->GetMaterialAttribute());
		TrueCode = (TrueCode == INDEX_NONE) ? DefaultCode : TrueCode;
		FalseCode = (FalseCode == INDEX_NONE) ? DefaultCode : FalseCode;
	}

	if (TrueCode == INDEX_NONE || FalseCode == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	return Compiler->DynamicBranch(ConditionCode, TrueCode, FalseCode);
}

#endif

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionLoop
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
int32 FMaterialExpressionLoopTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->Errorf(TEXT("Loop is only supported by the new material translator."));
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionLoopIteration
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
int32 FMaterialExpressionLoopIterationTranslation::Compile(FMaterialCompiler* Compiler, int32 OutputIndex)
{
	return Compiler->Errorf(TEXT("Loop Iteration is only supported by the new material translator."));
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSkyLightEnvMapSample
///////////////////////////////////////////////////////////////////////////////
#if WITH_EDITOR
int32 FMaterialExpressionSkyLightEnvMapSampleTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSkyLightEnvMapSample& EnvMapSample = GetOwner();
	int32 DirectionCodeChunk = EnvMapSample.Direction.GetTracedInput().Expression ? EnvMapSample.Direction.Compile(Compiler) : Compiler->Constant3(0.0f, 0.0f, 1.0f);
	int32 RoughnessCodeChunk = EnvMapSample.Roughness.GetTracedInput().Expression ? EnvMapSample.Roughness.Compile(Compiler) : Compiler->Constant(0.0f);

	if (DirectionCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Direction input graph could not be evaluated for SkyLightEnvMapSample."));
	}
	if (RoughnessCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Roughness input graph could not be evaluated for SkyLightEnvMapSample."));
	}

	return Compiler->SkyLightEnvMapSample(DirectionCodeChunk, RoughnessCodeChunk);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSparseVolumeTextureBase
///////////////////////////////////////////////////////////////////////////////
UObject* UMaterialExpressionSparseVolumeTextureBase::GetReferencedTexture() const
{
	return SparseVolumeTexture;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSparseVolumeTextureObject
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionSparseVolumeTextureObject::UMaterialExpressionSparseVolumeTextureObject(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Empty();
	Outputs.Add(FExpressionOutput(TEXT("")));

	bCollapsed = true;
	bHidePreviewWindow = true;
}

void UMaterialExpressionSparseVolumeTextureObject::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Update what needs to be when the texture is changed
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SparseVolumeTexture))
	{
		if (SparseVolumeTexture != nullptr)
		{
			FEditorSupportDelegates::ForcePropertyWindowRebuild.Broadcast(this);
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionSparseVolumeTextureObject::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!SparseVolumeTexture)
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Requires valid SparseVolumeTexture"));
	}

	int32 TextureReferenceIndex = INDEX_NONE;
	return Compiler->SparseVolumeTexture(SparseVolumeTexture, TextureReferenceIndex, SAMPLERTYPE_LinearColor);
}

void UMaterialExpressionSparseVolumeTextureObject::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SparseVolumeTexture Object"));
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureObject::GetOutputValueType(int32 OutputIndex)
{
	return MCT_SparseVolumeTexture;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSparseVolumeTextureObjectParameter
///////////////////////////////////////////////////////////////////////////////

UMaterialExpressionSparseVolumeTextureObjectParameter::UMaterialExpressionSparseVolumeTextureObjectParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Empty();
	Outputs.Add(FExpressionOutput(TEXT("")));

	// Hide the texture coordinate input
	CachedInputs.Empty();
}

void UMaterialExpressionSparseVolumeTextureObjectParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Param Tex Object"));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

int32 UMaterialExpressionSparseVolumeTextureObjectParameter::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!SparseVolumeTexture)
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Requires valid SparseVolumeTexture"));
	}

	int32 TextureReferenceIndex = INDEX_NONE;
	return Compiler->SparseVolumeTextureParameter(ParameterName, SparseVolumeTexture, TextureReferenceIndex, SAMPLERTYPE_LinearColor);
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureObjectParameter::GetOutputValueType(int32 OutputIndex)
{
	return MCT_SparseVolumeTexture;
}

#endif // WITH_EDITOR


///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSparseVolumeTextureSample
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
UMaterialExpressionSparseVolumeTextureSample::UMaterialExpressionSparseVolumeTextureSample(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Attributes A"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("Attributes B"), 1, 1, 1, 1, 1));
	bShowOutputNameOnPin = true;
	bShowMaskColorsOnPin = false;
}

bool UMaterialExpressionSparseVolumeTextureSample::CanEditChange(const FProperty* InProperty) const
{
	bool bIsEditable = Super::CanEditChange(InProperty);
	if (bIsEditable && InProperty != nullptr)
	{
		FName PropertyFName = InProperty->GetFName();

		if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionSparseVolumeTextureSample, ConstMipValue))
		{
			bIsEditable = MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias;
		}
		else if (PropertyFName == GET_MEMBER_NAME_CHECKED(UMaterialExpressionSparseVolumeTextureSample, SparseVolumeTexture))
		{
			// The Texture property is overridden by a connection to TextureObject
			bIsEditable = TextureObject.GetTracedInput().Expression == nullptr;
		}
	}

	return bIsEditable;
}

void UMaterialExpressionSparseVolumeTextureSample::PostLoad()
{
	Super::PostLoad();
}

TArrayView<FExpressionInput*> UMaterialExpressionSparseVolumeTextureSample::GetInputsView()
{
	CachedInputs.Empty();
	uint32 InputIndex = 0;
	while (FExpressionInput* Ptr = GetInput(InputIndex++))
	{
		CachedInputs.Add(Ptr);
	}
	return CachedInputs;
}

void UMaterialExpressionSparseVolumeTextureSample::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	// Update what needs to be when the texture is changed
	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SparseVolumeTexture))
	{
		if (SparseVolumeTexture != nullptr)
		{
			FEditorSupportDelegates::ForcePropertyWindowRebuild.Broadcast(this);
		}
	}

	if (PropertyChangedEvent.GetMemberPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, MipValueMode))
	{
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

EMaterialValueType UMaterialExpressionSparseVolumeTextureSample::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0:
	case 1:
		return MCT_Float;	// Attributes A and B defined in constructor for now
	}

	check(false);
	return MCT_Float1;
}

// this define is only used for the following function
#define IF_INPUT_RETURN(Item) if(!InputIndex) return &Item; --InputIndex
FExpressionInput* UMaterialExpressionSparseVolumeTextureSample::GetInput(int32 InputIndex)
{
	IF_INPUT_RETURN(Coordinates);

	IF_INPUT_RETURN(TextureObject);

	if (MipValueMode == TMVM_Derivative)
	{
		IF_INPUT_RETURN(CoordinatesDX);
		IF_INPUT_RETURN(CoordinatesDY);
	}
	else if (MipValueMode != TMVM_None)
	{
		IF_INPUT_RETURN(MipValue);
	}

	return nullptr;
}
#undef IF_INPUT_RETURN

// this define is only used for the following function
#define IF_INPUT_RETURN(Name) if(!InputIndex) return Name; --InputIndex
FName UMaterialExpressionSparseVolumeTextureSample::GetInputName(int32 InputIndex) const
{
	// Coordinates
	IF_INPUT_RETURN(TEXT("Coordinates"));

	// TextureObject
	IF_INPUT_RETURN(TEXT("TextureObject"));

	if (MipValueMode == TMVM_MipLevel)
	{
		// MipValue
		IF_INPUT_RETURN(TEXT("MipLevel"));
	}
	else if (MipValueMode == TMVM_MipBias)
	{
		// MipValue
		IF_INPUT_RETURN(TEXT("MipBias"));
	}
	else if (MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN(TEXT("DDX(UVs)"));
		// CoordinatesDY
		IF_INPUT_RETURN(TEXT("DDY(UVs)"));
	}

	return TEXT("");
}
#undef IF_INPUT_RETURN

// this define is only used for the following function
#define IF_INPUT_RETURN(Type) if(!InputIndex) return (Type); --InputIndex

EMaterialValueType UMaterialExpressionSparseVolumeTextureSample::GetInputValueType(int32 InputIndex)
{
	// Coordinates
	IF_INPUT_RETURN(MCT_Float3);

	// TextureObject
	IF_INPUT_RETURN(MCT_SparseVolumeTexture);

	if (MipValueMode == TMVM_MipLevel || MipValueMode == TMVM_MipBias)
	{
		// MipValue
		IF_INPUT_RETURN(MCT_Float);
	}
	else if (MipValueMode == TMVM_Derivative)
	{
		// CoordinatesDX
		IF_INPUT_RETURN(MCT_Float);
		// CoordinatesDY
		IF_INPUT_RETURN(MCT_Float);
	}

	return MCT_Unknown;
}
#undef IF_INPUT_RETURN

int32 UMaterialExpressionSparseVolumeTextureSample::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpression* InputExpression = TextureObject.GetTracedInput().Expression;

	if (SparseVolumeTexture || InputExpression)
	{
		const bool bIsParameter = HasAParameterName() && GetParameterName().IsValid() && !GetParameterName().IsNone();

		int32 SparseVolumeTextureIndex = INDEX_NONE;
		if (InputExpression)
		{
			SparseVolumeTextureIndex = TextureObject.Compile(Compiler);
		}
		else
		{
			int32 TextureReferenceIndex = INDEX_NONE;
			if (bIsParameter)
			{
				SparseVolumeTextureIndex = Compiler->SparseVolumeTextureParameter(GetParameterName(), SparseVolumeTexture, TextureReferenceIndex, SAMPLERTYPE_LinearColor);
			}
			else
			{
				SparseVolumeTextureIndex = Compiler->SparseVolumeTexture(SparseVolumeTexture, TextureReferenceIndex, SAMPLERTYPE_LinearColor);
			}
		}

		if (SparseVolumeTextureIndex == INDEX_NONE)
		{
			// Can't continue without a texture to sample
			return INDEX_NONE;
		}

		// Get sampling coordinates/UVWs. Fall back to computing them as (LocalPosition - LocalBoundsMin) / BoundsSize.
		int32 CoordinateIndex = INDEX_NONE;
		if (Coordinates.GetTracedInput().Expression)
		{
			CoordinateIndex = Coordinates.Compile(Compiler);
		}
		else
		{
			int32 WorldPositionLWCIndex = Compiler->WorldPosition(WPT_Default);
			int32 LocalPositionLWCIndex = Compiler->TransformPosition(MCB_World, MCB_Local, WorldPositionLWCIndex);
			int32 LocalPositionIndex = Compiler->ValidCast(LocalPositionLWCIndex, MCT_Float3); // LocalPosition is likely of LWC type. Float precision is fine past this point, so cast the LWC-ness away.
			int32 BoundsSizeIndex = Compiler->ObjectLocalBounds(1);
			int32 BoundsMinIndex = Compiler->ObjectLocalBounds(2);
			int32 RelativeLocalPositionIndex = Compiler->Sub(LocalPositionIndex, BoundsMinIndex);
			CoordinateIndex = Compiler->Div(RelativeLocalPositionIndex, BoundsSizeIndex);

			if (CoordinateIndex == INDEX_NONE)
			{
				return UE::Materials::CompilerError(*this, Compiler, TEXT("Failed to generate fallback UVW input for sparse volume texture"));
			}
		}

		int32 MipValue0Index = INDEX_NONE;
		int32 MipValue1Index = INDEX_NONE;
		if (MipValueMode == TMVM_Derivative)
		{
			if (CoordinatesDX.GetTracedInput().IsConnected())
			{
				MipValue0Index = CoordinatesDX.Compile(Compiler);
			}
			if (CoordinatesDY.GetTracedInput().IsConnected())
			{
				MipValue1Index = CoordinatesDY.Compile(Compiler);
			}
		}
		else if (MipValue.GetTracedInput().IsConnected())
		{
			MipValue0Index = MipValue.Compile(Compiler);
		}
		else
		{
			MipValue0Index = Compiler->Constant(ConstMipValue);
		}

		int32 PhysicalTileDataIdxIndex = Compiler->Constant(OutputIndex);

		return Compiler->SparseVolumeTextureSample(SparseVolumeTextureIndex, CoordinateIndex, MipValue0Index, MipValue1Index, PhysicalTileDataIdxIndex, MipValueMode, SamplerSource);
	}
	else
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Missing input texture"));
	}
}

void UMaterialExpressionSparseVolumeTextureSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Sparse Volume Texture Sample"));
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSparseVolumeTextureSampleParameter
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
UMaterialExpressionSparseVolumeTextureSampleParameter::UMaterialExpressionSparseVolumeTextureSampleParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bIsParameterExpression = true;
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::SetParameterValue(FName InParameterName, USparseVolumeTexture* InValue, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (InParameterName == ParameterName)
	{
		if (SparseVolumeTexture != InValue)
		{
			SparseVolumeTexture = InValue;
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::SendPostEditChangeProperty))
			{
				SendPostEditChangeProperty(this, GET_MEMBER_NAME_STRING_CHECKED(ThisClass, SparseVolumeTexture));
			}
		}
		return true;
	}

	return false;
}

void UMaterialExpressionSparseVolumeTextureSampleParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	ValidateParameterNameInternal(this, Material, bAllowDuplicateName);
}

void UMaterialExpressionSparseVolumeTextureSampleParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("Sparse Volume Texture Sample Param "));
	OutCaptions.Add(FString::Printf(TEXT("'%s'"), *ParameterName.ToString()));
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::MatchesSearchQuery(const TCHAR* SearchQuery)
{
	if (ParameterName.ToString().Contains(SearchQuery))
	{
		return true;
	}
	return Super::MatchesSearchQuery(SearchQuery);
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::GetParameterValue(FMaterialParameterMetadata& OutMeta) const
{
	OutMeta.Value = SparseVolumeTexture;
	OutMeta.Description = Desc;
	OutMeta.ExpressionGuid = ExpressionGUID;
	OutMeta.Group = Group;
	OutMeta.SortPriority = SortPriority;
	return true;
}

bool UMaterialExpressionSparseVolumeTextureSampleParameter::SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags)
{
	if (Meta.Value.Type == EMaterialParameterType::SparseVolumeTexture)
	{
		if (SetParameterValue(Name, Meta.Value.SparseVolumeTexture, Flags))
		{
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
			{
				Group = Meta.Group;
				SortPriority = Meta.SortPriority;
			}
			return true;
		}
	}
	return false;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSubsurfaceMediumMaterialOutput
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionSubsurfaceMediumMaterialOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubsurfaceMediumMaterialOutput& Output = GetOwner();

	int32 CodeInput = INDEX_NONE;
	
	if (OutputIndex == 0)
	{
		CodeInput = Output.MeanFreePath.IsConnected() ? Output.MeanFreePath.Compile(Compiler) : INDEX_NONE;
	}
	else if (OutputIndex == 1)
	{
		CodeInput = Output.ScatteringDistribution.IsConnected() ? Output.ScatteringDistribution.Compile(Compiler) : INDEX_NONE;
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}


///////////////////////////Neural network nodes

UMaterialExpressionNeuralNetworkInput::UMaterialExpressionNeuralNetworkInput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

int32 UMaterialExpressionNeuralNetworkInput::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 CodeInput = INDEX_NONE;
	const bool bUseTextureAsInput = NeuralIndexType == ENeuralIndexType::NIT_TextureIndex;

	if (OutputIndex == 0)
	{
		if (Coordinates.IsConnected())
		{
			CodeInput = Coordinates.Compile(Compiler);
			if (bUseTextureAsInput)
			{
				CodeInput = Compiler->ComponentMask(CodeInput, false, true, true, true);
				CodeInput = Compiler->AppendVector(Compiler->Constant(-1.0f), CodeInput);
			}
		}
		else
		{
			int32 ViewportUV = Compiler->GetViewportUV();
			float BatchIndex = bUseTextureAsInput ? -1.0f : 0.0f;
				
			CodeInput = Compiler->AppendVector(Compiler->Constant2(BatchIndex, 0.0f), ViewportUV);
		}
	}
	else if (OutputIndex == 1)
	{
		CodeInput = Input0.IsConnected() ? Input0.Compile(Compiler) : Compiler->Constant3(0.5f, 0.5f, 0.5f);
	}
	else if (OutputIndex == 2)
	{
		CodeInput = Mask.IsConnected() ? Mask.Compile(Compiler) : Compiler->Constant(1.0f);
	}

	return Compiler->CustomOutput(this, OutputIndex, CodeInput);
}

void UMaterialExpressionNeuralNetworkInput::GetCaption(TArray<FString>& OutCaptions) const
{
	if (NeuralIndexType == ENeuralIndexType::NIT_TextureIndex)
	{
		OutCaptions.Add(TEXT("Neural Input (Texture)"));
	}
	else if (NeuralIndexType == ENeuralIndexType::NIT_BufferIndex)
	{
		OutCaptions.Add(TEXT("Neural Input (Buffer)"));
	}
}

EMaterialValueType UMaterialExpressionNeuralNetworkInput::GetInputValueType(int32 InputIndex)
{

	switch (InputIndex)
	{
	case 0:return MCT_Float4;
	case 1:return MCT_Float3;
	case 2:return MCT_Float1;
	default: checkNoEntry(); break;
	}

	return MCT_Float1;
}

int32 UMaterialExpressionNeuralNetworkInput::GetNumOutputs() const
{
	return 3;
}

FString UMaterialExpressionNeuralNetworkInput::GetFunctionName() const
{
	return TEXT("GetNeuralInput");
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionNeuralNetworkOutput
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionNeuralNetworkOutput::UMaterialExpressionNeuralNetworkOutput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
}

int32 UMaterialExpressionNeuralNetworkOutput::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	int32 ViewportUV = INDEX_NONE;

	if (Coordinates.GetTracedInput().Expression)
	{
		ViewportUV = Coordinates.Compile(Compiler);
	}

	return Compiler->NeuralOutput(ViewportUV, NeuralIndexType);
}

void UMaterialExpressionNeuralNetworkOutput::GetCaption(TArray<FString>& OutCaptions) const
{
	if (NeuralIndexType == ENeuralIndexType::NIT_TextureIndex)
	{
		OutCaptions.Add(TEXT("Neural Output (Texture)"));
	}
	else if (NeuralIndexType == ENeuralIndexType::NIT_BufferIndex)
	{
		OutCaptions.Add(TEXT("Neural Output (Buffer)"));
	}
}

EMaterialValueType UMaterialExpressionNeuralNetworkOutput::GetInputValueType(int32 InputIndex)
{
	if (NeuralIndexType == ENeuralIndexType::NIT_TextureIndex)
	{
		return MCT_Float2;
	}
	else if (NeuralIndexType == ENeuralIndexType::NIT_BufferIndex)
	{
		return MCT_Float4;
	}

	checkNoEntry();
	return MCT_Float2;
}

///////////////////////////////////////////////////////////////////////////////
// First Person Output
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionFirstPersonOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionFirstPersonOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	if (OutputIndex == 0)
	{
		CodeInput = Output.FirstPersonInterpolationAlpha.IsConnected() ? Output.FirstPersonInterpolationAlpha.Compile(Compiler) : Compiler->Constant(Output.ConstFirstPersonInterpolationAlpha);
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}
#endif // WITH_EDITOR


///////////////////////////////////////////////////////////////////////////////
// Convert
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
UMaterialExpressionConvert::UMaterialExpressionConvert(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bHidePreviewWindow = true;
	MenuCategories.Add(LOCTEXT("Convert", "Convert"));
#endif
}

void UMaterialExpressionConvert::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const bool bNeedsNodeUpdate = 
			PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConvertInputs)
		|| 	PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConvertMappings)
		|| 	PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, ConvertOutputs)
		||	PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, NodeName);

	if (bNeedsNodeUpdate)
	{
		RecreateOutputs();
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionConvert::PostEditChangeChainProperty(struct FPropertyChangedChainEvent& PropertyChangedEvent)
{
	static FProperty* ConvertInputsProperty = UMaterialExpressionConvert::StaticClass()->FindPropertyByName(
		GET_MEMBER_NAME_CHECKED(ThisClass, ConvertInputs)
	);

	static FProperty* ConvertOutputsProperty = UMaterialExpressionConvert::StaticClass()->FindPropertyByName(
		GET_MEMBER_NAME_CHECKED(ThisClass, ConvertOutputs)
	);

	const bool bNeedsNodeUpdate = 
			PropertyChangedEvent.PropertyChain.Contains(ConvertInputsProperty)
		||	PropertyChangedEvent.PropertyChain.Contains(ConvertOutputsProperty);

	if (bNeedsNodeUpdate)
	{
		RecreateOutputs();
		if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
		{
			GraphNode->ReconstructNode();
		}
	}

	Super::PostEditChangeChainProperty(PropertyChangedEvent);
}

int32 UMaterialExpressionConvert::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!ConvertOutputs.IsValidIndex(OutputIndex))
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("Invalid Output Index"));
	}

	const FMaterialExpressionConvertOutput& ConvertOutput = ConvertOutputs[OutputIndex];
	const EMaterialExpressionConvertType OutputType = ConvertOutput.Type;
	const int32 OutputComponentCount = MaterialExpressionConvertType::GetComponentCount(OutputType);

	int32 Components[4] = { INDEX_NONE, INDEX_NONE, INDEX_NONE, INDEX_NONE };

	TArray<int32> CachedCompiledInputs;
	CachedCompiledInputs.Init(INDEX_NONE, ConvertInputs.Num());

	// Determine value of any connected outputs
	for (const FMaterialExpressionConvertMapping& ConvertMapping : ConvertMappings)
	{
		const int32 CurrentOutputIndex = ConvertMapping.OutputIndex;

		// We only care about mapping relevant to this output
		if (CurrentOutputIndex != OutputIndex)
		{
			continue;
		}

		const int32 OutputComponentIndex = ConvertMapping.OutputComponentIndex;
		if (!IsValidComponentIndex(OutputComponentIndex, OutputType))
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("Invalid Mapping Output Component Index"));
		}

		const int32 InputIndex = ConvertMapping.InputIndex;
		if (!ConvertInputs.IsValidIndex(InputIndex))
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("Invalid Mapping Input Index"));
		}

		FMaterialExpressionConvertInput& ConvertInput = ConvertInputs[InputIndex];
		const int32 InputComponentIndex = ConvertMapping.InputComponentIndex;
		if (!IsValidComponentIndex(InputComponentIndex, ConvertInput.Type))
		{
			return UE::Materials::CompilerError(*this, Compiler, TEXT("Invalid Mapping Input Component Index"));
		}

		// Search CachedCompiledInputs for previously compiled value. If it isn't found, compile that expression input now
		int32& CompiledInput = CachedCompiledInputs[InputIndex];
		if (CompiledInput == INDEX_NONE)
		{
			const FLinearColor& DefaultValue = ConvertInput.DefaultValue;
			CompiledInput = ConvertInput.ExpressionInput.GetTracedInput().Expression 
				? ConvertInput.ExpressionInput.Compile(Compiler)
				: Compiler->Constant4(DefaultValue.R, DefaultValue.G, DefaultValue.B, DefaultValue.A);
		}

		// Mask out the specific value we want
		const int32 MaskedCompiledInput = Compiler->ComponentMask(
			CompiledInput, 
			InputComponentIndex == 0,	// R
			InputComponentIndex == 1,	// G
			InputComponentIndex == 2,	// B
			InputComponentIndex == 3	// A
		);

		Components[OutputComponentIndex] = MaskedCompiledInput;
	}

	// For any ComponentCompileResults that are still INDEX_NONE, set to ConvertOutput's default value
	for (int32 OutputComponentIndex = 0; OutputComponentIndex < OutputComponentCount; ++OutputComponentIndex)
	{
		int32& ComponentCompileResult = Components[OutputComponentIndex];
		// If we don't have a compile result here, default it to a that component's default value
		if (ComponentCompileResult == INDEX_NONE)
		{
			ComponentCompileResult = Compiler->Constant(ConvertOutput.DefaultValue.Component(OutputComponentIndex));
		}
	}

	// Init FinalCompileResult to first component result and then chain appends to form final vector
	int32 FinalCompileResult = Components[0];
	for (int32 AppendIndex = 1; AppendIndex < OutputComponentCount; ++AppendIndex)
	{
		FinalCompileResult = Compiler->AppendVector(
			FinalCompileResult, 
			Components[AppendIndex]
		);
	}
	return FinalCompileResult;
}

void UMaterialExpressionConvert::GetCaption(TArray<FString>& OutCaptions) const 
{
	OutCaptions.Add(NodeName);
}

void UMaterialExpressionConvert::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (ConvertInputs.IsValidIndex(InputIndex))
	{
		OutToolTip.Add(MaterialExpressionConvertType::ToText(ConvertInputs[InputIndex].Type).ToString());
	}
	else if (ConvertOutputs.IsValidIndex(OutputIndex))
	{
		OutToolTip.Add(MaterialExpressionConvertType::ToText(ConvertOutputs[OutputIndex].Type).ToString());
	}
}

int32 UMaterialExpressionConvert::CountInputs() const
{
	return ConvertInputs.Num();
}

EMaterialValueType UMaterialExpressionConvert::GetInputValueType(int32 InputIndex)
{
	if (ConvertInputs.IsValidIndex(InputIndex))
	{
		return MaterialExpressionConvertType::ToMaterialValueType(ConvertInputs[InputIndex].Type);
	}

	checkNoEntry();
	return MCT_Float;
}

FExpressionInput* UMaterialExpressionConvert::GetInput(int32 InputIndex)
{
	if (ConvertInputs.IsValidIndex(InputIndex))
	{
		return &ConvertInputs[InputIndex].ExpressionInput;
	}

	return nullptr;
}

EMaterialValueType UMaterialExpressionConvert::GetOutputValueType(int32 OutputIndex)
{
	if (ConvertOutputs.IsValidIndex(OutputIndex))
	{
		return MaterialExpressionConvertType::ToMaterialValueType(ConvertOutputs[OutputIndex].Type);
	}

	checkNoEntry();
	return MCT_Float;
}

TArray<FExpressionOutput>& UMaterialExpressionConvert::GetOutputs()
{
	RecreateOutputs();
	return Outputs;
}

bool UMaterialExpressionConvert::CanDeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex) const
{
	return true;
}

void UMaterialExpressionConvert::DeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex)
{
	switch (PinDirection)
	{
		case EEdGraphPinDirection::EGPD_Input:
		{
			if (ConvertInputs.IsValidIndex(PinIndex))
			{
				ConvertInputs.RemoveAt(PinIndex);
			}
			break;
		}
		case EEdGraphPinDirection::EGPD_Output:
		{
			if (ConvertOutputs.IsValidIndex(PinIndex))
			{
				ConvertOutputs.RemoveAt(PinIndex);
				RecreateOutputs();
			}
			break;
		}
		default: break;
	}

	// Clean up any stale ConvertMappings
	for (auto ConvertMappingIter = ConvertMappings.CreateIterator(); ConvertMappingIter; ++ConvertMappingIter)
	{
		if (!ConvertInputs.IsValidIndex(ConvertMappingIter->InputIndex) ||
			!ConvertOutputs.IsValidIndex(ConvertMappingIter->OutputIndex))
		{
			ConvertMappingIter.RemoveCurrent();
			continue;
		}
	}

	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GraphNode->ReconstructNode();
	}
}


void UMaterialExpressionConvert::RegisterAdditionalMenuActions(FGraphActionMenuBuilder& ActionMenuBuilder, const FText& CategoryName)
{
	UEdGraphPin const* FromPin = ActionMenuBuilder.FromPin;
	const EMaterialValueType FromPinType = FromPin ? GEditorMaterialGraphProvider->GetMaterialPinValueType(FromPin) : EMaterialValueType{};

	// Mirrors FMaterialEditorUtilities::HasCompatibleConnection for a preset with a single input type and a single output type
	auto CanConnectToFromPin = [FromPin, FromPinType](EMaterialValueType InputType, EMaterialValueType OutputType)
	{
		if (!FromPin)
		{
			return true;
		}
		if (FromPinType == 0)
		{
			return false;
		}
		return FromPin->Direction == EGPD_Output
			? CanConnectMaterialValueTypes(InputType, FromPinType)
			: CanConnectMaterialValueTypes(FromPinType, OutputType);
	};

	// Helper Lambda to Create a Make Node of a specified ConvertType
	auto CreateMakeNode = [this, &ActionMenuBuilder, &CategoryName, &CanConnectToFromPin](EMaterialExpressionConvertType ConvertType)
	{
		if (!CanConnectToFromPin(MCT_Float1, MaterialExpressionConvertType::ToMaterialValueType(ConvertType)))
		{
			return;
		}

		const int32 NumComponents = MaterialExpressionConvertType::GetComponentCount(ConvertType);
		const FText ActionName = FText::Format(LOCTEXT("Convert_MakeNode_Name", "Make Vector{0}"), NumComponents);
		const FText ActionTooltip = FText::Format(LOCTEXT("Convert_MakeNode_Tooltip", "Adds a Make Vector{0} Node"), NumComponents);

		IEditorMaterialGraphProvider* MaterialGraphProvider = GEditorMaterialGraphProvider;

		TDelegate<void(UMaterialExpression*)> PostCreationDelegate = TDelegate<void(UMaterialExpression*)>::CreateLambda(
			[ConvertType, NumComponents, ActionName](UMaterialExpression* NewExpression)
			{
				UMaterialExpressionConvert* NewConvertExpression = CastChecked<UMaterialExpressionConvert>(NewExpression);
				NewConvertExpression->NodeName = ActionName.ToString();

				// Initialize NumComponents Float1 Inputs
				FMaterialExpressionConvertInput Float1Input;
				Float1Input.Type = EMaterialExpressionConvertType::Scalar;
				NewConvertExpression->ConvertInputs.Init(Float1Input, NumComponents);

				// Add a single Output of our desired Convert Type
				FMaterialExpressionConvertOutput ConvertOutput;
				ConvertOutput.Type = ConvertType;
				NewConvertExpression->ConvertOutputs = { ConvertOutput };

				// Create the relevant mappings
				for (int32 MappingIndex = 0; MappingIndex < NumComponents; ++MappingIndex)
				{
					FMaterialExpressionConvertMapping NewMapping(MappingIndex, 0, 0, MappingIndex);
					NewConvertExpression->ConvertMappings.Add(NewMapping);
				}

				if (UEdGraphNode* GraphNode = NewExpression->GetPartial<FMaterialExpressionGraphData>().GraphNode)
				{
					GraphNode->ReconstructNode();
				}
			}
		);
		MaterialGraphProvider->AddMaterialNewNodeAction(ActionMenuBuilder, CategoryName, ActionName, ActionTooltip, GetKeywords(), GetClass(), MoveTemp(PostCreationDelegate));
	};

	CreateMakeNode(EMaterialExpressionConvertType::Vector2);
	CreateMakeNode(EMaterialExpressionConvertType::Vector3);
	CreateMakeNode(EMaterialExpressionConvertType::Vector4);

	// Helper Lambda to Create a Break Node of a specified ConvertType
	auto CreateBreakNode = [this, &ActionMenuBuilder, &CategoryName, &CanConnectToFromPin](EMaterialExpressionConvertType ConvertType)
	{
		if (!CanConnectToFromPin(MaterialExpressionConvertType::ToMaterialValueType(ConvertType), MCT_Float1))
		{
			return;
		}

		const int32 NumComponents = MaterialExpressionConvertType::GetComponentCount(ConvertType);
		const FText ActionName = FText::Format(LOCTEXT("Convert_BreakNode_Name", "Break Float{0}"), NumComponents);
		const FText ActionTooltip = FText::Format(LOCTEXT("Convert_BreakNode_Tooltip", "Adds a Break Float{0} Node"), NumComponents);

		IEditorMaterialGraphProvider* MaterialGraphProvider = GEditorMaterialGraphProvider;

		TDelegate<void(UMaterialExpression*)> PostCreationDelegate = TDelegate<void(UMaterialExpression*)>::CreateLambda(
			[ConvertType, NumComponents, ActionName](UMaterialExpression* NewExpression)
			{
				UMaterialExpressionConvert* NewConvertExpression = CastChecked<UMaterialExpressionConvert>(NewExpression);
				NewConvertExpression->NodeName = ActionName.ToString();

				// Add a single Input of our desired Convert Type
				FMaterialExpressionConvertInput ConvertInput;
				ConvertInput.Type = ConvertType;
				NewConvertExpression->ConvertInputs = { ConvertInput };

				// Initialize NumComponents Float1 Outputs
				FMaterialExpressionConvertOutput ScalarOutput;
				ScalarOutput.Type = EMaterialExpressionConvertType::Scalar;
				NewConvertExpression->ConvertOutputs.Init(ScalarOutput, NumComponents);

				// Create the relevant mappings
				for (int32 MappingIndex = 0; MappingIndex < NumComponents; ++MappingIndex)
				{
					FMaterialExpressionConvertMapping NewMapping(0, MappingIndex, MappingIndex, 0);
					NewConvertExpression->ConvertMappings.Add(NewMapping);
				}

				if (UEdGraphNode* GraphNode = NewExpression->GetPartial<FMaterialExpressionGraphData>().GraphNode)
				{
					GraphNode->ReconstructNode();
				}
			}
		);
		MaterialGraphProvider->AddMaterialNewNodeAction(ActionMenuBuilder, CategoryName, ActionName, ActionTooltip, GetKeywords(), GetClass(), MoveTemp(PostCreationDelegate));
	};

	CreateBreakNode(EMaterialExpressionConvertType::Vector2);
	CreateBreakNode(EMaterialExpressionConvertType::Vector3);
	CreateBreakNode(EMaterialExpressionConvertType::Vector4);
}

void UMaterialExpressionConvert::RecreateOutputs()
{
	TArray<FExpressionOutput, TInlineAllocator<8>> NewOutputs;
	NewOutputs.AddDefaulted(ConvertOutputs.Num());
	SetExpressionOutputs(Outputs, NewOutputs);
}

bool UMaterialExpressionConvert::IsValidComponentIndex(int32 InComponentIndex, EMaterialExpressionConvertType InType) const
{
	return InComponentIndex < MaterialExpressionConvertType::GetComponentCount(InType);
}


UMaterialExpressionRecordTextureStreamingInfo::UMaterialExpressionRecordTextureStreamingInfo(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Tex")));
}

FExpressionInput* UMaterialExpressionRecordTextureStreamingInfo::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return &TextureObject;
	case 1: return &Coordinates;
	}

	return nullptr;
}

EMaterialValueType UMaterialExpressionRecordTextureStreamingInfo::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return MCT_Texture2D;
	case 1: return MCT_Float2;
	}

	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionRecordTextureStreamingInfo::GetOutputValueType(int32 OutputIndex)
{
	if (TextureObject.GetTracedInput().Expression)
	{
		return TextureObject.GetTracedInput().Expression->GetOutputValueType(0);
	}
	return MCT_Texture2D;
}

void UMaterialExpressionRecordTextureStreamingInfo::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Record Texture Streaming"));
}

void UMaterialExpressionRecordTextureStreamingInfo::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(
		TEXT("Adds functionality to record the material UV scales for use by the automatic texture streaming system. If this material uses Texture ")
		TEXT("Sample nodes then this node isn't required. But if any texture sampling is done inside Custom HLSL nodes then this node should be added ")
		TEXT("so that the texture streaming system can record the UV scales of the texture being sampled."), 40, OutToolTip);
}

int32 UMaterialExpressionRecordTextureStreamingInfo::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	if (!TextureObject.GetTracedInput().Expression)	
	{
		return Compiler->Errorf(TEXT("Missing input TextureObject"));
	}
	const int32 TextureCodeIndex = TextureObject.Compile(Compiler);
	if (TextureCodeIndex == INDEX_NONE)
	{
		return INDEX_NONE;
	}

	if (!Coordinates.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing input UV Coordinates"));
	}
	const int32 CoordinatesCodeIndex = Coordinates.Compile(Compiler);

	// Streaming stat collection for texture collections and mesh paint textures are not supported.
	EMaterialValueType TextureType = Compiler->GetParameterType(TextureCodeIndex);
	if (TextureType & (MCT_TextureCollection | MCT_TextureMeshPaint))
	{
		return TextureCodeIndex;
	}

	int32 TextureReferenceIndex = INDEX_NONE;
	EMaterialSamplerType EffectiveSamplerType = SAMPLERTYPE_Color;
	TOptional<FName> EffectiveParameterName;
	if (!Compiler->GetTextureForExpression(TextureCodeIndex, TextureReferenceIndex, EffectiveSamplerType, EffectiveParameterName))
	{
		return UE::Materials::CompilerError(*this, Compiler, TEXT("TextureObject input requires a texture value"));
	}

	Compiler->TextureStreamingInfo(TextureReferenceIndex, TextureCodeIndex, CoordinatesCodeIndex);

	return TextureCodeIndex;
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// MaterialExpressionOperator
///////////////////////////////////////////////////////////////////////////////

// defined in MaterialExpressionsIR.cpp
uint32 GetMaterialExpressionOperatorArity(EMaterialExpressionOperatorKind Operator);

/** Array of Operators that allow adding inputs */
static const EMaterialExpressionOperatorKind VariableInputsExpressionOperators[] = {
	EMaterialExpressionOperatorKind::Add,
	EMaterialExpressionOperatorKind::Multiply
};

#if WITH_EDITOR
UMaterialExpressionOperator::UMaterialExpressionOperator(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	// Initialize default inputs
	for (uint32 i = 0; i < Arity; i++)
	{
		DynamicInputs.Add(FMaterialExpressionOperatorInput());
	}
}

static bool OperatorSupportsVariablePinCount(EMaterialExpressionOperatorKind InOperator)
{
	return Algo::Find(VariableInputsExpressionOperators, InOperator) != nullptr;
}

void UMaterialExpressionOperator::AddInputPin()
{
	DynamicInputs.Add(FMaterialExpressionOperatorInput());
	PreEditChange(nullptr);
	PostEditChange();
}

bool UMaterialExpressionOperator::CanDeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex) const
{
	return (uint32(DynamicInputs.Num()) > Arity);
}

void UMaterialExpressionOperator::DeletePin(EEdGraphPinDirection PinDirection, int32 PinIndex)
{
	if (DynamicInputs.IsValidIndex(PinIndex))
	{
		DynamicInputs.RemoveAt(PinIndex);
	}
	if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
	{
		GraphNode->ReconstructNode();
		GetPartial<FMaterialExpressionEditorFunctions>().RefreshNode();
	}
}

int32 UMaterialExpressionOperator::CountInputs() const
{
	return DynamicInputs.Num();
}

FExpressionInput* UMaterialExpressionOperator::GetInput(int32 InputIndex) 
{
	return (DynamicInputs.IsValidIndex(InputIndex)) ? &DynamicInputs[InputIndex].ExpressionInput : nullptr;
}

FName UMaterialExpressionOperator::GetInputName(int32 InputIndex) const
{
	// if InputIndex is 0-25, return name: A-Z
	if (InputIndex < 26)
	{
		TCHAR Letter = TCHAR('A' + InputIndex);
		return FName(*FString::Printf(TEXT("%c"), Letter));
	}
	// return name: Input N
	return FName(*FString::Printf(TEXT("Input %d"), InputIndex + 1));
}

void UMaterialExpressionOperator::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(UEnum::GetDisplayValueAsText(Operator).ToString());
}

FText UMaterialExpressionOperator::GetKeywords() const
{
	return FText::FromString(TEXT("operator"));
}

FText UMaterialExpressionOperator::GetCreationName() const
{
	return FText::FromString(TEXT("Operator"));
}

void UMaterialExpressionOperator::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	Super::PostEditChangeProperty(PropertyChangedEvent);
	UMaterialExpression::PostEditChangeProperty(PropertyChangedEvent);

	bool bNeedsUpdate = false;

	if (PropertyChangedEvent.GetPropertyName() == GET_MEMBER_NAME_CHECKED(ThisClass, DynamicInputs))
	{
		bNeedsUpdate = true;
	}	
	
	if (PropertyChangedEvent.GetPropertyName() == TEXT("Operator"))
	{
		const uint32 ArityNew = GetMaterialExpressionOperatorArity(Operator);
		const bool bAllowAddPinNew = OperatorSupportsVariablePinCount(Operator);

		// Resize if switching between fixed and flexible operators, OR if the arity change
		if (Arity != ArityNew || bAllowAddPin != bAllowAddPinNew)
		{
			// If the operator remains flexible before and after, and DynamicInputs don't need to be updated according to Arity
			// Otherwise, resize
			if (!bAllowAddPinNew || !bAllowAddPin)
			{
				DynamicInputs.SetNum(ArityNew, EAllowShrinking::Yes);
			}
			Arity = ArityNew;
			bAllowAddPin = bAllowAddPinNew;
			bNeedsUpdate = true;
		}
	}

	if (bNeedsUpdate)
	{
		GetPartial<FMaterialExpressionGraphData>().GraphNode->ReconstructNode();
	}
}

void UMaterialExpressionOperator::PostLoad()
{
	Arity = GetMaterialExpressionOperatorArity(Operator);
	UMaterialExpression::PostLoad();
}

#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionAggregate
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR
UMaterialExpressionAggregate::UMaterialExpressionAggregate(const FObjectInitializer& ObjectInitializer)
: Super(ObjectInitializer)
{
	Outputs.Empty();
	Outputs.Emplace();
}


const UMaterialAggregate* UMaterialExpressionAggregate::GetAggregate() const
{
	switch (Kind)
	{
		case EMaterialExpressionMakeAggregateKind::MaterialAttributes: return MaterialAttributesAggregate::Get();
		case EMaterialExpressionMakeAggregateKind::UserDefined: return UserAggregate;
		default: checkNoEntry(); return nullptr;
	}
}

const FMaterialAggregateAttribute* UMaterialExpressionAggregate::GetAggregateAttribute(int32 Index) const
{
	check(Index >= 0);
	if (const UMaterialAggregate* Aggregate = GetAggregate())
	{
		if (Index < Aggregate->Attributes.Num())
		{
			return &Aggregate->Attributes[Index];
		}
	}
	return nullptr;
}

static bool IsAggregateAttributeEnabled(const UMaterial* Material, const UMaterialAggregate* Aggregate, int AttributeIndex, const TArray<FName>& UsedAttributeNames)
{
	// Expressions in material functions have no material, and edits made without a graph node can reach here
	if (Aggregate == MaterialAttributesAggregate::Get() && Material)
	{
		EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex);
		if (Property <= MP_CustomizedUVs7 && Property >= MP_CustomizedUVs0 + Material->NumCustomizedUVs)
		{
			return false;
		}
	}
	if (UsedAttributeNames.Contains(Aggregate->Attributes[AttributeIndex].Name))
	{
		return false;
	}
	return true;
}

TArray<FString> UMaterialExpressionAggregate::GetPossibleAttributeNames() const
{
	TArray<FString> Values;
	if (const UMaterialAggregate* Aggregate = GetAggregate())
	{
		for (int32 i = 0; i < Aggregate->Attributes.Num(); ++i)
		{
			if (IsAggregateAttributeEnabled(Material, Aggregate, i, AttributeNames))
			{
				Values.Add(Aggregate->Attributes[i].Name.ToString());
			}
		}
	}
	return Values;
}

void UMaterialExpressionAggregate::GetCaption(TArray<FString>& OutCaptions) const
{
	const UMaterialAggregate* Aggregate = GetAggregate();
	if (Aggregate)
	{
		OutCaptions.Add(*Aggregate->GetName());
	}
	else
	{
		OutCaptions.Add(TEXT("Aggregate")); 
	}
}

FExpressionInput* UMaterialExpressionAggregate::GetInput(int32 InputIndex)
{
	check(InputIndex >= 0);
	if (InputIndex == 0)
	{
		return &PrototypeInput;
	}

	InputIndex -= 1;
	return InputIndex < Entries.Num() ? &Entries[InputIndex].Input : nullptr;
}

FName UMaterialExpressionAggregate::GetInputName(int32 InputIndex) const
{
	check(InputIndex >= 0);
	if (InputIndex == 0)
	{
		if (const UMaterialAggregate* Aggregate = GetAggregate())
		{
			return *GetAggregate()->GetName();
		}
		return NAME_None;
	}

	InputIndex -= 1;
	return InputIndex < AttributeNames.Num() ? AttributeNames[InputIndex] : NAME_None;
}

static EMaterialValueType GetPinValueType(const UMaterialExpressionAggregate* Expr, int32 PinIndex)
{
	check(PinIndex >= 0);
	if (PinIndex == 0)
	{
		return Expr->GetAggregate() == MaterialAttributesAggregate::Get() ? MCT_MaterialAttributes : MCT_Unknown;
	}

	const int32 EntryIndex = PinIndex - 1;
	if (!Expr->Entries.IsValidIndex(EntryIndex))
	{
		return MCT_Unknown;
	}

	// Pins follow the selected attributes, not the aggregate's attribute order. The index is negative when the name is no longer in the aggregate.
	const int32 AttributeIndex = Expr->Entries[EntryIndex].AttributeIndex;
	if (AttributeIndex < 0)
	{
		return MCT_Unknown;
	}

	if (const FMaterialAggregateAttribute* Attribute = Expr->GetAggregateAttribute(AttributeIndex))
	{
		return UE::MaterialAggregate::ToMaterialValueType(*Attribute);
	}
	return MCT_Unknown;
}

EMaterialValueType UMaterialExpressionAggregate::GetInputValueType(int32 InputIndex)
{
	return GetPinValueType(this, InputIndex);
}

EMaterialValueType UMaterialExpressionAggregate::GetOutputValueType(int32 OutputIndex)
{
	return GetPinValueType(this, OutputIndex);
}

bool UMaterialExpressionAggregate::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return GetOutputValueType(OutputIndex) == MCT_MaterialAttributes;
}

void UMaterialExpressionAggregate::PreEditChange(FProperty* PropertyAboutToChange)
{
	PreEditData.Aggregate = GetAggregate();
	PreEditData.AttributeNames = AttributeNames;
	PreEditData.Entries = Entries;

	// Records this node for undo, along with the expressions reading it that PostEditChangeProperty updates
	Super::PreEditChange(PropertyAboutToChange);
}

static FName PickAvailableAttribute(const UMaterial* Material, const UMaterialAggregate* Aggregate, const TArray<FName>& AttributeNames)
{
	if (Aggregate)
	{
		for (int i = 0; i < Aggregate->Attributes.Num(); ++i)
		{
			if (IsAggregateAttributeEnabled(Material, Aggregate, i, AttributeNames))
			{
				return Aggregate->Attributes[i].Name;
			}
		}
	}
	return {};
}
void UMaterialExpressionAggregate::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
    // Entries and outputs must stay in sync with AttributeNames even without a graph node, e.g. when a script edits a material that isn't open in the material editor
    const FName MemberPropertyName = PropertyChangedEvent.GetMemberPropertyName();
    if (MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, Kind) &&
        MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, UserAggregate) &&
        MemberPropertyName != GET_MEMBER_NAME_CHECKED(UMaterialExpressionAggregate, AttributeNames))
    {
        Super::PostEditChangeProperty(PropertyChangedEvent);
        return;
    }

    // Assets saved after script edits made without a graph node can have entries and outputs out of sync
    if (Entries.Num() != PreEditData.AttributeNames.Num() || Outputs.Num() != PreEditData.AttributeNames.Num() + 1)
    {
        Entries.SetNum(PreEditData.AttributeNames.Num());
        Outputs.SetNum(PreEditData.AttributeNames.Num() + 1);
        if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
        {
            GraphNode->ReconstructNode();
        }
    }

    const UMaterialAggregate* Aggregate = GetAggregate();

    // If the underlying aggregate asset changed, reset all attribute selections
    if (PreEditData.Aggregate != Aggregate)
    {
        AttributeNames.Empty();
    }

    // Entries added from the details panel are empty, so pick an attribute for them. Drop attributes the aggregate doesn't have, e.g. set by a script.
    for (int32 i = 0; i < AttributeNames.Num(); )
    {
        if (AttributeNames[i] == NAME_None)
        {
            AttributeNames[i] = PickAvailableAttribute(Material, Aggregate, AttributeNames);
        }
        if (!Aggregate || UE::MaterialAggregate::FindAttributeIndexByName(*Aggregate, AttributeNames[i]) == INDEX_NONE)
        {
            AttributeNames.RemoveAt(i);
            continue;
        }
        ++i;
    }
    RemoveAddedRepeatedAttributes(this, AttributeNames, PreEditData.AttributeNames);

    // Pins follow their attribute, so connections stay on the same attribute when scripts add, remove or reorder several attributes at once
    if (PreEditData.Aggregate != Aggregate || AttributeNames != PreEditData.AttributeNames)
    {
        const int32 EditedAttributeIndex = PropertyChangedEvent.GetArrayIndex(PropertyChangedEvent.MemberProperty);
        TArray<int32> NewToOldPin;
        TArray<int32> OldToNewPin;
        MatchAttributePins(AttributeNames, PreEditData.AttributeNames, EditedAttributeIndex, NewToOldPin, OldToNewPin);

        RemapPinItems(Entries, NewToOldPin, 1);
        RemapPinItems(Outputs, NewToOldPin, 0);
        RemapInputsReadingOutputs(this, OldToNewPin);

        if (UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode)
        {
            RemapGraphPins(GraphNode, OldToNewPin, EGPD_Input);
            RemapGraphPins(GraphNode, OldToNewPin, EGPD_Output);
            GraphNode->ReconstructNode();
        }
    }

    // Update each entry’s index to match the aggregate’s attribute ordering. Without an aggregate, AttributeNames is empty.
    if (Aggregate)
    {
        for (int i = 0; i < AttributeNames.Num(); ++i)
        {
            Entries[i].AttributeIndex = UE::MaterialAggregate::FindAttributeIndexByName(*Aggregate, AttributeNames[i]);
        }
    }

    Super::PostEditChangeProperty(PropertyChangedEvent);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTemporalResponsivenessOutput
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionTemporalResponsivenessOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTemporalResponsivenessOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	if (OutputIndex == 0)
	{
		CodeInput = Output.Input.IsConnected() ? Output.Input.Compile(Compiler) : INDEX_NONE;
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionOutlineLerp
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionOutlineLerpTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionOutlineLerp& Expression = GetOwner();
	FString Error;
	if (!Expression.ValidatePlacement(Error))
	{
		return Compiler->Errorf(TEXT("%s"), *Error);
	}
	if (!Expression.SceneColor.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Outline Lerp input Scene Color"));
	}
	if (!Expression.Outline.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Outline Lerp input Outline"));
	}

	const int32 Zero = Compiler->Constant(0.0f);
	const int32 One = Compiler->Constant(1.0f);
	const int32 Epsilon = Compiler->Constant(0.001f);

	const int32 S = Compiler->ForceCast(Expression.SceneColor.Compile(Compiler), MCT_Float3, MFCF_ExactMatch | MFCF_ReplicateValue);
	const int32 M = Compiler->Saturate(Compiler->ForceCast(Expression.Outline.Compile(Compiler), MCT_Float1, MFCF_ExactMatch));

	const int32 LuminanceFactorsUniform = Compiler->VectorParameter(Expression.GetLuminanceFactorsParameterName(), Expression.LuminanceFactors);
	const int32 LuminanceFactorsParameter = Compiler->ComponentMask(LuminanceFactorsUniform, true, true, true, false);
	const int32 DesaturationFractionParameter = Compiler->ScalarParameter(Expression.GetDesaturationFractionParameterName(), Expression.DesaturationFraction);
	const int32 LineScaleMaxParameter = Compiler->Max(Compiler->ScalarParameter(Expression.GetLineScaleMaxParameterName(), Expression.LineScaleMax), Epsilon);
	const int32 FocusFadeRadiusParameter = Compiler->ScalarParameter(Expression.GetFocusFadeRadiusParameterName(), Expression.FocusFadeRadius);

	const int32 LineScaleInput = Expression.LineScale.GetTracedInput().Expression
		? Compiler->ForceCast(Expression.LineScale.Compile(Compiler), MCT_Float1, MFCF_ExactMatch)
		: Compiler->Constant(Expression.ConstLineScale);
	const int32 K = Compiler->Clamp(LineScaleInput, Zero, LineScaleMaxParameter);

	const int32 Gray = Compiler->Dot(S, LuminanceFactorsParameter);
	const int32 B = Compiler->Mul(K, Compiler->Lerp(S, Gray, DesaturationFractionParameter));
	const int32 Full = Compiler->Max(Compiler->Lerp(B, S, M), Zero);

	if (Compiler->GetTopCustomOutput() != &Expression)
	{
		return Full;
	}

	const int32 SceneDepthCode = Compiler->SceneDepth(INDEX_NONE, INDEX_NONE, false);
	const int32 CocRadius = Compiler->Abs(Compiler->DepthOfFieldFunction(SceneDepthCode, TDOF_CircleOfConfusionRadius));
	const int32 Unfocused = Compiler->Saturate(Compiler->Div(CocRadius, Compiler->Max(FocusFadeRadiusParameter, Epsilon)));
	const int32 Sharp = Compiler->If(FocusFadeRadiusParameter, Zero, Compiler->Sub(One, Unfocused), One, One, Zero);

	// The line goes through the upscaler's outline path unless Bypass is set; the focus fade only scales the baked color.
	const int32 PathShare = Expression.Bypass.GetTracedInput().Expression
		? Compiler->If(Compiler->ForceCast(Expression.Bypass.Compile(Compiler), MCT_Float1, MFCF_ExactMatch), Compiler->Constant(0.5f), Zero, Zero, One, Zero)
		: One;
	const int32 LineShare = Compiler->Mul(PathShare, Compiler->Sub(One, M));

	int32 Code = INDEX_NONE;
	if (OutputIndex == 0)
	{
		Code = Compiler->Max(Compiler->Lerp(S, Full, Compiler->Sub(One, Compiler->Mul(Sharp, PathShare))), Zero);
	}
	else if (OutputIndex == 1)
	{
		Code = Compiler->Sub(One, LineShare);
	}
	else if (OutputIndex == 2)
	{
		Code = Compiler->Saturate(Compiler->Mul(LineShare, Compiler->Div(K, LineScaleMaxParameter)));
	}
	else if (OutputIndex == 3)
	{
		Code = Expression.Responsive.GetTracedInput().Expression
			? Compiler->Saturate(Compiler->ForceCast(Expression.Responsive.Compile(Compiler), MCT_Float1, MFCF_ExactMatch))
			: Zero;
	}
	return Compiler->CustomOutput(&Expression, OutputIndex, Code);
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionMotionVectorWorldOffsetOutput
///////////////////////////////////////////////////////////////////////////////

int32 FMaterialExpressionMotionVectorWorldOffsetOutputTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionMotionVectorWorldOffsetOutput& Output = GetOwner();
	int32 CodeInput = INDEX_NONE;

	if (OutputIndex == 0)
	{
		CodeInput = Output.Input.IsConnected() ? Output.Input.Compile(Compiler) : INDEX_NONE;
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}
#endif // WITH_EDITOR

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionTranslucentShadowBlurRadius
///////////////////////////////////////////////////////////////////////////////

#if WITH_EDITOR

int32 FMaterialExpressionTranslucentShadowBlurRadiusTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionTranslucentShadowBlurRadius& Output = GetOwner();
	int32 CodeInput = Compiler->Constant(0.0f);

	if (!IsMobilePlatform(Compiler->GetShaderPlatform()))
	{
		// Do not compile the input on mobile for some node that may not be supported, e.g. DistanceToNearestSurface.
		if (OutputIndex == 0 && Output.Radius.IsConnected())
		{
			CodeInput = Compiler->ValidCast(Output.Radius.Compile(Compiler), MCT_Float1);
			Compiler->SetTranslucentShadowBlur(Output.bEnableForDirectionalLight, Output.bEnableForLocalLights);
		}
	}

	return Compiler->CustomOutput(&Output, OutputIndex, CodeInput);
}

#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
