// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Parameterization/PatchBoxUVLayout.h"

#include "Algo/Unique.h"
#include "Async/ParallelFor.h"
#include "Async/ParallelTransformReduce.h"
#include "BoxTypes.h"
#include "Containers/Map.h"
#include "GeometryBase.h"
#include "Math/IntPoint.h"
#include "Math/IntVector.h"
#include "Math/UnrealMathUtility.h"
#include "Parameterization/MeshRegionGraph.h"
#include "Parameterization/TriangleEdgeNeighbors.h"
#include "Parameterization/UVElementLayout.h"
#include "Parameterization/UVOverlapRepair.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Templates/Function.h"
#include "Util/ParallelDisjointSet.h"
#include "VectorTypes.h"
#include "VectorUtil.h"

namespace UE::Geometry
{
namespace PatchBoxUVLayoutLocals
{
	// Triangles are sorted into one bucket per box face. Buckets 0-2 are for the -X/-Y/-Z faces, and 3-5 for the +X/+Y/+Z faces.
	constexpr int32 NumBoxFaces = 6;
	constexpr int8 PlusZBucket = 5;

	// Returns the axis a box face is perpendicular to
	int32 GetBoxFaceAxis(int32 Bucket)
	{
		return Bucket % 3;
	}

	// Returns 1 if a box face points along its axis, and -1 if against it
	double GetBoxFaceSign(int32 Bucket)
	{
		return Bucket >= 3 ? 1.0 : -1.0;
	}

	// Returns the bucket of the box face nearest a direction
	int8 GetNearestBoxFace(const FVector3d& Direction)
	{
		const int32 MajorAxis = MaxAbsElementIndex(Direction);
		return static_cast<int8>(Direction[MajorAxis] >= 0.0 ? MajorAxis + 3 : MajorAxis);
	}

	int32 FindPatchRoot(TArray<int32>& Parents, int32 Patch)
	{
		while (Parents[Patch] != Patch)
		{
			Parents[Patch] = Parents[Parents[Patch]];
			Patch = Parents[Patch];
		}
		return Patch;
	}

	// Returns a task count for ParallelTransformReduce that depends only on Num, to keep sums independent of the thread count
	int32 GetNumReduceTasks(int32 Num)
	{
		return FMath::Clamp(Num / 65536, 1, 256);
	}

	// Stats of a patch or merged region
	struct FRegionStats
	{
		int8 Bucket = 0;
		int32 NumTris = 0;
		FAxisAlignedBox3d Bounds = FAxisAlignedBox3d::Empty();
		double Area = 0.0;
		// Area outside MaxMergeAngleDeg of each box face, to test a merge into any neighbor
		double MisfitAreas[NumBoxFaces] = {};
		// Area more than MaxSteepAngleDeg from each box face
		double SteepAreas[NumBoxFaces] = {};

		// Adds another region's triangles to these stats. Leaves Bucket unchanged.
		void Add(const FRegionStats& Other)
		{
			NumTris += Other.NumTris;
			Bounds.Contain(Other.Bounds);
			Area += Other.Area;
			for (int32 Face = 0; Face < NumBoxFaces; ++Face)
			{
				MisfitAreas[Face] += Other.MisfitAreas[Face];
				SteepAreas[Face] += Other.SteepAreas[Face];
			}
		}
	};

	// Largest angle, in degrees, between a triangle's normal and a box face for the triangle to fit that face.
	// A triangle always fits its nearest box face, which is at most about 55 degrees from its normal.
	constexpr double MaxMergeAngleDeg = 75.0;

	// Largest fraction of a merged region's area that doesn't fit its box face
	constexpr double MaxMisfitAreaFraction = 0.05;

	// Angle from a box face, in degrees, past which a triangle projects to a sliver
	constexpr double MaxSteepAngleDeg = 88.0;

	// A triangle is treated as having 'no normal' if its area is under MinNormalAreaTexels square texels and its height above its longest edge is under MinNormalThinness of that edge's length.
	// Such a triangle covers almost no texels, and rounding error can flip its normal.
	constexpr double MinNormalAreaTexels = 1e-4;
	constexpr double MinNormalThinness = 1e-3;

	// Bucket of triangles with no normal. Patches of any box face can include them.
	constexpr int8 AnyBucket = -1;

	// Width of the cube cells that split the work, in texels. Regions and islands can cross cell faces.
	constexpr double CellSizeTexels = 64.0;

	// Largest input extent, in texels. Keeps cell coordinates within int32.
	constexpr double MaxExtentTexels = CellSizeTexels * 1024.0 * 1024.0 * 1024.0;

	// Spacing of the points where island self-overlap is tested
	constexpr double OverlapSampleSpacingTexels = 0.25;
	// Rings of neighbors around self-overlapping triangles that are split along with them
	constexpr int32 OverlapSplitGrowRings = 8;

	// The input mesh, with per-triangle data computed once for all passes
	struct FLayoutMesh
	{
		TConstArrayView<FIndex3i> Triangles;
		TConstArrayView<FVector3d> Positions;
		// Unit normal of each triangle, or zero if it has none
		TArray<FVector3d> TriNormals;
		TArray<double> TriAreas;
		// Bucket of each triangle's nearest box face, or AnyBucket
		TArray<int8> TriBuckets;
		TArray<int32> TriCells;
		FItemsByGroup CellTris;
		// Triangle across each edge, or INDEX_NONE
		TArray<FIndex3i> TriNeighbors;
		const double MinFaceDot = FMath::Cos(FMath::DegreesToRadians(MaxMergeAngleDeg));
		const double MaxSteepFaceDot = FMath::Cos(FMath::DegreesToRadians(MaxSteepAngleDeg));

		// A triangle's nearest box face always fits. Triangles with no normal fit any face.
		bool IsWithinMergeAngle(int32 TID, int32 Bucket) const
		{
			const FVector3d& Normal = TriNormals[TID];
			return TriBuckets[TID] == Bucket || Normal.IsZero() || Normal[GetBoxFaceAxis(Bucket)] * GetBoxFaceSign(Bucket) >= MinFaceDot;
		}

		// Triangles with no normal are never steep
		bool IsSteep(int32 TID, int32 Bucket) const
		{
			const FVector3d& Normal = TriNormals[TID];
			return !Normal.IsZero() && Normal[GetBoxFaceAxis(Bucket)] * GetBoxFaceSign(Bucket) < MaxSteepFaceDot;
		}
	};

	FAxisAlignedBox3d ComputeFiniteBounds(TConstArrayView<FIndex3i> Triangles, TConstArrayView<FVector3d> Positions)
	{
		const int32 NumTris = Triangles.Num();
		const FAxisAlignedBox3d Bounds = ParallelTransformReduce(NumTris, FAxisAlignedBox3d::Empty(),
			[&Triangles, &Positions](int32 TID)
			{
				FAxisAlignedBox3d TriBounds = FAxisAlignedBox3d::Empty();
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const FVector3d& Position = Positions[Triangles[TID][SubIdx]];
					if (!Position.ContainsNaN())
					{
						TriBounds.Contain(Position);
					}
				}
				return TriBounds;
			},
			[](const FAxisAlignedBox3d& BoundsA, const FAxisAlignedBox3d& BoundsB)
			{
				FAxisAlignedBox3d Both = BoundsA;
				Both.Contain(BoundsB);
				return Both;
			}, GetNumReduceTasks(NumTris));
		return Bounds.IsEmpty() ? FAxisAlignedBox3d(FVector3d::Zero(), FVector3d::Zero()) : Bounds;
	}

	// Sets each triangle's normal, area, box face and cell
	void ClassifyTriangles(FLayoutMesh& Mesh, const FVector3d& BoundsMin, double TexelSize)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		const double InvCellSize = 1.0 / (CellSizeTexels * TexelSize);
		Mesh.TriNormals.SetNumUninitialized(NumTris);
		Mesh.TriAreas.SetNumUninitialized(NumTris);
		Mesh.TriBuckets.SetNumUninitialized(NumTris);
		TArray<FIntVector> TriCellCoords;
		TriCellCoords.SetNumUninitialized(NumTris);
		const double MinNormalArea = MinNormalAreaTexels * TexelSize * TexelSize;
		ParallelFor(NumTris, [&Mesh, &TriCellCoords, BoundsMin, InvCellSize, MinNormalArea](int32 TID)
		{
			const FIndex3i& Triangle = Mesh.Triangles[TID];
			const FVector3d& A = Mesh.Positions[Triangle.A];
			const FVector3d& B = Mesh.Positions[Triangle.B];
			const FVector3d& C = Mesh.Positions[Triangle.C];
			// Give a triangle with a non-finite corner or an overflowing centroid no area, and put it in the cell at the bounds minimum
			double Area = 0.0;
			FVector3d Normal = FVector3d::Zero();
			FVector3d Centroid = FVector3d::Zero();
			if (!A.ContainsNaN() && !B.ContainsNaN() && !C.ContainsNaN())
			{
				Centroid = (A + B + C) / 3.0 - BoundsMin;
				if (Centroid.ContainsNaN())
				{
					Centroid = FVector3d::Zero();
				}
				else
				{
					Normal = VectorUtil::NormalArea(A, B, C, Area);
				}
			}
			// Height above the longest edge is 2 * Area / edge length
			if (Area < MinNormalArea && 2.0 * Area < MinNormalThinness * FMath::Max3(FVector3d::DistSquared(A, B), FVector3d::DistSquared(B, C), FVector3d::DistSquared(C, A)))
			{
				Normal = FVector3d::Zero();
			}
			Mesh.TriNormals[TID] = Normal;
			Mesh.TriAreas[TID] = Area;
			TriCellCoords[TID] = FIntVector(FMath::FloorToInt32(Centroid.X * InvCellSize), FMath::FloorToInt32(Centroid.Y * InvCellSize), FMath::FloorToInt32(Centroid.Z * InvCellSize));
			Mesh.TriBuckets[TID] = Normal.IsZero() ? AnyBucket : GetNearestBoxFace(Normal);
		});

		// Number the occupied cells in order of first use
		Mesh.TriCells.SetNumUninitialized(NumTris);
		TMap<FIntVector, int32> CellIndices;
		int32 LastCell = INDEX_NONE;
		for (int32 TID = 0; TID < NumTris; ++TID)
		{
			// Consecutive triangles usually share a cell
			if (LastCell == INDEX_NONE || TriCellCoords[TID] != TriCellCoords[TID - 1])
			{
				LastCell = CellIndices.FindOrAdd(TriCellCoords[TID], CellIndices.Num());
			}
			Mesh.TriCells[TID] = LastCell;
		}
		Mesh.CellTris.BuildChunked(Mesh.TriCells, CellIndices.Num());
	}

	// Floods patches of one box face within each cell. Sets each triangle's patch and returns each patch's stats.
	TArray<FRegionStats> FloodCellPatches(const FLayoutMesh& Mesh, TArray<int32>& OutTriRegions)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		const int32 NumCells = Mesh.CellTris.NumGroups();
		OutTriRegions.SetNumUninitialized(NumTris);
		TArray<TArray<FRegionStats>> CellPatches;
		CellPatches.SetNum(NumCells);
		ParallelFor(NumCells, [&Mesh, &OutTriRegions, &CellPatches](int32 CellIdx)
		{
			TConstArrayView<int32> Tris = Mesh.CellTris.Get(CellIdx);
			for (int32 TID : Tris)
			{
				OutTriRegions[TID] = INDEX_NONE;
			}
			TArray<FRegionStats>& Patches = CellPatches[CellIdx];
			TArray<int32> Stack;
			// Seed patches from triangles with a box face first, then from triangles with no normal that are still unassigned
			TArray<int32> Seeds;
			Seeds.Reserve(Tris.Num());
			for (int32 TID : Tris)
			{
				if (Mesh.TriBuckets[TID] != AnyBucket)
				{
					Seeds.Add(TID);
				}
			}
			for (int32 TID : Tris)
			{
				if (Mesh.TriBuckets[TID] == AnyBucket)
				{
					Seeds.Add(TID);
				}
			}
			for (int32 SeedTID : Seeds)
			{
				if (OutTriRegions[SeedTID] != INDEX_NONE)
				{
					continue;
				}
				const int32 PatchIdx = Patches.Num();
				FRegionStats& Patch = Patches.AddDefaulted_GetRef();
				// An unassigned seed with no normal isn't connected to any triangle with a box face in the cell. Start a +Z patch from it.
				Patch.Bucket = Mesh.TriBuckets[SeedTID] == AnyBucket ? PlusZBucket : Mesh.TriBuckets[SeedTID];
				OutTriRegions[SeedTID] = PatchIdx;
				Stack.Add(SeedTID);
				while (!Stack.IsEmpty())
				{
					const int32 TID = Stack.Pop(EAllowShrinking::No);
					++Patch.NumTris;
					Patch.Area += Mesh.TriAreas[TID];
					for (int32 Bucket = 0; Bucket < NumBoxFaces; ++Bucket)
					{
						if (!Mesh.IsWithinMergeAngle(TID, Bucket))
						{
							Patch.MisfitAreas[Bucket] += Mesh.TriAreas[TID];
						}
						if (Mesh.IsSteep(TID, Bucket))
						{
							Patch.SteepAreas[Bucket] += Mesh.TriAreas[TID];
						}
					}
					for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
					{
						const FVector3d& Position = Mesh.Positions[Mesh.Triangles[TID][SubIdx]];
						if (!Position.ContainsNaN())
						{
							Patch.Bounds.Contain(Position);
						}
					}
					for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
					{
						const int32 NeighborTID = Mesh.TriNeighbors[TID][SubIdx];
						// Compare cells first. A neighbor in another cell is being written by that cell's thread.
						if (NeighborTID != INDEX_NONE && Mesh.TriCells[NeighborTID] == CellIdx && OutTriRegions[NeighborTID] == INDEX_NONE && (Mesh.TriBuckets[NeighborTID] == Patch.Bucket || Mesh.TriBuckets[NeighborTID] == AnyBucket))
						{
							OutTriRegions[NeighborTID] = PatchIdx;
							Stack.Add(NeighborTID);
						}
					}
				}
			}
		}, EParallelForFlags::Unbalanced);

		// Make patch indices unique across cells
		TArray<int32> CellPatchStarts;
		CellPatchStarts.SetNumUninitialized(NumCells + 1);
		CellPatchStarts[0] = 0;
		for (int32 CellIdx = 0; CellIdx < NumCells; ++CellIdx)
		{
			CellPatchStarts[CellIdx + 1] = CellPatchStarts[CellIdx] + CellPatches[CellIdx].Num();
		}
		const int32 NumPatches = CellPatchStarts[NumCells];
		TArray<FRegionStats> PatchStats;
		PatchStats.Reserve(NumPatches);
		for (TArray<FRegionStats>& Patches : CellPatches)
		{
			PatchStats.Append(MoveTemp(Patches));
		}
		CellPatches.Empty();
		ParallelFor(NumTris, [&Mesh, &OutTriRegions, &CellPatchStarts](int32 TID)
		{
			OutTriRegions[TID] += CellPatchStarts[Mesh.TriCells[TID]];
		});
		return PatchStats;
	}

	// Merges patches into regions across cells, and replaces each triangle's patch with its region.
	// Merges regions smaller than FreeMergeMaxExtent across into a neighbor regardless of angle. OutRegionOrigins is each region's min corner.
	void MergePatchesIntoRegions(const FLayoutMesh& Mesh, TArray<FRegionStats>& PatchStats, double FreeMergeMaxExtent, const FVector3d& BoundsMin,
		TArray<int32>& InOutTriRegions, TArray<int8>& OutRegionBuckets, TArray<FVector3d>& OutRegionOrigins)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		const int32 NumPatches = PatchStats.Num();
		// Pairs of neighboring patches, as (smaller, larger) patch index, each listed once
		TArray<FIntPoint> PatchPairs;
		{
			TArray<TArray<FIntPoint>> TaskPairs;
			ParallelForWithTaskContext(TaskPairs, NumTris, [&Mesh, &InOutTriRegions](TArray<FIntPoint>& Pairs, int32 TID)
			{
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborTID = Mesh.TriNeighbors[TID][SubIdx];
					if (NeighborTID > TID && InOutTriRegions[NeighborTID] != InOutTriRegions[TID])
					{
						Pairs.Add(FIntPoint(FMath::Min(InOutTriRegions[TID], InOutTriRegions[NeighborTID]), FMath::Max(InOutTriRegions[TID], InOutTriRegions[NeighborTID])));
					}
				}
			});
			for (TArray<FIntPoint>& Pairs : TaskPairs)
			{
				PatchPairs.Append(MoveTemp(Pairs));
			}
			PatchPairs.Sort([](const FIntPoint& A, const FIntPoint& B) { return A.X < B.X || (A.X == B.X && A.Y < B.Y); });
			PatchPairs.SetNum(Algo::Unique(PatchPairs));
		}
		TArray<int32> PatchParents;
		PatchParents.SetNumUninitialized(NumPatches);
		for (int32 PatchIdx = 0; PatchIdx < NumPatches; ++PatchIdx)
		{
			PatchParents[PatchIdx] = PatchIdx;
		}
		// Neighboring patches of each root patch
		TArray<TArray<int32>> RootNeighbors;
		RootNeighbors.SetNum(NumPatches);
		for (const FIntPoint& Pair : PatchPairs)
		{
			RootNeighbors[Pair.X].Add(Pair.Y);
			RootNeighbors[Pair.Y].Add(Pair.X);
		}
		// Merges FromRoot into ToRoot. The merged region uses ToRoot's box face.
		auto MergeInto = [&PatchParents, &PatchStats, &RootNeighbors](int32 FromRoot, int32 ToRoot)
		{
			PatchParents[FromRoot] = ToRoot;
			PatchStats[ToRoot].Add(PatchStats[FromRoot]);
			RootNeighbors[ToRoot].Append(MoveTemp(RootNeighbors[FromRoot]));
		};
		// Joins neighboring regions with the same box face. Keeps the smaller index as the root. The result doesn't depend on the order of joins.
		auto JoinSameFaces = [&PatchPairs, &PatchParents, &PatchStats, &MergeInto]()
		{
			for (const FIntPoint& Pair : PatchPairs)
			{
				const int32 RootA = FindPatchRoot(PatchParents, Pair.X);
				const int32 RootB = FindPatchRoot(PatchParents, Pair.Y);
				if (RootA != RootB && PatchStats[RootA].Bucket == PatchStats[RootB].Bucket)
				{
					MergeInto(FMath::Max(RootA, RootB), FMath::Min(RootA, RootB));
				}
			}
		};
		// Merges regions smallest first into their neighbor with the most triangles that CanMerge accepts, until none merge
		auto MergeSmallRegions = [&PatchParents, &PatchStats, &RootNeighbors, &MergeInto, NumPatches](TFunctionRef<bool(int32 SmallRoot, int32 NbrRoot)> CanMerge)
		{
			bool bMerged = true;
			while (bMerged)
			{
				bMerged = false;
				TArray<int32> Roots;
				for (int32 PatchIdx = 0; PatchIdx < NumPatches; ++PatchIdx)
				{
					if (PatchParents[PatchIdx] == PatchIdx)
					{
						Roots.Add(PatchIdx);
					}
				}
				Roots.Sort([&PatchStats](int32 A, int32 B) { return PatchStats[A].NumTris < PatchStats[B].NumTris || (PatchStats[A].NumTris == PatchStats[B].NumTris && A < B); });
				for (int32 SmallRoot : Roots)
				{
					if (PatchParents[SmallRoot] != SmallRoot)
					{
						continue;
					}
					// The list can hold merged patches and repeats. Replace each entry with its root and remove repeats.
					TArray<int32>& Neighbors = RootNeighbors[SmallRoot];
					for (int32& Neighbor : Neighbors)
					{
						Neighbor = FindPatchRoot(PatchParents, Neighbor);
					}
					Neighbors.Sort();
					Neighbors.SetNum(Algo::Unique(Neighbors));
					Neighbors.RemoveSingle(SmallRoot);
					int32 BestRoot = INDEX_NONE;
					for (int32 NbrRoot : Neighbors)
					{
						const bool bLarger = BestRoot == INDEX_NONE || PatchStats[NbrRoot].NumTris > PatchStats[BestRoot].NumTris
							|| (PatchStats[NbrRoot].NumTris == PatchStats[BestRoot].NumTris && NbrRoot < BestRoot);
						if (bLarger && CanMerge(SmallRoot, NbrRoot))
						{
							BestRoot = NbrRoot;
						}
					}
					if (BestRoot != INDEX_NONE)
					{
						MergeInto(SmallRoot, BestRoot);
						bMerged = true;
					}
				}
			}
		};

		// Join same-face neighbors first, including patches split at cell faces
		JoinSameFaces();
		// Merge small regions into neighbors within the misfit budget. A small patch outside the merge angle can be merged into a large region that stays mostly within it.
		MergeSmallRegions([&PatchStats](int32 SmallRoot, int32 NbrRoot)
		{
			const int32 NbrBucket = PatchStats[NbrRoot].Bucket;
			const FRegionStats& Small = PatchStats[SmallRoot];
			const FRegionStats& Nbr = PatchStats[NbrRoot];
			if (Small.SteepAreas[NbrBucket] + Nbr.SteepAreas[NbrBucket] > 0.0)
			{
				return false;
			}
			return Small.MisfitAreas[NbrBucket] + Nbr.MisfitAreas[NbrBucket] <= MaxMisfitAreaFraction * (Small.Area + Nbr.Area);
		});
		// The misfit merges can make same-face regions neighbors. Join them.
		JoinSameFaces();
		if (FreeMergeMaxExtent > 0.0)
		{
			MergeSmallRegions([&PatchStats, FreeMergeMaxExtent](int32 SmallRoot, int32 NbrRoot) { return PatchStats[SmallRoot].Bounds.MaxDim() < FreeMergeMaxExtent; });
			JoinSameFaces();
		}
		RootNeighbors.Empty();

		// Number the regions in order of their roots
		TArray<int32> RootRegions;
		RootRegions.Init(INDEX_NONE, NumPatches);
		for (int32 PatchIdx = 0; PatchIdx < NumPatches; ++PatchIdx)
		{
			PatchParents[PatchIdx] = FindPatchRoot(PatchParents, PatchIdx);
			if (PatchParents[PatchIdx] == PatchIdx)
			{
				RootRegions[PatchIdx] = OutRegionBuckets.Add(PatchStats[PatchIdx].Bucket);
				// Measure UVs from the region's min corner to keep them small
				OutRegionOrigins.Add(PatchStats[PatchIdx].Bounds.IsEmpty() ? BoundsMin : PatchStats[PatchIdx].Bounds.Min);
			}
		}
		ParallelFor(NumTris, [&InOutTriRegions, &PatchParents, &RootRegions](int32 TID)
		{
			InOutTriRegions[TID] = RootRegions[PatchParents[InOutTriRegions[TID]]];
		});
	}

	// Moves border triangles to the neighboring region most of their edges touch, if they fit its box face. Each cell moves only its own triangles.
	void OptimizeRegionBorders(const FLayoutMesh& Mesh, const TArray<int8>& RegionBuckets, TArray<int32>& InOutTriRegions)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		// Index of each triangle within its cell
		TArray<int32> TriLocalIndex;
		TriLocalIndex.SetNumUninitialized(NumTris);
		ParallelFor(Mesh.CellTris.NumGroups(), [&Mesh, &TriLocalIndex](int32 CellIdx)
		{
			TConstArrayView<int32> Tris = Mesh.CellTris.Get(CellIdx);
			for (int32 LocalIdx = 0; LocalIdx < Tris.Num(); ++LocalIdx)
			{
				TriLocalIndex[Tris[LocalIdx]] = LocalIdx;
			}
		});
		ParallelFor(Mesh.CellTris.NumGroups(), [&Mesh, &TriLocalIndex, &InOutTriRegions, &RegionBuckets](int32 CellIdx)
		{
			TConstArrayView<int32> Tris = Mesh.CellTris.Get(CellIdx);
			const int32 NumLocal = Tris.Num();
			TArray<FIndex3i> LocalNeighbors;
			LocalNeighbors.SetNumUninitialized(NumLocal);
			for (int32 LocalIdx = 0; LocalIdx < NumLocal; ++LocalIdx)
			{
				for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
				{
					const int32 NeighborTID = Mesh.TriNeighbors[Tris[LocalIdx]][SubIdx];
					LocalNeighbors[LocalIdx][SubIdx] = NeighborTID != INDEX_NONE && Mesh.TriCells[NeighborTID] == CellIdx ? TriLocalIndex[NeighborTID] : INDEX_NONE;
				}
			}
			// The cell's triangles of each region
			TMap<int32, int32> RegionSets;
			TArray<TArray<int32>> Sets;
			TArray<int32> SetRegions;
			for (int32 LocalIdx = 0; LocalIdx < NumLocal; ++LocalIdx)
			{
				const int32 RegionIdx = InOutTriRegions[Tris[LocalIdx]];
				const int32* SetIdx = RegionSets.Find(RegionIdx);
				if (!SetIdx)
				{
					SetIdx = &RegionSets.Add(RegionIdx, Sets.Num());
					Sets.AddDefaulted();
					SetRegions.Add(RegionIdx);
				}
				Sets[*SetIdx].Add(LocalIdx);
			}
			if (Sets.Num() < 2)
			{
				return;
			}
			FMeshRegionGraph RegionGraph;
			RegionGraph.BuildFromTriangleSets(NumLocal, [&LocalNeighbors](int32 LocalIdx) { return LocalNeighbors[LocalIdx]; }, Sets, [&SetRegions](int32 SetIdx) { return SetRegions[SetIdx]; });
			RegionGraph.OptimizeBorders(25, [&Mesh, &RegionGraph, &RegionBuckets, &Tris](int32 LocalIdx, int32 ToRgnIdx)
			{
				const int32 ToBucket = RegionBuckets[RegionGraph.GetExternalID(ToRgnIdx)];
				return Mesh.IsWithinMergeAngle(Tris[LocalIdx], ToBucket) && !Mesh.IsSteep(Tris[LocalIdx], ToBucket);
			});
			for (int32 GraphRegion = 0; GraphRegion < RegionGraph.MaxRegionIndex(); ++GraphRegion)
			{
				if (RegionGraph.IsRegion(GraphRegion))
				{
					for (int32 LocalIdx : RegionGraph.GetRegionTris(GraphRegion))
					{
						InOutTriRegions[Tris[LocalIdx]] = RegionGraph.GetExternalID(GraphRegion);
					}
				}
			}
		}, EParallelForFlags::Unbalanced);
	}

	// Sums the triangles' area, and the area stretched more than 2x by projecting it onto its region's box face
	void MeasureStretch(const FLayoutMesh& Mesh, const TArray<int8>& RegionBuckets, const TArray<int32>& TriRegions, double& OutArea, double& OutStretchedArea)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		// Stretch along the projection direction is 1 / |cos| of the angle to the box face
		constexpr double StretchedFaceDot = 0.5;
		const FVector2d Sums = ParallelTransformReduce(NumTris, FVector2d::Zero(),
			[&Mesh, &RegionBuckets, &TriRegions](int32 TID)
			{
				const bool bStretched = !Mesh.TriNormals[TID].IsZero() && FMath::Abs(Mesh.TriNormals[TID][GetBoxFaceAxis(RegionBuckets[TriRegions[TID]])]) < StretchedFaceDot;
				return FVector2d(Mesh.TriAreas[TID], bStretched ? Mesh.TriAreas[TID] : 0.0);
			},
			[](const FVector2d& SumsA, const FVector2d& SumsB) { return SumsA + SumsB; }, GetNumReduceTasks(NumTris));
		OutArea = Sums.X;
		OutStretchedArea = Sums.Y;
	}

	// Joins neighboring triangles of one region, and their corners on each shared vertex
	void JoinRegionEdges(const FLayoutMesh& Mesh, const TArray<int32>& TriRegions, FParallelDisjointSet& OutTriSets, FParallelDisjointSet& OutCornerSets)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		OutTriSets.Init(NumTris);
		OutCornerSets.Init(3 * NumTris);
		ParallelFor(NumTris, [&Mesh, &TriRegions, &OutTriSets, &OutCornerSets](int32 TID)
		{
			const FIndex3i& Triangle = Mesh.Triangles[TID];
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				const int32 NeighborTID = Mesh.TriNeighbors[TID][SubIdx];
				if (NeighborTID > TID && TriRegions[NeighborTID] == TriRegions[TID])
				{
					const FIndex3i& NeighborTriangle = Mesh.Triangles[NeighborTID];
					const int32 NextSubIdx = (SubIdx + 1) % 3;
					OutTriSets.Union(TID, NeighborTID);
					OutCornerSets.Union(3 * TID + SubIdx, 3 * NeighborTID + NeighborTriangle.IndexOf(Triangle[SubIdx]));
					OutCornerSets.Union(3 * TID + NextSubIdx, 3 * NeighborTID + NeighborTriangle.IndexOf(Triangle[NextSubIdx]));
				}
			}
		});
	}

	// Makes one UV element per corner set by projecting its region onto the region's box face
	void MakeRegionElements(const FLayoutMesh& Mesh, const TArray<int32>& TriRegions, const TArray<int8>& RegionBuckets, const TArray<FVector3d>& RegionOrigins, double InvTexelSize,
		FParallelDisjointSet& CornerSets, const TArray<int32>& TriIslands, FUVElementLayout& Out)
	{
		const int32 NumTris = Mesh.Triangles.Num();
		TArray<int32> CornerElements;
		const int32 NumElements = CornerSets.NumberSets([](int32) { return true; }, CornerElements);
		Out.TriangleElements.SetNumUninitialized(NumTris);
		Out.ElementUVs.SetNumUninitialized(NumElements);
		Out.ElementVertices.SetNumUninitialized(NumElements);
		Out.ElementIslands.SetNumUninitialized(NumElements);
		ParallelFor(NumTris, [&Mesh, &TriRegions, &RegionBuckets, &RegionOrigins, &CornerSets, &CornerElements, &TriIslands, &Out, InvTexelSize](int32 TID)
		{
			constexpr int32 Minor1s[3] = { 1, 0, 0 };
			constexpr int32 Minor2s[3] = { 2, 2, 1 };
			// Signs keep each box face's UVs wound like its triangles seen from outside
			constexpr double Minor1Flip[3] = { -1.0, 1.0, 1.0 };
			constexpr double Minor2Flip[3] = { -1.0, -1.0, 1.0 };
			const int32 RegionIdx = TriRegions[TID];
			const int32 Bucket = RegionBuckets[RegionIdx];
			const int32 MajorAxis = GetBoxFaceAxis(Bucket);
			const double MajorAxisSign = GetBoxFaceSign(Bucket);
			const double Minor1Scale = MajorAxisSign * Minor1Flip[MajorAxis] * InvTexelSize;
			const double Minor2Scale = Minor2Flip[MajorAxis] * InvTexelSize;
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				const int32 Corner = 3 * TID + SubIdx;
				const int32 Element = CornerElements[Corner];
				Out.TriangleElements[TID][SubIdx] = Element;
				// Write each element once, from the root of its corner set
				if (CornerSets.Find(Corner) == Corner)
				{
					const int32 VID = Mesh.Triangles[TID][SubIdx];
					const FVector3d Position = Mesh.Positions[VID] - RegionOrigins[RegionIdx];
					Out.ElementVertices[Element] = VID;
					Out.ElementUVs[Element] = FVector2f(float(Position[Minor1s[MajorAxis]] * Minor1Scale), float(Position[Minor2s[MajorAxis]] * Minor2Scale));
					Out.ElementIslands[Element] = TriIslands[TID];
				}
			}
		});
	}

} // namespace PatchBoxUVLayoutLocals

FGuid GetPatchBoxUVLayoutAlgorithmVersion()
{
	// Update whenever a code change in this file alters layout results
	const FGuid LocalVersion(0x19E14193, 0x446D4C08, 0xBEA7AE9D, 0x2A5ED129);
	return FGuid::Combine(LocalVersion, GetUVOverlapRepairAlgorithmVersion());
}

void ComputePatchBoxUVLayout(TConstArrayView<FIndex3i> Triangles, TConstArrayView<FVector3d> Positions, const FPatchBoxUVLayoutSettings& Settings, FUVElementLayout& Out, FPatchBoxUVLayoutStats* OutStats)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(ComputePatchBoxUVLayout);
	using namespace PatchBoxUVLayoutLocals;
	Out = FUVElementLayout();
	if (OutStats)
	{
		*OutStats = FPatchBoxUVLayoutStats();
	}
	const int32 NumTris = Triangles.Num();
	if (NumTris == 0)
	{
		return;
	}
	const FAxisAlignedBox3d InputBounds = ComputeFiniteBounds(Triangles, Positions);
	const FVector3d BoundsMin = InputBounds.Min;
	const double MinTexelSize = FMath::Max(InputBounds.MaxDim() / MaxExtentTexels, FMathd::ZeroTolerance);
	double TexelSize = Settings.TexelSize;
	if (!FMath::IsFinite(TexelSize) || TexelSize < MinTexelSize)
	{
		UE_LOGF(LogGeometry, Warning, "ComputePatchBoxUVLayout: TexelSize %g is invalid or too small for an input %g wide. Using %g.", TexelSize, InputBounds.MaxDim(), MinTexelSize);
		TexelSize = MinTexelSize;
	}
	const double InvTexelSize = 1.0 / TexelSize;

	FLayoutMesh Mesh;
	Mesh.Triangles = Triangles;
	Mesh.Positions = Positions;
	ClassifyTriangles(Mesh, BoundsMin, TexelSize);
	Mesh.TriNeighbors = ComputeTriangleEdgeNeighbors(Triangles, Positions.Num(), true);

	// Region of each triangle. Patches start as the regions.
	TArray<int32> TriRegions;
	TArray<FRegionStats> PatchStats = FloodCellPatches(Mesh, TriRegions);
	TArray<int8> RegionBuckets;
	TArray<FVector3d> RegionOrigins;
	MergePatchesIntoRegions(Mesh, PatchStats, FMath::Max(Settings.FreeMergeMaxExtentTexels, 0.0) * TexelSize, BoundsMin, TriRegions, RegionBuckets, RegionOrigins);
	OptimizeRegionBorders(Mesh, RegionBuckets, TriRegions);

	FParallelDisjointSet TriSets;
	FParallelDisjointSet CornerSets;
	JoinRegionEdges(Mesh, TriRegions, TriSets, CornerSets);
	TArray<int32> TriIslands;
	Out.NumIslands = TriSets.NumberSets([](int32) { return true; }, TriIslands);
	MakeRegionElements(Mesh, TriRegions, RegionBuckets, RegionOrigins, InvTexelSize, CornerSets, TriIslands, Out);
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(ComputePatchBoxUVLayout_SplitOverlaps);
		SplitSelfOverlappingUVIslands(Out, Positions, OverlapSampleSpacingTexels, OverlapSplitGrowRings);
	}

	if (OutStats)
	{
		double Area3D = 0.0;
		double StretchedArea = 0.0;
		MeasureStretch(Mesh, RegionBuckets, TriRegions, Area3D, StretchedArea);
		OutStats->IdealSideTexels = FMath::Sqrt(Area3D) * InvTexelSize;
		OutStats->StretchedAreaFraction = Area3D > 0.0 ? StretchedArea / Area3D : 0.0;
	}
}

} // namespace UE::Geometry
