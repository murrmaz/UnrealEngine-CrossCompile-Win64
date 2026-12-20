// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "IndexTypes.h"
#include "Misc/Guid.h"
#include "VectorTypes.h"

#define UE_API DYNAMICMESH_API

namespace UE::Geometry
{
struct FUVElementLayout;

struct FPatchBoxUVLayoutSettings
{
	/** World-space width of one texel */
	double TexelSize = 100.0;

	/**
	 * Patches smaller than this many texels across in 3D are merged into a neighbor regardless of angle. Their UVs can be stretched or flipped by up to this size.
	 * Set to 0 if TexelSize is only a rough estimate, or if the UVs are also used at a finer resolution.
	 */
	double FreeMergeMaxExtentTexels = 1.0;
};

struct FPatchBoxUVLayoutStats
{
	/** Side of a square holding the input's 3D area at one texel per TexelSize, in texels */
	double IdealSideTexels = 0.0;

	/** Fraction of the input's 3D area on triangles stretched more than 2x by their projection. Near-degenerate triangles aren't counted. */
	double StretchedAreaFraction = 0.0;
};

/**
 * Fast box-projection UV layout. Merges patches aggressively to keep seams short. Limits stretch, and splits islands that overlap themselves.
 *
 * Islands are unpacked, in texels.
 * Overlaps smaller than about a quarter texel can remain. On islands more than about 1000 texels across, larger overlaps can also remain.
 * Results depend on the input's position and orientation.
 * Edges with more than two triangles are treated as boundaries.
 * If TexelSize is invalid or too small, logs a warning and uses a larger one.
 * @param Triangles Vertices of each triangle, as indices into Positions. Out.TriangleElements matches this order.
 * @param Positions Vertex positions. Only the vertices of Triangles are read. Non-finite positions don't count toward the input's extent and can give non-finite UVs.
 */
UE_API void ComputePatchBoxUVLayout(TConstArrayView<FIndex3i> Triangles, TConstArrayView<FVector3d> Positions, const FPatchBoxUVLayoutSettings& Settings, FUVElementLayout& Out, FPatchBoxUVLayoutStats* OutStats = nullptr);

/** @return A version GUID, changed whenever a code change alters ComputePatchBoxUVLayout results */
UE_API FGuid GetPatchBoxUVLayoutAlgorithmVersion();

} // namespace UE::Geometry

#undef UE_API
