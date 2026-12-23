// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Generic;
using System.Linq;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the action graph patching of legacy hot reload
/// </summary>
[TestClass]
public class HotReloadTests
{
	/// <summary>
	/// Checks that mapping X.dll to X-0001.dll makes the GenerateDebugInfo action that strips X.full.pdb into X.pdb read X-0001.full.pdb and write and delete X-0001.pdb, in its items, its arguments and its status description, with every file in a temporary directory
	/// </summary>
	[TestMethod]
	public void StripActionUsesRenamedPdbsWhenDllIsRenamed()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference root = new(testDirectory.TemporaryDirectory);
		FileReference dll = FileReference.Combine(root, "X.dll");
		FileReference fullPdb = FileReference.Combine(root, "X.full.pdb");
		FileReference strippedPdb = FileReference.Combine(root, "X.pdb");
		FileReference hotReloadFullPdb = FileReference.Combine(root, "X-0001.full.pdb");
		FileReference hotReloadStrippedPdb = FileReference.Combine(root, "X-0001.pdb");

		Action link = CreateAction(ActionType.Link, root, [FileReference.Combine(root, "X.obj")], [dll, fullPdb], $"/OUT:\"{dll}\" /PDB:\"{fullPdb}\"", "X.dll");
		Action strip = CreateAction(ActionType.GenerateDebugInfo, root, [fullPdb], [strippedPdb], $"\"{fullPdb}\" \"{strippedPdb}\" -p", "X.pdb");
		strip.DeleteItems.Add(FileItem.GetItemByFileReference(strippedPdb));
		LinkedAction linkedLink = new(link, null) { PrerequisiteActions = [] };
		LinkedAction linkedStrip = new(strip, null) { PrerequisiteActions = [linkedLink] };
		Dictionary<FileReference, FileReference> originalFileToHotReloadFile = new() { [dll] = FileReference.Combine(root, "X-0001.dll") };

		HotReload.PatchActionGraph([linkedLink, linkedStrip], originalFileToHotReloadFile);

		Assert.AreEqual(hotReloadFullPdb, linkedStrip.PrerequisiteItems.Single().Location);
		Assert.AreEqual(hotReloadStrippedPdb, linkedStrip.ProducedItems.Single().Location);
		Assert.AreEqual(hotReloadStrippedPdb, linkedStrip.DeleteItems.Single().Location);
		Assert.AreEqual($"\"{hotReloadFullPdb}\" \"{hotReloadStrippedPdb}\" -p", linkedStrip.CommandArguments);
		Assert.AreEqual("X-0001.pdb", linkedStrip.StatusDescription);
	}

	/// <summary>
	/// Checks that mapping X.dll to X-0001.dll makes the GenerateDebugInfo action that reads X.dll and writes X.sym, which is not a pdb, list X-0001.dll as its prerequisite item and still write X.sym, with the status description X.sym
	/// </summary>
	[TestMethod]
	public void NonPdbDebugInfoActionKeepsItsOutputWhenDllIsRenamed()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference root = new(testDirectory.TemporaryDirectory);
		FileReference dll = FileReference.Combine(root, "X.dll");
		FileReference hotReloadDll = FileReference.Combine(root, "X-0001.dll");
		FileReference symbols = FileReference.Combine(root, "X.sym");

		Action link = CreateAction(ActionType.Link, root, [FileReference.Combine(root, "X.obj")], [dll], $"/OUT:\"{dll}\"", "X.dll");
		Action dump = CreateAction(ActionType.GenerateDebugInfo, root, [dll], [symbols], $"\"{dll}\" \"{symbols}\"", "X.sym");
		LinkedAction linkedLink = new(link, null) { PrerequisiteActions = [] };
		LinkedAction linkedDump = new(dump, null) { PrerequisiteActions = [linkedLink] };
		Dictionary<FileReference, FileReference> originalFileToHotReloadFile = new() { [dll] = hotReloadDll };

		HotReload.PatchActionGraph([linkedLink, linkedDump], originalFileToHotReloadFile);

		Assert.AreEqual(hotReloadDll, linkedDump.PrerequisiteItems.Single().Location);
		Assert.AreEqual(symbols, linkedDump.ProducedItems.Single().Location);
		Assert.AreEqual("X.sym", linkedDump.StatusDescription);
	}

	/// <summary>
	/// Creates an action that reads and writes files in the given directory
	/// </summary>
	/// <param name="actionType">Type of the action</param>
	/// <param name="root">Directory that holds the tool</param>
	/// <param name="prerequisiteFiles">Files that the action reads</param>
	/// <param name="producedFiles">Files that the action writes</param>
	/// <param name="commandArguments">Arguments of the tool</param>
	/// <param name="statusDescription">Status description of the action</param>
	/// <returns>The new action</returns>
	private static Action CreateAction(ActionType actionType, DirectoryReference root, FileReference[] prerequisiteFiles, FileReference[] producedFiles, string commandArguments, string statusDescription)
	{
		Action action = new(actionType)
		{
			CommandPath = FileReference.Combine(root, "Tool.exe"),
			CommandArguments = commandArguments,
			StatusDescription = statusDescription,
		};
		action.PrerequisiteItems.UnionWith(prerequisiteFiles.Select(FileItem.GetItemByFileReference));
		action.ProducedItems.UnionWith(producedFiles.Select(FileItem.GetItemByFileReference));
		return action;
	}
}
