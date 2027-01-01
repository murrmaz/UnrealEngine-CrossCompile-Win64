// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialLayerTranslation.h"

#if WITH_EDITOR

#include "Materials/Translation/MaterialLayerTranslationPrivate.h"

#include "DataDrivenShaderPlatformInfo.h"
#include "MaterialDomain.h"
#include "Materials/Material.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpressionFunctionOutput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "Materials/MaterialLayerSignature.h"
#include "Materials/MaterialLayerSlotTable.h"
#include "Materials/Translation/MaterialTextureKindTranslation.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslator_MIR.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "Materials/Translation/MaterialSubstrateTranslation.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRValues.h"
#include "Misc/ScopeExit.h"
#include "Templates/UniquePtr.h"

namespace MaterialTranslation
{

// The name of the int parameter of the graph function of a material layer holding the bindless index of the layer buffer
// the layer reads its uniforms from. Reads of the uniforms of the layer are printed as dynamic layer accessor calls on it.
static constexpr TCHAR const* MaterialLayerBufferParameterName = TEXT("Buffer");

// The table data of a material layer: owns its uniform table and its texture index space, and prints reads as dynamic
// layer accessor calls on the Buffer parameter of the enclosing graph function, for instance "DL_Load(Buffer, 3)".
// The table of a layer has no half precision regions.
class FMaterialLayerUniformTableData final : public FMaterialUniformTableData
{
public:
	explicit FMaterialLayerUniformTableData(FMaterialModuleData& InModuleData)
		: FMaterialUniformTableData(InModuleData)
	{
		OwnedReferencedTextures.Emplace();
	}

	// "DL_Load(Buffer, 3)". The region must be the full one.
	virtual void AppendPreshaderSlotHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialPreshaderRegion InRegion, uint32 InSlotIndex) const override;

	// "DL_Texture2D(Buffer, 0)".
	virtual void AppendTextureHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const override;

	// "DL_Texture2DSampler(Buffer, 0)".
	virtual void AppendTextureSamplerHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const override;

	// "DL_TextureCollection(Buffer, 0)".
	virtual void AppendTextureCollectionHLSL(FString& OutHLSL, MIR::EStage InStage, int32 InUniformIndex) const override;

	// "DL_VTPhysical(Buffer, 0)", "DL_VTPhysicalSampler(Buffer, 0)", "DL_VTPageTable0(Buffer, 0)", "DL_VTPageTable1(Buffer, 0)",
	// "DL_VTPageTableIndirection(Buffer, 0)", "DL_VTCollection(Buffer, 0)", "DL_SVTPageTable(Buffer, 0)" and so on, see
	// EMaterialTableResource.
	virtual void AppendResourceHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialTableResource InResource, int32 InIndex) const override;

	// The dynamic layer accessors.
	virtual TCHAR const* GetShaderIncludePath() const override { return UE::MaterialLayers::AccessorShaderFilePath; }
};

// Appends "DL_<InName><InSuffix>(Buffer, " for the dynamic layer accessor named by InName and InSuffix.
static void AppendLayerAccessorHLSL(FString& OutHLSL, FStringView InName, FStringView InSuffix = FStringView())
{
	OutHLSL += TEXTVIEW("DL_");
	OutHLSL += InName;
	OutHLSL += InSuffix;
	OutHLSL += TEXTVIEW("(");
	OutHLSL += MaterialLayerBufferParameterName;
	OutHLSL += TEXTVIEW(", ");
}

// Appends "DL_<InName>(Buffer, <InIndex>)".
static void AppendLayerIndexedAccessorHLSL(FString& OutHLSL, FStringView InName, int32 InIndex)
{
	AppendLayerAccessorHLSL(OutHLSL, InName);
	OutHLSL.AppendInt(InIndex);
	OutHLSL += TEXTVIEW(")");
}

void FMaterialLayerUniformTableData::AppendPreshaderSlotHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialPreshaderRegion InRegion, uint32 InSlotIndex) const
{
	// A layer table defaults to full precision, so only a value marked up as half lands in a half precision region.
	// Layer buffers have no half precision regions yet.
	ensureMsgf(InRegion == EMaterialPreshaderRegion::Full, TEXT("The table of a material layer has no half precision regions."));
	AppendLayerAccessorHLSL(OutHLSL, TEXTVIEW("Load"));
	OutHLSL.AppendInt(static_cast<int32>(InSlotIndex));
	OutHLSL += TEXTVIEW(")");
}

void FMaterialLayerUniformTableData::AppendTextureHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const
{
	AppendLayerAccessorHLSL(OutHLSL, InTypeName);
	OutHLSL.AppendInt(InUniformIndex);
	OutHLSL += TEXTVIEW(")");
}

void FMaterialLayerUniformTableData::AppendTextureSamplerHLSL(FString& OutHLSL, MIR::EStage InStage, FStringView InTypeName, int32 InUniformIndex) const
{
	AppendLayerAccessorHLSL(OutHLSL, InTypeName, TEXTVIEW("Sampler"));
	OutHLSL.AppendInt(InUniformIndex);
	OutHLSL += TEXTVIEW(")");
}

void FMaterialLayerUniformTableData::AppendTextureCollectionHLSL(FString& OutHLSL, MIR::EStage InStage, int32 InUniformIndex) const
{
	AppendLayerAccessorHLSL(OutHLSL, TEXTVIEW("TextureCollection"));
	OutHLSL.AppendInt(InUniformIndex);
	OutHLSL += TEXTVIEW(")");
}

void FMaterialLayerUniformTableData::AppendResourceHLSL(FString& OutHLSL, MIR::EStage InStage, EMaterialTableResource InResource, int32 InIndex) const
{
	switch (InResource)
	{
	case EMaterialTableResource::VirtualTexturePhysical:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTPhysical"), InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePhysicalSampler:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTPhysicalSampler"), InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePageTable0:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTPageTable0"), InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePageTable1:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTPageTable1"), InIndex);
		break;
	case EMaterialTableResource::VirtualTexturePageTableIndirection:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTPageTableIndirection"), InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollection:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTCollection"), InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollectionPageTable:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTCollectionPageTable"), InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollectionPhysical:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTCollectionPhysical"), InIndex);
		break;
	case EMaterialTableResource::VirtualTextureCollectionSampler:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("VTCollectionSampler"), InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePageTable:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("SVTPageTable"), InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePhysicalA:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("SVTPhysicalA"), InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePhysicalB:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("SVTPhysicalB"), InIndex);
		break;
	case EMaterialTableResource::SparseVolumeTexturePhysicalSampler:
		AppendLayerIndexedAccessorHLSL(OutHLSL, TEXTVIEW("SVTPhysicalSampler"), InIndex);
		break;
	default:
		checkNoEntry();
		break;
	}
}


MIR::FFunction* BeginMaterialLayer(FMaterialEmitter& InOutEm, FStringView InName, MIR::FType InReturnType, TConstArrayView<MIR::FFunctionParameter> InParameters)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(InOutEm.GetModule());
	if (!ModuleData.GetActiveUniformTableData().IsRoot())
	{
		InOutEm.ReportImmediateError(TEXT("Material layers cannot nest, a material layer is already being built."));
		return nullptr;
	}

	// The reads of the uniforms of the layer are printed on its Buffer parameter.
	MIR::FFunctionGraphDesc Desc;
	Desc.Name = InName;
	Desc.ReturnType = InReturnType;
	Desc.BodyStage = MIR::Stage_Compute;
	const FName BufferName(MaterialLayerBufferParameterName);
	Desc.PushInputOnlyParameter(BufferName, MIR::FType::MakeIntScalar());
	for (MIR::FFunctionParameter const& Parameter : InParameters)
	{
		// Compared ignoring case, so that no parameter of the layer can be mistaken for its selector.
		if (Parameter.Name == BufferName)
		{
			InOutEm.ReportImmediateError(FString::Printf(TEXT("Material layer '%.*s' cannot have a parameter named '%s', the name is reserved for its buffer index."), InName.Len(), InName.GetData(), MaterialLayerBufferParameterName));
			return nullptr;
		}
		if (!Desc.PushInputOnlyParameter(Parameter.Name, Parameter.Type))
		{
			InOutEm.ReportImmediateError(FString::Printf(TEXT("Material layer '%.*s' has too many parameters."), InName.Len(), InName.GetData()));
			return nullptr;
		}
	}

	MIR::FFunction* const Layer = InOutEm.BeginFunctionGraph(Desc);
	if (!Layer)
	{
		return nullptr;
	}

	// A layer table is one full precision region with no vertex stage block.
	// Padding is a property of the platform, the same as the root table's.
	MIR::FModule& Module = InOutEm.GetModule();
	const MIR::FUniformTableId RootTable = ModuleData.GetRootUniformTableData().GetTable();
	const bool bPadUniforms = RootTable.IsValid() && Module.GetUniformTable(RootTable).Settings.bPadUniforms;
	const MIR::FUniformTableId Table = Module.AddUniformTable({
		.bDefaultUniformsHalf = false,
		.bVertexStageUniformsFirst = false,
		.bAllowHalfUniforms = false,
		.bPadUniforms = bPadUniforms,
	});

	ModuleData.BeginFunctionUniformTableData(Module, *static_cast<MIR::FFunctionGraph const*>(Layer), MakeUnique<FMaterialLayerUniformTableData>(ModuleData), Table);
	return Layer;
}

bool EndMaterialLayer(FMaterialEmitter& InOutEm, MIR::FFunction* InLayer, MIR::FValueRef InReturnValue)
{
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(InOutEm.GetModule());
	if (!InLayer || ModuleData.GetActiveUniformTableData().IsRoot())
	{
		InOutEm.ReportImmediateError(TEXT("EndMaterialLayer was called with no material layer being built."));
		return false;
	}
	MIR::FFunctionGraph const& Layer = *static_cast<MIR::FFunctionGraph const*>(InLayer);

	bool bReturned = InReturnValue && !InReturnValue.IsPoison() && InOutEm.EndFunctionGraph(InLayer, InReturnValue);

	// The reads of the uniforms of the layer select it with the Buffer parameter of the layer, which a graph function
	// declared inside the layer does not have. Graph functions are added to the module in the order they are begun.
	MIR::FModule& Module = InOutEm.GetModule();
	if (Module.GetFunctionGraphs().Last() != &Layer)
	{
		InOutEm.ReportImmediateError(TEXT("A material layer cannot declare graph functions."));
		bReturned = false;
	}

	ModuleData.EndFunctionUniformTableData(Module, Layer);
	return bReturned;
}


// Returns the settings the module of a layer root is generated with: the translation target of InParams, and the
// settings of the default surface material for what expressions read from the material being translated. A layer is
// translated the same way whatever material it ends up in, so no material of the caller takes part. It always uses the
// Standard profile, the only one a material with a Dynamic Layers expression translates with (see
// BuildMaterialLayerPalette), so that its body reads its uniforms the same way in the material.
static FMaterialModuleParams MakeLayerModuleParams(FTranslateMaterialLayerParams const& InParams)
{
	UMaterial* const SettingsMaterial = UMaterial::GetDefaultMaterial(MD_Surface);

	return {
		.MaterialInterface = SettingsMaterial,
		.ShaderPlatform = InParams.ShaderPlatform,
		.TargetPlatform = InParams.TargetPlatform,
		.FeatureLevel = GetMaxSupportedFeatureLevel(InParams.ShaderPlatform),
		.QualityLevel = InParams.QualityLevel,
		.BlendMode = SettingsMaterial->GetBlendMode(),
		.MaterialDomain = SettingsMaterial->MaterialDomain,
		.ShadingModels = SettingsMaterial->GetShadingModels(),
		.bIsShadingModelFromMaterialExpression = SettingsMaterial->IsShadingModelFromMaterialExpression(),
		.bCompatibilityMode = false,
		.bBreakLoopsPerOutput = false,
	};
}

// Returns whether the palette of one outputs the attribute of a material property. The front material is built from the
// Substrate tree of a material, which a layer does not have. The customized UVs belong to the base material: a layer
// reads texture coordinates, it does not define them.
static bool IsLayerOutputProperty(const EMaterialProperty InProperty)
{
	return InProperty != MP_FrontMaterial && !Private::IsMaterialPropertyCustomizedUV(InProperty);
}

// Returns the value the MaterialLayer graph function returns: InAttributes with the precision of each output attribute
// requested, and its customized UVs set to zero, as their default value would make every layer read every texture
// coordinate.
static MIR::FValueRef MakeLayerReturnValue(FMaterialEmitter& InOutEm, MIR::FValueRef InAttributes)
{
	MIR::FAggregate const* const Aggregate = InOutEm.GetMaterialAttributesAggregate();
	TArray<MIR::FAttributeAssignment, TInlineAllocator<8>> ZeroedAttributes;
	for (const EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
	{
		const int32 AttributeIndex = MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property);
		if (Private::IsMaterialPropertyCustomizedUV(Property))
		{
			MIR::FAggregateAttribute const& Attribute = Aggregate->Attributes[AttributeIndex];
			ZeroedAttributes.Add({ .Name = Attribute.Name, .Value = InOutEm.ConstantZero(Attribute.Type) });
			continue;
		}

		if (IsLayerOutputProperty(Property))
		{
			MaterialTranslation::RequestMaterialPropertyPrecision(InOutEm.Subscript(InAttributes, AttributeIndex), Property);
		}
	}

	return InOutEm.Aggregate(Aggregate, InAttributes, ZeroedAttributes);
}

// Builds the expressions on InOutGraph's build stack until it is empty.
static void DrainExpressionStack(FMaterialEmitter& InOutEm, FMaterialGraph& InOutGraph)
{
	while (!InOutGraph.ExpressionStack.IsEmpty())
	{
		FMemMark MemMark{ FMemStack::Get() };
		if (UMaterialExpression* const Expression = InOutGraph.BeginTopExpression())
		{
			Expression->Build(InOutEm);
			InOutGraph.EndTopExpression();
		}
	}
}

bool Private::BuildMaterialLayerBody(FMaterialEmitter& InOutEm, UMaterialFunctionInterface& InLayerRoot, FStringView InName, Private::FMaterialLayerBody& OutBody)
{
	FMaterialGraph* const Graph = InOutEm.GetGraph();
	check(Graph && Graph->Frontend);
	FMaterialFrontend& Frontend = *Graph->Frontend;
	FMaterialModuleData& ModuleData = FMaterialModuleData::Get(InOutEm.GetModule());
	const FString LayerRootName = InLayerRoot.GetName();

	TArray<FFunctionExpressionInput> FunctionInputs;
	TArray<FFunctionExpressionOutput> FunctionOutputs;
	InLayerRoot.GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetInputsAndOutputs(FunctionInputs, FunctionOutputs);
	if (FunctionOutputs.Num() != 1)
	{
		Frontend.AddError(nullptr, FString::Printf(TEXT("Layer root '%s' must have exactly one output (it has %d)."), *LayerRootName, FunctionOutputs.Num()));
		return false;
	}

	// The inputs the material passes a value to. A layer reads the payload, a blend the bottom and top ones, and either
	// can read the read-only value.
	OutBody.bIsBlend = InLayerRoot.GetMaterialFunctionUsage() == EMaterialFunctionUsage::MaterialLayerBlend;
	FFunctionExpressionInput const* PayloadInputs[2] = {};
	TCHAR const* PayloadNames[2] = {};
	int32 NumPayloads = 0;
	if (OutBody.bIsBlend)
	{
		const UE::MaterialLayers::FBlendPayloadInputs BlendInputs = UE::MaterialLayers::ResolveBlendPayloadInputs(FunctionInputs);
		PayloadInputs[0] = BlendInputs.Bottom;
		PayloadInputs[1] = BlendInputs.Top;
		PayloadNames[0] = TEXT("Bottom");
		PayloadNames[1] = TEXT("Top");
		NumPayloads = 2;
	}
	else
	{
		PayloadInputs[0] = UE::MaterialLayers::FindLayerPayloadInput(FunctionInputs);
		PayloadNames[0] = TEXT("Payload");
		NumPayloads = 1;
	}
	FFunctionExpressionInput const* const ReadOnlyInput = UE::MaterialLayers::FindReadOnlyInput(FunctionInputs);

	// The function declares the type of each value it is passed and of the one it returns, so the parameters of the
	// layer do not depend on the material it ends up in. Its output declares the aggregate of the payload, and a null
	// asset stands for MaterialAttributes from here on.
	UMaterialExpressionFunctionOutput const* const OutputExpression = FunctionOutputs[0].ExpressionOutput.Get();
	UMaterialAggregate const* PayloadAsset = OutputExpression ? OutputExpression->OutputAggregate.Get() : nullptr;
	if (PayloadAsset == MaterialAttributesAggregate::Get())
	{
		PayloadAsset = nullptr;
	}

	// The aggregates are set on OutBody once the layer is begun.
	MIR::FAggregate const* PayloadAggregate = InOutEm.GetMaterialAttributesAggregate();
	if (PayloadAsset)
	{
		MIR::FValueRef DeclareError;
		PayloadAggregate = InOutEm.DeclareMaterialAggregate(PayloadAsset, DeclareError);
		if (!PayloadAggregate)
		{
			Frontend.AddError(nullptr, FString::Printf(TEXT("The aggregate '%s' the output of layer root '%s' declares cannot be used."), *PayloadAsset->GetName(), *LayerRootName));
			return false;
		}
	}
	const bool bIsMaterialAttributesPayload = !PayloadAsset;
	const MIR::FType PayloadType = MIR::FType::MakeAggregate(PayloadAggregate);
	const FString PayloadName = PayloadAsset ? PayloadAsset->GetName() : FString(TEXT("MaterialAttributes"));

	// A payload the function has no input for is still a parameter, so that every layer is called the same way.
	TArray<MIR::FFunctionParameter, TInlineAllocator<3>> Parameters;
	for (int32 PayloadIndex = 0; PayloadIndex < NumPayloads; ++PayloadIndex)
	{
		FFunctionExpressionInput const* const PayloadInput = PayloadInputs[PayloadIndex];
		if (UMaterialExpressionFunctionInput const* const PayloadExpression = PayloadInput ? ToRawPtr(PayloadInput->ExpressionInput) : nullptr)
		{
			UMaterialAggregate const* InputAsset = PayloadExpression->GetInputAggregate();
			const bool bIsAggregate = PayloadExpression->InputType == FunctionInput_MaterialAttributes || InputAsset;
			if (InputAsset == MaterialAttributesAggregate::Get())
			{
				InputAsset = nullptr;
			}
			if (!bIsAggregate || InputAsset != PayloadAsset)
			{
				Frontend.AddError(nullptr, FString::Printf(TEXT("Input '%s' of layer root '%s' is not a %s value, the aggregate the output of the layer declares."), *PayloadExpression->InputName.ToString(), *LayerRootName, *PayloadName));
				return false;
			}
		}
		Parameters.Add({ .Name = FName(PayloadNames[PayloadIndex]), .Type = PayloadType });
	}

	MIR::FAggregate const* ReadOnlyAggregate = nullptr;
	if (ReadOnlyInput && ReadOnlyInput->ExpressionInput)
	{
		UMaterialExpressionFunctionInput const* const ReadOnlyExpression = ReadOnlyInput->ExpressionInput;
		if (ReadOnlyExpression->InputType == FunctionInput_MaterialAttributes)
		{
			ReadOnlyAggregate = InOutEm.GetMaterialAttributesAggregate();
		}
		else if (ReadOnlyExpression->InputType == FunctionInput_Aggregate && ReadOnlyExpression->InputAggregate)
		{
			MIR::FValueRef DeclareError;
			ReadOnlyAggregate = InOutEm.DeclareMaterialAggregate(ReadOnlyExpression->InputAggregate, DeclareError);
		}

		if (!ReadOnlyAggregate)
		{
			Frontend.AddError(nullptr, FString::Printf(TEXT("The read-only input '%s' of layer root '%s' is not an aggregate."), *ReadOnlyExpression->InputName.ToString(), *LayerRootName));
			return false;
		}
		Parameters.Add({ .Name = FName(TEXT("ReadOnly")), .Type = MIR::FType::MakeAggregate(ReadOnlyAggregate) });
	}

	// Run the layer build in a scoped traversal so any outer expression build remains intact and the layer function, its
	// parameters and its return value are attributed to the layer scope rather than to an outer expression.
	FMaterialGraph::FScopedTraversal ScopedTraversal(*Graph);

	// Material Cache use is tracked per module, so a layer using it shows as the module starting to use it while the
	// layer builds. Where the material already uses it, the Material Cache reads of a layer are DisabledInLayers values,
	// which CheckMaterialLayerBodyReads reports.
	const bool bModuleUsedMaterialCache = MaterialTranslation::GetTextureKindTranslator().UsesMaterialCache(InOutEm.GetModule());

	MIR::FFunction* const LayerFunction = BeginMaterialLayer(InOutEm, InName, PayloadType, Parameters);
	if (!LayerFunction)
	{
		return false;
	}
	OutBody.TableData = &ModuleData.GetActiveUniformTableData();
	OutBody.PayloadAggregate = PayloadAggregate;
	OutBody.ReadOnlyAggregate = ReadOnlyAggregate;

	// Parameter 0 is the slot, see BeginMaterialLayer. The function inputs the material passes no value to read their preview or default value.
	TArray<FMaterialSubgraphInput, TInlineAllocator<8>> ScopeInputs;
	ScopeInputs.Reserve(FunctionInputs.Num());
	for (FFunctionExpressionInput const& FunctionInput : FunctionInputs)
	{
		FMaterialSubgraphInput& ScopeInput = ScopeInputs.AddDefaulted_GetRef();
		ScopeInput.Reader = FunctionInput.ExpressionInput;
		for (int32 PayloadIndex = 0; PayloadIndex < NumPayloads; ++PayloadIndex)
		{
			if (&FunctionInput == PayloadInputs[PayloadIndex])
			{
				ScopeInput.BoundValue = InOutEm.FunctionParameter(LayerFunction, 1 + PayloadIndex);
			}
		}
		if (&FunctionInput == ReadOnlyInput)
		{
			ScopeInput.BoundValue = InOutEm.FunctionParameter(LayerFunction, 1 + NumPayloads);
		}
	}

	// Every expression of the layer graph is built in a scope of its own while the layer is being built, so no
	// expression output the graph caches is shared with the root or with another layer. The parameter overrides of the
	// function apply in it, and a material layer is final: its own static parameters are the ones its code is identified
	// by, so the static parameters of the material do not reach it.
	FMaterialSubgraphDeclaration ScopeDeclaration;
	ScopeDeclaration.Name = InLayerRoot.GetFName();
	ScopeDeclaration.Inputs = ScopeInputs;
	ScopeDeclaration.Function = &InLayerRoot;
	ScopeDeclaration.bOwnsStaticParameters = true;
	FMaterialSubgraphContext* const Scope = Graph->DeclareScope(ScopeDeclaration);

	// A function output expression has a single bypass output.
	OutBody.RootInput.Connect(0, FunctionOutputs[0].ExpressionOutput.Get());

	// Like the material outputs, the output of the layer is requested again after each drain of the build stack, as
	// subgraphs declared meanwhile change how it resolves.
	Graph->EnterScope(Scope);
	TOptional<MIR::FValue*> RootValue = Graph->RequestInputValue(&OutBody.RootInput);
	do
	{
		DrainExpressionStack(InOutEm, *Graph);
		Graph->EnterScope(Scope);
		RootValue = Graph->RequestInputValue(&OutBody.RootInput);
	}
	while (!Frontend.HasErrors() && !Graph->ExpressionStack.IsEmpty());
	Graph->ResetToRootScope();

	MIR::FValueRef LayerAttributes;
	if (!Frontend.HasErrors())
	{
		// The Material Cache tag and field stacks, and the outputs its write nodes defer, belong to the material being
		// rendered, a palette has no way to merge them across layers yet.
		if (!bModuleUsedMaterialCache && MaterialTranslation::GetTextureKindTranslator().UsesMaterialCache(InOutEm.GetModule()))
		{
			Frontend.AddError(nullptr, FString::Printf(TEXT("Layer root '%s' uses the Material Cache, which layers do not support."), *LayerRootName));
		}
		else if (!RootValue.Get(nullptr))
		{
			Frontend.AddError(nullptr, FString::Printf(TEXT("Layer root '%s' has no value connected to its output."), *LayerRootName));
		}
		else if (!RootValue.GetValue()->Type.IsPoison() && RootValue.GetValue()->Type.AsAggregate() != OutBody.PayloadAggregate)
		{
			Frontend.AddError(nullptr, FString::Printf(TEXT("The output of layer root '%s' is not a %s value (it is a '%s' instead)."), *LayerRootName, *PayloadName, *RootValue.GetValue()->Type.GetSpelling()));
		}
		else
		{
			LayerAttributes = RootValue.GetValue();
		}
	}

	// A poison value carries its own deferred error, which reports when what reads it is analyzed.
	MIR::FValueRef ReturnValue;
	if (LayerAttributes && !LayerAttributes.IsPoison())
	{
		ReturnValue = bIsMaterialAttributesPayload ? MakeLayerReturnValue(InOutEm, LayerAttributes) : LayerAttributes;
	}
	const bool bReturned = EndMaterialLayer(InOutEm, LayerFunction, ReturnValue);
	if (bReturned)
	{
		OutBody.Function = LayerFunction;
	}
	else if (LayerAttributes && LayerAttributes.IsPoison())
	{
		OutBody.PoisonValue = LayerAttributes;
	}

	return (OutBody.Function || OutBody.PoisonValue) && !Frontend.HasErrors();
}

MIR::FValueRef Private::CallMaterialLayerWithDefaults(FMaterialEmitter& InOutEm, Private::FMaterialLayerBody const& InBody, MIR::FValueRef InBuffer)
{
	TArray<MIR::FValueRef, TInlineAllocator<4>> Arguments;
	const bool bIsMaterialAttributesPayload = InBody.PayloadAggregate == InOutEm.GetMaterialAttributesAggregate();
	const int32 NumPayloads = InBody.bIsBlend ? 2 : 1;
	Arguments.Add(InBuffer);
	for (int32 PayloadIndex = 0; PayloadIndex < NumPayloads; ++PayloadIndex)
	{
		Arguments.Add(bIsMaterialAttributesPayload ? InOutEm.DefaultMaterialAttributes() : InOutEm.Aggregate(InBody.PayloadAggregate));
	}
	if (InBody.ReadOnlyAggregate)
	{
		Arguments.Add(InOutEm.Aggregate(InBody.ReadOnlyAggregate));
	}
	return InOutEm.Call(InBody.Function, Arguments);
}

// Outputs every attribute of the aggregate value InValue from the entry point InEntryPoint, named by its path in the
// aggregate after InPrefix. The attributes of a nested aggregate are output one by one.
static void OutputLayerAttributes(FMaterialEmitter& InOutEm, const int32 InEntryPoint, MIR::FValueRef InValue, FString const& InPrefix)
{
	MIR::FAggregate const* const Aggregate = InValue ? InValue->Type.AsAggregate() : nullptr;
	if (!Aggregate)
	{
		return;
	}

	for (int32 AttributeIndex = 0; AttributeIndex < Aggregate->Attributes.Num(); ++AttributeIndex)
	{
		// An optional attribute nothing set has no value.
		const MIR::FValueRef AttributeValue = InOutEm.Subscript(InValue, AttributeIndex);
		if (!AttributeValue)
		{
			continue;
		}

		const FString Name = InPrefix + Aggregate->Attributes[AttributeIndex].Name.ToString();
		if (AttributeValue->Type.AsAggregate())
		{
			OutputLayerAttributes(InOutEm, InEntryPoint, AttributeValue, Name + TEXT("."));
		}
		else
		{
			InOutEm.RootOutput(InEntryPoint, Name, AttributeValue);
		}
	}
}

// Builds the IR graph implementing a layer as a palette of one. The layer root is built as the body of the compute
// stage graph function "MaterialLayer", see BuildMaterialLayerBody. The root calls it with Buffer 0 and the default value
// of each of its other parameters, and outputs each attribute of the result from the compute stage. Unlike a material,
// a layer has no property pins, no Substrate tree and no custom outputs, and nothing the host material would add to its
// outputs. Returns whether the module is still valid.
static bool BuildLayerModule(Private::FTranslation& T, UMaterialFunctionInterface& InLayerRoot, Private::FMaterialLayerBody& OutBody)
{
	if (!Private::CanInitializeEmitter(T))
	{
		return false;
	}

	T.Emitter.Initialize(T.Params, T.BuildUserData);

	FMemMark MemMark { FMemStack::Get() };
	T.Graph.Emplace(T.Emitter, T.Frontend, T.Params.bBreakLoopsPerOutput, /*bInUsesMaterialAttributes*/ true);
	T.Emitter.SetGraph(&T.Graph.GetValue());
	ON_SCOPE_EXIT
	{
		T.Frontend.SetCurrentSource(nullptr);
		T.Emitter.SetGraph(nullptr);
	};

	Private::InitializeBuild(T);
	MaterialTranslation::GetSubstrateTranslator().Initialize(T.Emitter, T.Params);

	if (!Private::BuildMaterialLayerBody(T.Emitter, InLayerRoot, TEXTVIEW("MaterialLayer"), OutBody))
	{
		return false;
	}

	// A poison value carries its own deferred error, which reports when the root outputs are analyzed, so the root
	// outputs it in place of the call.
	const MIR::FValueRef LayerValue = OutBody.Function ? Private::CallMaterialLayerWithDefaults(T.Emitter, OutBody, T.Emitter.ConstantInt(0)) : OutBody.PoisonValue;

	// A body is only called from the stage it is built for, so the attributes are output from the compute stage only.
	const int32 ComputeStageEntryPoint = T.ModuleData.EntryPoints.GetStageEntryPoint(MIR::Stage_Compute);
	if (OutBody.PayloadAggregate != T.Emitter.GetMaterialAttributesAggregate())
	{
		if (LayerValue.IsPoison())
		{
			T.Emitter.RootOutput(ComputeStageEntryPoint, TEXTVIEW("Payload"), LayerValue);
		}
		else
		{
			OutputLayerAttributes(T.Emitter, ComputeStageEntryPoint, LayerValue, FString());
		}
		return !T.Frontend.HasErrors();
	}

	for (const EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
	{
		if (!IsLayerOutputProperty(Property))
		{
			continue;
		}

		const MIR::FValueRef AttributeValue = T.Emitter.Subscript(LayerValue, MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property));
		MaterialTranslation::RequestMaterialPropertyPrecision(AttributeValue, Property);
		T.Emitter.RootOutput(ComputeStageEntryPoint, MaterialAttributesAggregate::GetAttribute(Property)->Name.ToString(), AttributeValue);
	}

	return !T.Frontend.HasErrors();
}

// Reports every read reachable from the return of the layer body InBody that a layer cannot make: a value that declares
// MIR::EGraphProperties::DisabledInLayers, an HLSL function, such as the one of a Custom expression,
// a vertex interpolator, as the layer has no vertex stage to write it from, and the pixel normal (PixelNormalWS), as the
// layer body is one function the material applies the Normal of only after it returns. Graph functions the body calls
// are walked too. The walk follows the uses each value has in the stage of the entry point it is reached from.
static void CheckLayerBodyReads(Private::FTranslation& InOutT, MIR::FFunctionGraph const& InBody)
{
	TSet<MIR::FValue const*> Visited;
	TSet<MIR::FFunction const*> VisitedBodies;
	TArray<TPair<MIR::FValue const*, MIR::EStage>, TInlineAllocator<64>> Stack;

	const auto PushBodyOutputs = [&InOutT, &VisitedBodies, &Stack](MIR::FFunctionGraph const& InFunction)
	{
		bool bAlreadyVisited = false;
		VisitedBodies.Add(&InFunction, &bAlreadyVisited);
		if (bAlreadyVisited)
		{
			return;
		}

		MIR::FModule::FEntryPoint const& EntryPoint = InOutT.Module->GetEntryPoint(InFunction.EntryPointIndex);
		for (MIR::FInstruction const* const Output : EntryPoint.Outputs)
		{
			if (Output)
			{
				Stack.Emplace(static_cast<MIR::FValue const*>(Output), EntryPoint.Stage);
			}
		}
	};

	PushBodyOutputs(InBody);

	while (!Stack.IsEmpty())
	{
		const TPair<MIR::FValue const*, MIR::EStage> Item = Stack.Pop(EAllowShrinking::No);
		MIR::FValue const* const Value = Item.Key;
		const MIR::EStage Stage = Item.Value;

		bool bAlreadyVisited = false;
		Visited.Add(Value, &bAlreadyVisited);
		if (bAlreadyVisited)
		{
			continue;
		}

		if (Value->HasGraphProperties(MIR::EGraphProperties::ReadsPixelNormal))
		{
			InOutT.Frontend.AddError(InOutT.Frontend.FindSource(Value), TEXT("A layer cannot read the pixel normal, such as with PixelNormalWS, the material applies the Normal of the layer only after the layer runs. Read it in the base material and pass it to the layer instead."));
		}

		if (Value->HasGraphProperties(MIR::EGraphProperties::DisabledInLayers))
		{
			InOutT.Frontend.AddError(InOutT.Frontend.FindSource(Value), TEXT("A layer cannot use this expression, a palette stacking several layers cannot compose it. Read it in the base material and pass it to the layer instead."));
		}

		if (MIR::FCall const* const Call = Value->As<MIR::FCall>())
		{
			// MIR cannot see what user code reads, so a palette stacking several layers cannot compose it.
			if (Call->Function->Kind == MIR::FFunctionKind::HLSL)
			{
				InOutT.Frontend.AddError(InOutT.Frontend.FindSource(Value), TEXT("A layer cannot run custom HLSL code, such as a Custom expression."));
			}
			else
			{
				PushBodyOutputs(*static_cast<MIR::FFunctionGraph const*>(Call->Function));
			}
		}
		else if (Value->IsA(MIR::VK_GetVertexInterpolator))
		{
			InOutT.Frontend.AddError(InOutT.Frontend.FindSource(Value), TEXT("A layer cannot use vertex interpolators, it is only evaluated in the compute stage."));
		}

		for (MIR::FValue const* const Use : Value->GetUsesInStage(Stage))
		{
			if (Use)
			{
				Stack.Emplace(Use, Stage);
			}
		}
	}
}

// Analyzes the IR graph built for the layer with the MIR module analyzer, checks what the layer body InLayerBody reads
// (when the body was completed), and collects what the analysis found in the layer table data InOutLayerTableData into
// OutTranslation: the uniforms and the textures they refer to, which the layer owns, and its virtual texture feedback
// count. Returns whether the module is still valid.
static bool AnalyzeLayerModule(Private::FTranslation& T, FMaterialUniformTableData& InOutLayerTableData, MIR::FFunctionGraph const* InLayerBody, FMaterialLayerTranslation& OutTranslation)
{
	checkf(!InOutLayerTableData.IsRoot(), TEXT("A layer is analyzed once its layer table data is built."));

	FMemMark MemMark { FMemStack::Get() };

	const MIR::FModuleAnalysisParams AnalysisParams = Private::MakeModuleAnalysisParams(T);

	MIR::FModuleAnalysisResult Result;
	const bool bAnalyzed = MIR::AnalyzeModule(AnalysisParams, Result);

	// Checked whether the analysis succeeded or not, so a read the layer cannot make is what gets reported.
	if (InLayerBody)
	{
		CheckLayerBodyReads(T, *InLayerBody);
	}

	if (!bAnalyzed || T.Frontend.HasErrors())
	{
		return false;
	}

	MaterialTranslation::RegisterMaterialUniforms(*T.Module, Result, T.Frontend);
	if (T.Frontend.HasErrors())
	{
		return false;
	}

	// Record virtual texture feedback counts from the analyzed graph, per table data.
	MaterialTranslation::GetTextureKindTranslator().PostAnalyze(*T.Module);

	// The layer table data owns its uniform table and its texture index space, the textures of its uniforms were appended
	// as they resolved.
	FMaterialLayerUniformLayout& Layout = OutTranslation.UniformLayout;
	Layout.UniformTable = MoveTemp(InOutLayerTableData.GetUniformTable());
	Layout.ReferencedTextures = MoveTemp(InOutLayerTableData.OwnedReferencedTextures.GetValue());
	Layout.NumVirtualTextureFeedbackRequests = InOutLayerTableData.NumVirtualTextureFeedbackRequests;
	return true;
}

bool Private::HaveSameMaterialLayerUniformLayout(FMaterialUniformTable const& InA, FMaterialUniformTable const& InB)
{
	if (InA.NumPrimitiveFloat4s != InB.NumPrimitiveFloat4s
		|| InA.NumericParameters != InB.NumericParameters
		|| InA.NumericParameterSlots.Num() != InB.NumericParameterSlots.Num()
		|| InA.TextureCollectionParameters.Num() != InB.TextureCollectionParameters.Num()
		|| InA.TextureValues.Num() != InB.TextureValues.Num()
		|| InA.VTStacks.Num() != InB.VTStacks.Num()
		|| InA.UniformValues.Num() != InB.UniformValues.Num())
	{
		return false;
	}

	for (int32 SlotIndex = 0; SlotIndex < InA.NumericParameterSlots.Num(); ++SlotIndex)
	{
		FMaterialUniformParameterEvaluation const& A = InA.NumericParameterSlots[SlotIndex];
		FMaterialUniformParameterEvaluation const& B = InB.NumericParameterSlots[SlotIndex];
		if (A.ParameterIndex != B.ParameterIndex || A.BufferOffset != B.BufferOffset || A.ComponentCount != B.ComponentCount)
		{
			return false;
		}
	}

	for (uint32 TypeIndex = 0; TypeIndex < NumMaterialTextureParameterTypes; ++TypeIndex)
	{
		if (InA.TextureParameters[TypeIndex] != InB.TextureParameters[TypeIndex])
		{
			return false;
		}
	}

	for (int32 ValueIndex = 0; ValueIndex < InA.UniformValues.Num(); ++ValueIndex)
	{
		FMaterialUniformValueInfo const& A = InA.UniformValues[ValueIndex];
		FMaterialUniformValueInfo const& B = InB.UniformValues[ValueIndex];
		if (A.Value != B.Value || A.Element != B.Element || A.SourceIndex != B.SourceIndex || A.BufferOffset != B.BufferOffset)
		{
			return false;
		}
	}

	return InA.PreshaderData == InB.PreshaderData;
}

void Private::CheckMaterialLayerBodyReads(Private::FTranslation& InOutT, Private::FMaterialLayerBody const& InBody)
{
	if (InBody.Function)
	{
		CheckLayerBodyReads(InOutT, *static_cast<MIR::FFunctionGraph const*>(InBody.Function));
	}
}


bool TranslateMaterialLayer(FTranslateMaterialLayerParams const& InParams, FMaterialLayerTranslation& OutTranslation)
{
	// The palette layout check (CheckMaterialLayerPaletteLayouts) also translates layers from inside the translation of a material.
	// When material translation moves off the game thread, this must become thread safe first, or that check asserts here.
	check(IsInGameThread());
	check(InParams.LayerRoot);

	if (InParams.OutCompileErrors)
	{
		InParams.OutCompileErrors->Empty();
	}
	if (InParams.OutErrorExpressions)
	{
		InParams.OutErrorExpressions->Empty();
	}
	OutTranslation = {};

	// Built aside and moved into OutTranslation at the end, so that an owner reporting OutTranslation to the garbage
	// collector never sees it half built.
	FMaterialLayerTranslation Translation;

	MIR::FModule Module;
	Private::FTranslation T{ MakeLayerModuleParams(InParams), Module };

	Private::FMaterialLayerBody LayerBody;
	const bool bTranslated = BuildLayerModule(T, *InParams.LayerRoot, LayerBody)
		&& AnalyzeLayerModule(T, *LayerBody.TableData, static_cast<MIR::FFunctionGraph const*>(LayerBody.Function), Translation);
	if (bTranslated)
	{
		OutTranslation = MoveTemp(Translation);
	}
	else
	{
		T.Feedback.Errors = Private::FormatModuleErrors(T.Frontend);
	}

	Private::PublishTranslationFeedback(MoveTemp(T.Feedback), T.Params, InParams.OutCompileErrors, InParams.OutErrorExpressions);
	return bTranslated;
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
