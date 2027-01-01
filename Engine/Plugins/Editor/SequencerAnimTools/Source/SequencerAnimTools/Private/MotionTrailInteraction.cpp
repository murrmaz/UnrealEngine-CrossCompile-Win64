// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "MotionTrailInteraction.h"

#include "BaseSequencerAnimTool.h"
#include "Editor.h"
#include "EngineUtils.h"
#include "InputRouter.h"
#include "Modules/ModuleManager.h"
#include "SequencerAnimToolsModule.h"
#include "BaseBehaviors/InputBehaviorModifierStates.h"
#include "LevelEditorSequencerIntegration.h"
#include "BaseGizmos/TransformProxy.h"
#include "Sequencer/SequencerTrailHierarchy.h"
#include "BaseGizmos/CombinedTransformGizmo.h"
#include "Framework/Commands/UICommandList.h"
#include "InteractiveGizmoManager.h"
#include "BaseBehaviors/SingleClickBehavior.h"
#include "SequencerAnimEditPivotTool.h"
#include "SequencerPivotFrameItems.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/GenericCommands.h"

#include "InteractiveToolManager.h"
// for raycast into World

#include "EditorInteractiveGizmoManager.h"
#include "ScopedTransaction.h"
#include "EditorModeManager.h"
#include "ILevelEditor.h"
#include "LevelEditor.h"
#include "Tools/EdModeInteractiveToolsContext.h"
#include "UnrealClient.h"
#include "UnrealEdMisc.h"
#include "EditorGizmos/EditorTransformGizmoUtil.h"
#include "EditorGizmos/TransformGizmo.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(MotionTrailInteraction)

#define LOCTEXT_NAMESPACE "SequencerAnimTools"

bool UMotionTrailInteraction::ProcessCommandBindings(const FKey Key, const bool bRepeat) const
{
	if (CommandBindings.IsValid())
	{
		FModifierKeysState KeyState = FSlateApplication::Get().GetModifierKeys();
		return CommandBindings->ProcessCommandBindings(Key, KeyState, bRepeat);
	}
	return false;
}

void FMotionTrailCommands::RegisterCommands()
{
	UI_COMMAND(TranslateSelectedKeysLeft, "Translate Selected Keys Left", "Translate selected keys one frame to the left", EUserInterfaceActionType::Button, FInputChord(EModifierKey::Control, EKeys::Left));
	UI_COMMAND(TranslateSelectedKeysRight, "Translate Selected Keys Right", "Translate selected keys one frame to the right", EUserInterfaceActionType::Button, FInputChord(EModifierKey::Control, EKeys::Right));
	UI_COMMAND(FrameSelection, "Frame Selection", "Frame camera around current key selection", EUserInterfaceActionType::Button, FInputChord(EKeys::F));
	UI_COMMAND(DeselectAll, "Deslect All", "Deselect All Keys", EUserInterfaceActionType::Button, FInputChord(EKeys::Escape));

}

FString UMotionTrailInteraction::TrailKeyTransformGizmoInstanceIdentifier = TEXT("TrailKeyTransformGizmoInstanceIdentifier");
FOnCreateAdditionalTrailHierarchies UMotionTrailInteraction::OnCreateAdditionalTrailHierarchies;

bool UMotionTrailInteraction::IsHierarchyActive(const UE::SequencerAnimTools::FTrailHierarchy* Hierarchy) const
{
	return Hierarchy && EnumHasAnyFlags(Hierarchy->GetTrailCategory(), FTrailCategoryRegistry::GetVisibleCategories());
}

void UMotionTrailInteraction::AddTrailHierarchy(TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy> InHierarchy)
{
	TrailHierarchies.Add(MoveTemp(InHierarchy));
}

namespace UE::SequencerAnimTools::MotionTrailInteractionPrivate
{

/** The level editor's interactive tools context, or null when there is no level editor. */
static UEditorInteractiveToolsContext* GetLevelEditorToolsContext()
{
	FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor"));
	const TSharedPtr<ILevelEditor> LevelEditor = LevelEditorModule ? LevelEditorModule->GetLevelEditorInstance().Pin() : nullptr;
	return LevelEditor.IsValid() ? LevelEditor->GetEditorModeManager().GetInteractiveToolsContext() : nullptr;
}

} // namespace UE::SequencerAnimTools::MotionTrailInteractionPrivate

UMotionTrailInteraction* UMotionTrailInteraction::Get()
{
	const UE::SequencerAnimTools::FSequencerAnimToolsModule* Module =
		FModuleManager::GetModulePtr<UE::SequencerAnimTools::FSequencerAnimToolsModule>(TEXT("SequencerAnimTools"));
	return Module ? Module->GetTrailInteraction() : nullptr;
}

void UMotionTrailInteraction::Initialize()
{
	if (FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor")))
	{
		OnMapChangedHandle = LevelEditorModule->OnMapChanged().AddUObject(this, &UMotionTrailInteraction::OnMapChanged);
	}
	if (HookToolsContext())
	{
		SetupIntegration();
	}
}

bool UMotionTrailInteraction::HookToolsContext()
{
	UEditorInteractiveToolsContext* Context = UE::SequencerAnimTools::MotionTrailInteractionPrivate::GetLevelEditorToolsContext();
	if (!Context || !Context->InputRouter || !Context->GizmoManager || !Context->ToolManager)
	{
		return false;
	}
	ToolsContext = Context;

	if (!BehaviorSet)
	{
		LeftTarget.Target = this;
		LeftTarget.bIsLeft = true;
		RightTarget.Target = this;
		RightTarget.bIsLeft = false;

		BehaviorSet = NewObject<UInputBehaviorSet>(this);

		LeftClickBehavior = NewObject<USingleClickInputBehavior>(this);
		LeftClickBehavior->SetUseLeftMouseButton(); //default
		LeftClickBehavior->Initialize(&LeftTarget);
		LeftClickBehavior->Modifiers.RegisterModifier(ShiftModifierId, FInputDeviceState::IsShiftKeyDown);
		LeftClickBehavior->Modifiers.RegisterModifier(CtrlModifierId, FInputDeviceState::IsCtrlKeyDown);
		// A click on a trail is taken before a tool's click.
		LeftClickBehavior->SetDefaultPriority(FInputCapturePriority(FInputCapturePriority::DEFAULT_TOOL_PRIORITY - 1));
		BehaviorSet->Add(LeftClickBehavior, this);

		RightClickBehavior = NewObject<USingleClickInputBehavior>(this);
		RightClickBehavior->SetUseRightMouseButton();
		RightClickBehavior->Initialize(&RightTarget);
		RightClickBehavior->Modifiers.RegisterModifier(ShiftModifierId, FInputDeviceState::IsShiftKeyDown);
		RightClickBehavior->Modifiers.RegisterModifier(CtrlModifierId, FInputDeviceState::IsCtrlKeyDown);
		RightClickBehavior->SetDefaultPriority(FInputCapturePriority(FInputCapturePriority::DEFAULT_TOOL_PRIORITY - 1));
		BehaviorSet->Add(RightClickBehavior, this);
	}
	Context->InputRouter->RegisterSource(this);

	OnRenderHandle = Context->OnRender.AddUObject(this, &UMotionTrailInteraction::Render);
	OnDrawHUDHandle = Context->OnDrawHUD.AddUObject(this, &UMotionTrailInteraction::DrawHUD);
	OnTickHandle = Context->OnTick.AddUObject(this, &UMotionTrailInteraction::Tick);

	TransformProxy = NewObject<UTransformProxy>(this);

	TransformProxy->OnTransformChanged.AddUObject(this, &UMotionTrailInteraction::GizmoTransformChanged);
	TransformProxy->OnBeginTransformEdit.AddUObject(this, &UMotionTrailInteraction::GizmoTransformStarted);
	TransformProxy->OnEndTransformEdit.AddUObject(this, &UMotionTrailInteraction::GizmoTransformEnded);

	FSequencerAnimToolHelpers::FGizmoData GizmoData;
	GizmoData.Owner = this;
	GizmoData.TransformProxy = TransformProxy;
	GizmoData.ToolManager = Context->ToolManager;
	GizmoData.GizmoManager = Context->GizmoManager;
	GizmoData.InstanceIdentifier = UMotionTrailInteraction::TrailKeyTransformGizmoInstanceIdentifier;
	FSequencerAnimToolHelpers::CreateGizmo(GizmoData, TransformGizmo, TRSGizmo);

	if (TRSGizmo)
	{
		TRSGizmo->SetVisibility(false);
	}
	else if (TransformGizmo)
	{
		TransformGizmo->SetVisibility(false);
	}
	return true;
}

void UMotionTrailInteraction::UnhookToolsContext()
{
	if (UEditorInteractiveToolsContext* Context = ToolsContext.Get())
	{
		Context->OnRender.Remove(OnRenderHandle);
		Context->OnDrawHUD.Remove(OnDrawHUDHandle);
		Context->OnTick.Remove(OnTickHandle);
		if (Context->InputRouter)
		{
			Context->InputRouter->ForceTerminateSource(this);
			Context->InputRouter->DeregisterSource(this);
		}
		if (Context->GizmoManager)
		{
			Context->GizmoManager->DestroyAllGizmosByOwner(this);
		}
	}
	OnRenderHandle.Reset();
	OnDrawHUDHandle.Reset();
	OnTickHandle.Reset();
	ToolsContext.Reset();
	TransformGizmo = nullptr;
	TRSGizmo = nullptr;
	TransformProxy = nullptr;
	bGizmoBeingDragged = false;
}

void UMotionTrailInteraction::OnMapChanged(UWorld* World, EMapChangeType MapChangeType)
{
	if (MapChangeType == EMapChangeType::TearDownWorld)
	{
		if (ToolsContext.IsValid())
		{
			ShutdownIntegration();
			UnhookToolsContext();
		}
	}
	else if (MapChangeType == EMapChangeType::LoadMap || MapChangeType == EMapChangeType::NewMap)
	{
		// The gizmo and the trails are built again once the new world is in place.
		if (!ToolsContext.IsValid() && HookToolsContext())
		{
			SetupIntegration();
		}
	}
}

void UMotionTrailInteraction::SetupIntegration()
{

	OnSequencersChangedHandle = FLevelEditorSequencerIntegration::Get().GetOnSequencersChanged().AddLambda([this] {
		for (const TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>& TrailHierarchy : TrailHierarchies)
		{
			TrailHierarchy->Destroy();
		}

		TrailHierarchies.Reset();
		SequencerHierarchies.Reset();
		// TODO: kind of cheap for now, later should check with member TMap<ISequencer*, FTrailHierarchy*> TrackedSequencers
		for (TWeakPtr<ISequencer> WeakSequencer : FLevelEditorSequencerIntegration::Get().GetSequencers())
		{
			TrailHierarchies.Add_GetRef(MakeShared<UE::SequencerAnimTools::FSequencerTrailHierarchy>(WeakSequencer))->Initialize();
			SequencerHierarchies.Add(WeakSequencer.Pin().Get(), TrailHierarchies.Last().Get());

			OnCreateAdditionalTrailHierarchies.Broadcast(TrailHierarchies, WeakSequencer);
		}
	});

	for (TWeakPtr<ISequencer> WeakSequencer : FLevelEditorSequencerIntegration::Get().GetSequencers())
	{
		TrailHierarchies.Add_GetRef(MakeShared<UE::SequencerAnimTools::FSequencerTrailHierarchy>(WeakSequencer))->Initialize();
		SequencerHierarchies.Add(WeakSequencer.Pin().Get(), TrailHierarchies.Last().Get());

		OnCreateAdditionalTrailHierarchies.Broadcast(TrailHierarchies, WeakSequencer);
	}

	CommandBindings = MakeShareable(new FUICommandList);

	const FMotionTrailCommands& Commands = FMotionTrailCommands::Get();

	CommandBindings->MapAction(
		Commands.TranslateSelectedKeysLeft,
		FExecuteAction::CreateUObject(this, &UMotionTrailInteraction::TranslateSelectedKeysLeft),
		FCanExecuteAction::CreateUObject(this, &UMotionTrailInteraction::SomeKeysAreSelected));

	CommandBindings->MapAction(
		Commands.TranslateSelectedKeysRight,
		FExecuteAction::CreateUObject(this, &UMotionTrailInteraction::TranslateSelectedKeysRight),
		FCanExecuteAction::CreateUObject(this, &UMotionTrailInteraction::SomeKeysAreSelected));

	CommandBindings->MapAction(
		Commands.FrameSelection,
		FExecuteAction::CreateUObject(this, &UMotionTrailInteraction::FrameSelection),
		FCanExecuteAction::CreateUObject(this, &UMotionTrailInteraction::SomeKeysAreSelected));

	CommandBindings->MapAction(
		Commands.DeselectAll,
		FExecuteAction::CreateUObject(this, &UMotionTrailInteraction::SelectNone),
		FCanExecuteAction::CreateUObject(this, &UMotionTrailInteraction::SomeKeysAreSelected));

	CommandBindings->MapAction(
		FGenericCommands::Get().Delete,
		FExecuteAction::CreateUObject(this, &UMotionTrailInteraction::DeleteSelectedKeys),
		FCanExecuteAction::CreateUObject(this, &UMotionTrailInteraction::SomeKeysAreSelected));
}


void UMotionTrailInteraction::Shutdown()
{
	if (FLevelEditorModule* LevelEditorModule = FModuleManager::GetModulePtr<FLevelEditorModule>(TEXT("LevelEditor")))
	{
		LevelEditorModule->OnMapChanged().Remove(OnMapChangedHandle);
	}
	OnMapChangedHandle.Reset();
	ShutdownIntegration();
	UnhookToolsContext();
}

void UMotionTrailInteraction::ShutdownIntegration()
{
	for (TSharedPtr<UE::SequencerAnimTools::FTrailHierarchy>& TrailHierarchy : TrailHierarchies)
	{
		// TODO: just use dtor?
		TrailHierarchy->Destroy();
	}

	TrailHierarchies.Reset();
	SequencerHierarchies.Reset();
	CommandBindings.Reset();
	FLevelEditorSequencerIntegration::Get().GetOnSequencersChanged().Remove(OnSequencersChangedHandle);
	OnSequencersChangedHandle.Reset();
}



// Detects Ctrl and Shift key states
void UMotionTrailInteraction::OnUpdateModifierState(int ModifierID, bool bIsOn)
{
	if (ModifierID == ShiftModifierId)
	{
		bShiftModifierOn = bIsOn;
	}
	else if (ModifierID == CtrlModifierId)
	{
		bCtrlModifierOn = bIsOn;
	}
	if (bShiftModifierOn && bCtrlModifierOn)
	{
		bAltModifierOn = true;
		bShiftModifierOn = false;
		bCtrlModifierOn = false;
	}
	//ALT MODIFIER doesn't work, we can not even use FSlateApplication::Get().GetModifierKeys().IsAltDown() 
	//since if there is an alt it just bails !!!!l
	
}

FInputRayHit UMotionTrailInteraction::IsHitByClick(const FInputDeviceRay& ClickPos)
{
	FInputRayHit ReturnHit = FInputRayHit();
	UInteractiveToolManager* ToolManager = ToolsContext.IsValid() ? ToolsContext->ToolManager.Get() : nullptr;
	if (ToolManager && ToolManager->GetContextQueriesAPI())
	{
		if (FViewport* FocusedViewport = ToolManager->GetContextQueriesAPI()->GetFocusedViewport())
		{
			HHitProxy* HitResult = FocusedViewport->GetHitProxy(ClickPos.ScreenPosition.X, ClickPos.ScreenPosition.Y);
			// With a tool active, a click on empty space or on an actor is left to the tool.
			const bool bLeftToTool = ToolManager->HasActiveTool(EToolSide::Left) && (!HitResult || HitResult->IsA(HActor::StaticGetType()));
			ReturnHit.bHit = !bLeftToTool && ForEachActiveHierarchyUntil([&](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
			{
				return Hierarchy.IsHitByClick(HitResult);
			});
		}
	}

	return ReturnHit;
}

void UMotionTrailInteraction::OnClicked(const FInputDeviceRay& ClickPos)
{
	UInteractiveToolManager* ToolManager = ToolsContext.IsValid() ? ToolsContext->ToolManager.Get() : nullptr;
	FViewport* FocusedViewport = (ToolManager && ToolManager->GetContextQueriesAPI()) ? ToolManager->GetContextQueriesAPI()->GetFocusedViewport() : nullptr;
	if (!FocusedViewport)
	{
		return;
	}
	const FEditorModeTools* ModeManager = ToolsContext->GetParentEditorModeManager();
	FEditorViewportClient* ViewportClient = ModeManager ? ModeManager->GetFocusedViewportClient() : nullptr;
	HHitProxy* HitResult = FocusedViewport->GetHitProxy(ClickPos.ScreenPosition.X, ClickPos.ScreenPosition.Y);

	// The Edit Pivot tool stays on through selection changes the click makes.
	const FPivotToolSelectionScope PivotToolScope;

	UE::SequencerAnimTools::FInputClick InputClick(bAltModifierOn, bCtrlModifierOn, bShiftModifierOn);
	if (RightTarget.bClicked)
	{
		InputClick.bIsRightMouse = true;
	}

	ForEachActiveHierarchy([&](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		Hierarchy.HandleClick(ViewportClient, HitResult, InputClick);
	});
	UpdateGizmoLocation();
}


void UMotionTrailInteraction::Render(IToolsContextRenderAPI* RenderAPI)
{
	ForEachActiveHierarchy([&](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		Hierarchy.GetRenderer()->Render(RenderAPI->GetSceneView(), RenderAPI->GetPrimitiveDrawInterface());
	});
}

void UMotionTrailInteraction::DrawHUD(FCanvas* Canvas, IToolsContextRenderAPI* RenderAPI)
{
	ForEachActiveHierarchy([&](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		Hierarchy.GetRenderer()->DrawHUD(RenderAPI->GetSceneView(), Canvas);
	});
}

void UMotionTrailInteraction::Tick(float DeltaTime)
{
	ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		Hierarchy.Update();
	});
	UpdateGizmoLocation();
}


void UMotionTrailInteraction::GizmoTransformStarted(UTransformProxy* Proxy)
{
	//TransactionIndex = GEditor->BeginTransaction(nullptr, LOCTEXT("MoveMotionTrail", "Move Motion Trail"), nullptr);

	StartDragTransform = Proxy->GetTransform();

	bGizmoBeingDragged = true;
	bManipulatorMadeChange = false;
	GizmoTransform = StartDragTransform;
	ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		Hierarchy.StartTracking();
	});
}

void UMotionTrailInteraction::GizmoTransformChanged(UTransformProxy* Proxy, FTransform Transform)
{
	if (!bGizmoBeingDragged)
	{
		return;
	}
	GizmoTransform = Transform;
	FTransform Diff = Transform.GetRelativeTransform(StartDragTransform);
	if (Diff.Equals(FTransform::Identity, UE_KINDA_SMALL_NUMBER) == false)
	{
		FVector LocationDiff = GizmoTransform.GetLocation() - StartDragTransform.GetLocation();
		ForEachActiveHierarchy([&](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			FVector WidgetLocation = Transform.GetLocation();
			const bool bShiftIsDown = FSlateApplication::Get().GetModifierKeys().IsShiftDown();
			if (Hierarchy.ApplyDelta(LocationDiff, GizmoTransform.GetRotation().Rotator(), WidgetLocation, bShiftIsDown))
			{
				bManipulatorMadeChange = true;
			}
		});
		StartDragTransform = Transform;
		UpdateGizmoLocation();
	}

}

void UMotionTrailInteraction::GizmoTransformEnded(UTransformProxy* Proxy)
{
	ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		Hierarchy.EndTracking();
	});
	if (bManipulatorMadeChange && TransactionIndex != INDEX_NONE)
	{
		//GEditor->EndTransaction();
	}
	else if (TransactionIndex != INDEX_NONE)
	{
	//	GEditor->CancelTransaction(TransactionIndex);
	}
	bGizmoBeingDragged = false;
	bManipulatorMadeChange = false;
	UpdateGizmoLocation();
}

void UMotionTrailInteraction::UpdateGizmoVisibility()
{
	// The Edit Pivot tool's gizmo moves the selected Sequencer trail keys of transform controls and actors while that tool is on.
	const bool bPivotToolActive = USequencerPivotTool::IsActive();
	const bool bVisible = ForEachActiveHierarchyUntil([this, bPivotToolActive](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		if (!Hierarchy.IsAnythingSelected())
		{
			return false;
		}
		const bool bMovedByPivotTool = bPivotToolActive && SequencerHierarchies.FindKey(&Hierarchy) != nullptr
			&& UE::SequencerAnimTools::HasPivotTrailKeyTargets(static_cast<const UE::SequencerAnimTools::FSequencerTrailHierarchy&>(Hierarchy));
		return !bMovedByPivotTool;
	});
	if (TransformGizmo)
	{
		TransformGizmo->SetVisibility(bVisible);
	}
	
	if (TRSGizmo)
	{
		TRSGizmo->SetVisibility(bVisible);
	}
}

void UMotionTrailInteraction::UpdateGizmoLocation()
{
	UpdateGizmoVisibility();
	
	auto GetNewLocation = [this]()
	{
		FVector NewGizmoLocation(0., 0., 0.);
		int NumSelected = 0;
		TOptional<FQuat> NewRotation;
		FQuat LocalRotation;
		ForEachActiveHierarchy([&NumSelected, &LocalRotation, &NewRotation, &NewGizmoLocation](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			FVector Location;
			if (Hierarchy.IsAnythingSelected(Location, LocalRotation))
			{
				NewGizmoLocation += Location;
				if (NewRotation.IsSet() == false)
				{
					NewRotation = LocalRotation;
				}
				++NumSelected;
			}
		});
		if (NumSelected > 0)//-V547
		{
			NewGizmoLocation /= (double)NumSelected;
			LocalRotation = NewRotation.GetValue();
		}
		return TPair<FVector, FQuat>(NewGizmoLocation, LocalRotation);
	};
	TPair<FVector, FQuat> LocRot = GetNewLocation();
	GizmoTransform.SetLocation(LocRot.Key);
	GizmoTransform.SetRotation(LocRot.Value);;

	if (TransformGizmo)
	{
		TransformGizmo->ReinitializeGizmoTransform(GizmoTransform);
	}

	if (TRSGizmo)
	{
		UInteractiveToolManager* ToolManager = ToolsContext.IsValid() ? ToolsContext->ToolManager.Get() : nullptr;
		const IToolsContextQueriesAPI* ToolsContextQueries = ToolManager ? ToolManager->GetContextQueriesAPI() : nullptr;
		const bool bWorld = ToolsContextQueries ? ToolsContextQueries->GetCurrentCoordinateSystem() == EToolContextCoordinateSystem::World : false;

		// note: this is a trick to avoid cycling notifications... (cf. UCombinedTransformGizmo::ReinitializeGizmoTransform)
		TGuardValue<bool> PivotModeGuard(TransformProxy->bSetPivotMode, true);
		if (bWorld)
		{
			const FTransform TransformNoRot(FQuat::Identity, GizmoTransform.GetTranslation(), GizmoTransform.GetScale3D());
			TransformProxy->SetTransform(TransformNoRot);			
		}
		else
		{
			TransformProxy->SetTransform(GizmoTransform);
		}
	}
}


void UMotionTrailInteraction::TranslateSelectedKeysLeft()
{
	if (SomeKeysAreSelected())
	{
		const FScopedTransaction Transaction(LOCTEXT("TranslateSelectedKeysLeft", "Translate Selected Keys Left"));
		ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			Hierarchy.TranslateSelectedKeys(false);
		});
	}
}

void UMotionTrailInteraction::TranslateSelectedKeysRight()
{
	if (SomeKeysAreSelected())
	{
		const FScopedTransaction Transaction(LOCTEXT("TranslateSelectedKeysRight", "Translate Selected Keys Right"));
		ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			Hierarchy.TranslateSelectedKeys(true);
		});
	}
}

void UMotionTrailInteraction::FrameSelection()
{
	if (SomeKeysAreSelected())
	{
		FBox Bounds(EForceInit::ForceInit);
		TArray<FVector> Positions;
		ForEachActiveHierarchy([&](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			if (Hierarchy.IsAnythingSelected(Positions, true))
			{
				for (const FVector Pos : Positions)
				{
					Bounds += Pos;
					Bounds += Pos + FVector::OneVector * 5.f;
					Bounds += Pos - FVector::OneVector * 5.f;
				}
			}
		});
		if (Bounds.IsValid)
		{
			GEditor->MoveViewportCamerasToBox(Bounds, true);
		}
	}
}

void UMotionTrailInteraction::SelectNone()
{
	if (SomeKeysAreSelected())
	{
		ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			Hierarchy.SelectNone();
		});
	}
}

void UMotionTrailInteraction::DeleteSelectedKeys()
{
	if (SomeKeysAreSelected())
	{
		const FScopedTransaction Transaction(LOCTEXT("DeleteSelectedKeys", "Delete Selected Keys"));

		ForEachActiveHierarchy([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
		{
			Hierarchy.DeleteSelectedKeys();
		});
	}
}

bool UMotionTrailInteraction::SomeKeysAreSelected() const
{
	return ForEachActiveHierarchyUntil([](UE::SequencerAnimTools::FTrailHierarchy& Hierarchy)
	{
		return Hierarchy.IsAnythingSelected();
	});
}


#undef LOCTEXT_NAMESPACE

