// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
    // NaniteBuilder module is an editor module
    public class NaniteBuilder : ModuleRules
	{
		public NaniteBuilder(ReadOnlyTargetRules Target) : base(Target)
		{
			CppCompileWarningSettings.UnsafeTypeCastWarningLevel = WarningLevel.Error;

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"Core",
					"CoreUObject",
					"Engine",
					"GeometryCore",
					"ImageCore",
					"MeshBuild", // FNaniteMeshDataStats (Encode/NaniteEncode.cpp)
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
