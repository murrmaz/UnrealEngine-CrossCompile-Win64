// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.Linq;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the compiler, debug CRT and runtimes that Windows targets get for the Clang sanitizers and code coverage
/// </summary>
[TestClass]
public class WindowsSanitizerTests
{
	/// <summary>
	/// Checks that a UBSan target with PreferredCompilers ["EpicClang"] resolves EpicClang
	/// </summary>
	[TestMethod]
	public void UBSanTargetResolvesPreferredEpicClang()
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.X64);

		TargetRules rules = CreateRules(PreferEpicClangTargetName, UnrealTargetConfiguration.Development, UnrealArch.X64, "-EnableUBSan");

		Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that a target with -EnableUBSan -Compiler=VisualStudio resolves EpicClang
	/// </summary>
	[TestMethod]
	public void UBSanWithVisualStudioResolvesEpicClang()
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.X64);

		TargetRules rules = CreateRules(ProgramTargetName, UnrealTargetConfiguration.Development, UnrealArch.X64, "-EnableUBSan", "-Compiler=VisualStudio");

		Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks the UBSan compiler for each compiler with EpicClang installed and missing: a Clang based compiler is kept, and another compiler gets EpicClang when it is installed and Clang when it is not
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="epicClangInstalled">Whether EpicClang is installed</param>
	/// <param name="expected">Expected compiler</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Default, true, WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.Default, false, WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.Clang, true, WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.Clang, false, WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.EpicClang, true, WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.EpicClang, false, WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.ClangCustom, true, WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.ClangCustom, false, WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.Intel, true, WindowsCompiler.Intel)]
	[DataRow(WindowsCompiler.Intel, false, WindowsCompiler.Intel)]
	[DataRow(WindowsCompiler.VisualStudio2022, true, WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.VisualStudio2022, false, WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.VisualStudio2026, true, WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.VisualStudio2026, false, WindowsCompiler.Clang)]
	public void UBSanCompilerKeepsClangElsePrefersEpicClang(WindowsCompiler compiler, bool epicClangInstalled, WindowsCompiler expected)
	{
		Assert.AreEqual(expected, WindowsPlatform.GetUndefinedBehaviorSanitizerCompiler(compiler, epicClangInstalled));
	}

	/// <summary>
	/// Checks that a test target in Debug with -EnableASan -Compiler=EpicClang has bDebugBuildsActuallyUseDebugCRT false after validation
	/// </summary>
	[TestMethod]
	public void ClangASanInDebugIgnoresDebugCRT()
	{
		if (OperatingSystem.IsWindows())
		{
			AssertInconclusiveWithoutToolchain(UnrealArch.X64);
		}

		TargetRules rules = CreateRules(TestsTargetName, UnrealTargetConfiguration.Debug, UnrealArch.X64, "-EnableASan", "-Compiler=EpicClang");

		Assert.IsFalse(rules.bDebugBuildsActuallyUseDebugCRT);
	}

	/// <summary>
	/// Checks that an arm64 target with -EnableASan -Compiler=EpicClang fails validation with a message that names clang_rt.asan_dynamic.lib
	/// </summary>
	[TestMethod]
	public void Arm64ASanUnderEpicClangNamesMissingRuntime()
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.Arm64);

		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => CreateRules(ProgramTargetName, UnrealTargetConfiguration.Development, UnrealArch.Arm64, "-EnableASan", "-Compiler=EpicClang"));

		StringAssert.Contains(exception.Message, "clang_rt.asan_dynamic.lib", StringComparison.Ordinal);
	}

	/// <summary>
	/// Regression guard: checks that an arm64 target with -Compiler=EpicClang passes validation with -EnableUBSan and with -CodeCoverage
	/// </summary>
	/// <param name="argument">The sanitizer or coverage argument</param>
	[TestMethod]
	[DataRow("-EnableUBSan")]
	[DataRow("-CodeCoverage")]
	public void Arm64UBSanOrCoverageUnderEpicClangValidates(string argument)
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.Arm64);

		TargetRules rules = CreateRules(ProgramTargetName, UnrealTargetConfiguration.Development, UnrealArch.Arm64, argument, "-Compiler=EpicClang");

		Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that an arm64ec target with -Compiler=EpicClang fails validation with a message that names arm64ec, with -EnableASan, -EnableUBSan and -CodeCoverage
	/// </summary>
	/// <param name="argument">The sanitizer or coverage argument</param>
	[TestMethod]
	[DataRow("-EnableASan")]
	[DataRow("-EnableUBSan")]
	[DataRow("-CodeCoverage")]
	public void Arm64ecSanitizerOrCoverageUnderEpicClangThrows(string argument)
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.Arm64ec);

		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => CreateRules(ProgramTargetName, UnrealTargetConfiguration.Development, UnrealArch.Arm64ec, argument, "-Compiler=EpicClang"));

		StringAssert.Contains(exception.Message, "arm64ec", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that the link setup of an arm64ec target with -Compiler=EpicClang and no -CodeCoverage throws, with a message that names arm64ec, when the link environment enables code coverage
	/// </summary>
	[TestMethod]
	public void Arm64ecModuleCoverageUnderEpicClangThrowsAtLink()
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.Arm64ec);
		TargetRules rules = CreateRules(ProgramTargetName, UnrealTargetConfiguration.Development, UnrealArch.Arm64ec, "-Compiler=EpicClang");
		LinkArgumentsToolChain toolChain = new(new ReadOnlyTargetRules(rules));
		LinkEnvironment linkEnvironment = new(UnrealTargetPlatform.Win64, CppConfiguration.Development, new UnrealArchitectures(UnrealArch.Arm64ec)) { IsBuildingDLL = true, CodeCoverage = true };

		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => toolChain.AddLinkArguments(linkEnvironment));

		StringAssert.Contains(exception.Message, "arm64ec", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks the suffix of the Clang runtime file names: none for EpicClang on x64 and arm64, -x86_64 for Clang on x64, and -aarch64 for Clang on arm64
	/// </summary>
	/// <param name="compiler">The Clang compiler</param>
	/// <param name="x64">Whether the architecture is x64 rather than arm64</param>
	/// <param name="expected">Expected suffix</param>
	[TestMethod]
	[DataRow(WindowsCompiler.EpicClang, true, "")]
	[DataRow(WindowsCompiler.EpicClang, false, "")]
	[DataRow(WindowsCompiler.Clang, true, "-x86_64")]
	[DataRow(WindowsCompiler.Clang, false, "-aarch64")]
	public void ClangRuntimeSuffixFollowsCompilerAndArchitecture(WindowsCompiler compiler, bool x64, string expected)
	{
		Assert.AreEqual(expected, VCToolChain.GetClangRuntimeSuffix(compiler, x64 ? UnrealArch.X64 : UnrealArch.Arm64));
	}

	/// <summary>
	/// Checks that a test target in Development with -EnableASan -Compiler=EpicClang links the existing clang_rt.asan_dynamic.lib first and no debug ASan runtime
	/// </summary>
	[TestMethod]
	public void TestTargetLinksReleaseASanRuntimeInDevelopment()
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.X64);
		TargetRules rules = CreateRules(TestsTargetName, UnrealTargetConfiguration.Development, UnrealArch.X64, "-EnableASan", "-Compiler=EpicClang");
		LinkArgumentsToolChain toolChain = new(new ReadOnlyTargetRules(rules));
		LinkEnvironment linkEnvironment = new(UnrealTargetPlatform.Win64, CppConfiguration.Development, new UnrealArchitectures(UnrealArch.X64)) { IsBuildingDLL = true };

		toolChain.AddLinkArguments(linkEnvironment);

		Assert.AreEqual("clang_rt.asan_dynamic.lib", linkEnvironment.Libraries[0].GetFileName());
		Assert.IsTrue(FileReference.Exists(linkEnvironment.Libraries[0]));
		Assert.IsFalse(linkEnvironment.Libraries.Any(x => x.GetFileName().Contains("asan_dbg", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Checks that a test target in Development with -EnableASan -Compiler=EpicClang stages only the existing clang_rt.asan_dynamic.dll
	/// </summary>
	[TestMethod]
	public void TestTargetStagesOnlyReleaseASanDllInDevelopment()
	{
		AssertInconclusiveWithoutToolchain(UnrealArch.X64);
		TargetRules rules = CreateRules(TestsTargetName, UnrealTargetConfiguration.Development, UnrealArch.X64, "-EnableASan", "-Compiler=EpicClang");
		VCToolChain toolChain = new(new ReadOnlyTargetRules(rules), new TestLogger());
		List<RuntimeDependency> runtimeDependencies = [];
		Dictionary<FileReference, FileReference> targetFileToSourceFile = [];

		toolChain.PrepareRuntimeDependencies(runtimeDependencies, targetFileToSourceFile, DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64"));

		Assert.AreEqual("clang_rt.asan_dynamic.dll", String.Join(';', runtimeDependencies.Select(x => x.Path.GetFileName())));
		Assert.IsTrue(targetFileToSourceFile.Values.All(FileReference.Exists));
	}

	/// <summary>
	/// Name of the stub program target
	/// </summary>
	private const string ProgramTargetName = "TestStubProgram";

	/// <summary>
	/// Name of the stub test target
	/// </summary>
	private const string TestsTargetName = "TestStubTests";

	/// <summary>
	/// Name of the stub program target that prefers EpicClang
	/// </summary>
	private const string PreferEpicClangTargetName = "TestStubPreferEpicClang";

	/// <summary>
	/// Compilers that the tests need installed for the target architecture
	/// </summary>
	private static readonly WindowsCompiler[] s_requiredCompilers = [WindowsCompiler.VisualStudio, WindowsCompiler.EpicClang];

	/// <summary>
	/// Ends the test as inconclusive when the MSVC toolchain or EpicClang is not installed for an architecture
	/// </summary>
	/// <param name="architecture">The architecture</param>
	private static void AssertInconclusiveWithoutToolchain(UnrealArch architecture)
	{
		foreach (WindowsCompiler compiler in s_requiredCompilers)
		{
			if (!MicrosoftPlatformSDK.HasValidCompiler(compiler, architecture, new TestLogger()))
			{
				Assert.Inconclusive($"No valid {compiler} compiler is installed for {architecture}");
			}
		}
	}

	/// <summary>
	/// Creates the validated Win64 rules of a stub target in a temporary project
	/// </summary>
	/// <param name="targetName">Name of the stub target</param>
	/// <param name="configuration">Configuration of the target</param>
	/// <param name="architecture">Architecture of the target</param>
	/// <param name="arguments">Command line arguments of the target</param>
	/// <returns>The rules</returns>
	private static TargetRules CreateRules(string targetName, UnrealTargetConfiguration configuration, UnrealArch architecture, params string[] arguments)
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		using SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Source").FullName);
		using SafeTestFile targetFile = new(FileReference.ReadAllText(FileReference.Combine(TestDirs.Stubs, "TargetStubs", $"{targetName}.Target.ubttest")), $"{targetName}.Target.cs", testSourceDirectory.TemporaryDirectory);
		using SafeTestFile projectFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory);
		RulesAssembly rulesAssembly = RulesCompiler.CreateTargetRulesAssembly(projectFile, targetName, false, false, false, null, false, new TestLogger());
		return rulesAssembly.CreateTargetRules(targetName, UnrealTargetPlatform.Win64, configuration, new UnrealArchitectures(architecture), projectFile, new CommandLineArguments(arguments), new TestLogger());
	}

	/// <summary>
	/// Visual C++ toolchain that exposes the setup of its link arguments
	/// </summary>
	/// <param name="target">The target</param>
	private sealed class LinkArgumentsToolChain(ReadOnlyTargetRules target) : VCToolChain(target, new TestLogger())
	{
		/// <summary>
		/// Sets up the link arguments of the target and discards them
		/// </summary>
		/// <param name="linkEnvironment">The link environment, which receives the libraries of the target</param>
		public void AddLinkArguments(LinkEnvironment linkEnvironment)
		{
			AppendLinkArguments(linkEnvironment, []);
		}
	}
}
