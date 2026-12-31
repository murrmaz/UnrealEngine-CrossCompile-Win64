// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#include <atomic>

namespace UE::Online::Trace
{

class FTraceNameCache;

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTraceNameCacheWordTestAccess;
#endif

/**
 * Where a declared key or a scope keeps its last registry id, so instrumented code includes no registry header. A
 * copied or assigned word starts empty, since a cached id belongs to the object that looked it up.
 */
class FTraceNameCacheWord
{
public:
	constexpr FTraceNameCacheWord() = default;

	constexpr FTraceNameCacheWord(const FTraceNameCacheWord&)
	{
	}

	FTraceNameCacheWord& operator=(const FTraceNameCacheWord&)
	{
		Packed.store(0, std::memory_order_relaxed);
		return *this;
	}

private:
	friend FTraceNameCache;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTraceNameCacheWordTestAccess;
#endif

	/** Zero, which no registry epoch matches, until the first lookup. */
	mutable std::atomic<uint64> Packed = 0;

	static_assert(std::atomic<uint64>::is_always_lock_free, "A cache-word lookup must take no lock.");
};

} // UE::Online::Trace
