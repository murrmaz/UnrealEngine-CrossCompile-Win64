// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using EpicGames.Core;
using EpicGames.Localization;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace AutomationTool.Tests.Localization;

/// <summary>Tests the rules that select the localization targets of a Localize run.</summary>
[TestClass]
public class LocalizationTargetHelperTests
{
	/// <summary>An entry with * or &amp; is a wildcard pattern. Other entries are literal names. Each entry is trimmed.</summary>
	[TestMethod]
	public void PluginNameEntriesSplitIntoLiteralsAndWildcards()
	{
		List<string> literalNames = [];
		List<string> wildcardPatterns = [];
		LocalizationTargetHelper.SplitPluginNameEntries(["Foo", " Bar ", "Baz*", " Qux&"], literalNames, wildcardPatterns);
		Assert.IsTrue(literalNames.SequenceEqual(["Foo", "Bar"]));
		Assert.IsTrue(wildcardPatterns.SequenceEqual(["Baz*", "Qux&"]));
	}

	/// <summary>The name of a target is the name of its config file without the step suffix. Each name occurs one time.</summary>
	[TestMethod]
	public void TargetNamesComeFromConfigFileNamesWithoutStepSuffix()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			DirectoryReference configDirectory = DirectoryReference.Combine(root, "Config", "Localization");
			WriteFile(configDirectory, "Game_Gather.ini", "");
			WriteFile(configDirectory, "Game_Compile.ini", "");
			WriteFile(configDirectory, "Extra_Export.ini", "");

			List<string> targetNames = LocalizationTargetHelper.GetLocalizationTargetsFromDirectory(configDirectory);

			CollectionAssert.AreEquivalent(new[] { "Game", "Extra" }, targetNames);
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>File names give the same targets as files in a directory: no extension, no step suffix, each name one time, in order.</summary>
	[TestMethod]
	public void TargetNamesComeFromFileNamesWithoutStepSuffix()
	{
		List<string> targetNames = LocalizationTargetHelper.GetLocalizationTargetsFromFileNames(
			["Game_Gather.ini", "Game_Compile.ini", "Extra_Export.ini", "Platform.ini"]);

		Assert.IsTrue(targetNames.SequenceEqual(["Game", "Extra", "Platform"]));
	}

	/// <summary>A config directory that does not exist gives no target.</summary>
	[TestMethod]
	public void MissingConfigDirectoryGivesNoTargets()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			List<string> targetNames = LocalizationTargetHelper.GetLocalizationTargetsFromDirectory(DirectoryReference.Combine(root, "Missing"));

			Assert.AreEqual(0, targetNames.Count);
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>Only a platform directory with localization config files gives a target set.</summary>
	[TestMethod]
	public void PlatformDirectoryWithConfigFilesIsATargetSet()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			WriteFile(DirectoryReference.Combine(root, "Game", "Platforms", "PlatformA", "Config", "Localization"), "PlatformGame_Gather.ini", "");
			DirectoryReference.CreateDirectory(DirectoryReference.Combine(root, "Game", "Platforms", "PlatformB", "Config"));

			List<LocalizationTargetHelper.TargetSet> targetSets = LocalizationTargetHelper.FindPlatformTargets(root.FullName, "Game");

			Assert.AreEqual(1, targetSets.Count);
			Assert.AreEqual("Game/Platforms/PlatformA", targetSets[0].RootRelativeDirectory);
			Assert.AreEqual("", targetSets[0].RemoteFilenamePrefix);
			Assert.IsTrue(targetSets[0].TargetNames.SequenceEqual(["PlatformGame"]));
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>Only included plugins are gathered, and only their targets whose policy is not Never. The result also lists missing plugins and plugins with no target to gather.</summary>
	[TestMethod]
	public void PluginTargetsFollowTheIncludeListAndTheConfigGenerationPolicy()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			DirectoryReference pluginsDirectory = DirectoryReference.Combine(root, "Game", "Plugins");
			WriteFile(DirectoryReference.Combine(pluginsDirectory, "Gathered"), "Gathered.uplugin", PluginDescriptorJson(("Gathered", "Auto"), ("GatheredNever", "Never")));
			WriteFile(DirectoryReference.Combine(pluginsDirectory, "OnlyNever"), "OnlyNever.uplugin", PluginDescriptorJson(("OnlyNever", "Never")));
			WriteFile(DirectoryReference.Combine(pluginsDirectory, "NotIncluded"), "NotIncluded.uplugin", PluginDescriptorJson(("NotIncluded", "Auto")));

			LocalizationTargetHelper.PluginTargets pluginTargets = LocalizationTargetHelper.FindPluginTargets(
				root.FullName, "Game", "Game", ["Gathered", "OnlyNever", "Missing"], []);

			Assert.AreEqual(1, pluginTargets.TargetSets.Count);
			Assert.AreEqual("Game/Plugins/Gathered", pluginTargets.TargetSets[0].RootRelativeDirectory);
			Assert.AreEqual("Gathered", pluginTargets.TargetSets[0].RemoteFilenamePrefix);
			Assert.IsTrue(pluginTargets.TargetSets[0].TargetNames.SequenceEqual(["Gathered"]));
			CollectionAssert.AreEquivalent(new[] { "Gathered" }, pluginTargets.PluginsAdded.ToArray());
			CollectionAssert.AreEquivalent(new[] { "OnlyNever" }, pluginTargets.PluginsToExclude.ToArray());
			Assert.IsTrue(pluginTargets.MissingPlugins.SequenceEqual(["Missing"]));
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>With an empty include list, all plugins are gathered except the excluded ones.</summary>
	[TestMethod]
	public void ExcludedPluginIsNotGathered()
	{
		DirectoryReference root = CreateTempDirectory();
		try
		{
			DirectoryReference pluginsDirectory = DirectoryReference.Combine(root, "Game", "Plugins");
			WriteFile(DirectoryReference.Combine(pluginsDirectory, "Kept"), "Kept.uplugin", PluginDescriptorJson(("Kept", "Auto")));
			WriteFile(DirectoryReference.Combine(pluginsDirectory, "Excluded"), "Excluded.uplugin", PluginDescriptorJson(("Excluded", "Auto")));

			LocalizationTargetHelper.PluginTargets pluginTargets = LocalizationTargetHelper.FindPluginTargets(
				root.FullName, "Game", "Game", [], ["Excluded"]);

			Assert.AreEqual(1, pluginTargets.TargetSets.Count);
			Assert.AreEqual("Kept", pluginTargets.TargetSets[0].RemoteFilenamePrefix);
			Assert.AreEqual(0, pluginTargets.PluginsToExclude.Count);
			Assert.AreEqual(0, pluginTargets.MissingPlugins.Count);
		}
		finally
		{
			DirectoryReference.Delete(root, true);
		}
	}

	/// <summary>Makes the text of a plugin descriptor with localization targets.</summary>
	/// <param name="targets">The name and the config generation policy of each target.</param>
	/// <returns>The JSON text of the descriptor.</returns>
	private static string PluginDescriptorJson(params (string Name, string ConfigGenerationPolicy)[] targets)
	{
		IEnumerable<string> targetObjects = targets.Select(target =>
			$"{{ \"Name\": \"{target.Name}\", \"LoadingPolicy\": \"Always\", \"ConfigGenerationPolicy\": \"{target.ConfigGenerationPolicy}\" }}");
		return $"{{ \"FileVersion\": 3, \"LocalizationTargets\": [ {string.Join(", ", targetObjects)} ] }}";
	}

	/// <summary>Writes a file, and makes its directory if necessary.</summary>
	/// <param name="directory">Directory of the file.</param>
	/// <param name="fileName">Name of the file.</param>
	/// <param name="contents">Text of the file.</param>
	private static void WriteFile(DirectoryReference directory, string fileName, string contents)
	{
		DirectoryReference.CreateDirectory(directory);
		FileReference.WriteAllText(FileReference.Combine(directory, fileName), contents);
	}

	/// <summary>Makes a new, empty temporary directory.</summary>
	/// <returns>The directory.</returns>
	private static DirectoryReference CreateTempDirectory()
	{
		DirectoryReference directory = new(Path.Join(Path.GetTempPath(), $"LocalizationTargetHelperTests-{Guid.NewGuid():N}"));
		DirectoryReference.CreateDirectory(directory);
		return directory;
	}
}
