// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the pdbcopy lookup that WindowsExports shares with AutomationTool
/// </summary>
[TestClass]
public class WindowsExportsTests
{
	/// <summary>
	/// Checks that the lookup returns AutoSDK/Win64/Windows Kits/Debuggers/x64/pdbcopy.exe when WindowsSdk/Debuggers/x64/pdbcopy.exe also exists, in a temporary directory
	/// </summary>
	[TestMethod]
	public void PdbCopyLookupPrefersAutoSdkOverWindowsSdk()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference autoSdkDir = DirectoryReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), "AutoSDK");
		DirectoryReference windowsSdkDir = DirectoryReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), "WindowsSdk");
		FileReference autoSdkPdbCopy = CreateEmptyFile(FileReference.Combine(autoSdkDir, "Win64", "Windows Kits", "Debuggers", "x64", "pdbcopy.exe"));
		CreateEmptyFile(FileReference.Combine(windowsSdkDir, "Debuggers", "x64", "pdbcopy.exe"));

		bool found = WindowsExports.TryGetPdbCopyLocation(autoSdkDir, [windowsSdkDir], out FileReference? location);

		Assert.IsTrue(found);
		Assert.AreEqual(autoSdkPdbCopy, location);
	}

	/// <summary>
	/// Checks that the lookup returns false and no location for an AutoSDK and a Windows SDK directory in a temporary directory that hold no pdbcopy.exe
	/// </summary>
	[TestMethod]
	public void PdbCopyLookupFailsWithoutAnyPdbCopy()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference autoSdkDir = DirectoryReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), "AutoSDK");
		DirectoryReference windowsSdkDir = DirectoryReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), "WindowsSdk");
		DirectoryReference.CreateDirectory(DirectoryReference.Combine(autoSdkDir, "Win64", "Windows Kits", "Debuggers", "x64"));
		DirectoryReference.CreateDirectory(DirectoryReference.Combine(windowsSdkDir, "Debuggers", "x64"));

		bool found = WindowsExports.TryGetPdbCopyLocation(autoSdkDir, [windowsSdkDir], out FileReference? location);

		Assert.IsFalse(found);
		Assert.IsNull(location);
	}

	/// <summary>
	/// Creates an empty file and its directory
	/// </summary>
	/// <param name="file">The file to create</param>
	/// <returns>The file</returns>
	private static FileReference CreateEmptyFile(FileReference file)
	{
		DirectoryReference.CreateDirectory(file.Directory);
		FileReference.WriteAllText(file, String.Empty);
		return file;
	}
}
