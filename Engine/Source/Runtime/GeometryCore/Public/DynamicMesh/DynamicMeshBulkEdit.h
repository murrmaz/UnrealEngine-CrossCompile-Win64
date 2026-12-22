// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "DynamicMesh/DynamicMesh3.h"
#include "Templates/UnrealTemplate.h"
#include "Containers/Array.h"
#include "IndexTypes.h"

namespace UE 
{
namespace Geometry
{

class FDynamicMeshBulkEdit : FNoncopyable
{
public:
	GEOMETRYCORE_API FDynamicMeshBulkEdit(FDynamicMesh3& EditMesh, bool bInBuildEdgeLists = true);
	GEOMETRYCORE_API ~FDynamicMeshBulkEdit();

	// Set the vertex, triangle and edge count.
	// 
	// If EdgeCount is set > 0, SetTriEdgeIndices and SetEdge should be called for all triangles and edges respectively.
	// Each edge's Vert must be sorted, smaller vertex ID first.
	//
	// If EdgeCount is set to 0, these methods do not need to be called, the edge topology will be built in Finalize.
	// Finalize then gives the same mesh as calling InsertTriangle for each triangle in ID order.
	// It drops degenerate triangles and triangles on an edge that already has two. Check IsTriangle after Finalize to find them.
	//
	// Providing edges explicitly, if available, is of course the faster option.
	// 
	// SetVertex, SetTriVertexIndices should be called exactly once per vertex/triangle.
	//
	GEOMETRYCORE_API void Initialize(int VertexCount, int TriangleCount, int EdgeCount);

	// per-triangle vertex indices, which correspond to the vertices provided by SetVertex.
	// not thread-safe
	inline void SetTriVertexIndices(const int TriangleID, const FIndex3i& VertexIndices)
	{
		Mesh.Triangles[TriangleID] = VertexIndices;
		Mesh.VertexRefCounts.Increment(VertexIndices.A);
		Mesh.VertexRefCounts.Increment(VertexIndices.B);
		Mesh.VertexRefCounts.Increment(VertexIndices.C);
	}

	// per-triangle edge indices, which correspond to the edges provided by SetEdge, thread-safe
	inline void SetTriEdgeIndices(const int TriangleID, const FIndex3i& EdgeIndices)
	{
		Mesh.TriangleEdges[TriangleID] = EdgeIndices;
	}

	// thread-safe
	inline void SetVertex(const int VertexID, const FVector3d& Position)
	{
		Mesh.Vertices[VertexID] = Position;
	}

	// thread-safe
	inline void SetEdge(const int EdgeID, const FDynamicMesh3::FEdge& Edge)
	{
		Mesh.Edges[EdgeID] = Edge;
	}

	// Explicit finalization (also called in dtor), after which the DynamicMesh is usable.
	// At the minimum the vertices and vertex indices need to be provided (the topology will be built),
	// or, more efficiencly, the edges are provided directly.
	// The mesh must not be read or modified, including enabling attributes, until Finalize returns.
	GEOMETRYCORE_API void Finalize();
	
private:

	void BuildTopology();

	void BuildEdgeLists();

	FDynamicMesh3& Mesh;
	bool bBuildEdgeLists { true };
};

} // namespace Geometry
} // namespace UE
