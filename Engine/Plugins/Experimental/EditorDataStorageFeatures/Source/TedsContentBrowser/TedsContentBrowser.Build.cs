// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class TedsContentBrowser : ModuleRules
{
	public TedsContentBrowser(ReadOnlyTargetRules Target) : base(Target)
	{
		// This module subscribes to FCoreUObjectDelegates::OnAssetLoaded, which can be broadcast inside an AutoRTFM transaction.
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;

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
					"SlateCore",
					"TypedElementFramework"
				});
			
			PrivateDependencyModuleNames.AddRange(
            	new string[]
            	{
		            "AppFramework",
		            "AssetRegistry",
		            "CollectionManager",
		            "Engine",
		            "Slate",
		            "SourceControl",
		            "TedsTableViewer",
		            "ContentBrowser",
		            "ContentBrowserData",
		            "EditorFramework",
		            "EditorViewport",
		            "InputCore",
		            "LevelEditor",
					"TedsAlerts",
		            "TedsAssetData",
		            "ToolMenus",
		            "ToolWidgets",
		            "TedsOperations",
		            "TedsQueryStack",
		            "TypedElementRuntime",
		            "UnrealEd"
            	});
			
			DynamicallyLoadedModuleNames.AddRange(new string[] {});
		}
	}
}
