// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "IMediaTextureSample.h"
#include "MediaTexture.h"

#include "TmvMediaTranscodeMediaTexture.generated.h"

namespace UE::TmvMedia::Private
{
	/**
	 * Whether a media texture can render the sample: the media texture's own test, which it runs on the rendering thread.
	 * The buffer is tested before GetTexture(), which a player may only allow on the rendering thread (Electra on
	 * Windows), so a sample with a buffer never reaches it off that thread.
	 */
	inline bool HasPixels(IMediaTextureSample& InSample)
	{
		return InSample.GetMediaTextureSampleConverter() || InSample.IsExternalImage() || InSample.GetBuffer() || InSample.GetTexture();
	}
}

/**
 * The media texture a transcode reads a media player through. The media clock renders a media texture once per engine
 * frame; the media player frame producer, which drives the player facade itself to read faster than that, has this one
 * render each sample as soon as it is fetched (see UTmvMediaPlayerFrameProducer::PumpFrames).
 */
UCLASS(Transient)
class UTmvMediaTranscodeMediaTexture : public UMediaTexture
{
	GENERATED_BODY()

public:
	UTmvMediaTranscodeMediaTexture(const FObjectInitializer& ObjectInitializer)
		: Super(ObjectInitializer)
	{
		// The frames are encoded from this texture: R11G11B10 would quantize them before the encoder.
		bForceHighPrecisionOutput = true;
	}

	/**
	 * Renders the sample the player last delivered to this texture. Render commands run in order, so the sample is
	 * rendered before a later call replaces it.
	 */
	void RenderDeliveredSample()
	{
		TickResource(FTimespan::MinValue());
	}
};
