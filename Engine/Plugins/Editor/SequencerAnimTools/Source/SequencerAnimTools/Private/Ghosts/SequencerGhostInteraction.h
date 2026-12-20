// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BaseBehaviors/BehaviorTargetInterfaces.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Delegates/IDelegateInstance.h"
#include "Ghosts/SequencerGhostTracker.h"
#include "InputBehaviorSet.h"
#include "Math/IntPoint.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "ScopedTransaction.h"
#include "Templates/UniquePtr.h"
#include "UObject/Object.h"
#include "UObject/ObjectPtr.h"
#include "SequencerGhostInteraction.generated.h"

class UCombinedTransformGizmo;
class UEditorInteractiveToolsContext;
class USingleClickInputBehavior;
class USingleKeyCaptureBehavior;
class UTransformGizmo;
class UTransformProxy;

namespace UE::SequencerAnimTools
{
class FSequencerGhostManager;

/** A selected ghost in an undo record, with its control so the ghost is found again when its item is no longer tracked. */
struct FGhostSelectionEntry
{
	FGhostKey Ghost;
	TWeakObjectPtr<UControlRig> ControlRig;
	FName ControlName;
};

/** How a ghost selection change treats the control selection. */
enum class EGhostSelectionMode : uint8
{
	/** Selects and deselects controls without recording it for undo. */
	NoUndo,
	/** Records the control selection changes in the open transaction. */
	RecordUndo,
	/** Applied after an undo or redo: controls that leave the ghost selection keep the selection the transaction gave them. */
	AfterUndo
};
}

/**
 * Viewport interaction for control-shape ghosts: click to select ghosts, move them with a transform
 * gizmo, and key the controls at the ghosts' frames on release. Registered as an input behavior source
 * on the level editor tools context rather than as a tool, so it runs alongside motion trails.
 */
UCLASS(Transient)
class USequencerGhostInteraction : public UObject, public IInputBehaviorSource, public IClickBehaviorTarget
{
	GENERATED_BODY()

public:
	/** Registers the input behaviors with the level editor tools context. */
	void Initialize(UE::SequencerAnimTools::FSequencerGhostManager* InManager);

	/** Deregisters input, destroys the gizmo and clears the selection. */
	void Shutdown();

	/** Validates the selection and keeps the gizmo on the selected ghosts; called by the ghost manager each tick. */
	void Tick();

	/** Clears the ghost selection without an undo record. */
	void ClearSelection();

	/** Replaces the ghost selection with the one an undo record holds, a few ticks after the undo or redo. */
	void RestoreSelection(TConstArrayView<UE::SequencerAnimTools::FGhostSelectionEntry> InSelection);

	// IInputBehaviorSource interface
	virtual const UInputBehaviorSet* GetInputBehaviors() const override { return BehaviorSet; }

	// IClickBehaviorTarget interface
	virtual FInputRayHit IsHitByClick(const FInputDeviceRay& ClickPos) override;
	virtual void OnClicked(const FInputDeviceRay& ClickPos) override;
	virtual void OnUpdateModifierState(int ModifierID, bool bIsOn) override;

private:
	/** The ghost of one of the manager's trackers at a viewport position, if any; bOutHitNothing is set when nothing at all is under it. */
	bool FindGhostAt(const FVector2D& ScreenPosition, UE::SequencerAnimTools::FGhostKey& OutGhost, bool& bOutHitNothing) const;

	/** Finds the ghost under the cursor when the cursor moves, and tells its tracker. */
	void UpdateHover();
	void SetHoveredGhost(const TOptional<UE::SequencerAnimTools::FGhostKey>& InGhost);

	/** The selectable control ghost under the click, if any; bOutHitNothing is set when nothing at all is under it. */
	bool FindClickedGhost(const FInputDeviceRay& ClickPos, UE::SequencerAnimTools::FGhostKey& OutGhost, bool& bOutHitNothing) const;

	/**
	 * Replaces the selection, holds the selected items in their trackers and selects their controls at the ghost frames.
	 * Actors and controls selected at the current time stay selected when bKeepLiveSelection is set.
	 */
	void SetSelection(const TSet<UE::SequencerAnimTools::FGhostKey>& InSelection, bool bKeepLiveSelection,
		UE::SequencerAnimTools::EGhostSelectionMode Mode = UE::SequencerAnimTools::EGhostSelectionMode::NoUndo);

	/** Replaces the selection in a transaction that undoes and redoes the ghost selection and the control selection. */
	void SelectWithUndo(const TSet<UE::SequencerAnimTools::FGhostKey>& InSelection, bool bKeepLiveSelection);

	/** The selected ghosts as undo record entries. */
	TArray<UE::SequencerAnimTools::FGhostSelectionEntry> MakeSelectionEntries() const;

	/** The ghosts undo record entries refer to now; an entry whose control is no longer ghosted is skipped. */
	TSet<UE::SequencerAnimTools::FGhostKey> ResolveSelectionEntries(TConstArrayView<UE::SequencerAnimTools::FGhostSelectionEntry> Entries) const;

	void OnPostUndoRedo(TConstArrayView<UObject*> InRestoredObjects);

	void EnsureGizmo();
	void UpdateGizmo();
	void SetGizmoVisible(bool bVisible);

	void GizmoTransformStarted(UTransformProxy* Proxy);
	void GizmoTransformChanged(UTransformProxy* Proxy, FTransform Transform);
	void GizmoTransformEnded(UTransformProxy* Proxy);

	UE::SequencerAnimTools::FSequencerGhostManager* Manager = nullptr;
	TWeakObjectPtr<UEditorInteractiveToolsContext> ToolsContext;

	TSet<UE::SequencerAnimTools::FGhostKey> SelectedGhosts;

	/** Controls this interaction selected at ghost frames. */
	TArray<TPair<TWeakObjectPtr<UControlRig>, FName>> TimedControls;

	/** Ticks left after an undo or redo before the selected ghosts' controls are selected again and the selection is validated. */
	int32 UndoReselectTicks = 0;
	FDelegateHandle PostUndoRedoHandle;

	/** The ghost selection of an undo record, applied when UndoReselectTicks runs out. */
	TOptional<TArray<UE::SequencerAnimTools::FGhostSelectionEntry>> PendingUndoSelection;

	/** The ghost under the cursor, the cursor position it was found at, and ticks left to test again without cursor movement. */
	TOptional<UE::SequencerAnimTools::FGhostKey> HoveredGhost;
	FIntPoint LastHoverPosition = FIntPoint(MIN_int32, MIN_int32);
	int32 HoverRetestTicks = 0;

	UPROPERTY()
	TObjectPtr<UInputBehaviorSet> BehaviorSet;
	UPROPERTY()
	TObjectPtr<USingleClickInputBehavior> ClickBehavior;
	UPROPERTY()
	TObjectPtr<USingleKeyCaptureBehavior> EscapeBehavior;

	UPROPERTY()
	TObjectPtr<UTransformProxy> TransformProxy;
	UPROPERTY()
	TObjectPtr<UCombinedTransformGizmo> CombinedGizmo;
	UPROPERTY()
	TObjectPtr<UTransformGizmo> TRSGizmo;

	/** Drag state: gizmo and control world transforms at drag start, and the current (previewed) control transforms. */
	bool bDragging = false;
	FTransform DragStartGizmoTransform;
	TMap<UE::SequencerAnimTools::FGhostKey, FTransform> DragStartControlTransforms;
	TMap<UE::SequencerAnimTools::FGhostKey, FTransform> DragControlTransforms;
	/** Screen Space Expand world offset of each dragged ghost at drag start. */
	TMap<UE::SequencerAnimTools::FGhostKey, FVector> DragExpandOffsets;
	TUniquePtr<FScopedTransaction> DragTransaction;

	/** Set by a plain click on empty space; the selection is cleared on the next tick unless a gizmo drag started. */
	bool bPendingClearSelection = false;

	bool bShiftDown = false;
	bool bCtrlDown = false;
};
