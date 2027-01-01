// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.IO;

public class MeshUtilities : ModuleRules
{
	public MeshUtilities(ReadOnlyTargetRules Target) : base(Target)
	{
        PublicDependencyModuleNames.AddRange(
            new string[] {
				"MaterialUtilities",

			}
        );

		PrivateDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"CoreUObject",
				"Engine",
				"RawMesh",
				"RenderCore", // For FPackedNormal
				"SlateCore",
				"Slate",
				"MeshBoneReduction",
				"EditorFramework",
				"UnrealEd",
				"RHI",
				"HierarchicalLODUtilities",
				"Landscape",
				"LevelEditor",
				"PropertyEditor",
				
                "GraphColor",
                "MeshUtilitiesCommon",
                "MeshDescription",
				"StaticMeshDescription",
				"ToolMenus",
				"MeshUtilitiesEngine",
				"SkeletalMeshUtilitiesCommon",
				"ClothingSystemRuntimeCommon",
				"Persona",
				"MeshBuild", // CacheOptimizeIndexBuffer, GetBuildVersionString
				"MeshBuilder", // FSkeletalMeshLODBuildContext
				"RenderAssets", // FMeshNaniteSettings (SkeletalMeshLODBuildContext.h)
				"ClothingSystemRuntimeInterface", // UClothingAssetBase (SkeletalMeshLODBuildContext.h)
			}
		);

        PublicIncludePathModuleNames.AddRange(
            new string[] {
                "MeshMergeUtilities",
                "MeshBuild", // FOverlappingThresholds, FSkeletalMeshBuildOptions (MeshUtilities.h)
            }
        );

        PrivateIncludePathModuleNames.AddRange(
          new string[] {
				"AnimationBlueprintEditor",
				"AnimationEditor",
                "MaterialBaking",
				"NaniteBuilder", // Nanite::IBuilderModule (SkeletalMeshLODBuildContext.h)
				"SkeletalMeshEditor",
          }
      );

        DynamicallyLoadedModuleNames.AddRange(
            new string[] {
				"AnimationBlueprintEditor",
				"AnimationEditor",
                "MeshMergeUtilities",
                "MaterialBaking",
				"SkeletalMeshEditor",
            }
        );

        AddEngineThirdPartyPrivateStaticDependencies(Target, "QuadricMeshReduction");
        AddEngineThirdPartyPrivateStaticDependencies(Target, "MikkTSpace");
		AddEngineThirdPartyPrivateStaticDependencies(Target, "Embree");
	}
}
