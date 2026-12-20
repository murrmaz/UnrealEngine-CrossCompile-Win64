// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR

#include "Blueprint/ScriptExceptionCapture.h"
#include "Containers/UnrealString.h"
#include "Engine/Engine.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProperties.h"
#include "HAL/PlatformTime.h"
#include "IMediaCache.h"
#include "IMediaControls.h"
#include "IMediaEventSink.h"
#include "IMediaModule.h"
#include "IMediaPlayer.h"
#include "IMediaPlayerFactory.h"
#include "IMediaTracks.h"
#include "IMediaView.h"
#include "Math/RangeSet.h"
#include "Math/UnrealMathUtility.h"
#include "MediaErrorInfo.h"
#include "MediaPlayer.h"
#include "MediaSamples.h"
#include "MediaSourceInspector.h"
#include "MediaSubsystem.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Misc/Variant.h"
#include "Modules/ModuleManager.h"
#include "StreamMediaSource.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "Tests/AutomationCommon.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"


namespace UE::MediaAssets::Tests::SourceInspector
{
	/** No real player plugin accepts this scheme, so only the fake factory can open it. */
	const FString FakeUrl(TEXT("inspectortest://clip"));

	/** Name of the fake player and its factory. */
	const FName FakePlayerName(TEXT("InspectorTestPlayer"));

	/** What the fake player reports after accepting an open. */
	enum class EFakeOpenOutcome : uint8
	{
		/** Ready, with a MediaOpened event. */
		Opened,

		/** Pushes a CorruptMedia error, then sends MediaOpenFailed. */
		Failed,

		/** Stays in the Preparing state, so the open never completes. */
		Nothing,

		/** Reports that it is closed until bClosedAfterOpen is cleared, then that it is open, as Electra does. */
		ClosedThenOpened,
	};

	/** How the fake player answers; shared so a test step can change it while the player is open. */
	struct FFakePlayerBehavior
	{
		/** Whether the player accepts the URL; when false it pushes an UnsupportedMedia error and refuses the open. */
		bool bAcceptOpen = true;

		EFakeOpenOutcome OpenOutcome = EFakeOpenOutcome::Opened;

		/** With EFakeOpenOutcome::Failed, the message of the error the player reports. */
		FString FailureMessage = TEXT("fake decoder failure");

		/** Whether the player reports its frame rate; some players report it only some frames after the open. */
		bool bReportsFrameRate = true;

		/** Whether the player lists its video track. */
		bool bHasVideoTrack = true;

		/** With EFakeOpenOutcome::ClosedThenOpened, whether the player still reports that it is closed. */
		bool bClosedAfterOpen = true;

		/** Number of players that were closed. */
		int32 NumCloses = 0;
	};

	/** A player with one video track in two formats, neither selected, and a start timecode. It presents no samples. */
	class FFakePlayer
		: public IMediaPlayer
		, public IMediaCache
		, public IMediaControls
		, public IMediaTracks
		, public IMediaView
	{
	public:
		FFakePlayer(const FGuid& InPluginGuid, IMediaEventSink& InEventSink, const TSharedRef<FFakePlayerBehavior>& InBehavior)
			: PluginGuid(InPluginGuid)
			, EventSink(InEventSink)
			, Behavior(InBehavior)
		{
		}

		// IMediaPlayer

		using IMediaPlayer::Open;

		virtual void Close() override
		{
			if (!Url.IsEmpty())
			{
				++Behavior->NumCloses;
			}
			Url.Empty();
			EventSink.ReceiveMediaEvent(EMediaEvent::MediaClosed);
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

		virtual FVariant GetMediaInfo(FName InfoName) const override
		{
			if (InfoName == UMediaPlayer::MediaInfoNameStartTimecodeValue.Resolve())
			{
				return FVariant(FString(TEXT("01:00:00:12")));
			}
			if (InfoName == UMediaPlayer::MediaInfoNameStartTimecodeFrameRate.Resolve())
			{
				return FVariant(FString(TEXT("24")));
			}
			return FVariant();
		}

		virtual FGuid GetPlayerPluginGUID() const override
		{
			return PluginGuid;
		}

		virtual IMediaSamples& GetSamples() override
		{
			return Samples;
		}

		virtual FString GetStats() const override
		{
			return FString();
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
			if (!Behavior->bAcceptOpen)
			{
				EventSink.ReceiveMediaError(FMediaErrorInfo(EMediaErrorCode::UnsupportedMedia, TEXT("fake open refused")));
				return false;
			}
			Url = InUrl;
			if (Behavior->OpenOutcome == EFakeOpenOutcome::Failed)
			{
				EventSink.ReceiveMediaError(FMediaErrorInfo(EMediaErrorCode::CorruptMedia, Behavior->FailureMessage));
				EventSink.ReceiveMediaEvent(EMediaEvent::MediaOpenFailed);
			}
			else if (Behavior->OpenOutcome == EFakeOpenOutcome::Opened)
			{
				EventSink.ReceiveMediaEvent(EMediaEvent::MediaOpened);
			}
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
			return FTimespan::FromSeconds(12.5);
		}

		virtual float GetRate() const override
		{
			return 0.0f;
		}

		virtual EMediaState GetState() const override
		{
			if (Url.IsEmpty())
			{
				return EMediaState::Closed;
			}
			switch (Behavior->OpenOutcome)
			{
			case EFakeOpenOutcome::Failed:
				return EMediaState::Error;
			case EFakeOpenOutcome::Nothing:
				return EMediaState::Preparing;
			case EFakeOpenOutcome::ClosedThenOpened:
				return Behavior->bClosedAfterOpen ? EMediaState::Closed : EMediaState::Paused;
			default:
				return EMediaState::Paused;
			}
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
			return (TrackType == EMediaTrackType::Video && Behavior->bHasVideoTrack) ? 1 : 0;
		}

		virtual int32 GetNumTrackFormats(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return (TrackType == EMediaTrackType::Video && TrackIndex == 0) ? 2 : 0;
		}

		virtual int32 GetSelectedTrack(EMediaTrackType TrackType) const override
		{
			return INDEX_NONE;
		}

		virtual FText GetTrackDisplayName(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return FText::FromString(TEXT("Fake video"));
		}

		virtual int32 GetTrackFormat(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return INDEX_NONE;
		}

		virtual FString GetTrackLanguage(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return TEXT("und");
		}

		virtual FString GetTrackName(EMediaTrackType TrackType, int32 TrackIndex) const override
		{
			return FString();
		}

		virtual bool GetVideoTrackFormat(int32 TrackIndex, int32 FormatIndex, FMediaVideoTrackFormat& OutFormat) const override
		{
			if (TrackIndex != 0 || FormatIndex < 0 || FormatIndex > 1)
			{
				return false;
			}
			OutFormat.Dim = FormatIndex == 0 ? FIntPoint(1920, 1080) : FIntPoint(3840, 2160);
			OutFormat.FrameRate = Behavior->bReportsFrameRate ? (FormatIndex == 0 ? 30.0f : 60.0f) : 0.0f;
			OutFormat.FrameRates = TRange<float>(OutFormat.FrameRate);
			OutFormat.TypeName = FormatIndex == 0 ? TEXT("FakeCodecA") : TEXT("FakeCodecB");
			return true;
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
		IMediaEventSink& EventSink;
		TSharedRef<FFakePlayerBehavior> Behavior;
		FMediaSamples Samples;

		/** URL of the open media; empty when closed. */
		FString Url;
	};

	/** Creates FFakePlayer for FakeUrl and refuses everything else. */
	class FFakePlayerFactory : public IMediaPlayerFactory
	{
	public:
		explicit FFakePlayerFactory(const TSharedRef<FFakePlayerBehavior>& InBehavior)
			: Guid(FGuid::NewGuid())
			, Behavior(InBehavior)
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
			return MakeShared<FFakePlayer, ESPMode::ThreadSafe>(Guid, EventSink, Behavior);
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
		TSharedRef<FFakePlayerBehavior> Behavior;
		TArray<FString> Platforms;
	};

	/** @return The priority to set InVariable with: code, or its own if higher, since a lower one is ignored. */
	EConsoleVariableFlags GetTestSetBy(const IConsoleVariable& InVariable)
	{
		return static_cast<EConsoleVariableFlags>(FMath::Max<uint32>(InVariable.GetFlags() & ECVF_SetByMask, ECVF_SetByCode));
	}

	/** State shared by the latent steps of one test run. */
	struct FTestState
	{
		/** Lets the players finish opening and unregisters the factory, if the test ended before its last step did. */
		~FTestState()
		{
			Behavior->OpenOutcome = EFakeOpenOutcome::Opened;
			RestoreConsoleVariables();
			IMediaModule* MediaModule = FModuleManager::GetModulePtr<IMediaModule>("Media");
			if (Factory.IsValid() && MediaModule != nullptr)
			{
				MediaModule->UnregisterPlayerFactory(*Factory);
			}
		}

		TSharedRef<FFakePlayerBehavior> Behavior = MakeShared<FFakePlayerBehavior>();

		/** The fake factory, registered with the media module for the test. */
		TUniquePtr<FFakePlayerFactory> Factory;

		/** A source with FakeUrl. */
		TStrongObjectPtr<UStreamMediaSource> Source;

		/** The inspection a step checks on. */
		TUniquePtr<FMediaSourceInspector> Inspector;

		/** An inspection started from script. */
		TStrongObjectPtr<UMediaSourceInspectionResult> ScriptResult;

		/** Until when a step waits for the inspection to be done. */
		double Deadline = 0.0;

		/** Until when a step checks that the inspection is not done yet. */
		double MinWaitEnd = 0.0;

		/** Number of closed players when the step started. */
		int32 NumClosesBefore = 0;

		/** Number of inspections ended while their player was still opening. */
		int32 NumUnfinished = 0;

		/** The unfinished-open limit the cap step set. */
		int32 MaxUnfinished = 0;

		/** Values of the console variables a step changed, to restore. */
		TOptional<float> SavedClosedGraceSeconds;
		TOptional<float> SavedTrackListWaitSeconds;
		TOptional<float> SavedMaxUnfinishedOpens;

		void RestoreConsoleVariables()
		{
			RestoreConsoleVariable(TEXT("MediaAssets.Inspector.ClosedGraceSeconds"), SavedClosedGraceSeconds);
			RestoreConsoleVariable(TEXT("MediaAssets.Inspector.TrackListWaitSeconds"), SavedTrackListWaitSeconds);
			RestoreConsoleVariable(TEXT("MediaAssets.Inspector.MaxUnfinishedOpens"), SavedMaxUnfinishedOpens);
		}

		static void RestoreConsoleVariable(const TCHAR* InName, TOptional<float>& InOutSavedValue)
		{
			IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(InName);
			if (Variable != nullptr && InOutSavedValue.IsSet())
			{
				Variable->Set(InOutSavedValue.GetValue(), GetTestSetBy(*Variable));
			}
			InOutSavedValue.Reset();
		}
	};

	/** @return Whether the inspection in InState is not done and the deadline has not passed. Ticks the inspection. */
	bool IsWaiting(FTestState& InState)
	{
		return InState.Inspector.IsValid() && !InState.Inspector->Tick() && FPlatformTime::Seconds() < InState.Deadline;
	}

	/** Sets a console variable for a test. @return Its value before, unset if it does not exist. */
	TOptional<float> SetConsoleVariable(const TCHAR* InName, float InValue)
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(InName);
		if (Variable == nullptr)
		{
			return {};
		}
		const float Previous = Variable->GetFloat();
		Variable->Set(InValue, GetTestSetBy(*Variable));
		return Previous;
	}

	/** Runs InCall in a script frame, as a Python or MCP call does, and returns the errors it raised. */
	FString CaptureRaisedErrors(TFunction<void()>&& InCall)
	{
		FScopedScriptExceptionCapture Capture;
		FScopedScriptExceptionCapture::CallWithinScriptContext(MoveTemp(InCall));
		return Capture.GetCapturedMessage();
	}

	/** How long a step waits for an inspection to be done; above the inspector's 5 seconds wait for a video track. */
	constexpr double MaxWaitSeconds = 10.0;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FMediaSourceInspectorTest, "System.Media.Assets.MediaSourceInspector", EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)


bool FMediaSourceInspectorTest::RunTest(const FString& Parameters)
{
	using namespace UE::MediaAssets::Tests::SourceInspector;

	IMediaModule* MediaModule = FModuleManager::LoadModulePtr<IMediaModule>("Media");
	UMediaSubsystem* Subsystem = GEngine ? GEngine->GetEngineSubsystem<UMediaSubsystem>() : nullptr;
	if (!MediaModule || !Subsystem)
	{
		AddError(TEXT("The Media module or the media subsystem is not loaded."));
		return false;
	}

	const TSharedRef<FTestState> State = MakeShared<FTestState>();
	State->Factory = MakeUnique<FFakePlayerFactory>(State->Behavior);
	MediaModule->RegisterPlayerFactory(*State->Factory);
	UStreamMediaSource* Source = NewObject<UStreamMediaSource>(GetTransientPackage());
	Source->StreamUrl = FakeUrl;
	State->Source.Reset(Source);

	// A raise is also logged, so each is declared to keep the run free of unexpected errors.
	AddExpectedMessagePlain(TEXT("Player open rejected (Reason=PlayerOpenFailed, Factory=InspectorTestPlayer"), ELogVerbosity::Warning,
		EAutomationExpectedMessageFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("MediaSource is null"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedErrorPlain(TEXT("TimeoutSeconds must be positive"), EAutomationExpectedErrorFlags::Contains, 1);

	// Fail path: no source
	{
		FMediaSourceInspector Inspector;
		TestFalse(TEXT("Without a source, the open does not start"), Inspector.Open(nullptr));
		TestTrue(TEXT("Without a source, the inspection is done"), Inspector.IsDone());
		TestFalse(TEXT("Without a source, the inspection fails"), Inspector.HasSucceeded());
		TestTrue(TEXT("Without a source, the error is invalid settings"),
			Inspector.GetErrors().Num() == 1 && Inspector.GetErrors()[0].Code == EMediaErrorCode::InvalidSettings);
	}

	// Fail path: the player refuses the URL
	{
		State->Behavior->bAcceptOpen = false;
		FMediaSourceInspector Inspector;
		TestFalse(TEXT("A refused open does not start"), Inspector.Open(Source));
		TestTrue(TEXT("A refused open is done"), Inspector.IsDone());
		const TArray<FMediaErrorInfo>& Errors = Inspector.GetErrors();
		TestTrue(TEXT("A refused open reports the player's error with its name and the URL"), Errors.Num() == 1
			&& Errors[0].Code == EMediaErrorCode::UnsupportedMedia && Errors[0].PlayerName == FakePlayerName
			&& Errors[0].Url == FakeUrl && Errors[0].Message == TEXT("fake open refused"));
		State->Behavior->bAcceptOpen = true;
	}

	// Script errors: what a script cannot ask for raises
	UMediaSourceInspectionResult* RaisedResult = nullptr;
	FString Raised = CaptureRaisedErrors([Subsystem, &RaisedResult]() { RaisedResult = Subsystem->InspectSourceAsync(nullptr); });
	TestTrue(TEXT("InspectSourceAsync without a source raises"), Raised.Contains(TEXT("MediaSource is null")));
	TestNull(TEXT("InspectSourceAsync without a source returns null"), RaisedResult);
	Raised = CaptureRaisedErrors([Subsystem, Source, &RaisedResult]() { RaisedResult = Subsystem->InspectSourceAsync(Source, NAME_None, 0.0f); });
	TestTrue(TEXT("InspectSourceAsync without a positive timeout raises"), Raised.Contains(TEXT("TimeoutSeconds must be positive")));
	TestNull(TEXT("InspectSourceAsync without a positive timeout returns null"), RaisedResult);

	// Success path: the player reports its frame rate some frames after the open
	State->Behavior->OpenOutcome = EFakeOpenOutcome::Opened;
	State->Behavior->bReportsFrameRate = false;
	State->Inspector = MakeUnique<FMediaSourceInspector>();
	TestTrue(TEXT("An accepted open starts"), State->Inspector->Open(Source, NAME_None, 5.0));
	State->MinWaitEnd = FPlatformTime::Seconds() + 0.5;

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (State->Inspector->Tick())
			{
				AddError(TEXT("The inspection ended before the player reported its frame rate."));
				return true;
			}
			if (FPlatformTime::Seconds() < State->MinWaitEnd)
			{
				return false;
			}
			State->Behavior->bReportsFrameRate = true;
			State->NumClosesBefore = State->Behavior->NumCloses;
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			const FMediaSourceInspector& Inspector = *State->Inspector;
			TestTrue(TEXT("The inspection succeeds once the frame rate is reported"), Inspector.HasSucceeded());
			const FMediaSourceInfo& Info = Inspector.GetInfo();
			TestEqual(TEXT("The info names the player"), Info.PlayerName, FakePlayerName);
			TestEqual(TEXT("The info gives the URL"), Info.Url, FakeUrl);
			TestEqual(TEXT("The info lists the video track"), Info.VideoTracks.Num(), 1);
			TestEqual(TEXT("Without a selected track, the first one is played"), Info.PlayedVideoTrackIndex, 0);
			if (Info.VideoTracks.Num() == 1)
			{
				const FMediaSourceVideoTrack& Track = Info.VideoTracks[0];
				TestEqual(TEXT("The track has its display name"), Track.DisplayName.ToString(), FString(TEXT("Fake video")));
				TestEqual(TEXT("The track has its language"), Track.Language, FString(TEXT("und")));
				TestEqual(TEXT("The track lists both formats"), Track.Formats.Num(), 2);
				TestEqual(TEXT("Without a selected format, the first one is played"), Track.PlayedFormatIndex, 0);
				if (Track.Formats.Num() == 2)
				{
					TestEqual(TEXT("The second format has its type"), Track.Formats[1].Type, FString(TEXT("FakeCodecB")));
					TestEqual(TEXT("The second format has its dimensions"), Track.Formats[1].Dimensions, FIntPoint(3840, 2160));
					TestEqual(TEXT("The second format has its frame rate"), Track.Formats[1].FrameRate, 60.0f);
				}
			}
			const FMediaSourceVideoFormat* PlayedFormat = Info.GetPlayedVideoFormat();
			TestTrue(TEXT("The played format is the first one, at 30 fps"), PlayedFormat != nullptr && PlayedFormat->FrameRate == 30.0f
				&& PlayedFormat->Dimensions == FIntPoint(1920, 1080));
			TestEqual(TEXT("The info gives the duration"), Info.Duration, FTimespan::FromSeconds(12.5));
			TestTrue(TEXT("The info gives the start timecode"), Info.bHasStartTimecode && Info.StartTimecode == FTimecode(1, 0, 0, 12, false));
			TestTrue(TEXT("The info gives the start timecode rate"), Info.bHasStartTimecodeRate && Info.StartTimecodeRate == FFrameRate(24, 1));
			TestEqual(TEXT("The player is closed once the inspection is done"), State->Behavior->NumCloses, State->NumClosesBefore + 1);

			// Fail path: the player reports later that it cannot open the media
			State->Behavior->OpenOutcome = EFakeOpenOutcome::Failed;
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open that fails later starts"), State->Inspector->Open(State->Source.Get()));
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			const FMediaSourceInspector& Inspector = *State->Inspector;
			TestTrue(TEXT("A failed open ends the inspection"), Inspector.IsDone());
			TestFalse(TEXT("A failed open fails the inspection"), Inspector.HasSucceeded());
			const TArray<FMediaErrorInfo>& Errors = Inspector.GetErrors();
			TestTrue(TEXT("A failed open reports the player's error"), Errors.Num() == 1 && Errors[0].Code == EMediaErrorCode::CorruptMedia
				&& Errors[0].Message == TEXT("fake decoder failure") && Errors[0].PlayerName == FakePlayerName);

			// Fail path: the player gives no reason
			State->Behavior->FailureMessage.Reset();
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open that fails without a reason starts"), State->Inspector->Open(State->Source.Get()));
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			const TArray<FMediaErrorInfo>& Errors = State->Inspector->GetErrors();
			TestTrue(TEXT("An error without a message gets one"), Errors.Num() == 1 && Errors[0].Code == EMediaErrorCode::CorruptMedia
				&& !Errors[0].Message.IsEmpty());
			State->Behavior->FailureMessage = TEXT("fake decoder failure");

			// Fail path: the player never finishes opening
			State->Behavior->OpenOutcome = EFakeOpenOutcome::Nothing;
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open that never ends starts"), State->Inspector->Open(State->Source.Get(), NAME_None, 0.5));
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			const FMediaSourceInspector& Inspector = *State->Inspector;
			TestTrue(TEXT("The timeout ends the inspection"), Inspector.IsDone());
			const TArray<FMediaErrorInfo>& Errors = Inspector.GetErrors();
			TestTrue(TEXT("The timeout is a Timeout error with the player name and the URL"), Errors.Num() == 1
				&& Errors[0].Code == EMediaErrorCode::Timeout && Errors[0].PlayerName == FakePlayerName && Errors[0].Url == FakeUrl);

			// Success path: the player reports that it is closed for a while after the open, as Electra does
			State->Behavior->OpenOutcome = EFakeOpenOutcome::ClosedThenOpened;
			State->Behavior->bClosedAfterOpen = true;
			State->SavedClosedGraceSeconds = SetConsoleVariable(TEXT("MediaAssets.Inspector.ClosedGraceSeconds"), 5.0f);
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open reported as closed at first starts"), State->Inspector->Open(State->Source.Get()));
			State->MinWaitEnd = FPlatformTime::Seconds() + 1.0;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (State->Inspector->Tick())
			{
				AddError(TEXT("A player reported as closed for a second after the open ended the inspection."));
				return true;
			}
			if (FPlatformTime::Seconds() < State->MinWaitEnd)
			{
				return false;
			}
			State->Behavior->bClosedAfterOpen = false;
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			TestTrue(TEXT("A player reported as closed for a while after the open still opens"), State->Inspector->HasSucceeded());
			State->RestoreConsoleVariables();

			// Success path: waiting only for the duration does not wait for the frame rate
			State->Behavior->OpenOutcome = EFakeOpenOutcome::Opened;
			State->Behavior->bReportsFrameRate = false;
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open waiting for the duration only starts"),
				State->Inspector->Open(State->Source.Get(), NAME_None, MaxWaitSeconds, EMediaSourceInspectorWait::Duration));
			State->Deadline = FPlatformTime::Seconds() + 2.0;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			TestTrue(TEXT("Waiting for the duration only, the inspection succeeds without a frame rate"), State->Inspector->HasSucceeded());
			TestEqual(TEXT("Waiting for the duration only, the info gives the duration"), State->Inspector->GetInfo().Duration,
				FTimespan::FromSeconds(12.5));

			// Success path: a player that reports no frame rate ends the inspection at the timeout
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open without a frame rate starts"), State->Inspector->Open(State->Source.Get(), NAME_None, 1.0));
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			const FMediaSourceInspector& Inspector = *State->Inspector;
			TestTrue(TEXT("Without a frame rate, the inspection succeeds at the timeout"), Inspector.HasSucceeded());
			const FMediaSourceVideoFormat* PlayedFormat = Inspector.GetInfo().GetPlayedVideoFormat();
			TestTrue(TEXT("Without a frame rate, the played format's rate is 0"), PlayedFormat != nullptr && PlayedFormat->FrameRate == 0.0f);

			// Success path: media that lists no video track is taken to have none after a while, as tracks can come late
			State->Behavior->bReportsFrameRate = true;
			State->Behavior->bHasVideoTrack = false;
			State->SavedTrackListWaitSeconds = SetConsoleVariable(TEXT("MediaAssets.Inspector.TrackListWaitSeconds"), 2.0f);
			State->Inspector = MakeUnique<FMediaSourceInspector>();
			TestTrue(TEXT("An open without a video track starts"), State->Inspector->Open(State->Source.Get()));
			State->MinWaitEnd = FPlatformTime::Seconds() + 1.0;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State]() -> bool
		{
			if (State->Inspector->Tick())
			{
				AddError(TEXT("The inspection ended right after the open of media that lists no video track yet."));
				return true;
			}
			if (FPlatformTime::Seconds() < State->MinWaitEnd)
			{
				return false;
			}
			// Done 2 seconds after the open, as MediaAssets.Inspector.TrackListWaitSeconds says, well before the default 5.
			State->Deadline = FPlatformTime::Seconds() + 2.5;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State, Subsystem]() -> bool
		{
			if (IsWaiting(*State))
			{
				return false;
			}
			State->RestoreConsoleVariables();
			TestTrue(TEXT("Without a video track, the inspection succeeds once MediaAssets.Inspector.TrackListWaitSeconds has passed"),
				State->Inspector->HasSucceeded());
			TestTrue(TEXT("Without a video track, the info lists none"), State->Inspector->GetInfo().VideoTracks.IsEmpty());
			State->Inspector.Reset();
			State->Behavior->bHasVideoTrack = true;

			// Fail path: with MediaAssets.Inspector.MaxUnfinishedOpens players of ended inspections still opening, no other
			// inspection starts
			State->SavedMaxUnfinishedOpens = SetConsoleVariable(TEXT("MediaAssets.Inspector.MaxUnfinishedOpens"), 2.0f);
			State->MaxUnfinished = FMediaSourceInspector::GetMaxUnfinishedOpens();
			TestEqual(TEXT("GetMaxUnfinishedOpens follows MediaAssets.Inspector.MaxUnfinishedOpens"), State->MaxUnfinished, 2);
			State->Behavior->OpenOutcome = EFakeOpenOutcome::Nothing;
			State->NumClosesBefore = State->Behavior->NumCloses;
			// Other inspections in the process can have players still opening: inspections start until the first refusal.
			State->NumUnfinished = 0;
			FMediaSourceInspector Refused;
			while (State->NumUnfinished <= State->MaxUnfinished)
			{
				// Ending the inspection while its player opens hands the player over until its open ends.
				FMediaSourceInspector Unfinished;
				if (!Unfinished.Open(State->Source.Get()))
				{
					Refused.Open(State->Source.Get());
					break;
				}
				++State->NumUnfinished;
			}
			TestTrue(TEXT("Inspections stop starting once MaxUnfinishedOpens players are still opening"), State->NumUnfinished <= State->MaxUnfinished);
			TestTrue(TEXT("With MaxUnfinishedOpens players still opening, the open does not start"), Refused.IsDone() && !Refused.HasSucceeded());
			TestTrue(TEXT("With MaxUnfinishedOpens players still opening, the error is OpenDenied"),
				Refused.GetErrors().Num() == 1 && Refused.GetErrors()[0].Code == EMediaErrorCode::OpenDenied);
			State->Behavior->OpenOutcome = EFakeOpenOutcome::Opened;
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State, Subsystem]() -> bool
		{
			const int32 NumExpectedCloses = State->NumClosesBefore + State->NumUnfinished;
			if (State->Behavior->NumCloses < NumExpectedCloses && FPlatformTime::Seconds() < State->Deadline)
			{
				return false;
			}
			TestEqual(TEXT("The players handed over are closed once their open ends"), State->Behavior->NumCloses, NumExpectedCloses);
			// Only when this step's players were the ones still opening.
			if (State->NumUnfinished == State->MaxUnfinished)
			{
				FMediaSourceInspector Again;
				TestTrue(TEXT("Once the players handed over are closed, inspections start again"), Again.Open(State->Source.Get()));
			}
			State->RestoreConsoleVariables();

			// Success path from script
			UMediaSourceInspectionResult* Result = nullptr;
			UStreamMediaSource* Source = State->Source.Get();
			const FString Raised = CaptureRaisedErrors([Subsystem, Source, &Result]() { Result = Subsystem->InspectSourceAsync(Source); });
			TestTrue(TEXT("InspectSourceAsync raises nothing for a source it can open"), Raised.IsEmpty());
			State->ScriptResult.Reset(Result);
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State, Subsystem]() -> bool
		{
			if (State->ScriptResult.IsValid() && !State->ScriptResult->bIsComplete && FPlatformTime::Seconds() < State->Deadline)
			{
				return false;
			}
			if (!State->ScriptResult.IsValid())
			{
				AddError(TEXT("InspectSourceAsync returned no result."));
			}
			else
			{
				TestTrue(TEXT("The script result completes"), State->ScriptResult->bIsComplete);
				TestTrue(TEXT("The script result completes without error"), State->ScriptResult->Error.IsEmpty());
				TestEqual(TEXT("The script result names the player"), State->ScriptResult->Value.PlayerName, FakePlayerName);
				TestEqual(TEXT("The script result gives the duration"), State->ScriptResult->Value.Duration, FTimespan::FromSeconds(12.5));
			}

			// Fail path from script
			State->Behavior->OpenOutcome = EFakeOpenOutcome::Failed;
			UMediaSourceInspectionResult* Result = nullptr;
			UStreamMediaSource* Source = State->Source.Get();
			const FString Raised = CaptureRaisedErrors([Subsystem, Source, &Result]() { Result = Subsystem->InspectSourceAsync(Source); });
			TestTrue(TEXT("InspectSourceAsync raises nothing for an open that fails later"), Raised.IsEmpty());
			State->ScriptResult.Reset(Result);
			State->Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
			return true;
		}));

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, State, MediaModule]() -> bool
		{
			if (State->ScriptResult.IsValid() && !State->ScriptResult->bIsComplete && FPlatformTime::Seconds() < State->Deadline)
			{
				return false;
			}
			if (!State->ScriptResult.IsValid())
			{
				AddError(TEXT("InspectSourceAsync returned no result for an open that fails later."));
			}
			else
			{
				TestTrue(TEXT("The failed script result completes"), State->ScriptResult->bIsComplete);
				TestTrue(TEXT("The failed script result gives the player's reason"),
					State->ScriptResult->Error.Contains(TEXT("InspectorTestPlayer: fake decoder failure")));
				TestTrue(TEXT("The failed script result lists the errors"), State->ScriptResult->Errors.Num() == 1
					&& State->ScriptResult->Errors[0].Code == EMediaErrorCode::CorruptMedia);
			}

			// The facade keeps the fake player until garbage collection and finds its name through the factory: the
			// inspections closed their players, so only collect before the factory goes.
			State->ScriptResult.Reset();
			CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
			MediaModule->UnregisterPlayerFactory(*State->Factory);
			State->Factory.Reset();
			return true;
		}));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
