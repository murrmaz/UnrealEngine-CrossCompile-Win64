// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "ActorForWorldTransforms.h"
#include "Containers/Map.h"
#include "GhostTypes.h"
#include "Ghosts/SequencerGhostOptions.h"
#include "Math/Box.h"
#include "Misc/Guid.h"
#include "Misc/Optional.h"
#include "MovieSceneSequenceID.h"
#include "Templates/SharedPointer.h"
#include "Tools/EvaluateSequencerTools.h"
#include "UObject/ObjectKey.h"
#include "UObject/WeakObjectPtr.h"
#include "UObject/WeakObjectPtrTemplates.h"

class AActor;
class ISequencer;
class UControlRig;
class UMovieScene;
class UMovieSceneControlRigParameterTrack;
class UMovieSceneSequence;
class UMovieSceneTrack;
class UMaterialInterface;
class UMeshComponent;
class USkeletalMesh;
class USkeletalMeshComponent;
class UStaticMesh;
class UStaticMeshComponent;
class UWorld;
struct FRigControlElement;
enum class EMovieSceneDataChangeType;
enum class EGhostTiming : uint8;

namespace UE
{
namespace SequencerAnimTools
{

/** Identifies one drawn ghost: a tracked item at a ghost frame. */
struct FGhostKey
{
	FGuid ItemGuid;
	FFrameNumber Frame;

	bool operator==(const FGhostKey& Other) const { return ItemGuid == Other.ItemGuid && Frame == Other.Frame; }
	friend uint32 GetTypeHash(const FGhostKey& Key) { return HashCombine(GetTypeHash(Key.ItemGuid), GetTypeHash(Key.Frame)); }
};

/** A pinned item saved by object reference, so ghosts can re-pin it when they're turned on again. */
struct FSavedGhostPin
{
	enum class EType : uint8
	{
		Control,
		Object,
		Skeletal
	};
	EType Type = EType::Control;

	// Control items
	TWeakObjectPtr<UControlRig> ControlRig;
	FName ControlName;
	TWeakObjectPtr<UMovieSceneControlRigParameterTrack> ControlTrack;

	// Object and skeletal items
	FActorForWorldTransforms Actor;
	TWeakObjectPtr<UMovieSceneTrack> ObjectTrack;
	FGuid BindingGuid;

	/** The settings the pin keeps; null when it follows the current settings. */
	TSharedPtr<const FSequencerGhostSettings> Settings;

	/** The poses a skeletal pin that keeps settings draws instead of evaluating; null when it evaluates. */
	TSharedPtr<const FSequencerGhostPoses> Poses;
};

/** A control ghost moved to a new control world transform, to be keyed at the ghost's frame. */
struct FGhostControlEdit
{
	FGhostKey Ghost;
	FTransform NewControlWorld;
};

/**
 * Tracks the ghosted items (selected and/or pinned control rig controls, static mesh components and
 * skeletal mesh components) of one open sequencer, evaluates their transforms and poses at the ghost
 * frames around the current frame, caches the results per frame, and submits ghost instances to the
 * AnimationGhosting subsystem.
 */
class FSequencerGhostTracker
{
public:
	explicit FSequencerGhostTracker(TWeakPtr<ISequencer> InWeakSequencer);
	~FSequencerGhostTracker();

	/** Called once per editor tick by the ghost manager; coalesces all dirty state into one evaluation. */
	void UpdateIfDirty();

	/** Ghost frame range/stepping options changed; re-evaluate on next update. */
	void MarkFramesDirty() { bFramesDirty = true; }

	/** Tracked item set may have changed (selection, pinning, rig edits); re-resolve and re-evaluate. */
	void MarkItemsDirty() { bItemsDirty = true; }

	/** Render toggles changed; re-submit the cached ghosts without re-evaluating the sequencer. */
	void ResubmitCachedGhosts();

	/** Adds this tracker's pinned items to OutPins. */
	void SavePinnedItems(TArray<FSavedGhostPin>& OutPins) const;

	/**
	 * Re-pins the saved items that belong to this tracker's sequence and returns how many were restored; restored entries are removed from InOutPins.
	 * A pin that keeps settings becomes a new item each time. OutItems takes the restored item ids.
	 */
	int32 RestorePinnedItems(TArray<FSavedGhostPin>& InOutPins, TArray<FGuid>* OutItems = nullptr);

	/** The sequencer this tracker draws ghosts for. */
	TSharedPtr<ISequencer> GetSequencer() const { return WeakSequencer.Pin(); }

	/** This tracker's client on the ghosting subsystem. */
	const FGuid& GetClientId() const { return ClientId; }

	/**
	 * Pins a control's ghost without selecting it; returns the item id, or an invalid id when it can't be pinned.
	 * With InSettings the pin is a new item that keeps those settings.
	 */
	FGuid PinControl(UControlRig* InControlRig, const FName& InControlName, UMovieSceneControlRigParameterTrack* InTrack,
		const TSharedPtr<const FSequencerGhostSettings>& InSettings = nullptr);

	/**
	 * Pins the ghosts of an actor's static mesh components, or of its skeletal mesh components when it has none;
	 * returns the item ids. Static meshes need the actor's transform track. With InSettings the pins are new items that keep those settings.
	 */
	TArray<FGuid> PinActor(AActor* InActor, UMovieSceneTrack* InTransformTrack, const FGuid& InBindingGuid,
		const TSharedPtr<const FSequencerGhostSettings>& InSettings = nullptr);

	/**
	 * Pins a skeletal mesh component's ghost; returns the item id, or an invalid id when it can't be pinned. The binding must resolve
	 * to the component or its owner. With InSettings the pin is a new item that keeps those settings, and draws InPoses when set.
	 */
	FGuid PinSkeletalMesh(USkeletalMeshComponent* InComponent, const FGuid& InBindingGuid,
		const TSharedPtr<const FSequencerGhostSettings>& InSettings = nullptr, const TSharedPtr<const FSequencerGhostPoses>& InPoses = nullptr);

	/**
	 * Evaluates the ghost frames of these skeletal items that keep settings, and makes them keep those poses from then on.
	 * An item with no evaluated ghost frame keeps no poses; returns how many such items there were.
	 */
	int32 KeepCurrentPoses(TConstArrayView<FGuid> InItems);

	/** True if the current settings or the settings kept by a pinned item allow ghost posing. */
	bool AllowsGhostPosing() const;

	/** Sorted frames (ticks) of the ghosts currently drawn. */
	TArray<FFrameNumber> GetGhostFrames() const;

	/** True if this tracker owns the item (control, object or skeletal). */
	bool HasItem(const FGuid& ItemGuid) const;

	/** Control rig and control name of a tracked control item; null and none when it is not one. */
	UControlRig* GetControlItemRig(const FGuid& ItemGuid) const;
	FName GetControlItemName(const FGuid& ItemGuid) const;

	/** The item of a control that follows the current settings; an invalid id when the control is not tracked. */
	FGuid FindControlItem(const UControlRig* InControlRig, const FName& InControlName) const;

	/** True once after the sequencer focused another sequence. */
	bool ConsumeSequenceActivated();

	/** True once after the drawn ghosts changed or a control of a bound rig was selected or deselected. */
	bool ConsumeGhostsChanged();


	/** Whether a ghost last submitted for drawing takes clicks. */
	bool IsGhostSelectable(const FGhostKey& Ghost) const;

	/** Selected ghosts are highlighted, and their items are kept tracked even if no longer selected or pinned. */
	void SetSelectedGhosts(const TSet<FGhostKey>& InSelectedGhosts);

	/**
	 * The ghost under the cursor, or null. A hovered control ghost is highlighted; a hovered skeletal ghost
	 * makes the controls it poses clickable at its frame.
	 */
	void SetHoveredGhost(const FGhostKey* InGhost);

	/** World transform of a control item's control at a cached ghost frame. */
	bool GetGhostControlWorldTransform(const FGhostKey& Ghost, FTransform& OutControlWorld) const;

	/** True when the cached ghost frames hold what the focused sequence evaluates to now. */
	bool IsFrameCacheCurrent() const;

	/** World offset Screen Space Expand last moved a ghost by; zero when it did not move. */
	FVector GetGhostExpandOffset(const FGhostKey& Ghost) const;

	/** Adds the world bounds of a ghost last submitted for drawing, where it is drawn, to OutBounds; false when it has none. */
	bool GetGhostBounds(const FGhostKey& Ghost, FBox& OutBounds) const;

	/** Moves a control ghost's drawn shape to a new control world transform without keying (drag preview). */
	void PreviewGhostControlTransform(const FGhostKey& Ghost, const FTransform& NewControlWorld);

	/** Moves the drawn shapes of several control ghosts to new control world transforms without keying (drag preview). */
	void PreviewGhostControlTransforms(TArrayView<const FGhostControlEdit> Edits);

	/** Keys each control at its ghost's frame to the new world transform, keying only the channels that changed. */
	void KeyGhostControls(TArrayView<const FGhostControlEdit> Edits);

private:
	struct FGhostedControl
	{
		TWeakObjectPtr<UControlRig> ControlRig;
		FName ControlName;
		TWeakObjectPtr<UMovieSceneControlRigParameterTrack> Track;
		TSharedPtr<UE::AIE::FArrayOfTransforms> WorldTransforms;
		FText DisplayName;
		/** The settings a pinned item keeps; null when it follows the current settings. */
		TSharedPtr<const FSequencerGhostSettings> PinnedSettings;
		bool bPinned = false;
		bool bSelected = false;
		/** Tracked because a ghosted skeletal mesh component poses its shape; ImplicitSource is that component. */
		bool bImplicit = false;
		TWeakObjectPtr<USkeletalMeshComponent> ImplicitSource;
	};

	struct FGhostedObject
	{
		/** Tracks the static mesh component directly so the evaluated array is the mesh's world transform. */
		FActorForWorldTransforms Actor;
		TWeakObjectPtr<UMovieSceneTrack> Track;
		TSharedPtr<UE::AIE::FArrayOfTransforms> WorldTransforms;
		TSharedPtr<UE::AIE::FArrayOfTransforms> ParentTransforms;
		FText DisplayName;
		TSharedPtr<const FSequencerGhostSettings> PinnedSettings;
		bool bPinned = false;
		bool bSelected = false;
	};

	struct FGhostedSkeletal
	{
		/** Tracks the skeletal mesh component directly so the evaluated array is the component's world transform. */
		FActorForWorldTransforms Actor;
		/** Sequencer binding the component was resolved from (used for keys mode). */
		FGuid BindingGuid;
		TSharedPtr<UE::AIE::FArrayOfTransforms> WorldTransforms;
		TSharedPtr<UE::AIE::FArrayOfTransforms> ParentTransforms;
		FText DisplayName;
		TSharedPtr<const FSequencerGhostSettings> PinnedSettings;
		/** The poses the item draws instead of evaluating; only set with PinnedSettings. */
		TSharedPtr<const FSequencerGhostPoses> KeptPoses;
		bool bPinned = false;
		bool bSelected = false;
	};

	/** A component whose pose and world transform are evaluated for the control shapes it poses. */
	struct FGhostPoseSource
	{
		TSharedPtr<UE::AIE::FArrayOfTransforms> WorldTransforms;
		TSharedPtr<UE::AIE::FArrayOfTransforms> ParentTransforms;
	};

	/** Evaluated results for one frame: item world transforms and skeletal item poses, keyed by item guid, and pose source poses and world transforms. */
	struct FGhostFrameData
	{
		TMap<FGuid, FTransform> Transforms;
		TMap<FGuid, TSharedRef<const TArray<FTransform>>> Poses;
		TMap<TObjectKey<USkeletalMeshComponent>, TSharedRef<const TArray<FTransform>>> SourcePoses;
		TMap<TObjectKey<USkeletalMeshComponent>, FTransform> SourceTransforms;
	};

	/** The ghost frames of the items that share settings: the current settings, or the settings kept by a group of pins. */
	struct FGhostFrameSet
	{
		/** Null for the current settings. */
		TSharedPtr<const FSequencerGhostSettings> PinnedSettings;
		FSequencerGhostSettings Settings;

		/** True when the set's items draw kept poses; its frames are then the kept poses' frames and are never evaluated. */
		bool bKeptPoses = false;
		TArray<FFrameNumber> KeptPoseFrames;

		/** Sorted, display-snapped ghost frames, excluding the current frame, and the bounds of the frame step range. */
		TArray<FFrameNumber> Frames;
		FFrameNumber RangeStart;
		FFrameNumber RangeEnd;

		/**
		 * Key, mark and custom frame timing: ghost frame -> index among all such frames. Empty in the frame step timing.
		 * Sets that share their outline bits with other sets: ghost frame -> index among the drawn frames of all of them.
		 */
		TMap<FFrameNumber, int32> OutlineGroups;

		/** Number of drawn frames of all the sets sharing the set's outline bits; 0 when the set shares with no other set. */
		int32 NumSharedFrames = 0;

		/** Time Posing colors: ghost frame -> outline bit within the set's run of bits. Empty otherwise. */
		TMap<FFrameNumber, int32> TimePosingOutlineBits;

		/** Ticks per frame step, for the outline groups of the frame step timing. */
		int32 StepTicks = 1;

		/** The run of outline bits the set's ghosts use, shared with the sets of the same look and colors, and how many neighbouring frames share one. */
		int32 FirstOutlineBit = 0;
		int32 NumOutlineBits = UE::AnimationGhosting::NumGhostOutlineBits;
		int32 FramesPerGroup = 1;

		/** Distances in ticks from the current frame to the nearest and farthest drawn frame on each side. */
		int32 PreNear = 0;
		int32 PreFar = 0;
		int32 PostNear = 0;
		int32 PostFar = 0;

		/** The render choices of the kept settings. */
		TOptional<UE::AnimationGhosting::FGhostRenderOverride> RenderOverride;
	};

	/** Screen Space Expand data of a cached ghost. */
	struct FGhostExpand
	{
		/** Pixels the ghost moves sideways on screen: negative before the current frame, positive after it. */
		int32 Pixels = 0;

		/** The point whose view depth turns the pixels into a world offset, relative to the ghost's world transform. */
		FVector LocalPivot = FVector::ZeroVector;

		/** The actor the ghost belongs to; an actor's ghosts of one frame move together. */
		FObjectKey Owner;
	};

	/**
	 * The control's shape mesh (static or skeletal) and its transform relative to the control. OutPoseSource is set when the
	 * skeletal mesh is posed by that component and drawn at its world transform instead of following the control.
	 * Hidden controls have no shape unless bRequireVisible is false.
	 */
	bool GetControlShape(const FGhostedControl& Item, UStaticMesh*& OutStaticMesh, USkeletalMesh*& OutSkeletalMesh, FTransform& OutLocalShapeTransform,
		USkeletalMeshComponent*& OutPoseSource, bool bRequireVisible = true) const;

	/** The material a live shape actor uses for this control: shape library material, its color parameter and the control's shape color. */
	bool GetControlShapeOriginalMaterial(const FGhostedControl& Item, UMaterialInterface*& OutMaterial, FName& OutColorParameter, FLinearColor& OutColor) const;

	/** Shared reference pose of a skeletal shape mesh, cached per mesh. */
	TSharedRef<const TArray<FTransform>> GetShapeRefPose(USkeletalMesh* Mesh);

	/** Re-resolve the tracked item set from the sequencer selection and the pinned list. */
	void RefreshTrackedItems();

	/** Tracks, as implicit items, the controls whose shapes are posed by a ghosted skeletal mesh component. */
	void RefreshImplicitControls();
	void Evaluate();

	/** The frame set of the items with these kept settings (null for the current settings), or null. */
	const FGhostFrameSet* FindFrameSet(const TSharedPtr<const FSequencerGhostSettings>& PinnedSettings) const;

	/** The settings an item keeps, or null when it follows the current settings. */
	const FSequencerGhostSettings* FindItemPinnedSettings(const FGuid& ItemGuid) const;

	/** True if the predicate holds for the current settings or the settings kept by a pinned item. */
	bool AnySettings(TFunctionRef<bool(const FSequencerGhostSettings&)> Predicate) const;

	/**
	 * Fills the set's sorted, display-snapped ghost frames for its settings, excluding the current frame, its range bounds and outline groups.
	 * The frame step timing stays within the before/after range; keys, marks and custom frames cover the playback range.
	 */
	void BuildDesiredFrames(ISequencer& Sequencer, const FFrameNumber& CurrentFrame, const FFrameNumber& TicksPerDisplayFrame, FGhostFrameSet& InOutSet) const;

	/** Adds the key or mark times (in ticks) within [RangeStart, RangeEnd] of the set's items, for the key and mark timing modes. */
	void GatherTimingTimes(ISequencer& Sequencer, const FGhostFrameSet& Set, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes) const;


	/** Evaluates the sequencer at the given sorted frames and stores the results in FrameCache. */
	bool EvaluateFrames(ISequencer& Sequencer, const TArray<FFrameNumber>& Frames, const FFrameNumber& TicksPerDisplayFrame);

	/** Evaluates frames that lie on one display-frame grid; adds the tracks and actors to restore afterwards. */
	bool EvaluateFrameRun(UWorld* World, ISequencer& Sequencer, TConstArrayView<FFrameNumber> Frames, const FFrameNumber& TicksPerDisplayFrame,
		TSet<const UMovieSceneTrack*>& InOutDependentTracks, TSet<AActor*>& InOutEvaluatedActors);

	/** Copies every item's evaluated transform (and skeletal pose) at Index into FrameCache[Frame]. */
	void CaptureFrame(int32 Index, const FFrameNumber& Frame);

	/** Re-poses the skeletal meshes of these actors (and their attach parents) at the sequencer's current time. */
	static void RefreshSkeletalMeshesAtCurrentTime(const TSet<AActor*>& Actors);

	void InvalidateFrameCache();
	void TrimFrameCache();

	void ComposeAndSubmit(const FFrameNumber& CurrentFrame);

	/** Sets the Time Posing color override on unselected cached ghosts in Time Posing color mode, and clears it otherwise. */
	void ApplyColorMode();

	/**
	 * Screen Space Expand: fills OutGhosts with the cached ghosts moved sideways on screen in the active level viewport.
	 * Returns false, leaving OutGhosts empty, when no ghost moves.
	 */
	bool ExpandGhostsInScreenSpace(TArray<UE::AnimationGhosting::FGhostInstanceDesc>& OutGhosts);

	/** Moves a control ghost's cached shape to a new control world transform without submitting it; false when the ghost has no shape. */
	bool SetGhostPreviewTransform(const FGhostKey& Ghost, const FTransform& NewControlWorld);
	void SubmitGhosts();
	void ClearGhosts();

	/** Adds key times (in ticks) on the item's channels within [RangeStart, RangeEnd] to OutTimes. */
	void GatherControlKeyTimes(const FGhostedControl& Item, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes) const;
	void GatherObjectKeyTimes(const FGhostedObject& Item, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes) const;
	/** Adds key times on the binding's (and its child bindings') tracks within [RangeStart, RangeEnd] to OutTimes; returns false if no track matched. */
	static bool GatherBindingKeyTimes(UMovieScene* MovieScene, const FGuid& BindingGuid, const FFrameNumber& RangeStart, const FFrameNumber& RangeEnd, TSet<FFrameNumber>& OutTimes,
		bool bControlRigTracksOnly = false);

	FGuid FindObjectItem(const FActorForWorldTransforms& InActor) const;
	FGuid FindSkeletalItem(const USkeletalMeshComponent* InComponent) const;

	/**
	 * Items the current sequencer selection resolves to, adding untracked ones when bAddMissing is set.
	 * bIncludeControlledSkeletals also resolves selected skeletal meshes whose rig has selected controls.
	 */
	TArray<FGuid> ResolveSelectionToItems(bool bAddMissing, bool bIncludeControlledSkeletals = false);

	/** Adds skeletal items for the selected bindings' skeletal mesh components, skipping ExcludedComponents. */
	void ResolveSkeletalSelection(ISequencer& Sequencer, const TSet<const UObject*>& ExcludedComponents, bool bAddMissing, TArray<FGuid>& OutItems);

	/** True if the actor is, or is an attach parent of, a tracked item's actor. */
	bool IsActorRelevant(const AActor* InActor) const;

	void BindControlRigDelegates(UControlRig* InControlRig);
	void UnbindAllDelegates();

	// Delegate handlers
	void OnMovieSceneDataChanged(EMovieSceneDataChangeType DataChangeType);
	void OnSequencerSelectionChanged(TArray<FGuid> ObjectGuids);
	void OnActivateSequence(FMovieSceneSequenceIDRef ActiveInstanceId);
	void OnControlSelected(UControlRig* InControlRig, FRigControlElement* InControlElement, bool bSelected);
	void OnObjectsReplaced(const TMap<UObject*, UObject*>& ReplacementMap);
	void OnActorMoved(AActor* InActor);
	void OnActorsMoved(TArray<AActor*>& InActors);
	void OnGhostOptionChanged(FName PropertyName);
	void OnPinSelection(TSharedPtr<const FSequencerGhostSettings> InSettings, bool bKeepPoses);
	void OnUnPinSelection();
	void OnDeletePinned(FGuid InGuid);
	void OnDeleteAllPinned();

	TWeakPtr<ISequencer> WeakSequencer;

	/** This tracker's client on the ghosting subsystem; registered for the tracker's lifetime. */
	FGuid ClientId;

	TMap<FGuid, FGhostedControl> GhostedControls;
	TMap<FGuid, FGhostedObject> GhostedObjects;
	TMap<FGuid, FGhostedSkeletal> GhostedSkeletals;

	/** Components posing control shapes, gathered at the last frame evaluation. */
	TMap<TWeakObjectPtr<USkeletalMeshComponent>, FGhostPoseSource> PoseSources;


	/** Evaluated results per ghost frame, reused while scrubbing until the sequence or tracked items change. */
	TMap<FFrameNumber, FGhostFrameData> FrameCache;
	TWeakObjectPtr<UMovieSceneSequence> FrameCacheSequence;
	FFrameNumber FrameCacheTicksPerDisplayFrame;
	/** Focused movie scene signature the cache was evaluated against. */
	FGuid FrameCacheSignature;

	/** Visibility of each control item at the last update, in GhostedControls order. */
	TArray<bool> LastControlVisibility;

	/** Hash of the focused sequence's mark frames at the last update, in the mark timing mode. */
	uint32 LastMarkedFramesHash = 0;

	/** The frame sets drawn at the last evaluation. */
	TArray<FGhostFrameSet> FrameSets;

	/** True while ghost frames are being evaluated; actor-moved events raised then are ignored. */
	bool bIsEvaluatingFrames = false;

	TArray<UE::AnimationGhosting::FGhostInstanceDesc> CachedGhosts;

	/** Screen Space Expand data of each cached ghost, in CachedGhosts order, and whether any of them moves. */
	TArray<FGhostExpand> CachedGhostExpands;
	bool bHasExpandedGhosts = false;

	/** World offsets Screen Space Expand last moved the ghosts by, and the hash of the viewport view they were made for. */
	TMap<FGhostKey, FVector> GhostExpandOffsets;
	uint32 LastExpandViewHash = 0;

	/** Ghosts selected in the viewport, and the items they belong to (kept tracked while selected). */
	TSet<FGhostKey> SelectedGhosts;
	TSet<FGuid> HeldItems;

	/** The control ghost under the cursor. */
	TOptional<FGhostKey> HoveredGhost;

	/** The frame and component of the skeletal ghost last hovered; implicit control ghosts are drawn there. */
	TOptional<FFrameNumber> HoveredSkeletalFrame;
	TWeakObjectPtr<USkeletalMeshComponent> HoveredSkeletalComponent;

	/** Reference poses of skeletal control shape meshes. */
	TMap<TWeakObjectPtr<USkeletalMesh>, TSharedRef<const TArray<FTransform>>> ShapeRefPoses;

	FFrameNumber LastEvaluatedFrame = TNumericLimits<int32>::Lowest();

	/** Time Posing window/colors last applied in Time Posing color mode; a change re-submits the cached ghosts. */
	uint32 LastTimePosingColorHash = 0;

	bool bFramesDirty = true;
	bool bItemsDirty = true;

	/** Set when the sequencer focused another sequence, until the ghost manager reads it. */
	bool bSequenceActivated = false;

	/** Set when the drawn ghosts or a control selection changed, until the ghost manager reads it. */
	bool bGhostsChanged = false;

	/** The sequence and sequence instance the sequencer had focused when this tracker was created. */
	TWeakObjectPtr<UMovieSceneSequence> ActivatedSequence;
	FMovieSceneSequenceID ActivatedSequenceId;

	FDelegateHandle OnMovieSceneDataChangedHandle;
	FDelegateHandle OnSelectionChangedHandle;
	FDelegateHandle OnActivateSequenceHandle;
	FDelegateHandle OnObjectsReplacedHandle;
	FDelegateHandle OnActorMovedHandle;
	FDelegateHandle OnActorsMovedHandle;
	FDelegateHandle OnGhostOptionChangedHandle;
	FDelegateHandle OnPinSelectionHandle;
	FDelegateHandle OnUnPinSelectionHandle;
	FDelegateHandle OnDeletePinnedHandle;
	FDelegateHandle OnDeleteAllPinnedHandle;
	TMap<TWeakObjectPtr<UControlRig>, FDelegateHandle> ControlSelectedHandles;
};

} // namespace SequencerAnimTools
} // namespace UE
