// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BoxTypes.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "CoreMinimal.h"
#include "Curve/GeneralPolygon2.h"
#include "HAL/PlatformCrt.h"
#include "IndexTypes.h"
#include "IndexTypes.h"
#include "LineTypes.h"
#include "Math/RandomStream.h"
#include "Math/UnrealMathSSE.h"
#include "Math/Vector2D.h"
#include "MathUtil.h"
#include "PlaneTypes.h"
#include "Polygon2.h"
#include "Templates/Function.h"
#include "Templates/PimplPtr.h"
#include "Templates/UnrealTemplate.h"
#include "VectorTypes.h"


namespace UE {
namespace Geometry {
template <typename T> class TGeneralPolygon2;
template <typename T> class TPolygon2;

using namespace UE::Math;

// Internal representation of mesh connectivity; not exposed to interface
struct FDelaunay2Connectivity;

class FDelaunay2
{
public:

	// Indicates result of triangulation
	enum class EResult
	{
		Success,
		// Has not yet tried to compute a triangulation
		NotComputed,
		// No input points
		EmptyInput,
		// Input did not span a 2D basis (was 1D or 0D) so could not form a triangle
		Collinear,
		// Could not create triangulation containing all requested constraint edges, typically due to intersections between requested edges
		MissingEdges,
		// Uncategorized failure
		Unknown
	};

	// Options for selecting what triangles to include in the output, for constrained Delaunay triangulation of polygons
	enum class EFillMode
	{
		// Fastest/simplest option: Keep all triangles if you'd have to cross a constrained edge to reach it from outside, ignoring edge orientation
		Solid,
		// Winding-number based fill options: Keep triangles based on the winding number
		PositiveWinding,
		NonZeroWinding,
		NegativeWinding,
		OddWinding
	};

	// Result of attempting to insert a single constraint edge
	enum class EConstrainEdgeResult : uint8
	{
		// Edge is in the triangulation and is tracked as constrained
		Inserted,
		// Other vertices lie exactly on the edge. The edge is inserted as a chain of constrained edges through them.
		SplitAtVertices,
		// An endpoint is a dropped duplicate vertex, and bAutomaticallyFixEdgesToDuplicateVertices is false.
		// The edge is inserted using the kept duplicate. Note the edge may also have been split, as in SplitAtVertices.
		InsertedToDuplicate,
		// Edge endpoints are the same vertex (possibly after duplicate remapping)
		Degenerate,
		// An endpoint is not a vertex of the triangulation
		MissingEndpoint,
		// A previously constrained edge crosses the edge.
		// If the edge was split at vertices on it, the pieces before the crossing stay inserted.
		BlockedByEdge,
		// Insertion failed for an unexpected internal reason
		Failed
	};

	// Diagnostics for one requested constraint edge
	struct FConstrainEdgeResult
	{
		// .A is the vertex for MissingEndpoint and the dropped duplicate for InsertedToDuplicate (B unused); the blocking edge for BlockedByEdge; Invalid() otherwise
		FIndex2i BlockingElement = FIndex2i::Invalid();
		EConstrainEdgeResult Result = EConstrainEdgeResult::Failed;
	};


	//
	// Inputs
	//

	// Source for random permutations, used internally in the triangulation algorithm
	FRandomStream RandomStream;

	// Unused. Has no effect on results or speed.
	bool bKeepFastEdgeAdjacencyData = false;

	// Option to fail, returning false and setting EResult::MissingEdges, if a requested constraint edge is not in the result (e.g., it crosses another constraint)
	// Note we automatically handle splitting edges that exactly cross an existing vertex, so these count as successes.
	// With bAutomaticallyFixEdgesToDuplicateVertices, an edge between two coincident vertices also counts as a success.
	// If false, insertion is best-effort. The call still reports success, and per-edge outcomes remain available via EdgeResultsOut.
	bool bValidateEdges = true;

	/**
	 * Predicates on vertex indices, for Triangulate, ConstrainEdges and Update to use in place of the orientation and comparison tests on the vertex coordinates.
	 * Used e.g. to provide exact predicates when the vertex coordinates are rounded from separately kept, higher-precision points.
	 * Not a way to triangulate faster. The tests on vertex coordinates are already exact, and each of these is a function call.
	 *
	 * For example, to triangulate float coordinates by the double points they were rounded from:
	 *   Predicates.Orient = [&Points](int32 A, int32 B, int32 C) { return (int32)FMath::Sign(ExactPredicates::Orient2<double>(Points[A], Points[B], Points[C])); };
	 *   Predicates.Compare = [&Points](int32 A, int32 B, int32 Axis) { return Points[A][Axis] < Points[B][Axis] ? -1 : (Points[A][Axis] > Points[B][Axis] ? 1 : 0); };
	 *
	 * The requirements on the predicates are:
	 *  - Both must be set.
	 *  - Both must be exact, and consistent with one position per vertex.
	 *    Approximate versions are not supported. They can give an invalid triangulation, or fail to triangulate.
	 *
	 * The vertex coordinates are still used where they only affect speed or which valid triangulation results: the in-circle test, the insertion order and the search start.
	 * On success, every triangle of the result has positive Orient. The result is Delaunay only where the coordinates agree with Orient.
	 * IsDelaunay and GetVoronoiCells always use the coordinates passed to them.
	 */
	struct FIndexPredicates
	{
		/** Sign of the orientation of A, B, C. Positive if counterclockwise, zero if collinear. */
		TFunction<int32(int32 A, int32 B, int32 C)> Orient;
		/** Sign of A minus B along coordinate Axis (0 or 1) */
		TFunction<int32(int32 A, int32 B, int32 Axis)> Compare;
	};
	/** Optional custom predicates. If provided, must outlive Triangulate, ConstrainEdges and Update calls. If null, exact predicates are used on the input Vertices. */
	const FIndexPredicates* IndexPredicates = nullptr;

	// Option to treat coincident vertices as one vertex in per-edge results, edge validation, HasEdges and IsDelaunay.
	// Either way, coincident vertices are treated as one vertex when inserting and filling edges.
	// Set it before Triangulate. Changing it before a later ConstrainEdges is not supported.
	bool bAutomaticallyFixEdgesToDuplicateVertices = false;

	// TODO: it would often be useful to pass in sparse vertex data
	//// Optional function to allow Triangulate to skip vertices
	//TFunction<bool(int32)> SkipVertexFn = nullptr;

	/**
	 * Compute an (optionally constrained) Delaunay triangulation.
	 * Note this clears any previously-held triangulation data, and triangulates the passed-in vertices (and optional edges) from scratch
	 *
	 * @param EdgeResultsOut If non-null, filled with one result per requested edge (left empty if triangulation failed before edge insertion)
	 * @return false if triangulation failed, or if bValidateEdges and any requested edge is not in the triangulation
	 */
	GEOMETRYCORE_API bool Triangulate(TArrayView<const TVector2<double>> Vertices, TArrayView<const FIndex2i> Edges = TArrayView<const FIndex2i>(), TArray<FConstrainEdgeResult>* EdgeResultsOut = nullptr);
	GEOMETRYCORE_API bool Triangulate(TArrayView<const TVector2<float>> Vertices, TArrayView<const FIndex2i> Edges = TArrayView<const FIndex2i>(), TArray<FConstrainEdgeResult>* EdgeResultsOut = nullptr);

	// Triangulate a polygon, and optionally pass back the resulting triangles
	// Uses the 'solid' fill mode, and fills the polygon regardless of the edge orientation
	// Note: TrianglesOut may be empty or incomplete if the input is self-intersecting.
	// Note this clears any previously-held triangulation data, and triangulates the passed-in polygon from scratch
	template<typename RealType>
	bool Triangulate(const TPolygon2<RealType>& Polygon, TArray<FIndex3i>* TrianglesOut = nullptr)
	{
		int32 NumVertices = Polygon.VertexCount();
		TArray<FIndex2i> Edges;
		Edges.Reserve(NumVertices - 1);
		for (int32 Last = NumVertices - 1, Idx = 0; Idx < NumVertices; Last = Idx++)
		{
			Edges.Add(FIndex2i(Last, Idx));
		}
		bool bSuccess = Triangulate(Polygon.GetVertices(), Edges);
		if (TrianglesOut)
		{
			*TrianglesOut = GetFilledTriangles(Edges, EFillMode::Solid);
		}
		return bSuccess;
	}

	// Triangulate a polygon, and optionally pass back the resulting triangles
	// Uses a winding-number-based fill mode, and relies on the general polygon having correct orientations
	// (Uses TGeneralPolygon2's OuterIsClockwise() to automatically choose between positive or negative winding)
	// OuterIsClockwise() is computed from the polygon's coordinates, also when IndexPredicates is set. To choose the fill mode, call Triangulate with vertices and edges, then GetFilledTriangles.
	// Note: TrianglesOut may be empty or incomplete if the input is self-intersecting.
	// Note this clears any previously-held triangulation data, and triangulates the passed-in general polygon from scratch
	// Vertices are numbered in the outer polygon's order, followed by each hole's vertices. TrianglesOut, VerticesOut and IndexPredicates use this numbering.
	template<typename RealType>
	bool Triangulate(const TGeneralPolygon2<RealType>& GeneralPolygon, TArray<FIndex3i>* TrianglesOut = nullptr, TArray<TVector2<RealType>>* VerticesOut = nullptr, bool bFallbackToGeneralizedWinding = false)
	{
		TArray<TVector2<RealType>> AllVertices;
		TArray<FIndex2i> AllEdges;

		auto AppendVertices = [&AllVertices, &AllEdges](const TArray<TVector2<RealType>>& Vertices)
		{
			if (Vertices.IsEmpty())
			{
				return;
			}

			int32 StartIdx = AllVertices.Num();
			AllVertices.Append(Vertices);
			AllEdges.Reserve(AllEdges.Num() + Vertices.Num() - 1);
			int32 NumVertices = Vertices.Num();
			for (int32 Last = NumVertices - 1, Idx = 0; Idx < NumVertices; Last = Idx++)
			{
				AllEdges.Add(FIndex2i(StartIdx + Last, StartIdx + Idx));
			}
		};
		AppendVertices(GeneralPolygon.GetOuter().GetVertices());
		for (int32 HoleIdx = 0; HoleIdx < GeneralPolygon.GetHoles().Num(); HoleIdx++)
		{
			AppendVertices(GeneralPolygon.GetHoles()[HoleIdx].GetVertices());
		}
		
		bool bSuccess = Triangulate(AllVertices, AllEdges);
		if (TrianglesOut)
		{
			EFillMode FillMode = GeneralPolygon.OuterIsClockwise() ? EFillMode::NegativeWinding : EFillMode::PositiveWinding;
			if (bSuccess || !bFallbackToGeneralizedWinding)
			{
				*TrianglesOut = GetFilledTriangles(AllEdges, FillMode);
			}
			else
			{
				GetFilledTrianglesGeneralizedWinding(*TrianglesOut, AllVertices, AllEdges, FillMode);
			}
		}
		if (VerticesOut)
		{
			*VerticesOut = MoveTemp(AllVertices);
		}
		return bSuccess;
	}

	/**
	 * Update an already-computed triangulation so the given edges are in the triangulation.
	 * An edge that passes exactly through other vertices is inserted as a chain of edges through them.
	 * Edges that cross a previously constrained edge, or reference a vertex that is not in the triangulation, are not inserted.
	 * Coincident vertices are treated as one vertex.
	 * @param EdgeResultsOut If non-null, filled with one result per requested edge
	 * @return false if bValidateEdges and any requested edge is not in the triangulation
	 */
	GEOMETRYCORE_API bool ConstrainEdges(TArrayView<const TVector2<double>> Vertices, TArrayView<const FIndex2i> Edges, TArray<FConstrainEdgeResult>* EdgeResultsOut = nullptr);
	GEOMETRYCORE_API bool ConstrainEdges(TArrayView<const TVector2<float>> Vertices, TArrayView<const FIndex2i> Edges, TArray<FConstrainEdgeResult>* EdgeResultsOut = nullptr);

	// Update the triangulation incrementally, assuming Vertices are unchanged before FirstNewIndex, and nothing after FirstNewIndex has been inserted yet
	// Constrained edges are preserved. A vertex inserted exactly on a constrained edge splits it into two constrained edges.
	GEOMETRYCORE_API bool Update(TArrayView<const TVector2<double>> Vertices, int32 FirstNewIdx);

	// Get the triangulation as an array of triangles
	// Note: This creates a new array each call, because the internal data structure does not have a triangle array
	GEOMETRYCORE_API TArray<FIndex3i> GetTriangles() const;

	// Get the triangulation as an array with a corresponding adjacency array, indicating the adjacent triangle on each triangle edge (-1 if no adjacent triangle)
	GEOMETRYCORE_API void GetTrianglesAndAdjacency(TArray<FIndex3i>& Triangles, TArray<FIndex3i>& Adjacency) const;

	/**
	 * Return the triangles that are inside the given edges, removing the outer boundary triangles
	 * If a Winding-Number-based fill mode is used, assumes edges are oriented and tracks the winding number across edges
	 * 
	 * @param Edges						The array of edges that were already constrained in the triangulation (by a previous call to Triangulate or ConstrainEdges)
	 * @param FillMode					Strategy to use to define which triangles to include in the output
	 * @return							A subset of the triangulation that is 'inside' the given edges, as defined by the FillMode
	 */
	TArray<FIndex3i> GetFilledTriangles(TArrayView<const FIndex2i> Edges, EFillMode FillMode = EFillMode::PositiveWinding)
	{
		TArray<FIndex3i> Triangles;
		GetFilledTriangles(Triangles, Edges, FillMode);
		return Triangles;
	}

	/**
	 * Get (by reference) the triangles that are inside the given edges, removing the outer boundary triangles
	 * If a Winding-Number-based fill mode is used, assumes edges are oriented and tracks the winding number across edges
	 *
	 * @param TrianglesOut				Will be filled with a subset of the triangulation that is 'inside' the given edges, as defined by the FillMode
	 * @param Edges						The array of edges that were already constrained in the triangulation (by a previous call to Triangulate or ConstrainEdges), including any that were split at vertices lying on them or that end at a dropped duplicate vertex
	 * @param FillMode					Strategy to use to define which triangles to include in the output
	 * @return							true if the result was well defined and consistent; false otherwise. Solid fill mode always has a well defined result; Winding-number-based fills do not if the edges have open spans.
	 *									Note the triangulation will still be filled by best-effort even if the function returns false.
	 */
	GEOMETRYCORE_API bool GetFilledTriangles(TArray<FIndex3i>& TrianglesOut, TArrayView<const FIndex2i> Edges, EFillMode FillMode = EFillMode::PositiveWinding) const;

	/**
	 * Get (by reference) the triangles that are inside the given edges, using a generalized winding number method to determine which triangles are inside
	 * Not valid for EFillMode::Solid, will fall back to the above GetFilledTriangles method in that case.
	 * 
	 * This method is for triangulations where the edges did not define a fully-closed shape, either by construction or due to un-resolved edge intersections in the input.
	 * Note that it is slower than the standard GetFilledTriangles, and is worse for closed polygons where all edges were successfully constrained.
	 *
	 * @param TrianglesOut				Will be filled with a subset of the triangulation that is 'inside' the given edges, as defined by the FillMode
	 * @param Vertices					The array of vertices that were used in the triangulation (by the previous call to Triangulate)
	 * @param Edges						The array of edges that were already constrained in the triangulation (by a previous call to Triangulate or ConstrainEdges)
	 * @param FillMode					Strategy to use to define which triangles to include in the output
	 * @return							true if the result was well defined and consistent; false otherwise. Solid fill mode always has a well defined result; Winding-number-based fills do not if the edges have open spans.
	 *									Note the triangulation will still be filled by best-effort even if the function returns false.
	 */
	GEOMETRYCORE_API bool GetFilledTrianglesGeneralizedWinding(TArray<FIndex3i>& TrianglesOut, TArrayView<const TVector2<double>> Vertices, TArrayView<const FIndex2i> Edges, EFillMode FillMode = EFillMode::PositiveWinding) const;
	GEOMETRYCORE_API bool GetFilledTrianglesGeneralizedWinding(TArray<FIndex3i>& TrianglesOut, TArrayView<const TVector2<float>> Vertices, TArrayView<const FIndex2i> Edges, EFillMode FillMode = EFillMode::PositiveWinding) const;

	/**
	 * Get (by reference) the triangles that are inside the given edges, removing the outside-boundary triangles and the inside-hole triangles
	 * 
	 * @param TrianglesOut					Will be filled with a subset of the triangulation that is 'inside' the given edges, as defined by the FillMode
	 * @param BoundaryEdges					Constrained edges in the triangulation that define the boundary of the desired shape, including any that were split at vertices lying on them or that end at a dropped duplicate vertex
	 * @param HoleEdges						Constrained edges in the triangulation that define inner holes of the desired shape, including any that were split at vertices lying on them or that end at a dropped duplicate vertex
	 * @return								true if any result was successfully computed (including an empty result).
	 *										Currently only returns false if Triangulate() has not been called yet.
	 */
	GEOMETRYCORE_API bool GetFilledTriangles(TArray<FIndex3i>& TrianglesOut, TArrayView<const FIndex2i> BoundaryEdges, TArrayView<const FIndex2i> HoleEdges) const;

	// @return true if this is a constrained Delaunay triangulation
	bool IsConstrained() const
	{
		return bIsConstrained;
	}

	// @return true if triangulation is Delaunay, useful for validating results (note: likely to be false if edges are constrained)
	GEOMETRYCORE_API bool IsDelaunay(TArrayView<const FVector2f> Vertices, TArrayView<const FIndex2i> SkipEdges = TArrayView<const FIndex2i>()) const;
	GEOMETRYCORE_API bool IsDelaunay(TArrayView<const FVector2d> Vertices, TArrayView<const FIndex2i> SkipEdges = TArrayView<const FIndex2i>()) const;

	// @return true if triangulation has the given edges, useful for validating results
	GEOMETRYCORE_API bool HasEdges(TArrayView<const FIndex2i> Edges) const;

	// Remap any references to duplicate vertices to only reference the vertices used in the triangulation
	GEOMETRYCORE_API void FixDuplicatesOnEdge(FIndex2i& Edge);

	// @return true if the edge is in the triangulation
	GEOMETRYCORE_API bool HasEdge(const FIndex2i& Edge, bool bRemapDuplicates);

	/**
	 * Get the change in winding number across each triangulation edge, for a set of oriented constraint edges.
	 * An edge inserted as a chain of edges through other vertices is counted on each edge of the chain.
	 * Coincident vertices are treated as one vertex. An edge between two of them is not counted.
	 *
	 * @param Edges					Edges as passed to Triangulate or ConstrainEdges
	 * @param WindingChangesOut		Maps each triangulation edge that is part of any of the Edges to its winding change. The key has the lower vertex index first.
	 *								The value is the number of Edges directed from the lower to the higher vertex index, minus the number directed the other way. An edge with equal counts both ways is in the map with value 0.
	 * @return						false if part of any of the Edges is not in the triangulation. WindingChangesOut still has the parts that are.
	 */
	GEOMETRYCORE_API bool GetEdgeWindingChanges(TArrayView<const FIndex2i> Edges, TMap<FIndex2i, int32>& WindingChangesOut) const;

	// @return true if the input had duplicate vertices, and so not all vertices could be used in the triangulation.
	GEOMETRYCORE_API bool HasDuplicates() const;

	// @return the vertex a dropped duplicate vertex coincides with, or Index if it is not a dropped duplicate
	GEOMETRYCORE_API int32 RemapIfDuplicate(int32 Index) const;



	/**
	 * Get Voronoi diagram cells as dual of the Delaunay triangulation.  You must call Triangulate() before calling this.
	 * @param Vertices			Vertices of the Delaunay triangulation, to be used as the sites of the Voronoi diagram
	 * @param bIncludeBoundary	If true, include the cells on the boundary of the diagram.  These cells are conceptually infinite, but will be clipped to a bounding box.
	 * @param ClipBounds		If non-empty, all Voronoi diagram cells will be clipped to this rectangle.
	 * @param ExpandBounds		Amount to expand the clipping bounds beyond the Bounds argument (or the bounding box of non-boundary Voronoi cells, if Bounds was empty)
	 * @return					The cells of each Voronoi site, or an empty array if the Triangulation was not yet computed
	 */
	GEOMETRYCORE_API TArray<TArray<FVector2d>> GetVoronoiCells(TArrayView<const FVector2d> Vertices, bool bIncludeBoundary = false, FAxisAlignedBox2d ClipBounds = FAxisAlignedBox2d::Empty(), double ExpandBounds = 0.0) const;
	GEOMETRYCORE_API TArray<TArray<FVector2f>> GetVoronoiCells(TArrayView<const FVector2f> Vertices, bool bIncludeBoundary = false, FAxisAlignedBox2f ClipBounds = FAxisAlignedBox2f::Empty(), float ExpandBounds = 0.0f) const;

	/**
	 * Compute Voronoi diagram cells
	 * @param Sites				Positions to use as the sites of the Voronoi diagram
	 * @param bIncludeBoundary	If true, include the cells on the boundary of the diagram.  These cells are conceptually infinite, but will be clipped to a bounding box.
	 * @param ClipBounds		If non-empty, all Voronoi diagram cells will be clipped to this rectangle.
	 * @param ExpandBounds		Amount to expand the clipping bounds beyond the Bounds argument (or the bounding box of non-boundary Voronoi cells, if Bounds was empty)
	 * @return					The cells of each Voronoi site, or an empty array if the Triangulation was not yet computed
	 */
	template<typename RealType>
	static TArray<TArray<TVector2<RealType>>> ComputeVoronoiCells(TArrayView<const TVector2<RealType>> Sites, bool bIncludeBoundary = false, TAxisAlignedBox2<RealType> ClipBounds = TAxisAlignedBox2<RealType>::Empty(), RealType ExpandBounds = (RealType)0)
	{
		FDelaunay2 Delaunay;
		Delaunay.Triangulate(Sites);
		return Delaunay.GetVoronoiCells(Sites, bIncludeBoundary, ClipBounds, ExpandBounds);
	}

	/** @return Last triangulation result -- either Success, NotComputed, or a reason for failure */
	EResult GetResult() const
	{
		return Result;
	}
	
	/** @return Whether the triangulation result supports computing a Voronoi diagram -- i.e., if it was triangulated, or a collinear input */
	bool CanComputeVoronoiCells() const
	{
		return Result == EResult::Collinear || Result == EResult::Success;
	}

protected:
	TPimplPtr<FDelaunay2Connectivity> Connectivity;

	bool bIsConstrained = false;

	// helper to perform standard validation on results after Triangulate or ConstrainEdges calls
	UE_DEPRECATED(5.5, "No longer used by the implementation and may be removed")
	bool ValidateResult(TArrayView<const FIndex2i> Edges) const
	{
		return !bValidateEdges || HasEdges(Edges);
	}

private:
	EResult Result = EResult::NotComputed;

	bool ValidateEdgesResult(bool bAllEdgesInserted)
	{
		if (bValidateEdges && !bAllEdgesInserted)
		{
			Result = EResult::MissingEdges;
			return false;
		}
		return true;
	}
};

} // end namespace UE::Geometry
} // end namespace UE
