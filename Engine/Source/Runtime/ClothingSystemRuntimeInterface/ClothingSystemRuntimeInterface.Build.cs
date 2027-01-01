// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class ClothingSystemRuntimeInterface : ModuleRules
{
	public ClothingSystemRuntimeInterface(ReadOnlyTargetRules Target) : base(Target)
	{
		ShortName = "ClothSysRuntimeIntrfc";

        SetupModulePhysicsSupport(Target);

        PublicDependencyModuleNames.AddRange(
            new string[] {
                "Core",
                "CoreUObject"
            }
        );

		PublicIncludePathModuleNames.Add("AnimationCore"); // GPUSkinPublicDefs.h (ClothVertBoneData.h)
		PrivateIncludePathModuleNames.Add("Engine"); // USkeletalMeshComponent (ClothingSimulationInstance.cpp)

		if (Target.bBuildEditor || Target.bCompileAgainstEditor)
		{
			PrivateDependencyModuleNames.Add("Slate");  // For editor notifications
		}
	}
}
