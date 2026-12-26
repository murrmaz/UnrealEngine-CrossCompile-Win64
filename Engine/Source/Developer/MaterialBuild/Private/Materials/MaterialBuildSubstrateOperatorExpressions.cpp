// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialBuildSubstrateOperatorExpressions.cpp - Substrate operator and utility material expressions implementation.
	The legacy translation of these expressions (FMaterial...Translation partial bodies) stays in Engine.
=============================================================================*/

#include "MaterialExpressionIO.h"
#include "MaterialShared.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionSubstrate.h"

#if WITH_EDITOR

#define LOCTEXT_NAMESPACE "MaterialExpressionSubstrate"

///////////////////////////////////////////////////////////////////////////////
// Substrate operators

UMaterialExpressionSubstrateHorizontalMixing::UMaterialExpressionSubstrateHorizontalMixing(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bUseParameterBlending(false)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateHorizontalMixing::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bUseParameterBlending)
	{
		OutCaptions.Add(TEXT("Substrate Horizontal Blend (Parameter Blend)"));
	}
	else
	{
		OutCaptions.Add(TEXT("Substrate Horizontal Blend"));
	}
}

EMaterialValueType UMaterialExpressionSubstrateHorizontalMixing::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateHorizontalMixing::GetInputValueType(int32 InputIndex)
{
	return InputIndex == 2 ? MCT_Float1 : MCT_Substrate;
}

bool UMaterialExpressionSubstrateHorizontalMixing::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

UMaterialExpressionSubstrateVerticalLayering::UMaterialExpressionSubstrateVerticalLayering(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bUseParameterBlending(false)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateVerticalLayering::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bUseParameterBlending)
	{
		OutCaptions.Add(TEXT("Substrate Vertical Layer (Parameter Blend)"));
	}
	else
	{
		OutCaptions.Add(TEXT("Substrate Vertical Layer"));
	}
}

FName UMaterialExpressionSubstrateVerticalLayering::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Top");
	}
	else if (InputIndex == 1)
	{
		return TEXT("Bottom");
	}
	else if (InputIndex == 2)
	{
		return  TEXT("Top Thickness");
	}

	return TEXT("Unknown");
}

EMaterialValueType UMaterialExpressionSubstrateVerticalLayering::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateVerticalLayering::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 2)
	{
		return MCT_Float;
	}
	return MCT_Substrate;
}

bool UMaterialExpressionSubstrateVerticalLayering::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

UMaterialExpressionSubstrateAdd::UMaterialExpressionSubstrateAdd(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bUseParameterBlending(false)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateAdd::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bUseParameterBlending)
	{
		OutCaptions.Add(TEXT("Substrate Add (Parameter Blend)"));
	}
	else
	{
		OutCaptions.Add(TEXT("Substrate Add"));
	}
}

EMaterialValueType UMaterialExpressionSubstrateAdd::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateAdd::GetInputValueType(int32 InputIndex)
{
	return MCT_Substrate;
}

bool UMaterialExpressionSubstrateAdd::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

UMaterialExpressionSubstrateWeight::UMaterialExpressionSubstrateWeight(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateWeight::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Coverage Weight"));
}

EMaterialValueType UMaterialExpressionSubstrateWeight::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateWeight::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_Substrate;
	}
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateWeight::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

UMaterialExpressionSubstrateSelect::UMaterialExpressionSubstrateSelect(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, Threshold(0.5f)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateSelect::GetCaption(TArray<FString>& OutCaptions) const
{
	if (bUseParameterBlending)
	{
		OutCaptions.Add(TEXT("Substrate Select (Parameter Blend)"));
	}
	else
	{
		OutCaptions.Add(TEXT("Substrate Select"));
	}
}

EMaterialValueType UMaterialExpressionSubstrateSelect::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateSelect::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 2)
	{
		return MCT_Float1;
	}
	return MCT_Substrate;
}

bool UMaterialExpressionSubstrateSelect::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

UMaterialExpressionSubstrateMetallicCorrection::UMaterialExpressionSubstrateMetallicCorrection(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) {}
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateMetallicCorrection::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Metallic Correction"));
}

EMaterialValueType UMaterialExpressionSubstrateMetallicCorrection::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateMetallicCorrection::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_Substrate;
	}
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateMetallicCorrection::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate utilities

UMaterialExpressionSubstrateUtilityBase::UMaterialExpressionSubstrateUtilityBase(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

UMaterialExpressionSubstrateTransmittanceToMFP::UMaterialExpressionSubstrateTransmittanceToMFP(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Helpers", "Substrate Helpers")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);

	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("MFP")));
	Outputs.Add(FExpressionOutput(TEXT("Thickness")));
#endif
}

void UMaterialExpressionSubstrateTransmittanceToMFP::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Transmittance-To-MeanFreePath"));
}

EMaterialValueType UMaterialExpressionSubstrateTransmittanceToMFP::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0:
		return MCT_Float3; // MFP
	case 1:
		return MCT_Float1; // Thickness
	}

	check(false);
	return MCT_Float1;
}

EMaterialValueType UMaterialExpressionSubstrateTransmittanceToMFP::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3; // Transmittance
	case 1:
		return MCT_Float1; // Thickness
	}

	check(false);
	return MCT_Float1;
}
void UMaterialExpressionSubstrateTransmittanceToMFP::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (InputIndex != INDEX_NONE)
	{
		switch (InputIndex)
		{
		case 0:
			ConvertToMultilineToolTip(FText(LOCTEXT("TransMFPNodeI0", "The colored transmittance for a view perpendicular to the surface. The transmittance for other view orientations will automatically be deduced according to surface thickness.")).ToString(), 80, OutToolTip);
			break;
		case 1:
			ConvertToMultilineToolTip(FText(LOCTEXT("TransMFPNodeI1", "The thickness (in centimeter) at which the desired colored transmittance is reached. Default thickness: 0.01cm. Another use case example: this node output called thickness can be modulated before it is plugged in a slab node.this can be used to achieve simple scattering/transmittance variation of the same material.")).ToString(), 80, OutToolTip);
			break;
		}
	}
	else if (OutputIndex != INDEX_NONE)
	{
		switch (OutputIndex)
		{
		case 0:
			ConvertToMultilineToolTip(FText(LOCTEXT("TransMFPNodeO0", "The Mean Free Path defining the participating media constituting the slab of material (unit = centimeters).")).ToString(), 80, OutToolTip);
			break;
		case 1:
			ConvertToMultilineToolTip(FText(LOCTEXT("TransMFPNodeO1", "The thickness of the slab of material (unit = centimeters).")).ToString(), 80, OutToolTip);
			break;
		}
	}
}

void UMaterialExpressionSubstrateTransmittanceToMFP::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	OutToolTip.Add(FText(LOCTEXT("TransMFPNodeTT0", "Convert a transmittance color corresponding to a slab of participating media viewed perpendicularly to its surface.")).ToString());
	OutToolTip.Add(FText(LOCTEXT("TransMFPNodeTT1", "This node directly maps to the Slab MFP input. It is recommended to use it when specifying the colored transmittance of a top layer slab.")).ToString());
	OutToolTip.Add(FText(LOCTEXT("TransMFPNodeTT2", "For Subsurface scattering, you might prefer to specify the MFP(light mean free path) as world space centimeter directly.")).ToString());
}

UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Helpers", "Substrate Helpers")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);

	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("DiffuseAlbedo")));
	Outputs.Add(FExpressionOutput(TEXT("F0")));
#endif
}

void UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Metalness-To-DiffuseAlbedo-F0"));
}

EMaterialValueType UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0:
		return MCT_Float3; // Diffuse Albedo
	case 1:
		return MCT_Float3; // F0
	}

	check(false);
	return MCT_Float1;
}

EMaterialValueType UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0) { return MCT_Float3; }
	if (InputIndex == 1) { return MCT_Float1; }
	if (InputIndex == 2) { return MCT_Float1; }
	return MCT_Float1;
}

void UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	switch (OutputIndex)
	{
	case 1: ConvertToMultilineToolTip(FText(LOCTEXT("MetalnessNodeO0", "Defines the overall color of the Material. (type = float3, unit = unitless, defaults to 0.18)")).ToString(), 80, OutToolTip); break;
	case 2: ConvertToMultilineToolTip(FText(LOCTEXT("MetalnessNodeO1", "Controls how \"metal-like\" your surface looks like. 0 means dielectric, 1 means conductor (type = float, unit = unitless, defaults to 0)")).ToString(), 80, OutToolTip); break;
	case 3: ConvertToMultilineToolTip(FText(LOCTEXT("MetalnessNodeO2", "Used to scale the current amount of specularity on non-metallic surfaces and is a value between 0 and 1 (type = float, unit = unitless, defaults to plastic 0.5)")).ToString(), 80, OutToolTip); break;
	}
}

void UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(FText(LOCTEXT("MetalnessNodeTT0", "Convert a metalness parameterization (BaseColor/Specular/Metallic) into DiffuseAlbedo/F0 parameterization.")).ToString(), 80, OutToolTip);

}

UMaterialExpressionSubstrateHazinessToSecondaryRoughness::UMaterialExpressionSubstrateHazinessToSecondaryRoughness(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Helpers", "Substrate Helpers")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);

	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Second Roughness")));
	Outputs.Add(FExpressionOutput(TEXT("Second Roughness Weight")));
#endif
}

void UMaterialExpressionSubstrateHazinessToSecondaryRoughness::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Haziness-To-Secondary-Roughness"));
}

EMaterialValueType UMaterialExpressionSubstrateHazinessToSecondaryRoughness::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0:
		return MCT_Float1; // Second Roughness
	case 1:
		return MCT_Float1; // Second Roughness Weight
	}

	check(false);
	return MCT_Float1;
}

EMaterialValueType UMaterialExpressionSubstrateHazinessToSecondaryRoughness::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float1; // BaseRoughness
	case 1:
		return MCT_Float1; // Haziness
	}

	check(false);
	return MCT_Float1;
}
void UMaterialExpressionSubstrateHazinessToSecondaryRoughness::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (InputIndex != INDEX_NONE)
	{
		switch (InputIndex)
		{
		case 0:
			ConvertToMultilineToolTip(FText(LOCTEXT("HazinessNodeI0", "The base roughness of the surface. It represented the smoothest part of the reflection.")).ToString(), 80, OutToolTip);
			break;
		case 1:
			ConvertToMultilineToolTip(FText(LOCTEXT("HazinessNodeI1", "Haziness represent the amount of irregularity of the surface. A high value will lead to a second rough specular lobe causing the surface too look `milky`.")).ToString(), 80, OutToolTip);
			break;
		}
	}
	else if (OutputIndex != INDEX_NONE)
	{
		switch (OutputIndex)
		{
		case 0:
			ConvertToMultilineToolTip(FText(LOCTEXT("HazinessNodeO0", "The roughness of the second lobe.")).ToString(), 80, OutToolTip);
			break;
		case 1:
			ConvertToMultilineToolTip(FText(LOCTEXT("HazinessNodeO1", "The weight of the secondary specular lobe, while the primary specular lobe will have a weight of (1 - SecondRoughnessWeight).")).ToString(), 80, OutToolTip);
			break;
		}
	}
}

void UMaterialExpressionSubstrateHazinessToSecondaryRoughness::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(FText(LOCTEXT("HazinessNodeTT0", "Compute a second specular lobe roughness from a base surface roughness and haziness. This parameterisation ensure that the haziness makes physically and is perceptually easy to author.")).ToString(), 80, OutToolTip);

}

UMaterialExpressionSubstrateThinFilm::UMaterialExpressionSubstrateThinFilm(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Helpers", "Substrate Helpers")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif

	bShowOutputNameOnPin = true;

	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT("Specular Color")));
	Outputs.Add(FExpressionOutput(TEXT("Edge Specular Color")));
}

void UMaterialExpressionSubstrateThinFilm::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Thin-Film"));
}

EMaterialValueType UMaterialExpressionSubstrateThinFilm::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0:
		return MCT_Float3; // F0
	case 1:
		return MCT_Float3; // F90
	}

	check(false);
	return MCT_Float1;
}

EMaterialValueType UMaterialExpressionSubstrateThinFilm::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0) { return MCT_Float3; } // Normal
	if (InputIndex == 1) { return MCT_Float3; } // F0
	if (InputIndex == 2) { return MCT_Float3; } // F90
	if (InputIndex == 3) { return MCT_Float1; } // Thickness
	if (InputIndex == 4) { return MCT_Float1; } // IOR

	check(false);
	return MCT_Float1;
}
void UMaterialExpressionSubstrateThinFilm::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex != INDEX_NONE)
	{
		switch (OutputIndex)
		{
		case 0:
			ConvertToMultilineToolTip(FText(LOCTEXT("ThinFilmNodeO0", "F0 accounting for thin film interferences. This is percentage of light reflected as specular from a surface when the view is perpendicular to the surface. (type = float3, unit = unitless, defaults to plastic 0.04)")).ToString(), 80, OutToolTip);
			break;
		case 1:
			ConvertToMultilineToolTip(FText(LOCTEXT("ThinFilmNodeO1", "F90 accounting for thin film interferences. the percentage of light reflected as specular from a surface when the view is tangent to the surface. (type = float3, unit = unitless, defaults to 1.0f).")).ToString(), 80, OutToolTip);
			break;
		}
		return;
	}

	// Else use the default input tooltip
	Super::GetConnectorToolTip(InputIndex, OutputIndex, OutToolTip);
}

void UMaterialExpressionSubstrateThinFilm::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	ConvertToMultilineToolTip(FText(LOCTEXT("ThinFilmNodeTT0", "Compute the resulting material specular parameter F0 and F90 according to input surface properties as well as the thin film parameters.")).ToString(), 80, OutToolTip);
}

///////////////////////////////////////////////////////////////////////////////
// Substrate toon profile selection

UMaterialExpressionSubstrateSelectToonProfile::UMaterialExpressionSubstrateSelectToonProfile(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, Threshold(0.5f)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Ops", "Substrate Operators")) {}
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateSelectToonProfile::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Select Toon Profile"));
}

EMaterialValueType UMaterialExpressionSubstrateSelectToonProfile::GetOutputValueType(int32 OutputIndex)
{
	return MCT_ToonProfileId;
}

EMaterialValueType UMaterialExpressionSubstrateSelectToonProfile::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 2)
	{
		return MCT_Float1;
	}
	return MCT_ToonProfileId;
}

bool UMaterialExpressionSubstrateSelectToonProfile::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return false;
}

UMaterialExpressionSubstrateToonProfileParameter::UMaterialExpressionSubstrateToonProfileParameter(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) {}
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
	ParameterName = TEXT("ToonProfileParameterName");
	Group = TEXT("ToonProfiles");

#if WITH_EDITORONLY_DATA
	bIsParameterExpression = true;
#endif
}

void UMaterialExpressionSubstrateToonProfileParameter::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(FString::Printf(TEXT("Substrate Toon Profile Parameter - %s"), *ParameterName.ToString()));
}

EMaterialValueType UMaterialExpressionSubstrateToonProfileParameter::GetOutputValueType(int32 OutputIndex)
{
	return MCT_ToonProfileId;
}

FString UMaterialExpressionSubstrateToonProfileParameter::GetEditableName() const
{
	return ParameterName.ToString();
}

void UMaterialExpressionSubstrateToonProfileParameter::SetEditableName(const FString& NewName)
{
	ParameterName = *NewName;
}

void UMaterialExpressionSubstrateToonProfileParameter::ValidateParameterName(const bool bAllowDuplicateName)
{
	const bool bAllowDuplicateNameOverride = false;
	ValidateParameterNameInternal(this, Material, bAllowDuplicateNameOverride);
}

#undef LOCTEXT_NAMESPACE

#endif // WITH_EDITOR
