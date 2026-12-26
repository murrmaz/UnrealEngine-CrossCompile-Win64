// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Rendering/SubstrateMaterialShared.h"
#include "SubstrateDefinitions.h"
#include "UObject/ObjectMacros.h"
#if WITH_EDITOR
#include "MaterialExpressionIO.h"
#include "Materials/MaterialExpression.h"
#include "Materials/MaterialParameters.h"
#endif
#include "MaterialExpressionSubstrate.generated.h"

#define UE_API MATERIALBUILD_API

class UMaterialEditorOnlyData;
struct FSubstrateOperator;

namespace MIR
{
	struct FValueRef;
};

// Note: the Substrate nodes that hold Engine-only types (Shading Models, Slab, Eye, Convert Material Attributes)
// and the deprecated CompileSubstrateBlendFunction live in Engine, see Materials/MaterialExpressionSubstrateEngineTypes.h.

///////////////////////////////////////////////////////////////////////////////
// BSDF nodes

#if WITH_EDITOR
// UMaterialExpressionSubstrateBSDF can only be used for Substrate nodes ouputing SubstrateData that would need a preview,
UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, Abstract, DisplayName = "Substrate Expression", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateBSDF : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()

	float DielectricSpecularToF0(float SpecularIn)
	{
		return 0.08f * SpecularIn;
	};
};


UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Simple Clear Coat", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateSimpleClearCoatBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Defines the diffused albedo, the percentage of light reflected as diffuse from the surface. (type = float3, unit = unitless, defaults to 0.18)
	 */
	UPROPERTY()
	FExpressionInput DiffuseAlbedo;

	/**
	 * Defines the color and brightness of the specular highlight where the surface is facing the camera. Each specular contribution will fade to black as F0 drops below 0.02. (type = float3, unit = unitless, defaults to plastic 0.04)
	 */
	UPROPERTY()
	FExpressionInput F0;

	/**
	 * Controls how rough the bottom layer of the material is. Roughness of 0 (smooth) is a mirror reflection and 1 (rough) is completely matte or diffuse. (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Roughness;

	/**
	 * Controls the coverage of the clear coat layer: 0 means no clear coat, 1 means coat is fully visible. (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput ClearCoatCoverage;

	/**
	 * Controls how rough the top layer of the material is. Roughness of 0 (smooth) is a mirror reflection and 1 (rough) is completely matte or diffuse. (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput ClearCoatRoughness;

	/**
	 * Take the surface normal as input. The normal is considered tangent or world space according to the space properties on the main material node. (type = float3, unit = unitless, defaults to vertex normal)
	 */
	UPROPERTY()
	FExpressionInput Normal;

	/**
	 * Emissive color of the medium (type = float3, unit = luminance, default = 0)
	 */
	UPROPERTY()
	FExpressionInput EmissiveColor;

	/**
	 * The bottom layer normal. Only used when r.ClearCoatNormal is 1. The normal is considered tangent or world space according to the space properties on the main material node. (type = float3, unit = unitless, defaults to vertex normal)
	 */
	UPROPERTY()
	FExpressionInput BottomNormal;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	virtual FName GetInputName(int32 InputIndex) const override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Volumetric-Fog-Cloud BSDF", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateVolumetricFogCloudBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	* The single scattering Albedo defining the overall color of the Material (type = float3, unit = unitless, default = 0)
	*/
	UPROPERTY()
	FExpressionInput Albedo;

	/**
	 * The rate at which light is absorbed or scattered by the medium. Mean Free Path = 1 / Extinction. (type = float3, unit = 1/m, default = 0)
	 */
	UPROPERTY()
	FExpressionInput Extinction;

	/**
	 * Emissive color of the medium (type = float3, unit = luminance, default = 0)
	 */
	UPROPERTY()
	FExpressionInput EmissiveColor;

	/**
	 * Ambient occlusion: 1 means no occlusion while 0 means fully occluded. (type = float, unit = unitless, default = 1)
	 */
	UPROPERTY()
	FExpressionInput AmbientOcclusion;

	/** Enabling this corresponds to selecting the Unlit shading model from the legacy material system. In this case, only the Emissive input will be considered. */
	UPROPERTY(EditAnywhere, Category = Shading, meta = (DisplayName = "Unlit (EmissiveOnly)"))
	uint32 bEmissiveOnly : 1;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;

	UE_API static FSubstrateOperator* SubstrateGenerateMaterialTopologyTreeCommon(
		struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex,
		const FExpressionInput& EmissiveColor,
		const FExpressionInput& AmbientOcclusion);

	UE_API static MIR::FValueRef BuildCommon(FMaterialEmitter& Em,
		FExpressionInput& Albedo, FExpressionInput& Extinction, FExpressionInput& EmissiveColor, FExpressionInput& AmbientOcclusion,
		bool bEmissiveOnly,
		const class UMaterialEditorOnlyData* EditorOnlyData = nullptr /*Used to provide default values from the root node pins*/);
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Unlit BSDF", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateUnlitBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	* Emissive color on top of the surface (type = float3, unit = Luminance, default = 0)
	*/
	UPROPERTY()
	FExpressionInput EmissiveColor;

	/**
	 * The amount of transmitted light from the back side of the surface to the front side of the surface (type = float3, unit = unitless, defaults to 1)
	 */
	UPROPERTY()
	FExpressionInput TransmittanceColor;

	/**
	 * The surface normal. Only used for refraction effects when `IOR` or `pixel normal offset` modes are selected.
	 */
	UPROPERTY()
	FExpressionInput Normal;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Hair BSDF", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateHairBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()
		
	/**
	 * Hair fiber base color resulting from single and multiple scattering combined. (type = float3, unit = unitless, defaults to black)
	 */
	UPROPERTY()
	FExpressionInput BaseColor;
	
	/**
	 * Amount of light scattering, only available for non-HairStrand rendering (type = float, unit = unitless, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput Scatter;
		
	/**
	 * Specular (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Specular;
		
	/**
	 * Controls how rough the Material is. Roughness of 0 (smooth) is a mirror reflection and 1 (rough) is completely matte or diffuse (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Roughness;

	/**
	 * How much light contributs when lighting hairs from the back side opposite from the view, only available for HairStrand rendering (type = float3, unit = unitless, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput Backlit;

	/**
	 * Tangent (type = float3, unit = unitless, defaults to +X vector)
	 */
	UPROPERTY()
	FExpressionInput Tangent;

	/**
	 * Emissive color on top of the surface (type = float3, unit = luminance, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput EmissiveColor;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Single Layer Water BSDF", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateSingleLayerWaterBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Surface base color. (type = float3, unit = unitless, defaults to black)
	 */
	UPROPERTY()
	FExpressionInput BaseColor;

	/**
	 * Whether the surface represents a dielectric (such as plastic) or a conductor (such as metal). (type = float, unit = unitless, defaults to 0 = dielectric)
	 */
	UPROPERTY()
	FExpressionInput Metallic;

	/**
	 * Specular amount (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Specular;

	/**
	 * Controls how rough the Material is. Roughness of 0 (smooth) is a mirror reflection and 1 (rough) is completely matte or diffuse (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Roughness;

	/**
	 * The normal of the surface (type = float3, unit = unitless, defaults to +Z vector)
	 */
	UPROPERTY()
	FExpressionInput Normal;

	/**
	 * Emissive color on top of the surface (type = float3, unit = luminance, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput EmissiveColor;

	/**
	 * Opacity of the material layered on top of the water (type = float3, unit = unitless, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput TopMaterialOpacity;

	/**
	* The single scattering Albedo defining the overall color of the Material (type = float3, unit = unitless, default = 0)
	 */
	UPROPERTY()
	FExpressionInput WaterAlbedo;

	/**
	 * The rate at which light is absorbed or out-scattered by the medium. Mean Free Path = 1 / Extinction. (type = float3, unit = 1/cm, default = 0)
	 */
	UPROPERTY()
	FExpressionInput WaterExtinction;

	/**
	 * Anisotropy of the volume with values lower than 0 representing back-scattering, equal 0 representing isotropic scattering and greater than 0 representing forward scattering. (type = float, unit = unitless, defaults to 0)
	 */
	UPROPERTY()
	FExpressionInput WaterPhaseG;

	/**
	 * A scale to apply on the scene color behind the water surface. It can be used to approximate caustics for instance. (type = float3, unit = unitless, defaults to 1)
	 */
	UPROPERTY()
	FExpressionInput ColorScaleBehindWater;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Light Function", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateLightFunction : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * The output color of the light function
	 */
	UPROPERTY()
	FExpressionInput Color;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;

	UE_API static FSubstrateOperator* SubstrateGenerateMaterialTopologyTreeCommon(
		struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex);

	UE_API static MIR::FValueRef BuildCommon(FMaterialEmitter& Em,
		FExpressionInput& Color,
		const UMaterialEditorOnlyData* EditorOnlyData = nullptr);
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Toon BSDF", meta = (DevelopmentStatus = "Experimental"), Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateToonBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Surface base color. (type = float3, unit = unitless, defaults to 0.18 grey)
	 */
	UPROPERTY()
	FExpressionInput BaseColor;

	/**
	 * Surface metallic value to transition from a dielectric to a conductor. (type = float, unit = unitless, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput Metallic;

	/**
	 * Surface specular value. (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Specular;

	/**
	 * Controls how rough the Material is. Roughness of 0 (smooth) is a mirror reflection and 1 (rough) is completely matte or diffuse. When using anisotropy, it is the roughness used along the Tangent axis. (type = float, unit = unitless, defaults to 0.5)
	 */
	UPROPERTY()
	FExpressionInput Roughness;

	/**
	 * The normal of the surface (type = float3, unit = unitless, defaults to +Z vector)
	 */
	UPROPERTY()
	FExpressionInput Normal;

	/**
	 * Emissive color on top of the surface (type = float3, unit = luminance, defaults to black)
	 */
	UPROPERTY()
	FExpressionInput EmissiveColor;

	/**
	 * UVs used to render the diffuse, specular or any other artistic pattern. It can only store data in [0,1].
	 */
	UPROPERTY()
	FExpressionInput PatternUVs;

	/**
	 * Controls the anisotropy factor of the roughness. Positive value elongates the specular lobe along the Tangent vector, Negative value elongates the specular lobe along the perpendicular of the Tangent. (type = float, unit = unitless).
	 */
	UPROPERTY()
	FExpressionInput Anisotropy;

	/**
	* Take a surface tangent as input. The tangent is considered tangent or world space according to the space properties on the main material node. (type = float3, unit = unitless, defaults to vertex tangent)
	*/
	UPROPERTY()
	FExpressionInput Tangent;

	/**
	 * Toon profile input parameter.  (type = ToonProfile, unit = unitless, defaults to default toon profile)
	 */
	UPROPERTY()
	FExpressionInput ToonProfile;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};


UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Volumetric 6 Axes BSDF", meta = (DevelopmentStatus = "Experimental"), Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateVolumetric6AxisBSDF : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Albedo of the volume material. (type = float3, unit = unitless, defaults to 0.18)
	 */
	UPROPERTY()
	FExpressionInput Albedo;

	/**
	 * The baked light scattering for axes A, B and C in RGB respectively. (type = float3, unit = unitless, defaults to 1.0f)
	 */
	UPROPERTY()
	FExpressionInput BakedScatteringABC;

	/**
	 * The baked light scattering for axes D, E and F in RGB respectively. (type = float3, unit = unitless, defaults to 1.0f)
	 */
	UPROPERTY()
	FExpressionInput BakedScatteringDEF;

	/**
	 * The A axis in local space. It must be normalised. (type = float3, unit = unitless, defaults to (1, 0, 0))
	 */
	UPROPERTY()
	FExpressionInput AAxis;

	/**
	 * The B axis in local space. It must be normalised. (type = float3, unit = unitless, defaults to (0, 1, 0))
	 */
	UPROPERTY()
	FExpressionInput BAxis;

	/**
	 * The C axis in local space. It must be normalised. (type = float3, unit = unitless, defaults to (0, 0, 1))
	 */
	UPROPERTY()
	FExpressionInput CAxis;

	/**
	 * The D axis in local space. It must be normalised. (type = float3, unit = unitless, defaults to (-1, 0, 0))
	 */
	UPROPERTY()
	FExpressionInput DAxis;

	/**
	 * The E axis in local space. It must be normalised. (type = float3, unit = unitless, defaults to (0,-1, 0))
	 */
	UPROPERTY()
	FExpressionInput EAxis;

	/**
	 * The F axis in local space. It must be normalised. (type = float3, unit = unitless, defaults to (0, 0,-1))
	 */
	UPROPERTY()
	FExpressionInput FAxis;

	/**
	 * The phase function to make the light scattering more forward or backward. It must be in [-1, 1]. (type = float, unit = unitless, defaults to 0.0)
	 */
	UPROPERTY()
	FExpressionInput PhaseG;

	/**
	 * The normal used to evaluate the diffuse environment lighting (sky light, Lumen GI) and the translucent lighting volume, in local space like the axes. It does not need to be normalised.
	 * When not connected, the normal is instead approximated from the axes weighted by their baked scattering. (type = float3, unit = unitless, defaults to the approximated normal)
	 */
	UPROPERTY()
	FExpressionInput EnvLightingNormalOverride;

	/**
	 * Scales the diffuse environment lighting (sky light, precomputed indirect lighting, Lumen GI) to simulate multiple scattering. This is because environment lighting does not use the pre baked scattering for each direction. It can be greater than 1. 
	 * It does not affect the translucent lighting volume direct lighting. (type = float3, unit = unitless, defaults to 1.0)
	 */
	UPROPERTY()
	FExpressionInput EnvLightingMultipleScatteringFactor;

	/**
	 * Controls the sharpness (directionality) of the diffuse environment lighting (sky light, precomputed indirect lighting, Lumen GI), similarly to the material Directional Lighting Intensity but only for the environment lighting.
	 * Values in [0, 1] make the lighting softer and more ambient (0 is ambient), values greater than 1 make it sharper and more directional. It does not affect the translucent lighting volume, nor ray traced lighting.
	 * With the full sky light SH and 3-band precomputed lighting, 0 is not fully ambient because only part of the second order SH band is scaled. (type = float, unit = unitless, defaults to 1.0, range is [0,10])
	 */
	UPROPERTY()
	FExpressionInput EnvLightingSharpness;

	/**
	 * Emissive color on top of the surface (type = float3, unit = luminance, defaults to black)
	 */
	UPROPERTY()
	FExpressionInput EmissiveColor;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Post Process", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstratePostProcess : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * The output color of the post process: it represents a color added over the back buffer, or a color multiplied if the Substrate blend mode is TransmittanceOnly.
	 */
	UPROPERTY()
	FExpressionInput Color;

	/**
	 * The coverage of the post process: the more the value is high, the less the back buffer will be visible. Only used if "Output Alpha" is enabled on the root node.
	 */
	UPROPERTY()
	FExpressionInput Opacity;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;

	UE_API static FSubstrateOperator* SubstrateGenerateMaterialTopologyTreeCommon(
		struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex);

	UE_API static MIR::FValueRef BuildCommon(FMaterialEmitter& Em,
		FExpressionInput& Color, FExpressionInput& Opacity,
		const UMaterialEditorOnlyData* EditorOnlyData = nullptr);
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate UI", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateUI : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * The output color of the UI element.
	 */
	UPROPERTY()
	FExpressionInput Color;

	/**
	 * The coverage of the UI element: the more the value is high, the less the back buffer will be visible.
	 */
	UPROPERTY()
	FExpressionInput Opacity;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;

	UE_API static FSubstrateOperator* SubstrateGenerateMaterialTopologyTreeCommon(
		struct FSubstrateTranslatorDataInterface& SubstrateTranslatorData, struct FGuid ThisExpressionGuid, class UMaterialExpression* Parent, int32 OutputIndex);

	UE_API static MIR::FValueRef BuildCommon(FMaterialEmitter& Em,
		FExpressionInput& Color, FExpressionInput& Opacity,
		const UMaterialEditorOnlyData* EditorOnlyData = nullptr);
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Convert To Decal", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateConvertToDecal : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * The Substrate material to convert to a decal.
	 */
	UPROPERTY()
	FExpressionInput DecalMaterial;

	/**
	 * The coverage of the decal (default 1)
	 */
	UPROPERTY()
	FExpressionInput Coverage;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR



///////////////////////////////////////////////////////////////////////////////
// Operator nodes

#if WITH_EDITOR
UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Horizontal Blend", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateHorizontalMixing : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()
		
	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput Background;

	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput Foreground;

	/**
	 * Lerp factor between Background (Mix == 0) and Foreground (Mix == 1).
	 */
	UPROPERTY()
	FExpressionInput Mix;

	/**
	 * Merge Background and Foreground into a single material by mixing their inputs rather than their evaluation. This makes lighting evaluation cheaper (Default: off)
	 */
	UPROPERTY(EditAnywhere, Category = Mode)
	uint32 bUseParameterBlending : 1;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Vertical Layer", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateVerticalLayering : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Substrate material layer on top of the Base material layer
	 */
	UPROPERTY()
	FExpressionInput Top;
	
	/**
	 * Substrate material layer below the Top material layer
	 */
	UPROPERTY()
	FExpressionInput Base;

	/**
	 * Thickness of the Top material layer in centimeter. Default value: 0.01cm.
	 * It can be modulated to achieve simple scattering/transmittance variation of the same material.
	 */
	UPROPERTY()
	FExpressionInput Thickness;

	/**
	 * Merge Top and Base into a single material by mixing their inputs rather than their evaluation. This makes lighting evaluation cheaper (Default: off)
	 */
	UPROPERTY(EditAnywhere, Category = Mode)
	uint32 bUseParameterBlending : 1;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
	virtual FName GetInputName(int32 InputIndex) const override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Add", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateAdd : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput A;
	
	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput B;

	/**
	 * Merge A and B into a single material by mixing their inputs rather than their evaluation. This makes lighting evaluation cheaper (Default: off)
	 */
	UPROPERTY(EditAnywhere, Category = Mode)
	uint32 bUseParameterBlending : 1;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Coverage Weight", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateWeight : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput A;
	
	/**
	 * Weight to apply to the Substrate material BSDFs
	 */
	UPROPERTY()
	FExpressionInput Weight;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Select", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateSelect : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput A;

	/**
	 * Substrate material
	 */
	UPROPERTY()
	FExpressionInput B;

	/**
	 * If <= Threshold, A is selected, otherwise B is selected. (Default: 0)
	 */
	UPROPERTY()
	FExpressionInput SelectValue;

	/**
	 * The threshold to use to select between A or B (Default: 0.5)
	 */
	UPROPERTY(EditAnywhere, Category = Mode, meta = (UIMin = 0.0, UIMax = 1.0, ClampMin = 0.0, ClampMax = 1.0))
	float Threshold;

	/**
	 * Select A and B using parameter blending for material evaluation. This makes lighting evaluation cheaper (Default: On)
	 * As of today, parameter blending must be used since a single Substrate Tree cannot be used with hair or slabs for instance.
	 */
	const bool bUseParameterBlending = true;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Metallic Correction", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateMetallicCorrection : public UMaterialExpressionSubstrateBSDF
{
	GENERATED_UCLASS_BODY()

	/**
	 * Substrate BSDF to apply the metallic correction to. See the metallic pin tool tip for more details.
	 */
	UPROPERTY()
	FExpressionInput A;

	/**
	 * This node is accounted for when using GBufferFormat=0 (legacy blendable GBuffer), and for decals with any GBuffer format since they always convert to metalness when writing the DBuffer. Otherwise in adaptive mode it is a passthrough.
	 * 
	 * This node effectively enforces the single BSDF input to comply with the specified metallic value. This node can only take exactly one BSDF.
	 * The same metallic value used to create the BSDF must be used as input here for the metallic conversion to be valid.
	 * To this aim, the SubstrateShadingModel node must be used, or for a slab the SubstrateMetalnessToDiffuseAlbedoF0 node must be used as input.
	 * This is useful to work around the Substrate automatic conversion to metal from F0 when exporting to the legacy GBuffer. 
	 * When F0 is high (>0.4), Substrate derives a conductor, when F0 is low (<0.08) Substrate derives a dielectric.
	 * With this node, it is possible to force a conductor look even when F0 is lower than 0.08, i.e. in the dielectric range.
	 * This node is only needed when using the Legacy Blendable GBuffer with substrate for opaque surfaces or decals, and for decals with the Substrate Adaptive GBuffer.
	 * It will be a pass through on opaque surfaces writing to the Substrate Adaptive GBuffer since, on those cases, everything works as expected.
	 * Only the conversion of opaque surfaces to the Legacy Blendable GBuffer, and of decals to metalness, needs to be corrected.
	 * (Default: 1, i.e. correcting to a conductor)
	 */
	UPROPERTY()
	FExpressionInput Metallic;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
#endif
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR



///////////////////////////////////////////////////////////////////////////////
// Utilities

#if WITH_EDITOR
UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, Abstract, DisplayName = "Substrate Utility Base Class", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateUtilityBase : public UMaterialExpression
{
	GENERATED_UCLASS_BODY()
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Transmittance-To-MeanFreePath", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateTransmittanceToMFP : public UMaterialExpressionSubstrateUtilityBase
{
	GENERATED_UCLASS_BODY()

	/**
	* The colored transmittance for a view perpendicular to the surface. The transmittance for other view orientations will automatically be deduced according to surface thickness.
	*/
	UPROPERTY()
	FExpressionInput TransmittanceColor;

	/**
	* Thickness of the layer in centimeter. Default value: 0.01cm.
	* Example of use case: this node output called thickness can be modulated before it is plugged in a Vertical Layering node Thickness input. This can be used to achieve simple scattering/transmittance variation of the same material.
	*/
	UPROPERTY()
	FExpressionInput Thickness;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual void GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip) override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Metalness-To-DiffuseColorF0", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateMetalnessToDiffuseAlbedoF0 : public UMaterialExpressionSubstrateUtilityBase
{
	GENERATED_UCLASS_BODY()

	/**
	 * Defines the overall color of the Material. (type = float3, unit = unitless, defaults to 0.18)
	 */
	UPROPERTY()
	FExpressionInput BaseColor;

	/**
	 * Controls how \"metal-like\" your surface looks like. 0 means dielectric, 1 means conductor (type = float, unit = unitless, defaults to 0)
	 */
	UPROPERTY()
	FExpressionInput Metallic;

	/**
	 * Used to scale the current amount of specularity on non-metallic surfaces and is a value between 0 and 1 (type = float, unit = unitless, defaults to plastic 0.5)
	 */
	UPROPERTY()
	FExpressionInput Specular;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual void GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip) override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Haziness-To-Secondary-Roughness", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateHazinessToSecondaryRoughness : public UMaterialExpressionSubstrateUtilityBase
{
	GENERATED_UCLASS_BODY()

	/**
	* The base roughness of the surface. It represented the smoothest part of the reflection.
	*/
	UPROPERTY()
	FExpressionInput BaseRoughness;

	/**
	* Haziness represent the amount of irregularity of the surface. A high value will lead to a second rough specular lobe causing the surface too look `milky`.
	*/
	UPROPERTY()
	FExpressionInput Haziness;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual void GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip) override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Thin-Film", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateThinFilm : public UMaterialExpressionSubstrateUtilityBase
{
	GENERATED_UCLASS_BODY()

	/**
	 * The normal of the surface to consider. This input respects the normal space setup on the root node (tangent or world)
	 */
	UPROPERTY()
	FExpressionInput Normal;

	/**
	 * Defines the color and brightness of the specular highlight where the surface is facing the camera. Each specular contribution will fade to black as F0 drops below 0.02. (type = float3, unit = unitless, defaults to plastic 0.04)
	 */
	UPROPERTY()
	FExpressionInput F0;

	/**
	 * Defines the color of the specular highlight where the surface normal is 90 degrees from the view direction. Only the hue and saturation are preserved, the brightness is fixed at 1.0. Fades to black as F0 drops below 0.02. (type = float3, unit = unitless, defaults to 1.0f)
	 */
	UPROPERTY()
	FExpressionInput F90;
	
	/**
	 * Controls the thickness of the thin film layer coating the current slab. 0 means disabled and 1 means a coating layer of 10 micrometer. (type = float, unitless, default = 0)
	 */
	UPROPERTY()
	FExpressionInput Thickness;

	/**
	 * Thin film IOR
	 */
	UPROPERTY()
	FExpressionInput IOR;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual void GetConnectorToolTip(int32 InputIndex, int32 OutputIndex, TArray<FString>& OutToolTip) override;
	virtual void GetExpressionToolTip(TArray<FString>& OutToolTip) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Select Toon Profile", Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateSelectToonProfile : public UMaterialExpressionSubstrateUtilityBase
{
	GENERATED_UCLASS_BODY()

	/**
	 * Toon profile A
	 */
	UPROPERTY()
	FExpressionInput A;

	/**
	 * Toon profile B
	 */
	UPROPERTY()
	FExpressionInput B;

	/**
	 * If SelectValue <= Threshold, A is selected, otherwise B is selected. (Default: 0))
	 */
	UPROPERTY()
	FExpressionInput SelectValue;

	/**
	 * The threshold to use to select between A or B (Default: 0.5)
	 */
	UPROPERTY(EditAnywhere, Category = Mode, meta = (UIMin = 0.0, UIMax = 1.0, ClampMin = 0.0, ClampMax = 1.0))
	float Threshold;

	//~ Begin UMaterialExpression Interface
#if WITH_EDITOR
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;
	virtual EMaterialValueType GetInputValueType(int32 InputIndex) override;
	virtual bool IsResultSubstrateMaterial(int32 OutputIndex, TMaterialRecursionGuard<UMaterialExpression> RecursionGuard) override;
#endif
	//~ End UMaterialExpression Interface
};

UCLASS(MinimalAPI, collapsecategories, hidecategories = Object, DisplayName = "Substrate Toon Profile Parameter", meta = (DevelopmentStatus = "Experimental"), Partial, ScriptPackage=Engine)
class UMaterialExpressionSubstrateToonProfileParameter : public UMaterialExpressionSubstrateUtilityBase
{
	GENERATED_UCLASS_BODY()

	/** Toon profile exposed as a named parameter. The output is a ToonProfile that can be plugged into a Substrate Toon BSDF and overridden per Material Instance. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = ToonProfileParameter, meta = (DisplayName = "Toon Profile"))
	TObjectPtr<class UToonProfile> ToonProfile;

	/** The name of the parameter that can be overridden in Material Instances. */
	UPROPERTY(EditAnywhere, Category = ToonProfileParameter)
	FName ParameterName;

	/** GUID that should be unique within the material, used for parameter renaming. */
	UPROPERTY()
	FGuid ExpressionGUID;

	/** The name of the parameter Group to display in MaterialInstance Editor. Default is None group. */
	UPROPERTY(EditAnywhere, Category = ToonProfileParameter)
	FName Group;

	/** Controls where this parameter is displayed in a material instance parameter list. The lower the number the higher up in the parameter list. */
	UPROPERTY(EditAnywhere, Category = ToonProfileParameter)
	int32 SortPriority = 32;

	//~ Begin UMaterialExpression Interface
	virtual void Build(FMaterialEmitter& Emitter) override;
	virtual void GetCaption(TArray<FString>& OutCaptions) const override;
	virtual EMaterialValueType GetOutputValueType(int32 OutputIndex) override;

	virtual bool HasAParameterName() const override { return true; }
	virtual FName GetParameterName() const override { return ParameterName; }
	virtual void SetParameterName(const FName& Name) override { ParameterName = Name; }
	virtual bool CanRenameNode() const override { return false; } // The name is only settable from detail panel.
	UE_API virtual FString GetEditableName() const override;
	UE_API virtual void SetEditableName(const FString& NewName) override;
	UE_API virtual void ValidateParameterName(const bool bAllowDuplicateName) override;
	virtual FGuid& GetParameterExpressionId() override { return ExpressionGUID; }
	virtual bool GetParameterValue(FMaterialParameterMetadata& OutMeta) const override
	{
		OutMeta.Value = ToonProfile;
		OutMeta.ExpressionGuid = ExpressionGUID;
		OutMeta.Group = Group;
		OutMeta.SortPriority = SortPriority;
		return true;
	}
	virtual bool SetParameterValue(const FName& Name, const FMaterialParameterMetadata& Meta, EMaterialExpressionSetParameterValueFlags Flags) override
	{
		if (Meta.Value.Type == EMaterialParameterType::ToonProfile)
		{
			ParameterName = Name;
			if (Meta.Value.ToonProfile != nullptr)
			{
				ToonProfile = Meta.Value.ToonProfile;
			}
			if (EnumHasAnyFlags(Flags, EMaterialExpressionSetParameterValueFlags::AssignGroupAndSortPriority))
			{
				Group = Meta.Group;
				SortPriority = Meta.SortPriority;
			}
			return true;
		}
		return false;
	}
	//~ End UMaterialExpression Interface
};
#endif // WITH_EDITOR

#undef UE_API
