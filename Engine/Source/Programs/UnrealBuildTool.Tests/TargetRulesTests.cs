// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildBase;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests
{
	[TestClass]
	public class TargetRulesTests
	{
		[TestMethod]
		public void TestTargetRequiresUniqueEnvironmentFirstOrder()
		{
			DirectoryReference testStubsDirectory = TestDirs.Stubs;

			// Generate ephemeral TargetRules & uproject files
			using (SafeTestDirectory testRootDirectory = TestDirs.Create())
			using (SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source")))
			using (SafeTestFile testEditorTargetTestFile = new(File.ReadAllText(Path.Combine(testStubsDirectory.FullName, "TargetStubs", "TestStubEditor.Target.ubttest")), "TestStubEditor.Target.cs", testSourceDirectory.TemporaryDirectory))
			using (SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory))
			{
				FileReference testUproject = new(testUprojectTestFile.TemporaryFile);

				// Generate rules assembly & subsequent targets
				RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStubEditor", false, false, false, null, false, new TestLogger());
				TargetRules testTargetRules = generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, null, new TestLogger());
				string? baseTarget = null;

				// Do not mutate the object
				{
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsFalse(result);
				}

				// Mutate the object against a RequiresUniqueEnvironment
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel;
					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = WarningLevel.Warning;
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsTrue(result);

					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = preWarningLevel;
				}

				// Mutate the object against a RequiresUniqueEnvironment (Clang only)
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.NonTrivialMemAccessWarningLevel;
					testTargetRules.CppCompileWarningSettings.NonTrivialMemAccessWarningLevel = WarningLevel.Warning;
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsTrue(result);

					testTargetRules.CppCompileWarningSettings.NonTrivialMemAccessWarningLevel = preWarningLevel;
				}

				// Mutate the object against a RequiresUniqueEnvironment (Default warning set)
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel;
					testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel = WarningLevel.Error;
					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsTrue(result);

					testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel = WarningLevel.Warning;
					result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsFalse(result);

					testTargetRules.CppCompileWarningSettings.DeprecationWarningLevel = preWarningLevel;
				}

				// Mutate the object against a RequiresUniqueEnvironment, and set bOverrideBuildEnvironment=true
				{
					WarningLevel preWarningLevel = testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel;
					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = WarningLevel.Warning;
					testTargetRules.bOverrideBuildEnvironment = true;

					bool result = testTargetRules.RequiresUniqueEnvironment(generatedTestRulesAssembly, null, [], out baseTarget);

					Assert.IsFalse(result);

					testTargetRules.CppCompileWarningSettings.ShadowVariableWarningLevel = preWarningLevel;
				}
			}
		}

		/// <summary>
		/// Checks that changing a compiler selection member of a validated TestStubEditor at BuildSettingsVersion.V9 (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1") makes RequiresUniqueEnvironment return true with the key WindowsTargetRules.member, and that restoring it returns false
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangeRequiresUniqueFromV9(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V9);

			object? baseValue = ChangeWindowsMember(rules.WindowsPlatform, memberName);
			Dictionary<string, UniqueBuildEnvironmentValue> changedProps = [];
			bool changedResult = rules.RequiresUniqueEnvironment(rulesAssembly, null, changedProps, out _);

			Assert.IsTrue(changedResult);
			Assert.IsTrue(changedProps.ContainsKey($"{nameof(WindowsTargetRules)}.{memberName}"), TargetRules.FormatUniqueEnvironmentProperties(changedProps));

			SetWindowsMember(rules.WindowsPlatform, memberName, baseValue);
			Dictionary<string, UniqueBuildEnvironmentValue> restoredProps = [];
			bool restoredResult = rules.RequiresUniqueEnvironment(rulesAssembly, null, restoredProps, out _);

			Assert.IsFalse(restoredResult, TargetRules.FormatUniqueEnvironmentProperties(restoredProps));
		}

		/// <summary>
		/// Checks that changing a compiler selection member of a validated TestStubEditor at BuildSettingsVersion.V8 (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1") makes RequiresUniqueEnvironment return false and puts only the key WindowsTargetRules.member in warningOnlyProps, where the unchanged target also returns false
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangeOnlyWarnsBeforeV9(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V8);

			Dictionary<string, UniqueBuildEnvironmentValue> unchangedProps = [];
			bool unchangedResult = rules.RequiresUniqueEnvironment(rulesAssembly, null, unchangedProps, out _);

			Assert.IsFalse(unchangedResult, TargetRules.FormatUniqueEnvironmentProperties(unchangedProps));

			ChangeWindowsMember(rules.WindowsPlatform, memberName);
			Dictionary<string, UniqueBuildEnvironmentValue> changedProps = [];
			Dictionary<string, UniqueBuildEnvironmentValue> warningOnlyProps = [];
			bool changedResult = rules.RequiresUniqueEnvironment(rulesAssembly, null, TargetRulesValidationOptions.ValidateTargetOnly, true, changedProps, warningOnlyProps, out _);

			Assert.IsFalse(changedResult, TargetRules.FormatUniqueEnvironmentProperties(changedProps));
			Assert.AreEqual($"{nameof(WindowsTargetRules)}.{memberName}", String.Join(';', warningOnlyProps.Keys));
		}

		/// <summary>
		/// Regression guard: checks that changing WindowsTargetRules.bDynamicDebugging of a validated TestStubEditor at BuildSettingsVersion.V8 makes RequiresUniqueEnvironment return true with that key
		/// </summary>
		[TestMethod]
		public void NonCompilerChangeRequiresUniqueBeforeV9()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V8);

			rules.WindowsPlatform.bDynamicDebugging = !rules.WindowsPlatform.bDynamicDebugging;
			Dictionary<string, UniqueBuildEnvironmentValue> props = [];
			bool result = rules.RequiresUniqueEnvironment(rulesAssembly, null, props, out _);

			Assert.IsTrue(result);
			Assert.AreEqual($"{nameof(WindowsTargetRules)}.{nameof(WindowsTargetRules.bDynamicDebugging)}", String.Join(';', props.Keys));
		}

		/// <summary>
		/// Regression guard: checks that changing WindowsTargetRules.Compiler of a validated TestStubEditor at BuildSettingsVersion.V9 with bOverrideBuildEnvironment makes RequiresUniqueEnvironment return false
		/// </summary>
		[TestMethod]
		public void OverrideBuildEnvironmentAllowsCompilerChange()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V9);

			ChangeWindowsMember(rules.WindowsPlatform, nameof(WindowsTargetRules.Compiler));
			rules.bOverrideBuildEnvironment = true;
			bool result = rules.RequiresUniqueEnvironment(rulesAssembly, null, [], out _);

			Assert.IsFalse(result);
		}

		/// <summary>
		/// Checks that ValidateSharedEnvironment with compiler comparison throws a BuildException that names WindowsTargetRules.member when a compiler selection member of a validated TestStubEditor at BuildSettingsVersion.V9 changes (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1")
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangeFailsSharedEnvironmentFromV9(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V9);

			ChangeWindowsMember(rules.WindowsPlatform, memberName);
			BuildException exception = Assert.ThrowsExactly<BuildException>(() => UEBuildTarget.ValidateSharedEnvironment(rulesAssembly, EditorTargetName, null, true, rules));

			StringAssert.Contains(exception.Message, $"{nameof(WindowsTargetRules)}.{memberName}", StringComparison.Ordinal);
		}

		/// <summary>
		/// Checks that ValidateSharedEnvironment without compiler comparison, as for a precompiled or installed engine, does not throw when a compiler selection member of a validated TestStubEditor at BuildSettingsVersion.V9 changes (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1")
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangePassesSharedEnvironmentWithoutCompilerComparison(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V9);

			ChangeWindowsMember(rules.WindowsPlatform, memberName);
			UEBuildTarget.ValidateSharedEnvironment(rulesAssembly, EditorTargetName, null, false, rules);
		}

		/// <summary>
		/// Checks that ValidateSharedEnvironment with compiler comparison logs one warning that names TestStubEditor and WindowsTargetRules.member when a compiler selection member of a validated TestStubEditor at BuildSettingsVersion.V8 changes (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1")
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangeWarnsInSharedEnvironmentBeforeV9(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V8);
			CapturingLogger logger = new();
			rules.Logger = logger;

			ChangeWindowsMember(rules.WindowsPlatform, memberName);
			UEBuildTarget.ValidateSharedEnvironment(rulesAssembly, EditorTargetName, null, true, rules);

			string[] warnings = GetCompilerSelectionWarnings(logger, memberName);
			Assert.AreEqual(1, warnings.Length, String.Join('\n', warnings));
			StringAssert.Contains(warnings[0], EditorTargetName, StringComparison.Ordinal);
		}

		/// <summary>
		/// Checks that ValidateSharedEnvironment without compiler comparison, as for a precompiled or installed engine, logs no warning that names WindowsTargetRules.member when a compiler selection member of a validated TestStubEditor at BuildSettingsVersion.V8 changes (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1")
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangeGivesNoWarningWithoutCompilerComparison(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, EditorTargetName, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V8);
			CapturingLogger logger = new();
			rules.Logger = logger;

			ChangeWindowsMember(rules.WindowsPlatform, memberName);
			UEBuildTarget.ValidateSharedEnvironment(rulesAssembly, EditorTargetName, null, false, rules);

			string[] warnings = GetCompilerSelectionWarnings(logger, memberName);
			Assert.AreEqual(0, warnings.Length, String.Join('\n', warnings));
		}

		/// <summary>
		/// Checks that TestStubEditorUniqueIfNeeded, which sets BuildEnvironment = UniqueIfNeeded and no compiler settings, resolves to Shared after CreateTargetRules; the old code resolved it to Unique
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededTargetWithoutChangesResolvesShared()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, UniqueIfNeededTargetName, out _);

			Assert.AreEqual(TargetBuildEnvironment.Shared, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that TestStubEditorUniqueIfNeededPinnedCompiler, which sets BuildEnvironment = UniqueIfNeeded, DefaultBuildSettings = BuildSettingsVersion.V8 and WindowsPlatform.Compiler = WindowsCompiler.VisualStudio, resolves to Unique after CreateTargetRules
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededPinnedCompilerBeforeV9ResolvesUnique()
		{
			AssertInconclusiveWithoutVisualStudio();

			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, PinnedCompilerTargetName, out _);

			Assert.AreEqual(TargetBuildEnvironment.Unique, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that TestStubEditorUniqueIfNeeded created with the arguments -Compiler=VisualStudio resolves to Shared after CreateTargetRules
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededWithCompilerArgumentResolvesShared()
		{
			AssertInconclusiveWithoutVisualStudio();

			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, UniqueIfNeededTargetName, out _, "-Compiler=VisualStudio");

			Assert.AreEqual(TargetBuildEnvironment.Shared, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that TestStubEditorUniqueIfNeededPreferredCompilers, which sets BuildEnvironment = UniqueIfNeeded and WindowsPlatform.PreferredCompilers = ["Clang"], resolves to Unique after CreateTargetRules
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededPreferredCompilersResolvesUnique()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, PreferredCompilersTargetName, out _);

			Assert.AreEqual(TargetBuildEnvironment.Unique, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that unvalidated TestStubEditorUniqueIfNeeded with the arguments -Define:MY_FLAG=1 resolves to Unique in UpdateBuildEnvironmentIfNeeded for a precompiled engine, whose base target has no command line
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededWithDefineOnPrecompiledEngineResolvesUnique()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			string[] arguments = ["-Define:MY_FLAG=1"];
			TargetRules rules = CreateStubTargetRules(testRootDirectory, UniqueIfNeededTargetName, UnrealTargetPlatform.Win64, TargetRulesValidationOptions.ValidateNothing, out RulesAssembly rulesAssembly, arguments);

			rules.UpdateBuildEnvironmentIfNeeded(rulesAssembly, new CommandLineArguments(arguments), true, new TestLogger());

			Assert.AreEqual(TargetBuildEnvironment.Unique, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that unvalidated TestStubEditorUniqueIfNeededPinnedCompiler, which sets WindowsPlatform.Compiler = WindowsCompiler.VisualStudio, resolves to Shared in UpdateBuildEnvironmentIfNeeded for a precompiled engine
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededPinnedCompilerOnPrecompiledEngineResolvesShared()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, PinnedCompilerTargetName, UnrealTargetPlatform.Win64, TargetRulesValidationOptions.ValidateNothing, out RulesAssembly rulesAssembly);

			rules.UpdateBuildEnvironmentIfNeeded(rulesAssembly, new CommandLineArguments([]), true, new TestLogger());

			Assert.AreEqual(TargetBuildEnvironment.Shared, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that unvalidated TestStubEditorUniqueIfNeeded with the arguments -Define:MY_FLAG=1 resolves to Shared in UpdateBuildEnvironmentIfNeeded, when its read-only project assembly has the root directory, which holds the engine directory, and the engine assembly is not read-only
		/// </summary>
		[TestMethod]
		public void UniqueIfNeededWithDefineInProjectHoldingEngineResolvesShared()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			string[] arguments = ["-Define:MY_FLAG=1"];
			FileReference projectFile = CopyStubProject(testRootDirectory, UniqueIfNeededTargetName, out FileReference targetFile);
			RulesAssembly engineAssembly = RulesCompiler.CreateEngineRulesAssembly(false, false, false, new TestLogger());
			RulesAssembly rulesAssembly = new(new RulesScope("TestProject", engineAssembly._scope), [Unreal.RootDirectory], [], new Dictionary<FileReference, ModuleRulesContext>(), [targetFile], FileReference.Combine(projectFile.Directory, "TestProject.dll"), containsEngineModules: false, defaultBuildSettings: null, readOnly: true, skipCompile: false, forceCompile: false, engineAssembly, new TestLogger());
			TargetRules rules = rulesAssembly.CreateTargetRules(UniqueIfNeededTargetName, UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, projectFile, new CommandLineArguments(arguments), new TestLogger(), false, TargetRulesValidationOptions.ValidateNothing);

			rules.UpdateBuildEnvironmentIfNeeded(rulesAssembly, new CommandLineArguments(arguments), new TestLogger());

			Assert.AreEqual(TargetBuildEnvironment.Shared, rules.BuildEnvironment);
		}

		/// <summary>
		/// Checks that changing a compiler selection member of an unvalidated TestStub game for Android at BuildSettingsVersion.V9 (a compiler to ClangCustom, or Clang when it is ClangCustom, and a version to "0.0.1") leaves WindowsTargetRules.member out of the properties and warnings of RequiresUniqueEnvironment
		/// </summary>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		[TestMethod]
		[DataRow(nameof(WindowsTargetRules.Compiler))]
		[DataRow(nameof(WindowsTargetRules.ToolChain))]
		[DataRow(nameof(WindowsTargetRules.CompilerVersion))]
		[DataRow(nameof(WindowsTargetRules.ToolchainVersion))]
		public void CompilerSelectionChangeIgnoredOffMicrosoftPlatforms(string memberName)
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			TargetRules rules = CreateStubTargetRules(testRootDirectory, GameTargetName, UnrealTargetPlatform.Android, TargetRulesValidationOptions.ValidateNothing, out RulesAssembly rulesAssembly);
			SetDefaultBuildSettings(rules, BuildSettingsVersion.V9);

			ChangeWindowsMember(rules.WindowsPlatform, memberName);
			Dictionary<string, UniqueBuildEnvironmentValue> props = [];
			Dictionary<string, UniqueBuildEnvironmentValue> warningOnlyProps = [];
			rules.RequiresUniqueEnvironment(rulesAssembly, null, TargetRulesValidationOptions.ValidateNothing, true, props, warningOnlyProps, out _);

			string key = $"{nameof(WindowsTargetRules)}.{memberName}";
			Assert.IsFalse(props.ContainsKey(key), TargetRules.FormatUniqueEnvironmentProperties(props));
			Assert.IsFalse(warningOnlyProps.ContainsKey(key), TargetRules.FormatUniqueEnvironmentProperties(warningOnlyProps));
		}

		/// <summary>
		/// Name of the stub monolithic game target
		/// </summary>
		private const string GameTargetName = "TestStub";

		/// <summary>
		/// Name of the stub editor target
		/// </summary>
		private const string EditorTargetName = "TestStubEditor";

		/// <summary>
		/// Name of the stub editor target that sets BuildEnvironment = UniqueIfNeeded
		/// </summary>
		private const string UniqueIfNeededTargetName = "TestStubEditorUniqueIfNeeded";

		/// <summary>
		/// Name of the stub editor target that sets BuildEnvironment = UniqueIfNeeded, BuildSettingsVersion.V8 and WindowsCompiler.VisualStudio
		/// </summary>
		private const string PinnedCompilerTargetName = "TestStubEditorUniqueIfNeededPinnedCompiler";

		/// <summary>
		/// Name of the stub editor target that sets BuildEnvironment = UniqueIfNeeded and WindowsPlatform.PreferredCompilers = ["Clang"]
		/// </summary>
		private const string PreferredCompilersTargetName = "TestStubEditorUniqueIfNeededPreferredCompilers";

		/// <summary>
		/// Ends the test as inconclusive when the VisualStudio compiler is not installed for x64
		/// </summary>
		private static void AssertInconclusiveWithoutVisualStudio()
		{
			if (!MicrosoftPlatformSDK.HasValidCompiler(WindowsCompiler.VisualStudio, UnrealArch.X64, new TestLogger()))
			{
				Assert.Inconclusive("No valid VisualStudio compiler is installed for x64");
			}
		}

		/// <summary>
		/// Gets the warnings of a logger that name a compiler selection member of WindowsTargetRules
		/// </summary>
		/// <param name="logger">The logger</param>
		/// <param name="memberName">Name of the WindowsTargetRules member</param>
		/// <returns>The messages of the warnings that contain WindowsTargetRules.member, or an empty array when there are none</returns>
		private static string[] GetCompilerSelectionWarnings(CapturingLogger logger, string memberName) => [.. logger.Entries.Where(x => x.Level == LogLevel.Warning && x.Message.Contains($"{nameof(WindowsTargetRules)}.{memberName}", StringComparison.Ordinal)).Select(x => x.Message)];

		/// <summary>
		/// Logger that records the level and the formatted message of each log call
		/// </summary>
		private sealed class CapturingLogger : ILogger
		{
			/// <summary>
			/// The level and the message of each log call, in call order
			/// </summary>
			public List<(LogLevel Level, string Message)> Entries { get; } = [];

			/// <inheritdoc/>
			public IDisposable? BeginScope<TState>(TState state) where TState : notnull => null;

			/// <inheritdoc/>
			public bool IsEnabled(LogLevel logLevel) => true;

			/// <inheritdoc/>
			public void Log<TState>(LogLevel logLevel, EventId eventId, TState state, Exception? exception, Func<TState, Exception?, string> formatter) => Entries.Add((logLevel, formatter(state, exception)));
		}

		/// <summary>
		/// Compiles the rules assembly of a temporary project that holds a stub target, and creates the validated Win64 Development rules of the target
		/// </summary>
		/// <param name="testRootDirectory">Root directory of the temporary project</param>
		/// <param name="targetName">Name of the stub target</param>
		/// <param name="rulesAssembly">Receives the rules assembly of the project</param>
		/// <param name="arguments">Command line arguments of the target</param>
		/// <returns>The rules</returns>
		private static TargetRules CreateStubTargetRules(SafeTestDirectory testRootDirectory, string targetName, out RulesAssembly rulesAssembly, params string[] arguments) => CreateStubTargetRules(testRootDirectory, targetName, UnrealTargetPlatform.Win64, TargetRulesValidationOptions.ValidateTargetAndSDK, out rulesAssembly, arguments);

		/// <summary>
		/// Compiles the rules assembly of a temporary project that holds a stub target, and creates the Development rules of the target for a platform
		/// </summary>
		/// <param name="testRootDirectory">Root directory of the temporary project</param>
		/// <param name="targetName">Name of the stub target</param>
		/// <param name="platform">Platform of the rules</param>
		/// <param name="validationOptions">Validation of the rules</param>
		/// <param name="rulesAssembly">Receives the rules assembly of the project</param>
		/// <param name="arguments">Command line arguments of the target</param>
		/// <returns>The rules</returns>
		private static TargetRules CreateStubTargetRules(SafeTestDirectory testRootDirectory, string targetName, UnrealTargetPlatform platform, TargetRulesValidationOptions validationOptions, out RulesAssembly rulesAssembly, params string[] arguments)
		{
			FileReference projectFile = CopyStubProject(testRootDirectory, targetName, out _);
			rulesAssembly = RulesCompiler.CreateTargetRulesAssembly(projectFile, targetName, false, false, false, null, false, new TestLogger());
			return rulesAssembly.CreateTargetRules(targetName, platform, UnrealTargetConfiguration.Development, null, projectFile, new CommandLineArguments(arguments), new TestLogger(), false, validationOptions);
		}

		/// <summary>
		/// Copies a stub target and a stub project file into a temporary project
		/// </summary>
		/// <param name="testRootDirectory">Root directory of the temporary project</param>
		/// <param name="targetName">Name of the stub target</param>
		/// <param name="targetFile">Receives the target file in the project</param>
		/// <returns>The project file</returns>
		private static FileReference CopyStubProject(SafeTestDirectory testRootDirectory, string targetName, out FileReference targetFile)
		{
			DirectoryReference rootDirectory = new(testRootDirectory.TemporaryDirectory);
			DirectoryReference sourceDirectory = DirectoryReference.Combine(rootDirectory, "Source");
			DirectoryReference.CreateDirectory(sourceDirectory);
			targetFile = FileReference.Combine(sourceDirectory, $"{targetName}.Target.cs");
			FileReference.Copy(FileReference.Combine(TestDirs.Stubs, "TargetStubs", $"{targetName}.Target.ubttest"), targetFile);
			FileReference projectFile = FileReference.Combine(rootDirectory, $"TestStub_{Guid.NewGuid():N}.uproject");
			FileReference.Copy(FileReference.Combine(TestDirs.Stubs, "UprojectStubs", "TestStub.uproject.ubttest"), projectFile);
			return projectFile;
		}

		/// <summary>
		/// Sets DefaultBuildSettings of validated rules, and keeps the values of the compared members whose defaults depend on it
		/// </summary>
		/// <param name="rules">The rules</param>
		/// <param name="version">The build settings version</param>
		private static void SetDefaultBuildSettings(TargetRules rules, BuildSettingsVersion version)
		{
			int? structMemberAlignment = rules.WindowsPlatform.StructMemberAlignment;
			WarningLevel suggestOverrideWarningLevel = rules.CppCompileWarningSettings.SuggestOverrideWarningLevel;
			rules.DefaultBuildSettings = version;
			rules.WindowsPlatform.StructMemberAlignment = structMemberAlignment;
			rules.CppCompileWarningSettings.SuggestOverrideWarningLevel = suggestOverrideWarningLevel;
		}

		/// <summary>
		/// Changes a compiler selection member of Windows rules to a value that differs from its current value
		/// </summary>
		/// <param name="windowsRules">The Windows rules</param>
		/// <param name="memberName">Name of the member</param>
		/// <returns>The previous value of the member</returns>
		private static object? ChangeWindowsMember(WindowsTargetRules windowsRules, string memberName)
		{
			object? previousValue = GetWindowsMember(windowsRules, memberName);
			object changedValue = previousValue is WindowsCompiler compiler ? (compiler == WindowsCompiler.ClangCustom ? WindowsCompiler.Clang : WindowsCompiler.ClangCustom) : "0.0.1";
			SetWindowsMember(windowsRules, memberName, changedValue);
			return previousValue;
		}

		/// <summary>
		/// Gets a compiler selection member of Windows rules
		/// </summary>
		/// <param name="windowsRules">The Windows rules</param>
		/// <param name="memberName">Name of the member</param>
		/// <returns>The value of the member</returns>
		private static object? GetWindowsMember(WindowsTargetRules windowsRules, string memberName)
		{
			switch (memberName)
			{
				case nameof(WindowsTargetRules.Compiler):
					return windowsRules.Compiler;
				case nameof(WindowsTargetRules.ToolChain):
					return windowsRules.ToolChain;
				case nameof(WindowsTargetRules.CompilerVersion):
					return windowsRules.CompilerVersion;
				case nameof(WindowsTargetRules.ToolchainVersion):
					return windowsRules.ToolchainVersion;
				default:
					throw new ArgumentException($"{memberName} is not a compiler selection member of WindowsTargetRules", nameof(memberName));
			}
		}

		/// <summary>
		/// Sets a compiler selection member of Windows rules
		/// </summary>
		/// <param name="windowsRules">The Windows rules</param>
		/// <param name="memberName">Name of the member</param>
		/// <param name="value">The value</param>
		private static void SetWindowsMember(WindowsTargetRules windowsRules, string memberName, object? value)
		{
			switch (memberName)
			{
				case nameof(WindowsTargetRules.Compiler) when value is WindowsCompiler compiler:
					windowsRules.Compiler = compiler;
					break;
				case nameof(WindowsTargetRules.ToolChain) when value is WindowsCompiler toolChain:
					windowsRules.ToolChain = toolChain;
					break;
				case nameof(WindowsTargetRules.CompilerVersion):
					windowsRules.CompilerVersion = (string?)value;
					break;
				case nameof(WindowsTargetRules.ToolchainVersion):
					windowsRules.ToolchainVersion = (string?)value;
					break;
				default:
					throw new ArgumentException($"{memberName} is not a compiler selection member of WindowsTargetRules that takes {value}", nameof(memberName));
			}
		}

		/// <summary>
		/// A TargetRules sub-object only receives command line arguments and config file settings if its member
		/// is marked [ConfigSubObject], because that is what puts it in GetConfigurableObjects().
		/// </summary>
		[TestMethod]
		public void TestAutoRTFMSettingsAreConfigurable()
		{
			DirectoryReference testStubsDirectory = TestDirs.Stubs;

			// Generate ephemeral TargetRules & uproject files
			using (SafeTestDirectory testRootDirectory = TestDirs.Create())
			using (SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source")))
			using (SafeTestFile testEditorTargetTestFile = new(File.ReadAllText(Path.Combine(testStubsDirectory.FullName, "TargetStubs", "TestStubEditor.Target.ubttest")), "TestStubEditor.Target.cs", testSourceDirectory.TemporaryDirectory))
			using (SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory))
			{
				FileReference testUproject = new(testUprojectTestFile.TemporaryFile);
				RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStubEditor", false, false, false, null, false, new TestLogger());

				{
					TargetRules defaultTargetRules = generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, null, new TestLogger());

					Assert.IsFalse(defaultTargetRules.AutoRTFM.EnableModuleDefaults);
				}

				{
					CommandLineArguments arguments = new(["-AutoRTFMModuleDefaults"]);
					TargetRules enabledTargetRules = generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, arguments, new TestLogger());

					Assert.IsTrue(enabledTargetRules.AutoRTFM.EnableModuleDefaults);
					Assert.IsFalse(arguments.GetUnusedArguments().Any());
				}

				{
					CommandLineArguments arguments = new(["-NoAutoRTFMModuleDefaults"]);
					TargetRules disabledTargetRules = generatedTestRulesAssembly.CreateTargetRules("TestStubEditor", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, arguments, new TestLogger());

					Assert.IsFalse(disabledTargetRules.AutoRTFM.EnableModuleDefaults);
					Assert.IsFalse(arguments.GetUnusedArguments().Any());
				}
			}
		}

		[TestMethod]
		public void TestConfigValueTrackerReadsWithTargetArguments()
		{
			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			using SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(Path.Combine(testRootDirectory.TemporaryDirectory, "Source"));
			using SafeTestFile testTargetTestFile = new(File.ReadAllText(Path.Combine(TestDirs.Stubs.FullName, "TargetStubs", "TestStub.Target.ubttest")), "TestStub.Target.cs", testSourceDirectory.TemporaryDirectory);
			using SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory);
			FileReference testUproject = new(testUprojectTestFile.TemporaryFile);
			DirectoryReference configDirectory = DirectoryReference.Combine(testUproject.Directory, "Config");
			FileReference engineIni = FileReference.Combine(configDirectory, "DefaultEngine.ini");
			DirectoryReference.CreateDirectory(configDirectory);
			File.WriteAllText(engineIni.FullName, "[S]\nK=1\nJ=1\n");
			ConfigCache.InvalidateCaches();
			RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStub", false, false, false, null, false, new TestLogger());

			ReadOnlyTargetRules rules = new(generatedTestRulesAssembly.CreateTargetRules("TestStub", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, new CommandLineArguments(["-ini:Engine:[S]:K=9"]), new TestLogger()));
			Assert.IsTrue(rules.ConfigValueTracker.TryGetValues(ConfigHierarchyType.Engine, testUproject.Directory, UnrealTargetPlatform.Win64, "S", "K", out IReadOnlyList<string>? overriddenValues));
			Assert.AreEqual("9", String.Join(",", overriddenValues));
			Assert.IsTrue(rules.ConfigValueTracker.TryGetValues(ConfigHierarchyType.Engine, testUproject.Directory, UnrealTargetPlatform.Win64, "S", "J", out IReadOnlyList<string>? fileValues));
			Assert.AreEqual("1", String.Join(",", fileValues));
			Assert.IsTrue(rules.ConfigValueTracker.IsValid(), "unchanged");

			File.WriteAllText(engineIni.FullName, "[S]\nK=5\nJ=1\n");
			ConfigCache.InvalidateCaches();
			Assert.IsTrue(rules.ConfigValueTracker.IsValid(), "after an edit of the key the target's -ini: argument overrides");

			File.WriteAllText(engineIni.FullName, "[S]\nK=5\nJ=2\n");
			ConfigCache.InvalidateCaches();
			Assert.IsFalse(rules.ConfigValueTracker.IsValid(), "after an edit of a key the target's arguments do not override");
		}

		/// <summary>
		/// Regression guard: checks that Compiler=EpicClang under [/Script/WindowsTargetPlatform.WindowsTargetSettings] in the DefaultEngine.ini of a project gives WindowsPlatform.Compiler EpicClang for the unvalidated Win64 Development rules of TestStub
		/// </summary>
		[TestMethod]
		public void ProjectIniCompilerEpicClangSetsWindowsCompiler()
		{
			if (XmlConfig.TryGetValue(typeof(WindowsTargetRules), nameof(WindowsTargetRules.Compiler), out _))
			{
				Assert.Inconclusive("BuildConfiguration.xml sets WindowsPlatform.Compiler, which overrides the project settings");
			}

			using SafeTestDirectory testRootDirectory = TestDirs.Create();
			using SafeTestDirectory testSourceDirectory = SafeTestDirectory.CreateTestDirectory(DirectoryReference.Combine(new DirectoryReference(testRootDirectory.TemporaryDirectory), "Source").FullName);
			using SafeTestFile testTargetTestFile = new(FileReference.ReadAllText(FileReference.Combine(TestDirs.Stubs, "TargetStubs", "TestStub.Target.ubttest")), "TestStub.Target.cs", testSourceDirectory.TemporaryDirectory);
			using SafeTestFile testUprojectTestFile = TestDirs.CreateUniqueUproject(testRootDirectory.TemporaryDirectory);
			FileReference testUproject = new(testUprojectTestFile.TemporaryFile);
			DirectoryReference configDirectory = DirectoryReference.Combine(testUproject.Directory, "Config");
			DirectoryReference.CreateDirectory(configDirectory);
			FileReference.WriteAllText(FileReference.Combine(configDirectory, "DefaultEngine.ini"), "[/Script/WindowsTargetPlatform.WindowsTargetSettings]\nCompiler=EpicClang\n");
			ConfigCache.InvalidateCaches();
			RulesAssembly generatedTestRulesAssembly = RulesCompiler.CreateTargetRulesAssembly(testUproject, "TestStub", false, false, false, null, false, new TestLogger());

			TargetRules rules = generatedTestRulesAssembly.CreateTargetRules("TestStub", UnrealTargetPlatform.Win64, UnrealTargetConfiguration.Development, null, testUproject, null, new TestLogger(), false, TargetRulesValidationOptions.ValidateNothing);

			Assert.AreEqual(WindowsCompiler.EpicClang, rules.WindowsPlatform.Compiler);
		}
	}
}