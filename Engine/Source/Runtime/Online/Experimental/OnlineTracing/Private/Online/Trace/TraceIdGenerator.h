// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

namespace UE::Online::Trace
{

/**
 * A per-thread source of ids: SplitMix64, a bijection of a counter, so it repeats no nonzero value within one period;
 * ids need no cryptographic strength. Reseeds before its next id once the process epoch has moved, as in a forked
 * child.
 */
#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTraceIdGeneratorTestAccess;
#endif

class FTraceIdGenerator
{
public:
	/** Nonzero; seeds first when never seeded, or seeded in another epoch. */
	uint64 Next(uint32 Epoch, uint16 ChildIndex);

	/** From real entropy mixed with the thread's id and ChildIndex. */
	void Seed(uint32 Epoch, uint16 ChildIndex);

	bool IsSeeded() const
	{
		return bSeeded;
	}

	uint32 GetEpoch() const
	{
		return SeededEpoch;
	}

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTraceIdGeneratorTestAccess;
#endif

	uint64 Counter = 0;
	uint32 SeededEpoch = 0;
	bool bSeeded = false;
};

/** Made on first use. */
FTraceIdGenerator& GetThreadTraceIdGenerator();

} // UE::Online::Trace
