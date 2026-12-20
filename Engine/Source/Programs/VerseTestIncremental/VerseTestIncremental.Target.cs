// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using UnrealBuildTool;
using System.Collections.Generic;

[SupportedPlatforms("Win64")]
public class VerseTestIncrementalTarget : TargetRules
{
	public VerseTestIncrementalTarget(TargetInfo Target) : base(Target)
	{
		bUsesIntelTBB = false;
		GlobalDefinitions.Add("UE_EXTERNAL_PROFILING_ENABLED=0");

		// Development builds fill each block that is allocated or freed, which the timings of the queries then include
		GlobalDefinitions.Add("UE_USE_MALLOC_FILL_BYTES=0");

		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;

		Type = TargetType.Program;
		LinkType = TargetLinkType.Monolithic;
		bWarningsAsErrors = true;

		bLegalToDistributeBinary = true;

		SolutionDirectory = "Verse";
		LaunchModuleName = "VerseTestIncremental";

		// Lean and mean
		bBuildDeveloperTools = false;
		// Nor editor-only data
		bBuildWithEditorOnlyData = false;

		// This program hosts only the Verse compiler front end, so it does not link against the engine or the UObject system.
		bCompileAgainstEngine = false;
		bCompileAgainstCoreUObject = false;

		// The compiler targets the Verse VM. This sets what the Legacy copy compiles for.
		bUseVerseBPVM = false;

		// This module has no exports, so no need to verify that a .lib and .exp file was emitted by the linker.
		bHasExports = false;

		// This is a console application, not a Windows app (sets entry point to main(), instead of WinMain())
		bIsBuildingConsoleApplication = true;

		// The query engine's events, see Private/QueryEngine/QueryTrace.h. Traced unless -notrace is given.
		bEnableTrace = true;
	}
}
