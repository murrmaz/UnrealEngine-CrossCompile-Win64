// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ColorManagement/ColorSpace.h"
#include "Containers/ContainersFwd.h"
#include "GenericPlatform/GenericPlatformMisc.h"
#include "Math/IntRect.h"
#include "Math/MathFwd.h"
#include "Misc/CoreMiscDefines.h"
#include "Templates/RefCounting.h"
#include "HAL/Platform.h"
#include "RenderGraphFwd.h"
#include "MultiGPU.h"
#include "RHIDefinitions.h"
#include "RHIFwd.h"
#include "RHITypes.h"

#define UE_API RENDERCORE_API

class FFloat16Color;
struct FColor;
struct FLinearColor;

class FRDGBuilder;

/**
 * A render target.
 */
class FRenderTarget
{
public:

	/**
	 * Default constructor
	 */
	UE_API FRenderTarget();

	/**
	 * Destructor
	 */
	UE_API virtual ~FRenderTarget();

	/**
	* Accessor for the surface RHI when setting this render target
	* @return render target surface RHI resource
	*/
	UE_API virtual const FTextureRHIRef& GetRenderTargetTexture() const;
	UE_API virtual FUnorderedAccessViewRHIRef GetRenderTargetUAV() const;

	/**
	 * Returns a valid RDG texture for this render target.
	 */
	UE_API virtual FRDGTextureRef GetRenderTargetTexture(FRDGBuilder& GraphBuilder) const;

	/**
	* Accessor for the surface RHI to use when reading the reading target (may differ from GetRenderTargetTexture() for some implementations like cubemaps)
	* @return surface RHI resource
	*/
	UE_API virtual const FTextureRHIRef& GetShaderResourceTexture() const;

	// Properties.
	virtual FIntPoint GetSizeXY() const = 0;

	/**
	* @return display gamma expected for rendering to this render target
	*/
	UE_API virtual float GetDisplayGamma() const;

	// Default gamma (GetDisplayGamma returns this if not overridden): the value the application points to, else 2.2
	static UE_API float GetDefaultDisplayGamma();
	static UE_API void SetDefaultDisplayGammaSource(const float* InDisplayGamma);

	virtual EDisplayColorGamut GetDisplayColorGamut() const { return EDisplayColorGamut::sRGB_D65; }
	virtual EDisplayOutputFormat GetDisplayOutputFormat() const { return EDisplayOutputFormat::SDR_sRGB; }
	virtual bool GetSceneHDREnabled() const { return false; }
	virtual float GetMinimumLuminanceInNits() const { return 0.f; }
	virtual float GetMaximumLuminanceInNits() const { return 100.f; }
	virtual float GetMaximumFullFrameLuminanceInNits() const { return 100.f; }
	virtual float GetHDRPaperWhiteInNits() const { return 203.f; }
	UE_API virtual const UE::Color::FColorSpace& GetLimitingColorSpace() const;

	/**
	* Handles freezing/unfreezing of rendering
	*/
	virtual void ProcessToggleFreezeCommand() {};

	/**
	 * Returns if there is a command to toggle freezerendering
	 */
	virtual bool HasToggleFreezeCommand() { return false; };

	/**
	* Reads the render target's displayed pixels into a preallocated color buffer.
	* @param OutImageData - RGBA8 values will be stored in this buffer
	* @param InFlags - Additional information about how to to read the surface data (cube face, slice index, etc.)
	* @param InSrcRect - Rect in texels of the selected mip; an unspecified rect uses GetSizeXY().
	* @return True if the read succeeded; otherwise false with empty OutImageData when the rect
	* does not fit the texture at read time, such as a minimized window back buffer.
	*
	* This will convert whatever the pixel format is to FColor
	* Prefer using FImageUtils::GetRenderTargetImage rather than calling this directly.
	*
	* The default value for InFlags specifies RCM_UNorm which will cause values to be scaled into [0,1] ; use RCM_MinMax to retrieve values without change.
	*
	* If the RenderTarget surface is float linear, it will converted to SRGB FColor, if InFlags.bLinearToGamma is set (which is on by default).
	* If the RenderTarget surface is U8, then the SRGB/not state is unchanged, the U8 values are retrieved unchanged in either Linear or SRGB.
	* Gamma is handled correctly automatically by FImageUtils::GetRenderTargetImage
	*/
	UE_API virtual bool ReadPixels(TArray<FColor>& OutImageData, FReadSurfaceDataFlags InFlags = FReadSurfaceDataFlags(RCM_UNorm, CubeFace_MAX), FIntRect InSrcRect = FIntRect(0, 0, 0, 0));

	/**
	* Reads the render target's displayed pixels into a preallocated color buffer.
	* @param OutImageBytes - RGBA8 values will be stored in this buffer.  Buffer must be preallocated with the correct size!
	* @param InFlags - Additional information about how to to read the surface data (cube face, slice index, etc.)
	* @param InSrcRect - Rect in texels of the selected mip; an unspecified rect uses GetSizeXY().
	* @return True if the read succeeded; otherwise false with unchanged OutImageBytes when the rect
	* does not fit the texture at read time.
	*
	* Ptr variant of this API just does an extra memcpy; prefer the TArray variant.
	* Prefer using FImageUtils::GetRenderTargetImage rather than calling this directly.
	*/
	UE_API bool ReadPixelsPtr(FColor* OutImageBytes, FReadSurfaceDataFlags InFlags = FReadSurfaceDataFlags(RCM_UNorm, CubeFace_MAX), FIntRect InSrcRect = FIntRect(0, 0, 0, 0));

	/**
	 * Reads the render target's displayed pixels into the given color buffer.
	 * @param OutImageData - RGBA16F values will be stored in this buffer
	 * @param CubeFace - optional cube face for when reading from a cube render target
	 * @return True if the read succeeded.
	 */
	UE_DEPRECATED(5.4, "Use the other ReadFloat16Pixels variant (ECubeFace can be set in FReadSurfaceDataFlags)")
	UE_API bool ReadFloat16Pixels(TArray<FFloat16Color>& OutImageData, ECubeFace CubeFace);

	/**
	 * Reads the render target's displayed pixels into the given color buffer.
	 * @param OutImageData - RGBA16F values will be stored in this buffer
	 * @param InFlags - Additional information about how to to read the surface data (cube face, slice index, etc.)
	 * @param InSrcRect - Rect in texels of the selected mip; an unspecified rect uses GetSizeXY().
	 * @return True if the read succeeded; otherwise false with empty OutImageData when the rect
	 * does not fit the texture at read time, such as a minimized window back buffer.
	 *
	 * The default value for InFlags specifies RCM_UNorm which will cause values to be scaled into [0,1] ; use RCM_MinMax to retrieve values without change.
	 *
	 * Unlike other RenderTarget Read functions, this only works if surface is PF_FloatRGBA exactly ; it does not convert.
	 * Prefer using FImageUtils::GetRenderTargetImage rather than calling this directly.
	 */
	UE_API virtual bool ReadFloat16Pixels(TArray<FFloat16Color>& OutImageData, FReadSurfaceDataFlags InFlags = FReadSurfaceDataFlags(RCM_UNorm, CubeFace_MAX), FIntRect InSrcRect = FIntRect(0, 0, 0, 0));

	/**
	 * Reads the render target's displayed pixels into the given color buffer.
	 * @param OutImageData - Linear color array to store the value
	 * @param InFlags - Additional information about how to to read the surface data (cube face, slice index, etc.)
	 * @param InSrcRect - Rect in texels of the selected mip; an unspecified rect uses GetSizeXY().
	 * @return True if the read succeeded; otherwise false with empty OutImageData when the rect
	 * does not fit the texture at read time, such as a minimized window back buffer.
	 *
	 * The default value for InFlags specifies RCM_UNorm which will cause values to be scaled into [0,1] ; use RCM_MinMax to retrieve values without change.
	 *
	 * This will convert whatever the pixel format is to FLinearColor (if supported).
	 * Prefer using FImageUtils::GetRenderTargetImage rather than calling this directly.
	 */
	UE_API virtual bool ReadLinearColorPixels(TArray<FLinearColor>& OutImageData, FReadSurfaceDataFlags InFlags = FReadSurfaceDataFlags(RCM_MinMax, CubeFace_MAX), FIntRect InSrcRect = FIntRect(0, 0, 0, 0));

	/**
	 * Reads the render target's displayed pixels into the given color buffer.
	 * @param OutImageBytes - Linear color array will be stored in this buffer.  Buffer must be preallocated with the correct size!
	 * @param InFlags - Additional information about how to to read the surface data (cube face, slice index, etc.)
	 * @param InSrcRect - Rect in texels of the selected mip; an unspecified rect uses GetSizeXY().
	 * @return True if the read succeeded; otherwise false with unchanged OutImageBytes when the rect
	 * does not fit the texture at read time.
	 *
	 * Ptr variant of this API just does an extra memcpy; prefer the TArray variant.
	 * Prefer using FImageUtils::GetRenderTargetImage rather than calling this directly.
	 */
	UE_API bool ReadLinearColorPixelsPtr(FLinearColor* OutImageBytes, FReadSurfaceDataFlags InFlags = FReadSurfaceDataFlags(RCM_MinMax, CubeFace_MAX), FIntRect InSrcRect = FIntRect(0, 0, 0, 0));

	/**
	 * Returns the GPU nodes on which to render this render target.
	 **/
	virtual FRHIGPUMask GetGPUMask(FRHICommandListImmediate& RHICmdList) const { return FRHIGPUMask::GPU0(); }

protected:

	FTextureRHIRef RenderTargetTextureRHI;
};

#undef UE_API
