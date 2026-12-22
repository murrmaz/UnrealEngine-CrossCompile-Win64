// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "DynamicMesh/DynamicMeshBulkEdit.h"

#include <fstream>

namespace UE 
{
namespace Geometry
{

	FDynamicMeshBulkEdit::FDynamicMeshBulkEdit(FDynamicMesh3& EditMesh, bool bInBuildEdgeLists)
		: Mesh(EditMesh)
		, bBuildEdgeLists(bInBuildEdgeLists)
	{
	}

	FDynamicMeshBulkEdit::~FDynamicMeshBulkEdit()
	{
		Finalize();
	}

	void FDynamicMeshBulkEdit::Initialize(int VertexCount, int TriangleCount, int EdgeCount)
	{
		Mesh.Clear();
		check(Mesh.VertexEdgeLists.Size() == 0);

		Mesh.Vertices.Resize(VertexCount);
		Mesh.VertexRefCounts.InitDense(VertexCount);

		Mesh.Triangles.Resize(TriangleCount);
		Mesh.TriangleRefCounts.InitDense(TriangleCount);
		Mesh.TriangleEdges.Resize(TriangleCount);

		Mesh.Edges.Resize(EdgeCount);
		Mesh.EdgeRefCounts.InitDense(EdgeCount);
	}

	void FDynamicMeshBulkEdit::Finalize()
	{
		if (Mesh.Edges.IsEmpty())
		{
			BuildTopology();
		}

		if (bBuildEdgeLists && Mesh.VertexEdgeLists.Size() == 0)
		{
			BuildEdgeLists();
		}
	}

	void FDynamicMeshBulkEdit::BuildTopology()
	{
		check(Mesh.Edges.IsEmpty());
		check(Mesh.EdgeRefCounts.IsEmpty());

		// Accept or reject triangles in ID order with InsertTriangle's rules, and number edges in the order it creates them.
		const int32 NumTriangles = int32(Mesh.Triangles.Num());
		const int32 NumVertices = int32(Mesh.Vertices.Num());
		// Slot indices are int32
		checkf(NumTriangles <= MAX_int32 / 6, TEXT("FDynamicMeshBulkEdit can't build edges for more than %d triangles"), MAX_int32 / 6);

		// Give each vertex a run of slots, two per triangle it's in, for the edges added so far.
		// A slot holds the edge's other vertex and its edge ID.
		TArray<int32> FirstSlot;
		FirstSlot.SetNumZeroed(NumVertices + 1);
		for (int32 TriangleID = 0; TriangleID < NumTriangles; ++TriangleID)
		{
			const FIndex3i Triangle = Mesh.Triangles[TriangleID];
			FirstSlot[Triangle.A + 1] += 2;
			FirstSlot[Triangle.B + 1] += 2;
			FirstSlot[Triangle.C + 1] += 2;
		}
		for (int32 VertexID = 0; VertexID < NumVertices; ++VertexID)
		{
			FirstSlot[VertexID + 1] += FirstSlot[VertexID];
		}
		TArray<int32> EndSlot(FirstSlot.GetData(), NumVertices);
		TArray<FIndex2i> Slots;
		Slots.SetNumUninitialized(FirstSlot[NumVertices]);
		auto FindEdge = [&FirstSlot, &EndSlot, &Slots](int32 VertexA, int32 VertexB)
		{
			// Scan the vertex with fewer edges. Scanning a high-valence vertex for each of its edges is quadratic.
			const bool bScanA = EndSlot[VertexA] - FirstSlot[VertexA] <= EndSlot[VertexB] - FirstSlot[VertexB];
			const int32 ScanVertex = bScanA ? VertexA : VertexB;
			const int32 OtherVertex = bScanA ? VertexB : VertexA;
			for (int32 Slot = FirstSlot[ScanVertex]; Slot < EndSlot[ScanVertex]; ++Slot)
			{
				if (Slots[Slot].A == OtherVertex)
				{
					return Slots[Slot].B;
				}
			}
			return int32(IndexConstants::InvalidID);
		};

		int32 LastKeptTriangleID = IndexConstants::InvalidID;
		bool bRejectedAny = false;
		for (int32 TriangleID = 0; TriangleID < NumTriangles; ++TriangleID)
		{
			const FIndex3i Triangle = Mesh.Triangles[TriangleID];
			FIndex3i TriangleEdges(IndexConstants::InvalidID, IndexConstants::InvalidID, IndexConstants::InvalidID);
			bool bReject = Triangle.A == Triangle.B || Triangle.A == Triangle.C || Triangle.B == Triangle.C;
			for (int32 Corner = 0; Corner < 3 && !bReject; ++Corner)
			{
				const int32 EdgeID = FindEdge(Triangle[Corner], Triangle[(Corner + 1) % 3]);
				if (EdgeID != IndexConstants::InvalidID)
				{
					TriangleEdges[Corner] = EdgeID;
					// Reject a triangle on an edge that already has two
					bReject = Mesh.Edges[EdgeID].Tri[1] != IndexConstants::InvalidID;
				}
			}

			if (bReject)
			{
				Mesh.VertexRefCounts.Decrement(Triangle.A);
				Mesh.VertexRefCounts.Decrement(Triangle.B);
				Mesh.VertexRefCounts.Decrement(Triangle.C);
				Mesh.TriangleRefCounts.Decrement(TriangleID);
				bRejectedAny = true;
				continue;
			}
	
			for (int32 Corner = 0; Corner < 3; ++Corner)
			{
				if (TriangleEdges[Corner] != IndexConstants::InvalidID)
				{
					Mesh.Edges[TriangleEdges[Corner]].Tri[1] = TriangleID;
				}
				else
				{
					const int32 MinVertex = FMath::Min(Triangle[Corner], Triangle[(Corner + 1) % 3]);
					const int32 MaxVertex = FMath::Max(Triangle[Corner], Triangle[(Corner + 1) % 3]);
					TriangleEdges[Corner] = int32(Mesh.Edges.Num());
					Mesh.Edges.Add(FDynamicMesh3::FEdge{ { MinVertex, MaxVertex }, { TriangleID, IndexConstants::InvalidID } });
					Slots[EndSlot[MinVertex]++] = FIndex2i(MaxVertex, TriangleEdges[Corner]);
					Slots[EndSlot[MaxVertex]++] = FIndex2i(MinVertex, TriangleEdges[Corner]);
				}
			}
			Mesh.TriangleEdges[TriangleID] = TriangleEdges;
			LastKeptTriangleID = TriangleID;
		}
	
		Mesh.EdgeRefCounts.InitDense(int32(Mesh.Edges.Num()));

		if (bRejectedAny)
		{
			// Like InsertTriangle, drop the IDs after the last kept triangle and free the other rejected ones
			const int32 NumTriangleIDs = LastKeptTriangleID + 1;
			Mesh.Triangles.Resize(NumTriangleIDs);
			Mesh.TriangleEdges.Resize(NumTriangleIDs);
			Mesh.TriangleRefCounts.Trim(NumTriangleIDs);
			Mesh.TriangleRefCounts.RebuildFreeList();
		}
	}

	void FDynamicMeshBulkEdit::BuildEdgeLists()
	{
		// populate edge lists
		Mesh.VertexEdgeLists.ResizeAndAllocateBlocks(Mesh.VertexCount());
		for (typename TArray<FVector3d>::SizeType EdgeIdx=0; EdgeIdx<Mesh.Edges.Num(); ++EdgeIdx)
		{
			Mesh.VertexEdgeLists.Insert(Mesh.Edges[EdgeIdx].Vert[0], EdgeIdx);
			Mesh.VertexEdgeLists.Insert(Mesh.Edges[EdgeIdx].Vert[1], EdgeIdx);
		}
	}

} // namespace Geometry
} // namespace UE
