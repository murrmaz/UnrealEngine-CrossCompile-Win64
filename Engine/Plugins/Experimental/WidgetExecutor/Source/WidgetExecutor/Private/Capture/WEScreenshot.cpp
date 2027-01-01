// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Framework/Application/SlateApplication.h"
#include "ImageCore.h"
#include "Layout/ArrangedWidget.h"
#include "Layout/Children.h"
#include "Layout/Geometry.h"
#include "Layout/Visibility.h"
#include "Layout/WidgetPath.h"
#include "Math/Color.h"
#include "Math/IntRect.h"
#include "Math/IntVector.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/App.h"
#include "Misc/ScopeExit.h"
#include "Slate/SceneViewport.h"
#include "Templates/SharedPointer.h"
#include "Templates/Tuple.h"
#include "Templates/UnrealTemplate.h"
#include "ToolsetRegistry/ObjectAccess.h"
#include "UObject/NameTypes.h"
#include "UObject/UObjectGlobals.h"
#include "UnrealEngine.h"
#include "WECommon.h"
#include "WESubsystem.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWidget.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetExecutor::Private
{
	/** The active window when it is visible, else the first visible regular window, else the first visible one. */
	static TSharedPtr<SWindow> ResolveDefaultScreenshotWindow()
	{
		FSlateApplication& SlateApp = FSlateApplication::Get();

		TSharedPtr<SWindow> ActiveWindow = SlateApp.GetActiveTopLevelWindow();
		if (ActiveWindow.IsValid() && ActiveWindow->IsVisible() && !ActiveWindow->IsWindowMinimized())
		{
			return ActiveWindow;
		}

		TArray<TSharedRef<SWindow>> VisibleWindows;
		SlateApp.GetAllVisibleWindowsOrdered(VisibleWindows);
		for (const TSharedRef<SWindow>& Window : VisibleWindows)
		{
			if (Window->IsRegularWindow())
			{
				return Window;
			}
		}
		return VisibleWindows.IsEmpty() ? nullptr : TSharedPtr<SWindow>(VisibleWindows[0]);
	}

	/** Widgets hidden for a capture, with the visibility to give back to each. */
	using FHiddenWidgets = TArray<TPair<TSharedRef<SWidget>, EVisibility>, TInlineAllocator<1>>;

	/** The widget that paints the debug canvas inside a game viewport widget, or null when there is none. */
	static TSharedPtr<SWidget> FindDebugCanvasWidget(const TSharedRef<SWidget>& Widget)
	{
		static const FName DebugCanvasType("SDebugCanvas");
		if (Widget->GetType() == DebugCanvasType)
		{
			return Widget;
		}

		FChildren* Children = Widget->GetChildren();
		for (int32 Index = 0; Index < Children->Num(); ++Index)
		{
			if (TSharedPtr<SWidget> Found = FindDebugCanvasWidget(Children->GetChildAt(Index)))
			{
				return Found;
			}
		}
		return nullptr;
	}

	/**
	 * Slate empties a game viewport's debug canvas (showdebug, stat text) each time it draws the viewport, so a
	 * capture misses that text unless the viewport is redrawn first. Text Slate has not drawn yet shows either way,
	 * so leaving it out means hiding the widget, which keeps the text for the next frame on screen.
	 */
	static void PrepareDebugCanvases(const TSharedRef<SWindow>& Window, bool bDrawDebugCanvas, FHiddenWidgets& OutHiddenWidgets)
	{
		if (!GEngine)
		{
			return;
		}

		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (!Context.GameViewport || !Context.GameViewport->Viewport || Context.GameViewport->GetWindow() != Window)
			{
				continue;
			}

			if (bDrawDebugCanvas)
			{
				// The draw broadcasts OnViewportRendered, so a listener taking a screenshot would redraw without end.
				static bool bIsRedrawing = false;
				if (!bIsRedrawing)
				{
					TGuardValue<bool> RedrawGuard(bIsRedrawing, true);
					FScopedConditionalWorldSwitcher WorldSwitcher(Context.World());
					Context.GameViewport->Viewport->DrawAndSubmit();
				}
				continue;
			}

			const TSharedPtr<SViewport> ViewportWidget = Context.GameViewport->GetGameViewportWidget();
			const TSharedPtr<SWidget> DebugCanvas = ViewportWidget.IsValid() ? FindDebugCanvasWidget(ViewportWidget.ToSharedRef()) : nullptr;
			if (DebugCanvas.IsValid())
			{
				OutHiddenWidgets.Emplace(DebugCanvas.ToSharedRef(), DebugCanvas->GetVisibility());
				DebugCanvas->SetVisibility(EVisibility::Collapsed);
			}
		}
	}

	static FWidgetExecutorScreenshotResponse FailScreenshot(FName Ref, const FString& Reason)
	{
		LogRefusal(TEXT("Screenshot"), Ref, Reason);

		FWidgetExecutorScreenshotResponse Response;
		Response.ErrorMessage = FText::AsCultureInvariant(Reason);
		return Response;
	}
}

FWidgetExecutorScreenshotResponse UWidgetExecutorSubsystem::Screenshot(const FWidgetExecutorScreenshotRequest& Request) const
{
	using namespace UE::WidgetExecutor::Private;

	FString Reason;
	if (!IsSlateRunning(Reason))
	{
		return FailScreenshot(Request.Ref, Reason);
	}

	/**
	 * Without rendering (-nullrhi, servers, commandlets) Slate draws through FSlateNullRenderer, which answers a
	 * screenshot with a zero-filled buffer, so TakeScreenshot would succeed with an all-black image.
	 */
	if (!FApp::CanEverRender())
	{
		return FailScreenshot(Request.Ref, TEXT(
			"Screenshot needs rendering, and this process renders nothing (it runs with -nullrhi, or as a server or commandlet). "
			"Restart without -nullrhi (add -RenderOffscreen to run without a visible window), or use WidgetFinder to read the widget tree."));
	}

	// Arranging and painting widgets runs arbitrary widget code, which can find and load objects.
	if (!UE::IsFindObjectAllowed())
	{
		return FailScreenshot(Request.Ref, UE::ToolsetRegistry::MakeUnsafeReadError(
			Request.Ref.IsNone() ? TEXT("The screen") : TEXT("The widget"), TEXT("captured")));
	}

	TSharedPtr<SWidget> Widget;
	if (Request.Ref.IsNone())
	{
		Widget = ResolveDefaultScreenshotWindow();
		Reason = TEXT("no window is visible to capture");
	}
	else
	{
		Widget = ResolveRef(Request.Ref, Reason);
	}

	if (!Widget.IsValid())
	{
		return FailScreenshot(Request.Ref, Reason);
	}

	// TakeScreenshot asserts on a widget no live window reaches, so check first.
	FWidgetPath WidgetPath;
	if (!FSlateApplication::Get().FindPathToWidget(Widget.ToSharedRef(), WidgetPath))
	{
		return FailScreenshot(Request.Ref, FString::Printf(TEXT("%s is not in any visible window"), *DescribeWidget(*Widget)));
	}

	/**
	 * The renderer reads back only the window's own pixels and fails the whole capture for a rect reaching past them,
	 * so the capture is cropped to the part of the widget inside its window. TakeScreenshot offsets the area by the
	 * widget's unrounded layout position in the window, ignoring any render transform, and truncates, so the
	 * window-side edges are rounded up to land on the window's edges after that truncation.
	 */
	const TSharedRef<SWindow> Window = WidgetPath.GetWindow();
	const FGeometry Geometry = WidgetPath.FindArrangedWidget(Widget.ToSharedRef()).Get(FArrangedWidget::GetNullWidget()).Geometry;
	const FVector2f WidgetSize = Geometry.GetDrawSize();
	const FVector2f WidgetOffset = FVector2f(Geometry.GetAccumulatedLayoutTransform().GetTranslation()) - FVector2f(Window->GetPositionInScreen());
	const FVector2f WindowSize = FVector2f(Window->GetViewportSize());
	const FIntRect CaptureArea(
		FMath::Max(0, FMath::CeilToInt32(-WidgetOffset.X)),
		FMath::Max(0, FMath::CeilToInt32(-WidgetOffset.Y)),
		FMath::Min(FMath::FloorToInt32(WidgetSize.X), FMath::CeilToInt32(WindowSize.X - WidgetOffset.X)),
		FMath::Min(FMath::FloorToInt32(WidgetSize.Y), FMath::CeilToInt32(WindowSize.Y - WidgetOffset.Y)));
	if (CaptureArea.Width() <= 0 || CaptureArea.Height() <= 0)
	{
		return FailScreenshot(Request.Ref, FString::Printf(
			TEXT("%s has no visible pixels in window '%s': it is %gx%g at (%g, %g) in a %gx%g window"),
			*DescribeWidget(*Widget), *Window->GetTitle().ToString(),
			WidgetSize.X, WidgetSize.Y, WidgetOffset.X, WidgetOffset.Y, WindowSize.X, WindowSize.Y));
	}

	FHiddenWidgets HiddenWidgets;
	PrepareDebugCanvases(Window, Request.bDrawDebugCanvas, HiddenWidgets);
	ON_SCOPE_EXIT
	{
		for (const TPair<TSharedRef<SWidget>, EVisibility>& Hidden : HiddenWidgets)
		{
			Hidden.Key->SetVisibility(Hidden.Value);
		}
	};

	TArray<FColor> Pixels;
	FIntVector Size = FIntVector::ZeroValue;
	if (!FSlateApplication::Get().TakeScreenshot(Widget.ToSharedRef(), CaptureArea, Pixels, Size))
	{
		return FailScreenshot(Request.Ref, FString::Printf(TEXT("Slate declined to capture %s in window '%s' (%dx%d requested, %d pixels read back)"),
			*DescribeWidget(*Widget), *Window->GetTitle().ToString(), Size.X, Size.Y, Pixels.Num()));
	}

	FWidgetExecutorScreenshotResponse Response;
	constexpr bool bForceOpaque = true;
	if (!Response.Image.SetFromImageView(FImageView(Pixels.GetData(), Size.X, Size.Y), bForceOpaque))
	{
		return FailScreenshot(Request.Ref, TEXT("the capture succeeded but could not be encoded as an image"));
	}

	Response.bSuccess = true;
	Response.Width = Size.X;
	Response.Height = Size.Y;
	return Response;
}
