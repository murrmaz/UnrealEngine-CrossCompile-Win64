// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Security.Cryptography.X509Certificates;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Text.RegularExpressions;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	abstract class AppleToolChain : ClangToolChain
	{
		protected class AppleToolChainInfo : ClangToolChainInfo
		{
			readonly Tuple<Version, Version>[] _appleVersionToLLVMVersion;

			public AppleToolChainInfo(UnrealTargetPlatform platform, DirectoryReference developerDir, FileReference clang, FileReference archiver, ILogger logger)
				: base(developerDir, clang, archiver, logger)
			{
				// get the mapping from Apple_SDK.json (turning "version ranges" into a mapping list)
				UEBuildPlatformSDK sdk = UEBuildPlatformSDK.GetSDKForPlatform(platform.ToString())!;
				
				_appleVersionToLLVMVersion = [.. sdk.GetVersionNumberRangeArrayFromConfig("AppleVersionToLLVMVersions").
					Select(x => new Tuple<Version, Version>(new Version(x.Min.ToString()), new Version(x.Max.ToString())))];
			}

			// libtool doesn't provide version, just use clang's version string
			/// <inheritdoc/>
			protected override string QueryArchiverVersionString() => ClangVersionString;

			protected override Version QueryClangVersion()
			{
				// base Apple clang version against known toolchain version included with Xcode.
				Version appleVersion = new(ApplePlatformSDK.InstalledXcodeVersion.Value ?? "0.0");

				// now look up this version in mappings
				for (int mappingIndex = _appleVersionToLLVMVersion.Length - 1; mappingIndex >= 0; mappingIndex--)
				{
					if (appleVersion >= _appleVersionToLLVMVersion[mappingIndex].Item1)
					{
						Version llvmVersion = _appleVersionToLLVMVersion[mappingIndex].Item2;
						Logger.LogDebug("Converted Apple version {AppleVersion} to LLVM version {LLVMVersion}", appleVersion, llvmVersion);
						return llvmVersion;
					}
				}

				throw new BuildException($"Failed to find mapping of Apple clang version {appleVersion} in Apple_SDK.json");
			}

			// get the actual Apple version, not the LLVM version (only Apple platform code should use this)
			public VersionNumber AppleClangVersion => VersionNumber.Parse(base.QueryClangVersion().ToString());
		}

		private readonly Lazy<AppleToolChainSettings> _toolChainSettings;
		
		protected AppleToolChainSettings Settings => _toolChainSettings.Value;

		public abstract ReadOnlyAppleTargetRules GetAppleTargetRules(ReadOnlyTargetRules target);

		/// <summary>
		/// The SDK version being used to compile with the toolchain
		/// </summary>
		public float SDKVersionFloat => Settings.SDKVersionFloat;

		public readonly ReadOnlyTargetRules? Target;

		// cache some ini settings
		readonly bool _useSwiftUIMain;

		/// <summary>
		/// Serializer options for serializing <see cref="ApplePostBuildSyncTarget"/> instances.
		/// </summary>
		public static readonly JsonSerializerOptions SerializerOptions = new()
		{
			IncludeFields = true,
		};

		protected ApplePortableToolChainInfo? PortableToolchain;

		/// <summary>
		/// Whether LTO links load the portable toolchain's libLTO instead of Xcode's, see <see cref="ApplePortableToolChainInfo.LibLTOPath"/>.
		/// </summary>
		private bool UsesPortableLibLTO => PortableToolchain?.LibLTOPath != null && Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization);

		// Platform identifier for Apple OSS headers when compiling without the real SDK
		protected abstract string XnuPlatformDefine { get; }

		/// <inheritdoc/>
		/// <remarks>DWARF 5 places __debug_names after __debug_info in the dSYM, and dsymutil refuses to write a section that starts past 4 GB</remarks>
		protected override int? DwarfVersion => 4;

		public AppleToolChain(ReadOnlyTargetRules? target, Func<AppleToolChainSettings> inCreateSettings, ClangToolChainOptions inOptions, ILogger inLogger) : base(inOptions, inLogger)
		{
			Target = target;
			ProjectFile = target?.ProjectFile;
			_toolChainSettings = new Lazy<AppleToolChainSettings>(inCreateSettings);

			AppleExports.GetSwiftIntegrationSettings(ProjectFile, target == null ? TargetType.Game : target.Type, target == null ? UnrealTargetPlatform.Mac : target.Platform, out _useSwiftUIMain, out _);
			// Initialize portable toolchain for distributed compilation of non-SDK files
			InitializePortableToolchain(target);
		}

		public override void GetVersionInfo(List<string> lines)
		{
			base.GetVersionInfo(lines);

			if (PortableToolchain != null)
			{
				lines.Add($"Using Portable toolchain {PortableToolchain.SDKVersion} ({PortableToolchain.ClangPath})");

				if (UsesPortableLibLTO)
				{
					lines.Add($"Using Portable toolchain libLTO ({PortableToolchain.LibLTOPath})");
				}
			}
		}

		private void InitializePortableToolchain(ReadOnlyTargetRules? target)
		{
			if (PortableToolchain != null)
			{
				return;
			}

			if (target == null || !GetAppleTargetRules(target).bUsePortableToolchain)
			{
				return;
			}

			ApplePortableToolChainInfo toolChainInfo = new(Logger);
			if (toolChainInfo.IsValid)
			{
				PortableToolchain = toolChainInfo;
				RegisterUBAPathsForDistribution();
			}
		}

		private static void RegisterUBAPathsForDistribution()
		{
			EpicGames.UBA.Utils.RegisterDisallowedPaths(
				new("/usr/bin/"),
				new("/Applications/Xcode.app/"),
				new("/Library/Developer/CommandLineTools/"));
		}

		/// <inheritdoc/>
		public override void SetUpGlobalEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment globalCompileEnvironment, LinkEnvironment globalLinkEnvironment)
		{
			base.SetUpGlobalEnvironment(target, globalCompileEnvironment, globalLinkEnvironment);

			DirectoryReference xcodeDeveloperDir = ApplePlatformSDK.DeveloperDir;
			DirectoryReference? xcodeAppDir = xcodeDeveloperDir.ParentDirectory?.ParentDirectory;

			if (xcodeAppDir != null)
			{
				globalCompileEnvironment.RootPaths.AddFolderName(CppRootPathFolder.PlatformSDK, "Xcode.app");
				globalLinkEnvironment.RootPaths.AddFolderName(CppRootPathFolder.PlatformSDK, "Xcode.app");
				globalCompileEnvironment.RootPaths[CppRootPathFolder.PlatformSDK] = xcodeAppDir;
				globalLinkEnvironment.RootPaths[CppRootPathFolder.PlatformSDK] = xcodeAppDir;

				EpicGames.UBA.Utils.RegisterPathHash(xcodeAppDir, ApplePlatformSDK.InstalledXcodeVersion.Value ?? "0");

				// Xcode sdk files are not allowed to be transferred over the network, ensure UBA will not do so
				EpicGames.UBA.Utils.RegisterDisallowedPaths(xcodeAppDir);
			}

			if (PortableToolchain != null)
			{
				// In the current setup, the parent directory of the clang binary, contains both clang, and apple oss header directories 
				globalCompileEnvironment.RootPaths.AddExtraPath(("PortableToolchain", PortableToolchain.ClangBasePath!.ParentDirectory!.FullName));
				globalLinkEnvironment.RootPaths.AddExtraPath(("PortableToolchain", PortableToolchain.ClangBasePath!.ParentDirectory!.FullName));
				
				EpicGames.UBA.Utils.RegisterPathHash(PortableToolchain.ClangBasePath!.ParentDirectory!, PortableToolchain.SDKVersion!);
			}
		}

		/// <summary>
		/// Takes an architecture string as provided by UBT for the target and formats it for Clang. Supports
		/// multiple architectures joined with '+'
		/// </summary>
		/// <param name="inArchitectures"></param>
		/// <returns></returns>
		protected static string FormatArchitectureArg(UnrealArchitectures inArchitectures)
		{
			return "-arch " + String.Join('+', inArchitectures.Architectures.Select(x => x.AppleName));
		}

		public override string GetSDKVersion()
		{
			return Settings.SDKVersion;
		}

		protected static DirectoryReference GetMacDevSrcRoot()
		{
			return Unreal.EngineSourceDirectory;
		}

		protected override CPPOutput CompileCPPFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, string moduleName, IActionGraphBuilder graph)
		{
			if (ShouldSkipCompile(compileEnvironment))
			{
				return new CPPOutput();
			}

			bool usePortableToolchain = PortableToolchain != null && !compileEnvironment.RequiresPlatformSDK;

			Log.TraceInformationOnce($"Compiling with {compileEnvironment.Platform} SDK {Settings.SDKVersion}, minimum Target OS version {Settings.GetTargetVersionForTargetType(Target!.Type)}");

			List<FileItem> frameworkTokenFiles = ExtractZippedFrameworks(compileEnvironment, graph);
			
			List<string> globalArguments = [];

			if (usePortableToolchain)
			{
				GetCompileArguments_PortableToolchain(compileEnvironment, globalArguments);
			}
			else
			{
				GetCompileArguments_Global(compileEnvironment, globalArguments);
			}

			CPPOutput result = new();
			// Create a compile action for each source file.
			List<FileItem> swiftFiles = [];

			foreach (FileItem sourceFile in inputFiles)
			{
				if (sourceFile.HasExtension(".swift"))
				{
					swiftFiles.Add(sourceFile);
				}
				else
				{
					Action compileAction = CompileCPPFile(compileEnvironment, sourceFile, outputDir, moduleName, graph, globalArguments, result);
					compileAction.PrerequisiteItems.UnionWith(frameworkTokenFiles);

					if (usePortableToolchain)
					{
						compileAction.CommandPath = PortableToolchain!.ClangPath!;
						compileAction.CanExecuteInUBACrossArchitecture = true;
					}
					else
					{
						compileAction.CanExecuteInUBACrossArchitecture = false;
					}
				}
			}
			if (swiftFiles.Count != 0)
			{
				Action compileAction = CompileSwiftFiles(compileEnvironment, swiftFiles, outputDir, moduleName, graph, result);
				compileAction.PrerequisiteItems.UnionWith(frameworkTokenFiles);

				// swiftc always comes from the local Xcode, so no other kind of helper can run it
				compileAction.CanExecuteInUBACrossArchitecture = false;
			}
	
			return result;
		}

		protected void StripSymbolsWithXcode(FileReference sourceFile, FileReference targetFile, DirectoryReference toolchainDir)
		{
			if (sourceFile != targetFile)
			{
				// Strip command only works in place so we need to copy original if target is different
				File.Copy(sourceFile.FullName, targetFile.FullName, true);
			}

			ProcessStartInfo startInfo = CreateStripSymbolsProcessInfo(targetFile, toolchainDir);
			Utils.RunLocalProcessAndLogOutput(startInfo, Logger);
		}

		protected static ProcessStartInfo CreateStripSymbolsProcessInfo(FileReference file, DirectoryReference toolchainDir) => new()
		{
			FileName = Path.Combine(toolchainDir.FullName, "strip"),
			Arguments = $"\"{file.FullName}\" -S",
			UseShellExecute = false,
			CreateNoWindow = true
		};

		/// <summary>
		/// Writes a versions.xcconfig file for xcode to pull in when making an app plist
		/// </summary>
		/// <param name="linkEnvironment"></param>
		/// <param name="prerequisite">FileItem describing the Prerequisite that this will this depends on (executable or similar) </param>
		/// <param name="graph">List of actions to be executed. Additional actions will be added to this list.</param>
		protected FileItem UpdateVersionFile(LinkEnvironment linkEnvironment, FileItem prerequisite, IActionGraphBuilder graph)
		{
			FileItem destFile;

			// Make the compile action
			Action updateVersionAction = graph.CreateAction(ActionType.CreateAppBundle);
			updateVersionAction.WorkingDirectory = GetMacDevSrcRoot();
			updateVersionAction.CommandPath = BuildHostPlatform.Current.Shell;
			updateVersionAction.CommandDescription = "";

			// @todo programs right nhow are sharing the Engine build version - one reason for this is that we can't get to the Engine/Programs directory from here
			// (we can't even get to the Engine/Source/Programs directory without searching on disk), and if we did, we would create a _lot_ of Engine/Programs directories
			// on disk that don't exist in p4. So, we just re-use Engine version, not Project version
			//				DirectoryReference ProductDirectory = FindProductDirectory(ProjectFile, LinkEnvironment.OutputDirectory!, Graph.Makefile.TargetType);
			DirectoryReference productDirectory = (ProjectFile?.Directory) ?? Unreal.EngineDirectory;
			FileReference outputVersionFile = FileReference.Combine(productDirectory, "Intermediate/Build/Versions.xcconfig");
			destFile = FileItem.GetItemByFileReference(outputVersionFile);

			// The generated Xcode project always #includes the engine-dir Versions.xcconfig (see XcodeProject.cs),
			// so project/program targets must also write that copy - otherwise the .app finalize consumes a stale one.
			FileItem? engineVersionFile = null;
			string engineDirArg = "";
			if (productDirectory != Unreal.EngineDirectory)
			{
				engineVersionFile = FileItem.GetItemByFileReference(FileReference.Combine(Unreal.EngineDirectory, "Intermediate/Build/Versions.xcconfig"));
				engineDirArg = $" \"{Unreal.EngineDirectory}\"";
			}

			// grab a changlist version if we have it to pass to the script to use if desired
			int changelist = 0;
			BuildVersion? version;
			if (BuildVersion.TryRead(BuildVersion.GetDefaultFileName(), out version))
			{
				changelist = version.Changelist;
			}

			// make path to the script
			FileReference versionScript = FileReference.Combine(productDirectory, "Build/BatchFiles/Mac/UpdateVersionAfterBuild.sh");
			if (!FileReference.Exists(versionScript))
			{
				versionScript = FileReference.Combine(Unreal.EngineDirectory, "Build/BatchFiles/Mac/UpdateVersionAfterBuild.sh");
			}
			FileItem bundleScript = FileItem.GetItemByFileReference(versionScript);
			updateVersionAction.CommandArguments = $"\"{bundleScript.AbsolutePath}\" \"{productDirectory}\" {linkEnvironment.Platform} {changelist}{engineDirArg}";
			updateVersionAction.PrerequisiteItems.Add(prerequisite);
			updateVersionAction.PrerequisiteItems.Add(bundleScript);
			updateVersionAction.ProducedItems.Add(destFile);
			if (engineVersionFile != null)
			{
				updateVersionAction.ProducedItems.Add(engineVersionFile);
			}
			updateVersionAction.StatusDescription = $"Updating version file: {outputVersionFile}";

			return destFile;
		}

		protected FileItem ExtractFramework(UEBuildFramework framework, CppRootPaths rootPaths, IActionGraphBuilder graph)
		{
			if (framework.ZipFile == null)
			{
				throw new BuildLogEventException("Unable to extract framework '{Name}': no zip file specified", framework.Name);
			}
			if (!framework.HasMadeUnzipAction)
			{
				framework.HasMadeUnzipAction = true;

				rootPaths = new(rootPaths);
				rootPaths.UseVfs = false;

				FileItem inputFile = FileItem.GetItemByFileReference(framework.ZipFile);

				string zipOutputDirectory = NormalizeCommandLinePath(framework.ZipOutputDirectory!, rootPaths);
				string zipParentDirectory = NormalizeCommandLinePath(framework.ZipOutputDirectory!.ParentDirectory!, rootPaths);
				string zipFile = NormalizeCommandLinePath(framework.ZipFile, rootPaths);
				string extractedTokenFile = NormalizeCommandLinePath(framework.ExtractedTokenFile!, rootPaths);

				IEnumerable<string> extractScript = [
					$"#!{BuildHostPlatform.Current.Shell}",
					"set -e",
					//"set -x", // For debugging
					$"[ -d \"{zipOutputDirectory}\" ] && rm -rf \"{zipOutputDirectory}\"",
					$"unzip -q -o \"{zipFile}\" -d \"{zipParentDirectory}\"", // Zip contains folder with the same name, hence ParentDirectory
					$"touch \"{extractedTokenFile}\""
				];

				// gather output files
				IEnumerable<FileItem> producedItems = [framework.ExtractedTokenFile!];

				// This is writing to folder shared by all configs.
				//FileReference ScriptFile = FileReference.Combine(IntermediateDirectory, Framework.ZipOutputDirectory.GetDirectoryName() + ".sh");
				//FileItem ExtractScriptFileItem = Graph.CreateIntermediateTextFile(ScriptFile, ExtractScript.ToString());
				FileItem extractScriptFileItem = graph.CreateIntermediateTextFile(new FileReference($"{framework.ZipOutputDirectory.FullName}.sh"), extractScript);

				Action unzipAction = graph.CreateAction(ActionType.BuildProject);
				unzipAction.CommandDescription = "Unzip";
				unzipAction.CommandPath = BuildHostPlatform.Current.Shell;
				unzipAction.CommandArguments = $"\"{NormalizeCommandLinePath(extractScriptFileItem, rootPaths)}\"";
				unzipAction.WorkingDirectory = Unreal.EngineSourceDirectory;
				unzipAction.PrerequisiteItems.Add(inputFile);
				unzipAction.PrerequisiteItems.Add(extractScriptFileItem);
				unzipAction.ProducedItems.UnionWith(producedItems);
				unzipAction.DeleteItems.UnionWith(producedItems);
				unzipAction.StatusDescription = inputFile.Name;
				unzipAction.CanExecuteRemotely = false;
			}
			return framework.ExtractedTokenFile!;
		}

		/// <summary>
		/// If the project is a UnrealGame project, Target.ProjectDirectory refers to the engine dir, not the actual dir of the project. So this method gets the 
		/// actual directory of the project whether it is a UnrealGame project or not.
		/// </summary>
		/// <returns>The actual project directory.</returns>
		/// <param name="projectFile">The path to the project file</param>
		internal static DirectoryReference GetActualProjectDirectory(FileReference? projectFile)
		{
			DirectoryReference projectDirectory = (projectFile == null ? Unreal.EngineDirectory : DirectoryReference.FromFile(projectFile)!);
			return projectDirectory;
		}

		/// <inheritdoc/>
		protected override string EscapePreprocessorDefinition(string definition)
		{
			return definition.Contains('"', StringComparison.Ordinal) ? definition.Replace("\"", "\\\"", StringComparison.Ordinal) : definition;
		}

		protected override void GetCppStandardCompileArgument(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			if (compileEnvironment.EnableObjCAutomaticReferenceCounting)
			{
				arguments.Add("-fobjc-arc");
			}

			base.GetCppStandardCompileArgument(compileEnvironment, arguments);
		}

		protected static void GetCompileArguments_ClangModules(List<string> arguments)
		{
			arguments.Add("-fmodules");
			arguments.Add("-fno-implicit-modules");
			arguments.Add("-fimplicit-module-maps");
			arguments.Add("-Wno-module-import-in-extern-c");
		}

		protected override void GetCompileArguments_CPP(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			arguments.Add("-x objective-c++");
			GetCppStandardCompileArgument(compileEnvironment, arguments);
			arguments.Add("-stdlib=libc++");

			bool usesPortableToolchain = compileEnvironment.RequiresPlatformSDK && PortableToolchain != null;
			if (usesPortableToolchain)
			{
				GetCompileArguments_ClangModules(arguments);
			}
		}

		protected override void GetCompileArguments_MM(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			arguments.Add("-x objective-c++");
			GetCppStandardCompileArgument(compileEnvironment, arguments);
			arguments.Add("-stdlib=libc++");
		}

		protected override void GetCompileArguments_M(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			arguments.Add("-x objective-c");
			GetCppStandardCompileArgument(compileEnvironment, arguments);
			arguments.Add("-stdlib=libc++");
		}

		protected override void GetCompileArguments_PCH(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			arguments.Add("-x objective-c++-header");
			GetCppStandardCompileArgument(compileEnvironment, arguments);
			arguments.Add("-stdlib=libc++");
			arguments.Add("-fpch-instantiate-templates");
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_WarningsAndErrors(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			base.GetCompileArguments_WarningsAndErrors(compileEnvironment, arguments);

			arguments.Add("-Wno-unknown-warning-option");
			arguments.Add("-Wno-range-loop-analysis");
			arguments.Add("-Wno-single-bit-bitfield-constant-conversion");

			// Various new warning from Xcode16.3. Disable for now.
			// "implicit conversion loses integer precision:" in many files
			arguments.Add("-Wno-shorten-64-to-32");

			// clang17 is detecting some uses of cxx-extensions,
			// such as: "error: variable length arrays in C++ are a Clang extension"
			arguments.Add("-Wno-vla-extension");

			// From Engine/Plugins/Runtime/Metasound/Source/MetasoundFrontend/Public/MetasoundPrimitives/Time/AudioBuffers.h
			arguments.Add("-Wno-extra-qualification");
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_Optimizations(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			base.GetCompileArguments_Optimizations(compileEnvironment, arguments);

			if (compileEnvironment.RequiresPlatformSDK && UsesPortableLibLTO)
			{
				// Xcode's clang compiles this file, and the portable libLTO, a newer LLVM, generates its code at link time. Upstream
				// LLVM rejects the __chkstk_darwin stack probes Xcode's clang asks for ("Unsupported stack probing method"); the
				// portable clang never asks for them.
				arguments.Add("-fno-stack-check");

				// Xcode's clang writes each indirect call target it can't name in the PGO profile as a separate zero entry, and newer
				// LLVM rejects the repeats ("VP !prof should not have duplicate profile values"). One target per call can't repeat.
				if (compileEnvironment.PGOOptimize)
				{
					arguments.Add("-mllvm -icp-max-annotations=1");
				}
			}

			bool staticAnalysis = false;
			string? staticAnalysisMode = Environment.GetEnvironmentVariable("CLANG_STATIC_ANALYZER_MODE");
			if (!String.IsNullOrEmpty(staticAnalysisMode))
			{
				staticAnalysis = true;
			}

			// Optimize non- debug builds.
			if (compileEnvironment.OptimizeCode && !staticAnalysis)
			{
				// Don't over optimise if using AddressSanitizer or you'll get false positive errors due to erroneous optimisation of necessary AddressSanitizer instrumentation.
				if (Options.HasFlag(ClangToolChainOptions.EnableAddressSanitizer))
				{
					arguments.Add("-O1");
					arguments.Add("-g");
					arguments.Add("-fno-optimize-sibling-calls");
					arguments.Add("-fno-omit-frame-pointer");
				}
				else if (Options.HasFlag(ClangToolChainOptions.EnableThreadSanitizer))
				{
					arguments.Add("-O1");
					arguments.Add("-g");
				}
				else if (compileEnvironment.OptimizationLevel == OptimizationMode.Size)
				{
					arguments.Add("-Oz");
				}
				else if (compileEnvironment.OptimizationLevel == OptimizationMode.SizeAndSpeed)
				{
					arguments.Add("-Os");

					if (compileEnvironment.Architecture == UnrealArch.Arm64)
					{
						arguments.Add("-moutline");
					}
				}
				else
				{
					arguments.Add("-O3");
				}
			}
			else
			{
				arguments.Add("-O0");
			}
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_Analyze(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			base.GetCompileArguments_Analyze(compileEnvironment, arguments);

			bool usePortableToolchain = PortableToolchain != null && !compileEnvironment.RequiresPlatformSDK;
			if (!usePortableToolchain)
			{
				// Disable all clang tidy checks
				arguments.Add($"-Xclang -analyzer-tidy-checker=-*");
			}
		}

		/// <inheritdoc/>
		protected override void GetCompileArguments_Global(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			base.GetCompileArguments_Global(compileEnvironment, arguments);

			arguments.Add(GetRTTIFlag(compileEnvironment));

			arguments.Add("-fmessage-length=0");
			arguments.Add("-fpascal-strings");

			arguments.Add($"-target {_toolChainSettings.Value.GetTargetTuple(compileEnvironment.Architecture, Target!.Platform, Target!.Type)}");
		}

		/// <summary>
		/// Adds include paths for portable toolchain compilation with Apple OSS headers.
		/// Used for distributed compilation on non-Apple workers.
		/// </summary>
		protected void AddPortableToolchainIncludePaths(CppCompileEnvironment compileEnvironment, List<string> arguments)
		{
			if (PortableToolchain == null || PortableToolchain.OSSHeadersPath == null)
			{
				throw new InvalidOperationException("AddPortableToolchainIncludePaths requires initialized PortableToolchain");
			}

			DirectoryReference ossHeadersDir = DirectoryReference.Combine(PortableToolchain.OSSHeadersPath, "usr", "include");
			if (!DirectoryReference.Exists(ossHeadersDir))
			{
				Logger.LogError("OSS headers not found at expected path: {Path}", ossHeadersDir.FullName);
				return;
			}

			arguments.Add("-nostdinc");

			// FreeBSD math.h compatibility
			arguments.Add("-D__ISO_C_VISIBLE=1999");
			arguments.Add("-D__float_t=float");
			arguments.Add("-D__double_t=double");

			// Apple clang generates a binary with ABI where the move constructors are not considered when determining if a type is trivially reallocable
			// To keep the portable tool chain and default toolchain binaries compatible we need to force the ABI compat version to 4
			// @note: A longer term fix would be patch our version of clang
			arguments.Add("-fclang-abi-compat=4");

			arguments.Add($"-D{XnuPlatformDefine}");

			// libc++ headers must come first for #include_next to work
			if (PortableToolchain.LibCxxIncludePath != null && DirectoryReference.Exists(PortableToolchain.LibCxxIncludePath))
			{
				arguments.Add($"-isystem \"{NormalizeCommandLinePath(PortableToolchain.LibCxxIncludePath, compileEnvironment.RootPaths)}\"");
			}
			else
			{
				Logger.LogError("libc++ headers not found");
			}

			// Clang builtin headers (stddef.h, stdarg.h, intrinsics)
			if (PortableToolchain.ClangBuiltinIncludePath != null && DirectoryReference.Exists(PortableToolchain.ClangBuiltinIncludePath))
			{
				arguments.Add($"-isystem \"{NormalizeCommandLinePath(PortableToolchain.ClangBuiltinIncludePath,  compileEnvironment.RootPaths)}\"");
			}
			else
			{
				Logger.LogError("Clang builtin headers not found");
			}

			// Apple OSS headers
			arguments.Add($"-isystem \"{NormalizeCommandLinePath(ossHeadersDir,compileEnvironment.RootPaths)}\"");
		}

		/// <summary>
		/// Gets global compile arguments for portable toolchain (without SDK-specific paths like -isysroot, -F framework paths).
		/// Used for distributed compilation of non-Apple SDK files on Linux workers.
		/// Must be implemented by derived classes (IOSToolChain, MacToolChain).
		/// </summary>
		protected abstract void GetCompileArguments_PortableToolchain(CppCompileEnvironment compileEnvironment, List<string> arguments);

		public override CppCompileEnvironment CreateSharedResponseFile(CppCompileEnvironment compileEnvironment, FileReference outResponseFile, IActionGraphBuilder graph)
		{
			// Temporarily turn of shared response files for apple toolchains
			return compileEnvironment;
		}

		private List<FileItem> ExtractZippedFrameworks(CppCompileEnvironment compileEnvironment, IActionGraphBuilder graph)
		{
			List<FileItem> frameworkTokenFiles = [];
			foreach (UEBuildFramework framework in compileEnvironment.AdditionalFrameworks)
			{
				if (framework.ZipFile != null)
				{
					// even in modern, we have to try to unzip in UBT, so that commandline builds extract the frameworks _before_ building (the Xcode finalize
					// happens after building). We still need the unzip in Xcode pre-build phase, because Xcode wants the frameworks around for its build graph
					ExtractFramework(framework, compileEnvironment.RootPaths, graph);
					frameworkTokenFiles.Add(framework.ExtractedTokenFile!);
				}
			}
			return frameworkTokenFiles;
		}

		// IWYUToolChain wraps this toolchain for Apple targets and takes the Apple clang arguments (sysroot, target triple,
		// frameworks, Objective-C++ language mode) from it, the same way it takes Win64 arguments from VCToolChain
		internal void AppendCompileArguments_GlobalIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_Global(compileEnvironment, arguments);
		internal void AppendCompileArguments_HIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_H(compileEnvironment, arguments);
		internal void AppendCompileArguments_CPPIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_CPP(compileEnvironment, arguments);
		internal void AppendCompileArguments_CIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_C(compileEnvironment, arguments);
		internal void AppendCompileArguments_MMIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_MM(compileEnvironment, arguments);
		internal void AppendCompileArguments_MIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_M(compileEnvironment, arguments);
		internal void AppendCompileArguments_AdditionalArgsIWYU(CppCompileEnvironment compileEnvironment, List<string> arguments) => GetCompileArguments_AdditionalArgs(compileEnvironment, arguments);

		// IWYUToolChain compiles through ClangToolChain rather than CompileCPPFiles above, so it takes from here the zipped
		// framework extraction (returning the tokens compiles must wait on) and the Swift-to-C++ bridging header
		internal List<FileItem> ExtractZippedFrameworksIWYU(CppCompileEnvironment compileEnvironment, IActionGraphBuilder graph) => ExtractZippedFrameworks(compileEnvironment, graph);

		internal void GenerateSwiftBridgingHeaderIWYU(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> swiftFiles, IEnumerable<FileItem> frameworkTokenFiles, DirectoryReference outputDir, string moduleName, IActionGraphBuilder graph, CPPOutput compileResult)
		{
			if (compileEnvironment.ForceIncludeFiles.Count > 0)
			{
				// swiftc parses the Swift files, so it waits on the frameworks they import just as the C++ compiles do
				Action headerAction = CreateSwiftBridgingHeaderAction(compileEnvironment, swiftFiles, outputDir, moduleName, graph, compileResult);
				headerAction.PrerequisiteItems.UnionWith(frameworkTokenFiles);
			}
		}

		private static FileItem GetBridgingHeader(string moduleName, DirectoryReference outputDir)
		{
			string filename = moduleName + "-Swift.h";
			return FileItem.GetItemByFileReference(FileReference.Combine(outputDir, "Bridging", filename));
		}

		/// <returns>The root paths the arguments use</returns>
		private CppRootPaths GetSharedSwiftArguments(CppCompileEnvironment compileEnvironment, List<string> arguments, string moduleName)
		{
			// TODO: Fix so swiftc path supports vfs
			CppRootPaths rootPaths = new(compileEnvironment.RootPaths);
			rootPaths.UseVfs = false;

			// Map the root to the VFS root, as VFS C++ compiles do
			if (compileEnvironment.RootPaths.TargetUsesVfs)
			{
				arguments.Add($"-file-prefix-map \"{Unreal.RootDirectory}/={CppRootPaths.VfsRootDirectory}/\"");
			}

			arguments.Add($"-target {_toolChainSettings.Value.GetTargetTuple(compileEnvironment.Architecture, Target!.Platform, Target!.Type)}");
			arguments.Add($"-sdk {_toolChainSettings.Value.GetSDKPath(compileEnvironment.Architecture)}");

			// We invoke swift-frontend directly, which (unlike the swiftc driver) does not add the default macro plugin
			// search paths, so pass them along explicitly. Without these, any macro the SDK declares via #externalMacro
			// fails to expand - for instance SwiftUI's @State became a macro in the Xcode 27 SDK, where it had been a
			// property wrapper before, which breaks SwiftMain.swift with "plugin for module 'SwiftUIMacros' not found".
			// Note that the driver loads the platform plugins out-of-process (-external-plugin-path, via
			// swift-plugin-server), but that server returns a malformed response when spawned under our build executor,
			// so we load them in-process instead. Both come from the same Xcode, so they're ABI compatible.
			DirectoryReference platformDeveloperDir = _toolChainSettings.Value.PlatformDeveloperDir;
			foreach (string pluginDir in new[] { "usr/lib/swift/host/plugins", "usr/local/lib/swift/host/plugins" })
			{
				arguments.Add($"-plugin-path \"{DirectoryReference.Combine(platformDeveloperDir, pluginDir)}\"");
			}
			DirectoryReference toolchainUsrDir = AppleToolChainSettings.ToolchainDir.ParentDirectory!;
			foreach (string pluginDir in new[] { "lib/swift/host/plugins", "local/lib/swift/host/plugins" })
			{
				arguments.Add($"-plugin-path \"{DirectoryReference.Combine(toolchainUsrDir, pluginDir)}\"");
			}

			arguments.Add($"-swift-version 5");
			if (compileEnvironment.CreateDebugInfo)
			{
				arguments.Add($"-g");
			}

			arguments.Add($"-module-name {moduleName}Swift");

			if (compileEnvironment.ForceIncludeFiles.Count > 0)
			{
				arguments.Add($"-import-objc-header \"{NormalizeCommandLinePath(compileEnvironment.ForceIncludeFiles.First(), rootPaths)}\"");
			}

			// tell swift to define PLATFORM_FOO, and tell C++ to define PLATFORM_FOO=1
			// swift doesn't pass it's defines along to C++ when importing a C header, and it also doesn't have values for defines
			arguments.Add($"-DPLATFORM_{Target!.Platform.ToString().ToUpperInvariant()}");
			arguments.Add($"-Xcc -DPLATFORM_{Target.Platform.ToString().ToUpperInvariant()}=1");
			if (_useSwiftUIMain)
			{
				arguments.Add("-DUE_USE_SWIFT_UI_MAIN");
				if (_toolChainSettings.Value.SDKVersionFloat < 2.0)
				{
					arguments.Add("-DUE_SDK_VERSION_1");
				}
			}

			// pass the UE definitions to C++ land for the imported obj-c header
			arguments.AddRange(compileEnvironment.Definitions.Select(x => $"-Xcc -D{x}"));

			Console.WriteLine("Arguments: {0}", String.Join(", ", arguments));
			return rootPaths;
		}

		private Action CompileSwiftFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, string moduleName, IActionGraphBuilder graph, CPPOutput compileResult)
		{
			FileItem outputFile = FileItem.GetItemByFileReference(FileReference.Combine(outputDir, GetFileNameFromExtension(moduleName + ".swift", ".o")));

			List<string> arguments = [];
			foreach (FileItem sourceFile in inputFiles)
			{
				arguments.Add($"\"{sourceFile}\"");
			}

			CppRootPaths rootPaths = GetSharedSwiftArguments(compileEnvironment, arguments, moduleName);
			// output file settings
			arguments.Add("-emit-object"); // same as -c
			arguments.Add($"-parse-as-library"); // don't create a main function (even if we use the SwiftUI @main, this still seems to be correctly working)
			arguments.Add($"-o \"{outputFile}\"");

			// platform settings
			arguments.Add($"-target {Settings.GetTargetTuple(compileEnvironment.Architecture, Target!.Platform, Target!.Type)}");
			arguments.Add($"-sdk {Settings.GetSDKPath(compileEnvironment.Architecture)}");

			// misc settings copied from Xcode
			arguments.Add("-Xllvm");
			arguments.Add("-aarch64-use-tbi");
			arguments.Add("-stack-check");

			arguments.Add("-enable-objc-interop");
			arguments.Add("-cxx-interoperability-mode=default");

			Action compileAction = graph.CreateAction(ActionType.Compile);
			compileAction.Weight = CompileActionWeight;
			compileAction.CommandArguments = String.Join(" ", arguments);
			compileAction.CommandPath = FileReference.Combine(AppleToolChainSettings.ToolchainDir, "swift-frontend");
			compileAction.RootPaths = rootPaths;
			foreach (FileItem sourceFile in inputFiles)
			{
				compileAction.PrerequisiteItems.Add(sourceFile);
			}
			compileAction.ProducedItems.Add(outputFile);
			compileResult.ObjectFiles.Add(outputFile);
			compileAction.WorkingDirectory = Unreal.EngineSourceDirectory;
			compileAction.CommandDescription = "Compile";
			UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(compileEnvironment.Platform);
			if (archConfig.Mode != UnrealArchitectureMode.SingleArchitecture)
			{
				string readableArch = archConfig.ConvertToReadableArchitecture(compileEnvironment.Architecture);
				compileAction.CommandDescription += $" [{readableArch}]";
			}
			compileAction.StatusDescription = String.Join(" ", inputFiles.Select(x => x.Name));
			compileAction.IsClangCompiler = true;
			compileAction.CanExecuteRemotely = true;
			compileAction.CanExecuteInUBA = false;

			if (compileEnvironment.ForceIncludeFiles.Count > 0)
			{
				CreateSwiftBridgingHeaderAction(compileEnvironment, inputFiles, outputDir, moduleName, graph, compileResult);
			}
			// this is likely ignored, but the Compile action is the important one
			return compileAction;
		}

		private Action CreateSwiftBridgingHeaderAction(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, string moduleName, IActionGraphBuilder graph, CPPOutput compileResult)
		{
			FileItem outputInteropHeader = GetBridgingHeader(moduleName, outputDir);

			// obj-c bridging header settings
			List<string> arguments = [];
			foreach (FileItem sourceFile in inputFiles)
			{
				arguments.Add($"\"{sourceFile}\"");
			}
			CppRootPaths rootPaths = GetSharedSwiftArguments(compileEnvironment, arguments, moduleName);

			arguments.Add("-parse"); // this will allow it to generate the header without writing out any .o/executable
			arguments.Add("-emit-objc-header");
			arguments.Add($"-emit-objc-header-path \"{outputInteropHeader}\"");
			arguments.Add("-parse-as-library");

			//Arguments.Add("-enable-objc-interop");
			//Arguments.Add("-cxx-interoperability-mode=default");
			
			// now make an action to export the swift code as a header Obj-C bridging
			Action headerAction = graph.CreateAction(ActionType.Compile);
			headerAction.CommandPath = FileReference.Combine(AppleToolChainSettings.ToolchainDir, "swiftc");
			headerAction.RootPaths = rootPaths;
			headerAction.CommandArguments = String.Join(" ", arguments);
			foreach (FileItem sourceFile in inputFiles)
			{
				headerAction.PrerequisiteItems.Add(sourceFile);
			}
			headerAction.ProducedItems.Add(outputInteropHeader);
			// swiftc won't touch the output header if the generated content doesn't change, so always delete the output so that 
			// the timestamp is correct (it must be newer than the input .swift file, or it will build over and over)
			headerAction.DeleteItems.Add(outputInteropHeader);
			compileResult.GeneratedHeaderFiles.Add(outputInteropHeader);
			headerAction.CommandDescription = "Generate SwiftToCPP Header";
			headerAction.StatusDescription = Path.GetFileName(outputInteropHeader.AbsolutePath);
			UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(compileEnvironment.Platform);
			if (archConfig.Mode != UnrealArchitectureMode.SingleArchitecture)
			{
				string readableArch = archConfig.ConvertToReadableArchitecture(compileEnvironment.Architecture);
				headerAction.CommandDescription += $" [{readableArch}]";
			}

			headerAction.WorkingDirectory = Unreal.EngineSourceDirectory;
			headerAction.IsClangCompiler = true;
			headerAction.CanExecuteRemotely = true;
			headerAction.CanExecuteInUBA = false;
			return headerAction;
		}

		public override ICollection<FileItem> PostBuild(ReadOnlyTargetRules target, FileItem executable, LinkEnvironment binaryLinkEnvironment, IActionGraphBuilder graph)
		{
			List<FileItem> outputFiles = [.. base.PostBuild(target, executable, binaryLinkEnvironment, graph)];

			bool isBuildingAppBundle = !binaryLinkEnvironment.IsBuildingDLL && !binaryLinkEnvironment.IsBuildingLibrary && !binaryLinkEnvironment.IsBuildingConsoleApplication;
			if (!AppleExports.CreatingAppOnWindows(target.ProjectFile) && isBuildingAppBundle)
			{
				Action postBuildAction = ApplePostBuildSyncMode.CreatePostBuildSyncAction(target, executable, binaryLinkEnvironment.IntermediateDirectory!, graph, AppleExports.ForceNoEntitlements());

				postBuildAction.PrerequisiteItems.UnionWith(outputFiles);
				outputFiles.AddRange(postBuildAction.ProducedItems);

				outputFiles.Add(UpdateVersionFile(binaryLinkEnvironment, FileItem.GetItemByFileReference(binaryLinkEnvironment.OutputFilePath), graph));
			}
			
			ReadOnlyAppleTargetRules appleTargetRules = GetAppleTargetRules(target);
			if (!binaryLinkEnvironment.IsBuildingLibrary && (appleTargetRules.bStripSymbols || target.Configuration == UnrealTargetConfiguration.Shipping))
			{
				// Generate the standard strip command. Should our default strip command ever change, we have a centralized place to update it.
				ProcessStartInfo stripProcessInfo = CreateStripSymbolsProcessInfo(executable.Location, AppleToolChainSettings.ToolchainDir);

				// If building a framework, we can only strip local symbols and we need to leave global in place (-x argument)
				// We also preserve global in binaries on IOS/TVOS as we expose operators new/delete.
				bool preserveGlobalSymbols = binaryLinkEnvironment.IsBuildingDLL || (target.Platform == UnrealTargetPlatform.IOS || target.Platform == UnrealTargetPlatform.TVOS);
				string addedArguments = preserveGlobalSymbols ? " -x" : "";
				// Determine all of the arguments we're passing to the strip command (the process info plus arguments above)
				string stripCommandArguments = $"{stripProcessInfo.Arguments}{addedArguments}";

				// Convert the process info to an action graph entry
				Action stripAction = graph.CreateAction(ActionType.CreateAppBundle);
				stripAction.WorkingDirectory = GetMacDevSrcRoot();
				stripAction.CommandPath = BuildHostPlatform.Current.Shell;
				stripAction.PrerequisiteItems.Add(executable);
				stripAction.PrerequisiteItems.UnionWith(outputFiles);
				stripAction.StatusDescription = $"Stripping symbols from {executable.AbsolutePath}";
				stripAction.CanExecuteRemotely = false;
				
				// Construct the strip command we want to execute
				string command = $"\"{stripProcessInfo.FileName}\" {stripCommandArguments}";

				if (appleTargetRules.bCreateStripFlagFile && appleTargetRules.bStripSymbolsInCopy)
				{
					throw new BuildLogEventException($"Both {nameof(appleTargetRules.bCreateStripFlagFile)} and {nameof(appleTargetRules.bStripSymbolsInCopy)} cannot be set.");
				}
				
				// Determine if we are creating a strip flag file.
				// This will essentially be the same location & file name, but with a ".stripped" extension.
				if (appleTargetRules.bCreateStripFlagFile)
				{
					// Determine the name & location of the strip flag file
					FileItem stripCompleteFile = FileItem.GetItemByFileReference(FileReference.Combine(binaryLinkEnvironment.IntermediateDirectory!, executable.Location.GetFileName() + ".stripped"));
					
					// Create this strip flag file as part of the command we are executing
					command += $" && touch \"{stripCompleteFile.FullName}\"";
					
					// Ensure our action identifies this as a file it is producing and it's flagged as an output file from this process
					stripAction.ProducedItems.Add(stripCompleteFile);
					outputFiles.Add(stripCompleteFile);
				}
				else if (appleTargetRules.bStripSymbolsInCopy)
				{
					// Copy the binary to a .stripped sibling, then strip the copy. The original is left unstripped.
					// This preserves an unstripped binary alongside the stripped distribution binary.
					FileReference strippedRef = new(executable.Location.FullName + ".stripped");
					FileItem strippedFile = FileItem.GetItemByFileReference(strippedRef);
					ProcessStartInfo strippedInfo = CreateStripSymbolsProcessInfo(strippedRef, AppleToolChainSettings.ToolchainDir);
					command = $"cp -f \"{executable.Location.FullName}\" \"{strippedRef.FullName}\" && " +
					          $"\"{strippedInfo.FileName}\" {strippedInfo.Arguments}{addedArguments}";
					stripAction.StatusDescription = $"Copying {executable.Name} and stripping symbols from copy";
					stripAction.ProducedItems.Add(strippedFile);
					outputFiles.Add(strippedFile);
				}
				else
				{
					// If we're not creating a stripped flag file, nor creating a stripped copy
					// we're stripping the actual target file, so we need to add that as an output from this process
					outputFiles.Add(executable);
				}
				
				// Additional escaping for backslashes and quotes since we are executing a shell and passing in our command as a quoted string
				string shellCommand = $"-c \"{command.Replace(@"\", @"\\", StringComparison.Ordinal).Replace("\"", "\\\"", StringComparison.Ordinal)}\"";
				// Finally, we assign the action our finished shell command before it executes
				stripAction.CommandArguments = shellCommand;
			}

			return outputFiles;
		}

		protected override void GetLinkArguments_Optimizations(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			base.GetLinkArguments_Optimizations(linkEnvironment, arguments);

			arguments.Add("-dead_strip");

			// unsupported, Apple ld deduplicates identical code by default
			arguments.Remove("-Wl,--icf=all");
			if (TargetRules?.bIdenticalCodeFolding == false)
			{
				arguments.Add("-Wl,-no_deduplicate");
			}

			bool ltoEnabled = Options.HasFlag(ClangToolChainOptions.EnableLinkTimeOptimization);
			bool thinLTOEnabled = Options.HasFlag(ClangToolChainOptions.EnableThinLTO);

			if (ltoEnabled && thinLTOEnabled)
			{
				arguments.Remove("-Wl,--thinlto-jobs=all"); // unsupported

				if (linkEnvironment.ThinLTOCacheDirectory != null)
				{
					arguments.RemoveAll(x => x.StartsWith("-Wl,--thinlto-cache", StringComparison.Ordinal));
				}
			}

			if (UsesPortableLibLTO)
			{
				arguments.Add($"-Xlinker -lto_library -Xlinker \"{NormalizeCommandLinePath(PortableToolchain!.LibLTOPath!, linkEnvironment.RootPaths)}\"");
			}
		}

		protected override void GetLinkArguments_Debugging(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			base.GetLinkArguments_Debugging(linkEnvironment, arguments);

			arguments.Remove("-Wl,--build-id=sha1"); // unsupported, Apple ld writes LC_UUID instead
		}

		/// <inheritdoc/>
		protected override void GetLinkArguments_Timing(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			// Apple ld has no time trace and prints its timing instead
			if (linkEnvironment.PrintTimingInfo)
			{
				arguments.Add("-Wl,-print_statistics");
			}
		}

		protected override void GetLinkArguments_Global(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			base.GetLinkArguments_Global(linkEnvironment, arguments);

			arguments.Add($"-isysroot \"{NormalizeCommandLinePath(Settings.GetSDKPath(linkEnvironment.Architecture), linkEnvironment.RootPaths)}\"");

			if (!linkEnvironment.IsBuildingDLL)
			{
				string platformName = linkEnvironment.Architecture == UnrealArch.IOSSimulator ? Settings.SimulatorPlatformDirName : Settings.PlatformDirName;
				DirectoryReference libSwiftDir = DirectoryReference.Combine(ApplePlatformSDK.GetToolchainDirectory(), "..", "lib", "swift", platformName);
				arguments.Add($"-L\"{NormalizeCommandLinePath(libSwiftDir, linkEnvironment.RootPaths)}\"");
			}

			arguments.Add("-L\"/usr/lib/swift\"");

			// Pass through architecture and OS info		
			arguments.Add(FormatArchitectureArg(linkEnvironment.Architectures));
			arguments.Add($"-target {Settings.GetTargetTuple(linkEnvironment.Architecture, Target!.Platform, Target!.Type)}");
		}

		/// <summary>
		/// Whether a link keeps its LTO objects for dsymutil. Stub links are excluded because they share the binary's file name and never feed dsymutil.
		/// </summary>
		protected static bool RetainsLTOObjects(LinkEnvironment linkEnvironment, bool buildImportLibraryOnly)
		{
			return linkEnvironment.AllowLTCG && !linkEnvironment.IsBuildingLibrary && !buildImportLibraryOnly;
		}

		/// <summary>
		/// Keeps LTO objects in the intermediate directory so dsymutil can read them without them being packaged with the binaries.
		/// </summary>
		protected void GetLinkArguments_LTOObjectPath(LinkEnvironment linkEnvironment, FileItem outputFile, bool buildImportLibraryOnly, List<string> arguments)
		{
			if (!RetainsLTOObjects(linkEnvironment, buildImportLibraryOnly))
			{
				return;
			}

			if (linkEnvironment.IntermediateDirectory == null)
			{
				throw new BuildException($"Linking {outputFile.Name} with LTO requires an intermediate directory for its LTO objects.");
			}

			DirectoryReference ltoObjectDir = DirectoryReference.Combine(linkEnvironment.IntermediateDirectory, $"{outputFile.Name}.lto.o");
			arguments.Add($"-Xlinker -object_path_lto -Xlinker \"{NormalizeCommandLinePath(ltoObjectDir, linkEnvironment.RootPaths)}\"");
		}

		protected override void GetArchiveArguments_Global(LinkEnvironment linkEnvironment, List<string> arguments)
		{
			base.GetArchiveArguments_Global(linkEnvironment, arguments);
			arguments.Add("-static");
		}

		#region Stub Xcode Projects

		internal static async Task<DirectoryReference?> GenerateProjectFilesAsync(FileReference? projectFile, string[] arguments, string? singleTargetName, ILogger logger)
		{
			ProjectFileGenerator.GenerateProjectFiles = true;
			try
			{
				CommandLineArguments cmdLine = new(arguments);

				PlatformProjectGeneratorCollection platformProjectGenerators = new();
				platformProjectGenerators.RegisterPlatformProjectGenerator(UnrealTargetPlatform.Mac, new MacProjectGenerator(cmdLine, logger), logger);
				platformProjectGenerators.RegisterPlatformProjectGenerator(UnrealTargetPlatform.IOS, new IOSProjectGenerator(cmdLine, logger), logger);
				platformProjectGenerators.RegisterPlatformProjectGenerator(UnrealTargetPlatform.TVOS, new TVOSProjectGenerator(cmdLine, logger), logger);

				XcodeProjectFileGenerator generator = new(projectFile, new(logger), cmdLine);
				// this could be improved if ProjectFileGenerator constructor took a Arguments param, and it could parse it there instead of the GenerateProjectFilesMode
				generator.SingleTargetName = singleTargetName;
				// don't need the editor data since these are stub projects
				ProjectFileGenerator.Current = generator;
				// TODO: The result of this call has never been consumed.
				// It's implicitly assumed that `Generator.XCWorkspace` is null iff GenerateProjectFiles fails.
				_ = await generator.GenerateProjectFilesAsync(platformProjectGenerators, arguments, logger);
				ProjectFileGenerator.Current = null;
				return generator.XCWorkspace;
			}
			catch (Exception ex)
			{
				logger.LogError(ex, "{Exception}", ex.ToString());
			}
			finally
			{
				ProjectFileGenerator.GenerateProjectFiles = false;
			}
			return null;
		}

		/// <summary>
		/// Genearate an run-only Xcode project, that is not meant to be used for anything else besides code-signing/running/etc of the native .app bundle
		/// </summary>
		/// <param name="uprojectFile">Location of .uproject file (or null for the engine project</param>
		/// <param name="platform">The platform to generate a project for</param>
		/// <param name="targetName">The name of the target being built, so we can generate a more minimal project</param>
		/// <param name="forDistribution">True if this is making a bild for uploading to app store</param>
		/// <param name="noEntitlements">True if we shouldn't use entitlements</param>
		/// <param name="logger">Logging object</param>
		/// <returns>The .xcworkspace that was made</returns>
		internal static async Task<DirectoryReference?> GenerateRunOnlyXcodeProjectAsync(FileReference? uprojectFile, UnrealTargetPlatform platform, string targetName, bool forDistribution, bool noEntitlements, ILogger logger)
		{
			List<string> options =
			[
				$"-platforms={platform}",
				"-DeployOnly",
				"-NoIntellisense",
				"-NoDotNet",
				"-IgnoreJunk",
				noEntitlements ? "-noEntitlements" : "",
				forDistribution ? "-distribution" : "-development",
				"-IncludeTempTargets",
				"-projectfileformat=XCode",
				"-automated",
			];

			if (!String.IsNullOrEmpty(targetName))
			{
				options.Add($"-singletarget={targetName}");
			}

			if (uprojectFile == null || uprojectFile.IsUnderDirectory(Unreal.EngineDirectory))
			{
				// @todo do we need these? where would the bundleid come from if there's no project?
				//				Options.Add("-bundleID=" + BundleID);
				//				Options.Add("-appname=" + AppName);
				// @todo add an option to only add Engine target?
			}
			else
			{
				options.Add($"-project=\"{uprojectFile.FullName}\"");
				options.Add("-game");
			}

			// we need to be in Engine/Source for some build.cs files
			string currentCWD = Environment.CurrentDirectory;
			Environment.CurrentDirectory = DirectoryReference.Combine(Unreal.EngineDirectory, "Source").FullName;
			DirectoryReference? generatedProjectFile = await GenerateProjectFilesAsync(uprojectFile, [.. options], targetName, logger);
			Environment.CurrentDirectory = currentCWD;
			return generatedProjectFile;
		}

		static string IdOrNameParam(string id)
		{
			string oldFormat = "^[0-9,a-f]{40}$";
			string newFormat = "^[0-9,A-F]{8}-[0-9,A-F]{16}$";
			if (Regex.IsMatch(id, oldFormat) || Regex.IsMatch(id, newFormat))
			{
				return $"id={id}";
			}
			return $"name={id}";
		}

		internal static int FinalizeAppWithXcode(DirectoryReference xcodeProject, UnrealTargetPlatform platform, UnrealArchitectures architectures, bool useAutomaticCodeSigning, string schemeName, string configuration, string action, string extraOptions, ILogger logger, List<string>? destinationIds=null)
		{
			// Acquire a different mutex to the regular UBT instance, since this mode will be called as part of a build. We need the mutex to ensure that building two modular configurations 
			// in parallel don't clash over writing shared *.modules files (eg. DebugGame and Development editors).
			string mutexName = GlobalSingleInstanceMutex.GetUniqueMutexForPath("UnrealBuildTool_XcodeBuild", Unreal.RootDirectory);
			using (SingleInstanceMutex.Acquire(mutexName))
			{
				for (int pass = 0; pass < 2; pass++)
				{
					string destinationParam;
					// use generic:
					//   - for Mac, the destination seems to want name="My Mac", not the real name of the Mac
					//   - when no destinations were supplied
					//   - when trying to build iOS app to run on local mac 
					//   - when using manual codesigning because the main use of this is to update provisioning information (reducing potential for issues)
					if (platform == UnrealTargetPlatform.Mac ||
						destinationIds == null ||
						destinationIds.Count == 0 ||
						destinationIds[0].Length == 0 ||
						destinationIds[0].Contains(AppleToolChainSettings.LocalMacUUID, StringComparison.Ordinal) ||
						!useAutomaticCodeSigning)
					{
						destinationParam = $"-destination generic/platform=\"{AppleExports.GetDestinationPlatform(platform, architectures)}\"";
					}
					else
					{
						string destPlatform = AppleExports.GetDestinationPlatform(platform, architectures);
						destinationParam = String.Join(" ", destinationIds.Select(x => $"-destination \"platform={destPlatform},{IdOrNameParam(x)}\""));
					}

					if(useAutomaticCodeSigning && !Unreal.IsBuildMachine())
					{
						(new AppleCertificateVerification(logger)).VerifyCertificateInstallation();
					}

					List<string> arguments =
					[
						"UBT_NO_POST_DEPLOY=true",
						FileReference.Combine(ApplePlatformSDK.DeveloperDir, "usr/bin/xcodebuild").FullName,
						action,
						$"-workspace \"{xcodeProject.FullName}\"",
						$"-scheme \"{schemeName}\"",
						$"-configuration \"{configuration}\"",
						destinationParam,
						// xcode gets confused it we _just_ wrote out entitlements while generating the temp project, and it thinks it was modified _during_ building
						// but it wasn't, it was written before the build started
						"CODE_SIGN_ALLOW_ENTITLEMENTS_MODIFICATION=YES",
						extraOptions,
						//$"-sdk {SDKName}",
					];

					if (pass == 0)
					{
						arguments.Add("-hideShellScriptEnvironment");
					}

					Console.WriteLine("params: {0}", String.Join(" ", arguments));

#pragma warning disable CA2000 // Utils.RunLocalProcess takes ownership and disposes it
					Process localProcess = new();
#pragma warning restore CA2000
					localProcess.StartInfo = new ProcessStartInfo("/usr/bin/env", String.Join(" ", arguments));
					localProcess.OutputDataReceived += (sender, args) => { LocalProcessOutput(args, false, logger); };
					localProcess.ErrorDataReceived += (sender, args) =>
					{
						if (args != null && args.Data != null
						&& args.Data.Contains("Failed to load profile", StringComparison.Ordinal) && args.Data.Contains("<stdin>", StringComparison.Ordinal))
						{
							logger.LogInformation("Silencing the following provision profile error, it is not affecting code signing:");
							LocalProcessOutput(args, false, logger);
						}
						else
						{
							LocalProcessOutput(args, true, logger);
						}
					};

					// if first pass succeeded, return 0, otherwise return whatever the exit code is
					int exitCode = Utils.RunLocalProcess(localProcess, provideEmptyStandardInput: true);
					if (exitCode == 0 || pass > 0)
					{
						return exitCode;
					}

					logger.LogWarning("");
					logger.LogWarning("");
					logger.LogWarning("**************************************************************************************************************");
					logger.LogWarning("* App finalization failed, running again with all environment variables displayed to help diagnose the error *");
					logger.LogWarning("**************************************************************************************************************");
					logger.LogWarning("");
					logger.LogWarning("");
				}
			}
			return -1;
		}

		static void LocalProcessOutput(DataReceivedEventArgs? args, bool isError, ILogger logger)
		{
			if (args != null && args.Data != null)
			{
				if (isError)
				{
					logger.LogError("{Message}", args.Data.TrimEnd());
				}
				else
				{
					logger.LogInformation("{Message}", args.Data.TrimEnd());
				}
			}
		}

		#endregion
	};

	class ApplePostBuildSyncTarget
	{
		public FileReference? ProjectFile;
		public UnrealTargetPlatform Platform;
		public required UnrealArchitectures Architectures;
		public UnrealTargetConfiguration Configuration;
		public required string TargetName;

		// For iOS/TVOS
		[JsonPropertyName("bCreateStubIPA")]
		public bool CreateStubIPA;
		public string? RemoteImportProvision;
		public string? RemoteImportCertificate;
		public string? RemoteImportCertificatePassword;
		public required DirectoryReference ProjectIntermediateDirectory;
		public required FileReference StubOutputPath;

		[SetsRequiredMembers]
		public ApplePostBuildSyncTarget(ReadOnlyTargetRules target, FileItem executable, DirectoryReference intermediateDir)
		{
			Platform = target.Platform;
			Configuration = target.Configuration;
			Architectures = target.Architectures;
			ProjectFile = target.ProjectFile;
			TargetName = target.Name;

			CreateStubIPA = target.IOSPlatform.bCreateStubIPA;
			RemoteImportProvision = target.IOSPlatform.ImportProvision;
			RemoteImportCertificate = target.IOSPlatform.ImportCertificate;
			RemoteImportCertificatePassword = target.IOSPlatform.ImportCertificatePassword;
			ProjectIntermediateDirectory = intermediateDir;

			StubOutputPath = executable.Location;
		}

		/// <summary>
		/// Constructor required for JSON serialization.
		/// </summary>
		[JsonConstructor]
		private ApplePostBuildSyncTarget()
		{
		}
	}

	internal sealed class ApplePostBuildSyncMode : IToolMode<ApplePostBuildSyncMode>
	{
		public static string Name => "ApplePostBuildSync";
		public static ToolModeOptions Options => ToolModeOptions.XmlConfig | ToolModeOptions.BuildPlatforms;

		[CommandLine("-Input=", Required = true)]
		public FileReference? InputFile = null;

		[CommandLine("-XmlConfigCache=")]
		public FileReference? XmlConfigCache = null;

		[Obsolete("Deprecated in UE5.8. Modern Xcode is now the only option")] 
		[CommandLine("-ModernXcode")]
		public bool ModernXcode = true;

		[CommandLine("-noEntitlements")]
		public bool NoEntitlements;

		public async Task<int> ExecuteAsync(CommandLineArguments arguments, ILogger logger)
		{
			arguments.ApplyTo(this);
			arguments.CheckAllArgumentsUsed();

			// Run the PostBuildSync command
			ApplePostBuildSyncTarget target;
			using (FileStream fileStream = FileReference.Open(InputFile!, FileMode.Open, FileAccess.Read, FileShare.Read))
			{
				ApplePostBuildSyncTarget? maybeTarget = await JsonSerializer.DeserializeAsync<ApplePostBuildSyncTarget>(fileStream, AppleToolChain.SerializerOptions);
				target = maybeTarget ?? throw new BuildLogEventException("Post-build sync target file '{FilePath}' was invalid", InputFile!);
			}

			return PostBuildSync(target, logger);
		}

		private static int PostBuildSync(ApplePostBuildSyncTarget target, ILogger logger)
		{
			// generate the IOS plist file every time
			if (target.Platform.IsInGroup(UnrealPlatformGroup.IOS))
			{
				string gameName = target.ProjectFile == null ? "UnrealGame" : target.ProjectFile.GetFileNameWithoutAnyExtensions();
				// most of these params are uused in modern
				UEDeployIOS.GenerateIOSPList(target.ProjectFile, target.Configuration, AppleToolChain.GetActualProjectDirectory(target.ProjectFile).FullName, target.ProjectFile == null, gameName, isClient: false,
					gameName, Unreal.EngineDirectory.FullName, "", null, null, false, logger);
			}

			// if xcode is building this, it will also do the Run stuff anyway, so no need to do it here as well
			if (Environment.GetEnvironmentVariable("UE_BUILD_FROM_XCODE") == "1")
			{
				return 0;
			}

			string extraOptions = "";
			// for mobile builds (which need real codesigning to be able to run), we use dummy codesigning when making a .stub (which will
			// be sent to Windows an re-codesigned), or when making UnrealGame.app without a .uproject (we will always make a .app
			// again with a .uproject on the commandline to be able to get the staged data that will be pulled in to the app - we can't run 
			// without a Staged directory, so this dummy codesigned .app won't be used directly)

			// NOTE: Actually for _now_ we are using legacy-style signing with temp keychain because IPhonePackager cannot codesign
			// Frameworks, so we have to do full non-dummy signing of stubs until we get IPP working
			bool useDummySigning = target.Platform != UnrealTargetPlatform.Mac && (target.ProjectFile == null);
			bool createStub = target.Platform.IsInGroup(UnrealPlatformGroup.IOS) && target.CreateStubIPA;
			// if we want dummy signing (no project at all) then we don't want to use legacy signing - that is only used for remote builds from Windows
			bool useLegacyStubSigning = createStub && !useDummySigning;

			if (useLegacyStubSigning)
			{
				// create and run a script that will make a temp keychain, and return the options needed to pass to xcodebuild to use it
				extraOptions += SetupRemoteCodesigning(target);
			}

			int exitCode = AppleExports.BuildWithStubXcodeProject(target.ProjectFile, target.Platform, target.Architectures, target.Configuration, target.TargetName,
				AppleExports.XcodeBuildMode.PostBuildSync, logger, extraOptions, forceDummySigning: useDummySigning);

			// restore the keychain as soon as possible
			if (useLegacyStubSigning)
			{
				// cleanup the 
				CleanupRemoteCodesigning(target);
			}

			if (exitCode != 0)
			{
				logger.LogError("ERROR: Failed to finalize the .app with Xcode. Check the log for more information");
			}

			if (createStub)
			{
				IOSToolChain.PackageStub(target.StubOutputPath.Directory.FullName, target.TargetName, target.StubOutputPath.GetFileNameWithoutExtension(), AppleExports.CreatingAppOnWindows(target.ProjectFile), !useLegacyStubSigning);
			}

			return exitCode;
		}

		// This is hopefully until we can get codesigning of Frameworks working in IPhonePackager, then we can go back to dummy codesigning, without needing
		// to mess with keychains and what not
		private static string SetupRemoteCodesigning(ApplePostBuildSyncTarget target)
		{
			FileReference tempKeychain = FileReference.Combine(target.ProjectIntermediateDirectory!, "TempKeychain.keychain");
			FileReference signProjectScript = FileReference.Combine(target.ProjectIntermediateDirectory!, "SignProject.sh");
			string mobileProvisionUUID = "";
			string signingCertificate = "";

			using (StreamWriter writer = new(signProjectScript.FullName))
			{
				// Boilerplate
				writer.WriteLine("#!/bin/sh");
				writer.WriteLine("set -e");
				writer.WriteLine("set -x");
				// Copy the mobile provision into the system store
				if (target.RemoteImportProvision == null || target.RemoteImportCertificate == null)
				{
					throw new BuildException("Expecting stub to be run with -ImportCertificate and -ImportProvision when using modern xcode");
				}

				// copy the provision into standard location
				writer.WriteLine("mkdir -p {0}", Utils.EscapeShellArgument(AppleExports.GetProvisionDirectory().FullName));
				writer.WriteLine("cp -f {0} {1}", Utils.EscapeShellArgument(target.RemoteImportProvision), Utils.EscapeShellArgument(AppleExports.GetProvisionDirectory().FullName));
				MobileProvisionContents mobileProvision = MobileProvisionContents.Read(new FileReference(target.RemoteImportProvision));
				mobileProvisionUUID = mobileProvision.GetUniqueId();

				// Get the signing certificate to use
				X509Certificate2 certificate;
				try
				{
					certificate = X509CertificateLoader.LoadPkcs12FromFile(target.RemoteImportCertificate, target.RemoteImportCertificatePassword ?? "");
				}
				catch (Exception ex)
				{
					throw new BuildException(ex, "Unable to read certificate '{0}': {1}", target.RemoteImportCertificate, ex.Message);
				}
				// Read the name from the certificate
				signingCertificate = certificate.GetNameInfo(X509NameType.SimpleName, false);

				// Install a certificate given on the command line to a temporary keychain
				writer.WriteLine("security delete-keychain \"{0}\" || true", tempKeychain);
				writer.WriteLine("security create-keychain -p \"A\" \"{0}\"", tempKeychain);
				writer.WriteLine("security list-keychains -s \"{0}\"", tempKeychain);
				writer.WriteLine("security list-keychains");
				writer.WriteLine("security set-keychain-settings -t 3600 -l  \"{0}\"", tempKeychain);
				writer.WriteLine("security -v unlock-keychain -p \"A\" \"{0}\"", tempKeychain);
				writer.WriteLine("security import {0}/Build/IOS/AppleWorldwideDeveloperRelationsCA.pem -k \"{1}\"", Utils.EscapeShellArgument(Unreal.EngineDirectory.FullName), tempKeychain);
				writer.WriteLine("security import {0} -P {1} -k \"{2}\" -T /usr/bin/codesign -T /usr/bin/security -t agg", Utils.EscapeShellArgument(target.RemoteImportCertificate), Utils.EscapeShellArgument(target.RemoteImportCertificatePassword!), tempKeychain);
				writer.WriteLine("security set-key-partition-list -S apple-tool:,apple:,codesign: -s -k \"A\" -D '{0}' -t private {1}", signingCertificate, tempKeychain);
			}

			// run the script
			Utils.RunLocalProcessAndReturnStdOut("/bin/sh", $"\"{signProjectScript.FullName}\"");

			// Set parameters to make sure it uses the correct identity and keychain
			// pass back the comandline arguments to xcodebuild to use these certicicates
			return $" CODE_SIGN_STYLE=Manual CODE_SIGN_IDENTITY=\"{signingCertificate}\" PROVISIONING_PROFILE_SPECIFIER={mobileProvisionUUID}";
		}

		private static void CleanupRemoteCodesigning(ApplePostBuildSyncTarget target)
		{
			FileReference tempKeychain = FileReference.Combine(target.ProjectIntermediateDirectory!, "TempKeychain.keychain");

			FileReference cleanProjectScript = FileReference.Combine(target.ProjectIntermediateDirectory!, "CleanProject.sh");
			using (StreamWriter cleanWriter = new(cleanProjectScript.FullName))
			{
				cleanWriter.WriteLine("#!/bin/sh");
				cleanWriter.WriteLine("set -e");
				cleanWriter.WriteLine("set -x");
				// Remove the temporary keychain from the search list
				cleanWriter.WriteLine("security delete-keychain \"{0}\" || true", tempKeychain);
				// Restore the login keychain as active
				cleanWriter.WriteLine("security list-keychain -s login.keychain");
			}

			Utils.RunLocalProcessAndReturnStdOut("/bin/sh", $"\"{cleanProjectScript.FullName}\"");
		}

		private static FileItem GetPostBuildOutputFile(FileReference executable, string targetName, UnrealTargetPlatform platform)
		{
			FileReference stagedExe;
			if (platform == UnrealTargetPlatform.Mac)
			{
				stagedExe = FileReference.Combine(executable.Directory, executable.GetFileName() + ".app/Contents/PkgInfo");
			}
			else
			{
				stagedExe = FileReference.Combine(executable.Directory, targetName + ".app", targetName);
			}
			return FileItem.GetItemByFileReference(stagedExe);
		}

		public static Action CreatePostBuildSyncAction(ReadOnlyTargetRules target, FileItem executable, DirectoryReference intermediateDir, IActionGraphBuilder graph, bool noEntitlements = false)
		{
			ApplePostBuildSyncTarget postBuildSync = new(target, executable, intermediateDir);
			FileReference postBuildSyncFile = FileReference.Combine(intermediateDir!, $"PostBuildSync_{target.Name}.json");
			DirectoryReference.CreateDirectory(postBuildSyncFile.Directory);
			using (FileStream stream = new(postBuildSyncFile.FullName, FileMode.Create, FileAccess.Write))
			{
				JsonSerializer.Serialize(stream, postBuildSync, AppleToolChain.SerializerOptions);
			}

			string postBuildSyncArguments = String.Format(" -Input=\"{0}\" -XmlConfigCache=\"{1}\" -remoteini=\"{2}\" {3}", postBuildSyncFile, XmlConfig.CacheFile, UnrealBuildTool.GetRemoteIniPath(), noEntitlements ? "-noEntitlements" : "");
			Action postBuildSyncAction = graph.CreateRecursiveAction<ApplePostBuildSyncMode>(ActionType.CreateAppBundle, postBuildSyncArguments);
			postBuildSyncAction.PrerequisiteItems.Add(executable);
			postBuildSyncAction.ProducedItems.Add(GetPostBuildOutputFile(executable.Location, target.Name, target.Platform));
			postBuildSyncAction.StatusDescription = $"Executing PostBuildSync [{executable.Location}]";

			if (target.Platform == UnrealTargetPlatform.IOS || target.Platform == UnrealTargetPlatform.TVOS)
			{
				// @todo: do we need one per Target for IOS? Client? I dont think so for Modern
				FileReference plistFile = FileReference.Combine(AppleToolChain.GetActualProjectDirectory(target.ProjectFile), "Build/IOS/UBTGenerated/Info.Template.plist");
				postBuildSyncAction.ProducedItems.Add(FileItem.GetItemByFileReference(plistFile));

				if (postBuildSync.CreateStubIPA)
				{
					FileReference stubFile = FileReference.Combine(executable.Directory.Location, executable.Location.GetFileNameWithoutExtension() + ".stub");
					postBuildSyncAction.ProducedItems.Add(FileItem.GetItemByFileReference(stubFile));
				}
			}

			return postBuildSyncAction;
		}
	}
}
