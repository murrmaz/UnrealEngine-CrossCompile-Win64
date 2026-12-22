// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	// The plugin's automation tests, their fixtures and the preview harness: no other module depends on this one.
	public class RigLogic5Tests : ModuleRules
	{
		public RigLogic5Tests(ReadOnlyTargetRules Target) : base(Target)
		{
			AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;
			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"CoreUObject",
					"Engine",
					"UnrealEd",
					"DeveloperSettings",
					"DerivedDataCache",
					"AnimGraph",
					"BlueprintGraph",
					"AssetRegistry",
					"AssetTools",
					"ContentBrowserData",
					"AsyncFunctionResult",
					"RenderCore",
					"RHI",
					"Projects",
					"PropertyEditor",
					"Slate",
					"SlateCore",
					"InputCore",
					"MessageLog",
					"InterchangeCore",
					"InterchangeEngine",
					"RigLogicLib",
					"RigLogicModule",
					"DNA3Lib",
					"RL5Lib",
					"DNA3ToolsLib",
					"DNA3Module",
					"RL5Module",
					"RL5Developer",
					"DNA3Editor",
					"DNA3Converter"
				}
			);

			PrivateIncludePathModuleNames.Add("TargetPlatform");

			// The local import, render and timing tests' alone: the import factory is an editor module of Win64.
			PrivateDefinitions.Add(Target.bBuildEditor && Target.Platform == UnrealTargetPlatform.Win64 ? "RIGLOGIC5TESTS_WITH_DNA3EDITOR=1" : "RIGLOGIC5TESTS_WITH_DNA3EDITOR=0");
		}
	}
}
