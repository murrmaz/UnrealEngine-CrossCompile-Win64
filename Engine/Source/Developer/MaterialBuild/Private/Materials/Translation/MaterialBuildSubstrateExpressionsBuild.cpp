// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// The Build functions of the Substrate expressions. The Substrate tree the BSDFs are placed in is built in Engine.

#if WITH_EDITOR

#include "Engine/SpecularProfile.h"
#include "MaterialDomain.h"
#include "MaterialExpressionIO.h"
#include "Materials/Material.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialEditorBuildData.h"
#include "Materials/MaterialEditorOnlyData.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/Translation/MaterialBuiltins.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialSubstrateBSDF.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRValues.h"
#include "SubstrateDefinitions.h"

using FValueRef = MIR::FValueRef;

MIR::FValueRef UMaterialExpressionSubstrateShadingModels::BuildCommon(FMaterialEmitter& Em, UMaterial* Material,
	FExpressionInput& BaseColor, FExpressionInput& Specular, FExpressionInput& Metallic, FExpressionInput& Roughness, FExpressionInput& EmissiveColor,
	FExpressionInput& Opacity, FExpressionInput& SubSurfaceColor, FExpressionInput& ClearCoat, FExpressionInput& ClearCoatRoughness,
	FExpressionInput& ShadingModel, TEnumAsByte<enum EMaterialShadingModel> ShadingModelOverride,
	FExpressionInput& TransmittanceColor, FExpressionInput& ThinTranslucentSurfaceCoverage,
	FExpressionInput& WaterScatteringCoefficients, FExpressionInput& WaterAbsorptionCoefficients, FExpressionInput& WaterPhaseG, FExpressionInput& ColorScaleBehindWater,
	const bool bHasAnisotropy, FExpressionInput& Anisotropy,
	FExpressionInput& Normal, FExpressionInput& Tangent,
	FExpressionInput& ClearCoatNormal, FExpressionInput& CustomTangent,
	const bool bHasSSS, USubsurfaceProfile* SSSProfile,
	const class UMaterialEditorOnlyData* EditorOnlyData)
{
	const FMaterialShadingModelField ShadingModels = Em.GetModuleParams().GetSubstrateShadingModels();

	TOptional<EMaterialShadingModel> InstanceShadingModel;
	FSubstrateBSDFExtern BSDF = MakeSubstrateLegacyConversionBSDF(Em, ShadingModel.IsConnected(), bHasAnisotropy, false, InstanceShadingModel);
	if (BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_UNLIT)
	{
		// The unlit shading model writes emissive, while the unlit fast path of several shading models does not.
		BSDF.bWritesEmissive = ShadingModels.CountShadingModels() <= 1 && !ShadingModel.IsConnected();
	}
	else
	{
		BSDF.bWritesEmissive = EmissiveColor.IsConnected();

		// The eye shading model reads the iris normal and tangent from the clear coat normal and custom tangent.
		if (ShadingModels.HasShadingModel(MSM_Eye) || ShadingModel.IsConnected())
		{
			if (ClearCoatNormal.IsConnected())	{ BSDF.Features |= ESubstrateBsdfFeature::EyeIrisNormalPluggedIn; }
			if (CustomTangent.IsConnected())	{ BSDF.Features |= ESubstrateBsdfFeature::EyeIrisTangentPluggedIn; }
		}
	}

	// Converting the root node of a decal material makes a decal.
	if (EditorOnlyData && Em.GetMaterialDomain() == MD_DeferredDecal)
	{
		BSDF.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_DECAL;
	}

	const FValueRef NormalArg = CompileWithDefaultNormalWS(Em, Normal);
	const FValueRef TangentArg = CompileWithDefaultTangentWS(Em, Tangent);

	// The clear coat has its own shared local basis when it has its own normal.
	FValueRef ClearCoatNormalArg = NormalArg;
	if (ClearCoatNormal.IsConnected())
	{
		ClearCoatNormalArg = CompileWithDefaultNormalWS(Em, ClearCoatNormal);
		BSDF.CoatNormalArgument = GSubstrateLegacyConversionCoatNormalArgument;
	}

	FValueRef ShadingModelArg = ShadingModel.IsConnected() ? CompileWithDefaultFloat1(Em, ShadingModel, float(MSM_DefaultLit)) : Em.ConstantFloat(float(ShadingModelOverride));
	if (InstanceShadingModel.IsSet())
	{
		ShadingModelArg = Em.ConstantFloat(float(InstanceShadingModel.GetValue()));
	}

	const FSubstrateArguments Arguments =
	{
		CompileWithDefaultFloat3(Em, BaseColor, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->BaseColor : nullptr),
		CompileWithDefaultFloat1(Em, Specular, 0.5f, EditorOnlyData ? &EditorOnlyData->Specular : nullptr),
		CompileWithDefaultFloat1(Em, Metallic, 0.0f, EditorOnlyData ? &EditorOnlyData->Metallic : nullptr),
		CompileWithDefaultFloat1(Em, Roughness, 0.5f, EditorOnlyData ? &EditorOnlyData->Roughness : nullptr),
		CompileWithDefaultFloat1(Em, Anisotropy, 0.0f, EditorOnlyData ? &EditorOnlyData->Anisotropy : nullptr),
		CompileWithDefaultFloat3(Em, SubSurfaceColor, Em.SubsurfaceColorDefault(), EditorOnlyData ? &EditorOnlyData->SubsurfaceColor : nullptr),
		EmitSubsurfaceProfileParameter(Em, bHasSSS ? SSSProfile : nullptr),
		CompileWithDefaultFloat1(Em, ClearCoat, 1.0f, EditorOnlyData ? &EditorOnlyData->ClearCoat : nullptr),
		CompileWithDefaultFloat1(Em, ClearCoatRoughness, 0.1f, EditorOnlyData ? &EditorOnlyData->ClearCoatRoughness : nullptr),
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		SubstrateSkipsOpacityEvaluation(Em) ? FValueRef(Em.ConstantFloat(1.0f)) : CompileWithDefaultFloat1(Em, Opacity, 1.0f, EditorOnlyData ? &EditorOnlyData->Opacity : nullptr),
		CompileWithDefaultFloat3(Em, TransmittanceColor, 0.5f, 0.5f, 0.5f),
		CompileWithDefaultFloat1(Em, ThinTranslucentSurfaceCoverage, 1.0f),
		CompileWithDefaultFloat3(Em, WaterScatteringCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Em, WaterAbsorptionCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, WaterPhaseG, 0.0f),
		CompileWithDefaultFloat3(Em, ColorScaleBehindWater, 1.0f, 1.0f, 1.0f),
		ShadingModelArg,
		NormalArg,
		TangentArg,
		ClearCoatNormalArg,
		// Like legacy, a custom tangent is not converted between tangent and world space, and defaults to the normal.
		CustomTangent.IsConnected() ? CompileWithDefaultNormalWS(Em, CustomTangent, false) : NormalArg,
	};
	return EmitSubstrateBSDF(Em, BSDF, Arguments);
}

void UMaterialExpressionSubstrateShadingModels::Build(FMaterialEmitter& Em)
{
	Em.Output(0, BuildCommon(Em, Material.Get(),
		BaseColor, Specular, Metallic, Roughness, EmissiveColor,
		Opacity, SubSurfaceColor, ClearCoat, ClearCoatRoughness,
		ShadingModel, ShadingModelOverride,
		TransmittanceColor, ThinTranslucentSurfaceCoverage,
		WaterScatteringCoefficients, WaterAbsorptionCoefficients, WaterPhaseG, ColorScaleBehindWater,
		Anisotropy.IsConnected(), Anisotropy,
		Normal, Tangent,
		ClearCoatNormal, CustomTangent,
		HasSSS(), SubsurfaceProfile));
}

MIR::FValueRef UMaterialExpressionSubstrateConvertMaterialAttributes::BuildCommon(FMaterialEmitter& Em, UMaterial* Material,
	MIR::FValueRef AttrValue, TEnumAsByte<enum EMaterialShadingModel> ShadingModelOverride,
	FExpressionInput& WaterScatteringCoefficients, FExpressionInput& WaterAbsorptionCoefficients, FExpressionInput& WaterPhaseG, FExpressionInput& ColorScaleBehindWater,
	const bool bHasSSS, USubsurfaceProfile* SubsurfaceProfile,
	const bool bShadingModelFromExpression)
{
	auto GetAttribute = [&Em, AttrValue](EMaterialProperty Property) -> FValueRef
	{
		return Em.Subscript(AttrValue, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
	};

	// World space direction of a normal or tangent attribute.
	auto GetDirection = [&Em, &GetAttribute](EMaterialProperty Property, FValueRef Default) -> FValueRef
	{
		FValueRef Direction = Em.CastToFloatKind(Em.Cast(GetAttribute(Property), MIR::FType::MakeFloatVector(3)));
		return TransformNormalFromRequestedBasisToWorld(Em, Direction.IsValid() ? Direction : Default);
	};

	const uint64 ConnectedAttributes = Material ? FMaterialAttributeDefinitions::GetConnectedMaterialAttributesBitmask(Material->GetPartial<FMaterialBuildData>().GetExpressions()) : 0;
	const bool bHasAnisotropy = FMaterialAttributeDefinitions::IsAttributeInBitmask(ConnectedAttributes, MP_Anisotropy);
	const bool bHasShadingModelFromExpression = bShadingModelFromExpression || FMaterialAttributeDefinitions::IsAttributeInBitmask(ConnectedAttributes, MP_ShadingModel);

	TOptional<EMaterialShadingModel> InstanceShadingModel;
	FSubstrateBSDFExtern BSDF = MakeSubstrateLegacyConversionBSDF(Em, bHasShadingModelFromExpression, bHasAnisotropy, true, InstanceShadingModel);

	// Material attributes always carry an emissive color, the default one when no expression sets it, so water converted
	// from them writes emissive. Legacy does too, for any connected attributes input.
	const FValueRef EmissiveArg = GetAttribute(MP_EmissiveColor);
	BSDF.bWritesEmissive = BSDF.BSDFType == SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER && EmissiveArg.IsValid();

	const FValueRef NormalArg = GetDirection(MP_Normal, Em.Builtin(MaterialBuiltins::VertexNormal));
	const FValueRef TangentArg = GetDirection(MP_Tangent, Em.Builtin(MaterialBuiltins::VertexTangent));

	FValueRef OpacityArg = SubstrateSkipsOpacityEvaluation(Em) ? FValueRef() : GetAttribute(MP_Opacity);
	if (!OpacityArg.IsValid())
	{
		OpacityArg = Em.ConstantFloat(1.0f);
	}

	// The shading model attribute is read when it is selected per pixel or the node asks for it.
	const UMaterialInterface* MaterialInterface = Em.GetMaterialInterface();
	const bool bHasSeveralShadingModels = MaterialInterface && MaterialInterface->GetShadingModels().CountShadingModels() > 1;
	FValueRef ShadingModelArg = bHasSeveralShadingModels || ShadingModelOverride == MSM_FromMaterialExpression
		? GetAttribute(MP_ShadingModel)
		: Em.ConstantFloat(float(ShadingModelOverride));
	if (InstanceShadingModel.IsSet())
	{
		ShadingModelArg = Em.ConstantFloat(float(InstanceShadingModel.GetValue()));
	}

	const FSubstrateArguments Arguments =
	{
		GetAttribute(MP_BaseColor),
		GetAttribute(MP_Specular),
		GetAttribute(MP_Metallic),
		GetAttribute(MP_Roughness),
		GetAttribute(MP_Anisotropy),
		GetAttribute(MP_SubsurfaceColor),
		EmitSubsurfaceProfileParameter(Em, bHasSSS ? SubsurfaceProfile : nullptr),
		GetAttribute(MP_CustomData0),
		GetAttribute(MP_CustomData1),
		EmissiveArg,
		OpacityArg,
		// The thin translucent attributes are not material attributes, so they take the defaults legacy gives them unconnected.
		Em.ConstantFloat3(FVector3f(0.5f, 0.5f, 0.5f)),
		Em.ConstantFloat(1.0f),
		CompileWithDefaultFloat3(Em, WaterScatteringCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Em, WaterAbsorptionCoefficients, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, WaterPhaseG, 0.0f),
		CompileWithDefaultFloat3(Em, ColorScaleBehindWater, 1.0f, 1.0f, 1.0f),
		ShadingModelArg,
		NormalArg,
		TangentArg,
		// Material attributes have no clear coat normal nor custom tangent.
		NormalArg,
		NormalArg,
	};
	return EmitSubstrateBSDF(Em, BSDF, Arguments);
}

void UMaterialExpressionSubstrateConvertMaterialAttributes::Build(FMaterialEmitter& Em)
{
	FValueRef AttrValue = Em.Input(&MaterialAttributes);

	// Compatibility mode: legacy reads each attribute with CompileWithDefault, so a connected input with no value
	// gives the default attributes.
	if (!AttrValue && Em.IsCompatibilityMode())
	{
		AttrValue = Em.DefaultMaterialAttributes();
	}

	// Compatibility mode: a primitive passed through by a static switch yielding MaterialAttributes only sets BaseColor.
	MaterialTranslation::ApplyStaticSwitchPrimitive(Em, AttrValue);

	AttrValue = Em.CheckIsAggregate(AttrValue, Em.GetMaterialAttributesAggregate());
	UE_MIR_CHECK(Em, AttrValue);

	Em.Output(0, BuildCommon(Em, Material.Get(), AttrValue, ShadingModelOverride,
		WaterScatteringCoefficients, WaterAbsorptionCoefficients, WaterPhaseG, ColorScaleBehindWater,
		HasSSS(), SubsurfaceProfile,
		ShadingModelOverride == MSM_FromMaterialExpression));
}

// Gives the arguments of the features the slab lost the value turning each feature off.
static void ReduceSubstrateSlabFeatures(FMaterialEmitter& Em, TArrayView<FValueRef> Arguments, ESubstrateBsdfFeature Features)
{
	auto Reduce = [&Arguments, Features](ESubstrateBsdfFeature Feature, ESubstrateSlabArgument Index, FValueRef Off)
	{
		if (!EnumHasAnyFlags(Features, Feature))
		{
			Arguments[(int32)Index] = Off;
		}
	};

	Reduce(ESubstrateBsdfFeature::SSS, ESubstrateSlabArgument::SSSProfileId, EmitSubsurfaceProfileParameter(Em, nullptr));
	Reduce(ESubstrateBsdfFeature::MFPPluggedIn, ESubstrateSlabArgument::SSSMFP, Em.ConstantFloat3(FVector3f::ZeroVector));
	Reduce(ESubstrateBsdfFeature::EdgeColor, ESubstrateSlabArgument::F90, Em.ConstantFloat3(FVector3f::OneVector));
	Reduce(ESubstrateBsdfFeature::Fuzz, ESubstrateSlabArgument::FuzzAmount, Em.ConstantFloat(0.0f));
	Reduce(ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat, ESubstrateSlabArgument::SecondRoughnessWeight, Em.ConstantFloat(0.0f));
	Reduce(ESubstrateBsdfFeature::Anisotropy, ESubstrateSlabArgument::Anisotropy, Em.ConstantFloat(0.0f));
	Reduce(ESubstrateBsdfFeature::Glint, ESubstrateSlabArgument::GlintValue, Em.ConstantFloat(1.0f));
	Reduce(ESubstrateBsdfFeature::SpecularProfile, ESubstrateSlabArgument::SpecularProfileId, Em.ConstantFloat(0.0f));
}

void UMaterialExpressionSubstrateSlabBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_SLAB, GSubstrateSlabCode);
	BSDF.ReduceFeatures = &ReduceSubstrateSlabFeatures;
	BSDF.SubSurfaceType = SubSurfaceType;
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.NormalArgument = (int8)ESubstrateSlabArgument::Normal;
	BSDF.ThicknessArgument = (int8)ESubstrateSlabArgument::Thickness;

	if (HasEdgeColor())			{ BSDF.Features |= ESubstrateBsdfFeature::EdgeColor; }
	if (HasFuzz())				{ BSDF.Features |= ESubstrateBsdfFeature::Fuzz; }
	if (HasSecondRoughness())	{ BSDF.Features |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; }
	if (HasSSS())				{ BSDF.Features |= ESubstrateBsdfFeature::SSS; }
	if (HasMFPPluggedIn())		{ BSDF.Features |= ESubstrateBsdfFeature::MFPPluggedIn; }
	if (HasAnisotropy())		{ BSDF.Features |= ESubstrateBsdfFeature::Anisotropy; }
	if (HasGlint())				{ BSDF.Features |= ESubstrateBsdfFeature::Glint; }
	if (HasSpecularProfile())	{ BSDF.Features |= ESubstrateBsdfFeature::SpecularProfile; }
	// A slab with a subsurface profile has haziness to support the dual specular lobe of the profile.
	if (HasSSSProfile())		{ BSDF.Features |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; }

	const float DefaultF0 = DielectricSpecularToF0(0.5f);

	FSubstrateArguments Arguments = MakeSubstrateSlabArguments(Em, Material);
	auto Argument = [&Arguments](ESubstrateSlabArgument Index) -> FValueRef&
	{
		return Arguments[(int32)Index];
	};

	Argument(ESubstrateSlabArgument::Normal) = CompileWithDefaultNormalWS(Em, Normal);
	Argument(ESubstrateSlabArgument::DiffuseAlbedo) = CompileWithDefaultFloat3(Em, DiffuseAlbedo, 0.18f, 0.18f, 0.18f);
	Argument(ESubstrateSlabArgument::F0) = CompileWithDefaultFloat3(Em, F0, DefaultF0, DefaultF0, DefaultF0);
	Argument(ESubstrateSlabArgument::F90) = CompileWithDefaultFloat3(Em, F90, 1.0f, 1.0f, 1.0f);
	Argument(ESubstrateSlabArgument::Roughness) = CompileWithDefaultFloat1(Em, Roughness, 0.5f);
	Argument(ESubstrateSlabArgument::Anisotropy) = CompileWithDefaultFloat1(Em, Anisotropy, 0.0f);
	Argument(ESubstrateSlabArgument::SSSProfileId) = EmitSubsurfaceProfileParameter(Em, SubsurfaceProfile);
	if (SubSurfaceType != MSS_None)
	{
		Argument(ESubstrateSlabArgument::SSSMFP) = CompileWithDefaultFloat3(Em, SSSMFP, 0.0f, 0.0f, 0.0f);
	}
	Argument(ESubstrateSlabArgument::SSSMFPScale) = CompileWithDefaultFloat1(Em, SSSMFPScale, 1.0f);
	Argument(ESubstrateSlabArgument::SSSPhaseAnisotropy) = CompileWithDefaultFloat1(Em, SSSPhaseAnisotropy, 0.0f);
	Argument(ESubstrateSlabArgument::SSSType) = Em.ConstantFloat(float(SubSurfaceType));
	Argument(ESubstrateSlabArgument::EmissiveColor) = CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f);
	Argument(ESubstrateSlabArgument::SecondRoughness) = CompileWithDefaultFloat1(Em, SecondRoughness, 0.0f);
	Argument(ESubstrateSlabArgument::SecondRoughnessWeight) = CompileWithDefaultFloat1(Em, SecondRoughnessWeight, 0.0f);
	Argument(ESubstrateSlabArgument::FuzzAmount) = CompileWithDefaultFloat1(Em, FuzzAmount, 0.0f);
	Argument(ESubstrateSlabArgument::FuzzColor) = CompileWithDefaultFloat3(Em, FuzzColor, 0.0f, 0.0f, 0.0f);
	Argument(ESubstrateSlabArgument::FuzzRoughness) = HasFuzzRoughness() ? CompileWithDefaultFloat1(Em, FuzzRoughness, 0.5f) : Argument(ESubstrateSlabArgument::Roughness);
	Argument(ESubstrateSlabArgument::GlintValue) = CompileWithDefaultFloat1(Em, GlintValue, 1.0f);
	Argument(ESubstrateSlabArgument::GlintUV) = CompileWithDefaultFloat2(Em, GlintUV, 0.0f, 0.0f);
	if (SpecularProfile)
	{
		Argument(ESubstrateSlabArgument::SpecularProfileId) = EmitProfileIdParameter(Em, SpecularProfile::CreateSpecularProfileParameterName(SpecularProfile));
	}

	// The default tangent cannot be left out either: the tangent basis SubstrateGetBSDFSharedBasis derives from the
	// normal alone is not smooth enough to light any mesh with.
	if (HasAnisotropy())
	{
		BSDF.TangentArgument = (int8)Arguments.Add(CompileWithDefaultTangentWS(Em, Tangent));
	}

	UE_MIR_CHECK(Em);
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

void UMaterialExpressionSubstrateSimpleClearCoatBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_SLAB, GSubstrateSlabCode);
	BSDF.Features = ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat;
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.NormalArgument = (int8)ESubstrateSlabArgument::Normal;

	const float DefaultF0 = DielectricSpecularToF0(0.5f);

	FSubstrateArguments Arguments = MakeSubstrateSlabArguments(Em, Material);
	auto Argument = [&Arguments](ESubstrateSlabArgument Index) -> FValueRef&
	{
		return Arguments[(int32)Index];
	};

	Argument(ESubstrateSlabArgument::Normal) = CompileWithDefaultNormalWS(Em, Normal);
	Argument(ESubstrateSlabArgument::DiffuseAlbedo) = CompileWithDefaultFloat3(Em, DiffuseAlbedo, 0.18f, 0.18f, 0.18f);
	Argument(ESubstrateSlabArgument::F0) = CompileWithDefaultFloat3(Em, F0, DefaultF0, DefaultF0, DefaultF0);
	Argument(ESubstrateSlabArgument::Roughness) = CompileWithDefaultFloat1(Em, Roughness, 0.5f);
	Argument(ESubstrateSlabArgument::EmissiveColor) = CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f);
	// The clear coat is the second roughness lobe of the slab.
	Argument(ESubstrateSlabArgument::SecondRoughness) = CompileWithDefaultFloat1(Em, ClearCoatRoughness, 0.1f);
	Argument(ESubstrateSlabArgument::SecondRoughnessWeight) = CompileWithDefaultFloat1(Em, ClearCoatCoverage, 1.0f);
	Argument(ESubstrateSlabArgument::SecondRoughnessAsSimpleClearCoat) = Em.ConstantFloat(1.0f);

	// The layer under the clear coat has its own normal when the one connected is not the normal of the clear coat.
	if (BottomNormal.IsConnected())
	{
		const FValueRef BottomNormalArg = CompileWithDefaultNormalWS(Em, BottomNormal);
		if (BottomNormalArg != Argument(ESubstrateSlabArgument::Normal))
		{
			Argument(ESubstrateSlabArgument::ClearCoatUseSecondNormal) = Em.ConstantFloat(1.0f);
			Argument(ESubstrateSlabArgument::ClearCoatBottomNormal) = BottomNormalArg;
		}
	}

	UE_MIR_CHECK(Em);
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

void UMaterialExpressionSubstrateHairBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_HAIR, TEXT("GetSubstrateHairBSDF($0, $1, $2, $3, $4, $5, false/*bComplexTransmittance*/, $B)"));
	BSDF.Features = ESubstrateBsdfFeature::Hair;
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.NormalArgument = 6;

	const FSubstrateArguments Arguments =
	{
		CompileWithDefaultFloat3(Em, BaseColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, Scatter, 0.0f),
		CompileWithDefaultFloat1(Em, Specular, 0.5f),
		CompileWithDefaultFloat1(Em, Roughness, 0.5f),
		CompileWithDefaultFloat1(Em, Backlit, 1.0f),
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f),
		// The hair tangent is the normal of the shared local basis, so like legacy it defaults to the world space normal.
		CompileWithDefaultNormalWS(Em, Tangent),
	};
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

void UMaterialExpressionSubstrateEyeBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_EYE, TEXT("GetSubstrateEyeBSDF($0, $1, $2, $3, $4, $5, ExtractSubsurfaceProfileInt($6), $7, $B)"));
	BSDF.Features = ESubstrateBsdfFeature::Eye;
	if (IrisNormal.IsConnected())		{ BSDF.Features |= ESubstrateBsdfFeature::EyeIrisNormalPluggedIn; }
	if (IrisPlaneNormal.IsConnected())	{ BSDF.Features |= ESubstrateBsdfFeature::EyeIrisTangentPluggedIn; }
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.NormalArgument = 8;

	const FSubstrateArguments Arguments =
	{
		CompileWithDefaultFloat3(Em, DiffuseColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, Roughness, 0.5f),
		CompileWithDefaultFloat1(Em, IrisMask, 0.0f),
		CompileWithDefaultFloat1(Em, IrisDistance, 0.0f),
		CompileWithDefaultNormalWS(Em, IrisNormal),
		CompileWithDefaultNormalWS(Em, IrisPlaneNormal),
		EmitSubsurfaceProfileParameter(Em, SubsurfaceProfile),
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f),
		// Like legacy, the cornea normal defaults to the vertex tangent.
		CompileWithDefaultTangentWS(Em, CorneaNormal),
	};
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

MIR::FValueRef UMaterialExpressionSubstrateVolumetricFogCloudBSDF::BuildCommon(FMaterialEmitter& Em,
	FExpressionInput& Albedo, FExpressionInput& Extinction, FExpressionInput& EmissiveColor, FExpressionInput& AmbientOcclusion,
	bool bEmissiveOnly,
	const UMaterialEditorOnlyData* EditorOnlyData)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_VOLUMETRICFOGCLOUD, TEXT("GetSubstrateVolumeFogCloudBSDF($0, $1, $2, $3)"));
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.bWritesAmbientOcclusion = AmbientOcclusion.IsConnected();

	// Converting a material authored without Substrate reads the root node pins: Albedo is BaseColor and Extinction is SubsurfaceColor.
	FValueRef AlbedoArg = CompileWithDefaultFloat3(Em, Albedo, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->BaseColor : nullptr);
	FValueRef ExtinctionArg = CompileWithDefaultFloat3(Em, Extinction, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->SubsurfaceColor : nullptr);
	FValueRef AmbientOcclusionArg = CompileWithDefaultFloat1(Em, AmbientOcclusion, 1.0f, EditorOnlyData ? &EditorOnlyData->AmbientOcclusion : nullptr);

	// A material instance overriding the shading model selects whether the volume only emits.
	if (const TOptional<EMaterialShadingModel> InstanceShadingModel = GetInstanceShadingModelOverride(Em); InstanceShadingModel.IsSet())
	{
		bEmissiveOnly = InstanceShadingModel.GetValue() == MSM_Unlit;
	}
	if (bEmissiveOnly)
	{
		AlbedoArg = ExtinctionArg = Em.ConstantFloat3(FVector3f::ZeroVector);
		AmbientOcclusionArg = Em.ConstantFloat(1.0f);
	}

	const FSubstrateArguments Arguments =
	{
		AlbedoArg,
		ExtinctionArg,
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		AmbientOcclusionArg,
	};
	return EmitSubstrateBSDF(Em, BSDF, Arguments);
}

void UMaterialExpressionSubstrateVolumetricFogCloudBSDF::Build(FMaterialEmitter& Em)
{
	Em.Output(0, BuildCommon(Em, Albedo, Extinction, EmissiveColor, AmbientOcclusion, bEmissiveOnly));
}

void UMaterialExpressionSubstrateSingleLayerWaterBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_SINGLELAYERWATER, TEXT("GetSubstrateSingleLayerWaterBSDF($0, $1, $2, $3, $4, $5, $6, $7, $8, $9, $B)"));
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.bSupportsParameterBlending = false;
	BSDF.NormalArgument = 10;

	const FSubstrateArguments Arguments =
	{
		CompileWithDefaultFloat3(Em, BaseColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, Metallic, 0.0f),
		CompileWithDefaultFloat1(Em, Specular, 0.5f),
		CompileWithDefaultFloat1(Em, Roughness, 0.5f),
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, TopMaterialOpacity, 0.0f),
		CompileWithDefaultFloat3(Em, WaterAlbedo, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Em, WaterExtinction, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat1(Em, WaterPhaseG, 0.0f),
		CompileWithDefaultFloat3(Em, ColorScaleBehindWater, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultNormalWS(Em, Normal),
	};
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

// Returns an unlit BSDF of the given usage. Its arguments are the emissive color, the transmittance color and the normal.
static FSubstrateBSDFExtern MakeSubstrateUnlitBSDF(const FMaterialEmitter& Em, uint8 SubUsage)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_UNLIT, TEXT("GetSubstrateUnlitBSDF($0, $1, $2)"));
	BSDF.SubUsage = SubUsage;
	return BSDF;
}

void UMaterialExpressionSubstrateUnlitBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateUnlitBSDF(Em, SUBSTRATE_OPERATOR_SUBUSAGE_NONE);
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();

	const FSubstrateArguments Arguments =
	{
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Em, TransmittanceColor, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultNormalWS(Em, Normal),
	};
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

MIR::FValueRef UMaterialExpressionSubstrateLightFunction::BuildCommon(FMaterialEmitter& Em, FExpressionInput& Color, const UMaterialEditorOnlyData* EditorOnlyData)
{
	const FSubstrateArguments Arguments =
	{
		// Converting a material authored without Substrate reads the color from the EmissiveColor root node pin.
		CompileWithDefaultFloat3(Em, Color, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		// Light functions ignore transmittance, and need no normal.
		Em.ConstantFloat3(FVector3f(1.0f, 1.0f, 1.0f)),
		Em.ConstantFloat3(FVector3f(0.0f, 0.0f, 1.0f)),
	};
	return EmitSubstrateBSDF(Em, MakeSubstrateUnlitBSDF(Em, SUBSTRATE_OPERATOR_SUBUSAGE_LIGHTFUNCTION), Arguments);
}

void UMaterialExpressionSubstrateLightFunction::Build(FMaterialEmitter& Em)
{
	Em.Output(0, BuildCommon(Em, Color));
}

MIR::FValueRef UMaterialExpressionSubstratePostProcess::BuildCommon(FMaterialEmitter& Em, FExpressionInput& Color, FExpressionInput& Opacity, const UMaterialEditorOnlyData* EditorOnlyData)
{
	const FValueRef OpacityArg = CompileWithDefaultFloat1(Em, Opacity, 1.0f, EditorOnlyData ? &EditorOnlyData->Opacity : nullptr);

	const FSubstrateArguments Arguments =
	{
		// Converting a material authored without Substrate reads the color from the EmissiveColor root node pin.
		CompileWithDefaultFloat3(Em, Color, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		// Transmittance from opacity. Post processes need no normal.
		Em.Saturate(Em.Subtract(Em.ConstantFloat(1.0f), OpacityArg)),
		Em.ConstantFloat3(FVector3f(0.0f, 0.0f, 1.0f)),
	};
	return EmitSubstrateBSDF(Em, MakeSubstrateUnlitBSDF(Em, SUBSTRATE_OPERATOR_SUBUSAGE_POSTPROCESS), Arguments);
}

void UMaterialExpressionSubstratePostProcess::Build(FMaterialEmitter& Em)
{
	Em.Output(0, BuildCommon(Em, Color, Opacity));
}

MIR::FValueRef UMaterialExpressionSubstrateUI::BuildCommon(FMaterialEmitter& Em, FExpressionInput& Color, FExpressionInput& Opacity, const UMaterialEditorOnlyData* EditorOnlyData)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_UNLIT, TEXT("SubstrateCreateUIMaterial($0, $1)"));
	BSDF.SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_UI;

	const FSubstrateArguments Arguments =
	{
		// Converting a material authored without Substrate reads the color from the EmissiveColor root node pin.
		CompileWithDefaultFloat3(Em, Color, 0.0f, 0.0f, 0.0f, EditorOnlyData ? &EditorOnlyData->EmissiveColor : nullptr),
		CompileWithDefaultFloat1(Em, Opacity, 1.0f, EditorOnlyData ? &EditorOnlyData->Opacity : nullptr),
	};
	return EmitSubstrateBSDF(Em, BSDF, Arguments);
}

void UMaterialExpressionSubstrateUI::Build(FMaterialEmitter& Em)
{
	Em.Output(0, BuildCommon(Em, Color, Opacity));
}

void UMaterialExpressionSubstrateToonBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_TOON, TEXT("GetSubstrateToonBSDF($0, $1, $2, $3, $4, $5, $6, $7, $B, $T)"));
	BSDF.Features = ESubstrateBsdfFeature::Toon;
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.NormalArgument = 8;

	FSubstrateArguments Arguments =
	{
		// The id of the default toon profile is zero.
		CompileWithDefaultFloat1(Em, ToonProfile, 0.0f),
		CompileWithDefaultFloat3(Em, BaseColor, 0.18f, 0.18f, 0.18f),
		CompileWithDefaultFloat1(Em, Metallic, 0.0f),
		CompileWithDefaultFloat1(Em, Specular, 0.5f),
		CompileWithDefaultFloat1(Em, Roughness, 0.5f),
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f),
		// Unconnected pattern UVs are UV0 scaled by 10, which makes offset and hatching textures visible by default.
		PatternUVs.GetTracedInput().Expression ? CompileWithDefaultFloat2(Em, PatternUVs, 0.0f, 0.0f) : FValueRef(Em.Multiply(Em.TexCoord(0), Em.ConstantFloat(10.0f))),
		CompileWithDefaultFloat1(Em, Anisotropy, 0.0f),
		CompileWithDefaultNormalWS(Em, Normal),
	};
	if (Anisotropy.IsConnected())
	{
		BSDF.Features |= ESubstrateBsdfFeature::Anisotropy;
		BSDF.TangentArgument = (int8)Arguments.Add(CompileWithDefaultTangentWS(Em, Tangent));
	}
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

void UMaterialExpressionSubstrateVolumetric6AxisBSDF::Build(FMaterialEmitter& Em)
{
	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_VOLUMETRIC6AXIS, TEXT("GetSubstrateVolumetric6AxisBSDF($0, $1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $B, $T)"));
	BSDF.bWritesEmissive = EmissiveColor.IsConnected();
	BSDF.NormalArgument = 15;

	const FSubstrateArguments Arguments =
	{
		CompileWithDefaultFloat3(Em, Albedo, 0.18f, 0.18f, 0.18f),
		CompileWithDefaultFloat3(Em, BakedScatteringABC, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultFloat3(Em, BakedScatteringDEF, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultFloat3(Em, AAxis, 1.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Em, BAxis, 0.0f, 1.0f, 0.0f),
		CompileWithDefaultFloat3(Em, CAxis, 0.0f, 0.0f, 1.0f),
		CompileWithDefaultFloat3(Em, DAxis, -1.0f, 0.0f, 0.0f),
		CompileWithDefaultFloat3(Em, EAxis, 0.0f, -1.0f, 0.0f),
		CompileWithDefaultFloat3(Em, FAxis, 0.0f, 0.0f, -1.0f),
		CompileWithDefaultFloat1(Em, PhaseG, 0.0f),
		CompileWithDefaultFloat3(Em, EnvLightingNormalOverride, 0.0f, 0.0f, 0.0f),
		// Compile time constant so that the approximated normal code is removed when the override is connected.
		Em.ConstantBool(EnvLightingNormalOverride.IsConnected()),
		CompileWithDefaultFloat3(Em, EnvLightingMultipleScatteringFactor, 1.0f, 1.0f, 1.0f),
		CompileWithDefaultFloat1(Em, EnvLightingSharpness, 1.0f),
		CompileWithDefaultFloat3(Em, EmissiveColor, 0.0f, 0.0f, 0.0f),
		// This BSDF has no normal input, it always relies on the vertex normal.
		Em.Builtin(MaterialBuiltins::VertexNormal),
	};
	Em.Output(0, EmitSubstrateBSDF(Em, BSDF, Arguments));
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                Substrate operators                                               */
/*------------------------------------------------------------------------------------------------------------------*/

// Outputs the operator the expression being built stands for, combining the materials A and B. Arguments are those of
// the unplaced operator, see FSubstrateOperatorExtern.
template <typename... TArguments>
static void OutputSubstrateOperator(FMaterialEmitter& Em, uint8 OperatorType, bool bRequestParameterBlending, uint8 SubUsage, TArguments... Arguments)
{
	UE_MIR_CHECK(Em, Arguments...);

	// Compatibility mode: like legacy, an input with no value gives no value.
	if ((!Arguments || ...))
	{
		return;
	}

	FSubstrateOperatorExtern Operator;
	Operator.ExpressionGuid = Em.GetCurrentExpression()->MaterialExpressionGuid;
	Operator.OperatorType = OperatorType;
	Operator.SubUsage = SubUsage;
	Operator.bRequestParameterBlending = bRequestParameterBlending;
	Em.Output(0, Em.Extern<FSubstrateOperatorExtern>(Operator, Arguments...));
}

void UMaterialExpressionSubstrateHorizontalMixing::Build(FMaterialEmitter& Em)
{
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_HORIZONTAL, bUseParameterBlending, SUBSTRATE_OPERATOR_SUBUSAGE_NONE,
		Em.Input(&Background), Em.Input(&Foreground), CompileWithDefaultFloat1(Em, Mix, 0.5f));
}

void UMaterialExpressionSubstrateVerticalLayering::Build(FMaterialEmitter& Em)
{
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_VERTICAL, bUseParameterBlending, SUBSTRATE_OPERATOR_SUBUSAGE_NONE,
		Em.Input(&Top), Em.Input(&Base), CompileWithDefaultFloat1(Em, Thickness, SUBSTRATE_LAYER_DEFAULT_THICKNESS_CM));
}

void UMaterialExpressionSubstrateAdd::Build(FMaterialEmitter& Em)
{
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_ADD, bUseParameterBlending, SUBSTRATE_OPERATOR_SUBUSAGE_NONE,
		Em.Input(&A), Em.Input(&B));
}

// Compatibility mode: legacy reads a weight only when connected, without defaulting it when it has no value.
static FValueRef CompileSubstrateWeight(FMaterialEmitter& Em, FExpressionInput& Weight)
{
	return Em.IsCompatibilityMode() && Em.IsInputConnected(&Weight) && !Em.TryInput(&Weight) ? FValueRef() : CompileWithDefaultFloat1(Em, Weight, 1.0f);
}

void UMaterialExpressionSubstrateWeight::Build(FMaterialEmitter& Em)
{
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_WEIGHT, false, SUBSTRATE_OPERATOR_SUBUSAGE_NONE,
		Em.Input(&A), CompileSubstrateWeight(Em, Weight));
}

void UMaterialExpressionSubstrateConvertToDecal::Build(FMaterialEmitter& Em)
{
	// A decal is the weight operator giving its coverage to the single BSDF its material blends into.
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_WEIGHT, true, SUBSTRATE_OPERATOR_SUBUSAGE_DECAL,
		Em.Input(&DecalMaterial), CompileSubstrateWeight(Em, Coverage));
}

void UMaterialExpressionSubstrateMetallicCorrection::Build(FMaterialEmitter& Em)
{
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_METALLICCORRECTION, false, SUBSTRATE_OPERATOR_SUBUSAGE_NONE,
		Em.Input(&A), CompileWithDefaultFloat1(Em, Metallic, 1.0f));
}

void UMaterialExpressionSubstrateSelect::Build(FMaterialEmitter& Em)
{
	// An unconnected select value is zero, selecting A.
	const FValueRef SelectsA = Em.LessThanOrEquals(CompileWithDefaultFloat1(Em, SelectValue, 0.0f), Em.ConstantFloat(Threshold));
	OutputSubstrateOperator(Em, SUBSTRATE_OPERATOR_SELECT, bUseParameterBlending, SUBSTRATE_OPERATOR_SUBUSAGE_NONE,
		Em.Input(&A), Em.Input(&B), SelectsA);
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                            Substrate utility expressions                                         */
/*------------------------------------------------------------------------------------------------------------------*/

void UMaterialExpressionSubstrateTransmittanceToMFP::Build(FMaterialEmitter& Em)
{
	FValueRef TransmittanceColorArg	= TransmittanceColor.GetTracedInput().Expression	? Em.TryInput(&TransmittanceColor)	: Em.ConstantFloat(0.5f);
	FValueRef ThicknessArg			= Thickness.GetTracedInput().Expression				? Em.TryInput(&Thickness)			: Em.ConstantFloat(SUBSTRATE_LAYER_DEFAULT_THICKNESS_CM);

	if (!TransmittanceColorArg.IsValid())
	{
		UE_MIR_ERROR(Em, TEXT("TransmittanceColor input graph could not be evaluated for TransmittanceToMFP."));
	}
	if (!ThicknessArg.IsValid())
	{
		UE_MIR_ERROR(Em, TEXT("Thickness input graph could not be evaluated for TransmittanceToMFP."));
	}

	MIR::FValueRef MFPArg = Em.Extern<MIR::FExternSimpleHLSL>(
		{
			MIR::EExternSimpleType::Float3,
			TEXT("(TransmittanceToMeanFreePath($0, $1 * CENTIMETER_TO_METER) * METER_TO_CENTIMETER)")
		}, TransmittanceColorArg, ThicknessArg);

	Em.Output(0, MFPArg);
	Em.Output(1, ThicknessArg);
}

void UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0::Build(FMaterialEmitter& Em)
{
	FValueRef BaseColorArg	= BaseColor.GetTracedInput().Expression	? Em.TryInput(&BaseColor)	: Em.ConstantFloat(0.18f);
	FValueRef SpecularArg	= Specular.GetTracedInput().Expression	? Em.TryInput(&Specular)	: Em.ConstantFloat(0.5f);
	FValueRef MetallicArg	= Metallic.GetTracedInput().Expression	? Em.TryInput(&Metallic)	: Em.ConstantFloat(0.0f);

	MIR::FValueRef DiffuseAlbedoArg = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("ComputeDiffuseAlbedo($0, saturate($1))") }, BaseColorArg, MetallicArg);
	MIR::FValueRef F0Arg = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("ComputeF0($0, $1, saturate($2))") }, SpecularArg, BaseColorArg, MetallicArg);

	Em.Output(0, DiffuseAlbedoArg);
	Em.Output(1, F0Arg);
}

void UMaterialExpressionSubstrateHazinessToSecondaryRoughness::Build(FMaterialEmitter& Em)
{
	FValueRef BaseRoughnessArg	= BaseRoughness.GetTracedInput().Expression ?	Em.TryInput(&BaseRoughness)	: Em.ConstantFloat(0.1f);
	FValueRef HazinessArg		= Haziness.GetTracedInput().Expression ?		Em.TryInput(&Haziness)		: Em.ConstantFloat(0.5f);

	MIR::FValueRef HazeRoughnessArg = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("SubstrateComputeHazeRoughness(saturate($0))") }, BaseRoughnessArg);
	MIR::FValueRef HazeWeightArg = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("SubstrateComputeHazeWeight(saturate($0), saturate($1))") }, BaseRoughnessArg, HazinessArg);

	Em.Output(0, HazeRoughnessArg);
	Em.Output(1, HazeWeightArg);
}

void UMaterialExpressionSubstrateThinFilm::Build(FMaterialEmitter& Em)
{
	FValueRef NormalArg		= CompileWithDefaultNormalWS(Em, Normal, false);

	FValueRef F0Arg			= F0.GetTracedInput().Expression ?			Em.TryInput(&F0)		: Em.ConstantFloat(0.04f);
	FValueRef F90Arg		= F90.GetTracedInput().Expression ?			Em.TryInput(&F90)		: Em.ConstantFloat(1.0f);
	FValueRef ThicknessArg	= Thickness.GetTracedInput().Expression ?	Em.TryInput(&Thickness)	: Em.ConstantFloat(1.0f);
	FValueRef IORArg		= IOR.GetTracedInput().Expression ?			Em.TryInput(&IOR)		: Em.ConstantFloat(1.44f);

	FValueRef NoV = Em.Dot(NormalArg, Em.Builtin(MaterialBuiltins::CameraVector));

	// SUBSTRATE_TODO: SubstrateGetThinFilmF0F90 is called twice, read both results from a single call instead.
	Em.Output(0, Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("SubstrateGetThinFilmF0F90($0, $1, $2, $3, $4).F0") }, NoV, F0Arg, F90Arg, ThicknessArg, IORArg));
	Em.Output(1, Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("SubstrateGetThinFilmF0F90($0, $1, $2, $3, $4).F90") }, NoV, F0Arg, F90Arg, ThicknessArg, IORArg));
}

void UMaterialExpressionSubstrateToonProfileParameter::Build(FMaterialEmitter& Em)
{
	// A toon profile id is a float bound to a toon profile parameter. The id of the default toon profile is zero.
	const FValueRef Default = Em.ConstantFloat(0.0f);
	const FValueRef ToonProfileIdArg = ParameterName != NAME_None ? Em.NamedPrimitiveUniform(ParameterName, Default, EMaterialParameterType::ToonProfile) : FValueRef();
	Em.Output(0, ToonProfileIdArg.IsValid() ? ToonProfileIdArg : Default);
}

void UMaterialExpressionSubstrateSelectToonProfile::Build(FMaterialEmitter& Em)
{
	if (!A.GetTracedInput().Expression)
	{
		UE_MIR_ERROR(Em, TEXT("Missing A input"));
	}
	if (!B.GetTracedInput().Expression)
	{
		UE_MIR_ERROR(Em, TEXT("Missing B input"));
	}

	FValueRef AArg = Em.TryInput(&A);
	FValueRef BArg = Em.TryInput(&B);

	// An unconnected select value is zero, selecting A.
	FValueRef SelectValueArg = CompileWithDefaultFloat1(Em, SelectValue, 0.0f);
	Em.Output(0, Em.Select(Em.LessThanOrEquals(SelectValueArg, Em.ConstantFloat(Threshold)), AArg, BArg));
}

#endif // WITH_EDITOR
