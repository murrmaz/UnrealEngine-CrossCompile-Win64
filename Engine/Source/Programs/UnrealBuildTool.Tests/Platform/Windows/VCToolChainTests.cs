// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using Microsoft.VisualStudio.TestTools.UnitTesting;
using UnrealBuildTool.Tests.TestUtilities;

namespace UnrealBuildTool.Tests;

/// <summary>
/// Tests the compile pdb check, the debug info argument and the assembly file check of VCToolChain
/// </summary>
[TestClass]
public class VCToolChainTests
{
	/// <summary>
	/// Checks that a Clang, EpicClang, ClangCustom or Intel compile writes no compile pdb with UsePDBFiles and with SupportEditAndContinue
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="usePdbFiles">Value of UsePDBFiles</param>
	/// <param name="supportEditAndContinue">Value of SupportEditAndContinue</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Clang, true, false)]
	[DataRow(WindowsCompiler.Clang, false, true)]
	[DataRow(WindowsCompiler.EpicClang, true, false)]
	[DataRow(WindowsCompiler.EpicClang, false, true)]
	[DataRow(WindowsCompiler.ClangCustom, true, false)]
	[DataRow(WindowsCompiler.ClangCustom, false, true)]
	[DataRow(WindowsCompiler.Intel, true, false)]
	[DataRow(WindowsCompiler.Intel, false, true)]
	public void ClangCompileWithPdbSettingWritesNoCompilePdb(WindowsCompiler compiler, bool usePdbFiles, bool supportEditAndContinue)
	{
		Assert.IsFalse(VCToolChain.UsesCompilePdb(compiler, CreateCompileEnvironment(usePdbFiles, supportEditAndContinue)));
	}

	/// <summary>
	/// Regression guard: checks that a VisualStudio2022 or VisualStudio2026 compile writes a compile pdb with UsePDBFiles and with SupportEditAndContinue
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="usePdbFiles">Value of UsePDBFiles</param>
	/// <param name="supportEditAndContinue">Value of SupportEditAndContinue</param>
	[TestMethod]
	[DataRow(WindowsCompiler.VisualStudio2022, true, false)]
	[DataRow(WindowsCompiler.VisualStudio2022, false, true)]
	[DataRow(WindowsCompiler.VisualStudio2026, true, false)]
	[DataRow(WindowsCompiler.VisualStudio2026, false, true)]
	public void MsvcCompileWithPdbSettingWritesCompilePdb(WindowsCompiler compiler, bool usePdbFiles, bool supportEditAndContinue)
	{
		Assert.IsTrue(VCToolChain.UsesCompilePdb(compiler, CreateCompileEnvironment(usePdbFiles, supportEditAndContinue)));
	}

	/// <summary>
	/// Regression guard: checks that a compile writes no compile pdb for each compiler other than the obsolete VisualStudioUnsupported without UsePDBFiles and SupportEditAndContinue
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Default)]
	[DataRow(WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.Intel)]
	[DataRow(WindowsCompiler.VisualStudio2022)]
	[DataRow(WindowsCompiler.VisualStudio2026)]
	public void NoCompilePdbWithoutPdbSettings(WindowsCompiler compiler)
	{
		Assert.IsFalse(VCToolChain.UsesCompilePdb(compiler, CreateCompileEnvironment(false, false)));
	}

	/// <summary>
	/// Checks that the debug info argument of a Clang, EpicClang, ClangCustom or Intel compile is /Z7 with UsePDBFiles and with SupportEditAndContinue
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="usePdbFiles">Value of UsePDBFiles</param>
	/// <param name="supportEditAndContinue">Value of SupportEditAndContinue</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Clang, true, false)]
	[DataRow(WindowsCompiler.Clang, false, true)]
	[DataRow(WindowsCompiler.EpicClang, true, false)]
	[DataRow(WindowsCompiler.EpicClang, false, true)]
	[DataRow(WindowsCompiler.ClangCustom, true, false)]
	[DataRow(WindowsCompiler.ClangCustom, false, true)]
	[DataRow(WindowsCompiler.Intel, true, false)]
	[DataRow(WindowsCompiler.Intel, false, true)]
	public void ClangDebugInfoIsZ7WithPdbSettings(WindowsCompiler compiler, bool usePdbFiles, bool supportEditAndContinue)
	{
		Assert.AreEqual("/Z7", VCToolChain.GetDebugInfoArgument(compiler, CreateCompileEnvironment(usePdbFiles, supportEditAndContinue)));
	}

	/// <summary>
	/// Regression guard: checks that the debug info argument of a Default, VisualStudio2022 or VisualStudio2026 compile is /Zi with UsePDBFiles and /ZI with SupportEditAndContinue
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="usePdbFiles">Value of UsePDBFiles</param>
	/// <param name="supportEditAndContinue">Value of SupportEditAndContinue</param>
	/// <param name="expected">Expected argument</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Default, true, false, "/Zi")]
	[DataRow(WindowsCompiler.Default, false, true, "/ZI")]
	[DataRow(WindowsCompiler.VisualStudio2022, true, false, "/Zi")]
	[DataRow(WindowsCompiler.VisualStudio2022, false, true, "/ZI")]
	[DataRow(WindowsCompiler.VisualStudio2026, true, false, "/Zi")]
	[DataRow(WindowsCompiler.VisualStudio2026, false, true, "/ZI")]
	public void MsvcDebugInfoIsZiOrZIWithPdbSettings(WindowsCompiler compiler, bool usePdbFiles, bool supportEditAndContinue, string expected)
	{
		Assert.AreEqual(expected, VCToolChain.GetDebugInfoArgument(compiler, CreateCompileEnvironment(usePdbFiles, supportEditAndContinue)));
	}

	/// <summary>
	/// Checks that a Clang, EpicClang, ClangCustom or Intel compile writes an assembly file with WithAssembly and without static analysis, AllowLTCG, PGOProfile and PGOOptimize
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.Intel)]
	public void ClangCompileWithAssemblyWritesAssemblyFile(WindowsCompiler compiler) => Assert.IsTrue(VCToolChain.WritesAssemblyFile(compiler, CreateAssemblyCompileEnvironment(true, false, false, false), false));

	/// <summary>
	/// Checks that a Clang, EpicClang, ClangCustom or Intel compile writes no assembly file with WithAssembly, without static analysis and with AllowLTCG, PGOProfile or PGOOptimize
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="allowLtcg">Value of AllowLTCG</param>
	/// <param name="pgoProfile">Value of PGOProfile</param>
	/// <param name="pgoOptimize">Value of PGOOptimize</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Clang, true, false, false)]
	[DataRow(WindowsCompiler.Clang, false, true, false)]
	[DataRow(WindowsCompiler.Clang, false, false, true)]
	[DataRow(WindowsCompiler.EpicClang, true, false, false)]
	[DataRow(WindowsCompiler.EpicClang, false, true, false)]
	[DataRow(WindowsCompiler.EpicClang, false, false, true)]
	[DataRow(WindowsCompiler.ClangCustom, true, false, false)]
	[DataRow(WindowsCompiler.ClangCustom, false, true, false)]
	[DataRow(WindowsCompiler.ClangCustom, false, false, true)]
	[DataRow(WindowsCompiler.Intel, true, false, false)]
	[DataRow(WindowsCompiler.Intel, false, true, false)]
	[DataRow(WindowsCompiler.Intel, false, false, true)]
	public void ClangLtoCompileWithAssemblyWritesNoAssemblyFile(WindowsCompiler compiler, bool allowLtcg, bool pgoProfile, bool pgoOptimize) => Assert.IsFalse(VCToolChain.WritesAssemblyFile(compiler, CreateAssemblyCompileEnvironment(true, allowLtcg, pgoProfile, pgoOptimize), false));

	/// <summary>
	/// Regression guard: checks that a VisualStudio2022 or VisualStudio2026 compile writes an assembly file with WithAssembly and without static analysis, without and with AllowLTCG, PGOProfile or PGOOptimize
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="allowLtcg">Value of AllowLTCG</param>
	/// <param name="pgoProfile">Value of PGOProfile</param>
	/// <param name="pgoOptimize">Value of PGOOptimize</param>
	[TestMethod]
	[DataRow(WindowsCompiler.VisualStudio2022, false, false, false)]
	[DataRow(WindowsCompiler.VisualStudio2022, true, false, false)]
	[DataRow(WindowsCompiler.VisualStudio2022, false, true, false)]
	[DataRow(WindowsCompiler.VisualStudio2022, false, false, true)]
	[DataRow(WindowsCompiler.VisualStudio2026, false, false, false)]
	[DataRow(WindowsCompiler.VisualStudio2026, true, false, false)]
	[DataRow(WindowsCompiler.VisualStudio2026, false, true, false)]
	[DataRow(WindowsCompiler.VisualStudio2026, false, false, true)]
	public void MsvcCompileWithAssemblyWritesAssemblyFile(WindowsCompiler compiler, bool allowLtcg, bool pgoProfile, bool pgoOptimize) => Assert.IsTrue(VCToolChain.WritesAssemblyFile(compiler, CreateAssemblyCompileEnvironment(true, allowLtcg, pgoProfile, pgoOptimize), false));

	/// <summary>
	/// Checks that a Clang, EpicClang, ClangCustom or Intel compile writes no assembly file with WithAssembly and static analysis
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Clang)]
	[DataRow(WindowsCompiler.EpicClang)]
	[DataRow(WindowsCompiler.ClangCustom)]
	[DataRow(WindowsCompiler.Intel)]
	public void ClangAnalysisCompileWithAssemblyWritesNoAssemblyFile(WindowsCompiler compiler) => Assert.IsFalse(VCToolChain.WritesAssemblyFile(compiler, CreateAssemblyCompileEnvironment(true, false, false, false), true));

	/// <summary>
	/// Regression guard: checks that a VisualStudio2022 or VisualStudio2026 compile writes an assembly file with WithAssembly and static analysis
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	[TestMethod]
	[DataRow(WindowsCompiler.VisualStudio2022)]
	[DataRow(WindowsCompiler.VisualStudio2026)]
	public void MsvcAnalysisCompileWithAssemblyWritesAssemblyFile(WindowsCompiler compiler) => Assert.IsTrue(VCToolChain.WritesAssemblyFile(compiler, CreateAssemblyCompileEnvironment(true, false, false, false), true));

	/// <summary>
	/// Regression guard: checks that a compile writes no assembly file for each compiler other than the obsolete VisualStudioUnsupported without WithAssembly, without and with static analysis
	/// </summary>
	/// <param name="compiler">Compiler of the target</param>
	/// <param name="isAnalyzing">Whether the compile runs static analysis</param>
	[TestMethod]
	[DataRow(WindowsCompiler.Default, false)]
	[DataRow(WindowsCompiler.Default, true)]
	[DataRow(WindowsCompiler.Clang, false)]
	[DataRow(WindowsCompiler.Clang, true)]
	[DataRow(WindowsCompiler.EpicClang, false)]
	[DataRow(WindowsCompiler.EpicClang, true)]
	[DataRow(WindowsCompiler.ClangCustom, false)]
	[DataRow(WindowsCompiler.ClangCustom, true)]
	[DataRow(WindowsCompiler.Intel, false)]
	[DataRow(WindowsCompiler.Intel, true)]
	[DataRow(WindowsCompiler.VisualStudio2022, false)]
	[DataRow(WindowsCompiler.VisualStudio2022, true)]
	[DataRow(WindowsCompiler.VisualStudio2026, false)]
	[DataRow(WindowsCompiler.VisualStudio2026, true)]
	public void NoAssemblyFileWithoutWithAssembly(WindowsCompiler compiler, bool isAnalyzing) => Assert.IsFalse(VCToolChain.WritesAssemblyFile(compiler, CreateAssemblyCompileEnvironment(false, false, false, false), isAnalyzing));

	/// <summary>
	/// Creates a Win64 x64 Development compile environment with the pdb settings that UEBuildTarget copies from the rules of a target
	/// </summary>
	/// <param name="usePdbFiles">Value of UsePDBFiles</param>
	/// <param name="supportEditAndContinue">Value of SupportEditAndContinue</param>
	/// <returns>The compile environment</returns>
	private static CppCompileEnvironment CreateCompileEnvironment(bool usePdbFiles, bool supportEditAndContinue)
	{
		return new CppCompileEnvironment(UnrealTargetPlatform.Win64, CppConfiguration.Development, new UnrealArchitectures(UnrealArch.X64), SourceFileMetadataCache.CreateHierarchy(null, new TestLogger())) { UsePDBFiles = usePdbFiles, SupportEditAndContinue = supportEditAndContinue };
	}

	/// <summary>
	/// Creates a Win64 x64 Development compile environment with the assembly and link time code generation settings that UEBuildTarget copies from the rules of a target
	/// </summary>
	/// <param name="withAssembly">Value of WithAssembly</param>
	/// <param name="allowLtcg">Value of AllowLTCG</param>
	/// <param name="pgoProfile">Value of PGOProfile</param>
	/// <param name="pgoOptimize">Value of PGOOptimize</param>
	/// <returns>The compile environment</returns>
	private static CppCompileEnvironment CreateAssemblyCompileEnvironment(bool withAssembly, bool allowLtcg, bool pgoProfile, bool pgoOptimize) => new(UnrealTargetPlatform.Win64, CppConfiguration.Development, new UnrealArchitectures(UnrealArch.X64), SourceFileMetadataCache.CreateHierarchy(null, new TestLogger())) { WithAssembly = withAssembly, AllowLTCG = allowLtcg, PGOProfile = pgoProfile, PGOOptimize = pgoOptimize };
}
