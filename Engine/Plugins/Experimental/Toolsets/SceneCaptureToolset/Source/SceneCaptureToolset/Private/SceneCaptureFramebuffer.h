// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "Math/Color.h"
#include "Math/IntPoint.h"
#include "Templates/ValueOrError.h"

struct FImage;
enum class EDisplayOutputFormat;

namespace UE::SceneCaptureToolset
{
	bool IsSupportedHDRFramebufferFormat(EDisplayOutputFormat OutputFormat);

	/**
	 * Any thread. A read-back framebuffer as 8-bit pixels: an HDR one converted to sRGB as ConvertHDRFramebufferToSDR does.
	 * The error says why it could not: Framebuffer has no pixels, or its HDR conversion failed.
	 */
	TValueOrError<TArray<FColor>, FString> ConvertFramebufferToSDR(const FImage& Framebuffer, bool bHDR, EDisplayOutputFormat OutputFormat);

	/**
	 * Any thread. Scales 8-bit pixels down, keeping their aspect ratio, until the longest edge is at most MaxEdge.
	 * Returns whether it scaled; pixels that already fit are left as they are.
	 */
	bool ScaleDownToFit(TArray<FColor>& InOutPixels, FIntPoint& InOutSize, int32 MaxEdge);

	/** Decodes using the engine screenshot path, then quantizes to sRGB8. Out-of-range channels are clipped. */
	bool ConvertHDRFramebufferToSDR(
		TArray<FLinearColor>& Pixels,
		FIntPoint Dimensions,
		EDisplayOutputFormat OutputFormat,
		TArray<FColor>& OutPixels);
}
