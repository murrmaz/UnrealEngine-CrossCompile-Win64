// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using EpicGames.Core;
using Microsoft.Extensions.Logging.Abstractions;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the outdated action check of ActionGraph for links that produce import libraries and the GenerateDebugInfo actions that read their outputs
/// </summary>
[TestClass]
public class ActionGraphTests
{
	/// <summary>
	/// Object file that the library is linked from.
	/// </summary>
	private const string LibraryObjectName = "Lib.o";

	/// <summary>
	/// Library file name without its extension.
	/// </summary>
	private const string LibraryName = "Lib";

	/// <summary>
	/// Debug info generated from the library.
	/// </summary>
	private const string DebugInfoName = "Lib.debug";

	/// <summary>
	/// Module manifest that lists the library.
	/// </summary>
	private const string ManifestName = "Editor.modules";

	/// <summary>
	/// Object file that the executable is linked from.
	/// </summary>
	private const string ExecutableObjectName = "Main.o";

	/// <summary>
	/// Executable linked against the library.
	/// </summary>
	private const string ExecutableName = "Main";

	/// <summary>
	/// DLL linked from the library object.
	/// </summary>
	private const string DllName = "Lib.dll";

	/// <summary>
	/// Import library that the DLL link writes.
	/// </summary>
	private const string ImportLibraryName = "Lib.lib";

	/// <summary>
	/// Full pdb that the DLL link writes.
	/// </summary>
	private const string FullPdbName = "Lib.full.pdb";

	/// <summary>
	/// Stripped pdb that the strip action writes from the full pdb.
	/// </summary>
	private const string StrippedPdbName = "Lib.pdb";

	/// <summary>
	/// Time added to a file's last write time to make it newer than every other file in the graph.
	/// </summary>
	private static readonly TimeSpan s_newerOffset = TimeSpan.FromHours(1);

	/// <summary>
	/// A library object that is newer than the library outdates the library link and its debug info, but not the executable link against the library.
	/// </summary>
	/// <param name="libraryExtension">Extension of the library file</param>
	[TestMethod]
	[DataRow(".dylib")]
	[DataRow(".so")]
	public void NewerLibraryObjectOutdatesLibraryLinkAndDebugInfo(string libraryExtension)
	{
		List<string> expected = [LibraryName + libraryExtension, DebugInfoName, ManifestName];
		CollectionAssert.AreEquivalent(expected, GetOutdatedProducedFileNames(libraryExtension, LibraryObjectName));
	}

	/// <summary>
	/// A library that is newer than its debug info outdates the debug info and the module manifest, but not the executable link against the library.
	/// </summary>
	/// <param name="libraryExtension">Extension of the library file</param>
	[TestMethod]
	[DataRow(".dylib")]
	[DataRow(".so")]
	public void NewerLibraryOutdatesDebugInfo(string libraryExtension)
	{
		List<string> expected = [DebugInfoName, ManifestName];
		CollectionAssert.AreEquivalent(expected, GetOutdatedProducedFileNames(libraryExtension, LibraryName + libraryExtension));
	}

	/// <summary>
	/// Regression guard, as ActionGraph never treats a GenerateDebugInfo prerequisite as an import library dependency: a library object that is newer than Lib.dll outdates the DLL link, which writes Lib.dll, Lib.lib and Lib.full.pdb and produces an import library, and the GenerateDebugInfo action that strips Lib.full.pdb into Lib.pdb, but not the executable link against Lib.lib.
	/// </summary>
	[TestMethod]
	public void NewerDllObjectOutdatesDllLinkAndStripAction()
	{
		List<string> expected = [DllName, ImportLibraryName, FullPdbName, StrippedPdbName];
		CollectionAssert.AreEquivalent(expected, GetOutdatedPdbStripFileNames(LibraryObjectName, null));
	}

	/// <summary>
	/// Regression guard, as ActionGraph never treats a GenerateDebugInfo prerequisite as an import library dependency: a Lib.full.pdb that is newer than Lib.pdb outdates only the GenerateDebugInfo action that strips it into Lib.pdb.
	/// </summary>
	[TestMethod]
	public void NewerFullPdbOutdatesOnlyStripAction()
	{
		List<string> expected = [StrippedPdbName];
		CollectionAssert.AreEquivalent(expected, GetOutdatedPdbStripFileNames(FullPdbName, null));
	}

	/// <summary>
	/// Regression guard, as ActionGraph never treats a GenerateDebugInfo prerequisite as an import library dependency: a missing Lib.pdb outdates only the GenerateDebugInfo action that strips Lib.full.pdb into it.
	/// </summary>
	[TestMethod]
	public void MissingStrippedPdbOutdatesOnlyStripAction()
	{
		List<string> expected = [StrippedPdbName];
		CollectionAssert.AreEquivalent(expected, GetOutdatedPdbStripFileNames(null, StrippedPdbName));
	}

	/// <summary>
	/// Links a library that produces an import library, generates debug info and a module manifest from it and links an executable against it, makes one file newer than the others and runs the outdated check with outdated import libraries ignored.
	/// </summary>
	/// <param name="libraryExtension">Extension of the library file</param>
	/// <param name="newerFileName">Name of the file to make newer than the others</param>
	/// <returns>Names of the files produced by the outdated actions</returns>
	private static List<string> GetOutdatedProducedFileNames(string libraryExtension, string newerFileName)
	{
		DirectoryReference root = DirectoryReference.Combine(new DirectoryReference(Path.GetTempPath()), Guid.NewGuid().ToString());
		DirectoryReference.CreateDirectory(root);
		try
		{
			string libraryFileName = LibraryName + libraryExtension;

			// Written in build order, so that each produced file is not older than the files it is made from
			string[] fileNames = [LibraryObjectName, libraryFileName, DebugInfoName, ManifestName, ExecutableObjectName, ExecutableName];
			foreach (string fileName in fileNames)
			{
				FileReference.WriteAllText(FileReference.Combine(root, fileName), fileName);
			}
			FileReference.SetLastWriteTimeUtc(FileReference.Combine(root, newerFileName), DateTime.UtcNow + s_newerOffset);

			Action libraryLink = CreateAction(ActionType.Link, root, [LibraryObjectName], libraryFileName);
			libraryLink.ProducesImportLibrary = true;
			LinkedAction linkedLibraryLink = new(libraryLink, null) { PrerequisiteActions = [] };
			LinkedAction linkedDebugInfo = new(CreateAction(ActionType.GenerateDebugInfo, root, [libraryFileName], DebugInfoName), null) { PrerequisiteActions = [linkedLibraryLink] };
			LinkedAction linkedMetadata = new(CreateAction(ActionType.WriteMetadata, root, [libraryFileName], ManifestName), null) { PrerequisiteActions = [linkedLibraryLink] };
			LinkedAction linkedExecutableLink = new(CreateAction(ActionType.Link, root, [ExecutableObjectName, libraryFileName], ExecutableName), null) { PrerequisiteActions = [linkedLibraryLink] };

			List<LinkedAction> outdatedActions = ActionGraph.GetActionsToExecute([linkedLibraryLink, linkedDebugInfo, linkedMetadata, linkedExecutableLink], new CppDependencyCache(), new ActionHistory(), ignoreOutdatedImportLibraries: true, NullLogger.Instance);
			return [.. outdatedActions.SelectMany(x => x.ProducedItems).Select(x => x.Location.GetFileName())];
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>
	/// Links a DLL that writes a full pdb and produces an import library, strips the full pdb in a GenerateDebugInfo action and links an executable against the import library, makes one file newer than the others or leaves one file out, and runs the outdated check with outdated import libraries ignored.
	/// </summary>
	/// <param name="newerFileName">Name of the file to make newer than the others, or null for none</param>
	/// <param name="missingFileName">Name of the file to leave out, or null for none</param>
	/// <returns>Names of the files produced by the outdated actions</returns>
	private static List<string> GetOutdatedPdbStripFileNames(string? newerFileName, string? missingFileName)
	{
		DirectoryReference root = DirectoryReference.Combine(new DirectoryReference(Path.GetTempPath()), Guid.NewGuid().ToString());
		DirectoryReference.CreateDirectory(root);
		try
		{
			// Written in build order, so that each produced file is not older than the files it is made from
			string[] fileNames = [LibraryObjectName, DllName, ImportLibraryName, FullPdbName, StrippedPdbName, ExecutableObjectName, ExecutableName];
			foreach (string fileName in fileNames.Where(x => x != missingFileName))
			{
				FileReference.WriteAllText(FileReference.Combine(root, fileName), fileName);
			}
			if (newerFileName != null)
			{
				FileReference.SetLastWriteTimeUtc(FileReference.Combine(root, newerFileName), DateTime.UtcNow + s_newerOffset);
			}

			Action dllLink = CreateAction(ActionType.Link, root, [LibraryObjectName], DllName);
			dllLink.ProducedItems.Add(FileItem.GetItemByFileReference(FileReference.Combine(root, ImportLibraryName)));
			dllLink.ProducedItems.Add(FileItem.GetItemByFileReference(FileReference.Combine(root, FullPdbName)));
			dllLink.ProducesImportLibrary = true;
			LinkedAction linkedDllLink = new(dllLink, null) { PrerequisiteActions = [] };
			LinkedAction linkedStrip = new(CreateAction(ActionType.GenerateDebugInfo, root, [FullPdbName], StrippedPdbName), null) { PrerequisiteActions = [linkedDllLink] };
			LinkedAction linkedExecutableLink = new(CreateAction(ActionType.Link, root, [ExecutableObjectName, ImportLibraryName], ExecutableName), null) { PrerequisiteActions = [linkedDllLink] };

			List<LinkedAction> outdatedActions = ActionGraph.GetActionsToExecute([linkedDllLink, linkedStrip, linkedExecutableLink], new CppDependencyCache(), new ActionHistory(), ignoreOutdatedImportLibraries: true, NullLogger.Instance);
			return [.. outdatedActions.SelectMany(x => x.ProducedItems).Select(x => x.Location.GetFileName())];
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>
	/// Creates an action that reads and writes files in the given directory.
	/// </summary>
	/// <param name="actionType">Type of the action</param>
	/// <param name="root">Directory that holds the files</param>
	/// <param name="prerequisiteFileNames">Names of the files that the action reads</param>
	/// <param name="producedFileName">Name of the file that the action writes</param>
	/// <returns>The new action</returns>
	private static Action CreateAction(ActionType actionType, DirectoryReference root, string[] prerequisiteFileNames, string producedFileName)
	{
		Action action = new(actionType)
		{
			CommandPath = FileReference.Combine(root, "Tool"),
			CommandArguments = producedFileName,
			// The temporary directory can be under the engine directory, where a new action history outdates every action
			UseActionHistory = false,
		};
		action.PrerequisiteItems.UnionWith(prerequisiteFileNames.Select(x => FileItem.GetItemByFileReference(FileReference.Combine(root, x))));
		action.ProducedItems.Add(FileItem.GetItemByFileReference(FileReference.Combine(root, producedFileName)));
		return action;
	}
}
