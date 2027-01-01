// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

[SupportedPlatforms(UnrealPlatformClass.Desktop)]
[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
public class Cooker : ModuleRules
{
	public Cooker(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange([
			"AssetRegistry",
			"Core",
			"CoreUObject",
			"IoStoreUtilities",
			"MainLoop",
			"NetworkFileSystem",
			"SandboxFile",
		]);

		PublicIncludePathModuleNames.Add("TargetPlatform");

		PrivateDependencyModuleNames.AddRange([
			"Analytics",
			"AnalyticsET",
			"ApplicationCore",
			"CookMetadata",
			"CookOnTheFly",
			"CookOnTheFlyNetServer",
			"DerivedDataBuildExecutor",
			"DerivedDataCache",
			"DesktopPlatform",
			"DeveloperToolSettings",
			"Json",
			"Localization",
			"Messaging",
			"MessagingCommon",
			"OplogFormat",
			"PakFileUtilities",
			"Projects",
			"Sockets",
			"TargetPlatform",
			"TextureFormat",
			"TraceLog",
			"Zen",
		]);

		// FCookConfigAccessTracker registers a config read callback when the module
		// is loaded, and config reads inside a transaction call it from closed code.
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;
	}

	// The tests cook in the process Tests/CookerTestSetup.cpp starts
	public override void PrepareModuleForImplicitTests(TestModuleRules TestModule)
	{
		TestModule.PrivateDependencyModuleNames.AddRange(["Json", "MainLoop", "TargetPlatform", "WindowsTargetPlatform"]);
	}
}
