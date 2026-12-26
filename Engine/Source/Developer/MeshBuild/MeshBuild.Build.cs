// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

// The mesh build without Engine, for static and skinned meshes: the static mesh source models and the editor data partial
// that holds them (FStaticMeshSourceModel, FStaticMeshEditorData, with the mesh description cache records they write), the
// mesh builder interface (MeshBuilder implements it), the mesh reduction interface, the static mesh LOD group settings each
// target platform reads from its config, the derived data key inputs, the static mesh derived data partial with the build data
// of the cached render data (FStaticMeshDerivedData), the index buffer cache optimization, the mesh sections the Nanite
// builder reads (FMeshDataSectionArray), and the editor-only Nanite build output (FStaticMeshNaniteBuildData, the
// FNaniteMeshDataStats byte breakdown). Engine links it publicly wherever editor-only data is built (its mesh build paths
// are WITH_EDITORONLY_DATA), so the modules that include the source model headers under WITH_EDITOR or
// WITH_EDITORONLY_DATA reach it through Engine, and the target platform settings modules link it when they compile against
// Engine. It has no target limit of its own: games reach its headers through MeshBuilder's public include path (for example
// UnrealClient via ChaosDeformableBaseEngine), and its code needs only Core, CoreUObject, RenderAssets, TargetPlatform, the
// mesh description modules, RawMesh and the two triangle order libraries (and the derived data cache in editor builds).
// Those have libraries for Win64, Mac and Unix only; Engine links this module only where editor-only data is built.
public class MeshBuild : ModuleRules
{
	public MeshBuild(ReadOnlyTargetRules Target) : base(Target)
	{
		// Tests/ belongs to the tests module only
		bForceIncludeTestsFolder = false;

		PublicDependencyModuleNames.AddRange([
			"Core",
			"CoreUObject", // the reflected source model and editor data partial (Engine/StaticMeshSourceData.h, StaticMeshEditorData.h)
			"MeshDescription", // MeshTypes.h (Streaming/UVChannelDensity.h), FPolygonGroupID (IMeshReduction.h)
			"RenderAssets", // FMeshReductionSettings and MAX_STATIC_MESH_LODS (StaticMeshLODGroup.h), FCacheKeyProxy (StaticMeshNaniteBuildData.h), UStaticMesh
			"StaticMeshDescription", // UStaticMeshDescription (Engine/StaticMeshSourceData.h)
		]);

		PrivateDependencyModuleNames.AddRange([
			"RawMesh", // FStaticMeshSourceModel::LoadRawMesh, SaveRawMesh and ConvertRawMesh (WITH_EDITOR)
			"TargetPlatform", // ITargetPlatformSettings::GetConfigSystem (StaticMeshLODGroup.cpp), the LOD group lookups (StaticMeshEditorData.cpp)
		]);

		// DerivedDataCacheKey.h (StaticMeshDescriptionCache.h, WITH_EDITOR)
		PublicIncludePathModuleNames.Add("DerivedDataCache");

		if (Target.bBuildEditor)
		{
			// Streaming page loads from the cache (StaticMeshNaniteBuildData.cpp), the legacy raw mesh conversion and the mesh
			// description cache records (StaticMeshSourceData.cpp, StaticMeshDescriptionCache.cpp), all WITH_EDITOR
			PrivateDependencyModuleNames.Add("DerivedDataCache");
		}

		// CacheOptimizeIndexBuffer (IndexBufferOptimization.cpp)
		AddEngineThirdPartyPrivateStaticDependencies(Target, "nvTriStrip", "ForsythTriOptimizer");
	}

	// The tests create objects, in the process Tests/MeshBuildTestSetup.cpp starts
	public override void PrepareModuleForImplicitTests(TestModuleRules TestModule)
	{
		TestModule.PrivateDependencyModuleNames.AddRange(["ApplicationCore", "MainLoop"]);
	}
}
