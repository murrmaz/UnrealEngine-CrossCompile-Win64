// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Linq;
using System.Threading;
using EpicGames.Core;
using Microsoft.Extensions.Logging.Abstractions;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests for the scripts and flag arguments that the Visual Studio Code generator takes from the build script resolver for its native tasks, for the compile commands of its modules, for the IntelliSense modes of its configurations, for the projects of its engine-root C++ properties, for the paths of its .ignore file, and for the ordered slots of its parallel work
/// </summary>
[TestClass]
public class VSCodeProjectFileGeneratorTests
{
	/// <summary>
	/// Checks that the native build task runs Build.bat on Win64 and the host Build.sh on Mac and Linux, with no flag arguments
	/// </summary>
	[TestMethod]
	public void NativeBuildTaskRunsBuildBatOnWin64AndTheHostBuildShOnMacAndLinuxWithNoFlagArguments()
	{
		(UnrealTargetPlatform HostPlatform, string ExpectedPath)[] hosts = [(UnrealTargetPlatform.Win64, "Build.bat"), (UnrealTargetPlatform.Mac, "Mac/Build.sh"), (UnrealTargetPlatform.Linux, "Linux/Build.sh")];
		foreach ((UnrealTargetPlatform hostPlatform, string expectedPath) in hosts)
		{
			(FileReference script, IReadOnlyList<string> flagArguments) = VSCodeProjectFileGenerator.GetNativeTaskCommand(hostPlatform, false);
			AssertScript(hostPlatform, expectedPath, script);
			AssertFlagArguments(hostPlatform, BuildScriptFlags.None, flagArguments);
		}
	}

	/// <summary>
	/// Checks that the native clean task runs Clean.bat on Win64, with no flag arguments
	/// </summary>
	[TestMethod]
	public void NativeCleanTaskRunsCleanBatWithNoFlagArgumentsOnWin64()
	{
		(FileReference script, IReadOnlyList<string> flagArguments) = VSCodeProjectFileGenerator.GetNativeTaskCommand(UnrealTargetPlatform.Win64, true);
		AssertScript(UnrealTargetPlatform.Win64, "Clean.bat", script);
		AssertFlagArguments(UnrealTargetPlatform.Win64, BuildScriptFlags.None, flagArguments);
	}

	/// <summary>
	/// Checks that the native clean task runs the host Build.sh on Mac and Linux, with the -clean argument
	/// </summary>
	[TestMethod]
	public void NativeCleanTaskRunsTheHostBuildShWithTheCleanArgumentOnMacAndLinux()
	{
		foreach (UnrealTargetPlatform hostPlatform in (UnrealTargetPlatform[])[UnrealTargetPlatform.Mac, UnrealTargetPlatform.Linux])
		{
			(FileReference script, IReadOnlyList<string> flagArguments) = VSCodeProjectFileGenerator.GetNativeTaskCommand(hostPlatform, true);
			AssertScript(hostPlatform, $"{hostPlatform}/Build.sh", script);
			AssertFlagArguments(hostPlatform, BuildScriptFlags.Clean, flagArguments);
		}
	}

	/// <summary>
	/// Checks that the native build and clean tasks throw on an Android host, which has no build script
	/// </summary>
	[TestMethod]
	public void NativeTaskOnAnAndroidHostThrowsArgumentExceptionForBuildAndClean()
	{
		foreach (bool clean in (bool[])[false, true])
		{
			Assert.ThrowsExactly<ArgumentException>(() => VSCodeProjectFileGenerator.GetNativeTaskCommand(UnrealTargetPlatform.Android, clean), $"clean {clean}");
		}
	}

	/// <summary>
	/// Checks that the MSVC compile command of a module has the toolchain definition ALPHA=1 and the toolchain undefinition BETA, in that order, between its forced include and its module definition GAMMA=1, then its include path with /I, and not the toolchain machine option -mavx
	/// </summary>
	[TestMethod]
	public void ModuleCompileCommandWithSlashDHasToolchainDefinitionAlphaThenUndefinitionBetaBetweenForcedIncludeAndModuleDefinitionGammaAndNoMachineOptionMavx()
	{
		AssertModuleCompileCommand(false, false, false, "/FI", "/D", "/U", "/I");
	}

	/// <summary>
	/// Checks that the clang compile command of a module has the toolchain machine option -mavx, the toolchain definition ALPHA=1 and the toolchain undefinition BETA, in that order, between its forced include and its module definition GAMMA=1, then its include path with -I
	/// </summary>
	[TestMethod]
	public void ModuleCompileCommandWithMinusDHasMachineOptionMavxThenToolchainDefinitionAlphaThenUndefinitionBetaBetweenForcedIncludeAndModuleDefinitionGamma()
	{
		AssertModuleCompileCommand(true, true, false, "-include", "-D", "-U", "-I");
	}

	/// <summary>
	/// Checks that the clang-cl compile command of a module has its forced include with /FI, the toolchain machine option -mavx, the Clang resource directory with -resource-dir, the toolchain definition ALPHA=1 with /D and the toolchain undefinition BETA with /U, in that order, then its module definition GAMMA=1 with /D and its include path with /I
	/// </summary>
	[TestMethod]
	public void ClangClModuleCompileCommandHasSlashSwitchesMavxAndResourceDir()
	{
		AssertModuleCompileCommand(false, true, true, "/FI", "/D", "/U", "/I");
	}

	/// <summary>
	/// Regression guard: checks that each of the MSVC compilers VisualStudio2022 and VisualStudio2026 on a Win64 host gives the IntelliSense modes msvc-x64 and msvc-arm64
	/// </summary>
	/// <param name="compiler">The compiler of the target</param>
	[TestMethod]
	[DataRow(WindowsCompiler.VisualStudio2022)]
	[DataRow(WindowsCompiler.VisualStudio2026)]
	public void IntelliSenseModeIsMsvcForMsvcCompilersOnAWin64Host(WindowsCompiler compiler)
	{
		AssertIntelliSenseModes(UnrealTargetPlatform.Win64, compiler, "msvc-x64", "msvc-arm64");
	}

	/// <summary>
	/// Checks that each of the Clang compilers Clang, EpicClang, ClangCustom and Intel on a Win64 host gives the IntelliSense modes windows-clang-x64 and windows-clang-arm64
	/// </summary>
	/// <param name="compiler">The compiler of the target</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.Intel)]
	public void IntelliSenseModeIsWindowsClangForClangCompilersOnAWin64Host(WindowsCompiler compiler)
	{
		AssertIntelliSenseModes(UnrealTargetPlatform.Win64, compiler, "windows-clang-x64", "windows-clang-arm64");
	}

	/// <summary>
	/// Regression guard: checks that a Mac host, whose targets keep the compiler Default, gives the IntelliSense modes clang-x64 and clang-arm64
	/// </summary>
	[TestMethod]
	public void IntelliSenseModeIsClangOnAMacHost()
	{
		AssertIntelliSenseModes(UnrealTargetPlatform.Mac, WindowsCompiler.Default, "clang-x64", "clang-arm64");
	}

	/// <summary>
	/// Regression guard: checks that a Linux host, whose targets keep the compiler Default, gives the IntelliSense modes clang-x64 and clang-arm64
	/// </summary>
	[TestMethod]
	public void IntelliSenseModeIsClangOnALinuxHost()
	{
		AssertIntelliSenseModes(UnrealTargetPlatform.Linux, WindowsCompiler.Default, "clang-x64", "clang-arm64");
	}

	/// <summary>
	/// Checks that the engine-root C++ properties of the game project ZetaGame, written for a project outside the engine folder, take the engine project and ZetaGame, in file name order, and not the other project BetaProject
	/// </summary>
	[TestMethod]
	public void EngineRootProjectsOfZetaGameAreTheEngineProjectThenZetaGameWithoutBetaProject()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference rootDirectory = new(testDirectory.TemporaryDirectory);
		TestVSCodeProjectFileGenerator generator = new();
		ProjectFile zetaGame = generator.AddProjectFile(rootDirectory, "ZetaGame");
		ProjectFile engine = generator.AddProjectFile(rootDirectory, generator.EngineProjectFileNameBase);
		generator.AddProjectFile(rootDirectory, "BetaProject");

		List<ProjectFile> projects = generator.GetEngineRootProjects([zetaGame]);

		ProjectFile[] expected = [engine, zetaGame];
		CollectionAssert.AreEqual(expected, projects);
	}

	/// <summary>
	/// Checks that a folder with the subfolders obj, bin and Binaries, added as a C# folder, then as a C++ folder, then as a C# folder again, gives the .ignore paths of its obj and bin subfolders, in that order and once each
	/// </summary>
	[TestMethod]
	public void IgnorePathsKeepFirstOrderWhenProjectsShareAFolder()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference folder = new(testDirectory.TemporaryDirectory);
		IReadOnlyList<string> csharpNames = VSCodeProjectFileGenerator.WorkspaceIgnorePaths.CSharpExcludedDirectoryNames;
		foreach (string name in csharpNames.Append(VSCodeProjectFileGenerator.WorkspaceIgnorePaths.CppAllowedDirectoryNames[0]))
		{
			DirectoryReference.CreateDirectory(DirectoryReference.Combine(folder, name));
		}
		VSCodeProjectFileGenerator.WorkspaceIgnorePaths ignorePaths = new();

		ignorePaths.AddCSharpDirectory(folder);
		ignorePaths.AddCppDirectory(folder);
		ignorePaths.AddCSharpDirectory(folder);

		string[] expected = [DirectoryReference.Combine(folder, csharpNames[0]).FullName, DirectoryReference.Combine(folder, csharpNames[1]).FullName];
		string[] actual = [.. ignorePaths.Paths];
		CollectionAssert.AreEqual(expected, actual);
	}

	/// <summary>
	/// Checks that a C++ folder with the subfolder Intermediate, added again after its subfolder Saved was created, gives only the .ignore path of its Intermediate subfolder, because the folder is read once
	/// </summary>
	[TestMethod]
	public void IgnorePathsReadACppFolderOnceWhenAddedTwice()
	{
		const string FirstExcludedName = "Intermediate";
		const string SecondExcludedName = "Saved";
		Assert.IsFalse(VSCodeProjectFileGenerator.WorkspaceIgnorePaths.CppAllowedDirectoryNames.Contains(FirstExcludedName), $"{FirstExcludedName} is an allowed C++ folder name");
		Assert.IsFalse(VSCodeProjectFileGenerator.WorkspaceIgnorePaths.CppAllowedDirectoryNames.Contains(SecondExcludedName), $"{SecondExcludedName} is an allowed C++ folder name");
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference folder = new(testDirectory.TemporaryDirectory);
		DirectoryReference firstExcludedFolder = DirectoryReference.Combine(folder, FirstExcludedName);
		DirectoryReference.CreateDirectory(firstExcludedFolder);
		VSCodeProjectFileGenerator.WorkspaceIgnorePaths ignorePaths = new();

		ignorePaths.AddCppDirectory(folder);
		DirectoryReference.CreateDirectory(DirectoryReference.Combine(folder, SecondExcludedName));
		ignorePaths.AddCppDirectory(folder);

		string[] expected = [firstExcludedFolder.FullName];
		string[] actual = [.. ignorePaths.Paths];
		CollectionAssert.AreEqual(expected, actual);
	}

	/// <summary>
	/// Checks that a plugin base folder with the plugin folder A, which holds A.uplugin and the subfolder Intermediate, walked again after the plugin folder B with B.uplugin and Intermediate was created, gives only the .ignore path of the Intermediate subfolder of A, because the base folder is walked once
	/// </summary>
	[TestMethod]
	public void IgnorePathsWalkAPluginFolderOnceWhenAddedTwice()
	{
		const string ExcludedName = "Intermediate";
		Assert.IsFalse(VSCodeProjectFileGenerator.WorkspaceIgnorePaths.CppAllowedDirectoryNames.Contains(ExcludedName), $"{ExcludedName} is an allowed C++ folder name");
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference pluginBaseFolder = new(testDirectory.TemporaryDirectory);
		DirectoryReference pluginFolderA = CreatePluginFolder(pluginBaseFolder, "A", ExcludedName);
		VSCodeProjectFileGenerator.WorkspaceIgnorePaths ignorePaths = new();

		ignorePaths.AddPluginDirectory(pluginBaseFolder);
		CreatePluginFolder(pluginBaseFolder, "B", ExcludedName);
		ignorePaths.AddPluginDirectory(pluginBaseFolder);

		string[] expected = [DirectoryReference.Combine(pluginFolderA, ExcludedName).FullName];
		string[] actual = [.. ignorePaths.Paths];
		CollectionAssert.AreEqual(expected, actual);
	}

	/// <summary>
	/// Checks that the slots of every UnrealTargetConfiguration from Unknown to Shipping hold the name of the configuration of their index and no exception, when the computation of Unknown waits until the computation of Shipping has its value
	/// </summary>
	[TestMethod]
	public void ComputeInSlotsKeepsIndexOrderWhenTheFirstItemWaitsForTheLastValue()
	{
		if (Parallel2.MaxHelperCount == 0)
		{
			Assert.Inconclusive("Parallel2 runs every item on the calling thread when there is one processor");
		}
		const int MaxWaitMilliseconds = 10000;
		UnrealTargetConfiguration[] items = Enum.GetValues<UnrealTargetConfiguration>();
		using ManualResetEventSlim lastValueComputed = new();
		bool lastValueComputedFirst = false;

		(string? Value, Exception? Exception)[] slots = VSCodeProjectFileGenerator.ComputeInSlots(items, item =>
		{
			if (item == items[0])
			{
				lastValueComputedFirst = lastValueComputed.Wait(MaxWaitMilliseconds);
			}
			string value = item.ToString();
			if (item == items[^1])
			{
				lastValueComputed.Set();
			}
			return value;
		});

		Assert.IsTrue(lastValueComputedFirst, "item 0 timed out before the last value was computed");
		Assert.AreEqual(items.Length, slots.Length);
		for (int index = 0; index < items.Length; index++)
		{
			Assert.AreEqual(items[index].ToString(), slots[index].Value, $"value of slot {index}");
			Assert.IsNull(slots[index].Exception, $"exception of slot {index}");
		}
	}

	/// <summary>
	/// Checks that the slots of every UnrealTargetConfiguration from Unknown to Shipping hold the exception objects that the computations of Unknown and Shipping threw, and the configuration name and no exception for Debug to Test, when Unknown throws only after Shipping has thrown
	/// </summary>
	[TestMethod]
	public void ComputeInSlotsKeepsEachExceptionInTheSlotOfItsItem()
	{
		if (Parallel2.MaxHelperCount == 0)
		{
			Assert.Inconclusive("Parallel2 runs every item on the calling thread when there is one processor");
		}
		const int MaxWaitMilliseconds = 10000;
		UnrealTargetConfiguration[] items = Enum.GetValues<UnrealTargetConfiguration>();
		BuildException firstException = new("Computation of {0} failed", items[0]);
		BuildException lastException = new("Computation of {0} failed", items[^1]);
		using ManualResetEventSlim lastItemThrew = new();
		bool lastItemThrewFirst = false;

		(string? Value, Exception? Exception)[] slots = VSCodeProjectFileGenerator.ComputeInSlots(items, item =>
		{
			if (item == items[0])
			{
				lastItemThrewFirst = lastItemThrew.Wait(MaxWaitMilliseconds);
				throw firstException;
			}
			if (item == items[^1])
			{
				try
				{
					throw lastException;
				}
				finally
				{
					lastItemThrew.Set();
				}
			}
			return item.ToString();
		});

		Assert.IsTrue(lastItemThrewFirst, "item 0 timed out before the last item threw");
		Assert.AreEqual(items.Length, slots.Length);
		Assert.AreSame(firstException, slots[0].Exception);
		Assert.IsNull(slots[0].Value);
		Assert.AreSame(lastException, slots[^1].Exception);
		Assert.IsNull(slots[^1].Value);
		for (int index = 1; index < items.Length - 1; index++)
		{
			Assert.AreEqual(items[index].ToString(), slots[index].Value, $"value of slot {index}");
			Assert.IsNull(slots[index].Exception, $"exception of slot {index}");
		}
	}

	/// <summary>
	/// Checks the compile command of a module with one forced include, one include path and, if requested, a Clang resource directory under a test directory, the module definition GAMMA=1, the toolchain machine option -mavx, the toolchain definition ALPHA=1 and the toolchain undefinition BETA
	/// </summary>
	/// <param name="usingClang">Whether the command takes the clang form</param>
	/// <param name="usingMachineOptions">Whether the command holds the machine option</param>
	/// <param name="usingClangResourceDir">Whether the command holds the Clang resource directory</param>
	/// <param name="forceIncludeSwitch">The expected switch of a forced include</param>
	/// <param name="definitionSwitch">The expected switch of a definition</param>
	/// <param name="undefinitionSwitch">The expected switch of an undefinition</param>
	/// <param name="includeSwitch">The expected switch of an include path</param>
	private static void AssertModuleCompileCommand(bool usingClang, bool usingMachineOptions, bool usingClangResourceDir, string forceIncludeSwitch, string definitionSwitch, string undefinitionSwitch, string includeSwitch)
	{
		const string ModuleDefinition = "GAMMA=1";
		ToolchainDefines toolchainDefines = new(["ALPHA=1"], ["BETA"]) { MachineOptions = ["-mavx"] };
		using SafeTestDirectory testDirectory = TestDirs.Create();
		DirectoryReference testDirectoryReference = new(testDirectory.TemporaryDirectory);
		FileReference forceIncludeFile = FileReference.Combine(testDirectoryReference, "Definitions.h");
		DirectoryReference includePath = DirectoryReference.Combine(testDirectoryReference, "Public");
		DirectoryReference? clangResourceDir = usingClangResourceDir ? DirectoryReference.Combine(testDirectoryReference, "ClangResources") : null;
		CppCompileEnvironment compileEnvironment = TestStubTargets.CreateGlobalCompileEnvironment();
		compileEnvironment.ForceIncludeFiles.Add(FileItem.GetItemByFileReference(forceIncludeFile));
		compileEnvironment.Definitions.Add(ModuleDefinition);
		compileEnvironment.UserIncludePaths.Add(includePath);

		string command = VSCodeProjectFileGenerator.GetModuleCompileCommand(compileEnvironment, toolchainDefines, usingClang, usingMachineOptions, clangResourceDir);

		string[] expectedLines =
		[
			$"{forceIncludeSwitch} \"{forceIncludeFile.FullName}\" ",
			.. usingMachineOptions ? [$"{toolchainDefines.MachineOptions[0]} "] : Array.Empty<string>(),
			.. clangResourceDir != null ? [$"-resource-dir=\"{clangResourceDir.FullName}\" "] : Array.Empty<string>(),
			$"{definitionSwitch} \"{toolchainDefines.Definitions[0]}\" ",
			$"{undefinitionSwitch} \"{toolchainDefines.Undefinitions[0]}\" ",
			$"{definitionSwitch} \"{ModuleDefinition}\" ",
			$"{includeSwitch} \"{includePath.FullName}\" ",
		];
		Assert.AreEqual(String.Concat(expectedLines.Select(x => x + Environment.NewLine)), command);
	}

	/// <summary>
	/// Checks the IntelliSense modes of a host platform and a compiler for the architectures X64 and Arm64
	/// </summary>
	/// <param name="hostPlatform">The host platform</param>
	/// <param name="compiler">The compiler of the target</param>
	/// <param name="expectedX64Mode">The expected mode for X64</param>
	/// <param name="expectedArm64Mode">The expected mode for Arm64</param>
	private static void AssertIntelliSenseModes(UnrealTargetPlatform hostPlatform, WindowsCompiler compiler, string expectedX64Mode, string expectedArm64Mode)
	{
		Assert.AreEqual(expectedX64Mode, VSCodeProjectFileGenerator.GetIntelliSenseMode(hostPlatform, compiler, UnrealArch.X64), $"{compiler} on {hostPlatform} {UnrealArch.X64}");
		Assert.AreEqual(expectedArm64Mode, VSCodeProjectFileGenerator.GetIntelliSenseMode(hostPlatform, compiler, UnrealArch.Arm64), $"{compiler} on {hostPlatform} {UnrealArch.Arm64}");
	}

	/// <summary>
	/// Checks that a script is at the expected path under the engine directory, and that it exists when the tests run on that host
	/// </summary>
	/// <param name="hostPlatform">The host platform</param>
	/// <param name="expectedPath">Path of the expected script relative to Engine/Build/BatchFiles, with '/' separators</param>
	/// <param name="script">The script to check</param>
	private static void AssertScript(UnrealTargetPlatform hostPlatform, string expectedPath, FileReference script)
	{
		DirectoryReference batchFilesDirectory = DirectoryReference.Combine(Unreal.EngineDirectory, "Build", "BatchFiles");
		Assert.AreEqual(FileReference.Combine(batchFilesDirectory, expectedPath.Split('/')), script, $"{expectedPath} on {hostPlatform}");
		if (hostPlatform == BuildHostPlatform.Current.Platform)
		{
			Assert.IsTrue(FileReference.Exists(script), script.FullName);
		}
	}

	/// <summary>
	/// Checks that flag arguments are the argument list of the given flags
	/// </summary>
	/// <param name="hostPlatform">The host platform</param>
	/// <param name="flags">The flags whose argument list is expected</param>
	/// <param name="flagArguments">The flag arguments to check</param>
	private static void AssertFlagArguments(UnrealTargetPlatform hostPlatform, BuildScriptFlags flags, IReadOnlyList<string> flagArguments)
	{
		string[] expected = [.. BuildScriptArguments.GetFlagArgumentList(flags)];
		string[] actual = [.. flagArguments];
		CollectionAssert.AreEqual(expected, actual, $"{flags} on {hostPlatform}");
	}

	/// <summary>
	/// Creates a plugin folder that holds a .uplugin file of the same name and one subfolder
	/// </summary>
	/// <param name="pluginBaseFolder">The folder of the plugin folder</param>
	/// <param name="name">The name of the plugin folder and of its plugin file</param>
	/// <param name="subfolderName">The name of the subfolder</param>
	/// <returns>The plugin folder</returns>
	private static DirectoryReference CreatePluginFolder(DirectoryReference pluginBaseFolder, string name, string subfolderName)
	{
		DirectoryReference pluginFolder = DirectoryReference.Combine(pluginBaseFolder, name);
		DirectoryReference.CreateDirectory(DirectoryReference.Combine(pluginFolder, subfolderName));
		FileReference.WriteAllText(FileReference.Combine(pluginFolder, name + ".uplugin"), "{}");
		return pluginFolder;
	}

	/// <summary>
	/// A Visual Studio Code generator whose project files the test adds
	/// </summary>
	private sealed class TestVSCodeProjectFileGenerator()
		: VSCodeProjectFileGenerator(null, new CSharpProjectCache(NullLogger.Instance))
	{
		/// <summary>
		/// Adds a generated project file
		/// </summary>
		/// <param name="rootDirectory">The directory of the project file</param>
		/// <param name="projectName">The name of the project file</param>
		/// <returns>The project file</returns>
		public ProjectFile AddProjectFile(DirectoryReference rootDirectory, string projectName)
		{
			ProjectFile projectFile = AllocateProjectFile(FileReference.Combine(rootDirectory, projectName + ProjectFileExtension), rootDirectory);
			GeneratedProjectFiles.Add(projectFile);
			AllProjectFilesModified = true;
			return projectFile;
		}
	}
}
