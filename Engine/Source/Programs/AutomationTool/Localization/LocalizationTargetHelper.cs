// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Generic;
using System.IO;
using System.IO.Enumeration;
using System.Linq;
using AutomationTool;
using EpicGames.Core;
using UnrealBuildTool;

namespace EpicGames.Localization;

/// <summary>
/// The rules that select the localization targets of a Localize run.
/// LocalizeOperation uses these rules. Other tools use them to find the same targets as a Localize run.
/// </summary>
public static class LocalizationTargetHelper
{
	/// <summary>Localization targets within one directory.</summary>
	/// <param name="RootRelativeDirectory">Directory of the targets, relative to the root of the branch, with / separators.</param>
	/// <param name="RemoteFilenamePrefix">Prefix of the file names on the localization provider. Empty for targets that are not in a plugin.</param>
	/// <param name="TargetNames">Names of the localization targets.</param>
	public sealed record TargetSet(string RootRelativeDirectory, string RemoteFilenamePrefix, IReadOnlyList<string> TargetNames);

	/// <summary>Plugins that Localize run includes and excludes.</summary>
	/// <param name="GatherPlugins">True if the run gathers plugins.</param>
	/// <param name="IncludePlugins">Names of the included plugins. An empty list includes all plugins.</param>
	/// <param name="ExcludePlugins">Names of the excluded plugins.</param>
	public sealed record PluginNames(bool GatherPlugins, List<string> IncludePlugins, List<string> ExcludePlugins);

	/// <summary>Plugin targets that a Localize run gathers.</summary>
	/// <param name="TargetSets">One set for each plugin that has targets to gather.</param>
	/// <param name="PluginsAdded">Names of the plugins that have targets to gather.</param>
	/// <param name="PluginsToExclude">Names of the included plugins that have no target to gather.</param>
	/// <param name="MissingPlugins">Names in the include list with no plugin, in the order of the include list.</param>
	public sealed record PluginTargets(List<TargetSet> TargetSets, HashSet<string> PluginsAdded, HashSet<string> PluginsToExclude, List<string> MissingPlugins);

	/// <summary>Get the type of the plugins of a project.</summary>
	/// <param name="UEProjectName">Name of the project. An empty string means the engine.</param>
	/// <returns>PluginType.Engine for the engine, else PluginType.Project.</returns>
	public static PluginType GetPluginType(string UEProjectName) => UEProjectName.Length == 0 ? PluginType.Engine : PluginType.Project;

	/// <summary>
	/// Split plugin name entries into the literal names and the wildcard patterns (holding * or &amp;), each trimmed.
	/// </summary>
	/// <param name="PluginNameEntries">Entries as given, such as "Foo", " Bar" and "Baz*".</param>
	/// <param name="LiteralNames">Receives the entries without a wildcard, in order.</param>
	/// <param name="WildcardPatterns">Receives the entries with a wildcard, in order.</param>
	internal static void SplitPluginNameEntries(IEnumerable<string> PluginNameEntries, List<string> LiteralNames, List<string> WildcardPatterns)
	{
		foreach (var PluginName in PluginNameEntries)
		{
			if (PluginName.Contains("*") || PluginName.Contains("&"))
			{
				WildcardPatterns.Add(PluginName.Trim());
			}
			else
			{
				LiteralNames.Add(PluginName.Trim());
			}
		}
	}

	/// <summary>
	/// Add plugins that plugin name entries name: each literal name, then each plugin under the project directory that a wildcard pattern matches.
	/// </summary>
	/// <param name="UEProjectRoot">Root of the branch.</param>
	/// <param name="UEProjectDirectory">Project directory, relative to the root.</param>
	/// <param name="UEProjectName">Name of the project. An empty string means the engine.</param>
	/// <param name="PluginNameEntries">Entries as given, which can hold * or &amp; wildcards.</param>
	/// <param name="ParseResult">Receives the plugin names.</param>
	public static void AddPluginNames(string UEProjectRoot, string UEProjectDirectory, string UEProjectName, IReadOnlyList<string> PluginNameEntries, List<string> ParseResult)
	{
		if (PluginNameEntries.Count > 0)
		{
			List<string> WildCharIncludes = [];
			SplitPluginNameEntries(PluginNameEntries, ParseResult, WildCharIncludes);
			if (WildCharIncludes.Count > 0)
			{
				var PluginsRootDirectory = new DirectoryReference(CommandUtils.CombinePaths(UEProjectRoot, UEProjectDirectory));
				IReadOnlyList<PluginInfo> AllPlugins = Plugins.ReadPluginsFromDirectory(PluginsRootDirectory, "Plugins", GetPluginType(UEProjectName));
				foreach (var PluginInfo in AllPlugins)
				{
					if (WildCharIncludes.Exists(x => FileSystemName.MatchesSimpleExpression(x, PluginInfo.Name)))
					{
						ParseResult.Add(PluginInfo.Name);
					}
				}
			}
		}
	}

	/// <summary>
	/// Find the plugins that a Localize run includes and excludes. An include directory turns on the gather of plugins.
	/// The include and exclude names apply only if the run gathers plugins.
	/// </summary>
	/// <param name="UEProjectRoot">Root of the branch.</param>
	/// <param name="UEProjectDirectory">Project directory, relative to the root.</param>
	/// <param name="UEProjectName">Name of the project. An empty string means the engine.</param>
	/// <param name="GatherPlugins">True if the options ask to gather plugins.</param>
	/// <param name="IncludePluginEntries">Plugin names to include, which can hold wildcards.</param>
	/// <param name="IncludePluginsDirectories">Directories, relative to the project directory, whose plugins to include.</param>
	/// <param name="ExcludePluginEntries">Plugin names to exclude, which can hold wildcards.</param>
	/// <param name="ExcludePluginsDirectories">Directories, relative to the project directory, whose plugins to exclude.</param>
	/// <returns>The plugins that the run includes and excludes.</returns>
	public static PluginNames ResolvePluginNames(
		string UEProjectRoot,
		string UEProjectDirectory,
		string UEProjectName,
		bool GatherPlugins,
		IReadOnlyList<string> IncludePluginEntries,
		IReadOnlyList<string> IncludePluginsDirectories,
		IReadOnlyList<string> ExcludePluginEntries,
		IReadOnlyList<string> ExcludePluginsDirectories)
	{
		bool bShouldGatherPlugins = GatherPlugins;
		List<string> IncludePlugins = [];
		List<string> ExcludePlugins = [];

		string PluginsRootPath = CommandUtils.CombinePaths(UEProjectRoot, UEProjectDirectory);

		if (bShouldGatherPlugins)
		{
			AddPluginNames(UEProjectRoot, UEProjectDirectory, UEProjectName, IncludePluginEntries, IncludePlugins);
		}

		if (IncludePluginsDirectories.Count > 0)
		{
			bShouldGatherPlugins = true;
			foreach (string IncludePluginDirectory in IncludePluginsDirectories)
			{
				string AbsolutePathToIncludePluginsDirectory = Path.Combine(PluginsRootPath, IncludePluginDirectory.Trim());
				IncludePlugins.AddRange(LocalizationUtilities.GetPluginNamesUnderDirectory(AbsolutePathToIncludePluginsDirectory, PluginsRootPath, GetPluginType(UEProjectName)));
			}
		}

		foreach (string ExcludePluginDirectory in ExcludePluginsDirectories)
		{
			string AbsolutePathToExcludePluginsDirectory = Path.Combine(PluginsRootPath, ExcludePluginDirectory.Trim());
			ExcludePlugins.AddRange(LocalizationUtilities.GetPluginNamesUnderDirectory(AbsolutePathToExcludePluginsDirectory, PluginsRootPath, GetPluginType(UEProjectName)));
		}

		if (bShouldGatherPlugins)
		{
			AddPluginNames(UEProjectRoot, UEProjectDirectory, UEProjectName, ExcludePluginEntries, ExcludePlugins);
		}

		return new PluginNames(bShouldGatherPlugins, IncludePlugins, ExcludePlugins);
	}

	/// <summary>Find localization targets of each platform directory of a project.</summary>
	/// <param name="UEProjectRoot">Root of the branch.</param>
	/// <param name="UEProjectDirectory">Project directory, relative to the root.</param>
	/// <returns>One set for each platform directory that has targets. An empty list if the project has no platform directory.</returns>
	public static List<TargetSet> FindPlatformTargets(string UEProjectRoot, string UEProjectDirectory)
	{
		List<TargetSet> TargetSets = [];

		var PlatformsRootDirectory = new DirectoryReference(CommandUtils.CombinePaths(UEProjectRoot, UEProjectDirectory, "Platforms"));
		if (DirectoryReference.Exists(PlatformsRootDirectory))
		{
			foreach (DirectoryReference PlatformDirectory in DirectoryReference.EnumerateDirectories(PlatformsRootDirectory))
			{
				var PlatformTargetNames = GetLocalizationTargetsFromDirectory(new DirectoryReference(CommandUtils.CombinePaths(PlatformDirectory.FullName, "Config", "Localization")));
				if (PlatformTargetNames.Count > 0)
				{
					var RootRelativePluginPath = PlatformDirectory.MakeRelativeTo(new DirectoryReference(UEProjectRoot));
					RootRelativePluginPath = RootRelativePluginPath.Replace('\\', '/'); // Perforce paths use / separators

					TargetSets.Add(new TargetSet(RootRelativePluginPath, "", PlatformTargetNames));
				}
			}
		}

		return TargetSets;
	}

	/// <summary>
	/// Find plugin targets that a Localize run gathers. A plugin is gathered if the include list names it or is empty,
	/// the exclude list does not name it, and it has a target whose config generation policy is not Never.
	/// </summary>
	/// <param name="UEProjectRoot">Root of the branch.</param>
	/// <param name="UEProjectDirectory">Project directory, relative to the root.</param>
	/// <param name="UEProjectName">Name of the project. An empty string means the engine.</param>
	/// <param name="IncludePlugins">Names of the included plugins. An empty list includes all plugins.</param>
	/// <param name="ExcludePlugins">Names of the excluded plugins.</param>
	/// <returns>The plugin targets to gather, and the included plugins that are missing or have no target to gather.</returns>
	public static PluginTargets FindPluginTargets(string UEProjectRoot, string UEProjectDirectory, string UEProjectName, IReadOnlyList<string> IncludePlugins, IReadOnlyList<string> ExcludePlugins)
	{
		List<TargetSet> TargetSets = [];
		HashSet<string> PluginsAdded = [];
		HashSet<string> PluginsToExclude = [];
		List<string> MissingPlugins = [];

		var PluginsRootDirectory = new DirectoryReference(CommandUtils.CombinePaths(UEProjectRoot, UEProjectDirectory));
		IReadOnlyList<PluginInfo> AllPlugins = Plugins.ReadPluginsFromDirectory(PluginsRootDirectory, "Plugins", GetPluginType(UEProjectName));

		var AvailablePluginNames = new HashSet<string>();
		foreach (var PluginInfo in AllPlugins)
		{
			AvailablePluginNames.Add(PluginInfo.Name);

			bool bShouldIncludePlugin = (IncludePlugins.Count == 0 || IncludePlugins.Contains(PluginInfo.Name)) && !ExcludePlugins.Contains(PluginInfo.Name);
			bool bPluginHasLocalizationTarget = PluginInfo.Descriptor.LocalizationTargets != null && PluginInfo.Descriptor.LocalizationTargets.Length > 0;
			if (bShouldIncludePlugin && bPluginHasLocalizationTarget)
			{
				var RootRelativePluginPath = PluginInfo.Directory.MakeRelativeTo(new DirectoryReference(UEProjectRoot));
				RootRelativePluginPath = RootRelativePluginPath.Replace('\\', '/'); // Perforce paths use / separators

				List<string> PluginTargetNames = [];
				foreach (var LocalizationTarget in PluginInfo.Descriptor.LocalizationTargets)
				{
					// A target with the policy Never does not take part in the gather
					if (LocalizationTarget.ConfigGenerationPolicy != LocalizationConfigGenerationPolicy.Never)
					{
						PluginTargetNames.Add(LocalizationTarget.Name);
					}
				}

				if (PluginTargetNames.Count > 0)
				{
					TargetSets.Add(new TargetSet(RootRelativePluginPath, PluginInfo.Name, PluginTargetNames));
					PluginsAdded.Add(PluginInfo.Name);
				}
				else
				{
					PluginsToExclude.Add(PluginInfo.Name);
				}
			}
		}

		foreach (string PluginName in IncludePlugins)
		{
			if (!AvailablePluginNames.Contains(PluginName))
			{
				MissingPlugins.Add(PluginName);
			}
			else if (!PluginsAdded.Contains(PluginName))
			{
				// The plugin is in the include list but has no target to gather
				PluginsToExclude.Add(PluginName);
			}
		}

		return new PluginTargets(TargetSets, PluginsAdded, PluginsToExclude, MissingPlugins);
	}

	/// <summary>
	/// Find localization targets that the config files in a directory define. The name of a target is the file name
	/// without a step suffix, such as _Gather or _Compile.
	/// </summary>
	/// <param name="ConfigDirectory">Directory of the localization config files.</param>
	/// <returns>The target names, in the order of the files. An empty list if the directory does not exist.</returns>
	public static List<string> GetLocalizationTargetsFromDirectory(DirectoryReference ConfigDirectory)
	{
		if (!DirectoryReference.Exists(ConfigDirectory))
		{
			return [];
		}
		return GetLocalizationTargetsFromFileNames(DirectoryReference.EnumerateFiles(ConfigDirectory).Select(ConfigFile => ConfigFile.GetFileName()));
	}

	/// <summary>
	/// Find the localization targets that config files with these names define. The name of a target is the file name
	/// without its extension and without a step suffix, such as _Gather or _Compile. A tool that lists the files in another
	/// way, for example from the depot, uses this to apply the same rule as GetLocalizationTargetsFromDirectory.
	/// </summary>
	/// <param name="ConfigFileNames">Names of the localization config files, with their extensions and with no directory.</param>
	/// <returns>The target names, in the order of the files, with no duplicates.</returns>
	public static List<string> GetLocalizationTargetsFromFileNames(IEnumerable<string> ConfigFileNames)
	{
		var LocalizationTargets = new List<string>();

		var FileSuffixes = new[] {
			"_Gather",
			"_Import",
			"_Export",
			"_Compile",
			"_GenerateReports",
		};

		foreach (string ConfigFileName in ConfigFileNames)
		{
			string LocalizationTarget = Path.GetFileNameWithoutExtension(ConfigFileName);
			foreach (var FileSuffix in FileSuffixes)
			{
				if (LocalizationTarget.EndsWith(FileSuffix))
				{
					LocalizationTarget = LocalizationTarget.Remove(LocalizationTarget.Length - FileSuffix.Length);
				}
			}
			if (!LocalizationTargets.Contains(LocalizationTarget))
			{
				LocalizationTargets.Add(LocalizationTarget);
			}
		}

		return LocalizationTargets;
	}
}
