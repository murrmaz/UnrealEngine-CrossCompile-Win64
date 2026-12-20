// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

// Port of geometry3cpp TMeshAABBTree3

#pragma once

#include "Util/DynamicVector.h"
#include "Intersection/IntrRay3AxisAlignedBox3.h"
#include "Intersection/IntrRay3Triangle3.h"
#include "Intersection/IntrTriangle3Triangle3.h"
#include "Intersection/IntersectionUtil.h"
#include "MeshQueries.h"
#include "Spatial/SpatialInterfaces.h"
#include "Distance/DistTriangle3Triangle3.h"
#include "Async/ParallelFor.h"
#include "Algo/Partition.h"


namespace MeshIntersection
{
	using namespace UE::Geometry;

	/**
	 * Intersection query result types for triangle mesh intersections
	 */
	struct FPointIntersection
	{
		int TriangleID[2];
		FVector3d Point;
	};
	struct FSegmentIntersection
	{
		int TriangleID[2];
		FVector3d Point[2];
	};
	struct FPolygonIntersection
	{
		int TriangleID[2];
		FVector3d Point[6]; // Coplanar tri-tri intersection forms a polygon of at most six points
		int Quantity; // number of points actually used
	};
	struct FIntersectionsQueryResult
	{
		TArray<FPointIntersection> Points;
		TArray<FSegmentIntersection> Segments;
		TArray<FPolygonIntersection> Polygons;
	};
}


namespace UE
{
namespace Geometry
{

using namespace UE::Math;

template <class TriangleMeshType>
class TFastWindingTree;

/** TIntrRay3Triangle3::FindCrossing result for one mesh triangle */
struct FMeshRayCrossing : FRayTriangleCrossingd
{
	int TriangleID = IndexConstants::InvalidID;
};


template <class TriangleMeshType>
class TMeshAABBTree3 : public IMeshSpatial
{
	friend class TFastWindingTree<TriangleMeshType>;

	constexpr static bool bValidatePerAccess = (bool)DO_GUARD_SLOW;

public:
	using MeshType = TriangleMeshType;
	// Returns the axis, 0 to 2, on which to split a set of triangles at tree depth Depth. Box is the bounds of the triangles' centroids.
	using GetSplitAxisFunc = TUniqueFunction<int(int Depth, const FAxisAlignedBox3d& Box)>;

private:
	const TriangleMeshType* Mesh;
	uint64 MeshChangeStamp = 0;
	int TopDownLeafMaxTriCount = 3;

	// Minimum triangle count of a tree split that runs in parallel. Also the minimum batch size of the parallel centroid pass.
	static constexpr int32 ParallelBuildMinTriangles = 1024;
	// Build steps at this depth and deeper run serially. Bounds the nesting of parallel splits on unbalanced trees.
	static constexpr int32 ParallelBuildMaxDepth = 32;

	static GetSplitAxisFunc MakeDefaultSplitAxisFunc()
	{
		return [](int Depth, const FAxisAlignedBox3d&)
		{
			return Depth % 3;
		};
	}
	
	GetSplitAxisFunc GetSplitAxis = MakeDefaultSplitAxisFunc();

	// Boxes of a node's two children
	struct FBoxNode
	{
		FVector3d Center[2];
		FVector3d Extents[2];
		// node index of an internal child, or start of a leaf child's range in TriangleIDs
		int32 Child[2];
		// triangle count of a leaf child, INDEX_NONE for an internal child
		int32 NumTris[2];
	};

	// Traversal stack entry. BoxDistance is the squared distance to the child box for point queries, or the ray parameter where the ray enters it for ray queries.
	struct FStackEntry
	{
		int32 Child;
		int32 NumTris;
		double BoxDistance;
	};
	using FTraversalStack = TArray<FStackEntry, TInlineAllocator<64>>;

	// Pops entries until ShouldVisit(Entry.BoxDistance) passes, and sets Child and NumTris from that entry. Returns false if none passes.
	template<typename ShouldVisitType>
	static bool PopStack(FTraversalStack& Stack, int32& Child, int32& NumTris, ShouldVisitType ShouldVisit)
	{
		while (Stack.Num() > 0)
		{
			const FStackEntry Entry = Stack.Pop(EAllowShrinking::No);
			if (ShouldVisit(Entry.BoxDistance))
			{
				Child = Entry.Child;
				NumTris = Entry.NumTris;
				return true;
			}
		}
		return false;
	}

	// Slab test of a ray against tree boxes padded by Eps
	struct FBoxRayTest
	{
		FVector3d Origin;
		FVector3d InvDirection;
		double Eps;
		// per axis, true if the ray enters a box through its max plane
		bool bNegative[3];

		FBoxRayTest(const FVector3d& OriginIn, const FVector3d& DirectionIn, double EpsIn)
			: Origin(OriginIn), Eps(EpsIn)
		{
			// Zero direction components give infinities. Assign per element to skip the FVector3d constructor's NaN diagnostic.
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				InvDirection[Axis] = 1.0 / DirectionIn[Axis];
				bNegative[Axis] = InvDirection[Axis] < 0.0;
			}
		}

		// Returns the ray parameter where the ray enters the box, 0 if the origin is inside, or TNumericLimits<double>::Max() on a miss
		double BoxT(const FVector3d& Center, const FVector3d& Extents) const
		{
			double TNear = 0.0;
			double TFar = TNumericLimits<double>::Max();
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				const double E = Extents[Axis] + Eps;
				const double TMin = (Center[Axis] - E - Origin[Axis]) * InvDirection[Axis];
				const double TMax = (Center[Axis] + E - Origin[Axis]) * InvDirection[Axis];
				const double TEnter = bNegative[Axis] ? TMax : TMin;
				const double TExit = bNegative[Axis] ? TMin : TMax;
				// An origin on a box plane parallel to the ray gives 0 * inf = NaN. Comparisons with NaN are false and leave TNear and TFar unchanged.
				TNear = (TEnter > TNear) ? TEnter : TNear;
				TFar = (TExit < TFar) ? TExit : TFar;
			}
			return (TNear <= TFar) ? TNear : TNumericLimits<double>::Max();
		}
	};

public:
	static constexpr double DOUBLE_MAX = TNumericLimits<double>::Max();

	TMeshAABBTree3()
	{
		Mesh = nullptr;
	}

	TMeshAABBTree3(const TriangleMeshType* SourceMesh, bool bAutoBuild = true)
	{
		SetMesh(SourceMesh, bAutoBuild);
	}

	void SetMesh(const TriangleMeshType* SourceMesh, bool bAutoBuild = true)
	{
		Mesh = SourceMesh;
		MeshChangeStamp = 0;

		if (bAutoBuild)
		{
			Build();
		}
	}

	const TriangleMeshType* GetMesh() const
	{
		return Mesh;
	}

	/**
	 * @param bAllowUnsafeModifiedMeshQueries if true, then a built tree will still be considered valid even if the mesh change stamp has been modified
	 * @return true if tree is built and mesh is unchanged (identified based on change stamp)
	 */
	bool IsValid(bool bAllowUnsafeModifiedMeshQueries) const 
	{
		checkSlow(RootIndex >= 0);
		if (RootIndex < 0)
		{
			return false;
		}
		if (! bAllowUnsafeModifiedMeshQueries)
		{
			return (MeshChangeStamp == Mesh->GetChangeStamp());
		}
		return true;
	}

	// Build can call GetSplitAxisIn from several threads at once.
	// If the axis it returns has no centroid spread, Build splits on the widest axis instead.
	void SetBuildOptions(int32 MaxBoxTriCount, GetSplitAxisFunc&& GetSplitAxisIn = MakeDefaultSplitAxisFunc())
	{
		TopDownLeafMaxTriCount = MaxBoxTriCount;
		GetSplitAxis = MoveTemp(GetSplitAxisIn);
	}

	void Build()
	{
		BuildTopDown(false);
		MeshChangeStamp = Mesh->GetChangeStamp();
	}

	void Build(const TArray<int32>& TriangleList)
	{
		BuildTopDown(false, TriangleList, TriangleList.Num());
		MeshChangeStamp = Mesh->GetChangeStamp();
	}

	virtual bool SupportsNearestTriangle() const override
	{
		return true;
	}

	/**
	 * Find the triangle closest to P, and distance to it, within distance MaxDist, or return InvalidID
	 * Use MeshQueries.TriangleDistance() to get more information
	 */
	virtual int FindNearestTriangle(
		const FVector3d& P, double& NearestDistSqr,
		const FQueryOptions& Options = FQueryOptions()
	) const override
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return IndexConstants::InvalidID;
			}
		}

		NearestDistSqr = (Options.MaxDistance < DOUBLE_MAX) ? Options.MaxDistance * Options.MaxDistance : DOUBLE_MAX;
		int tNearID = IndexConstants::InvalidID;
		find_nearest_tri(RootIndex, P, NearestDistSqr, tNearID, Options);
		return tNearID;
	}

	/**
	 * Get the overall bounding box of the whole tree
	 */
	FAxisAlignedBox3d GetBoundingBox() const
	{
		if (!ensure(RootIndex >= 0))
		{
			return FAxisAlignedBox3d::Empty();
		}
		else
		{
			return GetBox(RootIndex);
		}
	}

	/**
	 * Convenience function that calls FindNearestTriangle and then finds nearest point
	 * @return nearest point to Point, or Point itself if a nearest point was not found
	 */
	virtual FVector3d FindNearestPoint(
		const FVector3d& Point, const FQueryOptions& Options = FQueryOptions()
	) const
	{
		double NearestDistSqr;
		int32 NearTriID = FindNearestTriangle(Point, NearestDistSqr, Options);
		if (NearTriID >= 0)
		{
			FDistPoint3Triangle3d Query = TMeshQueries<TriangleMeshType>::TriangleDistance(*Mesh, NearTriID, Point);
			return Query.ClosestTrianglePoint;
		}
		return Point;
	}

	/**
	 * Test whether there is any triangle closer than sqrt(ThresholdDistanceSqr) to Point
	 * Note that FQueryOptions::MaxDistance is ignored by this query, as ThresholdDistanceSqr controls the query distance instead
	 * 
	 * @param OutTriangleID  The ID of a triangle (not necessarily the closest) within the distance threshold, or InvalidID if none found.
	 */
	virtual bool IsWithinDistanceSquared(
		const FVector3d& Point, double ThresholdDistanceSqr, int& OutTriangleID, const FQueryOptions& Options = FQueryOptions()
	) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		OutTriangleID = IndexConstants::InvalidID;
		find_nearest_tri<true>(RootIndex, Point, ThresholdDistanceSqr, OutTriangleID, Options);
		return OutTriangleID != IndexConstants::InvalidID;
	}

private:
	// bEarlyStop causes the traversal to stop as soon as any triangle closer than NearestDistSqr is found
	// @return true if an early stop triangle was found
	template<bool bEarlyStop = false>
	bool find_nearest_tri(int IBox, const FVector3d& P, double& NearestDistSqr, int& TID, const FQueryOptions& Options) const
	{
		FTraversalStack Stack;
		int32 Child = GetBoxChild(IBox);
		int32 NumTris = GetBoxNumTris(IBox);
		while (true)
		{
			if (NumTris >= 0)
			{
				for (int32 Idx = Child, EndIdx = Child + NumTris; Idx < EndIdx; ++Idx)
				{
					int ti = TriangleIDs.GetData()[Idx];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					double fTriDistSqr = TMeshQueries<TriangleMeshType>::TriDistanceSqr(*Mesh, ti, P);
					if (fTriDistSqr < NearestDistSqr)
					{
						NearestDistSqr = fTriDistSqr;
						TID = ti;
						if constexpr (bEarlyStop)
						{
							return true;
						}
					}
				}
			}
			else
			{ // internal node, descend closest child first
				const FBoxNode& Node = Nodes.GetData()[Child];
				double fChild1DistSqr = BoxDistanceSqr(Node.Center[0], Node.Extents[0], P);
				double fChild2DistSqr = BoxDistanceSqr(Node.Center[1], Node.Extents[1], P);
				if (fChild1DistSqr < fChild2DistSqr)
				{
					if (fChild1DistSqr < NearestDistSqr)
					{
						Stack.Add({ Node.Child[1], Node.NumTris[1], fChild2DistSqr });
						Child = Node.Child[0];
						NumTris = Node.NumTris[0];
						continue;
					}
				}
				else
				{
					if (fChild2DistSqr < NearestDistSqr)
					{
						Stack.Add({ Node.Child[0], Node.NumTris[0], fChild1DistSqr });
						Child = Node.Child[1];
						NumTris = Node.NumTris[1];
						continue;
					}
				}
			}
			if (!PopStack(Stack, Child, NumTris, [&NearestDistSqr](double DistSqr) { return DistSqr < NearestDistSqr; }))
			{
				return false;
			}
		}
	}




public:
	/**
	 * Find the Vertex closest to P, and distance to it, within distance MaxDist, or return InvalidID
	 */
	virtual int FindNearestVertex(const FVector3d& P, double& NearestDistSqr,
		double MaxDist = TNumericLimits<double>::Max(), const FQueryOptions& Options = FQueryOptions())
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return IndexConstants::InvalidID;
			}
		}

		NearestDistSqr = (MaxDist < DOUBLE_MAX) ? MaxDist * MaxDist : DOUBLE_MAX;
		int NearestVertexID = IndexConstants::InvalidID;
		find_nearest_vertex(RootIndex, P, NearestDistSqr, NearestVertexID, Options);
		return NearestVertexID;
	}


private:
	void find_nearest_vertex(int IBox, const FVector3d& P, double& NearestDistSqr,
		int& NearestVertexID, const FQueryOptions& Options)
	{
		FTraversalStack Stack;
		int32 Child = GetBoxChild(IBox);
		int32 NumTris = GetBoxNumTris(IBox);
		while (true)
		{
			if (NumTris >= 0)
			{
				for (int32 Idx = Child, EndIdx = Child + NumTris; Idx < EndIdx; ++Idx)
				{
					int ti = TriangleIDs.GetData()[Idx];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					FIndex3i Triangle = Mesh->GetTriangle(ti);
					for (int j = 0; j < 3; ++j)
					{
						double VertexDistSqr = DistanceSquared((FVector3d)Mesh->GetVertex(Triangle[j]), P);
						if (VertexDistSqr < NearestDistSqr)
						{
							NearestDistSqr = VertexDistSqr;
							NearestVertexID = Triangle[j];
						}
					}
				}
			}
			else
			{ // internal node, descend closest child first
				const FBoxNode& Node = Nodes.GetData()[Child];
				double fChild1DistSqr = BoxDistanceSqr(Node.Center[0], Node.Extents[0], P);
				double fChild2DistSqr = BoxDistanceSqr(Node.Center[1], Node.Extents[1], P);
				if (fChild1DistSqr < fChild2DistSqr)
				{
					if (fChild1DistSqr < NearestDistSqr)
					{
						Stack.Add({ Node.Child[1], Node.NumTris[1], fChild2DistSqr });
						Child = Node.Child[0];
						NumTris = Node.NumTris[0];
						continue;
					}
				}
				else
				{
					if (fChild2DistSqr < NearestDistSqr)
					{
						Stack.Add({ Node.Child[0], Node.NumTris[0], fChild1DistSqr });
						Child = Node.Child[1];
						NumTris = Node.NumTris[1];
						continue;
					}
				}
			}
			if (!PopStack(Stack, Child, NumTris, [&NearestDistSqr](double DistSqr) { return DistSqr < NearestDistSqr; }))
			{
				return;
			}
		}
	}





public:
	virtual bool SupportsTriangleRayIntersection() const override
	{
		return true;
	}

	inline virtual int FindNearestHitTriangle(
		const FRay3d& Ray, const FQueryOptions& Options = FQueryOptions()) const override
	{
		double NearestT;
		int TID;
		FVector3d BaryCoords;
		FindNearestHitTriangleImpl<FRay3d>(Ray, NearestT, TID, BaryCoords, Options);
		return TID;
	}

	virtual bool FindNearestHitTriangle(const FRay3d& Ray, double& NearestT, int& TID, const FQueryOptions& Options = FQueryOptions()) const override
	{
		FVector3d BaryCoords;
		return FindNearestHitTriangleImpl<FRay3d>(Ray, NearestT, TID, BaryCoords, Options);
	}

	virtual bool FindNearestHitTriangle(
		const FRay3d& Ray, double& NearestT, int& TID, FVector3d& BaryCoords,
		const FQueryOptions& Options = FQueryOptions()) const override
	{
		return FindNearestHitTriangleImpl<FRay3d>(Ray, NearestT, TID, BaryCoords, Options);
	}

	bool FindNearestHitTriangle(
		const FWatertightRay3d& Ray, double& NearestT, int& TID, FVector3d& BaryCoords,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		return FindNearestHitTriangleImpl<FWatertightRay3d>(Ray, NearestT, TID, BaryCoords, Options);
	}
	
	virtual bool FindAllHitTriangles(
		const FRay3d& Ray, TArray<MeshIntersection::FHitIntersectionResult>& OutHits,
		const FQueryOptions& Options = FQueryOptions()) const override
	{
		return FindAllHitTrianglesImpl<FRay3d>(Ray, OutHits, Options);
	}

	bool FindAllHitTriangles(
		const FWatertightRay3d& Ray, TArray<MeshIntersection::FHitIntersectionResult>& OutHits,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		return FindAllHitTrianglesImpl<FWatertightRay3d>(Ray, OutHits, Options);
	}

	/**
	 * Finds every triangle a watertight ray crosses, with crossing signs and degeneracy flags from TIntrRay3Triangle3::FindCrossing, for exact crossing counting such as winding numbers.
	 * Reports every triangle the ray touches within Options.MaxDistance that passes Options.TriangleFilterF.
	 * Degenerate results with Sign 0 may also include triangles the ray misses.
	 * Results are unsorted. OutCrossings is reset first.
	 * @return true if any crossing was found
	 */
	template<typename AllocatorType = FDefaultAllocator>
	bool FindAllRayCrossings(const FWatertightRay3d& Ray, TArray<FMeshRayCrossing, AllocatorType>& OutCrossings, const FQueryOptions& Options = FQueryOptions()) const
	{
		OutCrossings.Reset();
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}
		FindRayCrossings(RootIndex, Ray, OutCrossings, Options);
		return OutCrossings.Num() > 0;
	}
private:

	// Returns the ray parameter at Options.MaxDistance, capped at TNumericLimits<float>::Max()
	template<typename RayType>
	static double GetMaxRayParameter(const RayType& Ray, const FQueryOptions& Options)
	{
		// Treat NaN as unlimited
		if (!(Options.MaxDistance < TNumericLimits<float>::Max()))
		{
			return TNumericLimits<float>::Max();
		}
		if constexpr (std::is_same_v<RayType, FWatertightRay3d>) // FWatertightRay3d supports non-unit directions for precision reasons
		{
			return FMath::Min(Options.MaxDistance / Ray.Direction.Length(), (double)TNumericLimits<float>::Max());
		}
		else // FRay3d uses unit-length direction
		{
			return Options.MaxDistance;
		}
	}

	template<typename RayType>
	bool FindNearestHitTriangleImpl(
		const RayType& Ray, double& NearestT, int& TID, FVector3d& BaryCoords,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		TID = IndexConstants::InvalidID;
		BaryCoords = FVector3d::Zero();

		// Note: using TNumericLimits<float>::Max() here because we need to use <= to compare Box hit
		//   to NearestT, and Box hit returns TNumericLimits<double>::Max() on no-hit. So, if we set
		//   nearestT to TNumericLimits<double>::Max(), then we will test all boxes (!)
		NearestT = GetMaxRayParameter(Ray, Options);

		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		FindHitTriangle(RootIndex, Ray, NearestT, TID, BaryCoords, Options);
		return TID != IndexConstants::InvalidID;
	}

	template<typename RayType>
	bool FindAllHitTrianglesImpl(
		const RayType& Ray, TArray<MeshIntersection::FHitIntersectionResult>& OutHits,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		using HitResult = MeshIntersection::FHitIntersectionResult;
		
		FindHitTriangles(RootIndex, Ray, OutHits, Options);

		if (OutHits.IsEmpty())
		{
			return false;
		}

		// sort all hits by distance		
		OutHits.Sort([](const HitResult& Hit0, const HitResult& Hit1)
		{
			return Hit0.Distance < Hit1.Distance;
		});
		
		return true;
	}

private:
	template<typename RayType = FRay3d>
	void FindHitTriangle(
		int IBox, const RayType& Ray, double& NearestT, int& TID, FVector3d& BaryCoords,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		const FBoxRayTest BoxTest(Ray.Origin, Ray.Direction, GetRayBoxEps(IBox, Ray.Origin));
		FTriangle3d Triangle;
		FTraversalStack Stack;
		int32 Child = GetBoxChild(IBox);
		int32 NumTris = GetBoxNumTris(IBox);
		while (true)
		{
			if (NumTris >= 0)
			{
				for (int32 Idx = Child, EndIdx = Child + NumTris; Idx < EndIdx; ++Idx)
				{
					int ti = TriangleIDs.GetData()[Idx];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}

					Mesh->GetTriVertices(ti, Triangle.V[0], Triangle.V[1], Triangle.V[2]);
					TIntrRay3Triangle3<double, RayType> Query(Ray, Triangle);
					if (Query.Find())
					{
						if (Query.RayParameter < NearestT)
						{
							NearestT = Query.RayParameter;
							TID = ti;
							BaryCoords = Query.TriangleBaryCoords;
						}
					}
				}
			}
			else
			{ // internal node, descend closest child first
				double e = FMathd::ZeroTolerance;
				const FBoxNode& Node = Nodes.GetData()[Child];
				double fChild1T = BoxTest.BoxT(Node.Center[0], Node.Extents[0]);
				double fChild2T = BoxTest.BoxT(Node.Center[1], Node.Extents[1]);
				if (fChild1T < fChild2T)
				{
					if (fChild1T <= NearestT + e)
					{
						Stack.Add({ Node.Child[1], Node.NumTris[1], fChild2T });
						Child = Node.Child[0];
						NumTris = Node.NumTris[0];
						continue;
					}
				}
				else
				{
					if (fChild2T <= NearestT + e)
					{
						Stack.Add({ Node.Child[0], Node.NumTris[0], fChild1T });
						Child = Node.Child[1];
						NumTris = Node.NumTris[1];
						continue;
					}
				}
			}
			if (!PopStack(Stack, Child, NumTris, [&NearestT](double T) { return T <= NearestT + FMathd::ZeroTolerance; }))
			{
				return;
			}
		}
	}

	template<typename RayType = FRay3d>
	void FindHitTriangles(
		int IBox, const RayType& Ray, TArray<MeshIntersection::FHitIntersectionResult>& Intersections,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		ForEachTriangleInBoxesOnRay(IBox, Ray, Options, [&Ray, &Intersections](int TID, const FTriangle3d& Triangle, double MaxT)
		{
			TIntrRay3Triangle3<double, RayType> Query(Ray, Triangle);
			if (Query.Find() && Query.RayParameter <= MaxT)
			{
				MeshIntersection::FHitIntersectionResult NewIntersection({TID, Query.RayParameter, Query.TriangleBaryCoords});
				Intersections.Emplace(MoveTemp(NewIntersection));
			}
		});
	}

	template<typename AllocatorType>
	void FindRayCrossings(int IBox, const FWatertightRay3d& Ray, TArray<FMeshRayCrossing, AllocatorType>& Crossings, const FQueryOptions& Options) const
	{
		ForEachTriangleInBoxesOnRay(IBox, Ray, Options, [&Ray, &Crossings](int TID, const FTriangle3d& Triangle, double MaxT)
		{
			FRayTriangleCrossingd Crossing;
			if (TIntrRay3Triangle3<double, FWatertightRay3d>::FindCrossing(Ray, Triangle, Crossing) && Crossing.RayParameter <= MaxT)
			{
				Crossings.Add(FMeshRayCrossing{ Crossing, TID });
			}
		});
	}

	// Calls TriangleFunc(TID, Triangle, MaxT) for every triangle passing Options.TriangleFilterF in the leaf boxes the ray reaches within MaxT.
	// MaxT is GetMaxRayParameter plus a small tolerance. Descends into the closer child box first.
	template<typename RayType, typename TriangleFuncType>
	void ForEachTriangleInBoxesOnRay(int IBox, const RayType& Ray, const FQueryOptions& Options, TriangleFuncType&& TriangleFunc) const
	{
		// Note: using TNumericLimits<float>::Max() here because we need to use <= to compare Box hit
        //   to MaxDistance, and Box hit returns TNumericLimits<double>::Max() on no-hit. So, if we set
        //   MaxDistance to TNumericLimits<double>::Max(), then we will test all boxes (!)
        const double MaxRayParameter = GetMaxRayParameter(Ray, Options);
		static constexpr double e = FMathd::ZeroTolerance;
		const double MaxT = MaxRayParameter + e;

		const FBoxRayTest BoxTest(Ray.Origin, Ray.Direction, GetRayBoxEps(IBox, Ray.Origin));
		FTriangle3d Triangle;
		FTraversalStack Stack;
		int32 Child = GetBoxChild(IBox);
		int32 NumTris = GetBoxNumTris(IBox);
		while (true)
		{
			if (NumTris >= 0)
			{
				for (int32 Idx = Child, EndIdx = Child + NumTris; Idx < EndIdx; ++Idx)
				{
					int ti = TriangleIDs.GetData()[Idx];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}

					Mesh->GetTriVertices(ti, Triangle.V[0], Triangle.V[1], Triangle.V[2]);
					TriangleFunc(ti, Triangle, MaxT);
				}
			}
			else
			{ // internal node, descend closest child first
				const FBoxNode& Node = Nodes.GetData()[Child];
				double fChild1T = BoxTest.BoxT(Node.Center[0], Node.Extents[0]);
				double fChild2T = BoxTest.BoxT(Node.Center[1], Node.Extents[1]);
				if (fChild1T < fChild2T)
				{
					if (fChild1T <= MaxT)
					{
						Stack.Add({ Node.Child[1], Node.NumTris[1], fChild2T });
						Child = Node.Child[0];
						NumTris = Node.NumTris[0];
						continue;
					}
				}
				else
				{
					if (fChild2T <= MaxT)
					{
						Stack.Add({ Node.Child[0], Node.NumTris[0], fChild1T });
						Child = Node.Child[1];
						NumTris = Node.NumTris[1];
						continue;
					}
				}
			}
			if (!PopStack(Stack, Child, NumTris, [MaxT](double T) { return T <= MaxT; }))
			{
				return;
			}
		}
	}

public:
	/**
	 * @return true if ray hits the mesh at some point (doesn't necessarily find the nearest hit).
	 */
	virtual bool TestAnyHitTriangle(const FRay3d& Ray, const FQueryOptions& Options = FQueryOptions()) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		double MaxDistance = (Options.MaxDistance < TNumericLimits<float>::Max()) ? Options.MaxDistance : TNumericLimits<float>::Max();
		int32 HitTID = IndexConstants::InvalidID;
		bool bFoundHit = TestAnyHitTriangle(RootIndex, Ray, HitTID, MaxDistance, Options);
		return bFoundHit;
	}

private:
	bool TestAnyHitTriangle(
		int IBox, const FRay3d& Ray, int32& HitTIDOut, double MaxDistance,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		const FBoxRayTest BoxTest(Ray.Origin, Ray.Direction, GetRayBoxEps(IBox, Ray.Origin));
		double e = FMathd::ZeroTolerance;
		FVector3d A, B, C;
		FTraversalStack Stack;
		int32 Child = GetBoxChild(IBox);
		int32 NumTris = GetBoxNumTris(IBox);
		while (true)
		{
			if (NumTris >= 0)
			{
				for (int32 Idx = Child, EndIdx = Child + NumTris; Idx < EndIdx; ++Idx)
				{
					int ti = TriangleIDs.GetData()[Idx];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					Mesh->GetTriVertices(ti, A, B, C);
					double RayT;
					FVector3d BaryCoords;
					EIntersectionType IntersectionType;
					if (FIntrRay3Triangle3d::FindIntersection(Ray, FTriangle3d(A, B, C), RayT, BaryCoords, IntersectionType) && RayT < Options.MaxDistance)
					{
						return true;
					}
				}
			}
			else
			{ // internal node, descend closest child first
				const FBoxNode& Node = Nodes.GetData()[Child];
				double fChild1T = BoxTest.BoxT(Node.Center[0], Node.Extents[0]);
				double fChild2T = BoxTest.BoxT(Node.Center[1], Node.Extents[1]);
				if (fChild1T < fChild2T)
				{
					if (fChild1T <= MaxDistance + e)
					{
						Stack.Add({ Node.Child[1], Node.NumTris[1], fChild2T });
						Child = Node.Child[0];
						NumTris = Node.NumTris[0];
						continue;
					}
				}
				else
				{
					if (fChild2T <= MaxDistance + e)
					{
						Stack.Add({ Node.Child[0], Node.NumTris[0], fChild1T });
						Child = Node.Child[1];
						NumTris = Node.NumTris[1];
						continue;
					}
				}
			}
			if (!PopStack(Stack, Child, NumTris, [MaxDistance, e](double T) { return T <= MaxDistance + e; }))
			{
				return false;
			}
		}
	}




public:
	/**
	 * Find nearest pair of triangles on this tree with OtherTree, within Options.MaxDistance.
	 * TransformF transforms vertices of OtherTree into our coordinates. can be null.
	 * returns triangle-id pair (my_tri,other_tri), or FIndex2i::Invalid if not found within max_dist
	 * Use MeshQueries.TrianglesDistance() to get more information
	 * Note: Only uses MaxDistance from Options; OtherTreeOptions.MaxDistance is not used
	 */
	virtual FIndex2i FindNearestTriangles(
		TMeshAABBTree3& OtherTree, const TFunction<FVector3d(const FVector3d&)>& TransformF,
		double& Distance, const FQueryOptions& Options = FQueryOptions(), const FQueryOptions& OtherTreeOptions = FQueryOptions()
	)
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return FIndex2i::Invalid();
			}
		}

		double NearestSqr = FMathd::MaxReal;
		if (Options.MaxDistance < FMathd::MaxReal)
		{
			NearestSqr = Options.MaxDistance * Options.MaxDistance;
		}
		FIndex2i NearestPair = FIndex2i::Invalid();

		find_nearest_triangles(RootIndex, OtherTree, TransformF, OtherTree.RootIndex, 0, NearestSqr, NearestPair, Options, OtherTreeOptions);
		Distance = (NearestSqr < FMathd::MaxReal) ? FMathd::Sqrt(NearestSqr) : FMathd::MaxReal;
		return NearestPair;
	}



	virtual bool SupportsPointContainment() const override
	{
		return false;
	}

	virtual bool IsInside(const FVector3d& P) const override
	{
		return false;
	}

	class FTreeTraversal
	{
	public:
		// The traversal is terminated at the current node if this function returns false
		TFunction<bool(const FAxisAlignedBox3d&, int)> NextBoxF = [](const FAxisAlignedBox3d& Box, int Depth) { return true; };

		// These functions are called in sequence if NextBoxF returned true and the current node is a leaf
		TFunction<void(int, int)> BeginBoxTrianglesF = [](int BoxID, int Depth) {};
		TFunction<void(int)> NextTriangleF = [](int TriangleID) {}; // Call may be skipped by TriangleFilterF
		TFunction<void(int)> EndBoxTrianglesF = [](int BoxID) {};
	};

	/**
	 * Hierarchically descend through the tree Nodes, calling the FTreeTraversal functions at each level
	 */
	virtual void DoTraversal(FTreeTraversal& Traversal, const FQueryOptions& Options = FQueryOptions()) const
	{
		TraverseTree(Traversal.NextBoxF, Traversal.BeginBoxTrianglesF, Traversal.NextTriangleF, Traversal.EndBoxTrianglesF, Options);
	}

	/**
	 * Descends through the tree like DoTraversal, with the same calls in the same order, but takes callables.
	 * Example, collecting the triangles in leaves whose boxes intersect QueryBox:
	 *   TArray<int32> TIDs;
	 *   Tree.TraverseTree(
	 *       [&QueryBox](const FAxisAlignedBox3d& Box, int Depth) { return Box.Intersects(QueryBox); },
	 *       [](int BoxID, int Depth) {},
	 *       [&TIDs](int TID) { TIDs.Add(TID); },
	 *       [](int BoxID) {});
	 * BoxF(const FAxisAlignedBox3d& Box, int Depth) returns false to skip the subtree of Box.
	 * For each accepted leaf box, calls BeginLeafF(int BoxID, int Depth), TriangleF(int TriangleID) per triangle passing TriangleFilterF, then EndLeafF(int BoxID).
	 */
	template<typename BoxFuncType, typename BeginLeafFuncType, typename TriangleFuncType, typename EndLeafFuncType>
	void TraverseTree(BoxFuncType&& BoxF, BeginLeafFuncType&& BeginLeafF, TriangleFuncType&& TriangleF, EndLeafFuncType&& EndLeafF,
		const FQueryOptions& Options = FQueryOptions()) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return;
			}
		}

		if (BoxF(GetBox(RootIndex), 0))
		{
			TraverseAcceptedBox(RootIndex, 0, BoxF, BeginLeafF, TriangleF, EndLeafF, Options);
		}
	}

	/**
	 * Visits the triangles in leaves whose boxes overlap or touch QueryBox. Skips triangles that fail Options.TriangleFilterF.
	 * This visits every triangle whose bounds overlap or touch QueryBox, along with the others in its leaf. An empty QueryBox visits nothing.
	 * Example, counting the triangles whose bounds overlap or touch QueryBox:
	 *   int32 Count = 0;
	 *   Tree.ForEachTriangleInLeavesOverlappingBox(QueryBox, [&Mesh, &QueryBox, &Count](int TID, bool bInsideQueryBox)
	 *   {
	 *       if (!bInsideQueryBox)
	 *       {
	 *           const FAxisAlignedBox3d Bounds = TMeshQueries<FDynamicMesh3>::GetTriBounds(Mesh, TID);
	 *           if (Bounds.Max.X < QueryBox.Min.X || Bounds.Min.X > QueryBox.Max.X || ...)
	 *           {
	 *               return;
	 *           }
	 *       }
	 *       ++Count;
	 *   });
	 * bInsideQueryBox is true if the leaf box or one of its ancestors lies inside QueryBox. The triangle's bounds then lie inside QueryBox too, so skip its bounds test.
	 */
	template<typename TriangleFuncType>
	void ForEachTriangleInLeavesOverlappingBox(const FAxisAlignedBox3d& QueryBox, TriangleFuncType&& TriangleF, const FQueryOptions& Options = FQueryOptions()) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return;
			}
		}
		if (QueryBox.IsEmpty())
		{
			return;
		}

		bool bInside = false;
		if (!BoxOverlapsQueryBox(RootIndex, QueryBox, bInside))
		{
			return;
		}

		// Overlapping boxes not yet visited, as BoxID, or -(BoxID + 1) for a box inside QueryBox
		TArray<int32, TInlineAllocator<64>> Stack;
		int32 IBox = RootIndex;
		while (true)
		{
			int32 StartIdx = 0;
			int32 EndIdx = 0;
			if (bInside)
			{
				// A subtree's leaves are contiguous in TriangleIDs, from its leftmost to its rightmost leaf
				int32 First = IBox;
				while (!IsLeafBox(First))
				{
					First = 2 * GetBoxChild(First);
				}
				int32 Last = IBox;
				while (!IsLeafBox(Last))
				{
					Last = 2 * GetBoxChild(Last) + 1;
				}
				StartIdx = GetBoxChild(First);
				EndIdx = GetBoxChild(Last) + GetBoxNumTris(Last);
			}
			else if (IsLeafBox(IBox))
			{
				StartIdx = GetBoxChild(IBox);
				EndIdx = StartIdx + GetBoxNumTris(IBox);
			}
			else
			{
				const int32 Node = GetBoxChild(IBox);
				bool bInside0 = false;
				bool bInside1 = false;
				const bool bOverlaps0 = BoxOverlapsQueryBox(2 * Node, QueryBox, bInside0);
				const bool bOverlaps1 = BoxOverlapsQueryBox(2 * Node + 1, QueryBox, bInside1);
				if (bOverlaps1)
				{
					Stack.Add(bInside1 ? -(2 * Node + 1) - 1 : 2 * Node + 1);
				}
				if (bOverlaps0)
				{
					IBox = 2 * Node;
					bInside = bInside0;
					continue;
				}
			}

			for (int32 Idx = StartIdx; Idx < EndIdx; ++Idx)
			{
				const int TID = TriangleIDs.GetData()[Idx];
				if (Options.TriangleFilterF == nullptr || Options.TriangleFilterF(TID))
				{
					TriangleF(TID, bInside);
				}
			}

			if (Stack.Num() == 0)
			{
				return;
			}
			const int32 Entry = Stack.Pop(EAllowShrinking::No);
			bInside = Entry < 0;
			IBox = bInside ? -Entry - 1 : Entry;
		}
	}

private:
	// Visits box IBox and its subtree depth-first. BoxF must already have accepted IBox. Calls BoxF on each child just before visiting the child's subtree, child 0 first.
	template<typename BoxFuncType, typename BeginLeafFuncType, typename TriangleFuncType, typename EndLeafFuncType>
	void TraverseAcceptedBox(int IBox, int Depth, BoxFuncType& BoxF, BeginLeafFuncType& BeginLeafF, TriangleFuncType& TriangleF, EndLeafFuncType& EndLeafF,
		const FQueryOptions& Options) const
	{
		// Child 1 boxes to test with BoxF after the subtree of their sibling
		struct FPendingBox
		{
			int32 BoxID;
			int32 Depth;
		};
		TArray<FPendingBox, TInlineAllocator<64>> Stack;
		while (true)
		{
			if (IsLeafBox(IBox))
			{
				VisitLeafBox(IBox, Depth, BeginLeafF, TriangleF, EndLeafF, Options);
			}
			else
			{
				const int32 Node = GetBoxChild(IBox);
				++Depth;
				if (BoxF(GetBox(2 * Node), Depth))
				{
					if (!IsLeafBox(2 * Node))
					{
						Stack.Add({2 * Node + 1, Depth});
						IBox = 2 * Node;
						continue;
					}
					VisitLeafBox(2 * Node, Depth, BeginLeafF, TriangleF, EndLeafF, Options);
				}
				if (BoxF(GetBox(2 * Node + 1), Depth))
				{
					IBox = 2 * Node + 1;
					continue;
				}
			}

			bool bFound = false;
			while (Stack.Num() > 0)
			{
				const FPendingBox Next = Stack.Pop(EAllowShrinking::No);
				if (BoxF(GetBox(Next.BoxID), Next.Depth))
				{
					IBox = Next.BoxID;
					Depth = Next.Depth;
					bFound = true;
					break;
				}
			}
			if (!bFound)
			{
				return;
			}
		}
	}

	template<typename BeginLeafFuncType, typename TriangleFuncType, typename EndLeafFuncType>
	void VisitLeafBox(int IBox, int Depth, BeginLeafFuncType& BeginLeafF, TriangleFuncType& TriangleF, EndLeafFuncType& EndLeafF, const FQueryOptions& Options) const
	{
		BeginLeafF(IBox, Depth);
		for (int32 Idx = GetBoxChild(IBox), EndIdx = Idx + GetBoxNumTris(IBox); Idx < EndIdx; ++Idx)
		{
			const int TID = TriangleIDs.GetData()[Idx];
			if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(TID) == false)
			{
				continue;
			}
			TriangleF(TID);
		}
		EndLeafF(IBox);
	}

	// Returns true if box IBox overlaps or touches QueryBox. Sets bInside if the box lies inside QueryBox.
	bool BoxOverlapsQueryBox(int IBox, const FAxisAlignedBox3d& QueryBox, bool& bInside) const
	{
		const FVector3d& C = GetBoxCenter(IBox);
		const FVector3d& E = GetBoxExtents(IBox);
		const FVector3d Min = C - E;
		const FVector3d Max = C + E;
		if (Max.X < QueryBox.Min.X || Max.Y < QueryBox.Min.Y || Max.Z < QueryBox.Min.Z
			|| Min.X > QueryBox.Max.X || Min.Y > QueryBox.Max.Y || Min.Z > QueryBox.Max.Z)
		{
			return false;
		}
		bInside = Min.X >= QueryBox.Min.X && Min.Y >= QueryBox.Min.Y && Min.Z >= QueryBox.Min.Z
			&& Max.X <= QueryBox.Max.X && Max.Y <= QueryBox.Max.Y && Max.Z <= QueryBox.Max.Z;
		return true;
	}


public:
	/**
	 * return true if *any* triangle of TestMesh intersects with our tree.
	 * If TestMeshBounds is not empty, only test collision if the provided bounding box intersects the root AABB box
	 * Use TransformF to transform vertices of TestMesh into space of this tree.
	 */
	virtual bool TestIntersection(
		const TriangleMeshType* TestMesh, FAxisAlignedBox3d TestMeshBounds = FAxisAlignedBox3d::Empty(),
		const TFunction<FVector3d(const FVector3d&)>& TransformF = nullptr,
		const FQueryOptions& Options = FQueryOptions()
	) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		if (!TestMeshBounds.IsEmpty())
		{
			if (TransformF != nullptr)
			{
				TestMeshBounds = FAxisAlignedBox3d(TestMeshBounds,
					[&](const FVector3d& P) { return TransformF(P); });
			}
			if (box_box_intersect(RootIndex, TestMeshBounds) == false)
			{
				return false;
			}
		}

		FTriangle3d TestTri;
		for (int TID = 0, N = TestMesh->MaxTriangleID(); TID < N; TID++)
		{
			if (TransformF != nullptr)
			{
				FIndex3i Tri = TestMesh->GetTriangle(TID);
				TestTri.V[0] = TransformF((FVector3d)TestMesh->GetVertex(Tri.A));
				TestTri.V[1] = TransformF((FVector3d)TestMesh->GetVertex(Tri.B));
				TestTri.V[2] = TransformF((FVector3d)TestMesh->GetVertex(Tri.C));
			}
			else
			{
				TestMesh->GetTriVertices(TID, TestTri.V[0], TestTri.V[1], TestTri.V[2]);
			}
			if (TestIntersection(TestTri, Options))
			{
				return true;
			}
		}
		return false;
	}


	/**
	 * Returns true if there is *any* intersection between our mesh and 'other' mesh.
	 * TransformF takes vertices of OtherTree into our tree - can be null if in same coord space
	 */
	virtual bool TestIntersection(
		const TMeshAABBTree3& OtherTree,
		const TFunction<FVector3d(const FVector3d&)>& TransformF = nullptr,
		const FQueryOptions& Options = FQueryOptions(), const FQueryOptions& OtherTreeOptions = FQueryOptions()
	) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		if (find_any_intersection(RootIndex, OtherTree, TransformF, OtherTree.RootIndex, 0,
			[this](const FTriangle3d& A, const FTriangle3d& B)
			{
				return TMeshAABBTree3<TriangleMeshType>::TriangleIntersectionFilter(A, B);
			}, Options, OtherTreeOptions))
		{
			return true;
		}

		return false;
	}

	/**
	 * Returns true if triangle intersects any triangle of our mesh
	 */
	virtual bool TestIntersection(
		const FTriangle3d& Triangle,
		const FQueryOptions& Options = FQueryOptions()
	) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		FAxisAlignedBox3d triBounds(Triangle.V[0], Triangle.V[1], Triangle.V[2]);
		int interTri = find_any_intersection(RootIndex, Triangle, triBounds,
			[](const FTriangle3d& A, const FTriangle3d& B)
			{
				return TMeshAABBTree3<TriangleMeshType>::TriangleIntersectionFilter(A, B);
			},
		Options);
		return (interTri >= 0);
	}


	/**
	 * Compute all intersections between two meshes.
	 * TransformF argument transforms vertices of OtherTree to our tree (can be null if in same coord space)
	 * Returns pairs of intersecting triangles, which could intersect in either point or segment
	 * Currently *does not* return coplanar intersections.
	 */
	virtual MeshIntersection::FIntersectionsQueryResult FindAllIntersections(
		const TMeshAABBTree3& OtherTree, const TFunction<FVector3d(const FVector3d&)>& TransformF = nullptr,
		const FQueryOptions& Options = FQueryOptions(), const FQueryOptions& OtherTreeOptions = FQueryOptions(),
		TFunction<bool(FIntrTriangle3Triangle3d&)> IntersectionFn = nullptr
	) const
	{
		if (!IntersectionFn)
		{
			IntersectionFn = [](FIntrTriangle3Triangle3d& Intr)
			{
				return TMeshAABBTree3<TriangleMeshType>::TriangleIntersection(Intr);
			};
		}

		MeshIntersection::FIntersectionsQueryResult result;

		if ( ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false )
		{
			return result;
		}

		find_intersections(RootIndex, OtherTree, TransformF, OtherTree.RootIndex, 0, result, 
						   IntersectionFn, Options, OtherTreeOptions);

		return result;
	}

	/**
	 * Compute self intersections on our mesh.
	 * Returns pairs of intersecting triangles, which could intersect in either point or segment
	 * Currently *does not* return coplanar intersections.
	 *
	 * @param bIgnoreTopoConnected Ignore intersections between triangles that share a vertex (if false a lot of triangles that simply share an edge will be counted as self intersecting)
	 */
	virtual MeshIntersection::FIntersectionsQueryResult FindAllSelfIntersections(
		bool bIgnoreTopoConnected = true,
		const FQueryOptions& Options = FQueryOptions(),
		TFunction<bool(FIntrTriangle3Triangle3d&)> IntersectionFn = nullptr
	) const
	{
		if (!IntersectionFn)
		{
			IntersectionFn = [](FIntrTriangle3Triangle3d& Intr)
			{
				return TMeshAABBTree3<TriangleMeshType>::TriangleIntersection(Intr);
			};
		}

		MeshIntersection::FIntersectionsQueryResult Result;

		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return Result;
			}
		}

		find_self_intersections(&Result, bIgnoreTopoConnected, IntersectionFn, Options);

		return Result;
	}

	virtual bool TestSelfIntersection(bool bIgnoreTopoConnected = true, const FQueryOptions& Options = FQueryOptions()) const
	{
		if constexpr (bValidatePerAccess)
		{
			if (ensure(IsValid(Options.bAllowUnsafeModifiedMeshQueries)) == false)
			{
				return false;
			}
		}

		return find_self_intersections(nullptr, bIgnoreTopoConnected, 
			[](FIntrTriangle3Triangle3d& Intr)
			{
				// only compute the boolean test value, and manually set result, to skip computing the actual intersection
				bool bIsIntersecting = TMeshAABBTree3<TriangleMeshType>::TriangleIntersectionFilter(Intr.GetTriangle0(), Intr.GetTriangle1());
				Intr.SetResult(bIsIntersecting);
				return bIsIntersecting;
			},
			Options);
	}


private:
	//
	// Internals - data structures, construction, etc
	//

	const FVector3d& GetBoxCenter(int IBox) const
	{
		checkSlow(Nodes.IsValidIndex(IBox >> 1));
		return Nodes.GetData()[IBox >> 1].Center[IBox & 1];
	}

	const FVector3d& GetBoxExtents(int IBox) const
	{
		checkSlow(Nodes.IsValidIndex(IBox >> 1));
		return Nodes.GetData()[IBox >> 1].Extents[IBox & 1];
	}

	// Returns the child node index of an internal box, or the start of a leaf box's range in TriangleIDs
	int32 GetBoxChild(int IBox) const
	{
		checkSlow(Nodes.IsValidIndex(IBox >> 1));
		return Nodes.GetData()[IBox >> 1].Child[IBox & 1];
	}

	// Returns the triangle count of a leaf box, INDEX_NONE for an internal box
	int32 GetBoxNumTris(int IBox) const
	{
		checkSlow(Nodes.IsValidIndex(IBox >> 1));
		return Nodes.GetData()[IBox >> 1].NumTris[IBox & 1];
	}

	bool IsLeafBox(int IBox) const
	{
		return GetBoxNumTris(IBox) >= 0;
	}

	FAxisAlignedBox3d GetBox(int IBox) const
	{
		const FVector3d& c = GetBoxCenter(IBox);
		const FVector3d& e = GetBoxExtents(IBox);
		FVector3d Min = c - e, Max = c + e;
		return FAxisAlignedBox3d(Min, Max);
	}
	FAxisAlignedBox3d GetBox(int iBox, const TFunction<FVector3d(const FVector3d&)>& TransformF) const
	{
		if (TransformF != nullptr)
		{
			FAxisAlignedBox3d box = GetBox(iBox);
			return FAxisAlignedBox3d(box, 
				[&](const FVector3d& P) { return TransformF(P); });
		}
		else
		{
			return GetBox(iBox);
		}
	}

	FAxisAlignedBox3d GetBoxEps(int IBox, double Epsilon = FMathd::ZeroTolerance) const
	{
		const FVector3d& c = GetBoxCenter(IBox);
		FVector3d e = GetBoxExtents(IBox);
		e[0] += Epsilon;
		e[1] += Epsilon;
		e[2] += Epsilon;
		FVector3d Min = c - e, Max = c + e;
		return FAxisAlignedBox3d(Min, Max);
	}

private:
	// TODO: move BoxEps to IMeshSpatial::FQueryOptions
	double BoxEps = FMathd::ZeroTolerance;
public:

	/**
	 * Sets how far box tests pad tree boxes. Use the distance within which leaf tests accept a triangle, such as the tri-tri test's tolerance.
	 * TODO: move into the IMeshSpatial::FQueryOptions and delete this function
	 */
	void SetTolerance(double Tolerance)
	{
		BoxEps = FMath::Max(Tolerance, 0.0);
	}

private:
	// Returns BoxEps raised above the slab test's rounding error for rays from Origin into the boxes below IBox
	double GetRayBoxEps(int32 IBox, const FVector3d& Origin) const
	{
		const double MaxBoxCoord = (GetBoxCenter(IBox).GetAbs() + GetBoxExtents(IBox)).GetMax();
		return FMath::Max(BoxEps, 16.0 * FMathd::Epsilon * (Origin.GetAbsMax() + MaxBoxCoord));
	}

	double BoxDistanceSqr(int IBox, const FVector3d& V) const
	{
		return BoxDistanceSqr(GetBoxCenter(IBox), GetBoxExtents(IBox), V);
	}

	static double BoxDistanceSqr(const FVector3d& c, const FVector3d& e, const FVector3d& V)
	{
		// per-axis delta is max(abs(P-c) - e, 0)... ?
		double dx = FMath::Max(fabs(V.X - c.X) - e.X, 0.0);
		double dy = FMath::Max(fabs(V.Y - c.Y) - e.Y, 0.0);
		double dz = FMath::Max(fabs(V.Z - c.Z) - e.Z, 0.0);
		return dx * dx + dy * dy + dz * dz;
	}

	bool box_contains(int IBox, const FVector3d& P) const
	{
		FAxisAlignedBox3d Box = GetBoxEps(IBox, BoxEps);
		return Box.Contains(P);
	}

	bool box_box_intersect(int IBox, const FAxisAlignedBox3d& TestBox) const
	{
		// [TODO] could compute this w/o constructing box
		FAxisAlignedBox3d Box = GetBoxEps(IBox, BoxEps);

		return Box.Intersects(TestBox);
	}

public:
	SIZE_T GetByteCount() const
	{
		return Nodes.GetAllocatedSize() + TriangleIDs.GetAllocatedSize();
	}

private:
	// Depth-first. Box ID 2*N+K is child box K of node N. Node 0 holds the root box as child box 0.
	TArray<FBoxNode> Nodes;

	// triangles of all leaves, in depth-first leaf order
	TArray<int32> TriangleIDs;

	// box ID of the root box, INDEX_NONE before the tree is built
	int RootIndex = INDEX_NONE;


	void BuildTopDown(bool bSorted)
	{
		TArray<int> Triangles;
		Triangles.Reserve(Mesh->TriangleCount());
		for (int ti = 0; ti < Mesh->MaxTriangleID(); ti++)
		{
			if (Mesh->IsTriangle(ti))
			{
				Triangles.Add(ti);
			}
		}
		BuildTopDown(Triangles);
	}


	template<typename TriIndexEnumerable>
	void BuildTopDown(bool bSorted, TriIndexEnumerable TriangleList, int32 NumTriangles)
	{
		TArray<int> Triangles;
		Triangles.Reserve(NumTriangles);
		for (int32 ti : TriangleList)
		{
			if (Mesh->IsTriangle(ti))
			{
				Triangles.Add(ti);
			}
		}
		BuildTopDown(Triangles);
	}


	// A triangle and its centroid
	struct FBuildTriangle
	{
		FVector3d Center;
		int32 TID;
	};

	void BuildTopDown(TArray<int>& Triangles)
	{
		TArray<FBuildTriangle> BuildTris;
		BuildTris.SetNumUninitialized(Triangles.Num());
		ParallelFor(TEXT("MeshAABBTree3 Centroids"), Triangles.Num(), ParallelBuildMinTriangles, [this, &Triangles, &BuildTris](int32 Index)
		{
			BuildTris[Index] = { TMeshQueries<TriangleMeshType>::GetTriCentroid(*Mesh, Triangles[Index]), Triangles[Index] };
		});

		// Skip triangles with infinite/garbage vertices
		BuildTris.RemoveAll([](const FBuildTriangle& Tri)
		{
			const double d2 = Tri.Center.SquaredLength();
			return FMathd::IsNaN(d2) || !FMathd::IsFinite(d2);
		});
		const int32 NumTriangles = BuildTris.Num();

		FAxisAlignedBox3d RootBox;
		if (NumTriangles < ParallelBuildMinTriangles)
		{
			// A tree over N triangles has at most N - 1 internal nodes, because every split leaves at least one triangle on each side.
			// The estimate assumes leaves at least half full. A lopsided split can exceed it, and appends then grow Nodes.
			const int32 LeafTriCount = FMath::Max(TopDownLeafMaxTriCount, 1);
			Nodes.Reset(FMath::Min(NumTriangles, 2 * (NumTriangles / LeafTriCount)) + 1);
			Nodes.AddZeroed();
			SplitTriSetMidpoint(BuildTris, 0, NumTriangles, 0, TopDownLeafMaxTriCount, 0, 0, INDEX_NONE, RootBox);
			Nodes.Shrink();
		}
		else
		{
			// The tree's internal nodes take at most NumTriangles - 1 slots, starting at slot 1
			Nodes.SetNumUninitialized(NumTriangles);
			FMemory::Memzero(Nodes[0]);
			SplitTriSetMidpoint(BuildTris, 0, NumTriangles, 0, TopDownLeafMaxTriCount, 0, 0, 1, RootBox);
			CompactNodes();
		}

		// SplitTriSetMidpoint leaves BuildTris in depth-first leaf order, and leaf ranges index into it
		Triangles.SetNum(NumTriangles);
		for (int32 Index = 0; Index < NumTriangles; ++Index)
		{
			Triangles[Index] = BuildTris[Index].TID;
		}
		TriangleIDs = MoveTemp(Triangles);
		TriangleIDs.Shrink();
		RootIndex = 0;
	}


	// NodeSlot is the slot for the node of an internal range, or INDEX_NONE to append nodes in creation order
	void SplitTriSetMidpoint(
		TArray<FBuildTriangle>& BuildTris,
		int IStart, int ICount, int Depth, int MinTriCount,
		int32 ParentNode, int32 Slot, int32 NodeSlot, FAxisAlignedBox3d& Box)
	{
		Box = (BuildTris.Num() > 0) ?
			FAxisAlignedBox3d::Empty() : FAxisAlignedBox3d(FVector3d::Zero(), 0.0);

		if (ICount <= MinTriCount)
		{
			for (int i = 0; i < ICount; ++i)
			{
				Box.Contain(TMeshQueries<TriangleMeshType>::GetTriBounds(*Mesh, BuildTris[IStart + i].TID));
			}
			SetChildBox(ParentNode, Slot, Box, IStart, ICount);
			return;
		}

		FAxisAlignedBox3d CenterBounds = FAxisAlignedBox3d::Empty();
		for (int i = 0; i < ICount; ++i)
		{
			CenterBounds.Contain(BuildTris[IStart + i].Center);
		}

		//compute interval along an axis and find midpoint
		int axis = GetSplitAxis(Depth, CenterBounds);
		if (CenterBounds.Max[axis] - CenterBounds.Min[axis] <= FMathd::ZeroTolerance)
		{
			axis = MaxElementIndex(CenterBounds.Diagonal());
		}
		FInterval1d interval(CenterBounds.Min[axis], CenterBounds.Max[axis]);
		double midpoint = interval.Center();

		int n0, n1;
		if (interval.Length() > FMathd::ZeroTolerance)
		{
			n0 = Algo::Partition(BuildTris.GetData() + IStart, ICount, [axis, midpoint](const FBuildTriangle& Tri)
			{
				return Tri.Center[axis] <= midpoint;
			});
			n1 = ICount - n0;
			if (n0 == 0 || n0 == ICount)
			{
				// Partition degenerated to a single side; fall back to half-split.
				n0 = ICount / 2;
				n1 = ICount - n0;
			}
			checkSlow(n0 >= 1 && n1 >= 1);
		}
		else
		{
			// interval is near-empty, so no point trying to do sorting, just split half and half
			n0 = ICount / 2;
			n1 = ICount - n0;
		}

		// create child boxes
		FAxisAlignedBox3d box1;
		if (NodeSlot == INDEX_NONE)
		{
			const int32 NodeIndex = Nodes.AddUninitialized();
			SplitTriSetMidpoint(BuildTris, IStart, n0, Depth + 1, MinTriCount, NodeIndex, 0, INDEX_NONE, Box);
			SplitTriSetMidpoint(BuildTris, IStart + n0, n1, Depth + 1, MinTriCount, NodeIndex, 1, INDEX_NONE, box1);
			Box.Contain(box1);
			SetChildBox(ParentNode, Slot, Box, NodeIndex, INDEX_NONE);
			return;
		}

		// A subtree over N triangles has at most N - 1 internal nodes. The left subtree's nodes start at NodeSlot + 1, the right's at NodeSlot + n0.
		if (ICount >= ParallelBuildMinTriangles && Depth < ParallelBuildMaxDepth)
		{
			ParallelFor(2, [this, &BuildTris, &Box, &box1, IStart, n0, n1, Depth, MinTriCount, NodeSlot](int32 Child)
			{
				if (Child == 0)
				{
					SplitTriSetMidpoint(BuildTris, IStart, n0, Depth + 1, MinTriCount, NodeSlot, 0, NodeSlot + 1, Box);
				}
				else
				{
					SplitTriSetMidpoint(BuildTris, IStart + n0, n1, Depth + 1, MinTriCount, NodeSlot, 1, NodeSlot + n0, box1);
				}
			});
		}
		else
		{
			SplitTriSetMidpoint(BuildTris, IStart, n0, Depth + 1, MinTriCount, NodeSlot, 0, NodeSlot + 1, Box);
			SplitTriSetMidpoint(BuildTris, IStart + n0, n1, Depth + 1, MinTriCount, NodeSlot, 1, NodeSlot + n0, box1);
		}
		Box.Contain(box1);

		SetChildBox(ParentNode, Slot, Box, NodeSlot, INDEX_NONE);
	}

	// Renumbers nodes depth-first, child 0 first, the same order as appending nodes in creation order.
	// Moves each node down in place. Depth-first order visits slots in increasing order, and a node's new index is at most its slot.
	void CompactNodes()
	{
		struct FPendingNode
		{
			int32 Slot;
			int32 ParentNode;
			int32 ParentChildSlot;
		};
		TArray<FPendingNode, TInlineAllocator<64>> Stack;
		Stack.Add({0, INDEX_NONE, 0});
		int32 NumNodes = 0;
		while (Stack.Num() > 0)
		{
			const FPendingNode Pending = Stack.Pop(EAllowShrinking::No);
			const int32 NewNode = NumNodes++;
			if (NewNode != Pending.Slot)
			{
				Nodes[NewNode] = Nodes[Pending.Slot];
			}
			if (Pending.ParentNode != INDEX_NONE)
			{
				Nodes[Pending.ParentNode].Child[Pending.ParentChildSlot] = NewNode;
			}
			// Push child 1 first so child 0's subtree comes first
			for (int32 ChildSlot = 1; ChildSlot >= 0; --ChildSlot)
			{
				if (Nodes[NewNode].NumTris[ChildSlot] == INDEX_NONE)
				{
					Stack.Add({Nodes[NewNode].Child[ChildSlot], NewNode, ChildSlot});
				}
			}
		}
		Nodes.SetNum(NumNodes);
		Nodes.Shrink();
	}

	void SetChildBox(int32 NodeIndex, int32 Slot, const FAxisAlignedBox3d& Box, int32 Child, int32 NumTris)
	{
		FBoxNode& Node = Nodes[NodeIndex];
		Node.Center[Slot] = Box.Center();
		Node.Extents[Slot] = Box.ContainingExtents(Node.Center[Slot]);
		Node.Child[Slot] = Child;
		Node.NumTris[Slot] = NumTris;
	}


	void find_nearest_triangles(
		int iBox, TMeshAABBTree3& OtherTree, const TFunction<FVector3d(const FVector3d&)>& TransformF,
		int oBox, int depth, double &nearest_sqr, FIndex2i &nearest_pair,
		const FQueryOptions& Options, const FQueryOptions& OtherTreeOptions
	) const
	{
		const bool bLeaf = IsLeafBox(iBox);
		const bool bOtherLeaf = OtherTree.IsLeafBox(oBox);

		if (bLeaf && bOtherLeaf)
		{
			// ok we are at triangles for both trees, do triangle-level testing
			FTriangle3d Tri, otri;
			int Start = GetBoxChild(iBox), oStart = OtherTree.GetBoxChild(oBox);
			int num_tris = GetBoxNumTris(iBox), onum_tris = OtherTree.GetBoxNumTris(oBox);

			FDistTriangle3Triangle3d dist;

			// outer iteration is "other" tris that need to be transformed (more expensive)
			for (int j = 0; j < onum_tris; ++j)
			{
				int tj = OtherTree.TriangleIDs.GetData()[oStart + j];
				if (OtherTreeOptions.TriangleFilterF != nullptr && OtherTreeOptions.TriangleFilterF(tj) == false)
				{
					continue;
				}
				OtherTree.Mesh->GetTriVertices(tj, otri.V[0], otri.V[1], otri.V[2]);
				if (TransformF != nullptr)
				{
					otri.V[0] = TransformF(otri.V[0]);
					otri.V[1] = TransformF(otri.V[1]);
					otri.V[2] = TransformF(otri.V[2]);
				}
				dist.SetTriangle(0, otri);

				// inner iteration over "our" triangles
				for (int i = 0; i < num_tris; ++i)
				{
					int ti = TriangleIDs.GetData()[Start + i];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					Mesh->GetTriVertices(ti, Tri.V[0], Tri.V[1], Tri.V[2]);
					dist.SetTriangle(1, Tri);
					double dist_sqr = dist.GetSquared();
					if (dist_sqr < nearest_sqr)
					{
						nearest_sqr = dist_sqr;
						nearest_pair = FIndex2i(ti, tj);
					}
				}
			}

			return;
		}

		// we either descend "our" tree or the other tree
		//   - if we have hit triangles on "our" tree, we have to descend other
		//   - if we hit triangles on "other", we have to descend ours
		//   - otherwise, we alternate at each depth. This produces wider
		//     branching but is significantly faster (~10x) for both hits and misses
		bool bDescendOther = (bLeaf || depth % 2 == 0);
		if (bDescendOther && bOtherLeaf)
		{
			bDescendOther = false;      // can't
		}

		if (bDescendOther)
		{
			// ok we reached triangles on our side but we need to still reach triangles on
			// the other side, so we descend "their" children
			FAxisAlignedBox3d bounds = GetBox(iBox);

			int oNode = OtherTree.GetBoxChild(oBox);
			int oChild1 = 2 * oNode;
			int oChild2 = 2 * oNode + 1;

			FAxisAlignedBox3d oChild1Box = OtherTree.GetBox(oChild1, TransformF);
			FAxisAlignedBox3d oChild2Box = OtherTree.GetBox(oChild2, TransformF);

			// descend closer box first
			double d1Sqr = oChild1Box.DistanceSquared(bounds);
			double d2Sqr = oChild2Box.DistanceSquared(bounds);
			if (d2Sqr < d1Sqr)
			{
				if (d2Sqr < nearest_sqr)
				{
					find_nearest_triangles(iBox, OtherTree, TransformF, oChild2, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
				if (d1Sqr < nearest_sqr)
				{
					find_nearest_triangles(iBox, OtherTree, TransformF, oChild1, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
			}
			else
			{
				if (d1Sqr < nearest_sqr)
				{
					find_nearest_triangles(iBox, OtherTree, TransformF, oChild1, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
				if (d2Sqr < nearest_sqr)
				{
					find_nearest_triangles(iBox, OtherTree, TransformF, oChild2, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
			}
		}
		else
		{
			// descend our tree nodes if they intersect w/ current bounds of other tree
			FAxisAlignedBox3d oBounds = OtherTree.GetBox(oBox, TransformF);

			int Node = GetBoxChild(iBox);
			int iChild1 = 2 * Node;
			int iChild2 = 2 * Node + 1;

			// descend closer box first
			double d1Sqr = box_box_distsqr(iChild1, oBounds);
			double d2Sqr = box_box_distsqr(iChild2, oBounds);
			if (d2Sqr < d1Sqr)
			{
				if (d2Sqr < nearest_sqr)
				{
					find_nearest_triangles(iChild2, OtherTree, TransformF, oBox, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
				if (d1Sqr < nearest_sqr)
				{
					find_nearest_triangles(iChild1, OtherTree, TransformF, oBox, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
			}
			else
			{
				if (d1Sqr < nearest_sqr)
				{
					find_nearest_triangles(iChild1, OtherTree, TransformF, oBox, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
				if (d2Sqr < nearest_sqr)
				{
					find_nearest_triangles(iChild2, OtherTree, TransformF, oBox, depth + 1, nearest_sqr, nearest_pair, Options, OtherTreeOptions);
				}
			}
		}
	}

	double box_box_distsqr(int iBox, const FAxisAlignedBox3d& testBox) const
	{
		// [TODO] could compute this w/o constructing box
		FAxisAlignedBox3d box = GetBoxEps(iBox, BoxEps);
		return box.DistanceSquared(testBox);
	}



	/**
	 * Standard tri tri intersection test (without computing intersection geometry)
	 */
	static bool TriangleIntersectionFilter(const FTriangle3d& A, const FTriangle3d& B)
	{
		return FIntrTriangle3Triangle3d::Intersects(A, B);
	}
	/**
	 * Standard tri tri intersection test (with computing intersection geometry)
	 * @param Intr Stores intersection problem; after call, should be set with intersection result
	 * @return true if triangles were intersecting
	 */
	static bool TriangleIntersection(FIntrTriangle3Triangle3d& Intr)
	{
		// Note: Test() is much faster than Find() so it makes sense to call it first, as most
		// triangles will not intersect (right?  TODO: actually test this somehow, though it is very data dependent)
		bool bFound = Intr.Test();
		if (bFound)
		{
			Intr.Find();
			return Intr.Result == EIntersectionResult::Intersects;
		}
		else
		{
			return false;
		}
	}


	int find_any_intersection(
		int iBox, const FTriangle3d& Triangle, const FAxisAlignedBox3d& triBounds, 
		TFunctionRef<bool(const FTriangle3d& A, const FTriangle3d& B)> TriangleIntersectionTest,
		const FQueryOptions& Options
	) const
	{
		// Child 1 boxes still to visit
		TArray<int32, TInlineAllocator<64>> Stack;
		FTriangle3d box_tri;
		int32 Box = iBox;
		while (true)
		{
			if (IsLeafBox(Box))
			{
				for (int32 Idx = GetBoxChild(Box), EndIdx = Idx + GetBoxNumTris(Box); Idx < EndIdx; ++Idx)
				{
					int ti = TriangleIDs.GetData()[Idx];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					Mesh->GetTriVertices(ti, box_tri.V[0], box_tri.V[1], box_tri.V[2]);
					if (TriangleIntersectionTest(Triangle, box_tri))
					{
						return ti;
					}
				}
			}
			else
			{
				int32 Node = GetBoxChild(Box);
				Stack.Add(2 * Node + 1);
				if (box_box_intersect(2 * Node, triBounds))
				{
					Box = 2 * Node;
					continue;
				}
			}

			bool bNextFound = false;
			while (!bNextFound && Stack.Num() > 0)
			{
				Box = Stack.Pop(EAllowShrinking::No);
				bNextFound = box_box_intersect(Box, triBounds);
			}
			if (!bNextFound)
			{
				return INDEX_NONE;
			}
		}
	}


	bool find_any_intersection(
		int iBox, const TMeshAABBTree3& OtherTree, const TFunction<FVector3d(const FVector3d&)>& TransformF, int oBox, int depth,
		TFunctionRef<bool(const FTriangle3d & A, const FTriangle3d & B)> TriangleIntersectionTest,
		const FQueryOptions& Options, const FQueryOptions& OtherTreeOptions
	) const
	{
		const bool bLeaf = IsLeafBox(iBox);
		const bool bOtherLeaf = OtherTree.IsLeafBox(oBox);

		if (bLeaf && bOtherLeaf)
		{
			// ok we are at triangles for both trees, do triangle-level testing
			FTriangle3d Tri, otri;
			int Start = GetBoxChild(iBox), oStart = OtherTree.GetBoxChild(oBox);
			int num_tris = GetBoxNumTris(iBox), onum_tris = OtherTree.GetBoxNumTris(oBox);

			// outer iteration is "other" tris that need to be transformed (more expensive)
			for (int j = 0; j < onum_tris; ++j)
			{
				int tj = OtherTree.TriangleIDs.GetData()[oStart + j];
				if (OtherTreeOptions.TriangleFilterF != nullptr && OtherTreeOptions.TriangleFilterF(tj) == false)
				{
					continue;
				}
				OtherTree.Mesh->GetTriVertices(tj, otri.V[0], otri.V[1], otri.V[2]);
				if (TransformF != nullptr)
				{
					otri.V[0] = TransformF(otri.V[0]);
					otri.V[1] = TransformF(otri.V[1]);
					otri.V[2] = TransformF(otri.V[2]);
				}

				// inner iteration over "our" triangles
				for (int i = 0; i < num_tris; ++i)
				{
					int ti = TriangleIDs.GetData()[Start + i];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					Mesh->GetTriVertices(ti, Tri.V[0], Tri.V[1], Tri.V[2]);
					if (TriangleIntersectionTest(otri, Tri))
					{
						return true;
					}
				}
			}
			return false;
		}

		// we either descend "our" tree or the other tree
		//   - if we have hit triangles on "our" tree, we have to descend other
		//   - if we hit triangles on "other", we have to descend ours
		//   - otherwise, we alternate at each depth. This produces wider
		//     branching but is significantly faster (~10x) for both hits and misses
		bool bDescendOther = (bLeaf || depth % 2 == 0);
		if (bDescendOther && bOtherLeaf)
		{
			bDescendOther = false;      // can't
		}

		if (bDescendOther)
		{
			// ok we hit triangles on our side but we need to still reach triangles on
			// the other side, so we descend "their" children

			// [TODO] could we do efficient box.intersects(transform(box)) test?
			//   ( Contains() on each xformed point? )
			FAxisAlignedBox3d bounds = GetBox(iBox);

			int oNode = OtherTree.GetBoxChild(oBox);
			int oChild1 = 2 * oNode;          // [TODO] could descend one w/ larger overlap volume first??
			int oChild2 = 2 * oNode + 1;

			bool intersects = false;
			FAxisAlignedBox3d oChild1Box = OtherTree.GetBox(oChild1, TransformF);
			if (oChild1Box.Intersects(bounds))
			{
				intersects = find_any_intersection(iBox, OtherTree, TransformF, oChild1, depth + 1, TriangleIntersectionTest, Options, OtherTreeOptions);
			}

			if (intersects == false)
			{
				FAxisAlignedBox3d oChild2Box = OtherTree.GetBox(oChild2, TransformF);
				if (oChild2Box.Intersects(bounds))
				{
					intersects = find_any_intersection(iBox, OtherTree, TransformF, oChild2, depth + 1, TriangleIntersectionTest, Options, OtherTreeOptions);
				}
			}
			return intersects;
		}
		else
		{
			// descend our tree nodes if they intersect w/ current bounds of other tree
			FAxisAlignedBox3d oBounds = OtherTree.GetBox(oBox, TransformF);

			int Node = GetBoxChild(iBox);
			int iChild1 = 2 * Node;          // [TODO] could descend one w/ larger overlap volume first??
			int iChild2 = 2 * Node + 1;

			bool intersects = false;
			if (box_box_intersect(iChild1, oBounds))
			{
				intersects = find_any_intersection(iChild1, OtherTree, TransformF, oBox, depth + 1, TriangleIntersectionTest, Options, OtherTreeOptions);
			}
			if (intersects == false && box_box_intersect(iChild2, oBounds))
			{
				intersects = find_any_intersection(iChild2, OtherTree, TransformF, oBox, depth + 1, TriangleIntersectionTest, Options, OtherTreeOptions);
			}
			return intersects;
		}
	}

	
	// helper for find_self_intersections that checks intersections between triangles from separate boxes
	bool find_self_intersections_acrossboxes(
		int Box1, int Box2, MeshIntersection::FIntersectionsQueryResult* Result,
		bool bIgnoreTopoConnected, int depth,
		TFunctionRef<bool(FIntrTriangle3Triangle3d&)> IntersectFn,
		const FQueryOptions& Options
	) const
	{
		bool bFound = false;
		if (Box1 < 0)
		{
			return false;
		}

		bool bLeaf1 = IsLeafBox(Box1);
		bool bLeaf2 = Box2 < 0 || IsLeafBox(Box2);

		// at leaf
		if (bLeaf1 && bLeaf2)
		{
			if (Box2 == -1)
			{
				return false;
			}

			int Box2Start = GetBoxChild(Box2);
			int Box2End = Box2Start + GetBoxNumTris(Box2);
			for (int IdxA = GetBoxChild(Box1), Box1End = IdxA + GetBoxNumTris(Box1); IdxA < Box1End; IdxA++)
			{
				int TID_A = TriangleIDs.GetData()[IdxA];
				bFound = find_tri_tri_intersections(TID_A, Box2Start, Box2End, Result, bIgnoreTopoConnected, IntersectFn, Options) || bFound;
				if (!Result && bFound)
				{
					return true;
				}
			}
			return bFound;
		}

		// alternate which box we descend, while still making sure Box1 is not a leaf
		// (the alternating part is just a heuristic that I guess may help performance; it's not necessary)
		if (bLeaf1 || (!bLeaf2 && depth % 2 == 1))
		{
			Swap(Box1, Box2);
			Swap(bLeaf1, bLeaf2);
		}

		// Descend through Box1
		int Node = GetBoxChild(Box1);
		int iChild1 = 2 * Node;
		int iChild2 = 2 * Node + 1;

		// if Box2 is present, we *only* care about the intersection of Box1's children w/ Box2
		// if Box2 is not present, we handle all the other cases (descending into the children of box1, and checking if the children intersect)
		if (Box2 > -1)
		{
			FAxisAlignedBox3d Box2Box = GetBox(Box2);

			if (box_box_intersect(iChild1, Box2Box))
			{
				bFound = find_self_intersections_acrossboxes(iChild1, Box2, Result, bIgnoreTopoConnected, depth + 1, IntersectFn, Options) || bFound;
				if (!Result && bFound)
				{
					return true;
				}
			}
			if (box_box_intersect(iChild2, Box2Box))
			{
				bFound = find_self_intersections_acrossboxes(iChild2, Box2, Result, bIgnoreTopoConnected, depth + 1, IntersectFn, Options) || bFound;
				if (!Result && bFound)
				{
					return true;
				}
			}
		}
		else // Box2 is not present
		{
			bFound = find_self_intersections_acrossboxes(iChild1, -1, Result, bIgnoreTopoConnected, depth + 1, IntersectFn, Options) || bFound;
			if (!Result && bFound)
			{
				return true;
			}
			bFound = find_self_intersections_acrossboxes(iChild2, -1, Result, bIgnoreTopoConnected, depth + 1, IntersectFn, Options) || bFound;
			if (!Result && bFound)
			{
				return true;
			}

			FAxisAlignedBox3d Child2Box = GetBox(iChild2);

			if (box_box_intersect(iChild1, Child2Box))
			{
				bFound = find_self_intersections_acrossboxes(iChild1, iChild2, Result, bIgnoreTopoConnected, depth + 1, IntersectFn, Options) || bFound;
				if (!Result && bFound)
				{
					return true;
				}
			}
		}

		return bFound;
	}

	// helper for find_self_intersections that intersects a single triangle vs a range of triangles
	bool find_tri_tri_intersections(int TID_A, int IdxRangeStart, int IdxRangeEnd, 
		MeshIntersection::FIntersectionsQueryResult* Result,
		bool bIgnoreTopoConnected,
		TFunctionRef<bool(FIntrTriangle3Triangle3d&)> IntersectFn,
		const FQueryOptions& Options
	) const
	{
		if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(TID_A) == false)
		{
			return false;
		}

		bool bFound = false;
		FTriangle3d TriA, TriB;
		Mesh->GetTriVertices(TID_A, TriA.V[0], TriA.V[1], TriA.V[2]);
		FIntrTriangle3Triangle3d Intr;
		FIndex3i TriA_VID = Mesh->GetTriangle(TID_A);
		
		for (int IdxB = IdxRangeStart; IdxB < IdxRangeEnd; IdxB++)
		{
			int TID_B = TriangleIDs.GetData()[IdxB];
			if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(TID_B) == false)
			{
				continue;
			}

			FIndex3i TriB_VID = Mesh->GetTriangle(TID_B);
			if (bIgnoreTopoConnected)
			{
				// ignore triangles that share a vertex
				bool bTopoConnected = false;
				for (int AIdx = 0; AIdx < 3 && !bTopoConnected; AIdx++)
				{
					int VID_A = TriA_VID[AIdx];
					for (int BIdx = 0; BIdx < 3; BIdx++)
					{
						if (VID_A == TriB_VID[BIdx])
						{
							bTopoConnected = true;
							break;
						}
					}
				}
				if (bTopoConnected)
				{
					continue;
				}
			}

			Mesh->GetTriVertices(TID_B, TriB.V[0], TriB.V[1], TriB.V[2]);
			// Order the pair by triangle ID. The tri-tri test is not symmetric, and which triangle arrives as A depends on tree shape.
			const bool bSwap = TID_B < TID_A;
			Intr.SetTriangle0(bSwap ? TriB : TriA);
			Intr.SetTriangle1(bSwap ? TriA : TriB);
			bFound = IntersectFn(Intr);
			if (bFound)
			{
				if (!Result)
				{
					return true;
				}
				else
				{
					AddTriTriIntersectionResult(Intr, FMath::Min(TID_A, TID_B), FMath::Max(TID_A, TID_B), *Result);
				}
			}
		}

		return bFound;
	}

	/**
	 * Helper to add a triangle-triangle intersection result from to a intersection result struct
	 */
	static void AddTriTriIntersectionResult(const FIntrTriangle3Triangle3d& Intr, int TID_A, int TID_B, MeshIntersection::FIntersectionsQueryResult& Result)
	{
		if (Intr.Quantity == 1)
		{
			Result.Points.Add(MeshIntersection::FPointIntersection{ {TID_A, TID_B}, Intr.Points[0] });
		}
		else if (Intr.Quantity == 2)
		{
			Result.Segments.Add(MeshIntersection::FSegmentIntersection{ {TID_A, TID_B}, {Intr.Points[0], Intr.Points[1]} });
		}
		else if (Intr.Quantity > 2)
		{
			if (Intr.Type == EIntersectionType::MultiSegment)
			{
				Result.Segments.Add(MeshIntersection::FSegmentIntersection{ {TID_A, TID_B}, {Intr.Points[0], Intr.Points[1]} });
				Result.Segments.Add(MeshIntersection::FSegmentIntersection{ {TID_A, TID_B}, {Intr.Points[2], Intr.Points[3]} });
				if (Intr.Quantity > 4)
				{
					Result.Segments.Add(MeshIntersection::FSegmentIntersection{ {TID_A, TID_B}, {Intr.Points[4], Intr.Points[5]} });
				}
			}
			else
			{
				Result.Polygons.Add(MeshIntersection::FPolygonIntersection{ {TID_A, TID_B},
					{Intr.Points[0],Intr.Points[1],Intr.Points[2],Intr.Points[3],Intr.Points[4],Intr.Points[5]}, Intr.Quantity });
			}
		}
	}


	bool find_self_intersections(
		MeshIntersection::FIntersectionsQueryResult* Result, bool bIgnoreTopoConnected,
		TFunctionRef<bool(FIntrTriangle3Triangle3d&)> IntersectFn,
		const FQueryOptions & Options
	) const
	{
		// Check each leaf-box for intersecting triangles within the same box
		bool bFound = false;
		TArray<int32, TInlineAllocator<64>> Stack;
		Stack.Add(RootIndex);
		while (Stack.Num() > 0)
		{
			int32 IBox = Stack.Pop(EAllowShrinking::No);
			if (!IsLeafBox(IBox))
			{
				int32 Node = GetBoxChild(IBox);
				Stack.Add(2 * Node + 1);
				Stack.Add(2 * Node);
				continue;
			}
			int StartIdx = GetBoxChild(IBox);
			int EndIdx = StartIdx + GetBoxNumTris(IBox);
			for (int IdxA = StartIdx; IdxA + 1 < EndIdx; IdxA++)
			{
				int TID_A = TriangleIDs.GetData()[IdxA];
				bFound = find_tri_tri_intersections(TID_A, IdxA + 1, EndIdx, Result, bIgnoreTopoConnected, IntersectFn, Options) || bFound;
				if (!Result && bFound) // early out if not filling Result
				{
					return bFound;
				}
			}
		}

		// Recursively check across boxes
		return find_self_intersections_acrossboxes(RootIndex, -1, Result, bIgnoreTopoConnected, 0, IntersectFn, Options) || bFound;
	}


	void find_intersections(
		int iBox, const TMeshAABBTree3& OtherTree, const TFunction<FVector3d(const FVector3d&)>& TransformF,
		int oBox, int depth, MeshIntersection::FIntersectionsQueryResult& result,
		TFunctionRef<bool(FIntrTriangle3Triangle3d&)> IntersectFn,
		const FQueryOptions& Options, const FQueryOptions& OtherTreeOptions
	) const
	{
		const bool bLeaf = IsLeafBox(iBox);
		const bool bOtherLeaf = OtherTree.IsLeafBox(oBox);
		FIntrTriangle3Triangle3d Intr;

		if (bLeaf && bOtherLeaf)
		{
			// ok we are at triangles for both trees, do triangle-level testing
			FTriangle3d Tri, otri;
			int Start = GetBoxChild(iBox), oStart = OtherTree.GetBoxChild(oBox);
			int num_tris = GetBoxNumTris(iBox), onum_tris = OtherTree.GetBoxNumTris(oBox);

			// outer iteration is "other" tris that need to be transformed (more expensive)
			for (int j = 0; j < onum_tris; ++j)
			{
				int tj = OtherTree.TriangleIDs.GetData()[oStart + j];
				if (OtherTreeOptions.TriangleFilterF != nullptr && OtherTreeOptions.TriangleFilterF(tj) == false)
				{
					continue;
				}
				OtherTree.Mesh->GetTriVertices(tj, otri.V[0], otri.V[1], otri.V[2]);
				if (TransformF != nullptr)
				{
					otri.V[0] = TransformF(otri.V[0]);
					otri.V[1] = TransformF(otri.V[1]);
					otri.V[2] = TransformF(otri.V[2]);
				}
				Intr.SetTriangle0(otri);

				// inner iteration over "our" triangles
				for (int i = 0; i < num_tris; ++i)
				{
					int ti = TriangleIDs.GetData()[Start + i];
					if (Options.TriangleFilterF != nullptr && Options.TriangleFilterF(ti) == false)
					{
						continue;
					}
					Mesh->GetTriVertices(ti, Tri.V[0], Tri.V[1], Tri.V[2]);
					Intr.SetTriangle1(Tri);


					if (IntersectFn(Intr))
					{
						AddTriTriIntersectionResult(Intr, ti, tj, result);
					}
				}
			}

			// done these nodes
			return;
		}

		// we either descend "our" tree or the other tree
		//   - if we have hit triangles on "our" tree, we have to descend other
		//   - if we hit triangles on "other", we have to descend ours
		//   - otherwise, we alternate at each depth. This produces wider
		//     branching but is significantly faster (~10x) for both hits and misses
		bool bDescendOther = (bLeaf || depth % 2 == 0);
		if (bDescendOther && bOtherLeaf)
		{
			bDescendOther = false;      // can't
		}

		if (bDescendOther)
		{
			// ok we hit triangles on our side but we need to still reach triangles on
			// the other side, so we descend "their" children

			// [TODO] could we do efficient box.intersects(transform(box)) test?
			//   ( Contains() on each xformed point? )
			FAxisAlignedBox3d bounds = GetBoxEps(iBox, BoxEps);

			int oNode = OtherTree.GetBoxChild(oBox);
			int oChild1 = 2 * oNode;
			FAxisAlignedBox3d oChild1Box = OtherTree.GetBox(oChild1, TransformF);
			if (oChild1Box.Intersects(bounds))
			{
				find_intersections(iBox, OtherTree, TransformF, oChild1, depth + 1, result, IntersectFn, Options, OtherTreeOptions);
			}

			int oChild2 = 2 * oNode + 1;
			FAxisAlignedBox3d oChild2Box = OtherTree.GetBox(oChild2, TransformF);
			if (oChild2Box.Intersects(bounds))
			{
				find_intersections(iBox, OtherTree, TransformF, oChild2, depth + 1, result, IntersectFn, Options, OtherTreeOptions);
			}
		}
		else
		{
			// descend our tree nodes if they intersect w/ current bounds of other tree
			FAxisAlignedBox3d oBounds = OtherTree.GetBox(oBox, TransformF);

			int Node = GetBoxChild(iBox);
			int iChild1 = 2 * Node;
			if (box_box_intersect(iChild1, oBounds))
			{
				find_intersections(iChild1, OtherTree, TransformF, oBox, depth + 1, result, IntersectFn, Options, OtherTreeOptions);
			}

			int iChild2 = 2 * Node + 1;
			if (box_box_intersect(iChild2, oBounds))
			{
				find_intersections(iChild2, OtherTree, TransformF, oBox, depth + 1, result, IntersectFn, Options, OtherTreeOptions);
			}
		}
	}




public:
	// 1) make sure we can reach every Tri in Mesh through tree (also demo of how to traverse tree...)
	// 2) make sure that Triangles are contained in parent boxes
	void TestCoverage()
	{
		TArray<int> tri_counts;
		tri_counts.SetNumZeroed(Mesh->MaxTriangleID());

		TArray<int> parent_indices;
		parent_indices.SetNumZeroed(2 * Nodes.Num());

		test_coverage(tri_counts, parent_indices, RootIndex);

		for (int ti = 0; ti < Mesh->MaxTriangleID(); ti++)
		{
			if (!Mesh->IsTriangle(ti))
			{
				continue;
			}
			checkSlow(tri_counts[ti] == 1);
		}
	}

	/**
	 * Total sum of volumes of all boxes in the tree. Mainly useful to evaluate tree quality.
	 */
	double TotalVolume()
	{
		double volSum = 0;
		FTreeTraversal t;
		t.NextBoxF = [&](const FAxisAlignedBox3d& Box, int)
		{
			volSum += Box.Volume();
			return true;
		};
		DoTraversal(t);
		return volSum;
	}

private:
	// accumulate triangle counts and track each Box-parent index.
	// also checks that Triangles are contained in boxes
	void test_coverage(TArray<int>& tri_counts, TArray<int>& parent_indices, int IBox)
	{
		debug_check_child_tris_in_box(IBox);

		if (IsLeafBox(IBox))
		{
			FAxisAlignedBox3d Box = GetBoxEps(IBox);
			for (int32 Idx = GetBoxChild(IBox), EndIdx = Idx + GetBoxNumTris(IBox); Idx < EndIdx; ++Idx)
			{
				int ti = TriangleIDs.GetData()[Idx];
				tri_counts[ti]++;

				FIndex3i tv = Mesh->GetTriangle(ti);
				for (int j = 0; j < 3; ++j)
				{
					FVector3d V = Mesh->GetVertex(tv[j]);
					checkSlow(Box.Contains(V));
				}
			}
		}
		else
		{
			int Node = GetBoxChild(IBox);
			int i0 = 2 * Node;
			parent_indices[i0] = IBox;
			test_coverage(tri_counts, parent_indices, i0);
			int i1 = 2 * Node + 1;
			parent_indices[i1] = IBox;
			test_coverage(tri_counts, parent_indices, i1);
		}
	}
	// do full tree Traversal below IBox and make sure that all Triangles are further
	// than Box-distance-sqr
	void debug_check_child_tri_distances(int IBox, const FVector3d& P)
	{
		double fBoxDistSqr = BoxDistanceSqr(IBox, P);

		// [TODO]
		FTreeTraversal t;
		t.NextTriangleF = [&](int TID)
		{
			double fTriDistSqr = TMeshQueries<TriangleMeshType>::TriDistanceSqr(*Mesh, TID, P);
			if (fTriDistSqr < fBoxDistSqr)
			{
				checkSlow(fabs(fTriDistSqr - fBoxDistSqr) <= FMathd::ZeroTolerance * 100);
			}
		};
		TraverseAcceptedBox(IBox, 0, t.NextBoxF, t.BeginBoxTrianglesF, t.NextTriangleF, t.EndBoxTrianglesF, FQueryOptions());
	}

	// do full tree Traversal below IBox to make sure that all child Triangles are contained
	void debug_check_child_tris_in_box(int IBox)
	{
		FAxisAlignedBox3d Box = GetBoxEps(IBox);
		FTreeTraversal t;
		t.NextTriangleF = [&](int TID)
		{
			FIndex3i tv = Mesh->GetTriangle(TID);
			for (int j = 0; j < 3; ++j)
			{
				FVector3d V = Mesh->GetVertex(tv[j]);
				checkSlow(Box.Contains(V));
			}
		};
		TraverseAcceptedBox(IBox, 0, t.NextBoxF, t.BeginBoxTrianglesF, t.NextTriangleF, t.EndBoxTrianglesF, FQueryOptions());
	}
};


} // end namespace UE::Geometry
} // end namespace UE