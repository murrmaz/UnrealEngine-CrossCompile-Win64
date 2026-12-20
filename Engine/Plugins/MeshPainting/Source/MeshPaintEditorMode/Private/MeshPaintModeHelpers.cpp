// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintModeHelpers.h"

#include "Components/StaticMeshComponent.h"
#include "EditorViewportClient.h"
#include "ImportVertexColorOptions.h"
#include "InteractiveToolManager.h"
#include "MeshPaintMode.h"
#include "MeshPaintSharedAssetSave.h"
#include "MeshPaintStrokeToolBase.h"
#include "MeshPaintTextureBake.h"
#include "MeshPaintTextureData.h"
#include "MeshPaintVertexColorImport.h"
#include "MeshPaintVertexColorImportDialog.h"
#include "MeshPaintVertexColorTransfer.h"
#include "MeshPaintVertexColors.h"
#include "MeshPaintViewportSettings.h"
#include "MeshVertexStrokeTool.h"
#include "SceneView.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshPaintModeHelpers)

// Every member is deprecated until the subsystem is removed.
PRAGMA_DISABLE_DEPRECATION_WARNINGS

void UMeshPaintModeSubsystem::SetViewportColorMode(EMeshPaintDataColorViewMode InColorViewMode, FEditorViewportClient* InViewportClient, UInteractiveTool const* InActiveTool)
{
	UE::MeshPaintEditorMode::SetViewportColorMode(InColorViewMode, InViewportClient, InActiveTool);
}

void UMeshPaintModeSubsystem::SetViewportColorMode(EMeshPaintActiveMode ActiveMode, EMeshPaintDataColorViewMode ColorViewMode, FEditorViewportClient* ViewportClient, UInteractiveTool const* ActiveTool)
{
	SetViewportColorMode(ColorViewMode, ViewportClient, ActiveTool);
}

void UMeshPaintModeSubsystem::SetRealtimeViewport(FEditorViewportClient* ViewportClient, bool bRealtime)
{
	UE::MeshPaintEditorMode::SetRealtimeViewport(ViewportClient, bRealtime);
}

void UMeshPaintModeSubsystem::ImportVertexColorsFromTexture(UMeshComponent* MeshComponent)
{
	UE::MeshPaintEditorMode::ImportVertexColorsFromTextureWithDialog(MeshComponent);
}

void UMeshPaintModeSubsystem::ImportVertexColorsFromMeshPaintTexture(UMeshComponent* MeshComponent)
{
	UE::MeshPaintingCore::ImportVertexColorsFromMeshPaintTexture(*MeshComponent);
}

void UMeshPaintModeSubsystem::ImportMeshPaintTextureFromVertexColors(UMeshComponent* MeshComponent)
{
	UE::MeshPaintEditorMode::BakeVertexColorsToMeshPaintTexture(MeshComponent);
}

void UMeshPaintModeSubsystem::ImportVertexColorsToSkeletalMesh(USkeletalMesh* SkeletalMesh, const UImportVertexColorOptions* Options, UTexture2D* Texture)
{
	checkf(SkeletalMesh && Options && Texture, TEXT("Invalid ptr"));
	UE::MeshPaintingCore::ImportVertexColorsToSkeletalMesh(*SkeletalMesh, UE::MeshPaintEditorMode::MakeVertexColorImportParams(*Options), *Texture);
}

bool UMeshPaintModeSubsystem::RetrieveViewportPaintRays(const FSceneView* View, FViewport* Viewport, FPrimitiveDrawInterface* PDI, TArray<FPaintRay>& OutPaintRays)
{
	checkf(View && Viewport && PDI, TEXT("Invalid Viewport data"));
	FEditorViewportClient* ViewportClient = (FEditorViewportClient*)Viewport->GetClient();
	checkf(ViewportClient != nullptr, TEXT("Unable to retrieve viewport client"));

	if (ViewportClient->IsPerspective())
	{
		{
			// Else we're painting with mouse
			// Make sure the cursor is visible OR we're flood filling.  No point drawing a paint cue when there's no cursor.
			if (Viewport->IsCursorVisible())
			{
				if (!PDI->IsHitTesting())
				{
					// Grab the mouse cursor position
					FIntPoint MousePosition;
					Viewport->GetMousePos(MousePosition);

					// Is the mouse currently over the viewport? or flood filling
					if ((MousePosition.X >= 0 && MousePosition.Y >= 0 && MousePosition.X < (int32)Viewport->GetSizeXY().X && MousePosition.Y < (int32)Viewport->GetSizeXY().Y))
					{
						// Compute a world space ray from the screen space mouse coordinates
						FViewportCursorLocation MouseViewportRay(View, ViewportClient, MousePosition.X, MousePosition.Y);

						FPaintRay& NewPaintRay = *new(OutPaintRays) FPaintRay();
						NewPaintRay.CameraLocation = View->ViewMatrices.GetViewOrigin();
						NewPaintRay.RayStart = MouseViewportRay.GetOrigin();
						NewPaintRay.RayDirection = MouseViewportRay.GetDirection();
						NewPaintRay.ViewportInteractor = nullptr;
					}
				}
			}
		}
	}

	return false;
}

void UMeshPaintModeSubsystem::ImportVertexColorsToStaticMesh(UStaticMesh* StaticMesh, const UImportVertexColorOptions* Options, UTexture2D* Texture)
{
	checkf(StaticMesh && Options && Texture, TEXT("Invalid ptr"));
	UE::MeshPaintingCore::ImportVertexColorsToStaticMesh(*StaticMesh, UE::MeshPaintEditorMode::MakeVertexColorImportParams(*Options), *Texture);
}

void UMeshPaintModeSubsystem::ImportVertexColorsToStaticMeshComponent(UStaticMeshComponent* StaticMeshComponent, const UImportVertexColorOptions* Options, UTexture2D* Texture)
{
	checkf(StaticMeshComponent && Options && Texture, TEXT("Invalid ptr"));
	UE::MeshPaintingCore::ImportVertexColorsToStaticMeshComponent(*StaticMeshComponent, UE::MeshPaintEditorMode::MakeVertexColorImportParams(*Options), *Texture);
}

void UMeshPaintModeSubsystem::PropagateVertexColors(const TArray<UStaticMeshComponent *> StaticMeshComponents)
{
	UE::MeshPaintingCore::PropagateVertexColorsToAsset(StaticMeshComponents);
}

bool UMeshPaintModeSubsystem::CanPropagateVertexColors(TArray<UStaticMeshComponent*>& StaticMeshComponents, TArray<UStaticMesh*>& StaticMeshes, int32 NumInstanceVertexColorBytes)
{
	UMeshPaintMode* MeshPaintMode = UMeshPaintMode::GetMeshPaintMode();
	if (MeshPaintMode == nullptr || MeshPaintMode->GetToolManager() == nullptr)
	{
		return false;
	}

	int32 PaintLODIndex = 0;
	if (UMeshVertexStrokeToolBase const* VertexStrokeTool = Cast<UMeshVertexStrokeToolBase>(MeshPaintMode->GetToolManager()->GetActiveTool(EToolSide::Left)))
	{
		PaintLODIndex = VertexStrokeTool->GetPaintLODIndex();
	}
	return UE::MeshPaintingCore::CanPropagateVertexColorsToAsset(StaticMeshComponents, PaintLODIndex);
}

void UMeshPaintModeSubsystem::CopyVertexColors(const TArray<UStaticMeshComponent *> StaticMeshComponents, TArray<FPerComponentVertexColorData>& CopiedVertexColors)
{
	UE::MeshPaintingCore::CopyVertexColors(StaticMeshComponents, CopiedVertexColors);
}

bool UMeshPaintModeSubsystem::CanCopyInstanceVertexColors(const TArray<UStaticMeshComponent*>& StaticMeshComponents, int32 PaintingMeshLODIndex)
{
	return UE::MeshPaintingCore::CanCopyInstanceVertexColors(StaticMeshComponents, PaintingMeshLODIndex);
}

void UMeshPaintModeSubsystem::PasteVertexColors(const TArray<UStaticMeshComponent*>& StaticMeshComponents, TArray<FPerComponentVertexColorData>& CopiedColorsByComponent)
{
	UE::MeshPaintingCore::PasteVertexColors(StaticMeshComponents, CopiedColorsByComponent);
}

bool UMeshPaintModeSubsystem::CanPasteInstanceVertexColors(const TArray<UStaticMeshComponent*>& StaticMeshComponents, const TArray<FPerComponentVertexColorData>& CopiedColorsByComponent)
{
	return UE::MeshPaintingCore::CanPasteInstanceVertexColors(StaticMeshComponents, CopiedColorsByComponent);
}

void UMeshPaintModeSubsystem::RemovePerLODColors(const TArray<UMeshComponent*>& PaintableComponents)
{
	UE::MeshPaintingCore::RemovePerLODColors(PaintableComponents);
}

bool UMeshPaintModeSubsystem::CanFixTextureColors(const TArray<UMeshComponent*>& Components)
{
	return UE::MeshPaintingCore::CanFixTextureColors(Components);
}

void UMeshPaintModeSubsystem::FixTextureColors(const TArray<UMeshComponent*>& Components)
{
	UE::MeshPaintingCore::FixTextureColors(Components);
}

void UMeshPaintModeSubsystem::SwapColors()
{
	UMeshPaintMode* MeshPaintMode = UMeshPaintMode::GetMeshPaintMode();
	UMeshPaintStrokeToolBase* StrokeTool = MeshPaintMode != nullptr ? Cast<UMeshPaintStrokeToolBase>(MeshPaintMode->GetToolManager()->GetActiveTool(EToolSide::Left)) : nullptr;
	if (StrokeTool != nullptr && StrokeTool->CanSwapColors())
	{
		StrokeTool->SwapColors();
	}
}

void UMeshPaintModeSubsystem::SaveMeshPaintTextureToSharedAsset(UStaticMeshComponent* StaticMeshComponent)
{
	UE::MeshPaintEditorMode::SaveMeshPaintTextureToSharedAsset(StaticMeshComponent);
}

PRAGMA_ENABLE_DEPRECATION_WARNINGS
