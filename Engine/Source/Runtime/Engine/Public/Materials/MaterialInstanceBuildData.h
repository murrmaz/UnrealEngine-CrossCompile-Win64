// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInstanceEngineData.h"
#include "Misc/Guid.h"
#include "UObject/SoftObjectPtr.h"

#include "MaterialInstanceBuildData.generated.h"

#define UE_API ENGINE_API

#if WITH_EDITORONLY_DATA
class FMaterialInstanceParameterUpdateContext
{
public:
	UE_API explicit FMaterialInstanceParameterUpdateContext(UMaterialInstance* InInstance, EMaterialInstanceClearParameterFlag ClearFlags = EMaterialInstanceClearParameterFlag::None);
	UE_API ~FMaterialInstanceParameterUpdateContext();

	inline FStaticParameterSet& GetStaticParameters() { return StaticParameters; }

	UE_API void SetParameterValueEditorOnly(const FMaterialParameterInfo& ParameterInfo, const FMaterialParameterMetadata& Meta, EMaterialSetParameterValueFlags Flags = EMaterialSetParameterValueFlags::None);
	UE_API void SetForceStaticPermutationUpdate(bool bValue);
	UE_API void SetBasePropertyOverrides(const FMaterialInstanceBasePropertyOverrides& InValue);
	UE_API void SetMaterialLayers(const FMaterialLayersFunctions& InValue);

private:
	UMaterialInstance* Instance;
	FStaticParameterSet StaticParameters;
	FMaterialInstanceBasePropertyOverrides BasePropertyOverrides;
	bool bForceStaticPermutationUpdate;
};
#endif // WITH_EDITORONLY_DATA

/**
 * The overrides of a material instance that a final ancestor does not allow: static parameters, its layer stack, and the base
 * property and usage flag overrides that need a static permutation. UMaterialInstance::EnforceFinal moves them here, so what the
 * instance stores is what it renders with, and puts them back when the instance no longer has a final ancestor.
 */
USTRUCT()
struct FMaterialInstanceFinalStash
{
	GENERATED_BODY()

	/** False when nothing is stashed, the other members are then empty. */
	UPROPERTY()
	bool bValid = false;

	UPROPERTY()
	FStaticParameterSetRuntimeData StaticParametersRuntime;

	UPROPERTY()
	FStaticParameterSetEditorOnlyData StaticParameters;

	/** Only the overrides that need a static permutation are read back. */
	UPROPERTY()
	FMaterialInstanceBasePropertyOverrides BasePropertyOverrides;
};

/**
 * Which stack the layer and blend parameter values of a material instance are keyed by, when it is not the one it authored them
 * against. Layer values are keyed by position in a stack. Below a final ancestor the stack an instance inherits can change under
 * it, when its own stack or a parent's is stashed or put back, or the final ancestor's changes, and its values then follow their
 * layers by guid. See UMaterialInstance::EnforceFinal. Kept apart from FMaterialInstanceFinalStash, the overrides stashed can be
 * discarded while the values stay keyed as they are.
 */
USTRUCT()
struct FMaterialInstanceLayerValueKeys
{
	GENERATED_BODY()

	/** The layer guids of the stack the instance's layer and blend parameter values are keyed by. Empty when that is the stack they were authored against. */
	UPROPERTY()
	TArray<FGuid> LayerValueGuids;

	/** The layers of the dormant values below. The first entry is not a layer. */
	UPROPERTY()
	TArray<FGuid> DormantLayerGuids;

	/**
	 * Dormant layer and blend parameter values: those of layers the stack the instance's values are keyed by does not have,
	 * keyed by DormantLayerGuids. They come back when a stack with their layer is the one the values are keyed by.
	 */
	UPROPERTY()
	TArray<FScalarParameterValue> ScalarParameterValues;

	UPROPERTY()
	TArray<FVectorParameterValue> VectorParameterValues;

	UPROPERTY()
	TArray<FDoubleVectorParameterValue> DoubleVectorParameterValues;

	UPROPERTY()
	TArray<FTextureParameterValue> TextureParameterValues;

	UPROPERTY()
	TArray<FTextureCollectionParameterValue> TextureCollectionParameterValues;

	UPROPERTY()
	TArray<FParameterCollectionParameterValue> ParameterCollectionParameterValues;

	UPROPERTY()
	TArray<FRuntimeVirtualTextureParameterValue> RuntimeVirtualTextureParameterValues;

	UPROPERTY()
	TArray<FSparseVolumeTextureParameterValue> SparseVolumeTextureParameterValues;

	UPROPERTY()
	TArray<FFontParameterValue> FontParameterValues;

	UPROPERTY()
	TArray<FToonProfileParameterValue> ToonProfileParameterValues;

	UPROPERTY()
	TArray<FMaterialCacheFieldParameterValue> MaterialCacheFieldParameterValues;
};

#if WITH_EDITORONLY_DATA

/**
 * Editor-only build, final-stash and enumeration data for UMaterialInstance.
 */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceBuildData
{
	GENERATED_BODY()

	UE_API void SetStaticSwitchParameterValueEditorOnly(const FMaterialParameterInfo& ParameterInfo, bool Value);
	UE_API void SetStaticComponentMaskParameterValueEditorOnly(const FMaterialParameterInfo& ParameterInfo, FStaticComponentMaskValue Value);

#if WITH_EDITOR
	/** Sets the instance's own layer stack, or clears it when LayersValue matches the parent's. Refused below a final ancestor. Returns true if the stack changed. */
	UE_API bool SetMaterialLayers(const FMaterialLayersFunctions& LayersValue);

	/** Returns true if the instance may override static parameters, and so introduce a new shader permutation, when it derives from CandidateParent. */
	UE_API bool IsStaticPermutationAllowedForCandidateParent(UMaterialInterface* CandidateParent) const;

	/**
	 * Returns true if a static switch or component mask override of InParameterInfo is stashed for a final ancestor.
	 * InParameterInfo is keyed by the layer stack the instance renders with, as the editor lists its parameters.
	 */
	UE_API bool IsStaticParameterStashedForFinal(const FMaterialParameterInfo& InParameterInfo) const;

	/**
	 * Discards the overrides stashed for a final ancestor, so they do not come back if the instance stops having one.
	 * Returns false if there were none. The rendered result does not change.
	 */
	UE_API bool ClearStashedStaticPermutationOverrides();

	/**
	 * Recomputes the static permutations of the loaded descendants after bFinal changed, and rebuilds their open instance editors.
	 * PostEditChangeProperty does this for an edit of bFinal. Code that sets bFinal without a property change event calls it, such as
	 * the material instance editor applying its copy of the flag, which is also its undo and redo path.
	 */
	UE_API void RefreshDescendantsAfterFinalChange();

	/** Returns the enumeration object at Index, from the nearest instance in the parent chain that has one, or null if none has. */
	UE_API TSoftObjectPtr<UObject> GetEnumerationObject(int32 Index) const;

	/** Refreshes the parameter names from their expressions, and reinitializes the render resources if any changed. */
	UE_API void UpdateParameterNames();
#endif // WITH_EDITOR

	/** Array of enumeration objects for use by scalar parameter enumeration indices. */
	UPROPERTY()
	TArray<TSoftObjectPtr<UObject>> EnumerationObjects;

	/** Overrides stashed for a final ancestor, see EnforceFinal. Kept on the instance, the editor only data object is also cooked for cooked editors. */
	UPROPERTY()
	FMaterialInstanceFinalStash FinalStash;

	/** Set while the instance's layer and blend parameter values are keyed by a stack other than the one they were authored against, see EnforceFinal. */
	UPROPERTY()
	FMaterialInstanceLayerValueKeys LayerValueKeys;

	UPROPERTY()
	TArray<FGuid> ReferencedTextureGuids;
};

#endif // WITH_EDITORONLY_DATA

#undef UE_API
