// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "LatticeTangentsPivotOp.h"

#include "Algo/Transform.h"
#include "CurveEditor.h"
#include "CurveModel.h"
#include "Curves/CurveTangentScale.h"
#include "Misc/Mirror/KeyTangentScaleUtils.h"
#include "Misc/Mirror/MultiCurveMirrorUtils.h"
#include "Misc/Optional.h"
#include "Tools/Lattice/LatticeDeformer2D.h"
#include "Tools/Lattice/LatticePointMetaData.h"
#include "Tools/Lattice/Misc/LatticeUtils.h"

namespace UE::CurveEditorTools
{
namespace TangentsPivotDetail
{
// Fraction of the cell size between a key and its pivots. Bilinear cells are linear along each axis, so any value is exact.
constexpr double PivotRelativeSize = 0.01;

static TLatticeDeformer2D<FPivotPoint> MakeLatticeDeformerFromMirrorableTangents(
	const FPerCurveDeformer2D& InDeformer, const TArray<FKeyPosition>& KeyPositions, TArray<FVector2D>& OutPivotOffsets)
{
	const int32 NumKeys = KeyPositions.Num();
	
	// The pivot deformer shares the per-curve deformer's cell (rectangular at drag start), so the pivots deform identically.
	const FCellVertexIndices Cell = InDeformer.GetCellIndices(0);
	const TConstArrayView<FVector2D> ControlPoints = InDeformer.GetControlPoints();
	const FVector2D BottomLeft = ControlPoints[Cell.BottomLeft];
	const FVector2D TopRight = ControlPoints[Cell.TopRight];
	const FVector2D Center = (BottomLeft + TopRight) * 0.5;
	const FVector2D CellSize = TopRight - BottomLeft;
	const FVector2D Offset(
		CellSize.X > 0.0 ? CellSize.X * PivotRelativeSize : 1.0,
		CellSize.Y > 0.0 ? CellSize.Y * PivotRelativeSize : 1.0
		);
	
	// Each key plus a pivot along each axis, pointing into the cell.
	TArray<FPivotPoint> PointMeta;
	TArray<FVector2D> Points;
	PointMeta.Reserve(NumKeys * 3);
	Points.Reserve(NumKeys * 3);
	OutPivotOffsets.SetNumUninitialized(NumKeys);
	for (int32 Index = 0; Index < NumKeys; ++Index)
	{
		const FVector2D KeyPos{ KeyPositions[Index].InputValue, KeyPositions[Index].OutputValue };
		const FVector2D PivotOffset(KeyPos.X > Center.X ? -Offset.X : Offset.X, KeyPos.Y > Center.Y ? -Offset.Y : Offset.Y);
		OutPivotOffsets[Index] = PivotOffset;

		PointMeta.Add(FPivotPoint{ Index, EPointRole::Key });
		Points.Add(KeyPos);
		PointMeta.Add(FPivotPoint{ Index, EPointRole::TimePivot });
		Points.Add(KeyPos + FVector2D(PivotOffset.X, 0.0));
		PointMeta.Add(FPivotPoint{ Index, EPointRole::ValuePivot });
		Points.Add(KeyPos + FVector2D(0.0, PivotOffset.Y));
	}
	
	TLatticeDeformer2D<FPivotPoint> PivotDeformer(1, 1, BottomLeft, TopRight);
	PivotDeformer.AddPoints_BeforeLatticeMoved(PointMeta, Points);
	return PivotDeformer;
}
}

FLatticeTangentsPivotOp::FLatticeTangentsPivotOp(
	const FCurveModelID& InCurveId, TLatticeDeformer2D<FPivotPoint>&& InPivotDeformer,
	TArray<FKeyHandle>&& InKeyHandles, TArray<FKeyAttributes>&& InInitialAttributes, TArray<FVector2D>&& InPivotOffsets
	)
	: CurveId(InCurveId)
	, PivotDeformer(MoveTemp(InPivotDeformer))
	, KeyHandles(MoveTemp(InKeyHandles))
	, InitialAttributes(InInitialAttributes)
	, AttributesToSet(MoveTemp(InInitialAttributes))
	, PivotOffsets(MoveTemp(InPivotOffsets))
{}

TOptional<FLatticeTangentsPivotOp> FLatticeTangentsPivotOp::Make(
	const FCurveModelID& InCurveId, const FPerCurveDeformer2D& InDeformer, const FCurveEditor& InCurveEditor
	)
{
	using namespace TangentsPivotDetail;

	const FCurveModel* CurveModel = InCurveEditor.FindCurve(InCurveId);
	if (InDeformer.NumCells() != 1 || !CurveModel)
	{
		return {};
	}

	// Only user-specified tangents (RCTM_User / RCTM_Break) are adjusted; reuse the shared filter to find them.
	TArray<FKeyHandle> AllCellKeys;
	const TConstArrayView<FLatticePointMetaData> CellMetaData = InDeformer.GetCellMetaData(0);
	Algo::Transform(CellMetaData, AllCellKeys, [](const FLatticePointMetaData& MetaData){ return MetaData.KeyHandle; });

	CurveEditor::FMirrorableTangentInfo TangentInfo = CurveEditor::FilterMirrorableTangents(InCurveEditor, InCurveId, AllCellKeys);
	if (!TangentInfo)
	{
		return {};
	}

	const int32 NumKeys = TangentInfo.MirrorableKeys.Num();
	TArray<FKeyPosition> KeyPositions;
	KeyPositions.SetNumUninitialized(NumKeys);
	CurveModel->GetKeyPositions(TangentInfo.MirrorableKeys, KeyPositions);
	
	TArray<FVector2D> PivotOffsets;
	TLatticeDeformer2D<FPivotPoint> PivotDeformer = MakeLatticeDeformerFromMirrorableTangents(InDeformer, KeyPositions, PivotOffsets);
	return FLatticeTangentsPivotOp(
		InCurveId, MoveTemp(PivotDeformer), MoveTemp(TangentInfo.MirrorableKeys), MoveTemp(TangentInfo.InitialAttributes), MoveTemp(PivotOffsets)
		);
}

void FLatticeTangentsPivotOp::OnMoveControlPoints(
	TConstArrayView<int32> InControlPointIndices, TConstArrayView<FVector2D> InNewControlPoints, const FCurveEditor& InCurveEditor
	)
{
	if (!ensure(InControlPointIndices.Num() == InNewControlPoints.Num()) || InControlPointIndices.IsEmpty())
	{
		return;
	}

	FCurveModel* CurveModel = InCurveEditor.FindCurve(CurveId);
	if (!CurveModel)
	{
		return;
	}

	// Deform the keys and their pivots by the same control-point move that is applied to the keys.
	const int32 NumKeys = KeyHandles.Num();
	TArray<FVector2D> KeyPositions, TimePivots, ValuePivots;
	KeyPositions.SetNumUninitialized(NumKeys);
	TimePivots.SetNumUninitialized(NumKeys);
	ValuePivots.SetNumUninitialized(NumKeys);

	// This runs in parallel, which is why the above arrays were preallocated.
	PivotDeformer.UpdateControlPoints(InControlPointIndices, InNewControlPoints,
		[&KeyPositions, &TimePivots, &ValuePivots](const FPivotPoint& Meta, const FVector2D& NewPosition)
		{
			switch (Meta.Role)
			{
			case EPointRole::Key: KeyPositions[Meta.KeyIndex] = NewPosition; break;
			case EPointRole::TimePivot: TimePivots[Meta.KeyIndex] = NewPosition; break;
			case EPointRole::ValuePivot: ValuePivots[Meta.KeyIndex] = NewPosition; break;
			default: checkNoEntry();
			}
		});

	// The pivots' moves relative to the key are the columns of the lattice's linear map at the key.
	for (int32 Index = 0; Index < NumKeys; ++Index)
	{
		const FVector2D& PivotOffset = PivotOffsets[Index];
		if (PivotOffset.X == 0.0 || PivotOffset.Y == 0.0)
		{
			continue;
		}
		const FVector2D TimeColumn = (TimePivots[Index] - KeyPositions[Index]) / PivotOffset.X;
		const FVector2D ValueColumn = (ValuePivots[Index] - KeyPositions[Index]) / PivotOffset.Y;
		UE::Curves::FCurveTangentLinearMap Map;
		Map.TimeFromTime = TimeColumn.X;
		Map.ValueFromTime = TimeColumn.Y;
		Map.TimeFromValue = ValueColumn.X;
		Map.ValueFromValue = ValueColumn.Y;
		CurveEditor::TransformKeyAttributesTangents(InitialAttributes[Index], Map, AttributesToSet[Index]);
	}

	CurveModel->SetKeyAttributes(KeyHandles, AttributesToSet);
}
}
