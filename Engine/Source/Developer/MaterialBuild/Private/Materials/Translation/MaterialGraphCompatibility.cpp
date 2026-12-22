// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Materials/Translation/MaterialGraphCompatibility.h"
#include "Materials/MaterialAggregate.h"
#include "Materials/MaterialAttributeDefinitions.h"
#include "Materials/MaterialAttributesAggregate.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionCustomOutput.h"
#include "MaterialExpressionIO.h"
#include "MaterialShared.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRValues.h"

namespace MaterialTranslation
{

// When Input->Mask is set with MaskR/G/B/A flags that mismatch the connected output's natural mask
// flags, the asset was serialized with a stale mask (see VER_UE4_FIX_REFRACTION_INPUT_MASKING).
// Legacy translation applies the input mask AFTER resolving OutputIndex against the upstream value.
// MIR pre-masks at producer time, so to mirror legacy we re-fetch the unmasked source and apply
// Input->Mask as a swizzle. Returns the remapped value when the legacy mask applies, or the
// original value otherwise.
static MIR::FValue* ApplyLegacyComponentMask(FMaterialGraph& Graph, FExpressionInput const* Input, FExpressionOutput const* Output, FMaterialGraph::FExpressionBuild& Producer, MIR::FValue* Value)
{
	if (!Value || !Output || Input->Mask == 0)
	{
		return Value;
	}

	const bool bMatchesNaturalMask =
		Output->Mask == Input->Mask &&
		Output->MaskR == Input->MaskR &&
		Output->MaskG == Input->MaskG &&
		Output->MaskB == Input->MaskB &&
		Output->MaskA == Input->MaskA;

	if (bMatchesNaturalMask)
	{
		return Value;
	}

	MIR::FValue** PreMaskValue = FMaterialGraph::FExpressionBuild::Find(Producer.PreMaskOutputValues, Output);
	if (!PreMaskValue)
	{
		return Value;
	}

	MIR::FSwizzleMask SwizzleMask{(bool)Input->MaskR, (bool)Input->MaskG, (bool)Input->MaskB, (bool)Input->MaskA};
	if (SwizzleMask.NumComponents <= 0)
	{
		return Value;
	}

	// Guard against a pathological producer that registered a value too narrow
	// for the requested channels, which would produce FInvalid out of Swizzle.
	int32 MaxComponentIndex = 0;
	for (int32 SwizzleIndex = 0; SwizzleIndex < SwizzleMask.NumComponents; ++SwizzleIndex)
	{
		MaxComponentIndex = FMath::Max(MaxComponentIndex, (int32)SwizzleMask.Components[SwizzleIndex]);
	}
	const TOptional<MIR::FPrimitive> PreMaskPrimitive = (*PreMaskValue)->Type.AsPrimitive();
	if (PreMaskPrimitive && PreMaskPrimitive->NumComponents() > MaxComponentIndex)
	{
		return Graph.Emitter.Swizzle(MIR::FValueRef{*PreMaskValue, Input}, SwizzleMask);
	}
	return Value;
}

// A graph can loop at the granularity of whole values while no output depends on itself, e.g. an aggregate with a
// pin fed by another slot of that same aggregate. When allowed, the on-demand expressions with several outputs on
// the cycle switch to one build per requested output, so each can request only the variant of its inputs that output
// needs, and the traversal restarts keeping built work. Returns false when there is nothing new to switch, meaning
// the loop is real.
bool Private::TryBreakLoop(FMaterialGraph& Graph, int32 CycleTargetBuild)
{
	if (!Graph.bBreakLoopsPerOutput)
	{
		return false;
	}

	bool bAddedAny = false;
	auto AddIfSplittable = [&Graph, &bAddedAny](UMaterialExpression* Expression)
	{
		if (Expression->GetBuildParams().bOnDemandInputRequest && Expression->GetOutputs().Num() > 1)
		{
			bool bAlreadyInSet = false;
			Graph.PerOutputExpressions.Add(Expression, &bAlreadyInSet);
			bAddedAny |= !bAlreadyInSet;
		}
	};

	// The cycle is the target plus the expressions still building above its last stack entry, see FormatCycle.
	AddIfSplittable(Graph.Builds[CycleTargetBuild].Key.Expression);
	const int32 TargetIndex = Graph.ExpressionStack.FindLast(CycleTargetBuild);
	for (int32 Index = TargetIndex + 1; TargetIndex != INDEX_NONE && Index < Graph.ExpressionStack.Num(); ++Index)
	{
		const FMaterialGraph::FExpressionBuild& Build = Graph.Builds[Graph.ExpressionStack[Index]];
		if (Build.State == FMaterialGraph::EExpressionBuildState::Building)
		{
			AddIfSplittable(Build.Key.Expression);
		}
	}

	// In-flight builds may be waiting on keys that now resolve per output, so they get discarded once
	// BuildTopExpression unwinds, see RestartTraversal.
	Graph.bRestartTraversal = bAddedAny;
	return bAddedAny;
}

// Whether some producers are built under keys only their consumer knows, per output or per attribute slice.
bool Private::HasSplitExpressions(const FMaterialGraph& Graph)
{
	return !Graph.PerOutputExpressions.IsEmpty() || !Graph.PerAttributeExpressions.IsEmpty();
}

// Logs once per material when an expression split per attribute is read for different attributes. Legacy compiles an
// expression not producing MaterialAttributes once, for the first attribute reaching it, and shares the result with
// the others, so this is where the results may differ.
static void ReportAttributeDivergence(FMaterialGraph& Graph, UMaterialExpression* Expression, int32 OutputIndex, FMaterialSubgraphContext* Context, int32 AttributeIndex)
{
	if (Expression->IsResultMaterialAttributes(OutputIndex, {}))
	{
		return;
	}

	// Custom output slots share MP_CustomOutput, so read their stage from their own definition.
	EShaderFrequency Frequency = SF_Pixel;
	const EMaterialProperty Property = MaterialAttributesAggregate::AttributeIndexToMaterialProperty(AttributeIndex);
	if (Property != MP_CustomOutput)
	{
		Frequency = FMaterialAttributeDefinitions::GetShaderFrequency(Property);
	}
	else if (const FMaterialCustomOutputAttributeDefinition* CustomAttribute = FMaterialAttributeDefinitions::GetCustomAttribute(MaterialAttributesAggregate::Get()->Attributes[AttributeIndex].Name.ToString()))
	{
		Frequency = CustomAttribute->ShaderFrequency;
	}

	const int32 FirstAttributeIndex = Graph.FirstAttributeIndices.FindOrAdd({ Expression, Context, Frequency }, AttributeIndex);
	if (FirstAttributeIndex != AttributeIndex && !Graph.bReportedAttributeDivergence)
	{
		Graph.bReportedAttributeDivergence = true;
		UE_LOGF(LogMaterial, Display, "Compatibility mode: '%ls' reads a MaterialAttributes value as a primitive and feeds several attributes. Each gets its own attribute, legacy gives them all the first one it compiles.", *Expression->GetPathName());
	}
}

// Whether Reader takes a MaterialAttributes value flowing into Input as a primitive. Inputs declaring MaterialAttributes
// keep the whole value, and so do the inputs of unknown type of an expression producing MaterialAttributes, which
// passes it through (reroutes, switches).
static bool ReadsMaterialAttributesAsPrimitive(Private::FInputReader Reader, const FExpressionInput* Input)
{
	if (!Reader.Expression)
	{
		return false;
	}

	if (Reader.InputIndex == INDEX_NONE)
	{
		for (FExpressionInputIterator It{ Reader.Expression }; It; ++It)
		{
			if (It.Input == Input)
			{
				Reader.InputIndex = It.Index;
				break;
			}
		}

		// Not one of its own inputs, e.g. a named reroute usage reading its declaration's.
		if (Reader.InputIndex == INDEX_NONE)
		{
			return false;
		}
	}

	// Operand inputs, such as the If comparison operands (A, B), also accept MaterialAttributes, but read them as
	// primitives whatever the expression outputs.
	if (Reader.InputIndex < Reader.Expression->GetBuildParams().NumPrimitiveOperandInputs)
	{
		return true;
	}

	// An input also accepting other types keeps it whole only if the expression passes it through (layer blends).
	const EMaterialValueType Type = Reader.Expression->GetInputValueType(Reader.InputIndex);
	if (Type == MCT_MaterialAttributes)
	{
		return false;
	}
	if (Type & (MCT_MaterialAttributes | MCT_Unknown))
	{
		for (int32 OutputIndex = 0; OutputIndex < Reader.Expression->GetOutputs().Num(); ++OutputIndex)
		{
			if (Reader.Expression->IsResultMaterialAttributes(OutputIndex, {}))
			{
				return false;
			}
		}
	}
	return true;
}

// Outcome of TrySplitPerAttribute.
enum class ESplitPerAttribute : uint8
{
	Split,       // The traversal restarts, the read gets its attribute once rebuilt per attribute.
	NoAttribute, // Read by a custom output, which legacy compiles with no current attribute.
	Fallback,    // Not read by an attribute pin, or already split.
};

// Splits the expressions in flight from the current one back to the attribute pin reading them (a Make or Set
// MaterialAttributes pin, or a material property pin) per attribute, restarting the traversal like TryBreakLoop.
static ESplitPerAttribute TrySplitPerAttribute(FMaterialGraph& Graph)
{
	// Walk the in-flight ancestors (Building entries, see FormatCycle) up to the reading attribute pin.
	TArray<UMaterialExpression*, TInlineAllocator<16>> Path;
	bool bFoundAttributePin = false;
	bool bReadByCustomOutput = false;
	for (int32 Index = Graph.ExpressionStack.Num() - 1; Index >= 0; --Index)
	{
		const FMaterialGraph::FExpressionBuild& Build = Graph.Builds[Graph.ExpressionStack[Index]];
		if (Build.State != FMaterialGraph::EExpressionBuildState::Building)
		{
			continue;
		}
		UMaterialExpression* Expression = Build.Key.Expression;
		if (Expression->GetBuildParams().bHasAttributePins)
		{
			bFoundAttributePin = true;
			break;
		}
		// A custom output generating its own source (the vertex interpolator) passes its input on like any other
		// expression, so only the others end the walk.
		UMaterialExpressionCustomOutput* CustomOutput = Cast<UMaterialExpressionCustomOutput>(Expression);
		if (CustomOutput && !CustomOutput->HasCustomSourceOutput())
		{
			bReadByCustomOutput = true;
			break;
		}
		Path.Add(Expression);
	}

	// Reaching the root of a MaterialAttributes material or layer, split the root output per attribute too.
	// Layer roots do not split per attribute (keep whole fallback); only materials with MaterialAttributes do.
	if (!bFoundAttributePin && !bReadByCustomOutput && Graph.bUsesMaterialAttributes)
	{
		if (Graph.RootContext->Function)
		{
			return ESplitPerAttribute::Fallback;
		}
		Graph.bSplitRootMaterialAttributes = true;
	}

	// A custom output reads the default build, which has no attribute. The path is still split, so attribute pins
	// sharing it do not reuse that build.

	bool bAddedAny = false;
	for (UMaterialExpression* Expression : Path)
	{
		bool bAlreadyInSet = false;
		Graph.PerAttributeExpressions.Add(Expression, &bAlreadyInSet);
		bAddedAny |= !bAlreadyInSet;
	}

	// In-flight builds may be waiting on keys that now resolve per attribute, see RestartTraversal.
	Graph.bRestartTraversal |= bAddedAny;
	if (bAddedAny)
	{
		return ESplitPerAttribute::Split;
	}
	return bReadByCustomOutput ? ESplitPerAttribute::NoAttribute : ESplitPerAttribute::Fallback;
}

// Compatibility mode: legacy compiles one material attribute at a time, and a MaterialAttributes producer yields the
// attribute being compiled to whatever reads it. So when Reader takes the MaterialAttributes Value as a primitive, read
// the attribute of the attribute pin (AttributePinIndex) or of the slice the current expression is built for. Outside
// a slice, split per attribute, or select EmissiveColor like legacy does when compiling no attribute (node preview).
TOptional<MIR::FValue*> Private::ReadMaterialAttributesInPrimitiveSocket(FMaterialGraph& Graph, const FExpressionInput* Input, MIR::FValue* Value, Private::FInputReader Reader, int32 AttributePinIndex)
{
	// Most values are not aggregates, test that first.
	const MIR::FAggregate* Aggregate = Value ? Value->Type.AsAggregate() : nullptr;
	if (!Aggregate || Aggregate != GetMaterialAttributesAggregate(*Graph.Module) || !ReadsMaterialAttributesAsPrimitive(Reader, Input))
	{
		return Value;
	}

	// A scope the translator declares is built whole, with no attribute slice to read and no attribute pin of the
	// material to split up to, so the value stays as it is for its reader to handle, as in the Standard profile.
	if (Graph.IsInTranslatorScope())
	{
		return Value;
	}

	int32 AttributeIndex = AttributePinIndex != INDEX_NONE ? AttributePinIndex : int32(Graph.Current.Variant) - 1;
	if (AttributeIndex == INDEX_NONE)
	{
		switch (TrySplitPerAttribute(Graph))
		{
			case ESplitPerAttribute::Split:
				return {};
			case ESplitPerAttribute::NoAttribute:
				return nullptr;
			case ESplitPerAttribute::Fallback:
				AttributeIndex = MaterialAttributesAggregate::MaterialPropertyToAttributeIndex(MP_EmissiveColor);
				break;
		}
	}

	// Null for an unassigned custom output slot, like legacy compiling an unconnected attribute pin.
	MIR::FValue* Attribute = Graph.Emitter.Subscript(MIR::FValueRef{ Value, Input }, AttributeIndex);
	return Attribute;
}

// Discards the in-flight builds, keeping everything already built. The build loops re-request their roots once the
// stack is empty, which traverses the graph again with the new per-output expressions.
void Private::RestartTraversal(FMaterialGraph& Graph)
{
	for (int32 BuildIndex : Graph.ExpressionStack)
	{
		FMaterialGraph::FExpressionBuild& Build = Graph.Builds[BuildIndex];
		if (Build.State != FMaterialGraph::EExpressionBuildState::Built)
		{
			Build.State = FMaterialGraph::EExpressionBuildState::Unvisited;
		}
	}
	Graph.ExpressionStack.Reset();
	Graph.bRestartTraversal = false;
}

// Compatibility mode: the variant to build Expression, split per attribute, in. An attribute pin reads it in the pin's
// own slice, see ReadMaterialAttributesInPrimitiveSocket, other requests inherit the slice of the expression reading it.
static uint64 GetPerAttributeVariant(FMaterialGraph& Graph, UMaterialExpression* Expression, int32 OutputIndex, FMaterialSubgraphContext* Context, uint64 Variant, int32 AttributePinIndex)
{
	if (AttributePinIndex != INDEX_NONE)
	{
		Variant = uint64(AttributePinIndex) + 1;
	}
	if (Variant != 0)
	{
		ReportAttributeDivergence(Graph, Expression, OutputIndex, Context, int32(Variant) - 1);
	}
	return Variant;
}

void Private::SetSplitKey(FMaterialGraph& Graph, FMaterialGraph::FExpressionKey& Key, int32 OutputIndex, uint64 Variant, int32 AttributePinIndex)
{
	if (Graph.PerAttributeExpressions.Contains(Key.Expression))
	{
		Key.Variant = GetPerAttributeVariant(Graph, Key.Expression, OutputIndex, Key.Context, Variant, AttributePinIndex);
	}
	if (Graph.PerOutputExpressions.Contains(Key.Expression) && Key.Expression->GetBuildParams().bOnDemandInputRequest)
	{
		Key.RequestedOutput = OutputIndex;
	}
}

TOptional<MIR::FValue*> Private::ReadBuiltValue(FMaterialGraph& Graph, const FExpressionInput* Input, const FExpressionOutput* Output, FMaterialGraph::FExpressionBuild& Producer, MIR::FValue* Value, int32 AttributePinIndex, bool bWhole)
{
	Value = ApplyLegacyComponentMask(Graph, Input, Output, Producer, Value);
	if (bWhole)
	{
		return Value;
	}
	return Private::ReadMaterialAttributesInPrimitiveSocket(Graph, Input, Value, Private::FInputReader{ Graph.Current.Expression }, AttributePinIndex);
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
