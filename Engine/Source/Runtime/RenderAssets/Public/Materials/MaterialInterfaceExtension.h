// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Materials/MaterialInterface.h"

#include "MaterialInterfaceExtension.generated.h"

class FArchive;
class FDataValidationContext;
class FMaterialRenderProxy;
class FMaterialUpdateContext;
class UMaterialFunctionInterface;
class UMaterialInstance;
class UTexture;
enum class EMaterialShaderPrecompileMode;
struct FMaterialInstanceBasePropertyOverrides;
struct FStaticParameterSet;

namespace UE::Materials
{
	class FMaterialProfileType;
}

/**
 * Per-material work on data that a module above RenderAssets adds to materials. Reach it with GetPartial<FMaterialInterfaceExtension>().
 * These defaults are for materials without such data: their overrides are redundant and equivalent, they have no render trace outputs
 * and no toon profile type, and every notification does nothing. The module that adds the data overrides them in partials of UMaterial and UMaterialInstance that derive
 * from this one.
 */
UPARTIAL(UMaterialInterface)
struct FMaterialInterfaceExtension
{
	GENERATED_BODY()

	virtual ~FMaterialInterfaceExtension() = default;

	/** True when the instance's extension overrides that reach the renderer match those of Parent. */
	virtual bool AreRenderRelevantExtensionOverridesRedundant(const UMaterialInterface& Parent) const { return true; }
	/** True when the instance's extension overrides that never reach the renderer match those of Parent. */
	virtual bool AreNonRenderExtensionOverridesRedundant(const UMaterialInterface& Parent) const { return true; }
	/** True when the instance's extension overrides are the same as those of Other. */
	virtual bool AreExtensionOverridesEquivalent(const UMaterialInstance& Other) const { return true; }
	/** The profile type the render proxy resolves toon profile parameters with, null without a renderer that has one. */
	virtual const UE::Materials::FMaterialProfileType* GetToonProfileType() const { return nullptr; }
	/** Caches the toon profiles of the instance's parent, with this instance's toon profile parameters applied. */
	virtual void PropagateInstanceToonProfiles() {}
	/** True when the material writes render trace outputs. */
	virtual bool HasRenderTraceOutputs() const { return false; }
	/** Sends the profiles in the extension data to Proxy on the render thread. The material sends its subsurface and specular profiles itself. */
	virtual void SyncRenderProxyProfiles(FMaterialRenderProxy& Proxy) {}
	/** Fixes up extension data of an instance loaded from an older version, at the point where the instance serializes its own data. */
	virtual void SerializeLegacyExtensionData(FArchive& Ar) {}

#if WITH_EDITORONLY_DATA
	// The editor build data of the material: texture streaming build state, import source, lighting guid, the textures and
	// functions it was built from and the final stash of an instance. Without that data streaming data counts as sorted,
	// there is no import source or lighting guid, and nothing is tracked or found.

	/** True when the texture streaming data was built with a data version other than CurrentVersion and must be dropped. */
	virtual bool IsTextureStreamingDataOutdated(int32 CurrentVersion) const { return false; }
	virtual bool IsTextureStreamingDataSorted() const { return true; }
	virtual void SetTextureStreamingDataSorted(bool bSorted) {}
	/** Marks the texture streaming data as unsorted and complete, built with the given data version. */
	virtual void ResetTextureStreamingDataBuildState(int32 Version) {}
	/** Sets OutJson to the source files the material was imported from and returns true, or returns false if it has none. */
	virtual bool GetAssetImportDataJson(FString& OutJson) const { return false; }
	virtual FGuid GetBuildLightingGuid() const { return FGuid(); }
	virtual void SetBuildLightingGuid(const FGuid& Guid) {}
	/** Records the lighting guids of the textures the material uses. Returns true if they changed since they were last recorded. */
	virtual bool UpdateLightmassTextureTracking() { return false; }
	/** Calls Predicate with each material function the material's graph uses, until it returns false. Returns false if it did. */
	virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const { return true; }
	/** True when the front material input of the material is connected, and with bCheckRefractionMismatch the refraction input agrees with it. */
	virtual bool IsFrontMaterialConnected(bool bCheckRefractionMismatch) const { return false; }
	/** Drops the static permutation parameters an instance stashed when it was made final. */
	virtual void ClearFinalStash() {}
#endif // WITH_EDITORONLY_DATA

#if WITH_EDITOR
	/** The material's settings or parameters changed in the editor. */
	virtual void OnEditorMaterialChanged() {}
	/** The textures the material references changed in the editor. */
	virtual void OnEditorReferencedTexturesChanged() {}
	/** Recompiles the material for rendering, with everything that renders with it. */
	virtual void RecompileWithDependents() {}

	/** Finds the textures that the graph of InProperty samples. Returns false if the material has no graph to search. */
	virtual bool GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures, TArray<FName>* OutTextureParamNames, FStaticParameterSet* InStaticParameterSet, ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality) { return false; }
	/** Turns on a usage flag the material lacks, recompiling it, as an edit in the editor. Returns true if the material can be used that way. */
	virtual bool SetMaterialUsageEditor(int32 Usage) { return false; }
	/** Recomputes the shading models the material's graph produces. */
	virtual void RebuildShadingModelField() {}
	/** Recaches the instance's parameter overrides from its parent. Returns true if they changed. */
	virtual bool UpdateParameters() { return false; }
	virtual bool HasStashedStaticPermutationOverrides() const { return false; }
	/** Restores the static permutation the instance stashed if a final ancestor forbids its own. Returns true if it changed anything. */
	virtual bool EnforceFinal() { return false; }
	/** Validates the instance's static permutation against its parent chain for UMaterialInstance::IsDataValid. */
	virtual EDataValidationResult IsBuildDataValid(FDataValidationContext& Context) const { return EDataValidationResult::NotValidated; }
	/** Drops the instance's static permutation overrides when its parent no longer allows them. */
	virtual void ValidateStaticPermutationAllowed() {}
	virtual void UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialInstanceBasePropertyOverrides& NewBasePropertyOverrides, bool bForceStaticPermutationUpdate, FMaterialUpdateContext* MaterialUpdateContext) {}
	/** Appends the lighting guids of the textures the instance used when its shaders were last cached. */
	virtual void AppendReferencedTextureGuids(TArray<FGuid>& OutGuids) const {}
	/** The instance's parent changed in the editor: refreshes which static permutation overrides its descendants may keep. */
	virtual void OnParentChangedEditor() {}
	virtual void ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode) {}
	/** Folds the instance's parameter state id into CurrentCRC. Without one it returns CurrentCRC. */
	virtual uint32 AppendParameterStateIdCRC(uint32 CurrentCRC) const { return CurrentCRC; }
#endif
};
