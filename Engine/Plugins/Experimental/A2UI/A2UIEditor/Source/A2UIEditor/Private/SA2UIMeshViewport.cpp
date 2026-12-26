// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "SA2UIMeshViewport.h"

#include "AdvancedPreviewScene.h"
#include "AdvancedPreviewSceneMenus.h"
#include "Components/MeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "CoreGlobals.h"
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "Editor.h"
#include "Editor/UnrealEdEngine.h"
#include "EditorViewportClient.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "Framework/Commands/UICommandInfo.h"
#include "Framework/Commands/UICommandList.h"
#include "Internationalization/Text.h"
#include "MaterialEditorActions.h"
#include "Math/Box.h"
#include "Math/BoxSphereBounds.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialInterface.h"
#include "Math/Transform.h"
#include "Misc/AxisDisplayInfo.h"
#include "PhysicsEngine/BodySetup.h"
#include "Preferences/PersonaOptions.h"
#include "PreviewProfileController.h"
#include "PreviewScene.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SceneManagement.h"
#include "SceneView.h"
#include "ReferenceSkeleton.h"
#include "Selection.h"
#include "SkeletalDebugRendering.h"
#include "StaticMeshDerivedData.h"
#include "StaticMeshEngineData.h"
#include "StaticMeshNaniteData.h"
#include "StaticMeshResources.h"
#include "Styling/AppStyle.h"
#include "Styling/SlateIconFinder.h"
#include "Templates/UnrealTemplate.h"
#include "ThumbnailRendering/ThumbnailManager.h"
#include "ToolMenu.h"
#include "ToolMenuContext.h"
#include "ToolMenuDelegates.h"
#include "ToolMenuEntry.h"
#include "ToolMenuSection.h"
#include "ToolMenus.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UnrealEdGlobals.h"
#include "ViewportToolbar/UnrealEdViewportToolbar.h"
#include "ViewportToolbar/UnrealEdViewportToolbarContext.h"
#include "Widgets/Input/SNumericEntryBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SOverlay.h"
#include "Widgets/Text/SRichTextBlock.h"

#define LOCTEXT_NAMESPACE "A2UIMeshViewport"

namespace UE::A2UI
{

class FA2UIMeshViewportClient : public FEditorViewportClient
{
public:
	FA2UIMeshViewportClient(FAdvancedPreviewScene& InPreviewScene, const TSharedRef<SA2UIMeshViewport>& InViewport)
		: FEditorViewportClient(nullptr, &InPreviewScene, InViewport)
		, MeshViewport(InViewport)
	{
		SetViewMode(VMI_Lit);
		SetRealtime(true);
		SetViewportType(LVT_Perspective);
		bSetListenerPosition = false;
		DrawHelper.bDrawPivot = false;
		DrawHelper.bDrawWorldBox = false;
		DrawHelper.bDrawKillZ = false;
		DrawHelper.bDrawGrid = false;
		OverrideNearClipPlane(1.0f);
		// The Material Editor's start view: looking at the origin from the front, slightly from above, orbiting around it.
		SetViewLocation(FVector::ZeroVector);
		SetViewRotation(FRotator(-15.0f, -90.0f, 0.0f));
		SetViewLocationForOrbiting(FVector::ZeroVector);
		ToggleOrbitCamera(true);
	}

	/**
	 * Fits the bounding sphere into the view along the current rotation, as FMaterialEditorViewportClient::FocusViewportOnBounds
	 * does. FEditorViewportClient::FocusViewportOnBox backs off by the box diagonal over the tangent, which leaves a sphere small.
	 */
	void FocusOnBounds(const FBoxSphereBounds& Bounds, bool bInstant)
	{
		float Radius = static_cast<float>(Bounds.SphereRadius);
		float AspectToUse = AspectRatio;
		if (Viewport != nullptr && !bUseControllingActorViewInfo && Viewport->GetSizeXY().X > 0 && Viewport->GetSizeXY().Y > 0)
		{
			AspectToUse = Viewport->GetDesiredAspectRatio();
		}
		ToggleOrbitCamera(false);
		if (AspectToUse > 1.0f)
		{
			Radius *= AspectToUse;
		}
		const float HalfFOVRadians = FMath::DegreesToRadians(ViewFOV / 2.0f);
		const float DistanceFromSphere = Radius / FMath::Sin(HalfFOVRadians);
		FViewportCameraTransform& ViewTransform = GetViewTransform();
		const FVector CameraOffset = ViewTransform.GetRotation().Vector() * -DistanceFromSphere;
		ViewTransform.SetLookAt(Bounds.Origin);
		ViewTransform.TransitionToLocation(Bounds.Origin + CameraOffset, EditorViewportWidget, bInstant);
		Invalidate();
	}

	void SetMeshComponent(UMeshComponent* InMeshComponent)
	{
		MeshComponent = InMeshComponent;
	}

	virtual void Tick(float DeltaSeconds) override
	{
		FEditorViewportClient::Tick(DeltaSeconds);
		PreviewScene->GetWorld()->Tick(LEVELTICK_All, DeltaSeconds);
	}

	virtual void Draw(const FSceneView* View, FPrimitiveDrawInterface* PDI) override
	{
		FEditorViewportClient::Draw(View, PDI);
		const TSharedPtr<SA2UIMeshViewport> PinnedViewport = MeshViewport.Pin();
		if (!PinnedViewport.IsValid())
		{
			return;
		}

		if (const USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(MeshComponent.Get()))
		{
			DrawSkeleton(*SkeletalMeshComponent, PinnedViewport->GetSkeletonDrawing(), PDI);
		}
		if (PinnedViewport->IsShowingStats())
		{
			PinnedViewport->SetOverlayText(DescribeMesh(*View));
		}
	}

private:
	// The bones as Persona draws them, in its colours, without the hit proxies its bone selection needs.
	static void DrawSkeleton(const USkeletalMeshComponent& Component, const FA2UIMeshViewportSkeletonDrawing& Drawing, FPrimitiveDrawInterface* PDI)
	{
		const USkeletalMesh* Mesh = Component.GetSkeletalMeshAsset();
		if (!Drawing.bShowBones || Mesh == nullptr)
		{
			return;
		}

		const FReferenceSkeleton& RefSkeleton = Mesh->GetRefSkeleton();
		const TArray<FTransform>& ComponentSpaceTransforms = Component.GetComponentSpaceTransforms();
		const int32 NumBones = RefSkeleton.GetNum();
		const int32 NumPosedBones = FMath::Min(NumBones, ComponentSpaceTransforms.Num());
		const UPersonaOptions* PersonaOptions = GetDefault<UPersonaOptions>();

		TArray<FBoneIndexType> RequiredBones;
		RequiredBones.Reserve(NumPosedBones);
		TArray<FTransform> WorldTransforms;
		WorldTransforms.SetNum(NumBones);
		for (int32 BoneIndex = 0; BoneIndex < NumPosedBones; ++BoneIndex)
		{
			RequiredBones.Add(static_cast<FBoneIndexType>(BoneIndex));
			WorldTransforms[BoneIndex] = ComponentSpaceTransforms[BoneIndex] * Component.GetComponentTransform();
		}
		TArray<FLinearColor> BoneColors;
		BoneColors.Init(PersonaOptions->DefaultBoneColor, NumBones);

		FSkelDebugDrawConfig DrawConfig;
		DrawConfig.BoneDrawMode = EBoneDrawMode::All;
		DrawConfig.BoneDrawSize = 1.0f;
		DrawConfig.bForceDraw = false;
		DrawConfig.bAddHitProxy = false;
		DrawConfig.bUseMultiColorAsDefaultColor = PersonaOptions->bShowBoneColors;
		DrawConfig.DefaultBoneColor = PersonaOptions->DefaultBoneColor;
		DrawConfig.AffectedBoneColor = PersonaOptions->AffectedBoneColor;
		DrawConfig.SelectedBoneColor = PersonaOptions->SelectedBoneColor;
		DrawConfig.ParentOfSelectedBoneColor = PersonaOptions->ParentOfSelectedBoneColor;
		DrawConfig.AxisConfig.Length = Drawing.AxisLength;
		DrawConfig.AxisConfig.Thickness = Drawing.AxisThickness;
		DrawConfig.bDrawAllLocalRotationAxes = Drawing.bShowAllLocalRotationAxes;

		SkeletalDebugRendering::DrawBones(PDI, Component.GetComponentLocation(), RequiredBones, RefSkeleton, WorldTransforms, TArray<int32>(), BoneColors, TArray<TRefCountPtr<HHitProxy>>(), DrawConfig);
	}

	// The Static Mesh Editor's spelling of a Nanite position precision exponent (NaniteLayout.h), without its details-panel includes.
	static FString DescribePositionPrecision(int32 Value)
	{
		if (Value <= 0)
		{
			return FString::Printf(TEXT("%dcm"), 1 << (-Value));
		}

		return FString::Printf(TEXT("1/%dcm (%.3gcm)"), 1 << Value, static_cast<float>(FMath::Exp2(static_cast<double>(-Value))));
	}

	FText DescribeMesh(const FSceneView& View) const
	{
		if (const UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(MeshComponent.Get()))
		{
			return DescribeStaticMesh(*StaticMeshComponent, View);
		}
		if (const USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(MeshComponent.Get()))
		{
			return DescribeSkeletalMesh(*SkeletalMeshComponent, View);
		}

		return FText::GetEmpty();
	}

	// The same lines, in the same order and words, as the Skeletal Mesh Editor's overlay when it shows no bone or skin details.
	static FText DescribeSkeletalMesh(const USkeletalMeshComponent& Component, const FSceneView& View)
	{
		const FSkeletalMeshRenderData* RenderData = Component.GetSkeletalMeshRenderData();
		if (RenderData == nullptr || RenderData->LODRenderData.IsEmpty())
		{
			return FText::GetEmpty();
		}

		const int32 LODIndex = FMath::Clamp(Component.GetPredictedLODLevel(), 0, RenderData->LODRenderData.Num() - 1);
		const FSkeletalMeshLODRenderData& LOD = RenderData->LODRenderData[LODIndex];
		uint32 NumTriangles = 0;
		for (const FSkelMeshRenderSection& Section : LOD.RenderSections)
		{
			NumTriangles += Section.NumTriangles;
		}
		const float ScreenSize = ComputeBoundsScreenSize(Component.Bounds.Origin, static_cast<float>(Component.Bounds.SphereRadius), View);

		static const FText NormalStyle = FText::FromString(TEXT("<TextBlock.ShadowedText>{0}</>"));
		FTextBuilder Lines;
		Lines.AppendLineFormat(NormalStyle, FText::Format(LOCTEXT("SkeletalLOD", "LOD: {0}"), FText::AsNumber(LODIndex)));
		Lines.AppendLineFormat(NormalStyle, FText::Format(LOCTEXT("SkeletalScreenSize", "Current Screen Size: {0}"), FText::AsNumber(ScreenSize)));
		Lines.AppendLineFormat(NormalStyle, FText::Format(LOCTEXT("SkeletalTriangles", "Triangles: {0}"), FText::AsNumber(NumTriangles)));
		Lines.AppendLineFormat(NormalStyle, FText::Format(LOCTEXT("SkeletalVertices", "Vertices: {0}"), FText::AsNumber(LOD.GetNumVertices())));
		Lines.AppendLineFormat(NormalStyle, FText::Format(LOCTEXT("SkeletalUVChannels", "UV Channels: {0}"), FText::AsNumber(LOD.GetNumTexCoords())));
		Lines.AppendLineFormat(NormalStyle, FText::Format(LOCTEXT("SkeletalApproxSize", "Approx Size: {0}"), AxisDisplayInfo::FormatSpatialExtentText(Component.Bounds.BoxExtent * 2.0f)));
		return Lines.ToText();
	}

	// The same lines, in the same order and words, as the Static Mesh Editor's viewport overlay.
	static FText DescribeStaticMesh(const UStaticMeshComponent& Component, const FSceneView& View)
	{
		UStaticMesh* Mesh = Component.GetStaticMesh();
		if (Mesh == nullptr)
		{
			return FText::GetEmpty();
		}

		static const FText NormalStyle = FText::FromString(TEXT("<TextBlock.ShadowedText>{0}</>"));
		FTextBuilder Lines;
		const auto AddLine = [&Lines](const FText& Text)
		{
			Lines.AppendLineFormat(NormalStyle, Text);
		};

		FNumberFormattingOptions TwoDecimals;
		TwoDecimals.MinimumFractionalDigits = 2;
		TwoDecimals.MaximumFractionalDigits = 2;

		const FStaticMeshRenderData* RenderData = Mesh->GetRenderData();
		const Nanite::FResources* Nanite = Mesh->IsNaniteEnabled() && RenderData != nullptr ? RenderData->GetNaniteResources() : nullptr;
		const bool bHasNaniteData = Nanite != nullptr && Nanite->RootData.Num() > 0;
		if (Mesh->IsNaniteEnabled())
		{
			AddLine(LOCTEXT("NaniteEnabled", "Nanite Enabled"));
		}
		if (bHasNaniteData)
		{
			AddLine(FText::Format(LOCTEXT("NanitePositionPrecision", "Position Precision: {0}"), FText::FromString(DescribePositionPrecision(Nanite->PositionPrecision))));
			AddLine(FText::Format(LOCTEXT("NaniteNormalPrecision", "Normal Precision: {0} bits"), FText::AsNumber(Nanite->NormalPrecision)));
			const uint64 RootBytes = static_cast<uint64>(Nanite->NumRootPages) * NANITE_ROOT_PAGE_GPU_SIZE;
			const uint64 StreamingBytes = static_cast<uint64>(Nanite->PageStreamingStates.Num() - Nanite->NumRootPages) * NANITE_STREAMING_PAGE_GPU_SIZE;
			AddLine(FText::Format(LOCTEXT("NaniteResidency", "GPU Memory: Always allocated {0} MB. Streaming {1} MB. Total {2} MB."),
				FText::AsNumber(RootBytes / 1048576.0f, &TwoDecimals), FText::AsNumber(StreamingBytes / 1048576.0f, &TwoDecimals), FText::AsNumber((RootBytes + StreamingBytes) / 1048576.0f, &TwoDecimals)));
		}

		const int32 LODIndex = RenderData != nullptr
			? ComputeStaticMeshLOD(RenderData, Component.Bounds.Origin, static_cast<float>(Component.Bounds.SphereRadius), View, Mesh->GetDefaultMinLOD())
			: 0;
		if (!Mesh->IsNaniteEnabled())
		{
			AddLine(FText::Format(LOCTEXT("LOD", "LOD:  {0}"), FText::AsNumber(LODIndex)));
		}

		FNumberFormattingOptions ScreenSizeFormat;
		ScreenSizeFormat.MinimumFractionalDigits = 3;
		ScreenSizeFormat.MaximumFractionalDigits = 6;
		ScreenSizeFormat.MaximumIntegralDigits = 6;
		const float ScreenSize = ComputeBoundsScreenSize(Component.Bounds.Origin, static_cast<float>(Component.Bounds.SphereRadius), View);
		AddLine(FText::Format(LOCTEXT("ScreenSize", "Current Screen Size:  {0}"), FText::AsNumber(ScreenSize, &ScreenSizeFormat)));

		const FStaticMeshLODResources* LOD = RenderData != nullptr && RenderData->LODResources.IsValidIndex(LODIndex) ? &RenderData->LODResources[LODIndex] : nullptr;
		const FText Triangles = FText::AsNumber(LOD != nullptr ? LOD->GetNumTriangles() : 0);
		const FText Vertices = FText::AsNumber(LOD != nullptr ? LOD->GetNumVertices() : 0);
		if (bHasNaniteData)
		{
			AddLine(FText::Format(LOCTEXT("NaniteTriangles", "Nanite Triangles:  {0}"), FText::AsNumber(Nanite->NumInputTriangles)));
			AddLine(FText::Format(LOCTEXT("NaniteVertices", "Nanite Vertices:  {0}"), FText::AsNumber(Nanite->NumInputVertices)));
			AddLine(FText::Format(LOCTEXT("FallbackTriangles", "Fallback Triangles:  {0}"), Triangles));
			AddLine(FText::Format(LOCTEXT("FallbackVertices", "Fallback Vertices:  {0}"), Vertices));
		}
		else
		{
			AddLine(FText::Format(LOCTEXT("Triangles", "Triangles:  {0}"), Triangles));
			AddLine(FText::Format(LOCTEXT("Vertices", "Vertices:  {0}"), Vertices));
		}
		AddLine(FText::Format(LOCTEXT("UVChannels", "UV Channels:  {0}"), FText::AsNumber(LOD != nullptr ? LOD->GetNumTexCoords() : 0)));
		AddLine(FText::Format(LOCTEXT("ApproxSize", "Approx Size: {0}"), AxisDisplayInfo::FormatSpatialExtentText(Mesh->GetBounds().BoxExtent * 2.0f)));
		if (const UBodySetup* BodySetup = Mesh->GetPartial<FStaticMeshEngineData>().GetBodySetup())
		{
			AddLine(FText::Format(LOCTEXT("NumPrimitives", "Num Collision Primitives:  {0}"), FText::AsNumber(BodySetup->AggGeom.GetElementCount())));
		}
		if (RenderData != nullptr)
		{
			const FStaticMeshDerivedData& DerivedData = Mesh->GetPartial<FStaticMeshDerivedData>();
			AddLine(FText::Format(LOCTEXT("EstimatedCompressedSize", "Estimated Compressed Disk Size: {0} MB ({1} MB Nanite)"),
				FText::AsNumber(DerivedData.GetEstimatedCompressedSize() / 1048576.0f, &TwoDecimals), FText::AsNumber(DerivedData.GetEstimatedNaniteCompressedSize() / 1048576.0f, &TwoDecimals)));
		}

		return Lines.ToText();
	}

	TWeakPtr<SA2UIMeshViewport> MeshViewport;
	TWeakObjectPtr<UMeshComponent> MeshComponent;
};

void SA2UIMeshViewport::Construct(const FArguments& InArgs)
{
	// A surface is built inside the transaction of the action that opens it. The preview scene and the viewport client's mode
	// manager create transactional objects, the mode manager's selections rooted: undoing their creation marks a rooted object
	// as garbage, which asserts.
	const TGuardValue<ITransaction*> SuspendTransaction(GUndo, nullptr);

	AssetPath = InArgs._AssetPath;
	Materials = InArgs._Materials;
	bShowStats = InArgs._ShowStats;
	Toolbar = InArgs._Toolbar;
	OnAssetChosen = InArgs._OnAssetChosen;
	PreviewScene = MakeShared<FAdvancedPreviewScene>(FPreviewScene::ConstructionValues().SetCreatePhysicsScene(false).ShouldSimulatePhysics(false));
	SEditorViewport::Construct(SEditorViewport::FArguments());
	// The first mesh is shown from Tick, like the materials: a read of the bound path during the build would make the
	// surface rebuild this widget, camera and scene included, whenever a preview shape button writes that path.
}

void SA2UIMeshViewport::Tick(const FGeometry& AllottedGeometry, const double InCurrentTime, const float InDeltaTime)
{
	const FString CurrentAssetPath = AssetPath.Get();
	if (CurrentAssetPath != ShownAssetPath)
	{
		ShowMesh(CurrentAssetPath);
	}

	// Read here and not while constructing: a read during the build would make the surface rebuild this widget, camera and
	// scene included, on every material change.
	const TSharedPtr<FJsonValue> CurrentMaterials = Materials.Get();
	const bool bSameMaterials = CurrentMaterials.IsValid() == AppliedMaterials.IsValid() && (!CurrentMaterials.IsValid() || FJsonValue::CompareEqual(*CurrentMaterials, *AppliedMaterials));
	if (!bSameMaterials)
	{
		ApplyMaterials(CurrentMaterials);
	}

	SEditorViewport::Tick(AllottedGeometry, InCurrentTime, InDeltaTime);
}

void SA2UIMeshViewport::SetOverlayText(const FText& Text)
{
	if (OverlayText.IsValid())
	{
		OverlayText->SetText(Text);
	}
}

bool SA2UIMeshViewport::IsShowingStats() const
{
	return OverlayText.IsValid();
}

const FA2UIMeshViewportSkeletonDrawing& SA2UIMeshViewport::GetSkeletonDrawing() const
{
	return SkeletonDrawing;
}

FA2UIMeshViewportSkeletonDrawing& SA2UIMeshViewport::GetMutableSkeletonDrawing()
{
	return SkeletonDrawing;
}

TSharedRef<FEditorViewportClient> SA2UIMeshViewport::MakeEditorViewportClient()
{
	ViewportClient = MakeShared<FA2UIMeshViewportClient>(*PreviewScene, SharedThis(this));
	return ViewportClient.ToSharedRef();
}

void SA2UIMeshViewport::BindCommands()
{
	SEditorViewport::BindCommands();
	if (Toolbar != EA2UIMeshViewportToolbar::Material)
	{
		return;
	}

	FMaterialEditorCommands::Register();
	const FMaterialEditorCommands& Commands = FMaterialEditorCommands::Get();
	const UThumbnailManager* Thumbnails = GUnrealEd->GetThumbnailManager();
	const TPair<TSharedPtr<FUICommandInfo>, UStaticMesh*> Shapes[] = {
		{Commands.SetSpherePreview, Thumbnails->EditorSphere},
		{Commands.SetCylinderPreview, Thumbnails->EditorCylinder},
		{Commands.SetPlanePreview, Thumbnails->EditorPlane},
		{Commands.SetCubePreview, Thumbnails->EditorCube},
		{Commands.SetShaderBallPreview, Thumbnails->EditorShaderBall},
	};
	for (const TPair<TSharedPtr<FUICommandInfo>, UStaticMesh*>& Shape : Shapes)
	{
		if (Shape.Value == nullptr)
		{
			continue;
		}

		const FString ShapePath = Shape.Value->GetPathName();
		PreviewShapePaths.Add(ShapePath);
		CommandList->MapAction(
			Shape.Key,
			FExecuteAction::CreateSP(this, &SA2UIMeshViewport::ChooseAsset, ShapePath),
			FCanExecuteAction(),
			FIsActionChecked::CreateSP(this, &SA2UIMeshViewport::IsShowingAsset, ShapePath));
	}
	CommandList->MapAction(
		Commands.SetPreviewMeshFromSelection,
		FExecuteAction::CreateSP(this, &SA2UIMeshViewport::ChooseSelectedStaticMesh),
		FCanExecuteAction(),
		FIsActionChecked::CreateSP(this, &SA2UIMeshViewport::IsShowingSelectedStaticMesh));
}

TSharedPtr<SWidget> SA2UIMeshViewport::BuildViewportToolbar()
{
	switch (Toolbar)
	{
	case EA2UIMeshViewportToolbar::Mesh:
		return BuildMeshToolbar();
	case EA2UIMeshViewportToolbar::Material:
		return BuildMaterialToolbar();
	case EA2UIMeshViewportToolbar::SkeletalMesh:
		return BuildSkeletalMeshToolbar();
	}

	checkf(false, TEXT("Unhandled EA2UIMeshViewportToolbar %d"), static_cast<int32>(Toolbar));
	return nullptr;
}

static void AddPreviewLODEntry(FToolMenuSection& ToolbarSection)
{
	// The menu is shared, so the LOD entry finds its viewport in the context at generation time.
	ToolbarSection.AddDynamicEntry("LOD", FNewToolMenuSectionDelegate::CreateLambda([](FToolMenuSection& Section)
	{
		const UUnrealEdViewportToolbarContext* ToolbarContext = Section.FindContext<UUnrealEdViewportToolbarContext>();
		const TSharedPtr<SEditorViewport> Viewport = ToolbarContext != nullptr ? ToolbarContext->Viewport.Pin() : nullptr;
		if (Viewport.IsValid())
		{
			Section.AddEntry(UE::UnrealEd::CreatePreviewLODSelectionSubmenu(StaticCastSharedPtr<SA2UIMeshViewport>(Viewport)));
		}
	}));
}

TSharedPtr<SWidget> SA2UIMeshViewport::BuildMeshToolbar()
{
	// Registered once and shared by every mesh viewport, as the asset editors do with theirs.
	static const FName ToolbarName("A2UIEditor.MeshViewport.Toolbar");
	static const FName ProfileMenuName("A2UIEditor.MeshViewport.Toolbar.AssetViewerProfile");
	UToolMenus* ToolMenus = UToolMenus::Get();
	if (!ToolMenus->IsMenuRegistered(ToolbarName))
	{
		UToolMenu* ToolbarMenu = ToolMenus->RegisterMenu(ToolbarName, NAME_None, EMultiBoxType::SlimHorizontalToolBar);
		ToolbarMenu->StyleName = "ViewportToolbar";
		ToolbarMenu->AddSection("Left");
		FToolMenuSection& RightSection = ToolbarMenu->AddSection("Right");
		RightSection.Alignment = EToolMenuSectionAlign::Last;
		RightSection.AddEntry(UE::UnrealEd::CreateCameraSubmenu(UE::UnrealEd::FViewportCameraMenuOptions().ShowAll()));
		RightSection.AddEntry(UE::UnrealEd::CreateViewModesSubmenu());
		RightSection.AddEntry(UE::UnrealEd::CreateDefaultShowSubmenu());
		AddPreviewLODEntry(RightSection);
		RightSection.AddEntry(UE::UnrealEd::CreatePerformanceAndScalabilitySubmenu());
		RightSection.AddEntry(UE::UnrealEd::CreateAssetViewerProfileSubmenu());
		UE::AdvancedPreviewScene::Menus::ExtendAdvancedPreviewSceneSettings(ProfileMenuName);
	}

	return ToolMenus->GenerateWidget(ToolbarName, MakeToolbarContext());
}

static TSharedPtr<SA2UIMeshViewport> FindToolbarViewport(const FToolMenuContext& Context)
{
	const UUnrealEdViewportToolbarContext* ToolbarContext = Context.FindContext<UUnrealEdViewportToolbarContext>();
	const TSharedPtr<SEditorViewport> Viewport = ToolbarContext != nullptr ? ToolbarContext->Viewport.Pin() : nullptr;
	return StaticCastSharedPtr<SA2UIMeshViewport>(Viewport);
}

static FToolMenuEntry MakeSkeletonDrawingToggle(FName Name, const FText& Label, const FText& Tooltip, bool FA2UIMeshViewportSkeletonDrawing::* Flag)
{
	FToolUIAction Action;
	Action.ExecuteAction = FToolMenuExecuteAction::CreateLambda([Flag](const FToolMenuContext& Context)
	{
		if (const TSharedPtr<SA2UIMeshViewport> Viewport = FindToolbarViewport(Context))
		{
			FA2UIMeshViewportSkeletonDrawing& Drawing = Viewport->GetMutableSkeletonDrawing();
			Drawing.*Flag = !(Drawing.*Flag);
		}
	});
	Action.GetActionCheckState = FToolMenuGetActionCheckState::CreateLambda([Flag](const FToolMenuContext& Context)
	{
		const TSharedPtr<SA2UIMeshViewport> Viewport = FindToolbarViewport(Context);
		return Viewport.IsValid() && Viewport->GetSkeletonDrawing().*Flag ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
	});
	return FToolMenuEntry::InitMenuEntry(Name, Label, Tooltip, FSlateIcon(), FToolUIActionChoice(Action), EUserInterfaceActionType::ToggleButton);
}

// The spin boxes of the Skeletal Mesh Editor's Editing Tools menu, with its ranges.
static TSharedRef<SWidget> MakeSkeletonDrawingSlider(const TWeakPtr<SA2UIMeshViewport>& WeakViewport, const FText& Tooltip, float MaxValue, float FA2UIMeshViewportSkeletonDrawing::* Value)
{
	return SNew(SBox)
		.HAlign(HAlign_Right)
		[
			SNew(SBox)
				.Padding(FMargin(4.0f, 0.0f, 0.0f, 0.0f))
				.WidthOverride(100.0f)
			[
				SNew(SNumericEntryBox<float>)
					.Font(FAppStyle::GetFontStyle(TEXT("MenuItem.Font")))
					.AllowSpin(true)
					.MinSliderValue(0.0f)
					.MaxSliderValue(MaxValue)
					.ToolTipText(Tooltip)
					.Value_Lambda([WeakViewport, Value]() -> TOptional<float>
					{
						const TSharedPtr<SA2UIMeshViewport> Viewport = WeakViewport.Pin();
						return Viewport.IsValid() ? TOptional<float>(Viewport->GetSkeletonDrawing().*Value) : TOptional<float>();
					})
					.OnValueChanged_Lambda([WeakViewport, Value](float NewValue)
					{
						if (const TSharedPtr<SA2UIMeshViewport> Viewport = WeakViewport.Pin())
						{
							Viewport->GetMutableSkeletonDrawing().*Value = FMath::Max(0.0f, NewValue);
						}
					})
			]
		];
}

static FToolMenuEntry MakeSkeletonSubmenu()
{
	// The Skeletal Mesh Editor's Editing Tools mode adds this menu to its toolbar; it reads that editor's mode, so it is rebuilt here.
	FToolMenuEntry Entry = FToolMenuEntry::InitSubMenu(
		"SkeletalMesh",
		LOCTEXT("SkeletalMeshMenuLabel", "Skeletal Mesh"),
		LOCTEXT("SkeletalMeshMenuTooltip", "Skeletal Mesh editor related settings"),
		FNewToolMenuDelegate::CreateLambda([](UToolMenu* Submenu)
		{
			const TWeakPtr<SA2UIMeshViewport> WeakViewport = FindToolbarViewport(Submenu->Context);

			FToolMenuSection& AxesSection = Submenu->AddSection("LocalRotationAxes", LOCTEXT("LocalRotationAxesSection", "Local Rotation Axes"));
			AxesSection.AddEntry(MakeSkeletonDrawingToggle(
				"ShowAllLocalRotationAxes",
				LOCTEXT("ShowAllLocalRotationAxes", "Show All Local Rotation Axes"),
				LOCTEXT("ShowAllLocalRotationAxesTooltip", "Shows the local rotation axes of every drawn bone"),
				&FA2UIMeshViewportSkeletonDrawing::bShowAllLocalRotationAxes));
			AxesSection.AddEntry(FToolMenuEntry::InitWidget(
				"AxisLength",
				MakeSkeletonDrawingSlider(WeakViewport, LOCTEXT("AxesLengthTooltip", "Sets the length of displayed local rotation axes"), 25.0f, &FA2UIMeshViewportSkeletonDrawing::AxisLength),
				LOCTEXT("AxesLength", "Axes Length")));
			AxesSection.AddEntry(FToolMenuEntry::InitWidget(
				"AxisThickness",
				MakeSkeletonDrawingSlider(WeakViewport, LOCTEXT("AxesThicknessTooltip", "Sets the thickness of displayed local rotation axes"), 1.0f, &FA2UIMeshViewportSkeletonDrawing::AxisThickness),
				LOCTEXT("AxesThickness", "Axes Thickness")));

			FToolMenuSection& BonesSection = Submenu->AddSection("BoneDrawing", LOCTEXT("BoneDrawingSection", "Bone Drawing"));
			BonesSection.AddEntry(MakeSkeletonDrawingToggle(
				"ShowBones",
				LOCTEXT("ShowBones", "Bones"),
				LOCTEXT("ShowBonesTooltip", "Draws the skeleton's bones over the mesh"),
				&FA2UIMeshViewportSkeletonDrawing::bShowBones));
		}));
	Entry.Icon = FSlateIconFinder::FindIconForClass(USkeletalMesh::StaticClass());
	Entry.ToolBarData.LabelOverride = FText::GetEmpty();
	return Entry;
}

TSharedPtr<SWidget> SA2UIMeshViewport::BuildSkeletalMeshToolbar()
{
	// Persona's toolbar (AnimationEditor.ViewportToolbar) in its order. Its own Show, LOD and Skin Weight Profile menus are
	// private to Persona and read its viewport tab body, so the editor's show flags and preview LOD menus stand in for them.
	static const FName ToolbarName("A2UIEditor.MeshViewport.SkeletalMeshToolbar");
	static const FName ProfileMenuName("A2UIEditor.MeshViewport.SkeletalMeshToolbar.AssetViewerProfile");
	UToolMenus* ToolMenus = UToolMenus::Get();
	if (!ToolMenus->IsMenuRegistered(ToolbarName))
	{
		UToolMenu* ToolbarMenu = ToolMenus->RegisterMenu(ToolbarName, NAME_None, EMultiBoxType::SlimHorizontalToolBar);
		ToolbarMenu->StyleName = "ViewportToolbar";
		ToolbarMenu->AddSection("Left");
		FToolMenuSection& RightSection = ToolbarMenu->AddSection("Right");
		RightSection.Alignment = EToolMenuSectionAlign::Last;
		RightSection.AddEntry(UE::UnrealEd::CreateCameraSubmenu(UE::UnrealEd::FViewportCameraMenuOptions().ShowAll()));
		RightSection.AddEntry(UE::UnrealEd::CreateViewModesSubmenu());
		RightSection.AddEntry(UE::UnrealEd::CreateDefaultShowSubmenu());
		RightSection.AddEntry(MakeSkeletonSubmenu());
		AddPreviewLODEntry(RightSection);
		RightSection.AddEntry(UE::UnrealEd::CreateAssetViewerProfileSubmenu());
		UE::AdvancedPreviewScene::Menus::ExtendAdvancedPreviewSceneSettings(ProfileMenuName);
	}

	return ToolMenus->GenerateWidget(ToolbarName, MakeToolbarContext());
}

TSharedPtr<SWidget> SA2UIMeshViewport::BuildMaterialToolbar()
{
	// The Material Editor's viewport toolbar: its preview shape entries are promoted to top-level buttons the same way.
	static const FName ToolbarName("A2UIEditor.MeshViewport.MaterialToolbar");
	static const FName ProfileMenuName("A2UIEditor.MeshViewport.MaterialToolbar.AssetViewerProfile");
	UToolMenus* ToolMenus = UToolMenus::Get();
	if (!ToolMenus->IsMenuRegistered(ToolbarName))
	{
		UToolMenu* ToolbarMenu = ToolMenus->RegisterMenu(ToolbarName, NAME_None, EMultiBoxType::SlimHorizontalToolBar);
		ToolbarMenu->StyleName = "ViewportToolbar";
		// An empty first section, as the Material Editor has: without one the last-aligned section sits at the left.
		ToolbarMenu->AddSection("Left");
		FToolMenuSection& RightSection = ToolbarMenu->AddSection("Right");
		RightSection.Alignment = EToolMenuSectionAlign::Last;
		RightSection.AddEntry(UE::UnrealEd::CreateCameraSubmenu(UE::UnrealEd::FViewportCameraMenuOptions().ShowLensControls()));
		RightSection.AddEntry(UE::UnrealEd::CreateViewModesSubmenu());
		RightSection.AddEntry(UE::UnrealEd::CreatePerformanceAndScalabilitySubmenu());
		RightSection.AddEntry(UE::UnrealEd::CreateAssetViewerProfileSubmenu());

		FMaterialEditorCommands::Register();
		const FMaterialEditorCommands& Commands = FMaterialEditorCommands::Get();
		UToolMenu* ProfileMenu = ToolMenus->ExtendMenu(ProfileMenuName);
		FToolMenuSection& ShapeSection = ProfileMenu->FindOrAddSection("AssetViewerPreviewMeshSection", LOCTEXT("PreviewMeshOptions", "Preview Mesh Options"));
		FToolMenuEntryToolBarData ToolbarData;
		ToolbarData.BlockGroupName = "PreviewMeshOptions";
		ToolbarData.ResizeParams.ClippingPriority = 2000;
		const TArray<TSharedPtr<FUICommandInfo>> ShapeCommands = {
			Commands.SetSpherePreview, Commands.SetCylinderPreview, Commands.SetPlanePreview, Commands.SetCubePreview, Commands.SetShaderBallPreview
		};
		for (const TSharedPtr<FUICommandInfo>& Command : ShapeCommands)
		{
			FToolMenuEntry& Entry = ShapeSection.AddMenuEntry(Command);
			Entry.SetShowInToolbarTopLevel(true);
			Entry.ToolBarData = ToolbarData;
		}
		FToolMenuEntry& SelectionEntry = ShapeSection.AddMenuEntry(Commands.SetPreviewMeshFromSelection);
		SelectionEntry.Label = LOCTEXT("PreviewMeshFromSelection", "Static Mesh in Content Browser");
		SelectionEntry.Icon = FSlateIconFinder::FindIconForClass(UStaticMesh::StaticClass());
		SelectionEntry.SetShowInToolbarTopLevel(true);
		SelectionEntry.ToolBarData = ToolbarData;
		UE::AdvancedPreviewScene::Menus::ExtendAdvancedPreviewSceneSettings(ProfileMenuName);
	}

	return ToolMenus->GenerateWidget(ToolbarName, MakeToolbarContext());
}

FToolMenuContext SA2UIMeshViewport::MakeToolbarContext()
{
	FToolMenuContext Context;
	Context.AppendCommandList(PreviewScene->GetCommandList().ToSharedRef());
	Context.AppendCommandList(GetCommandList().ToSharedRef());
	UUnrealEdViewportToolbarContext* ToolbarContext = UE::UnrealEd::CreateViewportToolbarDefaultContext(SharedThis(this));
	ToolbarContext->bShowCoordinateSystemControls = false;
	Context.AddObject(ToolbarContext);
	return Context;
}

void SA2UIMeshViewport::ChooseAsset(FString InAssetPath)
{
	if (!OnAssetChosen.IsBound() || !OnAssetChosen.Execute(InAssetPath))
	{
		ShowMesh(InAssetPath);
	}
}

bool SA2UIMeshViewport::IsShowingAsset(FString InAssetPath) const
{
	return ShownAssetPath == InAssetPath;
}

void SA2UIMeshViewport::ChooseSelectedStaticMesh()
{
	USelection* Selection = GEditor != nullptr ? GEditor->GetSelectedObjects() : nullptr;
	UStaticMesh* Selected = Selection != nullptr ? Selection->GetTop<UStaticMesh>() : nullptr;
	if (Selected != nullptr)
	{
		ChooseAsset(Selected->GetPathName());
	}
}

bool SA2UIMeshViewport::IsShowingSelectedStaticMesh() const
{
	return !ShownAssetPath.IsEmpty() && !PreviewShapePaths.Contains(ShownAssetPath);
}

TSharedPtr<IPreviewProfileController> SA2UIMeshViewport::CreatePreviewProfileController()
{
	return MakeShared<FPreviewProfileController>();
}

int32 SA2UIMeshViewport::GetCurrentLOD() const
{
	return LODSelection;
}

bool SA2UIMeshViewport::IsLODSelected(int32 LODIndex) const
{
	return LODSelection == LODIndex;
}

int32 SA2UIMeshViewport::GetLODCount() const
{
	if (const UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(MeshComponent))
	{
		const UStaticMesh* Mesh = StaticMeshComponent->GetStaticMesh();
		return Mesh != nullptr ? Mesh->GetNumLODs() : 0;
	}
	if (const USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(MeshComponent))
	{
		const USkeletalMesh* Mesh = SkeletalMeshComponent->GetSkeletalMeshAsset();
		return Mesh != nullptr ? Mesh->GetLODNum() : 0;
	}

	return 0;
}

void SA2UIMeshViewport::SetLODLevel(int32 LODIndex)
{
	LODSelection = LODIndex;
	if (UStaticMeshComponent* StaticMeshComponent = Cast<UStaticMeshComponent>(MeshComponent))
	{
		StaticMeshComponent->SetForcedLodModel(LODIndex + 1);
	}
	else if (USkeletalMeshComponent* SkeletalMeshComponent = Cast<USkeletalMeshComponent>(MeshComponent))
	{
		SkeletalMeshComponent->SetForcedLOD(LODIndex + 1);
	}
}

void SA2UIMeshViewport::PopulateViewportOverlays(TSharedRef<SOverlay> Overlay)
{
	SEditorViewport::PopulateViewportOverlays(Overlay);
	if (!bShowStats)
	{
		return;
	}

	Overlay->AddSlot()
		.VAlign(VAlign_Top)
		.HAlign(HAlign_Left)
		.Padding(6.0f)
		[
			SNew(SBorder)
				.BorderImage(FAppStyle::Get().GetBrush("FloatingBorder"))
				.Padding(4.0f)
			[
				SAssignNew(OverlayText, SRichTextBlock)
					.DecoratorStyleSet(&FAppStyle::Get())
			]
		];
}

void SA2UIMeshViewport::ShowMesh(const FString& InAssetPath)
{
	ShownAssetPath = InAssetPath;
	if (MeshComponent != nullptr)
	{
		PreviewScene->RemoveComponent(MeshComponent);
		MeshComponent = nullptr;
		ViewportClient->SetMeshComponent(nullptr);
		SetOverlayText(FText::GetEmpty());
	}

	UObject* Asset = InAssetPath.IsEmpty() ? nullptr : LoadObject<UObject>(nullptr, *InAssetPath);
	if (UStaticMesh* StaticMesh = Cast<UStaticMesh>(Asset))
	{
		UStaticMeshComponent* StaticMeshComponent = NewObject<UStaticMeshComponent>(GetTransientPackage());
		StaticMeshComponent->SetStaticMesh(StaticMesh);
		MeshComponent = StaticMeshComponent;
	}
	else if (USkeletalMesh* SkeletalMesh = Cast<USkeletalMesh>(Asset))
	{
		// No animation instance: the mesh holds its reference pose, as the Skeletal Mesh Editor previews it.
		USkeletalMeshComponent* SkeletalMeshComponent = NewObject<USkeletalMeshComponent>(GetTransientPackage());
		SkeletalMeshComponent->SetSkeletalMeshAsset(SkeletalMesh);
		MeshComponent = SkeletalMeshComponent;
	}
	else
	{
		return;
	}

	LODSelection = INDEX_NONE;
	PreviewScene->AddComponent(MeshComponent, FTransform::Identity);
	PreviewScene->SetFloorOffset(static_cast<float>(-MeshComponent->Bounds.Origin.Z + MeshComponent->Bounds.BoxExtent.Z));
	ViewportClient->SetMeshComponent(MeshComponent);
	ViewportClient->FocusOnBounds(MeshComponent->Bounds, true);
	AppliedMaterials.Reset();
}

void SA2UIMeshViewport::ApplyMaterials(const TSharedPtr<FJsonValue>& InMaterials)
{
	AppliedMaterials = InMaterials;
	if (MeshComponent == nullptr)
	{
		return;
	}

	const int32 NumSlots = MeshComponent->GetNumMaterials();
	for (int32 SlotIndex = 0; SlotIndex < NumSlots; ++SlotIndex)
	{
		MeshComponent->SetMaterial(SlotIndex, nullptr);
	}

	const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
	if (!InMaterials.IsValid() || !InMaterials->TryGetArray(Entries))
	{
		return;
	}

	for (const TSharedPtr<FJsonValue>& Entry : *Entries)
	{
		const TSharedPtr<FJsonObject>* Object = nullptr;
		if (!Entry.IsValid() || !Entry->TryGetObject(Object))
		{
			continue;
		}

		TArray<int32> SlotIndices;
		FString SlotNameText;
		if ((*Object)->TryGetStringField(TEXT("slot"), SlotNameText) && !SlotNameText.IsEmpty())
		{
			const int32 SlotIndex = MeshComponent->GetMaterialIndex(FName(*SlotNameText));
			if (SlotIndex != INDEX_NONE)
			{
				SlotIndices.Add(SlotIndex);
			}
		}
		else
		{
			for (int32 SlotIndex = 0; SlotIndex < NumSlots; ++SlotIndex)
			{
				SlotIndices.Add(SlotIndex);
			}
		}
		const FString MaterialPath = (*Object)->GetStringField(TEXT("material"));
		UMaterialInterface* Parent = MaterialPath.IsEmpty() ? nullptr : LoadObject<UMaterialInterface>(nullptr, *MaterialPath);
		if (SlotIndices.IsEmpty() || Parent == nullptr)
		{
			continue;
		}

		UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Parent, MeshComponent);
		const TSharedPtr<FJsonObject>* Parameters = nullptr;
		if ((*Object)->TryGetObjectField(TEXT("parameters"), Parameters))
		{
			for (const auto& Parameter : (*Parameters)->Values)
			{
				const FName ParameterName(*FString(Parameter.Key));
				const TSharedPtr<FJsonObject>* Color = nullptr;
				double Number = 0.0;
				if (Parameter.Value.IsValid() && Parameter.Value->TryGetObject(Color))
				{
					FLinearColor Value(0.0f, 0.0f, 0.0f, 1.0f);
					double Channel = 0.0;
					Value.R = (*Color)->TryGetNumberField(TEXT("r"), Channel) ? static_cast<float>(Channel) : 0.0f;
					Value.G = (*Color)->TryGetNumberField(TEXT("g"), Channel) ? static_cast<float>(Channel) : 0.0f;
					Value.B = (*Color)->TryGetNumberField(TEXT("b"), Channel) ? static_cast<float>(Channel) : 0.0f;
					Value.A = (*Color)->TryGetNumberField(TEXT("a"), Channel) ? static_cast<float>(Channel) : 1.0f;
					Instance->SetVectorParameterValue(ParameterName, Value);
				}
				else if (Parameter.Value.IsValid() && Parameter.Value->TryGetNumber(Number))
				{
					Instance->SetScalarParameterValue(ParameterName, static_cast<float>(Number));
				}
			}
		}
		for (const int32 SlotIndex : SlotIndices)
		{
			MeshComponent->SetMaterial(SlotIndex, Instance);
		}
	}
}

} // namespace UE::A2UI

#undef LOCTEXT_NAMESPACE
