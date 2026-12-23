// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "CQTest.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Docking/TabManager.h"
#include "IDocumentation.h"
#include "Internationalization/Text.h"
#include "Math/Vector2D.h"
#include "Misc/Timespan.h"
#include "Shared/WFTestScope.h"
#include "Templates/SharedPointer.h"
#include "WFTypes.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/SToolTip.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetFinderTests::Tooltip
{
	inline const TCHAR* TooltipWindowTitle = TEXT("WidgetFinderTooltipTestWindow");
	inline const TCHAR* ButtonTooltipText = TEXT("WFDocButtonTip");
	inline const TCHAR* TabTooltipText = TEXT("WFDocTabTip");
	inline const TCHAR* TabLabel = TEXT("WFDocTabLabel");

	/**
	 * What is stored of a documentation tooltip, the kind editor toolbars and asset editor tabs carry.
	 * Its text is read through the editor module's extractor, on top of the type the runtime one records.
	 */
	TEST_CLASS_WITH_FLAGS(WidgetFinderTooltip, "Editor.WidgetFinder.Tooltip", WidgetFinderTestFlags)
	{
		FTestScope Scope;
		TSharedPtr<SWindow> Window;
		TSharedPtr<SVerticalBox> Box;
		TSharedPtr<SDockTab> Tab;

		static int32 Count(const TCHAR* Inner)
		{
			return RunQuery(FString::Printf(TEXT("and(windowtitle(%s), %s)"), TooltipWindowTitle, Inner)).TotalMatchCount;
		}

		/** The tab itself, not the widgets it is drawn with, which share its tooltip. */
		static int32 CountTabWithTooltipText(const TCHAR* Also = TEXT("type(*)"))
		{
			return Count(*FString::Printf(TEXT("and(type(SDockTab), tooltiptext(%s), %s)"), TabTooltipText, Also));
		}

		static TSharedRef<SToolTip> MakeDocumentationToolTip(const TCHAR* Text)
		{
			return IDocumentation::Get()->CreateToolTip(FText::FromString(Text), nullptr, FString(), FString());
		}

		/** Not owned by a tab manager: only the widgets the tab is drawn with are needed. */
		void AddTab()
		{
			Tab = SNew(SDockTab)
				.TabRole(ETabRole::NomadTab)
				.Label(FText::FromString(TabLabel))
				.ToolTip(MakeDocumentationToolTip(TabTooltipText));
			Box->AddSlot().AutoHeight()[Tab.ToSharedRef()];
		}

		BEFORE_EACH()
		{
			Scope.Setup();

			Box = SNew(SVerticalBox);
			Window = SNew(SWindow)
				.Title(FText::FromString(TooltipWindowTitle))
				.ClientSize(FVector2f(300.f, 300.f))
				[
					Box.ToSharedRef()
				];
			FSlateApplication::Get().AddWindow(Window.ToSharedRef());
			TickSlate();
		}

		AFTER_EACH()
		{
			Tab.Reset();
			Box.Reset();
			if (Window.IsValid())
			{
				Window->RequestDestroyWindow();
				Window.Reset();
			}
			Scope.TearDown();
		}

		/**
		 * The text is stored for a plain widget and for a dock tab, as an asset editor's tab carries one.
		 * A tab read again later must keep it: each read rewrites the whole row.
		 */
		TEST_METHOD(DocumentationTooltip_TextIsStoredAndKeptWhenReadAgain)
		{
			if (SkipWithoutPainting(*TestRunner))
			{
				return;
			}

			Box->AddSlot().AutoHeight()
			[
				SNew(SButton).ToolTip(MakeDocumentationToolTip(ButtonTooltipText))
			];
			AddTab();

			TestCommandBuilder
				.Until([]()
				{
					TickSlate();
					return Count(*FString::Printf(TEXT("tooltiptext(%s)"), ButtonTooltipText)) == 1 && CountTabWithTooltipText() == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					// A state the row stores, so the next wait ends once the tab was read again.
					Tab->SetEnabled(false);
				})
				.Until([]()
				{
					TickSlate();
					return Count(TEXT("and(type(SDockTab), enabled(false))")) == 1;
				}, FTimespan::FromSeconds(10.0))
				.Then([this]()
				{
					ASSERT_THAT(AreEqual(1, CountTabWithTooltipText(TEXT("enabled(false)")), TEXT("The tab read again keeps its tooltip text")));
				});
		}
	};
}
