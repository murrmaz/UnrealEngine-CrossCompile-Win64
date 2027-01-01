// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Application/SlateWindowHelper.h"
#include "Containers/Array.h"
#include "Framework/Application/SlateApplication.h"
#include "GenericPlatform/GenericApplication.h"
#include "Input/Events.h"
#include "Layout/Visibility.h"
#include "Layout/WidgetPath.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector2D.h"
#include "Misc/App.h"
#include "Types/SlateEnums.h"
#include "WECommon.h"
#include "WESubsystem.h"
#include "Widgets/SWidget.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetExecutor::Private
{
	/** The window holding the widget Ref names, which may be the window itself. */
	static TSharedPtr<SWindow> ResolveWindow(FName Ref, FString& OutReason)
	{
		if (!IsSlateRunning(OutReason))
		{
			return nullptr;
		}

		const TSharedPtr<SWidget> Widget = ResolveRef(Ref, OutReason);
		if (!Widget.IsValid())
		{
			return nullptr;
		}

		FSlateApplication& SlateApp = FSlateApplication::Get();
		TSharedPtr<SWindow> Window = SlateApp.FindWidgetWindow(Widget.ToSharedRef());
		if (!Window.IsValid())
		{
			OutReason = FString::Printf(TEXT("%s is not in any window"), *DescribeWidget(*Widget));
			return nullptr;
		}

		// A closed window something still holds keeps its widgets parented to it, so it is looked up among the live ones:
		// all of them, the ones behind a modal window included. A path is not enough: outside the editor Slate finds one
		// to any window, closed or not. Virtual windows are in a list of their own.
		FWidgetPath WindowPath;
		const bool bIsOpen = Window->IsVirtualWindow()
			? SlateApp.GeneratePathToWidgetUnchecked(Window.ToSharedRef(), WindowPath, EVisibility::All)
			: FSlateWindowHelper::ContainsWindow(SlateApp.GetTopLevelWindows(), Window.ToSharedRef());
		if (!bIsOpen)
		{
			OutReason = FString::Printf(TEXT("%s is not in any window: its window '%s' is closed"), *DescribeWidget(*Widget),
				*Window->GetTitle().ToString());
			return nullptr;
		}

		if (TOptional<FString> ModalReason = CheckNotBehindModalWindow(Widget.ToSharedRef()))
		{
			OutReason = MoveTemp(ModalReason.GetValue());
			return nullptr;
		}
		return Window;
	}

	/** True when bringing Window to front would leave Slate's window order as it is, at every level of its parents. */
	static bool IsInFront(const TSharedRef<SWindow>& Window)
	{
		for (TSharedPtr<SWindow> Current = Window; Current.IsValid(); Current = Current->GetParentWindow())
		{
			const TSharedPtr<SWindow> Parent = Current->GetParentWindow();
			const TArray<TSharedRef<SWindow>> Siblings = Parent.IsValid() ? Parent->GetChildWindows() : FSlateApplication::Get().GetTopLevelWindows();
			TArray<TSharedRef<SWindow>> Reordered = Siblings;
			FSlateWindowHelper::ArrangeWindowToFront(Reordered, Current.ToSharedRef());
			if (Reordered != Siblings)
			{
				return false;
			}
		}
		return true;
	}

	/**
	 * Sends Slate the events an OS answers with when a window is brought to front, which is what reorders Slate's windows.
	 * For windows with no OS behind them, where nothing sends any for a window brought to front.
	 */
	static void ActivateWithoutOS(const TSharedRef<SWindow>& Window)
	{
		// A popup brought to front is not activated, and a window already active gets no event, which would close its menus.
		FSlateApplication& SlateApp = FSlateApplication::Get();
		const TSharedPtr<SWindow> ActiveWindow = SlateApp.GetActiveTopLevelRegularWindow();
		if (!Window->IsRegularWindow() || (ActiveWindow == Window && IsInFront(Window)))
		{
			return;
		}

		if (ActiveWindow.IsValid() && ActiveWindow != Window)
		{
			SlateApp.ProcessWindowActivatedEvent(FWindowActivateEvent(FWindowActivateEvent::EA_Deactivate, ActiveWindow.ToSharedRef()));
		}

		// A handler of the first event may have closed Window, which the second would put back among Slate's windows.
		if (FSlateWindowHelper::ContainsWindow(SlateApp.GetTopLevelWindows(), Window))
		{
			SlateApp.ProcessWindowActivatedEvent(FWindowActivateEvent(FWindowActivateEvent::EA_Activate, Window));
		}
	}
}

FWidgetExecutorResponseBase UWidgetExecutorSubsystem::ActivateWindow(const FWidgetExecutorRefRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	FString Reason;
	const TSharedPtr<SWindow> Window = ResolveWindow(Request.Ref, Reason);
	if (!Window.IsValid())
	{
		return Refuse<FWidgetExecutorResponseBase>(TEXT("ActivateWindow"), Request.Ref, Reason);
	}

	FSlateApplication& SlateApp = FSlateApplication::Get();
	Window->BringToFront();
	if (SlateApp.IsRenderingOffScreen() || !FApp::CanEverRender())
	{
		ActivateWithoutOS(Window.ToSharedRef());
	}

	// Focus already inside the window stays where it is, eg: in a text box being edited.
	if (!Window->HasAnyUserFocusOrFocusedDescendants())
	{
		SlateApp.SetAllUserFocus(Window, EFocusCause::SetDirectly);
	}
	if (!Window->HasAnyUserFocusOrFocusedDescendants())
	{
		return Refuse<FWidgetExecutorResponseBase>(TEXT("ActivateWindow"), Request.Ref, FString::Printf(
			TEXT("Slate did not give focus to window '%s' -- it may take none, as a tooltip, or a handler moved the focus or closed it"),
			*Window->GetTitle().ToString()));
	}

	FWidgetExecutorResponseBase Response;
	Response.bSuccess = true;
	return Response;
}

FWidgetExecutorResponseBase UWidgetExecutorSubsystem::CloseWindow(const FWidgetExecutorRefRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	FString Reason;
	const TSharedPtr<SWindow> Window = ResolveWindow(Request.Ref, Reason);
	if (!Window.IsValid())
	{
		return Refuse<FWidgetExecutorResponseBase>(TEXT("CloseWindow"), Request.Ref, Reason);
	}

	// A request, as the title bar's close button makes, so the window's close handlers can still veto it.
	Window->RequestDestroyWindow();

	FWidgetExecutorResponseBase Response;
	Response.bSuccess = true;
	return Response;
}

FWidgetExecutorResizeWindowResponse UWidgetExecutorSubsystem::ResizeWindow(const FWidgetExecutorResizeWindowRequest& Request)
{
	using namespace UE::WidgetExecutor::Private;

	constexpr const TCHAR* Tool = TEXT("ResizeWindow");
	FString Reason;
	const TSharedPtr<SWindow> Window = ResolveWindow(Request.Ref, Reason);
	if (!Window.IsValid())
	{
		return Refuse<FWidgetExecutorResizeWindowResponse>(Tool, Request.Ref, Reason);
	}

	FVector2f NewPosition = Window->GetPositionInScreen();
	FVector2f NewSize(static_cast<float>(Request.Width), static_cast<float>(Request.Height));
	if (Request.bMaximize)
	{
		/**
		 * Sized to the work area rather than SWindow::Maximize, which needs a native window and does nothing
		 * under -RenderOffScreen. The work area excludes taskbars, so its origin is not (0, 0) with one top or left.
		 */
		FDisplayMetrics DisplayMetrics;
		FDisplayMetrics::RebuildDisplayMetrics(DisplayMetrics);
		const FPlatformRect& WorkArea = DisplayMetrics.PrimaryDisplayWorkAreaRect;
		NewPosition = FVector2f(static_cast<float>(WorkArea.Left), static_cast<float>(WorkArea.Top));
		NewSize = FVector2f(static_cast<float>(WorkArea.Right - WorkArea.Left), static_cast<float>(WorkArea.Bottom - WorkArea.Top));
	}

	if (NewSize.X < 1.0 || NewSize.Y < 1.0)
	{
		return Refuse<FWidgetExecutorResizeWindowResponse>(Tool, Request.Ref, Request.bMaximize
			? FString(TEXT("the primary display reports no work area to fill, as when the process runs without a display"))
			: FString::Printf(TEXT("Width and Height must be positive (got %dx%d), or set bMaximize"), Request.Width, Request.Height));
	}

	Window->ReshapeWindow(NewPosition, NewSize);

	/**
	 * Mac records a window's new position only once the OS reports the move, on a later frame, so the window still
	 * answers its old one here. The position asked for is reported there, which is what other platforms record at once.
	 */
#if PLATFORM_MAC
	const FVector2f AppliedPosition(FMath::TruncToFloat(NewPosition.X), FMath::TruncToFloat(NewPosition.Y));
#else
	const FVector2f AppliedPosition = Window->GetPositionInScreen();
#endif
	const FVector2f AppliedSize = Window->GetSizeInScreen();
	FWidgetExecutorResizeWindowResponse Response;
	Response.bSuccess = true;
	Response.X = FMath::RoundToInt32(AppliedPosition.X);
	Response.Y = FMath::RoundToInt32(AppliedPosition.Y);
	Response.Width = FMath::RoundToInt32(AppliedSize.X);
	Response.Height = FMath::RoundToInt32(AppliedSize.Y);
	return Response;
}
