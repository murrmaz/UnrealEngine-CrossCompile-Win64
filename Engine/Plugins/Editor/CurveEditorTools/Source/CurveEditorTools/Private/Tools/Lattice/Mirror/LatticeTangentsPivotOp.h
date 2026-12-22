// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ContainersFwd.h"
#include "CurveDataAbstraction.h"
#include "CurveEditorTypes.h"
#include "Curves/KeyHandle.h"
#include "HAL/Platform.h"
#include "Math/Vector2D.h"
#include "Tools/Lattice/LatticeDeformer2D.h"
#include "Tools/Lattice/LatticeFwd.h"

class FCurveEditor;
template<typename OptionalType> struct TOptional;

namespace UE::CurveEditorTools
{
/** Distinguishes the points tracked by PivotDeformer. */
enum class EPointRole : uint8
{
	Key,
	/** Offset from the key along the time axis; gives the deformation's time column at the key. */
	TimePivot,
	/** Offset from the key along the value axis; gives the deformation's value column at the key. */
	ValuePivot,
};

/** Meta-data attached to each point added to PivotDeformer. */
struct FPivotPoint
{
	/** Index into KeyHandles / AttributesToSet of the key this point belongs to. */
	int32 KeyIndex = INDEX_NONE;
	/** Whether this point is the key itself or one of its tangent pivots. */
	EPointRole Role = EPointRole::Key;
};

/**
 * Adjusts user-specified tangents while a lattice deforms its keys, by dragging a control point or an edge, or by
 * flattening an edge onto its opposite.
 *
 * Two hidden pivots per key, offset along the time and value axes, are deformed with the keys. They give the lattice's
 * local linear map at the key, which UE::CurveEditor::TransformKeyAttributesTangents applies to the tangents and the
 * weights of weighted keys. An edge drag is a plain axis scale, so it matches the transform and multi scale tools.
 *
 * @note This operation only affects tangents. Key positions must be adjusted separately using the lattice grid algorithm.
 */
class FLatticeTangentsPivotOp
{
public:

	/**
	 * Creates an op for a curve.
	 * @return Set only if the curve has user-specified tangents (RCTM_User / RCTM_Break) that need adjusting.
	 */
	static TOptional<FLatticeTangentsPivotOp> Make(
		const FCurveModelID& InCurveId, const FPerCurveDeformer2D& InDeformer, const FCurveEditor& InCurveEditor UE_LIFETIMEBOUND
		);

	/**
	 * Applies a control-point move to the pivots and recomputes the affected tangents.
	 * @param InControlPointIndices The control points that moved (same indexing as the per-curve deformer).
	 * @param InNewControlPoints Their new positions, in absolute key space. Same length as InControlPointIndices.
	 */
	void OnMoveControlPoints(
		TConstArrayView<int32> InControlPointIndices, TConstArrayView<FVector2D> InNewControlPoints, const FCurveEditor& InCurveEditor
		);

private:

	/** The curve whose tangents are adjusted. */
	const FCurveModelID CurveId;

	/** Holds each key and its tangent pivots. Deformed by the same control-point moves that are applied to the keys. */
	TLatticeDeformer2D<FPivotPoint> PivotDeformer;

	/** The keys whose tangents are adjusted. */
	const TArray<FKeyHandle> KeyHandles;
	/** Same length as KeyHandles. The keys' attributes when the drag started. */
	const TArray<FKeyAttributes> InitialAttributes;
	/** Same length as KeyHandles. Only the tangents, weights and weight mode are overwritten. */
	TArray<FKeyAttributes> AttributesToSet;
	/** Same length as KeyHandles. Each key's signed pivot offsets on the time (X) and value (Y) axes. */
	const TArray<FVector2D> PivotOffsets;

	explicit FLatticeTangentsPivotOp(
		const FCurveModelID& InCurveId, TLatticeDeformer2D<FPivotPoint>&& InPivotDeformer,
		TArray<FKeyHandle>&& InKeyHandles, TArray<FKeyAttributes>&& InInitialAttributes, TArray<FVector2D>&& InPivotOffsets
		);
};
}
