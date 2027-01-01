// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR

#include "Delegates/IntegerSequence.h"
#include "MaterialShared.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRValues.h"
#include "Rendering/SubstrateMaterialShared.h"
#include "SubstrateDefinitions.h"

#define UE_API MATERIALBUILD_API

class UMaterial;
class USubsurfaceProfile;
struct FColorMaterialInput;
struct FExpressionInput;
struct FScalarMaterialInput;

// Substrate BSDF and operator nodes shared by the expressions emitting them and the Substrate translation, which places
// them in the tree of the material. The expressions are in MaterialBuild, the translation is in Engine.

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                Substrate externs                                                 */
/*------------------------------------------------------------------------------------------------------------------*/

// Largest number of arguments a Substrate BSDF takes.
inline constexpr int32 GSubstrateMaxBSDFArguments = 32;

using FSubstrateArguments = TArray<MIR::FValueRef, TInlineAllocator<GSubstrateMaxBSDFArguments>>;

// Reports that a Substrate node was not connected to what places it in a tree.
UE_API void ReportUnplacedSubstrateNode(MIR::FExternAnalysisContext& Context);

namespace Substrate
{
	// The name of a Substrate operator type, for debug output and tree dumps.
	UE_API const TCHAR* GetSubstrateOperatorStr(int32 OperatorType);
}

// The Substrate material of an input left unconnected. Unlike the other nodes it needs no placement. In a Substrate tree
// it stands for a default slab BSDF.
struct FSubstrateDefaultSlabExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return
			{
				.Name = TEXTVIEW("SubstrateDefaultSlab"),
				.Type = MaterialTranslation::GetSubstrateTranslator().GetDataType(),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXT("GetInitialisedSubstrateData()");
	}
};

// A Substrate BSDF node, as its expression describes it. Its arguments are those of FSubstratePlacedBSDFExtern.
struct FSubstrateBSDFExtern
{
	// HLSL of the call to the shader function of the BSDF, see FSubstratePlacedBSDFExtern::Code.
	const TCHAR* Code = nullptr;

	// Optional. Replaces the arguments of the features the tree simplification took away from the BSDF.
	void (*ReduceFeatures)(FMaterialEmitter& Em, TArrayView<MIR::FValueRef> Arguments, ESubstrateBsdfFeature Features) = nullptr;

	// The expression that emitted the BSDF, for the editor to map tree operators to graph nodes.
	FGuid ExpressionGuid;

	ESubstrateBsdfFeature Features = ESubstrateBsdfFeature::None;
	uint8 BSDFType = SUBSTRATE_BSDF_TYPE_SLAB;
	uint8 SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_NONE;
	uint8 SubSurfaceType = MSS_None;

	// Indices of the arguments giving the normal and tangent of the shared local basis of the BSDF, the normal of the
	// basis of its clear coat, and the thickness it inherits from the tree. INDEX_NONE when the BSDF has none.
	int8 NormalArgument = INDEX_NONE;
	int8 TangentArgument = INDEX_NONE;
	int8 CoatNormalArgument = INDEX_NONE;
	int8 ThicknessArgument = INDEX_NONE;

	bool bWritesEmissive = false;
	bool bWritesAmbientOcclusion = false;

	// Whether the BSDF converts a material authored without Substrate.
	bool bLegacyConversion = false;

	bool bSupportsParameterBlending = true;

	MIR::FExternInfo GetInfo() const
	{
		return
			{
				.Name = TEXTVIEW("SubstrateBSDF"),
				.Type = MaterialTranslation::GetSubstrateTranslator().GetDataType(),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			};
	}

	void Analyze(MIR::FExternAnalysisContext& AnalysisContext)
	{
		ReportUnplacedSubstrateNode(AnalysisContext);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		checkf(false, TEXT("A Substrate BSDF node translates to HLSL through its placed counterpart, see PlaceSubstrateBSDF."));
	}

	void EmitDebugInfo(FString& Out) const
	{
		Out.Appendf(TEXT("Code=\"%s\""), Code);
	}

	void CopyTo(FSubstrateBSDFExtern& Other) const
	{
		Other.Code = Code;
		Other.ReduceFeatures = ReduceFeatures;
		Other.ExpressionGuid = ExpressionGuid;
		Other.Features = Features;
		Other.BSDFType = BSDFType;
		Other.SubUsage = SubUsage;
		Other.SubSurfaceType = SubSurfaceType;
		Other.NormalArgument = NormalArgument;
		Other.TangentArgument = TangentArgument;
		Other.CoatNormalArgument = CoatNormalArgument;
		Other.ThicknessArgument = ThicknessArgument;
		Other.bWritesEmissive = bWritesEmissive;
		Other.bWritesAmbientOcclusion = bWritesAmbientOcclusion;
		Other.bLegacyConversion = bLegacyConversion;
		Other.bSupportsParameterBlending = bSupportsParameterBlending;
	}
};

// A Substrate operator node, as its expression describes it, combining the Substrate materials it takes as first
// arguments. Its arguments are:
//   Horizontal: Background, Foreground, Mix          Vertical: Top, Base, Thickness
//   Weight:     A, Weight                            Add:      A, B
//   Select:     A, B, whether A is selected          MetallicCorrection: A, Metallic
struct FSubstrateOperatorExtern
{
	// The expression that emitted the operator, for the editor to map tree operators to graph nodes.
	FGuid ExpressionGuid;

	// One of SUBSTRATE_OPERATOR_x.
	uint8 OperatorType = SUBSTRATE_OPERATOR_WEIGHT;
	uint8 SubUsage = SUBSTRATE_OPERATOR_SUBUSAGE_NONE;

	// Whether the operator asks to blend the parameters of the materials it combines into a single BSDF.
	bool bRequestParameterBlending = false;

	MIR::FExternInfo GetInfo() const
	{
		return
			{
				.Name = TEXTVIEW("SubstrateOperator"),
				.Type = MaterialTranslation::GetSubstrateTranslator().GetDataType(),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			};
	}

	void Analyze(MIR::FExternAnalysisContext& AnalysisContext)
	{
		ReportUnplacedSubstrateNode(AnalysisContext);
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		checkf(false, TEXT("A Substrate operator node translates to HLSL through its placed counterpart, see PlaceSubstrateOperator."));
	}

	UE_API void EmitDebugInfo(FString& Out) const;

	void CopyTo(FSubstrateOperatorExtern& Other) const
	{
		Other.ExpressionGuid = ExpressionGuid;
		Other.OperatorType = OperatorType;
		Other.SubUsage = SubUsage;
		Other.bRequestParameterBlending = bRequestParameterBlending;
	}
};

template <typename TExtern, int32... Indices>
inline MIR::FValueRef EmitSubstrateBSDFUnpacked(FMaterialEmitter& Em, const TExtern& BSDF, TConstArrayView<MIR::FValueRef> Arguments, TIntegerSequence<int32, Indices...>)
{
	return Em.Extern<TExtern>(BSDF, Arguments[Indices]...);
}

template <typename TExtern, int32... Counts>
inline MIR::FValueRef EmitSubstrateBSDFDispatch(FMaterialEmitter& Em, const TExtern& BSDF, TConstArrayView<MIR::FValueRef> Arguments, TIntegerSequence<int32, Counts...>)
{
	MIR::FValueRef Result;
	((Arguments.Num() == Counts ? (void)(Result = EmitSubstrateBSDFUnpacked(Em, BSDF, Arguments, TMakeIntegerSequence<int32, Counts>())) : (void)0), ...);
	return Result;
}

// Emits a BSDF node (FSubstrateBSDFExtern) or a placed BSDF (FSubstratePlacedBSDFExtern) from an argument list. MIR
// externs take their arguments as a parameter pack, while the BSDFs take any number of them and placing one replaces
// some of them, so this unpacks the list for the count it has.
template <typename TExtern>
inline MIR::FValueRef EmitSubstrateBSDF(FMaterialEmitter& Em, const TExtern& BSDF, TConstArrayView<MIR::FValueRef> Arguments)
{
	check(Arguments.Num() <= GSubstrateMaxBSDFArguments);
	return EmitSubstrateBSDFDispatch(Em, BSDF, Arguments, TMakeIntegerSequence<int32, GSubstrateMaxBSDFArguments + 1>());
}

// Returns a BSDF node of the given type calling Code (see FSubstratePlacedBSDFExtern::Code), emitted by the expression being built.
UE_API FSubstrateBSDFExtern MakeSubstrateBSDF(const FMaterialEmitter& Em, uint8 BSDFType, const TCHAR* Code);

/*------------------------------------------------------------------------------------------------------------------*/
/*                                            Substrate expression inputs                                           */
/*------------------------------------------------------------------------------------------------------------------*/

// Normals and tangents are stored in the shared local bases normalized and in world space, so that nothing has to
// normalize them later.
MIR::FValueRef TransformNormalFromRequestedBasisToWorld(FMaterialEmitter& Em, MIR::FValueRef NormalArg);

UE_API MIR::FValueRef SelectRootPinMaterialAttribute(FMaterialEmitter& Em, MIR::FValueRef Value, const FExpressionInput& Input);

// Reads a root node pin as an attribute pin in compatibility mode, see FMaterialEmitter::TryAttributePinInput.
UE_API MIR::FValueRef TryRootPinInput(FMaterialEmitter& Em, const FExpressionInput& Input);

// The RootNodeInput overloads take their default from the constant of a root node pin when it has one.
MIR::FValueRef CompileWithDefaultFloat1(FMaterialEmitter& Em, FExpressionInput& Input, float X, const FScalarMaterialInput* RootNodeInput = nullptr);
MIR::FValueRef CompileWithDefaultFloat2(FMaterialEmitter& Em, FExpressionInput& Input, float X, float Y);
MIR::FValueRef CompileWithDefaultFloat3(FMaterialEmitter& Em, FExpressionInput& Input, MIR::FValueRef Default, const FColorMaterialInput* RootNodeInput = nullptr);
MIR::FValueRef CompileWithDefaultFloat3(FMaterialEmitter& Em, FExpressionInput& Input, float X, float Y, float Z, const FColorMaterialInput* RootNodeInput = nullptr);

enum class ESubstrateDefaultDirection
{
	Normal,
	Tangent,
};

// Reads DirectionInput as a world space direction, the vertex normal or tangent when it is unconnected or has no valid
// value. Substrate needs a valid normal and tangent on every BSDF to deduplicate their shared local bases.
MIR::FValueRef CompileWithDefaultDirectionWS(FMaterialEmitter& Em, FExpressionInput& DirectionInput, ESubstrateDefaultDirection DefaultDirection, bool bConvertToRequestedSpace = true);
MIR::FValueRef CompileWithDefaultNormalWS(FMaterialEmitter& Em, FExpressionInput& NormalInput, bool bConvertToRequestedSpace = true);
MIR::FValueRef CompileWithDefaultTangentWS(FMaterialEmitter& Em, FExpressionInput& TangentInput);

// Shading models of a material instance overriding the single shading model of its base material, unset otherwise. From
// the UI only a single shading model is selectable on an instance, which then applies whatever the graph selects.
TOptional<EMaterialShadingModel> GetInstanceShadingModelOverride(const FMaterialEmitter& Em);

// Emits the id of a subsurface or specular profile: a parameter the material sets to the id of its profile when
// rendering. Like legacy, it defaults to 1, a profile not in use.
MIR::FValueRef EmitProfileIdParameter(FMaterialEmitter& Em, FName ParameterName);

// Emits the id of a subsurface profile, that of the profile of the material when Profile is null.
MIR::FValueRef EmitSubsurfaceProfileParameter(FMaterialEmitter& Em, const USubsurfaceProfile* Profile);

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                  Substrate BSDFs                                                 */
/*------------------------------------------------------------------------------------------------------------------*/

// Arguments of a slab BSDF, in the order GetSubstrateSlabBSDF takes them. Tangent is not one of them: it is only added,
// last, to give the tangent of the shared local basis of an anisotropic slab.
enum class ESubstrateSlabArgument : int32
{
	Normal,
	DiffuseAlbedo,
	F0,
	F90,
	Roughness,
	Anisotropy,
	SSSProfileId,
	SSSMFP,
	SSSMFPScale,
	SSSPhaseAnisotropy,
	SSSType,
	EmissiveColor,
	SecondRoughness,
	SecondRoughnessWeight,
	SecondRoughnessAsSimpleClearCoat,
	ClearCoatUseSecondNormal,
	ClearCoatBottomNormal,
	FuzzAmount,
	FuzzColor,
	FuzzRoughness,
	GlintValue,
	GlintUV,
	SpecularProfileId,
	Thickness,
	IsThin,
	Tangent,
	Num = Tangent,
};

inline constexpr const TCHAR* GSubstrateSlabCode = TEXT(
	"GetSubstrateSlabBSDF(Parameters.SubstratePixelFootprint, /*Normal*/ $0, /*DiffuseAlbedo*/ $1, /*F0*/ $2, /*F90*/ $3, /*Roughness*/ $4, /*Anisotropy*/ $5, "
	"/*SSSProfileId*/ ExtractSubsurfaceProfileInt($6), /*bSupportDefaultSSSProfile*/ false, /*SSSMFP*/ $7, /*SSSMFPScale*/ $8, /*SSSPhaseAniso*/ $9, /*SSSType*/ $10, "
	"/*EmissiveColor*/ $11, /*SecondRoughness*/ $12, /*SecondRoughnessWeight*/ $13, /*SecondRoughnessAsSimpleClearCoat*/ $14, /*ClearCoatUseSecondNormal*/ $15, "
	"/*ClearCoatBottomNormal*/ $16, /*FuzzAmount*/ $17, /*FuzzColor*/ $18, /*FuzzRoughness*/ $19, /*GlintValue*/ $20, /*GlintUV*/ $21, /*SpecularProfileId*/ $22, "
	"/*Thickness*/ $23, /*IsThin*/ $24, /*IsAtBottom*/ $L, /*LocalBasisIndex*/ $B, $T)");

// Returns the arguments of a slab left at the values GetSubstrateSlabBSDF ignores, for the caller to fill what it has.
FSubstrateArguments MakeSubstrateSlabArguments(FMaterialEmitter& Em, const UMaterial* Material);

/*------------------------------------------------------------------------------------------------------------------*/
/*                                  Conversion of materials authored without Substrate                              */
/*------------------------------------------------------------------------------------------------------------------*/

namespace Substrate
{
	// Adds to BsdfFeatures the features of a slab standing for all of ShadingModels.
	void AppendLegacyShadingModelToBSDFFeature(const FMaterialShadingModelField& ShadingModels, const bool bAnisotropyEnabled, ESubstrateBsdfFeature& BsdfFeatures);
}

// Returns the BSDF converting a material authored without Substrate, and the shading model it converts when the shading
// model is not selected per pixel. bFromAttributes selects the conversion of a MaterialAttributes value (the
// ConvertMaterialAttributes node), which differs a little from that of the root node pins (the ShadingModels node).
//
// The arguments of the BSDF are, in order: BaseColor, Specular, Metallic, Roughness, Anisotropy, SubSurfaceColor,
// SubSurfaceProfileId, ClearCoat, ClearCoatRoughness, EmissiveColor, Opacity, ThinTranslucentTransmittanceColor,
// ThinTranslucentSurfaceCoverage, WaterScatteringCoefficients, WaterAbsorptionCoefficients, WaterPhaseG,
// ColorScaleBehindWater, ShadingModel, Normal, Tangent, ClearCoatNormal, CustomTangent.
FSubstrateBSDFExtern MakeSubstrateLegacyConversionBSDF(FMaterialEmitter& Em, bool bShadingModelFromExpression, bool bHasAnisotropy, bool bFromAttributes, TOptional<EMaterialShadingModel>& OutShadingModel);

inline constexpr int8 GSubstrateLegacyConversionCoatNormalArgument = 20;

// Whether the conversion of a material authored without Substrate reads an opacity of 1 instead of its opacity input, like
// the legacy translator (FHLSLMaterialTranslator::SubstrateSkipsOpacityEvaluation). For instance, a material instance
// forcing an opaque blend mode does not pay for the opacity its translucent parent computes.
UE_API bool SubstrateSkipsOpacityEvaluation(const FMaterialEmitter& Em);

#undef UE_API

#endif // WITH_EDITOR
