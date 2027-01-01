// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CQTest.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Editor/IEditorConfigProvider.h"
#include "Engine/Engine.h"
#include "Engine/EngineTypes.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/GameModeBase.h"
#include "Input/Reply.h"
#include "InputCoreTypes.h"
#include "InputKeyEventArgs.h"
#include "Internationalization/Text.h"
#include "Math/Vector2D.h"
#include "Misc/Optional.h"
#include "Misc/Timespan.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "SWEInputRecorder.h"
#include "Templates/SharedPointer.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/WeakObjectPtr.h"
#include "WESubsystem.h"
#include "WETestUtils.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

using namespace UE::WidgetExecutorTests;

/** Input sent to one player of a play session. The players share this process and one Slate user, so the focus picks the player. */
TEST_CLASS_WITH_FLAGS(WidgetExecutorInputPIE, "Editor.WidgetExecutor.InputPIE", WidgetExecutorTestFlags)
{
	/** One player of the play session, with the widgets the test put over its game and what they received. */
	struct FPlayer
	{
		TWeakObjectPtr<UGameViewportClient> GameViewport;
		TSharedPtr<SViewport> ViewportWidget;
		TSharedPtr<SButton> ReadyButton;
		TSharedPtr<SImage> HudImage;
		TSharedPtr<SWEInputRecorder> InputRecorder;
		FDelegateHandle InputKeyHandle;
		int32 ReadyCount = 0;

		/** Keys pressed that reached the game viewport, which is where a game and CommonUI read them. */
		TArray<FKey> GameKeysPressed;
	};

	TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings;

	/** The user's play settings from before the session, whose end saves the size and position of its windows in them. */
	TStrongObjectPtr<ULevelEditorPlaySettings> UserPlaySettings;
	TArray<TSharedRef<FPlayer>> Players;

	/** True once this test requested its play session, so cleanup never ends one it does not own. */
	bool bRequestedPlaySession = false;

	AFTER_EACH()
	{
		if (UWidgetExecutorSubsystem* Subsystem = UWidgetExecutorSubsystem::Get())
		{
			Subsystem->ReleaseHeldInput();
		}
		for (const TSharedRef<FPlayer>& Player : Players)
		{
			if (UGameViewportClient* GameViewport = Player->GameViewport.Get())
			{
				GameViewport->OnInputKey().Remove(Player->InputKeyHandle);
			}
		}
		Players.Reset();

		// A failed assert skips the remaining steps, so a play session the test started is ended here.
		if (GEditor && bRequestedPlaySession)
		{
			if (GEditor->PlayWorld)
			{
				GEditor->EndPlayMap();
			}
			else if (GEditor->IsPlaySessionRequestQueued())
			{
				GEditor->CancelRequestPlaySession();
			}
		}
		bRequestedPlaySession = false;
		PlaySettings.Reset();
		RestoreUserPlaySettings();
	}

	/** Puts back the window settings the play session overwrote, and saves them. */
	void RestoreUserPlaySettings()
	{
		if (UserPlaySettings.IsValid())
		{
			ULevelEditorPlaySettings* Settings = GetMutableDefault<ULevelEditorPlaySettings>();
			Settings->NewWindowWidth = UserPlaySettings->NewWindowWidth;
			Settings->NewWindowHeight = UserPlaySettings->NewWindowHeight;
			Settings->NewWindowPosition = UserPlaySettings->NewWindowPosition;
			Settings->LastSize = UserPlaySettings->LastSize;
			Settings->MultipleInstancePositions = UserPlaySettings->MultipleInstancePositions;
			Settings->SaveConfig();
			UserPlaySettings.Reset();
		}
	}

	/** The game viewports of the running play session whose game has begun, in the order the players were created. */
	static TArray<UGameViewportClient*> GetPlayViewports()
	{
		TArray<const FWorldContext*> Contexts;
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.WorldType == EWorldType::PIE && Context.World() && Context.World()->HasBegunPlay() && Context.GameViewport
				&& Context.GameViewport->GetGameViewportWidget().IsValid())
			{
				Contexts.Add(&Context);
			}
		}
		Contexts.Sort([](const FWorldContext& Left, const FWorldContext& Right) { return Left.PIEInstance < Right.PIEInstance; });

		TArray<UGameViewportClient*> Viewports;
		Viewports.Reserve(Contexts.Num());
		for (const FWorldContext* Context : Contexts)
		{
			Viewports.Add(Context->GameViewport);
		}
		return Viewports;
	}

	/** Puts a ready button, an image that takes no focus and an input recorder over the player's game, one under the other. */
	static TSharedRef<FPlayer> AddWidgetsTo(UGameViewportClient& GameViewport)
	{
		const TSharedRef<FPlayer> Player = MakeShared<FPlayer>();
		const TWeakPtr<FPlayer> WeakPlayer = Player;
		Player->GameViewport = &GameViewport;
		Player->ViewportWidget = GameViewport.GetGameViewportWidget();
		Player->InputKeyHandle = GameViewport.OnInputKey().AddLambda([WeakPlayer](const FInputKeyEventArgs& EventArgs)
		{
			const TSharedPtr<FPlayer> PinnedPlayer = WeakPlayer.Pin();
			if (PinnedPlayer.IsValid() && EventArgs.Event == IE_Pressed)
			{
				PinnedPlayer->GameKeysPressed.Add(EventArgs.Key);
			}
		});

		constexpr int32 AboveTheGame = 10000;
		GameViewport.AddViewportWidgetContent(
			SNew(SVerticalBox)
			+ SVerticalBox::Slot()
			[
				SAssignNew(Player->ReadyButton, SButton)
				.OnClicked_Lambda([WeakPlayer]()
				{
					if (const TSharedPtr<FPlayer> PinnedPlayer = WeakPlayer.Pin())
					{
						++PinnedPlayer->ReadyCount;
					}
					return FReply::Handled();
				})
				[
					SNew(STextBlock)
					.Text(INVTEXT("Ready"))
				]
			]
			+ SVerticalBox::Slot()
			[
				SAssignNew(Player->HudImage, SImage)
			]
			+ SVerticalBox::Slot()
			[
				SAssignNew(Player->InputRecorder, SWEInputRecorder)
			],
			AboveTheGame);
		return Player;
	}

	/**
	 * Puts the window of one player over the other's, so only the one in front takes the pointer.
	 * Side by side where an OS decides which one that is, since the test needs each in front in turn.
	 */
	static void PlaceWindows(TConstArrayView<TSharedRef<FPlayer>> PlayersToPlace)
	{
		FVector2f Position(100.f, 100.f);
		for (const TSharedRef<FPlayer>& Player : PlayersToPlace)
		{
			if (const TSharedPtr<SWindow> Window = FSlateApplication::Get().FindWidgetWindow(Player->ViewportWidget.ToSharedRef()))
			{
				Window->MoveWindowTo(Position);
				Position.X += AreWindowsWithoutOS() ? 0.f : Window->GetSizeInScreen().X;
			}
		}
	}

	/** Across the widgets of a player, a point near their left edge: the editor's notifications cover the right of the screen. */
	static constexpr float NearLeftEdge = 0.1f;

	/** Focuses the point the image of the player is at, as a caller that only sees the screen does. */
	static FWidgetExecutorFocusResponse FocusImageOf(const FPlayer& Player)
	{
		FWidgetExecutorFocusRequest Focus;
		Focus.Target.ScreenPosition = FVector2D(Player.HudImage->GetTickSpaceGeometry().GetAbsolutePositionAtCoordinates(FVector2f(NearLeftEdge, 0.5f)));
		return Executor().Focus(Focus);
	}

	TEST_METHOD(Input_ReachesOnlyThePlayerItIsAimedAt)
	{
		if (SkipWithoutPainting(*TestRunner))
		{
			return;
		}

		// Requesting a session closes the one already running, which is not this test's to end.
		ASSERT_THAT(IsFalse(GEditor->IsPlaySessionInProgress() || GEditor->IsPlayingOnLocalPCSession(),
			TEXT("A play session is already running, in the editor or in its own process, end it before this test")));

		const TSharedRef<uint64> StartFrame = MakeShared<uint64>(0);
		const TSharedRef<TOptional<FWidgetExecutorInputResponse>> HeldKey = MakeShared<TOptional<FWidgetExecutorInputResponse>>();
		TestCommandBuilder
			.Do(TEXT("Start two players"), [this]()
			{
				// The host project's game instance can log errors without a backend session, unrelated to the input.
				TestRunner->SetSuppressLogErrors();

				UserPlaySettings.Reset(DuplicateObject(GetDefault<ULevelEditorPlaySettings>(), GetTransientPackage()));
				PlaySettings.Reset(DuplicateObject(GetDefault<ULevelEditorPlaySettings>(), GetTransientPackage()));
				// Without networking, which plays no part in where input goes.
				PlaySettings->SetPlayNetMode(EPlayNetMode::PIE_Standalone);
				PlaySettings->SetPlayNumberOfClients(2);
				PlaySettings->SetRunUnderOneProcess(true);
				PlaySettings->bLaunchSeparateServer = false;
				PlaySettings->NewWindowWidth = 480;
				PlaySettings->NewWindowHeight = 360;
				FRequestPlaySessionParams Params;
				Params.WorldType = EPlaySessionWorldType::PlayInEditor;
				Params.EditorPlaySettings = PlaySettings.Get();
				// The base game mode, so the host project's game modes stay out of the test.
				Params.GameModeOverride = AGameModeBase::StaticClass();
				// An online login would make the session start wait for authentication.
				Params.bAllowOnlineSubsystem = false;
				GEditor->RequestPlaySession(Params);
				bRequestedPlaySession = true;
			})
			.Until(TEXT("Both have a game viewport"), []() { return GetPlayViewports().Num() == 2; }, FTimespan::FromSeconds(180))
			.Then(TEXT("Put widgets over both games"), [this, StartFrame]()
			{
				for (UGameViewportClient* GameViewport : GetPlayViewports())
				{
					Players.Add(AddWidgetsTo(*GameViewport));
				}
				ASSERT_THAT(AreEqual(Players.Num(), 2));
				PlaceWindows(Players);
				*StartFrame = GFrameCounter;
			})
			.Until(TEXT("Both have presented a few frames"), [StartFrame]() { return GFrameCounter >= *StartFrame + 30; }, FTimespan::FromSeconds(60))
			.Then(TEXT("Hold a key on the second player while the first has the focus"), [this, HeldKey]()
			{
				FWidgetExecutorFocusRequest FocusFirst;
				FocusFirst.Target.Ref = RefOf(Players[0]->InputRecorder);
				ASSERT_THAT(IsTrue(Executor().Focus(FocusFirst).bSuccess));

				FWidgetExecutorPressKeyRequest Press;
				Press.Key = TEXT("Tab");
				Press.Ref = RefOf(Players[1]->InputRecorder);
				Press.DurationSeconds = 0.3;
				Press.Repeat.DelaySeconds = 0.1;
				Press.Repeat.IntervalSeconds = 0.06;
				ASSERT_THAT(IsTrue(StartPressKey(Press, HeldKey) != INDEX_NONE));
			})
			.Until(TEXT("The key is released"), [HeldKey]() { return HeldKey->IsSet(); }, FTimespan::FromSeconds(30))
			.Then(TEXT("Only the second player saw the key, held and repeated"), [this, HeldKey]()
			{
				ASSERT_THAT(IsFalse(HeldKey->GetValue().WasRefused(), *HeldKey->GetValue().ErrorMessage.ToString()));

				// Repeats due at 0.1, 0.16, 0.22 and 0.28.
				const FWERecordedInput& OnSecond = Players[1]->InputRecorder->GetRecorded();
				ASSERT_THAT(AreEqual(OnSecond.KeyDownCount, 5));
				ASSERT_THAT(AreEqual(OnSecond.RepeatKeyDownCount, 4));
				ASSERT_THAT(AreEqual(OnSecond.KeyUpCount, 1));
				ASSERT_THAT(AreEqual(Players[0]->InputRecorder->GetRecorded().KeyDownCount, 0));
			})
			.Then(TEXT("Click the ready button of the second player, behind the first"), [this]()
			{
				FWidgetExecutorClickRequest Click;
				Click.Target.Ref = RefOf(Players[1]->ReadyButton);
				Click.Target.NormalizedPosition.X = NearLeftEdge;
				if (AreWindowsWithoutOS())
				{
					ASSERT_THAT(IsTrue(ActivateWindowOf(Players[0]->ViewportWidget)));
					const FWidgetExecutorPointerResponse Covered = ClickNow(Click);
					ASSERT_THAT(IsTrue(Covered.WasRefused()));
					ASSERT_THAT(IsTrue(Covered.ErrorMessage.ToString().Contains(TEXT("ActivateWindow on the widget")), *Covered.ErrorMessage.ToString()));
				}

				// As the refusal says.
				ASSERT_THAT(IsTrue(ActivateWindowOf(Players[1]->ReadyButton)));
				const FWidgetExecutorPointerResponse Response = ClickNow(Click);
				ASSERT_THAT(IsFalse(Response.WasRefused(), *Response.ErrorMessage.ToString()));
				ASSERT_THAT(AreEqual(Players[1]->ReadyCount, 1));
				ASSERT_THAT(AreEqual(Players[0]->ReadyCount, 0));
			})
			.Then(TEXT("Keys go to the game of the player whose screen was focused"), [this]()
			{
				// The user's play settings can hand the gamepad of one game to the next, which the engine does after Slate.
				const bool bGamepadGoesToTheOther = GEditorConfigProvider->GetLevelEditorPlaySettingsRouteGamepadToSecondWindow()
					&& GEditorConfigProvider->GetLevelEditorPlaySettingsRunUnderOneProcess();

				// The first player last, so both directions of the change are covered.
				for (const int32 AimedAt : { 1, 0 })
				{
					FPlayer& Aimed = *Players[AimedAt];
					FPlayer& Other = *Players[1 - AimedAt];
					ASSERT_THAT(IsTrue(ActivateWindowOf(Aimed.ViewportWidget)));
					const FWidgetExecutorFocusResponse Focused = FocusImageOf(Aimed);
					ASSERT_THAT(IsTrue(Focused.bSuccess, *Focused.ErrorMessage.ToString()));
					ASSERT_THAT(IsTrue(ResolveTarget(Focused.FocusedWidget) == Aimed.ViewportWidget, *Focused.FocusedWidget.Description));

					for (const FKey& Key : { EKeys::E, EKeys::Gamepad_FaceButton_Left })
					{
						Aimed.GameKeysPressed.Reset();
						Other.GameKeysPressed.Reset();
						FWidgetExecutorPressKeyRequest Press;
						Press.Key = Key.ToString();
						const FWidgetExecutorInputResponse Response = PressKeyNow(Press);
						ASSERT_THAT(IsFalse(Response.WasRefused(), *Response.ErrorMessage.ToString()));

						const bool bExpectedOnTheOther = Key.IsGamepadKey() && bGamepadGoesToTheOther;
						ASSERT_THAT(AreEqual(Aimed.GameKeysPressed.Num(), bExpectedOnTheOther ? 0 : 1, *Key.ToString()));
						ASSERT_THAT(AreEqual(Other.GameKeysPressed.Num(), bExpectedOnTheOther ? 1 : 0, *Key.ToString()));
					}
				}
				GEditor->RequestEndPlayMap();
			})
			.Until(TEXT("PIE ended"), []() { return !GEditor->IsPlaySessionInProgress(); }, FTimespan::FromSeconds(60));
	}
};
