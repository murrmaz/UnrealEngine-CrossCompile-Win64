// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

namespace UnrealBuildTool.Rules
{
	public class SequencerAnimUSDCodec : ModuleRules
	{
		public SequencerAnimUSDCodec(ReadOnlyTargetRules Target) : base(Target)
		{
			// pxr needs RTTI. Classes deriving from engine types (UObjects, Slate widgets, automation tests) go in SequencerAnimUSDEditor:
			// clang can't link their typeinfo here, because the engine is built without RTTI
			bUseRTTI = true;

			// The C++ tests build on Windows only: with RTTI on, clang needs typeinfo for FAutomationTestBase, which Core, built without
			// RTTI, never emits
			PrivateDefinitions.Add("WITH_SEQUENCERANIMUSDCODEC_TESTS=" + (Target.Platform == UnrealTargetPlatform.Win64 ? "1" : "0"));

			if (Target.Platform == UnrealTargetPlatform.Linux)
			{
				// The USD Python bindings resolve their CPython symbols at load time, from the interpreter the Python plugin loads
				bIgnoreUnresolvedSymbols = true;
			}

			PublicDependencyModuleNames.AddRange(
				new string[]
				{
					"AnimationCore",
					"ControlRig",
					"Core",
					"CoreUObject",
					"Engine",
					"MovieScene",
					"UnrealUSDWrapper",
				}
			);

			PrivateDependencyModuleNames.AddRange(
				new string[]
				{
					"Constraints",
					"USDCurves",
					"USDUtilities",
				}
			);

			UnrealUSDWrapper.CheckAndSetupUsdSdk(Target, this);
		}
	}
}
