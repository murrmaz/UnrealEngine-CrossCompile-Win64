// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Streaming/SimpleStreamableAssetManagerHandle.h"

class UStreamableRenderAsset;
enum class EStreamableRenderAssetType : uint8;

/**
 * The calls UStreamableRenderAsset makes into the Engine module, which RenderAssets cannot depend on, other than
 * the calls to the streaming manager itself: those go through IRenderAssetStreamer.
 * Engine implements this and registers it with UStreamableRenderAsset::SetStreamingHost. Unlike the streamer,
 * which is set only while a streaming manager exists, the host stays registered once set.
 */
class IRenderAssetStreamingHost
{
public:
	virtual bool IsStreamingEnabled(EStreamableRenderAssetType Type) = 0;
	virtual void Untrack(UStreamableRenderAsset* Asset) = 0;
	virtual FSSAMAssetHandle AllocateHandle() = 0;
	virtual void ReleaseHandle(FSSAMAssetHandle Handle) = 0;
	/** Whether the simple streamable asset manager, not the level-based streamer, decides what streams. */
	virtual bool IsSimpleStreamableAssetManagerEnabled() = 0;
	/** Streams Asset in fully at once, skipping the streamer's usual update budget. */
	virtual void FastForceFullyResident(UStreamableRenderAsset* Asset) = 0;
	/** Waits for the streamer's async update work, which reads the assets' cached streaming state off the game thread. */
	virtual void FlushAsyncWork() = 0;

protected:
	~IRenderAssetStreamingHost() = default;
};
