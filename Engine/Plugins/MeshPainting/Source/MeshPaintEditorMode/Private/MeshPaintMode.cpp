// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MeshPaintMode.h"

#include "AssetCompilingManager.h"
#include "ContextObjectStore.h"
#include "EditorModeManager.h"
#include "MeshPaintModeCommands.h"
#include "EditorViewportClient.h"
#include "GeometryCollection/GeometryCollectionComponent.h"
#include "MeshPaintModeToolkit.h"
#include "IMeshPaintComponentAdapter.h"
#include "MeshPaintModeSettings.h"
#include "InteractiveToolManager.h"
#include "Tools/EdModeInteractiveToolsContext.h"
#include "Engine/SkeletalMesh.h"
#include "ComponentReregisterContext.h"
#include "Dialogs/Dialogs.h"
#include "Components/StaticMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "Engine/StaticMesh.h"
#include "ScopedTransaction.h"
#include "StaticMeshResources.h"
#include "PackageTools.h"
#include "MeshPaintMeshQueries.h"
#include "MeshPaintModeHelpers.h"
#include "MeshPaintSelection.h"
#include "MeshPaintSharedAssetSave.h"
#include "MeshPaintTextureBake.h"
#include "MeshPaintStrokeToolBase.h"
#include "MeshPaintTargetBackend.h"
#include "MeshPaintTextureData.h"
#include "MeshPaintVertexColorImport.h"
#include "MeshPaintVertexColorImportDialog.h"
#include "MeshPaintVertexColorTransfer.h"
#include "MeshPaintVertexColors.h"
#include "MeshPaintViewportSettings.h"
#include "MeshTextureAssetStrokeTool.h"
#include "MeshWorldChannelStrokeTool.h"
#include "MeshTextureStrokeTool.h"
#include "MeshVertexStrokeTool.h"
#include "Modules/ModuleManager.h"
#include "LevelEditor.h"
#include "ToolContextInterfaces.h"
#include "LandscapeComponent.h"
#include "LandscapeNaniteComponent.h"
#include "LandscapeProxy.h"

#include <type_traits>

#include UE_INLINE_GENERATED_CPP_BY_NAME(MeshPaintMode)

#define LOCTEXT_NAMESPACE "MeshPaintMode"

FName UMeshPaintMode::MeshPaintMode_VertexColor = FName(TEXT("VertexColor"));
FName UMeshPaintMode::MeshPaintMode_VertexWeights = FName(TEXT("VertexWeights"));
FName UMeshPaintMode::MeshPaintMode_TextureColor = FName(TEXT("TextureColor"));
FName UMeshPaintMode::MeshPaintMode_TextureAsset = FName(TEXT("Texture"));
FName UMeshPaintMode::MeshPaintMode_WorldChannel = FName(TEXT("WorldChannel"));

FString UMeshPaintMode::VertexColorPaintToolName = TEXT("VertexColorStrokeTool");
FString UMeshPaintMode::VertexWeightPaintToolName = TEXT("VertexWeightStrokeTool");
FString UMeshPaintMode::TextureColorPaintToolName = TEXT("TextureColorStrokeTool");
FString UMeshPaintMode::TextureAssetPaintToolName = TEXT("TextureAssetStrokeTool");
FString UMeshPaintMode::WorldChannelPaintToolName = TEXT("WorldChannelStrokeTool");

/** The vertex palettes work on the vertex colors of the components, so the vertex actions treat them alike. */
static bool IsVertexPalette(const FName InPaletteName)
{
	return InPaletteName == UMeshPaintMode::MeshPaintMode_VertexColor || InPaletteName == UMeshPaintMode::MeshPaintMode_VertexWeights;
}

static bool IsTextureColorPalette(const FName InPaletteName)
{
	return InPaletteName == UMeshPaintMode::MeshPaintMode_TextureColor;
}

UMeshPaintMode* UMeshPaintMode::GetMeshPaintMode()
{
	return Cast<UMeshPaintMode>(GLevelEditorModeTools().GetActiveScriptableMode("MeshPaintMode"));
}

FName UMeshPaintMode::GetValidPaletteName(const FName InName)
{
	if (IsVertexPalette(InName) ||
		InName == UMeshPaintMode::MeshPaintMode_TextureColor ||
		InName == UMeshPaintMode::MeshPaintMode_TextureAsset ||
		InName == UMeshPaintMode::MeshPaintMode_WorldChannel)
	{
		return InName;
	}
	return UMeshPaintMode::MeshPaintMode_VertexColor;
}

/** Whether the active vertex paint tool paints one LOD only, and which LOD it paints. */
static bool IsVertexPaintOnSpecificLOD(int32& OutPaintLODIndex)
{
	OutPaintLODIndex = 0;
	UMeshPaintMode* MeshPaintMode = UMeshPaintMode::GetMeshPaintMode();
	UInteractiveToolManager* ToolManager = MeshPaintMode != nullptr ? MeshPaintMode->GetToolManager() : nullptr;
	if (UMeshVertexStrokeToolBase const* VertexStrokeTool = Cast<UMeshVertexStrokeToolBase>(ToolManager != nullptr ? ToolManager->GetActiveTool(EToolSide::Mouse) : nullptr))
	{
		OutPaintLODIndex = VertexStrokeTool->GetPaintLODIndex();
		return VertexStrokeTool->IsPaintingSpecificLOD();
	}
	return false;
}

void UMeshPaintMode::GetPaletteViewportVisualization(const FName InPaletteName, FMeshPaintViewportVisualization& OutVisualization)
{
	OutVisualization = FMeshPaintViewportVisualization();
	if (IsTextureColorPalette(InPaletteName))
	{
		OutVisualization.PaintMode = EMeshPaintVisualizePaintMode::TextureColor;
	}
	else if (InPaletteName == MeshPaintMode_TextureAsset || InPaletteName == MeshPaintMode_WorldChannel)
	{
		// No texture is picked yet, so nothing is drawn.
		OutVisualization.PaintMode = EMeshPaintVisualizePaintMode::TextureAsset;
	}
}

FName UMeshPaintMode::GetCurrentPaletteName() const
{
	return Toolkit.IsValid() ? Toolkit->GetCurrentPalette() : NAME_None;
}

UMeshPaintStrokeToolBase* UMeshPaintMode::GetActiveStrokeTool() const
{
	UInteractiveToolManager* ToolManager = GetToolManager();
	return ToolManager != nullptr ? Cast<UMeshPaintStrokeToolBase>(ToolManager->GetActiveTool(EToolSide::Left)) : nullptr;
}

UMeshPaintMode::UMeshPaintMode()
	: Super()
{
	SettingsClass = UMeshPaintModeSettings::StaticClass();

	Info = FEditorModeInfo(
		FName(TEXT("MeshPaintMode")),
		LOCTEXT("ModeName", "Mesh Paint"),
		FSlateIcon("EditorStyle", "LevelEditor.MeshPaintMode", "LevelEditor.MeshPaintMode.Small"),
		true,
		600
	);
}

UE::MeshPaintingToolset::FMeshPaintSelection* UMeshPaintMode::GetSelection() const
{
	return (SelectionContext != nullptr) ? SelectionContext->Selection.Get() : nullptr;
}

void UMeshPaintMode::Enter()
{
	Super::Enter();

	GEditor->OnEditorClose().AddUObject(this, &UMeshPaintMode::OnResetViewMode);
	FCoreUObjectDelegates::OnObjectsReplaced.AddUObject(this, &UMeshPaintMode::OnObjectsReplaced);
	ModeSettings = Cast<UMeshPaintModeSettings>(SettingsObject);
	
	// Before the tools and the selection update, which use it.
	SelectionContext = NewObject<UMeshPaintSelectionContext>(this);
	SelectionContext->Selection = MakePimpl<UE::MeshPaintingToolset::FMeshPaintSelection>();
	GetToolManager()->GetContextObjectStore()->AddContextObject(SelectionContext);
	UE::MeshPaintingToolset::FMeshPaintSelection::SetActive(SelectionContext->Selection.Get());

	FMeshPaintEditorModeCommands ToolManagerCommands = FMeshPaintEditorModeCommands::Get();

	RegisterTool(ToolManagerCommands.PaintVertexColor, VertexColorPaintToolName, NewObject<UMeshVertexColorStrokeToolBuilder>(this));
	RegisterTool(ToolManagerCommands.PaintVertexWeight, VertexWeightPaintToolName, NewObject<UMeshVertexWeightStrokeToolBuilder>(this));
	RegisterTool(ToolManagerCommands.PaintTextureColor, TextureColorPaintToolName, NewObject<UMeshTextureStrokeToolBuilder>(this));
	RegisterTool(ToolManagerCommands.PaintTextureAsset, TextureAssetPaintToolName, NewObject<UMeshTextureAssetStrokeToolBuilder>(this));
	RegisterTool(ToolManagerCommands.PaintWorldChannel, WorldChannelPaintToolName, NewObject<UMeshWorldChannelStrokeToolBuilder>(this));

	UpdateSelectedMeshes();

	// Toolkit
	PaletteChangedHandle = Toolkit->OnPaletteChanged().AddUObject(this, &UMeshPaintMode::UpdateOnPaletteChange);

	// disable tool change tracking to activate default tool
	GetToolManager()->ConfigureChangeTrackingMode(EToolChangeTrackingMode::NoChangeTracking);
	Toolkit->SetCurrentPalette(GetValidPaletteName(ModeSettings->DefaultPalette));
	// switch back to full undo / redo tracking mode here if that is behavior we want
	//GetToolManager()->ConfigureChangeTrackingMode(EToolChangeTrackingMode::FullUndoRedo);

	FLevelEditorModule& LevelEditor = FModuleManager::GetModuleChecked<FLevelEditorModule>(FName(TEXT("LevelEditor")));
	LevelEditor.OnRedrawLevelEditingViewports().AddUObject(this, &UMeshPaintMode::UpdateOnMaterialChange);

	FAssetCompilingManager::Get().OnAssetPostCompileEvent().AddUObject(this, &UMeshPaintMode::UpdateOnPostCompile);

	// some global cvars can affect whether painting is valid (nanite on/off etc)
	CVarDelegateHandle = IConsoleManager::Get().RegisterConsoleVariableSink_Handle(FConsoleCommandDelegate::CreateLambda([this]{ bRecacheValidForPaint = true; }));
}

void UMeshPaintMode::Exit()
{
	ModeSettings->DefaultPalette = Toolkit->GetCurrentPalette();

	Toolkit->OnPaletteChanged().Remove(PaletteChangedHandle);
	FCoreUObjectDelegates::OnObjectsReplaced.RemoveAll(this);
	GEditor->OnEditorClose().RemoveAll(this);
	OnResetViewMode();

	const FMeshPaintEditorModeCommands& Commands = FMeshPaintEditorModeCommands::Get();
	const TSharedRef<FUICommandList>& CommandList = Toolkit->GetToolkitCommands();
	for (auto It : Commands.Commands)
	{
		for (const TSharedPtr<const FUICommandInfo> Action : It.Value)
		{
			CommandList->UnmapAction(Action);
		}
	}

	// The tools keep their own pointer to the selection, so the context can leave the store before they shut down.
	// After Super::Exit the mode has no tool manager.
	UInteractiveToolManager* ToolManager = GetToolManager();
	if (SelectionContext != nullptr && ToolManager != nullptr && ToolManager->GetContextObjectStore() != nullptr)
	{
		ToolManager->GetContextObjectStore()->RemoveContextObject(SelectionContext);
	}

	Super::Exit();

	// The tools have shut down. Destroying the selection gives back the forced LODs and removes the adapters.
	if (SelectionContext != nullptr)
	{
		UE::MeshPaintingToolset::FMeshPaintSelection::SetActive(nullptr);
		SelectionContext->Selection.Reset();
		SelectionContext = nullptr;
	}

	FLevelEditorModule& LevelEditor = FModuleManager::GetModuleChecked<FLevelEditorModule>(FName(TEXT("LevelEditor")));
	LevelEditor.OnRedrawLevelEditingViewports().RemoveAll(this);

	FAssetCompilingManager::Get().OnAssetPostCompileEvent().RemoveAll(this);

	IConsoleManager::Get().UnregisterConsoleVariableSink_Handle(CVarDelegateHandle);
	CVarDelegateHandle = {};
}

void UMeshPaintMode::CreateToolkit()
{
	Toolkit = MakeShareable(new FMeshPaintModeToolkit);
}

void UMeshPaintMode::Tick(FEditorViewportClient* ViewportClient, float DeltaTime)
{
	if (bRecacheDataSizes)
	{
		UpdateCachedDataSizes();
	}

	if (bRecacheValidForPaint)
	{
		if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
		{
			Selection->UpdatePaintSupportState();
		}
		bRecacheValidForPaint = false;
	}

	// Close the active paint tool if selection (or other state) changes mean that it's not longer valid to paint.
	// For example if the selected component or it's materials no longer supports texture painting.
	EndPaintToolIfNoLongerValid();

	// Selection is handled by the level editor, so there is no tool until the selection supports painting.
	// Start the paint tool for the current palette as soon as it can be built.
	if (GetToolManager()->GetActiveTool(EToolSide::Mouse) == nullptr)
	{
		ActivateDefaultTool();
	}

	// Make sure that correct tab is visible for the current tool.
	UInteractiveTool const* ActiveTool = GetToolManager()->GetActiveTool(EToolSide::Mouse);
	const FString ActiveToolName = GetToolManager()->GetActiveToolName(EToolSide::Mouse);

	FName ActiveTab = Toolkit->GetCurrentPalette();
	FName TargetTab = ActiveTab;
	
	if (ActiveToolName == VertexColorPaintToolName)
	{
		TargetTab = MeshPaintMode_VertexColor;
	}
	else if (ActiveToolName == VertexWeightPaintToolName)
	{
		TargetTab = MeshPaintMode_VertexWeights;
	}
	else if (ActiveToolName == TextureColorPaintToolName)
	{
		TargetTab = MeshPaintMode_TextureColor;
	}
	else if (ActiveToolName == TextureAssetPaintToolName)
	{
		TargetTab = MeshPaintMode_TextureAsset;
	}
	else if (ActiveToolName == WorldChannelPaintToolName)
	{
		TargetTab = MeshPaintMode_WorldChannel;
	}

	if (TargetTab != ActiveTab)
	{
		Toolkit->SetCurrentPalette(TargetTab);
	}

	if (ViewportClient->IsPerspective())
	{
		// Make sure perspective viewports are still set to real-time
		UE::MeshPaintEditorMode::SetRealtimeViewport(ViewportClient, true);

		// Set viewport show flags
		UE::MeshPaintEditorMode::SetViewportColorMode(ModeSettings->ColorViewMode, ViewportClient, ActiveTool);
	}
}

TMap<FName, TArray<TSharedPtr<FUICommandInfo>>> UMeshPaintMode::GetModeCommands() const
{
	return FMeshPaintEditorModeCommands::GetCommands();
}

void UMeshPaintMode::BindCommands()
{
	const FMeshPaintEditorModeCommands& Commands = FMeshPaintEditorModeCommands::Get();
	const TSharedRef<FUICommandList>& CommandList = Toolkit->GetToolkitCommands();

	CommandList->MapAction(Commands.SwapColor, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::SwapColors),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanSwapColors)));

 	CommandList->MapAction(Commands.FillVertex,	FUIAction(
 		FExecuteAction::CreateUObject(this, &UMeshPaintMode::FillVertexColors),
 		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanFillVertexColors)));

 	CommandList->MapAction(Commands.FillTexture, FUIAction(
 		FExecuteAction::CreateUObject(this, &UMeshPaintMode::FillTexture),
 		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanFillTexture)));

 	CommandList->MapAction(Commands.PropagateMesh, FUIAction(
 		FExecuteAction::CreateUObject(this, &UMeshPaintMode::PropagateVertexColorsToMesh),
 		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanPropagateVertexColorsToMesh)));

	CommandList->MapAction(Commands.PropagateLODs, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::PropagateVertexColorsToLODs),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanPropagateVertexColorsToLODs)));

	CommandList->MapAction(Commands.SaveVertex,	FUIAction(
			FExecuteAction::CreateUObject(this, &UMeshPaintMode::SaveVertexColorsToAssets),
			FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanSaveVertexColorsToAssets)));

 	CommandList->MapAction(Commands.SaveTexture, FUIAction(
 		FExecuteAction::CreateUObject(this, &UMeshPaintMode::SaveTexturePackages),
 		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanSaveTexturePackages)));

	CommandList->MapAction(Commands.ExportTexture, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::SaveMeshPaintTextureToSharedAsset),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanSaveMeshPaintTextureToSharedAsset)));

	CommandList->MapAction(Commands.Add, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::AddMeshPaintTextures),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanAddMeshPaintTextures)));

	CommandList->MapAction(Commands.RemoveVertex, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::RemoveInstanceVertexColors),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanRemoveInstanceVertexColors)));

	CommandList->MapAction(Commands.RemoveTexture, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::RemoveMeshPaintTexture),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanRemoveMeshPaintTextures)));

 	CommandList->MapAction(Commands.Copy, FUIAction(
 		FExecuteAction::CreateUObject(this, &UMeshPaintMode::Copy),
 		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanCopy)));

	CommandList->MapAction(Commands.Paste, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::Paste),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanPaste)));

	CommandList->MapAction(Commands.Import, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ImportVertexColorsFromFile),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanImportVertexColorsFromFile)));

	CommandList->MapAction(Commands.GetTextureColors, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ImportVertexColorsFromMeshPaintTexture),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanImportVertexColorsFromMeshPaintTexture)));

	CommandList->MapAction(Commands.GetVertexColors, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ImportMeshPaintTextureFromVertexColors),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanImportMeshPaintTextureFromVertexColors)));

	CommandList->MapAction(Commands.FixVertex, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::FixVertexColors),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanFixVertexColors)));

	CommandList->MapAction(Commands.FixTexture, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::FixTextureColors),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanFixTextureColors)));

	CommandList->MapAction(Commands.PreviousLOD, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::CycleMeshLODs, -1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanCycleMeshLODs)));

	CommandList->MapAction(Commands.NextLOD, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::CycleMeshLODs, 1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanCycleMeshLODs)));

	CommandList->MapAction(Commands.PreviousTexture, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::CycleTextures, -1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanCycleTextures)));

	CommandList->MapAction(Commands.NextTexture, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::CycleTextures, 1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanCycleTextures)));

	CommandList->MapAction(Commands.IncreaseBrushRadius, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ChangeBrushRadius, 1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanChangeBrush),
		EUIActionRepeatMode::RepeatEnabled));
	
	CommandList->MapAction(Commands.DecreaseBrushRadius, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ChangeBrushRadius, -1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanChangeBrush),
		EUIActionRepeatMode::RepeatEnabled));

	CommandList->MapAction(Commands.IncreaseBrushStrength, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ChangeBrushStrength, 1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanChangeBrush),
		EUIActionRepeatMode::RepeatEnabled));
	
	CommandList->MapAction(Commands.DecreaseBrushStrength, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ChangeBrushStrength, -1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanChangeBrush),
		EUIActionRepeatMode::RepeatEnabled));

	CommandList->MapAction(Commands.IncreaseBrushFalloff, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ChangeBrushFalloff, 1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanChangeBrush),
		EUIActionRepeatMode::RepeatEnabled));

	CommandList->MapAction(Commands.DecreaseBrushFalloff, FUIAction(
		FExecuteAction::CreateUObject(this, &UMeshPaintMode::ChangeBrushFalloff, -1),
		FCanExecuteAction::CreateUObject(this, &UMeshPaintMode::CanChangeBrush),
		EUIActionRepeatMode::RepeatEnabled));
}

void UMeshPaintMode::OnToolStarted(UInteractiveToolManager* Manager, UInteractiveTool* Tool)
{
	FMeshPaintingToolActionCommands::UpdateToolCommandBinding(Tool, Toolkit->GetToolkitCommands(), false);

	if (UMeshVertexStrokeToolBase* VertexStrokeTool = Cast<UMeshVertexStrokeToolBase>(GetToolManager()->GetActiveTool(EToolSide::Left)))
	{
		// A stroke can create or resize the instance colors, which the size readout shows.
		VertexStrokeTool->OnStrokeCommitted().AddWeakLambda(this, [this]()
		{
			bRecacheDataSizes = true;
		});
	}
}

void UMeshPaintMode::OnToolEnded(UInteractiveToolManager* Manager, UInteractiveTool* Tool)
{
	FMeshPaintingToolActionCommands::UpdateToolCommandBinding(Tool, Toolkit->GetToolkitCommands(), true);
	// First update your bindings, then call the base behavior
	Super::OnToolEnded(Manager, Tool);
}

void UMeshPaintMode::ActorSelectionChangeNotify()
{
	UpdateSelectedMeshes();
}

void UMeshPaintMode::ElementSelectionChangeNotify()
{
	UpdateSelectedMeshes();
}

void UMeshPaintMode::ActorPropChangeNotify()
{
	// Setting change on selected components can change whether they are valid for painting.
	bRecacheValidForPaint = true;
	// It can also change their paint geometry, a spline mesh's shape or a geometry collection's visible pieces, so the tools
	// build their adapters again. Refresh removes the old adapters first, they put back what they changed on the components.
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
	{
		Selection->Refresh();
	}
}

void UMeshPaintMode::UpdateSelectedMeshes()
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
	{
		Selection->Reset();
		Selection->AddSelectedComponents(GetSelectedComponents<UMeshComponent>());
		Selection->SetNeedsRecache();
	}
	
	bRecacheDataSizes = true;
	bRecacheValidForPaint = true;
}

void UMeshPaintMode::EndPaintToolIfNoLongerValid()
{
	bool bInvalidTool = false;

	UInteractiveToolManager* ToolManager = GetToolManager();
	UMeshPaintStrokeToolBase const* Tool = (ToolManager == nullptr) ? nullptr : Cast<UMeshPaintStrokeToolBase>(ToolManager->GetActiveTool(EToolSide::Mouse));
	if (Tool != nullptr)
	{
		bInvalidTool = !Tool->IsValidForSelection();
	}

	if (bInvalidTool)
	{
		GetInteractiveToolsContext()->EndTool(EToolShutdownType::Accept);
		ActivateDefaultTool();
	}
}

void UMeshPaintMode::UpdateOnMaterialChange(bool bInvalidateHitProxies)
{
	// Need to recheck whether the current material supports texture paint.
	bRecacheValidForPaint = true;
}

void UMeshPaintMode::UpdateOnPostCompile(const TArray<FAssetCompileData>& Data)
{
	// Can happen after add/remove nanite data.
	bRecacheValidForPaint = true;
}

void UMeshPaintMode::OnObjectsReplaced(const TMap<UObject*, UObject*>& InOldToNewInstanceMap)
{
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
	{
		Selection->ClearSelectedComponents();
		Selection->Refresh();
		UpdateSelectedMeshes();
	}
}

void UMeshPaintMode::FillVertexColors()
{
	if (CanFillVertexColors())
	{
		GetActiveStrokeTool()->Fill();
	}
}

void UMeshPaintMode::PropagateVertexColorsToMesh()
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	FSuppressableWarningDialog::FSetupInfo SetupInfo(LOCTEXT("PushInstanceVertexColorsPrompt_Message", "This operation copies vertex colors from LOD 0 of the selected instance to all LODs of the source asset, overwriting any existing vertex colors.\n\nThis change will also propagate to all other instances of the same asset that do not have custom vertex colors."),
		LOCTEXT("PushInstanceVertexColorsPrompt_Title", "Warning: Overwriting Vertex Colors on Source Asset"), "Warning_PushInstanceVertexColorsPrompt");

	SetupInfo.ConfirmText = LOCTEXT("PushInstanceVertexColorsPrompt_ConfirmText", "Overwrite");
	SetupInfo.CancelText = LOCTEXT("PushInstanceVertexColorsPrompt_CancelText", "Cancel");
	SetupInfo.CheckBoxText = LOCTEXT("PushInstanceVertexColorsPrompt_CheckBoxText", "Always overwrite source asset without prompting");

	FSuppressableWarningDialog VertexColorCopyWarning(SetupInfo);

	// Prompt the user to see if they really want to push the vert colors to the source mesh and to explain
	// the ramifications of doing so. This uses a suppressible dialog so that the user has the choice to always ignore the warning.
	if (VertexColorCopyWarning.ShowModal() != FSuppressableWarningDialog::Cancel)
	{
		FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionPropogateColors", "Propagating Vertex Colors To Source Meshes"));
		UE::MeshPaintingCore::PropagateVertexColorsToAsset(StaticMeshComponents);
	}
}

bool UMeshPaintMode::CanPropagateVertexColorsToMesh() const
{
	// Check whether or not our selected Static Mesh Components contain instance based vertex colors (only these can be propagated to the base mesh)
	int32 PaintLODIndex = 0;
	IsVertexPaintOnSpecificLOD(PaintLODIndex);
	return UE::MeshPaintingCore::CanPropagateVertexColorsToAsset(GetSelectedComponents<UStaticMeshComponent>(), PaintLODIndex);
}

void UMeshPaintMode::ImportVertexColorsFromFile()
{
	const TArray<UMeshComponent*> MeshComponents = GetSelectedComponents<UMeshComponent>();
	if (MeshComponents.Num() == 1)
	{
		/** Import vertex color to single selected mesh component */
		FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionImportColors", "Importing Vertex Colors From Texture"));
		UE::MeshPaintEditorMode::ImportVertexColorsFromTextureWithDialog(MeshComponents[0]);
	}

	bRecacheDataSizes = true;
}

namespace UE::MeshPaintEditorMode::Private
{
	/** The assets the selected components show, which hold the vertex colors painted on them. */
	static TArray<UObject*> GetSourceAssets(TConstArrayView<UMeshComponent*> InComponents)
	{
		TArray<UObject*> SourceAssets;
		UMeshPaintMode const* MeshPaintMode = UMeshPaintMode::GetMeshPaintMode();
		UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = (MeshPaintMode != nullptr) ? MeshPaintMode->GetSelection() : nullptr;
		if (Selection == nullptr)
		{
			return SourceAssets;
		}
		for (UMeshComponent* Component : InComponents)
		{
			const TSharedPtr<IMeshPaintComponentAdapter> Adapter = Selection->GetAdapterForComponent(Component);
			UObject* SourceAsset = Adapter.IsValid() ? Adapter->GetSourceAsset() : nullptr;
			if (SourceAsset != nullptr)
			{
				SourceAssets.AddUnique(SourceAsset);
			}
		}
		return SourceAssets;
	}
}

void UMeshPaintMode::SaveVertexColorsToAssets()
{
	/** Try and save outstanding dirty packages for currently selected mesh components */
	const TArray<UObject*> ObjectsToSave = UE::MeshPaintEditorMode::Private::GetSourceAssets(GetSelectedComponents<UMeshComponent>());
	if (ObjectsToSave.Num() > 0)
	{
		UPackageTools::SavePackagesForObjects(ObjectsToSave);
	}
}

bool UMeshPaintMode::CanSaveVertexColorsToAssets() const
{
	// Check whether or not any of our selected mesh components contain mesh objects which require saving
	for (UObject const* SourceAsset : UE::MeshPaintEditorMode::Private::GetSourceAssets(GetSelectedComponents<UMeshComponent>()))
	{
		if (SourceAsset->GetOutermost()->IsDirty())
		{
			return true;
		}
	}
	return false;
}

bool UMeshPaintMode::CanRemoveInstanceVertexColors() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	int32 PaintingMeshLODIndex = 0;
	IsVertexPaintOnSpecificLOD(PaintingMeshLODIndex);
	int32 NumValidMeshes = 0;
	// Retrieve per instance vertex color information (only valid if the component contains actual instance vertex colors)
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component != nullptr && Component->GetStaticMesh() != nullptr && Component->GetStaticMesh()->GetNumLODs() > (int32)PaintingMeshLODIndex)
		{
			uint32 BufferSize = UE::MeshPaintingCore::GetVertexColorBufferSize(*Component, PaintingMeshLODIndex, true);

			if (BufferSize > 0)
			{
				++NumValidMeshes;
			}
		}
	}

	return (NumValidMeshes != 0);
}

bool UMeshPaintMode::CanPasteInstanceVertexColors() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	return UE::MeshPaintingCore::CanPasteInstanceVertexColors(StaticMeshComponents, UE::MeshPaintingCore::GetMeshPaintClipboard().VertexColors);
}

bool UMeshPaintMode::CanCopyInstanceVertexColors() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	int32 PaintingMeshLODIndex = 0;
	IsVertexPaintOnSpecificLOD(PaintingMeshLODIndex);

	return UE::MeshPaintingCore::CanCopyInstanceVertexColors(StaticMeshComponents, PaintingMeshLODIndex);

}

/**
 * Whether a paintable component holds vertex colors painted on a LOD of its own. Asked of the components, not of the
 * flag the subsystem caches with the selection, which is stale after a stroke on a LOD.
 */
static bool DoPaintableComponentsContainPerLODColors(UE::MeshPaintingToolset::FMeshPaintSelection const& InSelection)
{
	for (UMeshComponent* Component : InSelection.GetPaintableComponents())
	{
		if (Component != nullptr && UE::MeshPaintingCore::DoesMeshComponentContainPerLODColors(*Component))
		{
			return true;
		}
	}
	return false;
}

bool UMeshPaintMode::CanPropagateVertexColorsToLODs() const
{
	int32 PaintLODIndex = 0;
	if (!IsVertexPaintOnSpecificLOD(PaintLODIndex))
	{
		return true;
	}

	// A LOD painted on its own leaves the other LODs behind, LOD 0 included: any mesh with more than one LOD can be
	// brought back in step.
	UE::MeshPaintingToolset::FMeshPaintSelection const* Selection = GetSelection();
	if (Selection == nullptr)
	{
		return false;
	}
	for (UMeshComponent* Component : Selection->GetPaintableComponents())
	{
		if (Component != nullptr && UE::MeshPaintingCore::GetNumberOfLODs(*Component) > 1)
		{
			return true;
		}
	}
	return false;
}

void UMeshPaintMode::CopyInstanceVertexColors()
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	TArray<FPerComponentVertexColorData> CopiedColorsByComponent;
	UE::MeshPaintingCore::CopyVertexColors(StaticMeshComponents, CopiedColorsByComponent);
	UE::MeshPaintingCore::GetMeshPaintClipboard().VertexColors = MoveTemp(CopiedColorsByComponent);
}

void UMeshPaintMode::PasteInstanceVertexColors()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionPasteInstColors", "Pasting Per-Instance Vertex Colors"));
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	UE::MeshPaintingCore::PasteVertexColors(StaticMeshComponents, UE::MeshPaintingCore::GetMeshPaintClipboard().VertexColors);
	
	bRecacheDataSizes = true;
}

void UMeshPaintMode::FixVertexColors()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionFixInstColors", "Fixing Per-Instance Vertex Colors"));
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		Component->FixupOverrideColorsIfNecessary();
	}

	bRecacheDataSizes = true;
}

bool UMeshPaintMode::CanFixVertexColors() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	bool bAnyMeshNeedsFixing = false;
	/** Check if there are any static mesh components which require fixing */
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		bAnyMeshNeedsFixing |= Component->RequiresOverrideVertexColorsFixup();
	}

	return bAnyMeshNeedsFixing;
}

void UMeshPaintMode::RemoveInstanceVertexColors()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionRemoveInstColors", "Removing Per-Instance Vertex Colors"));
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component != nullptr)
		{
			UE::MeshPaintingCore::RemoveComponentInstanceVertexColors(*Component);
		}
	}

	bRecacheDataSizes = true;
}


void UMeshPaintMode::PropagateVertexColorsToLODs()
{
	//Only show the lost data warning if there is actually some data to lose
	bool bAbortChange = false;
	UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection();
	if (Selection == nullptr)
	{
		return;
	}
	TArray<UMeshComponent*> PaintableComponents = Selection->GetPaintableComponents();
	const bool bSelectionContainsPerLODColors = DoPaintableComponentsContainPerLODColors(*Selection);
	if (bSelectionContainsPerLODColors)
	{
		//Warn the user they will lose custom painting data
		FSuppressableWarningDialog::FSetupInfo SetupInfo(LOCTEXT("LooseLowersLODsVertexColorsPrompt_Message", "This operation copies vertex colors from LOD 0 to all other LODs in this instance, overwriting any existing vertex colors.\n\nAt least one LOD has custom vertex colors that will be lost."),
			LOCTEXT("LooseLowersLODsVertexColorsPrompt_Title", "Warning: Overwriting Vertex Colors on LODs"), "Warning_LooseLowersLODsVertexColorsPrompt");

		SetupInfo.ConfirmText = LOCTEXT("LooseLowersLODsVertexColorsPrompt_ConfirmText", "Overwrite");
		SetupInfo.CancelText = LOCTEXT("LooseLowersLODsVertexColorsPrompt_CancelText", "Cancel");
		SetupInfo.CheckBoxText = LOCTEXT("LooseLowersLODsVertexColorsPrompt_CheckBoxText", "Always overwrite LODs without prompting");

		FSuppressableWarningDialog LooseLowersLODsVertexColorsWarning(SetupInfo);

		// Prompt the user to see if they really want to propagate the base lod vert colors to the lowers LODs.
		if (LooseLowersLODsVertexColorsWarning.ShowModal() == FSuppressableWarningDialog::Cancel)
		{
			bAbortChange = true;
		}
		else
		{
			// Reset the state flag as we'll be removing all per-lod colors 
			Selection->ClearPerLODColorsFlag();
			UE::MeshPaintingCore::RemovePerLODColors(PaintableComponents);
		}
	}

	//The user cancel the change, avoid changing the value
	if (bAbortChange)
	{
		return;
	}

	for (UMeshComponent* SelectedComponent : PaintableComponents)
	{
		if (SelectedComponent)
		{
			TSharedPtr<IMeshPaintComponentAdapter> MeshAdapter = Selection->GetAdapterForComponent(SelectedComponent);
			UE::MeshPaintingCore::ApplyVertexColorsToAllLODs(*MeshAdapter, SelectedComponent);
			FComponentReregisterContext ReregisterContext(SelectedComponent);
		}
	}

	bRecacheDataSizes = true;
	
	Selection->Refresh();
}

template<typename ComponentClass>
TArray<ComponentClass*> UMeshPaintMode::GetSelectedComponents() const
{
	FToolBuilderState SelectionState;
	GetToolManager()->GetContextQueriesAPI()->GetCurrentSelectionState(SelectionState);

	TArray<ComponentClass*> Components;
	for (int32 SelectionIndex = 0; SelectionIndex < SelectionState.SelectedComponents.Num(); ++SelectionIndex)
	{
		ComponentClass* SelectedComponent = Cast<ComponentClass>(SelectionState.SelectedComponents[SelectionIndex]);
		if (SelectedComponent)
		{
			Components.AddUnique(SelectedComponent);
		}
	}

	if (Components.Num() == 0)
	{
		for (AActor* SelectedActor : SelectionState.SelectedActors)
		{
			if (SelectedActor)
			{
				// Code inside branch is only useful and compiles when ULandscapeNaniteComponent is derived from ComponentClass.
				if constexpr (std::is_base_of_v<ComponentClass, ULandscapeNaniteComponent>)
				{
					// Selected landscape actors may contain many mesh components that we are not interested in (landscape grass, spline etc).
					// To avoid performance/selection issues we assume that we only want to paint on the Nanite Landscape Components.
					if (SelectedActor->IsA<ALandscapeProxy>())
					{
						TInlineComponentArray<ULandscapeNaniteComponent*> ActorComponents;
						SelectedActor->GetComponents(ActorComponents);
						for (ULandscapeNaniteComponent* Component : ActorComponents)
						{
							Components.AddUnique(Component);
						}
						
						continue;
					}
				}

				TInlineComponentArray<ComponentClass*> ActorComponents;
				SelectedActor->GetComponents(ActorComponents);
				for (ComponentClass* Component : ActorComponents)
				{
					Components.AddUnique(Component);
				}
			}
		}
	}

	return Components;
}

template TArray<UStaticMeshComponent*> UMeshPaintMode::GetSelectedComponents<UStaticMeshComponent>() const;
template TArray<USkeletalMeshComponent*> UMeshPaintMode::GetSelectedComponents<USkeletalMeshComponent>() const;
template TArray<UMeshComponent*> UMeshPaintMode::GetSelectedComponents<UMeshComponent>() const;
template TArray<UGeometryCollectionComponent*> UMeshPaintMode::GetSelectedComponents<UGeometryCollectionComponent>() const;

void UMeshPaintMode::UpdateCachedDataSizes()
{
	CachedVertexDataSize = 0;
	CachedMeshPaintTextureResourceSize = 0;
	CachedMeshPaintTextureAssetUsageCount = 0;

	const bool bInstance = true;
	{
		// A shared asset can be resolved by more than one selected component; count it once.
		TSet<UTexture const*> CountedMeshPaintTextures;

		const TArray<UMeshComponent*> MeshComponents = GetSelectedComponents<UMeshComponent>();
		for (UMeshComponent* MeshComponent : MeshComponents)
		{
			int32 NumLODs = UE::MeshPaintingCore::GetNumberOfLODs(*MeshComponent);
			for (int32 LODIndex = 0; LODIndex < NumLODs; ++LODIndex)
			{
				CachedVertexDataSize += UE::MeshPaintingCore::GetVertexColorBufferSize(*MeshComponent, LODIndex, bInstance);
			}

			bool bAlreadyCounted = false;
			if (UTexture const* MeshPaintTexture = MeshComponent->GetMeshPaintTexture())
			{
				CountedMeshPaintTextures.Add(MeshPaintTexture, &bAlreadyCounted);
			}
			if (!bAlreadyCounted)
			{
				CachedMeshPaintTextureResourceSize += UE::MeshPaintingCore::GetMeshPaintTextureResourceSize(*MeshComponent);
			}
		}

		const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
		if (StaticMeshComponents.Num() == 1 && StaticMeshComponents[0]->MeshPaintTextureAsset != nullptr)
		{
			CachedMeshPaintTextureAssetUsageCount = UE::MeshPaintingCore::GetMeshPaintTextureAssetUsageCount(*StaticMeshComponents[0]->MeshPaintTextureAsset);
		}
	}

	bRecacheDataSizes = false;
}

void UMeshPaintMode::CycleMeshLODs(int32 Direction)
{
	if (UMeshVertexStrokeToolBase* VertexStrokeTool = Cast<UMeshVertexStrokeToolBase>(GetToolManager()->GetActiveTool(EToolSide::Left)))
	{
		FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_CycleLOD", "Changed Current LOD"));
		VertexStrokeTool->CycleMeshLODs(Direction);
	}
}

void UMeshPaintMode::CycleTextures(int32 Direction)
{
	if (UMeshPaintStrokeToolBase* StrokeTool = GetActiveStrokeTool())
	{
		StrokeTool->CycleTextures(Direction);
	}
}

bool UMeshPaintMode::CanCycleTextures() const
{
	UMeshPaintStrokeToolBase const* StrokeTool = GetActiveStrokeTool();
	return StrokeTool != nullptr && StrokeTool->CanCycleTextures();
}

void UMeshPaintMode::ChangeBrushRadius(int32 Direction)
{
	UInteractiveTool* ActiveTool = GetToolManager()->GetActiveTool(EToolSide::Left);
	if (UMeshPaintStrokeToolBase* StrokeTool = Cast<UMeshPaintStrokeToolBase>(ActiveTool))
	{
		FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_ChangeBrushRadius", "Changed Brush Radius"));
		if (Direction > 0)
		{
			StrokeTool->IncreaseBrushRadiusAction();
		}
		else
		{
			StrokeTool->DecreaseBrushRadiusAction();
		}
	}
}

void UMeshPaintMode::ChangeBrushStrength(int32 Direction)
{
	UInteractiveTool* ActiveTool = GetToolManager()->GetActiveTool(EToolSide::Left);
	if (UMeshPaintStrokeToolBase* StrokeTool = Cast<UMeshPaintStrokeToolBase>(ActiveTool))
	{
		FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_ChangeBrushStrength", "Changed Brush Strength"));
		if (Direction > 0)
		{
			StrokeTool->IncreaseBrushStrengthAction();
		}
		else
		{
			StrokeTool->DecreaseBrushStrengthAction();
		}
	}
}

void UMeshPaintMode::ChangeBrushFalloff(int32 Direction)
{
	UInteractiveTool* ActiveTool = GetToolManager()->GetActiveTool(EToolSide::Left);
	if (UMeshPaintStrokeToolBase* StrokeTool = Cast<UMeshPaintStrokeToolBase>(ActiveTool))
	{
		// More falloff is a softer brush, which the stroke tools express as less hardness.
		FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_ChangeBrushFalloff", "Changed Brush Falloff"));
		if (Direction > 0)
		{
			StrokeTool->MakeBrushSofterAction();
		}
		else
		{
			StrokeTool->MakeBrushHarderAction();
		}
	}
}

bool UMeshPaintMode::CanChangeBrush() const
{
	UInteractiveTool const* ActiveTool = GetToolManager()->GetActiveTool(EToolSide::Left);
	return Cast<UMeshPaintStrokeToolBase>(ActiveTool) != nullptr;
}

FString UMeshPaintMode::GetPaintToolNameForPalette(const FName InPaletteName)
{
	if (InPaletteName == UMeshPaintMode::MeshPaintMode_VertexColor)
	{
		return VertexColorPaintToolName;
	}
	if (InPaletteName == UMeshPaintMode::MeshPaintMode_VertexWeights)
	{
		return VertexWeightPaintToolName;
	}
	if (InPaletteName == UMeshPaintMode::MeshPaintMode_TextureColor)
	{
		return TextureColorPaintToolName;
	}
	if (InPaletteName == UMeshPaintMode::MeshPaintMode_TextureAsset)
	{
		return TextureAssetPaintToolName;
	}
	if (InPaletteName == UMeshPaintMode::MeshPaintMode_WorldChannel)
	{
		return WorldChannelPaintToolName;
	}
	return FString();
}

bool UMeshPaintMode::StartPaintToolForPalette(const FName InPaletteName)
{
	const FString PaintToolName = GetPaintToolNameForPalette(InPaletteName);
	if (PaintToolName.IsEmpty())
	{
		return false;
	}
	if (GetToolManager()->GetActiveToolName(EToolSide::Mouse) == PaintToolName)
	{
		return true;
	}
	if (!GetInteractiveToolsContext()->CanStartTool(PaintToolName))
	{
		return false;
	}

	GetInteractiveToolsContext()->StartTool(PaintToolName);
	return true;
}

void UMeshPaintMode::ActivateDefaultTool()
{
	StartPaintToolForPalette(Toolkit->GetCurrentPalette());
}

void UMeshPaintMode::UpdateOnPaletteChange(FName NewPaletteName)
{
	UpdateSelectedMeshes();

	if (!StartPaintToolForPalette(NewPaletteName) && GetToolManager()->GetActiveTool(EToolSide::Mouse) != nullptr)
	{
		// Leaving another palette's tool active would make Tick switch the palette back to it.
		// Tick starts the new palette's tool once the selection supports it.
		GetInteractiveToolsContext()->EndTool(EToolShutdownType::Accept);
	}
}

void UMeshPaintMode::FillTexture()
{
	if (CanFillTexture())
	{
		GetActiveStrokeTool()->Fill();
	}
}

void UMeshPaintMode::OnResetViewMode()
{
	// Reset viewport color mode and realtime override for all active viewports
	for (FEditorViewportClient* ViewportClient : GEditor->GetAllViewportClients())
	{
		if (!ViewportClient || ViewportClient->GetModeTools() != GetModeManager())
		{
			continue;
		}

		UE::MeshPaintEditorMode::SetViewportColorMode(EMeshPaintDataColorViewMode::Normal, ViewportClient, nullptr);
		UE::MeshPaintEditorMode::SetRealtimeViewport(ViewportClient, false);
	}
}

bool UMeshPaintMode::IsInPaintTool() const
{
	return GetActiveStrokeTool() != nullptr;
}

void UMeshPaintMode::SwapColors()
{
	UMeshPaintStrokeToolBase* StrokeTool = GetActiveStrokeTool();
	if (StrokeTool != nullptr && StrokeTool->CanSwapColors())
	{
		StrokeTool->SwapColors();
	}
}

bool UMeshPaintMode::CanSwapColors() const
{
	UMeshPaintStrokeToolBase const* StrokeTool = GetActiveStrokeTool();
	return StrokeTool != nullptr && StrokeTool->CanSwapColors();
}

// Fill Vertex and Fill Texture each reach only their own kind of tool, so a key bound to one never fills the other's data.
bool UMeshPaintMode::CanFillVertexColors() const
{
	UMeshPaintStrokeToolBase const* StrokeTool = GetActiveStrokeTool();
	return StrokeTool != nullptr && StrokeTool->IsA<UMeshVertexStrokeToolBase>() && StrokeTool->CanFill();
}

bool UMeshPaintMode::CanFillTexture() const
{
	UMeshPaintStrokeToolBase const* StrokeTool = GetActiveStrokeTool();
	return StrokeTool != nullptr && !StrokeTool->IsA<UMeshVertexStrokeToolBase>() && StrokeTool->CanFill();
}

void UMeshPaintMode::SaveTexturePackages()
{
	TArray<UObject*> TexturesToSave;
	if (UMeshPaintStrokeToolBase const* StrokeTool = GetActiveStrokeTool())
	{
		StrokeTool->GetModifiedTexturesToSave(TexturesToSave);
	}
	if (TexturesToSave.Num())
	{
		UPackageTools::SavePackagesForObjects(TexturesToSave);
	}
}

bool UMeshPaintMode::CanSaveTexturePackages() const
{
	TArray<UObject*> TexturesToSave;
	if (UMeshPaintStrokeToolBase const* StrokeTool = GetActiveStrokeTool())
	{
		StrokeTool->GetModifiedTexturesToSave(TexturesToSave);
	}
	return TexturesToSave.Num() > 0;
}

bool UMeshPaintMode::CanSaveMeshPaintTextureToSharedAsset() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	return StaticMeshComponents.Num() == 1
		&& StaticMeshComponents[0]->MeshPaintTextureAsset == nullptr
		&& StaticMeshComponents[0]->GetMeshPaintTexture() != nullptr;
}

void UMeshPaintMode::SaveMeshPaintTextureToSharedAsset()
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	if (StaticMeshComponents.Num() != 1)
	{
		return;
	}

	UE::MeshPaintEditorMode::SaveMeshPaintTextureToSharedAsset(StaticMeshComponents[0]);

	bRecacheDataSizes = true;
	bRecacheValidForPaint = true;
}

void UMeshPaintMode::AddMeshPaintTextures()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionAddMeshPaintTexture", "Creating Mesh Paint Texture"));
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		UE::MeshPaintingCore::CreateComponentMeshPaintTexture(Component);
	}

	// The paint tool may already be active for the part of the selection that had textures, so it must recache the new ones.
	UpdateSelectedMeshes();
}

bool UMeshPaintMode::CanAddMeshPaintTextures() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component->GetMeshPaintTexture() == nullptr && Component->CanMeshPaintTextureColors())
		{
			return true;
		}
	}
	return false;
}

void UMeshPaintMode::RemoveMeshPaintTexture()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionRemoveMeshPaintTexture", "Removing Mesh Paint Texture"));
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component != nullptr)
		{
			UE::MeshPaintingCore::RemoveComponentMeshPaintTexture(*Component);
		}
	}

	bRecacheDataSizes = true;
	bRecacheValidForPaint = true;
}

bool UMeshPaintMode::CanRemoveMeshPaintTextures() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component->GetMeshPaintTexture() != nullptr)
		{
			return true;
		}
	}
	return false;
}

void UMeshPaintMode::CopyMeshPaintTexture()
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	if (StaticMeshComponents.Num() > 0)
	{
		if (UTexture* Texture = StaticMeshComponents[0]->GetMeshPaintTexture())
		{
			UE::MeshPaintingCore::CopyTextureToClipboard(*Texture);
		}
	}
}

bool UMeshPaintMode::CanCopyMeshPaintTexture() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	if (StaticMeshComponents.Num() == 1 && StaticMeshComponents[0]->GetMeshPaintTexture() != nullptr && StaticMeshComponents[0]->CanMeshPaintTextureColors())
	{
		return true;
	}
	return false;
}

void UMeshPaintMode::Copy()
{
	FName PaletteName = Toolkit->GetCurrentPalette();
	if (IsVertexPalette(PaletteName))
	{
		CopyInstanceVertexColors();
	}
	else if (IsTextureColorPalette(PaletteName))
	{
		CopyMeshPaintTexture();
	}
}

bool UMeshPaintMode::CanCopy() const
{
	FName PaletteName = Toolkit->GetCurrentPalette();
	if (IsVertexPalette(PaletteName))
	{
		return CanCopyInstanceVertexColors();
	}
	else if (IsTextureColorPalette(PaletteName))
	{
		return CanCopyMeshPaintTexture();
	}
	return false;
}

void UMeshPaintMode::PasteMeshPaintTexture()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionPasteMeshPaintTexture", "Pasting Texture Colors"));
	FImage const& Image = UE::MeshPaintingCore::GetMeshPaintClipboard().Texture;
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component != nullptr)
		{
			UE::MeshPaintingCore::CreateComponentMeshPaintTexture(*Component, Image);
		}
	}

	bRecacheDataSizes = true;
	bRecacheValidForPaint = true;
	
	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
	{
		Selection->Refresh();
	}
}

bool UMeshPaintMode::CanPasteMeshPaintTexture() const
{
	FImage const& Image = UE::MeshPaintingCore::GetMeshPaintClipboard().Texture;
	if (Image.GetNumPixels() == 0)
	{
		return false;
	}
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (Component->CanMeshPaintTextureColors())
		{
			return true;
		}
	}
	return false;
}

void UMeshPaintMode::Paste()
{
	FName PaletteName = Toolkit->GetCurrentPalette();
	if (IsVertexPalette(PaletteName))
	{
		PasteInstanceVertexColors();
	}
	else if (IsTextureColorPalette(PaletteName))
	{
		PasteMeshPaintTexture();
	}
}

bool UMeshPaintMode::CanPaste() const
{
	FName PaletteName = Toolkit->GetCurrentPalette();
	if (IsVertexPalette(PaletteName))
	{
		return CanPasteInstanceVertexColors();
	}
	else if (IsTextureColorPalette(PaletteName))
	{
		return CanPasteMeshPaintTexture();
	}
	return false;
}

bool UMeshPaintMode::CanImportVertexColorsFromFile() const
{
	FName PaletteName = Toolkit->GetCurrentPalette();
	return IsVertexPalette(PaletteName);
}

void UMeshPaintMode::ImportVertexColorsFromMeshPaintTexture()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionImportVertexColorFromTextureColor", "Importing Vertex Colors From Mesh Paint Textures"));
	const TArray<UMeshComponent*> MeshComponents = GetSelectedComponents<UMeshComponent>();
	for (UMeshComponent* Component : MeshComponents)
	{
		UE::MeshPaintingCore::ImportVertexColorsFromMeshPaintTexture(*Component);
	}

	bRecacheDataSizes = true;
}

bool UMeshPaintMode::CanImportVertexColorsFromMeshPaintTexture() const
{
	const TArray<UMeshComponent*> MeshComponents = GetSelectedComponents<UMeshComponent>();
	for (UMeshComponent* Component : MeshComponents)
	{
		if (Component->GetMeshPaintTexture() != nullptr)
		{
			return true;
		}
	}
	return false;
}

void UMeshPaintMode::ImportMeshPaintTextureFromVertexColors()
{
	if (!CanImportMeshPaintTextureFromVertexColors())
	{
		return;
	}

	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionImportTextureColorFromVertexColor", "Importing Mesh Paint Textures From Vertex Colors"));
	const TArray<UMeshComponent*> MeshComponents = GetSelectedComponents<UMeshComponent>();
	for (UMeshComponent* Component : MeshComponents)
	{
		UE::MeshPaintEditorMode::BakeVertexColorsToMeshPaintTexture(Component);
	}

	bRecacheDataSizes = true;
	bRecacheValidForPaint = true;

	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
	{
		Selection->Refresh();
	}
}

bool UMeshPaintMode::CanImportMeshPaintTextureFromVertexColors() const
{
	const TArray<UStaticMeshComponent*> StaticMeshComponents = GetSelectedComponents<UStaticMeshComponent>();

	bool bHasEligibleComponent = false;
	TSet<UTexture const*> SeenAssets;
	for (UStaticMeshComponent* Component : StaticMeshComponents)
	{
		if (!Component->CanMeshPaintTextureColors())
		{
			continue;
		}

		// The import reads LOD 0 vertex data on the CPU.
		UStaticMesh const* StaticMesh = Component->GetStaticMesh();
		FStaticMeshRenderData const* RenderData = StaticMesh ? StaticMesh->GetRenderData() : nullptr;
		if (RenderData == nullptr || RenderData->LODResources.IsEmpty() || !RenderData->LODResources[0].VertexBuffers.StaticMeshVertexBuffer.GetAllowCPUAccess())
		{
			continue;
		}
		bHasEligibleComponent = true;

		if (Component->MeshPaintTextureAsset != nullptr)
		{
			bool bAlreadySeen = false;
			SeenAssets.Add(Component->MeshPaintTextureAsset, &bAlreadySeen);
			if (bAlreadySeen)
			{
				// Baking from more than one selected component into the same asset isn't possible.
				return false;
			}
		}
	}
	return bHasEligibleComponent;
}

void UMeshPaintMode::FixTextureColors()
{
	FScopedTransaction Transaction(LOCTEXT("LevelMeshPainter_TransactionFixTextureColors", "Fixing Per-Instance Texture Colors"));
	UE::MeshPaintingCore::FixTextureColors(GetSelectedComponents<UMeshComponent>());

	bRecacheDataSizes = true;

	if (UE::MeshPaintingToolset::FMeshPaintSelection* Selection = GetSelection())
	{
		Selection->Refresh();
	}
}

bool UMeshPaintMode::CanFixTextureColors() const
{
	return UE::MeshPaintingCore::CanFixTextureColors(GetSelectedComponents<UMeshComponent>());
}

bool UMeshPaintMode::CanCycleMeshLODs() const
{
	// The stroke tools drag the brush radius and strength with the key of the previous LOD action, so they only give it up while a specific LOD is painted.
	UMeshVertexStrokeToolBase const* VertexStrokeTool = Cast<UMeshVertexStrokeToolBase>(GetToolManager()->GetActiveTool(EToolSide::Left));
	return VertexStrokeTool != nullptr && VertexStrokeTool->IsPaintingSpecificLOD();
}

bool UMeshPaintMode::GetSelectionWarning(FText& OutMessage) const
{
	const FName PaletteName = Toolkit->GetCurrentPalette();
	if (IsVertexPalette(PaletteName))
	{
		for (UStaticMeshComponent* StaticMeshComponent : GetSelectedComponents<UStaticMeshComponent>())
		{
			if (!StaticMeshComponent->CanMeshPaintVertexColors())
			{
				OutMessage = LOCTEXT("LevelMeshPainter_NaniteVertexPaintWarning", "Part of the selection cannot be vertex painted because it has disabled vertex paint or because it is currently rendered with nanite.");
				return true;
			}
		}
	}
	if (IsTextureColorPalette(PaletteName))
	{
		if (CanAddMeshPaintTextures())
		{
			OutMessage = LOCTEXT("LevelMeshPainter_AddMeshPaintTextureWarning", "Part of the selection has no Mesh Paint Texture and cannot be painted. Use the Add button to fix.");
			return true;
		}
	}
	return false;
}

#undef LOCTEXT_NAMESPACE
