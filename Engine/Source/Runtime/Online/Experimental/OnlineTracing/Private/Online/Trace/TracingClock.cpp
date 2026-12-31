// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingClock.h"

#include "HAL/PlatformTime.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/DateTime.h"

namespace UE::Online::Trace
{

namespace
{
	/** The engine has no sub-millisecond wall clock, so every duration comes from the cycles. */
	class FPlatformTracingClock final : public ITracingClock
	{
	public:
		virtual uint64 GetCycles() const override
		{
			return FPlatformTime::Cycles64();
		}

		virtual double GetSecondsPerCycle() const override
		{
			return FPlatformTime::GetSecondsPerCycle64();
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			// As log timestamps read it. A wall-clock step since the engine last rebased its estimate is missed by a
			// re-sync before the engine's foreground handler, and the anchor keeps it until the next re-sync.
			const FTimespan SinceEpoch = FDateTime::UtcNow() - FDateTime(1970, 1, 1);
			constexpr int64 NanosecondsPerTick = 1000000000 / ETimespan::TicksPerSecond;
			// Past what int64 nanoseconds hold: a failed read.
			return SinceEpoch.GetTicks() > MAX_int64 / NanosecondsPerTick ? -1 : SinceEpoch.GetTicks() * NanosecondsPerTick;
		}
	};
}

ITracingClock& GetPlatformTracingClock()
{
	static FPlatformTracingClock Clock;
	return Clock;
}

bool FTracingTimeAnchor::Resync(const ITracingClock& Clock)
{
	// The wall read between two cycle reads, paired with their midpoint; a pair wider than MaxResyncGapSeconds, as
	// after a preemption, is read again a few times, keeping the closest.
	const double SecondsPerCycle = Clock.GetSecondsPerCycle();
	const uint64 MaxGapCycles = SecondsPerCycle > 0.0 ? static_cast<uint64>(MaxResyncGapSeconds / SecondsPerCycle) : 0;
	uint64 Cycles = 0;
	int64 Nanoseconds = -1;
	uint64 BestGap = TNumericLimits<uint64>::Max();
	for (int32 Try = 0; Try < MaxResyncTries && BestGap > MaxGapCycles; ++Try)
	{
		const uint64 Before = Clock.GetCycles();
		const int64 Read = Clock.GetUnixNanoseconds();
		const uint64 After = FMath::Max(Clock.GetCycles(), Before);
		if (Read < 0)
		{
			return false;
		}
		if (After - Before < BestGap)
		{
			BestGap = After - Before;
			Cycles = Before + BestGap / 2;
			Nanoseconds = Read;
		}
	}
	AnchorCycles = Cycles;
	AnchorNanoseconds = Nanoseconds;
	NanosecondsPerCycle = SecondsPerCycle * 1e9;
	bValid = true;
	bClamped = false;
	if (bConverted)
	{
		// A wall clock that stepped back would map the latest count converted earlier than it was: raise the anchor.
		const int64 Remapped = Map(LastCycles);
		if (Remapped < LastNanoseconds)
		{
			AnchorNanoseconds += LastNanoseconds - Remapped;
			bClamped = true;
		}
	}
	return true;
}

int64 FTracingTimeAnchor::Convert(const uint64 Cycles)
{
	const int64 Nanoseconds = Map(Cycles);
	// The latest count's time under this anchor, not only the latest time: an older count converted after a forward
	// re-sync then raises the anchor at a step back for each count after it, not only for those after the latest.
	if (!bConverted || Cycles >= LastCycles)
	{
		LastCycles = Cycles;
	}
	const int64 LatestNanoseconds = Cycles == LastCycles ? Nanoseconds : Map(LastCycles);
	LastNanoseconds = bConverted ? FMath::Max(LastNanoseconds, LatestNanoseconds) : Nanoseconds;
	bConverted = true;
	return Nanoseconds;
}

FTracingTimeAnchor::EResult FTracingTimeAnchor::ConvertSpan(const uint64 StartCycles, const uint64 EndCycles, int64& OutStart, int64& OutEnd)
{
	OutStart = Convert(StartCycles);
	OutEnd = Convert(EndCycles);
	bool bSpanClamped = bClamped;
	if (OutEnd < OutStart)
	{
		OutEnd = OutStart;
		bSpanClamped = true;
	}
	return bSpanClamped ? EResult::Clamped : EResult::Exact;
}

int64 FTracingTimeAnchor::Map(const uint64 Cycles) const
{
	// Signed, so a count from before the anchor maps before it.
	const int64 Delta = static_cast<int64>(Cycles - AnchorCycles);
	return AnchorNanoseconds + static_cast<int64>(FMath::RoundToDouble(static_cast<double>(Delta) * NanosecondsPerCycle));
}

} // UE::Online::Trace
