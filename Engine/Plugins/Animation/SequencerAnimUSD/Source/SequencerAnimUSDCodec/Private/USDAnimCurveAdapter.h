// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/UnrealString.h"
#include "Misc/FrameRate.h"
#include "Misc/Optional.h"
#include "USDAnimTypes.h"
#include "USDCurvesTypes.h"

/** Converts SequencerAnimUSD channels (ticks, value per tick) to and from USDCurves curves (seconds, value per second). */
namespace UE::SequencerAnimUSD
{
	/** True when every per-key array of the channel has one entry per key. */
	bool IsChannelConsistent(const FUSDAnimChannel& Channel);

	/** SequencerAnimUSD's time base: time codes are ticks, and second 0 is tick 0. */
	UE::USDCurves::FTimeMapping MakeTimeMapping(const FFrameRate& TickResolution, const FFrameRate& DisplayRate);

	/** How Sequencer evaluates curve channels, with the current values of its console variables. */
	UE::USDCurves::FShapeRules SequencerShapeRules();

	/** A consistent Float or Double channel as a curve in seconds, with tangents per second. */
	UE::USDCurves::FCurve ChannelToCurve(const FUSDAnimChannel& Channel, const UE::USDCurves::FTimeMapping& Time,
		const TOptional<UE::USDCurves::FCurveTimecode>& Timecode);

	/** Sets the channel's name, type, default, extrapolation and keys from a curve. */
	void CurveToChannel(const UE::USDCurves::FCurve& Curve, const UE::USDCurves::FTimeMapping& Time, FUSDAnimChannel& OutChannel);

	/** A consistent Bool, Integer or Byte channel as a discrete curve; a Byte channel is an Enum curve with the enum path, which may be empty. */
	UE::USDCurves::FDiscreteCurve ChannelToDiscreteCurve(const FUSDAnimChannel& Channel, const UE::USDCurves::FTimeMapping& Time, const FString& EnumPath,
		const TOptional<UE::USDCurves::FCurveTimecode>& Timecode);

	/** Sets the channel's name, type, default, extrapolation and keys from a discrete curve. */
	void DiscreteCurveToChannel(const UE::USDCurves::FDiscreteCurve& Curve, const UE::USDCurves::FTimeMapping& Time, FUSDAnimChannel& OutChannel);
}
