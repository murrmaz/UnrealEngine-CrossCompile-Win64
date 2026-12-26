# MeshBuild

The mesh build without Engine, for the editor and for cookers that don't link Engine. It covers static meshes now and
skinned meshes later: the skeletal mesh builder moves here the same way as the static one.

## What it holds
- `FStaticMeshSourceModel` (Public/Engine/StaticMeshSourceData.h) and `FStaticMeshEditorData` (StaticMeshEditorData.h,
  editor-only data): the source models a static mesh is built from, and the UStaticMesh partial that holds them with the
  functions that read and write them and their mesh descriptions. Both keep their /Script/Engine paths and their include
  paths from Engine; Engine links this module publicly where editor-only data is built, so the modules that include
  them under WITH_EDITOR or WITH_EDITORONLY_DATA reach them through Engine. The source model's bulk data class,
  `UStaticMeshDescriptionBulkData`, and its build settings, `FMeshBuildSettings`, are in RenderAssets, because cooked
  meshes and games name them. Tests/StaticMeshSourceModelTests.cpp covers them.
- `UE::StaticMesh::PutMeshDescriptionCacheRecord` (StaticMeshDescriptionCache.h, editor only): the content-addressed
  cache record of a source model's committed mesh description, and the r.StaticMesh.PutMeshDescriptionInDDC console
  variable that turns it on.
- `IEditorMeshBuilderProvider` (Public/Editor): the interface Engine calls to build mesh render data. MeshBuilder
  implements it and registers it when it starts; `GetEditorMeshBuilderProvider` loads MeshBuilder by name if no
  provider is set.
- `UE::MeshBuild::SerializeReductionSettingsForDDC` and `SerializeRayTracingProxySettingsForDDC`
  (StaticMeshBuildDDCKey.h): the reduction and ray tracing proxy settings' parts of the static mesh derived data key.
  Tests/StaticMeshBuildDDCKeyTests.cpp pins their bytes.
- The console variables and cook stats the static mesh build and its key read, and
  `UE::MeshBuild::FNaniteBuildSettings` (StaticMeshBuildGlobals.h). Only builds with editor-only data link this
  module, so only they register these console variables. Tests/StaticMeshBuildHelpersTests.cpp covers
  `FNaniteBuildSettings`.
- The static mesh cache record layout: the Nanite record's bucket and value ids (StaticMeshNaniteCacheIds.h; Engine's
  StaticMeshNaniteDataCache.h makes its key), and the per-LOD render buffer record (StaticMeshLODCache.h).
- `UE::MeshBuild::FMaterialSlotNames` (MaterialSlotNames.h): unique, non-empty material slot names, for static
  and skeletal mesh material slots. Tests/StaticMeshBuildHelpersTests.cpp pins them.
- `UE::MeshBuild::GetBuildVersionString` (StaticMeshBuildVersion.h): the static mesh build version in every static
  mesh derived data key. Tests/StaticMeshBuildVersionTests.cpp pins it.
- `BuildOptimizationThirdParty::CacheOptimizeIndexBuffer` (IndexBufferOptimization.h): the post-transform cache order
  of static and skeletal mesh index buffers, and the r.TriangleOrderOptimization console variable that picks it.
- `FUVDensityAccumulator` and `FUVDensityAccumulatorSourceMesh` (Internal/Streaming/UVChannelDensity.h): the UV
  channel densities that static and skinned mesh builds store for texture streaming. Tests/UVChannelDensityTests.cpp
  pins them for two squares.
- `IMeshReduction` (IMeshReduction.h) and `IMeshReductionManagerModule`: the mesh reduction interface and the module
  that selects one. The MeshReductionInterface module implements the manager. `UE::MeshBuild::FindStaticMeshReduction`
  returns the static mesh reduction, or null when that module isn't in the program, which makes reduction inactive.
- `FOverlappingThresholds` and the `PointsEqual`, `NormalsEqual` and `UVsEqual` helpers (MeshBuild.h).
- `Nanite::CorrectFallbackSettings` and `Nanite::InheritAssemblySettings` (NaniteHelper.h): the Nanite settings that
  static and skeletal mesh builds use, after the fallback target is resolved and assembly parts inherit their parent's.
  Tests/NaniteHelperTests.cpp pins the inherited settings. `CorrectFallbackSettings` needs the r.Nanite.Builder.*
  console variables, which NaniteBuilder registers when it loads.
- `FStaticMeshLODSettings` and `FStaticMeshLODGroup` (StaticMeshLODGroup.h): the per-group LOD defaults each target
  platform reads from [StaticMeshLODSettings] in its engine config. Tests/StaticMeshLODGroupTests.cpp pins how entries
  are read; Editor.Meshes.StaticMesh.LODGroupSettings reads them from a platform's config.
- `FStaticMeshNaniteBuildData` and `FStaticMeshNaniteEditorData` (StaticMeshNaniteBuildData.h, editor-only data): a
  static mesh's Nanite build output. It holds the cache state of the streaming pages and the request that loads them
  back, the size estimates, and the byte breakdown that ReadBuildInfo reads from a Nanite cache record.
- `Nanite::FNaniteMeshDataStats` and `FNaniteMeshDataStatsPageClass` (Nanite/NaniteMeshDataStats.h): the byte breakdown
  of a built Nanite mesh. The cache build info and the displaced mesh's cache trailer store it as raw bytes, so
  Tests/NaniteMeshDataStatsTests.cpp pins its layout.
- `Nanite::FMeshDataSectionArray`, `FMeshDataSection`, `EMeshDataSectionFlags` and `FCurveIndex`
  (Nanite/NaniteMeshDataSection.h): the mesh sections and curve ranges the Nanite builder reads. Engine's
  `Nanite::BuildMeshSections` converts static and skeletal mesh sections to them. A section built from a skeletal mesh
  section holds its skinning data behind an opaque pointer, because that type is in Engine.
  Tests/NaniteMeshDataSectionTests.cpp copies and moves sections without it.

## Not here yet
The source model functions that need Engine stay there as UStaticMesh partials: FStaticMeshSourceModelFunctions
(IStaticMeshEditorExtension) and FStaticMeshEngineData's custom LOD, LOD generation and vertex color functions, which
use the default material and MeshUtilities.
The derived data key and the render data cache still take UStaticMesh and FStaticMeshRenderData, which are in Engine.
They move here after those types move to RenderAssets. SerializeNaniteSettingsForDDC (Engine's EngineTypes.h) reads
the displacement textures' source ids, which are in RenderCooker. The static and skeletal mesh builders are still in
MeshBuilder.
IMeshReduction::ReduceSkeletalMesh still takes a USkeletalMesh and an ITargetPlatform, which it only forward-declares.

## Dependencies
Core, CoreUObject, MeshDescription, RenderAssets and StaticMeshDescription (public); RawMesh, TargetPlatform, nvTriStrip
and ForsythTriOptimizer (private); DerivedDataCache (public include path, private dependency in editor builds). It
doesn't depend on Engine or MeshBuilder. Engine depends on it publicly where editor-only data is built; MeshBuilder
depends on it publicly, so game targets that reach MeshBuilder's include path see its headers too.
The target platform settings and controls modules that hold an FStaticMeshLODSettings depend on it where they compile
against Engine.
