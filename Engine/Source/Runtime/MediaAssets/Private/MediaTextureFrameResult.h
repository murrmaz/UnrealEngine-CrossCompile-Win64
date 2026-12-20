// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AsyncFunctionResult/AsyncFunctionResult.h"
#include "Containers/Array.h"
#include "CoreTypes.h"
#include "Math/Color.h"
#include "Math/IntPoint.h"
#include "Misc/Timecode.h"
#include "Misc/Timespan.h"
#include "UObject/ObjectMacros.h"

#include "MediaTextureFrameResult.generated.h"


/** A frame read back from a media texture. */
USTRUCT(meta = (PythonType))
struct FMediaTextureFrame
{
	GENERATED_BODY()

	/** Width and height of the frame, in pixels. */
	UPROPERTY(meta = (PythonReadOnly))
	FIntPoint Size = FIntPoint::ZeroValue;

	/** The pixels row by row from the top left, as sampled from the texture: a texture stored as sRGB is decoded to linear. */
	UPROPERTY(meta = (PythonReadOnly))
	TArray<FLinearColor> Pixels;

	/** Time of the media sample the frame comes from. */
	UPROPERTY(meta = (PythonReadOnly))
	FTimespan Time;

	/** Whether the media sample has a timecode. */
	UPROPERTY(meta = (PythonReadOnly))
	bool bHasTimecode = false;

	/** Timecode of the media sample, if it has one. */
	UPROPERTY(meta = (PythonReadOnly))
	FTimecode Timecode;
};


/** Completes with the frame a media texture shows. */
UCLASS(NotBlueprintType, meta = (PythonType))
class UMediaTextureFrameResult : public UAsyncFunctionResult
{
	GENERATED_BODY()

public:
	UPROPERTY(meta = (PythonReadOnly))
	FMediaTextureFrame Value;

	bool SetValue(FMediaTextureFrame&& InValue)
	{
		return MaybeBroadcastSuccessfulCompletion(MoveTemp(InValue), Value);
	}
};
