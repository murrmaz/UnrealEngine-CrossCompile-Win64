// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Set.h"
#include "CQTest.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "GenericPlatform/GenericApplication.h"
#include "HAL/PlatformTime.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "Internationalization/Text.h"
#include "Layout/Visibility.h"
#include "Misc/Attribute.h"
#include "Misc/Optional.h"
#include "Misc/Paths.h"
#include "Shared/WFTestScope.h"
#include "Styling/SlateBrush.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "WFCoreRecord.h"
#include "WFSubsystem.h"
#include "Widgets/SWFTestPanel.h"

namespace UE::WidgetFinderTests::Query
{
	namespace Field = UE::WidgetFinder::Field;
	namespace Meta = UE::WidgetFinder::Meta;

	TEST_CLASS_WITH_FLAGS(WidgetFinderQuery, "Editor.WidgetFinder.Query", WidgetFinderTestFlags)
	{
		FTestScope Scope;

		/** What Field_TypedTextBecomesTheBoundOne binds the editable box's text to. */
		FString BoundValue;

		/** Keeps the user of Field_TextTypedByAVirtualUser registered. */
		TSharedPtr<FSlateVirtualUserHandle> VirtualUser;

		BEFORE_EACH() { Scope.Setup(); }
		AFTER_EACH()
		{
			VirtualUser.Reset();
			Scope.TearDown();
		}

		/** Many cache flushes' worth, they run on a 0.4s ticker, so only a change that never lands reaches it. */
		static constexpr double SettleTimeoutSeconds = 5.0;

		/**
		 * Polls Condition while ticking Slate, since an idle editor never repaints the change into the store.
		 * Gives up at the deadline instead of failing the step, so the next step's asserts report what the store
		 * does hold rather than only that it timed out.
		 */
		static TFunction<bool()> SettledOrTimedOut(TFunction<bool()> Condition)
		{
			return [Condition = MoveTemp(Condition), Deadline = TOptional<double>()]() mutable
			{
				const double Now = FPlatformTime::Seconds();
				if (!Deadline.IsSet())
				{
					Deadline = Now + SettleTimeoutSeconds;
				}

				TickSlate();
				return Condition() || Now >= Deadline.GetValue();
			};
		}

		/** Narrows Term to one tagged widget, so nothing else in the window can satisfy it. */
		static int32 TaggedCount(const TCHAR* Tag, const TCHAR* Term)
		{
			return RunQuery(Scoped(*FString::Printf(TEXT("and(tag(%s), %s)"), Tag, Term))).TotalMatchCount;
		}

		static int32 ScopedCount(const TCHAR* Term)
		{
			return RunQuery(Scoped(Term)).TotalMatchCount;
		}

		/** The one match for Tag, unset when the query finds none or several. */
		static TOptional<FWidgetFinderQueryMatch> MatchOfTag(const TCHAR* Tag)
		{
			const FWidgetFinderQueryResponse Response =
				RunQuery(Scoped(*FString::Printf(TEXT("tag(%s)"), Tag)));
			if (Response.Results.Num() != 1)
			{
				return {};
			}
			return Response.Results[0];
		}

		/**
		 * A left click at the centre of the rect the match reports, routed through Slate's hit testing as a real mouse
		 * is, so the test drives the widget where the finder says it is.
		 */
		static void ClickAt(const FWidgetFinderQueryMatch& Match)
		{
			FSlateApplication& Slate = FSlateApplication::Get();
			const FVector2f Center(
				FieldFloat(Match, TEXT("x")) + FieldFloat(Match, TEXT("abswidth")) * 0.5f,
				FieldFloat(Match, TEXT("y")) + FieldFloat(Match, TEXT("absheight")) * 0.5f);

			const FPointerEvent Down(FSlateApplication::CursorUserIndex, FSlateApplication::CursorPointerIndex,
				Center, Center, TSet<FKey>({ EKeys::LeftMouseButton }), EKeys::LeftMouseButton, 0.0f, FModifierKeysState());
			Slate.ProcessMouseButtonDownEvent(nullptr, Down);

			const FPointerEvent Up(FSlateApplication::CursorUserIndex, FSlateApplication::CursorPointerIndex,
				Center, Center, TSet<FKey>(), EKeys::LeftMouseButton, 0.0f, FModifierKeysState());
			Slate.ProcessMouseButtonUpEvent(Up);
		}

		/** Presses and releases Key for the keyboard user, as a keyboard would, so it reaches the focused widget. */
		static void PressKey(const FKey& Key, const FModifierKeysState& Modifiers = FModifierKeysState())
		{
			FSlateApplication& Slate = FSlateApplication::Get();
			Slate.ProcessKeyDownEvent(FKeyEvent(Key, Modifiers, FSlateApplication::CursorUserIndex, false, 0, 0));
			Slate.ProcessKeyUpEvent(FKeyEvent(Key, Modifiers, FSlateApplication::CursorUserIndex, false, 0, 0));
		}

		/** Types Text into the widget the user has focused, one character event at a time as a keyboard sends it. */
		static void TypeText(const FString& Text, int32 UserIndex = FSlateApplication::CursorUserIndex)
		{
			for (const TCHAR Character : Text)
			{
				FSlateApplication::Get().ProcessKeyCharEvent(
					FCharacterEvent(Character, FModifierKeysState(), UserIndex, false));
			}
		}

		/**
		 * SEditableTextBox hands keyboard focus to the SEditableText it wraps, so the focused widget is a
		 * descendant of the tagged one.
		 */
		static int32 FocusedInEditableCount()
		{
			return ScopedCount(TEXT("and(focused(true), or(tag(WFTestEditable), under(tag(WFTestEditable))))"));
		}

		/** The editable box and the text inside it, counted when both of their text values are a mask of Length characters. */
		static int32 MaskedInEditableCount(int32 Length)
		{
			const FString Mask = FString::ChrN(Length, TEXT('\u2022'));
			return ScopedCount(*FString::Printf(
				TEXT("and(or(tag(WFTestEditable), and(type(SEditableText), under(tag(WFTestEditable)))), displaytext(%s), sourcetext(%s))"), *Mask, *Mask));
		}

		// -- Fields ------------------------------------------------------

		TEST_METHOD(Field_Tag)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestButton)")),
						{ Field::Path, Field::StableId });
					ASSERT_THAT(IsTrue(Response.bSuccess, TEXT("Query ran")));
					ASSERT_THAT(AreEqual(1, Response.TotalMatchCount, TEXT("Exactly the tagged button matched")));

					const FWidgetFinderQueryMatch& Match = Response.Results[0];
					ASSERT_THAT(IsTrue(!Match.Ref.IsNone(), TEXT("A ref was minted for the action tools")));
					ASSERT_THAT(IsTrue(!FieldString(Match, TEXT("path")).IsEmpty(), TEXT("Selector path is filled")));
					ASSERT_THAT(IsTrue(!FieldString(Match, TEXT("stableid")).IsEmpty(), TEXT("Stable id is filled")));
				});
		}

		/** The .Tag() argument is matched like FTagMetaData, alone or next to it, and stays out of the selector path. */
		TEST_METHOD(Field_TagSetWithSlateArgument)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored() && ScopedCount(TEXT("tag(WFTestLeaf)")) == 1; })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestSlateBox)")),
						{ Field::Path });
					ASSERT_THAT(IsTrue(Response.bSuccess, TEXT("Query ran")));
					ASSERT_THAT(AreEqual(1, Response.TotalMatchCount, TEXT("The box with only a .Tag() matched")));
					const FString Path = FieldString(Response.Results[0], TEXT("path"));
					ASSERT_THAT(IsTrue(Path.Contains(TEXT("SBox")), TEXT("Its path is returned")));
					ASSERT_THAT(IsTrue(!Path.Contains(TEXT("WFTestSlateBox")),
						TEXT("Its path, so its id, does not depend on that tag")));

					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestLeaf"), TEXT("tag(WFTestSlateLeaf)")),
						TEXT("The leaf matched by either of its tags")));

#if WITH_CASE_PRESERVING_NAME
					ASSERT_THAT(AreEqual(1, ScopedCount(TEXT("tag([WFTestSpinBox])")), TEXT("The FTagMetaData spelling is kept")));
					ASSERT_THAT(AreEqual(1, ScopedCount(TEXT("tag([WFTESTSPINBOX])")), TEXT("The .Tag() spelling is kept")));
#endif
				});
		}

		TEST_METHOD(Field_Type)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("type(SButton)")),
						TEXT("The tagged button is an SButton")));
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestButton"), TEXT("type(SButtonRow)")),
						TEXT("Type matching is exact, not a prefix")));
				});
		}

		TEST_METHOD(Field_TooltipText)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, ScopedCount(TEXT("tooltiptext(WFTestTooltipText)")),
						TEXT("One widget carries the tooltip")));
					ASSERT_THAT(AreEqual(1,
						TaggedCount(TEXT("WFTestButton"), TEXT("tooltiptext(WFTestTooltipText)")),
						TEXT("And it is the button")));
				});
		}

		TEST_METHOD(Field_Text)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestLabel"), TEXT("text(WFTestLabelText)")),
						TEXT("The label's text is stored")));
					ASSERT_THAT(AreEqual(1,
						TaggedCount(TEXT("WFTestEditable"), TEXT("text(WFTestEditableText)")),
						TEXT("The editable box's text is stored")));
				});
		}

		/** Typing in a bound box invalidates nothing, so the focus change has to be stored before typing for this to test the refresh. */
		TEST_METHOD(Field_TextTypedInABoundBox)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					Scope.Panel->SetEditableText(TAttribute<FText>::CreateLambda([]() { return FText::FromString(TEXT("WFTestBoundText")); }));
					Scope.Panel->FocusEditableText();
				})
				.Until(TEXT("The bound text and the focus are stored"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext(WFTestBoundText)")) == 1 && FocusedInEditableCount() == 1;
				})
				.Then([this]()
				{
					TypeText(TEXT("Typed"));
				})
				.Until(TEXT("The typed text is stored on the box and on the text inside it"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext(*Typed*)")) == 1
						&& ScopedCount(TEXT("and(type(SEditableText), under(tag(WFTestEditable)), displaytext(*Typed*))")) == 1;
				})
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext(*WFTestBoundText*)")),
						TEXT("The displayed text still has the bound one, which was typed into")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestEditable"), TEXT("sourcetext([WFTestBoundText])")),
						TEXT("The source text is still the bound one")));
					ASSERT_THAT(AreEqual(FString(TEXT("WFTestBoundText")), Scope.Panel->GetEditableText().ToString(),
						TEXT("Reading the typed text leaves the bound one as it was")));

					FSlateApplication::Get().ClearKeyboardFocus();
				})
				.Until(TEXT("The bound text is stored again once the box drops the typed one"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext(WFTestBoundText)")) == 1
						&& ScopedCount(TEXT("and(type(SEditableText), under(tag(WFTestEditable)), displaytext(WFTestBoundText))")) == 1;
				});
		}

		/** A second player's user, or the one a widget in the world gets its input from, has a focus of its own. */
		TEST_METHOD(Field_TextTypedByAVirtualUser)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					FSlateApplication::Get().ClearKeyboardFocus();
					VirtualUser = FSlateApplication::Get().FindOrCreateVirtualUser(6);
					Scope.Panel->SetEditableText(TAttribute<FText>::CreateLambda([]() { return FText::FromString(TEXT("WFTestBoundText")); }));
					Scope.Panel->FocusEditableText(VirtualUser->GetUserIndex());
				})
				.Until(TEXT("The bound text and the focus are stored"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext(WFTestBoundText)")) == 1 && FocusedInEditableCount() == 1;
				})
				.Then([this]()
				{
					TypeText(TEXT("Typed"), VirtualUser->GetUserIndex());
				})
				.Until(TEXT("The typed text is stored on the box and on the text inside it"), []()
				{
					TickSlate();
					return ScopedCount(TEXT("and(displaytext(*Typed*), or(tag(WFTestEditable), under(tag(WFTestEditable))))")) == 2;
				});
		}

		/** Committing the typed text while the box keeps focus changes the bound text and not the shown one, and invalidates only the text inside the box. */
		TEST_METHOD(Field_TypedTextBecomesTheBoundOne)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					Scope.Panel->SetEditableText(TAttribute<FText>::CreateLambda([this]() { return FText::FromString(BoundValue); }));
					Scope.Panel->FocusEditableText();
				})
				.Until(TEXT("The empty bound text and the focus are stored"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext()")) == 1 && FocusedInEditableCount() == 1;
				})
				.Then([]()
				{
					TypeText(TEXT("Typed"));
				})
				.Until(TEXT("The typed text is stored"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("displaytext(Typed)")) == 1;
				})
				.Then([this]()
				{
					BoundValue = TEXT("Typed");
				})
				.Until(TEXT("The box's source text is the new bound one while it keeps focus"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestEditable"), TEXT("sourcetext(Typed)")) == 1 && FocusedInEditableCount() == 1;
				});
		}

		/**
		 * The mask follows the typed length, and neither the typed nor the bound password is stored on the box or the text inside it.
		 * Both follow password mode being turned off and on again while the box keeps focus.
		 */
		TEST_METHOD(Field_PasswordTypedInABoundBox)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					Scope.Panel->SetEditableIsPassword(true);
					Scope.Panel->SetEditableText(TAttribute<FText>::CreateLambda([]() { return FText::FromString(TEXT("Bound")); }));
					Scope.Panel->FocusEditableText();
				})
				.Until(TEXT("The masked bound password and the focus are stored"), []()
				{
					TickSlate();
					return MaskedInEditableCount(5) == 2 && FocusedInEditableCount() == 1;
				})
				.Then([]()
				{
					TypeText(TEXT("Typed"));
				})
				.Until(TEXT("The mask has grown by the typed length on the box and on the text inside it"), []()
				{
					TickSlate();
					return MaskedInEditableCount(10) == 2;
				})
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(0, ScopedCount(TEXT("or(text(*Typed*), text(*Bound*))")),
						TEXT("No widget stores the typed or the bound password")));

					Scope.Panel->SetEditableIsPassword(false);
				})
				.Until(TEXT("Both store the readable text once it is shown, which the query above then finds"), []()
				{
					TickSlate();
					return ScopedCount(TEXT("or(text(*Typed*), text(*Bound*))")) == 2;
				})
				.Then([this]()
				{
					Scope.Panel->SetEditableIsPassword(true);
				})
				.Until(TEXT("Both are masked again while the box keeps focus"), []()
				{
					TickSlate();
					return MaskedInEditableCount(10) == 2 && FocusedInEditableCount() == 1;
				});
		}

		TEST_METHOD(Field_TextTypedInABoundMultiLineBox)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					Scope.Panel->SetMultiLineEditableText(TAttribute<FText>::CreateLambda([]() { return FText::FromString(TEXT("WFTestLineOne\n<NormalText>WFTestLineTwo</>")); }));
					Scope.Panel->FocusMultiLineEditableText();
				})
				.Until(TEXT("Both bound lines and the focus are stored"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestMultiLineEditable"), TEXT("displaytext(WFTestLineOne*WFTestLineTwo)")) == 1
						&& ScopedCount(TEXT("and(focused(true), under(tag(WFTestMultiLineEditable)))")) == 1;
				})
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestMultiLineEditable)")), { Meta::DisplayText, Meta::SourceText });
					ASSERT_THAT(AreEqual(1, Response.Results.Num(), TEXT("The multi-line box is found")));
					ASSERT_THAT(AreEqual(FString(TEXT("WFTestLineOne\nWFTestLineTwo")), FieldString(Response.Results[0], TEXT("displaytext")),
						TEXT("The displayed text keeps the line ending of the bound one and drops its markup")));
					ASSERT_THAT(AreEqual(FString(TEXT("WFTestLineOne\n<NormalText>WFTestLineTwo</>")), FieldString(Response.Results[0], TEXT("sourcetext")),
						TEXT("The source text keeps the markup")));

					TypeText(TEXT("Typed"));
				})
				.Until(TEXT("The typed text is stored on the box and on the text inside it"), []()
				{
					TickSlate();
					return TaggedCount(TEXT("WFTestMultiLineEditable"), TEXT("displaytext(*Typed*)")) == 1
						&& ScopedCount(TEXT("and(type(SMultiLineEditableText), under(tag(WFTestMultiLineEditable)), displaytext(*Typed*))")) == 1;
				})
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestMultiLineEditable)")), { Meta::DisplayText, Meta::SourceText });
					ASSERT_THAT(AreEqual(1, Response.Results.Num(), TEXT("The multi-line box is found again")));
					ASSERT_THAT(AreEqual(FString(TEXT("WFTestLineOne\nWFTestLineTwo")), FieldString(Response.Results[0], TEXT("displaytext")).Replace(TEXT("Typed"), TEXT("")),
						TEXT("The displayed text is both lines without markup, apart from what was typed")));
					ASSERT_THAT(AreEqual(FString(TEXT("WFTestLineOne\n<NormalText>WFTestLineTwo</>")), FieldString(Response.Results[0], TEXT("sourcetext")),
						TEXT("The source text is still the bound one")));
				});
		}

		TEST_METHOD(Field_BrushName)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// Derived from the brush, so renaming the engine asset cannot rot the test.
					const FSlateBrush* Brush = Scope.Panel->GetImageBrush();
					ASSERT_THAT(IsTrue(Brush != nullptr, TEXT("The style set resolved the brush")));
					CA_ASSUME(Brush != nullptr);

					const FString Expected =
						FPaths::GetBaseFilename(Brush->GetResourceName().ToString());
					ASSERT_THAT(IsTrue(!Expected.IsEmpty(), TEXT("The brush names a resource")));

					const FString Term = FString::Printf(TEXT("brushname(%s)"), *Expected);
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestImage"), *Term),
						TEXT("The image is found by its brush name")));
				});
		}

		TEST_METHOD(Field_StyleNameAndSet)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// The key the panel looked the brush up under, so the match is exact by construction.
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestImage"), TEXT("stylename(Icons.Search)")),
						TEXT("The image resolves back to the style key it was built from")));

					// Not asserted by name: FAppStyle inherits shared brushes from the core style, so the set
					// owning the pointer is not FAppStyle's.
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestImage"), TEXT("stylesetname(*)")),
						TEXT("The brush resolved to some registered style set")));
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestImage"), TEXT("stylesetname(WFNoSuchSet)")),
						TEXT("And the term discriminates rather than matching anything")));
				});
		}

		TEST_METHOD(Field_Checked)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestCheckBox"), TEXT("checked(checked)")),
						TEXT("The box starts checked")));

					// Clicked, not set: SCheckBox::SetIsChecked assigns a plain TAttribute and invalidates
					// nothing. Slate is asserted before the store, telling a failed click from a store that
					// missed one.
					const TOptional<FWidgetFinderQueryMatch> Match = MatchOfTag(TEXT("WFTestCheckBox"));
					ASSERT_THAT(IsTrue(Match.IsSet(), TEXT("The box is found")));
					ASSERT_THAT(IsTrue(!Match->Ref.IsNone(), TEXT("The match carries a ref for the action tools")));
					ClickAt(*Match);
					ASSERT_THAT(IsTrue(Scope.Panel->GetCheckedState() == ECheckBoxState::Unchecked,
						TEXT("Slate should report the box unchecked after the click")));
				})
				.Until(SettledOrTimedOut([]()
				{
					return TaggedCount(TEXT("WFTestCheckBox"), TEXT("checked(unchecked)")) == 1;
				}))
				.Then([this]()
				{
					const int32 Unchecked = TaggedCount(TEXT("WFTestCheckBox"), TEXT("checked(unchecked)"));
					const int32 Checked = TaggedCount(TEXT("WFTestCheckBox"), TEXT("checked(checked)"));
					const int32 Present = TaggedCount(TEXT("WFTestCheckBox"), TEXT("checked(*)"));

					ASSERT_THAT(IsTrue(Unchecked == 1 && Checked == 0, FString::Printf(
						TEXT("Store should report the new state: unchecked=%d checked=%d present=%d"),
						Unchecked, Checked, Present)));
				});
		}

		TEST_METHOD(Field_Visible)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestPanel"), TEXT("visible(true)")),
						TEXT("The panel starts visible")));

					// Set directly where the other tests click: SWidget::SetVisibility assigns a
					// TSlateAttribute, which does invalidate.
					Scope.Panel->SetVisibility(EVisibility::Collapsed);
				})
				.Until(SettledOrTimedOut([]()
				{
					return TaggedCount(TEXT("WFTestPanel"), TEXT("visible(false)")) == 1;
				}))
				.Then([this]()
				{
					const int32 Hidden = TaggedCount(TEXT("WFTestPanel"), TEXT("visible(false)"));
					const int32 Shown = TaggedCount(TEXT("WFTestPanel"), TEXT("visible(true)"));

					ASSERT_THAT(IsTrue(Hidden == 1 && Shown == 0, FString::Printf(
						TEXT("Collapsing should reach the store: visible(false)=%d visible(true)=%d"),
						Hidden, Shown)));

					Scope.Panel->SetVisibility(EVisibility::Visible);
				})
				.Until(SettledOrTimedOut([]()
				{
					return TaggedCount(TEXT("WFTestPanel"), TEXT("visible(true)")) == 1;
				}))
				.Then([this]()
				{
					const int32 Shown = TaggedCount(TEXT("WFTestPanel"), TEXT("visible(true)"));
					ASSERT_THAT(IsTrue(Shown == 1, FString::Printf(
						TEXT("Restoring should reach the store too: visible(true)=%d"), Shown)));
				});
		}

		TEST_METHOD(Field_Color)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// Stored as sRGB hex by the SImage extractor.
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestImage"), TEXT("color(#FF0000FF)")),
						TEXT("The image is found by its colour")));
				});
		}

		TEST_METHOD(Field_RowCount)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					Scope.Panel->AddRow(TEXT("WFTestRowOne"));
					Scope.Panel->AddRow(TEXT("WFTestRowTwo"));
				})
				.Until(SettledOrTimedOut([]()
				{
					return ScopedCount(TEXT("tag(WFTestRow)")) == 2
						&& TaggedCount(TEXT("WFTestList"), TEXT("rowcount(2)")) == 1;
				}))
				.Then([this]()
				{
					const int32 Rows = ScopedCount(TEXT("tag(WFTestRow)"));
					const int32 Two = TaggedCount(TEXT("WFTestList"), TEXT("rowcount(2)"));
					const int32 AnyCount = TaggedCount(TEXT("WFTestList"), TEXT("rowcount(*)"));

					ASSERT_THAT(IsTrue(Rows == 2, FString::Printf(
						TEXT("Both generated rows should reach the store: tagged rows=%d"), Rows)));

					// rowcount(*) separates a missing key, how a lost SListView registration would look, from a
					// key holding the wrong number.
					ASSERT_THAT(IsTrue(Two == 1, FString::Printf(
						TEXT("The list should report two rows: rowcount(2)=%d rowcount(*)=%d"), Two, AnyCount)));
					ASSERT_THAT(AreEqual(1, ScopedCount(TEXT("text(WFTestRowOne)")),
						TEXT("A row is findable by the text it displays")));
				});
		}

		TEST_METHOD(Field_Source)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// Slate stores the compiler's __FILE__, so the path is globbed rather than matched whole.
					ASSERT_THAT(AreEqual(1,
						TaggedCount(TEXT("WFTestButton"), TEXT("src(*SWFTestPanel.cpp*)")),
						TEXT("The button reports the file that created it")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("not(src())")),
						TEXT("not(src()) is the idiom for having a source location at all")));
				});
		}

		TEST_METHOD(Field_Focused)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestEditable"), TEXT("focused(true)")),
						TEXT("Nothing in the panel starts focused")));

					Scope.Panel->FocusEditableText();
				})
				.Until(SettledOrTimedOut([]() { return FocusedInEditableCount() == 1; }))
				.Then([this]()
				{
					ASSERT_THAT(IsTrue(Scope.Panel->IsEditableTextFocused(),
						TEXT("Slate should report the editable box as focused")));

					const int32 Focused = FocusedInEditableCount();
					ASSERT_THAT(IsTrue(Focused == 1, FString::Printf(
						TEXT("Store should report focus inside the editable box: matched=%d, focused in window=%d"),
						Focused, ScopedCount(TEXT("focused(true)")))));
				});
		}

		// -- Matching modes ----------------------------------------------

		TEST_METHOD(Matching_EmptyArgumentFindsTheEmptyValue)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestEditable"), TEXT("text()")),
						TEXT("The editable box does not start empty")));

					// Typed, not set: SetText forwards to the inner text layout and invalidates nothing either.
					const TOptional<FWidgetFinderQueryMatch> Match = MatchOfTag(TEXT("WFTestEditable"));
					ASSERT_THAT(IsTrue(Match.IsSet(), TEXT("The box is found")));
					ASSERT_THAT(IsTrue(!Match->Ref.IsNone(), TEXT("The match carries a ref for the action tools")));
					ClickAt(*Match);
					ASSERT_THAT(IsTrue(Scope.Panel->IsEditableTextFocused(), TEXT("The click focused the box")));

					const FModifierKeysState Control(false, false, true, false, false, false, false, false, false);
					PressKey(EKeys::A, Control);
					PressKey(EKeys::Delete);
					ASSERT_THAT(IsTrue(Scope.Panel->GetEditableText().IsEmpty(),
						TEXT("Slate should report the box empty after select all and delete")));
				})
				.Until(SettledOrTimedOut([]()
				{
					return TaggedCount(TEXT("WFTestEditable"), TEXT("text()")) == 1;
				}))
				.Then([this]()
				{
					const int32 Empty = TaggedCount(TEXT("WFTestEditable"), TEXT("text()"));
					const int32 Stale = TaggedCount(TEXT("WFTestEditable"), TEXT("text(WFTestEditableText)"));

					ASSERT_THAT(IsTrue(Empty == 1, FString::Printf(
						TEXT("An empty argument should match the emptied box: text()=%d, old text still=%d"),
						Empty, Stale)));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestEditable"), TEXT("text(*)")),
						TEXT("The key is still present, so the wildcard still matches it")));
				});
		}

		TEST_METHOD(Matching_WildcardAndItsNegationPartitionTheWindow)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const int32 WithText = ScopedCount(TEXT("text(*)"));
					const int32 WithoutText = ScopedCount(TEXT("not(text(*))"));
					const int32 Total = ScopedCount(TEXT("type(*)"));

					ASSERT_THAT(IsTrue(WithText > 0, TEXT("Some widgets carry a text key")));
					ASSERT_THAT(IsTrue(WithoutText > 0, TEXT("And some do not")));
					ASSERT_THAT(AreEqual(Total, WithText + WithoutText,
						TEXT("Present and absent together account for every widget")));
				});
		}

		TEST_METHOD(Matching_GlobsAnchorAtBothEnds)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("type(*Button*)")),
						TEXT("Contains")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("type(SButton*)")),
						TEXT("Prefix")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("type(*Button)")),
						TEXT("Suffix")));
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestButton"), TEXT("type(Button)")),
						TEXT("An argument with no wildcard is an exact match, not a substring")));
				});
		}

		TEST_METHOD(Matching_BracketsAreCaseSensitive)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("type([SButton])")),
						TEXT("An argument wrapped in square brackets matches the exact case")));
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestButton"), TEXT("type([sbutton])")),
						TEXT("And reject a different one")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("type(sbutton)")),
						TEXT("Round brackets stay case-insensitive")));
				});
		}

		// -- Relationships -----------------------------------------------

		TEST_METHOD(Relationship_DirectChildrenAreASubsetOfDescendants)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const int32 Children = ScopedCount(TEXT("under(tag(WFTestBox), 1)"));
					const int32 Descendants = ScopedCount(TEXT("under(tag(WFTestBox))"));

					ASSERT_THAT(IsTrue(Children > 0, TEXT("The box has direct children")));
					ASSERT_THAT(IsTrue(Descendants > Children,
						TEXT("A depth of 1 is narrower than the whole subtree")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestLabel"), TEXT("under(tag(WFTestBox), 1)")),
						TEXT("The label is an immediate child")));
				});
		}

		TEST_METHOD(Relationship_ParentAndAncestorsOfTheButton)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, ScopedCount(TEXT("has(tag(WFTestButton), 1)")),
						TEXT("The button has one direct parent")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestBox"), TEXT("has(tag(WFTestButton), 1)")),
						TEXT("And it is the box")));

					// Any depth, so the panel above the box counts too.
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestPanel"), TEXT("has(tag(WFTestButton))")),
						TEXT("The panel is an ancestor at greater depth")));
					ASSERT_THAT(IsTrue(ScopedCount(TEXT("has(tag(WFTestButton))")) > 1,
						TEXT("The whole ancestor chain matches, not just the parent")));
				});
		}

		TEST_METHOD(Relationship_SiblingsOfTheButton)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestLabel"), TEXT("sibling(tag(WFTestButton))")),
						TEXT("The label shares the button's parent")));
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestButton"), TEXT("sibling(tag(WFTestButton))")),
						TEXT("A widget is not its own sibling")));
				});
		}

		TEST_METHOD(Relationship_NextAndPrevWalkTheSiblingAxis)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// Panel order is label, editable, image, button, so the button is three positions on.
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("next(tag(WFTestLabel))")),
						TEXT("The button follows the label")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestButton"), TEXT("next(tag(WFTestLabel), 3)")),
						TEXT("And by exactly three positions")));
					ASSERT_THAT(AreEqual(0, TaggedCount(TEXT("WFTestButton"), TEXT("next(tag(WFTestLabel), 1)")),
						TEXT("A step that names another slot does not match it")));
					ASSERT_THAT(AreEqual(1, TaggedCount(TEXT("WFTestLabel"), TEXT("prev(tag(WFTestButton))")),
						TEXT("And the axis reads backwards too")));
				});
		}

		// -- Requested fields --------------------------------------------

		TEST_METHOD(Fields_DefaultsAreReturnedAndNothingElse)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const TOptional<FWidgetFinderQueryMatch> Match = MatchOfTag(TEXT("WFTestButton"));
					ASSERT_THAT(IsTrue(Match.IsSet(), TEXT("The button is found")));

					const TArray<FName> Defaults = FWidgetFinderQueryRequest().Fields;
					ASSERT_THAT(AreEqual(Defaults.Num(), Match->Fields.Num(), TEXT("Only the default fields are returned")));
					for (const FName& Field : Defaults)
					{
						ASSERT_THAT(IsTrue(FindField(*Match, Field.ToString()) != nullptr,
							*FString::Printf(TEXT("Default field '%s' is returned"), *Field.ToString())));
					}

					ASSERT_THAT(AreEqual(FString(TEXT("SButton")), FieldString(*Match, TEXT("type")), TEXT("type is the Slate type, as a string")));
					ASSERT_THAT(IsTrue(FindField(*Match, TEXT("visible"))->GetType() == EVariantTypes::Bool, TEXT("visible is a bool")));
					ASSERT_THAT(IsTrue(FieldFloat(*Match, TEXT("abswidth")) > 0.0f, TEXT("abswidth is a positive float")));
				});
		}

		TEST_METHOD(Fields_EmptyReturnsOnlyTheRef)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestButton)")), {});
					ASSERT_THAT(AreEqual(1, Response.Results.Num(), TEXT("The button matched")));
					ASSERT_THAT(IsTrue(!Response.Results[0].Ref.IsNone(), TEXT("The ref is still minted")));
					ASSERT_THAT(IsTrue(Response.Results[0].Fields.IsEmpty(), TEXT("No field was asked for, so none is returned")));
				});
		}

		TEST_METHOD(Fields_UnknownNameFailsTheQuery)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestButton)")),
						{ Field::Type, "nosuchfield", "otherfield" });
					ASSERT_THAT(IsTrue(!Response.bSuccess, TEXT("An unknown field fails the query")));
					ASSERT_THAT(IsTrue(Response.Results.IsEmpty(), TEXT("A failed query returns nothing")));

					const FString Error = Response.ErrorMessage.ToString();
					ASSERT_THAT(IsTrue(Error.Contains(TEXT("'nosuchfield'")) && Error.Contains(TEXT("'otherfield'")),
						TEXT("The error names every unknown field")));
					ASSERT_THAT(IsTrue(Error.Contains(TEXT("abswidth")) && Error.Contains(TEXT("displaytext")),
						TEXT("The error lists the valid fields")));
					ASSERT_THAT(IsTrue(Error.Contains(TEXT("GetQuerySyntax")), TEXT("The error points at GetQuerySyntax")));
				});
		}

		TEST_METHOD(Fields_UnknownNameIsReportedBeforeAQueryError)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(TEXT("visibl(true)"), { "nosuchfield" });
					ASSERT_THAT(IsTrue(!Response.bSuccess, TEXT("The request fails")));
					ASSERT_THAT(IsTrue(Response.ErrorMessage.ToString().Contains(TEXT("nosuchfield")), TEXT("Fields are checked before the query")));
				});
		}

		TEST_METHOD(Fields_MetaIsReturnedForAScalarQuery)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// type() and windowtitle() read no meta, so the query itself does not load it.
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("type(STextBlock)")), { Meta::DisplayText });
					ASSERT_THAT(IsTrue(Response.bSuccess, TEXT("Query ran")));

					const bool bFoundLabel = Response.Results.ContainsByPredicate([](const FWidgetFinderQueryMatch& Match)
					{
						return FieldString(Match, TEXT("displaytext")) == TestLabelText;
					});
					ASSERT_THAT(IsTrue(bFoundLabel, TEXT("The label's display text is returned")));
				});
		}

		TEST_METHOD(Fields_LayeredBrushReturnsEveryLayer)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestLayeredImage)")),
						{ Meta::BrushName, Meta::LayerNum });
					ASSERT_THAT(AreEqual(1, Response.Results.Num(), TEXT("The layered image matched")));

					const FWidgetFinderQueryMatch& Match = Response.Results[0];
					ASSERT_THAT(AreEqual(2, FieldInt(Match, TEXT("layernum")), TEXT("The base image and one overlay")));
					ASSERT_THAT(IsTrue(FindField(Match, TEXT("brushname")) != nullptr, TEXT("The base layer is returned")));
					ASSERT_THAT(IsTrue(FindField(Match, TEXT("brushname_1")) != nullptr, TEXT("The overlay is returned under its own key")));
				});
		}

		TEST_METHOD(Fields_KeysAreLowercaseWhateverTheRequestCase)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					// Keys come from the registered field, not from the request or an FName's case.
					const FWidgetFinderQueryResponse Response = RunQueryWithFields(Scoped(TEXT("tag(WFTestLayeredImage)")),
						{ "X", "AbsWidth", "BrushName" });
					ASSERT_THAT(AreEqual(1, Response.Results.Num(), TEXT("The layered image matched")));

					TArray<FString> Keys;
					Response.Results[0].Fields.GetKeys(Keys);
					for (const FString& Key : Keys)
					{
						ASSERT_THAT(IsTrue(Key.Equals(Key.ToLower(), ESearchCase::CaseSensitive),
							*FString::Printf(TEXT("Key '%s' is lowercase"), *Key)));
					}
					ASSERT_THAT(IsTrue(FindField(Response.Results[0], TEXT("x")) != nullptr, TEXT("X comes back as x")));
					ASSERT_THAT(IsTrue(FindField(Response.Results[0], TEXT("abswidth")) != nullptr, TEXT("AbsWidth comes back as abswidth")));
					ASSERT_THAT(IsTrue(FindField(Response.Results[0], TEXT("brushname_1")) != nullptr, TEXT("A layer key is lowercase too")));
				});
		}

		// -- Paging ------------------------------------------------------

		TEST_METHOD(Paging_LimitTruncatesAndReportsTheTotal)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQuery(Scoped(TEXT("type(*)")), 1);
					ASSERT_THAT(AreEqual(1, Response.Results.Num(), TEXT("Limit capped the page")));
					ASSERT_THAT(IsTrue(Response.TotalMatchCount > 1, TEXT("The total counts past the page")));
					ASSERT_THAT(IsTrue(Response.bResultTruncated, TEXT("Truncation is flagged")));
				});
		}

		TEST_METHOD(Paging_OffsetAdvances)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse First = RunQueryWithFields(Scoped(TEXT("type(*)")), { Field::StableId }, 1, 0);
					const FWidgetFinderQueryResponse Second = RunQueryWithFields(Scoped(TEXT("type(*)")), { Field::StableId }, 1, 1);
					ASSERT_THAT(AreEqual(1, First.Results.Num(), TEXT("The first page holds one match")));
					ASSERT_THAT(AreEqual(1, Second.Results.Num(), TEXT("The second page holds one match")));

					ASSERT_THAT(AreEqual(First.TotalMatchCount, Second.TotalMatchCount,
						TEXT("Paging does not change the total")));
					ASSERT_THAT(IsTrue(FieldString(First.Results[0], TEXT("stableid")) != FieldString(Second.Results[0], TEXT("stableid")),
						TEXT("The second page starts past the first")));
				});
		}

		TEST_METHOD(Paging_WalkingPagesCoversEveryMatchOnce)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FString PageQuery = Scoped(TEXT("type(*)"));
					const int32 Total = RunQuery(PageQuery).TotalMatchCount;

					TSet<FString> Seen;
					for (int32 Offset = 0; Offset < Total; Offset += 2)
					{
						const FWidgetFinderQueryResponse Page = RunQueryWithFields(PageQuery, { Field::StableId }, 2, Offset);
						for (const FWidgetFinderQueryMatch& Match : Page.Results)
						{
							bool bAlreadySeen = false;
							Seen.Add(FieldString(Match, TEXT("stableid")), &bAlreadySeen);
							ASSERT_THAT(IsTrue(!bAlreadySeen, TEXT("No widget appears on two pages")));
						}
					}

					ASSERT_THAT(AreEqual(Total, Seen.Num(), TEXT("The pages together cover every match")));
				});
		}

		TEST_METHOD(Paging_NegativeLimitReturnsEveryMatch)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQuery(Scoped(TEXT("type(*)")), -1);
					ASSERT_THAT(AreEqual(Response.TotalMatchCount, Response.Results.Num(),
						TEXT("No cap returns the whole match set")));
					ASSERT_THAT(IsTrue(!Response.bResultTruncated, TEXT("Nothing was dropped")));
				});
		}

		// -- Errors ------------------------------------------------------

		/** Every failure reports why, and returns nothing rather than a partial result. */
		void AssertFails(const TCHAR* Query, const TCHAR* What)
		{
			const FWidgetFinderQueryResponse Response = RunQuery(Query);
			ASSERT_THAT(IsTrue(!Response.bSuccess, What));
			ASSERT_THAT(IsTrue(!Response.ErrorMessage.IsEmpty(), TEXT("The reason is reported")));
			ASSERT_THAT(IsTrue(Response.Results.IsEmpty(), TEXT("A failed query returns nothing")));
		}

		TEST_METHOD(Error_UnknownTerm)
		{
			AssertFails(TEXT("visibl(true)"), TEXT("An unregistered term is an error, not a silent miss"));
		}

		TEST_METHOD(Error_WrongParameterType)
		{
			AssertFails(TEXT("visible(maybe)"), TEXT("A bool term rejects a non-bool"));
			AssertFails(TEXT("nth(abc)"), TEXT("An int term rejects a non-number"));
		}

		TEST_METHOD(Error_ParameterOutOfDomain)
		{
			AssertFails(TEXT("checked(bogus)"), TEXT("checked accepts only its three states"));
			AssertFails(TEXT("nth(-1)"), TEXT("A sibling index cannot be negative"));
			AssertFails(TEXT("has(tag(WFTestButton), 0)"), TEXT("A relationship depth starts at one"));
		}

		TEST_METHOD(Error_WrongArity)
		{
			AssertFails(TEXT("position(100)"), TEXT("Both spatial axes are required"));
			AssertFails(TEXT("and(type(SButton)"), TEXT("Brackets must balance"));
		}

		TEST_METHOD(Error_ServiceStopped)
		{
			Finder().StopService();
			AssertFails(*Scoped(TEXT("tag(WFTestButton)")), TEXT("Nothing is mirrored to query"));
		}

		TEST_METHOD(Error_MatchingNothingIsStillSuccess)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			TestCommandBuilder
				.StartWhen([]() { return IsPanelStored(); })
				.Then([this]()
				{
					const FWidgetFinderQueryResponse Response = RunQuery(Scoped(TEXT("tag(WFNoSuchTag)")));
					ASSERT_THAT(IsTrue(Response.bSuccess, TEXT("An empty result is not a failure")));
					ASSERT_THAT(IsTrue(Response.ErrorMessage.IsEmpty(), TEXT("Nothing to report")));
					ASSERT_THAT(AreEqual(0, Response.TotalMatchCount, TEXT("Nothing matched")));
				});
		}
	};
}
