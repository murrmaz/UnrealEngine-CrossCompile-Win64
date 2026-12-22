// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The light and sky expression classes the cooker of a game without Engine loads. Their legacy translation is in Engine, in overrides of
// FMaterialExpressionTranslation.

#include "Materials/MaterialExpressionAtmosphericFogColor.h"
#include "Materials/MaterialExpressionAtmosphericLightColor.h"
#include "Materials/MaterialExpressionAtmosphericLightVector.h"
#include "Materials/MaterialExpressionLightVector.h"
#include "Materials/MaterialExpressionMainDirectionalLight.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightDirection.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightIlluminance.h"
#include "Materials/MaterialExpressionSkyAtmosphereViewLuminance.h"
#include "Materials/MaterialExpressionSkyLightEnvMapSample.h"

#if WITH_EDITOR
#include "MaterialValueType.h"
#include "Materials/IMaterialBuildEngineHost.h"
#include "Materials/Material.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIREmitter.h"
#include "RenderAssetsLogs.h"

#define LOCTEXT_NAMESPACE "MaterialExpression"

using MIR::FValueRef;

void UMaterialExpressionLightVector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Light Vector"));
}

UMaterialExpressionAtmosphericFogColor::UMaterialExpressionAtmosphericFogColor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bCollapsed = false;
}

void UMaterialExpressionAtmosphericFogColor::Build(FMaterialEmitter& Em)
{
	// This node is deprecated in favor of UMaterialExpressionSkyAtmosphereAerialPerspective, and falls through to the newer expression
	FValueRef PositionValue = Em.WorldPositionOrDefault(Em.TryInput(&WorldPosition), WorldPositionOriginType);
	Em.Output(0, EmitExternalCode(Em, 0, { PositionValue }));
}

FName UMaterialExpressionAtmosphericFogColor::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &WorldPosition)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionAtmosphericFogColor::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionAtmosphericFogColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Atmospheric Fog Color (deprecated)"));
}

void UMaterialExpressionAtmosphericLightVector::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Atmosphere Sun Light Vector"));
}

void UMaterialExpressionAtmosphericLightColor::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Atmosphere Sun Light Illuminance On Ground (not per pixel)"));
}

FName UMaterialExpressionSkyAtmosphereLightIlluminance::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &WorldPosition)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionSkyAtmosphereLightIlluminance::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionSkyAtmosphereLightIlluminance::Build(FMaterialEmitter& Em)
{
	FValueRef PositionValue = Em.WorldPositionOrDefault(Em.TryInput(&WorldPosition), WorldPositionOriginType);
	Em.Output(0, EmitExternalCode(Em, 0, { PositionValue, Em.ConstantInt(LightIndex) }));
}

void UMaterialExpressionSkyAtmosphereLightIlluminance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("SkyAtmosphereLightIlluminance[%i]"), LightIndex));
}

void UMaterialExpressionSkyAtmosphereLightIlluminance::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns the light illuminance at the specified world position. This node samples the transmitance texture once."), 80, OutToolTip);

}

void UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitExternalCode(Em, 0, { Em.ConstantInt(LightIndex) }));
}

void UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("SkyAtmosphereLightIlluminanceOnGround[%i]"), LightIndex));
}

void UMaterialExpressionSkyAtmosphereLightIlluminanceOnGround::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(TEXT("Returns the light illuminance at level = 0 meter on the ground at the top of the planet. This node is cheap: it does not sample the transmitance texture."), 80, OutToolTip);

}

void UMaterialExpressionSkyAtmosphereLightDirection::Build(FMaterialEmitter& Em)
{
	Em.Output(0, EmitExternalCode(Em, 0, { Em.ConstantInt(LightIndex) }));
}

void UMaterialExpressionSkyAtmosphereLightDirection::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("SkyAtmosphereLightDirection[%i]"), LightIndex));
}

void UMaterialExpressionSkyAtmosphereLightDiskLuminance::Build(FMaterialEmitter& Em)
{
	FValueRef CosHalfDiskRadius = Em.TryInput(&DiskAngularDiameterOverride);
	if (CosHalfDiskRadius)
	{
		// Convert from apex angle (angular diameter) to cosine of the disk radius.
		CosHalfDiskRadius = Em.Cos(Em.Multiply(Em.ConstantFloat(0.5f * float(UE_PI) / 180.0f), CosHalfDiskRadius));
	}
	else
	{
		CosHalfDiskRadius = Em.ConstantFloat(-1.0f);
	}
	// Emit EnergyConservationForOverridenDiscAngle as an bool constant so that it lowers to a literal 'true'/'false', in order to benefit from compiler optimisation.
	Em.Output(0, EmitExternalCode(Em, 0, { Em.ConstantInt(LightIndex), CosHalfDiskRadius, Em.ConstantBool(EnergyConservationForOverridenDiscAngle) }));
}

void UMaterialExpressionSkyAtmosphereLightDiskLuminance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("SkyAtmosphereLightDiskLuminance[%i]"), LightIndex));
}

void UMaterialExpressionSkyAtmosphereViewLuminance::Build(FMaterialEmitter& Em)
{
	FValueRef WorldDirectionValue = Em.TryInput(&WorldDirection);
	if (!WorldDirectionValue)
	{
		WorldDirectionValue = Em.Multiply(Em.ConstantFloat(-1.0f), Em.Builtin(MaterialBuiltins::CameraVector));
	}
	Em.Output(0, EmitExternalCode(Em, 0, { WorldDirectionValue }));
}

void UMaterialExpressionSkyAtmosphereViewLuminance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SkyAtmosphereViewLuminance"));
}

FName UMaterialExpressionSkyAtmosphereAerialPerspective::GetInputName(int32 InputIndex) const
{
	if (GetInput(InputIndex) == &WorldPosition)
	{
		return MaterialTranslation::GetWorldPositionInputName(WorldPositionOriginType);
	}

	return Super::GetInputName(InputIndex);
}

void UMaterialExpressionSkyAtmosphereAerialPerspective::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = PropertyChangedEvent.GetPropertyName();
	if (PropertyName == GET_MEMBER_NAME_STRING_CHECKED(ThisClass, WorldPositionOriginType))
	{
		UE::MaterialBuild::GetEngineHost().ReconstructExpressionGraphNode(*this);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionSkyAtmosphereAerialPerspective::Build(FMaterialEmitter& Em)
{
	FValueRef PositionValue = Em.WorldPositionOrDefault(Em.TryInput(&WorldPosition), WorldPositionOriginType);
	Em.Output(0, EmitExternalCode(Em, 0, { PositionValue }));
}

void UMaterialExpressionSkyAtmosphereAerialPerspective::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SkyAtmosphereAerialPerspective"));
}

void UMaterialExpressionSkyAtmosphereDistantLightScatteredLuminance::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("SkyAtmosphereDistantLightScatteredLuminance"));
}

UMaterialExpressionMainDirectionalLight::UMaterialExpressionMainDirectionalLight(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_MainDirectionalLight;
		FConstructorStatics() : NAME_MainDirectionalLight(LOCTEXT("Forward Selected Directional Light", "Forward Selected Directional Light")) {}
	};
	static FConstructorStatics ConstructorStatics;
	MenuCategories.Add(ConstructorStatics.NAME_MainDirectionalLight);

	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Illuminance")));
	Outputs.Add(FExpressionOutput(TEXT("Direction")));
}

void UMaterialExpressionMainDirectionalLight::Build(FMaterialEmitter& Em)
{
	Em.Output(0, Em.MainDirectionalLightIlluminance());
	Em.Output(1, Em.MainDirectionalLightDirection());
}

void UMaterialExpressionMainDirectionalLight::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Forward Selected Directional Light"));
}

EMaterialValueType UMaterialExpressionMainDirectionalLight::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Float3; // Direction and illuminance are float3
}

void UMaterialExpressionMainDirectionalLight::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	OutToolTip.Add(FText(LOCTEXT("MainDirectionalLightTT", "This node returns attributes from the selected main directional light used for the forward shading and lighting of translucent, fog or single layer water. It accounts for ForwardShadingPriority then intensity.")).ToString());
}

void UMaterialExpressionSkyLightEnvMapSample::Build(FMaterialEmitter& Em)
{
	if (Material && Material->bIsSky)
	{
		UE_LOGF(LogMaterial, Warning, "Using SkyLightEnvMapSample from a IsSky material can result in visual artifact. For instance, if the previous frame capture was super bright, it might leak onto a new frame, e.g. transtion from menu to game.");
	}

	FValueRef DirectionValue = Em.InputDefaultFloat3(&Direction, FVector3f(0.0f, 0.0f, 1.0f));
	FValueRef RoughnessValue = Em.InputDefaultFloat(&Roughness, 0.0f);

	Em.Output(0, EmitExternalCode(Em, 0, { DirectionValue, RoughnessValue }));
}

void UMaterialExpressionSkyLightEnvMapSample::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Sky Light Env Map Sample"));
}

#undef LOCTEXT_NAMESPACE
#endif // WITH_EDITOR
