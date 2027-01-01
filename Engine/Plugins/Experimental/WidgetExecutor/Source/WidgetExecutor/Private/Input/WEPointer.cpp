// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Input/WEPointer.h"
#include "Application/SlateApplicationBase.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "Input/Events.h"
#include "Input/WEInputCapture.h"
#include "Layout/WidgetPath.h"
#include "Math/UnrealMathUtility.h"
#include "Query/WEReachability.h"
#include "Templates/UnrealTemplate.h"
#include "WECommon.h"
#include "WETypes.h"
#include "Widgets/SWidget.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetExecutor::Private
{
	void FillPointer(FWidgetExecutorPointerResponse& Response, const FVector2D& Point, const FInputCaptureLog& Log, EInputStep PrimaryStep)
	{
		Log.Fill(Response, PrimaryStep);
		Response.ScreenPosition = Point;
	}

	TValueOrError<FPointerAim, FString> AimAt(const TSharedRef<SWidget>& Widget, const FWidgetExecutorNormalizedPoint& Position,
		const TCHAR* PositionName)
	{
		FString Reason;
		if (!IsNormalizedPoint(Position, PositionName, Reason))
		{
			return MakeError(MoveTemp(Reason));
		}

		const TSharedPtr<SWindow> Window = FSlateApplication::Get().FindWidgetWindow(Widget);
		if (!Window.IsValid())
		{
			return MakeError(FString(TEXT("the widget is not in any window, so there is nothing to send the event to")));
		}

		return MakeValue(FPointerAim{ Widget, Window.ToSharedRef(), WidgetScreenPointAt(*Widget, Position) });
	}

	TValueOrError<FPointerAim, FString> AimAtTarget(const FWidgetExecutorPointerTarget& Target, const TCHAR* TargetName, int32 UserIndex)
	{
		if (!Target.Ref.IsNone())
		{
			FString Reason;
			const TSharedPtr<SWidget> Widget = ResolveRef(Target.Ref, Reason);
			if (!Widget.IsValid())
			{
				return MakeError(MoveTemp(Reason));
			}

			const FString PositionName = FString::Printf(TEXT("%s.NormalizedPosition"), TargetName);
			return AimAt(Widget.ToSharedRef(), Target.NormalizedPosition, *PositionName);
		}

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

		// A screen point names no widget, so the one under it is the target.
		FSlateApplication& SlateApp = FSlateApplication::Get();
		MovePlatformCursorForPointerInput(Target.ScreenPosition);
		if (TOptional<FString> CursorWindowReason = CheckCursorWindowForPoint(Target.ScreenPosition))
		{
			return MakeError(MoveTemp(CursorWindowReason.GetValue()));
		}

		const FVector2f Point(Target.ScreenPosition);
		const FWidgetPath PathUnderPoint = SlateApp.LocateWindowUnderMouse(Point, SlateApp.GetInteractiveTopLevelWindows());
		if (!PathUnderPoint.IsValid())
		{
			return MakeError(FString::Printf(TEXT("(%g, %g) is not on any window"), Target.ScreenPosition.X, Target.ScreenPosition.Y));
		}

		// Looked up again in that window only: for a user its widget takes no input from, Slate goes on to the windows behind.
		if (UserIndex != INDEX_NONE
			&& !SlateApp.LocateWindowUnderMouse(Point, { PathUnderPoint.GetWindow() }, /*bIgnoreEnabledStatus*/ false, UserIndex).IsValid())
		{
			return MakeError(FString::Printf(TEXT("(%g, %g) is on a widget of another player, which takes no input from Slate user %d"),
				Target.ScreenPosition.X, Target.ScreenPosition.Y, UserIndex));
		}
		return MakeValue(FPointerAim{ PathUnderPoint.GetLastWidget(), PathUnderPoint.GetWindow(), Target.ScreenPosition });
	}

	TOptional<FString> CheckGestureDurations(double PressDurationSeconds, double TravelDurationSeconds, double ReleaseDurationSeconds)
	{
		TOptional<FString> Reason = CheckSecondsInRange(TEXT("PressDurationSeconds"), PressDurationSeconds);
		if (!Reason.IsSet())
		{
			Reason = CheckSecondsInRange(TEXT("TravelDurationSeconds"), TravelDurationSeconds);
		}
		if (!Reason.IsSet())
		{
			Reason = CheckSecondsInRange(TEXT("ReleaseDurationSeconds"), ReleaseDurationSeconds);
		}
		return Reason;
	}

	TOptional<FString> CheckGesturePath(TConstArrayView<FVector2D> Waypoints, const FVector2D& MoveBy)
	{
		constexpr int32 MaxWaypoints = 64;
		if (Waypoints.Num() > MaxWaypoints)
		{
			return FString::Printf(TEXT("%d waypoints is more than the %d allowed"), Waypoints.Num(), MaxWaypoints);
		}

		// ContainsNaN is true for an infinite coordinate too.
		if (MoveBy.ContainsNaN() || Waypoints.ContainsByPredicate([](const FVector2D& Waypoint) { return Waypoint.ContainsNaN(); }))
		{
			return FString(TEXT("MoveBy and every waypoint must be finite numbers"));
		}
		return {};
	}

	int32 GetGestureLegStepCount(const FVector2D& From, const FVector2D& To)
	{
		constexpr double StepPixels = 16.0;
		constexpr int32 MinSteps = 2;
		constexpr int32 MaxSteps = 24;
		return FMath::Clamp(FMath::CeilToInt32(FVector2D::Distance(From, To) / StepPixels), MinSteps, MaxSteps);
	}

	FKey ToKey(EWidgetExecutorMouseButton Button)
	{
		switch (Button)
		{
		case EWidgetExecutorMouseButton::Right:
			return EKeys::RightMouseButton;
		case EWidgetExecutorMouseButton::Middle:
			return EKeys::MiddleMouseButton;
		case EWidgetExecutorMouseButton::Thumb1:
			return EKeys::ThumbMouseButton;
		case EWidgetExecutorMouseButton::Thumb2:
			return EKeys::ThumbMouseButton2;
		default:
			return EKeys::LeftMouseButton;
		}
	}

	TOptional<FString> CheckMouseButtonFree(const FKey& Button)
	{
		if (!FSlateApplication::Get().GetPressedMouseButtons().Contains(Button))
		{
			return {};
		}
		return FString::Printf(
			TEXT("the %s is already held, so the press would go to the widget holding it; if MouseDown holds it (see GetInputState) call ")
			TEXT("MouseUp or ReleaseHeldInput first, else wait for the Click, Drag or Touch holding it to end"),
			*Button.GetDisplayName().ToString());
	}

	TOptional<FString> CheckPointerNotHeldElsewhere(const TSharedRef<SWidget>& Target)
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();
		if (SlateApp.GetPressedMouseButtons().IsEmpty())
		{
			return {};
		}

		const TSharedPtr<FSlateUser> CursorUser = SlateApp.GetCursorUser();
		const TSharedPtr<SWidget> Captor = CursorUser.IsValid() ? CursorUser->GetCursorCaptor() : nullptr;
		if (!Captor.IsValid() || Captor == Target)
		{
			return {};
		}
		return FString::Printf(
			TEXT("%s holds the pointer while a mouse button is down, so the input would go to it; release that button first with MouseUp or ")
				TEXT("ReleaseHeldInput"),
			*DescribeWidget(*Captor));
	}

	bool SendMouseMoveWithHover(const FPointerEvent& MoveEvent)
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();
		FScopedInputCapture Capture(EInputStep::Move, MoveEvent.GetModifierKeys(), &MoveEvent);
		bool bHandled = SlateApp.ProcessMouseMoveEvent(MoveEvent);

		// Mid-press the move belongs to the captor, whose hover is not what the pointer is over.
		if (MoveEvent.GetPressedButtons().IsEmpty())
		{
			const FVector2f Position = MoveEvent.GetScreenSpacePosition();
			const FWidgetPath PathUnderPointer = SlateApp.LocateWindowUnderMouse(Position, SlateApp.GetInteractiveTopLevelWindows(),
				/*bIgnoreEnabledStatus*/ false, MoveEvent.GetUserIndex());
			if (PathUnderPointer.IsValid() && !PathUnderPointer.GetLastWidget()->IsHovered())
			{
				// Far outside any window, so Slate finds nothing under the pointer and tells every widget it left.
				const FVector2f Away(-100000.f, -100000.f);
				SlateApp.ProcessMouseMoveEvent(FPointerEvent(MoveEvent.GetUserIndex(), MoveEvent.GetPointerIndex(), Away, Position,
					MoveEvent.GetPressedButtons(), EKeys::Invalid, 0.0f, MoveEvent.GetModifierKeys()));
				bHandled = SlateApp.ProcessMouseMoveEvent(FPointerEvent(MoveEvent.GetUserIndex(), MoveEvent.GetPointerIndex(), Position, Away,
					MoveEvent.GetPressedButtons(), EKeys::Invalid, 0.0f, MoveEvent.GetModifierKeys()));
			}
		}

		Capture.SetProcessResult(bHandled);
		return bHandled;
	}

	FTouchUser GetTouchUser()
	{
		FTouchUser User;
		User.DeviceId = IPlatformInputDeviceMapper::Get().GetDefaultInputDevice();
		const TOptional<int32> MappedUserIndex = FSlateApplication::Get().GetUserIndexForInputDevice(User.DeviceId);
		User.SlateUserIndex = MappedUserIndex.IsSet() ? MappedUserIndex.GetValue() : FSlateApplication::Get().GetUserIndexForMouse();
		return User;
	}

	/** Every Widget Executor finger goes to the same touch user, so the index alone identifies it. */
	static TSet<int32> GFingersDown;

	void SetFingerDown(int32 TouchIndex, bool bDown)
	{
		if (bDown)
		{
			GFingersDown.Add(TouchIndex);
		}
		else
		{
			GFingersDown.Remove(TouchIndex);
		}
	}

	bool IsFingerInUse(int32 SlateUserIndex, int32 TouchIndex)
	{
		if (GFingersDown.Contains(TouchIndex))
		{
			return true;
		}
		// Slate does not expose which fingers are down without capture, so a physical one that nothing captured is not seen here.
		const TSharedPtr<const FSlateUser> User = FSlateApplication::Get().GetUser(SlateUserIndex);
		return User.IsValid() && User->HasCapture(TouchIndex);
	}

	TValueOrError<TUniquePtr<FPointerSession>, FString> FPointerSession::Begin(const FPointerAim& Aim, const FModifierKeysState& Modifiers,
		EPointerCursorMode Mode)
	{
		if (TOptional<FString> HeldElsewhereReason = CheckPointerNotHeldElsewhere(Aim.Widget))
		{
			return MakeError(MoveTemp(HeldElsewhereReason.GetValue()));
		}

		MovePlatformCursorForPointerInput(Aim.ScreenPoint);

		FString MissReason;
		if (!PointReachesWidget(Aim.Widget, Aim.ScreenPoint, MissReason))
		{
			return MakeError(MoveTemp(MissReason));
		}

		/**
		 * Constructed only now. The session releases any foreign capture, which tells the captor it lost the pointer,
		 * and a refused action must not have done that. The hit test above does not depend on capture.
		 */
		return MakeValue(TUniquePtr<FPointerSession>(new FPointerSession(Aim, Modifiers, Mode)));
	}

	FPointerSession::FPointerSession(const FPointerAim& Aim, const FModifierKeysState& InModifiers, EPointerCursorMode InMode)
		: Window(Aim.Window)
		, Modifiers(InModifiers)
		, Mode(InMode)
		, UserIndex(FSlateApplication::Get().GetUserIndexForMouse())
		, Position(Aim.ScreenPoint)
		, InputRedirect(InPlace, Aim.Widget, InMode == EPointerCursorMode::MoveOS ? ECaptureRestore::CaptorOnly : ECaptureRestore::CaptorAndMouseMode)
	{
	}

	FPointerSession::~FPointerSession()
	{
		if (!FSlateApplication::IsInitialized())
		{
			return;
		}

		// Copied: Release removes from PressedButtons.
		const TSet<FKey> StillPressed = PressedButtons;
		for (const FKey& Button : StillPressed)
		{
			Release(Button);
		}

		// Ended here, in the order the members would be, so what follows runs after them.
		DetachedCursor.Reset();
		InputRedirect.Reset();

		// A session that ended while this one held a button parked its captor, which no later release would give back.
		if (FSlateApplication::Get().GetPressedMouseButtons().IsEmpty())
		{
			FScopedSlateInputRedirect::RestoreDeferredCapture();
		}
	}

	void FPointerSession::SetCursorPos(const FVector2D& NewPosition)
	{
		if (Mode == EPointerCursorMode::MoveOS)
		{
			FSlateApplication::Get().SetCursorPos(FVector2D(NewPosition));
			return;
		}

		// Detached only now, after every check, so a refused action never swaps the cursor.
		if (!DetachedCursor.IsValid())
		{
			DetachedCursor = MakeUnique<FScopedSlateDetachedCursor>();
		}
		DetachedCursor->SetCursorPos(NewPosition);
	}

	bool FPointerSession::MoveTo(const FVector2D& NewPosition)
	{
		TGuardValue<int32> Routing(RoutingDepth, RoutingDepth + 1);
		// Set before the event, so handlers reading FSlateApplication::GetCursorPos see the same point.
		SetCursorPos(NewPosition);

		const FVector2D LastPosition = Position;
		Position = NewPosition;

		return SendMouseMoveWithHover(FPointerEvent(UserIndex, FSlateApplicationBase::CursorPointerIndex, FVector2f(NewPosition), FVector2f(LastPosition), PressedButtons,
			EKeys::Invalid, 0.0f, Modifiers));
	}

	bool FPointerSession::Press(const FKey& Button, bool bDoubleClick)
	{
		TGuardValue<int32> Routing(RoutingDepth, RoutingDepth + 1);
		PressedButtons.Add(Button);
		const FPointerEvent PressEvent(UserIndex, FSlateApplicationBase::CursorPointerIndex, FVector2f(Position), FVector2f(Position), PressedButtons, Button, 0.0f,
			Modifiers);

		/**
		 * A double-click event stands in for the second press, as the platform sends it. The result is not given to
		 * the capture: Slate answers true for a press whether or not a widget took it, so only the routing passes
		 * say what handled it.
		 */
		FScopedInputCapture Capture(EInputStep::Press, Modifiers, &PressEvent);
		return bDoubleClick
			? FSlateApplication::Get().ProcessMouseButtonDoubleClickEvent(Window->GetNativeWindow(), PressEvent)
			: FSlateApplication::Get().ProcessMouseButtonDownEvent(Window->GetNativeWindow(), PressEvent);
	}

	bool FPointerSession::Release(const FKey& Button)
	{
		TGuardValue<int32> Routing(RoutingDepth, RoutingDepth + 1);
		// Removed first, so a handler of the release that asks for it again, eg: through ReleaseHeldInput, sends no second one.
		if (PressedButtons.Remove(Button) == 0)
		{
			return false;
		}
		const FPointerEvent ReleaseEvent(UserIndex, FSlateApplicationBase::CursorPointerIndex, FVector2f(Position), FVector2f(Position), PressedButtons, Button, 0.0f,
			Modifiers);
		FScopedInputCapture Capture(EInputStep::Release, Modifiers, &ReleaseEvent);
		const bool bHandled = FSlateApplication::Get().ProcessMouseButtonUpEvent(ReleaseEvent);
		Capture.SetProcessResult(bHandled);
		return bHandled;
	}

	bool FPointerSession::Wheel(float Delta)
	{
		TGuardValue<int32> Routing(RoutingDepth, RoutingDepth + 1);
		// EKeys::Invalid as the effecting button, as FSlateApplication::OnMouseWheel sends hardware wheel events.
		const FPointerEvent WheelEvent(UserIndex, FSlateApplicationBase::CursorPointerIndex, FVector2f(Position), FVector2f(Position), PressedButtons, EKeys::Invalid,
			Delta, Modifiers);
		FScopedInputCapture Capture(EInputStep::Wheel, Modifiers, &WheelEvent);
		const bool bHandled = FSlateApplication::Get().ProcessMouseWheelOrGestureEvent(WheelEvent, /*InGestureEvent*/ nullptr);
		Capture.SetProcessResult(bHandled);
		return bHandled;
	}

	bool FPointerSession::ScrollGesture(const FVector2D& Delta)
	{
		TGuardValue<int32> Routing(RoutingDepth, RoutingDepth + 1);
		/**
		 * Slate falls back from OnTouchGesture to OnMouseWheel only on a non-zero wheel delta, so a zero-delta carrier
		 * keeps the gesture from also scrolling as a wheel notch.
		 */
		const FPointerEvent Carrier(UserIndex, FSlateApplicationBase::CursorPointerIndex, FVector2f(Position), FVector2f(Position), PressedButtons, EKeys::Invalid, 0.0f,
			Modifiers);
		const FPointerEvent GestureEvent(IPlatformInputDeviceMapper::Get().GetDefaultInputDevice(), FVector2f(Position), FVector2f(Position), PressedButtons, Modifiers,
			EGestureEvent::Scroll, EGesturePhase::Update, FVector2f(Delta), /*bInIsDirectionInvertedFromDevice*/ false, static_cast<int32>(UserIndex));
		FScopedInputCapture Capture(EInputStep::Wheel, Modifiers, &Carrier);
		const bool bHandled = FSlateApplication::Get().ProcessMouseWheelOrGestureEvent(Carrier, &GestureEvent);
		Capture.SetProcessResult(bHandled);
		return bHandled;
	}
}
