// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Internationalization/Text.h"
#include "Math/IntPoint.h"
#include "Math/Range.h"
#include "MediaErrorInfo.h"
#include "Misc/EnumClassFlags.h"
#include "Misc/FrameRate.h"
#include "Misc/Optional.h"
#include "Misc/Timecode.h"
#include "Misc/Timespan.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "UObject/ObjectMacros.h"
#include "UObject/StrongObjectPtr.h"

#include "MediaSourceInspector.generated.h"

class UMediaPlayer;
class UMediaSource;
class IMediaTextureSample;
template <typename SampleType> class TMediaSampleSink;


/** What a media source inspection waits for the media player to report once the media is open. */
enum class EMediaSourceInspectorWait : uint8
{
	None = 0,
	/**
	 * The frame rate of the played video format. Media that lists no video track for MediaAssets.Inspector.TrackListWaitSeconds
	 * after the open is taken to have none.
	 */
	VideoFrameRate = 1 << 0,
	/** A non-zero duration. */
	Duration = 1 << 1,
	All = VideoFrameRate | Duration,
};
ENUM_CLASS_FLAGS(EMediaSourceInspectorWait);


/** A format a video track can be played in, as the media player reports it. */
USTRUCT(meta = (PythonType))
struct FMediaSourceVideoFormat
{
	GENERATED_BODY()

	/** The player's name for the format, e.g. a codec or pixel format name. */
	UPROPERTY(meta = (PythonReadOnly))
	FString Type;

	/** Width and height in pixels. */
	UPROPERTY(meta = (PythonReadOnly))
	FIntPoint Dimensions = FIntPoint::ZeroValue;

	/** Frames per second the player plays the format at; 0 if the player did not tell. */
	UPROPERTY(meta = (PythonReadOnly))
	float FrameRate = 0.0f;

	/** Frame rates the player can play the format at. */
	UPROPERTY(meta = (PythonReadOnly))
	FFloatRange FrameRates;
};


/** A video track of a media source, as the media player reports it. */
USTRUCT(meta = (PythonType))
struct FMediaSourceVideoTrack
{
	GENERATED_BODY()

	UPROPERTY(meta = (PythonReadOnly))
	FText DisplayName;

	UPROPERTY(meta = (PythonReadOnly))
	FString Language;

	UPROPERTY(meta = (PythonReadOnly))
	TArray<FMediaSourceVideoFormat> Formats;

	/** The format the player plays: the one it selected, or the first one if it selected none. INDEX_NONE without formats. */
	UPROPERTY(meta = (PythonReadOnly))
	int32 PlayedFormatIndex = INDEX_NONE;
};


/** What a media player reports about a media source once it has opened it. */
USTRUCT(meta = (PythonType))
struct FMediaSourceInfo
{
	GENERATED_BODY()

	/** The URL the player opened. */
	UPROPERTY(meta = (PythonReadOnly))
	FString Url;

	/** The media player that opened the source, e.g. "ElectraPlayer". */
	UPROPERTY(meta = (PythonReadOnly))
	FName PlayerName;

	UPROPERTY(meta = (PythonReadOnly))
	TArray<FMediaSourceVideoTrack> VideoTracks;

	/** The video track the player plays: the one it selected, or the first one if it selected none. INDEX_NONE without video tracks. */
	UPROPERTY(meta = (PythonReadOnly))
	int32 PlayedVideoTrackIndex = INDEX_NONE;

	/** Zero if the player did not report a duration. Unbounded media such as a live stream can report FTimespan::MaxValue(). */
	UPROPERTY(meta = (PythonReadOnly))
	FTimespan Duration;

	/** Whether the media has a start timecode, in StartTimecode. */
	UPROPERTY(meta = (PythonReadOnly))
	bool bHasStartTimecode = false;

	UPROPERTY(meta = (PythonReadOnly))
	FTimecode StartTimecode;

	/** Whether the player reported the rate of the start timecode, in StartTimecodeRate. */
	UPROPERTY(meta = (PythonReadOnly))
	bool bHasStartTimecodeRate = false;

	UPROPERTY(meta = (PythonReadOnly))
	FFrameRate StartTimecodeRate;

	/** @return The format the player plays the played video track in, or null if it reported none. */
	const FMediaSourceVideoFormat* GetPlayedVideoFormat() const
	{
		if (!VideoTracks.IsValidIndex(PlayedVideoTrackIndex))
		{
			return nullptr;
		}
		const FMediaSourceVideoTrack& Track = VideoTracks[PlayedVideoTrackIndex];
		return Track.Formats.IsValidIndex(Track.PlayedFormatIndex) ? &Track.Formats[Track.PlayedFormatIndex] : nullptr;
	}
};


/**
 * Opens a media source in a media player of its own, without playing it, and reads what the player reports about the
 * media: its video tracks and their formats, its duration and its start timecode. It works around players that report
 * these only once video samples flow to a sink, that report no selected format, or that report that they are closed for a
 * few frames after the open.
 *
 * Call Open, then Tick on the game thread until it returns true.
 */
class FMediaSourceInspector
{
public:
	/**
	 * @return How many players of inspections that ended before their open did can be still opening before Open fails
	 *   (MediaAssets.Inspector.MaxUnfinishedOpens). They are closed once their open ends, as closing a player while it opens
	 *   can block. Inspections in progress are not counted.
	 */
	MEDIAASSETS_API static int32 GetMaxUnfinishedOpens();

	MEDIAASSETS_API FMediaSourceInspector();

	/** Closes the player if it is still open. */
	MEDIAASSETS_API ~FMediaSourceInspector();

	FMediaSourceInspector(const FMediaSourceInspector&) = delete;
	FMediaSourceInspector& operator=(const FMediaSourceInspector&) = delete;

	/**
	 * Starts opening a media source. Ends an inspection in progress first.
	 *
	 * @param InMediaSource The media source to open.
	 * @param InPlayerName The media player to open it with, e.g. "ElectraPlayer"; None for the one the media framework picks,
	 *   or the one the source asks for.
	 * @param InTimeoutSeconds How long to wait, counted from the first Tick, for the media to open and report what InWaitFor
	 *   asks for; unset to wait for as long as it takes. An open that does not end in time fails; media that opens but does
	 *   not report everything in time succeeds with what the player reported.
	 * @param InWaitFor What to wait for the player to report once the media is open.
	 * @return False if the open could not start, for example with GetMaxUnfinishedOpens() players still opening; the inspection
	 *   is then done, and GetErrors tells why.
	 */
	MEDIAASSETS_API bool Open(UMediaSource* InMediaSource, FName InPlayerName = NAME_None, TOptional<double> InTimeoutSeconds = TOptional<double>(),
		EMediaSourceInspectorWait InWaitFor = EMediaSourceInspectorWait::All);

	/**
	 * Checks on the player. Call on the game thread.
	 *
	 * @return True once the inspection is done: the media opened and the player reported what Open asked to wait for, the
	 *   open failed, or the timeout passed.
	 */
	MEDIAASSETS_API bool Tick();

	/** Stops the inspection and closes the player. A stopped inspection is not done. */
	MEDIAASSETS_API void Close();

	/** @return Whether the inspection is done. */
	bool IsDone() const
	{
		return bIsDone;
	}

	/** @return Whether the inspection is done and the media opened; GetInfo then holds what the player reported. */
	bool HasSucceeded() const
	{
		return bIsDone && Errors.IsEmpty();
	}

	/** @return What the player reported, once the inspection has succeeded. */
	const FMediaSourceInfo& GetInfo() const
	{
		return Info;
	}

	/** @return Why the inspection failed, oldest first; empty unless it is done and failed. */
	const TArray<FMediaErrorInfo>& GetErrors() const
	{
		return Errors;
	}

private:
	/** Reads what the player reports into Info. */
	void ReadInfo();

	/** Ends the inspection with InErrors, or with a generic error if InErrors is empty. */
	void Fail(TArray<FMediaErrorInfo>&& InErrors);

	/** @return Whether Info holds what WaitFor asks for, or no video track has been listed for long enough. */
	bool HasReportedAll(double InNowSeconds) const;

	/** Ends the inspection with Info. */
	void Succeed();

	/** Lets the player go, closing it now or, if its open has not ended, once it ends. */
	void ReleasePlayer();

	TStrongObjectPtr<UMediaPlayer> MediaPlayer;

	/** Kept for the start timecode the source itself can give. */
	TStrongObjectPtr<UMediaSource> MediaSource;

	/** Takes the player's video samples, as some players report their video track only once samples flow to a sink. */
	TSharedPtr<TMediaSampleSink<IMediaTextureSample>, ESPMode::ThreadSafe> VideoSampleSink;

	FMediaSourceInfo Info;

	TArray<FMediaErrorInfo> Errors;

	TOptional<double> TimeoutSeconds;

	EMediaSourceInspectorWait WaitFor = EMediaSourceInspectorWait::All;

	/** Platform time of the first Tick, or negative before it. */
	double FirstTickSeconds = -1.0;

	/** Platform time the player first reported that the media is open, or negative before that. */
	double OpenedSeconds = -1.0;

	bool bIsDone = false;
};
