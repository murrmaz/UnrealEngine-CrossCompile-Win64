// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Templates/UniquePtr.h"

namespace UE::Online::Trace
{

/** Reaches the registry's insert lock and scope, and makes a holder that acts as the process-wide one without being it. */
struct FTraceNameRegistryTestAccess
{
	static UE::FMutex& GetInsertMutex(FTraceNameRegistry& Registry)
	{
		return Registry.InsertMutex;
	}

	static bool IsProcessWide(const FTraceNameRegistry& Registry)
	{
		return Registry.bProcessWide;
	}

	/** Whether Get could take the holder's lock now; false on a lock this thread holds too, as it is not recursive. */
	static bool IsHolderLockFree(FTraceNameRegistryHolder& Holder)
	{
		if (!Holder.Mutex.TryLock())
		{
			return false;
		}
		Holder.Mutex.Unlock();
		return true;
	}

	static TUniquePtr<FTraceNameRegistryHolder> MakeProcessWideHolder()
	{
		return TUniquePtr<FTraceNameRegistryHolder>(new FTraceNameRegistryHolder(FTraceNameRegistryHolder::EScope::ProcessWide));
	}
};

} // UE::Online::Trace
