// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "ScopedTransaction.h"
#include "Containers/Map.h"
#include "Containers/Set.h"
#include "Delegates/IDelegateInstance.h"
#include "Misc/Guid.h"
#include "Templates/UniquePtr.h"
#include "TickableEditorObject.h"
#include "UObject/StrongObjectPtr.h"

class ISequencer;
class UControlRig;
class UObject;
class USequencerGhostInteraction;
struct FSequencerGhostSettings;

namespace UE
{
namespace SequencerAnimTools
{

class FSequencerGhostTracker;
struct FGhostKey;
struct FSavedGhostPin;

/**
 * Owns the Toggle Ghosts feature lifecycle: activates when bShowGhosts turns on, keeps one
 * FSequencerGhostTracker per open sequencer, and ticks them so dirty state coalesces into at
 * most one evaluation per editor frame.
 *
 * Deliberately NOT an interactive (ITF) tool: motion trails run as the exclusive left-side
 * "SequencerMotionTrail" tool, and activating another tool would shut trails down. Driving
 * ghosts from a tickable object lets both features run at once.
 */
class FSequencerGhostManager : public FTickableEditorObject
{
public:
	FSequencerGhostManager();
	virtual ~FSequencerGhostManager() override;

	// FTickableEditorObject interface
	virtual void Tick(float DeltaTime) override;
	virtual ETickableTickType GetTickableTickType() const override { return ETickableTickType::Conditional; }
	virtual bool IsTickable() const override;
	virtual TStatId GetStatId() const override;

	/** The tracker that owns a ghost item. */
	FSequencerGhostTracker* FindTrackerForItem(const FGuid& ItemGuid) const;

	/** The item of a control that follows the current settings, in any tracker; an invalid id when it is not tracked. */
	FGuid FindControlItem(const UControlRig* InControlRig, const FName& InControlName) const;

	/** The viewport interaction with control ghosts; null while ghosts are not shown. */
	USequencerGhostInteraction* GetInteraction() const;

	/** The tracker drawing ghosts for a sequencer, or null. */
	FSequencerGhostTracker* FindTrackerForSequencer(const ISequencer* Sequencer) const;

	/** True while ghosts are shown. */
	bool IsActive() const { return bActive; }

	/** True if the current settings or the settings kept by a pinned item allow ghost posing. */
	bool AllowsGhostPosing() const;

	/** Passes the viewport ghost selection to every tracker (highlight + keep the items tracked). */
	void SetSelectedGhosts(const TSet<FGhostKey>& SelectedGhosts);

	/** Every pinned item: the trackers' pins and the saved pins of sequences that are not open. */
	TArray<FSavedGhostPin> GetPins() const;

	/** Replaces every pinned item with InPins. */
	void SetPins(const TArray<FSavedGhostPin>& InPins);

	/** Unpins the items that keep InSettings, including their saved pins. */
	void UnpinSettings(const TSharedPtr<const FSequencerGhostSettings>& InSettings);

	/** Makes every tracker resolve its items and ghost frames again on its next update. */
	void MarkTrackersDirty();

	/** Changes whenever a ghost option or ghost render setting changes. */
	uint32 GetSettingsSerial() const { return SettingsSerial; }

private:
	void OnGhostOptionChanged(FName PropertyName);
	void OnRenderSettingChanged(FName PropertyName);
	void Activate();
	void Deactivate();
	void RebuildTrackers();

	/** Moves every tracker's pinned items into SavedPins. */
	void SaveTrackerPins();

	void OnDeleteAllPinned();

	/** Points the saved pins at the objects that replaced theirs. */
	void OnObjectsReplaced(const TMap<UObject*, UObject*>& ReplacementMap);

	TArray<TUniquePtr<FSequencerGhostTracker>> Trackers;

	FDelegateHandle OnGhostOptionChangedHandle;
	FDelegateHandle OnRenderSettingChangedHandle;
	FDelegateHandle OnSequencersChangedHandle;
	FDelegateHandle OnDeleteAllPinnedHandle;
	FDelegateHandle OnObjectsReplacedHandle;

	/** Pinned items kept across ghost toggles and sequencer changes, re-pinned by trackers whose sequence owns them. */
	TArray<FSavedGhostPin> SavedPins;

	/** Viewport selection and gizmo manipulation of control ghosts; exists only while active. */
	TStrongObjectPtr<USequencerGhostInteraction> Interaction;

	bool bActive = false;
	uint32 SettingsSerial = 0;
};

/** Opens a transaction; pins and unpins made while it is open are undone and redone with it. */
class FScopedGhostPinTransaction
{
public:
	explicit FScopedGhostPinTransaction(const FText& InDescription);
	~FScopedGhostPinTransaction();

private:
	FScopedTransaction Transaction;
	TArray<FSavedGhostPin> PinsBefore;
};

} // namespace SequencerAnimTools
} // namespace UE
