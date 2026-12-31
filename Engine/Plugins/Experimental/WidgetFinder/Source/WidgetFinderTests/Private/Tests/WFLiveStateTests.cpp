// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Async/Async.h"
#include "Containers/Set.h"
#include "CoreGlobals.h"
#include "CQTest.h"
#include "Framework/Application/SlateApplication.h"
#include "GenericPlatform/GenericApplication.h"
#include "HAL/PlatformTLS.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "MoviePlayer.h"
#include "Shared/WFTestScope.h"
#include "Styling/SlateTypes.h"
#include "Templates/UnrealTemplate.h"
#include "Types/ISlateMetaData.h"
#include "WFQueryTermTypes.h"
#include "WFSubsystem.h"
#include "WFWaitAsyncResult.h"
#include "Widgets/SWFTestPanel.h"

namespace UE::WidgetFinderTests::LiveState
{
	/**
	 * State changes that send no invalidation, which reach the store through FSlateCoreDelegates::OnWidgetStateChanged.
	 * Driven on the panel's bare leaf, since several stock widgets invalidate when their enabled or hovered state changes.
	 */
	TEST_CLASS_WITH_FLAGS(WidgetFinderLiveState, "Editor.WidgetFinder.LiveState", WidgetFinderTestFlags)
	{
		FTestScope Scope;

		BEFORE_EACH() { Scope.Setup(); }
		AFTER_EACH() { Scope.TearDown(); }

		static int32 LeafCount(const TCHAR* EnabledValue)
		{
			return RunQuery(Scoped(*FString::Printf(TEXT("and(tag(WFTestLeaf), enabled(%s))"), EnabledValue))).TotalMatchCount;
		}

		static int32 HoveredLeafCount(const TCHAR* HoveredValue)
		{
			return RunQuery(Scoped(*FString::Printf(TEXT("and(tag(WFTestLeaf), hovered(%s))"), HoveredValue))).TotalMatchCount;
		}

		static int32 MatchCount(const TCHAR* Query)
		{
			return RunQuery(Scoped(Query)).TotalMatchCount;
		}

		/**
		 * Moves the mouse to the centre of the rect the finder reports for Tag, through Slate's hit testing as a real
		 * mouse is, so the widget there gets OnMouseEnter and the one it left OnMouseLeave. False when Tag is not stored.
		 */
		static bool MoveMouseOver(const TCHAR* Tag)
		{
			const FWidgetFinderQueryResponse Response = RunQuery(Scoped(*FString::Printf(TEXT("tag(%s)"), Tag)));
			if (Response.Results.Num() != 1)
			{
				return false;
			}
			const FWidgetFinderQueryMatch& Match = Response.Results[0];
			const FVector2f Center(
				FieldFloat(Match, TEXT("x")) + FieldFloat(Match, TEXT("abswidth")) * 0.5f,
				FieldFloat(Match, TEXT("y")) + FieldFloat(Match, TEXT("absheight")) * 0.5f);

			// The OS cursor moves too: each Slate tick synthesizes a move at the real cursor position, which would
			// otherwise send the leaf OnMouseLeave before the cache flushes.
			FSlateApplication& Slate = FSlateApplication::Get();
			Slate.SetCursorPos(FVector2D(Center));
			const FPointerEvent Move(FSlateApplication::CursorUserIndex, FSlateApplication::CursorPointerIndex,
				Center, Center, TSet<FKey>(), FKey(), 0.0f, FModifierKeysState());
			Slate.ProcessMouseMoveEvent(Move);
			return true;
		}

		TEST_METHOD(SetEnabled_ReachesTheStoreBothWays)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				.Then([this]() { Scope.Panel->SetLeafEnabled(false); })
				.Until(TEXT("The disabled leaf is stored as disabled"), []()
				{
					TickSlate();
					return LeafCount(TEXT("false")) == 1;
				})
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(0, LeafCount(TEXT("true")), TEXT("enabled(true) no longer matches it")));
					Scope.Panel->SetLeafEnabled(true);
				})
				.Until(TEXT("The re-enabled leaf is stored as enabled"), []()
				{
					TickSlate();
					return LeafCount(TEXT("true")) == 1;
				});
		}

		TEST_METHOD(SetEnabled_ResolvesAWaitForTheDisabledState)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				.Then([this]()
				{
					const UWidgetFinderWaitAsyncResult* Result = Scope.StartWait(
						Scoped(TEXT("and(tag(WFTestLeaf), enabled(false))")),
						EWidgetFinderQueryComparisonOperator::GreaterOrEqual, 1, 5.0);
					ASSERT_THAT(IsTrue(!Result->bIsComplete, TEXT("The leaf starts enabled")));

					Scope.Panel->SetLeafEnabled(false);
				})
				.Until([this]()
				{
					TickSlate();
					return Scope.WaitResult->bIsComplete;
				})
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(WaitFlag(*Scope.WaitResult, TEXT("bConditionMet")),
						TEXT("The wait resolved on the disabled state")));
					ASSERT_THAT(IsTrue(!WaitFlag(*Scope.WaitResult, TEXT("bTimedOut")),
						TEXT("Not on the timeout")));
				});
		}

		TEST_METHOD(SetEnabled_ReachesTheStoreWhileNotPainting)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				// The visibility change invalidates, so the row is re-extracted as hidden before the leaf is disabled.
				.Then([this]() { Scope.Panel->SetLeafVisibility(EVisibility::Hidden); })
				.Until([]()
				{
					TickSlate();
					return RunQuery(Scoped(TEXT("and(tag(WFTestLeaf), visible(false))"))).TotalMatchCount == 1;
				})
				.Then([this]() { Scope.Panel->SetLeafEnabled(false); })
				.Until(TEXT("The hidden leaf is stored as disabled"), []()
				{
					TickSlate();
					return LeafCount(TEXT("false")) == 1;
				});
		}

		TEST_METHOD(Hovered_ReachesTheStoreBothWays)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && HoveredLeafCount(TEXT("false")) == 1; })
				.Then([this]() { ASSERT_THAT(IsTrue(MoveMouseOver(TEXT("WFTestLeaf")), TEXT("The leaf is stored"))); })
				.Until(TEXT("The hovered leaf is stored as hovered"), []()
				{
					TickSlate();
					return HoveredLeafCount(TEXT("true")) == 1;
				})
				// The label is another child of the same box, so the mouse leaves the leaf without leaving the window.
				.Then([this]() { ASSERT_THAT(IsTrue(MoveMouseOver(TEXT("WFTestLabel")), TEXT("The label is stored"))); })
				.Until(TEXT("The leaf is stored as no longer hovered"), []()
				{
					TickSlate();
					return HoveredLeafCount(TEXT("false")) == 1;
				});
		}

		TEST_METHOD(SetTag_ReachesTheStore)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && MatchCount(TEXT("tag([WFTestSlateLeaf])")) == 1; })
				.Then([this]() { Scope.Panel->GetLeaf().SetTag("WFTestLateSlateTag"); })
				.Until(TEXT("The new tag is stored, and the one it replaced is not"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tag([WFTestLateSlateTag])")) == 1 && MatchCount(TEXT("tag([WFTestSlateLeaf])")) == 0;
				});
		}

		TEST_METHOD(TagMetaData_AddedThenRemovedReachesTheStore)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			const TSharedRef<FTagMetaData> LateTag = MakeShared<FTagMetaData>("WFTestLateMetaTag");

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				.Then([this, LateTag]() { Scope.Panel->GetLeaf().AddMetadata(LateTag); })
				.Until(TEXT("The added tag is stored"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tag([WFTestLateMetaTag])")) == 1;
				})
				.Then([this, LateTag]() { Scope.Panel->GetLeaf().RemoveMetaData(LateTag); })
				.Until(TEXT("The removed tag is not"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tag([WFTestLateMetaTag])")) == 0 && LeafCount(TEXT("true")) == 1;
				});
		}

		TEST_METHOD(ToolTipText_SetReplacedAndClearedReachesTheStore)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				.Then([this]() { Scope.Panel->GetLeaf().SetToolTipText(FText::FromString(TEXT("WFTestLateTipA"))); })
				.Until(TEXT("The tooltip is stored"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tooltiptext([WFTestLateTipA])")) == 1;
				})
				.Then([this]() { Scope.Panel->GetLeaf().SetToolTipText(FText::FromString(TEXT("WFTestLateTipB"))); })
				.Until(TEXT("Its new text is stored"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tooltiptext([WFTestLateTipB])")) == 1 && MatchCount(TEXT("tooltiptext([WFTestLateTipA])")) == 0;
				})
				.Then([this]() { Scope.Panel->GetLeaf().SetToolTipText(FText::GetEmpty()); })
				.Until(TEXT("The cleared tooltip is not stored"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tooltiptext([WFTestLateTipB])")) == 0 && LeafCount(TEXT("true")) == 1;
				});
		}

		TEST_METHOD(SetIsChecked_ReachesTheStoreBothWays)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && MatchCount(TEXT("and(tag(WFTestCheckBox), checked(checked))")) == 1; })
				.Then([this]() { Scope.Panel->SetCheckedState(ECheckBoxState::Unchecked); })
				.Until(TEXT("The check box is stored as unchecked"), []()
				{
					TickSlate();
					return MatchCount(TEXT("and(tag(WFTestCheckBox), checked(unchecked))")) == 1;
				})
				.Then([this]() { Scope.Panel->SetCheckedState(ECheckBoxState::Checked); })
				.Until(TEXT("The check box is stored as checked again"), []()
				{
					TickSlate();
					return MatchCount(TEXT("and(tag(WFTestCheckBox), checked(checked))")) == 1;
				});
		}

		TEST_METHOD(IgnoreTag_AppliesWhileTheStoreRuns)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				.Then([this]() { Scope.Panel->SetIgnoredByFinder(true); })
				.Until(TEXT("The ignored panel leaves the store with its content"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tag(WFTestPanel)")) == 0 && MatchCount(TEXT("tag(WFTestLeaf)")) == 0;
				})
				.Then([this]() { Scope.Panel->SetIgnoredByFinder(false); })
				.Until(TEXT("Both come back once it no longer is"), []()
				{
					TickSlate();
					return MatchCount(TEXT("tag(WFTestPanel)")) == 1 && MatchCount(TEXT("tag(WFTestLeaf)")) == 1;
				});
		}

		/**
		 * A loading screen drives Slate from its own thread, and what changes there is not reported.
		 * The leaf disabled that way is read again once the movie player says the loading screen is over.
		 */
		TEST_METHOD(ChangeOnALoadingThread_ReachesTheStoreOnceTheScreenIsOver)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && LeafCount(TEXT("true")) == 1; })
				.Then([this]()
				{
					// Set up as a loading screen sets up its thread, while the game thread waits.
					Async(EAsyncExecution::Thread, [this]()
					{
						const FTaskTagScope TagScope(ETaskTag::ESlateThread);
						const TGuardValue<uint32> LoadingThreadId(GSlateLoadingThreadId, FPlatformTLS::GetCurrentThreadId());
						Scope.Panel->SetLeafEnabled(false);
					}).Wait();

					// Reported, and later than the leaf, so once this is stored the leaf would have been too.
					Scope.Panel->SetCheckedState(ECheckBoxState::Unchecked);
				})
				.Until(TEXT("The check box is stored as unchecked"), []()
				{
					TickSlate();
					return MatchCount(TEXT("and(tag(WFTestCheckBox), checked(unchecked))")) == 1;
				})
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, LeafCount(TEXT("true")), TEXT("The leaf is still stored as enabled")));

					IGameMoviePlayer* MoviePlayer = GetMoviePlayer();
					ASSERT_THAT(IsTrue(MoviePlayer != nullptr, TEXT("The editor has a movie player")));
					CA_ASSUME(MoviePlayer != nullptr);
					MoviePlayer->BroadcastMoviePlaybackFinished();
				})
				.Until(TEXT("The leaf is stored as disabled"), []()
				{
					TickSlate();
					return LeafCount(TEXT("false")) == 1;
				});
		}
	};
}
