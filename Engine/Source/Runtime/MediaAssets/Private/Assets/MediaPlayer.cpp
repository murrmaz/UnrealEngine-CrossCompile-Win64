// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MediaPlayer.h"
#include "MediaAssetsPrivate.h"

#include "AsyncFunctionResult/AsyncFunctionResultVoid.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "IMediaCache.h"
#include "IMediaClock.h"
#include "IMediaControls.h"
#include "IMediaEventSink.h"
#include "IMediaModule.h"
#include "IMediaPlayer.h"
#include "IMediaPlayerFactory.h"
#include "IMediaTicker.h"
#include "IMediaTimeSource.h"
#include "IMediaTracks.h"
#include "Kismet/KismetSystemLibrary.h"
#include "LatentActions.h"
#include "Math/Range.h"
#include "Math/RangeSet.h"
#include "MediaClockBinding.h"
#include "MediaHelpers.h"
#include "MediaPlayerFacade.h"
#include "MediaPlayerOptions.h"
#include "MediaPlayerPlaybackInfo.h"
#include "Misc/App.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Modules/ModuleManager.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/WeakObjectPtrTemplates.h"

#include <atomic>

#include "MediaPlaylist.h"
#include "MediaSource.h"
#include "StreamMediaSource.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MediaPlayer)

#if WITH_EDITOR
#include "EngineAnalytics.h"
#endif


FLazyName UMediaPlayer::MediaInfoNameSourceNumMips(TEXT("SourceNumMips"));
FLazyName UMediaPlayer::MediaInfoNameSourceNumTiles(TEXT("SourceNumTiles"));
FLazyName UMediaPlayer::MediaInfoNameStartTimecodeValue(TEXT("StartTimecodeValue"));
FLazyName UMediaPlayer::MediaInfoNameStartTimecodeFrameRate(TEXT("StartTimecodeFrameRate"));
FLazyName UMediaPlayer::MediaInfoNameKeyframeInterval(TEXT("KeyframeInterval"));
FLazyName UMediaPlayer::MediaInfoNameVideoDecoderProvider(TEXT("VideoDecoderProvider"));
FLazyName UMediaPlayer::MediaInfoNameAudioDecoderProvider(TEXT("AudioDecoderProvider"));


namespace UE::MediaAssets::Private
{
	FString FormatErrors(TConstArrayView<FMediaErrorInfo> InErrors)
	{
		TArray<FString> Lines;
		for (const FMediaErrorInfo& Error : InErrors)
		{
			const FString Message = MediaUtils::RedactURLSubstrings(Error.Message);
			Lines.Add(Error.PlayerName.IsNone() ? Message : FString::Printf(TEXT("%s: %s"), *Error.PlayerName.ToString(), *Message));
		}
		return FString::Join(Lines, TEXT("\n"));
	}

	/** Base class for an async call waiting to complete. Completes its result from the core ticker, never from inside a media event. */
	class FPendingCall
	{
	public:
		/**
		 * @param InMediaPlayer The player the call was made on.
		 * @param InResult The result to complete.
		 * @param InClosedError The error to fail with if the media is closed or replaced before the call completes.
		 */
		FPendingCall(UMediaPlayer& InMediaPlayer, UAsyncFunctionResultVoid& InResult, const TCHAR* InClosedError)
			: ClosedError(InClosedError)
			, MediaPlayer(&InMediaPlayer)
			, Result(&InResult)
		{
		}

		virtual ~FPendingCall() = default;

		/** Call with each media event the player broadcasts. */
		virtual void HandleMediaEvent(EMediaEvent InEvent)
		{
		}

		/** Call when the player closes its media, which every open does first. */
		void HandleClose()
		{
			FailUnlessFailed(ClosedError);
		}

		/** Call before the player is asked to seek again. */
		virtual void HandleSeekRequest(UMediaPlayer& InPlayer)
		{
		}

		/** Call once the player accepted a later seek. */
		virtual void HandleLaterSeek()
		{
		}

		/**
		 * Completes the result once the call has succeeded or failed; called from the core ticker.
		 *
		 * @return false once the result is complete.
		 */
		bool Tick()
		{
			UMediaPlayer* Player = MediaPlayer.Get();
			FString CurrentError = GetError();
			if (CurrentError.IsEmpty())
			{
				bool bSucceeded = false;
				if (Player == nullptr)
				{
					FailUnlessFailed(TEXT("The media player was destroyed before the call completed."));
				}
				else if (Result->IsCanceled())
				{
					FailUnlessFailed(TEXT("The call was canceled."));
				}
				else
				{
					bSucceeded = Update(*Player);
				}

				CurrentError = GetError();
				if (CurrentError.IsEmpty() && !bSucceeded)
				{
					return true;
				}
			}

			if (Player != nullptr)
			{
				Player->OnMediaEvent().Remove(MediaEventHandle);
			}
			if (CurrentError.IsEmpty())
			{
				Result->SetCompleted();
			}
			else
			{
				Result->SetError(CurrentError);
			}
			return false;
		}

		/** @return true once the call has failed. */
		bool HasFailed() const
		{
			FScopeLock Lock(&ErrorLock);
			return !Reasons.IsEmpty();
		}

		/** The binding to the player's OnMediaEvent, removed when the result completes. */
		FDelegateHandle MediaEventHandle;

	protected:
		/** @return true once the call has succeeded. Fails the call to stop it. */
		virtual bool Update(UMediaPlayer& InPlayer) = 0;

		/** Adds the reasons in InReasons, one per line, that the call has not failed with yet. Can be called from a media event on any thread. */
		void Fail(const FString& InReasons)
		{
			TArray<FString> Lines;
			InReasons.ParseIntoArrayLines(Lines);
			FScopeLock Lock(&ErrorLock);
			for (FString& Line : Lines)
			{
				Reasons.AddUnique(MoveTemp(Line));
			}
		}

		/** Fails the call with InConsequence, such as the media closing, unless it failed already: a consequence of the failure is not one of its reasons. */
		void FailUnlessFailed(const FString& InConsequence)
		{
			FScopeLock Lock(&ErrorLock);
			if (Reasons.IsEmpty())
			{
				Reasons.Add(InConsequence);
			}
		}

		/** @return Why the call failed, first reason first, one per line; empty while it has not failed. */
		FString GetError() const
		{
			FScopeLock Lock(&ErrorLock);
			return FString::Join(Reasons, TEXT("\n"));
		}

		/** @return The player the call was made on, or null once it is destroyed. */
		UMediaPlayer* GetMediaPlayer() const
		{
			return MediaPlayer.Get();
		}

		/** The error to fail with if the media is closed or replaced before the call completes. */
		const TCHAR* ClosedError;

	private:
		/** The player the call was made on. */
		TWeakObjectPtr<UMediaPlayer> MediaPlayer;

		/** The result to complete, kept alive until then. */
		TStrongObjectPtr<UAsyncFunctionResultVoid> Result;

		/** Why the call failed, first reason first; empty while it has not failed. */
		TArray<FString> Reasons;

		/** Guards Reasons, which media events can add to from any thread. */
		mutable FCriticalSection ErrorLock;
	};

	/** A SeekAsync call waiting for the seek to land. */
	class FPendingSeek : public FPendingCall
	{
	public:
		/** @param InUrl URL of the media open when the seek is issued. The other parameters are as for FPendingCall. */
		FPendingSeek(UMediaPlayer& InMediaPlayer, UAsyncFunctionResultVoid& InResult, const FString& InUrl)
			: FPendingCall(InMediaPlayer, InResult, TEXT("The media was closed or replaced before the seek landed."))
			, Url(InUrl)
			, NumErrorsBeforeSeek(InMediaPlayer.GetPlayerFacade()->GetErrors().Num())
		{
		}

		/** Call once the seek is issued, with the sequence index the facade gives its samples. */
		void SetSequenceIndex(int32 InSequenceIndex)
		{
			SequenceIndex = InSequenceIndex;
		}

		virtual void HandleSeekRequest(UMediaPlayer& InPlayer) override
		{
			// The flush of the later seek hides whether this one landed.
			if (CheckSampleLanding(InPlayer) == ESampleLanding::Landed)
			{
				bLandedBeforeLaterSeek = true;
			}
		}

		virtual void HandleLaterSeek() override
		{
			// Some players cancel a seek in flight when another is issued, and the later seek may never present a sample that
			// shows this one was replaced.
			if (!bLandedBeforeLaterSeek)
			{
				FailUnlessFailed(TEXT("A later seek was issued before this one landed."));
			}
		}

	protected:
		virtual bool Update(UMediaPlayer& InPlayer) override
		{
			if (bLandedBeforeLaterSeek)
			{
				return true;
			}
			if (InPlayer.GetUrl() != Url)
			{
				FailUnlessFailed(ClosedError);
				return false;
			}
			if (InPlayer.HasError())
			{
				const TArray<FMediaErrorInfo> Errors = InPlayer.GetPlayerFacade()->GetErrors();
				const int32 NumEarlierErrors = FMath::Min(NumErrorsBeforeSeek, Errors.Num());
				Fail(TEXT("The player stopped with an error before the seek landed."));
				Fail(FormatErrors(MakeArrayView(Errors).Slice(NumEarlierErrors, Errors.Num() - NumEarlierErrors)));
				return false;
			}
			switch (CheckSampleLanding(InPlayer))
			{
			case ESampleLanding::Landed:
				return true;
			case ESampleLanding::Superseded:
				FailUnlessFailed(TEXT("A later seek landed before this one."));
				return false;
			default:
				return false;
			}
		}

	private:
		/** What the samples the facade presented show about the seek. */
		enum class ESampleLanding : uint8
		{
			/** Not yet whether the seek landed. */
			Pending,

			/** The seek landed. */
			Landed,

			/** A later seek landed first. */
			Superseded,
		};

		/** @return What the samples the facade presented show about the seek. */
		ESampleLanding CheckSampleLanding(const UMediaPlayer& InPlayer) const
		{
			// Each seek gives its samples a new sequence index and empties the processed video range, so a processed
			// video sample was presented after the seek. Its index is lower when a flush after the seek restarted the
			// player's numbering, which keeps the sought position.
			const TSharedRef<FMediaPlayerFacade, ESPMode::ThreadSafe> Facade = InPlayer.GetPlayerFacade();
			const TRange<FMediaTimeStamp> ProcessedVideo = Facade->GetLastProcessedVideoSampleTimeRange();
			const FMediaTimeStamp Presented = ProcessedVideo.IsEmpty() ? Facade->GetTimeStamp() : ProcessedVideo.GetLowerBoundValue();
			if (!Presented.IsValid())
			{
				return ESampleLanding::Pending;
			}
			if (Presented.GetSequenceIndex() > SequenceIndex)
			{
				return ESampleLanding::Superseded;
			}
			if (!ProcessedVideo.IsEmpty() || Presented.GetSequenceIndex() == SequenceIndex)
			{
				return ESampleLanding::Landed;
			}
			// A lower index is a sample from before the seek while the facade still waits for the seek target. A flush
			// that restarts the numbering also drops the target: with video, the next processed sample then shows the
			// landing; without video, nothing does.
			if (Facade->GetSeekTarget().IsValid() || Facade->GetSelectedTrack(EMediaTrackType::Video) != INDEX_NONE)
			{
				return ESampleLanding::Pending;
			}
			return ESampleLanding::Landed;
		}

		/** URL of the media open when the seek was issued; another URL means the media was replaced. */
		FString Url;

		/** Errors reported before the seek; the later ones explain why it failed. */
		int32 NumErrorsBeforeSeek;

		/** Sequence index of the seek's samples. */
		int32 SequenceIndex = 0;

		/** Whether the seek landed before a later seek was issued, as the later seek's flush hides the landing. */
		bool bLandedBeforeLaterSeek = false;
	};

	/** An OpenSourceAsync or OpenSourceWithOptionsAsync call waiting for the media to open. */
	class FPendingOpen : public FPendingCall
	{
	public:
		/** @param InUrl URL of the media to open. The other parameters are as for FPendingCall. */
		FPendingOpen(UMediaPlayer& InMediaPlayer, UAsyncFunctionResultVoid& InResult, const FString& InUrl)
			: FPendingCall(InMediaPlayer, InResult, TEXT("The media was closed or another was opened before it finished opening."))
			, Url(InUrl)
		{
		}

		virtual void HandleMediaEvent(EMediaEvent InEvent) override
		{
			if (InEvent == EMediaEvent::MediaOpened)
			{
				bMediaOpenedReceived = true;
			}
			else if (InEvent == EMediaEvent::MediaOpenFailed)
			{
				// Take the reason now: a playlist may move on to its next item before the next tick. The event can come
				// on any thread, so the reason is read from the facade.
				if (const UMediaPlayer* Player = GetMediaPlayer())
				{
					const TSharedRef<FMediaPlayerFacade, ESPMode::ThreadSafe> Facade = Player->GetPlayerFacade();
					if (Facade->HasOpenFailed())
					{
						FailWithErrors(*Facade);
					}
					else
					{
						// A failure queued from an earlier open still clears the media URL, so this open cannot complete.
						FailUnlessFailed(TEXT("The failure of an earlier open interrupted this one."));
					}
				}
			}
		}

	protected:
		virtual bool Update(UMediaPlayer& InPlayer) override
		{
			if (InPlayer.GetPlayerFacade()->HasOpenFailed())
			{
				FailWithErrors(*InPlayer.GetPlayerFacade());
				return false;
			}

			// The URL stays empty while a player lifecycle manager defers the open; closing the media fails the call directly,
			// and the player may still be in the error state of the previous media.
			const FString CurrentUrl = InPlayer.GetUrl();
			if (CurrentUrl.IsEmpty())
			{
				return false;
			}
			if (InPlayer.HasError())
			{
				FailWithErrors(*InPlayer.GetPlayerFacade());
				return false;
			}
			if (CurrentUrl != Url)
			{
				FailUnlessFailed(ClosedError);
				return false;
			}

			// The player must also be ready: a MediaOpened can still be queued from the media this open replaced. Players
			// that report readiness only through their state are open once ready on two consecutive ticks, as the facade
			// ticks in between and would have delivered a MediaOpened they queued.
			const bool bReadyOnPreviousTick = bReadyOnLastTick;
			bReadyOnLastTick = InPlayer.IsReady();
			return bReadyOnLastTick && (bMediaOpenedReceived.load() || bReadyOnPreviousTick);
		}

	private:
		/** Fails with a summary, then each error reported for the open. */
		void FailWithErrors(const FMediaPlayerFacade& InFacade)
		{
			const FName PlayerName = InFacade.GetPlayerName();
			const FString RedactedUrl = MediaUtils::RedactURL(Url);
			const FString Summary = PlayerName.IsNone() ? FString::Printf(TEXT("Could not open %s."), *RedactedUrl)
				: FString::Printf(TEXT("%s could not open %s."), *PlayerName.ToString(), *RedactedUrl);
			// One call, so that the ticker never sees the summary without the reasons.
			Fail(Summary + TEXT("\n") + FormatErrors(InFacade.GetErrors()));
		}

		/** URL of the media to open. */
		FString Url;

		/** Whether the player sent MediaOpened since the call started; set from media events. */
		std::atomic<bool> bMediaOpenedReceived = false;

		/** Whether the player was ready on the previous Update. */
		bool bReadyOnLastTick = false;
	};

	/** Routes the player's media events to InPendingCall for as long as it lives. */
	FDelegateHandle ListenToMediaEvents(UMediaPlayer& InMediaPlayer, const TSharedRef<FPendingCall>& InPendingCall)
	{
		return InMediaPlayer.OnMediaEvent().AddLambda([WeakPendingCall = TWeakPtr<FPendingCall>(InPendingCall)](EMediaEvent Event)
			{
				// Once failed, a call stays bound until its next tick, and later events belong to whatever replaced it.
				const TSharedPtr<FPendingCall> Pinned = WeakPendingCall.Pin();
				if (Pinned.IsValid() && !Pinned->HasFailed())
				{
					Pinned->HandleMediaEvent(Event);
				}
			});
	}

	/** Internal state of UMediaPlayer: the async calls and source errors of the media open now, reset when it is closed or replaced. */
	struct FMediaPlayerInternalState
	{
		/** Ticks InPendingCall until it completes, and fails it if the media is closed first. */
		void AddPendingCall(const TSharedRef<FPendingCall>& InPendingCall)
		{
			PendingCalls.RemoveAll([](const TWeakPtr<FPendingCall>& Pending) { return !Pending.IsValid(); });
			PendingCalls.Add(InPendingCall);
			FTSTicker::GetCoreTicker().AddTicker(TEXT("MediaPlayerPendingCall"), 0.0f, [InPendingCall](float)
				{
					return InPendingCall->Tick();
				});
		}

		/** Calls InFunction with each pending call that is still alive. */
		template <typename FunctionType>
		void ForEachPendingCall(FunctionType&& InFunction) const
		{
			for (const TWeakPtr<FPendingCall>& Pending : PendingCalls)
			{
				if (const TSharedPtr<FPendingCall> PendingCall = Pending.Pin())
				{
					InFunction(*PendingCall);
				}
			}
		}

		/** Fails the pending calls and forgets the source errors, as the current media is closed or replaced. */
		void HandleMediaClosed()
		{
			ForEachPendingCall([](FPendingCall& PendingCall) { PendingCall.HandleClose(); });
			PendingCalls.Reset();
			SourceErrors.Empty();
		}

		/** Why the most recent OpenSource rejected its source before the player facade; empty otherwise. */
		TArray<FMediaErrorInfo> SourceErrors;

	private:
		/** Async calls still waiting to complete. */
		TArray<TWeakPtr<FPendingCall>> PendingCalls;
	};
}

/* UMediaPlayer structors
 *****************************************************************************/

UMediaPlayer::UMediaPlayer(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
	, CacheAhead(FTimespan::FromMilliseconds(100))
	, CacheBehind(FTimespan::FromMilliseconds(3000))
	, CacheBehindGame(FTimespan::FromMilliseconds(100))
	, PlayOnOpen(true)
	, Shuffle(false)
	, Loop(false)
	, Playlist(nullptr)
	, PlaylistIndex(INDEX_NONE)
	, TimeDelay(FTimespan::Zero())
	, HorizontalFieldOfView(90.0f)
	, VerticalFieldOfView(60.0f)
	, ViewRotation(FRotator::ZeroRotator)
	, PlayerGuid(IsTemplate() ? FGuid() : FGuid::NewGuid())
	, PlayOnNext(false)
	, InternalState(MakePimpl<UE::MediaAssets::Private::FMediaPlayerInternalState>())
#if WITH_EDITORONLY_DATA
	, AffectedByPIEHandling(true)
	, WasPlayingInPIE(false)
#endif
{
	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		PlayerFacade = MakeShareable(new FMediaPlayerFacade(this));
		PlayerFacade->OnMediaEvent().AddUObject(this, &UMediaPlayer::HandlePlayerMediaEvent);
	}
}


/* UMediaPlayer interface
 *****************************************************************************/

bool UMediaPlayer::CanPause() const
{
	return PlayerFacade->CanPause();
}


bool UMediaPlayer::CanPlaySource(UMediaSource* MediaSource)
{
	if ((MediaSource == nullptr) || !MediaSource->Validate())
	{
		return false;
	}

	UE_LOGF(LogMediaAssets, Verbose, "%ls.CanPlaySource %ls", *GetFName().ToString(), *MediaSource->GetFName().ToString());

	return PlayerFacade->CanPlayUrl(MediaSource->GetUrl(), MediaSource);
}


bool UMediaPlayer::CanPlayUrl(const FString& Url)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.CanPlayUrl %ls", *GetFName().ToString(), *MediaUtils::RedactURL(Url));

	if (Url.IsEmpty())
	{
		return false;
	}

	return PlayerFacade->CanPlayUrl(Url, GetDefault<UMediaSource>());
}


void UMediaPlayer::EnsurePlaylist() const
{
	if (!Playlist)
	{
		SetPlaylistInternal(NewObject<UMediaPlaylist>(GetTransientPackage(), NAME_None, RF_Transactional | RF_Transient));
	}
}


void UMediaPlayer::SetPlaylistInternal(UMediaPlaylist* InPlaylist) const
{
	if (Playlist && Playlist != InPlaylist && Playlist->IsRooted())
	{
		// To avoid leaking UObjects we need to remove the old playlist from root set
		// (which has been most likely rooted because this MediaPlayer is in disregard for GC set)
		Playlist->RemoveFromRoot();
	}

	Playlist = InPlaylist;

	if (InPlaylist && GUObjectArray.IsDisregardForGC(this))
	{
		// If this MediaPlayer object is in disregard for GC set, add the new Playlist to root set.
		Playlist->AddToRoot();
	}
}

void UMediaPlayer::Close()
{
	UE_LOGF(LogMediaAssets, VeryVerbose, "%ls.Close", *GetFName().ToString());

	InternalState->HandleMediaClosed();

	PlayerFacade->Close();

	SetPlaylistInternal(nullptr);

	PlaylistIndex = INDEX_NONE;
	PlayOnNext = false;
}

static const FName MediaModuleName("Media");
void UMediaPlayer::CleanUpBeforeDestroy()
{
	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		// The clock the facade is registered on may be a local one, so unregistering does
		// not depend on the module still being around.
		UnregisterWithMediaModule();

		IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>(MediaModuleName);

		if (MediaModule != nullptr)
		{
			MediaModule->GetTicker().RemoveTickable(PlayerFacade.ToSharedRef());
		}

		InternalState->HandleMediaClosed();
		PlayerFacade->Close();
	}
}


int32 UMediaPlayer::GetAudioTrackChannels(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetAudioTrackChannels(TrackIndex, FormatIndex);
}


int32 UMediaPlayer::GetAudioTrackSampleRate(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetAudioTrackSampleRate(TrackIndex, FormatIndex);
}


FString UMediaPlayer::GetAudioTrackType(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetAudioTrackType(TrackIndex, FormatIndex);
}


FName UMediaPlayer::GetDesiredPlayerName() const
{
	return PlayerFacade->DesiredPlayerName;
}


FTimespan UMediaPlayer::GetDuration() const
{
	return PlayerFacade->GetDuration();
}


float UMediaPlayer::GetHorizontalFieldOfView() const
{
	float OutHorizontal = 0.0f;
	float OutVertical = 0.0f;

	if (!PlayerFacade->GetViewField(OutHorizontal, OutVertical))
	{
		return 0.0f;
	}

	return OutHorizontal;
}


FText UMediaPlayer::GetMediaName() const
{
	return PlayerFacade->GetMediaName();
}


int32 UMediaPlayer::GetNumTracks(EMediaPlayerTrack TrackType) const
{
	return PlayerFacade->GetNumTracks((EMediaTrackType)TrackType);
}


int32 UMediaPlayer::GetNumTrackFormats(EMediaPlayerTrack TrackType, int32 TrackIndex) const
{
	return PlayerFacade->GetNumTrackFormats((EMediaTrackType)TrackType, TrackIndex);
}


FVariant UMediaPlayer::GetMediaInfo(FName InfoName) const
{
	return PlayerFacade->GetMediaInfo(InfoName);
}


FVariant UMediaPlayer::GetMediaInfoValue(FName InfoName) const
{
	if (InfoName.IsNone())
	{
		UKismetSystemLibrary::RaiseScriptError(TEXT("InfoName is None."));
		return FVariant();
	}

	// The native player outlives Close(), so its name does not tell whether media is open.
	if (GetUrl().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s has no media open."), *GetPathName()));
		return FVariant();
	}

	FVariant Value = GetMediaInfo(InfoName);
	if (Value.IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media information '%s' is not available from %s (media player %s): the name is unknown, the player does not support it, or it is not known yet."),
			*InfoName.ToString(), *GetPlayerName().ToString(), *GetPathName()));
	}
	return Value;
}


TArray<FName> UMediaPlayer::ListMediaInfoNames()
{
	return {
		MediaInfoNameSourceNumMips.Resolve(),
		MediaInfoNameSourceNumTiles.Resolve(),
		MediaInfoNameStartTimecodeValue.Resolve(),
		MediaInfoNameStartTimecodeFrameRate.Resolve(),
		MediaInfoNameKeyframeInterval.Resolve(),
		MediaInfoNameVideoDecoderProvider.Resolve(),
		MediaInfoNameAudioDecoderProvider.Resolve(),
	};
}


FMediaPlayerPlaybackStats UMediaPlayer::GetPlaybackStats() const
{
	// The class default object has no facade.
	if (!PlayerFacade.IsValid() || GetUrl().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s has no media open."), *GetPathName()));
		return FMediaPlayerPlaybackStats();
	}

	return PlayerFacade->GetPlaybackStats();
}


TArray<FMediaPlaybackInfoSection> UMediaPlayer::GetPlaybackInfo() const
{
	if (!PlayerFacade.IsValid() || GetUrl().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s has no media open."), *GetPathName()));
		return TArray<FMediaPlaybackInfoSection>();
	}

	TArray<FMediaPlaybackInfoSection> Sections;
	PlayerFacade->GetPlaybackInfo(Sections);
	return Sections;
}


namespace UE::MediaAssets::Private
{
	EMediaCacheState ToMediaCacheState(EMediaPlayerCacheState InState)
	{
		switch (InState)
		{
		case EMediaPlayerCacheState::Pending:
			return EMediaCacheState::Pending;
		case EMediaPlayerCacheState::Loading:
			return EMediaCacheState::Loading;
		case EMediaPlayerCacheState::Loaded:
		default:
			return EMediaCacheState::Loaded;
		}
	}
}


TArray<FMediaPlayerTimeRange> UMediaPlayer::GetCacheTimeRanges(EMediaPlayerCacheState InState) const
{
	const TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe> NativePlayer = PlayerFacade.IsValid() ? PlayerFacade->GetPlayer() : nullptr;
	if (!NativePlayer.IsValid() || GetUrl().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s has no media open."), *GetPathName()));
		return TArray<FMediaPlayerTimeRange>();
	}

	TRangeSet<FTimespan> RangeSet;
	if (!NativePlayer->GetCache().QueryCacheState(UE::MediaAssets::Private::ToMediaCacheState(InState), RangeSet))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s does not report the %s cache state (media player %s)."),
			*GetPlayerName().ToString(), *StaticEnum<EMediaPlayerCacheState>()->GetNameStringByValue(static_cast<int64>(InState)), *GetPathName()));
		return TArray<FMediaPlayerTimeRange>();
	}

	TArray<TRange<FTimespan>> Ranges;
	RangeSet.GetRanges(Ranges);

	TArray<FMediaPlayerTimeRange> Result;
	Result.Reserve(Ranges.Num());
	for (const TRange<FTimespan>& Range : Ranges)
	{
		if (Range.IsEmpty())
		{
			continue;
		}

		FMediaPlayerTimeRange& TimeRange = Result.AddDefaulted_GetRef();
		TimeRange.Start = Range.HasLowerBound() ? Range.GetLowerBoundValue() : FTimespan::MinValue();
		TimeRange.End = Range.HasUpperBound() ? Range.GetUpperBoundValue() : FTimespan::MaxValue();
	}
	Result.Sort([](const FMediaPlayerTimeRange& A, const FMediaPlayerTimeRange& B) { return A.Start < B.Start; });
	return Result;
}


TArray<EMediaPlayerCacheState> UMediaPlayer::GetSupportedCacheStates() const
{
	const TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe> NativePlayer = PlayerFacade.IsValid() ? PlayerFacade->GetPlayer() : nullptr;
	if (!NativePlayer.IsValid() || GetUrl().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s has no media open."), *GetPathName()));
		return TArray<EMediaPlayerCacheState>();
	}

	TArray<EMediaPlayerCacheState> States;
	for (EMediaPlayerCacheState State : { EMediaPlayerCacheState::Pending, EMediaPlayerCacheState::Loading, EMediaPlayerCacheState::Loaded })
	{
		TRangeSet<FTimespan> Ignored;
		if (NativePlayer->GetCache().QueryCacheState(UE::MediaAssets::Private::ToMediaCacheState(State), Ignored))
		{
			States.Add(State);
		}
	}
	return States;
}


TSharedPtr<TMap<FString, TArray<TUniquePtr<IMediaMetadataItem>>>, ESPMode::ThreadSafe> UMediaPlayer::GetMediaMetadata() const
{
	return PlayerFacade->GetMediaMetadata();
}

TMap<FString, FMediaMetadataItemsBPT> UMediaPlayer::GetMediaMetadataItems() const
{
	TMap<FString, FMediaMetadataItemsBPT> OutMetadata;
	if(const TMap<FString, TArray<TUniquePtr<IMediaMetadataItem>>>* MetadataPtr = GetMediaMetadata().Get())
	{
		for(const TPair<FString, TArray<TUniquePtr<IMediaMetadataItem>>>& Data : *MetadataPtr)
		{
			FMediaMetadataItemsBPT OutItems;
			for(const TUniquePtr<IMediaMetadataItem>& Item : Data.Value)
			{
				if(const IMediaMetadataItem* ItemPtr = Item.Get())
				{
					FMediaMetadataItemBPT OutItem;
					OutItem.LanguageCode = ItemPtr->GetLanguageCode();
					OutItem.MimeType = ItemPtr->GetMimeType();
					FVariant TempItem = ItemPtr->GetValue();

					switch (TempItem.GetType())
					{
					case EVariantTypes::String:
						{
							OutItem.StringData = TempItem.GetValue<FString>();
							break;
						}
					case EVariantTypes::Ansichar:
					case EVariantTypes::ByteArray:
						{
							OutItem.BinaryData = TempItem.GetValue<TArray<uint8>>();
							break;
						}

					case EVariantTypes::Bool:
						{
							OutItem.StringData = TempItem.GetValue<bool>() ? TEXT("true") : TEXT("false");
							break;
						}
					case EVariantTypes::Double:
						{
							OutItem.StringData = FString::SanitizeFloat(TempItem.GetValue<double>());
							break;
						}
					case EVariantTypes::Float:
						{
							OutItem.StringData = FString::SanitizeFloat(TempItem.GetValue<float>());
							break;
						}
					case EVariantTypes::UInt8:
						{
							OutItem.StringData = FString::Printf(TEXT("%d"), TempItem.GetValue<uint8>());
							break;
						}
					case EVariantTypes::Int8:
						{
							OutItem.StringData = FString::Printf(TEXT("%d"), TempItem.GetValue<int8>());
							break;
						}
					case EVariantTypes::UInt16:
						{
							OutItem.StringData = FString::Printf(TEXT("%d"), TempItem.GetValue<uint16>());
							break;
						}
					case EVariantTypes::Int16:
						{
							OutItem.StringData = FString::Printf(TEXT("%d"), TempItem.GetValue<int16>());
							break;
						}
					case EVariantTypes::UInt32:
						{
							OutItem.StringData = FString::Printf(TEXT("%d"), TempItem.GetValue<int32>());
							break;
						}
					case EVariantTypes::Int32:
						{
							OutItem.StringData = FString::Printf(TEXT("%d"), TempItem.GetValue<uint32>());
							break;
						}
					case EVariantTypes::UInt64:
						{
							OutItem.StringData = FString::Printf(TEXT("%llu"), TempItem.GetValue<uint64>());
							break;
						}
					case EVariantTypes::Int64:
						{
							OutItem.StringData = FString::Printf(TEXT("%lld"), TempItem.GetValue<int64>());
							break;
						}
					default:
						UE_LOGF(LogMediaAssets, Warning, "GetMediaMetadataItems() unhandled FVariant type!");
					}
					OutItems.Items.Add(OutItem);
				}
			}
			OutMetadata.Add(Data.Key, OutItems);
		}
	}
	return OutMetadata;
}

TSharedRef<FMediaPlayerFacade, ESPMode::ThreadSafe> UMediaPlayer::GetPlayerFacade() const
{
	return PlayerFacade.ToSharedRef();
}


FName UMediaPlayer::GetPlayerName() const
{
	return PlayerFacade->GetPlayerName();
}


float UMediaPlayer::GetRate() const
{
	return PlayerFacade->GetRate();
}


int32 UMediaPlayer::GetSelectedTrack(EMediaPlayerTrack TrackType) const
{
	return PlayerFacade->GetSelectedTrack((EMediaTrackType)TrackType);
}


void UMediaPlayer::GetSupportedRates(TArray<FFloatRange>& OutRates, bool Unthinned) const
{
	const TRangeSet<float> Rates = PlayerFacade->GetSupportedRates(Unthinned);
	Rates.GetRanges((TArray<TRange<float>>&)OutRates);
}

FTimespan UMediaPlayer::GetTime() const
{
	return PlayerFacade->GetTime();
}

FTimespan UMediaPlayer::GetDisplayTime() const
{
	auto TimeStamp = PlayerFacade->GetDisplayTimeStamp();
	return TimeStamp.IsValid() ? TimeStamp.Time : FTimespan::Zero();
}

UMediaTimeStampInfo* UMediaPlayer::GetTimeStamp() const
{
	UMediaTimeStampInfo *TimeStampInfo = NewObject<UMediaTimeStampInfo>();
	if (TimeStampInfo)
	{
		FMediaTimeStamp TimeStamp = PlayerFacade->GetTimeStamp();
		TimeStampInfo->Time = TimeStamp.Time;
		TimeStampInfo->SequenceIndex = TimeStamp.GetIndexValue();
	}
	return TimeStampInfo;
}

UMediaTimeStampInfo* UMediaPlayer::GetDisplayTimeStamp() const
{
	UMediaTimeStampInfo* TimeStampInfo = NewObject<UMediaTimeStampInfo>();
	if (TimeStampInfo)
	{
		FMediaTimeStamp TimeStamp = PlayerFacade->GetDisplayTimeStamp();
		TimeStampInfo->Time = TimeStamp.Time;
		TimeStampInfo->SequenceIndex = TimeStamp.GetIndexValue();
	}
	return TimeStampInfo;
}

TOptional<FTimecode> UMediaPlayer::GetVideoTimecode() const
{
	return PlayerFacade->GetVideoTimecode();
}


FText UMediaPlayer::GetTrackDisplayName(EMediaPlayerTrack TrackType, int32 TrackIndex) const
{
	return PlayerFacade->GetTrackDisplayName((EMediaTrackType)TrackType, TrackIndex);
}


int32 UMediaPlayer::GetTrackFormat(EMediaPlayerTrack TrackType, int32 TrackIndex) const
{
	return PlayerFacade->GetTrackFormat((EMediaTrackType)TrackType, TrackIndex);
}


FString UMediaPlayer::GetTrackLanguage(EMediaPlayerTrack TrackType, int32 TrackIndex) const
{
	return PlayerFacade->GetTrackLanguage((EMediaTrackType)TrackType, TrackIndex);
}


TOptional<FTimespan> UMediaPlayer::GetTrackDuration(EMediaPlayerTrack TrackType, int32 TrackIndex) const
{
	return PlayerFacade->GetTrackDuration((EMediaTrackType)TrackType, TrackIndex);
}


const FString& UMediaPlayer::GetUrl() const
{
	return PlayerFacade->GetUrl();
}


float UMediaPlayer::GetVerticalFieldOfView() const
{
	float OutHorizontal = 0.0f;
	float OutVertical = 0.0f;

	if (!PlayerFacade->GetViewField(OutHorizontal, OutVertical))
	{
		return 0.0f;
	}

	return OutVertical;
}


float UMediaPlayer::GetVideoTrackAspectRatio(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetVideoTrackAspectRatio(TrackIndex, FormatIndex);
}


FIntPoint UMediaPlayer::GetVideoTrackDimensions(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetVideoTrackDimensions(TrackIndex, FormatIndex);
}


float UMediaPlayer::GetVideoTrackFrameRate(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetVideoTrackFrameRate(TrackIndex, FormatIndex);
}


FFloatRange UMediaPlayer::GetVideoTrackFrameRates(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetVideoTrackFrameRates(TrackIndex, FormatIndex);
}


FString UMediaPlayer::GetVideoTrackType(int32 TrackIndex, int32 FormatIndex) const
{
	return PlayerFacade->GetVideoTrackType(TrackIndex, FormatIndex);
}


FRotator UMediaPlayer::GetViewRotation() const
{
	FQuat OutOrientation;

	if (!PlayerFacade->GetViewOrientation(OutOrientation))
	{
		return FRotator::ZeroRotator;
	}

	return OutOrientation.Rotator();
}


FTimespan UMediaPlayer::GetTimeDelay() const
{
	return PlayerFacade->TimeDelay;
}


bool UMediaPlayer::HasError() const
{
	return PlayerFacade->HasError();
}


TArray<FMediaErrorInfo> UMediaPlayer::GetMediaErrors() const
{
	TArray<FMediaErrorInfo> Errors = InternalState->SourceErrors;
	Errors.Append(PlayerFacade->GetErrors());
	return Errors;
}


bool UMediaPlayer::IsBuffering() const
{
	return PlayerFacade->IsBuffering();
}


bool UMediaPlayer::IsConnecting() const
{
	return PlayerFacade->IsConnecting();
}


bool UMediaPlayer::IsLooping() const
{
	return PlayerFacade->IsLooping();
}


bool UMediaPlayer::IsPaused() const
{
	return PlayerFacade->IsPaused();
}


bool UMediaPlayer::IsPlaying() const
{
	return PlayerFacade->IsPlaying();
}


bool UMediaPlayer::IsPreparing() const
{
	return PlayerFacade->IsPreparing();
}


bool UMediaPlayer::IsClosed() const
{
	return PlayerFacade->IsClosed();
}

bool UMediaPlayer::IsReady() const
{
	return PlayerFacade->IsReady();
}


bool UMediaPlayer::Next()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.Next", *GetFName().ToString());

	if (Playlist == nullptr)
	{
		return false;
	}

	int32 RemainingAttempts = Playlist->Num();

	if (RemainingAttempts == 0)
	{
		return false;
	}

	PlayOnNext |= PlayerFacade->IsPlaying();
	RegisterWithMediaModule();

	while (RemainingAttempts-- > 0)
	{
		UMediaSource* NextSource = Shuffle
			? Playlist->GetRandom(PlaylistIndex)
			: Playlist->GetNext(PlaylistIndex);

		const bool bValidSource = (NextSource != nullptr) && NextSource->Validate();
		if (bValidSource)
		{
			// The current media is replaced from here on.
			InternalState->HandleMediaClosed();
			if (PlayerFacade->Open(NextSource->GetUrl(), NextSource))
			{
				return true;
			}
		}
		else
		{
			UE_LOGF(LogMediaAssets, Warning, "Skipped invalid playlist entry (Index=%d, Player=%ls)", PlaylistIndex, *GetGuid().ToString());
		}
	}

	return false;
}


bool UMediaPlayer::OpenFile(const FString& FilePath)
{
	Close();

	UE_LOGF(LogMediaAssets, Verbose, "%ls.OpenFile %ls", *GetFName().ToString(), *MediaUtils::RedactURL(FilePath));

	EnsurePlaylist();

	if (Playlist == nullptr || !Playlist->AddFile(FilePath))
	{
		return false;
	}

	return Next();
}


bool UMediaPlayer::OpenPlaylistIndex(UMediaPlaylist* InPlaylist, int32 Index)
{
	Close();

	if (InPlaylist == nullptr)
	{
		UE_LOGF(LogMediaAssets, Warning, "%ls.OpenPlaylistIndex called with null MediaPlaylist", *GetFName().ToString());
		return false;
	}

	UE_LOGF(LogMediaAssets, Verbose, "%ls.OpenSource %ls %i", *GetFName().ToString(), *InPlaylist->GetFName().ToString(), Index);

	SetPlaylistInternal(InPlaylist);

	if (Index == INDEX_NONE)
	{
		return true;
	}

	UMediaSource* MediaSource = Playlist->Get(Index);

	if (MediaSource == nullptr)
	{
		UE_LOGF(LogMediaAssets, Warning, "%ls.OpenPlaylistIndex called with invalid PlaylistIndex %i", *GetFName().ToString(), Index);
		return false;
	}

	PlaylistIndex = Index;

	if (!MediaSource->Validate())
	{
		UE_LOGF(LogMediaAssets, Error, "Failed to validate media source %ls (%ls)", *MediaSource->GetName(), *MediaUtils::RedactURL(MediaSource->GetUrl()));
		return false;
	}

	RegisterWithMediaModule();
	return PlayerFacade->Open(MediaSource->GetUrl(), MediaSource);
}

/**
 * @EventName MediaFramework.MediaSourceOpened
 * @Trigger Triggered when a media source is opened in a media player.
 * @Type Client
 * @Owner MediaIO Team
 */
bool UMediaPlayer::OpenSourceInternal(UMediaSource* MediaSource, const FMediaPlayerOptions* PlayerOptions)
{
	Close();

	if (MediaSource == nullptr)
	{
		UE_LOGF(LogMediaAssets, Warning, "%ls.OpenSource called with null MediaSource", *GetFName().ToString());
		InternalState->SourceErrors = { FMediaErrorInfo(EMediaErrorCode::InvalidSettings, TEXT("No media source was given.")) };
		return false;
	}

	UE_LOGF(LogMediaAssets, Verbose, "Opening media source asset (Source=%ls, SourceClass=%ls, Player=%ls)",
		*MediaSource->GetFName().ToString(), *MediaSource->GetClass()->GetName(), *GetGuid().ToString());

	if (TArray<FMediaErrorInfo> ValidationErrors; !MediaSource->ValidateWithErrors(ValidationErrors))
	{
		if (ValidationErrors.IsEmpty())
		{
			ValidationErrors.Emplace(EMediaErrorCode::InvalidSettings, FString::Printf(TEXT("Media source %s is not valid, and gave no reason."), *MediaSource->GetName()));
		}
		for (FMediaErrorInfo& Error : ValidationErrors)
		{
			if (Error.Url.IsEmpty())
			{
				Error.Url = MediaSource->GetUrl();
			}
		}
		InternalState->SourceErrors = MoveTemp(ValidationErrors);
		UE_LOGF(LogMediaAssets, Error, "Failed to validate media source %ls (%ls)", *MediaSource->GetName(), *MediaUtils::RedactURL(MediaSource->GetUrl()));
		return false;
	}

	EnsurePlaylist();

	if (Playlist == nullptr)
	{
		UE_LOGF(LogMediaAssets, Error, "Failed to create playlist on opening media source %ls (%ls)", *MediaSource->GetName(), *MediaUtils::RedactURL(MediaSource->GetUrl()));
		InternalState->SourceErrors.Emplace_GetRef(EMediaErrorCode::Unknown, FString::Printf(TEXT("Could not create a playlist for media source %s."),
			*MediaSource->GetName())).Url = MediaSource->GetUrl();
		return false;
	}

	Playlist->Add(MediaSource);
	PlayOnNext |= PlayerFacade->IsPlaying();
	Playlist->GetNext(PlaylistIndex);

#if WITH_EDITOR
	if (FEngineAnalytics::IsAvailable())
	{
		TArray<FAnalyticsEventAttribute> EventAttributes;
		EventAttributes.Add(FAnalyticsEventAttribute(TEXT("MediaSourceType"), MediaSource->GetClass()->GetName()));
		FEngineAnalytics::GetProvider().RecordEvent(TEXT("MediaFramework.MediaSourceOpened"), EventAttributes);
	}
#endif

	RegisterWithMediaModule();
	return PlayerFacade->Open(MediaSource->GetUrl(), MediaSource, PlayerOptions);
}

bool UMediaPlayer::OpenSourceWithOptions(UMediaSource* MediaSource, const FMediaPlayerOptions& PlayerOptions)
{
	return OpenSourceInternal(MediaSource, &PlayerOptions);
}

bool UMediaPlayer::OpenSource(UMediaSource* MediaSource)
{
	return OpenSourceInternal(MediaSource, nullptr);
}

bool UMediaPlayer::OpenUrl(const FString& Url)
{
	Close();

	UE_LOGF(LogMediaAssets, Verbose, "%ls.OpenUrl %ls", *GetFName().ToString(), *MediaUtils::RedactURL(Url));

	EnsurePlaylist();

	if (Playlist == nullptr || !Playlist->AddUrl(Url))
	{
		return false;
	}

	return Next();
}


bool UMediaPlayer::Pause()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.Pause", *GetFName().ToString());
	return PlayerFacade->SetRate(0.0f);
}


bool UMediaPlayer::Play()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.Play", *GetFName().ToString());
	return PlayerFacade->SetRate(1.0f);
}

void UMediaPlayer::PlayAndSeek()
{
	PlayOnNext = false;
	if (Play())
	{
		if (PlayerFacade->ActivePlayerOptions.IsSet() && !PlayerFacade->ActivePlayerOptions->SeekTime.IsZero() && SupportsSeeking() && PlayerFacade->ActivePlayerOptions->SeekTimeType == EMediaPlayerOptionSeekTimeType::RelativeToStartTime)
		{
			Seek(PlayerFacade->ActivePlayerOptions->SeekTime);
		}
	}
}


bool UMediaPlayer::Previous()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.Previous", *GetFName().ToString());

	if (Playlist == nullptr)
	{
		return false;
	}

	int32 RemainingAttempts = Playlist->Num();

	if (RemainingAttempts == 0)
	{
		return false;
	}

	PlayOnNext |= PlayerFacade->IsPlaying();
	RegisterWithMediaModule();

	while (--RemainingAttempts >= 0)
	{
		UMediaSource* PrevSource = Shuffle
			? Playlist->GetRandom(PlaylistIndex)
			: Playlist->GetPrevious(PlaylistIndex);

		if ((PrevSource != nullptr) && PrevSource->Validate())
		{
			// The current media is replaced from here on.
			InternalState->HandleMediaClosed();
			if (PlayerFacade->Open(PrevSource->GetUrl(), PrevSource))
			{
				return true;
			}
		}
	}

	return false;
}


bool UMediaPlayer::Reopen()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.Reopen", *GetFName().ToString());
	if (Playlist == nullptr)
	{
		return false;
	}
	return OpenPlaylistIndex(Playlist, PlaylistIndex);
}


bool UMediaPlayer::Rewind()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.Rewind", *GetFName().ToString());
	return Seek(FTimespan::Zero());
}


bool UMediaPlayer::Seek(const FTimespan& Time)
{
	UE_LOGF(LogMediaAssets, VeryVerbose, "%ls.Seek %ls", *GetFName().ToString(), *Time.ToString(TEXT("%h:%m:%s.%t")));
	using UE::MediaAssets::Private::FPendingCall;
	InternalState->ForEachPendingCall([this](FPendingCall& PendingCall) { PendingCall.HandleSeekRequest(*this); });
	if (!PlayerFacade->Seek(Time))
	{
		return false;
	}
	InternalState->ForEachPendingCall([](FPendingCall& PendingCall) { PendingCall.HandleLaterSeek(); });
	return true;
}

UAsyncFunctionResultVoid* UMediaPlayer::SeekAsync(const FTimespan& InTime)
{
	using namespace UE::MediaAssets::Private;

	// The native player outlives Close(), so its name does not tell whether media is open.
	if (GetUrl().IsEmpty())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s has no media open."), *GetPathName()));
		return nullptr;
	}

	if (!SupportsSeeking())
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("The media open in %s (media player %s) does not support seeking."),
			*GetPlayerName().ToString(), *GetPathName()));
		return nullptr;
	}

	// Only the sequence index on samples shows that a seek landed: some players send SeekCompleted as soon as they accept a seek.
	const TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe> NativePlayer = PlayerFacade->GetPlayer();
	if (!NativePlayer.IsValid() || !NativePlayer->GetPlayerFeatureFlag(IMediaPlayer::EFeatureFlag::UsePlaybackTimingV2))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s does not report when a seek lands (media player %s); use Seek instead."),
			*GetPlayerName().ToString(), *GetPathName()));
		return nullptr;
	}

	UAsyncFunctionResultVoid* Result = NewObject<UAsyncFunctionResultVoid>();
	const TSharedRef<FPendingSeek> PendingSeek = MakeShared<FPendingSeek>(*this, *Result, GetUrl());

	if (!Seek(InTime))
	{
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("%s refused the seek to %s (media player %s)."),
			*GetPlayerName().ToString(), *InTime.ToString(TEXT("%h:%m:%s.%t")), *GetPathName()));
		return nullptr;
	}

	PendingSeek->SetSequenceIndex(PlayerFacade->GetSeekTarget().GetSequenceIndex());
	InternalState->AddPendingCall(PendingSeek);
	return Result;
}

UAsyncFunctionResultVoid* UMediaPlayer::OpenSourceAsync(UMediaSource* InMediaSource)
{
	return OpenSourceAsyncInternal(InMediaSource, nullptr);
}

UAsyncFunctionResultVoid* UMediaPlayer::OpenSourceWithOptionsAsync(UMediaSource* InMediaSource, const FMediaPlayerOptions& InOptions)
{
	return OpenSourceAsyncInternal(InMediaSource, &InOptions);
}

UAsyncFunctionResultVoid* UMediaPlayer::OpenSourceAsyncInternal(UMediaSource* InMediaSource, const FMediaPlayerOptions* InPlayerOptions)
{
	using namespace UE::MediaAssets::Private;

	UAsyncFunctionResultVoid* Result = NewObject<UAsyncFunctionResultVoid>();
	const TSharedRef<FPendingOpen> PendingOpen = MakeShared<FPendingOpen>(*this, *Result, InMediaSource != nullptr ? InMediaSource->GetUrl() : FString());

	// Listen before opening, in case the player reports the outcome before Open returns. The call joins the pending
	// calls only afterwards, as opening closes the current media and fails those.
	PendingOpen->MediaEventHandle = ListenToMediaEvents(*this, PendingOpen);

	if (!OpenSourceInternal(InMediaSource, InPlayerOptions))
	{
		OnMediaEvent().Remove(PendingOpen->MediaEventHandle);
		const FString Reasons = FormatErrors(GetMediaErrors());
		UKismetSystemLibrary::RaiseScriptError(FString::Printf(TEXT("Media player %s could not open %s.\n%s"), *GetPathName(),
			InMediaSource != nullptr ? *InMediaSource->GetPathName() : TEXT("None"), Reasons.IsEmpty() ? TEXT("No reason was given.") : *Reasons));
		return nullptr;
	}

	InternalState->AddPendingCall(PendingOpen);
	return Result;
}

bool UMediaPlayer::Scrub(const FTimespan& Time)
{
	if (PlayerFacade->IsSeeking())
	{
		UE_LOGF(LogMediaAssets, VeryVerbose, "%ls.Scrub %ls", *GetFName().ToString(), *Time.ToString(TEXT("%h:%m:%s.%t")));
		PlayerFacade->SetNextSeek(Time);
		return true;	// todo: add a failed seek event?
	}
	return Seek(Time);
}

bool UMediaPlayer::SelectTrack(EMediaPlayerTrack TrackType, int32 TrackIndex)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.SelectTrack %ls %i", *GetFName().ToString(), *UEnum::GetValueAsString(TEXT("MediaAssets.EMediaPlayerTrack"), TrackType), TrackIndex);
	return PlayerFacade->SelectTrack((EMediaTrackType)TrackType, TrackIndex);
}


void UMediaPlayer::SetBlockOnTime(const FTimespan& Time)
{
	UE_LOGF(LogMediaAssets, VeryVerbose, "%ls.SetBlockOnTime %ls", *GetFName().ToString(), *Time.ToString(TEXT("%h:%m:%s.%t")));
	return PlayerFacade->SetBlockOnTime(Time);
}


void UMediaPlayer::SetBlockOnTimeRange(const TRange<FTimespan>& TimeRange)
{
	UE_LOGF(LogMediaAssets, VeryVerbose, "%ls.SetBlockOnRange [%ls, %ls]", *GetFName().ToString(),
		*TimeRange.GetLowerBoundValue().ToString(TEXT("%h:%m:%s.%t")), *TimeRange.GetUpperBoundValue().ToString(TEXT("%h:%m:%s.%t")));
	return PlayerFacade->SetBlockOnTimeRange(TimeRange);
}


void UMediaPlayer::SetDesiredPlayerName(FName PlayerName)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetDesiredPlayerName %ls", *GetFName().ToString(), *PlayerName.ToString());
	PlayerFacade->DesiredPlayerName = PlayerName;
}


bool UMediaPlayer::SetLooping(bool Looping)
{
	const FCoreTexts& CoreTexts = FCoreTexts::Get();

	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetLooping %ls", *GetFName().ToString(), *(Looping ? CoreTexts.True : CoreTexts.False).ToString());

	Loop = Looping;

	return PlayerFacade->SetLooping(Loop && (!Playlist || Playlist->Num() == 1));
}


void UMediaPlayer::SetMediaOptions(const UMediaSource* Options)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetMediaOptions", *GetFName().ToString());
	PlayerFacade->SetMediaOptions(Options);
}


bool UMediaPlayer::SetRate(float Rate)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetRate %f", *GetFName().ToString(), Rate);
	return PlayerFacade->SetRate(Rate);
}


bool UMediaPlayer::SetNativeVolume(float Volume)
{
	return PlayerFacade->SetNativeVolume(Volume);
}


bool UMediaPlayer::SetTrackFormat(EMediaPlayerTrack TrackType, int32 TrackIndex, int32 FormatIndex)
{
	UE_LOGF(LogMediaAssets, Verbose, "Setting track format (Track=%ls, TrackIndex=%i, FormatIndex=%i, Player=%ls)",
		*UEnum::GetValueAsString(TEXT("MediaAssets.EMediaPlayerTrack"), TrackType), TrackIndex, FormatIndex, *GetGuid().ToString());
	return PlayerFacade->SetTrackFormat((EMediaTrackType)TrackType, TrackIndex, FormatIndex);
}


bool UMediaPlayer::SetVideoTrackFrameRate(int32 TrackIndex, int32 FormatIndex, float FrameRate)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetVideoTrackFrameRate %i %i %f", *GetFName().ToString(), TrackIndex, FormatIndex, FrameRate);
	return PlayerFacade->SetVideoTrackFrameRate(TrackIndex, FormatIndex, FrameRate);
}

bool UMediaPlayer::SetViewField(float Horizontal, float Vertical, bool Absolute)
{
	const FCoreTexts& CoreTexts = FCoreTexts::Get();

	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetViewField %f %f %ls", *GetFName().ToString(), Horizontal, Vertical, *(Absolute ? CoreTexts.True : CoreTexts.False).ToString());
	return PlayerFacade->SetViewField(Horizontal, Vertical, Absolute);
}


bool UMediaPlayer::SetViewRotation(const FRotator& Rotation, bool Absolute)
{
	const FCoreTexts& CoreTexts = FCoreTexts::Get();

	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetViewRotation %ls %ls", *GetFName().ToString(), *Rotation.ToString(), *(Absolute ? CoreTexts.True : CoreTexts.False).ToString());
	return PlayerFacade->SetViewOrientation(FQuat(Rotation), Absolute);
}


void UMediaPlayer::SetTimeDelay(FTimespan InTimeDelay)
{
	UE_LOGF(LogMediaAssets, Verbose, "Setting time delay (Delay=%ls, Player=%ls)", *InTimeDelay.ToString(), *GetGuid().ToString());
	PlayerFacade->TimeDelay = InTimeDelay;
}


bool UMediaPlayer::SupportsRate(float Rate, bool Unthinned) const
{
	return PlayerFacade->SupportsRate(Rate, Unthinned);
}


bool UMediaPlayer::SupportsScrubbing() const
{
	return PlayerFacade->CanScrub();
}


bool UMediaPlayer::SupportsSeeking() const
{
	return PlayerFacade->CanSeek();
}

bool UMediaPlayer::SupportsPlaybackTimeRange() const
{
	return PlayerFacade->SupportsPlaybackTimeRange();
}

TRange<FTimespan> UMediaPlayer::GetPlaybackTimeRange(EMediaTimeRangeType InRangeToGet)
{
	return PlayerFacade->GetPlaybackTimeRange(InRangeToGet);
}

bool UMediaPlayer::SetPlaybackTimeRange(const TRange<FTimespan>& InTimeRange)
{
	UE_LOGF(LogMediaAssets, VeryVerbose, "%ls.SetPlaybackTimeRange [%ls, %ls]", *GetFName().ToString(),
		*InTimeRange.GetLowerBoundValue().ToString(TEXT("%h:%m:%s.%t")), *InTimeRange.GetUpperBoundValue().ToString(TEXT("%h:%m:%s.%t")));
	return PlayerFacade->SetPlaybackTimeRange(InTimeRange);
}

FFloatInterval UMediaPlayer::GetPlaybackTimeRange(EMediaTimeRangeBPType InRangeToGet)
{
	TRange<FTimespan> r = GetPlaybackTimeRange(static_cast<EMediaTimeRangeType>(InRangeToGet));
	FDoubleInterval i;
	i.Min = !r.IsEmpty() ? r.GetLowerBoundValue().GetTotalSeconds() : -1.0;
	i.Max = !r.IsEmpty() ? r.GetUpperBoundValue().GetTotalSeconds() : -1.0;
	FFloatInterval Imprecise;
	Imprecise.Min = (float) i.Min;
	Imprecise.Max = (float) i.Max;
	return Imprecise;
}

bool UMediaPlayer::SetPlaybackTimeRange(FFloatInterval InTimeRange)
{
	return SetPlaybackTimeRange(TRange<FTimespan>(FTimespan::FromSeconds(InTimeRange.Min), FTimespan::FromSeconds(InTimeRange.Max)));
}

bool UMediaPlayer::SupportsSyncPlayback() const
{
	return PlayerFacade.IsValid() ? PlayerFacade->SupportsSyncPlayback() : false;
}

bool UMediaPlayer::SetSyncTime(FTimespan InStart, FTimespan InCurrent, EMediaSyncTimeBPOp InOp, const FMediaSyncBPParams& InParams)
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.SetSyncTime Start=%ls Current=%ls Op=%d", *GetFName().ToString(),
		*InStart.ToString(TEXT("%h:%m:%s.%t")), *InCurrent.ToString(TEXT("%h:%m:%s.%t")), (int32)InOp);
	if (!PlayerFacade.IsValid())
	{
		return false;
	}
	FMediaSyncParams Params;
	Params.bAsStatic = InParams.bAsStatic;
	Params.MinRate = InParams.MinRate;
	Params.MaxRate = InParams.MaxRate;
	Params.SeekLead = InParams.SeekLead;
	Params.LateJoinThreshold = InParams.LateJoinThreshold;
	Params.ReseekLimit = InParams.ReseekLimit;
	Params.Deadband = InParams.Deadband;
	return PlayerFacade->SetSyncTime(InStart, InCurrent, static_cast<EMediaSyncTimeOp>(InOp), &Params);
}

EMediaSyncPlaybackBPState UMediaPlayer::GetSyncPlaybackState() const
{
	return PlayerFacade.IsValid() ? static_cast<EMediaSyncPlaybackBPState>(PlayerFacade->GetSyncPlaybackState()) : EMediaSyncPlaybackBPState::Inactive;
}


#if WITH_EDITOR

void UMediaPlayer::PausePIE()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.PausePIE", *GetFName().ToString());

	WasPlayingInPIE = IsPlaying();

	if (WasPlayingInPIE)
	{
		Pause();
	}
}


void UMediaPlayer::ResumePIE()
{
	UE_LOGF(LogMediaAssets, Verbose, "%ls.ResumePIE", *GetFName().ToString());

	if (WasPlayingInPIE)
	{
		Play();
	}
}

#endif


/* UObject overrides
 *****************************************************************************/

void UMediaPlayer::BeginDestroy()
{
	CleanUpBeforeDestroy();

	Super::BeginDestroy();
}

FString UMediaPlayer::GetDesc()
{
	return TEXT("UMediaPlayer");
}


void UMediaPlayer::PostDuplicate(bool bDuplicateForPIE)
{
	Super::PostDuplicate(bDuplicateForPIE);

	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		PlayerGuid = FGuid::NewGuid();
		PlayerFacade->SetGuid(PlayerGuid);

		if (!Playlist)
		{
			Playlist = NewObject<UMediaPlaylist>(GetTransientPackage(), NAME_None, RF_Transactional | RF_Transient);
		}
	}
}


void UMediaPlayer::PostInitProperties()
{
	Super::PostInitProperties();

	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		// Set the player GUID - required for UMediaPlayers dynamically allocated at runtime
		PlayerFacade->SetGuid(PlayerGuid);

		RegisterWithMediaModule();
	}
}


void UMediaPlayer::RegisterWithMediaModule()
{
	if (ClockSinkBinding.IsBound())
	{
		return;
	}

	// No facade means the class default object, which runs on the global clock.
	const TSharedPtr<IMediaClock, ESPMode::ThreadSafe> Clock = PlayerFacade.IsValid() ? PlayerFacade->ResolveMediaClock() : UE::Media::GetGlobalClock();

	if (!Clock.IsValid())
	{
		UE_LOGF(LogMediaAssets, Warning, "Failed to register media player '%ls' due to module 'Media' not being loaded yet.", *GetName());
		return;
	}

	// Make sure the PlayerFacade instance gets regular tick calls from various spots in the gameloop
	ClockSinkBinding.Bind(Clock.ToSharedRef(), PlayerFacade.ToSharedRef());
}

void UMediaPlayer::UnregisterWithMediaModule()
{
	ClockSinkBinding.Unbind();
}

void UMediaPlayer::SetMediaClock(const TSharedPtr<IMediaClock, ESPMode::ThreadSafe>& InClock)
{
	// The clock lives on the facade, because the facade is the sink that runs on it and
	// is what anything following this player (FMediaRecorder, and MediaAssets' texture
	// and sound component) can reach. The player owns the registration.
	if (!PlayerFacade.IsValid() || (InClock == PlayerFacade->GetMediaClock()))
	{
		return;
	}

	// Re-register on the new clock only if we were registered on the old one, so that
	// assigning a clock never registers a player that was deliberately unregistered.
	const bool bWasRegistered = ClockSinkBinding.IsBound();

	UnregisterWithMediaModule();

	PlayerFacade->SetMediaClock(InClock);

	if (bWasRegistered)
	{
		RegisterWithMediaModule();
	}
}

TSharedPtr<IMediaClock, ESPMode::ThreadSafe> UMediaPlayer::GetMediaClock() const
{
	return PlayerFacade.IsValid() ? PlayerFacade->GetMediaClock() : nullptr;
}

TSharedPtr<IMediaClock, ESPMode::ThreadSafe> UE::MediaAssets::Private::ResolveClock(const UMediaPlayer* InPlayer)
{
	return InPlayer ? InPlayer->GetPlayerFacade()->ResolveMediaClock() : UE::Media::GetGlobalClock();
}

void UMediaPlayer::PostLoad()
{
	Super::PostLoad();

	if (!HasAnyFlags(RF_ClassDefaultObject))
	{
		PlayerFacade->SetGuid(PlayerGuid);
	}
}


#if WITH_EDITOR

void UMediaPlayer::PostEditChangeProperty(FPropertyChangedEvent& PropertyChangedEvent)
{
	const FName PropertyName = (PropertyChangedEvent.Property != nullptr)
		? PropertyChangedEvent.Property->GetFName()
		: NAME_None;

	if (PropertyName == GET_MEMBER_NAME_CHECKED(UMediaPlayer, Loop))
	{
		SetLooping(Loop);
	}
	else if (PropertyName == GET_MEMBER_NAME_CHECKED(UMediaPlayer, TimeDelay))
	{
		SetTimeDelay(TimeDelay);
	}

	Super::PostEditChangeProperty(PropertyChangedEvent);
}

#endif

/* IAudioProxyDataFactory overrides
 *****************************************************************************/

TSharedPtr<Audio::IProxyData> UMediaPlayer::CreateProxyData(const Audio::FProxyDataInitParams& InitParams)
{
//WE GET HERE WHEN STARTING THE GRAPH CREATION ON PLAY (well, at least with the editor) - GAMETHREAD
	if (!Proxy.IsValid())
	{
		Proxy = MakeShared<FMediaPlayerProxy, ESPMode::ThreadSafe>(this);
	}
	return Proxy;
}


/* UMediaPlayer callbacks
 *****************************************************************************/

void UMediaPlayer::HandlePlayerMediaEvent(EMediaEvent Event)
{
	MediaEvent.Broadcast(Event);

	bool bPlayOnOpen = false;

	switch(Event)
	{
	case EMediaEvent::MediaClosed:
		OnMediaClosed.Broadcast();
		break;

	case EMediaEvent::MediaOpened:
		PlayerFacade->SetCacheWindow(CacheAhead, FApp::IsGame() ? CacheBehindGame : CacheBehind);
		if (PlayerFacade->ActivePlayerOptions.IsSet() && PlayerFacade->ActivePlayerOptions->Loop != EMediaPlayerOptionBooleanOverride::UseMediaPlayerSetting)
		{
			PlayerFacade->SetLooping(PlayerFacade->ActivePlayerOptions->Loop == EMediaPlayerOptionBooleanOverride::Enabled);
		}
		else
		{
			PlayerFacade->SetLooping(Loop && (!Playlist || Playlist->Num() == 1));
		}
		PlayerFacade->SetViewField(HorizontalFieldOfView, VerticalFieldOfView, true);
		PlayerFacade->SetViewOrientation(FQuat(ViewRotation), true);
		PlayerFacade->TimeDelay = TimeDelay;

		OnMediaOpened.Broadcast(PlayerFacade->GetUrl());

		if (PlayerFacade->ActivePlayerOptions.IsSet() && PlayerFacade->ActivePlayerOptions->PlayOnOpen != EMediaPlayerOptionBooleanOverride::UseMediaPlayerSetting)
		{
			bPlayOnOpen = (PlayerFacade->ActivePlayerOptions->PlayOnOpen == EMediaPlayerOptionBooleanOverride::Enabled);
		}
		else
		{
			bPlayOnOpen = (PlayOnOpen || PlayOnNext);
		}

		if (bPlayOnOpen)
		{
			PlayAndSeek();
		}
		break;

	case EMediaEvent::MediaOpenFailed:
		OnMediaOpenFailed.Broadcast(PlayerFacade->GetUrl());

		if (Playlist)
		{
			if ((Loop && (Playlist->Num() != 1)) || (PlaylistIndex + 1 < Playlist->Num()))
			{
				Next();
			}
		}
		break;

	case EMediaEvent::PlaybackEndReached:
		OnEndReached.Broadcast();

		if (Playlist)
		{
			if ((Loop && (Playlist->Num() != 1)) || (PlaylistIndex + 1 < Playlist->Num()))
			{
				PlayOnNext = true;
				Next();
			}
		}
		break;

	case EMediaEvent::PlaybackResumed:
		OnPlaybackResumed.Broadcast();
		break;

	case EMediaEvent::PlaybackSuspended:
		OnPlaybackSuspended.Broadcast();
		break;

	case EMediaEvent::SeekCompleted:
		OnSeekCompleted.Broadcast();
		break;

	case EMediaEvent::TracksChanged:
		OnTracksChanged.Broadcast();
		break;

	case EMediaEvent::MetadataChanged:
		OnMetadataChanged.Broadcast();
		break;

	case EMediaEvent::MediaBuffering:
		OnBufferingStart.Broadcast();
		break;

	case EMediaEvent::MediaBufferingComplete:
		OnBufferingCompleted.Broadcast();
		break;
	}
}

class FLatentOpenMediaSourceAction : public FPendingLatentAction
{
public:
	FName ExecutionFunction;
	int32 OutputLink;
	FWeakObjectPtr CallbackTarget;

	TWeakObjectPtr<UMediaPlayer> MediaPlayer;
	float TimeRemaining;
	bool& OutSuccess;
	bool bSawError;
	bool bSawMediaOpened;
	bool bSawMediaOpenFailed;
	bool bSawSeekCompleted;
	FMediaPlayerOptions Options;
	FString URL;

	FLatentOpenMediaSourceAction(const FLatentActionInfo& LatentInfo, UMediaPlayer* InMediaPlayer, UMediaSource* InMediaSource, const FMediaPlayerOptions& InOptions, bool& InSuccess)
		: ExecutionFunction(LatentInfo.ExecutionFunction)
		, OutputLink(LatentInfo.Linkage)
		, CallbackTarget(LatentInfo.CallbackTarget)
		, MediaPlayer(InMediaPlayer)
		, TimeRemaining(10.0)
		, OutSuccess(InSuccess)
		, bSawError(false)
		, bSawMediaOpened(false)
		, bSawMediaOpenFailed(false)
		, bSawSeekCompleted(false)
		, Options(InOptions)
	{
		if (InMediaSource)
		{
			URL = InMediaSource->GetUrl();

			InMediaPlayer->OnMediaEvent().AddRaw(this, &FLatentOpenMediaSourceAction::HandleMediaPlayerEvent);
			if (!InMediaPlayer->OpenSourceWithOptions(InMediaSource, InOptions))
			{
				UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Failed initial open: %ls", *MediaUtils::RedactURL(URL));
				bSawError = true;
			}
		}
		else
		{
			UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Failed initial open because no media source given");
			bSawError = true;
		}
	}

	virtual ~FLatentOpenMediaSourceAction()
	{
		UnregisterMediaEvent();
	}

	void UnregisterMediaEvent()
	{
		if (MediaPlayer.IsValid())
		{
			MediaPlayer->OnMediaEvent().RemoveAll(this);
		}
	}

	void HandleMediaPlayerEvent(EMediaEvent Event)
	{
		UE_LOGF(LogMediaAssets, Verbose, "Open Media Latent: Saw event: %ls", *MediaUtils::EventToString(Event));

		switch (Event)
		{
		case EMediaEvent::MediaOpened:
			bSawMediaOpened = true;
			break;
		case EMediaEvent::MediaOpenFailed:
			bSawMediaOpenFailed = true;
			break;
		case EMediaEvent::SeekCompleted:
			bSawSeekCompleted = true;
			break;
		}
	}

	void FailedOperation(FLatentResponse& Response)
	{
		OutSuccess = false;
		Response.FinishAndTriggerIf(true, ExecutionFunction, OutputLink, CallbackTarget);
	}

	virtual void UpdateOperation(FLatentResponse& Response) override
	{
		if (bSawMediaOpenFailed)
		{
			UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Saw media open failed event. %ls", *MediaUtils::RedactURL(URL));
			FailedOperation(Response);
			return;
		}

		if (!MediaPlayer.IsValid() || MediaPlayer.IsStale())
		{
			UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Media player object was deleted. %ls", *MediaUtils::RedactURL(URL));
			FailedOperation(Response);
			return;
		}

		if (bSawError || MediaPlayer->HasError())
		{
			UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Media player is in Error state. %ls", *MediaUtils::RedactURL(URL));
			FailedOperation(Response);
			return;
		}

		if (MediaPlayer->IsClosed())
		{
			UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Media player is closed. %ls", *MediaUtils::RedactURL(URL));
			FailedOperation(Response);
			return;
		}

		if (MediaPlayer->IsPreparing())
		{
			UE_LOGF(LogMediaAssets, Verbose, "Open Media Latent: Is preparing ...");
		}
		else if (MediaPlayer->IsReady())
		{
			UE_LOGF(LogMediaAssets, Verbose, "Open Media Latent: IsReady() ... %ls", *MediaUtils::RedactURL(URL));

			if (bSawMediaOpened)
			{
				if (!Options.SeekTime.IsZero())
				{
					if (bSawSeekCompleted)
					{
						UE_LOGF(LogMediaAssets, Verbose,
							"Latent media open completed after seek (Url=%ls, Player=%ls)",
							*MediaUtils::RedactURL(URL), *MediaPlayer->GetGuid().ToString());
						OutSuccess = true;
						Response.FinishAndTriggerIf(true, ExecutionFunction, OutputLink, CallbackTarget);
						return;
					}
					else
					{
						if (Options.SeekTime < FTimespan::FromSeconds(0) || Options.SeekTime > MediaPlayer->GetDuration())
						{
							UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Media player seeking to time out of bounds. Seek: %ls, Duration: %ls, URL: %ls",
								*Options.SeekTime.ToString(), *MediaPlayer->GetDuration().ToString(), *MediaUtils::RedactURL(URL));
							FailedOperation(Response);
							return;
						}
						UE_LOGF(LogMediaAssets, Verbose, "Open Media Latent: Waiting for seek completed event ...");
					}
				}
				else
				{
					UE_LOGF(LogMediaAssets, Verbose,
						"Latent media open completed (Url=%ls, Player=%ls)",
						*MediaUtils::RedactURL(URL), *MediaPlayer->GetGuid().ToString());
					OutSuccess = true;
					Response.FinishAndTriggerIf(true, ExecutionFunction, OutputLink, CallbackTarget);
					return;
				}
			}
			else
			{
				UE_LOGF(LogMediaAssets, Verbose, "Open Media Latent: Waiting for opened event ...");
			}
		}
		else
		{
			UE_LOGF(LogMediaAssets, Verbose, "Open Media Latent: Waiting for IsReady() ...");
		}

		// Timed out
		TimeRemaining -= Response.ElapsedTime();
		if (TimeRemaining <= 0.0f)
		{
			UE_LOGF(LogMediaAssets, Warning, "Open Media Latent: Timed out. %ls", *MediaUtils::RedactURL(URL));
			FailedOperation(Response);
			return;
		}
	}

#if WITH_EDITOR
	// Returns a human readable description of the latent operation's current state
	virtual FString GetDescription() const override
	{
		return FString::Printf(TEXT("Opening Media: %s"), *URL);
	}
#endif
};

void UMediaPlayer::OpenSourceLatent(const UObject* WorldContextObject, FLatentActionInfo LatentInfo, UMediaSource* MediaSource, const FMediaPlayerOptions& Options, bool& bSuccess)
{
	bSuccess = false;

	if (UWorld* World = GEngine->GetWorldFromContextObject(WorldContextObject, EGetWorldErrorMode::LogAndReturnNull))
	{
		FLatentActionManager& LatentManager = World->GetLatentActionManager();
		if (LatentManager.FindExistingAction<FLatentOpenMediaSourceAction>(LatentInfo.CallbackTarget, LatentInfo.UUID) == nullptr)
		{
			FLatentOpenMediaSourceAction* NewAction = new FLatentOpenMediaSourceAction(LatentInfo, this, MediaSource, Options, bSuccess);
			LatentManager.AddNewAction(LatentInfo.CallbackTarget, LatentInfo.UUID, NewAction);
		}
	}
}

// --------------------------------------------------------------------------------------------------------------------------------------------------------------
// --------------------------------------------------------------------------------------------------------------------------------------------------------------

FMediaPlayerProxy::FMediaPlayerProxy(UMediaPlayer* Player)
{
	PlayerFacade = Player->GetPlayerFacade();
	TypeHash = GetTypeHash(Player);
}

FMediaPlayerProxy::FMediaPlayerProxy(const FMediaPlayerProxy& Other) = default;

FMediaPlayerProxy::~FMediaPlayerProxy()
{
}
