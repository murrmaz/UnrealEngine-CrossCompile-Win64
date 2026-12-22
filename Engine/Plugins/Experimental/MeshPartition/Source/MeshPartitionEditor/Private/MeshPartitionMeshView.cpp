// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPartitionMeshView.h"

#include "DynamicMeshEditor.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "DynamicMesh/DynamicMeshBulkEdit.h"
#include "MeshAdapter/MeshVertexNormals.h"
#include "MeshPartitionMeshData.h"

namespace UE::MeshPartition
{
namespace MeshViewLocals
{
	static const FName BaseIDOverlayLayerName = TEXT("MegaMeshBaseID");

	/**
	 * Adapter over the base mesh which only exposes the triangles fully inside the view, with their vertices remapped to view indices.
	 */
	struct FMeshViewAdapter
	{
		const FMeshData* Mesh = nullptr;
		/** Base mesh VID -> view vertex index, INDEX_NONE if the vertex is not in the view. */
		TConstArrayView<int32> BaseToViewVertex;
		/** Positions indexed by view vertex index. */
		TConstArrayView<FVector3d> ViewPositions;

		int32 MaxVertexID() const { return ViewPositions.Num(); }
		bool IsVertex(int32 VertexID) const { return ViewPositions.IsValidIndex(VertexID); }
		int32 MaxTriangleID() const { return Mesh->MaxTriangleID(); }

		bool IsTriangle(int32 InTriangleID) const
		{
			if (!Mesh->IsTriangle(InTriangleID))
			{
				return false;
			}
			const Geometry::FIndex3i Triangle = Mesh->GetTriangle(InTriangleID);
			return BaseToViewVertex[Triangle.A] != INDEX_NONE
				&& BaseToViewVertex[Triangle.B] != INDEX_NONE
				&& BaseToViewVertex[Triangle.C] != INDEX_NONE;
		}

		Geometry::FIndex3i GetTriangle(int32 InTriangleID) const
		{
			checkSlow(IsTriangle(InTriangleID));

			const Geometry::FIndex3i Triangle = Mesh->GetTriangle(InTriangleID);
			return Geometry::FIndex3i(BaseToViewVertex[Triangle.A], BaseToViewVertex[Triangle.B], BaseToViewVertex[Triangle.C]);
		}

		void GetTriVertices(int32 InTriangleID, FVector3d& OutA, FVector3d& OutB, FVector3d& OutC) const
		{
			checkSlow(IsTriangle(InTriangleID));

			const Geometry::FIndex3i ViewTriangle = GetTriangle(InTriangleID);
			OutA = ViewPositions[ViewTriangle.A];
			OutB = ViewPositions[ViewTriangle.B];
			OutC = ViewPositions[ViewTriangle.C];
		}
	};
}

FDynamicSubmesh::FDynamicSubmesh(const FMeshData& InSourceMesh, const TArray<int>& InTriangles, TSet<Geometry::FIndex2i>&& InEdgesOnSubmeshBoundary)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FDynamicSubmesh::Construct);

	SourceMesh = &InSourceMesh;
	EdgesOnSubmeshBoundary = MoveTemp(InEdgesOnSubmeshBoundary);

	// Most vertices are in about six triangles. Expect about half as many vertices as triangles.
	SourceToSubmeshVertex.Reset(InTriangles.Num() / 2);
	SubmeshToSourceVertex.Reserve(InTriangles.Num() / 2);
	// Numbers submesh vertices in order of first use.
	auto FindOrAddVertex = [this](int32 SourceVID)
	{
		bool bAdded = false;
		const int32 SubmeshVID = SourceToSubmeshVertex.FindOrAdd(SourceVID, SubmeshToSourceVertex.Num(), bAdded);
		if (bAdded)
		{
			SubmeshToSourceVertex.Add(SourceVID);
		}
		return SubmeshVID;
	};
	TArray<Geometry::FIndex3i> SubmeshTriangles;
	SubmeshTriangles.SetNumUninitialized(InTriangles.Num());
	for (int32 Index = 0; Index < InTriangles.Num(); ++Index)
	{
		const Geometry::FIndex3i SourceTriangle = InSourceMesh.GetTriangle(InTriangles[Index]);
		const int32 SubmeshA = FindOrAddVertex(SourceTriangle.A);
		const int32 SubmeshB = FindOrAddVertex(SourceTriangle.B);
		const int32 SubmeshC = FindOrAddVertex(SourceTriangle.C);
		SubmeshTriangles[Index] = Geometry::FIndex3i(SubmeshA, SubmeshB, SubmeshC);
	}

	// Submesh triangle ID i is InTriangles[i]. Triangles that would make an edge non-manifold are skipped, leaving their IDs unused.
	{
		Geometry::FDynamicMeshBulkEdit BulkEdit(Mesh);
		BulkEdit.Initialize(SubmeshToSourceVertex.Num(), SubmeshTriangles.Num(), 0);
		for (int32 SubmeshVID = 0; SubmeshVID < SubmeshToSourceVertex.Num(); ++SubmeshVID)
		{
			BulkEdit.SetVertex(SubmeshVID, InSourceMesh.GetVertex(SubmeshToSourceVertex[SubmeshVID]));
		}
		for (int32 Index = 0; Index < SubmeshTriangles.Num(); ++Index)
		{
			BulkEdit.SetTriVertexIndices(Index, SubmeshTriangles[Index]);
		}
		BulkEdit.Finalize();
	}

	Mesh.EnableAttributes();

	const int32 NumSourceUVChannels = InSourceMesh.GetNumSourceUVChannels();
	Mesh.Attributes()->SetNumUVLayers(NumSourceUVChannels);

	TArray<Geometry::FDynamicMeshUVOverlay*> SourceUVOverlays;
	SourceUVOverlays.Reserve(NumSourceUVChannels);
	for (int32 ChannelIdx = 0; ChannelIdx < NumSourceUVChannels; ++ChannelIdx)
	{
		SourceUVOverlays.Add(Mesh.Attributes()->GetUVLayer(ChannelIdx));
	}

	const TArray<FName> WeightLayerNames = InSourceMesh.GetWeightLayerNames();
	Mesh.Attributes()->SetNumWeightLayers(WeightLayerNames.Num());

	Mesh.Attributes()->SetNumPolygroupLayers(1);
	Geometry::FDynamicMeshPolygroupAttribute* BaseIDLayer = Mesh.Attributes()->GetPolygroupLayer(0);
	BaseIDLayer->SetName(MeshViewLocals::BaseIDOverlayLayerName);
	BaseIDLayer->Initialize(INDEX_NONE);

	// UV element IDs match submesh VIDs
	for (int32 ChannelIdx = 0; ChannelIdx < NumSourceUVChannels; ++ChannelIdx)
	{
		Geometry::FDynamicMeshUVOverlay* Overlay = SourceUVOverlays[ChannelIdx];
		for (int32 SubmeshVID = 0; SubmeshVID < SubmeshToSourceVertex.Num(); ++SubmeshVID)
		{
			const FVector2f SourceUV = InSourceMesh.GetVertexUV(SubmeshToSourceVertex[SubmeshVID], ChannelIdx);
			Overlay->AppendElement(&SourceUV.X);
		}
	}

	for (const int32 TriangleID : Mesh.TriangleIndicesItr())
	{
		for (Geometry::FDynamicMeshUVOverlay* Overlay : SourceUVOverlays)
		{
			Overlay->SetTriangle(TriangleID, SubmeshTriangles[TriangleID]);
		}
		BaseIDLayer->SetScalarValue(TriangleID, InSourceMesh.GetBaseID(InTriangles[TriangleID]));
	}

	for (int32 LayerIndex = 0; LayerIndex < WeightLayerNames.Num(); ++LayerIndex)
	{
		Geometry::FDynamicMeshWeightAttribute* SubmeshWeightLayer = Mesh.Attributes()->GetWeightLayer(LayerIndex);
		SubmeshWeightLayer->SetName(WeightLayerNames[LayerIndex]);
		const TArray<float>& SourceWeights = InSourceMesh.GetWeightLayerValues(WeightLayerNames[LayerIndex]);
		for (int32 VertexIndex = 0; VertexIndex < SubmeshToSourceVertex.Num(); ++VertexIndex)
		{
			SubmeshWeightLayer->SetValue(VertexIndex, &SourceWeights[SubmeshToSourceVertex[VertexIndex]]);
		}
	}
}

bool FDynamicSubmesh::VertexExistsInBaseMesh(int InVertexID) const
{
	check(SourceMesh);
	const int FromID = MapVertexToBaseMesh(InVertexID);
	return FromID != INDEX_NONE && SourceMesh->IsVertex(FromID);
}

void FDynamicSubmesh::RemapToParentMesh(const FMeshData& InNewSourceMesh)
{
	// Remove any attributes which are no longer in the parent mesh from the submesh.
	// Due to how the submesh works, it has to latch on to any attribute layers which were added (globally) to the mesh,
	// even if this specific submesh wasn't intending to read or even modify those layers.
	// At some point in the future, attributes will become sparse data and views which neither read/write to those channels
	// will not need to hold data for them.

	SourceMesh = &InNewSourceMesh;

	TMap<FName, Geometry::FDynamicMeshWeightAttribute*> SubmeshWeightLayers;
	if (Mesh.Attributes())
	{
		for (int Index = 0; Index < Mesh.Attributes()->NumWeightLayers(); ++Index)
		{
			Geometry::FDynamicMeshWeightAttribute* WeightLayer = Mesh.Attributes()->GetWeightLayer(Index);
			SubmeshWeightLayers.Add(WeightLayer->GetName(), WeightLayer);
		}

		const TSet<FName> SourceMeshWeightLayers = TSet<FName>(InNewSourceMesh.GetWeightLayerNames());

		auto RemoveWeightLayerByName = [](Geometry::FDynamicMeshAttributeSet* Attributes, const FName& WeightLayerName)
		{
			for (int Index = 0; Index < Attributes->NumWeightLayers(); ++Index)
			{
				if (Attributes->GetWeightLayer(Index)->GetName() == WeightLayerName)
				{
					Attributes->RemoveWeightLayer(Index);
					return true;
				}
			}
			return false;
		};

		for (const TPair<FName, Geometry::FDynamicMeshWeightAttribute*>& SubmeshWeightLayer : SubmeshWeightLayers)
		{
			if (!SourceMeshWeightLayers.Contains(SubmeshWeightLayer.Key))
			{
				ensure(RemoveWeightLayerByName(Mesh.Attributes(), SubmeshWeightLayer.Key));
			}
		}
	}
}

bool FDynamicSubmesh::GetSubmeshInternalBoundaryEdges(TSet<int>& OutSubmeshInternalBoundaryEdges) const
{
	// This function can fail if the submesh modified the boundary edges.
	// todo: only detects submesh modifications that add new boundary vertices (e.g. splits), not edge collapses or triangle deletions
	bool bAllBoundaryEdgesMapped = true;

	for (int SubmeshEdgeID : Mesh.BoundaryEdgeIndicesItr())
	{
		Geometry::FIndex2i SubmeshEdgeVIDs = Mesh.GetEdgeV(SubmeshEdgeID);

		int BaseMeshVIDA = MapVertexToBaseMesh(SubmeshEdgeVIDs.A);
		int BaseMeshVIDB = MapVertexToBaseMesh(SubmeshEdgeVIDs.B);

		Geometry::FIndex2i SourceEdgeVIDs(BaseMeshVIDA, BaseMeshVIDB);
		SourceEdgeVIDs.Sort();

		if (EdgesOnSubmeshBoundary.Contains(SourceEdgeVIDs))
		{
			OutSubmeshInternalBoundaryEdges.Add(SubmeshEdgeID);
		}
		else if (!VertexExistsInBaseMesh(SubmeshEdgeVIDs.A) || !VertexExistsInBaseMesh(SubmeshEdgeVIDs.B))
		{
			// boundary edge with a submesh-created vertex, the returned boundary edges may be missing shared edges
			bAllBoundaryEdgesMapped = false;
		}
		// else: boundary edge of the base mesh itself, don't include in the output set
	}

	return bAllBoundaryEdgesMapped;
}

TMap<FName, Geometry::FDynamicMeshWeightAttribute*> FDynamicSubmesh::GetSubmeshWeightLayers()
{
	TMap<FName, Geometry::FDynamicMeshWeightAttribute*> Result;
	if (Mesh.Attributes())
	{
		for (int Index = 0; Index < Mesh.Attributes()->NumWeightLayers(); ++Index)
		{
			Geometry::FDynamicMeshWeightAttribute* WeightLayer = Mesh.Attributes()->GetWeightLayer(Index);

			Result.Add(WeightLayer->GetName(), WeightLayer);
		}
	}
	return Result;
}

FMeshView::FMeshView(FMeshData* InMesh, FBox InBounds, EMeshViewComponents InReadComponents, EMeshViewComponents InWriteComponents, const TArray<FName>& InUsedChannels)
: MeshInternal(InMesh)
, Bounds(InBounds)
, ReadComponents(InReadComponents)
, WriteComponents(InWriteComponents)
, UsedChannels(InUsedChannels)
{
	ensure(MeshInternal);
	ensureMsgf(!EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexNormals), TEXT("EMeshViewComponents::VertexNormals is currently read only and cannot be written."));
}

bool FMeshView::Compare(const MeshPartition::FMeshView& InOther)
{
	return VertexIDs == InOther.VertexIDs
		&& VertexPositions == InOther.VertexPositions
		&& TriangleIDs == InOther.TriangleIDs
		&& VertexUVs == InOther.VertexUVs
		&& VertexNormals == InOther.VertexNormals
		&& AttributeWeightChannels.OrderIndependentCompareEqual(InOther.AttributeWeightChannels);
}

void FMeshView::Build()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::Build);

	if (ensure(MeshInternal != nullptr))
	{
		const bool bWritesVertexPos = EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexPos);
		const bool bReadsVertexPos = EnumHasAnyFlags(ReadComponents, EMeshViewComponents::VertexPos);
		const bool bNeedsDynamicSubmesh = EnumHasAnyFlags(ReadComponents | WriteComponents, EMeshViewComponents::DynamicSubmesh);
		const bool bNeedsVertexAttributeWeight = EnumHasAnyFlags(ReadComponents | WriteComponents, EMeshViewComponents::VertexAttributeWeight);
		const bool bNeedsVertexUVs = EnumHasAnyFlags(ReadComponents | WriteComponents, EMeshViewComponents::VertexUVs);
		const bool bReadsVertexNormals = EnumHasAnyFlags(ReadComponents, EMeshViewComponents::VertexNormals);
		
		if (bNeedsVertexUVs)
		{
			VertexUVs.SetNum(MeshInternal->GetNumSourceUVChannels());
		}

		// if the mesh view is reading from a dynamic submesh, it is more efficient to build other components while building the submesh
		if (bNeedsDynamicSubmesh)
		{
			VertexIDs.Reset(0);
			
			TArray<uint8> VertexInBounds;
			VertexInBounds.SetNumUninitialized(MeshInternal->MaxVertexID());
			for (int32 VertexID : MeshInternal->VertexIndicesItr())
			{
				VertexInBounds[VertexID] = Bounds.IsInside(MeshInternal->GetVertex(VertexID)) ? 1 : 0;
			}

			TSet<Geometry::FIndex2i> EdgesOnSubmeshBoundary;
			for (int TriangleID : MeshInternal->TriangleIndicesItr())
			{
				const Geometry::FIndex3i Triangle = MeshInternal->GetTriangle(TriangleID);
				const int32 NumVerticesInBounds = VertexInBounds[Triangle.A] + VertexInBounds[Triangle.B] + VertexInBounds[Triangle.C];
				if (NumVerticesInBounds == 3)
				{
					TriangleIDs.Add(TriangleID);
				}
				else if (NumVerticesInBounds > 0)
				{
					TriangleIDsTouchingBounds.Add(TriangleID);
					
					Geometry::FIndex2i EdgeA(Triangle.A, Triangle.B);
					Geometry::FIndex2i EdgeB(Triangle.B, Triangle.C);
					Geometry::FIndex2i EdgeC(Triangle.C, Triangle.A);

					EdgeA.Sort();
					EdgeB.Sort();
					EdgeC.Sort();
					EdgesOnSubmeshBoundary.Append( { EdgeA, EdgeB, EdgeC });
				}
			}

			Submesh = MeshPartition::FDynamicSubmesh(*MeshInternal, TriangleIDs, MoveTemp(EdgesOnSubmeshBoundary));

			for (int SubmeshVertexID : Submesh.GetSubmesh().VertexIndicesItr())
			{
				const int VertexID = Submesh.MapVertexToBaseMesh(SubmeshVertexID);
				const FVector3d Vertex = Submesh.GetSubmesh().GetVertex(SubmeshVertexID);

				if (Bounds.IsInside(Vertex))
				{
					const int ViewVertexIndex = VertexIDs.Emplace(VertexID);
					if (bWritesVertexPos)
					{
						VertexPositions.EmplaceAt(ViewVertexIndex, Vertex);
					}
				}
			}
		}
		// Otherwise all the remaining components are retrieved per-vertex:
		else
		{
			VertexIDs.Reset(0);

			for (int VertexID : MeshInternal->VertexIndicesItr())
			{
				const FVector3d Vertex = MeshInternal->GetVertex(VertexID);
				if (Bounds.IsInside(Vertex))
				{
					const int ViewVertexIndex = VertexIDs.Emplace(VertexID);

					// Writing to vertex positions requires building a buffer of all vertex positions since it currently reuses the same buffer for writes.
					// #todo: it may be a better idea to separate writebacks to the vertex positions into a separate buffer of pairs of (vid, pos) to allow sparse writes
					// Vertex normals are computed from these cached positions in BuildVertexNormals().
					if (bReadsVertexPos || bWritesVertexPos || bReadsVertexNormals)
					{
						VertexPositions.Emplace(Vertex);
					}
					
					if (bNeedsVertexUVs)
					{
						for (int UVChannelIndex = 0; UVChannelIndex < MeshInternal->GetNumSourceUVChannels(); ++UVChannelIndex)
						{
							VertexUVs[UVChannelIndex].Emplace(MeshInternal->GetVertexUV(VertexID, UVChannelIndex));
						}
					}
				}
			}
		}

		if (bReadsVertexNormals)
		{
			BuildVertexNormals();
		}

		if (bNeedsVertexAttributeWeight)
		{
			for (const FName WeightLayerName : MeshInternal->GetWeightLayerNames())
			{
				if (!UsedChannels.Contains(WeightLayerName))
				{
					continue;
				}

				TArray<float> WeightChannelValues = MeshInternal->GetWeightLayerValues(WeightLayerName, VertexIDs);
				AttributeWeightChannels.Emplace(WeightLayerName, MoveTemp(WeightChannelValues));
			}
		}
	}
}

void FMeshView::BuildVertexNormals()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::BuildVertexNormals);

	const bool bHasSubmesh = EnumHasAnyFlags(ReadComponents | WriteComponents, EMeshViewComponents::DynamicSubmesh);

	VertexNormals.Reset();

	const int32 NumViewVertices = VertexIDs.Num();
	if (NumViewVertices == 0)
	{
		return;
	}

	// Only triangles fully inside the bounds contribute, so the normals only depend on data inside the bounds (data outside of the bounds isn't covered by modifier dependencies).
	VertexNormals.SetNumZeroed(NumViewVertices);

	if (bHasSubmesh)
	{
		const Geometry::FDynamicMesh3& SubmeshMesh = Submesh.GetSubmesh();

		// If this ensure fails, we made a change to how Build constructs the submesh (it is non-compact and we are not building the VertexID array) 
		// which breaks our assumptions here.
		if (!ensureMsgf(SubmeshMesh.IsCompactV() && SubmeshMesh.MaxVertexID() == NumViewVertices,
			TEXT("MeshView submesh vertices no longer map 1:1 to view vertices, vertex normals will be zero.")))
		{
			return;
		}

		Geometry::MeshNormals::ComputeVertexNormals(SubmeshMesh, VertexNormals, /*bRequireDeterministicNormals=*/true);
	}
	else
	{
		// Build the dense base VID -> view index map
		TArray<int32> BaseToViewVertex;
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::BuildVertexNormals::VertexMap);
			BaseToViewVertex.Init(INDEX_NONE, MeshInternal->MaxVertexID());
			for (int32 ViewVertexIndex = 0; ViewVertexIndex < NumViewVertices; ++ViewVertexIndex)
			{
				BaseToViewVertex[VertexIDs[ViewVertexIndex]] = ViewVertexIndex;
			}
		}

		const MeshViewLocals::FMeshViewAdapter FilteredMesh{ MeshInternal, BaseToViewVertex, VertexPositions };
		Geometry::MeshNormals::ComputeVertexNormals(FilteredMesh, VertexNormals, /*bRequireDeterministicNormals=*/true);
	}
}

void FMeshView::RemapParentMesh(FMeshData* InNewMeshInternal)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::RemapParentMesh);

	MeshInternal = InNewMeshInternal;
	Submesh.RemapToParentMesh(*InNewMeshInternal);
}

FVector3d FMeshView::GetVertexPos(int InVertexIndex) const
{
	if (EnumHasAnyFlags(ReadComponents, EMeshViewComponents::DynamicSubmesh))
	{
		const int32 VertexID = VertexIDs[InVertexIndex];
		const int32 SubmeshVID = Submesh.MapVertexToSubmesh(VertexID);
		return Submesh.GetSubmesh().GetVertex(SubmeshVID);
	}
	else
	{
		ensureMsgf(
			EnumHasAnyFlags(ReadComponents, EMeshViewComponents::VertexPos),
			TEXT("Attempted to retrieve vertex ids but mesh view components doesn't contain vertex data")
		);
		return VertexPositions[InVertexIndex];
	}
}

float FMeshView::GetVertexAttributeWeight(FName InChannelName, int InVertexIndex) const
{
	ensureMsgf(EnumHasAnyFlags(ReadComponents, EMeshViewComponents::VertexAttributeWeight),
			TEXT("Attempted to retrieve a vertex weight but mesh view components doesn't contain vertex weight data"));

	const TArray<float>* WeightChannel = AttributeWeightChannels.Find(InChannelName);

	if ((WeightChannel == nullptr) || (InVertexIndex >= WeightChannel->Num()))
	{
		return 0.f;
	}

	return (*WeightChannel)[InVertexIndex];
}

FVector2f FMeshView::GetVertexUV(int InVertexIndex, int InUVChannelIndex) const
{
	if (EnumHasAnyFlags(ReadComponents, EMeshViewComponents::DynamicSubmesh))
	{
		const int32 VertexID = VertexIDs[InVertexIndex];
		const int32 SubmeshVID = Submesh.MapVertexToSubmesh(VertexID);
		
		const Geometry::FDynamicMeshUVOverlay* UVOverlay = Submesh.GetSubmesh().Attributes()->GetUVLayer(InUVChannelIndex); 
		if (UVOverlay)
		{
			TArray<int> Elements;
			int ElementID;
			// return any element. Mesh Data does not support split attributes.
			if (UVOverlay->FindAnyElementIDAtVertex(SubmeshVID, ElementID))
			{
				return UVOverlay->GetElement(ElementID);
			}
		}
	}
	else if (ensureMsgf(
		EnumHasAnyFlags(ReadComponents, EMeshViewComponents::VertexUVs),
		TEXT("Attempted to retrieve vertex uvs but mesh view components doesn't contain uv data")
	))
	{
		return VertexUVs[InUVChannelIndex][InVertexIndex];
	}
	return {};
}

FVector3f FMeshView::GetVertexNormal(int InVertexIndex) const
{
	if (!ensureMsgf(EnumHasAnyFlags(ReadComponents, EMeshViewComponents::VertexNormals),
			TEXT("Attempted to retrieve a vertex normal but mesh view components doesn't contain vertex normal data"))
		|| !ensure(VertexNormals.IsValidIndex(InVertexIndex)))
	{
		return FVector3f::ZeroVector;
	}

	return VertexNormals[InVertexIndex];
}

void FMeshView::SetVertexPos(int InVertexIndex, FVector3d InNewVertexPos)
{
	const bool bCanWriteVertexPos = EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexPos);

	if (!ensureMsgf(bCanWriteVertexPos, TEXT("MegaMesh Modifier attempted to write a vertex position without declaring it's intention to do so in it's modifier descriptor")))
	{
		return;
	}

	if (!ensureMsgf(Bounds.IsInsideOrOn(InNewVertexPos), TEXT("MegaMesh Modifier attempted to move a vertex outside allowed bounds!")))
	{
		return;
	}

	// Reflect any new vertex positions in the submesh immediately
	if (EnumHasAnyFlags(ReadComponents, EMeshViewComponents::DynamicSubmesh))
	{
		const int32 VertexID = VertexIDs[InVertexIndex];
		const int SubmeshVID = Submesh.MapVertexToSubmesh(VertexID);
		Submesh.GetSubmesh().SetVertex(SubmeshVID, InNewVertexPos);
	}

	VertexPositions[InVertexIndex] = InNewVertexPos;
}

void FMeshView::SetVertexUV(int InVertexIndex, FVector2f InNewVertexUV, int InUVChannelIndex)
{
	const bool bCanWriteVertexUV = EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexUVs);

	if (!ensureMsgf(bCanWriteVertexUV, TEXT("MegaMesh Modifier attempted to write a vertex uv without declaring it's intention to do so in it's modifier descriptor")))
	{
		return;
	}

	if (!ensure(VertexIDs.IsValidIndex(InVertexIndex))
		|| !ensure(InUVChannelIndex >= 0 && InUVChannelIndex < FMeshData::MAX_SOURCE_UV_CHANNELS))
	{
		return;
	}

	// Reflect UV writes in the submesh immediately
	if (EnumHasAnyFlags(ReadComponents | WriteComponents, EMeshViewComponents::DynamicSubmesh))
	{
		const int32 VertexID = VertexIDs[InVertexIndex];
		const int SubmeshVID = Submesh.MapVertexToSubmesh(VertexID);
		if (!ensure(InUVChannelIndex < Submesh.GetSubmesh().Attributes()->NumUVLayers()))
		{
			return;
		}
		Geometry::FDynamicMeshUVOverlay* UVOverlay = Submesh.GetSubmesh().Attributes()->GetUVLayer(InUVChannelIndex); 
		if (UVOverlay)
		{
			TArray<int> Elements;
			UVOverlay->GetVertexElements(SubmeshVID, Elements);
			for (int ElementID : Elements)
			{
				UVOverlay->SetElement(ElementID, InNewVertexUV);
			}
		}
		return;
	}

	if (!ensure(VertexUVs.IsValidIndex(InUVChannelIndex) && VertexUVs[InUVChannelIndex].IsValidIndex(InVertexIndex)))
	{
		return;
	}
	VertexUVs[InUVChannelIndex][InVertexIndex] = InNewVertexUV;
}

void FMeshView::SetVertexAttributeWeight(FName InChannelName, int InVertexIndex, float InNewVertexWeight)
{
	const bool bCanWriteWeight = EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexAttributeWeight);

	if (!ensureMsgf(bCanWriteWeight, TEXT("MegaMesh Modifier attempted to write a vertex weight without declaring it's intention to do so in it's modifier descriptor")))
	{
		return;
	}
	if (!ensureMsgf(!EnumHasAnyFlags(WriteComponents, EMeshViewComponents::DynamicSubmesh),
					TEXT("MegaMesh Modifier attempted to write vertex weights on the view instead of the dynamic submesh.")))
	{
		return;
	}

	TArray<float>* WeightChannel = AttributeWeightChannels.Find(InChannelName);
	if (!ensureMsgf(WeightChannel != nullptr, 
					TEXT("Modifier attempted to write vertex weights to a channel not found on view. Channels must be declared in FInstanceInfo::UsedChannels.")))
	{
		return;
	}

	if (!ensureMsgf(WeightChannel->IsValidIndex(InVertexIndex),
					TEXT("Modifier attempt to write vertex weights to invalid vertex index, %d. Channel has %d vertices"), InVertexIndex, WeightChannel->Num()))
	{
		return;
	}

	(*WeightChannel)[InVertexIndex] = InNewVertexWeight;
}

void FMeshView::Writeback()
{
	using namespace UE::MeshPartition;

	if (EnumHasAnyFlags(WriteComponents, EMeshViewComponents::DynamicSubmesh))
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::WritebackSubmeshData);

		ensureMsgf(
			!EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexPos),
			TEXT("MeshView is writing to dynamic submesh and vertex pos at the same time, this doesn't make sense as dynamic submesh is a stronger way to write back to vertex pos!")
		);

		Geometry::FDynamicMesh3& DynamicMesh = Submesh.GetSubmesh();

		const TArray<FName>& WeightLayerNames = MeshInternal->GetWeightLayerNames();
		TMap<FName, Geometry::FDynamicMeshWeightAttribute*> SubmeshWeightLayers = Submesh.GetSubmeshWeightLayers();

		const int32 SubmeshNumUVLayers = FMath::Min(DynamicMesh.Attributes()->NumUVLayers(), MeshPartition::FMeshData::MAX_SOURCE_UV_CHANNELS);

		// Note the submesh path always reads/writes UVs, because otherwise submesh-based modifiers will clear existing UVs
		// but we only grow additional UV layers if the write flag is enabled.
		// #todo: should we control the number/growth of UV layers more systematically in the definition, or in the modifier instance infos?
		if (EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexUVs))
		{
			if (MeshInternal->GetNumSourceUVChannels() < SubmeshNumUVLayers)
			{
				MeshInternal->SetNumSourceUVChannels(SubmeshNumUVLayers);
			}
		}

		TArray<Geometry::FDynamicMeshUVOverlay*> SubmeshUVOverlays;
		SubmeshUVOverlays.Reserve(SubmeshNumUVLayers);
		for (int32 ChannelIdx = 0; ChannelIdx < SubmeshNumUVLayers; ++ChannelIdx)
		{
			SubmeshUVOverlays.Add(DynamicMesh.Attributes()->GetUVLayer(ChannelIdx));
		}

		// It's possible that some modifiers do not respect the weight and polygroup layers.
		// For polygroup layers, this is an error on the part of the modifier author as we lose the information about which base
		// a triangle originated from. It's important that this information remains present on the dynamic mesh as it is preserved
		// through splits/merges and when we reinsert, the information is still there. As a fallback, assign everything to the 
		// base with index 0.
		const Geometry::FDynamicMeshPolygroupAttribute* SubmeshBaseIDLayer = nullptr;

		for (int PolygroupIndex = 0; PolygroupIndex < DynamicMesh.Attributes()->NumPolygroupLayers(); ++PolygroupIndex)
		{
			const Geometry::FDynamicMeshPolygroupAttribute* PolygroupLayer = DynamicMesh.Attributes()->GetPolygroupLayer(PolygroupIndex);
			if (PolygroupLayer->GetName() == MeshViewLocals::BaseIDOverlayLayerName)
			{
				SubmeshBaseIDLayer = PolygroupLayer;
			}
		}

		ensureMsgf(SubmeshBaseIDLayer, TEXT("MegaMeshMeshView's DynamicSubmesh is missing the polygroup layer to indicate the source Base index. This is required for channel texture generation"));

		// Keep view triangle i in place if submesh triangle i maps to the same source vertices in the same order.
		// Write the vertices of kept triangles back to their source vertices, and append the other submesh vertices.
		// Writing a vertex to its MapVertexToBaseMesh source vertex is only safe for vertices of kept triangles, because a modifier can free a submesh vertex and reuse its ID for a new vertex.
		TArray<int32> SubmeshToFinalVID;
		SubmeshToFinalVID.Init(INDEX_NONE, DynamicMesh.MaxVertexID());
		TBitArray<> KeptTriangles(false, TriangleIDs.Num());
		int32 NumKeptTriangles = 0;
		for (int32 Index = 0; Index < FMath::Min(TriangleIDs.Num(), DynamicMesh.MaxTriangleID()); ++Index)
		{
			if (!DynamicMesh.IsTriangle(Index))
			{
				continue;
			}
			const Geometry::FIndex3i SubmeshTriangle = DynamicMesh.GetTriangle(Index);
			const Geometry::FIndex3i SourceTriangle(
				Submesh.MapVertexToBaseMesh(SubmeshTriangle.A), Submesh.MapVertexToBaseMesh(SubmeshTriangle.B), Submesh.MapVertexToBaseMesh(SubmeshTriangle.C));
			if (SourceTriangle == MeshInternal->GetTriangle(TriangleIDs[Index]))
			{
				KeptTriangles[Index] = true;
				++NumKeptTriangles;
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					SubmeshToFinalVID[SubmeshTriangle[Corner]] = SourceTriangle[Corner];
				}
			}
		}

		// Remove the view triangles that aren't kept, and any vertices this leaves isolated
		for (int32 Index = 0; Index < TriangleIDs.Num(); ++Index)
		{
			if (!KeptTriangles[Index])
			{
				MeshInternal->RemoveTriangle(TriangleIDs[Index], /* bRemoveIsolatedVertices = */ true);
			}
		}

		// Find the submesh vertices to append that must merge with their source vertex.
		// Merge only across edges that were on the submesh boundary when the submesh was created.
		// Check that the source vertex still exists.
		TArray<TPair<int32, int32>> SubmeshAndSourceVIDsToMerge;
		int32 NumAppendedVertices = 0;
		for (int32 SubmeshVID : DynamicMesh.VertexIndicesItr())
		{
			if (SubmeshToFinalVID[SubmeshVID] != INDEX_NONE)
			{
				continue;
			}
			++NumAppendedVertices;
			const int32 SourceVID = Submesh.MapVertexToBaseMesh(SubmeshVID);
			if (SourceVID == INDEX_NONE || !MeshInternal->IsVertex(SourceVID))
			{
				continue;
			}
			for (int32 SubmeshEID : DynamicMesh.VtxEdgesItr(SubmeshVID))
			{
				if (!DynamicMesh.IsBoundaryEdge(SubmeshEID))
				{
					continue;
				}
				const Geometry::FIndex2i EdgeV = DynamicMesh.GetEdgeV(SubmeshEID);
				Geometry::FIndex2i SourceEdge(SourceVID, Submesh.MapVertexToBaseMesh(EdgeV.A == SubmeshVID ? EdgeV.B : EdgeV.A));
				SourceEdge.Sort();
				if (Submesh.EdgesOnSubmeshBoundary.Contains(SourceEdge))
				{
					SubmeshAndSourceVIDsToMerge.Emplace(SubmeshVID, SourceVID);
					break;
				}
			}
		}

		// AppendVertex fills freed IDs first, so reserve only for the vertices that don't fit in them
		MeshInternal->ReserveAdditionalVertices(FMath::Max(0, NumAppendedVertices - (MeshInternal->MaxVertexID() - MeshInternal->VertexCount())));
		TArray<int32> CopiedSubmeshVIDs;
		CopiedSubmeshVIDs.Reserve(DynamicMesh.VertexCount());
		TArray<int32> FinalVIDs;
		FinalVIDs.Reserve(DynamicMesh.VertexCount());
		for (int32 SubmeshVID : DynamicMesh.VertexIndicesItr())
		{
			const FVector3d Position = DynamicMesh.GetVertex(SubmeshVID);
			int32& FinalVID = SubmeshToFinalVID[SubmeshVID];
			if (FinalVID == INDEX_NONE)
			{
				FinalVID = MeshInternal->AppendVertex(Position);
			}
			else
			{
				MeshInternal->SetVertex(FinalVID, Position);
			}
			CopiedSubmeshVIDs.Add(SubmeshVID);
			FinalVIDs.Add(FinalVID);
		}

		TArray<float> WeightLayerValues;
		WeightLayerValues.SetNumUninitialized(CopiedSubmeshVIDs.Num());
		for (const FName& WeightLayerName : WeightLayerNames)
		{
			// A cached submesh may not have weight layers that were added by modifiers loaded after caching occurred.
			const Geometry::FDynamicMeshWeightAttribute* const* SubmeshWeightLayer = SubmeshWeightLayers.Find(WeightLayerName);
			if (!SubmeshWeightLayer)
			{
				continue;
			}
			for (int32 Index = 0; Index < CopiedSubmeshVIDs.Num(); ++Index)
			{
				(*SubmeshWeightLayer)->GetValue(CopiedSubmeshVIDs[Index], &WeightLayerValues[Index]);
			}
			MeshInternal->SetWeightLayerValues(WeightLayerName, FinalVIDs, WeightLayerValues);
		}

		MeshInternal->ReserveAdditionalTriangles(FMath::Max(0, DynamicMesh.TriangleCount() - NumKeptTriangles - (MeshInternal->MaxTriangleID() - MeshInternal->TriangleCount())));
		const int32 CopyNumUVLayers = FMath::Min(MeshInternal->GetNumSourceUVChannels(), SubmeshUVOverlays.Num());
		for (int SubmeshTriangleIndex : DynamicMesh.TriangleIndicesItr())
		{
			const Geometry::FIndex3i Triangle = DynamicMesh.GetTriangle(SubmeshTriangleIndex);
			Geometry::FIndex3i FinalTriangle;
			FinalTriangle.A = SubmeshToFinalVID[Triangle.A];
			FinalTriangle.B = SubmeshToFinalVID[Triangle.B];
			FinalTriangle.C = SubmeshToFinalVID[Triangle.C];
			const bool bKept = SubmeshTriangleIndex < KeptTriangles.Num() && KeptTriangles[SubmeshTriangleIndex];
			const int FinalTID = bKept ? TriangleIDs[SubmeshTriangleIndex] : MeshInternal->AppendTriangle(FinalTriangle);

			int BaseID = 0;
			if (SubmeshBaseIDLayer)
			{
				SubmeshBaseIDLayer->GetValue(SubmeshTriangleIndex, &BaseID);
			}
			MeshInternal->SetBaseID(FinalTID, BaseID);

			for (int32 ChannelIdx = 0; ChannelIdx < CopyNumUVLayers; ++ChannelIdx)
			{
				Geometry::FDynamicMeshUVOverlay* SourceOverlay = SubmeshUVOverlays[ChannelIdx];
				Geometry::FIndex3i ElementTri = SourceOverlay->GetTriangle(SubmeshTriangleIndex);

				if (ElementTri.A != INDEX_NONE)
				{
					for (int TriangleVertexIndex = 0; TriangleVertexIndex < 3; ++TriangleVertexIndex)
					{
						const int FinalVertexIndex = FinalTriangle[TriangleVertexIndex];
						const FVector2f SourceUV = SourceOverlay->GetElement(ElementTri[TriangleVertexIndex]);
						MeshInternal->SetVertexUV(FinalVertexIndex, SourceUV, ChannelIdx);
					}
				}
			}
		}

		if (!SubmeshAndSourceVIDsToMerge.IsEmpty())
		{
			TArray<TPair<int, int>> MergePairs;
			MergePairs.Reserve(SubmeshAndSourceVIDsToMerge.Num());
			for (const TPair<int32, int32>& SubmeshAndSourceVID : SubmeshAndSourceVIDsToMerge)
			{
				MergePairs.Emplace(SubmeshToFinalVID[SubmeshAndSourceVID.Key], SubmeshAndSourceVID.Value);
			}
			MeshInternal->MergeVertexPairs(MergePairs, { TriangleIDsTouchingBounds });
		}
	}
	else if (EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexPos))
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::WritebackVertexPositions);

		for (int VertexIndex = 0; VertexIndex < VertexIDs.Num(); ++VertexIndex)
		{
			const int VertexID = VertexIDs[VertexIndex];
			const FVector3d VertexPos = VertexPositions[VertexIndex];
			MeshInternal->SetVertex(VertexID, VertexPos);
		}
	}

	if (EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexAttributeWeight) && !EnumHasAnyFlags(WriteComponents, EMeshViewComponents::DynamicSubmesh))
	{
		for (const TPair<FName, TArray<float>>& Channel : AttributeWeightChannels)
		{
			const FName& ChannelName = Channel.Key;
			const TArray<float>& Weights = Channel.Value;

			MeshInternal->SetWeightLayerValues(ChannelName, VertexIDs, Weights);
		}
	}

	if (EnumHasAnyFlags(WriteComponents, EMeshViewComponents::VertexUVs) && !EnumHasAnyFlags(WriteComponents, EMeshViewComponents::DynamicSubmesh))
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FMeshView::WritebackUVs);

		// The task graph preallocates channels declared in FInstanceInfo::WrittenUVChannels.
		// Never grow shared mesh arrays here: disjoint vertex-only writebacks run concurrently.
		if (!ensureMsgf(VertexUVs.Num() <= MeshInternal->GetNumSourceUVChannels(), TEXT("UV writes require channels declared before view construction")))
		{
			return;
		}
		for (int UVChannelIndex = 0; UVChannelIndex < VertexUVs.Num(); ++UVChannelIndex)
		{
			const TArray<FVector2f>& UVChannel = VertexUVs[UVChannelIndex];
			for (int VertexIndex = 0; VertexIndex < VertexIDs.Num(); ++VertexIndex)
			{
				const int VertexID = VertexIDs[VertexIndex];
				const FVector2f VertexUV = UVChannel[VertexIndex];
				MeshInternal->SetVertexUV(VertexID, VertexUV, UVChannelIndex);
			}
		}
	}
}

void FMeshView::Release()
{
	Submesh = MeshPartition::FDynamicSubmesh{};
	VertexIDs.Empty();
	TriangleIDs.Empty();
	VertexPositions.Empty();
	VertexUVs.Empty();
	VertexNormals.Empty();
	AttributeWeightChannels.Empty();
	TriangleIDsTouchingBounds.Empty();
}

bool FMeshView::GetSubmeshInternalBoundaryEdges(TSet<int32>& OutSubmeshEIDs) const
{
	return Submesh.GetSubmeshInternalBoundaryEdges(OutSubmeshEIDs);
}

double FMeshView::GetMemoryUsageMB() const
{
	uint64 ByteCount = Submesh.GetByteCount();
	ByteCount += VertexIDs.GetAllocatedSize();
	ByteCount += VertexPositions.GetAllocatedSize();
	ByteCount += VertexUVs.GetAllocatedSize();
	for (const TArray<FVector2f>& UVs : VertexUVs)
	{
		ByteCount += UVs.GetAllocatedSize();
	}
	ByteCount += VertexNormals.GetAllocatedSize();
	ByteCount += TriangleIDs.GetAllocatedSize();
	ByteCount += TriangleIDsTouchingBounds.GetAllocatedSize();
	for (const TPair<FName, TArray<float>>& Pair : AttributeWeightChannels)
	{
		ByteCount += Pair.Value.GetAllocatedSize();
	}
	return static_cast<double>(ByteCount) / (1024 * 1024);
}
} // namespace UE::MeshPartition
