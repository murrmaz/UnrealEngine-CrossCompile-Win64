// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "CQTest.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "Math/Vector2D.h"
#include "Misc/Timespan.h"
#include "Shared/WFTestScope.h"
#include "Templates/SharedPointer.h"
#include "Types/ISlateMetaData.h"
#include "WFTags.h"
#include "WFTypes.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/InvalidateWidgetReason.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SWFTestPanel.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/STextBlock.h"

namespace UE::WidgetFinderTests::FlushOrder
{
	inline const TCHAR* FlushOrderWindowTitle = TEXT("WidgetFinderFlushOrderTestWindow");
	inline const TCHAR* FlushBudgetVariableName = TEXT("WidgetFinder.FlushBudgetSeconds");
	inline const TCHAR* FlushBudgetFrameFractionVariableName = TEXT("WidgetFinder.FlushBudgetFrameFraction");

	/** A budget that any row written spends, so a flush stores one row. */
	inline constexpr float OneRowBudgetSeconds = 1.0e-7f;

	/** No budget: a flush reads everything that waits. */
	inline constexpr float UnlimitedBudgetSeconds = 0.f;

	/**
	 * Stored widgets to read again, one flush each at the test's budget.
	 * Few, since a flush is a frame and an unattended editor can take over a second per frame.
	 */
	inline constexpr int32 NumKnownLabels = 10;

	/** A frame made this long is slow next to what reading the labels takes, so its share covers them all. */
	inline constexpr float SlowFrameSeconds = 0.02f;

	/**
	 * What a budgeted flush reads first, what it leaves for the next ones, and what the store must
	 * still get right while widgets wait.
	 */
	TEST_CLASS_WITH_FLAGS(WidgetFinderFlushOrder, "Editor.WidgetFinder.FlushOrder", WidgetFinderTestFlags)
	{
		FTestScope Scope;
		TSharedPtr<SWindow> Window;
		TSharedPtr<SVerticalBox> Box;
		TArray<TSharedPtr<STextBlock>> KnownLabels;
		TSharedPtr<STextBlock> ChangedByRead;
		TSharedPtr<STextBlock> Reader;
		TSharedPtr<STextBlock> MovedLabel;
		TSharedPtr<SBox> Wrapper;
		TSharedPtr<SBox> IgnoredParent;
		TSharedPtr<SWFTestLeaf> LateLeaf;
		TSharedPtr<FTagMetaData> IgnoreTag;
		TSharedPtr<SWindow> ClosedWindow;
		TSharedPtr<SBox> ClosedContent;
		TSharedPtr<SBox> MovedBox;
		TSharedPtr<SBox> IdTaker;
		TSharedPtr<SHorizontalBox> NewParent;
		int32 WaitingAfterFirstRead = 0;
		int32 NumTextChanges = 0;
		float SavedFlushBudget = 0.f;
		float SavedFlushBudgetFrameFraction = 0.f;
		bool bFlushBudgetChanged = false;

		static int32 Count(const TCHAR* Inner)
		{
			return RunQuery(FString::Printf(TEXT("and(windowtitle(%s), %s)"), FlushOrderWindowTitle, Inner)).TotalMatchCount;
		}

		/** Gives flushes BudgetSeconds, or FrameFraction of the last frame's time when that is more. False when a variable is missing. */
		bool SetFlushBudget(float BudgetSeconds, float FrameFraction)
		{
			IConsoleVariable* Budget = IConsoleManager::Get().FindConsoleVariable(FlushBudgetVariableName);
			IConsoleVariable* FrameFractionVariable = IConsoleManager::Get().FindConsoleVariable(FlushBudgetFrameFractionVariableName);
			if (Budget == nullptr || FrameFractionVariable == nullptr)
			{
				return false;
			}

			if (!bFlushBudgetChanged)
			{
				SavedFlushBudget = Budget->GetFloat();
				SavedFlushBudgetFrameFraction = FrameFractionVariable->GetFloat();
			}
			Budget->SetWithCurrentPriority(BudgetSeconds);
			FrameFractionVariable->SetWithCurrentPriority(FrameFraction);
			bFlushBudgetChanged = true;
			return true;
		}

		void SetKnownLabelsText(const TCHAR* Text)
		{
			for (const TSharedPtr<STextBlock>& Label : KnownLabels)
			{
				Label->SetText(FText::FromString(Text));
			}
		}

		/** Queues a step that draws frames until Query finds NumExpected widgets in the window. */
		void UntilCount(const TCHAR* Query, int32 NumExpected)
		{
			TestCommandBuilder.Until(Query, [Query, NumExpected]()
			{
				TickSlate();
				return Count(Query) == NumExpected;
			}, FTimespan::FromSeconds(10.0));
		}

		/** Queues the steps that store MovedLabel, then move it into Wrapper, which is in no window and never paints. */
		void StoreLabelThenMoveItIntoWrapper()
		{
			UntilCount(TEXT("text(WFKnownBefore)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				MovedLabel = SNew(STextBlock).Text(FText::FromString(TEXT("WFMovedLabel")));
				Box->AddSlot().AutoHeight()[MovedLabel.ToSharedRef()];
			});
			UntilCount(TEXT("text(WFMovedLabel)"), 1);
			TestCommandBuilder.Then([this]()
			{
				Box->RemoveSlot(MovedLabel.ToSharedRef());
				Wrapper = SNew(SBox);
				Wrapper->SetContent(MovedLabel.ToSharedRef());

				// Read in the same flush as the two child orders, so once these are stored the move was read.
				SetKnownLabelsText(TEXT("WFKnownMoved"));
			});
			UntilCount(TEXT("text(WFKnownMoved)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				// Not scoped to the window, which the label has left.
				ASSERT_THAT(AreEqual(1, RunQuery(TEXT("text(WFMovedLabel)")).TotalMatchCount, TEXT("Out of its window the label keeps its row")));
			});
		}

		/** Makes LateLeaf, tagged WFLateLeaf, which never invalidates by itself once shown, and the IgnoreTag each test gives it or its parent. */
		void MakeLateLeaf(EVisibility Visibility)
		{
			LateLeaf = SNew(SWFTestLeaf).Visibility(Visibility);
			LateLeaf->AddMetadata(MakeShared<FTagMetaData>("WFLateLeaf"));
			IgnoreTag = MakeShared<FTagMetaData>(UE::WidgetFinder::IgnoreWidgetTreeTag);
		}

		BEFORE_EACH()
		{
			Scope.Setup();

			Box = SNew(SVerticalBox);
			KnownLabels.Reserve(NumKnownLabels);
			for (int32 Index = 0; Index < NumKnownLabels; ++Index)
			{
				TSharedRef<STextBlock> Label = SNew(STextBlock).Text(FText::FromString(TEXT("WFKnownBefore")));
				Box->AddSlot().AutoHeight()[Label];
				KnownLabels.Add(Label);
			}
			Window = SNew(SWindow)
				.Title(FText::FromString(FlushOrderWindowTitle))
				.ClientSize(FVector2f(300.f, 400.f))
				[
					Box.ToSharedRef()
				];
			FSlateApplication::Get().AddWindow(Window.ToSharedRef());
			TickSlate();
		}

		AFTER_EACH()
		{
			if (bFlushBudgetChanged)
			{
				IConsoleManager::Get().FindConsoleVariable(FlushBudgetVariableName)->SetWithCurrentPriority(SavedFlushBudget);
				IConsoleManager::Get().FindConsoleVariable(FlushBudgetFrameFractionVariableName)->SetWithCurrentPriority(SavedFlushBudgetFrameFraction);
				bFlushBudgetChanged = false;
			}
			KnownLabels.Reset();
			ChangedByRead.Reset();
			Reader.Reset();
			IgnoredParent.Reset();
			LateLeaf.Reset();
			IgnoreTag.Reset();
			ClosedContent.Reset();
			MovedBox.Reset();
			IdTaker.Reset();
			NewParent.Reset();
			if (ClosedWindow.IsValid())
			{
				ClosedWindow->RequestDestroyWindow();
				ClosedWindow.Reset();
			}
			Wrapper.Reset();
			MovedLabel.Reset();
			Box.Reset();
			if (Window.IsValid())
			{
				Window->RequestDestroyWindow();
				Window.Reset();
			}
			Scope.TearDown();
		}

		/**
		 * The known labels are invalidated first and the new one is seen when it paints, as in any frame.
		 * With a budget of one row per flush, the new label must not wait for the known ones.
		 */
		TEST_METHOD(NewWidgetBehindInvalidatedKnownOnes_IsStoredFirst)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(SetFlushBudget(OneRowBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));

					SetKnownLabelsText(TEXT("WFKnownAfter"));
					Box->AddSlot().AutoHeight()
					[
						SNew(STextBlock).Text(FText::FromString(TEXT("WFNewcomer")))
					];
				})
				// Also ends once every known label was read again, so a new label stored last fails the check below,
				// not this wait.
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFNewcomer)")) == 1 || Count(TEXT("text(WFKnownBefore)")) == 0;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					const int32 StillWaiting = Count(TEXT("text(WFKnownBefore)"));
					ASSERT_THAT(AreEqual(1, Count(TEXT("text(WFNewcomer)")), TEXT("The new label is stored")));
					ASSERT_THAT(IsTrue(StillWaiting > NumKnownLabels / 2,
						*FString::Printf(TEXT("Most known labels still wait to be read again once the new one is stored (%d of %d)"), StillWaiting, NumKnownLabels)));
				});
		}

		/**
		 * The labels change again while flushes are still working through their first change, some read
		 * already and some not. Each one must end up with its last text, read or not when it changed again.
		 */
		TEST_METHOD(WidgetsChangedAgainWhileStillPending_EndUpWithTheirLastState)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(SetFlushBudget(OneRowBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));
					SetKnownLabelsText(TEXT("WFKnownAfter"));
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownAfter)")) > 0;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					const int32 StillWaiting = Count(TEXT("text(WFKnownBefore)"));
					ASSERT_THAT(IsTrue(StillWaiting > 0,
						*FString::Printf(TEXT("Some labels still wait for their first change to be read (%d of %d)"), StillWaiting, NumKnownLabels)));
					SetKnownLabelsText(TEXT("WFKnownLast"));
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownLast)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(NumKnownLabels, Count(TEXT("text(WFKnownLast)")), TEXT("Every label is stored with its last text")));
					ASSERT_THAT(AreEqual(0, Count(TEXT("text(WFKnownBefore)")) + Count(TEXT("text(WFKnownAfter)")), TEXT("No label is left with an earlier text")));
				});
		}

		/**
		 * Reading a widget can change another one, here through a tooltip text, which is evaluated when it is read.
		 * The label hidden that way was read just before by the same flush, and must be read again.
		 * Hidden and not given another text: a text block reports a new text again when it is next laid out, and
		 * that second report would make up for a first one that was lost.
		 */
		TEST_METHOD(WidgetChangedByTheReadOfAnother_IsReadAgain)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			// Off until both labels are stored: a tooltip text is also evaluated once when it is bound.
			const TSharedRef<bool> bReadChangesLabel = MakeShared<bool>(false);

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this, bReadChangesLabel]()
				{
					ChangedByRead = SNew(STextBlock).Text(FText::FromString(TEXT("WFChangedByRead")));
					Reader = SNew(STextBlock)
						.Text(FText::FromString(TEXT("WFReader")))
						.ToolTipText_Lambda([WeakChanged = ChangedByRead.ToWeakPtr(), bReadChangesLabel]()
						{
							const TSharedPtr<STextBlock> Changed = WeakChanged.Pin();
							if (!*bReadChangesLabel || !Changed.IsValid())
							{
								return FText::FromString(TEXT("WFReaderTip"));
							}
							Changed->SetVisibility(EVisibility::Hidden);
							return FText::FromString(TEXT("WFReaderTipRead"));
						});
					Box->AddSlot().AutoHeight()[ChangedByRead.ToSharedRef()];
					Box->AddSlot().AutoHeight()[Reader.ToSharedRef()];
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("and(text(WFChangedByRead), visible(true))")) == 1 && Count(TEXT("tooltiptext(WFReaderTip)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this, bReadChangesLabel]()
				{
					// Reported in the order they are read in and with no budget, so one flush reads the label, then
					// the reader that hides it. Read by two flushes, the label would be read again whatever the cache does.
					ASSERT_THAT(IsTrue(SetFlushBudget(UnlimitedBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));
					*bReadChangesLabel = true;
					ChangedByRead->Invalidate(EInvalidateWidgetReason::Paint);
					Reader->Invalidate(EInvalidateWidgetReason::Paint);
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("tooltiptext(WFReaderTipRead)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					// Queued behind the label when its report was heard, so once these are stored its turn has passed.
					SetKnownLabelsText(TEXT("WFKnownAfter"));
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownAfter)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, Count(TEXT("and(text(WFChangedByRead), visible(false))")), TEXT("The label is stored as hidden, as the reader's read left it")));
				});
		}

		/**
		 * A stored label goes into a wrapper that never painted, then the wrapper into a subtree the finder
		 * ignores, in no window. Nothing reports the label itself, so its row only goes when the ignored
		 * parent's child order has the wrapper read, never painted as it is.
		 */
		TEST_METHOD(StoredWidgetMovedIntoIgnoredSubtree_LosesItsRow)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			StoreLabelThenMoveItIntoWrapper();
			TestCommandBuilder
				.Then([this]()
				{
					IgnoredParent = SNew(SBox);
					IgnoredParent->AddMetadata(MakeShared<FTagMetaData>(UE::WidgetFinder::IgnoreWidgetTreeTag));
					IgnoredParent->SetContent(Wrapper.ToSharedRef());

					// Queued behind that child order as well.
					SetKnownLabelsText(TEXT("WFKnownAfter"));
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownAfter)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(0, RunQuery(TEXT("text(WFMovedLabel)")).TotalMatchCount, TEXT("Under the ignored parent the label has no row")));
				});
		}

		/**
		 * The wrapper never painted, so it has no row, but the stored label's path names its tag, and the ignore
		 * tag leaves the label out. Nothing reports the label itself.
		 */
		TEST_METHOD(TagsOfAParentThatNeverPainted_ReachItsStoredContent)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			StoreLabelThenMoveItIntoWrapper();
			TestCommandBuilder
				.Then([this]() { Wrapper->AddMetadata(MakeShared<FTagMetaData>("WFWrapperTag")); })
				.Until(TEXT("The label's path names the wrapper's tag"), []()
				{
					TickSlate();
					const FWidgetFinderQueryResponse Label = RunQueryWithFields(TEXT("text(WFMovedLabel)"), { FName("path") });
					return Label.TotalMatchCount == 1 && FieldString(Label.Results[0], TEXT("path")).Contains(TEXT("WFWrapperTag"));
				}, FTimespan::FromSeconds(10.0))
				.Then([this]() { Wrapper->AddMetadata(MakeShared<FTagMetaData>(UE::WidgetFinder::IgnoreWidgetTreeTag)); })
				.Until(TEXT("Under an ignored wrapper the label has no row"), []()
				{
					TickSlate();
					return RunQuery(TEXT("text(WFMovedLabel)")).TotalMatchCount == 0;
				}, FTimespan::FromSeconds(10.0));
		}

		/** Ignored with its parent before it ever painted, a leaf is stored once it paints if it no longer is by then. */
		TEST_METHOD(WidgetNoLongerIgnoredBeforeItPaints_IsStoredOnceItDoes)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilCount(TEXT("text(WFKnownBefore)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				MakeLateLeaf(EVisibility::Collapsed);
				Box->AddSlot().AutoHeight()[LateLeaf.ToSharedRef()];
				Box->AddMetadata(IgnoreTag.ToSharedRef());
			});
			UntilCount(TEXT("text(WFKnownBefore)"), 0);
			TestCommandBuilder.Then([this]() { Box->RemoveMetaData(IgnoreTag.ToSharedRef()); });
			UntilCount(TEXT("text(WFKnownBefore)"), NumKnownLabels);
			TestCommandBuilder.Then([this]() { LateLeaf->SetVisibility(EVisibility::Visible); });
			UntilCount(TEXT("tag(WFLateLeaf)"), 1);
		}

		/** The same when the ignore tag is on the leaf itself. */
		TEST_METHOD(OwnIgnoreTagRemovedBeforeItPaints_WidgetIsStoredOnceItDoes)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilCount(TEXT("text(WFKnownBefore)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				MakeLateLeaf(EVisibility::Collapsed);
				LateLeaf->AddMetadata(IgnoreTag.ToSharedRef());
				Box->AddSlot().AutoHeight()[LateLeaf.ToSharedRef()];

				// Read in the same flush as the leaf, here and below, so once these are stored it was read.
				SetKnownLabelsText(TEXT("WFKnownIgnored"));
			});
			UntilCount(TEXT("text(WFKnownIgnored)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				LateLeaf->RemoveMetaData(IgnoreTag.ToSharedRef());
				SetKnownLabelsText(TEXT("WFKnownAfter"));
			});
			UntilCount(TEXT("text(WFKnownAfter)"), NumKnownLabels);
			TestCommandBuilder.Then([this]() { LateLeaf->SetVisibility(EVisibility::Visible); });
			UntilCount(TEXT("tag(WFLateLeaf)"), 1);
		}

		/** The same for a leaf that painted, when its parent stops being ignored while it is in no window. */
		TEST_METHOD(WidgetNoLongerIgnoredOutOfAWindow_IsStoredOnceShown)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilCount(TEXT("text(WFKnownBefore)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				MakeLateLeaf(EVisibility::Visible);
				MovedBox = SNew(SBox)[LateLeaf.ToSharedRef()];
				Box->AddSlot().AutoHeight()[MovedBox.ToSharedRef()];
			});
			UntilCount(TEXT("tag(WFLateLeaf)"), 1);
			TestCommandBuilder.Then([this]() { MovedBox->AddMetadata(IgnoreTag.ToSharedRef()); });
			UntilCount(TEXT("tag(WFLateLeaf)"), 0);
			TestCommandBuilder.Then([this]()
			{
				Box->RemoveSlot(MovedBox.ToSharedRef());
				MovedBox->RemoveMetaData(IgnoreTag.ToSharedRef());

				// Read in the same flush as the removed tag, so once these are stored it was read.
				SetKnownLabelsText(TEXT("WFKnownAfter"));
			});
			UntilCount(TEXT("text(WFKnownAfter)"), NumKnownLabels);
			TestCommandBuilder.Then([this]() { Box->AddSlot().AutoHeight()[MovedBox.ToSharedRef()]; });
			UntilCount(TEXT("tag(WFLateLeaf)"), 1);
		}

		/** The same for a leaf whose parent never painted either. The tag is reported for that parent, and nothing for the leaf. */
		TEST_METHOD(WidgetNoLongerIgnoredUnderAParentThatNeverPainted_IsStoredOnceShown)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilCount(TEXT("text(WFKnownBefore)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				MakeLateLeaf(EVisibility::Visible);
				MovedBox = SNew(SBox)[LateLeaf.ToSharedRef()];
				MovedBox->AddMetadata(IgnoreTag.ToSharedRef());

				// Read in the same flush as the tag, here and below, so once these are stored it was read.
				SetKnownLabelsText(TEXT("WFKnownIgnored"));
			});
			UntilCount(TEXT("text(WFKnownIgnored)"), NumKnownLabels);
			TestCommandBuilder.Then([this]()
			{
				MovedBox->RemoveMetaData(IgnoreTag.ToSharedRef());
				SetKnownLabelsText(TEXT("WFKnownAfter"));
			});
			UntilCount(TEXT("text(WFKnownAfter)"), NumKnownLabels);
			TestCommandBuilder.Then([this]() { Box->AddSlot().AutoHeight()[MovedBox.ToSharedRef()]; });
			UntilCount(TEXT("tag(WFLateLeaf)"), 1);
		}

		/**
		 * After a slow frame a flush may spend a share of that frame's time instead of its fixed budget.
		 * With every frame made slow, the flush that reads one label reads most of them, where the fixed budget
		 * alone reads one.
		 */
		TEST_METHOD(FlushAfterSlowFrame_ReadsMoreThanItsFixedBudget)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(SetFlushBudget(OneRowBudgetSeconds, 1.f), TEXT("The flush budget variables exist")));
					SetKnownLabelsText(TEXT("WFKnownAfter"));
				})
				// Counted here and not in the next step, which runs a frame later, so after one more flush.
				.Until([this]()
				{
					FPlatformProcess::Sleep(SlowFrameSeconds);
					TickSlate();
					WaitingAfterFirstRead = Count(TEXT("text(WFKnownBefore)"));
					return Count(TEXT("text(WFKnownAfter)")) > 0;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(WaitingAfterFirstRead < NumKnownLabels / 2,
						*FString::Printf(TEXT("The flush that read one label read most of them (%d of %d still wait)"), WaitingAfterFirstRead, NumKnownLabels)));
				});
		}

		/**
		 * A window closes while its content stays alive, and every flush spends its budget on a changing label.
		 * Only the reconcile sweep notices the closed content, so it must run after such flushes too.
		 */
		TEST_METHOD(WindowClosedWhileEveryFlushIsCutShort_LeavesItsContentDetached)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Do([this]()
				{
					ClosedContent = SNew(SBox)
						[
							SNew(STextBlock).Text(FText::FromString(TEXT("WFClosedLabel")))
						];
					ClosedWindow = SNew(SWindow)
						.Title(FText::FromString(FlushOrderWindowTitle))
						.ClientSize(FVector2f(200.f, 100.f))
						[
							ClosedContent.ToSharedRef()
						];
					FSlateApplication::Get().AddWindow(ClosedWindow.ToSharedRef());
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels && Count(TEXT("and(text(WFClosedLabel), detached(false))")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(SetFlushBudget(OneRowBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));

					// Before the close, so no flush with budget to spare comes between the two.
					KnownLabels[0]->SetText(FText::AsNumber(++NumTextChanges));
					ClosedWindow->RequestDestroyWindow();
					ClosedWindow.Reset();
				})
				.Until([this]()
				{
					// One label is enough: the flush that reads it is cut short.
					KnownLabels[0]->SetText(FText::AsNumber(++NumTextChanges));
					TickSlate();
					return RunQuery(TEXT("and(text(WFClosedLabel), detached(true))")).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					// Not scoped to the window, which the label has left.
					ASSERT_THAT(AreEqual(0, RunQuery(TEXT("and(text(WFClosedLabel), detached(false))")).TotalMatchCount, TEXT("No row says the closed label is still attached")));
				});
		}

		/**
		 * A box dies that still named the vertical box as its parent without being in it, and what it held stays alive.
		 * Nothing reports that, so only the reconcile cadence finds it, and it must run after flushes cut short too.
		 */
		TEST_METHOD(ParentLostUnreportedWhileEveryFlushIsCutShort_LeavesItsContentDetached)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Do([this]()
				{
					ClosedContent = SNew(SBox)
						[
							SNew(STextBlock).Text(FText::FromString(TEXT("WFClosedLabel")))
						];
					Wrapper = SNew(SBox)[ClosedContent.ToSharedRef()];
					MovedLabel = SNew(STextBlock).Text(FText::FromString(TEXT("WFMovedLabel")));
					Box->AddSlot().AutoHeight()[Wrapper.ToSharedRef()];
					Box->AddSlot().AutoHeight()[MovedLabel.ToSharedRef()];
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels
						&& Count(TEXT("and(text(WFClosedLabel), detached(false))")) == 1
						&& Count(TEXT("text(WFMovedLabel)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(SetFlushBudget(OneRowBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));

					// Out of the child list, which is reported, and still under the window for who asks for its parent.
					Box->RemoveSlot(Wrapper.ToSharedRef());
					Wrapper->AssignParentWidget(Box);
					Box->RemoveSlot(MovedLabel.ToSharedRef());
				})
				.Until([]()
				{
					// Once the label is found, so was everything reported so far.
					TickSlate();
					return RunQuery(TEXT("and(text(WFMovedLabel), detached(true))")).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, RunQuery(TEXT("and(text(WFClosedLabel), detached(false))")).TotalMatchCount, TEXT("Its content is still stored as attached")));
					KnownLabels[0]->SetText(FText::AsNumber(++NumTextChanges));
					Wrapper.Reset();
				})
				.Until([this]()
				{
					// One label is enough: the flush that reads it is cut short.
					KnownLabels[0]->SetText(FText::AsNumber(++NumTextChanges));
					TickSlate();
					return RunQuery(TEXT("and(text(WFClosedLabel), detached(true))")).TotalMatchCount == 1;
				}, FTimespan::FromSeconds(60.0));
		}

		/**
		 * A stored box moves to another parent and waits behind the labels. Meanwhile another box takes its old
		 * id, then dies. The moved box must still be read as moved, or its image keeps the old parent.
		 * An image, since a text block reports itself when laid out again.
		 */
		TEST_METHOD(OldIdTakenAndFreedWhileMovedWidgetWaits_ChildrenFollowTheMove)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.Do([this]()
				{
					// Sized, since an empty image would not paint and so have no row.
					MovedBox = SNew(SBox)
						.WidthOverride(16.f)
						.HeightOverride(16.f)
						[
							SNew(SImage).AddMetaData<FTagMetaData>(TEXT("WFMovedChild"))
						];
					NewParent = SNew(SHorizontalBox).AddMetaData<FTagMetaData>(TEXT("WFNewParent"))
						+ SHorizontalBox::Slot().AutoWidth()
						[
							SNew(STextBlock).Text(FText::FromString(TEXT("WFNewSibling")))
						];
					Box->AddSlot().AutoHeight()[MovedBox.ToSharedRef()];
					Box->AddSlot().AutoHeight()[NewParent.ToSharedRef()];
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownBefore)")) == NumKnownLabels
						&& Count(TEXT("and(tag(WFMovedChild), not(under(tag(WFNewParent))))")) == 1
						&& Count(TEXT("text(WFNewSibling)")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(SetFlushBudget(OneRowBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));

					// First, so the moved box waits behind them.
					SetKnownLabelsText(TEXT("WFKnownAfter"));
					Box->RemoveSlot(MovedBox.ToSharedRef());
					NewParent->AddSlot().AutoWidth()[MovedBox.ToSharedRef()];

					// The only box left under the same parent, so it gets the id the moved one had.
					IdTaker = SNew(SBox)
						[
							SNew(STextBlock).Text(FText::FromString(TEXT("WFIdTaker")))
						];
					Box->AddSlot().AutoHeight()[IdTaker.ToSharedRef()];
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFIdTaker)")) == 1;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					Box->RemoveSlot(IdTaker.ToSharedRef());
					IdTaker.Reset();
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFIdTaker)")) == 0;
				}, FTimespan::FromSeconds(60.0))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(Count(TEXT("text(WFKnownBefore)")) > 0, TEXT("The moved box still waits behind a label once its old id is free")));
					ASSERT_THAT(IsTrue(SetFlushBudget(UnlimitedBudgetSeconds, 0.f), TEXT("The flush budget variables exist")));
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("text(WFKnownAfter)")) == NumKnownLabels;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, Count(TEXT("and(tag(WFMovedChild), under(tag(WFNewParent)))")), TEXT("The moved image is stored under its new parent")));
				});
		}
	};
}
