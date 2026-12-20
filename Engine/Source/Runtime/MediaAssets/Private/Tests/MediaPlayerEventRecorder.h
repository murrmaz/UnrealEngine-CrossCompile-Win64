// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "MediaPlayer.h"
#include "UObject/Object.h"

#include "MediaPlayerEventRecorder.generated.h"

/** Lets automation tests receive a media player's dynamic event delegates, and keeps them in the order received. */
UCLASS(Transient)
class UMediaPlayerEventRecorder : public UObject
{
	GENERATED_BODY()

public:

	void BindTo(UMediaPlayer& MediaPlayer)
	{
		MediaPlayer.OnMediaOpened.AddDynamic(this, &UMediaPlayerEventRecorder::HandleMediaOpened);
		MediaPlayer.OnMediaOpenFailed.AddDynamic(this, &UMediaPlayerEventRecorder::HandleMediaOpenFailed);
		MediaPlayer.OnMediaClosed.AddDynamic(this, &UMediaPlayerEventRecorder::HandleMediaClosed);
		MediaPlayer.OnEndReached.AddDynamic(this, &UMediaPlayerEventRecorder::HandleEndReached);
		MediaPlayer.OnPlaybackResumed.AddDynamic(this, &UMediaPlayerEventRecorder::HandlePlaybackResumed);
		MediaPlayer.OnPlaybackSuspended.AddDynamic(this, &UMediaPlayerEventRecorder::HandlePlaybackSuspended);
		MediaPlayer.OnSeekCompleted.AddDynamic(this, &UMediaPlayerEventRecorder::HandleSeekCompleted);
		MediaPlayer.OnBufferingStart.AddDynamic(this, &UMediaPlayerEventRecorder::HandleBufferingStart);
		MediaPlayer.OnBufferingCompleted.AddDynamic(this, &UMediaPlayerEventRecorder::HandleBufferingCompleted);
		MediaPlayer.OnMetadataChanged.AddDynamic(this, &UMediaPlayerEventRecorder::HandleMetadataChanged);
		MediaPlayer.OnTracksChanged.AddDynamic(this, &UMediaPlayerEventRecorder::HandleTracksChanged);
	}

	UFUNCTION()
	void HandleMediaOpened(FString OpenedUrl)
	{
		Events.Add(FString::Printf(TEXT("OnMediaOpened(%s)"), *OpenedUrl));
	}

	UFUNCTION()
	void HandleMediaOpenFailed(FString FailedUrl)
	{
		Events.Add(FString::Printf(TEXT("OnMediaOpenFailed(%s)"), *FailedUrl));
	}

	UFUNCTION()
	void HandleMediaClosed()
	{
		Events.Add(TEXT("OnMediaClosed"));
	}

	UFUNCTION()
	void HandleEndReached()
	{
		Events.Add(TEXT("OnEndReached"));
	}

	UFUNCTION()
	void HandlePlaybackResumed()
	{
		Events.Add(TEXT("OnPlaybackResumed"));
	}

	UFUNCTION()
	void HandlePlaybackSuspended()
	{
		Events.Add(TEXT("OnPlaybackSuspended"));
	}

	UFUNCTION()
	void HandleSeekCompleted()
	{
		Events.Add(TEXT("OnSeekCompleted"));
	}

	UFUNCTION()
	void HandleBufferingStart()
	{
		Events.Add(TEXT("OnBufferingStart"));
	}

	UFUNCTION()
	void HandleBufferingCompleted()
	{
		Events.Add(TEXT("OnBufferingCompleted"));
	}

	UFUNCTION()
	void HandleMetadataChanged()
	{
		Events.Add(TEXT("OnMetadataChanged"));
	}

	UFUNCTION()
	void HandleTracksChanged()
	{
		Events.Add(TEXT("OnTracksChanged"));
	}

	/** Native events are added by the test as "[EventName]", so one list holds both kinds in the order they were raised. */
	TArray<FString> Events;
};
