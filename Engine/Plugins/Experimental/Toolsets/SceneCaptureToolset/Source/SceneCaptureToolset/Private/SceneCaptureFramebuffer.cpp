// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SceneCaptureFramebuffer.h"

#include "GenericPlatform/GenericPlatformMisc.h"
#include "HDRHelper.h"
#include "ImageCore.h"

namespace UE::SceneCaptureToolset
{
	bool IsSupportedHDRFramebufferFormat(EDisplayOutputFormat OutputFormat)
	{
		switch (OutputFormat)
		{
		case EDisplayOutputFormat::HDR_ST2084:
		case EDisplayOutputFormat::HDR_ACES_2000nit_ST2084_DEPRECATED:
		case EDisplayOutputFormat::HDR_scRGB:
		case EDisplayOutputFormat::HDR_ACES_2000nit_ScRGB_DEPRECATED:
			return true;
		default:
			return false;
		}
	}

	bool ConvertHDRFramebufferToSDR(
		TArray<FLinearColor>& Pixels,
		FIntPoint Dimensions,
		EDisplayOutputFormat OutputFormat,
		TArray<FColor>& OutPixels)
	{
		OutPixels.Reset();
		if (!IsSupportedHDRFramebufferFormat(OutputFormat) || Dimensions.X <= 0 || Dimensions.Y <= 0
			|| static_cast<int64>(Dimensions.X) * Dimensions.Y != Pixels.Num())
		{
			return false;
		}

		// Matches GameViewportClient's HDR screenshot decoding; scRGB input is already linear sRGB.
		ConvertPixelDataToSCRGB(Pixels, OutputFormat);
		OutPixels.SetNumUninitialized(Pixels.Num());
		FImageCore::CopyImage(
			FImageView(Pixels.GetData(), Dimensions.X, Dimensions.Y),
			FImageView(OutPixels.GetData(), Dimensions.X, Dimensions.Y, EGammaSpace::sRGB));
		return true;
	}

	TValueOrError<TArray<FColor>, FString> ConvertFramebufferToSDR(const FImage& Framebuffer, const bool bHDR, const EDisplayOutputFormat OutputFormat)
	{
		const FIntPoint Dimensions(Framebuffer.SizeX, Framebuffer.SizeY);
		if (Dimensions.X <= 0 || Dimensions.Y <= 0)
		{
			return MakeError(FString(TEXT("the framebuffer has no pixels")));
		}
		FImage Converted;
		if (bHDR)
		{
			Framebuffer.CopyTo(Converted, ERawImageFormat::RGBA32F, EGammaSpace::Linear);
			const TArrayView64<FLinearColor> View = Converted.AsRGBA32F();
			TArray<FLinearColor> HDRPixels(View.GetData(), static_cast<int32>(View.Num()));
			TArray<FColor> OutPixels;
			if (!ConvertHDRFramebufferToSDR(HDRPixels, Dimensions, OutputFormat, OutPixels))
			{
				return MakeError(FString(TEXT("the HDR framebuffer could not be decoded")));
			}
			return MakeValue(MoveTemp(OutPixels));
		}
		const FImage* Source = &Framebuffer;
		if (Framebuffer.Format != ERawImageFormat::BGRA8)
		{
			// A half-float framebuffer holds linear values, as FRenderTarget::ReadPixels treats it. Other formats hold the values they display.
			Framebuffer.CopyTo(Converted, ERawImageFormat::BGRA8,
				Framebuffer.Format == ERawImageFormat::RGBA16F ? EGammaSpace::sRGB : EGammaSpace::Linear);
			Source = &Converted;
		}
		const TArrayView64<const FColor> View = Source->AsBGRA8();
		return MakeValue(TArray<FColor>(View.GetData(), static_cast<int32>(View.Num())));
	}

	bool ScaleDownToFit(TArray<FColor>& InOutPixels, FIntPoint& InOutSize, const int32 MaxEdge)
	{
		const int32 LongestEdge = FMath::Max(InOutSize.X, InOutSize.Y);
		if (LongestEdge <= MaxEdge)
		{
			return false;
		}
		const double Scale = static_cast<double>(MaxEdge) / LongestEdge;
		const FIntPoint ScaledSize(
			FMath::Max(1, FMath::RoundToInt32(InOutSize.X * Scale)),
			FMath::Max(1, FMath::RoundToInt32(InOutSize.Y * Scale)));
		TArray<FColor> ScaledPixels;
		ScaledPixels.SetNumUninitialized(ScaledSize.X * ScaledSize.Y);
		FImageCore::ResizeImage(
			FImageView(InOutPixels.GetData(), InOutSize.X, InOutSize.Y),
			FImageView(ScaledPixels.GetData(), ScaledSize.X, ScaledSize.Y));
		InOutPixels = MoveTemp(ScaledPixels);
		InOutSize = ScaledSize;
		return true;
	}
}
