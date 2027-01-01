// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_EDITOR

#include "Materials/Translation/MaterialGraph.h"
#include "Materials/Translation/MaterialGraphCompatibility.h"
#include "Materials/Translation/MaterialFrontend.h"
#include "Materials/Translation/MaterialExpressionHelpers.h"
#include "Algo/Reverse.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialExpressionFunctionInput.h"
#include "Materials/MaterialExpressionMaterialFunctionCall.h"
#include "Materials/MaterialExpressionNamedReroute.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Materials/MaterialFunctionInterfaceEditorFunctions.h"
#include "MaterialExpressionIO.h"
#include "MIR/MIREmitter.h"
#include "MIR/MIRValues.h"
#include "UObject/Package.h"

// Allocates a subgraph context into Allocator, with default inputs and outputs and its input insight bits.
static FMaterialSubgraphContext* CreateSubgraphContext(FMemStackBase& Allocator, UMaterialExpression* InSubgraphExpression, FMaterialSubgraphContext* InParent, FName InName, int32 InNumInputs, int32 InNumOutputs)
{
	FMaterialSubgraphContext* Ctx = new (Allocator.Alloc(sizeof(FMaterialSubgraphContext), alignof(FMaterialSubgraphContext))) FMaterialSubgraphContext{};
	Ctx->SubgraphExpression = InSubgraphExpression;
	Ctx->Parent = InParent;
	Ctx->Name = InName;

	if (InNumInputs > 0)
	{
		Ctx->NumInputs = InNumInputs;
		Ctx->Inputs = (FMaterialSubgraphContext::FInput*) Allocator.Alloc(sizeof(FMaterialSubgraphContext::FInput) * InNumInputs, alignof(FMaterialSubgraphContext::FInput));
		for (int32 InputIndex = 0; InputIndex < InNumInputs; ++InputIndex)
		{
			new (&Ctx->Inputs[InputIndex]) FMaterialSubgraphContext::FInput{};
		}

		const int32 NumInputBitFieldPages = (InNumInputs + 63) / 64;
		Ctx->InputInsightsBitField = (uint64*) Allocator.Alloc(sizeof(uint64) * NumInputBitFieldPages, alignof(uint64));
		FMemory::Memzero(Ctx->InputInsightsBitField, sizeof(uint64) * NumInputBitFieldPages);
	}

	if (InNumOutputs > 0)
	{
		Ctx->NumOutputs = InNumOutputs;
		Ctx->Outputs = (FMaterialSubgraphContext::FOutput*) Allocator.Alloc(sizeof(FMaterialSubgraphContext::FOutput) * InNumOutputs, alignof(FMaterialSubgraphContext::FOutput));
		for (int32 OutputIndex = 0; OutputIndex < InNumOutputs; ++OutputIndex)
		{
			new (&Ctx->Outputs[OutputIndex]) FMaterialSubgraphContext::FOutput{};
		}
	}
	return Ctx;
}

// Allocates the context of the scope Declaration describes. Its inputs read their connections and its outputs come from
// its own expressions: what refers to a nested scope is bound by the caller once every nested scope exists.
static FMaterialSubgraphContext* CreateSubgraphContext(FMemStackBase& Allocator, UMaterialExpression* InSubgraphExpression, FMaterialSubgraphContext* InParent, const FMaterialSubgraphDeclaration& Declaration)
{
	FMaterialSubgraphContext* Ctx = CreateSubgraphContext(Allocator, InSubgraphExpression, InParent, Declaration.Name, Declaration.Inputs.Num(), Declaration.Outputs.Num());
	Ctx->ParameterOwner = Declaration.ParameterOwner;
	Ctx->Function = Declaration.Function;
	Ctx->OutputPrecision = Declaration.OutputPrecision;
	Ctx->bOwnsStaticParameters = Declaration.bOwnsStaticParameters;

	for (int32 InputIndex = 0; InputIndex < Declaration.Inputs.Num(); ++InputIndex)
	{
		Ctx->Inputs[InputIndex].Connection = Declaration.Inputs[InputIndex].Connection;
		Ctx->Inputs[InputIndex].Reader = Declaration.Inputs[InputIndex].Reader;
		Ctx->Inputs[InputIndex].BoundValue = Declaration.Inputs[InputIndex].BoundValue;
	}

	for (int32 OutputIndex = 0; OutputIndex < Declaration.Outputs.Num(); ++OutputIndex)
	{
		Ctx->Outputs[OutputIndex].Expression = Declaration.Outputs[OutputIndex].Expression;
		Ctx->Outputs[OutputIndex].OutputIndex = Declaration.Outputs[OutputIndex].OutputIndex;
		Ctx->Outputs[OutputIndex].Context = Ctx;
	}
	return Ctx;
}

namespace MaterialTranslation
{

bool Private::IsSubgraphCall(const FMaterialSubgraphContext& Subgraph)
{
	return Subgraph.Parent != nullptr;
}

FString Private::FormatSubgraphCallChain(const FMaterialSubgraphContext* Subgraph)
{
	// Collect the subgraph calls inner-most first, then print them in reverse to get the call sequence.
	TArray<const FMaterialSubgraphContext*, TInlineAllocator<8>> Chain;
	for (const FMaterialSubgraphContext* Context = Subgraph; Context; Context = Context->Parent)
	{
		if (Private::IsSubgraphCall(*Context))
		{
			Chain.Add(Context);
		}
	}

	FString Result;
	for (int32 Index = Chain.Num() - 1; Index >= 0; --Index)
	{
		if (Index != Chain.Num() - 1)
		{
			Result.Append(TEXT(" -> "));
		}
		FMaterialSubgraphContext const* const Call = Chain[Index];
		Result.Append(Call->Name.IsNone() && Call->SubgraphExpression ? Call->SubgraphExpression->GetName() : Call->Name.ToString());
	}
	return Result;
}

} // namespace MaterialTranslation

// Makes the build at BuildIndex the expression build in progress: errors and new values are attributed to its expression.
static void EnterExpression(FMaterialGraph& Graph, int32 BuildIndex)
{
	FMaterialGraph::FExpressionBuild& Build = Graph.Builds[BuildIndex];
	if (!Build.Source)
	{
		Build.Source = Graph.Frontend->FindOrAddSource(Build.Key.Expression, Build.Key.Context);
	}
	Graph.Current = Build.Key;
	Graph.CurrentBuild = BuildIndex;
	Graph.Frontend->SetCurrentSource(Build.Source);
}

// Outcome of trying to push an expression build onto the build stack.
enum class EPushResult : uint8
{
	Pushed,  // First time seen, or surfaced from deeper in the stack: now on top.
	Pending, // Already on top, a sibling input just pushed it.
	Cycle,   // One of the ancestors of the current build: the graph loops back on itself.
	Built,   // Done: the value is ready to read from the outputs of the build.
};

// Enqueues the build of Key for building if it isn't already known, and classifies the
// result for the caller, distinguishing already-built deps, ancestors (cycles), and fresh
// pushes. A Queued entry deep in the stack is re-pushed so it surfaces before the caller
// resumes; only Building entries represent true ancestors. OutBuildIndex is the index of the build in Builds.
static EPushResult PushDependencyOnStack(FMaterialGraph& Graph, const FMaterialGraph::FExpressionKey& Key, int32& OutBuildIndex)
{
	using EExpressionBuildState = FMaterialGraph::EExpressionBuildState;
	int32& BuildIndex = Graph.BuildIndices.FindOrAdd(Key, INDEX_NONE);
	if (BuildIndex == INDEX_NONE)
	{
		BuildIndex = Graph.Builds.Num();
		Graph.Builds.AddDefaulted_GetRef().Key = Key;
	}
	OutBuildIndex = BuildIndex;

	FMaterialGraph::FExpressionBuild& Build = Graph.Builds[OutBuildIndex];
	switch (Build.State)
	{
		case EExpressionBuildState::Built:
			return EPushResult::Built;

		case EExpressionBuildState::Building:
			// True ancestor, currently inside Build above us on the stack.
			return EPushResult::Cycle;

		case EExpressionBuildState::Queued:
			// Already pending on the stack but not yet entered.
			if (!Graph.ExpressionStack.IsEmpty() && Graph.ExpressionStack.Last() == OutBuildIndex)
			{
				// Already at the top, a sibling input request just pushed it.
				return EPushResult::Pending;
			}
			// Lower in the stack (pushed by an earlier sibling of an ancestor). Push a duplicate
			// so it becomes the new top and gets processed before we resume; the older entry is
			// reaped when it next reaches the top, by which point its state will be Built.
			Graph.ExpressionStack.Push(OutBuildIndex);
			return EPushResult::Pushed;

		default:
			Build.State = EExpressionBuildState::Queued;
			Graph.ExpressionStack.Push(OutBuildIndex);
			return EPushResult::Pushed;
	}
}

// Formats the cycle as a callstack: error Expression, then its consumers walked outward, closed back on the target.
static FString FormatCycle(const FMaterialGraph& Graph, int32 CycleTargetBuild)
{
	const FMaterialGraph::FExpressionKey& CycleTarget = Graph.Builds[CycleTargetBuild].Key;
	auto FormatExpressionLine = [](int32 CycleIndex, const FMaterialGraph::FExpressionKey& Key) -> FString
	{
		const int32 ChopCount = FCString::Strlen(TEXT("MaterialExpression"));
		const FString& ClassName = Key.Expression->GetClass()->GetName();
		FString Line = FString::Printf(TEXT("[%d] %s"), CycleIndex, *ClassName + ChopCount);

		if (Key.Variant != 0)
		{
			Line.Appendf(TEXT(" [Variant %llu]"), Key.Variant);
		}
		if (Key.RequestedOutput != INDEX_NONE)
		{
			Line.Appendf(TEXT(" [Output %d]"), Key.RequestedOutput);
		}

		const FString CallChain = MaterialTranslation::Private::FormatSubgraphCallChain(Key.Context);
		if (!CallChain.IsEmpty())
		{
			Line.Appendf(TEXT(" (CalledFrom: %s)"), *CallChain);
		}
		return Line;
	};

	const TArray<int32>& ExpressionStack = Graph.ExpressionStack;
	const int32 TargetIndex = ExpressionStack.Find(CycleTargetBuild);

	int32 CycleIndex = 0;
	FString Result = TEXT("\n");
	Result.Append(FormatExpressionLine(CycleIndex++, CycleTarget));

	if (TargetIndex == INDEX_NONE)
	{
		return Result;
	}

	// Only Building entries are real ancestors; Queued entries are siblings on the stack.
	for (int32 Index = ExpressionStack.Num() - 1; Index > TargetIndex; --Index)
	{
		const FMaterialGraph::FExpressionBuild& Build = Graph.Builds[ExpressionStack[Index]];
		if (Build.State == FMaterialGraph::EExpressionBuildState::Building)
		{
			Result.Append(TEXT("\n"));
			Result.Append(FormatExpressionLine(CycleIndex++, Build.Key));
		}
	}

	Result.Append(TEXT("\n"));
	Result.Append(FormatExpressionLine(CycleIndex, CycleTarget));
	return Result;
}

// The value an expression produced, used as the precision fallback for the wires feeding into it: an operand that
// carries no precision of its own is emitted at whatever precision its consumer resolved to.  Only valid once the
// expression's Build() has bound its outputs.  The fallback generally applies to constants (which adopt the precision
// of their counterpart in a math op), and folded operations (such as adding a zero constant or multiplying by one),
// where the precision of the input provides no signal, due to being optimized out, and therefore similarly adopts
// the precision of its counterpart.
//
// An expression doesn't record which of its outputs consumed which of its inputs, so the first bound output stands
// in for all of them.  That's exact for the single-output nodes this typically applies to (math ops, ComponentMask,
// AppendVector) and an approximation for multi-output ones.
static MIR::FValue* FindExpressionConsumerValue(FMaterialGraph& Graph, UMaterialExpression* Expression)
{
	if (Graph.CurrentBuild == INDEX_NONE)
	{
		return nullptr;
	}
	FMaterialGraph::FExpressionBuild& Build = Graph.Builds[Graph.CurrentBuild];
	for (FExpressionOutput& Output : Expression->GetOutputs())
	{
		MIR::FValue** ValuePtr = FMaterialGraph::FExpressionBuild::Find(Build.OutputValues, &Output);
		if (ValuePtr && *ValuePtr && !(*ValuePtr)->IsInvalid())
		{
			return *ValuePtr;
		}
	}
	return nullptr;
}

// Records a single connection insight for an expression input that has a built value flowing into it.
// Resolves through subgraph output mappings, mirroring the producer side of RequestInputValue.
// ConsumerValue may be null, in which case a producer with no precision of its own leaves the wire unresolved.
static void PushInputConnectionInsight(FMaterialGraph& Graph, const UObject* InputObject, const FExpressionInput* Input, int32 InputIndex, const MIR::FValue* ConsumerValue)
{
	const int32 OutputIndex = Input->GetConnectedOutputIndex();
	if (OutputIndex == INDEX_NONE || !Input->Expression)
	{
		return;
	}

	// Once a loop was broken or an expression split per attribute, producers can be built per variant or per output under
	// keys only their consumer knows (see RequestInputValue), so use the value the expression read from this input while
	// being built.
	if (MaterialTranslation::Private::HasSplitExpressions(Graph))
	{
		if (MIR::FValue** ValuePtr = Graph.BuiltInputValues.Find(Input))
		{
			Graph.Frontend->OnConnection(InputObject, InputIndex, Input->Expression, OutputIndex, *ValuePtr, ConsumerValue);
		}
		return;
	}

	UMaterialExpression* Expression = Input->Expression;
	int32 CurrentOutputIndex = OutputIndex;
	FExpressionOutput* Output = Expression->GetOutput(CurrentOutputIndex);

	// Resolve through subgraph output mappings if the connected expression declares a subgraph.
	FMaterialSubgraphContext* Context = Graph.Current.Context;
	FMaterialSubgraphContext* SubgraphCtx;
	while (MIR::Find(Graph.SubgraphContexts, { Expression, Context }, SubgraphCtx)
		&& CurrentOutputIndex < SubgraphCtx->NumOutputs
		&& SubgraphCtx->Outputs[CurrentOutputIndex].Expression)
	{
		const FMaterialSubgraphContext::FOutput& Mapping = SubgraphCtx->Outputs[CurrentOutputIndex];
		Expression = Mapping.Expression;
		CurrentOutputIndex = Mapping.OutputIndex;
		Output = Expression->GetOutput(CurrentOutputIndex);
		Context = Mapping.Context;
	}

	const int32* BuildIndex = Graph.BuildIndices.Find({ Expression, Context });
	if (MIR::FValue** ValuePtr = BuildIndex ? FMaterialGraph::FExpressionBuild::Find(Graph.Builds[*BuildIndex].OutputValues, Output) : nullptr)
	{
		Graph.Frontend->OnConnection(InputObject, InputIndex, Input->Expression, OutputIndex, *ValuePtr, ConsumerValue);
	}
}

// Adds an expression connection insight to the MaterialInsights instance, if any.
static void PushExpressionConnectionInsights(FMaterialGraph& Graph, UMaterialExpression* Expression)
{
	if (!Graph.Frontend->IsCollectingInsights() || Graph.Current.Context != Graph.RootContext)
	{
		return;
	}

	// Subgraph expressions (e.g. function calls) get their input pin insights from
	// RequestSubgraphInputValue, ignore them here as they haven't been built yet.
	bool bIsExpressionSubgraph = Graph.SubgraphContexts.Contains({ Expression, Graph.Current.Context });
	if (bIsExpressionSubgraph)
	{
		return;
	}

	// This runs after Build(), so the expression's outputs are bound and can serve as the precision fallback for
	// any input whose own value was folded away or is a constant.
	MIR::FValue* ConsumerValue = FindExpressionConsumerValue(Graph, Expression);

	// Go over all expression inputs and emit the connection insights for those that have a value coming in.
	for (FExpressionInputIterator It{ Expression }; It; ++It)
	{
		PushInputConnectionInsight(Graph, Expression, It.Input, It.Index, ConsumerValue);
	}

	// Named Reroute Usages can reference a Declaration node without a direct input wire, so we need to treat those as
	// virtual inputs, and record insights for the parent Declaration.  Without this, pins/wires feeding into a
	// Declaration don't have any color.  Deduped so a declaration referenced by several usages records the edge once.
	if (UMaterialExpressionNamedRerouteUsage* Usage = ::Cast<UMaterialExpressionNamedRerouteUsage>(Expression))
	{
		UMaterialExpressionNamedRerouteDeclaration* Declaration = Usage->Declaration;
		if (Declaration && !Graph.RerouteDeclarationInsightsRecorded.Contains(Declaration))
		{
			Graph.RerouteDeclarationInsightsRecorded.Add(Declaration);

			// The usage's output is a verbatim passthrough of the declaration's input, so the usage's value is
			// also the consumer of that edge.
			PushInputConnectionInsight(Graph, Declaration, &Declaration->Input, /*InputIndex*/ 0, ConsumerValue);
		}
	}
}

FMaterialGraph::FMaterialGraph(MIR::FEmitter& InEmitter, FMaterialFrontend& InFrontend, bool bInBreakLoopsPerOutput, bool bInUsesMaterialAttributes)
	: Emitter(InEmitter)
	, Module(&InEmitter.GetModule())
	, ContextAllocator(InEmitter.GetModule().GetAllocator())
	, Frontend(&InFrontend)
	, bBreakLoopsPerOutput(bInBreakLoopsPerOutput)
	, bUsesMaterialAttributes(bInUsesMaterialAttributes)
{
	// Root scope for values emitted at the material level.
	RootContext = CreateSubgraphContext(ContextAllocator, nullptr, nullptr, NAME_None, 0, 0);
	Frontend->OnSubgraphContextCreated(RootContext, nullptr, nullptr, 0, NAME_None);
	Current.Context = RootContext;
}

void FMaterialGraph::ResetToRootScope()
{
	EnterScope(RootContext);
}

void FMaterialGraph::EnterScope(FMaterialSubgraphContext* InScope)
{
	Current = FExpressionKey{ nullptr, InScope };
	CurrentBuild = INDEX_NONE;
	Frontend->SetCurrentSource(Frontend->FindOrAddSource(nullptr, InScope));
}

FMaterialGraph::FScopedTraversal::FScopedTraversal(FMaterialGraph& InGraph)
	: Graph(InGraph)
	, SavedCurrent(InGraph.Current)
	, SavedCurrentBuild(InGraph.CurrentBuild)
	, bSavedRequestsInputsOnDemand(InGraph.bCurrentRequestsInputsOnDemand)
	, SavedBuiltInputValues(MoveTemp(InGraph.BuiltInputValues))
	, SavedExpressionStack(MoveTemp(InGraph.ExpressionStack))
	, SavedSource(InGraph.Frontend->GetCurrentSource())
{
	InGraph.BuiltInputValues.Reset();
	InGraph.ExpressionStack.Reset();
	InGraph.bCurrentRequestsInputsOnDemand = false;
	InGraph.ResetToRootScope();
}

FMaterialGraph::FScopedTraversal::~FScopedTraversal()
{
	Graph.Current = SavedCurrent;
	Graph.CurrentBuild = SavedCurrentBuild;
	Graph.bCurrentRequestsInputsOnDemand = bSavedRequestsInputsOnDemand;
	Graph.BuiltInputValues = MoveTemp(SavedBuiltInputValues);
	Graph.ExpressionStack = MoveTemp(SavedExpressionStack);
	Graph.Frontend->SetCurrentSource(SavedSource);
	Graph.Emitter.ResetState();
}

FMaterialSubgraphContext* FMaterialGraph::DeclareScope(const FMaterialSubgraphDeclaration& Declaration, FMaterialSubgraphContext* InParent)
{
	checkf(Declaration.NestedScopes.IsEmpty() && Declaration.OutputNestedScopes.IsEmpty(),
		TEXT("Subgraph scope '%s' is declared by the translator and declares nested scopes."), *Declaration.Name.ToString());

	FMaterialSubgraphContext* const Parent = InParent ? InParent : RootContext;
	FMaterialSubgraphContext* const Scope = CreateSubgraphContext(ContextAllocator, nullptr, Parent, Declaration);
	Frontend->OnSubgraphContextCreated(Scope, Parent, nullptr, 0, Declaration.Name);
	return Scope;
}

void FMaterialGraph::BindOutput(const FExpressionOutput* Output, MIR::FValue* Value)
{
	if (CurrentBuild != INDEX_NONE)
	{
		FExpressionBuild::Bind(Builds[CurrentBuild].OutputValues, Output, Value);
	}
}

void FMaterialGraph::BindUnboundOutputs(MIR::FValue* Value)
{
	if (CurrentBuild != INDEX_NONE)
	{
		FExpressionBuild& Build = Builds[CurrentBuild];
		for (const FExpressionOutput& Output : Current.Expression->GetOutputs())
		{
			if (!FExpressionBuild::Find(Build.OutputValues, &Output))
			{
				Build.OutputValues.Emplace(&Output, Value);
			}
		}
	}
}

void FMaterialGraph::BindPreMaskOutputs(MIR::FValue* Value)
{
	if (CurrentBuild != INDEX_NONE)
	{
		FExpressionBuild& Build = Builds[CurrentBuild];
		for (const FExpressionOutput& Output : Current.Expression->GetOutputs())
		{
			FExpressionBuild::Bind(Build.PreMaskOutputValues, &Output, Value);
		}
	}
}

// Resolves the value output OutputIndex of Expression produces in Context, resolving through the subgraph scopes the
// expression declares. Pushes the producer and returns an empty TOptional when it is not built yet. Input is the
// connection the value is read through, null when it is read as the output of a nested scope. See
// FMaterialGraph::RequestInputValue for AttributePinIndex and bWhole.
static TOptional<MIR::FValue*> RequestOutputValue(FMaterialGraph& Graph, UMaterialExpression* Expression, int32 OutputIndex, FMaterialSubgraphContext* Context, uint64 Variant, const FExpressionInput* Input, int32 AttributePinIndex, bool bWhole)
{
	int32 CurrentOutputIndex = OutputIndex;
	FExpressionOutput* Output = Expression->GetOutput(CurrentOutputIndex);

	// Resolve through possible chain of registered subgraph scopes. A single expression may be the entry point of a nested subgraph.
	// Without iteration here the second level would appear as a built expression with no output value. That would cause the build loop to stop too early.
	FMaterialSubgraphContext* SubgraphCtx;
	while (MIR::Find(Graph.SubgraphContexts, { Expression, Context }, SubgraphCtx))
	{
		if (CurrentOutputIndex >= SubgraphCtx->NumOutputs)
		{
			// Subgraph scope exists but output index is out of range, stale connection.
			// Builder-level resolution: no value slot to flow a deferred error through, so
			// report unconditionally in every profile, like the cycle error below.
			Graph.Frontend->AddError(Graph.Frontend->FindOrAddSource(Expression, Context), FString::Printf(TEXT("Subgraph expression '%s': invalid output index %d."), *Expression->GetName(), CurrentOutputIndex));
			break;
		}
		const FMaterialSubgraphContext::FOutput& OutputMapping = SubgraphCtx->Outputs[CurrentOutputIndex];
		if (!OutputMapping.Expression)
		{
			break;
		}
		Expression         = OutputMapping.Expression;
		Output             = OutputMapping.Expression->GetOutput(OutputMapping.OutputIndex);
		Context            = OutputMapping.Context;
		CurrentOutputIndex = OutputMapping.OutputIndex;
	}

	// Only an on-demand expression chooses which inputs it reads, so only it can build a variant. Any other expression's
	// default build serves every request.
	FMaterialGraph::FExpressionKey Key{ Expression, Context, Expression->GetBuildParams().bOnDemandInputRequest ? Variant : 0 };
	if (Graph.Emitter.IsCompatibilityMode())
	{
		MaterialTranslation::Private::SetSplitKey(Graph, Key, CurrentOutputIndex, Variant, AttributePinIndex);
	}
	int32 BuildIndex;
	switch (PushDependencyOnStack(Graph, Key, BuildIndex))
	{
		case EPushResult::Cycle:
			if (MaterialTranslation::Private::TryBreakLoop(Graph, BuildIndex))
			{
				return {};
			}
			Graph.Frontend->AddError(Graph.Frontend->FindOrAddSource(Expression, Context), FString::Printf(TEXT("Loop detected in material expression graph involving this expression. Cycle: %s"), *FormatCycle(Graph, BuildIndex)));
			return Graph.Emitter.GetInvalid();

		case EPushResult::Built:
		{
			FMaterialGraph::FExpressionBuild& Producer = Graph.Builds[BuildIndex];
			MIR::FValue** ValuePtr = FMaterialGraph::FExpressionBuild::Find(Producer.OutputValues, Output);
			MIR::FValue* Value = ValuePtr ? *ValuePtr : nullptr;

			if (Input && ValuePtr && Graph.Frontend->IsCollectingInsights() && MaterialTranslation::Private::HasSplitExpressions(Graph))
			{
				Graph.BuiltInputValues.Add(Input, *ValuePtr);
			}

			if (Input && Graph.Emitter.IsCompatibilityMode())
			{
				return MaterialTranslation::Private::ReadBuiltValue(Graph, Input, Output, Producer, Value, AttributePinIndex, bWhole);
			}

			return Value;
		}

		default:
			return {};
	}
}

TOptional<MIR::FValue*> FMaterialGraph::RequestInputValue(const FExpressionInput* Input, uint64 Variant, int32 AttributePinIndex, bool bWhole)
{
	if (bRestartTraversal)
	{
		return {};
	}

	if (!Input->Expression)
	{
		return nullptr;
	}

	UMaterialExpression* Expression = Input->Expression;
	const int32 OutputIndex = Input->GetConnectedOutputIndex();

	// A function call whose function failed to load has no outputs, so the stale link would silently read as unconnected.
	if (!Expression->GetOutput(OutputIndex) && Expression->GetOutputs().IsEmpty())
	{
		FString Message = FString::Printf(TEXT("Input is connected to '%s', which has no outputs (Missing Material Function?)."), *Expression->GetName());
		MaterialTranslation::AppendMissingPackageDependencies(Expression, Message);
		MIR::FValue* Error = Emitter.Error(Message);
		return Error;
	}

	return RequestOutputValue(*this, Expression, OutputIndex, Current.Context, Variant, Input, AttributePinIndex, bWhole);
}

void FMaterialGraph::DeclareSubgraph(const FMaterialSubgraphDeclaration& Declaration)
{
	// A subgraph is instantiated once per (expression, parent context) whatever builds of the expression request it. Once
	// declared, RequestInputValue resolves through the scope to the inner expressions and never pushes the declaring
	// expression again, but two builds can queue it before either has built. Keep the first scope so that values
	// bound under it stay reachable.
	if (SubgraphContexts.Contains({ Current.Expression, Current.Context }))
	{
		return;
	}

	checkf(Declaration.OutputNestedScopes.IsEmpty() || Declaration.OutputNestedScopes.Num() == Declaration.Outputs.Num(),
		TEXT("A subgraph declaration names the nested scope of %d outputs but has %d outputs."), Declaration.OutputNestedScopes.Num(), Declaration.Outputs.Num());

	FMaterialSubgraphContext* Ctx = CreateSubgraphContext(ContextAllocator, Current.Expression, Current.Context, Declaration);
	SubgraphContexts.Add({ Current.Expression, Current.Context }, Ctx);
	Frontend->OnSubgraphContextCreated(Ctx, Current.Context, Current.Expression, 0, Declaration.Name);

	// The nested scopes share the declaring expression, so their position tells their insights apart.
	TArray<FMaterialSubgraphContext*, TInlineAllocator<16>> NestedContexts;
	NestedContexts.Reserve(Declaration.NestedScopes.Num());
	for (int32 NestedIndex = 0; NestedIndex < Declaration.NestedScopes.Num(); ++NestedIndex)
	{
		const FMaterialSubgraphDeclaration& NestedDeclaration = Declaration.NestedScopes[NestedIndex];
		checkf(NestedDeclaration.NestedScopes.IsEmpty() && NestedDeclaration.OutputNestedScopes.IsEmpty(),
			TEXT("Nested subgraph scope %d ('%s') declares nested scopes of its own."), NestedIndex, *NestedDeclaration.Name.ToString());

		FMaterialSubgraphContext* NestedCtx = CreateSubgraphContext(ContextAllocator, Current.Expression, Ctx, NestedDeclaration);
		Frontend->OnSubgraphContextCreated(NestedCtx, Ctx, Current.Expression, NestedIndex + 1, NestedDeclaration.Name);
		NestedContexts.Add(NestedCtx);
	}

	// Bind what refers to a nested scope, now that all of them exist.
	for (int32 NestedIndex = 0; NestedIndex < NestedContexts.Num(); ++NestedIndex)
	{
		TConstArrayView<FMaterialSubgraphInput> NestedInputs = Declaration.NestedScopes[NestedIndex].Inputs;
		for (int32 InputIndex = 0; InputIndex < NestedInputs.Num(); ++InputIndex)
		{
			const FMaterialSubgraphInput& NestedInput = NestedInputs[InputIndex];
			if (NestedInput.NestedScope != INDEX_NONE)
			{
				checkf(NestedContexts.IsValidIndex(NestedInput.NestedScope),
					TEXT("Input %d of nested subgraph scope %d reads nested scope %d, of %d."), InputIndex, NestedIndex, NestedInput.NestedScope, NestedContexts.Num());
				checkf(NestedInput.NestedScopeOutputIndex >= 0,
					TEXT("Input %d of nested subgraph scope %d reads output %d of nested scope %d."), InputIndex, NestedIndex, NestedInput.NestedScopeOutputIndex, NestedInput.NestedScope);
				FMaterialSubgraphContext::FInput& ContextInput = NestedContexts[NestedIndex]->Inputs[InputIndex];
				ContextInput.Connection = nullptr;
				ContextInput.NestedScope = NestedContexts[NestedInput.NestedScope];
				ContextInput.NestedScopeOutputIndex = NestedInput.NestedScopeOutputIndex;
			}
		}
	}

	for (int32 InputIndex = 0; InputIndex < Declaration.Inputs.Num(); ++InputIndex)
	{
		checkf(Declaration.Inputs[InputIndex].NestedScope == INDEX_NONE,
			TEXT("Input %d of a subgraph scope reads nested scope %d, which only an input of a nested scope can."), InputIndex, Declaration.Inputs[InputIndex].NestedScope);
	}

	for (int32 OutputIndex = 0; OutputIndex < Declaration.OutputNestedScopes.Num(); ++OutputIndex)
	{
		const int32 OutputNestedScope = Declaration.OutputNestedScopes[OutputIndex];
		if (OutputNestedScope != INDEX_NONE)
		{
			checkf(NestedContexts.IsValidIndex(OutputNestedScope),
				TEXT("Output %d of a subgraph scope comes from nested scope %d, of %d."), OutputIndex, OutputNestedScope, NestedContexts.Num());
			Ctx->Outputs[OutputIndex].Context = NestedContexts[OutputNestedScope];
		}
	}
}

void FMaterialGraph::DeclareSubgraph(FName Name, int32 NumInputs, TConstArrayView<FMaterialSubgraphOutputMapping> Outputs, FMaterialParameterInfo const& ParameterOwner, UMaterialFunctionInterface* Function)
{
	// The inputs are the input pins of the expression. Each pin of a function call is read by the function input
	// expression of the same index.
	const UMaterialExpressionMaterialFunctionCall* FunctionCall = Cast<UMaterialExpressionMaterialFunctionCall>(Current.Expression);
	TArray<FMaterialSubgraphInput, TInlineAllocator<16>> Inputs;
	Inputs.SetNum(NumInputs);
	for (int32 InputIndex = 0; InputIndex < NumInputs; ++InputIndex)
	{
		Inputs[InputIndex].Connection = Current.Expression->GetInput(InputIndex);
		if (FunctionCall && FunctionCall->FunctionInputs.IsValidIndex(InputIndex))
		{
			Inputs[InputIndex].Reader = FunctionCall->FunctionInputs[InputIndex].ExpressionInput.Get();
		}
	}

	FMaterialSubgraphDeclaration Declaration;
	Declaration.Name = Name;
	Declaration.Inputs = Inputs;
	Declaration.Outputs = Outputs;
	Declaration.ParameterOwner = ParameterOwner;
	Declaration.Function = Function;
	Declaration.OutputPrecision = MaterialTranslation::GetPrecisionFlags(Current.Expression->Precision);
	DeclareSubgraph(Declaration);
}

FMaterialParameterInfo FMaterialGraph::GetCurrentParameterOwner() const
{
	for (FMaterialSubgraphContext const* Ctx = Current.Context; Ctx; Ctx = Ctx->Parent)
	{
		if (Ctx->ParameterOwner.Association != EMaterialParameterAssociation::GlobalParameter)
		{
			return Ctx->ParameterOwner;
		}
	}
	return FMaterialParameterInfo{};
}

bool FMaterialGraph::IsInScopeOwningStaticParameters() const
{
	for (FMaterialSubgraphContext const* Ctx = Current.Context; Ctx; Ctx = Ctx->Parent)
	{
		if (Ctx->bOwnsStaticParameters)
		{
			return true;
		}
	}
	return false;
}

bool FMaterialGraph::IsInTranslatorScope() const
{
	for (FMaterialSubgraphContext const* Ctx = Current.Context; Ctx && Ctx->Parent; Ctx = Ctx->Parent)
	{
		if (!Ctx->SubgraphExpression)
		{
			return true;
		}
	}
	return false;
}

TOptional<MIR::FValue*> FMaterialGraph::RequestSubgraphInputValue(int32 InputIndex, uint64 Variant)
{
	FMaterialSubgraphContext* SubgraphCtx = Current.Context;
	if (InputIndex < 0 || InputIndex >= SubgraphCtx->NumInputs)
	{
		return nullptr; // Invalid index, or not inside a subgraph scope.
	}

	const FMaterialSubgraphContext::FInput& ContextInput = SubgraphCtx->Inputs[InputIndex];
	if (ContextInput.BoundValue)
	{
		return ContextInput.BoundValue; // The value is bound, there is nothing to resolve in the parent scope.
	}

	if (!SubgraphCtx->SubgraphExpression)
	{
		return nullptr; // A scope the translator declares reads bound values only.
	}

	const FExpressionInput* SubgraphInput = ContextInput.Connection;
	if (!SubgraphInput && !ContextInput.NestedScope)
	{
		return nullptr; // Nothing feeds the input.
	}

	// Request the value in the parent scope, where errors and values the request emits belong too.
	const FMaterialValueSource* InnerSource = Frontend->GetCurrentSource();
	Current.Context = SubgraphCtx->Parent;
	Frontend->SetCurrentSource(Frontend->FindOrAddSource(Current.Expression, SubgraphCtx->Parent));
	TOptional<MIR::FValue*> Result;
	if (FMaterialSubgraphContext* NestedScope = ContextInput.NestedScope)
	{
		if (bRestartTraversal)
		{
			// Nothing is requested while the traversal restarts, see RequestInputValue.
		}
		else if (ContextInput.NestedScopeOutputIndex < NestedScope->NumOutputs && NestedScope->Outputs[ContextInput.NestedScopeOutputIndex].Expression)
		{
			const FMaterialSubgraphContext::FOutput& NestedOutput = NestedScope->Outputs[ContextInput.NestedScopeOutputIndex];
			Result = RequestOutputValue(*this, NestedOutput.Expression, NestedOutput.OutputIndex, NestedOutput.Context, Variant, nullptr, INDEX_NONE, false);
		}
		else
		{
			MIR::FValue* Error = Emitter.Errorf(TEXT("Input is connected to output %d of '%s', which it does not have."), ContextInput.NestedScopeOutputIndex, *NestedScope->Name.ToString());
			Result = Error;
		}
	}
	else
	{
		Result = RequestInputValue(SubgraphInput, Variant);
	}
	Frontend->SetCurrentSource(InnerSource);
	Current.Context = SubgraphCtx;

	// The subgraph's input expression reads the value as typed by the subgraph expression's pin. A nested scope has no
	// pin of its own, so the expression reading the input types it.
	if (Emitter.IsCompatibilityMode() && Result.IsSet())
	{
		MaterialTranslation::Private::FInputReader Reader{ SubgraphCtx->SubgraphExpression, InputIndex };
		if (SubgraphCtx->Parent->SubgraphExpression == SubgraphCtx->SubgraphExpression)
		{
			Reader = { const_cast<UMaterialExpression*>(ContextInput.Reader), 0 };
		}
		Result = MaterialTranslation::Private::ReadMaterialAttributesInPrimitiveSocket(*this, SubgraphInput, Result.GetValue(), Reader, INDEX_NONE);
	}

	// Push a parent-side connection insight so the edge into the subgraph expression gets colored.
	// Only for top-level subgraphs (parent is root), for an input that reads a connection and not a nested scope, and
	// only once per input (tracked via bitfield).
	if (SubgraphCtx->Parent == RootContext && !ContextInput.NestedScope && Result.IsSet() && Result.GetValue() && SubgraphInput->Expression)
	{
		// Test and set the bit for this input to avoid pushing duplicate insights
		// when multiple inner expressions consume the same subgraph input.
		uint64& BitFieldPage = SubgraphCtx->InputInsightsBitField[InputIndex / 64];
		int32 BitFieldPageOffset = InputIndex % 64;
		if ((BitFieldPage & (1ull << BitFieldPageOffset)) == 0)
		{
			BitFieldPage |= (1ull << BitFieldPageOffset);

			// No consumer value: this fires while resolving the subgraph's input, before any inner expression that
			// consumes it has been built.  A producer with no precision of its own stays unresolved here.
			Frontend->OnConnection(SubgraphCtx->SubgraphExpression, InputIndex, SubgraphInput->Expression, SubgraphInput->OutputIndex, Result.GetValue(), /*ConsumerValue*/ nullptr);
		}
	}

	return Result;
}

void FMaterialGraph::ApplySubgraphParameterOverride(FName ParameterName, FMaterialParameterMetadata& InOutMeta) const
{
	// Collect the functions along the active scope chain.
	// Then iterate in reverse so outer scopes win on first hit.
	TArray<UMaterialFunctionInterface const*, TInlineAllocator<8>> Chain;
	for (FMaterialSubgraphContext const* Ctx = Current.Context; Ctx; Ctx = Ctx->Parent)
	{
		if (Ctx->Function)
		{
			Chain.Add(Ctx->Function);
		}
	}
	FMaterialParameterMetadata OverrideMeta;
	for (int32 Index = Chain.Num() - 1; Index >= 0; --Index)
	{
		if (Chain[Index]->GetPartial<FMaterialFunctionInterfaceEditorFunctions>().GetParameterOverrideValue(InOutMeta.Value.Type, ParameterName, OverrideMeta))
		{
			InOutMeta.Value = OverrideMeta.Value;
			return;
		}
	}
}

UMaterialExpression* FMaterialGraph::BeginTopExpression()
{
	const int32 Top = ExpressionStack.Last();
	EnterExpression(*this, Top);

	// Built means this is a stale duplicate, pop and bail. Otherwise transition Queued to
	// Building on first visit, marking the expression as a real ancestor for cycle detection.
	// Building means we're resuming after a deferral and continue as-is.
	FExpressionBuild& TopBuild = Builds[Top];
	if (TopBuild.State == EExpressionBuildState::Built)
	{
		ExpressionStack.Pop(EAllowShrinking::No);
		return nullptr;
	}
	if (TopBuild.State == EExpressionBuildState::Queued)
	{
		TopBuild.State = EExpressionBuildState::Building;
	}

	// Requesting inputs adds builds, so TopBuild is not used past here.
	UMaterialExpression* TopExpression = TopBuild.Key.Expression;
	const uint64 TopVariant = TopBuild.Key.Variant;
	Emitter.ResetState();
	bCurrentRequestsInputsOnDemand = TopExpression->GetBuildParams().bOnDemandInputRequest;
	BuiltInputValues.Reset();

	// Auto-request all inputs unless the expression opts into on-demand input resolution.
	if (!bCurrentRequestsInputsOnDemand)
	{
		const int32 FirstDependencyIndex = ExpressionStack.Num();
		// Requested in the variant Build() reads them in, which is not the default one when split per attribute.
		for (FExpressionInputIterator It { TopExpression }; It; ++It)
		{
			RequestInputValue(It.Input, TopVariant);
		}

		if (bRestartTraversal)
		{
			MaterialTranslation::Private::RestartTraversal(*this);
			return nullptr;
		}

		// Keep LIFO processing in input-pin order without disturbing existing stack entries.
		Algo::Reverse(MakeArrayView(ExpressionStack).RightChop(FirstDependencyIndex));

		// If top expression on the stack changed, some new dependency was pushed. Defer.
		if (ExpressionStack.Last() != Top)
		{
			return nullptr;
		}
	}

	return TopExpression;
}

void FMaterialGraph::EndTopExpression()
{
	if (bRestartTraversal)
	{
		MaterialTranslation::Private::RestartTraversal(*this);
		return;
	}

	// If the expression has a pending dependency, defer building it.
	if (Emitter.IsPending())
	{
		return;
	}
	else if (Emitter.IsInvalid())
	{
		// Backfill any output the Build() call didn't bind with FInvalid so downstream expressions
		// propagate the failure rather than treating it as a missing input.
		BindUnboundOutputs(Emitter.GetInvalid());
	}
	else
	{
		// Populate the insight information about this expression pins.
		PushExpressionConnectionInsights(*this, Current.Expression);
	}

	// Take the top expression out of the stack as ready for analysis. Also mark it as built
	// (overwrites the Building entry created when the expression first entered BeginTopExpression).
	ExpressionStack.Pop();
	Builds[CurrentBuild].State = EExpressionBuildState::Built;
}

void FMaterialGraph::QueueExpression(UMaterialExpression* Expression)
{
	int32 BuildIndex;
	PushDependencyOnStack(*this, FExpressionKey{ Expression, Current.Context }, BuildIndex);
}

#endif // WITH_EDITOR
