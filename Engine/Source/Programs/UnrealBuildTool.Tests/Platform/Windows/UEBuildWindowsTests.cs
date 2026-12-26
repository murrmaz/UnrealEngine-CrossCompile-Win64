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
	/// Checks that ValidateToolchainVersion for the compiler of an installed engine receipt throws a BuildLogEventException for an EpicClang 23.1.5 engine with VisualStudio, whose message names Compiler Version to Default, the line Compiler=EpicClang under [/Script/WindowsTargetPlatform.WindowsTargetSettings], the .Target.cs line WindowsPlatform.Compiler = WindowsCompiler.EpicClang; and -Compiler=EpicClang, and says that the .Target.cs overrides -Compiler and that static analysis settings override all of these
	/// </summary>
	[TestMethod]
	public void EpicClangEngineRejectsVisualStudioAndNamesFixes()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.EpicClang, s_epicClangVersion, WindowsCompiler.VisualStudio, null, "this installed (Launcher/binary) engine", true));

		StringAssert.Contains(exception.Message, "Compiler Version to Default", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "Compiler=EpicClang under [/Script/WindowsTargetPlatform.WindowsTargetSettings]", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "WindowsPlatform.Compiler = WindowsCompiler.EpicClang;", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "-Compiler=EpicClang", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "overrides the project settings and -Compiler", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "Static analysis, sanitizer, AutoRTFM and instrumentation settings that need another compiler override all of these", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion throws a BuildLogEventException for a VisualStudio2026 engine with VisualStudio2022, whose message names the line Compiler=VisualStudio2026 under [/Script/WindowsTargetPlatform.WindowsTargetSettings], the .Target.cs line WindowsPlatform.Compiler = WindowsCompiler.VisualStudio2026; and -Compiler=VisualStudio2026, and says that the .Target.cs overrides -Compiler
	/// </summary>
	[TestMethod]
	public void NewerVisualStudioEngineRejectsOlderVisualStudioAndNamesFixes()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.VisualStudio2026, null, WindowsCompiler.VisualStudio2022, null, "this installed (Launcher/binary) engine", true));

		StringAssert.Contains(exception.Message, $"Compiler={WindowsCompiler.VisualStudio2026} under [/Script/WindowsTargetPlatform.WindowsTargetSettings]", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, $"WindowsPlatform.Compiler = WindowsCompiler.{WindowsCompiler.VisualStudio2026};", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, $"-Compiler={WindowsCompiler.VisualStudio2026}", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "overrides the project settings and -Compiler", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion for the compiler of a precompiled manifest throws a BuildLogEventException for an EpicClang 23.1.5 engine with VisualStudio, whose message names the .Target.cs line WindowsPlatform.Compiler = WindowsCompiler.EpicClang; and -Compiler=EpicClang but not Compiler Version to Default
	/// </summary>
	[TestMethod]
	public void ManifestMismatchOmitsDefaultAndNamesTargetFix()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.EpicClang, s_epicClangVersion, WindowsCompiler.VisualStudio, null, "the precompiled manifest of module Core", false));

		Assert.DoesNotContain("Compiler Version to Default", exception.Message, StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "WindowsPlatform.Compiler = WindowsCompiler.EpicClang;", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, "-Compiler=EpicClang", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion for the compiler of an installed engine receipt throws a BuildLogEventException whose message names an engine built from source, for an EpicClang 23.1.5 engine with VisualStudio, a VisualStudio2026 engine with VisualStudio2022 and an EpicClang 23.1.5 engine with EpicClang 23.1.6
	/// </summary>
	/// <param name="engineCompiler">Compiler of the engine binaries</param>
	/// <param name="engineCompilerVersion">Version of the engine compiler, or null for none</param>
	/// <param name="currentCompiler">Compiler of the target</param>
	/// <param name="currentCompilerVersion">Version of the compiler of the target, or null for none</param>
	[TestMethod]
	[DataRow(WindowsCompiler.EpicClang, "23.1.5", WindowsCompiler.VisualStudio, null)]
	[DataRow(WindowsCompiler.VisualStudio2026, null, WindowsCompiler.VisualStudio2022, null)]
	[DataRow(WindowsCompiler.EpicClang, "23.1.5", WindowsCompiler.EpicClang, "23.1.6")]
	public void ReceiptMismatchNamesSourceEngine(WindowsCompiler engineCompiler, string? engineCompilerVersion, WindowsCompiler currentCompiler, string? currentCompilerVersion)
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(engineCompiler, ParseOptionalVersion(engineCompilerVersion), currentCompiler, ParseOptionalVersion(currentCompilerVersion), "this installed (Launcher/binary) engine", true));

		StringAssert.Contains(exception.Message, "use an engine built from source", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion for the compiler of a precompiled manifest throws a BuildLogEventException whose message does not name an engine built from source, for an EpicClang 23.1.5 engine with VisualStudio, a VisualStudio2026 engine with VisualStudio2022 and an EpicClang 23.1.5 engine with EpicClang 23.1.6
	/// </summary>
	/// <param name="engineCompiler">Compiler of the engine binaries</param>
	/// <param name="engineCompilerVersion">Version of the engine compiler, or null for none</param>
	/// <param name="currentCompiler">Compiler of the target</param>
	/// <param name="currentCompilerVersion">Version of the compiler of the target, or null for none</param>
	[TestMethod]
	[DataRow(WindowsCompiler.EpicClang, "23.1.5", WindowsCompiler.VisualStudio, null)]
	[DataRow(WindowsCompiler.VisualStudio2026, null, WindowsCompiler.VisualStudio2022, null)]
	[DataRow(WindowsCompiler.EpicClang, "23.1.5", WindowsCompiler.EpicClang, "23.1.6")]
	public void ManifestMismatchOmitsSourceEngine(WindowsCompiler engineCompiler, string? engineCompilerVersion, WindowsCompiler currentCompiler, string? currentCompilerVersion)
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(engineCompiler, ParseOptionalVersion(engineCompilerVersion), currentCompiler, ParseOptionalVersion(currentCompilerVersion), "the precompiled manifest of module Core", false));

		Assert.DoesNotContain("built from source", exception.Message, StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion for the compiler of an installed engine receipt throws a BuildLogEventException for an EpicClang 23.1.5 engine with EpicClang 23.1.6, whose message names setting no compiler version, the line CompilerVersion=23.1.5 under [/Script/WindowsTargetPlatform.WindowsTargetSettings], the .Target.cs line WindowsPlatform.CompilerVersion = "23.1.5"; and -CompilerVersion=23.1.5
	/// </summary>
	[TestMethod]
	public void ReceiptEpicClangVersionMismatchNamesVersionFixes()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.EpicClang, s_epicClangVersion, WindowsCompiler.EpicClang, s_newerEpicClangVersion, "this installed (Launcher/binary) engine", true));

		StringAssert.Contains(exception.Message, "set no compiler version", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, $"CompilerVersion={s_epicClangVersion} under [/Script/WindowsTargetPlatform.WindowsTargetSettings]", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, $"WindowsPlatform.CompilerVersion = \"{s_epicClangVersion}\";", StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, $"-CompilerVersion={s_epicClangVersion}", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion for the compiler of a precompiled manifest throws a BuildLogEventException for an EpicClang 23.1.5 engine with EpicClang 23.1.6, whose message names -CompilerVersion=23.1.5 but not setting no compiler version
	/// </summary>
	[TestMethod]
	public void ManifestEpicClangVersionMismatchOmitsDefaultVersion()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.EpicClang, s_epicClangVersion, WindowsCompiler.EpicClang, s_newerEpicClangVersion, "the precompiled manifest of module Core", false));

		Assert.DoesNotContain("set no compiler version", exception.Message, StringComparison.Ordinal);
		StringAssert.Contains(exception.Message, $"-CompilerVersion={s_epicClangVersion}", StringComparison.Ordinal);
	}

	/// <summary>
	/// Checks that ValidateToolchainVersion throws a BuildLogEventException for a VisualStudio2026 engine with EpicClang 23.1.5, whose message names -Compiler=VisualStudio2026
	/// </summary>
	[TestMethod]
	public void VisualStudioEngineRejectsEpicClangAndNamesCompiler()
	{
		BuildLogEventException exception = Assert.ThrowsExactly<BuildLogEventException>(() => WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.VisualStudio2026, null, WindowsCompiler.EpicClang, s_epicClangVersion));

		StringAssert.Contains(exception.Message, $"-Compiler={WindowsCompiler.VisualStudio2026}", StringComparison.Ordinal);
	}

	/// <summary>
	/// Regression guard: checks that ValidateToolchainVersion does not throw for a VisualStudio engine with VisualStudio, nor for an EpicClang 23.1.5 engine with EpicClang 23.1.5
	/// </summary>
	[TestMethod]
	public void MatchingCompilersPassToolchainValidation()
	{
		WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.VisualStudio, null, WindowsCompiler.VisualStudio, null);
		WindowsPlatform.ValidateToolchainVersion(WindowsCompiler.EpicClang, s_epicClangVersion, WindowsCompiler.EpicClang, s_epicClangVersion);
	}

	/// <summary>
	/// Checks that TryReadInstalledEngineCompiler returns true, EpicClang and 23.1.5 for a receipt that names EpicClang 23.1.5
	/// </summary>
	[TestMethod]
	public void ReceiptNamingEpicClangGivesEngineCompiler()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		FileReference receiptFile = WriteEngineReceipt(new DirectoryReference(testDirectory.TemporaryDirectory), WindowsCompiler.EpicClang, s_epicClangVersion);

		Assert.IsTrue(WindowsPlatform.TryReadInstalledEngineCompiler(receiptFile, out WindowsCompiler engineCompiler, out VersionNumber? engineCompilerVersion));
		Assert.AreEqual(WindowsCompiler.EpicClang, engineCompiler);
		Assert.AreEqual(s_epicClangVersion, engineCompilerVersion);
	}

	/// <summary>
	/// Checks that TryReadInstalledEngineCompiler returns false and no version for a receipt without a compiler
	/// </summary>
	[TestMethod]
	public void ReceiptWithoutCompilerGivesNoEngineCompiler()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		FileReference receiptFile = WriteEngineReceipt(new DirectoryReference(testDirectory.TemporaryDirectory), null, null);

		Assert.IsTrue(FileReference.Exists(receiptFile));
		Assert.IsFalse(WindowsPlatform.TryReadInstalledEngineCompiler(receiptFile, out _, out VersionNumber? engineCompilerVersion));
		Assert.IsNull(engineCompilerVersion);
	}

	/// <summary>
	/// Checks that TryReadInstalledEngineCompiler returns false for a receipt file that does not exist
	/// </summary>
	[TestMethod]
	public void MissingReceiptGivesNoEngineCompiler()
	{
		using SafeTestDirectory testDirectory = TestDirs.Create();
		FileReference receiptFile = FileReference.Combine(new DirectoryReference(testDirectory.TemporaryDirectory), "Missing.target");

		Assert.IsFalse(WindowsPlatform.TryReadInstalledEngineCompiler(receiptFile, out _, out _));
	}

	/// <summary>
	/// Checks that UseInstalledEngineCompiler returns true and sets EpicClang for a target with the default compiler when the EpicClang of the installed engine is valid
	/// </summary>
	[TestMethod]
	public void DefaultCompilerUsesValidInstalledEngineCompiler()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.Default;

		Assert.IsTrue(WindowsPlatform.UseInstalledEngineCompiler(rules, WindowsCompiler.EpicClang, _ => true));
		Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that UseInstalledEngineCompiler returns false and keeps the default compiler of a target when the EpicClang of the installed engine is not valid
	/// </summary>
	[TestMethod]
	public void DefaultCompilerIgnoresInvalidInstalledEngineCompiler()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.Default;

		Assert.IsFalse(WindowsPlatform.UseInstalledEngineCompiler(rules, WindowsCompiler.EpicClang, _ => false));
		Assert.AreEqual(WindowsCompiler.Default, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that UseInstalledEngineCompiler returns false and keeps VisualStudio for a target that selects VisualStudio when the EpicClang of the installed engine is valid
	/// </summary>
	[TestMethod]
	public void SelectedCompilerIgnoresInstalledEngineCompiler()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.VisualStudio;

		Assert.IsFalse(WindowsPlatform.UseInstalledEngineCompiler(rules, WindowsCompiler.EpicClang, _ => true));
		Assert.AreEqual(WindowsCompiler.VisualStudio, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that UseInstalledEngineCompiler returns false and keeps the default compiler of a target for an installed engine built with ClangCustom, without checking whether ClangCustom is valid
	/// </summary>
	[TestMethod]
	public void DefaultCompilerIgnoresClangCustomInstalledEngineCompiler()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.Default;

		Assert.IsFalse(WindowsPlatform.UseInstalledEngineCompiler(rules, WindowsCompiler.ClangCustom, _ => throw new BuildException("ClangCustom needs LLVM_CUSTOM_PATH environment variable to be defined")));
		Assert.AreEqual(WindowsCompiler.Default, rules.WindowsPlatform.Compiler);
	}

	/// <summary>
	/// Checks that UseInstalledEngineCompilerVersion sets CompilerVersion 23.1.5 for an EpicClang target without a compiler version when EpicClang 23.1.5 of the installed engine is valid
	/// </summary>
	[TestMethod]
	public void EpicClangTargetUsesValidInstalledEngineCompilerVersion()
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = WindowsCompiler.EpicClang;
		rules.WindowsPlatform.CompilerVersion = null;

		WindowsPlatform.UseInstalledEngineCompilerVersion(rules, WindowsCompiler.EpicClang, s_epicClangVersion, (_, _) => true);

		Assert.AreEqual(s_epicClangVersion.ToString(), rules.WindowsPlatform.CompilerVersion);
	}

	/// <summary>
	/// Checks that UseInstalledEngineCompilerVersion keeps the compiler version of a target for an EpicClang target that requests 23.1.6, a VisualStudio target, an EpicClang target when EpicClang 23.1.5 of the installed engine is not valid, a VisualStudio2026 target with a VisualStudio2026 14.50.35717 engine, and an EpicClang target with an EpicClang engine without a version
	/// </summary>
	/// <param name="targetCompiler">Compiler of the target</param>
	/// <param name="targetCompilerVersion">Compiler version of the target, or null for none</param>
	/// <param name="engineCompiler">Compiler of the installed engine</param>
	/// <param name="engineCompilerVersion">Version of the compiler of the installed engine, or null for none</param>
	/// <param name="engineCompilerVersionValid">Whether the version of the compiler of the installed engine is valid</param>
	[TestMethod]
	[DataRow(WindowsCompiler.EpicClang, "23.1.6", WindowsCompiler.EpicClang, "23.1.5", true)]
	[DataRow(WindowsCompiler.VisualStudio, null, WindowsCompiler.EpicClang, "23.1.5", true)]
	[DataRow(WindowsCompiler.EpicClang, null, WindowsCompiler.EpicClang, "23.1.5", false)]
	[DataRow(WindowsCompiler.VisualStudio2026, null, WindowsCompiler.VisualStudio2026, "14.50.35717", true)]
	[DataRow(WindowsCompiler.EpicClang, null, WindowsCompiler.EpicClang, null, true)]
	public void InstalledEngineCompilerVersionKeepsTargetVersion(WindowsCompiler targetCompiler, string? targetCompilerVersion, WindowsCompiler engineCompiler, string? engineCompilerVersion, bool engineCompilerVersionValid)
	{
		TargetRules rules = CreateUnvalidatedRules(GameTargetName);
		rules.WindowsPlatform.Compiler = targetCompiler;
		rules.WindowsPlatform.CompilerVersion = targetCompilerVersion;

		WindowsPlatform.UseInstalledEngineCompilerVersion(rules, engineCompiler, ParseOptionalVersion(engineCompilerVersion), (_, _) => engineCompilerVersionValid);

		Assert.AreEqual(targetCompilerVersion, rules.WindowsPlatform.CompilerVersion);
	}

	/// <summary>
	/// Checks that HasValidCompilerVersion returns true for the EpicClang version that TryGetToolChainDir selects for x64, and false for EpicClang 1.0.0
	/// </summary>
	[TestMethod]
	public void SelectedEpicClangVersionIsValidCompilerVersion()
	{
		AssertInconclusiveWithoutCompiler(WindowsCompiler.EpicClang);
		if (!MicrosoftPlatformSDK.TryGetToolChainDir(WindowsCompiler.EpicClang, null, UnrealArch.X64, new TestLogger(), out VersionNumber? selectedVersion, out _, out _))
		{
			Assert.Inconclusive("No EpicClang for x64 runs on this host");
		}

		Assert.IsTrue(MicrosoftPlatformSDK.HasValidCompilerVersion(WindowsCompiler.EpicClang, selectedVersion, UnrealArch.X64, new TestLogger()));
		Assert.IsFalse(MicrosoftPlatformSDK.HasValidCompilerVersion(WindowsCompiler.EpicClang, new VersionNumber(1, 0, 0), UnrealArch.X64, new TestLogger()));
	}

	/// <summary>
	/// Version of the EpicClang compiler in the toolchain validation and receipt tests
	/// </summary>
	private static readonly VersionNumber s_epicClangVersion = new(23, 1, 5);

	/// <summary>
	/// Version of an EpicClang compiler newer than s_epicClangVersion
	/// </summary>
	private static readonly VersionNumber s_newerEpicClangVersion = new(23, 1, 6);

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

	/// <summary>
	/// Parses a version number from a test case
	/// </summary>
	/// <param name="text">The version number, or null for none</param>
	/// <returns>The version number, or null if text is null</returns>
	private static VersionNumber? ParseOptionalVersion(string? text) => text == null ? null : VersionNumber.Parse(text);

	/// <summary>
	/// Writes the receipt of a Win64 Development UnrealEditor target with TargetReceipt.Write
	/// </summary>
	/// <param name="directory">Directory of the receipt</param>
	/// <param name="compiler">Compiler of the receipt, or null for none</param>
	/// <param name="compilerVersion">Version of the compiler, or null for none</param>
	/// <returns>The receipt file</returns>
	private static FileReference WriteEngineReceipt(DirectoryReference directory, WindowsCompiler? compiler, VersionNumber? compilerVersion)
	{
		FileReference receiptFile = FileReference.Combine(directory, "UnrealEditor.target");
		TargetReceipt receipt = new(null, "UnrealEditor", TargetType.Editor, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, new BuildVersion(), new UnrealArchitectures(UnrealArch.X64), false, BuildSettingsVersion.Latest, TargetBuildEnvironment.Shared)
		{
			Compiler = compiler,
			CompilerVersion = compilerVersion,
		};
		receipt.Write(receiptFile);
		return receiptFile;
	}
}
