// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialCompatibility.h"

#if WITH_EDITOR

#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionAbsorptionMediumMaterialOutput.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionThinTranslucentMaterialOutput.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIRUserData.h"
#include "MIR/MIRValues.h"
#include "Misc/AsciiSet.h"
#include "RenderUtils.h"
#include "RHIShaderFormatDefinitions.inl"
#include "SubstrateDefinitions.h"

// FMaterialResource::IsTranslucencyAfterDOFEnabled
static bool IsTranslucencyAfterDOFEnabled(UMaterial* Material)
{
	return Material->TranslucencyPass == MTP_AfterDOF
		&& !Material->IsUIMaterial()
		&& !Material->IsDeferredDecal();
}

// FMaterialResource::IsTranslucencyAfterMotionBlurEnabled
static bool IsTranslucencyAfterMotionBlurEnabled(UMaterial* Material)
{
	return Material->TranslucencyPass == MTP_AfterMotionBlur
		&& !Material->IsUIMaterial()
		&& !Material->IsDeferredDecal();
}

namespace MaterialTranslation
{

// Compatibility mode: the primitive values that a static switch yielding MaterialAttributes passed through from its
// active branch.
struct FStaticSwitchPrimitives
{
	TSet<const MIR::FValue*> Values;
};

void RecordStaticSwitchPrimitive(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	Em.BuildUserData().GetOrSetNew<FStaticSwitchPrimitives>().Values.Add(Value);
}

MIR::FValueRef MakeStaticSwitchPrimitiveMaterialAttributes(FMaterialEmitter& Em, MIR::FValueRef Value)
{
	const FStaticSwitchPrimitives* StaticSwitchPrimitives = Em.BuildUserData().Get<FStaticSwitchPrimitives>();
	if (!StaticSwitchPrimitives || !Value)
	{
		return {};
	}

	MIR::FValue* RecordedValue = Value;
	while (const MIR::FPrecisionCast* PrecisionCast = MIR::As<MIR::FPrecisionCast>(RecordedValue))
	{
		RecordedValue = PrecisionCast->Arg;
	}
	if (!StaticSwitchPrimitives->Values.Contains(RecordedValue))
	{
		return {};
	}

	const MIR::FAttributeAssignment BaseColorAssignment = { *FMaterialAttributeDefinitions::GetAttributeName(MP_BaseColor), Value };
	return Em.Aggregate(Em.GetMaterialAttributesAggregate(), {}, MakeArrayView(&BaseColorAssignment, 1));
}

void ApplyStaticSwitchPrimitive(FMaterialEmitter& Em, MIR::FValueRef& InOutValue)
{
	if (!Em.IsCompatibilityMode())
	{
		return;
	}
	if (const MIR::FValueRef StaticSwitchValue = MakeStaticSwitchPrimitiveMaterialAttributes(Em, InOutValue))
	{
		InOutValue = InOutValue.To(StaticSwitchValue);
	}
}

bool IsFloatPowerOfTwo(float InValue)
{
	return ((*reinterpret_cast<int*>(&InValue)) & 0x007FFFFF) == 0; // zero mantisse
}

FString GenerateUserSceneTextureRemapHLSLDefines(const FMaterialCompilationOutput& CompilationOutput)
{
	if (CompilationOutput.UserSceneTextureInputs.IsEmpty())
	{
		return TEXT("");
	}

	FString UserSceneTextureEnumRemap;
	FString UserSceneTextureNameRemap;
	int32 PostProcessIndex = 0;
	for (int32 UserIndex = 0; UserIndex < CompilationOutput.UserSceneTextureInputs.Num();)
	{
		if (PostProcessIndex >= (int32)UE::Materials::MaxPostProcessMaterialInputs)
		{
			// If we run out of slots, go ahead and generate something that will still compile -- this should be detected and fail earlier.
			UserSceneTextureEnumRemap.Appendf(TEXT("#define PPI_UserSceneTexture%d -1\n"), UserIndex);
			UserIndex++;
		}
		else if (CompilationOutput.IsSceneTextureUsed((ESceneTextureId)(PPI_PostProcessInput0 + PostProcessIndex)))
		{
			// This slot is used by a SceneTexture node somewhere else in the material, skip over it
			PostProcessIndex++;
		}
		else
		{
			UserSceneTextureEnumRemap.Appendf(TEXT("#define PPI_UserSceneTexture%d PPI_PostProcessInput%d\n"), UserIndex, PostProcessIndex);

			// If the name is a token, add another define including the name.  This allows custom HLSL to easily reference a named input,
			// without worrying about the remapping of the name.
			constexpr FAsciiSet TokenStartChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_";
			constexpr FAsciiSet TokenContinueChars = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";

			FString UserInputName = CompilationOutput.UserSceneTextureInputs[UserIndex].ToString();
			if (TokenStartChars.Test(UserInputName[0]) && FAsciiSet::HasOnly(UserInputName, TokenContinueChars))
			{
				UserSceneTextureNameRemap.Appendf(TEXT("#define PPIUser_%s PPI_PostProcessInput%d\n"), *UserInputName, PostProcessIndex);
			}

			UserIndex++;
			PostProcessIndex++;
		}
	}

	return UserSceneTextureEnumRemap + TEXT("\n") + UserSceneTextureNameRemap;
}

void FinalCompileValidation(
	UMaterial* Material,
	const FMaterialCompilationOutput& MaterialCompilationOutput,
	FMaterialShadingModelField MaterialShadingModels,
	EBlendMode BlendMode,
	ETranslucencyLightingMode TranslucencyLightingMode,
	bool bHasFrontMaterialExpr,
	EShaderPlatform Platform,
	TArray<FString>& OutErrors)
{
	const bool bSubstrateEnabled = Substrate::IsSubstrateEnabled();
	const bool bSubstrateHiddenConversionEnabled = Substrate::IsHiddenMaterialAssetConversionEnabled();
	const bool bSubstrateFrontMaterialPluggedIn = bHasFrontMaterialExpr;
	const EMaterialDomain Domain = Material->MaterialDomain;
	const FMaterialBuildData& BuildData = Material->GetPartial<FMaterialBuildData>();

	// If Substrate is enabled or if this is a Substrate material cooked/used in non-Substrate mode,
	// we disable this warning as Substrate supports 'colored transmittance only' mode (i.e, modulate).
	if (!bSubstrateEnabled && !bHasFrontMaterialExpr && IsModulateBlendMode(BlendMode) && MaterialShadingModels.IsLit() && !Material->IsDeferredDecal())
	{
		OutErrors.Add(TEXT("Dynamically lit translucency is not supported for BLEND_Modulate materials."));
	}

	if (Domain == MD_Surface)
	{
		if (IsModulateBlendMode(BlendMode) && IsTranslucencyAfterDOFEnabled(Material) && !(RHISupportsDualSourceBlending(Platform) || IsMobilePlatform(Platform)))
		{
			OutErrors.Add(TEXT("Translucency after DOF with BLEND_Modulate is only allowed on mobile platforms or desktop platforms that support dual-blending. Consider using BLEND_Translucent with black emissive"));
		}
	}

	if (MaterialCompilationOutput.RequiresSceneColorCopy())
	{
		if (Domain != MD_Surface)
		{
			OutErrors.Add(TEXT("Only 'surface' material domain can use the scene color node."));
		}
		else if (!IsTranslucentBlendMode(BlendMode))
		{
			OutErrors.Add(TEXT("Only translucent materials can use the scene color node."));
		}
	}

	if (IsAlphaHoldoutBlendMode(BlendMode) && !Material->IsPostProcessMaterial())
	{
		if (!MaterialShadingModels.IsUnlit())
		{
			OutErrors.Add(TEXT("Alpha Holdout blend mode must use unlit shading model."));
		}

		const int32 FnMainVersion = Material->GetLinkerCustomVersion(FFortniteMainBranchObjectVersion::GUID);

		// Note: As a retroactive fix for content failing to cook, we use the closest fn main version change to constrain the error only to recently created materials.
		if (FnMainVersion > FFortniteMainBranchObjectVersion::LandscapeTargetLayersInLandscapeActor)
		{
			if (IsTranslucencyAfterDOFEnabled(Material) || IsTranslucencyAfterMotionBlurEnabled(Material))
			{
				// We must write into the alpha channel of the SceneColor now for later translucents rendered after DOF to be able to be affected by the alpha.
				OutErrors.Add(TEXT("Alpha Holdout blend mode must use BeforeDOF under Translucency / Advanced / Translucency Pass."));
			}
		}
	}

	if (Domain == MD_Volume && BlendMode != BLEND_Additive)
	{
		OutErrors.Add(TEXT("Volume materials must use an Additive blend mode."));
	}
	if (Domain == MD_Volume && Material->GetUsageByFlag(MATUSAGE_SkeletalMesh))
	{
		OutErrors.Add(TEXT("Volume materials are not compatible with skinned meshes: they are voxelised as boxes anyway. Please disable UsedWithSkeletalMesh on the material."));
	}

	if (Domain == MD_LightFunction && !IsOpaqueBlendMode(BlendMode))
	{
		OutErrors.Add(TEXT("Light function materials must be opaque."));
	}

	if (Domain == MD_LightFunction && MaterialShadingModels.IsLit())
	{
		OutErrors.Add(TEXT("Light function materials must use unlit."));
	}

	if (Domain == MD_PostProcess && MaterialShadingModels.IsLit())
	{
		OutErrors.Add(TEXT("Post process materials must use unlit."));
	}

	if (Material->bAllowNegativeEmissiveColor && MaterialShadingModels.IsLit())
	{
		OutErrors.Add(TEXT("Only unlit materials can output negative emissive color."));
	}

	if (Material->bIsSky && (!MaterialShadingModels.IsUnlit() || !(IsOpaqueOrMaskedBlendMode(BlendMode))))
	{
		OutErrors.Add(TEXT("Sky materials must be opaque or masked, and unlit. They are expected to completely replace the background."));
	}

	if (MaterialShadingModels.HasShadingModel(MSM_SingleLayerWater))
	{
		if (!IsOpaqueOrMaskedBlendMode(BlendMode))
		{
			OutErrors.Add(TEXT("SingleLayerWater materials must be opaque or masked."));
		}
		if (!MaterialShadingModels.HasOnlyShadingModel(MSM_SingleLayerWater))
		{
			OutErrors.Add(TEXT("SingleLayerWater materials cannot be combined with other shading models.")); // Simply untested for now
		}

		if (!BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionSingleLayerWaterMaterialOutput>()
			&& (!bSubstrateEnabled || (bSubstrateHiddenConversionEnabled && !bSubstrateFrontMaterialPluggedIn))
			)
		{
			OutErrors.Add(TEXT("SingleLayerWater materials requires the use of SingleLayerWaterMaterial output node."));
		}
	}

	if (MaterialShadingModels.HasShadingModel(MSM_ThinTranslucent))
	{
		if (!IsTranslucentOnlyBlendMode(BlendMode))
		{
			OutErrors.Add(TEXT("ThinTranslucent materials must be translucent."));
		}

		if (TranslucencyLightingMode != ETranslucencyLightingMode::TLM_SurfacePerPixelLighting)
		{
			OutErrors.Add(TEXT("ThinTranslucent materials must use Surface Per Pixel Lighting (Translucency->LightingMode=Surface ForwardShading).\n"));
		}
		if (!MaterialShadingModels.HasOnlyShadingModel(MSM_ThinTranslucent))
		{
			OutErrors.Add(TEXT("ThinTranslucent materials cannot be combined with other shading models.")); // Simply untested for now
		}
		if (!BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionThinTranslucentMaterialOutput>())
		{
			OutErrors.Add(TEXT("ThinTranslucent materials requires the use of ThinTranslucentMaterial output node."));
		}
		if (IsTranslucencyAfterMotionBlurEnabled(Material))
		{
			// We don't currently have a separate translucency modulation pass for After Motion Blur
			OutErrors.Add(TEXT("ThinTranslucent materials are not currently supported in the \"After Motion Blur\" translucency pass."));
		}
	}

	if (BuildData.HasAnyExpressionsInMaterialAndFunctionsOfType<UMaterialExpressionAbsorptionMediumMaterialOutput>())
	{
		// User placed an AbsorptionMedium node, make sure default lit is being used
		if (!MaterialShadingModels.HasShadingModel(MSM_DefaultLit))
		{
			OutErrors.Add(TEXT("AbsorptionMedium custom output requires Default Lit shading model."));
		}
		if (Material->RefractionMethod != RM_IndexOfRefraction && Material->RefractionMethod != RM_IndexOfRefractionFromF0)
		{
			OutErrors.Add(TEXT("AbsorptionMedium custom output requires \"Index of Refraction\" as the \"Refraction Mode\"."));
		}
	}

	if (Domain == MD_DeferredDecal && !(IsTranslucentOnlyBlendMode(BlendMode) || BlendMode == BLEND_AlphaComposite || IsModulateBlendMode(BlendMode)))
	{
		// We could make the change for the user but it would be confusing when going to DeferredDecal and back
		// or we would have to pay a performance cost to make the change more transparently.
		// The change saves performance as with translucency we don't need to test for MeshDecals in all opaque rendering passes
		const TCHAR* AllowedBlendModes = bSubstrateEnabled ?
			TEXT("TranslucentGreyTransmittance, TranslucentColorTransmittance, AlphaComposite (Premultiplied Alpha), or ColoredTransmittanceOnly.") :
			TEXT("Translucent, AlphaComposite(Premultiplied Alpha), or Modulate.");

		OutErrors.Add(FString::Printf(TEXT("Material using the DeferredDecal domain can only use the Blend Modes %s"), AllowedBlendModes));
	}

	const int32 NumPostProcessInputs = MaterialCompilationOutput.GetNumPostProcessInputsUsed();
	const int32 MaxPostProcessInputs = (int32)UE::Materials::MaxPostProcessMaterialInputs;
	if (NumPostProcessInputs > MaxPostProcessInputs)
	{
		OutErrors.Add(FString::Printf(TEXT("Maximum Scene Texture post process inputs exceeded (%d > %d), between SceneTexture nodes with PostProcessInputs or UserSceneTexture nodes."), NumPostProcessInputs, MaxPostProcessInputs));
	}

	if (IsModulateBlendMode(BlendMode) && IsTranslucencyAfterMotionBlurEnabled(Material))
	{
		// We don't currently have a separate translucency modulation pass for After Motion Blur
		OutErrors.Add(TEXT("Blend Mode \"Modulate\" materials are not currently supported in the \"After Motion Blur\" translucency pass."));
	}
}

bool IsDevelopmentFeatureEnabled(const FName& FeatureName, EShaderPlatform Platform, UMaterial* Material)
{
	if (FeatureName == NAME_SelectionColor)
	{
		// This is an editor-only feature (see FDefaultMaterialInstance::GetVectorValue).

		// Determine if we're sure the editor will never run using the target shader platform.
		// The list below may not be comprehensive enough, but it definitely includes platforms which won't use selection color for sure.
		const bool bEditorMayUseTargetShaderPlatform = IsPCPlatform(Platform);
		static const auto CVar = IConsoleManager::Get().FindTConsoleVariableDataInt(TEXT("r.CompileShadersForDevelopment"));
		const bool bCompileShadersForDevelopment = (CVar && CVar->GetValueOnAnyThread() != 0);

		return
			// Does the material explicitly forbid development features?
			Material->bAllowDevelopmentShaderCompile
			// Can the editor run using the current shader platform?
			&& bEditorMayUseTargetShaderPlatform
			// Are shader development features globally disabled?
			&& bCompileShadersForDevelopment;
	}

	return true;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
