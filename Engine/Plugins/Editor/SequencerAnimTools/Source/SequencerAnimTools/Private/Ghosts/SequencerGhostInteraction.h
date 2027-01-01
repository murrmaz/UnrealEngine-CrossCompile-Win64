// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "BaseBehaviors/BehaviorTargetInterfaces.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Delegates/IDelegateInstance.h"
#include "Ghosts/SequencerGhostTracker.h"
#include "InputBehaviorSet.h"
#include "InputCoreTypes.h"
#include "Math/IntPoint.h"
#include "Misc/FrameNumber.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "ScopedTransaction.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "UObject/NameTypes.h"
#include "UObject/Object.h"
#include "UObject/ObjectPtr.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"
#include "SequencerGhostInteraction.generated.h"

class FUICommandList;
class UCombinedTransformGizmo;
class UControlRig;
class UEditorInteractiveToolsContext;
class USingleClickInputBehavior;
class USingleKeyCaptureBehavior;
class UTransformGizmo;
class UTransformProxy;

namespace UE::SequencerAnimTools
{
class FSequencerGhostManager;

/** How a ghost selection change treats the control selection. */
enum class EGhostSelectionMode : uint8
{
	/** Selects and deselects controls without recording it for undo. */
	NoUndo,
	/** Records the control selection changes in the open transaction. */
	RecordUndo,
	/** Leaves controls that are no longer selected at ghost frames as the undo or redo left them. */
	AfterUndo
};
}

/** A selected ghost in the transacted selection, with its control so the ghost is found again when its item is no longer tracked. */
USTRUCT()
struct FSequencerGhostSelectionEntry
{
	GENERATED_BODY()

	UPROPERTY()
	FGuid ItemGuid;

	UPROPERTY()
	FFrameNumber Frame;

	UPROPERTY()
	TWeakObjectPtr<UControlRig> ControlRig;

	UPROPERTY()
	FName ControlName;
};

/** Transacted copy of the ghost selection; an undo or redo that restores it has the interaction select those ghosts again. */
UCLASS(Transient)
class USequencerGhostSelectionProxy : public UObject
{
	GENERATED_BODY()

public:
	UPROPERTY()
	TArray<FSequencerGhostSelectionEntry> Selection;

	// UObject interface
	virtual void PostEditUndo() override;
};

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

	/** Validates a selection marked dirty and keeps the gizmo on the selected ghosts; called by the ghost manager each tick. */
	void Tick();

	/** The selection is validated on the next tick. */
	void MarkSelectionDirty() { bSelectionDirty = true; }

	/** The selection the transacted proxy holds is applied on the next tick. */
	void MarkSelectionRestorePending() { bSelectionRestorePending = true; }

	/** Clears the ghost selection. */
	void ClearSelection();

	/** Runs the ghost command bound to a key; returns whether one ran. */
	bool ProcessCommandBindings(const FKey Key, const bool bRepeat) const;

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

	/** Changes the selection in a transaction, together with the control selection changes it makes. */
	void SelectWithUndo(const TSet<UE::SequencerAnimTools::FGhostKey>& InSelection, bool bKeepLiveSelection);

	/** The selected ghosts as transacted selection entries. */
	TArray<FSequencerGhostSelectionEntry> MakeSelectionEntries() const;

	/** The ghosts transacted selection entries refer to now; an entry whose control is no longer ghosted is skipped. */
	TSet<UE::SequencerAnimTools::FGhostKey> ResolveSelectionEntries(TConstArrayView<FSequencerGhostSelectionEntry> Entries) const;

	/** Drops ghosts that no longer take clicks, and ghosts whose controls are no longer selected at their frames. */
	void ValidateSelection();

	/** Frames the viewport camera on the selected ghosts. */
	void FrameSelection();
	bool HasSelectedGhosts() const { return SelectedGhosts.Num() > 0; }

	void EnsureGizmo();
	void UpdateGizmo();
	void SetGizmoVisible(bool bVisible);

	void GizmoTransformStarted(UTransformProxy* Proxy);
	void GizmoTransformChanged(UTransformProxy* Proxy, FTransform Transform);
	void GizmoTransformEnded(UTransformProxy* Proxy);

	UE::SequencerAnimTools::FSequencerGhostManager* Manager = nullptr;
	TWeakObjectPtr<UEditorInteractiveToolsContext> ToolsContext;

	TSet<UE::SequencerAnimTools::FGhostKey> SelectedGhosts;

	UPROPERTY()
	TObjectPtr<USequencerGhostSelectionProxy> SelectionProxy;

	/** Set by an undo or redo that restored the selection proxy, until the next tick applies it. */
	bool bSelectionRestorePending = false;

	/** Set when the ghosts, a control selection or the selected frames changed since the selection was validated. */
	bool bSelectionDirty = false;
	FDelegateHandle SelectionTimesChangedHandle;

	/** Key commands that act on the selected ghosts. */
	TSharedPtr<FUICommandList> CommandBindings;

	/** Controls this interaction selected at ghost frames. */
	TArray<TPair<TWeakObjectPtr<UControlRig>, FName>> TimedControls;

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
