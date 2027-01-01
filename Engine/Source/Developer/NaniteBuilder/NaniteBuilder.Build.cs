// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
    // Builds Nanite data. It must not link Engine, so that programs without Engine can build Nanite meshes.
    [SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
    public class NaniteBuilder : ModuleRules
	{
		public NaniteBuilder(ReadOnlyTargetRules Target) : base(Target)
		{
			CppCompileWarningSettings.UnsafeTypeCastWarningLevel = WarningLevel.Error;

			// Tests/ belongs to the tests module only
			bForceIncludeTestsFolder = false;

			// FMeshDataSectionArray and FCurveIndex in the build input (Nanite/NaniteMeshDataSection.h, included by NaniteBuilder.h)
			PublicDependencyModuleNames.Add("MeshBuild");

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"CoreUObject",
					"GeometryCore",
					"ImageCore",
					"RenderAssets", // FMeshBuildVertexData (Components.h), FMeshNaniteSettings, FNaniteAssemblyNode, LogStaticMesh (RenderAssetsLogs.h)
					"RenderCooker", // FTextureBuildData, to read the source image of a displacement map (NaniteDisplace.cpp)
					"RenderCore",
					"NaniteUtilities",
					"QuadricMeshReduction"
				}
			);

			PrivateIncludePathModuleNames.Add("MeshUtilitiesCommon");
			AddEngineThirdPartyPrivateStaticDependencies(Target, "metis");
			AddEngineThirdPartyPrivateStaticDependencies(Target, "MikkTSpace");
			AddEngineThirdPartyPrivateStaticDependencies(Target, "Embree");
		}
	}
}
