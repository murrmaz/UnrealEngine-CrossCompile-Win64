// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.IO;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the check that invalidates a makefile when the profiles in a PGO directory change
/// </summary>
[TestClass]
public class TargetMakefilePGOProfilesTests
{
	private static readonly DateTime s_writeTimeUtc = new(2026, 1, 2, 0, 0, 0, DateTimeKind.Utc);

	/// <summary>
	/// Checks that an unchanged .profdata file, and a new .log file, keep the makefile valid
	/// </summary>
	[TestMethod]
	public void UnchangedProfilesAreUpToDate()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		WriteFile(testDirectory, "Game.profdata", s_writeTimeUtc);
		TargetMakefilePGOProfiles profiles = Find(testDirectory);

		WriteFile(testDirectory, "Game.log", s_writeTimeUtc);

		Assert.IsTrue(IsUpToDate(testDirectory, profiles));
	}

	/// <summary>
	/// Checks that a new .profdata, .pgd, .pgc or .compiler-info.txt file invalidates the makefile
	/// </summary>
	/// <param name="name">Name of the new file</param>
	[TestMethod]
	[DataRow("Game.profdata")]
	[DataRow("Game.pgd")]
	[DataRow("Game!1.pgc")]
	[DataRow("Game.pgd.compiler-info.txt")]
	public void AddedProfileIsNotUpToDate(string name)
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		TargetMakefilePGOProfiles profiles = Find(testDirectory);

		WriteFile(testDirectory, name, s_writeTimeUtc);

		Assert.IsFalse(IsUpToDate(testDirectory, profiles));
	}

	/// <summary>
	/// Checks that a missing directory is up to date until a profile is written to it
	/// </summary>
	[TestMethod]
	public void MissingDirectoryIsUpToDateUntilProfileIsAdded()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference directory = DirectoryReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), "PGO");
		DirectoryItem directoryItem = DirectoryItem.GetItemByDirectoryReference(directory);
		TargetMakefilePGOProfiles profiles = new(directoryItem);

		Assert.IsTrue(profiles.IsUpToDate());

		DirectoryReference.CreateDirectory(directory);
		FileReference.WriteAllText(FileReference.Combine(directory, "Game.profdata"), "profile");
		directoryItem.ResetCachedInfo();

		Assert.IsFalse(profiles.IsUpToDate());
	}

	/// <summary>
	/// Checks that a deleted .profdata file invalidates the makefile
	/// </summary>
	[TestMethod]
	public void RemovedProfileIsNotUpToDate()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		WriteFile(testDirectory, "Game.profdata", s_writeTimeUtc);
		TargetMakefilePGOProfiles profiles = Find(testDirectory);

		File.Delete(Path.Join(testDirectory.TemporaryDirectory, "Game.profdata"));

		Assert.IsFalse(IsUpToDate(testDirectory, profiles));
	}

	/// <summary>
	/// Checks that a .profdata file replaced by one that is a day newer or a day older invalidates the makefile
	/// </summary>
	/// <param name="days">Days between the modification times of the two files</param>
	[TestMethod]
	[DataRow(1)]
	[DataRow(-1)]
	public void ReplacedProfileIsNotUpToDate(int days)
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		WriteFile(testDirectory, "Game.profdata", s_writeTimeUtc);
		TargetMakefilePGOProfiles profiles = Find(testDirectory);

		WriteFile(testDirectory, "Game.profdata", s_writeTimeUtc.AddDays(days));

		Assert.IsFalse(IsUpToDate(testDirectory, profiles));
	}

	/// <summary>
	/// Writes a file with the given modification time
	/// </summary>
	/// <param name="testDirectory">Directory of the file</param>
	/// <param name="name">Name of the file</param>
	/// <param name="lastWriteTimeUtc">The modification time</param>
	private static void WriteFile(SafeTestDirectory testDirectory, string name, DateTime lastWriteTimeUtc)
	{
		FileReference file = FileReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), name);
		FileReference.WriteAllText(file, "profile");
		FileReference.SetLastWriteTimeUtc(file, lastWriteTimeUtc);
	}

	/// <summary>
	/// Finds the profiles in the test directory
	/// </summary>
	/// <param name="testDirectory">Directory to search</param>
	/// <returns>The profiles, after a round trip through a makefile archive</returns>
	private static TargetMakefilePGOProfiles Find(SafeTestDirectory testDirectory)
	{
		using MemoryStream stream = new();
		using (BinaryArchiveWriter writer = new(stream))
		{
			new TargetMakefilePGOProfiles(GetUncachedItem(testDirectory)).Write(writer);
		}
		using BinaryArchiveReader reader = new(stream.ToArray());
		return new TargetMakefilePGOProfiles(reader);
	}

	/// <summary>
	/// Checks the profiles against the files that are now in the test directory
	/// </summary>
	/// <param name="testDirectory">Directory that was searched</param>
	/// <param name="profiles">The profiles found earlier</param>
	/// <returns>True if the profiles are up to date</returns>
	private static bool IsUpToDate(SafeTestDirectory testDirectory, TargetMakefilePGOProfiles profiles)
	{
		GetUncachedItem(testDirectory);
		return profiles.IsUpToDate();
	}

	/// <summary>
	/// Gets the item of the test directory without the file information cached by earlier calls
	/// </summary>
	/// <param name="testDirectory">The test directory</param>
	/// <returns>The directory item</returns>
	private static DirectoryItem GetUncachedItem(SafeTestDirectory testDirectory)
	{
		DirectoryItem directory = DirectoryItem.GetItemByPath(testDirectory.TemporaryDirectory);
		directory.ResetCachedInfo();
		foreach (FileItem file in directory.EnumerateFiles())
		{
			file.ResetCachedInfo();
		}
		return directory;
	}
}
