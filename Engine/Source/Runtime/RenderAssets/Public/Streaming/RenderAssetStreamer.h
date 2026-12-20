// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Serialization/BulkData.h"
#include "Templates/RefCounting.h"

class FRenderAssetUpdate;
class UStreamableRenderAsset;

/**
 * The part of the render asset streaming manager that UStreamableRenderAsset calls.
 * IRenderAssetStreamingManager derives from it.
 * Registered with UStreamableRenderAsset::SetStreamer for as long as the manager exists.
 */
class IRenderAssetStreamer
{
public:
	/**
	 * Updates streaming for an individual texture/mesh, taking into account all view infos.
	 *
	 * @param RenderAsset		Texture or mesh to update
	 */
	virtual void UpdateIndividualRenderAsset(UStreamableRenderAsset* RenderAsset) = 0;

	/** Adds a new texture/mesh to the streaming manager. */
	virtual void AddStreamingRenderAsset(UStreamableRenderAsset* RenderAsset) = 0;

	/** Removes a texture/mesh from the streaming manager. */
	virtual void RemoveStreamingRenderAsset(UStreamableRenderAsset* RenderAsset) = 0;

	/** Check whether all runtime-allowed LODs have been loaded. */
	virtual bool IsFullyStreamedIn(UStreamableRenderAsset* RenderAsset) = 0;

	/** Notify the streamer that the mounted state of a file needs to be re-evaluated. */
	virtual void MarkMountedStateDirty(FIoFilenameHash FilenameHash) = 0;

	virtual void OnRenderAssetUpdateAbandoned(UStreamableRenderAsset* OwningRenderAsset, TRefCountPtr<FRenderAssetUpdate>& RenderAssetUpdate) = 0;

protected:
	~IRenderAssetStreamer() = default;
};
