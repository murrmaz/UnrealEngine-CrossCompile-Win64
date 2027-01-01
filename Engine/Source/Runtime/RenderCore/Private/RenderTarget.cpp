// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RenderTarget.h"
#include "HAL/PlatformTime.h"
#include "Math/Float16Color.h"
#include "RenderCore.h"
#include "RenderGraphUtils.h"
#include "RenderingThread.h"
#include "RHICommandList.h"
#include "RHIResources.h"
#include <atomic>

static std::atomic<const float*> GDefaultDisplayGammaSource = nullptr;

static bool IsReadRectInsideTexture(const FRHITexture* Texture, const FIntRect& Rect, const FReadSurfaceDataFlags& Flags)
{
	const uint32 MipIndex = Flags.GetMip();
	const bool bHasMip = Texture && MipIndex < Texture->GetNumMips();
	const int32 Width = bHasMip ? FMath::Max(Texture->GetSizeX() >> MipIndex, 1u) : 0;
	const int32 Height = bHasMip ? FMath::Max(Texture->GetSizeY() >> MipIndex, 1u) : 0;
	if (bHasMip && Rect.Min.X >= 0 && Rect.Min.Y >= 0 && Rect.Min.X < Rect.Max.X && Rect.Min.Y < Rect.Max.Y && Rect.Max.X <= Width && Rect.Max.Y <= Height)
	{
		return true;
	}

	// A minimized window can retain its viewport size after its back buffer shrinks.
	static double NextWarningTime = 0.0;
	const double CurrentTime = FPlatformTime::Seconds();
	if (CurrentTime >= NextWarningTime)
	{
		NextWarningTime = CurrentTime + 5.0;
		UE_LOGF(LogRendererCore, Warning, "Skipping pixel read for texture '%ls', mip %u (%dx%d): rect (%d,%d)-(%d,%d) does not fit", Texture ? *Texture->GetName().ToString() : TEXT("None"), MipIndex, Width, Height, Rect.Min.X, Rect.Min.Y, Rect.Max.X, Rect.Max.Y);
	}
	return false;
}

bool FRenderTarget::ReadPixels(TArray< FColor >& OutImageData, FReadSurfaceDataFlags InFlags, FIntRect InSrcRect)
{
	if(InSrcRect == FIntRect(0, 0, 0, 0))
	{
		InSrcRect = FIntRect(0, 0, GetSizeXY().X, GetSizeXY().Y);
	}

	OutImageData.Reset();

	// Read the render target surface data back.	
	ENQUEUE_RENDER_COMMAND(ReadSurfaceCommand)(
		[RenderTarget_RT = this, SrcRect_RT = InSrcRect, OutData_RT = &OutImageData, Flags_RT = InFlags](FRHICommandListImmediate& RHICmdList)
		{
			FRHITexture* Texture = RenderTarget_RT->GetShaderResourceTexture();
			if (!Texture)
			{
				// No target (e.g. NullRHI viewport), OutImageData stays empty and ReadPixels returns false
				return;
			}
			if (!IsReadRectInsideTexture(Texture, SrcRect_RT, Flags_RT))
			{
				return;
			}

			// Viewport screenshots read the target before EnqueueEndRenderFrame, while it is still a render target, so the previous state is not known here.
			RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::Unknown, ERHIAccess::CopySrc));
			RHICmdList.ReadSurfaceData(Texture, SrcRect_RT, *OutData_RT, Flags_RT);
			RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, ERHIAccess::SRVMask));
		});
	FlushRenderingCommands();

	return OutImageData.Num() > 0;
}

bool FRenderTarget::ReadPixelsPtr(FColor* OutImageBytes, FReadSurfaceDataFlags InFlags, FIntRect InSrcRect)
{
	TArray<FColor> SurfaceData;

	bool bResult = ReadPixels( SurfaceData, InFlags, InSrcRect);
	if( bResult )
	{
		FMemory::Memcpy( OutImageBytes, &SurfaceData[ 0 ], SurfaceData.Num() * sizeof(FColor) );
	}

	return bResult;
}

PRAGMA_DISABLE_DEPRECATION_WARNINGS
bool FRenderTarget::ReadFloat16Pixels(TArray<FFloat16Color>& OutImageData, ECubeFace CubeFace)
{
	return ReadFloat16Pixels(OutImageData, FReadSurfaceDataFlags(RCM_UNorm, CubeFace));
}
PRAGMA_ENABLE_DEPRECATION_WARNINGS

bool FRenderTarget::ReadFloat16Pixels(TArray<FFloat16Color>& OutImageData, FReadSurfaceDataFlags InFlags, FIntRect InSrcRect)
{
	// if the RenderTarget is not EXACTLY PF_FloatRGBA , this will check down in the RHI
	// (eg. PF_FloatRGB will fail)
	// this check is correct, but you can't use GetShaderResourceTexture() except from render thread (could be a race)
	//check( GetShaderResourceTexture()->GetDesc().Format == PF_FloatRGBA );

	if (InSrcRect == FIntRect(0, 0, 0, 0))
	{
		InSrcRect = FIntRect(0, 0, GetSizeXY().X, GetSizeXY().Y);
	}

	OutImageData.Reset();

	// Read the render target surface data back.	
	ENQUEUE_RENDER_COMMAND(ReadSurfaceFloatCommand)(
		[RenderTarget_RT = this, SrcRect_RT = InSrcRect, OutData_RT = &OutImageData, Flags_RT = InFlags](FRHICommandListImmediate& RHICmdList)
	{
		FRHITexture* Texture = RenderTarget_RT->GetShaderResourceTexture();
		if (!IsReadRectInsideTexture(Texture, SrcRect_RT, Flags_RT))
		{
			return;
		}
		RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::SRVMask, ERHIAccess::CopySrc));
		RHICmdList.ReadSurfaceFloatData(Texture, SrcRect_RT, *OutData_RT, Flags_RT);
		RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, ERHIAccess::SRVMask));
	});
	FlushRenderingCommands();

	return OutImageData.Num() > 0;
}

bool FRenderTarget::ReadLinearColorPixels(TArray<FLinearColor> &OutImageData, FReadSurfaceDataFlags InFlags, FIntRect InSrcRect)
{
	if (InSrcRect == FIntRect(0, 0, 0, 0))
	{
		InSrcRect = FIntRect(0, 0, GetSizeXY().X, GetSizeXY().Y);
	}

	OutImageData.Reset();

	// Read the render target surface data back.	
	ENQUEUE_RENDER_COMMAND(ReadSurfaceCommand)(
		[RenderTarget_RT = this, SrcRect_RT = InSrcRect, OutData_RT = &OutImageData, Flags_RT = InFlags](FRHICommandListImmediate& RHICmdList)
	{
		FRHITexture* Texture = RenderTarget_RT->GetShaderResourceTexture();
		if (!IsReadRectInsideTexture(Texture, SrcRect_RT, Flags_RT))
		{
			return;
		}
		RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::SRVMask, ERHIAccess::CopySrc));
		RHICmdList.ReadSurfaceData(Texture, SrcRect_RT, *OutData_RT, Flags_RT);
		RHICmdList.Transition(FRHITransitionInfo(Texture, ERHIAccess::CopySrc, ERHIAccess::SRVMask));
	});
	FlushRenderingCommands();

	return OutImageData.Num() > 0;
}

bool FRenderTarget::ReadLinearColorPixelsPtr(FLinearColor* OutImageBytes, FReadSurfaceDataFlags InFlags, FIntRect InSrcRect)
{
	TArray<FLinearColor> SurfaceData;

	bool bResult = ReadLinearColorPixels(SurfaceData, InFlags, InSrcRect);
	if (bResult)
	{
		check(SurfaceData.Num() != 0);
		FMemory::Memcpy(OutImageBytes, &SurfaceData[0], SurfaceData.Num() * sizeof(FLinearColor));
	}

	return bResult;
}

float FRenderTarget::GetDisplayGamma() const
{
	return GetDefaultDisplayGamma();
}

float FRenderTarget::GetDefaultDisplayGamma() // static
{
	// when we say we want a 2.2 gamma, what we actually mean is that we want SRGB conversion in most cases
	const float* Source = GDefaultDisplayGammaSource.load(std::memory_order_relaxed);
	return Source && *Source != 0.0f ? *Source : 2.2f;
}

void FRenderTarget::SetDefaultDisplayGammaSource(const float* InDisplayGamma) // static
{
	GDefaultDisplayGammaSource.store(InDisplayGamma, std::memory_order_relaxed);
}

const UE::Color::FColorSpace& FRenderTarget::GetLimitingColorSpace() const { return UE::Color::FColorSpace::GetSRGB(); }

FRenderTarget::FRenderTarget() = default;
FRenderTarget::~FRenderTarget() = default;

const FTextureRHIRef& FRenderTarget::GetRenderTargetTexture() const
{
	return RenderTargetTextureRHI;
}

FRDGTextureRef FRenderTarget::GetRenderTargetTexture(FRDGBuilder& GraphBuilder) const
{
	return RegisterExternalTexture(GraphBuilder, GetRenderTargetTexture(), TEXT("RenderTarget"));
}

FUnorderedAccessViewRHIRef FRenderTarget::GetRenderTargetUAV() const
{
	return FUnorderedAccessViewRHIRef();
}

const FTextureRHIRef& FRenderTarget::GetShaderResourceTexture() const
{
	return GetRenderTargetTexture();
}
