// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Port of geometry3Sharp MeshPlaneCut

#pragma once

#include "MathUtil.h"
#include "VectorTypes.h"
#include "GeometryTypes.h"
#include "DynamicMesh/InfoTypes.h"


namespace UE
{
namespace Geometry
{

class FDynamicMesh3;


//
// Class to support local planar simplification, to reduce excess edges created by plane cuts, edge loop insertions, and similar operations
// (Note a custom version of this logic also exists on the FMeshBoolean class)
//
class FLocalPlanarSimplify
{
public:
	// Simplification settings

	/** Degrees of deviation from coplanar that we will still simplify */
	double SimplificationAngleTolerance = .1;
	/**
	 * If triangle quality (aspect ratio) is worse than this threshold, only simplify in ways that improve quality.  If <= 0, triangle quality is ignored.
	 *  Note: For aspect ratio we use definition: 4*TriArea / (sqrt(3)*MaxEdgeLen^2), ref: https://people.eecs.berkeley.edu/~jrs/papers/elemj.pdf p.53
	 *  Equilateral triangles have value 1; Smaller values -> lower quality
	 */
	double TryToImproveTriQualityThreshold = .25;
	/** Prevent simplification from distorting triangle groups */
	bool bPreserveTriangleGroups = true;
	/** Prevent simplification from distorting vertex UVs */
	bool bPreserveVertexUVs = true;
	/** Prevent simplification from distorting overlay UVs */
	bool bPreserveOverlayUVs = true;
	/** When preserving UVs, sets maximum allowed change in UV coordinates from collapsing an edge, measured at the removed vertex */
	float UVDistortTolerance = FMathf::ZeroTolerance;
	/** Prevent simplification from distorting vertex normals */
	bool bPreserveVertexNormals = true;
	/** When preserving normals, sets maximum allowed change in normals from collapsing an edge, measured at the removed vertex in degrees */
	float NormalDistortTolerance = .01f;


	/**
	 * Simplify Mesh along the given edges, and update the edge set accordingly
	 * @param Mesh				Mesh to simplify
	 * @param InOutEdges		Edges to simplify along -- will be updated to remove any edges that have been collapsed by simplification
	 * @param ProcessCollapse	Optional function to be called whenever the simplification collapses an edge
	 */
	GEOMETRYCORE_API void SimplifyAlongEdges(FDynamicMesh3& Mesh, TSet<int32>& InOutEdges, TUniqueFunction<void(const DynamicMeshInfo::FEdgeCollapseInfo&)> ProcessCollapse = nullptr) const;

	/**
	 * Collapse degenerate edges. Note that SimplifyAlongEdges currently assumes that this (or a similar pass) is run beforehand
	 * @param Mesh Mesh to repair
	 * @param InOutEdges Set of edges to consider for collapse; optionally updated by removing edges at they are collapsed
	 * @param bRemoveAllDegenerateFromInputSet Whether we should also check whether the neighbor edges removed by collapse were also in the set. Note: Often not needed, and has additional processing cost.
	 * @param DegenerateEdgeLenTol Tolerance length at which we collapse edges
	 * @param TriangleSelection	Optional set tracking an active selection. Any triangles removed by collapse will also be removed from the set.*/
	GEOMETRYCORE_API static void CollapseDegenerateEdges(FDynamicMesh3& Mesh, TSet<int32>& InOutEdges, bool bRemoveAllDegenerateFromInputSet = false,
		double DegenerateEdgeLenTol = UE_DOUBLE_SMALL_NUMBER, TSet<int>* TriangleSelection = nullptr);

	/** Callbacks and counts of CollapseDegenerateTriangles. */
	struct FDegenerateTriangleCollapse
	{
		/// Optional Callbacks:
		
		/**
		 * Called for each split of a degenerate triangle's long edge, before the new vertex is collapsed into the opposite vertex.
		 * That collapse removes the new vertex, the degenerate triangle and one of the triangles added by the split, and does not call ProcessCollapse.
		 */
		TUniqueFunction<void(const DynamicMeshInfo::FEdgeSplitInfo&)> ProcessSplit;
		/** Called for each collapse of a short edge */
		TUniqueFunction<void(const DynamicMeshInfo::FEdgeCollapseInfo&)> ProcessCollapse;
		/**
		 * Returns the other vertices that must stay at the same position as a vertex. Set when the mesh has separate vertices at
		 * one position that should stay together, for example along an unwelded seam. With these vertices in a map:
		 *   Collapse.GetCoincidentVertices = [&CoincidentWith](int32 VertexID, TArray<int32, TInlineAllocator<4>>& CoincidentOut) { CoincidentOut.Append(CoincidentWith[VertexID]); };
		 * Coincident vertices move together. None of them moves if any is outside the Vertices passed to CollapseDegenerateTriangles.
		 * After a collapse, the vertices returned for the removed vertex must also be returned for the kept vertex. Update them in ProcessCollapse.
		 */
		TUniqueFunction<void(int32 VertexID, TArray<int32, TInlineAllocator<4>>& CoincidentOut)> GetCoincidentVertices;
		/** Called with the two vertices of a long edge and the opposite vertex merged into it. The edge is replaced by the two edges from its ends to that vertex. */
		TUniqueFunction<void(FIndex2i, int32)> ProcessLongEdgeReplaced;
		
		/// Results:
		
		/** Short edges collapsed */
		int32 NumCollapsed = 0;
		/** Long edges that had the opposite vertex merged into them. Includes degenerate triangles deleted on an open border. */
		int32 NumMergedIntoEdge = 0;
		/** Degenerate triangles left because neither end of their short edge may move */
		int32 NumLeftBetweenFixedVertices = 0;
		/** Degenerate triangles left because the merge would take a vertex off an open border, delete a triangle with two edges on an open border, or collapse the edge at the end of an attribute seam */
		int32 NumLeftOnBorderOrSeam = 0;
		/** Degenerate triangles left because the merge would flip a triangle beside them */
		int32 NumLeftWouldFlip = 0;
		/** Degenerate triangles left because the merge would make a degenerate triangle across their long edge */
		int32 NumLeftDegenerateNeighbor = 0;
		/** Degenerate triangles left because the edge collapse, edge split or triangle removal failed on the mesh */
		int32 NumLeftMeshRefused = 0;

		int32 NumLeft() const
		{
			return NumLeftBetweenFixedVertices + NumLeftOnBorderOrSeam + NumLeftWouldFlip + NumLeftDegenerateNeighbor + NumLeftMeshRefused;
		}
	};

	/**
	 * Collapses degenerate triangles around the given vertices without opening holes. Moves only those vertices.
	 * A triangle is degenerate when its height over its longest edge is less than Tolerance.
	 *
	 * A degenerate triangle is removed in one of these ways:
	 *  - If an end of the long edge is within Tolerance of the opposite vertex, the short edge between them is collapsed.
	 *  - Otherwise, if the long edge is the triangle's only edge on an open border, the triangle is deleted.
	 *  - Otherwise the long edge is split and the new vertex is collapsed into the opposite vertex. No vertex moves.
	 *
	 * A degenerate triangle is left, and counted in Collapse, if removing it would:
	 *  - move a vertex outside Vertices, or a vertex that must stay coincident with one outside Vertices (FDegenerateTriangleCollapse::GetCoincidentVertices)
	 *  - take a vertex off an open border, delete a triangle with two edges on an open border, or collapse the edge at the end of an attribute seam
	 *  - flip a triangle beside it, or make a degenerate triangle across its long edge
	 * It is also left if the edge collapse, edge split or triangle removal fails on the mesh.
	 *
	 * @param Mesh Mesh to repair
	 * @param Vertices Only these vertices may move. Triangles with a vertex in this set are checked, and triangles whose vertex in the set a collapse removed.
	 * @param Tolerance Height below which a triangle is degenerate. Nothing is removed unless it is positive.
	 * @param Collapse Optional callbacks, and the counts of what was done
	 */
	GEOMETRYCORE_API static void CollapseDegenerateTriangles(FDynamicMesh3& Mesh, const TSet<int32>& Vertices, double Tolerance, FDegenerateTriangleCollapse& Collapse);


	//
	// The below helper functions are used by SimplifyAlongEdges, but also the similar customized versions of the same algorithm in FMeshBoolean and FMeshSelfUnion as well
	//

	/**
	 * Test if the triangles connected to a vertex are all coplanar
	 * @param Mesh The mesh to query
	 * @param VID The vertex to query
	 * @param DotTolerance If the dot product of two normals are >= this tolerance, the normals are considered equivalent
	 * @param The normal of the first triangle attached to the vertex.
	 * @return Whether all the triangles were coplanar
	 */
	static GEOMETRYCORE_API bool IsFlat(const FDynamicMesh3& Mesh, int VID, double DotTolerance, FVector3d& OutFirstNormal);

	/**
	 * Test if the triangles connected to a vertex could be flattened by folding along the given edge
	 * @param Mesh The mesh to query
	 * @param EID The edge around which the triangles are allowed to fold
	 * @param VID The vertex to query
	 * @param DotTolerance If the dot product of two normals are >= this tolerance, the normals are considered equivalent
	 * @param The normal of the first triangle attached to the vertex.
	 * @return Whether all the triangles were coplanar
	 */
	static GEOMETRYCORE_API bool IsDevelopableAlongEdge(const FDynamicMesh3& Mesh, int EID, int VID, double DotTolerance, FVector3d& NormalA, bool& bIsFlat);

	/**
	 * Test if a given edge collapse would cause a triangle flip or other unacceptable decrease in mesh quality
	 * Specialized for collapsing at flat triangles
	 * @param Mesh The mesh to query
	 * @param RemoveVNormal Only used if bHasMultipleNormals==false, i.e. if the surface is locally flat, to avoid recomputing the normal. The normal for all triangles surrounding RemoveV.
	 * @param RemoveV The vertex to consider removing by an edge collapse
	 * @param RemoveVPos The position of the vertex RemoveV
	 * @param KeepV The vertex that is not being removed in the edge collapse
	 * @param KeepVPos The position of vertex KeepV
	 * @param TryToImproveTriQualityThreshold Threshold for triangle quality (see comment for class member, above)
	 * @param bHasMultipleNormals If false, assume the triangulation is locally flat, so we can use ExpectNormal instead of recomputing the expected normal
	 */
	static GEOMETRYCORE_API bool CollapseWouldHurtTriangleQuality(
		const FDynamicMesh3& Mesh, const FVector3d& RemoveVNormal,
		int32 RemoveV, const FVector3d& RemoveVPos, int32 KeepV, const FVector3d& KeepVPos,
		double TryToImproveTriQualityThreshold, bool bHasMultipleNormals = false
	);

	/**
	 * Test if a given edge collapse would change the mesh shape, mesh triangle group shape, or UVs unacceptably
	 */
	static GEOMETRYCORE_API bool CollapseWouldChangeShapeOrUVs(
		const FDynamicMesh3& Mesh, const TSet<int>& PathEdgeSet, double DotTolerance, int SourceEID,
		int32 RemoveV, const FVector3d& RemoveVPos, int32 KeepV, const FVector3d& KeepVPos,
		const FVector3d& EdgeDir, bool bPreserveTriangleGroups, bool bPreserveUVsForMesh,
		bool bPreserveVertexUVs, bool bPreserveOverlayUVs, float UVToleranceSq,
		bool bPreserveVertexNormals, float NormalEqualCosThreshold);

};

} // end namespace UE::Geometry
} // end namespace UE
