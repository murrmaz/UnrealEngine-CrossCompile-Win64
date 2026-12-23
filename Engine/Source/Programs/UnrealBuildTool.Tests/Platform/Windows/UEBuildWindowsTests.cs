// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the settings that WindowsPlatform changes when it validates a target
/// </summary>
[TestClass]
public class UEBuildWindowsTests
{
	/// <summary>
	/// Checks that DisableEditAndContinueForClang returns true and clears bSupportEditAndContinue and bAdaptiveUnityEnablesEditAndContinue for each Clang compiler with both settings
	/// </summary>
	/// <param name="compiler">The Clang compiler</param>
	[TestMethod]
	[DataRow(WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.Intel)]
	public void ClangCompilerDisablesEditAndContinue(WindowsCompiler compiler)
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = compiler;
		rules.bSupportEditAndContinue = true;
		rules.bAdaptiveUnityEnablesEditAndContinue = true;

		Assert.IsTrue(WindowsPlatform.DisableEditAndContinueForClang(rules));
		Assert.IsFalse(rules.bSupportEditAndContinue);
		Assert.IsFalse(rules.bAdaptiveUnityEnablesEditAndContinue);
	}

	/// <summary>
	/// Checks that DisableEditAndContinueForClang returns true and clears bAdaptiveUnityEnablesEditAndContinue for EpicClang with only that setting
	/// </summary>
	[TestMethod]
	public void ClangCompilerDisablesAdaptiveUnityEditAndContinue()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;
		rules.bSupportEditAndContinue = false;
		rules.bAdaptiveUnityEnablesEditAndContinue = true;

		Assert.IsTrue(WindowsPlatform.DisableEditAndContinueForClang(rules));
		Assert.IsFalse(rules.bAdaptiveUnityEnablesEditAndContinue);
	}

	/// <summary>
	/// Regression guard: checks that DisableEditAndContinueForClang returns false and keeps bSupportEditAndContinue for VisualStudio with bSupportEditAndContinue
	/// </summary>
	[TestMethod]
	public void VisualStudioKeepsEditAndContinue()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.VisualStudio;
		rules.bSupportEditAndContinue = true;

		Assert.IsFalse(WindowsPlatform.DisableEditAndContinueForClang(rules));
		Assert.IsTrue(rules.bSupportEditAndContinue);
	}

	/// <summary>
	/// Regression guard: checks that DisableEditAndContinueForClang returns false for EpicClang with neither bSupportEditAndContinue nor bAdaptiveUnityEnablesEditAndContinue
	/// </summary>
	[TestMethod]
	public void ClangWithoutEditAndContinueReturnsFalse()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;
		rules.bSupportEditAndContinue = false;
		rules.bAdaptiveUnityEnablesEditAndContinue = false;

		Assert.IsFalse(WindowsPlatform.DisableEditAndContinueForClang(rules));
	}

	/// <summary>
	/// Checks that the validation of TestStub for Win64 Development with -Compiler=EpicClang -SupportEditAndContinue -NoIncrementalLinking keeps EpicClang and leaves bSupportEditAndContinue, bAdaptiveUnityEnablesEditAndContinue and bUseIncrementalLinking false
	/// </summary>
	[TestMethod]
	public void ValidationDisablesEditAndContinueUnderEpicClang()
	{
		AssertInconclusiveWithoutWin64Sdk();
		AssertInconclusiveWithoutCompiler(WindowsCompiler.VisualStudio);
		AssertInconclusiveWithoutCompiler(WindowsCompiler.EpicClang);

		// -NoIncrementalLinking overrides BuildConfiguration.xml, so only the Edit and Continue setup can turn incremental linking on
		TargetRules rules = CreateValidatedRules(GameTargetName, "-Compiler=EpicClang", "-SupportEditAndContinue", "-NoIncrementalLinking");

		Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
		Assert.IsFalse(rules.bSupportEditAndContinue);
		Assert.IsFalse(rules.bAdaptiveUnityEnablesEditAndContinue);
		Assert.IsFalse(rules.bUseIncrementalLinking);
	}

	/// <summary>
	/// Checks that the validation of TestStubCppModules for Win64 Development with -Compiler=EpicClang throws a BuildLogEventException whose message contains bEnableCppModules and WindowsCompiler.VisualStudio
	/// </summary>
	[TestMethod]
	public void CppModulesTargetUnderEpicClangThrows()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => CreateValidatedRules(CppModulesTargetName, "-Compiler=EpicClang"));

		StringAssert.Contains(exception.Message, "bEnableCppModules", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "WindowsCompiler.VisualStudio", StringComparison.Ordinal);
	}

	/// <summary>
	/// Regression guard: checks that TestStubCppModules for Win64 Development with -Compiler=VisualStudio passes validation and keeps VisualStudio
	/// </summary>
	[TestMethod]
	public void CppModulesTargetUnderVisualStudioValidates()
	{
		if (MicrosoftPlatformSDK.IsCrossCompiling)
		{
			Assert.Inconclusive("MSVC does not run on a cross compiling host, so EpicClang replaces it");
		}
		AssertInconclusiveWithoutWin64Sdk();
		AssertInconclusiveWithoutCompiler(WindowsCompiler.VisualStudio);

		TargetRules rules = CreateValidatedRules(CppModulesTargetName, "-Compiler=VisualStudio");

		Assert.AreEqual(WindowsCompiler.VisualStudio, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that TestStubCppModules for Win64 Development with -Compiler=EpicClang in the GenerateClangDatabase intermediate environment passes validation and keeps EpicClang
	/// </summary>
	[TestMethod]
	public void CppModulesTargetUnderEpicClangValidatesForClangDatabase()
	{
		AssertInconclusiveWithoutWin64Sdk();
		AssertInconclusiveWithoutCompiler(WindowsCompiler.VisualStudio);
		AssertInconclusiveWithoutCompiler(WindowsCompiler.EpicClang);

		TargetRules rules = CreateRules(CppModulesTargetName, TargetRulesValidationOptions.ValidateTargetAndSDK, ["-Compiler=EpicClang"], UnrealIntermediateEnvironment.GenerateClangDatabase);

		Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Name of the stub game target
	/// </summary>
	private const string GameTargetName = "TestStub";

	/// <summary>
	/// Name of the stub program target that sets bEnableCppModules
	/// </summary>
	private const string CppModulesTargetName = "TestStubCppModules";

	/// <summary>
	/// Ends the test as inconclusive when the Win64 SDK is not valid on this machine
	/// </summary>
	private static void AssertInconclusiveWithoutWin64Sdk()
	{
		if (!UEBuildPlatform.TryGetBuildPlatform(UnrealTargetPlatform.Win64, out UEBuildPlatform? buildPlatform) || buildPlatform.HasRequiredSDKsInstalled() != SDKStatus.Valid)
		{
			Assert.Inconclusive($"The SDK of {UnrealTargetPlatform.Win64} is not valid on this machine");
		}
	}

	/// <summary>
	/// Ends the test as inconclusive when a compiler is not installed for x64
	/// </summary>
	/// <param name="compiler">The compiler</param>
	private static void AssertInconclusiveWithoutCompiler(WindowsCompiler compiler)
	{
		if (!MicrosoftPlatformSDK.HasValidCompiler(compiler, UnrealArch.X64, new TestLogger()))
		{
			Assert.Inconclusive($"No valid {compiler} compiler is installed for x64");
		}
	}

	/// <summary>
	/// Creates the Win64 Development rules of a stub target in a temporary project, without validation
	/// </summary>
	/// <param name="targetName">Name of the stub target</param>
	/// <returns>The rules</returns>
	private static TargetRules CreateUnvalidatedRules(string targetName)
	{
		return CreateRules(targetName, TargetRulesValidationOptions.ValidateNothing, [], UnrealIntermediateEnvironment.Default);
	}

	/// <summary>
	/// Creates the validated Win64 Development rules of a stub target in a temporary project
	/// </summary>
	/// <param name="targetName">Name of the stub target</param>
	/// <param name="arguments">Command line arguments of the target</param>
	/// <returns>The rules</returns>
	private static TargetRules CreateValidatedRules(string targetName, params string[] arguments)
	{
		return CreateRules(targetName, TargetRulesValidationOptions.ValidateTargetAndSDK, arguments, UnrealIntermediateEnvironment.Default);
	}

	/// <summary>
	/// Creates the Win64 Development rules of a stub target in a temporary project
	/// </summary>
	/// <param name="targetName">Name of the stub target</param>
	/// <param name="validationOptions">Validation of the target and the SDK</param>
	/// <param name="arguments">Command line arguments of the target</param>
	/// <param name="intermediateEnvironment">Intermediate environment of the target</param>
	/// <returns>The rules</returns>
	private static TargetRules CreateRules(string targetName, TargetRulesValidationOptions validationOptions, string[] arguments, UnrealIntermediateEnvironment intermediateEnvironment)
	{
		using SafeTestDirectory testRootDirectory = TestDirs.Create();
		using SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Source").FullName);
		using SafeTestFile targetFile = new(FileReference.ReadAllText(FileReference.Combine(TestDirs.Stubs, "TargetStubs", $"{targetName}.Target.ubttest")), $"{targetName}.Target.cs", testSourceDirectory.TemporaryDirectory);
		using SafeTestFile projectFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory);
		RulesAssembly rulesAssembly = RulesCompiler.CreateTargetRulesAssembly(projectFile, targetName, false, false, false, null, false, new TestLogger());
		return rulesAssembly.CreateTargetRules(targetName, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, projectFile, new CommandLineArguments(arguments), new TestLogger(), false, validationOptions, intermediateEnvironment);
	}
}
