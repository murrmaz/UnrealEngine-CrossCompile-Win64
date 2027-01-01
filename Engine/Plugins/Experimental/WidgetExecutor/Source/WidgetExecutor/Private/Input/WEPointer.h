// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "GenericPlatform/GenericApplication.h"
#include "Input/WEInputCapture.h"
#include "Input/WEInputScope.h"
#include "InputCoreTypes.h"
#include "Math/Vector2D.h"
#include "Misc/CoreMiscDefines.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "Templates/ValueOrError.h"
#include "UObject/NameTypes.h"
#include "WETypes.h"

class SWidget;
class SWindow;
struct FPointerEvent;

namespace UE::WidgetExecutor::Private
{
	/** Fills a pointer response from what the action's input did, with the point it acted at. */
	void FillPointer(FWidgetExecutorPointerResponse& Response, const FVector2D& Point, const FInputCaptureLog& Log, EInputStep PrimaryStep);

	/** Where a pointer action aims: the widget, its window, and the desktop-space point inside it. */
	struct FPointerAim
	{
		TSharedRef<SWidget> Widget;
		TSharedRef<SWindow> Window;
		FVector2D ScreenPoint;
	};

	/** Validates Position and finds Widget's window and the point to aim at. No side effects. */
	TValueOrError<FPointerAim, FString> AimAt(const TSharedRef<SWidget>& Widget, const FWidgetExecutorNormalizedPoint& Position,
		const TCHAR* PositionName);

	/**
	 * Finds what Target aims at: the widget it names, at its NormalizedPosition, or whatever lies under its ScreenPosition when
	 * it names none. TargetName is the request field, for the reason given back. No side effects, except for a screen
	 * point on Mac, where the OS cursor moves there. See MovePlatformCursorForPointerInput. A screen point on another
	 * window than the one under the real cursor is refused where the platform would send the input to that one, as on Linux.
	 *
	 * @param UserIndex  Slate user a screen point must take input from, else it is refused: in split screen, each player's
	 *                   widgets take input from that player only, except in the editor. INDEX_NONE accepts the widgets of
	 *                   every player.
	 */
	TValueOrError<FPointerAim, FString> AimAtTarget(const FWidgetExecutorPointerTarget& Target, const TCHAR* TargetName,
		int32 UserIndex = INDEX_NONE);

	FKey ToKey(EWidgetExecutorMouseButton Button);

	/** Why the three durations of a Drag or a Touch are refused, naming the first field out of range, or unset when all are fine. */
	TOptional<FString> CheckGestureDurations(double PressDurationSeconds, double TravelDurationSeconds, double ReleaseDurationSeconds);

	/**
	 * Why the path of a Drag or of a Touch finger is refused, or unset when it is fine: too many waypoints, since each
	 * leg takes up to a few dozen frames and a runaway list would hold the input for minutes, or an offset that is
	 * not a finite number.
	 */
	TOptional<FString> CheckGesturePath(TConstArrayView<FVector2D> Waypoints, const FVector2D& MoveBy);

	/**
	 * How many positions a Drag or a Touch finger takes from From to To. Stepped rather than jumping, so Slate
	 * detects a drag partway, a drop target is dragged over before the drop, and handlers driven by deltas, such as
	 * splitters and sliders, see a continuous sequence.
	 */
	int32 GetGestureLegStepCount(const FVector2D& From, const FVector2D& To);

	/**
	 * Refusal reason when Slate already reports Button as held (by MouseDown, or by the user), since a press would
	 * then route to the captor rather than the widget under the pointer. Unset when the button is free.
	 */
	TOptional<FString> CheckMouseButtonFree(const FKey& Button);

	/**
	 * Refusal reason when a mouse button is down and a widget other than Target holds the pointer: Slate routes every
	 * mouse event to that captor until the button is up, whatever is under the pointer. Unset otherwise.
	 */
	TOptional<FString> CheckPointerNotHeldElsewhere(const TSharedRef<SWidget>& Target);

	/**
	 * Routes a mouse move and makes sure the widget under it ends up hovered. Returns whether a widget handled it.
	 *
	 * A widget has one hovered flag for every pointer, and Slate only tells it the cursor entered when the cursor was
	 * not over it before. A finger lifting from the widget clears the flag while the cursor still rests there, so a
	 * later move to that same widget would leave it unhovered, and a button that is not hovered does not click. With
	 * no button down, the cursor is then moved away and back, which Slate reports as a leave and an enter.
	 */
	bool SendMouseMoveWithHover(const FPointerEvent& MoveEvent);

	/** The device and Slate user every event of a finger carries. */
	struct FTouchUser
	{
		FInputDeviceId DeviceId;
		int32 SlateUserIndex = INDEX_NONE;
	};

	/**
	 * The default input device and its Slate user, falling back to the cursor's user, which exists in every session
	 * and tracks fingers too.
	 */
	FTouchUser GetTouchUser();

	/** Fingers are indices below the cursor's pointer index. */
	constexpr int32 MaxTouchIndex = ETouchIndex::CursorPointerIndex - 1;

	/** Records a finger Widget Executor put down or lifted, since Slate's own record of active fingers is not public. */
	void SetFingerDown(int32 TouchIndex, bool bDown);

	/** True when Widget Executor holds the finger down, or a widget holds capture on it for the user. */
	bool IsFingerInUse(int32 SlateUserIndex, int32 TouchIndex);

	enum class EPointerCursorMode : uint8
	{
		/** Move Slate's pointer only, restoring it afterwards. The OS cursor stays put (except on Mac). */
		Detached,
		/** Move the real cursor and leave it, so hover state outlives the call. */
		MoveOS,
	};

	/**
	 * One synthetic mouse gesture, the shared pipeline behind every one-shot pointer action: hit-tests the aim,
	 * releases foreign capture, then sends events at the user and pointer index hardware would use. Begin refuses
	 * before any event is sent, and before any capture is released, when the point would not reach the widget.
	 * In Detached mode the cursor detaches on the first event, so callers can run further checks between Begin and
	 * acting.
	 */
	class FPointerSession
	{
	public:
		static TValueOrError<TUniquePtr<FPointerSession>, FString> Begin(const FPointerAim& Aim, const FModifierKeysState& Modifiers,
			EPointerCursorMode Mode);

		/** Releases any button still held, so a gesture abandoned mid-way (eg: a cancelled drag) never leaves one stuck down. */
		~FPointerSession();

		FPointerSession(const FPointerSession&) = delete;
		FPointerSession& operator=(const FPointerSession&) = delete;

		/** Moves the pointer, with any held buttons, and sends the move. Returns whether a widget handled it. */
		bool MoveTo(const FVector2D& Position);

		/** Presses Button at the current position, in the aimed window. */
		bool Press(const FKey& Button, bool bDoubleClick = false);

		bool Release(const FKey& Button);

		/** One wheel notch per call. Panels apply one step per event regardless of the delta. */
		bool Wheel(float Delta);

		/** One trackpad scroll gesture, which only widgets handling OnTouchGesture receive. */
		bool ScrollGesture(const FVector2D& Delta);

		FVector2D GetPosition() const
		{
			return Position;
		}

		/** True while Slate is routing an event this session sent. The session must not be destroyed then. */
		bool IsRoutingInput() const
		{
			return RoutingDepth > 0;
		}

	private:
		FPointerSession(const FPointerAim& Aim, const FModifierKeysState& InModifiers, EPointerCursorMode InMode);

		void SetCursorPos(const FVector2D& NewPosition);

		TSharedRef<SWindow> Window;
		FModifierKeysState Modifiers;
		EPointerCursorMode Mode;
		uint32 UserIndex = 0;
		FVector2D Position;
		TSet<FKey> PressedButtons;
		int32 RoutingDepth = 0;

		/**
		 * For the whole gesture, so a drag spanning frames keeps its hover with the application in the background.
		 * Declared before InputRedirect, so it ends after it: Slate only applies the reply that gives the captor its
		 * capture back while input from an application in the background still counts.
		 */
		FScopedInactiveAppInput InactiveAppInput;

		/** Optional so the destructor can end it, then give back capture another session parked. */
		TOptional<FScopedSlateInputRedirect> InputRedirect;
		TUniquePtr<FScopedSlateDetachedCursor> DetachedCursor;
	};

	/** How FHeldClick presses. The defaults are a left mouse click on the center of the widget, with no modifier. */
	struct FHeldClickOptions
	{
		FKey Button = EKeys::LeftMouseButton;
		FModifierKeysState Modifiers;
		FWidgetExecutorNormalizedPoint Position;

		/** Draws the press and the release where they land. See ShowPointerInputAnimation. */
		bool bShowAnimation = false;
	};

	/**
	 * A click whose press is in and whose release is still owed. The Click tool and the two clicks of SelectOption
	 * are made with it, so each presses on one frame and releases on a later one. Destroying it without Release lets
	 * go of the button through its session.
	 */
	class FHeldClick
	{
	public:
		/** Moves into Widget and presses, once the click is known to reach it. The error is why nothing was sent. */
		static TValueOrError<TUniquePtr<FHeldClick>, FString> Press(const TSharedRef<SWidget>& Widget,
			const FHeldClickOptions& Options = FHeldClickOptions());

		/** Moves to Aim and presses, once the click is known to reach it. Options.Position is not used. */
		static TValueOrError<TUniquePtr<FHeldClick>, FString> Press(const FPointerAim& Aim, const FHeldClickOptions& Options);

		/** Lets go of the button and keeps the pointer where it is, for the second press of a double-click. */
		void Lift();

		/** Presses again in place, as the second press of a double-click. */
		void PressAgain();

		/** Lets go of the button if it is down, ends the session and returns what the whole click did. Call once. */
		FWidgetExecutorPointerResponse Release();

		bool IsDown() const
		{
			return bDown;
		}

		/** False once Release ended the session, which it does before the session's own teardown has run. */
		bool HasSession() const
		{
			return Pointer.IsValid();
		}

		/** True while Slate is routing an event of this click, when Release must wait. */
		bool IsRoutingInput() const
		{
			return Pointer.IsValid() && Pointer->IsRoutingInput();
		}

	private:
		FHeldClick() = default;

		TUniquePtr<FPointerSession> Pointer;
		FKey Button;
		bool bDown = false;

		/** What the presses and the releases did, collected over the frames they span. */
		FInputCaptureLog Log;
	};
}
