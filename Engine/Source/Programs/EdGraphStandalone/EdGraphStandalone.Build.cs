// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using System.IO;
using UnrealBuildTool;

// The graph pin types, and how the export of a graph node lays out its pins, for programs
// that read packages without Engine. A target that compiles against Engine cannot use this
// module: it would have the pin types twice.
public class EdGraphStandalone : ModuleRules
{
	public EdGraphStandalone(ReadOnlyTargetRules Target) : base(Target)
	{
		if (Target.bCompileAgainstEngine)
		{
			throw new BuildException("EdGraphStandalone compiles the graph pin types of Engine into itself; {0} compiles against Engine and already has them.", Target.Name);
		}

		// For the Internal headers of JsonObjectGraph.
		bTreatAsEngineModule = true;

		PublicDependencyModuleNames.AddRange(
			new string[] {
				"Core",
				"CoreUObject",
				"JsonObjectGraph"
			}
		);

		// The graph pin types and their serializers are Engine's. This module compiles their two
		// directories of Engine's source into itself.
		string EngineDirectory = GetModuleDirectory("Engine");
		ConditionalAddModuleDirectory(new DirectoryReference(Path.Combine(EngineDirectory, "Classes", "EdGraph", "Serialization")));
		ConditionalAddModuleDirectory(new DirectoryReference(Path.Combine(EngineDirectory, "Private", "EdGraph", "Serialization")));
		PublicIncludePaths.Add(Path.Combine(EngineDirectory, "Classes"));
		PublicDefinitions.Add("ENGINE_API=");

		// The pin direction is EngineCore's, in the same way. A dependency on EngineCore would make the programs create its
		// device profile manager at startup.
		string EngineCoreDirectory = GetModuleDirectory("EngineCore");
		ConditionalAddModuleDirectory(new DirectoryReference(Path.Combine(EngineCoreDirectory, "Public", "EdGraph")));
		PublicIncludePaths.Add(Path.Combine(EngineCoreDirectory, "Public"));

		// What the node classes of BlueprintGraph store after the pins is BlueprintGraph's, in the
		// same way.
		string BlueprintGraphDirectory = GetModuleDirectory("BlueprintGraph");
		ConditionalAddModuleDirectory(new DirectoryReference(Path.Combine(BlueprintGraphDirectory, "Classes", "Serialization")));
		PublicIncludePaths.Add(Path.Combine(BlueprintGraphDirectory, "Classes"));
	}
}
