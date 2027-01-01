// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"

#define UE_API RENDERASSETS_API

namespace VirtualTextureScalability
{
	/** Get max upload rate to virtual textures. */
	UE_API int32 GetMaxUploadsPerFrame();
	/** Get max upload rate to streaming virtual textures. May return 0 which means SVTs aren't budgeted separately. */
	UE_API int32 GetMaxUploadsPerFrameForStreamingVT();
	/** Get max produce rate to virtual textures. */
	UE_API int32 GetMaxPagesProducedPerFrame();
	/** Get max update rate of already mapped virtual texture pages. */
	UE_API int32 GetMaxContinuousUpdatesPerFrame();
	/** Get max time in seconds to spend in a single time slice of the gather page requests task. */
	UE_API float GetMaxGatherTimePerFrame();
	/** Get the time in seconds that the virtual texture update may use each frame (r.VT.UpdateWindowMs), 0 for no limit. */
	UE_API float GetUpdateWindowTime();
	/** Get max time in seconds to spend in a single time slice of the submit page requests task. */
	UE_API float GetMaxSubmitTimePerFrame();
	/** Get max allocated virtual textures to release per frame. */
	UE_API int32 GetMaxAllocatedVTReleasedPerFrame();
	/** Get the size of the virtual texture feedback tiles. */
	UE_API uint32 GetVirtualTextureFeedbackFactor();
	/** Get the number of frames a page must be unused, before it's considered free */
	UE_API uint32 GetPageFreeThreshold();
	/** Get the number of frames a page must be unused, before it is unmapped instead of updated during RVT page invalidation. */
	UE_API uint32 GetKeepDirtyPageMappedFrameThreshold();
	/** Get resolution bias for runtime virtual textures. */
	UE_API int32 GetRuntimeVirtualTextureSizeBias(uint32 GroupIndex);
	/** Is HW Anisotropic filtering enabled for VT */
	UE_API bool IsAnisotropicFilteringEnabled();
	/** Get maximum anisotropy when virtual texture sampling. This is also clamped per virtual texture according to the tile border size. */
	UE_API int32 GetMaxAnisotropy();
}

#undef UE_API
