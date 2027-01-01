// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Delegates/Delegate.h"
#include "Misc/EnumClassFlags.h"
#include "UObject/NameTypes.h"
#include "Widgets/InvalidateWidgetReason.h"

class FSlateWindowElementList;
class SWidget;
class SWindow;
struct FGeometry;

/** Why an invalidation root was invalidated as a whole, rather than one of its widgets. */
enum class ESlateInvalidationRootReason : uint8
{
	None = 0,
	ChildOrder = 1 << 0,
	Root = 1 << 1,
	ScreenPosition = 1 << 2,
};

ENUM_CLASS_FLAGS(ESlateInvalidationRootReason)

/** What FSlateCoreDelegates::OnWidgetInvalidated reports about a widget. */
struct FSlateWidgetInvalidatedArgs
{
	/** The widget whose change caused the invalidation, when it is not the invalidated widget itself. */
	const SWidget* Investigator = nullptr;

	/** Set when a single widget was invalidated. */
	EInvalidateWidgetReason WidgetReason = EInvalidateWidgetReason::None;

	/** Set when a whole invalidation root was invalidated. */
	ESlateInvalidationRootReason RootReason = ESlateInvalidationRootReason::None;
};

/**
 * Widget states whose changes are not guaranteed to invalidate, so OnWidgetInvalidated can miss them.
 * A widget class can also report a state of its own under another name.
 */
namespace UE::SlateCore::WidgetState
{
	inline const FLazyName Enabled = "Enabled";
	inline const FLazyName Hovered = "Hovered";

	/** The name read by SWidget::GetTag. */
	inline const FLazyName Tag = "Tag";

	/** Metadata was added or removed, active timers aside. Writing to metadata the widget already holds is not reported. */
	inline const FLazyName MetaData = "MetaData";

	/** The tooltip, or the zone tooltips are kept out of. */
	inline const FLazyName ToolTip = "ToolTip";

	/** The mouse cursor set by SWidget::SetCursor. */
	inline const FLazyName Cursor = "Cursor";

	/** The accessible behavior or text, or whether the children can be accessible. */
	inline const FLazyName Accessibility = "Accessibility";

	/** The title of an SWindow. */
	inline const FLazyName WindowTitle = "WindowTitle";

	/** The checked state of an SCheckBox. */
	inline const FLazyName Checked = "Checked";
}

/** What FSlateCoreDelegates::OnWidgetStateChanged reports about a widget. */
struct FSlateWidgetStateChangedArgs
{
	/** The state that changed, eg: UE::SlateCore::WidgetState::Hovered. */
	FName State;
};

/** What FSlateCoreDelegates::OnBeginWidgetPaint reports about a widget, valid only during the broadcast. */
struct FSlateBeginWidgetPaintArgs
{
	const FGeometry& AllottedGeometry;
};

/** What FSlateCoreDelegates::OnEndWindowPaint reports about a window, valid only during the broadcast. */
struct FSlateEndWindowPaintArgs
{
	const FGeometry& WindowGeometry;

	/** Elements added here draw over the window's content. */
	FSlateWindowElementList& OutDrawElements;

	/** Highest layer painted so far, to be raised past anything added. */
	int32& InOutLayerId;
};

/**
 * SlateCore static widget delegates, available in every build configuration.
 * Broadcast on the game thread only: what a loading screen thread paints or changes is not reported.
 * A listener runs while Slate updates the widget, so it takes note of the change and never changes the widget.
 */
struct FSlateCoreDelegates
{
	/** A widget, or an invalidation root as a whole, was invalidated. Widget is the root's own when RootReason is set. */
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnWidgetInvalidated, const SWidget& /*Widget*/, const FSlateWidgetInvalidatedArgs& /*Args*/);

	/**
	 * A constructed widget changed a state that may not invalidate it, and already holds the new one.
	 * A bound attribute is reported when Slate updates its value, not when its source changes.
	 */
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnWidgetStateChanged, const SWidget& /*Widget*/, const FSlateWidgetStateChangedArgs& /*Args*/);

	/** A widget is about to paint. Fires for every painted widget on every frame it paints, so keep listeners cheap. */
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnBeginWidgetPaint, const SWidget& /*Widget*/, const FSlateBeginWidgetPaintArgs& /*Args*/);

	/** A window painted its content and is ending its paint, so a listener can add elements drawn over it. */
	DECLARE_MULTICAST_DELEGATE_TwoParams(FOnEndWindowPaint, const SWindow& /*Window*/, const FSlateEndWindowPaintArgs& /*Args*/);

	/** Internal, since paint listeners run for every widget every frame and game code should not pay for that casually. */
	UE_INTERNAL static SLATECORE_API FOnWidgetInvalidated::RegistrationType& OnWidgetInvalidated();
	UE_INTERNAL static SLATECORE_API FOnWidgetStateChanged::RegistrationType& OnWidgetStateChanged();
	UE_INTERNAL static SLATECORE_API FOnBeginWidgetPaint::RegistrationType& OnBeginWidgetPaint();
	UE_INTERNAL static SLATECORE_API FOnEndWindowPaint::RegistrationType& OnEndWindowPaint();
};
