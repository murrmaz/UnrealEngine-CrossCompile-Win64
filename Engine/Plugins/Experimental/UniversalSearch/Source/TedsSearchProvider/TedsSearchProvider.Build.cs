// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class TedsSearchProvider : ModuleRules
{
	public TedsSearchProvider(ReadOnlyTargetRules Target) : base(Target)
	{
		// Enable truncation warnings in this module
		CppCompileWarningSettings.UnsafeTypeCastWarningLevel = WarningLevel.Warning;

		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;

		if (Target.bBuildEditor)
		{
			PublicIncludePaths.AddRange(new string[] {});
			PrivateIncludePaths.AddRange(new string[] {});

			PublicDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"CoreUObject",
					"Engine",
					"InputCore",
					"TedsQueryStack",
					"TypedElementFramework",
					"UniversalSearch"
				});

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"AssetRegistry",
					"EditorFramework",
					"Projects",
					"TedsActorCompatibility",
					"TedsAssetData",
					"TedsVersePathRegistry",
					"UnrealEd"
				});

			DynamicallyLoadedModuleNames.AddRange(new string[] {});
		}

		ShortName = "TedsUniSearch";
	}
}
