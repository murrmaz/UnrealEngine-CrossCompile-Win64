// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Materials/MaterialFunctionInterface.h"
#include "Templates/Function.h"

#include "MaterialFunctionInterfaceEditorFunctions.generated.h"

#define UE_API RENDERASSETS_API

class FArchive;
struct FFunctionExpressionInput;
struct FFunctionExpressionOutput;

#if WITH_EDITORONLY_DATA
/**
 * What editor code asks of a material function and what needs its expression graph: its load, save and serialize fixups, its inputs
 * and outputs, and the functions it calls. A function instance answers for its parent, and adds its parameter values and the rule for
 * final instances. MaterialBuild, where the expression classes live, overrides these in partials of UMaterialFunction and
 * UMaterialFunctionInstance that derive from this one. These defaults behave as a function without expressions and an instance
 * without values. IsDependent and IterateDependentFunctions need no expressions to go to the parent of an instance, so they do that here.
 */
UPARTIAL(UMaterialFunctionInterface)
struct FMaterialFunctionInterfaceEditorFunctions
{
	GENERATED_BODY()

	virtual ~FMaterialFunctionInterfaceEditorFunctions() = default;

	/** Records the load fixups the archive's versions need. Runs in Serialize. */
	virtual void SerializeEditor(FArchive& Ar) {}

	/** Drops null function call candidates before the function saves. */
	virtual void PreSaveEditorOnly() {}

	/**
	 * Runs at the end of PostLoad. A function moves its legacy expressions into the editor-only data, post loads them and applies the
	 * load fixups. A function instance applies the rule for final instances.
	 */
	virtual void PostLoadEditorOnly() {}

	/** Gives the inputs of a legacy layer blend their top and bottom roles. Runs after PostLoadEditorOnly. */
	virtual void PostLoadLegacyBlendInputs() {}

	/** Recomputes the combined input and output types from the input and output expressions. */
	virtual void UpdateInputOutputTypes() {}

	/** Recollects the function call expressions that IterateDependentFunctions walks. */
	virtual void UpdateDependentFunctionCandidates() {}

	/** Refreshes the pins of the function call expressions from the functions they call. */
	virtual void UpdateFromFunctionResource() {}

	/** Refreshes the saved pins of the function call expressions, without recreating editor nodes or loading the called functions. */
	virtual void RefreshCallNodesForCook() {}

	/** The input and output expressions, each sorted by its sort priority. */
	virtual void GetInputsAndOutputs(TArray<FFunctionExpressionInput>& OutInputs, TArray<FFunctionExpressionOutput>& OutOutputs) const {}

	/** Connects the input expressions to what CallerInputs connects, for compiling one call of the function. */
	virtual void LinkIntoCaller(const TArray<FFunctionExpressionInput>& CallerInputs) {}

	/** Undoes the last LinkIntoCaller. */
	virtual void UnlinkFromCaller() {}

	/**
	 * Whether the function is OtherFunction or calls it, directly or through nested calls. A function instance answers for its parent,
	 * so the instance itself does not count.
	 */
	UE_API virtual bool IsDependent(UMaterialFunctionInterface* OtherFunction);

	/**
	 * Visits the functions this function calls, directly or through nested calls, until Predicate returns false. Returns false then.
	 * A function instance visits the functions its parent depends on, then the parent.
	 */
	UE_API virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const;

	/** Whether most outputs are left of what they connect, the layout of functions saved before the coordinates were flipped. */
	virtual bool HasFlippedCoordinates() const { return false; }

#if WITH_EDITOR
	/** Blocks the static parameter overrides of a function instance below a final one, or puts them back when there is none. */
	virtual void EnforceFinal() {}

	/** Calls EnforceFinal on the loaded function instances below this one. */
	virtual void EnforceFinalOnDescendants() {}

	/** Applies an edit of bFinal or the parent of a function instance to the instances below it, and recompiles the materials using them. */
	virtual void RecompileAfterFinalChange() {}

	/** Finds the value a function instance or the nearest instance above it has for a parameter. Returns false if none has one. */
	virtual bool GetParameterOverrideValue(EMaterialParameterType Type, const FName& ParameterName, FMaterialParameterMetadata& OutValue, FMFRecursionGuard RecursionGuard = FMFRecursionGuard()) const { return false; }
#endif // WITH_EDITOR
};
#endif // WITH_EDITORONLY_DATA

#undef UE_API
