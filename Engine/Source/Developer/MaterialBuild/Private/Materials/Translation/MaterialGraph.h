// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#if WITH_EDITOR

#include "Containers/Array.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Materials/MaterialInsights.h"
#include "Materials/MaterialParameters.h"
#include "Materials/Translation/MaterialEmitter.h"
#include "MIR/MIRModule.h"
#include "MIR/MIRUtils.h"
#include "Misc/Optional.h"
#include "RHIDefinitions.h"

class UMaterialExpression;
class UMaterialExpressionNamedRerouteDeclaration;
class UMaterialFunctionInterface;
class UObject;
struct FExpressionInput;
struct FExpressionOutput;
class FMaterialFrontend;
struct FMaterialValueSource;
namespace MIR { class FEmitter; }

// Tracks a subgraph scope, opened by a UMaterialExpression or by the translator (see FMaterialGraph::DeclareScope).
// Chains form via Parent up to the root, the only scope without a parent. An expression declares one scope per scope it
// is built in, found by the (SubgraphExpression, Parent) pair, and can declare further scopes nested in that one (see
// FMaterialSubgraphDeclaration::NestedScopes), which are only reached through the inputs and outputs that name them.
struct FMaterialSubgraphContext
{
	// Where an input of the scope gets its value: a connection resolved in the parent scope, an output of a scope
	// nested in the same parent, a bound value, or nothing.
	struct FInput
	{
		const FExpressionInput* Connection{};
		FMaterialSubgraphContext* NestedScope{};
		int32 NestedScopeOutputIndex = 0;

		// The expression inside the scope that reads the input, see FMaterialSubgraphInput::Reader.
		const UMaterialExpression* Reader{};

		// The value the input reads.
		MIR::FValue* BoundValue{};
	};

	// An expression output producing an output of the scope, and the scope the expression builds in: this one, or one
	// nested in it.
	struct FOutput
	{
		UMaterialExpression* Expression{};
		int32 OutputIndex = 0;
		FMaterialSubgraphContext* Context{};
	};

	// The expression that declared this subgraph scope, null for the root and for a scope the translator declares.
	UMaterialExpression* SubgraphExpression{};

	// Parent scope from which this subgraph was instantiated (null for root).
	FMaterialSubgraphContext* Parent{};

	// User-friendly label for this scope (e.g. the called function asset's name). Used by error
	// reporting to print a readable callstack. NAME_None on the root scope.
	FName Name;

	// The inputs, NumInputs of them.
	FInput* Inputs{};
	int32 NumInputs = 0;

	// One bit per input, tracks which parent-side connection insights have already been pushed.
	uint64* InputInsightsBitField{};

	// The outputs, NumOutputs of them.
	FOutput* Outputs{};
	int32 NumOutputs = 0;

	// Parameter owner scope for this subgraph (layer/blend disambiguation for parameter expressions).
	FMaterialParameterInfo ParameterOwner;

	// The material function whose expressions build in this scope.
	UMaterialFunctionInterface* Function{};

	// Precision requested for the values the function outputs of the scope produce.
	MIR::EPrecisionFlags OutputPrecision = MIR::EPrecisionFlags::None;

	// Whether material function owns the static parameters built in the scope.
	bool bOwnsStaticParameters = false;
};

namespace MaterialTranslation::Private
{

// Whether Subgraph is a call: any scope but the root.
bool IsSubgraphCall(const FMaterialSubgraphContext& Subgraph);

// Returns the "outer -> ... -> inner" chain of the subgraph calls Subgraph was instantiated through, empty at root.
FString FormatSubgraphCallChain(const FMaterialSubgraphContext* Subgraph);

} // namespace MaterialTranslation::Private

// The state of a material expression graph build: the values bound to expression outputs, the subgraph instances, the
// build stack, and the scope (expression, subgraph instance, variant and requested output) the
// current expression is built in. It resolves the inputs an expression reads, pushing the producers not built yet,
// but never builds an expression itself: the translator (MaterialTranslator_MIR.cpp) drives the traversal and calls Build().
struct FMaterialGraph
{
	// Identifies one build of an expression. The same expression builds separately per subgraph instantiation, per
	// variant its consumers request (see FMaterialEmitter::TryInput) and, when breaking a loop, per requested output (see
	// PerOutputExpressions).
	struct FExpressionKey
	{
		UMaterialExpression* Expression{};
		FMaterialSubgraphContext* Context{};
		uint64 Variant = 0;
		int32 RequestedOutput = INDEX_NONE;

		bool operator==(const FExpressionKey& Other) const = default;

		friend uint32 GetTypeHash(const FExpressionKey& Key)
		{
			return MIR::HashCombineAll(Key.Expression, Key.Context, Key.Variant, Key.RequestedOutput);
		}
	};

	// bInUsesMaterialAttributes is whether the root scope outputs a MaterialAttributes value rather than one value per property pin.
	FMaterialGraph(MIR::FEmitter& InEmitter, FMaterialFrontend& InFrontend, bool bInBreakLoopsPerOutput, bool bInUsesMaterialAttributes);

	// Returns to the root material scope: no current expression, root subgraph context and no variant. New values are
	// attributed to the material itself.
	void ResetToRootScope();

	// Declares the scope Declaration describes under InParent, the root scope when null. No expression declares it: whoever
	// drives the traversal enters it with EnterScope to request what is built in it. Its inputs read bound values, see
	// FMaterialSubgraphInput::BoundValue, and it has no nested scope. Two scopes declared this way share no expression build.
	FMaterialSubgraphContext* DeclareScope(const FMaterialSubgraphDeclaration& Declaration, FMaterialSubgraphContext* InParent = nullptr);

	// Enters InScope with no current expression and no variant, as ResetToRootScope does for the root scope.
	void EnterScope(FMaterialSubgraphContext* InScope);

	// Saves the in-flight expression traversal state and opens a clean stack for a nested traversal (such as building a
	// translator-declared scope on demand while another expression is building), restoring the outer traversal on exit.
	struct FScopedTraversal
	{
		explicit FScopedTraversal(FMaterialGraph& InGraph);
		~FScopedTraversal();
		UE_NONCOPYABLE(FScopedTraversal);

	private:
		FMaterialGraph& Graph;
		FExpressionKey SavedCurrent;
		int32 SavedCurrentBuild = INDEX_NONE;
		bool bSavedRequestsInputsOnDemand = false;
		TMap<FExpressionInput const*, MIR::FValue*> SavedBuiltInputValues;
		TArray<int32> SavedExpressionStack;
		FMaterialValueSource const* SavedSource = nullptr;
	};

	// Queues Expression for building in the current scope, as a root of the traversal.
	void QueueExpression(UMaterialExpression* Expression);

	// Enters the expression on top of the build stack and requests its inputs, unless it requests them on demand.
	// Returns the expression to call Build() on, or null when it must not be built now: it was built already, its inputs
	// pushed dependencies to build first, or a loop was broken and the traversal restarted.
	UMaterialExpression* BeginTopExpression();

	// Completes the build of the top expression once Build() ran, unless it deferred on a pending input: binds FInvalid
	// to the outputs it left unbound on error, records its connection insights and marks it built.
	void EndTopExpression();

	// Resolves the value for a given expression input. If the expression has declared a subgraph
	// scope (via Subgraph), resolves through to the mapped inner expression in the
	// subgraph context. Pushes unbuilt dependencies and returns an empty TOptional (caller should
	// defer). Returns TOptional with the value (possibly nullptr for disconnected inputs) when
	// available.
	// Variant selects the build of the producer to read, see FMaterialEmitter::TryInput.
	// AttributePinIndex is the MaterialAttributes attribute index of the attribute pin Input is, INDEX_NONE for other
	// inputs. A producer split per attribute is read in that attribute's slice, see PerAttributeExpressions.
	//
	// Compatibility mode: legacy compiles one material attribute at a time, and a MaterialAttributes producer yields the
	// attribute being compiled to whatever reads it. So a MaterialAttributes value the current expression reads in a
	// primitive socket gives the attribute of the attribute pin, or of the slice being built. Outside a slice, the
	// expressions from the current one back to the consuming attribute pin get split per attribute and the traversal
	// restarts, like when breaking a loop. bWhole keeps the value whole instead, see FMaterialEmitter::TryWholeInput.
	TOptional<MIR::FValue*> RequestInputValue(const FExpressionInput* Input, uint64 Variant = 0, int32 AttributePinIndex = INDEX_NONE, bool bWhole = false);

	// Fetches the value of the input of the current subgraph scope at the given index, resolving in the parent scope.
	TOptional<MIR::FValue*> RequestSubgraphInputValue(int32 InputIndex, uint64 Variant = 0);

	// Registers the current expression as a subgraph with its own scope, and the scopes nested in it.
	void DeclareSubgraph(const FMaterialSubgraphDeclaration& Declaration);

	// Registers the current expression as a subgraph whose inputs are its first NumInputs input pins, and whose function
	// outputs take the precision of the expression. Function is the material function whose expressions build in the
	// scope, if any, see FMaterialSubgraphContext::Function.
	void DeclareSubgraph(FName Name, int32 NumInputs, TConstArrayView<FMaterialSubgraphOutputMapping> Outputs, FMaterialParameterInfo const& ParameterOwner = FMaterialParameterInfo{}, UMaterialFunctionInterface* Function = nullptr);

	// Returns the parameter owner of the nearest ancestor subgraph context with a non-global association,
	// or a default GlobalParameter FMaterialParameterInfo if no layer/blend scope is active.
	FMaterialParameterInfo GetCurrentParameterOwner() const;

	// Returns whether the current scope or one it is nested in owns its static parameters.
	bool IsInScopeOwningStaticParameters() const;

	// Returns whether the current scope or one it is nested in was declared by the translator (see DeclareScope), so it is
	// built whole and not reached from the property pins of the material.
	bool IsInTranslatorScope() const;

	// Applies a parameter override from the active subgraph chain to InOutMeta, if the function of any enclosing scope
	// overrides the given parameter (see FMaterialSubgraphContext::Function). The outermost scope wins.
	void ApplySubgraphParameterOverride(FName ParameterName, FMaterialParameterMetadata& InOutMeta) const;

	// Binds Value to Output of the current expression build. Does nothing at root scope.
	void BindOutput(const FExpressionOutput* Output, MIR::FValue* Value);

	// Binds Value to every output of the current expression build that has no value yet. Does nothing at root scope.
	void BindUnboundOutputs(MIR::FValue* Value);

	// Records Value as what every output of the current expression build was masked from (the legacy component mask
	// reapplies Input->Mask on it in compatibility mode). Does nothing at root scope.
	void BindPreMaskOutputs(MIR::FValue* Value);

	// Depth-first build state of each expression build the traversal has encountered. Only Building entries are inside
	// Build(), so only those are ancestors that flag real cycles; Queued ones are on the stack but not entered yet.
	// Unvisited ones are not on the stack: new, or discarded by a traversal restart.
	enum class EExpressionBuildState : uint8
	{
		Unvisited,
		Queued,
		Building,
		Built,
	};

	// One build of an expression and what it produced.
	struct FExpressionBuild
	{
		FExpressionKey Key;
		EExpressionBuildState State = EExpressionBuildState::Unvisited;

		// The source the values of the build are attributed to, null until the build is first entered.
		const FMaterialValueSource* Source{};

		// The values bound to the outputs of the expression, and in compatibility mode the values they were masked from,
		// see BindPreMaskOutputs. Expressions have few outputs, so these are searched linearly.
		using FOutputValues = TArray<TPair<const FExpressionOutput*, MIR::FValue*>, TInlineAllocator<2>>;
		FOutputValues OutputValues;
		FOutputValues PreMaskOutputValues;

		// Returns the value Values binds to Output, null if none.
		static MIR::FValue** Find(FOutputValues& Values, const FExpressionOutput* Output)
		{
			for (TPair<const FExpressionOutput*, MIR::FValue*>& Pair : Values)
			{
				if (Pair.Key == Output)
				{
					return &Pair.Value;
				}
			}
			return nullptr;
		}

		// Binds Value to Output in Values, replacing the value bound before if any.
		static void Bind(FOutputValues& Values, const FExpressionOutput* Output, MIR::FValue* Value)
		{
			if (MIR::FValue** Existing = Find(Values, Output))
			{
				*Existing = Value;
			}
			else
			{
				Values.Emplace(Output, Value);
			}
		}
	};

	// Emitter the expressions are built with. Entering an expression attributes its new values and errors to it.
	MIR::FEmitter& Emitter;
	MIR::FModule* Module;

	// The module's own allocator, as its errors keep pointing at the subgraph contexts and value sources allocated here.
	FMemStackBase& ContextAllocator;
	FMaterialFrontend* Frontend;

	// Whether loops are broken by building on-demand expressions per requested output, see PerOutputExpressions.
	bool bBreakLoopsPerOutput = false;

	// Whether the root scope outputs a MaterialAttributes value rather than one value per property pin.
	bool bUsesMaterialAttributes = false;

	// Compatibility mode: whether the MaterialAttributes root output must be requested per attribute slice because
	// an expression on its path reads a MaterialAttributes value as a primitive.
	bool bSplitRootMaterialAttributes = false;

	// Root context (no subgraph, no parent), used for top-level expressions.
	FMaterialSubgraphContext* RootContext{};

	// The expression build in progress: its expression (null at root scope), subgraph instance, and the variant and
	// single requested output it is built for, see
	// FMaterialEmitter::GetVariant() and FMaterialEmitter::GetRequestedOutput().
	FExpressionKey Current;

	// The index in Builds of the current expression build, INDEX_NONE at root scope.
	int32 CurrentBuild = INDEX_NONE;

	// Whether the current expression opts into on-demand input resolution via UMaterialExpression::GetBuildParams.
	bool bCurrentRequestsInputsOnDemand = false;

	// Compatibility mode state from here to bRestartTraversal, see MaterialGraphCompatibility.h.

	// Expressions found on a loop, built once per requested output from then on. A graph can loop at the granularity of
	// whole values while no output depends on itself, e.g. an aggregate with a pin fed by another slot of that aggregate.
	TSet<UMaterialExpression*> PerOutputExpressions;

	// Compatibility mode: expressions built once per MaterialAttributes attribute slice, whatever their build params.
	// The slice travels as the variant: the attribute index plus one.
	TSet<UMaterialExpression*> PerAttributeExpressions;

	// The first attribute each per attribute expression was read for, per subgraph instance and shader stage. Legacy
	// compiles an expression not producing MaterialAttributes once per stage, for the first attribute reaching it, so a
	// second attribute of that stage is where results may differ.
	TMap<TTuple<UMaterialExpression*, FMaterialSubgraphContext*, EShaderFrequency>, int32> FirstAttributeIndices;
	bool bReportedAttributeDivergence = false;

	// Values the expression being built read from its inputs once a loop was broken or an expression split per
	// attribute, used for its connection insights.
	TMap<const FExpressionInput*, MIR::FValue*> BuiltInputValues;

	// Set when a loop was broken; in-flight builds must be discarded before the traversal continues.
	bool bRestartTraversal = false;

	// Every expression build the traversal has encountered, and the index of each in Builds.
	TArray<FExpressionBuild> Builds;
	TMap<FExpressionKey, int32> BuildIndices;

	// Expression build stack, as indices in Builds. Entries from any context interleave naturally.
	TArray<int32> ExpressionStack;

	// Maps (SubgraphExpression, ParentContext) to the subgraph context for that instantiation. The scopes nested in it
	// are not in the map.
	TMap<TPair<UMaterialExpression*, FMaterialSubgraphContext*>, FMaterialSubgraphContext*> SubgraphContexts;

	// Named reroute declarations whose input-wire connection insight has already been recorded.  A declaration is
	// bypassed during translation (usages read Declaration->Input directly) and its node is only built when its own
	// output pin is connected, so the edge feeding it is emitted from a usage instead and deduped across usages here.
	TSet<const UMaterialExpressionNamedRerouteDeclaration*> RerouteDeclarationInsightsRecorded;
};

#endif // WITH_EDITOR
