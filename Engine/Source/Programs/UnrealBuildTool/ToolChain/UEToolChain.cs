// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	abstract class UEToolChain
	{
		protected readonly ILogger Logger;

		// Return the extension for response files
		public static string ResponseExt => ".rsp";

		public UEToolChain(ILogger inLogger)
		{
			Logger = inLogger;
		}

		/// <summary>
		/// Prepares the environment for building
		/// </summary>
		public virtual void SetEnvironmentVariables()
		{
		}

		/// <summary>
		/// Returns the version info for the toolchain. This will be output before building.
		/// </summary>
		/// <returns>String describing the current toolchain</returns>>
		public virtual void GetVersionInfo(List<string> lines)
		{
		}

		public virtual void GetExternalDependencies(HashSet<FileItem> externalDependencies)
		{
		}

		/// <summary>
		/// Normalize a path for use in a command line, making it relative to Engine/Source if under the root directory
		/// </summary>
		/// <param name="reference">The FileSystemReference to normalize</param>
		/// <returns>Normalized path as a string</returns>
		protected static string NormalizeCommandLinePath(FileSystemReference reference)
		{
			string path = reference.FullName;
			// Try to use a relative path to shorten command line length.
			if (reference.IsUnderDirectory(Unreal.RootDirectory))
			{
				path = reference.MakeRelativeTo(Unreal.EngineSourceDirectory);
			}
			if (Path.DirectorySeparatorChar == '\\')
			{
				path = path.Replace("\\", "/", StringComparison.Ordinal);
			}
			return path;
		}

		/// <summary>
		/// Normalize a path for use in a command line, making it relative if under the Root Directory
		/// </summary>
		/// <param name="item">The FileItem to normalize</param>
		/// <returns>Normalized path as a string</returns>
		protected static string NormalizeCommandLinePath(FileItem item) => NormalizeCommandLinePath(item.Location);

		/// <summary>
		/// Normalize a path for use in a command line, making it relative to Engine/Source if under the root directory
		/// </summary>
		/// <param name="reference">The FileSystemReference to normalize</param>
		/// <param name="rootPaths">The root paths to use for normalization</param>
		/// <returns>Normalized path as a string</returns>
		public virtual string NormalizeCommandLinePath(FileSystemReference reference, CppRootPaths rootPaths) =>
			NormalizeDefaultCommandLinePath(reference, rootPaths);

		/// <summary>
		/// The default implementation of <see cref="NormalizeCommandLinePath(FileSystemReference, CppRootPaths)"/>, for callers
		/// with no toolchain instance at hand.
		/// </summary>
		/// <param name="reference">The FileSystemReference to normalize</param>
		/// <param name="rootPaths">The root paths to use for normalization</param>
		/// <returns>Normalized path as a string</returns>
		internal static string NormalizeDefaultCommandLinePath(FileSystemReference reference, CppRootPaths rootPaths) =>
			rootPaths.GetVfsOverlayPath(reference, out string? vfsPath) ? vfsPath : NormalizeCommandLinePath(reference);

		/// <summary>
		/// Normalize a path for use in a command line, making it relative if under the Root Directory
		/// </summary>
		/// <param name="item">The FileItem to normalize</param>
		/// <param name="rootPaths">The root paths to use for normalization</param>
		/// <returns>Normalized path as a string</returns>
		public virtual string NormalizeCommandLinePath(FileItem item, CppRootPaths rootPaths) => NormalizeCommandLinePath(item.Location, rootPaths);

		/// <summary>
		/// Adds the arguments enabling the upstream distributed ThinLTO (DTLTO) interface, which hands the
		/// ThinLTO backend compilations to a distributor process as jobs. lld-link takes COFF-style options
		/// while ELF-style linkers take gnu-style options through the compiler driver.
		/// </summary>
		/// <param name="arguments">List to receive the linker arguments</param>
		/// <param name="remoteCompiler">Compiler for the distributor to run for backend compilations</param>
		/// <param name="rootPaths">Root paths for path normalization; the paths must be virtualizable because build machines run with vfs roots and reject raw paths</param>
		/// <param name="lldLink">True to emit COFF-style (lld-link) options, false for gnu-style</param>
		/// <param name="remoteCompilerArguments">Optional extra arguments for the remote compiler; appended after the distributor-generated arguments</param>
		protected void AddThinLTODistributorArguments(List<string> arguments, FileReference remoteCompiler, CppRootPaths rootPaths, bool lldLink, IEnumerable<string>? remoteCompilerArguments = null)
		{
			Logger.LogInformation("Using Distributed ThinLTO (DTLTO)");

#pragma warning disable CA1308 // Normalize strings to uppercase
			FileReference distributor = OperatingSystem.IsWindows()
				? FileReference.Combine(Unreal.EngineDirectory, "Binaries", BuildHostPlatform.Current.Platform.ToString(), "UnrealBuildAccelerator", RuntimeInformation.ProcessArchitecture.ToString().ToLowerInvariant(), "UbaCli.exe")
				: FileReference.Combine(Unreal.EngineDirectory, "Binaries", BuildHostPlatform.Current.Platform.ToString(), "UnrealBuildAccelerator", "UbaCli");
#pragma warning restore CA1308 // Normalize strings to uppercase
			if (lldLink)
			{
				arguments.Add($"/thinlto-distributor:\"{NormalizeCommandLinePath(distributor, rootPaths)}\"");
				arguments.Add($"/thinlto-remote-compiler:\"{NormalizeCommandLinePath(remoteCompiler, rootPaths)}\"");
			}
			else
			{
				arguments.Add($"-Wl,--thinlto-distributor=\"{NormalizeCommandLinePath(distributor, rootPaths)}\"");
				arguments.Add($"-Wl,--thinlto-remote-compiler=\"{NormalizeCommandLinePath(remoteCompiler, rootPaths)}\"");
			}

			if (remoteCompilerArguments != null)
			{
				foreach (string remoteArg in remoteCompilerArguments)
				{
					arguments.Add(lldLink ? $"/thinlto-remote-compiler-arg:{remoteArg}" : $"-Wl,--thinlto-remote-compiler-arg={remoteArg}");
				}
			}
		}

		public static DirectoryReference GetModuleInterfaceDir(DirectoryReference outputDir)
		{
			return DirectoryReference.Combine(outputDir, "Ifc");
		}

		// Return the path to the cpp compiler that will be used by this toolchain.
		public virtual FileReference? GetCppCompilerPath()
		{
			return null;
		}

		public virtual FileItem? CopyDebuggerVisualizer(FileItem sourceFile, DirectoryReference intermediateDirectory, IActionGraphBuilder graph)
		{
			return null;
		}

		public virtual FileItem? LinkDebuggerVisualizer(FileItem sourceFile, DirectoryReference intermediateDirectory)
		{
			return null;
		}

		protected abstract CPPOutput CompileCPPFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, string moduleName, IActionGraphBuilder graph);

		public CPPOutput CompileAllCPPFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, string moduleName, IActionGraphBuilder graph)
		{
			UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(compileEnvironment.Platform);
			// compile architectures separately if needed
			if (archConfig.Mode == UnrealArchitectureMode.SingleTargetCompileSeparately || archConfig.Mode == UnrealArchitectureMode.SingleTargetLinkSeparately)
			{
				CPPOutput result = new();
				foreach (UnrealArch arch in compileEnvironment.Architectures.Architectures)
				{
					// determine the output location of intermediates (so, if OutputDir had the arch name in it, like Intermediate/x86+arm64, we would replace it with either emptry string
					// or a single arch name depending on if the platform uses architecture directories for the architecture)
					// @todo Add ArchitectureConfig.RequiresArchitectureFilenames but for directory -- or can we just use GetFolderNameForArch?!?!?
					//					string ArchReplacement = (Arch == ArchitectureWithoutMarkup()) ? "" : ArchConfig.GetFolderNameForArchitecture(Arch);

					string platformArchitecturesString = archConfig.GetFolderNameForArchitectures(compileEnvironment.Architectures);
					DirectoryReference archOutputDir = new(outputDir.FullName.Replace(platformArchitecturesString, archConfig.GetFolderNameForArchitecture(arch), StringComparison.Ordinal));

					CppCompileEnvironment archEnvironment = new(compileEnvironment, arch);
					if (archEnvironment.UserIncludePaths.Remove(outputDir))
					{
						archEnvironment.UserIncludePaths.Add(archOutputDir);
					}
					CPPOutput archResult = CompileCPPFiles(archEnvironment, inputFiles, archOutputDir, moduleName, graph);
					result.Merge(archResult, arch);
				}
				return result;
			}

			return CompileCPPFiles(compileEnvironment, inputFiles, outputDir, moduleName, graph);
		}

		public virtual CPPOutput CompileRCFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
			return new();
		}

		public virtual CPPOutput ConvertRCFiles(LinkEnvironment linkEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
			CPPOutput result = new();
			result.ObjectFiles.AddRange(inputFiles);
			return result;
		}

		protected abstract CPPOutput CompileISPCFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph);

		public CPPOutput CompileAllISPCFiles(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
			UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(compileEnvironment.Platform);
			// compile architectures separately if needed
			if (archConfig.Mode == UnrealArchitectureMode.SingleTargetCompileSeparately || archConfig.Mode == UnrealArchitectureMode.SingleTargetLinkSeparately)
			{
				CPPOutput result = new();
				foreach (UnrealArch arch in compileEnvironment.Architectures.Architectures)
				{
					string platformArchitecturesString = archConfig.GetFolderNameForArchitectures(compileEnvironment.Architectures);
					DirectoryReference archOutputDir = new(outputDir.FullName.Replace(platformArchitecturesString, archConfig.GetFolderNameForArchitecture(arch), StringComparison.Ordinal));

					CppCompileEnvironment archEnvironment = new(compileEnvironment, arch);
					CPPOutput archResult = CompileISPCFiles(archEnvironment, inputFiles, archOutputDir, graph);
					result.Merge(archResult, arch);
				}
				return result;
			}

			return CompileISPCFiles(compileEnvironment, inputFiles, outputDir, graph);
		}

		protected abstract CPPOutput GenerateISPCHeaders(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph);

		public CPPOutput GenerateAllISPCHeaders(CppCompileEnvironment compileEnvironment, IEnumerable<FileItem> inputFiles, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
			UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(compileEnvironment.Platform);
			// compile architectures separately if needed
			if (archConfig.Mode == UnrealArchitectureMode.SingleTargetCompileSeparately || archConfig.Mode == UnrealArchitectureMode.SingleTargetLinkSeparately)
			{
				CPPOutput result = new();
				foreach (UnrealArch arch in compileEnvironment.Architectures.Architectures)
				{
					string platformArchitecturesString = archConfig.GetFolderNameForArchitectures(compileEnvironment.Architectures);
					DirectoryReference archOutputDir = new(outputDir.FullName.Replace(platformArchitecturesString, archConfig.GetFolderNameForArchitecture(arch), StringComparison.Ordinal));

					CppCompileEnvironment archEnvironment = new(compileEnvironment, arch);
					CPPOutput archResult = GenerateISPCHeaders(archEnvironment, inputFiles, archOutputDir, graph);
					result.Merge(archResult, arch);
				}
				return result;
			}
			
			return GenerateISPCHeaders(compileEnvironment, inputFiles, outputDir, graph);
		}

		public virtual void GenerateTypeLibraryHeader(CppCompileEnvironment compileEnvironment, ModuleRules.TypeLibrary typeLibrary, FileReference outputFile, FileReference? outputHeader, IActionGraphBuilder graph)
		{
			throw new NotSupportedException("This platform does not support type libraries.");
		}

		/// <summary>
		/// Allows a toolchain to decide to create an import library if needed for this Environment
		/// </summary>
		/// <param name="linkEnvironment"></param>
		/// <param name="graph"></param>
		/// <returns></returns>
		public virtual FileItem[] LinkImportLibrary(LinkEnvironment linkEnvironment, IActionGraphBuilder graph)
		{
			return [];
		}

		public abstract FileItem? LinkFiles(LinkEnvironment linkEnvironment, bool buildImportLibraryOnly, IActionGraphBuilder graph);
		public virtual FileItem[] LinkAllFiles(LinkEnvironment linkEnvironment, bool buildImportLibraryOnly, IActionGraphBuilder graph)
		{
			List<FileItem> result = [];

			// compile architectures separately if needed
			UnrealArchitectureConfig archConfig = UnrealArchitectureConfig.ForPlatform(linkEnvironment.Platform);
			if (archConfig.Mode == UnrealArchitectureMode.SingleTargetLinkSeparately)
			{
				foreach (UnrealArch arch in linkEnvironment.Architectures.Architectures)
				{
					LinkEnvironment archEnvironment = new(linkEnvironment, arch);

					// determine the output location of intermediates (so, if OutputDir had the arch name in it, like Intermediate/x86+arm64, we would replace it with either emptry string
					// or a single arch name
					//string ArchReplacement = Arch == ArchitectureWithoutMarkup() ? "" : ArchConfig.GetFolderNameForArchitecture(Arch);
					string platformArchitecturesString = archConfig.GetFolderNameForArchitectures(linkEnvironment.Architectures);

					archEnvironment.OutputFilePaths = [.. linkEnvironment.OutputFilePaths.Select(x => new FileReference(x.FullName.Replace(platformArchitecturesString, archConfig.GetFolderNameForArchitecture(arch), StringComparison.Ordinal)))];

					FileItem? linkFile = LinkFiles(archEnvironment, buildImportLibraryOnly, graph);
					if (linkFile != null)
					{
						result.Add(linkFile);
					}
				}
			}
			else
			{
				FileItem? linkFile = LinkFiles(linkEnvironment, buildImportLibraryOnly, graph);
				if (linkFile != null)
				{
					result.Add(linkFile);
				}
			}
			return [.. result];
		}

		public virtual IEnumerable<string> GetGlobalCommandLineArgs(CppCompileEnvironment compileEnvironment)
		{
			return [];
		}

		public virtual IEnumerable<string> GetCPPCommandLineArgs(CppCompileEnvironment compileEnvironment)
		{
			return [];
		}

		public virtual IEnumerable<string> GetCCommandLineArgs(CppCompileEnvironment compileEnvironment)
		{
			return [];
		}

		public virtual CppCompileEnvironment CreateSharedResponseFile(CppCompileEnvironment compileEnvironment, FileReference outResponseFile, IActionGraphBuilder graph)
		{
			return compileEnvironment;
		}

		public virtual void CreateSpecificFileAction(CppCompileEnvironment compileEnvironment, DirectoryReference sourceDir, DirectoryReference outputDir, IActionGraphBuilder graph)
		{
		}

		// Construct a relative path for the intermediate response file
		private static FileReference GetResponseFileName(FileReference location) => location.ChangeExtension($"{location.GetExtension()}{ResponseExt}");

		/// <summary>
		/// Get the name of the response file for the output file
		/// </summary>
		/// <param name="outputFile"></param>
		/// <returns></returns>
		public static FileReference GetResponseFileName(FileItem outputFile) => GetResponseFileName(outputFile.Location);

		/// <summary>
		/// Get the name of the response file for the current linker environment and output file
		/// </summary>
		/// <param name="linkEnvironment"></param>
		/// <param name="outputFile"></param>
		/// <returns></returns>
		public static FileReference GetResponseFileName(LinkEnvironment linkEnvironment, FileItem outputFile)
		{
			// Construct a relative path for the intermediate response file
			return GetResponseFileName(FileReference.Combine(linkEnvironment.IntermediateDirectory ?? outputFile.Directory.Location, outputFile.Location.GetFileName()));
		}

		public virtual ICollection<FileItem> PostBuild(ReadOnlyTargetRules target, FileItem executable, LinkEnvironment executableLinkEnvironment, IActionGraphBuilder graph)
		{
			return [];
		}

		public virtual ICollection<FileItem> PostBuild(ReadOnlyTargetRules target, IEnumerable<FileItem> executables, LinkEnvironment executableLinkEnvironment, IActionGraphBuilder graph)
		{
			// by default, run PostBuild for exe Exe and merge results
			return [.. executables.SelectMany(x => PostBuild(target, x, executableLinkEnvironment, graph))];
		}

		public virtual bool ShouldEnableAutoRTFM(ReadOnlyTargetRules target) => target.bUseAutoRTFMCompiler;

		public virtual void SetUpGlobalEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment globalCompileEnvironment, LinkEnvironment globalLinkEnvironment)
		{
			globalCompileEnvironment.RootPaths.UseVfs = target.bUseVFS;
			globalLinkEnvironment.RootPaths.UseVfs = target.bUseVFS;
			globalCompileEnvironment.RootPaths.TargetUsesVfs = target.bUseVFS;
			globalLinkEnvironment.RootPaths.TargetUsesVfs = target.bUseVFS;

			SetRootFolders(target, target.Platform, target.Architectures, target.IntermediateEnvironment, target.ProjectFile?.Directory, [globalCompileEnvironment.RootPaths, globalLinkEnvironment.RootPaths], globalCompileEnvironment.ProjectRootPaths);

			DirectoryReference? thinLtoCache = DirectoryReference.FromString(target.ThinLTOCacheDirectory);
			if (thinLtoCache != null)
			{
				globalLinkEnvironment.RootPaths.AddExtraPath(("ThinLTOCache", thinLtoCache.FullName));
				EpicGames.UBA.Utils.RegisterPathHash(thinLtoCache, $"{target.Platform}-ThinLTOCache");
			}
		}

		/// <summary>
		/// Sets the root folders of a target: the engine root, generated and intermediate folders, and the project folders when there is a project
		/// </summary>
		/// <param name="target">The target</param>
		/// <param name="platform">Platform of the folders</param>
		/// <param name="architectures">Architectures of the folders</param>
		/// <param name="intermediateEnvironment">Intermediate environment of the folders</param>
		/// <param name="projectDirectory">Project directory, or null for none</param>
		/// <param name="engineRootPaths">Root paths that receive the engine folders</param>
		/// <param name="projectRootPaths">Root paths that receive the project folders</param>
		internal static void SetRootFolders(ReadOnlyTargetRules target, UnrealTargetPlatform platform, UnrealArchitectures architectures, UnrealIntermediateEnvironment intermediateEnvironment, DirectoryReference? projectDirectory, IEnumerable<CppRootPaths> engineRootPaths, CppRootPaths projectRootPaths)
		{
			// The same folders as UEBuildTarget, which forces the default intermediate environment for an installed engine
			if (Unreal.IsEngineInstalled())
			{
				intermediateEnvironment = UnrealIntermediateEnvironment.Default;
			}
			string appName = UEBuildTarget.GetAppName(target);
			string platformFolder = UEBuildTarget.GetPlatformIntermediateFolder(platform, architectures, false);
			string platformFolderNoArch = UEBuildTarget.GetPlatformIntermediateFolder(platform, null, false);

			// Engine modules and the files they share with every module are in these folders, so every compile and link environment has them
			string appFolderName = UEBuildTarget.GetTargetIntermediateFolderName(appName, intermediateEnvironment);
			DirectoryReference engineGenerated = DirectoryReference.Combine(Unreal.EngineDirectory, platformFolderNoArch, appName, "Inc");
			DirectoryReference engineIntermediateNoArch = DirectoryReference.Combine(Unreal.EngineDirectory, platformFolderNoArch, appFolderName);
			DirectoryReference engineIntermediate = DirectoryReference.Combine(Unreal.EngineDirectory, platformFolder, appFolderName);
			foreach (CppRootPaths rootPaths in engineRootPaths)
			{
				rootPaths[CppRootPathFolder.Root] = Unreal.RootDirectory;
				rootPaths[CppRootPathFolder.EngineGenerated] = engineGenerated;
				rootPaths[CppRootPathFolder.EngineIntermediateNoArch] = engineIntermediateNoArch;
				rootPaths[CppRootPathFolder.EngineIntermediate] = engineIntermediate;
				if (Unreal.WritableEngineDirectory != Unreal.EngineDirectory)
				{
					rootPaths.AddExtraPath((CppRootPaths.WritableEngineRootId, Unreal.WritableEngineDirectory.FullName));
				}
			}

			// Modules and binaries merge these into their root paths when needed
			if (projectDirectory != null)
			{
				string targetFolderName = UEBuildTarget.GetTargetIntermediateFolderName(target.Name, intermediateEnvironment);
				projectRootPaths[CppRootPathFolder.Project] = projectDirectory;
				projectRootPaths[CppRootPathFolder.ProjectGenerated] = DirectoryReference.Combine(projectDirectory, platformFolderNoArch, appName, "Inc");
				projectRootPaths[CppRootPathFolder.ProjectExternalGenerated] = DirectoryReference.Combine(projectDirectory, UEBuildTarget.GetPlatformIntermediateFolder(platform, null, true), appName, "Inc");
				projectRootPaths[CppRootPathFolder.ProjectIntermediate] = DirectoryReference.Combine(projectDirectory, platformFolder, targetFolderName);
				projectRootPaths[CppRootPathFolder.ProjectExternalIntermediate] = DirectoryReference.Combine(projectDirectory, UEBuildTarget.GetPlatformIntermediateFolder(platform, architectures, true), targetFolderName);
			}
		}

		public virtual void ModifyBuildProducts(ReadOnlyTargetRules target, UEBuildBinary binary, IEnumerable<string> libraries, IEnumerable<UEBuildBundleResource> bundleResources, Dictionary<FileReference, BuildProductType> buildProducts)
		{
		}

		public virtual void ModifyTargetReceipt(ReadOnlyTargetRules target, TargetReceipt receipt)
		{
		}

		public virtual void FinalizeOutput(ReadOnlyTargetRules target, TargetMakefileBuilder makefileBuilder, DirectoryReference exeDir)
		{
			makefileBuilder.Makefile.PGOProfiles.AddRange(target.PGOProfiles);
		}

		public virtual void PrepareRuntimeDependencies(List<RuntimeDependency> runtimeDependencies, Dictionary<FileReference, FileReference> targetFileToSourceFile, DirectoryReference exeDir)
		{
		}

		/// <summary>
		/// Adds a build product and its associated debug file to a receipt.
		/// </summary>
		/// <param name="outputFile">Build product to add</param>
		/// <param name="outputType">The type of build product</param>
		public virtual bool ShouldAddDebugFileToReceipt(FileReference outputFile, BuildProductType outputType)
		{
			return true;
		}

		/// <summary>
		/// Get the file path to a debug file
		/// </summary>
		/// <param name="outputFile">Binary output file</param>
		/// <param name="debugExtension">debug file extension</param>
		/// <returns>Path to the debug file</returns>
		public virtual FileReference GetDebugFile(FileReference outputFile, string debugExtension)
		{
			//  by default, just change the extension to the debug extension
			return outputFile.ChangeExtension(debugExtension);
		}

		public virtual void SetupBundleDependencies(ReadOnlyTargetRules target, IEnumerable<UEBuildBinary> binaries, string gameName)
		{
		}

		public virtual string GetSDKVersion()
		{
			return "Not Applicable";
		}

		/// <summary>
		/// This is the extension of the file that is added as extra link object. It can be an obj file but also a dynamic list.. depends on the platform
		/// </summary>
		/// <returns>The extension (without dot)</returns>
		public virtual string GetExtraLinkFileExtension()
		{
			throw new NotSupportedException($"This platform does not support merged modules. ({GetType().Name})");
		}

		public virtual IEnumerable<string> GetExtraLinkFileAdditionalSymbols(UEBuildBinaryType binaryType)
		{
			return [];
		}

		/// <summary>
		/// The import library a merged-modules exports pass should write (via UbaObjTool /L) for the given binary
		/// output, or null if the platform doesn't use a separate import library. Windows: a COFF .lib; Linux: the
		/// import-stub .so (same location as the single-pass stubs).
		/// </summary>
		public virtual FileReference? GetMergedModulesImportLibPath(DirectoryReference intermediateDirectory, FileReference output)
		{
			return null;
		}

		/// <summary>
		/// Additional options to provide to UbaObjTool when building for merged modules
		/// </summary>
		public virtual IEnumerable<string> GetMergedModulesAdditionalOptions() => [];

		/// <summary>
		/// Runs the provided tool and argument. Returns the output, using a rexex capture if one is provided
		/// </summary>
		/// <param name="command">Full path to the tool to run</param>
		/// <param name="toolArg">Argument that will be passed to the tool</param>
		/// <param name="expression">null, or a Regular expression to capture in the output</param>
		/// <returns></returns>
		protected static string? RunToolAndCaptureOutput(FileReference command, string toolArg, string? expression = null)
		{
			string processOutput = Utils.RunLocalProcessAndReturnStdOut(command.FullName, toolArg, null);

			if (String.IsNullOrEmpty(expression))
			{
				return processOutput;
			}

			Match m = Regex.Match(processOutput, expression);
			return m.Success ? m.Groups[1].ToString() : null;
		}

		/// <summary>
		/// Runs the provided tool and argument and parses the output to retrieve the version
		/// </summary>
		/// <param name="command">Full path to the tool to run</param>
		/// <param name="versionArg">Argument that will result in the version string being shown (it's ok this is a byproduct of a command that returns an error)</param>
		/// <param name="versionExpression">Regular expression to capture the version. By default we look for four integers separated by periods, with the last two optional</param>
		/// <returns></returns>
		public Version RunToolAndCaptureVersion(FileReference command, string versionArg, string versionExpression = @"(\d+\.\d+(\.\d+)?(\.\d+)?)")
		{
			string? processOutput = RunToolAndCaptureOutput(command, versionArg, versionExpression);

			if (Version.TryParse(processOutput, out Version? toolVersion))
			{
				return toolVersion;
			}

			Logger.LogWarning("Unable to retrieve version from {Command} {Arg}", command, versionArg);

			return new Version(0, 0);
		}
	};
}
