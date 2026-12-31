# SequencerAnimUSD - Design

Status: revision 7 written, untested (curves through the shared USDCurves plugin, section timecodes, tests renamed to `Plugins.SequencerAnimUSD`); revision 6 done and tested (a relative anchor control, as the marking menu's relative paste); revision 5 done and tested (Additive merge and the merge weight); revision 4 done and tested (control name map, Replace, source range and Fit, mirrored control frames in the baked fallback); phases 1 to 6 done, the phase 7 dialogs written. CL 60298056 (workspace MZ_Dev-FN-44, stream //Fortnite/Dev-FN-44), moved from CL 60114333 (MZ_FN).

SequencerAnimUSD exports and imports the animation of one or more Level Sequence characters to and from OpenUSD (`.usda` text, `.usdc` binary).
A character is one binding (an actor, possessable or spawnable) plus its component bindings. One file can hold several characters, for example a skeletal mesh actor with a Control Rig and a prop actor whose Transform track is constrained to the character's hand. v1 covers:

- Control Rig tracks:
  - exact keys and tangents, including Auto / SmartAuto keys
  - section properties and section masks
  - space-switch channels, constraint channels, section time warps
  - per-control rotation orders
  - rig identity and version checks (renamed or missing controls)
- 3D Transform tracks, including their constraint channels.
- 3D Attach tracks.
- Anim layers (Base / Additive / Override) and the global (sequence) time warp.
- A public baked track that any USD tool can play: actor and component transforms, skeleton joints and curves, and every Control Rig control.

Names avoid "ControlRig" because the plugin is expected to grow to cameras, lights and syncing with the USD stage / Sequencer work.

### Changes in revision 7 (moving onto USDCurves, 2026-12-03)

Revision 7 is section 7 of `Engine/Plugins/Runtime/USDCurves/Docs/USDCurves_Design.md`, with the 2026-12-03 changes of that design.

| Change | Sections |
|---|---|
| Channel curves go through the USDCurves plugin: `USDAnimCurveAdapter` converts channels (ticks, tangents per tick) to and from its curves (seconds, tangents per second), and `USDAnimSplines` is gone. The shape rules come from `Sequencer.LinearCubicInterpolation` and `ControlRig.AvoidOverlappingWeightedTangents`, with Linear extrapolation from the edge key and None interpolation held | 5.2 |
| Channel custom data uses the plugin's `curve:` keys (`curve:version`, `curve:name`, `curve:seconds`, the tangent, weight and extrapolation keys); no reader for the old `sequencerAnim:` channel keys. Baked skeletal curves keep `sequencerAnim:name` | 5.1, 5.2, 5.3 |
| The plugin's time header goes into the layer next to ours: `customLayerData["curve"]` with the tick resolution, the display rate and second 0 at tick 0 | 3.1 |
| The enum path of an Integer control moves from the control prim's `sequencerAnim:enum` to `curve:enum` on its byte channels; the schema files are regenerated | 4, 5.1 |
| A section's `TimecodeSource` is exported and imported on the curves of its section | 5.6, 6, 7 |
| The validator checks curve attributes with the USDCurves validator, and warns when the time header is missing | 10.2 |
| Tests are named `Plugins.SequencerAnimUSD.*`, as engine plugins' tests are | 11, 15 |

### Changes in revision 6 (review feedback of 2026-11-18, item 8)

| Review item | Change | Sections |
|---|---|---|
| Control-level relative paste (ours did the actor root only) | A relative anchor control per Control Rig track (`RelativeAnchor`, or each rig's last selected control with `bRelativeToSelectedControl`), working as the marking menu's Paste Selected World Pose Relative does: the rig's imported pose moves by one transform, turn included, that puts the anchor's file pose at its first imported frame on its pose at the import frame. Controls whose parent moves with them keep the file's keys; the top-most ones are rewritten, or keyed from baked data | 7.5, 7.6, 7.7, 7.8, 8, 14 |

### Changes in revision 5 (review feedback of 2026-11-19)

| Review item | Change | Sections |
|---|---|---|
| Merge modes: Insert, Replace and Additive | `Merge` gains Additive, which adds the file's change from its first imported frame to the target's keys over the range and moves nothing | 7.5, 7.6, 7.7, 7.8, 8 |
| A weight for Replace and Additive | `MergeWeight` (default 1): Replace is `Current + (Incoming - Current) * Weight`, Additive `Current + Incoming * Weight`, per channel. Insert has no weight, and Replace at weight 1 is revision 4's Replace | 7.5, 7.6, 7.7, 7.8, 8, 14 |

### Changes in revision 4 (review feedback of 2026-11-18, first part)

| Review item | Change | Sections |
|---|---|---|
| Ad-hoc control mapping | `ControlNameMap`: file control -> target control, before name matching and renames, also for space and constraint controls; status Mapped. The session's map lives in a transient object, edited in the import dialog and not saved with the settings; JSON map files save and load it | 7.4, 7.8, 8, 9 |
| Merge modes beyond Insert | `Merge`: Insert (default, unchanged) or Replace, which writes the file's channels over the range and moves nothing | 7.5, 7.6, 7.7, 8 |
| Source sub-range, target range | a source range of the file's frames; Fit scales it so its last frame lands on a given frame; the import frame and the fit end can come from Sequencer's selection range | 7.5, 8 |
| Rotation orders and negative-scale control frames in the baked fallback (question) | rotation orders: no change, the baked keys come out in the target control's order; mirrored frames: each baked transform is split with the scale signs of the target control's frame, so the keys get positive scale and the control's own rotation | 7.7 |
| Additive and blend weight, pose mode, mirror, per-control relative, read-once API | to design later | 7.9 |

### Changes in revision 3 (review of 2026-11-06)

| Review item | Change | Sections |
|---|---|---|
| Create like the UI and the libraries | creation rule plus a table naming the engine path for every new item (constraints, spaces, attach, sections, tracks, layers, rotation orders, time warps); side effects of each path are undone right after | 7.6, 13 |
| Rotation order fallback | the condition is now "the rotation orders don't match"; the file's order is applied first when allowed | 4, 7.6, 7.7 |
| Anim layers by binding | same binding in the file's source sequence -> the existing layers, with missing objects added; different binding or another sequence (a duplicate included) -> new `<binding name> <layer name>` layers, originals untouched; decided per file layer; Base always shared | 7.6 |
| Layer API | revision 2's `AddSectionsToAnimLayer` is replaced by explicit-item versions of the panel's Add Layer and Add Selected (same code path) | 13 |

### Changes in revision 2 (review of 2026-11-05)

| Review item | Change | Sections |
|---|---|---|
| Older USD in other tools | decided: accept; files need OpenUSD 25.05+ | 14 |
| Unsupported time warp types | decided: export type and variant only, report on import | 14 |
| Anim layer API | use `UControlRigSequencerEditorLibrary`, plus new library functions (the work moved to MZ_Dev-FN-44 so they can be added; revised in revision 3) | 13 |
| Several characters per file | one root prim with one child per character and shared sequence data | 3.2, 3.6, 6.1, 7.2, 9 |
| Anim layer export scope | only layers that hold an exported section; one set for all characters; every layer property | 3.5, 4, 6.1 |
| `bExportAnimLayers` | false drops the layer data only; every section is always exported | 8 |
| Channels per control type | explicit table | 5.1 |
| Section active flags | every section exports `Section->IsActive()` and `Track->IsRowEvalDisabled(Row)` | 4, 7.6 |
| Constraint, space and attach data | full property set, plus a shared target reference (binding + component / socket, or rig + control) | 4, 7.6 |
| Import target | Selected (default) or Match | 7.2, 8 |
| `bCreateMissingData` | creates missing tracks, Control Rigs, sections and component bindings | 7.3, 8 |
| Key merge | Insert only; existing keys move in the target sections | 7.5 |
| Frame offset | replaced by At Current Frame / At Specified Frame | 7.5, 8 |
| Baked keys | Smart Reduce or Bake Interval, as in Load Animation | 7.7, 8 |
| Control Rig versions | export the rig asset, variant and a controls hash; import resolves renamed controls the way the Control Rig section does on load | 4, 7.4 |

---

## 1. Goals and non-goals

Goals
- Round trip with no loss: export, then import onto cleared bindings, reproduces keys, tangents, tangent modes, weights, masks, section flags, spaces, constraints, attachments, time warps and layers.
- Several characters per file, keeping the references between them (constraints, attachments).
- Files open in other USD tools: the skeleton, curves, controls and transforms play from standard USD prims.
- One file format with a verifiable schema, in the engine and outside it (codeless USD schemas plus validators in C++ and Python).
- Fast:
  - one sequence evaluation per baked frame, for all characters together
  - parallel data conversion
  - Sdf-level authoring
  - parallel reads

Non-goals (v1)
- USD layer stacking or composition for anim layers. There is no sound way to import composed opinions back into Sequencer, so layers are plain data.
- Importing animation that other tools created without our source data. The schema allows it, but it is a later import mode (see 7.9).
- Mesh geometry. Skeletal characters export the Skeleton and SkelAnimation only.
- Creating bindings on import for characters that aren't in the target sequence. Unpaired characters are reported.
- Bindings in sub-sequences. References to them are recorded, but import only resolves bindings of the target sequence itself.

---

## 2. Architecture

### 2.1 Plugin

```
Engine/Plugins/Animation/SequencerAnimUSD/
  SequencerAnimUSD.uplugin                  EnabledByDefault true while testing (turn OFF before submit)
  Docs/SequencerAnimUSD_Design.md           this document
  Resources/UsdResources/Plugins/
    plugInfo.json                           { "Includes": [ "*/resources/" ] }
    sequencerAnim/resources/
      plugInfo.json                         Types (schemaKind singleApplyAPI, identifiers, apiSchemaCanOnlyApplyTo), Type "resource"
      generatedSchema.usda                  generated offline by usdGenSchema (see 10.3)
      sequencerAnim/schema.usda             source, GLOBAL: libraryName "sequencerAnim", libraryPrefix "SequencerAnim", skipCodeGeneration true
  Source/SequencerAnimUSDCodec/             RTTI on: every file that includes pxr
    SequencerAnimUSDCodec.Build.cs
    Public/   USDAnimTypes.h (model), USDAnimSchema (names), USDAnimWriter / USDAnimReader, USDAnimValidator,
              USDAnimChannelUtils, USDAnimRigUtils, Tests/USDAnimModelTestUtils.h
    Private/  USDAnimCurveAdapter, Tests/ (Codec, Splines)
  Source/SequencerAnimUSDEditor/            RTTI off: UObjects, Slate, Sequencer
    SequencerAnimUSDEditor.Build.cs
    Public/   USDAnimOptions.h, SequencerAnimUSDLibrary.h
    Private/  Export, Import, Evaluator, PublicBaker, Menus, Dialogs, Tests/
  Content/Python/sequencer_anim_usd/        validator + CLI + tests (pxr)
```

- `.uplugin` plugin dependencies: `ControlRig`, `USDCore`, `LevelSequenceEditor`, `PythonScriptPlugin`, `SequencerScripting`. They, and the Build.cs module dependencies below, are added phase by phase with the code that uses them (phase 1 needs only `USDCore`, `Projects` and `UnrealUSDWrapper`).
- Modules `SequencerAnimUSDCodec` and `SequencerAnimUSDEditor`: Type Editor, `PlatformAllowList` Win64 / Mac / Linux. These are the platforms that ship the USD SDK. The codec is listed first.
- Two modules, because pxr needs RTTI and the engine is built without it. On clang (Mac, Linux), a class in an RTTI module that derives from an engine type (a UObject, a Slate widget, an automation test) needs its base's typeinfo, which doesn't exist, so the link fails. The codec holds every file that includes pxr, behind pxr-free headers, and no such class. The editor module has RTTI off and reaches USD only through the codec and the `UE::FUsd*` wrappers, as USDStage does.
- The codec's C++ tests (`Codec.*`, `Splines.*`) include pxr, so they build on Windows only (`WITH_SEQUENCERANIMUSDCODEC_TESTS`), as the USDCurves tests do. The export test reads its baked transform back through the reader, so it runs on every platform.
- `SequencerAnimUSDCodec.Build.cs`: `bUseRTTI = true`; `bIgnoreUnresolvedSymbols` on Linux, as `USDUtilities` and USDCurves (pxr's CPython symbols resolve at load time); public dependencies `Core`, `CoreUObject`, `Engine`, `AnimationCore`, `ControlRig`, `MovieScene`, `UnrealUSDWrapper` (the model and wrapper-typed headers); private `Constraints`, `USDCurves`, `USDUtilities`; ends with `UnrealUSDWrapper.CheckAndSetupUsdSdk(Target, this)`.
- `SequencerAnimUSDEditor.Build.cs` follows `USDExporter.Build.cs`:
  - private dependencies: `UnrealUSDWrapper`, `USDUtilities`, `USDClasses`, `ControlRigEditor`, `RigVM`, `MovieSceneTracks`, `MovieSceneTools`, `Sequencer`, `SequencerScripting`, `LevelSequence`, `LevelSequenceEditor`, `Constraints`, `Slate`, `SlateCore`, `InputCore`, `PropertyEditor`, `UnrealEd`, `DesktopPlatform`, `Projects`
  - public dependencies, for the options and library headers: `Core`, `CoreUObject`, `Engine`, `AnimationCore`, `ControlRig`, `MovieScene`, `SequencerAnimUSDCodec`, `CurveEditor` (the import options hold `FSmartReduceParams`)
  - RTTI off
  - ends with `UnrealUSDWrapper.CheckAndSetupUsdSdk(Target, this)`
  - IntelTBB and Python come in through UnrealUSDWrapper, as does linking `usd_ts` and `usd_usdValidation`.
- pxr code rules:
  - Guard all pxr code with `#if USE_USD_SDK`.
  - Include pxr headers between `USDIncludesStart.h` and `USDIncludesEnd.h`.
  - Hold pxr objects across scopes with `TUsdStore`.
  - Put an `FScopedUsdAllocs` inside every ParallelFor task. The allocator stack is per thread.
- `StartupModule` registers our schema folder with `UnrealUSDWrapper::RegisterPlugins(<plugin>/Resources/UsdResources/Plugins)`, the way DynamicWind does (`DynamicWindUSDImport.cpp:736-744`). It also registers the binding menu extender.

### 2.2 Data flow

```
Export:  Sequencer --(gather characters + one eval/frame bake)--> FUSDAnim model --(parallel build, serial Sdf author)--> .usda / .usdc
Import:  .usda / .usdc --(open + parallel read)--> FUSDAnim model --(pair characters, match, two-pass apply, baked fallback)--> Sequencer
Preview: same as Import with nothing applied; fills the match report
```

The in-memory model (`FUSDAnim*` USTRUCTs, BlueprintType) separates Sequencer access from USD authoring. It also serves preview, summary and scripting.

### 2.3 What carries over from CL 58470722 (shelved)

| CL 58470722 (ControlRigEditor/AnimFile) | SequencerAnimUSD | Change |
|---|---|---|
| `UEAnimTypes.h` (FUEAnim* model) | `USDAnimTypes.h` (FUSDAnim*) | rename. New: several characters, attach sections, section/global time warp, transform-section constraints, full constraint and target data, rig identity, baked controls (world xform / value for every control), skeletal curves. Removed: CRC/hash, binary-only fields |
| `UEAnimOptions.h` | `USDAnimOptions.h` | rename; options reworked (8): import target, Insert, import time, baked key reduction, bCreateMissingData |
| `UEAnimChannelUtils.*` | `USDAnimChannelUtils.*` | unchanged role (engine channel <-> model) plus time-warp channels and the Insert key shift |
| `UEAnimEvaluator.*` | `USDAnimEvaluator.*` | unchanged |
| `UEAnimExporter.*` | `USDAnimExporter.*` | gather runs per character; masked controls are no longer written into section data; the bake loop drives the USD bakers for all characters |
| `UEAnimImporter.*` | `USDAnimImporter.*` | same matching and two-pass apply, now per paired character; mask from present controls; rig versions; Insert; attach; time warps; fallback reads baked prims |
| `UEAnimSequencerMenus.*` | `USDAnimSequencerMenus.*` | hooks into the Sequencer binding-menu extender instead of the Control Rig track editor |
| library functions on UControlRigSequencerEditorLibrary | `USequencerAnimUSDLibrary` | new class in this plugin; anim layers go through UControlRigSequencerEditorLibrary (13) |
| UEAnimTextIO / BinaryIO / FileIO / Validator / FormatPrivate, JSON schema, ueanim Python codecs | dropped | replaced by `USDAnimWriter` / `USDAnimReader`, codeless schemas, USD validators |

---

## 3. File format

### 3.1 Encodings and stage metadata

- **Encoding:** chosen by extension. `.usda` is text; `.usdc` (and `.usd`) is binary crate.
- **Characters:** a file holds one or more characters under a single root prim (3.2, 3.6).

| Layer metadata | Value |
|---|---|
| `upAxis` | `"Z"` |
| `metersPerUnit` | `0.01` |
| `timeCodesPerSecond` | the sequence **tick resolution**, so knot times are Sequencer ticks |
| `framesPerSecond` | the sequence **display rate** |
| `startTimeCode` / `endTimeCode` | the export range in ticks |
| `defaultPrim` | the root prim |
| `customLayerData["sequencerAnim"]` | header dictionary (below) |
| `customLayerData["curve"]` | the USDCurves time header: `tickResolution` and `displayRate` as "Numerator/Denominator", and `timeCodeAtSecondZero` 0 (USDCurves design, 5.4) |

Header dictionary (`customLayerData.sequencerAnim`):

| Key | Type | Notes |
|---|---|---|
| `formatVersion` | string | `"1.0"`; readers reject a newer major |
| `engineVersion`, `engineChangelist` | string, int | |
| `tool` | string | |
| `dateCreated`, `dateModified` | string | ISO-8601 UTC |
| `user`, `machine` | string | |
| `sequencePath`, `sequenceGuid` | string | GUID is the package persistent GUID |
| `characters` | string[] | character prim names, in file order |
| `displayRate`, `tickResolution` | int2 | numerator, denominator |
| `playbackRange`, `exportRange` | int2 | ticks; end is exclusive / inclusive as recorded in Sequencer |
| `bakeStartFrame`, `bakeFrameStep`, `bakeFrameCount` | int | display-rate frames; baked frames cover `[start, end]` inclusive |

### 3.2 Prim layout

Example: `Hero` (skeletal mesh with a Control Rig) and `Sword` (a prop whose Transform track is constrained to Hero's `hand_r_ctrl`).

```
/Shot010                            Xform    + SequencerAnimSequenceAPI       root, defaultPrim, kind assembly
  Hero                              Xform    + SequencerAnimCharacterAPI      kind component; baked actor root transform (world)
    Mesh                            SkelRoot + SequencerAnimComponentAPI      baked component transform (relative to parent)
      Skel                          Skeleton                                  joints, restTransforms, bindTransforms; skel:animationSource -> Anim
      Anim                          SkelAnimation                             joints T/R/S, blendShapes/blendShapeWeights, sequencerAnim:curves:*
      Controls                      Scope    + SequencerAnimBakedControlsAPI  one per Control Rig track, every control
        Pelvis                      Xform    + SequencerAnimBakedControlAPI   world-space xform (!resetXformStack!)
        hand_r_ctrl                 Xform    + SequencerAnimBakedControlAPI
        IK_Switch                   Scope    + SequencerAnimBakedControlAPI   sequencerAnim:value (bool, held samples)
    Sequencer                       Scope                                     Unreal-only source data
      Mesh                          Scope                                     per component binding
        ControlRig_CR_Hero          Scope    + SequencerAnimTrackAPI          kind ControlRig, rig identity
          Section0                  Scope    + SequencerAnimSectionAPI
            TimeWarp                Scope    + SequencerAnimTimeWarpAPI       only when the section has a warp
            Controls
              Pelvis                Scope    + SequencerAnimControlAPI        channels as attributes (5.1)
                SpaceSwitch         Scope    + SequencerAnimSpaceSwitchAPI    only when the control has a space channel
            Constraints
              LookAtConstraint_1    Scope    + SequencerAnimConstraintAPI     child is a control of this rig
          Section1                  Scope    + SequencerAnimSectionAPI        rel layer -> /Shot010/Sequencer/AnimLayers/Polish
      Hero                          Scope                                     actor-root binding
        Transform                   Scope    + SequencerAnimTrackAPI          kind Transform
          Section0                  Scope    + SequencerAnimSectionAPI        9 double channels + weight
        Attach                      Scope    + SequencerAnimTrackAPI          kind Attach
          Section0                  Scope    + SequencerAnimSectionAPI + SequencerAnimAttachSectionAPI
  Sword                             Xform    + SequencerAnimCharacterAPI      kind component; baked actor root transform (world)
    Sequencer                       Scope
      Sword                         Scope                                     actor-root binding
        Transform                   Scope    + SequencerAnimTrackAPI          kind Transform
          Section0                  Scope    + SequencerAnimSectionAPI
            Constraints
              ParentConstraint_1    Scope    + SequencerAnimConstraintAPI     parent -> /Shot010/Hero/Sequencer/Mesh/ControlRig_CR_Hero, control hand_r_ctrl
  Sequencer                         Scope                                     sequence-level Unreal data, shared by every character
    AnimLayers
      Base                          Scope    + SequencerAnimLayerAPI
      Polish                        Scope    + SequencerAnimLayerAPI
    TimeWarp                        Scope    + SequencerAnimTimeWarpAPI       global (sequence) time warp, if any
```

- **Root prim:** the sequence name through `UsdUtils::SanitizeUsdIdentifier`, with `kind = assembly`. Referencing the file brings in every character and the shared data.
- **Character prims:** the actor label, sanitized, with `kind = component`. `Sequencer` is reserved under the root; a character with that name gets a suffix.
- **Prim names** in general go through `UsdUtils::SanitizeUsdIdentifier`. The original names are stored in `name` attributes, and import matches on those, never on prim names. Duplicate sanitized names get `_1`, `_2`, ... suffixes.
- **Public part:** the root, character, component, `Skel`, `Anim` and `Controls` prims use standard USD types. Other tools display them without our plugin.
- **Unreal-only part:** the `Sequencer` prims are plain `Scope` prims with our API schemas. Tools without our schema plugin keep the applied schema names and ignore the data.
- **Component kinds:**
  - Skeletal mesh components use `SkelRoot`.
  - Scene components use `Xform`.
  - A component binding with no baked data uses `Xform`, holding only `SequencerAnimComponentAPI`.
  - The actor root has no prim of its own: the character prim also carries `SequencerAnimComponentAPI` (kind `ActorRoot`) when the actor binding has tracks.
- **Sequencer component scopes** are named like the component's prim, and the actor root's scope like the character prim. Component prim names never equal the character's, so the names pair up one to one, and the scope order is the component order.
- **Skeletal meshes without a component prim:** a Control Rig track on the actor binding (the usual setup for a Skeletal Mesh Actor) drives a skeletal mesh that has no component binding, so no SkelRoot. Export adds a public-only `SkelRoot` under the character prim, named after the skeletal mesh component and holding its `Skel` and `Anim`, with the component's transform relative to the actor root. It has no `SequencerAnimComponentAPI` and no `Sequencer` scope, so import doesn't treat it as a component.

### 3.3 Public baked data

All public transforms are converted to the stage frame with `UsdUtils::ConvertTransformToUsdSpace(StageInfo, T)`. With Z-up and cm this is a pure sign flip, so it is lossless. Import uses `ConvertTransformToUESpace`. The root prim has no transform op, so character transforms stay in world space.

| Prim | Data |
|---|---|
| Character `Xform` | `xformOp:transform`: actor root world transform, one sample per baked frame |
| Component `Xform` / `SkelRoot` | `xformOp:transform`: the component's world transform relative to the actor root's, which is what the prim hierarchy composes (component prims are children of the character prim, whatever the component's attach parent). Read by our own baker: Epic's `CreateComponentPropertyBaker(..., "Transform")` writes a transform relative to the component's attach parent in the level, which matches Epic's attach-ordered prim layout but not ours (for a Skeletal Mesh Actor, whose root component is the mesh, it would put the world transform on the component prim too and double it) |
| `Skel` (Skeleton) | `UnrealToUsd::ConvertSkeleton(RefSkeleton, Skeleton)`: joints, rest, bind; `skel:animationSource` set with `UsdUtils::BindAnimationSource(Skel, Anim)`. Also the source for future retargeting on import |
| `Anim` (SkelAnimation) | Epic's `CreateSkeletalAnimationBaker`: joints, translations / rotations / scales and blendShapeWeights (morph targets) per frame. We add `float sequencerAnim:curves:<Curve>` timeSamples for **every evaluated curve** (`USkeletalMeshComponent::GetAnimationCurves()`, morph curves from `GetMorphTargetCurves()`), so non-morph curves (material, attribute) survive too. Original curve names are kept in attribute customData. Curves aren't in the model: import doesn't use them in v1 |
| `Controls/<Control>` | one prim per control of the rig, **including masked controls**, written once per rig (not per section). Visual cues (no value) and transform-type animation channels (no transform of their own) are left out. Transform-type controls (Position, Rotator, Scale, Transform, TransformNoScale, EulerTransform) are `Xform` prims with `xformOpOrder = ["!resetXformStack!", "xformOp:transform"]` and a world-space matrix per frame (control global in the rig x bound component world). Other control types are `Scope` prims with a `sequencerAnim:value` attribute of the matching type (float / bool / int / float2). Held samples for bool and int |

Transforms and curves that don't change over the baked frames are written as a default value, without samples. Baked controls always have one sample per baked frame, which is what import reads; a baked control another tool wrote as a default reads as constant.

The baked controls are also the import fallback data (7.7), so there is no separate "baked" array in the file.

### 3.4 Unreal source data (under `<Character>/Sequencer`)

- **Per component binding:** one `Scope` named after the component, containing one prim per track:
  - `ControlRig_<RigName>`
  - `Transform`
  - `Attach`
- **Per track:** `Section0..N` prims in track order. **Every section is exported**, whatever its layer, row, active or mute state. The row comes from an attribute, not from the order.
- **Control Rig sections** write only the controls the section actually has: unmasked controls with channels. On import, controls missing from a section are masked off.
- **Constraint channels** live on the first section of the child's track, which is where Sequencer keeps them: a control child on its rig track's first section, a component child on the child actor's Transform track's first section. The prim shape is the same on both.
- **Space channels** live only on the first section of a Control Rig track, and only for Position, Rotator, Scale, Transform, TransformNoScale and EulerTransform controls that aren't animation channels.
- **Time warps** live on the section (`TimeWarp` child) and globally (`<Root>/Sequencer/TimeWarp`).

### 3.5 Sequence data (`<Root>/Sequencer`)

- `AnimLayers/<Layer>`:
  - Only layers that contain at least one exported section are written. A sequence whose layers hold none of the exported sections writes no `AnimLayers` at all.
  - One set for every character in the file.
  - `index` keeps the layer's stack position in the source sequence, so indices can have gaps when a layer is left out.
  - Sections point at their layer with `rel sequencerAnim:layer`.
- `TimeWarp`: the sequence-level warp (UMovieSceneTimeWarpTrack). It applies to every character in the file. Import can replace or ignore it.

### 3.6 Characters

- **Export input:** one or more bindings. Each one resolves to its character root (walk possessable parents, stopping at spawnables), and duplicates are removed. A selected component binding exports its whole character. File order follows the input order.
- **One bake:** all characters are baked in the same evaluation loop (6.2).
- **References between characters** (constraint parents, attach parents) are target references (4): a `rel` to the prim in this file plus binding GUID, actor label, component / socket or rig / control strings. Import resolves them to whichever binding that character was paired with, or to an existing binding when the target wasn't exported.
- **Constraint parents aren't pulled in.** Exporting `Sword` alone records its parent as Hero's binding and control, so import finds Hero in the target sequence.

---

## 4. Schemas

All are codeless single-apply API schemas in library `sequencerAnim`. Their properties live in the `sequencerAnim:` namespace. Tokens list their allowed values. Integers are ticks unless noted.

**SequencerAnimSequenceAPI** (Xform, the root prim): `sequencerAnim:sequencePath`, `sequencerAnim:sequenceName` (uniform string).

**SequencerAnimCharacterAPI** (Xform)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:binding:guid` | uniform string | |
| `sequencerAnim:binding:name` | uniform string | Sequencer display name |
| `sequencerAnim:binding:spawnable` | uniform bool | legacy spawnable or spawning custom binding |
| `sequencerAnim:binding:tags` | uniform string[] | |
| `sequencerAnim:actor:label`, `:actor:name`, `:actor:class` | uniform string | |

**SequencerAnimComponentAPI** (Xform, SkelRoot)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:binding:guid` | uniform string | equals the character's for the actor root |
| `sequencerAnim:name`, `:class` | uniform string | |
| `sequencerAnim:kind` | uniform token | `ActorRoot`, `SceneComponent`, `SkeletalMesh` |
| `sequencerAnim:skeletalMesh`, `:skeleton` | uniform string | asset paths |

**SequencerAnimBakedControlsAPI** (Scope)

| Property | Type | Notes |
|---|---|---|
| `rel sequencerAnim:track` | | the source rig track prim, which holds the rig identity |
| `sequencerAnim:componentTransform` | matrix4d | world transform of the component the rig is bound to, per baked frame, or a default when it doesn't change. A control's rig-space transform is its baked world transform times the inverse of this one, which is what the import fallback (7.7) keys. Added in phase 4: for a rig on the actor binding, no other prim records the bound component's transform |

**SequencerAnimBakedControlAPI** (Xform, Scope)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:name` | uniform string | |
| `sequencerAnim:controlType` | uniform token | `Bool Float ScaleFloat Integer Vector2D Position Scale Rotator Transform TransformNoScale EulerTransform` |
| `sequencerAnim:bakeReasons` | uniform token[] | `User RotationOrder Space Constraint` (why the fallback may be needed) |
| `sequencerAnim:value` | float / bool / int / float2 | value controls only; timeSamples. Not declared in the schema, since its type follows the control type |

**SequencerAnimTrackAPI** (Scope)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:kind` | uniform token | `ControlRig`, `Transform`, `Attach` |
| `sequencerAnim:displayName` | uniform string | |
| `sequencerAnim:evalDisabled` | uniform bool | track mute, saved state only (`IsEvalDisabled(false)`; local mute / solo isn't saved by Sequencer) |
| `sequencerAnim:priorityOrder` | uniform int | ControlRig only |
| rig identity | | ControlRig only (below) |

Rig identity (Control Rig tracks)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:controlRig:asset` | uniform string | `UControlRig::GetAssetReference().ToSoftObjectPath()`: a generated class (`/Game/Rigs/CR_Hero.CR_Hero_C`), a native class (`/Script/ControlRig.FKControlRig`) or a runtime rig asset. Import loads it with `FControlRigAssetSoftReference` |
| `sequencerAnim:controlRig:class` | uniform string | rig class path |
| `sequencerAnim:controlRig:variantGuid` | uniform string | `FRigVMVariant::Guid` from `GetVariant()`, shared by every variant of the rig |
| `sequencerAnim:controlRig:variantTags` | uniform string[] | variant tag names |
| `sequencerAnim:controlRig:layered` | uniform bool | |
| `sequencerAnim:controlRig:modular`, `:native` | uniform bool | |
| `sequencerAnim:controlRig:trackIndex` | uniform int | position among the binding's rig tracks with the same asset |
| `sequencerAnim:controlRig:controlCount` | uniform int | |
| `sequencerAnim:controlRig:controlsHash` | uniform string | xxHash64 (hex) of the `Name|ControlType` lines of every control, sorted case-sensitively; equal hashes mean the controls match |

**SequencerAnimSectionAPI** (Scope). Every exported section has all of these (Control Rig, Transform and Attach).

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:rowIndex` | uniform int | |
| `sequencerAnim:rowDisplayName` | uniform string | track row name on nameable tracks; layered rows carry the layer name |
| `sequencerAnim:active` | uniform bool | `Section->IsActive()` |
| `sequencerAnim:rowEvalDisabled` | uniform bool | `Track->IsRowEvalDisabled(Row, false)`: the saved row mute, which anim layers use for layer mute |
| `sequencerAnim:locked` | uniform bool | |
| `sequencerAnim:blendType` | uniform token | `Absolute Additive Relative AdditiveFromBase Override` |
| `sequencerAnim:completionMode` | uniform token | `KeepState RestoreState ProjectDefault` |
| `sequencerAnim:range:start`, `:range:end` | uniform int | present only when bounded; end is exclusive |
| `sequencerAnim:preRoll`, `:postRoll` | uniform int | ticks |
| `sequencerAnim:easeIn`, `:easeOut` | uniform int | ticks |
| `sequencerAnim:easeIn:manual`, `:easeOut:manual` | uniform bool | the duration was set by hand rather than from overlapping sections |
| `sequencerAnim:easeIn:function`, `:easeOut:function` | uniform string | a built-in easing type name, or the class path of a custom easing function |
| `sequencerAnim:transformMask` | uniform int | EMovieSceneTransformChannel bits |
| `sequencerAnim:quaternionInterpolation` | uniform bool | Transform sections |
| `sequencerAnim:weight` | float | spline; the section's Weight channel |
| `rel sequencerAnim:layer` | | target in `<Root>/Sequencer/AnimLayers`; only when layers are exported |
| channels | | Transform sections: see 5.1 |

**SequencerAnimTimeWarpAPI** (Scope)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:type` | uniform token | `FixedPlayRate`, `PlayRateCurve`, `TimeWarpCurve`, `Unsupported` (FixedTime, FrameRate, Loop, Clamp, LoopFloat, ClampFloat, ScalingAnchors, MusicTime are recorded with their variant name in `sequencerAnim:variant` and imported as unsupported) |
| `sequencerAnim:variant` | uniform string | EMovieSceneTimeWarpType or getter class name |
| `sequencerAnim:fixedPlayRate` | uniform double | |
| `sequencerAnim:curve` | double | spline; play rate (PlayRateCurve) or warped time in ticks (TimeWarpCurve) |
| `sequencerAnim:playRate:anchorMode` | uniform token | `SectionRelative SequencePlaybackStart Manual` |
| `sequencerAnim:playRate:startFrame` | uniform int | |
| `sequencerAnim:muted` | uniform bool | |

**SequencerAnimControlAPI** (Scope)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:name` | uniform string | |
| `sequencerAnim:controlType` | uniform token | as above |
| `sequencerAnim:animationType` | uniform token | `AnimationControl AnimationChannel ProxyControl VisualCue` |
| `sequencerAnim:parent` | uniform string | |
| `sequencerAnim:rotationOrder` | uniform token | the effective order: `XYZ XZY YXZ YZX ZXY ZYX`, or `Default` for the plain FRotator order |
| `sequencerAnim:rotationOrder:override` | uniform token | only when the track overrides the order |
| `sequencerAnim:rotationOrder:authored` | uniform token | only when the rig asset authors an order |
| channels | | dynamic attributes, see 5.1 |

The rotation order fields mirror `FControlRigRotationOrder` (`UControlRigSequencerEditorLibrary::GetControlRigRotationOrder`). The effective order is the override, else the authored order, else `Default`.

**SequencerAnimSpaceSwitchAPI** (Scope, child of a control prim)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:space` | string | held timeSamples, one per key. Values: `Parent`, `World`, or `<ElementType>/<ElementName>` (ERigElementType names, for example `Bone/root`, `Null/hips_space`, `Control/World_Ctrl`). The element is in the same rig. The attribute default is the channel default, when set |
| `sequencerAnim:space:hasDefault` | uniform bool | |

A space key carries no offset. When a space switch is keyed, Sequencer compensates the control's own keys, and those keys are exported exactly.

**SequencerAnimTargetAPI** (multiple-apply, Scope): the target reference shared by constraints and attach sections. Its instance names are `child` and `parent`, so `<side>` below is the instance name. A constraint prim has `apiSchemas = ["SequencerAnimConstraintAPI", "SequencerAnimTargetAPI:child", "SequencerAnimTargetAPI:parent"]`; an attach section has `SequencerAnimTargetAPI:parent`.

| Property | Type | Notes |
|---|---|---|
| `rel sequencerAnim:<side>` | | the character, component or rig-track prim in this file, when the target was exported |
| `sequencerAnim:<side>:kind` | uniform token | `Component` or `Control` |
| `sequencerAnim:<side>:bindingGuid` | uniform string | the binding that resolves the target: the actor binding, or the component binding for a non-root component (what `CreateBindingIDForHandle` makes); for a control, the binding its rig track is on |
| `sequencerAnim:<side>:bindingSpace` | uniform token | `Local` (this sequence), `External`, `Fixed`, from the FMovieSceneObjectBindingID; v1 import resolves `Local` only |
| `sequencerAnim:<side>:actorLabel` | uniform string | |
| `sequencerAnim:<side>:component`, `:socket` | uniform string | Component targets |
| `sequencerAnim:<side>:controlRig` | uniform string | Control targets: rig asset path, as in `controlRig:asset` |
| `sequencerAnim:<side>:controlRigTrackIndex` | uniform int | Control targets |
| `sequencerAnim:<side>:control` | uniform string | Control targets: control name |

**SequencerAnimConstraintAPI** (Scope, under the owning section's `Constraints`)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:name` | uniform string | the constraint object name, for example `ParentConstraint_1`. Sequencer uses it as the channel name and lookup key |
| `sequencerAnim:class` | uniform string | |
| `sequencerAnim:type` | uniform token | `Translation Rotation Scale Parent LookAt` |
| `sequencerAnim:order` | uniform int | index in the section's constraint array |
| `sequencerAnim:evaluationOrder` | uniform int | index in the world's constraint order at export (`FConstraintsManagerController::GetAllConstraints(true)`). The engine doesn't save this order, so import creates constraints in it |
| `sequencerAnim:maintainOffset`, `:dynamicOffset` | uniform bool | Sequencer sets dynamicOffset when a constraint is keyed |
| `sequencerAnim:weight` | uniform float | LookAt ignores it |
| `sequencerAnim:offset:translation` | uniform double3 | Translation (a world-space delta, as stored) and Parent |
| `sequencerAnim:offset:rotation` | uniform quatd | Rotation and Parent |
| `sequencerAnim:offset:scale` | uniform double3 | Scale and Parent |
| `sequencerAnim:axisFilter` | uniform bool[] | X Y Z; Translation, Rotation and Scale |
| `sequencerAnim:filter:translation`, `:filter:rotation`, `:filter:scale` | uniform bool[] | X Y Z each; Parent |
| `sequencerAnim:scaling` | uniform bool | Parent |
| `sequencerAnim:lookAtAxis` | uniform double3 | LookAt |
| `sequencerAnim:active` | bool | held timeSamples of the active channel; the attribute default is the channel default, when set |
| `sequencerAnim:active:hasDefault` | uniform bool | a default with no keys is an "infinite" constraint |
| `sequencerAnim:active:preInfinity`, `:active:postInfinity` | uniform token | only when not Constant |
| child and parent | | target references (above); the child must match the owning section |

- Offsets are stored in Unreal space exactly as the constraint holds them. The Parent offset is a full FTransform split into translation, rotation and scale, so nothing is lost to a matrix.
- Not exported:
  - `ConstraintID`: not saved by the engine; a new one is made on load.
  - `Active`: overwritten from the active channel on every evaluation.
  - `bValid`, `bUseCurrentOffset`: runtime / creation only.

**SequencerAnimAttachSectionAPI** (Scope, together with SectionAPI)

| Property | Type | Notes |
|---|---|---|
| parent | | target reference with `<side>` = `parent` and kind `Component`. The binding must be an actor binding (the attach system ignores component bindings); `parent:component` and `parent:socket` are looked up on that actor |
| `sequencerAnim:attach:locationRule`, `:rotationRule`, `:scaleRule` | uniform token | `KeepRelative KeepWorld SnapToTarget` |
| `sequencerAnim:detach:locationRule`, `:rotationRule`, `:scaleRule` | uniform token | `KeepRelative KeepWorld` |

The child is the section's own binding. `bFullRevertOnDetach` and `ReAttachOnDetach` are transient in Sequencer, so they aren't exported.

**SequencerAnimLayerAPI** (Scope)

| Property | Type | Notes |
|---|---|---|
| `sequencerAnim:name` | uniform string | |
| `sequencerAnim:index` | uniform int | stack position in the source sequence; 0 is Base |
| `sequencerAnim:type` | uniform token | `Base Additive Override` |
| `sequencerAnim:active` | uniform bool | false when the layer is muted |
| `sequencerAnim:locked` | uniform bool | |
| `sequencerAnim:weight` | uniform double | the layer weight at export; the sections' `weight` splines carry the animated weight |
| `sequencerAnim:keyed` | uniform bool | the layer that new keys go to |

Notes
- These tables are `Resources/UsdResources/Plugins/sequencerAnim/resources/sequencerAnim/schema.usda`. `generatedSchema.usda` and the `plugInfo.json` Types are generated from it (10.3).
- Each class sets `customData.className` to its identifier without the `SequencerAnim` prefix, so the generated type names equal the identifiers.
- Identifiers carry the `SequencerAnim` prefix so they never collide with Epic's `unreal` schemas, such as `ControlRigAPI`.
- Dynamic channel attributes can't be declared in a schema; the validators check them (10.2).

---

## 5. Channels and splines

### 5.1 Attribute names and channel sets

- Control channels live on the section's control prim as `sequencerAnim:ch:<Part>`. `<Part>` is the Sequencer channel name after the control name, with `.` replaced by `:`.
- The original Sequencer channel name (for example `Pelvis.Location.X`) is kept in the attribute's `customData["curve:name"]`, and import matches on it.

Control Rig controls (one control prim per present control):

| Control type | Channels (`sequencerAnim:ch:...`) | Count | USD type | Storage |
|---|---|---|---|---|
| Float, ScaleFloat | `Value` | 1 | float | spline |
| Bool | `Value` | 1 | bool | held |
| Integer | `Value` | 1 | int | held |
| Integer with an enum | `Value` | 1 | uchar | held; the enum path is the channel's `curve:enum` |
| Vector2D | `X`, `Y` | 2 | float | spline |
| Position | `Location:X`, `Location:Y`, `Location:Z` | 3 | float | spline |
| Rotator | `Rotation:Roll`, `Rotation:Pitch`, `Rotation:Yaw` | 3 | float | spline |
| Scale | `Scale:X`, `Scale:Y`, `Scale:Z` | 3 | float | spline |
| TransformNoScale | `Location:{X,Y,Z}`, `Rotation:{X,Y,Z}` | 6 | float | spline |
| Transform, EulerTransform | `Location:{X,Y,Z}`, `Rotation:{X,Y,Z}`, `Scale:{X,Y,Z}` | 9 | float | spline |

Sections and other per-section channels:

| Owner | Attribute | Count | USD type | Storage |
|---|---|---|---|---|
| Control Rig section | `sequencerAnim:weight` | 1 | float | spline |
| Transform section | `sequencerAnim:ch:Location:{X,Y,Z}`, `Rotation:{X,Y,Z}` (Roll, Pitch, Yaw), `Scale:{X,Y,Z}` | 9 | double | spline |
| Transform section | `sequencerAnim:weight` | 1 | float | spline |
| each constraint | `Constraints/<Name>.sequencerAnim:active` | 1 | bool | held |
| transform-type control with a space channel | `SpaceSwitch.sequencerAnim:space` | 1 | string | held |
| section with a time warp | `TimeWarp.sequencerAnim:curve` | 1 | double | spline |

- Float channels use `float` attributes, so the spline is float32, exactly like Sequencer. Double channels use `double`.
- Rotation channels hold Euler degrees in the control's effective rotation order (ControlAPI `rotationOrder`), as in Sequencer, so they only import as-is onto a control with the same order (7.6).

### 5.2 Curve channels to TsSpline

Curve channels go through the USDCurves plugin; the mapping, the exact round trips and the USD 26.03 workarounds are sections 5.2 to 5.8 of `Engine/Plugins/Runtime/USDCurves/Docs/USDCurves_Design.md`. SequencerAnimUSD adds:

- `USDAnimCurveAdapter` converts a channel's tick times to seconds, and its tangents per tick to tangents per second (times the tick resolution); weights are handle lengths in (seconds, value) in both. Reading converts back, with each key's whole tick.
- The time mapping is timeCodesPerSecond = tick resolution and second 0 at tick 0, so knot times stay Sequencer ticks and slopes stay its tangents per tick, as before revision 7.
- The shape rules are Sequencer's: `bLinearToCubicIsCurve` from `Sequencer.LinearCubicInterpolation`, `bAvoidOverlappingWeightedTangents` from `ControlRig.AvoidOverlappingWeightedTangents`, and `bLinearExtrapolationFromEdgeKey` and `bNoneInterpolationIsHeld` on.
- The splines are built in parallel and authored at the Sdf level, as before. Of the keys a channel has at one tick only the last is written, and the export warns how many were left out.
- Handle widths are computed in double seconds, where Sequencer and revision 6 use the float tick interval, so beside a weighted side an unweighted handle's width can differ in about the eighth digit for other tools. Round trips into Unreal stay exact.
- Double channels are Double curves, whose weights are compared as doubles. Sequencer's weights are floats, so most weighted sides of a double channel also store `curve:arriveWeight` / `curve:leaveWeight`. Evaluation doesn't change.

### 5.3 Discrete channels (held timeSamples)
- Bool, Integer, Byte, space and constraint-active channels write one timeSample per key; USD holds non-floating types between samples.
- The channel default becomes the attribute default. Schema attributes with a fallback record whether one is set in a `hasDefault` attribute; control channels have no fallback, so an authored default is the record.
- They go through USDCurves' discrete curves: a byte channel is an Enum curve with its control's enum path in `curve:enum`, written only when the control has an enum.
- Pre / post infinity that isn't Constant goes in `customData["curve:preInfinity"]` / `["curve:postInfinity"]`, or in the `active:preInfinity` / `active:postInfinity` tokens for constraints, whose curves leave them out.
- Every channel attribute keeps its Sequencer channel name in `customData["curve:name"]`, and each prim's `propertyOrder` keeps the channels in Sequencer order.

### 5.4 Time warp curves
- `FMovieSceneTimeWarpChannel` derives from `FMovieSceneDoubleChannel`, so it uses the same spline mapping.
- Play-rate curves are never weighted (Sequencer can't integrate weighted segments).
- On import the curve getter is created with `InitializeDefaults(Section)`, the keys are written with `Set()`, and `bUpToDate = false` is set on play-rate curves.
- Control Rig sections apply only Custom warps (curve getters), evaluated at absolute sequence time. Fixed play rate and other types are exported, but on a Control Rig section they have no effect and are reported.

### 5.5 Keeping tangents exact on import
- Keys are written with `Channel.Set(Times, Values)` (no `AutoSetTangents`), so the exported slopes are used as-is.
- The Insert shift (7.5) moves key times in the channel data, which keeps tangents and modes.
- Auto, SmartAuto and Linear keys are recomputed by Sequencer the next time the channel is edited, moved, dilated or trimmed. For data that came from Unreal the recompute gives the same values, provided the `Sequencer.AutoTangentNew` setting matches.

### 5.6 Section timecodes (revision 7)
- Export takes a section's `TimecodeSource` when the section has a start frame and the timecode isn't the default `FTimecode()`, as Sequencer's own timecode commands do.
- The section's channels, its controls' channels, its weight and its time warp curve carry it in the USDCurves timecode keys (USDCurves design, 5.5): the timecode, the display rate, and the section start as the time it labels.
- Import sets `TimecodeSource` on the sections it creates, from the first of those curves that has one; sections that exist keep theirs. The file's timecode counts frames at its display rate and Sequencer reads a section's at the sequence's, so a sequence at another display rate gets it converted, labeling the same time.

---

## 6. Export

### 6.1 Gather (game thread)

1. **Characters:** each input binding resolves to its character root (3.6). Bound objects come from `FSequenceEvaluator`. The open Sequencer is used if it is focused on the sequence; otherwise a transient player plus `FAllSpawnableRestoreState`. The transient player is created with `FinishCompletionStateOverride = ForceRestoreState`, and when the evaluator is done `RestoreState()` puts back what the bake animated in the level. `Stop()` alone wouldn't: it restores only a player that is playing or paused, and this one is only evaluated. The restore comes after `FAllSpawnableRestoreState` ends, so the transaction it undoes doesn't take the restore with it. It is evaluated once at the playback start so spawnables exist, as a jump so no events fire. `SetPlaybackPosition` takes positions at the player's display rate and has no unit option, so the start, in ticks like every other time here, is converted only for that call. A character without Control Rig, Transform or Attach tracks is left out with a warning.
2. **Components:** per character, the root binding plus possessables parented to it, keeping those with Control Rig, Transform or Attach tracks.
3. **Tracks and sections:** every section of those tracks.
   - All sections: active (`IsActive`), row mute (`IsRowEvalDisabled(Row, false)`), locked, row display name, blend type, completion mode, range, rolls, easing, mask and the weight channel. The row display name is written only when the row has a name of its own, not the track name `GetTrackRowDisplayName` falls back to.
   - Control Rig sections: controls in `ControlChannelMap` order that are unmasked (`GetControlNameMask`), with their channels sliced through `FControlRigSequencerHelpers::GetFloatChannels` and the bool, byte and integer equivalents.
   - Control Rig tracks: rig identity from `GetControlRig()->GetAssetReference()` (asset path, rig class, `GetVariant()`, modular / native) and the controls hash over every control. Per-control rotation orders come from the track (`GetControlRotationOrderOverride`, `GetControlRotationOrderAssetDefault`), the same values `GetControlRigRotationOrder` reports, so export doesn't need Sequencer.
   - Transform sections: the 9 double channels from the channel proxy.
   - Constraints, from the constraint channels of the first section:
     - array order, and the world evaluation order from `GetAllConstraints(true)`, matched by constraint name (the section holds a copy of the constraint); a constraint that isn't in the world gets an order after all the others
     - the properties, filters and offsets for the type; LookAt `Axis` is read through its FProperty because it's protected
     - child and parent target references built from the handles: `ConstraintBindingID` resolved to a binding GUID and binding space, component name and socket, or rig track and control name
     - the active channel's keys, default, has-default flag and extrapolation
   - Space channels from the first section only, the one `AddSpaceChannel` adds them to: keys, default and has-default flag. A later section that has space channels gets a warning.
   - Attach sections: `ConstraintBindingID` as the parent target reference, socket, component and the six rules.
   - Time warp: `GetTimeWarp()` (Control Rig section `PlayRate`), resolving the Custom getter class.
4. **Anim layers** (when `bExportAnimLayers` is on and Sequencer is open on the sequence, that is, the library's current Sequencer is the one editing it):
   - `UControlRigSequencerEditorLibrary::GetAnimLayers(false)`, then for each index `GetAnimLayerProperties(Index)` and `GetAnimLayerSections(Index)` (new, 13).
   - A layer is written only if at least one of its sections is exported, and each exported section records its layer. The Base layer's sections are the first sections of the layered tracks.
   - Without an open Sequencer, layers are skipped, with a warning when the sequence has anim layer data (a `UAnimLayers` asset user data, found by class name). The sections still carry rows, blend types, row names and flags.
5. **Global time warp:** from `UMovieSceneTimeWarpTrack` (`bIsActiveTimeWarp`).
6. **Keys:** channel keys are copied into the model in a ParallelFor. It only reads channel arrays and touches no UObjects.

### 6.2 Bake (one evaluation per frame, all characters)

```
create the sources once the prims are written (6.3), for every character:
  character + components : our transform reader (character: actor root world; component: relative to the actor root)
  skeletal components    : Skel (ConvertSkeleton) and Anim defined, then UnrealToUsd::CreateSkeletalAnimationBaker(SkelPrim, AnimPrim, SkelMeshComp, Baker)
  curves                 : our reader per skeletal component
  controls               : our reader per rig
for each frame f in [start, end] (step):
  Evaluator.EvaluateAtTick(t_f)                 // EvaluateSynchronousBlocking + EvaluateAllConstraints
  each rig: Evaluate_AnyThread (or EvaluateSkeletalMeshComponent if additive); read every baked control
  timeCode = ticks
  every skeletal baker(timeCode), which refreshes the skeletal mesh; read curves and transforms
```

- A control's world transform is the control global (`GetGlobalTransformByIndex`) times the bound component's `GetComponentTransform()`. Value controls read `GetControlValue`.
- Control, transform and curve samples are buffered per frame, then authored in one pass (6.3) instead of being written one at a time. Epic's skeletal baker authors its own samples as it goes.
- The bake shows a cancelable progress dialog; canceling fails the export without writing the file.

### 6.3 Writing
- **Stage:** the export writes into an in-memory stage from `UnrealUSDWrapper::NewStage()`; the bakers (6.2) author into the same stage. Stage metadata goes in the way the USD Level Sequence exporter sets it: `UsdUtils::SetUsdStageUpAxis` / `SetUsdStageMetersPerUnit`, then the stage's time code and frame rate setters.
- **Order:** Epic's skeletal baker needs its prims to exist, and the writer creates prims with `SdfPrimSpec::New`, which fails on a prim that already exists. So export runs:
  1. `WriteToStage` with `bWriteBakedSamples` off: every prim and source channel, and the baked control attributes without samples; it returns where it put each character, component and baked control (`FStageLayout`)
  2. the public sources: `Skel` / `Anim` prims, Epic's skeletal bakers, transform and curve readers (and the extra `SkelRoot` of 3.2)
  3. the bake loop (6.2)
  4. `WriteBakedSamples` for the controls, then the buffered transforms and curves
  5. `SaveStage`
- **Author serially:** prims and properties go in with the Sdf API inside one `SdfChangeBlock`, one `SetSpline` / `SetInfo(TimeSamples)` call per attribute. USD layer writes must stay on one thread.
- **Relationships:** targets go in through `SdfRelationshipSpec::GetTargetPathList()` (`ClearEditsAndMakeExplicit`, then `Add`), as `UsdRelationship::SetTargets` authors them. `targetPaths` is a read-only field, so `SetInfo` refuses it with a coding error.
- **Build in parallel:** the `TsSpline`s and the baked control sample maps are built in a ParallelFor, with an `FScopedUsdAllocs` in each task, then set serially. This is pure data with no stage access.
- **Save:** `UE::FSdfLayer::Export` to the chosen path; the extension picks the format. Export never touches a layer of that name that is already open in the editor.
- **USD diagnostics:** the user-facing export and import (phases 3 and 4) run inside an `FScopedUsdMessageLog`, as Epic's USD importers do, so errors the USD SDK reports reach the Message Log.

---

## 7. Import

### 7.1 Read
- Check that USD knows the sequencerAnim schemas (risk 2).
- Open the file the way the Interchange USD translator does: `UnrealUSDWrapper::OpenStage(Path, LoadAll, bUseStageCache = false, bForceReloadLayersFromDisk = true)`, so the import reads what is on disk. Reading only the header uses `SdfLayer::OpenAsAnonymous(Path, bMetadataOnly = true)`; the sequence name is on the root prim, so a header-only read takes it from the object name in `sequencePath` (the same name for every exported file).
- **A layer over the file.** Another tool can save its edits as a new layer that sublayers ours, without our header and with its own `timeCodesPerSecond`, and USD scales our layer's times by the ratio of the two. When the root layer has no header and a layer of its stack has one, `OpenFileStage` opens a second stage whose root is an in-memory layer with that layer's metadata (header, default prim, timing, up axis, units), over the file. The two scales cancel, so times are ticks again, and the tool's edits stay; an import keys them where it reads that data (baked controls with Prefer Baked Transforms or a fallback). `ReadHeader` does the same when the file's layer has sublayers and no header, and Python's `open_file_stage()` / `read_header()` match. Test: `Plugins.SequencerAnimUSD.Codec.LayerOverFile`, and `LayerOverFileTest` in Python.
- Check `customLayerData.sequencerAnim.formatVersion`.
- Validate the stage (10.2). A file with validation errors isn't read, and the read fails with those errors; validation warnings are left out of the read's messages, because the read reports what it ignores itself. Reading a stage that is already open (`ReadFromStage`, used by the codec tests) doesn't validate.
- Read the structure (prims, properties, held channels with `GetTimeSamples` / `Get`), then every curve's `GetSpline()` in a ParallelFor, with an `FScopedUsdAllocs` per task (USD reads are thread-safe).
- Knot custom data is read from a copy of each knot's dictionary (`TsKnot::GetCustomData()`, then `VtDictionary::GetValueAtPath`). USD 26.03's `TsKnot::GetCustomDataByKey` dereferences null when the knot doesn't have the key (no null check after `GetValueAtPath`), so the plugin never calls it.
- Baked controls read their `xformOp:transform` samples directly (`!resetXformStack!` makes them world space), and each baked rig its `componentTransform`.
- Baked character and component transforms are read the same way, from the `xformOp:transform` of the character prim (world) and of each component prim (relative to the actor root, which is the prim hierarchy). A transform written as a default reads as one entry that holds for every frame.

### 7.2 Import target and character pairing

Option `Target`:
- **Selected** (default): the candidates are the bindings selected in Sequencer (from the menu) or passed to the library. A selected component binding stands for its character.
- **Match**: the candidates are all bindings of the target sequence.

Each file character gets at most one target, and each binding is used once.

**Chosen targets** come first: `FImportRequest::CharacterTargets` (file character index to binding), filled by the import dialog (9) or the library's `CharacterTargets`.
- A chosen binding can be any binding of the sequence, selected or not; a component binding stands for its character. It leaves the candidates, so the rules below don't give it to another character.
- An invalid binding leaves the character out: its entry is Skipped and the messages note it, with no warning.
- A binding that isn't in the sequence, or that an earlier character already has, leaves the character unpaired, with a warning.
- The report marks these characters `bChosenTarget`, with `MatchedBy` "chosen" or "left out".

The rules pair the other characters, in order:
1. binding GUID and actor label both equal
2. actor label equal
3. binding name equal
4. binding GUID alone (reported)
5. Selected only, by contents, for the characters left over. This is how animation goes onto different actors:
   1. Control Rig: a Control Rig track on the character's bindings with the same rig asset, or the same RigVM variant GUID (as 7.4 finds tracks)
   2. skeletal mesh: a skeletal mesh component of the actor with the same mesh asset
   3. skeleton: the same, by the meshes' skeletons
   4. actor class
6. Selected only: when exactly one file character and one selected binding are left unpaired, they are paired.

Ties within a rule (a character matching several bindings, or several characters one binding) are reported as ambiguous and left to the later rules. Unpaired characters are reported; no bindings are created. Labels, names and paths compare case-insensitively. Match leaves out rules 5 and 6: it pairs by identity only, since its candidates are every binding of the sequence.

### 7.3 Match within a character

| Item | Rule |
|---|---|
| Component | GUID; else bound object name; else, with `bCreateMissingData`, create the component binding (7.6 creation table) when the actor has that component |
| Control Rig track | 7.4 |
| Transform / Attach track | find; else, with `bCreateMissingData`, create it (7.6 creation table) |
| Section | layered sections: the anim layer step in 7.6. Others: same row, each used once; else, with `bCreateMissingData`, create it (7.6 creation table) with the file's row and properties |
| Control / channel | control names through 7.4; channels by the customData name, then position as a last resort |
| Constraint and attach targets | a file character -> the binding it was paired with; else `bindingGuid`, confirmed by `actorLabel`, in the target sequence; else `actorLabel`; control targets then find the rig track (7.4) and control |

### 7.4 Control Rig identity and versions

Control Rig has no version numbers. What it does have:
- the asset: a rig class or a runtime rig asset
- RigVM variants (`FRigVMVariant`): a GUID shared by every variant of a rig, plus tags such as "deprecated"
- the hierarchy's previous-name map (`URigHierarchy::GetPreviousNameMap`, new key -> old key). The rig saves it "so Sequencer can remap this after load".

Import uses them the way `UMovieSceneControlRigParameterSection::RecreateWithThisControlRig` does on load:
1. **Rig:** load `controlRig:asset` with `FControlRigAssetSoftReference(FSoftObjectPath(Asset)).LoadStrongReference()`.
2. **Track** on the matched component binding:
   - a rig with the same asset (the `trackIndex`-th when there are several): use it
   - else a rig with the same variant GUID: use it, with the warning "importing onto variant <X> of the exported rig <Y>"
   - else, with `bCreateMissingData` and the asset loaded: create it with `FindOrCreateControlRigTrackFromReference(World, Sequence, Ref, Binding, bLayered)`
   - else an error for this track; the character's other tracks still import
3. **Controls:** a file control in `ControlNameMap` goes to the control the map gives it, found with `FindControl`: status Mapped, note "mapped <file> -> <target>". A map target that isn't on the rig is Missing, with a warning; the file control isn't matched by its own name instead. The map is one list for every Control Rig track of the import, and covers controls only. An entry for a control the file doesn't have is ignored, with a note; a mapped control whose type differs is TypeMismatch, with the mapping in its detail. The control filter and the viewport selection (`ControlFilter`, `bOnlySelectedControls`) check a mapped control's target name only, so a swap with one side selected imports only that side; other controls match by their file or their target name, as before. Every other file control: when the target rig's controls hash equals the file's, names match one to one. Otherwise import warns that the rig differs from the exported one (newer or older) and resolves each file control:
   - `UControlRig::FindControl(Name)`, which also maps modular-rig short and long names
   - else the previous-name map, followed from the file's name to a current control (chains followed, cycles stopped): info "renamed <old> -> <new>"
   - else the warning "control <Name> is not on the rig"; its channels, spaces and constraints are skipped
   - a different control type: a warning; channels with the same names still import (Transform and EulerTransform share names), the rest are skipped
   - rig controls that aren't in the file are masked in the sections the import creates
   - two file controls that resolve to one target control: a mapped one gets it, else the first in file order; the others are Skipped, with a warning naming the control that has it. A swap (`hand_l` -> `hand_r` and `hand_r` -> `hand_l`) needs both entries; with only the first, the file's own `hand_r` is skipped
4. **Space elements and constraint control handles** use the same resolution; the map applies to control elements. `GetPreviousHierarchyName` covers non-control elements.
5. **Report:** counts and messages go into the import result, and the preview shows a status per control: Matched, Mapped, Renamed, Missing, TypeMismatch.

### 7.5 Placement, range and merge

- **Import frame T** (option `ImportTime`):
  - **At Current Frame** (default): the Sequencer playhead. Without an open Sequencer it falls back to the specified frame, with a log message.
  - **At Specified Frame**: `SpecifiedFrame`, in display frames. The dialog fills in the file's export start, which puts keys back at their original frames.
  - **At Selection Range**: the start of Sequencer's selection range (`UMovieScene::GetSelectionRange`, kept on the movie scene, so it works without Sequencer open). With Fit on, the frame before its exclusive end is also the fit end. Without a selection range it falls back to the specified frame, with a note.
  - The result's notes name the target frame the file's export start went to, and whether it was the current frame, the specified frame or the selection range's start.
- **Source range** (`bUseSourceRange`, `SourceStartFrame` / `SourceEndFrame`, file display frames, inclusive): the part of the file that imports. When off, it's the export range. Frames outside the export range are clamped to it, with a warning, since baked data only covers the export range; a start after the end is an error. Everywhere in 7.5 to 7.7, the export start and the last exported frame mean the source range's first and last frames, and D is its length. Baked samples (7.7) are the ones inside it, so with a bake frame step above 1 its first and last frames may have none. Nothing is created for what has nothing inside the range: tracks and file sections whose ranges miss it, file controls only in those sections, layers holding only those, attach sections outside it, and constraints and space channels with no key in the range and no state held at its first frame (a constraint active there, read as Sequencer reads one: inactive before its first key; a space other than Parent). The preview shows them Skipped, "outside the source range". Created sections are clipped only when the range is narrower than the export range, so one that covers it imports every key, as with the option off. The dialog fills in each file's export range.
- **Fit** (`bFitToRange`, `FitEndFrame`, a target display frame, inclusive): scales the source range so its first frame lands on T and its last on the fit end, by s = (fit end - T) / (last frame - first frame), both in seconds. D becomes the fit end plus one target frame, minus T: a whole number of frames, so Insert moves the target's keys by whole frames. A file key the scale puts at or after T + D (one inside the source range's last frame) is left out. A one-frame source range, or a fit end before T, is an error. When off, s = 1. `BakeInterval` still counts file frames. At Selection Range without a selection uses the specified frame and `FitEndFrame`. The dialog fills in the frame where the range ends unscaled.
- **Time mapping:** the file's export start maps to T. Every imported time is `T + TransformTime(s * (time - start))` from the file's to the target's tick resolution, so a key at the export start lands exactly on T. Tangents (value per tick) are scaled by `FileRes / (TargetRes * s)`. A weight is a handle length in seconds and value, so it doesn't change when s = 1; otherwise the handle's time part scales by s and its value part doesn't: `W' = W * sqrt(s^2 cos^2(a) + sin^2(a))`, with `a = atan(slope per second)`. With s other than 1, keys can fall between frames; two keys on one tick keep the first, as for any import. Every other file time scales the same way: section ranges, easing and roll durations, discrete, space and constraint keys, attach sections, baked samples and time-warp curves. Time-warp curves that map time (TimeWarpCurve) have their values mapped the same way and keep their slopes; play-rate curves keep their values.
- **Import Relative** (`bImportRelative`, on by default): the first section of each actor root's Transform track, when it is Absolute, has every channel moved by a constant: the target's value at T minus the file's value at its export start. The target's value is where the target is at T, in the space its keys have there after the import. The sequence is evaluated once at T before the import changes anything, for the root component's transform there. The section's own constraints are read at T before the import and after the import's own change to their active keys (the file's keys for a constraint the file has; for the others, the Insert shift, or no change with Replace), and each channel takes: the section's own value at T when one of them holds the channel at T both before and after (its offset from that parent); the section's value just before T when one holds it only after (it lets go exactly at T, and the shift keeps the state from before T across the gap); the root component's evaluated transform when one holds it only before (the import lets go of it, as when the file's matching constraint is off at its export start). When the merge takes the actor off an attach section at T (Insert or Replace splits one across T and the file isn't attached at its export start), every channel a constraint doesn't hold after the import takes the root component's evaluated world transform instead. Otherwise the section's own value at T where the channel has keys or a default, else the root component's evaluated transform (always, for a section the import creates). Tangents, modes and extrapolation don't change, and the Insert boundary keys come from the moved values, so an inserted range starts where the target is. Keys made from baked component transforms (7.7) move the same way. Keys in a parent's space keep the file's values: at a time when one of the track's constraints is active and keys the channel (the channels of its type, less its filtered-out axes, and Parent scale only with scaling; LookAt keys none), or an attach section of the actor is active, a key is an offset from that parent, which a dynamic-offset constraint reads as its offset. A channel in a parent's space at the export start doesn't move at all, also after the parent lets go, since there is no start in the actor's own space to measure from; the report then says "not relative". Off imports the file's values as they are. The base root control of a Control Rig track may get the same option later. Controls in World space keep the file's world values, so when Import Relative leaves the actor somewhere other than where it was at export, they don't follow it (risk 14).
- **Relative anchor** (`RelativeAnchor`, `bRelativeToSelectedControl`; off by default): imports a Control Rig track relative to one of its controls, the way the marking menu's Paste Selected World Pose Relative does (`FControlRigWorldPoseController`, ControlRigEditor): every imported control keeps its offset from the anchor, and the anchor starts where it is. Decided with Mike, 2026-12-01: this replaces the earlier plan of a constant per channel, as Import Relative moves the actor root, which keeps the file's direction of travel, so a target that has turned would walk sideways.
  - **The anchor:** with `bRelativeToSelectedControl`, each target rig's last selected control, picked by `FControlRigWorldPoseController::FindRelativeAnchor` called with that rig alone (driven and hidden controls don't count). Otherwise `RelativeAnchor`, a target control name (after the name map, 7.4), on every imported rig that has it. It must be a control with a transform, not a value control. It doesn't have to be imported.
  - **The move:** `M = FileAnchor.Inverse() * TargetAnchor`, translation and rotation only (risk 17). Both are the anchor's transform in the rig's space (its global transform). TargetAnchor comes from the evaluation at T that Import Relative makes before the import changes anything, with the rig evaluated as the export's bake loop does. FileAnchor comes from the file's baked data at the first imported frame: the anchor's world transform relative to the rig's component transform there (7.7), split with TargetAnchor's scale signs as mirrored frames are, so a mirrored anchor's rotations compare. Decided after the final review. Every imported control's pose becomes `FilePose * M`, the marking menu's `Saved.GetRelativeTransform(AnchorSaved) * AnchorCurrent`. The move is in the rig's space rather than world space, so imported controls ride an animated actor; while the actor doesn't move, it is the marking menu's move. FileAnchor is the exported rig's pose, so when the target rig's control offsets differ from the exported rig's (a variant, or controls its construction places from bones of other proportions), the anchor starts off by that difference, as a control the marking menu pastes through its local transform does (risk 17). Decided after the builder check.
  - **Which keys change:** a control whose parent moves with M keeps the file's keys, as the marking menu restores the local transform of a control whose control ancestor it pastes. The parent moves with M when the control's nearest control ancestor (along its active parents, as the marking menu's `FindNearestControlAncestor` walks them) is imported on the same track. In a space other than Parent, the parent is the space's element, which moves with M only when it is a control imported on the same track; World, the rig's root, bones, nulls and other rigs' controls don't. This is decided at every time inside the range, from the spaces the control can have after the import: the file's and the target's own, whatever the merge. That can key a control from baked data that the import leaves in its Parent space; its pose is still the file's moved by M. Decided after the test run. The other controls change:
    - **Rewritten exactly:** a control with no control ancestor (its parent is the rig's root, or a bone or null above every control), in its Parent space throughout the range. Its value becomes `Value * K`, with `K = OffsetGlobal * M * OffsetGlobal.Inverse()` and OffsetGlobal the control's global offset transform in the target at T (`GetGlobalControlOffsetTransform`), so K is the same at every frame. Location becomes `Rotation(K) * Location + Translation(K)`: each channel a weighted sum of the three, plus a constant. A channel whose sum has one term keeps its keys and tangents, moved by the constant; otherwise it is written at the key times of the channels it sums, with values and one-sided slopes, interpolation and steps as the blending merge writes them (below), exact unless a segment has weighted tangents. When K turns about the control's Z axis only and the control's rotation order applies Z last (the default XYZ, or YXZ), the yaw channel gets the turn added and keeps its keys and tangents. Roll, pitch and scale don't change, and neither do value controls.
    - **Keyed from baked data** (7.7, UsesBaked "relative: keyed from baked data"): a control, at any depth, that has a space whose element doesn't move with M at some time inside the range (a World-space IK hand, for example), or whose control ancestor isn't imported (that parent keeps the target's keys, which can move at every frame); and a top-most control that isn't in its Parent space throughout the range, whose K turns about another axis or that has another rotation order, or whose OffsetGlobal has a non-uniform scale. Decided after the builder check: the marking menu pastes every control whose active parent differs from the saved one through its world transform, at any depth.
    - **Kept:** keys at times when a constraint holds the control after the import keep the file's values, as Import Relative's keys in a parent's space do: they are offsets from the constraint's parent, which places them, so a hand on a prop stays on it. That is the file's constraints and the target's own: one the file doesn't have, active at T, stays active through Insert's gap and Replace's range. A control keyed from baked data keeps its baked samples at those times unmoved, as it gets them without an anchor. Decided after the builder check.
  - **Range:** in an existing section, the keys in `[T, T + D)`, including the boundary keys at T and at the last exported frame. The end key at T + D is the target's own and doesn't move. In a section the import creates, every key it gets; a rewritten channel keeps its extrapolation when every channel it sums has the same one, else Constant. In anim layers, Absolute and Override sections take the whole move, and Additive sections only its turn, on location: their keys are changes, and `Rotation(K) * (A + B) + t = (Rotation(K) * A + t) + Rotation(K) * B`.
  - **Order:** after the keys are written (7.6 step 2), and before the baked fallback, which moves every baked key of the rig by M too (7.7). With a blending merge, Incoming is the moved file: Replace blends towards it, and Additive adds its change, so a turned anchor turns the file's motion.
  - A move within 1e-4 (cm and degrees) of none changes nothing, so importing at the export start onto the pose the file was exported from keeps every key exact.
  - **Not relative**, with a warning, the rig's keys imported as they are: no anchor (no selected control, or `RelativeAnchor` not on the rig), an anchor without a transform, no baked transform for it or no component transforms in the file (exported without `bBakeControls`), a rig track the import creates (no pose at T to start from), or a layered (additive) rig, whose values are changes on top of its input pose. Also when a control the anchor would key from baked data can't be keyed that way (no Sequencer open on the sequence, which `BatchSetControlTransforms` needs, or no baked transform for that control): every control of the track is checked before any key is written, so the rig never comes apart with some controls moved and others not. Decided after the builder check. When the bake frame step leaves no sample at the first imported frame, the first sample after it is used, with a note naming its frame.
  - Import Relative on the actor root doesn't change, and both can be on: the actor's move is in world space, the anchor's in the rig's.
- **Sections the import creates** get every key of the file section, including keys outside the export range, and all of its properties (7.6). Importing onto cleared bindings at the export start therefore reproduces the source exactly. With a source range, they get only the range's keys, plus the boundary keys at its first and last frames that Insert makes (below), and their range is the file section's range clipped to the source range.
- **Merge** (`Merge`) decides what happens in every existing section that receives data (the target sections): **Insert** (default), **Replace** or **Additive**. Replace and Additive take a weight (`MergeWeight`, below); Insert doesn't. D is the export range in target ticks: from the first exported frame to the end of the last one (31 frames for frames 0 to 30), or the fit length.
- **Insert** moves the target's keys out of the way:
  - keys at or after T move later by D on **every channel of the section**: all controls (including those not in the file), weight, space and constraint-active channels, and the section's time-warp curve. Other rows, layers, tracks and sections don't move, except the binding's attach sections (below)
  - the file's keys **inside its export range** go into the gap `[T, T + D)`; its keys outside the range would land on the target's own animation, so they are left out
  - boundary keys keep both animations as they were, and are written only when something is inserted:
    - at T, the file channel's value at its export start, when the file has no key there (curves: the value and slope there, as a User key with the interpolation of the segment it splits; discrete channels: the value in effect). A file channel with only a default adds one only when the default differs from the target's value
    - curves with keys: at the target time of the last exported frame, the file's value and slope there, when the file's last inserted key is earlier. Without it, the curve after that key would bend towards the T + D key instead of following the file. When that frame is past the file's last key and the file's post-extrapolation is Constant, the last key before it becomes Constant, so the curve holds up to it as the file does instead of following that key's leave tangent. Discrete channels hold their value up to T + D, so they need no key there
    - at T + D, the target channel's value at T from before the move, when the target had no key at T. Curves keyed from baked data (7.7) get it too, keyed at T before the move
    - a constraint's active channel counts "no value" as inactive, so a constraint the import adds to an existing section is active only inside the inserted range
  - the section's bounds after T move by D, and it grows to hold the inserted part of the file section's range. That is reported; a grown section overlapping another one on its row isn't (risk 11)
  - keys move in the channel data, so every tangent is kept. Sequencer's own `FMovieSceneFloatChannel::SetKeyTimes` would recompute Auto and SmartAuto tangents. Bool, constraint-active, byte, integer and space keys move in their data too, so no key-moved event fires: through `SetKeyTimes`, the track editors' switch-key handlers (`FSequencerSwitchBoundaryTracker`) would re-compensate the child as for a drag, from the key-copy ParallelFor. Other channel types still go through `SetKeyTimes`
  - existing sections keep their own properties, mask, easing and time warp (7.6)
- **Replace** writes over `[T, T + D)` and moves nothing:
  - only the file's channels change. Every other channel of the section, and the section's time warp, keep their keys where they are
  - each file channel's target keys in `[T, T + D)` are removed, and the file's keys in its export range go in. A file channel with only a default that equals the target's value at T writes nothing when the target has no keys in the range; when it has some, the default replaces them, keyed at T as a Constant key
  - boundary keys, written only when something is written: at T and at the last exported frame, as Insert makes them; at T + D, the target channel's own value there from before the import (curves: value and slope, as a User key), when it has no key there, so its animation after the range doesn't change. Keys before T are kept, so the segment from the target's last key before T now ends at the file's value at T, as with Insert
  - space and constraint-active channels follow the same rule, with no compensation: at T + D they go back to the space or state the target had there. A constraint the import adds to an existing section is active only inside the range, as with Insert
  - the section grows to hold the range when it doesn't already; no other bound moves
  - existing sections keep their own properties, mask, easing and time warp (7.6)
- **Weight** (`MergeWeight`, default 1) sets how much of the file goes into the range, per channel. Current is the target channel's own value, from before the import, read from the channel alone with nothing evaluated: its keys, its default when it has none, and its extrapolation past its last key (as Replace's end key at T + D has). That holds whether or not the channel showed before the import: a control masked in the section, a Transform channel off in the section's mask, or a control just added to an anim layer, which has the layer's defaults. Decided after the builder check. Incoming is the file's:
  - **Replace:** `Current + (Incoming - Current) * Weight`. Incoming is the value Replace writes at weight 1: the file's, moved by Import Relative and the relative anchor where they apply.
  - **Additive:** `Current + Incoming * Weight`. Incoming is the file's change from its first imported frame: `File(t) - File(T)`, with File what Replace writes at weight 1. Nothing jumps at T, a constant offset between the file and the target makes no difference, and Import Relative changes nothing. A relative anchor's turn does turn the change, since Incoming is the moved file.
  - Replace at weight 1 is the Replace above, through the same code, so it imports exactly as before. Every other weight, and Additive at any weight, is a **blending merge** (below). Weights outside 0 to 1 are allowed and extrapolate; at weight 0 every curve keeps its values.
  - After the last exported frame, Incoming keeps its value there, for target keys between that frame and T + D.
- **Blending merge** (Additive, or Replace at a weight other than 1) writes over `[T, T + D)` and moves nothing, as Replace does, with these differences:
  - **Curves** (float and double channels: control values, Transform channels, and keys made from baked data, 7.7) take the formula above at every time in the range, Euler rotation channels like the others, as Sequencer blends layer weights. Keys go at the times of the target's keys inside the range (and, where its extrapolation cycles, the times they repeat at there), of the file's keys there (where Replace puts them) and of the boundary keys at T and at the last exported frame. Each key gets the formula's value and, on each side, the formula applied to the two curves' slopes on that side (each curve's slope as Sequencer evaluates its segment there): a User key, or a Break key where the sides differ. A key whose segment is constant on both curves is Constant, linear or constant on both is Linear, otherwise Cubic. Where either curve steps (a Constant segment ends on another value), a Constant key one tick before the step holds the value from before it. The result is exact where neither curve has weighted tangents; across a weighted segment it matches at every key, with the right slopes, and may differ slightly between keys. Keys before T and at or after T + D, and the end key at T + D (the target's own value and slope there), are as with Replace. A target channel with only a default has that value as Current everywhere; one with no keys and no default keeps what Replace writes. Decided in the plan. A file channel that would write nothing with Replace writes nothing here.
  - **Weighted Replace on rotations:** a rotation channel's Incoming first moves by whole turns (360 degrees) so its value at T is within 180 degrees of Current there, so a blend between a target that has turned around and the file doesn't go the long way round. Additive doesn't need it, since its Incoming is a change.
  - **Discrete control channels** (bool, byte and integer) can't blend: Replace takes the file's values, as at weight 1, when the weight is above 0; Additive leaves the target's.
  - **Spaces, constraints and attachments** don't blend, since values in another space or under another parent can't be mixed with the target's. In existing target sections the target keeps its own space channels, constraints with their active keys, and attach sections; the file's aren't imported there (Skipped, "kept: the merge blends", 7.8). A control that the file or the target has in a space other than Parent, or that the file has under a constraint, at some time inside the range blends from its baked data (7.7), which is keyed in the target's own spaces. So does a component that the file has under a constraint or attach section there.
  - **Section weight channels** aren't blended: an existing section keeps its own.
  - When those baked keys can't be made (no Sequencer open on the sequence, no baked data for the control or component, or no component transforms in the file), the control or component isn't imported and keeps the target's keys, with a warning (Skipped, "can't blend: no baked data"), since values from different spaces blend into a wrong pose. Decided after the builder check.
  - **Order:** the import first writes the range as Replace does at weight 1, with the rules above for spaces, constraints and attachments, and keys the baked fallback (7.7) into it; only then does it blend every channel it wrote, with Current from a copy of the channel taken before the key pass and Incoming from the channel as written. A control keyed from baked data is then solved against parents in the file's pose, so its Incoming is the file's own motion in the target's spaces, not a correction for parents that were already blended. Decided after the builder check.
  - As with every merge, sections the import creates get the file's keys: a blending merge only changes existing target sections.
- Attach sections are added as new sections at their file times plus the offset. When Insert puts a binding's Transform keys into an existing section, the binding's existing attach sections move with those keys, and the file's attach sections are kept inside `[T, T + D)` as its keys are:
  - without file attach sections (or with attachments off), attach section bounds after T move by D, as a target section's do, so the gap keeps the attachment the binding has at T
  - with them, sections that start at or after T move by D, and one across T is split there (`UMovieSceneSection::SplitSection`, the UI's split) with its later part moved, so the gap takes the file's attachment and the binding's own after it lines up with its moved keys
  - with Replace nothing moves. With file attach sections, the parts of the binding's existing ones inside `[T, T + D)` are taken out: split at T and at T + D (`SplitSection`), and the part inside removed as Sequencer's Delete does (`RemoveSection`), so the range takes the file's attachment. Without them, or with attachments off, the existing ones stay as they are
  - a binding whose Transform keys don't go into an existing section keeps its attach sections where they are; a file attach section that starts on one is trimmed to end there, as the attach track editor does without preservation

### 7.6 Apply (inside one transaction)

**Creation rule.** Anything the import has to create goes through the engine's own creation path: the one the UI or a scripting library uses, called inside our transaction. Only then does the import fill it with the file's data, so new objects are set up exactly as if a user had made them. When a path has side effects (keys at the current frame, compensation, a changed selection or keyed layer), the import undoes them right after, as the table says. New import features follow the same rule: look for the creating path first.

| New item | Created with | Then |
|---|---|---|
| Component binding | `ISequencer::GetHandleToObject(Component, true)`, as the track editors' `FindOrCreateHandleToObject` does; needs Sequencer open | |
| Control Rig track | `UControlRigSequencerEditorLibrary::FindOrCreateControlRigTrackFromReference` (7.4); the section it makes takes the first file section | |
| Transform / Attach track | `UMovieSceneBindingExtensions::AddTrack` (Sequencer scripting) | |
| Section, not layered | `Track->CreateNewSection()` with the placement steps of `FSequencerUtilities::CreateNewSection` (the UI's Add Section): overlap priority, row, blend type, `AddSection`, `UpdateEasing`. Its first step, moving the rows at and after the new section's row down, is left out: the import puts every section on its file row, and several file sections can share a row | its selection change is skipped |
| Anim layer, and an object's section in a layer | `AddAnimLayerFromControlsAndObjects` / `AddControlsAndObjectsToAnimLayer` (new, 13): the same code as the panel's Add Layer and Add Selected, so each section comes from `Track->CreateNewSection()` plus the layer's own setup (defaults, blend type, mask, row) | a new layer's name, type and mute from the file, its lock after the keys; the keyed layer is set at the end |
| Space channel | `UControlRigSequencerEditorLibrary::AddControlRigAvailableSpace` for each element the keys use (the space picker's Add Space), then `GetSpaceChannel(..., bCreateIfNeeded = true)`, which adds the channel on the track's first section | first the rig's hierarchy goes into the transaction, as the space picker does. Undo removes a channel the import added, since the import has already put its section in the transaction, and without a channel nothing switches the control back from the last space it was evaluated in; the hierarchy's undo restores that space. Then the file's default and keys go in through the channel; keys written there aren't compensated |
| Constraint | `UControlRigSequencerEditorLibrary::AddConstraintBetween(World, Type, ChildObject, ChildAttachment, ParentObject, ParentAttachment, bMaintainOffset, Infinite)`, as the Constraints panel does: handles, binding IDs (spawnable aware), registration, and the channel on the first section of the child's track. A constraint of the same type between the same child and parent that is already in the world (`GetConstraintsForObject`) is reused instead, keeping its properties | this path compensates the child and recomputes the offset, so the float and double channels of every section of the child's track are copied before and restored after; then the file's properties, offsets and dynamic-offset flag; then the active channel takes the file's keys: replaced when the constraint and its section are new, otherwise merged by `Merge` (7.5) |
| Attach section | `UMovieScene3DAttachTrack::AddConstraint(Start, Duration, Socket, Component, FRelativeObjectBindingID(ParentGuid))`, the call the attach track editor makes, following its no-preservation path: a section already there at the start is trimmed to end there | the six rules, row, range and section flags |
| Rotation order | `SetControlRigRotationOrderOverride` / `ClearControlRigRotationOrderOverride`, as the Anim Details dropdown does, on tracks the import creates only; the control's keys in those sections are re-baked so they don't change | controls on existing tracks keep their orders |
| Section time warp | the steps of Sequencer's time warp menu (`FSequencerUtilities::PopulateTimeWarpChannelSubMenu`): getter outered to the sequence, `InitializeDefaults(Section)`, `Variant->Set`, `InvalidateChannelProxy` | curve keys with `Set()`; play-rate curves get `bUpToDate = false` |
| Global time warp (Replace) | the steps of `FTimeWarpTrackEditor::HandleAddTimeWarpTrack`: track, section, getter, `InitializeDefaults`, `AddGivenTrack`, `OnAddTrack` | the existing warp track is removed first |

Steps, per paired character:
1. **Structure** (game thread), in this order:
   - **Anim layer plan** (when `bImportAnimLayers` is on and Sequencer is open on the target), right after pairing:
     - **Target layer.** Base always maps to the target's Base: Base sections are matched like any other section (below), and the layer code links the tracks' first sections into Base. Every other file layer is decided as a whole, from the characters that have sections in it:
       - all of them land on their own bindings (same binding GUID): the existing layer with the same name (case-insensitive, among the layers above Base), created when missing. Objects and controls in the file's layer that the target layer doesn't have yet (for example a new Sword prop) are added to it.
       - any of them lands on a different binding: a layer named `<binding name> <layer name>`, where `<binding name>` is the Sequencer display name of the target binding of the first character (in file order) that changed binding (for example `Char B Jump 1`, holding Char B and the Sword). It is found by that name, so importing onto Char B again reuses it, and created when missing. The original `Jump 1` isn't touched.
       - A sequence other than the file's source (the header's `sequencePath` differs from the target's path) takes this second path too, even onto the same actors. Another sequence has its own binding GUIDs anyway, but a duplicate keeps the original's, so the path is compared as well. The import makes new layers and the user deletes the ones they don't want, instead of the import merging into layers that may hold other animation.
     - The report lists each file layer first, with its target (7.8).
     - Without layers (option off, no open Sequencer, or none in the file), sections go on their file rows with their blend types and row names.
   - **Tracks:** per character, components and tracks are found or created and controls resolved (7.3, 7.4), before any section.
   - **Sections outside anim layers:** found by row, or created (table). A track the import creates gives its own first section to the first file section, on that section's row. Row matching skips the sections of the target layers the import uses. These come before the layer step, so each track's first section is the Base section: it stays first in the track (the blending order) and the layer code links it into Base.
   - **Anim layers:** new layers are created with `AddAnimLayerFromControlsAndObjects` from the layer's controls (each section's present controls, after 7.4 name resolution) and objects (bindings of its Transform sections, with a bound object); it adds Base first when the sequence has no layers. Missing items go into existing layers with `AddControlsAndObjectsToAnimLayer`, which skips the objects the layer already has. A layer the import created gets the file layer's name, type and mute with `SetAnimLayerProperties`. New layers go after the existing ones, in file index order. The sequence is `Modify`'d first, since the first layer adds its anim layer data.
   - **Layered sections:** each one's target section is its object's section in the target layer (`GetAnimLayerSections`), on the same track; it counts as created when the layer function added it. A layered section without one goes on its file row, with a warning.
   - Layer weight: the sections' weight channels carry it, so the layer weight isn't set separately (setting it keys the current frame).
   - **Section properties and flags** (sections the import creates): active (`SetIsActive`), blend type, completion mode, range, rolls, easing (manual durations, built-in easing types or custom easing classes), row display name, then `Track->SetRowEvalDisabled(bRowEvalDisabled, Row)` when no existing section shares the row. Locked is set last, after the keys. Track mute and Control Rig priority order are set on tracks the import creates. A layered section keeps the row, blend type, row name, row mute and lock its layer gives it. Existing sections keep their own properties; Insert only moves and grows them, Replace only grows them (7.5).
   - **Mask:** in sections the import creates, controls in the rig but absent from the file's section are masked (`SetControlNameMask(..., false)`); in every section the file's controls are unmasked. The transform mask is the file's in a created section, and the target's plus the file's in an existing one. Masks are applied after the constraint step, which can send a control to the baked fallback (7.7).
   - **Rotation orders:** the file control's effective order is compared with the target's (the track's override, else its authored order, as `GetControlRigRotationOrder` reports). When they differ on a track the import created and `bApplyRotationOrders` is on, the file's order is applied (table): an override, or the override cleared when the file used the authored order and the authored orders match. Controls on existing tracks keep their orders, since a new order converts the control's keys in every section. Layered rigs can't take overrides, and the library functions need Sequencer open on the sequence. A control whose orders still differ uses the baked fallback (7.7). A control with no order of its own uses the plain FRotator order, which is XYZ: it matches an explicit XYZ and differs from YZX, the order Control Rig gives a control that turns on a preferred order. Decided after the test run.
   - **Spaces:** created (table), then filled, from the file track's first section onto the track's first section, the only one `AddSpaceChannel` adds space channels to. Spaces on the file's other sections aren't imported (a warning). A space element that can't be resolved (7.4) sends the control to the baked fallback. With a blending merge (7.5), the space channels of an existing first section keep the target's keys.
   - **Constraints** (Sequencer must be open), in `evaluationOrder`: created or reused (table), then filled. The owner is the first section of the child's track: the rig track for a control child, the child actor's Transform track for a component child (created when `bCreateMissingData`). An unresolved parent skips the constraint, and the child uses the baked fallback. A control the control filter or selection leaves out gets none of its constraints (Skipped). With a blending merge (7.5), constraints whose owner section exists aren't imported (Skipped), and their children blend from baked data.
   - A component keyed from baked transforms gets none of its constraints (UsesBaked), since its baked keys are world transforms. So every component constraint is checked first, and one that can't be made sends its component to baked data before any is created. When the creation path itself fails later, the constraints made for that component are removed again (`FConstraintsManagerController::RemoveConstraint`, without compensation).
   - **Attach sections:** the binding's existing ones move, split or are taken out of the range first (7.5), then the file's are created (table). Keys inside an attach range are already relative, so nothing is compensated. With a blending merge (7.5), a binding whose Transform keys go into an existing section keeps its attach sections and gets none of the file's.
   - **Time warps:** a file section's warp goes on a section the import creates, as the time warp menu sets it; an existing section keeps its own warp, since a new one would retime its existing keys. The global warp is Ignore (default) or Replace.
   - `ReconstructChannelProxy()` on changed Control Rig sections.
2. **Keys** (ParallelFor, one task per channel): channel pointers are found only now, after every structural change, since adding space and constraint channels can move them. Every planned channel is replaced (created sections) or merged (7.5: inserted into, its range replaced, or blended: copied before the key pass, written as Replace writes it, and blended after the baked fallback in step 3). With Insert every other channel of an existing target section only moves its keys; with Replace and Additive it isn't touched. Then every section that took keys gets `MarkAsChanged()`. The constraint path evaluates the sequence mid-import, after the sections' `Modify()`, and a Control Rig track evaluates a legacy template (`ControlRig.UseLegacySequencerTemplate`, on by default) that copies its sections' curves and constraint channels when compiled and is rebuilt only when the track's signature changes, so without a new signature Sequencer keeps playing the curves from before the keys went in.
3. **Finish:** the relative anchor's rewrite of the top-most controls (7.5), the baked fallback (7.7), then with a blending merge the blend of every channel written (7.5); with `SetAnimLayerProperties`, the layers the import created are locked when their file layers are. The layer functions make each layer they touch the keyed one, so the keyed layer is set back per track: a track that was in the sequence keys the sections it keyed before the import (each control's, on a Control Rig track), and a track the import created keys its section in the file's keyed layer when the import created that layer, else in the layer that was keyed before, else Base. Then locked flags, and `NotifyMovieSceneDataChanged`.

### 7.7 Fallback from baked prims

**When it is used** (per control or component, like spaces and constraints):
- the user prefers baked data (`bPreferBakedTransforms`)
- spaces are off, or a space element can't be resolved
- constraints are off, can't be created, or their parent can't be resolved
- the rotation orders don't match: the file control's effective order differs from the target's and isn't applied (`bApplyRotationOrders` off, a track that was already in the sequence, or a layered rig)
- a target control's type doesn't match
- a relative anchor (7.5): a top-most control whose move can't be written exactly
- a blending merge (7.5): a control that the file or the target has in a space other than Parent, or that the file has under a constraint, at some time inside the range; a component that the file has under a constraint or attach section there

**What it does:**
- A control's baked keys go into the target section of the first file section that has the control and a target section; with none, a warning. In the track's other sections its channels get no file keys; sections the import creates mask it there. A component's go into the target of its track's first file section, with a warning when it has none.
- In an existing section, Insert gives those curves the T + D key of 7.5, so the target's own animation resumes after the inserted range. Replace first keys their own value at T + D and removes their keys in `[T, T + D)`, so the baked keys go into an empty range. A blending merge does what Replace does, and once the baked keys are in and reduced (below) blends them with the other written channels: the copy taken before the key pass is Current and the baked keys are Incoming (7.5).
- **Transform controls:** world matrix from `Controls/<Control>`, converted to Unreal space, then to rig space with the inverse of the rig's `componentTransform` at that frame (4). Keyed through `UControlRigSequencerEditorLibrary::BatchSetControlTransforms(..., Global, Section, TickResolution)`, parents first, one evaluation per frame. With a relative anchor (7.5), every rig-space transform of the anchor's rig is moved by M first, except at times a constraint holds the control (7.5), so the baked keys keep their offset from the anchor too. The keys come out in the space the control has at each frame. This needs Sequencer open on the sequence; without it, or without the file's component transforms, the control's keys are imported as they are, with a warning.
- **Mirrored frames:** a matrix with a mirror (negative determinant) splits into scale and rotation in more than one way, and `FTransform(FMatrix)` always puts the mirror on X. So each rig-space transform is split again before keying, with the scale signs of the target control's frame: its offset transform in the rig's initial pose (`GetControlOffsetTransform(..., InitialGlobal)`), whose scale signs the hierarchy keeps per axis. A side mirrored by a -1 scale on its offsets or parent bones, as in CR_Mannequin_Body, then gets local values with positive scale and the control's own rotation, as at export; without the split, a frame mirrored on Y, on Z or on all three axes gives two -1 scale channels and a 180 degree turn, and a TransformNoScale or Rotator control, which drops the scale, the wrong pose. When the frame's mirror doesn't match the matrix's (the control's own value is mirrored), the mirror stays on X. A frame whose mirror is animated (a parent keyed to a negative scale) isn't covered.
- **Rotation orders** need nothing more: the baked transforms have no Euler angles, and the keys come out in the target control's order, unwound from frame to frame.
- **Value controls:** keyed directly from `sequencerAnim:value`, linearly at the baked samples, through the same replace and insert steps as the file's channels.
- **Components** whose constraint can't be recreated: the first section of the child's Transform track is keyed from the baked transform (rotation unwinding, smart-auto tangents): the character prim's world transform for the actor root, the component prim's transform relative to the actor root for a component. These are the section's values when the actor isn't attached to anything in the level and the component's parent is the root, which is the case constraints are made for. Each transform is split with the signs of the file section's Scale channels at that frame (positive when it has none), with the same mirror check as controls.
- A control or component without the baked data it needs is reported, and its keys are imported as they are.

**Key reduction** (`BakedKeyReduction`, the same choices as Load Animation's), only for keys made from baked samples. Samples that Fit puts on one target tick give it one key: the first of them, or the last sample when it's among them.
- **None:** one key per baked sample.
- **Bake:** keep a sample every `BakeInterval` display frames, counted from the first sample that imports, plus the last one, keyed with the default interpolation.
- **Smart Reduce:** key every sample, then run the curve editor's smart reduce (`UCurveEditorSmartReduceFilter::SmartReduce` with `FSmartReduceParams`) over the imported key range only, as Load Animation does. Its range-limited helpers in `FControlRigParameterTrackEditor` are private, so we keep a small local copy that builds curve models with `ISequencerChannelInterface::CreateCurveEditorModel_Raw`, limited to the channels keyed from baked data. This needs Sequencer.

### 7.8 Preview
The importer runs without applying anything and fills `FUSDAnimMatchResult`: the character pairing, each file layer with its target layer (for example `Jump 1 -> Char B Jump 1 (new)`), then each component, track, section and control with a depth and a status. Character entries carry their `FileCharacterIndex`; when no character pairs, the preview still lists every character, so the dialog can choose their targets. The statuses:
- Matched
- Mapped (controls)
- Renamed (controls)
- WillCreate
- Missing
- TypeMismatch (controls)
- Skipped
- UsesBaked

With a blending merge (7.5), the file's spaces, constraints and attach sections that stay out are Skipped, "kept: the merge blends", controls and components that blend from baked data are UsesBaked, and those whose baked keys can't be made are Skipped, "can't blend: no baked data". The result's notes name the merge and, for Replace and Additive, its weight.

With a relative anchor (7.5), each Control Rig track's detail names the anchor and the move (for example `relative to Box: moved 120 cm, turned 90 degrees`) or says why the track isn't relative. Top-most controls written exactly say "relative: moved", and those keyed from baked data are UsesBaked, "relative: keyed from baked data". The preview makes the same evaluation at T, so it shows the move the import will make.

### 7.9 Future import modes (to design later)
- **Retarget:** use `Skel` and `Anim` with the engine retargeter onto a different skeleton.
- **Other rigs:** apply `Anim` to a different Control Rig through its backwards solve, the way `BakeToControlRig` does for anim sequences.
- **Files without source data:** import from other tools (splines or timeSamples on standard xforms).
- **From the review feedback of 2026-11-18**, in this order:
  - **Relative paste per control:** designed in revision 6 as the relative anchor (7.5).
  - **Pose mode** (one file frame pasted at the playhead, nothing moved, through the engine's pose paste `FControlRigControlPose`, which has blend, additive and mirror) and **mirror**: waiting on the reviewers' answers. Additive and the merge weight are in 7.5 (revision 5), keyed into the target sections rather than on a new layer.
  - **Other rigs** (above): later.
  - **Read once, apply many:** a read function returning the file's data and import functions taking it, so a caller's live blend or mirror doesn't read the file again, and the written ranges in the result. Last.

---

## 8. Options

Export (`FUSDAnimExportOptions`)

| Option | Default | Notes |
|---|---|---|
| `bBakeControls` | true | every control, in world space or as a value. Rotation-order, space and constraint controls are always baked |
| `bExportSkeleton` | true | Skel + Anim |
| `bExportCurves` | true | |
| `bExportTransforms` | true | character / component xforms |
| `bExportAnimLayers` | true | false leaves out the layer prims and `rel layer`. Every section is still exported with its row, blend type, row name and flags; only the anim layer link is lost |
| `bExportTimeWarps` | true | section and global |
| `BakeFrameStep` | 1 | |
| `bUseCustomFrameRange` + `StartFrame` / `EndFrame` | false | display frames, inclusive |

Import (`FUSDAnimImportOptions`)

| Option | Default | Notes |
|---|---|---|
| `Target` | Selected | Selected / Match (7.2) |
| `ImportTime` | CurrentFrame | CurrentFrame / SpecifiedFrame / SelectionRange (7.5) |
| `SpecifiedFrame` | 0 | display frames; the dialog fills in the file's export start; editable only for SpecifiedFrame |
| `bUseSourceRange` + `SourceStartFrame` / `SourceEndFrame` | false | file display frames, inclusive, clamped to the export range; the dialog fills in the export range (7.5) |
| `bFitToRange` + `FitEndFrame` | false | target display frame, inclusive; with SelectionRange the selection's last frame is the fit end and `FitEndFrame` is disabled (7.5) |
| `Merge` | Insert | Insert / Replace / Additive (`EUSDAnimImportMerge`, 7.5) |
| `MergeWeight` | 1.0 | Replace and Additive: how much of the file goes into the range (7.5); disabled for Insert. A float, not clamped; the dialog's slider runs from 0 to 1 |
| `bImportRelative` | true | the actor root's base Transform section starts from the actor's transform (7.5) |
| `RelativeAnchor` | None | a target control: each imported Control Rig track that has it is imported relative to it (7.5). None is off |
| `bRelativeToSelectedControl` | false | the anchor is each target rig's last selected control, read at import time as `bOnlySelectedControls` reads the selection; `RelativeAnchor` is then unused |
| `bCreateMissingData` | true | creates missing Control Rig tracks (rig from the file), Transform and Attach tracks, sections and component bindings |
| `bImportAnimLayers` | true | needs Sequencer open on the sequence (7.6) |
| `bCreateSpaces`, `bCreateConstraints`, `bApplyRotationOrders` | true | |
| `bImportAttachments`, `bImportTimeWarps` | true | |
| `GlobalTimeWarp` | Ignore | Ignore / Replace |
| `bPreferBakedTransforms` | false | |
| `BakedKeyReduction` | None | None / SmartReduce / Bake (`EUSDAnimBakedKeyReduction`) |
| `SmartReduce` | FSmartReduceParams defaults (5 %, 30 fps) | |
| `BakeInterval` | 1 | display frames |
| `ControlFilter`, `bOnlySelectedControls` | empty, false | the filter and the viewport selection add up. With `bOnlySelectedControls`, a rig with no control selected and an empty filter imports none of its controls, with a warning |
| `ControlNameMap` | empty | file control name -> target control name (`TMap<FName, FName>`), for every Control Rig track (7.4). Transient and not in the settings' details view: the menu fills it from the session map (below) |

- Revision 4 brings back the merge choice as `Merge`; revision 5 adds Additive and `MergeWeight`; revision 6 adds `RelativeAnchor` and `bRelativeToSelectedControl`. Removed in revision 2: `KeyMerge`, `FrameOffset` (replaced by `ImportTime`), `bCreateMissingTracks` (now `bCreateMissingData`).
- More options will come later, the 7.9 import modes among them.
- The options and result structs are BlueprintType. Dialog settings persist in `config=EditorPerProjectUserSettings` UObjects, which are BlueprintType too: a script passes `GetDefault<USequencerAnimUSDImportSettings>()->Options` (Python `unreal.get_default_object(unreal.SequencerAnimUSDImportSettings).options`) to import as the menu does.
- **The session's control name map** isn't a dialog setting. It is the class default object of `USequencerAnimUSDControlNameMap` (a Transient class with no config, BlueprintType): `Entries` (`TMap<FName, FName>`) and `SourceFile`, the map file it was last loaded from or saved to. It lasts for the editor session and applies to every import from the menu until it's cleared; Reset to Default doesn't touch it. `FUSDAnimImportOptions::ControlNameMap` is `Transient, BlueprintReadWrite` without `EditAnywhere`, so the settings never save one and the settings' details view doesn't show it. A script imports as the menu does by setting it from the session map (Python `unreal.get_default_object(unreal.SequencerAnimUSDControlNameMap).entries`) or from a file (`LoadUSDAnimControlNameMap`).
- **Map files** are JSON (`.json`), written by Save Map and `SaveUSDAnimControlNameMap`, read by Load Map and `LoadUSDAnimControlNameMap`:
  ```json
  { "type": "SequencerAnimUSDControlNameMap", "version": 1,
    "map": { "hand_l_ctrl": "hand_r_ctrl", "hand_r_ctrl": "hand_l_ctrl" } }
  ```
  `map` is required: file control name to target control name. `type` and `version` are written on save and checked when present, so a hand-written file needs only `map`. An entry whose value isn't a non-empty string is skipped with a warning. A file that isn't JSON, has no `map` object, or has another `type` or a newer `version` is an error, and the current map stays as it was. Loading replaces the map.
- The library takes the option structs, as the newer Control Rig functions do (`BakeControlRigSpace`, `BakeConstraintsWithSettings`, `MergeAnimLayersWithSettings`), rather than a settings object as `ExportAnimSequence` and `ImportLevelSequenceFBX` do. Structs are values, and AI tool calls can't keep a transient UObject alive between calls.

---

## 9. API and UI

`USequencerAnimUSDLibrary : UBlueprintFunctionLibrary, IToolsetProvider`, following the PATT conventions (Python All The Things wiki: Scripting Fundamentals, and fix-issue's API Design):
- Every function is `PythonCallable` (Python `unreal.SequencerAnimUSDLibrary`) with `meta=(AICallable, AIAccessMode=...)`, and none is `BlueprintCallable`.
- The module registers the library as an MCP toolset (`UE::Toolset::FToolsetRegistration`, as `ControlRigEditorModule` does for the Control Rig library). Every function reads or writes a file at a native path, which bypasses asset permissions, so `IsToolsetHidden` hides the whole toolset from a restricted permission provider.
- Every function raises a script error when it fails (`UE::SequencerScripting::RaiseScriptingChannelError`), with each of the result's errors after the function's name. A returned result always succeeded: `FUSDAnimResult::bSuccess` is C++ only. The library logs the warnings and notes; errors go only into the raise.
- Export, import and preview run in a script frame with `FScopedScriptExceptionCapture` (`CallWithinScriptContext`). The script errors that engine library calls raise inside them, such as `AddConstraintBetween`'s when a constraint would make a cycle, go into the result's warnings: the import already handles those failures (the child uses its baked data), so a caller doesn't get an exception for an import that succeeded, and the async variants don't log them as errors.
- The sequence is checked with `IsObjectAccessibleForScripting` (written for import, read for export and preview), which also applies the editor's folder permissions.
- Export and import have `...Async` variants returning `USequencerAnimUSDAsyncResult` (`Value` is the `FUSDAnimResult`). They run the call after the next world tick (`UE::Sequencer::AfterWorldTick`) and complete after the world tick that follows it, as the Control Rig library's edit variants do; they fail the result instead of raising.

| Function | Access |
|---|---|
| `FUSDAnimResult ExportAnimToUSD(UWorld*, ULevelSequence*, const TArray<FMovieSceneBindingProxy>& Bindings, const FString& FilePath, const FUSDAnimExportOptions&)` | Write (file) |
| `USequencerAnimUSDAsyncResult* ExportAnimToUSDAsync(...)` (same arguments) | Write (file) |
| `FUSDAnimResult ImportAnimFromUSD(UWorld*, ULevelSequence*, const TArray<FMovieSceneBindingProxy>& TargetBindings, const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString& FilePath, const FUSDAnimImportOptions&)` | Write. `TargetBindings` are the Selected candidates; Match ignores them. `CharacterTargets` are the chosen targets of 7.2 (file character index and binding; an invalid binding leaves the character out); Python passes `[]` for none |
| `USequencerAnimUSDAsyncResult* ImportAnimFromUSDAsync(...)` (same arguments) | Write |
| `FUSDAnimResult PreviewUSDAnimImport(UWorld*, ULevelSequence*, const TArray<FMovieSceneBindingProxy>& TargetBindings, const TArray<FUSDAnimCharacterTarget>& CharacterTargets, const FString&, const FUSDAnimImportOptions&)` | Read |
| `FUSDAnimHeader ReadUSDAnimHeader(const FString&)` | Read |
| `TMap<FName, FName> LoadUSDAnimControlNameMap(const FString& FilePath)`: a map file (8); raises on the errors of 8, warns on skipped entries | Read (file) |
| `void SaveUSDAnimControlNameMap(const FString& FilePath, const TMap<FName, FName>& Map)`: entries sorted by file control name | Write (file) |
| `FUSDAnimMessages ValidateUSDAnimFile(const FString&)` (phase 6): the findings of 10.2 as errors and warnings; raises only when the file doesn't exist or isn't USD | Read |

Tests: `Plugins.SequencerAnimUSD.AITools.Surface` (every function a static, Python-only tool with its access mode, hidden from a restricted provider) and `Plugins.SequencerAnimUSD.AITools.Errors` (a success path and every raise path, and the async variants failing their result). All the plugin's tests are named `Plugins.SequencerAnimUSD.*`; EngineTest doesn't enable the plugin yet, so they don't run in its nightly AIAssistant group.

`ImportAnimFromUSDAuto` is gone; `Target = Match` does the same.

`FUSDAnimResult` holds `bSuccess` (C++ only), `FilePath`, the header (with the written character prim names), `NumChannels`, `NumBakedControls` (export: controls baked; import: controls and components keyed from baked data), the match report (`FUSDAnimMatchResult`: the character pairings, then the entries of 7.8) and the messages (errors, warnings, infos). Phase 3 adds `ExportAnimToUSD` and `ReadUSDAnimHeader`, phase 4 `ImportAnimFromUSD` and `PreviewUSDAnimImport`, phase 6 `ValidateUSDAnimFile`.

UI
- Binding context menu section "USD Animation":
  - **Export USD Animation...** exports the characters of every selected binding into one file, or of the clicked binding when it isn't selected. It shows when any of them has Control Rig, Transform or Attach tracks. The save dialog lists `.usda` first the first time, then the type picked last (`USequencerAnimUSDExportSettings`, per project user settings). The export options dialog follows (below). A notification reports the result, with a link to the folder.
  - **Import USD Animation...** shows on actor and component bindings. The selected bindings (or the clicked one) are the Selected target. It opens a `.usda` / `.usdc` / `.usd` file, reads it once, and shows the import options dialog (below); the import uses the file it already read. A notification reports how many characters were paired and the counts.
  - Both are registered as an extender delegate of `ISequencerModule::GetObjectBindingContextMenuExtensibilityManager()`, after the `ObjectBindingActions` section, so no track editor changes are needed. The delegate gets the clicked binding's bound object; the entries only show when the current Level Sequence editor's Sequencer binds that object.
- Dialogs (`USDAnimDialogs`), modal over the active window, after the file picker. They follow Sequencer's Bake Animation Sequence options window (and the Bake To Control Rig, Load Animation and FBX import dialogs): a details view on the settings object itself (`USequencerAnimUSDExportSettings` / `USequencerAnimUSDImportSettings`, the class default object), edited in place, with the same details view setup, a Reset to Default button, and Export / Import and Cancel. Accepting saves the settings (`SaveConfig`); Cancel closes without saving. Frame numbers show as one number field each.
  - **Export:** the file, sequence, characters and playback range, then the export options. A custom frame range starts out as the playback range.
  - **Import:** the file's header (path, source sequence, characters, export range, created by / on, engine and format versions), then a preview tree on the left and the import options on the right. The tree is the importer's preview (7.8) nested by entry depth (character pairing, components, tracks, sections, controls), with a status and detail column. It runs again whenever an option changes. Each character row's detail column is a drop-down of its target, filled in by the pairing, followed by how it was paired. It lists Don't Import, then every character binding of the sequence by display name (with the actor label when that differs). Picking one makes it a chosen target (7.2) and runs the preview again; a character that had that binding as its chosen target goes back to the rules. The import uses the chosen targets. The preview's errors, warnings and notes are listed under it, and Import is disabled when the preview fails (for example when no character pairs). The specified frame starts at the file's export start. Under the options, a Control Name Map area edits the session map (8): its entries (add, remove), and Load Map..., Save Map... and Clear. Load and Save open a `.json` file picker in the last folder used, and their errors and warnings show as a notification. When the map isn't empty, the header shows its entry count and file ("Control Map: 12 entries, hand_swap.json"). Map edits apply at once and stay after Cancel, since the map isn't a dialog setting.

---

## 10. Validation

### 10.1 Schema
- The codeless schemas give typed, documented properties and allowed tokens.
- Any USD tool that loads our `plugInfo.json` (`PXR_PLUGINPATH_NAME`) sees them, and `usdchecker` covers generic USD compliance.

### 10.2 Semantic validators
These are in C++ (`USDAnimValidator`: `ValidateStage` and `ValidateFile`, used by `ValidateUSDAnimFile` and by every read from disk, 7.1) and in Python (`sequencer_anim_usd.validate`). If 26.03 allows registering validators at runtime, they are also registered with `UsdValidation`.

The validator walks the stage the way the reader does. Its findings are:
- **errors:** problems that would make an import wrong. A read stops at them.
- **warnings:** data that an import ignores or reads with a fallback, and metadata other tools rely on.

It checks:
- the header (errors): there is one, `formatVersion` isn't a newer major, the keys a reader needs have their types (`formatVersion`, `characters`, `displayRate`, `tickResolution`, `exportRange`), the rates are valid, and every name in `characters` is a character prim. Other keys of the wrong type, a listed name twice, and character prims the list leaves out are warnings.
- layer metadata (warnings): `timeCodesPerSecond`, `framesPerSecond`, `startTimeCode` / `endTimeCode`, `upAxis` and `metersPerUnit` match the header and 3.1
- the root (error): `defaultPrim` carries SequenceAPI
- schema properties: an authored `sequencerAnim:` attribute holds the value type its schema declares (error: a reader can't get it), tokens are among the allowed ones (warning), and an attribute no applied schema declares is a warning, except channels (`sequencerAnim:ch:*`) and baked values
- prim kinds (warnings):
  - children of component scopes, tracks, `Controls`, `Constraints`, `AnimLayers` and baked rigs carry the API their kind needs
  - any prim with a SequencerAnimUSD API that the walk doesn't reach, such as a track outside a component scope
  - section prims record `active`, `rowEvalDisabled` and `locked`
- channel attributes:
  - names and type per control type (5.1); the Sequencer name in custom data (warnings)
  - float and double channels read their keys from a spline, or from time samples as Linear or Constant keys when another tool wrote them, also over a channel the plugin wrote (USDCurves design, 5.9)
  - their curve keys, knot keys, tokens and enum paths, with the USDCurves validator (`ValidateCurveAttribute`): unknown tokens and wrong value types are errors, unknown keys and a missing `curve:version` are warnings
- the USDCurves time header is there and has the header's tick resolution and display rate, and time code 0 at second 0 (warning)
- held channels: enum control values are values of the enum, when the editor has it (C++ only)
- space strings are `Parent`, `World` or `<Bone|Null|Control|Reference|Socket>/<name>`, and appear only on the transform controls (other than animation channels) of a Control Rig track's first section; `space:hasDefault` matches whether there is a default
- constraints:
  - the child's kind matches the track's (error: an import constrains the track's controls or component, so a mismatch constrains the wrong object), its `rel` points at the owning track or component (warning)
  - on the first section of the track; the fields for the type are present (offsets, filters, scaling, LookAt axis); `active:hasDefault` matches the default (warnings)
  - each target reference is complete: a `rel` to a character, component or Control Rig track of the file, or a binding GUID, plus a control name (and rig) for control targets (warnings)
- attach sections: AttachSectionAPI and the parent target are there, and the parent is a Component target on its character's actor binding (warnings)
- every `rel sequencerAnim:layer` target exists under `<Root>/Sequencer/AnimLayers`; layer indices are unique (warnings)
- Control Rig tracks have a rig asset or class (warning)
- baked controls:
  - at most `controlCount`, with unique names. The baked list leaves out visual cues and transform-type animation channels, which `controlsHash` covers, so the hash is only compared when the counts are equal (warnings)
  - transform controls are Xform prims with `["!resetXformStack!", "xformOp:transform"]` (warnings) and matrix samples (error otherwise)
  - value attributes have the type of the control (warning), and a type a read can take at all (error otherwise)
- baked samples: one per baked frame for baked controls and rig component transforms (warning), at the baked frames' times (error: an import takes samples in order), inside the export range (warning); a default instead of samples is a constant

### 10.3 Generating schema files
- `generatedSchema.usda` and the plugInfo Types are generated **offline** with usdGenSchema, using pip `usd-core` at the engine's USD version (26.3) plus `jinja2` in a venv. The bundled pxr can't run standalone, and jinja2 isn't shipped.
- `usd-core` doesn't ship the base `usd/schema.usda`, so the engine's copy goes into the venv; the engine's `codegenTemplates` are passed with `-t`.
- The outputs are checked in. The exact commands are in `Resources/UsdResources/Plugins/sequencerAnim/README.md`.

---

## 11. Python

- **In the editor:** `pxr` is importable. PythonScriptPlugin adds USDCore's `site-packages`, and our `Content/Python` is on `sys.path`.
- **Outside the editor:** use pip `usd-core` 26.x. The engine-bundled pxr can't run in a standalone Python, because the allocator overrides crash it.
- **Package `sequencer_anim_usd`** (`Content/Python`):
  - `schema.py`: the names of `USDAnimSchema.h`, and `ensure_schemas()`, which registers the schema plugin (`Resources/UsdResources/Plugins`, or `SEQUENCER_ANIM_USD_PLUGIN_PATH`) unless USD knows the schemas. USD ignores schema plugins registered after its schema registry exists, so a standalone tool calls it before opening any stage, or sets `PXR_PLUGINPATH_NAME`.
  - `validate.py`: `validate_file()` / `validate_stage()` return `Findings` (errors, warnings) with the checks and messages of the editor's validator (10.2), so the two give the same findings. Not in Python: enum control values (it has no enums), `controlsHash` without the `xxhash` package (the hash is XXH3-64), and the USDCurves validator's timecode and spline feature checks. Python also reads a channel's composed custom data, not `ReadCurveAttribute`'s layer rules (the curve keys of the strongest layer that has them, with `curve:version` left out under another tool's values in a stronger layer), so on a file with layers over it the two validators can differ; files the plugin writes have one layer. A known gap, kept on purpose (Mike, 2026-12-04).
  - `describe.py`: `open_file_stage()`, which opens a layer over the file as 7.1 does, `read_header()` from the layer metadata alone (or the sublayers' when it has none), and `describe_stage()`, a listing of characters, components, tracks, sections, controls, constraints, layers and baked controls.
  - `__main__.py`, the command line: `python -m sequencer_anim_usd validate FILE...` (exit code 1 when a file has errors, 2 when one can't be opened; `--errors-only`), `header FILE` (`--json`), `dump FILE`. `--plugin-path` goes before the command (`python -m sequencer_anim_usd --plugin-path P validate FILE`). It runs from `Content/Python` or with it on `PYTHONPATH`.
  - `init_unreal.py` (in `Content/Python`) registers the agent skill (`skills.py`) when the ToolsetRegistry plugin's Python package is there, and `sequencer_anim_usd.tests` with the editor's Python test runner as `Plugins.SequencerAnimUSD.Python`.
- **Tests (`sequencer_anim_usd/tests`):**
  - `test_sequencer_anim_usd_format.py`: in the editor and in any Python with pxr (skipped without it); standalone from `Content/Python`: `python -m unittest discover -s sequencer_anim_usd/tests -t .`. `_fixtures.py` builds, with pxr, a stage laid out as the editor writes the codec tests' file. The validator finds nothing in it, and finds the expected error or warning in copies with one problem each; saved `.usda` and `.usdc` copies validate; the command line's exit codes and output; and Ts curves with the tangent widths of 5.2 evaluate as hand-computed Bezier curves (unweighted handles at a third of the segment, weighted ones the weight along the tangent).
  - `test_sequencer_anim_usd_editor.py` (editor only): a prop exported, validated by both validators with the same findings, previewed, read back (header) and imported onto another prop with the same keys, also through the async variants; both validators give the same findings for an exported file with an error and a warning added; and a Control Rig character with an anim layer and a prop parent-constrained to its MainSRT, exported, validated by both, and imported onto another character and prop (Box keeps its world transforms, the constraint is made again); the same import onto a target whose MainSRT follows the prop, where the constraint would make a cycle, succeeds with the library's error as a warning. The assets are made under the `/Automation/` mount and not deleted, the test's constraints are removed, and the sequence open before is opened again.
- Checked against a real export (a 300-control rig with an additive layer, 1,438 splines): the walk reaches every SequencerAnimUSD prim, finds nothing, and the Python `controlsHash` matches the editor's.

---

## 12. Performance

| Step | Approach |
|---|---|
| Bake | one sequence evaluation per frame for every baker of every character (skeleton, curves, transforms, controls) |
| Key copy (export and import) | ParallelFor over channels on plain arrays, after `Modify()` on the game thread |
| Insert shift | per channel, key times moved in the channel data (other channel types: `GetKeys` + `SetKeyTimes`) on the target sections, in the same ParallelFor |
| USD build | ParallelFor creates TsSpline / time-sample containers with per-task `FScopedUsdAllocs` |
| USD author | single thread, Sdf level, `FSdfChangeBlock`, one call per attribute |
| USD read | ParallelFor over prims; per-thread `UsdGeomXformCache` |
| File size | `.usdc` stores splines and arrays in compact binary form; knot custom data only for exceptions |

`SequencerAnimUSD.ParallelIO` (CVar) forces everything to run on one thread, for timing and debugging.

---

## 13. Changes outside the plugin

Following the creation rule (7.6), the import creates rig-side items through `UControlRigSequencerEditorLibrary` (ControlRigEditor). The work lives in MZ_Dev-FN-44, where no other CL has these files open.

Used as they are:

| Function | Use |
|---|---|
| `GetAnimLayers(false)`, `GetAnimLayerIndex` | read the layers without adding any |
| `GetAnimLayerProperties` / `SetAnimLayerProperties` | name, mute, lock, weight, type, keyed |
| `FindOrCreateControlRigTrackFromReference`, `MakeControlRigReference` | rig tracks (7.4) |
| `AddConstraintBetween` | constraints (7.6) |
| `GetSpaceChannel`, `AddControlRigAvailableSpace` | space channels (7.6) |
| `GetControlRigRotationOrder`, `SetControlRigRotationOrderOverride`, `ClearControlRigRotationOrderOverride` | rotation orders (7.6) |
| `BatchSetControlTransforms` | baked fallback (7.7) |

New. The panel's Add Layer and Add Selected only work on the selection. These are the same code with explicit controls and objects, so the UI and the import share one creation path. Like the library's newer functions they are Python and AI only (`PythonCallable` + `AICallable`, no Blueprint surface), and they raise a script error on every failure:

```cpp
/** Controls of one Control Rig, for the anim layer functions that take controls instead of the selection. */
USTRUCT(BlueprintType)
struct FControlRigAnimLayerControls
{
	GENERATED_BODY()

	/** A Control Rig with a track in the level sequence open in Sequencer. */
	UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "Anim Layer")
	TObjectPtr<UControlRig> ControlRig = nullptr;

	/** Names of controls on the rig. */
	UPROPERTY(BlueprintReadWrite, EditAnywhere, Category = "Anim Layer")
	TArray<FName> ControlNames;
};

UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
static UE_API int32 AddAnimLayerFromControlsAndObjects(const TArray<FControlRigAnimLayerControls>& Controls, const TArray<FMovieSceneBindingProxy>& Objects);

UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Write"))
static UE_API bool AddControlsAndObjectsToAnimLayer(int32 Index, const TArray<FControlRigAnimLayerControls>& Controls, const TArray<FMovieSceneBindingProxy>& Objects);

UFUNCTION(meta = (PythonCallable, AICallable, AIAccessMode = "Read"))
static UE_API TArray<UMovieSceneSection*> GetAnimLayerSections(int32 Index);
```

- `UAnimLayers::AddAnimLayerFromSelection` and `UAnimLayer::AddSelectedInSequencer` are split in two:
  - the selection versions gather `FControlRigAndControlsAndTrack` / `FObjectAndTrack` from the selection, as before, and call the new bodies `UAnimLayers::AddAnimLayer` / `UAnimLayer::AddControlsAndObjects`, which take those arrays
  - the new library functions build the same arrays from their arguments: a rig gives its track (`FControlRigSequencerHelpers::FindControlRigTrack`) and controls, a binding gives each bound object with each of its blendable property tracks (as the selection does for a selected binding)
  - the panel buttons behave the same as before
  - `AddAnimLayer` saves the editor and control selection and restores it after its transaction, which can deselect Control Rigs (`FSaveScopedControlRigSelection`, as `MergeAnimLayers` does), so the library function keeps the selection too. The selection version still reselects its controls after it, as before
- Validation (each a script error, each with a test): a null, repeated or untracked rig, a rig given no controls, a control not on its rig, a binding not in the focused sequence or repeated (`LinkedAnimScripting::CheckBindings`), a binding with no blendable property track or no bound object. `AddControlsAndObjectsToAnimLayer` also rejects the Base layer (the panel only offers Add Selected for other layers) and two empty arrays. Rejected calls change nothing.
- `AddAnimLayerFromControlsAndObjects` with both arrays empty adds an empty layer, as Add Layer does with nothing selected.
- `AddControlsAndObjectsToAnimLayer` skips the objects whose tracks already have a section in the layer. The panel's Add Selected adds a second section for an object that is already in the layer; that is unchanged here.
- `GetAnimLayerSections` wraps `UAnimLayer::GetSections`.
- Like the library's other layer functions, they work on the level sequence open in Sequencer.
- Revision 2's `AddSectionsToAnimLayer` is dropped: it registered sections the import made itself, instead of letting the layer create them.
- Tests: `AI.ControlRigEditorSequencer.AnimLayers.ExplicitItems` and `.ExplicitItemsValidation`, plus the no-Sequencer cases in `.NoSequencer`. `AITools.Surface` lists the three tools (Read for `GetAnimLayerSections`), and the Control Rig skill doc (`sequencer_control_rig.py`) describes them.

---

## 14. Risks and open questions

1. **Older USD in other tools. Decided: accept.** Splines need OpenUSD 25.05+, so DCCs built against older USD may not open these files. No mitigation is built.
2. **Schema registration timing. Checked:** USD 26.03 builds its schema registry once, on first use, and ignores schema plugins registered after that. The module registers in `StartupModule` (Default phase, as DynamicWind does), before any stage opens. On Windows USD exports no `TfSingleton<UsdSchemaRegistry>` member, so startup can't tell whether the registry already exists without creating it, and creating it would hide later plugins' schemas. Instead the reader checks at first use that `FindAppliedAPIPrimDefinition("SequencerAnimSequenceAPI")` is found, and fails with an error naming this cause. The writer authors at the Sdf level, so it doesn't need the registry. If that error shows up in practice, register earlier.
3. **UsdValidation runtime registration.** If it isn't possible without a compiled USD plugin, the validators stay plain C++/Python functions (behaviour is the same, but `usdchecker` won't run them).
4. **Skeletal bones without rig bones.** Epic's skeletal baker reads the component, so this case is fine. Our own code must not leave zero quaternions.
5. **Custom data size** on large SmartAuto-heavy files. The defaults-plus-exceptions scheme should keep it small; measure on the dense test rig.
6. **Unsupported time warp types. Decided:** Loop, Clamp, FrameRate, ScalingAnchors and MusicTime are exported as type plus variant name, and import reports them.
7. **Constraints created through `AddConstraintBetween`.** That path compensates the child's keys and recomputes the offset, so the import restores the child's channels from a copy and writes the stored offsets afterwards. Covered by `Plugins.SequencerAnimUSD.Import.Constraints` (passes): the Hero + Sword case, with control and component parents and children that already have keys outside the import range. A dynamic offset follows the child's keys, so the test compares offsets only for static ones and checks the world poses for both. Import Relative used to move those keys too, which put an imported child at its target's distance from the parent; the test now imports with it onto a Sword standing elsewhere and onto one held from the export start. It also started a target that the import frees from its own constraint at the import frame from that constraint's offset instead of from where the target was; the test imports at frame 10 onto a Sword whose constraint to MainSRT the file's turns off there, and onto one the Prop holds across the inserted range. Insert also shifted switch keys the file doesn't have through `SetKeyTimes`, whose key-moved event made Sequencer re-compensate the child as for a drag, from the key-copy ParallelFor; they now move in their data (7.5), and the test imports at frame 10 onto Swords the Prop grabs and lets go of exactly there.
8. **LookAt `Axis` is protected**, so it is read and written through its FProperty by name. A rename would break it at runtime; the round-trip test covers it.
9. **Bindings outside the target sequence** (External / Fixed binding IDs) are recorded but not resolved in v1.
10. **ControlRigEditor library files** were also edited by CL 60227507, which reached Dev-FN-44 as CL 60399639. MZ_Dev-FN-44 is synced before it, so `ControlRigSequencerEditorLibrary.h` / `.cpp`, `ControlRigEditorSequencerAIToolTests.cpp` and `sequencer_control_rig.py` need a resolve after syncing. The changes touch different functions; the AI tool count is the one conflict (236 at head plus the 3 new tools: 239). CL 60946461 (Marking Menus) then added 2 more, so the count is 241.
11. **Insert overlaps:** a grown section can overlap a later section on its row. This isn't reported or fixed.
12. **Side effects of the creation paths** are expected and handled: the layer functions make each layer they touch the keyed one (put back at the end), and the attach path trims an existing section at the new start, as the UI does.
13. **`.usdc` loses looping post-extrapolation (USD 26.03). Found, not worked around:** in the binary format a spline's post-extrapolation reads back as LoopRepeat -> ValueBlock, LoopReset -> Held and LoopOscillate -> Linear. Pre-extrapolation and `.usda` keep every mode (checked with `usd-core` 26.3). Import restores Sequencer's extrapolation from the attribute customData, so the round trip is exact. Other tools reading a `.usdc` see the wrong extrapolation after the last key of curves that cycle or oscillate there (Cycle, CycleWithOffset, Oscillate and None). `.usda` doesn't have the problem.
14. **World-space controls with Import Relative. Confirmed, deferred until there is more feedback:** a control in World space keys its world transform, so it stays where it was at export while Import Relative keeps the actor where it is now (seen with a World switch on an arm control). Proposed fix (7.5), if it turns out to be needed: for when the actor's move from the file's transform to the target's is a translation: add that translation to the location channels of each control in its World-space ranges. For a move that also rotates or scales, key those ranges from the baked world transforms (7.7), which go through the target's component transform. With a relative anchor that moves the rig (7.5), the World-space controls of the anchor's rig are keyed from baked data in the rig's space, so they follow the actor.
15. **Blending per channel (revision 5).** Replace at a weight other than 1 and Additive blend each channel on its own, as Sequencer's layer weights do: Euler rotations blend as three angles, not as a rotation the way the pose library's slerp does, so a weighted Replace between very different rotations can take another path; Additive scale adds the file's change instead of multiplying by its ratio. Across segments with weighted tangents the result is approximated between keys (7.5). A target control under a constraint inside the range, or a target component under a constraint or attach section there, has keys that are offsets from that parent, and the file's values are blended into them as they are.
16. **Other tools. Checked with `usd-core` 26.3:** a tool without our plugin keeps the schema names (as `apiSchemas` metadata), attributes, splines and header when it re-saves the file, and a layer it saves over the file reads (7.1). Not handled: a flattened copy of such a layer has the tool's layer metadata and so no header, and tools that convert USD into their own scene on import keep only the public data. Files without our source data are a future import mode (7.9).
17. **The relative anchor moves the rig rigidly (revision 6),** turn included, as the marking menu's relative paste does. An anchor whose file and target poses differ in pitch or roll, such as a hips control, tilts the whole rig with it, feet included, and its top-most controls are then keyed from baked data. A difference in scale isn't applied, so a scaled anchor doesn't scale the rig. Keys under a constraint keep their offsets, so a held prop doesn't follow the move. Only the anchor's rig moves: other rigs on the character, components and the actor root don't. The move comes from the exported rig's baked pose, so onto a rig whose control offsets differ from the exported one's, the anchor starts off by that difference. The target's own additive layers above the section the import writes are part of the anchor's pose at the import frame, so the anchor lands off by what they add there.

---

## 15. Implementation phases (after sign-off)

1. **Plugin skeleton (done):** `.uplugin`, Build.cs, module, schema registration, codeless schema files (generated and checked standalone with `usd-core` 26.3).
2. **Model and codec (done):** `USDAnimTypes.h` model, `USDAnimWriter` / `USDAnimReader` (with the first-use schema check from risk 2), `USDAnimSplines` (channel <-> spline), `USDAnimChannelUtils` (Sequencer channel <-> model), automation tests `Plugins.SequencerAnimUSD.Splines.*` and `Plugins.SequencerAnimUSD.Codec.*`.
3. **Export (done):** characters, exporter and evaluator port, bake loop with bakers, curves, controls, rig identity, constraint / space / attach gather, library export, binding menu. Files: `USDAnimEvaluator`, `USDAnimExporter`, `USDAnimPublicBaker` (transforms, Epic's skeletal baker, curves), `USDAnimRigUtils` (controls hash), `USDAnimSequencerMenus`, `SequencerAnimUSDLibrary`, `USDAnimOptions.h`; the writer gained the two-pass authoring of 6.3. Automation test `Plugins.SequencerAnimUSD.Export.TransformTrack`.
4. **Import (done):** character pairing, rig versions, placement and Insert, masks, spaces, constraints, attach, time warps, baked fallback with key reduction, library import / preview, menu. Files: `USDAnimImporter` (with `PairCharacters`), the replace / insert / shift functions of `USDAnimChannelUtils`, import options and match report in `USDAnimOptions.h`; the format gained the baked rigs' `componentTransform` (4), and the reader the baked character and component transforms (7.1). Automation tests `Plugins.SequencerAnimUSD.Import.Pairing`, `.InsertKeys` and `.TransformTrack` (export, import onto the cleared binding, insert again); the codec round trip covers the component transforms. Later, `Plugins.SequencerAnimUSD.Import.Spaces`: a World space switch imported onto a rig without spaces, undone with the playhead in the World range, imported again, imported with space creation off (baked fallback), inserted into an existing space channel, and inserted again over a section time warp curve and undone (the curve's keys go back). `Plugins.SequencerAnimUSD.Import.RotationOrders`: a Box with a rotation order override imported onto a rig track in the sequence (Box keeps its order and follows the file's world pose from baked data) and onto a binding without one (the created track gives Box the file's order). And `Plugins.SequencerAnimUSD.Import.Constraints`: Hero's Box parent-constrained to a Prop actor and a Sword parent-constrained to Hero's MainSRT, imported onto a second Hero and Sword (constraints made again, children's keys untouched, active only over the inserted range), with constraint creation off (baked fallback), and back onto the originals (constraints reused); then with Import Relative onto a Sword standing elsewhere (starts where it stands, follows MainSRT once constrained) and a Sword held from the export start (keeps every key); then at frame 10 onto a Sword whose own constraint to MainSRT the file's turns off there (starts where it was held, follows the file once the constraint is back on) and onto a Sword the Prop holds across the inserted range (starts where the Prop holds it), and onto Swords the Prop grabs and lets go of exactly at frame 10 (the switch moves to the end of the inserted range; the grabbed Sword starts free where it was held and follows the file, the released one starts from its offset just before the frame). `Plugins.SequencerAnimUSD.Import.Attachments` also checks that Import Relative leaves the key under the attach section as it is, and, at frame 10, that a Prop's attach section after that frame moves with its keys, one across it is split around the file's (the Prop starts free where it was attached, and the rest of its own moves after the inserted range), and with attachments off one across it grows across the inserted range.
5. **Anim layers (done):** the three ControlRigEditor library functions (13) with tests, then layer export (6.1) and import (7.6). Files: ControlRigEditor `AnimLayers.h` / `.cpp` (the split bodies), `ControlRigSequencerEditorLibrary.h` / `.cpp`, `ControlRigEditorSequencerAnimLayersTests.cpp`, `ControlRigEditorSequencerAIToolTests.cpp`, the skill doc `sequencer_control_rig.py`; in the plugin `USDAnimExporter` (layers gathered through the library), `USDAnimImporter` (layer plan, the track pass before any section, sections outside layers, the layer step, layered sections, keyed layer and locks at the end) and `bImportAnimLayers` in `USDAnimOptions.h`. Automation test `Plugins.SequencerAnimUSD.Import.AnimLayers` (an Override layer exported from Sequencer, then imported after deleting the layer and the track). With it, Import Relative (7.5, `bImportRelative`) and the import frame note, with test `Plugins.SequencerAnimUSD.Import.Relative`; the round-trip tests turn Import Relative off.
6. **Validation and Python:** validators, CLI, standalone and in-editor tests. The C++ validator is written: `USDAnimValidator` (10.2), the validation step of every read from disk (7.1) and `ValidateUSDAnimFile`, with test `Plugins.SequencerAnimUSD.Codec.Validate` (the test file validates cleanly; copies with one problem each give the expected error or warning; a read stops at a validation error). The export, anim layer, space, constraint and attachment tests also validate the files they export. The Python package (11) has the validator, the command line and both test modules.
7. **Dialogs (written, untested; done before 5 and 6 so the import options can be tested from the menu):** export and import options dialogs, the import header and preview tree (9). Files: `USDAnimDialogs`; the menu reads the file once (`ImportFile` with the read's messages). Build.cs gained `InputCore` and `PropertyEditor`. The Insert end key of 7.5 came with it, with a case in `Plugins.SequencerAnimUSD.Import.InsertKeys`. Then set EnabledByDefault to false before submit.
8. **Review feedback, first part (revision 4, written, untested):** `ControlNameMap`, `Merge` = Replace, source range and Fit, At Selection Range (7.4, 7.5). Files: `USDAnimOptions.h` (options, `EUSDAnimImportMerge`, `EUSDAnimImportTime::SelectionRange`, status Mapped), `USDAnimChannelUtils` (range replace per channel type; scaled times, tangents and weights in `FImportTimes`), `USDAnimImporter`, `USDAnimDialogs` (status color, source range and fit end defaults, the Control Name Map area and header row); `USDAnimControlNameMap` (the session map class, JSON read and write) and the two map functions in `SequencerAnimUSDLibrary`; the mirrored-frame split (7.7) in `USDAnimChannelUtils`, used by the importer's baked controls and components. Tests: channel cases in `Plugins.SequencerAnimUSD.Import.InsertKeys` (range replace with its boundary keys; scaled times, tangents and weights evaluated against the source); new `Plugins.SequencerAnimUSD.Import.ControlMap` (a swap with both entries, one entry that skips the file's own control, a target not on the rig, an entry the file doesn't have, a name in another case, the filter with a swap, the preview statuses) and `.Import.ControlMapFiles` (a map saved to JSON and loaded back, a hand-written file with only `map`, files with errors: not JSON, no `map`, another `type`, a newer version, non-string values; the library functions), `.Import.Replace` (keys before, in and after the range, a control the filter leaves out untouched, the end key, space switches, the section growing, attach sections taken out, and kept with attachments off; constraint and channel cases in `.Import.InsertKeys`) and `.Import.SourceRange` (a sub-range with Insert and onto a created section, Fit into twice the length, At Selection Range); new `.Import.MirroredFrames` (the split alone: frames mirrored on one axis and on three, a mirrored local value; a BasicControls Box whose offset is mirrored on Z, keyed from baked data with positive scale and its own rotation; an actor root keyed with scale (1, 1, -1), keyed from baked data with those signs).
9. **Review feedback, second part (revision 5, written, untested):** `Merge` = Additive and `MergeWeight` (7.5). Files: `USDAnimOptions.h` (`EUSDAnimImportMerge::Additive`, `MergeWeight` with its edit condition and slider range), `USDAnimChannelUtils` (the blend per curve type: key times, values, slopes, interpolation, steps, the rotation turn; discrete channels), `USDAnimImporter` (the Replace sites taking Additive too; in a blending merge spaces, constraints, attach sections and section weights kept, the new baked fallback reason, and the blend after the baked keys; preview statuses and the note), `skills.py`. The dialog shows `MergeWeight` under Merge through the details view. Tests: new `Plugins.SequencerAnimUSD.Import.BlendKeys` (channel cases checked against both curves evaluated at and between keys: weighted Replace, Additive, a step, linear and constant segments, weight 1 giving Replace's keys, weight 0, the rotation turn, discrete channels) and `Plugins.SequencerAnimUSD.Import.Additive` (a BasicControls rig with keys and a file with another motion, imported with Additive and with Replace at 0.5 over a range: keys after the range unmoved, the end key, a file space switch blending from baked data, a target space switch kept, a file constraint not created, the preview statuses; an actor root where Import Relative makes no difference to Additive; a masked control, attach sections kept, a component that can't blend).
10. **Relative anchor (revision 6, done and tested):** `RelativeAnchor` and `bRelativeToSelectedControl` (7.5). Files: `USDAnimOptions.h` (the two options); `USDAnimChannelUtils` (the location rewrite: three curves summed with a rotation and an offset over a range, with the blend's sampling, interpolation and step rules, and a created section's extrapolation); `USDAnimImporter` (the anchor and its pose at T next to `CaptureRelativeStarts`, the file anchor from the baked rig, M and each control's rule in the control plan, the rewrite after the keys are written, M in `KeyBakedControls`, preview details and warnings); `skills.py` (the options, and the World-space gotcha). Tests: channel cases, new `Plugins.SequencerAnimUSD.Import.MoveKeys` (the rewritten curves checked against the three source curves moved, at and between keys: a turn, a tilt, a step, linear and constant segments, different key times on each channel, a one-term sum keeping its keys, the yaw add, a created section's extrapolation), and new `Plugins.SequencerAnimUSD.Import.RelativeAnchor` (BasicControls: a file whose MainSRT walks along X, imported onto a MainSRT turned 90 degrees and moved, with MainSRT as the anchor: its location keys go along Y from where it stands and its yaw turns, and Box keeps the file's keys; Box as the anchor, so MainSRT moves to put Box where it was; `bRelativeToSelectedControl` with two selected controls; a space switch to World keyed from baked data and moved, on Box (MainSRT has no space to switch to: World is already its parent, and every bone follows it); a target Box in World through the range, keyed from baked data and moved; a target constraint holding MainSRT through the Insert gap, whose keys there stay as the file's; a tilted anchor keyed from baked data; a tilted anchor imported without Sequencer open, which isn't relative; importing at the export start onto the exported pose keeping every key; Additive turning the change; the not-relative warnings; the preview details). Also in CL 60298056: `UControlRigSequencerEditorLibrary`'s Transform and TransformNoScale setters set the value with Euler flip fixing, so the Euler angle the track keys is the limited rotation, wound to the nearest of the previous angle.
