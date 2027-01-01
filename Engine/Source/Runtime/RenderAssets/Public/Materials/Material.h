// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "MaterialQualityLevel.h"
#include "UObject/ObjectMacros.h"
#include "Misc/Guid.h"
#include "Materials/MaterialDefinitions.h"
#include "HAL/ThreadSafeBool.h"
#include "RenderCommandFence.h"
#include "RHIDefinitions.h"
#include "Materials/MaterialInterface.h"
#include "Materials/MaterialLayersFunctions.h"
#include "Materials/MaterialOverrideNanite.h"
#include "Materials/MaterialTranslatorProfile.h"
#include "Templates/UniquePtr.h"
#include "Shader/ShaderTypes.h"
#include "Material.generated.h"

#define UE_API RENDERASSETS_API

enum EMaterialDomain : int;
class FMaterialShaderMap;
class FMaterialShaderMapId;
class FShaderPipelineType;
class FShaderType;
class FVertexFactoryType;
class ITargetPlatform;
class UMaterialEditorOnlyData;
class UMaterialExpression;
class UMaterialFunctionInterface;
class USubsurfaceProfile;
class USpecularProfile;
class UToonProfile;
class UTexture;

namespace UE::Materials::Private
{
	struct FMaterialCookAccess;
	struct FMaterialBuildAccess;
	struct FMaterialBuildEngineFixups;
}

#if WITH_EDITOR

/** struct used for annotations when a materials 'used with' flags have changed and need saving */
struct FMaterialsWithDirtyUsageFlags
{
	/** store the flags that have been changed since last save, each bit represents a flag */
	uint32 MaterialFlagsThatHaveChanged;

	FMaterialsWithDirtyUsageFlags():
	MaterialFlagsThatHaveChanged(0)
	{
	}

	/**
	 * Determine if this annotation is the default
	 * @return true is this is a default annotation
	 */
	inline bool IsDefault()
	{
		return MaterialFlagsThatHaveChanged == 0;
	}

	/** Mark the specificed flag as changed in this annotation */
	inline void MarkUsageFlagDirty(EMaterialUsage UsageFlag)
	{
		MaterialFlagsThatHaveChanged |= (1u << UsageFlag);
	}

	/** Query the annotation to see if the specified flag has been changed */	
	inline bool IsUsageFlagDirty(EMaterialUsage UsageFlag) const
	{
		return (MaterialFlagsThatHaveChanged & (1u << UsageFlag)) != 0;
	}
};
#endif

/** Defines how the GBuffer channels are getting manipulated by a decal material pass. Actual index is used to control shader parameters so don't change order. */
UENUM()
enum EDecalBlendMode : int
{
	/** Blend full material, updating the GBuffer, does not work for baked lighting. */
	DBM_Translucent UMETA(DisplayName="Translucent"),
	/** Modulate BaseColor, blend rest, updating the GBuffer, does not work for baked lighting. Does not work in DBuffer mode (approximated as Translucent). */
	DBM_Stain UMETA(DisplayName="Stain"),
	/** Only blend normal, updating the GBuffer, does not work for baked lighting. */
	DBM_Normal UMETA(DisplayName="Normal"),
	/** Additive emissive only. */
	DBM_Emissive UMETA(DisplayName="Emissive"),
	/** Put into DBuffer to work for baked lighting as well (becomes DBM_TranslucentNormal if normal is not hooked up). */
	DBM_DBuffer_ColorNormalRoughness UMETA(DisplayName="DBuffer Translucent Color,Normal,Roughness"),
	/** Put into DBuffer to work for baked lighting as well. */
	DBM_DBuffer_Color UMETA(DisplayName="DBuffer Translucent Color"),
	/** Put into DBuffer to work for baked lighting as well (becomes DBM_DBuffer_Color if normal is not hooked up). */
	DBM_DBuffer_ColorNormal UMETA(DisplayName="DBuffer Translucent Color,Normal"),
	/** Put into DBuffer to work for baked lighting as well. */
	DBM_DBuffer_ColorRoughness UMETA(DisplayName="DBuffer Translucent Color,Roughness"),
	/** Put into DBuffer to work for baked lighting as well. */
	DBM_DBuffer_Normal UMETA(DisplayName="DBuffer Translucent Normal"),
	/** Put into DBuffer to work for baked lighting as well (becomes DBM_DBuffer_Roughness if normal is not hooked up). */
	DBM_DBuffer_NormalRoughness UMETA(DisplayName="DBuffer Translucent Normal,Roughness"),
	/** Put into DBuffer to work for baked lighting as well. */
	DBM_DBuffer_Roughness UMETA(DisplayName="DBuffer Translucent Roughness"),

	/** Internal DBffer decal blend modes used for auto-converted decals */
	DBM_DBuffer_Emissive UMETA(DisplayName = "DBuffer Emissive", Hidden),
	DBM_DBuffer_AlphaComposite UMETA(DisplayName = "DBuffer AlphaComposite (Premultiplied Alpha)", Hidden),
	DBM_DBuffer_EmissiveAlphaComposite UMETA(DisplayName = "DBuffer Emissive AlphaComposite (Premultiplied Alpha)", Hidden),

	/** Output signed distance in Opacity depending on LightVector. Note: Can be costly, no shadow casting but receiving, no per pixel normal yet, no quality settings yet */
	DBM_Volumetric_DistanceFunction UMETA(DisplayName="Volumetric Distance Function (experimental)"),
	
	/** Blend with existing scene color. Decal color is already pre-multiplied by alpha. */
	DBM_AlphaComposite UMETA(DisplayName ="AlphaComposite (Premultiplied Alpha)"),

	/** Ambient occlusion. */
	DBM_AmbientOcclusion UMETA(DisplayName = "Ambient Occlusion"),

	DBM_MAX,
};

/** Specifies which separate translucency pass to render in. */
UENUM()
enum EMaterialTranslucencyPass : int
{
	/** Render before depth of field. */
	MTP_BeforeDOF UMETA(DisplayName="Before DOF"),
	/** Render after depth of field. */
	MTP_AfterDOF UMETA(DisplayName="After DOF"),
	/** Render after motion blur. Disables depth test (the reconstruction post MB and TSR would otherwise flicker due to the TSR camera jittering making the depth buffer unstable). Because of that Lumen high quality reflections is also disabled to avoid visual discrepancy at depth intersection. */
	MTP_AfterMotionBlur UMETA(DisplayName="After Motion Blur"),
	MTP_MAX
};

/**
 * A Material is an asset which can be applied to a mesh to control the visual look of the scene. 
 * When light from the scene hits the surface, the shading model of the material is used to calculate how that light interacts with the surface. 
 *
 * Warning: Creating new materials directly increases shader compile times!  Consider creating a Material Instance off of an existing material instead.
 */
UCLASS(hidecategories=Object, MinimalAPI, BlueprintType, Partial, PrioritizeCategories = ("Material", "Nanite", "Translucency", "TranslucencySelfShadowing", "Refraction", "WorldPositionOffset", "PostProcessMaterial",  "Mobile", "ForwardShading", "PhysicalMaterial", "PhysicalMaterialMask", "Usage", "Lightmass", "Previewing", "ImportSettings"))
class UMaterial : public UMaterialInterface
{
	GENERATED_UCLASS_BODY()

#if WITH_EDITORONLY_DATA
	UE_API UMaterialEditorOnlyData* GetEditorOnlyData();
	UE_API const UMaterialEditorOnlyData* GetEditorOnlyData() const;
#endif

	/** 
	 * The domain that the material's attributes will be evaluated in. 
	 * Certain pieces of material functionality are only valid in certain domains, for example vertex normal is only valid on a surface.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Material, AssetRegistrySearchable)
	TEnumAsByte<EMaterialDomain> MaterialDomain;

	/** Determines how the material's color is blended with background colors. */
	UPROPERTY(BlueprintReadOnly, EditAnywhere, Category=Material, AssetRegistrySearchable)
	TEnumAsByte<EBlendMode> BlendMode;

	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "No longer used."))
	TEnumAsByte<EDecalBlendMode> DecalBlendMode;

	/** 
	 * Defines how the material reacts on DBuffer decals (Affects look, performance and texture/sample usage).
	 * Non DBuffer Decals can be disabled on the primitive (e.g. static mesh)
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Material, AdvancedDisplay, meta=(DisplayName = "Decal Response (DBuffer)"), AssetRegistrySearchable)
	TEnumAsByte<EMaterialDecalResponse> MaterialDecalResponse;

private:
	/** This instance is caching uniform expressions (the render thread hasn't canceled its creation). */
	mutable bool bCachingUniformExpressions = false;

public:
	/** An override material which will be used instead of this one when rendering with Nanite. */
	UPROPERTY(EditAnywhere, Category=Nanite, meta = (EditInline, ShowOnlyInnerProperties))
	FMaterialOverrideNanite NaniteOverrideMaterial;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Nanite, meta = (DisplayName = "Displacement", EditCondition="bEnableTessellation", DisplayAfter="bEnableTessellation"))
	FDisplacementScaling DisplacementScaling;

	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = Nanite, meta = (DisplayName = "Displacement Fade", EditCondition="bEnableDisplacementFade", DisplayAfter="DisplacementScaling"))
	FDisplacementFadeRange DisplacementFadeRange;

private:
	/** Determines how inputs are combined to create the material's final color. */
	UPROPERTY(EditAnywhere, Category=Material, AssetRegistrySearchable)
	TEnumAsByte<EMaterialShadingModel> ShadingModel; 

public:
	/** Whether the material should cast shadows as masked even though it has a translucent blend mode. */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay)
	uint8 bCastDynamicShadowAsMasked : 1;

private:
	UPROPERTY(AssetRegistrySearchable)
	FMaterialShadingModelField ShadingModels;

public:

	/**
	 * If BlendMode is BLEND_Masked, the surface is not rendered where OpacityMask < OpacityMaskClipValue.
	 * If BlendMode is BLEND_Translucent, BLEND_Additive, or BLEND_Modulate, and "Output Depth and Velocity" is enabled,
	 * the object velocity is not rendered where Opacity < OpacityMaskClipValue.
	 */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay)
	float OpacityMaskClipValue;

private:
	/** Deprecated. Use TranslucencyPass instead. */
	UPROPERTY()
	uint8 bEnableSeparateTranslucency_DEPRECATED : 1;

public:
	/**
	 * Indicates that the material should be rendered using responsive anti-aliasing. Improves sharpness of small moving particles such as sparks.
	 * Only use for small moving features because it will cause aliasing of the background.
	 */
	UPROPERTY(EditAnywhere, Category=Translucency, meta=(DisplayName = "Responsive AA"), AdvancedDisplay)
	uint8 bEnableResponsiveAA : 1;

	/** SSR on translucency */
	UPROPERTY(EditAnywhere, Category=Translucency, meta=(DisplayName = "Screen Space Reflections"))
	uint8 bScreenSpaceReflections : 1;

	/** Contact shadows on translucency */
	UPROPERTY(EditAnywhere, Category = Translucency, meta = (DisplayName = "Contact Shadows"))
	uint8 bContactShadows : 1;

	/** Indicates that the material should be rendered without backface culling and the normal should be flipped for backfaces. */
	UPROPERTY(EditAnywhere, Category=Material)
	uint8 TwoSided : 1;

	/** Indicates that the material should be rendered as a thin surface (i.e., without inner volume). Only used by Substrate materials. Enabling ThinSurface will disable subsurface profiles. */
	UPROPERTY(EditAnywhere, Category = Material)
	uint8 bIsThinSurface : 1;

	/** Whether meshes rendered with the material should support dithered LOD transitions. */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay, meta = (DisplayName = "Dithered LOD Transition"))
	uint8 DitheredLODTransition : 1;

	/** Dither opacity mask. When combined with Temporal AA this can be used as a form of limited translucency which supports all lighting features. */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay)
	uint8 DitherOpacityMask : 1;

	/** Whether the material should allow outputting negative emissive color values.  Only allowed on unlit materials. */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay)
	uint8 bAllowNegativeEmissiveColor : 1;
	
	/** Whether the opaque material has any pixel animations happening, that isn't included in the geometric velocities.
	 * This allows to disable renderer's heuristics that assumes animation is fully described with motion vector, such as TSR's anti-flickering heuristic.
	 */
	UPROPERTY(EditAnywhere, Category=Material, meta=(DisplayName = "Has Pixel Animation"), AdvancedDisplay)
	uint8 bHasPixelAnimation : 1;
	
	/** Whether tessellation is enabled on the material. NOTE: Required for displacement to work. */
	UPROPERTY(EditAnywhere, Category=Nanite, meta = (Keywords = "Displacement"))
	uint8 bEnableTessellation : 1;

	/** Enables fading out and disabling of dynamic displacement in the distance, as displacement becomes unnoticeable */
	UPROPERTY(EditAnywhere, Category=Nanite, meta=(EditCondition="bEnableTessellation", InlineEditConditionToggle))
	uint8 bEnableDisplacementFade : 1;

	/**
	 * Specifies the separate pass in which to render translucency.
	 * This can be used to avoid artifacts caused by certain post processing effects.
	 */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category=Translucency)
	TEnumAsByte<EMaterialTranslucencyPass> TranslucencyPass;

	/**
	 * Where the material's order independent transparency (AVBOIT, r.AVBOIT) blend weights come from: the froxel transmittance
	 * volume, a depth heuristic (weighted blended OIT), or none (conventional sorted blending). Materials of each kind mix freely
	 * within a translucency pass. Ignored without AVBOIT.
	 */
	UPROPERTY(EditAnywhere, AdvancedDisplay, Category=Translucency, meta=(DisplayName = "OIT Weights"))
	EMaterialOITWeights OITWeights;

	/** Sets the lighting mode that will be used on this material if it is translucent. */
	UPROPERTY(EditAnywhere, AssetRegistrySearchable, Category=Translucency, meta=(DisplayName = "Lighting Mode"))
	TEnumAsByte<ETranslucencyLightingMode> TranslucencyLightingMode;

	/** Indicates that the translucent material should not be affected by bloom or DOF. (Note: Depth testing is not available) */
	UPROPERTY(EditAnywhere, Category = Translucency, meta = (DisplayName = "Mobile Separate Translucency"), AdvancedDisplay)
	uint8 bEnableMobileSeparateTranslucency : 1;

	/** Number of customized UV inputs to display.  Unconnected customized UV inputs will just pass through the vertex UVs. */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay, meta = (ClampMin = 0))
	int32 NumCustomizedUVs;

	/** 
	 * Useful for artificially increasing the influence of the normal on the lighting result for translucency.
	 * A value larger than 1 increases the influence of the normal, a value smaller than 1 makes the lighting more ambient.
	 */
	UPROPERTY(EditAnywhere, Category=Translucency, meta=(DisplayName = "Directional Lighting Intensity"))
	float TranslucencyDirectionalLightingIntensity;

	/** Scale used to make translucent shadows more or less opaque than the material's actual opacity. */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Shadow Density Scale"))
	float TranslucentShadowDensityScale;

	/** 
	 * Scale used to make translucent self-shadowing more or less opaque than the material's shadow on other objects. 
	 * This is only used when the object is casting a volumetric translucent shadow.
	 */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Self Shadow Density Scale"))
	float TranslucentSelfShadowDensityScale;

	/** Used to make a second self shadow gradient, to add interesting shading in the shadow of the first. */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Second Density Scale"))
	float TranslucentSelfShadowSecondDensityScale;

	/** Controls the strength of the second self shadow gradient. */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Second Opacity"))
	float TranslucentSelfShadowSecondOpacity;

	/** 
	 * Controls how diffuse the material's backscattering is when using the MSM_Subsurface shading model.
	 * Larger exponents give a less diffuse look (smaller, brighter backscattering highlight).
	 * This is only used when the object is casting a volumetric translucent shadow from a directional light.
	 */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Backscattering Exponent"))
	float TranslucentBackscatteringExponent;

	/** 
	 * Colored extinction factor used to approximate multiple scattering in dense volumes. 
	 * This is only used when the object is casting a volumetric translucent shadow.
	 */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Multiple Scattering Extinction"))
	FLinearColor TranslucentMultipleScatteringExtinction;

	/** Local space distance to bias the translucent shadow.  Positive values move the shadow away from the light. */
	UPROPERTY(EditAnywhere, Category=TranslucencySelfShadowing, meta=(DisplayName = "Start Offset"))
	float TranslucentShadowStartOffset;

	/** Whether to draw on top of opaque pixels even if behind them. This only has meaning for translucency. */
	UPROPERTY(EditAnywhere, Category=Translucency, AdvancedDisplay)
	uint8 bDisableDepthTest : 1;

	/** Whether the transluency pass should write its alpha, and only the alpha, into the framebuffer */
	UPROPERTY(EditAnywhere, Category = Translucency, AdvancedDisplay)
	uint8 bWriteOnlyAlpha : 1;

	/** Whether to generate spherical normals for particles that use this material. */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay)
	uint8 bGenerateSphericalParticleNormals : 1;

	/**
	 * Whether the material takes a tangent space normal or a world space normal as input.
	 * (TangentSpace requires extra instructions but is often more convenient).
	 */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay)
	uint8 bTangentSpaceNormal : 1;

	/**
	 * If enabled, the material's emissive colour is injected into the LightPropagationVolume
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=Material, meta=(DisplayName = "Emissive (Dynamic Area Light)"), AdvancedDisplay)
	uint8 bUseEmissiveForDynamicAreaLighting : 1;

	/** 
	 * This is a special usage flag that allows a material to be assignable to any primitive type.
	 * This is useful for materials used by code to implement certain viewmodes, for example the default material or lighting only material.
	 * The cost is that nearly 20x more shaders will be compiled for the material than the average material, which will greatly increase shader compile time and memory usage.
	 * This flag should only be enabled when absolutely necessary, and is purposefully not exposed to the UI to prevent abuse.
	 */
	UPROPERTY(duplicatetransient)
	uint8 bUsedAsSpecialEngineMaterial : 1;

	/**
	 * This can be used to disable roughness tracking. When this is done, top layers roughness will no longer impact bottom layer roughness.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, meta = (DisplayName = "Roughness Tracking"), Category = Substrate)
	uint8 bSubstrateRoughnessTracking : 1;

	/** 
	 * Indicates that the material and its instances can be used with skeletal meshes.  
	 * This will result in the shaders required to support skeletal meshes being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithSkeletalMesh : 1;

	/**
	 * Indicates that the material and its instances can be use with mesh deformers
	 * This will result in the shaders required to support mesh deformers being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithMeshDeformer : 1;

	/** 
	 * Indicates that the material and its instances can be used with editor compositing  
	 * This will result in the shaders required to support editor compositing being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithEditorCompositing : 1;

	/** 
	 * Indicates that the material and its instances can be used with particle sprites 
	 * This will result in the shaders required to support particle sprites being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithParticleSprites : 1;

	/** 
	 * Indicates that the material and its instances can be used with beam trails
	 * This will result in the shaders required to support beam trails being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithBeamTrails : 1;

	/** 
	 * Indicates that the material and its instances can be used with mesh particles
	 * This will result in the shaders required to support mesh particles being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithMeshParticles : 1;

	/**
	* Indicates that the material and its instances can be used with Niagara sprites (meshes and ribbons, respectively)
	* This will result in the shaders required to support Niagara sprites being compiled which will increase shader compile time and memory usage.
	*/
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithNiagaraSprites : 1;

	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithNiagaraRibbons : 1;

	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithNiagaraMeshParticles : 1;

	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithGeometryCache : 1;
	
	/** 
	 * Indicates that the material and its instances can be used with static lighting
	 * This will result in the shaders required to support static lighting being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithStaticLighting : 1;

	/** 
	 * Indicates that the material and its instances can be used with morph targets
	 * This will result in the shaders required to support morph targets being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithMorphTargets : 1;

	/** 
	 * Indicates that the material and its instances can be used with spline meshes
	 * This will result in the shaders required to support spline meshes being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithSplineMeshes : 1;

	/** 
	 * Indicates that the material and its instances can be used with instanced static meshes
	 * This will result in the shaders required to support instanced static meshes being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithInstancedStaticMeshes : 1;

	/**
	 * Indicates that the material and its instances can be use with geometry collections
	 * This will result in the shaders required to support geometry collections being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithGeometryCollections : 1;

	/** 
	 * Indicates that the material and its instances can be used with distortion
	 * This will result in the shaders required to support distortion being compiled which will increase shader compile time and memory usage.
	 */
	UPROPERTY()
	uint8 bUsesDistortion : 1;

	/** 
	 * Indicates that the material do not use the material physically based refraction (e.g. IOR from reflectivity F0), but overrides it for artistic purposes.
	 */
	 UPROPERTY()
	uint8 bRootNodeOverridesDefaultDistortion_DEPRECATED : 1;

	/** 
	 * Indicates that the material and its instances can be used with clothing
	 * This will result in the shaders required to support clothing being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage)
	uint8 bUsedWithClothing : 1;

	/**
	 * Indicates that the material and its instances can be use with water
	 * This will result in the shaders required to support water meshes being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithWater : 1;

	/**
	 * Indicates that the material and its instances can be use with hair strands
	 * This will result in the shaders required to support hair strands geometries being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithHairStrands : 1;

	/**
	 * Indicates that the material and its instances can be use with LiDAR Point Clouds
	 * This will result in the shaders required to support LiDAR Point Cloud geometries being compiled which will increase shader compile time and memory usage.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithLidarPointCloud : 1;

	/**
	 * Indicates that the material and its instances can be used with Virtual Heightfield Mesh.
	 * This will result in the shaders required to support Virtual Heightfield Mesh geometries being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithVirtualHeightfieldMesh : 1;
	
	/**
	 * Indicates that the material and its instances can be used with Nanite meshes.
	 * This will result in the shaders required to support Nanite geometries being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithNanite : 1;

	/**
	 * Indicates that the material and its instances can be used with Nanite voxel meshes.
	 * This will result in the shaders required to support Nanite voxels being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithVoxels : 1;

	/**
	 * Indicates that the material and its instances can be used with Nanite curve meshes.
	 * This will result in the shaders required to support Nanite curves being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithCurves : 1;

	/**
	 * Indicates that the material and its instances can be used with Nanite Assemblies.
	 * This will result in the logic required to support Nanite Assemblies being compiled which can potentially impact performance.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithNaniteAssemblies : 1;

	/**
	 * Indicates that the material and its instances can be used with grid sample grass.
	 * This will result in the shaders required to support the grass vertex factory being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint8 bUsedWithGridSampleGrass : 1;

	/** 
	 * Indicates that the material and its instances with volumetric cloud. Without that flag, it can only be used on volumetric fog.
	 * This will result in the shaders required to support Volumetric Cloud rendering being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithVolumetricCloud : 1;

	/**
	 * Indicates that the material and its instances with heterogeneous volumes. Without that flag, it can only be used on volumetric fog.
	 * This will result in the shaders required to support Heterogeneous Volumes rendering being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithHeterogeneousVolumes : 1;

	/**
	 * Indicates that the material and its instances can be used with instanced skinned meshes.
	 * This will result in the shaders required to support instanced skinned meshes being compiled which will increase shader compile time and memory usage.
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage)
	uint32 bUsedWithInstancedSkinnedMesh : 1;

	/**
	 * Indicates that the material and its instances can be used on StaticMeshes, which is true by default on all Materials
	 * This can be used to remove shaders which are not required, reducing shader compile time and memory usage
	 */
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Usage, AdvancedDisplay)
	uint32 bUsedWithStaticMesh : 1;

	/**
	 * Indicates that the material and its instances can be used with Slate UI and UMG
	 * This will result in the shaders required to support UI materials being compiled which will increase shader compile time and memory usage.
	 */
	UPROPERTY()
	uint8 bUsedWithUI_DEPRECATED : 1;

	/** 
	 * Indicates that this material is safe to use with the light function atlas:
	 *  - texture coordinates are manipulated in a way that works.
	 *  - world position and depth are not used in the graph or do work with the atlas.
	 * Forces all deferred lights to go the fast batched lighting code path (no screen shadow mask).
	 */
	UPROPERTY(EditAnywhere, Category = LightFunctionMaterial, meta = (DisplayName = "Compatible With Light Function Atlas"))
	uint8 bForceCompatibleWithLightFunctionAtlas : 1;

	/** 
	 * Whether to automatically set usage flags on this material or its instances based on what they are applied to in the editor.
	 * Note that adding usage flags accidentally can add unwanted shader permutations.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Usage, AdvancedDisplay)
	uint8 bAutomaticallySetUsageInEditor : 1;

	/* Forces the material to be completely rough. Saves a number of instructions and one sampler. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Material, AdvancedDisplay)
	uint8 bFullyRough : 1;

	/**
	 *	Deprecated. Use FloatPrecisionMode instead.
	 *  Forces this material to use full (highp) precision in the pixel shader.
	 *	This is slower than the default (mediump) but can be used to work around precision-related rendering errors.
	 *	This setting has no effect on older mobile devices that do not support high precision.
	 */
	UPROPERTY()
	uint8 bUseFullPrecision_DEPRECATED : 1;

	/**
	 *	Per Material override to change floating point precision in the pixel shader (ALU and uniforms precision)
	 *	Full-precision (highp) is slower than (half-precision/mediump) but can be used to work around precision-related rendering errors.
	 *  Use:
	 *  'Default' to take the precision set by the project wide cvar r.Mobile.FloatPrecisionMode. It defaults to 0 (half precision)
	 *	'Full-precision for MaterialExpressions only' if you still want to keep half precision in.ush/.usf shaders (global shaders)
	 *	'Full-precision for every float' to force every float and uniform to full-precision
	 *	'Half-precision' to try to use half precision ALU and uniforms where appropriate
	 *	'Half-precision including shader parameters' same behaviour as 'Half-precision' but it also uses half precision for uniforms with custom parameters like PreshaderBuffer uniform
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = Mobile)
	TEnumAsByte<EMaterialFloatPrecisionMode> FloatPrecisionMode;

	/* Use lightmap directionality and per pixel normals. If disabled, lighting from lightmaps will be flat but cheaper. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Mobile)
	uint8 bUseLightmapDirectionality : 1;

	/* Use alpha to coverage for masked material on mobile, make sure MSAA is enabled as well. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Mobile, AdvancedDisplay, meta = (EditCondition = "BlendMode != EBlendMode::BLEND_Opaque"))
	uint8 bUseAlphaToCoverage : 1;

	/* Forward (including mobile) renderer: use preintegrated GF lut for simple IBL, but will use one more sampler. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = ForwardShading, meta = (DisplayName = "PreintegratedGF For Simple IBL"))
	uint32 bForwardRenderUsePreintegratedGFForSimpleIBL : 1;

	/* 
	 * Forward renderer: enables multiple parallax-corrected reflection captures that blend together.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = ForwardShading, meta = (DisplayName = "High Quality Reflections"))
	uint8 bUseHQForwardReflections : 1;

	/* 
	 * Enables blending of sky light cubemap textures. When disabled, the secondary cubemap is only visible when the blend factor is 1.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = ForwardShading, meta = (DisplayName = "Blend Sky Light Cubemaps"))
	uint8 bForwardBlendsSkyLightCubemaps : 1;

	/* Enables planar reflection when using the forward renderer or mobile. Enabling this setting reduces the number of samplers available to the material as one more sampler will be used for the planar reflection. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category = ForwardShading, meta = (DisplayName = "Planar Reflections"))
	uint8 bUsePlanarForwardReflections : 1;

	/* Reduce roughness based on screen space normal changes. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Material, AdvancedDisplay)
	uint8 bNormalCurvatureToRoughness : 1;

	/** Allows a translucent material to be used with custom depth writing by compiling additional shaders. */
	UPROPERTY(EditAnywhere, Category = Translucency, AdvancedDisplay, meta = (DisplayName = "Allow Custom Depth Writes"))
	uint8 AllowTranslucentCustomDepthWrites : 1;

	/** Allows a translucent material to be used with Front Layer Translucency by compiling additional shaders. Useful for controlling what should be included in Front Layer Translucency. */
	UPROPERTY(EditAnywhere, Category = Translucency, AdvancedDisplay, meta = (DisplayName = "Allow Front Layer Translucency"))
	uint8 bAllowFrontLayerTranslucency : 1;

	/** When true, allows to share Lumen Cards between different instances even when material uses world position or per instance data, which may change material look per instance. All materials on a component needs this flag set for sharing to work. */
	UPROPERTY(EditAnywhere, BlueprintReadOnly, Category=Material, AdvancedDisplay)
	uint8 bCompatibleWithLumenCardSharing : 1;

	/** Enables a wireframe view of the mesh the material is applied to.  */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay)
	uint8 Wireframe : 1;

	/** Allows a translucent material to receive local light shadows. */
	UPROPERTY(EditAnywhere, Category = Translucency, AdvancedDisplay, meta = (DisplayName = "Allow Local Light Shadow"))
	uint8 bAllowTranslucentLocalLightShadow : 1;

	/** Set local light virtual shadow map (VSM) quality received by translucent material. Only used with virtual shadow maps. */
	UPROPERTY(EditAnywhere, Category = Translucency, AdvancedDisplay, meta = (DisplayName = "VSM Translucent Local Light Shadow Quality", UIMin = "0", UIMax = "1", ClampMin = "0", ClampMax = "1", SliderExponent = 1.0))
	float TranslucentLocalLightShadowQuality = 0;

	/** Set directional light virtual shadow map (VSM) quality received by translucent material. Only used with virtual shadow maps. */
	UPROPERTY(EditAnywhere, Category = Translucency, AdvancedDisplay, meta = (DisplayName = "VSM Translucent Directional Light Shadow Quality", UIMin = "0", UIMax = "1", ClampMin = "0", ClampMax = "1", SliderExponent = 1.0))
	float TranslucentDirectionalLightShadowQuality = 0;

	/**
	 * Select what shading rate to apply, on platforms that support variable rate shading.
	 * Non-1x1 rates will reduce the rasterization fidelity for the material; they will not super-sample the material.
	 * This can save GPU performance on materials where reduced fidelity is acceptable.
	 */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay)
	TEnumAsByte<EMaterialShadingRate> ShadingRate;

	/** Allows the use of variable rate shading when evaluating this material. This will only apply to the base/translucency pass. */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay)
	uint8 bAllowVariableRateShading : 1;

	/** When set, a material whose Blend Mode is Masked is treated as Opaque and its Opacity Mask input is ignored. */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay, meta=(DisplayName="Masked is Forced Opaque (Legacy)", EditCondition="bCanMaskedBeAssumedOpaqueWasSet", EditConditionHides))
	uint8 bCanMaskedBeAssumedOpaque : 1;

	/** true if Material is masked and uses custom opacity */
	UPROPERTY()
	uint8 bIsMasked_DEPRECATED : 1;

	/** true if Material is the preview material used in the material editor. */
	UPROPERTY(transient, duplicatetransient)
	uint8 bIsPreviewMaterial : 1;

	/** true if Material is the function preview material used in the material instance editor. */
	UPROPERTY(transient, duplicatetransient)
	uint8 bIsFunctionPreviewMaterial : 1;

	/** when true, the material attributes pin is used instead of the regular pins. */
	UPROPERTY(EditAnywhere, Category=Material)
	uint8 bUseMaterialAttributes : 1;

	UE_DEPRECATED(5.8, "Experimental bEnableExecWire is no longer supported.")
	UPROPERTY(meta = (DeprecatedProperty, DeprecationMessage = "Experimental bEnableExecWire is no longer supported."))
	uint8 bEnableExecWire : 1;
	
	/** When true, MaterialTranslatorProfile overrides the project-wide default translator profile. */
	UPROPERTY(EditAnywhere, Category = Material, meta = (InlineEditConditionToggle))
	uint8 bMaterialTranslatorProfileOverridden : 1;

	/** Selects how this material is translated. When not overridden, the project default (r.Material.Translator.DefaultProfile) applies. */
	UPROPERTY(EditAnywhere, Category = Material, meta = (DisplayName = "Translation Profile", EditCondition = "bMaterialTranslatorProfileOverridden"))
	EMaterialTranslatorProfile MaterialTranslatorProfile = EMaterialTranslatorProfile::Compatibility;

	/** when true, the material casts ray tracing shadows. */
	UPROPERTY(EditAnywhere, Category = Material)
	uint8 bCastRayTracedShadows : 1;

	/** When true, translucent materials are fogged. Defaults to true. */
	UPROPERTY(EditAnywhere, Category=Translucency, meta=(DisplayName = "Apply Fogging"))
	uint8 bUseTranslucencyVertexFog : 1;

	/** When true, translucent materials receive cloud contribution as part of the fog evaluation, per vertex or per pixel according to the other selected options. This is a rough approximation but can help in some cases. Defaults to false. Fog is applied on clouds, so Apply Fogging must be true to use this feature. */
	UPROPERTY(EditAnywhere, Category=Translucency, meta=(DisplayName = "Apply Cloud Fogging"))
	uint8 bApplyCloudFogging : 1;

	/** Unlit and Opaque materials can be used as sky material on a sky dome mesh. When IsSky is true, these meshes will not receive any contribution from the aerial perspective. Height and Volumetric fog effects will still be applied. */
	UPROPERTY(EditAnywhere, Category=Material, AdvancedDisplay)
	uint8 bIsSky : 1;

	/** When true, translucent materials have fog computed for every pixel, which costs more but fixes artifacts due to low tessellation. On mobile, local fog volumes are always computed per vertex. */
	UPROPERTY(EditAnywhere, Category=Translucency)
	uint8 bComputeFogPerPixel : 1;

	/** When true, translucent materials will output motion vectors and write to depth buffer in velocity pass. */
	UPROPERTY(EditAnywhere, Category = Translucency, meta = (DisplayName = "Output Depth and Velocity"))
	uint8 bOutputTranslucentVelocity : 1;

	/** 
	 * When true, translucent materials that write velocity will calculate it only based on the written depth and camera movement. 
	 * This can be useful for translucent volume raycasts which write pixel depth offset and want to calculate velocity based on the output depth.
	 */
	UPROPERTY(EditAnywhere, Category = Translucency, meta = (DisplayName = "Velocity From Depth Only", editcondition = "bOutputTranslucentVelocity"))
	uint8 bIsTranslucencyVelocityFromDepth : 1;

	/** If true the compilation environment will be changed to remove the global COMPILE_SHADERS_FOR_DEVELOPMENT flag. */
	UPROPERTY(transient, duplicatetransient)
	uint8 bAllowDevelopmentShaderCompile : 1;

	/** true if this is a special material used for stats by the material editor. */
	UPROPERTY(transient, duplicatetransient)
	uint8 bIsMaterialEditorStatsMaterial : 1;

	/** 
	 * Relax restrictions on Runtime Virtual Texture output compilation.
	 * Normally we give a compilation error whenever a Runtime Virtual Texture Output reads from a Virtual Texture. 
	 * This is because there is no feedback from Runtime Virtual Texture Output passes and no guarantee that Virtual Textures will be ready.
	 * If allowed then Runtime Virtual Texture pages can contain stale low resolution data that is not evicted until the pages are flushed.
	 */
	UPROPERTY(EditAnywhere, Category = VirtualTexture)
	uint8 bRelaxRuntimeVirtualTextureRestrictions : 1;
	uint8 bRelaxRuntimeVirtualTextureRestrictionsForOldContent : 1;
	
	/** Where the node is inserted in the (post processing) graph, only used if domain is PostProcess */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=PostProcessMaterial, meta=(DisplayName = "Blendable Location"))
	TEnumAsByte<EBlendableLocation> BlendableLocation;

	/** If this is enabled, the blendable will output alpha */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = PostProcessMaterial, meta = (DisplayName = "Output Alpha"))
	uint8 BlendableOutputAlpha : 1;

	/** Specify a user generated scene texture as output, overriding the default output implied by "Blendable Location", only used if domain is PostProcess */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = PostProcessMaterial, meta = (DisplayName = "User Scene Texture"))
	FName UserSceneTexture;

	/** A divisor for the resolution of the User Scene Texture above, allowing an intermediate with reduced resolution */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = PostProcessMaterial, meta = (DisplayName = "User Texture Divisor"))
	FIntPoint UserTextureDivisor = FIntPoint(0, 0);

	/** Set output resolution relative to the given User Scene Texture input.  Negative User Texture Divisors upsample (clamped at full resolution). */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = PostProcessMaterial, meta = (DisplayName = "Resolution Relative To Input"))
	FName ResolutionRelativeToInput;

	/**
	 * Disable pre-exposure scale in post process materials (multiply by View.OneOverPreExposure on inputs, View.PreExposure on output).  Useful for
	 * materials that don't care about the absolute intensity of SceneColor (for example, a blur), simplifying custom HLSL and saving some performance.
	 * Or useful for non-color UserSceneTextures (for example, mask, matte, modulation, offset, or ID textures), where pre-exposure scale is
	 * undesirable.  Pre-exposure scale can be manually reapplied via custom HLSL if needed on specific inputs or the output.
	 */
	UPROPERTY(EditAnywhere, Category = PostProcessMaterial)
	uint8 bDisablePreExposureScale : 1;

	/**
	* Indicates that the material and its instances can be used with neural network engine.
	* This will result in the shaders required to support neural network engine being compiled which will increase shader compile time and memory usage.
	* In addition, an additional pass will run before the postprocess pass for neural network engine, which will increase the rendering cost due to
	* buffer copy and inference.
	*/
	UE_DEPRECATED(5.8, "Always use the GetUsageByFlag() accessor.")
	UPROPERTY(EditAnywhere, Category = PostProcessMaterial)
	uint8 bUsedWithNeuralNetworks : 1;

	/** 
	 * Selectively execute post process material only for pixels that pass the stencil test against the Custom Depth/Stencil buffer. 
	 * Pixels that fail the stencil test are filled with the previous post process material output or scene color.
	 */
	UPROPERTY(EditAnywhere, Category = PostProcessMaterial, AdvancedDisplay)
	uint8 bEnableStencilTest : 1;

	UPROPERTY(EditAnywhere, Category = PostProcessMaterial, AdvancedDisplay, meta = (EditCondition = "bEnableStencilTest"))
	TEnumAsByte<EMaterialStencilCompare> StencilCompare;

	UPROPERTY(EditAnywhere, Category = PostProcessMaterial, AdvancedDisplay, meta = (EditCondition = "bEnableStencilTest"))
	uint8 StencilRefValue = 0;

	/**
	* Set by reference object cannot be modified.
	*/
	UPROPERTY(EditAnywhere, Category = PostProcessMaterial, AdvancedDisplay, meta = (EditCondition = "false"))
	int8 NeuralProfileId = INDEX_NONE;

	UPROPERTY()
	TEnumAsByte<ERefractionMode> RefractionMode_DEPRECATED;

	/** Controls how the Refraction input is interpreted and how the refraction offset into scene color is computed for this material. */
	UPROPERTY(EditAnywhere, Category=Refraction)
	TEnumAsByte<ERefractionMode> RefractionMethod;

	/** Controls whether refraction takes into account the material surface coverage, or not. This is only for when substrate FrontMaterial is plugged in, not legacy root node material for the sake of compatibility. */
	UPROPERTY(EditAnywhere, Category=Refraction)
	TEnumAsByte<ERefractionCoverageMode> RefractionCoverageMode;

	/** Controls whether refraction takes into account the material surface coverage, or not. */
	UPROPERTY(EditAnywhere, Category=PixelDepthOffset)
	TEnumAsByte<EPixelDepthOffsetMode> PixelDepthOffsetMode;

	/** If multiple nodes with the same  type are inserted at the same point, this defined order and if they get combined, only used if domain is PostProcess */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = PostProcessMaterial, meta = (DisplayName = "Blendable Priority"))
	int32 BlendablePriority;

	/** Allows blendability to be turned off, only used if domain is PostProcess */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = PostProcessMaterial, meta = (DisplayName = "Is Blendable"))
	uint8 bIsBlendable : 1;

	/** If non-zero, overrides r.Material.PreshaderGapInterval for this material.  Workaround for a platform specific register overflow bug. */
	UPROPERTY(EditAnywhere, Category = Material, AdvancedDisplay)
	uint16 PreshaderGap;

	/** This is the refraction depth bias, larger values offset distortion to prevent closer objects from rendering into the distorted surface at acute viewing angles but increases the disconnect between surface and where the refraction starts. */
	UPROPERTY(EditAnywhere, Category=Refraction)
	float RefractionDepthBias;

	/** 
	 * Specifies the max world position offset of the material. Use this value to resolve issues with culling and self-occlusion caused by
	 * World Position Offset, and/or to restrict how much offset is permitted (i.e. values are clamped on each axis).
	 * NOTE: A value of 0.0 effectively means "no maximum", and will not clamp the offsets, however it will also not extend culling bounds.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = WorldPositionOffset, meta = (ClampMin = 0.0f))
	float MaxWorldPositionOffsetDisplacement;

	/**
	 * Forces World Position Offset to always be evaluated for this material, even if the primitive it's applied to has disabled it
	 * via "Evaluate World Position Offset" or "World Position Offset Disable Distance".
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = WorldPositionOffset)
	bool bAlwaysEvaluateWorldPositionOffset;

	/** Not a UPROPERTY, used to propagate editor only Substrate material simplification options for preview. */
	FSubstrateCompilationConfig SubstrateCompilationConfig;

	/** 
	 * Guid that uniquely identifies this material. 
	 * Any changes to the state of the material that do not appear separately in the shadermap DDC keys must cause this guid to be regenerated!
	 * For example, a modification to the Expressions array.
	 * Code changes that cause the guid to be regenerated on load should be avoided, as that requires a resave of the content to stop recompiling every load.
	 */
	UPROPERTY()
	FGuid StateId;

private:
	/** Flag used to guarantee that the RT is finished using various resources in this UMaterial before cleanup. */
	FThreadSafeBool ReleasedByRT;

public:
	/** 
	 * FMaterialRenderProxy derivative that represent this material to the renderer, when the renderer needs to fetch parameter values.
	 */
	class FDefaultMaterialInstance* DefaultMaterialInstance;

private:
	/** Inline material resources serialized from disk. To be processed on game thread in PostLoad. */
	TArray<FMaterialResource> LoadedMaterialResources;

	/** 
	 * Material resources used for rendering this material.
	 * There need to be as many entries in this array as can be used simultaneously for rendering.  
	 * For example the material needs to support being rendered at different quality levels and feature levels within the same process.
	 * These are always valid and non-null, but only the entries affected by CacheResourceShadersForRendering are actually valid for rendering.
	 */
	TArray<FMaterialResource*> MaterialResources;
public:

	UE_API UMaterial();
	UE_API UMaterial(FVTableHelper& Helper);

	//~ Begin UMaterialInterface Interface.
	UE_API virtual UMaterial* GetMaterial() override;
	UE_API virtual const UMaterial* GetMaterial() const override;
	UE_API virtual const UMaterial* GetMaterial_Concurrent(TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	UE_API virtual void GetMaterialInheritanceChain(FMaterialInheritanceChain& OutChain) const override;
	UE_API virtual bool GetParameterValue(EMaterialParameterType Type, const FMemoryImageMaterialParameterInfo& ParameterInfo, FMaterialParameterMetadata& OutValue, EMaterialGetParameterValueFlags Flags = EMaterialGetParameterValueFlags::Default) const override;

	UE_API virtual bool GetRefractionSettings(float& OutBiasValue) const override;
	UE_API virtual EBlendableLocation GetBlendableLocation(const UMaterial* Base) const override;
	UE_API virtual int32 GetBlendablePriority(const UMaterial* Base) const override;
	UE_API virtual void GetDependencies(TSet<UMaterialInterface*>& Dependencies) override;
	UE_API virtual FMaterialRenderProxy* GetRenderProxy() const override;
	UE_API virtual UMaterialInterface* GetNaniteOverride(TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	UE_API virtual USubsurfaceProfile* GetSubsurfaceProfile_Internal() const override;
	UE_API virtual uint32 NumSubsurfaceProfileRoot_Internal() const override;
	UE_API virtual USubsurfaceProfile* GetSubsurfaceProfileRoot_Internal(uint32 Index) const override;
	UE_API virtual USubsurfaceProfile* GetSubsurfaceProfileOverride_Internal() const override;
	UE_API virtual uint32 NumSpecularProfile_Internal() const override;
	UE_API virtual USpecularProfile* GetSpecularProfile_Internal(uint32 Index) const override;
	UE_API virtual void GetUsedTextures(TArray<UTexture*>& OutTextures, TOptional<EMaterialQualityLevel::Type> InSpecificQualityLevel = TOptional<EMaterialQualityLevel::Type>(), TOptional<EShaderPlatform> InSpecificShaderPlatform = TOptional<EShaderPlatform>()) const override;
	UE_API virtual void GetUsedTexturesAndIndices(TArray<UTexture*>& OutTextures, TArray< TArray<int32> >& OutIndices, EMaterialQualityLevel::Type QualityLevel, EShaderPlatform InShaderPlatform) const override;
	UE_API virtual void OverrideTexture(const UTexture* InTextureToOverride, UTexture* OverrideTexture, ERHIFeatureLevel::Type InFeatureLevel) override;
	UE_API virtual void SetNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, const UE::Shader::FValue& Value, EShaderPlatform InShaderPlatform) override;
	UE_API virtual void ClearNumericParameterDefault(EMaterialParameterType Type, const FHashedMaterialParameterInfo& ParameterInfo, EShaderPlatform InShaderPlatform) override;
	UE_API virtual uint32 GetUsageFlags() const override;
	UE_API virtual bool GetUsageByFlag(EMaterialUsage Usage) const override;
	UE_API virtual bool SetMaterialUsage(EMaterialUsage Usage) override;
	UE_API virtual FMaterialResource* AllocateResource();
	UE_API virtual FMaterialResource* GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num) override;
	UE_API virtual const FMaterialResource* GetMaterialResource(EShaderPlatform InShaderPlatform, EMaterialQualityLevel::Type QualityLevel = EMaterialQualityLevel::Num) const override;
	UE_API virtual bool GetMaterialLayers(FMaterialLayersFunctions& OutLayers, TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) const override;
	UE_API virtual bool UpdateLightmassTextureTracking() override;
#if WITH_EDITOR
	UE_API virtual bool GetTexturesInPropertyChain(EMaterialProperty InProperty, TArray<UTexture*>& OutTextures, 
		TArray<FName>* OutTextureParamNames, struct FStaticParameterSet* InStaticParameterSet,
		ERHIFeatureLevel::Type InFeatureLevel, EMaterialQualityLevel::Type InQuality) override;
#endif
	UE_API virtual void RecacheUniformExpressions(bool bRecreateUniformBuffer) const override;
	
	UE_API virtual float GetOpacityMaskClipValue() const override;
	UE_API virtual bool GetCastDynamicShadowAsMasked() const override;
	UE_API virtual EBlendMode GetBlendMode() const override;
	UE_API virtual FMaterialShadingModelField GetShadingModels() const override;
	UE_API virtual ETranslucencyLightingMode GetTranslucencyLightingMode() const override;
	UE_API virtual bool IsShadingModelFromMaterialExpression() const override;
	UE_API virtual bool IsTwoSided() const override;
	UE_API virtual bool IsThinSurface() const override;
	UE_API virtual bool IsDitheredLODTransition() const override;
	UE_API virtual bool IsTranslucencyWritingCustomDepth() const override;
	UE_API virtual bool IsTranslucencyWritingVelocity() const override;
	UE_API virtual bool IsTranslucencyVelocityFromDepth() const override;
	UE_API virtual bool IsTranslucencyWritingFrontLayerTransparency() const override;
	UE_API virtual bool IsMasked() const override;
	UE_API virtual bool IsDeferredDecal() const override;
	UE_API virtual bool IsUIMaterial() const override;
	UE_API virtual bool IsPostProcessMaterial() const override;
	UE_API virtual bool IsLightFunctionMaterial() const override;
	UE_API bool IsPostProcessMaterialOutputingAlpha() const;
	UE_API virtual bool CastsRayTracedShadows() const override;
	UE_API virtual bool IsTessellationEnabled() const override;
	UE_API virtual FDisplacementScaling GetDisplacementScaling() const override;
	UE_API virtual bool IsDisplacementFadeEnabled() const override;
	UE_API virtual FDisplacementFadeRange GetDisplacementFadeRange() const override;
	UE_API virtual float GetMaxWorldPositionOffsetDisplacement() const override;
	UE_API virtual bool ShouldAlwaysEvaluateWorldPositionOffset() const override;
	UE_API virtual bool HasPixelAnimation() const override;
	UE_API virtual bool HasVertexInterpolator() const override;
	UE_API virtual bool HasCustomizedUVs() const override;
	UE_API virtual bool WritesToRuntimeVirtualTexture() const override;
	UE_API virtual bool HasMeshPaintTexture() const override;
	UE_API virtual bool HasCustomPrimitiveData() const override;
	UE_API virtual bool HasSubstrateRoughnessTracking() const override;
	UE_API virtual bool IsCompatibleWithLumenCardSharing() const override;

	UE_API bool IsMobileSeparateTranslucencyEnabled() const;

	UE_API virtual FGraphEventArray PrecachePSOs(const FPSOPrecacheVertexFactoryDataList& VertexFactoryDataList, const FPSOPrecacheParams& PreCacheParams, EPSOPrecachePriority Priority, TArray<FMaterialPSOPrecacheRequestID>& OutMaterialPSORequestIDs) override;

	UE_API void SetShadingModel(EMaterialShadingModel NewModel);

	/** Checks to see if an input property should be active, based on the state of the material */
	UE_API virtual bool IsPropertyActive(EMaterialProperty InProperty) const override;

	/** Like IsPropertyActive(), but considers any state overriden by DerivedMaterial */
	UE_API bool IsPropertyActiveInDerived(EMaterialProperty InProperty, const UMaterialInterface* DerivedMaterial) const;

#if WITH_EDITOR
	UE_API virtual void ForceRecompileForRendering(EMaterialShaderPrecompileMode CompileMode = EMaterialShaderPrecompileMode::Default) override;

	/* returns whether valid compilation output exists. Outputs all default textures used by the material, based on the compilation output. */
	UE_API virtual bool TryGetUsedTexturesInCookCache(TArray<TObjectPtr<UObject>>& OutTextures) override;
#endif // WITH_EDITOR
	//~ End UMaterialInterface Interface.

	//~ Begin UObject Interface
	UE_API virtual void PreSave(FObjectPreSaveContext ObjectSaveContext) override;
#if WITH_EDITOR
	UE_API virtual void OnCookEvent(UE::Cook::ECookEvent CookEvent, UE::Cook::FCookEventContext& CookContext) override;
#endif
	UE_API virtual void PostInitProperties() override;
	UE_API virtual void Serialize(FArchive& Ar) override;
	UE_API virtual void PostDuplicate(bool bDuplicateForPIE) override;
	UE_API virtual void PostLoad() override;
#if WITH_EDITORONLY_DATA
	UE_API static void DeclareConstructClasses(TArray<FTopLevelAssetPath>& OutConstructClasses, const UClass* SpecificSubclass);
#endif
#if WITH_EDITOR
	UE_API virtual void BeginCacheForCookedPlatformData( const ITargetPlatform *TargetPlatform ) override;
	UE_API virtual bool IsCachedCookedPlatformDataLoaded( const ITargetPlatform* TargetPlatform ) override;
	UE_API virtual void ClearCachedCookedPlatformData( const ITargetPlatform *TargetPlatform ) override;
	UE_API virtual void ClearAllCachedCookedPlatformData() override;
#endif
#if WITH_EDITOR
	UE_API virtual void PreEditChange(FProperty* PropertyAboutToChange) override;
	UE_API virtual void PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent) override;
	UE_API virtual bool CanEditChange(const FProperty* InProperty) const override;
	UE_API virtual bool Modify(bool bAlwaysMarkDirty = true) override;
#endif // WITH_EDITOR
	UE_API virtual void BeginDestroy() override;
	UE_API virtual bool IsReadyForFinishDestroy() override;
	UE_API virtual void FinishDestroy() override;
	UE_API virtual void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) override;
	UE_API static void AddReferencedObjects(UObject* InThis, FReferenceCollector& Collector);
	UE_API virtual bool CanBeClusterRoot() const override;
	UE_API virtual void GetAssetRegistryTags(FAssetRegistryTagsContext Context) const override;
	//~ End UObject Interface

#if WITH_EDITOR
	/** Cancels any currently outstanding compilation jobs for this material. Useful in the material editor when some edits superceds existing, in flight compilation jobs.*/
	UE_API virtual void CancelOutstandingCompilation();
#endif // WITH_EDITOR

	/**
	 * Return the default material, loading it if necessary
	 */
	UE_API static UMaterial* GetDefaultMaterial(EMaterialDomain Domain);

	/**
	 * Returns true if the material is one of the default materials.
	 */
	UE_API bool IsDefaultMaterial() const;

	/** 
	 * Releases rendering resources used by this material. 
	 * This should only be called directly if the material will not be deleted through the GC system afterward.
	 * FlushRenderingCommands() must have been called before this.
	 */
	UE_API void ReleaseResources();

	/** Checks to see if the Usage flag has an annotation marking it as needing to be saved */
	UE_API bool IsUsageFlagDirty(EMaterialUsage Usage);
	
	UE_DEPRECATED(5.7, "Please use IsCompilingOrHadCompileError with EShaderPlatform argument and not ERHIFeatureLevel::Type")
	UE_API bool IsCompilingOrHadCompileError(ERHIFeatureLevel::Type InFeatureLevel);

	/** Useful to customize rendering if that case (e.g. hide the object) */
	UE_API bool IsCompilingOrHadCompileError(EShaderPlatform InShaderPlatform);

	/** Tracking of in-flight uniform expression cache update operations for the DefaultMaterialInstance, for thread safety destroying the resource. */
	void StartCacheUniformExpressions() const;
	void FinishCacheUniformExpressions() const;

#if !(UE_BUILD_SHIPPING || UE_BUILD_TEST)
	/**
	 * Output to the log which materials and textures are used by this material.
	 * @param Indent	Number of tabs to put before the log.
	 */
	UE_API virtual void LogMaterialsAndTextures(FOutputDevice& Ar, int32 Indent) const override;
#endif

	/**
	 *	Returns all the Guids related to this material. For material instances, this includes the parent hierarchy.
	 *  Used for versioning as parent changes don't update the child instance Guids.
	 *
	 *	@param	bIncludeTextures	Whether to include the referenced texture Guids.
	 *	@param	OutGuids			The list of all resource guids affecting the precomputed lighting system and texture streamer.
	 */
	UE_API virtual void GetLightingGuidChain(bool bIncludeTextures, TArray<FGuid>& OutGuids) const override;

#if WITH_EDITOR
	/**
	 *	Returns a CRC of all the Guids related to this material's shader.
	 *  This includes Guids from the parent hierarchy (for material instances),
	 *  material function state, and parameter assignment state.
	 *  NOTE this function does NOT include texture content state or texture streaming state.
	 *  Used as a faster way to detect changes than GetLightingGuidChain.
	 */
	UE_API virtual uint32 ComputeAllStateCRC() const override;
#endif // WITH_EDITOR

private:
	void SetInitialValues();

	/** Handles setting up an annotation for this object if a flag has changed value */
	UE_API void MarkUsageFlagDirty(EMaterialUsage Usage, bool CurrentValue, bool NewValue);
	
	/** to share code for PostLoad() and PostEditChangeProperty(), and UMaterialInstance::InitResources(), needs to be refactored */
	UE_API void PropagateDataToMaterialProxy();

#if WITH_EDITOR
	/** Marks the material's package dirty in order to make a material usage change set during map load persistent. 
	  * This couldn't be done during map load as loading cannot mark packages dirty. Invoked manually by the user 
	  * from the Map Check message log.
	  */
	UE_API void FixupMaterialUsageAfterLoad();
#endif

public:

	/** Directly set the usage flag on this material. This doesn't validate the usage flag for the material, and it doesn't trigger recompilation. */
	UE_API void SetUsageByFlag(EMaterialUsage Usage, bool NewValue);

	UE_DEPRECATED(5.8, "Use the new (virtual) implementation")
	bool SetMaterialUsage(bool& bNeedsRecompile, EMaterialUsage Usage, UMaterialInterface* MaterialInstance = nullptr) { return SetMaterialUsage(Usage); }

	UE_API virtual void CacheShaders(EMaterialShaderPrecompileMode CompileMode) override;
#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
	UE_API virtual int64 ReleaseRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform InactivePlatform) override;
	UE_API virtual void PreloadRuntimeFeatureLevelSwitchShaderCode(EShaderPlatform TargetPlatform, FGraphEventArray& OutCompletionEvents) override;
#endif
#if WITH_EDITOR
	UE_API virtual void CacheGivenTypesForCooking(EShaderPlatform ShaderPlatform, ERHIFeatureLevel::Type FeatureLevel, EMaterialQualityLevel::Type QualityLevel, const TArray<const FVertexFactoryType*>& VFTypes, const TArray<const FShaderPipelineType*> PipelineTypes, const TArray<const FShaderType*>& ShaderTypes) override;
#endif
	UE_API virtual bool IsComplete() const override;

#if WITH_EDITOR
	UE_API virtual bool IsCompiling() const override;
#endif

#if WITH_EDITORONLY_DATA
	UE_API virtual bool IterateDependentFunctions(TFunctionRef<bool(UMaterialFunctionInterface*)> Predicate) const override;
	UE_API virtual void GetDependentFunctions(TArray<class UMaterialFunctionInterface*>& DependentFunctions) const override;
#endif // WITH_EDITORONLY_DATA

	/** Returns the material's decal response mode */
	uint32 GetMaterialDecalResponse() const { return MaterialDecalResponse; }

#if WITH_EDITOR
	UE_API void UpdateCachedExpressionData();
#endif

	/** 
	 * Cache resource shaders for rendering. 
	 * If a matching shader map is not found in memory or the DDC, a new one will be compiled.
	 * The results will be applied to this FMaterial in the renderer when they are finished compiling.
	 * Note: This modifies material variables used for rendering and is assumed to be called within a FMaterialUpdateContext!
	 */
	UE_API void CacheResourceShadersForRendering(bool bRegenerateId, EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default);

#if WITH_EDITOR
	/**
	 * Cache resource shaders for cooking on the given shader platform.
	 * If a matching shader map is not found in memory or the DDC, a new one will be compiled.
	 * This does not apply completed results to the renderer scenes.
	 * Caller is responsible for deleting OutCachedMaterialResources.
	 * Note: This modifies material variables used for rendering and is assumed to be called within a FMaterialUpdateContext!
	 */
	UE_API void CacheResourceShadersForCooking(EShaderPlatform Platform, TArray<FMaterialResourceForCooking>& OutCachedMaterialResources, 
		const ITargetPlatform* TargetPlatform = nullptr, bool bBlocking = false);
#endif

private:
	/**
	 * Flush existing resource shader maps and combines the material resource's Ids with another unique guid that represent the transformation applied so we can stay deterministic.
	 * If the guid given is non-valid (default value) we generate an entirely new guid for the resource.
	 * @param	TransformationId	If valid, combine this guid with the current material resource's Ids yielding a new but deterministic Ids.
	 */
	UE_API virtual void ReleaseResourcesAndMutateDDCKey(const FGuid& TransformationId = FGuid());
	
	/** First half of CacheResourceShadersForRendering, begins caching the resources of the active feature levels. */
	UE_API void BeginCacheResourceShadersForRendering(bool bRegenerateId, EMaterialShaderPrecompileMode PrecompileMode);

	/** Second half of CacheResourceShadersForRendering, finishes caching whichever current resources were begun and recaches uniform expressions. */
	UE_API void FinishCacheResourceShadersForRendering();

	UE_API void GetNewResources(EShaderPlatform ShaderPlatform, TArray<FMaterialResource*>& NewResourcesToCache);

	/** Caches shader maps for an array of material resources. */
	UE_API void CacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default, const ITargetPlatform* TargetPlatform = nullptr);

#if WITH_EDITOR

	/** Begins caching shader maps for an array of material resources. */
	UE_API void BeginCacheShadersForResources(EShaderPlatform ShaderPlatform, const TArray<FMaterialResource*>& ResourcesToCache, EMaterialShaderPrecompileMode PrecompileMode = EMaterialShaderPrecompileMode::Default, const ITargetPlatform* TargetPlatform = nullptr);

	/**
	 * Retrieves a hash of all texture references which should force a recompile of this material
	 */
	uint64 GetForceRecompileTextureIdsHash() const;

	/** GetForceRecompileTextureIdsHash() as of the last CacheResourceShadersForRendering, MAX_uint64 when unset. */
	uint64 CachedForceRecompileTextureIdsHash = MAX_uint64;
#endif // WITH_EDITOR

	static UE_API bool IsPropertyActiveInternal(
		EMaterialProperty InProperty,
		EMaterialDomain Domain,
		EBlendMode BlendMode,
		FMaterialShadingModelField ShadingModels,
		ETranslucencyLightingMode TranslucencyLightingMode,
		ERefractionMode RefractionMethod,
		bool bIsTessellationEnabled,
		bool bBlendableOutputAlpha,
		bool bUsesDistortion,
		bool bIsShadingModelFromMaterialExpression,
		bool bIsTranslucencyWritingVelocity,
		bool bIsThinSurface,
		bool bIsPropertySupported,
		bool bFrontMaterialIsConnected);

public:
	/* Helper functions for text output of properties. */
	UE_API static const TCHAR* GetMaterialShadingModelString(EMaterialShadingModel InMaterialShadingModel);
	UE_API static EMaterialShadingModel GetMaterialShadingModelFromString(const TCHAR* InMaterialShadingModelStr);
	UE_API static const TCHAR* GetBlendModeString(EBlendMode InBlendMode);
	UE_API static EBlendMode GetBlendModeFromString(const TCHAR* InBlendModeStr);

	UE_API virtual void UpdateShaderMapDerivedData() override;

	/**
	 * Looks through the ReferencedDefaultTextures array for the texture present at the given Idx.
	 * At editor time, it looks through all default textures. 
	 * At runtime, it has access to default textures based on cook output, if ShouldStripUnusedDefaultTextures returns true.
	 * @return The default texture that is relevant to the given Idx or nullptr if not present.
	 */
	UE_API virtual TObjectPtr<UObject> GetDefaultTextureAtIdx(const int32 InIdx, TMicRecursionGuard RecursionGuard = TMicRecursionGuard()) override;
	UE_API virtual void DumpDebugInfo(FOutputDevice& OutputDevice) const override;
	UE_API void SaveShaderStableKeys(const class ITargetPlatform* TP);
	UE_API virtual void SaveShaderStableKeysInner(const class ITargetPlatform* TP, const struct FStableShaderKeyAndValue& SaveKeyVal) override;

#if WITH_EDITOR
	UE_API virtual void GetShaderTypes(EShaderPlatform Platform, const ITargetPlatform* TargetPlatform, TArray<FDebugShaderTypeInfo>& OutShaderInfo) override;

	UE_API virtual void AppendCompileStateDebugInfo(FStringBuilderBase& OutDebugInfo) const override;
#endif // WITH_EDITOR

	UE_API bool IsPropertyConnected(EMaterialProperty Property) const;
	UE_API bool HasBaseColorConnected() const;
	UE_API bool HasRoughnessConnected() const;
	UE_API bool HasAmbientOcclusionConnected() const;
	UE_API bool HasNormalConnected() const;
	UE_API bool HasSpecularConnected() const;
	UE_API bool HasMetallicConnected() const;
	UE_API bool HasEmissiveColorConnected() const;
	UE_API bool HasAnisotropyConnected() const;
	UE_API bool HasSurfaceThicknessConnected() const;
	UE_API bool HasSubstrateFrontMaterialConnected() const;
	UE_API bool HasVertexPositionOffsetConnected() const;
	UE_API bool HasDisplacementConnected() const;
	UE_API bool HasPixelDepthOffsetConnected() const;

	// Return true if the property is supported
	UE_API bool IsPropertySupported(EMaterialProperty InProperty) const;

	/** Returns true if the material property is relevant for mobile platforms */
	UE_API static bool IsPropertyRelevantForMobile(EMaterialProperty InProperty);

#if WITH_EDITOR
	UE_API static void NotifyCompilationFinished(UMaterialInterface* Material);

	DECLARE_EVENT_OneParam( UMaterial, FMaterialCompilationFinished, UMaterialInterface* );
	UE_API static FMaterialCompilationFinished& OnMaterialCompilationFinished();
#endif // WITH_EDITOR

private:
#if WITH_EDITOR
	static FMaterialCompilationFinished MaterialCompilationFinishedEvent;
#endif // WITH_EDITOR

	friend class FLightmassMaterialProxy;
	/** Class that knows how to update Materials */
	friend class FMaterialUpdateContext;
	friend class FMaterialResource;
	friend class FMaterialEditor;
	friend class FMaterialDetailCustomization;
	friend struct FMaterialBuildData;
	friend struct FMaterialBuildEngineData;
	friend struct FMaterialEditorEvents;
	friend struct FMaterialEngineData;
	friend struct FMaterialEngineExtension;
	friend struct UE::Materials::Private::FMaterialCookAccess;
	friend struct UE::Materials::Private::FMaterialBuildAccess;
	friend struct UE::Materials::Private::FMaterialBuildEngineFixups;
#if WITH_EDITOR
	/** Renews the state id of a material whose pending shader cache an edit cancelled, see FMaterialAsyncCacheTracker::RecacheCancelledOwners. */
	friend class FMaterialAsyncCacheTracker;
#endif

	// DO NOT CALL outside of FMaterialEditor!
	UE_API static void ForceNoCompilationInPostLoad(bool bForceNoCompilation);
};

#undef UE_API
