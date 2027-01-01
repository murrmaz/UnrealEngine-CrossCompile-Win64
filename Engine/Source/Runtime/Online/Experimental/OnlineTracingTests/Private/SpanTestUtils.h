// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Algo/Count.h"
#include "Async/Fundamental/Scheduler.h"
#include "Async/Future.h"
#include "Async/Mutex.h"
#include "Async/RecursiveMutex.h"
#include "Async/UniqueLock.h"
#include "Containers/Array.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "CoreTypes.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTLS.h"
#include "HAL/PlatformTime.h"
#include "HAL/Thread.h"
#include "LogTestUtils.h"
#include "Logging/LogCategory.h"
#include "Logging/LogVerbosity.h"
#include "Logging/StructuredLog.h"
#include "Misc/AssertionMacros.h"
#include "Misc/FeedbackContext.h"
#include "Misc/Optional.h"
#include "Misc/StringBuilder.h"
#include "Misc/Timespan.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/TraceIds.h"
#include "Tasks/Task.h"
#include "UObject/NameTypes.h"
#include "Templates/Function.h"
#include "Templates/UnrealTemplate.h"
#include "TestHarness.h"

#include <atomic>

namespace UE::Online::Trace::TestUtils
{

/** What every first-drop Warning of the provider's drain contains. */
inline const TCHAR* const FirstDropWarningText = TEXT("[Visibility][first_drop]");

/** True when both contexts carry the same ids, flags and origin, including whether the peer was trusted. */
inline bool IsSameContext(const FSpanContext& A, const FSpanContext& B)
{
	return A == B;
}

/** A local context has LocalFlags as a provider sets them, so it records by default; a remote one never has any. */
inline FSpanContext MakeContext(const uint8 Seed, const ETraceFlags Flags, const ESpanContextOrigin Origin = ESpanContextOrigin::Local, const ESpanLocalFlags LocalFlags = ESpanLocalFlags::Recorded)
{
	uint8 TraceBytes[FTraceId::NumBytes] = {};
	uint8 SpanBytes[FSpanId::NumBytes] = {};
	TraceBytes[0] = Seed;
	TraceBytes[FTraceId::NumBytes - 1] = 0xA0;
	SpanBytes[0] = Seed;
	SpanBytes[FSpanId::NumBytes - 1] = 0x0B;
	return Private::FSpanAccess::WithLocalFlags(FSpanContext(FTraceId(TraceBytes), FSpanId(SpanBytes), Flags, Origin), LocalFlags);
}

/** How long a test waits for work on another thread, so a deadlock stops the run instead of hanging it. */
inline const FTimespan MaxWait = FTimespan::FromSeconds(30);

/** The test target's allocator does not round, so a byte count pinned for it holds only where this is false. */
inline bool AllocatorRounds()
{
	return FMemory::QuantizeSize(7000, 8) != 7000 || FMemory::QuantizeSize(1048577, 64) != 1048577;
}

/** Waits, bounded by MaxWait, until Done; true when Done held. */
template <typename DoneType>
bool WaitUntil(DoneType&& Done)
{
	const double GiveUpAt = FPlatformTime::Seconds() + MaxWait.GetTotalSeconds();
	while (!Done() && FPlatformTime::Seconds() < GiveUpAt)
	{
		FPlatformProcess::Sleep(0.001f);
	}
	return Done();
}

/**
 * Waits for Future. Work still running after MaxWait may hold references into the test's stack, so the run stops
 * with a fatal error instead of failing the test and running the next one over memory the work still writes.
 */
template <typename ResultType>
void RequireFinished(const TFuture<ResultType>& Future)
{
	if (!Future.WaitFor(MaxWait))
	{
		LowLevelFatalError(TEXT("Work on another thread did not finish within %.0f seconds and may still use the test's stack; stopping the run."), MaxWait.GetTotalSeconds());
	}
}

/**
 * Waits for Task as RequireFinished waits for a future, stopping the run if it does not finish within MaxWait. The wait
 * may run Task on this thread, so a test of what a task sees on a worker waits under a context of its own.
 */
template <typename ResultType>
void RequireFinished(const UE::Tasks::TTask<ResultType>& Task)
{
	if (!Task.Wait(MaxWait))
	{
		LowLevelFatalError(TEXT("A task did not finish within %.0f seconds and may still use the test's stack; stopping the run."), MaxWait.GetTotalSeconds());
	}
}

/**
 * Gives UE::Tasks worker threads while it lives, when it has none, as in this test program: a task launched without
 * workers runs at once on the launching thread. Skips the test on a platform without threads.
 *
 * StartWorkers and StopWorkers do not wait for a task launched by any thread but this one and the workers, and such a
 * launch can meet the scheduler's queues half set up or half torn down. So a thread a test starts is an FJoinedThread,
 * gone before the test ends, and never the thread of Async(EAsyncExecution::Thread), which launches a task to delete
 * itself after its future is set.
 */
class FScopedTaskWorkers
{
public:
	FScopedTaskWorkers()
	{
		if (!FPlatformProcess::SupportsMultithreading())
		{
			SKIP("This platform runs no other threads.");
		}
		if (LowLevelTasks::FScheduler::Get().GetNumWorkers() == 0)
		{
			LowLevelTasks::FScheduler::Get().StartWorkers(/*NumForegroundWorkers*/ 2);
			bStarted = true;
		}
	}

	~FScopedTaskWorkers()
	{
		if (bStarted)
		{
			LowLevelTasks::FScheduler::Get().StopWorkers();
		}
	}

	FScopedTaskWorkers(const FScopedTaskWorkers&) = delete;
	FScopedTaskWorkers& operator=(const FScopedTaskWorkers&) = delete;

private:
	bool bStarted = false;
};

/**
 * Runs Work on a new thread, which Join, or else the destructor, waits for and joins: once that returns the thread has
 * ended and has launched nothing, so it cannot race the next test's FScopedTaskWorkers. The caller skips the test on a
 * platform without threads.
 */
class FJoinedThread
{
public:
	explicit FJoinedThread(TUniqueFunction<void()>&& Work)
	{
		TPromise<void> Finished;
		Done = Finished.GetFuture();
		Thread = FThread(TEXT("OnlineTracingTests Thread"), [Work = MoveTemp(Work), Finished = MoveTemp(Finished)]() mutable
		{
			Work();
			Finished.SetValue();
		});
	}

	~FJoinedThread()
	{
		if (Thread.IsJoinable())
		{
			Join();
		}
	}

	FJoinedThread(FJoinedThread&&) = default;
	FJoinedThread(const FJoinedThread&) = delete;
	FJoinedThread& operator=(const FJoinedThread&) = delete;

	/** Waits for Work as RequireFinished does, stopping the run if it does not finish within MaxWait, then joins. */
	void Join()
	{
		RequireFinished(Done);
		Thread.Join();
	}

private:
	TFuture<void> Done;
	FThread Thread;
};

/**
 * Arrive waits until all threads arrived or Wait passed; the test requires AllArrived after joining, so a thread
 * that never started fails the test instead of hanging it. Once one arrival gives up, AllArrived stays false.
 */
class FStartBarrier
{
public:
	explicit FStartBarrier(const int32 InNumThreads, const FTimespan Wait = MaxWait)
		: NumThreads(InNumThreads)
		, GiveUpAt(FPlatformTime::Seconds() + Wait.GetTotalSeconds())
	{
	}

	FStartBarrier(const FStartBarrier&) = delete;
	FStartBarrier& operator=(const FStartBarrier&) = delete;

	void Arrive()
	{
		NumArrived.fetch_add(1);
		while (NumArrived.load() < NumThreads && FPlatformTime::Seconds() < GiveUpAt)
		{
			FPlatformProcess::Yield();
		}
		if (NumArrived.load() < NumThreads)
		{
			bGaveUp.store(true);
		}
	}

	bool AllArrived() const
	{
		return !bGaveUp.load() && NumArrived.load() == NumThreads;
	}

private:
	const int32 NumThreads;
	const double GiveUpAt;
	std::atomic<int32> NumArrived = 0;
	std::atomic<bool> bGaveUp = false;
};

/**
 * Runs Work on a new thread and waits for it to finish, stopping the run if it does not finish within MaxWait. Skips
 * the test on a platform without threads.
 */
inline void RunOnOtherThread(TUniqueFunction<void()>&& Work)
{
	// Without threads Work would not run on another thread, and a test of cross-thread behavior would prove nothing.
	if (!FPlatformProcess::SupportsMultithreading())
	{
		SKIP("This platform runs no other threads.");
	}
	const uint32 CallerThreadId = FPlatformTLS::GetCurrentThreadId();
	uint32 WorkerThreadId = CallerThreadId;
	FJoinedThread Thread([&WorkerThreadId, Work = MoveTemp(Work)]()
	{
		WorkerThreadId = FPlatformTLS::GetCurrentThreadId();
		Work();
	});
	Thread.Join();
	CHECK(WorkerThreadId != CallerThreadId);
}

/**
 * Keeps an expected ensure from stopping an attached debugger, which a handled ensure still does, so one on a thread the
 * test waits for cannot outlast MaxWait; a same-thread test uses it only to spare the debugger those breaks. The flag
 * is not atomic, so it is set only with a debugger attached, where the test gives up being race-free for that: make it
 * before that thread starts.
 */
class FScopedIgnoreDebugger
{
public:
	FScopedIgnoreDebugger()
	{
#if !UE_BUILD_SHIPPING
		if (FPlatformMisc::IsDebuggerPresent())
		{
			IgnoreDebugger.Emplace(GIgnoreDebugger, true);
		}
#endif
	}

	FScopedIgnoreDebugger(const FScopedIgnoreDebugger&) = delete;
	FScopedIgnoreDebugger& operator=(const FScopedIgnoreDebugger&) = delete;

private:
#if !UE_BUILD_SHIPPING
	TOptional<TGuardValue<bool>> IgnoreDebugger;
#endif
};

/**
 * Takes every Warning and Error line while it lives, from any thread since GWarn is process-wide, so a test asserts
 * them and none reaches the console; passes the rest on. Lines are kept under a lock: read them once the logging
 * threads have finished.
 */
class FScopedWarningCapture final : public FFeedbackContext
{
public:
	/** With OnlyContaining set, it takes only the Warning and Error lines that contain it, and passes the rest on. */
	explicit FScopedWarningCapture(const TCHAR* const InOnlyContaining = nullptr)
		: Previous(GWarn)
		, OnlyContaining(InOnlyContaining)
	{
		GWarn = this;
		if (LogOnlineTracing.GetVerbosity() < ELogVerbosity::Warning)
		{
			RaisedVerbosity.Emplace(LogOnlineTracing, ELogVerbosity::Warning);
		}
	}

	virtual ~FScopedWarningCapture() override
	{
		GWarn = Previous;
	}

	FScopedWarningCapture(const FScopedWarningCapture&) = delete;
	FScopedWarningCapture& operator=(const FScopedWarningCapture&) = delete;

	virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category) override
	{
		if (!Take(Text, Verbosity, Category) && Previous)
		{
			Previous->Serialize(Text, Verbosity, Category);
		}
	}

	/** FFeedbackContext writes this one apart from the one above. */
	virtual void Serialize(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category, const double Time) override
	{
		if (!Take(Text, Verbosity, Category) && Previous)
		{
			Previous->Serialize(Text, Verbosity, Category, Time);
		}
	}

	virtual void SerializeRecord(const UE::FLogRecord& Record) override
	{
		if (IsKept(Record.GetVerbosity()))
		{
			TUtf8StringBuilder<256> Text;
			Record.FormatMessageTo(Text);
			FString Line(Text.ToView());
			if (Matches(Line))
			{
				const FLogCategoryBase* const Category = Record.GetCategory();
				Keep(MoveTemp(Line), Category ? FName(Category->GetCategoryName()) : FName());
				return;
			}
			if (Previous)
			{
				Previous->SerializeRecord(Record);
			}
		}
		else if (Previous)
		{
			Previous->SerializeRecord(Record);
		}
	}

	/** The Warning and Error lines taken so far, in order. */
	const TArray<FString>& GetLines() const
	{
		return Lines;
	}

	/** The category of each line taken so far, in the same order. */
	const TArray<FName>& GetCategories() const
	{
		return Categories;
	}

	/** How many lines taken so far contain Text, compared case-sensitively. */
	int32 CountLinesWith(const FStringView Text) const
	{
		return Algo::CountIf(Lines, [Text](const FString& Line) { return Line.Contains(Text, ESearchCase::CaseSensitive); });
	}

	/**
	 * Runs InOnTaken for each line taken from now on, on the logging thread, before the logging call returns, and never
	 * on two threads at once.
	 */
	void SetOnTaken(TFunction<void()>&& InOnTaken)
	{
		UE::TUniqueLock Lock(OnTakenMutex);
		OnTaken = MoveTemp(InOnTaken);
	}

private:
	static bool IsKept(const ELogVerbosity::Type Verbosity)
	{
		const ELogVerbosity::Type Level = static_cast<ELogVerbosity::Type>(Verbosity & ELogVerbosity::VerbosityMask);
		return Level == ELogVerbosity::Warning || Level == ELogVerbosity::Error;
	}

	bool Matches(const FStringView Text) const
	{
		return !OnlyContaining || Text.Contains(OnlyContaining, ESearchCase::CaseSensitive);
	}

	void Keep(FString&& Text, const FName Category)
	{
		{
			UE::TUniqueLock Lock(LinesMutex);
			Lines.Add(MoveTemp(Text));
			Categories.Add(Category);
		}
		UE::TUniqueLock Lock(OnTakenMutex);
		if (OnTaken)
		{
			OnTaken();
		}
	}

	/** Whether it kept the line. */
	bool Take(const TCHAR* const Text, const ELogVerbosity::Type Verbosity, const FName& Category)
	{
		if (!IsKept(Verbosity) || !Matches(FStringView(Text)))
		{
			return false;
		}
		Keep(FString(Text), Category);
		return true;
	}

	FFeedbackContext* Previous;
	const TCHAR* OnlyContaining;
	/** Set when an ini or the command line had the module's log below Warning. */
	TOptional<FScopedLogVerbosity> RaisedVerbosity;
	UE::FMutex LinesMutex;
	TArray<FString> Lines;
	TArray<FName> Categories;
	/** Held while OnTaken is set or runs; recursive, so a line OnTaken logs is taken too. */
	UE::FRecursiveMutex OnTakenMutex;
	TFunction<void()> OnTaken;
};

} // UE::Online::Trace::TestUtils
