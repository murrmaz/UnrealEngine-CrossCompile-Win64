// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/Mirror/KeyTangentScaleUtils.h"

#include "Curves/RichCurve.h"

namespace UE::CurveEditor
{
	bool HasScalableTangents(const FKeyAttributes& InAttributes)
	{
		return InAttributes.HasTangentMode()
			&& (InAttributes.GetTangentMode() == RCTM_User || InAttributes.GetTangentMode() == RCTM_Break)
			&& (InAttributes.HasArriveTangent() || InAttributes.HasLeaveTangent());
	}

	void ScaleKeyAttributesTangents(const FKeyAttributes& InInitial, double InTimeScale, double InValueScale, FKeyAttributes& InOutAttributes)
	{
		UE::Curves::FCurveTangentLinearMap Map;
		Map.TimeFromTime = InTimeScale;
		Map.ValueFromValue = InValueScale;
		TransformKeyAttributesTangents(InInitial, Map, InOutAttributes);
	}

	void TransformKeyAttributesTangents(const FKeyAttributes& InInitial, const UE::Curves::FCurveTangentLinearMap& InMap, FKeyAttributes& InOutAttributes)
	{
		if (!HasScalableTangents(InInitial))
		{
			return;
		}

		const bool bHasArrive = InInitial.HasArriveTangent();
		const bool bHasLeave = InInitial.HasLeaveTangent();
		const ERichCurveTangentWeightMode WeightMode = InInitial.HasTangentWeightMode() ? InInitial.GetTangentWeightMode() : RCTWM_WeightedNone;

		UE::Curves::FCurveKeyTangents Key;
		Key.bBroken = InInitial.GetTangentMode() == RCTM_Break;
		Key.ArriveTangent = bHasArrive ? InInitial.GetArriveTangent() : InInitial.GetLeaveTangent();
		Key.LeaveTangent = bHasLeave ? InInitial.GetLeaveTangent() : InInitial.GetArriveTangent();
		Key.ArriveTangentWeight = InInitial.HasArriveTangentWeight() ? InInitial.GetArriveTangentWeight() : 0.0;
		Key.LeaveTangentWeight = InInitial.HasLeaveTangentWeight() ? InInitial.GetLeaveTangentWeight() : 0.0;
		Key.bArriveWeighted = WeightMode == RCTWM_WeightedArrive || WeightMode == RCTWM_WeightedBoth;
		Key.bLeaveWeighted = WeightMode == RCTWM_WeightedLeave || WeightMode == RCTWM_WeightedBoth;

		UE::Curves::TransformKeyTangents(Key, InMap);

		if (bHasArrive)
		{
			InOutAttributes.SetArriveTangent(static_cast<float>(Key.ArriveTangent));
		}
		if (bHasLeave)
		{
			InOutAttributes.SetLeaveTangent(static_cast<float>(Key.LeaveTangent));
		}
		// On an unbroken key a model may copy each weight it is given to the other side, so only the weighted sides' go back
		if (InInitial.HasArriveTangentWeight())
		{
			if (Key.bBroken || Key.bArriveWeighted)
			{
				InOutAttributes.SetArriveTangentWeight(static_cast<float>(Key.ArriveTangentWeight));
			}
			else
			{
				InOutAttributes.UnsetArriveTangentWeight();
			}
		}
		if (InInitial.HasLeaveTangentWeight())
		{
			if (Key.bBroken || Key.bLeaveWeighted)
			{
				InOutAttributes.SetLeaveTangentWeight(static_cast<float>(Key.LeaveTangentWeight));
			}
			else
			{
				InOutAttributes.UnsetLeaveTangentWeight();
			}
		}
		if (InInitial.HasTangentWeightMode())
		{
			InOutAttributes.SetTangentWeightMode(Key.bArriveWeighted
				? (Key.bLeaveWeighted ? RCTWM_WeightedBoth : RCTWM_WeightedArrive)
				: (Key.bLeaveWeighted ? RCTWM_WeightedLeave : RCTWM_WeightedNone));
		}
	}
}
