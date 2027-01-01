// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Materials/Translation/MaterialSubstrateBSDF.h"

#include "Engine/SubsurfaceProfile.h"
#include "MaterialDomain.h"
#include "MaterialExpressionIO.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialInterface.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialModuleData.h"

using FValueRef = MIR::FValueRef;

void ReportUnplacedSubstrateNode(MIR::FExternAnalysisContext& Context)
{
	Context.Error(TEXT("A Substrate material can only be connected to a Substrate operator or to the FrontMaterial pin of the material."));
}

namespace Substrate
{

const TCHAR* GetSubstrateOperatorStr(int32 OperatorType)
{
	switch (OperatorType)
	{
	case SUBSTRATE_OPERATOR_WEIGHT:
	{
		return TEXT("WEIGHT    ");
	}
	case SUBSTRATE_OPERATOR_VERTICAL:
	{
		return TEXT("VERTICAL  ");
	}
	case SUBSTRATE_OPERATOR_HORIZONTAL:
	{
		return TEXT("HORIZONTAL");
	}
	case SUBSTRATE_OPERATOR_ADD:
	{
		return TEXT("ADD       ");
	}
	case SUBSTRATE_OPERATOR_SELECT:
	{
		return TEXT("SELECT    ");
	}
	case SUBSTRATE_OPERATOR_BSDF:
	{
		return TEXT("BSDF      ");
	}
	case SUBSTRATE_OPERATOR_BSDF_LEGACY:
	{
		return TEXT("BSDFLEGACY");
	}
	case SUBSTRATE_OPERATOR_METALLICCORRECTION:
	{
		return TEXT("METALCORR ");
	}
	}
	return TEXT("UNKNOWN   ");
}

} // namespace Substrate

void FSubstrateOperatorExtern::EmitDebugInfo(FString& Out) const
{
	Out.Appendf(TEXT("Operator=%s"), Substrate::GetSubstrateOperatorStr(OperatorType));
}

FSubstrateBSDFExtern MakeSubstrateBSDF(const FMaterialEmitter& Em, uint8 BSDFType, const TCHAR* Code)
{
	const UMaterialExpression* Expression = Em.GetCurrentExpression();

	FSubstrateBSDFExtern BSDF;
	BSDF.Code = Code;
	BSDF.BSDFType = BSDFType;
	// The material root node, when converting a material authored without Substrate, has this identifier.
	BSDF.ExpressionGuid = Expression ? Expression->MaterialExpressionGuid : FGuid(0, 1, 2, 3);
	return BSDF;
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                            Substrate expression inputs                                           */
/*------------------------------------------------------------------------------------------------------------------*/

static bool IsTangentSpaceNormal(const FMaterialEmitter& Em)
{
	const UMaterial* Material = Em.GetBaseMaterial();
	check(Material);
	return Em.GetMaterialDomain() == MD_DeferredDecal || Material->bTangentSpaceNormal;
}

FValueRef TransformNormalFromRequestedBasisToWorld(FMaterialEmitter& Em, FValueRef NormalArg)
{
	if (IsTangentSpaceNormal(Em))
	{
		// See TransformTangentNormalToWorld definitions in MaterialTemplate.ush
		return Em.TransformVector(NormalArg, MCB_Tangent, MCB_World, false);
	}
	return Em.Multiply(NormalArg, Em.Rsqrt(Em.Dot(NormalArg, NormalArg)));
}

// Compatibility mode: when Substrate hidden conversion reads a root node pin carrying a MaterialAttributes value, select the
// attribute of that pin's property, like the legacy translator which compiles the pin with that property as the current attribute.
// Returns MP_MAX if Input is not a root node pin.
static EMaterialProperty FindRootPinProperty(FMaterialEmitter& Em, const FExpressionInput& Input)
{
	const UMaterialEditorOnlyData* EditorOnlyData = Em.GetBaseMaterial()->GetEditorOnlyData();
	if (!EditorOnlyData)
	{
		return MP_MAX;
	}

	const TPair<const FExpressionInput*, EMaterialProperty> RootPins[] =
	{
		{ &EditorOnlyData->BaseColor, MP_BaseColor },
		{ &EditorOnlyData->Metallic, MP_Metallic },
		{ &EditorOnlyData->Specular, MP_Specular },
		{ &EditorOnlyData->Roughness, MP_Roughness },
		{ &EditorOnlyData->Anisotropy, MP_Anisotropy },
		{ &EditorOnlyData->Normal, MP_Normal },
		{ &EditorOnlyData->Tangent, MP_Tangent },
		{ &EditorOnlyData->EmissiveColor, MP_EmissiveColor },
		{ &EditorOnlyData->Opacity, MP_Opacity },
		{ &EditorOnlyData->SubsurfaceColor, MP_SubsurfaceColor },
		{ &EditorOnlyData->ClearCoat, MP_CustomData0 },
		{ &EditorOnlyData->ClearCoatRoughness, MP_CustomData1 },
		{ &EditorOnlyData->AmbientOcclusion, MP_AmbientOcclusion },
		{ &EditorOnlyData->ShadingModelFromMaterialExpression, MP_ShadingModel },
		{ &EditorOnlyData->SurfaceThickness, MP_SurfaceThickness },
	};
	for (const TPair<const FExpressionInput*, EMaterialProperty>& RootPin : RootPins)
	{
		if (RootPin.Key == &Input)
		{
			return RootPin.Value;
		}
	}
	return MP_MAX;
}

FValueRef SelectRootPinMaterialAttribute(FMaterialEmitter& Em, FValueRef Value, const FExpressionInput& Input)
{
	if (!Em.IsCompatibilityMode() || !Value.IsValid() || !Em.IsMaterialAttributes(Value->Type))
	{
		return Value;
	}

	const EMaterialProperty Property = FindRootPinProperty(Em, Input);
	return Property != MP_MAX ? Value.To(Em.Subscript(Value, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property))) : Value;
}

FValueRef TryRootPinInput(FMaterialEmitter& Em, const FExpressionInput& Input)
{
	if (!Em.IsCompatibilityMode())
	{
		return Em.TryInput(&Input);
	}
	const EMaterialProperty Property = FindRootPinProperty(Em, Input);
	return Property != MP_MAX ? Em.TryAttributePinInput(&Input, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property)) : Em.TryInput(&Input);
}

// Reads Input as a float vector of NumComponents components, Default when it is unconnected or has no valid value.
// Substrate shader functions take no large world coordinates, so those are demoted.
static FValueRef CompileWithDefault(FMaterialEmitter& Em, FExpressionInput& Input, int32 NumComponents, FValueRef Default)
{
	FValueRef Value = Input.GetTracedInput().Expression ? TryRootPinInput(Em, Input) : Default;
	Value = SelectRootPinMaterialAttribute(Em, Value, Input);
	Value = Em.CastToFloatKind(Value);
	Value = Em.CastToFloat(Value, NumComponents);
	return Value.IsValid() ? Value : Default;
}

FValueRef CompileWithDefaultFloat1(FMaterialEmitter& Em, FExpressionInput& Input, float X, const FScalarMaterialInput* RootNodeInput)
{
	return CompileWithDefault(Em, Input, 1, Em.ConstantFloat(RootNodeInput && RootNodeInput->UseConstant ? RootNodeInput->Constant : X));
}

FValueRef CompileWithDefaultFloat2(FMaterialEmitter& Em, FExpressionInput& Input, float X, float Y)
{
	return CompileWithDefault(Em, Input, 2, Em.ConstantFloat2(FVector2f(X, Y)));
}

FValueRef CompileWithDefaultFloat3(FMaterialEmitter& Em, FExpressionInput& Input, FValueRef Default, const FColorMaterialInput* RootNodeInput)
{
	if (RootNodeInput && RootNodeInput->UseConstant)
	{
		Default = Em.ConstantFloat3(FVector3f(RootNodeInput->Constant.R, RootNodeInput->Constant.G, RootNodeInput->Constant.B));
	}
	return CompileWithDefault(Em, Input, 3, Default);
}

FValueRef CompileWithDefaultFloat3(FMaterialEmitter& Em, FExpressionInput& Input, float X, float Y, float Z, const FColorMaterialInput* RootNodeInput)
{
	return CompileWithDefaultFloat3(Em, Input, Em.ConstantFloat3(FVector3f(X, Y, Z)), RootNodeInput);
}

FValueRef CompileWithDefaultDirectionWS(FMaterialEmitter& Em, FExpressionInput& DirectionInput, ESubstrateDefaultDirection DefaultDirection, bool bConvertToRequestedSpace)
{
	const FValueRef Default = DefaultDirection == ESubstrateDefaultDirection::Normal ? Em.Builtin(MaterialBuiltins::VertexNormal) : Em.Builtin(MaterialBuiltins::VertexTangent);
	if (!DirectionInput.GetTracedInput().Expression)
	{
		return Default;
	}

	FValueRef Direction = TryRootPinInput(Em, DirectionInput);
	Direction = SelectRootPinMaterialAttribute(Em, Direction, DirectionInput);
	if (!Direction)
	{
		// A connected input with no value gives the world space default, which needs no basis transform.
		return Default;
	}

	Direction = Em.Cast(Direction, MIR::FType::MakeFloatVector(3));
	Direction = Em.CastToFloatKind(Direction);
	if (!Direction.IsValid())
	{
		Direction = Default;
	}

	// BSDFs always expect world space directions.
	return bConvertToRequestedSpace ? TransformNormalFromRequestedBasisToWorld(Em, Direction) : Direction;
}

FValueRef CompileWithDefaultNormalWS(FMaterialEmitter& Em, FExpressionInput& NormalInput, bool bConvertToRequestedSpace)
{
	return CompileWithDefaultDirectionWS(Em, NormalInput, ESubstrateDefaultDirection::Normal, bConvertToRequestedSpace);
}

FValueRef CompileWithDefaultTangentWS(FMaterialEmitter& Em, FExpressionInput& TangentInput)
{
	return CompileWithDefaultDirectionWS(Em, TangentInput, ESubstrateDefaultDirection::Tangent);
}

TOptional<EMaterialShadingModel> GetInstanceShadingModelOverride(const FMaterialEmitter& Em)
{
	const UMaterialInterface* MaterialInterface = Em.GetMaterialInterface();
	const UMaterial* BaseMaterial = Em.GetBaseMaterial();
	if (BaseMaterial && MaterialInterface && BaseMaterial != MaterialInterface)
	{
		const FMaterialShadingModelField ShadingModels = MaterialInterface->GetShadingModels();
		if (ShadingModels.IsValid() && ShadingModels.CountShadingModels() == 1 && ShadingModels != BaseMaterial->GetShadingModels())
		{
			return ShadingModels.GetFirstShadingModel();
		}
	}
	return {};
}

FValueRef EmitProfileIdParameter(FMaterialEmitter& Em, FName ParameterName)
{
	return Em.CastToFloat(Em.NamedPrimitiveUniform(ParameterName, Em.ConstantFloat(1.0f)), 1);
}

FValueRef EmitSubsurfaceProfileParameter(FMaterialEmitter& Em, const USubsurfaceProfile* Profile)
{
	return EmitProfileIdParameter(Em, Profile ? SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Profile) : UE::Materials::GetSubsurfaceProfileParameterName());
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                  Substrate BSDFs                                                 */
/*------------------------------------------------------------------------------------------------------------------*/

FSubstrateArguments MakeSubstrateSlabArguments(FMaterialEmitter& Em, const UMaterial* Material)
{
	const FValueRef Zero = Em.ConstantFloat(0.0f);
	const FValueRef Zero3 = Em.ConstantFloat3(FVector3f::ZeroVector);
	const FValueRef One = Em.ConstantFloat(1.0f);
	// The F0 of a dielectric of specular 0.5.
	const float DefaultF0 = 0.04f;

	FSubstrateArguments Arguments;
	Arguments.SetNum((int32)ESubstrateSlabArgument::Num);
	auto Argument = [&Arguments](ESubstrateSlabArgument Index) -> FValueRef&
	{
		return Arguments[(int32)Index];
	};

	Argument(ESubstrateSlabArgument::Normal) = Em.Builtin(MaterialBuiltins::VertexNormal);
	Argument(ESubstrateSlabArgument::DiffuseAlbedo) = Em.ConstantFloat3(FVector3f(0.18f));
	Argument(ESubstrateSlabArgument::F0) = Em.ConstantFloat3(FVector3f(DefaultF0));
	Argument(ESubstrateSlabArgument::F90) = Em.ConstantFloat3(FVector3f::OneVector);
	Argument(ESubstrateSlabArgument::Roughness) = Em.ConstantFloat(0.5f);
	Argument(ESubstrateSlabArgument::Anisotropy) = Zero;
	Argument(ESubstrateSlabArgument::SSSProfileId) = Zero;
	Argument(ESubstrateSlabArgument::SSSMFP) = Zero3;
	Argument(ESubstrateSlabArgument::SSSMFPScale) = One;
	Argument(ESubstrateSlabArgument::SSSPhaseAnisotropy) = Zero;
	Argument(ESubstrateSlabArgument::SSSType) = Em.ConstantFloat(float(MSS_None));
	Argument(ESubstrateSlabArgument::EmissiveColor) = Zero3;
	Argument(ESubstrateSlabArgument::SecondRoughness) = Zero;
	Argument(ESubstrateSlabArgument::SecondRoughnessWeight) = Zero;
	Argument(ESubstrateSlabArgument::SecondRoughnessAsSimpleClearCoat) = Zero;
	Argument(ESubstrateSlabArgument::ClearCoatUseSecondNormal) = Zero;
	Argument(ESubstrateSlabArgument::ClearCoatBottomNormal) = Zero3;
	Argument(ESubstrateSlabArgument::FuzzAmount) = Zero;
	Argument(ESubstrateSlabArgument::FuzzColor) = Zero3;
	Argument(ESubstrateSlabArgument::FuzzRoughness) = Em.ConstantFloat(0.5f);
	Argument(ESubstrateSlabArgument::GlintValue) = One;
	Argument(ESubstrateSlabArgument::GlintUV) = Em.ConstantFloat2(FVector2f::ZeroVector);
	Argument(ESubstrateSlabArgument::SpecularProfileId) = Zero;
	// The tree gives slabs their thickness when placing them.
	Argument(ESubstrateSlabArgument::Thickness) = Em.ConstantFloat(SUBSTRATE_LAYER_DEFAULT_THICKNESS_CM);
	Argument(ESubstrateSlabArgument::IsThin) = Material && Material->IsThinSurface() ? Em.ConstantTrue() : Em.ConstantFalse();
	return Arguments;
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                  Conversion of materials authored without Substrate                              */
/*------------------------------------------------------------------------------------------------------------------*/

void Substrate::AppendLegacyShadingModelToBSDFFeature(const FMaterialShadingModelField& ShadingModels, const bool bAnisotropyEnabled, ESubstrateBsdfFeature& BsdfFeatures)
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

// Describes the BSDF a material authored without Substrate converts to, from the shading models of the material.
static void SetSubstrateLegacyConversionBSDF(FSubstrateBSDFExtern& BSDF, FMaterialShadingModelField ShadingModels, bool bShadingModelFromExpression, bool bHasAnisotropy, bool bFromAttributes)
{
	const ESubstrateBsdfFeature Anisotropy = bHasAnisotropy ? ESubstrateBsdfFeature::Anisotropy : ESubstrateBsdfFeature::None;
	BSDF.bLegacyConversion = true;

	// Several shading models convert to the slab having the features of them all.
	if (ShadingModels.CountShadingModels() > 1 || bShadingModelFromExpression)
	{
		// Unlit only materials get the fast path.
		if (!bFromAttributes && ShadingModels.HasOnlyShadingModel(MSM_Unlit))
		{
			BSDF.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
			return;
		}

		// Eye and hair are tracked even though they are no slab features: they need the complex material packing.
		// Anisotropy applies to every shading model here, so it isn't left to the append function, which limits it to default lit and clear coat.
		BSDF.Features = Anisotropy;
		Substrate::AppendLegacyShadingModelToBSDFFeature(ShadingModels, false, BSDF.Features);
		return;
	}

	switch (ShadingModels.GetFirstShadingModel())
	{
		case MSM_Unlit:
			BSDF.BSDFType = SUBSTRATE_BSDF_TYPE_UNLIT;
			break;
		case MSM_ThinTranslucent:
			BSDF.Features = Anisotropy | (bFromAttributes ? ESubstrateBsdfFeature::None : ESubstrateBsdfFeature::MFPPluggedIn);
			break;
		case MSM_SubsurfaceProfile:
		case MSM_Subsurface:
		case MSM_TwoSidedFoliage:
		case MSM_PreintegratedSkin:
			BSDF.Features = Anisotropy | ESubstrateBsdfFeature::SSS;
			break;
		case MSM_Cloth:
			BSDF.Features = Anisotropy | ESubstrateBsdfFeature::Fuzz;
			break;
		case MSM_ClearCoat:
			BSDF.Features = Anisotropy | ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat;
			break;
		case MSM_Hair:
			BSDF.BSDFType = SUBSTRATE_BSDF_TYPE_HAIR;
			BSDF.Features = ESubstrateBsdfFeature::Hair;
			break;
		case MSM_Eye:
			BSDF.BSDFType = SUBSTRATE_BSDF_TYPE_EYE;
			BSDF.Features = ESubstrateBsdfFeature::Eye;
			break;
		case MSM_SingleLayerWater:
			BSDF.BSDFType = SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER;
			break;
		default:
			// Default lit, and MSM_Strata with toon shading when a Select node picks either material attributes or a toon BSDF.
			BSDF.Features = Anisotropy;
			break;
	}
}

// Call converting the properties of a material authored without Substrate, taking the arguments listed at MakeSubstrateLegacyConversionBSDF.
#define UE_SUBSTRATE_LEGACY_CONVERSION_CODE(Function) TEXT(Function \
	"(Parameters.SubstratePixelFootprint, $0, $1, $2, $3, $4, $5, ExtractSubsurfaceProfileInt($6), $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21, $B, $C, $T)")

static const TCHAR* const GSubstrateLegacyConversionStaticCode = UE_SUBSTRATE_LEGACY_CONVERSION_CODE("SubstrateConvertLegacyMaterialStatic");
static const TCHAR* const GSubstrateLegacyConversionDynamicCode = UE_SUBSTRATE_LEGACY_CONVERSION_CODE("SubstrateConvertLegacyMaterialDynamic");

#undef UE_SUBSTRATE_LEGACY_CONVERSION_CODE

static constexpr int8 GSubstrateLegacyConversionNormalArgument = 18;
static constexpr int8 GSubstrateLegacyConversionTangentArgument = 19;

FSubstrateBSDFExtern MakeSubstrateLegacyConversionBSDF(FMaterialEmitter& Em, bool bShadingModelFromExpression, bool bHasAnisotropy, bool bFromAttributes, TOptional<EMaterialShadingModel>& OutShadingModel)
{
	const UMaterialInterface* MaterialInterface = Em.GetMaterialInterface();
	const FMaterialShadingModelField MaterialShadingModels = MaterialInterface ? MaterialInterface->GetShadingModels() : FMaterialShadingModelField(MSM_DefaultLit);

	// A material instance overriding the shading model converts that single one.
	OutShadingModel = GetInstanceShadingModelOverride(Em);
	const bool bHasDynamicShadingModels = MaterialShadingModels.CountShadingModels() > 1 && !OutShadingModel.IsSet();

	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_SLAB, bHasDynamicShadingModels ? GSubstrateLegacyConversionDynamicCode : GSubstrateLegacyConversionStaticCode);
	SetSubstrateLegacyConversionBSDF(BSDF, Em.GetModuleParams().GetSubstrateShadingModels(), bShadingModelFromExpression, bHasAnisotropy, bFromAttributes);
	BSDF.NormalArgument = GSubstrateLegacyConversionNormalArgument;
	BSDF.TangentArgument = GSubstrateLegacyConversionTangentArgument;
	return BSDF;
}

bool SubstrateSkipsOpacityEvaluation(const FMaterialEmitter& Em)
{
	const UMaterialInterface* MaterialInterface = Em.GetMaterialInterface();
	if (!MaterialInterface || IsTranslucentBlendMode(*MaterialInterface))
	{
		return false;
	}

	// Exports and node previews always read the opacity.
	if (Em.IsMaterialExport() || Em.IsLightmassExport() || Em.GetModuleParams().PreviewExpression)
	{
		return false;
	}

	const FMaterialShadingModelField ShadingModels = MaterialInterface->GetShadingModels();
	return ShadingModels.CountShadingModels() == 1
		&& !ShadingModels.HasShadingModel(MSM_SingleLayerWater)
		&& !ShadingModels.HasShadingModel(MSM_Subsurface)
		&& !ShadingModels.HasShadingModel(MSM_SubsurfaceProfile)
		&& !ShadingModels.HasShadingModel(MSM_TwoSidedFoliage)
		&& !ShadingModels.HasShadingModel(MSM_PreintegratedSkin);
}

#endif // WITH_EDITOR
