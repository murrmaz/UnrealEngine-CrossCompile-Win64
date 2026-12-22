// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The effect expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionCloudLayer.h"
#include "Materials/MaterialExpressionDepthOfFieldFunction.h"
#include "Materials/MaterialExpressionDistanceCullFade.h"
#include "Materials/MaterialExpressionLightmapUVs.h"
#include "Materials/MaterialExpressionMapARPassthroughCameraUV.h"
#include "Materials/MaterialExpressionPostVolumeUserFlagTest.h"
#include "Materials/MaterialExpressionPrecomputedAOMask.h"
#include "Materials/MaterialExpressionVolumetricAdvancedMaterialInput.h"

#if WITH_EDITOR
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"

using MIR::FValueRef;

UMaterialExpressionDepthOfFieldFunction::UMaterialExpressionDepthOfFieldFunction(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = false;
}

void UMaterialExpressionDepthOfFieldFunction::Build(FMaterialEmitter& Em)
{
	FValueRef DepthValue = Em.CastToFloat(Em.TryInput(&Depth), 1);

	// Compatibility mode: like legacy, only a disconnected depth uses the pixel depth.
	if (!DepthValue && !Em.IsValueMissing(&Depth, DepthValue))
	{
		DepthValue = Em.Builtin(MaterialBuiltins::PixelDepth);
	}

	UE_MIR_CHECK(Em, DepthValue);
	BuildExternalCode(Em, { DepthValue, Em.ConstantInt((MIR::TInteger)FunctionValue) });
}

void UMaterialExpressionDepthOfFieldFunction::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString("DepthOfFieldFunction"));
}

void UMaterialExpressionDistanceCullFade::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.DistanceCullFade());
}

void UMaterialExpressionDistanceCullFade::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Distance Cull Fade"));
}

UMaterialExpressionPostVolumeUserFlagTest::UMaterialExpressionPostVolumeUserFlagTest(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = true;
}

void UMaterialExpressionPostVolumeUserFlagTest::Build(FMaterialEmitter& Em)
{
	FValueRef BitIndexValue = Em.TryInput(&BitIndex);

	// Compatibility mode: like legacy, only a disconnected bit index uses the constant.
	if (!BitIndexValue && !Em.IsValueMissing(&BitIndex, BitIndexValue))
	{
		BitIndexValue = Em.ConstantInt(ConstBitIndex);
	}

	Em.Output(0, Em.PostVolumeUserFlagTest(BitIndexValue));
}

void UMaterialExpressionMapARPassthroughCameraUV::Build(FMaterialEmitter& Em)
{
	FValueRef UV = Em.Input(&Coordinates);
	UE_MIR_CHECK(Em, UV);
	Em.Output(0, Em.MapARPassthroughCameraUV(UV));
}

void UMaterialExpressionMapARPassthroughCameraUV::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Map AR Passthrough Camera UVs"));
}

UMaterialExpressionLightmapUVs::UMaterialExpressionLightmapUVs(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;
	bHidePreviewWindow = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""), 1, 1, 1, 0, 0));
}

void UMaterialExpressionLightmapUVs::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("LightmapUVs"));
}

UMaterialExpressionPrecomputedAOMask::UMaterialExpressionPrecomputedAOMask(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;
	bHidePreviewWindow = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("")));
}

void UMaterialExpressionPrecomputedAOMask::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("PrecomputedAOMask"));
}

UMaterialExpressionVolumetricAdvancedMaterialInput::UMaterialExpressionVolumetricAdvancedMaterialInput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("ConservativeDensity as Float3")));
	Outputs.Add(FExpressionOutput(TEXT("ConservativeDensity as Float4")));
}

void UMaterialExpressionVolumetricAdvancedMaterialInput::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Volumetric Advanced Input"));
}

UDEPRECATED_MaterialExpressionVolumetricCloudEmptySpaceSkippingInput::UDEPRECATED_MaterialExpressionVolumetricCloudEmptySpaceSkippingInput(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	Outputs.Reset();
}

UMaterialExpressionCloudSampleAttribute::UMaterialExpressionCloudSampleAttribute(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Altitude")));
	Outputs.Add(FExpressionOutput(TEXT("AltitudeInLayer")));
	Outputs.Add(FExpressionOutput(TEXT("NormAltitudeInLayer")));
	Outputs.Add(FExpressionOutput(TEXT("ShadowSampleDistance")));
}

void UMaterialExpressionCloudSampleAttribute::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Cloud Sample Attributes"));
}

void UMaterialExpressionCloudSampleAttribute::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Cloud sample attributes.\n- Altitude is the sample atlitude relative to the planet ground (centimeters).\n- AltitudeInLayer is the sample atlitude relative to the cloud layer bottom altitude (centimeters).\n- NormAltitudeInLayer is the normalised sample altitude within the cloud layer (0=bottom, 1=top).\n- ShadowSampleDistance is 0.0 if the sample is used to trace the cloud in view (primary view ray sample). If it is used to trace volumetric shadows, then it is greater than 0.0 and it represents the shadow sample distance in centimeter from the primary view ray sample (during secondary ray marching or Beer shadow map generation): This can help tweaking the shadow strength, skip some code using dynamic branching or sample texture lower mipmaps."), 80, OutToolTip);
}
#endif // WITH_EDITOR
