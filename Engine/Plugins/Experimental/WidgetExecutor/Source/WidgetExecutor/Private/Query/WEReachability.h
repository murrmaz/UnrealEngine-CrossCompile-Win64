// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Math/Vector2D.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"

class SWidget;
class SWindow;
struct FWidgetExecutorNormalizedPoint;

namespace UE::WidgetExecutor::Private
{
	/** True when Widget has a non-zero arranged size, so there is a point inside it to aim at. */
	bool HasArrangedSize(const SWidget& Widget, FString& OutReason);

	/**
	 * True when a pointer event at Point would be routed to Widget or its branch, using the same hit test as Slate's
	 * pointer routing. A hit on the widget or a descendant counts. A hit on an ancestor counts only when the widget
	 * is not hit-test visible, so Slate routes to that ancestor, and nothing between them clips the point away.
	 * A Hidden or Collapsed widget, or one under such an ancestor, is never reached.
	 * Assumes Widget has an arranged size.
	 *
	 * @param Windows    Interactive top-level windows, from FSlateApplication::GetInteractiveTopLevelWindows.
	 * @param OutReason  When not null, filled in with what is in the way, and how to get past another window.
	 */
	bool PointReachesWidget(const TSharedRef<SWidget>& Widget, const FVector2D& Point, const TArray<TSharedRef<SWindow>>& Windows,
		FString* OutReason);

	/** Single-point form of PointReachesWidget that also checks the arranged size. */
	bool PointReachesWidget(const TSharedRef<SWidget>& Widget, const FVector2D& Point, FString& OutReason);

	/** True when Point is over any interactive window, for drags that only need to land somewhere. */
	bool IsPointOnAnyWindow(const FVector2D& Point);

	/**
	 * Why input at Point would go to the wrong window, or unset when it would not. Linux and Mac hit-test the window
	 * the OS reports under the real cursor before any other, for a lookup as for the routing of an event. So with the
	 * cursor elsewhere, over another window than the one Point is on, both answer for that other window.
	 */
	TOptional<FString> CheckCursorWindowForPoint(const FVector2D& Point);

	/**
	 * True when both coordinates are in [0, 1].
	 *
	 * @param Name  Parameter name for the reason, eg: "NormalizedPosition" or "Start.NormalizedPosition".
	 */
	bool IsNormalizedPoint(const FWidgetExecutorNormalizedPoint& Point, const TCHAR* Name, FString& OutReason);

	/**
	 * Desktop-space point at a normalized position inside Widget. Slate's hit test includes both edges, so a point
	 * on an edge can also belong to the neighbor. Points are kept half a screen pixel inside the edges.
	 */
	FVector2D WidgetScreenPointAt(const SWidget& Widget, double NormalizedX, double NormalizedY);
	FVector2D WidgetScreenPointAt(const SWidget& Widget, const FWidgetExecutorNormalizedPoint& Point);
}
