// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TraceIdGenerator.h"

#include "HAL/PlatformTLS.h"
#include "HAL/PlatformTime.h"
#include "Misc/Guid.h"

namespace UE::Online::Trace
{

namespace
{
	/** The golden ratio in 64 bits, odd, so the counter visits every value. */
	constexpr uint64 Golden = 0x9E3779B97F4A7C15ull;

	/** A bijection that spreads every input bit over the output. */
	uint64 Mix(uint64 Bits)
	{
		Bits = (Bits ^ (Bits >> 30)) * 0xBF58476D1CE4E5B9ull;
		Bits = (Bits ^ (Bits >> 27)) * 0x94D049BB133111EBull;
		return Bits ^ (Bits >> 31);
	}
}

uint64 FTraceIdGenerator::Next(const uint32 Epoch, const uint16 ChildIndex)
{
	if (!bSeeded || SeededEpoch != Epoch)
	{
		Seed(Epoch, ChildIndex);
	}
	// Zero means no id, so it is drawn again; one value in 2^64.
	uint64 Bits = 0;
	while (Bits == 0)
	{
		Counter += Golden;
		Bits = Mix(Counter);
	}
	return Bits;
}

void FTraceIdGenerator::Seed(const uint32 Epoch, const uint16 ChildIndex)
{
	// The thread id, child index, cycle counter and address are mixed into the GUID's entropy, so generators made at
	// once on other threads or in other children differ even if it repeats.
	// 64 bits suffice: ids must be unique, not secret, and two seeds match about once in 2^32 generators.
	const FGuid Guid = FGuid::NewGuid();
	const uint64 GuidBits = Mix((static_cast<uint64>(Guid.A) << 32) | Guid.B) ^ ((static_cast<uint64>(Guid.C) << 32) | Guid.D);
	const uint64 Identity = (static_cast<uint64>(FPlatformTLS::GetCurrentThreadId()) << 32) ^ (static_cast<uint64>(ChildIndex) << 16) ^ Epoch;
	Counter = Mix(GuidBits ^ Mix(Identity ^ FPlatformTime::Cycles64() ^ reinterpret_cast<UPTRINT>(this)));
	SeededEpoch = Epoch;
	bSeeded = true;
}

FTraceIdGenerator& GetThreadTraceIdGenerator()
{
	// Module-safe, as thread-local state outside the interface module must be.
	UE_MODULE_SAFE_THREAD_LOCAL(FTraceIdGenerator, Generator);
	return Generator;
}

} // UE::Online::Trace
