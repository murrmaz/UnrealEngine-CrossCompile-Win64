// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	public class NaniteDisplacedMesh : ModuleRules
	{
		public NaniteDisplacedMesh(ReadOnlyTargetRules Target) : base(Target)
		{
			PublicDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"CoreUObject",
					"Engine",
				}
			);

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"ImageCore",
					"GeometryCore",
					"RenderCore",
					"RHI",
					"SlateCore",
				}
			);

			if (Target.bBuildWithEditorOnlyData)
			{
				// FMeshDataSectionArray (Nanite/NaniteMeshDataSection.h, included by NaniteDisplacedMesh.h with editor-only data)
				PublicIncludePathModuleNames.Add("MeshBuild");
			}

			if (Target.bBuildEditor)
			{
				PrivateDependencyModuleNames.AddRange(
					new string[]
					{
						"AssetTools",
						"DerivedDataCache",
						"ImageCore",
						"MeshBuild", // FStaticMeshLODSettings, FNaniteMeshDataStats (NaniteDisplacedMesh.cpp)
						"MeshBuilder",
						"MeshBuilderCommon",
						"MeshDescription",
						"MeshUtilities",
						"MeshUtilitiesCommon",
						"NaniteUtilities",
						"RawMesh",
						"StaticMeshDescription",
					}
				);

				PrivateIncludePathModuleNames.AddRange([
					"NaniteBuilder",
					"UnrealEd",
				]);
				
				DynamicallyLoadedModuleNames.Add("NaniteBuilder");
			}
		}
	}
}
