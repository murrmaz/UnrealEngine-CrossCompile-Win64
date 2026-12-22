// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Geometry/DoodleGeoStroke.h"
#include "Algo/AnyOf.h"
#include "Algo/BinarySearch.h"
#include "CircleTypes.h"
#include "Containers/Array.h"
#include "Containers/BitArray.h"
#include "Containers/Map.h"
#include "LineTypes.h"
#include "Math/Box2D.h"
#include "Math/IntPoint.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Optional.h"
#include "Polygon2.h"
#include "Templates/Function.h"
#include "Templates/UnrealTemplate.h"

namespace UE::Doodle
{
namespace Private
{
namespace
{

/** Stroke points from the first to the last, both included */
struct FStrokePointSpan
{
	int32 First = 0;
	int32 Last = 0;
};

/** Distance under which disks are considered the same */
constexpr double DiskTolerance = 1e-3;

/** Most segments a round join or cap spends per radian it turns */
constexpr double MaxRoundStepsPerRadian = 10.0;

/** Distance past a part's disks within which it still reaches something */
constexpr double StrokeReachMargin = 0.5;

/** Returns the radius of the disk at the given point */
double GetDiskRadius(const FPolylineStyle& InStyle, int32 InPointIndex)
{
	// No stroke scales means the same width everywhere
	const float StrokeScale = InStyle.StrokeScales.IsEmpty() ? 1.f : InStyle.StrokeScales[InPointIndex];
	return static_cast<double>(InStyle.BrushSize) * StrokeScale * 0.5;
}

/** Returns the opacity of the disk at the given point */
float GetDiskOpacity(const FPolylineStyle& InStyle, int32 InPointIndex)
{
	// No stroke opacities means full opacity everywhere
	return InStyle.StrokeOpacities.IsEmpty() ? 1.f : FMath::Clamp(InStyle.StrokeOpacities[InPointIndex], 0.f, 1.f);
}

/** Returns true if the two given disks are the same */
bool EqualsDisk(const Geometry::FCircle2d& InA, const Geometry::FCircle2d& InB)
{
	return InA.Center.Equals(InB.Center, DiskTolerance)
		&& FMath::IsNearlyEqual(InA.Radius, InB.Radius, DiskTolerance);
}

/** Returns true if the outer disk covers the whole inner disk */
bool ContainsDisk(const Geometry::FCircle2d& InOuter, const Geometry::FCircle2d& InInner)
{
	return FVector2d::Distance(InOuter.Center, InInner.Center) + InInner.Radius <= InOuter.Radius + DiskTolerance;
}

/** Gets the counter-clockwise angle from the source to the target vector in range [0, 2pi) */
double GetAngleCCW(const FVector2d& InSource, const FVector2d& InTarget)
{
	const double Angle = FMath::Atan2(InSource.X * InTarget.Y - InSource.Y * InTarget.X, InSource.Dot(InTarget));
	return Angle < 0.0 ? Angle + UE_DOUBLE_TWO_PI : Angle;
}

/** Arc segments per radian at the given radius */
double GetRoundStepsPerRadian(double InRadius)
{
	constexpr double StepsPerRadianMultiplier = 3.0;

	const double ArcTolerance = FMath::LogX(10.0, 2.0 + InRadius) * 0.25; // empirically derived
	const double StepAngle = 2.0 * FMath::Acos(FMath::Clamp(1.0 - ArcTolerance / InRadius, -1.0, 1.0));

	return FMath::Min(StepsPerRadianMultiplier / StepAngle, MaxRoundStepsPerRadian);
}

/** Appends the points of an arc around the disk, without its two ends. The arc turns counter-clockwise from the given direction. */
void AppendArcInterior(TArray<FVector2d>& OutPath, const Geometry::FCircle2d& InDisk, const FVector2d& InFromDirection, double InSweep)
{
	const int32 SegmentCount = FMath::Max(1, FMath::CeilToInt32(InSweep * GetRoundStepsPerRadian(InDisk.Radius)));
	const double StepAngle = InSweep / SegmentCount;

	for (int32 SegmentIndex = 1; SegmentIndex < SegmentCount; ++SegmentIndex)
	{
		double Sin, Cos;
		FMath::SinCos(&Sin, &Cos, StepAngle * SegmentIndex);

		const FVector2d Direction(InFromDirection.X * Cos - InFromDirection.Y * Sin, InFromDirection.X * Sin + InFromDirection.Y * Cos);
		OutPath.Add(InDisk.Center + Direction * InDisk.Radius);
	}
}

/** Gets the normals of the two lines that touch both disks, one on each side. The disks must not contain each other. */
void GetTangentNormals(const Geometry::FCircle2d& InSource, const Geometry::FCircle2d& InTarget, FVector2d& OutRight, FVector2d& OutLeft)
{
	const FVector2d Delta = InTarget.Center - InSource.Center;
	const double InvDistance = 1.0 / Delta.Length();

	const FVector2d Direction = Delta * InvDistance;
	const FVector2d Right(Direction.Y, -Direction.X);

	const double Sin = (InSource.Radius - InTarget.Radius) * InvDistance;
	const double Cos = FMath::Sqrt(FMath::Max(0.0, 1.0 - Sin * Sin));

	OutRight = Right * Cos + Direction * Sin;
	OutLeft = -Right * Cos + Direction * Sin;
}

/** The disks of a stroke's points, split into runs. In a run, no disk contains the next one. */
struct FStrokeRuns
{
	TArray<Geometry::FCircle2d> Disks;

	/** Index of the point each disk is at */
	TArray<int32> PointIndices;

	/** Index of the disk each run starts at */
	TArray<int32> RunStarts;

	int32 Num() const
	{
		return RunStarts.Num();
	}

	TConstArrayView<Geometry::FCircle2d> GetRunChecked(int32 InRunIndex) const
	{
		const int32 RunStart = RunStarts[InRunIndex];
		const int32 RunEnd = RunStarts.IsValidIndex(InRunIndex + 1)
			? RunStarts[InRunIndex + 1]
			: Disks.Num();

		return TConstArrayView<Geometry::FCircle2d>(Disks).Slice(RunStart, RunEnd - RunStart);
	}
};

/** Converts the points into runs of disks */
void GatherStrokeRuns(TConstArrayView<FVector2f> InPoints, const FPolylineStyle& InStyle, FStrokeRuns& OutRuns)
{
	OutRuns.Disks.Reset(InPoints.Num());
	OutRuns.PointIndices.Reset(InPoints.Num());
	OutRuns.RunStarts.Reset();

	// A run of a single disk adds nothing if the disk before or after it covers it
	auto DropCoveredLastRun = [&OutRuns](bool bInCoveredByNext)
		{
			const int32 LastRunStart = OutRuns.RunStarts.IsEmpty() ? INDEX_NONE : OutRuns.RunStarts.Last();
			const bool bSingleDiskRun = LastRunStart != INDEX_NONE && LastRunStart == OutRuns.Disks.Num() - 1;
			if (bSingleDiskRun && (bInCoveredByNext || (LastRunStart > 0 && ContainsDisk(OutRuns.Disks[LastRunStart - 1], OutRuns.Disks.Last()))))
			{
				OutRuns.Disks.Pop(EAllowShrinking::No);
				OutRuns.PointIndices.Pop(EAllowShrinking::No);
				OutRuns.RunStarts.Pop(EAllowShrinking::No);
			}
		};

	auto AddDisk =
		[&OutRuns, &DropCoveredLastRun](const Geometry::FCircle2d& InDisk, int32 InPointIndex)
		{
			if (!OutRuns.Disks.IsEmpty())
			{
				if (EqualsDisk(InDisk, OutRuns.Disks.Last()))
				{
					return;
				}

				const bool bInsidePrevious = ContainsDisk(OutRuns.Disks.Last(), InDisk);
				const bool bContainsPrevious = ContainsDisk(InDisk, OutRuns.Disks.Last());
				if (!bInsidePrevious && !bContainsPrevious)
				{
					OutRuns.Disks.Add(InDisk);
					OutRuns.PointIndices.Add(InPointIndex);
					return;
				}

				DropCoveredLastRun(bContainsPrevious);
			}

			OutRuns.RunStarts.Add(OutRuns.Disks.Num());
			OutRuns.Disks.Add(InDisk);
			OutRuns.PointIndices.Add(InPointIndex);
		};

	for (int32 PointIndex = 0; PointIndex < InPoints.Num(); ++PointIndex)
	{
		AddDisk(Geometry::FCircle2d(FVector2d(InPoints[PointIndex]), GetDiskRadius(InStyle, PointIndex)), PointIndex);
	}

	DropCoveredLastRun(/*bInCoveredByNext*/false);
}

/** Number of segments around a whole circle of the given radius */
int32 GetCircleSegmentCount(double InRadius)
{
	return FMath::Max(8, FMath::CeilToInt32(UE_DOUBLE_TWO_PI * GetRoundStepsPerRadian(InRadius)));
}

Geometry::FPolygon2d MakeDiskPolygon(const Geometry::FCircle2d& InDisk)
{
	Geometry::FPolygon2d Circle = Geometry::FPolygon2d::MakeCircle(InDisk.Radius, GetCircleSegmentCount(InDisk.Radius));
	Circle.Translate(InDisk.Center);
	return Circle;
}

void AddTriangleFan(const FGeometryBuilder& InBuilder, TConstArrayView<int32> InVertices)
{
	for (int32 Index = 1; Index + 1 < InVertices.Num(); ++Index)
	{
		InBuilder.AddTriangle(InVertices[0], InVertices[Index + 1], InVertices[Index]);
	}
}

/** A corner of a segment's quad, on the disk at that end of the segment */
struct FJoinCorner
{
	int32 Vertex = INDEX_NONE;

	/** Direction from the disk's center to the corner */
	FVector2d Direction = FVector2d::ZeroVector;

	/** Whether the corner belongs to the leaving quad */
	bool bOnLeavingChord = false;
};

/** The corners of the two quads meeting at a join's disk */
struct FJoinCorners
{
	FJoinCorner ArrivingLeft;
	FJoinCorner ArrivingRight;
	FJoinCorner LeavingLeft;
	FJoinCorner LeavingRight;
};

/** An arc of a join's disk that neither quad covers */
struct FJoinArc
{
	const FJoinCorner* Start = nullptr;
	const FJoinCorner* End = nullptr;
	double Sweep = 0.0;
};

/** Arrays reused from one polygon to the next */
struct FPolygonScratch
{
	TArray<FVector2d> ArcPoints;
	TArray<int32> Vertices;
};

/** Adds the vertices of an arc, without its two ends, to the polygon being built */
void AddArcInteriorVertices(const FGeometryBuilder& InBuilder, const Geometry::FCircle2d& InDisk, const FVector2d& InFromDirection, double InSweep, FPolygonScratch& InOutScratch)
{
	InOutScratch.ArcPoints.Reset();
	AppendArcInterior(InOutScratch.ArcPoints, InDisk, InFromDirection, InSweep);
	for (const FVector2d& ArcPoint : InOutScratch.ArcPoints)
	{
		InOutScratch.Vertices.Add(InBuilder.AddVertex(FVector2f(ArcPoint)));
	}
}

void BuildDiskGeometry(const FGeometryBuilder& InBuilder, const Geometry::FCircle2d& InDisk, FPolygonScratch& InOutScratch)
{
	const Geometry::FPolygon2d Disk = MakeDiskPolygon(InDisk);

	InOutScratch.Vertices.Reset();
	for (const FVector2d& DiskVertex : Disk.GetVertices())
	{
		InOutScratch.Vertices.Add(InBuilder.AddVertex(FVector2f(DiskVertex)));
	}
	AddTriangleFan(InBuilder, InOutScratch.Vertices);
}

/** Adds the round cap at the end of a run */
void BuildCapGeometry(const FGeometryBuilder& InBuilder, const Geometry::FCircle2d& InDisk, const FJoinCorner& InFrom, const FJoinCorner& InTo, FPolygonScratch& InOutScratch)
{
	InOutScratch.Vertices.Reset();
	InOutScratch.Vertices.Add(InFrom.Vertex);
	AddArcInteriorVertices(InBuilder, InDisk, InFrom.Direction, GetAngleCCW(InFrom.Direction, InTo.Direction), InOutScratch);
	InOutScratch.Vertices.Add(InTo.Vertex);
	AddTriangleFan(InBuilder, InOutScratch.Vertices);
}

/** Returns a point inside both quads of a join, on the side of the disk away from the uncovered arc */
FVector2d GetJoinInnerPoint(const Geometry::FCircle2d& InDisk, const FJoinCorners& InCorners, const FJoinArc& InUncoveredArc)
{
	auto GetCornerPoint =
		[&InDisk](const FJoinCorner& InCorner)
		{
			return InDisk.Center + InCorner.Direction * InDisk.Radius;
		};

	const Geometry::FLine2d ArrivingChord = Geometry::FLine2d::FromPoints(GetCornerPoint(InCorners.ArrivingLeft), GetCornerPoint(InCorners.ArrivingRight));
	const Geometry::FLine2d LeavingChord = Geometry::FLine2d::FromPoints(GetCornerPoint(InCorners.LeavingLeft), GetCornerPoint(InCorners.LeavingRight));

	FVector2d Crossing;
	if (!ArrivingChord.IntersectionPoint(LeavingChord, Crossing))
	{
		Crossing = InDisk.Center;
	}

	const bool bArcOnRight = InUncoveredArc.Start == &InCorners.ArrivingRight;
	const FJoinCorner& InnerArriving = bArcOnRight ? InCorners.ArrivingLeft : InCorners.ArrivingRight;
	const FJoinCorner& InnerLeaving = bArcOnRight ? InCorners.LeavingLeft : InCorners.LeavingRight;
	const FVector2d InnerMiddle = (GetCornerPoint(InnerArriving) + GetCornerPoint(InnerLeaving)) * 0.5;

	// Move from the crossing toward the middle of the inner corners. The distance to each chord grows at a steady rate, so stop once the point is MinChordDistance from both.
	constexpr double MinChordDistance = 0.05;
	const double MiddleChordDistance = FMath::Sqrt(FMath::Min(ArrivingChord.DistanceSquared(InnerMiddle), LeavingChord.DistanceSquared(InnerMiddle)));
	const double Alpha = MiddleChordDistance > MinChordDistance ? MinChordDistance / MiddleChordDistance : 1.0;

	return FMath::Lerp(Crossing, InnerMiddle, Alpha);
}

/** Fills the part of a join's disk that neither quad covers. The segment length is that of the shorter segment at the join. */
void AddJoinFillGeometry(const FGeometryBuilder& InBuilder, const Geometry::FCircle2d& InDisk, const FJoinCorners& InCorners, double InShortestSegmentLength, FPolygonScratch& InOutScratch)
{
	constexpr double StraightTolerance = 1e-4;

	const double ArrivingLeftAngle = GetAngleCCW(InCorners.ArrivingRight.Direction, InCorners.ArrivingLeft.Direction);
	const double LeavingRightAngle = GetAngleCCW(InCorners.ArrivingRight.Direction, InCorners.LeavingRight.Direction);
	const double LeavingLeftAngle = LeavingRightAngle + GetAngleCCW(InCorners.LeavingRight.Direction, InCorners.LeavingLeft.Direction);

	// The first gap ends at whichever quad comes first
	const bool bLeavingFirst = LeavingRightAngle < ArrivingLeftAngle;
	const double FirstEndAngle = bLeavingFirst ? LeavingRightAngle : ArrivingLeftAngle;
	const FJoinCorner& FirstEnd = bLeavingFirst ? InCorners.LeavingRight : InCorners.ArrivingLeft;

	TArray<FJoinArc, TInlineAllocator<2>> UncoveredArcs;

	auto AddUncoveredArc =
		[&UncoveredArcs](const FJoinCorner& InStart, double InStartAngle, const FJoinCorner& InEnd, double InEndAngle)
		{
			if (InEndAngle - InStartAngle > StraightTolerance)
			{
				UncoveredArcs.Add(FJoinArc{ .Start = &InStart, .End = &InEnd, .Sweep = InEndAngle - InStartAngle });
			}
		};

	// The inner arc is the arc of the disk on the inner side of the turn, between the two quads' inner corners
	const FJoinCorner* InnerStart = nullptr;
	const FJoinCorner* InnerEnd = nullptr;
	double InnerSweep = 0.0;

	if (LeavingLeftAngle > UE_DOUBLE_TWO_PI)
	{
		// The leaving quad wraps around past the arriving quad's right corner
		AddUncoveredArc(InCorners.LeavingLeft, LeavingLeftAngle - UE_DOUBLE_TWO_PI, FirstEnd, FirstEndAngle);

		InnerStart = &InCorners.LeavingRight;
		InnerEnd = &InCorners.ArrivingRight;
		InnerSweep = UE_DOUBLE_TWO_PI - LeavingRightAngle;
	}
	else if (LeavingLeftAngle < ArrivingLeftAngle)
	{
		// Keep both arcs, even tiny ones, so the fill needs no vertex in the middle of a quad edge.
		UncoveredArcs.Add(FJoinArc{ .Start = &InCorners.ArrivingRight, .End = &InCorners.LeavingRight, .Sweep = LeavingRightAngle });
		UncoveredArcs.Add(FJoinArc{ .Start = &InCorners.LeavingLeft, .End = &InCorners.ArrivingLeft, .Sweep = ArrivingLeftAngle - LeavingLeftAngle });
	}
	else
	{
		AddUncoveredArc(InCorners.ArrivingRight, 0.0, FirstEnd, FirstEndAngle);

		InnerStart = &InCorners.ArrivingLeft;
		InnerEnd = &InCorners.LeavingLeft;
		InnerSweep = LeavingLeftAngle - ArrivingLeftAngle;
	}

	if (UncoveredArcs.IsEmpty())
	{
		return;
	}

	int32 InnerPointVertex = INDEX_NONE;

	InOutScratch.Vertices.Reset();
	for (int32 ArcIndex = 0; ArcIndex < UncoveredArcs.Num(); ++ArcIndex)
	{
		const FJoinArc& Arc = UncoveredArcs[ArcIndex];
		InOutScratch.Vertices.Add(Arc.Start->Vertex);
		AddArcInteriorVertices(InBuilder, InDisk, Arc.Start->Direction, Arc.Sweep, InOutScratch);
		InOutScratch.Vertices.Add(Arc.End->Vertex);

		// Switching chords passes through a point inside both quads, not on their edges.
		const FJoinArc& NextArc = UncoveredArcs[ArcIndex + 1 < UncoveredArcs.Num() ? ArcIndex + 1 : 0];
		if (Arc.End->bOnLeavingChord != NextArc.Start->bOnLeavingChord)
		{
			const FVector2d InnerPoint = GetJoinInnerPoint(InDisk, InCorners, Arc);
			InnerPointVertex = InBuilder.AddVertex(FVector2f(InnerPoint));
			InOutScratch.Vertices.Add(InnerPointVertex);
		}
	}

	AddTriangleFan(InBuilder, InOutScratch.Vertices);

	if (!InnerStart || InnerSweep <= StraightTolerance)
	{
		return;
	}

	// Each quad is only as long as its segment. On a tight turn of a wide stroke, the quads separate on the inner side before the disk's edge.
	// This happens once half the distance between their inner corners exceeds the segment length.
	const FVector2d InnerStartPoint = InDisk.Center + InnerStart->Direction * InDisk.Radius;
	const FVector2d InnerEndPoint = InDisk.Center + InnerEnd->Direction * InDisk.Radius;
	if (0.5 * FVector2d::Distance(InnerStartPoint, InnerEndPoint) <= InShortestSegmentLength)
	{
		return;
	}

	// The fill fans out from the point inside both quads, so it shares no vertex with the middle of a quad edge.
	// On a turn of about half a circle, the chords nearly line up and their crossing can be far outside the disk.
	// The inner arc is then about half the disk, and a fan from its first corner covers the gap.
	if (InnerPointVertex == INDEX_NONE)
	{
		constexpr double MaxInnerPointRadiusFraction = 0.9;

		const FVector2d InnerPoint = GetJoinInnerPoint(InDisk, InCorners, UncoveredArcs[0]);
		if (FVector2d::DistSquared(InnerPoint, InDisk.Center) < FMath::Square(InDisk.Radius * MaxInnerPointRadiusFraction))
		{
			InnerPointVertex = InBuilder.AddVertex(FVector2f(InnerPoint));
		}
	}

	InOutScratch.Vertices.Reset();
	if (InnerPointVertex != INDEX_NONE)
	{
		InOutScratch.Vertices.Add(InnerPointVertex);
	}
	InOutScratch.Vertices.Add(InnerStart->Vertex);
	AddArcInteriorVertices(InBuilder, InDisk, InnerStart->Direction, InnerSweep, InOutScratch);
	InOutScratch.Vertices.Add(InnerEnd->Vertex);
	AddTriangleFan(InBuilder, InOutScratch.Vertices);
}

/** Ranges of stroke points that each disk of a stroke's runs takes */
struct FDiskStrokePointRanges
{
	/** Returns the number of disks */
	int32 Num() const
	{
		return FMath::Max(DiskRangeStarts.Num() - 1, 0);
	}

	/** Returns the ranges of the disk at the given index */
	TConstArrayView<FGeometryStrokePointRange> GetDiskRanges(int32 InDiskIndex) const
	{
		const int32 Start = DiskRangeStarts[InDiskIndex];
		return TConstArrayView<FGeometryStrokePointRange>(Ranges).Slice(Start, DiskRangeStarts[InDiskIndex + 1] - Start);
	}

	/** Index into Ranges of each disk's first range. A last entry holds the number of ranges. */
	TArray<int32> DiskRangeStarts;

	/** Ranges of all the disks, one disk after the other */
	TArray<FGeometryStrokePointRange> Ranges;
};

/** Builds the triangles of the runs in order. With one stroke point range per disk, each disk's vertices get that disk's range. */
void BuildRunsGeometry(const FGeometryBuilder& InBuilder, const FStrokeRuns& InRuns, TConstArrayView<FGeometryStrokePointRange> InDiskStrokePointRanges)
{
	FPolygonScratch Scratch;

	auto AddPoint = [&InBuilder](const FVector2d& InPoint)
		{
			return InBuilder.AddVertex(FVector2f(InPoint));
		};

	auto UseDiskStrokePointRange =
		[&InBuilder, InDiskStrokePointRanges](int32 InDiskIndex)
		{
			if (InBuilder.StrokeOpacity && InDiskStrokePointRanges.IsValidIndex(InDiskIndex))
			{
				InBuilder.StrokeOpacity->SetStrokePointRange(InDiskStrokePointRanges[InDiskIndex]);
			}
		};

	for (int32 RunIndex = 0; RunIndex < InRuns.Num(); ++RunIndex)
	{
		const int32 RunStart = InRuns.RunStarts[RunIndex];
		const TConstArrayView<Geometry::FCircle2d> Disks = InRuns.GetRunChecked(RunIndex);
		if (Disks.Num() == 1)
		{
			UseDiskStrokePointRange(RunStart);
			BuildDiskGeometry(InBuilder, Disks[0], Scratch);
			continue;
		}

		// The previous quad's end corners
		FJoinCorner ArrivingLeft;
		FJoinCorner ArrivingRight;

		for (int32 SegmentIndex = 0; SegmentIndex < Disks.Num() - 1; ++SegmentIndex)
		{
			const Geometry::FCircle2d& Start = Disks[SegmentIndex];
			const Geometry::FCircle2d& End = Disks[SegmentIndex + 1];

			FVector2d Right;
			FVector2d Left;
			GetTangentNormals(Start, End, Right, Left);

			// Reuse the previous quad's end corners if they are very close, so the two quads share an edge.
			// Reusing corners a distance D apart moves the outline by about D * D / (2 * Radius).
			// The turn must also be small, so the shift stays a small part of a thin stroke's width.
			constexpr double MaxOutlineShift = 0.01;
			constexpr double MaxNormalDistSquared = 0.1;

			const double LeftNormalDistSquared = FVector2d::DistSquared(Left, ArrivingLeft.Direction);
			const double RightNormalDistSquared = FVector2d::DistSquared(Right, ArrivingRight.Direction);

			const bool bShareCorners = SegmentIndex > 0
				&& LeftNormalDistSquared <= MaxNormalDistSquared
				&& RightNormalDistSquared <= MaxNormalDistSquared
				&& Start.Radius * LeftNormalDistSquared <= 2.0 * MaxOutlineShift
				&& Start.Radius * RightNormalDistSquared <= 2.0 * MaxOutlineShift;

			int32 StartLeftVertex = ArrivingLeft.Vertex;
			int32 StartRightVertex = ArrivingRight.Vertex;

			UseDiskStrokePointRange(RunStart + SegmentIndex);
			if (!bShareCorners)
			{
				StartLeftVertex = AddPoint(Start.Center + Left * Start.Radius);
				StartRightVertex = AddPoint(Start.Center + Right * Start.Radius);
			}

			UseDiskStrokePointRange(RunStart + SegmentIndex + 1);
			const int32 EndLeftVertex = AddPoint(End.Center + Left * End.Radius);
			const int32 EndRightVertex = AddPoint(End.Center + Right * End.Radius);

			UseDiskStrokePointRange(RunStart + SegmentIndex);
			if (SegmentIndex == 0)
			{
				BuildCapGeometry(InBuilder, Start,
					{
						.Vertex = StartLeftVertex,
						.Direction = Left
					},
					{
						.Vertex = StartRightVertex,
						.Direction = Right
					}, Scratch);
			}
			else if (!bShareCorners)
			{
				const FJoinCorners Corners
					{
						.ArrivingLeft  = ArrivingLeft,
						.ArrivingRight = ArrivingRight,
						.LeavingLeft   = { .Vertex = StartLeftVertex,  .Direction = Left,  .bOnLeavingChord = true },
						.LeavingRight  = { .Vertex = StartRightVertex, .Direction = Right, .bOnLeavingChord = true },
					};
				const double ArrivingLength = FVector2d::Distance(Disks[SegmentIndex - 1].Center, Start.Center);
				const double LeavingLength = FVector2d::Distance(Start.Center, End.Center);
				AddJoinFillGeometry(InBuilder, Start, Corners, FMath::Min(ArrivingLength, LeavingLength), Scratch);
			}

			// Each segment gets a quad between the points where the lines touch the disks.
			InBuilder.AddTriangle(StartLeftVertex, EndLeftVertex, EndRightVertex);
			InBuilder.AddTriangle(StartLeftVertex, EndRightVertex, StartRightVertex);

			ArrivingLeft = { .Vertex = EndLeftVertex, .Direction = Left };
			ArrivingRight = { .Vertex = EndRightVertex, .Direction = Right };
		}

		UseDiskStrokePointRange(RunStart + Disks.Num() - 1);
		BuildCapGeometry(InBuilder, Disks.Last(), ArrivingRight, ArrivingLeft, Scratch);
	}
}

/**
 * Returns the style to build with. Equal scales fold into the brush size, and unusable scales are dropped.
 * Opacities that don't match the points, or are all 1, are dropped too.
 */
FPolylineStyle ResolveStyle(const FPolylineStyle& InStyle, int32 InPointCount)
{
	// A stroke gets opacities of 1 when other strokes of its container have opacities
	const TConstArrayView<float> StrokeOpacities = InStyle.StrokeOpacities.Num() == InPointCount && HasFadedPoints(InStyle.StrokeOpacities)
		? InStyle.StrokeOpacities
		: TConstArrayView<float>();

	if (InStyle.StrokeScales.IsEmpty() || InStyle.StrokeScales.Num() != InPointCount)
	{
		return FPolylineStyle{ .BrushSize = InStyle.BrushSize, .StrokeOpacities = StrokeOpacities };
	}

	const bool bInvalidScale = InStyle.StrokeScales.ContainsByPredicate(
		[](float InStrokeScale)
		{
			return InStrokeScale <= 0.f || !FMath::IsFinite(InStrokeScale);
		});

	if (bInvalidScale)
	{
		return FPolylineStyle{ .BrushSize = InStyle.BrushSize, .StrokeOpacities = StrokeOpacities };
	}

	const float StrokeScale0 = InStyle.StrokeScales[0];

	const bool bUniformScale = !InStyle.StrokeScales.ContainsByPredicate(
		[StrokeScale0](float InStrokeScale)
		{
			return !FMath::IsNearlyEqual(StrokeScale0, InStrokeScale, UE_SMALL_NUMBER);
		});

	if (bUniformScale)
	{
		return FPolylineStyle{ .BrushSize = InStyle.BrushSize * StrokeScale0, .StrokeOpacities = StrokeOpacities };
	}

	return FPolylineStyle{ .BrushSize = InStyle.BrushSize, .StrokeScales = InStyle.StrokeScales, .StrokeOpacities = StrokeOpacities };
}

/** A closed loop, as an open path that returns to its start */
struct FClosedPath
{
	TArray<FVector2f> Points;
	TArray<float> StrokeScales;
	TArray<float> StrokeOpacities;
	float BrushSize = 0.f;

	FPolylineStyle GetStyle() const
	{
		return FPolylineStyle{ .BrushSize = BrushSize, .StrokeScales = StrokeScales, .StrokeOpacities = StrokeOpacities };
	}
};

/**
 * Makes the open path that strokes a closed loop through the points.
 * An end point whose disk its neighbor covers is left out, unless it is more opaque. The seam keeps the opacities of left out ends.
 */
void MakeClosedPath(TConstArrayView<FVector2f> InPoints, const FPolylineStyle& InStyle, FClosedPath& OutPath)
{
	OutPath.Points.Reset();
	OutPath.StrokeScales.Reset();
	OutPath.StrokeOpacities.Reset();

	if (InPoints.IsEmpty())
	{
		return;
	}

	const FPolylineStyle Style = ResolveStyle(InStyle, InPoints.Num());
	const TConstArrayView<float> StrokeScales = Style.StrokeScales;
	const TConstArrayView<float> StrokeOpacities = Style.StrokeOpacities;
	OutPath.BrushSize = Style.BrushSize;

	auto GetDisk = [InPoints, &Style](int32 InIndex)
		{
			return Geometry::FCircle2d(FVector2d(InPoints[InIndex]), GetDiskRadius(Style, InIndex));
		};

	auto CanLeaveOut =
		[&GetDisk, &Style](int32 InIndex, int32 InNeighborIndex)
		{
			return ContainsDisk(GetDisk(InNeighborIndex), GetDisk(InIndex))
				&& GetDiskOpacity(Style, InIndex) <= GetDiskOpacity(Style, InNeighborIndex);
		};

	int32 FirstIndex = 0;
	while (FirstIndex < InPoints.Num() - 1 && CanLeaveOut(FirstIndex, FirstIndex + 1))
	{
		++FirstIndex;
	}

	int32 LastIndex = InPoints.Num() - 1;
	while (LastIndex > FirstIndex && CanLeaveOut(LastIndex, LastIndex - 1))
	{
		--LastIndex;
	}

	const int32 KeptCount = LastIndex - FirstIndex + 1;
	const int32 LastPointIndex = InPoints.Num() - 1;

	// The seam starts at the last kept point, at the opacity of the left out last point if it differs
	const bool bAddsSeamStart = KeptCount > 1
		&& LastIndex < LastPointIndex
		&& !StrokeOpacities.IsEmpty()
		&& GetDiskOpacity(Style, LastPointIndex) != GetDiskOpacity(Style, LastIndex);

	const int32 PathCount = KeptCount + (KeptCount > 1 ? 1 : 0) + (bAddsSeamStart ? 1 : 0);
	OutPath.Points.Reserve(PathCount);
	OutPath.Points.Append(InPoints.Slice(FirstIndex, KeptCount));
	if (!StrokeScales.IsEmpty())
	{
		OutPath.StrokeScales.Reserve(PathCount);
		OutPath.StrokeScales.Append(StrokeScales.Slice(FirstIndex, KeptCount));
	}
	if (!StrokeOpacities.IsEmpty())
	{
		OutPath.StrokeOpacities.Reserve(PathCount);
		OutPath.StrokeOpacities.Append(StrokeOpacities.Slice(FirstIndex, KeptCount));
	}

	if (bAddsSeamStart)
	{
		OutPath.Points.Add(InPoints[LastIndex]);
		if (!StrokeScales.IsEmpty())
		{
			OutPath.StrokeScales.Add(StrokeScales[LastIndex]);
		}
		OutPath.StrokeOpacities.Add(StrokeOpacities[LastPointIndex]);
	}

	// The seam ends at the first kept point, at the first point's opacity
	if (KeptCount > 1)
	{
		OutPath.Points.Add(InPoints[FirstIndex]);
		if (!StrokeScales.IsEmpty())
		{
			OutPath.StrokeScales.Add(StrokeScales[FirstIndex]);
		}
		if (!StrokeOpacities.IsEmpty())
		{
			OutPath.StrokeOpacities.Add(StrokeOpacities[0]);
		}
	}
}

/** The disks of a stroke's points that the pixel shader reads */
struct FStrokePoints
{
	TArray<FGeometryStrokePoint> Points;

	/** Stroke points around each point of the stroke. Their swept disks hold the point's disk. */
	TArray<FStrokePointSpan> SpansByPoint;
};

/**
 * Leaves out the disks that the swept disks between their kept neighbors stand in for. Gets the kept disks around each disk.
 * The swept disks hold every left out disk, at an opacity within 1/255 of its own.
 */
void SimplifyStrokePoints(TConstArrayView<FGeometryStrokePoint> InDisks, TArray<FGeometryStrokePoint>& OutPoints, TArray<FStrokePointSpan>& OutSpansByDisk)
{
	// A left out disk can reach at most this far past the swept disk at its place, and at most this fraction of its radius.
	// The kept disks grow by that much, so a thin stroke grows little.
	constexpr double PositionTolerance = 0.25;
	constexpr double RelativePositionTolerance = 0.25;
	constexpr double OpacityTolerance = 1.0 / 255.0;

	// Each disk of a span is checked again whenever the span grows, so spans stay short
	constexpr int32 MaxSpanCount = 32;

	const int32 DiskCount = InDisks.Num();
	OutPoints.Reset(DiskCount);
	OutSpansByDisk.Reset(DiskCount);
	if (DiskCount == 0)
	{
		return;
	}

	TArray<double> Lengths;
	Lengths.Reserve(DiskCount);
	Lengths.Add(0.0);
	for (int32 DiskIndex = 1; DiskIndex < DiskCount; ++DiskIndex)
	{
		Lengths.Add(Lengths.Last() + FVector2d::Distance(FVector2d(InDisks[DiskIndex - 1].Position), FVector2d(InDisks[DiskIndex].Position)));
	}

	// Returns true if the swept disks between the two disks hold every disk between them, and gets the largest distance a disk reaches past them
	auto HoldsDisksBetween =
		[InDisks, &Lengths](int32 InStart, int32 InEnd, double& OutError)
		{
			const FGeometryStrokePoint& Start = InDisks[InStart];
			const FGeometryStrokePoint& End = InDisks[InEnd];
			const double SpanLength = Lengths[InEnd] - Lengths[InStart];

			// Growing the kept disks by the error moves the span's opacity that much farther along it. The change over that distance must stay within the opacity tolerance.
			// A span whose ends are close together but differ a lot in opacity therefore leaves out no disk.
			const double OpacityChange = FMath::Abs(static_cast<double>(End.Opacity) - Start.Opacity);
			const double ChordLength = FVector2d::Distance(FVector2d(Start.Position), FVector2d(End.Position));
			const double OpacityPositionTolerance = OpacityChange > 0.0 ? OpacityTolerance * ChordLength / OpacityChange : PositionTolerance;

			double MaxError = 0.0;
			for (int32 DiskIndex = InStart + 1; DiskIndex < InEnd; ++DiskIndex)
			{
				// Each disk is matched with the swept disk at the same distance along the stroke
				const double Alpha = SpanLength > 0.0
					? (Lengths[DiskIndex] - Lengths[InStart]) / SpanLength
					: static_cast<double>(DiskIndex - InStart) / (InEnd - InStart);

				const FGeometryStrokePoint& Disk = InDisks[DiskIndex];
				const double PositionError = FVector2d::Distance(FVector2d(Disk.Position), FMath::Lerp(FVector2d(Start.Position), FVector2d(End.Position), Alpha));
				const double RadiusError = FMath::Abs(Disk.Radius - FMath::Lerp<double>(Start.Radius, End.Radius, Alpha));
				const double OpacityError = FMath::Abs(Disk.Opacity - FMath::Lerp<double>(Start.Opacity, End.Opacity, Alpha));
				const double Error = PositionError + RadiusError;
				if (Error > FMath::Min3(PositionTolerance, RelativePositionTolerance * Disk.Radius, OpacityPositionTolerance) || OpacityError > OpacityTolerance)
				{
					return false;
				}
				MaxError = FMath::Max(MaxError, Error);
			}

			OutError = MaxError;
			return true;
		};

	OutPoints.Add(InDisks[0]);
	OutSpansByDisk.Add(FStrokePointSpan{ .First = 0, .Last = 0 });

	// Kept disks next to left out disks grow by the largest error of their spans, so the swept disks hold the left out disks
	float LastGrowth = 0.f;
	for (int32 Start = 0; Start < DiskCount - 1;)
	{
		int32 End = Start + 1;
		double SpanError = 0.0;
		double Error = 0.0;
		while (End + 1 < DiskCount && End + 1 - Start < MaxSpanCount && HoldsDisksBetween(Start, End + 1, Error))
		{
			++End;
			SpanError = Error;
		}

		const int32 StartPoint = OutPoints.Num() - 1;
		OutPoints.Add(InDisks[End]);
		for (int32 DiskIndex = Start + 1; DiskIndex < End; ++DiskIndex)
		{
			OutSpansByDisk.Add(FStrokePointSpan{ .First = StartPoint, .Last = StartPoint + 1 });
		}
		OutSpansByDisk.Add(FStrokePointSpan{ .First = StartPoint + 1, .Last = StartPoint + 1 });

		// The start disk already grew for the span before it
		const float Growth = static_cast<float>(SpanError);
		OutPoints[StartPoint].Radius += FMath::Max(Growth - LastGrowth, 0.f);
		OutPoints.Last().Radius += Growth;
		LastGrowth = Growth;
		Start = End;
	}
}

/**
 * Gathers the points' disks and opacities, without the disks that the swept disks of their neighbors stand in for.
 * A disk equal to the one before, at the same opacity, is left out too.
 */
void GatherStrokePoints(TConstArrayView<FVector2f> InPoints, const FPolylineStyle& InStyle, FStrokePoints& OutStrokePoints)
{
	TArray<FGeometryStrokePoint> Disks;
	Disks.Reserve(InPoints.Num());

	TArray<int32> DiskIndicesByPoint;
	DiskIndicesByPoint.Reserve(InPoints.Num());

	for (int32 PointIndex = 0; PointIndex < InPoints.Num(); ++PointIndex)
	{
		const Geometry::FCircle2d Disk(FVector2d(InPoints[PointIndex]), GetDiskRadius(InStyle, PointIndex));
		const float Opacity = GetDiskOpacity(InStyle, PointIndex);

		// A disk at another opacity stays, so that the segments on either side keep their own opacities
		if (!Disks.IsEmpty())
		{
			const FGeometryStrokePoint& LastDisk = Disks.Last();
			if (LastDisk.Opacity == Opacity && EqualsDisk(Disk, Geometry::FCircle2d(FVector2d(LastDisk.Position), LastDisk.Radius)))
			{
				DiskIndicesByPoint.Add(Disks.Num() - 1);
				continue;
			}
		}

		DiskIndicesByPoint.Add(Disks.Num());
		Disks.Add(FGeometryStrokePoint
			{
				.Position = InPoints[PointIndex],
				.Radius = static_cast<float>(Disk.Radius),
				.Opacity = Opacity,
			});
	}

	TArray<FStrokePointSpan> SpansByDisk;
	SimplifyStrokePoints(Disks, OutStrokePoints.Points, SpansByDisk);

	OutStrokePoints.SpansByPoint.Reset(InPoints.Num());
	for (const int32 DiskIndex : DiskIndicesByPoint)
	{
		OutStrokePoints.SpansByPoint.Add(SpansByDisk[DiskIndex]);
	}
}

/** Returns true if the segment between the two points crosses the box */
bool SegmentCrossesBox(const FVector2d& InStart, const FVector2d& InEnd, const FBox2d& InBox)
{
	// On each axis, the part of the segment inside the box is a range of T along the segment
	double MinT = 0.0;
	double MaxT = 1.0;
	const FVector2d Delta = InEnd - InStart;
	for (int32 Axis = 0; Axis < 2; ++Axis)
	{
		if (FMath::IsNearlyZero(Delta[Axis]))
		{
			if (InStart[Axis] < InBox.Min[Axis] || InStart[Axis] > InBox.Max[Axis])
			{
				return false;
			}
			continue;
		}

		const double StartT = (InBox.Min[Axis] - InStart[Axis]) / Delta[Axis];
		const double EndT = (InBox.Max[Axis] - InStart[Axis]) / Delta[Axis];
		MinT = FMath::Max(MinT, FMath::Min(StartT, EndT));
		MaxT = FMath::Min(MaxT, FMath::Max(StartT, EndT));
		if (MinT > MaxT)
		{
			return false;
		}
	}
	return true;
}

/** Returns true if a disk swept along the segment comes within the reach margin of the box */
bool DoesSegmentReachBox(const FGeometryStrokePoint& InStart, const FGeometryStrokePoint& InEnd, const FBox2d& InBox)
{
	const FVector2d Start(InStart.Position);
	const FVector2d End(InEnd.Position);
	const FVector2d Delta = End - Start;
	const double StartRadius = InStart.Radius;
	const double DeltaRadius = static_cast<double>(InEnd.Radius) - StartRadius;

	auto GetGap =
		[&InBox, &Start, &Delta, StartRadius, DeltaRadius](double InT)
		{
			const double Distance = FMath::Sqrt(InBox.ComputeSquaredDistanceToPoint(Start + Delta * InT));
			return Distance - (StartRadius + DeltaRadius * InT);
		};

	// The pixel shader widens the disks a little, so a gap within the margin still reaches the box
	if (GetGap(0.0) <= StrokeReachMargin || GetGap(1.0) <= StrokeReachMargin)
	{
		return true;
	}

	// No disk along the segment is larger than the larger end disk
	const double MaxReach = FMath::Max(StartRadius, StartRadius + DeltaRadius) + StrokeReachMargin;
	if (!SegmentCrossesBox(Start, End, InBox.ExpandBy(MaxReach)))
	{
		return false;
	}

	// The gap is convex along the segment. If it grows away from an end, its smallest value is at that end, which is already too far.
	auto GetGapSlope =
		[&InBox, &Delta, DeltaRadius](const FVector2d& InPosition)
		{
			// Outside the box, the distance grows fastest away from the closest point of the box
			const FVector2d Closest(FMath::Clamp(InPosition.X, InBox.Min.X, InBox.Max.X), FMath::Clamp(InPosition.Y, InBox.Min.Y, InBox.Max.Y));
			return FVector2d::DotProduct(Delta, (InPosition - Closest).GetSafeNormal()) - DeltaRadius;
		};

	if (GetGapSlope(Start) >= 0.0 || GetGapSlope(End) <= 0.0)
	{
		return false;
	}

	// The smallest gap lies between the ends, where a ternary search finds it
	double Low = 0.0;
	double High = 1.0;
	for (int32 Iteration = 0; Iteration < 32; ++Iteration)
	{
		const double LowThird = FMath::Lerp(Low, High, 1.0 / 3.0);
		const double HighThird = FMath::Lerp(Low, High, 2.0 / 3.0);
		const double LowThirdGap = GetGap(LowThird);
		const double HighThirdGap = GetGap(HighThird);
		if (FMath::Min(LowThirdGap, HighThirdGap) <= StrokeReachMargin)
		{
			return true;
		}

		if (LowThirdGap < HighThirdGap)
		{
			High = HighThird;
		}
		else
		{
			Low = LowThird;
		}
	}
	return false;
}

/** Joins the spans that overlap or share a point. The spans must be in order of their first points. */
void JoinSpans(TArray<FStrokePointSpan>& InOutSpans)
{
	if (InOutSpans.IsEmpty())
	{
		return;
	}

	int32 JoinedCount = 1;
	for (int32 SpanIndex = 1; SpanIndex < InOutSpans.Num(); ++SpanIndex)
	{
		FStrokePointSpan& Joined = InOutSpans[JoinedCount - 1];
		if (InOutSpans[SpanIndex].First <= Joined.Last)
		{
			Joined.Last = FMath::Max(Joined.Last, InOutSpans[SpanIndex].Last);
		}
		else
		{
			InOutSpans[JoinedCount++] = InOutSpans[SpanIndex];
		}
	}
	InOutSpans.SetNum(JoinedCount);
}

/** Gets the box that holds each disk's triangles, and the stroke points that each disk always takes */
void GetDiskAreas(const FStrokeRuns& InRuns, const FStrokePoints& InStrokePoints, TArray<FBox2d>& OutBoxes, TArray<FStrokePointSpan>& OutSeeds)
{
	OutBoxes.Reset(InRuns.Disks.Num());
	OutSeeds.Reset(InRuns.Disks.Num());

	for (int32 RunIndex = 0; RunIndex < InRuns.Num(); ++RunIndex)
	{
		const int32 RunStart = InRuns.RunStarts[RunIndex];
		const int32 RunEnd = RunStart + InRuns.GetRunChecked(RunIndex).Num();

		for (int32 DiskIndex = RunStart; DiskIndex < RunEnd; ++DiskIndex)
		{
			// The triangles on a disk lie within the disk and its neighbors in the run
			FBox2d Box(ForceInit);
			FStrokePointSpan Seed{ .First = InStrokePoints.Points.Num(), .Last = INDEX_NONE };
			for (int32 NeighborIndex = FMath::Max(DiskIndex - 1, RunStart); NeighborIndex <= FMath::Min(DiskIndex + 1, RunEnd - 1); ++NeighborIndex)
			{
				const Geometry::FCircle2d& Disk = InRuns.Disks[NeighborIndex];
				Box += FBox2d(Disk.Center - FVector2d(Disk.Radius), Disk.Center + FVector2d(Disk.Radius));

				const FStrokePointSpan& Span = InStrokePoints.SpansByPoint[InRuns.PointIndices[NeighborIndex]];
				Seed.First = FMath::Min(Seed.First, Span.First);
				Seed.Last = FMath::Max(Seed.Last, Span.Last);
			}
			OutBoxes.Add(Box);
			OutSeeds.Add(Seed);
		}
	}
}

/** Grid of a stroke's segments that finds the segments whose swept disks can reach a box */
class FSegmentGrid
{
public:
	/** Puts each segment in the cells that its swept disks can reach */
	explicit FSegmentGrid(TConstArrayView<FGeometryStrokePoint> InPoints)
		: SegmentCount(FMath::Max(InPoints.Num() - 1, 0))
	{
		double MaxReach = StrokeReachMargin;
		for (const FGeometryStrokePoint& StrokePoint : InPoints)
		{
			MaxReach = FMath::Max(MaxReach, StrokePoint.Radius + StrokeReachMargin);
		}
		CellSize = 2.0 * MaxReach;
		FoundStamps.Init(INDEX_NONE, SegmentCount);

		// A segment longer than this many steps goes in no cells, so that a very long segment can't fill memory with cells
		constexpr double MaxStepCount = 4096.0;

		for (int32 Segment = 0; Segment < SegmentCount; ++Segment)
		{
			const FVector2d Start(InPoints[Segment].Position);
			const FVector2d End(InPoints[Segment + 1].Position);
			const FVector2d Reach(FMath::Max(InPoints[Segment].Radius, InPoints[Segment + 1].Radius) + StrokeReachMargin);
			const FVector2d BoxMin = Start.ComponentMin(End) - Reach;
			const FVector2d BoxMax = Start.ComponentMax(End) + Reach;

			// A long slanted segment would fill most of the cells of its box. It goes in the cells along it instead, in steps of half a cell.
			// Each step covers up to 3 by 3 cells.
			const double StepLength = 0.5 * CellSize;
			const double SegmentLength = FVector2d::Distance(Start, End);
			if (SegmentLength / StepLength > MaxStepCount)
			{
				LongSegments.Add(Segment);
				continue;
			}

			int32 StepCount = FMath::CeilToInt32(SegmentLength / StepLength);
			if (StepCount < 1)
			{
				StepCount = 1;
			}
			const FIntPoint BoxCellCount = GetCell(BoxMax) - GetCell(BoxMin) + FIntPoint(1, 1);
			if (static_cast<int64>(BoxCellCount.X) * BoxCellCount.Y <= 9 * (static_cast<int64>(StepCount) + 1))
			{
				AddToCells(Segment, BoxMin, BoxMax);
				continue;
			}

			// A step covers half a step more than the reach, so that the steps leave no gap
			const FVector2d StepReach = Reach + FVector2d(0.5 * StepLength);
			for (int32 Step = 0; Step <= StepCount; ++Step)
			{
				const FVector2d Position = FMath::Lerp(Start, End, static_cast<double>(Step) / StepCount);
				AddToCells(Segment, Position - StepReach, Position + StepReach);
			}
		}
	}

	/** Calls the function once with each segment in the cells under the box, and with each long segment */
	void ForEachSegmentNear(const FBox2d& InBox, TFunctionRef<void(int32 InSegment)> InFunction)
	{
		// The box of a disk next to a long segment can span more cells than there are segments. It then gets every segment.
		const FIntPoint MinCell = GetCell(InBox.Min);
		const FIntPoint MaxCell = GetCell(InBox.Max);
		if (static_cast<int64>(MaxCell.X - MinCell.X + 1) * (MaxCell.Y - MinCell.Y + 1) > SegmentCount)
		{
			for (int32 Segment = 0; Segment < SegmentCount; ++Segment)
			{
				InFunction(Segment);
			}
			return;
		}

		// A segment can be in several cells. The stamp of the last query that found it keeps it from coming twice.
		++QueryCount;
		for (int32 CellY = MinCell.Y; CellY <= MaxCell.Y; ++CellY)
		{
			for (int32 CellX = MinCell.X; CellX <= MaxCell.X; ++CellX)
			{
				if (const TArray<int32>* const Segments = SegmentsByCell.Find(FIntPoint(CellX, CellY)))
				{
					for (const int32 Segment : *Segments)
					{
						if (FoundStamps[Segment] != QueryCount)
						{
							FoundStamps[Segment] = QueryCount;
							InFunction(Segment);
						}
					}
				}
			}
		}

		for (const int32 Segment : LongSegments)
		{
			InFunction(Segment);
		}
	}

private:
	/** Returns the cell that holds the position */
	FIntPoint GetCell(const FVector2d& InPosition) const
	{
		return FIntPoint(FMath::FloorToInt32(InPosition.X / CellSize), FMath::FloorToInt32(InPosition.Y / CellSize));
	}

	/** Adds the segment to each cell under the box between the two corners */
	void AddToCells(int32 InSegment, const FVector2d& InMin, const FVector2d& InMax)
	{
		const FIntPoint MinCell = GetCell(InMin);
		const FIntPoint MaxCell = GetCell(InMax);
		for (int32 CellY = MinCell.Y; CellY <= MaxCell.Y; ++CellY)
		{
			for (int32 CellX = MinCell.X; CellX <= MaxCell.X; ++CellX)
			{
				// Segments are added in order, so a segment already in a cell is the cell's last one
				TArray<int32>& CellSegments = SegmentsByCell.FindOrAdd(FIntPoint(CellX, CellY));
				if (CellSegments.IsEmpty() || CellSegments.Last() != InSegment)
				{
					CellSegments.Add(InSegment);
				}
			}
		}
	}

	/** Number of segments in the grid */
	int32 SegmentCount = 0;

	/** Width of a cell, which is twice the farthest reach of a segment's swept disks */
	double CellSize = 1.0;

	/** Segments in each cell, in order */
	TMap<FIntPoint, TArray<int32>> SegmentsByCell;

	/** Segments too long to go in cells, which every query gets */
	TArray<int32> LongSegments;

	/** Number of the last query that found each segment */
	TArray<int32> FoundStamps;

	/** Number of queries so far */
	int32 QueryCount = 0;
};

/** Adds the ranges of a disk with the given spans. One span of at most FGeometryStrokePointRange::MaxCount points becomes one range, and anything else becomes a list. */
void AddDiskRanges(TConstArrayView<FStrokePointSpan> InSpans, int32 InFirstStrokePointIndex, FDiskStrokePointRanges& OutRanges)
{
	constexpr int32 MaxCount = static_cast<int32>(FGeometryStrokePointRange::MaxCount);

	// List ranges hold fewer points, so the pixel shader can stop sooner at a range that can't change a pixel
	constexpr int32 ListedRangeMaxCount = 16;

	const bool bTakesList = InSpans.Num() > 1 || InSpans[0].Last - InSpans[0].First + 1 > MaxCount;
	const int32 RangeMaxCount = bTakesList ? ListedRangeMaxCount : MaxCount;

	// A span splits into ranges that share end points, so every segment is in one of them
	OutRanges.DiskRangeStarts.Add(OutRanges.Ranges.Num());
	for (const FStrokePointSpan& Span : InSpans)
	{
		for (int32 RangeFirst = Span.First; ; RangeFirst += RangeMaxCount - 1)
		{
			const int32 RangeLast = FMath::Min(Span.Last, RangeFirst + RangeMaxCount - 1);
			OutRanges.Ranges.Add(FGeometryStrokePointRange
				{
					.First = static_cast<uint32>(InFirstStrokePointIndex + RangeFirst),
					.Count = static_cast<uint32>(RangeLast - RangeFirst + 1),
				});

			if (RangeLast == Span.Last)
			{
				break;
			}
		}
	}
}

/**
 * Gets, for each disk of the runs, the ranges of stroke points whose disks can cover its triangles. The ranges count from the given index.
 * A disk takes the points around it and its neighbors, and every segment that reaches its triangles, such as where the stroke loops back.
 */
void GetDiskStrokePointRanges(const FStrokeRuns& InRuns, const FStrokePoints& InStrokePoints, int32 InFirstStrokePointIndex, FDiskStrokePointRanges& OutRanges)
{
	// Below this many segment checks, the disks go through every segment instead of building the grid
	constexpr int64 MinGridCheckCount = 1 << 14;

	const TConstArrayView<FGeometryStrokePoint> Points = InStrokePoints.Points;
	const int32 SegmentCount = FMath::Max(Points.Num() - 1, 0);
	const int32 DiskCount = InRuns.Disks.Num();

	TArray<FBox2d> DiskBoxes;
	TArray<FStrokePointSpan> DiskSeeds;
	GetDiskAreas(InRuns, InStrokePoints, DiskBoxes, DiskSeeds);

	TOptional<FSegmentGrid> Grid;
	if (static_cast<int64>(DiskCount) * SegmentCount > MinGridCheckCount)
	{
		Grid.Emplace(Points);
	}

	// A disk marks each segment that reaches its box, so the segments come out in order without sorting
	TBitArray<> ReachedSegments(false, SegmentCount);

	OutRanges.DiskRangeStarts.Reset(DiskCount + 1);
	OutRanges.Ranges.Reset(DiskCount);

	TArray<FStrokePointSpan> Spans;
	for (int32 DiskIndex = 0; DiskIndex < DiskCount; ++DiskIndex)
	{
		const FBox2d& Box = DiskBoxes[DiskIndex];
		const FStrokePointSpan& Seed = DiskSeeds[DiskIndex];

		int32 MinReached = SegmentCount;
		int32 MaxReached = INDEX_NONE;
		auto CheckSegment =
			[&ReachedSegments, &MinReached, &MaxReached, &Box, &Seed, Points](int32 InSegment)
			{
				// The seed's segments go in anyway
				const bool bInSeed = InSegment >= Seed.First && InSegment < Seed.Last;
				if (!bInSeed && DoesSegmentReachBox(Points[InSegment], Points[InSegment + 1], Box))
				{
					ReachedSegments[InSegment] = true;
					MinReached = FMath::Min(MinReached, InSegment);
					MaxReached = FMath::Max(MaxReached, InSegment);
				}
			};

		if (Grid.IsSet())
		{
			Grid->ForEachSegmentNear(Box, CheckSegment);
		}
		else
		{
			for (int32 Segment = 0; Segment < SegmentCount; ++Segment)
			{
				CheckSegment(Segment);
			}
		}

		// Marked segments that follow each other make one span
		Spans.Reset();
		if (MaxReached != INDEX_NONE)
		{
			for (TConstSetBitIterator<> It(ReachedSegments, MinReached); It && It.GetIndex() <= MaxReached; ++It)
			{
				const int32 Segment = It.GetIndex();
				if (!Spans.IsEmpty() && Spans.Last().Last == Segment)
				{
					Spans.Last().Last = Segment + 1;
				}
				else
				{
					Spans.Add(FStrokePointSpan{ .First = Segment, .Last = Segment + 1 });
				}
			}
			ReachedSegments.SetRange(MinReached, MaxReached - MinReached + 1, false);
		}

		// The seed goes in where it belongs, and spans that overlap or share a point join into one
		Spans.Insert(Seed, Algo::LowerBoundBy(Spans, Seed.First, &FStrokePointSpan::First));
		JoinSpans(Spans);

		AddDiskRanges(Spans, InFirstStrokePointIndex, OutRanges);
	}
	OutRanges.DiskRangeStarts.Add(OutRanges.Ranges.Num());
}

} // Anonymous namespace
} // Private

bool HasFadedPoints(TConstArrayView<float> InStrokeOpacities)
{
	return Algo::AnyOf(InStrokeOpacities,
		[](float InStrokeOpacity)
		{
			return InStrokeOpacity < 1.f;
		});
}

bool HasValidPath(TConstArrayView<FVector2f> InPoints)
{
	if (InPoints.IsEmpty())
	{
		return false;
	}

	const FVector2f FirstPoint = InPoints[0];
	for (const FVector2f& Point : InPoints.RightChop(1))
	{
		if (!FirstPoint.Equals(Point))
		{
			return true;
		}
	}
	return false;
}

FGeometrySize GetPolylineGeometrySize(int32 InPointCount, const FPolylineStyle& InStyle)
{
	if (InPointCount <= 0 || InStyle.BrushSize <= 0.f)
	{
		return FGeometrySize();
	}

	const FPolylineStyle Style = Private::ResolveStyle(InStyle, InPointCount);

	FGeometrySize Size;
	Size.Bound = EGeometrySizeBound::UpperBound;

	int32 MaxCircleSegmentCount = 0;
	for (int32 PointIndex = 0; PointIndex < InPointCount; ++PointIndex)
	{
		const int32 CircleSegmentCount = Private::GetCircleSegmentCount(Private::GetDiskRadius(Style, PointIndex));
		MaxCircleSegmentCount = FMath::Max(MaxCircleSegmentCount, CircleSegmentCount);

		if (PointIndex == 0 || PointIndex == InPointCount - 1)
		{
			// An end cap or a single disk need only the circle segment count
			Size.VertexCount += CircleSegmentCount;
			Size.TriangleCount += CircleSegmentCount;
		}
		else
		{
			// A join fills at most its whole disk, plus one point inside the quads
			Size.VertexCount += CircleSegmentCount + 1;
			Size.TriangleCount += CircleSegmentCount + 2;
		}
	}

	// Each segment adds at most four vertices
	const int32 SegmentCount = InPointCount - 1;
	Size.VertexCount += SegmentCount * 4;
	Size.TriangleCount += SegmentCount * 2;

	// If every disk but one is inside another, only one circle is left
	Size.VertexCount = FMath::Max(Size.VertexCount, MaxCircleSegmentCount);
	Size.TriangleCount = FMath::Max(Size.TriangleCount, MaxCircleSegmentCount);
	return Size;
}

void BuildPolylineGeometry(const FGeometryBuilder& InBuilder, TConstArrayView<FVector2f> InPoints, const FPolylineStyle& InStyle)
{
	if (InPoints.IsEmpty() || InStyle.BrushSize <= 0.f)
	{
		return;
	}

	const FPolylineStyle Style = Private::ResolveStyle(InStyle, InPoints.Num());

	Private::FStrokeRuns Runs;
	Private::GatherStrokeRuns(InPoints, Style, Runs);

	if (Style.StrokeOpacities.IsEmpty() || !InBuilder.StrokeOpacity)
	{
		Private::BuildRunsGeometry(InBuilder, Runs, /*InDiskStrokePointRanges*/{});
		return;
	}

	Private::FStrokePoints StrokePoints;
	Private::GatherStrokePoints(InPoints, Style, StrokePoints);

	int32 FirstStrokePointIndex = INDEX_NONE;
	for (const FGeometryStrokePoint& StrokePoint : StrokePoints.Points)
	{
		const int32 StrokePointIndex = InBuilder.StrokeOpacity->AddStrokePoint(StrokePoint);
		if (FirstStrokePointIndex == INDEX_NONE)
		{
			FirstStrokePointIndex = StrokePointIndex;
		}
	}

	Private::FDiskStrokePointRanges DiskStrokePointRanges;
	Private::GetDiskStrokePointRanges(Runs, StrokePoints, FirstStrokePointIndex, DiskStrokePointRanges);

	// Each disk's ranges are added once and in order, since the triangles go back and forth between neighboring disks
	TArray<FGeometryStrokePointRange> DiskRanges;
	DiskRanges.Reserve(DiskStrokePointRanges.Num());
	for (int32 DiskIndex = 0; DiskIndex < DiskStrokePointRanges.Num(); ++DiskIndex)
	{
		DiskRanges.Add(InBuilder.StrokeOpacity->AddStrokePointRanges(DiskStrokePointRanges.GetDiskRanges(DiskIndex)));
	}
	Private::BuildRunsGeometry(InBuilder, Runs, DiskRanges);

	// Vertices the primitive adds after the stroke, such as a lasso's fill, are not part of it
	InBuilder.StrokeOpacity->SetStrokePointRange(FGeometryStrokePointRange());
}

FGeometrySize GetClosedPolylineGeometrySize(TConstArrayView<FVector2f> InPoints, const FPolylineStyle& InStyle)
{
	Private::FClosedPath ClosedPath;
	Private::MakeClosedPath(InPoints, InStyle, ClosedPath);
	return GetPolylineGeometrySize(ClosedPath.Points.Num(), ClosedPath.GetStyle());
}

void BuildClosedPolylineGeometry(const FGeometryBuilder& InBuilder, TConstArrayView<FVector2f> InPoints, const FPolylineStyle& InStyle)
{
	// The path ends where it starts. The two round ends meet there and cover the disk, as a join would.
	Private::FClosedPath ClosedPath;
	Private::MakeClosedPath(InPoints, InStyle, ClosedPath);
	BuildPolylineGeometry(InBuilder, ClosedPath.Points, ClosedPath.GetStyle());
}

} // UE::Doodle
