// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	public class StaticMeshDescription : ModuleRules
	{
		public StaticMeshDescription(ReadOnlyTargetRules Target) : base(Target)
		{
			PublicDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"CoreUObject",
					"MeshDescription"
				}
			);

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"MeshUtilitiesCommon",
					"RawMesh",
				}
			);

			if (Target.bBuildEditor == true)
			{
				PrivateIncludePathModuleNames.AddRange(
					new string[]
					{
						"GeometryProcessingInterfaces"
					}
				);

				// GeometryProcessingInterfaces links Engine, so a target without Engine (a cooker or test program that reaches this
				// module through RenderAssets) doesn't build it. The module is optional here: auto UVs are skipped when it isn't loaded.
				if (Target.bCompileAgainstEngine)
				{
					DynamicallyLoadedModuleNames.AddRange(
						new string[]
						{
							"GeometryProcessingInterfaces"
						}
					);
				}
			}

			AddEngineThirdPartyPrivateStaticDependencies(Target, "MikkTSpace");
		}
	}
}
