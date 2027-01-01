// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Application/SlateApplicationBase.h"
#include "Async/Async.h"
#include "Containers/Array.h"
#include "CoreGlobals.h"
#include "HAL/PlatformTLS.h"
#include "Input/Events.h"
#include "Internationalization/Text.h"
#include "Layout/Geometry.h"
#include "Misc/AutomationTest.h"
#include "Rendering/DrawElements.h"
#include "SlateCoreDelegates.h"
#include "SlateCoreDelegatesPrivate.h"
#include "Styling/WidgetStyle.h"
#include "Templates/UnrealTemplate.h"
#include "Types/ISlateMetaData.h"
#include "Types/SlateToolTipMetaData.h"
#include "UObject/NameTypes.h"
#include "Widgets/DeclarativeSyntaxSupport.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/SWindow.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::SlateCore::Tests
{
	/** Keeps the metadata OnRemovedMetadata was given. */
	class SStateChangedTestLeaf : public SLeafWidget
	{
	public:
		SLATE_BEGIN_ARGS(SStateChangedTestLeaf) {}
		SLATE_END_ARGS()

		void Construct(const FArguments& InArgs)
		{
			// Part of the declaration, so not a change.
			AddMetadata(MakeShared<FTagMetaData>("Constructed"));
			SetEnabled(false);
			SetEnabled(true);
		}

		virtual FVector2D ComputeDesiredSize(float) const override
		{
			return FVector2D(10.0, 10.0);
		}

		virtual int32 OnPaint(const FPaintArgs& Args, const FGeometry& AllottedGeometry, const FSlateRect& MyCullingRect,
			FSlateWindowElementList& OutDrawElements, int32 LayerId, const FWidgetStyle& InWidgetStyle, bool bParentEnabled) const override
		{
			return LayerId;
		}

		virtual void OnRemovedMetadata(const TSharedRef<ISlateMetaData>& RemovedMetaData) override
		{
			Removed.Add(RemovedMetaData);
		}

		using SLeafWidget::NotifyStateChanged;

		TArray<TSharedRef<ISlateMetaData>> Removed;
	};

	/** Records the states reported by one widget, or by any test leaf when none is given, for as long as it lives. */
	struct FStateChangeListener
	{
		explicit FStateChangeListener(const SWidget* InWidget)
		{
			Handle = FSlateCoreDelegates::OnWidgetStateChanged().AddLambda([this, InWidget](const SWidget& Widget, const FSlateWidgetStateChangedArgs& Args)
			{
				if (InWidget != nullptr ? &Widget == InWidget : Widget.GetType() == "SStateChangedTestLeaf")
				{
					States.Add(Args.State);
				}
			});
		}

		~FStateChangeListener()
		{
			FSlateCoreDelegates::OnWidgetStateChanged().Remove(Handle);
		}

		/** What was reported since the last call, in order. */
		TArray<FName> Take()
		{
			return MoveTemp(States);
		}

		TArray<FName> States;
		FDelegateHandle Handle;
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateWidgetStateChangedTest, "Slate.WidgetStateChanged.ReportsEachState",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FSlateWidgetStateChangedTest::RunTest(const FString& /*Parameters*/)
{
	using namespace UE::SlateCore::Tests;
	namespace WidgetState = UE::SlateCore::WidgetState;
	using FStates = TArray<FName>;

	{
		FStateChangeListener Listener(nullptr);
		SNew(SStateChangedTestLeaf).Tag("Declared");
		TestEqual(TEXT("A declaration reports nothing"), Listener.States.Num(), 0);
	}

	const TSharedRef<SStateChangedTestLeaf> Leaf = SNew(SStateChangedTestLeaf);
	FStateChangeListener Listener(&Leaf.Get());

	Leaf->SetEnabled(false);
	TestTrue(TEXT("SetEnabled"), Listener.Take() == FStates{ WidgetState::Enabled });
	Leaf->SetEnabled(false);
	TestTrue(TEXT("SetEnabled to the same value"), Listener.Take().IsEmpty());

	bool bEnabled = false;
	Leaf->SetEnabled(MakeAttributeLambda([&bEnabled]() { return bEnabled; }));
	Leaf->SlatePrepass(1.0f);
	Listener.Take();
	bEnabled = true;
	Leaf->MarkPrepassAsDirty();
	Leaf->SlatePrepass(1.0f);
	TestTrue(TEXT("A bound enabled state, once Slate updates it"), Listener.Take() == FStates{ WidgetState::Enabled });
	Leaf->SetEnabled(true);
	Listener.Take();

	Leaf->OnMouseEnter(FGeometry(), FPointerEvent());
	TestTrue(TEXT("OnMouseEnter"), Listener.Take() == FStates{ WidgetState::Hovered });
	Leaf->OnMouseLeave(FPointerEvent());
	TestTrue(TEXT("OnMouseLeave"), Listener.Take() == FStates{ WidgetState::Hovered });

	Leaf->SetTag("StateChangedTag");
	TestTrue(TEXT("SetTag"), Listener.Take() == FStates{ WidgetState::Tag });
	Leaf->SetTag("StateChangedTag");
	TestTrue(TEXT("SetTag to the same name"), Listener.Take().IsEmpty());

	const TSharedRef<FTagMetaData> TagMetaData = MakeShared<FTagMetaData>("StateChangedMetaTag");
	Leaf->AddMetadata(TagMetaData);
	TestTrue(TEXT("AddMetadata"), Listener.Take() == FStates{ WidgetState::MetaData });
	Leaf->RemoveMetaData(TagMetaData);
	TestTrue(TEXT("RemoveMetaData"), Listener.Take() == FStates{ WidgetState::MetaData });

	Leaf->SetCursor(EMouseCursor::Hand);
	TestTrue(TEXT("SetCursor, the first time"), Listener.Take() == FStates{ WidgetState::MetaData, WidgetState::Cursor });
	Leaf->SetCursor(EMouseCursor::Crosshairs);
	TestTrue(TEXT("SetCursor"), Listener.Take() == FStates{ WidgetState::Cursor });
	Leaf->SetCursor(TOptional<EMouseCursor::Type>());
	TestTrue(TEXT("SetCursor to none"), Listener.Take() == FStates{ WidgetState::MetaData, WidgetState::Cursor });

	Leaf->EnableToolTipForceField(true);
	TestTrue(TEXT("EnableToolTipForceField"), Listener.Take() == FStates{ WidgetState::ToolTip });
	Leaf->EnableToolTipForceField(true);
	TestTrue(TEXT("EnableToolTipForceField again"), Listener.Take().IsEmpty());

	Leaf->NotifyStateChanged({ "TestState" });
	TestTrue(TEXT("A state only the widget's own class knows"), Listener.Take() == FStates{ "TestState" });

	// Windows, timers, tooltips and accessibility go through the application.
	if (FSlateApplicationBase::IsInitialized())
	{
		const TSharedRef<SWindow> Window = SNew(SWindow).Title(INVTEXT("Before"));
		{
			FStateChangeListener WindowListener(&Window.Get());
			Window->SetTitle(INVTEXT("After"));
			TestTrue(TEXT("SetTitle"), WindowListener.Take() == FStates{ WidgetState::WindowTitle });
			Window->SetTitle(INVTEXT("After"));
			TestTrue(TEXT("SetTitle to the same text"), WindowListener.Take().IsEmpty());
		}
		{
			int32 NumTitleReads = 0;
			const TSharedRef<SWindow> BoundWindow = SNew(SWindow).Title_Lambda([&NumTitleReads]()
			{
				++NumTitleReads;
				return INVTEXT("Bound");
			});
			FStateChangeListener WindowListener(&BoundWindow.Get());
			NumTitleReads = 0;
			BoundWindow->SetTitle(INVTEXT("After"));
			TestTrue(TEXT("SetTitle in place of a bound one"), WindowListener.Take() == FStates{ WidgetState::WindowTitle });
			TestEqual(TEXT("The getter it replaces is not run"), NumTitleReads, 0);
		}

		const TSharedRef<FActiveTimerHandle> Timer = Leaf->RegisterActiveTimer(0.0f,
			FWidgetActiveTimerDelegate::CreateLambda([](double, float) { return EActiveTimerReturnType::Continue; }));
		Leaf->UnRegisterActiveTimer(Timer);
		TestTrue(TEXT("An active timer is no state"), Listener.Take().IsEmpty());

		Leaf->SetToolTipText(INVTEXT("One"));
		TestTrue(TEXT("SetToolTipText, the first time"), Listener.Take() == FStates{ WidgetState::MetaData, WidgetState::ToolTip });
		Leaf->SetToolTipText(INVTEXT("Two"));
		TestTrue(TEXT("SetToolTipText"), Listener.Take() == FStates{ WidgetState::ToolTip });
		Leaf->SetToolTipText(FText::GetEmpty());
		TestTrue(TEXT("SetToolTipText to none"), Listener.Take() == FStates{ WidgetState::MetaData, WidgetState::ToolTip });
		Leaf->SetToolTipText(FText::GetEmpty());
		TestTrue(TEXT("SetToolTipText to none again"), Listener.Take().IsEmpty());

#if WITH_ACCESSIBILITY
		Leaf->SetAccessibleBehavior(EAccessibleBehavior::Custom, INVTEXT("Accessible"));
		TestTrue(TEXT("SetAccessibleBehavior"), Listener.Take() == FStates{ WidgetState::Accessibility });
		Leaf->SetCanChildrenBeAccessible(false);
		TestTrue(TEXT("SetCanChildrenBeAccessible"), Listener.Take() == FStates{ WidgetState::Accessibility });
#endif
	}

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateCoreDelegatesThreadTest, "Slate.WidgetStateChanged.NotReportedFromALoadingThread",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FSlateCoreDelegatesThreadTest::RunTest(const FString& /*Parameters*/)
{
	using namespace UE::SlateCore::Tests;

	const TSharedRef<SStateChangedTestLeaf> Leaf = SNew(SStateChangedTestLeaf);
	FStateChangeListener Listener(&Leaf.Get());
	int32 NumInvalidated = 0;
	const FDelegateHandle InvalidatedHandle = FSlateCoreDelegates::OnWidgetInvalidated().AddLambda([&NumInvalidated, &Leaf](const SWidget& Widget, const FSlateWidgetInvalidatedArgs& /*Args*/)
	{
		NumInvalidated += &Widget == &Leaf.Get() ? 1 : 0;
	});

	// Set up as a loading screen sets up its thread, while the game thread waits.
	Async(EAsyncExecution::Thread, [&Leaf]()
	{
		const FTaskTagScope TagScope(ETaskTag::ESlateThread);
		const TGuardValue<uint32> LoadingThreadId(GSlateLoadingThreadId, FPlatformTLS::GetCurrentThreadId());
		Leaf->SetEnabled(false);
		Leaf->Invalidate(EInvalidateWidgetReason::Paint);
	}).Wait();
	TestFalse(TEXT("The leaf was changed"), Leaf->IsEnabled());
	TestEqual(TEXT("A state change on a loading thread"), Listener.States.Num(), 0);
	TestEqual(TEXT("An invalidation on a loading thread"), NumInvalidated, 0);

	Leaf->SetEnabled(true);
	Leaf->Invalidate(EInvalidateWidgetReason::Paint);
	TestEqual(TEXT("A state change on the game thread"), Listener.States.Num(), 1);
	TestTrue(TEXT("An invalidation on the game thread"), NumInvalidated > 0);

	FSlateCoreDelegates::OnWidgetInvalidated().Remove(InvalidatedHandle);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateCoreDelegatesWidgetTest, "Slate.CoreDelegates.ReportTheirWidget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FSlateCoreDelegatesWidgetTest::RunTest(const FString& /*Parameters*/)
{
	using namespace UE::SlateCore::Tests;

	if (!FSlateApplicationBase::IsInitialized())
	{
		return true;
	}

	const TSharedRef<SStateChangedTestLeaf> Leaf = SNew(SStateChangedTestLeaf);
	// Without a screen, the window would be clamped to no size and its content would not be painted.
	const TSharedRef<SWindow> Window = SNew(SWindow).ClientSize(FVector2f(100.f, 100.f)).SaneWindowPlacement(false);
	Window->SetContent(Leaf);
	// Without it, every invalidation also asks for a prepass.
	Window->SlatePrepass(1.0f);

	const SWidget* Invalidated = nullptr;
	FSlateWidgetInvalidatedArgs InvalidatedArgs;
	int32 NumInvalidated = 0;
	const FDelegateHandle InvalidatedHandle = FSlateCoreDelegates::OnWidgetInvalidated().AddLambda([&Invalidated, &InvalidatedArgs, &NumInvalidated](const SWidget& Widget, const FSlateWidgetInvalidatedArgs& Args)
	{
		Invalidated = &Widget;
		InvalidatedArgs = Args;
		++NumInvalidated;
	});

	Leaf->Invalidate(EInvalidateWidgetReason::Paint);
	TestTrue(TEXT("An invalidated widget, with its reason"), Invalidated == &Leaf.Get() && InvalidatedArgs.WidgetReason == EInvalidateWidgetReason::Paint);
	Window->InvalidateRootChildOrder(&Leaf.Get());
	TestTrue(TEXT("An invalidated root, with its own widget"), Invalidated == &Window.Get() && InvalidatedArgs.RootReason == ESlateInvalidationRootReason::ChildOrder);
	TestTrue(TEXT("The widget that caused it"), InvalidatedArgs.Investigator == &Leaf.Get());

	NumInvalidated = 0;
	UE::SlateCore::Private::BroadcastWidgetInvalidated(nullptr, { .WidgetReason = EInvalidateWidgetReason::Paint });
	TestEqual(TEXT("A widget that is gone is not reported"), NumInvalidated, 0);
	FSlateCoreDelegates::OnWidgetInvalidated().Remove(InvalidatedHandle);

	int32 NumLeafPaints = 0;
	const FDelegateHandle BeginPaintHandle = FSlateCoreDelegates::OnBeginWidgetPaint().AddLambda([&NumLeafPaints, &Leaf](const SWidget& Widget, const FSlateBeginWidgetPaintArgs& /*Args*/)
	{
		NumLeafPaints += &Widget == &Leaf.Get() ? 1 : 0;
	});
	int32 NumWindowPaints = 0;
	int32 RaisedLayerId = 0;
	const FDelegateHandle EndPaintHandle = FSlateCoreDelegates::OnEndWindowPaint().AddLambda([&NumWindowPaints, &RaisedLayerId, &Window](const SWindow& PaintedWindow, const FSlateEndWindowPaintArgs& Args)
	{
		NumWindowPaints += &PaintedWindow == &Window.Get() ? 1 : 0;
		RaisedLayerId = ++Args.InOutLayerId;
	});

	FSlateWindowElementList ElementList(Window);
	const int32 MaxLayerId = Window->PaintWindow(0.0, 0.0f, ElementList, FWidgetStyle(), true);
	FSlateCoreDelegates::OnBeginWidgetPaint().Remove(BeginPaintHandle);
	FSlateCoreDelegates::OnEndWindowPaint().Remove(EndPaintHandle);

	TestEqual(TEXT("The painted widget"), NumLeafPaints, 1);
	TestEqual(TEXT("The painted window"), NumWindowPaints, 1);
	TestEqual(TEXT("The layer the listener raised is kept"), MaxLayerId, RaisedLayerId);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSlateRemovedMetaDataTest, "Slate.MetaData.RemovedByTypeIsTheOneReported",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ClientContext | EAutomationTestFlags::EngineFilter)

bool FSlateRemovedMetaDataTest::RunTest(const FString& /*Parameters*/)
{
	using namespace UE::SlateCore::Tests;

	if (!FSlateApplicationBase::IsInitialized())
	{
		return true;
	}

	const TSharedRef<SStateChangedTestLeaf> Leaf = SNew(SStateChangedTestLeaf);
	Leaf->SetToolTipText(INVTEXT("ToolTip"));
	// Added last, so it takes the slot of the tooltip once that one is removed.
	const TSharedRef<FTagMetaData> Last = MakeShared<FTagMetaData>("Last");
	Leaf->AddMetadata(Last);

	Leaf->SetToolTipText(FText::GetEmpty());

	if (TestEqual(TEXT("One metadata was removed"), Leaf->Removed.Num(), 1))
	{
		TestTrue(TEXT("OnRemovedMetadata was given the tooltip"), Leaf->Removed[0]->IsOfType<FSlateToolTipMetaData>());
	}
	TestTrue(TEXT("The other metadata is still there"), Leaf->GetAllMetaData<FTagMetaData>().Contains(Last));

	return true;
}

#endif
