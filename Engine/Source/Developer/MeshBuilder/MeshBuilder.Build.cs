// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	// The mesh builder module (IMeshBuilderModule) and the static and skeletal mesh builders. Programs without Engine use it to
	// build static meshes, so the static mesh builder's files must not include Engine headers. The module's tests and cookers
	// without Engine compile them that way and enforce it. The skeletal mesh builder needs Engine, for the skeletal mesh render
	// data, and is compiled only with Engine. The module builds from editor-only data, so games only use its headers.
	[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
	public class MeshBuilder : ModuleRules
	{
		public MeshBuilder(ReadOnlyTargetRules Target) : base(Target)
		{
			// Tests/ belongs to the tests module only
			bForceIncludeTestsFolder = false;

			PublicDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"MeshBuild", // IEditorMeshBuilderProvider (IMeshBuilderModule.h)
					"MeshUtilitiesCommon",
					"RenderAssets", // FStaticMeshRenderData, FStaticMeshLODResources, FStaticMeshSection, FMeshReductionSettings
					"TargetPlatform", // ITargetPlatform (IMeshBuilderModule.h)
				}
			);

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"CoreUObject",
					"DerivedDataCache",
					"MeshDescription",
					"RawMesh",
					"RenderCore",
					"RHI", // FRayTracingGeometryInitializer and FRHIResource, which the render data types construct and release inline
					"StaticMeshDescription",
				}
			);

			// The static mesh reduction, for generated and reduced LODs. Without it, those LODs would be copies of their base LOD.
			DynamicallyLoadedModuleNames.AddRange(
				new string[]
				{
					"MeshReductionInterface", // IMeshReductionManagerModule, which loads the reduction modules
					"QuadricMeshReduction",
				}
			);

			// The builder of Nanite meshes, loaded when this module starts. It links RenderCooker, whose classes must be registered
			// before the CoreUObject module starts, so a program without Engine must list RenderCooker in its target.
			PrivateIncludePathModuleNames.Add("NaniteBuilder");
			DynamicallyLoadedModuleNames.Add("NaniteBuilder");

			// The skeletal mesh builder and the modules that link Engine. Without them, the module reports an error for what it can't build.
			if (Target.bCompileAgainstEngine)
			{
				PrivateDependencyModuleNames.AddRange(
					new string[]
					{
						"ClothingSystemRuntimeCommon",
						"ClothingSystemRuntimeInterface",
						"ClothingSystemRuntimeNv",
						"Engine",
						"MeshBoneReduction",
						"SkeletalMeshDescription",
						"SkeletalMeshUtilitiesCommon",
					}
				);

				// The build of a skeletal mesh from import data. MeshUtilities links this module, so it is only loaded by name.
				PrivateIncludePathModuleNames.Add("MeshUtilities");
				DynamicallyLoadedModuleNames.Add("MeshUtilities");
			}
		}

		// The tests build for the Windows target platform, in the process Tests/MeshBuilderTestSetup.cpp starts, and convert skeletal mesh import data to mesh descriptions
		public override void PrepareModuleForImplicitTests(TestModuleRules TestModule)
		{
			TestModule.PrivateDependencyModuleNames.AddRange(["ApplicationCore", "MainLoop", "RenderCooker", "SkeletalMeshDescription", "WindowsTargetPlatform"]);
		}
	}
}
