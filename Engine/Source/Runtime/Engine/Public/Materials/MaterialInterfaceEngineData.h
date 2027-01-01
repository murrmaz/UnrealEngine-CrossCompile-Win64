// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Engine/BlendableInterface.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialParameters.h"
#include "Math/BoxSphereBounds.h"

#include "MaterialInterfaceEngineData.generated.h"

#define UE_API ENGINE_API

class FSceneView;
class UFont;
class UNeuralProfile;
class UPhysicalMaterial;
class UPhysicalMaterialMask;
class URuntimeVirtualTexture;
class USparseVolumeTexture;
class UTextureCollection;
class UToonProfile;
struct FMaterialCachedTexturesSamplingInfo;
struct FMeshUVChannelInfo;
struct FStreamingRenderAssetPrimitiveInfo;

USTRUCT()
struct FDefaultToonProfileEntry
{
	GENERATED_USTRUCT_BODY()

	FDefaultToonProfileEntry()
		: ToonProfile(nullptr)
		, ParameterName()
	{
	}

	FDefaultToonProfileEntry(ENoInit) {}

	/** The toon profile used for this parameter name. */
	UPROPERTY()
	TObjectPtr<UToonProfile> ToonProfile;

	/** The parameter name. Used for debugging and also to for quick matching of the entries. */
	UPROPERTY()
	FName ParameterName;
};

/**
 * Engine-layer partial for UMaterialInterface: post-process blendable interface, physical material accessors,
 * toon and neural profiles, and Engine-type material parameter getters.
 */
UPARTIAL(UMaterialInterface)
struct FMaterialInterfaceEngineData : public IBlendableInterface
{
	GENERATED_BODY()

	UE_API FMaterialInterfaceEngineData();
	UE_API virtual ~FMaterialInterfaceEngineData();

	/** Tells the editor's object cache the material is going away. Called by the partial lifecycle, also from modules with material subclasses. */
	UE_API void BeginDestroy();

	/** Toon Profile. For internal usage, not editable/visible */
	UPROPERTY()
	TArray<FDefaultToonProfileEntry> ToonProfiles;

	/** Neural network profile. For internal usage, not editable/visible */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = PostProcessMaterial, meta = (DisplayName = "Neural Profile"))
	TObjectPtr<class UNeuralProfile> NeuralProfile;

	//~ Begin IBlendableInterface Interface
	UE_API virtual void OverrideBlendableSettings(FSceneView& View, float Weight) const override;
	//~ End IBlendableInterface Interface

	/**
	 * Return a pointer to the physical material used by this material instance.
	 * @return The physical material.
	 */
	UFUNCTION(BlueprintCallable, Category = "Physics|Material")
	UE_API virtual UPhysicalMaterial* GetPhysicalMaterial() const;

	/**
	 * Return a pointer to the physical material mask used by this material instance.
	 * @return The physical material.
	 */
	UFUNCTION(BlueprintCallable, Category = "Physics|Material")
	UE_API virtual UPhysicalMaterialMask* GetPhysicalMaterialMask() const;

	/**
	 * Return a pointer to the physical material from mask map at given index.
	 * @return The physical material.
	 */
	UFUNCTION(BlueprintCallable, Category = "Physics|Material")
	UE_API virtual UPhysicalMaterial* GetPhysicalMaterialFromMap(int32 Index) const;

	UE_API virtual uint32 NumToonProfile_Internal() const;
	UE_API virtual UToonProfile* GetToonProfile_Internal(uint32 Index) const; // This could be deprecated in favor of GetToonProfileEntry_Internal.
	UE_API virtual const FDefaultToonProfileEntry* GetToonProfileEntry_Internal(uint32 Index) const;
	UE_DEPRECATED(5.8, "Deprecated, using toon profile parameters instead of a single override on instance.")
	UE_API virtual UToonProfile* GetToonProfileOverride_Internal() const;

	UE_API virtual UNeuralProfile* GetNeuralProfile_Internal() const;

	UE_API bool GetTextureCollectionParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UTextureCollection*& OutValue, bool bOveriddenOnly = false) const;
	UE_API bool GetRuntimeVirtualTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, URuntimeVirtualTexture*& OutValue, bool bOveriddenOnly = false) const;
	UE_API bool GetSparseVolumeTextureParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, USparseVolumeTexture*& OutValue, bool bOveriddenOnly = false) const;
	UE_API bool GetToonProfileParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UToonProfile*& OutValue, bool bOveriddenOnly = false) const;
	UE_API bool GetFontParameterValue(const FHashedMaterialParameterInfo& ParameterInfo, UFont*& OutFontValue, int32& OutFontPage, bool bOveriddenOnly = false) const;
};

namespace UE::MaterialEngine
{
	UE_API void GetStreamingRenderAssetPrimitiveInfo(
		const FMaterialCachedTexturesSamplingInfo& CachedSamplingInfo,
		const FBoxSphereBounds& ComponentBounds,
		const float ComponentScaling,
		const FMeshUVChannelInfo& InUVChannelData,
		const EMaterialQualityLevel::Type& MaterialQualityLevel,
		TArray<FStreamingRenderAssetPrimitiveInfo>& OutStreamingTextures);
}

#undef UE_API
