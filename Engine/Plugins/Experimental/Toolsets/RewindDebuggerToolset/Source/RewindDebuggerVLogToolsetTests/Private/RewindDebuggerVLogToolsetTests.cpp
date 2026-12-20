// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Standard library
#include <limits>

// CQTest
#include "CQTest.h"

// RewindDebuggerInterface
#include "IRewindDebugger.h"

// RewindDebuggerVLogToolset
#include "RewindDebuggerVLogToolset.h"

TEST_CLASS(RewindDebuggerVLogToolsetTest, "AIAssistant.Toolsets.RewindDebuggerVLogToolset")
{
	// -- ListVisualLogEntries --

	TEST_METHOD(ListVisualLogEntries_StartAfterEnd_ReturnsError)
	{
		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, 2.0, 1.0, TEXT(""), false, TEXT(""), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("StartTraceTime"))));
	}

	TEST_METHOD(ListVisualLogEntries_NaNStart_ReturnsError)
	{
		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, std::numeric_limits<double>::quiet_NaN(), 1.0, TEXT(""), false, TEXT(""), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("finite"))));
	}

	TEST_METHOD(ListVisualLogEntries_NaNEnd_ReturnsError)
	{
		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, 0.0, std::numeric_limits<double>::quiet_NaN(), TEXT(""), false, TEXT(""), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("finite"))));
	}

	TEST_METHOD(ListVisualLogEntries_InfiniteEnd_ReturnsError)
	{
		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, 0.0, std::numeric_limits<double>::infinity(), TEXT(""), false, TEXT(""), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("finite"))));
	}

	TEST_METHOD(ListVisualLogEntries_NegativeInfiniteStart_ReturnsError)
	{
		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, -std::numeric_limits<double>::infinity(), 1.0, TEXT(""), false, TEXT(""), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("finite"))));
	}

	TEST_METHOD(ListVisualLogEntries_UnknownVerbosity_ReturnsError)
	{
		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, 0.0, 1.0, TEXT(""), false, TEXT("Loud"), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("Unknown Verbosity"))));
	}

	TEST_METHOD(ListVisualLogEntries_NoSession_ReturnsError)
	{
		// The "no session" error only appears when a Rewind Debugger exists and has no analysis session.
		const IRewindDebugger* Debugger = IRewindDebugger::Instance();
		if (!Debugger || Debugger->GetAnalysisSession())
		{
			AddInfo(TEXT("Not run: this editor has no Rewind Debugger, or it holds an analysis session."));
			return;
		}

		const FString Result = URewindDebuggerVLogToolset::ListVisualLogEntries(0, 0.0, 1.0, TEXT(""), false, TEXT(""), false, 100, 0);
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("\"Error\""))));
		ASSERT_THAT(IsTrue(Result.Contains(TEXT("No active analysis session."))));
		ASSERT_THAT(IsFalse(Result.Contains(TEXT("\"Rows\""))));
	}
};
