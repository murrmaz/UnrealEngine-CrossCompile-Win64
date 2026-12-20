// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class ChaosRigidAssetNodes : ModuleRules
{
	public ChaosRigidAssetNodes(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;
		
		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"Engine",
				"DataflowCore",
				"DataflowEngine",
				"DataflowEnginePlugin",
				"DataflowNodes",
				"InteractiveToolsFramework",
				"GeometryCore",
				"DynamicMesh",
				"ChaosRigidAssetEngine"
			}
		);
		
		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"CoreUObject",
			}
		);

		SetupModulePhysicsSupport(Target);

		if (Target.bBuildEditor)
		{
			PrivateIncludePathModuleNames.AddRange([
				"AssetTools",
				"PhysicsAssetEditor",
			]);

			// the terminal node opens the physics asset editor on double click
			PrivateDependencyModuleNames.Add("UnrealEd");
		}

		bAllowUETypesInNamespaces = true;
	}
}
