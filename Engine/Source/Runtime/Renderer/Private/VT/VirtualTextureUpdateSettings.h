// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Math/IntPoint.h"

class FViewFamilyInfo;

/** Settings for one virtual texture update, read from the console variables and scalability settings when constructed. */
struct FVirtualTextureUpdateSettings
{
	FVirtualTextureUpdateSettings();
	FVirtualTextureUpdateSettings(FViewFamilyInfo const& ViewFamily);

	/** Force settings so that throttling page uploads is effectively disabled. */
	FVirtualTextureUpdateSettings& EnableThrottling(bool bEnable)
	{
		if (!bEnable)
		{
			bSyncProduceAllTiles = true;
			bDeferAllocationsDuringUpdate = false;
			bAdaptiveUpdateWindow = false;
			MaxRVTPageUploads = 99999;
			MaxSVTPageUploads = 99999;
			MaxPagesProduced = 99999;
			MaxGatherTime = 0.0f;
			MaxSubmitTime = 0.0f;
			MinSubmitAsyncEarlyOutTime = 0.0f;
			MaxUpdateWindowTime = 0.0f;
		}
		return *this;
	}

	/** Force virtual texture updates to be done synchronously. */
	FVirtualTextureUpdateSettings& EnableAsyncTasks(bool bEnable = true)
	{
		bEnableAsyncTasks = bEnable;
		return *this;
	}

	/** Do not perform any updates related to read backs. */
	FVirtualTextureUpdateSettings& EnablePageRequests(bool bEnable = true)
	{
		bEnablePageRequests = bEnable;
		return *this;
	}

	/** Optionally disable feedback. */
	FVirtualTextureUpdateSettings& EnableFeedback(bool bEnable = true)
	{
		bEnableFeedback = bEnable;
		bEnableFeedbackProduce = bEnable;
		return *this;
	}

	/**	Using update window to throttle the streaming. */
	bool HasUpdateWindow() const { return MaxUpdateWindowTime > 0.0f; }

	bool bEnablePageRequests = true;
	bool bEnableFeedback = true;
	bool bEnableFeedbackProduce = true;
	bool bEnablePlayback = true;
	bool bForceContinuousUpdate = false;
	bool bSyncProduceAllTiles = false;
	bool bSyncProduceLockedTiles = false;
	bool bEnableAsyncTasks = true;
	bool bDeferAllocationsDuringUpdate = false;
	bool bAdaptiveUpdateWindow = false;
	int32 MaxRVTPageUploads = 0;
	int32 MaxSVTPageUploads = 0;
	int32 MaxPagesProduced = 0;
	int32 MaxContinuousUpdates = 0;
	float MaxGatherTime = 0.0f;
	float MaxSubmitTime = 0.0f;
	float MinSubmitAsyncEarlyOutTime = 0.0f;
	float MaxUpdateWindowTime = 0.0f;
	FIntPoint PlaybackViewSize = FIntPoint(0, 0);
};
