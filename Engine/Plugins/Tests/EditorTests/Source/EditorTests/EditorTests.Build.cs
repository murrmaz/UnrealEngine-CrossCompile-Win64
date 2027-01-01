// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class EditorTests : ModuleRules
{
	public EditorTests(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				// ... add other public dependencies that you statically link with here ...
			}
		);

		PrivateDependencyModuleNames.AddRange([
			"Projects",
			"ApplicationCore",
			"InputCore",
			"LevelEditor",
			"CoreUObject",
			"RenderCore",
			"Engine",
			"FunctionalTesting",
			"NavigationSystem",
			"Slate",
			"SlateCore",
			"AssetTools",
			"MainFrame",
			"MaterialEditor",
			"JsonUtilitiesEditor",
			"JsonUtilities",
			"Json",
			"Analytics",
			"ContentBrowser",				
			"SourceControl",
			"RHI",
			"BlueprintGraph",
			"AddContentDialog",
			"GraphEditor",
			"DirectoryWatcher",
			"Projects",
			"EditorFramework",
			"EditorViewport",
			"UnrealEd",
			"AudioEditor",
			"AnimGraph",
			"AnimGraphRuntime",
			"ClothingSystemRuntimeInterface", // UClothingAssetBase (SkeletalMeshEngineDataTests.cpp)
			"PhysicsCore",
			"PhysicsUtilities",
			"MeshMergeUtilities",
			"MaterialBaking",
			"MaterialBuild", // FMaterialEmitter (MaterialExpressionEditorModuleTest.cpp)
			"MeshDescription",
			"StaticMeshDescription",
			"MeshBuilder",
			"MeshBuild", // GetEditorMeshBuilderProvider (StaticMeshBuildEventsTests.cpp)
			"MeshPaint",
			"MeshUtilities",
			"RawMesh",
			"AutomationController",
			"Blutility",
			"UMGEditor",
			"UMG",
			"DerivedDataCache",
			"TargetPlatform",
			"EditorStyle"
		]);

		// The static mesh build tests compare a key against the Nanite builder version.
		PrivateIncludePathModuleNames.Add("NaniteBuilder");
	}
}
