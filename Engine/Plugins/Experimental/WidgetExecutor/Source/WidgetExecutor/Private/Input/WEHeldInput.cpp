// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Input/WEHeldInput.h"
#include "Application/SlateApplicationBase.h"
#include "Async/WEPostSlateTickRunner.h"
#include "Async/WESelectOption.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Input/Events.h"
#include "Input/WEInputCapture.h"
#include "Input/WEInputScope.h"
#include "Input/WEKeyboard.h"
#include "Input/WEPointer.h"
#include "Internationalization/Text.h"
#include "Layout/WidgetPath.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Optional.h"
#include "Query/WEReachability.h"
#include "Templates/UniquePtr.h"
#include "Templates/ValueOrError.h"
#include "WECommon.h"
#include "WELog.h"
#include "WESubsystem.h"
#include "Widgets/SWidget.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetExecutor::Private
{
	static float GHeldInputTimeoutSeconds = 100.0f;
	static FAutoConsoleVariableRef CVarHeldInputTimeoutSeconds(
		TEXT("WidgetExecutor.HeldInputTimeoutSeconds"),
		GHeldInputTimeoutSeconds,
		TEXT("Seconds input held by MouseDown, TouchStart, KeyDown or AnalogInput may go without another held-input tool call before it is ")
			TEXT("released. 0 never releases."),
		ECVF_Default);

	/** Moves Slate's pointer and the OS cursor together, then routes the move with the buttons Slate reports held. */
	static bool SendMouseMove(const FVector2D& Position, const FVector2D& LastPosition, const FModifierKeysState& Modifiers)
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();

		// Moving the cursor first lets Slate drop the OS echo as a zero-delta move and keeps GetCursorPos in step.
		SlateApp.SetCursorPos(FVector2D(Position));
		return SendMouseMoveWithHover(FPointerEvent(SlateApp.GetUserIndexForMouse(), FSlateApplicationBase::CursorPointerIndex, FVector2f(Position),
			FVector2f(LastPosition),SlateApp.GetPressedMouseButtons(), EKeys::Invalid, 0.0f, Modifiers));
	}

	/** Routes a press or release. Like the platform path, the event reports the button set as it is after the change. */
	static bool SendMouseButton(const TSharedPtr<SWindow>& Window, const FVector2D& Position, const FKey& Button, bool bDown,
		const FModifierKeysState& Modifiers)
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();

		TSet<FKey> PressedButtons = SlateApp.GetPressedMouseButtons();
		if (bDown)
		{
			PressedButtons.Add(Button);
		}
		else
		{
			PressedButtons.Remove(Button);
		}

		const FPointerEvent Event(SlateApp.GetUserIndexForMouse(), FSlateApplicationBase::CursorPointerIndex, FVector2f(Position), FVector2f(Position), PressedButtons,
			Button, 0.0f, Modifiers);
		if (!bDown)
		{
			bool bHandled = false;
			{
				FScopedInputCapture Capture(EInputStep::Release, Modifiers, &Event);
				bHandled = SlateApp.ProcessMouseButtonUpEvent(Event);
				Capture.SetProcessResult(bHandled);
			}

			// A redirect that ended mid-press parked its captor, so this release could hit-test normally.
			if (SlateApp.GetPressedMouseButtons().IsEmpty())
			{
				FScopedSlateInputRedirect::RestoreDeferredCapture();
			}
			return bHandled;
		}
		// The result is not given to the capture: Slate answers true for a press whether or not a widget took it.
		FScopedInputCapture Capture(EInputStep::Press, Modifiers, &Event);
		return SlateApp.ProcessMouseButtonDownEvent(Window.IsValid() ? Window->GetNativeWindow() : nullptr, Event);
	}

	enum class ETouchPhase : uint8
	{
		Start,
		Move,
		End,
	};

	/** Routes one touch event as the platform touch path does. Slate's touch entry points do not report handling, the capture does. */
	static void SendTouch(ETouchPhase Phase, int32 TouchIndex, const FHeldTouch& Touch, const FVector2D& LastPosition,
		const TSharedPtr<SWindow>& Window = nullptr)
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();

		// Slate finds the window for a touch move or an uncaptured release under the OS cursor, so the cursor follows the finger.
		SlateApp.SetCursorPos(FVector2D(Touch.Position));

		const FPointerEvent Event(Touch.DeviceId, TouchIndex, FVector2f(Touch.Position), FVector2f(LastPosition), Phase == ETouchPhase::End ? 0.0f : 1.0f,
			/*bPressLeftMouseButton*/ true, /*bInIsForceChanged*/ false, /*bInIsFirstMove*/ false, FModifierKeysState(),
				TOptional<int32>(Touch.SlateUserIndex));
		EInputStep Step = EInputStep::Release;
		if (Phase == ETouchPhase::Start)
		{
			Step = EInputStep::Press;
		}
		else if (Phase == ETouchPhase::Move)
		{
			Step = EInputStep::Move;
		}
		FScopedInputCapture Capture(Step, Event.GetModifierKeys(), &Event);
		switch (Phase)
		{
		case ETouchPhase::Start:
			SetFingerDown(TouchIndex, /*bDown*/ true);
			SlateApp.ProcessTouchStartedEvent(Window.IsValid() ? Window->GetNativeWindow() : nullptr, Event);
			break;
		case ETouchPhase::Move:
			SlateApp.ProcessTouchMovedEvent(Event);
			break;
		case ETouchPhase::End:
			// The finger stays taken until Slate has routed its end, so a handler cannot start another on the same index.
			SlateApp.ProcessTouchEndedEvent(Event);
			SetFingerDown(TouchIndex, /*bDown*/ false);
			if (SlateApp.GetPressedMouseButtons().IsEmpty())
			{
				FScopedSlateInputRedirect::RestoreDeferredCapture();
			}
			break;
		}
	}

	bool SendAnalog(const FResolvedKey& Axis, float Value)
	{
		FScopedInputCapture Capture(EInputStep::Analog, Axis.Modifiers);
		const bool bHandled = FSlateApplication::Get().ProcessAnalogInputEvent(
			FAnalogInputEvent(Axis.Key, Axis.Modifiers, Axis.DeviceId, /*bInIsRepeat*/ false, 0, 0, Value, Axis.SlateUserIndex));
		Capture.SetProcessResult(bHandled);
		return bHandled;
	}

	struct FTimedAxisHold
	{
		FResolvedKey Axis;
		float Value = 0.0f;
		double DurationSeconds = 0.0;
		double EndTime = 0.0;

		/** The widget the call named, which must still have focus when the first value is sent a frame later. */
		FFocusedInputTarget Target;

		/** What the hold's input did, collected over the frames it spans. */
		FInputCaptureLog Log;

		/** Set once the first value is sent. Before that there is nothing to return to rest. */
		bool bStarted = false;

		/** Set once the axis is back at 0, by the hold ending or by ReleaseHeldInput, or once it is left at its value. */
		bool bReleased = false;

		/** Returns the axis to rest once. */
		void Release()
		{
			// Marked first, so a handler of the zero that starts this axis again does not release it a second time.
			const bool bSendZero = bStarted && !bReleased && FSlateApplication::IsInitialized();
			bReleased = true;
			if (bSendZero)
			{
				FScopedInputCaptureLog LogScope(Log);
				SendAnalog(Axis, 0.0f);
			}
		}

		/** Cancelling or shutting down drops the hold mid-way, which must still return the axis to rest. */
		~FTimedAxisHold()
		{
			Release();
		}
	};

	/** Sends the hold's first value. Returns true when that is all there is to it: a value left on the axis, or 0. */
	static bool BeginAxisHold(const TSharedRef<FTimedAxisHold>& Hold, FHeldInput& Held)
	{
		Hold->bStarted = true;
		const FResolvedKey Axis = Hold->Axis;

		// A timed hold still running on this axis would resend its own value next frame, so it ends here. Copied: releasing sends input.
		for (const TWeakPtr<FTimedAxisHold>& WeakHold : TArray<TWeakPtr<FTimedAxisHold>>(Held.TimedAxes))
		{
			const TSharedPtr<FTimedAxisHold> Running = WeakHold.Pin();
			if (Running.IsValid() && Running->Axis.Key == Axis.Key && Running->Axis.SlateUserIndex == Axis.SlateUserIndex)
			{
				Running->Release();
			}
		}

		{
			FScopedInputCaptureLog LogScope(Hold->Log);
			SendAnalog(Axis, Hold->Value);
		}

		// A timed hold supersedes any value left on the axis, and ends at 0 itself.
		Held.Axes.RemoveAll([&Axis](const FHeldAxis& Other)
		{
			return Other.Axis.Key == Axis.Key && Other.Axis.SlateUserIndex == Axis.SlateUserIndex;
		});

		if (Hold->DurationSeconds == 0.0 || Hold->Value == 0.0f)
		{
			if (Hold->Value != 0.0f)
			{
				Held.Axes.Add(FHeldAxis{ Axis, Hold->Value });
			}

			// Nothing left for the hold to return to rest: the value stays on the axis, or is 0 already.
			Hold->bReleased = true;
			Held.NoteActivity();
			return true;
		}

		Hold->EndTime = FPlatformTime::Seconds() + Hold->DurationSeconds;

		// Tracked so ReleaseHeldInput, the end of PIE and the teardown of the subsystem end the hold early.
		Held.TimedAxes.RemoveAll([](const TWeakPtr<FTimedAxisHold>& Other) { return !Other.IsValid(); });
		Held.TimedAxes.Add(Hold);
		Held.NoteActivity();
		return false;
	}

	/**
	 * The point a held pointer tool aims at: inside the widget Target names at its NormalizedPosition, or its ScreenPosition
	 * when it names none. OutWidget is the resolved widget, null for a screen point. TargetName is the request field,
	 * for the reason given back.
	 */
	static TValueOrError<FVector2D, FString> ResolveTargetPoint(const FWidgetExecutorPointerTarget& Target, TSharedPtr<SWidget>& OutWidget,
		const TCHAR* TargetName)
	{
		OutWidget.Reset();
		if (Target.Ref.IsNone())
		{
			if (!Target.IsSet())
			{
				const FString FieldName = FString(TargetName).ToLower();
				return MakeError(FString::Printf(TEXT("%s is required: pass %s.ref, or %s.screenPosition when no widget is named"),
					TargetName, *FieldName, *FieldName));
			}
			if (Target.ScreenPosition.ContainsNaN())
			{
				return MakeError(FString::Printf(TEXT("%s.ScreenPosition must be finite numbers"), TargetName));
			}
			return MakeValue(Target.ScreenPosition);
		}

		FString Reason;
		OutWidget = ResolveRef(Target.Ref, Reason);
		if (!OutWidget.IsValid())
		{
			return MakeError(MoveTemp(Reason));
		}
		const FString PositionName = FString::Printf(TEXT("%s.NormalizedPosition"), TargetName);
		if (!IsNormalizedPoint(Target.NormalizedPosition, *PositionName, Reason) || !HasArrangedSize(*OutWidget, Reason))
		{
			return MakeError(MoveTemp(Reason));
		}
		return MakeValue(WidgetScreenPointAt(*OutWidget, Target.NormalizedPosition));
	}

	/** The widget path under a desktop point. The lookup consults the window under the OS cursor first, so the cursor moves there. */
	static FWidgetPath LocatePathAt(const FVector2D& Point)
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();
		SlateApp.SetCursorPos(FVector2D(Point));
		MovePlatformCursorForPointerInput(Point);
		return SlateApp.LocateWindowUnderMouse(FVector2f(Point),SlateApp.GetInteractiveTopLevelWindows());
	}

	static TOptional<FString> CheckTouchIndex(int32 TouchIndex)
	{
		if (TouchIndex < 0 || TouchIndex > MaxTouchIndex)
		{
			return FString::Printf(TEXT("TouchIndex %d is out of range; it must be 0..%d"), TouchIndex, MaxTouchIndex);
		}
		return {};
	}

	/** True when Slate is running and the subsystem holds its trackers, else false with OutReason filled. */
	static bool IsReady(const TSharedPtr<FHeldInput>& HeldInput, FString& OutReason)
	{
		if (!HeldInput.IsValid())
		{
			OutReason = TEXT("the Widget Executor subsystem is not running");
			return false;
		}
		return IsSlateRunning(OutReason);
	}

	FHeldInput::~FHeldInput()
	{
		ReleaseAll();
	}

	void FHeldInput::NoteActivity()
	{
		LastActivityTime = FPlatformTime::Seconds();

		if (MouseButtons.IsEmpty() && Touches.IsEmpty())
		{
			InactiveAppInput.Reset();
		}
		else if (!InactiveAppInput.IsValid())
		{
			InactiveAppInput = MakeUnique<FScopedInactiveAppInput>();
		}

		// The watchdog unregisters itself once nothing is held, so it only needs starting when a hold begins.
		if (IsHoldingAnything() && !WatchdogHandle.IsValid())
		{
			WatchdogHandle = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateRaw(this, &FHeldInput::TickWatchdog));
		}
	}

	int32 FHeldInput::ReleaseAll()
	{
		if (WatchdogHandle.IsValid())
		{
			FTSTicker::RemoveTicker(WatchdogHandle);
			WatchdogHandle.Reset();
		}

		if (!FSlateApplication::IsInitialized())
		{
			MouseButtons.Empty();
			Touches.Empty();
			Keys.Empty();
			KeyHoldIds.Empty();
			Axes.Empty();
			TimedAxes.Empty();
			CallPointerHolds.Empty();
			InactiveAppInput.Reset();
			return 0;
		}

		FSlateApplication& SlateApp = FSlateApplication::Get();
		int32 ReleasedCount = 0;

		// Each list is moved out before its releases are sent, and not cleared after: a handler of a release may hold
		// something new, which must stay tracked.
		//
		// Buttons before fingers: a touch end also drops the left button from Slate's pressed set, which would hide a
		// held MouseDown from this sweep. Buttons before keys too, so their release carries the modifier keys still
		// held, as their press did.
		for (const FKey& Button : TSet<FKey>(MoveTemp(MouseButtons)))
		{
			// Skipped when the user's hardware already released it, since Slate has then routed the release.
			if (SlateApp.GetPressedMouseButtons().Contains(Button))
			{
				SendMouseButton(nullptr, FVector2D(SlateApp.GetCursorPos()), Button, /*bDown*/ false,
					WithHeldModifiers(FModifierKeysState(), SlateApp.GetUserIndexForKeyboard()));
				++ReleasedCount;
			}
		}

		for (const TPair<int32, FHeldTouch>& Finger : TMap<int32, FHeldTouch>(MoveTemp(Touches)))
		{
			SendTouch(ETouchPhase::End, Finger.Key, Finger.Value, Finger.Value.Position);
			++ReleasedCount;
		}

		// Latest first, so each release carries the modifiers pressed before it, as letting go of a keyboard does.
		while (!Keys.IsEmpty())
		{
			const FResolvedKey Key = Keys.Pop();
			KeyHoldIds.Pop();
			SendKey(WithHeldModifiers(Key), /*bDown*/ false);
			++ReleasedCount;
		}

		for (const FHeldAxis& Held : TArray<FHeldAxis>(MoveTemp(Axes)))
		{
			SendAnalog(Held.Axis, 0.0f);
			++ReleasedCount;
		}

		// The hold's own step then finds it released and resolves on the next frame.
		for (const TWeakPtr<FTimedAxisHold>& WeakHold : TArray<TWeakPtr<FTimedAxisHold>>(MoveTemp(TimedAxes)))
		{
			const TSharedPtr<FTimedAxisHold> Hold = WeakHold.Pin();
			if (Hold.IsValid() && !Hold->bReleased)
			{
				Hold->Release();
				++ReleasedCount;
			}
		}

		// As for a timed axis hold: the call's own step then finds its button released and resolves on the next frame.
		for (const TWeakPtr<FCallPointerHold>& WeakHold : TArray<TWeakPtr<FCallPointerHold>>(MoveTemp(CallPointerHolds)))
		{
			const TSharedPtr<FCallPointerHold> Hold = WeakHold.Pin();
			if (Hold.IsValid() && !Hold->bReleased)
			{
				Hold->bReleased = true;
				Hold->Release();
				++ReleasedCount;
			}
		}

		// Unconditionally: a press the hardware ended for us leaves parked capture nothing else would restore.
		FScopedSlateInputRedirect::RestoreDeferredCapture();
		if (MouseButtons.IsEmpty() && Touches.IsEmpty())
		{
			InactiveAppInput.Reset();
		}
		return ReleasedCount;
	}

	int32 FHeldInput::FindKey(const TArray<FResolvedKey>& Items, const FResolvedKey& Key)
	{
		return Items.IndexOfByPredicate([&Key](const FResolvedKey& Item)
		{
			return Item.Key == Key.Key && Item.SlateUserIndex == Key.SlateUserIndex;
		});
	}

	FResolvedKey FHeldInput::WithHeldModifiers(const FResolvedKey& Key) const
	{
		FResolvedKey Merged = Key;
		Merged.Modifiers = WithHeldModifiers(Key.Modifiers, Key.SlateUserIndex);
		return Merged;
	}

	FModifierKeysState FHeldInput::WithHeldModifiers(const FModifierKeysState& Own, int32 SlateUserIndex) const
	{
		const auto IsHeld = [this, SlateUserIndex](const FKey& Modifier)
		{
			return Keys.ContainsByPredicate([SlateUserIndex, &Modifier](const FResolvedKey& Held)
			{
				return Held.Key == Modifier && Held.SlateUserIndex == SlateUserIndex;
			});
		};

		return FModifierKeysState(
			Own.IsLeftShiftDown() || IsHeld(EKeys::LeftShift),
			Own.IsRightShiftDown() || IsHeld(EKeys::RightShift),
			Own.IsLeftControlDown() || IsHeld(EKeys::LeftControl),
			Own.IsRightControlDown() || IsHeld(EKeys::RightControl),
			Own.IsLeftAltDown() || IsHeld(EKeys::LeftAlt),
			Own.IsRightAltDown() || IsHeld(EKeys::RightAlt),
			Own.IsLeftCommandDown() || IsHeld(EKeys::LeftCommand),
			Own.IsRightCommandDown() || IsHeld(EKeys::RightCommand),
			Own.AreCapsLocked());
	}

	FModifierKeysState WithHeldKeyboardModifiers(const TSharedPtr<FHeldInput>& HeldInput, const FModifierKeysState& Modifiers)
	{
		return HeldInput.IsValid() && FSlateApplication::IsInitialized()
			? HeldInput->WithHeldModifiers(Modifiers, FSlateApplication::Get().GetUserIndexForKeyboard())
			: Modifiers;
	}

	bool FHeldInput::ForgetKey(const FResolvedKey& Key)
	{
		// RemoveAt rather than RemoveAtSwap keeps press order, which ReleaseAll unwinds.
		const int32 HeldIndex = FindKey(Keys, Key);
		if (HeldIndex == INDEX_NONE)
		{
			return false;
		}
		Keys.RemoveAt(HeldIndex);
		KeyHoldIds.RemoveAt(HeldIndex);
		return true;
	}

	uint32 FHeldInput::HoldKey(const FResolvedKey& Key)
	{
		const int32 HeldIndex = FindKey(Keys, Key);
		if (HeldIndex != INDEX_NONE)
		{
			return KeyHoldIds[HeldIndex];
		}

		Keys.Add(Key);
		return KeyHoldIds.Add_GetRef(NextKeyHoldId++);
	}

	bool FHeldInput::IsKeyHeldBy(const FResolvedKey& Key, uint32 HoldId) const
	{
		const int32 HeldIndex = FindKey(Keys, Key);
		return HeldIndex != INDEX_NONE && KeyHoldIds[HeldIndex] == HoldId;
	}

	void FHeldInput::TrackCallPointerHold(const TSharedRef<FCallPointerHold>& Hold)
	{
		CallPointerHolds.RemoveAll([](const TWeakPtr<FCallPointerHold>& Other) { return !Other.IsValid(); });
		CallPointerHolds.Add(Hold);
	}

	bool FHeldInput::IsHoldingAnything() const
	{
		return !MouseButtons.IsEmpty() || !Touches.IsEmpty() || !Keys.IsEmpty() || !Axes.IsEmpty();
	}

	void FHeldInput::BeginTouchCall(const FVector2D& CursorBefore)
	{
		if (RunningTouchCalls++ == 0)
		{
			CursorBeforeTouchCalls = CursorBefore;
		}
	}

	void FHeldInput::EndTouchCall()
	{
		if (--RunningTouchCalls == 0 && FSlateApplication::IsInitialized())
		{
			FSlateApplication::Get().SetCursorPos(FVector2D(CursorBeforeTouchCalls));
		}
	}

	bool FHeldInput::IsCallRunning() const
	{
		if (RunningTouchCalls > 0)
		{
			return true;
		}

		const bool bPointerCallRunning = CallPointerHolds.ContainsByPredicate([](const TWeakPtr<FCallPointerHold>& WeakHold)
		{
			const TSharedPtr<FCallPointerHold> Hold = WeakHold.Pin();
			return Hold.IsValid() && !Hold->bReleased;
		});
		return bPointerCallRunning || TimedAxes.ContainsByPredicate([](const TWeakPtr<FTimedAxisHold>& WeakHold)
		{
			const TSharedPtr<FTimedAxisHold> Hold = WeakHold.Pin();
			return Hold.IsValid() && !Hold->bReleased;
		});
	}

	double FHeldInput::GetSecondsUntilAutoRelease() const
	{
		if (!IsHoldingAnything() || GHeldInputTimeoutSeconds <= 0.0f)
		{
			return 0.0;
		}
		return FMath::Max(0.0, GHeldInputTimeoutSeconds - (FPlatformTime::Seconds() - LastActivityTime));
	}

	bool FHeldInput::TickWatchdog(float /*DeltaTime*/)
	{
		if (!IsHoldingAnything())
		{
			WatchdogHandle.Reset();
			return false;
		}

		if (GHeldInputTimeoutSeconds <= 0.0f || FPlatformTime::Seconds() - LastActivityTime < GHeldInputTimeoutSeconds)
		{
			return true;
		}

		// Releasing everything would cut short a Click, a Drag, a Touch or a timed AnalogInput still running, which ends by itself.
		if (IsCallRunning())
		{
			return true;
		}

		UE_LOGF(LogWidgetExecutor, Display,
			"%d button(s), %d finger(s), %d key(s) and %d axis(es) held for over %gs without a tool call, releasing them",
			MouseButtons.Num(), Touches.Num(), Keys.Num(), Axes.Num(), GHeldInputTimeoutSeconds);

		// Reset first: ReleaseAll would otherwise remove the ticker that is running.
		WatchdogHandle.Reset();
		ReleaseAll();
		return false;
	}
}

FWidgetExecutorPointerResponse UWidgetExecutorSubsystem::MouseMove(const FWidgetExecutorMouseMoveRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("MouseMove");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Reason);
	}

	TSharedPtr<SWidget> Widget;
	TValueOrError<FVector2D, FString> Point = ResolveTargetPoint(Request.Target, Widget, TEXT("Target"));
	if (Point.HasError())
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Point.GetError());
	}

	FSlateApplication& SlateApp = FSlateApplication::Get();
	const FVector2D LastPosition = FVector2D(SlateApp.GetCursorPos());

	// A screen point names no widget, so the one under it is the target for releasing foreign capture.
	if (!Widget.IsValid())
	{
		const FWidgetPath PathUnderPoint = LocatePathAt(Point.GetValue());
		if (PathUnderPoint.IsValid())
		{
			Widget = PathUnderPoint.GetLastWidget();
		}
	}

	// Releases foreign capture only while no button is held, so a held drag keeps going to its captor.
	TUniquePtr<FScopedSlateInputRedirect> InputRedirect;
	if (Widget.IsValid())
	{
		InputRedirect = MakeUnique<FScopedSlateInputRedirect>(Widget.ToSharedRef(), ECaptureRestore::CaptorOnly);
	}

	FInputCaptureLog Log;
	Log.bShowAnimation = Request.bShowAnimation;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendMouseMove(Point.GetValue(), LastPosition, WithHeldKeyboardModifiers(HeldInput, Request.Modifiers.ToModifierKeysState()));
	}
	HeldInput->NoteActivity();

	FWidgetExecutorPointerResponse Response;
	FillPointer(Response, Point.GetValue(), Log, EInputStep::Move);
	return Response;
}

FWidgetExecutorPointerResponse UWidgetExecutorSubsystem::MouseDown(const FWidgetExecutorMouseDownRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("MouseDown");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Reason);
	}

	FSlateApplication& SlateApp = FSlateApplication::Get();
	const FKey Button = ToKey(Request.Button);

	// Ref names the widget pressed. Without one it is whatever lies under ScreenPosition, and looking that up moves the cursor.
	const bool bScreenPoint = Request.Target.Ref.IsNone();
	if (!Request.Target.IsSet())
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref,
			TEXT("Target is required: pass target.ref, or target.screenPosition when no widget is named"));
	}
	const FVector2D CursorBefore = FVector2D(SlateApp.GetCursorPos());
	TSharedPtr<SWidget> Widget;
	TSharedPtr<SWindow> Window;
	FVector2D Point = Request.Target.ScreenPosition;
	if (bScreenPoint)
	{
		if (Point.ContainsNaN())
		{
			return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, TEXT("Target.ScreenPosition must be finite numbers"));
		}

		const FWidgetPath PathUnderPoint = LocatePathAt(Point);
		if (!PathUnderPoint.IsValid())
		{
			SlateApp.SetCursorPos(FVector2D(CursorBefore));
			return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, FString::Printf(
				TEXT("(%g, %g) is not on any window"), Point.X, Point.Y));
		}
		Widget = PathUnderPoint.GetLastWidget();
		Window = PathUnderPoint.GetWindow();
	}
	else
	{
		Widget = ResolveRef(Request.Target.Ref, Reason);
		if (!Widget.IsValid())
		{
			return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Reason);
		}
	}

	// A refusal sends nothing, so it also puts back the cursor the lookup of a screen point moved.
	const auto RefuseHeld = [&SlateApp, &Request, &CursorBefore, bScreenPoint](const FString& Why)
	{
		if (bScreenPoint)
		{
			SlateApp.SetCursorPos(FVector2D(CursorBefore));
		}
		return Refuse<FWidgetExecutorPointerResponse>(TEXT("MouseDown"), Request.Target.Ref, Why);
	};

	/**
	 * A repeat press would drop the captor's capture and un-press an SButton, so it is a no-op for the widget
	 * already holding the button and refused for any other.
	 */
	if (const TOptional<FString> HeldReason = CheckMouseButtonFree(Button))
	{
		const TSharedPtr<FSlateUser> CursorUser = SlateApp.GetCursorUser();
		if (CursorUser.IsValid() && CursorUser->GetCursorCaptor() == Widget)
		{
			FWidgetExecutorPointerResponse Response = RefuseHeld(
				TEXT("the widget already holds this button from an earlier MouseDown, so nothing was sent; MouseUp releases it"));
			Response.ScreenPosition = FVector2D(SlateApp.GetCursorPos());
			return Response;
		}
		return RefuseHeld(HeldReason.GetValue());
	}
	if (const TOptional<FString> HeldElsewhereReason = CheckPointerNotHeldElsewhere(Widget.ToSharedRef()))
	{
		return RefuseHeld(HeldElsewhereReason.GetValue());
	}

	// The widget under a screen point is reached by definition. A named one is aimed at, then hit-tested.
	if (!bScreenPoint)
	{
		TValueOrError<FPointerAim, FString> Aim = AimAt(Widget.ToSharedRef(), Request.Target.NormalizedPosition, TEXT("Target.NormalizedPosition"));
		if (Aim.HasError())
		{
			return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Aim.GetError());
		}

		Point = Aim.GetValue().ScreenPoint;
		Window = Aim.GetValue().Window;
		MovePlatformCursorForPointerInput(Point);
		if (!PointReachesWidget(Widget.ToSharedRef(), Point, Reason))
		{
			return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Reason);
		}
	}

	/**
	 * Releases foreign capture so the press is routed here, once nothing can refuse it any more. The scope ends
	 * with the button down, so it parks the captor until the release and the rest of the gesture hit-tests too.
	 */
	FScopedSlateInputRedirect InputRedirect(Widget.ToSharedRef());

	const FModifierKeysState Modifiers = WithHeldKeyboardModifiers(HeldInput, Request.Modifiers.ToModifierKeysState());

	// Recorded before routing, so a handler calling back into these tools sees the state Slate is about to have.
	HeldInput->MouseButtons.Add(Button);

	// The move refreshes hover and the widget path the press is routed along, as Click does.
	FInputCaptureLog Log;
	Log.bShowAnimation = Request.bShowAnimation;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendMouseMove(Point, FVector2D(SlateApp.GetCursorPos()), Modifiers);
		SendMouseButton(Window.ToSharedRef(), Point, Button, /*bDown*/ true, Modifiers);
	}
	HeldInput->NoteActivity();

	FWidgetExecutorPointerResponse Response;
	FillPointer(Response, Point, Log, EInputStep::Press);
	return Response;
}

FWidgetExecutorPointerResponse UWidgetExecutorSubsystem::MouseUp(const FWidgetExecutorMouseUpRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("MouseUp");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, NAME_None, Reason);
	}

	/**
	 * A release nothing pairs with would still reach widgets, and a hovered button that clicks on release, as menu
	 * entries do, would run. MouseDown's hold can be gone already, ended by ReleaseHeldInput or the hold watchdog.
	 */
	const FKey Button = ToKey(Request.Button);
	if (!HeldInput->MouseButtons.Contains(Button))
	{
		const bool bHeldByAnotherCall = FSlateApplication::Get().GetPressedMouseButtons().Contains(Button);
		return Refuse<FWidgetExecutorPointerResponse>(Tool, NAME_None, FString::Printf(
			TEXT("the %s is not held by MouseDown, so nothing was sent; %s"), *Button.GetDisplayName().ToString(), bHeldByAnotherCall
				? TEXT("a Click, Drag or Touch still running holds it and releases it itself")
				: TEXT("ReleaseHeldInput or the hold watchdog may have released it (see GetInputState)")));
	}

	// Slate routes the release to the captor, or hit-tests under the pointer when nothing holds capture.
	const FVector2D Point = FVector2D(FSlateApplication::Get().GetCursorPos());
	FInputCaptureLog Log;
	Log.bShowAnimation = Request.bShowAnimation;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendMouseButton(nullptr, Point, Button, /*bDown*/ false,
			WithHeldKeyboardModifiers(HeldInput, Request.Modifiers.ToModifierKeysState()));
	}
	HeldInput->MouseButtons.Remove(Button);
	HeldInput->NoteActivity();

	FWidgetExecutorPointerResponse Response;
	FillPointer(Response, Point, Log, EInputStep::Release);
	return Response;
}

namespace UE::WidgetExecutor::Private
{
	/** Why a finger cannot go down now because of the left mouse button, which a finger presses too. Unset when it can. */
	static TOptional<FString> CheckLeftButtonFreeForTouch(const FHeldInput& HeldInput)
	{
		// Ending the finger would also lift a held MouseDown.
		if (HeldInput.MouseButtons.Contains(EKeys::LeftMouseButton))
		{
			return FString(TEXT("MouseDown holds the left button, which a finger shares; call MouseUp first"));
		}

		// The same goes for a left button something else holds, eg: a Drag still running. A finger already down explains it.
		return HeldInput.Touches.IsEmpty() ? CheckMouseButtonFree(EKeys::LeftMouseButton) : TOptional<FString>();
	}

	/** A finger checked and ready to go down. Nothing has been sent yet. */
	struct FPreparedTouch
	{
		int32 TouchIndex = INDEX_NONE;
		FHeldTouch Touch;
		TSharedPtr<SWidget> Widget;
		TSharedPtr<SWindow> Window;
	};

	/**
	 * Runs every check a finger needs before it goes down on Target, and finds the window it lands in. TouchIndex
	 * INDEX_NONE takes the lowest free finger. TakenIndices are the fingers the same call already prepared, and
	 * NamedIndices those its other fingers name, which the lowest free finger leaves to them. TargetName is the
	 * request field Target comes from, for the reason given back.
	 */
	static TValueOrError<FPreparedTouch, FString> PrepareTouch(FHeldInput& HeldInput, const FWidgetExecutorPointerTarget& Target,
		const TCHAR* TargetName, int32 TouchIndex, TConstArrayView<int32> TakenIndices, TConstArrayView<int32> NamedIndices)
	{
		FPreparedTouch Prepared;
		const FTouchUser TouchUser = GetTouchUser();
		Prepared.Touch.DeviceId = TouchUser.DeviceId;
		Prepared.Touch.SlateUserIndex = TouchUser.SlateUserIndex;
		Prepared.Touch.HoldId = HeldInput.MakeTouchHoldId();

		// Slate logs an error when a finger it tracks starts again.
		const auto IsTaken = [&HeldInput, &TakenIndices, &TouchUser](int32 Index)
		{
			return HeldInput.Touches.Contains(Index) || TakenIndices.Contains(Index) || IsFingerInUse(TouchUser.SlateUserIndex, Index);
		};
		if (TouchIndex == INDEX_NONE)
		{
			for (int32 Index = 0; Index <= MaxTouchIndex && Prepared.TouchIndex == INDEX_NONE; ++Index)
			{
				if (!IsTaken(Index) && !NamedIndices.Contains(Index))
				{
					Prepared.TouchIndex = Index;
				}
			}
			if (Prepared.TouchIndex == INDEX_NONE)
			{
				return MakeError(FString(TEXT("every finger is already down; call TouchEnd or ReleaseHeldInput first")));
			}
		}
		else
		{
			if (TOptional<FString> IndexReason = CheckTouchIndex(TouchIndex))
			{
				return MakeError(MoveTemp(IndexReason.GetValue()));
			}
			if (IsTaken(TouchIndex))
			{
				return MakeError(FString::Printf(TEXT("finger %d is already down; call TouchEnd first, or use another TouchIndex"), TouchIndex));
			}
			Prepared.TouchIndex = TouchIndex;
		}

		TValueOrError<FVector2D, FString> Point = ResolveTargetPoint(Target, Prepared.Widget, TargetName);
		if (Point.HasError())
		{
			return MakeError(Point.StealError());
		}
		Prepared.Touch.Position = Point.GetValue();

		if (Prepared.Widget.IsValid())
		{
			Prepared.Window = FSlateApplication::Get().FindWidgetWindow(Prepared.Widget.ToSharedRef());
			if (!Prepared.Window.IsValid())
			{
				return MakeError(FString(TEXT("the widget is not in any window, so there is nothing to send the touch to")));
			}

			FString Reason;
			MovePlatformCursorForPointerInput(Prepared.Touch.Position);
			if (!PointReachesWidget(Prepared.Widget.ToSharedRef(), Prepared.Touch.Position, Reason))
			{
				return MakeError(MoveTemp(Reason));
			}
		}
		else
		{
			// The lookup moves the cursor, so a refusal puts it back.
			const FVector2D CursorBefore = FVector2D(FSlateApplication::Get().GetCursorPos());
			const FWidgetPath PathUnderPoint = LocatePathAt(Prepared.Touch.Position);
			if (!PathUnderPoint.IsValid())
			{
				FSlateApplication::Get().SetCursorPos(FVector2D(CursorBefore));
				return MakeError(FString::Printf(TEXT("(%g, %g) is not on any window"), Prepared.Touch.Position.X, Prepared.Touch.Position.Y));
			}
			Prepared.Window = PathUnderPoint.GetWindow();
		}
		return MakeValue(MoveTemp(Prepared));
	}

	/** Puts a prepared finger down. The caller's log scope collects what it did. */
	static void SendPreparedTouch(FHeldInput& HeldInput, const FPreparedTouch& Prepared)
	{
		// A touch down is hit-tested inside the window it names. The finger captures on its own index, so restoring
		// cursor capture afterwards leaves it intact.
		TUniquePtr<FScopedSlateInputRedirect> InputRedirect;
		if (Prepared.Widget.IsValid())
		{
			InputRedirect = MakeUnique<FScopedSlateInputRedirect>(Prepared.Widget.ToSharedRef());
		}

		// Recorded before routing, so a handler calling back into these tools sees the state Slate is about to have.
		HeldInput.Touches.Add(Prepared.TouchIndex, Prepared.Touch);
		SendTouch(ETouchPhase::Start, Prepared.TouchIndex, Prepared.Touch, Prepared.Touch.Position, Prepared.Window);
	}
}

FWidgetExecutorPointerResponse UWidgetExecutorSubsystem::TouchStart(const FWidgetExecutorTouchRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("TouchStart");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Reason);
	}

	if (const TOptional<FString> ButtonReason = CheckLeftButtonFreeForTouch(*HeldInput))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, ButtonReason.GetValue());
	}

	// Checked here, since the finger a step tool names must be the one TouchMove and TouchEnd name after it.
	if (const TOptional<FString> IndexReason = CheckTouchIndex(Request.TouchIndex))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, IndexReason.GetValue());
	}

	const TValueOrError<FPreparedTouch, FString> Prepared = PrepareTouch(*HeldInput, Request.Target, TEXT("Target"), Request.TouchIndex,
		TConstArrayView<int32>(), TConstArrayView<int32>());
	if (Prepared.HasError())
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Prepared.GetError());
	}

	FInputCaptureLog Log;
	Log.bShowAnimation = Request.bShowAnimation;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendPreparedTouch(*HeldInput, Prepared.GetValue());
	}
	HeldInput->NoteActivity();

	FWidgetExecutorPointerResponse Response;
	FillPointer(Response, Prepared.GetValue().Touch.Position, Log, EInputStep::Press);
	return Response;
}

FWidgetExecutorPointerResponse UWidgetExecutorSubsystem::TouchMove(const FWidgetExecutorTouchRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("TouchMove");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Reason);
	}

	FHeldTouch* Touch = HeldInput->Touches.Find(Request.TouchIndex);
	if (Touch == nullptr)
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, FString::Printf(
			TEXT("finger %d is not down; call TouchStart first"), Request.TouchIndex));
	}

	TSharedPtr<SWidget> Widget;
	TValueOrError<FVector2D, FString> Point = ResolveTargetPoint(Request.Target, Widget, TEXT("Target"));
	if (Point.HasError())
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, Request.Target.Ref, Point.GetError());
	}

	const FVector2D LastPosition = Touch->Position;
	Touch->Position = Point.GetValue();
	FInputCaptureLog Log;
	Log.bShowAnimation = Request.bShowAnimation;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendTouch(ETouchPhase::Move, Request.TouchIndex, *Touch, LastPosition);
	}
	HeldInput->NoteActivity();

	FWidgetExecutorPointerResponse Response;
	FillPointer(Response, Point.GetValue(), Log, EInputStep::Move);
	return Response;
}

FWidgetExecutorPointerResponse UWidgetExecutorSubsystem::TouchEnd(const FWidgetExecutorTouchEndRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("TouchEnd");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, NAME_None, Reason);
	}

	// An unpaired end would still lift the left button, ending any held MouseDown.
	FHeldTouch Touch;
	if (!HeldInput->Touches.RemoveAndCopyValue(Request.TouchIndex, Touch))
	{
		return Refuse<FWidgetExecutorPointerResponse>(Tool, NAME_None, FString::Printf(
			TEXT("finger %d is not down; call TouchStart first"), Request.TouchIndex));
	}

	FInputCaptureLog Log;
	Log.bShowAnimation = Request.bShowAnimation;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendTouch(ETouchPhase::End, Request.TouchIndex, Touch, Touch.Position);
	}
	HeldInput->NoteActivity();

	FWidgetExecutorPointerResponse Response;
	FillPointer(Response, Touch.Position, Log, EInputStep::Release);
	return Response;
}

namespace UE::WidgetExecutor::Private
{
	/** A Touch call in flight: its fingers went down with the call, then travel and lift over later frames. */
	struct FTouchGestureState
	{
		struct FFinger
		{
			int32 TouchIndex = INDEX_NONE;
			uint32 HoldId = 0;
			FVector2D StartPoint = FVector2D::ZeroVector;

			/** Where the finger was last sent, which between two steps of a timed travel is neither of them. */
			FVector2D LastPoint = FVector2D::ZeroVector;

			/** Every position after the touch down, the lift point last. As many as the other fingers have, so all arrive together. */
			TArray<FVector2D> Steps;
		};

		TArray<FFinger> Fingers;
		int32 NumSteps = 0;
		int32 NextStep = 0;

		double PressDurationSeconds = 0.0;
		double TravelDurationSeconds = 0.0;
		double ReleaseDurationSeconds = 0.0;
		double PressTime = 0.0;
		double TravelStartTime = 0.0;
		double ArrivalTime = 0.0;
		bool bTravelStarted = false;

		/** What the gesture's input did, collected over the frames it spans. */
		FInputCaptureLog Log;
		TWeakPtr<FHeldInput> HeldInput;

		/** Set once the call counts as running for the held-input watchdog, until the state is destroyed. */
		bool bCountedAsRunning = false;

		/**
		 * Ends the call for FHeldInput once its fingers have lifted. The cursor, which followed the fingers so Slate
		 * finds the window a touch is in, then goes back where a person had it, unless another Touch is still running.
		 */
		void EndCall(FHeldInput& Held)
		{
			if (bCountedAsRunning)
			{
				bCountedAsRunning = false;
				Held.EndTouchCall();
			}
		}

		/** Cancelling drops the gesture mid-way, which must still lift its fingers. */
		~FTouchGestureState()
		{
			const TSharedPtr<FHeldInput> Held = HeldInput.Pin();
			if (!Held.IsValid())
			{
				return;
			}
			if (FSlateApplication::IsInitialized())
			{
				// Under the gesture's own log, so the lifts draw their animation and are not counted for a call that cancelled it.
				{
					FScopedInputCaptureLog LogScope(Log);
					LiftFingers(*Held);
				}

				// With no finger left, input from an application in the background stops counting, as after TouchEnd.
				Held->NoteActivity();
			}
			EndCall(*Held);
		}

		/** The finger's own hold, or null once something lifted it, eg: TouchEnd or ReleaseHeldInput. A later hold on its index is not it. */
		static FHeldTouch* FindOwnTouch(FHeldInput& Held, const FFinger& Finger)
		{
			FHeldTouch* Touch = Held.Touches.Find(Finger.TouchIndex);
			return Touch != nullptr && Touch->HoldId == Finger.HoldId ? Touch : nullptr;
		}

		bool AreFingersDown(FHeldInput& Held) const
		{
			return !Fingers.ContainsByPredicate([&Held](const FFinger& Finger) { return FindOwnTouch(Held, Finger) == nullptr; });
		}

		/**
		 * Moves every finger to its position Part of the way from step StepIndex - 1 to step StepIndex. Stops as soon
		 * as a finger is found lifted, eg: by a handler of one of these moves, since the gesture ends there.
		 */
		void MoveFingers(FHeldInput& Held, int32 StepIndex, double Part)
		{
			for (FFinger& Finger : Fingers)
			{
				FHeldTouch* Touch = FindOwnTouch(Held, Finger);
				if (Touch == nullptr)
				{
					return;
				}

				const FVector2D From = StepIndex == 0 ? Finger.StartPoint : Finger.Steps[StepIndex - 1];
				const FVector2D NewPosition = FMath::Lerp(From, Finger.Steps[StepIndex], Part);

				// A finger that stays where it is sends nothing, as one held still on a screen.
				if (NewPosition != Touch->Position)
				{
					const FVector2D LastPosition = Touch->Position;
					Touch->Position = NewPosition;
					Finger.LastPoint = NewPosition;
					SendTouch(ETouchPhase::Move, Finger.TouchIndex, *Touch, LastPosition);

					// A handler of the move may have lifted this finger or another, which Touch no longer points at.
					if (!AreFingersDown(Held))
					{
						return;
					}
				}
			}
		}

		void LiftFingers(FHeldInput& Held) const
		{
			for (const FFinger& Finger : Fingers)
			{
				if (FindOwnTouch(Held, Finger) != nullptr)
				{
					FHeldTouch Touch;
					Held.Touches.RemoveAndCopyValue(Finger.TouchIndex, Touch);
					SendTouch(ETouchPhase::End, Finger.TouchIndex, Touch, Touch.Position);
				}
			}
		}
	};

	/**
	 * Count positions along the path from Start through Points. Every point is reached exactly, in order, as a Drag
	 * reaches its waypoints, and its leg gets a share of the positions in proportion to its length. Count is at
	 * least the number of points.
	 */
	static void SamplePath(const FVector2D& Start, TConstArrayView<FVector2D> Points, int32 Count, TArray<FVector2D>& OutSteps)
	{
		OutSteps.Reset(Count);
		if (Points.IsEmpty())
		{
			OutSteps.Init(Start, Count);
			return;
		}

		double TotalLength = 0.0;
		FVector2D Previous = Start;
		for (const FVector2D& Point : Points)
		{
			TotalLength += FVector2D::Distance(Previous, Point);
			Previous = Point;
		}

		double LengthSoFar = 0.0;
		int32 StepsSoFar = 0;
		FVector2D From = Start;
		for (int32 PointIndex = 0; PointIndex < Points.Num(); ++PointIndex)
		{
			const FVector2D& Point = Points[PointIndex];
			LengthSoFar += FVector2D::Distance(From, Point);

			// The step this leg ends on: its share of Count by length, with a step of its own and one left for each leg after it.
			const int32 LegsAfter = Points.Num() - 1 - PointIndex;
			const double Share = TotalLength > 0.0 ? LengthSoFar / TotalLength : static_cast<double>(PointIndex + 1) / Points.Num();
			const int32 LegEndStep = LegsAfter == 0 ? Count : FMath::Clamp(FMath::RoundToInt32(Share * Count), StepsSoFar + 1, Count - LegsAfter);
			const int32 LegSteps = LegEndStep - StepsSoFar;
			for (int32 Step = 1; Step <= LegSteps; ++Step)
			{
				OutSteps.Add(Step == LegSteps ? Point : FMath::Lerp(From, Point, static_cast<double>(Step) / LegSteps));
			}
			StepsSoFar = LegEndStep;
			From = Point;
		}
	}
}

int32 UWidgetExecutorSubsystem::StartTouch(const FWidgetExecutorTouchGestureRequest& Request, FOnPointerResolved OnResolved)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("Touch");
	OnResolved = CountElapsedFrames<FOnPointerResolved, FWidgetExecutorPointerResponse>(MoveTemp(OnResolved), PostSlateTickRunner);
	const FName FirstRef = Request.Fingers.IsEmpty() ? FName() : Request.Fingers[0].Start.Ref;
	auto RefuseNow = [&OnResolved](FName Target, const FString& Reason)
	{
		OnResolved.ExecuteIfBound(Refuse<FWidgetExecutorPointerResponse>(Tool, Target, Reason));
		return INDEX_NONE;
	};

	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return RefuseNow(FirstRef, Reason);
	}
	if (!PostSlateTickRunner.IsValid())
	{
		return RefuseNow(FirstRef, TEXT("the Widget Executor subsystem is not running"));
	}

	constexpr int32 MaxFingers = MaxTouchIndex + 1;
	if (Request.Fingers.IsEmpty() || Request.Fingers.Num() > MaxFingers)
	{
		return RefuseNow(FirstRef, FString::Printf(TEXT("Fingers is required: pass 1 to %d fingers, each with a Start"), MaxFingers));
	}

	if (const TOptional<FString> DurationReason =
			CheckGestureDurations(Request.PressDurationSeconds, Request.TravelDurationSeconds, Request.ReleaseDurationSeconds))
	{
		return RefuseNow(FirstRef, DurationReason.GetValue());
	}

	if (const TOptional<FString> ButtonReason = CheckLeftButtonFreeForTouch(*HeldInput))
	{
		return RefuseNow(FirstRef, ButtonReason.GetValue());
	}

	// Every finger is checked before any goes down, so a refusal for the third finger has not sent the first two.
	// A finger's own longest path sets how many steps all of them take, so they arrive together.
	const TSharedRef<FTouchGestureState> State = MakeShared<FTouchGestureState>();
	TArray<FPreparedTouch, TInlineAllocator<MaxFingers>> PreparedTouches;
	TArray<int32, TInlineAllocator<MaxFingers>> TakenIndices;
	TArray<TArray<FVector2D>, TInlineAllocator<MaxFingers>> Paths;

	// The indices the request names, which a finger left to take the lowest free one must leave to them, whatever their order.
	TArray<int32, TInlineAllocator<MaxFingers>> NamedIndices;
	for (const FWidgetExecutorTouchFinger& Finger : Request.Fingers)
	{
		if (Finger.TouchIndex != INDEX_NONE)
		{
			NamedIndices.Add(Finger.TouchIndex);
		}
	}

	// Looking up a finger on a screen point moves the cursor, which a refusal for a later finger puts back.
	const FVector2D CursorBefore = FVector2D(FSlateApplication::Get().GetCursorPos());
	for (int32 FingerNumber = 0; FingerNumber < Request.Fingers.Num(); ++FingerNumber)
	{
		const FWidgetExecutorTouchFinger& Finger = Request.Fingers[FingerNumber];
		auto RefuseFinger = [&RefuseNow, &CursorBefore, FingerNumber](FName Target, const FString& Why)
		{
			FSlateApplication::Get().SetCursorPos(FVector2D(CursorBefore));
			return RefuseNow(Target, FString::Printf(TEXT("finger %d of the request: %s"), FingerNumber, *Why));
		};

		if (!Finger.Start.IsSet())
		{
			return RefuseFinger(Finger.Start.Ref, TEXT("Start is required: pass start.ref, or start.screenPosition when no widget is named"));
		}
		if (const TOptional<FString> PathReason = CheckGesturePath(Finger.Waypoints, Finger.MoveBy))
		{
			return RefuseFinger(Finger.Start.Ref, PathReason.GetValue());
		}

		TValueOrError<FPreparedTouch, FString> Prepared =
			PrepareTouch(*HeldInput, Finger.Start, TEXT("Start"), Finger.TouchIndex, TakenIndices, NamedIndices);
		if (Prepared.HasError())
		{
			return RefuseFinger(Finger.Start.Ref, Prepared.GetError());
		}

		// As for Drag: waypoints are offsets from the touch down point, then the end widget or MoveBy when there is one.
		const FVector2D StartPoint = Prepared.GetValue().Touch.Position;
		TArray<FVector2D>& Path = Paths.AddDefaulted_GetRef();
		Path.Reserve(Finger.Waypoints.Num() + 1);
		for (const FVector2D& Waypoint : Finger.Waypoints)
		{
			Path.Add(StartPoint + Waypoint);
		}
		if (Finger.End.IsSet())
		{
			const TValueOrError<FPointerAim, FString> EndAim = AimAtTarget(Finger.End, TEXT("End"));
			if (EndAim.HasError())
			{
				return RefuseFinger(Finger.End.Ref, EndAim.GetError());
			}

			// As for the drop target of a Drag: a widget covered or clipped where the finger lifts would leave the lift to
			// whatever is over it, while the response read as a success.
			const FVector2D EndPoint = EndAim.GetValue().ScreenPoint + Finger.MoveBy;
			FString EndReason;
			MovePlatformCursorForPointerInput(EndPoint);
			if (!PointReachesWidget(EndAim.GetValue().Widget, EndPoint, EndReason))
			{
				return RefuseFinger(Finger.End.Ref, FString::Printf(TEXT("target unreachable: %s"), *EndReason));
			}
			Path.Add(EndPoint);
		}
		else if (!Finger.MoveBy.IsZero())
		{
			Path.Add(StartPoint + Finger.MoveBy);
		}

		if (!Path.IsEmpty() && !IsPointOnAnyWindow(Path.Last()))
		{
			return RefuseFinger(Finger.Start.Ref, FString::Printf(
				TEXT("destination (%g, %g) is not on any window; the waypoints or MoveBy took the finger off-screen"), Path.Last().X, Path.Last().Y));
		}

		int32 FingerSteps = 0;
		FVector2D LegStart = StartPoint;
		for (const FVector2D& LegEnd : Path)
		{
			FingerSteps += GetGestureLegStepCount(LegStart, LegEnd);
			LegStart = LegEnd;
		}
		State->NumSteps = FMath::Max(State->NumSteps, FingerSteps);

		FTouchGestureState::FFinger& StateFinger = State->Fingers.AddDefaulted_GetRef();
		StateFinger.TouchIndex = Prepared.GetValue().TouchIndex;
		StateFinger.HoldId = Prepared.GetValue().Touch.HoldId;
		StateFinger.StartPoint = StartPoint;
		StateFinger.LastPoint = StartPoint;
		TakenIndices.Add(StateFinger.TouchIndex);
		PreparedTouches.Add(Prepared.StealValue());
	}

	for (int32 FingerNumber = 0; FingerNumber < State->Fingers.Num(); ++FingerNumber)
	{
		SamplePath(State->Fingers[FingerNumber].StartPoint, Paths[FingerNumber], State->NumSteps, State->Fingers[FingerNumber].Steps);
	}

	State->PressDurationSeconds = Request.PressDurationSeconds;
	State->TravelDurationSeconds = Request.TravelDurationSeconds;
	State->ReleaseDurationSeconds = Request.ReleaseDurationSeconds;
	State->Log.bShowAnimation = Request.bShowAnimation;
	State->HeldInput = HeldInput;
	HeldInput->BeginTouchCall(CursorBefore);
	State->bCountedAsRunning = true;
	{
		FScopedInputCaptureLog LogScope(State->Log);
		for (int32 FingerNumber = 0; FingerNumber < PreparedTouches.Num(); ++FingerNumber)
		{
			// A handler of an earlier finger of this call may have lifted it, eg: through ReleaseHeldInput, or put a finger
			// down on this index since it was checked. The gesture then ends on its first step as for a finger lifted, so
			// the fingers left stay up, and Slate never sees one start twice.
			const FPreparedTouch& Prepared = PreparedTouches[FingerNumber];
			const bool bEarlierFingersAreDown = !TConstArrayView<FTouchGestureState::FFinger>(State->Fingers.GetData(), FingerNumber)
				.ContainsByPredicate([this](const FTouchGestureState::FFinger& Finger)
				{
					return FTouchGestureState::FindOwnTouch(*HeldInput, Finger) == nullptr;
				});
			if (!bEarlierFingersAreDown || HeldInput->Touches.Contains(Prepared.TouchIndex)
				|| IsFingerInUse(Prepared.Touch.SlateUserIndex, Prepared.TouchIndex))
			{
				break;
			}
			SendPreparedTouch(*HeldInput, Prepared);
		}
	}
	HeldInput->NoteActivity();
	State->PressTime = FPlatformTime::Seconds();
	State->ArrivalTime = State->PressTime;

	// Destroying State, on cancel or shutdown, lifts the fingers.
	return PostSlateTickRunner->Add([State, OnResolved = MoveTemp(OnResolved)]
	{
		const TSharedPtr<FHeldInput> Held = State->HeldInput.Pin();
		if (!FSlateApplication::IsInitialized() || !Held.IsValid())
		{
			// The fingers went down, so this is no refusal.
			FWidgetExecutorPointerResponse Interrupted;
			Interrupted.Result = EWidgetExecutorInputResult::Unhandled;
			Interrupted.ErrorMessage = FText::AsCultureInvariant(TEXT("Slate shut down during the touch"));
			OnResolved.ExecuteIfBound(Interrupted);
			return true;
		}

		const auto Resolve = [&State, &OnResolved](const TCHAR* EarlyEnd)
		{
			FWidgetExecutorPointerResponse Response;
			FillPointer(Response, State->Fingers[0].LastPoint, State->Log, EInputStep::Press);
			if (EarlyEnd != nullptr)
			{
				Response.ErrorMessage = FText::AsCultureInvariant(EarlyEnd);
			}
			OnResolved.ExecuteIfBound(Response);
		};

		FScopedInputCaptureLog LogScope(State->Log);

		// TouchEnd, ReleaseHeldInput or the end of a game world lifted a finger, so the gesture ends there with the others.
		if (!State->AreFingersDown(*Held))
		{
			State->LiftFingers(*Held);
			State->EndCall(*Held);
			Resolve(TEXT("A finger was lifted before the gesture ended, by TouchEnd, ReleaseHeldInput or the end of a game world."));
			return true;
		}

		const double Now = FPlatformTime::Seconds();
		if (!State->bTravelStarted)
		{
			if (Now < State->PressTime + State->PressDurationSeconds)
			{
				return false;
			}
			State->bTravelStarted = true;
			State->TravelStartTime = Now;

			// Fingers that stay in place arrive at once, so the release wait follows the press wait as it follows a travel.
			if (State->NumSteps == 0)
			{
				State->ArrivalTime = Now;
			}
		}

		if (State->NextStep < State->NumSteps)
		{
			if (State->TravelDurationSeconds <= 0.0)
			{
				State->MoveFingers(*Held, State->NextStep++, 1.0);
			}
			else
			{
				// As for Drag: timed travel moves by the clock, and still sends every step the clock passed.
				const double Progress = FMath::Min((Now - State->TravelStartTime) / State->TravelDurationSeconds, 1.0) * State->NumSteps;
				const int32 ReachedStep = FMath::Min(FMath::FloorToInt32(Progress), State->NumSteps);
				while (State->NextStep < ReachedStep && State->AreFingersDown(*Held))
				{
					State->MoveFingers(*Held, State->NextStep++, 1.0);
				}

				const double PartOfNextStep = Progress - ReachedStep;
				if (State->NextStep < State->NumSteps && PartOfNextStep > 0.0 && State->AreFingersDown(*Held))
				{
					State->MoveFingers(*Held, State->NextStep, PartOfNextStep);
				}
			}

			Held->NoteActivity();
			if (State->NextStep == State->NumSteps)
			{
				State->ArrivalTime = Now;
			}
			return false;
		}

		// Lifted a frame after the touch down or the last move at the earliest, as fingers on a screen are.
		if (Now < State->ArrivalTime + State->ReleaseDurationSeconds)
		{
			return false;
		}

		State->LiftFingers(*Held);
		Held->NoteActivity();
		State->EndCall(*Held);
		Resolve(nullptr);
		return true;
	});
}

FWidgetExecutorInputResponse UWidgetExecutorSubsystem::KeyDown(const FWidgetExecutorKeyRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("KeyDown");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Reason);
	}

	TValueOrError<FResolvedKey, FString> Key = ResolveKey(Request.Key, Request.UserIndex);
	if (Key.HasError())
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Key.GetError());
	}

	// The key follows in this call, unlike PressKey's, which waits a frame for a widget still passing focus on.
	const TValueOrError<FFocusedInputTarget, FString> Target = FocusInputTarget(Request.Ref, Key.GetValue().SlateUserIndex,
		Key.GetValue().Key.IsGamepadKey());
	if (Target.HasError())
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Target.GetError());
	}

	/**
	 * Pressing a key already held is what the OS auto-repeat does. Recorded before routing, so a modifier's own
	 * press reports it down, as a keyboard's does.
	 */
	const bool bRepeat = FHeldInput::FindKey(HeldInput->Keys, Key.GetValue()) != INDEX_NONE;
	HeldInput->HoldKey(Key.GetValue());

	FInputCaptureLog Log;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendKey(HeldInput->WithHeldModifiers(Key.GetValue()), /*bDown*/ true, bRepeat);
	}
	FWidgetExecutorInputResponse Response;
	Log.Fill(Response, EInputStep::Key);
	HeldInput->NoteActivity();
	return Response;
}

FWidgetExecutorInputResponse UWidgetExecutorSubsystem::KeyUp(const FWidgetExecutorKeyRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("KeyUp");
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Reason);
	}

	TValueOrError<FResolvedKey, FString> Key = ResolveKey(Request.Key, Request.UserIndex);
	if (Key.HasError())
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Key.GetError());
	}

	// A release nothing pairs with is not sent, and moves no focus either.
	if (FHeldInput::FindKey(HeldInput->Keys, Key.GetValue()) == INDEX_NONE)
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, FString::Printf(
			TEXT("'%s' is not held by KeyDown or PressKey for this user, so nothing was sent; ReleaseHeldInput or the hold watchdog ")
			TEXT("may have released it (see GetInputState)"), *Request.Key));
	}

	// A widget that does not take focus or is behind a modal window refuses the call with the key still held. Without
	// Ref nothing is checked, so a key held before the modal window opened can always be released.
	if (!Request.Ref.IsNone())
	{
		const TValueOrError<FFocusedInputTarget, FString> Target = FocusInputTarget(Request.Ref, Key.GetValue().SlateUserIndex,
			Key.GetValue().Key.IsGamepadKey());
		if (Target.HasError())
		{
			return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Target.GetError());
		}
	}

	// Forgotten before routing, so a modifier's own release reports it up. A handler of the focus moving may have
	// released it since. One that pressed it again gets that hold released: the request names a key, not a hold.
	if (!HeldInput->ForgetKey(Key.GetValue()))
	{
		return Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, FString::Printf(
			TEXT("'%s' was released while the widget took focus, so no second release was sent"), *Request.Key));
	}

	FInputCaptureLog Log;
	{
		FScopedInputCaptureLog LogScope(Log);
		SendKey(HeldInput->WithHeldModifiers(Key.GetValue()), /*bDown*/ false);
	}
	FWidgetExecutorInputResponse Response;
	Log.Fill(Response, EInputStep::KeyUp);
	HeldInput->NoteActivity();
	return Response;
}

int32 UWidgetExecutorSubsystem::StartAnalogInput(const FWidgetExecutorAnalogInputRequest& Request, FOnInputResolved OnResolved)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("AnalogInput");
	OnResolved = CountElapsedFrames<FOnInputResolved, FWidgetExecutorInputResponse>(MoveTemp(OnResolved), PostSlateTickRunner);
	auto RefuseNow = [&Request, &OnResolved](const FString& Reason)
	{
		OnResolved.ExecuteIfBound(Refuse<FWidgetExecutorInputResponse>(Tool, Request.Ref, Reason));
		return INDEX_NONE;
	};

	FString Reason;
	if (!IsSlateRunning(Reason))
	{
		return RefuseNow(Reason);
	}
	if (!HeldInput.IsValid() || !PostSlateTickRunner.IsValid())
	{
		return RefuseNow(TEXT("the Widget Executor subsystem is not running"));
	}

	if (const TOptional<FString> DurationReason = CheckSecondsInRange(TEXT("DurationSeconds"), Request.DurationSeconds))
	{
		return RefuseNow(DurationReason.GetValue());
	}
	if (!FMath::IsFinite(Request.Value))
	{
		return RefuseNow(TEXT("Value must be a finite number"));
	}

	TValueOrError<FResolvedKey, FString> ResolvedAxis = ResolveKey(Request.Key, Request.UserIndex);
	if (ResolvedAxis.HasError())
	{
		return RefuseNow(ResolvedAxis.GetError());
	}

	const FResolvedKey& Axis = ResolvedAxis.GetValue();

	// A single value only describes a one-dimensional axis. Paired keys such as Gamepad_Left2D are driven through their X and Y keys.
	if (!Axis.Key.IsAxis1D())
	{
		return RefuseNow(FString::Printf(TEXT("'%s' is not a 1D axis; use an axis key such as Gamepad_LeftX"), *Request.Key));
	}
	if (Axis.HasModifiers())
	{
		return RefuseNow(FString::Printf(TEXT("modifier prefixes are not supported for an axis ('%s')"), *Request.Key));
	}

	// Before anything is sent, the 0 ending a hold still running included.
	TValueOrError<FFocusedInputTarget, FString> Target = FocusInputTarget(Request.Ref, Axis.SlateUserIndex, Axis.Key.IsGamepadKey());
	if (Target.HasError())
	{
		return RefuseNow(Target.GetError());
	}

	const TSharedRef<FTimedAxisHold> Hold = MakeShared<FTimedAxisHold>();
	Hold->Axis = Axis;
	Hold->Value = Request.Value;
	Hold->DurationSeconds = Request.DurationSeconds;
	Hold->Target = Target.GetValue();

	/**
	 * Without Ref the first value goes out now. With one it waits for the next frame, as Type does, so a widget that
	 * finishes taking focus on a later frame gets it.
	 */
	if (!Hold->Target.Widget.IsSet() && BeginAxisHold(Hold, *HeldInput))
	{
		FWidgetExecutorInputResponse Response;
		Hold->Log.Fill(Response, EInputStep::Analog);
		OnResolved.ExecuteIfBound(Response);
		return INDEX_NONE;
	}

	// Resent every frame, as a held stick is, since analog navigation repeats off the stream of events.
	return PostSlateTickRunner->Add([Hold, WeakHeldInput = HeldInput.ToWeakPtr(), Ref = Request.Ref, OnResolved = MoveTemp(OnResolved)]
	{
		const TSharedPtr<FHeldInput> Held = WeakHeldInput.Pin();
		if (!Held.IsValid() || !FSlateApplication::IsInitialized())
		{
			if (!Hold->bStarted)
			{
				OnResolved.ExecuteIfBound(Refuse<FWidgetExecutorInputResponse>(Tool, Ref, TEXT("Slate shut down before the axis value was sent")));
				return true;
			}

			// The value was sent, so this is no refusal.
			Hold->bReleased = true;
			FWidgetExecutorInputResponse Interrupted;
			Interrupted.Result = EWidgetExecutorInputResult::Unhandled;
			Interrupted.ErrorMessage = FText::AsCultureInvariant(TEXT("Slate shut down during the hold"));
			OnResolved.ExecuteIfBound(Interrupted);
			return true;
		}

		if (!Hold->bStarted)
		{
			if (const TOptional<FString> LostReason = Hold->Target.CheckStillFocused())
			{
				OnResolved.ExecuteIfBound(Refuse<FWidgetExecutorInputResponse>(Tool, Ref, LostReason.GetValue()));
				return true;
			}
			if (!BeginAxisHold(Hold, *Held))
			{
				return false;
			}

			FWidgetExecutorInputResponse Response;
			Hold->Log.Fill(Response, EInputStep::Analog);
			OnResolved.ExecuteIfBound(Response);
			return true;
		}

		if (!Hold->bReleased && FPlatformTime::Seconds() < Hold->EndTime)
		{
			FScopedInputCaptureLog LogScope(Hold->Log);
			SendAnalog(Hold->Axis, Hold->Value);
			return false;
		}

		Hold->Release();

		FWidgetExecutorInputResponse Response;
		Hold->Log.Fill(Response, EInputStep::Analog);
		OnResolved.ExecuteIfBound(Response);
		return true;
	});
}

FWidgetExecutorInputStateResponse UWidgetExecutorSubsystem::GetInputState() const
{
	using namespace UE::WidgetExecutor::Private;

	FWidgetExecutorInputStateResponse Response;
	FString Reason;
	if (!IsReady(HeldInput, Reason))
	{
		Response.ErrorMessage = FText::AsCultureInvariant(Reason);
		return Response;
	}

	FSlateApplication& SlateApp = FSlateApplication::Get();
	Response.bSuccess = true;
	Response.bHoldsInput = HeldInput->IsHoldingAnything();
	Response.SecondsUntilAutoRelease = HeldInput->GetSecondsUntilAutoRelease();
	Response.CursorPosition = FVector2D(SlateApp.GetCursorPos());

	// From Slate rather than the tracker, so a button the user or a running Drag holds shows up too.
	const TSet<FKey>& PressedButtons = SlateApp.GetPressedMouseButtons();
	for (const EWidgetExecutorMouseButton Button : { EWidgetExecutorMouseButton::Left, EWidgetExecutorMouseButton::Right,
		EWidgetExecutorMouseButton::Middle, EWidgetExecutorMouseButton::Thumb1, EWidgetExecutorMouseButton::Thumb2 })
	{
		const FKey ButtonKey = ToKey(Button);
		if (PressedButtons.Contains(ButtonKey))
		{
			FWidgetExecutorHeldMouseButton& Held = Response.MouseButtons.AddDefaulted_GetRef();
			Held.Button = Button;
			Held.bHeldByMouseDown = HeldInput->MouseButtons.Contains(ButtonKey);
		}
	}

	if (const TSharedPtr<FSlateUser> CursorUser = SlateApp.GetCursorUser())
	{
		Response.MouseCaptor = MakeWidgetRecipient(CursorUser->GetCursorCaptor());
	}

	Response.Touches.Reserve(HeldInput->Touches.Num());
	for (const TPair<int32, FHeldTouch>& Finger : HeldInput->Touches)
	{
		FWidgetExecutorHeldTouch& Held = Response.Touches.AddDefaulted_GetRef();
		Held.TouchIndex = Finger.Key;
		Held.UserIndex = Finger.Value.SlateUserIndex;
		Held.ScreenPosition = Finger.Value.Position;
	}

	Response.Keys.Reserve(HeldInput->Keys.Num());
	for (const FResolvedKey& Key : HeldInput->Keys)
	{
		FWidgetExecutorHeldKey& Held = Response.Keys.AddDefaulted_GetRef();
		Held.Key = Key.Key.ToString();
		Held.UserIndex = Key.SlateUserIndex;
		Held.bGamepad = Key.Key.IsGamepadKey();
	}

	for (const FHeldAxis& Axis : HeldInput->Axes)
	{
		FWidgetExecutorHeldAxis& Held = Response.Axes.AddDefaulted_GetRef();
		Held.Key = Axis.Axis.Key.ToString();
		Held.UserIndex = Axis.Axis.SlateUserIndex;
		Held.Value = Axis.Value;
	}

	const double Now = FPlatformTime::Seconds();
	for (const TWeakPtr<FTimedAxisHold>& WeakHold : HeldInput->TimedAxes)
	{
		const TSharedPtr<FTimedAxisHold> Hold = WeakHold.Pin();
		if (Hold.IsValid() && !Hold->bReleased)
		{
			FWidgetExecutorHeldAxis& Held = Response.Axes.AddDefaulted_GetRef();
			Held.Key = Hold->Axis.Key.ToString();
			Held.UserIndex = Hold->Axis.SlateUserIndex;
			Held.Value = Hold->Value;
			Held.SecondsRemaining = FMath::Max(0.0, Hold->EndTime - Now);
			Response.bHoldsInput = true;
		}
	}

	SlateApp.ForEachUser([&Response](FSlateUser& User)
	{
		FWidgetExecutorUserFocus& Focus = Response.Users.AddDefaulted_GetRef();
		Focus.UserIndex = User.GetUserIndex();
		Focus.FocusedWidget = MakeWidgetRecipient(User.GetFocusedWidget());
	});

	Response.PendingActionCount = (PostSlateTickRunner.IsValid() ? PostSlateTickRunner->NumPending() : 0)
		+ (SelectOptionRunner.IsValid() ? SelectOptionRunner->NumPending() : 0);
	return Response;
}

FWidgetExecutorReleaseHeldInputResponse UWidgetExecutorSubsystem::ReleaseHeldInput()
{
	FWidgetExecutorReleaseHeldInputResponse Response;
	if (!HeldInput.IsValid())
	{
		Response.ErrorMessage = FText::AsCultureInvariant(TEXT("the Widget Executor subsystem is not running"));
		return Response;
	}

	Response.bSuccess = true;
	Response.ReleasedCount = HeldInput->ReleaseAll();
	return Response;
}
