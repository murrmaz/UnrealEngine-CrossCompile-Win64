// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CQTest.h"
#include "Engine/TextureDefines.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Framework/Application/IMenu.h"
#include "Framework/Application/SlateApplication.h"
#include "Input/Events.h"
#include "Input/HittestGrid.h"
#include "Internationalization/Text.h"
#include "Layout/WidgetPath.h"
#include "Math/Vector2D.h"
#include "Misc/App.h"
#include "Misc/CoreMiscDefines.h"
#include "Misc/Timespan.h"
#include "RenderDeferredCleanup.h"
#include "Shared/WFTestScope.h"
#include "Slate/WidgetRenderer.h"
#include "Templates/SharedPointer.h"
#include "UObject/NameTypes.h"
#include "UObject/StrongObjectPtr.h"
#include "WFSubsystem.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SVirtualWindow.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

namespace UE::WidgetFinderTests::Windows
{
	inline const TCHAR* FirstWindowTitle = TEXT("WidgetFinderWindowTestFirst");
	inline const TCHAR* SecondWindowTitle = TEXT("WidgetFinderWindowTestSecond");

	/** Each untitled test window, found by the text it shows. */
	inline const TCHAR* UntitledFirstWindowQuery = TEXT("and(windowtype(*), has(text(WFTestUntitledFirst)))");
	inline const TCHAR* UntitledSecondWindowQuery = TEXT("and(windowtype(*), has(text(WFTestUntitledSecond)))");

	/** The title a test window is stored under before it is renamed, and that a second window then opens with. */
	inline const TCHAR* RenamedWindowTitleBefore = TEXT("WFTestRenamedBefore");

	/** The window renamed after it was stored and the one opened with its old title, each found by the text it shows. */
	inline const TCHAR* RenamedWindowQuery = TEXT("and(windowtype(*), has(text(WFTestRenamedContent)))");
	inline const TCHAR* TakerWindowQuery = TEXT("and(windowtype(*), has(text(WFTestTakerContent)))");

	/** The virtual test window, found by the text it shows. */
	inline const TCHAR* VirtualWindowQuery = TEXT("and(type(SVirtualWindow), has(text(WFTestVirtualContent)))");

	/** The window fields an agent lists top-level windows with, on two windows the test opens. */
	TEST_CLASS_WITH_FLAGS(WidgetFinderWindows, "Editor.WidgetFinder.Windows", WidgetFinderTestFlags)
	{
		FTestScope Scope;
		TSharedPtr<SWindow> First;
		TSharedPtr<SWindow> Second;

		/** A menu opened from the first window, dismissed after the test, and the text it shows. */
		TSharedPtr<IMenu> Menu;
		TSharedPtr<STextBlock> MenuText;

		/** Windows a single test opens, destroyed after it: untitled ones, or a renamed one and the one taking its title. */
		TArray<TSharedPtr<SWindow>> OpenedByTest;

		/** A window a widget renderer draws off screen, with no parent and no title, and what draws it. */
		TSharedPtr<SVirtualWindow> VirtualWindow;
		FWidgetRenderer* VirtualRenderer = nullptr;
		TStrongObjectPtr<UTextureRenderTarget2D> VirtualTarget;
		FHittestGrid VirtualHitTestGrid;

		/** Active before the test, and made active again after it. */
		TSharedPtr<SWindow> ActiveBefore;

		/** Whether the editor was the application in front before the test, restored after it. */
		bool bApplicationWasActive = true;

		/**
		 * Focus goes to the button when the window is activated, as it goes to some content in a real window.
		 * With nothing to take it, focus lands on the window itself, and the focus change alone has the store read it again.
		 */
		static TSharedRef<SWindow> OpenWindow(const TCHAR* Title)
		{
			const TSharedRef<SButton> Button = SNew(SButton).Text(FText::FromString(Title));
			const TSharedRef<SWindow> Window = SNew(SWindow)
				.Title(FText::FromString(Title))
				.ClientSize(FVector2f(200.f, 100.f))
				[
					Button
				];
			Window->SetWidgetToFocusOnActivate(Button);
			FSlateApplication::Get().AddWindow(Window);
			return Window;
		}

		static TSharedRef<SWindow> OpenUntitledWindow(const TCHAR* Content)
		{
			const TSharedRef<SWindow> Window = SNew(SWindow)
				.ClientSize(FVector2f(200.f, 100.f))
				[
					SNew(STextBlock).Text(FText::FromString(Content))
				];
			FSlateApplication::Get().AddWindow(Window);
			return Window;
		}

		static TSharedRef<SWindow> OpenTextWindow(const TCHAR* Title, const TCHAR* Content)
		{
			const TSharedRef<SWindow> Window = SNew(SWindow)
				.Title(FText::FromString(Title))
				.ClientSize(FVector2f(200.f, 100.f))
				[
					SNew(STextBlock).Text(FText::FromString(Content))
				];
			FSlateApplication::Get().AddWindow(Window);
			return Window;
		}

		static void Activate(const TSharedPtr<SWindow>& Window)
		{
			const FWindowActivateEvent Event(FWindowActivateEvent::EA_Activate, Window.ToSharedRef());
			FSlateApplication::Get().ProcessWindowActivatedEvent(Event);
		}

		/** Is the menu's own window the one Slate calls active, as it is once the menu holds the focus? */
		bool IsMenuWindowActiveForSlate() const
		{
			const TSharedPtr<SWindow> MenuWindow = Menu.IsValid() ? Menu->GetOwnedWindow() : nullptr;
			return MenuWindow.IsValid() && FSlateApplication::Get().GetActiveTopLevelWindow() == MenuWindow;
		}

		/** How many rows of the window with that title match Inner, or INDEX_NONE when the query is rejected. */
		static int32 CountWindows(const TCHAR* Title, const TCHAR* Inner)
		{
			const FWidgetFinderQueryResponse Response = RunQuery(FString::Printf(TEXT("and(windowtitle(%s), %s)"), Title, Inner));
			return Response.bSuccess ? Response.TotalMatchCount : INDEX_NONE;
		}

		BEFORE_EACH()
		{
			// Taken first: the fixture's own window can become the active one.
			ActiveBefore = FSlateApplication::Get().GetActiveTopLevelWindow();
			bApplicationWasActive = FSlateApplication::Get().IsActive();

			// A window is only active while its application is in front, which a test run in the background is not.
			FSlateApplication::Get().ProcessApplicationActivationEvent(true);

			Scope.Setup();
			First = OpenWindow(FirstWindowTitle);
			Second = OpenWindow(SecondWindowTitle);
			TickSlate();
		}

		AFTER_EACH()
		{
			if (Menu.IsValid())
			{
				Menu->Dismiss();
				Menu.Reset();
			}
			MenuText.Reset();
			for (const TSharedPtr<SWindow>& Window : OpenedByTest)
			{
				Window->RequestDestroyWindow();
			}
			OpenedByTest.Reset();
			if (VirtualRenderer != nullptr)
			{
				// Its resources are released on the render thread.
				BeginCleanup(VirtualRenderer);
				VirtualRenderer = nullptr;
			}
			VirtualTarget.Reset();
			VirtualWindow.Reset();
			for (TSharedPtr<SWindow>* Window : { &First, &Second })
			{
				if (Window->IsValid())
				{
					(*Window)->RequestDestroyWindow();
					Window->Reset();
				}
			}
			if (ActiveBefore.IsValid())
			{
				Activate(ActiveBefore);
				ActiveBefore.Reset();
			}
			FSlateApplication::Get().ProcessApplicationActivationEvent(bApplicationWasActive);
			Scope.TearDown();
		}

		TEST_METHOD(WindowFields_AreOnTopLevelWindowsOnly)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(*)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(
						FString::Printf(TEXT("and(windowtitle(%s), windowactive(*))"), FirstWindowTitle),
						{ FName("windowregular"), FName("windowtype"), FName("windowtitle"), FName("type") });
					ASSERT_THAT(AreEqual(1, Response.TotalMatchCount, TEXT("Only the window itself has the window fields, not its content")));
					const FWidgetFinderQueryMatch& Match = Response.Results[0];
					ASSERT_THAT(AreEqual(FString(TEXT("SWindow")), FieldString(Match, TEXT("type"))));
					ASSERT_THAT(AreEqual(FString(FirstWindowTitle), FieldString(Match, TEXT("windowtitle"))));
					ASSERT_THAT(AreEqual(FString(TEXT("Normal")), FieldString(Match, TEXT("windowtype"))));
					ASSERT_THAT(AreEqual(1, CountWindows(FirstWindowTitle, TEXT("windowregular(true)")), TEXT("A plain window is a regular one")));
					ASSERT_THAT(AreEqual(0, CountWindows(FirstWindowTitle, TEXT("windowtype(Menu)"))));
					ASSERT_THAT(AreEqual(0, CountWindows(FirstWindowTitle, TEXT("any(Normal)")),
						TEXT("The window fields are not searched by a bare word")));
				});
		}

		/** Activating a window invalidates neither it nor the one it replaces, so only the watcher brings the change to the store. */
		TEST_METHOD(WindowActive_FollowsTheActiveWindow)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(*)")) == 1
						&& CountWindows(SecondWindowTitle, TEXT("windowactive(*)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					Activate(First);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(true)")) == 1
						&& CountWindows(SecondWindowTitle, TEXT("windowactive(false)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					Activate(Second);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(false)")) == 1
						&& CountWindows(SecondWindowTitle, TEXT("windowactive(true)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(FSlateApplication::Get().GetActiveTopLevelWindow() == Second));
					ASSERT_THAT(AreEqual(1, RunQuery(TEXT("windowactive(true)")).TotalMatchCount, TEXT("One window is active at a time")));
				});
		}

		/** Slate keeps its active window while another application is in front, where no window receives the user's input. */
		TEST_METHOD(WindowActive_IsFalseWhileAnotherApplicationIsInFront)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(*)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					Activate(First);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(true)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					FSlateApplication::Get().ProcessApplicationActivationEvent(false);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(false)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(0, RunQuery(TEXT("windowactive(true)")).TotalMatchCount,
						TEXT("No window is active while the application is not")));
					FSlateApplication::Get().ProcessApplicationActivationEvent(true);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(true)")) == 1;
				}, FTimespan::FromSeconds(10.0));
		}

		/**
		 * Slate makes the menu's own window the active one once the menu takes the focus.
		 * The window the user is working in is still the one the menu was opened from.
		 */
		TEST_METHOD(WindowActive_StaysOnTheWindowAMenuWasOpenedFrom)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(*)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					Activate(First);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(true)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					const TSharedRef<SButton> MenuButton = SNew(SButton)
						[
							SAssignNew(MenuText, STextBlock).Text(FText::FromString(TEXT("WFTestMenuItem")))
						];
					Menu = FSlateApplication::Get().PushMenu(First->GetContent(), FWidgetPath(), MenuButton,
						First->GetPositionInScreen(), FPopupTransitionEffect(FPopupTransitionEffect::None), /*bFocusImmediately*/ true);
					ASSERT_THAT(IsTrue(Menu.IsValid()));
				})
				.Until([]()
				{
					TickSlate();
					return RunQuery(TEXT("text(WFTestMenuItem)")).TotalMatchCount >= 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					// The store only changes on a flush. This text reaching it proves one ran with the menu holding the focus.
					if (IsMenuWindowActiveForSlate())
					{
						MenuText->SetText(FText::FromString(TEXT("WFTestMenuItemFocused")));
					}
				})
				.Until([this]()
				{
					TickSlate();
					return !IsMenuWindowActiveForSlate() || RunQuery(TEXT("text(WFTestMenuItemFocused)")).TotalMatchCount >= 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					if (!IsMenuWindowActiveForSlate())
					{
						TestRunner->AddInfo(TEXT("Skipped: the menu did not get a window of its own holding the focus here."));
						return;
					}

					ASSERT_THAT(AreEqual(1, CountWindows(FirstWindowTitle, TEXT("windowactive(true)")),
						TEXT("The window the menu was opened from stays the active one")));
					ASSERT_THAT(AreEqual(1, RunQuery(TEXT("windowactive(true)")).TotalMatchCount, TEXT("And the menu's window is not")));
				});
		}

		/** A minimized window is out of any painted window, where a row keeps what was last read: its window state must still follow. */
		TEST_METHOD(WindowActive_IsFalseOnceTheWindowIsMinimized)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(*)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					Activate(First);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(true)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					First->Minimize();
				})
				.Until([this]()
				{
					TickSlate();

					// Without a native window to minimize there is nothing to check: the last step says so.
					return !First->IsWindowMinimized() || CountWindows(FirstWindowTitle, TEXT("windowactive(false)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					if (!First->IsWindowMinimized())
					{
						TestRunner->AddInfo(TEXT("Skipped: the window cannot be minimized here."));
						return;
					}
					ASSERT_THAT(AreEqual(0, RunQuery(TEXT("windowactive(true)")).TotalMatchCount, TEXT("A minimized window is not the active one")));
					First->Restore();
				});
		}

		/** Untitled windows resolve to one selector, so without a slot each they share a row, and the content of both is found under it. */
		TEST_METHOD(UntitledWindows_EachKeepTheirOwnRowAndContent)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			OpenedByTest.Add(OpenUntitledWindow(TEXT("WFTestUntitledFirst")));
			OpenedByTest.Add(OpenUntitledWindow(TEXT("WFTestUntitledSecond")));

			TestCommandBuilder
				.Until([]()
				{
					// On the window rows, not the texts alone: a text can be stored a flush before its window.
					TickSlate();
					return RunQuery(UntitledFirstWindowQuery).TotalMatchCount == 1
						&& RunQuery(UntitledSecondWindowQuery).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					const FWidgetFinderQueryResponse FirstWindow = RunQueryWithFields(UntitledFirstWindowQuery, { FName("stableid"), FName("path") });
					const FWidgetFinderQueryResponse SecondWindow = RunQueryWithFields(UntitledSecondWindowQuery, { FName("stableid"), FName("path") });
					ASSERT_THAT(AreEqual(1, FirstWindow.TotalMatchCount, TEXT("The first window has a row")));
					ASSERT_THAT(AreEqual(1, SecondWindow.TotalMatchCount, TEXT("The second window has a row")));
					ASSERT_THAT(AreNotEqual(FieldString(FirstWindow.Results[0], TEXT("stableid")), FieldString(SecondWindow.Results[0], TEXT("stableid")),
						TEXT("Each window has its own id")));
					ASSERT_THAT(AreEqual(0, RunQuery(TEXT("and(windowtype(*), has(text(WFTestUntitledFirst)), has(text(WFTestUntitledSecond)))")).TotalMatchCount,
						TEXT("No window holds the content of both")));

					// The path of each is a query finding that window. The first one's carries no slot, so it finds the later ones too.
					for (const FWidgetFinderQueryResponse* Window : { &FirstWindow, &SecondWindow })
					{
						const FString StableId = FieldString(Window->Results[0], TEXT("stableid"));
						const FString Path = FieldString(Window->Results[0], TEXT("path"));
						ASSERT_THAT(AreEqual(1, RunQuery(FString::Printf(TEXT("and(sel(%s), stableid(%s))"), *Path, *StableId)).TotalMatchCount,
							TEXT("The path selects its window")));
					}
				});
		}

		/**
		 * The row and content of a renamed window stay stored under its old title until it is extracted again.
		 * A window opened with that title meanwhile must get a row of its own, not the renamed window's.
		 */
		TEST_METHOD(RenamedWindow_KeepsItsRowWhenAnotherTakesItsOldTitle)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			OpenedByTest.Add(OpenTextWindow(RenamedWindowTitleBefore, TEXT("WFTestRenamedContent")));

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return RunQuery(RenamedWindowQuery).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					// A window that opens takes the focus, and the store reads the window losing it again.
					// So the renamed window is left in the background first, or opening the second one would bring it up to date.
					Activate(First);
				})
				.Until([]()
				{
					TickSlate();
					return CountWindows(FirstWindowTitle, TEXT("windowactive(true)")) == 1
						&& CountWindows(RenamedWindowTitleBefore, TEXT("windowactive(false)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					OpenedByTest[0]->SetTitle(FText::FromString(TEXT("WFTestRenamedAfter")));
					OpenedByTest.Add(OpenTextWindow(RenamedWindowTitleBefore, TEXT("WFTestTakerContent")));
				})
				.Until([]()
				{
					TickSlate();
					return RunQuery(TakerWindowQuery).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					const FWidgetFinderQueryResponse RenamedWindow = RunQueryWithFields(RenamedWindowQuery, { FName("stableid") });
					const FWidgetFinderQueryResponse TakerWindow = RunQueryWithFields(TakerWindowQuery, { FName("stableid") });
					ASSERT_THAT(AreEqual(1, RenamedWindow.TotalMatchCount, TEXT("The renamed window still has its row and content")));
					ASSERT_THAT(AreEqual(1, TakerWindow.TotalMatchCount, TEXT("The window with its old title has a row")));
					ASSERT_THAT(AreNotEqual(FieldString(RenamedWindow.Results[0], TEXT("stableid")), FieldString(TakerWindow.Results[0], TEXT("stableid")),
						TEXT("Each window has its own id")));
					ASSERT_THAT(AreEqual(0, RunQuery(TEXT("and(windowtype(*), has(text(WFTestRenamedContent)), has(text(WFTestTakerContent)))")).TotalMatchCount,
						TEXT("No window holds the content of both")));
				});
		}

		TEST_METHOD(RenamedWindow_MovesToItsNewTitleWithItsContent)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			OpenedByTest.Add(OpenTextWindow(RenamedWindowTitleBefore, TEXT("WFTestRenamedContent")));

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return RunQuery(RenamedWindowQuery).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(10.0))
				// Left in the background first, so that no activation change has the renamed window extracted again.
				.Then([this]() { Activate(First); })
				.Until([]()
				{
					TickSlate();
					return CountWindows(RenamedWindowTitleBefore, TEXT("windowactive(false)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]() { OpenedByTest[0]->SetTitle(FText::FromString(TEXT("WFTestRenamedAfter"))); })
				.Until(TEXT("The window and its content are stored under the new title only"), []()
				{
					TickSlate();
					return RunQuery(TEXT("and(text(WFTestRenamedContent), windowtitle(WFTestRenamedAfter))")).TotalMatchCount == 1
						&& RunQuery(TEXT("windowtitle(WFTestRenamedBefore)")).TotalMatchCount == 0;
				}, FTimespan::FromSeconds(10.0));
		}

		/**
		 * A widget renderer's window has no parent, so it is a root, and it has no window fields.
		 * Its path must not name a window type, or the path would select nothing.
		 */
		TEST_METHOD(VirtualWindow_PathSelectsIt)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			const FVector2D DrawSize(200.0, 100.0);
			VirtualWindow = SNew(SVirtualWindow).Size(DrawSize);
			VirtualWindow->SetContent(SNew(STextBlock).Text(FText::FromString(TEXT("WFTestVirtualContent"))));
			VirtualWindow->Resize(FVector2f(DrawSize));
			VirtualTarget.Reset(FWidgetRenderer::CreateTargetFor(DrawSize, TF_Bilinear, /*bUseGammaCorrection*/ false));
			VirtualRenderer = new FWidgetRenderer();

			TestCommandBuilder
				.Until([this, DrawSize]()
				{
					// Only its renderer paints a virtual window, and the store admits a widget once it has painted.
					VirtualRenderer->DrawWindow(VirtualTarget.Get(), VirtualHitTestGrid, VirtualWindow.ToSharedRef(), 1.0f, DrawSize, FApp::GetDeltaTime());
					TickSlate();
					return RunQuery(VirtualWindowQuery).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Window = RunQueryWithFields(VirtualWindowQuery, { FName("stableid"), FName("path") });
					ASSERT_THAT(AreEqual(1, Window.TotalMatchCount, TEXT("The virtual window has a row")));
					ASSERT_THAT(AreEqual(0, RunQuery(FString::Printf(TEXT("and(%s, windowtype(*))"), VirtualWindowQuery)).TotalMatchCount,
						TEXT("A virtual window has no window type")));

					const FString StableId = FieldString(Window.Results[0], TEXT("stableid"));
					const FString Path = FieldString(Window.Results[0], TEXT("path"));
					ASSERT_THAT(AreEqual(1, RunQuery(FString::Printf(TEXT("and(sel(%s), stableid(%s))"), *Path, *StableId)).TotalMatchCount,
						TEXT("The path selects its window")));
				});
		}
	};
}
