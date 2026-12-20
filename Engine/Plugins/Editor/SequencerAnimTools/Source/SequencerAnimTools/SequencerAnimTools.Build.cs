// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

public class SequencerAnimTools: ModuleRules
{
	public SequencerAnimTools (ReadOnlyTargetRules Target) : base(Target)
	{
		// This module enables AutoRTFM for callbacks bound to FBlueprintCoreDelegates::OnScriptException.
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;

		PCHUsage = ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs;
		
		PublicDependencyModuleNames.AddRange(
			new string[]
			{
				"Core",
                "Slate",
                "SlateCore",
				"ControlRig",
				"ControlRigEditor",
				"ToolsetCore"
			}
		);
			
		
		PrivateDependencyModuleNames.AddRange(
			new string[]
			{
				"AnimationGhosting",
				"AppFramework",
				"CoreUObject",
				"Constraints",
				"DeveloperSettings",
				"EditorSubsystem",
				"Engine",
				"InputCore",
				"RenderCore",
				"ToolMenus",
				"UnrealEd",
				"LevelEditor",
				
				"EditorFramework",
                "EditorInteractiveToolsFramework",
                "InteractiveToolsFramework",

                "CurveEditor",
                "MovieScene",
                "MovieSceneTracks",
                "MovieSceneTools",
                "Sequencer",
                "SequencerCore",
                "SequencerWidgets",
				"LevelSequence",
				"LevelSequenceEditor",
				"SequencerScripting",
			}
        );
	}
}
