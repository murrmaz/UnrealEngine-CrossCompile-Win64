// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

/*=============================================================================
	MaterialExpressionSubstrate.cpp - Substrate material expressions implementation.
=============================================================================*/

#include "Materials/MaterialExpressionSubstrateEngineTypes.h"
#include "EdGraph/EdGraphNode.h"
#include "Materials/HLSLMaterialTranslator.h"
#include "Materials/MaterialExpressionGraphData.h"
#include "Engine/SubsurfaceProfile.h"
#include "Engine/SpecularProfile.h"
#include "Engine/ToonProfile.h"

#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "SubstrateMaterial.h"
#include "SubstrateTranslatorCommon.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionMakeMaterialAttributes.h"
#include "Materials/MaterialExpressionParameter.h"
#include "Materials/MaterialExpressionSetMaterialAttributes.h"
#include "Materials/SubstrateExpressionTranslation.h"
#if WITH_EDITORONLY_DATA
#include "Materials/MaterialBuildData.h"
#endif
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MaterialExpressionSubstrateEngineTypes)

#define LOCTEXT_NAMESPACE "MaterialExpressionSubstrate"

///////////////////////////////////////////////////////////////////////////////
// Substrate

#if WITH_EDITOR
static int32 SubstrateBlendNormal(class FMaterialCompiler* Compiler, int32 NormalCodeChunk0, int32 NormalCodeChunk1, int32 MixCodeChunk)
{
	int32 SafeMixCodeChunk = Compiler->Saturate(MixCodeChunk);
	int32 LerpedNormal = Compiler->Lerp(NormalCodeChunk0, NormalCodeChunk1, SafeMixCodeChunk);
	int32 BlendedNormalCodeChunk = Compiler->Div(LerpedNormal, Compiler->SquareRoot(Compiler->Dot(LerpedNormal, LerpedNormal)));
	return BlendedNormalCodeChunk;
}

#endif // WITH_EDITOR

#if WITH_EDITOR

// Optionnaly cast CodeChunk type to non-LWC type. 
// Input can be built of WorldPosition data, which would force the derived data to have LWC type 
// creating issues, as Substrate functions' inputs don't support LWC
static int32 CastToNonLWCType(class FMaterialCompiler* Compiler, int32 CodeChunk)
{
	EMaterialValueType Type = Compiler->GetType(CodeChunk);
	if (IsLWCType(Type))
	{
		Type = MakeNonLWCType(Type);
		CodeChunk = Compiler->ValidCast(CodeChunk, Type);
	}
	return CodeChunk;
}

// The compilation of an expression can sometimes lead to a INDEX_NONE code chunk when editing material graphs 
// or when the node is inside a material function, linked to an input pin of the material function and that input is not plugged in to anything.
// But for normals or tangents, Substrate absolutely need a valid code chunk to de-duplicate when stored in memory. 
// Also, we want all our nodes to have default, as that is needed when creating BSDF, when registering code chunk representing material topology.
static int32 CompileWithDefaultFloat1(class FMaterialCompiler* Compiler, FExpressionInput& Input, float X, const FScalarMaterialInput* RootNodeInput = nullptr)
{
	int32 DefaultCodeChunk = Compiler->Constant(X);
	if (RootNodeInput && RootNodeInput->UseConstant)
	{
		DefaultCodeChunk = Compiler->Constant(RootNodeInput->Constant);
	}
	int32 CodeChunk = Input.GetTracedInput().Expression ? Input.Compile(Compiler) : DefaultCodeChunk;
	CodeChunk = CastToNonLWCType(Compiler, CodeChunk);
	return CodeChunk == INDEX_NONE ? DefaultCodeChunk : CodeChunk;
}
static int32 CompileWithDefaultFloat2(class FMaterialCompiler* Compiler, FExpressionInput& Input, float X, float Y, const FVector2MaterialInput* RootNodeInput = nullptr)
{
	int32 DefaultCodeChunk = Compiler->Constant2(X, Y);
	if (RootNodeInput && RootNodeInput->UseConstant)
	{
		DefaultCodeChunk = Compiler->Constant2(RootNodeInput->Constant.X, RootNodeInput->Constant.Y);
	}
	int32 CodeChunk = Input.GetTracedInput().Expression ? Input.Compile(Compiler) : DefaultCodeChunk;
	CodeChunk = CastToNonLWCType(Compiler, CodeChunk);
	return CodeChunk == INDEX_NONE ? DefaultCodeChunk : CodeChunk;
}
static int32 CompileWithDefaultFloat3(class FMaterialCompiler* Compiler, FExpressionInput& Input, float X, float Y, float Z, const FColorMaterialInput* RootNodeInput = nullptr)
{
	int32 DefaultCodeChunk = Compiler->Constant3(X, Y, Z);
	if (RootNodeInput && RootNodeInput->UseConstant)
	{
		DefaultCodeChunk = Compiler->Constant3(RootNodeInput->Constant.R, RootNodeInput->Constant.G, RootNodeInput->Constant.B);
	}
	int32 CodeChunk = Input.GetTracedInput().Expression ? Input.Compile(Compiler) : DefaultCodeChunk;
	CodeChunk = CastToNonLWCType(Compiler, CodeChunk);
	return CodeChunk == INDEX_NONE ? DefaultCodeChunk : CodeChunk;
}
static int32 CompileWithDefaultNormalWS(class FMaterialCompiler* Compiler, FExpressionInput& Input, bool bConvertToRequestedSpace = true)
{
	if (Input.GetTracedInput().Expression != nullptr)
	{
		int32 NormalCodeChunk = Input.Compile(Compiler);

		if (NormalCodeChunk == INDEX_NONE)
		{
			// Nothing is plug in from the linked input, so specify world space normal the BSDF node expects.
			return Compiler->VertexNormal();
		}

		// Ensure the normal has always a valid float3 type
		NormalCodeChunk = Compiler->ForceCast(NormalCodeChunk, MCT_Float3, MFCF_ExactMatch | MFCF_ReplicateValue);
		NormalCodeChunk = CastToNonLWCType(Compiler, NormalCodeChunk);
		NormalCodeChunk = NormalCodeChunk == INDEX_NONE ? Compiler->VertexNormal() : NormalCodeChunk;

		// Transform into world space normal if needed. BSDF nodes always expects world space normal as input.
		return bConvertToRequestedSpace ? Compiler->TransformNormalFromRequestedBasisToWorld(NormalCodeChunk) : NormalCodeChunk;
	}
	// Nothing is plug in on the BSDF node, so specify world space normal the node expects.
	return Compiler->VertexNormal();
}
static int32 CompileWithDefaultTangentWS(class FMaterialCompiler* Compiler, FExpressionInput& Input, bool bConvertToRequestedSpace = true)
{
	if (Input.GetTracedInput().Expression != nullptr)
	{
		int32 TangentCodeChunk = Input.Compile(Compiler);

		if (TangentCodeChunk == INDEX_NONE)
		{
			// Nothing is plug in from the linked input, so specify world space tangent the BSDF node expects.
			return Compiler->VertexTangent();
		}

		// Ensure the tangent has always a valid float3 type
		TangentCodeChunk = Compiler->ForceCast(TangentCodeChunk, MCT_Float3, MFCF_ExactMatch | MFCF_ReplicateValue);

		// Transform into world space tangent if needed. BSDF nodes always expects world space tangent as input.
		return bConvertToRequestedSpace ? Compiler->TransformNormalFromRequestedBasisToWorld(TangentCodeChunk) : TangentCodeChunk;
	}
	// Nothing is plug in on the BSDF node, so specify world space tangent the node expects.
	return Compiler->VertexTangent();
}

static int32 CreateSubsurfaceProfileParameter(class FMaterialCompiler* Compiler, USubsurfaceProfile* InProfile)
{
	check(InProfile);
	const FName SubsurfaceProfileParameterName = SubsurfaceProfile::CreateSubsurfaceProfileParameterName(InProfile);
	const int32 SSSProfileCodeChunk = Compiler->ForceCast(Compiler->ScalarParameter(SubsurfaceProfileParameterName, 1.0f), MCT_Float1);
	return SSSProfileCodeChunk;
}

static int32 CreateDefaultSubsurfaceProfileParameter(class FMaterialCompiler* Compiler)
{
	const int32 SSSProfileCodeChunk = Compiler->ForceCast(Compiler->ScalarParameter(UE::Materials::GetSubsurfaceProfileParameterName(), 1.0f), MCT_Float1);
	return SSSProfileCodeChunk;
}



UMaterialExpressionSubstrateShadingModels::UMaterialExpressionSubstrateShadingModels(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate Conversion", "Substrate Conversion")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);
#endif
}

FExpressionInput* UMaterialExpressionSubstrateShadingModels::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return &BaseColor;
	case 1: return &Metallic;
	case 2: return &Specular;
	case 3: return &Roughness;
	case 4: return &Anisotropy;
	case 5: return &EmissiveColor;
	case 6: return &Normal;
	case 7: return &Tangent;
	case 8: return &SubSurfaceColor;
	case 9: return &ClearCoat;
	case 10: return &ClearCoatRoughness;
	case 11: return &Opacity;
	case 12: return &TransmittanceColor;
	case 13: return &WaterScatteringCoefficients;
	case 14: return &WaterAbsorptionCoefficients;
	case 15: return &WaterPhaseG;
	case 16: return &ColorScaleBehindWater;
	case 17: return &ClearCoatNormal;
	case 18: return &CustomTangent;
	case 19: return &ThinTranslucentSurfaceCoverage;
	case 20: return &ShadingModel;
	default: return nullptr;
	}
}

#define LEGACY_DIRECT_ATTRIBUTE_MAPPING(CodeChunkResult, MaterialProperty, Code)	Compiler->PushMaterialAttribute(FMaterialAttributeDefinitionMap::GetID(MaterialProperty));\
																					int32 CodeChunkResult = Code;\
																					Compiler->PopMaterialAttribute();


int32 FMaterialExpressionSubstrateShadingModelsTranslation::CompileCommon(class FMaterialCompiler* Compiler,
	FExpressionInput& BaseColor, FExpressionInput& Specular, FExpressionInput& Metallic, FExpressionInput& Roughness, FExpressionInput& EmissiveColor,
	FExpressionInput& Opacity, FExpressionInput& SubSurfaceColor, FExpressionInput& ClearCoat, FExpressionInput& ClearCoatRoughness,
	FExpressionInput& ShadingModel, TEnumAsByte<enum EMaterialShadingModel> ShadingModelOverride,
	FExpressionInput& TransmittanceColor, FExpressionInput& ThinTranslucentSurfaceCoverage,
	FExpressionInput& WaterScatteringCoefficients, FExpressionInput& WaterAbsorptionCoefficients, FExpressionInput& WaterPhaseG, FExpressionInput& ColorScaleBehindWater,
	const bool bHasAnisotropy, FExpressionInput& Anisotropy,
	FExpressionInput& Normal, FExpressionInput& Tangent,
	FExpressionInput& ClearCoatNormal, FExpressionInput& CustomTangent,
	const bool bHasSSS, USubsurfaceProfile* SSSProfile,
	const UMaterialEditorOnlyData* EditorOnlyData)
{
	LEGACY_DIRECT_ATTRIBUTE_MAPPING(RoughnessCodeChunk, MP_Roughness, CompileWithDefaultFloat1(Compiler, Roughness, 0.5f, EditorOnlyData ? &EditorOnlyData->Roughness : nullptr));
	LEGACY_DIRECT_ATTRIBUTE_MAPPING(AnisotropyCodeChunk, MP_Anisotropy, CompileWithDefaultFloat1(Compiler, Anisotropy, 0.0f, EditorOnlyData ? &EditorOnlyData->Anisotropy : nullptr));

	// Regular normal basis
	LEGACY_DIRECT_ATTRIBUTE_MAPPING(NormalCodeChunk, MP_Normal, CompileWithDefaultNormalWS(Compiler, Normal));

	// When computing NormalCodeChunk, we invoke TransformNormalFromRequestedBasisToWorld which requires input to be float or float3.
	// Certain material do not respect this requirement. We handle here a simple recovery when source material doesn't have a valid 
	// normal (e.g., vec2 normal), and avoid crashing the material compilation. The error will still be reported by the compiler up 
	// to the user, but the compilation will succeed.
	if (NormalCodeChunk == INDEX_NONE) { NormalCodeChunk = Compiler->VertexNormal(); }

	int32 TangentCodeChunk = INDEX_NONE;
	if (bHasAnisotropy)
	{
		LEGACY_DIRECT_ATTRIBUTE_MAPPING(TangentCodeChunkTmp, MP_Tangent, CompileWithDefaultTangentWS(Compiler, Tangent));
		TangentCodeChunk = TangentCodeChunkTmp;
	}
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, TangentCodeChunk);
	const FString BasisIndexMacro = Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis);

	const bool bHasCoatNormal = ClearCoatNormal.IsConnected();
	// Clear coat normal basis
	int32 ClearCoat_NormalCodeChunk = INDEX_NONE;
	int32 ClearCoat_TangentCodeChunk = INDEX_NONE;
	FString ClearCoat_BasisIndexMacro;
	FSubstrateRegisteredSharedLocalBasis ClearCoat_NewRegisteredSharedLocalBasis;
	if (bHasCoatNormal)
	{
		ClearCoat_NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, ClearCoatNormal);
		ClearCoat_TangentCodeChunk = TangentCodeChunk;
		ClearCoat_NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, ClearCoat_NormalCodeChunk, ClearCoat_TangentCodeChunk);
		ClearCoat_BasisIndexMacro = Compiler->GetSubstrateSharedLocalBasisIndexMacro(ClearCoat_NewRegisteredSharedLocalBasis);
	}
	else
	{
		ClearCoat_NormalCodeChunk = NormalCodeChunk;
		ClearCoat_TangentCodeChunk = TangentCodeChunk;
		ClearCoat_NewRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
		ClearCoat_BasisIndexMacro = BasisIndexMacro;
	}

	// Custom tangent. No need to register it as a local basis, as it is only used for eye shading internal conversion
	int32 CustomTangent_TangentCodeChunk = INDEX_NONE;
	const bool bHasCustomTangent = CustomTangent.IsConnected();
	if (bHasCustomTangent)
	{
		// Legacy code doesn't do tangent <-> world basis conversion on tangent output, when provided.
		CustomTangent_TangentCodeChunk = CompileWithDefaultNormalWS(Compiler, CustomTangent, false /*bConvertToRequestedSpace*/);
	}
	else
	{
		CustomTangent_TangentCodeChunk = NormalCodeChunk;
	}

	int32 SSSProfileCodeChunk = INDEX_NONE;
	if (bHasSSS && SSSProfile)
	{
		SSSProfileCodeChunk = CreateSubsurfaceProfileParameter(Compiler, SSSProfile);
	}
	else
	{
		SSSProfileCodeChunk = CreateDefaultSubsurfaceProfileParameter(Compiler);
	}

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	int32 OpacityCodeChunk = INDEX_NONE;
	const float DefaultOpacity = 1.0f;
	if (!Compiler->SubstrateSkipsOpacityEvaluation())
	{
		// We evaluate opacity only for shading models and blending mode requiring it.
		// For instance, a translucent shader reading depth for soft fading should no evaluate opacity when an instance forces an opaque mode.
		LEGACY_DIRECT_ATTRIBUTE_MAPPING(OpacityCodeChunkTmp, MP_Opacity, CompileWithDefaultFloat1(Compiler, Opacity, DefaultOpacity, EditorOnlyData ? &EditorOnlyData->Opacity : nullptr));
		OpacityCodeChunk = OpacityCodeChunkTmp;
	}
	if(OpacityCodeChunk == INDEX_NONE)
	{
		OpacityCodeChunk = Compiler->Constant(DefaultOpacity);
	}

	LEGACY_DIRECT_ATTRIBUTE_MAPPING(EmissiveCodeChunk, MP_EmissiveColor, CompileWithDefaultFloat3(Compiler, EmissiveColor, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr));

	LEGACY_DIRECT_ATTRIBUTE_MAPPING(BaseColorCodeChunk, MP_BaseColor, CompileWithDefaultFloat3(Compiler, BaseColor, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->BaseColor : nullptr));
	LEGACY_DIRECT_ATTRIBUTE_MAPPING(SpecularChunk, MP_Specular, CompileWithDefaultFloat1(Compiler, Specular, 0.5f, EditorOnlyData ? &EditorOnlyData->Specular: nullptr));
	LEGACY_DIRECT_ATTRIBUTE_MAPPING(MetallicCodeChunk, MP_Metallic, CompileWithDefaultFloat1(Compiler, Metallic, 0.0f, EditorOnlyData ? &EditorOnlyData->Metallic : nullptr));

	LEGACY_DIRECT_ATTRIBUTE_MAPPING(SubSurfaceColorCodeChunk, MP_SubsurfaceColor, CompileWithDefaultFloat3(Compiler, SubSurfaceColor, 1.0f, 1.0f, 1.0f, EditorOnlyData ? &EditorOnlyData->SubsurfaceColor : nullptr));

	LEGACY_DIRECT_ATTRIBUTE_MAPPING(ClearCoatCodeChunk, MP_CustomData0, CompileWithDefaultFloat1(Compiler, ClearCoat, 1.0f, EditorOnlyData ? &EditorOnlyData->ClearCoat : nullptr));
	LEGACY_DIRECT_ATTRIBUTE_MAPPING(ClearCoatRoughnessCodeChunk, MP_CustomData1, CompileWithDefaultFloat1(Compiler, ClearCoatRoughness, 0.1f, EditorOnlyData ? &EditorOnlyData->ClearCoatRoughness: nullptr));

	int32 ShadingModelCodeChunk = ShadingModel.IsConnected() ? CompileWithDefaultFloat1(Compiler, ShadingModel, float(MSM_DefaultLit)) : Compiler->Constant(float(ShadingModelOverride));
	int32 ShadingModelCount = Compiler->GetMaterialShadingModels().CountShadingModels();
	const bool bHasDynamicShadingModels = ShadingModelCount > 1;
	int32 OutputCodeChunk = Compiler->SubstrateConversionFromLegacy(
		bHasDynamicShadingModels,
		// Metalness workflow
		BaseColorCodeChunk,
		SpecularChunk,
		MetallicCodeChunk,
		// Roughness
		RoughnessCodeChunk,
		AnisotropyCodeChunk,
		// SSS
		SubSurfaceColorCodeChunk,
		SSSProfileCodeChunk != INDEX_NONE ? SSSProfileCodeChunk : Compiler->Constant(0.0f),
		// Clear Coat / Custom
		ClearCoatCodeChunk,
		ClearCoatRoughnessCodeChunk,
		// Misc
		EmissiveCodeChunk,
		OpacityCodeChunk,
		CompileWithDefaultFloat3(Compiler, TransmittanceColor, 0.5f, 0.5f, 0.5f),
		CompileWithDefaultFloat1(Compiler, ThinTranslucentSurfaceCoverage, 1.0f),
		// Water
		CompileWithDefaultFloat3(Compiler, WaterScatteringCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Compiler, WaterAbsorptionCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, WaterPhaseG, 0.0f),
		CompileWithDefaultFloat3(Compiler, ColorScaleBehindWater, 1.0f, 1.0f, 1.0f),
		// Shading model
		ShadingModelCodeChunk,
		NormalCodeChunk,
		TangentCodeChunk,
		BasisIndexMacro,
		ClearCoat_NormalCodeChunk,
		ClearCoat_TangentCodeChunk,
		ClearCoat_BasisIndexMacro,
		CustomTangent_TangentCodeChunk,
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

int32 FMaterialExpressionSubstrateShadingModelsTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateShadingModels& ShadingModels = GetOwner();

	return FMaterialExpressionSubstrateShadingModelsTranslation::CompileCommon(Compiler,
		ShadingModels.BaseColor, ShadingModels.Specular, ShadingModels.Metallic, ShadingModels.Roughness, ShadingModels.EmissiveColor,
		ShadingModels.Opacity, ShadingModels.SubSurfaceColor, ShadingModels.ClearCoat, ShadingModels.ClearCoatRoughness,
		ShadingModels.ShadingModel, ShadingModels.ShadingModelOverride,
		ShadingModels.TransmittanceColor, ShadingModels.ThinTranslucentSurfaceCoverage,
		ShadingModels.WaterScatteringCoefficients, ShadingModels.WaterAbsorptionCoefficients, ShadingModels.WaterPhaseG, ShadingModels.ColorScaleBehindWater,
		ShadingModels.HasAnisotropy(), ShadingModels.Anisotropy,
		ShadingModels.Normal, ShadingModels.Tangent,
		ShadingModels.ClearCoatNormal, ShadingModels.CustomTangent,
		ShadingModels.HasSSS(), ShadingModels.SubsurfaceProfile);
}


void UMaterialExpressionSubstrateShadingModels::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode;
	if (GraphNode && PropertyChangedEvent.Property != nullptr)
	{
		GraphNode->ReconstructNode();
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionSubstrateShadingModels::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Shading Models"));
}

EMaterialValueType UMaterialExpressionSubstrateShadingModels::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateShadingModels::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)	   return MCT_Float3; // BaseColor
	else if (InputIndex == 1)  return MCT_Float1; // Metallic
	else if (InputIndex == 2)  return MCT_Float1; // Specular
	else if (InputIndex == 3)  return MCT_Float1; // Roughness
	else if (InputIndex == 4)  return MCT_Float1; // Anisotropy
	else if (InputIndex == 5)  return MCT_Float3; // EmissiveColor
	else if (InputIndex == 6)  return MCT_Float3; // Normal
	else if (InputIndex == 7)  return MCT_Float3; // Tangent
	else if (InputIndex == 8)  return MCT_Float3; // SubSurfaceColor
	else if (InputIndex == 9)  return MCT_Float1; // ClearCoat/Custom0
	else if (InputIndex == 10) return MCT_Float1; // ClearCoatRoughness/Custom1
	else if (InputIndex == 11) return MCT_Float1; // Opacity
	else if (InputIndex == 12) return MCT_Float3; // TransmittanceColor
	else if (InputIndex == 13) return MCT_Float3; // WaterScatteringCoefficients
	else if (InputIndex == 14) return MCT_Float3; // WaterAbsorptionCoefficients
	else if (InputIndex == 15) return MCT_Float1; // WaterPhaseG
	else if (InputIndex == 16) return MCT_Float3; // ColorScaleBehindWater
	else if (InputIndex == 17) return MCT_Float3; // ClearCoatNormal / IrisNormal
	else if (InputIndex == 18) return MCT_Float3; // CustomTangent
	else if (InputIndex == 19) return MCT_Float1; // ThinTranslucentSurfaceCoverage
	else if (InputIndex == 20) return MCT_ShadingModel; // ShadingModel
	else if (InputIndex == 21) return MCT_ShadingModel; // EMaterialShadingModel with ShowAsInputPin seems to always show at the bottom

	check(false);
	return MCT_Float1;
}

FName UMaterialExpressionSubstrateShadingModels::GetInputName(int32 InputIndex) const
{
	const bool bShadingModelFromExpression = ShadingModel.IsConnected();

	if (InputIndex == 0)		return TEXT("BaseColor");
	else if (InputIndex == 1)	return TEXT("Metallic");
	else if (InputIndex == 2)	return TEXT("Specular");
	else if (InputIndex == 3)	return TEXT("Roughness");
	else if (InputIndex == 4)	return TEXT("Anisotropy");
	else if (InputIndex == 5)	return TEXT("Emissive Color");
	else if (InputIndex == 6)	return TEXT("Normal");
	else if (InputIndex == 7)	return TEXT("Tangent");
	else if (InputIndex == 8)
	{
		if (!bShadingModelFromExpression && ShadingModelOverride == MSM_Cloth)
		{
			return TEXT("Fuzz Color");
		}
		return TEXT("Subsurface Color");
	}
	else if (InputIndex == 9)
	{
		if (!bShadingModelFromExpression)
		{
			if (ShadingModelOverride == MSM_Cloth)
			{
				return TEXT("Fuzz Amount");
			}
			else if (ShadingModelOverride == MSM_Eye)
			{
				return TEXT("Iris Mask");
			}
			else if (ShadingModelOverride == MSM_Hair)
			{
				return TEXT("Backlit");
			}
			else if (ShadingModelOverride == MSM_ClearCoat)
			{
				return TEXT("Clear Coat");
			}
			return TEXT("Unused");
		}
		return TEXT("Custom0");
	}
	else if (InputIndex == 10)
	{
		if (!bShadingModelFromExpression)
		{
			if (ShadingModelOverride == MSM_Eye)
			{
				return TEXT("Iris Distance");
			}
			else if (ShadingModelOverride == MSM_ClearCoat)
			{
				return TEXT("Clear Coat Roughness");
			}
			return TEXT("Unused");
		}
		return TEXT("Custom1");
	}
	else if (InputIndex == 11)	return TEXT("Opacity");
	else if (InputIndex == 12)	return TEXT("Thin Translucent Transmittance Color");
	else if (InputIndex == 13)	return TEXT("Water Scattering Coefficients");
	else if (InputIndex == 14)	return TEXT("Water Absorption Coefficients");
	else if (InputIndex == 15)	return TEXT("Water Phase G");
	else if (InputIndex == 16)	return TEXT("Color Scale BehindWater");
	else if (InputIndex == 17)
	{
		if (!bShadingModelFromExpression && ShadingModelOverride == MSM_ClearCoat)
		{
			return TEXT("Clear Coat Bottom Normal");
		}
		else if (!bShadingModelFromExpression && ShadingModelOverride == MSM_Eye)
		{
			return TEXT("Iris Normal");
		}
		return TEXT("Unused");
	}
	else if (InputIndex == 18)
	{
		if (!bShadingModelFromExpression && ShadingModelOverride == MSM_Eye)
		{
			return TEXT("Iris Tangent");
		}
		return TEXT("Custom Tangent");
	}
	else if (InputIndex == 19)	return TEXT("Thin Translucent Surface Coverage");
	else if (InputIndex == 20)	return TEXT("Single Shading Model");
	else if (InputIndex == 21)	return TEXT("Shading Model From Expression");
	return TEXT("Unknown");
}

void UMaterialExpressionSubstrateShadingModels::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex == 0)
	{
		OutToolTip.Add(TEXT("TT Ouput"));
		return;
	}
	Super::GetConnectorToolTip(InputIndex, INDEX_NONE, OutToolTip);
}

bool UMaterialExpressionSubstrateShadingModels::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

void FMaterialExpressionSubstrateShadingModelsTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateShadingModels& ShadingModels = GetOwner();

	// Track connected input
	if (ShadingModels.BaseColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_BaseColor); }
	if (ShadingModels.Metallic.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Metallic); }
	if (ShadingModels.Specular.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Specular); }
	if (ShadingModels.Roughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (ShadingModels.Anisotropy.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Anisotropy); }
	if (ShadingModels.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	if (ShadingModels.Normal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); }
	if (ShadingModels.Tangent.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Tangent); }
	if (ShadingModels.SubSurfaceColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_SubsurfaceColor); }
	if (ShadingModels.ClearCoat.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_CustomData0); }
	if (ShadingModels.ClearCoatRoughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_CustomData1); }
	if (ShadingModels.Opacity.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Opacity); }

	if (ShadingModels.ShadingModel.IsConnected())
	{
		SubstrateMaterialInfo.AddPropertyConnected(MP_ShadingModel);

		// If the ShadingModel pin is plugged in, we must use a shading model from expression path.
		SubstrateMaterialInfo.SetShadingModelFromExpression(true);
	}
	else
	{
		// If the ShadingModel pin is NOT plugged in, we simply use the shading model selected on the root node drop box.
		if (ShadingModels.ShadingModelOverride == MSM_Unlit) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Unlit); }
		if (ShadingModels.ShadingModelOverride == MSM_DefaultLit) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_DefaultLit); }
		if (ShadingModels.ShadingModelOverride == MSM_Subsurface) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceWrap); }
		if (ShadingModels.ShadingModelOverride == MSM_PreintegratedSkin) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceWrap); }
		if (ShadingModels.ShadingModelOverride == MSM_ClearCoat) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_ClearCoat); }
		if (ShadingModels.ShadingModelOverride == MSM_SubsurfaceProfile) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceProfile); }
		if (ShadingModels.ShadingModelOverride == MSM_TwoSidedFoliage) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceThinTwoSided); }
		if (ShadingModels.ShadingModelOverride == MSM_Hair) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Hair); }
		if (ShadingModels.ShadingModelOverride == MSM_Cloth) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Cloth); }
		if (ShadingModels.ShadingModelOverride == MSM_Eye) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Eye); }
		if (ShadingModels.ShadingModelOverride == MSM_SingleLayerWater) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SingleLayerWater); }
		if (ShadingModels.ShadingModelOverride == MSM_ThinTranslucent) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_ThinTranslucent); }
	}

	if (ShadingModels.SubsurfaceProfile)
	{
		SubstrateMaterialInfo.AddSubsurfaceProfile(ShadingModels.SubsurfaceProfile);
	}
}

static void AppendLegacyShadingModelToBSDFFeature(const FMaterialShadingModelField& ShadingModels, const bool bAnisotropyEnabled, ESubstrateBsdfFeature& BsdfFeatures)
{
	if (ShadingModels.HasShadingModel(MSM_Eye))			{ BsdfFeatures |= ESubstrateBsdfFeature::Eye; }
	if (ShadingModels.HasShadingModel(MSM_Hair))		{ BsdfFeatures |= ESubstrateBsdfFeature::Hair; }
	if (ShadingModels.HasShadingModel(MSM_Cloth))		{ BsdfFeatures |= ESubstrateBsdfFeature::Fuzz; }
	if (ShadingModels.HasShadingModel(MSM_ClearCoat))	{ BsdfFeatures |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; }

	if (ShadingModels.HasShadingModel(MSM_Subsurface) || ShadingModels.HasShadingModel(MSM_SubsurfaceProfile) ||
		ShadingModels.HasShadingModel(MSM_TwoSidedFoliage) || ShadingModels.HasShadingModel(MSM_Eye) ||
		ShadingModels.HasShadingModel(MSM_PreintegratedSkin))
	{
		BsdfFeatures |= ESubstrateBsdfFeature::SSS;
	}

	if (bAnisotropyEnabled && (ShadingModels.HasShadingModel(MSM_DefaultLit) || ShadingModels.HasShadingModel(MSM_ClearCoat)))
	{
		BsdfFeatures |= ESubstrateBsdfFeature::Anisotropy;
	}
}

FSubstrateOperator* UMaterialExpressionSubstrateShadingModels::SubstrateGenerateMaterialTopologyTreeCommon(
	class FMaterialCompiler* Compiler, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex,
	const FExpressionInput& EmissiveColor,
	const FExpressionInput& Anisotropy,
	const FExpressionInput& ClearCoatNormal,
	const FExpressionInput& CustomTangent,
	const FExpressionInput& ShadingModel)
{
	return SubstrateGenerateMaterialTopologyTreeCommon(
		Compiler->GetSubstrateTranslatorData(), ThisExpressionGuid, Parent, OutputIndex,
		EmissiveColor,
		Anisotropy,
		ClearCoatNormal,
		CustomTangent,
		ShadingModel);
}

FSubstrateOperator* UMaterialExpressionSubstrateShadingModels::SubstrateGenerateMaterialTopologyTreeCommon(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex,
	const FExpressionInput& EmissiveColor,
	const FExpressionInput& Anisotropy,
	const FExpressionInput& ClearCoatNormal,
	const FExpressionInput& CustomTangent,
	const FExpressionInput& ShadingModel)
{
	// Note Thickness has no meaning/usage in the context of SubstrateLegacyConversionNode
	int32 ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();

	auto AddDefaultWorstCase = [&](ESubstrateBsdfFeature In)
	{
		FSubstrateOperator& SlabOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
		SlabOperator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
		SlabOperator.BSDFFeatures = In | (Anisotropy.IsConnected() ? ESubstrateBsdfFeature::Anisotropy : ESubstrateBsdfFeature::None);
		SlabOperator.SubSurfaceType = uint8(EMaterialSubSurfaceType::MSS_None);
		SlabOperator.bBSDFWritesEmissive = EmissiveColor.IsConnected();
		SlabOperator.ThicknessIndex = ThicknessIndex;

		return &SlabOperator;
	};

	// Get the shading models resulting from the UMaterial::RebuildShadingModelField().
	FMaterialShadingModelField ShadingModels = SubstrateTranslatorData.GetMaterialShadingModels();

	bool bEyeIrisNormalPluggedIn = ClearCoatNormal.IsConnected();
	bool bEyeIrisTangentPluggedIn = CustomTangent.IsConnected();
	auto ApplyEyeIrisUsedFeatures = [&](FSubstrateOperator* Operator)
	{
		if (bEyeIrisNormalPluggedIn)	Operator->BSDFFeatures |= ESubstrateBsdfFeature::EyeIrisNormalPluggedIn;
		if (bEyeIrisTangentPluggedIn)	Operator->BSDFFeatures |= ESubstrateBsdfFeature::EyeIrisTangentPluggedIn;
	};

	// Logic about shading models and complexity should match UMaterialExpressionSubstrateShadingModels::Compile.
	const bool bHasShadingModelFromExpression = ShadingModel.IsConnected(); // We keep HasShadingModelFromExpression in case all shading models cannot be safely recovered from material functions.
	if ((ShadingModels.CountShadingModels() > 1) || bHasShadingModelFromExpression)
	{
		// Special case for unlit only material to get fast path
		if (ShadingModels.HasOnlyShadingModel(MSM_Unlit))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
			Operator.ThicknessIndex = ThicknessIndex;
			return &Operator;
		}

		// Be sure to track eye/hair feature, even though they are not part of Slab BSDF. This is important later for issuing 
		// the correct material complexity, as hair/eye requires 'complex' complexity (not 'simple') for correct packing
		ESubstrateBsdfFeature BsdfFeatures = ESubstrateBsdfFeature::None;
		AppendLegacyShadingModelToBSDFFeature(ShadingModels, Anisotropy.IsConnected(), BsdfFeatures);

		FSubstrateOperator* Operator = AddDefaultWorstCase(BsdfFeatures);
		if (ShadingModels.HasShadingModel(MSM_Eye) || bHasShadingModelFromExpression)
		{
			ApplyEyeIrisUsedFeatures(Operator);
		}
		return Operator;
	}
	// else
	{
		check(ShadingModels.CountShadingModels() == 1);

		if (ShadingModels.HasShadingModel(MSM_Unlit))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
			Operator.ThicknessIndex = ThicknessIndex;
			Operator.bBSDFWritesEmissive = true;
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_DefaultLit))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::None);
		}
		else if (ShadingModels.HasShadingModel(MSM_ThinTranslucent))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::MFPPluggedIn);
		}
		else if (ShadingModels.HasShadingModel(MSM_SubsurfaceProfile))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_Subsurface))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_TwoSidedFoliage))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_PreintegratedSkin))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_Cloth))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::Fuzz);
		}
		else if (ShadingModels.HasShadingModel(MSM_ClearCoat))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
			Operator.ThicknessIndex = ThicknessIndex;
			Operator.BSDFFeatures = ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat | (Anisotropy.IsConnected() ? ESubstrateBsdfFeature::Anisotropy : ESubstrateBsdfFeature::None);
			Operator.bBSDFWritesEmissive = EmissiveColor.IsConnected();
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_Hair))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_HAIR;
			Operator.BSDFFeatures = ESubstrateBsdfFeature::Hair;
			Operator.ThicknessIndex = ThicknessIndex;
			Operator.bBSDFWritesEmissive = EmissiveColor.IsConnected();
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_Eye))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_EYE;
			Operator.BSDFFeatures = ESubstrateBsdfFeature::Eye;
			ApplyEyeIrisUsedFeatures(&Operator);

			Operator.ThicknessIndex = ThicknessIndex;
			Operator.bBSDFWritesEmissive = EmissiveColor.IsConnected();
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_SingleLayerWater))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER;
			Operator.ThicknessIndex = ThicknessIndex;
			Operator.bBSDFWritesEmissive = EmissiveColor.IsConnected();
			return &Operator;
		}

		check(false);
		static FSubstrateOperator DefaultOperatorOnError;
		return &DefaultOperatorOnError;
	}
}

FSubstrateOperator* FMaterialExpressionSubstrateShadingModelsTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateShadingModels& ShadingModels = GetOwner();

	return UMaterialExpressionSubstrateShadingModels::SubstrateGenerateMaterialTopologyTreeCommon(
		SubstrateTranslatorData, ShadingModels.MaterialExpressionGuid, Parent, OutputIndex,
		ShadingModels.EmissiveColor,
		ShadingModels.Anisotropy,
		ShadingModels.ClearCoatNormal,
		ShadingModels.CustomTangent,
		ShadingModels.ShadingModel);
}

bool UMaterialExpressionSubstrateShadingModels::HasSSS() const
{
	return SubsurfaceProfile != nullptr;
}

bool UMaterialExpressionSubstrateShadingModels::HasAnisotropy() const
{
	return Anisotropy.IsConnected();
}


int32 FMaterialExpressionSubstrateBSDFTranslation::CompilePreview(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateBSDF& BSDF = GetOwner();

	// Compile the SubstrateData output.
	int32 SubstrateDataCodeChunk = BSDF.Compile(Compiler, OutputIndex);
	// Convert the SubstrateData to a preview color.
	int32 PreviewCodeChunk = Compiler->SubstrateCompilePreview(SubstrateDataCodeChunk);
	return PreviewCodeChunk;
}

UMaterialExpressionSubstrateSlabBSDF::UMaterialExpressionSubstrateSlabBSDF(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, bUseSSSDiffusion(true)
	, SubSurfaceType(EMaterialSubSurfaceType::MSS_Diffusion)
{
	struct FConstructorStatics
	{
		FText NAME_Substrate;
		FConstructorStatics() : NAME_Substrate(LOCTEXT("Substrate BSDFs", "Substrate BSDFs")) { }
	};
	static FConstructorStatics ConstructorStatics;
	MenuCategories.Add(ConstructorStatics.NAME_Substrate);

	// Sanity check
	static_assert(MSS_MAX == SSS_TYPE_COUNT);
}

int32 FMaterialExpressionSubstrateSlabBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSlabBSDF& Slab = GetOwner();

	FGuid PathUniqueId = Compiler->SubstrateTreeStackGetPathUniqueId();
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(PathUniqueId);

	// We also cannot ignore the tangent when using the default Tangent because GetTangentBasis
	// used in SubstrateGetBSDFSharedBasis cannot be relied on for smooth tangent used for lighting on any mesh.
	const bool bHasAnisotropy = SubstrateOperator.Has(ESubstrateBsdfFeature::Anisotropy);

	int32 SSSProfileCodeChunk = INDEX_NONE;
	if (SubstrateOperator.Has(ESubstrateBsdfFeature::SSS) && Slab.SubsurfaceProfile)
	{
		SSSProfileCodeChunk = CreateSubsurfaceProfileParameter(Compiler, Slab.SubsurfaceProfile);
	}
	else
	{
		SSSProfileCodeChunk = CreateDefaultSubsurfaceProfileParameter(Compiler);
	}

	int32 SpecularProfileCodeChunk = INDEX_NONE;
	if (SubstrateOperator.Has(ESubstrateBsdfFeature::SpecularProfile))
	{
		const FName SpecularProfileParameterName = SpecularProfile::CreateSpecularProfileParameterName(Slab.SpecularProfile);
		SpecularProfileCodeChunk = Compiler->ForceCast(Compiler->ScalarParameter(SpecularProfileParameterName, 1.0f), MCT_Float1);
	}

	const float DefaultSpecular = 0.5f;
	const float DefaultF0 = Slab.DielectricSpecularToF0(DefaultSpecular);

	int32 NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, Slab.Normal);
	int32 TangentCodeChunk = bHasAnisotropy ? CompileWithDefaultTangentWS(Compiler, Slab.Tangent) : INDEX_NONE;
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, TangentCodeChunk);

	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	int32 ThicknesCodeChunk = INDEX_NONE;
	if (SubstrateOperator.ThicknessIndex != INDEX_NONE)
	{
		ThicknesCodeChunk = Compiler->SubstrateThicknessStackGetThicknessCode(SubstrateOperator.ThicknessIndex);
	}
	else
	{
		// Thickness is not tracked properly, this can happen when opening a material function in editor
		ThicknesCodeChunk = Compiler->Constant(SUBSTRATE_LAYER_DEFAULT_THICKNESS_CM);
	}
	check(ThicknesCodeChunk != INDEX_NONE);

	int32 DiffuseAlbedoCodeChunk = CompileWithDefaultFloat3(Compiler, Slab.DiffuseAlbedo, 0.18f, 0.18f, 0.18f);
	int32 F0CodeChunk = CompileWithDefaultFloat3(Compiler, Slab.F0, DefaultF0, DefaultF0, DefaultF0);
	int32 RoughnessCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.Roughness, 0.5f);
	int32 AnisotropyCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.Anisotropy, 0.0f);
	int32 F90CodeChunk = CompileWithDefaultFloat3(Compiler, Slab.F90, 1.0f, 1.0f, 1.0f);
	int32 SSSMFPCodeChunk = CompileWithDefaultFloat3(Compiler, Slab.SSSMFP, 0.0f, 0.0f, 0.0f);
	int32 SSSMFPScaleCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.SSSMFPScale, 1.0f);
	int32 SSSPhaseAnisotropyCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.SSSPhaseAnisotropy, 0.0f);
	int32 SecondRoughnessCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.SecondRoughness, 0.0f);
	int32 SecondRoughnessWeightCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.SecondRoughnessWeight, 0.0f);
	int32 FuzzAmountCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.FuzzAmount, 0.0f);
	int32 FuzzColorCodeChunk = CompileWithDefaultFloat3(Compiler, Slab.FuzzColor, 0.0f, 0.0f, 0.0f);
	int32 FuzzRoughnessCodeChunk = Slab.HasFuzzRoughness() ? CompileWithDefaultFloat1(Compiler, Slab.FuzzRoughness, 0.5f) : RoughnessCodeChunk;
	int32 GlintValueCodeChunk = CompileWithDefaultFloat1(Compiler, Slab.GlintValue, 1.0f);
	int32 GlintUVCodeChunk = CompileWithDefaultFloat2(Compiler, Slab.GlintUV, 0.0f, 0.0f);

	// Disable some features if requested by the simplification process
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::MFPPluggedIn) || Slab.SubSurfaceType == EMaterialSubSurfaceType::MSS_None)
	{
		SSSMFPCodeChunk = Compiler->Constant3(0.0f, 0.0f, 0.0f);
	}
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::EdgeColor))
	{
		F90CodeChunk = Compiler->Constant3(1.0f, 1.0f, 1.0f);
	}
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::Fuzz))
	{
		FuzzAmountCodeChunk = Compiler->Constant(0.0f);
	}
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat))
	{
		SecondRoughnessWeightCodeChunk = Compiler->Constant(0.0f);
	}
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::Anisotropy))
	{
		AnisotropyCodeChunk = Compiler->Constant(0.0f);
	}
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::Glint))
	{
		GlintValueCodeChunk = Compiler->Constant(1.0f);
	}
	if (!SubstrateOperator.Has(ESubstrateBsdfFeature::SpecularProfile))
	{
		SpecularProfileCodeChunk = INDEX_NONE;
	}

	int32 OutputCodeChunk = Compiler->SubstrateSlabBSDF(
		DiffuseAlbedoCodeChunk,
		F0CodeChunk,
		F90CodeChunk,
		RoughnessCodeChunk,
		AnisotropyCodeChunk,
		SSSProfileCodeChunk != INDEX_NONE ? SSSProfileCodeChunk : Compiler->Constant(0.0f),
		SSSMFPCodeChunk,
		SSSMFPScaleCodeChunk,
		SSSPhaseAnisotropyCodeChunk,
		Compiler->Constant(Slab.SubSurfaceType),
		CompileWithDefaultFloat3(Compiler, Slab.EmissiveColor, 0.0f, 0.0f, 0.0f),
		SecondRoughnessCodeChunk,
		SecondRoughnessWeightCodeChunk,
		Compiler->Constant(0.0f),										// SecondRoughnessAsSimpleClearCoat
		NormalCodeChunk,
		FuzzAmountCodeChunk,
		FuzzColorCodeChunk,
		FuzzRoughnessCodeChunk,
		ThicknesCodeChunk,
		GlintValueCodeChunk,
		GlintUVCodeChunk,
		SpecularProfileCodeChunk != INDEX_NONE ? SpecularProfileCodeChunk : Compiler->Constant(0.0f),
		SubstrateOperator.bIsBottom > 0 ? true : false, 				// bIsAtTheBottomOfTopology
		NormalCodeChunk,
		TangentCodeChunk,
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

FSubstrateMaterialComplexity UMaterialExpressionSubstrateSlabBSDF::GetHighestComplexity() const
{
	// This function returns the highest complexity of a materials.
	// It will be lowered depending on features enabled per platform.

	ESubstrateBsdfFeature FeatureMask = ESubstrateBsdfFeature::None;
	if (HasGlint()) 			{ FeatureMask |= ESubstrateBsdfFeature::Glint; } 
	if (HasAnisotropy()) 		{ FeatureMask |= ESubstrateBsdfFeature::Anisotropy; } 
	if (HasSpecularProfile()) 	{ FeatureMask |= ESubstrateBsdfFeature::SpecularProfile; } 
	if (HasEdgeColor()) 		{ FeatureMask |= ESubstrateBsdfFeature::EdgeColor; } 
	if (HasFuzz()) 				{ FeatureMask |= ESubstrateBsdfFeature::Fuzz; } 
	if (HasSecondRoughness()) 	{ FeatureMask |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; } 
	if (HasMFPPluggedIn()) 		{ FeatureMask |= ESubstrateBsdfFeature::MFPPluggedIn; } 
	if (HasSSS()) 				{ FeatureMask |= ESubstrateBsdfFeature::SSS; } 

	FSubstrateMaterialComplexity Out;
	Out.Reset();
	if (EnumHasAnyFlags(FeatureMask,ESubstrateBsdfFeature::ComplexSpecialMask))
	{
		Out.bIsComplexSpecial = true;
	}
	else if (EnumHasAnyFlags(FeatureMask,ESubstrateBsdfFeature::ComplexMask))
	{
		// Nothing
	}
	else if (EnumHasAnyFlags(FeatureMask,ESubstrateBsdfFeature::SingleMask))
	{
		Out.bIsSingle = true;
	}
	else
	{
		Out.bIsSimple = true;
	}

	return Out;
}

void UMaterialExpressionSubstrateSlabBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	// The node complexity is manually maintained to match FSubstrateCompilationContext::SubstrateGenerateDerivedMaterialOperatorData and shaders.
	OutCaptions.Add(TEXT("Substrate Slab BSDF - ") + FSubstrateMaterialComplexity::ToString(GetHighestComplexity().SubstrateMaterialType()));
}

void UMaterialExpressionSubstrateSlabBSDF::GetExpressionToolTip(TArray<FString>& OutToolTip)
{
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT0", "Substrate Slab BSDF")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT1", "Complexity = ")).ToString() + FSubstrateMaterialComplexity::ToString(GetHighestComplexity().SubstrateMaterialType()));
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT2", "The complexity represents the cost of the shading path (Lighting, Lumen, SSS) the material will follow:")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT3", " - Simple means the Slab only relies on Diffuse, F0 and Roughness. It will follow a fast shading path.")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT4", " - Single means the Slab uses more features such as F90, Fuzz, Second Roughness, MFP or SSS. It will follow a more expenssive shading path.")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT5", " - Complex means a Slab uses anisotropic lighting, with any of the previous features.")).ToString());
	OutToolTip.Add(FText(LOCTEXT("SlabNodeTT6", " - Complex Special means the Slab is using more advanced features such as glints or specular LUT. This is the most expenssive shading path.")).ToString());
}

EMaterialValueType UMaterialExpressionSubstrateSlabBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateSlabBSDF::GetInputValueType(int32 InputIndex)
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
		return MCT_Float3; // F90
	}
	else if (InputIndex == 3)
	{
		return MCT_Float1; // Roughness
	}
	else if (InputIndex == 4)
	{
		return MCT_Float1; // Anisotropy
	}
	else if (InputIndex == 5)
	{
		return MCT_Float3; // Normal
	}
	else if (InputIndex == 6)
	{
		return MCT_Float3; // Tangent
	}
	else if (InputIndex == 7)
	{
		return MCT_Float3; // SSSMFP
	}
	else if (InputIndex == 8)
	{
		return MCT_Float1; // SSSMFPScale
	}
	else if (InputIndex == 9)
	{
		return MCT_Float1; // SSSPhaseAniso
	}
	else if (InputIndex == 10)
	{
		return MCT_Float3; // Emissive Color
	}
	else if (InputIndex == 11)
	{
		return MCT_Float1; // SecondRoughness
	}
	else if (InputIndex == 12)
	{
		return MCT_Float1; // SecondRoughnessWeight
	}
	else if (InputIndex == 13)
	{
		return MCT_Float1; // FuzzRoughness
	}
	else if (InputIndex == 14)
	{
		return MCT_Float1; // FuzzAmount
	}
	else if (InputIndex == 15)
	{
		return MCT_Float3; // FuzzColor
	}
	else if (InputIndex == 16)
	{
		return MCT_Float; // GlintValue
	}
	else if (InputIndex == 17)
	{
		return MCT_Float2; // GlintUV
	}

	check(false);
	return MCT_Float1;
}

FName UMaterialExpressionSubstrateSlabBSDF::GetInputName(int32 InputIndex) const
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
		return  TEXT("F90");
	}
	else if (InputIndex == 3)
	{
		return TEXT("Roughness");
	}
	else if (InputIndex == 4)
	{
		return TEXT("Anisotropy");
	}
	else if (InputIndex == 5)
	{
		return TEXT("Normal");
	}
	else if (InputIndex == 6)
	{
		return TEXT("Tangent");
	}
	else if (InputIndex == 7)
	{
		return TEXT("SSS MFP");
	}
	else if (InputIndex == 8)
	{
		return TEXT("SSS MFP Scale");
	}
	else if (InputIndex == 9)
	{
		return TEXT("SSS Phase Anisotropy");
	}
	else if (InputIndex == 10)
	{
		return TEXT("Emissive Color");
	}
	else if (InputIndex == 11)
	{
		return TEXT("Second Roughness");
	}
	else if (InputIndex == 12)
	{
		return TEXT("Second Roughness Weight");
	}
	else if (InputIndex == 13)
	{
		return TEXT("Fuzz Roughness");
	}
	else if (InputIndex == 14)
	{
		return TEXT("Fuzz Amount");
	}
	else if (InputIndex == 15)
	{
		return TEXT("Fuzz Color");
	}
	else if (InputIndex == 16)
	{
		return Substrate::IsGlintEnabled(GMaxRHIShaderPlatform) ? TEXT("Glint Density") : TEXT("Glint Density (Disabled)");
	}
	else if (InputIndex == 17)
	{
		return Substrate::IsGlintEnabled(GMaxRHIShaderPlatform) ? TEXT("Glint UVs") : TEXT("Glint UVs (Disabled)");
	}

	return TEXT("Unknown");
}

void UMaterialExpressionSubstrateSlabBSDF::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	if (OutputIndex == 0)
	{
		OutToolTip.Add(TEXT("TT Ouput"));
		return;
	}

	Super::GetConnectorToolTip(InputIndex, INDEX_NONE, OutToolTip);
}

bool UMaterialExpressionSubstrateSlabBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

void FMaterialExpressionSubstrateSlabBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSlabBSDF& Slab = GetOwner();

	// Track connected inputs
	if (Slab.DiffuseAlbedo.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_DiffuseColor); }
	if (Slab.F0.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_SpecularColor); }
	if (Slab.Roughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (Slab.Anisotropy.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Anisotropy); }
	if (Slab.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	if (Slab.Normal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); }
	if (Slab.Tangent.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Tangent); }
	if (Slab.SSSMFP.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_SubsurfaceColor); }

	if (Slab.HasSSS())
	{
		// We still do not know if this is going to be a real SSS node because it is only possible for BSDF at the bottom of the stack. Nevertheless, we take the worst case into account.
		if (Slab.SubsurfaceProfile)
		{
			// When a profile is specified, Substrate request the SubsurfaceProfile shading model.
			SubstrateMaterialInfo.AddShadingModel(SSM_SubsurfaceProfile);
			SubstrateMaterialInfo.AddSubsurfaceProfile(Slab.SubsurfaceProfile);
		}
		else
		{
			// Without a profile, the sub-surface type selects the shading model the material is classified as. This mirrors ConvertSlabExpressionMaterialSubSurfaceType.
			switch (Slab.SubSurfaceType)
			{
			case EMaterialSubSurfaceType::MSS_Wrap:
				SubstrateMaterialInfo.AddShadingModel(SSM_SubsurfaceWrap);
				break;
			case EMaterialSubSurfaceType::MSS_TwoSidedWrap:
				SubstrateMaterialInfo.AddShadingModel(SSM_SubsurfaceThinTwoSided);
				break;
			default:
				// Diffusion and SimpleVolume types rely on the subsurface post process, so they are classified as MFP base subsurafce diffusion. (resolving to SubsurfaceProfile in RebuildShadingModelField).
				SubstrateMaterialInfo.AddShadingModel(SSM_SubsurfaceMFP);
				break;
			}
		}
	}
	else
	{
		SubstrateMaterialInfo.AddShadingModel(SSM_DefaultLit);
	}

	if (Slab.HasSpecularProfile())
	{
		SubstrateMaterialInfo.AddSpecularProfile(Slab.SpecularProfile);
	}

	SubstrateMaterialInfo.AddGuid(Slab.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateSlabBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSlabBSDF& Slab = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Slab.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;

	if (Slab.HasEdgeColor())		{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::EdgeColor; }
	if (Slab.HasFuzz())				{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::Fuzz; }
	if (Slab.HasSecondRoughness())	{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; }
	if (Slab.HasSSS())				{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::SSS; }
	if (Slab.HasMFPPluggedIn())		{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::MFPPluggedIn; }
	if (Slab.HasAnisotropy())		{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::Anisotropy; }
	if (Slab.HasGlint())			{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::Glint; }
	if (Slab.HasSpecularProfile())	{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::SpecularProfile; }
	if (Slab.HasSSSProfile())		{ SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; } // If a Slab has a subsurface profile, it will have haziness in order to to support the dual-specular lobe from the profile.

	SubstrateOperator.SubSurfaceType = Slab.SubSurfaceType;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Slab.EmissiveColor.IsConnected();
	return &SubstrateOperator;
}

bool UMaterialExpressionSubstrateSlabBSDF::HasSSS() const
{
	return SubsurfaceProfile != nullptr || SSSMFP.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasSSSProfile() const
{
	return SubsurfaceProfile != nullptr;
}

bool UMaterialExpressionSubstrateSlabBSDF::HasMFPPluggedIn() const
{
	return SSSMFP.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasEdgeColor() const
{
	return F90.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasFuzz() const
{
	return FuzzAmount.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasFuzzRoughness() const
{
	return FuzzRoughness.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasSecondRoughness() const
{
	return SecondRoughnessWeight.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasAnisotropy() const
{
	return Anisotropy.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasGlint() const
{
	// We do not check Substrate::IsGlintEnabled() here. Because we want the glint coverage to affect lower platforms, so the data must flow.
	// The Translator will disable glint and reduce memory footprint if required for a plaform.
	return GlintValue.IsConnected();
}

bool UMaterialExpressionSubstrateSlabBSDF::HasSpecularProfile() const
{
	return SpecularProfile != nullptr;
}

void UMaterialExpressionSubstrateSlabBSDF::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode;
	if (GraphNode && PropertyChangedEvent.Property != nullptr)
	{
		GraphNode->ReconstructNode();
		GraphNode->Modify();
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}




int32 FMaterialExpressionSubstrateSimpleClearCoatBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSimpleClearCoatBSDF& SimpleClearCoat = GetOwner();

	const float DefaultSpecular = 0.5f;
	const float DefaultF0 = SimpleClearCoat.DielectricSpecularToF0(DefaultSpecular);

	int32 NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, SimpleClearCoat.Normal);
	const int32 NullTangentCodeChunk = INDEX_NONE;
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, NullTangentCodeChunk);

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	int32 ThicknessCodeChunk = Compiler->SubstrateThicknessStackGetThicknessCode(SubstrateOperator.ThicknessIndex);
	check(ThicknessCodeChunk != INDEX_NONE);

	int32 RoughnessCodeChunk = CompileWithDefaultFloat1(Compiler, SimpleClearCoat.Roughness, 0.5f);

	int32 BottomNormalCodeChunk = NormalCodeChunk;
	const bool bHasCoatBottomNormal = SimpleClearCoat.BottomNormal.IsConnected();
	if (bHasCoatBottomNormal)
	{
		BottomNormalCodeChunk = Compiler->ForceCast(CompileWithDefaultNormalWS(Compiler, SimpleClearCoat.BottomNormal), MCT_Float3, MFCF_ExactMatch | MFCF_ReplicateValue);
	}

	int32 OutputCodeChunk = Compiler->SubstrateSlabBSDF(
		CompileWithDefaultFloat3(Compiler, SimpleClearCoat.DiffuseAlbedo, 0.18f, 0.18f, 0.18f),		// DiffuseAlbedo
		CompileWithDefaultFloat3(Compiler, SimpleClearCoat.F0, DefaultF0, DefaultF0, DefaultF0),	// F0
		Compiler->Constant3(1.0f, 1.0f, 1.0f),					// F90		
		RoughnessCodeChunk,										// Roughness
		Compiler->Constant(0.0f),								// Anisotropy
		Compiler->Constant(0.0f),								// SSSProfile
		Compiler->Constant3(0.0f, 0.0f, 0.0f),					// SSSMFP
		Compiler->Constant(0.0f),								// SSSMFPScale
		Compiler->Constant(0.0f),								// SSSPhaseAnisotropy
		Compiler->Constant(EMaterialSubSurfaceType::MSS_None),	// SSSType
		CompileWithDefaultFloat3(Compiler, SimpleClearCoat.EmissiveColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, SimpleClearCoat.ClearCoatRoughness, 0.1f),
		CompileWithDefaultFloat1(Compiler, SimpleClearCoat.ClearCoatCoverage, 1.0f),
		Compiler->Constant(1.0f),								// SecondRoughnessAsSimpleClearCoat == true for UMaterialExpressionSubstrateSimpleClearCoatBSDF
		BottomNormalCodeChunk,									// ClearCoatBottomNormal
		Compiler->Constant(0.0f),								// FuzzAmount
		Compiler->Constant3(0.0f, 0.0f, 0.0f),					// FuzzColor
		RoughnessCodeChunk,										// FuzzRoughness
		ThicknessCodeChunk,										// Thickness
		Compiler->Constant(1.0f),								// GlintValue
		Compiler->Constant2(0.0f, 0.0f),						// GlintUV
		Compiler->Constant(0.0f),								// SpecularProfile
		true,													// bIsAtTheBottomOfTopology
		NormalCodeChunk,
		NullTangentCodeChunk,
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateSimpleClearCoatBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSimpleClearCoatBSDF& SimpleClearCoat = GetOwner();

	// Track connected inputs
	if (SimpleClearCoat.DiffuseAlbedo.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_BaseColor); }
	SubstrateMaterialInfo.AddPropertyConnected(MP_Metallic); // Metallic is always connected with Diffuse/F0 parameterisation
	if (SimpleClearCoat.F0.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Specular); }
	if (SimpleClearCoat.Roughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (SimpleClearCoat.Normal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); }
	if (SimpleClearCoat.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }

	SubstrateMaterialInfo.AddShadingModel(SSM_ClearCoat);
	SubstrateMaterialInfo.AddGuid(SimpleClearCoat.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateSimpleClearCoatBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSimpleClearCoatBSDF& SimpleClearCoat = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), SimpleClearCoat.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
	SubstrateOperator.BSDFFeatures = ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; // This node explicitly requires simple clear coat
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = SimpleClearCoat.EmissiveColor.IsConnected();
	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateVolumetricFogCloudBSDFTranslation::CompileCommon(class FMaterialCompiler* Compiler,
	FExpressionInput& Albedo, FExpressionInput& Extinction, FExpressionInput& EmissiveColor, FExpressionInput& AmbientOcclusion,
	bool bEmissiveOnly,	
	const UMaterialEditorOnlyData* EditorOnlyData)
{
	int32 OutputCodeChunk = Compiler->SubstrateVolumetricFogCloudBSDF(
		CompileWithDefaultFloat3(Compiler, Albedo,				0.0f, 0.0f, 0.0f,	EditorOnlyData ? &EditorOnlyData->BaseColor : nullptr),
		CompileWithDefaultFloat3(Compiler, Extinction,			0.0f, 0.0f, 0.0f,	EditorOnlyData ? &EditorOnlyData->SubsurfaceColor : nullptr),
		CompileWithDefaultFloat3(Compiler, EmissiveColor,		0.0f, 0.0f, 0.0f,	EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		CompileWithDefaultFloat1(Compiler, AmbientOcclusion,	1.0f,				EditorOnlyData ? &EditorOnlyData->AmbientOcclusion : nullptr),
		bEmissiveOnly);

	return OutputCodeChunk;
}

int32 FMaterialExpressionSubstrateVolumetricFogCloudBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVolumetricFogCloudBSDF& VolumetricFogCloud = GetOwner();

	return CompileCommon(Compiler,
		VolumetricFogCloud.Albedo, VolumetricFogCloud.Extinction, VolumetricFogCloud.EmissiveColor, VolumetricFogCloud.AmbientOcclusion,
		VolumetricFogCloud.bEmissiveOnly);
}

void FMaterialExpressionSubstrateVolumetricFogCloudBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVolumetricFogCloudBSDF& VolumetricFogCloud = GetOwner();

	SubstrateMaterialInfo.AddShadingModel(SSM_VolumetricFogCloud);
	SubstrateMaterialInfo.AddGuid(VolumetricFogCloud.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateVolumetricFogCloudBSDFTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVolumetricFogCloudBSDF& VolumetricFogCloud = GetOwner();

	return UMaterialExpressionSubstrateVolumetricFogCloudBSDF::SubstrateGenerateMaterialTopologyTreeCommon(
		SubstrateTranslatorData, VolumetricFogCloud.MaterialExpressionGuid, Parent, OutputIndex,
		VolumetricFogCloud.EmissiveColor,
		VolumetricFogCloud.AmbientOcclusion);
}




int32 FMaterialExpressionSubstrateLightFunctionTranslation::CompileCommon(class FMaterialCompiler* Compiler,
	FExpressionInput& Color, 
	const UMaterialEditorOnlyData* EditorOnlyData)
{
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	int32 OutputCodeChunk = Compiler->SubstrateUnlitBSDF(
		CompileWithDefaultFloat3(Compiler, Color, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		Compiler->Constant3(1.0f, 1.0f, 1.0f),	// Opacity / Transmittance is ignored by light functions.
		Compiler->Constant3(0.0f, 0.0f, 1.0f),	// place holder normal
		&SubstrateOperator);
	return OutputCodeChunk;
}

int32 FMaterialExpressionSubstrateLightFunctionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateLightFunction& LightFunction = GetOwner();

	return CompileCommon(Compiler, LightFunction.Color);
}

void FMaterialExpressionSubstrateLightFunctionTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateLightFunction& LightFunction = GetOwner();

	SubstrateMaterialInfo.AddShadingModel(SSM_LightFunction);
	SubstrateMaterialInfo.AddGuid(LightFunction.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateLightFunctionTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateLightFunction& LightFunction = GetOwner();

	return UMaterialExpressionSubstrateLightFunction::SubstrateGenerateMaterialTopologyTreeCommon(SubstrateTranslatorData, LightFunction.MaterialExpressionGuid, Parent, OutputIndex);
}




int32 FMaterialExpressionSubstratePostProcessTranslation::CompileCommon(class FMaterialCompiler* Compiler,
	FExpressionInput& Color, FExpressionInput& Opacity,
	const UMaterialEditorOnlyData* EditorOnlyData)
{
	int OpacityCodeChunk = CompileWithDefaultFloat1(Compiler, Opacity, 1.0f, EditorOnlyData ? &EditorOnlyData->Opacity : nullptr);
	int TransmittanceCodeChunk = Compiler->Saturate(Compiler->Sub(Compiler->Constant(1.0f), OpacityCodeChunk));

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	int32 OutputCodeChunk = Compiler->SubstrateUnlitBSDF(
		CompileWithDefaultFloat3(Compiler, Color, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		TransmittanceCodeChunk,
		Compiler->Constant3(0.0f, 0.0f, 1.0f),	// place holder normal
		&SubstrateOperator);
	return OutputCodeChunk;
}

int32 FMaterialExpressionSubstratePostProcessTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstratePostProcess& PostProcess = GetOwner();

	return CompileCommon(Compiler, PostProcess.Color, PostProcess.Opacity);
}

void FMaterialExpressionSubstratePostProcessTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstratePostProcess& PostProcess = GetOwner();

	SubstrateMaterialInfo.AddShadingModel(SSM_PostProcess);
	SubstrateMaterialInfo.AddGuid(PostProcess.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstratePostProcessTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstratePostProcess& PostProcess = GetOwner();

	return UMaterialExpressionSubstratePostProcess::SubstrateGenerateMaterialTopologyTreeCommon(SubstrateTranslatorData, PostProcess.MaterialExpressionGuid, Parent, OutputIndex);
}



int32 FMaterialExpressionSubstrateUITranslation::CompileCommon(class FMaterialCompiler* Compiler,
	FExpressionInput& Color, FExpressionInput& Opacity,
	const UMaterialEditorOnlyData* EditorOnlyData)
{
	int OpacityCodeChunk = CompileWithDefaultFloat1(Compiler, Opacity, 1.0f, EditorOnlyData ? &EditorOnlyData->Opacity : nullptr);

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	int32 OutputCodeChunk = Compiler->SubstrateUIBSDF(
		CompileWithDefaultFloat3(Compiler, Color, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		OpacityCodeChunk,
		&SubstrateOperator);
	return OutputCodeChunk;
}

int32 FMaterialExpressionSubstrateUITranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateUI& UI = GetOwner();

	return CompileCommon(Compiler, UI.Color, UI.Opacity);
}

void FMaterialExpressionSubstrateUITranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateUI& UI = GetOwner();

	SubstrateMaterialInfo.AddShadingModel(SSM_UI);
	SubstrateMaterialInfo.AddGuid(UI.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateUITranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateUI& UI = GetOwner();

	return UMaterialExpressionSubstrateUI::SubstrateGenerateMaterialTopologyTreeCommon(SubstrateTranslatorData, UI.MaterialExpressionGuid, Parent, OutputIndex);
}



int32 FMaterialExpressionSubstrateConvertToDecalTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateConvertToDecal& ConvertToDecal = GetOwner();

	if (!ConvertToDecal.DecalMaterial.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing DecalMaterial input"));
	}

	int32 CoverageCodeChunk = ConvertToDecal.Coverage.GetTracedInput().Expression ? ConvertToDecal.Coverage.Compile(Compiler) : Compiler->Constant(1.0f);
	Compiler->SubstrateTreeStackPush(&ConvertToDecal, 0);
	int32 DecalMaterialCodeChunk = ConvertToDecal.DecalMaterial.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();

	int32 OutputCodeChunk = INDEX_NONE;
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	if (!SubstrateOperator.bUseParameterBlending)
	{
		return Compiler->Errorf(TEXT("Substrate Convert To Decal node must receive SubstrateData a parameter blended Substrate material sub tree."));
	}
	if (!SubstrateOperator.bRootOfParameterBlendingSubTree)
	{
		return Compiler->Errorf(TEXT("Substrate Convert To Decal node must be the root of a parameter blending sub tree: no more Substrate operations can be applied a over its output."));
	}

	// Propagate the parameter blended normal
	FSubstrateOperator* Operator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = Operator->BSDFRegisteredSharedLocalBasis;

	OutputCodeChunk = Compiler->SubstrateWeightParameterBlending(
		DecalMaterialCodeChunk, CoverageCodeChunk,
		SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateConvertToDecalTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateConvertToDecal& ConvertToDecal = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInput = ConvertToDecal.DecalMaterial.GetTracedInput();
	if (TracedInput.Expression)
	{
		TracedInput.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInput.OutputIndex);
	}
	SubstrateMaterialInfo.AddShadingModel(SSM_Decal);
	SubstrateMaterialInfo.AddGuid(ConvertToDecal.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateConvertToDecalTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateConvertToDecal& ConvertToDecal = GetOwner();

	const bool bUseParameterBlending = true;
	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_WEIGHT, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ConvertToDecal.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId(), bUseParameterBlending);
	SubstrateOperator.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_DECAL;
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInput = ConvertToDecal.DecalMaterial.GetTracedInput();
	UMaterialExpression* ChildDecalMaterialExpression = TracedInput.Expression;
	FSubstrateOperator* OpA = nullptr;
	if (ChildDecalMaterialExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&ConvertToDecal, 0);
		OpA = ChildDecalMaterialExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &ConvertToDecal, TracedInput.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	CombineFlagForParameterBlending(SubstrateOperator, OpA);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateUnlitBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateUnlitBSDF& Unlit = GetOwner();

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	const int32 EmissiveColorIdx = CompileWithDefaultFloat3(Compiler, Unlit.EmissiveColor, 0.0f, 0.0f, 0.0f);
	const int32 TransmittanceColorIdx = CompileWithDefaultFloat3(Compiler, Unlit.TransmittanceColor, 1.0f, 1.0f, 1.0f);
	const int32 NormalIdx = CompileWithDefaultNormalWS(Compiler, Unlit.Normal);

	int32 OutputCodeChunk = Compiler->SubstrateUnlitBSDF(
		EmissiveColorIdx,
		TransmittanceColorIdx,
		NormalIdx,
		&SubstrateOperator);
	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateUnlitBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateUnlitBSDF& Unlit = GetOwner();

	if (Unlit.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	SubstrateMaterialInfo.AddShadingModel(SSM_Unlit);
	SubstrateMaterialInfo.AddGuid(Unlit.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateUnlitBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateUnlitBSDF& Unlit = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Unlit.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Unlit.EmissiveColor.IsConnected();
	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateHairBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHairBSDF& Hair = GetOwner();

	// Hair tangent is specified on MP_Normal pin. So the world space normal is the default tangent, we keep this to have it match the legacy behavior.
	int32 TangentCodeChunk = CompileWithDefaultNormalWS(Compiler, Hair.Tangent);
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, TangentCodeChunk);

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	int32 OutputCodeChunk = Compiler->SubstrateHairBSDF(
		CompileWithDefaultFloat3(Compiler, Hair.BaseColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, Hair.Scatter, 0.0f),
		CompileWithDefaultFloat1(Compiler, Hair.Specular, 0.5f),
		CompileWithDefaultFloat1(Compiler, Hair.Roughness, 0.5f),
		CompileWithDefaultFloat1(Compiler, Hair.Backlit, 1.0f),
		CompileWithDefaultFloat3(Compiler, Hair.EmissiveColor, 0.0f, 0.0f, 0.0f),
		TangentCodeChunk,
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateHairBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHairBSDF& Hair = GetOwner();

	// Track connected inputs
	if (Hair.BaseColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_BaseColor); }
	if (Hair.Specular.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Specular); }
	if (Hair.Roughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (Hair.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	if (Hair.Tangent.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); } // Hair tangent is specified on MP_Normal pin. So the world space normal is the default tangent, we keep this to have it match the legacy behavior.

	SubstrateMaterialInfo.AddShadingModel(SSM_Hair);
	SubstrateMaterialInfo.AddGuid(Hair.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateHairBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHairBSDF& Hair = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Hair.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_HAIR;
	SubstrateOperator.BSDFFeatures = ESubstrateBsdfFeature::Hair;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Hair.EmissiveColor.IsConnected();
	return &SubstrateOperator;
}

UMaterialExpressionSubstrateEyeBSDF::UMaterialExpressionSubstrateEyeBSDF(const FObjectInitializer& ObjectInitializer)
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

int32 FMaterialExpressionSubstrateEyeBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateEyeBSDF& Eye = GetOwner();

	int32 CorneaNormalCodeChunk = CompileWithDefaultTangentWS(Compiler, Eye.CorneaNormal);
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, CorneaNormalCodeChunk);

	int32 SSSProfileCodeChunk = INDEX_NONE;
	if (Eye.SubsurfaceProfile != nullptr)
	{
		SSSProfileCodeChunk = CreateSubsurfaceProfileParameter(Compiler, Eye.SubsurfaceProfile);
	}
	else
	{
		SSSProfileCodeChunk = CreateDefaultSubsurfaceProfileParameter(Compiler);
	}

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
	 
	int32 OutputCodeChunk = Compiler->SubstrateEyeBSDF(
		CompileWithDefaultFloat3(Compiler, Eye.DiffuseColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, Eye.Roughness, 0.5f),
		CompileWithDefaultFloat1(Compiler, Eye.IrisMask, 0.0f),
		CompileWithDefaultFloat1(Compiler, Eye.IrisDistance, 0.0f),
		CompileWithDefaultNormalWS(Compiler, Eye.IrisNormal),
		CompileWithDefaultNormalWS(Compiler, Eye.IrisPlaneNormal),
		SSSProfileCodeChunk != INDEX_NONE ? SSSProfileCodeChunk : Compiler->Constant(0.0f),
		CompileWithDefaultFloat3(Compiler, Eye.EmissiveColor, 0.0f, 0.0f, 0.0f),
		CorneaNormalCodeChunk,
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

void UMaterialExpressionSubstrateEyeBSDF::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Eye BSDF"));
}

EMaterialValueType UMaterialExpressionSubstrateEyeBSDF::GetOutputValueType(int32 OutputIndex)
{
	return MCT_Substrate;
}

EMaterialValueType UMaterialExpressionSubstrateEyeBSDF::GetInputValueType(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return MCT_Float3; // DiffuseColor
	case 1: return MCT_Float1; // Roughness
	case 2: return MCT_Float3; // Cornea normal
	case 3: return MCT_Float3; // IrisNormal
	case 4: return MCT_Float3; // IrisPlaneNormal
	case 5: return MCT_Float1; // IrisMask
	case 6: return MCT_Float1; // IrisDistance
	case 7: return MCT_Float3; // EmissiveColor
	}

	check(false);
	return MCT_Float1;
}

bool UMaterialExpressionSubstrateEyeBSDF::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return true;
}

void FMaterialExpressionSubstrateEyeBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateEyeBSDF& Eye = GetOwner();

	// Track connected inputs
	if (Eye.DiffuseColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_BaseColor); }
	if (Eye.Roughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (Eye.CorneaNormal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); }
	if (Eye.IrisNormal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Tangent); }
	if (Eye.IrisPlaneNormal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Tangent); }
	if (Eye.IrisMask.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_CustomData0); }
	if (Eye.IrisDistance.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_CustomData1); }
	if (Eye.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	if (Eye.SubsurfaceProfile)
	{
		SubstrateMaterialInfo.AddSubsurfaceProfile(Eye.SubsurfaceProfile);
	}
	SubstrateMaterialInfo.AddShadingModel(SSM_Eye);
	SubstrateMaterialInfo.AddGuid(Eye.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateEyeBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateEyeBSDF& Eye = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Eye.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_EYE;
	SubstrateOperator.BSDFFeatures = ESubstrateBsdfFeature::Eye;
	if (Eye.IrisNormal.IsConnected())
	{
		SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::EyeIrisNormalPluggedIn;
	}
	if (Eye.IrisPlaneNormal.IsConnected())
	{
		SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::EyeIrisTangentPluggedIn;
	}

	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Eye.EmissiveColor.IsConnected();
	return &SubstrateOperator;
}


int32 FMaterialExpressionSubstrateSingleLayerWaterBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSingleLayerWaterBSDF& Water = GetOwner();

	int32 NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, Water.Normal);
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk);

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	if (SubstrateOperator.bUseParameterBlending)
	{
		return Compiler->Errorf(TEXT("Substrate SingleLayerWater BSDF node cannot be used with parameter blending."));
	}
	else if (SubstrateOperator.bRootOfParameterBlendingSubTree)
	{
		return Compiler->Errorf(TEXT("Substrate SingleLayerWater BSDF node cannot be the root of a parameter blending sub tree."));
	}

	int32 OutputCodeChunk = Compiler->SubstrateSingleLayerWaterBSDF(
		CompileWithDefaultFloat3(Compiler, Water.BaseColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, Water.Metallic, 0.0f),
		CompileWithDefaultFloat1(Compiler, Water.Specular, 0.5f),
		CompileWithDefaultFloat1(Compiler, Water.Roughness, 0.5f),
		CompileWithDefaultFloat3(Compiler, Water.EmissiveColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, Water.TopMaterialOpacity, 0.0f),
		CompileWithDefaultFloat3(Compiler, Water.WaterAlbedo, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Compiler, Water.WaterExtinction, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, Water.WaterPhaseG, 0.0f),
		CompileWithDefaultFloat3(Compiler, Water.ColorScaleBehindWater, 1.0f, 1.0f, 1.0f),
		NormalCodeChunk,
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		&SubstrateOperator);

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateSingleLayerWaterBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSingleLayerWaterBSDF& Water = GetOwner();

	// Track connected inputs
	if (Water.BaseColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_BaseColor); }
	if (Water.Metallic.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Metallic); }
	if (Water.Specular.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Specular); }
	if (Water.Roughness.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (Water.EmissiveColor.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	if (Water.Normal.IsConnected()) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); }

	SubstrateMaterialInfo.AddShadingModel(SSM_SingleLayerWater);
	SubstrateMaterialInfo.AddGuid(Water.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateSingleLayerWaterBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSingleLayerWaterBSDF& Water = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Water.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Water.EmissiveColor.IsConnected();
	return &SubstrateOperator;
}








int32 FMaterialExpressionSubstrateToonBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateToonBSDF& Toon = GetOwner();

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());

	// We also cannot ignore the tangent when using the default Tangent because GetTangentBasis
	// used in SubstrateGetBSDFSharedBasis cannot be relied on for smooth tangent used for lighting on any mesh.
	const bool bHasAnisotropy = SubstrateOperator.Has(ESubstrateBsdfFeature::Anisotropy);

	int32 NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, Toon.Normal);
	int32 TangentCodeChunk = bHasAnisotropy ? CompileWithDefaultTangentWS(Compiler, Toon.Tangent) : Compiler->VertexTangent();
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, TangentCodeChunk);

	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	int32 ToonProfileIdCodeChunk = INDEX_NONE;
	if (Toon.ToonProfile.GetTracedInput().Expression)
	{
		ToonProfileIdCodeChunk = Toon.ToonProfile.Compile(Compiler);
	}
	if (ToonProfileIdCodeChunk == INDEX_NONE)
	{
		ToonProfileIdCodeChunk = Compiler->Constant(0.0f);
	}

	// Unplugged PatternUVs result in UV0 being used, scaled by 10 to make offset/hatching textures visible by default.
	int32 PatternUVsCodeChunk = Toon.PatternUVs.GetTracedInput().Expression ? Toon.PatternUVs.Compile(Compiler) : Compiler->Mul(Compiler->TextureCoordinate(0, false, false), Compiler->Constant(10.0f));

	int32 OutputCodeChunk = Compiler->SubstrateToonBSDF(
		ToonProfileIdCodeChunk,
		CompileWithDefaultFloat3(Compiler, Toon.BaseColor, 0.18f, 0.18f, 0.18f),
		CompileWithDefaultFloat1(Compiler, Toon.Metallic, 0.0f),
		CompileWithDefaultFloat1(Compiler, Toon.Specular, 0.5f),
		CompileWithDefaultFloat1(Compiler, Toon.Roughness, 0.5f),
		CompileWithDefaultFloat3(Compiler, Toon.EmissiveColor, 0.0f, 0.0f, 0.0f),
		NormalCodeChunk,
		PatternUVsCodeChunk,
		CompileWithDefaultFloat1(Compiler, Toon.Anisotropy, 0.0f),
		TangentCodeChunk,
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateToonBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateToonBSDF& Toon = GetOwner();

	SubstrateMaterialInfo.AddShadingModel(SSM_Toon);
	SubstrateMaterialInfo.AddGuid(Toon.MaterialExpressionGuid);

	FExpressionInput TracedToonProfile = Toon.ToonProfile.GetTracedInput();
	if (TracedToonProfile.Expression)
	{
		TracedToonProfile.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedToonProfile.OutputIndex);
	}

	if (Toon.Anisotropy.IsConnected())
	{
		SubstrateMaterialInfo.AddPropertyConnected(MP_Anisotropy);
	}
}

FSubstrateOperator* FMaterialExpressionSubstrateToonBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateToonBSDF& Toon = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Toon.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_TOON;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Toon.EmissiveColor.IsConnected();
	SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::Toon;

	if (Toon.Anisotropy.IsConnected())
	{
		SubstrateOperator.BSDFFeatures |= ESubstrateBsdfFeature::Anisotropy;
	}

	return &SubstrateOperator;
}




int32 FMaterialExpressionSubstrateVolumetric6AxisBSDFTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVolumetric6AxisBSDF& Volumetric = GetOwner();

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());

	int32 NormalCodeChunk = Compiler->VertexNormal();
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk);

	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	auto CompileAxisWithDefaultLocalDirection = [&](FExpressionInput& AxisInput, float X, float Y, float Z)
	{
		const int32 LocalAxisCodeChunk = CompileWithDefaultFloat3(Compiler, AxisInput, X, Y, Z);
		if (LocalAxisCodeChunk == INDEX_NONE)
		{
			return int32(INDEX_NONE);
		}
		return LocalAxisCodeChunk;
	};

	const int32 AAxisCodeChunk = CompileAxisWithDefaultLocalDirection(Volumetric.AAxis,  1.0f,  0.0f,  0.0f);
	const int32 BAxisCodeChunk = CompileAxisWithDefaultLocalDirection(Volumetric.BAxis,  0.0f,  1.0f,  0.0f);
	const int32 CAxisCodeChunk = CompileAxisWithDefaultLocalDirection(Volumetric.CAxis,  0.0f,  0.0f,  1.0f);
	const int32 DAxisCodeChunk = CompileAxisWithDefaultLocalDirection(Volumetric.DAxis, -1.0f,  0.0f,  0.0f);
	const int32 EAxisCodeChunk = CompileAxisWithDefaultLocalDirection(Volumetric.EAxis,  0.0f, -1.0f,  0.0f);
	const int32 FAxisCodeChunk = CompileAxisWithDefaultLocalDirection(Volumetric.FAxis,  0.0f,  0.0f, -1.0f);

	int32 OutputCodeChunk = Compiler->SubstrateVolumetric6AxisBSDF(
		CompileWithDefaultFloat3(Compiler, Volumetric.Albedo, 0.18f, 0.18f, 0.18f),
		CompileWithDefaultFloat3(Compiler, Volumetric.BakedScatteringABC, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultFloat3(Compiler, Volumetric.BakedScatteringDEF, 1.0f, 1.0f, 1.0f),
		AAxisCodeChunk,
		BAxisCodeChunk,
		CAxisCodeChunk,
		DAxisCodeChunk,
		EAxisCodeChunk,
		FAxisCodeChunk,
		CompileWithDefaultFloat1(Compiler, Volumetric.PhaseG, 0.0f),
		CompileWithDefaultFloat3(Compiler, Volumetric.EnvLightingNormalOverride, 0.0f, 0.0f, 1.0f),
		Volumetric.EnvLightingNormalOverride.IsConnected(),
		CompileWithDefaultFloat3(Compiler, Volumetric.EnvLightingMultipleScatteringFactor, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultFloat1(Compiler, Volumetric.EnvLightingSharpness, 1.0f),
		CompileWithDefaultFloat3(Compiler, Volumetric.EmissiveColor, 0.0f, 0.0f, 0.0f),
		Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateVolumetric6AxisBSDFTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVolumetric6AxisBSDF& Volumetric = GetOwner();

	SubstrateMaterialInfo.AddShadingModel(SSM_Volumetric6Axis);
	SubstrateMaterialInfo.AddGuid(Volumetric.MaterialExpressionGuid);
}

FSubstrateOperator* FMaterialExpressionSubstrateVolumetric6AxisBSDFTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVolumetric6AxisBSDF& Volumetric = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Volumetric.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	SubstrateOperator.BSDFType = SUBSTRATE_BSDF_TYPE_VOLUMETRIC6AXIS;
	SubstrateOperator.ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();
	SubstrateOperator.bBSDFWritesEmissive = Volumetric.EmissiveColor.IsConnected();

	return &SubstrateOperator;
}




int32 FMaterialExpressionSubstrateToonProfileParameterTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateToonProfileParameter& ToonProfileParameter = GetOwner();

	int32 ToonProfileIdCodeChunk = INDEX_NONE;
	if (ToonProfileParameter.ParameterName != NAME_None)
	{
		ToonProfileIdCodeChunk = Compiler->ToonProfileParameter(ToonProfileParameter.ParameterName, ToonProfileParameter.ToonProfile);
	}

	if (ToonProfileIdCodeChunk == INDEX_NONE)
	{
		ToonProfileIdCodeChunk = Compiler->Constant(0.0f);
	}

	return ToonProfileIdCodeChunk;
}

void FMaterialExpressionSubstrateToonProfileParameterTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateToonProfileParameter& ToonProfileParameter = GetOwner();

	if (ToonProfileParameter.ToonProfile != nullptr)
	{
		SubstrateMaterialInfo.AddToonProfile(ToonProfileParameter.ToonProfile, ToonProfileParameter.ParameterName);
	}
}

int32 FMaterialExpressionSubstrateSelectToonProfileTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSelectToonProfile& Select = GetOwner();

	if (!Select.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing A input"));
	}
	if (!Select.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing B input"));
	}

	int32 ACodeChunk = Select.A.Compile(Compiler);
	int32 BCodeChunk = Select.B.Compile(Compiler);

	// if SelectValue is not pluggedin, need to be 0. Otherwise it must be a float value.
	int32 SelectValueCodeChunk = CompileWithDefaultFloat1(Compiler, Select.SelectValue, 0.0f);
	SelectValueCodeChunk = Compiler->ValidCast(SelectValueCodeChunk, MCT_Float1);

	int32 ZeroCodeChunk = Compiler->Constant(0.0f);
	int32 OneCodeChunk = Compiler->Constant(1.0f);
	int32 ThresholdCodeChunk = Compiler->Constant(Select.Threshold);
	int32 SelectedToonProfileValueCodeChunk = Compiler->If(SelectValueCodeChunk, ThresholdCodeChunk, BCodeChunk, ACodeChunk, ACodeChunk, ZeroCodeChunk);

	return SelectedToonProfileValueCodeChunk;
}

void FMaterialExpressionSubstrateSelectToonProfileTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSelectToonProfile& Select = GetOwner();

	// No need to push / pop the substrate stack tree as this is not used to build the substrate tree.
	// We only need to parse the graph to gather ToonProfile Parameters.

	FExpressionInput TracedInputA = Select.A.GetTracedInput();
	FExpressionInput TracedInputB = Select.B.GetTracedInput();
	if (TracedInputA.Expression)
	{
		TracedInputA.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputA.OutputIndex);
	}
	if (TracedInputB.Expression)
	{
		TracedInputB.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputB.OutputIndex);
	}
}

FSubstrateOperator* FMaterialExpressionSubstrateSelectToonProfileTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	SubstrateTranslatorData.Errorf(TEXT("UMaterialExpressionSubstrateSelectToonProfile::SubstrateGenerateMaterialTopologyTree should not be reachable.")); // This is because it never deals or change the Substrate tree.
	return nullptr;
}



int32 FMaterialExpressionSubstrateHorizontalMixingTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHorizontalMixing& HorizontalMixing = GetOwner();

	if (!HorizontalMixing.Foreground.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Foreground input"));
	}
	if (!HorizontalMixing.Background.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Background input"));
	}

	Compiler->SubstrateTreeStackPush(&HorizontalMixing, 0);
	int32 BackgroundCodeChunk = HorizontalMixing.Background.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	Compiler->SubstrateTreeStackPush(&HorizontalMixing, 1);
	int32 ForegroundCodeChunk = HorizontalMixing.Foreground.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();

	const int32 HorizontalMixCodeChunk = CompileWithDefaultFloat1(Compiler, HorizontalMixing.Mix, 0.5f);

	int32 OutputCodeChunk = INDEX_NONE;
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	if (SubstrateOperator.bUseParameterBlending)
	{
		if (ForegroundCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Foreground input graphs could not be evaluated for parameter blending."));
		}
		if (BackgroundCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Background input graphs could not be evaluated for parameter blending."));
		}
		const int32 NormalMixCodeChunk = Compiler->SubstrateHorizontalMixingParameterBlendingBSDFCoverageToNormalMixCodeChunk(BackgroundCodeChunk, ForegroundCodeChunk, HorizontalMixCodeChunk);

		FSubstrateOperator* BackgroundBSDFOperator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
		FSubstrateOperator* ForegroundBSDFOperator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.RightIndex);
		if (!BackgroundBSDFOperator || !ForegroundBSDFOperator)
		{
			return Compiler->Errorf(TEXT("Missing input on horizontal blending node."));
		}

		// Compute the new Normal and Tangent resulting from the blending using code chunk
		const int32 NewNormalCodeChunk = SubstrateBlendNormal(Compiler, BackgroundBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, ForegroundBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, NormalMixCodeChunk);
		// The tangent is optional so we treat it differently if INDEX_NONE is specified
		int32 NewTangentCodeChunk = INDEX_NONE;
		if (ForegroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE && BackgroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = SubstrateBlendNormal(Compiler, BackgroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, ForegroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, NormalMixCodeChunk);
		}
		else if (ForegroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = ForegroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
		}
		else if (BackgroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = BackgroundBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
		}
		const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NewNormalCodeChunk, NewTangentCodeChunk);

		OutputCodeChunk = Compiler->SubstrateHorizontalMixingParameterBlending(
			BackgroundCodeChunk, ForegroundCodeChunk, HorizontalMixCodeChunk, NormalMixCodeChunk, Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
			BackgroundBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, ForegroundBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk,
			SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);

		// Propagate the parameter blended normal
		SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
	}
	else
	{
		OutputCodeChunk = Compiler->SubstrateHorizontalMixing(
			BackgroundCodeChunk,
			ForegroundCodeChunk,
			HorizontalMixCodeChunk,
			SubstrateOperator.Index,
			SubstrateOperator.MaxDistanceFromLeaves);
	}

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateHorizontalMixingTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHorizontalMixing& HorizontalMixing = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInputA = HorizontalMixing.Foreground.GetTracedInput();
	FExpressionInput TracedInputB = HorizontalMixing.Background.GetTracedInput();
	if (TracedInputA.Expression)
	{
		TracedInputA.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputA.OutputIndex);
	}
	if (TracedInputB.Expression)
	{
		TracedInputB.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputB.OutputIndex);
	}
	SubstrateMaterialInfo.AddGuid(HorizontalMixing.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateHorizontalMixingTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHorizontalMixing& HorizontalMixing = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_HORIZONTAL, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), HorizontalMixing.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId(), HorizontalMixing.bUseParameterBlending);
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInputA = HorizontalMixing.Background.GetTracedInput();
	FExpressionInput TracedInputB = HorizontalMixing.Foreground.GetTracedInput();
	UMaterialExpression* ChildAExpression = TracedInputA.Expression;
	UMaterialExpression* ChildBExpression = TracedInputB.Expression;
	FSubstrateOperator* OpA = nullptr;
	FSubstrateOperator* OpB = nullptr;
	if (ChildAExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&HorizontalMixing, 0);
		OpA = ChildAExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &HorizontalMixing, TracedInputA.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	if (ChildBExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&HorizontalMixing, 1);
		OpB = ChildBExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &HorizontalMixing, TracedInputB.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.RightIndex, OpB);
	}
	CombineFlagForParameterBlending(SubstrateOperator, OpA, OpB);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateVerticalLayeringTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVerticalLayering& VerticalLayering = GetOwner();

	if (!VerticalLayering.Top.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Top input"));
	}
	if (!VerticalLayering.Base.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing Base input"));
	}

	Compiler->SubstrateTreeStackPush(&VerticalLayering, 0);
	int32 TopCodeChunk = VerticalLayering.Top.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	Compiler->SubstrateTreeStackPush(&VerticalLayering, 1);
	int32 BaseCodeChunk = VerticalLayering.Base.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	Compiler->SubstrateTreeStackPush(&VerticalLayering, 2);
	int32 ThicknessCodeChunk = VerticalLayering.Thickness.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();

	int32 OutputCodeChunk = INDEX_NONE;
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	if (SubstrateOperator.bUseParameterBlending)
	{
		FSubstrateOperator* TopBSDFOperator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
		FSubstrateOperator* BaseBSDFOperator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.RightIndex);
		if (!TopBSDFOperator || !BaseBSDFOperator)
		{
			return Compiler->Errorf(TEXT("Missing input on vertical layering node."));
		}
		if (TopCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Top input graph could not be evaluated for parameter blending."));
		}
		if (BaseCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Base input graph could not be evaluated for parameter blending."));
		}

		const int32 TopNormalMixCodeChunk = Compiler->SubstrateVerticalLayeringParameterBlendingBSDFCoverageToNormalMixCodeChunk(TopCodeChunk);

		// Compute the new Normal and Tangent resulting from the blending using code chunk
		const int32 NewNormalCodeChunk = SubstrateBlendNormal(Compiler, BaseBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, TopBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, TopNormalMixCodeChunk);
		// The tangent is optional so we treat it differently if INDEX_NONE is specified
		int32 NewTangentCodeChunk = INDEX_NONE;
		if (TopBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE && BaseBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = SubstrateBlendNormal(Compiler, BaseBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, TopBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, TopNormalMixCodeChunk);
		}
		else if (TopBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = TopBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
		}
		else if (BaseBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = BaseBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
		}
		const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NewNormalCodeChunk, NewTangentCodeChunk);

		OutputCodeChunk = Compiler->SubstrateVerticalLayeringParameterBlending(
			TopCodeChunk, BaseCodeChunk, ThicknessCodeChunk, Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis), 
			TopBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, BaseBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk,
			SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);

		// Propagate the parameter blended normal
		SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
	}
	else
	{
		OutputCodeChunk = Compiler->SubstrateVerticalLayering(TopCodeChunk, BaseCodeChunk, ThicknessCodeChunk, SubstrateOperator.Index, SubstrateOperator.MaxDistanceFromLeaves);
	}


	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateVerticalLayeringTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVerticalLayering& VerticalLayering = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInputTop = VerticalLayering.Top.GetTracedInput();
	FExpressionInput TracedInputBase = VerticalLayering.Base.GetTracedInput();
	if (TracedInputTop.Expression)
	{
		TracedInputTop.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputTop.OutputIndex);
	}
	if (TracedInputBase.Expression)
	{
		TracedInputBase.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputBase.OutputIndex);
	}
	SubstrateMaterialInfo.AddGuid(VerticalLayering.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateVerticalLayeringTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateVerticalLayering& VerticalLayering = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_VERTICAL, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), VerticalLayering.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId(), VerticalLayering.bUseParameterBlending);
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInputTop = VerticalLayering.Top.GetTracedInput();
	FExpressionInput TracedInputBase = VerticalLayering.Base.GetTracedInput();
	UMaterialExpression* ChildAExpression = TracedInputTop.Expression;
	UMaterialExpression* ChildBExpression = TracedInputBase.Expression;
	FSubstrateOperator* OpA = nullptr;
	FSubstrateOperator* OpB = nullptr;

	// Top - Use the vertical operator thickness
	if (ChildAExpression)
	{
		SubstrateTranslatorData.SubstrateThicknessStackPush(&VerticalLayering, &VerticalLayering.Thickness);
		SubstrateTranslatorData.SubstrateTreeStackPush(&VerticalLayering, 0);
		OpA = ChildAExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &VerticalLayering, TracedInputTop.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		SubstrateTranslatorData.SubstrateThicknessStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	// Bottom - Use the propagated thickness from parent
	if (ChildBExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&VerticalLayering, 1);
		OpB = ChildBExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &VerticalLayering, TracedInputBase.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.RightIndex, OpB);
	}
	CombineFlagForParameterBlending(SubstrateOperator, OpA, OpB);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateAddTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateAdd& Add = GetOwner();

	if (!Add.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing A input"));
	}
	if (!Add.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing B input"));
	}

	Compiler->SubstrateTreeStackPush(&Add, 0);
	int32 ACodeChunk = Add.A.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	Compiler->SubstrateTreeStackPush(&Add, 1);
	int32 BCodeChunk = Add.B.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();

	int32 OutputCodeChunk = INDEX_NONE;
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	if (SubstrateOperator.bUseParameterBlending)
	{
		FSubstrateOperator* ABSDFOperator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
		FSubstrateOperator* BBSDFOperator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.RightIndex);
		if (!ABSDFOperator || !BBSDFOperator)
		{
			return Compiler->Errorf(TEXT("Missing input on add node."));
		}
		if (ACodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("A input graph could not be evaluated for parameter blending."));
		}
		if (BCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("B input graph could not be evaluated for parameter blending."));
		}

		const int32 ANormalMixCodeChunk = Compiler->SubstrateAddParameterBlendingBSDFCoverageToNormalMixCodeChunk(ACodeChunk, BCodeChunk);

		// Compute the new Normal and Tangent resulting from the blending using code chunk
		const int32 NewNormalCodeChunk = SubstrateBlendNormal(Compiler, BBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, ABSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, ANormalMixCodeChunk);
		// The tangent is optional so we treat it differently if INDEX_NONE is specified
		int32 NewTangentCodeChunk = INDEX_NONE;
		if (ABSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE && BBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = SubstrateBlendNormal(Compiler, BBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, ABSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, ANormalMixCodeChunk);
		}
		else if (ABSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = ABSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
		}
		else if (BBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
		{
			NewTangentCodeChunk = BBSDFOperator->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
		}
		const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NewNormalCodeChunk, NewTangentCodeChunk);

		OutputCodeChunk = Compiler->SubstrateAddParameterBlending(
			ACodeChunk, BCodeChunk, ANormalMixCodeChunk, Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis),
			ABSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, BBSDFOperator->BSDFRegisteredSharedLocalBasis.NormalCodeChunk,
			SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);

		// Propagate the parameter blended normal
		SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
	}
	else
	{
		OutputCodeChunk = Compiler->SubstrateAdd(ACodeChunk, BCodeChunk, SubstrateOperator.Index, SubstrateOperator.MaxDistanceFromLeaves);
	}

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateAddTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateAdd& Add = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInputA = Add.A.GetTracedInput();
	FExpressionInput TracedInputB = Add.B.GetTracedInput();
	if (TracedInputA.Expression)
	{
		TracedInputA.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputA.OutputIndex);
	}
	if (TracedInputB.Expression)
	{
		TracedInputB.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputB.OutputIndex);
	}
	SubstrateMaterialInfo.AddGuid(Add.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateAddTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateAdd& Add = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_ADD, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Add.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId(), Add.bUseParameterBlending);
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInputA = Add.A.GetTracedInput();
	FExpressionInput TracedInputB = Add.B.GetTracedInput();
	UMaterialExpression* ChildAExpression = TracedInputA.Expression;
	UMaterialExpression* ChildBExpression = TracedInputB.Expression;
	FSubstrateOperator* OpA = nullptr;
	FSubstrateOperator* OpB = nullptr;
	if (ChildAExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&Add, 0);
		OpA = ChildAExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &Add, TracedInputA.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	if (ChildBExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&Add, 1);
		OpB = ChildBExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &Add, TracedInputB.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.RightIndex, OpB);
	}
	CombineFlagForParameterBlending(SubstrateOperator, OpA, OpB);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateWeightTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateWeight& WeightExpr = GetOwner();

	if (!WeightExpr.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing A input"));
	}

	Compiler->SubstrateTreeStackPush(&WeightExpr, 0);
	int32 ACodeChunk = WeightExpr.A.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	int32 WeightCodeChunk = WeightExpr.Weight.GetTracedInput().Expression ? WeightExpr.Weight.Compile(Compiler) : Compiler->Constant(1.0f);
	if (WeightCodeChunk != INDEX_NONE)
	{
		// SubstrateWeight takes a float, an LWC weight (e.g. a world height fade) would emit a struct.
		WeightCodeChunk = CastToNonLWCType(Compiler, WeightCodeChunk);
	}

	int32 OutputCodeChunk = INDEX_NONE;
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	if (SubstrateOperator.bUseParameterBlending)
	{
		// Propagate the parameter blended normal
		FSubstrateOperator* Operator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
		if (!Operator)
		{
			return Compiler->Errorf(TEXT("Missing input on weight node."));
		}
		if (ACodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("A input graph could not be evaluated for parameter blending."));
		}
		if (WeightCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Weight input graph could not be evaluated for parameter blending."));
		}

		OutputCodeChunk = Compiler->SubstrateWeightParameterBlending(
			ACodeChunk, WeightCodeChunk,
			SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);

		// Propagate the parameter blended normal
		SubstrateOperator.BSDFRegisteredSharedLocalBasis = Operator->BSDFRegisteredSharedLocalBasis;
	}
	else
	{
		OutputCodeChunk = Compiler->SubstrateWeight(ACodeChunk, WeightCodeChunk, SubstrateOperator.Index, SubstrateOperator.MaxDistanceFromLeaves);
	}

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateWeightTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateWeight& WeightExpr = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInputA = WeightExpr.A.GetTracedInput();
	if (TracedInputA.Expression)
	{
		TracedInputA.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputA.OutputIndex);
	}
	SubstrateMaterialInfo.AddGuid(WeightExpr.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateWeightTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateWeight& WeightExpr = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_WEIGHT, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), WeightExpr.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInputA = WeightExpr.A.GetTracedInput();
	UMaterialExpression* ChildAExpression = TracedInputA.Expression;
	FSubstrateOperator* OpA = nullptr;
	if (ChildAExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&WeightExpr, 0);
		OpA = ChildAExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &WeightExpr, TracedInputA.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	CombineFlagForParameterBlending(SubstrateOperator, OpA);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateSelectTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSelect& Select = GetOwner();

	if (!Select.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing A input"));
	}
	if (!Select.B.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing B input"));
	}

	Compiler->SubstrateTreeStackPush(&Select, 0);
	int32 ACodeChunk = Select.A.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	Compiler->SubstrateTreeStackPush(&Select, 1);
	int32 BCodeChunk = Select.B.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();

	// if SelectValue is not pluggedin, need to be 0. Otherwise it must be a float value.
	int32 SelectValueCodeChunk = CompileWithDefaultFloat1(Compiler, Select.SelectValue, 0.0f);
	SelectValueCodeChunk = Compiler->ValidCast(SelectValueCodeChunk, MCT_Float1);

	int32 ZeroCodeChunk = Compiler->Constant(0.0f);
	int32 OneCodeChunk = Compiler->Constant(1.0f);
	int32 ThresholdCodeChunk = Compiler->Constant(Select.Threshold);
	SelectValueCodeChunk = Compiler->If(SelectValueCodeChunk, ThresholdCodeChunk, OneCodeChunk, ZeroCodeChunk, ZeroCodeChunk, ZeroCodeChunk);
	// Now, SelectValueCodeChunk is 0 or 1 for any threshold.

	auto SubstrateSelectNormal = [&](int32 NormalA, int32 NormalB)
	{
		return Compiler->If(SelectValueCodeChunk, ZeroCodeChunk, NormalB, NormalA, NormalA, ZeroCodeChunk);
	};

	// Compute the new Normal and Tangent resulting from the selection using code chunk
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	FSubstrateOperator* OperatorA = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
	FSubstrateOperator* OperatorB = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.RightIndex);

	if (!OperatorA || !OperatorB)
	{
		const FString ErroneousInput = (!OperatorA && !OperatorB) ? TEXT("A and B") : (!OperatorA ? TEXT("A") : TEXT("B"));
		return Compiler->Errorf(TEXT("Substrate Select node has invalid input %s."), *ErroneousInput);
	}
	if (OperatorA->BSDFRegisteredSharedLocalBasis.NormalCodeChunk == INDEX_NONE || OperatorB->BSDFRegisteredSharedLocalBasis.NormalCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Substrate Select node requires both inputs to have a valid local basis. Unlit BSDF does not register a local basis, so it cannot be used with the Select node."));
	}

	const int32 NewNormalCodeChunk = SubstrateSelectNormal( OperatorA->BSDFRegisteredSharedLocalBasis.NormalCodeChunk, OperatorB->BSDFRegisteredSharedLocalBasis.NormalCodeChunk);
	// The tangent is optional so we treat it differently if INDEX_NONE is specified
	int32 NewTangentCodeChunk = INDEX_NONE;
	if (OperatorA->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE && OperatorB->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
	{
		NewTangentCodeChunk = SubstrateSelectNormal(OperatorA->BSDFRegisteredSharedLocalBasis.TangentCodeChunk, OperatorB->BSDFRegisteredSharedLocalBasis.TangentCodeChunk);
	}
	else if (OperatorA->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
	{
		NewTangentCodeChunk = OperatorA->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
	}
	else if (OperatorB->BSDFRegisteredSharedLocalBasis.TangentCodeChunk != INDEX_NONE)
	{
		NewTangentCodeChunk = OperatorB->BSDFRegisteredSharedLocalBasis.TangentCodeChunk;
	}
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NewNormalCodeChunk, NewTangentCodeChunk);

	int32 OutputCodeChunk = INDEX_NONE;
	if (SubstrateOperator.bUseParameterBlending)
	{
		OutputCodeChunk = Compiler->SubstrateSelectParameterBlending(ACodeChunk, BCodeChunk, SelectValueCodeChunk,
			Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis), 
			SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);
	}
	else
	{
		Compiler->Errorf(TEXT("The Select node can only use parameter blending to only select between one of two BSDF."));
	}

	// Propagate the parameter blended normal
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateSelectTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSelect& Select = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInputA = Select.A.GetTracedInput();
	FExpressionInput TracedInputB = Select.B.GetTracedInput();
	if (TracedInputA.Expression)
	{
		TracedInputA.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputA.OutputIndex);
	}
	if (TracedInputB.Expression)
	{
		TracedInputB.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputB.OutputIndex);
	}
	SubstrateMaterialInfo.AddGuid(Select.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateSelectTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateSelect& Select = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_SELECT, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), Select.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId(), Select.bUseParameterBlending);
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInputA = Select.A.GetTracedInput();
	FExpressionInput TracedInputB = Select.B.GetTracedInput();
	UMaterialExpression* ChildAExpression = TracedInputA.Expression;
	UMaterialExpression* ChildBExpression = TracedInputB.Expression;
	FSubstrateOperator* OpA = nullptr;
	FSubstrateOperator* OpB = nullptr;
	if (ChildAExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&Select, 0);
		OpA = ChildAExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &Select, TracedInputA.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	if (ChildBExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&Select, 1);
		OpB = ChildBExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &Select, TracedInputB.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.RightIndex, OpB);
	}

	// Since A or B can be used, we need to combine all their flag to support the most expenssive use case selected.
	CombineFlagForParameterBlending(SubstrateOperator, OpA, OpB);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateMetallicCorrectionTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateMetallicCorrection& MetallicCorrection = GetOwner();

	if (!MetallicCorrection.A.GetTracedInput().Expression)
	{
		return Compiler->Errorf(TEXT("Missing A input"));
	}

	Compiler->SubstrateTreeStackPush(&MetallicCorrection, 0);
	int32 ACodeChunk = MetallicCorrection.A.Compile(Compiler);
	Compiler->SubstrateTreeStackPop();
	int32 MetallicCodeChunk = MetallicCorrection.Metallic.GetTracedInput().Expression ? MetallicCorrection.Metallic.Compile(Compiler) : Compiler->Constant(1.0f);

	int32 OutputCodeChunk = INDEX_NONE;
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	if (SubstrateOperator.bUseParameterBlending)
	{
		// Propagate the parameter blended normal
		FSubstrateOperator* Operator = Compiler->SubstrateCompilationGetOperatorFromIndex(SubstrateOperator.LeftIndex);
		if (!Operator)
		{
			return Compiler->Errorf(TEXT("Missing input on metallic correction node."));
		}
		if (ACodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("A input graph could not be evaluated for parameter blending."));
		}
		if (MetallicCodeChunk == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Metallic input graph could not be evaluated for parameter blending."));
		}

		OutputCodeChunk = Compiler->SubstrateMetallicCorrectionParameterBlending(
			ACodeChunk, MetallicCodeChunk,
			SubstrateOperator.bRootOfParameterBlendingSubTree ? &SubstrateOperator : nullptr);

		// Propagate the parameter blended normal
		SubstrateOperator.BSDFRegisteredSharedLocalBasis = Operator->BSDFRegisteredSharedLocalBasis;
	}
	else
	{
		// Not an operator of the shader tree: it forces the metallic of the single BSDF it applies to, see FSubstrateTree::SubstrateMetallicCorrection.
		const int32 BSDFIndex = Substrate::GetMetallicCorrectionBSDFIndex([Compiler](int32 Index) -> const FSubstrateOperator* { return Compiler->SubstrateCompilationGetOperatorFromIndex(Index); }, SubstrateOperator);
		if (BSDFIndex == INDEX_NONE)
		{
			return Compiler->Errorf(TEXT("Substrate Metallic Correction could not find the single BSDF it applies to."));
		}
		OutputCodeChunk = Compiler->SubstrateMetallicCorrection(ACodeChunk, MetallicCodeChunk, BSDFIndex);
	}

	return OutputCodeChunk;
}

void FMaterialExpressionSubstrateMetallicCorrectionTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateMetallicCorrection& MetallicCorrection = GetOwner();

	if (!SubstrateMaterialInfo.PushSubstrateTreeStack())
	{
		return;
	}

	FExpressionInput TracedInputA = MetallicCorrection.A.GetTracedInput();
	if (TracedInputA.Expression)
	{
		TracedInputA.Expression->GatherSubstrateMaterialInfo(SubstrateMaterialInfo, TracedInputA.OutputIndex);
	}
	SubstrateMaterialInfo.AddGuid(MetallicCorrection.MaterialExpressionGuid);

	SubstrateMaterialInfo.PopSubstrateTreeStack();
}

FSubstrateOperator* FMaterialExpressionSubstrateMetallicCorrectionTranslation::SubstrateGenerateMaterialTopologyTree(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateMetallicCorrection& MetallicCorrection = GetOwner();

	FSubstrateOperator& SubstrateOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_METALLICCORRECTION, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), MetallicCorrection.MaterialExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
	if (SubstrateTranslatorData.GetSubstrateTreeOutOfStackDepthOccurred())
	{
		return &SubstrateOperator; // Out of stack space, return now to fail the compilation
	}

	FExpressionInput TracedInputA = MetallicCorrection.A.GetTracedInput();
	UMaterialExpression* ChildAExpression = TracedInputA.Expression;
	FSubstrateOperator* OpA = nullptr;
	if (ChildAExpression)
	{
		SubstrateTranslatorData.SubstrateTreeStackPush(&MetallicCorrection, 0);
		OpA = ChildAExpression->SubstrateGenerateMaterialTopologyTree(SubstrateTranslatorData, &MetallicCorrection, TracedInputA.OutputIndex);
		SubstrateTranslatorData.SubstrateTreeStackPop();
		AssignOperatorIndexIfNotNull(SubstrateOperator.LeftIndex, OpA);
	}
	CombineFlagForParameterBlending(SubstrateOperator, OpA);

	return &SubstrateOperator;
}



int32 FMaterialExpressionSubstrateTransmittanceToMFPTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateTransmittanceToMFP& TransmittanceToMFP = GetOwner();

	int32 TransmittanceColorCodeChunk = TransmittanceToMFP.TransmittanceColor.GetTracedInput().Expression ? TransmittanceToMFP.TransmittanceColor.Compile(Compiler) : Compiler->Constant(0.5f);
	int32 ThicknessCodeChunk = TransmittanceToMFP.Thickness.GetTracedInput().Expression ? TransmittanceToMFP.Thickness.Compile(Compiler) : Compiler->Constant(SUBSTRATE_LAYER_DEFAULT_THICKNESS_CM);
	if (TransmittanceColorCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("TransmittanceColor input graph could not be evaluated for TransmittanceToMFP."));
	}
	if (ThicknessCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("ThicknessCodeChunk input graph could not be evaluated for TransmittanceToMFP."));
	}
	return Compiler->SubstrateTransmittanceToMFP(
		TransmittanceColorCodeChunk,
		ThicknessCodeChunk,
		OutputIndex);
}

int32 FMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0Translation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0& MetalnessToDiffuseAlbedoF0 = GetOwner();

	int32 BaseColorCodeChunk = MetalnessToDiffuseAlbedoF0.BaseColor.GetTracedInput().Expression ? MetalnessToDiffuseAlbedoF0.BaseColor.Compile(Compiler) : Compiler->Constant(0.18f);
	int32 SpecularCodeChunk = MetalnessToDiffuseAlbedoF0.Specular.GetTracedInput().Expression ? MetalnessToDiffuseAlbedoF0.Specular.Compile(Compiler) : Compiler->Constant(0.5f);
	int32 MetallicCodeChunk = MetalnessToDiffuseAlbedoF0.Metallic.GetTracedInput().Expression ? MetalnessToDiffuseAlbedoF0.Metallic.Compile(Compiler) : Compiler->Constant(0.0f);
	if (BaseColorCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("BaseColor input graph could not be evaluated for MetalnessToDiffuseAlbedoF0."));
	}
	if (SpecularCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Specular input graph could not be evaluated for MetalnessToDiffuseAlbedoF0."));
	}
	if (MetallicCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Metallic input graph could not be evaluated for MetalnessToDiffuseAlbedoF0."));
	}
	return Compiler->SubstrateMetalnessToDiffuseAlbedoF0(
		BaseColorCodeChunk,
		SpecularCodeChunk,
		MetallicCodeChunk,
		OutputIndex);
}

int32 FMaterialExpressionSubstrateHazinessToSecondaryRoughnessTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateHazinessToSecondaryRoughness& HazinessToSecondaryRoughness = GetOwner();

	int32 BaseRoughnessCodeChunk = HazinessToSecondaryRoughness.BaseRoughness.GetTracedInput().Expression ? HazinessToSecondaryRoughness.BaseRoughness.Compile(Compiler) : Compiler->Constant(0.1f);
	int32 HazinessCodeChunk = HazinessToSecondaryRoughness.Haziness.GetTracedInput().Expression ? HazinessToSecondaryRoughness.Haziness.Compile(Compiler) : Compiler->Constant(0.5f);
	if (BaseRoughnessCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("BaseRoughness input graph could not be evaluated for HazinessToSecondaryRoughness."));
	}
	if (HazinessCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Haziness input graph could not be evaluated for HazinessToSecondaryRoughness."));
	}
	return Compiler->SubstrateHazinessToSecondaryRoughness(
		BaseRoughnessCodeChunk,
		HazinessCodeChunk,
		OutputIndex);
}

int32 FMaterialExpressionSubstrateThinFilmTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateThinFilm& ThinFilm = GetOwner();

	int32 NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, ThinFilm.Normal);

	int32 F0CodeChunk = ThinFilm.F0.GetTracedInput().Expression ? ThinFilm.F0.Compile(Compiler) : Compiler->Constant3(0.04f, 0.04f, 0.04f);
	int32 F90CodeChunk = ThinFilm.F90.GetTracedInput().Expression ? ThinFilm.F90.Compile(Compiler) : Compiler->Constant3(1.0f, 1.0f, 1.0f);

	int32 ThicknessCodeChunk = ThinFilm.Thickness.GetTracedInput().Expression ? ThinFilm.Thickness.Compile(Compiler) : Compiler->Constant(1.0f);
	int32 IORCodeChunk = ThinFilm.IOR.GetTracedInput().Expression ? ThinFilm.IOR.Compile(Compiler) : Compiler->Constant(1.44f);

	if (NormalCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("NormalCode input graph could not be evaluated for ThinFilm."));
	}
	if (F0CodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("F0 input graph could not be evaluated for ThinFilm."));
	}
	if (F90CodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("F90 input graph could not be evaluated for ThinFilm."));
	}
	if (ThicknessCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("Thickness input graph could not be evaluated for ThinFilm."));
	}
	if (IORCodeChunk == INDEX_NONE)
	{
		return Compiler->Errorf(TEXT("IOR input graph could not be evaluated for ThinFilm."));
	}

	return Compiler->SubstrateThinFilm(NormalCodeChunk, F0CodeChunk, F90CodeChunk, ThicknessCodeChunk, IORCodeChunk, OutputIndex);
}

#endif // WITH_EDITOR

// Return a conservative list of connected material attribute inputs
#if WITH_EDITOR
static uint64 GetConnectedMaterialAttributesInputs(const UMaterial* InMaterial)
{
	if (!InMaterial) return 0;
	return FMaterialAttributeDefinitionMap::GetConnectedMaterialAttributesBitmask(InMaterial->GetPartial<FMaterialBuildData>().GetExpressions());
}
#endif

#if WITH_EDITOR
UMaterialExpressionSubstrateConvertMaterialAttributes::UMaterialExpressionSubstrateConvertMaterialAttributes(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	struct FConstructorStatics
	{
		FText NAME_Strata;
		FConstructorStatics() : NAME_Strata(LOCTEXT("Substrate Conversion", "Substrate Conversion")) { }
	};
	static FConstructorStatics ConstructorStatics;
#if WITH_EDITORONLY_DATA
	MenuCategories.Add(ConstructorStatics.NAME_Strata);
#endif

#if WITH_EDITORONLY_DATA
	Outputs.Reset();
	Outputs.Add(FExpressionOutput(TEXT(""))); // Substrate
	bShowOutputNameOnPin = true;
#endif
}

FExpressionInput* UMaterialExpressionSubstrateConvertMaterialAttributes::GetInput(int32 InputIndex)
{
	switch (InputIndex)
	{
	case 0: return &MaterialAttributes;
	case 1: return &WaterScatteringCoefficients;
	case 2: return &WaterAbsorptionCoefficients;
	case 3: return &WaterPhaseG;
	case 4: return &ColorScaleBehindWater;
	default: return nullptr;
	}
}

int32 FMaterialExpressionSubstrateConvertMaterialAttributesTranslation::CompileCommon(class FMaterialCompiler* Compiler, int32 OutputIndex,
	const uint64 CachedConnectedMaterialAttributesInputs, FMaterialAttributesInput& MaterialAttributes, enum EMaterialShadingModel ShadingModelOverride,
	FExpressionInput& WaterScatteringCoefficients, FExpressionInput& WaterAbsorptionCoefficients, FExpressionInput& WaterPhaseG, FExpressionInput& ColorScaleBehindWater,
	const bool bHasSSS, USubsurfaceProfile* SSSProfile,
	FExpressionInput& ClearCoatNormal, FExpressionInput& CustomTangent)
{
	static const FGuid ClearCoatBottomNormalGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("ClearCoatBottomNormal"));
	static const FGuid CustomEyeTangentGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("CustomEyeTangent"));
	static const FGuid TransmittanceColorGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("TransmittanceColor"));
	static const FGuid ThinTranslucentSurfaceCoverageGuid = FMaterialAttributeDefinitionMap::GetCustomAttributeID(TEXT("ThinTranslucentSurfaceCoverage"));

	if (OutputIndex != 0)
	{
		return Compiler->Error(TEXT("Output pin index error"));
	}

	// We also cannot ignore the tangent when using the default Tangent because GetTangentBasis
	// used in SubstrateGetBSDFSharedBasis cannot be relied on for smooth tangent used for lighting on any mesh.

	const bool bHasAnisotropy = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, MP_Anisotropy);

	// Regular normal basis
	int32 NormalCodeChunk = MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Normal));
	NormalCodeChunk = Compiler->ForceCast(NormalCodeChunk, MCT_Float3, MFCF_ExactMatch | MFCF_ReplicateValue);

	// When computing NormalCodeChunk, we invoke TransformNormalFromRequestedBasisToWorld which requires input to be float or float3.
	// Certain material do not respect this requirement. We handle here a simple recovery when source material doesn't have a valid 
	// normal (e.g., vec2 normal), and avoid crashing the material compilation. The error will still be reported by the compiler up 
	// to the user, but the compilation will succeed.
	// This is done before TransformNormalFromRequestedBasisToWorld because TransformNormalFromRequestedBasisToWorld(INDEX_NONE) would crash inside GetParameterCode.
	if (NormalCodeChunk == INDEX_NONE) 
	{
		NormalCodeChunk = Compiler->VertexNormal();
	}
	NormalCodeChunk = Compiler->TransformNormalFromRequestedBasisToWorld(NormalCodeChunk);

	int32 TangentCodeChunk = INDEX_NONE;
	if (bHasAnisotropy)
	{
		TangentCodeChunk = MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Tangent));
		TangentCodeChunk = Compiler->ForceCast(TangentCodeChunk, MCT_Float3, MFCF_ExactMatch | MFCF_ReplicateValue);
		if (TangentCodeChunk == INDEX_NONE)
		{
			TangentCodeChunk = Compiler->VertexTangent(); // Similar fix as for NormalCodeChunk above.
		}
		TangentCodeChunk = Compiler->TransformNormalFromRequestedBasisToWorld(TangentCodeChunk);
	}
	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, TangentCodeChunk);
	const FString BasisIndexMacro = Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis);

	const bool bHasCoatNormal = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, ClearCoatBottomNormalGuid);
	// Clear coat normal basis
	int32 ClearCoat_NormalCodeChunk = INDEX_NONE;
	int32 ClearCoat_TangentCodeChunk = INDEX_NONE;
	FString ClearCoat_BasisIndexMacro;
	FSubstrateRegisteredSharedLocalBasis ClearCoat_NewRegisteredSharedLocalBasis;
	if (bHasCoatNormal)
	{
		ClearCoat_NormalCodeChunk = MaterialAttributes.CompileWithDefault(Compiler, ClearCoatBottomNormalGuid);
		ClearCoat_TangentCodeChunk = TangentCodeChunk;
		ClearCoat_NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, ClearCoat_NormalCodeChunk, ClearCoat_TangentCodeChunk);
		ClearCoat_BasisIndexMacro = Compiler->GetSubstrateSharedLocalBasisIndexMacro(ClearCoat_NewRegisteredSharedLocalBasis);
	}
	else if (ClearCoatNormal.IsConnected())
	{
		ClearCoat_NormalCodeChunk = CompileWithDefaultNormalWS(Compiler, ClearCoatNormal);
		ClearCoat_TangentCodeChunk = TangentCodeChunk;
		ClearCoat_NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, ClearCoat_NormalCodeChunk, ClearCoat_TangentCodeChunk);
		ClearCoat_BasisIndexMacro = Compiler->GetSubstrateSharedLocalBasisIndexMacro(ClearCoat_NewRegisteredSharedLocalBasis);
	}
	else
	{
		ClearCoat_NormalCodeChunk = NormalCodeChunk;
		ClearCoat_TangentCodeChunk = TangentCodeChunk;
		ClearCoat_NewRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;
		ClearCoat_BasisIndexMacro = BasisIndexMacro;
	}

	// Custom tangent. No need to register it as a local basis, as it is only used for eye shading internal conversion
	int32 CustomTangent_TangentCodeChunk = INDEX_NONE;
	const bool bHasCustomTangent = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, CustomEyeTangentGuid);
	if (bHasCustomTangent)
	{
		// Legacy code doesn't do tangent <-> world basis conversion on tangent output, when provided.
		CustomTangent_TangentCodeChunk = MaterialAttributes.CompileWithDefault(Compiler, CustomEyeTangentGuid); // CompileWithDefaultNormalWS(Compiler, CustomTangent, false /*bConvertToRequestedSpace*/);
		if (CustomTangent_TangentCodeChunk == INDEX_NONE)
		{
			// Nothing is plug in from the linked input, so specify world space normal the BSDF node expects.
			CustomTangent_TangentCodeChunk = Compiler->VertexNormal();
		}
	}
	else if (CustomTangent.IsConnected())
	{
		// Legacy code doesn't do tangent <-> world basis conversion on tangent output, when provided.
		CustomTangent_TangentCodeChunk = CompileWithDefaultNormalWS(Compiler, CustomTangent, false /*bConvertToRequestedSpace*/);
	}
	else
	{
		CustomTangent_TangentCodeChunk = NormalCodeChunk;
	}

	// SSS profile
	// Need to handle this by looking at the material instead of the node?
	int32 SSSProfileCodeChunk = INDEX_NONE;
	if (bHasSSS && SSSProfile)
	{
		SSSProfileCodeChunk = CreateSubsurfaceProfileParameter(Compiler, SSSProfile);
	}
	else
	{
		SSSProfileCodeChunk = CreateDefaultSubsurfaceProfileParameter(Compiler);
	}
	SSSProfileCodeChunk = SSSProfileCodeChunk != INDEX_NONE ? SSSProfileCodeChunk : Compiler->Constant(0.0f);

	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(Compiler->SubstrateTreeStackGetPathUniqueId());
	SubstrateOperator.BSDFRegisteredSharedLocalBasis = NewRegisteredSharedLocalBasis;

	// Opacity
	int32 OpacityCodeChunk = INDEX_NONE;
	if (!Compiler->SubstrateSkipsOpacityEvaluation())
	{
		// We evaluate opacity only for shading models and blending mode requiring it.
		// For instance, a translucent shader reading depth for soft fading should no evaluate opacity when an instance forces an opaque mode.
		OpacityCodeChunk = MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Opacity));
	}
	else
	{
		OpacityCodeChunk = Compiler->Constant(1.0f);
	}

	// Transmittance Color
	const bool bHasTransmittanceColor = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, TransmittanceColorGuid);
	int32 TransmittanceColorChunk = INDEX_NONE;
	if (bHasTransmittanceColor)
	{
		TransmittanceColorChunk = MaterialAttributes.CompileWithDefault(Compiler, TransmittanceColorGuid);
	}
	else
	{
		TransmittanceColorChunk = Compiler->Constant3(0.5f, 0.5f, 0.5f);
	}
	// Thin Translucent Surface Coverage
	const bool bHasThinTranslucentSurfaceCoverage = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, ThinTranslucentSurfaceCoverageGuid);
	int32 ThinTranslucentSurfaceCoverageChunk = INDEX_NONE;
	if (bHasThinTranslucentSurfaceCoverage)
	{
		ThinTranslucentSurfaceCoverageChunk = MaterialAttributes.CompileWithDefault(Compiler, ThinTranslucentSurfaceCoverageGuid);
	}
	else
	{
		ThinTranslucentSurfaceCoverageChunk = Compiler->Constant(1.0f);
	}

	int32 ShadingModelCodeChunk = MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_ShadingModel));
	const bool bHasShadingModelExpression = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, MP_ShadingModel)
		|| ShadingModelOverride == MSM_FromMaterialExpression; // In this case, rely on the default compilation to return DefaultLit.
	if (!bHasShadingModelExpression)
	{
		ShadingModelCodeChunk = Compiler->Constant(float(ShadingModelOverride));
	}
	int32 ShadingModelCount = Compiler->GetMaterialShadingModels().CountShadingModels();
	const bool bHasDynamicShadingModels = ShadingModelCount > 1;
	int32 OutputCodeChunk = Compiler->SubstrateConversionFromLegacy(
		bHasDynamicShadingModels,
		// Metalness workflow
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_BaseColor)),
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Specular)),
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Metallic)),
		// Roughness
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Roughness)),
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_Anisotropy)),
		// SSS
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_SubsurfaceColor)),
		SSSProfileCodeChunk,
		// Clear Coat / Custom
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_CustomData0)),// Clear coat
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_CustomData1)),// Clear coat roughness
		// Misc
		MaterialAttributes.CompileWithDefault(Compiler, FMaterialAttributeDefinitionMap::GetID(MP_EmissiveColor)),
		OpacityCodeChunk,
		TransmittanceColorChunk,
		ThinTranslucentSurfaceCoverageChunk,
		// Water
		CompileWithDefaultFloat3(Compiler, WaterScatteringCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Compiler, WaterAbsorptionCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Compiler, WaterPhaseG, 0.0f),
		CompileWithDefaultFloat3(Compiler, ColorScaleBehindWater, 1.0f, 1.0f, 1.0f),
		// Shading model
		ShadingModelCodeChunk,
		NormalCodeChunk,
		TangentCodeChunk,
		BasisIndexMacro,
		ClearCoat_NormalCodeChunk,
		ClearCoat_TangentCodeChunk,
		ClearCoat_BasisIndexMacro,
		CustomTangent_TangentCodeChunk,
		!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree) ? &SubstrateOperator : nullptr);

	return OutputCodeChunk;
}

int32 FMaterialExpressionSubstrateConvertMaterialAttributesTranslation::Compile(class FMaterialCompiler* Compiler, int32 OutputIndex)
{
	UMaterialExpressionSubstrateConvertMaterialAttributes& Convert = GetOwner();

	FExpressionInput DummyInput;
	return CompileCommon(Compiler, OutputIndex, GetConnectedMaterialAttributesInputs(Convert.Material), Convert.MaterialAttributes, Convert.ShadingModelOverride,
		Convert.WaterScatteringCoefficients, Convert.WaterAbsorptionCoefficients, Convert.WaterPhaseG, Convert.ColorScaleBehindWater,
		Convert.HasSSS(), Convert.SubsurfaceProfile,
		DummyInput, DummyInput);
}

int32 FMaterialExpressionSubstrateConvertMaterialAttributesTranslation::CompileDefaultSlab(FMaterialCompiler* Compiler, int32 EmissiveOverride)
{
	if (!Substrate::IsSubstrateEnabled())
	{
		return Compiler->SubstrateCreateAndRegisterNullMaterial();
	}

	FGuid PathUniqueId = Compiler->SubstrateTreeStackGetPathUniqueId();
	FSubstrateOperator& SubstrateOperator = Compiler->SubstrateCompilationGetOperator(PathUniqueId);

	int32 NormalCodeChunk = FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_Normal);

	const FSubstrateRegisteredSharedLocalBasis NewRegisteredSharedLocalBasis = SubstrateCompilationInfoCreateSharedLocalBasis(Compiler, NormalCodeChunk, INDEX_NONE);
	const FString BasisIndexMacro = Compiler->GetSubstrateSharedLocalBasisIndexMacro(NewRegisteredSharedLocalBasis);

	return Compiler->SubstrateConversionFromLegacy(
		false,
		// Metalness workflow
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_BaseColor),
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_Specular),
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_Metallic),
		// Roughness
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_Roughness),
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_Anisotropy),
		// SSS
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_SubsurfaceColor),
		CreateDefaultSubsurfaceProfileParameter(Compiler),
		// Clear Coat / Custom
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_CustomData0),// Clear coat
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_CustomData1),// Clear coat roughness
		// Misc
		EmissiveOverride != INDEX_NONE ? EmissiveOverride : FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_EmissiveColor),
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_Opacity),
		Compiler->Constant3(0.5f, 0.5f, 0.5f),
		Compiler->Constant(1.0f),
		// Water
		Compiler->Constant3(0.0f, 0.0f, 0.0f),
		Compiler->Constant3(0.0f, 0.0f, 0.0f),
		Compiler->Constant(0.0f),
		Compiler->Constant3(1.0f, 1.0f, 1.0f),
		// Shading model
		FMaterialAttributeDefinitionMap::CompileDefaultExpression(Compiler, MP_ShadingModel),
		NormalCodeChunk,
		INDEX_NONE,
		BasisIndexMacro,
		NormalCodeChunk,
		INDEX_NONE,
		BasisIndexMacro,
		NormalCodeChunk,
		(SubstrateOperator.Index != INDEX_NONE && SubstrateOperator.BSDFIndex != INDEX_NONE) && (!SubstrateOperator.bUseParameterBlending || (SubstrateOperator.bUseParameterBlending && SubstrateOperator.bRootOfParameterBlendingSubTree)) ? &SubstrateOperator : nullptr);
}

int32 FMaterialExpressionSubstrateConvertMaterialAttributesTranslation::CompileDefaultSlab(FMaterialCompiler* Compiler, FVector3f EmissiveOverride)
{
	return CompileDefaultSlab(Compiler, Compiler->Constant3(EmissiveOverride.X, EmissiveOverride.Y, EmissiveOverride.Z));
}

void UMaterialExpressionSubstrateConvertMaterialAttributes::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	UEdGraphNode* GraphNode = GetPartial<FMaterialExpressionGraphData>().GraphNode;
	if (GraphNode && PropertyChangedEvent.Property != nullptr)
	{
		GraphNode->ReconstructNode();
	}
	Super::PostEditChangeProperty(PropertyChangedEvent);
}

void UMaterialExpressionSubstrateConvertMaterialAttributes::GetCaption(TArray<FString>& OutCaptions) const
{
	OutCaptions.Add(TEXT("Substrate Convert Material Attributes"));
}

EMaterialValueType UMaterialExpressionSubstrateConvertMaterialAttributes::GetOutputValueType(int32 OutputIndex)
{
	switch (OutputIndex)
	{
	case 0: return MCT_Substrate;
	}
	check(false);
	return MCT_Float1;
}

EMaterialValueType UMaterialExpressionSubstrateConvertMaterialAttributes::GetInputValueType(int32 InputIndex)
{
	if (InputIndex == 0)	  return MCT_MaterialAttributes; // MaterialAttributes
	else if (InputIndex == 1) return MCT_Float3; // WaterScatteringCoefficients
	else if (InputIndex == 2) return MCT_Float3; // WaterAbsorptionCoefficients
	else if (InputIndex == 3) return MCT_Float1; // WaterPhaseG
	else if (InputIndex == 4) return MCT_Float3; // ColorScaleBehindWater
	else if (InputIndex == 5) return MCT_ShadingModel; // ShadingModelOverride (as it uses 'ShowAsInputPin' metadata)

	check(false);
	return MCT_Float1;
}

FName UMaterialExpressionSubstrateConvertMaterialAttributes::GetInputName(int32 InputIndex) const
{
	if (InputIndex == 0)		return TEXT("Attributes");
	else if (InputIndex == 1)	return TEXT("Water Scattering Coefficients (Water)");
	else if (InputIndex == 2)	return TEXT("Water Absorption Coefficients (Water)");
	else if (InputIndex == 3)	return TEXT("Water Phase G (Water)");
	else if (InputIndex == 4)	return TEXT("Color Scale BehindWater (Water)");
	else if (InputIndex == 5)	return TEXT("Shading Model From Expression");
	return NAME_None;
}

void UMaterialExpressionSubstrateConvertMaterialAttributes::GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip)
{
	switch (OutputIndex)
	{
	case 0: OutToolTip.Add(TEXT("TT Out Substrate Data")); break;
	}
	Super::GetConnectorToolTip(InputIndex, INDEX_NONE, OutToolTip);
}

bool UMaterialExpressionSubstrateConvertMaterialAttributes::IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return OutputIndex == 0;
}

bool UMaterialExpressionSubstrateConvertMaterialAttributes::IsResultMaterialAttributes(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard)
{
	return false;
}

void FMaterialExpressionSubstrateConvertMaterialAttributesTranslation::GatherSubstrateMaterialInfo(FSubstrateMaterialInfo& SubstrateMaterialInfo, int32 OutputIndex)
{
	UMaterialExpressionSubstrateConvertMaterialAttributes& Convert = GetOwner();

	const uint64 Cached = GetConnectedMaterialAttributesInputs(Convert.Material);

	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_BaseColor)) { SubstrateMaterialInfo.AddPropertyConnected(MP_BaseColor); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Metallic)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Metallic); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Specular)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Specular); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Roughness)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Roughness); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Anisotropy)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Anisotropy); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_EmissiveColor)) { SubstrateMaterialInfo.AddPropertyConnected(MP_EmissiveColor); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Normal)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Normal); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Tangent)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Tangent); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_SubsurfaceColor)) { SubstrateMaterialInfo.AddPropertyConnected(MP_SubsurfaceColor); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_CustomData0)) { SubstrateMaterialInfo.AddPropertyConnected(MP_CustomData0); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_CustomData1)) { SubstrateMaterialInfo.AddPropertyConnected(MP_CustomData1); }
	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_Opacity)) { SubstrateMaterialInfo.AddPropertyConnected(MP_Opacity); }

	if (FMaterialAttributeDefinitionMap::IsAttributeInBitmask(Cached, MP_ShadingModel) || Convert.ShadingModelOverride == MSM_FromMaterialExpression)
	{
		SubstrateMaterialInfo.AddPropertyConnected(MP_ShadingModel);

		// If the ShadingModel pin is plugged in, we must use a shading model from expression path.
		SubstrateMaterialInfo.SetShadingModelFromExpression(true);
	}
	else
	{
		// If the ShadingModel pin is NOT plugged in, we simply use the shading model selected on the root node drop box.
		if (Convert.ShadingModelOverride == MSM_Unlit) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Unlit); }
		if (Convert.ShadingModelOverride == MSM_DefaultLit) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_DefaultLit); }
		if (Convert.ShadingModelOverride == MSM_Subsurface) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceWrap); }
		if (Convert.ShadingModelOverride == MSM_PreintegratedSkin) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceWrap); }
		if (Convert.ShadingModelOverride == MSM_ClearCoat) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_ClearCoat); }
		if (Convert.ShadingModelOverride == MSM_SubsurfaceProfile) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceProfile); }
		if (Convert.ShadingModelOverride == MSM_TwoSidedFoliage) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SubsurfaceThinTwoSided); }
		if (Convert.ShadingModelOverride == MSM_Hair) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Hair); }
		if (Convert.ShadingModelOverride == MSM_Cloth) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Cloth); }
		if (Convert.ShadingModelOverride == MSM_Eye) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_Eye); }
		if (Convert.ShadingModelOverride == MSM_SingleLayerWater) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_SingleLayerWater); }
		if (Convert.ShadingModelOverride == MSM_ThinTranslucent) { SubstrateMaterialInfo.AddShadingModel(ESubstrateShadingModel::SSM_ThinTranslucent); }
	}

	if (Convert.SubsurfaceProfile)
	{
		SubstrateMaterialInfo.AddSubsurfaceProfile(Convert.SubsurfaceProfile);
	}
	SubstrateMaterialInfo.AddGuid(Convert.MaterialExpressionGuid);
}

FSubstrateOperator* UMaterialExpressionSubstrateConvertMaterialAttributes::SubstrateGenerateMaterialTopologyTreeCommon(
	class FMaterialCompiler* Compiler, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex,
	const uint64 CachedConnectedMaterialAttributesInputs, const bool bShadingModelFromMaterialExpression, const bool bIsEmissiveConnected)
{
	return SubstrateGenerateMaterialTopologyTreeCommon(Compiler->GetSubstrateTranslatorData(), ThisExpressionGuid, Parent, OutputIndex,
		CachedConnectedMaterialAttributesInputs, bShadingModelFromMaterialExpression, bIsEmissiveConnected);
}

FSubstrateOperator* UMaterialExpressionSubstrateConvertMaterialAttributes::SubstrateGenerateMaterialTopologyTreeCommon(
	struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex,
	const uint64 CachedConnectedMaterialAttributesInputs, const bool bShadingModelFromMaterialExpression, const bool bIsEmissiveConnected)
{
	// Note Thickness has no meaning/usage in the context of SubstrateLegacyConversionNode
	int32 ThicknessIndex = SubstrateTranslatorData.SubstrateThicknessStackGetThicknessIndex();

	const bool bHasAnisotropy = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, MP_Anisotropy);

	auto AddDefaultWorstCase = [&](ESubstrateBsdfFeature In)
	{
		FSubstrateOperator& SlabOperator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
		SlabOperator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
		SlabOperator.BSDFFeatures = In | (bHasAnisotropy ? ESubstrateBsdfFeature::Anisotropy : ESubstrateBsdfFeature::None);
		SlabOperator.ThicknessIndex = ThicknessIndex;

		return &SlabOperator;
	};

	// Get the shading models resulting from the UMaterial::RebuildShadingModelField().
	FMaterialShadingModelField ShadingModels = SubstrateTranslatorData.GetMaterialShadingModels();

	// Logic about shading models and complexity should match UMaterialExpressionSubstrateConvertMaterialAttributes::Compile.
	const bool bHasShadingModelFromExpression = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(CachedConnectedMaterialAttributesInputs, MP_ShadingModel) || bShadingModelFromMaterialExpression; // We keep HasShadingModelFromExpression in case all shading models cannot be safely recovered from material functions.
	if ((ShadingModels.CountShadingModels() > 1) || bHasShadingModelFromExpression)
	{
		ESubstrateBsdfFeature Features = ESubstrateBsdfFeature::None;
		AppendLegacyShadingModelToBSDFFeature(ShadingModels, bHasAnisotropy, Features);
		return AddDefaultWorstCase(Features);
	}
	else
	{
		check(ShadingModels.CountShadingModels() == 1);

		if (ShadingModels.HasShadingModel(MSM_Unlit))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
			Operator.ThicknessIndex = ThicknessIndex;
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_DefaultLit))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::None);
		}
		else if (ShadingModels.HasShadingModel(MSM_ThinTranslucent))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::None);
		}
		else if (ShadingModels.HasShadingModel(MSM_SubsurfaceProfile))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_Subsurface))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_TwoSidedFoliage))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_PreintegratedSkin))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::SSS);
		}
		else if (ShadingModels.HasShadingModel(MSM_Cloth))
		{
			return AddDefaultWorstCase(ESubstrateBsdfFeature::Fuzz);
		}
		else if (ShadingModels.HasShadingModel(MSM_ClearCoat))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
			Operator.ThicknessIndex = ThicknessIndex;
			Operator.BSDFFeatures = ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat | (bHasAnisotropy ? ESubstrateBsdfFeature::Anisotropy : ESubstrateBsdfFeature::None);
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_Hair))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_HAIR;
			Operator.BSDFFeatures = ESubstrateBsdfFeature::Hair;
			Operator.ThicknessIndex = ThicknessIndex;
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_Eye))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_EYE;
			Operator.BSDFFeatures = ESubstrateBsdfFeature::Eye;
			Operator.ThicknessIndex = ThicknessIndex;
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_SingleLayerWater))
		{
			FSubstrateOperator& Operator = SubstrateTranslatorData.SubstrateCompilationRegisterOperator(SUBSTRATE_OPERATOR_BSDF_LEGACY, SubstrateTranslatorData.SubstrateTreeStackGetPathUniqueId(), ThisExpressionGuid, Parent, SubstrateTranslatorData.SubstrateTreeStackGetParentPathUniqueId());
			Operator.BSDFType = SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER;
			Operator.ThicknessIndex = ThicknessIndex;
			Operator.bBSDFWritesEmissive = bIsEmissiveConnected;
			return &Operator;
		}
		else if (ShadingModels.HasShadingModel(MSM_Strata))
		{
			// We can get there with toon shading relying on MSM_Strata when a Select node can be either MA or a toon BSDF.
			return AddDefaultWorstCase(ESubstrateBsdfFeature::None);
		}

		check(false);
		static FSubstrateOperator DefaultOperatorOnError;
		return &DefaultOperatorOnError;
	}
}

FSubstrateOperator* FMaterialExpressionSubstrateConvertMaterialAttributesTranslation::SubstrateGenerateMaterialTopologyTree(struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, class UMaterialExpression* Parent, int32 OutputIndex)
{
	UMaterialExpressionSubstrateConvertMaterialAttributes& Convert = GetOwner();

	const uint64 Cached = GetConnectedMaterialAttributesInputs(Convert.Material);

	return UMaterialExpressionSubstrateConvertMaterialAttributes::SubstrateGenerateMaterialTopologyTreeCommon(
		SubstrateTranslatorData, Convert.MaterialExpressionGuid, Parent, OutputIndex,
		// Connected attributes always carry an emissive color, the default one when no expression sets it.
		Cached, Convert.ShadingModelOverride == MSM_FromMaterialExpression, Convert.MaterialAttributes.IsConnected());
}

bool UMaterialExpressionSubstrateConvertMaterialAttributes::HasSSS() const
{
	return SubsurfaceProfile != nullptr;
}

#endif // WITH_EDITOR

#undef LOCTEXT_NAMESPACE
