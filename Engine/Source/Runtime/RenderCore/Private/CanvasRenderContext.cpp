// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CanvasRenderContext.h"

#include "RenderTarget.h"

FCanvasRenderContext::FCanvasRenderContext(FRDGBuilder& InGraphBuilder, const FRenderTarget* InRenderTarget, FIntRect InViewportRect, FIntRect InScissorRect, bool bScaledToRenderTarget, int16 InSliceIndex)
	: GraphBuilder(InGraphBuilder)
	, RenderTarget(InRenderTarget->GetRenderTargetTexture(InGraphBuilder))
	, ViewportRect(InViewportRect)
	, ScissorRect(InScissorRect)
	, SliceIndex(InSliceIndex)
{
	if (ViewportRect.Area() <= 0 || bScaledToRenderTarget)
	{
		ViewportRect = FIntRect(FIntPoint::ZeroValue, RenderTarget->Desc.Extent);
	}
}
