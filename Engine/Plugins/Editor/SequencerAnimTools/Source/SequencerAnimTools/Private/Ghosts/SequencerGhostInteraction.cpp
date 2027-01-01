// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/SequencerGhostInteraction.h"

#include "AnimationGhostingSubsystem.h"
#include "BaseBehaviors/SingleClickBehavior.h"
#include "SequencerAnimEditPivotTool.h"
#include "BaseBehaviors/SingleKeyCaptureBehavior.h"
#include "BaseGizmos/CombinedTransformGizmo.h"
#include "BaseGizmos/TransformProxy.h"
#include "BaseSequencerAnimTool.h"
#include "Containers/ArrayView.h"
#include "ControlRig.h"
#include "CoreGlobals.h"
#include "EditMode/ControlRigEditMode.h"
#include "EditMode/ControlRigSelectionTimes.h"
#include "Editor.h"
#include "EditorGizmos/TransformGizmo.h"
#include "EditorModeManager.h"
#include "EngineUtils.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Commands/UICommandList.h"
#include "Ghosts/SequencerGhostManager.h"
#include "HitProxies.h"
#include "ISequencer.h"
#include "InputRouter.h"
#include "InteractiveGizmoManager.h"
#include "InteractiveToolManager.h"
#include "MVVM/Selection/Selection.h"
#include "MotionTrailInteraction.h"
#include "MVVM/ViewModels/SequencerEditorViewModel.h"
#include "ScopedTransaction.h"
#include "Templates/Tuple.h"
#include "Tools/EdModeInteractiveToolsContext.h"
#include "UnrealClient.h"

#include UE_INLINE_GENERATED_CPP_BY_NAME(SequencerGhostInteraction)

#define LOCTEXT_NAMESPACE "SequencerGhostInteraction"

DEFINE_LOG_CATEGORY_STATIC(LogSequencerGhostInteraction, Log, All);

namespace UE::SequencerAnimTools::GhostInteractionPrivate
{

constexpr int32 ShiftModifierId = 1;
constexpr int32 CtrlModifierId = 2;
constexpr int32 EscapeModifierId = 3;

const TCHAR* GizmoInstanceIdentifier = TEXT("SequencerGhostTransformGizmo");

// Ticks the hover is tested again after it changes, while the ghosts it changed are drawn.
constexpr int32 HoverRetestTickCount = 3;

// Control rigs active in the Control Rig edit mode.
TArray<UControlRig*> GetEditModeControlRigs()
{
	if (FControlRigEditMode* ControlRigEditMode = static_cast<FControlRigEditMode*>(GLevelEditorModeTools().GetActiveMode(FControlRigEditMode::ModeName)))
	{
		return ControlRigEditMode->GetControlRigsArray(/*bIsVisible*/ false);
	}
	return TArray<UControlRig*>();
}

} // namespace UE::SequencerAnimTools::GhostInteractionPrivate

void USequencerGhostSelectionProxy::PostEditUndo()
{
	Super::PostEditUndo();

	if (USequencerGhostInteraction* Interaction = GetTypedOuter<USequencerGhostInteraction>())
	{
		Interaction->MarkSelectionRestorePending();
	}
}

void USequencerGhostInteraction::Initialize(UE::SequencerAnimTools::FSequencerGhostManager* InManager)
{
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	Manager = InManager;

	SelectionProxy = NewObject<USequencerGhostSelectionProxy>(this, NAME_None, RF_Transactional);

	BehaviorSet = NewObject<UInputBehaviorSet>(this);

	ClickBehavior = NewObject<USingleClickInputBehavior>(this);
	ClickBehavior->SetUseLeftMouseButton();
	ClickBehavior->Initialize(this);
	ClickBehavior->Modifiers.RegisterModifier(ShiftModifierId, FInputDeviceState::IsShiftKeyDown);
	ClickBehavior->Modifiers.RegisterModifier(CtrlModifierId, FInputDeviceState::IsCtrlKeyDown);
	// A click on a ghost is taken before a tool's click.
	ClickBehavior->SetDefaultPriority(FInputCapturePriority(FInputCapturePriority::DEFAULT_TOOL_PRIORITY - 1));
	BehaviorSet->Add(ClickBehavior, this);

	// Escape clears the ghost selection; only captured while ghosts are selected.
	EscapeBehavior = NewObject<USingleKeyCaptureBehavior>(this);
	EscapeBehavior->Initialize(this, EscapeModifierId, EKeys::Escape);
	EscapeBehavior->ModifierCheckFunc = [this](const FInputDeviceState&)
	{
		return SelectedGhosts.Num() > 0;
	};
	BehaviorSet->Add(EscapeBehavior, this);

	SelectionTimesChangedHandle = UE::ControlRigEditor::FControlRigSelectionTimes::Get().OnChanged().AddWeakLambda(this, [this](const UControlRig*, FName)
	{
		bSelectionDirty = true;
	});

	// The trail Frame Selection command frames the selected ghosts.
	CommandBindings = MakeShared<FUICommandList>();
	CommandBindings->MapAction(
		FMotionTrailCommands::Get().FrameSelection,
		FExecuteAction::CreateUObject(this, &USequencerGhostInteraction::FrameSelection),
		FCanExecuteAction::CreateUObject(this, &USequencerGhostInteraction::HasSelectedGhosts));

	if (UEditorInteractiveToolsContext* Context = GLevelEditorModeTools().GetInteractiveToolsContext())
	{
		ToolsContext = Context;
		Context->InputRouter->RegisterSource(this);
	}
}

void USequencerGhostInteraction::Shutdown()
{
	UE::ControlRigEditor::FControlRigSelectionTimes::Get().OnChanged().Remove(SelectionTimesChangedHandle);
	SelectionTimesChangedHandle.Reset();
	ClearSelection();
	HoveredGhost.Reset();
	DragTransaction.Reset();
	bDragging = false;
	bSelectionDirty = false;
	bSelectionRestorePending = false;
	CommandBindings.Reset();

	if (UEditorInteractiveToolsContext* Context = ToolsContext.Get())
	{
		Context->InputRouter->ForceTerminateSource(this);
		Context->InputRouter->DeregisterSource(this);
		if (Context->GizmoManager)
		{
			Context->GizmoManager->DestroyAllGizmosByOwner(this);
		}
	}
	ToolsContext.Reset();
	CombinedGizmo = nullptr;
	TRSGizmo = nullptr;
	TransformProxy = nullptr;
	Manager = nullptr;
}

void USequencerGhostInteraction::Tick()
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	if (bDragging)
	{
		return;
	}

	// A click that grabbed the Edit Pivot gizmo does not clear the selection.
	if (USequencerPivotTool::IsDragging())
	{
		bPendingClearSelection = false;
	}

	UpdateHover();

	if (bPendingClearSelection)
	{
		bPendingClearSelection = false;
		if (SelectedGhosts.Num() > 0)
		{
			SelectWithUndo(TSet<FGhostKey>(), /*bKeepLiveSelection*/ true);
		}
		SetGizmoVisible(false);
	}

	if (bSelectionRestorePending)
	{
		// Selects the ghosts an undo or redo restored, after the trackers refreshed their items.
		bSelectionRestorePending = false;
		if (SelectionProxy)
		{
			const TArray<FSequencerGhostSelectionEntry> RestoredEntries = SelectionProxy->Selection;
			SetSelection(ResolveSelectionEntries(RestoredEntries), /*bKeepLiveSelection*/ true, EGhostSelectionMode::AfterUndo);
			bSelectionDirty = true;
		}
		if (SelectedGhosts.Num() == 0)
		{
			SetGizmoVisible(false);
		}
	}

	if (bSelectionDirty)
	{
		bSelectionDirty = false;
		ValidateSelection();
	}

	UpdateGizmo();
}

void USequencerGhostInteraction::ValidateSelection()
{
	using namespace UE::SequencerAnimTools;

	if (SelectedGhosts.Num() == 0)
	{
		return;
	}

	const UE::ControlRigEditor::FControlRigSelectionTimes& SelectionTimes = UE::ControlRigEditor::FControlRigSelectionTimes::Get();
	TSet<FGhostKey> ValidGhosts;
	for (const FGhostKey& Ghost : SelectedGhosts)
	{
		const FSequencerGhostTracker* Tracker = Manager ? Manager->FindTrackerForItem(Ghost.ItemGuid) : nullptr;
		const UControlRig* ControlRig = Tracker ? Tracker->GetControlItemRig(Ghost.ItemGuid) : nullptr;
		const FName ControlName = Tracker ? Tracker->GetControlItemName(Ghost.ItemGuid) : FName();
		const bool bSelectable = Tracker && Tracker->IsGhostSelectable(Ghost);
		const bool bControlSelected = ControlRig && ControlRig->IsControlSelected(ControlName);
		const bool bSelectedAtFrame = bControlSelected && SelectionTimes.GetTimes(ControlRig, ControlName).Contains(Ghost.Frame);
		if (bSelectable && bSelectedAtFrame)
		{
			ValidGhosts.Add(Ghost);
		}
		else
		{
			UE_LOGF(LogSequencerGhostInteraction, Verbose, "Dropped ghost %ls frame %d: selectable %d, control selected %d, selected at frame %d",
				*ControlName.ToString(), Ghost.Frame.Value, bSelectable ? 1 : 0, bControlSelected ? 1 : 0, bSelectedAtFrame ? 1 : 0);
		}
	}

	if (ValidGhosts.Num() != SelectedGhosts.Num())
	{
		SetSelection(ValidGhosts, /*bKeepLiveSelection*/ true);
	}
}

void USequencerGhostInteraction::UpdateHover()
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	const UEditorInteractiveToolsContext* Context = ToolsContext.Get();
	const IToolsContextQueriesAPI* Queries = Context && Context->ToolManager ? Context->ToolManager->GetContextQueriesAPI() : nullptr;
	const FViewport* FocusedViewport = Queries ? Queries->GetFocusedViewport() : nullptr;
	if (FSlateApplication::Get().GetPressedMouseButtons().Num() > 0)
	{
		return;
	}

	// No ghost is hovered without a viewport that allows ghost posing, or with the cursor outside it.
	const bool bCanHover = FocusedViewport && Manager && Manager->AllowsGhostPosing();
	const FIntPoint MousePosition = bCanHover ? FIntPoint(FocusedViewport->GetMouseX(), FocusedViewport->GetMouseY()) : FIntPoint(INDEX_NONE, INDEX_NONE);
	const FIntPoint ViewportSize = bCanHover ? FocusedViewport->GetSizeXY() : FIntPoint::ZeroValue;
	if (MousePosition.X < 0 || MousePosition.Y < 0 || MousePosition.X >= ViewportSize.X || MousePosition.Y >= ViewportSize.Y)
	{
		if (HoveredGhost.IsSet())
		{
			SetHoveredGhost(TOptional<FGhostKey>());
		}
		LastHoverPosition = FIntPoint(MIN_int32, MIN_int32);
		HoverRetestTicks = 0;
		return;
	}
	if (MousePosition == LastHoverPosition && HoverRetestTicks <= 0)
	{
		return;
	}
	LastHoverPosition = MousePosition;
	HoverRetestTicks = FMath::Max(0, HoverRetestTicks - 1);

	TOptional<FGhostKey> NewHoveredGhost;
	FGhostKey Ghost;
	bool bHitNothing = false;
	if (FindGhostAt(FVector2D(MousePosition), Ghost, bHitNothing))
	{
		NewHoveredGhost = Ghost;
	}
	if (NewHoveredGhost != HoveredGhost)
	{
		UE_LOGF(LogSequencerGhostInteraction, Verbose, "Hover at %d,%d: item %ls frame %d",
			MousePosition.X, MousePosition.Y, NewHoveredGhost.IsSet() ? *Ghost.ItemGuid.ToString() : TEXT("none"), NewHoveredGhost.IsSet() ? Ghost.Frame.Value : 0);
		HoverRetestTicks = HoverRetestTickCount;
		SetHoveredGhost(NewHoveredGhost);
	}
}

void USequencerGhostInteraction::SetHoveredGhost(const TOptional<UE::SequencerAnimTools::FGhostKey>& InGhost)
{
	using namespace UE::SequencerAnimTools;

	FSequencerGhostTracker* OldTracker = Manager && HoveredGhost.IsSet() ? Manager->FindTrackerForItem(HoveredGhost.GetValue().ItemGuid) : nullptr;
	FSequencerGhostTracker* NewTracker = Manager && InGhost.IsSet() ? Manager->FindTrackerForItem(InGhost.GetValue().ItemGuid) : nullptr;
	HoveredGhost = InGhost;
	if (OldTracker && OldTracker != NewTracker)
	{
		OldTracker->SetHoveredGhost(nullptr);
	}
	if (NewTracker)
	{
		NewTracker->SetHoveredGhost(&HoveredGhost.GetValue());
	}
}

bool USequencerGhostInteraction::ProcessCommandBindings(const FKey Key, const bool bRepeat) const
{
	const bool bRan = CommandBindings.IsValid() && CommandBindings->ProcessCommandBindings(Key, FSlateApplication::Get().GetModifierKeys(), bRepeat);
	UE_LOGF(LogSequencerGhostInteraction, Verbose, "Key %ls: ghost command ran %d", *Key.ToString(), bRan ? 1 : 0);
	return bRan;
}

void USequencerGhostInteraction::FrameSelection()
{
	using namespace UE::SequencerAnimTools;

	FBox Bounds(ForceInit);
	if (Manager)
	{
		for (const FGhostKey& Ghost : SelectedGhosts)
		{
			if (const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid))
			{
				Tracker->GetGhostBounds(Ghost, Bounds);
			}
		}
	}
	UE_LOGF(LogSequencerGhostInteraction, Verbose, "Frame selection: %d ghosts, bounds valid %d, center %ls",
		SelectedGhosts.Num(), Bounds.IsValid ? 1 : 0, *Bounds.GetCenter().ToString());
	if (Bounds.IsValid && GEditor)
	{
		GEditor->MoveViewportCamerasToBox(Bounds, /*bActiveViewportOnly*/ true);
	}
}

void USequencerGhostInteraction::ClearSelection()
{
	if (SelectedGhosts.Num() > 0)
	{
		SetSelection(TSet<UE::SequencerAnimTools::FGhostKey>(), /*bKeepLiveSelection*/ true);
	}
	SetGizmoVisible(false);
}

void USequencerGhostInteraction::SelectWithUndo(const TSet<UE::SequencerAnimTools::FGhostKey>& InSelection, bool bKeepLiveSelection)
{
	using namespace UE::SequencerAnimTools;

	// A selection that changes nothing is not recorded.
	if (bKeepLiveSelection && InSelection.Num() == SelectedGhosts.Num() && InSelection.Includes(SelectedGhosts))
	{
		return;
	}

	bSelectionRestorePending = false;

	const FScopedTransaction Transaction(LOCTEXT("SelectControlGhost", "Select Control Ghost"), !GIsTransacting);
	if (SelectionProxy)
	{
		SelectionProxy->Modify();
	}
	SetSelection(InSelection, bKeepLiveSelection, EGhostSelectionMode::RecordUndo);
}

TArray<FSequencerGhostSelectionEntry> USequencerGhostInteraction::MakeSelectionEntries() const
{
	using namespace UE::SequencerAnimTools;

	TArray<FSequencerGhostSelectionEntry> Entries;
	Entries.Reserve(SelectedGhosts.Num());
	for (const FGhostKey& Ghost : SelectedGhosts)
	{
		FSequencerGhostSelectionEntry& Entry = Entries.AddDefaulted_GetRef();
		Entry.ItemGuid = Ghost.ItemGuid;
		Entry.Frame = Ghost.Frame;
		if (const FSequencerGhostTracker* Tracker = Manager ? Manager->FindTrackerForItem(Ghost.ItemGuid) : nullptr)
		{
			Entry.ControlRig = Tracker->GetControlItemRig(Ghost.ItemGuid);
			Entry.ControlName = Tracker->GetControlItemName(Ghost.ItemGuid);
		}
	}
	return Entries;
}

TSet<UE::SequencerAnimTools::FGhostKey> USequencerGhostInteraction::ResolveSelectionEntries(TConstArrayView<FSequencerGhostSelectionEntry> Entries) const
{
	using namespace UE::SequencerAnimTools;

	TSet<FGhostKey> Ghosts;
	if (!Manager)
	{
		return Ghosts;
	}

	for (const FSequencerGhostSelectionEntry& Entry : Entries)
	{
		// The entry's item when it is still a tracked control item, else the item now tracked for its control.
		const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Entry.ItemGuid);
		if (Tracker && Tracker->GetControlItemRig(Entry.ItemGuid))
		{
			Ghosts.Add(FGhostKey{ Entry.ItemGuid, Entry.Frame });
		}
		else if (const UControlRig* ControlRig = Entry.ControlRig.Get())
		{
			const FGuid ItemGuid = Manager->FindControlItem(ControlRig, Entry.ControlName);
			if (ItemGuid.IsValid())
			{
				Ghosts.Add(FGhostKey{ ItemGuid, Entry.Frame });
			}
		}
	}
	return Ghosts;
}

void USequencerGhostInteraction::SetSelection(const TSet<UE::SequencerAnimTools::FGhostKey>& InSelection, bool bKeepLiveSelection,
	UE::SequencerAnimTools::EGhostSelectionMode Mode)
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	const bool bSetupUndo = Mode == EGhostSelectionMode::RecordUndo;

	// The Edit Pivot tool stays on through the control selection changes below.
	const FPivotToolSelectionScope PivotToolScope;

	SelectedGhosts = InSelection;

	// The frames each ghosted control is selected at.
	TMap<TPair<UControlRig*, FName>, TArray<FFrameNumber>> ControlFrames;
	if (Manager)
	{
		// Hold the items first so their ghosts survive changes to the control selection.
		Manager->SetSelectedGhosts(SelectedGhosts);

		for (const FGhostKey& Ghost : SelectedGhosts)
		{
			const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid);
			if (UControlRig* ControlRig = Tracker ? Tracker->GetControlItemRig(Ghost.ItemGuid) : nullptr)
			{
				ControlFrames.FindOrAdd(TPair<UControlRig*, FName>(ControlRig, Tracker->GetControlItemName(Ghost.ItemGuid))).AddUnique(Ghost.Frame);
			}
		}
	}

	// A replacing click deselects actors, Sequencer items and controls first, as clicking a live control does.
	if (!bKeepLiveSelection && Manager)
	{
		if (GEditor && GEditor->GetSelectedActorCount() > 0)
		{
			GEditor->SelectNone(/*bNoteSelectionChange*/ false, /*bDeselectBSPSurfs*/ true);
			GEditor->NoteSelectionChange();
		}
		for (const FGhostKey& Ghost : SelectedGhosts)
		{
			const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid);
			const TSharedPtr<ISequencer> Sequencer = Tracker ? Tracker->GetSequencer() : nullptr;
			const TSharedPtr<UE::Sequencer::FSequencerEditorViewModel> ViewModel = Sequencer ? Sequencer->GetViewModel() : nullptr;
			if (const TSharedPtr<UE::Sequencer::FSequencerSelection> SequencerSelection = ViewModel ? ViewModel->GetSelection() : nullptr)
			{
				SequencerSelection->Empty();
			}
		}
		for (UControlRig* ControlRig : GetEditModeControlRigs())
		{
			if (ControlRig && ControlRig->CurrentControlSelection().Num() > 0)
			{
				ControlRig->ClearControlSelection(bSetupUndo);
			}
		}
	}

	// Controls that were selected at ghost frames and no longer are get deselected.
	UE::ControlRigEditor::FControlRigSelectionTimes& SelectionTimes = UE::ControlRigEditor::FControlRigSelectionTimes::Get();
	for (const TPair<TWeakObjectPtr<UControlRig>, FName>& TimedControl : TimedControls)
	{
		UControlRig* ControlRig = TimedControl.Key.Get();
		if (!ControlRig || ControlFrames.Contains(TPair<UControlRig*, FName>(ControlRig, TimedControl.Value)) || !SelectionTimes.HasTimes(ControlRig, TimedControl.Value))
		{
			continue;
		}
		if (Mode != EGhostSelectionMode::AfterUndo && ControlRig->IsControlSelected(TimedControl.Value))
		{
			ControlRig->SelectControl(TimedControl.Value, false, bSetupUndo);
		}
		SelectionTimes.SetTimes(ControlRig, TimedControl.Value, TConstArrayView<FFrameNumber>());
	}
	TimedControls.Reset();

	// Select the ghosted controls at their ghost frames.
	for (const TPair<TPair<UControlRig*, FName>, TArray<FFrameNumber>>& Pair : ControlFrames)
	{
		UControlRig* ControlRig = Pair.Key.Key;
		const FName ControlName = Pair.Key.Value;
		SelectionTimes.SetTimes(ControlRig, ControlName, Pair.Value);
		if (!ControlRig->IsControlSelected(ControlName))
		{
			ControlRig->SelectControl(ControlName, true, bSetupUndo);
		}
		TimedControls.Emplace(ControlRig, ControlName);
	}

	if (SelectionProxy)
	{
		SelectionProxy->Selection = MakeSelectionEntries();
	}
	UpdateGizmo();
}

bool USequencerGhostInteraction::FindGhostAt(const FVector2D& ScreenPosition, UE::SequencerAnimTools::FGhostKey& OutGhost, bool& bOutHitNothing) const
{
	using namespace UE::SequencerAnimTools;

	bOutHitNothing = false;
	const UEditorInteractiveToolsContext* Context = ToolsContext.Get();
	const IToolsContextQueriesAPI* Queries = Context && Context->ToolManager ? Context->ToolManager->GetContextQueriesAPI() : nullptr;
	FViewport* FocusedViewport = Queries ? Queries->GetFocusedViewport() : nullptr;
	if (!FocusedViewport || !Manager || !GEditor)
	{
		return false;
	}

	HHitProxy* HitProxy = FocusedViewport->GetHitProxy(FMath::TruncToInt32(ScreenPosition.X), FMath::TruncToInt32(ScreenPosition.Y));
	if (!HitProxy)
	{
		bOutHitNothing = true;
		return false;
	}

	const HActor* ActorHitProxy = HitProxyCast<HActor>(HitProxy);
	const UAnimationGhostingSubsystem* Subsystem = GEditor->GetEditorSubsystem<UAnimationGhostingSubsystem>();
	if (!ActorHitProxy || !Subsystem)
	{
		return false;
	}

	FGuid GhostClientId;
	FGhostKey Ghost;
	if (!Subsystem->FindGhost(ActorHitProxy->PrimComponent, GhostClientId, Ghost.ItemGuid, Ghost.Frame))
	{
		return false;
	}

	// The ghost belongs to the tracker that owns its item.
	const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid);
	if (!Tracker || Tracker->GetClientId() != GhostClientId)
	{
		return false;
	}

	OutGhost = Ghost;
	return true;
}

bool USequencerGhostInteraction::FindClickedGhost(const FInputDeviceRay& ClickPos, UE::SequencerAnimTools::FGhostKey& OutGhost, bool& bOutHitNothing) const
{
	using namespace UE::SequencerAnimTools;

	FGhostKey Ghost;
	if (!FindGhostAt(ClickPos.ScreenPosition, Ghost, bOutHitNothing))
	{
		return false;
	}

	// Only control ghosts can be manipulated.
	const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid);
	if (!Tracker || !Tracker->GetControlItemRig(Ghost.ItemGuid))
	{
		return false;
	}

	OutGhost = Ghost;
	return true;
}

FInputRayHit USequencerGhostInteraction::IsHitByClick(const FInputDeviceRay& ClickPos)
{
	UE::SequencerAnimTools::FGhostKey Ghost;
	bool bHitNothing = false;
	const bool bHitGhost = FindClickedGhost(ClickPos, Ghost, bHitNothing);
	UE_LOGF(LogSequencerGhostInteraction, Verbose, "Click test: control ghost %d, nothing under it %d", bHitGhost ? 1 : 0, bHitNothing ? 1 : 0);
	if (bHitGhost)
	{
		return FInputRayHit(0.0f);
	}

	// A plain click on empty space clears the selection, unless it turns out to grab the gizmo.
	const FModifierKeysState ModifierKeys = FSlateApplication::Get().GetModifierKeys();
	if (bHitNothing && !ModifierKeys.IsShiftDown() && !ModifierKeys.IsControlDown() && SelectedGhosts.Num() > 0)
	{
		bPendingClearSelection = true;
	}
	return FInputRayHit();
}

void USequencerGhostInteraction::OnClicked(const FInputDeviceRay& ClickPos)
{
	using namespace UE::SequencerAnimTools;

	FGhostKey Ghost;
	bool bHitNothing = false;
	if (!FindClickedGhost(ClickPos, Ghost, bHitNothing))
	{
		UE_LOGF(LogSequencerGhostInteraction, Verbose, "Clicked: no control ghost on release");
		return;
	}
	UE_LOGF(LogSequencerGhostInteraction, Verbose, "Clicked: item %ls frame %d", *Ghost.ItemGuid.ToString(), Ghost.Frame.Value);

	// Shift adds, Ctrl toggles, a plain click replaces the selection.
	TSet<FGhostKey> NewSelection = SelectedGhosts;
	if (bShiftDown)
	{
		NewSelection.Add(Ghost);
	}
	else if (bCtrlDown)
	{
		if (NewSelection.Contains(Ghost))
		{
			NewSelection.Remove(Ghost);
		}
		else
		{
			NewSelection.Add(Ghost);
		}
	}
	else
	{
		NewSelection.Reset();
		NewSelection.Add(Ghost);
	}
	bPendingClearSelection = false;
	SelectWithUndo(NewSelection, /*bKeepLiveSelection*/ bShiftDown || bCtrlDown);
}

void USequencerGhostInteraction::OnUpdateModifierState(int ModifierID, bool bIsOn)
{
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	if (ModifierID == ShiftModifierId)
	{
		bShiftDown = bIsOn;
	}
	else if (ModifierID == CtrlModifierId)
	{
		bCtrlDown = bIsOn;
	}
	else if (ModifierID == EscapeModifierId && bIsOn)
	{
		if (SelectedGhosts.Num() > 0)
		{
			SelectWithUndo(TSet<UE::SequencerAnimTools::FGhostKey>(), /*bKeepLiveSelection*/ true);
		}
		SetGizmoVisible(false);
	}
}

void USequencerGhostInteraction::EnsureGizmo()
{
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	UEditorInteractiveToolsContext* Context = ToolsContext.Get();
	if (TransformProxy || !Context || !Context->ToolManager || !Context->GizmoManager)
	{
		return;
	}

	TransformProxy = NewObject<UTransformProxy>(this);
	TransformProxy->OnBeginTransformEdit.AddUObject(this, &USequencerGhostInteraction::GizmoTransformStarted);
	TransformProxy->OnTransformChanged.AddUObject(this, &USequencerGhostInteraction::GizmoTransformChanged);
	TransformProxy->OnEndTransformEdit.AddUObject(this, &USequencerGhostInteraction::GizmoTransformEnded);

	FSequencerAnimToolHelpers::FGizmoData GizmoData;
	GizmoData.Owner = this;
	GizmoData.TransformProxy = TransformProxy;
	GizmoData.ToolManager = Context->ToolManager;
	GizmoData.GizmoManager = Context->GizmoManager;
	GizmoData.InstanceIdentifier = GizmoInstanceIdentifier;
	FSequencerAnimToolHelpers::CreateGizmo(GizmoData, CombinedGizmo, TRSGizmo);
	SetGizmoVisible(false);
}

void USequencerGhostInteraction::SetGizmoVisible(bool bVisible)
{
	if (TRSGizmo)
	{
		TRSGizmo->SetVisibility(bVisible);
	}
	if (CombinedGizmo)
	{
		CombinedGizmo->SetVisibility(bVisible);
	}
}

void USequencerGhostInteraction::UpdateGizmo()
{
	using namespace UE::SequencerAnimTools;

	// The gizmo sits on the first selected ghost's control (location and rotation, no scale).
	FTransform ControlWorld;
	bool bHasTransform = false;
	if (Manager)
	{
		for (const FGhostKey& Ghost : SelectedGhosts)
		{
			if (const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid))
			{
				bHasTransform = Tracker->GetGhostControlWorldTransform(Ghost, ControlWorld);
				if (bHasTransform)
				{
					// The gizmo sits on the ghost where it is drawn.
					ControlWorld.AddToTranslation(Tracker->GetGhostExpandOffset(Ghost));
					break;
				}
			}
		}
	}

	// The Edit Pivot tool's gizmo moves the selected ghosts while that tool is on.
	if (!bHasTransform || USequencerPivotTool::IsActive())
	{
		SetGizmoVisible(false);
		return;
	}

	EnsureGizmo();
	if (!TransformProxy)
	{
		return;
	}

	const FTransform GizmoTransform(ControlWorld.GetRotation(), ControlWorld.GetLocation());
	if (CombinedGizmo)
	{
		CombinedGizmo->ReinitializeGizmoTransform(GizmoTransform);
	}
	if (TRSGizmo)
	{
		const UEditorInteractiveToolsContext* Context = ToolsContext.Get();
		const IToolsContextQueriesAPI* Queries = Context && Context->ToolManager ? Context->ToolManager->GetContextQueriesAPI() : nullptr;
		const bool bWorld = Queries && Queries->GetCurrentCoordinateSystem() == EToolContextCoordinateSystem::World;

		// Setting the proxy in pivot mode moves the gizmo without broadcasting a transform change.
		TGuardValue<bool> PivotModeGuard(TransformProxy->bSetPivotMode, true);
		TransformProxy->SetTransform(bWorld ? FTransform(GizmoTransform.GetLocation()) : GizmoTransform);
	}
	SetGizmoVisible(true);
}

void USequencerGhostInteraction::GizmoTransformStarted(UTransformProxy* Proxy)
{
	using namespace UE::SequencerAnimTools;

	bPendingClearSelection = false;
	if (!Manager || SelectedGhosts.Num() == 0)
	{
		return;
	}

	bDragging = true;
	DragStartGizmoTransform = Proxy->GetTransform();
	DragStartControlTransforms.Reset();
	DragControlTransforms.Reset();
	DragExpandOffsets.Reset();
	for (const FGhostKey& Ghost : SelectedGhosts)
	{
		FTransform ControlWorld;
		const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Ghost.ItemGuid);
		if (Tracker && Tracker->GetGhostControlWorldTransform(Ghost, ControlWorld))
		{
			DragStartControlTransforms.Add(Ghost, ControlWorld);
			DragExpandOffsets.Add(Ghost, Tracker->GetGhostExpandOffset(Ghost));
		}
	}
	DragTransaction = MakeUnique<FScopedTransaction>(LOCTEXT("MoveControlGhost", "Move Control Ghost"));
}

void USequencerGhostInteraction::GizmoTransformChanged(UTransformProxy* Proxy, FTransform Transform)
{
	using namespace UE::SequencerAnimTools;

	if (!bDragging || !Manager)
	{
		return;
	}

	// Each ghost keeps its offset from the gizmo, so the gizmo's move/rotate/scale applies about its pivot.
	for (const TPair<FGhostKey, FTransform>& Start : DragStartControlTransforms)
	{
		// The gizmo moves the ghost where it is drawn: the control moved by its Screen Space Expand offset.
		const FVector* ExpandOffsetPtr = DragExpandOffsets.Find(Start.Key);
		const FVector ExpandOffset = ExpandOffsetPtr ? *ExpandOffsetPtr : FVector::ZeroVector;
		FTransform DrawnStart = Start.Value;
		DrawnStart.AddToTranslation(ExpandOffset);
		FTransform NewControlWorld = DrawnStart.GetRelativeTransform(DragStartGizmoTransform) * Transform;
		NewControlWorld.AddToTranslation(-ExpandOffset);
		DragControlTransforms.Add(Start.Key, NewControlWorld);
		if (FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Start.Key.ItemGuid))
		{
			Tracker->PreviewGhostControlTransform(Start.Key, NewControlWorld);
		}
	}
}

void USequencerGhostInteraction::GizmoTransformEnded(UTransformProxy* Proxy)
{
	using namespace UE::SequencerAnimTools;

	if (!bDragging)
	{
		return;
	}
	bDragging = false;

	// Group the moved ghosts by tracker and key them at their frames; a control ghosted by several items of a tracker at a frame is keyed once.
	TMap<FSequencerGhostTracker*, TArray<FGhostControlEdit>> EditsByTracker;
	TSet<TTuple<FSequencerGhostTracker*, UControlRig*, FName, FFrameNumber>> KeyedControls;
	if (Manager)
	{
		for (const TPair<FGhostKey, FTransform>& Moved : DragControlTransforms)
		{
			if (FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Moved.Key.ItemGuid))
			{
				bool bAlreadyKeyed = false;
				KeyedControls.Add(MakeTuple(Tracker, Tracker->GetControlItemRig(Moved.Key.ItemGuid), Tracker->GetControlItemName(Moved.Key.ItemGuid), Moved.Key.Frame), &bAlreadyKeyed);
				if (!bAlreadyKeyed)
				{
					EditsByTracker.FindOrAdd(Tracker).Add(FGhostControlEdit{ Moved.Key, Moved.Value });
				}
			}
		}
	}

	if (EditsByTracker.Num() == 0 && DragTransaction.IsValid())
	{
		DragTransaction->Cancel();
	}
	for (TPair<FSequencerGhostTracker*, TArray<FGhostControlEdit>>& Pair : EditsByTracker)
	{
		Pair.Key->KeyGhostControls(Pair.Value);
	}

	DragTransaction.Reset();
	DragStartControlTransforms.Reset();
	DragControlTransforms.Reset();
	DragExpandOffsets.Reset();
	UpdateGizmo();
}

#undef LOCTEXT_NAMESPACE
