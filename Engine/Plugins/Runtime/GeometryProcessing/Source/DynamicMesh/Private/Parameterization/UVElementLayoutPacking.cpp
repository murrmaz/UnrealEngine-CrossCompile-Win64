// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Parameterization/UVElementLayoutPacking.h"

#include "Async/ParallelFor.h"
#include "CompGeom/FitOrientedBox2.h"
#include "Containers/BitArray.h"
#include "Intersection/IntrTriangle2AxisAlignedBox2.h"
#include "Math/IntPoint.h"
#include "Math/UnrealMathUtility.h"
#include "OrientedBoxTypes.h"
#include "Parameterization/BoxPacking.h"
#include "Parameterization/TriangleEdgeNeighbors.h"
#include "Parameterization/UVElementLayout.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

namespace UE::Geometry
{
namespace UVElementLayoutPackingLocals
{
	// Most empty rectangles to find in one island
	constexpr int32 MaxEmptyRectsPerIsland = 16;
	// Most raster cells along each side of an island's bounds when finding empty rectangles
	constexpr int32 MaxEmptyRectCells = 64;

	// Finds the largest rectangle of empty cells at least MinSize cells on each side. Returns its area in cells, or 0 if there is none.
	// OutMin and OutSize are in cells.
	int32 FindLargestEmptyRect(const TBitArray<>& Occupied, int32 NumX, int32 NumY, FIntPoint MinSize, FIntPoint& OutMin, FIntPoint& OutSize)
	{
		// Empty run length ending at the current row, in each column
		TArray<int32, TInlineAllocator<MaxEmptyRectCells + 1>> Heights;
		Heights.SetNumZeroed(NumX);
		TArray<int32, TInlineAllocator<MaxEmptyRectCells + 1>> Stack;
		int32 BestArea = 0;
		for (int32 Y = 0; Y < NumY; ++Y)
		{
			for (int32 X = 0; X < NumX; ++X)
			{
				Heights[X] = Occupied[Y * NumX + X] ? 0 : Heights[X] + 1;
			}
			// Largest rectangle under the row's histogram of run lengths
			Stack.Reset();
			for (int32 X = 0; X <= NumX; ++X)
			{
				const int32 Height = X < NumX ? Heights[X] : 0;
				while (!Stack.IsEmpty() && Heights[Stack.Last()] >= Height)
				{
					const int32 Top = Stack.Pop(EAllowShrinking::No);
					const int32 Left = Stack.IsEmpty() ? 0 : Stack.Last() + 1;
					const int32 Area = Heights[Top] * (X - Left);
					// Every maximal empty rectangle is visited. The largest one with both sides long enough is one of them.
					if (Area > BestArea && X - Left >= MinSize.X && Heights[Top] >= MinSize.Y)
					{
						BestArea = Area;
						OutMin = FIntPoint(Left, Y - Heights[Top] + 1);
						OutSize = FIntPoint(X - Left, Heights[Top]);
					}
				}
				Stack.Add(X);
			}
		}
		return BestArea;
	}

	// Finds rectangles inside each island's bounds that its triangles don't cover, relative to the bounds' min corner.
	// Each rectangle is at least MinSide on both sides. Rasterizes each island with cells at most MinSide / 2 wide, or coarser to stay within MaxEmptyRectCells per side.
	TArray<TArray<FAxisAlignedBox2d>> FindEmptyRectsInIslands(const FUVElementLayout& Layout, TConstArrayView<FAxisAlignedBox2d> Bounds, double MinSide)
	{
		TArray<int32> TriIslands;
		TriIslands.SetNumUninitialized(Layout.TriangleElements.Num());
		TArray<double> IslandAreas;
		IslandAreas.SetNumZeroed(Layout.NumIslands);
		for (int32 TriIdx = 0; TriIdx < Layout.TriangleElements.Num(); ++TriIdx)
		{
			const FIndex3i& Elements = Layout.TriangleElements[TriIdx];
			TriIslands[TriIdx] = Layout.ElementIslands[Elements.A];
			const FVector2d A(Layout.ElementUVs[Elements.A]);
			const double Area = 0.5 * FMath::Abs(FVector2d::CrossProduct(FVector2d(Layout.ElementUVs[Elements.B]) - A, FVector2d(Layout.ElementUVs[Elements.C]) - A));
			IslandAreas[TriIslands[TriIdx]] += FMath::IsFinite(Area) ? Area : 0.0;
		}
		FItemsByGroup IslandTris;
		IslandTris.BuildChunked(TriIslands, Layout.NumIslands);

		TArray<TArray<FAxisAlignedBox2d>> EmptyRects;
		EmptyRects.SetNum(Layout.NumIslands);
		const double MinArea = MinSide * MinSide;
		ParallelFor(Layout.NumIslands, [&Layout, &Bounds, &IslandTris, &IslandAreas, &EmptyRects, MinSide, MinArea](int32 IslandIdx)
		{
			const FAxisAlignedBox2d& Box = Bounds[IslandIdx];
			// Skip boxes without room for a MinSide square. Summed triangle areas count overlapping triangles twice. Such islands can lose a hole here.
			if (Box.IsEmpty() || Box.Width() < MinSide || Box.Height() < MinSide || Box.Area() - IslandAreas[IslandIdx] < MinArea)
			{
				return;
			}
			const int32 NumX = FMath::Max(FMath::CeilToInt32(FMath::Min(Box.Width() / (0.5 * MinSide), double(MaxEmptyRectCells))), 1);
			const int32 NumY = FMath::Max(FMath::CeilToInt32(FMath::Min(Box.Height() / (0.5 * MinSide), double(MaxEmptyRectCells))), 1);
			const FVector2d CellSize(Box.Width() / NumX, Box.Height() / NumY);
			const FIntPoint MinCells(FMath::CeilToInt32(MinSide / CellSize.X), FMath::CeilToInt32(MinSide / CellSize.Y));
			TBitArray<> Occupied(false, NumX * NumY);
			for (int32 TriIdx : IslandTris.Get(IslandIdx))
			{
				const FIndex3i& Elements = Layout.TriangleElements[TriIdx];
				const FTriangle2d Tri(FVector2d(Layout.ElementUVs[Elements.A]), FVector2d(Layout.ElementUVs[Elements.B]), FVector2d(Layout.ElementUVs[Elements.C]));
				if (Tri.V[0].ContainsNaN() || Tri.V[1].ContainsNaN() || Tri.V[2].ContainsNaN())
				{
					continue;
				}
				const FVector2d TriMin = FVector2d::Min(Tri.V[0], FVector2d::Min(Tri.V[1], Tri.V[2])) - Box.Min;
				const FVector2d TriMax = FVector2d::Max(Tri.V[0], FVector2d::Max(Tri.V[1], Tri.V[2])) - Box.Min;
				const int32 X0 = FMath::Clamp(FMath::FloorToInt32(TriMin.X / CellSize.X), 0, NumX - 1);
				const int32 X1 = FMath::Clamp(FMath::FloorToInt32(TriMax.X / CellSize.X), 0, NumX - 1);
				const int32 Y0 = FMath::Clamp(FMath::FloorToInt32(TriMin.Y / CellSize.Y), 0, NumY - 1);
				const int32 Y1 = FMath::Clamp(FMath::FloorToInt32(TriMax.Y / CellSize.Y), 0, NumY - 1);
				for (int32 Y = Y0; Y <= Y1; ++Y)
				{
					for (int32 X = X0; X <= X1; ++X)
					{
						const int32 Cell = Y * NumX + X;
						const FVector2d CellMin = Box.Min + FVector2d(X * CellSize.X, Y * CellSize.Y);
						if (!Occupied[Cell] && FIntrTriangle2AxisAlignedBox2d(Tri, FAxisAlignedBox2d(CellMin, CellMin + CellSize), /*bTriangleIsOriented*/ false).Test())
						{
							Occupied[Cell] = true;
						}
					}
				}
			}
			int32 NumEmpty = 0;
			for (TConstSetBitIterator<> It(Occupied); It; ++It)
			{
				++NumEmpty;
			}
			NumEmpty = NumX * NumY - NumEmpty;
			const double CellArea = CellSize.X * CellSize.Y;
			// Stop once the empty area left can't hold a MinSide square
			while (EmptyRects[IslandIdx].Num() < MaxEmptyRectsPerIsland && NumEmpty * CellArea >= MinArea)
			{
				FIntPoint Min;
				FIntPoint Size;
				if (FindLargestEmptyRect(Occupied, NumX, NumY, MinCells, Min, Size) == 0)
				{
					break;
				}
				const FVector2d RectMin(Min.X * CellSize.X, Min.Y * CellSize.Y);
				const FVector2d RectSize(Size.X * CellSize.X, Size.Y * CellSize.Y);
				if (RectSize.X < MinSide || RectSize.Y < MinSide)
				{
					break;
				}
				EmptyRects[IslandIdx].Add(FAxisAlignedBox2d(RectMin, RectMin + RectSize));
				for (int32 Y = Min.Y; Y < Min.Y + Size.Y; ++Y)
				{
					for (int32 X = Min.X; X < Min.X + Size.X; ++X)
					{
						Occupied[Y * NumX + X] = true;
					}
				}
				NumEmpty -= Size.X * Size.Y;
			}
		}, EParallelForFlags::Unbalanced);
		return EmptyRects;
	}
} // namespace UVElementLayoutPackingLocals

TArray<FAxisAlignedBox2d> ComputeUVIslandBounds(const FUVElementLayout& Layout)
{
	TArray<FAxisAlignedBox2d> Bounds;
	Bounds.Init(FAxisAlignedBox2d::Empty(), Layout.NumIslands);
	for (int32 Element = 0; Element < Layout.ElementUVs.Num(); ++Element)
	{
		const FVector2f& UV = Layout.ElementUVs[Element];
		if (!UV.ContainsNaN())
		{
			Bounds[Layout.ElementIslands[Element]].Contain(FVector2d(UV));
		}
	}
	return Bounds;
}

void RotateUVIslandsToMinAreaBoxes(FUVElementLayout& Layout)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(RotateUVIslandsToMinAreaBoxes);

	FItemsByGroup IslandElements;
	IslandElements.BuildChunked(Layout.ElementIslands, Layout.NumIslands);
	ParallelFor(Layout.NumIslands, [&Layout, &IslandElements](int32 IslandIdx)
	{
		const TConstArrayView<int32> Elements = IslandElements.Get(IslandIdx);
		TArray<FVector2d> Points;
		Points.Reserve(Elements.Num());
		for (int32 Element : Elements)
		{
			const FVector2f& UV = Layout.ElementUVs[Element];
			if (!UV.ContainsNaN())
			{
				Points.Add(FVector2d(UV));
			}
		}
		if (Points.Num() < 3)
		{
			return;
		}
		const FOrientedBox2d Box = FitOrientedBox2PointsSampledAngles<double>(Points, EBox2FitCriteria::Area);
		for (int32 Element : Elements)
		{
			FVector2f& UV = Layout.ElementUVs[Element];
			if (!UV.ContainsNaN())
			{
				UV = FVector2f(Box.ToLocalSpace(FVector2d(UV)));
			}
		}
	}, EParallelForFlags::Unbalanced);
}

FBoxPackResult PackUVIslandsByBounds(FUVElementLayout& Layout, double Gap, double MaxSide, bool bNestInEmptySpace, bool bTryMinAreaRotation)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(PackUVIslandsByBounds);
	using namespace UVElementLayoutPackingLocals;

	if (bTryMinAreaRotation)
	{
		TArray<FVector2f> UnrotatedUVs = Layout.ElementUVs;
		RotateUVIslandsToMinAreaBoxes(Layout);
		const FBoxPackResult RotatedResult = PackUVIslandsByBounds(Layout, Gap, MaxSide, bNestInEmptySpace);
		TArray<FVector2f> RotatedUVs = MoveTemp(Layout.ElementUVs);
		Layout.ElementUVs = MoveTemp(UnrotatedUVs);
		const FBoxPackResult Result = PackUVIslandsByBounds(Layout, Gap, MaxSide, bNestInEmptySpace);
		const bool bRotatedIsBetter = RotatedResult.GapScale != Result.GapScale ? RotatedResult.GapScale > Result.GapScale
			: (RotatedResult.BoxScale != Result.BoxScale ? RotatedResult.BoxScale > Result.BoxScale : RotatedResult.DomainSize.X < Result.DomainSize.X);
		if (!bRotatedIsBetter)
		{
			return Result;
		}
		Layout.ElementUVs = MoveTemp(RotatedUVs);
		return RotatedResult;
	}

	const TArray<FAxisAlignedBox2d> Bounds = ComputeUVIslandBounds(Layout);
	// Index of each island's box in Sizes, or INDEX_NONE for islands without finite UVs
	TArray<int32> IslandBoxes;
	IslandBoxes.Init(INDEX_NONE, Bounds.Num());
	TArray<FVector2d> Sizes;
	for (int32 IslandIdx = 0; IslandIdx < Bounds.Num(); ++IslandIdx)
	{
		if (!Bounds[IslandIdx].IsEmpty())
		{
			IslandBoxes[IslandIdx] = Sizes.Add(FVector2d(Bounds[IslandIdx].Width(), Bounds[IslandIdx].Height()));
		}
	}
	// Empty rectangles inside islands, per box. Each is at least the smallest non-flat island side plus 2 * Gap on both sides.
	TArray<TArray<FAxisAlignedBox2d>> EmptyRects;
	if (bNestInEmptySpace && Sizes.Num() > 1)
	{
		const double SafeGap = FMath::IsFinite(Gap) ? FMath::Max(Gap, 0.0) : 0.0;
		double SmallestSide = TNumericLimits<double>::Max();
		for (const FVector2d& Size : Sizes)
		{
			// Leave flat islands out of the minimum side
			if (Size.GetMin() > 0.0)
			{
				SmallestSide = FMath::Min(SmallestSide, Size.GetMin());
			}
		}
		const double MinSide = SmallestSide + 2.0 * SafeGap;
		if (MinSide > 0.0)
		{
			const TArray<TArray<FAxisAlignedBox2d>> IslandEmptyRects = FindEmptyRectsInIslands(Layout, Bounds, MinSide);
			EmptyRects.SetNum(Sizes.Num());
			for (int32 IslandIdx = 0; IslandIdx < Bounds.Num(); ++IslandIdx)
			{
				if (IslandBoxes[IslandIdx] != INDEX_NONE)
				{
					EmptyRects[IslandBoxes[IslandIdx]] = IslandEmptyRects[IslandIdx];
				}
			}
		}
	}
	TArray<FVector2d> MinCorners;
	const FBoxPackResult Result = PackBoxes(Sizes, Gap, MinCorners, 1.0, MaxSide, EmptyRects);

	const double DomainSide = Result.DomainSize.X;
	ParallelFor(Layout.ElementUVs.Num(), [&Layout, &Bounds, &IslandBoxes, &MinCorners, &Result, DomainSide](int32 Element)
	{
		const int32 IslandIdx = Layout.ElementIslands[Element];
		const int32 BoxIdx = IslandBoxes[IslandIdx];
		if (BoxIdx != INDEX_NONE)
		{
			const FVector2d UV = (FVector2d(Layout.ElementUVs[Element]) - Bounds[IslandIdx].Min) * Result.BoxScale + MinCorners[BoxIdx];
			Layout.ElementUVs[Element] = DomainSide > 0.0 ? FVector2f(UV / DomainSide) : FVector2f::ZeroVector;
		}
	});
	return Result;
}

FGuid GetUVElementLayoutPackingAlgorithmVersion()
{
	// Update whenever a code change in this file alters packing or rotation results
	const FGuid LocalVersion(0x648E850F, 0x8A1540EA, 0x8B048C09, 0xAAC0430D);
	return FGuid::Combine(LocalVersion, BoxPackingAlgorithmVersion);
}
} // namespace UE::Geometry
