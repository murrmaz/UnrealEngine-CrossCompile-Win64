// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MediaSourceInspector.h"

#include "Containers/Ticker.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "IMediaTextureSample.h"
#include "MediaAssetsPrivate.h"
#include "MediaPlayer.h"
#include "MediaPlayerFacade.h"
#include "MediaPlayerOptions.h"
#include "MediaSampleSink.h"
#include "MediaSource.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Variant.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Package.h"

#include <atomic>

#include UE_INLINE_GENERATED_CPP_BY_NAME(MediaSourceInspector)

namespace UE::MediaAssets::Private
{
	static TAutoConsoleVariable<float> CVarInspectorTrackListWaitSeconds(
		TEXT("MediaAssets.Inspector.TrackListWaitSeconds"),
		5.0f,
		TEXT("How long, in seconds, a media player inspecting a media source may take after the open to list a video track ")
		TEXT("before the media is taken to have none. Some players, like Electra, list their tracks some time after the open."));

	static TAutoConsoleVariable<float> CVarInspectorClosedGraceSeconds(
		TEXT("MediaAssets.Inspector.ClosedGraceSeconds"),
		5.0f,
		TEXT("How long, in seconds, a media player inspecting a media source may report that it is closed before its open is ")
		TEXT("taken to have failed. Some players, like Electra, report that they are closed for a few frames after the open."));

	static TAutoConsoleVariable<int32> CVarInspectorMaxUnfinishedOpens(
		TEXT("MediaAssets.Inspector.MaxUnfinishedOpens"),
		8,
		TEXT("No media source inspection starts while this many media players of inspections that ended before their open did ")
		TEXT("are still opening. Those players are closed once their open ends, as closing a player while it opens can block. ")
		TEXT("At least 1."));

	/** Drops the video samples it is given. */
	class FDiscardingVideoSampleSink : public FMediaTextureSampleSink
	{
	public:
		virtual bool Enqueue(const TSharedRef<IMediaTextureSample, ESPMode::ThreadSafe>& InSample) override
		{
			return true;
		}

		virtual int32 Num() const override
		{
			return 0;
		}

		virtual void RequestFlush() override
		{
			++FlushCount;
		}

		virtual uint32 GetFlushCount() const override
		{
			return FlushCount;
		}

	private:
		std::atomic<uint32> FlushCount = 0;
	};

	/**
	 * Closes media players once their open has ended. Closing a player whose open is in progress can block until the open
	 * ends, or for ever (WmfMedia), so an inspection that stops early hands its player over.
	 */
	class FPlayerCloser
	{
	public:
		static FPlayerCloser& Get()
		{
			static FPlayerCloser Instance;
			return Instance;
		}

		void CloseWhenOpenEnds(UMediaPlayer& InMediaPlayer)
		{
			Players.Emplace(&InMediaPlayer);
			if (!TickerHandle.IsValid())
			{
				TickerHandle = FTSTicker::GetCoreTicker().AddTicker(TEXT("MediaSourceInspectorPlayerCloser"), 0.0f, [this](float)
				{
					return Tick();
				});
				EnginePreExitHandle = FCoreDelegates::OnEnginePreExit.AddRaw(this, &FPlayerCloser::Release);
			}
		}

		int32 GetNumPlayers() const
		{
			return Players.Num();
		}

	private:
		bool Tick()
		{
			Players.RemoveAll([](const TStrongObjectPtr<UMediaPlayer>& InMediaPlayer)
			{
				if (InMediaPlayer && InMediaPlayer->IsPreparing())
				{
					return false;
				}
				if (InMediaPlayer)
				{
					InMediaPlayer->Close();
				}
				return true;
			});
			if (!Players.IsEmpty())
			{
				return true;
			}
			// Returning false removes the ticker.
			TickerHandle.Reset();
			FCoreDelegates::OnEnginePreExit.Remove(EnginePreExitHandle);
			EnginePreExitHandle.Reset();
			return false;
		}

		/** Lets the players go at engine exit, still opening or not. */
		void Release()
		{
			Players.Empty();
			FTSTicker::GetCoreTicker().RemoveTicker(TickerHandle);
			TickerHandle.Reset();
			FCoreDelegates::OnEnginePreExit.Remove(EnginePreExitHandle);
			EnginePreExitHandle.Reset();
		}

		TArray<TStrongObjectPtr<UMediaPlayer>> Players;
		FTSTicker::FDelegateHandle TickerHandle;
		FDelegateHandle EnginePreExitHandle;
	};

	/** @return The string InVariant holds, or an empty string if it holds something else. */
	FString GetString(const FVariant& InVariant)
	{
		return InVariant.GetType() == EVariantTypes::String ? InVariant.GetValue<FString>() : FString();
	}
}

int32 FMediaSourceInspector::GetMaxUnfinishedOpens()
{
	return FMath::Max(1, UE::MediaAssets::Private::CVarInspectorMaxUnfinishedOpens.GetValueOnGameThread());
}

FMediaSourceInspector::FMediaSourceInspector() = default;

FMediaSourceInspector::~FMediaSourceInspector()
{
	Close();
}

bool FMediaSourceInspector::Open(UMediaSource* InMediaSource, FName InPlayerName, TOptional<double> InTimeoutSeconds, EMediaSourceInspectorWait InWaitFor)
{
	using namespace UE::MediaAssets::Private;

	Close();
	Info = FMediaSourceInfo();
	Errors.Reset();
	TimeoutSeconds = InTimeoutSeconds;
	WaitFor = InWaitFor;
	FirstTickSeconds = -1.0;
	OpenedSeconds = -1.0;
	bIsDone = false;

	if (InMediaSource == nullptr)
	{
		Fail({ FMediaErrorInfo(EMediaErrorCode::InvalidSettings, TEXT("No media source was given.")) });
		return false;
	}

	MediaSource.Reset(InMediaSource);
	const int32 MaxUnfinishedOpens = GetMaxUnfinishedOpens();
	if (FPlayerCloser::Get().GetNumPlayers() >= MaxUnfinishedOpens)
	{
		Fail({ FMediaErrorInfo(EMediaErrorCode::OpenDenied, FString::Printf(
			TEXT("%d media players of earlier inspections are still opening; no inspection starts until one of them is done."), MaxUnfinishedOpens)) });
		return false;
	}

	MediaPlayer.Reset(NewObject<UMediaPlayer>(GetTransientPackage(), NAME_None, RF_Transient));
	MediaPlayer->PlayOnOpen = false;
	MediaPlayer->SetLooping(false);
	MediaPlayer->SetDesiredPlayerName(InPlayerName);
	VideoSampleSink = MakeShared<FDiscardingVideoSampleSink, ESPMode::ThreadSafe>();
	MediaPlayer->GetPlayerFacade()->AddVideoSampleSink(VideoSampleSink.ToSharedRef());

	FMediaPlayerOptions Options;
	Options.SetAllAsOptional();
	Options.PlayOnOpen = EMediaPlayerOptionBooleanOverride::Disabled;
	Options.Loop = EMediaPlayerOptionBooleanOverride::Disabled;
	// Only the stream information is needed: no pre-caching, and no image data kept in the global cache.
	Options.InternalCustomOptions.Emplace(MediaPlayerOptionValues::Environment(), MediaPlayerOptionValues::Environment_Preview());
	Options.InternalCustomOptions.Emplace(MediaPlayerOptionValues::ImgMediaSmartCacheEnabled(), FVariant(true));
	Options.InternalCustomOptions.Emplace(MediaPlayerOptionValues::ImgMediaSmartCacheTimeToLookAhead(), FVariant(0.0f));
	Options.InternalCustomOptions.Emplace(MediaPlayerOptionValues::ParseTimecodeInfo(), FVariant());

	if (!MediaPlayer->OpenSourceWithOptions(InMediaSource, Options))
	{
		Fail(MediaPlayer->GetMediaErrors());
		return false;
	}
	return true;
}

bool FMediaSourceInspector::Tick()
{
	using namespace UE::MediaAssets::Private;

	if (bIsDone)
	{
		return true;
	}
	if (!MediaPlayer.IsValid())
	{
		// Stopped by Close.
		return false;
	}

	// Count from the first Tick rather than the open, so a game thread blocked after the open does not use up the time.
	const double NowSeconds = FPlatformTime::Seconds();
	if (FirstTickSeconds < 0.0)
	{
		FirstTickSeconds = NowSeconds;
	}

	if (MediaPlayer->GetPlayerFacade()->HasOpenFailed() || MediaPlayer->HasError())
	{
		Fail(MediaPlayer->GetMediaErrors());
		return true;
	}

	if (MediaPlayer->IsReady())
	{
		if (OpenedSeconds < 0.0)
		{
			OpenedSeconds = NowSeconds;
		}
		ReadInfo();
		if (HasReportedAll(NowSeconds))
		{
			Succeed();
			return true;
		}
	}

	if (OpenedSeconds >= 0.0)
	{
		if (MediaPlayer->IsClosed())
		{
			Fail({ FMediaErrorInfo(EMediaErrorCode::Unknown, TEXT("The media player closed the media before reporting it.")) });
			return true;
		}
		// The media opened: what the player has not reported by then, it does not know.
		if (TimeoutSeconds.IsSet() && NowSeconds - FirstTickSeconds >= TimeoutSeconds.GetValue())
		{
			Succeed();
			return true;
		}
		return false;
	}

	// Some players, like Electra, report that they are closed for a few frames after the open.
	const double ClosedGraceSeconds = FMath::Max(0.0f, CVarInspectorClosedGraceSeconds.GetValueOnGameThread());
	if (MediaPlayer->IsClosed() && NowSeconds - FirstTickSeconds >= ClosedGraceSeconds)
	{
		Fail({ FMediaErrorInfo(EMediaErrorCode::Unknown, TEXT("The media player closed the media before it finished opening.")) });
		return true;
	}

	if (TimeoutSeconds.IsSet() && NowSeconds - FirstTickSeconds >= TimeoutSeconds.GetValue())
	{
		Fail({ FMediaErrorInfo(EMediaErrorCode::Timeout,
			FString::Printf(TEXT("The media did not finish opening within %s seconds."), *FString::SanitizeFloat(TimeoutSeconds.GetValue()))) });
		return true;
	}
	return false;
}

void FMediaSourceInspector::Close()
{
	ReleasePlayer();
	MediaSource.Reset();
}

void FMediaSourceInspector::ReadInfo()
{
	using namespace UE::MediaAssets::Private;

	Info.Url = MediaPlayer->GetUrl();
	Info.PlayerName = MediaPlayer->GetPlayerName();

	Info.VideoTracks.Reset();
	const int32 NumVideoTracks = MediaPlayer->GetNumTracks(EMediaPlayerTrack::Video);
	for (int32 TrackIndex = 0; TrackIndex < NumVideoTracks; ++TrackIndex)
	{
		FMediaSourceVideoTrack& Track = Info.VideoTracks.Emplace_GetRef();
		Track.DisplayName = MediaPlayer->GetTrackDisplayName(EMediaPlayerTrack::Video, TrackIndex);
		Track.Language = MediaPlayer->GetTrackLanguage(EMediaPlayerTrack::Video, TrackIndex);
		const int32 NumFormats = MediaPlayer->GetNumTrackFormats(EMediaPlayerTrack::Video, TrackIndex);
		for (int32 FormatIndex = 0; FormatIndex < NumFormats; ++FormatIndex)
		{
			FMediaSourceVideoFormat& Format = Track.Formats.Emplace_GetRef();
			Format.Type = MediaPlayer->GetVideoTrackType(TrackIndex, FormatIndex);
			Format.Dimensions = MediaPlayer->GetVideoTrackDimensions(TrackIndex, FormatIndex);
			Format.FrameRate = MediaPlayer->GetVideoTrackFrameRate(TrackIndex, FormatIndex);
			Format.FrameRates = MediaPlayer->GetVideoTrackFrameRates(TrackIndex, FormatIndex);
		}
		const int32 SelectedFormat = MediaPlayer->GetTrackFormat(EMediaPlayerTrack::Video, TrackIndex);
		Track.PlayedFormatIndex = Track.Formats.IsValidIndex(SelectedFormat) ? SelectedFormat : (NumFormats > 0 ? 0 : INDEX_NONE);
	}
	const int32 SelectedTrack = MediaPlayer->GetSelectedTrack(EMediaPlayerTrack::Video);
	Info.PlayedVideoTrackIndex = Info.VideoTracks.IsValidIndex(SelectedTrack) ? SelectedTrack : (NumVideoTracks > 0 ? 0 : INDEX_NONE);

	Info.Duration = MediaPlayer->GetDuration();

	// The player reads the start timecode from the media; a media source can also state it.
	FString TimecodeString = GetString(MediaPlayer->GetMediaInfo(UMediaPlayer::MediaInfoNameStartTimecodeValue.Resolve()));
	if (TimecodeString.IsEmpty() && MediaSource.IsValid())
	{
		TimecodeString = MediaSource->GetMediaOption(UMediaPlayer::MediaInfoNameStartTimecodeValue.Resolve(), FString());
	}
	const TOptional<FTimecode> Timecode = TimecodeString.IsEmpty() ? TOptional<FTimecode>() : FTimecode::ParseTimecode(*TimecodeString);
	Info.bHasStartTimecode = Timecode.IsSet();
	Info.StartTimecode = Timecode.Get(FTimecode());

	const FString RateString = GetString(MediaPlayer->GetMediaInfo(UMediaPlayer::MediaInfoNameStartTimecodeFrameRate.Resolve()));
	FFrameRate Rate;
	Info.bHasStartTimecodeRate = Info.bHasStartTimecode && !RateString.IsEmpty() && TryParseString(Rate, *RateString);
	Info.StartTimecodeRate = Info.bHasStartTimecodeRate ? Rate : FFrameRate();
}

void FMediaSourceInspector::Fail(TArray<FMediaErrorInfo>&& InErrors)
{
	Errors = MoveTemp(InErrors);
	if (Errors.IsEmpty())
	{
		Errors.Emplace(EMediaErrorCode::Unknown, TEXT("The media could not be opened, and the media player gave no reason."));
	}
	const FName PlayerName = MediaPlayer.IsValid() ? MediaPlayer->GetPlayerName() : NAME_None;
	const FString Url = MediaSource.IsValid() ? MediaSource->GetUrl() : FString();
	for (FMediaErrorInfo& Error : Errors)
	{
		if (Error.Message.IsEmpty())
		{
			Error.Message = TEXT("The media player gave no reason.");
		}
		if (Error.PlayerName.IsNone())
		{
			Error.PlayerName = PlayerName;
		}
		if (Error.Url.IsEmpty())
		{
			Error.Url = Url;
		}
	}
	Info = FMediaSourceInfo();
	bIsDone = true;
	Close();
}

bool FMediaSourceInspector::HasReportedAll(double InNowSeconds) const
{
	using namespace UE::MediaAssets::Private;

	// A player can report its video frame rate, its duration or even its tracks some time after the open.
	if (EnumHasAnyFlags(WaitFor, EMediaSourceInspectorWait::Duration) && Info.Duration.IsZero())
	{
		return false;
	}
	if (EnumHasAnyFlags(WaitFor, EMediaSourceInspectorWait::VideoFrameRate))
	{
		if (Info.VideoTracks.IsEmpty())
		{
			return InNowSeconds - OpenedSeconds >= FMath::Max(0.0f, CVarInspectorTrackListWaitSeconds.GetValueOnGameThread());
		}
		const FMediaSourceVideoFormat* PlayedFormat = Info.GetPlayedVideoFormat();
		return PlayedFormat != nullptr && PlayedFormat->FrameRate > 0.0f;
	}
	return true;
}

void FMediaSourceInspector::Succeed()
{
	bIsDone = true;
	Close();
}

void FMediaSourceInspector::ReleasePlayer()
{
	using namespace UE::MediaAssets::Private;

	if (MediaPlayer.IsValid())
	{
		// A player let go during garbage collection is closed when it is destroyed.
		if (!IsGarbageCollecting())
		{
			if (MediaPlayer->IsPreparing())
			{
				FPlayerCloser::Get().CloseWhenOpenEnds(*MediaPlayer);
			}
			else
			{
				MediaPlayer->Close();
			}
		}
		MediaPlayer.Reset();
	}
	VideoSampleSink.Reset();
}
