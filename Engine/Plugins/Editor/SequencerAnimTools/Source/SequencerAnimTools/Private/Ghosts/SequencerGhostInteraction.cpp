// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Ghosts/SequencerGhostInteraction.h"

#include "AnimationGhostingSubsystem.h"
#include "BaseBehaviors/SingleClickBehavior.h"
#include "BaseBehaviors/SingleKeyCaptureBehavior.h"
#include "BaseGizmos/CombinedTransformGizmo.h"
#include "BaseGizmos/TransformProxy.h"
#include "BaseSequencerAnimTool.h"
#include "ControlRig.h"
#include "CoreGlobals.h"
#include "EditMode/ControlRigEditMode.h"
#include "EditMode/ControlRigSelectionTimes.h"
#include "Editor.h"
#include "EditorGizmos/TransformGizmo.h"
#include "EditorModeManager.h"
#include "EngineUtils.h"
#include "Framework/Application/SlateApplication.h"
#include "Ghosts/SequencerGhostManager.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "HitProxies.h"
#include "ISequencer.h"
#include "InputRouter.h"
#include "InteractiveGizmoManager.h"
#include "InteractiveToolManager.h"
#include "MVVM/Selection/Selection.h"
#include "MVVM/ViewModels/SequencerEditorViewModel.h"
#include "Misc/Change.h"
#include "Misc/ITransaction.h"
#include "Modules/ModuleManager.h"
#include "ScopedTransaction.h"
#include "SequencerAnimToolsModule.h"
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

// Ticks after an undo or redo before the ghost selection is applied to the controls again.
constexpr int32 UndoReselectTickCount = 2;

// Control rigs active in the Control Rig edit mode.
TArray<UControlRig*> GetEditModeControlRigs()
{
	if (FControlRigEditMode* ControlRigEditMode = static_cast<FControlRigEditMode*>(GLevelEditorModeTools().GetActiveMode(FControlRigEditMode::ModeName)))
	{
		return ControlRigEditMode->GetControlRigsArray(/*bIsVisible*/ false);
	}
	return TArray<UControlRig*>();
}

// Undo record of a ghost selection change: the selected ghosts before and after it.
class FGhostSelectionChange : public FCommandChange
{
public:
	FGhostSelectionChange(TArray<FGhostSelectionEntry> InSelectionBefore, TArray<FGhostSelectionEntry> InSelectionAfter)
		: SelectionBefore(MoveTemp(InSelectionBefore))
		, SelectionAfter(MoveTemp(InSelectionAfter))
	{
	}

	virtual void Apply(UObject* Object) override
	{
		Restore(SelectionAfter);
	}

	virtual void Revert(UObject* Object) override
	{
		Restore(SelectionBefore);
	}

	virtual FString ToString() const override
	{
		return TEXT("Ghost Selection Change");
	}

private:
	static void Restore(TConstArrayView<FGhostSelectionEntry> Selection)
	{
		const FSequencerAnimToolsModule* Module = FModuleManager::GetModulePtr<FSequencerAnimToolsModule>("SequencerAnimTools");
		const FSequencerGhostManager* GhostManager = Module ? Module->GetGhostManager() : nullptr;
		if (USequencerGhostInteraction* Interaction = GhostManager ? GhostManager->GetInteraction() : nullptr)
		{
			Interaction->RestoreSelection(Selection);
		}
	}

	TArray<FGhostSelectionEntry> SelectionBefore;
	TArray<FGhostSelectionEntry> SelectionAfter;
};

} // namespace UE::SequencerAnimTools::GhostInteractionPrivate

void USequencerGhostInteraction::Initialize(UE::SequencerAnimTools::FSequencerGhostManager* InManager)
{
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	Manager = InManager;

	BehaviorSet = NewObject<UInputBehaviorSet>(this);

	ClickBehavior = NewObject<USingleClickInputBehavior>(this);
	ClickBehavior->SetUseLeftMouseButton();
	ClickBehavior->Initialize(this);
	ClickBehavior->Modifiers.RegisterModifier(ShiftModifierId, FInputDeviceState::IsShiftKeyDown);
	ClickBehavior->Modifiers.RegisterModifier(CtrlModifierId, FInputDeviceState::IsCtrlKeyDown);
	BehaviorSet->Add(ClickBehavior, this);

	// Escape clears the ghost selection; only captured while ghosts are selected.
	EscapeBehavior = NewObject<USingleKeyCaptureBehavior>(this);
	EscapeBehavior->Initialize(this, EscapeModifierId, EKeys::Escape);
	EscapeBehavior->ModifierCheckFunc = [this](const FInputDeviceState&)
	{
		return SelectedGhosts.Num() > 0;
	};
	BehaviorSet->Add(EscapeBehavior, this);

	if (UEditorInteractiveToolsContext* Context = GLevelEditorModeTools().GetInteractiveToolsContext())
	{
		ToolsContext = Context;
		Context->InputRouter->RegisterSource(this);
	}

	PostUndoRedoHandle = FEditorDelegates::PostUndoRedo.AddUObject(this, &USequencerGhostInteraction::OnPostUndoRedo);
}

void USequencerGhostInteraction::OnPostUndoRedo(TConstArrayView<UObject*> InRestoredObjects)
{
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	if (SelectedGhosts.Num() > 0 || PendingUndoSelection.IsSet())
	{
		UndoReselectTicks = UndoReselectTickCount;
	}
}

void USequencerGhostInteraction::RestoreSelection(TConstArrayView<UE::SequencerAnimTools::FGhostSelectionEntry> InSelection)
{
	using namespace UE::SequencerAnimTools;
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	PendingUndoSelection = TArray<FGhostSelectionEntry>(InSelection);
	UndoReselectTicks = UndoReselectTickCount;
}

void USequencerGhostInteraction::Shutdown()
{
	FEditorDelegates::PostUndoRedo.Remove(PostUndoRedoHandle);
	PostUndoRedoHandle.Reset();
	UndoReselectTicks = 0;
	PendingUndoSelection.Reset();

	ClearSelection();
	HoveredGhost.Reset();
	DragTransaction.Reset();
	bDragging = false;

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

	if (UndoReselectTicks > 0)
	{
		// After an undo or redo the selection is the one its record holds, or else the selected ghosts stay selected.
		if (--UndoReselectTicks == 0)
		{
			if (PendingUndoSelection.IsSet())
			{
				const TSet<FGhostKey> RestoredGhosts = ResolveSelectionEntries(PendingUndoSelection.GetValue());
				PendingUndoSelection.Reset();
				SetSelection(RestoredGhosts, /*bKeepLiveSelection*/ true, EGhostSelectionMode::AfterUndo);
			}
			else
			{
				SetSelection(TSet<FGhostKey>(SelectedGhosts), /*bKeepLiveSelection*/ true);
			}
			if (SelectedGhosts.Num() == 0)
			{
				SetGizmoVisible(false);
			}
		}
	}
	else if (SelectedGhosts.Num() > 0)
	{
		// Drop ghosts that no longer take clicks, and ghosts whose controls are no longer selected at their frames.
		const UE::ControlRigEditor::FControlRigSelectionTimes& SelectionTimes = UE::ControlRigEditor::FControlRigSelectionTimes::Get();
		TSet<FGhostKey> ValidGhosts;
		for (const FGhostKey& Ghost : SelectedGhosts)
		{
			const FSequencerGhostTracker* Tracker = Manager ? Manager->FindTrackerForItem(Ghost.ItemGuid) : nullptr;
			const UControlRig* ControlRig = Tracker ? Tracker->GetControlItemRig(Ghost.ItemGuid) : nullptr;
			const FName ControlName = Tracker ? Tracker->GetControlItemName(Ghost.ItemGuid) : FName();
			const bool bSelectable = Tracker && Tracker->IsGhostSelectable(Ghost);
			const bool bSelectedAtFrame = ControlRig && ControlRig->IsControlSelected(ControlName) && SelectionTimes.GetTimes(ControlRig, ControlName).Contains(Ghost.Frame);
			if (bSelectable && bSelectedAtFrame)
			{
				ValidGhosts.Add(Ghost);
			}
			else
			{
				UE_LOGF(LogSequencerGhostInteraction, Verbose, "Dropped ghost %ls frame %d: selectable %d, selected at frame %d",
					*ControlName.ToString(), Ghost.Frame.Value, bSelectable ? 1 : 0, bSelectedAtFrame ? 1 : 0);
			}
		}

		if (ValidGhosts.Num() != SelectedGhosts.Num())
		{
			SetSelection(ValidGhosts, /*bKeepLiveSelection*/ true);
		}
	}

	UpdateGizmo();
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
	using namespace UE::SequencerAnimTools::GhostInteractionPrivate;

	// A selection that changes nothing is not recorded.
	if (bKeepLiveSelection && InSelection.Num() == SelectedGhosts.Num() && InSelection.Includes(SelectedGhosts))
	{
		return;
	}

	PendingUndoSelection.Reset();
	UndoReselectTicks = 0;

	const FScopedTransaction Transaction(LOCTEXT("SelectControlGhost", "Select Control Ghost"), !GIsTransacting);
	TArray<FGhostSelectionEntry> SelectionBefore = MakeSelectionEntries();
	SetSelection(InSelection, bKeepLiveSelection, EGhostSelectionMode::RecordUndo);
	if (GUndo)
	{
		GUndo->StoreUndo(USequencerGhostToolOptions::GetGhostOptions(),
			MakeUnique<FGhostSelectionChange>(MoveTemp(SelectionBefore), MakeSelectionEntries()));
	}
}

TArray<UE::SequencerAnimTools::FGhostSelectionEntry> USequencerGhostInteraction::MakeSelectionEntries() const
{
	using namespace UE::SequencerAnimTools;

	TArray<FGhostSelectionEntry> Entries;
	Entries.Reserve(SelectedGhosts.Num());
	for (const FGhostKey& Ghost : SelectedGhosts)
	{
		FGhostSelectionEntry& Entry = Entries.AddDefaulted_GetRef();
		Entry.Ghost = Ghost;
		if (const FSequencerGhostTracker* Tracker = Manager ? Manager->FindTrackerForItem(Ghost.ItemGuid) : nullptr)
		{
			Entry.ControlRig = Tracker->GetControlItemRig(Ghost.ItemGuid);
			Entry.ControlName = Tracker->GetControlItemName(Ghost.ItemGuid);
		}
	}
	return Entries;
}

TSet<UE::SequencerAnimTools::FGhostKey> USequencerGhostInteraction::ResolveSelectionEntries(TConstArrayView<UE::SequencerAnimTools::FGhostSelectionEntry> Entries) const
{
	using namespace UE::SequencerAnimTools;

	TSet<FGhostKey> Ghosts;
	if (!Manager)
	{
		return Ghosts;
	}

	for (const FGhostSelectionEntry& Entry : Entries)
	{
		// The entry's item when it is still a tracked control item, else the item now tracked for its control.
		const FSequencerGhostTracker* Tracker = Manager->FindTrackerForItem(Entry.Ghost.ItemGuid);
		if (Tracker && Tracker->GetControlItemRig(Entry.Ghost.ItemGuid))
		{
			Ghosts.Add(Entry.Ghost);
		}
		else if (const UControlRig* ControlRig = Entry.ControlRig.Get())
		{
			const FGuid ItemGuid = Manager->FindControlItem(ControlRig, Entry.ControlName);
			if (ItemGuid.IsValid())
			{
				Ghosts.Add(FGhostKey{ ItemGuid, Entry.Ghost.Frame });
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

	if (!bHasTransform)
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
