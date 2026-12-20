// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Parameterization/UVOverlapRepair.h"

#include "Algo/AnyOf.h"
#include "Async/ParallelFor.h"
#include "BoxTypes.h"
#include "Containers/ArrayView.h"
#include "Containers/BitArray.h"
#include "Containers/Map.h"
#include "Math/NumericLimits.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "GeometryBase.h"
#include "Parameterization/DynamicMeshUVEditor.h"
#include "Parameterization/PatchBasedMeshUVGenerator.h"
#include "Parameterization/TriangleEdgeNeighbors.h"
#include "Parameterization/UVElementLayout.h"
#include "Selections/MeshConnectedComponents.h"
#include "VectorUtil.h"

#include <atomic>

namespace UE::Geometry
{
namespace UVOverlapRepairLocals
{
	/** Copy of one island's triangles */
	struct FUVIslandTriangles
	{
		// Indexed by 3 * triangle + corner
		TArray<FVector2d> CornerUVs;
		TArray<FVector3d> CornerPositions;
		/** Local index of the neighbor across the edge from corner K to corner K+1, or INDEX_NONE. Must be symmetric. */
		TArray<FIndex3i> Neighbors;

		int32 Num() const
		{
			return CornerUVs.Num() / 3;
		}

		void SetNum(int32 NumTriangles)
		{
			CornerUVs.SetNumUninitialized(3 * NumTriangles);
			CornerPositions.SetNumUninitialized(3 * NumTriangles);
			Neighbors.SetNumUninitialized(NumTriangles);
		}
	};

	// Largest island sample grid, in cells
	constexpr int64 MaxGridCells = 16 * 1024 * 1024;
	// Most triangle-cell pairs to store for partitioning one island
	constexpr double MaxCellIncidences = 16.0 * 1024 * 1024;
	// Island size threshold above which we limit some parallel processing to avoid excessive memory use. Measured as grid cells plus the bound on triangle-cell pairs.
	constexpr double LargeIslandSize = 1024.0 * 1024;
	// Most large islands to partition at once
	constexpr int32 MaxConcurrentLargeIslands = 4;
	// Smallest island, in triangles, whose corners are copied and neighbors found in parallel. When GrowRings is not negative, its overlaps are also marked in parallel.
	constexpr int32 ParallelIslandTris = 64 * 1024;

	struct FIslandGrid
	{
		FVector2d Origin = FVector2d::Zero();
		double Spacing = 1.0;
		// Cells from Origin to the grid's first cell. Both components must be whole numbers, for precision.
		FVector2d CellOffset = FVector2d::Zero();
		int32 Width = 0;
		int32 Height = 0;

		void GetCorners(const FUVElementLayout& Layout, int32 TID, FVector2d OutCorners[3]) const
		{
			const FIndex3i& Elements = Layout.TriangleElements[TID];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				OutCorners[SubIdx] = (FVector2d(Layout.ElementUVs[Elements[SubIdx]]) - Origin) / Spacing - CellOffset;
			}
		}

		void GetCorners(const FUVIslandTriangles& Island, int32 LocalIdx, FVector2d OutCorners[3]) const
		{
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				OutCorners[SubIdx] = (Island.CornerUVs[3 * LocalIdx + SubIdx] - Origin) / Spacing - CellOffset;
			}
		}
	};

	// Coarsening can't grow a subnormal spacing
	bool IsValidSampleSpacing(double Spacing)
	{
		return Spacing >= TNumericLimits<double>::Min() && FMath::IsFinite(Spacing);
	}

	// Makes a sample grid over an island's UV bounds. Returns an empty grid for invalid spacing or bounds.
	// Coarsens the spacing until the grid fits in MaxGridCells and UVArea + UVPerimeter / 2, in cells, is at most MaxCellIncidences.
	// UVArea and UVPerimeter are the triangles' summed UV area and perimeter.
	FIslandGrid MakeGridOverBounds(const FAxisAlignedBox2d& Bounds, double Spacing, double UVArea = 0.0, double UVPerimeter = 0.0)
	{
		FIslandGrid Grid;
		if (!IsValidSampleSpacing(Spacing) || Bounds.IsEmpty() || !FMath::IsFinite(Bounds.Width()) || !FMath::IsFinite(Bounds.Height()))
		{
			return Grid;
		}
		Grid.Spacing = Spacing;
		while (true)
		{
			// Snap the grid to a lattice through the UV origin, shared by all islands at this spacing
			Grid.Origin = FVector2d(FMath::FloorToDouble(Bounds.Min.X / Grid.Spacing), FMath::FloorToDouble(Bounds.Min.Y / Grid.Spacing)) * Grid.Spacing;
			const double Width = FMath::CeilToDouble((Bounds.Max.X - Grid.Origin.X) / Grid.Spacing) + 1.0;
			const double Height = FMath::CeilToDouble((Bounds.Max.Y - Grid.Origin.Y) / Grid.Spacing) + 1.0;
			const bool bFits = FMath::IsFinite(Width) && FMath::IsFinite(Height) && Width * Height <= double(MaxGridCells);
			// A triangle contains at most Area + Perimeter / 2 + 1 cell centers, measured in cells.
			// Leave out the + 1. The pairs can exceed the cap by up to one per triangle.
			if (bFits && UVArea + 0.5 * UVPerimeter * Grid.Spacing <= MaxCellIncidences * Grid.Spacing * Grid.Spacing)
			{
				Grid.Width = int32(Width);
				Grid.Height = int32(Height);
				return Grid;
			}
			Grid.Spacing *= 1.25;
		}
	}

	// Makes a grid of the cells of Parent that cover Bounds. Bounds must contain every corner tested on the result.
	// A triangle then covers exactly the same samples as on Parent.
	FIslandGrid MakeSubGrid(const FIslandGrid& Parent, const FAxisAlignedBox2d& Bounds)
	{
		FIslandGrid Grid;
		Grid.Origin = Parent.Origin;
		Grid.Spacing = Parent.Spacing;
		Grid.CellOffset = Parent.CellOffset;
		if (Bounds.IsEmpty() || Parent.Width == 0 || Parent.Height == 0)
		{
			return Grid;
		}
		const FVector2d Min = (Bounds.Min - Parent.Origin) / Parent.Spacing - Parent.CellOffset;
		const FVector2d Max = (Bounds.Max - Parent.Origin) / Parent.Spacing - Parent.CellOffset;
		const double FirstX = FMath::Clamp(FMath::FloorToDouble(Min.X), 0.0, double(Parent.Width - 1));
		const double FirstY = FMath::Clamp(FMath::FloorToDouble(Min.Y), 0.0, double(Parent.Height - 1));
		// Subtracting whole cells is exact for corners at or past the first cell
		Grid.CellOffset += FVector2d(FirstX, FirstY);
		Grid.Width = int32(FMath::Clamp(FMath::CeilToDouble(Max.X) + 1.0, FirstX + 1.0, double(Parent.Width)) - FirstX);
		Grid.Height = int32(FMath::Clamp(FMath::CeilToDouble(Max.Y) + 1.0, FirstY + 1.0, double(Parent.Height)) - FirstY);
		return Grid;
	}

	// Makes the island's sample grid. If OutPartitionSize is given, coarsens it to also bound the triangle-cell pairs that partitioning stores,
	// and sets OutPartitionSize to the grid cells plus that bound.
	FIslandGrid MakeIslandGrid(const FUVElementLayout& Layout, TConstArrayView<int32> IslandTris, double Spacing, double* OutPartitionSize)
	{
		FAxisAlignedBox2d Bounds = FAxisAlignedBox2d::Empty();
		double UVArea = 0.0;
		double UVPerimeter = 0.0;
		for (int32 TID : IslandTris)
		{
			const FIndex3i& Elements = Layout.TriangleElements[TID];
			const FVector2d Corners[3] = { FVector2d(Layout.ElementUVs[Elements.A]), FVector2d(Layout.ElementUVs[Elements.B]), FVector2d(Layout.ElementUVs[Elements.C]) };
			for (const FVector2d& Corner : Corners)
			{
				// Leave non-finite corners out of the bounds. ContainsNaN is also true for infinity.
				if (!Corner.ContainsNaN())
				{
					Bounds.Contain(Corner);
				}
			}
			if (!OutPartitionSize)
			{
				continue;
			}
			const double Area = 0.5 * FMath::Abs(FVector2d::CrossProduct(Corners[1] - Corners[0], Corners[2] - Corners[0]));
			const double Perimeter = FVector2d::Distance(Corners[0], Corners[1]) + FVector2d::Distance(Corners[1], Corners[2]) + FVector2d::Distance(Corners[2], Corners[0]);
			UVArea += FMath::IsFinite(Area) ? Area : 0.0;
			UVPerimeter += FMath::IsFinite(Perimeter) ? Perimeter : 0.0;
		}
		if (!OutPartitionSize)
		{
			return MakeGridOverBounds(Bounds, Spacing);
		}
		const FIslandGrid Grid = MakeGridOverBounds(Bounds, Spacing, UVArea, UVPerimeter);
		*OutPartitionSize = double(Grid.Width) * double(Grid.Height) + (UVArea + 0.5 * UVPerimeter * Grid.Spacing) / (Grid.Spacing * Grid.Spacing);
		return Grid;
	}

	TArray<TArray<int32>> FindUVIslands(const FDynamicMesh3& Mesh, const FDynamicMeshUVOverlay& UVOverlay)
	{
		TArray<int32> SetTriangles;
		SetTriangles.Reserve(Mesh.TriangleCount());
		for (int32 TriangleID : Mesh.TriangleIndicesItr())
		{
			if (UVOverlay.IsSetTriangle(TriangleID))
			{
				SetTriangles.Add(TriangleID);
			}
		}
		FMeshConnectedComponents Components(&Mesh);
		Components.FindConnectedTriangles(SetTriangles, [&UVOverlay](int32 TriangleA, int32 TriangleB) { return UVOverlay.AreTrianglesConnected(TriangleA, TriangleB); });
		TArray<TArray<int32>> Islands;
		Islands.Reserve(Components.Num());
		for (FMeshConnectedComponents::FComponent& Component : Components)
		{
			Islands.Add(MoveTemp(Component.Indices));
		}
		return Islands;
	}

	// An element layout copied from an overlay's UV islands, with each layout triangle's and element's source in the overlay.
	// Each island's triangles are in flood order. An overlay element shared by two islands gets one layout element per island.
	struct FLayoutFromOverlay
	{
		TArray<TArray<int32>> Islands;
		FUVElementLayout Layout;
		// Mesh triangle and island of each layout triangle
		TArray<int32> TriangleIDs;
		TArray<int32> TriangleIslands;
		// Overlay element of each layout element
		TArray<int32> OverlayElements;
		// Overlay elements used by more than one island
		TBitArray<> IsSharedByIslands;
	};

	FLayoutFromOverlay MakeLayoutFromOverlay(const FDynamicMesh3& Mesh, const FDynamicMeshUVOverlay& UVOverlay)
	{
		FLayoutFromOverlay Out;
		Out.Islands = FindUVIslands(Mesh, UVOverlay);
		Out.Layout.NumIslands = Out.Islands.Num();
		TArray<int32> ElementIslands;
		ElementIslands.Init(INDEX_NONE, UVOverlay.MaxElementID());
		Out.IsSharedByIslands.Init(false, UVOverlay.MaxElementID());
		TArray<int32> LayoutElements;
		LayoutElements.SetNumUninitialized(UVOverlay.MaxElementID());
		for (int32 IslandIdx = 0; IslandIdx < Out.Islands.Num(); ++IslandIdx)
		{
			for (int32 TriangleID : Out.Islands[IslandIdx])
			{
				const FIndex3i Elements = UVOverlay.GetTriangle(TriangleID);
				FIndex3i TriangleElements;
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 Element = Elements[SubIdx];
					if (ElementIslands[Element] != IslandIdx)
					{
						Out.IsSharedByIslands[Element] = ElementIslands[Element] != INDEX_NONE;
						ElementIslands[Element] = IslandIdx;
						LayoutElements[Element] = Out.Layout.ElementUVs.Add(UVOverlay.GetElement(Element));
						Out.Layout.ElementVertices.Add(UVOverlay.GetParentVertex(Element));
						Out.Layout.ElementIslands.Add(IslandIdx);
						Out.OverlayElements.Add(Element);
					}
					TriangleElements[SubIdx] = LayoutElements[Element];
				}
				Out.Layout.TriangleElements.Add(TriangleElements);
				Out.TriangleIDs.Add(TriangleID);
				Out.TriangleIslands.Add(IslandIdx);
			}
		}
		return Out;
	}

	// A cell is marked when its stamp equals the current pass's stamp, so a new pass doesn't clear the buffer.
	// Stamps can't wrap, since each call makes at most two passes per triangle.
	struct FStampBuffer
	{
		TArray<uint32> Stamps;
		// Last triangle to cover each cell. Only valid where the cell has the current stamp.
		TArray<int32> Owners;
		uint32 NextStamp = 1;

		void Reserve(const FIslandGrid& Grid, bool bWithOwners)
		{
			const int32 NumCells = Grid.Width * Grid.Height;
			if (Stamps.Num() < NumCells)
			{
				Stamps.SetNumZeroed(NumCells);
			}
			if (bWithOwners && Owners.Num() < NumCells)
			{
				Owners.SetNumUninitialized(NumCells);
			}
		}
	};

	// GetCorners(Idx, OutCorners) sets OutCorners to the grid-space corners of the island's Idx-th triangle
	template<typename GetCornersFuncType>
	bool DoesIslandOverlapItself(int32 NumTris, const FIslandGrid& Grid, FStampBuffer& Buffer, GetCornersFuncType&& GetCorners)
	{
		Buffer.Reserve(Grid, false);
		const uint32 Stamp = Buffer.NextStamp++;
		bool bOverlaps = false;
		for (int32 Idx = 0; Idx < NumTris; ++Idx)
		{
			FVector2d Corners[3];
			GetCorners(Idx, Corners);
			RasterizeTriangleCellCenters(Corners[0], Corners[1], Corners[2], Grid.Width, Grid.Height, [&Buffer, &bOverlaps, &Grid, Stamp](int32 X, int32 Y)
			{
				uint32& CellStamp = Buffer.Stamps[Y * Grid.Width + X];
				bOverlaps = bOverlaps || CellStamp == Stamp;
				CellStamp = Stamp;
			});
			if (bOverlaps)
			{
				return true;
			}
		}
		return false;
	}

	// Calls OnOverlap(A, B) for pairs of the island's triangles, by index, that share a grid sample point. Returns whether it was called.
	// Every triangle that shares a sample with another is in at least one call.
	// GetCorners(Idx, OutCorners) sets OutCorners to the grid-space corners of the island's Idx-th triangle.
	template<typename GetCornersFuncType, typename OnOverlapFuncType>
	bool FindSelfOverlappingTriangles(int32 NumTris, const FIslandGrid& Grid, FStampBuffer& Buffer, GetCornersFuncType&& GetCorners, OnOverlapFuncType&& OnOverlap)
	{
		Buffer.Reserve(Grid, true);
		const uint32 Stamp = Buffer.NextStamp++;
		bool bAnyOverlap = false;
		for (int32 Idx = 0; Idx < NumTris; ++Idx)
		{
			FVector2d Corners[3];
			GetCorners(Idx, Corners);
			RasterizeTriangleCellCenters(Corners[0], Corners[1], Corners[2], Grid.Width, Grid.Height, [&Buffer, &OnOverlap, &bAnyOverlap, &Grid, Stamp, Idx](int32 X, int32 Y)
			{
				const int32 Cell = Y * Grid.Width + X;
				if (Buffer.Stamps[Cell] == Stamp)
				{
					OnOverlap(Buffer.Owners[Cell], Idx);
					bAnyOverlap = true;
				}
				Buffer.Stamps[Cell] = Stamp;
				Buffer.Owners[Cell] = Idx;
			});
		}
		return bAnyOverlap;
	}

	// Parallel version of FindSelfOverlappingTriangles that marks the triangles in OutMarked. Returns whether any were marked.
	bool MarkSelfOverlappingTrianglesParallel(const FUVIslandTriangles& Island, const FIslandGrid& Grid, TBitArray<>& OutMarked)
	{
		const int32 NumCells = Grid.Width * Grid.Height;
		TArray<std::atomic<int32>> Owners;
		Owners.SetNum(NumCells);
		ParallelFor(NumCells, [&Owners](int32 Cell)
		{
			Owners[Cell].store(INDEX_NONE, std::memory_order_relaxed);
		});
		TArray<std::atomic<uint8>> IsMarked;
		IsMarked.SetNum(Island.Num());
		ParallelFor(Island.Num(), [&IsMarked](int32 LocalIdx)
		{
			IsMarked[LocalIdx].store(0, std::memory_order_relaxed);
		});
		std::atomic<bool> bAnyMarked = false;
		ParallelFor(Island.Num(), [&Island, &Grid, &Owners, &IsMarked, &bAnyMarked](int32 LocalIdx)
		{
			FVector2d Corners[3];
			Grid.GetCorners(Island, LocalIdx, Corners);
			RasterizeTriangleCellCenters(Corners[0], Corners[1], Corners[2], Grid.Width, Grid.Height, [&Grid, &Owners, &IsMarked, &bAnyMarked, LocalIdx](int32 X, int32 Y)
			{
				int32 Owner = INDEX_NONE;
				if (!Owners[Y * Grid.Width + X].compare_exchange_strong(Owner, LocalIdx, std::memory_order_relaxed))
				{
					IsMarked[Owner].store(1, std::memory_order_relaxed);
					IsMarked[LocalIdx].store(1, std::memory_order_relaxed);
					bAnyMarked.store(true, std::memory_order_relaxed);
				}
			});
		});
		OutMarked.Init(false, Island.Num());
		for (int32 LocalIdx = 0; LocalIdx < Island.Num(); ++LocalIdx)
		{
			OutMarked[LocalIdx] = IsMarked[LocalIdx].load(std::memory_order_relaxed) != 0;
		}
		return bAnyMarked.load();
	}

	// Marks the island's triangles that share a grid sample point with another of its triangles. Returns whether any were marked.
	bool MarkSelfOverlappingTriangles(const FUVIslandTriangles& Island, const FIslandGrid& Grid, FStampBuffer& Buffer, bool bParallel, TBitArray<>& OutMarked)
	{
		if (bParallel)
		{
			return MarkSelfOverlappingTrianglesParallel(Island, Grid, OutMarked);
		}
		OutMarked.Init(false, Island.Num());
		return FindSelfOverlappingTriangles(Island.Num(), Grid, Buffer,
			[&Grid, &Island](int32 LocalIdx, FVector2d OutCorners[3]) { Grid.GetCorners(Island, LocalIdx, OutCorners); },
			[&OutMarked](int32 A, int32 B) { OutMarked[A] = true; OutMarked[B] = true; });
	}

	// 3D measures and covered grid cells of an island's triangles
	struct FIslandSplitData
	{
		TArray<FVector3d> Centroids;
		TArray<double> Areas;
		TConstArrayView<FIndex3i> Neighbors;
		/** 3D length of the edge from corner K to corner K+1 */
		TArray<FVector3d> EdgeLengths;
		double TotalEdgeLength = 0.0;
		TArray<int32> TriangleCellStarts;
		TArray<int32> TriangleCells;
		TArray<int32> CellTriangleStarts;
		TArray<int32> CellTriangles;

		int32 Num() const
		{
			return Areas.Num();
		}

		TArrayView<const int32> GetCells(int32 LocalIdx) const
		{
			return MakeArrayView(TriangleCells.GetData() + TriangleCellStarts[LocalIdx], TriangleCellStarts[LocalIdx + 1] - TriangleCellStarts[LocalIdx]);
		}

		TArrayView<const int32> GetCellTriangles(int32 Cell) const
		{
			return MakeArrayView(CellTriangles.GetData() + CellTriangleStarts[Cell], CellTriangleStarts[Cell + 1] - CellTriangleStarts[Cell]);
		}

		double GetStepLength(int32 LocalA, int32 LocalB) const
		{
			return FVector3d::Distance(Centroids[LocalA], Centroids[LocalB]);
		}
	};

	void BuildIslandSplitData(const FUVIslandTriangles& Island, const FIslandGrid& Grid, FIslandSplitData& Out)
	{
		const int32 NumTris = Island.Num();
		Out.Neighbors = Island.Neighbors;
		Out.Centroids.SetNumUninitialized(NumTris);
		Out.Areas.SetNumUninitialized(NumTris);
		Out.EdgeLengths.SetNumUninitialized(NumTris);
		Out.TriangleCellStarts.SetNumUninitialized(NumTris + 1);
		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			const FVector3d* CornerPositions = &Island.CornerPositions[3 * LocalIdx];
			Out.Centroids[LocalIdx] = (CornerPositions[0] + CornerPositions[1] + CornerPositions[2]) * (1.0 / 3.0);
			Out.Areas[LocalIdx] = VectorUtil::Area(CornerPositions[0], CornerPositions[1], CornerPositions[2]);
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				Out.EdgeLengths[LocalIdx][SubIdx] = FVector3d::Distance(CornerPositions[SubIdx], CornerPositions[(SubIdx + 1) % 3]);
				Out.TotalEdgeLength += Out.EdgeLengths[LocalIdx][SubIdx];
			}
			Out.TriangleCellStarts[LocalIdx] = Out.TriangleCells.Num();
			FVector2d Corners[3];
			Grid.GetCorners(Island, LocalIdx, Corners);
			RasterizeTriangleCellCenters(Corners[0], Corners[1], Corners[2], Grid.Width, Grid.Height, [&Out, &Grid](int32 X, int32 Y)
			{
				Out.TriangleCells.Add(Y * Grid.Width + X);
			});
		}
		Out.TriangleCellStarts[NumTris] = Out.TriangleCells.Num();

		const int32 NumCells = Grid.Width * Grid.Height;
		Out.CellTriangleStarts.SetNumZeroed(NumCells + 1);
		for (int32 Cell : Out.TriangleCells)
		{
			++Out.CellTriangleStarts[Cell + 1];
		}
		for (int32 Cell = 0; Cell < NumCells; ++Cell)
		{
			Out.CellTriangleStarts[Cell + 1] += Out.CellTriangleStarts[Cell];
		}
		TArray<int32> NextSlot(Out.CellTriangleStarts.GetData(), NumCells);
		Out.CellTriangles.SetNumUninitialized(Out.TriangleCells.Num());
		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			for (int32 Cell : Out.GetCells(LocalIdx))
			{
				Out.CellTriangles[NextSlot[Cell]++] = LocalIdx;
			}
		}
	}

	// Splits each part into its connected components and numbers them from 0, in order of first triangle. Returns the number of parts.
	int32 RenumberConnectedParts(TConstArrayView<FIndex3i> Neighbors, TArray<int32>& InOutPart)
	{
		TArray<int32> ConnectedPart;
		ConnectedPart.Init(INDEX_NONE, Neighbors.Num());
		int32 NumParts = 0;
		TArray<int32> Stack;
		for (int32 SeedIdx = 0; SeedIdx < Neighbors.Num(); ++SeedIdx)
		{
			if (ConnectedPart[SeedIdx] != INDEX_NONE)
			{
				continue;
			}
			const int32 NewPart = NumParts++;
			ConnectedPart[SeedIdx] = NewPart;
			Stack.Add(SeedIdx);
			while (!Stack.IsEmpty())
			{
				const int32 LocalIdx = Stack.Pop(EAllowShrinking::No);
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborIdx = Neighbors[LocalIdx][SubIdx];
					if (NeighborIdx != INDEX_NONE && ConnectedPart[NeighborIdx] == INDEX_NONE && InOutPart[NeighborIdx] == InOutPart[LocalIdx])
					{
						ConnectedPart[NeighborIdx] = NewPart;
						Stack.Add(NeighborIdx);
					}
				}
			}
		}
		InOutPart = MoveTemp(ConnectedPart);
		return NumParts;
	}

	int32 RenumberConnectedParts(const FIslandSplitData& Island, TArray<int32>& InOutPart)
	{
		return RenumberConnectedParts(Island.Neighbors, InOutPart);
	}

	// Entry of the nearest-first search queues, ordered by distance
	struct FQueuedTriangle
	{
		double Distance;
		int32 LocalIdx;

		bool operator<(const FQueuedTriangle& Other) const
		{
			return Distance < Other.Distance;
		}
	};

	// Partitions an island into parts whose UVs don't overlap at the grid sample points. Returns each triangle's part.
	TArray<int32> PartitionIsland(const FIslandSplitData& Island, const FIslandGrid& Grid, FStampBuffer& Buffer)
	{
		Buffer.Reserve(Grid, false);
		const int32 NumTris = Island.Num();
		TArray<int32> Part;
		Part.Init(INDEX_NONE, NumTris);
		TArray<int32> RejectedBy;
		RejectedBy.Init(INDEX_NONE, NumTris);
		TArray<double> Distance;
		Distance.SetNumUninitialized(NumTris);
		// Distance[i] is valid only if DistancePartID[i] is the current PartID
		TArray<int32> DistancePartID;
		DistancePartID.Init(INDEX_NONE, NumTris);
		TArray<FQueuedTriangle> Heap;
		// Rounding error in the running boundary length
		const double BoundaryTolerance = 1e-9 * Island.TotalEdgeLength;

		//
		// Step 1. Seed the first part at the triangle farthest from triangle 0, as a heuristic to find an 'end' of the island
		//
		int32 FirstSeed = 0;
		Distance[0] = 0.0;
		DistancePartID[0] = 0;
		Heap.HeapPush(FQueuedTriangle{ 0.0, 0 });
		while (!Heap.IsEmpty())
		{
			FQueuedTriangle Item;
			Heap.HeapPop(Item, EAllowShrinking::No);
			if (Item.Distance > Distance[Item.LocalIdx])
			{
				continue;
			}
			FirstSeed = Item.LocalIdx;
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				const int32 NeighborIdx = Island.Neighbors[Item.LocalIdx][SubIdx];
				if (NeighborIdx == INDEX_NONE)
				{
					continue;
				}
				const double NeighborDistance = Item.Distance + Island.GetStepLength(Item.LocalIdx, NeighborIdx);
				if (DistancePartID[NeighborIdx] == INDEX_NONE || NeighborDistance < Distance[NeighborIdx])
				{
					DistancePartID[NeighborIdx] = 0;
					Distance[NeighborIdx] = NeighborDistance;
					Heap.HeapPush(FQueuedTriangle{ NeighborDistance, NeighborIdx });
				}
			}
		}
		DistancePartID.Init(INDEX_NONE, NumTris);

		//
		// Step 2. Grow parts one at a time, from the unassigned neighbors of the previous part
		//
		// Add triangles nearest first, skipping any that overlap the part.
		// Then cut the part back to its prefix with the most area per length of open boundary.
		int32 NumParts = 0;
		int32 NumAssigned = 0;
		TArray<int32> Accepted;
		TArray<int32> Seeds = { FirstSeed };
		TBitArray<> IsSeed(false, NumTris);
		// Unassigned triangles next to finished parts
		TArray<int32> Frontier;
		int32 UnassignedCursor = 0;
		while (NumAssigned < NumTris)
		{
			while (Seeds.IsEmpty())
			{
				// The frontier can run out in a disconnected island. Start the next part at any unassigned triangle.
				if (Frontier.IsEmpty())
				{
					while (Part[UnassignedCursor] != INDEX_NONE)
					{
						++UnassignedCursor;
					}
					Seeds.Add(UnassignedCursor);
					break;
				}
				const int32 Candidate = Frontier.Pop(EAllowShrinking::No);
				if (Part[Candidate] == INDEX_NONE)
				{
					Seeds.Add(Candidate);
				}
			}

			const int32 PartID = NumParts++;
			const uint32 Stamp = Buffer.NextStamp++;
			Heap.Reset();
			for (int32 SeedIdx : Seeds)
			{
				Distance[SeedIdx] = 0.0;
				DistancePartID[SeedIdx] = PartID;
				Heap.HeapPush(FQueuedTriangle{ 0.0, SeedIdx });
			}
			Accepted.Reset();
			double Area = 0.0;
			// Length of the edges separating the growing part's triangles from unassigned triangles
			double OpenBoundaryLength = 0.0;
			int32 BestCount = 0;
			double BestScore = -1.0;
			while (!Heap.IsEmpty())
			{
				FQueuedTriangle Item;
				Heap.HeapPop(Item, EAllowShrinking::No);
				const int32 LocalIdx = Item.LocalIdx;
				if (Part[LocalIdx] != INDEX_NONE || RejectedBy[LocalIdx] == PartID || Item.Distance > Distance[LocalIdx])
				{
					continue;
				}
				const TArrayView<const int32> Cells = Island.GetCells(LocalIdx);
				if (Algo::AnyOf(Cells, [&Buffer, Stamp](int32 Cell) { return Buffer.Stamps[Cell] == Stamp; }))
				{
					RejectedBy[LocalIdx] = PartID;
					continue;
				}
				for (int32 Cell : Cells)
				{
					Buffer.Stamps[Cell] = Stamp;
				}
				Part[LocalIdx] = PartID;
				Accepted.Add(LocalIdx);
				Area += Island.Areas[LocalIdx];
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
					// Edges to earlier parts aren't open boundary
					if (NeighborIdx == INDEX_NONE || (Part[NeighborIdx] != INDEX_NONE && Part[NeighborIdx] != PartID))
					{
						continue;
					}
					if (Part[NeighborIdx] == PartID)
					{
						OpenBoundaryLength -= Island.EdgeLengths[LocalIdx][SubIdx];
						continue;
					}
					OpenBoundaryLength += Island.EdgeLengths[LocalIdx][SubIdx];
					const double NeighborDistance = Item.Distance + Island.GetStepLength(LocalIdx, NeighborIdx);
					if (RejectedBy[NeighborIdx] != PartID && (DistancePartID[NeighborIdx] != PartID || NeighborDistance < Distance[NeighborIdx]))
					{
						DistancePartID[NeighborIdx] = PartID;
						Distance[NeighborIdx] = NeighborDistance;
						Heap.HeapPush(FQueuedTriangle{ NeighborDistance, NeighborIdx });
					}
				}
				const double Score = OpenBoundaryLength > BoundaryTolerance ? Area / OpenBoundaryLength : TNumericLimits<double>::Max();
				if (Score >= BestScore)
				{
					BestScore = Score;
					BestCount = Accepted.Num();
				}
				// Stop once the part is well past its best prefix and scores far below it
				if (Score < 0.25 * BestScore && Accepted.Num() > 2 * BestCount + 16)
				{
					break;
				}
			}
			// Cut back to the best prefix
			for (int32 Idx = BestCount; Idx < Accepted.Num(); ++Idx)
			{
				Part[Accepted[Idx]] = INDEX_NONE;
			}
			Accepted.SetNum(BestCount, EAllowShrinking::No);
			NumAssigned += BestCount;

			// Grow the next part from this part's unassigned neighbors
			Seeds.Reset();
			for (int32 LocalIdx : Accepted)
			{
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
					if (NeighborIdx != INDEX_NONE && Part[NeighborIdx] == INDEX_NONE && !IsSeed[NeighborIdx])
					{
						IsSeed[NeighborIdx] = true;
						Seeds.Add(NeighborIdx);
					}
				}
			}
			for (int32 SeedIdx : Seeds)
			{
				IsSeed[SeedIdx] = false;
			}
			Frontier.Append(Seeds);
		}

		//
		// Step 3. Do a 'connected components' split
		//
		RenumberConnectedParts(Island, Part);

		//
		// Step 4. Move boundary triangles to the neighboring part that shortens the seams most
		//
		auto OverlapsPart = [&Island, &Part](int32 LocalIdx, int32 OtherPart)
		{
			for (int32 Cell : Island.GetCells(LocalIdx))
			{
				for (int32 CoveringIdx : Island.GetCellTriangles(Cell))
				{
					if (CoveringIdx != LocalIdx && Part[CoveringIdx] == OtherPart)
					{
						return true;
					}
				}
			}
			return false;
		};

		// Each move shortens the seams, so moves can't cycle. Passes are capped for time.
		constexpr int32 MaxBoundaryPasses = 8;
		for (int32 Pass = 0; Pass < MaxBoundaryPasses; ++Pass)
		{
			int32 NumMoved = 0;
			for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
			{
				double OwnLength = 0.0;
				int32 BestNeighborPart = INDEX_NONE;
				double BestNeighborLength = 0.0;
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
					if (NeighborIdx == INDEX_NONE)
					{
						continue;
					}
					const int32 NeighborPart = Part[NeighborIdx];
					if (NeighborPart == Part[LocalIdx])
					{
						OwnLength += Island.EdgeLengths[LocalIdx][SubIdx];
						continue;
					}
					double SharedLength = 0.0;
					for (int32 OtherSubIdx = 0; OtherSubIdx < 3; ++OtherSubIdx)
					{
						const int32 OtherIdx = Island.Neighbors[LocalIdx][OtherSubIdx];
						SharedLength += OtherIdx != INDEX_NONE && Part[OtherIdx] == NeighborPart ? Island.EdgeLengths[LocalIdx][OtherSubIdx] : 0.0;
					}
					if (SharedLength > BestNeighborLength)
					{
						BestNeighborLength = SharedLength;
						BestNeighborPart = NeighborPart;
					}
				}
				// Require a gain above rounding noise
				if (BestNeighborPart != INDEX_NONE && BestNeighborLength > OwnLength * 1.0001 && !OverlapsPart(LocalIdx, BestNeighborPart))
				{
					Part[LocalIdx] = BestNeighborPart;
					++NumMoved;
				}
			}
			if (NumMoved == 0)
			{
				break;
			}
		}
		// Moves can cut a part in pieces
		const int32 NumConnectedParts = RenumberConnectedParts(Island, Part);

		//
		// Step 5. Merge neighboring parts whose union doesn't overlap, longest shared seam first
		//
		TMap<uint64, double> SharedSeamLengths;
		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
				if (NeighborIdx != INDEX_NONE && Part[NeighborIdx] > Part[LocalIdx])
				{
					SharedSeamLengths.FindOrAdd((uint64(Part[LocalIdx]) << 32) | uint64(Part[NeighborIdx])) += Island.EdgeLengths[LocalIdx][SubIdx];
				}
			}
		}
		SharedSeamLengths.ValueSort([](double A, double B) { return A > B; });
		TArray<int32> MergedInto;
		TArray<TArray<int32>> Members;
		MergedInto.SetNumUninitialized(NumConnectedParts);
		Members.SetNum(NumConnectedParts);
		for (int32 PartIdx = 0; PartIdx < NumConnectedParts; ++PartIdx)
		{
			MergedInto[PartIdx] = PartIdx;
		}
		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			Members[Part[LocalIdx]].Add(LocalIdx);
		}
		auto FindMergedPart = [&MergedInto](int32 PartIdx)
		{
			while (MergedInto[PartIdx] != PartIdx)
			{
				MergedInto[PartIdx] = MergedInto[MergedInto[PartIdx]];
				PartIdx = MergedInto[PartIdx];
			}
			return PartIdx;
		};
		for (const TPair<uint64, double>& Shared : SharedSeamLengths)
		{
			const int32 PartA = FindMergedPart(int32(Shared.Key >> 32));
			const int32 PartB = FindMergedPart(int32(Shared.Key & 0xffffffffu));
			if (PartA == PartB)
			{
				continue;
			}
			const int32 Smaller = Members[PartA].Num() < Members[PartB].Num() ? PartA : PartB;
			const int32 Larger = Smaller == PartA ? PartB : PartA;
			const bool bOverlaps = Algo::AnyOf(Members[Smaller], [&Island, &Part, &FindMergedPart, Larger](int32 LocalIdx)
			{
				return Algo::AnyOf(Island.GetCells(LocalIdx), [&Island, &Part, &FindMergedPart, Larger](int32 Cell)
				{
					return Algo::AnyOf(Island.GetCellTriangles(Cell), [&Part, &FindMergedPart, Larger](int32 CoveringIdx) { return FindMergedPart(Part[CoveringIdx]) == Larger; });
				});
			});
			if (!bOverlaps)
			{
				MergedInto[Smaller] = Larger;
				Members[Larger].Append(Members[Smaller]);
				Members[Smaller].Empty();
			}
		}
		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			Part[LocalIdx] = FindMergedPart(Part[LocalIdx]);
		}
		// Number the merged parts from 0
		RenumberConnectedParts(Island, Part);
		return Part;
	}

	// Triangles of each layout island, in triangle order
	FItemsByGroup GroupTrianglesByIsland(const FUVElementLayout& Layout)
	{
		const int32 NumTris = Layout.TriangleElements.Num();
		TArray<int32> TriIslands;
		TriIslands.SetNumUninitialized(NumTris);
		for (int32 TID = 0; TID < NumTris; ++TID)
		{
			TriIslands[TID] = Layout.ElementIslands[Layout.TriangleElements[TID].A];
		}
		FItemsByGroup IslandTris;
		IslandTris.Build(TriIslands, Layout.NumIslands);
		return IslandTris;
	}

	// Copies the UVs of an island's corners. Tris are the island's layout triangles. Leaves CornerPositions and Neighbors empty.
	void CopyIslandCornerUVs(const FUVElementLayout& Layout, TConstArrayView<int32> Tris, EParallelForFlags Flags, FUVIslandTriangles& Island)
	{
		Island.CornerUVs.SetNumUninitialized(3 * Tris.Num());
		ParallelFor(Tris.Num(), [&Layout, &Tris, &Island](int32 LocalIdx)
		{
			const FIndex3i& Elements = Layout.TriangleElements[Tris[LocalIdx]];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				Island.CornerUVs[3 * LocalIdx + SubIdx] = FVector2d(Layout.ElementUVs[Elements[SubIdx]]);
			}
		}, Flags);
	}

	// Sets the island's neighbors. ElementLocalIndices is scratch indexed by layout element. Islands have disjoint elements, so they can share it in parallel.
	void ComputeIslandNeighbors(const FUVElementLayout& Layout, TConstArrayView<int32> Tris, bool bParallel, TArray<int32>& ElementLocalIndices, FUVIslandTriangles& Island)
	{
		TArray<FIndex3i> LocalElements;
		LocalElements.SetNumUninitialized(Tris.Num());
		int32 NumLocalElements = 0;
		for (int32 LocalIdx = 0; LocalIdx < Tris.Num(); ++LocalIdx)
		{
			const FIndex3i& Elements = Layout.TriangleElements[Tris[LocalIdx]];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				ElementLocalIndices[Elements[SubIdx]] = INDEX_NONE;
			}
		}
		for (int32 LocalIdx = 0; LocalIdx < Tris.Num(); ++LocalIdx)
		{
			const FIndex3i& Elements = Layout.TriangleElements[Tris[LocalIdx]];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				if (ElementLocalIndices[Elements[SubIdx]] == INDEX_NONE)
				{
					ElementLocalIndices[Elements[SubIdx]] = NumLocalElements++;
				}
				LocalElements[LocalIdx][SubIdx] = ElementLocalIndices[Elements[SubIdx]];
			}
		}
		Island.Neighbors = ComputeTriangleEdgeNeighbors(LocalElements, NumLocalElements, bParallel);
	}

	// Returns the marked triangles and GrowRings rings of their neighbors. Sets OutSubIndices to each island triangle's index in the result, or INDEX_NONE.
	TArray<int32> GrowMarkedTriangles(const FUVIslandTriangles& Island, const TBitArray<>& Marked, int32 GrowRings, TArray<int32>& OutSubIndices)
	{
		const int32 NumTris = Island.Num();
		OutSubIndices.Init(INDEX_NONE, NumTris);
		TArray<int32> SubTris;
		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			if (Marked[LocalIdx])
			{
				OutSubIndices[LocalIdx] = SubTris.Add(LocalIdx);
			}
		}
		for (int32 Ring = 0, RingStart = 0; Ring < GrowRings && RingStart < SubTris.Num(); ++Ring)
		{
			const int32 RingEnd = SubTris.Num();
			for (int32 Idx = RingStart; Idx < RingEnd; ++Idx)
			{
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborIdx = Island.Neighbors[SubTris[Idx]][SubIdx];
					if (NeighborIdx != INDEX_NONE && OutSubIndices[NeighborIdx] == INDEX_NONE)
					{
						OutSubIndices[NeighborIdx] = SubTris.Add(NeighborIdx);
					}
				}
			}
			RingStart = RingEnd;
		}
		return SubTris;
	}

	// Partitions only the marked triangles and GrowRings rings of their neighbors, then joins those parts to the rest of the island where they don't overlap.
	// Marked must include every triangle in an overlap. Returns each triangle's part, or empty if the island ends up as one part.
	TArray<int32> PartitionAroundOverlaps(const FUVIslandTriangles& Island, const FIslandGrid& Grid, const TBitArray<>& Marked, int32 GrowRings, FStampBuffer& Buffer)
	{
		const int32 NumTris = Island.Num();
		// Index of each triangle in the neighborhood, or INDEX_NONE
		TArray<int32> SubIndices;
		const TArray<int32> SubTris = GrowMarkedTriangles(Island, Marked, GrowRings, SubIndices);
		// Partition the whole island when the neighborhood covers most of it
		if (2 * SubTris.Num() > NumTris)
		{
			FIslandSplitData SplitData;
			BuildIslandSplitData(Island, Grid, SplitData);
			return PartitionIsland(SplitData, Grid, Buffer);
		}

		// Partition the neighborhood on the island grid's cells that cover it
		FUVIslandTriangles Sub;
		Sub.SetNum(SubTris.Num());
		FAxisAlignedBox2d SubBounds = FAxisAlignedBox2d::Empty();
		for (int32 Idx = 0; Idx < SubTris.Num(); ++Idx)
		{
			const int32 LocalIdx = SubTris[Idx];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				Sub.CornerUVs[3 * Idx + SubIdx] = Island.CornerUVs[3 * LocalIdx + SubIdx];
				Sub.CornerPositions[3 * Idx + SubIdx] = Island.CornerPositions[3 * LocalIdx + SubIdx];
				const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
				Sub.Neighbors[Idx][SubIdx] = NeighborIdx != INDEX_NONE ? SubIndices[NeighborIdx] : INDEX_NONE;
				if (!Sub.CornerUVs[3 * Idx + SubIdx].ContainsNaN())
				{
					SubBounds.Contain(Sub.CornerUVs[3 * Idx + SubIdx]);
				}
			}
		}
		const FIslandGrid SubGrid = MakeSubGrid(Grid, SubBounds);
		FIslandSplitData SubData;
		BuildIslandSplitData(Sub, SubGrid, SubData);
		const TArray<int32> SubParts = PartitionIsland(SubData, SubGrid, Buffer);
		int32 NumSubParts = 0;
		for (int32 SubPart : SubParts)
		{
			NumSubParts = FMath::Max(NumSubParts, SubPart + 1);
		}

		// Make each connected piece outside the neighborhood a part, numbered after the neighborhood's parts
		TArray<int32> Part;
		Part.Init(INDEX_NONE, NumTris);
		for (int32 Idx = 0; Idx < SubTris.Num(); ++Idx)
		{
			Part[SubTris[Idx]] = SubParts[Idx];
		}
		int32 NumNodes = NumSubParts;
		TArray<int32> Stack;
		for (int32 SeedIdx = 0; SeedIdx < NumTris; ++SeedIdx)
		{
			if (Part[SeedIdx] != INDEX_NONE)
			{
				continue;
			}
			Part[SeedIdx] = NumNodes;
			Stack.Add(SeedIdx);
			while (!Stack.IsEmpty())
			{
				const int32 LocalIdx = Stack.Pop(EAllowShrinking::No);
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
					if (NeighborIdx != INDEX_NONE && Part[NeighborIdx] == INDEX_NONE)
					{
						Part[NeighborIdx] = NumNodes;
						Stack.Add(NeighborIdx);
					}
				}
			}
			++NumNodes;
		}

		// Seam lengths between neighborhood parts and the pieces outside the neighborhood
		TMap<uint64, double> SharedSeamLengths;
		for (int32 Idx = 0; Idx < SubTris.Num(); ++Idx)
		{
			const int32 LocalIdx = SubTris[Idx];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				const int32 NeighborIdx = Island.Neighbors[LocalIdx][SubIdx];
				if (NeighborIdx != INDEX_NONE && SubIndices[NeighborIdx] == INDEX_NONE)
				{
					SharedSeamLengths.FindOrAdd((uint64(Part[LocalIdx]) << 32) | uint64(Part[NeighborIdx])) += SubData.EdgeLengths[Idx][SubIdx];
				}
			}
		}
		SharedSeamLengths.ValueSort([](double A, double B) { return A > B; });

		// Join longest seams first, unless the neighborhood triangles on the two sides overlap
		TArray<int32> MergedInto;
		MergedInto.SetNumUninitialized(NumNodes);
		for (int32 Node = 0; Node < NumNodes; ++Node)
		{
			MergedInto[Node] = Node;
		}
		// Neighborhood triangles of each node
		TArray<TArray<int32>> SubMembers;
		SubMembers.SetNum(NumNodes);
		for (int32 Idx = 0; Idx < SubTris.Num(); ++Idx)
		{
			SubMembers[SubParts[Idx]].Add(Idx);
		}
		auto FindMergedNode = [&MergedInto](int32 Node)
		{
			while (MergedInto[Node] != Node)
			{
				MergedInto[Node] = MergedInto[MergedInto[Node]];
				Node = MergedInto[Node];
			}
			return Node;
		};
		for (const TPair<uint64, double>& Shared : SharedSeamLengths)
		{
			const int32 NodeA = FindMergedNode(int32(Shared.Key >> 32));
			const int32 NodeB = FindMergedNode(int32(Shared.Key & 0xffffffffu));
			if (NodeA == NodeB)
			{
				continue;
			}
			const int32 Smaller = SubMembers[NodeA].Num() < SubMembers[NodeB].Num() ? NodeA : NodeB;
			const int32 Larger = Smaller == NodeA ? NodeB : NodeA;
			const bool bOverlaps = Algo::AnyOf(SubMembers[Smaller], [&SubData, &SubParts, &FindMergedNode, Larger](int32 Idx)
			{
				return Algo::AnyOf(SubData.GetCells(Idx), [&SubData, &SubParts, &FindMergedNode, Larger](int32 Cell)
				{
					return Algo::AnyOf(SubData.GetCellTriangles(Cell), [&SubParts, &FindMergedNode, Larger](int32 CoveringIdx) { return FindMergedNode(SubParts[CoveringIdx]) == Larger; });
				});
			});
			if (!bOverlaps)
			{
				MergedInto[Smaller] = Larger;
				SubMembers[Larger].Append(SubMembers[Smaller]);
				SubMembers[Smaller].Empty();
			}
		}

		for (int32 LocalIdx = 0; LocalIdx < NumTris; ++LocalIdx)
		{
			Part[LocalIdx] = FindMergedNode(Part[LocalIdx]);
		}
		// Number the merged parts from 0
		const int32 NumParts = RenumberConnectedParts(Island.Neighbors, Part);
		return NumParts > 1 ? Part : TArray<int32>();
	}

	// Returns the layout triangles of each region to repair, island by island. With GrowRings negative, a region is a whole island that overlaps itself.
	// Otherwise the regions are the connected parts of each island's overlapping triangles grown by GrowRings rings of neighbors.
	TArray<TArray<int32>> FindOverlapRegions(const FUVElementLayout& Layout, double SampleSpacing, int32 GrowRings)
	{
		TArray<TArray<int32>> Regions;
		const FItemsByGroup IslandTris = GroupTrianglesByIsland(Layout);
		TArray<int32> ElementLocalIndices;
		ElementLocalIndices.SetNumUninitialized(Layout.ElementUVs.Num());
		FStampBuffer Buffer;
		for (int32 IslandIdx = 0; IslandIdx < Layout.NumIslands; ++IslandIdx)
		{
			const TConstArrayView<int32> Tris = IslandTris.Get(IslandIdx);
			if (Tris.Num() < 2)
			{
				continue;
			}
			const FIslandGrid Grid = MakeIslandGrid(Layout, Tris, SampleSpacing, nullptr);
			if (GrowRings < 0)
			{
				if (DoesIslandOverlapItself(Tris.Num(), Grid, Buffer, [&Grid, &Layout, &Tris](int32 Idx, FVector2d OutCorners[3]) { Grid.GetCorners(Layout, Tris[Idx], OutCorners); }))
				{
					Regions.Emplace(Tris);
				}
				continue;
			}
			const bool bParallel = Tris.Num() >= ParallelIslandTris;
			FUVIslandTriangles Island;
			CopyIslandCornerUVs(Layout, Tris, bParallel ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread, Island);
			TBitArray<> Marked;
			if (!MarkSelfOverlappingTriangles(Island, Grid, Buffer, bParallel, Marked))
			{
				continue;
			}
			ComputeIslandNeighbors(Layout, Tris, bParallel, ElementLocalIndices, Island);
			TArray<int32> SubIndices;
			GrowMarkedTriangles(Island, Marked, GrowRings, SubIndices);
			// Flood each connected part of the grown triangles, seeded in island order
			TBitArray<> Visited(false, Island.Num());
			for (int32 SeedIdx = 0; SeedIdx < Island.Num(); ++SeedIdx)
			{
				if (SubIndices[SeedIdx] == INDEX_NONE || Visited[SeedIdx])
				{
					continue;
				}
				TArray<int32>& Region = Regions.Emplace_GetRef();
				Region.Add(SeedIdx);
				Visited[SeedIdx] = true;
				for (int32 Idx = 0; Idx < Region.Num(); ++Idx)
				{
					for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
					{
						const int32 NeighborIdx = Island.Neighbors[Region[Idx]][SubIdx];
						if (NeighborIdx != INDEX_NONE && SubIndices[NeighborIdx] != INDEX_NONE && !Visited[NeighborIdx])
						{
							Visited[NeighborIdx] = true;
							Region.Add(NeighborIdx);
						}
					}
				}
				for (int32& LocalIdx : Region)
				{
					LocalIdx = Tris[LocalIdx];
				}
			}
		}
		return Regions;
	}

	// FindOverlapRegions on a mesh's UV islands. Returns mesh triangle IDs.
	TArray<TArray<int32>> FindOverlapRegions(const FDynamicMesh3& Mesh, const FDynamicMeshUVOverlay& UVOverlay, double SampleSpacing, int32 GrowRings)
	{
		const FLayoutFromOverlay FromOverlay = MakeLayoutFromOverlay(Mesh, UVOverlay);
		TArray<TArray<int32>> Regions = FindOverlapRegions(FromOverlay.Layout, SampleSpacing, GrowRings);
		for (TArray<int32>& Region : Regions)
		{
			for (int32& TID : Region)
			{
				TID = FromOverlay.TriangleIDs[TID];
			}
		}
		return Regions;
	}

	double ComputeUVArea(const FDynamicMeshUVOverlay& UVOverlay, const TArray<int32>& Triangles)
	{
		double Area = 0.0;
		for (int32 TriangleID : Triangles)
		{
			FVector2f A, B, C;
			UVOverlay.GetTriElements(TriangleID, A, B, C);
			Area += 0.5 * FMath::Abs(FVector2f::CrossProduct(B - A, C - A));
		}
		return Area;
	}

	// Patch-based UVs for one region, computed on a copy of its triangles
	struct FRegionPatchUVs
	{
		bool bValid = false;
		// Indices into ElementUVs for each region triangle
		TArray<FIndex3i> TriangleElements;
		TArray<FVector2f> ElementUVs;
	};

	FRegionPatchUVs ComputeRegionPatchUVs(const FDynamicMesh3& Mesh, const TArray<int32>& RegionTris, const FPatchBasedMeshUVGenerator& PatchSettings)
	{
		FRegionPatchUVs Result;
		FDynamicMesh3 Submesh;
		TMap<int32, int32> MeshToSubmeshVertex;
		for (int32 TriangleID : RegionTris)
		{
			const FIndex3i Triangle = Mesh.GetTriangle(TriangleID);
			FIndex3i SubTriangle;
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				if (const int32* Found = MeshToSubmeshVertex.Find(Triangle[SubIdx]))
				{
					SubTriangle[SubIdx] = *Found;
				}
				else
				{
					SubTriangle[SubIdx] = Submesh.AppendVertex(Mesh.GetVertex(Triangle[SubIdx]));
					MeshToSubmeshVertex.Add(Triangle[SubIdx], SubTriangle[SubIdx]);
				}
			}
			// Submesh triangle IDs must match the region's triangle order
			if (Submesh.AppendTriangle(SubTriangle) != Result.TriangleElements.Num())
			{
				return Result;
			}
			Result.TriangleElements.Add(FIndex3i::Invalid());
		}

		Submesh.EnableAttributes();
		FDynamicMeshUVOverlay* SubOverlay = Submesh.Attributes()->GetUVLayer(0);
		FPatchBasedMeshUVGenerator Generator = PatchSettings;
		// Group constraint IDs belong to the caller's mesh
		Generator.GroupConstraint = nullptr;
		Generator.bAutoPack = false;
		const FGeometryResult PatchResult = Generator.AutoComputeUVs(Submesh, *SubOverlay);
		// A warning means some patches failed to solve
		if (!PatchResult.HasResult() || !PatchResult.Warnings.IsEmpty())
		{
			return Result;
		}

		TMap<int32, int32> SubElementToIndex;
		for (int32 SubTriangleID = 0; SubTriangleID < Result.TriangleElements.Num(); ++SubTriangleID)
		{
			if (!SubOverlay->IsSetTriangle(SubTriangleID))
			{
				return Result;
			}
			const FIndex3i SubElements = SubOverlay->GetTriangle(SubTriangleID);
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				if (const int32* Found = SubElementToIndex.Find(SubElements[SubIdx]))
				{
					Result.TriangleElements[SubTriangleID][SubIdx] = *Found;
				}
				else
				{
					const int32 Index = Result.ElementUVs.Add(SubOverlay->GetElement(SubElements[SubIdx]));
					SubElementToIndex.Add(SubElements[SubIdx], Index);
					Result.TriangleElements[SubTriangleID][SubIdx] = Index;
				}
			}
		}
		Result.bValid = true;
		return Result;
	}
}

TArray<TArray<int32>> FindSelfOverlappingUVIslands(const FDynamicMesh3& Mesh, const FDynamicMeshUVOverlay& UVOverlay, double SampleSpacing)
{
	using namespace UVOverlapRepairLocals;

	return FindOverlapRegions(Mesh, UVOverlay, SampleSpacing, -1);
}

int32 SplitSelfOverlappingUVIslands(FUVElementLayout& Layout, TConstArrayView<FVector3d> VertexPositions, double SampleSpacing, int32 GrowRings)
{
	using namespace UVOverlapRepairLocals;

	const int32 NumIslands = Layout.NumIslands;
	const int32 NumElements = Layout.ElementUVs.Num();

	//
	// Step 1. Check the inputs
	//
	if (!IsValidSampleSpacing(SampleSpacing))
	{
		UE_LOGF(LogGeometry, Warning, "SplitSelfOverlappingUVIslands: SampleSpacing %g must be positive and finite. The layout is unchanged.", SampleSpacing);
		return INDEX_NONE;
	}
	// Islands are partitioned in parallel, so a triangle's elements must all be in its island
	auto FindLayoutError = [&Layout, &VertexPositions, NumElements, NumIslands]() -> const TCHAR*
	{
		if (NumIslands < 0)
		{
			return TEXT("NumIslands is negative");
		}
		if (NumIslands > NumElements)
		{
			return TEXT("NumIslands exceeds the number of elements");
		}
		if (Layout.ElementVertices.Num() != NumElements || Layout.ElementIslands.Num() != NumElements)
		{
			return TEXT("element arrays differ in length");
		}
		for (const FIndex3i& Elements : Layout.TriangleElements)
		{
			if (Elements.A < 0 || Elements.A >= NumElements || Elements.B < 0 || Elements.B >= NumElements || Elements.C < 0 || Elements.C >= NumElements)
			{
				return TEXT("a triangle has an invalid element");
			}
			const int32 Island = Layout.ElementIslands[Elements.A];
			if (Island < 0 || Island >= NumIslands || Layout.ElementIslands[Elements.B] != Island || Layout.ElementIslands[Elements.C] != Island)
			{
				return TEXT("a triangle has elements in different islands");
			}
		}
		for (int32 VID : Layout.ElementVertices)
		{
			if (VID < 0 || VID >= VertexPositions.Num())
			{
				return TEXT("an element vertex is outside VertexPositions");
			}
		}
		return nullptr;
	};
	if (const TCHAR* Error = FindLayoutError())
	{
		UE_LOGF(LogGeometry, Warning, "SplitSelfOverlappingUVIslands: invalid FUVElementLayout, %ls. The layout is unchanged.", Error);
		return INDEX_NONE;
	}

	//
	// Step 2. Group the triangles by island, in triangle order
	//
	const FItemsByGroup IslandTris = GroupTrianglesByIsland(Layout);
	auto GetIslandTris = [&IslandTris](int32 IslandIdx)
	{
		return IslandTris.Get(IslandIdx);
	};

	//
	// Step 3. Partition each island that overlaps itself, in parallel
	//
	// Index of each element within its island. Islands have disjoint elements, so parallel writes don't collide.
	TArray<int32> ElementLocalIndices;
	ElementLocalIndices.SetNumUninitialized(NumElements);

	TArray<FIslandGrid> Grids;
	Grids.SetNum(NumIslands);
	TArray<double> PartitionSizes;
	PartitionSizes.SetNumZeroed(NumIslands);
	ParallelFor(NumIslands, [&Layout, &GetIslandTris, &Grids, &PartitionSizes, SampleSpacing](int32 IslandIdx)
	{
		const TConstArrayView<int32> Tris = GetIslandTris(IslandIdx);
		if (Tris.Num() >= 2)
		{
			Grids[IslandIdx] = MakeIslandGrid(Layout, Tris, SampleSpacing, &PartitionSizes[IslandIdx]);
		}
	});
	// Islands with at least two triangles, split by size. A single triangle can't overlap itself.
	TArray<int32> SmallIslands;
	TArray<int32> LargeIslands;
	for (int32 IslandIdx = 0; IslandIdx < NumIslands; ++IslandIdx)
	{
		if (GetIslandTris(IslandIdx).Num() >= 2)
		{
			(PartitionSizes[IslandIdx] > LargeIslandSize ? LargeIslands : SmallIslands).Add(IslandIdx);
		}
	}
	// Start the largest first, to shorten the tail where one large island runs alone
	LargeIslands.Sort([&PartitionSizes](int32 IslandA, int32 IslandB) { return PartitionSizes[IslandA] > PartitionSizes[IslandB]; });

	// Part of each island triangle, or empty if the island isn't split
	TArray<TArray<int32>> IslandParts;
	IslandParts.SetNum(NumIslands);
	auto PartitionLayoutIsland = [&Layout, &VertexPositions, &GetIslandTris, &Grids, &IslandParts, &ElementLocalIndices, GrowRings](FStampBuffer& Buffer, int32 IslandIdx)
	{
		const TConstArrayView<int32> Tris = GetIslandTris(IslandIdx);
		const bool bParallel = Tris.Num() >= ParallelIslandTris;
		const EParallelForFlags IslandFlags = bParallel ? EParallelForFlags::None : EParallelForFlags::ForceSingleThread;
		FUVIslandTriangles Island;
		CopyIslandCornerUVs(Layout, Tris, IslandFlags, Island);
		const FIslandGrid& Grid = Grids[IslandIdx];
		TBitArray<> Marked;
		if (GrowRings >= 0 ? !MarkSelfOverlappingTriangles(Island, Grid, Buffer, bParallel, Marked)
			: !DoesIslandOverlapItself(Island.Num(), Grid, Buffer, [&Grid, &Island](int32 LocalIdx, FVector2d OutCorners[3]) { Grid.GetCorners(Island, LocalIdx, OutCorners); }))
		{
			return;
		}

		Island.CornerPositions.SetNumUninitialized(3 * Tris.Num());
		ParallelFor(Tris.Num(), [&Layout, &VertexPositions, &Tris, &Island](int32 LocalIdx)
		{
			const FIndex3i& Elements = Layout.TriangleElements[Tris[LocalIdx]];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				Island.CornerPositions[3 * LocalIdx + SubIdx] = VertexPositions[Layout.ElementVertices[Elements[SubIdx]]];
			}
		}, IslandFlags);
		ComputeIslandNeighbors(Layout, Tris, bParallel, ElementLocalIndices, Island);
		if (GrowRings >= 0)
		{
			IslandParts[IslandIdx] = PartitionAroundOverlaps(Island, Grid, Marked, GrowRings, Buffer);
			return;
		}
		FIslandSplitData SplitData;
		BuildIslandSplitData(Island, Grid, SplitData);
		IslandParts[IslandIdx] = PartitionIsland(SplitData, Grid, Buffer);
	};
	// The first NumLargeTasks tasks each partition large islands until none are left. The other tasks each partition one small island.
	const int32 NumLargeTasks = FMath::Min(MaxConcurrentLargeIslands, LargeIslands.Num());
	std::atomic<int32> NextLargeIsland = 0;
	TArray<FStampBuffer> Buffers;
	ParallelForWithTaskContext(Buffers, NumLargeTasks + SmallIslands.Num(), [&PartitionLayoutIsland, &SmallIslands, &LargeIslands, &NextLargeIsland, NumLargeTasks](FStampBuffer& Buffer, int32 TaskIdx)
	{
		if (TaskIdx >= NumLargeTasks)
		{
			PartitionLayoutIsland(Buffer, SmallIslands[TaskIdx - NumLargeTasks]);
			return;
		}
		for (int32 LargeIdx = NextLargeIsland++; LargeIdx < LargeIslands.Num(); LargeIdx = NextLargeIsland++)
		{
			PartitionLayoutIsland(Buffer, LargeIslands[LargeIdx]);
		}
	}, EParallelForFlags::Unbalanced);

	//
	// Step 4. Make each part an island, copying/splitting elements it shares with neighboring parts
	//
	int32 NumIslandsSplit = 0;
	// Part that keeps each original element. Islands have disjoint elements. One array serves all islands.
	TArray<int32> ElementOwnerParts;
	ElementOwnerParts.Init(INDEX_NONE, NumElements);
	for (int32 IslandIdx = 0; IslandIdx < NumIslands; ++IslandIdx)
	{
		const TArray<int32>& Parts = IslandParts[IslandIdx];
		if (Parts.IsEmpty())
		{
			continue;
		}
		++NumIslandsSplit;
		const TConstArrayView<int32> Tris = GetIslandTris(IslandIdx);
		int32 NumParts = 0;
		for (int32 Part : Parts)
		{
			NumParts = FMath::Max(NumParts, Part + 1);
		}
		TMap<FIndex2i, int32> PartElementCopies;
		for (int32 LocalIdx = 0; LocalIdx < Tris.Num(); ++LocalIdx)
		{
			const int32 Part = Parts[LocalIdx];
			const int32 PartIsland = Part == 0 ? IslandIdx : Layout.NumIslands + Part - 1;
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				int32& Element = Layout.TriangleElements[Tris[LocalIdx]][SubIdx];
				if (ElementOwnerParts[Element] == INDEX_NONE)
				{
					ElementOwnerParts[Element] = Part;
				}
				if (ElementOwnerParts[Element] == Part)
				{
					Layout.ElementIslands[Element] = PartIsland;
					continue;
				}
				const FIndex2i Key(Element, Part);
				if (const int32* Copy = PartElementCopies.Find(Key))
				{
					Element = *Copy;
					continue;
				}
				// Copy out first. Adding can reallocate the arrays.
				const FVector2f UV = Layout.ElementUVs[Element];
				const int32 VID = Layout.ElementVertices[Element];
				const int32 NewElement = Layout.ElementUVs.Add(UV);
				Layout.ElementVertices.Add(VID);
				Layout.ElementIslands.Add(PartIsland);
				PartElementCopies.Add(Key, NewElement);
				Element = NewElement;
			}
		}
		Layout.NumIslands += NumParts - 1;
	}
	return NumIslandsSplit;
}

int32 SplitSelfOverlappingUVIslands(FDynamicMesh3& Mesh, FDynamicMeshUVOverlay& UVOverlay, double SampleSpacing, int32 GrowRings)
{
	using namespace UVOverlapRepairLocals;

	FLayoutFromOverlay FromOverlay = MakeLayoutFromOverlay(Mesh, UVOverlay);
	const TArray<TArray<int32>>& Islands = FromOverlay.Islands;
	FUVElementLayout& Layout = FromOverlay.Layout;
	const TArray<int32>& LayoutTriangleIDs = FromOverlay.TriangleIDs;
	const TArray<int32>& LayoutTriangleIslands = FromOverlay.TriangleIslands;
	TArray<int32>& OverlayElements = FromOverlay.OverlayElements;
	const TBitArray<>& IsSharedByIslands = FromOverlay.IsSharedByIslands;
	TArray<FVector3d> Positions;
	Positions.SetNumZeroed(Mesh.MaxVertexID());
	for (int32 VertexID : Mesh.VertexIndicesItr())
	{
		Positions[VertexID] = Mesh.GetVertex(VertexID);
	}

	const int32 NumIslandsSplit = SplitSelfOverlappingUVIslands(Layout, Positions, SampleSpacing, GrowRings);

	// Give split islands their own copies of overlay elements they share with other islands at a vertex.
	const int32 NumSourceElements = OverlayElements.Num();
	TBitArray<> IsSplitIsland(false, Islands.Num());
	for (int32 Idx = 0; Idx < LayoutTriangleIDs.Num(); ++Idx)
	{
		if (Layout.ElementIslands[Layout.TriangleElements[Idx].A] != LayoutTriangleIslands[Idx])
		{
			IsSplitIsland[LayoutTriangleIslands[Idx]] = true;
		}
	}
	TBitArray<> NeedsOwnElement(false, NumSourceElements);
	for (int32 Idx = 0; Idx < LayoutTriangleIDs.Num(); ++Idx)
	{
		if (!IsSplitIsland[LayoutTriangleIslands[Idx]])
		{
			continue;
		}
		for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
		{
			const int32 Element = Layout.TriangleElements[Idx][SubIdx];
			if (Element < NumSourceElements && IsSharedByIslands[OverlayElements[Element]])
			{
				NeedsOwnElement[Element] = true;
			}
		}
	}
	for (int32 Element = 0; Element < NumSourceElements; ++Element)
	{
		if (NeedsOwnElement[Element])
		{
			OverlayElements[Element] = UVOverlay.AppendElement(Layout.ElementUVs[Element]);
		}
	}

	// Append the element copies as new overlay elements
	for (int32 Element = NumSourceElements; Element < Layout.ElementUVs.Num(); ++Element)
	{
		OverlayElements.Add(UVOverlay.AppendElement(Layout.ElementUVs[Element]));
	}
	for (int32 Idx = 0; Idx < LayoutTriangleIDs.Num(); ++Idx)
	{
		const FIndex3i& TriangleElements = Layout.TriangleElements[Idx];
		const FIndex3i Elements(OverlayElements[TriangleElements.A], OverlayElements[TriangleElements.B], OverlayElements[TriangleElements.C]);
		if (Elements != UVOverlay.GetTriangle(LayoutTriangleIDs[Idx]))
		{
			UVOverlay.SetTriangle(LayoutTriangleIDs[Idx], Elements);
		}
	}
	return NumIslandsSplit;
}

int32 RecomputeUVsOfSelfOverlappingIslands(FDynamicMesh3& Mesh, FDynamicMeshUVOverlay& UVOverlay, double SampleSpacing, const FPatchBasedMeshUVGenerator& PatchSettings, int32 GrowRings)
{
	using namespace UVOverlapRepairLocals;

	const TArray<TArray<int32>> Regions = FindOverlapRegions(Mesh, UVOverlay, SampleSpacing, GrowRings);
	TArray<FRegionPatchUVs> PatchUVs;
	PatchUVs.SetNum(Regions.Num());
	ParallelFor(Regions.Num(), [&Mesh, &Regions, &PatchUVs, &PatchSettings](int32 RegionIdx)
	{
		PatchUVs[RegionIdx] = ComputeRegionPatchUVs(Mesh, Regions[RegionIdx], PatchSettings);
	});

	int32 NumRelaidOut = 0;
	TArray<int32> NewElements;
	for (int32 RegionIdx = 0; RegionIdx < Regions.Num(); ++RegionIdx)
	{
		const FRegionPatchUVs& Patch = PatchUVs[RegionIdx];
		const TArray<int32>& RegionTris = Regions[RegionIdx];
		const double OldArea = ComputeUVArea(UVOverlay, RegionTris);
		double NewArea = 0.0;
		for (const FIndex3i& Elements : Patch.TriangleElements)
		{
			NewArea += Patch.bValid ? 0.5 * FMath::Abs(FVector2f::CrossProduct(Patch.ElementUVs[Elements.B] - Patch.ElementUVs[Elements.A], Patch.ElementUVs[Elements.C] - Patch.ElementUVs[Elements.A])) : 0.0;
		}
		const double AreaRatio = OldArea / NewArea;
		if (!Patch.bValid || !(AreaRatio > 0.0) || !FMath::IsFinite(AreaRatio))
		{
			continue;
		}
		const float Scale = float(FMath::Sqrt(AreaRatio));

		NewElements.Reset();
		for (const FVector2f& UV : Patch.ElementUVs)
		{
			NewElements.Add(UVOverlay.AppendElement(UV * Scale));
		}
		for (int32 Idx = 0; Idx < RegionTris.Num(); ++Idx)
		{
			const FIndex3i& Elements = Patch.TriangleElements[Idx];
			UVOverlay.SetTriangle(RegionTris[Idx], FIndex3i(NewElements[Elements.A], NewElements[Elements.B], NewElements[Elements.C]));
		}
		++NumRelaidOut;
	}

	SplitSelfOverlappingUVIslands(Mesh, UVOverlay, SampleSpacing);
	return NumRelaidOut;
}

FGuid GetUVOverlapRepairAlgorithmVersion()
{
	// Update whenever a code change in this file alters split results
	return FGuid(0x8384EBAE, 0x20D14CD0, 0xB8185994, 0x5B27852C);
}

} // namespace UE::Geometry
