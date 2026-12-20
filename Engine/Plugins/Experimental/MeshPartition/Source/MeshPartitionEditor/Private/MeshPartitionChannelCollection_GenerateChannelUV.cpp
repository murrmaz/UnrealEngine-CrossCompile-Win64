// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPartitionChannelCollection.h"
#include "MeshPartitionChannelSeamErasure.h"
#include "RenderCooker/MaterialCacheFieldBake.h"

#include "Tasks/Task.h"
#include "Async/ParallelFor.h"
#include "AutoRTFM.h"

#include "MeshPartitionEditorComponent.h"
#include "MeshPartitionModifierComponent.h"
#include "MeshPartitionModifierDescriptors.h"
#include "MeshPartitionModifierTaskGraph.h"
#include "MeshPartitionDefinition.h"
#include "MeshPartitionEditorModule.h"
#include "MeshPartitionEditorLLM.h"


#include "DynamicMesh/DynamicMeshTriangleAttribute.h"
#include "Parameterization/DynamicMeshUVEditor.h"
#include "Parameterization/MeshUVPacking.h"
#include "Parameterization/PatchBoxUVLayout.h"
#include "Parameterization/UVElementLayout.h"
#include "Parameterization/UVElementLayoutPacking.h"
#include "Parameterization/UVPacking.h"
#include "MeshQueries.h"

#include "VEUV/VEUVOptimizer.h"

#include "JOULE/Core/JouleConfig.h"
#include "JOULE/Optimizer.h"
#include "JOULE/Viz/JouleVizHistory.h"

#include "Util/SizedDisjointSet.h"

#include "Containers/BitArray.h"
#include "Misc/Optional.h"

#include "UObject/ConstructorHelpers.h"

#include "UObject/Object.h"

using namespace UE::Geometry;
using namespace UE::Math;

namespace UE::MeshPartition
{
namespace MegaMeshChannelCollectionLocals
{
	namespace Packer
	{
		TArray<FVector2f> EvalRectanglesAndDomainSize(FVector2f& OutInitialDomainSize, const TArray<FBox2f>& InRectangles)
		{
			TArray<FVector2f> RectangleSizes;
			RectangleSizes.Init(FVector2f(0), InRectangles.Num());

			for (int32 i = 0; i < InRectangles.Num(); ++i)
			{
				RectangleSizes[i] = InRectangles[i].GetSize();
				OutInitialDomainSize = FVector2f::Max(OutInitialDomainSize, RectangleSizes[i]);
			}

			return RectangleSizes;
		}

		TArray<int32> SortRectangles(const TArray<FVector2f>& InRectangleSizes)
		{
			TArray<int32> RectangleIndices;
			RectangleIndices.Init(0, InRectangleSizes.Num());
			for (int32 i = 0; i < InRectangleSizes.Num(); ++i)
			{
				RectangleIndices[i] = i;
			}

			RectangleIndices.Sort([InRectangleSizes](const int32& RectA, const int32& RectB)
				{
					const FVector2f& RSA = InRectangleSizes[RectA];
					const FVector2f& RSB = InRectangleSizes[RectB];
					float A = RSA.X * RSA.Y;
					float B = RSB.X * RSB.Y;
					return A > B; // Order from largest to smallest area
				});

			return RectangleIndices;
		}

		int32 FindBestFreeRectangle(const FVector2f& InRectSize, float InMargin, TArray<FBox2f>& InOutFreeRectangles)
		{
			// Adjust rect with Margin
			FVector2f NewRectSize = InRectSize + 2.0f * InMargin;

			int32 BestFreeRectIdx = INDEX_NONE;
			float BestFit = std::numeric_limits<float>::infinity();

			for (int32 i = 0; i < InOutFreeRectangles.Num(); ++i)
			{
				FBox2f& FR = InOutFreeRectangles[i];
				FVector2f FRSize = FR.GetSize();

				if ((NewRectSize.X <= FRSize.X) && (NewRectSize.Y <= FRSize.Y))
				{
					// evaluate how fit is the tested rect within the candidate free rect
					float Fit = (NewRectSize.X * NewRectSize.Y) - (FRSize.X * FRSize.Y);
					if (Fit < BestFit)
					{
						BestFit = Fit;
						BestFreeRectIdx = i;
					}
				}
			}

			return BestFreeRectIdx;
		}

		TArray<FBox2f> SplitFreeRect(const FVector2f& InRectSize, float InMargin, const FBox2f& InFreeRect)
		{
			// Adjust rect with Margin
			FVector2f NewRectSize = InRectSize + 2.0f * InMargin;

			// Split the occupied free rect
			FVector2f RemainingSize = InFreeRect.GetSize() - NewRectSize;

			FVector2f H(InFreeRect.Min.X + NewRectSize.X, InFreeRect.Min.Y);
			FVector2f V(InFreeRect.Min.X, InFreeRect.Min.Y + NewRectSize.Y);

			FVector2f HM(H.X, InFreeRect.Max.Y);
			FVector2f VM(InFreeRect.Max.X, V.Y);

			bool XSpace = (RemainingSize.X > InMargin);
			bool YSpace = (RemainingSize.Y > InMargin);

			TArray<FBox2f> RemainingRects;
			if (XSpace && YSpace)
			{
				if (RemainingSize.X < RemainingSize.Y)
				{
					RemainingRects.Add(FBox2f(V, InFreeRect.Max));
					RemainingRects.Add(FBox2f(H, VM));
				}
				else
				{
					RemainingRects.Add(FBox2f(H, InFreeRect.Max));
					RemainingRects.Add(FBox2f(V, HM));
				}
			}
			else
			{
				if (XSpace)
				{
					RemainingRects.Add(FBox2f(H, InFreeRect.Max));
				}
				if (YSpace)
				{
					RemainingRects.Add(FBox2f(V, InFreeRect.Max));
				}
			}

			return RemainingRects;
		}

		FBox2f PlaceFreeRectAndSplit(const FVector2f& InRectSize, float InMargin, int32 BestFitRectIdx, TArray<FBox2f>& InOutFreeRectangles)
		{
			FBox2f& FreeRect = InOutFreeRectangles[BestFitRectIdx];

			// Assign new location of placed rect
			FBox2f NewRect(FreeRect.Min + InMargin, FreeRect.Min + InMargin + InRectSize);

			TArray<FBox2f> RemainingRects = SplitFreeRect(InRectSize, InMargin, FreeRect);

			InOutFreeRectangles.RemoveAt(BestFitRectIdx);
			InOutFreeRectangles.Append(RemainingRects);

			return NewRect;
		}

		bool Atlas_MaxRects(TArray<FBox2f>& OutDestRectangles, TArray<FBox2f>& OutFreeRects, const FVector2f& InDomainSize, const TArray<int32>& InSrcRectanglesIndices, const TArray<FVector2f>& InSrcRectangleSizes, float InMargin)
		{
			TArray<FBox2f> FreeRectangles = { FBox2f(FVector2f(0), InDomainSize) };

			for (int32 RectIdx : InSrcRectanglesIndices)
			{
				const FVector2f& RectSize = InSrcRectangleSizes[RectIdx];
				int32 BestFreeRectIdx = FindBestFreeRectangle(RectSize, InMargin, FreeRectangles);
				if (BestFreeRectIdx != INDEX_NONE)
				{
					OutDestRectangles[RectIdx] = PlaceFreeRectAndSplit(RectSize, InMargin, BestFreeRectIdx, FreeRectangles);
				}
				else
				{
					return false;
				}
			}

			OutFreeRects = FreeRectangles;
			return true;
		}

		TArray<FBox2f> CreateAtlas(const TArray<FBox2f>& InSrcRectangles, float InMargin, TArray<FBox2f>& OutFreeRects)
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_Packer_CreateAtlas);

			if (!ensure(InSrcRectangles.Num() >= 1))
			{
				return {};
			}

			if (InSrcRectangles.Num() == 1)
			{
				float OneMinus2Margins = 1.f - 2.f * InMargin;
				FBox2f Rect = InSrcRectangles[0];
				FVector2f RectSize = Rect.GetSize();
				Rect.Min = FVector2f(InMargin);
				if (RectSize.X > RectSize.Y)
				{
					Rect.Max = FVector2f(InMargin + OneMinus2Margins, InMargin + OneMinus2Margins * RectSize.Y / RectSize.X);

					if (Rect.Max.Y < OneMinus2Margins)
						OutFreeRects.Add(FBox2f(FVector2f(0, Rect.Max.Y + InMargin), FVector2f(1.0f)));
				}
				else
				{
					Rect.Max = FVector2f(InMargin + OneMinus2Margins * RectSize.X / RectSize.Y, InMargin + OneMinus2Margins);
					if (Rect.Max.X < OneMinus2Margins)
						OutFreeRects.Add(FBox2f(FVector2f(Rect.Max.X + InMargin, 0.0f), FVector2f(1.0f)));
				}
				return { Rect };
			}
			else
			{
				// Sort the Rectangles by diminishing area and eval a initial domain size encompassing the largest rect
				FVector2f DomainSize(0);
				TArray<FVector2f> SrcRectanglesSizes = EvalRectanglesAndDomainSize(DomainSize, InSrcRectangles);
				TArray<int32> SrcRectanglesIndices = SortRectangles(SrcRectanglesSizes);

				// Allocate result placed rectangles
				TArray<FBox2f> PlacedRectangles;
				PlacedRectangles.Init(FBox2f(EForceInit::ForceInit), InSrcRectangles.Num());

				// After first domain size Evaluation, the margin needs to grow proportionally
				float MarginSize = InMargin * DomainSize.GetAbsMax();
				float IterationDomainGrowth = 1.1f;
				while (!Atlas_MaxRects(PlacedRectangles, OutFreeRects, DomainSize, SrcRectanglesIndices, SrcRectanglesSizes, MarginSize))
				{
					DomainSize *= IterationDomainGrowth;
					MarginSize = InMargin * DomainSize.GetAbsMax();
				}

				// Fit the domain size as tight as we can around the found arrengement and run the placement algo one more time
				FVector2f  FitDomainBox(0);
				for (const FBox2f& Rect : PlacedRectangles)
				{
					FitDomainBox = FVector2f::Max(FitDomainBox, Rect.Max);
				}
				MarginSize = InMargin * FitDomainBox.GetAbsMax();
				DomainSize = FVector2f(FitDomainBox.GetMax() + 2.0f * MarginSize);
				Atlas_MaxRects(PlacedRectangles, OutFreeRects, DomainSize, SrcRectanglesIndices, SrcRectanglesSizes, MarginSize);

				// Got results
				// Rescale the placed Rectangles
				FVector2f InvDomainSize(1.0f / DomainSize.X, 1.0f / DomainSize.Y);
				for (auto& R : PlacedRectangles)
				{
					R.Min *= InvDomainSize;
					R.Max *= InvDomainSize;
				}
				for (auto& R : OutFreeRects)
				{
					R.Min *= InvDomainSize;
					R.Max *= InvDomainSize;
				}

				// Move is required here because NRVO is not guaranteed here.
				return MoveTemp(PlacedRectangles);
			}
		}
	} // End namespace Packer

	void CreateUVLayout_PerformThroughDynamicMesh(FMeshData& InSectionMesh, TConstArrayView<int32> TriangleIDs, TFunctionRef<void(Geometry::FDynamicMesh3&)> UVLayoutFunc, int32 AssignBaseIndex)
	{
		// Copy the triangles that need new UV unwrap to a dynamic mesh so we can use geometry processing algorithms
		TArray<int32> SectionVIDToMeshVID;
		SectionVIDToMeshVID.Init(INDEX_NONE, InSectionMesh.MaxVertexID());
		TArray<int32> MeshVIDToSectionVID;
		FDynamicMesh3 Mesh;
		for (int32 TID : TriangleIDs)
		{
			const FIndex3i SectionTri = InSectionMesh.GetTriangle(TID);
			FIndex3i ExtractTri;
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				const int32 SectionVID = SectionTri[SubIdx];
				int32& MeshVID = SectionVIDToMeshVID[SectionVID];
				if (MeshVID == INDEX_NONE)
				{
					MeshVID = Mesh.AppendVertex(InSectionMesh.GetVertex(SectionVID));
					// Mesh vertices must be 1:1 w/ the MeshVIDToSectionVID array
					const int32 AddedIndex = MeshVIDToSectionVID.Add(SectionVID);
					checkSlow(AddedIndex == MeshVID);
				}
				ExtractTri[SubIdx] = MeshVID;
			}
			Mesh.AppendTriangle(ExtractTri);
		}

		// Copy per-vertex data separately, so we can add it back as needed
		TArray<FVector3f> MeshNormals;
		TArray<float> MeshWeights;
		TArray<FName> WeightLayerNames = InSectionMesh.GetWeightLayerNames();
		MeshNormals.SetNumUninitialized(MeshVIDToSectionVID.Num());
		MeshWeights.SetNumUninitialized(WeightLayerNames.Num() * MeshVIDToSectionVID.Num());

		TArray<TArray<FVector2f>> AllSourceUVs;
		const int32 NumSourceChannels = InSectionMesh.GetNumSourceUVChannels();
		AllSourceUVs.SetNum(NumSourceChannels);
		for (int32 ChannelIdx = 0; ChannelIdx < NumSourceChannels; ++ChannelIdx)
		{
			AllSourceUVs[ChannelIdx].SetNumUninitialized(MeshVIDToSectionVID.Num());
		}

		for (int32 MeshVID = 0; MeshVID < MeshVIDToSectionVID.Num(); ++MeshVID)
		{
			int32 SectionVID = MeshVIDToSectionVID[MeshVID];
			MeshNormals[MeshVID] = InSectionMesh.GetVertexNormal(SectionVID);

			// Store all source UV channels
			for (int32 ChannelIdx = 0; ChannelIdx < NumSourceChannels; ++ChannelIdx)
			{
				AllSourceUVs[ChannelIdx][MeshVID] = InSectionMesh.GetVertexUV(SectionVID, ChannelIdx);
			}

			int32 MeshWeightBase = MeshVID * WeightLayerNames.Num();
			for (int32 WeightIdx = 0; WeightIdx < WeightLayerNames.Num(); ++WeightIdx)
			{
				MeshWeights[MeshWeightBase + WeightIdx] = InSectionMesh.GetWeightLayerValue(WeightLayerNames[WeightIdx], SectionVID);
			}
		}

		// Do the UV unwrap
		Mesh.EnableAttributes();
		Mesh.Attributes()->SetNumUVLayers(1);
		FDynamicMeshUVOverlay& Overlay = *Mesh.Attributes()->GetUVLayer(0);
		UVLayoutFunc(Mesh);
		// UVLayoutFunc must not change the underlying mesh topology, just the UVs
		if (!ensure(Mesh.MaxVertexID() == MeshNormals.Num() && Mesh.IsCompact()))
		{
			// If the mesh isn't 1:1 w/ the source data, no way to transfer the UVs back
			return;
		}

		// Delete all the triangles that we will unwrap, so we can re-add them below with new UV topology
		for (int32 TID : TriangleIDs)
		{
			InSectionMesh.RemoveTriangle(TID, true);
		}

		// Transfer the new UV overlay elements back to the section mesh, and apply the normals/weights from their source vertices
		TArray<int32> MeshElToNewVertex;
		MeshElToNewVertex.Init(INDEX_NONE, Overlay.MaxElementID());
		for (int32 ElID : Overlay.ElementIndicesItr())
		{
			int32 ParentVID = Overlay.GetParentVertex(ElID);
			int32 NewSectionVID = InSectionMesh.AppendVertex(Mesh.GetVertex(ParentVID));
			MeshElToNewVertex[ElID] = NewSectionVID;

			InSectionMesh.SetChannelUV(NewSectionVID, Overlay.GetElement(ElID));

			for (int32 ChannelIdx = 0; ChannelIdx < NumSourceChannels; ++ChannelIdx)
			{
				InSectionMesh.SetVertexUV(NewSectionVID, AllSourceUVs[ChannelIdx][ParentVID], ChannelIdx);
			}

			InSectionMesh.SetVertexNormal(NewSectionVID, MeshNormals[ParentVID]);
			int32 WeightIndexBase = ParentVID * WeightLayerNames.Num();
			for (int32 WeightIdx = 0; WeightIdx < WeightLayerNames.Num(); ++WeightIdx)
			{
				InSectionMesh.SetWeightLayerValue(WeightLayerNames[WeightIdx], NewSectionVID, MeshWeights[WeightIndexBase + WeightIdx]);
			}
		}
		// Add the unwrapped triangles back to the InSectionMesh
		for (int32 TID : Mesh.TriangleIndicesItr())
		{
			FIndex3i ElTri = Overlay.GetTriangle(TID);
			FIndex3i NewTri;
			if (!ensure(ElTri.A != INDEX_NONE))
			{
				// We should not have unset triangles in the overlay? Implies unwrap failed.
				continue;
			}
			for (int32 SubIdx = 0; SubIdx < 3; ++SubIdx)
			{
				NewTri[SubIdx] = MeshElToNewVertex[ElTri[SubIdx]];
			}
			int32 NewTID = InSectionMesh.AppendTriangle(NewTri);
			InSectionMesh.SetBaseID(NewTID, AssignBaseIndex);
		}
	}

	/**
	 * Repack a UV overlay's islands without per-island rescaling, using the section domain's target resolution and gutter
	 */
	void PackUVOverlayPreservingScale(Geometry::FDynamicMeshUVOverlay* UVOverlay, const FSectionDomainMapping& InSectionDomainMapping)
	{
		const int32 EffectiveRes = FMath::Min(InSectionDomainMapping.MinImageResolution, InSectionDomainMapping.MaxImageResolution);
		// Pack at the minimum atlas resolution. The final resolution is never lower, so gutters keep at least GutterTexelCount texels, up to StandardPack's cap.
		// Clamp to a minimum of 2: we need at least 2x2 pixels to have any chance of usefully packing.
		const int32 PackTargetRes = FMath::Max(2, EffectiveRes);

		UVOverlay->SplitBowties();
		Geometry::FDynamicMeshUVPacker Packer(UVOverlay);
		Packer.TextureResolution = PackTargetRes;
		Packer.GutterSize = FMath::Min(FMath::Max(1.0f, InSectionDomainMapping.GetGutterTexelCount()), Geometry::FUVPacker::GetMaxStandardPackGutterSize(PackTargetRes));
		Packer.bAllowFlips = false;
		Packer.bPreserveScale = true;
		if (!Packer.StandardPack())
		{
			// TODO: Islands that don't fit at the atlas resolution keep the overlapping box-projection layout.
			// Fall back to a layout that keeps them apart, and restore this to a warning?
			UE_LOGF(LogMegaMeshEditor, Log, "Failed to pack channel UV islands into a %dx%d atlas; channel textures may show overlapping islands.", PackTargetRes, PackTargetRes);
		}
	}

	/** @param bMergeIslands Whether to merge box projection islands into neighbors, up to an angle limit */
	void CreateUVLayout_SetTriangleUVsThroughDynamicMeshTools(FSectionDomainMapping& InSectionDomainMapping, FMeshData& InOutSectionMesh, const bool bMergeIslands, TArray<TArray<int32>>& OutIslandTriangles)
	{
		// Before packing UVs, compute from-scratch UV layouts if needed
		{
			// Search for triangles without valid assigned bases
			TArray<int32> ToUnwrapTIDs;
			for (int32 TriangleID : InOutSectionMesh.TriangleIndicesItr())
			{
				const int32 BaseIdx = InOutSectionMesh.GetBaseID(TriangleID);
				// Unwrap all
				ToUnwrapTIDs.Add(TriangleID);
			}

			// If we found any un-assigned triangles, create new UV layout
			if (!ToUnwrapTIDs.IsEmpty())
			{
				// For unassigned bases, use last base w/ a null base path. Create it if it's not already there.
				int32 UseBaseIndex = 0;

				CreateUVLayout_PerformThroughDynamicMesh(InOutSectionMesh, ToUnwrapTIDs,
														 [InSectionDomainMapping, bMergeIslands](Geometry::FDynamicMesh3& Mesh)
					{
						{
							// Create temp array of all triangle IDs, for use by UV layout methods below
							TArray<int32> AllMeshTIDs;
							AllMeshTIDs.Reserve(Mesh.TriangleCount());
							for (int32 MeshTID : Mesh.TriangleIndicesItr())
							{
								AllMeshTIDs.Add(MeshTID);
							}

							// Quick initial UV layout method, TODO: revisit algorithm choice and scale
							Geometry::FDynamicMeshUVEditor UVEditor(&Mesh, 0, true);
							Geometry::FDynamicMeshUVEditor::FBoxProjectionMergeSettings MergeSettings;
							if (bMergeIslands)
							{
								MergeSettings.MinIslandTriCount = 1000;
								MergeSettings.MaxMergeAngleDeg = 75.0;
							}
							UVEditor.SetTriangleUVsFromBoxProjection(AllMeshTIDs, [](const FVector3d& V) { return V; }, Geometry::FFrame3d(), FVector3d(100, 100, 100), MergeSettings);
							PackUVOverlayPreservingScale(Mesh.Attributes()->GetUVLayer(0), InSectionDomainMapping);
							UVEditor.ScaleUVAreaTo3DArea(AllMeshTIDs, true, .00001f);
						}
					},
					UseBaseIndex
				);

			}
		}

		TArray<TArray<int32>> IslandTriangles = { {} };
		IslandTriangles[0].Reserve(InOutSectionMesh.MaxTriangleID());
		for (int32 TriangleId : InOutSectionMesh.TriangleIndicesItr())
		{
			IslandTriangles[0].Add(TriangleId);
		}

		OutIslandTriangles = MoveTemp(IslandTriangles);
	}

	void CreateUVLayout_KeepSourceUVs(FSectionDomainMapping& InSectionDomainMapping, FMeshData& InOutSectionMesh, TArray<TArray<int32>>& OutIslandTriangles)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FChannelTextureRenderer::CreateUVLayout_KeepSourceUVs);

		// Copy first source UVs over to channel UVs
		const bool bHasSourceUVs = InOutSectionMesh.GetNumSourceUVChannels() > 0;
		if (bHasSourceUVs)
		{
			const int32 NumVertices = InOutSectionMesh.MaxVertexID();
			ParallelFor(NumVertices, [&InOutSectionMesh](int32 VertexID)
			{
				if (InOutSectionMesh.IsVertex(VertexID))
				{
					InOutSectionMesh.SetChannelUV(VertexID, InOutSectionMesh.GetVertexUV(VertexID, 0));
				}
			});
		}

		// Collect any 'orphan' triangles w/ no valid base or no UVs, so we can box-project them
		TArray<int32> ToUnwrapTIDs;
		int32 MaxAssignedBaseID = INDEX_NONE;
		for (int32 TriangleID : InOutSectionMesh.TriangleIndicesItr())
		{
			const int32 BaseID = InOutSectionMesh.GetBaseID(TriangleID);
			if (BaseID == INDEX_NONE || !bHasSourceUVs)
			{
				ToUnwrapTIDs.Add(TriangleID);
			}
			else
			{
				MaxAssignedBaseID = FMath::Max(MaxAssignedBaseID, BaseID);
			}
		}

		// Do the box projection if needed
		const bool bHasOrphanIsland = !ToUnwrapTIDs.IsEmpty();
		const int32 OrphanIslandBaseID = bHasOrphanIsland ? (MaxAssignedBaseID + 1) : INDEX_NONE;
		if (bHasOrphanIsland)
		{
			CreateUVLayout_PerformThroughDynamicMesh(InOutSectionMesh, ToUnwrapTIDs,
													 [&InSectionDomainMapping](Geometry::FDynamicMesh3& Mesh)
				{
					TArray<int32> AllMeshTIDs;
					AllMeshTIDs.Reserve(Mesh.TriangleCount());
					for (int32 MeshTID : Mesh.TriangleIndicesItr())
					{
						AllMeshTIDs.Add(MeshTID);
					}

					Geometry::FDynamicMeshUVEditor UVEditor(&Mesh, 0, true);
					UVEditor.SetTriangleUVsFromBoxProjection(AllMeshTIDs, [](const FVector3d& V) { return V; }, Geometry::FFrame3d(), FVector3d(100, 100, 100));
					PackUVOverlayPreservingScale(Mesh.Attributes()->GetUVLayer(0), InSectionDomainMapping);
					UVEditor.ScaleUVAreaTo3DArea(AllMeshTIDs, true, .00001f);
				},
				OrphanIslandBaseID
			);
		}

		// Bin all other triangles into islands, so we can set one BaseID per UV island as the downstream packer expects
		TBitArray<> KeptSourceBaseIDUsed(false, MaxAssignedBaseID + 1);
		for (int32 TriangleID : InOutSectionMesh.TriangleIndicesItr())
		{
			const int32 BaseID = InOutSectionMesh.GetBaseID(TriangleID);
			if (BaseID != OrphanIslandBaseID)
			{
				KeptSourceBaseIDUsed[BaseID] = true;
			}
		}

		FSizedDisjointSet UF;
		UF.Init(MaxAssignedBaseID + 1, [&KeptSourceBaseIDUsed](int32 i) { return KeptSourceBaseIDUsed[i]; });

		// Union non-orphan BaseIDs by tri connectivity
		TArray<int32> VertexFirstBaseID; // track the first base ID we see associated to each vertex
		VertexFirstBaseID.Init(INDEX_NONE, InOutSectionMesh.MaxVertexID());
		for (int32 TriangleID : InOutSectionMesh.TriangleIndicesItr())
		{
			const int32 BaseID = InOutSectionMesh.GetBaseID(TriangleID);
			if (BaseID == OrphanIslandBaseID)
			{
				continue;
			}
			const FIndex3i Tri = InOutSectionMesh.GetTriangle(TriangleID);
			for (int32 j = 0; j < 3; ++j)
			{
				int32& First = VertexFirstBaseID[Tri[j]];
				if (First == INDEX_NONE)
				{
					First = BaseID;
				}
				else
				{
					UF.Union(First, BaseID);
				}
			}
		}

		// Compact the unioned base IDs into islands
		TArray<int32> BaseIDToIslandID;
		const int32 NumKeptSourceIslands = UF.CompactedGroupIndexToGroupID(nullptr, &BaseIDToIslandID, 1);
		const int32 OrphanIslandID = NumKeptSourceIslands;
		const int32 NumIslands = NumKeptSourceIslands + (bHasOrphanIsland ? 1 : 0);

		TArray<TArray<int32>> IslandTriangles;
		IslandTriangles.SetNum(NumIslands);
		for (int32 TriangleID : InOutSectionMesh.TriangleIndicesItr())
		{
			const int32 BaseID = InOutSectionMesh.GetBaseID(TriangleID);
			const int32 IslandID = (BaseID == OrphanIslandBaseID) ? OrphanIslandID : BaseIDToIslandID[UF.Find(BaseID)];
			InOutSectionMesh.SetBaseID(TriangleID, IslandID);
			IslandTriangles[IslandID].Add(TriangleID);
		}

		OutIslandTriangles = MoveTemp(IslandTriangles);
	}

	void CreateUVLayout_SetTriangleUVsFromPlaneProjection(FMeshData& InOutSectionMesh, const FPlaneProjectionLayoutOptions& InOptions, TArray<TArray<int32>>& OutIslandTriangles)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FChannelTextureRenderer::CreateUVLayout_SetTriangleUVsFromPlaneProjection);

		if (InOutSectionMesh.TriangleCount() == 0 || InOutSectionMesh.VertexCount() == 0)
		{
			OutIslandTriangles = { {} };
			return;
		}
		const int32 MaxVertexID = InOutSectionMesh.MaxVertexID();

		// Choose the projection-plane normal
		FVector3d FrameNormal;
		if (InOptions.NormalSource == EPlaneProjectionNormalSource::AverageNormal)
		{
			FVector3d Accum = FVector3d::ZeroVector;
			for (int32 TID : InOutSectionMesh.TriangleIndicesItr())
			{
				FVector3d A, B, C;
				InOutSectionMesh.GetTriVertices(TID, A, B, C);
				// Sum 2*Area*Normal for area-weighted average
				Accum += FVector3d::CrossProduct(B - A, C - A);
			}
			FrameNormal = Accum.GetSafeNormal();
		}
		else
		{
			FrameNormal = FVector3d(InOptions.FixedNormal).GetSafeNormal();
		}
		if (FrameNormal.IsNearlyZero())
		{
			FrameNormal = FVector3d::ZAxisVector;
		}

		const FFrame3d ProjectionFrame(FVector3d::ZeroVector, FrameNormal);

		// UVs will be renormalized downstream; set this scale just to keep them in a sensible range / to match box projection
		constexpr double Scale = 1.0 / 100.0;

		// Plane projection is single-valued per position, so vertex UVs map 1:1 and no UV-split is needed.
		ParallelFor(MaxVertexID, [&InOutSectionMesh, &ProjectionFrame, Scale](int32 VertexID)
		{
			if (!InOutSectionMesh.IsVertex(VertexID))
			{
				return;
			}
			const FVector3d Pos = InOutSectionMesh.GetVertex(VertexID);
			const FVector2d UV = ProjectionFrame.ToPlaneUV(Pos, 2) * Scale;
			InOutSectionMesh.SetChannelUV(VertexID, FVector2f(UV));
		});

		// Assign all triangles Base ID 0, since they all land in the same UV island
		TArray<TArray<int32>> IslandTriangles = { {} };
		IslandTriangles[0].Reserve(InOutSectionMesh.TriangleCount());
		for (int32 TID : InOutSectionMesh.TriangleIndicesItr())
		{
			InOutSectionMesh.SetBaseID(TID, 0);
			IslandTriangles[0].Add(TID);
		}
		OutIslandTriangles = MoveTemp(IslandTriangles);
	}

	/**
	 * Sets channel UVs from ComputePatchBoxUVLayout, packed into [0,1].
	 * Adds a copy of a vertex, with its attributes, for each extra UV it gets at island seams.
	 */
	void CreateUVLayout_SetTriangleUVsFromPatchBoxProjection(const FSectionDomainMapping& InSectionDomainMapping, FMeshData& InOutSectionMesh)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_SetTriangleUVsFromPatchBoxProjection);

		if (InOutSectionMesh.TriangleCount() == 0)
		{
			return;
		}
		const double LayoutStartSeconds = FPlatformTime::Seconds();

		//
		// Step 1. Lay out the UV islands
		//
		// Triangle ID of each layout triangle
		TArray<int32> TriangleIDs;
		TriangleIDs.Reserve(InOutSectionMesh.TriangleCount());
		for (int32 TID : InOutSectionMesh.TriangleIndicesItr())
		{
			TriangleIDs.Add(TID);
		}
		const int32 NumTriangles = TriangleIDs.Num();
		FUVElementLayout Layout;
		FPatchBoxUVLayoutStats Stats;
		{
			const FMeshData& SectionMesh = InOutSectionMesh;
			TArray<FIndex3i> Triangles;
			Triangles.SetNumUninitialized(NumTriangles);
			ParallelFor(NumTriangles, [&SectionMesh, &TriangleIDs, &Triangles](int32 Idx)
			{
				Triangles[Idx] = SectionMesh.GetTriangle(TriangleIDs[Idx]);
			});
			TArray<FVector3d> Positions;
			Positions.SetNumUninitialized(SectionMesh.MaxVertexID());
			ParallelFor(Positions.Num(), [&SectionMesh, &Positions](int32 VID)
			{
				Positions[VID] = SectionMesh.IsVertex(VID) ? SectionMesh.GetVertex(VID) : FVector3d::ZeroVector;
			});
			FPatchBoxUVLayoutSettings Settings;
			// Match the texel size fallback in CreateUVLayout_EvaluateUVDomainDimensions
			Settings.TexelSize = InSectionDomainMapping.TexelSize3D > 0.0 ? InSectionDomainMapping.TexelSize3D : FChannelTextureRenderer::DefaultTexelSize;
			ComputePatchBoxUVLayout(Triangles, Positions, Settings, Layout, &Stats);
		}

		//
		// Step 2. Pack the islands at the section's average texel density
		//
		double LayoutArea = 0.0;
		for (const FIndex3i& Elements : Layout.TriangleElements)
		{
			const FVector2d A(Layout.ElementUVs[Elements.A]);
			LayoutArea += 0.5 * FMath::Abs(FVector2d::CrossProduct(FVector2d(Layout.ElementUVs[Elements.B]) - A, FVector2d(Layout.ElementUVs[Elements.C]) - A));
		}
		// Texels per layout unit, given the texture will be sized to the section's 3D area
		const double DensityScale = Stats.IdealSideTexels / FMath::Sqrt(LayoutArea);
		const double TexelsPerLayoutUnit = FMath::IsFinite(DensityScale) && DensityScale > 0.0 ? DensityScale : 1.0;
		const double GutterTexelCount = InSectionDomainMapping.GetGutterTexelCount();
		const double MaxSide = FMath::Max(1, InSectionDomainMapping.MaxImageResolution) / TexelsPerLayoutUnit;
		const FBoxPackResult Packing = PackUVIslandsByBounds(Layout, GutterTexelCount / TexelsPerLayoutUnit, MaxSide, /*bNestInEmptySpace*/ true, /*bTryMinAreaRotation*/ true);
		// Side of the packing in texels before any scaling down to MaxImageResolution
		const double PackedSideTexels = Packing.BoxScale > 0.0 ? Packing.DomainSize.X * TexelsPerLayoutUnit / Packing.BoxScale : 0.0;
		if (Packing.GapScale < 1.0)
		{
			UE_LOGF(LogMegaMeshEditor, Log, "Patch box projection: %d islands only fit a %d texel texture with a %.2f texel gap between them, below the %.2f texel gutter. Channel textures may bleed between islands.",
				Layout.NumIslands, InSectionDomainMapping.MaxImageResolution, GutterTexelCount * Packing.GapScale, GutterTexelCount);
		}

		//
		// Step 3. Make a copy of a vertex for each of its layout elements after the first
		//
		const int32 NumElements = Layout.ElementUVs.Num();
		TArray<int32> ElementVIDs;
		ElementVIDs.SetNumUninitialized(NumElements);
		TBitArray<> VertexHasElement(false, InOutSectionMesh.MaxVertexID());
		for (int32 Element = 0; Element < NumElements; ++Element)
		{
			const int32 VID = Layout.ElementVertices[Element];
			if (!VertexHasElement[VID])
			{
				VertexHasElement[VID] = true;
				ElementVIDs[Element] = VID;
			}
			else
			{
				ElementVIDs[Element] = InOutSectionMesh.AppendVertexCopy(VID);
			}
		}

		//
		// Step 4. Set the channel UVs
		//
		for (int32 Element = 0; Element < NumElements; ++Element)
		{
			InOutSectionMesh.SetChannelUV(ElementVIDs[Element], Layout.ElementUVs[Element]);
		}

		//
		// Step 5. Point each triangle at its elements' vertices
		//
		for (int32 Idx = 0; Idx < NumTriangles; ++Idx)
		{
			const FIndex3i& Elements = Layout.TriangleElements[Idx];
			const FIndex3i NewTriangle(ElementVIDs[Elements.A], ElementVIDs[Elements.B], ElementVIDs[Elements.C]);
			if (NewTriangle != InOutSectionMesh.GetTriangle(TriangleIDs[Idx]))
			{
				InOutSectionMesh.SetTriangle(TriangleIDs[Idx], NewTriangle);
			}
		}
		// Drop the array slack that appending seam vertices leaves
		InOutSectionMesh.Shrink();

		UE_LOGF(LogMegaMeshEditor, Log, "Patch box projection: %d triangles, %d islands, packed side %.0f vs ideal %.0f texels, %.1f%% of area stretched over 2x, %.2f s",
			NumTriangles, Layout.NumIslands, PackedSideTexels, Stats.IdealSideTexels, 100.0 * Stats.StretchedAreaFraction, FPlatformTime::Seconds() - LayoutStartSeconds);
	}

	void CreateUVLayout_Evaluate3DDomainDimensions(FSectionDomainMapping& OutSectionDomainMapping, const FMeshData& InSectionMesh)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_Evaluate3DDomainDimensions);

		// Measure the true 3d area of the mesh
		double Section_Area3D = 0;
		for (int32 TriangleId : InSectionMesh.TriangleIndicesItr())
		{
			Geometry::FIndex3i Triangle = InSectionMesh.GetTriangle(TriangleId);

			// Compute the triangle area and add up to the base's area
			FVector3d P0 = InSectionMesh.GetVertex(Triangle.A);
			FVector3d P1 = InSectionMesh.GetVertex(Triangle.B);
			FVector3d P2 = InSectionMesh.GetVertex(Triangle.C);
			double TriangleArea3D = 0.5 * FVector3d::CrossProduct((P1 - P0), (P2 - P0)).Length();
			Section_Area3D += TriangleArea3D;
		}

		// Project the 3d area corresponding to a fully filled uv domain
		// ignore the gutter area
		// And estimate the size of that "fully filled" 3d square
		double SectionSize = FMath::Sqrt(Section_Area3D);

		// From the required Texel size (in 3d unit) evaluate the ideal image resolution
		OutSectionDomainMapping.MinImageResolution = SectionSize / OutSectionDomainMapping.TexelSize3D; // Concrete image size per uv space unit [texel/uv]
		OutSectionDomainMapping.ImageResolution = OutSectionDomainMapping.MinImageResolution;

		OutSectionDomainMapping.Area3D = Section_Area3D;
		OutSectionDomainMapping.AreaUV = 1.0;
								
		OutSectionDomainMapping.Size3D = SectionSize;
		OutSectionDomainMapping.SizeUV = 1.0;
	}

	/** @return Channel texture resolution for a section whose unit UV square spans SectionSize in world space */
	int32 GetImageResolution(const FSectionDomainMapping& InSectionDomainMapping, double SectionSize)
	{
		const double NaturalImageResolution = SectionSize / InSectionDomainMapping.TexelSize3D;

		// Ensure the lower image resolution is at least 1 so that downstream texture allocation
		// receives a valid (>0) extent (e.g. a degenerate / sub-pixel mesh still gets a 1x1 texture).
		const int32 EffectiveMinImageResolution = FMath::Max(1, InSectionDomainMapping.MinImageResolution);

		// Clamp to [Min, Max] in floating-point space BEFORE the int32 cast so that +inf / values
		// exceeding INT32_MAX (e.g. from huge meshes or tiny TexelSize) cannot overflow into a
		// negative int32 and produce an invalid (negative-when-reinterpreted) RasterResolution.
		const double IdealImageResolution = FMath::Clamp(
			NaturalImageResolution,
			(double)EffectiveMinImageResolution,
			(double)InSectionDomainMapping.MaxImageResolution);

		// Note: Intentionally not rounded to a power of two here; rounding is done only for texture allocation
		return FMath::Min(InSectionDomainMapping.MaxImageResolution, FMath::CeilToInt32(IdealImageResolution));
	}

	// When bUVsAreNormalized is true the UVs are assumed to be in their final packed [0,1] space, so Section_AreaUV represents actual packing density and is used
	// to size the texture (keeping RasterResolution and TexcoordMetrics consistent so world-texel-size matches the target). When false the UVs are in whatever
	// arbitrary scale the UV layout method picked pre-pack, so only Section_Area3D is used (the downstream packer renormalises to [0,1]).
	void CreateUVLayout_EvaluateUVDomainDimensions(FSectionDomainMapping& InOutSectionDomainMapping, const FMeshData& InSectionMesh, bool bUVsAreNormalized)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_EvaluateUVDomainDimensions);

		// Validate TexelSize3D at entry: a non-positive value would cause division-by-zero / overflow
		// downstream when computing UVScaledImageResolution. Substitute the engine default.
		if (!(InOutSectionDomainMapping.TexelSize3D > 0.0))
		{
			UE_LOGF(LogMegaMeshEditor, Warning,
				"CreateUVLayout_EvaluateUVDomainDimensions: TexelSize3D must be > 0 (got %f). Falling back to %f.",
				InOutSectionDomainMapping.TexelSize3D,
				(double)FChannelTextureRenderer::DefaultTexelSize);
			InOutSectionDomainMapping.TexelSize3D = FChannelTextureRenderer::DefaultTexelSize;
		}

		// Measure the true 3d area of the mesh and the corresponding uv area
		double Section_Area3D = 0;
		double Section_AreaUV = 0;
		for (int32 TriangleId : InSectionMesh.TriangleIndicesItr())
		{
			Geometry::FIndex3i Triangle = InSectionMesh.GetTriangle(TriangleId);

			// Compute the triangle area and add up to the base's area
			FVector3d P0 = InSectionMesh.GetVertex(Triangle.A);
			FVector3d P1 = InSectionMesh.GetVertex(Triangle.B);
			FVector3d P2 = InSectionMesh.GetVertex(Triangle.C);
			double TriangleArea3D = 0.5 * FVector3d::CrossProduct((P1 - P0), (P2 - P0)).Length();
			Section_Area3D += TriangleArea3D;

			// Compute the UV triangle area and add up to the base's area
			FVector2f UV0 = InSectionMesh.GetChannelUV(Triangle.A);
			FVector2f UV1 = InSectionMesh.GetChannelUV(Triangle.B);
			FVector2f UV2 = InSectionMesh.GetChannelUV(Triangle.C);
			double TriangleAreaUV = 0.5 * FMath::Abs(FVector2f::CrossProduct((UV1 - UV0), (UV2 - UV0)));
			Section_AreaUV += TriangleAreaUV;
		}

		// SectionSize is the world-space side length of a unit UV square (also fed to TexcoordMetrics as Size3D).
		// Post-pack with valid AreaUV: sqrt(Area3D / AreaUV) accounts for actual packing density, so RasterResolution and TexcoordMetrics stay consistent.
		// Otherwise (pre-pack with arbitrary AreaUV, or degenerate AreaUV == 0): fall back to sqrt(Area3D), treating the section as if UVs filled [0,1]. The downstream packer renormalises in the pre-pack case; Size3D is not consumed there.
		const double SectionSize = (bUVsAreNormalized && Section_AreaUV > 0) ? FMath::Sqrt(Section_Area3D / Section_AreaUV) : FMath::Sqrt(Section_Area3D);

		const int32 ImageResolution = GetImageResolution(InOutSectionDomainMapping, SectionSize);

		InOutSectionDomainMapping.Size3D = SectionSize;
		InOutSectionDomainMapping.SizeUV = SectionSize;

		InOutSectionDomainMapping.Area3D = Section_Area3D;
		InOutSectionDomainMapping.AreaUV = Section_AreaUV;

		InOutSectionDomainMapping.ImageResolution = ImageResolution;
	}


	void CreateUVLayout_PackIslandsNormalizeUVDomain(FSectionDomainMapping& OutSectionDomainMapping,  FMeshData& InOutSectionMesh, const TArray<TArray<int32>>& InIslandTriangles)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_PackIslandsNormalizeUVDomain);

		// UVs are in whatever scale the UV layout method picked; the packer renormalises to [0,1] just after this. AreaUV is not yet meaningful for sizing.
		MegaMeshChannelCollectionLocals::CreateUVLayout_EvaluateUVDomainDimensions(OutSectionDomainMapping, InOutSectionMesh, /*bUVsAreNormalized*/ false);



		int32 NumVertices = InOutSectionMesh.MaxVertexID();

		// Each vertex belongs to one island which should match all the tringle's BaseID referencing it
		TArray<int32> VertexIslandIDs;
		VertexIslandIDs.Init(INDEX_NONE, NumVertices);


		// Starting from the island triangles
		TArray<FBox2f> IslandUVBoxes;
		IslandUVBoxes.SetNumZeroed(InIslandTriangles.Num());

		for (int32 IslandID = 0; IslandID < InIslandTriangles.Num(); ++IslandID)
		{
			const TArray<int32> Triangles = InIslandTriangles[IslandID];
			FBox2f IslandUVBox;
			IslandUVBox.Init();

			for (int32 tid : Triangles)
			{
				FIndex3i Triangle = InOutSectionMesh.GetTriangle(tid);

				int32 TriangleBaseID = InOutSectionMesh.GetBaseID(tid);
				check(TriangleBaseID == IslandID);

				for (int32 j = 0; j < 3; ++j)
				{
					int32& VIID = VertexIslandIDs[Triangle[j]];
					if (VIID != IslandID)
					{
						if (VIID == INDEX_NONE)
						{
							VIID = IslandID;
						}
						else
						{
							// This means the vertex is referenced by more than one island. and that is not a suported case with our mesh.
							// this should be resolved higher up in the algorithm
							// which will propably create artifacts
							ensure(VIID == IslandID); // TODO : Fix this case
						}
					}

					FVector2f UV = InOutSectionMesh.GetChannelUV(Triangle[j]);
					IslandUVBox += UV;
				}
			}

			IslandUVBoxes[IslandID] = IslandUVBox;
		}

		// then run the atlas algortihm
		// Find the new UV domain for the section
		float IslandMargin = OutSectionDomainMapping.GetGutterUV();
		TArray<FBox2f> FreeRects;
		TArray<FBox2f> SectionIslandUVDomains = MegaMeshChannelCollectionLocals::Packer::CreateAtlas(IslandUVBoxes, IslandMargin, FreeRects);

		// Reassign the UV at their final position in the island placed rect somewhere in the normalized uv domain
		ParallelFor(NumVertices, [&](int VertexId)
		{
			if (!InOutSectionMesh.IsVertex(VertexId))
			{
				return;
			}

			int32 IslandID = VertexIslandIDs[VertexId];

			if (IslandID == INDEX_NONE)
			{
				// This means that we got a vertex that wasn't a part of a triangle, e.g. if a modifier
				//  appended disconnected vertices. If we disallow/ensure against this, it should be done
				//  further upstream.
				return;
			}

			FVector2f UV = InOutSectionMesh.GetChannelUV(VertexId);

			const FBox2f& SrcBox = IslandUVBoxes[IslandID];
			const FBox2f& DstBox = SectionIslandUVDomains[IslandID];

			FVector2f NUV = (UV - SrcBox.Min) / SrcBox.GetSize();

			FVector2f AUV = NUV * DstBox.GetSize() + DstBox.Min;

			UV = AUV;

			InOutSectionMesh.SetChannelUV(VertexId, AUV);
		});
	}

	/**
	 * Use the Volume Encoded UV (VEUV) algorithm to compute and layout UVs for the section mesh.
	 * @return true on success, false on failure. On failure, InOutSectionMesh will be restored to the original input mesh.
	 */
	bool CreateUVLayout_SetTriangleUVsThroughVolumeEncoding(FSectionDomainMapping& InSectionDomainMapping, FMeshData& InOutSectionMesh, EChannelUVUnwrapQuality Quality,
			const FVolumetricUVLayoutSettings& Volumetric, const bool bAcceptOutputOnFailure, const float InvertedAreaTolerance, const float MaxOverlap,
			const FTransform& WorldTransform)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_SetTriangleUVsThroughVolumeEncoding);

		// Clear the mesh to rebuild w/ new UVs, keeping the old mesh to copy out attributes
		FMeshData OldMesh = MoveTemp(InOutSectionMesh);
		InOutSectionMesh.Clear();

		// Build a compact VEUV input mesh and a MeshVID->compact map so VEUV's FVertexSource indices
		// can be remapped back to OldMesh VIDs for attribute reads.
		const int32 MaxVID = OldMesh.MaxVertexID();
		TArray<int32> CompactToMeshVID;
		TArray<int32> MeshVIDToCompact;
		MeshVIDToCompact.Init(INDEX_NONE, MaxVID);

		VEUV::FMesh InputMesh;
		InputMesh.Vertices.Reserve(MaxVID);

		for (int32 VertexID : OldMesh.VertexIndicesItr())
		{
			MeshVIDToCompact[VertexID] = InputMesh.Vertices.Num();
			CompactToMeshVID.Add(VertexID);

			InputMesh.Vertices.Add(FVector3f(OldMesh.GetVertex(VertexID)));
		}

		InputMesh.Faces.Reserve(OldMesh.TriangleCount());
		for (int32 TriangleID : OldMesh.TriangleIndicesItr())
		{
			const FIndex3i Tri = OldMesh.GetTriangle(TriangleID);
			InputMesh.Faces.Add(FInt32Vector3(
				MeshVIDToCompact[Tri.A],
				MeshVIDToCompact[Tri.B],
				MeshVIDToCompact[Tri.C]));
		}

		FVEUVConfig Config = FVEUVConfig::Default;
		if (Quality == EChannelUVUnwrapQuality::Preview)
		{
			Config = FVEUVConfig::LowQuality();
		}

		Config.VoxelCount = Volumetric.VEUVVoxelCount;
		Config.Packing.AtlasPackWidth = FMath::Max(1, InSectionDomainMapping.ImageResolution);
		// Limit chart raster to 1024, for overlap detection
		Config.Charting.RasterizationWidth = FMath::RoundUpToPowerOfTwo(FMath::Clamp(InSectionDomainMapping.ImageResolution, 64, 1024));

		const double AreaInSquareMeters = InSectionDomainMapping.Area3D / 10000.0;
		Config.Sampling.TotalSamples = FMath::Max(1, FMath::RoundToInt(Volumetric.VEUVSamplesPerSquareMeter * AreaInSquareMeters));

		Config.DebugWorldTransform = WorldTransform;

		const VEUV::FResult Result = VEUV::FOptimizer::Compute(InputMesh, Config);

		auto GetSectionCenter = [&InputMesh, &WorldTransform]()
		{
			FBox3f InputBounds(ForceInit);
			for (const FVector3f& Vertex : InputMesh.Vertices)
			{
				InputBounds += Vertex;
			}
			return WorldTransform.TransformPosition(FVector(InputBounds.GetCenter()));
		};

		auto IsResultAcceptable = [InvertedAreaToleranceFrac = InvertedAreaTolerance, MaxOverlap,
			&InSectionDomainMapping, &GetSectionCenter](const VEUV::FResult& InResult) -> bool
		{
			// Treat any chart-level failure flag other than Inverted as failure
			if (EnumHasAnyFlags(InResult.Status, ~VEUV::EChartStatus::Inverted))
			{
				const FVector SectionCenter = GetSectionCenter();
				UE_LOGF(LogMegaMeshEditor, Warning,
					"VEUV result rejected for the section centered at (%.0f, %.0f, %.0f): chart-level failure flags%s%s%s (FailedChartCount=%d)",
					SectionCenter.X, SectionCenter.Y, SectionCenter.Z,
					EnumHasAnyFlags(InResult.Status, VEUV::EChartStatus::Empty) ? " Empty" : "",
					EnumHasAnyFlags(InResult.Status, VEUV::EChartStatus::NonFinite) ? " NonFinite" : "",
					EnumHasAnyFlags(InResult.Status, VEUV::EChartStatus::PackingFailed) ? " PackingFailed" : "",
					InResult.Stats.FailedChartCount);
				return false;
			}

			// Output faces missing UVs
			if (InResult.Stats.UnassignedFaceCount > 0)
			{
				const FVector SectionCenter = GetSectionCenter();
				UE_LOGF(LogMegaMeshEditor, Warning,
					"VEUV result rejected for the section centered at (%.0f, %.0f, %.0f): %d of %d output faces have no chart assignment",
					SectionCenter.X, SectionCenter.Y, SectionCenter.Z, InResult.Stats.UnassignedFaceCount, InResult.Stats.OutputFaces);
				return false;
			}

			// Accept a small fraction of inverted triangles; only fail for larger folds
			if (InResult.Stats.InvertedUVArea > InResult.Stats.TotalUVArea * InvertedAreaToleranceFrac)
			{
				const double InvertedAreaPct = InResult.Stats.TotalUVArea > 0.0f ? 100.0 * InResult.Stats.InvertedUVArea / InResult.Stats.TotalUVArea : 0.0;
				const FVector SectionCenter = GetSectionCenter();
				UE_LOGF(LogMegaMeshEditor, Warning,
					"VEUV result rejected for the section centered at (%.0f, %.0f, %.0f): %.3f%% of UV area inverted (threshold %.3f%%)",
					SectionCenter.X, SectionCenter.Y, SectionCenter.Z, InvertedAreaPct, 100.0 * InvertedAreaToleranceFrac);
				return false;
			}

			if (MaxOverlap >= 0.0f)
			{
				// Sample overlap on channel texel centers. Texture size matches CreateUVLayout_EvaluateUVDomainDimensions.
				double AreaUV = 0.0;
				for (const FIntVector3& Face : InResult.OutputMesh.Faces)
				{
					const FVector2d UV0(InResult.VertexUVs[Face.X]);
					AreaUV += 0.5 * FMath::Abs(FVector2d::CrossProduct(FVector2d(InResult.VertexUVs[Face.Y]) - UV0, FVector2d(InResult.VertexUVs[Face.Z]) - UV0));
				}
				const double SectionSize = AreaUV > 0.0 ? FMath::Sqrt(InSectionDomainMapping.Area3D / AreaUV) : FMath::Sqrt(InSectionDomainMapping.Area3D);
				const int32 Resolution = GetImageResolution(InSectionDomainMapping, SectionSize);
				const double Overlap = ComputeUVOverlapFraction(InResult.OutputMesh.Faces, InResult.VertexUVs, Resolution);
				if (Overlap > MaxOverlap)
				{
					const FVector SectionCenter = GetSectionCenter();
					UE_LOGF(LogMegaMeshEditor, Warning,
						"VEUV result rejected for the section centered at (%.0f, %.0f, %.0f): %.3f%% of covered texels covered more than once (threshold %.3f%%)",
						SectionCenter.X, SectionCenter.Y, SectionCenter.Z, 100.0 * Overlap, 100.0 * MaxOverlap);
					return false;
				}
			}

			return true;
		};

		if (!IsResultAcceptable(Result) && !bAcceptOutputOnFailure)
		{
			InOutSectionMesh = MoveTemp(OldMesh);
			return false;
		}

		// Init matching attribs
		const int32 NumSourceChannels = OldMesh.GetNumSourceUVChannels();
		InOutSectionMesh.SetNumSourceUVChannels(NumSourceChannels);
		const TArray<FName> WeightLayerNames = OldMesh.GetWeightLayerNames();
		for (const FName& WeightName : WeightLayerNames)
		{
			InOutSectionMesh.InitializeWeightLayer(WeightName);
		}

		auto BlendFromSources =
			[&OldMesh, &InOutSectionMesh, &CompactToMeshVID, NumSourceChannels, &WeightLayerNames]
			(const VEUV::FVertexSource& Src, int32 NewVID)
		{
			// Blend / re-normalize normals
			FVector3f Normal = FVector3f::ZeroVector;
			for (int32 J = 0; J < 3; ++J)
			{
				if (Src.Vertices[J] != INDEX_NONE)
				{
					Normal += OldMesh.GetVertexNormal(CompactToMeshVID[Src.Vertices[J]]) * Src.Weights[J];
				}
			}
			Normal.Normalize();
			InOutSectionMesh.SetVertexNormal(NewVID, Normal);

			// Blend UVs
			for (int32 ChannelIdx = 0; ChannelIdx < NumSourceChannels; ++ChannelIdx)
			{
				FVector2f UV = FVector2f::ZeroVector;
				for (int32 J = 0; J < 3; ++J)
				{
					if (Src.Vertices[J] != INDEX_NONE)
					{
						UV += OldMesh.GetVertexUV(CompactToMeshVID[Src.Vertices[J]], ChannelIdx) * Src.Weights[J];
					}
				}
				InOutSectionMesh.SetVertexUV(NewVID, UV, ChannelIdx);
			}

			// Blend weight layers
			for (const FName& WeightName : WeightLayerNames)
			{
				float Value = 0.0f;
				for (int32 J = 0; J < 3; ++J)
				{
					if (Src.Vertices[J] != INDEX_NONE)
					{
						Value += OldMesh.GetWeightLayerValue(WeightName, CompactToMeshVID[Src.Vertices[J]]) * Src.Weights[J];
					}
				}
				InOutSectionMesh.SetWeightLayerValue(WeightName, NewVID, Value);
			}
		};

		const int32 OutputVertexCount = Result.OutputMesh.Vertices.Num();
		TArray<int32> OutputToNewMeshVID;
		OutputToNewMeshVID.SetNumUninitialized(OutputVertexCount);

		// VEUV works in single precision, so blend positions from the double source vertices. A vertex copied from the input keeps its exact position.
		auto BlendSourcePosition = [&OldMesh, &CompactToMeshVID](const VEUV::FVertexSource& Src) -> FVector3d
		{
			FVector3d Position = FVector3d::ZeroVector;
			double WeightSum = 0.0;
			for (int32 J = 0; J < 3; ++J)
			{
				if (Src.Vertices[J] != INDEX_NONE)
				{
					Position += OldMesh.GetVertex(CompactToMeshVID[Src.Vertices[J]]) * (double)Src.Weights[J];
					WeightSum += (double)Src.Weights[J];
				}
			}
			return Position / WeightSum;
		};

		for (int32 I = 0; I < OutputVertexCount; ++I)
		{
			const int32 NewVID = InOutSectionMesh.AppendVertex(BlendSourcePosition(Result.VertexSources[I]));
			OutputToNewMeshVID[I] = NewVID;

			InOutSectionMesh.SetChannelUV(NewVID, Result.VertexUVs[I]);
			BlendFromSources(Result.VertexSources[I], NewVID);
		}

		// Append triangles; use VEUV's per-face chart indices as the BaseID
		// (Note this will pass-through INDEX_NONE for unassigned faces)
		for (int32 FaceIdx = 0; FaceIdx < Result.OutputMesh.Faces.Num(); ++FaceIdx)
		{
			const FInt32Vector3& Face = Result.OutputMesh.Faces[FaceIdx];
			const int32 NewTID = InOutSectionMesh.AppendTriangle(FIndex3i(
				OutputToNewMeshVID[Face.X],
				OutputToNewMeshVID[Face.Y],
				OutputToNewMeshVID[Face.Z]));

			InOutSectionMesh.SetBaseID(NewTID, Result.FaceChartIndices[FaceIdx]);
		}

		return true;
	}

	bool BakeJOULEField(const JOULE::FJOULEField& InField, FMaterialCacheFieldBakedData& OutData)
	{
		TArray<FMaterialCacheFieldSource::FLeaf> Leaves;
		Leaves.Reserve(InField.Leaves.Num());

		for (const JOULE::FJOULEFieldLeaf& Leaf : InField.Leaves)
		{
			FMaterialCacheFieldSource::FLeaf& Out = Leaves.AddDefaulted_GetRef();
			Out.Depth = Leaf.Depth;
			
			FMemory::Memcpy(Out.Cell, Leaf.Cell, sizeof(Out.Cell));
			FMemory::Memcpy(Out.Corners, Leaf.Corners, sizeof(Out.Corners));
			
			Out.Moments.Area = Leaf.Moments.Area;
			FMemory::Memcpy(Out.Moments.Sum, Leaf.Moments.Sum, sizeof(Out.Moments.Sum));
			FMemory::Memcpy(Out.Moments.Scatter, Leaf.Moments.Scatter, sizeof(Out.Moments.Scatter));
			Out.Moments.EdgeLength = Leaf.Moments.EdgeLength;
			FMemory::Memcpy(Out.Moments.EdgeSum, Leaf.Moments.EdgeSum, sizeof(Out.Moments.EdgeSum));
			FMemory::Memcpy(Out.Moments.EdgeScatter, Leaf.Moments.EdgeScatter, sizeof(Out.Moments.EdgeScatter));
		}

		FMaterialCacheFieldSource Source;
		Source.PMin         = InField.PMin;
		Source.Scale        = InField.Scale;
		Source.Res          = InField.Res;
		Source.Leaves       = Leaves;
		Source.CornerValues = InField.CornerUVs;

		return BuildMaterialCacheFieldData(Source, FMaterialCacheFieldBakeSettings(), OutData);
	}

	bool IsJOULEResultAcceptable(const JOULE::FJOULEResult& InResult, const double InvertedAreaToleranceFrac)
	{
		const int32 VertexCount = InResult.Transfer.Positions.Num();
		const int32 FaceCount = InResult.Transfer.Indices.Num() / 3;

		// Malformed transfer?
		if (VertexCount == 0 || FaceCount == 0 || InResult.Transfer.Indices.Num() % 3 != 0
			|| InResult.Transfer.VertexUVs.Num() != VertexCount
			|| InResult.Transfer.VertexSources.Num() != VertexCount
			|| InResult.Transfer.FaceChartIndices.Num() != FaceCount)
		{
			UE_LOGF(LogMegaMeshEditor, Warning,
				"JOULE result rejected: malformed transfer output (%d positions, %d indices, %d UVs, %d sources, %d face charts)",
				VertexCount, InResult.Transfer.Indices.Num(), InResult.Transfer.VertexUVs.Num(), InResult.Transfer.VertexSources.Num(), InResult.Transfer.FaceChartIndices.Num());
			return false;
		}

		for (const int32 Index : InResult.Transfer.Indices)
		{
			if (Index < 0 || Index >= VertexCount)
			{
				UE_LOGF(LogMegaMeshEditor, Warning, "JOULE result rejected: index %d out of range for %d output vertices", Index, VertexCount);
				return false;
			}
		}

		for (const FVector2f& UV : InResult.Transfer.VertexUVs)
		{
			if (!FMath::IsFinite(UV.X) || !FMath::IsFinite(UV.Y))
			{
				UE_LOGF(LogMegaMeshEditor, Warning, "JOULE result rejected: output UVs are not all finite");
				return false;
			}
		}

		// Weigh each face by its surface area, so a chart the packer scales up does not dominate
		double PositiveArea = 0.0;
		double NegativeArea = 0.0;
		for (int32 FaceIdx = 0; FaceIdx < FaceCount; ++FaceIdx)
		{
			const int32 IndexA = InResult.Transfer.Indices[3 * FaceIdx];
			const int32 IndexB = InResult.Transfer.Indices[3 * FaceIdx + 1];
			const int32 IndexC = InResult.Transfer.Indices[3 * FaceIdx + 2];
			const FVector2f& A = InResult.Transfer.VertexUVs[IndexA];
			const FVector2f& B = InResult.Transfer.VertexUVs[IndexB];
			const FVector2f& C = InResult.Transfer.VertexUVs[IndexC];

			const double SignedArea = 0.5 * (((double)B.X - (double)A.X) * ((double)C.Y - (double)A.Y)
				- ((double)C.X - (double)A.X) * ((double)B.Y - (double)A.Y));

			const FVector3d& PA = InResult.Transfer.Positions[IndexA];
			const double RestArea = 0.5 * FVector3d::CrossProduct(InResult.Transfer.Positions[IndexB] - PA, InResult.Transfer.Positions[IndexC] - PA).Size();

			if (SignedArea >= 0.0)
			{
				PositiveArea += RestArea;
			}
			else
			{
				NegativeArea += RestArea;
			}
		}

		const double TotalArea = PositiveArea + NegativeArea;
		const double InvertedArea = FMath::Min(PositiveArea, NegativeArea);

		// Too much folded?
		if (InvertedArea > TotalArea * InvertedAreaToleranceFrac)
		{
			const double InvertedAreaPct = TotalArea > 0.0 ? 100.0 * InvertedArea / TotalArea : 0.0;
			UE_LOGF(LogMegaMeshEditor, Warning,
				"JOULE result rejected: %.3f%% of surface area inverted in uv (threshold %.3f%%, pre-transfer injective=%d, post-transfer injective=%d)",
				InvertedAreaPct, 100.0 * InvertedAreaToleranceFrac,
				InResult.Validation.bPreInjective ? 1 : 0, InResult.Validation.bPostInjective ? 1 : 0);
			return false;
		}

		return true;
	}

	void BlendJOULEVertexSources(
		const FMeshData& OldMesh,
		TConstArrayView<int32> CompactToMeshVID,
		TConstArrayView<FName> WeightLayerNames,
		const JOULE::FVertexSource& Src,
		const int32 NewVID,
		FMeshData& InOutSectionMesh)
	{
		// Blend normals
		FVector3f Normal = FVector3f::ZeroVector;
		for (int32 j = 0; j < 3; ++j)
		{
			if (Src.Vertices[j] != INDEX_NONE)
			{
				Normal += OldMesh.GetVertexNormal(CompactToMeshVID[Src.Vertices[j]]) * Src.Weights[j];
			}
		}
		Normal.Normalize();
		InOutSectionMesh.SetVertexNormal(NewVID, Normal);

		// Blend UVs
		for (int32 ChannelIdx = 0; ChannelIdx < OldMesh.GetNumSourceUVChannels(); ++ChannelIdx)
		{
			FVector2f UV = FVector2f::ZeroVector;
			for (int32 j = 0; j < 3; ++j)
			{
				if (Src.Vertices[j] != INDEX_NONE)
				{
					UV += OldMesh.GetVertexUV(CompactToMeshVID[Src.Vertices[j]], ChannelIdx) * Src.Weights[j];
				}
			}
			InOutSectionMesh.SetVertexUV(NewVID, UV, ChannelIdx);
		}

		// Blend weight layers
		for (const FName& WeightName : WeightLayerNames)
		{
			float Value = 0.0f;
			for (int32 j = 0; j < 3; ++j)
			{
				if (Src.Vertices[j] != INDEX_NONE)
				{
					Value += OldMesh.GetWeightLayerValue(WeightName, CompactToMeshVID[Src.Vertices[j]]) * Src.Weights[j];
				}
			}
			InOutSectionMesh.SetWeightLayerValue(WeightName, NewVID, Value);
		}
	}

	bool CreateUVLayout_SetTriangleUVsThroughJOULE(
		FMeshData& InOutSectionMesh,
		EChannelUVUnwrapQuality Quality,
		const FVolumetricUVLayoutSettings& Volumetric,
		const bool bAcceptOutputOnFailure,
		TOptional<JOULE::FJOULEField>* OutField)
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::CreateUVLayout_SetTriangleUVsThroughJOULE);

		constexpr double FullInvertedAreaToleranceFrac = 0.01;
		constexpr double PreviewInvertedAreaToleranceFrac = 0.1;

		// Clear the mesh to rebuild w/ new UVs, keeping the old mesh to copy out attributes
		FMeshData OldMesh = MoveTemp(InOutSectionMesh);
		InOutSectionMesh.Clear();

		// Compact input mesh, remapped back to OldMesh VIDs for attribute reads
		const int32 MaxVID = OldMesh.MaxVertexID();
		TArray<int32> CompactToMeshVID;
		TArray<int32> MeshVIDToCompact;
		MeshVIDToCompact.Init(INDEX_NONE, MaxVID);

		JOULE::FJOULEMesh InputMesh;
		InputMesh.Vertices.Reserve(MaxVID);

		for (int32 VertexID : OldMesh.VertexIndicesItr())
		{
			MeshVIDToCompact[VertexID] = InputMesh.Vertices.Num();
			CompactToMeshVID.Add(VertexID);
			InputMesh.Vertices.Add(OldMesh.GetVertex(VertexID));
		}

		InputMesh.Indices.Reserve(OldMesh.TriangleCount() * 3);
		for (int32 TriangleID : OldMesh.TriangleIndicesItr())
		{
			const FIndex3i Tri = OldMesh.GetTriangle(TriangleID);
			InputMesh.Indices.Add(MeshVIDToCompact[Tri.A]);
			InputMesh.Indices.Add(MeshVIDToCompact[Tri.B]);
			InputMesh.Indices.Add(MeshVIDToCompact[Tri.C]);
		}

		// Nothing to build?
		if (InputMesh.Vertices.IsEmpty() || InputMesh.Indices.IsEmpty())
		{
			InOutSectionMesh = MoveTemp(OldMesh);
			return false;
		}

		// Log input bounds, to tell field frame bugs from coverage bugs
		{
			FBox InputBounds(ForceInit);
			for (const FVector3d& Vertex : InputMesh.Vertices)
			{
				InputBounds += Vertex;
			}

			UE_LOGF(LogMegaMeshEditor, Display,
				"JOULE input mesh: %d verts, %d tris, bounds min %ls max %ls size %ls",
				InputMesh.Vertices.Num(), InputMesh.Indices.Num() / 3,
				*InputBounds.Min.ToString(), *InputBounds.Max.ToString(), *InputBounds.GetSize().ToString());
		}

		// Inherit the global configuration
		FJOULEConfig Config = FJOULEConfig::Default;

		// Cut override?
		if (Volumetric.JOULEMaxCuts != INDEX_NONE)
		{
			Config.Run.MaxCuts = Volumetric.JOULEMaxCuts;
		}

		// Hoist override?
		if (!Volumetric.bJOULEHoist)
		{
			Config.Hoist.bEnabled = false;
		}

		// Holes cut out to the boundary, or kept and scaffold-filled
		Config.Partition.bSeamHolesToBoundary = Volumetric.bJOULECutHolesToBoundary;

		// Interactive quality
		if (Quality == EChannelUVUnwrapQuality::Preview)
		{
			Config = Config.Preview();
		}

		// One viz capture per unit
		TSharedPtr<JOULE::FVizSink> Viz;
		if (Config.Run.bRecordViz)
		{
			// Debug visualization capture only runs during editor UV baking, never inside a closed transaction.
			AutoRTFM::UnreachableIfClosed();
			Viz = JOULE::RecordRun(FString::Printf(TEXT("MeshPartition %d tris res=%d cuts=%d"), InputMesh.Indices.Num() / 3, Config.Run.Res, Config.Run.MaxCuts), InputMesh);
		}

		// Failed?
		JOULE::FJOULEOutcome Outcome = JOULE::JOULEOptimize(InputMesh, Config, Viz.Get());
		if (Outcome.Status != JOULE::EOptimizeStatus::Ok)
		{
			UE_LOGF(LogMegaMeshEditor, Warning, "JOULE optimize failed: %ls", *Outcome.Error);
			InOutSectionMesh = MoveTemp(OldMesh);
			return false;
		}

		JOULE::FJOULEResult Result = MoveTemp(Outcome.Result);

		// Rejected?
		const double InvertedAreaToleranceFrac = (Quality == EChannelUVUnwrapQuality::Preview) ? PreviewInvertedAreaToleranceFrac : FullInvertedAreaToleranceFrac;
		if (!IsJOULEResultAcceptable(Result, InvertedAreaToleranceFrac) && !bAcceptOutputOnFailure)
		{
			InOutSectionMesh = MoveTemp(OldMesh);
			return false;
		}

		// Init matching attribs
		InOutSectionMesh.SetNumSourceUVChannels(OldMesh.GetNumSourceUVChannels());
		const TArray<FName> WeightLayerNames = OldMesh.GetWeightLayerNames();
		for (const FName& WeightName : WeightLayerNames)
		{
			InOutSectionMesh.InitializeWeightLayer(WeightName);
		}

		// Append vertices
		const int32 OutputVertexCount = Result.Transfer.Positions.Num();
		TArray<int32> OutputToNewMeshVID;
		OutputToNewMeshVID.SetNumUninitialized(OutputVertexCount);

		for (int32 i = 0; i < OutputVertexCount; ++i)
		{
			const int32 NewVID = InOutSectionMesh.AppendVertex(Result.Transfer.Positions[i]);
			OutputToNewMeshVID[i] = NewVID;

			InOutSectionMesh.SetChannelUV(NewVID, Result.Transfer.VertexUVs[i]);
			BlendJOULEVertexSources(OldMesh, CompactToMeshVID, WeightLayerNames, Result.Transfer.VertexSources[i], NewVID, InOutSectionMesh);
		}

		// Append triangles
		const int32 OutputFaceCount = Result.Transfer.Indices.Num() / 3;
		for (int32 FaceIdx = 0; FaceIdx < OutputFaceCount; ++FaceIdx)
		{
			const int32 NewTID = InOutSectionMesh.AppendTriangle(FIndex3i(
				OutputToNewMeshVID[Result.Transfer.Indices[3 * FaceIdx]],
				OutputToNewMeshVID[Result.Transfer.Indices[3 * FaceIdx + 1]],
				OutputToNewMeshVID[Result.Transfer.Indices[3 * FaceIdx + 2]]));

			InOutSectionMesh.SetBaseID(NewTID, Result.Transfer.FaceChartIndices[FaceIdx]);
		}

		// Hand the field back un-baked, the caller still transforms the layout and the bake quantizes
		if (OutField && !Result.Field.Leaves.IsEmpty())
		{
			*OutField = MoveTemp(Result.Field);
		}

		return true;
	}

	// Collect the outline edges
	TArray<FInt32Vector3> CollectOutlineEdges(TConstArrayView<int32> InIndices)
	{
		TArray<FInt32Vector3> OutlineEdges;

		int32 NumTriangles = InIndices.Num() / 3;
		TArray<FInt32Vector4> AllEdges; // Container of the 3 edges per triangle of ALL the triangles of the mesh
		AllEdges.SetNumUninitialized(3 * NumTriangles);

		// Collect ALL the edges
		ParallelFor(NumTriangles, [&AllEdges, InIndices](int TriangleId)
			{
				int32 ElementOffset = TriangleId * 3;
				int32 A = InIndices[ElementOffset + 0];
				int32 B = InIndices[ElementOffset + 1];
				int32 C = InIndices[ElementOffset + 2];

				// Use the (triangleid + 1) to identify the triangle and the sign indicate the edge direction
				int32 TID = TriangleId + 1;

				AllEdges[ElementOffset + 0] = (A < B ? FIntVector4(A, B, TID, 0) : FIntVector4(B, A, -TID, 0));
				AllEdges[ElementOffset + 1] = (B < C ? FIntVector4(B, C, TID, 0) : FIntVector4(C, B, -TID, 0));
				AllEdges[ElementOffset + 2] = (C < A ? FIntVector4(C, A, TID, 0) : FIntVector4(A, C, -TID, 0));
			});

		// Sort the edges so the same edges are bundled sequentially
		AllEdges.Sort([](const FInt32Vector4& A, const FInt32Vector4& B)
			{
				if (A.X != B.X) // Sort by X first
				{
					return A.X < B.X;
				}
				else if (A.Y != B.Y) // Sort by Y second if X are the same
				{
					return A.Y < B.Y;
				}
				else // Sort by abs(Z) if XY are the same these are the same edges belonging to different triangles
				{
					return FMath::Abs(A.Z) < FMath::Abs(B.Z);
				}
			});

		// Extract the outline edges which are the the edges with no matching pair
		FInt32Vector4* CurrentEdge = nullptr;
		for (int32 eid = 0; eid < AllEdges.Num(); ++eid)
		{
			FIntVector4* ThisEdge = AllEdges.GetData() + eid;

			if (!CurrentEdge) // No current at this point so this new edge the current one
			{
				CurrentEdge = ThisEdge;
			}
			else if ((CurrentEdge->X == ThisEdge->X) && (CurrentEdge->Y == ThisEdge->Y))
			{
				// This edge is the matching pair of current edge
				CurrentEdge->W = ThisEdge->Z;
				CurrentEdge = nullptr;
			}
			else
			{
				// Current edge is different from this edge, which means it is an isolated outline edge
				OutlineEdges.Add({ CurrentEdge->X, CurrentEdge->Y, CurrentEdge->Z });

				// And this edge is the new current
				CurrentEdge = ThisEdge;
			}
		}
		if (CurrentEdge)
		{
			OutlineEdges.Add({ CurrentEdge->X, CurrentEdge->Y, CurrentEdge->Z });
		}

		return OutlineEdges;
	}
} //Namespace MegaMeshChannelCollectionLocals

double ComputeUVOverlapFraction(TConstArrayView<FIntVector3> Triangles, TConstArrayView<FVector2f> UVs, int32 InResolution)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::ComputeUVOverlapFraction);

	const int32 Resolution = FMath::Max(1, InResolution);
	// Triangles covering each texel center, capped at 2
	TArray<uint8> TexelCoverCounts;
	TexelCoverCounts.SetNumZeroed(Resolution * Resolution);
	int64 NumCovered = 0;
	int64 NumOverlapping = 0;

	for (const FIntVector3& Triangle : Triangles)
	{
		FVector2d Corners[3] = {
			FVector2d(UVs[Triangle.X]) * Resolution,
			FVector2d(UVs[Triangle.Y]) * Resolution,
			FVector2d(UVs[Triangle.Z]) * Resolution };
		const double Area = FVector2d::CrossProduct(Corners[1] - Corners[0], Corners[2] - Corners[0]);
		if (FMath::Abs(Area) < UE_DOUBLE_SMALL_NUMBER)
		{
			continue;
		}
		// Wind counter-clockwise
		if (Area < 0.0)
		{
			Swap(Corners[1], Corners[2]);
		}

		// Consistent 2D point-in-triangle test, assigns a point on a shared edge / vertex to one triangle only
		auto IsInside = [&Corners](const FVector2d& Point)
		{
			for (int32 EdgeIdx = 0; EdgeIdx < 3; ++EdgeIdx)
			{
				const FVector2d& Start = Corners[EdgeIdx];
				const FVector2d& End = Corners[(EdgeIdx + 1) % 3];
				const FVector2d Edge = End - Start;
				// For consistency, compute edge test on lexicographically-ordered edge (and then negate if we swapped to get that order)
				const bool bStartFirst = Start.X < End.X || (Start.X == End.X && Start.Y < End.Y);
				const double Side = bStartFirst ? FVector2d::CrossProduct(Edge, Point - Start) : -FVector2d::CrossProduct(Start - End, Point - End);
				// If exactly on the edge, assume multiple tris are on the point and use a tie-break rule -- the neighbor whose edge points down, or right if horizontal, claims the point
				const bool bTakesTies = Edge.Y < 0.0 || (Edge.Y == 0.0 && Edge.X > 0.0);
				if (Side < 0.0 || (Side == 0.0 && !bTakesTies))
				{
					return false;
				}
			}
			return true;
		};

		// Range of texels whose centers fall in the triangle's bounding box
		const int32 MinX = FMath::Max(FMath::CeilToInt32(FMath::Min3(Corners[0].X, Corners[1].X, Corners[2].X) - 0.5), 0);
		const int32 MaxX = FMath::Min(FMath::FloorToInt32(FMath::Max3(Corners[0].X, Corners[1].X, Corners[2].X) - 0.5), Resolution - 1);
		const int32 MinY = FMath::Max(FMath::CeilToInt32(FMath::Min3(Corners[0].Y, Corners[1].Y, Corners[2].Y) - 0.5), 0);
		const int32 MaxY = FMath::Min(FMath::FloorToInt32(FMath::Max3(Corners[0].Y, Corners[1].Y, Corners[2].Y) - 0.5), Resolution - 1);
		for (int32 Y = MinY; Y <= MaxY; ++Y)
		{
			// Scan only where this row crosses the triangle, plus a texel of slack for rounding
			const double CenterY = Y + 0.5;
			double SpanMin = MinX - 1.0;
			double SpanMax = MaxX + 1.0;
			for (int32 EdgeIdx = 0; EdgeIdx < 3; ++EdgeIdx)
			{
				const FVector2d& Start = Corners[EdgeIdx];
				const FVector2d Edge = Corners[(EdgeIdx + 1) % 3] - Start;
				if (Edge.Y == 0.0)
				{
					continue;
				}
				// Upward edges bound the span on the right, downward edges on the left
				const double CrossingX = Start.X + Edge.X * (CenterY - Start.Y) / Edge.Y;
				if (Edge.Y > 0.0)
				{
					SpanMax = FMath::Min(SpanMax, CrossingX);
				}
				else
				{
					SpanMin = FMath::Max(SpanMin, CrossingX);
				}
			}
			const int32 RowMinX = FMath::Max(MinX, FMath::CeilToInt32(FMath::Clamp(SpanMin, MinX - 1.0, MaxX + 1.0) - 0.5) - 1);
			const int32 RowMaxX = FMath::Min(MaxX, FMath::FloorToInt32(FMath::Clamp(SpanMax, MinX - 1.0, MaxX + 1.0) - 0.5) + 1);
			for (int32 X = RowMinX; X <= RowMaxX; ++X)
			{
				if (!IsInside(FVector2d(X + 0.5, CenterY)))
				{
					continue;
				}

				uint8& CoverCount = TexelCoverCounts[Y * Resolution + X];
				if (CoverCount == 0)
				{
					++NumCovered;
				}
				else if (CoverCount == 1)
				{
					++NumOverlapping;
				}
				CoverCount = FMath::Min<uint8>(CoverCount + 1, 2);
			}
		}
	}

	return NumCovered > 0 ? (double)NumOverlapping / (double)NumCovered : 0.0;
}

void FChannelTextureRenderer::CreateSectionUVLayout(
	FMeshData& InOutSectionMesh,
	const FChannelCollectionUVLayoutOptions& GenerationOptions,
	const FTransform& OptionalWorldTransform,
	TSharedPtr<const FMaterialCacheFieldBakedData>* OutMaterialCacheField,
	const bool bJointSolveActual)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(MeshPartition::FChannelTextureRenderer::CreateSectionUVLayout);
	LLM_SCOPE_BYTAG(MeshPartition_UVLayout);

	
	FSectionDomainMapping DomainMapping{
		.TexelSize3D = GenerationOptions.TexelSize,
		.MaxImageResolution = GenerationOptions.MaxTextureResolution,
		.GutterTexelCount = GenerationOptions.GutterTexelCount
	};
	MegaMeshChannelCollectionLocals::CreateUVLayout_Evaluate3DDomainDimensions(DomainMapping, InOutSectionMesh);

	TArray<TArray<int32>> IslandTriangles;

	// Held un-baked until the sub-region scale is known
	TOptional<JOULE::FJOULEField> JOULEField;

	switch (GenerationOptions.UVLayoutMethod)
	{
	case EChannelCollectionUVLayoutMethod::FastBoxProject:
		MegaMeshChannelCollectionLocals::CreateUVLayout_SetTriangleUVsFromPatchBoxProjection(DomainMapping, InOutSectionMesh);
		break;

	case EChannelCollectionUVLayoutMethod::VolumeEncoded:
	{
		// Both volumetric solvers pack charts into the atlas internally; only re-evaluate the final UV-domain dimensions
		bool bVolumetricSucceeded = false;

PRAGMA_DISABLE_EXPERIMENTAL_WARNINGS
		// The mesh build takes the approximate lattice solve; its transformer asks for the full one afterwards
		if (GenerationOptions.Volumetric.bJointOptimizedLattice)
		{
			const EChannelUVUnwrapQuality LatticeQuality = bJointSolveActual ? GenerationOptions.UVQuality : EChannelUVUnwrapQuality::Preview;
			bVolumetricSucceeded = MegaMeshChannelCollectionLocals::CreateUVLayout_SetTriangleUVsThroughJOULE(
				InOutSectionMesh, LatticeQuality, GenerationOptions.Volumetric, GenerationOptions.bJOULEAcceptOutputOnFailure,
				OutMaterialCacheField ? &JOULEField : nullptr);
		}
		else
		{
			bVolumetricSucceeded = MegaMeshChannelCollectionLocals::CreateUVLayout_SetTriangleUVsThroughVolumeEncoding(
				DomainMapping, InOutSectionMesh, GenerationOptions.UVQuality, GenerationOptions.Volumetric, GenerationOptions.bVEUVAcceptOutputOnFailure,
				GenerationOptions.VEUVInvertedAreaTolerance, GenerationOptions.VEUVMaxOverlap, OptionalWorldTransform);
		}
PRAGMA_ENABLE_EXPERIMENTAL_WARNINGS

		if (!bVolumetricSucceeded)
		{
			// Failed? Fall back to the reference box projection
			MegaMeshChannelCollectionLocals::CreateUVLayout_SetTriangleUVsThroughDynamicMeshTools(DomainMapping, InOutSectionMesh, /*bMergeIslands*/ true, IslandTriangles);
			MegaMeshChannelCollectionLocals::CreateUVLayout_PackIslandsNormalizeUVDomain(DomainMapping, InOutSectionMesh, IslandTriangles);
		}
		break;
	}

	case EChannelCollectionUVLayoutMethod::ReferenceBoxProject:
		MegaMeshChannelCollectionLocals::CreateUVLayout_SetTriangleUVsThroughDynamicMeshTools(DomainMapping, InOutSectionMesh, /*bMergeIslands*/ false, IslandTriangles);
		MegaMeshChannelCollectionLocals::CreateUVLayout_PackIslandsNormalizeUVDomain(DomainMapping, InOutSectionMesh, IslandTriangles);
		break;

	case EChannelCollectionUVLayoutMethod::PlaneProject:
		MegaMeshChannelCollectionLocals::CreateUVLayout_SetTriangleUVsFromPlaneProjection(InOutSectionMesh, GenerationOptions.PlaneProjection, IslandTriangles);
		MegaMeshChannelCollectionLocals::CreateUVLayout_PackIslandsNormalizeUVDomain(DomainMapping, InOutSectionMesh, IslandTriangles);
		break;

	case EChannelCollectionUVLayoutMethod::KeepSource:
		MegaMeshChannelCollectionLocals::CreateUVLayout_KeepSourceUVs(DomainMapping, InOutSectionMesh, IslandTriangles);
		MegaMeshChannelCollectionLocals::CreateUVLayout_PackIslandsNormalizeUVDomain(DomainMapping, InOutSectionMesh, IslandTriangles);
		break;

	default:
		checkNoEntry();
		break;
	}

	// Texture streaming requires pow2 extents, but for consistent texel sizing we only want to use the resolution we requested.
	// Allocate the larger texture, and rescale UVs to just fill the desired sub-region
	MegaMeshChannelCollectionLocals::CreateUVLayout_EvaluateUVDomainDimensions(DomainMapping, InOutSectionMesh, /*bUVsAreNormalized*/ true);
	const int32 IdealRes = FMath::Max(1, DomainMapping.ImageResolution);
	const int32 AllocRes = FMath::Min(DomainMapping.MaxImageResolution, (int32)FMath::RoundUpToPowerOfTwo((uint32)IdealRes));
	if (AllocRes > IdealRes)
	{
		const float ROI = (float)IdealRes / (float)AllocRes;
		for (int32 VertexID : InOutSectionMesh.VertexIndicesItr())
		{
			InOutSectionMesh.SetChannelUV(VertexID, InOutSectionMesh.GetChannelUV(VertexID) * ROI);
		}

		// The field describes the same layout
		if (JOULEField.IsSet())
		{
			for (FVector2f& CornerUV : JOULEField->CornerUVs)
			{
				CornerUV *= ROI;
			}
		}
	}

	// Bake last, the payload quantizes
	if (OutMaterialCacheField && JOULEField.IsSet())
	{
		TSharedPtr<FMaterialCacheFieldBakedData> FieldData = MakeShared<FMaterialCacheFieldBakedData>();
		if (MegaMeshChannelCollectionLocals::BakeJOULEField(JOULEField.GetValue(), *FieldData))
		{
			*OutMaterialCacheField = FieldData;
		}
	}

	// Refresh UVRegion so consumers (e.g. GenerateSectionMeshUVs) see the final layout.
	InOutSectionMesh.SummarizeUVRegion();
}

void FChannelTextureRenderer::GenerateSectionMeshUVs(const FMeshData& InSectionMesh, FChannelTextureRenderer::FSection& InSection, float InTexelSize)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(FChannelTextureRenderer::GenerateSectionMeshUVs);

	// Texcoords have been generated in the processing step

	// Grab the section indices
	TArray<int32> SectionIndices;
	SectionIndices.Reserve(InSectionMesh.TriangleCount() * 3);
	for (int32 TriangleId : InSectionMesh.TriangleIndicesItr())
	{
		Geometry::FIndex3i Triangle = InSectionMesh.GetTriangle(TriangleId);
		SectionIndices.Append({ Triangle.A, Triangle.B, Triangle.C });
	}

	// Collect the section UVs from the section mesh
	int32 NumVertices = InSectionMesh.MaxVertexID();
	TArray<FVector2f> SectionUVs;
	SectionUVs.SetNumZeroed(NumVertices);
	ParallelFor(NumVertices, [&](int VertexId)
		{
			if (!InSectionMesh.IsVertex(VertexId))
			{
				return;
			}
			SectionUVs[VertexId] = InSectionMesh.GetChannelUV(VertexId);
		});

	TArray<FInt32Vector3> SectionOutlineEdges = MegaMeshChannelCollectionLocals::CollectOutlineEdges(SectionIndices);

	int32 NumTriangles = SectionIndices.Num() / 3;
	TArray<int32> SectionIslandPerVertex;
	SectionIslandPerVertex.Init(-1, NumVertices);
	TArray<int32> SectionIslandPerTriangles;
	SectionIslandPerTriangles.Init(-1, NumTriangles);

	double OutUVDomainSize = 0;
	int32 OutImageResolution = 0;

	FSectionDomainMapping InOutDomainMapping{
		.TexelSize3D = InTexelSize,
		.MaxImageResolution = DefaultMaxImageResolution
	};
	// UVs in the mesh are the final packed [0,1] layout produced by the processing step, so account for actual packing density when sizing the texture.
	MegaMeshChannelCollectionLocals::CreateUVLayout_EvaluateUVDomainDimensions(InOutDomainMapping, InSectionMesh, /*bUVsAreNormalized*/ true);

	FBox2f UVDomain({ 0,0 }, { 1,1 });
	InSection.Islands_Bases = { {0} };
	InSection.Islands_UVBox = { UVDomain };
	InSection.SectionIslands_UVBox = { UVDomain };
	InSection.Bases_UVBox = { UVDomain };

	// FMeshData uses per-vertex UVs (not overlays), so just create a trivial mapping.
	// If/when FMeshData gets split uv support, this will need to be updated.
	TArray<int32> UVElementToVertexID;
	UVElementToVertexID.Reserve(NumVertices);
	for (int32 i = 0; i < NumVertices; ++i)
	{
		UVElementToVertexID.Add(i);
	}

	InSection.UVmesh.BaseIndicesRanges = { { 0, SectionIndices.Num() } };
	InSection.UVmesh.Indices = MoveTemp(SectionIndices);
	InSection.UVmesh.UVs = MoveTemp(SectionUVs);
	InSection.UVmesh.Outlines = MoveTemp(SectionOutlineEdges);
	InSection.UVmesh.UVElementToVertexID = MoveTemp(UVElementToVertexID);
	InSection.UVmesh.VertexCount = NumVertices;

	// Round to a power of two for raster resolution
	const int32 AllocRes = FMath::Min(InOutDomainMapping.MaxImageResolution, (int32)FMath::RoundUpToPowerOfTwo((uint32)InOutDomainMapping.ImageResolution));
	InOutDomainMapping.ImageResolution = AllocRes;

	InSection.RasterResolution = FUint32Vector2((uint32)AllocRes);
	InSection.TexcoordMetrics = FVector2f(InOutDomainMapping.Size3D);
	InSection.TexcoordROIMax = InSectionMesh.GetUVRegion().Max;
	InSection.DomainMapping = InOutDomainMapping;
}

FChannelTextureRenderer::FSection FChannelTextureRenderer::BuildSectionFromCachedTopology(const FChannelRenderUVMeshTopology& InTopology)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(BuildSectionFromCachedTopology);
	
	FSection OutSection;

	OutSection.UVmesh.Indices = InTopology.Indices;
	OutSection.UVmesh.UVs = InTopology.UVs;
	OutSection.UVmesh.Outlines = InTopology.Outlines;
	OutSection.UVmesh.UVElementToVertexID = InTopology.UVElementToVertexID;
	OutSection.UVmesh.VertexCount = InTopology.VertexCount;
	OutSection.SeamErasure = InTopology.SeamErasure;
	
	OutSection.DomainMapping = InTopology.DomainMapping;
	OutSection.RasterResolution = InTopology.RasterResolution;
	OutSection.TexcoordMetrics = InTopology.TexcoordMetrics;

	FBox2f UVDomain({ 0,0 }, { 1,1 });
	OutSection.Islands_Bases = { {0} };
	OutSection.Islands_UVBox = { UVDomain };
	OutSection.SectionIslands_UVBox = { UVDomain };
	OutSection.Bases_UVBox = { UVDomain };
	
	OutSection.UVmesh.BaseIndicesRanges = { { 0, InTopology.Indices.Num() } };
	
	return OutSection;
}

MeshPartition::FChannelTextureRenderer::FChannelRenderUVMeshTopology FChannelTextureRenderer::GenerateUVMeshTopology(const Geometry::FDynamicMesh3& InSectionMesh, FVector InScale, float InTexelSize, bool bInSeamErasure)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(GenerateUVMeshTopology);

	FChannelRenderUVMeshTopology Topology;

	const Geometry::FDynamicMeshAttributeSet* Attributes = InSectionMesh.Attributes();
	if (!Attributes || Attributes->NumUVLayers() == 0)
	{
		return Topology;
	}

	const Geometry::FDynamicMeshUVOverlay* UVOverlay = Attributes->GetUVLayer(0);
	if (!UVOverlay)
	{
		return Topology;
	}

	// FDynamicMesh3 indices are not necessarily compact:
	TArray<int32> VertexIDToIndex;
	{
		int32 DenseVertexIndex = 0;
		VertexIDToIndex.SetNum(InSectionMesh.MaxVertexID());
		for (int VertexID : InSectionMesh.VertexIndicesItr())
		{
			VertexIDToIndex[VertexID] = DenseVertexIndex++;
		}
	}

	TArray<FVector2f> SectionUVs;
	TArray<int32> UVElementToVertexID;
	TArray<int32> UVElementIDToDenseIndex;

	SectionUVs.Reserve(UVOverlay->ElementCount());
	UVElementToVertexID.Reserve(UVOverlay->ElementCount());
	UVElementIDToDenseIndex.SetNum(UVOverlay->MaxElementID());

	int32 DenseUVIndex = 0;
	for (int32 ElementID : UVOverlay->ElementIndicesItr())
	{
		const int32 ParentVertexID = UVOverlay->GetParentVertex(ElementID);
		if (ParentVertexID == Geometry::FDynamicMesh3::InvalidID)
		{
			// Orphan element (live in the overlay pool but never bound to a triangle). Safe to skip:
			// no triangle references it, so UVElementIDToDenseIndex[ElementID] won't be read below.
			continue;
		}

		FVector2f UV = UVOverlay->GetElement(ElementID);
		SectionUVs.Add(UV);

		const int32 DenseVertexIdx = VertexIDToIndex[ParentVertexID];
		UVElementToVertexID.Add(DenseVertexIdx);

		UVElementIDToDenseIndex[ElementID] = DenseUVIndex++;
	}

	TArray<int32> SectionIndices;
	SectionIndices.Reserve(InSectionMesh.TriangleCount() * 3);

	for (int32 TriangleId : InSectionMesh.TriangleIndicesItr())
	{
		Geometry::FIndex3i UVTriangle = UVOverlay->GetTriangle(TriangleId);
		if (!ensure(UVTriangle.A != Geometry::FDynamicMesh3::InvalidID))
		{
			continue;
		}

		for (int Index = 0; Index < 3; ++Index)
		{
			int32 DenseIndex = UVElementIDToDenseIndex[UVTriangle[Index]];
			UVTriangle[Index] = DenseIndex;
		}
		SectionIndices.Append({ UVTriangle.A, UVTriangle.B, UVTriangle.C });
	}


	// Compute domain dimensions
	FSectionDomainMapping DomainMapping{
		.TexelSize3D = InTexelSize,
		.MaxImageResolution = DefaultMaxImageResolution
	};

	// Validate TexelSize3D at entry: a non-positive value would cause division-by-zero / overflow
	// downstream when computing UVScaledImageResolution. Substitute the engine default.
	if (!(DomainMapping.TexelSize3D > 0.0))
	{
		UE_LOGF(LogMegaMeshEditor, Warning,
			"GenerateUVMeshTopology: TexelSize3D must be > 0 (got %f). Falling back to %f.",
			DomainMapping.TexelSize3D,
			(double)FChannelTextureRenderer::DefaultTexelSize);
		DomainMapping.TexelSize3D = FChannelTextureRenderer::DefaultTexelSize;
	}

	double Section_Area3D = 0;
	double Section_AreaUV = 0;

	for (int32 TriangleId : InSectionMesh.TriangleIndicesItr())
	{
		Geometry::FIndex3i VertexTriangle = InSectionMesh.GetTriangle(TriangleId);
		Geometry::FIndex3i UVTriangle = UVOverlay->GetTriangle(TriangleId);

		if (UVTriangle.A == Geometry::FDynamicMesh3::InvalidID)
		{
			continue; // Skip triangles without UVs
		}

		// Compute scaled 3D triangle area
		FVector3d P0 = InSectionMesh.GetVertex(VertexTriangle.A) * InScale;
		FVector3d P1 = InSectionMesh.GetVertex(VertexTriangle.B) * InScale;
		FVector3d P2 = InSectionMesh.GetVertex(VertexTriangle.C) * InScale;
		double TriangleArea3D = 0.5 * FVector3d::CrossProduct((P1 - P0), (P2 - P0)).Length();
		Section_Area3D += TriangleArea3D;

		// Compute UV triangle area
		FVector2f UV0 = UVOverlay->GetElement(UVTriangle.A);
		FVector2f UV1 = UVOverlay->GetElement(UVTriangle.B);
		FVector2f UV2 = UVOverlay->GetElement(UVTriangle.C);
		double TriangleAreaUV = 0.5 * FMath::Abs(FVector2f::CrossProduct((UV1 - UV0), (UV2 - UV0)));
		Section_AreaUV += TriangleAreaUV;
	}

	// Calculate texture resolution from area ratios
	double ProjectedSectionDomainArea3D = (Section_AreaUV <= 0 ? 0.0 : Section_Area3D / Section_AreaUV);
	double SectionSize = FMath::Sqrt(ProjectedSectionDomainArea3D);

	double TexelSize_Unit = DomainMapping.TexelSize3D;
	double UVScaledImageResolution = SectionSize / TexelSize_Unit;

	// Ensure the lower image resolution is at least 1 so that downstream texture allocation
	// receives a valid (>0) extent (e.g. a degenerate / sub-pixel mesh still gets a 1x1 texture).
	const int32 EffectiveMinImageResolution = FMath::Max(1, DomainMapping.MinImageResolution);

	// Clamp to [Min, Max] in floating-point space BEFORE the int32 cast so that +inf / values
	// exceeding INT32_MAX (e.g. from huge meshes or tiny TexelSize) cannot overflow into a
	// negative int32 and produce an invalid (negative-when-reinterpreted) RasterResolution.
	const double IdealImageResolution = FMath::Clamp(
		UVScaledImageResolution,
		(double)EffectiveMinImageResolution,
		(double)DomainMapping.MaxImageResolution);

	// Round up to a power of two. Texture streaming requires power of two sized textures.
	int32 ImageResolution = FMath::RoundUpToPowerOfTwo(FMath::CeilToInt32(IdealImageResolution));
	ImageResolution = FMath::Min(DomainMapping.MaxImageResolution, ImageResolution);

	DomainMapping.Size3D = SectionSize;
	DomainMapping.SizeUV = SectionSize;
	DomainMapping.Area3D = Section_Area3D;
	DomainMapping.AreaUV = Section_AreaUV;
	DomainMapping.ImageResolution = ImageResolution;

	// Store in topology struct
	if (bInSeamErasure)
	{
		Topology.SeamErasure = BuildChannelSeamErasure(SectionIndices, SectionUVs, UVElementToVertexID, FUint32Vector2((uint32)ImageResolution));
	}
	Topology.Outlines = MegaMeshChannelCollectionLocals::CollectOutlineEdges(SectionIndices);
	Topology.Indices = MoveTemp(SectionIndices);
	Topology.UVs = MoveTemp(SectionUVs);
	Topology.UVElementToVertexID = MoveTemp(UVElementToVertexID);
	Topology.VertexCount = InSectionMesh.VertexCount();

	Topology.DomainMapping = DomainMapping;
	Topology.RasterResolution = FUint32Vector2((uint32)ImageResolution);
	Topology.TexcoordMetrics = FVector2f(DomainMapping.Size3D);

	return Topology;
}

} // namespace UE::MeshPartition
