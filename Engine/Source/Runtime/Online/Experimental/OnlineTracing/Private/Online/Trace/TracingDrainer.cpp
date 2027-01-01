// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingDrainer.h"

#include "EventLoop/EventLoop.h"
#include "EventLoop/EventLoopIOManagerNull.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "HAL/RunnableThread.h"
#include "Logging/StructuredLog.h"
#include "Misc/MonotonicTime.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingSharedWrites.h"

#include <atomic>

// FTracingDrainer: threads it cannot make, stops that time out, and loops they abandon.
#define UE_ONLINE_TRACE_DRAINER_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Drainer", EventName, Fmt, ##__VA_ARGS__)

#define UE_ONLINE_TRACE_DRAINER_LOGFMT_EVENT(Level, EventName) \
	UE_ONLINE_TRACE_LOGFMT_EVENT_IMPL(Level, "Drainer", EventName)

namespace UE::Online::Trace
{

FTracingDrainer::FTracingDrainer(FSpanPool& InPool, const FTimespan InDrainInterval, const int32 InBudget)
	: Pool(InPool)
	, DrainInterval(FMath::Max(InDrainInterval, FTimespan::Zero()))
	, Budget(FMath::Max(InBudget, 1))
{
	// The signal it triggers lives as long as the drainer.
	Pool.SetWakeHook([this]()
	{
		Wake();
	});
}

FTracingDrainer::~FTracingDrainer()
{
	StopDraining();
	if (bAbandoned.load(std::memory_order_relaxed))
	{
		// Only a drainer freed after a stop timed out, which production never frees. Its abandoned loop reads this
		// drainer and the pool until its shutdown completes, so the drainer stays until then.
		if (!bShutdownRequested)
		{
			while (NumWakesInFlight.load() != 0)
			{
				FPlatformProcess::Yield();
			}
			RequestLoopShutdown();
		}
		if (!bAbandonedLoopRuns)
		{
			// A ticked loop never runs again, so nothing else would complete its shutdown.
			RunTickedLoopToShutdown();
			delete AbandonedThread;
			delete RunLoop;
			return;
		}
		bool bReported = false;
		while (!ShutdownComplete.WaitFor(FMonotonicTimeSpan::FromSeconds(StopWaitSeconds)))
		{
			if (!bReported)
			{
				UE_ONLINE_TRACE_DRAINER_LOGFMT_EVENT(Error, "free_waits_for_abandoned_loop");
				bReported = true;
			}
		}
		if (AbandonedThread)
		{
			AbandonedThread->Kill(/*bShouldWait*/ true);
			delete AbandonedThread;
		}
		delete RunLoop;
	}
}

void FTracingDrainer::StartDraining(const FMakeThread MakeThread)
{
	if (bRunning)
	{
		return;
	}
	if (bAbandoned.load(std::memory_order_relaxed))
	{
		// The abandoned loop may still run with the signal registered: a new loop would share both.
		UE_ONLINE_TRACE_DRAINER_LOGFMT_EVENT(Error, "start_refused_abandoned_loop");
		return;
	}
	// A loop initializes once.
	Loop = MakeUnique<FLoop>();
	RunLoop = Loop.Get();
	ShutdownComplete.Reset();
	bShutdownRequested = false;
	FlushTimer.Invalidate();
	// A wake dropped while stopped never comes again, since a push onto a non-empty list does not wake.
	bDrainAtOnce = true;
	Pool.RequestClockResync();
	bRunning = true;
	bTakingWakes.store(true);
	bool bCallerTicks = false;
	Thread = MakeThread(*this, bCallerTicks);
	if (Thread == nullptr && !bCallerTicks)
	{
		// The loop never ran and its signal was never registered, so no wake in flight can reach it.
		UE_ONLINE_TRACE_DRAINER_LOGFMT(Error, "thread_not_created", "MaxLiveSpans=[{max_live_spans}]",
			Pool.GetNumSlots());
		bTakingWakes.store(false);
		bRunning = false;
		RunLoop = nullptr;
		Loop.Reset();
		return;
	}
	checkf(Thread == nullptr || Thread->GetThreadType() != FRunnableThread::ThreadType::Forkable, TEXT("A drainer takes a real or a fake thread, never one not yet forked."));
	bTicked = Thread == nullptr || Thread->GetThreadType() == FRunnableThread::ThreadType::Fake;
	if (Thread == nullptr)
	{
		Init();
	}
}

void FTracingDrainer::StopDraining()
{
	if (!bRunning)
	{
		return;
	}
	bRunning = false;
	// Sequentially consistent, as Wake's count and check are: either a wake sees the drainer stopped, or this sees it
	// in flight and waits, so no trigger reaches the loop once it is freed.
	bTakingWakes.store(false);
	const double GiveUpAt = FPlatformTime::Seconds() + StopWaitSeconds;
	while (NumWakesInFlight.load() != 0 && FPlatformTime::Seconds() < GiveUpAt)
	{
		FPlatformProcess::Yield();
	}
	bool bStopped = NumWakesInFlight.load() == 0;
	if (bStopped)
	{
		RequestLoopShutdown();
		if (!bTicked)
		{
			bStopped = ShutdownComplete.WaitFor(FMonotonicTimeSpan::FromSeconds(StopWaitSeconds));
		}
		else
		{
			RunTickedLoopToShutdown();
		}
	}
	if (!bStopped)
	{
		// Freeing the loop or its thread now could free what a wake or the loop still uses.
		UE_ONLINE_TRACE_DRAINER_LOGFMT(Error, "stop_timed_out", "WakesInFlight=[{wakes_in_flight}]",
			NumWakesInFlight.load());
		// Released, never freed: RunLoop keeps it for the signal handler, the timers and any tick still to come.
		[[maybe_unused]] FLoop* const Abandoned = Loop.Release();
		if (Thread && bTicked)
		{
			// A fake thread leaves the engine's ticks.
			Thread->Kill(/*bShouldWait*/ false);
		}
		AbandonedThread = Thread;
		Thread = nullptr;
		bAbandonedLoopRuns = !bTicked;
		bTicked = false;
		// Release, paired with IsAbandoned's acquire.
		bAbandoned.store(true, std::memory_order_release);
		return;
	}
	if (Thread)
	{
		Thread->Kill(/*bShouldWait*/ true);
		delete Thread;
		Thread = nullptr;
	}
	RunLoop = nullptr;
	Loop.Reset();
	bTicked = false;
	bDrainAtOnce = false;
}

void FTracingDrainer::RequestLoopShutdown()
{
	RunLoop->RequestShutdown([this]()
	{
		ShutdownComplete.Notify();
#if UE_ONLINE_TRACING_TEST_SEAMS
		if (ShutdownCompleteHook)
		{
			ShutdownCompleteHook();
		}
#endif
	});
	bShutdownRequested = true;
}

void FTracingDrainer::RunTickedLoopToShutdown()
{
	// A loop is never freed with its shutdown pending: RunOnce returns false once the shutdown completes, at the end of
	// its next iteration.
	bStopping = true;
	while (RunLoop->RunOnce(FTimespan::Zero()))
	{
	}
	bStopping = false;
}

void FTracingDrainer::TickOnce()
{
	if (bRunning && Thread == nullptr)
	{
		Tick();
	}
}

bool FTracingDrainer::Init()
{
	if (!ensure(RunLoop->Init()))
	{
		UE_ONLINE_TRACE_DRAINER_LOGFMT_EVENT(Error, "loop_init_failed");
		return false;
	}
	// On the loop's thread, so the signal is registered at once.
	RunLoop->RegisterSignal(Signal, [this]()
	{
		HandleSignal();
	});
	Signal.Trigger();
	return true;
}

uint32 FTracingDrainer::Run()
{
	RunLoop->Run();
	return 0;
}

void FTracingDrainer::Tick()
{
	RunLoop->RunOnce(FTimespan::Zero());
}

void FTracingDrainer::Wake()
{
	UE_ONLINE_TRACING_NOTE_SHARED_WRITE(Wake);
	NumWakesInFlight.fetch_add(1);
#if UE_ONLINE_TRACING_TEST_SEAMS
	if (WakeInFlightHook)
	{
		WakeInFlightHook();
	}
#endif
	if (bTakingWakes.load())
	{
		// Nothing allocates.
		UE_ONLINE_TRACING_NOTE_SHARED_WRITE(Wake);
		Signal.Trigger();
	}
	UE_ONLINE_TRACING_NOTE_SHARED_WRITE(Wake);
	NumWakesInFlight.fetch_sub(1, std::memory_order_release);
}

void FTracingDrainer::RequestDrain()
{
	bDrainRequested.store(true, std::memory_order_release);
	Wake();
}

void FTracingDrainer::HandleSignal()
{
	// Taken first, so a request a drain at once handles is not left for a later wake.
	const bool bRequested = bDrainRequested.exchange(false, std::memory_order_acquire);
	if (bDrainAtOnce || bRequested)
	{
		Drain();
		return;
	}
	ArmFlushTimer();
}

void FTracingDrainer::ArmFlushTimer()
{
	// The one allocation of a drain cycle: at most one wake, and one timer, per cycle.
	if (!FlushTimer.IsValid())
	{
		NumTimersArmed.store(NumTimersArmed.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
		FlushTimer = RunLoop->SetTimer([this]()
		{
			FlushTimer.Invalidate();
			Drain();
		}, DrainInterval);
	}
}

void FTracingDrainer::Drain()
{
	if (bStopping)
	{
		// Whoever stops drains after it, so the stop's wait holds.
		bDrainAtOnce = false;
		return;
	}
	NumDrains.store(NumDrains.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
	int32 NumTaken = 0;
	bool bSteppedAside = false;
	Pool.Pump(Budget, NumTaken, bSteppedAside);
	// Carried entries, or, when the budget ran out, spans that ended since the detach, whose wake the drain consumed.
	// By entries taken, discarded ones included, since a budget spent on discards drained no snapshot. The backlog freed
	// unseen takes none of it, so an overloaded pool drains on its timer, not at once.
	bDrainAtOnce = Pool.GetNumCarried() > 0 || (NumTaken >= Budget && Pool.HasExports());
	if (bSteppedAside)
	{
		// The bounded drain it stepped aside for may give up, and this drain used the wake its spans or a requested
		// summary were waiting on. On the timer, so it does not spin while that drain waits.
		ArmFlushTimer();
	}
	else if (bDrainAtOnce)
	{
		Signal.Trigger();
	}
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_DRAINER_LOGFMT
#undef UE_ONLINE_TRACE_DRAINER_LOGFMT_EVENT
