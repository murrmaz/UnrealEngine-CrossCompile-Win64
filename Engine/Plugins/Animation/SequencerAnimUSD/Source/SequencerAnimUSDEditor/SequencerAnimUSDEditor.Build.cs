// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	public class SequencerAnimUSDEditor : ModuleRules
	{
		public SequencerAnimUSDEditor(ReadOnlyTargetRules Target) : base(Target)
		{
			PublicDependencyModuleNames.AddRange(
				new string[]
				{
					"AnimationCore",
					"AsyncFunctionResult",
					"ControlRig",
					"Core",
					"CoreUObject",
					"CurveEditor",
					"Engine",
					"MovieScene",
					"SequencerAnimUSDCodec",
					"ToolsetCore",
				}
			);

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"Constraints",
					"ControlRigEditor",
					"DesktopPlatform",
					"InputCore",
					"Json",
					"LevelSequence",
					"LevelSequenceEditor",
					"MovieSceneTools",
					"MovieSceneTracks",
					"Projects",
					"PropertyEditor",
					"RigVM",
					"Sequencer",
					"SequencerScripting",
					"Slate",
					"SlateCore",
					"UnrealEd",
					"UnrealUSDWrapper",
					"USDClasses",
					"USDUtilities",
				}
			);

			UnrealUSDWrapper.CheckAndSetupUsdSdk(Target, this);
		}
	}
}
