// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "CurveDataAbstraction.h"
#include "CurveEditorTypes.h"
#include "Curves/KeyHandle.h"
#include "HAL/Platform.h"
#include "Math/Axis.h"
#include "Math/Vector2D.h"

class FCurveEditor;

namespace UE::CurveEditorTools
{
/**
 * Keeps the shape of user-specified tangents while the multi scale tool scales keys along a single axis.
 * Tangents and the weights of weighted keys scale through UE::CurveEditor::ScaleKeyAttributesTangents.
 */
class FMultiScaleTangentsMirrorOp
{
public:

	explicit FMultiScaleTangentsMirrorOp(EAxis::Type InAxis);

	/**
	 * Captures user-specified tangents for InCurveId. Curves whose keys all sit at InPivot on the active axis are skipped.
	 * @return Whether any tangents were captured (i.e. RCTM_User or RCTM_Break).
	 */
	bool AddCurve(
		const FCurveEditor& InCurveEditor,
		const FCurveModelID& InCurveId,
		TConstArrayView<FKeyHandle> InKeys,
		TConstArrayView<FKeyPosition> InKeyPositions,
		const FVector2D& InPivot
		);

	/**
	 * Recomputes tangents on every captured curve for the given scale percentage along the constructed axis.
	 * @param InPercentChanged The axis scale: 1.0 leaves tangents untouched, negative mirrors them.
	 */
	void OnScale(double InPercentChanged, const FCurveEditor& InCurveEditor);

	bool IsEmpty() const { return CurveMirrorData.IsEmpty(); }

private:

	const EAxis::Type Axis;

	struct FCurveMirrorData
	{
		FCurveModelID CurveId;
		TArray<FKeyHandle> KeyHandles;
		TArray<FKeyAttributes> InitialAttributes;
		/** Same length as KeyHandles. */
		TArray<FKeyAttributes> AttributesToSet;
	};
	TArray<FCurveMirrorData> CurveMirrorData;
};
}
