// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BoxTypes.h"
#include "Containers/Array.h"
#include "CoreTypes.h"
#include "Misc/Guid.h"
#include "Parameterization/BoxPacking.h"

#define UE_API DYNAMICMESH_API

namespace UE::Geometry
{
struct FUVElementLayout;

/** @return UV bounds of each island of a layout. Non-finite UVs are left out. */
UE_API TArray<FAxisAlignedBox2d> ComputeUVIslandBounds(const FUVElementLayout& Layout);

/**
 * Rotates each island of a layout to make its smallest-area bounding box axis-aligned, and centers it at the UV origin.
 * Uses an approximate box fit. Leaves an island unchanged if it has fewer than 3 finite UVs.
 */
UE_API void RotateUVIslandsToMinAreaBoxes(FUVElementLayout& Layout);

/**
 * Packs the islands of a layout by their UV bounds into a square domain with PackBoxes. Normalizes the domain to [0,1].
 * Doesn't scale the islands relative to each other, or rotate them unless bTryMinAreaRotation is set. Islands without finite UVs aren't packed, and their UVs are left unchanged.
 * @param Gap Smallest distance between the bounds of two islands, or between a nested island's bounds and its host's triangles, in units of the domain. These are the layout's UV units unless MaxSide scales the islands down. Islands keep Gap / 2 from the domain's border.
 * @param MaxSide If positive and the domain would be larger, scale the islands down to fit a domain of this side, keeping the gap. The scale is within 0.1% of the largest found to fit.
 *   If the gaps alone don't fit, the unconstrained packing is scaled down to this side instead, gap included.
 * @param bNestInEmptySpace Also place islands in large empty areas inside other islands' bounds, keeping the gap to their triangles
 * @param bTryMinAreaRotation Also pack the islands rotated as RotateUVIslandsToMinAreaBoxes does, and keep that packing if it has a larger gap scale, then a larger island scale, then a smaller domain
 * @return The domain's side, and the scale of the islands and the gap in it
 */
UE_API FBoxPackResult PackUVIslandsByBounds(FUVElementLayout& Layout, double Gap, double MaxSide = 0.0, bool bNestInEmptySpace = true, bool bTryMinAreaRotation = false);

/** @return A version GUID, changed whenever a code change alters PackUVIslandsByBounds or RotateUVIslandsToMinAreaBoxes results */
UE_API FGuid GetUVElementLayoutPackingAlgorithmVersion();
} // namespace UE::Geometry

#undef UE_API
