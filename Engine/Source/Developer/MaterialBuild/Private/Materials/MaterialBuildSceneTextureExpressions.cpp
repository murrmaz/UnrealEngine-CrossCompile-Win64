// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialExpressionDBufferTexture.h"
#include "Materials/MaterialExpressionOutlineLerp.h"
#include "Materials/MaterialExpressionPathTracingBufferTexture.h"

#if WITH_EDITOR
#include "ColorManagement/ColorSpace.h"
#include "HAL/IConsoleManager.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionDepthOfFieldFunction.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "MIR/MIREmitter.h"

using FValueRef = MIR::FValueRef;

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionDBufferTexture
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionDBufferTexture::UMaterialExpressionDBufferTexture(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
#endif

#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("A"), 1, 0, 0, 0, 1));
#endif
}

void UMaterialExpressionDBufferTexture::GetCaption(TArray<FString>& OutCaptions) const
{
	UEnum* Enum = StaticEnum<EDBufferTextureId>();
	check(Enum);

	FString Name = Enum->GetDisplayNameTextByValue(DBufferTextureId).ToString();
	OutCaptions.Add(Name);
}

void UMaterialExpressionDBufferTexture::Build(FMaterialEmitter& Em)
{
	Em.OutputsWithComponentMask(MaterialTranslation::EmitDBufferTextureSample(Em, DBufferTextureId, Em.TryInput(&Coordinates)));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionPathTracingBufferTexture
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionPathTracingBufferTexture::UMaterialExpressionPathTracingBufferTexture(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bShowOutputNameOnPin = true;
#endif

#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGBA"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("A"), 1, 0, 0, 0, 1));
#endif
}

void UMaterialExpressionPathTracingBufferTexture::GetCaption(TArray<FString>& OutCaptions) const
{
	UEnum* Enum = StaticEnum<EPathTracingBufferTextureId>();
	check(Enum);

	FString Name = Enum->GetDisplayNameTextByValue(PathTracingBufferTextureId).ToString();
	OutCaptions.Add(Name);
}

void UMaterialExpressionPathTracingBufferTexture::Build(FMaterialEmitter& Em)
{
	Em.OutputsWithComponentMask(MaterialTranslation::EmitPathTracingBufferTextureSample(Em, PathTracingBufferTextureId, Em.TryInput(&Coordinates)));
}

UMaterialExpressionOutlineLerp::UMaterialExpressionOutlineLerp(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	static const auto CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.LegacyLuminanceFactors"));
	if (CVar && CVar->GetInt() != 0)
	{
		LuminanceFactors = FLinearColor(0.3f, 0.59f, 0.11f, 0.0f);
	}
	else
	{
		LuminanceFactors = UE::Color::FColorSpace::GetWorking().GetLuminanceFactors();
	}
}

bool UMaterialExpressionOutlineLerp::ValidatePlacement(FString& OutError) const
{
	const UMaterial* OwnerMaterial = GetTypedOuter<UMaterial>();
	if (!OwnerMaterial)
	{
		OutError = TEXT("Outline Lerp must be placed in a post process material graph, not in a material function.");
		return false;
	}
	if (OwnerMaterial->MaterialDomain != MD_PostProcess)
	{
		OutError = TEXT("Outline Lerp is only supported in post process materials.");
		return false;
	}
	for (const TObjectPtr<UMaterialExpression>& Expression : OwnerMaterial->GetPartial<FMaterialBuildData>().GetExpressions())
	{
		if (Expression && Expression != this && Expression->IsA<UMaterialExpressionOutlineLerp>())
		{
			OutError = TEXT("A material can contain only one Outline Lerp node: both translators register one 'OutlineLerpOutput' custom output per material.");
			return false;
		}
	}
	const UMaterialEditorOnlyData* EditorOnly = OwnerMaterial->GetEditorOnlyData();
	if (!EditorOnly)
	{
		return true;
	}
	if (OwnerMaterial->bUseMaterialAttributes)
	{
		const UMaterialExpressionMakeMaterialAttributes* MakeAttributes = Cast<UMaterialExpressionMakeMaterialAttributes>(EditorOnly->MaterialAttributes.GetTracedInput().Expression);
		if (!MakeAttributes || MakeAttributes->EmissiveColor.GetTracedInput().Expression != this)
		{
			OutError = TEXT("With Material Attributes, Outline Lerp must be connected directly to the Emissive Color input of the Make Material Attributes node that drives the material.");
			return false;
		}
		return true;
	}
	if (EditorOnly->EmissiveColor.GetTracedInput().Expression != this)
	{
		OutError = TEXT("Outline Lerp must be connected directly to Emissive Color. Nodes between Outline Lerp and Emissive Color would be ignored when the outline is accumulated by the upscaler; move them before the Scene Color input.");
		return false;
	}
	return true;
}

void UMaterialExpressionOutlineLerp::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Outline Lerp"));
}

void UMaterialExpressionOutlineLerp::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	const TPair<FName, FMaterialParameterValue> OutlineLerpParameters[] = {
		{ GetLuminanceFactorsParameterName(), FMaterialParameterValue(LuminanceFactors) },
		{ GetDesaturationFractionParameterName(), FMaterialParameterValue(DesaturationFraction) },
		{ GetLineScaleMaxParameterName(), FMaterialParameterValue(LineScaleMax) },
		{ GetFocusFadeRadiusParameterName(), FMaterialParameterValue(FocusFadeRadius) },
	};
	for (int32 Index = 0; Index < int32(UE_ARRAY_COUNT(OutlineLerpParameters)); Index++)
	{
		FMaterialParameterMetadata OutlineLerpMeta;
		OutlineLerpMeta.Value = OutlineLerpParameters[Index].Value;
		OutlineLerpMeta.Group = TEXT("Outline Lerp");
		OutlineLerpMeta.ExpressionGuid = MaterialExpressionGuid;
		OutlineLerpMeta.ExpressionGuid.D += Index;
		Analysis.AddParameter(FMaterialParameterInfo(OutlineLerpParameters[Index].Key, Analysis.GetAssociation(), Analysis.GetParameterIndex()), OutlineLerpMeta, *this);
	}
}

void UMaterialExpressionOutlineLerp::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Blends the scene color with its outline-tinted version: Max(lerp(Line Scale * Desaturate(Scene Color), Scene Color, Outline), 0). With a temporal upscaler that supports it (TSR), the outline is accumulated separately from the color and recombined after upscaling, removing line flicker. Replaces Lerp + Max; must drive Emissive Color directly."), 40, OutToolTip);
}

EMaterialValueType UMaterialExpressionOutlineLerp::GetInputValueType(int32 InputIndex)
{
	return InputIndex == 0 ? MCT_Float3 : MCT_Float1;
}

EMaterialValueType UMaterialExpressionOutlineLerp::GetOutputValueType(int32 OutputIndex)
{
	return OutputIndex == 0 ? MCT_Float3 : MCT_Float1;
}

void UMaterialExpressionOutlineLerp::Build(FMaterialEmitter& Em)
{
	FString Error;
	if (!ValidatePlacement(Error))
	{
		Em.Output(0, Em.Error(Error));
		return;
	}

	const FValueRef Zero = Em.ConstantFloat(0.0f);
	const FValueRef One = Em.ConstantFloat(1.0f);
	const FValueRef Epsilon = Em.ConstantFloat(0.001f);

	const FValueRef S = Em.CastToFloat(Em.Input(&SceneColor), 3);
	const FValueRef M = Em.Saturate(Em.CastToFloat(Em.Input(&Outline), 1));

	const UE::Math::TVector4<float> LuminanceFactorsDefault(LuminanceFactors.R, LuminanceFactors.G, LuminanceFactors.B, LuminanceFactors.A);
	const FValueRef LuminanceFactorsUniform = Em.NamedPrimitiveUniform(GetLuminanceFactorsParameterName(), Em.ConstantFloat4(LuminanceFactorsDefault));
	const FValueRef LuminanceFactorsParameter = Em.Swizzle(LuminanceFactorsUniform, MIR::FSwizzleMask::XYZ());
	const FValueRef DesaturationFractionParameter = Em.NamedPrimitiveUniform(GetDesaturationFractionParameterName(), Em.ConstantFloat(DesaturationFraction));
	const FValueRef LineScaleMaxParameter = Em.Max(Em.NamedPrimitiveUniform(GetLineScaleMaxParameterName(), Em.ConstantFloat(LineScaleMax)), Epsilon);
	const FValueRef FocusFadeRadiusParameter = Em.NamedPrimitiveUniform(GetFocusFadeRadiusParameterName(), Em.ConstantFloat(FocusFadeRadius));

	const FValueRef LineScaleInput = Em.CastToFloat(Em.InputDefaultFloat(&LineScale, ConstLineScale), 1);
	const FValueRef K = Em.Max(Em.Min(LineScaleInput, LineScaleMaxParameter), Zero);

	const FValueRef Gray = Em.Dot(S, LuminanceFactorsParameter);
	const FValueRef B = Em.Multiply(K, Em.Lerp(S, Gray, DesaturationFractionParameter));
	const FValueRef Full = Em.Max(Em.Lerp(B, S, M), Zero);

	const FValueRef Depth = MaterialTranslation::EmitSceneDepthSample(Em, {}, false);
	const FValueRef CocRadius = Em.Builtin(GetDefault<UMaterialExpressionDepthOfFieldFunction>()->ExternalCodeIdentifiers[0],
		{ Depth, Em.ConstantInt((MIR::TInteger)TDOF_CircleOfConfusionRadius) });
	const FValueRef Unfocused = Em.Saturate(Em.Divide(Em.Abs(CocRadius), Em.Max(FocusFadeRadiusParameter, Epsilon)));
	const FValueRef Sharp = Em.Select(Em.GreaterThan(FocusFadeRadiusParameter, Zero), Em.Subtract(One, Unfocused), One);

	// The line goes through the upscaler's outline path unless Bypass is set; the focus fade only scales the baked color.
	const FValueRef BypassValue = Em.CastToFloat(Em.InputDefaultFloat(&Bypass, 0.0f), 1);
	const FValueRef PathShare = Em.Select(Em.GreaterThanOrEquals(BypassValue, Em.ConstantFloat(0.5f)), Zero, One);
	const FValueRef LineShare = Em.Multiply(PathShare, Em.Subtract(One, M));
	const FValueRef Baked = Em.Max(Em.Lerp(S, Full, Em.Subtract(One, Em.Multiply(Sharp, PathShare))), Zero);
	const FValueRef SideM = Em.Subtract(One, LineShare);
	const FValueRef SideC = Em.Saturate(Em.Multiply(LineShare, Em.Divide(K, LineScaleMaxParameter)));
	const FValueRef SideResponsive = Em.Saturate(Em.CastToFloat(Em.InputDefaultFloat(&Responsive, 0.0f), 1));

	const FValueRef SideOutputs[4] = { Baked, SideM, SideC, SideResponsive };
	Em.SetCustomOutputs(TEXTVIEW("OutlineLerpOutput"), SideOutputs, EMaterialOutputFrequency::PerPixel);
	Em.Output(0, Full);
}

#endif // WITH_EDITOR
