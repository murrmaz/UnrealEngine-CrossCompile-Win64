// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "RelativeBodyBakeUtils.h"

#include "AnimPose.h"
#include "IndexTypes.h"
#include "SkeletalMeshAttributes.h"
#include "TriangleTypes.h"
#include "Animation/AnimSequence.h"
#include "Distance/DistTriangle3Triangle3.h"
#include "Engine/SkeletalMesh.h"
#include "SkeletalMeshEngineData.h"
#include "Engine/SkeletalMeshSocket.h"
#include "Logging/MessageLog.h"
#include "Misc/ScopedSlowTask.h"
#include "PhysicsEngine/PhysicsAsset.h"
#include "PhysicsEngine/SkeletalBodySetup.h"
#include "RelativeBodyAnimNotifies.h"
#include "RelativeBodyPhysicsHelpers.h"
#include "RelativeBodyTransform.h"
#include "RelativePropsAnimModifier.h"
#include "RelativeBodyUtils.h"
#include "Rendering/SkeletalMeshRenderData.h"

#define LOCTEXT_NAMESPACE "RelativeBodyBakeUtils"

// ---------------------------------------------------------------------------
// FMeshAndTree
// ---------------------------------------------------------------------------

void FMeshTreeHelper::Init(const TArray<FVector>& InVerts, const TArray<FIntVector>& InTris)
{
	Verts = InVerts;
	Tris = InTris;
	
	MeshAdapter.SetSources(&Verts, &Tris);
	MeshTree.SetMesh(&MeshAdapter, false);
	MeshTree.Build();
}

void FMeshTreeHelper::UpdateVerts(const TArray<FVector>& UpdatedVerts)
{
	Verts = UpdatedVerts;
	MeshTree.Build();
}

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

// Find an existing node by bone name, or INDEX_NONE. Require only one node per bone
int32 FindNodeIdxForBone(const FBakeData& BakeData, FName BoneName)
{
	return BakeData.AttributeGraph.Nodes.IndexOfByPredicate([BoneName](const FRelativeBodyNodeData& Node)
	{
		return Node.BoneName == BoneName;
	});
}

// Append a graph node plus its parallel BakeMeshData and BakeFloorEdge slots in lockstep.
// Mesh source is default-constructed; caller fills it (typically via BuildMeshSource).
// bRequestsFloor sets the per-node opt-in for the 2nd-pass floor edge emission.
int32 AddBakeNode(
	FBakeData& BakeData,
	const FName BoneName,
	const FTransform& OffsetTfm,
	bool bForceFixed,
	bool bAttachBone,
	bool bAllowScale,
	bool bForceUndamped,
	bool bForceGlobal,
	bool bRequestsFloor = false)
{
	const int32 GraphIdx = BakeData.AttributeGraph.Nodes.Num();
	BakeData.BakeMeshData.AddDefaulted();
	BakeData.BakeFloorEdge.Add(bRequestsFloor);
	BakeData.AttributeGraph.Nodes.Add({
		BoneName,
		OffsetTfm,
		bForceFixed,
		bAttachBone,
		bAllowScale,
		bForceUndamped,
		bForceGlobal
	});
	return GraphIdx;
}

// Append a graph edge (FRelativeIKPairInfo + two FRelativeIKEdgeNodeInfo slots).
// Centralizes the int8 truncation site for NodeIndex.
int32 AddBakeEdge(
	FBakeData& BakeData,
	int32 NodeA,
	int32 NodeB,
	ERelativeBodyNodeConstraintType ConstraintType,
	FVector3f PlaneNormal = FVector3f::ZeroVector)
{
	checkf(NodeA >= 0 && NodeA <= 127 && NodeB >= 0 && NodeB <= 127,
		TEXT("AddBakeEdge: NodeIndex is int8; NodeA=%d NodeB=%d out of [0,127]"), NodeA, NodeB);

	FRelativeBodyGraphData& Graph = BakeData.AttributeGraph;
	const int32 EdgeIdx = Graph.Edges.Num();

	FRelativeBodyPairData& Edge = Graph.Edges.AddDefaulted_GetRef();
	Edge.ConstraintType = ConstraintType;
	Edge.PlaneNormal = PlaneNormal;

	Graph.EdgeNodes.AddDefaulted_GetRef().NodeIndex = static_cast<int8>(NodeA);
	Graph.EdgeNodes.AddDefaulted_GetRef().NodeIndex = static_cast<int8>(NodeB);

	return EdgeIdx;
}

// Find the edge whose two EdgeNodes slots reference {NodeA, NodeB} in either order, or INDEX_NONE.
int32 FindEdgeIdxForNodePair(const FBakeData& BakeData, int32 NodeA, int32 NodeB)
{
	const FRelativeBodyGraphData& Graph = BakeData.AttributeGraph;
	const int32 NumEdges = Graph.Edges.Num();
	for (int32 EdgeIdx = 0; EdgeIdx < NumEdges; ++EdgeIdx)
	{
		const int32 EdgeNodeA = Graph.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 EdgeNodeB = Graph.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		if ((EdgeNodeA == NodeA && EdgeNodeB == NodeB) || (EdgeNodeA == NodeB && EdgeNodeB == NodeA))
		{
			return EdgeIdx;
		}
	}
	return INDEX_NONE;
}

// Remove edge EdgeIdx and its two EdgeNodes slots, keeping BodyEdgeCount in sync with the
// [0, BodyEdgeCount) = body-body invariant other code relies on (ProcessSampleEdges, WriteBodyNotify,
// etc). Removing shifts every later EdgeIdx down by one -- callers must not cache edge indices
// across a call to this.
void RemoveBakeEdge(FBakeData& BakeData, int32 EdgeIdx)
{
	FRelativeBodyGraphData& Graph = BakeData.AttributeGraph;
	Graph.Edges.RemoveAt(EdgeIdx);
	Graph.EdgeNodes.RemoveAt(2*EdgeIdx, 2);
	if (EdgeIdx < BakeData.BodyEdgeCount)
	{
		--BakeData.BodyEdgeCount;
	}
}

// Populate a FBakeNodeMeshSource from a mesh description. IncludeVerts limits which mesh
// verts are emitted; an empty array means "all verts" (sparse-mesh safe via FVertexID iteration).
// Tris are remapped to local indices and filtered to those whose three verts were all emitted.
// Skin weights are emitted only when bIncludeSkinWeights is true (static props pass false).
void BuildMeshSource(
	FBakeNodeMeshSource& OutMeshSource,
	FMeshDescription& MeshDesc,
	int32 AnimSourceIdx,
	const TArray<int32>& IncludeVerts,
	bool bIncludeSkinWeights)
{
	OutMeshSource.AnimSourceIdx = AnimSourceIdx;

	FSkeletalMeshAttributes MeshAttribs(MeshDesc);
	FSkinWeightsVertexAttributesRef VertexSkinWeights;
	if (bIncludeSkinWeights)
	{
		VertexSkinWeights = MeshAttribs.GetVertexSkinWeights();
	}

	// Normalize iteration source into a single list of global vert IDs.
	TArray<int32> GlobalVertIDs;
	if (IncludeVerts.Num() > 0)
	{
		GlobalVertIDs = IncludeVerts;
	}
	else
	{
		GlobalVertIDs.Reserve(MeshDesc.Vertices().Num());
		for (FVertexID VID : MeshDesc.Vertices().GetElementIDs())
		{
			GlobalVertIDs.Add(VID.GetValue());
		}
	}

	const int32 NumVerts = GlobalVertIDs.Num();
	OutMeshSource.RefVerts.Reserve(NumVerts);
	if (bIncludeSkinWeights)
	{
		OutMeshSource.SkinWeights.Reserve(NumVerts);
	}

	TMap<int32, int32> GlobalToLocal;
	GlobalToLocal.Reserve(NumVerts);

	for (int32 LocalIdx = 0; LocalIdx < NumVerts; ++LocalIdx)
	{
		const int32 GlobalVertIdx = GlobalVertIDs[LocalIdx];
		GlobalToLocal.Add(GlobalVertIdx, LocalIdx);
		OutMeshSource.RefVerts.Add(MeshDesc.GetVertexPosition(FVertexID(GlobalVertIdx)));

		if (bIncludeSkinWeights)
		{
			FVertexBoneWeights InWeights = VertexSkinWeights.Get(FVertexID(GlobalVertIdx));
			TArray<UE::AnimationCore::FBoneWeight>& OutWeights = OutMeshSource.SkinWeights.AddDefaulted_GetRef();
			OutWeights.Reserve(InWeights.Num());
			for (int32 i = 0; i < InWeights.Num(); ++i)
			{
				OutWeights.Add(InWeights[i]);
			}
		}
	}

	for (FTriangleID TID : MeshDesc.Triangles().GetElementIDs())
	{
		TArrayView<const FVertexID> TriVerts = MeshDesc.GetTriangleVertices(TID);
		const int32* LocalIdx0 = GlobalToLocal.Find(TriVerts[0].GetValue());
		const int32* LocalIdx1 = GlobalToLocal.Find(TriVerts[1].GetValue());
		const int32* LocalIdx2 = GlobalToLocal.Find(TriVerts[2].GetValue());
		if (LocalIdx0 && LocalIdx1 && LocalIdx2)
		{
			OutMeshSource.Tris.Add({*LocalIdx0, *LocalIdx1, *LocalIdx2});
		}
	}
}

// Build the LocalOffsetTfm for a physics-asset body shape on the given bone. Default shapeidx = 0
FTransform ComputeBodyOffsetTfm(const UPhysicsAsset* PhysAsset, FName BoneName, int32 ShapeIdx = 0)
{
	const FKShapeElem* ShapeElem = FRelativeBodyPhysHelpers::FindBodyShape(PhysAsset, BoneName, ShapeIdx);
	if (!ShapeElem)
	{
		return FTransform::Identity;
	}
	
	FTransform ShapeTfm(ShapeElem->GetTransform());
	ShapeTfm.SetScale3D(FRelativeBodyPhysHelpers::CalcReferenceShapeScale3D(ShapeElem));
	
	return ShapeTfm;
}

int32 BuildBoneBodyMaps(
	TArray<int32>& OutBoneToBodyIdxMap,
	TArray<int32>& OutBodyToBoneIdxMap,
	TArray<TArray<int32>>& OutPerBodyVerts,
	FMeshDescription& MeshDesc,
	const UPhysicsAsset* PhysAsset,
	const FReferenceSkeleton& RefSkeleton
	)
{
	const int32 NumBones = RefSkeleton.GetNum();
	const int32 NumMeshVerts = MeshDesc.Vertices().Num();
	
	FSkeletalMeshAttributes MeshAttribs(MeshDesc);
	FSkinWeightsVertexAttributesRef VertexSkinWeights = MeshAttribs.GetVertexSkinWeights();
	
	OutBoneToBodyIdxMap.Init(INDEX_NONE, NumBones);
	for (int32 VertexIndex = 0; VertexIndex < NumMeshVerts; ++VertexIndex)
	{
		FVertexBoneWeights BoneWeights = VertexSkinWeights.Get(FVertexID(VertexIndex));

		FName MajorBoneName = NAME_None;
		int32 MajorBoneIdx = INDEX_NONE;
		float MajorBoneWeight  = 0.f;
		for (int32 InfluenceIdx = 0; InfluenceIdx < BoneWeights.Num(); ++InfluenceIdx)
		{
			const int32 InfluenceBoneIdx = BoneWeights[InfluenceIdx].GetBoneIndex();
			const float InfluenceBoneWeight = BoneWeights[InfluenceIdx].GetWeight();
			if (InfluenceBoneWeight > MajorBoneWeight)
			{
				MajorBoneIdx    = InfluenceBoneIdx;
				MajorBoneWeight = InfluenceBoneWeight;
				MajorBoneName   = RefSkeleton.GetBoneName(InfluenceBoneIdx);
			}
		}

		// Resolve to the physics body that contains this bone, or its nearest ancestor body
		// if the bone itself has no physics body shape.
		const int32 DirectBodyIdx = PhysAsset->FindBodyIndex(MajorBoneName);
		FName BodyBoneName = NAME_None;
		if (DirectBodyIdx == INDEX_NONE)
		{
			BodyBoneName = FRelativeBodyAnimUtils::FindParentBodyBoneName(MajorBoneName, RefSkeleton, PhysAsset);
		}
		else
		{
			BodyBoneName = PhysAsset->SkeletalBodySetups[DirectBodyIdx]->BoneName;
		}
		
		const int32 BoneIdx = RefSkeleton.FindBoneIndex(BodyBoneName);
		if (BoneIdx == INDEX_NONE)
		{
			continue;
		}

		int32 BodyIdx = OutBoneToBodyIdxMap[BoneIdx];
		if (BodyIdx == INDEX_NONE)
		{
			BodyIdx = OutBodyToBoneIdxMap.Num();
			OutBoneToBodyIdxMap[BoneIdx] = BodyIdx;
			OutBodyToBoneIdxMap.Add(BoneIdx);
			OutPerBodyVerts.AddDefaulted();
		}
		
		OutPerBodyVerts[BodyIdx].Add(VertexIndex);
	}

	return OutBodyToBoneIdxMap.Num();
}


// Create graph data (body-body/prop-body) edges for all pairs. All body-body pairs first
void BuildBodyNodesAndPairs(
	FBakeData& OutBakeData,
	TArray<bool>& BodyNodeIsDomain,
	TArray<bool>& BodyNodeIsEdgeOnly,
	FMeshDescription& MeshDesc,
	const UPhysicsAsset* PhysAsset,
	const FReferenceSkeleton& RefSkeleton,
	int32 CharAnimSourceIdx,
	const TArray<FName>& DomainBodyNames,
	const TArray<FName>& ContactBodyNames,
	const TArray<FName>& EdgeOnlyBodyNames,
	bool bBakeTrackingFloor,
	bool bBakeEffectorFloor)
{
	// Bucket char verts by dominant-influence bone → physics body

	TArray<int32> BoneToBodyIdxMap;
	TArray<int32> BodyToBoneIdxMap;
	TArray<TArray<int32>> PerBodyVerts;

	// Find mesh verts max-weighted to each phys body 
	int32 NumBodies = BuildBoneBodyMaps(
		BoneToBodyIdxMap,
		BodyToBoneIdxMap,
		PerBodyVerts,
		MeshDesc,
		PhysAsset,
		RefSkeleton);

	// Find parent bodies for each body mapping
	TArray<int32> BodyParent;
	BodyParent.SetNumUninitialized(NumBodies);
	for (int32 BodyIdx = 0; BodyIdx < NumBodies; ++BodyIdx)
	{
		const FName BoneName = RefSkeleton.GetBoneName(BodyToBoneIdxMap[BodyIdx]);
		const FName ParentBoneName = FRelativeBodyAnimUtils::FindParentBodyBoneName(BoneName, RefSkeleton, PhysAsset);
		const int32 ParentBoneIdx = RefSkeleton.FindBoneIndex(ParentBoneName);

		BodyParent[BodyIdx] = (ParentBoneIdx != INDEX_NONE) ? BoneToBodyIdxMap[ParentBoneIdx] : INDEX_NONE;
	}
	
	// Setup bools for domain/ignore list
	TArray<bool> BodyIgnore;
	TArray<bool> BodyIsDomain;
	
	BodyIgnore.Init(true, NumBodies);
	BodyIsDomain.Init(false, NumBodies);
	auto FindBodyIdxFromName = [&](FName BodyName) -> int32
	{
		const int32 PhysBodyIdx = PhysAsset->FindBodyIndex(BodyName);
		if (PhysBodyIdx == INDEX_NONE)
		{
			return INDEX_NONE;
		}
		const FName CanonicalBoneName = PhysAsset->SkeletalBodySetups[PhysBodyIdx]->BoneName;
		const int32 BoneIdx = RefSkeleton.FindBoneIndex(CanonicalBoneName);
		if (BoneIdx == INDEX_NONE)
		{
			return INDEX_NONE;
		}
		return BoneToBodyIdxMap[BoneIdx];
	};

	for (FName Name : DomainBodyNames)
	{
		const int32 BodyIdx = FindBodyIdxFromName(Name);
		if (BodyIdx != INDEX_NONE)
		{
			BodyIgnore[BodyIdx]   = false;
			BodyIsDomain[BodyIdx] = true;
		}
	}
	
	for (FName Name : ContactBodyNames)
	{
		const int32 BodyIdx = FindBodyIdxFromName(Name);
		if (BodyIdx != INDEX_NONE)
		{
			BodyIgnore[BodyIdx] = false;
			BodyIsDomain[BodyIdx] = false;
		}
	}

	// Edge-only bodies (derived from NodeNodeEdges, see BuildBakeData): get a node so explicit
	// NodeNodeEdges entries can resolve, but are excluded below from the automatic body-body
	// cross-pairing -- only the edges the user explicitly listed will exist for them. Domain/Contact
	// (BodyIgnore already false) takes priority if a name appears in both.
	TArray<bool> BodyIsEdgeOnly;
	BodyIsEdgeOnly.Init(false, NumBodies);
	for (FName Name : EdgeOnlyBodyNames)
	{
		const int32 BodyIdx = FindBodyIdxFromName(Name);
		if (BodyIdx != INDEX_NONE && BodyIgnore[BodyIdx])
		{
			BodyIgnore[BodyIdx] = false;
			BodyIsEdgeOnly[BodyIdx] = true;
		}
	}

	// Emit one graph node per non-ignored body, with skinned mesh source
	TArray<int32> BodyToGraphMap;
	BodyToGraphMap.Init(INDEX_NONE, NumBodies);
	for (int32 BodyIdx = 0; BodyIdx < NumBodies; ++BodyIdx)
	{
		if (BodyIgnore[BodyIdx])
		{
			continue;
		}

		const FName BoneName = RefSkeleton.GetBoneName(BodyToBoneIdxMap[BodyIdx]);
		if (PhysAsset->FindBodyIndex(BoneName) == INDEX_NONE)
		{
			continue;
		}

		if (FindNodeIdxForBone(OutBakeData, BoneName) != INDEX_NONE)
		{
			FMessageLog(RelativeBodyBakeLogName).Warning(FText::Format(LOCTEXT("BakeUtils.DuplicateBodyNode", "Duplicate node entry for bone '{0}', skipped"), FText::FromName(BoneName)));
			continue;
		}

		const bool bBakeFloor = (BodyIsDomain[BodyIdx]) ? bBakeTrackingFloor : bBakeEffectorFloor;
		const int32 GraphNodeIdx = AddBakeNode(
			OutBakeData,
			BoneName,
			ComputeBodyOffsetTfm(PhysAsset, BoneName, 0),
			false,
			false,
			false,
			false,
			false,
			bBakeFloor);
		BodyToGraphMap[BodyIdx] = GraphNodeIdx;

		FBakeNodeMeshSource& NewMeshSource = OutBakeData.BakeMeshData[GraphNodeIdx];
		BuildMeshSource(
			NewMeshSource,
			MeshDesc,
			CharAnimSourceIdx,
			PerBodyVerts[BodyIdx],
			true);
	}

	// Emit body-body edges. Skip parent/child pairs and pairs where both sides are domain.
	// Domain (fixed) side is placed first in each edge.

	for (int32 BodyIdxA = 0; BodyIdxA < NumBodies; ++BodyIdxA)
	{
		if (BodyIgnore[BodyIdxA])
		{
			continue;
		}

		for (int32 BodyIdxB = BodyIdxA + 1; BodyIdxB < NumBodies; ++BodyIdxB)
		{
			if (BodyIgnore[BodyIdxB])
			{
				continue;
			}

			// Ignore direct parent/child body relationships
			if (BodyParent[BodyIdxA] == BodyIdxB || BodyParent[BodyIdxB] == BodyIdxA)
			{
				continue;
			}
			// Ignore if A/B both domain bodies
			if (BodyIsDomain[BodyIdxA] && BodyIsDomain[BodyIdxB])
			{
				continue;
			}
			// Edge-only bodies opt out of automatic cross-pairing entirely; they only get edges
			// explicitly requested via NodeNodeEdges.
			if (BodyIsEdgeOnly[BodyIdxA] || BodyIsEdgeOnly[BodyIdxB])
			{
				continue;
			}

			const int32 NodeA = BodyToGraphMap[BodyIdxA];
			const int32 NodeB = BodyToGraphMap[BodyIdxB];
			if (NodeA == INDEX_NONE || NodeB == INDEX_NONE)
			{
				continue;
			}

			// Always put domain (fixed) side first
			int32 OutNodeA = NodeA;
			int32 OutNodeB = NodeB;

			if (BodyIsDomain[BodyIdxB])
			{
				OutNodeA = NodeB;
				OutNodeB = NodeA;
			}

			AddBakeEdge(OutBakeData, OutNodeA, OutNodeB, ERelativeBodyNodeConstraintType::Full);
		}
	}

	OutBakeData.BodyEdgeCount = OutBakeData.AttributeGraph.Edges.Num();

	const int32 NumBodyNodes = OutBakeData.AttributeGraph.Nodes.Num();
	BodyNodeIsDomain.Init(false, NumBodyNodes);
	BodyNodeIsEdgeOnly.Init(false, NumBodyNodes);
	for (int32 BodyIdx = 0; BodyIdx < NumBodies; ++BodyIdx)
	{
		if (BodyToGraphMap[BodyIdx]!= INDEX_NONE)
		{
			BodyNodeIsDomain[BodyToGraphMap[BodyIdx]] = BodyIsDomain[BodyIdx];
			BodyNodeIsEdgeOnly[BodyToGraphMap[BodyIdx]] = BodyIsEdgeOnly[BodyIdx];
		}
	}
}

namespace
{
	bool IsTriangleDegenerate(const UE::Geometry::FTriangle3d& Tri)
	{
		const double MinSqArea = 1e-12;
		const FVector e0 = Tri.V[1] - Tri.V[0];
		const FVector e1 = Tri.V[2] - Tri.V[0];
		return FVector::CrossProduct(e0, e1).SizeSquared() < MinSqArea;
	}

	FVector NearestTriVert(const UE::Geometry::FTriangle3d& Tri, const FVector& P)
	{
		int32 BestIdx = 0;
		double BestDistSq = FVector::DistSquared(Tri.V[0], P);
		for (int32 i = 1; i < 3; ++i)
		{
			const double DistSq = FVector::DistSquared(Tri.V[i], P);
			if (DistSq < BestDistSq) { BestDistSq = DistSq; BestIdx = i; }
		}
		return Tri.V[BestIdx];
	}
}

// Tri-tri nearest contact between two FMeshTreeHelper via BVH-BVH descent
FContactResult SampleTriTri(
	const FBakeData& Data,
	TArray<FMeshTreeHelper>& NodeTrees,
	const TArray<FTransform>& NodeTfms,
	int32 EdgeIdx,
	double ContactThreshold)
{
	FContactResult Result{
		FVector::ZeroVector,
		FVector::ZeroVector,
		false
	};
	
	const FRelativeBodyGraphData& GraphData = Data.AttributeGraph;
	
	const int32 NodeA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
	const int32 NodeB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
	
	FMeshTreeHelper& TreeA = NodeTrees[NodeA];
	FMeshTreeHelper& TreeB = NodeTrees[NodeB];
	if (TreeA.Tris.IsEmpty() || TreeB.Tris.IsEmpty())
	{
		return Result;
	}

	const FTransform BtoA = NodeTfms[NodeB] * NodeTfms[NodeA].Inverse();
	TFunction<FVector3d(const FVector3d&)> TransformF = [&BtoA](const FVector3d& P)
	{
		return BtoA.TransformPosition(P);
	};

	// TODO: We don't prune by dist (has weird side-effects when attach-scaled)
	double Distance = 0.0;
	const UE::Geometry::FIndex2i Pair = TreeA.MeshTree.FindNearestTriangles(
		TreeB.MeshTree,
		TransformF, 
		Distance,
		{}, 
		{});
	
	if (Pair == UE::Geometry::FIndex2i::Invalid())
	{
		return Result;
	}

	// Pair.A = tri in TA (this tree); Pair.B = tri in TB (other tree).
	UE::Geometry::FTriangle3d ATri;
	UE::Geometry::FTriangle3d BTri;

	const FIntVector& TaIdx = TreeA.Tris[Pair.A];
	ATri.V[0] = NodeTfms[NodeA].TransformPosition(TreeA.Verts[TaIdx.X]);
	ATri.V[1] = NodeTfms[NodeA].TransformPosition(TreeA.Verts[TaIdx.Y]);
	ATri.V[2] = NodeTfms[NodeA].TransformPosition(TreeA.Verts[TaIdx.Z]);

	const FIntVector& TbIdx = TreeB.Tris[Pair.B];
	BTri.V[0] = NodeTfms[NodeB].TransformPosition(TreeB.Verts[TbIdx.X]);
	BTri.V[1] = NodeTfms[NodeB].TransformPosition(TreeB.Verts[TbIdx.Y]);
	BTri.V[2] = NodeTfms[NodeB].TransformPosition(TreeB.Verts[TbIdx.Z]);
	
	// Handle scales causing degenerate tris
	if (IsTriangleDegenerate(ATri) || IsTriangleDegenerate(BTri))
	{
		const FVector CenterA = (ATri.V[0] + ATri.V[1] + ATri.V[2]) / 3.0;
		const FVector CenterB = (BTri.V[0] + BTri.V[1] + BTri.V[2]) / 3.0;

		const FVector WorldA = IsTriangleDegenerate(ATri) ? CenterA : NearestTriVert(ATri, CenterB);
		const FVector WorldB = IsTriangleDegenerate(BTri) ? CenterB : NearestTriVert(BTri, CenterA);
		
		if (FVector::DistSquared(WorldA, WorldB) > ContactThreshold * ContactThreshold)
		{
			return Result;
		}
		
		Result.Point1 = WorldA;
		Result.Point2 = WorldB;
		Result.bFound = true;
		return Result;
	}
	
	UE::Geometry::FDistTriangle3Triangle3d TriDist{ATri, BTri};
	const double ChkDist = TriDist.GetSquared();
	
	// Filter by world-space distance
	if (ChkDist > ContactThreshold * ContactThreshold)
	{
		return Result;
	}

	// Use barycentric since tridist can swap a/b on result points
	const FVector& BaryA = TriDist.TriangleBaryCoords[0];
	const FVector& BaryB = TriDist.TriangleBaryCoords[1];
	const FVector WorldA = ATri.V[0] * BaryA.X + ATri.V[1] * BaryA.Y + ATri.V[2] * BaryA.Z;
	const FVector WorldB = BTri.V[0] * BaryB.X + BTri.V[1] * BaryB.Y + BTri.V[2] * BaryB.Z;

	Result.Point1 = WorldA;
	Result.Point2 = WorldB;
	Result.bFound = true;
	return Result;
}

// Plane-projection nearest contact between A's mesh and a plane anchored at NodeP with PlaneNormal in P-local frame.
FContactResult SampleTriPlane(
	const FBakeData& Data,
	const TArray<FMeshTreeHelper>& NodeTrees,
	const TArray<FTransform>& NodeTfms,
	int32 EdgeIdx)
{
	FContactResult Result{
		FVector::ZeroVector,
		FVector::ZeroVector,
		false
	};
	
	const FRelativeBodyGraphData& GraphData = Data.AttributeGraph;
	
	const int32 NodeA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
	const int32 NodeP = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
	
	const FMeshTreeHelper& TreeA = NodeTrees[NodeA];
	if (TreeA.Verts.IsEmpty())
	{
		return Result;
	}

	const FVector PlaneNormalP(GraphData.Edges[EdgeIdx].PlaneNormal);
	if (PlaneNormalP.IsNearlyZero())
	{
		return Result;
	}

	const FTransform AtoP = NodeTfms[NodeA] * NodeTfms[NodeP].Inverse();

	// First-encountered tie-break matches the old FindLowestIndex (Algo::MinElement) behaviour.
	int32 BestIdx = INDEX_NONE;
	double BestProj = TNumericLimits<double>::Max();
	for (int32 i = 0; i < TreeA.Verts.Num(); ++i)
	{
		const FVector VinP = AtoP.TransformPosition(TreeA.Verts[i]);
		const double Proj = FVector::DotProduct(VinP, PlaneNormalP);
		if (Proj < BestProj)
		{
			BestProj = Proj;
			BestIdx  = i;
		}
	}
	
	if (BestIdx == INDEX_NONE)
	{
		return Result;
	}

	const FVector ChosenInA = TreeA.Verts[BestIdx];
	const FVector ChosenInP = AtoP.TransformPosition(ChosenInA);
	const FVector PointOnPlaneInP = ChosenInP - BestProj * PlaneNormalP;

	Result.Point1 = NodeTfms[NodeA].TransformPosition(ChosenInA);
	Result.Point2 = NodeTfms[NodeP].TransformPosition(PointOnPlaneInP);
	Result.bFound = true;
	
	return Result;
}

static void ProcessSampleEdges(
	FRelativeBodyFrameData& OutFrameData,
	TArray<float>& OutEdgeContactDist,
	TArray<FTransform>& OutEdgeNodeBoneTfms,
	const FBakeData& BakeData,
	TArray<FMeshTreeHelper>& NodeTrees,
	const TArray<FTransform>& NodeTfms,
	const TArray<FTransform>& NodeBoneTfms,
	double ContactThreshold)
{
	const FRelativeBodyGraphData& GraphData = BakeData.AttributeGraph;

	const int32 TotalEdges = GraphData.Edges.Num();
	OutFrameData.LocalPairPts.SetNumZeroed(2*TotalEdges);
	OutEdgeContactDist.Init(TNumericLimits<float>::Max(), TotalEdges);
	OutEdgeNodeBoneTfms.SetNumZeroed(2*TotalEdges);

	for (int32 EdgeIdx = 0; EdgeIdx < TotalEdges; ++EdgeIdx)
	{
		const FRelativeBodyPairData& EdgeInfo = GraphData.Edges[EdgeIdx];

		FContactResult Contact;
		if (EdgeInfo.ConstraintType == ERelativeBodyNodeConstraintType::Normal)
		{
			Contact = SampleTriPlane(BakeData, NodeTrees, NodeTfms, EdgeIdx);
		}
		else
		{
			Contact = SampleTriTri(BakeData, NodeTrees, NodeTfms, EdgeIdx, ContactThreshold);
		}

		if (!Contact.bFound)
		{
			continue;
		}

		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		OutFrameData.LocalPairPts[2*EdgeIdx+0] = FVector3f(FRelativeBodyBakeUtils::ToUnitBodySpace(Contact.Point1, NodeIdxA, BakeData, NodeBoneTfms[NodeIdxA]));
		OutFrameData.LocalPairPts[2*EdgeIdx+1] = FVector3f(FRelativeBodyBakeUtils::ToUnitBodySpace(Contact.Point2, NodeIdxB, BakeData, NodeBoneTfms[NodeIdxB]));
		OutEdgeContactDist[EdgeIdx] = static_cast<float>(FVector::Distance(Contact.Point1, Contact.Point2));
		OutEdgeNodeBoneTfms[2*EdgeIdx+0] = NodeBoneTfms[NodeIdxA];
		OutEdgeNodeBoneTfms[2*EdgeIdx+1] = NodeBoneTfms[NodeIdxB];
	}
}

// ---------------------------------------------------------------------------
// FRelativeBodyBakeUtils helpers for buliding bake data
// ---------------------------------------------------------------------------

// Emit one prop graph node (attach-bone semantics), its mesh source, and prop-body edges
// connecting it to each pre-existing body node. Floor opt-in is recorded on the prop.
// Returns the prop's graph node index, or INDEX_NONE if the prop was skipped (callers resolving
// PropPropEdges, which index into the Props array, need this to map back to a graph node).
int32 AppendPropToBakeData(
	FBakeData& OutBakeData,
	const FPropsInfo& PropInfo,
	USkeletalMesh* CharSkelMesh,
	const FReferenceSkeleton& CharRefSkel,
	const TArray<bool>& BodyNodeIsDomain,
	const TArray<bool>& BodyNodeIsEdgeOnly,
	int32 NumBodyNodes,
	bool bBakeFloor)
{
	FMeshDescription* PropMesh = PropInfo.GetMeshDescription(0);
	if (!PropMesh)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("BakeUtils.BadPropMeshDesc", "RelativePropsAnimModifier: Bad propdata. Reason: PropsMeshDescription Error!"));
		return INDEX_NONE;
	}
	if (PropInfo.PropStaticMeshAsset && PropInfo.PropAnimSequence && !PropInfo.PropSkeletalMeshAsset)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("BakeUtils.BadPropNeedsSkelMesh", "RelativePropsAnimModifier: Bad propdata. Reason: Need SkeletalMesh to support Prop Animation!"));
		return INDEX_NONE;
	}

	// Resolve attach: socket first, then direct bone match.
	FName AttachBone = NAME_None;
	FTransform AttachTfm  = FTransform::Identity;
	if (const USkeletalMeshSocket* Socket = CharSkelMesh->GetPartial<FSkeletalMeshEngineData>().FindSocket(PropInfo.SocketName))
	{
		AttachTfm = PropInfo.AttachTransform * FTransform(Socket->RelativeRotation, Socket->RelativeLocation, Socket->RelativeScale);
		AttachBone = Socket->BoneName;
	}
	else if (CharRefSkel.FindBoneIndex(PropInfo.SocketName) != INDEX_NONE)
	{
		AttachTfm = PropInfo.AttachTransform;
		AttachBone = PropInfo.SocketName;
	}

	if (AttachBone == NAME_None)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(FText::Format(LOCTEXT("BakeUtils.BadPropAttachNotFound", "Prop attach socket/bone '{0}' not found!"), FText::FromName(PropInfo.SocketName)));
		return INDEX_NONE;
	}

	if (FindNodeIdxForBone(OutBakeData, AttachBone) != INDEX_NONE)
	{
		FMessageLog(RelativeBodyBakeLogName).Warning(FText::Format(LOCTEXT("BakeUtils.DuplicateAttachBone", "Multiple props attached to bone '{0}'"), FText::FromName(AttachBone)));
	}

	// Animated = (PropSkeletalMeshAsset && PropAnimSequence). Otherwise treated as static
	// (verts in prop-mesh-local space, no per-frame skinning).
	const bool bAnimated = PropInfo.PropSkeletalMeshAsset && PropInfo.PropAnimSequence;

	int32 PropAnimSourceIdx = INDEX_NONE;
	if (bAnimated)
	{
		PropAnimSourceIdx = OutBakeData.BakeAnimSources.Num();
		OutBakeData.BakeAnimSources.Add({
			PropInfo.PropSkeletalMeshAsset,
			PropInfo.PropAnimSequence,
			PropInfo.PropAnimStartTime,
			PropInfo.PropAnimIsLooping
		});
	}

	// Emit prop graph node + its mesh source
	const int32 PropGraphIdx = AddBakeNode(
		OutBakeData,
		AttachBone,
		AttachTfm,
		PropInfo.PropIsForceFixed,
		true,
		true,
		PropInfo.PropIsForceUndamped,
		PropInfo.PropIsForceGlobal,
		bBakeFloor);

	BuildMeshSource(
		OutBakeData.BakeMeshData[PropGraphIdx],
		*PropMesh,
		PropAnimSourceIdx,
		{},
		bAnimated);
	
	// Emit prop-body edges (one edge per pre-existing body node). Edge-only bodies opt out: they only
	// get edges explicitly requested via NodeNodeEdges (e.g. calf_l<->PropBone), same as they opt out
	// of automatic body-body cross-pairing in BuildBodyNodesAndPairs.
	for (int32 BodyNodeIdx = 0; BodyNodeIdx < NumBodyNodes; ++BodyNodeIdx)
	{
		if (BodyNodeIsEdgeOnly[BodyNodeIdx])
		{
			continue;
		}
		int32 NewEdgeIdx = AddBakeEdge(OutBakeData, PropGraphIdx, BodyNodeIdx, ERelativeBodyNodeConstraintType::Full);
		OutBakeData.AttributeGraph.EdgeNodes[2*NewEdgeIdx+1].bPelvisOffsetAnchor = PropInfo.PropIsPelvisOffsetAnchors && BodyNodeIsDomain[BodyNodeIdx];
	}

	return PropGraphIdx;
}

void FRelativeBodyBakeUtils::BuildBakeData(
	FBakeData& OutBakeData,
	USkeletalMesh* SkelMesh,
	UPhysicsAsset* PhysAsset,
	UAnimSequence* InAnimation,
	const TArray<FName>& DomainBodyNames,
	const TArray<FName>& ContactBodyNames,
	const TArray<FPropsInfo>& Props,
	const TArray<FPropPropPairs>& PropPropEdges,
	const TArray<FNodeNodePairs>& NodeNodeEdges,
	const TArray<FName>& BodyFloorPelvisAnchors,
	bool bBakePropFloor,
	bool bBakeTrackingFloor,
	bool bBakeEffectorFloor,
	TArray<bool>* OutNodeGlueToPropWhenContact)
{
	if (!SkelMesh || !PhysAsset || !InAnimation)
	{
		return;
	}
	
	OutBakeData.BakeAnimSources.Add({
		SkelMesh,
		InAnimation,
		0.0f,
		true
	});

	FMeshDescription MeshDesc;
	if (!SkelMesh->CloneMeshDescription(0, MeshDesc))
	{
		return;
	}

	const FReferenceSkeleton& CharRefSkel = SkelMesh->GetRefSkeleton();

	// NodeNodeEdges can reference a body bone that isn't in DomainBodyNames/ContactBodyNames (e.g. an
	// explicit hand_l<->calf_l edge where calf_l is otherwise untracked). Rather than requiring it be
	// added as a full contact body -- which would auto-generate edges to every other body, forcing the
	// user to then strip the unwanted ones via more NodeNodeEdges -- promote it to an edge-only body:
	// it gets a node (mesh/volume included) but no automatic body-body cross-pairing.
	TArray<FName> EdgeOnlyBodyNames;
	for (const FNodeNodePairs& NodePair : NodeNodeEdges)
	{
		if (!NodePair.bBaking)
		{
			continue;
		}
		for (FName BoneName : {NodePair.NodeA, NodePair.NodeB})
		{
			if (DomainBodyNames.Contains(BoneName) || ContactBodyNames.Contains(BoneName) || EdgeOnlyBodyNames.Contains(BoneName))
			{
				continue;
			}
			if (PhysAsset->FindBodyIndex(BoneName) != INDEX_NONE)
			{
				EdgeOnlyBodyNames.Add(BoneName);
			}
		}
	}

	TArray<bool> BodyNodeIsDomain;
	TArray<bool> BodyNodeIsEdgeOnly;
	BuildBodyNodesAndPairs(
		OutBakeData,
		BodyNodeIsDomain,
		BodyNodeIsEdgeOnly,
		MeshDesc,
		PhysAsset,
		CharRefSkel,
		0,
		DomainBodyNames,
		ContactBodyNames,
		EdgeOnlyBodyNames,
		bBakeTrackingFloor,
		bBakeEffectorFloor);

	const int32 NumBodyNodes = OutBakeData.AttributeGraph.Nodes.Num();

	// Graph node idx per prop, parallel to Props. INDEX_NONE for props skipped by AppendPropToBakeData,
	// so PropPropEdges (which index into Props) can detect and skip edges touching a skipped prop.
	TArray<int32> PropGraphNodeIdx;
	PropGraphNodeIdx.Reserve(Props.Num());
	for (const FPropsInfo& PropInfo : Props)
	{
		PropGraphNodeIdx.Add(AppendPropToBakeData(
			OutBakeData,
			PropInfo,
			SkelMesh,
			CharRefSkel,
			BodyNodeIsDomain,
			BodyNodeIsEdgeOnly,
			NumBodyNodes,
			bBakePropFloor));
	}

	// Props sharing an attach bone move rigidly together, so their ForceFixed/ForceUndamped/ForceGlobal
	// flags must agree: if any one prop in the group opts in, propagate that flag to the rest of the group.
	{
		TMap<FName, TArray<int32>> PropNodesByAttachBone;
		for (int32 GraphNodeIdx : PropGraphNodeIdx)
		{
			if (GraphNodeIdx == INDEX_NONE)
			{
				continue;
			}
			PropNodesByAttachBone.FindOrAdd(OutBakeData.AttributeGraph.Nodes[GraphNodeIdx].BoneName).Add(GraphNodeIdx);
		}

		for (const TPair<FName, TArray<int32>>& Group : PropNodesByAttachBone)
		{
			if (Group.Value.Num() < 2)
			{
				continue;
			}

			bool bAnyForceFixed = false;
			bool bAnyForceUndamped = false;
			bool bAnyForceGlobal = false;
			for (int32 GraphNodeIdx : Group.Value)
			{
				const FRelativeBodyNodeData& Node = OutBakeData.AttributeGraph.Nodes[GraphNodeIdx];
				bAnyForceFixed |= Node.bForceFixed;
				bAnyForceUndamped |= Node.bForceUndamped;
				bAnyForceGlobal |= Node.bForceGlobal;
			}

			if (!bAnyForceFixed && !bAnyForceUndamped && !bAnyForceGlobal)
			{
				continue;
			}

			for (int32 GraphNodeIdx : Group.Value)
			{
				FRelativeBodyNodeData& Node = OutBakeData.AttributeGraph.Nodes[GraphNodeIdx];
				Node.bForceFixed |= bAnyForceFixed;
				Node.bForceUndamped |= bAnyForceUndamped;
				Node.bForceGlobal |= bAnyForceGlobal;
			}
		}
	}

	if (OutNodeGlueToPropWhenContact)
	{
		OutNodeGlueToPropWhenContact->Init(false, OutBakeData.AttributeGraph.Nodes.Num());
		for (int32 PropIdx = 0; PropIdx < Props.Num(); ++PropIdx)
		{
			const int32 PropNodeIdx = PropGraphNodeIdx[PropIdx];
			if (PropNodeIdx != INDEX_NONE && Props[PropIdx].GlueToPropWhenContact)
			{
				(*OutNodeGlueToPropWhenContact)[PropNodeIdx] = true;
			}
		}
	}

	// Add prop-prop edges for explicitly requested pairs (e.g. closest-prop baking between two props).
	for (const FPropPropPairs& PropPair : PropPropEdges)
	{
		if (!Props.IsValidIndex(PropPair.PropAIdx) || !Props.IsValidIndex(PropPair.PropBIdx))
		{
			FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("BakeUtils.PropPropIndexOutOfRange", "PropPropEdges: PropAIdx/PropBIdx out of range, skipping edge."));
			continue;
		}

		const int32 GraphNodeA = PropGraphNodeIdx[PropPair.PropAIdx];
		const int32 GraphNodeB = PropGraphNodeIdx[PropPair.PropBIdx];
		if (GraphNodeA == INDEX_NONE || GraphNodeB == INDEX_NONE)
		{
			FMessageLog(RelativeBodyBakeLogName).Warning(LOCTEXT("BakeUtils.PropPropMissingNode", "PropPropEdges: referenced prop was skipped during bake, skipping edge."));
			continue;
		}

		// Props sharing an attach bone move rigidly together; a prop-prop edge between them is meaningless.
		if (OutBakeData.AttributeGraph.Nodes[GraphNodeA].BoneName == OutBakeData.AttributeGraph.Nodes[GraphNodeB].BoneName)
		{
			continue;
		}

		// Skip if this pair already has an edge: duplicate/reversed PropPropEdges entries would
		// otherwise add a second edge that NodeNodeEdges' single-match removal can't fully undo.
		if (FindEdgeIdxForNodePair(OutBakeData, GraphNodeA, GraphNodeB) == INDEX_NONE)
		{
			AddBakeEdge(OutBakeData, GraphNodeA, GraphNodeB, ERelativeBodyNodeConstraintType::Full);
		}
	}

	// Add floor node/edges if any requests. This must finish before NodeNodeEdges runs below so
	// "Floor" is a resolvable name and its auto-generated edges exist to be explicitly added to or
	// removed from (e.g. removing hand_l<->Floor). Both skip conditions below are deliberately `if`
	// blocks, not early returns: NodeNodeEdges must still run for every other (non-floor) pair even
	// when floor itself is skipped or unused.
	if (OutBakeData.BakeFloorEdge.Find(true) != INDEX_NONE)
	{
		// Floor node. A hit here (before we've added it ourselves) means a real skeleton bone is
		// named "Floor" and collided with this reserved synthetic name -- not safe to paper over by
		// reusing that node (it would apply the floor's Normal/UpVector constraint against a real,
		// movable body as if it were the immovable floor). Skip floor entirely rather than corrupt it.
		if (FindNodeIdxForBone(OutBakeData, FName("Floor")) != INDEX_NONE)
		{
			FMessageLog(RelativeBodyBakeLogName).Error(LOCTEXT("BakeUtils.FloorNameCollision", "A body/prop bone is already named 'Floor' skipping floor node/edges entirely."));
		}
		else
		{
			const int32 NumGraphNodes = OutBakeData.AttributeGraph.Nodes.Num();
			int32 FloorNodeIdx = AddBakeNode(
				OutBakeData,
				FName("Floor"),
				FTransform::Identity,
				true,
				false,
				false,
				false,
				false,
				false);

			// Add floor edges for nodes requesting them
			for (int32 GraphNodeIdx = 0; GraphNodeIdx < NumGraphNodes; ++GraphNodeIdx)
			{
				if (!OutBakeData.BakeFloorEdge[GraphNodeIdx])
				{
					continue;
				}

				// If this is in the bodyfloorpelvisanchor list add (body-side) as anchor
				const FName NodeName = OutBakeData.AttributeGraph.Nodes[GraphNodeIdx].BoneName;
				const bool bBakeFloorPelvisAnchor = BodyFloorPelvisAnchors.Contains(NodeName);

				int32 NewEdgeIdx = AddBakeEdge(OutBakeData,GraphNodeIdx,FloorNodeIdx, ERelativeBodyNodeConstraintType::Normal, FVector3f::UpVector);
				// Set pelvic-anchor for body nodes
				OutBakeData.AttributeGraph.EdgeNodes[2*NewEdgeIdx+0].bPelvisOffsetAnchor = bBakeFloorPelvisAnchor;
			}
		}
	}

	// Explicit per-pair edge control by node name (body or prop; resolved now that all of them
	// exist). bBaking true adds the edge if it's missing; bBaking false removes it if present.
	for (const FNodeNodePairs& NodePair : NodeNodeEdges)
	{
		const int32 NodeAIdx = FindNodeIdxForBone(OutBakeData, NodePair.NodeA);
		const int32 NodeBIdx = FindNodeIdxForBone(OutBakeData, NodePair.NodeB);
		if (NodeAIdx == INDEX_NONE || NodeBIdx == INDEX_NONE)
		{
			FMessageLog(RelativeBodyBakeLogName).Warning(FText::Format(LOCTEXT("BakeUtils.NodeNodeEdgeNodeNotFound", "NodeNodeEdges: node '{0}' or '{1}' not found in graph, skipping edge."), FText::FromName(NodePair.NodeA), FText::FromName(NodePair.NodeB)));
			continue;
		}
		if (NodeAIdx == NodeBIdx)
		{
			FMessageLog(RelativeBodyBakeLogName).Warning(FText::Format(LOCTEXT("BakeUtils.NodeNodeEdgeSelfEdge", "NodeNodeEdges: NodeA and NodeB both resolve to '{0}', skipping edge."), FText::FromName(NodePair.NodeA)));
			continue;
		}

		if (NodePair.bBaking)
		{
			if (FindEdgeIdxForNodePair(OutBakeData, NodeAIdx, NodeBIdx) == INDEX_NONE)
			{
				// AppendPropToBakeData always adds prop-body edges as (prop, body) -- slot 0 is the
				// prop, slot 1 the body -- and ApplyGlueToPropWhenContact hardcodes that assumption.
				// Reorder here so a user-specified body-first NodeA/NodeB can't violate it.
				const bool bNodeAIsProp = OutBakeData.AttributeGraph.Nodes[NodeAIdx].bAttachBone;
				const bool bNodeBIsProp = OutBakeData.AttributeGraph.Nodes[NodeBIdx].bAttachBone;
				const bool bNeedsSwap = !bNodeAIsProp && bNodeBIsProp;
				const int32 FirstNodeIdx = bNeedsSwap ? NodeBIdx : NodeAIdx;
				const int32 SecondNodeIdx = bNeedsSwap ? NodeAIdx : NodeBIdx;
				AddBakeEdge(OutBakeData, FirstNodeIdx, SecondNodeIdx, ERelativeBodyNodeConstraintType::Full);
			}
		}
		else
		{
			// Remove every matching edge, not just the first: duplicate edges between this pair
			// (e.g. from a reversed/repeated PropPropEdges entry) must all be cleared so the pair
			// is actually disabled rather than leaving a stray duplicate baked and sampled.
			int32 ExistingEdgeIdx;
			while ((ExistingEdgeIdx = FindEdgeIdxForNodePair(OutBakeData, NodeAIdx, NodeBIdx)) != INDEX_NONE)
			{
				RemoveBakeEdge(OutBakeData, ExistingEdgeIdx);
			}
		}
	}
}

// ---------------------------------------------------------------------------
// FRelativeBodyBakeUtils — sampler helpers
// ---------------------------------------------------------------------------

FVector FRelativeBodyBakeUtils::ToUnitBodySpace(
	const FVector& WorldContactPoint,
	int32 GraphNodeIdx,
	const FBakeData& BakeData,
	const FTransform& BoneWorldTfm)
{
	FRelativeBodyTransform Tfm;
	const FTransform& LocalOffsetTfm = BakeData.AttributeGraph.Nodes[GraphNodeIdx].LocalOffsetTfm;
	ComputeBodyTransform(Tfm, LocalOffsetTfm, BoneWorldTfm);
	return InverseBodyTransform(Tfm, WorldContactPoint);
}

void FRelativeBodyBakeUtils::WriteBodyNotify(
	URelativeBodyBakeAnimNotify* Notify,
	const FBakeData& BakeData,
	const FBakeSampleData& SampleData)
{
	const int32 SampleCount = SampleData.PairSamples.Num();
	const int32 EdgeCount = BakeData.BodyEdgeCount;
	const int32 PairPtCount = 2 * SampleCount * EdgeCount;

	// Offset transforms for body nodes only (AnimSourceIdx == 0 = char, with geometry).
	const FRelativeBodyGraphData& GraphData = BakeData.AttributeGraph;
	for (int32 NodeIdx = 0; NodeIdx < GraphData.Nodes.Num(); ++NodeIdx)
	{
		const FBakeNodeMeshSource& MeshSource = BakeData.BakeMeshData[NodeIdx];
		if (MeshSource.AnimSourceIdx != 0 || MeshSource.Tris.IsEmpty())
		{
			continue;
		}

		const FRelativeBodyNodeData& Node = GraphData.Nodes[NodeIdx];
		Notify->OffsetTransformsForBones.Emplace(Node.BoneName, Node.LocalOffsetTfm);
	}

	for (int32 EdgeIdx = 0; EdgeIdx < EdgeCount; ++EdgeIdx)
	{
		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		
		bool bHasFixed = GraphData.Nodes[NodeIdxA].bForceFixed || GraphData.Nodes[NodeIdxB].bForceFixed;
		Notify->BodyPairs.Add(GraphData.Nodes[NodeIdxA].BoneName);
		Notify->BodyPairs.Add(GraphData.Nodes[NodeIdxB].BoneName);
		Notify->bBodyPairsIsParentDominates.Add(bHasFixed);
	}

	Notify->BodyPairsLocalReference.SetNumZeroed(PairPtCount);
	Notify->BodyPairsSampleTime.SetNumZeroed(SampleCount);
	Notify->NumSamples = SampleCount;

	for (int32 SampleIdx = 0; SampleIdx < SampleCount; ++SampleIdx)
	{
		Notify->BodyPairsSampleTime[SampleIdx] = SampleData.SampleTimes[SampleIdx];
		const FRelativeBodyFrameData& FrameData = SampleData.PairSamples[SampleIdx];
		for (int32 PairIdx=0; PairIdx < 2*EdgeCount; ++PairIdx)
		{
			const int32 NotifyPairIdx = 2 * SampleIdx * EdgeCount + PairIdx;
			Notify->BodyPairsLocalReference[NotifyPairIdx] = FrameData.LocalPairPts[PairIdx];
		}
	}
}

void FRelativeBodyBakeUtils::WritePropsNotify(
	URelativePropsBakeAnimNotify* Notify,
	const FBakeData& BakeData,
	const FBakeSampleData& SampleData)
{
	const FRelativeBodyGraphData& GraphData = BakeData.AttributeGraph;
	
	const int32 SampleNum = SampleData.PairSamples.Num();
	const int32 TotalEdges = GraphData.Edges.Num();
	const int32 PropEdgeBase = BakeData.BodyEdgeCount;
	const int32 PropEdgeCount = TotalEdges - PropEdgeBase;
	const int32 PairPtCount = 2 * SampleNum * PropEdgeCount;

	// Offset transforms for ALL nodes in graph order. TMap dedups by bone name so shared
	// attach bones (and the single "Floor" entry shared across props) collapse to one slot;
	// insertion order is preserved in the serialized TMap.
	for (const FRelativeBodyNodeData& Node : GraphData.Nodes)
	{
		Notify->OffsetTransformsForBones.Emplace(Node.BoneName, Node.LocalOffsetTfm);
	}

	for (int32 EdgeIdx = PropEdgeBase; EdgeIdx < TotalEdges; ++EdgeIdx)
	{
		const int32 NodeIdxA = GraphData.EdgeNodes[2*EdgeIdx+0].NodeIndex;
		const int32 NodeIdxB = GraphData.EdgeNodes[2*EdgeIdx+1].NodeIndex;
		
		bool bHasFixed = GraphData.Nodes[NodeIdxA].bForceFixed || GraphData.Nodes[NodeIdxB].bForceFixed;
		Notify->PropsPairs.Add(GraphData.Nodes[NodeIdxA].BoneName);
		Notify->PropsPairs.Add(GraphData.Nodes[NodeIdxB].BoneName);
		Notify->bPropsPairsIsParentDominates.Add(bHasFixed);
	}

	Notify->PropsPairsLocalReference.SetNumZeroed(PairPtCount);
	Notify->PropsPairsSampleTime.SetNumZeroed(SampleNum);
	Notify->NumSamples = SampleNum;

	for (int32 SampleIdx = 0; SampleIdx < SampleNum; ++SampleIdx)
	{
		Notify->PropsPairsSampleTime[SampleIdx] = SampleData.SampleTimes[SampleIdx];
		
		const FRelativeBodyFrameData& FrameData = SampleData.PairSamples[SampleIdx];
		int32 PropPairCount = FrameData.LocalPairPts.Num() - 2*PropEdgeBase;
		for (int32 PairIdx = 0; PairIdx < PropPairCount; ++PairIdx)
		{
			const int32 FullPairIdx = PairIdx + 2*PropEdgeBase;
			const int32 NotifyOffset = 2 * SampleIdx * PropEdgeCount + PairIdx;
			Notify->PropsPairsLocalReference[NotifyOffset] = FrameData.LocalPairPts[FullPairIdx];
		}
	}
}

void FRelativeBodyBakeUtils::WriteGraphNotify(
	URelativeGraphBakeAnimNotify* Notify,
	const FBakeData& BakeData,
	const FBakeSampleData& SampleData)
{
	Notify->GraphData = BakeData.AttributeGraph;
	Notify->SampleTimes = SampleData.SampleTimes;
	Notify->SamplePairs = SampleData.PairSamples;
}

void FRelativeBodyBakeUtils::BuildSkinMatrices(
	TArray<FMatrix44f>& OutRefToPose,
	const USkeletalMesh* Mesh,
	const TArray<FTransform>& BoneWorldTfms)
{
	const TArray<FMatrix44f>& RefBasesInvMatrix = Mesh->GetRefBasesInvMatrix();

	OutRefToPose.Init(FMatrix44f::Identity, RefBasesInvMatrix.Num());

	const FSkeletalMeshLODRenderData& LOD = Mesh->GetResourceForRendering()->LODRenderData[0];
	for (const FBoneIndexType BoneIndex : LOD.ActiveBoneIndices)
	{
		if (!RefBasesInvMatrix.IsValidIndex(BoneIndex) || !BoneWorldTfms.IsValidIndex(BoneIndex))
		{
			continue;
		}

		const FMatrix44f BoneToWorld = static_cast<FMatrix44f>(BoneWorldTfms[BoneIndex].ToMatrixWithScale());
		OutRefToPose[BoneIndex] = RefBasesInvMatrix[BoneIndex] * BoneToWorld;
	}
}

void FRelativeBodyBakeUtils::SampleFramePairVerts(
	FBakeSampleData& OutSampleData,
	const FBakeData& BakeData,
	int32 SampleRate,
	float ContactThreshold)
{
	if (BakeData.BakeAnimSources.IsEmpty())
	{
		return;
	}
	const FBakeAnimSource& CharAnimData = BakeData.BakeAnimSources[0];
	if (!CharAnimData.SkeletalMesh || !CharAnimData.AnimSequence)
	{
		return;
	}

	const FReferenceSkeleton& CharRefSkel = CharAnimData.SkeletalMesh->GetRefSkeleton();
	const float SequenceLength = CharAnimData.AnimSequence->GetPlayLength();
	const float SampleStep = 1.0f / FMath::Max(1.0f, static_cast<float>(SampleRate));
	const int32 SampleNum = FMath::RoundToInt(SequenceLength * static_cast<float>(SampleRate));

	OutSampleData.PairSamples.SetNum(SampleNum);
	OutSampleData.SampleTimes.SetNum(SampleNum);
	OutSampleData.EdgeContactDist.SetNum(SampleNum);
	OutSampleData.EdgeNodeBoneTfms.SetNum(SampleNum);

	const FAnimPoseEvaluationOptions EvalOptions{
		EAnimDataEvalType::Raw,
		true, 
		false,
		false,
		nullptr,
		true,
		false
	};

	const int32 NumGraphNodes = BakeData.AttributeGraph.Nodes.Num();
	const int32 NumSources = BakeData.BakeAnimSources.Num();

	// Per-vert AABB trees: one per non-plane vert
	// FMeshAndTree is non-copyable/non-movable (Adapter/Tree hold pointers into the struct);
	// TArray default-constructs in place on SetNum, and we never grow the array after this.
	TArray<FMeshTreeHelper> NodeTrees;
	NodeTrees.SetNum(NumGraphNodes);
	
	TArray<FVector> MeshVerts;
	for (int32 GraphIdx = 0; GraphIdx < NumGraphNodes; ++GraphIdx)
	{
		const FBakeNodeMeshSource& MeshSource = BakeData.BakeMeshData[GraphIdx];
		if (MeshSource.Tris.IsEmpty())
		{
			// Planar node
			continue;
		}
		
		// Widen side-data FVector3f RefVerts to FVector for the adapter.
		MeshVerts.Reset(MeshSource.RefVerts.Num());
		for (int32 i = 0; i < MeshSource.RefVerts.Num(); ++i)
		{
			MeshVerts.Add(FVector(MeshSource.RefVerts[i]));
		}
		
		NodeTrees[GraphIdx].Init(MeshVerts, MeshSource.Tris);
	}

	// NodeLocalToWorld[V] maps tree-storage frame to world. Identity for body nodes (their
	// trees hold world-space skinned positions); LocalOffsetTfm * NodeBoneTfms[V] for prop nodes
	// SampleTriTri composes BtoA  = NodeLocalToWorld[B] * NodeLocalToWorld[A].Inverse();
	// SampleTriPlane composes AtoP = NodeLocalToWorld[A] * NodeLocalToWorld[P].Inverse().
	TArray<FTransform> NodeLocalToWorld;
	NodeLocalToWorld.SetNum(NumGraphNodes);

	// Per-source bone world transforms, indexed [SourceIdx][BoneIdx]. One pose evaluation per
	// source per sample regardless of how many nodes use the source.
	TArray<TArray<FTransform>> PerSourceBoneWorldTfms;
	PerSourceBoneWorldTfms.SetNum(NumSources);

	// Per-source RefToPose skin matrices, built once per sample
	TArray<TArray<FMatrix44f>> PerSourceRefToPose;
	PerSourceRefToPose.SetNum(NumSources);

	TArray<FTransform> NodeBoneTfms;
	NodeBoneTfms.SetNum(NumGraphNodes);

	// Skinning buffer
	TArray<FVector> SkinVerts;
	
	FScopedSlowTask Task((float)SampleNum, NSLOCTEXT("RelativeBodyBakeUtils", "SampleFramePairVertsTask", "Sampling Frame Pair Verts..."));
	Task.MakeDialog();

	for (int32 SampleIdx = 0; SampleIdx < SampleNum; ++SampleIdx)
	{
		Task.EnterProgressFrame(1.0f);

		const float SampleTime = FMath::Clamp(static_cast<float>(SampleIdx) * SampleStep, 0.0f, SequenceLength);
		OutSampleData.SampleTimes[SampleIdx] = SampleTime;

		// ---- Per-source pose evaluation + skin matrices (one of each per source per sample) ----
		for (int32 SourceIdx = 0; SourceIdx < NumSources; ++SourceIdx)
		{
			const FBakeAnimSource& Source = BakeData.BakeAnimSources[SourceIdx];
			if (!Source.SkeletalMesh)
			{
				continue;
			}
			const FReferenceSkeleton& SrcRefSkel = Source.SkeletalMesh->GetRefSkeleton();
			const int32 NumSrcBones = SrcRefSkel.GetNum();
			PerSourceBoneWorldTfms[SourceIdx].SetNum(NumSrcBones);

			if (Source.AnimSequence)
			{
				const float PlayHead = Source.bLooping
					? FMath::Fmod(SampleTime - Source.StartTime, Source.AnimSequence->GetPlayLength())
					: FMath::Min(Source.AnimSequence->GetPlayLength(), SampleTime - Source.StartTime);
				FAnimPose Pose;
				UAnimPoseExtensions::GetAnimPoseAtTime(Source.AnimSequence, PlayHead, EvalOptions, Pose);
				for (int32 B = 0; B < NumSrcBones; ++B)
				{
					PerSourceBoneWorldTfms[SourceIdx][B] = UAnimPoseExtensions::GetBonePose(Pose, SrcRefSkel.GetBoneName(B), EAnimPoseSpaces::World);
				}
			}
			else
			{
				FRelativeBodyAnimUtils::GetRefGlobalPos(PerSourceBoneWorldTfms[SourceIdx], SrcRefSkel);
			}

			BuildSkinMatrices(PerSourceRefToPose[SourceIdx], Source.SkeletalMesh, PerSourceBoneWorldTfms[SourceIdx]);
		}

		const TArray<FTransform>& CharBoneWorldTfms = PerSourceBoneWorldTfms[0];

		// NodeBoneTfms: resolve graph-node BoneName in char skel (attach-bone semantics).
		for (int32 GraphIdx = 0; GraphIdx < NumGraphNodes; ++GraphIdx)
		{
			const int32 CharBoneIdx = CharRefSkel.FindBoneIndex(BakeData.AttributeGraph.Nodes[GraphIdx].BoneName);
			NodeBoneTfms[GraphIdx] = (CharBoneIdx != INDEX_NONE) ? CharBoneWorldTfms[CharBoneIdx] : FTransform::Identity;
		}

		// Per-node mesh update: NodeLocalToWorld + tree positions + (for now) floor world nodes.
		for (int32 GraphIdx = 0; GraphIdx < NumGraphNodes; ++GraphIdx)
		{
			const FBakeNodeMeshSource& MeshSource = BakeData.BakeMeshData[GraphIdx];
			if (MeshSource.Tris.IsEmpty())
			{
				continue;  // plane node
			}

			// Body nodes: tree contents are skinned-to-world. Prop nodes: tree contents are
			// attach-bone-local. Encoded in NodeLocalToWorld[V].
			const bool bBodyNode = (MeshSource.AnimSourceIdx == 0);
			NodeLocalToWorld[GraphIdx] = bBodyNode
				? FTransform::Identity
				: (BakeData.AttributeGraph.Nodes[GraphIdx].LocalOffsetTfm * NodeBoneTfms[GraphIdx]);

			// Refresh tree positions for anything that needs per-frame skinning
			const bool bNeedsSkin = (MeshSource.AnimSourceIdx != INDEX_NONE) && !MeshSource.SkinWeights.IsEmpty();
			if (bNeedsSkin)
			{
				const int32 AnimSourceIdx = MeshSource.AnimSourceIdx;
				const int32 NumMeshVerts = MeshSource.RefVerts.Num();
				const TArray<FMatrix44f>& RefToPose = PerSourceRefToPose[AnimSourceIdx];
				
				SkinVerts.SetNumUninitialized(NumMeshVerts);
				for (int32 AnimVertIdx = 0; AnimVertIdx < NumMeshVerts; ++AnimVertIdx)
				{
					FVector3f SkinVert = FVector3f::ZeroVector;
					for (const UE::AnimationCore::FBoneWeight& BoneWeight : MeshSource.SkinWeights[AnimVertIdx])
					{
						const FVector3f& RefVert = MeshSource.RefVerts[AnimVertIdx];
						const FMatrix44f& SkinMatrix = RefToPose[BoneWeight.GetBoneIndex()];
						SkinVert += SkinMatrix.TransformPosition(RefVert) * BoneWeight.GetWeight();
					}
					
					SkinVerts[AnimVertIdx] = FVector(SkinVert);
				}
				
				NodeTrees[GraphIdx].UpdateVerts(SkinVerts);
			}
		}

		FRelativeBodyFrameData& FrameData = OutSampleData.PairSamples[SampleIdx];
		ProcessSampleEdges(
			FrameData,
			OutSampleData.EdgeContactDist[SampleIdx],
			OutSampleData.EdgeNodeBoneTfms[SampleIdx],
			BakeData,
			NodeTrees,
			NodeLocalToWorld,
			NodeBoneTfms,
			ContactThreshold);
	}
}

void FRelativeBodyBakeUtils::ApplyGlueToPropWhenContact(
	FBakeSampleData& InOutSampleData,
	const FRelativeBodyGraphData& GraphData,
	const TArray<bool>& NodeGlueToPropWhenContact,
	float ContactThreshold)
{
	const int32 NumSamples = InOutSampleData.PairSamples.Num();
	const int32 NumEdges = GraphData.Edges.Num();
	if (NumSamples == 0 || NumEdges == 0
		|| InOutSampleData.EdgeContactDist.Num() != NumSamples
		|| InOutSampleData.EdgeNodeBoneTfms.Num() != NumSamples)
	{
		return;
	}

	for (int32 EdgeIdx = 0; EdgeIdx < NumEdges; ++EdgeIdx)
	{
		bool bApplyGlueToPropWhenContact = false;
		for (int32 Side = 0; Side < 2; ++Side)
		{
			const int32 NodeIdx = GraphData.EdgeNodes[2*EdgeIdx+Side].NodeIndex;
			if (NodeGlueToPropWhenContact.IsValidIndex(NodeIdx) && NodeGlueToPropWhenContact[NodeIdx])
			{
				bApplyGlueToPropWhenContact = true;
				break;
			}
		}

		if (bApplyGlueToPropWhenContact)
		{

			const int32 PropEdgeNodeIdx = 2*EdgeIdx+0;
			const int32 BodyEdgeNodeIdx = 2*EdgeIdx+1;
			const int32 PropNodeIdx = GraphData.EdgeNodes[PropEdgeNodeIdx].NodeIndex;
			const int32 BodyNodeIdx = GraphData.EdgeNodes[BodyEdgeNodeIdx].NodeIndex;

			// Freeze each contiguous below-threshold run to its own raw average. RunStart ==
			// INDEX_NONE means "not currently in a run"; the extra FrameIdx == NumSamples pass
			// flushes a run that extends to the last frame.
			int32 RunStart = INDEX_NONE;
			for (int32 FrameIdx = 0; FrameIdx <= NumSamples; ++FrameIdx)
			{
				const bool bInContact = (FrameIdx < NumSamples) && (InOutSampleData.EdgeContactDist[FrameIdx][EdgeIdx] <= ContactThreshold);
				if (bInContact)
				{
					if (RunStart == INDEX_NONE)
					{
						RunStart = FrameIdx;
					}
					continue;
				}

				if (RunStart == INDEX_NONE)
				{
					continue;
				}

				const int32 RunEnd = FrameIdx - 1; // Inclusive
				FVector3f PropAverageInBodyLocal = FVector3f::ZeroVector;
				FVector3f BodyAverage = FVector3f::ZeroVector;
				for (int32 RunFrameIdx = RunStart; RunFrameIdx <= RunEnd; ++RunFrameIdx)
				{
					BodyAverage += InOutSampleData.PairSamples[RunFrameIdx].LocalPairPts[BodyEdgeNodeIdx];
					
					FRelativeBodyTransform FramePropTfm;
					ComputeBodyTransform(FramePropTfm, GraphData.Nodes[PropNodeIdx].LocalOffsetTfm, InOutSampleData.EdgeNodeBoneTfms[RunFrameIdx][PropEdgeNodeIdx]);
					FRelativeBodyTransform FrameBodyTfm;
					ComputeBodyTransform(FrameBodyTfm, GraphData.Nodes[BodyNodeIdx].LocalOffsetTfm, InOutSampleData.EdgeNodeBoneTfms[RunFrameIdx][BodyEdgeNodeIdx]);
					
					const FVector WorldPt = ApplyBodyTransform(FramePropTfm, FVector(InOutSampleData.PairSamples[RunFrameIdx].LocalPairPts[PropEdgeNodeIdx]));
					PropAverageInBodyLocal +=  FVector3f(InverseBodyTransform(FrameBodyTfm, WorldPt));
					
				}
				BodyAverage /= static_cast<float>(RunEnd - RunStart + 1);
				PropAverageInBodyLocal /= static_cast<float>(RunEnd - RunStart + 1);

				for (int32 RunFrameIdx = RunStart; RunFrameIdx <= RunEnd; ++RunFrameIdx)
				{
					InOutSampleData.PairSamples[RunFrameIdx].LocalPairPts[BodyEdgeNodeIdx] = BodyAverage;
					
					FRelativeBodyTransform FrameBodyTfm;
					ComputeBodyTransform(FrameBodyTfm, GraphData.Nodes[BodyNodeIdx].LocalOffsetTfm, InOutSampleData.EdgeNodeBoneTfms[RunFrameIdx][BodyEdgeNodeIdx]);
					const FVector WorldPt = ApplyBodyTransform(FrameBodyTfm, FVector(PropAverageInBodyLocal));

					FRelativeBodyTransform FramePropTfm;
					ComputeBodyTransform(FramePropTfm, GraphData.Nodes[PropNodeIdx].LocalOffsetTfm, InOutSampleData.EdgeNodeBoneTfms[RunFrameIdx][PropEdgeNodeIdx]);
					InOutSampleData.PairSamples[RunFrameIdx].LocalPairPts[PropEdgeNodeIdx] = FVector3f(InverseBodyTransform(FramePropTfm, WorldPt));
				}

				RunStart = INDEX_NONE;
			}
		}
	}
}

void FRelativeBodyBakeUtils::TemporalSmoothFrameSamples(FBakeSampleData& OutSmoothedData, const FBakeSampleData& InSampleData, int32 SmoothRadius)
{
	int32 NumSamples = InSampleData.PairSamples.Num();
	if (NumSamples == 0 || SmoothRadius <= 0)
	{
		return;
	}
	
	OutSmoothedData.SampleTimes = InSampleData.SampleTimes;
	OutSmoothedData.PairSamples.SetNum(InSampleData.PairSamples.Num());
	
	// TODO: Can do better smoothing or re-interp if we want, but just assume all equal-sampled framerates for now
	int32 NumEgdeNodes = InSampleData.PairSamples[0].LocalPairPts.Num();
	for (int32 FrameIdx = 0; FrameIdx < NumSamples; ++FrameIdx)
	{
		const int32 MinSmoothIdx = FMath::Max(FrameIdx - SmoothRadius, 0);
		const int32 MaxSmoothIdx = FMath::Min(FrameIdx + SmoothRadius, NumSamples - 1);
		
		TArray<FVector3f>& SmoothedPoints = OutSmoothedData.PairSamples[FrameIdx].LocalPairPts;
		SmoothedPoints.SetNumUninitialized(NumEgdeNodes);
		for (int BodyIdx = 0; BodyIdx < NumEgdeNodes; ++BodyIdx)
		{
			OutSmoothedData.PairSamples[FrameIdx].LocalPairPts[BodyIdx] = FVector3f::Zero();
			float SumWeight = 0.0f;
			for (int32 ConvFrameIdx = MinSmoothIdx; ConvFrameIdx <= MaxSmoothIdx; ++ConvFrameIdx)
			{
				const TArray<FVector3f>& Points = InSampleData.PairSamples[ConvFrameIdx].LocalPairPts;
				
				const float Sigma = 0.25f * static_cast<float>(SmoothRadius);
				const float SmoothDist = static_cast<float>(ConvFrameIdx - FrameIdx);
				const float SmoothWeight = FMath::Exp(-0.5f * (SmoothDist * SmoothDist) / (Sigma * Sigma));
				
				SmoothedPoints[BodyIdx] += SmoothWeight * Points[BodyIdx];
				SumWeight += SmoothWeight;
			}
			SmoothedPoints[BodyIdx] /= SumWeight;
		}
	}
}

#undef LOCTEXT_NAMESPACE
