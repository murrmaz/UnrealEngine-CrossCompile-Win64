// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Linq;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Exporters.CodeGen;
using EpicGames.UHT.Types;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging.Abstractions;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace EpicGames.UHT.Tests.Exporters.CodeGen;

/// <summary>
/// Tests for the #if lines of generated code for types in different define scopes
/// </summary>
[TestClass]
public class UhtUsedDefineScopesTests
{
	/// <summary>
	/// Generates the #if line for types in the given scopes
	/// </summary>
	/// <param name="defineScopes">Scope of each type</param>
	/// <returns>The generated line</returns>
	private static string IfAnyScope(params UhtDefineScope[] defineScopes)
	{
		UhtModule module = new(new UhtSession(NullLogger.Instance), new UHTManifest.Module { Name = "Test" }, 0);
		UhtUsedDefineScopes<UhtPackage> types = new(defineScopes.Select(x => new UhtPackage(module, "/Script/Test", EPackageFlags.None) { DefineScope = x }));
		return new StringBuilder().AppendIfAnyScope(types).ToString();
	}

	/// <summary>
	/// Checks that a type in two scopes needs both of them, also when another type is in only one
	/// </summary>
	[TestMethod]
	public void TestIfAnyScopeKeepsCombinedScopesTogether()
	{
		Assert.AreEqual("#if (WITH_TESTS) || (WITH_EDITORONLY_DATA && WITH_TESTS)\r\n",
			IfAnyScope(UhtDefineScope.Tests, UhtDefineScope.EditorOnlyData | UhtDefineScope.Tests));
		Assert.AreEqual("#if (WITH_TESTS && WITH_EDITOR) || (WITH_EDITORONLY_DATA && WITH_TESTS)\r\n",
			IfAnyScope(UhtDefineScope.Editor | UhtDefineScope.Tests, UhtDefineScope.EditorOnlyData | UhtDefineScope.Tests));
	}

	/// <summary>
	/// Checks that a scope that several types share is tested once
	/// </summary>
	[TestMethod]
	public void TestIfAnyScopeTestsEachScopeOnce() =>
		Assert.AreEqual("#if (WITH_TESTS) || (WITH_EDITOR)\r\n", IfAnyScope(UhtDefineScope.Tests, UhtDefineScope.Editor, UhtDefineScope.Tests));
}
