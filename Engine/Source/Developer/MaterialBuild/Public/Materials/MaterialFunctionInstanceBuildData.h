// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialFunctionInstance.h"
#include "StaticParameterSet.h"

#include "MaterialFunctionInstanceBuildData.generated.h"

#define UE_API MATERIALBUILD_API

class UMaterialInstance;
class UMaterialInstanceConstant;

#if WITH_EDITORONLY_DATA

/**
 * Editor-only data of UMaterialFunctionInstance and the functions that edit its parameter values. None of it is used in a cooked game.
 */
UPARTIAL(UMaterialFunctionInstance)
struct FMaterialFunctionInstanceBuildData
{
	GENERATED_BODY()

#if WITH_EDITOR
	/** Gives the parameter values the names their parameters have now in the base function and the functions it calls. */
	UE_API void UpdateParameterSet();

	/** Replaces the parameter values of Instance with the ones of this function instance. */
	UE_API void OverrideMaterialInstanceParameterValues(UMaterialInstance* Instance) const;

	/** Returns true if the instance stores a static switch or static component mask entry with bOverride set. Exported for tests. */
	UE_API bool HasStaticPermutationOverrides() const;

	/** Returns true if the instance or any function instance in its parent chain is final. Exported for tests. */
	UE_API bool IsFinalOrHasFinalAncestor() const;

	/**
	 * Returns the nearest final function instance strictly above the instance, else null. Below one the instance may not override
	 * static parameters.
	 */
	UE_API UMaterialFunctionInstance const* FindFinalAncestor() const;

	/**
	 * Keeps the rule that an instance below a final ancestor stores no static switch or component mask override, so every reader
	 * of them sees what materials compile it with. Overrides that break the rule are moved to the FinalStash arrays, or dropped
	 * if overrides are already stashed there. Without a final ancestor the overrides stashed are put back.
	 *
	 * Called on load, when the parent changes, when the function instance editor applies its values and for loaded descendants
	 * when bFinal changes. Changes stored data only, the caller recompiles. Does not dirty the package, the result is the same
	 * every time the instance loads. Returns true if anything changed.
	 */
	UE_API bool EnforceFinal();

	/**
	 * Calls EnforceFinal on every loaded function instance below this one, after its bFinal or parent changed. Returns true
	 * if any changed. The caller recompiles.
	 */
	UE_API bool EnforceFinalOnDescendants();

	/** Returns true if static overrides of the instance are stashed for a final ancestor, see EnforceFinal. */
	UE_API bool HasStashedStaticPermutationOverrides() const;

	/** Returns true if a static switch or component mask override of the parameter InParameterName is stashed for a final ancestor. */
	UE_API bool IsStaticParameterStashedForFinal(FName InParameterName) const;

	/**
	 * Discards the static overrides stashed for a final ancestor, so they do not come back if the instance stops having one.
	 * Returns false if there were none. Materials using it compile the same code.
	 */
	UE_API bool ClearStashedStaticPermutationOverrides();
#endif // WITH_EDITOR

	/** Static switch overrides a final ancestor does not allow, moved out of StaticSwitchParameterValues. See EnforceFinal. */
	UPROPERTY()
	TArray<FStaticSwitchParameter> FinalStashStaticSwitchParameterValues;

	/** Static component mask overrides a final ancestor does not allow, moved out of StaticComponentMaskParameterValues. See EnforceFinal. */
	UPROPERTY()
	TArray<FStaticComponentMaskParameter> FinalStashStaticComponentMaskParameterValues;

	/** Previews the instance with its current parameter values. Made on the first call of GetPreviewMaterial. */
	UPROPERTY(transient)
	TObjectPtr<UMaterialInstanceConstant> PreviewMaterial;
};

#endif // WITH_EDITORONLY_DATA

#undef UE_API
