// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

// The assets that game and render code share: textures and what streams them, the static mesh vertex and index buffers, and
// the skeletal mesh bone maps and index, skin weight, cloth, duplicated vertex, half edge, vertex attribute and morph target buffers.
[FileSetWatch("ShaderCacheCode", "Public/Shader/**/*.h", "Public/Shader/**/*.inl", "Internal/Shader/**/*.h", "Private/Shader/**/*.cpp")]
[FileSetWatch("ShaderCacheCode", "Private/Materials/**/*.h", "Private/Materials/**/*.cpp")]
[FileSetWatch("ShaderCacheCode", "Internal/Materials/**/*.h")]
[FileSetWatch("ShaderCacheCode", "Public/MaterialShared.h")]
[FileSetWatch("ShaderCacheCode", "Public/MaterialShaderType.h")]
[FileSetWatch("ShaderCacheCode", "Public/MeshMaterialShaderType.h")]
[FileSetWatch("ShaderCacheCode", "Public/Rendering/SubstrateMaterialShared.h")]
public class RenderAssets : ModuleRules
{
	public RenderAssets(ReadOnlyTargetRules Target) : base(Target)
	{
		// Tests/ belongs to the tests module only: its low-level tests compile to nothing elsewhere, and its copy of the
		// ScriptPackage test types must not register beside the ones in Private/ScriptPackageTestTypes.h
		bForceIncludeTestsFolder = false;

		PublicDependencyModuleNames.AddRange([
			"AnimationCore", // FBoneIndexType (ReferenceSkeleton.h) and the bone influence limits (GPUSkinPublicDefs.h)
			"Core",
			"CoreUObject",
			"Curves",
			"EngineCore",
			"FontCore",
			"RHI",
			"RenderCore",
			"ImageCore",
			"MaterialShaderQualitySettings",
			"MeshDescription", // UMeshDescriptionBaseBulkData (Engine/StaticMeshDescriptionBulkData.h)
		]);

		PrivateDependencyModuleNames.AddRange([
			"Json",
			"MainLoop",
			"ShaderCompiling",
			"StaticMeshDescription",
			"TraceLog",
		]);

		PublicIncludePathModuleNames.AddRange([
			"Shaders",
		]);

		PrivateIncludePathModuleNames.AddRange([
			"DerivedDataCache",
			"ImageWrapper",
			"Shaders",
			"TargetPlatform",
			"TextureFormat",
		]);

		if (Target.bBuildEditor)
		{
			PrivateDependencyModuleNames.Add("DerivedDataCache");
		}

		if (Target.bBuildEditor == false && Target.Configuration != UnrealTargetConfiguration.Shipping)
		{
			PublicDefinitions.Add("WITH_ODSC=1");
		}
		else
		{
			PublicDefinitions.Add("WITH_ODSC=0");
		}
	}

	// The tests create objects, in the process Tests/RenderAssetsTestSetup.cpp starts
	public override void PrepareModuleForImplicitTests(TestModuleRules TestModule)
	{
		TestModule.PrivateDependencyModuleNames.AddRange(["ApplicationCore", "MainLoop"]);
	}
}
