// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Curves/CurveTangentScale.h"

#include "Math/UnrealMathUtility.h"
#include "Templates/UnrealTemplate.h"

namespace UE::Curves
{
	namespace TangentScalePrivate
	{
		/** Maps a unit handle along Tangent: OutTangent is its new slope, OutLengthScale its new length. */
		static void MapHandle(double Tangent, const FCurveTangentLinearMap& Map, double& OutTangent, double& OutLengthScale)
		{
			if (!FMath::IsFinite(Tangent))
			{
				OutTangent = Tangent;
				OutLengthScale = 1.0;
				return;
			}

			// The arrive side points the other way, which maps to the same slope and length.
			const double AbsTangent = FMath::Abs(Tangent);
			double Time = 0.0;
			double Value = 0.0;
			if (AbsTangent <= 1.0)
			{
				Time = 1.0 / FMath::Sqrt(1.0 + Tangent * Tangent);
				Value = Tangent * Time;
			}
			else
			{
				const double InvLength = 1.0 / FMath::Sqrt(1.0 + 1.0 / (Tangent * Tangent));
				Value = Tangent < 0.0 ? -InvLength : InvLength;
				Time = InvLength / AbsTangent;
			}

			double NewTime = Map.TimeFromTime * Time + Map.TimeFromValue * Value;
			const double NewValue = Map.ValueFromTime * Time + Map.ValueFromValue * Value;
			const double MinTime = MinTangentTimeScale * Time;
			if (!(FMath::Abs(NewTime) >= MinTime) || NewTime == 0.0)
			{
				NewTime = NewTime < 0.0 ? -MinTime : MinTime;
			}
			OutTangent = NewTime != 0.0 ? NewValue / NewTime : Tangent;
			OutLengthScale = FMath::Sqrt(NewTime * NewTime + NewValue * NewValue);
		}
	}

	void ScaleKeyTangents(FCurveKeyTangents& InOutKey, double TimeScale, double ValueScale)
	{
		FCurveTangentLinearMap Map;
		Map.TimeFromTime = TimeScale;
		Map.ValueFromValue = ValueScale;
		TransformKeyTangents(InOutKey, Map);
	}

	void TransformKeyTangents(FCurveKeyTangents& InOutKey, const FCurveTangentLinearMap& Map)
	{
		using TangentScalePrivate::MapHandle;

		double LeaveTangent = 0.0;
		double LeaveLengthScale = 1.0;
		MapHandle(InOutKey.LeaveTangent, Map, LeaveTangent, LeaveLengthScale);

		double ArriveTangent = LeaveTangent;
		double ArriveLengthScale = LeaveLengthScale;
		if (InOutKey.bBroken)
		{
			MapHandle(InOutKey.ArriveTangent, Map, ArriveTangent, ArriveLengthScale);
		}

		InOutKey.ArriveTangent = ArriveTangent;
		InOutKey.LeaveTangent = LeaveTangent;
		if (InOutKey.bArriveWeighted)
		{
			InOutKey.ArriveTangentWeight *= ArriveLengthScale;
		}
		if (InOutKey.bLeaveWeighted)
		{
			InOutKey.LeaveTangentWeight *= LeaveLengthScale;
		}

		if (Map.TimeFromTime < 0.0)
		{
			Swap(InOutKey.ArriveTangent, InOutKey.LeaveTangent);
			Swap(InOutKey.ArriveTangentWeight, InOutKey.LeaveTangentWeight);
			Swap(InOutKey.bArriveWeighted, InOutKey.bLeaveWeighted);
		}
	}
}
