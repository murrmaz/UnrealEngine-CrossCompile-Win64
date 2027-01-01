// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "GenericPlatform/GenericApplication.h"
#include "InputCoreTypes.h"
#include "Misc/CoreMiscDefines.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "Templates/ValueOrError.h"
#include "UObject/NameTypes.h"

class SWidget;

namespace UE::WidgetExecutor::Private
{
	/** A key spec ("Ctrl+A", "Gamepad_LeftX") parsed, with the device and Slate user its events carry. */
	struct FResolvedKey
	{
		FKey Key;
		FModifierKeysState Modifiers;
		FInputDeviceId DeviceId;
		int32 SlateUserIndex = INDEX_NONE;

		bool HasModifiers() const
		{
			return Modifiers.IsShiftDown() || Modifiers.IsControlDown() || Modifiers.IsAltDown() || Modifiers.IsCommandDown();
		}
	};

	/**
	 * Parses "Shift+Ctrl+Alt+Cmd+KeyName" and resolves who receives it. A negative UserIndex picks the keyboard's user,
	 * or for a gamepad key the user of the default controller, so focus-driven UIs such as CommonUI treat it like
	 * hardware. An explicit UserIndex must name an existing Slate user, since Slate would create one for any index.
	 */
	TValueOrError<FResolvedKey, FString> ResolveKey(FStringView KeySpec, int32 UserIndex);

	/**
	 * Routes one key press or release as the platform would. A press of BackSpace, Tab, Enter or Escape without
	 * Ctrl/Alt/Cmd also sends the character the OS would translate it to, since some widgets act on OnKeyChar.
	 * Returns whether a widget handled it.
	 */
	bool SendKey(const FResolvedKey& Key, bool bDown, bool bRepeat = false);

	/**
	 * Why input sent to the focus of Slate user SlateUserIndex must be refused: the focus is in a window behind an open
	 * modal window, where a synthesized key still goes although a real one never would. Unset otherwise, and always
	 * for gamepad input, which an analog cursor may route by the cursor's position, into the modal window, instead.
	 */
	TOptional<FString> CheckFocusNotBehindModalWindow(int32 SlateUserIndex, bool bGamepadInput);

	/** The widget a key or axis call named with Ref, which had the user's focus when the call started. */
	struct FFocusedInputTarget
	{
		/** Unset when the call named no widget. */
		TOptional<TWeakPtr<SWidget>> Widget;
		int32 SlateUserIndex = INDEX_NONE;

		/** Whether the input comes from a gamepad key or axis, not refused for focus behind a modal window when no widget was named. */
		bool bGamepadInput = false;

		/**
		 * Why the input must not be sent any more: the widget is gone or no longer has the user's focus, or the widget or
		 * the focus is now behind a modal window. Unset otherwise.
		 */
		TOptional<FString> CheckStillFocused() const;
	};

	/**
	 * Gives the focus of Slate user SlateUserIndex to the widget Ref names, so the key or axis sent on the next frame
	 * is routed to it. Focus already inside the widget stays where it is, and a None Ref leaves focus where it is. The
	 * error is why the input must be refused: Ref names no widget, the widget does not take focus, or a modal window is
	 * open in front of the widget or the focus. With a None Ref, a gamepad's input is not refused for the focus.
	 */
	TValueOrError<FFocusedInputTarget, FString> FocusInputTarget(FName Ref, int32 SlateUserIndex, bool bGamepadInput);
}
