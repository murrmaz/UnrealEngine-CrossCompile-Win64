// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class NaniteUtilities : ModuleRules
{
	public NaniteUtilities(ReadOnlyTargetRules Target) : base(Target)
	{
		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
				"RenderAssets", // FMeshBuildVertexData (Components.h, included by LerpVert.h), LogStaticMesh (RenderAssetsLogs.h)
			}
		);

		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"ImageCore",
				"GeometryCore",
			}
		);
	}
}
