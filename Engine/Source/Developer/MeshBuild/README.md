# MeshBuild

The mesh build without Engine, for the editor and for cookers that don't link Engine. It covers static meshes, and the
import data and imported model of skeletal meshes. MeshBuilder, which builds the render data, depends on it.

## What it holds
- `FStaticMeshSourceModel` (Public/Engine/StaticMeshSourceData.h) and `FStaticMeshEditorData` (StaticMeshEditorData.h,
  editor-only data): the source models a static mesh is built from, and the UStaticMesh partial that holds them with the
  functions that read and write them and their mesh descriptions. Both keep their /Script/Engine paths and their include
  paths from Engine; Engine links this module publicly where editor-only data is built, so the modules that include
  them under WITH_EDITOR or WITH_EDITORONLY_DATA reach them through Engine. The source model's bulk data class,
  `UStaticMeshDescriptionBulkData`, is in RenderAssets, because cooked meshes and games name it.
  Tests/StaticMeshSourceModelTests.cpp covers them.
- `FMeshBuildSettings` (Public/Engine/MeshBuildSettings.h): the settings a source model is built with. It also keeps its
  /Script/Engine path, and Engine/EngineTypes.h includes it where editor-only data is built.
- `FSkeletalMeshImportData` (Rendering/SkeletalMeshLODImporterData.h, editor only): the imported points, wedges, faces,
  bones, influences, morph targets and skin weight profiles of one skeletal mesh LOD, their conversion to and from a mesh
  description, and `FRawSkeletalMeshBulkData`, which stores them in meshes saved before mesh descriptions.
  `SkeletalMeshImportData::ProcessImportMeshInfluences` sorts and normalizes the influences. The build settings the
  conversion reads, `FSkeletalMeshBuildSettings`, are in RenderAssets, because cooked meshes and games name them.
  MeshBuilder's Tests/SkeletalMeshImportDataTests.cpp covers it, because this module's own tests build without editor code.
- `FSkeletalMeshModel` (Rendering/SkeletalMeshModel.h, editor only): the imported model of a skeletal mesh, which its
  render data is built from. It has an `FSkeletalMeshLODModel` (SkeletalMeshLODModel.h) for each LOD, with the sections,
  their `FSoftSkinVertex` vertices (SoftSkinVertex.h) and the imported skin weight profiles
  (SkinWeightProfileImportData.h). SkeletalMeshReductionSourceData.h has the vertex and triangle counts that reduction
  starts from, and reads the source models that old meshes saved instead. MeshBuilder's Tests/SkeletalMeshModelTests.cpp
  covers saving and loading. Engine's SkeletalMeshBuildDataTests.cpp and SoftSkinVertexTests.cpp cover the rest,
  including old versions.
- `UE::StaticMesh::PutMeshDescriptionCacheRecord` (StaticMeshDescriptionCache.h, editor only): the content-addressed
  cache record of a source model's committed mesh description, and the r.StaticMesh.PutMeshDescriptionInDDC console
  variable that turns it on.
- `IEditorMeshBuilderProvider` (Public/Editor): the interface Engine calls to build mesh render data. MeshBuilder
  implements it and registers it when it starts; `GetEditorMeshBuilderProvider` loads MeshBuilder by name if no
  provider is set.
- `FStaticMeshDerivedData` (StaticMeshDerivedData.h, editor-only data): the UStaticMesh partial that caches a static
  mesh's render data through the derived data cache, for the running platform and for the platforms being cooked. The
  key is in Internal/StaticMeshBuild/StaticMeshDerivedDataKey.h and the cache reads, builds and writes are in
  StaticMeshRenderDataCache.cpp. When the mesh is destroyed it waits for the async build and then drops its build data;
  RenderCooker's Tests/StaticMeshTeardownTests.cpp covers that without Engine. It also resolves the section settings and
  the LOD screen sizes, and decides which LODs a cook strips, inlines or streams. MeshBuilder's
  Tests/MeshBuilderWithoutEngineTests.cpp covers those, because the key needs a mesh builder. Without Engine, it also
  makes a loaded mesh ready to cook (StaticMeshLoadForCook.cpp): only the render data of the cook platforms is built, and
  a mesh that Engine's post-load would change logs an error, as does a built section without a valid material slot, whose
  settings the editor would drop. RenderCooker's Tests/StaticMeshCookTests.cpp covers that. Engine's post-load calls the
  same `PrepareSettingsForBuild` and `NeedsExtendedBounds`.
- `FMeshPlatformRenderDataKey` (MeshPlatformRenderDataKey.h, editor only): the derived data key a mesh's render data was
  cached under and the platforms that use it, with the rule that decides whether another platform can use the same render
  data. It doesn't depend on the mesh type. `FStaticMeshRenderDataBuildData` derives from it. MeshBuilder's
  Tests/MeshPlatformRenderDataKeyTests.cpp covers it, because this module's own tests build without editor code.
- `UE::MeshBuild::SerializeReductionSettingsForDDC`, `SerializeRayTracingProxySettingsForDDC` and
  `SerializeNaniteSettingsForDDC` (StaticMeshBuildDDCKey.h): the reduction, ray tracing proxy and Nanite settings'
  parts of the static mesh derived data key. Tests/StaticMeshBuildDDCKeyTests.cpp pins the bytes of the first two.
- The console variables and cook stats the static mesh build and its key read, and
  `UE::MeshBuild::FNaniteBuildSettings` (StaticMeshBuildGlobals.h). Only builds with editor-only data link this
  module, so only they register these console variables. Tests/StaticMeshBuildHelpersTests.cpp covers
  `FNaniteBuildSettings`.
- The static mesh cache record layout: the Nanite record's bucket and value ids (StaticMeshNaniteCacheIds.h) and its key
  (StaticMeshNaniteDataCache.h), and the per-LOD render buffer record (StaticMeshLODCache.h).
- `UE::MeshBuild::FMaterialSlotNames` (MaterialSlotNames.h): unique, non-empty material slot names, for static
  and skeletal mesh material slots. Tests/StaticMeshBuildHelpersTests.cpp pins them.
- `UE::MeshBuild::GetBuildVersionString` (StaticMeshBuildVersion.h): the static mesh build version in every static
  mesh derived data key. With Engine, the MeshUtilities module makes it once when it starts, and MeshBuilder reads it
  from there. Tests/StaticMeshBuildVersionTests.cpp pins it.
- `UE::MeshBuild::SetupRenderMeshDescription` (MeshDescriptionSetup.h): prepares a static mesh's description for the
  render mesh build. It computes the normals, tangents and overlapping corners and generates the lightmap UVs. MeshBuilder
  and Landscape share it. Tests/MeshDescriptionSetupTests.cpp covers it.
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
- `Nanite::DropBulkData` (NaniteHelper.h, editor only): frees the streaming pages of Nanite resources that can fetch
  them again from the derived data cache. Engine's NaniteResourcesTests.cpp covers it.
- `FStaticMeshLODSettings` and `FStaticMeshLODGroup` (StaticMeshLODGroup.h): the per-group LOD defaults each target
  platform reads from [StaticMeshLODSettings] in its engine config. `ITargetPlatformSettings::GetStaticMeshLODSettings`
  returns a platform's settings. With Engine the platform owns them. Tests/StaticMeshLODGroupTests.cpp pins how entries
  are read; Editor.Meshes.StaticMesh.LODGroupSettings reads them from a platform's config.
- `FStaticMeshLODSettingsRegistration` (StaticMeshLODSettingsRegistration.h, without Engine only): owns the LOD settings
  of all target platforms, the running one included, and registers them with the platforms. A program without Engine
  creates one before it loads the first static mesh, and destroys it after all mesh builds have finished.
  Tests/StaticMeshLODSettingsRegistrationTests.cpp pins it.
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
The distance field and mesh card builds are in Engine. The render data caching starts them through
IStaticMeshBuildEditorEvents. They have their own cache entries, so without Engine the cached render data is the same and
the mesh has no distance fields and no mesh cards. The static and skeletal mesh builders are in MeshBuilder. Without Engine,
that module has only the static mesh builder.
IMeshReduction::ReduceSkeletalMesh still takes a USkeletalMesh, an ITargetPlatform and a function that gets the replaced
FSkeletalMeshLODModel. It only forward-declares these types.

## Dependencies
AnimationCore, Core, CoreUObject, MeshDescription, RenderAssets and StaticMeshDescription (public); MeshUtilitiesCommon,
RawMesh, RenderCore, SkeletalMeshDescription, TargetPlatform, TraceLog, nvTriStrip and ForsythTriOptimizer (private); DerivedDataCache (public include
path, private dependency in editor builds); EngineCore and RenderScene (private, in editor builds); DesktopPlatform (private include
path only). It doesn't depend on Engine or MeshBuilder. Engine depends on it publicly where editor-only data is built; MeshBuilder
depends on it publicly, so game targets that reach MeshBuilder's include path see its headers too.
The target platform settings and controls modules that hold an FStaticMeshLODSettings depend on it where they compile
against Engine.
