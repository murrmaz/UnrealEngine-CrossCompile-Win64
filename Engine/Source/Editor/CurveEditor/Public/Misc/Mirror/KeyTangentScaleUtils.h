// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CurveDataAbstraction.h"
#include "Curves/CurveTangentScale.h"

#define UE_API CURVEEDITOR_API

namespace UE::CurveEditor
{
	/** Whether a scale rewrites the key's tangents: User and Break keys. The curve computes the others itself. */
	UE_API bool HasScalableTangents(const FKeyAttributes& InAttributes);

	/**
	 * Writes InInitial's tangents and weights into InOutAttributes as UE::Curves::ScaleKeyTangents changes them for keys
	 * scaled by InTimeScale in time and InValueScale in value. Keys that are not User or Break are left alone.
	 */
	UE_API void ScaleKeyAttributesTangents(const FKeyAttributes& InInitial, double InTimeScale, double InValueScale, FKeyAttributes& InOutAttributes);

	/** As ScaleKeyAttributesTangents, for any linear change of the key's neighbourhood (UE::Curves::TransformKeyTangents). */
	UE_API void TransformKeyAttributesTangents(const FKeyAttributes& InInitial, const UE::Curves::FCurveTangentLinearMap& InMap, FKeyAttributes& InOutAttributes);
}

#undef UE_API
