// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Containers/Map.h"
#include "Containers/UnrealString.h"
#include "FileMediaSource.h"
#include "IMediaBinarySample.h"
#include "IMediaControls.h"
#include "IMediaEventSink.h"
#include "IMediaModule.h"
#include "IMediaOptions.h"
#include "IMediaOverlaySample.h"
#include "IMediaPlayer.h"
#include "IMediaPlayerLifecycleManager.h"
#include "IMediaTimeSource.h"
#include "IMediaTracks.h"
#include "Internationalization/Text.h"
#include "Math/IntPoint.h"
#include "Math/Range.h"
#include "MediaPlayer.h"
#include "MediaPlayerFacade.h"
#include "MediaPlayerOptions.h"
#include "MediaPlaylist.h"
#include "MediaSampleSink.h"
#include "MediaSoundComponent.h"
#include "MediaSource.h"
#include "MediaTexture.h"
#include "Misc/EnumClassFlags.h"
#include "Misc/Guid.h"
#include "Misc/Timespan.h"
#include "Misc/Variant.h"
#include "Sound/SoundClass.h"
#include "StreamMediaSource.h"
#include "Templates/SharedPointer.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/NameTypes.h"

#include <type_traits>

/**
 * The media framework members that game code outside the engine calls, each written as that code calls it. Nothing here
 * runs: a member that is removed, renamed, or changed so that such a call no longer compiles or no longer gives a value
 * of the expected type fails the build of this file. A change that keeps those calls valid (a new defaulted parameter,
 * a new overload) passes.
 *
 * When this file stops compiling, the change breaks code this module cannot see. Keep the member, or deprecate it for
 * the usual period, before changing a line here.
 */
#define UE_MEDIA_CONTRACT(ExpectedType, Expression) \
	static_assert(std::is_convertible_v<decltype(Expression), ExpectedType>, "Media framework API contract: " #Expression " must stay callable this way and give " #ExpectedType)

namespace UE::MediaAssets::Tests::Contract::Api
{
	using FFacadeRef = TSharedRef<FMediaPlayerFacade, ESPMode::ThreadSafe>;
	using FLifecycleDelegate = IMediaPlayerLifecycleManagerDelegate;
	using FFacadePtr = TSharedPtr<FMediaPlayerFacade, ESPMode::ThreadSafe>;
	using FPlayerPtr = TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe>;
	using FDataContainerPtr = TSharedPtr<IMediaOptions::FDataContainer, ESPMode::ThreadSafe>;
	using FMetadataItems = TMap<FString, FMediaMetadataItemsBPT>;

	// UMediaPlayer: open and close
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().OpenSource(DeclVal<UMediaSource*>()));
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().OpenSourceWithOptions(DeclVal<UMediaSource*>(), DeclVal<const FMediaPlayerOptions&>()));
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().OpenUrl(DeclVal<const FString&>()));
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaPlayer&>().Close());

	// UMediaPlayer: transport
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().Play());
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().Pause());
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().Seek(DeclVal<const FTimespan&>()));
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().SetRate(1.0f));
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().SetLooping(true));

	// UMediaPlayer: state
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsPlaying());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsPreparing());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsReady());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().HasError());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsPaused());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsClosed());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsConnecting());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsLooping());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().IsBuffering());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaPlayer&>().SupportsSeeking());

	// UMediaPlayer: time
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const UMediaPlayer&>().GetTime());
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const UMediaPlayer&>().GetDuration());
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const UMediaPlayer&>().GetDisplayTime());
	UE_MEDIA_CONTRACT(float, DeclVal<const UMediaPlayer&>().GetRate());
	UE_MEDIA_CONTRACT(TRange<FTimespan>, DeclVal<UMediaPlayer&>().GetPlaybackTimeRange(EMediaTimeRangeType::Current));

	// UMediaPlayer: identity
	UE_MEDIA_CONTRACT(const FString&, DeclVal<const UMediaPlayer&>().GetUrl());
	UE_MEDIA_CONTRACT(FName, DeclVal<const UMediaPlayer&>().GetPlayerName());
	UE_MEDIA_CONTRACT(const FGuid&, DeclVal<UMediaPlayer&>().GetGuid());
	UE_MEDIA_CONTRACT(FText, DeclVal<const UMediaPlayer&>().GetMediaName());

	// UMediaPlayer: tracks and media information
	UE_MEDIA_CONTRACT(int32, DeclVal<const UMediaPlayer&>().GetSelectedTrack(EMediaPlayerTrack::Video));
	UE_MEDIA_CONTRACT(int32, DeclVal<const UMediaPlayer&>().GetTrackFormat(EMediaPlayerTrack::Video, 0));
	UE_MEDIA_CONTRACT(bool, DeclVal<UMediaPlayer&>().SetTrackFormat(EMediaPlayerTrack::Video, 0, 0));
	UE_MEDIA_CONTRACT(FIntPoint, DeclVal<const UMediaPlayer&>().GetVideoTrackDimensions(0, 0));
	UE_MEDIA_CONTRACT(float, DeclVal<const UMediaPlayer&>().GetVideoTrackFrameRate(0, 0));
	UE_MEDIA_CONTRACT(FVariant, DeclVal<const UMediaPlayer&>().GetMediaInfo(DeclVal<FName>()));
	UE_MEDIA_CONTRACT(FMetadataItems, DeclVal<const UMediaPlayer&>().GetMediaMetadataItems());

	// UMediaPlayer: playlist
	UE_MEDIA_CONTRACT(UMediaPlaylist*, DeclVal<const UMediaPlayer&>().GetPlaylist());
	UE_MEDIA_CONTRACT(int32, DeclVal<const UMediaPlayer&>().GetPlaylistIndex());
	UE_MEDIA_CONTRACT(UMediaSource*, DeclVal<UMediaPlaylist&>().Get(0));

	// UMediaPlayer: events
	UE_MEDIA_CONTRACT(UMediaPlayer::FOnMediaEvent&, DeclVal<UMediaPlayer&>().OnMediaEvent());
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnEndReached);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaOpened, DeclVal<UMediaPlayer&>().OnMediaOpened);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnPlaybackResumed);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnPlaybackSuspended);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnMediaClosed);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaOpenFailed, DeclVal<UMediaPlayer&>().OnMediaOpenFailed);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnSeekCompleted);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnBufferingStart);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnBufferingCompleted);
	UE_MEDIA_CONTRACT(FOnMediaPlayerMediaEvent, DeclVal<UMediaPlayer&>().OnMetadataChanged);
	UE_MEDIA_CONTRACT(void, DeclVal<FOnMediaPlayerMediaEvent&>().Broadcast());
	UE_MEDIA_CONTRACT(void, DeclVal<FOnMediaPlayerMediaOpened&>().Broadcast(DeclVal<FString>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FOnMediaPlayerMediaOpenFailed&>().Broadcast(DeclVal<FString>()));

	// UMediaPlayer: other
	UE_MEDIA_CONTRACT(FFacadeRef, DeclVal<const UMediaPlayer&>().GetPlayerFacade());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaPlayer&>().UnregisterWithMediaModule());

	// FMediaPlayerFacade, used directly
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const FMediaPlayerFacade&>().GetDuration());
	UE_MEDIA_CONTRACT(FPlayerPtr, DeclVal<const FMediaPlayerFacade&>().GetPlayer());
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const FMediaPlayerFacade&>().GetTime());
	UE_MEDIA_CONTRACT(FMediaTimeStamp, DeclVal<const FMediaPlayerFacade&>().GetTimeStamp());
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const FMediaPlayerFacade&>().GetLastAudioRenderedSampleTime());
	UE_MEDIA_CONTRACT(TRange<FMediaTimeStamp>, DeclVal<const FMediaPlayerFacade&>().GetLastProcessedVideoSampleTimeRange());
	UE_MEDIA_CONTRACT(TRange<FTimespan>, DeclVal<const FMediaPlayerFacade&>().GetPlaybackTimeRange(EMediaTimeRangeType::Current));
	UE_MEDIA_CONTRACT(float, DeclVal<const FMediaPlayerFacade&>().GetRate());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsPlaying());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsPaused());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsClosed());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsLooping());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsSeeking());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsPreparing());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsBuffering());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().IsConnecting());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FMediaPlayerFacade&>().HasError());
	UE_MEDIA_CONTRACT(const FGuid&, DeclVal<FMediaPlayerFacade&>().GetGuid());
	UE_MEDIA_CONTRACT(FName, DeclVal<const FMediaPlayerFacade&>().GetPlayerName());
	UE_MEDIA_CONTRACT(const FString&, DeclVal<const FMediaPlayerFacade&>().GetUrl());
	UE_MEDIA_CONTRACT(bool, DeclVal<FMediaPlayerFacade&>().Seek(DeclVal<const FTimespan&>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FMediaPlayerFacade&>().Close());
	UE_MEDIA_CONTRACT(void, DeclVal<FMediaPlayerFacade&>().SetAreEventsSafeForAnyThread(true));
	UE_MEDIA_CONTRACT(void, DeclVal<FMediaPlayerFacade&>().AddMetadataSampleSink(DeclVal<const TSharedRef<FMediaBinarySampleSink, ESPMode::ThreadSafe>&>()));
	UE_MEDIA_CONTRACT(FDelegateHandle, DeclVal<FMediaPlayerFacade&>().OnMediaEvent().AddLambda([](EMediaEvent) {}));

	// Native player interfaces
	UE_MEDIA_CONTRACT(IMediaControls&, DeclVal<IMediaPlayer&>().GetControls());
	UE_MEDIA_CONTRACT(FText, DeclVal<const IMediaPlayer&>().GetMediaName());
	UE_MEDIA_CONTRACT(FString, DeclVal<const IMediaPlayer&>().GetInfo());
	UE_MEDIA_CONTRACT(bool, DeclVal<IMediaPlayer&>().SetOutputProtectionLevel(EMediaTrackType::Video, EMediaObscureOutputLevel::Off));
	UE_MEDIA_CONTRACT(void, DeclVal<IMediaEventSink&>().ReceiveMediaEvent(EMediaEvent::MediaOpened));
	UE_MEDIA_CONTRACT(FName, DeclVal<const IMediaOptions&>().GetDesiredPlayerName());
	UE_MEDIA_CONTRACT(bool, DeclVal<const IMediaOptions&>().GetMediaOption(DeclVal<const FName&>(), false));
	UE_MEDIA_CONTRACT(double, DeclVal<const IMediaOptions&>().GetMediaOption(DeclVal<const FName&>(), 0.0));
	UE_MEDIA_CONTRACT(int64, DeclVal<const IMediaOptions&>().GetMediaOption(DeclVal<const FName&>(), int64(0)));
	UE_MEDIA_CONTRACT(FString, DeclVal<const IMediaOptions&>().GetMediaOption(DeclVal<const FName&>(), DeclVal<const FString&>()));
	UE_MEDIA_CONTRACT(FText, DeclVal<const IMediaOptions&>().GetMediaOption(DeclVal<const FName&>(), DeclVal<const FText&>()));
	UE_MEDIA_CONTRACT(FDataContainerPtr,
		DeclVal<const IMediaOptions&>().GetMediaOption(DeclVal<const FName&>(), DeclVal<const FDataContainerPtr&>()));
	UE_MEDIA_CONTRACT(bool, DeclVal<const IMediaOptions&>().HasMediaOption(DeclVal<const FName&>()));

	// Player lifecycle manager
	UE_MEDIA_CONTRACT(void, DeclVal<IMediaModule&>().SetPlayerLifecycleManagerDelegate(DeclVal<FLifecycleDelegate*>()));
	UE_MEDIA_CONTRACT(FLifecycleDelegate*, DeclVal<IMediaModule&>().GetPlayerLifecycleManagerDelegate());
	UE_MEDIA_CONTRACT(bool, DeclVal<FLifecycleDelegate&>().OnMediaPlayerOpen(DeclVal<FLifecycleDelegate::IControlRef>(), DeclVal<FLifecycleDelegate::IOpenRequestRef>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FLifecycleDelegate&>().OnMediaPlayerCreated(DeclVal<FLifecycleDelegate::IControlRef>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FLifecycleDelegate&>().OnMediaPlayerCreateFailed(DeclVal<FLifecycleDelegate::IControlRef>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FLifecycleDelegate&>().OnMediaPlayerClosed(DeclVal<FLifecycleDelegate::IControlRef>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FLifecycleDelegate&>().OnMediaPlayerDestroyed(DeclVal<FLifecycleDelegate::IControlRef>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FLifecycleDelegate&>().OnMediaPlayerResourcesReleased(DeclVal<FLifecycleDelegate::IControlRef>(), uint32(FLifecycleDelegate::ResourceFlags_All)));
	UE_MEDIA_CONTRACT(uint64, DeclVal<const FLifecycleDelegate::IControl&>().GetMediaPlayerInstanceID());
	UE_MEDIA_CONTRACT(FFacadePtr, DeclVal<const FLifecycleDelegate::IControl&>().GetFacade());
	UE_MEDIA_CONTRACT(bool, DeclVal<FLifecycleDelegate::IControl&>().SubmitOpenRequest(DeclVal<FLifecycleDelegate::IOpenRequestRef>()));
	UE_MEDIA_CONTRACT(const FString&, DeclVal<const FLifecycleDelegate::IOpenRequest&>().GetUrl());
	UE_MEDIA_CONTRACT(const IMediaOptions*, DeclVal<const FLifecycleDelegate::IOpenRequest&>().GetOptions());
	UE_MEDIA_CONTRACT(bool, DeclVal<const FLifecycleDelegate::IOpenRequest&>().WillUseNewResources(uint32(FLifecycleDelegate::ResourceFlags_Decoder)));

	// Events, states and status flags that game code switches on
	static_assert(EMediaEvent::MediaOpened != EMediaEvent::MediaOpenFailed && EMediaEvent::MediaClosed != EMediaEvent::MediaConnecting);
	static_assert(EMediaEvent::PlaybackEndReached != EMediaEvent::PlaybackResumed && EMediaEvent::PlaybackSuspended != EMediaEvent::SeekCompleted);
	static_assert(EMediaEvent::MediaBuffering != EMediaEvent::MediaBufferingComplete && EMediaEvent::TracksChanged != EMediaEvent::MetadataChanged);
	static_assert(EMediaState::Closed != EMediaState::Error && EMediaState::Paused != EMediaState::Playing && EMediaState::Preparing != EMediaState::Stopped);
	static_assert(EMediaStatus::None != EMediaStatus::Buffering && EMediaStatus::None != EMediaStatus::Connecting
		&& !EnumHasAnyFlags(EMediaStatus::Buffering, EMediaStatus::Connecting));

	// Sound and texture sinks
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().SetMediaPlayer(DeclVal<UMediaPlayer*>()));
	UE_MEDIA_CONTRACT(UMediaPlayer*, DeclVal<const UMediaSoundComponent&>().GetMediaPlayer());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().UpdatePlayer());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().AddClockSink());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().RemoveClockSink());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().Activate());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().Activate(true));
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaSoundComponent&>().Deactivate());
	UE_MEDIA_CONTRACT(USoundClass*, DeclVal<UMediaSoundComponent&>().SoundClass);
	static_assert(EMediaSoundChannels::Mono != EMediaSoundChannels::Stereo && EMediaSoundChannels::Stereo != EMediaSoundChannels::Surround
		&& EMediaSoundChannels::Mono != EMediaSoundChannels::Surround);
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaTexture&>().SetMediaPlayer(DeclVal<UMediaPlayer*>()));
	UE_MEDIA_CONTRACT(UMediaPlayer*, DeclVal<const UMediaTexture&>().GetMediaPlayer());
	UE_MEDIA_CONTRACT(void, DeclVal<UMediaTexture&>().UpdateResource());
	UE_MEDIA_CONTRACT(int32, DeclVal<const UMediaTexture&>().GetTextureNumMips());
	UE_MEDIA_CONTRACT(float, DeclVal<const UMediaTexture&>().GetSurfaceWidth());
	UE_MEDIA_CONTRACT(float, DeclVal<const UMediaTexture&>().GetSurfaceHeight());

	// Media sources. Game code derives from UStreamMediaSource, so it is also an IMediaOptions it can override.
	UE_MEDIA_CONTRACT(FString, DeclVal<const UMediaSource&>().GetUrl());
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaSource&>().GetMediaOption(DeclVal<const FName&>(), false));
	UE_MEDIA_CONTRACT(int64, DeclVal<const UMediaSource&>().GetMediaOption(DeclVal<const FName&>(), int64(0)));
	UE_MEDIA_CONTRACT(FString, DeclVal<const UMediaSource&>().GetMediaOption(DeclVal<const FName&>(), DeclVal<const FString&>()));
	UE_MEDIA_CONTRACT(bool, DeclVal<const UMediaSource&>().HasMediaOption(DeclVal<const FName&>()));
	UE_MEDIA_CONTRACT(const IMediaOptions*, DeclVal<const UStreamMediaSource*>());
	UE_MEDIA_CONTRACT(UMediaSource*, DeclVal<UStreamMediaSource*>());
	UE_MEDIA_CONTRACT(FString, DeclVal<UStreamMediaSource&>().StreamUrl);
	UE_MEDIA_CONTRACT(void, DeclVal<UFileMediaSource&>().SetFilePath(DeclVal<const FString&>()));

	// Player options
	UE_MEDIA_CONTRACT(EMediaPlayerOptionBooleanOverride, DeclVal<FMediaPlayerOptions&>().PlayOnOpen);
	UE_MEDIA_CONTRACT(EMediaPlayerOptionBooleanOverride, DeclVal<FMediaPlayerOptions&>().Loop);
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<FMediaPlayerOptions&>().SeekTime);
	UE_MEDIA_CONTRACT(EMediaPlayerOptionSeekTimeType, DeclVal<FMediaPlayerOptions&>().SeekTimeType);
	UE_MEDIA_CONTRACT(EMediaPlayerOptionTrackSelectMode, DeclVal<FMediaPlayerOptions&>().TrackSelection);
	UE_MEDIA_CONTRACT(FMediaPlayerTrackOptions, DeclVal<FMediaPlayerOptions&>().Tracks);
	UE_MEDIA_CONTRACT(int32, DeclVal<FMediaPlayerTrackOptions&>().Audio);
	UE_MEDIA_CONTRACT(int32, DeclVal<FMediaPlayerTrackOptions&>().Video);
	UE_MEDIA_CONTRACT(int32, DeclVal<FMediaPlayerTrackOptions&>().Subtitle);
	UE_MEDIA_CONTRACT(int32, DeclVal<FMediaPlayerTrackOptions&>().Caption);
	static_assert(EMediaPlayerOptionBooleanOverride::UseMediaPlayerSetting != EMediaPlayerOptionBooleanOverride::Enabled
		&& EMediaPlayerOptionBooleanOverride::Enabled != EMediaPlayerOptionBooleanOverride::Disabled);
	static_assert(EMediaPlayerOptionSeekTimeType::Ignored != EMediaPlayerOptionSeekTimeType::RelativeToStartTime);
	static_assert(EMediaPlayerOptionTrackSelectMode::UseMediaPlayerDefaults != EMediaPlayerOptionTrackSelectMode::UseTrackOptionIndices);

	// Sample sinks: timed metadata and subtitles
	static_assert(std::is_abstract_v<IMediaBinarySample> && std::is_abstract_v<IMediaOverlaySample>);
	UE_MEDIA_CONTRACT(FText, DeclVal<const IMediaOverlaySample&>().GetText());
	UE_MEDIA_CONTRACT(FMediaTimeStamp, DeclVal<const IMediaOverlaySample&>().GetTime());
	UE_MEDIA_CONTRACT(FTimespan, DeclVal<const IMediaOverlaySample&>().GetDuration());
	UE_MEDIA_CONTRACT(void, DeclVal<FMediaPlayerFacade&>().AddSubtitleSampleSink(DeclVal<const TSharedRef<FMediaOverlaySampleSink, ESPMode::ThreadSafe>&>()));
	UE_MEDIA_CONTRACT(void, DeclVal<FMediaPlayerFacade&>().AddCaptionSampleSink(DeclVal<const TSharedRef<FMediaOverlaySampleSink, ESPMode::ThreadSafe>&>()));
	static_assert(std::is_class_v<FMediaSampleSinkEventData>);
}

#undef UE_MEDIA_CONTRACT

#endif // WITH_DEV_AUTOMATION_TESTS
