// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Engine/EngineTypes.h"
#include "Materials/MaterialInstance.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "Materials/MaterialInterfaceExtension.h"
#include "Materials/MaterialParameters.h"
#include "Misc/Guid.h"

#include "MaterialInstanceEngineData.generated.h"

#define UE_API ENGINE_API

class UPhysicalMaterial;
class UPhysicalMaterialMask;
class UToonProfile;

/**
 * Standalone Engine-layer property partial for UMaterialInstance (physical materials and toon profiles).
 * Separate from FMaterialInstanceEngineData because overriding partials cannot declare UPROPERTYs.
 */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceEngineProperties
{
	GENERATED_BODY()

	FMaterialInstanceEngineProperties()
		: PhysMaterial(nullptr)
	{
		for (TObjectPtr<UPhysicalMaterial>& PhysMat : PhysicalMaterialMap)
		{
			PhysMat = nullptr;
		}
	}

	/** Physical material to use for this graphics material. Used for sounds, effects etc. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = MaterialInstance)
	TObjectPtr<class UPhysicalMaterial> PhysMaterial;

	/** Physical material map used with physical material mask, when it exists. */
	UPROPERTY(EditAnywhere, Category = PhysicalMaterialMask)
	TObjectPtr<class UPhysicalMaterial> PhysicalMaterialMap[EPhysicalMaterialMaskColor::MAX];

	/** Defines ToonProfile override used by this instance. If not set, it uses the parent ones. */
	UPROPERTY()
	TObjectPtr<class UToonProfile> ToonProfileOverride_DEPRECATED;

	/**
	 * Stores the toon profiles from the parents, with overrides applied from this material instance.
	 */
	TArray<FDefaultToonProfileEntry> MaterialInstanceToonProfiles;
};

/**
 * Engine-layer overriding partial for UMaterialInstance: physical material and profile accessors.
 */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceEngineData : public FMaterialInterfaceEngineData
{
	GENERATED_BODY()

	UE_API FMaterialInstanceEngineData();
	UE_API virtual ~FMaterialInstanceEngineData() override;

	UE_API virtual UPhysicalMaterial* GetPhysicalMaterial() const override;
	UE_API virtual UPhysicalMaterialMask* GetPhysicalMaterialMask() const override;
	UE_API virtual UPhysicalMaterial* GetPhysicalMaterialFromMap(int32 Index) const override;

	UE_API virtual uint32 NumToonProfile_Internal() const override;
	UE_API virtual UToonProfile* GetToonProfile_Internal(uint32 Index) const override;
	UE_API virtual const FDefaultToonProfileEntry* GetToonProfileEntry_Internal(uint32 Index) const override;
	UE_DEPRECATED_OVERRIDE(5.8, "Deprecated, using toon profile parameters instead of a single override on instance.")
	UE_API virtual UToonProfile* GetToonProfileOverride_Internal() const override;
};

/** The work RenderAssets asks of the Engine data of a material instance: override redundancy and equivalence, profiles, legacy fixups and editor notifications. */
UPARTIAL(UMaterialInstance)
struct FMaterialInstanceEngineExtension : public FMaterialInterfaceExtension
{
	GENERATED_BODY()

	virtual bool AreRenderRelevantExtensionOverridesRedundant(const UMaterialInterface& Parent) const override;
	virtual bool AreNonRenderExtensionOverridesRedundant(const UMaterialInterface& Parent) const override;
	virtual bool AreExtensionOverridesEquivalent(const UMaterialInstance& Other) const override;
	virtual const UE::Materials::FMaterialProfileType* GetToonProfileType() const override;
	virtual void PropagateInstanceToonProfiles() override;
	virtual void SyncRenderProxyProfiles(FMaterialRenderProxy& Proxy) override;
	virtual void SerializeLegacyExtensionData(FArchive& Ar) override;
#if WITH_EDITORONLY_DATA
	virtual bool IsTextureStreamingDataOutdated(int32 CurrentVersion) const override;
	virtual bool IsTextureStreamingDataSorted() const override;
	virtual void SetTextureStreamingDataSorted(bool bSorted) override;
	virtual void ResetTextureStreamingDataBuildState(int32 Version) override;
	virtual bool GetAssetImportDataJson(FString& OutJson) const override;
	virtual FGuid GetBuildLightingGuid() const override;
	virtual void SetBuildLightingGuid(const FGuid& Guid) override;
	virtual bool UpdateLightmassTextureTracking() override;
	virtual void ClearFinalStash() override;
#endif
#if WITH_EDITOR
	virtual void OnEditorMaterialChanged() override;
	virtual void OnEditorReferencedTexturesChanged() override;
	virtual void RecompileWithDependents() override;
	virtual bool SetMaterialUsageEditor(int32 Usage) override;
	virtual bool UpdateParameters() override;
	virtual bool HasStashedStaticPermutationOverrides() const override;
	virtual bool EnforceFinal() override;
	virtual EDataValidationResult IsBuildDataValid(FDataValidationContext& Context) const override;
	virtual void ValidateStaticPermutationAllowed() override;
	virtual void UpdateStaticPermutation(const FStaticParameterSet& NewParameters, FMaterialInstanceBasePropertyOverrides& NewBasePropertyOverrides, bool bForceStaticPermutationUpdate, FMaterialUpdateContext* MaterialUpdateContext) override;
	virtual void AppendReferencedTextureGuids(TArray<FGuid>& OutGuids) const override;
	virtual void OnParentChangedEditor() override;
	virtual void ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode) override;
	virtual uint32 AppendParameterStateIdCRC(uint32 CurrentCRC) const override;
#endif
};

#undef UE_API
