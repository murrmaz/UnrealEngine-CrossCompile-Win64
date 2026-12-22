// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/MaterialExpressionDepthFade.h"
#include "Materials/MaterialExpressionSceneColor.h"
#include "Materials/MaterialExpressionSceneDepth.h"
#include "Materials/MaterialExpressionSceneDepthWithoutWater.h"
#include "Materials/MaterialExpressionSceneTexture.h"
#include "Materials/MaterialExpressionUserSceneTexture.h"

#if WITH_EDITOR
#include "MaterialCachedData.h"
#include "Materials/IMaterialCachedExpressionAnalysis.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialSceneTextureTranslation.h"
#include "MIR/MIREmitter.h"
#include "UObject/ObjectVersion.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using FValueRef = MIR::FValueRef;

// OutUV is an offset fraction (ConstInput by default) or a viewport UV, null (the pixel's) when the input has no value,
// like the legacy translator. Returns false if the offset fraction is missing, which gives the expression no value.
static bool ReadSceneAttributeUV(FMaterialEmitter& Em, const FExpressionInput& Input, EMaterialSceneAttributeInputMode::Type InputMode, const FVector2D& ConstInput, FValueRef& OutUV)
{
	if (InputMode != EMaterialSceneAttributeInputMode::OffsetFraction)
	{
		OutUV = Em.TryInput(&Input);
		return true;
	}

	OutUV = Em.InputDefaultFloat2(&Input, { (float)ConstInput.X, (float)ConstInput.Y });
	return !Em.IsValueMissing(&Input, OutUV);
}

static FName GetSceneAttributeInputName(int32 InputIndex, EMaterialSceneAttributeInputMode::Type InputMode)
{
	// GetNameStringByValue strips the enum prefix used by GetNameByValue.
	return InputIndex == 0 ? FName(*StaticEnum<EMaterialSceneAttributeInputMode::Type>()->GetNameStringByValue(InputMode)) : NAME_None;
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSceneColor
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionSceneColor::UMaterialExpressionSceneColor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("RGB"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("A"), 1, 0, 0, 0, 1));
}

void UMaterialExpressionSceneColor::PostLoad()
{
	Super::PostLoad();

	if(GetLinkerUEVersion() < VER_UE4_REFACTOR_MATERIAL_EXPRESSION_SCENECOLOR_AND_SCENEDEPTH_INPUTS)
	{
		// Connect deprecated UV input to new expression input
		InputMode = EMaterialSceneAttributeInputMode::OffsetFraction;
		Input = OffsetFraction_DEPRECATED;
	}
}

void UMaterialExpressionSceneColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Scene Color"));
}

void UMaterialExpressionSceneColor::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	Analysis.GetData().bHasSceneColor = true;
}

FName UMaterialExpressionSceneColor::GetInputName(int32 InputIndex) const
{
	return GetSceneAttributeInputName(InputIndex, InputMode);
}

void UMaterialExpressionSceneColor::Build(FMaterialEmitter& Em)
{
	FValueRef UV;
	if (ReadSceneAttributeUV(Em, Input, InputMode, ConstInput, UV))
	{
		Em.OutputsWithComponentMask(MaterialTranslation::EmitSceneColorSample(Em, UV, InputMode == EMaterialSceneAttributeInputMode::OffsetFraction));
	}
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSceneDepth
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionSceneDepth::UMaterialExpressionSceneDepth(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));
#endif
}

void UMaterialExpressionSceneDepth::PostLoad()
{
	Super::PostLoad();

	if(GetLinkerUEVersion() < VER_UE4_REFACTOR_MATERIAL_EXPRESSION_SCENECOLOR_AND_SCENEDEPTH_INPUTS)
	{
		// Connect deprecated UV input to new expression input
		InputMode = EMaterialSceneAttributeInputMode::Coordinates;
		Input = Coordinates_DEPRECATED;
	}
}

void UMaterialExpressionSceneDepth::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Scene Depth"));
}

FName UMaterialExpressionSceneDepth::GetInputName(int32 InputIndex) const
{
	return GetSceneAttributeInputName(InputIndex, InputMode);
}

void UMaterialExpressionSceneDepth::Build(FMaterialEmitter& Em)
{
	FValueRef UV;
	if (ReadSceneAttributeUV(Em, Input, InputMode, ConstInput, UV))
	{
		Em.Output(0, MaterialTranslation::EmitSceneDepthSample(Em, UV, InputMode == EMaterialSceneAttributeInputMode::OffsetFraction));
	}
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSceneDepthWithoutWater
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionSceneDepthWithoutWater::UMaterialExpressionSceneDepthWithoutWater()
{
	MenuCategories.Add(LOCTEXT("Water", "Water"));

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 0, 0, 0));

	ConstInput = FVector2D(0.f, 0.f);
}

void UMaterialExpressionSceneDepthWithoutWater::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Scene Depth Without Water"));
}

FName UMaterialExpressionSceneDepthWithoutWater::GetInputName(int32 InputIndex) const
{
	return GetSceneAttributeInputName(InputIndex, InputMode);
}

void UMaterialExpressionSceneDepthWithoutWater::Build(FMaterialEmitter& Em)
{
	FValueRef UV;
	if (ReadSceneAttributeUV(Em, Input, InputMode, ConstInput, UV))
	{
		Em.Output(0, MaterialTranslation::EmitSceneDepthWithoutWaterSample(Em, UV, InputMode == EMaterialSceneAttributeInputMode::OffsetFraction, Em.ConstantFloat(FallbackDepth)));
	}
}

UMaterialExpressionDepthFade::UMaterialExpressionDepthFade(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
#if WITH_EDITORONLY_DATA
	bCollapsed = false;
#endif
}

void UMaterialExpressionDepthFade::Build(FMaterialEmitter& Em)
{
	// Scales Opacity by a Linear fade based on SceneDepth, from 0 at PixelDepth to 1 at FadeDistance
	// Result = Opacity * saturate((SceneDepth - PixelDepth) / max(FadeDistance, DELTA))
	FValueRef OpacityValue = Em.InputDefaultFloat(&InOpacity, OpacityDefault);
	FValueRef FadeDistanceValue = Em.Max(Em.InputDefaultFloat(&FadeDistance, FadeDistanceDefault), Em.ConstantFloat(UE_DELTA));

	FValueRef PixelDepth = Em.Builtin(MaterialBuiltins::PixelDepth);
	// On mobile scene depth is limited to 65500 
	// to avoid false fading on objects that are close or exceed this limit we clamp pixel depth to (65500 - FadeDistance)
	if (Em.GetFeatureLevel() <= ERHIFeatureLevel::ES3_1)
	{
		PixelDepth = Em.Min(PixelDepth, Em.Subtract(Em.ConstantFloat(65500.f), FadeDistanceValue));
	}

	const FValueRef SceneDepth = MaterialTranslation::EmitPixelSceneDepth(Em);

	Em.Output(0, Em.Multiply(OpacityValue, Em.Saturate(Em.Divide(Em.Subtract(SceneDepth, PixelDepth), FadeDistanceValue))));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionSceneTexture
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionSceneTexture::UMaterialExpressionSceneTexture(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Color"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("Size")));
	Outputs.Add(FExpressionOutput(TEXT("InvSize")));
}

void UMaterialExpressionSceneTexture::GetCaption(TArray<FString>& OutCaptions) const
{
	UEnum* Enum = StaticEnum<ESceneTextureId>();

	check(Enum);

	FString Name = Enum->GetDisplayNameTextByValue(SceneTextureId).ToString();

	OutCaptions.Add(FString("SceneTexture:") + Name);
}

void UMaterialExpressionSceneTexture::Build(FMaterialEmitter& Em)
{
	const FValueRef Texture = MaterialTranslation::EmitSceneTexture(Em, SceneTextureId);
	Em.Output(0, MaterialTranslation::EmitSceneTextureSample(Em, Texture, Em.TryInput(&Coordinates), bFiltered));
	const FValueRef ViewSize = MaterialTranslation::EmitSceneTextureViewSize(Em, Texture);
	Em.Output(1, Em.Swizzle(ViewSize, MIR::FSwizzleMask::XY()));
	Em.Output(2, Em.Swizzle(ViewSize, MIR::FSwizzleMask::ZW()));
}

///////////////////////////////////////////////////////////////////////////////
// UMaterialExpressionUserSceneTexture
///////////////////////////////////////////////////////////////////////////////
UMaterialExpressionUserSceneTexture::UMaterialExpressionUserSceneTexture(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Color"), 1, 1, 1, 1, 1));
	Outputs.Add(FExpressionOutput(TEXT("Size")));
	Outputs.Add(FExpressionOutput(TEXT("InvSize")));
}

void UMaterialExpressionUserSceneTexture::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("UserSceneTexture:") + UserSceneTexture.ToString());
}

void UMaterialExpressionUserSceneTexture::AnalyzeCachedData(IMaterialCachedExpressionAnalysis& Analysis)
{
	if (!UserSceneTexture.IsNone())
	{
		Analysis.GetData().EditorOnlyData->UserSceneTextureInputs.Add(UserSceneTexture);
	}
}

void UMaterialExpressionUserSceneTexture::Build(FMaterialEmitter& Em)
{
	const FValueRef Texture = MaterialTranslation::EmitUserSceneTexture(Em, UserSceneTexture);
	Em.Output(0, MaterialTranslation::EmitSceneTextureSample(Em, Texture, Em.TryInput(&Coordinates), bFiltered, bClamped));
	const FValueRef ViewSize = MaterialTranslation::EmitSceneTextureViewSize(Em, Texture);
	Em.Output(1, Em.Swizzle(ViewSize, MIR::FSwizzleMask::XY()));
	Em.Output(2, Em.Swizzle(ViewSize, MIR::FSwizzleMask::ZW()));
}

#undef LOCTEXT_NAMESPACE
#endif // WITH_EDITOR
