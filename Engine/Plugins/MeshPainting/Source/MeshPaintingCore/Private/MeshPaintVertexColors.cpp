// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintVertexColors.h"

#include "ComponentReregisterContext.h"
#include "Components/MeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/StaticMesh.h"
#include "IMeshPaintComponentAdapter.h"
#include "Math/GenericOctree.h"
#include "MeshPaintComponentAdapterFactory.h"
#include "MeshPaintInstanceVertexColors.h"
#include "MeshPaintSkeletalMeshPropagation.h"
#include "Rendering/ColorVertexBuffer.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderingThread.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshResources.h"

namespace UE::MeshPaintingCore
{
	namespace Private
	{
		void ApplyVertexColorsToAllStaticMeshLODs(UStaticMeshComponent* StaticMeshComponent)
		{
			// If a static mesh component was found, apply LOD0 painting to all lower LODs.
			if (!StaticMeshComponent || !StaticMeshComponent->GetStaticMesh())
			{
				return;
			}

			if (StaticMeshComponent->LODData.Num() < 1)
			{
				//We need at least some painting on the base LOD to apply it to the lower LODs
				return;
			}

			//Make sure we have something paint in the LOD 0 to apply it to all lower LODs.
			if (StaticMeshComponent->LODData[0].OverrideVertexColors == nullptr && StaticMeshComponent->LODData[0].PaintedVertices.Num() <= 0)
			{
				return;
			}

			StaticMeshComponent->bCustomOverrideVertexColorPerLOD = false;

			uint32 NumLODs = StaticMeshComponent->GetStaticMesh()->GetRenderData()->LODResources.Num();
			StaticMeshComponent->Modify();

			// Ensure LODData has enough entries in it, free not required.
			StaticMeshComponent->SetLODDataCount(NumLODs, StaticMeshComponent->LODData.Num());
			for (uint32 i = 1; i < NumLODs; ++i)
			{
				FStaticMeshComponentLODInfo* CurrInstanceMeshLODInfo = &StaticMeshComponent->LODData[i];
				FStaticMeshLODResources& CurrRenderData = StaticMeshComponent->GetStaticMesh()->GetRenderData()->LODResources[i];
				// Destroy the instance vertex  color array if it doesn't fit
				if (CurrInstanceMeshLODInfo->OverrideVertexColors
					&& CurrInstanceMeshLODInfo->OverrideVertexColors->GetNumVertices() != CurrRenderData.GetNumVertices())
				{
					CurrInstanceMeshLODInfo->ReleaseOverrideVertexColorsAndBlock();
				}

				if (CurrInstanceMeshLODInfo->OverrideVertexColors)
				{
					CurrInstanceMeshLODInfo->BeginReleaseOverrideVertexColors();
				}
				else
				{
					// Setup the instance vertex color array if we don't have one yet
					CurrInstanceMeshLODInfo->OverrideVertexColors = new FColorVertexBuffer;
				}
			}

			FlushRenderingCommands();

			const FStaticMeshComponentLODInfo& SourceCompLODInfo = StaticMeshComponent->LODData[0];
			const FStaticMeshLODResources& SourceRenderData = StaticMeshComponent->GetStaticMesh()->GetRenderData()->LODResources[0];
			for (uint32 i = 1; i < NumLODs; ++i)
			{
				FStaticMeshComponentLODInfo& CurCompLODInfo = StaticMeshComponent->LODData[i];
				FStaticMeshLODResources& CurRenderData = StaticMeshComponent->GetStaticMesh()->GetRenderData()->LODResources[i];

				check(CurCompLODInfo.OverrideVertexColors);
				check(SourceCompLODInfo.OverrideVertexColors);

				TArray<FColor> NewOverrideColors;

				RemapPaintedVertexColors(
					SourceCompLODInfo.PaintedVertices,
					SourceCompLODInfo.OverrideVertexColors,
					SourceRenderData.VertexBuffers.PositionVertexBuffer,
					SourceRenderData.VertexBuffers.StaticMeshVertexBuffer,
					CurRenderData.VertexBuffers.PositionVertexBuffer,
					&CurRenderData.VertexBuffers.StaticMeshVertexBuffer,
					NewOverrideColors
				);

				if (NewOverrideColors.Num())
				{
					CurCompLODInfo.OverrideVertexColors->InitFromColorArray(NewOverrideColors);
				}

				// Initialize the vert. colors
				BeginInitResource(CurCompLODInfo.OverrideVertexColors);
			}
		}

		struct FPaintedMeshVertex
		{
			FVector Position;
			FPackedNormal Normal;
			FColor Color;
		};

		/** Helper struct for the mesh component vert position octree */
		struct FVertexColorPropogationOctreeSemantics
		{
			enum { MaxElementsPerLeaf = 16 };
			enum { MinInclusiveElementsPerNode = 7 };
			enum { MaxNodeDepth = 12 };

			typedef TInlineAllocator<MaxElementsPerLeaf> ElementAllocator;

			/**
			 * Get the bounding box of the provided octree element. In this case, the box
			 * is merely the point specified by the element.
			 *
			 * @param	Element	Octree element to get the bounding box for
			 *
			 * @return	Bounding box of the provided octree element
			 */
			FORCEINLINE static FBoxCenterAndExtent GetBoundingBox( const FPaintedMeshVertex& Element )
			{
				return FBoxCenterAndExtent( Element.Position, FVector::ZeroVector );
			}

			/**
			 * Determine if two octree elements are equal
			 *
			 * @param	A	First octree element to check
			 * @param	B	Second octree element to check
			 *
			 * @return	true if both octree elements are equal, false if they are not
			 */
			FORCEINLINE static bool AreElementsEqual( const FPaintedMeshVertex& A, const FPaintedMeshVertex& B )
			{
				return ( A.Position == B.Position && A.Normal == B.Normal && A.Color == B.Color );
			}

			/** Ignored for this implementation */
			FORCEINLINE static void SetElementId( const FPaintedMeshVertex& Element, FOctreeElementId2 Id )
			{
			}
		};
		typedef TOctree2<FPaintedMeshVertex, FVertexColorPropogationOctreeSemantics> TVertexColorPropogationPosOctree;

		void ApplyVertexColorsToAllSkeletalMeshLODs(IMeshPaintComponentAdapter& GeometryInfo, USkeletalMeshComponent* SkeletalMeshComponent)
		{
			checkf(SkeletalMeshComponent != nullptr, TEXT("Invalid Skeletal Mesh Component"));
			USkeletalMesh* Mesh = SkeletalMeshComponent->GetSkeletalMeshAsset();
			if (Mesh)
			{
				FSkeletalMeshRenderData* Resource = Mesh->GetResourceForRendering();
				FSkeletalMeshModel* SrcMesh = Mesh->GetImportedModel();
				if (Resource)
				{
					const int32 NumLODs = Resource->LODRenderData.Num();
					if (NumLODs > 1)
					{
						const FSkeletalMeshLODRenderData& BaseLOD = Resource->LODRenderData[0];
						GeometryInfo.PreEdit();				

						PropagateVertexPaintToSkeletalMesh(Mesh, 0);

						FBox BaseBounds(ForceInitToZero);

						TArray<FPaintedMeshVertex> PaintedVertices;
						PaintedVertices.Empty(BaseLOD.GetNumVertices());

						FPaintedMeshVertex PaintedVertex;
						for (uint32 VertexIndex = 0; VertexIndex < BaseLOD.GetNumVertices(); ++VertexIndex )
						{
							const FVector VertexPos = (FVector)BaseLOD.StaticVertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex);

							FPackedNormal VertexTangentX, VertexTangentZ;
							VertexTangentX = BaseLOD.StaticVertexBuffers.StaticMeshVertexBuffer.VertexTangentX(VertexIndex);
							VertexTangentZ = BaseLOD.StaticVertexBuffers.StaticMeshVertexBuffer.VertexTangentZ(VertexIndex);

							BaseBounds += VertexPos;
							PaintedVertex.Position = VertexPos;
							PaintedVertex.Normal = VertexTangentZ;
							PaintedVertex.Color = BaseLOD.StaticVertexBuffers.ColorVertexBuffer.VertexColor(VertexIndex);
							PaintedVertices.Add(PaintedVertex);
						}

						for (int32 LODIndex = 1; LODIndex < NumLODs; ++LODIndex)
						{
							// Do something
							FSkeletalMeshLODRenderData& ApplyLOD = Resource->LODRenderData[LODIndex];
							FSkeletalMeshLODModel& SrcLOD = SrcMesh->LODModels[LODIndex];

							FBox CombinedBounds = BaseBounds;
							Mesh->GetLODInfo(LODIndex)->bHasPerLODVertexColors = false;

							if (!ApplyLOD.StaticVertexBuffers.ColorVertexBuffer.IsInitialized())
							{
								ApplyLOD.StaticVertexBuffers.ColorVertexBuffer.InitFromSingleColor(FColor::White, ApplyLOD.GetNumVertices());
							}

							for (uint32 VertIndex=0; VertIndex<ApplyLOD.GetNumVertices(); VertIndex++)
							{
								const FVector VertexPos = (FVector)ApplyLOD.StaticVertexBuffers.PositionVertexBuffer.VertexPosition(VertIndex);
								CombinedBounds += VertexPos;
							}

							TVertexColorPropogationPosOctree VertPosOctree(CombinedBounds.GetCenter(), CombinedBounds.GetExtent().GetMax());

							// Add each old vertex to the octree
							for (const FPaintedMeshVertex& Vertex : PaintedVertices)
							{
								VertPosOctree.AddElement(Vertex);
							}

							// Iterate over each new vertex position, attempting to find the old vertex it is closest to, applying
							// the color of the old vertex to the new position if possible.
							const float DistanceOverNormalThreshold = KINDA_SMALL_NUMBER;
							check(SrcLOD.NumVertices == ApplyLOD.GetNumVertices());
							for (uint32 VertexIndex = 0; VertexIndex < ApplyLOD.GetNumVertices(); ++VertexIndex)
							{
								TArray<FPaintedMeshVertex> PointsToConsider;
								const FVector CurPosition = (FVector)ApplyLOD.StaticVertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex);

								FPackedNormal VertexTangentZ;
								VertexTangentZ = BaseLOD.StaticVertexBuffers.StaticMeshVertexBuffer.VertexTangentZ(VertexIndex);

								FVector CurNormal = VertexTangentZ.ToFVector();

								// Iterate through the octree attempting to find the vertices closest to the current new point
								VertPosOctree.FindNearbyElements(CurPosition, [&PointsToConsider](const FPaintedMeshVertex& Vertex)
								{
									// Add all of the elements in the current node to the list of points to consider for closest point calculations
									PointsToConsider.Add(Vertex);
								});

								// If any points to consider were found, iterate over each and find which one is the closest to the new point 
								if (PointsToConsider.Num() > 0)
								{
									int32 BestVertexIndex = 0;
									FVector BestVertexNormal = PointsToConsider[BestVertexIndex].Normal.ToFVector();

									float BestDistanceSquared = (PointsToConsider[BestVertexIndex].Position - CurPosition).SizeSquared();
									float BestNormalDot = BestVertexNormal | CurNormal;

									for (int32 ConsiderationIndex = 1; ConsiderationIndex < PointsToConsider.Num(); ++ConsiderationIndex)
									{
										FPaintedMeshVertex& CheckVertex = PointsToConsider[ConsiderationIndex];
										FVector VertexNormal = CheckVertex.Normal.ToFVector();

										const float DistSqrd = (CheckVertex.Position - CurPosition).SizeSquared();
										const float NormalDot = VertexNormal | CurNormal;
										if (DistSqrd < BestDistanceSquared - DistanceOverNormalThreshold)
										{
											BestVertexIndex = ConsiderationIndex;

											BestDistanceSquared = DistSqrd;
											BestNormalDot = NormalDot;
										}
										else if (DistSqrd < BestDistanceSquared + DistanceOverNormalThreshold && NormalDot > BestNormalDot)
										{
											BestVertexIndex = ConsiderationIndex;
											BestDistanceSquared = DistSqrd;
											BestNormalDot = NormalDot;
										}
									}

									ApplyLOD.StaticVertexBuffers.ColorVertexBuffer.VertexColor(VertexIndex) = PointsToConsider[BestVertexIndex].Color;
									// Also apply to the skeletal mesh source mesh
									int32 SectionIndex = INDEX_NONE;
									int32 SectionVertexIndex = INDEX_NONE;
									SrcLOD.GetSectionFromVertexIndex(VertexIndex, SectionIndex, SectionVertexIndex);
									SrcLOD.Sections[SectionIndex].SoftVertices[SectionVertexIndex].Color = PointsToConsider[BestVertexIndex].Color;
								}
							}
							PropagateVertexPaintToSkeletalMesh(Mesh, LODIndex);
						}

						GeometryInfo.PostEdit();
					}
				}
			}
		}
	}

	void ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& InAdapter, UMeshComponent* InMeshComponent)
	{
		if (InMeshComponent == nullptr)
		{
			return;
		}
		InAdapter.ApplyVertexColorsToAllLODs(*InMeshComponent);
	}

	void RemoveComponentInstanceVertexColors(UStaticMeshComponent& InOutComponent)
	{
		if (InOutComponent.GetStaticMesh() == nullptr)
		{
			return;
		}

		// Mark the mesh component as modified
		InOutComponent.Modify();

		// If this is called from the Remove button being clicked the SMC wont be in a Reregister context,
		// but when it gets called from a Paste or Copy to Source operation it's already inside a more specific
		// SMCRecreateScene context so we shouldn't put it inside another one.
		if (InOutComponent.IsRenderStateCreated())
		{
			// Detach all instances of this static mesh from the scene.
			FComponentReregisterContext ComponentReregisterContext(&InOutComponent);

			InOutComponent.RemoveInstanceVertexColors();
		}
		else
		{
			InOutComponent.RemoveInstanceVertexColors();
		}
	}

	TArray<FColor> GetColorDataForLOD(UStaticMesh const& InStaticMesh, const int32 InLODIndex)
	{
		// Retrieve mesh vertex colors from Static mesh render data
		TArray<FColor> Colors;
		if (InStaticMesh.GetRenderData()->LODResources.IsValidIndex(InLODIndex))
		{
			const FStaticMeshLODResources& LODModel = InStaticMesh.GetRenderData()->LODResources[InLODIndex];
			const FColorVertexBuffer& ColorBuffer = LODModel.VertexBuffers.ColorVertexBuffer;
			const uint32 NumColors = ColorBuffer.GetNumVertices();
			for (uint32 ColorIndex = 0; ColorIndex < NumColors; ++ColorIndex)
			{
				Colors.Add(ColorBuffer.VertexColor(ColorIndex));
			}
		}
		return Colors;
	}

	TArray<FColor> GetInstanceColorDataForLOD(UStaticMeshComponent const& InComponent, const int32 InLODIndex)
	{
		TArray<FColor> Colors;

		// Retrieve mesh vertex colors from Static Mesh component instance data
		if (InComponent.LODData.IsValidIndex(InLODIndex))
		{
			const FStaticMeshComponentLODInfo& ComponentLODInfo = InComponent.LODData[InLODIndex];
			const FColorVertexBuffer* ColorBuffer = ComponentLODInfo.OverrideVertexColors;
			if (ColorBuffer)
			{
				const uint32 NumColors = ColorBuffer->GetNumVertices();
				for (uint32 ColorIndex = 0; ColorIndex < NumColors; ++ColorIndex)
				{
					Colors.Add(ColorBuffer->VertexColor(ColorIndex));
				}
			}
		}

		return Colors;
	}

	void SetInstanceColorDataForLOD(UStaticMeshComponent& InOutComponent, const int32 InLODIndex, TConstArrayView<FColor> InColors)
	{
		const UStaticMesh* Mesh = InOutComponent.GetStaticMesh();
		if (Mesh == nullptr)
		{
			return;
		}

		FStaticMeshComponentLODInfo& ComponentLodInfo = InOutComponent.LODData[InLODIndex];

		// First release existing buffer
		if (ComponentLodInfo.OverrideVertexColors)
		{
			ComponentLodInfo.ReleaseOverrideVertexColorsAndBlock();
		}

		// If we are adding colors to LOD > 0 we flag the component to have per-lod painted mesh colors
		if (InLODIndex > 0)
		{
			InOutComponent.bCustomOverrideVertexColorPerLOD = true;
		}

		// Initialize vertex buffer from given colors
		ComponentLodInfo.OverrideVertexColors = new FColorVertexBuffer;
		ComponentLodInfo.OverrideVertexColors->InitFromColorArray(InColors.GetData(), InColors.Num());

		//Update the cache painted vertices
		ComponentLodInfo.PaintedVertices.Empty();
		InOutComponent.CachePaintedDataIfNecessary();

		BeginInitResource(ComponentLodInfo.OverrideVertexColors);
	}

	void FillInstanceColorDataForLOD(UStaticMeshComponent& InOutComponent, const int32 InLODIndex, const FColor InFillColor, const FColor InMaskColor)
	{
		const UStaticMesh* Mesh = InOutComponent.GetStaticMesh();
		if (Mesh == nullptr)
		{
			return;
		}

		const FStaticMeshLODResources& RenderData = Mesh->GetRenderData()->LODResources[InLODIndex];
		// Ensure we have enough LOD data structs
		InOutComponent.SetLODDataCount(InLODIndex + 1, InOutComponent.LODData.Num());
		FStaticMeshComponentLODInfo& ComponentLodInfo = InOutComponent.LODData[InLODIndex];

		if (InMaskColor == FColor::White)
		{
			// First release existing buffer
			if (ComponentLodInfo.OverrideVertexColors)
			{
				ComponentLodInfo.ReleaseOverrideVertexColorsAndBlock();
			}

			// If we are adding colors to LOD > 0 we flag the component to have per-lod painted mesh colors
			if (InLODIndex > 0)
			{
				InOutComponent.bCustomOverrideVertexColorPerLOD = true;
			}

			// Initialize vertex buffer from given color
			ComponentLodInfo.OverrideVertexColors = new FColorVertexBuffer;
			ComponentLodInfo.OverrideVertexColors->InitFromSingleColor(InFillColor, RenderData.GetNumVertices());
		}
		else
		{
			/** If there is an actual mask apply it to Fill Color when changing the per-vertex color */
			if (ComponentLodInfo.OverrideVertexColors)
			{
				const uint32 NumVertices = ComponentLodInfo.OverrideVertexColors->GetNumVertices();
				for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
				{
					ApplyFillWithMask(ComponentLodInfo.OverrideVertexColors->VertexColor(VertexIndex), InMaskColor, InFillColor);
				}
			}
			else
			{
				// Initialize vertex buffer from given color
				ComponentLodInfo.OverrideVertexColors = new FColorVertexBuffer;
				FColor NewFillColor(EForceInit::ForceInitToZero);
				ApplyFillWithMask(NewFillColor, InMaskColor, InFillColor);
				ComponentLodInfo.OverrideVertexColors->InitFromSingleColor(NewFillColor, RenderData.GetNumVertices());
			}
		}

		//Update the cache painted vertices
		ComponentLodInfo.PaintedVertices.Empty();
		InOutComponent.CachePaintedDataIfNecessary();

		BeginInitResource(ComponentLodInfo.OverrideVertexColors);
	}

	void ApplyFillWithMask(FColor& InOutColor, FColor const& InMaskColor, FColor const& InFillColor)
	{
		InOutColor.R = ((InOutColor.R & (~InMaskColor.R)) | (InFillColor.R & InMaskColor.R));
		InOutColor.G = ((InOutColor.G & (~InMaskColor.G)) | (InFillColor.G & InMaskColor.G));
		InOutColor.B = ((InOutColor.B & (~InMaskColor.B)) | (InFillColor.B & InMaskColor.B));
		InOutColor.A = ((InOutColor.A & (~InMaskColor.A)) | (InFillColor.A & InMaskColor.A));
	}

	uint32 GetVertexColorBufferSize(UMeshComponent const& InComponent, const int32 InLODIndex, const bool bInInstance)
	{
		uint32 SizeInBytes = 0;

		// Retrieve component instance vertex color buffer size
		if (bInInstance)
		{
			if (UStaticMeshComponent const* StaticMeshComponent = Cast<UStaticMeshComponent>(&InComponent))
			{
				if (StaticMeshComponent->LODData.IsValidIndex(InLODIndex))
				{
					const FStaticMeshComponentLODInfo& InstanceMeshLODInfo = StaticMeshComponent->LODData[InLODIndex];
					if (InstanceMeshLODInfo.OverrideVertexColors)
					{
						SizeInBytes = InstanceMeshLODInfo.OverrideVertexColors->GetAllocatedSize();
					}
				}
			}
			else if (USkinnedMeshComponent const* SkinnedMeshComponent = Cast<USkinnedMeshComponent>(&InComponent))
			{
				if (SkinnedMeshComponent->LODInfo.IsValidIndex(InLODIndex))
				{
					const FSkelMeshComponentLODInfo& LODInfo = SkinnedMeshComponent->LODInfo[InLODIndex];
					if (LODInfo.OverrideVertexColors)
					{
						SizeInBytes = LODInfo.OverrideVertexColors->GetAllocatedSize();
					}
				}
			}
		}
		// Retrieve static mesh asset vertex color buffer size
		else
		{
			if (UStaticMeshComponent const* StaticMeshComponent = Cast<UStaticMeshComponent>(&InComponent))
			{
				UStaticMesh* StaticMesh = StaticMeshComponent->GetStaticMesh();
				checkf(StaticMesh != nullptr, TEXT("Invalid static mesh ptr"));
				if (StaticMesh->GetRenderData()->LODResources.IsValidIndex(InLODIndex))
				{
					// count the base mesh color data
					FStaticMeshLODResources& LODModel = StaticMesh->GetRenderData()->LODResources[InLODIndex];
					SizeInBytes = LODModel.VertexBuffers.ColorVertexBuffer.GetAllocatedSize();
				}
			}
			else if (USkinnedMeshComponent const* SkinnedMeshComponent = Cast<USkinnedMeshComponent>(&InComponent))
			{
				FSkeletalMeshRenderData* RenderData = SkinnedMeshComponent->GetSkeletalMeshRenderData();
				if (RenderData && RenderData->LODRenderData.IsValidIndex(InLODIndex))
				{
					SizeInBytes = RenderData->LODRenderData[InLODIndex].StaticVertexBuffers.ColorVertexBuffer.GetAllocatedSize();
				}
			}
		}

		return SizeInBytes;
	}

	int32 GetInstanceColorDataBytes(UStaticMeshComponent const& InComponent, const int32 InLODIndex)
	{
		const UStaticMesh* StaticMesh = InComponent.GetStaticMesh();
		if (StaticMesh == nullptr || StaticMesh->GetNumLODs() <= InLODIndex || !InComponent.LODData.IsValidIndex(InLODIndex))
		{
			return 0;
		}

		// count the instance color data
		const FStaticMeshComponentLODInfo& InstanceMeshLODInfo = InComponent.LODData[InLODIndex];
		if (InstanceMeshLODInfo.OverrideVertexColors)
		{
			return InstanceMeshLODInfo.OverrideVertexColors->GetAllocatedSize();
		}
		return 0;
	}

	bool DoesMeshComponentContainPerLODColors(UMeshComponent const& InComponent)
	{
		bool bPerLODColors = false;

		if (const UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(&InComponent))
		{
			bPerLODColors = StaticMeshComponent->bCustomOverrideVertexColorPerLOD;

			bool bInstancedLODColors = false;
			if (bPerLODColors)
			{
				const int32 NumLODs = StaticMeshComponent->LODData.Num();

				for (int32 LODIndex = 1; LODIndex < NumLODs; ++LODIndex)
				{
					if (StaticMeshComponent->LODData[LODIndex].PaintedVertices.Num() > 0)
					{
						bInstancedLODColors = true;
						break;
					}
				}
			}

			bPerLODColors = bPerLODColors && bInstancedLODColors;
		}
		else if (const USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(&InComponent))
		{
			if (const USkeletalMesh* SkeletalMesh = SkeletalMeshComponent->GetSkeletalMeshAsset())
			{
				// Only check LOD level 1 and above
				for (int32 LODIndex = 1, NumLODs = SkeletalMesh->GetLODNum(); LODIndex < NumLODs; ++LODIndex)
				{
					const FSkeletalMeshLODInfo* Info = SkeletalMesh->GetLODInfo(LODIndex);
					if (Info->bHasPerLODVertexColors)
					{
						bPerLODColors = true;
						break;
					}
				}
			}
		}

		return bPerLODColors;
	}

	bool SetInstanceVertexColors(UStaticMeshComponent& InOutComponent, TConstArrayView<FColor> InLOD0Colors)
	{
		UStaticMesh* Mesh = InOutComponent.GetStaticMesh();
		if (Mesh == nullptr || Mesh->GetRenderData() == nullptr || Mesh->GetRenderData()->LODResources.IsEmpty()
			|| InLOD0Colors.IsEmpty() || Mesh->GetRenderData()->LODResources[0].GetNumVertices() != InLOD0Colors.Num())
		{
			return false;
		}

		// A copy, as the view may point into the colors the component is about to release.
		const TArray<FColor> LOD0Colors(InLOD0Colors);

		// Everything inside one re-register, so the scene proxy is rebuilt with every LOD's new colors.
		FComponentReregisterContext ComponentReregisterContext(&InOutComponent);

		const int32 NumLODs = Mesh->GetNumLODs();
		InOutComponent.SetFlags(RF_Transactional);
		InOutComponent.Modify();
		InOutComponent.SetLODDataCount(NumLODs, NumLODs);
		RemoveComponentInstanceVertexColors(InOutComponent);
		SetInstanceColorDataForLOD(InOutComponent, 0, LOD0Colors);
		InOutComponent.StaticMeshDerivedDataKey = Mesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey();

		// The other LODs take LOD 0's colors through the nearest vertex remap, which also covers vertices LOD 0 doesn't have.
		if (const TSharedPtr<IMeshPaintComponentAdapter> Adapter = UE::MeshPaintingCore::CreateAdapterForMesh(&InOutComponent, 0))
		{
			ApplyVertexColorsToAllLODs(*Adapter, &InOutComponent);
		}
		return true;
	}

	void RemovePerLODColors(TConstArrayView<UMeshComponent*> InComponents)
	{
		//Remove painting on all lowers LODs before doing the propagation
		for (UMeshComponent* SelectedComponent : InComponents)
		{
			UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(SelectedComponent);
			if (StaticMeshComponent == nullptr || StaticMeshComponent->GetStaticMesh() == nullptr)
			{
				continue;
			}

			// Mark the mesh component as modified
			StaticMeshComponent->Modify();

			// If this is called from the Remove button being clicked the SMC wont be in a Reregister context,
			// but when it gets called from a Paste or Copy to Source operation it's already inside a more specific
			// SMCRecreateScene context so we shouldn't put it inside another one.
			if (StaticMeshComponent->IsRenderStateCreated())
			{
				// Detach all instances of this static mesh from the scene.
				FComponentReregisterContext ComponentReregisterContext(StaticMeshComponent);

				for (int32 LODIndex = 1; LODIndex < StaticMeshComponent->LODData.Num(); ++LODIndex)
				{
					StaticMeshComponent->RemoveInstanceVertexColorsFromLOD(LODIndex);
				}
			}
			else
			{
				for (int32 LODIndex = 1; LODIndex < StaticMeshComponent->LODData.Num(); ++LODIndex)
				{
					StaticMeshComponent->RemoveInstanceVertexColorsFromLOD(LODIndex);
				}
			}
		}
	}
}
