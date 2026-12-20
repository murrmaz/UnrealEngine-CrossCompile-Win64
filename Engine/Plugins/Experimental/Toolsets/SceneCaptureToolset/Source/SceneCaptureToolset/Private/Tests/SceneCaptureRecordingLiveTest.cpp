// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR && WITH_SCENECAPTURE_REALTIME_RECORDER

#include "CanvasTypes.h"
#include "Containers/Ticker.h"
#include "Debug/DebugDrawService.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Engine/Canvas.h"
#include "Engine/GameViewportClient.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "LevelEditorViewport.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "GameFramework/GameModeBase.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Math/Color.h"
#include "MediaToolsetVideo/VideoFrameReader.h"
#include "RealtimeRecorderSubsystem.h"
#include "RecorderVideoProducer.h"
#include "Misc/App.h"
#include "Misc/Base64.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "PlayInEditorDataTypes.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "Recording/EditorViewportRegistry.h"
#include "Recording/RecordingFrameSource.h"
#include "Recording/SceneCaptureRecorder.h"
#include "SceneCaptureRecordingTypes.h"
#include "SceneCaptureToolset.h"
#include "SceneCaptureAsyncTestUtils.h"
#include "SEditorViewport.h"
#include "Slate/SceneViewport.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "ToolsetRegistry/ToolCallExceptionHandler.h"
#include "UnrealClient.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "Widgets/Colors/SColorBlock.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWidget.h"
#include "Widgets/SWindow.h"

namespace
{
	namespace SceneCaptureRecording = UE::SceneCaptureToolset::Recording;

	constexpr double PollTimeoutSeconds = 60.0;
	const TCHAR* const CubePath = TEXT("/Engine/BasicShapes/Cube.Cube");
	/** Frames PIE runs before recording starts, so its viewport is laid out and presenting. */
	constexpr uint64 PIEWarmupFrames = 30;

	/** What the recording asked of the real viewport source, as seen through FLoggingSource. */
	struct FSourceLog
	{
		TArray<TWeakPtr<SWidget>> Attached;
		int32 AttachCount = 0;
		int32 DetachCount = 0;
		/** The source's test counters, refreshed on every tick and at Stop. */
		SceneCaptureRecording::FFrameSourceTestCounters Counters;
		/** Recorder ticks in which the source found nothing presenting the viewport. */
		int32 HiddenTicks = 0;
	};

	/** Ticks with the viewport shown that prove capture runs from where it is now; a few rule out a straggler. */
	constexpr int32 FramesToShowCapture = 3;

	/** Ticks waited for in a window the viewport moved to. */
	constexpr int32 SteadyFramesAfterMove = 10;

	/** The real viewport source, logging its calls so a test can find the widgets the indicator attached and what it saw. */
	class FLoggingSource final : public SceneCaptureRecording::IRecordingFrameSource
	{
	public:
		FLoggingSource(TUniquePtr<SceneCaptureRecording::IRecordingFrameSource>&& InInner, const TSharedRef<FSourceLog>& InLog)
			: Inner(MoveTemp(InInner))
			, Log(InLog)
		{
		}

		virtual FIntPoint GetOutputSize() const override
		{
			return Inner->GetOutputSize();
		}

		virtual bool IsAlive() const override
		{
			return Inner->IsAlive();
		}

		virtual TSharedRef<UE::RealtimeRecorder::IVideoProducer, ESPMode::ThreadSafe> GetProducer() override
		{
			return Inner->GetProducer();
		}

		virtual void Tick() override
		{
			const SceneCaptureRecording::FFrameSourceTestCounters Before = Inner->GetCountersForTesting();
			Inner->Tick();
			Log->Counters = Inner->GetCountersForTesting();
			Log->HiddenTicks += Log->Counters.HiddenSkips - Before.HiddenSkips;
		}

		virtual void CollectWarnings(TArray<FString>& OutWarnings) override
		{
			Inner->CollectWarnings(OutWarnings);
		}

		virtual void Stop() override
		{
			Inner->Stop();
			Log->Counters = Inner->GetCountersForTesting();
		}

		virtual void AttachOverlay(const TSharedRef<SWidget>& Widget) override
		{
			++Log->AttachCount;
			Log->Attached.Add(Widget);
			Inner->AttachOverlay(Widget);
		}

		virtual void DetachOverlay(const TSharedRef<SWidget>& Widget) override
		{
			++Log->DetachCount;
			Inner->DetachOverlay(Widget);
		}

		virtual TOptional<FVector2D> GetViewportTopRightOnScreen() const override
		{
			return Inner->GetViewportTopRightOnScreen();
		}

		virtual FString GetViewportName() const override
		{
			return Inner->GetViewportName();
		}

		virtual SceneCaptureRecording::FFrameSourceTestCounters GetCountersForTesting() const override
		{
			return Inner->GetCountersForTesting();
		}

	private:
		TUniquePtr<SceneCaptureRecording::IRecordingFrameSource> Inner;
		TSharedRef<FSourceLog> Log;
	};
	TArray<TSharedRef<SWindow>> FindRecordingWindows()
	{
		TArray<TSharedRef<SWindow>> Found;
		for (const TSharedRef<SWindow>& Window : FSlateApplication::Get().GetTopLevelWindows())
		{
			if (Window->GetTitle().ToString() == TEXT("Viewport recording"))
			{
				Found.Add(Window);
			}
		}
		return Found;
	}

	/** Red well clear of the other channels, as the indicator border is wherever it does not share chroma with the scene. */
	bool IsRedDominant(const FColor& Color)
	{
		return Color.R >= 96 && Color.R > 2 * FMath::Max(Color.G, Color.B);
	}

	FString DescribeColor(const FColor& Color)
	{
		return FString::Printf(TEXT("(R=%d G=%d B=%d)"), Color.R, Color.G, Color.B);
	}

	FString DescribeViewport(const FSceneCaptureEditorViewport& Viewport)
	{
		return FString::Printf(TEXT("%s '%s' %s Asset='%s' %dx%d LastInteracted=%d Visible=%d"), *Viewport.ViewportId.ToString(), *Viewport.DisplayName,
			Viewport.Kind == ESceneCaptureViewportKind::LevelEditor ? TEXT("LevelEditor") : TEXT("AssetEditor"), *Viewport.AssetPath,
			Viewport.Size.X, Viewport.Size.Y, Viewport.bIsLastInteracted ? 1 : 0, Viewport.bIsVisible ? 1 : 0);
	}

	TOptional<FSceneCaptureEditorViewport> FindCubeEditorViewport()
	{
		for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
		{
			if (Viewport.Kind == ESceneCaptureViewportKind::AssetEditor && (Viewport.AssetPath == CubePath || Viewport.DisplayName.Contains(TEXT("Cube"))))
			{
				return Viewport;
			}
		}
		return {};
	}

	TOptional<FSceneCaptureEditorViewport> FindVisibleLevelViewport()
	{
		for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
		{
			if (Viewport.Kind == ESceneCaptureViewportKind::LevelEditor && Viewport.bIsVisible && Viewport.Size.X > 0 && Viewport.Size.Y > 0)
			{
				return Viewport;
			}
		}
		return {};
	}

	/** Wall time since Slate's last tick began, which is what SEditorViewport::IsVisible's 0.25 s threshold is up against. */
	double GetSecondsSinceSlateTick()
	{
		return FPlatformTime::Seconds() - FSlateApplication::Get().GetCurrentTime();
	}

	/** The colour averaged over the central half of Frame in each direction. */
	FColor GetMeanCentreColor(FImage& Frame)
	{
		const TArrayView64<FColor> Pixels = Frame.AsBGRA8();
		uint64 SumR = 0;
		uint64 SumG = 0;
		uint64 SumB = 0;
		uint64 Count = 0;
		for (int64 Y = Frame.SizeY / 4; Y < Frame.SizeY * 3 / 4; ++Y)
		{
			for (int64 X = Frame.SizeX / 4; X < Frame.SizeX * 3 / 4; ++X)
			{
				const FColor& Pixel = Pixels[Y * Frame.SizeX + X];
				SumR += Pixel.R;
				SumG += Pixel.G;
				SumB += Pixel.B;
				++Count;
			}
		}
		if (Count == 0)
		{
			return FColor::Black;
		}
		return FColor(static_cast<uint8>(SumR / Count), static_cast<uint8>(SumG / Count), static_cast<uint8>(SumB / Count));
	}

	int32 GetColorDistance(const FColor& A, const FColor& B)
	{
		return FMath::Abs(A.R - B.R) + FMath::Abs(A.G - B.G) + FMath::Abs(A.B - B.B);
	}
}

BEGIN_DEFINE_SPEC(FSceneCaptureRecordingLiveSpec, "AIAssistant.Toolsets.SceneCaptureRecordingLive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
	FString Directory;
	FTSTicker::FDelegateHandle PollHandle;
	TStrongObjectPtr<UToolCallAsyncResultSceneCaptureRecording> Result;
	TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings;
	FGuid RecordingId;
	bool bLive = false;
	/** Set once a test opens the cube's Static Mesh Editor, so teardown closes it. */
	bool bOpenedCubeEditor = false;
	/** The level-viewport frame a test compares an asset-editor frame against. */
	FImage LevelFrame;
	/** A window a test hid, shown again in teardown. */
	TWeakPtr<SWindow> HiddenWindow;
	/** The cube editor tab whose content the window-move test took, that content, and the window it took it to. */
	TWeakPtr<SDockTab> MovedTab;
	TSharedPtr<SWidget> MovedContent;
	TSharedPtr<SWindow> MoveWindow;
	/** Set by StartPIE, so the editor-viewport tests still fail on any error these categories log. */
	bool bIgnorePIEStartupNoise = false;
	/** r.MediaToolsetVideo.Backend before a test changed it, for LatentAfterEach to restore. */
	TOptional<FString> SavedVideoBackend;

	/**
	 * Errors the host project's game instance logs whenever standalone PIE starts without a backend session.
	 * They have nothing to do with recording, and ensures and every other category still fail the test.
	 */
	virtual bool ShouldCaptureLogCategory(const FName& Category) const override
	{
		static const TSet<FName> PIEStartupNoise = {
			// The game instance's input-mode tags, set before PIE has a player input to apply them to.
			"LogEnhancedInput",
			// Entitlement queries, which have no Magpie interface without a backend login.
			"LogFortMagpiePlayerInterfaceSubsystem",
			// Game feature actions looking for the Athena game state, which the base game mode used here never spawns.
			"LogGameFeatures",
			// The game instance's backend responses, which are empty without a session.
			"LogJson",
			// Locker config lookups, which need a backend profile.
			"LogLoadoutGameDataSubsystem",
			// Lobby schemas, which the online services register only with a backend.
			"LogOnlineSchema",
			"LogOnlineServices",
			// The game instance's session token, which does not exist without a backend login.
			"LogSessionToken",
		};
		return !bIgnorePIEStartupNoise || !PIEStartupNoise.Contains(Category);
	}

	SceneCaptureRecording::FSceneCaptureRecorder& Recorder()
	{
		return SceneCaptureRecording::FSceneCaptureRecorder::Get();
	}

	/** Records into Directory with the indicator shown; CreateSource is left at its default when unset. */
	void InstallHooks(TFunction<TUniquePtr<SceneCaptureRecording::IRecordingFrameSource>(const FSceneCaptureRecordingOptions&, FIntPoint&, FString&)> CreateSource = nullptr)
	{
		SceneCaptureRecording::FRecorderHooks Hooks;
		Hooks.RecordingsDirectory = Directory;
		Hooks.bShowIndicator = true;
		Hooks.CreateSource = MoveTemp(CreateSource);
		Recorder().SetHooksForTesting(MoveTemp(Hooks));
	}

	/** Polls Condition every tick, then runs Then; after PollTimeoutSeconds, fails the test and calls Done. */
	void WaitUntil(const FString& What, TFunction<bool()> Condition, TFunction<void()> Then, const FDoneDelegate& Done)
	{
		const double DeadlineSeconds = FPlatformTime::Seconds() + PollTimeoutSeconds;
		PollHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([this, What, Condition, Then, Done, DeadlineSeconds](float)
		{
			if (Condition())
			{
				PollHandle.Reset();
				Then();
				return false;
			}
			if (FPlatformTime::Seconds() > DeadlineSeconds)
			{
				PollHandle.Reset();
				AddError(FString::Printf(TEXT("Timed out after %.0f s waiting for %s"), PollTimeoutSeconds, *What));
				Done.Execute();
				return false;
			}
			return true;
		}));
	}

	/** Waits Seconds of wall time, then runs Then. */
	void WaitSeconds(double Seconds, TFunction<void()> Then, const FDoneDelegate& Done)
	{
		const double UntilSeconds = FPlatformTime::Seconds() + Seconds;
		WaitUntil(FString::Printf(TEXT("%.1f s to pass"), Seconds), [UntilSeconds]()
		{
			return FPlatformTime::Seconds() >= UntilSeconds;
		}, MoveTemp(Then), Done);
	}

	/** Starts PIE in the default play mode and runs Then once it has presented PIEWarmupFrames frames. */
	void StartPIE(TFunction<void()> Then, const FDoneDelegate& Done)
	{
		// A single standalone instance on the base game mode: the project's own game modes and its client-server
		// PIE expect a backend session, and log errors and ensures without one that have nothing to do with recording.
		bIgnorePIEStartupNoise = true;
		PlaySettings.Reset(DuplicateObject(GetDefault<ULevelEditorPlaySettings>(), GetTransientPackage()));
		PlaySettings->SetPlayNetMode(EPlayNetMode::PIE_Standalone);
		PlaySettings->SetPlayNumberOfClients(1);
		PlaySettings->bLaunchSeparateServer = false;
		FRequestPlaySessionParams Params;
		Params.WorldType = EPlaySessionWorldType::PlayInEditor;
		Params.EditorPlaySettings = PlaySettings.Get();
		Params.GameModeOverride = AGameModeBase::StaticClass();
		GEditor->RequestPlaySession(Params);
		WaitUntil(TEXT("PIE to start"), []()
		{
			return GEditor->PlayWorld != nullptr;
		}, [this, Then, Done]()
		{
			const uint64 StartFrame = GFrameCounter;
			WaitUntil(TEXT("PIE to warm up"), [StartFrame]()
			{
				return GEditor->PlayWorld != nullptr && GFrameCounter >= StartFrame + PIEWarmupFrames;
			}, Then, Done);
		}, Done);
	}

	void EndPIE(TFunction<void()> Then, const FDoneDelegate& Done)
	{
		if (GEditor->PlayWorld)
		{
			GEditor->RequestEndPlayMap();
		}
		WaitUntil(TEXT("PIE to end"), []()
		{
			return GEditor->PlayWorld == nullptr;
		}, MoveTemp(Then), Done);
	}

	/** Stops RecordingId into Result and runs Then once it completes. */
	void StopRecording(const FGuid& InRecordingId, TFunction<void()> Then, const FDoneDelegate& Done)
	{
		Result.Reset(NewObject<UToolCallAsyncResultSceneCaptureRecording>());
		Recorder().Stop(InRecordingId, Result.Get());
		WaitUntil(TEXT("the recording to settle"), [this]()
		{
			return Result->bIsComplete;
		}, MoveTemp(Then), Done);
	}

	/**
	 * Polls until Async completes, then runs Then with what it completed with. This spec's LatentIt steps are driven by the core ticker,
	 * so the wait polls there like WaitUntil: a latent automation command queued from a tick would sit behind the step awaiting Done.
	 */
	void WaitForCapture(UToolCallAsyncResultSceneCapture* Async, TFunction<void(SceneCaptureTestUtils::FCaptureOutcome&&)> Then, const FDoneDelegate& Done)
	{
		const TSharedRef<TStrongObjectPtr<UToolCallAsyncResultSceneCapture>> Held = MakeShared<TStrongObjectPtr<UToolCallAsyncResultSceneCapture>>(Async);
		WaitUntil(TEXT("the capture to complete"), [Held]()
		{
			return !Held->IsValid() || (*Held)->bIsComplete;
		}, [Held, Then = MoveTemp(Then)]()
		{
			Then(SceneCaptureTestUtils::ReadCapture(Held->Get()));
		}, Done);
	}

	/** Starts a recording that must succeed. Returns false, having failed the test, if it does not. */
	bool StartRecording(const FSceneCaptureRecordingOptions& Options)
	{
		FSceneCaptureRecordingStatus Status;
		FString Error;
		const bool bStarted = Recorder().Start(Options, {}, Status, Error);
		TestTrue(FString::Printf(TEXT("Start succeeds (error: '%s')"), *Error), bStarted);
		RecordingId = Status.RecordingId;
		return bStarted;
	}

	FSceneCaptureRecordingOptions MakeEditorViewportOptions() const
	{
		FSceneCaptureRecordingOptions Options;
		Options.Source = ESceneCaptureRecordingSource::EditorViewport;
		Options.MaxResolution = 640;
		Options.FrameRate = 15.f;
		Options.MaxDurationSeconds = 60.f;
		return Options;
	}

	/** Check the video-only PIE recording, including the indicator and world identity. */
	void RecordPIEViewportAndCheck(const FDoneDelegate& Done)
	{
		StartPIE([this, Done]()
		{
			FSceneCaptureRecordingOptions Options;
			Options.Source = ESceneCaptureRecordingSource::GameViewport;
			Options.World = GEditor->PlayWorld;
			Options.MaxResolution = 640;
			Options.FrameRate = 0.f;
			Options.MaxDurationSeconds = 60.f;
			Result.Reset(USceneCaptureToolset::RecordViewport(Options, 2.0f));
			WaitUntil(TEXT("RecordViewport to complete"), [this]()
			{
				return Result->bIsComplete;
			}, [this, Done]()
			{
				if (const TUniquePtr<UE::MediaToolsetVideo::IVideoFrameReader> Reader = OpenResultVideo())
				{
					const UE::MediaToolsetVideo::FVideoFileInfo& Info = Reader->GetInfo();
					TestTrue(FString::Printf(TEXT("Duration %.3f s is in [1.5, 2.6]"), Info.DurationSeconds), Info.DurationSeconds >= 1.5 && Info.DurationSeconds <= 2.6);
					TestTrue(FString::Printf(TEXT("FrameCount %lld is at least 10"), Info.FrameCount), Info.FrameCount >= 10);
					TestFalse(TEXT("Viewport recordings are video-only by default"), Info.bHasAudio);

					FImage Frame;
					double ActualTime = 0.0;
					FString Error;
					if (TestTrue(FString::Printf(TEXT("The frame at 1.0 s decodes (error: '%s')"), *Error), Reader->ReadFrameAt(1.0, Frame, ActualTime, []()
					{
						return false;
					}, Error)))
					{
						const TArrayView64<FColor> Pixels = Frame.AsBGRA8();
						const int64 Width = Frame.SizeX;
						const int64 MidRow = Frame.SizeY / 2;
						// Column 0, not 1: downscaled 3:1 from a 1920-wide window, the 3-pixel border is one output column.
						const FColor EdgePixel = Pixels[MidRow * Width];
						// Column 2 is scene just past the 4:2:0 chroma pair that column 0 shares with column 1. Sharing chroma
						// with the scene raises the border's decoded G and B with the scene's brightness, so the border is
						// judged by how much redder it is than the scene beside it rather than by a fixed ratio.
						const FColor BesidePixel = Pixels[MidRow * Width + 2];
						const FColor CenterPixel = Pixels[MidRow * Width + Width / 2];
						const int32 EdgeRedExcess = EdgePixel.R - FMath::Max(EdgePixel.G, EdgePixel.B);
						const int32 BesideRedExcess = BesidePixel.R - FMath::Max(BesidePixel.G, BesidePixel.B);
						// A green or blue scene beside the border has a negative excess, which must not add to the border's margin.
						const int32 RedMargin = EdgeRedExcess - FMath::Max(BesideRedExcess, 0);
						TestTrue(FString::Printf(TEXT("The pixel at (0, H/2) is the red indicator border: %s is redder than the scene beside it %s by %d, at least 48"),
							*DescribeColor(EdgePixel), *DescribeColor(BesidePixel), RedMargin), EdgePixel.R >= 96 && RedMargin >= 48);
						TestFalse(FString::Printf(TEXT("The center pixel is scene, not border %s"), *DescribeColor(CenterPixel)), IsRedDominant(CenterPixel));
					}
				}
				for (const FString& Warning : Result->Value.Warnings)
				{
					TestFalse(FString::Printf(TEXT("No dropped-frames warning at 640 (got '%s')"), *Warning), Warning.Contains(TEXT("dropped")));
				}
				const TOptional<FSceneCaptureWorldInfo>& World = Result->Value.World;
				TestTrue(TEXT("The result identifies the PIE world"), World.IsSet() && World->WorldType == EWorldType::PIE && !World->MapPath.IsEmpty());
				TestTrue(TEXT("The result holds no pointer to the PIE world, so it can outlive PIE"), World.IsSet() && World->World == nullptr);
				EndPIE([Done]()
				{
					Done.Execute();
				}, Done);
			}, Done);
		}, Done);
	}

	/** Checks Result succeeded and its file decodes with the reported size. Returns the opened reader, or null. */
	TUniquePtr<UE::MediaToolsetVideo::IVideoFrameReader> OpenResultVideo()
	{
		if (!TestTrue(FString::Printf(TEXT("The recording succeeded (error: '%s')"), *Result->Error), Result->Error.IsEmpty()))
		{
			return nullptr;
		}
		const FSceneCaptureRecordingResult& Value = Result->Value;
		if (!TestTrue(FString::Printf(TEXT("%s exists"), *Value.FilesystemPath), IFileManager::Get().FileExists(*Value.FilesystemPath)))
		{
			return nullptr;
		}
		TestFalse(TEXT("No .partial is left beside the file"), IFileManager::Get().FileExists(*(Value.FilesystemPath + TEXT(".partial"))));
		TUniquePtr<UE::MediaToolsetVideo::IVideoFrameReader> Reader = UE::MediaToolsetVideo::IVideoFrameReader::Create();
		if (!TestTrue(TEXT("A reader exists"), Reader.IsValid()))
		{
			return nullptr;
		}
		FString Error;
		if (!Reader->Open(Value.FilesystemPath, Error))
		{
			AddError(FString::Printf(TEXT("Failed to open %s: %s"), *Value.FilesystemPath, *Error));
			return nullptr;
		}
		TestEqual(TEXT("Decoded dimensions match the result"), Reader->GetInfo().Dimensions, FIntPoint(Value.Width, Value.Height));
		AddInfo(FString::Printf(TEXT("%dx%d, %.3f s, %lld frames in the file; result FrameCount %d, Dropped %d, AchievedFrameRate %.2f, Warnings: %s"),
			Value.Width, Value.Height, Reader->GetInfo().DurationSeconds, Reader->GetInfo().FrameCount, Value.FrameCount, Value.DroppedFrameCount,
			Value.AchievedFrameRate, *FString::Join(Value.Warnings, TEXT(" | "))));
		return Reader;
	}

	/** Opens the Static Mesh Editor on the cube and runs Then once ListEditorViewports shows its viewport sized and painting. */
	void OpenCubeEditor(TFunction<void(const FSceneCaptureEditorViewport&)> Then, const FDoneDelegate& Done)
	{
		UStaticMesh* Cube = LoadObject<UStaticMesh>(nullptr, CubePath);
		UAssetEditorSubsystem* AssetEditorSubsystem = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!TestNotNull(TEXT("The cube loads"), Cube) || !TestNotNull(TEXT("The asset editor subsystem exists"), AssetEditorSubsystem))
		{
			Done.Execute();
			return;
		}
		bOpenedCubeEditor = true;
		TestTrue(TEXT("The Static Mesh Editor opens"), AssetEditorSubsystem->OpenEditorForAsset(Cube));
		WaitUntil(TEXT("the cube editor's viewport to be listed, sized and painting"), []()
		{
			const TOptional<FSceneCaptureEditorViewport> Viewport = FindCubeEditorViewport();
			return Viewport.IsSet() && Viewport->Size.X > 0 && Viewport->Size.Y > 0 && Viewport->bIsVisible;
		}, [this, Then]()
		{
			for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
			{
				AddInfo(FString::Printf(TEXT("Listed: %s"), *DescribeViewport(Viewport)));
			}
			Then(FindCubeEditorViewport().GetValue());
		}, Done);
	}

	void CloseCubeEditor()
	{
		if (UStaticMesh* Cube = FindObject<UStaticMesh>(nullptr, CubePath))
		{
			GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->CloseAllEditorsForAsset(Cube);
		}
	}

	/** Reads the frame at TimeSeconds of Result's file into OutFrame. False, having failed the test, if it cannot. */
	bool ReadResultFrame(double TimeSeconds, FImage& OutFrame)
	{
		const TUniquePtr<UE::MediaToolsetVideo::IVideoFrameReader> Reader = OpenResultVideo();
		if (!Reader)
		{
			return false;
		}
		double ActualTime = 0.0;
		FString Error;
		const bool bRead = Reader->ReadFrameAt(TimeSeconds, OutFrame, ActualTime, []()
		{
			return false;
		}, Error);
		return TestTrue(FString::Printf(TEXT("The frame at %.1f s decodes (error: '%s')"), TimeSeconds, *Error), bRead);
	}

	FSceneCaptureRecordingOptions MakeViewportIdOptions(const FGuid& ViewportId) const
	{
		FSceneCaptureRecordingOptions Options = MakeEditorViewportOptions();
		Options.ViewportId = ViewportId;
		return Options;
	}

	/** The cube editor's major tab, whose content the window tests move, or null if the editor is not open. */
	TSharedPtr<SDockTab> FindCubeEditorTab() const
	{
		UStaticMesh* CubeMesh = FindObject<UStaticMesh>(nullptr, CubePath);
		IAssetEditorInstance* CubeEditor = CubeMesh ? GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->FindEditorForAsset(CubeMesh, false) : nullptr;
		const TSharedPtr<FTabManager> CubeTabManager = CubeEditor ? CubeEditor->GetAssociatedTabManager() : nullptr;
		return CubeTabManager ? CubeTabManager->GetOwnerTab() : nullptr;
	}

	/** Records through the real viewport source, logged into Log. */
	void InstallLoggingHooks(const TSharedRef<FSourceLog>& Log)
	{
		InstallHooks([Log](const FSceneCaptureRecordingOptions& Options, FIntPoint& OutOutputSize, FString& OutError) -> TUniquePtr<SceneCaptureRecording::IRecordingFrameSource>
		{
			TUniquePtr<SceneCaptureRecording::IRecordingFrameSource> Inner = SceneCaptureRecording::CreateViewportFrameSource(Options, OutOutputSize, OutError);
			if (!Inner)
			{
				return nullptr;
			}
			return MakeUnique<FLoggingSource>(MoveTemp(Inner), Log);
		});
	}

	bool IsRecording()
	{
		const TOptional<FSceneCaptureRecordingStatus> Status = Recorder().GetActiveStatus();
		return Status.IsSet() && Status->bActive;
	}

	/** Returns content the window tests took back to its tab, then destroys any window it was moved to. */
	void RestoreMovedContent()
	{
		if (MoveWindow)
		{
			MoveWindow->SetContent(SNullWidget::NullWidget);
		}
		if (const TSharedPtr<SDockTab> Tab = MovedTab.Pin(); Tab && MovedContent)
		{
			Tab->SetContent(MovedContent.ToSharedRef());
		}
		if (MoveWindow)
		{
			FSlateApplication::Get().DestroyWindowImmediately(MoveWindow.ToSharedRef());
		}
		MovedTab.Reset();
		MovedContent.Reset();
		MoveWindow.Reset();
	}

	/**
	 * Whether these tests can record here: a rendering editor with Slate, and a platform with a video writer. When
	 * not, OutSkipReason says why. Skips are info, not warnings, since a warning counts against the test on Horde.
	 */
	bool CanRecordLive(FString& OutSkipReason)
	{
		if (!FApp::CanEverRender() || !FSlateApplication::IsInitialized() || GEditor == nullptr)
		{
			OutSkipReason = TEXT("Skipped: these tests need a rendering editor with Slate; run UnrealEditor.exe without -nullrhi.");
			return false;
		}
		if (!GEngine || !GEngine->GetEngineSubsystem<URealtimeRecorderSubsystem>())
		{
			OutSkipReason = TEXT("Skipped: the Realtime Recorder subsystem, which records viewports, is not running.");
			return false;
		}
		// ResetForTesting discards every outstanding request, including recordings still finalizing.
		if (Recorder().GetActiveStatus().IsSet())
		{
			OutSkipReason = TEXT("Skipped: an existing viewport recording is active or finalizing.");
			return false;
		}
		return true;
	}

	bool CanVerifyRecording()
	{
		if (!bLive)
		{
			return false;
		}
		FString Reason;
		if (!UE::MediaToolsetVideo::IVideoFrameReader::IsAvailable(Reason))
		{
			AddInfo(FString::Printf(TEXT("Skipped: %s"), *Reason));
			return false;
		}
		return true;
	}

	int32 CountFilesForRecording(const FGuid& InRecordingId) const
	{
		TArray<FString> Files;
		IFileManager::Get().FindFiles(Files, *FPaths::Combine(Directory, FString::Printf(TEXT("*_%s.mp4*"), *InRecordingId.ToString(EGuidFormats::Base36Encoded))), true, false);
		return Files.Num();
	}
END_DEFINE_SPEC(FSceneCaptureRecordingLiveSpec)

void FSceneCaptureRecordingLiveSpec::Define()
{
	BeforeEach([this]()
	{
		bIgnorePIEStartupNoise = false;
		FString SkipReason;
		bLive = CanRecordLive(SkipReason);
		if (!bLive)
		{
			AddInfo(SkipReason);
			return;
		}
		Directory = FPaths::ConvertRelativePathToFull(FPaths::Combine(FPaths::ProjectSavedDir(), TEXT("Temp"), TEXT("SceneCaptureRecordingLiveTests"),
			FGuid::NewGuid().ToString(EGuidFormats::Digits)));
		IFileManager::Get().MakeDirectory(*Directory, true);
		Recorder().ResetForTesting();
		InstallHooks();
	});

	LatentAfterEach(FTimespan::FromSeconds(90.0), [this](const FDoneDelegate& Done)
	{
		if (PollHandle.IsValid())
		{
			FTSTicker::GetCoreTicker().RemoveTicker(PollHandle);
			PollHandle.Reset();
		}
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		Recorder().ResetForTesting();
		Recorder().SetHooksForTesting({});
		if (SavedVideoBackend.IsSet())
		{
			if (IConsoleVariable* const BackendVariable = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MediaToolsetVideo.Backend")))
			{
				BackendVariable->Set(*SavedVideoBackend.GetValue(), ECVF_SetByCode);
			}
			SavedVideoBackend.Reset();
		}
		Result.Reset();
		LevelFrame = FImage();
		if (const TSharedPtr<SWindow> Window = HiddenWindow.Pin())
		{
			Window->ShowWindow();
		}
		HiddenWindow.Reset();
		RestoreMovedContent();
		if (bOpenedCubeEditor)
		{
			bOpenedCubeEditor = false;
			CloseCubeEditor();
		}
		const auto Cleanup = [this, Done]()
		{
			IFileManager::Get().DeleteDirectory(*Directory, false, true);
			Done.Execute();
		};
		if (GEditor->PlayWorld)
		{
			EndPIE(Cleanup, FDoneDelegate::CreateLambda(Cleanup));
		}
		else
		{
			Cleanup();
		}
	});

	LatentIt(TEXT("CaptureGameViewportIncludesTheUIOverTheViewport"), FTimespan::FromSeconds(300.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		StartPIE([this, Done]()
		{
			// A red block over the whole viewport, added the way UMG adds a widget to the viewport
			const TSharedRef<SWidget> RedBlock = SNew(SColorBlock).Color(FLinearColor::Red);
			GEditor->PlayWorld->GetGameViewport()->AddViewportWidgetContent(RedBlock, 10000);
			// Ending PIE right after it starts cancels the network service registration, which logs an error
			WaitSeconds(2.0, [this, Done, RedBlock]()
			{
				WaitForCapture(USceneCaptureToolset::CaptureGameViewport(GEditor->PlayWorld), [this, Done, RedBlock](SceneCaptureTestUtils::FCaptureOutcome&& Outcome)
				{
					const FSceneCaptureResult& Capture = Outcome.Result;
					GEditor->PlayWorld->GetGameViewport()->RemoveViewportWidgetContent(RedBlock);

					TArray<uint8> Png;
					FImage Image;
					if (TestTrue(TEXT("Capture decodes"),
						FBase64::Decode(Capture.Image.Data, Png) && FImageUtils::DecompressImage(Png.GetData(), Png.Num(), Image)))
					{
						const FColor Center = Image.AsBGRA8()[Image.SizeY / 2 * Image.SizeX + Image.SizeX / 2];
						TestTrue(FString::Printf(TEXT("Center pixel %s is the red block"), *Center.ToString()),
							Center.R > 200 && Center.G < 50 && Center.B < 50);
					}
					Done.Execute();
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("CaptureGameViewportIncludesTheDebugCanvas"), FTimespan::FromSeconds(300.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		StartPIE([this, Done]()
		{
			// A red tile over the whole viewport, drawn on the debug canvas the way showdebug and stat text are
			const FDebugDrawerHandle DebugDrawHandle = UDebugDrawService::Register(TEXT("Game"), FDebugDrawDelegate::CreateLambda(
				[] AUTORTFM_ENABLE (UCanvas* Canvas, APlayerController*)
				{
					Canvas->Canvas->DrawTile(0.0, 0.0, Canvas->ClipX, Canvas->ClipY, 0.f, 0.f, 1.f, 1.f, FLinearColor::Red);
				}));
			WaitSeconds(2.0, [this, Done, DebugDrawHandle]()
			{
				// PIE reads the window before CaptureGameViewport returns, so the tile can go now
				UToolCallAsyncResultSceneCapture* const Async = USceneCaptureToolset::CaptureGameViewport(GEditor->PlayWorld);
				UDebugDrawService::Unregister(DebugDrawHandle);
				WaitForCapture(Async, [this, Done](SceneCaptureTestUtils::FCaptureOutcome&& Outcome)
				{
					const FSceneCaptureResult& Capture = Outcome.Result;
					TArray<uint8> Png;
					FImage Image;
					if (TestTrue(TEXT("Capture decodes"),
						FBase64::Decode(Capture.Image.Data, Png) && FImageUtils::DecompressImage(Png.GetData(), Png.Num(), Image)))
					{
						const FColor Center = Image.AsBGRA8()[Image.SizeY / 2 * Image.SizeX + Image.SizeX / 2];
						TestTrue(FString::Printf(TEXT("Center pixel %s is the red debug tile"), *Center.ToString()),
							Center.R > 200 && Center.G < 50 && Center.B < 50);
					}
					Done.Execute();
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("CaptureGameViewportWithoutAVisibleWidgetPathCapturesTheScene"), FTimespan::FromSeconds(300.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		StartPIE([this, Done]()
		{
			WaitSeconds(2.0, [this, Done]()
			{
				// A collapsed viewport has no visible widget path, like one in a background tab
				const TSharedPtr<SViewport> ViewportWidget = GEditor->PlayWorld->GetGameViewport()->GetGameViewportWidget();
				if (!TestNotNull(TEXT("PIE viewport widget"), ViewportWidget.Get()))
				{
					Done.Execute();
					return;
				}
				const EVisibility Visibility = ViewportWidget->GetVisibility();
				ViewportWidget->SetVisibility(EVisibility::Collapsed);
				WaitForCapture(USceneCaptureToolset::CaptureGameViewport(GEditor->PlayWorld), [this, Done, ViewportWidget, Visibility](SceneCaptureTestUtils::FCaptureOutcome&& Outcome)
				{
					ViewportWidget->SetVisibility(Visibility);

					const FSceneCaptureResult& Capture = Outcome.Result;
					TestFalse(TEXT("Capture has an image"), Capture.Image.Data.IsEmpty());
					TestTrue(TEXT("Capture warns that the UI is left out"), Capture.Warnings.ContainsByPredicate(
						[](const FString& Warning) { return Warning.Contains(TEXT("could not be captured")); }));
					Done.Execute();
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("RecordsPIEViewport"), FTimespan::FromSeconds(300.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		RecordPIEViewportAndCheck(Done);
	});

	LatentIt(TEXT("RecordsRenderedPIEViewportWithAudio"), FTimespan::FromSeconds(300.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		StartPIE([this, Done]()
		{
			FSceneCaptureRecordingOptions Options;
			Options.World = GEditor->PlayWorld;
			Options.CapturePoint = ESceneCaptureRecordingCapturePoint::Rendered;
			Options.bCaptureAudio = true;
			Options.MaxResolution = 640;
			Result.Reset(USceneCaptureToolset::RecordViewport(Options, 2.0f));
			WaitUntil(TEXT("rendered recording with audio to complete"), [this]()
			{
				return Result->bIsComplete;
			}, [this, Done]()
			{
				if (const TUniquePtr<UE::MediaToolsetVideo::IVideoFrameReader> Reader = OpenResultVideo())
				{
					TestTrue(TEXT("MP4 has an audio track"), Reader->GetInfo().bHasAudio);
					TestTrue(TEXT("The rendered viewport produced multiple frames"), Result->Value.FrameCount > 1);
				}
				EndPIE([Done]()
				{
					Done.Execute();
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("PIEEndGivesViewportClosed"), FTimespan::FromSeconds(300.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		StartPIE([this, Done]()
		{
			FSceneCaptureRecordingOptions Options;
			Options.Source = ESceneCaptureRecordingSource::GameViewport;
			Options.World = GEditor->PlayWorld;
			Options.MaxResolution = 640;
			if (!StartRecording(Options))
			{
				Done.Execute();
				return;
			}
			WaitSeconds(0.5, [this, Done]()
			{
				EndPIE([this, Done]()
				{
					StopRecording(RecordingId, [this, Done]()
					{
						if (OpenResultVideo())
						{
							TestEqual(TEXT("StopReason"), Result->Value.StopReason, ESceneCaptureRecordingStopReason::ViewportClosed);
							TestTrue(TEXT("The file has frames"), Result->Value.FrameCount > 0);
						}
						Done.Execute();
					}, Done);
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("RecordsEditorViewport"), FTimespan::FromSeconds(120.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		Result.Reset(USceneCaptureToolset::RecordViewport(MakeEditorViewportOptions(), 1.0f));
		WaitUntil(TEXT("RecordViewport to complete"), [this]()
		{
			return Result->bIsComplete;
		}, [this, Done]()
		{
			if (const TUniquePtr<UE::MediaToolsetVideo::IVideoFrameReader> Reader = OpenResultVideo())
			{
				const double Duration = Reader->GetInfo().DurationSeconds;
				TestTrue(FString::Printf(TEXT("Duration %.3f s is in [0.6, 1.6]"), Duration), Duration >= 0.6 && Duration <= 1.6);
			}
			Done.Execute();
		}, Done);
	});

	LatentIt(TEXT("IndicatorLifecycle"), FTimespan::FromSeconds(120.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		const TSharedRef<FSourceLog> Log = MakeShared<FSourceLog>();
		InstallHooks([Log](const FSceneCaptureRecordingOptions& Options, FIntPoint& OutOutputSize, FString& OutError) -> TUniquePtr<SceneCaptureRecording::IRecordingFrameSource>
		{
			TUniquePtr<SceneCaptureRecording::IRecordingFrameSource> Inner = SceneCaptureRecording::CreateViewportFrameSource(Options, OutOutputSize, OutError);
			if (!Inner)
			{
				return nullptr;
			}
			return MakeUnique<FLoggingSource>(MoveTemp(Inner), Log);
		});
		if (!StartRecording(MakeEditorViewportOptions()))
		{
			Done.Execute();
			return;
		}

		FString SkipReason;
		TestFalse(TEXT("Live test setup refuses to reset an active recording"), CanRecordLive(SkipReason));
		TestTrue(TEXT("The recording remains active"), IsRecording());

		const TArray<TSharedRef<SWindow>> Windows = FindRecordingWindows();
		if (!TestEqual(TEXT("One recording window is open"), Windows.Num(), 1))
		{
			Done.Execute();
			return;
		}
		const TWeakPtr<SWindow> Window = Windows[0];
		// SWindow has no getter for its destroy override, so the override is checked by what it does: Alt+F4 and
		// every other close request arrive as RequestDestroyWindow.
		Windows[0]->RequestDestroyWindow();
		TestEqual(TEXT("One overlay is attached in the editor: the border"), Log->AttachCount, 1);
		const TSharedPtr<SWidget> Border = Log->Attached.Num() > 0 ? Log->Attached[0].Pin() : nullptr;
		TestTrue(TEXT("The border is in the viewport's widget tree"), Border.IsValid() && Border->GetParentWidget().IsValid());

		const uint64 RequestFrame = GFrameCounter;
		WaitUntil(TEXT("a few frames after the destroy request"), [RequestFrame]()
		{
			return GFrameCounter >= RequestFrame + 5;
		}, [this, Done, Window, Log]()
		{
			TestTrue(TEXT("The window survives RequestDestroyWindow"), Window.IsValid() && FindRecordingWindows().Num() == 1);
			Recorder().StopFromUser();
			WaitUntil(TEXT("the user's Stop to settle"), [this]()
			{
				return !Recorder().GetActiveStatus().IsSet();
			}, [this, Done, Log]()
			{
				TestEqual(TEXT("The border is detached"), Log->DetachCount, 1);
				const TSharedPtr<SWidget> Border = Log->Attached.Num() > 0 ? Log->Attached[0].Pin() : nullptr;
				TestFalse(TEXT("The border has left the viewport's widget tree"), Border.IsValid() && Border->GetParentWidget().IsValid());
				const FGuid StoppedId = RecordingId;
				StopRecording(StoppedId, [this, Done, StoppedId]()
				{
					if (OpenResultVideo())
					{
						TestEqual(TEXT("A user Stop reports Requested"), Result->Value.StopReason, ESceneCaptureRecordingStopReason::Requested);
					}
					WaitUntil(TEXT("the recording window to close"), []()
					{
						return FindRecordingWindows().IsEmpty();
					}, [this, Done]()
					{
						if (!StartRecording(MakeEditorViewportOptions()))
						{
							Done.Execute();
							return;
						}
						TestEqual(TEXT("The second recording opens its own window"), FindRecordingWindows().Num(), 1);
						Recorder().CancelFromUser();
						WaitUntil(TEXT("the user's Cancel to settle"), [this]()
						{
							return !Recorder().GetActiveStatus().IsSet();
						}, [this, Done]()
						{
							const FGuid CanceledId = RecordingId;
							StopRecording(CanceledId, [this, Done, CanceledId]()
							{
								TestTrue(FString::Printf(TEXT("Cancel reports the cancel error (got '%s')"), *Result->Error),
									Result->Error.StartsWith(TEXT("The user canceled this recording and it was discarded.")));
								TestEqual(TEXT("Cancel leaves no .mp4 or .partial"), CountFilesForRecording(CanceledId), 0);
								WaitUntil(TEXT("the recording window to close after Cancel"), []()
								{
									return FindRecordingWindows().IsEmpty();
								}, [Done]()
								{
									Done.Execute();
								}, Done);
							}, Done);
						}, Done);
					}, Done);
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("ListsAssetEditorViewport"), FTimespan::FromSeconds(120.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			TestTrue(FString::Printf(TEXT("The entry names the cube by AssetPath or DisplayName: %s"), *DescribeViewport(Cube)),
				Cube.AssetPath == CubePath || Cube.DisplayName.Contains(TEXT("Cube")));
			TestEqual(TEXT("AssetPath is the cube's object path"), Cube.AssetPath, FString(CubePath));
			TestTrue(TEXT("The size is non-zero"), Cube.Size.X > 0 && Cube.Size.Y > 0);
			TestTrue(TEXT("The id is set"), Cube.ViewportId.IsValid());
			const TOptional<FSceneCaptureEditorViewport> Again = FindCubeEditorViewport();
			TestTrue(TEXT("A second listing keeps the id"), Again.IsSet() && Again->ViewportId == Cube.ViewportId);
			int32 LastInteractedCount = 0;
			for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
			{
				LastInteractedCount += Viewport.bIsLastInteracted ? 1 : 0;
			}
			TestEqual(TEXT("Exactly one viewport is marked last interacted"), LastInteractedCount, 1);
			Done.Execute();
		}, Done);
	});

	LatentIt(TEXT("RecordsAssetEditorViewportById"), FTimespan::FromSeconds(240.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		// The level viewport first, while nothing covers it: an asset editor docked in the main window would.
		const TOptional<FSceneCaptureEditorViewport> Level = FindVisibleLevelViewport();
		if (!TestTrue(TEXT("A visible level viewport is listed"), Level.IsSet()))
		{
			Done.Execute();
			return;
		}
		AddInfo(FString::Printf(TEXT("Level viewport: %s"), *DescribeViewport(Level.GetValue())));
		const FString LevelName = Level->DisplayName;
		Result.Reset(USceneCaptureToolset::RecordViewport(MakeViewportIdOptions(Level->ViewportId), 1.0f));
		WaitUntil(TEXT("the level viewport recording to complete"), [this]()
		{
			return Result->bIsComplete;
		}, [this, Done, LevelName]()
		{
			if (!ReadResultFrame(0.5, LevelFrame))
			{
				Done.Execute();
				return;
			}
			TestEqual(TEXT("The level recording's ViewportName"), Result->Value.ViewportName, LevelName);
			OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
			{
				Result.Reset(USceneCaptureToolset::RecordViewport(MakeViewportIdOptions(Cube.ViewportId), 1.0f));
				WaitUntil(TEXT("the cube editor recording to complete"), [this]()
				{
					return Result->bIsComplete;
				}, [this, Done, Cube]()
				{
					FImage CubeFrame;
					if (ReadResultFrame(0.5, CubeFrame))
					{
						TestEqual(TEXT("ViewportName is the cube editor's DisplayName"), Result->Value.ViewportName, Cube.DisplayName);
						TestTrue(FString::Printf(TEXT("ViewportName '%s' names the cube"), *Result->Value.ViewportName), Result->Value.ViewportName.Contains(TEXT("Cube")));
						const FColor LevelMean = GetMeanCentreColor(LevelFrame);
						const FColor CubeMean = GetMeanCentreColor(CubeFrame);
						const int32 Distance = GetColorDistance(LevelMean, CubeMean);
						AddInfo(FString::Printf(TEXT("Mean centre colour: cube editor %s, level viewport %s, distance %d"), *DescribeColor(CubeMean), *DescribeColor(LevelMean), Distance));
						TestTrue(FString::Printf(TEXT("The cube editor's mean centre colour %s differs from the level viewport's %s by %d, at least 30"),
							*DescribeColor(CubeMean), *DescribeColor(LevelMean), Distance), Distance >= 30);
					}
					Done.Execute();
				}, Done);
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("AssetEditorCloseGivesViewportClosed"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			if (!StartRecording(MakeViewportIdOptions(Cube.ViewportId)))
			{
				Done.Execute();
				return;
			}
			WaitSeconds(0.5, [this, Done]()
			{
				CloseCubeEditor();
				WaitUntil(TEXT("the recording to stop by itself once the editor closes"), [this]()
				{
					const TOptional<FSceneCaptureRecordingStatus> Status = Recorder().GetActiveStatus();
					return !Status.IsSet() || !Status->bActive;
				}, [this, Done]()
				{
					StopRecording(RecordingId, [this, Done]()
					{
						if (OpenResultVideo())
						{
							TestEqual(TEXT("StopReason"), Result->Value.StopReason, ESceneCaptureRecordingStopReason::ViewportClosed);
							TestTrue(TEXT("The file has frames"), Result->Value.FrameCount > 0);
						}
						Done.Execute();
					}, Done);
				}, Done);
			}, Done);
		}, Done);
	});

	// Slate's tab drag and dock are private to it, and closing a tab to move it closes its asset editor, so this moves the
	// cube editor's tab content into a test window and back: the same reparenting, with the window the viewport leaves
	// surviving on the way out and closing on the way back, and a moment in no window between. Every step waits on what
	// the source did, never on a duration.
	LatentIt(TEXT("RecordsAcrossWindowMove"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SDockTab> CubeTab = FindCubeEditorTab();
			const TSharedPtr<SEditorViewport> CubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedPtr<SWindow> StartWindow = CubeWidget ? FSlateApplication::Get().FindWidgetWindow(CubeWidget.ToSharedRef()) : nullptr;
			if (!TestTrue(TEXT("The cube editor's tab, viewport and window are found"), CubeTab.IsValid() && CubeWidget.IsValid() && StartWindow.IsValid()))
			{
				Done.Execute();
				return;
			}
			// Held weakly, so the test itself keeps none of them alive.
			const TWeakPtr<SDockTab> WeakCubeTab = CubeTab;
			const TWeakPtr<SEditorViewport> WeakCubeWidget = CubeWidget;
			const TWeakPtr<SWindow> WeakStartWindow = StartWindow;
			const TSharedRef<FSourceLog> Log = MakeShared<FSourceLog>();
			InstallLoggingHooks(Log);
			if (!StartRecording(MakeViewportIdOptions(Cube.ViewportId)))
			{
				Done.Execute();
				return;
			}

			WaitUntil(TEXT("ticks with the cube editor shown in its own window"), [Log]()
			{
				return Log->Counters.ShownTicks >= SteadyFramesAfterMove;
			}, [this, Done, Log, WeakCubeTab, WeakCubeWidget, WeakStartWindow]()
			{
				const TSharedPtr<SDockTab> CubeTab = WeakCubeTab.Pin();
				if (!TestTrue(TEXT("The cube editor's tab is still open"), CubeTab.IsValid()))
				{
					Done.Execute();
					return;
				}
				MovedTab = CubeTab;
				MovedContent = CubeTab->GetContent();
				CubeTab->SetContent(SNullWidget::NullWidget);
				MoveWindow = SNew(SWindow)
					.Title(FText::FromString(TEXT("Window move test")))
					.ClientSize(FVector2f(800.0f, 600.0f))
					[
						MovedContent.ToSharedRef()
					];
				FSlateApplication::Get().AddWindow(MoveWindow.ToSharedRef());
				const int32 ShownBeforeMove = Log->Counters.ShownTicks;
				WaitUntil(TEXT("ticks with the viewport shown in the window it moved to"), [this, Log, ShownBeforeMove, WeakCubeWidget]()
				{
					const TSharedPtr<SEditorViewport> PinnedCubeWidget = WeakCubeWidget.Pin();
					return PinnedCubeWidget && FSlateApplication::Get().FindWidgetWindow(PinnedCubeWidget.ToSharedRef()) == MoveWindow
						&& Log->Counters.ShownTicks >= ShownBeforeMove + SteadyFramesAfterMove;
				}, [this, Done, Log, WeakStartWindow]()
				{
					TestTrue(TEXT("The window the viewport left survives"), WeakStartWindow.IsValid());
					TestTrue(TEXT("Recording continues after the move to a new window"), IsRecording());
					const int32 SkipsBeforeGap = Log->Counters.HiddenSkips;
					MoveWindow->SetContent(SNullWidget::NullWidget);
					WaitUntil(TEXT("the source to see the viewport in no window"), [Log, SkipsBeforeGap]()
					{
						return Log->Counters.HiddenSkips > SkipsBeforeGap;
					}, [this, Done, Log]()
					{
						TestTrue(TEXT("Recording continues while the viewport is in no window"), IsRecording());
						RestoreMovedContent();
						const int32 ShownBeforeDock = Log->Counters.ShownTicks;
						WaitUntil(TEXT("ticks after docking back"), [Log, ShownBeforeDock]()
						{
							return Log->Counters.ShownTicks >= ShownBeforeDock + FramesToShowCapture;
						}, [this, Done, Log]()
						{
							TestTrue(TEXT("Recording continues after docking back, with the window it moved to closed"), IsRecording());
							StopRecording(RecordingId, [this, Done, Log]()
							{
								TestEqual(TEXT("StopReason"), Result->Value.StopReason, ESceneCaptureRecordingStopReason::Requested);
								OpenResultVideo();
								AddInfo(FString::Printf(TEXT("%d shown ticks, %d hidden ticks, %d frames"), Log->Counters.ShownTicks, Log->Counters.HiddenSkips, Result->Value.FrameCount));
								const int32 MoveWarnings = Result->Value.Warnings.FilterByPredicate([](const FString& Warning)
								{
									return Warning == TEXT("The viewport moved to another window while recording.");
								}).Num();
								TestEqual(TEXT("One window-move warning"), MoveWarnings, 1);
								Done.Execute();
							}, Done);
						}, Done);
					}, Done);
				}, Done);
			}, Done);
		}, Done);
	});

	// A tab switched to the background leaves its content in no window, which is hiding, not closing: the recording runs
	// on with a gap. Taking the cube editor's tab content out of its tab stands in for that.
	LatentIt(TEXT("KeepsRecordingWhileViewportHidden"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SDockTab> CubeTab = FindCubeEditorTab();
			if (!TestTrue(TEXT("The cube editor's tab is found"), CubeTab.IsValid()))
			{
				Done.Execute();
				return;
			}
			const TWeakPtr<SDockTab> WeakCubeTab = CubeTab;
			const TWeakPtr<SEditorViewport> WeakCubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedRef<FSourceLog> Log = MakeShared<FSourceLog>();
			InstallLoggingHooks(Log);
			FSceneCaptureRecordingOptions Options = MakeViewportIdOptions(Cube.ViewportId);
			Options.FrameRate = 0.f;
			if (!StartRecording(Options))
			{
				Done.Execute();
				return;
			}

			WaitUntil(TEXT("ticks with the cube editor shown"), [Log]()
			{
				return Log->Counters.ShownTicks >= FramesToShowCapture;
			}, [this, Done, Log, WeakCubeTab, WeakCubeWidget]()
			{
				const TSharedPtr<SDockTab> CubeTab = WeakCubeTab.Pin();
				if (!TestTrue(TEXT("The cube editor's tab is still open"), CubeTab.IsValid()))
				{
					Done.Execute();
					return;
				}
				MovedTab = CubeTab;
				MovedContent = CubeTab->GetContent();
				CubeTab->SetContent(SNullWidget::NullWidget);
				const TSharedPtr<SEditorViewport> PinnedCubeWidget = WeakCubeWidget.Pin();
				TestTrue(TEXT("The cube editor's viewport is alive and in no window"),
					PinnedCubeWidget && !FSlateApplication::Get().FindWidgetWindow(PinnedCubeWidget.ToSharedRef()).IsValid());
				// Within the detach's own tick, before Slate has laid anything out again.
				const SceneCaptureRecording::FFrameSourceTestCounters BeforeSameTick = Log->Counters;
				Recorder().TickForTesting();
				TestTrue(TEXT("The tick after the detach found the viewport hidden"), Log->Counters.HiddenSkips > BeforeSameTick.HiddenSkips);
				const int32 HiddenAtRestore = Log->Counters.HiddenSkips;
				RestoreMovedContent();
				WaitUntil(TEXT("ticks after the viewport is shown again"), [Log, BeforeSameTick]()
				{
					return Log->Counters.ShownTicks >= BeforeSameTick.ShownTicks + FramesToShowCapture;
				}, [this, Done, Log, HiddenAtRestore]()
				{
					TestTrue(TEXT("Recording is still active after the viewport is shown again"), IsRecording());
					StopRecording(RecordingId, [this, Done, Log, HiddenAtRestore]()
					{
						TestEqual(TEXT("StopReason"), Result->Value.StopReason, ESceneCaptureRecordingStopReason::Requested);
						OpenResultVideo();
						AddInfo(FString::Printf(TEXT("%d hidden ticks at restore, %d shown ticks, %d frames"), HiddenAtRestore, Log->Counters.ShownTicks, Result->Value.FrameCount));
						const int32 HiddenWarnings = Result->Value.Warnings.FilterByPredicate([](const FString& Warning)
						{
							return Warning == TEXT("The viewport was hidden for part of the recording, so the video has a gap.");
						}).Num();
						TestEqual(TEXT("One hidden-gap warning"), HiddenWarnings, 1);
						Done.Execute();
					}, Done);
				}, Done);
			}, Done);
		}, Done);
	});

	// A minimized window keeps the viewport's widget tree and geometry, but Slate does not present it, so the present
	// hook delivers nothing and the video has a gap. The cube editor's content goes into a test window first, so
	// minimizing it leaves the main window alone.
	LatentIt(TEXT("MinimizedWindowLeavesGapAndResumesFresh"), FTimespan::FromSeconds(240.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SDockTab> CubeTab = FindCubeEditorTab();
			const TWeakPtr<SEditorViewport> WeakCubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			if (!TestTrue(TEXT("The cube editor's tab and viewport are found"), CubeTab.IsValid() && WeakCubeWidget.IsValid()))
			{
				Done.Execute();
				return;
			}
			MovedTab = CubeTab;
			MovedContent = CubeTab->GetContent();
			CubeTab->SetContent(SNullWidget::NullWidget);
			MoveWindow = SNew(SWindow)
				.Title(FText::FromString(TEXT("Minimize test")))
				.ClientSize(FVector2f(800.0f, 600.0f))
				[
					MovedContent.ToSharedRef()
				];
			FSlateApplication::Get().AddWindow(MoveWindow.ToSharedRef());
			const FGuid ViewportId = Cube.ViewportId;
			WaitUntil(TEXT("the cube editor's viewport to show, sized, in the test window"), [this, WeakCubeWidget]()
			{
				const TSharedPtr<SEditorViewport> CubeWidget = WeakCubeWidget.Pin();
				const TOptional<FSceneCaptureEditorViewport> Listed = FindCubeEditorViewport();
				return CubeWidget && FSlateApplication::Get().FindWidgetWindow(CubeWidget.ToSharedRef()) == MoveWindow
					&& Listed.IsSet() && Listed->bIsVisible && Listed->Size.X > 0 && Listed->Size.Y > 0;
			}, [this, Done, ViewportId]()
			{
				const TSharedRef<FSourceLog> Log = MakeShared<FSourceLog>();
				InstallLoggingHooks(Log);
				FSceneCaptureRecordingOptions Options = MakeViewportIdOptions(ViewportId);
				Options.FrameRate = 0.f;
				if (!StartRecording(Options))
				{
					Done.Execute();
					return;
				}
				WaitUntil(TEXT("ticks with the test window shown"), [Log]()
				{
					return Log->Counters.ShownTicks >= FramesToShowCapture;
				}, [this, Done, Log]()
				{
					TestEqual(TEXT("Nothing was hidden before the minimize"), Log->Counters.HiddenSkips, 0);
					MoveWindow->Minimize();
					constexpr int32 HiddenTicksToWaitFor = 10;
					WaitUntil(TEXT("ticks while the window is minimized"), [this, Log]()
					{
						return MoveWindow->IsWindowMinimized() && Log->Counters.HiddenSkips >= HiddenTicksToWaitFor;
					}, [this, Done, Log]()
					{
						TestTrue(TEXT("Recording continues while the window is minimized"), IsRecording());
						const int32 ShownBeforeRestore = Log->Counters.ShownTicks;
						MoveWindow->Restore();
						WaitUntil(TEXT("ticks after the restore"), [Log, ShownBeforeRestore]()
						{
							return Log->Counters.ShownTicks >= ShownBeforeRestore + FramesToShowCapture;
						}, [this, Done, Log]()
						{
							StopRecording(RecordingId, [this, Done, Log]()
							{
								TestEqual(TEXT("StopReason"), Result->Value.StopReason, ESceneCaptureRecordingStopReason::Requested);
								OpenResultVideo();
								AddInfo(FString::Printf(TEXT("%d hidden ticks, %d shown ticks, %d frames"), Log->Counters.HiddenSkips, Log->Counters.ShownTicks, Result->Value.FrameCount));
								const int32 HiddenWarnings = Result->Value.Warnings.FilterByPredicate([](const FString& Warning)
								{
									return Warning == TEXT("The viewport was hidden for part of the recording, so the video has a gap.");
								}).Num();
								TestEqual(TEXT("One hidden-gap warning"), HiddenWarnings, 1);
								const int32 MoveWarnings = Result->Value.Warnings.FilterByPredicate([](const FString& Warning)
								{
									return Warning == TEXT("The viewport moved to another window while recording.");
								}).Num();
								TestEqual(TEXT("No window-move warning for a minimize"), MoveWarnings, 0);
								Done.Execute();
							}, Done);
						}, Done);
					}, Done);
				}, Done);
			}, Done);
		}, Done);
	});

	It(TEXT("ReportsWhenNoEncoderCanOpen"), [this]()
	{
		if (!bLive)
		{
			return;
		}
		IConsoleVariable* const ForceUnavailable = IConsoleManager::Get().FindConsoleVariable(TEXT("RealtimeRecorder.Debug.ForceEncoderUnavailable"));
		if (!TestNotNull(TEXT("RealtimeRecorder.Debug.ForceEncoderUnavailable exists"), ForceUnavailable))
		{
			return;
		}
		const int32 Previous = ForceUnavailable->GetInt();
		ForceUnavailable->SetWithCurrentPriority(1);
		FSceneCaptureRecordingOptions Options;
		Options.Source = ESceneCaptureRecordingSource::EditorViewport;
		FSceneCaptureRecordingStatus Status;
		FString Error;
		const bool bStarted = Recorder().Start(Options, 1.0, Status, Error);
		ForceUnavailable->SetWithCurrentPriority(Previous);
		TestFalse(TEXT("No recording starts without an encoder"), bStarted);
		TestTrue(FString::Printf(TEXT("The reason '%s' carries the recorder's Unavailable error"), *Error), Error.Contains(TEXT("[Unavailable]")) && Error.Contains(TEXT("ForceEncoderUnavailable")));
		TestEqual(TEXT("No indicator window is left"), FindRecordingWindows().Num(), 0);
	});
	LatentIt(TEXT("LastInteractedIsMarkedButNotRecordedByDefault"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SEditorViewport> CubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedPtr<FSceneViewport> CubeSceneViewport = CubeWidget ? CubeWidget->GetSceneViewport() : nullptr;
			const TSharedPtr<SViewport> CubeViewportWidget = CubeSceneViewport ? CubeSceneViewport->GetViewportWidget().Pin() : nullptr;
			if (!TestTrue(TEXT("The cube editor's SViewport is found"), CubeViewportWidget.IsValid()))
			{
				Done.Execute();
				return;
			}
			// Evidence for tracking focus ourselves: the engine's active viewport covers level viewports only.
			AddInfo(FString::Printf(TEXT("Before focus, GEditor->GetActiveViewport() is the cube editor's viewport: %s"),
				GEditor->GetActiveViewport() == CubeSceneViewport.Get() ? TEXT("yes") : TEXT("no")));
			FSlateApplication::Get().SetUserFocus(0, CubeViewportWidget, EFocusCause::Mouse);
			AddInfo(FString::Printf(TEXT("After focus, GEditor->GetActiveViewport() is the cube editor's viewport: %s"),
				GEditor->GetActiveViewport() == CubeSceneViewport.Get() ? TEXT("yes") : TEXT("no")));
			const TOptional<FSceneCaptureEditorViewport> Focused = FindCubeEditorViewport();
			for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
			{
				AddInfo(FString::Printf(TEXT("After focus: %s"), *DescribeViewport(Viewport)));
			}
			TestTrue(TEXT("ListEditorViewports marks the focused cube editor as last interacted"), Focused.IsSet() && Focused->bIsLastInteracted);
			Result.Reset(USceneCaptureToolset::RecordViewport(MakeEditorViewportOptions(), 1.0f));
			WaitUntil(TEXT("RecordViewport with no id to complete"), [this]()
			{
				return Result->bIsComplete;
			}, [this, Done, Cube]()
			{
				if (OpenResultVideo())
				{
					AddInfo(FString::Printf(TEXT("Recorded with no ViewportId: '%s'"), *Result->Value.ViewportName));
					TestTrue(TEXT("With no ViewportId, the level viewport is recorded rather than the focused cube editor"),
						Result->Value.ViewportName != Cube.DisplayName && Result->Value.ViewportName.StartsWith(TEXT("Level Viewport")));
				}
				Done.Execute();
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("HiddenLastInteractedFallsBackToLevelViewport"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!CanVerifyRecording())
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SEditorViewport> CubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedPtr<FSceneViewport> CubeSceneViewport = CubeWidget ? CubeWidget->GetSceneViewport() : nullptr;
			const TSharedPtr<SViewport> CubeViewportWidget = CubeSceneViewport ? CubeSceneViewport->GetViewportWidget().Pin() : nullptr;
			const TSharedPtr<SWindow> CubeWindow = CubeWidget ? FSlateApplication::Get().FindWidgetWindow(CubeWidget.ToSharedRef()) : nullptr;
			const TOptional<FSceneCaptureEditorViewport> Level = FindVisibleLevelViewport();
			const TSharedPtr<SEditorViewport> LevelWidget = Level.IsSet() ? SceneCaptureRecording::FindEditorViewportForTesting(Level->ViewportId) : nullptr;
			const TSharedPtr<SWindow> LevelWindow = LevelWidget ? FSlateApplication::Get().FindWidgetWindow(LevelWidget.ToSharedRef()) : nullptr;
			if (!TestTrue(TEXT("The cube editor's SViewport and window are found"), CubeViewportWidget.IsValid() && CubeWindow.IsValid())
				|| !TestTrue(TEXT("A visible level viewport is listed"), Level.IsSet())
				|| !TestTrue(TEXT("The cube editor has a window of its own, so hiding it leaves the level viewport shown"), CubeWindow != LevelWindow))
			{
				Done.Execute();
				return;
			}
			FSlateApplication::Get().SetUserFocus(0, CubeViewportWidget, EFocusCause::Mouse);
			const TOptional<FSceneCaptureEditorViewport> Focused = FindCubeEditorViewport();
			TestTrue(TEXT("Before hiding, the focused cube editor is the default"), Focused.IsSet() && Focused->bIsLastInteracted);

			HiddenWindow = CubeWindow;
			CubeWindow->HideWindow();
			for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
			{
				AddInfo(FString::Printf(TEXT("After hiding: %s"), *DescribeViewport(Viewport)));
			}
			const TOptional<FSceneCaptureEditorViewport> HiddenCube = FindCubeEditorViewport();
			TestTrue(TEXT("The hidden cube editor is still listed, not visible and not the default"),
				HiddenCube.IsSet() && !HiddenCube->bIsVisible && !HiddenCube->bIsLastInteracted);
			const TOptional<FSceneCaptureEditorViewport> LevelAfter = FindVisibleLevelViewport();
			TestTrue(TEXT("The visible level viewport is now marked last interacted"), LevelAfter.IsSet() && LevelAfter->bIsLastInteracted);
			const FString LevelName = Level->DisplayName;
			Result.Reset(USceneCaptureToolset::RecordViewport(MakeEditorViewportOptions(), 1.0f));
			WaitUntil(TEXT("RecordViewport with no id to complete"), [this]()
			{
				return Result->bIsComplete;
			}, [this, Done, LevelName]()
			{
				if (OpenResultVideo())
				{
					AddInfo(FString::Printf(TEXT("Recorded with no ViewportId while the cube editor is hidden: '%s'"), *Result->Value.ViewportName));
					TestEqual(TEXT("The level viewport is recorded"), Result->Value.ViewportName, LevelName);
				}
				Done.Execute();
			}, Done);
		}, Done);
	});

	LatentIt(TEXT("ScreenshotsAssetEditorViewport"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			// The captures are checked as they complete, and the step is done once all of them have been.
			const TSharedRef<int32> Pending = MakeShared<int32>(0);
			// A timeout in any of the waits finishes the step, once.
			const TSharedRef<bool> bFinished = MakeShared<bool>(false);
			const FDoneDelegate DoneOnce = FDoneDelegate::CreateLambda([Done, bFinished]()
			{
				if (!*bFinished)
				{
					*bFinished = true;
					Done.Execute();
				}
			});
			++*Pending;
			WaitForCapture(USceneCaptureToolset::CaptureEditorViewport({}, {}, false, Cube.ViewportId), [this, Cube, Pending](SceneCaptureTestUtils::FCaptureOutcome&& ByIdOutcome)
			{
				const FSceneCaptureResult& ById = ByIdOutcome.Result;
				TestFalse(TEXT("Capturing the cube editor by id returns an image"), ById.Image.Data.IsEmpty());
				TestEqual(TEXT("The capture names the cube editor"), ById.Metadata.ViewSource, Cube.DisplayName);
				TestEqual(TEXT("The capture is the cube editor's size"), FIntPoint(ById.Width, ById.Height), Cube.Size);
				TestTrue(TEXT("The capture is marked as an editor viewport readback"), ById.Metadata.Path == ESceneCapturePath::EditorViewport);
				TestFalse(TEXT("The cube editor's preview world is not reported as capturable"), ById.Metadata.World.bCanCapture);
				--*Pending;
			}, DoneOnce);

			const TSharedPtr<SEditorViewport> CubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedPtr<FSceneViewport> CubeSceneViewport = CubeWidget ? CubeWidget->GetSceneViewport() : nullptr;
			const TSharedPtr<SViewport> CubeViewportWidget = CubeSceneViewport ? CubeSceneViewport->GetViewportWidget().Pin() : nullptr;
			if (TestTrue(TEXT("The cube editor's SViewport is found"), CubeViewportWidget.IsValid()))
			{
				FSlateApplication::Get().SetUserFocus(0, CubeViewportWidget, EFocusCause::Mouse);
				// The viewport the default capture resolves to is the one active when it is requested, not when it completes.
				FString SnapshotViewportName;
				for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
				{
					const TSharedPtr<SEditorViewport> Widget = SceneCaptureRecording::FindEditorViewportForTesting(Viewport.ViewportId);
					if (Widget && Widget->GetViewportClient().Get() == GCurrentLevelEditingViewportClient)
					{
						SnapshotViewportName = Viewport.DisplayName;
					}
				}
				++*Pending;
				WaitForCapture(USceneCaptureToolset::CaptureEditorViewport({}, {}), [this, Cube, SnapshotViewportName, Pending](SceneCaptureTestUtils::FCaptureOutcome&& DefaultOutcome)
				{
					const FSceneCaptureResult& Default = DefaultOutcome.Result;
					TestTrue(FString::Printf(TEXT("With no ViewportId, the level viewport is captured rather than the focused cube editor: '%s'"), *Default.Metadata.ViewSource),
						Default.Metadata.ViewSource != Cube.DisplayName && Default.Metadata.ViewSource.StartsWith(TEXT("Level Viewport")));
					TestTrue(TEXT("The level viewport's world is reported as capturable"), Default.Metadata.World.bCanCapture);
					TestEqual(TEXT("With no ViewportId, the capture is of the viewport GetActiveEditorView snapshots"), Default.Metadata.ViewSource, SnapshotViewportName);
					--*Pending;
				}, DoneOnce);
			}

			{
				UE::ToolsetRegistry::FToolCallExceptionHandler Handler;
				FSceneCaptureCameraInfo CubeView;
				Handler.CaptureErrorsIn([&CubeView, &Cube]()
				{
					CubeView = USceneCaptureToolset::GetActiveEditorView(Cube.ViewportId);
				});
				TestTrue(FString::Printf(TEXT("GetActiveEditorView refuses an asset editor viewport: '%s'"), *Handler.GetException()),
					Handler.GetException().Contains(TEXT("is not a level viewport")));
				TestNull(TEXT("The refused snapshot has no world"), CubeView.World.Get());
			}

			if (const TOptional<FSceneCaptureEditorViewport> Level = FindVisibleLevelViewport())
			{
				const FSceneCaptureCameraInfo LevelView = USceneCaptureToolset::GetActiveEditorView(Level->ViewportId);
				TestNotNull(TEXT("GetActiveEditorView snapshots a level viewport by id"), LevelView.World.Get());
				TestEqual(TEXT("The snapshot names that level viewport"), LevelView.Name, Level->DisplayName);
			}
			else
			{
				AddError(TEXT("No visible level viewport is listed."));
			}

			{
				const FGuid UnknownId = FGuid::NewGuid();
				// An unknown id fails validation, so the result is complete as soon as the tool returns.
				const SceneCaptureTestUtils::FCaptureOutcome Unknown = SceneCaptureTestUtils::ReadCapture(USceneCaptureToolset::CaptureEditorViewport({}, {}, false, UnknownId));
				TestTrue(FString::Printf(TEXT("An unknown ViewportId is an error naming it: '%s'"), *Unknown.Error),
					Unknown.Error.Contains(UnknownId.ToString(EGuidFormats::DigitsWithHyphens)));
				TestTrue(TEXT("An unknown ViewportId captures nothing"), Unknown.Result.Image.Data.IsEmpty());
			}
			WaitUntil(TEXT("the captures to be checked"), [Pending]()
			{
				return *Pending == 0;
			}, [DoneOnce]()
			{
				DoneOnce.Execute();
			}, DoneOnce);
		}, Done);
	});

	LatentIt(TEXT("ScreenshotRefusesHiddenViewport"),
 FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SEditorViewport> CubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedPtr<SWindow> CubeWindow = CubeWidget ? FSlateApplication::Get().FindWidgetWindow(CubeWidget.ToSharedRef()) : nullptr;
			if (!TestTrue(TEXT("The cube editor's window is found"), CubeWindow.IsValid()))
			{
				Done.Execute();
				return;
			}
			HiddenWindow = CubeWindow;
			CubeWindow->HideWindow();
			// A hidden viewport fails validation, so the result is complete as soon as the tool returns.
			const SceneCaptureTestUtils::FCaptureOutcome Hidden = SceneCaptureTestUtils::ReadCapture(USceneCaptureToolset::CaptureEditorViewport({}, {}, false, Cube.ViewportId));
			TestTrue(FString::Printf(TEXT("A hidden viewport is an error: '%s'"), *Hidden.Error),
				Hidden.Error.Contains(TEXT("is in a background tab or a hidden or minimized window")));
			TestTrue(TEXT("A hidden viewport captures nothing"), Hidden.Result.Image.Data.IsEmpty());
			Done.Execute();
		}, Done);
	});

	LatentIt(TEXT("LongFrameKeepsShownViewportsVisible"), FTimespan::FromSeconds(180.0), [this](const FDoneDelegate& Done)
	{
		if (!bLive)
		{
			Done.Execute();
			return;
		}
		OpenCubeEditor([this, Done](const FSceneCaptureEditorViewport& Cube)
		{
			const TSharedPtr<SEditorViewport> CubeWidget = SceneCaptureRecording::FindEditorViewportForTesting(Cube.ViewportId);
			const TSharedPtr<FSceneViewport> CubeSceneViewport = CubeWidget ? CubeWidget->GetSceneViewport() : nullptr;
			const TSharedPtr<SViewport> CubeViewportWidget = CubeSceneViewport ? CubeSceneViewport->GetViewportWidget().Pin() : nullptr;
			if (!TestTrue(TEXT("The cube editor's SViewport is found"), CubeViewportWidget.IsValid()))
			{
				Done.Execute();
				return;
			}
			FSlateApplication::Get().SetUserFocus(0, CubeViewportWidget, EFocusCause::Mouse);
			// Stands in for a frame longer than SEditorViewport::IsVisible's 0.25 s, as an editor running under 4 fps has.
			FPlatformProcess::Sleep(0.3f);
			const double SinceSlateTick = GetSecondsSinceSlateTick();
			AddInfo(FString::Printf(TEXT("Slate last ticked %.0f ms ago"), SinceSlateTick * 1000.0));
			TestTrue(TEXT("Slate last ticked more than 0.25 s ago"), SinceSlateTick > 0.25);
			for (const FSceneCaptureEditorViewport& Viewport : USceneCaptureToolset::ListEditorViewports())
			{
				AddInfo(FString::Printf(TEXT("After a long frame: %s"), *DescribeViewport(Viewport)));
			}
			const TOptional<FSceneCaptureEditorViewport> Focused = FindCubeEditorViewport();
			TestTrue(TEXT("The focused cube editor is still visible and the default"), Focused.IsSet() && Focused->bIsVisible && Focused->bIsLastInteracted);
			TestTrue(TEXT("The level viewport is still listed as visible"), FindVisibleLevelViewport().IsSet());
			Done.Execute();
		}, Done);
	});

	It(TEXT("UnknownViewportIdErrors"), [this]()
	{
		if (!bLive)
		{
			return;
		}
		FSceneCaptureRecordingStatus Status;
		FString Error;
		// What an id from an earlier editor session looks like now: one no viewport in this session has.
		const FGuid StaleId = FGuid::NewGuid();
		TestFalse(TEXT("Start fails"), Recorder().Start(MakeViewportIdOptions(StaleId), {}, Status, Error));
		TestTrue(FString::Printf(TEXT("Error '%s' names the id and ListEditorViewports"), *Error),
			Error.Contains(StaleId.ToString(EGuidFormats::DigitsWithHyphens)) && Error.Contains(TEXT("ListEditorViewports")));
		TestFalse(TEXT("Nothing is active"), Recorder().GetActiveStatus().IsSet());
	});
}

#endif
