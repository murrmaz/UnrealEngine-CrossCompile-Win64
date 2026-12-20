// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Blueprint/ScriptExceptionCapture.h"
#include "Containers/UnrealString.h"
#include "HAL/PlatformProperties.h"
#include "IMediaCache.h"
#include "IMediaControls.h"
#include "IMediaModule.h"
#include "IMediaPlayer.h"
#include "IMediaPlayerFactory.h"
#include "IMediaTracks.h"
#include "IMediaView.h"
#include "Math/Range.h"
#include "Math/RangeSet.h"
#include "MediaPlayer.h"
#include "MediaSamples.h"
#include "Misc/Guid.h"
#include "Misc/Timespan.h"
#include "Modules/ModuleManager.h"
#include "StreamMediaSource.h"
#include "Templates/Function.h"
#include "UObject/Package.h"


namespace UE::MediaAssets::Tests::CacheState
{
	/** No real player plugin accepts this scheme, so only the fake factory can open it. */
	const FString FakeUrl(TEXT("cachestatetest://clip"));
	const FName FakePlayerName(TEXT("CacheStateTestPlayer"));

	/** A player that opens anything, reports fixed Loaded ranges and no Pending ones, and does not report Loading. */
	class FFakeCachePlayer
		: public IMediaPlayer
		, public IMediaCache
		, public IMediaControls
		, public IMediaTracks
		, public IMediaView
	{
	public:

		explicit FFakeCachePlayer(const FGuid& InPluginGuid)
			: PluginGuid(InPluginGuid)
		{
		}

		// IMediaCache

		virtual bool QueryCacheState(EMediaCacheState State, TRangeSet<FTimespan>& OutTimeRanges) const override
		{
			if (State == EMediaCacheState::Loaded)
			{
				// Out of order, two touch and one is empty, so the caller has to sort and drop it, and gets the others merged.
				OutTimeRanges.Add(TRange<FTimespan>(FTimespan::FromSeconds(4.0), FTimespan::FromSeconds(5.0)));
				OutTimeRanges.Add(TRange<FTimespan>(FTimespan::FromSeconds(1.0), FTimespan::FromSeconds(2.0)));
				OutTimeRanges.Add(TRange<FTimespan>(FTimespan::FromSeconds(2.0), FTimespan::FromSeconds(2.5)));
				OutTimeRanges.Add(TRange<FTimespan>(FTimespan::FromSeconds(7.0), FTimespan::FromSeconds(7.0)));
				return true;
			}
			return State == EMediaCacheState::Pending;
		}

		// IMediaPlayer

		using IMediaPlayer::Open;

		virtual void Close() override
		{
			Url.Empty();
		}

		virtual IMediaCache& GetCache() override
		{
			return *this;
		}

		virtual IMediaControls& GetControls() override
		{
			return *this;
		}

		virtual FString GetInfo() const override
		{
			return FString();
		}

		virtual FGuid GetPlayerPluginGUID() const override
		{
			return PluginGuid;
		}

		virtual IMediaSamples& GetSamples() override
		{
			return Samples;
		}

		virtual IMediaTracks& GetTracks() override
		{
			return *this;
		}

		virtual FString GetUrl() const override
		{
			return Url;
		}

		virtual IMediaView& GetView() override
		{
			return *this;
		}

		virtual bool Open(const FString& InUrl, const IMediaOptions* Options) override
		{
			Url = InUrl;
			return true;
		}

		virtual bool Open(const TSharedRef<FArchive, ESPMode::ThreadSafe>& Archive, const FString& OriginalUrl, const IMediaOptions* Options) override
		{
			return false;
		}

		// IMediaControls

		virtual bool CanControl(EMediaControl Control) const override
		{
			return false;
		}

		virtual FTimespan GetDuration() const override
		{
			return FTimespan::FromSeconds(10.0);
		}

		virtual float GetRate() const override
		{
			return 0.0f;
		}

		virtual EMediaState GetState() const override
		{
			return Url.IsEmpty() ? EMediaState::Closed : EMediaState::Stopped;
		}

		virtual EMediaStatus GetStatus() const override
		{
			return EMediaStatus::None;
		}

		virtual TRangeSet<float> GetSupportedRates(EMediaRateThinning Thinning) const override
		{
			return TRangeSet<float>();
		}

		virtual FTimespan GetTime() const override
		{
			return FTimespan::Zero();
		}

		virtual bool IsLooping() const override
		{
			return false;
		}

		virtual bool Seek(const FTimespan& Time) override
		{
			return false;
		}

		virtual bool SetLooping(bool Looping) override
		{
			return false;
		}

		virtual bool SetRate(float Rate) override
		{
			return false;
		}

		// IMediaTracks

		virtual bool GetAudioTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaAudioTrackFormat& OutFormat) const override
		{
			return false;
		}

		virtual int32 GetNumTracks(EMediaTrackType TrackType) const override
		{
			return 0;
		}

		virtual int32 GetNumTrackFormats(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return 0;
		}

		virtual int32 GetSelectedTrack(EMediaTrackType TrackType) const override
		{
			return INDEX_NONE;
		}

		virtual FText GetTrackDisplayName(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return FText::GetEmpty();
		}

		virtual int32 GetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return INDEX_NONE;
		}

		virtual FString GetTrackLanguage(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return FString();
		}

		virtual FString GetTrackName(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return FString();
		}

		virtual bool GetVideoTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaVideoTrackFormat& OutFormat) const override
		{
			return false;
		}

		virtual bool SelectTrack(EMediaTrackType TrackType, int32 TrackIndex) override
		{
			return false;
		}

		virtual bool SetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex, int32 FormatIndex) override
		{
			return false;
		}

	private:

		FGuid PluginGuid;
		FMediaSamples Samples;
		FString Url;
	};

	/** Creates FFakeCachePlayer for FakeUrl and refuses everything else. */
	class FFakeCachePlayerFactory : public IMediaPlayerFactory
	{
	public:

		FFakeCachePlayerFactory()
			: Guid(FGuid::NewGuid())
		{
			Platforms.Add(FString(FPlatformProperties::IniPlatformName()));
		}

		virtual bool CanPlayUrl(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const override
		{
			return Url == FakeUrl;
		}

		virtual int32 GetPlayabilityConfidenceScore(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const override
		{
			return Url == FakeUrl ? 100 : 0;
		}

		virtual TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe> CreatePlayer(IMediaEventSink& EventSink) override
		{
			return MakeShared<FFakeCachePlayer, ESPMode::ThreadSafe>(Guid);
		}

		virtual FText GetDisplayName() const override
		{
			return FText::FromName(FakePlayerName);
		}

		virtual FName GetPlayerName() const override
		{
			return FakePlayerName;
		}

		virtual FGuid GetPlayerPluginGUID() const override
		{
			return Guid;
		}

		virtual const TArray<FString>& GetSupportedPlatforms() const override
		{
			return Platforms;
		}

		virtual bool SupportsFeature(EMediaFeature Feature) const override
		{
			return false;
		}

	private:

		FGuid Guid;
		TArray<FString> Platforms;
	};

	/** Runs Call in a script frame, as a Python or MCP call does, and returns the errors it raised. */
	FString CaptureRaisedErrors(TFunction<void()>&& Call)
	{
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext(MoveTemp(Call));
		return Capture.GetCapturedMessage();
	}
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaPlayerCacheStateTest, "System.Media.Assets.MediaPlayer.CacheState", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)


bool FMediaPlayerCacheStateTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaAssets::Tests::CacheState;

	IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>("Media");
	if (!MediaModule)
	{
		AddError(TEXT("The Media module is not loaded."));
		return false;
	}

	FFakeCachePlayerFactory Factory;
	MediaModule->RegisterPlayerFactory(Factory);

	UMediaPlayer* MediaPlayer = NewObject<UMediaPlayer>(GetTransientPackage());
	UStreamMediaSource* Source = NewObject<UStreamMediaSource>(GetTransientPackage());
	Source->StreamUrl = FakeUrl;

	// A raise is also logged, so each is declared to keep the run free of unexpected errors.
	AddExpectedErrorPlain(TEXT("has no media open"), EAutomationExpectedErrorFlags::Contains, 4);
	AddExpectedErrorPlain(TEXT("CacheStateTestPlayer does not report the Loading cache state"), EAutomationExpectedErrorFlags::Contains, 1);

	FString RaisedErrors = CaptureRaisedErrors([MediaPlayer]() { MediaPlayer->GetCacheTimeRanges(EMediaPlayerCacheState::Loaded); });
	TestTrue(TEXT("Without open media, GetCacheTimeRanges raises"), RaisedErrors.Contains(TEXT("has no media open")));
	RaisedErrors = CaptureRaisedErrors([MediaPlayer]() { MediaPlayer->GetSupportedCacheStates(); });
	TestTrue(TEXT("Without open media, GetSupportedCacheStates raises"), RaisedErrors.Contains(TEXT("has no media open")));

	if (!MediaPlayer->OpenSource(Source) || MediaPlayer->GetPlayerName() != FakePlayerName)
	{
		AddError(TEXT("The fake player did not open the fake URL."));
	}
	else
	{
		TArray<EMediaPlayerCacheState> States;
		TArray<FMediaPlayerTimeRange> Loaded;
		TArray<FMediaPlayerTimeRange> Pending;
		RaisedErrors = CaptureRaisedErrors([MediaPlayer, &States, &Loaded, &Pending]()
			{
				States = MediaPlayer->GetSupportedCacheStates();
				Loaded = MediaPlayer->GetCacheTimeRanges(EMediaPlayerCacheState::Loaded);
				Pending = MediaPlayer->GetCacheTimeRanges(EMediaPlayerCacheState::Pending);
			});
		TestTrue(TEXT("Querying reported states raises nothing"), RaisedErrors.IsEmpty());

		TestTrue(TEXT("Pending and Loaded are the supported states"), States == TArray<EMediaPlayerCacheState>({ EMediaPlayerCacheState::Pending, EMediaPlayerCacheState::Loaded }));

		// The touching 1-2 s and 2-2.5 s ranges merge, the empty 7-7 s range is dropped, and the result is in time order.
		if (TestEqual(TEXT("Two loaded ranges"), Loaded.Num(), 2))
		{
			TestTrue(TEXT("First range starts at 1 s"), Loaded[0].Start == FTimespan::FromSeconds(1.0));
			TestTrue(TEXT("First range ends at 2.5 s"), Loaded[0].End == FTimespan::FromSeconds(2.5));
			TestTrue(TEXT("Second range starts at 4 s"), Loaded[1].Start == FTimespan::FromSeconds(4.0));
			TestTrue(TEXT("Second range ends at 5 s"), Loaded[1].End == FTimespan::FromSeconds(5.0));
		}
		TestTrue(TEXT("A reported state with no samples gives an empty list"), Pending.IsEmpty());

		RaisedErrors = CaptureRaisedErrors([MediaPlayer]() { MediaPlayer->GetCacheTimeRanges(EMediaPlayerCacheState::Loading); });
		TestTrue(TEXT("A state the player does not report raises"), RaisedErrors.Contains(TEXT("CacheStateTestPlayer does not report the Loading cache state")));

		MediaPlayer->Close();
		RaisedErrors = CaptureRaisedErrors([MediaPlayer]() { MediaPlayer->GetCacheTimeRanges(EMediaPlayerCacheState::Loaded); });
		TestTrue(TEXT("After Close, GetCacheTimeRanges raises"), RaisedErrors.Contains(TEXT("has no media open")));
		RaisedErrors = CaptureRaisedErrors([MediaPlayer]() { MediaPlayer->GetSupportedCacheStates(); });
		TestTrue(TEXT("After Close, GetSupportedCacheStates raises"), RaisedErrors.Contains(TEXT("has no media open")));
	}

	// The facade keeps the fake player until garbage collection and finds its name through the factory, so retire it before the factory goes.
	MediaPlayer->CleanUpBeforeDestroy();
	MediaPlayer->MarkAsGarbage();
	MediaModule->UnregisterPlayerFactory(Factory);

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
