// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "HarmonixMidi/MusicTimeInterval.h"

namespace MusicTimeIntervalPrivate
{
	// None steps nowhere, as StepSubdivisions treats it, though its subdivision is a tick long.
	int32 TicksInMeter(const ISongMapEvaluator& Maps, const EMidiClockSubdivisionQuantization Unit, const int32 Multiplier, const int32 MeterStartTick)
	{
		return Unit == EMidiClockSubdivisionQuantization::None ? 0 : Maps.SubdivisionToMidiTicks(Unit, MeterStartTick) * Multiplier;
	}
}

namespace MusicSubdivisionGrid
{
	TOptional<FMusicTimestamp> FirstGridPositionAtOrAfter(const ISongMapEvaluator& Maps, const FMusicTimeInterval& Interval, const int32 Tick)
	{
		// Valid multipliers keep every length here well inside int32, even for a bar of 99/1.
		if (Maps.BarMapIsEmpty() || !Interval.IsValid())
		{
			return {};
		}

		// The grid restarts where the meter changes, as a clock playing over the change does. A point that restates the
		// meter before it doesn't restart it, since the clock sends no change there. Before the first change, the first
		// time signature's grid extends back.
		int32 PointIndex = FMath::Max(Maps.GetTimeSignaturePointIndexAtTick(Tick), 0);
		while (PointIndex > 0 && Maps.GetTimeSignaturePoint(PointIndex - 1).TimeSignature == Maps.GetTimeSignaturePoint(PointIndex).TimeSignature)
		{
			--PointIndex;
		}
		const int32 MeterStartTick = Maps.GetTimeSignaturePoint(PointIndex).StartTick;

		// Both in the meter's own note lengths, which stepping back from its start into the meter before wouldn't give.
		const int32 IntervalTicks = MusicTimeIntervalPrivate::TicksInMeter(Maps, Interval.Interval, Interval.IntervalMultiplier, MeterStartTick);
		if (IntervalTicks <= 0)
		{
			return {};
		}
		const int32 GridStartTick = MeterStartTick + MusicTimeIntervalPrivate::TicksInMeter(Maps, Interval.Offset, Interval.OffsetMultiplier, MeterStartTick);

		// Every interval before Tick is in one meter and the same length, so the grid position can be jumped to rather than
		// stepped through. One past the next meter change is replaced when the clock reaches the change and realigns.
		const int32 NumIntervals = FMath::CeilToInt32(static_cast<double>(Tick - GridStartTick) / IntervalTicks);
		return Maps.TickToMusicTimestamp(static_cast<float>(GridStartTick + NumIntervals * IntervalTicks));
	}

	TOptional<FMusicTimestamp> NextGridPositionAfter(const ISongMapEvaluator& Maps, const FMusicTimeInterval& Interval, const FMusicTimestamp& GridPosition)
	{
		if (Maps.BarMapIsEmpty() || !Interval.IsValid())
		{
			return {};
		}

		const FMusicTimestamp Next = Maps.IncrementTimestampByInterval(GridPosition, Interval);
		if (Maps.MusicTimestampToTick(Next) <= Maps.MusicTimestampToTick(GridPosition))
		{
			return {};
		}
		return Next;
	}
}

FMusicTimeInterval::FMusicTimeInterval() = default;

FMusicTimeInterval::FMusicTimeInterval(EMidiClockSubdivisionQuantization InInterval, EMidiClockSubdivisionQuantization InOffset, int32 InIntervalMultiplier, int32 InOffsetMultiplier)
	: Interval(InInterval)
	, Offset(InOffset)
	, IntervalMultiplier(InIntervalMultiplier)
	, OffsetMultiplier(InOffsetMultiplier)
{

}

bool FMusicTimeInterval::IsValid() const
{
	return Interval != EMidiClockSubdivisionQuantization::None
		&& IntervalMultiplier >= MinIntervalMultiplier && IntervalMultiplier <= MaxIntervalMultiplier
		&& OffsetMultiplier >= MinOffsetMultiplier && OffsetMultiplier <= MaxOffsetMultiplier;
}

bool FMusicTimeInterval::operator==(const FMusicTimeInterval& Other) const
{
	return Interval == Other.Interval
		&& Offset == Other.Offset
		&& IntervalMultiplier == Other.IntervalMultiplier
		&& OffsetMultiplier == Other.OffsetMultiplier;
}
