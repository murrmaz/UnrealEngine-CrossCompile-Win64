// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;

[SupportedTargetTypes(TargetType.Editor, TargetType.Program)]
public class CurveEditor : ModuleRules
{
	public CurveEditor(ReadOnlyTargetRules Target) : base(Target)
	{
		// FModifyCurveObjectDetector subscribes to FCoreUObjectDelegates::OnObjectModified,
		// which can broadcast inside AutoRTFM transactions.
		AutoRTFM.DefaultMode = AutoRTFMMode.Enabled;

		PrivateDependencyModuleNames.AddRange(
			new string[] {
                "ApplicationCore",
                "AppFramework",
                "Core",
				"CoreUObject",
				"EditorFramework",
				"Engine",
                "InputCore",
				"PropertyEditor",
				"Slate",
				"SlateCore",
				"TimeManagement",
				"UMG",
				"ToolMenus",
				"TraceLog"
			}
		);

        PublicDependencyModuleNames.AddRange(
	        new string[]
	        {
		        "Curves",
		        "SequencerWidgets"
	        }
	    );
	}
}
