---
name: MassRepresentation
purpose: 'Drives the per-LOD visual representation of Mass entities, switching each between spawned actors, instanced static/skinned meshes, or nothing as it moves through LOD bands.'
status: experimental
status_remark: 'experimental MassGameplay plugin; the skinned-mesh (ISKM)/animation path is newer and still settling'
---

## Purpose

A LOD pass scores each entity's significance and a representation pass realizes the chosen `EMassRepresentationType` (HighRes/LowRes actor, `StaticMeshInstance`, `SkinnedMeshInstance`, `None`), selected per LOD via `FMassRepresentationParameters::LODRepresentation[EMassLOD::Max]`. `UMassRepresentationSubsystem` owns the shared visual resources (template actors, static-mesh descriptors, and static-mesh instance batching across MassEngine dynamic ISM groups and ISMCs); a transient `AMassVisualizer` + `UMassVisualizationComponent` is spawned lazily only when actor-hosted components (ISKM or legacy Mass-owned ISMCs) are needed, or eagerly when a subclass overrides `ShouldSpawnVisualizerOnInitialize()`. The actor side is mediated through `MassActors`/`UMassActorSpawnerSubsystem`.

## Status

`UMassVisualizationTrait` is soft-deprecated (editor `DisplayName` "DEPRECATED Visualization"); new content uses `UMassStationaryVisualizationTrait` (immobile agents) or `UMassMovableVisualizationTrait`, which subclass it. A batch of accessors are `UE_DEPRECATED(5.8)` in favor of getters (`GetOrSpawnActorFromTemplate` -> `GetOrRequestSpawnActorFromTemplate`; direct `VisualizationComponent`/`Visualizer`/`RepresentationSubsystem` field access -> `Get*()`); the backing fields were switched to weak pointers so GC can reclaim the visualizer across GameFeature unload / map transitions - hold the weak handle, never cache the raw pointer across frames.

## Usage Notes

- Consumers configure entities via a visualization trait on `UMassEntityConfigAsset`; the subsystem static-mesh API (`AddVisualDescWithISMComponent(s)`) is for systems supplying their own ISM components.
- Visualization fragments are client-only by default; set `bAllowServerSideVisualization` only when the server genuinely needs visual state.
- `UMassRepresentationSubsystem`, `UMassVisualizationComponent`, and `FMassRepresentationSubsystemSharedFragment` are game-thread-only (shared-fragment `GameThreadOnly` + access detectors). Do not touch them from worker-thread processor code.
- Instanced-mesh writes only land between `UMassRepresentationSubsystem::BeginVisualChanges()`/`EndVisualChanges()` (or `UMassVisualizationComponent::BeginVisualChanges()`/`EndVisualChanges()` for ISKM-only callers), through the `FMassLODSignificanceRange::AddBatched*` helpers, and only inside processor execution holding the subsystem ReadWrite. Do not push instance updates to ISMCs directly.
- To stall an actor handoff while assets stream, override `UMassRepresentationActorManagement::IsActorReadyForRepresentation`; the mesh stays visible while it returns false, bounded by `ai.massrepresentation.MaxActorVisualReadinessWaitFrames` (force-enable + warning past the cap). Dedicated-server overrides must short-circuit to true (render signals never fire server-side).
- Processors that depend on `CurrentRepresentation` being finalized must `ExecuteAfter` the `Representation.VisualizationProcessing` group (`UE::Mass::ProcessorGroupNames`), not the broad `Representation` group.

## Testing

`System.Mass.EntityConfig.Validation.VisualizationTraitPerTarget` (MassGameplayTestSuite) builds `UMassVisualizationTrait` per target; `VisualizationTraitAbsentSubsystemClass` and `DistanceVisualizationTraitAbsentSubsystemClass` cover the subsystem check in `UMassVisualizationTrait::ValidateTemplate` and `UMassDistanceVisualizationTrait::ValidateTemplate` (their subclasses inherit it untested) and the Runtime build's fallback to `UMassRepresentationSubsystem`. Everything else is validated end-to-end through crowd/traffic sample content; the actor<->ISM<->ISKM switching state machine and the batched-update path need in-editor/PIE verification with real agents, including an actor<->mesh transition under LOD change.

## Dependencies

- Depends on `Engine`, `RenderCore`, and `RHI` because it constructs and drives `UInstancedStaticMeshComponent`/`UInstancedSkinnedMeshComponent` at runtime; it is not usable in rendering-free cook/tool contexts.
- `AIModule` is listed as a public module dependency in `MassRepresentation.Build.cs`; avoid growing new AIModule/navigation coupling here.
- `EditorFramework`/`UnrealEd` are private and `bBuildEditor`-only (trait validation, `PostEditChangeProperty`); keep editor-only code behind `WITH_EDITOR` rather than splitting a sibling module.

## Adding new code

- A configurable per-agent visual? It belongs on a trait property feeding `FStaticMeshInstanceVisualizationDesc`/`FSkinnedMeshInstanceVisualizationDesc` via the subsystem's `FindOrAdd...Desc`, not a new fragment field. `FMassRepresentationFragment` is deliberately small (its desc handles are asserted `uint16`-sized) - do not widen it casually.
- A new representation kind? It is an `EMassRepresentationType` value plus handling in `UpdateRepresentation` and an entry in `RepresentationTypeColors[]` (a `static_assert` enforces the array covers every enum value). A bare enum addition will not render.
- Custom actor spawn/release/enable/readiness policy? Override a virtual on `UMassRepresentationActorManagement`, set per-archetype via `FMassRepresentationParameters::RepresentationActorManagementClass` - the sanctioned licensee extension point, not per-game branches in the processors.
- Public vs private: types referenced by fragments/traits/downstream processors go in `Public/`; there is no `Internal/`, and implementation helpers stay in `Private/`.

## Deviations

- `FMassISMCSharedData`/`FMassISMCSharedDataMap` are plain C++ (not USTRUCT) with hand-rolled free-list maps and dirty-bit iterators holding raw component pointers. Reason: per-frame instance-batching scratch buffers rebuilt each frame; UObject reflection/GC would add cost they do not need (lifetime is managed explicitly by `UMassRepresentationSubsystem`).
- `FStaticMeshInstanceVisualizationDescHandle` is `alignas(2)` and `static_assert`ed to be exactly `uint16`-sized, trading recycled-handle safety (no serial number) for fragment size; the omission is flagged in a `@todo`.
- `FMassRepresentationParameters::Identical` compares a `Memcmp`-able prefix (bounded by an `offsetof`) plus bitfields by hand. Reason: bitfield padding can hold garbage; the prefix boundary must be maintained when reordering properties.

## Performance Expectations

- The visualization update path runs every frame over potentially thousands of entities, batching transform/custom-float writes into shared buffers. New work here must be batched and allocation-free per entity; per-entity heap allocation or per-entity ISM API calls are the regression this module exists to amortize.

## See also

- `../MassActors` - `FMassActorFragment` / `UMassActorSpawnerSubsystem`, the actor side of representation switching.
- `../MassLOD` - supplies the LOD/significance inputs (`EMassLOD`, `EMassVisibility`) this module selects representation from.
