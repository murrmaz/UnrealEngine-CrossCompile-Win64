// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialLayerTranslationPrivate.h"

#if WITH_EDITOR

#include "DataDrivenShaderPlatformInfo.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialLayerSlotTable.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialTranslator_MIR.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRExtern.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRValues.h"
#include "RHIDefinitions.h"
#include "ShaderPlatformConfig.h"

namespace MaterialTranslation
{

// The slot of the slot table given as argument, unpacked: { LayerCase, LayerBuffer, BlendCase, BlendBuffer }. The
// vectors of the slot table are separate uniforms, so the slot is selected among all of them. In a shader that cannot
// reach layer buffers every slot selects no layer, so that such a shader runs none.
struct FMaterialLayerSlotExtern
{
	MIR::FExternInfo GetInfo() const
	{
		return {
			.Name = TEXTVIEW("MaterialLayerSlot"),
			.Type = MIR::FType::MakeIntVector(4),
			.Flags = MIR::EExternFlags::ZeroDifferentials | MIR::EExternFlags::Pure,
		};
	}

	void Analyze(MIR::FExternAnalysisContext& Context)
	{
		for (int32 VectorIndex = 0; VectorIndex < UE::MaterialLayers::SlotTableNumVectors; ++VectorIndex)
		{
			ReadPackedUniform(Context, EMaterialUniformSourceKind::MaterialLayerSlotTable, nullptr, 0, VectorIndex);
		}
	}

	void AnalyzeInStage(MIR::FExternAnalysisContext& Context, MIR::EStage Stage)
	{
		Context.CheckStage(Stage, MIR::EStageMask::PixelAndCompute, TEXT("The material layer slot table"));
	}

	void ToHLSL(MIR::FExternPrinterHLSL& Printer) const
	{
		Printer << TEXTVIEW("DL_SelectSlot(") << Printer.Arg(0);
		for (int32 VectorIndex = 0; VectorIndex < UE::MaterialLayers::SlotTableNumVectors; ++VectorIndex)
		{
			Printer << TEXTVIEW(", ") << GetPackedUniform(Printer, EMaterialUniformSourceKind::MaterialLayerSlotTable, nullptr, 0, VectorIndex);
		}
		Printer << TEXTVIEW(")");
	}
};

// Returns whether the layers of a palette set the attribute of a material property. These are the attributes of the
// surface a layer shades. The attributes that select how the material renders (opacity mask, pixel depth offset,
// shading model, world position offset and so on) always come from the material itself.
static bool IsMaterialLayerOutputProperty(const EMaterialProperty InProperty)
{
	switch (InProperty)
	{
		case MP_BaseColor:
		case MP_Metallic:
		case MP_Specular:
		case MP_Roughness:
		case MP_EmissiveColor:
		case MP_Normal:
		case MP_AmbientOcclusion:
		case MP_SubsurfaceColor:
		case MP_CustomData0:
		case MP_CustomData1:
			return true;
		default:
			return false;
	}
}

// Returns the MaterialAttributes value InInput with the attributes the pixel stage does not compute, such as the world
// position offset, set to their default. The layers run in the compute stage and return none of them, so a value only
// another stage can compute must not reach them.
static MIR::FValueRef MakeLayerStackInput(FMaterialEmitter& InOutEm, MIR::FAggregate const* InAttributesAggregate, MIR::FValueRef InInput)
{
	const MIR::FValueRef Defaults = InOutEm.DefaultMaterialAttributes();
	TArray<MIR::FAttributeAssignment, TInlineAllocator<16>> Assignments;
	for (const EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
	{
		if (FMaterialAttributeDefinitions::GetShaderFrequency(Property) == SF_Pixel)
		{
			continue;
		}

		const int32 AttributeIndex = MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property);
		Assignments.Add({ .Name = InAttributesAggregate->Attributes[AttributeIndex].Name, .Value = InOutEm.Subscript(Defaults, AttributeIndex) });
	}
	return InOutEm.Aggregate(InAttributesAggregate, InInput, Assignments);
}

// Returns InInput with the value InStacked has in the compute stage: each attribute, down to the attributes of nested
// aggregates, is the one of InInput in the vertex and pixel stages and the one of InStacked in the compute stage.
static MIR::FValueRef TakeFromComputeStage(FMaterialEmitter& InOutEm, MIR::FValueRef InInput, MIR::FValueRef InStacked)
{
	MIR::FAggregate const* const Aggregate = InInput->Type.AsAggregate();
	if (!Aggregate)
	{
		return InOutEm.StageSwitch(InInput->Type, InInput, InInput, InStacked);
	}

	TArray<MIR::FAttributeAssignment, TInlineAllocator<16>> Assignments;
	for (int32 AttributeIndex = 0; AttributeIndex < Aggregate->Attributes.Num(); ++AttributeIndex)
	{
		// An optional attribute nothing set has no value, and stays unset.
		const MIR::FValueRef InputAttribute = InOutEm.Subscript(InInput, AttributeIndex);
		const MIR::FValueRef StackedAttribute = InOutEm.Subscript(InStacked, AttributeIndex);
		if (!InputAttribute || !StackedAttribute)
		{
			continue;
		}
		Assignments.Add({ .Name = Aggregate->Attributes[AttributeIndex].Name, .Value = TakeFromComputeStage(InOutEm, InputAttribute, StackedAttribute) });
	}
	return InOutEm.Aggregate(Aggregate, InInput, Assignments);
}


// The stack is a loop over the slots of the slot table. Each iteration selects the layer of its slot among the layers
// of the palette, and for every slot but the first the blend of its slot among the blends, see MaterialLayerSlotTable.h.
// Each selection is a switch, one case per layer or blend, not a chain of branches: a branch over MaterialAttributes
// splits per attribute, so one call feeds the arms of several branches and is placed in their common parent, the loop
// body, where every layer would run at every slot. A switch selects its value whole and places each call in its case.
// The loop has no exit condition, so it does not make the control flow of the layers divergent. The cases of a switch
// are divergent blocks to the analysis, which does not see through the calls: the layers may use screen-space
// derivatives because the selectors come from the slot table, which is the same in every pixel of a draw.
MIR::FValueRef EmitMaterialLayerDispatch(FMaterialEmitter& InOutEm, UE::MaterialLayers::FLayerSignature const& InSignature, MIR::FAggregate const* InPayloadAggregate, MIR::FValueRef InInput, MIR::FValueRef InReadOnly, MIR::FAggregate const* InReadOnlyAggregate)
{
	if (!Private::EnsureMaterialLayerPaletteBuilt(InOutEm, InSignature))
	{
		return InOutEm.GetInvalid();
	}

	Private::FMaterialLayerPaletteBuild const* const Palette = InOutEm.BuildUserData().Get<Private::FMaterialLayerPaletteBuild>();
	if (!Palette || !Palette->bBodiesBuilt || Palette->Layers.IsEmpty())
	{
		return {};
	}

	// Calls the layer or blend InBody with its buffer and its payloads, and the read-only value when it reads one.
	const auto CallBody = [&InOutEm, InPayloadAggregate, InReadOnly, InReadOnlyAggregate](Private::FMaterialLayerBody const& InBody, MIR::FValueRef InBuffer, MIR::FValueRef InPayload, MIR::FValueRef InTop) -> MIR::FValueRef
	{
		if (InBody.PayloadAggregate != InPayloadAggregate)
		{
			return InOutEm.Errorf(TEXT("A layer of the material layer palette is not over the aggregate of the Dynamic Layers expression."));
		}

		TArray<MIR::FValueRef, TInlineAllocator<4>> Arguments;
		Arguments.Add(InBuffer);
		Arguments.Add(InPayload);
		if (InBody.bIsBlend)
		{
			Arguments.Add(InTop);
		}
		if (InBody.ReadOnlyAggregate)
		{
			if (InBody.ReadOnlyAggregate != InReadOnlyAggregate)
			{
				return InOutEm.Errorf(TEXT("A layer of the material layer palette reads a read-only value the Dynamic Layers expression does not provide."));
			}
			Arguments.Add(InReadOnly);
		}
		return InOutEm.Call(InBody.Function, Arguments);
	};

	const MIR::FType PayloadType = MIR::FType::MakeAggregate(InPayloadAggregate);
	const MIR::FValueRef Running = InOutEm.LoopIterationValue(PayloadType);
	const MIR::FValueRef SlotIndex = InOutEm.LoopIterationIndex(Running);
	const MIR::FValueRef Slot = InOutEm.Extern<FMaterialLayerSlotExtern>({}, SlotIndex);
	const MIR::FValueRef LayerCase = InOutEm.Subscript(Slot, 0);
	const MIR::FValueRef LayerBuffer = InOutEm.Subscript(Slot, 1);
	const MIR::FValueRef BlendCase = InOutEm.Subscript(Slot, 2);
	const MIR::FValueRef BlendBuffer = InOutEm.Subscript(Slot, 3);

	// One case per layer of the palette. A slot selecting none, as an empty one does, keeps the running value.
	TArray<MIR::FValueRef, TInlineAllocator<16>> LayerCases;
	for (Private::FMaterialLayerBody const& Layer : Palette->Layers)
	{
		LayerCases.Add(CallBody(Layer, LayerBuffer, Running, {}));
	}
	const MIR::FValueRef LayerValue = InOutEm.Switch(LayerCase, LayerCases, Running, MIR::ESelectionControlHint::DontFlatten);

	// The first slot has nothing to blend its layer with, and a slot running no layer blends nothing. A case is never negative.
	const MIR::FValueRef bRunsLayer = InOutEm.LessThan(LayerCase, InOutEm.ConstantInt(Palette->Layers.Num()));
	const MIR::FValueRef bBlends = InOutEm.And(bRunsLayer, InOutEm.NotEquals(SlotIndex, InOutEm.ConstantInt(0)));
	const MIR::FValueRef BlendSelector = InOutEm.Select(bBlends, BlendCase, InOutEm.ConstantInt(static_cast<int32>(UE::MaterialLayers::InvalidCase)));

	// One case per blend of the palette. A slot selecting none replaces the running value with the result of its layer.
	TArray<MIR::FValueRef, TInlineAllocator<16>> BlendCases;
	for (Private::FMaterialLayerBody const& Blend : Palette->Blends)
	{
		BlendCases.Add(CallBody(Blend, BlendBuffer, Running, LayerValue));
	}
	const MIR::FValueRef Next = InOutEm.Switch(BlendSelector, BlendCases, LayerValue, MIR::ESelectionControlHint::DontFlatten);

	// The number of slots stacked is only known at runtime, so the loop is not unrolled.
	MIR::FAggregate const* const Aggregate = InOutEm.GetMaterialAttributesAggregate();
	const MIR::FValueRef StackInput = InPayloadAggregate == Aggregate ? MakeLayerStackInput(InOutEm, Aggregate, InInput) : InInput;
	const MIR::FValueRef Stacked = InOutEm.Loop(Running, StackInput, InOutEm.ConstantInt(UE::MaterialLayers::MaxSlots), Next, {}, MIR::ELoopControlHint::DontUnroll);
	if (Stacked.IsNullOrPoison())
	{
		return Stacked;
	}

	// A layer is only built for the compute stage, so the other stages keep the input. Every attribute of an aggregate
	// of the material comes from the stack, what the material does with each is its own business.
	if (InPayloadAggregate != Aggregate)
	{
		return TakeFromComputeStage(InOutEm, InInput, Stacked);
	}

	// Of the attributes of a material, only the ones IsMaterialLayerOutputProperty names do.
	TArray<MIR::FAttributeAssignment, TInlineAllocator<16>> Assignments;
	for (const EMaterialProperty Property : MaterialAttributesAggregate::GetMaterialProperties())
	{
		if (!IsMaterialLayerOutputProperty(Property))
		{
			continue;
		}

		const int32 AttributeIndex = MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(Property);
		MIR::FAggregateAttribute const& Attribute = Aggregate->Attributes[AttributeIndex];
		const MIR::FValueRef InputAttribute = InOutEm.Subscript(InInput, AttributeIndex);
		Assignments.Add({ .Name = Attribute.Name, .Value = InOutEm.StageSwitch(Attribute.Type, InputAttribute, InputAttribute, InOutEm.Subscript(Stacked, AttributeIndex)) });
	}
	return InOutEm.Aggregate(Aggregate, InInput, Assignments);
}

bool SupportsMaterialLayerDispatch(EShaderPlatform InShaderPlatform)
{
	return FDataDrivenShaderPlatformInfo::GetSupportsBindless(InShaderPlatform)
		&& IsBindlessEnabledForAnyGraphics(FShaderPlatformConfig::GetBindlessConfiguration(InShaderPlatform));
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
