// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

[SupportedPlatforms(UnrealPlatformClass.Desktop)]
[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
[FileSetWatch("ShaderCacheCode", "Public/**/*.h", "Public/**/*.inl", "Internal/**/*.h", "Private/*.cpp", "Private/Materials/*.h", "Private/Materials/*.cpp", "Private/Materials/Translation/*.h", "Private/Materials/Translation/*.cpp", "Private/MIR/*.h", "Private/MIR/*.cpp", "Private/Shader/*.cpp")]
public class MaterialBuild : ModuleRules
{
	public MaterialBuild(ReadOnlyTargetRules Target) : base(Target)
	{
		if (!Target.bBuildWithEditorOnlyData)
		{
			throw new BuildException($"Unable to instantiate {Name} module for non-editor-only-data targets.");
		}

		// Tests/ belongs to the tests module only: it declares a test texture UCLASS that must not register in MaterialBuild
		bForceIncludeTestsFolder = false;

		// Without Server in SupportedTargetTypes the default would be Uninstrumented, and an uninstrumented
		// module cannot bind transactionally-safe delegates such as FCoreUObjectDelegates::OnObjectModified
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;

		PublicDependencyModuleNames.AddRange([
			"Core",
			"CoreUObject",
			"EngineCore",
			"RHI",
			"RenderCore",
			"RenderAssets",
			"ShaderCompiling",
		]);

		PrivateDependencyModuleNames.AddRange([
			"AssetRegistry",
			"Curves",
			"DerivedDataCache",
			"MaterialShaderQualitySettings",
			"RenderScene",
			"TargetPlatform",
		]);

		// Loaded by name; only its virtual interface is called.
		PrivateIncludePathModuleNames.Add("DirectoryWatcher");
	}

	// The tests compile shaders, in the process Tests/MaterialBuildTestSetup.cpp starts
	public override void PrepareModuleForImplicitTests(TestModuleRules TestModule)
	{
		TestModule.PrivateDependencyModuleNames.AddRange([
			"ApplicationCore",
			"MainLoop",
			"RenderScene",
			"ShaderFormatD3D",
			"ShaderPreprocessor",
		]);

		// The global shader map is compiled for the running target platform
		if (Target.bCompileAgainstEditor && Target.Platform.IsInGroup(UnrealPlatformGroup.Windows))
		{
			TestModule.PrivateDependencyModuleNames.Add("WindowsTargetPlatform");
		}
	}
}
