// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Materials/Translation/MaterialFrontend.h"
#include "Algo/AnyOf.h"

#if WITH_EDITOR

#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialModuleData.h"
#include "Materials/Translation/MaterialUniforms.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRTypes.h"
#include "MIR/MIRUtils.h"
#include "MIR/MIRValues.h"
#include "Materials/MaterialExpression.h"

using FValueContextInsight = FMaterialInsights::FValueContextInsight;
using FValueOriginInsight = FMaterialInsights::FValueOriginInsight;
using FConnectionInsight = FMaterialInsights::FConnectionInsight;

const FMaterialInsights::FValueContextInsight* FMaterialFrontend::InternContext(const FValueContextInsight* Parent, const UMaterialExpression* SubgraphExpression, int32 ScopeIndex, FName ScopeName)
{
	FValueContextInsight Prototype;
	Prototype.Parent = Parent;
	Prototype.SubgraphExpression = SubgraphExpression;
	Prototype.ScopeIndex = ScopeIndex;
	Prototype.ScopeName = ScopeName;

	if (const FValueContextInsight* const* Existing = ValueContextInsightSet.Find(&Prototype))
	{
		return *Existing;
	}

	auto Node = MIR::MemStackAlloc<FValueContextInsight>(Insights->Allocator);
	Node->Parent = Parent;
	Node->SubgraphExpression = SubgraphExpression;
	Node->ScopeIndex = ScopeIndex;
	Node->ScopeName = ScopeName;
	ValueContextInsightSet.Add(Node);

	return Node;
}

const FMaterialInsights::FValueOriginInsight* FMaterialFrontend::InternOriginInsight(UMaterialExpression* OriginExpression, const FValueContextInsight* Context)
{
	FValueOriginInsight Prototype;
	Prototype.OriginExpression = OriginExpression;
	Prototype.Context = Context;

	if (const FValueOriginInsight* const* Existing = ValueOriginInsightSet.Find(&Prototype))
	{
		return *Existing;
	}

	auto Node = MIR::MemStackAlloc<FValueOriginInsight>(Insights->Allocator);
	Node->OriginExpression = OriginExpression;
	Node->Context = Context;
	ValueOriginInsightSet.Add(Node);

	return Node;
}

FMaterialFrontend::FMaterialFrontend(MIR::FModule& InModule, FMaterialInsights* InInsights, FMaterialModuleData const& InModuleData)
	: Module(InModule)
	, Insights(InInsights)
	, ModuleData(InModuleData)
{
	// ConnectionInsightsData runs parallel to the connection insights.
	checkf(!Insights || Insights->ConnectionInsights.IsEmpty(), TEXT("Material insights must be empty when a translation starts."));
}

void FMaterialFrontend::OnSubgraphContextCreated(const FMaterialSubgraphContext* Context, const FMaterialSubgraphContext* ParentContext, const UMaterialExpression* SubgraphExpression, int32 ScopeIndex, FName ScopeName)
{
	if (!Insights)
	{
		return;
	}

	const FValueContextInsight* ParentInsight = ContextKeyToInsight.FindRef(ParentContext);

	// The root scope has no node. Every other scope has one, a scope the translator declares too (null SubgraphExpression,
	// see FMaterialGraph::DeclareScope), told apart from its siblings by its name.
	const FValueContextInsight* ContextInsight = ParentContext ? InternContext(ParentInsight, SubgraphExpression, ScopeIndex, ScopeName) : nullptr;

	ContextKeyToInsight.Add(Context, ContextInsight);
}

const FValueOriginInsight* FMaterialFrontend::InternOrigin(UMaterialExpression* OriginExpression, const FMaterialSubgraphContext* Context)
{
	if (!Insights)
	{
		return nullptr;
	}

	const FValueContextInsight* ContextInsight = ContextKeyToInsight.FindRef(Context);
	return InternOriginInsight(OriginExpression, ContextInsight);
}

const FMaterialValueSource* FMaterialFrontend::FindOrAddSource(UMaterialExpression* Expression, const FMaterialSubgraphContext* Context)
{
	FMaterialValueSource*& Source = Sources.FindOrAdd({ Expression, Context });
	if (!Source)
	{
		Source = new (Module.GetAllocator().Alloc(sizeof(FMaterialValueSource), alignof(FMaterialValueSource))) FMaterialValueSource{};
		Source->Expression = Expression;
		Source->Subgraph = Context;
		Source->OriginInsight = InternOrigin(Expression, Context);
	}
	return Source;
}

const FMaterialValueSource* FMaterialFrontend::FindSource(const MIR::FValue* Value) const
{
	// Map the emissions logged since the last call. The first one of each value wins.
	for (; NumValueSourcesMapped < EmittedValueSources.Num(); ++NumValueSourcesMapped)
	{
		const TPair<const MIR::FValue*, const FMaterialValueSource*>& Emission = EmittedValueSources[NumValueSourcesMapped];
		ValueSources.FindOrAdd(Emission.Key, Emission.Value);
	}
	return ValueSources.FindRef(Value);
}

void FMaterialFrontend::AddError(const FMaterialValueSource* Source, FStringView Message, uint32 ReportIndex)
{
	if (Errors.ContainsByPredicate([Source, Message](const FError& Error) { return Error.Source == Source && Message.Equals(Error.Message, ESearchCase::CaseSensitive); }))
	{
		return;
	}
	Errors.Add({ Source, FString(Message), ReportIndex });
}

FString FMaterialFrontend::FormatError(FStringView Message, TConstArrayView<const void*> Tags)
{
	// Value source tags are inputs of the expression being built.
	UMaterialExpression* Expression = CurrentSource ? CurrentSource->Expression : nullptr;
	TArray<FString, TInlineAllocator<4>> InputNames;
	for (const void* Tag : Tags)
	{
		const FName InputName = MaterialTranslation::Private::SlowFindInputName(Expression, static_cast<const FExpressionInput*>(Tag));
		if (!InputName.IsNone())
		{
			InputNames.AddUnique(FString::Printf(TEXT("'%s'"), *InputName.ToString()));
		}
	}

	if (InputNames.IsEmpty())
	{
		return FString(Message);
	}
	if (InputNames.Num() == 1)
	{
		return FString::Printf(TEXT("From expression input %s: %.*s"), *InputNames[0], Message.Len(), Message.GetData());
	}
	const FString LastInputName = InputNames.Pop();
	return FString::Printf(TEXT("From expression inputs %s and %s: %.*s"), *FString::Join(InputNames, TEXT(", ")), *LastInputName, Message.Len(), Message.GetData());
}

FString FMaterialFrontend::GetSourceName(const void* Tag) const
{
	const FName InputName = MaterialTranslation::Private::SlowFindInputName(CurrentSource ? CurrentSource->Expression : nullptr, static_cast<const FExpressionInput*>(Tag));
	return InputName.IsNone() ? FString() : FString::Printf(TEXT("input '%s'"), *InputName.ToString());
}

FString FMaterialFrontend::GetUniformName(const MIR::FValue* Uniform) const
{
	const FMaterialUniformSource* Source = ModuleData.FindUniformSource(Uniform);
	return Source && !Source->ParameterInfo.Name.IsNone() ? Source->ParameterInfo.Name.ToString() : FString();
}

void FMaterialFrontend::ReportError(FStringView Message, const MIR::FValue* Value, uint32 ReportIndex)
{
	AddError(Value ? FindSource(Value) : CurrentSource, Message, ReportIndex);
}

void FMaterialFrontend::OnValueEmitted(const MIR::FValue* Value)
{
	// Keep the first expression a value is emitted for. Values the translator synthesizes at root (e.g. the default material
	// attributes) take the first expression reusing them, so errors about them name a node.
	if (CurrentSource && CurrentSource->Expression)
	{
		EmittedValueSources.Emplace(Value, CurrentSource);
	}

	if (Insights && CurrentSource && CurrentSource->OriginInsight)
	{
		Insights->ValueOriginInsights.AddUnique(Value, CurrentSource->OriginInsight);
	}
}

void FMaterialFrontend::OnOperatorScalarized(const MIR::FValue* VectorResult, const MIR::FValue* ScalarResult)
{
	if (Insights)
	{
		ScalarizedOperators.Add(VectorResult, ScalarResult);
	}
}

void FMaterialFrontend::OnUniformParameterAllocated(FName ParameterName, int32 ComponentOffset, MIR::EScalarKind ScalarKind, int32 NumComponents)
{
	if (!Insights)
	{
		return;
	}

	FMaterialInsights::FUniformParameterAllocationInsight ParamInsight;
	ParamInsight.ComponentsCount = NumComponents;
	ParamInsight.ParameterName = ParameterName;

	if (ScalarKind == MIR::EScalarKind::Boolean)
	{
		// Bool offsets are bit-packed: component_slot * 32 + bit_position.
		uint32 ComponentSlot = ComponentOffset / 32;
		ParamInsight.BufferSlotIndex = ComponentSlot / 4;
		ParamInsight.BufferSlotOffset = ComponentSlot % 4;
		ParamInsight.BitOffset = ComponentOffset % 32;
		ParamInsight.ComponentType = FMaterialInsights::FUniformBufferSlotComponentType::CT_Bool;
	}
	else
	{
		ParamInsight.BufferSlotIndex = ComponentOffset / 4;
		ParamInsight.BufferSlotOffset = ComponentOffset % 4;

		switch (ScalarKind)
		{
			case MIR::EScalarKind::Integer: ParamInsight.ComponentType = FMaterialInsights::FUniformBufferSlotComponentType::CT_Int; break;
			case MIR::EScalarKind::Float:   ParamInsight.ComponentType = FMaterialInsights::FUniformBufferSlotComponentType::CT_Float; break;
			case MIR::EScalarKind::Double:  ParamInsight.ComponentType = FMaterialInsights::FUniformBufferSlotComponentType::CT_LWC; break;
			default: UE_MIR_UNREACHABLE();
		}
	}

	Insights->UniformParameterAllocationInsights.Push(ParamInsight);
}

// Follows the ScalarizedOperators remapping to the value that does the actual work, or returns Value unchanged.
static const MIR::FValue* ResolveScalarizedOperator(const TMap<const MIR::FValue*, const MIR::FValue*>& ScalarizedOperators, const MIR::FValue* Value)
{
	while (const MIR::FValue* const* ScalarResult = ScalarizedOperators.Find(Value))
	{
		Value = *ScalarResult;
	}
	return Value;
}

void FMaterialFrontend::OnConnection(const UObject* InputObject, int32 InputIndex, const UMaterialExpression* OutputExpression, int32 OutputIndex, const MIR::FValue* OutputValue, const MIR::FValue* ConsumerValue)
{
	if (!Insights || !OutputValue || OutputValue->Type.IsPoison() || !OutputExpression)
	{
		return;
	}

	FConnectionInsight Insight {
		.InputObject = InputObject,
		.OutputExpression = OutputExpression,
		.InputIndex = InputIndex,
		.OutputIndex = OutputIndex,
		.ValueType = OutputValue->Type.ToValueType(),
		.bIsHalf = false,		// Resolved by FinalizeConnectionInsights after the analyzer's precision passes.
	};

	Insights->ConnectionInsights.Push(Insight);
	ConnectionInsightsData.Push({ OutputValue, ConsumerValue });
}

// Whether Value resolved a precision of its own that a wire can be colored from.
static bool HasOwnPrecision(const MIR::FValue* Value)
{
	if (!Value)
	{
		return false;
	}

	// The Analysis_Half flag is only conclusive if the analyzer actually reached this value.  Values go unvisited
	// whenever their subgraph didn't survive to the final module, generally due to operator folding.
	if (!EnumHasAnyFlags(Value->Flags, MIR::EValueFlags::AnalyzedInAllStagesMask))
	{
		return false;
	}

	// Constants are analyzed but have no precision of their own to report: they are precision-polymorphic and
	// adopt whatever the consumer needs.  The forward pass doesn't attempt to set precision on these.
	if (Value->IsConstant())
	{
		return false;
	}

	return true;
}

// Resolves the precision a wire should be colored at from the value that consumes it, for producers that carry no
// precision of their own.  Returns false when the consumer can't answer either, leaving the wire unresolved.
//
// This mirrors the consumer precision scope FEntryPointCodeGen::LowerInstruction pushes onto its operands, so the
// color matches what the operand is actually emitted at rather than guessing.
static bool TryGetPrecisionFromConsumer(const MIR::FValue* Consumer, bool& bOutIsHalf)
{
	if (!Consumer || !EnumHasAnyFlags(Consumer->Flags, MIR::EValueFlags::AnalyzedInAllStagesMask))
	{
		return false;
	}

	// A constant consumer imposes nothing -- it forwards its own enclosing scope, which isn't recorded here.
	if (Consumer->IsConstant())
	{
		return false;
	}

	// Texture reads pin their operands to full regardless of the precision the read itself resolved to.
	if (!MIR::ConsumerImposesPrecisionOnOperands(Consumer))
	{
		bOutIsHalf = false;
		return true;
	}

	// A half consumer only reads its operands as half when at least one of its operands is already half.
	bOutIsHalf = Consumer->HasFlags(MIR::EValueFlags::Analysis_Half | MIR::EValueFlags::Analysis_HalfOperand);
	return true;
}

void FMaterialFrontend::FinalizeConnectionInsights()
{
	if (!Insights)
	{
		return;
	}

	TArray<FConnectionInsight>& ConnectionInsights = Insights->ConnectionInsights;
	const int32 Count = ConnectionInsights.Num();
	checkSlow(Count == ConnectionInsightsData.Num());

	for (int32 Index = 0; Index < Count; ++Index)
	{
		const MIR::FValue* Producer = ConnectionInsightsData[Index].Output;
		if (!Producer)
		{
			continue;
		}

		// A value computed in a loop body depends on the scope of the loop in some entry point. Resolved through scalarization,
		// as the splat wrapper of a scalarized operator may be dead while the operator underneath it is live.
		if (const MIR::FInstruction* ProducerInstr = MIR::AsInstruction(ResolveScalarizedOperator(ScalarizedOperators, Producer)))
		{
			ConnectionInsights[Index].bInLoop = Algo::AnyOf(ProducerInstr->Linkage, [](const MIR::FInstructionLinkage& Linkage) { return Linkage.ScopeMask != 0; });
		}

		// A producer with no precision of its own may just be the splat wrapper a scalarized operator returned, in
		// which case the scalar operator underneath it is the value that really carries this wire.
		if (!HasOwnPrecision(Producer))
		{
			Producer = ResolveScalarizedOperator(ScalarizedOperators, Producer);
		}

		if (HasOwnPrecision(Producer))
		{
			ConnectionInsights[Index].bIsHalf = Producer->HasFlags(MIR::EValueFlags::Analysis_Half);
			continue;
		}

		// The producing value can't answer, so the wire carries whatever precision its consumer emits it at.
		// Resolved through scalarization unconditionally: a scalarized consumer never reads its operands through the
		// splat wrapper, so the wrapper's own precision would describe the wrong instruction.
		bool bInheritedIsHalf = false;
		if (TryGetPrecisionFromConsumer(ResolveScalarizedOperator(ScalarizedOperators, ConnectionInsightsData[Index].Consumer), bInheritedIsHalf))
		{
			ConnectionInsights[Index].bIsHalf = bInheritedIsHalf;
			ConnectionInsights[Index].bPrecisionInherited = true;
			continue;
		}

		ConnectionInsights[Index].bPrecisionUnresolved = true;
	}

	// Side-tables have served their purpose.
	ConnectionInsightsData.Empty();
	ScalarizedOperators.Empty();
}

bool FMaterialFrontend::FValueOriginInsightKeyFuncs::Matches(KeyInitType A, KeyInitType B)
{
	return A->OriginExpression == B->OriginExpression && A->Context == B->Context;
}

uint32 FMaterialFrontend::FValueOriginInsightKeyFuncs::GetKeyHash(KeyInitType Key)
{
	return HashCombineFast(GetTypeHash(Key->OriginExpression), GetTypeHash(Key->Context));
}

bool FMaterialFrontend::FValueContextInsightKeyFuncs::Matches(KeyInitType A, KeyInitType B)
{
	return A->Parent == B->Parent && A->SubgraphExpression == B->SubgraphExpression && A->ScopeIndex == B->ScopeIndex && A->ScopeName == B->ScopeName;
}

uint32 FMaterialFrontend::FValueContextInsightKeyFuncs::GetKeyHash(KeyInitType Key)
{
	return HashCombineFast(HashCombineFast(HashCombineFast(GetTypeHash(Key->Parent), GetTypeHash(Key->SubgraphExpression)), GetTypeHash(Key->ScopeIndex)), GetTypeHash(Key->ScopeName));
}


namespace MaterialTranslation
{

// Finds the expression input index. Although the implementation has O(n) complexity, it is only used for error reporting.
static int32 SlowFindExpressionInputIndex(UMaterialExpression* Expression, const FExpressionInput* InInput)
{
	for (FExpressionInputIterator It{ Expression }; It; ++It)
	{
		if (It.Input == InInput)
		{
			return It.Index;
		}
	}
	return -1;
}

FName Private::SlowFindInputName(UMaterialExpression* Expression, const FExpressionInput* InInput)
{
	if (!Expression)
	{
		return FName{};
	}
	int32 InputIndex = SlowFindExpressionInputIndex(Expression, InInput);
	return InputIndex != INDEX_NONE ? Expression->GetInputName(InputIndex) : FName{};
}

} // namespace MaterialTranslation

#endif // WITH_EDITOR
