// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Misc/AutomationTest.h"
#include "Templates/SharedPointer.h"
#include "UObject/StrongObjectPtr.h"
#include "WFQueryTermTypes.h"
#include "WFTypes.h"
#include "WFWaitAsyncResult.h"

class FJsonObject;
class SWFTestPanel;
class SWindow;
class UWidgetFinderSubsystem;

namespace UE::WidgetFinderTests
{
	/** Editor only: every test hosts a real window and drives it through Slate input. */
	inline constexpr EAutomationTestFlags WidgetFinderTestFlags = EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter;

	/** The engine's live subsystem, which always exists while an editor test runs. */
	UWidgetFinderSubsystem& Finder();

	/** Scopes Inner to the test window, so a count never depends on the rest of the editor. */
	FString Scoped(const TCHAR* Inner);

	/** A negative Limit means no cap, so a count assertion is never confounded by paging. */
	FWidgetFinderQueryResponse RunQuery(const FString& Query, int32 Limit = -1, int32 Offset = 0);

	/** RunQuery asking each match for exactly Fields instead of the request's defaults. */
	FWidgetFinderQueryResponse RunQueryWithFields(const FString& Query, TArray<FName> Fields, int32 Limit = -1, int32 Offset = 0);

	/** A match's field value, or null when the match did not return it. */
	const FVariant* FindField(const FWidgetFinderQueryMatch& Match, const FString& Field);

	/** A returned field of the given type, or the type's default when absent or of another type. */
	FString FieldString(const FWidgetFinderQueryMatch& Match, const FString& Field);
	float FieldFloat(const FWidgetFinderQueryMatch& Match, const FString& Field);
	int32 FieldInt(const FWidgetFinderQueryMatch& Match, const FString& Field);
	FWidgetFinderHighlightResponse RunHighlight(const FString& Query);

	/**
	 * The wait's serialized value, or null when the call errored. Asserted in this wire form rather than as the
	 * struct, since it is what an agent gets back.
	 */
	TSharedPtr<FJsonObject> WaitJson(const UWidgetFinderWaitAsyncResult& Result);
	bool WaitFlag(const UWidgetFinderWaitAsyncResult& Result, const TCHAR* Field);
	int32 WaitMatchCount(const UWidgetFinderWaitAsyncResult& Result);

	/**
	 * An idle editor lets Slate sleep, so a predicate waiting on the store has to tick first or the widget
	 * never repaints and never arrives.
	 */
	void TickSlate();

	/** Ticks before asking, the panel not reaching the store instantly. */
	bool IsPanelStored();

	/** Any row under the test window, so a restart's prime can be told apart from a store still empty. */
	bool IsWindowStored();

	/**
	 * True, after saying why, when Slate cannot paint (eg: -nullrhi). The store admits a widget only once it has
	 * painted, so tests that need the panel stored return early instead of timing out.
	 */
	bool SkipWithoutPainting(FAutomationTestBase& TestRunner);

	/** Re-primes from the live tree, the only way to make the store re-evaluate what it mirrors. */
	void RestartService();

	/**
	 * The window, panel and running service every test needs. Held by value in each TEST_CLASS and driven from
	 * BEFORE_EACH/AFTER_EACH, sharing the fixture without a CQTest base class.
	 */
	struct FTestScope
	{
		void Setup();
		void TearDown();

		/** Roots the result in WaitResult, which outlives the subsystem's own reference. */
		UWidgetFinderWaitAsyncResult* StartWait(const FString& Query,
			EWidgetFinderQueryComparisonOperator Comparison, int32 Threshold, double TimeoutSeconds);
		UWidgetFinderWaitAsyncResult* StartWait(const FWidgetFinderWaitRequest& Request);

		TSharedPtr<SWFTestPanel> Panel;
		TStrongObjectPtr<UWidgetFinderWaitAsyncResult> WaitResult;

	private:
		TSharedPtr<SWindow> Window;

		/** Whether the user had the service running, so TearDown hands the editor back as it found it. */
		bool bServiceWasRunning = false;

		/** The user's flush budget, which TearDown puts back. */
		float SavedFlushBudget = 0.f;
	};
}
