// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Tasks/Pipe.h"

#include "RL5Module.h"
#include "RL5Residency.h"

// The pipe's one launch. The highest background level: a free has no deadline, no foreground worker dequeues it in the
// frame's parallel phase, and a background worker takes it ahead of every other background job.
template <typename FReleased>
void FRL5Residency::ReleaseOnAWorker(FReleased Released)
{
	// Held by a shared reference: the commit's work is copyable, and FReleased may be move-only.
	if (UE::RL5Module::Private::DeferredToCommit([&Released] { return [Handed = MakeShared<FReleased>(MoveTemp(Released))] { ReleaseOnAWorker(MoveTemp(*Handed)); }; }))
	{
		return;
	}
	FRL5Module::GetReleasePipe().Launch(UE_SOURCE_LOCATION, [Handed = MoveTemp(Released)]() mutable
	{
		CountTheDestroyed(Handed);
		[[maybe_unused]] const FReleased Ended = MoveTemp(Handed);
	}, UE::Tasks::ETaskPriority::BackgroundHigh);
}
