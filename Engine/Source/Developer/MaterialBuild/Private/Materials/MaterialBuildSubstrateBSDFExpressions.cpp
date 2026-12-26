// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialBuildSubstrateBSDFExpressions.cpp - Substrate BSDF material expressions (editor code).
=============================================================================*/

#include "MaterialExpressionIO.h"
#include "MaterialShared.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/SubstrateTranslatorDataInterface.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialExpressionSubstrate)

#define LOCTEXT_NAMESPACE "MaterialExpressionSubstrate"

///////////////////////////////////////////////////////////////////////////////
// Substrate BSDF base

UMaterialExpressionSubstrateBSDF::UMaterialExpressionSubstrateBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Simple Clear Coat BSDF

UMaterialExpressionSubstrateSimpleClearCoatBSDF::UMaterialExpressionSubstrateSimpleClearCoatBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateSimpleClearCoatBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Simple Clear Coat"));
}

void UMaterialExpressionSubstrateSimpleClearCoatBSDF::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	OutToolTip.Add(FText(LOCTEXT("SCCNodeTT0", "Substrate Simple Clear Coat BSDF")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SCCNodeTT1", "It corresponds to the legacy \"Clear Coat\" shading model (also available using the \"Substrate Shading Models\" node).")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SCCNodeTT2", "It has the complexity \"Single\".")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SCCNodeTT3", "Clear coat top layer controls are limited to coverage and roughness. It always has a fixed grey scale transmittance and F0=0.04.")).ToString());
}

EMaterialValueType UMaterialExpressionSubstrateSimpleClearCoatBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateSimpleClearCoatBSDF::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)
	{
		return MCT_Float3; // DiffuseAlbedo
	}
	else if (InputIndex == 1)
	{
		return MCT_Float3; // F0
	}
	else if (InputIndex == 2)
	{
		return MCT_Float1; // Roughness
	}
	else if (InputIndex == 3)
	{
		return MCT_Float1; // ClearCoatCoverage
	}
	else if (InputIndex == 4)
	{
		return MCT_Float1; // ClearCoatRoughness
	}
	else if (InputIndex == 5)
	{
		return MCT_Float3; // Normal
	}
	else if (InputIndex == 6)
	{
		return MCT_Float3; // Emissive Color
	}
	else if (InputIndex == 7)
	{
		return MCT_Float3; // Bottom Normal
	}

	check(false);
	return MCT_Float1;
}

FName UMaterialExpressionSubstrateSimpleClearCoatBSDF::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)
	{
		return TEXT("Diffuse Albedo");
	}
	else if (InputIndex == 1)
	{
		return TEXT("F0");
	}
	else if (InputIndex == 2)
	{
		return TEXT("Roughness");
	}
	else if (InputIndex == 3)
	{
		return TEXT("Clear Coat Coverage");
	}
	else if (InputIndex == 4)
	{
		return TEXT("Clear Coat Roughness");
	}
	else if (InputIndex == 5)
	{
		return TEXT("Normal");
	}
	else if (InputIndex == 6)
	{
		return TEXT("Emissive Color");
	}
	else if (InputIndex == 7)
	{
		return TEXT("Bottom Normal");
	}

	return TEXT("Unknown");
}

bool UMaterialExpressionSubstrateSimpleClearCoatBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Volumetric-Fog-Cloud BSDF

UMaterialExpressionSubstrateVolumetricFogCloudBSDF::UMaterialExpressionSubstrateVolumetricFogCloudBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateVolumetricFogCloudBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	FString Caption = "Substrate Volumetric-Fog-Cloud BSDF";
	if (bEmissiveOnly)
	{
		Caption += TEXT("(Emissive Only)");
	}
	OutCaptions.Add(Caption);
}

EMaterialValueType UMaterialExpressionSubstrateVolumetricFogCloudBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateVolumetricFogCloudBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float3;
	case 2:
		return MCT_Float3;
	case 3:
		return MCT_Float1;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateVolumetricFogCloudBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

FSubstrateOperator* UMaterialExpressionSubstrateVolumetricFogCloudBSDF::SubstrateGenerateMaterialTopologyTreeCommon(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex,
	const FExpressionInput& EmissiveColor,
	const FExpressionInput& AmbientOcclusion)
{
	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_VOLUMETRICFOGCLOUD;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = EmissiveColor.IsConnected();
	SubstrateOperator.bBSDFWritesAmbientOcclusion = AmbientOcclusion.IsConnected();
	return &SubstrateOperator;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Light Function

UMaterialExpressionSubstrateLightFunction::UMaterialExpressionSubstrateLightFunction(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Extras", "Substrate Extras")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateLightFunction::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Light Function"));
}

EMaterialValueType UMaterialExpressionSubstrateLightFunction::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateLightFunction::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateLightFunction::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

FSubstrateOperator* UMaterialExpressionSubstrateLightFunction::SubstrateGenerateMaterialTopologyTreeCommon(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
	SubstrateOperator.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_LIGHTFUNCTION;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	return &SubstrateOperator;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Post Process

UMaterialExpressionSubstratePostProcess::UMaterialExpressionSubstratePostProcess(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Extras", "Substrate Extras")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstratePostProcess::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Post Process"));
}

EMaterialValueType UMaterialExpressionSubstratePostProcess::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstratePostProcess::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float1;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstratePostProcess::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

FSubstrateOperator* UMaterialExpressionSubstratePostProcess::SubstrateGenerateMaterialTopologyTreeCommon(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
	SubstrateOperator.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_POSTPROCESS;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	return &SubstrateOperator;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate UI

UMaterialExpressionSubstrateUI::UMaterialExpressionSubstrateUI(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Extras", "Substrate Extras")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateUI::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate UI"));
}

EMaterialValueType UMaterialExpressionSubstrateUI::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateUI::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateUI::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

FSubstrateOperator* UMaterialExpressionSubstrateUI::SubstrateGenerateMaterialTopologyTreeCommon(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex)
{
	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
	SubstrateOperator.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_UI;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	return &SubstrateOperator;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Convert To Decal

UMaterialExpressionSubstrateConvertToDecal::UMaterialExpressionSubstrateConvertToDecal(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Extras", "Substrate Extras")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateConvertToDecal::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Convert To Decal"));
}

EMaterialValueType UMaterialExpressionSubstrateConvertToDecal::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateConvertToDecal::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Substrate;
	case 1:
		return MCT_Float1;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateConvertToDecal::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Unlit BSDF

UMaterialExpressionSubstrateUnlitBSDF::UMaterialExpressionSubstrateUnlitBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateUnlitBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Unlit BSDF"));
}

EMaterialValueType UMaterialExpressionSubstrateUnlitBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateUnlitBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float3;
	case 2:
		return MCT_Float3;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateUnlitBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Hair BSDF

UMaterialExpressionSubstrateHairBSDF::UMaterialExpressionSubstrateHairBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateHairBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Hair BSDF"));
}

EMaterialValueType UMaterialExpressionSubstrateHairBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateHairBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3;
	case 1:
		return MCT_Float1;
	case 2:
		return MCT_Float1;
	case 3:
		return MCT_Float1;
	case 4:
		return MCT_Float1;
	case 5:
		return MCT_Float3;
	case 6:
		return MCT_Float3;
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateHairBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Single Layer Water BSDF

UMaterialExpressionSubstrateSingleLayerWaterBSDF::UMaterialExpressionSubstrateSingleLayerWaterBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

void UMaterialExpressionSubstrateSingleLayerWaterBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Single Layer Water BSDF"));
}

EMaterialValueType UMaterialExpressionSubstrateSingleLayerWaterBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateSingleLayerWaterBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3; // BaseColor
	case 1:
		return MCT_Float1; // Metallic
	case 2:
		return MCT_Float1; // Specular
	case 3:
		return MCT_Float1; // Roughness
	case 4:
		return MCT_Float3; // Normal
	case 5:
		return MCT_Float3; // Emissive Color
	case 6:
		return MCT_Float1; // TopMaterialOpacity
	case 7:
		return MCT_Float3; // WaterAlbedo
	case 8:
		return MCT_Float3; // WaterExtinction
	case 9:
		return MCT_Float1; // WaterPhaseG
	case 10:
		return MCT_Float3; // ColorScaleBehindWater
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateSingleLayerWaterBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Toon BSDF

UMaterialExpressionSubstrateToonBSDF::UMaterialExpressionSubstrateToonBSDF(const FObjectInitializer& ObjectInitializer)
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
}

void UMaterialExpressionSubstrateToonBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Toon BSDF - EXPERIMENTAL"));
}

EMaterialValueType UMaterialExpressionSubstrateToonBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateToonBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3; // BaseColor
	case 1:
		return MCT_Float1; // Metallic
	case 2:
		return MCT_Float1; // Specular
	case 3:
		return MCT_Float1; // Roughness
	case 4:
		return MCT_Float3; // Normal
	case 5:
		return MCT_Float3; // Emissive Color
	case 6:
		return MCT_Float2; // Pattern UVs
	case 7:
		return MCT_Float1; // Anisotropy
	case 8:
		return MCT_Float3; // Tangent
	case 9:
		return MCT_ToonProfileId; // Toon Profile Id
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateToonBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

///////////////////////////////////////////////////////////////////////////////
// Substrate Volumetric 6-Axis BSDF

UMaterialExpressionSubstrateVolumetric6AxisBSDF::UMaterialExpressionSubstrateVolumetric6AxisBSDF(const FObjectInitializer& ObjectInitializer)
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
}

void UMaterialExpressionSubstrateVolumetric6AxisBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Volumetric 6-Axis BSDF - EXPERIMENTAL"));
}

EMaterialValueType UMaterialExpressionSubstrateVolumetric6AxisBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateVolumetric6AxisBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0:
		return MCT_Float3; // Albedo
	case 1:
		return MCT_Float3; // BakedScatteringABC
	case 2:
		return MCT_Float3; // BakedScatteringDEF
	case 3:
		return MCT_Float3; // AAxis
	case 4:
		return MCT_Float3; // BAxis
	case 5:
		return MCT_Float3; // CAxis
	case 6:
		return MCT_Float3; // DAxis
	case 7:
		return MCT_Float3; // EAxis
	case 8:
		return MCT_Float3; // FAxis
	case 9:
		return MCT_Float1; // PhaseG
	case 10:
		return MCT_Float3; // EnvLightingNormalOverride
	case 11:
		return MCT_Float3; // EnvLightingMultipleScatteringFactor
	case 12:
		return MCT_Float1; // EnvLightingSharpness
	case 13:
		return MCT_Float3; // Emissive Color
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateVolumetric6AxisBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

#undef LOCTEXT_NAMESPACE
