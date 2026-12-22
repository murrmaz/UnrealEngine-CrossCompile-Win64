// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Misc/Mirror/TangentSelectionFlattener.h"

#include "Async/ParallelFor.h"
#include "CurveEditor.h"
#include "Misc/Mirror/KeyTangentScaleUtils.h"
#include "Misc/Mirror/MirrorUtils.h"

namespace UE::CurveEditor
{
namespace TangentFlattenDetail
{
static void FilterByMirrorableTangents(
	const TConstArrayView<FKeyHandle> KeysInCurves, const FCurveModelID& InCurveId, FCurveEditor& InCurveEditor,
	TArray<FKeyHandle>& OutMirroredKeys, TArray<FKeyAttributes>& OutInitialAttributes, TArray<FVector2D>& OutTangents, TArray<double>& OutHeights
	)
	{
		const FCurveModel* CurveModel = InCurveEditor.FindCurve(InCurveId);
		if (!ensure(CurveModel))
		{
			return;
		}
	
		const int32 NumKeys = KeysInCurves.Num();
		OutMirroredKeys.Reserve(NumKeys);
		OutTangents.Reserve(NumKeys);
		OutHeights.Reserve(NumKeys);
	
		for (int32 Index = 0; Index < NumKeys; ++Index)
		{
			const FKeyHandle& KeyHandle = KeysInCurves[Index];
			if (!CurveModel)
			{
				continue;
			}

			FKeyAttributes KeyAttribute;
			CurveModel->GetKeyAttributesExcludingAutoComputed(
				TConstArrayView<FKeyHandle>(&KeyHandle, 1), TArrayView<FKeyAttributes>(&KeyAttribute, 1)
				);

			const bool bHasValidMode = KeyAttribute.HasTangentMode()
				&& (KeyAttribute.GetTangentMode() == RCTM_User || KeyAttribute.GetTangentMode() == RCTM_Break);
			if (!bHasValidMode)
			{
				continue;
			}

			OutMirroredKeys.Add(KeyHandle);
			if (KeyAttribute.HasArriveTangent() && KeyAttribute.HasLeaveTangent())
			{
				OutTangents.Add({ KeyAttribute.GetArriveTangent(), KeyAttribute.GetLeaveTangent() });
			}
			else if (KeyAttribute.HasArriveTangent())
			{
				OutTangents.Add({ KeyAttribute.GetArriveTangent(), 0.0 });
			}

			FKeyPosition KeyPosition;
			CurveModel->GetKeyPositions(TConstArrayView<FKeyHandle>(&KeyHandle, 1), TArrayView<FKeyPosition>(&KeyPosition, 1));
			OutHeights.Add(KeyPosition.OutputValue);
		}
	
		OutInitialAttributes.SetNumUninitialized(OutMirroredKeys.Num());
		CurveModel->GetKeyAttributes(OutMirroredKeys, OutInitialAttributes);
}
}

bool FTangentSelectionFlattener::ResetFromSelection(const FCurveEditor& InCurveEditor)
{
	CachedCurveData.Empty(CachedCurveData.Num());
	for (const TPair<FCurveModelID, FKeyHandleSet>& Pair : InCurveEditor.GetSelection().GetAll())
	{
		AddTangents(InCurveEditor, Pair.Key, Pair.Value.AsArray());
	}
	return !CachedCurveData.IsEmpty();
}

bool FTangentSelectionFlattener::AddTangents(const FCurveEditor& InCurveEditor, const FCurveModelID& InCurveId, TConstArrayView<FKeyHandle> InKeys)
{
	const FCurveModel* CurveModel = InCurveEditor.FindCurve(InCurveId);
	if (!CurveModel)
	{
		return false;
	}
		
	FMirrorableTangentInfo TangentInfo = FilterMirrorableTangents(InCurveEditor, InCurveId, InKeys);
	if (!TangentInfo)
	{
		return false;
	}
		
	const auto[Min, Max] = FindMinMaxHeight(TangentInfo.MirrorableKeys, *CurveModel);
	const double SelectionHeight = Max - Min;
	if (FMath::IsNearlyZero(SelectionHeight))
	{
		return false;
	}

	FCurveTangentScaleData& Data = CachedCurveData.Add(InCurveId);
	Data.StartHeight = SelectionHeight;
	Data.AttributesToSet = TangentInfo.InitialAttributes;
	Data.InitialAttributes = MoveTemp(TangentInfo.InitialAttributes);
	Data.KeyHandles = MoveTemp(TangentInfo.MirrorableKeys);
	return true;
}

void FTangentSelectionFlattener::ComputeMirroringParallel(const FCurveEditor& InCurveEditor, bool bTopHasCrossedBottomEdge)
{
	// Past the bottom edge the value scale is negative, which flips the tangents.
	const double Sign = bTopHasCrossedBottomEdge ? -1.0 : 1.0;
	for (TPair<FCurveModelID, FCurveTangentScaleData>& Pair : CachedCurveData)
	{
		FCurveModel* CurveModel = InCurveEditor.FindCurve(Pair.Key);
		FCurveTangentScaleData& CurveData = Pair.Value;
		if (!CurveModel || FMath::IsNearlyZero(CurveData.StartHeight))
		{
			continue;
		}

		const auto[Min, Max] = FindMinMaxHeight(CurveData.KeyHandles, *CurveModel);
		const double ValueScale = Sign * (Max - Min) / CurveData.StartHeight;
		ParallelFor(CurveData.KeyHandles.Num(), [&CurveData, ValueScale](int32 Index)
		{
			ScaleKeyAttributesTangents(CurveData.InitialAttributes[Index], 1.0, ValueScale, CurveData.AttributesToSet[Index]);
		});
		CurveModel->SetKeyAttributes(CurveData.KeyHandles, CurveData.AttributesToSet);
	}
}
}
