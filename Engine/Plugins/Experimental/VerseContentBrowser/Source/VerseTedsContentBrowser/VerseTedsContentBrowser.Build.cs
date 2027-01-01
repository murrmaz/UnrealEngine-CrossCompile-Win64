// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class VerseTedsContentBrowser : ModuleRules
{
	public VerseTedsContentBrowser(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;

		PublicDependencyModuleNames.AddRange(new string[]
		{
			"Core",
			"CoreUObject",
		});

		PrivateDependencyModuleNames.AddRange(new string[]
		{
			"ApplicationCore",
			"AssetDefinition",
			"AssetRegistry",
			"AssetTools",
			"CollectionManager",
			"ContentBrowser",
			"ContentBrowserAssetDataSource",
			"ContentBrowserData",
			"Engine",
			"Entity",
			"InputCore",
			"Projects",
			"Slate",
			"SlateCore",
			"Solaris",
			"SolarisEditor",
			"SourceControl",
			"TedsAssetData",
			"TedsContentBrowser",
			"TedsTableViewer",
			"TedsTypeInfo",
			"TedsVerseEntityFields",
			"TedsVersePathRegistry",
			"ToolMenus",
			"TypedElementFramework",
			"UnrealEd",
			// The Verse Content Browser plugin enables the VerseCodeModel plugin, which holds these four modules
			"VerseCodeModel",
			"VerseCodeModelTextEditor",
			"VerseCodeModelTransactions",
			"VerseCodeModelUtilities",
		});
	}
}
