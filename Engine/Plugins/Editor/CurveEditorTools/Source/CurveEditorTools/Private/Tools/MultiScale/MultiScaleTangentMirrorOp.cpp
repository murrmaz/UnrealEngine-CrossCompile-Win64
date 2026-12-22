// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MultiScaleTangentMirrorOp.h"

#include "Algo/MaxElement.h"
#include "CurveEditor.h"
#include "CurveModel.h"
#include "Misc/Mirror/KeyTangentScaleUtils.h"
#include "Misc/Mirror/MultiCurveMirrorUtils.h"

namespace UE::CurveEditorTools
{
namespace MultiScaleMirrorDetail
{
static double GetAxisComponent(EAxis::Type InAxis, const FVector2D& InVector)
{
	return InAxis == EAxis::X ? InVector.X : InVector.Y;
}

static double GetAxisComponent(EAxis::Type InAxis, const FKeyPosition& InKeyPosition)
{
	return InAxis == EAxis::X ? InKeyPosition.InputValue : InKeyPosition.OutputValue;
}

/** Picks the key position farthest from InPivotValue on InAxis. */
static double GetEdgeStartValue(EAxis::Type InAxis, double InPivotValue, TConstArrayView<FKeyPosition> InKeyPositions)
{
	double BestValue = InPivotValue;
	double BestDistance = 0.0;
	for (const FKeyPosition& KeyPosition : InKeyPositions)
	{
		const double Value = GetAxisComponent(InAxis, KeyPosition);
		const double Distance = FMath::Abs(Value - InPivotValue);
		if (Distance > BestDistance)
		{
			BestDistance = Distance;
			BestValue = Value;
		}
	}
	return BestValue;
}
}

FMultiScaleTangentsMirrorOp::FMultiScaleTangentsMirrorOp(EAxis::Type InAxis)
	: Axis(InAxis)
{
}

bool FMultiScaleTangentsMirrorOp::AddCurve(
	const FCurveEditor& InCurveEditor,
	const FCurveModelID& InCurveId,
	TConstArrayView<FKeyHandle> InKeys,
	TConstArrayView<FKeyPosition> InKeyPositions,
	const FVector2D& InPivot
	)
{
	using namespace MultiScaleMirrorDetail;

	const double PivotValue = GetAxisComponent(Axis, InPivot);
	const double EdgeStartValue = GetEdgeStartValue(Axis, PivotValue, InKeyPositions);
	if (EdgeStartValue == PivotValue)
	{
		return false;
	}

	CurveEditor::FMirrorableTangentInfo TangentInfo = CurveEditor::FilterMirrorableTangents(InCurveEditor, InCurveId, InKeys);
	if (!TangentInfo)
	{
		return false;
	}

	FCurveMirrorData& Data = CurveMirrorData.AddDefaulted_GetRef();
	Data.CurveId = InCurveId;
	Data.AttributesToSet = TangentInfo.InitialAttributes;
	Data.InitialAttributes = MoveTemp(TangentInfo.InitialAttributes);
	Data.KeyHandles = MoveTemp(TangentInfo.MirrorableKeys);
	return true;
}

void FMultiScaleTangentsMirrorOp::OnScale(double InPercentChanged, const FCurveEditor& InCurveEditor)
{
	const double TimeScale = Axis == EAxis::X ? InPercentChanged : 1.0;
	const double ValueScale = Axis == EAxis::X ? 1.0 : InPercentChanged;
	for (FCurveMirrorData& Data : CurveMirrorData)
	{
		FCurveModel* CurveModel = InCurveEditor.FindCurve(Data.CurveId);
		if (!CurveModel)
		{
			continue;
		}
		for (int32 Index = 0; Index < Data.KeyHandles.Num(); ++Index)
		{
			CurveEditor::ScaleKeyAttributesTangents(Data.InitialAttributes[Index], TimeScale, ValueScale, Data.AttributesToSet[Index]);
		}
		CurveModel->SetKeyAttributes(Data.KeyHandles, Data.AttributesToSet);
	}
}
}
