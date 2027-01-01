// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintHelpers.h"

#include "ComponentReregisterContext.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Engine/Texture2D.h"
#include "IMeshPaintComponentAdapter.h"
#include "InteractiveTool.h"
#include "MeshPaintMeshQueries.h"
#include "MeshPaintSelection.h"
#include "MeshPaintTextureWeights.h"
#include "MeshPaintTextureData.h"
#include "MeshPaintVertexColorImport.h"
#include "MeshPaintVertexColorTransfer.h"
#include "MeshPaintVertexColors.h"
#include "MeshPaintSkeletalMeshPropagation.h"
#include "MeshPaintingToolsetTypes.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkinnedMeshComponentScopes.h"
#include "StaticMeshAttributes.h"
#include "StaticMeshComponentLODInfo.h"
#include "UObject/UObjectIterator.h"
#include "VT/MeshPaintVirtualTexture.h"

#if WITH_EDITORONLY_DATA
#include "RenderCooker/TextureBuildData.h"
#endif

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshPaintHelpers)

// Every member is deprecated until the subsystem is removed.
PRAGMA_DISABLE_DEPRECATION_WARNINGS

UMeshPaintingSubsystem::UMeshPaintingSubsystem()
	: bNeedsRecache(true)
{
}

bool UMeshPaintingSubsystem::HasPaintableMesh(UActorComponent* Component)
{
	return Cast<UMeshComponent>(Component) != nullptr;
}

void UMeshPaintingSubsystem::RemoveInstanceVertexColors(UObject* Obj)
{
	// Currently only static mesh component supports per instance vertex colors so only need to retrieve those and remove colors
	AActor* Actor = Cast<AActor>(Obj);
	if (Actor != nullptr)
	{
		TArray<UStaticMeshComponent*> StaticMeshComponents;
		Actor->GetComponents(StaticMeshComponents);
		for (const auto& StaticMeshComponent : StaticMeshComponents)
		{
			if (StaticMeshComponent != nullptr)
			{
				UMeshPaintingSubsystem::RemoveComponentInstanceVertexColors(StaticMeshComponent);
			}
		}
	}
}

void UMeshPaintingSubsystem::RemoveComponentInstanceVertexColors(UStaticMeshComponent* StaticMeshComponent)
{
	if (StaticMeshComponent != nullptr)
	{
		UE::MeshPaintingCore::RemoveComponentInstanceVertexColors(*StaticMeshComponent);
	}
}

UTexture* UMeshPaintingSubsystem::CreateMeshPaintTexture(UObject* Outer,  uint32 TextureSize)
{
	const uint32 AlignedTextureSize = MeshPaintVirtualTexture::GetAlignedTextureSize(TextureSize);
	const uint32 TextureNumMips = FMath::FloorLog2(AlignedTextureSize) + 1;

	UMeshPaintVirtualTexture* NewTexture = NewObject<UMeshPaintVirtualTexture>(Outer);
	NewTexture->GetPartial<FTextureBuildData>().Source.Init(AlignedTextureSize, AlignedTextureSize, 1, TextureNumMips, TSF_BGRA8);
	NewTexture->UpdateResource();

	return NewTexture;
}

void UMeshPaintingSubsystem::CreateComponentMeshPaintTexture(UStaticMeshComponent* StaticMeshComponent)
{
	UE::MeshPaintingCore::CreateComponentMeshPaintTexture(StaticMeshComponent);
}

void UMeshPaintingSubsystem::CreateComponentMeshPaintTexture(UStaticMeshComponent* StaticMeshComponent, FImageView const& InImage)
{
	if (StaticMeshComponent != nullptr)
	{
		UE::MeshPaintingCore::CreateComponentMeshPaintTexture(*StaticMeshComponent, InImage);
	}
}

void UMeshPaintingSubsystem::RemoveComponentMeshPaintTexture(UStaticMeshComponent* StaticMeshComponent)
{
	if (StaticMeshComponent != nullptr)
	{
		UE::MeshPaintingCore::RemoveComponentMeshPaintTexture(*StaticMeshComponent);
	}
}

bool UMeshPaintingSubsystem::PropagateColorsToRawMesh(UStaticMesh* StaticMesh, int32 LODIndex, FStaticMeshComponentLODInfo& ComponentLODInfo)
{
	return (StaticMesh != nullptr) && UE::MeshPaintingCore::PropagateColorsToRawMesh(*StaticMesh, LODIndex, ComponentLODInfo);
}

FLinearColor UMeshPaintingSubsystem::GenerateColorForTextureWeight(const int32 NumWeights, const int32 WeightIndex)
{
	return UE::MeshPaintingToolset::GenerateColorForTextureWeight(NumWeights, WeightIndex);
}

uint32 UMeshPaintingSubsystem::GetVertexColorBufferSize(UMeshComponent* MeshComponent, int32 LODIndex, bool bInstance)
{
	checkf(MeshComponent != nullptr, TEXT("Invalid static mesh component ptr"));
	return UE::MeshPaintingCore::GetVertexColorBufferSize(*MeshComponent, LODIndex, bInstance);
}

uint32 UMeshPaintingSubsystem::GetMeshPaintTextureResourceSize(UMeshComponent* MeshComponent)
{
	return UE::MeshPaintingCore::GetMeshPaintTextureResourceSize(*MeshComponent);
}

int32 UMeshPaintingSubsystem::GetMeshPaintTextureAssetUsageCount(UTexture const* InAsset)
{
	return (InAsset != nullptr) ? UE::MeshPaintingCore::GetMeshPaintTextureAssetUsageCount(*InAsset) : 0;
}

TArray<FVector> UMeshPaintingSubsystem::GetVerticesForLOD( const UStaticMesh* StaticMesh, int32 LODIndex)
{
	checkf(StaticMesh != nullptr, TEXT("Invalid static mesh ptr"));
	return UE::MeshPaintingCore::GetVerticesForLOD(*StaticMesh, LODIndex);
}

TArray<FColor> UMeshPaintingSubsystem::GetColorDataForLOD( const UStaticMesh* StaticMesh, int32 LODIndex)
{
	checkf(StaticMesh != nullptr, TEXT("Invalid static mesh ptr"));
	return UE::MeshPaintingCore::GetColorDataForLOD(*StaticMesh, LODIndex);
}

TArray<FColor> UMeshPaintingSubsystem::GetInstanceColorDataForLOD(const UStaticMeshComponent* MeshComponent, int32 LODIndex)
{
	checkf(MeshComponent != nullptr, TEXT("Invalid static mesh component ptr"));
	return UE::MeshPaintingCore::GetInstanceColorDataForLOD(*MeshComponent, LODIndex);
}

void UMeshPaintingSubsystem::SetInstanceColorDataForLOD(UStaticMeshComponent* MeshComponent, int32 LODIndex, const TArray<FColor>& Colors)
{
	checkf(MeshComponent != nullptr, TEXT("Invalid static mesh component ptr"));
	UE::MeshPaintingCore::SetInstanceColorDataForLOD(*MeshComponent, LODIndex, Colors);
}

void UMeshPaintingSubsystem::SetInstanceColorDataForLOD(UStaticMeshComponent* MeshComponent, int32 LODIndex, const FColor FillColor, const FColor MaskColor )
{
	checkf(MeshComponent != nullptr, TEXT("Invalid static mesh component ptr"));
	UE::MeshPaintingCore::FillInstanceColorDataForLOD(*MeshComponent, LODIndex, FillColor, MaskColor);
}

void UMeshPaintingSubsystem::FillStaticMeshVertexColors(UStaticMeshComponent* MeshComponent, int32 LODIndex, const FColor FillColor, const FColor MaskColor)
{
	UStaticMesh* Mesh = MeshComponent->GetStaticMesh();
	if (Mesh)
	{
		const int32 NumLODs = Mesh->GetNumLODs();
		if (LODIndex < NumLODs)
		{
			if (LODIndex == -1)
			{
				for (LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
				{
					UMeshPaintingSubsystem::SetInstanceColorDataForLOD(MeshComponent, LODIndex, FillColor, MaskColor);
				}
			}
			else
			{
				UMeshPaintingSubsystem::SetInstanceColorDataForLOD(MeshComponent, LODIndex, FillColor, MaskColor);
			}
		}
	}
}

void UMeshPaintingSubsystem::FillSkeletalMeshVertexColors(USkeletalMeshComponent* MeshComponent, int32 LODIndex, const FColor FillColor, const FColor MaskColor)
{
	TUniquePtr< FSkinnedMeshComponentRecreateRenderStateContext > RecreateRenderStateContext;
	USkeletalMesh* Mesh = MeshComponent->GetSkeletalMeshAsset();
	if (Mesh)
	{
		// Dirty the mesh
		Mesh->SetFlags(RF_Transactional);
		Mesh->Modify();
		Mesh->SetHasVertexColors(true);
		Mesh->SetVertexColorGuid(FGuid::NewGuid());

		// Release the static mesh's resources.
		Mesh->ReleaseResources();

		// Flush the resource release commands to the rendering thread to ensure that the build doesn't occur while a resource is still
		// allocated, and potentially accessing the UStaticMesh.
		Mesh->ReleaseResourcesFence.Wait();

		const int32 NumLODs = Mesh->GetLODNum();
		if (NumLODs > 0)
		{
			RecreateRenderStateContext = MakeUnique<FSkinnedMeshComponentRecreateRenderStateContext>(Mesh);
			// TODO: Apply to LODIndex only (or all if set to -1). This requires some extra refactoring
			// because currently all LOD data is being released above.
			for (LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				UMeshPaintingSubsystem::SetColorDataForLOD(Mesh, LODIndex, FillColor, MaskColor);
				UE::MeshPaintingCore::PropagateVertexPaintToSkeletalMesh(Mesh, LODIndex);
			}
			Mesh->InitResources();
		}
	}
}

void UMeshPaintingSubsystem::SetColorDataForLOD(USkeletalMesh* SkeletalMesh, int32 LODIndex, const FColor FillColor, const FColor MaskColor )
{
	checkf(SkeletalMesh != nullptr, TEXT("Invalid Skeletal Mesh Ptr"));
	FSkeletalMeshRenderData* Resource = SkeletalMesh->GetResourceForRendering();
	if (Resource && Resource->LODRenderData.IsValidIndex(LODIndex))
	{
		FSkeletalMeshLODRenderData& LODData = Resource->LODRenderData[LODIndex];

		if (MaskColor == FColor::White)
		{
			LODData.StaticVertexBuffers.ColorVertexBuffer.InitFromSingleColor(FillColor, LODData.GetNumVertices());
		}
		else
		{
			/** If there is an actual mask apply it to Fill Color when changing the per-vertex color */
			const uint32 NumVertices = LODData.StaticVertexBuffers.ColorVertexBuffer.GetNumVertices();
			for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
			{
				ApplyFillWithMask(LODData.StaticVertexBuffers.ColorVertexBuffer.VertexColor(VertexIndex), MaskColor, FillColor);
			}
		}

		BeginInitResource(&LODData.StaticVertexBuffers.ColorVertexBuffer);
	}	

	checkf(SkeletalMesh->GetImportedModel()->LODModels.IsValidIndex(LODIndex), TEXT("Invalid Imported Model index for vertex painting"));
	FSkeletalMeshLODModel& LODModel = SkeletalMesh->GetImportedModel()->LODModels[LODIndex];
	const uint32 NumVertices = LODModel.NumVertices;
	for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
	{
		int32 SectionIndex = INDEX_NONE;
		int32 SectionVertexIndex = INDEX_NONE;
		LODModel.GetSectionFromVertexIndex(VertexIndex, SectionIndex, SectionVertexIndex);
		/** If there is an actual mask apply it to Fill Color when changing the per-vertex color */
		ApplyFillWithMask(LODModel.Sections[SectionIndex].SoftVertices[SectionVertexIndex].Color, MaskColor, FillColor);
	}

	if (!SkeletalMesh->GetLODInfo(LODIndex)->bHasPerLODVertexColors)
	{
		SkeletalMesh->GetLODInfo(LODIndex)->bHasPerLODVertexColors = true;
	}
}

void UMeshPaintingSubsystem::ApplyFillWithMask(FColor& InOutColor, const FColor& MaskColor, const FColor& FillColor)
{
	UE::MeshPaintingCore::ApplyFillWithMask(InOutColor, MaskColor, FillColor);
}

/** The forced LOD of a component as its own setting has it: 0 for none, else the LOD index plus one. */
void UMeshPaintingSubsystem::ForceRenderMeshLOD(UMeshComponent* Component, int32 LODIndex)
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->ForceRenderMeshLOD(Component, LODIndex);
	}
}

void UMeshPaintingSubsystem::ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& GeometryInfo, UMeshComponent* InMeshComponent)
{
	UE::MeshPaintingCore::ApplyVertexColorsToAllLODs(GeometryInfo, InMeshComponent);
}

void UMeshPaintingSubsystem::ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& GeometryInfo, UStaticMeshComponent* StaticMeshComponent)
{
	UE::MeshPaintingCore::ApplyVertexColorsToAllLODs(GeometryInfo, StaticMeshComponent);
}

bool UMeshPaintingSubsystem::TryGetNumberOfLODs(const UMeshComponent* MeshComponent, int32& OutNumLODs)
{
	return (MeshComponent != nullptr) && UE::MeshPaintingCore::TryGetNumberOfLODs(*MeshComponent, OutNumLODs);
}

int32 UMeshPaintingSubsystem::GetNumberOfLODs(const UMeshComponent* MeshComponent)
{
	return (MeshComponent != nullptr) ? UE::MeshPaintingCore::GetNumberOfLODs(*MeshComponent) : 1;
}

int32 UMeshPaintingSubsystem::GetNumberOfUVs(const UMeshComponent* MeshComponent, int32 LODIndex) const
{
	return (MeshComponent != nullptr) ? UE::MeshPaintingCore::GetNumberOfUVs(*MeshComponent, LODIndex) : 0;
}

bool UMeshPaintingSubsystem::DoesMeshComponentContainPerLODColors(const UMeshComponent* MeshComponent)
{
	return (MeshComponent != nullptr) && UE::MeshPaintingCore::DoesMeshComponentContainPerLODColors(*MeshComponent);
}

void UMeshPaintingSubsystem::GetInstanceColorDataInfo(const UStaticMeshComponent* StaticMeshComponent, int32 LODIndex, int32& OutTotalInstanceVertexColorBytes)
{
	checkf(StaticMeshComponent, TEXT("Invalid StaticMeshComponent"));
	OutTotalInstanceVertexColorBytes = UE::MeshPaintingCore::GetInstanceColorDataBytes(*StaticMeshComponent, LODIndex);
}

FColor UMeshPaintingSubsystem::PickVertexColorFromTextureData(const uint8* MipData, const FVector2D& UVCoordinate, const UTexture2D* Texture, const FColor ColorMask)
{
	return UE::MeshPaintingCore::PickVertexColorFromTextureData(MipData, UVCoordinate, *Texture, ColorMask);
}

void UMeshPaintingSubsystem::ApplyVertexColorsToAllLODs(IMeshPaintComponentAdapter& GeometryInfo, USkeletalMeshComponent* SkeletalMeshComponent)
{
	UE::MeshPaintingCore::ApplyVertexColorsToAllLODs(GeometryInfo, SkeletalMeshComponent);
}

TSharedPtr<IMeshPaintComponentAdapter> UMeshPaintingSubsystem::GetAdapterForComponent(const UMeshComponent* InComponent) const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) ? Selection->GetAdapterForComponent(InComponent) : TSharedPtr<IMeshPaintComponentAdapter>{};
}

void UMeshPaintingSubsystem::AddToComponentToAdapterMap(const UMeshComponent* InComponent, const TSharedPtr<IMeshPaintComponentAdapter> InAdapter)
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->AddAdapter(InComponent, InAdapter);
	}
}

TArray<UMeshComponent*> UMeshPaintingSubsystem::GetSelectedMeshComponents() const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) ? Selection->GetSelectedComponents() : TArray<UMeshComponent*>();
}

void UMeshPaintingSubsystem::ClearSelectedMeshComponents()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->ClearSelectedComponents();
	}
}

void UMeshPaintingSubsystem::AddSelectedMeshComponents(const TArray<UMeshComponent*>& InComponents)
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->AddSelectedComponents(InComponents);
	}
}

TArray<UMeshComponent*> UMeshPaintingSubsystem::GetPaintableMeshComponents() const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) ? Selection->GetPaintableComponents() : TArray<UMeshComponent*>();
}

void UMeshPaintingSubsystem::AddPaintableMeshComponent(UMeshComponent* InComponent)
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->AddPaintableComponent(InComponent);
	}
}

void UMeshPaintingSubsystem::ClearPaintableMeshComponents()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->ClearPaintableComponents();
	}
}

void UMeshPaintingSubsystem::ResetState()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->Reset();
	}
}

void UMeshPaintingSubsystem::Refresh()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->Refresh();
	}
	bNeedsRecache = true;
}

bool UMeshPaintingSubsystem::FindHitResult(const FRay Ray, FHitResult& BestTraceResult)
{
	const FVector& Origin = Ray.Origin;
	const FVector& Direction = Ray.Direction;
	BestTraceResult.Distance = FLT_MAX;
	// Fire out a ray to see if there is a *selected* component under the mouse cursor that can be painted.
	{
		const FVector TraceStart(Origin);
		const FVector TraceEnd(Origin + Direction * HALF_WORLD_MAX);

		for (UMeshComponent* MeshComponent : GetPaintableMeshComponents())
		{
			TSharedPtr<IMeshPaintComponentAdapter> MeshAdapter = GetAdapterForComponent(MeshComponent);
			if (!MeshAdapter.IsValid())
			{
				continue;
			}

			// Ray trace
			FHitResult TraceHitResult(1.0f);

			if (MeshAdapter->LineTraceComponent(TraceHitResult, TraceStart, TraceEnd, FCollisionQueryParams(SCENE_QUERY_STAT(Paint), true)))
			{
				// Find the closest impact
				if ((BestTraceResult.GetComponent() == nullptr) || (TraceHitResult.Distance < BestTraceResult.Distance))
				{
					BestTraceResult = TraceHitResult;
				}
			}
		}
	}
	return BestTraceResult.Distance != FLT_MAX;
}

void UMeshPaintingSubsystem::UpdatePaintSupportState()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->UpdatePaintSupportState();
	}
}

bool UMeshPaintingSubsystem::SelectionContainsPerLODColors() const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) && Selection->ContainsPerLODColors();
}

void UMeshPaintingSubsystem::ClearSelectionLODColors()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->ClearPerLODColorsFlag();
	}
}

bool UMeshPaintingSubsystem::GetSelectionSupportsVertexPaint() const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) && Selection->SupportsVertexPaint();
}

bool UMeshPaintingSubsystem::GetSelectionSupportsTextureColorPaint() const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) && Selection->SupportsTextureColorPaint();
}

bool UMeshPaintingSubsystem::GetSelectionSupportsTextureAssetPaint() const
{
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive();
	return (Selection != nullptr) && Selection->SupportsTextureAssetPaint();
}

TArray<FPerComponentVertexColorData> UMeshPaintingSubsystem::GetCopiedColorsByComponent() const
{
	return UE::MeshPaintingCore::GetMeshPaintClipboard().VertexColors;
}

void UMeshPaintingSubsystem::SetCopiedColorsByComponent(TArray<FPerComponentVertexColorData>& InCopiedColors)
{
	UE::MeshPaintingCore::GetMeshPaintClipboard().VertexColors = InCopiedColors;
}

FImage const& UMeshPaintingSubsystem::GetCopiedTexture() const
{
	return UE::MeshPaintingCore::GetMeshPaintClipboard().Texture;
}

void UMeshPaintingSubsystem::SetCopiedTexture(UTexture* InTexture)
{
	if (InTexture != nullptr)
	{
		UE::MeshPaintingCore::CopyTextureToClipboard(*InTexture);
	}
}

void UMeshPaintingSubsystem::CacheSelectionData(const int32 PaintLODIndex, const int32 UVChannel)
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = UE::MeshPaintingToolset::FMeshPaintSelection::GetActive())
	{
		Selection->CacheSelectionData(PaintLODIndex);
		bNeedsRecache = false;
	}
}

FIntPoint UMeshPaintingSubsystem::GetMinMaxUVChannelsToPaint() const
{
	// For multiple selection take the value from the component with fewest UV channels.
	int32 MinNumUVs = INDEX_NONE;
	int32 MaxNumUVs = INDEX_NONE;
	for (UMeshComponent* MeshComponent : GetPaintableMeshComponents())
	{
		const int32 NumUVs = GetNumberOfUVs(MeshComponent, 0);
		MinNumUVs = MinNumUVs == INDEX_NONE ? NumUVs : FMath::Min(MinNumUVs, NumUVs);
		MaxNumUVs = MaxNumUVs == INDEX_NONE ? NumUVs : FMath::Max(MaxNumUVs, NumUVs);
	}

	MinNumUVs = MinNumUVs == INDEX_NONE ? 0 : MinNumUVs;
	MaxNumUVs = MaxNumUVs == INDEX_NONE ? 0 : MaxNumUVs;
	return FIntPoint(MinNumUVs, MaxNumUVs);
}

PRAGMA_ENABLE_DEPRECATION_WARNINGS
