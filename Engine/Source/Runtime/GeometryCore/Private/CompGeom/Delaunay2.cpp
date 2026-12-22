// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CompGeom/Delaunay2.h"

#include "CompGeom/ExactPredicates.h"
#include "Spatial/ZOrderCurvePoints.h"
#include "MathUtil.h"
#include "Math/VectorRegister.h"

#include "Algo/RandomShuffle.h"
#include "Algo/RemoveIf.h"

#include "Async/ParallelFor.h"
#include "Templates/Function.h"

namespace UE
{
namespace Geometry
{

// Simple triangle connectivity structure designed for Delaunay triangulation specifically; may not support e.g. non-manifold meshes
// To support Delaunay triangulation algorithms, the structure supports having a single 'ghost vertex' connected to the boundary of the triangulation
// Each vertex stores the oriented edges leaving it, with the vertex opposite each edge. This follows the vertex-link mesh of Blandford, Blelloch, Cardoze and Kadow,
// "Compact Representations of Simplicial Meshes in Two and Three Dimensions" (2005), without the compression.
struct FDelaunay2Connectivity
{
	static constexpr int32 GhostIndex = -1;
	static constexpr int32 InvalidIndex = -2;

	FDelaunay2Connectivity(bool bMatchEdgesToDuplicates) : bMatchEdgesToDuplicates(bMatchEdgesToDuplicates)
	{}

	void Empty(int32 ExpectedMaxVertices = 0)
	{
		bHasDuplicates = false;
		Links.Reset();
		Links.SetNum(ExpectedMaxVertices);
		Overflow.Empty();
		NumOrientedEdges = 0;
		ConstrainedEdges.Empty();
		SplitConstraints.Empty();
	}

	// Makes room for triangles on vertices with indices below NumVertices
	void SetMinNumVertices(int32 NumVertices)
	{
		if (Links.Num() < NumVertices)
		{
			Links.SetNum(NumVertices);
		}
	}

	bool HasEdge(const FIndex2i& Edge) const
	{
		return GetVertex(Edge) != InvalidIndex;
	}

	int32 NumTriangles() const
	{
		return NumOrientedEdges / 3;
	}

	int32 NumHalfEdges() const
	{
		return NumOrientedEdges;
	}

	void GetTriangles(TArray<FIndex3i>& Triangles) const
	{
		// One extra element for the triangle the loop writes before testing whether to keep it
		Triangles.SetNumUninitialized(NumTriangles() + 1, EAllowShrinking::No);
		FIndex3i* Out = Triangles.GetData();
		int32 NumOut = 0;
		for (int32 VID = 0; VID < Links.Num(); ++VID)
		{
			const FVertexLinks& VertexLinks = Links.GetData()[VID];
			for (int32 Slot = 0; Slot < FVertexLinks::NumSlots; ++Slot)
			{
				const int32 B = VertexLinks.Keys[Slot];
				const int32 C = VertexLinks.Values[Slot];
				Out[NumOut] = FIndex3i(VID, B, C);
				// Keep the triangle only if C is its smallest vertex. The unsigned compare rejects a negative C, and C < B then rejects a negative B.
				NumOut += int32((uint32)C < (uint32)VID) & int32(C < B);
			}
		}
		for (const TPair<FIndex2i, int32>& EdgeVert : Overflow)
		{
			if (EdgeVert.Value >= 0 && EdgeVert.Value < EdgeVert.Key.A && EdgeVert.Value < EdgeVert.Key.B)
			{
				Out[NumOut++] = FIndex3i(EdgeVert.Key.A, EdgeVert.Key.B, EdgeVert.Value);
			}
		}
		Triangles.SetNum(NumOut, EAllowShrinking::No);
	}

	TArray<FIndex3i> GetTriangles() const
	{
		TArray<FIndex3i> Triangles;
		GetTriangles(Triangles);
		return Triangles;
	}

	void GetTrianglesAndAdjacency(TArray<FIndex3i>& Triangles, TArray<FIndex3i>& Adjacency) const
	{
		GetTriangles(Triangles);

		// Because the connectivity doesn't know anything about our triangle indices,
		// it's easiest to build the Adjacency data from scratch with a new Map
		Adjacency.Init(FIndex3i::Invalid(), Triangles.Num());
		TMap<FIndex2i, int32> EdgeToTri;
		for (int32 TriIdx = 0; TriIdx < Triangles.Num(); TriIdx++)
		{
			const FIndex3i& Tri = Triangles[TriIdx];
			for (int32 Sub0 = 2, Sub1 = 0; Sub1 < 3; Sub0 = Sub1++)
			{
				FIndex2i RevEdge(Tri[Sub1], Tri[Sub0]);
				int32* NbrTriIdx = EdgeToTri.Find(RevEdge);
				if (NbrTriIdx)
				{
					const FIndex3i& AdjTri = Triangles[*NbrTriIdx];
					int32 AdjSub = AdjTri.IndexOf(RevEdge.A);
					Adjacency[*NbrTriIdx][AdjSub] = TriIdx;
					Adjacency[TriIdx][Sub0] = *NbrTriIdx;

					EdgeToTri.Remove(RevEdge); // only need the match once
				}
				else
				{
					EdgeToTri.Add(FIndex2i(RevEdge.B, RevEdge.A), TriIdx);
				}
			}
		}
	}

	// return the triangle indices rotated s.t. the smallest vertex is first (and the winding is unchanged)
	inline FIndex3i AsUniqueTriangle(const FIndex2i& Edge, int32 Vertex) const
	{
		if (Edge.A < Edge.B)
		{
			if (Vertex < Edge.A)
			{
				return FIndex3i(Vertex, Edge.A, Edge.B);
			}
			else
			{
				return FIndex3i(Edge.A, Edge.B, Vertex);
			}
		}
		else
		{
			if (Vertex < Edge.B)
			{
				return FIndex3i(Vertex, Edge.A, Edge.B);
			}
			else
			{
				return FIndex3i(Edge.B, Vertex, Edge.A);
			}
		}
	}

	bool GetEdgeWindingChanges(TArrayView<const FIndex2i> Edges, TMap<FIndex2i, int32>& WindingChangesOut) const
	{
		bool bHasAllEdges = true;
		WindingChangesOut.Reset();
		WindingChangesOut.Reserve(Edges.Num());
		for (FIndex2i Edge : Edges)
		{
			// A negative index would match a ghost edge in HasEdge
			if (!Links.IsValidIndex(Edge.A) || !Links.IsValidIndex(Edge.B) || Edge.A == Edge.B)
			{
				bHasAllEdges = false;
				continue;
			}
			// Remap dropped duplicates even if !MatchesEdgesToDuplicates()
			FixDuplicatesOnEdge(Edge);
			if (Edge.A == Edge.B)
			{
				continue;
			}
			ForEachConstraintPiece(Edge, [this, &WindingChangesOut, &bHasAllEdges](const FIndex2i& Piece)
			{
				if (HasEdge(Piece))
				{
					WindingChangesOut.FindOrAdd(AsUnorientedEdge(Piece), 0) += Piece.A < Piece.B ? 1 : -1;
				}
				else
				{
					bHasAllEdges = false;
				}
			});
		}
		return bHasAllEdges;
	}

	bool GetFilledTriangles(TArray<FIndex3i>& TrianglesOut, TArrayView<const FIndex2i> Edges, FDelaunay2::EFillMode FillMode) const
	{
		bool bWellDefinedResult = true;

		TMap<FIndex2i, int32> EdgeDelta;
		GetEdgeWindingChanges(Edges, EdgeDelta);


		TMap<FIndex3i, int32> Windings;
		struct FWalk
		{
			FIndex2i Edge;
			int32 Winding;
		};
		TArray<FWalk> ToWalk;

		auto GetWindingChange = [&EdgeDelta](FIndex2i Edge)
		{
			int32 Sign = Edge.A > Edge.B ? 1 : -1;
			Edge = AsUnorientedEdge(Edge);
			int32* Change = EdgeDelta.Find(Edge);
			if (!Change)
			{
				return 0;
			}
			else
			{
				return Sign * (*Change);
			}
		};
		auto WalkEdge = [FillMode, &EdgeDelta, &ToWalk, &GetWindingChange](const FIndex2i& Edge, int32 BeforeWinding)
		{
			if (FillMode == FDelaunay2::EFillMode::Solid)
			{
				if (!EdgeDelta.Contains(AsUnorientedEdge(Edge))) // in solid fill, only check if the edge is present
				{
					ToWalk.Add({ FIndex2i(Edge.B, Edge.A), 1 });
				}
			}
			else
			{
				int32 Winding = BeforeWinding + GetWindingChange(Edge);
				ToWalk.Add({ FIndex2i(Edge.B, Edge.A), Winding });
			}
		};

		// First walk all the ghost triangles, through their non-ghost edge
		int32 GhostTriCount = 0;
		EnumerateOrientedEdges([&WalkEdge, &GhostTriCount](const FIndex2i& Edge, int32 Vertex) -> bool
		{
			if (Vertex == GhostIndex)
			{
				WalkEdge(Edge, 0);
				GhostTriCount++;
			}
			return true;
		});

		int32 PickIdx = 0;
		while (ToWalk.Num())
		{
			// Traverse the walk list in something similar to a breadth-first traversal
			// Non-closed shapes in the input edges will give different results depending on visit order
			//  and depth-first traversal would be more sensitive to starting triangle in that case
			PickIdx = (PickIdx + 1) % ToWalk.Num();
			const FWalk Walk = ToWalk[PickIdx];
			ToWalk.RemoveAtSwap(PickIdx, EAllowShrinking::No);
			int32 Vert = GetVertex(Walk.Edge);
			FIndex3i UniqueTri = AsUniqueTriangle(Walk.Edge, Vert);
			if (UniqueTri.A < 0) // it's a ghost
			{
				continue;
			}
			int32* Winding = Windings.Find(UniqueTri);
			if (Winding)
			{
				bWellDefinedResult = bWellDefinedResult && (*Winding == Walk.Winding);
				continue;
			}
			Windings.Add(UniqueTri, Walk.Winding);
			WalkEdge(FIndex2i(Walk.Edge.B, Vert), Walk.Winding);
			WalkEdge(FIndex2i(Vert, Walk.Edge.A), Walk.Winding);
		}

		TrianglesOut.Reset();
		if (FillMode == FDelaunay2::EFillMode::Solid)
		{
			TrianglesOut.Reserve(NumTriangles() - GhostTriCount - Windings.Num());
			// everything we *didn't* walk over is included
			EnumerateTriangles([&Windings, &TrianglesOut](const FIndex2i& Edge, int32 Vertex) -> bool
				{
					FIndex3i Triangle(Vertex, Edge.A, Edge.B);
					if (!Windings.Contains(Triangle))
					{
						TrianglesOut.Add(Triangle);
					}
					return true;
				}, true /*bSkipGhosts*/);
		}
		else
		{
			TrianglesOut.Reserve(Windings.Num());
			for (const TPair<FIndex3i, int32>& TriWinding : Windings)
			{
				if ((FillMode == FDelaunay2::EFillMode::NegativeWinding	&& TriWinding.Value < 0) ||
					(FillMode == FDelaunay2::EFillMode::NonZeroWinding	&& TriWinding.Value != 0) ||
					(FillMode == FDelaunay2::EFillMode::PositiveWinding && TriWinding.Value > 0) ||
					(FillMode == FDelaunay2::EFillMode::OddWinding		&& (TriWinding.Value % 2) != 0))
				{
					TrianglesOut.Add(TriWinding.Key);
				}
			}
		}
		return bWellDefinedResult;
	}

	template<typename RealType>
	bool GetFilledTrianglesGeneralizedWinding(TArray<FIndex3i>& TrianglesOut, TArrayView<const TVector2<RealType>> Vertices, TArrayView<const FIndex2i> BoundaryEdges, FDelaunay2::EFillMode FillMode) const
	{
		if (FillMode == FDelaunay2::EFillMode::Solid)
		{
			UE_LOGF(LogGeometry, Warning, "Generalized Winding-based fill does not support the Solid fill mode -- instead using the exact fill path.");
			GetFilledTriangles(TrianglesOut, BoundaryEdges, FillMode);
			return false;
		}
		
		TrianglesOut = GetTriangles();
		TArray<bool> FillTri;
		FillTri.SetNumUninitialized(TrianglesOut.Num());
		ParallelFor(TrianglesOut.Num(), [&](int32 TriIdx)
			{
				const FIndex3i Tri = TrianglesOut[TriIdx];
				const TVector2<RealType> Centroid = (Vertices[Tri.A] + Vertices[Tri.B] + Vertices[Tri.C]) / (RealType)3;
				RealType ApproxWinding = (RealType)0;
				for (const FIndex2i& Edge : BoundaryEdges)
				{
					TVector2<RealType> A = Vertices[Edge.A] - Centroid;
					TVector2<RealType> B = Vertices[Edge.B] - Centroid;
					ApproxWinding += TMathUtil<RealType>::Atan2(A.X * B.Y - A.Y * B.X, A.X * B.X + A.Y * B.Y);
				}
				const int32 Winding = FMath::RoundToInt32(ApproxWinding * TMathUtil<RealType>::InvTwoPi);
				FillTri[TriIdx] = (
					(FillMode == FDelaunay2::EFillMode::NegativeWinding && Winding < 0) ||
					(FillMode == FDelaunay2::EFillMode::NonZeroWinding && Winding != 0) ||
					(FillMode == FDelaunay2::EFillMode::PositiveWinding && Winding > 0) ||
					(FillMode == FDelaunay2::EFillMode::OddWinding && (Winding % 2) != 0)
				);
			});

		for (int32 TriIdx = 0; TriIdx < TrianglesOut.Num(); ++TriIdx)
		{
			if (!FillTri[TriIdx])
			{
				FillTri.RemoveAtSwap(TriIdx, EAllowShrinking::No);
				TrianglesOut.RemoveAtSwap(TriIdx, EAllowShrinking::No);
				TriIdx--; // re-consider the index w/ the newly swapped element
			}
		}
		return true;
	}

	bool GetFilledTriangles(TArray<FIndex3i>& TrianglesOut, TArrayView<const FIndex2i> BoundaryEdges, TArrayView<const FIndex2i> HoleEdges) const
	{
		TSet<FIndex2i> BoundarySet, HoleSet;
		auto AddToSet = [this](TArrayView<const FIndex2i> Edges, TSet<FIndex2i>& Set)
		{
			for (FIndex2i Edge : Edges)
			{
				FixDuplicatesOnEdge(Edge);
				ForEachConstraintPiece(Edge, [&Set](const FIndex2i& Piece)
				{
					Set.Add(AsUnorientedEdge(Piece));
				});
			}
		};
		AddToSet(BoundaryEdges, BoundarySet);
		AddToSet(HoleEdges, HoleSet);

		TMap<FIndex3i, bool> InBoundary;
		struct FWalk
		{
			FIndex2i Edge;
		};
		TArray<FWalk> ToWalkOuter;
		TArray<FWalk> ToWalkInner;

		auto WalkOuter = [&ToWalkOuter, &ToWalkInner, &HoleSet, &BoundarySet](const FIndex2i& Edge)
		{
			FIndex2i Unoriented = AsUnorientedEdge(Edge);
			if (HoleSet.Contains(Unoriented))
			{
				return;
			}
			FIndex2i ReverseEdge(Edge.B, Edge.A);
			if (BoundarySet.Contains(Unoriented))
			{
				ToWalkInner.Add({ ReverseEdge });
			}
			else
			{
				ToWalkOuter.Add({ ReverseEdge });
			}
		};

		auto WalkInner = [&ToWalkInner, &HoleSet](const FIndex2i& Edge)
		{
			FIndex2i Unoriented = AsUnorientedEdge(Edge);
			if (HoleSet.Contains(Unoriented))
			{
				return;
			}
			FIndex2i ReverseEdge(Edge.B, Edge.A);
			ToWalkInner.Add({ ReverseEdge });
		};

		// First walk all the ghost triangles, through their non-ghost edge
		EnumerateOrientedEdges([&WalkOuter](const FIndex2i& Edge, int32 Vertex) -> bool
		{
			if (Vertex == GhostIndex)
			{
				WalkOuter(Edge);
			}
			return true;
		});

		// Next walk up to the outer boundary
		while (!ToWalkOuter.IsEmpty())
		{
			const FWalk Walk = ToWalkOuter.Pop(EAllowShrinking::No);
			int32 Vert = GetVertex(Walk.Edge);
			FIndex3i UniqueTri = AsUniqueTriangle(Walk.Edge, Vert);
			if (UniqueTri.A < 0) // it's a ghost
			{
				continue;
			}
			bool* InBoundaryPtr = InBoundary.Find(UniqueTri);
			if (InBoundaryPtr)
			{
				continue;
			}
			InBoundary.Add(UniqueTri, false);
			WalkOuter(FIndex2i(Walk.Edge.B, Vert));
			WalkOuter(FIndex2i(Vert, Walk.Edge.A));
		}

		// Finally walk up to the inner hole boundary
		int32 SolidTriCount = 0;
		while (!ToWalkInner.IsEmpty())
		{
			const FWalk Walk = ToWalkInner.Pop(EAllowShrinking::No);
			int32 Vert = GetVertex(Walk.Edge);
			FIndex3i UniqueTri = AsUniqueTriangle(Walk.Edge, Vert);
			if (UniqueTri.A < 0) // it's a ghost
			{
				continue;
			}
			bool* InBoundaryPtr = InBoundary.Find(UniqueTri);
			if (InBoundaryPtr)
			{
				continue;
			}
			InBoundary.Add(UniqueTri, true);
			WalkInner(FIndex2i(Walk.Edge.B, Vert));
			WalkInner(FIndex2i(Vert, Walk.Edge.A));
		}

		TrianglesOut.Reset();
		
		TrianglesOut.Reserve(InBoundary.Num());
		EnumerateTriangles([&InBoundary, &TrianglesOut](const FIndex2i& Edge, int32 Vertex) -> bool
			{
				FIndex3i Triangle(Vertex, Edge.A, Edge.B);
				bool* InBoundaryPtr = InBoundary.Find(Triangle);
				if (InBoundaryPtr && *InBoundaryPtr)
				{
					TrianglesOut.Add(Triangle);
				}
				return true;
			}, true /*bSkipGhosts*/);
		
		return true;
	}

	static bool IsGhost(const FIndex2i& Edge, int32 Vertex)
	{
		return Edge.A == GhostIndex || Edge.B == GhostIndex || Vertex == GhostIndex;
	}

	static bool IsGhost(const FIndex2i& Edge)
	{
		return Edge.A == GhostIndex || Edge.B == GhostIndex;
	}

	void AddTriangle(const FIndex3i& Tri)
	{
		checkSlow(Tri.A != Tri.B && Tri.A != Tri.C && Tri.B != Tri.C);
		AddOrientedEdge(Tri.A, Tri.B, Tri.C);
		AddOrientedEdge(Tri.B, Tri.C, Tri.A);
		AddOrientedEdge(Tri.C, Tri.A, Tri.B);
	}

	// Create a first initial triangle that is surround by ghost triangles
	void InitWithGhosts(const FIndex3i& Tri)
	{
		AddTriangle(Tri);
		AddTriangle(FIndex3i(Tri.B, Tri.A, GhostIndex));
		AddTriangle(FIndex3i(Tri.C, Tri.B, GhostIndex));
		AddTriangle(FIndex3i(Tri.A, Tri.C, GhostIndex));
	}

	void DeleteTriangle(const FIndex3i& Tri)
	{
		RemoveOrientedEdge(Tri.A, Tri.B);
		RemoveOrientedEdge(Tri.B, Tri.C);
		RemoveOrientedEdge(Tri.C, Tri.A);
	}

	int32 GetVertex(const FIndex2i& Edge) const
	{
		if (Edge.A == GhostIndex)
		{
			return Links.IsValidIndex(Edge.B) ? Links[Edge.B].FromGhostValue : InvalidIndex;
		}
		if (!Links.IsValidIndex(Edge.A))
		{
			return InvalidIndex;
		}
		const FVertexLinks& VertexLinks = Links.GetData()[Edge.A];
		// An empty slot matches Edge.B == InvalidIndex, and holds InvalidIndex as its value
		if (const uint32 FoundSlots = FindSlots(VertexLinks, Edge.B))
		{
			return VertexLinks.Values[FMath::CountTrailingZeros(FoundSlots)];
		}
		if (VertexLinks.NumOverflow() > 0)
		{
			const int32* V = Overflow.Find(Edge);
			if (V)
			{
				return *V;
			}
		}
		return InvalidIndex;
	}

	// Records a dropped duplicate even if !MatchesEdgesToDuplicates()
	void MarkDuplicateVertex(int32 Orig, int32 Duplicate)
	{
		DuplicateVertices.Add(Duplicate, Orig);
	}

	bool MatchesEdgesToDuplicates() const
	{
		return bMatchEdgesToDuplicates;
	}

	// called during triangulation when a duplicate vertex is found
	void SetHasDuplicates()
	{
		bHasDuplicates = true;
	}

	// @return whether duplicate vertices were detected during triangulation
	bool HasDuplicates() const
	{
		return bHasDuplicates;
	}

	void FixDuplicatesOnEdge(FIndex2i& Edge) const
	{
		const int32* OrigA = DuplicateVertices.Find(Edge.A);
		if (OrigA)
		{
			Edge.A = *OrigA;
		}
		const int32* OrigB = DuplicateVertices.Find(Edge.B);
		if (OrigB)
		{
			Edge.B = *OrigB;
		}
	}

	int32 RemapIfDuplicate(int32 Index) const
	{
		const int32* Remap = DuplicateVertices.Find(Index);
		return Remap ? *Remap : Index;
	}

	static FIndex2i AsUnorientedEdge(FIndex2i Edge)
	{
		Edge.Sort();
		return Edge;
	}

	void AddConstrainedEdge(const FIndex2i& Edge)
	{
		ConstrainedEdges.Add(AsUnorientedEdge(Edge));
	}

	// Reserves for the first batch of constraints only. TSet::Reserve allocates exactly, with no growth slack.
	// TODO: reserve every batch once TSet has a ReserveWithSlack like TArray's?
	void ReserveInitialConstrainedEdges(int32 Num)
	{
		if (ConstrainedEdges.IsEmpty())
		{
			ConstrainedEdges.Reserve(Num);
		}
	}

	// Records that constraint Edge was split at Vertex, which lies strictly inside it
	void AddSplitConstraint(const FIndex2i& Edge, int32 Vertex)
	{
		SplitConstraints.Add(AsUnorientedEdge(Edge), Vertex);
	}

	// Replaces constrained edge Edge with two constrained edges through Vertex, and records the split
	void SplitConstrainedEdge(const FIndex2i& Edge, int32 Vertex)
	{
		ConstrainedEdges.Remove(AsUnorientedEdge(Edge));
		AddConstrainedEdge(FIndex2i(Edge.A, Vertex));
		AddConstrainedEdge(FIndex2i(Vertex, Edge.B));
		AddSplitConstraint(Edge, Vertex);
	}

	// Calls PieceFn on each piece Edge was split into, in order from Edge.A to Edge.B, or on Edge itself if it wasn't split
	void ForEachConstraintPiece(const FIndex2i& Edge, TFunctionRef<void(const FIndex2i&)> PieceFn) const
	{
		TArray<FIndex2i, TInlineAllocator<8>> ToExpand;
		ToExpand.Add(Edge);
		while (!ToExpand.IsEmpty())
		{
			FIndex2i Piece = ToExpand.Pop(EAllowShrinking::No);
			if (const int32* SplitVertex = SplitConstraints.Find(AsUnorientedEdge(Piece)))
			{
				ToExpand.Add(FIndex2i(*SplitVertex, Piece.B));
				ToExpand.Add(FIndex2i(Piece.A, *SplitVertex));
			}
			else
			{
				PieceFn(Piece);
			}
		}
	}

	bool IsEdgeConstrained(const FIndex2i& Edge) const
	{
		return ConstrainedEdges.Contains(AsUnorientedEdge(Edge));
	}

	bool HasAnyConstrainedEdges() const
	{
		return !ConstrainedEdges.IsEmpty();
	}

	// Get any edge BC opposite vertex A, such that triangle ABC is in the mesh (or return InvalidIndex edge if no such edge is present)
	// Returns an InvalidIndex edge for the ghost vertex
	FIndex2i GetEdge(int32 Vertex) const
	{
		if (!Links.IsValidIndex(Vertex))
		{
			return FIndex2i(InvalidIndex, InvalidIndex);
		}
		const FVertexLinks& VertexLinks = Links[Vertex];
		if (const uint32 UsedSlots = FVertexLinks::AllSlots & ~FindSlots(VertexLinks, InvalidIndex))
		{
			const int32 Slot = FMath::CountTrailingZeros(UsedSlots);
			return FIndex2i(VertexLinks.Keys[Slot], VertexLinks.Values[Slot]);
		}
		if (VertexLinks.NumOverflow() > 0)
		{
			// Every slot is empty. All edges leaving Vertex are in Overflow.
			for (const TPair<FIndex2i, int32>& EV : Overflow)
			{
				if (Vertex == EV.Key.A)
				{
					return FIndex2i(EV.Key.B, EV.Value);
				}
			}
		}
		return FIndex2i(InvalidIndex, InvalidIndex);
	}
	
	// Call a function on every oriented edge (+ next vertex) on the mesh
	// (note the number of edges visited will be 3x the number of triangles)
	// VisitFunctionType is expected to take (FIndex2i Edge, int32 Vertex) and return bool
	// Returning false from VisitFn will end the enumeration early
	template<typename VisitFunctionType>
	void EnumerateOrientedEdges(VisitFunctionType VisitFn) const
	{
		for (int32 VID = 0; VID < Links.Num(); ++VID)
		{
			const FVertexLinks& VertexLinks = Links[VID];
			for (int32 Slot = 0; Slot < FVertexLinks::NumSlots; ++Slot)
			{
				if (VertexLinks.Keys[Slot] != InvalidIndex && !VisitFn(FIndex2i(VID, VertexLinks.Keys[Slot]), VertexLinks.Values[Slot]))
				{
					return;
				}
			}
			if (VertexLinks.FromGhostValue != InvalidIndex && !VisitFn(FIndex2i(GhostIndex, VID), VertexLinks.FromGhostValue))
			{
				return;
			}
		}
		for (const TPair<FIndex2i, int32>& EdgeVert : Overflow)
		{
			if (!VisitFn(EdgeVert.Key, EdgeVert.Value))
			{
				return;
			}
		}
	}

	// Similar to EnumerateOrientedEdges but only visits each triangle once, instead of 3x
	// Calls VisitFn(FIndex2i Edge, int32 Vertex) with Vertex always smaller than the Edge.A and Edge.B
	// Returning false from VisitFn will end the enumeration early
	// @param bSkipGhosts If true, skip ghost triangles (triangles connected to the ghost vertex)
	template<typename VisitFunctionType>
	void EnumerateTriangles(VisitFunctionType VisitFn, bool bSkipGhosts = false) const
	{
		EnumerateOrientedEdges([&VisitFn, bSkipGhosts](const FIndex2i& Edge, int32 Vertex) -> bool
		{
			// to visit triangles only once, only visit when the vertex ID is smaller than the edge IDs
			// since the vertex ID is the smallest ID, it is also the only one we need to check vs the GhostIndex (if we're skipping ghosts)
			if (Edge.A < Vertex || Edge.B < Vertex || (bSkipGhosts && Vertex == GhostIndex))
			{
				return true;
			}
			return (bool)VisitFn(Edge, Vertex);
		});
	}

protected:
	// Oriented edges leaving one vertex V. Slot S holds edge (V, Keys[S]) of triangle (V, Keys[S], Values[S]).
	// Sized and aligned to one cache line.
	struct alignas(64) FVertexLinks
	{
		static constexpr int32 NumSlots = 7;
		static constexpr uint32 AllSlots = (1u << NumSlots) - 1;

		// InvalidIndex in an empty slot. The element after the slots is the number of edges leaving V that are stored in Overflow.
		int32 Keys[NumSlots + 1];
		// InvalidIndex in an empty slot
		int32 Values[NumSlots];
		// Value for edge (GhostIndex, V), or InvalidIndex if that edge is not in the mesh.
		// The ghost vertex has no slots. Each edge leaving it is stored at the edge's second vertex.
		int32 FromGhostValue = InvalidIndex;

		FVertexLinks()
		{
			for (int32 Slot = 0; Slot < NumSlots; ++Slot)
			{
				Keys[Slot] = InvalidIndex;
				Values[Slot] = InvalidIndex;
			}
			NumOverflow() = 0;
		}

		int32& NumOverflow()
		{
			return Keys[NumSlots];
		}
		int32 NumOverflow() const
		{
			return Keys[NumSlots];
		}
	};
	static_assert(sizeof(FVertexLinks) == 64 && FVertexLinks::NumSlots == 7);

	// Indexed by vertex
	TArray<FVertexLinks> Links;
	// Oriented edges that didn't fit in the slots of their first vertex, mapped to their opposite vertices
	TMap<FIndex2i, int32> Overflow;
	int32 NumOrientedEdges = 0;

	// @return bit mask of the slots of VertexLinks that hold Key
	static FORCEINLINE uint32 FindSlots(const FVertexLinks& VertexLinks, int32 Key)
	{
		// Compare all of Keys as two registers, then drop the bit of the overflow count
		const VectorRegister4Int KeyRegister = VectorIntSet1(Key);
		const uint32 Low = (uint32)VectorMaskBits(VectorCastIntToFloat(VectorIntCompareEQ(VectorIntLoadAligned(VertexLinks.Keys), KeyRegister)));
		const uint32 High = (uint32)VectorMaskBits(VectorCastIntToFloat(VectorIntCompareEQ(VectorIntLoadAligned(VertexLinks.Keys + 4), KeyRegister)));
		return (Low | (High << 4)) & FVertexLinks::AllSlots;
	}

	void AddOrientedEdge(int32 A, int32 B, int32 C)
	{
		checkSlow(GetVertex(FIndex2i(A, B)) == InvalidIndex);
		NumOrientedEdges++;
		if (A == GhostIndex)
		{
			checkSlow(Links.IsValidIndex(B));
			Links.GetData()[B].FromGhostValue = C;
			return;
		}
		checkSlow(Links.IsValidIndex(A));
		FVertexLinks& VertexLinks = Links.GetData()[A];
		if (const uint32 EmptySlots = FindSlots(VertexLinks, InvalidIndex))
		{
			const int32 Slot = FMath::CountTrailingZeros(EmptySlots);
			VertexLinks.Keys[Slot] = B;
			VertexLinks.Values[Slot] = C;
			return;
		}
		Overflow.Add(FIndex2i(A, B), C);
		VertexLinks.NumOverflow()++;
	}

	void RemoveOrientedEdge(int32 A, int32 B)
	{
		if (A == GhostIndex)
		{
			if (Links.IsValidIndex(B) && Links[B].FromGhostValue != InvalidIndex)
			{
				Links[B].FromGhostValue = InvalidIndex;
				NumOrientedEdges--;
			}
			return;
		}
		if (!Links.IsValidIndex(A) || B == InvalidIndex)
		{
			return;
		}
		FVertexLinks& VertexLinks = Links.GetData()[A];
		if (const uint32 FoundSlots = FindSlots(VertexLinks, B))
		{
			const int32 Slot = FMath::CountTrailingZeros(FoundSlots);
			VertexLinks.Keys[Slot] = InvalidIndex;
			VertexLinks.Values[Slot] = InvalidIndex;
			NumOrientedEdges--;
			return;
		}
		if (VertexLinks.NumOverflow() > 0 && Overflow.Remove(FIndex2i(A, B)) > 0)
		{
			VertexLinks.NumOverflow()--;
			NumOrientedEdges--;
		}
	}

	bool bHasDuplicates = false;
	// Whether an edge to a dropped duplicate vertex counts as the edge to the vertex it coincides with, in per-edge results and queries.
	// Insertion and fills use the coincident vertex either way.
	bool bMatchEdgesToDuplicates = false;
	TMap<int32, int32> DuplicateVertices;

	// Unoriented edges inserted as constraints
	TSet<FIndex2i> ConstrainedEdges;

	// Constraints split at a vertex exactly on them, keyed by unoriented constraint after duplicate remapping.
	// The value is the split vertex. Either half may have its own entry.
	TMap<FIndex2i, int32> SplitConstraints;
};

namespace DelaunayInternal
{
	// @return true if P is on the closed segment AB, given P is exactly on the line through A and B
	template<typename RealType>
	bool IsCollinearPointOnSegment(const TVector2<RealType>& A, const TVector2<RealType>& B, const TVector2<RealType>& P)
	{
		if (A.X != B.X)
		{
			return TInterval1<RealType>::MakeFromUnordered(A.X, B.X).Contains(P.X);
		}
		return TInterval1<RealType>::MakeFromUnordered(A.Y, B.Y).Contains(P.Y);
	}

	template<typename RealType>
	struct TCoordinatePredicates
	{
		// If false, the triangulation may not be Delaunay
		static constexpr bool bInCircleAgreesWithOrient = true;

		TArrayView<const TVector2<RealType>> Vertices;

		RealType Orient(int32 A, int32 B, int32 C) const
		{
			return ExactPredicates::Orient2<RealType>(Vertices[A], Vertices[B], Vertices[C]);
		}

		RealType InCircle(int32 A, int32 B, int32 C, int32 D) const
		{
			return ExactPredicates::InCircle2<RealType>(Vertices[A], Vertices[B], Vertices[C], Vertices[D]);
		}

		bool IsSamePoint(int32 A, int32 B) const
		{
			return Vertices[A] == Vertices[B];
		}

		bool IsCollinearPointOnSegment(int32 A, int32 B, int32 P) const
		{
			return DelaunayInternal::IsCollinearPointOnSegment(Vertices[A], Vertices[B], Vertices[P]);
		}
	};

	template<typename RealType>
	struct TIndexPredicateCalls
	{
		// InCircle tests the vertex coordinates, and may disagree with FIndexPredicates::Orient
		static constexpr bool bInCircleAgreesWithOrient = false;

		TArrayView<const TVector2<RealType>> Vertices;
		const FDelaunay2::FIndexPredicates& IndexPredicates;

		RealType Orient(int32 A, int32 B, int32 C) const
		{
			return (RealType)IndexPredicates.Orient(A, B, C);
		}

		RealType InCircle(int32 A, int32 B, int32 C, int32 D) const
		{
			return ExactPredicates::InCircle2<RealType>(Vertices[A], Vertices[B], Vertices[C], Vertices[D]);
		}

		bool IsSamePoint(int32 A, int32 B) const
		{
			return IndexPredicates.Compare(A, B, 0) == 0 && IndexPredicates.Compare(A, B, 1) == 0;
		}

		// @return true if P is on the closed segment AB, given Orient(A, B, P) is zero
		bool IsCollinearPointOnSegment(int32 A, int32 B, int32 P) const
		{
			const int32 Axis = IndexPredicates.Compare(A, B, 0) != 0 ? 0 : 1;
			return IndexPredicates.Compare(P, A, Axis) * IndexPredicates.Compare(P, B, Axis) <= 0;
		}
	};

	// @return true if Vertex is inside the circumcircle of Tri
	// For ghost triangles, this is defined as being on the one solid edge of the triangle or inside that edge's half-space
	template<typename RealType, typename PredicatesType>
	bool InTriCircle(const PredicatesType& Predicates, FIndex3i Tri, int32 Vertex)
	{
		int32 GhostSub = Tri.IndexOf(FDelaunay2Connectivity::GhostIndex);
		if (GhostSub == -1)
		{
			return Predicates.InCircle(Tri.A, Tri.B, Tri.C, Vertex) > 0;
		}
		FIndex3i GhostFirst = Tri.GetCycled(FDelaunay2Connectivity::GhostIndex);
		const RealType Pred = Predicates.Orient(GhostFirst.B, GhostFirst.C, Vertex);
		if (Pred > 0)
		{
			return true;
		}
		if (Pred < 0)
		{
			return false;
		}
		// Pred == 0 case: need to check if Vertex is *on* the edge
		return Predicates.IsCollinearPointOnSegment(GhostFirst.B, GhostFirst.C, Vertex);
	}

	// @return triangle containing Vertex
	template<typename RealType, typename PredicatesType>
	FIndex3i WalkToContainingTri(FRandomStream& Random, FDelaunay2Connectivity& Connectivity, const PredicatesType& Predicates, FIndex3i StartTri, int32 Vertex, bool bAssumeDelaunay, int32& IsDuplicateOfOut)
	{
		IsDuplicateOfOut = FDelaunay2Connectivity::InvalidIndex;

		constexpr int32 GhostV = FDelaunay2Connectivity::GhostIndex; // shorter name

		auto ChooseCross = [&Random, bAssumeDelaunay, &Predicates, Vertex, GhostV](const FIndex3i& Tri, bool bSkipFirst) -> int32
		{
			auto CrossesEdge = [&Predicates, Vertex, GhostV](int32 A, int32 B, bool bOnGhostTri) -> bool
			{
				if (!bOnGhostTri || (A != GhostV && B != GhostV))
				{
					const RealType Orient = Predicates.Orient(A, B, Vertex);
					// Note: could refine to quickly say we're on the triangle in the ghost + orient==0 case, if we're exactly on the edge, but this only saves walking one edge
					if (Orient < 0 || (bOnGhostTri && Orient == 0))
					{
						return true;
					}
				}
				return false;
			};

			int32 Choose[2]{ -1, -1 };
			int32 Chosen = 0;
			bool bIsGhost = Tri.Contains(GhostV);
			int32 NextSub[3]{ 1, 2, 0 };
			for (int32 EdgeSub = (int32)bSkipFirst; EdgeSub < 3; EdgeSub++)
			{
				if (CrossesEdge(Tri[EdgeSub], Tri[NextSub[EdgeSub]], bIsGhost))
				{
					// On a Delaunay mesh we can always walk across the first edge that has the target vertex on the other side of it
					if (bAssumeDelaunay)
					{
						return EdgeSub;
					}
					// If the mesh is not Delaunay, randomly choose between edges that have the target vertex on the other side; this avoids a possible infinite cycle
					else
					{
						Choose[Chosen++] = EdgeSub;
					}
				}
			}
			if (Chosen == 0)
			{
				return -1; // we're on this tri
			}
			else if (Chosen == 1)
			{
				return Choose[0];
			}
			else // (Chosen == 2)
			{
				return Choose[Random.RandHelper(2)];
			}
		};
		
		FIndex3i WalkTri = StartTri;
		int32 Cross = ChooseCross(WalkTri, false);
		int32 NumSteps = 0;
		int32 NextIdx[3]{ 1,2,0 };
		while (Cross != -1)
		{
			// if !bAssumeDelaunay, the random edge walk could choose poorly enough for any amount of steps to occur, but it should not happen in practice ...
			// if this ensure() triggers it is more likely that some other problem has caused an infinite loop
			if (!ensure(NumSteps++ < Connectivity.NumTriangles() * 100))
			{
				return FIndex3i(FDelaunay2Connectivity::InvalidIndex, FDelaunay2Connectivity::InvalidIndex, FDelaunay2Connectivity::InvalidIndex);
			}

			FIndex2i OppEdge = FIndex2i(WalkTri[NextIdx[Cross]], WalkTri[Cross]);
			int32 OppVert = Connectivity.GetVertex(OppEdge);
			checkSlow(OppVert != FDelaunay2Connectivity::InvalidIndex);
			WalkTri = FIndex3i(OppEdge.A, OppEdge.B, OppVert);
			Cross = ChooseCross(WalkTri, true);
		}

		if (WalkTri.A >= 0 && Predicates.IsSamePoint(Vertex, WalkTri.A))
		{
			IsDuplicateOfOut = WalkTri.A;
		}
		else if (WalkTri.B >= 0 && Predicates.IsSamePoint(Vertex, WalkTri.B))
		{
			IsDuplicateOfOut = WalkTri.B;
		}
		else if (WalkTri.C >= 0 && Predicates.IsSamePoint(Vertex, WalkTri.C))
		{
			IsDuplicateOfOut = WalkTri.C;
		}

		return WalkTri;
	}

	// Insert Vertex into the triangulation; it must already be on the OnTri triangle
	// Uses Bowyer-Watson algorithm:
	//  1. Delete all the connected triangles whose circumcircles contain the vertex
	//  2. Make a fan of triangles from the new vertex out to the border of the deletions
	// @return one of the inserted triangles containing Vertex
	template<typename RealType, typename PredicatesType>
	FIndex3i Insert(FDelaunay2Connectivity& Connectivity, const PredicatesType& Predicates, FIndex3i OnTri, int32 ToInsertV)
	{
		// depth first search + deletion of triangles whose circles contain vertex
		TArray<FIndex2i, TInlineAllocator<32>> ToConsider;
		auto DeleteTri = [&ToConsider, &Connectivity](FIndex3i Tri)
		{
			Connectivity.DeleteTriangle(Tri);

			ToConsider.Add(FIndex2i(Tri.B, Tri.A));
			ToConsider.Add(FIndex2i(Tri.C, Tri.B));
			ToConsider.Add(FIndex2i(Tri.A, Tri.C));
		};
		DeleteTri(OnTri);

		const bool bHasConstrainedEdges = Connectivity.HasAnyConstrainedEdges();
		TArray<FIndex2i, TInlineAllocator<32>> Border;
		TArray<FIndex2i, TInlineAllocator<2>> SplitConstrainedEdges;
		while (!ToConsider.IsEmpty())
		{
			FIndex2i Edge = ToConsider.Pop(EAllowShrinking::No);
			int32 TriV = Connectivity.GetVertex(Edge);
			if (TriV != FDelaunay2Connectivity::InvalidIndex) // tri still existed (wasn't deleted by earlier traversal)
			{
				// Constrained edges wall off the cavity.
				// A vertex exactly on one splits it instead. The cavity crosses the edge, and the fan restores both halves.
				bool bSplitsConstrainedEdge = false;
				if (bHasConstrainedEdges && Connectivity.IsEdgeConstrained(Edge))
				{
					bSplitsConstrainedEdge = Predicates.Orient(Edge.A, Edge.B, ToInsertV) == 0;
					// A zero Orient means the vertex is between the edge's endpoints.
					// A triangle is never deleted if the vertex is on the line of one of its edges, beyond an end of that edge.
					checkSlow(!bSplitsConstrainedEdge || Predicates.IsCollinearPointOnSegment(Edge.A, Edge.B, ToInsertV));
					if (!bSplitsConstrainedEdge)
					{
						Border.Add(Edge);
						continue;
					}
				}
				FIndex3i ConsiderTri = FIndex3i(Edge.A, Edge.B, TriV);
				bool bInCavity = InTriCircle<RealType>(Predicates, ConsiderTri, ToInsertV);
				if constexpr (!PredicatesType::bInCircleAgreesWithOrient)
				{
					// Keep every border edge of the cavity strictly visible from the new vertex by Orient.
					// Delete the triangle across an edge the vertex is on. Delete any other triangle only if the vertex strictly sees its two far edges.
					if (ConsiderTri.IndexOf(FDelaunay2Connectivity::GhostIndex) == INDEX_NONE)
					{
						bInCavity = Predicates.Orient(Edge.A, Edge.B, ToInsertV) == 0
							|| (bInCavity && Predicates.Orient(Edge.B, TriV, ToInsertV) > 0 && Predicates.Orient(TriV, Edge.A, ToInsertV) > 0);
					}
				}
				if (bInCavity)
				{
					DeleteTri(ConsiderTri);
					if (bSplitsConstrainedEdge)
					{
						SplitConstrainedEdges.Add(Edge);
					}
				}
				else
				{
					Border.Add(Edge);
				}
			}
		}
		
		for (FIndex2i BorderEdge : Border)
		{
			Connectivity.AddTriangle(FIndex3i(BorderEdge.B, BorderEdge.A, ToInsertV));
		}
		for (const FIndex2i& SplitEdge : SplitConstrainedEdges)
		{
			Connectivity.SplitConstrainedEdge(SplitEdge, ToInsertV);
		}

		return Border.Num() > 0 ? FIndex3i(Border[0].B, Border[0].A, ToInsertV) : FIndex3i::Invalid();
	}

	template<typename RealType>
	TArray<TArray<TVector2<RealType>>> GetVoronoiCells(const FDelaunay2Connectivity& Connectivity, TArrayView<const TVector2<RealType>> Vertices, bool bIncludeBoundary, TAxisAlignedBox2<RealType> BoundsClip, RealType ExpandBounds)
	{
		bool bDoClip = !BoundsClip.IsEmpty();
		if (bDoClip)
		{
			BoundsClip.Expand(ExpandBounds);
		}

		TAxisAlignedBox2<RealType> Bounds;

		if (bIncludeBoundary)
		{
			for (const TVector2<RealType>& Vert : Vertices)
			{
				Bounds.Contain(Vert);
			}

			// Note: We're recomputing each circumcenter 4 times (once here, and once per triangle vertex),
			// but they're cheap to compute, so still probably not worth caching
			Connectivity.EnumerateTriangles([&](const FIndex2i& Edge, int32 Vertex)
			{
				Bounds.Contain(VectorUtil::Circumcenter(Vertices[Vertex], Vertices[Edge.A], Vertices[Edge.B]));
				return true;
			}, true);
			Bounds.Expand(FMath::Max((RealType)UE_SMALL_NUMBER, ExpandBounds));
			Bounds.Contain(BoundsClip);
		}

		// Helper finds ray-boundary intersection, and an index indicating which side of the boundary was crossed
		auto GetBoundaryCrossing = [&Vertices, &Bounds](int32 A, int32 B, int32& OutCrossIdx)
		{
			// Cast the ray from the midpoint of a Delaunay edge, in the perpendicular direction
			TVector2<RealType> Mid = (Vertices[A] + Vertices[B]) * .5;
			TVector2<RealType> Edge = (Vertices[B] - Vertices[A]);
			TVector2<RealType> EdgePerp(-Edge.Y, Edge.X);
			RealType T = TMathUtilConstants<RealType>::MaxReal;
			OutCrossIdx = -1;
			if (EdgePerp.X < 0)
			{
				T = (Bounds.Min.X - Mid.X) / EdgePerp.X;
				OutCrossIdx = 0;
			}
			else if (EdgePerp.X > 0)
			{
				T = (Bounds.Max.X - Mid.X) / EdgePerp.X;
				OutCrossIdx = 2;
			}
			if (EdgePerp.Y < 0)
			{
				RealType TCand = (Bounds.Min.Y - Mid.Y) / EdgePerp.Y;
				if (TCand < T)
				{
					T = TCand;
					OutCrossIdx = 1;
				}
			}
			else if (EdgePerp.Y > 0)
			{
				RealType TCand = (Bounds.Max.Y - Mid.Y) / EdgePerp.Y;
				if (TCand < T)
				{
					T = TCand;
					OutCrossIdx = 3;
				}
			}
			// Delaunay triangulation will not include duplicate points in the triangulation, so OutCrossIdx should never stay -1 (corresponds to EdgePerp of 0,0)
			checkSlow(OutCrossIdx != -1);
			return Mid + T * EdgePerp;
		};

		const TVector2<RealType> Corners[4]{Bounds.GetCorner(0), Bounds.GetCorner(1), Bounds.GetCorner(2), Bounds.GetCorner(3)};

		TArray<TArray<TVector2<RealType>>> Cells;
		Cells.SetNum(Vertices.Num());
		ParallelFor(Vertices.Num(), [&](int32 VertIdx)
		{
			TArray<TVector2<RealType>>& Polygon = Cells[VertIdx];
			FIndex2i CacheEdge = Connectivity.GetEdge(VertIdx);
			if (CacheEdge.A == FDelaunay2Connectivity::InvalidIndex)
			{
				return;
			}
			if (!bIncludeBoundary)
			{
				if (Connectivity.HasEdge(FIndex2i(VertIdx, FDelaunay2Connectivity::GhostIndex)))
				{
					return;
				}
			}
			else
			{
				// Make sure that our first triangle is not a ghost triangle, to simplify subsequent processing
				while (CacheEdge.Contains(FDelaunay2Connectivity::GhostIndex))
				{
					int32 NextV = Connectivity.GetVertex(FIndex2i(VertIdx, CacheEdge.B));
					CacheEdge = FIndex2i(CacheEdge.B, NextV);
				}
			}

			FIndex2i WalkEdge = FIndex2i(VertIdx, CacheEdge.A);
			int32 NextVert = CacheEdge.B;
			int32 InitialBoundaryCrossIdx = -1;
			do
			{
				FIndex3i Tri = Connectivity.AsUniqueTriangle(WalkEdge, NextVert);
				if (Tri.A == -1) // passing through a ghost tri
				{
					if (NextVert == -1)
					{
						// Entering the infinite part of the cell: Add where it exits the bounds, and note the side of the bounding box
						TVector2<RealType> CrossPt = GetBoundaryCrossing(VertIdx, WalkEdge.B, InitialBoundaryCrossIdx);
						Polygon.Add(CrossPt);
					}
					else // WalkEdge.B == -1
					{
						// Exiting the infinite part of the cell: Add the corners between the exiting and entering bounding box sides
						// and then add the crossing vertex
						int32 EndBoundaryCrossIdx;
						TVector2<RealType> CrossPt = GetBoundaryCrossing(NextVert, VertIdx, EndBoundaryCrossIdx);
						// Note: both CrossIdx values should always be > -1 but double-check anyway
						if (InitialBoundaryCrossIdx > -1 && EndBoundaryCrossIdx > -1)
						{
							for (int32 BdryIdx = InitialBoundaryCrossIdx; BdryIdx != EndBoundaryCrossIdx; BdryIdx = (BdryIdx + 1) % 4)
							{
								Polygon.Add(Corners[BdryIdx]);
							}
						}
						Polygon.Add(CrossPt);
					}
				}
				else // a regular tri; the cell vertex is at the circumcenter
				{
					TVector2<RealType> CenterPt = VectorUtil::Circumcenter(Vertices[Tri[0]], Vertices[Tri[1]], Vertices[Tri[2]]);
					Polygon.Add(CenterPt);
				}

				WalkEdge = FIndex2i(VertIdx, NextVert);
				NextVert = Connectivity.GetVertex(WalkEdge);
			} while (NextVert != CacheEdge.B);

			if (bDoClip)
			{
				CurveUtil::ClipConvexToBounds<RealType, TVector2<RealType>>(Polygon, BoundsClip.Min, BoundsClip.Max);
			}
		}); // end ParallelFor

		return Cells;
	}


	// Handle special case of voronoi diagram for collinear input, where Delaunay triangulation cannot be computed
	template<typename RealType>
	TArray<TArray<TVector2<RealType>>> GetVoronoiCells_Collinear(TArrayView<const TVector2<RealType>> Vertices, bool bIncludeBoundary, TAxisAlignedBox2<RealType> BoundsClip, RealType ExpandBounds)
	{
		TArray<TArray<TVector2<RealType>>> Result;

		// In a voronoi diagram of collinear input points, all cells will touch the boundary
		if (!bIncludeBoundary)
		{
			return Result;
		}

		if (!ensure(!Vertices.IsEmpty()))
		{
			return Result;
		}

		TVector2<RealType> V0 = Vertices[0];
		int32 FarIdx = INDEX_NONE;
		RealType FarDistSq = (RealType)0;
		for (int32 Idx = 1; Idx < Vertices.Num(); ++Idx)
		{ 
			RealType DSq = TVector2<RealType>::DistSquared(Vertices[Idx], V0);
			if (DSq > FarDistSq)
			{
				FarIdx = Idx;
				FarDistSq = DSq;
			}
		}


		TAxisAlignedBox2<RealType> Bounds;
		for (const TVector2<RealType>& Vert : Vertices)
		{
			Bounds.Contain(Vert);
		}
		Bounds.Expand(FMath::Max((RealType)UE_SMALL_NUMBER, ExpandBounds));
		if (!BoundsClip.IsEmpty())
		{
			BoundsClip.Expand(ExpandBounds);
			Bounds.Contain(BoundsClip);
		}
		else
		{
			BoundsClip = Bounds;
		}

		Result.SetNum(Vertices.Num());

		// All points had zero squared distance from the first point; treat this as a single-point 'diagram' and just generate a single cell of the entire bounds
		if (FarIdx == INDEX_NONE)
		{
			TArray<TVector2<RealType>>& BoundsPoly = Result[0];
			BoundsPoly.Add(Bounds.GetCorner(0));
			BoundsPoly.Add(Bounds.GetCorner(1));
			BoundsPoly.Add(Bounds.GetCorner(2));
			BoundsPoly.Add(Bounds.GetCorner(3));
		}
		else
		{
			// Safe distance that will always move us outside the bounding box from a point inside the bounding box
			RealType ToOutside = Bounds.DiagonalLength();

			TVector2<RealType> Dir = Vertices[FarIdx] - V0;
			Dir.Normalize();
			TVector2<RealType> PerpToOutside = ToOutside * PerpCW(Dir);
			TArray<int32> VertexOrder;
			VertexOrder.SetNumUninitialized(Vertices.Num());
			for (int32 Idx = 0; Idx < Vertices.Num(); ++Idx)
			{
				VertexOrder[Idx] = Idx;
			}
			VertexOrder.Sort([Dir, &Vertices](const int32& A, const int32& B)
			{
				return Vertices[A].Dot(Dir) < Vertices[B].Dot(Dir);
			});
			int32 PrevIdx = INDEX_NONE, NextIdx = INDEX_NONE;
			for (int32 Idx = 0; Idx < VertexOrder.Num(); PrevIdx = Idx, Idx = NextIdx)
			{
				for (NextIdx = Idx + 1; NextIdx < VertexOrder.Num(); ++NextIdx)
				{
					if (Vertices[VertexOrder[Idx]] != Vertices[VertexOrder[NextIdx]])
					{
						break;
					}
				}
				TVector2<RealType> CurV = Vertices[VertexOrder[Idx]];
				TVector2<RealType> PrevMid, NextMid;
				if (PrevIdx != INDEX_NONE)
				{
					PrevMid = (Vertices[VertexOrder[PrevIdx]] + CurV) * (RealType).5;
				}
				else
				{
					PrevMid = CurV - Dir * ToOutside;
				}
				if (NextIdx < VertexOrder.Num())
				{
					NextMid = (Vertices[VertexOrder[NextIdx]] + CurV) * (RealType).5;
				}
				else
				{
					NextMid = CurV + Dir * ToOutside;
				}

				TArray<TVector2<RealType>>& Polygon = Result[VertexOrder[Idx]];
				Polygon.Add(PrevMid - PerpToOutside);
				Polygon.Add(PrevMid + PerpToOutside);
				Polygon.Add(NextMid + PerpToOutside);
				Polygon.Add(NextMid - PerpToOutside);
				CurveUtil::ClipConvexToBounds<RealType, TVector2<RealType>>(Polygon, BoundsClip.Min, BoundsClip.Max);
			}
		}

		return Result;
	}

	template<typename RealType>
	bool IsDelaunay(FDelaunay2Connectivity& Connectivity, TArrayView<const TVector2<RealType>> Vertices, TArrayView<const FIndex2i> SkipEdgesIn)
	{
		TSet<FIndex2i> SkipSet;
		SkipSet.Reserve(SkipEdgesIn.Num());
		for (FIndex2i Edge : SkipEdgesIn)
		{
			if (Connectivity.MatchesEdgesToDuplicates())
			{
				Connectivity.FixDuplicatesOnEdge(Edge);
			}
			SkipSet.Add(FDelaunay2Connectivity::AsUnorientedEdge(Edge));
		}

		bool bFoundNonDelaunay = false;
		Connectivity.EnumerateOrientedEdges([&Connectivity, &Vertices, &SkipSet, &bFoundNonDelaunay](const FIndex2i& Edge, int32 Vert) -> bool
		{
			if (SkipSet.Num() && SkipSet.Contains(FDelaunay2Connectivity::AsUnorientedEdge(Edge)))
			{
				return true;
			}
			if (Connectivity.IsGhost(Edge, Vert))
			{
				return true;
			}
			const FIndex2i Pair(Edge.B, Edge.A);
			if (Pair.Contains(Connectivity.GhostIndex))
			{
				return true;
			}
			const int32 PairV = Connectivity.GetVertex(Pair);
			if (PairV < 0) // skip if ghost or missing
			{
				return true;
			}
			const RealType InCircleRes = ExactPredicates::InCircle2<RealType>(Vertices[Edge.A], Vertices[Edge.B], Vertices[Vert], Vertices[PairV]);
			if (InCircleRes > 0)
			{
				bFoundNonDelaunay = true;
				return false;
			}
			return true;
		});
		return !bFoundNonDelaunay;
	}

	// StartWalk must be a valid Connectivity.GetEdge(EdgeToConnect.A). EdgeToConnect must not be an edge of the mesh yet.
	template<typename RealType, typename PredicatesType>
	bool GetFirstCrossingEdge(FDelaunay2Connectivity& Connectivity, const PredicatesType& Predicates, const FIndex2i& EdgeToConnect, const FIndex2i& StartWalk, FIndex2i& CrossingEdgeOut)
	{

		auto IsCrossingEdgeOnA = [&EdgeToConnect, &Predicates](const FIndex2i& Edge, RealType OrientA, RealType& OrientBOut) -> bool
		{
			if (Edge.B >= 0)
			{
				OrientBOut = Predicates.Orient(EdgeToConnect.A, EdgeToConnect.B, Edge.B);
			}

			if (FDelaunay2Connectivity::IsGhost(Edge))
			{
				return false;
			}
			int32 SignA = (int32)FMath::Sign(OrientA);
			if (SignA >= 0)
			{
				return false;
			}
			int32 SignB = (int32)FMath::Sign(OrientBOut);
			// A properly oriented edge crossing the AB segment, on a tri that includes A, must go from the negative side to the positive side of AB
			// (positive to negative would be behind the AB edge, and a zero would either be behind or would prevent the edge from being inserted)
			return SignB == 1;
		};

		FIndex2i WalkEdge = StartWalk;
		RealType OrientA = 0;
		if (WalkEdge.A != FDelaunay2Connectivity::GhostIndex)
		{
			OrientA = Predicates.Orient(EdgeToConnect.A, EdgeToConnect.B, WalkEdge.A);
		}
		RealType OrientB; // computed by the crossing edge test
		bool bIsCrossing = IsCrossingEdgeOnA(WalkEdge, OrientA, OrientB);
		int32 EdgesWalked = 0;
		while (!bIsCrossing)
		{
			checkSlow(EdgesWalked++ < Connectivity.NumHalfEdges());
			int32 NextVertex = Connectivity.GetVertex(FIndex2i(EdgeToConnect.A, WalkEdge.B));
			check(NextVertex != Connectivity.InvalidIndex); // should not be a hole in the mesh at this stage!  if there were, need to stop this loop and then walk the opposite direction
			WalkEdge = FIndex2i(WalkEdge.B, NextVertex);
			if (WalkEdge == StartWalk) // full cycle with no crossing found, cannot insert the edge (this can happen if the edge is blocked by an exactly-on-edge vertex)
			{
				return false;
			}
			OrientA = OrientB;
			bIsCrossing = IsCrossingEdgeOnA(WalkEdge, OrientA, OrientB);
		}
		CrossingEdgeOut = WalkEdge;
		return true;
	}

	// ScanConstraintPath without the check that EdgeToConnect.B is in the mesh.
	// If B is in range but not in the mesh, returns SplitAtVertices, BlockedByEdge or Failed.
	template<typename RealType, typename PredicatesType>
	FDelaunay2::FConstrainEdgeResult WalkConstraintPath(FDelaunay2Connectivity& Connectivity, const PredicatesType& Predicates, const FIndex2i& EdgeToConnect,
		TArray<FIndex3i>& TrianglesToDeleteOut, TArray<int32>& CavityLOut, TArray<int32>& CavityROut, int32& PathEndOut)
	{
		FDelaunay2::FConstrainEdgeResult Scan;
		TrianglesToDeleteOut.Reset();
		CavityLOut.Reset();
		CavityROut.Reset();
		PathEndOut = EdgeToConnect.B;
		if (EdgeToConnect.A == EdgeToConnect.B)
		{
			Scan.Result = FDelaunay2::EConstrainEdgeResult::Degenerate;
			return Scan;
		}
		// A negative index would match a ghost edge in HasEdge. B's position is read without checking that B is in the mesh.
		const bool bValidA = Predicates.Vertices.IsValidIndex(EdgeToConnect.A);
		if (!bValidA || !Predicates.Vertices.IsValidIndex(EdgeToConnect.B))
		{
			Scan.Result = FDelaunay2::EConstrainEdgeResult::MissingEndpoint;
			Scan.BlockingElement.A = bValidA ? EdgeToConnect.B : EdgeToConnect.A;
			return Scan;
		}
		if (Connectivity.HasEdge(EdgeToConnect))
		{
			Scan.Result = FDelaunay2::EConstrainEdgeResult::Inserted;
			return Scan;
		}
		FIndex2i StartWalk = Connectivity.GetEdge(EdgeToConnect.A);
		if (StartWalk.A == FDelaunay2Connectivity::InvalidIndex)
		{
			Scan.Result = FDelaunay2::EConstrainEdgeResult::MissingEndpoint;
			Scan.BlockingElement.A = EdgeToConnect.A;
			return Scan;
		}


		FIndex2i FirstCross;
		if (!GetFirstCrossingEdge<RealType>(Connectivity, Predicates, EdgeToConnect, StartWalk, FirstCross))
		{
			// No crossing on a full cycle around A means a vertex adjacent to A lies exactly on the segment
			FIndex2i WalkEdge = StartWalk;
			int32 RingStepsTaken = 0;
			do
			{
				if (!ensure(RingStepsTaken++ <= Connectivity.NumHalfEdges()))
				{
					return Scan;
				}
				int32 RingVertex = WalkEdge.A;
				if (RingVertex >= 0 && RingVertex != EdgeToConnect.B
					&& Predicates.Orient(EdgeToConnect.A, EdgeToConnect.B, RingVertex) == 0
					&& Predicates.IsCollinearPointOnSegment(EdgeToConnect.A, EdgeToConnect.B, RingVertex))
				{
					Scan.Result = FDelaunay2::EConstrainEdgeResult::SplitAtVertices;
					PathEndOut = RingVertex;
					return Scan;
				}
				int32 NextVertex = Connectivity.GetVertex(FIndex2i(EdgeToConnect.A, WalkEdge.B));
				WalkEdge = FIndex2i(WalkEdge.B, NextVertex);
			} while (WalkEdge != StartWalk);
			return Scan;
		}

		if (Connectivity.IsEdgeConstrained(FirstCross))
		{
			Scan.Result = FDelaunay2::EConstrainEdgeResult::BlockedByEdge;
			Scan.BlockingElement = FDelaunay2Connectivity::AsUnorientedEdge(FirstCross);
			return Scan;
		}

		TrianglesToDeleteOut.Add(FIndex3i(EdgeToConnect.A, FirstCross.A, FirstCross.B));
		CavityROut.Add(EdgeToConnect.A);
		CavityLOut.Add(EdgeToConnect.A);
		CavityROut.Add(FirstCross.A);
		CavityLOut.Add(FirstCross.B);

		FIndex2i WalkCross(FirstCross.B, FirstCross.A);
		int32 StepsTaken = 0;
		while (true)
		{
			if (!ensure(StepsTaken++ <= Connectivity.NumHalfEdges()))
			{
				return Scan;
			}
			int32 NextV = Connectivity.GetVertex(WalkCross);
			if (NextV == EdgeToConnect.B)
			{
				TrianglesToDeleteOut.Add(FIndex3i(WalkCross.A, WalkCross.B, NextV));
				CavityROut.Add(EdgeToConnect.B);
				CavityLOut.Add(EdgeToConnect.B);
				Scan.Result = FDelaunay2::EConstrainEdgeResult::Inserted;
				return Scan;
			}
			if (NextV < 0) // walked off the triangulation
			{
				return Scan;
			}
			const RealType OrientNextV = Predicates.Orient(EdgeToConnect.A, EdgeToConnect.B, NextV);
			if (OrientNextV == 0)
			{
				TrianglesToDeleteOut.Add(FIndex3i(WalkCross.A, WalkCross.B, NextV));
				CavityROut.Add(NextV);
				CavityLOut.Add(NextV);
				Scan.Result = FDelaunay2::EConstrainEdgeResult::SplitAtVertices;
				PathEndOut = NextV;
				return Scan;
			}
			FIndex2i NextCross;
			if (OrientNextV < 0)
			{
				NextCross = FIndex2i(WalkCross.A, NextV);
				CavityROut.Add(NextV);
			}
			else
			{
				NextCross = FIndex2i(NextV, WalkCross.B);
				CavityLOut.Add(NextV);
			}
			if (Connectivity.IsEdgeConstrained(NextCross))
			{
				Scan.Result = FDelaunay2::EConstrainEdgeResult::BlockedByEdge;
				Scan.BlockingElement = FDelaunay2Connectivity::AsUnorientedEdge(NextCross);
				return Scan;
			}
			TrianglesToDeleteOut.Add(FIndex3i(WalkCross.A, WalkCross.B, NextV));
			WalkCross = NextCross;
		}
	}

	// Walks the path EdgeToConnect would be dug along and reports what blocks insertion. Doesn't mutate the mesh.
	// PathEndOut is EdgeToConnect.B, or the first vertex exactly on the segment, for result SplitAtVertices.
	// For Inserted and SplitAtVertices, records the path from A to PathEndOut for digging without re-evaluating predicates.
	// TrianglesToDeleteOut gets the crossed triangles, and CavityLOut/CavityROut the cavity boundary on each side, ordered from A to PathEndOut.
	// All three are empty if edge A-PathEndOut already exists.
	template<typename RealType, typename PredicatesType>
	FDelaunay2::FConstrainEdgeResult ScanConstraintPath(FDelaunay2Connectivity& Connectivity, const PredicatesType& Predicates, const FIndex2i& EdgeToConnect,
		TArray<FIndex3i>& TrianglesToDeleteOut, TArray<int32>& CavityLOut, TArray<int32>& CavityROut, int32& PathEndOut)
	{
		FDelaunay2::FConstrainEdgeResult Scan = WalkConstraintPath<RealType>(Connectivity, Predicates, EdgeToConnect, TrianglesToDeleteOut, CavityLOut, CavityROut, PathEndOut);
		// A walk that reaches B proves B is in the mesh.
		const bool bMayHaveMissedB = Scan.Result == FDelaunay2::EConstrainEdgeResult::SplitAtVertices
			|| Scan.Result == FDelaunay2::EConstrainEdgeResult::BlockedByEdge
			|| Scan.Result == FDelaunay2::EConstrainEdgeResult::Failed;
		if (bMayHaveMissedB && Connectivity.GetEdge(EdgeToConnect.B).A == FDelaunay2Connectivity::InvalidIndex)
		{
			TrianglesToDeleteOut.Reset();
			CavityLOut.Reset();
			CavityROut.Reset();
			PathEndOut = EdgeToConnect.B;
			Scan = FDelaunay2::FConstrainEdgeResult();
			Scan.Result = FDelaunay2::EConstrainEdgeResult::MissingEndpoint;
			Scan.BlockingElement.A = EdgeToConnect.B;
			return Scan;
		}
		// With B in the mesh, the walk fails only on inconsistent connectivity
		ensure(Scan.Result != FDelaunay2::EConstrainEdgeResult::Failed);
		return Scan;
	}

	// Note: previously this implemented the cavity CDT algorithm from "Delaunay Mesh Generation" page 76, 77, but that algorithm appears incorrect; see
	//  "Fast Segment Insertion and Incremental Construction of Constrained Delaunay Triangulations" by Shewchuk and Brown, for a more complicated,
	//  corrected version of that algorithm.
	// For now FillCavity implements a simpler algorithm from Anglada (1997), which the Shewchuk and Brown paper reports as faster in practice for cavities less
	// than ~30-85 vertices, which should be the vast majority of cases.  They suggest implementing both algorithms and switching based on the input size;
	// so that is something to consider if FillCavity becomes a bottleneck in the future.
	template<typename RealType, typename PredicatesType>
	void FillCavity(FRandomStream& Random, FDelaunay2Connectivity& Connectivity, const PredicatesType& Predicates, const FIndex2i& Edge, const TArray<int32>& Cavity)
	{
		check(Cavity.Num() > 2 && Edge.B == Cavity[0] && Edge.A == Cavity.Last());
		int32 CavityNum = Cavity.Num();


		TArray<FIndex2i> Ranges;
		Ranges.Reserve(Cavity.Num() - 2);
		Ranges.Emplace(0, Cavity.Num() - 1);
		while (!Ranges.IsEmpty())
		{

			FIndex2i Range = Ranges.Pop(EAllowShrinking::No);
			int32 Mid = Range.A + 1;
			if (Range.A + 2 == Range.B)
			{
				Connectivity.AddTriangle(FIndex3i(Cavity[Range.A], Cavity[Mid], Cavity[Range.B]));
				continue;
			}
			for (int32 Cand = Mid + 1; Cand < Range.B; Cand++)
			{
				if (0 < Predicates.InCircle(Cavity[Range.A], Cavity[Mid], Cavity[Range.B], Cavity[Cand]))
				{
					Mid = Cand;
				}
			}
			if constexpr (!PredicatesType::bInCircleAgreesWithOrient)
			{
				// Move Mid to each vertex of the range that is inside triangle (A, Mid, B), or on its edge A-Mid or Mid-B.
				// Each move shrinks the triangle. Vertices already passed stay outside of it.
				// Every vertex of the range is on the triangle's side of edge A-B.
				const int32 A = Cavity[Range.A], B = Cavity[Range.B];
				for (int32 Other = Range.A + 1; Other < Range.B; Other++)
				{
					const int32 C = Cavity[Mid], P = Cavity[Other];
					if (P == A || P == B || P == C)
					{
						continue;
					}
					if (Predicates.Orient(A, C, P) >= 0 && Predicates.Orient(C, B, P) >= 0)
					{
						Mid = Other;
					}
				}
			}
			Connectivity.AddTriangle(FIndex3i(Cavity[Range.A], Cavity[Mid], Cavity[Range.B]));
			if (Mid - Range.A > 1)
			{
				Ranges.Emplace(Range.A, Mid);
			}
			if (Range.B - Mid > 1)
			{
				Ranges.Emplace(Mid, Range.B);
			}
		}
	}

	template<typename RealType, typename PredicatesType>
	bool ConstrainEdges(FRandomStream& Random, FDelaunay2Connectivity& Connectivity,
		const PredicatesType& Predicates, TArrayView<const FIndex2i> Edges,
		TArray<FDelaunay2::FConstrainEdgeResult>* EdgeResultsOut)
	{
		if (EdgeResultsOut)
		{
			EdgeResultsOut->Reset();
			EdgeResultsOut->SetNum(Edges.Num());
		}

		bool bAllInserted = true;
		Connectivity.ReserveInitialConstrainedEdges(Edges.Num());

		TArray<FIndex3i> TrianglesToDelete;
		TArray<int32> CavityVerts[2];

		// Randomized to avoid worst-case cavity sizes on structured input, e.g. stacked near-parallel constraints. Deterministic per RandomStream.
		// Conflict winners follow this order. Constrain in separate calls to control which constraint wins.
		TArray<int32> EdgeOrder;
		EdgeOrder.Reserve(Edges.Num());
		for (int32 InputIdx = 0; InputIdx < Edges.Num(); InputIdx++)
		{
			EdgeOrder.Add(InputIdx);
		}
		Algo::RandomShuffle(EdgeOrder, Random);

		for (int32 OrderIdx = 0; OrderIdx < Edges.Num(); OrderIdx++)
		{
			int32 EdgeIdx = EdgeOrder[OrderIdx];
			FIndex2i Edge = Edges[EdgeIdx];
			Connectivity.FixDuplicatesOnEdge(Edge);
			int32 DroppedEndpoint = INDEX_NONE;
			if (!Connectivity.MatchesEdgesToDuplicates())
			{
				if (Edge.A != Edges[EdgeIdx].A)
				{
					DroppedEndpoint = Edges[EdgeIdx].A;
				}
				else if (Edge.B != Edges[EdgeIdx].B)
				{
					DroppedEndpoint = Edges[EdgeIdx].B;
				}
			}

			// Insert the edge piece by piece, splitting it at each vertex exactly on it
			FDelaunay2::FConstrainEdgeResult EdgeResult;
			bool bSplit = false;
			int32 PieceStart = Edge.A;
			while (true)
			{
				int32 PieceEnd;
				EdgeResult = ScanConstraintPath<RealType>(Connectivity, Predicates, FIndex2i(PieceStart, Edge.B), TrianglesToDelete, CavityVerts[0], CavityVerts[1], PieceEnd);
				if (EdgeResult.Result != FDelaunay2::EConstrainEdgeResult::Inserted && EdgeResult.Result != FDelaunay2::EConstrainEdgeResult::SplitAtVertices)
				{
					break;
				}
				FIndex2i Piece(PieceStart, PieceEnd);
				if (!TrianglesToDelete.IsEmpty())
				{
					// dig the recorded cavity and re-triangulate its two sides against the piece
					for (const FIndex3i& Tri : TrianglesToDelete)
					{
						Connectivity.DeleteTriangle(Tri);
					}
					FIndex2i RevPiece(Piece.B, Piece.A);
					Algo::Reverse(CavityVerts[0]);
					FillCavity<RealType>(Random, Connectivity, Predicates, Piece, CavityVerts[0]);
					FillCavity<RealType>(Random, Connectivity, Predicates, RevPiece, CavityVerts[1]);
				}
				Connectivity.AddConstrainedEdge(Piece);
				if (PieceEnd == Edge.B)
				{
					break;
				}
				Connectivity.AddSplitConstraint(FIndex2i(PieceStart, Edge.B), PieceEnd);
				bSplit = true;
				PieceStart = PieceEnd;
			}
			if (bSplit && EdgeResult.Result == FDelaunay2::EConstrainEdgeResult::Inserted)
			{
				EdgeResult.Result = FDelaunay2::EConstrainEdgeResult::SplitAtVertices;
			}
			if (DroppedEndpoint != INDEX_NONE && (EdgeResult.Result == FDelaunay2::EConstrainEdgeResult::Inserted || EdgeResult.Result == FDelaunay2::EConstrainEdgeResult::SplitAtVertices))
			{
				EdgeResult.Result = FDelaunay2::EConstrainEdgeResult::InsertedToDuplicate;
				EdgeResult.BlockingElement.A = DroppedEndpoint;
			}
			// Edge between two coincident vertices
			const bool bJoinsMatchedDuplicate = EdgeResult.Result == FDelaunay2::EConstrainEdgeResult::Degenerate
				&& Edges[EdgeIdx].A != Edges[EdgeIdx].B && Connectivity.MatchesEdgesToDuplicates();
			bAllInserted = bAllInserted && (EdgeResult.Result == FDelaunay2::EConstrainEdgeResult::Inserted
				|| EdgeResult.Result == FDelaunay2::EConstrainEdgeResult::SplitAtVertices
				|| bJoinsMatchedDuplicate);
			if (EdgeResultsOut)
			{
				(*EdgeResultsOut)[EdgeIdx] = EdgeResult;
			}
		}

		return bAllInserted;
	}
	
	template<typename RealType, typename PredicatesType>
	void Update(FRandomStream& Random, FDelaunay2Connectivity& Connectivity,
		const PredicatesType& Predicates, TArray<int32> VertexOrder, FIndex3i StartSearchTri, bool bAssumeDelaunay, int32 NumOldVertices, int32 NumJumpSamples)
	{
		const TArrayView<const TVector2<RealType>> Vertices = Predicates.Vertices;
		Connectivity.SetMinNumVertices(Vertices.Num());
		FIndex3i SearchTri = StartSearchTri;
		// Don't draw jump samples from Random. Its sequence determines later ConstrainEdges results.
		FRandomStream JumpSamples(NumOldVertices);
		for (int32 OrderIdx = 0; OrderIdx < VertexOrder.Num(); OrderIdx++)
		{
			int32 Vertex = VertexOrder[OrderIdx];
			if (NumJumpSamples > 0)
			{
				// Start the walk at the closest of a few sampled old vertices, if one is closer than a vertex of SearchTri
				const int32 LastVertex = SearchTri.A >= 0 ? SearchTri.A : SearchTri.B;
				RealType BestDistSq = TVector2<RealType>::DistSquared(Vertices[LastVertex], Vertices[Vertex]);
				int32 BestVertex = INDEX_NONE;
				for (int32 Sample = 0; Sample < NumJumpSamples; ++Sample)
				{
					const int32 SampleVertex = JumpSamples.RandHelper(NumOldVertices);
					const RealType DistSq = TVector2<RealType>::DistSquared(Vertices[SampleVertex], Vertices[Vertex]);
					if (DistSq < BestDistSq)
					{
						BestDistSq = DistSq;
						BestVertex = SampleVertex;
					}
				}
				if (BestVertex != INDEX_NONE)
				{
					// A dropped duplicate has no triangles
					BestVertex = Connectivity.RemapIfDuplicate(BestVertex);
					const FIndex2i Edge = Connectivity.GetEdge(BestVertex);
					if (Edge.A != FDelaunay2Connectivity::InvalidIndex)
					{
						SearchTri = FIndex3i(BestVertex, Edge.A, Edge.B);
					}
				}
			}
			int32 DuplicateOf = -1;
			FIndex3i ContainingTri = WalkToContainingTri<RealType>(Random, Connectivity, Predicates, SearchTri, Vertex, bAssumeDelaunay, DuplicateOf);
			if (DuplicateOf >= 0)
			{
				Connectivity.SetHasDuplicates();
				Connectivity.MarkDuplicateVertex(DuplicateOf, Vertex);
				continue;
			}
			if (ContainingTri[0] == FDelaunay2Connectivity::InvalidIndex)
			{
				continue;
			}
			SearchTri = Insert<RealType>(Connectivity, Predicates, ContainingTri, Vertex);
			checkSlow(SearchTri.A != FDelaunay2Connectivity::InvalidIndex);
		}
	}

	// @return whether a triangulation was computed. bAllEdgesInsertedOut reports whether every constraint edge was inserted.
	template<typename RealType, typename PredicatesType>
	bool Triangulate(FRandomStream& Random, FDelaunay2Connectivity& Connectivity,
		const PredicatesType& Predicates, TArrayView<const FIndex2i> Edges, FDelaunay2::EResult& OutResult,
		TArray<FDelaunay2::FConstrainEdgeResult>* EdgeResultsOut, bool& bAllEdgesInsertedOut)
	{
		const TArrayView<const TVector2<RealType>> Vertices = Predicates.Vertices;
		OutResult = FDelaunay2::EResult::Unknown;
		bAllEdgesInsertedOut = Edges.IsEmpty();
		// The result depends only on the inputs and the stream's seed, not on earlier calls on the same object
		Random.Reset();
		if (EdgeResultsOut)
		{
			EdgeResultsOut->Reset();
		}

		Connectivity.Empty(Vertices.Num());

		if (Vertices.Num() < 3)
		{
			OutResult = Vertices.IsEmpty() ? FDelaunay2::EResult::EmptyInput : FDelaunay2::EResult::Collinear;
			return false;
		}

		FBRIOPoints InsertOrder;
		InsertOrder.Compute(Vertices);
		TArray<int32>& Order = InsertOrder.Order;

		int32 BootstrapIndices[3]{ Order.Num() - 1, -1, -1 };
		RealType BootstrapOrient = 0;
		for (int32 SecondIdx = Order.Num() - 2; SecondIdx >= 0; SecondIdx--)
		{
			if (!Predicates.IsSamePoint(Order[BootstrapIndices[0]], Order[SecondIdx]))
			{
				BootstrapIndices[1] = SecondIdx;
				break;
			}
		}
		if (BootstrapIndices[1] == -1) // all points were identical; nothing to triagulate
		{
			OutResult = FDelaunay2::EResult::Collinear;
			return false;
		}

		for (int32 ThirdIdx = BootstrapIndices[1] - 1; ThirdIdx >= 0; ThirdIdx--)
		{
			const RealType Orient = Predicates.Orient(Order[BootstrapIndices[0]], Order[BootstrapIndices[1]], Order[ThirdIdx]);
			if (Orient != 0)
			{
				BootstrapIndices[2] = ThirdIdx;
				BootstrapOrient = Orient;
				break;
			}
		}
		if (BootstrapIndices[2] == -1) // all points were colinear; nothing to triangulate
		{
			OutResult = FDelaunay2::EResult::Collinear;
			return false;
		}

		// Make the first triangle from the bootstrap points and remove the bootstrap points from the insertion ordering
		FIndex3i FirstTri(Order[BootstrapIndices[0]], Order[BootstrapIndices[1]], Order[BootstrapIndices[2]]);
		if (BootstrapOrient < 0)
		{
			Swap(FirstTri.B, FirstTri.C);
		}
		Connectivity.InitWithGhosts(FirstTri);
		Order.RemoveAt(BootstrapIndices[0]);
		Order.RemoveAt(BootstrapIndices[1]);
		Order.RemoveAt(BootstrapIndices[2]);

		// initial construction, before constraint edges, so safe to assume Delaunay if InCircle agrees with Orient
		constexpr bool bAssumeDelaunay = PredicatesType::bInCircleAgreesWithOrient;
		Update<RealType>(Random, Connectivity, Predicates, Order, FirstTri, bAssumeDelaunay, 0, 0);

		bAllEdgesInsertedOut = ConstrainEdges<RealType>(Random, Connectivity, Predicates, Edges, EdgeResultsOut);
		OutResult = FDelaunay2::EResult::Success;
		return true;
	}
} // namespace DelaunayInternal

bool FDelaunay2::Triangulate(TArrayView<const FVector2d> Vertices, TArrayView<const FIndex2i> Edges, TArray<FConstrainEdgeResult>* EdgeResultsOut)
{
	Connectivity = MakePimpl<FDelaunay2Connectivity>(bAutomaticallyFixEdgesToDuplicateVertices);

	bIsConstrained = Edges.Num() > 0;

	bool bAllEdgesInserted = true;
	const bool bTriangulated = IndexPredicates
		? DelaunayInternal::Triangulate<double>(RandomStream, *Connectivity, DelaunayInternal::TIndexPredicateCalls<double>{ Vertices, *IndexPredicates }, Edges, Result, EdgeResultsOut, bAllEdgesInserted)
		: DelaunayInternal::Triangulate<double>(RandomStream, *Connectivity, DelaunayInternal::TCoordinatePredicates<double>{ Vertices }, Edges, Result, EdgeResultsOut, bAllEdgesInserted);
	return bTriangulated && ValidateEdgesResult(bAllEdgesInserted);
}

bool FDelaunay2::Triangulate(TArrayView<const FVector2f> Vertices, TArrayView<const FIndex2i> Edges, TArray<FConstrainEdgeResult>* EdgeResultsOut)
{
	Connectivity = MakePimpl<FDelaunay2Connectivity>(bAutomaticallyFixEdgesToDuplicateVertices);

	bIsConstrained = Edges.Num() > 0;

	bool bAllEdgesInserted = true;
	const bool bTriangulated = IndexPredicates
		? DelaunayInternal::Triangulate<float>(RandomStream, *Connectivity, DelaunayInternal::TIndexPredicateCalls<float>{ Vertices, *IndexPredicates }, Edges, Result, EdgeResultsOut, bAllEdgesInserted)
		: DelaunayInternal::Triangulate<float>(RandomStream, *Connectivity, DelaunayInternal::TCoordinatePredicates<float>{ Vertices }, Edges, Result, EdgeResultsOut, bAllEdgesInserted);
	return bTriangulated && ValidateEdgesResult(bAllEdgesInserted);
}

bool FDelaunay2::ConstrainEdges(TArrayView<const FVector2d> Vertices, TArrayView<const FIndex2i> Edges, TArray<FConstrainEdgeResult>* EdgeResultsOut)
{
	bIsConstrained = bIsConstrained || Edges.Num() > 0;
	// Connectivity reads bAutomaticallyFixEdgesToDuplicateVertices only at Triangulate. Turning it on afterward is not supported.
	checkSlow(!bAutomaticallyFixEdgesToDuplicateVertices || Connectivity->MatchesEdgesToDuplicates());

	const bool bAllEdgesInserted = IndexPredicates
		? DelaunayInternal::ConstrainEdges<double>(RandomStream, *Connectivity, DelaunayInternal::TIndexPredicateCalls<double>{ Vertices, *IndexPredicates }, Edges, EdgeResultsOut)
		: DelaunayInternal::ConstrainEdges<double>(RandomStream, *Connectivity, DelaunayInternal::TCoordinatePredicates<double>{ Vertices }, Edges, EdgeResultsOut);
	return ValidateEdgesResult(bAllEdgesInserted);
}

bool FDelaunay2::ConstrainEdges(TArrayView<const FVector2f> Vertices, TArrayView<const FIndex2i> Edges, TArray<FConstrainEdgeResult>* EdgeResultsOut)
{
	bIsConstrained = bIsConstrained || Edges.Num() > 0;
	// Connectivity reads bAutomaticallyFixEdgesToDuplicateVertices only at Triangulate. Turning it on afterward is not supported.
	checkSlow(!bAutomaticallyFixEdgesToDuplicateVertices || Connectivity->MatchesEdgesToDuplicates());

	const bool bAllEdgesInserted = IndexPredicates
		? DelaunayInternal::ConstrainEdges<float>(RandomStream, *Connectivity, DelaunayInternal::TIndexPredicateCalls<float>{ Vertices, *IndexPredicates }, Edges, EdgeResultsOut)
		: DelaunayInternal::ConstrainEdges<float>(RandomStream, *Connectivity, DelaunayInternal::TCoordinatePredicates<float>{ Vertices }, Edges, EdgeResultsOut);
	return ValidateEdgesResult(bAllEdgesInserted);
}

bool FDelaunay2::Update(TArrayView<const TVector2<double>> Vertices, int32 FirstNewIdx)
{
	// Check if a triangulation already exists
	if (Connectivity->NumTriangles() == 0)
	{
		return false;
	}

	// Construct BRIO for new vertices
	FBRIOPoints InsertOrder;
	InsertOrder.Compute(Vertices.RightChop(FirstNewIdx));
	TArray<int32>& Order = InsertOrder.Order;
	for (int32& VertexIndex : Order)
	{
		VertexIndex += FirstNewIdx;
	}

	// Get any existing triangle as a bootstrap one
	FIndex3i SearchTri;
	Connectivity->EnumerateTriangles([&SearchTri](const FIndex2i& Edge, int32 Vertex) -> bool
	{
		SearchTri.A = Vertex;
		SearchTri.B = Edge.A;
		SearchTri.C = Edge.B;
		return false;
	});

	bool bAssumeDelaunay = !bIsConstrained; // this may have previously constrained edges in the original triangulation so we cannot assume Delaunay
	// Jump only for a batch that is small next to the mesh. A larger batch is dense enough to walk from one new vertex to the next.
	// The sample count grows with the cube root of the mesh size, as in jump-and-walk point location (Mucke, Saias and Zhu 1996).
	const int32 NumNewVertices = Vertices.Num() - FirstNewIdx;
	const int32 NumJumpSamples = (int64)NumNewVertices * 64 <= FirstNewIdx ? FMath::RoundToInt32(2.0 * FMath::Pow((double)FirstNewIdx, 1.0 / 3.0)) : 0;
	if (IndexPredicates)
	{
		DelaunayInternal::Update<double>(RandomStream, *Connectivity, DelaunayInternal::TIndexPredicateCalls<double>{ Vertices, *IndexPredicates }, Order, SearchTri, false, FirstNewIdx, NumJumpSamples);
	}
	else
	{
		DelaunayInternal::Update<double>(RandomStream, *Connectivity, DelaunayInternal::TCoordinatePredicates<double>{ Vertices }, Order, SearchTri, bAssumeDelaunay, FirstNewIdx, NumJumpSamples);
	}
	return true;
}

TArray<FIndex3i> FDelaunay2::GetTriangles() const
{
	if (Connectivity.IsValid())
	{
		return Connectivity->GetTriangles();
	}
	return TArray<FIndex3i>();
}

void FDelaunay2::GetTrianglesAndAdjacency(TArray<FIndex3i>& Triangles, TArray<FIndex3i>& Adjacency) const
{
	if (Connectivity.IsValid())
	{
		Connectivity->GetTrianglesAndAdjacency(Triangles, Adjacency);
	}
}

bool FDelaunay2::GetFilledTriangles(TArray<FIndex3i>& TrianglesOut, TArrayView<const FIndex2i> Edges, EFillMode FillMode) const
{
	if (!ensure(Connectivity.IsValid()))
	{
		return false;
	}
	return Connectivity->GetFilledTriangles(TrianglesOut, Edges, FillMode);
}

bool FDelaunay2::GetFilledTriangles(TArray<FIndex3i>& TrianglesOut, TArrayView<const FIndex2i> BoundaryEdges, TArrayView<const FIndex2i> HoleEdges) const
{
	if (!ensure(Connectivity.IsValid()))
	{
		return false;
	}
	return Connectivity->GetFilledTriangles(TrianglesOut, BoundaryEdges, HoleEdges);
}

bool FDelaunay2::GetFilledTrianglesGeneralizedWinding(TArray<FIndex3i>& TrianglesOut, TArrayView<const TVector2<double>> Vertices, TArrayView<const FIndex2i> Edges, EFillMode FillMode) const
{
	if (!ensure(Connectivity.IsValid()))
	{
		return false;
	}
	return Connectivity->GetFilledTrianglesGeneralizedWinding<double>(TrianglesOut, Vertices, Edges, FillMode);
}

bool FDelaunay2::GetFilledTrianglesGeneralizedWinding(TArray<FIndex3i>& TrianglesOut, TArrayView<const TVector2<float>> Vertices, TArrayView<const FIndex2i> Edges, EFillMode FillMode) const
{
	if (!ensure(Connectivity.IsValid()))
	{
		return false;
	}
	return Connectivity->GetFilledTrianglesGeneralizedWinding<float>(TrianglesOut, Vertices, Edges, FillMode);
}

bool FDelaunay2::IsDelaunay(TArrayView<const FVector2f> Vertices, TArrayView<const FIndex2i> SkipEdges) const
{
	if (ensure(Connectivity.IsValid()))
	{
		return DelaunayInternal::IsDelaunay<float>(*Connectivity, Vertices, SkipEdges);
	}
	return false; // if no triangulation was performed, function should be been called
}

bool FDelaunay2::IsDelaunay(TArrayView<const FVector2d> Vertices, TArrayView<const FIndex2i> SkipEdges) const
{
	if (ensure(Connectivity.IsValid()))
	{
		return DelaunayInternal::IsDelaunay<double>(*Connectivity, Vertices, SkipEdges);
	}
	return false; // if no triangulation was performed, function should not be called
}


TArray<TArray<FVector2d>> FDelaunay2::GetVoronoiCells(TArrayView<const FVector2d> Vertices, bool bIncludeBoundary, FAxisAlignedBox2d Bounds, double ExpandBounds) const
{
	if (Result == FDelaunay2::EResult::Collinear)
	{
		return DelaunayInternal::GetVoronoiCells_Collinear<double>(Vertices, bIncludeBoundary, Bounds, ExpandBounds);
	}
	else if (ensureMsgf(Connectivity.IsValid() && !bIsConstrained, TEXT("Voronoi diagram computation requires an unconstrained Delaunay triangulation to be already computed")))
	{
		return DelaunayInternal::GetVoronoiCells<double>(*Connectivity, Vertices, bIncludeBoundary, Bounds, ExpandBounds);
	}
	return TArray<TArray<FVector2d>>();
}

TArray<TArray<FVector2f>> FDelaunay2::GetVoronoiCells(TArrayView<const FVector2f> Vertices, bool bIncludeBoundary, FAxisAlignedBox2f Bounds, float ExpandBounds) const
{
	if (Result == FDelaunay2::EResult::Collinear)
	{
		return DelaunayInternal::GetVoronoiCells_Collinear<float>(Vertices, bIncludeBoundary, Bounds, ExpandBounds);
	}
	else if (ensureMsgf(Connectivity.IsValid() && !bIsConstrained, TEXT("Voronoi diagram computation requires an unconstrained Delaunay triangulation to be already computed")))
	{
		return DelaunayInternal::GetVoronoiCells<float>(*Connectivity, Vertices, bIncludeBoundary, Bounds, ExpandBounds);
	}
	return TArray<TArray<FVector2f>>();
}


bool FDelaunay2::HasEdges(TArrayView<const FIndex2i> Edges) const
{
	if (ensure(Connectivity.IsValid()))
	{
		for (FIndex2i Edge : Edges)
		{
			if (bAutomaticallyFixEdgesToDuplicateVertices)
			{
				Connectivity->FixDuplicatesOnEdge(Edge);
			}
			if (!Connectivity->HasEdge(Edge))
			{
				return false;
			}
		}
		return true;
	}
	return false; // if no triangulation was performed, function should not be called
}

void FDelaunay2::FixDuplicatesOnEdge(FIndex2i& Edge)
{
	checkSlow(Connectivity.IsValid());
	Connectivity->FixDuplicatesOnEdge(Edge);
}

bool FDelaunay2::HasEdge(const FIndex2i& Edge, bool bRemapDuplicates)
{
	checkSlow(Connectivity.IsValid());
	if (bRemapDuplicates)
	{
		FIndex2i RemapEdge = Edge;
		Connectivity->FixDuplicatesOnEdge(RemapEdge);
		return Connectivity->HasEdge(RemapEdge);
	}
	return Connectivity->HasEdge(Edge);
}

bool FDelaunay2::GetEdgeWindingChanges(TArrayView<const FIndex2i> Edges, TMap<FIndex2i, int32>& WindingChangesOut) const
{
	if (!ensure(Connectivity.IsValid()))
	{
		return false;
	}
	return Connectivity->GetEdgeWindingChanges(Edges, WindingChangesOut);
}

bool FDelaunay2::HasDuplicates() const
{
	return Connectivity->HasDuplicates();
}

int32 FDelaunay2::RemapIfDuplicate(int32 Index) const
{
	return Connectivity->RemapIfDuplicate(Index);
}

} // end namespace UE::Geometry
} // end namespace UE