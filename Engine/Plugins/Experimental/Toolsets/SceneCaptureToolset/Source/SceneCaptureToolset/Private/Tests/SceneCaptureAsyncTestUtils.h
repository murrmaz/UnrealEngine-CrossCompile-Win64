// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "SceneCaptureToolset.h"
#include "UObject/StrongObjectPtr.h"

namespace SceneCaptureTestUtils
{
	/** What an async capture completed with. Result is empty when Error is not. */
	struct FCaptureOutcome
	{
		FSceneCaptureResult Result;
		FString Error;
		/** The wait ran out before the capture completed; a test that chains captures should stop. */
		bool bTimedOut = false;
	};

	/** Fails the running test: a capture that is missing or unfinished must not read as a rejection, which is also a non-empty Error. */
	inline void ReportIncompleteCapture(const TCHAR* What)
	{
		if (FAutomationTestBase* Test = FAutomationTestFramework::Get().GetCurrentTest())
		{
			Test->AddError(What);
		}
	}

	/**
	 * What the capture has completed with so far. A capture that failed validation has completed by the time the tool returns; one that renders has not.
	 * A null or unfinished capture fails the running test unless bReportIncomplete is false, so a test that expects a rejection cannot pass on one.
	 */
	inline FCaptureOutcome ReadCapture(const UToolCallAsyncResultSceneCapture* Async, const bool bReportIncomplete = true)
	{
		FCaptureOutcome Outcome;
		if (!Async)
		{
			Outcome.Error = TEXT("No async result.");
			if (bReportIncomplete)
			{
				ReportIncompleteCapture(*Outcome.Error);
			}
		}
		else if (!Async->bIsComplete)
		{
			Outcome.Error = TEXT("The capture has not completed.");
			if (bReportIncomplete)
			{
				ReportIncompleteCapture(*Outcome.Error);
			}
		}
		else if (!Async->Error.IsEmpty())
		{
			Outcome.Error = Async->Error;
		}
		else
		{
			Outcome.Result = Async->Value;
		}
		return Outcome;
	}

	/**
	 * Queues a latent command that waits, a frame at a time, for the capture to complete, and then calls Then with what it completed with.
	 * The error is a timeout if it did not. Commands queued by Then run after it.
	 */
	inline void AwaitCaptureThen(UToolCallAsyncResultSceneCapture* Async, TFunction<void(FCaptureOutcome&&)> Then, const double TimeoutSeconds = 60.0)
	{
		const double Deadline = FPlatformTime::Seconds() + TimeoutSeconds;
		FAutomationTestFramework::Get().EnqueueLatentCommand(MakeShared<FFunctionLatentCommand>(
			[Held = TStrongObjectPtr<UToolCallAsyncResultSceneCapture>(Async), Then = MoveTemp(Then), Deadline]() mutable -> bool
			{
				const bool bComplete = Held.IsValid() && Held->bIsComplete;
				if (!bComplete && Held.IsValid() && FPlatformTime::Seconds() < Deadline)
				{
					return false;
				}
				FCaptureOutcome Outcome = ReadCapture(Held.Get(), /*bReportIncomplete=*/false);
				if (!bComplete)
				{
					// Reported on the test as well as in the outcome: a test that expects an error would otherwise pass on a timeout.
					Outcome.Error = TEXT("Timed out waiting for the capture.");
					Outcome.bTimedOut = true;
					ReportIncompleteCapture(*Outcome.Error);
				}
				Then(MoveTemp(Outcome));
				return true;
			}));
	}
}
