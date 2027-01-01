// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/ManualResetEvent.h"
#include "CoreTypes.h"
#include "EventLoop/EventLoopSignal.h"
#include "EventLoop/EventLoopTimer.h"
#include "HAL/Runnable.h"
#include "Misc/SingleThreadRunnable.h"
#include "Misc/Timespan.h"
#include "Templates/Function.h"
#include "Templates/UniquePtr.h"

#include <atomic>

class FRunnableThread;

namespace UE::EventLoop
{
class FIOManagerNull;
struct FEventLoopDefaultTraits;
template <typename IOManagerType, typename Traits>
class TEventLoop;
}

namespace UE::Online::Trace
{

class FSpanPool;

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingDrainerTestAccess;
#endif

/**
 * Drains a span pool on an event loop: the pool's wake triggers a signal that arms a one-shot flush timer, and the
 * timer drains up to a budget. Start and stop it on one thread; each start makes a new loop.
 */
class FTracingDrainer final : public FRunnable, private FSingleThreadRunnable
{
public:
	/** Null with bOutCallerTicks set: the starter's thread ticks it. Null without it: no thread could be made. */
	using FMakeThread = TFunctionRef<FRunnableThread*(FRunnable& Runnable, bool& bOutCallerTicks)>;

	/** The signal lives as long as the drainer, so a wake from any thread at any time is safe. */
	FTracingDrainer(FSpanPool& InPool, FTimespan InDrainInterval, int32 InBudget);
	virtual ~FTracingDrainer() override;

	FTracingDrainer(const FTracingDrainer&) = delete;
	FTracingDrainer& operator=(const FTracingDrainer&) = delete;

	/**
	 * Drains once after starting, so a wake missed while stopped is not lost. Refused, with an Error, once a stop has
	 * abandoned a loop; a thread that cannot be made logs an Error and leaves it stopped.
	 */
	void StartDraining(FMakeThread MakeThread);

	/**
	 * Drains nothing, even when a drain is due. Waits a bounded time for wakes in flight, and for an own-thread loop's
	 * shutdown; a ticked loop is ticked here until its shutdown completes. A loop that does not stop in time is left
	 * running, with an Error, and every later start is refused.
	 */
	void StopDraining();

	bool IsRunning() const
	{
		return bRunning;
	}

	/** A stop timed out and left its loop running. */
	bool IsAbandoned() const
	{
		// Acquire, paired with the stop's release: replay reads it from any thread.
		return bAbandoned.load(std::memory_order_acquire);
	}

	/** Rather than ticks from the engine or a test. */
	bool HasOwnThread() const
	{
		return Thread != nullptr && !bTicked;
	}

	/** A drain in the next cycle, empty or not. Any thread; allocates nothing; nothing while stopped. */
	void RequestDrain();

	/** Only on the thread that started a drainer with no thread. */
	void TickOnce();

	//~ Begin FRunnable Interface
	virtual bool Init() override;
	virtual uint32 Run() override;
	virtual FSingleThreadRunnable* GetSingleThreadInterface() override
	{
		return this;
	}
	//~ End FRunnable Interface

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingDrainerTestAccess;
#endif

	using FLoop = UE::EventLoop::TEventLoop<UE::EventLoop::FIOManagerNull, UE::EventLoop::FEventLoopDefaultTraits>;

	//~ Begin FSingleThreadRunnable Interface
	virtual void Tick() override;
	//~ End FSingleThreadRunnable Interface

	/** Any thread. Counted while it runs, so a stop can wait until no trigger is in flight into a loop it will free. */
	void Wake();

	/** On the loop: a carried-over drain runs at once, else a wake arms the flush timer. */
	void HandleSignal();

	/** On the loop: unless one is armed already. */
	void ArmFlushTimer();

	/** On the loop: triggers the signal again when spans are left over, or arms the flush timer when Pump stepped aside. */
	void Drain();

	/** Once no wake is in flight; ShutdownComplete is notified when the loop completes it. */
	void RequestLoopShutdown();

	/** On the thread that ticks the loop, after RequestLoopShutdown. */
	void RunTickedLoopToShutdown();

	FSpanPool& Pool;
	const FTimespan DrainInterval;
	const int32 Budget;
	UE::EventLoop::FEventLoopSignal Signal;
	TUniquePtr<FLoop> Loop;
	/** The loop the signal and timers run on; outlives Loop when a stop abandons it, until the destructor. */
	FLoop* RunLoop = nullptr;
	FRunnableThread* Thread = nullptr;
	/** Never freed in production. */
	FRunnableThread* AbandonedThread = nullptr;
	/** A member, so the loop thread never signals a freed event. */
	UE::FManualResetEvent ShutdownComplete;
	UE::EventLoop::FTimerHandle FlushTimer;
	/** The starter's thread or the engine ticks the loop. */
	bool bTicked = false;
	bool bRunning = false;
	/** Set for good; written on the stopping thread, read from any. */
	std::atomic<bool> bAbandoned = false;
	/**
	 * Whether the abandoned loop runs on its own thread, which may still read this drainer; false when it was ticked.
	 */
	bool bAbandonedLoopRuns = false;
	/** Whether RequestShutdown was called on the loop; false when a stop timed out waiting for wakes in flight. */
	bool bShutdownRequested = false;
	/** For the wakes in flight, then as long again for an own-thread loop to shut down. */
	double StopWaitSeconds = 10.0;
	/** On the loop: the next signal drains at once. */
	bool bDrainAtOnce = false;
	/** While a ticked loop is run to its shutdown, where a drain due does not run. */
	bool bStopping = false;
	/** Taken by the next signal, which then drains at once. */
	std::atomic<bool> bDrainRequested = false;
	/** Cleared first when stopping. */
	std::atomic<bool> bTakingWakes = false;
	/** Between their check of bTakingWakes and the end of their trigger. */
	std::atomic<int32> NumWakesInFlight = 0;
#if UE_ONLINE_TRACING_TEST_SEAMS
	/** Runs in a wake once it counts itself in flight, so a test can hold it there. */
	TFunction<void()> WakeInFlightHook;
	/** Runs when a loop completes its shutdown, so a test sees one completed after the drainer is freed. */
	TFunction<void()> ShutdownCompleteHook;
#endif
	/** Written only on the loop; read by no production path. */
	std::atomic<uint64> NumTimersArmed = 0;
	std::atomic<uint64> NumDrains = 0;
};

} // UE::Online::Trace
