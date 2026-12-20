// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "HarmonixMidi/SongMaps.h"
#include "Misc/Optional.h"
#include "MusicTimeInterval.generated.h"

#define UE_API HARMONIXMIDI_API

/**
 * An interval of musical positions, such as every beat or every other bar.
 * One position every IntervalMultiplier Intervals, shifted by OffsetMultiplier Offsets.
 */
USTRUCT(MinimalAPI, BlueprintType)
struct FMusicTimeInterval
{
	GENERATED_BODY()

	UE_API FMusicTimeInterval();
	UE_API FMusicTimeInterval(EMidiClockSubdivisionQuantization InInterval, EMidiClockSubdivisionQuantization InOffset, int32 InIntervalMultiplier, int32 InOffsetMultiplier);

	static constexpr int32 MinIntervalMultiplier = 1;
	static constexpr int32 MaxIntervalMultiplier = 255;
	static constexpr int32 MinOffsetMultiplier = -128;
	static constexpr int32 MaxOffsetMultiplier = 127;

	/** The unit of the spacing between positions. A value of None has no positions. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Time Interval Settings")
	EMidiClockSubdivisionQuantization Interval = EMidiClockSubdivisionQuantization::Beat;

	/** The unit of the shift. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Time Interval Settings")
	EMidiClockSubdivisionQuantization Offset = EMidiClockSubdivisionQuantization::Beat;

	/** How many Intervals between positions, from 1 to 255. */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Time Interval Settings", meta = (ClampMin = "1", ClampMax = "255", UIMin = "1", UIMax = "255"))
	int32 IntervalMultiplier = 1;

	/**
	 * How many Offsets to shift the interval by, from -128 to 127, 0 for no offset.
	 * A negative value shifts it earlier: -1 with a Beat Offset and a Bar Interval puts a position on the last beat of each bar in any time signature.
	 * A shift of a whole Interval or more wraps around.
	 */
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category = "Time Interval Settings", meta = (ClampMin = "-128", ClampMax = "127", UIMin = "-128", UIMax = "127"))
	int32 OffsetMultiplier = 0;

	/** Whether the Interval isn't None and both multipliers are in their ranges. A subdivision trigger is only added for a valid interval. */
	UE_API bool IsValid() const;

	UE_API bool operator==(const FMusicTimeInterval& Other) const;
};

namespace MusicSubdivisionGrid
{
	/**
	 * The first grid position at or after Tick on the interval's grid, or unset without a bar map or for an interval that
	 * isn't valid. The grid stays where playing the song through from the start puts it, restarting only where the meter
	 * changes, so a loop or seek that lands mid-bar doesn't move it.
	 */
	UE_API TOptional<FMusicTimestamp> FirstGridPositionAtOrAfter(const ISongMapEvaluator& Maps, const FMusicTimeInterval& Interval, int32 Tick);

	/** The grid position an interval on from GridPosition, or unset without a bar map, for an interval that isn't valid, or if the interval has no length there. */
	UE_API TOptional<FMusicTimestamp> NextGridPositionAfter(const ISongMapEvaluator& Maps, const FMusicTimeInterval& Interval, const FMusicTimestamp& GridPosition);
}

#undef UE_API
