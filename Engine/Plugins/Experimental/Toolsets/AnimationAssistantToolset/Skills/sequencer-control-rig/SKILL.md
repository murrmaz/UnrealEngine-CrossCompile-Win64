---
name: sequencer-control-rig
description: "Use this skill for Control Rig in Sequencer: adding CR tracks, setting control values, space switching, masking, layering, tweening, snapping, anim-layer management, FBX I/O."
---

## Control Rig in Sequencer

Tool names below are Provider.Method; arguments are camelCase in JSON (read
the schema for exact parameter names). Every tool here is on
ControlRigSequencerEditorLibrary (Python: unreal.ControlRigSequencerLibrary,
snake_case arguments). Failures raise with the reason; read it before retrying.

### "Layer" - two meanings (disambiguate)

1. **Layered CR track**: a Control Rig track created with
   bIsLayeredControlRig=true. Additive over the underlying pose (peer skeletal
   anim track or another CR). Non-layered = absolute (overrides every
   channel back to defaults, masking anything underneath).
2. **Anim layer**: a sub-stack of keys across the sequence's Control Rig
   sections, managed by AddAnimLayerFromSelection / GetAnimLayers / etc.

### Finding a rig

Identify a rig with a reference, not a name substring:
MakeControlRigReference(assetOrClassPath) accepts an asset path
("/Game/Rigs/CR_Body" or "/Game/Rigs/CR_Body.CR_Body") or a class path
("/Script/ControlRig.FKControlRig" or "/Game/Rigs/CR_Body.CR_Body_C"), and
raises if the path is not a Control Rig. Pass the result as inRef.

FindControlRigTracks(levelSequence, inRef) returns the matching
{proxy (binding), controlRig, track} entries, empty when none match.
GetControlRigs(levelSequence) returns every rig in the sequence. Value, space
and tween tools take the controlRig; keying, mask and layered-mode tools take
the track or its section (MovieSceneTrackExtensions.GetSections).

### Adding a CR track

FindOrCreateControlRigTrackFromReference(world, levelSequence, inRef,
inBinding, bIsLayeredControlRig=false) returns the existing track for that
rig on the binding, or creates one and activates Animation Mode. world is
unused. bIsLayeredControlRig=true raises unless the rig has a Backwards Solve
event (FK Control Rig always qualifies).

ReplaceControlRigFromReference(inTrack, inRef) swaps a track's rig for a new
one made from a class or asset and returns it: keys on control names the new
rig also has are kept, a layered track stays layered, the track's settings and
rotation order overrides and the control selection carry over, and the new rig
can be read and keyed at once. ReplaceControlRig(inControlRigTrack,
newControlRig) puts an existing rig on the track; its layered state must match
the track's and it must not be on another track. Both are one undoable step.
RecreateControlRigWithNewSettings(inTrack, inSettingsToOverride) rebuilds the
rig with public variable overrides ({variableName: valueString}).

For a CR INSIDE a mixer layer use SequencerAnimMixerTools.add_control_rig_to_layer
instead (Animation Mixer plugin, where installed) - only the add call differs;
the tools below work on the resulting track.

Inspect: IsFKControlRig(inControlRig), IsLayeredControlRig(inControlRig),
GetFKControlRigApplyMode(inControlRig). GetFKControlRigActiveControls(controlRig)
and SetFKControlRigControlsActive(levelSequence, controlRig, controlNames, bActive)
read and set the controls an FK rig animates (Select Bones To Animate); inactive
controls are masked out of its sections. GetControlRigControls(controlRig) lists
every control as {controlName, controlType}; controlType picks the
GetLocalControlRig<Type>/SetLocalControlRig<Type> pair to use.

### Control values

One typed pair per control type:
GetLocalControlRig<Type>(levelSequence, controlRig, controlName, frame, timeUnit)
SetLocalControlRig<Type>(levelSequence, controlRig, controlName, frame, value,
timeUnit, bSetKey=true)
Types: Float, Bool, Int, Vector2D, Position, Rotator, Scale, EulerTransform,
TransformNoScale, Transform. Use the type the control has; FK Control Rig
controls are EulerTransform. frame is a frame number ({"value": N}) in display
rate unless timeUnit is TickResolution. The plural forms (GetLocalControlRigFloats,
SetLocalControlRigEulerTransforms, ...) take a frames array and key every value.
Batch reads/writes: GetControlValues, BatchGetControlTransforms,
BatchSetControlTransforms.

World space: Get/SetControlRigWorldTransform(s); the world transform includes
the bound skeletal mesh component's transform. The world reads (also
GetSkeletalMeshComponentWorldTransform(s)) evaluate the scene at its current
time again afterwards. For SetLocalControlRig* and
SetControlRigWorldTransform, bSetKey=false sets the value; it is keyed only when
Sequencer's auto-key is on.
Actor pose: GetActorWorldTransform(levelSequence, actor, frame); pass the actor
object (find it with the level's actor tools).
SetActorWorldTransform(levelSequence, actor, frame, worldTransform) and
SetActorWorldTransforms(levelSequence, actor, frames, worldTransforms) key an
actor's location, rotation and scale through its attach parent and active
constraints; they always key.

A set raises "is driven by the rig" and changes nothing when the rig overrides
the control on evaluation, e.g. an FK limb control while the limb is in IK; set
the control that drives it (the IK control, or the FK/IK switch) instead. The
check is skipped on layered rigs and constrained controls; the local setters
check only when the frame (the first frame for plural setters) is the current
time, since the rig is checked in its current pose.

### Keying

KeyControls(inSection, controlNames) keys at the current Sequencer time.
KeyControlsAtFrames(inSection, controlNames, atTimes, timeUnit) keys every
control at each time. Both key the values the section evaluates to, and raise
if a name is not on the section's rig.
DeleteControlRigControlKeys(levelSequence, controlRig, controlNames) removes every
key on the controls (each channel keeps its first key's value) and returns the
count. ResetControlRigControlsToDefault(levelSequence, controlRig, controlNames,
bSetKey=true) sets controls of any type to their initial values at the current time.

### Bake / load

BakeToControlRigFromReference(world, levelSequence, inRef, exportOptions,
bReduceKeys, tolerance, binding, bResetControls=true) converts the binding's
skeletal animation into CR keys, replacing existing CR tracks on the binding
and disabling its skeletal animation track. exportOptions is an
AnimSeqExportOption object (defaults work).
ExportAnimSequenceFromSequencer(animSequence, exportOption, binding, bCreateLink)
exports a binding to an existing AnimSequence; exportOption may be None for defaults.

LoadAnimSequenceIntoControlRigSectionWithRange(movieSceneSection, animSequence,
skelMeshComp, inStartFrame, bUseCustomAnimRange, animStartRange, animEndRange,
...) loads an AnimSequence into a CR section. Pass skelMeshComp null to resolve
it from the section's binding in the open Sequencer. inStartFrame counts frames
from the playback range start; a section with both a start and an end bound
ignores it and loads at the section start.

The editor's bake and load dialogs also offer Smart Reduce or Bake (a key every
N frames). To match them, bake or load with key reduction off, then call
SmartReduceSection(section, reduceParams) or BakeKeys(bakeInterval, section)
on the resulting section (FindControlRigTracks finds a baked track).

FindOrCreateControlRigTrack and BakeToControlRig (class argument) are
deprecated; use the FromReference versions.

### Layered mode and priority

SetControlRigLayeredMode(inTrack, bSetIsLayered) converts a track; it is
destructive (sections are cleared and recreated) and raises for layered without
a Backwards Solve. Get/SetControlRigPriorityOrder(inTrack, priorityOrder) -
higher number evaluates first (e.g. FK=100, CR_Body=99 means FK evaluates first).
BakeInvertedPose(levelSequence, controlRig) bakes the inversion of a layered
rig's input pose into its keys over the playback range (the track's Bake
Inverted Pose menu); it raises for an absolute or FK rig, as the menu is not
offered for those, and for a locked section.

### Masking

GetControlsMask(inSection, controlName); SetControlsMask(inSection,
controlNames, bVisible); ShowAllControls / HideAllControls(inSection).
Get/SetControlRigSectionTransformMask(inSection[, mask]) read and set the
section's Active Channels: {bTranslationX..Z, bRotationX..Z, bScaleX..Z,
bWeight}. KeyControlRigSectionZeroValue(inSection, frame,
bSelectedControlsOnly) keys controls to zero; KeyControlRigSectionWeight(
inSection, frame, weight) keys the Weight channel, enabling it if needed.

### Space switching

SetControlRigSpace(inSequence, inControlRig, inControlName, inSpaceKey, inTime)
adds a compensated space key. inSpaceKey is GetWorldSpaceReferenceKey(),
GetDefaultParentKey(), or a RigElementKey {type: Control or Bone, name}.
MoveControlRigSpace(..., inTime, inNewTime); DeleteControlRigSpace(..., inTime).
BakeControlRigSpace(inSequence, inControlRig, inControlNames, inSettings) bakes
existing space keys to inSettings.targetSpace; inSettings is
RigSpacePickerBakeSettings {targetSpace, settings: {startFrame, endFrame,
bReduceKeys, tolerance}}. GetControlRigSpaceKeys(levelSequence, controlRig,
controlName) returns [{frame, space}] with space as SetControlRigSpace takes it
(GetSpaceChannel returns the channel object for Python callers).
A space key keeps the control's world transform at its keyed frames and changes
its local values from the switch on; frames between keys interpolate in the new
space. It also keys the pose in the old space one tick before the switch. Move
takes that key along and re-expresses the keys it passes; Delete removes it and
puts the keys after it back in the previous space. Both keep world transforms.
The level editor's space picker list for a control (after its default parent and
world): GetControlRigAvailableSpaces(controlRig, controlName),
Add/RemoveControlRigAvailableSpace(controlRig, controlName, space),
SetControlRigAvailableSpacesOrder(controlRig, controlName, spaces).
Rotation order: GetControlRigRotationOrder(levelSequence, controlRig,
controlName) -> {bHasOverride, override, bHasAuthoredOrder, authoredOrder};
SetControlRigRotationOrderOverride(..., rotationOrder) and
ClearControlRigRotationOrderOverride re-bake the control's keys so rotations
stay the same (not on layered rigs).

### Constraints

AddConstraintBetween(world, type, childObject, childAttachment, parentObject,
parentAttachment, bMaintainOffset, creationTime) creates the constraint; each object
is a Control Rig with a control name (not Bool/Float/ScaleFloat/Integer controls), a
scene component with an optional socket, or an actor (its root component; pass
"None" for no socket). creationTime (EControlRigConstraintCreationTime) keys it
active at CURRENT_FRAME (default), at the sequence start (FROM_START), or leaves it
unkeyed so it is always active (INFINITE). At the current frame it compensates, so
the child keeps its world transform at its keyed frames while its local values
change; a LookAt constraint replaces the child's rotation, so only its world
location holds and its local values are left as they are. Find constraints with GetConstraintsForObject(world, object,
attachment). AddConstraint/GetConstraintsForHandle take transformable handles
(ConstraintsScriptingLibrary.CreateTransformableHandle) for Python callers.
GetConstraintKeys(constraint, section), MoveConstraintKey(constraint, section,
time, newTime) and DeleteConstraintKey(constraint, section, time) take the child's
section, or None to use it; Move/Delete compensate like space keys (a LookAt
constraint keys no compensation and leaves its child's keys). Also
SetConstraintActiveKey, Compensate/CompensateAll, BakeConstraint(world,
constraint, frames) (empty frames bakes the constraint's active ranges), and
RemoveConstraint(world, constraint, bCompensate) to delete it.
GetConstraintEvaluationOrder(world) lists the world's constraints in evaluation
order (the Constraints panel's order); MoveConstraintToIndex(world, constraint,
index) moves one, as dragging it in the panel does. The new order is not saved
with the level and cannot be undone. As in the panel, moving a constraint before
one it depends on overrides that dependency; a move the evaluation order cannot
follow moves the constraint back and raises.

### Tween / blend / snap

TweenControlRig(levelSequence, controlRig, tweenValue) on the selected
controls at the current time: -1.0 = prev key, 0.0 = midpoint, 1.0 = next key.
BlendValuesOnSelected(levelSequence, blendOperation, blendValue) runs any
tween mode on the selected controls at the current time or on Curve Editor
selected keys: Tween, BlendToNeighbor, PushPull, BlendRelative, BlendToEase,
SmoothRough, ScaleFromNeighborLeft, ScaleFromNeighborRight, EasyEase,
BlendToTrajectory, TimeOffset, BlendToNoise, BlendToWave, BlendToBuffer,
BlendToMirror. TimeOffset, BlendToNoise and BlendToWave need keys selected in
the Curve Editor; BlendToBuffer needs buffered curves and blends the selected
keys, or every drawn curve when none are selected. Every mode raises "Nothing
was blended" when the selection has no keys it can change, including buffered
curves that match none of the selected curves by name or count.
SnapControlRig(levelSequence, startFrame, endFrame, childrenToSnap,
parentToSnap, snapSettings): each selection is ControlRigSnapperSelection
{controlRigs: [{controlRig, controlNames}], actors: [{actor, component,
socketName}]}; snapSettings is a ControlRigSnapSettings object (keepOffset,
snapPosition, snapRotation, snapScale, bakingKeySettings). With the default
bakingKeySettings KeysOnly only frames keyed on the children or parent in the
range are snapped, and it raises when there are none; AllFrames snaps every frame.

### Transform about a pivot

TransformControlsAboutPivot(levelSequence, controlRig, controlNames, frames,
delta, pivotObject, pivotTransform) keys the controls at each frame so they
move, rotate or scale by delta about a pivot: new world = world * pivot^-1 *
delta * pivot. pivotObject is a ControlRigSnapperSelection naming one actor or
one control, sampled every frame (so the pivot can be animated), and
pivotTransform is an offset in its space; with an empty pivotObject,
pivotTransform is the pivot in world space. Constraints and spaces are
compensated, and it is one undo step.

### Anim layers

Operate on the sequence open in Sequencer. GetAnimLayers(bAddIfDoesNotExist)
- pass false for a read-only query (empty when there are none).
AddAnimLayerFromSelection() adds the Base layer first if needed and returns the
new index. DeleteAnimLayer(index) (not the Base layer, 0), DuplicateAnimLayer,
ExtractAnimLayer, ReorderAnimLayers(oldIndex, newIndex),
MergeAnimLayersWithSettings(indices, mergeAnimLayerSettings),
GetAnimLayerIndex, CreateAnimLayersFromSelectedTracks.
SetAnimLayerKey(index) and SetAnimLayerPassthroughKey(index) key a layer at the
current time (its selected items, or all when none are selected); a passthrough
key makes the layer contribute nothing there. AdjustmentBlendAnimLayer(index)
adjustment blends a layer (not the Base layer) into the Base layer.
With nothing selected, AddAnimLayerFromSelection adds an empty layer; deleting
the last layer above Base also removes the Base layer.
Per-layer state is GetAnimLayerProperties(index) / SetAnimLayerProperties(index,
properties): name, bActive (mute), bLock, weight, type (Base for layer 0, else
Additive or Override) and bKeyed (the layer new keys go to; set it on another
layer to move it). Set applies only the changed fields, in one undo step.
AddSelectedToAnimLayer(index) / RemoveSelectedFromAnimLayer(index) change a
layer's controls (a layer left empty is deleted); SelectAnimLayerObjects(index)
selects them; SelectAnimLayerWeightChannel(index) selects its weight channels.
AddAnimLayerFromControlsAndObjects(controls, objects) and
AddControlsAndObjectsToAnimLayer(index, controls, objects) do the same without
the selection: controls is a list of ControlRigAnimLayerControls (control_rig,
control_names), objects a list of bindings; Base (0) can't be added to.
GetAnimLayerSections(index) returns the sections that make up a layer.
MergeAnimLayersWithSettings keeps the evaluated result (including override
weights); AdjustmentBlendAnimLayer keeps the base's holds and moves the layer's
change onto the frames where the base moves.
CollapseControlRigAnimLayers(inSequence, inTrack, bKeyReduce, tolerance) bakes
every section and layer on one CR track into one section.

### Selection / mirror / zero

ClearSelection, FrameSelection, SelectMirroredControls,
AddMirroredControlsToSelection, MirrorSelectedControls, MirrorUnselectedControls
(uses the rig's Mirror Table), ZeroTransforms(bSelectionOnly, bIncludeChannels)
and InvertInputPose act on the current time.
SelectControlRigControls(controlRig, controlNames, bSelect, bClearSelection)
selects or deselects controls (raises on unknown names, selecting nothing);
GetSelectedControlRigControls(controlRig) reads the selection;
SelectAllControlRigControls(bAlreadySelected=false) selects every control on
every rig in Animation Mode; with bAlreadySelected=true only on the rigs that
already have a selected control (as the Select All Controls command does), and
it raises when none has one.

### Poses

Animation Mode's pose clipboard: SaveControlRigPoseToClipboard(bWholePose)
(selected controls, or with bWholePose the whole rig of the selected controls or
of the selected bound actor), HasControlRigPoseInClipboard,
PasteControlRigPoseFromClipboard(bMirror), SelectControlRigPoseClipboardControls
(bMirror). With keys selected (Curve Editor, else Sequencer) a save stores one
pose per selected key frame, and its paste keys them from the current time.
Saving also fills the world pose clipboard (every control on the rig, in world
space): HasControlRigWorldPoseInClipboard, PasteControlRigWorldPoseFromClipboard
(bRelative) puts the selected controls back at their saved world transforms
even after the actor moved; with bRelative they keep their saved offset from the
last selected control, which is not pasted. Pose assets: CreateControlRigPoseAsset(controlRig, packagePath,
assetName, bUseAllControls), UpdateControlRigPoseAsset, PasteControlRigPoseAsset
(poseAsset, controlRig, bKey, bMirror, bAdditive) onto the selected controls,
BlendControlRigPoseAsset(..., blendValue 0-1, ...), SelectControlRigPoseAssetControls,
GetControlRigPoseAssetControls, RenameControlRigPoseAssetControl.

### Selection sets

Sets are stored on the focused level sequence and named by id (a GUID).
GetSelectionSetInfos() -> [{id, properties {name, color, row}, members,
bMultiAsset}] sorted by row. CreateSelectionSetFromSelection() (Sequencer
selection), CreateMirroredSelectionSet(id), Add/RemoveSelectionTo/FromSelectionSet
(id), SetSelectionSetProperties(id, properties) (changed fields, one undo step),
DeleteSelectionSet(id), DeleteAllSelectionSets(). SelectSelectionSet(id, bMirror,
bAdd, bToggle, bSelect) and KeySelectionSet(id) act on the active actors:
GetSelectionSetActors(), SetSelectionSetActorActive(actor, bActive),
SetSelectionSetsUseViewportSelection(b). SetSelectionSetVisibility(id,
Show/Hide/Isolate/ShowAll, bMirror) and ShowAllSelectionSetActorControls(actor)
act on viewport-selected actors (not undoable). ExportSelectionSetsToJson() /
ImportSelectionSetsFromJson(json) -> new ids.

### Control visibility and Animation Mode tools

Get/SetControlRigControlsVisible(controlRig, [bVisible], moduleName="") shows
or hides a rig's control shapes, or a modular rig module's.
SetAnimationModeToolOpen(tool, bOpen) / IsAnimationModeToolOpen(tool) for
PoseLibrary, AnimLayers, SelectionSets, Tween, Constraints, Snapper,
MotionTrails, Details, Outliner.

### Anim overrides

Control setting overrides on a rig instance (needs ControlRig.Overrides=1):
GetControlRigOverrides(controlRig) -> [{controlName, propertyPath, value}];
SetControlRigOverride(controlRig, controlName, propertyPath, value="") (empty
captures the current value); RemoveControlRigOverride(...). Paths:
TopologyControlSettings->DisplayName, TopologyControlSettings->bShapeVisible,
ShapeName, ShapeColor, ShapeTransform (or DisplayName, Shape->Color, ...).
Values use text export format, e.g. "(R=1.0,G=0.0,B=0.0,A=1.0)".

### Linked anim sequences

ExportAnimSequenceFromSequencer(..., bCreateLink=True) creates a link.
GetLinkedAnimSequences(binding) -> link items (pathToAnimSequence, bAutoBake,
export settings); SetLinkedAnimSequenceSettings(binding, animSequence, settings)
(bAutoBake adds/removes the auto-bake track); UnlinkAnimSequence(binding,
animSequence); DeleteLinkedAnimSequence(binding) unlinks all;
RebakeLinkedAnimSequences(binding) re-exports with each link's settings
(does not save the Anim Sequences).
AddAutoBakeWithAnimSequences(bindings, animSequences) links existing Anim Sequences
(one per binding, compatible skeleton, not linked elsewhere) for auto baking
without dialogs; invalid input raises before anything changes, and a link that
still fails to be created raises after the other bindings are linked. The bake runs when the linked track is toggled to; DeleteLinkedAnimTrack(binding)
removes the link and its track.
CreateLinkedAnimSequence(binding, packagePath, assetName) creates, bakes and links
a new Anim Sequence for a skeletal mesh binding; empty arguments use the UI's
folder and "<Mesh>_Sequence" name. An existing asset at the path, or a binding
that already has a link, raises.
GetOrCreateLinkedAnimTrack(binding) and AddAutoBake(bindings) create a missing
link the same way, without the UI's asset dialog; a failure raises and removes
any track and Anim Sequence they added.
BakePoseAsset(binding, frame, packagePath, assetName) bakes the binding's pose at
a frame into a new Pose Asset with one pose (the binding's Bake Pose Asset menu;
empty arguments use the skeleton's folder and "<Skeleton>_PoseAsset" name).

### FBX

ExportFBXFromControlRigSection(sequence, section, exportFBXControlRigSettings):
settings is a MovieSceneUserExportFBXControlRigSettings object with
exportFileName (and optional bASCII).
ImportFBXToControlRigTrack(world, inSequence, inTrack, inSection,
selectedControlRigNames, importFBXControlRigSettings, importFilename): settings
is a MovieSceneUserImportFBXControlRigSettings object; selectedControlRigNames
is used when bImportOntoSelectedControls is true.
Restricted editors (e.g. UEFN) don't offer ExportFBXFromControlRigSection or
its async variant, since export writes an arbitrary disk path; import stays
available.

### Async variants

Long-running operations have an ...Async variant with the same parameters:
BakeToControlRigFromReferenceAsync, LoadAnimSequenceIntoControlRigSectionWithRangeAsync,
BakeControlRigSpaceAsync, BakeConstraintsWithSettingsAsync, BakeInvertedPoseAsync,
CollapseControlRigAnimLayersWithSettingsAsync, MergeAnimLayersWithSettingsAsync,
SnapControlRigAsync, ExportAnimSequenceFromSequencerAsync,
ImportFBXToControlRigTrackAsync, ExportFBXFromControlRigSectionAsync,
SetActorWorldTransformsAsync, TransformControlsAboutPivotAsync,
RebakeLinkedAnimSequencesAsync (completes with the number of Anim Sequences
re-baked), and the multi-frame readers GetActorWorldTransformsAsync,
GetSkeletalMeshComponentWorldTransformsAsync, GetControlRigWorldTransformsAsync,
GetControlValuesAsync, BatchGetControlTransformsAsync.
They run the operation after the next editor world tick, so edits made just
before the call are evaluated first. Edits complete after one more tick; readers
complete with their value. Failures complete the result with the error instead
of raising. Canceling before the work starts skips it; canceling after an edit
has run fails the result but leaves the edit applied. In Python, await the
returned result.

### Solve directions (why bake/load have the shape they do)

A CR has up to four solve graphs:
- Forward Solve: controls -> bones. Normal authoring.
- Backwards Solve: bones -> controls. Used by LoadAnimSequenceIntoControlRigSectionWithRange
  and BakeToControlRigFromReference; the bake raises without it.
- Construction: runs once on rig init (offsets, initial transforms).
- Interaction Solve: in-viewport manipulation feedback.

FK Control Rig ships with Backwards Solve. Custom rigs need it
implemented for mocap/AnimSequence import to work.

### Animation Mode editor settings

GetAnimationModeSettings() returns {transformGizmoSize, bDisplayHierarchy,
bDisplayNulls, bHideControlShapes, bOnlySelectRigControls,
bLocalTransformsInEachLocalSpace, bDisplaySockets, bShowAllProxyControls,
bShowControlsAsOverlay, bDisplayAxesOnSelection, axisScale, axisThickness,
bCoordSystemPerWidgetMode, bMirrorControlsOnKeys, bMirrorControlsAtCurrentTime,
bMirrorControlsCopyTangents, bMirrorControlsFlipTangents, bShowConstraints,
bShowInactiveConstraints, bAutoKeyOnRelease, tweenNoiseAmplitude,
tweenNoiseFrequency, tweenWaveAmplitude, tweenWavePeriodSeconds,
tweenWavePhaseOffset}. SetAnimationModeSettings(settings) writes
every field, so read, edit the fields you want, and pass the whole struct back.
transformGizmoSize is editor-wide (-10 to 150; out of range raises); tween
fields must be finite. The tween fields drive BlendToNoise and BlendToWave.
Editor preferences only - never sequence data.

### GOTCHAS

1. Identify rigs with MakeControlRigReference; there is no substring matching.
2. Layered requests raise on rigs without Backwards Solve.
3. GetLocal* raise unless levelSequence is the sequence focused in Sequencer;
   setters raise when bSetKey=true without focus. World-transform setters and
   space tools always need focus. Open with
   LevelSequenceEditorBlueprintLibrary.OpenLevelSequence.
4. Space keys come from SetControlRigSpace; move/delete/bake need existing ones.
5. Selection, mirror, zero, tween and blend need Animation Mode active (creating
   a CR track activates it).
6. ZeroTransforms is current-time only; clear key ranges with
   MovieSceneSectionExtensions.RemoveChannelKeyAtFrame.
7. After setting values or time, await
   LevelSequenceEditorSubsystem.WaitForEvaluationAsync before reading a pose.
8. Restricted editors (e.g. UEFN) refuse some assets: adding, baking or
   replacing with a rig, or linking an AnimSequence, raises (changing
   nothing) when the sequence may not reference that asset or an asset it
   writes is read-only; CreateControlRigPoseAsset and SetControlRigOverride
   raise when the target folder is not writable.
