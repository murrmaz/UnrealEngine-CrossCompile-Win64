// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "EventLoop/EventLoopSignal.h"
#include "EventLoop/EventLoopTimer.h"
#include "Misc/AssertionMacros.h"
#include "Misc/Timespan.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"

namespace UE::EventLoop {

/**
 * Work posted to the loop. With the default NUM_TFUNCTION_INLINE_BYTES of 24, captures of up to 16 bytes at
 * alignment 8 or less stay inside the task; larger or 16-byte-aligned captures heap-allocate when the task is built,
 * before the loop sees it. The task is relocated bitwise when it moves.
 */
using FAsyncTask = TUniqueFunction<void()>;
using FOnShutdownComplete = TUniqueFunction<void()>;

class IEventLoop
{
public:
	virtual ~IEventLoop() = default;

	/**
	 * Initialize the event loop.
	 * 
	 * NOT thread safe.
	 */
	virtual bool Init() = 0;

	/**
	 * Requests shutdown of the event loop. May be called from any thread.
	 *
	 * Shutdown completes inside the next call to RunOnce, which runs one last iteration, shuts down the IO
	 * manager, calls every OnShutdownComplete on the thread running the loop and returns false. A request
	 * made after shutdown has completed calls OnShutdownComplete immediately on the calling thread.
	 *
	 * A loop must always be shut down before it is destroyed: call RequestShutdown, then keep calling
	 * RunOnce until it returns false (Run does this). Never destroy a loop whose shutdown is pending. Its
	 * IO manager would not be shut down and its callbacks would never be called.
	 *
	 * Thread safe.
	 */
	virtual void RequestShutdown(FOnShutdownComplete&& OnShutdownComplete = FOnShutdownComplete()) = 0;

	/**
	 * Set a new timer. The timer callback will be triggered from within the call to RunOnce,
	 * which may occur on a different thread from the one which set the timer.
	 * 
	 * Thread safe.
	 *
	 * @param Callback Callback to call when timer fires.
	 * @param InRate The amount of time between set and firing.
	 * @param InbRepeat true to keep firing at Rate intervals, false to fire only once.
	 * @param InFirstDelay The time for the first iteration of a looping timer.
	 * @return handle to the registered timer.
	 */
	virtual FTimerHandle SetTimer(FTimerCallback&& Callback, FTimespan InRate, bool InbRepeat = false, TOptional<FTimespan> InFirstDelay = TOptional<FTimespan>()) = 0;

	/**
	* Clears a previously set timer.
	* 
	* Thread safe.
	*
	* @param InHandle The handle of the timer to clear.
	* @param OnTimerCleared Callback to be fired when the timer has been removed. The callback will
	*                       be fired from within the event loops RunOnce method.
	*/
	virtual void ClearTimer(FTimerHandle& InHandle, FOnTimerCleared&& OnTimerCleared = FOnTimerCleared()) = 0;

	/**
	* Post a task to be run by the event loop. Queues the task to be run and signals the event loop to wake.
	* The task's captures stay inline up to the budget on FAsyncTask; beyond it the task allocates when it is built.
	* 
	* Thread safe.
	*
	* @param Task The task to be run.
	*/
	virtual void PostAsyncTask(FAsyncTask&& Task) = 0;

	/**
	 * Register a signal. Its callback runs on the loop thread at most once per iteration, after timers and before
	 * posted tasks, however many times the signal was triggered. After the loop has shut down, registration does
	 * nothing. A loop that does not support signals leaves the signal unregistered.
	 *
	 * Thread safe.
	 *
	 * @param Signal The caller-owned signal; it must outlive its registration.
	 * @param Callback Callback to call when the signal has been triggered.
	 */
	virtual void RegisterSignal(FEventLoopSignal& Signal, FSignalCallback&& Callback)
	{
		ensureMsgf(false, TEXT("This event loop does not support signals."));
	}

	/**
	 * Unregister a signal. On the loop thread a listed signal is unregistered at once and a pending trigger is
	 * dropped; otherwise, a registration still queued from another thread included, it is unregistered when the
	 * loop thread next drains its tasks, and the callback may run until then. Shutdown completion detaches every
	 * signal; an unregistration racing it may not run its completion.
	 *
	 * Thread safe.
	 *
	 * @param Signal The signal to unregister.
	 * @param OnUnregistered Callback to be fired once the signal has been unregistered: on the loop thread, or on the
	 *                       caller's thread when the loop has already shut down or does not support signals. It fires
	 *                       whether or not the signal was registered with this loop.
	 */
	virtual void UnregisterSignal(
		FEventLoopSignal& Signal,
		FOnSignalUnregistered&& OnUnregistered = FOnSignalUnregistered())
	{
		ensureMsgf(false, TEXT("This event loop does not support signals."));
		if (OnUnregistered)
		{
			OnUnregistered();
		}
	}

	/*
	 * Run the event loop until shutdown is called.
	 * The event loop will wake up when a timer needs to run, an async task has been posted or a signal has been
	 * triggered.
	 * 
	 * NOT thread safe.
	 */
	virtual void Run() = 0;

	/*
	 * Run one iteration of the event loop.
	 * 
	 * NOT thread safe.
	 * 
	 * @param WaitTime Maximum amount of time to wait for events.
	 * @return true if RunOnce should be called again, false once shutdown has completed.
	 */
	virtual bool RunOnce(FTimespan WaitTime) = 0;

	/*
	 * Return the event loops current loop time.
	 * 
	 * NOT thread safe.
	 * 
	 * @return the time the event loop last woke up.
	 */
	virtual FTimespan GetLoopTime() const = 0;
};

/* UE::EventLoop */ }
