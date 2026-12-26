// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"

/** The LOD screen sizes UStaticMesh and the render data's section resolve compute. */
namespace UE::StaticMesh::Private::Constants
{
	// Default Highest LOD Screen Size
	constexpr float LOD0ScreenSize = 2.0f;

	// Arbitrary constant used as a base in Pow(K, LODIndex) that achieves much the same progression as a
	// conversion of the old 1 / (MaxLODs * LODIndex) passed through the newer bounds computation.
	// i.e. this achieves much the same results, but is still fairly arbitrary.
	constexpr float AutoComputeLODPowerBase = 0.75f;

	constexpr float Tolerance = 0.01f;
}
