// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CanvasTypes.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CQTest.h"
#include "Debug/DebugDrawerHandle.h"
#include "Debug/DebugDrawService.h"
#include "Editor.h"
#include "Editor/EditorEngine.h"
#include "Engine/Canvas.h"
#include "Engine/GameViewportClient.h"
#include "Engine/World.h"
#include "GameFramework/GameModeBase.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Math/Color.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Base64.h"
#include "Misc/Timespan.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "Slate/SceneViewport.h"
#include "Templates/SharedPointer.h"
#include "UObject/Package.h"
#include "UObject/StrongObjectPtr.h"
#include "UnrealEngine.h"
#include "WESubsystem.h"
#include "WETestUtils.h"
#include "Widgets/SViewport.h"

using namespace UE::WidgetExecutorTests;

TEST_CLASS_WITH_FLAGS(WidgetExecutorScreenshotPIE, "Editor.WidgetExecutor.ScreenshotPIE", WidgetExecutorTestFlags)
{
	FDebugDrawerHandle DebugDrawHandle;
	TStrongObjectPtr<ULevelEditorPlaySettings> PlaySettings;

	/** True once this test requested its play session, so cleanup never ends one it does not own. */
	bool bRequestedPlaySession = false;

	AFTER_EACH()
	{
		if (DebugDrawHandle.IsValid())
		{
			UDebugDrawService::Unregister(DebugDrawHandle);
			DebugDrawHandle.Reset();
		}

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
	}

	/** The game viewport widget of the running play session, or null when there is none. */
	static TSharedPtr<SViewport> GetPlayViewportWidget()
	{
		const FWorldContext* Context = GEditor && GEditor->PlayWorld ? GEditor->GetWorldContextFromWorld(GEditor->PlayWorld) : nullptr;
		return Context && Context->GameViewport ? Context->GameViewport->GetGameViewportWidget() : nullptr;
	}

	/** Captures the play session's game viewport and reads its center pixel. False when the capture or decoding fails. */
	bool CaptureViewportCenter(bool bDrawDebugCanvas, FColor& OutCenter)
	{
		const TSharedPtr<SViewport> ViewportWidget = GetPlayViewportWidget();
		if (!Assert.IsTrue(ViewportWidget.IsValid(), TEXT("PIE has a game viewport")))
		{
			return false;
		}

		FWidgetExecutorScreenshotRequest Request;
		Request.Ref = RefOf(ViewportWidget);
		Request.bDrawDebugCanvas = bDrawDebugCanvas;
		const FWidgetExecutorScreenshotResponse Response = Executor().Screenshot(Request);
		if (!Assert.IsTrue(Response.bSuccess, *Response.ErrorMessage.ToString()))
		{
			return false;
		}

		TArray<uint8> Png;
		FImage Image;
		if (!Assert.IsTrue(FBase64::Decode(Response.Image.Data, Png) && FImageUtils::DecompressImage(Png.GetData(), Png.Num(), Image),
			TEXT("The screenshot decodes as a PNG")))
		{
			return false;
		}
		OutCenter = Image.AsBGRA8()[Image.SizeY / 2 * Image.SizeX + Image.SizeX / 2];
		return true;
	}

	static bool IsRed(const FColor& Color)
	{
		return Color.R > 200 && Color.G < 50 && Color.B < 50;
	}

	TEST_METHOD(Screenshot_IncludesTheGameViewportDebugCanvasUnlessDisabled)
	{
		if (SkipWithoutPainting(*TestRunner))
		{
			return;
		}

		// Requesting a session closes the one already running, which is not this test's to end.
		ASSERT_THAT(IsFalse(GEditor->IsPlaySessionInProgress(), TEXT("A play session is already running, end it before this test")));

		const TSharedRef<uint64> StartFrame = MakeShared<uint64>(0);
		TestCommandBuilder
			.Do(TEXT("Start PIE"), [this]()
			{
				// The host project's game instance can log errors without a backend session, unrelated to Screenshot.
				TestRunner->SetSuppressLogErrors();

				// One standalone instance on the base game mode, so the host project's game modes stay out of the test.
				PlaySettings.Reset(DuplicateObject(GetDefault<ULevelEditorPlaySettings>(), GetTransientPackage()));
				PlaySettings->SetPlayNetMode(EPlayNetMode::PIE_Standalone);
				PlaySettings->SetPlayNumberOfClients(1);
				PlaySettings->bLaunchSeparateServer = false;
				FRequestPlaySessionParams Params;
				Params.WorldType = EPlaySessionWorldType::PlayInEditor;
				Params.EditorPlaySettings = PlaySettings.Get();
				Params.GameModeOverride = AGameModeBase::StaticClass();
				// An online login would make the session start wait for authentication.
				Params.bAllowOnlineSubsystem = false;
				GEditor->RequestPlaySession(Params);
				bRequestedPlaySession = true;
			})
			.Until(TEXT("PIE has a game viewport"), []() { return GetPlayViewportWidget().IsValid(); }, FTimespan::FromSeconds(120))
			.Do(TEXT("Draw a red tile on the debug canvas"), [this, StartFrame]()
			{
				// Covers the whole viewport, drawn on the debug canvas the way showdebug and stat text are.
				DebugDrawHandle = UDebugDrawService::Register(TEXT("Game"), FDebugDrawDelegate::CreateLambda(
					[](UCanvas* Canvas, APlayerController*)
					{
						Canvas->Canvas->DrawTile(0.0, 0.0, Canvas->ClipX, Canvas->ClipY, 0.f, 0.f, 1.f, 1.f, FLinearColor::Red);
					}));
				*StartFrame = GFrameCounter;
			})
			.Until(TEXT("PIE has presented a few frames"), [StartFrame]() { return GFrameCounter >= *StartFrame + 30; }, FTimespan::FromSeconds(60))
			.Then(TEXT("Screenshot the game viewport without the debug canvas"), [this]()
			{
				// Runs first, as the capture path that missed the debug canvas before the redraw was added.
				FColor Center;
				ASSERT_THAT(IsTrue(CaptureViewportCenter(/*bDrawDebugCanvas*/ false, Center)));
				ASSERT_THAT(IsFalse(IsRed(Center), *FString::Printf(TEXT("Center pixel %s is not the red debug tile"), *Center.ToString())));
			})
			.Then(TEXT("Screenshot without the debug canvas while Slate has not painted it yet"), [this]()
			{
				const FWorldContext* Context = GEditor->GetWorldContextFromWorld(GEditor->PlayWorld);
				// Checked outside the assert, which static analysis does not see through.
				if (!Context || !Context->GameViewport || !Context->GameViewport->Viewport)
				{
					ASSERT_FAIL(TEXT("PIE has no game viewport"));
				}
				{
					FScopedConditionalWorldSwitcher WorldSwitcher(Context->World());
					Context->GameViewport->Viewport->DrawAndSubmit();
				}

				FColor Center;
				ASSERT_THAT(IsTrue(CaptureViewportCenter(/*bDrawDebugCanvas*/ false, Center)));
				ASSERT_THAT(IsFalse(IsRed(Center), *FString::Printf(TEXT("Center pixel %s is not the pending red debug tile"), *Center.ToString())));
			})
			.Then(TEXT("Screenshot from a listener of the viewport draw does not redraw again"), [this]()
			{
				FWidgetExecutorScreenshotRequest Request;
				Request.Ref = RefOf(GetPlayViewportWidget());

				// The listener stops by itself at MaxDepth, so a missing guard fails the test instead of exhausting the stack.
				constexpr int32 MaxDepth = 4;
				int32 Depth = 0;
				int32 DeepestDepth = 0;
				const FDelegateHandle ListenerHandle = UGameViewportClient::OnViewportRendered().AddLambda(
					[&Request, &Depth, &DeepestDepth](FViewport*)
					{
						++Depth;
						DeepestDepth = FMath::Max(DeepestDepth, Depth);
						if (Depth < MaxDepth)
						{
							Executor().Screenshot(Request);
						}
						--Depth;
					});
				const FWidgetExecutorScreenshotResponse Response = Executor().Screenshot(Request);
				UGameViewportClient::OnViewportRendered().Remove(ListenerHandle);

				ASSERT_THAT(IsTrue(Response.bSuccess, *Response.ErrorMessage.ToString()));
				ASSERT_THAT(AreEqual(DeepestDepth, 1));
			})
			.Then(TEXT("Screenshot the game viewport with the debug canvas"), [this]()
			{
				FColor Center;
				ASSERT_THAT(IsTrue(CaptureViewportCenter(/*bDrawDebugCanvas*/ true, Center)));
				ASSERT_THAT(IsTrue(IsRed(Center), *FString::Printf(TEXT("Center pixel %s is the red debug tile"), *Center.ToString())));

				GEditor->RequestEndPlayMap();
			})
			.Until(TEXT("PIE ended"), []() { return !GEditor->IsPlaySessionInProgress(); }, FTimespan::FromSeconds(60));
	}
};
