// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.Runtime.InteropServices;
using System.Text;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	abstract class ISPCToolChain : UEToolChain
	{
		public ISPCToolChain(ILogger inLogger) : base(inLogger)
		{
		}

		protected FileReference? ProjectFile = null;
		protected bool MergeModules = false;
		protected bool AllowUbaCompression = false;
		protected bool UbaWriteToDisk = true;
		protected ReadOnlyTargetRules? TargetRules = null;
		protected static string MergeModulesAdditionalOptions = "/EXTRACTEXPORTS5";
		public static string RadObjAdditionalOptions = "/radobj2";

		/// <inheritdoc/>
		public override void GetVersionInfo(List<string> lines)
		{
			base.GetVersionInfo(lines);

			if (TargetRules?.bCompileISPC == true)
			{
				string version = GetISPCHostCompilerVersion(BuildHostPlatform.Current.Platform).ReplaceLineEndings(" ");
				string path = GetISPCHostCompilerPath(BuildHostPlatform.Current.Platform);
				lines.Add($"Using ISPC compiler ({path})");
				lines.Add($"  {version}");
			}
		}

		public override void SetUpGlobalEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment globalCompileEnvironment, LinkEnvironment globalLinkEnvironment)
		{
			base.SetUpGlobalEnvironment(target, globalCompileEnvironment, globalLinkEnvironment);
			ProjectFile = target.ProjectFile;
			MergeModules = target.bMergeModules;
			AllowUbaCompression = target.bAllowUbaCompression;
			UbaWriteToDisk = target.bUbaWriteToDisk;
			TargetRules = target;
		}

		public override void GetExternalDependencies(HashSet<FileItem> externalDependencies)
		{
			base.GetExternalDependencies(externalDependencies);

			externalDependencies.Add(FileItem.GetItemByPath(GetISPCHostCompilerPath(BuildHostPlatform.Current.Platform)));
			string? ispcHostBytecodeCompilerPath = GetISPCHostBytecodeCompilerPath(BuildHostPlatform.Current.Platform);
			if (ispcHostBytecodeCompilerPath != null)
			{
				externalDependencies.Add(FileItem.GetItemByPath(ispcHostBytecodeCompilerPath));
			}

			if (TargetRules != null)
			{
				UEBuildPlatformSDK? sdk = UEBuildPlatformSDK.GetSDKForPlatform(TargetRules.Platform.ToString());
				externalDependencies.UnionWith(sdk?.ExternalDependencies ?? []);
			}
		}

		/// <summary>
		/// Get CPU Instruction set targets for ISPC.
		/// </summary>
		/// <param name="platform">Which OS platform to target.</param>
		/// <param name="arch">Which architecture inside an OS platform to target. Only used for Android currently.</param>
		/// <returns>List of instruction set targets passed to ISPC compiler</returns>
		public virtual List<string> GetISPCCompileTargets(UnrealTargetPlatform platform, UnrealArch arch)
		{
			List<string> ispcTargets = [];

			if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Windows) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Unix) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Apple))
			{
				if (arch.bIsX64 || arch == UnrealArch.Arm64ec)
				{
					MinimumCpuArchitectureX64 minCpuArch = arch.bIsX64 ? (TargetRules?.MinCpuArchX64 ?? MinimumCpuArchitectureX64.Default) : MinimumCpuArchitectureX64.Default;

					ispcTargets.Add("avx512skx-i32x8");

					if (minCpuArch < MinimumCpuArchitectureX64.AVX512)
					{
						ispcTargets.Add("avx2");
					}

					if (minCpuArch < MinimumCpuArchitectureX64.AVX2)
					{
						ispcTargets.Add("avx");
					}

					if (minCpuArch < MinimumCpuArchitectureX64.AVX)
					{
						ispcTargets.Add("sse4");
					}

					// The minimum CPU architecture will be the last one added to the list above, so if
					// we have to only compile for the minimum CPU architecture specified we remove all
					// but the last item in the list.
					if (TargetRules?.bOnlyCompileISPCForMinimumCPUArchitecture == true)
					{
						ispcTargets.RemoveRange(0, ispcTargets.Count - 1);
					}
				}
				else
				{
					ispcTargets.Add("neon");
				}
			}
			else if (platform == UnrealTargetPlatform.Android)
			{
				if (arch == UnrealArch.X64)
				{
					ispcTargets.Add("sse4");
				}
				else if (arch == UnrealArch.Arm64)
				{
					ispcTargets.Add("neon");
				}
				else
				{
					Logger.LogWarning("Invalid Android architecture for ISPC. At least one architecture (arm64, x64) needs to be selected in the project settings to build");
				}
			}
			else
			{
				Logger.LogWarning("Unsupported ISPC platform target!");
			}

			return ispcTargets;
		}

		/// <summary>
		/// Get OS target for ISPC.
		/// </summary>
		/// <param name="platform">Which OS platform to target.</param>
		/// <returns>OS string passed to ISPC compiler</returns>
		public virtual string GetISPCOSTarget(UnrealTargetPlatform platform)
		{
			if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Windows))
			{
				return "windows";
			}
			else if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Unix))
			{
				return "linux";
			}
			else if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Android))
			{
				return "android";
			}
			else if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.IOS))
			{
				return "ios";
			}
			else if (platform == UnrealTargetPlatform.Mac)
			{
				return "macos";
			}
			
			Logger.LogWarning("Unsupported ISPC platform target!");
			return String.Empty;
		}

		/// <summary>
		/// Get CPU architecture target for ISPC.
		/// </summary>
		/// <param name="platform">Which OS platform to target.</param>
		/// <param name="arch">Which architecture inside an OS platform to target. Only used for Android currently.</param>
		/// <returns>Arch string passed to ISPC compiler</returns>
		public virtual string GetISPCArchTarget(UnrealTargetPlatform platform, UnrealArch arch)
		{
			if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Windows) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Unix) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Apple) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Android))
			{
				if (arch.bIsX64 || arch == UnrealArch.Arm64ec)
				{
					return "x86-64";
				}
				return "aarch64";
			}
			
			Logger.LogWarning("Unsupported ISPC platform target!");
			return String.Empty;
		}

		/// <summary>
		/// Get CPU target for ISPC.
		/// </summary>
		/// <param name="platform">Which OS platform to target.</param>
		/// <returns>CPU string passed to ISPC compiler</returns>
		public virtual string? GetISPCCpuTarget(UnrealTargetPlatform platform)
		{
			return null;  // no specific CPU selected
		}

		/// <summary>
		/// Get host compiler path for ISPC.
		/// </summary>
		/// <param name="hostPlatform">Which OS build platform is running on.</param>
		/// <returns>Path to ISPC compiler</returns>
		public virtual string GetISPCHostCompilerPath(UnrealTargetPlatform hostPlatform)
		{
			string ispcCompilerPathCommon = Path.Combine(Unreal.EngineSourceDirectory.FullName, "ThirdParty", "Intel", "ISPC", "bin");
			string ispcArchitecturePath = "";
			string exeExtension = ".exe";

			if (UEBuildPlatform.IsPlatformInGroup(hostPlatform, UnrealPlatformGroup.Windows))
			{
				ispcArchitecturePath = "Windows";
			}
			else if (hostPlatform == UnrealTargetPlatform.Linux)
			{
				ispcArchitecturePath = "Linux";
				exeExtension = "";
			}
			else if (hostPlatform == UnrealTargetPlatform.Mac)
			{
				ispcArchitecturePath = "Mac";
				exeExtension = "";
			}
			else
			{
				Logger.LogWarning("Unsupported ISPC host!");
			}

			return Path.Combine(ispcCompilerPathCommon, ispcArchitecturePath, "ispc" + exeExtension);
		}

		/// <summary>
		/// Get the host bytecode-to-obj compiler path for ISPC. Only used for platforms that support compiling ISPC to LLVM bytecode
		/// </summary>
		/// <param name="hostPlatform">Which OS build platform is running on.</param>
		/// <returns>Path to bytecode to obj compiler</returns>
		public virtual string? GetISPCHostBytecodeCompilerPath(UnrealTargetPlatform hostPlatform)
		{
			// Return null if the platform toolchain doesn't support separate bytecode to obj compilation
			return null;
		}

		/// <summary>
		/// Extra arguments for the bytecode-to-obj step. A bytecode compiler that targets a single
		/// architecture needs nothing here: it already defaults to that target. A multi-target compiler
		/// defaults to the HOST instead, so it must be told the target explicitly or codegen runs for
		/// the host architecture.
		/// </summary>
		/// <param name="compileEnvironment">The compile environment being built for</param>
		/// <returns>Additional arguments to pass to the bytecode-to-obj compiler</returns>
		public virtual IEnumerable<string> GetISPCHostBytecodeCompilerArgs(CppCompileEnvironment compileEnvironment)
		{
			return [];
		}

		static readonly ConcurrentDictionary<string, Lazy<string>> s_ispcCompilerVersions = [];

		/// <summary>
		/// Returns the version of the ISPC compiler for the specified platform. If GetISPCHostCompilerPath() doesn't return a valid path
		/// this will return a -1 version.
		/// </summary>
		/// <param name="platform">Which OS build platform is running on.</param>
		/// <returns>Version reported by the ISPC compiler</returns>
		public virtual string GetISPCHostCompilerVersion(UnrealTargetPlatform platform)
		{
			string compilerPath = GetISPCHostCompilerPath(platform);
			return s_ispcCompilerVersions.GetOrAdd(compilerPath, new Lazy<string>(() =>
			{
				if (File.Exists(compilerPath))
				{
					return RunToolAndCaptureOutput(new FileReference(compilerPath), "--version", "(.*)")!;
				}
				else
				{
					Logger.LogWarning("No ISPC compiler at {CompilerPath}", compilerPath);
					return "-1";
				}
			})).Value;
		}

		/// <summary>
		/// Get object file format for ISPC.
		/// </summary>
		/// <param name="platform">Which OS build platform is running on.</param>
		/// <returns>Object file suffix</returns>
		public virtual string GetISPCObjectFileFormat(UnrealTargetPlatform platform)
		{
			if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Windows) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Unix) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Apple) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Android))
			{
				return "obj";
			}

			Logger.LogWarning("Unsupported ISPC platform target!");
			return String.Empty;
		}

		/// <summary>
		/// Get object file suffix for ISPC.
		/// </summary>
		/// <param name="platform">Which OS build platform is running on.</param>
		/// <returns>Object file suffix</returns>
		public virtual string GetISPCObjectFileSuffix(UnrealTargetPlatform platform)
		{
			if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Windows))
			{
				return ".obj";
			}
			else if (UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Unix) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Apple) ||
				UEBuildPlatform.IsPlatformInGroup(platform, UnrealPlatformGroup.Android))
			{
				return ".o";
			}

			Logger.LogWarning("Unsupported ISPC platform target!");
			return String.Empty;
		}

		private static string EscapeDefinitionForISPC(string definition)
		{
			// See: https://github.com/ispc/ispc/blob/4ee767560cd752eaf464c124eb7ef1b0fd37f1df/src/main.cpp#L264 for ispc's argument parsing code, which does the following (and does not support escaping):
			// Argument      Parses as 
			// "abc""def"    One agrument:  abcdef
			// "'abc'"       One argument:  'abc'
			// -D"X="Y Z""   Two arguments: -DX=Y and Z
			// -D'X="Y Z"'   One argument:  -DX="Y Z"  (i.e. with quotes in value)
			// -DX="Y Z"     One argument:  -DX=Y Z    (this is what we want on the command line)

			// Assumes that quotes at the start and end of the value string mean that everything between them should be passed on unchanged.

			int doubleQuoteCount = definition.Count(c => c == '"');
			bool hasSingleQuote = definition.Contains('\'', StringComparison.Ordinal);
			bool hasSpace = definition.Contains(' ', StringComparison.Ordinal);

			string escaped = definition;

			if (doubleQuoteCount > 0 || hasSingleQuote || hasSpace)
			{
				int equalsIndex = definition.IndexOf('=', StringComparison.Ordinal);
				string name = definition[0..equalsIndex];
				string value = definition[(equalsIndex + 1)..];

				string unquotedValue = value;

				// remove one layer of quoting, if present
				if (value.StartsWith('"') && value.EndsWith('"') && value.Length != 1)
				{
					unquotedValue = value[1..^1];
					doubleQuoteCount -= 2;
				}

				if (doubleQuoteCount == 0 && (hasSingleQuote || hasSpace))
				{
					escaped = $"{name}=\"{unquotedValue}\"";
				}
				else if (!hasSingleQuote && (hasSpace || doubleQuoteCount > 0))
				{
					// If there are no single quotes, we can use them to quote the value string
					escaped = $"{name}='{unquotedValue}'";
				}
				else
				{
					// Treat all special chars in the value string as needing explicit extra quoting. Thoroughly clumsy.
					StringBuilder requoted = new();
					foreach (char c in unquotedValue)
					{
						if (c == '"')
						{
							requoted.Append("'\"'");
						}
						else if (c == '\'')
						{
							requoted.Append("\"'\"");
						}
						else if (c == ' ')
						{
							requoted.Append("\" \"");
						}
						else
						{
							requoted.Append(c);
						}
					}
					escaped = $"{name}={requoted}";
				}
			}

			return escaped;
		}

		/// <summary>
		/// Simple hash function for strings (can be chained)
		/// </summary>
		/// <param name="str">The string to hash</param>
		/// <param name="hash">The hash input</param>
		/// <returns>hash of input hash + string</returns>
		static uint GetStringHash(string str, uint hash = 5381)
		{
			for (int idx = 0; idx < str.Length; idx++)
			{
				hash += (hash << 5) + str[idx];
			}
			return hash;
		}

		static ActionCacheBucket CreateCacheBucket(IEnumerable<string> strings)
		{
			string key = String.Concat(strings);
			return new(GetStringHash(key), key);
		}

		/// <summary>
		/// Creates the part of the cache bucket key based on the target, do not call directly
		/// </summary>
		/// <param name="target">Target rules</param>
		/// <returns>unhashed bucket key</returns>
		static string GetTargetCacheKey(ReadOnlyTargetRules target)
		{
			IEnumerable<string> strings = [
				!String.IsNullOrEmpty(target.CacheSalt) ? IoHash.Compute(target.CacheSalt).ToString() : String.Empty,	// Optional salt
				target.BuildEnvironment.ToString(),														// Unique or Share environment
				target.bMergeModules ? "MM2" : String.Empty												// Merged modules will modify all object files
			];
			return String.Concat(strings);
		}

		/// <summary>
		/// Calculates hash bucket based on target for ISPC
		/// </summary>
		/// <param name="target">Target rules</param>
		/// <param name="compileEnvironment">Compile environment</param>
		/// <returns>bucket identifier and unhashed key</returns>
		static ActionCacheBucket GetISPCCacheBucket(ReadOnlyTargetRules? target, CppCompileEnvironment compileEnvironment)
		{
			if (target == null)
			{
				return default;
			}

			IEnumerable<string> strings = [
				GetTargetCacheKey(target),
				"ISCP",										// Create a separate bucket for ispc
				compileEnvironment.Platform.ToString(),		// Platform
				compileEnvironment.Architecture.ToString(),	// ispc only ever has a single arch
			];
			return CreateCacheBucket(strings);
		}

		static string GetBranchCacheKey(ReadOnlyTargetRules target)
		{
			if (String.IsNullOrEmpty(target.Version.BranchName))
			{
				return String.Empty;
			}

			// This is a bit ugly but this bucket is very common and has lots of traffic so we want to split it up per branch
			// We don't want to make unique buckets for every branch because that would create a permutation explosion ending up with thousands of buckets
			return target.Platform == UnrealTargetPlatform.Win64
				&& target.Configuration == UnrealTargetConfiguration.Development
				&& target.LinkType == TargetLinkType.Modular
				&& target.Type == TargetType.Editor ? target.Version.BranchName : String.Empty;
		}

		/// <summary>
		/// Calculates hash bucket based on target and compile environment
		/// </summary>
		/// <param name="target">Target rules</param>
		/// <param name="compileEnvironment">Compile environment</param>
		/// <returns>bucket identifier and unhashed key</returns>
		public static ActionCacheBucket GetCacheBucket(ReadOnlyTargetRules? target, CppCompileEnvironment compileEnvironment)
		{
			if (target == null)
			{
				return default;
			}
			IEnumerable<string> strings = [
				GetBranchCacheKey(target),
				GetTargetCacheKey(target),
				compileEnvironment.Platform.ToString(), // Platform
				compileEnvironment.Configuration.ToString(), // Configuration
				target.LinkType.ToString(), // Modular or monolithic (we want this for compiles too in order to end up in same bucket
				target.Type.ToString(), // Game, Editor, Client, Server or Program
				!compileEnvironment.Architectures.bIsMultiArch ? compileEnvironment.Architecture.ToString() : compileEnvironment.Architectures.ToString(), // arm64 or x64
				target.StaticAnalyzer != StaticAnalyzer.None && !compileEnvironment.DisableStaticAnalysis ? target.StaticAnalyzer.ToString() : String.Empty, // If static analyzer
				compileEnvironment.RootPaths.UseVfs ? "VFS" : String.Empty,
				compileEnvironment.UseAutoRTFMCompiler ? "AUTORTFM" : String.Empty, // AutoRTFM
				!compileEnvironment.UseUnity ? "NU" : String.Empty, // Non-unity
			];

			// Optimize settings
			if (compileEnvironment.PGOProfile)
			{
				strings = [.. strings, "PGOProfile"];
			}
			else if (compileEnvironment.PGOOptimize)
			{
				strings = [.. strings, "PGOOptimize"];
			}
			else if (compileEnvironment.AllowLTCG)
			{
				strings = [.. strings, "LTCG"];
			}

			// If vfs is disabled and pch is enabled
			if (!compileEnvironment.RootPaths.UseVfs && compileEnvironment.PrecompiledHeaderAction != PrecompiledHeaderAction.None)
			{
				strings = [.. strings, IoHash.Compute(String.Concat(compileEnvironment.RootPaths.Select(item => item.local.FullName))).ToString()];
			}
			return CreateCacheBucket(strings);
		}

		/// <summary>
		/// Calculates hash bucket based on target and link environment
		/// </summary>
		/// <param name="target">Target rules</param>
		/// <param name="linkEnvironment">Link environment</param>
		/// <returns>bucket identifier and unhashed key</returns>
		public static ActionCacheBucket GetCacheBucket(ReadOnlyTargetRules? target, LinkEnvironment linkEnvironment)
		{
			if (target == null)
			{
				return default;
			}

			IEnumerable<string> strings = [
				GetBranchCacheKey(target),
				GetTargetCacheKey(target),
				linkEnvironment.Platform.ToString(), // Platform
				linkEnvironment.Configuration.ToString(), // Configuration
				target.LinkType.ToString(), // Modular or monolithic
				target.Type.ToString(), // Game, Editor, Client, Server or Program
				!linkEnvironment.Architectures.bIsMultiArch ? linkEnvironment.Architecture.ToString() : linkEnvironment.Architectures.ToString(), // arm64 or x64
				linkEnvironment.RootPaths.UseVfs ? "VFS" : String.Empty,
				target.bUseAutoRTFMCompiler ? "AUTORTFM" : String.Empty, // AutoRTFM
				!target.bUseUnityBuild ? "NU" : String.Empty // Non-unity
			];

			// Optimize settings
			if (linkEnvironment.PGOProfile)
			{
				strings = [.. strings, "PGOProfile"];
			}
			else if (linkEnvironment.PGOOptimize)
			{
				strings = [.. strings, "PGOOptimize"];
			}
			else if (linkEnvironment.AllowLTCG)
			{
				strings = [.. strings, "LTCG"];
			}
			return CreateCacheBucket(strings);
		}

		protected override CPPOutput GenerateISPCHeaders(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
			CPPOutput result = new();

			if (!compileEnvironment.CompileISPC)
			{
				return result;
			}

			CppRootPaths rootPaths = compileEnvironment.RootPaths;

			List<string> compileTargets = GetISPCCompileTargets(compileEnvironment.Platform, compileEnvironment.Architecture);

			List<string> globalArguments = [];

			// Build target string. No comma on last
			string targetString = String.Join(',', compileTargets);

			string ispcArch = GetISPCArchTarget(compileEnvironment.Platform, compileEnvironment.Architecture);

			// Build target triplet
			globalArguments.Add($"--target-os={GetISPCOSTarget(compileEnvironment.Platform)}");
			globalArguments.Add($"--arch={ispcArch}");
			globalArguments.Add($"--target={targetString}");
			globalArguments.Add($"--emit-{GetISPCObjectFileFormat(compileEnvironment.Platform)}");
			if (TargetRules != null &&
				(TargetRules.Type == TargetType.Editor || TargetRules.Type == TargetType.Program))
			{
				// We want consistency across data builds so we don't want fusing since that generates a different
				// rounding vs doing the distinct multiply-add
				globalArguments.Add("--opt=disable-fma");
			}

			string? cpuTarget = GetISPCCpuTarget(compileEnvironment.Platform);
			if (!String.IsNullOrEmpty(cpuTarget))
			{
				globalArguments.Add($"--cpu={cpuTarget}");
			}

			// PIC is needed for modular builds except on Microsoft platforms, and for android
			if ((compileEnvironment.IsBuildingDLL ||
				compileEnvironment.IsBuildingLibrary) &&
				!UEBuildPlatform.IsPlatformInGroup(compileEnvironment.Platform, UnrealPlatformGroup.Microsoft) ||
				UEBuildPlatform.IsPlatformInGroup(compileEnvironment.Platform, UnrealPlatformGroup.Android))
			{
				globalArguments.Add("--pic");
			}

			// Include paths. Don't use AddIncludePath() here, since it uses the full path and exceeds the max command line length.
			// Because ISPC response files don't support white space in arguments, paths with white space need to be passed to the command line directly.
			foreach (DirectoryReference includePath in compileEnvironment.UserIncludePaths)
			{
				globalArguments.Add($"-I\"{NormalizeCommandLinePath(includePath, rootPaths)}\"");
			}

			// System include paths.
			foreach (DirectoryReference systemIncludePath in compileEnvironment.SystemIncludePaths)
			{
				globalArguments.Add($"-I\"{NormalizeCommandLinePath(systemIncludePath, rootPaths)}\"");
			}

			// Preprocessor definitions.
			foreach (string definition in compileEnvironment.Definitions)
			{
				// TODO: Causes ISPC compiler to generate a spurious warning about the universal character set
				if (!definition.Contains("\\\\U", StringComparison.Ordinal) && !definition.Contains("\\\\u", StringComparison.Ordinal))
				{
					globalArguments.Add($"-D{EscapeDefinitionForISPC(definition)}");
				}
			}

			foreach (FileItem ispcFile in inputFiles)
			{
				Action compileAction = graph.CreateAction(ActionType.Compile);
				compileAction.RootPaths = compileEnvironment.RootPaths;

				compileAction.CommandDescription = $"Generate Header [{ispcArch}]";
				compileAction.WorkingDirectory = Unreal.EngineSourceDirectory;
				compileAction.CommandPath = new FileReference(GetISPCHostCompilerPath(BuildHostPlatform.Current.Platform));
				compileAction.StatusDescription = Path.GetFileName(ispcFile.AbsolutePath);
				compileAction.CommandVersion = GetISPCHostCompilerVersion(BuildHostPlatform.Current.Platform);
				compileAction.ArtifactMode = ArtifactMode.Enabled;
				compileAction.CacheBucket = GetISPCCacheBucket(TargetRules, compileEnvironment);

				compileAction.CanExecuteRemotely = true;
				compileAction.CanExecuteInUBACrossArchitecture = false;

				// The Linux ispc is x86-64 only, and an arm64 host's detour library cannot be loaded into it
				if (OperatingSystem.IsLinux() && RuntimeInformation.ProcessArchitecture == Architecture.Arm64)
				{
					compileAction.CanExecuteInUBA = false;
				}

				// Disable remote execution to workaround mismatched case on XGE
				compileAction.CanExecuteRemotelyWithXGE = false;

				// TODO: Remove, might work
				compileAction.CanExecuteRemotelyWithSNDBS = false;

				List<string> arguments =
				[
					// Add the ISPC obj file as a prerequisite of the action.
					$"\"{NormalizeCommandLinePath(ispcFile, rootPaths)}\"",
				];

				// Add the ISPC h file to the produced item list.
				FileItem ispcIncludeHeaderFile = FileItem.GetItemByFileReference(
					FileReference.Combine(
						outputDir,
						Path.GetFileName(ispcFile.AbsolutePath) + ".generated.dummy.h"
						)
					);

				// Add the ISPC h files to the produced item list.
				compileAction.ProducedItems.Add(ispcIncludeHeaderFile);
				
				// Add the target specific dummy headers to the produced item list.
				// These are unused but should still be tracked.
				if (compileTargets.Count > 1)
				{
					foreach (string target in compileTargets)
					{
						string headerTarget = target;

						if (target.Contains('-', StringComparison.Ordinal))
						{
							// Remove lane width and gang size from header file name
							headerTarget = target.Split('-')[0];
						}

						FileItem ispcTargetIncludeHeaderFile = FileItem.GetItemByFileReference(
							FileReference.Combine(
								outputDir,
								Path.GetFileName(ispcFile.AbsolutePath) + ".generated.dummy_" + headerTarget + ".h"
								)
							);
						compileAction.ProducedItems.Add(ispcTargetIncludeHeaderFile);
					}
				}

				// Add the ISPC file to be compiled.
				arguments.Add($"-h \"{NormalizeCommandLinePath(ispcIncludeHeaderFile, rootPaths)}\"");

				// Generate the included header dependency list
				FileItem dependencyListFile = FileItem.GetItemByFileReference(FileReference.Combine(outputDir, Path.GetFileName(ispcFile.AbsolutePath) + ".txt"));
				arguments.Add($"-MMM \"{NormalizeCommandLinePath(dependencyListFile, rootPaths)}\"");
				compileAction.DependencyListFile = dependencyListFile;
				compileAction.ProducedItems.Add(dependencyListFile);

				arguments.AddRange(globalArguments);

				FileReference responseFileName = GetResponseFileName(ispcIncludeHeaderFile);
				compileAction.ResponseFileContents = [.. arguments.Select(x => Utils.ExpandVariables(x))];
				FileItem responseFileItem = graph.CreateIntermediateTextFile(responseFileName, compileAction.ResponseFileContents);
				compileAction.CommandArguments = $"@\"{NormalizeCommandLinePath(responseFileName, rootPaths)}\"";
				compileAction.PrerequisiteItems.Add(responseFileItem);

				// Add the source file and its included files to the prerequisite item list.
				compileAction.PrerequisiteItems.Add(ispcFile);

				FileItem ispcFinalHeaderFile = FileItem.GetItemByFileReference(
					FileReference.Combine(
						outputDir,
						Path.GetFileName(ispcFile.AbsolutePath) + ".generated.h"
						)
					);

				// Fix interrupted build issue by copying header after generation completes
				Action copyAction = graph.CreateCopyAction(ispcIncludeHeaderFile, ispcFinalHeaderFile);
				copyAction.CommandDescription = $"{copyAction.CommandDescription} [{ispcArch}]";
				copyAction.DeleteItems.Clear();
				copyAction.PrerequisiteItems.Add(ispcFile);
				copyAction.ShouldOutputStatusDescription = false;

				result.GeneratedHeaderFiles.Add(ispcFinalHeaderFile);
			}

			return result;
		}

		protected override CPPOutput CompileISPCFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
			CPPOutput result = new();

			if (!compileEnvironment.CompileISPC)
			{
				return result;
			}

			CppRootPaths rootPaths = compileEnvironment.RootPaths;

			List<string> compileTargets = GetISPCCompileTargets(compileEnvironment.Platform, compileEnvironment.Architecture);

			List<string> globalArguments = [];

			// Build target string. No comma on last
			string targetString = "";
			foreach (string target in compileTargets)
			{
				if (target == compileTargets[^1]) // .Last()
				{
					targetString += target;
				}
				else
				{
					targetString += target + ",";
				}
			}

			// Build target triplet
			string platformObjectFileFormat = GetISPCObjectFileFormat(compileEnvironment.Platform);
			string ispcArch = GetISPCArchTarget(compileEnvironment.Platform, compileEnvironment.Architecture);

			globalArguments.Add($"--target-os={GetISPCOSTarget(compileEnvironment.Platform)}");
			globalArguments.Add($"--arch={ispcArch}");
			globalArguments.Add($"--target={targetString}");
			globalArguments.Add($"--emit-{platformObjectFileFormat}");
			if (TargetRules != null &&
				(TargetRules.Type == TargetType.Editor || TargetRules.Type == TargetType.Program))
			{
				// We want consistency across data builds so we don't want fusing since that generates a different
				// rounding vs doing the distinct multiply-add
				globalArguments.Add("--opt=disable-fma");
			}

			string? cpuTarget = GetISPCCpuTarget(compileEnvironment.Platform);
			if (!String.IsNullOrEmpty(cpuTarget))
			{
				globalArguments.Add($"--cpu={cpuTarget}");
			}

			bool byteCodeOutput = (platformObjectFileFormat == "llvm");

			List<string> commonArgs = [];
			if (compileEnvironment.Configuration == CppConfiguration.Debug)
			{
				if (compileEnvironment.Platform == UnrealTargetPlatform.Mac)
				{
					// Turn off debug symbols on Mac due to dsym generation issue
					commonArgs.Add("-O0");
					// Ideally we would be able to turn on symbols and specify the dwarf version, but that does
					// does not seem to be working currently, ie:
					//    GlobalArguments.Add("-g -O0 --dwarf-version=2");

				}
				else
				{
					commonArgs.Add("-g -O0");
				}
			}
			else
			{
				commonArgs.Add("-O3");
			}
			globalArguments.AddRange(commonArgs);

			// PIC is needed for modular builds except on Microsoft platforms, and for android
			if ((compileEnvironment.IsBuildingDLL ||
				compileEnvironment.IsBuildingLibrary) &&
				!UEBuildPlatform.IsPlatformInGroup(compileEnvironment.Platform, UnrealPlatformGroup.Microsoft) ||
				UEBuildPlatform.IsPlatformInGroup(compileEnvironment.Platform, UnrealPlatformGroup.Android))
			{
				globalArguments.Add("--pic");
			}

			// Include paths. Don't use AddIncludePath() here, since it uses the full path and exceeds the max command line length.
			foreach (DirectoryReference includePath in compileEnvironment.UserIncludePaths)
			{
				globalArguments.Add($"-I\"{NormalizeCommandLinePath(includePath, rootPaths)}\"");
			}

			// System include paths.
			foreach (DirectoryReference systemIncludePath in compileEnvironment.SystemIncludePaths)
			{
				globalArguments.Add($"-I\"{NormalizeCommandLinePath(systemIncludePath, rootPaths)}\"");
			}

			// Preprocessor definitions.
			foreach (string definition in compileEnvironment.Definitions)
			{
				// TODO: Causes ISPC compiler to generate a spurious warning about the universal character set
				if (!definition.Contains("\\\\U", StringComparison.Ordinal) && !definition.Contains("\\\\u", StringComparison.Ordinal))
				{
					globalArguments.Add($"-D{EscapeDefinitionForISPC(definition)}");
				}
			}

			foreach (FileItem ispcFile in inputFiles)
			{
				Action compileAction = graph.CreateAction(ActionType.Compile);
				compileAction.RootPaths = rootPaths;
				compileAction.CommandDescription = $"Compile [{ispcArch}]";
				compileAction.WorkingDirectory = Unreal.EngineSourceDirectory;
				compileAction.CommandPath = new FileReference(GetISPCHostCompilerPath(BuildHostPlatform.Current.Platform));
				compileAction.StatusDescription = Path.GetFileName(ispcFile.AbsolutePath);
				compileAction.CommandVersion = GetISPCHostCompilerVersion(BuildHostPlatform.Current.Platform).ToString();
				compileAction.UBACompressOutputs = AllowUbaCompression;
				compileAction.UBANoWriteOutputs = !UbaWriteToDisk;

				compileAction.CanExecuteRemotely = true;
				compileAction.CanExecuteInUBACrossArchitecture = false;

				// The Linux ispc is x86-64 only, and an arm64 host's detour library cannot be loaded into it
				if (OperatingSystem.IsLinux() && RuntimeInformation.ProcessArchitecture == Architecture.Arm64)
				{
					compileAction.CanExecuteInUBA = false;
				}

				// Disable remote execution to workaround mismatched case on XGE
				compileAction.CanExecuteRemotelyWithXGE = false;

				// TODO: Remove, might work
				compileAction.CanExecuteRemotelyWithSNDBS = false;

				compileAction.ArtifactMode = ArtifactMode.Enabled;
				compileAction.CacheBucket = GetISPCCacheBucket(TargetRules, compileEnvironment);

				List<string> arguments =
				[
					// Add the ISPC file to be compiled.
					$"\"{NormalizeCommandLinePath(ispcFile, rootPaths)}\"",
				];

				List<FileItem> compiledISPCObjFiles = [];

				string fileName = Path.GetFileName(ispcFile.AbsolutePath);

				string compiledISPCObjFileSuffix = byteCodeOutput ? ".bc" : GetISPCObjectFileSuffix(compileEnvironment.Platform);
				foreach (string target in compileTargets)
				{
					string objTarget = target;

					if (target.Contains('-', StringComparison.Ordinal))
					{
						// Remove lane width and gang size from obj file name
						objTarget = target.Split('-')[0];
					}

					FileItem compiledISPCObjFile;

					if (compileTargets.Count > 1)
					{
						compiledISPCObjFile = FileItem.GetItemByFileReference(
						FileReference.Combine(
							outputDir,
							fileName + "_" + objTarget + compiledISPCObjFileSuffix
							)
						);
					}
					else
					{
						compiledISPCObjFile = FileItem.GetItemByFileReference(
						FileReference.Combine(
							outputDir,
							fileName + compiledISPCObjFileSuffix
							)
						);
					}

					// Add the ISA specific ISPC obj files to the produced item list.
					compiledISPCObjFiles.Add(compiledISPCObjFile);
				}

				// Add the common ISPC obj file to the produced item list if it's not already in it
				FileItem compiledISPCObjFileNoISA = FileItem.GetItemByFileReference(
					FileReference.Combine(
						outputDir,
						fileName + compiledISPCObjFileSuffix
						)
					);

				if (compileTargets.Count > 1)
				{
					compiledISPCObjFiles.Add(compiledISPCObjFileNoISA);
				}

				// Add the output ISPC obj file
				arguments.Add($"-o \"{NormalizeCommandLinePath(compiledISPCObjFileNoISA, rootPaths)}\"");

				// Generate the timing info
				if (compileEnvironment.PrintTimingInfo)
				{
					FileItem traceFile = FileItem.GetItemByFileReference(new($"{compiledISPCObjFileNoISA}.json"));
					arguments.Add("--time-trace");
					compileAction.ProducedItems.Add(traceFile);
				}

				arguments.AddRange(globalArguments);

				// Consume the included header dependency list
				FileItem dependencyListFile = FileItem.GetItemByFileReference(FileReference.Combine(outputDir, fileName + ".txt"));
				compileAction.DependencyListFile = dependencyListFile;
				compileAction.PrerequisiteItems.Add(dependencyListFile);

				compileAction.ProducedItems.UnionWith(compiledISPCObjFiles);

				FileReference responseFileName = GetResponseFileName(compiledISPCObjFileNoISA);
				compileAction.ResponseFileContents = [.. arguments.Select(x => Utils.ExpandVariables(x))];
				FileItem responseFileItem = graph.CreateIntermediateTextFile(responseFileName, compileAction.ResponseFileContents);

				string additionalArguments = "";
				// Must be added after response file is created just to make sure it ends up on the command line and not in the response file
				if (!byteCodeOutput && MergeModules)
				{
					// EXTRACTEXPORTS can only be interpreted by UBA.. so this action won't build outside uba
					additionalArguments = $" {MergeModulesAdditionalOptions}";
					compileAction.ProducedItems.Add(FileItem.GetItemByFileReference(FileReference.Combine(outputDir, fileName + ".exi")));

					foreach (FileItem file in compiledISPCObjFiles)
					{
						compileAction.ProducedItems.Add(FileItem.GetItemByFileReference(file.Location.ChangeExtension(".exi")));
					}
				}

				if (TargetRules != null && TargetRules.WindowsPlatform.bAllowRadObj && UEBuildPlatform.IsPlatformInGroup(compileEnvironment.Platform, UnrealPlatformGroup.Windows))
				{
					additionalArguments += $" {RadObjAdditionalOptions}";
				}

				compileAction.CommandArguments = $"@\"{NormalizeCommandLinePath(responseFileName, rootPaths)}\"{additionalArguments}";
				compileAction.PrerequisiteItems.Add(responseFileItem);

				// Add the source file and its included files to the prerequisite item list.
				compileAction.PrerequisiteItems.Add(ispcFile);

				if (byteCodeOutput)
				{
					// If the platform toolchain supports bytecode compilation for ISPC, compile the bytecode object files to actual native object files 
					string? byteCodeCompilerPath = GetISPCHostBytecodeCompilerPath(BuildHostPlatform.Current.Platform);
					if (byteCodeCompilerPath != null)
					{
						List<FileItem> finalObjectFiles = [];
						foreach (FileItem compiledBytecodeObjFile in compiledISPCObjFiles)
						{
							string fileNameWithoutExtension = Path.GetFileNameWithoutExtension(compiledBytecodeObjFile.AbsolutePath);
							FileItem finalCompiledISPCObjFile = FileItem.GetItemByFileReference(
								FileReference.Combine(
									outputDir,
									fileNameWithoutExtension + GetISPCObjectFileSuffix(compileEnvironment.Platform)
									)
								);

							Action postCompileAction = graph.CreateAction(ActionType.Compile);

							List<string> postCompileArgs =
							[
								$"\"{NormalizeCommandLinePath(compiledBytecodeObjFile, rootPaths)}\"",
								"-c",
								.. commonArgs,
								// Multi-target bytecode compilers default to the host, not the target.
								.. GetISPCHostBytecodeCompilerArgs(compileEnvironment),
								// ispc emits one monolithic .text per object, so --gc-sections cannot drop
								// unreferenced kernels (notably the internal ___un_3C_ twin of every exported
								// kernel). Splitting the bytecode-to-object step into per-function/per-datum
								// sections restores the same dead-code elimination every other C++ TU already gets.
								"-ffunction-sections",
								"-fdata-sections",
								$"-o \"{NormalizeCommandLinePath(finalCompiledISPCObjFile, rootPaths)}\"",
							];

							if (MergeModules)
							{
								// EXTRACTEXPORTS can only be interpreted by UBA.. so this action won't build outside uba
								additionalArguments = $" {MergeModulesAdditionalOptions}";
								postCompileAction.ProducedItems.Add(FileItem.GetItemByFileReference(FileReference.Combine(outputDir, fileNameWithoutExtension + ".exi")));
							}

							// Write the args to a response file
							FileReference postCompileResponseFileName = GetResponseFileName(finalCompiledISPCObjFile);
							postCompileAction.ResponseFileContents = [.. postCompileArgs.Select(x => Utils.ExpandVariables(x))];
							FileItem postCompileResponseFileItem = graph.CreateIntermediateTextFile(postCompileResponseFileName, postCompileAction.ResponseFileContents);
							postCompileAction.CommandArguments = $"@\"{NormalizeCommandLinePath(postCompileResponseFileName, rootPaths)}\"{additionalArguments}";
							postCompileAction.PrerequisiteItems.Add(postCompileResponseFileItem);

							postCompileAction.PrerequisiteItems.Add(compiledBytecodeObjFile);
							postCompileAction.ProducedItems.Add(finalCompiledISPCObjFile);
							postCompileAction.CommandDescription = $"CompileByteCode [{ispcArch}]";
							postCompileAction.WorkingDirectory = Unreal.EngineSourceDirectory;
							postCompileAction.CommandPath = new FileReference(byteCodeCompilerPath);
							postCompileAction.StatusDescription = Path.GetFileName(ispcFile.AbsolutePath);
							compileAction.CommandVersion = GetISPCHostCompilerVersion(BuildHostPlatform.Current.Platform).ToString();
							postCompileAction.UBACompressOutputs = AllowUbaCompression;
							postCompileAction.UBANoWriteOutputs = !UbaWriteToDisk;

							postCompileAction.RootPaths = rootPaths;
							postCompileAction.ArtifactMode = ArtifactMode.Enabled;
							postCompileAction.CacheBucket = GetISPCCacheBucket(TargetRules, compileEnvironment);

							// Disable remote execution to workaround mismatched case on XGE
							postCompileAction.CanExecuteRemotelyWithXGE = false;

							finalObjectFiles.Add(finalCompiledISPCObjFile);
						}
						// Override the output object files
						compiledISPCObjFiles = finalObjectFiles;
					}
				}

				result.ObjectFiles.AddRange(compiledISPCObjFiles);
			}

			return result;
		}
	}
}
