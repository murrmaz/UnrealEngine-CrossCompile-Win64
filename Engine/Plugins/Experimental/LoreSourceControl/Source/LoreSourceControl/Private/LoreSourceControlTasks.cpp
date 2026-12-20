// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LoreSourceControlTasks.h"
#include "Misc/ScopeLock.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Tasks/ManualPipe.h"

namespace LoreSourceControlTasks
{

static TUniquePtr<UE::Tasks::FManualPipe> GameThreadPipe;

static FCriticalSection DetachedTasksLock;
static TArray<UE::Tasks::FTask> DetachedTasks;

void Startup()
{
	check(IsInGameThread());

	GameThreadPipe = MakeUnique<UE::Tasks::FManualPipe>(TEXT("LoreSourceControl.GameThread"));
}

void Shutdown()
{
	check(IsInGameThread());

	// Detached work may still hand work to the game thread pipe
	ProcessDetachedUntilIdle();

	if (GameThreadPipe.IsValid())
	{
		GameThreadPipe->PumpUntilIdle();
		GameThreadPipe.Reset();
	}
}

UE::Tasks::FTask Execute(const TCHAR* InDebugName, TUniqueFunction<void()>&& InWork, TConstArrayView<UE::Tasks::FTask> InPrerequisites)
{
	return UE::Tasks::Launch(InDebugName, MoveTemp(InWork), InPrerequisites);
}

void ExecuteDetached(const TCHAR* InDebugName, TUniqueFunction<void()>&& InWork)
{
	UE::Tasks::FTask Task = Execute(InDebugName, MoveTemp(InWork));

	FScopeLock Lock(&DetachedTasksLock);

	// Completed tasks are dropped as new ones come in, so the list stays short
	DetachedTasks.RemoveAll([](const UE::Tasks::FTask& DetachedTask) { return DetachedTask.IsCompleted(); });
	DetachedTasks.Add(MoveTemp(Task));
}

void ExecuteAndWait(const TCHAR* InDebugName, TUniqueFunction<void()>&& InWork)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LoreSourceControl::Tasks::ExecuteAndWait);

	Execute(InDebugName, MoveTemp(InWork)).Wait();
}

UE::Tasks::FTask ExecuteOnGameThread(const TCHAR* InDebugName, TUniqueFunction<void()>&& InWork)
{
	if (IsInGameThread())
	{
		InWork();
		return UE::Tasks::MakeCompletedTask<void>();
	}
	else
	{
		check(GameThreadPipe.IsValid());

		// Waiting on (or depending on) the pipe task itself lets the waiting thread retract and run it,
		// so hand out a task that only depends on an event the work triggers.
		UE::Tasks::FTaskEvent WorkCompleted(InDebugName);

		GameThreadPipe->Launch(InDebugName,
			[Work = MoveTemp(InWork), WorkCompleted]() mutable
			{
				Work();
				WorkCompleted.Trigger();
			}
		);

		return UE::Tasks::Launch(
			InDebugName,
			[]() {}, UE::Tasks::Prerequisites(WorkCompleted),
			UE::Tasks::ETaskPriority::Normal,
			UE::Tasks::EExtendedTaskPriority::Inline
		);
	}
}

void ExecuteOnGameThreadAndWait(const TCHAR* InDebugName, TUniqueFunction<void()>&& InWork)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LoreSourceControl::Tasks::ExecuteOnGameThreadAndWait);

	ExecuteOnGameThread(InDebugName, MoveTemp(InWork)).Wait();
}

void ProcessGameThreadUntilIdle()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LoreSourceControl::Tasks::ProcessGameThreadUntilIdle);

	check(IsInGameThread());

	if (GameThreadPipe.IsValid())
	{
		GameThreadPipe->PumpUntilIdle();
	}
}

void ProcessDetachedUntilIdle()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(LoreSourceControl::Tasks::ProcessDetachedUntilIdle);

	TArray<UE::Tasks::FTask> Tasks;
	{
		FScopeLock Lock(&DetachedTasksLock);
		Tasks = MoveTemp(DetachedTasks);
	}

	UE::Tasks::Wait(Tasks);
}

}
