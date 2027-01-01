// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "CQTest.h"
#include "Framework/Application/SlateApplication.h"
#include "Internationalization/Text.h"
#include "Math/Vector2D.h"
#include "Misc/Timespan.h"
#include "Shared/WFTestScope.h"
#include "Templates/SharedPointer.h"
#include "Tests/AutomationCommon.h"
#include "Types/ISlateMetaData.h"
#include "WFTypes.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/InvalidateWidgetReason.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SNullWidget.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetFinderTests::Detached
{
	inline const TCHAR* DetachedWindowTitle = TEXT("WidgetFinderDetachedTestWindow");

	/** More flushes than a test runs, so the reconcile cadence never finds a change first. */
	inline const TCHAR* NeverReconcile = TEXT("1000000");

	/** A budget that any row written spends. */
	inline const TCHAR* OneRowBudgetSeconds = TEXT("0.0000001");

	/**
	 * A widget that leaves the visible windows while something keeps it alive is stored as detached, and as
	 * attached once it is back. Checked on an image nested in what leaves, since nothing reports the image itself.
	 */
	TEST_CLASS_WITH_FLAGS(WidgetFinderDetached, "Editor.WidgetFinder.Detached", WidgetFinderTestFlags)
	{
		FTestScope Scope;
		TSharedPtr<SWindow> Window;
		TSharedPtr<SBox> Host;
		TSharedPtr<SBox> Content;
		TSharedPtr<SImage> Image;
		FTestConsoleVariable ReconcileEveryNFlushes{ TEXT("WidgetFinder.ReconcileEveryNFlushes") };
		FTestConsoleVariable FlushBudgetSeconds{ TEXT("WidgetFinder.FlushBudgetSeconds") };
		FTestConsoleVariable FlushBudgetFrameFraction{ TEXT("WidgetFinder.FlushBudgetFrameFraction") };

		static bool IsImageStored(bool bDetached)
		{
			return RunQuery(FString::Printf(TEXT("and(tag(WFDetachedImage), detached(%s))"), bDetached ? TEXT("true") : TEXT("false"))).TotalMatchCount == 1;
		}

		/** Queues a step that draws frames until the image is stored as detached, or as attached. */
		void UntilImageIsDetached(bool bDetached, const TCHAR* Description)
		{
			TestCommandBuilder.Until(Description, [bDetached]()
			{
				TickSlate();
				return IsImageStored(bDetached);
			}, FTimespan::FromSeconds(10.0));
		}

		BEFORE_EACH()
		{
			Scope.Setup();
			ReconcileEveryNFlushes.Set(NeverReconcile);

			// Sized, since an empty image would not paint and so have no row.
			Content = SNew(SBox)
				[
					SNew(SBox)
					.WidthOverride(16.f)
					.HeightOverride(16.f)
					[
						SAssignNew(Image, SImage).AddMetaData<FTagMetaData>(TEXT("WFDetachedImage"))
					]
				];
			Host = SNew(SBox)[Content.ToSharedRef()];
			Window = SNew(SWindow)
				.Title(FText::FromString(DetachedWindowTitle))
				.ClientSize(FVector2f(200.f, 100.f))
				[
					Host.ToSharedRef()
				];
			FSlateApplication::Get().AddWindow(Window.ToSharedRef());
			TickSlate();
		}

		AFTER_EACH()
		{
			Image.Reset();
			Content.Reset();
			Host.Reset();
			if (Window.IsValid())
			{
				Window->RequestDestroyWindow();
				Window.Reset();
			}
			Scope.TearDown();
			ReconcileEveryNFlushes.Restore();
			FlushBudgetSeconds.Restore();
			FlushBudgetFrameFraction.Restore();
		}

		/** As a dock tab put behind another one, then shown again: only the parent reports that its children changed. */
		TEST_METHOD(ContentRemovedThenPutBack_IsFollowedBothWays)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilImageIsDetached(false, TEXT("The image is stored in its window"));
			TestCommandBuilder.Then([this]() { Host->SetContent(SNullWidget::NullWidget); });
			UntilImageIsDetached(true, TEXT("The image is detached once its content is removed"));
			TestCommandBuilder.Then([this]() { Host->SetContent(Content.ToSharedRef()); });
			UntilImageIsDetached(false, TEXT("The image is attached once its content is back"));
		}

		/** As the tooltip window, which Slate hides and keeps for the next tooltip, reporting nothing. */
		TEST_METHOD(WindowHiddenThenShown_IsFollowedBothWays)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilImageIsDetached(false, TEXT("The image is stored in its window"));
			TestCommandBuilder.Then([this]() { Window->HideWindow(); });
			UntilImageIsDetached(true, TEXT("The image is detached once its window is hidden"));
			TestCommandBuilder.Then([this]() { Window->ShowWindow(); });
			UntilImageIsDetached(false, TEXT("The image is attached once its window is shown"));
		}

		/**
		 * As a window restored then minimized at once: what a flush reads in between is stored as attached,
		 * and the visible windows are then the same as when the cache last checked.
		 */
		TEST_METHOD(WindowShownThenHiddenBetweenTwoChecks_LeavesItsContentDetached)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilImageIsDetached(false, TEXT("The image is stored in its window"));
			TestCommandBuilder.Then([this]() { Window->HideWindow(); });
			UntilImageIsDetached(true, TEXT("The image is detached once its window is hidden"));
			TestCommandBuilder
				.Then([this]()
				{
					// The flush that reads the image is then cut short, so it does not check.
					FlushBudgetSeconds.Set(OneRowBudgetSeconds);
					FlushBudgetFrameFraction.Set(TEXT("0"));
					Window->ShowWindow();
					Image->Invalidate(EInvalidateWidgetReason::Layout);
				})
				.Until(TEXT("The image is attached while its window is shown"), [this]()
				{
					TickSlate();
					if (!IsImageStored(/*bDetached*/ false))
					{
						return false;
					}

					// Here and not in the next step, which another flush may run before.
					Window->HideWindow();
					FlushBudgetSeconds.Restore();
					FlushBudgetFrameFraction.Restore();
					return true;
				}, FTimespan::FromSeconds(10.0));
			UntilImageIsDetached(true, TEXT("The image is detached once its window is hidden again"));
		}

		/** As a menu whose content is kept for the next time it opens. */
		TEST_METHOD(WindowClosed_LeavesItsContentDetached)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			UntilImageIsDetached(false, TEXT("The image is stored in its window"));
			TestCommandBuilder.Then([this]()
			{
				Window->RequestDestroyWindow();
				Window.Reset();
				Host.Reset();
			});
			UntilImageIsDetached(true, TEXT("The image is detached once its window is closed"));
		}
	};
}
