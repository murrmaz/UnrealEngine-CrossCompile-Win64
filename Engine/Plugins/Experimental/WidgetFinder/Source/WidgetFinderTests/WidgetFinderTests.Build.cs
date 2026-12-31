// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class WidgetFinderTests : ModuleRules
{
	public WidgetFinderTests(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PrivateDependencyModuleNames.AddRange(new[]
		{
			"Core",
			"CoreUObject",
			"CQTest",
			// The tooltip tests build documentation tooltips.
			"Documentation",
			"Engine",
			"InputCore",
			"Json",
			// The live state tests end a loading screen.
			"MoviePlayer",
			"Slate",
			"SlateCore",
			"WidgetFinder",
			// The identity tests build and compile Widget Blueprints.
			"BlueprintGraph",
			"UMG",
			"UMGEditor",
			"UnrealEd",
			// The window tests draw a virtual window with a widget renderer, released through BeginCleanup.
			"RenderCore",
		});
	}
}
