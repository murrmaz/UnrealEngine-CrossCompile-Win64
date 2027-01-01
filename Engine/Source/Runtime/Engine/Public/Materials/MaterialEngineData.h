// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Engine/EngineTypes.h"
#include "Materials/Material.h"
#include "Materials/MaterialInterfaceEngineData.h"
#include "Materials/MaterialInterfaceExtension.h"

#include "MaterialEngineData.generated.h"

#define UE_API ENGINE_API

class UNeuralProfile;
class UPhysicalMaterial;
class UPhysicalMaterialMask;
class UToonProfile;

/**
 * Standalone Engine-layer property partial for UMaterial (physical materials and RenderTrace outputs).
 * Separate from FMaterialEngineData because overriding partials cannot declare UPROPERTYs.
 */
UPARTIAL(UMaterial)
struct FMaterialEngineProperties
{
	GENERATED_BODY()

	FMaterialEngineProperties()
		: PhysMaterial(nullptr)
		, PhysMaterialMask(nullptr)
	{
	}

	/** Physical material to use for this graphics material. Used for sounds, effects etc. */
	UPROPERTY(EditAnywhere, Category = PhysicalMaterial)
	TObjectPtr<UPhysicalMaterial> PhysMaterial;

	/** Physical material mask to use for this graphics material. Used for sounds, effects etc. */
	UPROPERTY(EditAnywhere, Category = PhysicalMaterial)
	TObjectPtr<UPhysicalMaterialMask> PhysMaterialMask;

	/** Physical material mask map to use for this graphics material. Used for sounds, effects etc. */
	UPROPERTY(EditAnywhere, Category = PhysicalMaterialMask)
	TObjectPtr<UPhysicalMaterial> PhysicalMaterialMap[EPhysicalMaterialMaskColor::MAX];

	UPROPERTY()
	TArray<TObjectPtr<UPhysicalMaterial>> RenderTracePhysicalMaterialOutputs;
};

/**
 * Engine-layer overriding partial for UMaterial: physical material, profile, and RenderTrace output accessors.
 */
UPARTIAL(UMaterial)
struct FMaterialEngineData : public FMaterialInterfaceEngineData
{
	GENERATED_BODY()

	UE_API FMaterialEngineData();
	UE_API virtual ~FMaterialEngineData() override;

	UE_API virtual UPhysicalMaterial* GetPhysicalMaterial() const override;
	UE_API virtual UPhysicalMaterialMask* GetPhysicalMaterialMask() const override;
	UE_API virtual UPhysicalMaterial* GetPhysicalMaterialFromMap(int32 Index) const override;

	UE_API virtual UNeuralProfile* GetNeuralProfile_Internal() const override;
	UE_API virtual uint32 NumToonProfile_Internal() const override;
	UE_API virtual UToonProfile* GetToonProfile_Internal(uint32 Index) const override;
	UE_API virtual const FDefaultToonProfileEntry* GetToonProfileEntry_Internal(uint32 Index) const override;

	/**
	 * Return the array of physical materials associated with the RenderTrace material outputs.
	 * @return The physical material array.
	 */
	UE_API TArrayView<const TObjectPtr<UPhysicalMaterial>> GetRenderTracePhysicalMaterialOutputs() const;

	/**
	 * Set the array of physical materials associated with the RenderTrace material outputs.
	 */
	UE_API void SetRenderTracePhysicalMaterialOutputs(TArrayView<TObjectPtr<UPhysicalMaterial>> PhysicalMaterials);
};

/** The work RenderAssets asks of the Engine data of a material: render trace outputs, render proxy profiles and editor notifications. */
UPARTIAL(UMaterial)
struct FMaterialEngineExtension : public FMaterialInterfaceExtension
{
	GENERATED_BODY()

	virtual bool HasRenderTraceOutputs() const override;
	virtual void SyncRenderProxyProfiles(FMaterialRenderProxy& Proxy) override;
#if WITH_EDITORONLY_DATA
	virtual bool IsTextureStreamingDataOutdated(int32 CurrentVersion) const override;
	virtual bool IsTextureStreamingDataSorted() const override;
	virtual void SetTextureStreamingDataSorted(bool bSorted) override;
	virtual void ResetTextureStreamingDataBuildState(int32 Version) override;
	virtual bool GetAssetImportDataJson(FString& OutJson) const override;
	virtual FGuid GetBuildLightingGuid() const override;
	virtual void SetBuildLightingGuid(const FGuid& Guid) override;
	virtual bool UpdateLightmassTextureTracking() override;
	virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const override;
	virtual bool IsFrontMaterialConnected(bool bCheckRefractionMismatch) const override;
#endif
#if WITH_EDITOR
	virtual void OnEditorMaterialChanged() override;
	virtual void OnEditorReferencedTexturesChanged() override;
	virtual void RecompileWithDependents() override;
	virtual bool GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures, TArray<FName>* OutTextureParamNames, FStaticParameterSet* InStaticParameterSet, ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality) override;
	virtual bool SetMaterialUsageEditor(int32 Usage) override;
	virtual void RebuildShadingModelField() override;
#endif
};

#undef UE_API
