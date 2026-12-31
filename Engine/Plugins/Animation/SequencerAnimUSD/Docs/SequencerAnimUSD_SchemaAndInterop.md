# SequencerAnimUSD - Schema and Other USD Tools

Written 2026-11-10 as a review of the format in `SequencerAnimUSD_Design.md`. Nothing here has been tested in another package yet.

Short version: everything another tool can play is standard USD. The custom `sequencerAnim` schemas only hold the Sequencer and Control Rig data that USD has no type for, which import needs to rebuild the sequence exactly.

## Standard USD in the format

| Data | Standard USD |
|---|---|
| Axis, units, timing | Stage metadata: `upAxis` Z, `metersPerUnit` 0.01, `timeCodesPerSecond` = tick resolution, `framesPerSecond` = display rate |
| Actor, component and control motion | `Xform` with `xformOp:transform` samples. Controls use `!resetXformStack!`, so they're in world space |
| Skeleton | `SkelRoot` / `Skeleton` / `SkelAnimation`, written by Epic's converter and baker. Morph targets go in `blendShapeWeights` |
| Float and double keys with tangents | USD's own splines (OpenUSD 25.05+): key times, values, Held/Linear/Curve, slopes, handle widths (our weights), extrapolation |
| Bool, int, enum, space and constraint-active keys | Held time samples |
| Links between prims (layers, constraint and attach parents) | Relationships |
| Header, and per-key tangent and weight modes | `customLayerData` and custom data: standard places, with our header keys and the shared USDCurves `curve:` keys and time header |

## The custom schema

There are 14 API schemas in library `sequencerAnim`, all codeless (no compiled plugin):
- **Identity for matching on import:** `SequenceAPI`, `CharacterAPI`, `ComponentAPI` (binding GUID and name, actor label and class, component).
- **Tags on the baked prims:** `BakedControlsAPI`, `BakedControlAPI` (rig track, control type, the bound component's transform). The baked fallback uses them to turn world transforms back into rig-space keys.
- **Sequencer structure:** `TrackAPI`, `SectionAPI`, `ControlAPI`, `SpaceSwitchAPI`, `ConstraintAPI` + `TargetAPI`, `AttachSectionAPI`, `TimeWarpAPI`, `LayerAPI`.

Why they're custom:
- **USD has nothing for this data:** no tracks, sections, blend types, masks, rig controls, spaces, Unreal constraints, attach rules or time warps. UsdSkel only holds baked joints. Epic's `unreal` plugin has a `ControlRigAPI`, but it only names a rig for the USD Stage importer to bake onto; it holds no keys.
- **Anim layers can't be USD layers.** USD layering takes the strongest value; it doesn't blend additive or override layers with weights. Data merged that way also has no clean path back into Sequencer sections.
- **API schemas rather than new prim types:** the prims keep their standard types (`Xform`, `SkelRoot`, `Scope`), so other tools still play them.
- **Codeless:** Unreal registers our `plugInfo.json` at startup, as DynamicWind does. Other tools can load it to get typed properties and docs. Without it, the schema names are just tags and the data is still ordinary attributes.
- **Our own prefix** avoids clashing with Epic's `unreal` schemas.

### Source curves as Sequencer channels

The source curves could have been more standard. USD 26.03 has single-axis transform ops (`xformOp:translateX`, `rotateX`, `scaleX`), so each control could have been an `Xform` with spline ops. The channels are kept as Sequencer stores them instead, for two reasons:
- They're rig-space values, relative to a parent that changes with spaces and constraints, so without the rig another tool would put them in the wrong place.
- Converting them to USD's axis and rotation conventions would rewrite every value and tangent.

The baked world transforms give other tools the right motion. If editing the curves in another package ever becomes a goal, this is the part to revisit.

## Export to other packages

- **What they get:** the actor and component transforms, the skeleton's joints, and every control as a world-space transform.
- **No mesh is exported** (a non-goal in the design), so the skeleton shows as bones only. To see the character, bring its mesh in separately and point its `skel:animationSource` at our `Anim`. Unreal's USD exporter writes the skeleton with the same function, so the joint names should match.
- **Controls have no geometry,** so most viewports won't draw them. They still appear in the scene tree with animated transforms.
- **Value controls and curves** are plain attributes. Everything under `Sequencer` can be read, but no other tool knows what it means.
- **Needs OpenUSD 25.05 or newer.** The source channels are splines, so older USD can't open the file at all: the `.usda` spline syntax doesn't parse, and `.usdc` is saved in a newer binary version. Accepted in the design doc (risk 1). Versions found (web search, 2026-11):
  - Houdini 21 ships USD 25.05.
  - Maya 2026.2 with USD for Maya 0.33 ships 24.11 by default, and 25.05 if Maya is launched with `-usdVersion 0.25.5`.
  - usdview 25.05 and later plays splines.
  - Blender: not checked.
- **Time codes are Sequencer ticks** (24000 per second by default), which keeps keys exact. Brought in as a sublayer or reference, USD rescales time to the outer stage, so it should play at normal speed. Opened directly, the timeline is in ticks; in usdview, set the step size to ticks per frame (800 at 30 fps).
- **Untested:** none of this has been opened in another package yet. The usdview, Houdini and Maya check is on the test list.

## Import from other packages

- **Not supported yet.** Import needs our header and a root prim with `SequencerAnimSequenceAPI`, so a Maya, Houdini or Blender file is rejected with "The file has no SequencerAnimUSD header". The design's planned later modes (7.9) would cover it:
  - plain splines or samples on standard transforms
  - retargeting from `Skel` / `Anim`
  - applying `Anim` to another rig through its backwards solve
- **Our file edited in another package:**
  - Our data survives only in tools that edit the USD file directly (Houdini LOPs, Maya's USD proxy shape). Tools that convert to their own scene (a Maya import to native nodes, Blender) drop it when they save.
  - Even when it survives, import reads the source keys, so edits to the baked part are ignored.
  - The exception: with Prefer Baked Transforms on, import keys the baked controls and transforms, as long as the tool kept one sample per baked frame. That's untested.
- **Animation made in another package today:** Epic's USD importer (USD Stage / Interchange) already brings in skeleton and transform animation as baked data. That's separate from this plugin.

## Sources

- [Announcing OpenUSD v25.05](https://aousd.org/blog/announcing-openusd-v25-05-key-features-and-improvements/)
- [USD for Maya and 3ds Max updates (AOUSD forum)](https://forum.aousd.org/t/usd-for-maya-and-3ds-max-updates/2646)
- [AYON Maya OpenUSD Workflow](https://help.ayon.app/articles/7468381-ayon-maya-openusd-workflow)
- [CG Channel: Houdini 21 feature list](https://www.cgchannel.com/2025/08/sneak-peek-houdini-21-see-300-features-listed-in-the-video/)
