// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using UnrealBuildBase;

namespace UnrealBuildTool;

/// <summary>
/// The PGO profiles and their metadata files found in a directory, used to check that none has been added, removed or modified since
/// </summary>
internal sealed class TargetMakefilePGOProfiles
{
	private readonly DirectoryItem _directory;
	private readonly Dictionary<FileItem, long> _fileToLastWriteTicks;

	/// <summary>
	/// Finds the profiles in a directory
	/// </summary>
	/// <param name="directory">The directory to search, which does not have to exist</param>
	public TargetMakefilePGOProfiles(DirectoryItem directory)
	{
		_directory = directory;
		_fileToLastWriteTicks = FindFiles(directory);
	}

	/// <summary>
	/// Reads the profiles from a makefile
	/// </summary>
	/// <param name="reader">The archive to read from</param>
	public TargetMakefilePGOProfiles(BinaryArchiveReader reader)
	{
		_directory = BinaryArchiveReader.NotNull(reader.ReadDirectoryItem());
		_fileToLastWriteTicks = BinaryArchiveReader.NotNull(reader.ReadDictionary(() => BinaryArchiveReader.NotNull(reader.ReadFileItem()), () => reader.ReadLong()));
	}

	/// <summary>
	/// Writes the profiles to a makefile
	/// </summary>
	/// <param name="writer">The archive to write to</param>
	public void Write(BinaryArchiveWriter writer)
	{
		writer.WriteDirectoryItem(_directory);
		writer.WriteDictionary(_fileToLastWriteTicks, k => writer.WriteFileItem(k), v => writer.WriteLong(v));
	}

	/// <summary>
	/// Checks that the directory still holds the same files
	/// </summary>
	/// <returns>True if no file was added, removed or modified</returns>
	public bool IsUpToDate()
	{
		Dictionary<FileItem, long> current = FindFiles(_directory);
		return current.Count == _fileToLastWriteTicks.Count && current.All(x => _fileToLastWriteTicks.TryGetValue(x.Key, out long ticks) && ticks == x.Value);
	}

	/// <summary>
	/// Finds the Clang and MSVC profiles in a directory, and the text files that describe them
	/// </summary>
	/// <param name="directory">The directory to search</param>
	/// <returns>The modification time of each file, or none if the directory does not exist</returns>
	private static Dictionary<FileItem, long> FindFiles(DirectoryItem directory)
		=> directory.EnumerateFiles().Where(x => x.HasExtension(".profdata") || x.HasExtension(".pgd") || x.HasExtension(".pgc") || x.HasExtension(".txt")).ToDictionary(x => x, x => x.LastWriteTimeUtc.Ticks);
}
