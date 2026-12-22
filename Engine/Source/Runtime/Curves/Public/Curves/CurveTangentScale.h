// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

#define UE_API CURVES_API

namespace UE::Curves
{
	/**
	 * One key's tangents and weights as a curve stores them: tangents in value per time unit, weights as handle lengths
	 * in time and value units. Only keys with User or Break tangents are meant to be rewritten; the curve computes the rest.
	 */
	struct FCurveKeyTangents
	{
		double ArriveTangent = 0.0;
		double LeaveTangent = 0.0;
		double ArriveTangentWeight = 0.0;
		double LeaveTangentWeight = 0.0;
		bool bArriveWeighted = false;
		bool bLeaveWeighted = false;
		/** Break key: each side changes on its own. Otherwise (User) both sides get the leave side's new slope. */
		bool bBroken = false;
	};

	/**
	 * A linear change of a key's neighbourhood: a handle offset (Time, Value) becomes
	 * (TimeFromTime * Time + TimeFromValue * Value, ValueFromTime * Time + ValueFromValue * Value).
	 */
	struct FCurveTangentLinearMap
	{
		double TimeFromTime = 1.0;
		double TimeFromValue = 0.0;
		double ValueFromTime = 0.0;
		double ValueFromValue = 1.0;
	};

	/** A handle's mapped time extent closer to 0 than this fraction of its old one is clamped to it, keeping its sign. */
	inline constexpr double MinTangentTimeScale = 1.e-6;

	/**
	 * Keeps a key's curve shape when the key times scale by TimeScale and the values by ValueScale (negative flips):
	 * slopes become slope * ValueScale / TimeScale, a weighted side's handle scales its time extent by |TimeScale| and its
	 * value extent by |ValueScale|, and a negative TimeScale swaps the arrive and leave sides (weights and flags too).
	 */
	UE_API void ScaleKeyTangents(FCurveKeyTangents& InOutKey, double TimeScale, double ValueScale);

	/** As ScaleKeyTangents, for any linear change of the key's neighbourhood; the sides swap when Map.TimeFromTime is negative. */
	UE_API void TransformKeyTangents(FCurveKeyTangents& InOutKey, const FCurveTangentLinearMap& Map);
}

#undef UE_API
