// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.IO;

// Only the editor and its programs reduce meshes. Without Game, the tests build as editor code, apart from the tests of modules
// that run in a cooker without this module (MeshBuild)
[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
public class MeshReductionInterface : ModuleRules
{
	public MeshReductionInterface(ReadOnlyTargetRules Target) : base(Target)
	{
		// Tests/ belongs to the tests module only
		bForceIncludeTestsFolder = false;

		PrivateDependencyModuleNames.Add("Core");
		PrivateDependencyModuleNames.Add("CoreUObject");

		// IMeshReduction.h, IMeshReductionModule.h and IMeshReductionManagerModule.h, which this module and the includers of
		// IMeshReductionInterfaces.h use. Headers only: nothing here calls into MeshBuild, so it is no link dependency
		PublicIncludePathModuleNames.Add("MeshBuild");

		// MeshMerge/MeshProxySettings.h, for FMergeCompleteData in IMeshReductionInterfaces.h. Headers only: this module's own code
		// doesn't use Engine
		PublicIncludePathModuleNames.Add("Engine");
    }
}
