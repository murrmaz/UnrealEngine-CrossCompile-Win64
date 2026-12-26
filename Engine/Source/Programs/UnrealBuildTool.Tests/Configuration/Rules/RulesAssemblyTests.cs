// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Generic;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

[TestClass]
public class RulesAssemblyTests
{
	/// <summary>
	/// Checks that IsEngineReadOnly of a project assembly, whose directory holds the directory of its parent engine assembly, returns the read-only flag of the engine assembly
	/// </summary>
	/// <param name="engineReadOnly">Read-only flag of the engine assembly</param>
	/// <param name="projectReadOnly">Read-only flag of the project assembly</param>
	[TestMethod]
	[DataRow(false, false)]
	[DataRow(false, true)]
	[DataRow(true, false)]
	[DataRow(true, true)]
	public void IsEngineReadOnlyMatchesEngineAssembly(bool engineReadOnly, bool projectReadOnly)
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		DirectoryReference projectDirectory = new(testRootDirectory.TemporaryDirectory);
		DirectoryReference engineDirectory = DirectoryReference.Combine(projectDirectory, "Engine");
		RulesAssembly engineAssembly = CreateEmptyAssembly(new RulesScope("TestEngine", null), engineDirectory, engineReadOnly, null);
		RulesAssembly projectAssembly = CreateEmptyAssembly(new RulesScope("TestProject", engineAssembly._scope), projectDirectory, projectReadOnly, engineAssembly);

		Assert.AreEqual(engineReadOnly, projectAssembly.IsEngineReadOnly);
	}

	/// <summary>
	/// Creates a rules assembly with no plugins, modules or targets
	/// </summary>
	/// <param name="scope">Scope of the assembly</param>
	/// <param name="baseDirectory">Base directory of the assembly</param>
	/// <param name="readOnly">Whether the modules and targets of the assembly are read-only</param>
	/// <param name="parent">The parent assembly, or null for the engine assembly</param>
	/// <returns>The assembly</returns>
	private static RulesAssembly CreateEmptyAssembly(RulesScope scope, DirectoryReference baseDirectory, bool readOnly, RulesAssembly? parent) => new(scope, [baseDirectory], [], new Dictionary<FileReference, ModuleRulesContext>(), [], FileReference.Combine(baseDirectory, $"{scope.Name}.dll"), parent == null, null, readOnly, true, false, parent, new TestLogger());
}
