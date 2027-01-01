// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Shared/WFTestScope.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/IConsoleManager.h"
#include "Internationalization/Text.h"
#include "Math/Vector2D.h"
#include "Misc/App.h"
#include "WFSubsystem.h"
#include "Widgets/SWFTestPanel.h"
#include "Widgets/SWindow.h"

namespace UE::WidgetFinderTests
{
	UWidgetFinderSubsystem& Finder()
	{
		UWidgetFinderSubsystem* Subsystem = UWidgetFinderSubsystem::Get();
		check(Subsystem);
		return *Subsystem;
	}

	FString Scoped(const TCHAR* Inner)
	{
		return FString::Printf(TEXT("and(windowtitle(%s), %s)"), TestWindowTitle, Inner);
	}

	FWidgetFinderQueryResponse RunQuery(const FString& Query, int32 Limit, int32 Offset)
	{
		FWidgetFinderQueryRequest Request;
		Request.Query = Query;
		Request.Limit = Limit;
		Request.Offset = Offset;
		return Finder().Query(Request);
	}

	FWidgetFinderQueryResponse RunQueryWithFields(const FString& Query, TArray<FName> Fields, int32 Limit, int32 Offset)
	{
		FWidgetFinderQueryRequest Request;
		Request.Query = Query;
		Request.Limit = Limit;
		Request.Offset = Offset;
		Request.Fields = MoveTemp(Fields);
		return Finder().Query(Request);
	}

	const FVariant* FindField(const FWidgetFinderQueryMatch& Match, const FString& Field)
	{
		return Match.Fields.Find(Field);
	}

	FString FieldString(const FWidgetFinderQueryMatch& Match, const FString& Field)
	{
		const FVariant* Value = FindField(Match, Field);
		return Value && Value->GetType() == EVariantTypes::String ? Value->GetValue<FString>() : FString();
	}

	float FieldFloat(const FWidgetFinderQueryMatch& Match, const FString& Field)
	{
		const FVariant* Value = FindField(Match, Field);
		return Value && Value->GetType() == EVariantTypes::Float ? Value->GetValue<float>() : 0.0f;
	}

	int32 FieldInt(const FWidgetFinderQueryMatch& Match, const FString& Field)
	{
		const FVariant* Value = FindField(Match, Field);
		return Value && Value->GetType() == EVariantTypes::Int32 ? Value->GetValue<int32>() : 0;
	}

	FWidgetFinderHighlightResponse RunHighlight(const FString& Query)
	{
		FWidgetFinderHighlightRequest Request;
		Request.Query = Query;
		return Finder().Highlight(Request);
	}

	TSharedPtr<FJsonObject> WaitJson(const UWidgetFinderWaitAsyncResult& Result)
	{
		const TSharedPtr<FJsonValue> Value = Result.GetValueAsJson();
		const TSharedPtr<FJsonObject>* Object = nullptr;
		return Value.IsValid() && Value->TryGetObject(Object) ? *Object : nullptr;
	}

	bool WaitFlag(const UWidgetFinderWaitAsyncResult& Result, const TCHAR* Field)
	{
		const TSharedPtr<FJsonObject> Json = WaitJson(Result);
		bool bFlag = false;
		return Json.IsValid() && Json->TryGetBoolField(Field, bFlag) && bFlag;
	}

	int32 WaitMatchCount(const UWidgetFinderWaitAsyncResult& Result)
	{
		const TSharedPtr<FJsonObject> Json = WaitJson(Result);
		int32 Count = INDEX_NONE;
		return Json.IsValid() && Json->TryGetNumberField(TEXT("totalMatchCount"), Count) ? Count : INDEX_NONE;
	}

	void TickSlate()
	{
		FSlateApplication::Get().Tick();
	}

	bool IsPanelStored()
	{
		TickSlate();
		return RunQuery(Scoped(TEXT("tag(WFTestButton)"))).TotalMatchCount > 0;
	}

	bool SkipWithoutPainting(FAutomationTestBase& TestRunner)
	{
		if (!FApp::CanEverRender())
		{
			TestRunner.AddInfo(TEXT("Skipped: needs Slate painting, which -nullrhi turns off."));
			return true;
		}
		return false;
	}

	bool IsWindowStored()
	{
		TickSlate();
		return RunQuery(Scoped(TEXT("type(*)"))).TotalMatchCount > 0;
	}

	void RestartService()
	{
		Finder().StopService();
		Finder().StartService();
	}

	/**
	 * Well above the default, at which a debug editor can take most of a test's time limit just to store its own UI
	 * before the test panel.
	 */
	static constexpr float TestFlushBudgetSeconds = 0.05f;

	static IConsoleVariable& GetFlushBudgetVariable()
	{
		IConsoleVariable* Variable = IConsoleManager::Get().FindConsoleVariable(TEXT("WidgetFinder.FlushBudgetSeconds"));
		check(Variable);
		return *Variable;
	}

	void FTestScope::Setup()
	{
		bServiceWasRunning = Finder().GetServiceStatus().bRunning;

		IConsoleVariable& FlushBudget = GetFlushBudgetVariable();
		SavedFlushBudget = FlushBudget.GetFloat();
		FlushBudget.SetWithCurrentPriority(TestFlushBudgetSeconds);

		Panel = SNew(SWFTestPanel);
		Window = SNew(SWindow)
			.Title(FText::FromString(TestWindowTitle))
			.ClientSize(FVector2f(400.f, 400.f))
			.SupportsMaximize(false)
			.SupportsMinimize(false)
			[
				Panel.ToSharedRef()
			];

		FSlateApplication::Get().AddWindow(Window.ToSharedRef());

		// Lays the panel out before the service primes, so the first scan sees the whole tree.
		TickSlate();

		Finder().StartService();
	}

	void FTestScope::TearDown()
	{
		Finder().ClearHighlight();

		// Stop before dropping the result: it resolves any pending wait, and that callback reads the result.
		Finder().StopService();
		WaitResult.Reset();

		if (Window.IsValid())
		{
			Window->RequestDestroyWindow();
			Window.Reset();
		}
		Panel.Reset();

		GetFlushBudgetVariable().SetWithCurrentPriority(SavedFlushBudget);

		// Restarted after the window goes, so the re-prime mirrors the user's tree without the test panel in it.
		if (bServiceWasRunning)
		{
			Finder().StartService();
		}
	}

	UWidgetFinderWaitAsyncResult* FTestScope::StartWait(const FString& Query,
		EWidgetFinderQueryComparisonOperator Comparison, int32 Threshold, double TimeoutSeconds)
	{
		FWidgetFinderWaitRequest Request;
		Request.Query = Query;
		Request.Comparison = Comparison;
		Request.Threshold = Threshold;
		Request.TimeoutSeconds = TimeoutSeconds;
		return StartWait(Request);
	}

	UWidgetFinderWaitAsyncResult* FTestScope::StartWait(const FWidgetFinderWaitRequest& Request)
	{
		WaitResult.Reset(Finder().WaitForQuery(Request));
		return WaitResult.Get();
	}
}
