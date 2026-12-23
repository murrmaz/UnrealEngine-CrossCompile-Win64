// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

// The mesh build without Engine, for static and skinned meshes: the mesh builder interface (MeshBuilder implements it),
// the mesh reduction interface, the static mesh LOD group settings each target platform reads from its config, the
// derived data key inputs, the index buffer cache optimization, the mesh sections the Nanite builder reads
// (FMeshDataSectionArray), and the editor-only Nanite build output (FStaticMeshNaniteBuildData, the FNaniteMeshDataStats
// byte breakdown). Engine links it wherever editor-only data is built (its mesh build paths are WITH_EDITORONLY_DATA),
// and the target platform settings modules link it when they compile against Engine. It has no target limit of its own:
// games reach its headers through MeshBuilder's public include path (for example UnrealClient via
// ChaosDeformableBaseEngine), and its code needs only Core, CoreUObject, RenderAssets, TargetPlatform, the mesh
// description modules and the two triangle order libraries (and the derived data cache in editor builds). Those have
// libraries for Win64, Mac and Unix only; Engine links this module only where editor-only data is built.
public class MeshBuild : ModuleRules
{
	public MeshBuild(ReadOnlyTargetRules Target) : base(Target)
	{
		// Tests/ belongs to the tests module only
		bForceIncludeTestsFolder = false;

		PublicDependencyModuleNames.AddRange([
			"Core",
			"MeshDescription", // MeshTypes.h (Streaming/UVChannelDensity.h), FPolygonGroupID (IMeshReduction.h)
			"RenderAssets", // FMeshReductionSettings and MAX_STATIC_MESH_LODS (StaticMeshLODGroup.h), FCacheKeyProxy (StaticMeshNaniteBuildData.h)
		]);

		PrivateDependencyModuleNames.AddRange([
			"CoreUObject",
			"StaticMeshDescription", // FStaticMeshAttributes (UVChannelDensity.cpp)
			"TargetPlatform", // ITargetPlatformSettings::GetConfigSystem (StaticMeshLODGroup.cpp)
		]);

		if (Target.bBuildEditor)
		{
			// Streaming page loads from the cache (StaticMeshNaniteBuildData.cpp, WITH_EDITOR)
			PrivateDependencyModuleNames.Add("DerivedDataCache");
		}

		// CacheOptimizeIndexBuffer (IndexBufferOptimization.cpp)
		AddEngineThirdPartyPrivateStaticDependencies(Target, "nvTriStrip", "ForsythTriOptimizer");
	}
}
