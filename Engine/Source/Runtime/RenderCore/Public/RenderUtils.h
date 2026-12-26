// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "RHIDefinitions.h"
#include "RHIFwd.h"
#include "RHIShaderPlatform.h"
#include "RHIFeatureLevel.h"
#include "ReadOnlyCVARCache.h"

#define UE_API RENDERCORE_API

class ITargetPlatform;
class ITargetPlatformSettings;
struct IPooledRenderTarget;
enum class ERayTracingMode : uint8;

extern UE_API void RenderUtilsInit();

#if WITH_RUNTIME_FEATURE_LEVEL_SWITCH
/**
 * Whether RFLS is allowed at runtime. This gate is used throughout the engine to ensure identical behavior when disabled.
 */
extern UE_API bool AllowRuntimeFeatureLevelSwitch();

/**
 * Load-time feature level under RFLS, GMaxRHIFeatureLevel otherwise.
 * Prefer other context-specific feature level sources when available.
 * The return value can always safely index GShaderPlatformForFeatureLevel.
 */
extern UE_API ERHIFeatureLevel::Type GetRuntimeSwitchedFeatureLevel();

/**
 * The shader platform the mobile renderer uses, regardless of the current feature level.
 */
extern UE_API EShaderPlatform GetRuntimeMobileShaderPlatform();

/**
 * Whether Platform is a mobile shader platform RFLS can keep resident beside a deferred primary.
 */
FORCEINLINE constexpr bool IsRuntimeFeatureLevelSwitchSecondaryPlatform(EShaderPlatform Platform)
{
	return Platform == SP_PCD3D_ES3_1 || Platform == SP_PCD3D_ES3_1_DXC || Platform == SP_METAL_ES3_1;
}

/**
 * Whether Primary can host a runtime switch to Secondary: a deferred platform and its mobile counterpart on the same RHI.
 */
FORCEINLINE constexpr bool CanRuntimeFeatureLevelSwitchBetween(EShaderPlatform Primary, EShaderPlatform Secondary)
{
	return (Primary == SP_PCD3D_SM6 && (Secondary == SP_PCD3D_ES3_1 || Secondary == SP_PCD3D_ES3_1_DXC))
		|| (Primary == SP_METAL_SM6 && Secondary == SP_METAL_ES3_1);
}

/**
 * Name of the first platform setting Secondary's shaders must share with Primary's for a runtime switch, or nullptr when all match.
 */
extern UE_API const TCHAR* FindRuntimeFeatureLevelSwitchSettingMismatch(EShaderPlatform Primary, EShaderPlatform Secondary);

/**
 * Kill switch only usable during PreInit to force RFLS off when it won't work.
 */
extern UE_API void DisableRuntimeFeatureLevelSwitch();

/**
 * True during UWorld::ShaderPlatformChanged to differentiate scene recreate from final teardown.
 * Access only from the game thread.
 */
extern UE_API bool GRuntimeFeatureLevelSwitchInPlaceRecreate;
#else
FORCEINLINE constexpr bool AllowRuntimeFeatureLevelSwitch() { return false; }
FORCEINLINE ERHIFeatureLevel::Type GetRuntimeSwitchedFeatureLevel() { return GMaxRHIFeatureLevel; }
FORCEINLINE EShaderPlatform GetRuntimeMobileShaderPlatform() { return GMaxRHIShaderPlatform; }
#endif

/** Shader platform selected for runtime rendering. Prefer the scene's platform when available. */
extern UE_API EShaderPlatform GetRuntimeSwitchedShaderPlatform();

#define NUM_DEBUG_UTIL_COLORS (32)
inline constexpr FColor DebugUtilColor[NUM_DEBUG_UTIL_COLORS] = 
{
	FColor(20,226,64),
	FColor(210,21,0),
	FColor(72,100,224),
	FColor(14,153,0),
	FColor(186,0,186),
	FColor(54,0,175),
	FColor(25,204,0),
	FColor(15,189,147),
	FColor(23,165,0),
	FColor(26,206,120),
	FColor(28,163,176),
	FColor(29,0,188),
	FColor(130,0,50),
	FColor(31,0,163),
	FColor(147,0,190),
	FColor(1,0,109),
	FColor(2,126,203),
	FColor(3,0,58),
	FColor(4,92,218),
	FColor(5,151,0),
	FColor(18,221,0),
	FColor(6,0,131),
	FColor(7,163,176),
	FColor(8,0,151),
	FColor(102,0,216),
	FColor(10,0,171),
	FColor(11,112,0),
	FColor(12,167,172),
	FColor(13,189,0),
	FColor(16,155,0),
	FColor(178,161,0),
	FColor(19,25,126)
};

#define NUM_CUBE_VERTICES 36

/** The indices for drawing a cube. */
extern UE_API const uint16 GCubeIndices[36];

/**
 * Maps from an X,Y,Z cube vertex coordinate to the corresponding vertex index.
 */
inline uint16 GetCubeVertexIndex(uint32 X,uint32 Y,uint32 Z) { return (uint16)(X * 4 + Y * 2 + Z); }

/**
* A 3x1 of xyz(11:11:10) format.
*/
struct FPackedPosition
{
	union
	{
		struct
		{
#if PLATFORM_LITTLE_ENDIAN
			int32	X :	11;
			int32	Y : 11;
			int32	Z : 10;
#else
			int32	Z : 10;
			int32	Y : 11;
			int32	X : 11;
#endif
		} Vector;

		uint32		Packed;
	};

	// Constructors.
	FPackedPosition() : Packed(0) {}
	FPackedPosition(const FVector3f& Other) : Packed(0) 
	{
		Set(Other);
	}
	FPackedPosition(const FVector3d& Other) : Packed(0) 
	{
		Set(Other);
	}
	
	// Conversion operators.
	FPackedPosition& operator=( FVector3f Other )
	{
		Set( Other );
		return *this;
	}
	FPackedPosition& operator=( FVector3d Other )
	{
		Set( Other );
		return *this;
	}

	operator FVector3f() const;
	VectorRegister GetVectorRegister() const;

	// Set functions.
	void Set(const FVector3f& InVector);
	void Set(const FVector3d& InVector);

	// Serializer.
	friend FArchive& operator<<(FArchive& Ar,FPackedPosition& N);
};


/** Flags that control ConstructTexture(2D/2DArray/Volume/etc.) */
enum EConstructTextureFlags : uint32
{
	/** Compress RGBA8 to DXT */
	CTF_Compress =				0x01,
	/** Don't actually compress until the package is saved */
	CTF_DeferCompression =		0x02,
	/** Enable SRGB on the texture */
	CTF_SRGB =					0x04,
	/** Generate mipmaps for the texture */
	CTF_AllowMips =				0x08,
	/** Use DXT1a to get 1 bit alpha but only 4 bits per pixel (note: color of alpha'd out part will be black) */
	CTF_ForceOneBitAlpha =		0x10,
	/** When rendering a masked material, the depth is in the alpha, and anywhere not rendered will be full depth, which should actually be alpha of 0, and anything else is alpha of 255 */
	CTF_RemapAlphaAsMasked =	0x20,
	/** Ensure the alpha channel of the texture is opaque white (255). */
	CTF_ForceOpaque =			0x40,
	/** Don't call a post edit change on the texture. */
	CTF_SkipPostEdit =			0x80,

	/** Default flags (maps to previous defaults to ConstructTexture2D) */
	CTF_Default = CTF_Compress | CTF_SRGB,
};

/**
 * Calculates the amount of memory used for a single mip-map of a texture 3D.
 *
 * Use GPixelFormats[Format].Get3DTextureMipSizeInBytes() instead.
 * 
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param TextureSizeZ		Number of slices (for the base mip-level)
 * @param Format	Texture format
 * @param MipIndex	The index of the mip-map to compute the size of.
 */
UE_API SIZE_T CalcTextureMipMapSize3D( uint32 TextureSizeX, uint32 TextureSizeY, uint32 TextureSizeZ, EPixelFormat Format, uint32 MipIndex);

/**
 * Calculates the extent of a mip.
 *
 * Incorrectly forces min mip size to be block dimensions: UE-159189
 * 
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param TextureSizeZ		Number of depth texels (for the base mip-level)
 * @param Format			Texture format
 * @param MipIndex			The index of the mip-map to compute the size of.
 * @param OutXExtent		The extent X of the mip
 * @param OutYExtent		The extent Y of the mip
 * @param OutZExtent		The extent Z of the mip
 */
UE_API void CalcMipMapExtent3D( uint32 TextureSizeX, uint32 TextureSizeY, uint32 TextureSizeZ, EPixelFormat Format, uint32 MipIndex, uint32& OutXExtent, uint32& OutYExtent, uint32& OutZExtent );

/**
 * Calculates the extent of a mip.
 *
 * Incorrectly forces min mip size to be block dimensions: UE-159189
 * 
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipIndex	The index of the mip-map to compute the size of.
 */
UE_API FIntPoint CalcMipMapExtent( uint32 TextureSizeX, uint32 TextureSizeY, EPixelFormat Format, uint32 MipIndex );

/**
 * Calculates the amount of memory used for a single mip-map of a texture.
 * 
 * Use GPixelFormats[Format].Get2DTextureMipSizeInBytes() instead.
 *
 * @param TextureSizeX		Number of horizontal texels (for the base mip-level)
 * @param TextureSizeY		Number of vertical texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipIndex	The index of the mip-map to compute the size of.
 */
UE_API SIZE_T CalcTextureMipMapSize( uint32 TextureSizeX, uint32 TextureSizeY, EPixelFormat Format, uint32 MipIndex );

/**
 * Calculates the amount of memory used for a texture.
 *
 * Use GPixelFormats[Format].Get2DTextureSizeInBytes() instead.
 * 
 * @param SizeX		Number of horizontal texels (for the base mip-level)
 * @param SizeY		Number of vertical texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipCount	Number of mip-levels (including the base mip-level)
 */
UE_API SIZE_T CalcTextureSize( uint32 SizeX, uint32 SizeY, EPixelFormat Format, uint32 MipCount );

/**
 * Calculates the amount of memory used for a texture.
 *
 * Use GPixelFormats[Format].Get3DTextureSizeInBytes() instead.
 * 
 * @param SizeX		Number of horizontal texels (for the base mip-level)
 * @param SizeY		Number of vertical texels (for the base mip-level)
 * @param SizeY		Number of depth texels (for the base mip-level)
 * @param Format	Texture format
 * @param MipCount	Number of mip-levels (including the base mip-level)
 */
UE_API SIZE_T CalcTextureSize3D( uint32 SizeX, uint32 SizeY, uint32 SizeZ, EPixelFormat Format, uint32 MipCount );

/**
 * Copies the data for a 2D texture between two buffers with potentially different strides.
 * @param Source       - The source buffer
 * @param Dest         - The destination buffer.
 * @param SizeY        - The height of the texture data to copy in pixels.
 * @param Format       - The format of the texture being copied.
 * @param SourceStride - The stride of the source buffer.
 * @param DestStride   - The stride of the destination buffer.
 */
UE_API void CopyTextureData2D(const void* Source,void* Dest,uint32 SizeY,EPixelFormat Format,uint32 SourceStride,uint32 DestStride);

/**
 *  Returns the valid channels for this pixel format
 * 
 * @return e.g. EPixelFormatChannelFlags::R for PF_R8
 */
UE_API EPixelFormatChannelFlags GetPixelFormatValidChannels(EPixelFormat InPixelFormat);


/**
 * Convert from ECubeFace to text string
 * @param Face - ECubeFace type to convert
 * @return text string for cube face enum value
 */
UE_API const TCHAR* GetCubeFaceName(ECubeFace Face);

/**
 * Convert from text string to ECubeFace 
 * @param Name e.g. RandomNamePosX
 * @return CubeFace_MAX if not recognized
 */
UE_API ECubeFace GetCubeFaceFromName(const FString& Name);

UE_API FVertexDeclarationRHIRef& GetVertexDeclarationFVector4();

UE_API FVertexDeclarationRHIRef& GetVertexDeclarationFVector3();

UE_API FVertexDeclarationRHIRef& GetVertexDeclarationFVector2();

/** True if HDR is enabled for the mobile renderer. */
UE_API bool IsMobileHDR();

UE_API bool IsMobileDeferredShadingEnabled(const FStaticShaderPlatform Platform);

UE_API bool MobileForwardEnableLocalLights(const FStaticShaderPlatform Platform);

UE_API bool MobileForwardEnableParticleLights(const FStaticShaderPlatform Platform);

UE_API bool PlatformGPUSceneUsesUniformBufferView(const FStaticShaderPlatform Platform);

UE_API bool MobileRequiresSceneDepthAux(const FStaticShaderPlatform Platform);

UE_API bool MobileAllowFramebufferFetch(const FStaticShaderPlatform Platform);

UE_API bool SupportsTextureCubeArray(ERHIFeatureLevel::Type FeatureLevel);

UE_API bool AllowHighQualityLightmaps(const FStaticFeatureLevel FeatureLevel);

UE_API bool MaskedInEarlyPass(const FStaticShaderPlatform Platform);

UE_API bool AllowPixelDepthOffset(const FStaticShaderPlatform Platform);

UE_API bool AllowPerPixelShadingModels(const FStaticShaderPlatform Platform);

UE_API uint32 GetPlatformShadingModelsMask(const FStaticShaderPlatform Platform);

/** Returns whether AO is enabled. Only valid for a mobile forward shading. */
UE_API bool IsMobileAmbientOcclusionEnabled(const FStaticShaderPlatform Platform);

UE_API bool AreMobileScreenSpaceReflectionsEnabled(const FStaticShaderPlatform Platform);

UE_API bool IsMobileDistanceFieldEnabled(const FStaticShaderPlatform Platform);

UE_API bool IsMobileMovableSpotlightShadowsEnabled(const FStaticShaderPlatform Platform);

UE_API bool IsMobileCapsuleShadowsEnabled(const FStaticShaderPlatform Platform);

UE_API bool IsMobileCapsuleDirectShadowsEnabled(const FStaticShaderPlatform Platform);

UE_API bool MobileForwardEnableClusteredReflections(const FStaticShaderPlatform Platform);

enum class EMobileLocalLightShadowMethod : uint8
{
	/** Movable spot and point light shadows are not enabled on the platform */
	None,
	/** The shadow map is filtered in the local light shader. Deferred shading that always runs lighting in its own pass */
	Inline,
	/** Shadows are projected into the screen space shadow mask before lighting. Forward shading, and deferred shading that can run in a single pass */
	ShadowMask,
};

UE_API EMobileLocalLightShadowMethod GetMobileLocalLightShadowMethod(const FStaticShaderPlatform Platform);

UE_API bool MobileUsesShadowMaskTexture(const FStaticShaderPlatform Platform);

UE_API bool MobileUsesExtendedGBuffer(const FStaticShaderPlatform Platform);

UE_API bool MobileUsesGBufferCustomData(const FStaticShaderPlatform Platform);

UE_API bool MobileBasePassAlwaysUsesCSM(const FStaticShaderPlatform Platform);

UE_API bool MobileUsesFullDepthPrepass(const FStaticShaderPlatform Platform);

UE_API bool ShouldForceFullDepthPass(const FStaticShaderPlatform Platform);

UE_API bool SupportsGen4TAA(const FStaticShaderPlatform Platform);

UE_API bool SupportsTSR(const FStaticShaderPlatform Platform);

/** Whether mobile TSR (r.Mobile.AntiAliasing=4) can run on this platform, which needs Gen4 TAA */
UE_API bool SupportsMobileTSR(const FStaticShaderPlatform Platform);

/** Whether AAM_TSR can run on this platform, as desktop or mobile TSR */
UE_API bool SupportsAnyTSR(const FStaticShaderPlatform Platform);

UE_API bool PlatformSupportsVelocityRendering(const FStaticShaderPlatform Platform);

UE_API bool IsUsingDBuffers(const FStaticShaderPlatform Platform);

/** Returns if ForwardShading is enabled. Only valid for the current platform (otherwise call ITargetPlatform::UsesForwardShading()). */
UE_API bool IsForwardShadingEnabled(const FStaticShaderPlatform Platform);

/** Return true if all forward shaded material should blend the interpolated sky boxes for higher quality. */
UE_API bool ForwardShadingForcesSkyLightCubemapBlending(const FStaticShaderPlatform Platform);

/** Number of tail mips of an ambient lighting volume capture cubemap reserved for its diffuse irradiance result. See r.AmbientLightingVolume.DiffuseMipCount. */
UE_API int32 GetAmbientLightingVolumeDiffuseMipCount();

/** Return true the sky light capture can affect the height fog. */
UE_API bool SupportsSkyLightCaptureAffectsHeightFogInScattering(const FStaticShaderPlatform Platform);

/** Returns if the GBuffer is used. Only valid for the current platform. */
UE_API bool IsUsingGBuffers(const FStaticShaderPlatform Platform);

/** Returns whether the base pass should output to the velocity buffer is enabled for a given shader platform */
UE_API bool IsUsingBasePassVelocity(const FStaticShaderPlatform Platform);

/** Returns whether the base pass should use selective outputs for a given shader platform */
UE_API bool IsUsingSelectiveBasePassOutputs(const FStaticShaderPlatform Platform);

/** Returns whether distance fields are enabled for a given shader platform */
UE_API bool IsUsingDistanceFields(const FStaticShaderPlatform Platform);

/** Returns if water should render distance field shadow a second time for the water surface. This is for a platofrm so can be used at cook time. */
UE_API bool IsWaterDistanceFieldShadowEnabled(const FStaticShaderPlatform Platform);

/** Returns if water needs a separate main directional light texture. This is for a platofrm so can be used at cook time or at runtime. */
UE_API bool IsWaterSeparateMainDirLightEnabled(const FStaticShaderPlatform Platform);

/** Returns if Mobile Distance Field AO Enabled. */
UE_API bool IsMobileDistanceFieldAOEnabled(const FStaticShaderPlatform Platform);

/** Returns if Stencil For LOD Dither is Enabled for this ShaderPlatform. */
UE_API bool IsStencilForLODDitherEnabled(const FStaticShaderPlatform Platform);

/** Returns shading path node material override. Returns -1 if no override. */
UE_API int32 GetMaterialShadingPathNodeOverride(const FStaticShaderPlatform Platform);

UE_DEPRECATED(5.9, "This function is deprecated and will be removed")
UE_API bool UseGPUScene(const FStaticShaderPlatform Platform, const FStaticFeatureLevel FeatureLevel);

UE_DEPRECATED(5.9, "This function is deprecated and will be removed")
UE_API bool UseGPUScene(const FStaticShaderPlatform Platform);

UE_API bool ForceSimpleSkyDiffuse(const FStaticShaderPlatform Platform);

UE_API bool VelocityEncodeDepth(const FStaticShaderPlatform Platform);

UE_API bool VelocityEncodeHasPixelAnimation(const FStaticShaderPlatform Platform);

UE_API bool VelocitySupportsTemporalResponsiveness(const FStaticShaderPlatform Platform);

UE_API bool VelocitySupportsPixelShaderMotionVectorWorldOffset(const FStaticShaderPlatform Platform);

UE_API bool PlatformSupportsOpenXRMotionVectors(const FStaticShaderPlatform Platform);

UE_API bool VelocityIncludeStationaryPrimitives(const FStaticShaderPlatform Platform);

UE_API bool PlatformSupportsSeparatedSubsurfaceDiffuse(const FStaticShaderPlatform Platform);

/** Unit cube vertex buffer (VertexDeclarationFVector4) */
UE_API FBufferRHIRef& GetUnitCubeVertexBuffer();

/** Unit cube index buffer */
UE_API FBufferRHIRef& GetUnitCubeIndexBuffer();

/** Unit cube AABB vertex buffer (useful to create procedural raytracing geometry) */
UE_API FBufferRHIRef& GetUnitCubeAABBVertexBuffer();

/**
* Takes the requested buffer size and quantizes it to an appropriate size for the rest of the
* rendering pipeline. Currently ensures that sizes are multiples of 4 so that they can safely
* be halved in size several times.
*/
UE_API void QuantizeSceneBufferSize(const FIntPoint& InBufferSize, FIntPoint& OutBufferSize, const uint32 SuggestedDivisor = 0);

/**
* Checks if virtual texturing enabled and supported
*/
UE_API bool UseVirtualTexturing(const FStaticShaderPlatform InShaderPlatform);
UE_API bool UseVirtualTexturing(const ITargetPlatformSettings* InTargetPlatform);
UE_API bool UseVirtualTexturing(const FStaticShaderPlatform InShaderPlatform, const ITargetPlatformSettings* InTargetPlatform);

namespace MeshPaintVirtualTexture
{
	/** Returns per platform support of mesh paint virtual textures. */
	UE_API bool IsSupported(EShaderPlatform InShaderPlatform);
}

UE_API bool NaniteAtomicsSupported();
UE_API bool NaniteMeshShadersSupported(EShaderPlatform Platform);
/** True when r.Nanite.StripProgrammableClassicShadowsShaders is 1 for the platform and the platform supports virtual shadow maps. */
UE_API bool ShouldStripNaniteProgrammableClassicShadowsShaders(EShaderPlatform Platform);
UE_API bool NaniteSplineMeshesSupported();
UE_API bool NaniteSkinnedMeshesSupported();
UE_API bool NaniteTranslucencySupported();
UE_API bool NaniteAssembliesSupported();
UE_API bool NaniteVoxelsSupported();
UE_API bool NaniteCurvesSupported();

UE_API bool UseNaniteBindlessShading(EShaderPlatform Platform);
UE_API bool UseNaniteBindlessRasterization(EShaderPlatform Platform);

UE_API bool UseNaniteFastTileClear();
UE_API bool UseNaniteTessellation();

UE_API bool DoesPlatformSupportNanite(EShaderPlatform Platform, bool bCheckForProjectSetting = true);
UE_API bool DoesRuntimeSupportNanite(EShaderPlatform ShaderPlatform, bool bCheckForAtomicSupport, bool bCheckForProjectSetting);
UE_API bool DoesTargetPlatformSupportNanite(const ITargetPlatform* TargetPlatform);
UE_API bool DoesMaterialQualitySupportNanite(EShaderPlatform ShaderPlatform, int32 MaterialQualityLevel);

/** Returns true if any of the target platform's targeted shader formats uses the mobile renderer. */
UE_API bool DoesTargetPlatformUseMobileRenderer(const ITargetPlatform* TargetPlatform);
/** Returns true if any of the target platform's targeted shader formats uses the desktop renderer, or if it targets no shader format at all (e.g. server). */
UE_API bool DoesTargetPlatformUseDesktopRenderer(const ITargetPlatform* TargetPlatform);

/**
 * Returns true if Nanite rendering should be used for the given shader platform.
 */
UE_API bool UseNanite(EShaderPlatform ShaderPlatform, bool bCheckForAtomicSupport = true, bool bCheckForProjectSetting = true);

/**
* Returns true if Nanite Fallback Meshes are enabled for the given shader platform.
*/
UE_API bool AreNaniteFallbackMeshesEnabledForPlatform(const FStaticShaderPlatform Platform);

/**
* Returns true if classic (non-virtual) shadow map techniques are supported on the given shader platform.
*/
UE_API bool DoesPlatformSupportClassicShadowMaps(EShaderPlatform Platform);

/**
 * Returns true if Virtual Shadow Maps should be used for the given shader platform.
 * Note: Virtual Shadow Maps require Nanite support.
 */
UE_API bool UseVirtualShadowMaps(EShaderPlatform ShaderPlatform);

/**
 * Returns true if Virtual Shadow Maps should be used for the given shader platform.
 * Note: Virtual Shadow Maps require Nanite support.
 */
UE_API bool UseVirtualShadowMaps(EShaderPlatform ShaderPlatform, const FStaticFeatureLevel FeatureLevel);

/**
* Returns true if Virtual Shadow Mapsare supported for the given shader platform.
* Note: Virtual Shadow Maps require Nanite platform support.
*/
UE_API bool DoesPlatformSupportVirtualShadowMaps(EShaderPlatform Platform);

/**
* Returns true if non-Nanite virtual shadow maps are enabled by CVar r.Shadow.Virtual.NonNanite.ProjectEnabled
* and the runtime supports Nanite/virtual shadow maps.
*/
UE_API bool DoesPlatformSupportNonNaniteVirtualShadowMaps(EShaderPlatform ShaderPlatform);

/**
* Similar to DoesPlatformSupportNonNaniteVirtualShadowMaps, but checks if nanite and virtual shadow maps are enabled (at runtime).
*/
UE_API bool UseNonNaniteVirtualShadowMaps(EShaderPlatform ShaderPlatform, FStaticFeatureLevel FeatureLevel);

/** Returns if water should evaluate virtual shadow maps a second time for the water surface. This is for a platform so can be used at cook time. */
UE_API bool IsWaterVirtualShadowMapFilteringEnabled(const FStaticShaderPlatform Platform);

/*
 * Detect (at runtime) if the runtime supports heterogeneous volumes.
 */
UE_API bool DoesRuntimeSupportHeterogeneousVolumes(EShaderPlatform Platform);

/**
 * Returns true if Heterogeneous Volumes should be used for the given shader platform.
 */
UE_API bool DoesPlatformSupportHeterogeneousVolumes(EShaderPlatform Platform);

/**
 * Returns true if SparseVolumeTextures are supported on the given shader platform.
 */
UE_API bool DoesPlatformSupportSparseVolumeTextures(EShaderPlatform Platform);

/**
 * Returns true if SparseVolumeTextures are supported on the given shader platform and are enabled.
 */
UE_API bool UseSparseVolumeTextures(EShaderPlatform Platform);

/**
*	(Non-runtime) Checks if the depth prepass for single layer water is enabled. This also depends on virtual shadow maps to be supported on the platform.
*/
UE_API bool IsSingleLayerWaterDepthPrepassEnabled(const FStaticShaderPlatform Platform, FStaticFeatureLevel FeatureLevel);

/**
*	(Runtime) Whether platform uses translucent fallback for SLW rendering.
*/
UE_API bool IsUsingSingleLayerWaterFallback(FStaticShaderPlatform Platform);

/**
*	Checks if virtual texturing lightmap enabled and supported
*/
UE_API bool UseVirtualTextureLightmap(const FStaticShaderPlatform Platform, const ITargetPlatformSettings* TargetPlatform = nullptr);

/**
*	Checks if platform uses a Nanite landscape mesh
*/
UE_API bool UseNaniteLandscapeMesh(EShaderPlatform ShaderPlatform);

/**
 *  Checks if the non-pipeline shaders will not be compild and ones from FShaderPipeline used instead.
 */
UE_API bool ExcludeNonPipelinedShaderTypes(EShaderPlatform ShaderPlatform);

/**
 *  Returns true if Hair Complex Transmittance is enabled for all hair surfaces/pixels
 */
UE_API bool IsHairComplexTransmittanceEnabled(EShaderPlatform Platform);

/**
 *  Checks if shader pipelines is enable for a specific platform.
 */
UE_API bool UseShaderPipelines(EShaderPlatform ShaderPlatform);

/**
 *  Checks if shader pipelines should be compiled for a specific platform.
 */
UE_API bool ShouldCompileShaderPipelines(EShaderPlatform ShaderPlatform);

/** Which materials keep, in a shader platform's cooks, the shader permutations that only editors render (hit proxies, Nanite visualize...). */
enum class ECookedEditorShaderPermutations : uint8
{
	/** No material. */
	None,
	/** Only the special engine materials, which the others fall back to. */
	FallbackMaterialsOnly,
	/** Every material that uses them. */
	AllMaterials,
};

/** Depends on r.Shaders.CookEditorPermutations for the given shader platform. */
UE_API ECookedEditorShaderPermutations GetCookedEditorShaderPermutations(EShaderPlatform ShaderPlatform);

/**
 *  Checks if we can strip unused interpolators for a specific platform.
 */
UE_API bool UseRemoveUnsedInterpolators(EShaderPlatform ShaderPlatform);

/**
 *   Checks if the platform can refuse the skin cache at runtime, so that inline skinning must stay available as a fallback.
 */
UE_API bool DoesSkinCacheRequireInlineFallback(EShaderPlatform Platform);

/**
 *   Checks if inline skinning shaders are enabled for the platform (via r.SkinCache.CompileShaders)
 */
UE_API bool AreInlineSkinningShadersEnabled(EShaderPlatform Platform);

/**
 *   Checks if skin cache shaders are enabled for the platform (via r.SkinCache.CompileShaders)
 */
UE_API bool AreSkinCacheShadersEnabled(EShaderPlatform Platform);

/**
 * Checks if skin cache shaders are allowed for the platform (via r.SkinCache.Allow)
 */
UE_API bool IsGPUSkinCacheAllowed(EShaderPlatform Platform);

/**
 * Can the skin cache be used (ie shaders added, etc)
 */
UE_API bool IsGPUSkinCacheAvailable(EShaderPlatform Platform);

enum class ESkinningCacheMode : uint8
{
	Disabled,
	Allowed,
	Required,
};

namespace UE::SkinningCache
{
	/** The platform can run the skinning cache (ES3.1 and up, except OpenGL). */
	UE_API bool IsSupported(EShaderPlatform Platform);

	/**
	 * The platform's skinning cache mode, which follows the GPU skin cache settings: Disabled where the cache is not supported
	 * or the GPU skin cache is not available (r.SkinCache.CompileShaders=0, r.SkinCache.Allow=0), Required where inline skinning
	 * shaders are not compiled (r.SkinCache.CompileShaders=2), else Allowed.
	 */
	UE_API ESkinningCacheMode GetMode(EShaderPlatform Platform);

	/** The platform's skinning cache mode is not Disabled. */
	UE_API bool IsEnabled(EShaderPlatform Platform);

	/** The skinning cache is enabled and can recompute tangents on the platform. */
	UE_API bool IsRecomputeTangentsAvailable(EShaderPlatform Platform);

	/** The most elements the skinning cache's typed buffer views can address on this device. */
	UE_API uint64 GetMaxTypedViewElements();

	/** The alignment in bytes of the start of the skinning cache's typed views of Format into a larger buffer; a multiple of the element size. */
	UE_API uint64 GetTypedSubViewAlignmentBytes(EPixelFormat Format);

	/**
	 * [After RHI init] The byte alignment of skinning cache entries and pose halves: a power of two and a multiple of SKINNING_CACHE_ENTRY_ALIGNMENT_BYTES,
	 * raised where ray tracing is allowed to this device's typed view alignment of the pose formats, so typed views can start at any pose half.
	 * Fixed for the process.
	 */
	UE_API uint32 GetEntryAlignmentBytes();

	/**
	 * The bytes of one pose of NumVertices; its vertices are padded so that, from an offset that is a multiple of EntryAlignmentBytes (a power of two of
	 * at least 4), both poses of an entry and their tangents start on multiples of EntryAlignmentBytes.
	 */
	UE_API uint64 GetNumPoseBytes(uint64 NumVertices, bool bHasHighPrecisionTangents, uint32 EntryAlignmentBytes);

	/** [After RHI init] The bytes of one pose of NumVertices at GetEntryAlignmentBytes, for a pose of at most SKINNING_CACHE_MAX_NUM_POSE_BYTES. */
	UE_API uint32 GetNumPoseBytes(uint32 NumVertices, bool bHasHighPrecisionTangents);

	/**
	 * [After RHI init] Whether this device's compute shaders bind NumStorageBuffers storage (raw or structured) buffers; some ES3.1 devices bind
	 * fewer than the skin pass (SKINNING_CACHE_SKIN_NUM_STORAGE_BUFFERS, SKINNING_CACHE_CLOTH_SKIN_NUM_STORAGE_BUFFERS with cloth).
	 * A device fact: never part of the platform's shader decisions (GetMode).
	 */
	UE_API bool HasDeviceStorageBuffers(int32 NumStorageBuffers);
}

/**
 * Checks if mesh deformers can be used for a specific platform.
 */
UE_API bool AreMeshDeformersAvailable(EShaderPlatform Platform);

/**
 * Does the platform support GPUSkinPassthrough permutations.
 * This knowledge can be used to indicate if we need to create SRV for index/vertex buffers.
 */
UE_API bool IsGPUSkinPassThroughSupported(EShaderPlatform Platform);

/**
 * Returns true if we need to create SRVs for all index/vertex buffers.
 * This has a memory overhead for the RHI objects so we only return true if the platform or project settings require this.
 */
UE_API bool AreBufferSRVsAlwaysCreatedByDefault(EShaderPlatform ShaderPlatform);

/*
 * Detect (at runtime) if the runtime supports rendering one-pass point light shadows (i.e., cube maps)
 */
UE_API bool DoesRuntimeSupportOnePassPointLightShadows(EShaderPlatform Platform);

/** Detect (at runtime) if the runtime supports rendering point light shadow maps, in one pass or face by face */
UE_API bool DoesRuntimeSupportPointLightShadows(EShaderPlatform Platform);

/**
 * Read-only switch to check if translucency per object shadows are enabled.
 */
UE_API bool AllowTranslucencyPerObjectShadows(const FStaticShaderPlatform Platform);

/**
* Read-only switch to check if compiling explicit 128BitRT BasePass Pixel Shaders is allowed
* They are infrequently necessary, and can save 50k shaders / 15 MiB / platform on large projects
* Check bRequiresExplicit128bitRT in a platform's DataDrivenPlatformInfo.ini to see if that platform requires explicit 128Bit shaders
*/
UE_API bool Allow128BitBasePassPSCompilation(const FStaticShaderPlatform Platform);

/**Note, this should only be used when a platform requires special shader compilation for 32 bit pixel format render targets.
Does not replace pixel format associations across the board**/

UE_API bool PlatformRequires128bitRT(EPixelFormat PixelFormat);

UE_API bool IsRayTracingEnabledForProject(EShaderPlatform ShaderPlatform);
UE_API bool ShouldCompileRayTracingShadersForProject(EShaderPlatform ShaderPlatform, bool bSupportsSimplifiedMaterial = false);
UE_API bool ShouldCompileRayTracingCallableShadersForProject(EShaderPlatform ShaderPlatform);

// Whether ShaderPlatform uses the SimplifiedMaterial ray tracing mode, which selects the ray tracing material payload layout and the
// material features compiled into the hit shaders. Always false when no ray tracing pipeline shaders are compiled for ShaderPlatform.
UE_API bool IsRayTracingSimplifiedMaterialPlatform(EShaderPlatform ShaderPlatform);

#if WITH_EDITOR
// Applies a changed r.RayTracing.SimplifiedMaterialOverride to GMaxRHIShaderPlatform. The override is ignored by commandlets, so a cook
// running in the editor process compiles for the cooked platform's RayTracingMode. Returns true when its ray tracing mode changed, with
// rendering flushed; the caller then has to recompile every ray tracing shader before rendering again, as the material payload changed with it.
UE_API bool ApplyRayTracingSimplifiedMaterialOverride();
#endif

// Returns `true` when running on RT-capable machine, RT support is enabled for the project and by game graphics options and RT is enabled with r.Raytracing.Enable
// This function may only be called at runtime, never during cooking.
extern UE_API bool IsRayTracingEnabled();

// Returns 'true' when running on RT-capable machine, RT support is enabled for the project and by game graphics options and ShaderPlatform supports RT and RT is enabled with r.Raytracing.Enable
// This function may only be called at runtime, never during cooking.
UE_API bool IsRayTracingEnabled(EShaderPlatform ShaderPlatform);

// Whether ray tracing shaders (RayGen/hit/miss) can be used at runtime for ShaderPlatform.
// This function may only be called at runtime, never during cooking.
UE_API bool CanUseRayTracingShaders(EShaderPlatform ShaderPlatform, bool bSupportsSimplifiedMaterial = false);

// Whether inline ray tracing can be used at runtime for ShaderPlatform.
// This function may only be called at runtime, never during cooking.
UE_API bool CanUseInlineRayTracing(EShaderPlatform ShaderPlatform);

// Returns 'true' when running on RT-capable machine, RT support is enabled for the project and by game graphics options
// This function may only be called at runtime, never during cooking.
extern UE_API bool IsRayTracingAllowed();

// Compile-time counterpart of AreOpacityMicromapsEnabled(): whether the shader platform supports opacity micromaps and the project enables them.
// Safe to call while cooking.
extern UE_API bool AreOpacityMicromapsEnabledForProject(EShaderPlatform ShaderPlatform);

// Returns 'true' when opacity micromaps may be built and referenced by ray tracing pipelines.
// Requires device support and AreOpacityMicromapsEnabledForProject(GMaxRHIShaderPlatform).
// This function may only be called at runtime, never during cooking.
extern UE_API bool AreOpacityMicromapsEnabled();

// Returns the ray tracing mode if ray tracing is allowed.
// This function may only be called at runtime, never during cooking.
extern UE_API ERayTracingMode GetRayTracingMode();

// Returns 'true' when using TLAS references to determine ray tracing geometry residency
// In which case the runtime should track which ray tracing geometries are referenced in the TLAS
UE_API bool IsRayTracingUsingReferenceBasedResidency();

UE_DEPRECATED(5.9, "Ray tracing on-demand is always supported. Remove the call (it always returns true).")
inline bool IsRayTracingEnableOnDemandSupported()
{
	return true;
}

UE_API bool ShouldGenerateRayTracingProxiesByDefault();

// Returns 'true' when static lighting is enabled for the project
UE_API bool IsStaticLightingAllowed();

// Returns 'true' when first person primitives are tagged in the GBuffer.
UE_API bool HasFirstPersonGBufferBit(EShaderPlatform ShaderPlatform);

UE_API bool DoesProjectSupportLumenGI(EShaderPlatform Platform);

UE_API bool DoesProjectSupportAVBOIT(EShaderPlatform Platform);

extern UE_API bool DoesPlatformSupportLumenGI(EShaderPlatform Platform, bool bSkipProjectCheck = false);
extern UE_API bool DoesProjectSupportLumenRayTracedTranslucentRefraction();

UE_API bool ShouldCompileMegaLightsShaders(EShaderPlatform ShaderPlatform);

UE_API bool DoesProjectSupportExpFogMatchesVolumetricFog();

/** Whether or not the platform supports the scene spline texture for spline meshes */
UE_API bool UseSplineMeshSceneResources(const FStaticShaderPlatform Platform);

UE_API bool RenderRectLightsAsSpotLights(const FStaticFeatureLevel FeatureLevel);

UE_API bool IsBacklitEnabledForAllHairMaterials();

namespace Substrate
{
	UE_API bool IsSubstrateEnabled();
	UE_API bool IsSubstrateBlendableGBufferEnabled(EShaderPlatform InPlatform);
	UE_API bool IsStochasticLightingEnabled(EShaderPlatform InPlatform);
	UE_API bool IsRoughDiffuseEnabled();
	UE_API bool IsRoughDiffuseEnabled(EShaderPlatform InPlatform);
	UE_API bool IsGlintEnabled(EShaderPlatform InPlatform);
	UE_API uint32 GlintLUTIndex();
	UE_API float GlintLevelBias();
	UE_API float GlintLevelMin();
	UE_API bool IsToonProfileEnabled();
	UE_API bool IsSpecularProfileEnabled();
	UE_API bool IsSpecularProfileEnabled(EShaderPlatform InPlatform);
	UE_API bool IsDBufferPassEnabled(EShaderPlatform InPlatform);
	UE_API bool IsOpaqueRoughRefractionEnabled(EShaderPlatform InPlatform);
	UE_API bool IsAdvancedVisualizationEnabled(EShaderPlatform InPlatform);
	UE_API bool IsMaterialLayeringSupportEnabled();

	// True when anisotropy is enabled for legacy shading models for any Substrate GBuffer Formats.
	UE_API bool IsAnisotropyEnabledForAllLegacyShadingModels(EShaderPlatform InPlatform);
	// True when legacy shading models write anisotropy data through UAV during the base pass when using the blendable GBuffer and only for materials using Substrate nodes.
	UE_API bool IsBlendableGBufferAnisotropyUAVEnabled(EShaderPlatform InPlatform);

	UE_API bool IsHiddenMaterialAssetConversionEnabled();

	UE_API bool AreLightingPassesTiled();
	UE_API bool UseTileSize16();

	UE_API uint32 GetRayTracingMaterialPayloadSizeInBytes(bool bFullySimplifiedMaterial);

	UE_API uint32 GetBytePerPixel(EShaderPlatform InPlatform);

	inline const uint8 IgnoreMaterialQualityLevelsForClosurePerPixel = 255;
	UE_API uint32 GetClosurePerPixel(EShaderPlatform InPlatform, uint8 InMaterialQualityLevel);

	UE_API uint32 GetNormalQuality();

	UE_API uint32 GetShadingQuality();
	UE_API uint32 GetShadingQuality(EShaderPlatform InPlatform);
}

// Light function atlas settings
UE_API int32 GetLightFunctionAtlasFormat();
// Light function atlas project settings triggering shader compilation
UE_API bool GetSingleLayerWaterUsesLightFunctionAtlas();
UE_API bool GetTranslucentUsesLightFunctionAtlas();
UE_API bool GetTranslucentUsesLightRectLights();
UE_API bool GetTranslucentUsesLightIESProfiles();
UE_API bool GetTranslucentUsesShadowedLocalLights();
UE_API bool GetTranslucentUsesShadowBlurRadius(FStaticShaderPlatform Platform);

UE_API bool GetHairStrandsUsesTriangleStrips();
UE_API uint32 GetHairStrandsLODMode();

// Helper function to calculate Z params for froxel grids
// Used in shaders with ComputeDepthFromZSlice(...)
inline FVector CalculateGridZParams(float NearPlane, float FarPlane, float DepthDistributionScale, int32 GridSizeZ)
{
	// S = distribution scale
	// B, O are solved for given the z distances of the first+last slice, and the # of slices.
	//
	// slice = log2(z*B + O) * S

	// Don't spend lots of resolution right in front of the near plane
	double NearOffset = .095 * 100;
	// Space out the slices so they aren't all clustered at the near plane
	double S = DepthDistributionScale;

	double N = NearPlane + NearOffset;
	double F = FarPlane;

	double O = (F - N * FMath::Exp2(GridSizeZ / S)) / (F - N);
	double B = (1 - O) / N;

	return FVector(B, O, S);
}

// LuminanceMax is the amount of light that will cause the sensor to saturate at EV100.
//  See also https://en.wikipedia.org/wiki/Film_speed and https://en.wikipedia.org/wiki/Exposure_value for more info.
inline float EV100ToLuminance(float LuminanceMax, float EV100)
{
	return LuminanceMax * FMath::Pow(2.0f, EV100);
}

inline float EV100ToLuminance(float EV100)
{
	// LuminanceMax set to 1 for lighting to be unitless (1.0cd/m^2 becomes 1.0 at EV100)
	return EV100ToLuminance(1.0f, EV100);
}

inline float EV100ToLog2(float LuminanceMax, float EV100)
{
	return EV100 + FMath::Log2(LuminanceMax);
}

inline float LuminanceToEV100(float LuminanceMax, float Luminance)
{
	return FMath::Log2(Luminance / LuminanceMax);
}

inline float LuminanceToEV100(float Luminance)
{
	// LuminanceMax set to 1 for lighting to be unitless (1.0cd/m^2 becomes 1.0 at EV100)
	return FMath::Log2(Luminance);
}

inline float Log2ToEV100(float LuminanceMax, float Log2)
{
	return Log2 - FMath::Log2(LuminanceMax);
}

// Whether or not VRS is supported via r.VRS.Support and the current platform's DDPI
UE_API bool HardwareVariableRateShadingSupportedByPlatform(EShaderPlatform ShaderPlatform);

/**
 * Returns true if the renderer should use parallel tasks
 */
UE_API bool ShouldUseParallelRendererTasks();

#undef UE_API
