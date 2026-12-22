// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
#pragma once

#if WITH_EDITOR

#include "MIR/MIREmitter.h"
#include "MIR/MIRModule.h"
#include "Materials/MaterialInsights.h"
#include "Templates/Function.h"

struct FMaterialSubgraphContext;
struct FMaterialModuleData;

// Where a value or an error comes from in the material: the expression it was emitted for (null for values the
// translator synthesizes) and the subgraph instance that expression was built in.
struct FMaterialValueSource
{
	// The expression the value was emitted for, null at root scope.
	UMaterialExpression* Expression{};

	// The subgraph instance the expression was built in.
	const FMaterialSubgraphContext* Subgraph{};

	// The editor insight describing this source, null when insights are not collected.
	const FMaterialInsights::FValueOriginInsight* OriginInsight{};
};

// The material frontend MIR is built for (see MIR::IFrontend). It owns the sources values are attributed to, an
// expression in the subgraph instance it was built in, tracks the source each value was first emitted from, and records
// the translation's errors.
//
// It also gathers the editor-facing metadata of the translation into the target FMaterialInsights, when there is one:
// accurate per-edge type information for semantic wire coloring, the origin expression and subgraph context behind each
// emitted value (used to display semantic info on expressions and to trace values back through nested function calls),
// and so on. The design is event-driven: MIR and the translator notify semantic events as they occur (a value is
// emitted, a subgraph scope is opened, an edge is connected) and the frontend records them, interning and deduplicating
// along the way. This keeps editor-only bookkeeping out of the hot translation paths.
class FMaterialFrontend final : public MIR::IFrontend
{
public:
	struct FError
	{
		// Null if unattributed.
		const FMaterialValueSource* Source;

		FString Message;

		// The order the error was emitted in.
		uint32 ReportIndex;
	};

	// Allocates the sources in Module. A null Insights disables collecting editor metadata. ModuleData tells what the
	// uniforms of the module read.
	FMaterialFrontend(MIR::FModule& InModule, FMaterialInsights* InInsights, FMaterialModuleData const& InModuleData);

	UE_NONCOPYABLE(FMaterialFrontend);

	// Whether editor metadata is collected into insights.
	bool IsCollectingInsights() const { return Insights != nullptr; }

	// Returns the source values emitted for Expression built in Context are attributed to. A null Expression denotes
	// values synthesized by the translator itself.
	const FMaterialValueSource* FindOrAddSource(UMaterialExpression* Expression, const FMaterialSubgraphContext* Context);

	// The source being built: new values and errors reported while emitting are attributed to it.
	const FMaterialValueSource* GetCurrentSource() const { return CurrentSource; }

	void SetCurrentSource(const FMaterialValueSource* Source) { CurrentSource = Source; }

	// Returns the source Value was first emitted from, null if unknown.
	const FMaterialValueSource* FindSource(const MIR::FValue* Value) const;

	// Skips an error whose source already has the same message (case-sensitive).
	void AddError(const FMaterialValueSource* Source, FStringView Message, uint32 ReportIndex = MAX_uint32);

	TConstArrayView<FError> GetErrors() const { return Errors; }

	bool HasErrors() const { return !Errors.IsEmpty(); }

	// A new subgraph scope has been created. Context identifies the scope for later
	// InternOrigin calls. A null SubgraphExpression creates a transparent scope. ScopeIndex tells apart the scopes
	// SubgraphExpression declares under the same parent, and ScopeName labels the scope.
	void OnSubgraphContextCreated(const FMaterialSubgraphContext* Context, const FMaterialSubgraphContext* ParentContext, const UMaterialExpression* SubgraphExpression, int32 ScopeIndex, FName ScopeName);

	//~ Begin MIR::IFrontend interface
	virtual FString FormatError(FStringView Message, TConstArrayView<const void*> Tags) override;

	// Tags are inputs of the expression being built, named e.g. "input 'A'".
	virtual FString GetSourceName(const void* Tag) const override;

	// Returns the name of the parameter the uniform reads, empty if it reads none.
	virtual FString GetUniformName(const MIR::FValue* Uniform) const override;

	// Attributes the error to the source that emitted Value if any, to the current source otherwise.
	virtual void ReportError(FStringView Message, const MIR::FValue* Value, uint32 ReportIndex) override;

	// Records the source Value was first emitted from and, with insights, every origin it was emitted from.
	virtual void OnValueEmitted(const MIR::FValue* Value) override;

	// Records the scalar operator under a scalarized vector operator. It matters because the splat wrapper and the scalar
	// operator can resolve to different precisions -- the backward pass demotes the wrapper from whatever consumes it (a
	// half material output, say) while the scalar op keeps the precision its operands resolved to -- and it is the scalar
	// op that describes the operands.
	virtual void OnOperatorScalarized(const MIR::FValue* VectorResult, const MIR::FValue* ScalarResult) override;
	//~ End MIR::IFrontend interface

	// Records where the numeric parameter with the given name was allocated in the uniform buffer: the offset of its
	// first component (in bits for booleans, which are bit packed) and the components it takes.
	void OnUniformParameterAllocated(FName ParameterName, int32 ComponentOffset, MIR::EScalarKind ScalarKind, int32 NumComponents);

	// An expression-input edge should be recorded in the connection insights.
	// ConsumerValue is the value the consuming expression produced, used as the precision fallback when OutputValue
	// turns out to carry no precision of its own.  It may be null when the consumer isn't known or isn't built yet.
	void OnConnection(const UObject* InputObject, int32 InputIndex, const UMaterialExpression* OutputExpression, int32 OutputIndex, const MIR::FValue* OutputValue, const MIR::FValue* ConsumerValue);

	// Walks the recorded connection insights once the module is analyzed, setting bInLoop from the producing values' scopes,
	// and bIsHalf from their Analysis_Half flags. Producing values with no precision of their own -- constants, and values
	// the analysis did not reach, such as folded operations -- fall back to the precision their consumer emits them at
	// (setting bPrecisionInherited).  Sets bPrecisionUnresolved when even that is unavailable, so callers can identify
	// potentially unhandled cases.
	void FinalizeConnectionInsights();

private:
	// Returns the interned origin insight describing values emitted for OriginExpression built in Context, or null
	// when insights are not collected.
	const FMaterialInsights::FValueOriginInsight* InternOrigin(UMaterialExpression* OriginExpression, const FMaterialSubgraphContext* Context);

	// Return the context and origin insights equal to the given ones, allocating them in the insights the first time.
	const FMaterialInsights::FValueContextInsight* InternContext(const FMaterialInsights::FValueContextInsight* Parent, const UMaterialExpression* SubgraphExpression, int32 ScopeIndex, FName ScopeName);
	const FMaterialInsights::FValueOriginInsight* InternOriginInsight(UMaterialExpression* OriginExpression, const FMaterialInsights::FValueContextInsight* Context);

	struct FValueOriginInsightKeyFuncs : DefaultKeyFuncs<const FMaterialInsights::FValueOriginInsight*>
	{
		static bool Matches(KeyInitType A, KeyInitType B);
		static uint32 GetKeyHash(KeyInitType Key);
	};

	struct FValueContextInsightKeyFuncs : DefaultKeyFuncs<const FMaterialInsights::FValueContextInsight*>
	{
		static bool Matches(KeyInitType A, KeyInitType B);
		static uint32 GetKeyHash(KeyInitType Key);
	};

	struct FConnectionInsightData
	{
		// The producing MIR value for each insight, captured during OnConnection.  Read by FinalizeConnectionInsights
		// after the analyzer's forward and backward precision passes have resolved Analysis_Half.
		const MIR::FValue* Output;

		// The value the consuming expression produced, used as the precision fallback for producers that carry none of their own.
		// Entries may be null.
		const MIR::FValue* Consumer;
	};

	MIR::FModule& Module;

	FMaterialInsights* Insights{};

	// The material data of the module, which tells what its uniforms read.
	FMaterialModuleData const& ModuleData;

	// Maps (Expression, Context) to the source the values emitted for that expression build are attributed to.
	TMap<TPair<UMaterialExpression*, const FMaterialSubgraphContext*>, FMaterialValueSource*> Sources;

	const FMaterialValueSource* CurrentSource{};

	// The source of the first expression each value was emitted for, see OnValueEmitted(). Only errors read it, so it is
	// built lazily: each emission is logged in EmittedValueSources, and FindSource() moves the new log entries into the map.
	mutable TMap<const MIR::FValue*, const FMaterialValueSource*> ValueSources;

	// Each emission of a value for an expression, in order, with its source.
	TArray<TPair<const MIR::FValue*, const FMaterialValueSource*>> EmittedValueSources;

	// How many entries of EmittedValueSources are in ValueSources.
	mutable int32 NumValueSourcesMapped = 0;

	TArray<FError> Errors;

	// Resolves subgraph contexts to their interned insight node.
	TMap<const FMaterialSubgraphContext*, const FMaterialInsights::FValueContextInsight*> ContextKeyToInsight;

	// Content-keyed dedup for nodes allocated in the insights allocator.
	TSet<const FMaterialInsights::FValueOriginInsight*, FValueOriginInsightKeyFuncs> ValueOriginInsightSet;
	TSet<const FMaterialInsights::FValueContextInsight*, FValueContextInsightKeyFuncs> ValueContextInsightSet;

	// Extra data parallel to Insights->ConnectionInsights.  Cleared after finalization.
	TArray<FConnectionInsightData> ConnectionInsightsData;

	// Maps the splat wrapper a scalarized vector operator returned to the scalar operator underneath it.
	// See OnOperatorScalarized.  Cleared after finalization.
	TMap<const MIR::FValue*, const MIR::FValue*> ScalarizedOperators;
};

using MIR::FErrorContextScope;

namespace MaterialTranslation::Private
{

// Returns the name of the input of Expression, empty if Input is not one of its inputs. Slow, only call when reporting an error.
FName SlowFindInputName(UMaterialExpression* Expression, const FExpressionInput* Input);

} // namespace MaterialTranslation::Private

#endif // WITH_EDITOR
