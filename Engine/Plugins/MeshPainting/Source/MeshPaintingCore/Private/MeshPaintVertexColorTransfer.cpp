// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintVertexColorTransfer.h"

#include "ComponentReregisterContext.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "Engine/Texture.h"
#include "MeshDescription.h"
#include "MeshPaintMeshQueries.h"
#include "MeshPaintVertexColors.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshBuild/StaticMeshBuildEvents.h"
#include "StaticMeshComponentLODInfo.h"
#include "StaticMeshEditorData.h"
#include "StaticMeshResources.h"
#include "UObject/Package.h"

#if WITH_EDITORONLY_DATA
#include "RenderCooker/TextureBuildData.h"
#endif

namespace UE::MeshPaintingCore
{
	FMeshPaintClipboard& GetMeshPaintClipboard()
	{
		check(IsInGameThread());
		static FMeshPaintClipboard Clipboard;
		return Clipboard;
	}

	void CopyTextureToClipboard(UTexture& InTexture)
	{
		InTexture.GetPartial<FTextureBuildData>().Source.GetMipImage(GetMeshPaintClipboard().Texture, 0);
	}

	bool PropagateColorsToRawMesh(UStaticMesh& InOutStaticMesh, const int32 InLODIndex, FStaticMeshComponentLODInfo& InOutComponentLODInfo)
	{
		UStaticMesh* StaticMesh = &InOutStaticMesh;
		const int32 LODIndex = InLODIndex;
		FStaticMeshComponentLODInfo& ComponentLODInfo = InOutComponentLODInfo;

		if (!ComponentLODInfo.OverrideVertexColors ||
			!StaticMesh->GetPartial<FStaticMeshEditorData>().IsSourceModelValid(LODIndex) ||
			!StaticMesh->GetRenderData() ||
			!StaticMesh->GetRenderData()->LODResources.IsValidIndex(LODIndex) ||
			StaticMesh->GetOutermost()->bIsCookedForEditor)
		{
			return false;
		}

		bool bPropagatedColors = false;
		FStaticMeshSourceModel& SrcModel = StaticMesh->GetPartial<FStaticMeshEditorData>().GetSourceModel(LODIndex);
		FStaticMeshRenderData& RenderData = *StaticMesh->GetRenderData();
		FStaticMeshLODResources& RenderModel = RenderData.LODResources[LODIndex];
		FColorVertexBuffer& ColorVertexBuffer = *ComponentLODInfo.OverrideVertexColors;

		FMeshDescription* MeshDescription = StaticMesh->GetPartial<FStaticMeshEditorData>().GetMeshDescription(LODIndex);

		if (MeshDescription == nullptr)
		{
			return false;
		}

		// Use the wedge map if it is available as it is lossless.
		const TArray<int32>& WedgeMap = RenderData.LODEditorData[LODIndex].WedgeMap;
		if (WedgeMap.Num() > 0 && ColorVertexBuffer.GetNumVertices() == RenderModel.GetNumVertices() && WedgeMap.Num() == MeshDescription->VertexInstances().Num())
		{
			FStaticMeshAttributes Attributes(*MeshDescription);
			TVertexInstanceAttributesRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();

			int32 VertexInstanceIndex = 0;
			for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
			{
				FLinearColor WedgeColor = FLinearColor::White;
				int32 Index = WedgeMap[VertexInstanceIndex];
				if (Index != INDEX_NONE)
				{
					WedgeColor = FLinearColor(ColorVertexBuffer.VertexColor(Index));
				}
				Colors[VertexInstanceID] = WedgeColor;
				VertexInstanceIndex++;
			}
			StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(LODIndex);
			bPropagatedColors = true;
		}
		else // Fall back to mapping based on position.
		{
			// If there's no raw mesh data, don't try to do any fixup here
			if (ComponentLODInfo.OverrideVertexColors == nullptr)
			{
				return false;
			}

			FStaticMeshAttributes Attributes(*MeshDescription);

			TVertexInstanceAttributesRef<FVector4f> Colors = Attributes.GetVertexInstanceColors();
			TVertexAttributesConstRef<FVector3f> VertexPositions = Attributes.GetVertexPositions();
			TArray<FColor> NewVertexColors;
			FPositionVertexBuffer TempPositionVertexBuffer;
			int32 NumVertex = MeshDescription->Vertices().Num();
			TArray<FVector3f> VertexPositionsDup;
			VertexPositionsDup.AddZeroed(NumVertex);
			int32 VertexIndex = 0;
			for (const FVertexID VertexID : MeshDescription->Vertices().GetElementIDs())
			{
				VertexPositionsDup[VertexIndex++] = VertexPositions[VertexID];
			}
			TempPositionVertexBuffer.Init(VertexPositionsDup);
			RemapPaintedVertexColors(
				ComponentLODInfo.PaintedVertices,
				ComponentLODInfo.OverrideVertexColors,
				RenderModel.VertexBuffers.PositionVertexBuffer,
				RenderModel.VertexBuffers.StaticMeshVertexBuffer,
				TempPositionVertexBuffer,
				/*OptionalVertexBuffer=*/ nullptr,
				NewVertexColors
			);
			if (NewVertexColors.Num() == NumVertex)
			{
				for (const FVertexInstanceID VertexInstanceID : MeshDescription->VertexInstances().GetElementIDs())
				{
					const FVertexID VertexID = MeshDescription->GetVertexInstanceVertex(VertexInstanceID);
					Colors[VertexInstanceID] = FLinearColor(NewVertexColors[VertexID.GetValue()]);
				}
				StaticMesh->GetPartial<FStaticMeshEditorData>().CommitMeshDescription(LODIndex);
				bPropagatedColors = true;
			}
		}
		return bPropagatedColors;
	}

	void PropagateVertexColorsToAsset(TConstArrayView<UStaticMeshComponent*> InComponents)
	{
		TUniquePtr< FComponentReregisterContext > ComponentReregisterContext;
		for (UStaticMeshComponent* Component : InComponents)
		{
			checkf(Component != nullptr, TEXT("Invalid Static Mesh Component"));
			UStaticMesh* Mesh = Component->GetStaticMesh();
			if (Mesh == nullptr)
			{
				continue;
			}

			// Per component, so a component whose colors didn't reach its mesh keeps them.
			bool SomePaintWasPropagated = false;
			for (int32 LODIndex = 0; LODIndex < Mesh->GetRenderData()->LODResources.Num(); LODIndex++)
			{
				// Will not be guaranteed to match render data as user can paint to a specific LOD index
				if (Component->LODData.IsValidIndex(LODIndex))
				{
					FStaticMeshComponentLODInfo& InstanceMeshLODInfo = Component->LODData[LODIndex];
					if (InstanceMeshLODInfo.OverrideVertexColors)
					{
						Mesh->Modify();
						// Try using the mapping generated when building the mesh.
						if (PropagateColorsToRawMesh(*Mesh, LODIndex, InstanceMeshLODInfo))
						{
							SomePaintWasPropagated = true;
						}
					}
				}
			}

			if (SomePaintWasPropagated)
			{
				ComponentReregisterContext = MakeUnique<FComponentReregisterContext>(Component);
				RemoveComponentInstanceVertexColors(*Component);
				Mesh->Build();
			}
		}
	}

	bool CanPropagateVertexColorsToAsset(TConstArrayView<UStaticMeshComponent*> InComponents, const int32 InPaintLODIndex)
	{
		TArray<UStaticMesh*> StaticMeshes;
		int32 NumInstanceVertexColorBytes = 0;
		for (const UStaticMeshComponent* Component : InComponents)
		{
			UStaticMesh* StaticMesh = Component->GetStaticMesh();
			if (StaticMesh != nullptr)
			{
				// Components painting to the same static mesh, or a cooked static mesh asset, can't propagate.
				if (StaticMeshes.Contains(StaticMesh) || StaticMesh->GetOutermost()->bIsCookedForEditor)
				{
					return false;
				}
				StaticMeshes.Add(StaticMesh);
			}

			NumInstanceVertexColorBytes += GetInstanceColorDataBytes(*Component, InPaintLODIndex);
		}

		return NumInstanceVertexColorBytes > 0;
	}

	void CopyVertexColors(TConstArrayView<UStaticMeshComponent*> InComponents, TArray<FPerComponentVertexColorData>& OutCopiedColors)
	{
		for (UStaticMeshComponent* Component : InComponents)
		{
			/** Make sure we have valid data to copy from */
			checkf(Component != nullptr, TEXT("Invalid Static Mesh Component"));
			const UStaticMesh* StaticMesh = Component->GetStaticMesh();
			if (!ensure(StaticMesh != nullptr))
			{
				continue;
			}

			// Create copy structure instance for this mesh
			FPerComponentVertexColorData ComponentData(StaticMesh, Component->GetBlueprintCreatedComponentIndex());
			const int32 NumLODs = StaticMesh->GetNumLODs();
			ComponentData.PerLODVertexColorData.AddDefaulted(NumLODs);

			// Retrieve and store vertex colors for each LOD in the mesh
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				FPerLODVertexColorData& LODData = ComponentData.PerLODVertexColorData[LODIndex];

				TArray<FColor> ColorData;
				if (Component->LODData.IsValidIndex(LODIndex) && (Component->LODData[LODIndex].OverrideVertexColors != nullptr))
				{
					ColorData = GetInstanceColorDataForLOD(*Component, LODIndex);
				}
				else
				{
					ColorData = GetColorDataForLOD(*StaticMesh, LODIndex);
				}
				const TArray<FVector> VertexData = GetVerticesForLOD(*StaticMesh, LODIndex);

				const bool bValidColorData = VertexData.Num() == ColorData.Num();
				for (int32 VertexIndex = 0; VertexIndex < VertexData.Num(); ++VertexIndex)
				{
					const FColor& Color = bValidColorData ? ColorData[VertexIndex] : FColor::White;
					LODData.ColorsByIndex.Add(Color);
					LODData.ColorsByPosition.Add(VertexData[VertexIndex], Color);
				}
			}

			OutCopiedColors.Add(ComponentData);
		}
	}

	bool CanCopyInstanceVertexColors(TConstArrayView<UStaticMeshComponent*> InComponents, const int32 InPaintLODIndex)
	{
		// Ensure that the selection does not contain two components which point to identical meshes
		TArray<const UStaticMesh*> ContainedMeshes;
		for (UStaticMeshComponent* Component : InComponents)
		{
			checkf(Component != nullptr, TEXT("Invalid Static Mesh Component"));
			const UStaticMesh* StaticMesh = Component->GetStaticMesh();
			if (StaticMesh == nullptr)
			{
				continue;
			}
			if (ContainedMeshes.Contains(StaticMesh))
			{
				return false;
			}
			ContainedMeshes.Add(StaticMesh);
		}

		// Retrieve per instance vertex color information (only valid if the component contains actual instance vertex colors)
		for (UStaticMeshComponent* Component : InComponents)
		{
			if (Component->GetStaticMesh() != nullptr && Component->GetStaticMesh()->GetNumLODs() > InPaintLODIndex)
			{
				if (GetVertexColorBufferSize(*Component, InPaintLODIndex, true) > 0)
				{
					return true;
				}
			}
		}
		return false;
	}

	void PasteVertexColors(TConstArrayView<UStaticMeshComponent*> InComponents, TConstArrayView<FPerComponentVertexColorData> InCopiedColors)
	{
		for (UStaticMeshComponent* Component : InComponents)
		{
			checkf(Component != nullptr, TEXT("Invalid Static Mesh Component"));
			UStaticMesh* Mesh = Component->GetStaticMesh();
			if (Mesh == nullptr || Mesh->GetNumLODs() <= 0)
			{
				continue;
			}

			// See if there is a valid instance of copied vertex colors for this mesh
			const int32 BlueprintCreatedComponentIndex = Component->GetBlueprintCreatedComponentIndex();
			const FPerComponentVertexColorData* PasteColors = InCopiedColors.FindByPredicate([=](const FPerComponentVertexColorData& ComponentData)
			{
				return (ComponentData.OriginalMesh.Get() == Mesh && ComponentData.ComponentIndex == BlueprintCreatedComponentIndex);
			});
			if (PasteColors == nullptr)
			{
				continue;
			}

			FComponentReregisterContext ComponentReregisterContext(Component);

			const int32 NumLods = Mesh->GetNumLODs();
			Component->SetFlags(RF_Transactional);
			Component->Modify();
			Component->SetLODDataCount(NumLods, NumLods);
			/** Remove all vertex colors before we paste in new ones */
			RemoveComponentInstanceVertexColors(*Component);

			/** Try and apply copied vertex colors for each LOD in the mesh */
			for (int32 LODIndex = 0; LODIndex < NumLods; ++LODIndex)
			{
				FStaticMeshLODResources& LodRenderData = Mesh->GetRenderData()->LODResources[LODIndex];

				const int32 NumLodsInCopyBuffer = PasteColors->PerLODVertexColorData.Num();
				if (LODIndex >= NumLodsInCopyBuffer)
				{
					// no corresponding LOD in color paste buffer CopiedColorsByLOD
					// create array of all white verts
					FillInstanceColorDataForLOD(*Component, LODIndex, FColor::White, FColor::White);
					continue;
				}

				FPerLODVertexColorData const& LODData = PasteColors->PerLODVertexColorData[LODIndex];
				const int32 NumLODVertices = LodRenderData.GetNumVertices();
				if (NumLODVertices == LODData.ColorsByIndex.Num())
				{
					SetInstanceColorDataForLOD(*Component, LODIndex, LODData.ColorsByIndex);
					continue;
				}

				// verts counts mismatch - build translation/fixup list of colors in ReOrderedColors
				TArray<FColor> PositionMatchedColors;
				PositionMatchedColors.Empty(NumLODVertices);

				for (int32 VertexIndex = 0; VertexIndex < NumLODVertices; ++VertexIndex)
				{
					// Search for color matching this vertex position otherwise fill it with white
					const FVector& Vertex = (FVector)LodRenderData.VertexBuffers.PositionVertexBuffer.VertexPosition(VertexIndex);
					const FColor* FoundColor = LODData.ColorsByPosition.Find(Vertex);
					PositionMatchedColors.Add(FoundColor ? *FoundColor : FColor::White);
				}

				SetInstanceColorDataForLOD(*Component, LODIndex, PositionMatchedColors);
			}

			/** Update cached paint data on static mesh component and update DDC key */
			Component->CachePaintedDataIfNecessary();
			Component->StaticMeshDerivedDataKey = Mesh->GetPartial<FStaticMeshBuildEvents>().GetRenderDataDerivedDataKey();
		}
	}

	bool CanPasteInstanceVertexColors(TConstArrayView<UStaticMeshComponent*> InComponents, TConstArrayView<FPerComponentVertexColorData> InCopiedColors)
	{
		/** Make sure we have copied vertex color data which matches at least mesh component in the current selection */
		for (UStaticMeshComponent* Component : InComponents)
		{
			checkf(Component != nullptr, TEXT("Invalid Static Mesh Component"));
			UStaticMesh* Mesh = Component->GetStaticMesh();
			if (Mesh == nullptr || Mesh->GetNumLODs() <= 0)
			{
				continue;
			}

			// See if there is a valid instance of copied vertex colors for this mesh
			const int32 BlueprintCreatedComponentIndex = Component->GetBlueprintCreatedComponentIndex();
			const bool bFound = InCopiedColors.ContainsByPredicate([=](const FPerComponentVertexColorData& ComponentData)
			{
				return (ComponentData.OriginalMesh.Get() == Mesh && ComponentData.ComponentIndex == BlueprintCreatedComponentIndex);
			});
			if (bFound)
			{
				return true;
			}
		}
		return false;
	}
}
