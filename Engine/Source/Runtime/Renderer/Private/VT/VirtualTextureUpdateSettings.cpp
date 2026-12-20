// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "VirtualTextureUpdateSettings.h"

#include "HAL/IConsoleManager.h"
#include "Math/UnrealMathUtility.h"
#include "SceneRendering.h"
#include "VT/VirtualTextureScalability.h"

static TAutoConsoleVariable<int32> CVarVTEnableFeedback(
	TEXT("r.VT.EnableFeedback"),
	1,
	TEXT("Enable processing of the GPU generated feedback buffer."),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<int32> CVarVTEnableFeedbackProduce(
	TEXT("r.VT.EnableFeedback.Produce"),
	1,
	TEXT("Enable page loading triggered by GPU virtual texture feedback."),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<int32> CVarVTEnablePlayback(
	TEXT("r.VT.EnablePlayback"),
	1,
	TEXT("Enable playback of recorded feedback requests."),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<int32> CVarVTForceContinuousUpdate(
	TEXT("r.VT.ForceContinuousUpdate"),
	0,
	TEXT("Force continuous update on all virtual textures."),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<int32> CVarVTSyncProduceLockedTiles(
	TEXT("r.VT.SyncProduceLockedTiles"),
	0,
	TEXT("Should we sync loading when producing locked tiles"),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<int32> CVarVTAsyncPageRequestTask(
	TEXT("r.VT.AsyncPageRequestTask"),
	1,
	TEXT("Performs VT page requests on an async task."),
	ECVF_RenderThreadSafe
);
static TAutoConsoleVariable<float> CVarVTAsyncPageRequestTaskEarlyOut(
	TEXT("r.VT.AsyncPageRequestTask.EarlyOut"),
	0.0f,
	TEXT("Allow early out of non essential parts of async task instead of waiting for full completion.")
	TEXT("0 (default) of less disables. A value above 0 enables and is the minimum time in milliseconds before we allow the early out."),
	ECVF_RenderThreadSafe
);

static TAutoConsoleVariable<int32> CVarVTDeferAllocationsDuringUpdate(
	TEXT("r.VT.DeferAllocationsDuringUpdate"),
	1,
	TEXT("1 (default) materials that need to allocate a virtual texture during the virtual texture async task use fallback colors for one frame.\n")
	TEXT("0 stalls on the task before allocating. A view family that overrides virtual texture throttling always stalls."),
	ECVF_RenderThreadSafe
);

static bool ShouldDeferAllocationsDuringUpdate()
{
	return CVarVTDeferAllocationsDuringUpdate.GetValueOnRenderThread() != 0;
}

static bool ShouldSyncProduceLockedTiles()
{
#if WITH_EDITOR
	if (GIsEditor)
	{
		// Always force loading of locked root pages in editor to be sure that any build steps give best quality.
		return true;
	}
#endif
	// If we return false then we may render with a VT before the root pages are mapped.
	// When that happens the shader switches to using the single color fallback value instead of sampling the VT.
	// When the root page is finally mapped we will return to normal high quality VT sampling.
	// todo[VT]: Make root pages always resident so that we never need to load sync the root pages.
	return CVarVTSyncProduceLockedTiles.GetValueOnRenderThread() != 0;
}

static float GetMinSubmitAsyncEarlyOutTime()
{
#if WITH_EDITOR
	if (GIsEditor)
	{
		return 0.0f;
	}
#endif
	return FMath::Max(0.0f, CVarVTAsyncPageRequestTaskEarlyOut.GetValueOnRenderThread()) * 0.001f;
}

FVirtualTextureUpdateSettings::FVirtualTextureUpdateSettings()
{
	bEnableFeedback = CVarVTEnableFeedback.GetValueOnRenderThread() != 0;
	bEnableFeedbackProduce = CVarVTEnableFeedbackProduce.GetValueOnRenderThread() != 0;
	bEnablePlayback = CVarVTEnablePlayback.GetValueOnRenderThread() != 0;
	bForceContinuousUpdate = CVarVTForceContinuousUpdate.GetValueOnRenderThread() != 0;
	bSyncProduceAllTiles = false;
	bSyncProduceLockedTiles = ShouldSyncProduceLockedTiles();
	bEnableAsyncTasks = CVarVTAsyncPageRequestTask.GetValueOnRenderThread() != 0;
	bDeferAllocationsDuringUpdate = ShouldDeferAllocationsDuringUpdate();
	MaxRVTPageUploads = VirtualTextureScalability::GetMaxUploadsPerFrame();
	MaxSVTPageUploads = VirtualTextureScalability::GetMaxUploadsPerFrameForStreamingVT();
	MaxPagesProduced = VirtualTextureScalability::GetMaxPagesProducedPerFrame();
	MaxContinuousUpdates = VirtualTextureScalability::GetMaxContinuousUpdatesPerFrame();
	MaxGatherTime = VirtualTextureScalability::GetMaxGatherTimePerFrame();
	MaxSubmitTime = VirtualTextureScalability::GetMaxSubmitTimePerFrame();
	MinSubmitAsyncEarlyOutTime = GetMinSubmitAsyncEarlyOutTime();
	MaxUpdateWindowTime = VirtualTextureScalability::GetUpdateWindowTime();
}

FVirtualTextureUpdateSettings::FVirtualTextureUpdateSettings(FViewFamilyInfo const& InViewFamily)
	: FVirtualTextureUpdateSettings()
{
	if (InViewFamily.bOverrideVirtualTextureThrottle)
	{
		EnableThrottling(false);
	}
	PlaybackViewSize = InViewFamily.SceneTexturesConfig.Extent;
	bAdaptiveUpdateWindow = InViewFamily.bIsMainViewFamily && HasUpdateWindow();
}
