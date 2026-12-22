// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Materials/Translation/MaterialSubstrateTranslation.h"

#include "Engine/SpecularProfile.h"
#include "Engine/SubsurfaceProfile.h"
#include "MaterialDomain.h"
#include "MaterialExpressionIO.h"
#include "MaterialShared.h"
#include "Delegates/IntegerSequence.h"
#include "Materials/Material.h"
#include "Materials/MaterialEditorOnlyData.h"
#if WITH_EDITORONLY_DATA
#include "Materials/MaterialBuildData.h"
#endif
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitionMap.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpressionSubstrate.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "Materials/SubstrateTranslatorCommon.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialCompatibility.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRUserData.h"
#include "MIR/MIRValues.h"
#include "SubstrateDefinitions.h"

using FValueRef = MIR::FValueRef;

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                 Substrate state                                                  */
/*------------------------------------------------------------------------------------------------------------------*/

static const MIR::FNamedUserType GSubstrateDataType{ TEXTVIEW("FSubstrateData") };

// Names of the custom outputs the front material of each compilation context is evaluated through.
static const TCHAR* const GSubstrateFrontMaterialOutputNames[Substrate::SCC_MAX] = { TEXT("SubstrateFrontMaterial"), TEXT("SubstrateFrontMaterialFullySimplified") };

// Suffix of the pixel parameters members holding the Substrate tree and shared local bases of each compilation context.
static const TCHAR* const GSubstrateContextSuffixes[Substrate::SCC_MAX] = { TEXT(""), TEXT("FullySimplified") };

// Largest number of arguments a Substrate BSDF takes.
static constexpr int32 GSubstrateMaxBSDFArguments = 32;

using FSubstrateArguments = TArray<FValueRef, TInlineAllocator<GSubstrateMaxBSDFArguments>>;

// Substrate state of a material translation, kept in the build user data from emission to the end of the analysis.
struct FSubstrateTranslation
{
	// The Substrate settings of the material and the operator tree of each compilation context, which the tree
	// simplification and the compilation output shared with the legacy translator work on.
	Substrate::FSubstrateTranslatorData TranslatorData;

	// The node each operator of the tree was registered from, by operator index. The same in every compilation context.
	TArray<MIR::FValue*> OperatorNodes;

	// Index of the custom output exporting each normal and tangent of the shared local bases to the pixel shader.
	TMap<const MIR::FValue*, int32> BasisVectorOutputs;

	// Set when the material is translated to preview one of its nodes: the output of the node previewed.
	TOptional<FExpressionInput> PreviewInput;

	// The front material EmitFrontMaterial emitted for the default compilation context.
	FValueRef FrontMaterial;

	// Whether every compilation context uses the tree of the default one. The root node of a material authored without
	// Substrate converts to a single BSDF, which the simplification leaves as it is.
	bool bSingleTree = false;
};

static FSubstrateTranslation& GetSubstrateTranslation(MIR::FUserData& BuildUserData)
{
	return BuildUserData.GetOrSetNew<FSubstrateTranslation>();
}

// The Substrate steps of the material translator, see ISubstrateTranslator.
class FEngineSubstrateTranslator final : public MaterialTranslation::ISubstrateTranslator
{
public:
	FEngineSubstrateTranslator()
	{
		MaterialTranslation::SetSubstrateTranslator(this);
	}

	virtual MIR::FType GetDataType() const override;
	virtual bool IsData(const MIR::FType& Type) const override;
	virtual MIR::FValueRef EmitDefaultSlab(MIR::FEmitter& Em) const override;
	virtual void Initialize(FMaterialEmitter& Em, const FMaterialModuleParams& Params) const override;
	virtual void GetFrontMaterialInputs(FMaterialEmitter& Em, TArray<const FExpressionInput*>& OutInputs) const override;
	virtual MIR::FValueRef EmitFrontMaterial(FMaterialEmitter& Em, MIR::FValueRef MaterialAttributes) const override;
	virtual MIR::FValueRef EmitPreviewColor(FMaterialEmitter& Em) const override;
	virtual void GenerateOutputAndDefines(MIR::FModule& Module, MIR::FUserData& BuildUserData, const FMaterialModuleParams& Params) const override;
	virtual void UpdateAnisotropy(MIR::FUserData& BuildUserData, bool bUsesAnisotropy) const override;
	virtual void SetShadingModelOverriddenToDefaultLit(FMaterialEmitter& Em) const override;
};

// Installed during Engine's static initialization, before any material translates.
static const FEngineSubstrateTranslator GEngineSubstrateTranslator;

MIR::FType FEngineSubstrateTranslator::GetDataType() const
{
	return MIR::FType::MakeUserType(&GSubstrateDataType);
}

bool FEngineSubstrateTranslator::IsData(const MIR::FType& Type) const
{
	return Type.AsUserType() == &GSubstrateDataType;
}

static Substrate::FSubstrateTranslatorData& GetSubstrateTranslatorData(MIR::FUserData& BuildUserData)
{
	return GetSubstrateTranslation(BuildUserData).TranslatorData;
}

void FEngineSubstrateTranslator::Initialize(FMaterialEmitter& Em, const FMaterialModuleParams& Params) const
{
	FSubstrateTranslation& Translation = GetSubstrateTranslation(Em.BuildUserData());

	// SUBSTRATE_TODO: forward the FSubstrateCompilationConfig of the compilation step to make the Substrate tab simplification preview work.
	Translation.TranslatorData.Initialize(Params.MaterialInterface, FMaterialModuleData::Get(Em.GetModule()).CompilationOutput, nullptr, &Em.GetModule(), Em.GetFrontend(), Em.GetQualityLevel());

	// A material getting its shading models from its expressions uses all the declared ones, unfiltered: the material
	// rebuilds its ShadingModels field from the shading models of its graphs.
	// SUBSTRATE_TODO It would be better to use FMaterialModuleData::ShadingModelsFromCompilation gathered from the graph using static evaluation/switches but it is evaluated later.
	const FMaterialShadingModelField ShadingModels = !Params.PreviewExpression && Params.bIsShadingModelFromMaterialExpression
		? Params.ShadingModels
		: Params.GetPlatformShadingModels();

	Translation.TranslatorData.InitializeMaterial(ShadingModels, Params.PreviewExpression, Params.bPreviewExpressionIsSubstrate, Params.PreviewOutputIndex);

	if (Params.PreviewExpression)
	{
		Translation.PreviewInput.Emplace();
		Translation.PreviewInput->Connect(Params.PreviewOutputIndex, Params.PreviewExpression);
	}
}

void FEngineSubstrateTranslator::SetShadingModelOverriddenToDefaultLit(FMaterialEmitter& Em) const
{
	GetSubstrateTranslatorData(Em.BuildUserData()).MaterialShadingModelOverridenToDefaultLit = true;
}

void FEngineSubstrateTranslator::UpdateAnisotropy(MIR::FUserData& BuildUserData, bool bUsesAnisotropy) const
{
	GetSubstrateTranslatorData(BuildUserData).EnableAnisotropy(bUsesAnisotropy);
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                Substrate externs                                                 */
/*------------------------------------------------------------------------------------------------------------------*/

// Expressions emit Substrate BSDFs and operators as nodes describing them: the tree they are part of is only known once
// the whole material is emitted. EmitFrontMaterial emits, for each position a node takes in the tree of each
// compilation context, its placed counterpart with the data of that position. Only the placed externs translate to HLSL.

static void ReportUnplacedSubstrateNode(MIR::FExternAnalysisContext& Context)
{
	Context.Error(TEXT("A Substrate material can only be connected to a Substrate operator or to the FrontMaterial pin of the material."));
}

static void PrintSubstrateSharedLocalBasisIndex(MIR::FExternPrinterHLSL& Printer, uint8 BasisIndex, uint8 Context)
{
	Printer << TEXT("SHAREDLOCALBASIS_INDEX_") << (uint32)BasisIndex << TEXT('_') << (uint32)Context;
}

static void PrintSubstrateSharedLocalBasesTypes(MIR::FExternPrinterHLSL& Printer, uint8 Context)
{
	Printer << TEXT("Parameters.SharedLocalBases") << GSubstrateContextSuffixes[Context] << TEXT(".Types");
}

static void PrintSubstrateTree(MIR::FExternPrinterHLSL& Printer, uint8 Context)
{
	Printer << TEXT("Parameters.SubstrateTree") << GSubstrateContextSuffixes[Context];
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
	void (*ReduceFeatures)(FMaterialEmitter& Em, TArrayView<FValueRef> Arguments, ESubstrateBsdfFeature Features) = nullptr;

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

// A Substrate BSDF placed in the tree of a compilation context: the call to the shader function making its
// FSubstrateData out of its arguments.
struct FSubstratePlacedBSDFExtern
{
	// HLSL of the call. $N stands for the argument at index N, $B for the index of the shared local basis of the BSDF,
	// $C for that of its clear coat, $T for the types of the shared local bases and $L for whether the BSDF is the
	// bottom layer.
	const TCHAR* Code = nullptr;

	uint8 Context = Substrate::SCC_Default;
	uint8 BasisIndex = 0;
	uint8 CoatBasisIndex = 0;
	bool bIsBottom = false;

	MIR::FExternInfo GetInfo() const
	{
		return
			{
				.Name = TEXTVIEW("SubstratePlacedBSDF"),
				.Type = MaterialTranslation::GetSubstrateTranslator().GetDataType(),
				.Flags = MIR::EExternFlags::NoDifferentials | MIR::EExternFlags::Pure,
			};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		for (const TCHAR* Char = Code; *Char; ++Char)
		{
			if (*Char != TEXT('$'))
			{
				Printer << *Char;
				continue;
			}

			++Char;
			switch (*Char)
			{
				case TEXT('B'):
					PrintSubstrateSharedLocalBasisIndex(Printer, BasisIndex, Context);
					break;
				case TEXT('C'):
					PrintSubstrateSharedLocalBasisIndex(Printer, CoatBasisIndex, Context);
					break;
				case TEXT('T'):
					PrintSubstrateSharedLocalBasesTypes(Printer, Context);
					break;
				case TEXT('L'):
					Printer << (bIsBottom ? TEXT("true") : TEXT("false"));
					break;
				default:
				{
					int32 ArgumentIndex = 0;
					for (; FChar::IsDigit(*Char); ++Char)
					{
						ArgumentIndex = ArgumentIndex * 10 + (*Char - TEXT('0'));
					}
					--Char;
					Printer << Printer.Arg(ArgumentIndex);
					break;
				}
			}
		}
	}

	void EmitDebugInfo(FString& Out) const
	{
		Out.Appendf(TEXT("Code=\"%s\", Context=%d"), Code, (int32)Context);
	}

	void CopyTo(FSubstratePlacedBSDFExtern& Other) const
	{
		Other.Code = Code;
		Other.Context = Context;
		Other.BasisIndex = BasisIndex;
		Other.CoatBasisIndex = CoatBasisIndex;
		Other.bIsBottom = bIsBottom;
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

	void EmitDebugInfo(FString& Out) const
	{
		Out.Appendf(TEXT("Operator=%s"), Substrate::GetSubstrateOperatorStr(OperatorType));
	}

	void CopyTo(FSubstrateOperatorExtern& Other) const
	{
		Other.ExpressionGuid = ExpressionGuid;
		Other.OperatorType = OperatorType;
		Other.SubUsage = SubUsage;
		Other.bRequestParameterBlending = bRequestParameterBlending;
	}
};

// A Substrate operator placed in the tree of a compilation context: the call to the shader function of the operator
// over the placed materials it combines, see ToHLSL for its arguments.
struct FSubstratePlacedOperatorExtern
{
	// One of SUBSTRATE_OPERATOR_x.
	uint8 OperatorType = SUBSTRATE_OPERATOR_WEIGHT;
	uint8 Context = Substrate::SCC_Default;

	// Whether the operator blends parameters, as it or an operator above it asked or the tree simplification decided.
	bool bParameterBlending = false;
	uint8 BasisIndex = 0;
	int32 OperatorIndex = INDEX_NONE;
	int32 MaxDistanceFromLeaves = 0;

	// Metallic correction without parameter blending only: the BSDF it forces the metallic of.
	int32 MetallicCorrectionBSDFIndex = INDEX_NONE;

	MIR::FExternInfo GetInfo() const
	{
		return
			{
				.Name = TEXTVIEW("SubstratePlacedOperator"),
				.Type = MaterialTranslation::GetSubstrateTranslator().GetDataType(),
				.Flags = MIR::EExternFlags::NoDifferentials,
			};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		if (!bParameterBlending)
		{
			PrintSubstrateTree(Printer, Context);
			if (OperatorType == SUBSTRATE_OPERATOR_METALLICCORRECTION)
			{
				// Not an operator of the Substrate tree: Metallic is applied to the found BSDF directly and A is returned for the tree nodes above it.
				Printer << TEXT(".SubstrateMetallicCorrection($0, $1, ") << MetallicCorrectionBSDFIndex << TEXT(')');
				return;
			}

			// Operators of the tree all take the materials and parameters, then the operator index and distance from leaves.
			switch (OperatorType)
			{
				case SUBSTRATE_OPERATOR_HORIZONTAL: Printer << TEXT(".SubstrateHorizontalMixing($0, $1, $2, "); break;
				case SUBSTRATE_OPERATOR_VERTICAL: Printer << TEXT(".SubstrateVerticalLayering($0, $1, "); break;
				case SUBSTRATE_OPERATOR_ADD: Printer << TEXT(".SubstrateAdd($0, $1, "); break;
				case SUBSTRATE_OPERATOR_WEIGHT: Printer << TEXT(".SubstrateWeight($0, $1, "); break;
				default: UE_MIR_UNREACHABLE();
			}
			Printer << OperatorIndex << TEXT(", ") << MaxDistanceFromLeaves << TEXT(')');
			return;
		}

		switch (OperatorType)
		{
			case SUBSTRATE_OPERATOR_HORIZONTAL:
				// Background, Foreground, Mix, NormalMix, BackgroundNoV, ForegroundNoV
				Printer << TEXT("SubstrateHorizontalMixingParameterBlending($0, $1, $2, $3, ");
				PrintSubstrateSharedLocalBasisIndex(Printer, BasisIndex, Context);
				Printer << TEXT(", ");
				PrintSubstrateSharedLocalBasesTypes(Printer, Context);
				Printer << TEXT(", $4, $5)");
				break;
			case SUBSTRATE_OPERATOR_VERTICAL:
				// Top, Base, TopNoV, BaseNoV
				Printer << TEXT("SubstrateVerticalLayeringParameterBlending($0, $1, ");
				PrintSubstrateSharedLocalBasisIndex(Printer, BasisIndex, Context);
				Printer << TEXT(", $2, $3)");
				break;
			case SUBSTRATE_OPERATOR_ADD:
				// A, B, NormalMix, ANoV, BNoV
				Printer << TEXT("SubstrateAddParameterBlending($0, $1, $2, ");
				PrintSubstrateSharedLocalBasisIndex(Printer, BasisIndex, Context);
				Printer << TEXT(", $3, $4)");
				break;
			case SUBSTRATE_OPERATOR_SELECT:
				// A, B, SelectValue
				Printer << TEXT("SubstrateSelectParameterBlending($0, $1, $2, ");
				PrintSubstrateSharedLocalBasisIndex(Printer, BasisIndex, Context);
				Printer << TEXT(", ");
				PrintSubstrateSharedLocalBasesTypes(Printer, Context);
				Printer << TEXT(')');
				break;
			case SUBSTRATE_OPERATOR_WEIGHT:
				// A, Weight
				Printer << TEXT("SubstrateWeightParameterBlending($0, $1)");
				break;
			case SUBSTRATE_OPERATOR_METALLICCORRECTION:
				// A, Metallic
				Printer << TEXT("SubstrateMetallicCorrectionParameterBlending($0, $1)");
				break;
			default:
				UE_MIR_UNREACHABLE();
		}
	}

	void EmitDebugInfo(FString& Out) const
	{
		Out.Appendf(TEXT("Operator=%s, Context=%d, ParameterBlending=%d"), Substrate::GetSubstrateOperatorStr(OperatorType), (int32)Context, bParameterBlending ? 1 : 0);
	}

	void CopyTo(FSubstratePlacedOperatorExtern& Other) const
	{
		Other.OperatorType = OperatorType;
		Other.Context = Context;
		Other.bParameterBlending = bParameterBlending;
		Other.BasisIndex = BasisIndex;
		Other.OperatorIndex = OperatorIndex;
		Other.MaxDistanceFromLeaves = MaxDistanceFromLeaves;
		Other.MetallicCorrectionBSDFIndex = MetallicCorrectionBSDFIndex;
	}
};

// Makes the BSDF it takes a closure of the Substrate tree. The BSDF is either a BSDF node or the result of the operators
// blending the parameters of a sub tree into one.
struct FSubstratePromoteExtern
{
	int32 OperatorIndex;
	int32 BSDFIndex;
	int32 LayerDepth;
	uint8 Context;
	bool bIsBottom;

	MIR::FExternInfo GetInfo() const
	{
		return
			{
				.Name = TEXTVIEW("SubstratePromote"),
				.Type = MaterialTranslation::GetSubstrateTranslator().GetDataType(),
				.Flags = MIR::EExternFlags::NoDifferentials,
			};
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		PrintSubstrateTree(Printer, Context);
		Printer << TEXT(".PromoteParameterBlendedBSDFToOperator($0, ") << OperatorIndex << TEXT(", ") << BSDFIndex << TEXT(", ") << LayerDepth << TEXT(", ") << (bIsBottom ? 1 : 0) << TEXT(')');
	}

	void CopyTo(FSubstratePromoteExtern& Other) const
	{
		Other.OperatorIndex = OperatorIndex;
		Other.BSDFIndex = BSDFIndex;
		Other.LayerDepth = LayerDepth;
		Other.Context = Context;
		Other.bIsBottom = bIsBottom;
	}
};

MIR::FValueRef FEngineSubstrateTranslator::EmitDefaultSlab(MIR::FEmitter& Em) const
{
	return Em.Extern<FSubstrateDefaultSlabExtern>({});
}

template <typename TExtern, int32... Indices>
static FValueRef EmitSubstrateBSDFUnpacked(FMaterialEmitter& Em, const TExtern& BSDF, TConstArrayView<FValueRef> Arguments, TIntegerSequence<int32, Indices...>)
{
	return Em.Extern<TExtern>(BSDF, Arguments[Indices]...);
}

template <typename TExtern, int32... Counts>
static FValueRef EmitSubstrateBSDFDispatch(FMaterialEmitter& Em, const TExtern& BSDF, TConstArrayView<FValueRef> Arguments, TIntegerSequence<int32, Counts...>)
{
	FValueRef Result;
	((Arguments.Num() == Counts ? (void)(Result = EmitSubstrateBSDFUnpacked(Em, BSDF, Arguments, TMakeIntegerSequence<int32, Counts>())) : (void)0), ...);
	return Result;
}

// Emits a BSDF node (FSubstrateBSDFExtern) or a placed BSDF (FSubstratePlacedBSDFExtern) from an argument list. MIR
// externs take their arguments as a parameter pack, while the BSDFs take any number of them and placing one replaces
// some of them, so this unpacks the list for the count it has.
template <typename TExtern>
static FValueRef EmitSubstrateBSDF(FMaterialEmitter& Em, const TExtern& BSDF, TConstArrayView<FValueRef> Arguments)
{
	check(Arguments.Num() <= GSubstrateMaxBSDFArguments);
	return EmitSubstrateBSDFDispatch(Em, BSDF, Arguments, TMakeIntegerSequence<int32, GSubstrateMaxBSDFArguments + 1>());
}

// Returns a BSDF node of the given type calling Code (see FSubstratePlacedBSDFExtern::Code), emitted by the expression being built.
static FSubstrateBSDFExtern MakeSubstrateBSDF(const FMaterialEmitter& Em, uint8 BSDFType, const TCHAR* Code)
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

// Normals and tangents are stored in the shared local bases normalized and in world space, so that nothing has to
// normalize them later.
static FValueRef TransformNormalFromRequestedBasisToWorld(FMaterialEmitter& Em, FValueRef NormalArg)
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

static FValueRef SelectRootPinMaterialAttribute(FMaterialEmitter& Em, FValueRef Value, const FExpressionInput& Input)
{
	if (!Em.IsCompatibilityMode() || !Value.IsValid() || !Em.IsMaterialAttributes(Value->Type))
	{
		return Value;
	}

	const EMaterialProperty Property = FindRootPinProperty(Em, Input);
	return Property != MP_MAX ? Value.To(Em.Subscript(Value, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property))) : Value;
}

// Reads a root node pin as an attribute pin in compatibility mode, see FMaterialEmitter::TryAttributePinInput.
static FValueRef TryRootPinInput(FMaterialEmitter& Em, const FExpressionInput& Input)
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

// The RootNodeInput overloads take their default from the constant of a root node pin when it has one.
static FValueRef CompileWithDefaultFloat1(FMaterialEmitter& Em, FExpressionInput& Input, float X, const FScalarMaterialInput* RootNodeInput = nullptr)
{
	return CompileWithDefault(Em, Input, 1, Em.ConstantFloat(RootNodeInput && RootNodeInput->UseConstant ? RootNodeInput->Constant : X));
}

static FValueRef CompileWithDefaultFloat2(FMaterialEmitter& Em, FExpressionInput& Input, float X, float Y)
{
	return CompileWithDefault(Em, Input, 2, Em.ConstantFloat2(FVector2f(X, Y)));
}

static FValueRef CompileWithDefaultFloat3(FMaterialEmitter& Em, FExpressionInput& Input, FValueRef Default, const FColorMaterialInput* RootNodeInput = nullptr)
{
	if (RootNodeInput && RootNodeInput->UseConstant)
	{
		Default = Em.ConstantFloat3(FVector3f(RootNodeInput->Constant.R, RootNodeInput->Constant.G, RootNodeInput->Constant.B));
	}
	return CompileWithDefault(Em, Input, 3, Default);
}

static FValueRef CompileWithDefaultFloat3(FMaterialEmitter& Em, FExpressionInput& Input, float X, float Y, float Z, const FColorMaterialInput* RootNodeInput = nullptr)
{
	return CompileWithDefaultFloat3(Em, Input, Em.ConstantFloat3(FVector3f(X, Y, Z)), RootNodeInput);
}

enum class ESubstrateDefaultDirection
{
	Normal,
	Tangent,
};

// Reads DirectionInput as a world space direction, the vertex normal or tangent when it is unconnected or has no valid
// value. Substrate needs a valid normal and tangent on every BSDF to deduplicate their shared local bases.
static FValueRef CompileWithDefaultDirectionWS(FMaterialEmitter& Em, FExpressionInput& DirectionInput, ESubstrateDefaultDirection DefaultDirection, bool bConvertToRequestedSpace = true)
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

static FValueRef CompileWithDefaultNormalWS(FMaterialEmitter& Em, FExpressionInput& NormalInput, bool bConvertToRequestedSpace = true)
{
	return CompileWithDefaultDirectionWS(Em, NormalInput, ESubstrateDefaultDirection::Normal, bConvertToRequestedSpace);
}

static FValueRef CompileWithDefaultTangentWS(FMaterialEmitter& Em, FExpressionInput& TangentInput)
{
	return CompileWithDefaultDirectionWS(Em, TangentInput, ESubstrateDefaultDirection::Tangent);
}

// Emits the id of a subsurface or specular profile: a parameter the material sets to the id of its profile when
// rendering. Like legacy, it defaults to 1, a profile not in use.
static FValueRef EmitProfileIdParameter(FMaterialEmitter& Em, FName ParameterName)
{
	return Em.CastToFloat(Em.NamedPrimitiveUniform(ParameterName, Em.ConstantFloat(1.0f)), 1);
}

static FValueRef EmitSubsurfaceProfileParameter(FMaterialEmitter& Em, const USubsurfaceProfile* Profile)
{
	return EmitProfileIdParameter(Em, Profile ? SubsurfaceProfile::CreateSubsurfaceProfileParameterName(Profile) : UE::Materials::GetSubsurfaceProfileParameterName());
}

// Shading models of a material instance overriding the single shading model of its base material, unset otherwise. From
// the UI only a single shading model is selectable on an instance, which then applies whatever the graph selects.
static TOptional<EMaterialShadingModel> GetInstanceShadingModelOverride(const FMaterialEmitter& Em)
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

static const TCHAR* const GSubstrateSlabCode = TEXT(
	"GetSubstrateSlabBSDF(Parameters.SubstratePixelFootprint, /*Normal*/ $0, /*DiffuseAlbedo*/ $1, /*F0*/ $2, /*F90*/ $3, /*Roughness*/ $4, /*Anisotropy*/ $5, "
	"/*SSSProfileId*/ ExtractSubsurfaceProfileInt($6), /*bSupportDefaultSSSProfile*/ false, /*SSSMFP*/ $7, /*SSSMFPScale*/ $8, /*SSSPhaseAniso*/ $9, /*SSSType*/ $10, "
	"/*EmissiveColor*/ $11, /*SecondRoughness*/ $12, /*SecondRoughnessWeight*/ $13, /*SecondRoughnessAsSimpleClearCoat*/ $14, /*ClearCoatUseSecondNormal*/ $15, "
	"/*ClearCoatBottomNormal*/ $16, /*FuzzAmount*/ $17, /*FuzzColor*/ $18, /*FuzzRoughness*/ $19, /*GlintValue*/ $20, /*GlintUV*/ $21, /*SpecularProfileId*/ $22, "
	"/*Thickness*/ $23, /*IsThin*/ $24, /*IsAtBottom*/ $L, /*LocalBasisIndex*/ $B, $T)");

// Returns the arguments of a slab left at the values GetSubstrateSlabBSDF ignores, for the caller to fill what it has.
static FSubstrateArguments MakeSubstrateSlabArguments(FMaterialEmitter& Em, const UMaterial* Material)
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

// Describes the BSDF a material authored without Substrate converts to, from the shading models of the material.
// bFromAttributes selects the conversion of a MaterialAttributes value (the ConvertMaterialAttributes node), which
// differs a little from that of the root node pins (the ShadingModels node).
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
		BSDF.Features = Anisotropy;
		if (ShadingModels.HasShadingModel(MSM_Eye))			{ BSDF.Features |= ESubstrateBsdfFeature::Eye; }
		if (ShadingModels.HasShadingModel(MSM_Hair))		{ BSDF.Features |= ESubstrateBsdfFeature::Hair; }
		if (ShadingModels.HasShadingModel(MSM_Cloth))		{ BSDF.Features |= ESubstrateBsdfFeature::Fuzz; }
		if (ShadingModels.HasShadingModel(MSM_ClearCoat))	{ BSDF.Features |= ESubstrateBsdfFeature::SecondRoughnessOrSimpleClearCoat; }
		if (ShadingModels.HasAnyShadingModel({ MSM_Subsurface, MSM_SubsurfaceProfile, MSM_TwoSidedFoliage, MSM_Eye, MSM_PreintegratedSkin }))
		{
			BSDF.Features |= ESubstrateBsdfFeature::SSS;
		}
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

// Call converting the properties of a material authored without Substrate. The arguments are, in order: BaseColor,
// Specular, Metallic, Roughness, Anisotropy, SubSurfaceColor, SubSurfaceProfileId, ClearCoat, ClearCoatRoughness,
// EmissiveColor, Opacity, ThinTranslucentTransmittanceColor, ThinTranslucentSurfaceCoverage, WaterScatteringCoefficients,
// WaterAbsorptionCoefficients, WaterPhaseG, ColorScaleBehindWater, ShadingModel, Normal, Tangent, ClearCoatNormal, CustomTangent.
#define UE_SUBSTRATE_LEGACY_CONVERSION_CODE(Function) TEXT(Function \
	"(Parameters.SubstratePixelFootprint, $0, $1, $2, $3, $4, $5, ExtractSubsurfaceProfileInt($6), $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21, $B, $C, $T)")

static const TCHAR* const GSubstrateLegacyConversionStaticCode = UE_SUBSTRATE_LEGACY_CONVERSION_CODE("SubstrateConvertLegacyMaterialStatic");
static const TCHAR* const GSubstrateLegacyConversionDynamicCode = UE_SUBSTRATE_LEGACY_CONVERSION_CODE("SubstrateConvertLegacyMaterialDynamic");

#undef UE_SUBSTRATE_LEGACY_CONVERSION_CODE

static constexpr int8 GSubstrateLegacyConversionNormalArgument = 18;
static constexpr int8 GSubstrateLegacyConversionTangentArgument = 19;
static constexpr int8 GSubstrateLegacyConversionCoatNormalArgument = 20;

// Returns the BSDF converting a material authored without Substrate, and the shading model it converts when the shading
// model is not selected per pixel.
static FSubstrateBSDFExtern MakeSubstrateLegacyConversionBSDF(FMaterialEmitter& Em, bool bShadingModelFromExpression, bool bHasAnisotropy, bool bFromAttributes, TOptional<EMaterialShadingModel>& OutShadingModel)
{
	const UMaterialInterface* MaterialInterface = Em.GetMaterialInterface();
	const FMaterialShadingModelField MaterialShadingModels = MaterialInterface ? MaterialInterface->GetShadingModels() : FMaterialShadingModelField(MSM_DefaultLit);

	// A material instance overriding the shading model converts that single one.
	OutShadingModel = GetInstanceShadingModelOverride(Em);
	const bool bHasDynamicShadingModels = MaterialShadingModels.CountShadingModels() > 1 && !OutShadingModel.IsSet();

	FSubstrateBSDFExtern BSDF = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_SLAB, bHasDynamicShadingModels ? GSubstrateLegacyConversionDynamicCode : GSubstrateLegacyConversionStaticCode);
	SetSubstrateLegacyConversionBSDF(BSDF, GetSubstrateTranslatorData(Em.BuildUserData()).GetMaterialShadingModels(), bShadingModelFromExpression, bHasAnisotropy, bFromAttributes);
	BSDF.NormalArgument = GSubstrateLegacyConversionNormalArgument;
	BSDF.TangentArgument = GSubstrateLegacyConversionTangentArgument;
	return BSDF;
}

// Whether the conversion of a material authored without Substrate reads an opacity of 1 instead of its opacity input, like
// the legacy translator (FHLSLMaterialTranslator::SubstrateSkipsOpacityEvaluation). For instance, a material instance
// forcing an opaque blend mode does not pay for the opacity its translucent parent computes.
static bool SubstrateSkipsOpacityEvaluation(FMaterialEmitter& Em)
{
	const UMaterialInterface* MaterialInterface = Em.GetMaterialInterface();
	if (!MaterialInterface || IsTranslucentBlendMode(*MaterialInterface))
	{
		return false;
	}

	// Exports and node previews always read the opacity.
	if (Em.IsMaterialExport() || Em.IsLightmassExport() || GetSubstrateTranslation(Em.BuildUserData()).PreviewInput.IsSet())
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
	const FMaterialShadingModelField ShadingModels = GetSubstrateTranslatorData(Em.BuildUserData()).GetMaterialShadingModels();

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

	const uint64 ConnectedAttributes = Material ? FMaterialAttributeDefinitionMap::GetConnectedMaterialAttributesBitmask(Material->GetPartial<FMaterialBuildData>().GetExpressions()) : 0;
	const bool bHasAnisotropy = FMaterialAttributeDefinitionMap::IsAttributeInBitmask(ConnectedAttributes, MP_Anisotropy);
	const bool bHasShadingModelFromExpression = bShadingModelFromExpression || FMaterialAttributeDefinitionMap::IsAttributeInBitmask(ConnectedAttributes, MP_ShadingModel);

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

// Whether the operator combines a single Substrate material, its first argument, instead of two.
static bool IsSingleInputSubstrateOperator(uint8 OperatorType)
{
	return OperatorType == SUBSTRATE_OPERATOR_WEIGHT || OperatorType == SUBSTRATE_OPERATOR_METALLICCORRECTION;
}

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

/*------------------------------------------------------------------------------------------------------------------*/
/*                                                  Substrate tree                                                  */
/*------------------------------------------------------------------------------------------------------------------*/

// Registers the Substrate node Node, and the nodes it combines, as operators of the tree of the default compilation
// context. This is the only walk over the Substrate nodes: everything else works on the registered operators.
// Returns the operator of Node, null when it has no value. Sets OutError to the first error found.
static FSubstrateOperator* RegisterSubstrateNode(FMaterialEmitter& Em, FSubstrateTranslation& Translation, FValueRef Node, int32 ParentIndex, FValueRef& OutError)
{
	if (!Node || OutError)
	{
		return nullptr;
	}
	if (Node.IsPoison())
	{
		OutError = Node;
		return nullptr;
	}

	// An unconnected input is a default slab lit by the vertex normal.
	if (Node->AsExternDefinition<FSubstrateDefaultSlabExtern>())
	{
		FSubstrateBSDFExtern DefaultSlab = MakeSubstrateBSDF(Em, SUBSTRATE_BSDF_TYPE_SLAB, TEXT("GetInitialisedSubstrateData()"));
		DefaultSlab.NormalArgument = 0;
		Node = Em.Extern<FSubstrateBSDFExtern>(DefaultSlab, Em.Builtin(MaterialBuiltins::VertexNormal));
	}

	const FSubstrateBSDFExtern* BSDF = Node->AsExternDefinition<FSubstrateBSDFExtern>();
	const FSubstrateOperatorExtern* OperatorNode = Node->AsExternDefinition<FSubstrateOperatorExtern>();
	if (!BSDF && !OperatorNode)
	{
		OutError = Em.ErrorAt(Node, TEXTVIEW("A Substrate tree can only be made of Substrate BSDFs and operators. Switches between Substrate materials must be static."));
		return nullptr;
	}

	// The operators are never reallocated, see FSubstrateCompilationContext.
	TArray<FSubstrateOperator>& Operators = Translation.TranslatorData.SubstrateCompilationContext[Substrate::SCC_Default].SubstrateMaterialExpressionRegisteredOperators;
	if (Operators.Num() >= SUBSTRATE_MAX_COMPILER_REGISTERED_OPERATOR_COUNT)
	{
		OutError = Em.ErrorAt(Node, TEXTVIEW("The material has too many Substrate operators."));
		return nullptr;
	}

	FSubstrateOperator& Operator = Operators.AddDefaulted_GetRef();
	Operator.Index = Operators.Num() - 1;
	Operator.ParentIndex = ParentIndex;
	Translation.OperatorNodes.Add(Node);

	if (BSDF)
	{
		Operator.OperatorType = SUBSTRATE_OPERATOR_BSDF;
		Operator.MaterialExpressionGuid = BSDF->ExpressionGuid;
		Operator.BSDFType = BSDF->BSDFType;
		Operator.BSDFFeatures = BSDF->Features;
		Operator.SubUsage = BSDF->SubUsage;
		Operator.SubSurfaceType = BSDF->SubSurfaceType;
		Operator.bBSDFWritesEmissive = BSDF->bWritesEmissive;
		Operator.bBSDFWritesAmbientOcclusion = BSDF->bWritesAmbientOcclusion;
		Translation.TranslatorData.bSubstrateUsesConversionFromLegacy |= BSDF->bLegacyConversion;
		return &Operator;
	}

	Operator.OperatorType = OperatorNode->OperatorType;
	Operator.MaterialExpressionGuid = OperatorNode->ExpressionGuid;
	Operator.SubUsage = OperatorNode->SubUsage;
	Operator.bNodeRequestParameterBlending = OperatorNode->bRequestParameterBlending;

	const TConstArrayView<MIR::FValue*> Arguments = Node->As<MIR::FExtern>()->GetArguments();
	FSubstrateOperator* Left = RegisterSubstrateNode(Em, Translation, Arguments[0], Operator.Index, OutError);
	FSubstrateOperator* Right = !IsSingleInputSubstrateOperator(OperatorNode->OperatorType) ? RegisterSubstrateNode(Em, Translation, Arguments[1], Operator.Index, OutError) : nullptr;
	Operator.LeftIndex = Left ? Left->Index : INDEX_NONE;
	Operator.RightIndex = Right ? Right->Index : INDEX_NONE;

	// An operator blending parameters makes a BSDF with the features of all the materials it combines.
	if (Left && Right)
	{
		Operator.CombineFlagsForParameterBlending(*Left, *Right);
	}
	else if (FSubstrateOperator* Child = Left ? Left : Right)
	{
		Operator.CopyFlagsForParameterBlending(*Child);
	}
	return &Operator;
}

// What placing the tree of a compilation context works with.
struct FSubstratePlacer
{
	FMaterialEmitter& Em;
	FSubstrateTranslation& Translation;
	Substrate::FSubstrateCompilationContext& Context;
};

// A placed node. Operators blending parameters blend the normals and tangents of the materials they combine into the
// shared local basis of the BSDF they make, so those flow up with the placed value.
struct FSubstratePlacedNode
{
	FValueRef Value;
	FValueRef Normal;
	FValueRef Tangent;
};

// Returns the index of the custom output exporting Vector, a normal or tangent of a shared local basis, to the pixel
// shader. The same vector is exported once whatever the bases and compilation contexts using it.
static int32 ExportSubstrateBasisVector(const FSubstratePlacer& Placer, FValueRef Vector)
{
	int32& Index = Placer.Translation.BasisVectorOutputs.FindOrAdd(Vector, INDEX_NONE);
	if (Index == INDEX_NONE)
	{
		// Indices start at one: they are also the hashes the shared local bases are matched by, and zero is the hash of no tangent.
		Index = Placer.Translation.BasisVectorOutputs.Num();
		Placer.Em.SetCustomOutputs(FString::Printf(TEXT("SubstrateBasisVector%d"), Index), { &Vector, 1 }, EMaterialOutputFrequency::PerPixel);
	}
	return Index;
}

// Registers the shared local basis of the given normal and optional tangent in the tree being placed. Bases of the same
// normal and tangent are one.
static FSubstrateRegisteredSharedLocalBasis RegisterSubstrateSharedLocalBasis(const FSubstratePlacer& Placer, FValueRef Normal, FValueRef Tangent)
{
	FSubstrateRegisteredSharedLocalBasis Basis;
	Basis.NormalCodeChunk = ExportSubstrateBasisVector(Placer, Normal);
	Basis.NormalCodeChunkHash = Basis.NormalCodeChunk;
	if (Tangent.IsValid())
	{
		Basis.TangentCodeChunk = ExportSubstrateBasisVector(Placer, Tangent);
		Basis.TangentCodeChunkHash = Basis.TangentCodeChunk;
	}

	TArray<Substrate::FSubstrateSharedLocalBasesInfo*> Infos;
	Placer.Context.CodeChunkToSubstrateSharedLocalBasis.MultiFindPointer(Basis.NormalCodeChunkHash, Infos);
	for (const Substrate::FSubstrateSharedLocalBasesInfo* Info : Infos)
	{
		if (Info->SharedData.TangentCodeChunk == Basis.TangentCodeChunk)
		{
			return Info->SharedData;
		}
	}

	auto GetVectorCode = [](int32 OutputIndex)
	{
		return OutputIndex != INDEX_NONE ? FString::Printf(TEXT("Parameters.SubstrateBasisVector%d0"), OutputIndex) : FString();
	};

	checkf(Placer.Context.NextFreeSubstrateShaderNormalIndex < 255, TEXT("Out of Substrate shared local basis slots."));
	Basis.GraphSharedLocalBasisIndex = Placer.Context.NextFreeSubstrateShaderNormalIndex++;
	Placer.Context.CodeChunkToSubstrateSharedLocalBasis.Add(Basis.NormalCodeChunkHash, { Basis, GetVectorCode(Basis.NormalCodeChunk), GetVectorCode(Basis.TangentCodeChunk) });
	return Basis;
}

static FSubstratePlacedNode PlaceSubstrateNode(const FSubstratePlacer& Placer, int32 OperatorIndex, FValueRef Thickness);

// Emits the BSDF of Operator placed: with the thickness it inherits, the features the tree simplification left it and its shared local basis.
static FSubstratePlacedNode PlaceSubstrateBSDF(const FSubstratePlacer& Placer, FSubstrateOperator& Operator, FValueRef Node, FValueRef Thickness)
{
	FMaterialEmitter& Em = Placer.Em;
	const FSubstrateBSDFExtern& BSDF = *Node->AsExternDefinition<FSubstrateBSDFExtern>();
	if (!BSDF.bSupportsParameterBlending && Operator.bUseParameterBlending)
	{
		return { Em.ErrorAt(Node, FString::Printf(TEXT("Substrate %s BSDF node cannot be used with parameter blending."), *GetSubstrateBSDFName(BSDF.BSDFType))) };
	}

	FSubstrateArguments Arguments;
	for (MIR::FValue* Argument : Node->As<MIR::FExtern>()->GetArguments())
	{
		Arguments.Add(Argument);
	}

	if (BSDF.ThicknessArgument != INDEX_NONE)
	{
		Arguments[BSDF.ThicknessArgument] = Thickness;
	}
	if (BSDF.ReduceFeatures && Operator.BSDFFeatures != BSDF.Features)
	{
		BSDF.ReduceFeatures(Em, Arguments, Operator.BSDFFeatures);
	}

	FSubstratePlacedNode Placed;
	FSubstratePlacedBSDFExtern PlacedBSDF;
	PlacedBSDF.Code = BSDF.Code;
	PlacedBSDF.Context = Placer.Context.CompilationContextIndex;
	PlacedBSDF.bIsBottom = Operator.bIsBottom > 0;
	if (BSDF.NormalArgument != INDEX_NONE)
	{
		Placed.Normal = Arguments[BSDF.NormalArgument];
		if (BSDF.TangentArgument != INDEX_NONE && Operator.Has(ESubstrateBsdfFeature::Anisotropy))
		{
			Placed.Tangent = Arguments[BSDF.TangentArgument];
		}

		Operator.BSDFRegisteredSharedLocalBasis = RegisterSubstrateSharedLocalBasis(Placer, Placed.Normal, Placed.Tangent);
		PlacedBSDF.BasisIndex = Operator.BSDFRegisteredSharedLocalBasis.GraphSharedLocalBasisIndex;
		PlacedBSDF.CoatBasisIndex = BSDF.CoatNormalArgument != INDEX_NONE
			? RegisterSubstrateSharedLocalBasis(Placer, Arguments[BSDF.CoatNormalArgument], Placed.Tangent).GraphSharedLocalBasisIndex
			: PlacedBSDF.BasisIndex;
	}

	Placed.Value = EmitSubstrateBSDF(Em, PlacedBSDF, Arguments);
	return Placed;
}

static FValueRef BlendSubstrateBasisVector(FMaterialEmitter& Em, FValueRef A, FValueRef B, FValueRef Mix)
{
	const FValueRef Blended = Em.Lerp(A, B, Em.Saturate(Mix));
	return Em.Divide(Blended, Em.Sqrt(Em.Dot(Blended, Blended)));
}

// Emits the operator of Operator placed, over the placed materials it combines.
static FSubstratePlacedNode PlaceSubstrateOperator(const FSubstratePlacer& Placer, FSubstrateOperator& Operator, FValueRef Node, FValueRef Thickness)
{
	FMaterialEmitter& Em = Placer.Em;
	const TConstArrayView<MIR::FValue*> Arguments = Node->As<MIR::FExtern>()->GetArguments();

	// The tree simplification turns the operators it blends into one BSDF into BSDF operators, so the node tells the operator type.
	const FSubstrateOperatorExtern& OperatorNode = *Node->AsExternDefinition<FSubstrateOperatorExtern>();
	const uint8 OperatorType = OperatorNode.OperatorType;

	FSubstratePlacedOperatorExtern Placement;
	Placement.OperatorType = OperatorType;
	Placement.Context = Placer.Context.CompilationContextIndex;
	Placement.bParameterBlending = Operator.bUseParameterBlending > 0;
	Placement.OperatorIndex = Operator.Index;
	Placement.MaxDistanceFromLeaves = Operator.MaxDistanceFromLeaves;

	// The top layer of a vertical layering has the thickness of the operator, every other material that of its parent.
	const FSubstratePlacedNode A = PlaceSubstrateNode(Placer, Operator.LeftIndex, OperatorType == SUBSTRATE_OPERATOR_VERTICAL ? FValueRef(Arguments[2]) : Thickness);
	const FSubstratePlacedNode B = !IsSingleInputSubstrateOperator(OperatorType) ? PlaceSubstrateNode(Placer, Operator.RightIndex, Thickness) : FSubstratePlacedNode();

	if (OperatorNode.SubUsage == SUBSTRATE_OPERATOR_SUBUSAGE_DECAL && !Operator.bRootOfParameterBlendingSubTree)
	{
		return { Em.ErrorAt(Node, TEXTVIEW("Substrate Convert To Decal node must be the root of a parameter blending sub tree: no more Substrate operations can be applied a over its output.")) };
	}

	if (!Placement.bParameterBlending)
	{
		switch (OperatorType)
		{
			case SUBSTRATE_OPERATOR_HORIZONTAL:
				return { Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, B.Value, FValueRef(Arguments[2])) };
			case SUBSTRATE_OPERATOR_VERTICAL:
			case SUBSTRATE_OPERATOR_ADD:
				return { Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, B.Value) };
			case SUBSTRATE_OPERATOR_WEIGHT:
				return { Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, FValueRef(Arguments[1])) };
			case SUBSTRATE_OPERATOR_METALLICCORRECTION:
			{
				const TArray<FSubstrateOperator>& Operators = Placer.Context.SubstrateMaterialExpressionRegisteredOperators;
				Placement.MetallicCorrectionBSDFIndex = Substrate::GetMetallicCorrectionBSDFIndex([&Operators](int32 Index) -> const FSubstrateOperator* { return Operators.IsValidIndex(Index) ? &Operators[Index] : nullptr; }, Operator);
				if (Placement.MetallicCorrectionBSDFIndex == INDEX_NONE)
				{
					return { Em.ErrorAt(Node, TEXTVIEW("Substrate Metallic Correction could not find the single BSDF it applies to.")) };
				}
				return { Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, FValueRef(Arguments[1])) };
			}
			default:
				return { Em.ErrorAt(Node, TEXTVIEW("The Select node can only use parameter blending to only select between one of two BSDF.")) };
		}
	}

	// From here on the operator blends the parameters of its materials into one BSDF, which has one shared local basis.
	// A weight or a metallic correction keeps the basis of its material.
	if (IsSingleInputSubstrateOperator(OperatorType))
	{
		Operator.BSDFRegisteredSharedLocalBasis = Placer.Context.SubstrateMaterialExpressionRegisteredOperators[Operator.LeftIndex].BSDFRegisteredSharedLocalBasis;
		return { Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, FValueRef(Arguments[1])), A.Normal, A.Tangent };
	}

	if (!A.Normal || !B.Normal)
	{
		return { Em.ErrorAt(Node, TEXTVIEW("The materials a Substrate operator blends the parameters of must all have a normal.")) };
	}

	// When blending parameters, the other operators make a new basis out of those of their materials: Select takes the
	// basis of the material it selects, the others mix them by how much each material covers the other.
	const FValueRef SelectsA = OperatorType == SUBSTRATE_OPERATOR_SELECT ? FValueRef(Arguments[2]) : FValueRef();
	FValueRef NormalMix;
	switch (OperatorType)
	{
		case SUBSTRATE_OPERATOR_HORIZONTAL:
			NormalMix = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("HorizontalMixingParameterBlendingBSDFCoverageToNormalMix($0, $1, $2)") }, A.Value, B.Value, FValueRef(Arguments[2]));
			break;
		case SUBSTRATE_OPERATOR_VERTICAL:
			NormalMix = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("VerticalLayeringParameterBlendingBSDFCoverageToNormalMix($0)") }, A.Value);
			break;
		case SUBSTRATE_OPERATOR_ADD:
			NormalMix = Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float1, TEXT("AddParameterBlendingBSDFCoverageToNormalMix($0, $1)") }, A.Value, B.Value);
			break;
		default:
			break;
	}

	auto Blend = [&Em, OperatorType, SelectsA, NormalMix](FValueRef VectorA, FValueRef VectorB) -> FValueRef
	{
		switch (OperatorType)
		{
			case SUBSTRATE_OPERATOR_SELECT: return Em.Select(SelectsA, VectorA, VectorB);
			case SUBSTRATE_OPERATOR_HORIZONTAL: return BlendSubstrateBasisVector(Em, VectorA, VectorB, NormalMix);
			default: return BlendSubstrateBasisVector(Em, VectorB, VectorA, NormalMix);
		}
	};

	// The tangent is optional: the basis takes the one of the only material having it.
	FSubstratePlacedNode Placed;
	Placed.Normal = Blend(A.Normal, B.Normal);
	Placed.Tangent = A.Tangent && B.Tangent ? Blend(A.Tangent, B.Tangent) : (A.Tangent ? A.Tangent : B.Tangent);

	Operator.BSDFRegisteredSharedLocalBasis = RegisterSubstrateSharedLocalBasis(Placer, Placed.Normal, Placed.Tangent);
	Placement.BasisIndex = Operator.BSDFRegisteredSharedLocalBasis.GraphSharedLocalBasisIndex;

	auto NoV = [&Em](FValueRef Normal) -> FValueRef
	{
		return Em.Saturate(Em.Dot(Normal, Em.Builtin(MaterialBuiltins::CameraVector)));
	};

	switch (OperatorType)
	{
		case SUBSTRATE_OPERATOR_HORIZONTAL:
			Placed.Value = Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, B.Value, FValueRef(Arguments[2]), NormalMix, NoV(A.Normal), NoV(B.Normal));
			break;
		case SUBSTRATE_OPERATOR_VERTICAL:
			Placed.Value = Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, B.Value, NoV(A.Normal), NoV(B.Normal));
			break;
		case SUBSTRATE_OPERATOR_ADD:
			Placed.Value = Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, B.Value, NormalMix, NoV(A.Normal), NoV(B.Normal));
			break;
		default:
			Placed.Value = Em.Extern<FSubstratePlacedOperatorExtern>(Placement, A.Value, B.Value, FValueRef(Em.Select(SelectsA, Em.ConstantFloat(0.0f), Em.ConstantFloat(1.0f))));
			break;
	}
	return Placed;
}

// Emits the node of the operator at OperatorIndex, and the nodes it combines, with what the tree of the compilation
// context being placed gives them: Thickness, the thickness of the layer they are part of, and the data of their operator.
static FSubstratePlacedNode PlaceSubstrateNode(const FSubstratePlacer& Placer, int32 OperatorIndex, FValueRef Thickness)
{
	FSubstrateOperator& Operator = Placer.Context.SubstrateMaterialExpressionRegisteredOperators[OperatorIndex];
	const FValueRef Node = Placer.Translation.OperatorNodes[OperatorIndex];

	FSubstratePlacedNode Placed = Node->AsExternDefinition<FSubstrateBSDFExtern>()
		? PlaceSubstrateBSDF(Placer, Operator, Node, Thickness)
		: PlaceSubstrateOperator(Placer, Operator, Node, Thickness);

	// The BSDFs of the tree are its closures: the BSDF nodes, and the operators blending the parameters of a sub tree into
	// a single BSDF. Those inside such a sub tree are consumed by value.
	if (Placed.Value.IsValid() && Operator.OperatorType == SUBSTRATE_OPERATOR_BSDF && !Operator.IsDiscarded())
	{
		check(Operator.BSDFIndex != INDEX_NONE);
		const FSubstratePromoteExtern Promote =
		{
			.OperatorIndex = Operator.Index,
			.BSDFIndex = Operator.BSDFIndex,
			.LayerDepth = Operator.LayerDepth,
			.Context = (uint8)Placer.Context.CompilationContextIndex,
			.bIsBottom = Operator.bIsBottom > 0,
		};
		Placed.Value = Placer.Em.Extern<FSubstratePromoteExtern>(Promote, Placed.Value);
	}
	return Placed;
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                          Substrate hidden conversion                                             */
/*------------------------------------------------------------------------------------------------------------------*/

// Whether the root node of a material of this domain converts through the ShadingModels BSDF.
static bool IsSubstrateShadingModelsDomain(EMaterialDomain Domain)
{
	return Domain == MD_Surface || Domain == MD_RuntimeVirtualTexture || Domain == MD_DeferredDecal;
}

// Appends the root node inputs EmitSubstrateHiddenConversion reads.
static void GetSubstrateHiddenConversionInputs(FMaterialEmitter& Em, TArray<const FExpressionInput*>& OutInputs)
{
	Substrate::FSubstrateTranslatorData& TranslatorData = GetSubstrateTranslatorData(Em.BuildUserData());
	UMaterial* Material = TranslatorData.GetMaterialInterface()->GetMaterial();
	UMaterialEditorOnlyData* EditorOnlyData = Material ? Material->GetEditorOnlyData() : nullptr;
	if (!EditorOnlyData)
	{
		return;
	}

	// The water inputs are Substrate only pins, read from the custom outputs of the material.
	const FExpressionInput* const WaterInputs[] =
	{
		TranslatorData.GetWaterScatteringCoefficients(),
		TranslatorData.GetWaterAbsorptionCoefficients(),
		TranslatorData.GetWaterPhaseG(),
		TranslatorData.GetColorScaleBehindWater(),
	};

	const EMaterialDomain Domain = Em.GetMaterialDomain();
	if (Material->bUseMaterialAttributes)
	{
		OutInputs.Append(WaterInputs);
	}
	else if (IsSubstrateShadingModelsDomain(Domain))
	{
		OutInputs.Append({
			&EditorOnlyData->BaseColor, &EditorOnlyData->Specular, &EditorOnlyData->Metallic, &EditorOnlyData->Roughness,
			&EditorOnlyData->EmissiveColor, &EditorOnlyData->SubsurfaceColor,
			&EditorOnlyData->ClearCoat, &EditorOnlyData->ClearCoatRoughness,
			&EditorOnlyData->ShadingModelFromMaterialExpression,
			&EditorOnlyData->Anisotropy, &EditorOnlyData->Normal, &EditorOnlyData->Tangent,
			TranslatorData.GetThinTranslucentTransmittanceColor(),
			TranslatorData.GetThinTranslucentSurfaceCoverage(),
			TranslatorData.GetClearCoatNormal(),
			TranslatorData.GetCustomTangent(),
		});
		if (!SubstrateSkipsOpacityEvaluation(Em))
		{
			OutInputs.Add(&EditorOnlyData->Opacity);
		}
		OutInputs.Append(WaterInputs);
	}
	else if (Domain == MD_Volume)
	{
		OutInputs.Append({ &EditorOnlyData->BaseColor, &EditorOnlyData->SubsurfaceColor, &EditorOnlyData->EmissiveColor, &EditorOnlyData->AmbientOcclusion });
	}
	else if (Domain == MD_LightFunction)
	{
		OutInputs.Append({ &EditorOnlyData->EmissiveColor });
	}
	else if (Domain == MD_PostProcess || Domain == MD_UI)
	{
		OutInputs.Append({ &EditorOnlyData->EmissiveColor, &EditorOnlyData->Opacity });
	}
}

// Emits the Substrate material a material authored without Substrate converts to, from its root node inputs, or from
// MaterialAttributes when the material uses material attributes.
static FValueRef EmitSubstrateHiddenConversion(FMaterialEmitter& Em, FValueRef MaterialAttributes)
{
	Substrate::FSubstrateTranslatorData& TranslatorData = GetSubstrateTranslatorData(Em.BuildUserData());
	UMaterialInterface* MaterialInterface = TranslatorData.GetMaterialInterface();
	UMaterial* Material = MaterialInterface->GetMaterial();
	UMaterialEditorOnlyData* EditorOnlyData = Material ? Material->GetEditorOnlyData() : nullptr;
	if (!EditorOnlyData)
	{
		return MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
	}

	USubsurfaceProfile* SSSProfile = MaterialInterface->GetPartial<FMaterialInterfaceEngineData>().GetSubsurfaceProfileRoot_Internal();
	const EMaterialShadingModel ShadingModel = MaterialInterface->GetShadingModels().GetFirstShadingModel();
	const EMaterialDomain Domain = Em.GetMaterialDomain();

	if (Material->bUseMaterialAttributes)
	{
		// The material attributes have no Substrate material, so an empty one converts to the default slab.
		return MaterialAttributes
			? UMaterialExpressionSubstrateConvertMaterialAttributes::BuildCommon(Em, Material, MaterialAttributes, ShadingModel,
				*TranslatorData.GetWaterScatteringCoefficients(), *TranslatorData.GetWaterAbsorptionCoefficients(), *TranslatorData.GetWaterPhaseG(), *TranslatorData.GetColorScaleBehindWater(),
				SSSProfile != nullptr, SSSProfile,
				EditorOnlyData->ShadingModelFromMaterialExpression.IsConnected())
			: MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
	}
	if (IsSubstrateShadingModelsDomain(Domain))
	{
		return UMaterialExpressionSubstrateShadingModels::BuildCommon(Em, Material,
			EditorOnlyData->BaseColor, EditorOnlyData->Specular, EditorOnlyData->Metallic, EditorOnlyData->Roughness, EditorOnlyData->EmissiveColor,
			EditorOnlyData->Opacity, EditorOnlyData->SubsurfaceColor, EditorOnlyData->ClearCoat, EditorOnlyData->ClearCoatRoughness,
			EditorOnlyData->ShadingModelFromMaterialExpression, ShadingModel,
			*TranslatorData.GetThinTranslucentTransmittanceColor(), *TranslatorData.GetThinTranslucentSurfaceCoverage(),
			*TranslatorData.GetWaterScatteringCoefficients(), *TranslatorData.GetWaterAbsorptionCoefficients(), *TranslatorData.GetWaterPhaseG(), *TranslatorData.GetColorScaleBehindWater(),
			EditorOnlyData->Anisotropy.IsConnected(), EditorOnlyData->Anisotropy,
			EditorOnlyData->Normal, EditorOnlyData->Tangent,
			*TranslatorData.GetClearCoatNormal(), *TranslatorData.GetCustomTangent(),
			SSSProfile != nullptr, SSSProfile,
			EditorOnlyData);
	}
	if (Domain == MD_Volume)
	{
		return UMaterialExpressionSubstrateVolumetricFogCloudBSDF::BuildCommon(Em,
			EditorOnlyData->BaseColor, EditorOnlyData->SubsurfaceColor, EditorOnlyData->EmissiveColor, EditorOnlyData->AmbientOcclusion,
			MaterialInterface->GetShadingModels().HasOnlyShadingModel(MSM_Unlit),
			EditorOnlyData);
	}
	if (Domain == MD_LightFunction)
	{
		return UMaterialExpressionSubstrateLightFunction::BuildCommon(Em, EditorOnlyData->EmissiveColor, EditorOnlyData);
	}
	if (Domain == MD_PostProcess)
	{
		return UMaterialExpressionSubstratePostProcess::BuildCommon(Em, EditorOnlyData->EmissiveColor, EditorOnlyData->Opacity, EditorOnlyData);
	}
	if (Domain == MD_UI)
	{
		return UMaterialExpressionSubstrateUI::BuildCommon(Em, EditorOnlyData->EmissiveColor, EditorOnlyData->Opacity, EditorOnlyData);
	}
	return Em.Error(TEXTVIEW("Substrate could not compile the material."));
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                             Substrate front material                                             */
/*------------------------------------------------------------------------------------------------------------------*/

// Returns the root node input giving the thickness of a thin surface material, null when it is a constant or the default.
static const FExpressionInput* GetSubstrateSurfaceThicknessInput(const FMaterialEmitter& Em)
{
	const UMaterial* Material = Em.GetBaseMaterial();
	if (!Material || !Material->IsThinSurface())
	{
		return nullptr;
	}
	const FScalarMaterialInput& SurfaceThickness = Material->GetEditorOnlyData()->SurfaceThickness;
	return !SurfaceThickness.UseConstant && SurfaceThickness.GetTracedInput().Expression ? &SurfaceThickness : nullptr;
}

// Returns the thickness of the layers of the tree no vertical operator gives one to: that of a thin surface material.
static FValueRef EmitSubstrateSurfaceThickness(FMaterialEmitter& Em, FValueRef SurfaceThickness)
{
	if (SurfaceThickness.IsValid())
	{
		return Em.CastToFloat(Em.CastToFloatKind(SurfaceThickness), 1);
	}

	const UMaterial* Material = Em.GetBaseMaterial();
	const bool bHasConstantThickness = Material && Material->IsThinSurface() && Material->GetEditorOnlyData()->SurfaceThickness.UseConstant;
	return Em.ConstantFloat(bHasConstantThickness ? Material->GetEditorOnlyData()->SurfaceThickness.Constant : SUBSTRATE_LAYER_DEFAULT_THICKNESS_CM);
}

// Builds the Substrate tree rooted at FrontMaterial and emits it placed in every compilation context, or in the default
// one only when the others use its tree (see FSubstrateTranslation::bSingleTree). Returns the error that prevented it,
// if any.
static FValueRef EmitSubstrateTree(FMaterialEmitter& Em, FValueRef FrontMaterial, FValueRef SurfaceThickness, TArrayView<FValueRef> OutFrontMaterials)
{
	FSubstrateTranslation& Translation = GetSubstrateTranslation(Em.BuildUserData());
	Substrate::FSubstrateCompilationContext* Contexts = Translation.TranslatorData.SubstrateCompilationContext;

	Contexts[Substrate::SCC_Default] = Substrate::FSubstrateCompilationContext(Substrate::SCC_Default);
	Translation.OperatorNodes.Reset();

	FValueRef Error;
	RegisterSubstrateNode(Em, Translation, FrontMaterial, INDEX_NONE, Error);
	if (Error)
	{
		return Error;
	}

	// Every compilation context starts from the same tree, which each then simplifies its own way.
	Contexts[Substrate::SCC_FullySimplified] = Contexts[Substrate::SCC_Default];
	Contexts[Substrate::SCC_FullySimplified].CompilationContextIndex = Substrate::SCC_FullySimplified;

	const FValueRef Thickness = EmitSubstrateSurfaceThickness(Em, SurfaceThickness);
	for (int32 ContextIndex = 0; ContextIndex < Substrate::SCC_MAX; ++ContextIndex)
	{
		Substrate::FSubstrateCompilationContext& Context = Contexts[ContextIndex];
		if (!Context.SubstrateGenerateDerivedMaterialOperatorData(Translation.TranslatorData))
		{
			return Em.Error(TEXTVIEW("Substrate material errors encountered."));
		}
		OutFrontMaterials[ContextIndex] = Translation.bSingleTree && ContextIndex != Substrate::SCC_Default
			? OutFrontMaterials[Substrate::SCC_Default]
			: PlaceSubstrateNode({ Em, Translation, Context }, Context.SubstrateMaterialRootOperator->Index, Thickness).Value;
	}
	return {};
}

// Emits the Substrate tree rooted at FrontMaterial for every compilation context, and outputs it through the custom
// outputs the pixel shader reads the front materials from. A null FrontMaterial outputs a material without Substrate
// tree. Returns the front material of the default context.
static FValueRef OutputSubstrateFrontMaterial(FMaterialEmitter& Em, FValueRef FrontMaterial, FValueRef SurfaceThickness)
{
	FValueRef FrontMaterials[Substrate::SCC_MAX];
	if (FrontMaterial)
	{
		if (const FValueRef Error = EmitSubstrateTree(Em, FrontMaterial, SurfaceThickness, FrontMaterials))
		{
			FrontMaterials[Substrate::SCC_Default] = FrontMaterials[Substrate::SCC_FullySimplified] = Error;
		}
	}
	else
	{
		// Without a front material there is no tree.
		FrontMaterials[Substrate::SCC_Default] = FrontMaterials[Substrate::SCC_FullySimplified] = MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
	}

	for (int32 ContextIndex = 0; ContextIndex < Substrate::SCC_MAX; ++ContextIndex)
	{
		Em.SetCustomOutputs(GSubstrateFrontMaterialOutputNames[ContextIndex], { &FrontMaterials[ContextIndex], 1 }, EMaterialOutputFrequency::PerPixel);
	}
	return FrontMaterials[Substrate::SCC_Default];
}

// Returns the input the front material is read from, null when the material has none: the output of the Substrate node
// previewed, or the front material input of the root node.
static const FExpressionInput* GetSubstrateFrontMaterialInput(FMaterialEmitter& Em, FSubstrateTranslation& Translation)
{
	if (Translation.PreviewInput.IsSet())
	{
		const FExpressionInput* PreviewInput = &Translation.PreviewInput.GetValue();
		if (Translation.TranslatorData.FrontMaterialExpr)
		{
			return PreviewInput;
		}

		// The expression of the node previewed can say it outputs no Substrate material while it does, like a switch with
		// an input left unconnected. Its value tells for sure.
		const FValueRef Previewed = Em.TryInput(PreviewInput);
		return Previewed && MaterialTranslation::IsSubstrateData(Previewed->Type) ? PreviewInput : nullptr;
	}
	return Translation.TranslatorData.FrontMaterialExpr
		? &Translation.TranslatorData.GetMaterialInterface()->GetMaterial()->GetEditorOnlyData()->FrontMaterial
		: nullptr;
}

void FEngineSubstrateTranslator::GetFrontMaterialInputs(FMaterialEmitter& Em, TArray<const FExpressionInput*>& OutInputs) const
{
	FSubstrateTranslation& Translation = GetSubstrateTranslation(Em.BuildUserData());
	if (!Translation.TranslatorData.bSubstrateEnabled)
	{
		return;
	}

	if (const FExpressionInput* FrontMaterialInput = GetSubstrateFrontMaterialInput(Em, Translation))
	{
		OutInputs.Add(FrontMaterialInput);
		if (const FExpressionInput* SurfaceThicknessInput = GetSubstrateSurfaceThicknessInput(Em))
		{
			OutInputs.Add(SurfaceThicknessInput);
		}
	}
	else if (Translation.TranslatorData.bMaterialUsesRootNodeToSubstrateHiddenConversion && !Translation.PreviewInput.IsSet())
	{
		GetSubstrateHiddenConversionInputs(Em, OutInputs);
	}
}

MIR::FValueRef FEngineSubstrateTranslator::EmitFrontMaterial(FMaterialEmitter& Em, MIR::FValueRef MaterialAttributes) const
{
	FSubstrateTranslation& Translation = GetSubstrateTranslation(Em.BuildUserData());
	if (!Translation.TranslatorData.bSubstrateEnabled)
	{
		return {};
	}

	FValueRef FrontMaterial;
	FValueRef SurfaceThickness;
	if (const FExpressionInput* FrontMaterialInput = GetSubstrateFrontMaterialInput(Em, Translation))
	{
		// The tree is the one of the front material. InitializeMaterial can have told otherwise from the expression of the
		// node previewed.
		Translation.TranslatorData.bMaterialUsesRootNodeToSubstrateHiddenConversion = false;

		// A front material with no value is the default slab.
		FrontMaterial = Em.TryInput(FrontMaterialInput);
		if (!FrontMaterial)
		{
			FrontMaterial = MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em);
		}
		else if (FrontMaterial.IsNotPoison() && !MaterialTranslation::IsSubstrateData(FrontMaterial->Type))
		{
			// The expression of the node previewed can say it outputs a Substrate material while it does not, like a node
			// setting the front material of material attributes. Its preview shows on a default slab.
			FrontMaterial = Translation.PreviewInput.IsSet()
				? FValueRef(MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em))
				: Em.Error(FrontMaterial, TEXTVIEW("FrontMaterial must receive a SubstrateData value. Connect a Substrate BSDF node to this input."));
		}

		if (const FExpressionInput* SurfaceThicknessInput = GetSubstrateSurfaceThicknessInput(Em))
		{
			SurfaceThickness = TryRootPinInput(Em, *SurfaceThicknessInput);
			SurfaceThickness = SelectRootPinMaterialAttribute(Em, SurfaceThickness, *SurfaceThicknessInput);
		}
	}
	else if (Translation.TranslatorData.bMaterialUsesRootNodeToSubstrateHiddenConversion)
	{
		Translation.bSingleTree = true;

		// Node previews neutralize the root node, so there is nothing to convert: the material is a default slab.
		FrontMaterial = Translation.PreviewInput.IsSet() ? FValueRef(MaterialTranslation::GetSubstrateTranslator().EmitDefaultSlab(Em)) : EmitSubstrateHiddenConversion(Em, MaterialAttributes);
	}

	Translation.FrontMaterial = OutputSubstrateFrontMaterial(Em, FrontMaterial, SurfaceThickness);
	return Translation.FrontMaterial;
}

MIR::FValueRef FEngineSubstrateTranslator::EmitPreviewColor(FMaterialEmitter& Em) const
{
	// The tree gives a Substrate material its preview color. EmitFrontMaterial rooted it at the node previewed,
	// unless the material translates without Substrate.
	const FValueRef FrontMaterial = GetSubstrateTranslation(Em.BuildUserData()).FrontMaterial;
	if (!FrontMaterial)
	{
		return Em.Error(TEXTVIEW("This Substrate material cannot be previewed: the material translates without Substrate."));
	}
	return Em.Extern<MIR::FExternSimpleHLSL>({ MIR::EExternSimpleType::Float3, TEXT("$0.PreviewColor") }, FrontMaterial);
}

/*------------------------------------------------------------------------------------------------------------------*/
/*                                          Substrate compilation output                                            */
/*------------------------------------------------------------------------------------------------------------------*/

// Selects the Substrate data the base pass exports for material baking and Lightmass, matching what FExportMaterialProxy
// and FLightmassMaterialProxy request from the legacy translator.
static void GetSubstrateMaterialExport(EMaterialShaderMapUsage::Type Usage, const UMaterialInterface& MaterialInterface, ESubstrateMaterialExport& OutType, ESubstrateMaterialExportContext& OutContext, uint8& OutLegacyBlendMode)
{
	OutType = SME_None;
	OutContext = SMEC_Opaque;
	OutLegacyBlendMode = BLEND_Opaque;

	switch (Usage)
	{
		case EMaterialShaderMapUsage::MaterialExportEmissive:			OutType = SME_Emissive; return;
		case EMaterialShaderMapUsage::MaterialExportBaseColor:			OutType = SME_BaseColor; return;
		case EMaterialShaderMapUsage::MaterialExportSpecular:			OutType = SME_Specular; return;
		case EMaterialShaderMapUsage::MaterialExportRoughness:			OutType = SME_Roughness; return;
		case EMaterialShaderMapUsage::MaterialExportAnisotropy:			OutType = SME_Anisotropy; return;
		case EMaterialShaderMapUsage::MaterialExportMetallic:			OutType = SME_Metallic; return;
		case EMaterialShaderMapUsage::MaterialExportOpacity:			OutType = SME_Opacity; return;
		case EMaterialShaderMapUsage::MaterialExportOpacityMask:		OutType = SME_OpacityMask; return;
		case EMaterialShaderMapUsage::MaterialExportClearCoat:			OutType = SME_CustomData0; return;
		case EMaterialShaderMapUsage::MaterialExportClearCoatRoughness:	OutType = SME_CustomData1; return;
		case EMaterialShaderMapUsage::MaterialExportSubSurfaceColor:	OutType = SME_SubsurfaceColor; return;
		case EMaterialShaderMapUsage::MaterialExportNormal:				OutType = SME_Normal; return;
		case EMaterialShaderMapUsage::MaterialExportTangent:			OutType = SME_Tangent; return;
		case EMaterialShaderMapUsage::MaterialExportShadingModel:		OutType = SME_ShadingModel; return;
		default: break;
	}

	// Lightmass only exports Substrate data from materials with their front material connected, the others go
	// through the legacy root node properties.
	const UMaterial* Material = MaterialInterface.GetMaterial();
	if (!Substrate::IsSubstrateEnabled() || !Material || !Material->HasSubstrateFrontMaterialConnected())
	{
		return;
	}

	switch (Usage)
	{
		case EMaterialShaderMapUsage::LightmassExportDiffuse:	OutType = SME_BaseColorPostCoverage; break;
		case EMaterialShaderMapUsage::LightmassExportNormal:	OutType = SME_Normal; break;
		case EMaterialShaderMapUsage::LightmassExportOpacity:	OutType = SME_Transmittance; break;
		case EMaterialShaderMapUsage::LightmassExportEmissive:	OutType = SME_Emissive; break;
		default: return;
	}
	OutContext = IsOpaqueOrMaskedBlendMode(MaterialInterface) ? SMEC_Opaque : SMEC_Translucent;
	OutLegacyBlendMode = static_cast<uint8>(MaterialInterface.GetBlendMode());
}

void FEngineSubstrateTranslator::GenerateOutputAndDefines(MIR::FModule& Module, MIR::FUserData& BuildUserData, const FMaterialModuleParams& Params) const
{
	const FSubstrateTranslation& Translation = GetSubstrateTranslation(BuildUserData);
	Substrate::FSubstrateTranslatorData& TranslatorData = GetSubstrateTranslatorData(BuildUserData);
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(Module);

	// Node previews display through the material-preview export, which makes the base pass output the emissive channel
	// the preview value flows through.
	ESubstrateMaterialExport ExportType = SME_MaterialPreview;
	ESubstrateMaterialExportContext ExportContext = SMEC_Opaque;
	uint8 ExportLegacyBlendMode = BLEND_Opaque;
	if (!Params.PreviewExpression)
	{
		GetSubstrateMaterialExport(Params.ShaderMapId ? Params.ShaderMapId->Usage : EMaterialShaderMapUsage::Default, *Params.MaterialInterface, ExportType, ExportContext, ExportLegacyBlendMode);
	}

	if (TranslatorData.bSubstrateEnabled)
	{
		// SUBSTRATE_TODO: fail the translation when this fails.
		TranslatorData.GenerateSubstrateTreeHLSLCode(ModuleData.IsMaterialPropertyUsed(MP_FrontMaterial));
		ModuleData.SubstrateData.TreeHLSL = TranslatorData.SubstrateTreeHLSL;
	}

	FString DescriptionStringCommentForDebug;
	Substrate::FSubstrateDefines SubstrateDefines;
	TranslatorData.GenerateMaterialCompilationOutputAndDefines(
		ModuleData.IsMaterialPropertyUsed(MP_Opacity),
		(int32)ExportType, (int32)ExportContext, (int32)ExportLegacyBlendMode,
		DescriptionStringCommentForDebug,
		&SubstrateDefines);

	if (TranslatorData.bSubstrateEnabled)
	{
		TranslatorData.GeneratePixelMemberDeclarationHLSLCode(ModuleData.SubstrateData.PixelMembersDeclarationHLSL, GSubstrateDataType.GetSpelling());

		// The front materials are evaluated through custom outputs, see EmitFrontMaterial.
		FString& Initializers = ModuleData.SubstrateData.PixelInputInitializerValuesHLSL;
		Initializers.Appendf(TEXT("\tPixelMaterialInputs.FrontMaterial = Parameters.%s0;\n"), GSubstrateFrontMaterialOutputNames[Substrate::SCC_Default]);
		Initializers.Append(TEXT("\t#if SUBSTRATE_USE_FULLYSIMPLIFIED_MATERIAL == 1\n"));
		Initializers.Appendf(TEXT("\tPixelMaterialInputs.FullySimplifiedFrontMaterial = Parameters.%s0;\n"), GSubstrateFrontMaterialOutputNames[Substrate::SCC_FullySimplified]);
		Initializers.Append(TEXT("\t#endif\n"));
		TranslatorData.GeneratePixelNormalInitializerHLSLCode(Initializers);
		if (Translation.bSingleTree)
		{
			Initializers.Append(TEXT("\t#if SUBSTRATE_USE_FULLYSIMPLIFIED_MATERIAL == 1\n"));
			Initializers.Append(TEXT("\tParameters.SharedLocalBasesFullySimplified = Parameters.SharedLocalBases;\n"));
			Initializers.Append(TEXT("\tParameters.SubstrateTreeFullySimplified = Parameters.SubstrateTree;\n"));
			Initializers.Append(TEXT("\t#endif\n"));
		}
	}

	// SUBSTRATE_TODO: have the Substrate translator data and both translators use the same define format.
	for (const TPair<FString, int32>& Define : SubstrateDefines)
	{
		ModuleData.IntegerEnvironmentDefines.Add(FName(*Define.Key), Define.Value);
	}
}

#endif // WITH_EDITOR
