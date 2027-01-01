// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

// Cooks rendering resources. Plugs itself into the cook steps of the Cooker module when it is loaded.
[SupportedPlatforms(UnrealPlatformClass.Desktop)]
[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
public class RenderCooker : ModuleRules
{
	public RenderCooker(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange([
			"Core",
			"CoreUObject",
			"RenderAssets",
		]);

		if (Target.bBuildWithEditorOnlyData)
		{
			PublicDependencyModuleNames.Add("MaterialBuild");
		}

		PrivateDependencyModuleNames.AddRange([
			"AssetRegistry",
			"BuildSettings",
			"Cooker",
			"CookOnTheFly",
			"CookOnTheFlyNetServer",
			"Curves",
			"DerivedDataCache",
			"DeveloperSettings",
			"DeveloperToolSettings",
			"EngineCore",
			"ImageCore",
			"IoStoreUtilities",
			"Json",
			"MainLoop",
			"MeshBuild", // The static mesh LOD settings, and the partial that holds the source data of a loaded mesh
			"Projects",
			"RenderCore",
			"RenderScene",
			"RHI",
			"SandboxFile",
			"ShaderCompiling",
			"ShaderLibraryBuild",
			"TargetPlatform",
			"TextureBuildUtilities",
			"TextureCompressor",
			"TextureFormat",
			"Zen",
		]);

		// The font build fills FontCore's font face data, which RenderCooker links against directly, and opens the fonts with FreeType
		if (Target.bBuildWithEditorOnlyData)
		{
			PrivateDependencyModuleNames.Add("FontCore");
			if (Target.bCompileFreeType)
			{
				AddEngineThirdPartyPrivateStaticDependencies(Target, "FreeType2");
			}
		}

		PrivateIncludePathModuleNames.Add("ImageWrapper");
		DynamicallyLoadedModuleNames.Add("ImageWrapper");

		// AutoRTFM needs a closed clone of the ConstructPartial callback for FMaterialInterfaceCookData
		// when a transaction constructs a UMaterialInterface.
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;
	}

	// The tests cook in the process Tests/RenderCookerTestSetup.cpp starts, with the shader and texture formats it builds for and the mesh builder
	public override void PrepareModuleForImplicitTests(TestModuleRules TestModule)
	{
		TestModule.PrivateDependencyModuleNames.AddRange(["ApplicationCore", "MeshBuild", "MeshBuilder", "MeshDescription", "ShaderFormatD3D", "ShaderPreprocessor", "ShaderRuntime", "StaticMeshDescription", "TextureFormatUncompressed", "WindowsTargetPlatform"]);

		// The font build tests run the build inside AutoRTFM transactions
		TestModule.AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;
	}
}
