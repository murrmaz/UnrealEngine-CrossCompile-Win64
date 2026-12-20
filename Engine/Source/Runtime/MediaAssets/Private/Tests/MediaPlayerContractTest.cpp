// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Containers/Array.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformProperties.h"
#include "HAL/PlatformTime.h"
#include "IMediaCache.h"
#include "IMediaClock.h"
#include "IMediaClockDriver.h"
#include "IMediaControls.h"
#include "IMediaEventSink.h"
#include "IMediaModule.h"
#include "IMediaOptions.h"
#include "IMediaPlayer.h"
#include "IMediaPlayerFactory.h"
#include "IMediaPlayerLifecycleManager.h"
#include "IMediaTicker.h"
#include "IMediaTracks.h"
#include "IMediaView.h"
#include "Logging/LogVerbosity.h"
#include "Math/Range.h"
#include "Math/RangeSet.h"
#include "MediaHelpers.h"
#include "MediaPlayer.h"
#include "MediaPlayerFacade.h"
#include "MediaPlayerOptions.h"
#include "MediaSamples.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Misc/Timespan.h"
#include "Modules/ModuleManager.h"
#include "StreamMediaSource.h"
#include "Tests/MediaPlayerEventRecorder.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"


namespace UE::MediaAssets::Tests::Contract
{
	/** No real player plug-in accepts this scheme, so only the fake factory can open these. */
	const FString FakeUrl(TEXT("mediacontracttest://clip"));
	/** Accepted by the fake player, which then reports that the media failed to open, as a player does for an unreachable stream. */
	const FString FakeUnreachableUrl(TEXT("mediacontracttest://unreachable"));
	const FName FakePlayerName(TEXT("MediaContractTestPlayer"));

	/**
	 * A V2-timing player that raises the events a real player raises for open, rate changes, seeks and close.
	 * It raises them from inside the call that causes them; the facade queues them until its next tick.
	 */
	class FFakeContractPlayer
		: public IMediaPlayer
		, public IMediaCache
		, public IMediaControls
		, public IMediaTracks
		, public IMediaView
	{
	public:

		FFakeContractPlayer(IMediaEventSink& InEventSink, const FGuid& InPluginGuid, bool bInFailOpen)
			: EventSink(InEventSink)
			, PluginGuid(InPluginGuid)
			, bFailOpen(bInFailOpen)
		{
		}

		/** What a player does when it plays past the end of media that doesn't loop. */
		void ReachEnd()
		{
			Rate = 0.0f;
			EventSink.ReceiveMediaEvent(EMediaEvent::PlaybackEndReached);
			EventSink.ReceiveMediaEvent(EMediaEvent::PlaybackSuspended);
		}

		// IMediaPlayer

		using IMediaPlayer::Open;

		virtual void Close() override
		{
			if (!Url.IsEmpty())
			{
				Url.Empty();
				Rate = 0.0f;
				EventSink.ReceiveMediaEvent(EMediaEvent::MediaClosed);
			}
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
			if (bFailOpen)
			{
				return false;
			}
			if (InUrl == FakeUnreachableUrl)
			{
				EventSink.ReceiveMediaEvent(EMediaEvent::MediaOpenFailed);
				return true;
			}
			Url = InUrl;
			EventSink.ReceiveMediaEvent(EMediaEvent::TracksChanged);
			EventSink.ReceiveMediaEvent(EMediaEvent::MediaOpened);
			return true;
		}

		virtual bool Open(const TSharedRef<FArchive, ESPMode::ThreadSafe>& Archive, const FString& OriginalUrl, const IMediaOptions* Options) override
		{
			return false;
		}

		virtual bool GetPlayerFeatureFlag(EFeatureFlag Flag) const override
		{
			return Flag == EFeatureFlag::UsePlaybackTimingV2 || Flag == EFeatureFlag::AllowShutdownOnClose;
		}

		// IMediaControls

		virtual bool CanControl(EMediaControl Control) const override
		{
			return Control == EMediaControl::Pause || Control == EMediaControl::Resume || Control == EMediaControl::Seek;
		}

		virtual FTimespan GetDuration() const override
		{
			return FTimespan::FromSeconds(10.0);
		}

		virtual float GetRate() const override
		{
			return Rate;
		}

		virtual EMediaState GetState() const override
		{
			if (Url.IsEmpty())
			{
				return EMediaState::Closed;
			}
			return (Rate != 0.0f) ? EMediaState::Playing : EMediaState::Stopped;
		}

		virtual EMediaStatus GetStatus() const override
		{
			return EMediaStatus::None;
		}

		virtual TRangeSet<float> GetSupportedRates(EMediaRateThinning Thinning) const override
		{
			TRangeSet<float> Rates;
			Rates.Add(TRange<float>::Inclusive(0.0f, 1.0f));
			return Rates;
		}

		virtual FTimespan GetTime() const override
		{
			return SeekTimes.IsEmpty() ? FTimespan::Zero() : SeekTimes.Last();
		}

		virtual bool IsLooping() const override
		{
			return bIsLooping;
		}

		virtual bool Seek(const FTimespan& Time) override
		{
			SeekTimes.Add(Time);
			EventSink.ReceiveMediaEvent(EMediaEvent::SeekCompleted);
			return true;
		}

		virtual bool SetLooping(bool bInLooping) override
		{
			bIsLooping = bInLooping;
			return true;
		}

		virtual bool SetRate(float InRate) override
		{
			if (Rate != InRate)
			{
				Rate = InRate;
				EventSink.ReceiveMediaEvent((Rate != 0.0f) ? EMediaEvent::PlaybackResumed : EMediaEvent::PlaybackSuspended);
			}
			return true;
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

		/** Every seek the facade asked for, in order. */
		TArray<FTimespan> SeekTimes;

	private:

		IMediaEventSink& EventSink;
		FGuid PluginGuid;
		FMediaSamples Samples;
		FString Url;
		float Rate = 0.0f;
		bool bIsLooping = false;
		bool bFailOpen = false;
	};

	/** Creates FFakeContractPlayer for the fake URLs and refuses everything else. Keeps the last player it created. */
	class FFakeContractPlayerFactory : public IMediaPlayerFactory
	{
	public:

		FFakeContractPlayerFactory()
			: Guid(FGuid::NewGuid())
		{
			Platforms.Add(FString(FPlatformProperties::IniPlatformName()));
		}

		virtual bool CanPlayUrl(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const override
		{
			return Url == FakeUrl || Url == FakeUnreachableUrl;
		}

		virtual int32 GetPlayabilityConfidenceScore(const FString& Url, const IMediaOptions* Options, TArray<FText>* OutWarnings, TArray<FText>* OutErrors) const override
		{
			return CanPlayUrl(Url, Options, OutWarnings, OutErrors) ? 100 : 0;
		}

		virtual TSharedPtr<IMediaPlayer, ESPMode::ThreadSafe> CreatePlayer(IMediaEventSink& EventSink) override
		{
			if (bCreateNoPlayer)
			{
				return nullptr;
			}
			++NumPlayersCreated;
			LastPlayer = MakeShared<FFakeContractPlayer, ESPMode::ThreadSafe>(EventSink, Guid, bPlayersFailOpen);
			return LastPlayer;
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

		TSharedPtr<FFakeContractPlayer, ESPMode::ThreadSafe> LastPlayer;
		int32 NumPlayersCreated = 0;

		/** The factory fails to create a player. */
		bool bCreateNoPlayer = false;
		/** The players it creates refuse to open. */
		bool bPlayersFailOpen = false;

	private:

		FGuid Guid;
		TArray<FString> Platforms;
	};

	/**
	 * Records every callback about one facade's players, and holds that facade's opens back until SubmitPendingOpen when
	 * asked to, as a lifecycle manager that waits for decoder resources does. Passes everything about other players on to
	 * the delegate it replaced, if any.
	 */
	class FRecordingLifecycleManagerDelegate : public IMediaPlayerLifecycleManagerDelegate
	{
	public:

		struct FCall
		{
			const TCHAR* Name;
			uint64 InstanceID;
			/** False when the facade was already gone, which is allowed for the callbacks that follow a close. */
			bool bHadFacade;
		};

		/** What the open request held when OnMediaPlayerOpen received it. */
		struct FOpenRequestContents
		{
			FString Url;
			const IMediaOptions* Options = nullptr;
			TOptional<FMediaPlayerOptions> PlayerOptions;
			IMediaPlayerFactory* PlayerFactory = nullptr;
			bool bWillCreateNewPlayer = false;
			bool bWillUseNewResources = false;
		};

		FRecordingLifecycleManagerDelegate(const FMediaPlayerFacade& InFacade, IMediaPlayerLifecycleManagerDelegate* InPreviousDelegate)
			: Facade(&InFacade)
			, PreviousDelegate(InPreviousDelegate)
		{
		}

		virtual bool OnMediaPlayerOpen(IControlRef Control, IOpenRequestRef OpenRequest) override
		{
			if (!Control.IsValid() || !OpenRequest.IsValid() || Control->GetFacade().Get() != Facade)
			{
				return PreviousDelegate && PreviousDelegate->OnMediaPlayerOpen(MoveTemp(Control), MoveTemp(OpenRequest));
			}

			InstanceIDs.Add(Control->GetMediaPlayerInstanceID());
			Record(TEXT("Open"), Control);

			LastOpenRequest.Url = OpenRequest->GetUrl();
			LastOpenRequest.Options = OpenRequest->GetOptions();
			LastOpenRequest.PlayerOptions.Reset();
			if (const FMediaPlayerOptions* PlayerOptions = OpenRequest->GetPlayerOptions())
			{
				LastOpenRequest.PlayerOptions = *PlayerOptions;
			}
			LastOpenRequest.PlayerFactory = OpenRequest->GetPlayerFactory();
			LastOpenRequest.bWillCreateNewPlayer = OpenRequest->WillCreateNewPlayer();
			LastOpenRequest.bWillUseNewResources = OpenRequest->WillUseNewResources(ResourceFlags_All);

			if (!bDeferOpens)
			{
				return false;
			}
			PendingControl = MoveTemp(Control);
			PendingOpenRequest = MoveTemp(OpenRequest);
			return true;
		}

		virtual void OnMediaPlayerCreated(IControlRef Control) override
		{
			if (!Record(TEXT("Created"), Control) && PreviousDelegate)
			{
				PreviousDelegate->OnMediaPlayerCreated(MoveTemp(Control));
			}
		}

		virtual void OnMediaPlayerCreateFailed(IControlRef Control) override
		{
			if (!Record(TEXT("CreateFailed"), Control) && PreviousDelegate)
			{
				PreviousDelegate->OnMediaPlayerCreateFailed(MoveTemp(Control));
			}
		}

		virtual void OnMediaPlayerClosed(IControlRef Control) override
		{
			if (!Record(TEXT("Closed"), Control) && PreviousDelegate)
			{
				PreviousDelegate->OnMediaPlayerClosed(MoveTemp(Control));
			}
		}

		virtual void OnMediaPlayerDestroyed(IControlRef Control) override
		{
			if (!Record(TEXT("Destroyed"), Control) && PreviousDelegate)
			{
				PreviousDelegate->OnMediaPlayerDestroyed(MoveTemp(Control));
			}
		}

		virtual void OnMediaPlayerResourcesReleased(IControlRef Control, uint32 ResourceFlags) override
		{
			if (Record(TEXT("ResourcesReleased"), Control))
			{
				LastReleasedResourceFlags = ResourceFlags;
			}
			else if (PreviousDelegate)
			{
				PreviousDelegate->OnMediaPlayerResourcesReleased(MoveTemp(Control), ResourceFlags);
			}
		}

		bool HasPendingOpen() const
		{
			return PendingControl.IsValid() && PendingOpenRequest.IsValid();
		}

		/** Submits the open that was held back, as a lifecycle manager does from its ticker once resources are free. */
		bool SubmitPendingOpen()
		{
			const IControlRef Control = MoveTemp(PendingControl);
			return Control.IsValid() && Control->SubmitOpenRequest(MoveTemp(PendingOpenRequest));
		}

		/** The callbacks received so far, e.g. "Open, Created, Closed". */
		FString GetSequence() const
		{
			TArray<FString> Names;
			for (const FCall& Call : Calls)
			{
				Names.Add(Call.Name);
			}
			return FString::Join(Names, TEXT(", "));
		}

		TArray<FCall> Calls;
		FOpenRequestContents LastOpenRequest;
		uint32 LastReleasedResourceFlags = 0;
		bool bDeferOpens = true;

	private:

		/** Records the callback if it is about the test facade's players. By instance ID: the facade can already be gone. */
		bool Record(const TCHAR* InName, const IControlRef& InControl)
		{
			if (!InControl.IsValid() || !InstanceIDs.Contains(InControl->GetMediaPlayerInstanceID()))
			{
				return false;
			}
			Calls.Add({InName, InControl->GetMediaPlayerInstanceID(), InControl->GetFacade().IsValid()});
			return true;
		}

		const FMediaPlayerFacade* Facade;
		IMediaPlayerLifecycleManagerDelegate* PreviousDelegate;
		TSet<uint64> InstanceIDs;
		IControlRef PendingControl;
		IOpenRequestRef PendingOpenRequest;
	};

	/**
	 * Registers the fake factory and makes a media player on a clock of its own, so the test decides when the facade
	 * ticks and handles the player's events. Tears both down in the right order.
	 */
	class FContractTestPlayer
	{
	public:

		explicit FContractTestPlayer(FAutomationTestBase& InTest)
			: MediaModule(FModuleManager::LoadModulePtr<IMediaModule>("Media"))
		{
			if (MediaModule == nullptr)
			{
				InTest.AddError(TEXT("The Media module is not loaded."));
				return;
			}

			MediaModule->RegisterPlayerFactory(Factory);
			ClockDriver = UE::Media::CreateClock();
			MediaPlayer.Reset(NewObject<UMediaPlayer>(GetTransientPackage()));
			MediaPlayer->SetMediaClock(ClockDriver->GetClock());
			Source.Reset(NewObject<UStreamMediaSource>(GetTransientPackage()));
			Source->StreamUrl = FakeUrl;
		}

		~FContractTestPlayer()
		{
			if (MediaModule == nullptr)
			{
				return;
			}

			// The facade keeps the fake player until garbage collection and finds its name through the factory, so
			// retire it before the factory goes.
			MediaPlayer->CleanUpBeforeDestroy();
			MediaPlayer->MarkAsGarbage();
			MediaModule->UnregisterPlayerFactory(Factory);
		}

		bool IsValid() const
		{
			return MediaModule != nullptr;
		}

		/** One step of the player's clock: the facade handles the events its player raised since the last one. */
		void Tick()
		{
			Timecode += FTimespan::FromSeconds(1.0 / 30.0);
			ClockDriver->UpdateTimecode(Timecode, true);
			ClockDriver->TickInput();
			ClockDriver->TickFetch();
			ClockDriver->TickRender();
			ClockDriver->TickOutput();
		}

		IMediaModule* MediaModule;
		FFakeContractPlayerFactory Factory;
		TSharedPtr<IMediaClockDriver, ESPMode::ThreadSafe> ClockDriver;
		TStrongObjectPtr<UMediaPlayer> MediaPlayer;
		TStrongObjectPtr<UStreamMediaSource> Source;

	private:

		FTimespan Timecode;
	};

	/**
	 * Destroys a facade that no media player owns, on the game thread. An open registers the facade with the media ticker,
	 * which pins it while ticking it on its own thread, so wait for such a tick to let go of it.
	 */
	bool ReleaseFacade(IMediaModule& InMediaModule, TSharedPtr<FMediaPlayerFacade, ESPMode::ThreadSafe>& InOutFacade)
	{
		InOutFacade->Close();
		InMediaModule.GetTicker().RemoveTickable(InOutFacade.ToSharedRef());
		const double WaitEndSeconds = FPlatformTime::Seconds() + 5.0;
		while (InOutFacade.GetSharedReferenceCount() > 1 && FPlatformTime::Seconds() < WaitEndSeconds)
		{
			FPlatformProcess::Sleep(0.001f);
		}
		const bool bIsLastReference = InOutFacade.GetSharedReferenceCount() == 1;
		InOutFacade.Reset();
		return bIsLastReference;
	}
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaContractLifecycleDeferredOpenTest, "System.Media.Assets.Contract.LifecycleManager.DeferredOpen", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)


bool FMediaContractLifecycleDeferredOpenTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaAssets::Tests::Contract;

	FContractTestPlayer Player(*this);
	if (!Player.IsValid())
	{
		return false;
	}
	UMediaPlayer* MediaPlayer = Player.MediaPlayer.Get();
	MediaPlayer->PlayOnOpen = false;
	const TSharedRef<FMediaPlayerFacade, ESPMode::ThreadSafe> Facade = MediaPlayer->GetPlayerFacade();

	IMediaPlayerLifecycleManagerDelegate* PreviousDelegate = Player.MediaModule->GetPlayerLifecycleManagerDelegate();
	FRecordingLifecycleManagerDelegate Delegate(*Facade, PreviousDelegate);
	Player.MediaModule->SetPlayerLifecycleManagerDelegate(&Delegate);

	// First open: asked before the player exists, and nothing happens until the delegate submits the request.
	TestTrue(TEXT("An open handed to the lifecycle manager reports success"), MediaPlayer->OpenSource(Player.Source.Get()));
	TestEqual(TEXT("The open is the first callback"), Delegate.GetSequence(), FString(TEXT("Open")));
	TestTrue(TEXT("The delegate holds the open"), Delegate.HasPendingOpen());
	TestEqual(TEXT("No player is created while the open is held"), Player.Factory.NumPlayersCreated, 0);
	TestFalse(TEXT("The facade has no player while the open is held"), Facade->GetPlayer().IsValid());

	TestEqual(TEXT("The request has the URL"), Delegate.LastOpenRequest.Url, FakeUrl);
	TestTrue(TEXT("The request has the media source's options"), Delegate.LastOpenRequest.Options == static_cast<const IMediaOptions*>(Player.Source.Get()));
	TestFalse(TEXT("OpenSource passes no player options"), Delegate.LastOpenRequest.PlayerOptions.IsSet());
	TestTrue(TEXT("The request has the player factory"), Delegate.LastOpenRequest.PlayerFactory == &Player.Factory);
	TestTrue(TEXT("A first open creates a player"), Delegate.LastOpenRequest.bWillCreateNewPlayer);
	TestTrue(TEXT("A new player uses new resources"), Delegate.LastOpenRequest.bWillUseNewResources);

	TestTrue(TEXT("The held open can be submitted"), Delegate.SubmitPendingOpen());
	TestEqual(TEXT("Created follows the submitted open"), Delegate.GetSequence(), FString(TEXT("Open, Created")));
	TestEqual(TEXT("Submitting creates the player"), Player.Factory.NumPlayersCreated, 1);
	TestEqual(TEXT("The submitted open reaches the player"), MediaPlayer->GetPlayerName(), FakePlayerName);
	Player.Tick();
	TestTrue(TEXT("The media opens once the facade ticks"), MediaPlayer->IsReady());

	// Reopen: the player's close is reported, then the open is asked again for the same player, which is reused.
	FMediaPlayerOptions PlayerOptions;
	PlayerOptions.PlayOnOpen = EMediaPlayerOptionBooleanOverride::Enabled;
	TestTrue(TEXT("A reopen handed to the lifecycle manager reports success"), MediaPlayer->OpenSourceWithOptions(Player.Source.Get(), PlayerOptions));
	TestEqual(TEXT("A reopen closes, then asks to open"), Delegate.GetSequence(), FString(TEXT("Open, Created, Closed, Open")));
	TestFalse(TEXT("A reopen with the same player plug-in reuses the player"), Delegate.LastOpenRequest.bWillCreateNewPlayer);
	TestTrue(TEXT("OpenSourceWithOptions passes its player options"),
		Delegate.LastOpenRequest.PlayerOptions.IsSet() && Delegate.LastOpenRequest.PlayerOptions->PlayOnOpen == EMediaPlayerOptionBooleanOverride::Enabled);
	TestTrue(TEXT("The held reopen can be submitted"), Delegate.SubmitPendingOpen());
	TestEqual(TEXT("A reused player is not reported as created"), Delegate.GetSequence(), FString(TEXT("Open, Created, Closed, Open")));
	TestEqual(TEXT("No second player is created"), Player.Factory.NumPlayersCreated, 1);
	Player.Tick();
	TestTrue(TEXT("The reopened media plays, as its player options ask"), MediaPlayer->IsPlaying());

	// Close: closed first, then destroyed and its resources released once the facade handles the player's close event.
	MediaPlayer->Close();
	TestEqual(TEXT("Close reports the player closed"), Delegate.GetSequence(), FString(TEXT("Open, Created, Closed, Open, Closed")));
	Player.Tick();
	TestEqual(TEXT("The closed player is destroyed, then its resources are released"),
		Delegate.GetSequence(), FString(TEXT("Open, Created, Closed, Open, Closed, Destroyed, ResourcesReleased")));
	TestEqual(TEXT("All resources are released with the player"), Delegate.LastReleasedResourceFlags, static_cast<uint32>(IMediaPlayerLifecycleManagerDelegate::ResourceFlags_All));
	TestFalse(TEXT("The facade has no player after the close is handled"), Facade->GetPlayer().IsValid());

	const uint64 FirstInstanceID = Delegate.Calls.IsEmpty() ? 0 : Delegate.Calls[0].InstanceID;
	for (const FRecordingLifecycleManagerDelegate::FCall& Call : Delegate.Calls)
	{
		TestEqual(FString::Printf(TEXT("%s has the player's instance ID"), Call.Name), Call.InstanceID, FirstInstanceID);
		TestTrue(FString::Printf(TEXT("%s can reach the facade"), Call.Name), Call.bHadFacade);
	}

	// A new player gets a new instance ID.
	const int32 NumCallsBefore = Delegate.Calls.Num();
	TestTrue(TEXT("An open after the player was destroyed reports success"), MediaPlayer->OpenSource(Player.Source.Get()));
	if (Delegate.Calls.Num() == NumCallsBefore + 1)
	{
		TestNotEqual(TEXT("A new player has a new instance ID"), Delegate.Calls.Last().InstanceID, FirstInstanceID);
		TestTrue(TEXT("An open after the player was destroyed creates a player"), Delegate.LastOpenRequest.bWillCreateNewPlayer);
	}
	else
	{
		AddError(TEXT("The open after the player was destroyed was not handed to the lifecycle manager."));
	}

	// Never submitted, which denies the open: nothing more is reported.
	Delegate.bDeferOpens = false;
	MediaPlayer->Close();
	Player.Tick();
	TestEqual(TEXT("A denied open creates no player"), Player.Factory.NumPlayersCreated, 1);
	TestEqual(TEXT("A denied open reports nothing more"), Delegate.Calls.Num(), NumCallsBefore + 1);

	// Not held back: created inside the open call.
	TestTrue(TEXT("An open the lifecycle manager lets through succeeds"), MediaPlayer->OpenSource(Player.Source.Get()));
	TestEqual(TEXT("A let-through open creates the player right away"), Player.Factory.NumPlayersCreated, 2);
	if (Delegate.Calls.Num() == NumCallsBefore + 3)
	{
		TestEqual(TEXT("A let-through open is asked first"), FString(Delegate.Calls[NumCallsBefore + 1].Name), FString(TEXT("Open")));
		TestEqual(TEXT("... then reported created"), FString(Delegate.Calls[NumCallsBefore + 2].Name), FString(TEXT("Created")));
		TestEqual(TEXT("... with one instance ID"), Delegate.Calls[NumCallsBefore + 2].InstanceID, Delegate.Calls[NumCallsBefore + 1].InstanceID);
	}
	else
	{
		AddError(FString::Printf(TEXT("A let-through open should report Open, Created; all callbacks so far: %s"), *Delegate.GetSequence()));
	}

	// The player is destroyed before the previous delegate is back, so that one never hears about a player it didn't open.
	MediaPlayer->Close();
	Player.Tick();
	TestFalse(TEXT("The facade has no player at the end"), Facade->GetPlayer().IsValid());
	Player.MediaModule->SetPlayerLifecycleManagerDelegate(PreviousDelegate);

	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaContractLifecycleCreateFailedTest, "System.Media.Assets.Contract.LifecycleManager.CreateFailed", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)


bool FMediaContractLifecycleCreateFailedTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaAssets::Tests::Contract;

	IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>("Media");
	if (MediaModule == nullptr)
	{
		AddError(TEXT("The Media module is not loaded."));
		return false;
	}

	// The facade logs each failure as a warning.
	AddExpectedMessagePlain(TEXT("Player open rejected"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 2);

	IMediaPlayerLifecycleManagerDelegate* PreviousDelegate = MediaModule->GetPlayerLifecycleManagerDelegate();

	struct FCase
	{
		const TCHAR* Name;
		bool bCreateNoPlayer;
		bool bPlayersFailOpen;
		const TCHAR* ExpectedSequence;
	};
	const FCase Cases[] =
	{
		{ TEXT("The factory creates no player"), true, false, TEXT("Open, CreateFailed") },
		// The player exists by the time its open fails, so its destruction and resources are reported when the facade goes.
		{ TEXT("The player refuses to open"), false, true, TEXT("Open, CreateFailed, Closed, Destroyed, ResourcesReleased") },
	};

	for (const FCase& Case : Cases)
	{
		FFakeContractPlayerFactory Factory;
		Factory.bCreateNoPlayer = Case.bCreateNoPlayer;
		Factory.bPlayersFailOpen = Case.bPlayersFailOpen;
		MediaModule->RegisterPlayerFactory(Factory);

		// A facade without a media player, released before the delegate is restored, so the destruction is reported to
		// the delegate that saw the open.
		TSharedPtr<FMediaPlayerFacade, ESPMode::ThreadSafe> Facade = MakeShared<FMediaPlayerFacade, ESPMode::ThreadSafe>(nullptr);
		FRecordingLifecycleManagerDelegate Delegate(*Facade, PreviousDelegate);
		MediaModule->SetPlayerLifecycleManagerDelegate(&Delegate);

		TestTrue(FString::Printf(TEXT("%s: the held open reports success"), Case.Name), Facade->Open(FakeUrl, nullptr) && Delegate.HasPendingOpen());
		// The failure reaches the delegate as a callback made inside the submit, which itself reports that it went through.
		TestTrue(FString::Printf(TEXT("%s: the submit goes through"), Case.Name), Delegate.SubmitPendingOpen());
		TestEqual(FString::Printf(TEXT("%s: the failure is reported inside the submit"), Case.Name), Delegate.GetSequence(), FString(TEXT("Open, CreateFailed")));
		TestTrue(FString::Printf(TEXT("%s: the facade has no media"), Case.Name), Facade->GetUrl().IsEmpty());

		TestTrue(FString::Printf(TEXT("%s: the media ticker released the facade"), Case.Name), ReleaseFacade(*MediaModule, Facade));
		TestEqual(FString::Printf(TEXT("%s: callbacks once the facade is gone"), Case.Name), Delegate.GetSequence(), FString(Case.ExpectedSequence));
		if (!Delegate.Calls.IsEmpty())
		{
			for (const FRecordingLifecycleManagerDelegate::FCall& Call : Delegate.Calls)
			{
				TestEqual(FString::Printf(TEXT("%s: %s has the open's instance ID"), Case.Name, Call.Name), Call.InstanceID, Delegate.Calls[0].InstanceID);
			}
		}

		MediaModule->SetPlayerLifecycleManagerDelegate(PreviousDelegate);
		MediaModule->UnregisterPlayerFactory(Factory);
	}

	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaContractPlayerEventsTest, "System.Media.Assets.Contract.PlayerEvents", EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)


bool FMediaContractPlayerEventsTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaAssets::Tests::Contract;

	FContractTestPlayer Player(*this);
	if (!Player.IsValid())
	{
		return false;
	}
	UMediaPlayer* MediaPlayer = Player.MediaPlayer.Get();
	const TSharedRef<FMediaPlayerFacade, ESPMode::ThreadSafe> Facade = MediaPlayer->GetPlayerFacade();

	// One list for the native event and the dynamic delegates, so the test also sees which comes first.
	const TStrongObjectPtr<UMediaPlayerEventRecorder> Recorder(NewObject<UMediaPlayerEventRecorder>(GetTransientPackage()));
	Recorder->BindTo(*MediaPlayer);
	const FDelegateHandle NativeHandle = MediaPlayer->OnMediaEvent().AddLambda([&Recorder](EMediaEvent InEvent)
	{
		Recorder->Events.Add(FString::Printf(TEXT("[%s]"), *MediaUtils::EventToString(InEvent)));
	});
	TArray<EMediaEvent> FacadeEvents;
	const FDelegateHandle FacadeHandle = Facade->OnMediaEvent().AddLambda([&FacadeEvents](EMediaEvent InEvent)
	{
		FacadeEvents.Add(InEvent);
	});

	auto TakeEvents = [&Recorder]()
	{
		const FString Joined = FString::Join(Recorder->Events, TEXT(", "));
		Recorder->Events.Reset();
		return Joined;
	};

	// These opens need the fake player as soon as the call returns, which a lifecycle manager may defer. The facade only
	// reports to the manager that was set when it opened, so restoring it right away is safe.
	auto OpenWithoutLifecycleManager = [&Player, MediaPlayer](const FMediaPlayerOptions& InPlayerOptions)
	{
		IMediaPlayerLifecycleManagerDelegate* PreviousDelegate = Player.MediaModule->GetPlayerLifecycleManagerDelegate();
		Player.MediaModule->SetPlayerLifecycleManagerDelegate(nullptr);
		const bool bOpened = MediaPlayer->OpenSourceWithOptions(Player.Source.Get(), InPlayerOptions);
		Player.MediaModule->SetPlayerLifecycleManagerDelegate(PreviousDelegate);
		return bOpened;
	};

	const FString OpenedEvent = FString::Printf(TEXT("OnMediaOpened(%s)"), *FakeUrl);

	// Open with player options that play, seek and don't loop, against player settings that say the opposite.
	MediaPlayer->PlayOnOpen = false;
	MediaPlayer->SetLooping(true);
	FMediaPlayerOptions PlayerOptions;
	PlayerOptions.PlayOnOpen = EMediaPlayerOptionBooleanOverride::Enabled;
	PlayerOptions.Loop = EMediaPlayerOptionBooleanOverride::Disabled;
	PlayerOptions.SeekTime = FTimespan::FromSeconds(2.0);
	PlayerOptions.SeekTimeType = EMediaPlayerOptionSeekTimeType::RelativeToStartTime;

	if (!OpenWithoutLifecycleManager(PlayerOptions) || !Player.Factory.LastPlayer.IsValid())
	{
		AddError(TEXT("The fake player did not open the fake URL."));
	}
	else
	{
		FFakeContractPlayer& FakePlayer = *Player.Factory.LastPlayer;

		TestEqual(TEXT("No event is raised inside the open call"), TakeEvents(), FString());
		Player.Tick();
		TestEqual(TEXT("Open with options: opened, then playing, then the seek"), TakeEvents(),
			FString::Printf(TEXT("[TracksChanged], OnTracksChanged, [MediaOpened], %s, [PlaybackResumed], OnPlaybackResumed, [SeekCompleted], OnSeekCompleted"), *OpenedEvent));
		TestTrue(TEXT("The player options start playback"), MediaPlayer->IsPlaying());
		TestFalse(TEXT("The player options turn looping off"), FakePlayer.IsLooping());
		TestTrue(TEXT("The player options seek to their time"), FakePlayer.SeekTimes.Num() == 1 && FakePlayer.SeekTimes[0] == FTimespan::FromSeconds(2.0));

		TestTrue(TEXT("Pause succeeds"), MediaPlayer->Pause());
		Player.Tick();
		TestEqual(TEXT("Pause"), TakeEvents(), FString(TEXT("[PlaybackSuspended], OnPlaybackSuspended")));

		TestTrue(TEXT("Play succeeds"), MediaPlayer->Play());
		Player.Tick();
		TestEqual(TEXT("Play"), TakeEvents(), FString(TEXT("[PlaybackResumed], OnPlaybackResumed")));

		TestTrue(TEXT("Seek succeeds"), MediaPlayer->Seek(FTimespan::FromSeconds(5.0)));
		TestEqual(TEXT("No event is raised inside the seek call"), TakeEvents(), FString());
		Player.Tick();
		TestEqual(TEXT("Seek"), TakeEvents(), FString(TEXT("[SeekCompleted], OnSeekCompleted")));

		FakePlayer.ReachEnd();
		Player.Tick();
		TestEqual(TEXT("End of media"), TakeEvents(), FString(TEXT("[PlaybackEndReached], OnEndReached, [PlaybackSuspended], OnPlaybackSuspended")));

		MediaPlayer->Close();
		Player.Tick();
		TestEqual(TEXT("Close"), TakeEvents(), FString(TEXT("[MediaClosed], OnMediaClosed")));

		// The facade's own event, which the media player's events come from, has them all in the same order.
		TArray<FString> FacadeEventNames;
		for (const EMediaEvent Event : FacadeEvents)
		{
			FacadeEventNames.Add(MediaUtils::EventToString(Event));
		}
		TestEqual(TEXT("The facade raises the same events in the same order"), FString::Join(FacadeEventNames, TEXT(", ")),
			FString(TEXT("TracksChanged, MediaOpened, PlaybackResumed, SeekCompleted, PlaybackSuspended, PlaybackResumed, SeekCompleted, PlaybackEndReached, PlaybackSuspended, MediaClosed")));
	}

	// Player options that leave playback and looping to the player's settings.
	MediaPlayer->PlayOnOpen = false;
	MediaPlayer->SetLooping(true);
	if (!OpenWithoutLifecycleManager(FMediaPlayerOptions()) || !Player.Factory.LastPlayer.IsValid())
	{
		AddError(TEXT("The fake player did not open the fake URL a second time."));
	}
	else
	{
		Player.Tick();
		TestEqual(TEXT("Open without play on open: opened only"), TakeEvents(), FString::Printf(TEXT("[TracksChanged], OnTracksChanged, [MediaOpened], %s"), *OpenedEvent));
		TestFalse(TEXT("The player's setting keeps playback stopped"), MediaPlayer->IsPlaying());
		TestTrue(TEXT("The player's setting turns looping on"), Player.Factory.LastPlayer->IsLooping());
		MediaPlayer->Close();
		Player.Tick();
		TestEqual(TEXT("Close after the second open"), TakeEvents(), FString(TEXT("[MediaClosed], OnMediaClosed")));
	}

	// Media the player accepts and then fails to open.
	Player.Source->StreamUrl = FakeUnreachableUrl;
	TestTrue(TEXT("An open that fails later reports success at first"), OpenWithoutLifecycleManager(FMediaPlayerOptions()));
	Player.Tick();
	TestEqual(TEXT("A failed open raises the open-failed event, with no URL since the media is gone"), TakeEvents(), FString(TEXT("[MediaOpenFailed], OnMediaOpenFailed()")));
	TestTrue(TEXT("The media player has no media after a failed open"), MediaPlayer->GetUrl().IsEmpty());
	MediaPlayer->Close();
	Player.Tick();
	TakeEvents();

	// A URL no player plug-in takes fails inside the call, with an error in the log and no event.
	AddExpectedErrorPlain(TEXT("none of the enabled media player plug-ins support it"), EAutomationExpectedErrorFlags::Contains, 1);
	Player.Source->StreamUrl = TEXT("mediacontracttestnoplayer://clip");
	TestFalse(TEXT("An open no player plug-in takes fails"), OpenWithoutLifecycleManager(FMediaPlayerOptions()));
	Player.Tick();
	TestEqual(TEXT("An open no player plug-in takes raises no event"), TakeEvents(), FString());

	Facade->OnMediaEvent().Remove(FacadeHandle);
	MediaPlayer->OnMediaEvent().Remove(NativeHandle);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
