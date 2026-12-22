// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MaterialExpressions/MaterialExpressionWaterNormal.h"

#include "WaterMaterialExpressionSample.h"
#include "Materials/Material.h"

#define LOCTEXT_NAMESPACE "MaterialExpressionWaterNormal"

UMaterialExpressionWaterNormal::UMaterialExpressionWaterNormal(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	MenuCategories.Add(LOCTEXT("Water", "Water"));
	bShaderInputData = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Auto"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("World"), 1, 1, 1, 1, 0));
	Outputs.Add(FExpressionOutput(TEXT("Tangent"), 1, 1, 1, 1, 0));

	bShowOutputNameOnPin = true;
}

#if WITH_EDITOR
void UMaterialExpressionWaterNormal::Build(FMaterialEmitter& Em)
{
	const MIR::FValueRef World = UE::Water::EmitWaterSample(Em, Position, TEXTVIEW("WaterNormal"), MIR::FType::MakeFloatVector(3),
		TEXT("return GetWaterPixelNormal(Parameters.TangentToWorld[2], SamplePositionXY, WaterZoneIndex);"));
	UE_MIR_CHECK(Em, World);

	const MIR::FValueRef Tangent = Em.TransformVector(World, MCB_World, MCB_Tangent, false);
	const bool bTangent = Em.GetMaterialDomain() == MD_DeferredDecal || Em.GetBaseMaterial()->bTangentSpaceNormal;

	Em.Output(0, bTangent ? Tangent : World);
	Em.Output(1, World);
	Em.Output(2, Tangent);
}

void UMaterialExpressionWaterNormal::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Water Normal"));
}

void UMaterialExpressionWaterNormal::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex == 0)
	{
		OutToolTip.Add(LOCTEXT("AutoNormal", "Connect to Normal. Uses tangent space when Tangent Space Normal is enabled, otherwise world space.").ToString());
		return;
	}

	Super::GetConnectorToolTip(InputIndex, OutputIndex, OutToolTip);
}
#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
