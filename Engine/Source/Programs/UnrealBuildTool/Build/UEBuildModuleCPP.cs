// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

//#define LOG_PCH_PARSING

using System.Collections.Concurrent;
using System.Collections.Frozen;
using System.Diagnostics.CodeAnalysis;
using System.IO.Hashing;
using System.Runtime.InteropServices;
using System.Text;
using EpicGames.Core;
using EpicGames.UHT.Utils;
using EpicGames.Core.Pools;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// A module that is compiled from C++ code.
	/// </summary>
	class UEBuildModuleCPP : UEBuildModule
	{
		/// <summary>
		/// Stores a list of all source files, of different types
		/// </summary>
		public class InputFileCollection
		{
			public readonly List<FileItem> HeaderFiles = [];
			public readonly List<FileItem> ISPCHeaderFiles = [];

			public readonly List<FileItem> IXXFiles = [];
			public readonly List<FileItem> CPPFiles = [];
			public readonly List<FileItem> CFiles = [];
			public readonly List<FileItem> CCFiles = [];
			public readonly List<FileItem> CXXFiles = [];
			public readonly List<FileItem> MFiles = [];
			public readonly List<FileItem> MMFiles = [];
			public readonly List<FileItem> SwiftFiles = [];
			public readonly List<FileItem> RCFiles = [];
			public readonly List<FileItem> ISPCFiles = [];
			public readonly List<FileItem> ProtoFiles = [];

			public IEnumerable<FileItem> AllHeaderFiles => HeaderFiles.Concat(ISPCHeaderFiles);
			public IEnumerable<FileItem> AllCompiledFiles => IXXFiles.Concat(CPPFiles).Concat(CFiles).Concat(CCFiles).Concat(CXXFiles).Concat(MFiles).Concat(MMFiles).Concat(SwiftFiles).Concat(RCFiles).Concat(ISPCFiles);
		}

		/// <summary>
		/// Instance where a CPP file doesn't include the expected header as the first include.
		/// </summary>
		public readonly struct InvalidIncludeDirective
		{
			public FileReference CppFile { get; }
			public FileReference HeaderFile { get; }

			public InvalidIncludeDirective(FileReference cppFile, FileReference headerFile)
			{
				CppFile = cppFile;
				HeaderFile = headerFile;
			}
		}

		/// <summary>
		/// If UHT found any associated UObjects in this module's source files
		/// </summary>
		public bool HasUObjects;

		/// <summary>
		/// If any proto files were found in the module's source files
		/// </summary>
		public bool HasProto;

		/// <summary>
		/// If a hash of this module's source files is written to the target receipt. Set by UEBuildTarget.
		/// </summary>
		public bool WriteSourceHash;

		/// <summary>
		/// If the source hash covers the module's test folders. Set by UEBuildTarget to match what the target the hash is compared with compiles.
		/// </summary>
		public bool SourceHashIncludesTestFiles;

		/// <summary>
		/// The files the module's source hash covers, sorted by path. Set when the module is compiled with WriteSourceHash.
		/// </summary>
		public List<FileItem> SourceHashFiles = [];

		/// <summary>
		/// The directory for this module's generated code
		/// </summary>
		public readonly DirectoryReference? GeneratedCodeDirectory;

		/// <summary>
		/// The directory for this module's generated UHT code
		/// </summary>
		public readonly DirectoryReference? GeneratedCodeDirectoryUHT;

		/// <summary>
		/// The directory for this module's generated VNI code
		/// </summary>
		public readonly DirectoryReference? GeneratedCodeDirectoryVNI;

		/// <summary>
		/// The generated .adm file describing the default AutoRTFM mode of every module this one can
		/// include. Written by UEBuildTarget, and null when the AutoRTFM compiler is not in use.
		/// </summary>
		public FileItem? AutoRTFMModuleDefaultsFile;

		/// <summary>
		/// Module directory. This is just here to reduce number of string creation since it is used in
		/// </summary>
		private readonly DirectoryReference _moduleInterfaceDir;

		/// <summary>
		/// Global override to force all include paths to be always added
		/// </summary>
		public static bool ForceAddGeneratedCodeIncludePath;

		/// <summary>
		/// A directory containing generated cpp files for this module, and the files a generator has declared it will write there.
		/// Declared files are used whether or not they exist yet, since code generation runs alongside makefile generation.
		/// </summary>
		/// <param name="Directory">The directory</param>
		/// <param name="ExpectedFiles">Files the generator will write. Not exhaustive</param>
		public record class GeneratedCppDirectory(DirectoryItem Directory, List<FileItem> ExpectedFiles)
		{
			/// <summary>
			/// Gets the generated files to compile
			/// </summary>
			/// <param name="includeUndeclaredFiles">Whether to add the files in the directory that were not declared</param>
			/// <returns>The declared files, and the other files in the directory if requested</returns>
			public IEnumerable<FileItem> GetFiles(bool includeUndeclaredFiles) => includeUndeclaredFiles ? ExpectedFiles.Concat(Directory.EnumerateFiles()).Distinct() : ExpectedFiles;
		}

		/// <summary>
		/// Directories containing *.gen.cpp files for this module.  If this is null then this module doesn't have any generated code.
		/// </summary>
		public List<GeneratedCppDirectory>? GeneratedCppDirectories;

		/// <summary>
		/// List of invalid include directives. These are buffered up and output before we start compiling.
		/// </summary>
		public List<InvalidIncludeDirective>? InvalidIncludeDirectives;

		/// <summary>
		/// Source files with a matching .gen.cpp that they don't inline, and the warning level to report them at. Reported with the invalid include directives.
		/// </summary>
		public List<(FileItem SourceFile, string GeneratedName, WarningLevel Level)>? NonInlinedGenCppFiles;

		/// <summary>
		/// Set of source directories referenced during a build
		/// </summary>
		HashSet<DirectoryReference>? _sourceDirectories;

		/// <summary>
		/// Verse source code directory associated with this module
		/// </summary>
		readonly DirectoryItem? _associatedVerseDirectory;

		/// <summary>
		/// Create PerModuleInline source file. Defaults to PrimaryModule in a binary but could be another one if primary module does not depend on core
		/// </summary>
		public bool CreatePerModuleFile;

		/// <summary>
		/// The engine runtime modules whose Public and Internal directories are put on the include path of every
		/// module, whatever its dependencies say. Instrumentation needs them because the PerModuleInline file
		/// includes the instrumentation entry points into every module, and those headers include Core's.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <returns>The module names, in the order their directories are added</returns>
		internal static IReadOnlyList<string> GetModulesIncludedByEveryModule(ReadOnlyTargetRules target)
		{
			return target.WindowsPlatform.bEnableInstrumentation ? ["Instrumentation", "Core"] : [];
		}

		/// <summary>
		/// The Verse source code directory associated with this module if any
		/// </summary>
		public override DirectoryReference? VerseDirectory => _associatedVerseDirectory?.Location;

		/// <inheritdoc/>
		public override void GetBuildProducts(UEToolChain toolChain, Dictionary<FileReference, BuildProductType> buildProducts)
		{
			base.GetBuildProducts(toolChain, buildProducts);

			if (Rules.bPrecompile)
			{
				DirectoryItem? generatedCodeDirectoryItem = GeneratedCodeDirectory != null ? DirectoryItem.GetItemByDirectoryReference(GeneratedCodeDirectory) : null;
				if (generatedCodeDirectoryItem?.Exists == true)
				{
					Queue<DirectoryItem> dirQueue = new();
					dirQueue.Enqueue(generatedCodeDirectoryItem);
					while (dirQueue.TryDequeue(out DirectoryItem? dir))
					{
						foreach (FileItem generatedCodeFile in dir.EnumerateFiles())
						{
							// Exclude timestamp files, since they're always updated and cause collisions between builds
							bool isTimestamp = generatedCodeFile.Name.Equals("Timestamp", StringComparison.OrdinalIgnoreCase);
							// Exclude cache files as they're not build products, and also cause collisions between builds
							bool isCacheFile = generatedCodeFile.Name.Equals(UhtInputCache.CacheFilename, StringComparison.Ordinal);
							// C++ source files are also not build products.
							bool isCppFile = generatedCodeFile.HasExtension(".cpp");
							if (!isTimestamp && !isCacheFile && !isCppFile)
							{
								buildProducts.Add(generatedCodeFile.Location, BuildProductType.BuildResource);
							}
						}
						foreach (DirectoryItem subdir in dir.EnumerateDirectories())
						{
							dirQueue.Enqueue(subdir);
						}
					}
				}
				foreach (string filename in Rules.FilesToGenerate.Keys)
				{
					FileReference generatedItem = FileReference.Combine(IntermediateDirectory, "Gen", filename);
					if (generatedItem.HasExtension(".h"))
					{
						buildProducts.Add(generatedItem, BuildProductType.BuildResource);
					}
				}
				if (Rules.Target.LinkType == TargetLinkType.Monolithic)
				{
					buildProducts.Add(PrecompiledManifestLocation, BuildProductType.BuildResource);

					if (FileReference.Exists(PrecompiledManifestLocation)) // May be single file compile; skipped modulePrecompiledManifestLocation{
					{
						PrecompiledManifest moduleManifest = PrecompiledManifest.Read(PrecompiledManifestLocation);
						foreach (FileReference outputFile in moduleManifest.OutputFiles)
						{
							buildProducts.TryAdd(outputFile, BuildProductType.BuildResource);
						}
					}
				}
			}
		}

		protected override void GetReferencedDirectories(HashSet<DirectoryReference> directories)
		{
			base.GetReferencedDirectories(directories);

			if (!Rules.bUsePrecompiled)
			{
				if (_sourceDirectories == null)
				{
					throw new BuildException("GetReferencedDirectories() should not be called before building.");
				}
				directories.UnionWith(_sourceDirectories);
			}
		}

		public UEBuildModuleCPP(ModuleRules rules, DirectoryReference intermediateDirectory, DirectoryReference intermediateDirectoryNoArch, DirectoryReference? generatedCodeDirectory, ILogger logger)
			: base(rules, intermediateDirectory, intermediateDirectoryNoArch, logger)
		{
			GeneratedCodeDirectory = generatedCodeDirectory;

			if (generatedCodeDirectory != null)
			{
				GeneratedCodeDirectoryUHT = DirectoryReference.Combine(generatedCodeDirectory!, "UHT");
				GeneratedCodeDirectoryVNI = DirectoryReference.Combine(generatedCodeDirectory!, "VNI");
			}

			_moduleInterfaceDir = UEToolChain.GetModuleInterfaceDir(intermediateDirectory);

			// Check for a Verse directory next to the rules file
			DirectoryItem rulesDirectory = DirectoryItem.GetItemByDirectoryReference(rules.File.Directory);
			if (rulesDirectory.TryGetDirectory("Verse", out DirectoryItem? maybeVerseDirectory))
			{
				if (IsValidVerseDirectory(maybeVerseDirectory.Location))
				{
					_associatedVerseDirectory = maybeVerseDirectory;
					DependsOnVerse = true;
				}
			}

			// Check for a Proto directory next to the rules file
			if (Rules.bEnableProtoCodegen && rulesDirectory.TryGetDirectory("Proto", out DirectoryItem? maybeProtoDirectory))
			{
				if (IsValidProtoDirectory(maybeProtoDirectory.Location))
				{
					HasProto = true;
				}
			}

			if (rules.bAddDefaultIncludePaths)
			{
				AddDefaultIncludePaths();
			}
		}

		public override bool ValidateModule(ILogger logger)
		{
			bool anyErrors = false;

			{
				IEnumerable<string> invalidDependencies = Rules.DynamicallyLoadedModuleNames.Intersect(Rules.PublicDependencyModuleNames.Concat(Rules.PrivateDependencyModuleNames));
				if (invalidDependencies.Any())
				{
					logger.LogError("{Module} module should not be dependent on modules which are also dynamically loaded: {Invalid}", Name, String.Join(", ", invalidDependencies));
					anyErrors = true;
				}
			}

			foreach (string moduleName in Rules.PublicLinkDependencyModuleNames.Except(Rules.PublicDependencyModuleNames))
			{
				logger.LogError("{Module} module lists '{Name}' in PublicLinkDependencyModuleNames but not in PublicDependencyModuleNames", Name, moduleName);
				anyErrors = true;
			}

			if (Rules.bValidateCircularDependencies || Rules.bTreatAsEngineModule)
			{
				foreach (string circularlyReferencedModuleName in Rules.CircularlyReferencedDependentModules)
				{
					logger.LogWarning(
						"Found reference between '{Source}' and '{Target}'. Support for circular references is being phased out; please do not introduce new ones.",
						Name, circularlyReferencedModuleName);
				}
			}

			CppStandardVersion cppStandard = Rules.CppStandard ?? (Rules.bTreatAsEngineModule ? Rules.Target.CppStandardEngine : Rules.Target.CppStandard);
			if (cppStandard < CppStandardVersion.Minimum && !Rules.Target.bGenerateProjectFiles)
			{
				logger.LogError("{Module} CppStandard CppStandardVersion.{CppStandard} is no longer supported.", Name, cppStandard);
				anyErrors = true;
			}

			// Make sure that engine modules use shared PCHs or have an explicit private PCH
			if (Rules.PCHUsage == ModuleRules.PCHUsageMode.NoSharedPCHs && Rules.PrivatePCHHeaderFile == null)
			{
				if (Rules.Target.ProjectFile == null || !Rules.File.IsUnderDirectory(Rules.Target.ProjectFile.Directory))
				{
					logger.LogWarning("{Module} module has shared PCHs disabled, but does not have a private PCH set", Name);
				}
			}

			// If we can't use a shared PCH, check there's a private PCH set
			if (Rules.PCHUsage != ModuleRules.PCHUsageMode.NoPCHs && Rules.PCHUsage != ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs && Rules.PrivatePCHHeaderFile == null)
			{
				logger.LogWarning("{Module} module must specify an explicit precompiled header for PCHUsage {PCHUsage} (eg. PrivatePCHHeaderFile = \"Private/{Module}PrivatePCH.h\")", Name, Rules.PCHUsage, Name);
			}

			return base.ValidateModule(logger) || anyErrors;
		}

		/// <summary>
		/// Determines if a file is part of the given module
		/// </summary>
		/// <param name="location">Path to the file</param>
		/// <returns>True if the file is part of this module</returns>
		public override bool ContainsFile(FileReference location)
		{
			if (base.ContainsFile(location))
			{
				return true;
			}
			if (GeneratedCodeDirectory != null && location.IsUnderDirectory(GeneratedCodeDirectory))
			{
				return true;
			}
			return false;
		}

		/// <inheritdoc/>
		public override IEnumerable<DirectoryReference> GetModuleOwnedDirectories()
		{
			foreach (DirectoryReference directory in base.GetModuleOwnedDirectories())
			{
				yield return directory;
			}
			if (GeneratedCodeDirectory != null)
			{
				yield return GeneratedCodeDirectory;
			}
		}

		/// <summary>
		/// Add the default include paths for this module to its settings
		/// </summary>
		private void AddDefaultIncludePaths()
		{
			// Add the module's parent directory to the public include paths, so other modules may include headers from it explicitly.
			foreach (DirectoryItem moduleDir in ModuleDirectories)
			{
				// Add the parent directory to the legacy parent include paths.
				LegacyParentIncludePaths.Add(moduleDir.Location.ParentDirectory!);

				// Add the base directory to the legacy include paths.
				LegacyPublicIncludePaths.Add(moduleDir.Location);

				// Add the 'classes' directory, if it exists
				if (moduleDir.TryGetDirectory("Classes", out DirectoryItem? classesDirectory) && classesDirectory.ContainsFiles(SearchOption.AllDirectories))
				{
					PublicIncludePaths.Add(classesDirectory.Location);
				}

				// Add all the public directories
				if (moduleDir.TryGetDirectory("Public", out DirectoryItem? publicDirectory) && publicDirectory.ContainsFiles(SearchOption.AllDirectories))
				{
					PublicIncludePaths.Add(publicDirectory.Location);

					IReadOnlySet<string> excludeNames = UEBuildPlatform.GetBuildPlatform(Rules.Target.Platform).GetExcludedFolderNames();
					EnumerateLegacyIncludePaths(publicDirectory, excludeNames, LegacyPublicIncludePaths);
				}

				// Add the 'internal' directory, if it exists
				if (moduleDir.TryGetDirectory("Internal", out DirectoryItem? internalDirectory) && internalDirectory.ContainsFiles(SearchOption.AllDirectories))
				{
					InternalIncludePaths.Add(internalDirectory.Location);
				}

				// Add the base private directory for this module
				if (moduleDir.TryGetDirectory("Private", out DirectoryItem? privateDirectory) && privateDirectory.ContainsFiles(SearchOption.AllDirectories))
				{
					PrivateIncludePaths.Add(privateDirectory.Location);
				}
			}
		}

		/// <summary>
		/// Enumerates legacy include paths under a given base directory
		/// </summary>
		/// <param name="baseDirectory">The directory to start from. This directory is not added to the output list.</param>
		/// <param name="excludeNames">Set of folder names to exclude from the search.</param>
		/// <param name="legacyPublicIncludePaths">List populated with the discovered directories</param>
		static void EnumerateLegacyIncludePaths(DirectoryItem baseDirectory, IReadOnlySet<string> excludeNames, HashSet<DirectoryReference> legacyPublicIncludePaths)
		{
			foreach (DirectoryItem subDirectory in baseDirectory.EnumerateDirectories())
			{
				if (!excludeNames.Contains(subDirectory.Name))
				{
					legacyPublicIncludePaths.Add(subDirectory.Location);
					EnumerateLegacyIncludePaths(subDirectory, excludeNames, legacyPublicIncludePaths);
				}
			}
		}

		/// <summary>
		/// Path to the precompiled manifest location
		/// </summary>
		public virtual FileReference PrecompiledManifestLocation => UnrealArchitectureConfig.ForPlatform(Rules.Target.Platform).Mode <= UnrealArchitectureMode.OneTargetPerArchitecture
			? FileReference.Combine(IntermediateDirectory, $"{Name}.precompiled.json")
			: FileReference.Combine(IntermediateDirectoryNoArch, $"{Name}.precompiled.json");

		/// <summary>
		/// Sets up the environment for compiling any module that includes the public interface of this module.
		/// </summary>
		public override void AddModuleToCompileEnvironment(
			UEBuildModule? sourceModule,
			UEBuildBinary? sourceBinary,
			HashSet<DirectoryReference> includePaths,
			HashSet<DirectoryReference> systemIncludePaths,
			HashSet<DirectoryReference> moduleInterfacePaths,
			List<string> definitions,
			List<UEBuildFramework> additionalFrameworks,
			HashSet<FileItem> autoRTFMExternalMappingFiles,
			List<FileItem> additionalPrerequisites,
			bool legacyPublicIncludePaths,
			bool legacyParentIncludePaths
			)
		{
			// TODO: CACHE THESE THINGS... THIS IS CALLED A MILLION TIMES BECAUSE OF SHARED PCH
			// Change HashSets to DirectoryItem instead

			if (GeneratedCodeDirectory != null)
			{
				// This directory may not exist for this module (or ever exist, if it doesn't contain any generated headers), but we want the project files
				// to search it so we can pick up generated code definitions after UHT is run for the first time.
				bool forceAddIncludePath = ForceAddGeneratedCodeIncludePath || Rules.Target.bGenerateProjectFiles;

				if (HasUObjects || forceAddIncludePath)
				{
					includePaths.Add(GeneratedCodeDirectoryUHT!);
				}

				if (HasVerse || ForceAddGeneratedCodeIncludePath) // bHasVerse should be up-to-date already from ctor.. so does not need to always be added when generating project files
				{
					includePaths.Add(GeneratedCodeDirectoryVNI!);
				}

				foreach ((string subdirectory, Action<ILogger, DirectoryReference> _) in Rules.GenerateHeaderFuncs)
				{
					includePaths.Add(DirectoryReference.Combine(GeneratedCodeDirectory, subdirectory));
				}
			}

			moduleInterfacePaths.Add(_moduleInterfaceDir);

			base.AddModuleToCompileEnvironment(sourceModule, sourceBinary, includePaths, systemIncludePaths, moduleInterfacePaths, definitions, additionalFrameworks, autoRTFMExternalMappingFiles, additionalPrerequisites, legacyPublicIncludePaths, legacyParentIncludePaths);
		}

		// UEBuildModule interface.
		[SuppressMessage("Maintainability", "CA1505:Avoid unmaintainable code", Justification = "@TODO Refactor into smaller methods")]
		public override List<FileItem> Compile(ReadOnlyTargetRules target, UEToolChain toolChain, CppCompileEnvironment binaryCompileEnvironment, ISourceFileWorkingSet workingSet, IActionGraphBuilder graph, ILogger logger)
		{
			//UEBuildPlatform BuildPlatform = UEBuildPlatform.GetBuildPlatform(BinaryCompileEnvironment.Platform);

			List<FileItem> linkInputFiles = base.Compile(target, toolChain, binaryCompileEnvironment, workingSet, graph, logger);

			CppCompileEnvironment moduleCompileEnvironment = CreateModuleCompileEnvironment(target, binaryCompileEnvironment, logger);

			// If the module is precompiled, read the object files from the manifest
			if (Rules.bUsePrecompiled && target.LinkType == TargetLinkType.Monolithic)
			{
				if (!FileReference.Exists(PrecompiledManifestLocation))
				{
					logger.LogError("Missing precompiled manifest for '{Name}', '{Manifest}. This module can not be referenced in a monolithic precompiled build, remove this reference or migrate to a fully compiled source build.", Name, PrecompiledManifestLocation);
					logger.LogInformation("This module was most likely not flagged during a release for being included in a precompiled build - set 'PrecompileForTargets = PrecompileTargetsType.Any;' in {Name}.Build.cs to override.", Name);
					if (Rules._plugin != null)
					{
						logger.LogInformation("As it is part of the plugin '{PluginName}', also check if its 'Type' is correct.", Rules._plugin.Name);
					}
					if (ReferenceStackParentModules != null)
					{
						logger.LogInformation("Dependent modules '{OtherModules}'", String.Join(' ', ReferenceStackParentModules.OrderBy(x => x.Name).Select(x => x.Name)));
					}
					throw new BuildLogEventException("Missing precompiled manifest for '{Name}', '{Manifest}", Name, PrecompiledManifestLocation);
				}

				PrecompiledManifest manifest = PrecompiledManifest.Read(PrecompiledManifestLocation);

				if (target.Platform.IsInGroup(UnrealPlatformGroup.Microsoft) && manifest.Compiler != null)
				{
					WindowsPlatform.ValidateToolchainVersion(manifest.Compiler.Value, manifest.CompilerVersion, target.WindowsPlatform.Compiler, target.WindowsPlatform.Environment?.CompilerVersion, $"the precompiled manifest of module {Name}", engineCompilerFromReceipt: false);
				}

				// Validate the precompiled objects were not built with a newer MSVC toolchain than the one currently selected.
				// A newer compiler can introduce intrinsics (e.g. __std_search_1) that don't exist in older runtimes, causing LNK2019.
				if (target.Platform.IsInGroup(UnrealPlatformGroup.Microsoft) && target.WindowsPlatform.Compiler.IsMSVC()
					&& manifest.ToolChainVersion != null && manifest.ToolChainVersion.Components.Count >= 2
					&& target.WindowsPlatform.Environment != null && target.WindowsPlatform.Environment.ToolChainVersion.Components.Count >= 2)
				{
					VersionNumber manifestFamily = new(manifest.ToolChainVersion.GetComponent(0), manifest.ToolChainVersion.GetComponent(1));
					VersionNumber currentFamily  = new(target.WindowsPlatform.Environment.ToolChainVersion.GetComponent(0), target.WindowsPlatform.Environment.ToolChainVersion.GetComponent(1));

					if (manifestFamily > currentFamily)
					{
						throw new BuildLogEventException(
							"Module '{Name}' was precompiled with MSVC toolchain {ManifestVersion} but the currently selected toolchain is {CurrentVersion}. " +
							"The precompiled objects may reference intrinsics that do not exist in older runtimes, which will cause linker errors. " +
							"Please use a newer toolchain, or recompile the engine from source.",
							Name, manifest.ToolChainVersion, target.WindowsPlatform.Environment.ToolChainVersion);
					}
				}

				foreach (FileReference outputFile in manifest.OutputFiles)
				{
					FileItem objectFile = FileItem.GetItemByFileReference(outputFile);
					if (!objectFile.Exists)
					{
						throw new BuildLogEventException("Missing object file {OutputFile} listed in {Manifest}", outputFile, PrecompiledManifestLocation);
					}
					linkInputFiles.Add(objectFile);
				}
				return linkInputFiles;
			}

			// Add all the module source directories to the makefile
			foreach (DirectoryItem moduleDirectory in ModuleDirectories)
			{
				graph.AddSourceDir(moduleDirectory);
			}

			// Find all the input files
			Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles = [];
			InputFileCollection inputFiles;

			if (Rules.Target.IsTestTarget)
			{
				inputFiles = FindInputFilesTests(target.Platform, directoryToSourceFiles, logger);
			}
			else
			{
				inputFiles = FindInputFiles(target.Platform, directoryToSourceFiles, logger, Rules.bForceIncludeTestsFolder);
			}

			{
				Dictionary<string, List<FileItem>> nameToPath = [];
				foreach (FileItem inputFile in inputFiles.AllCompiledFiles)
				{
					string name = inputFile.Name.ToUpperInvariant();
					if (!nameToPath.TryGetValue(name, out List<FileItem>? value))
					{
						value = [];
						nameToPath.Add(name, value);
					}

					value.Add(inputFile);
				}
				IEnumerable<KeyValuePair<string, List<FileItem>>> fileConflicts = nameToPath.Where(item => item.Value.Count > 1);
				if (fileConflicts.Any())
				{
					logger.LogInformation("Input filename conflicts:");
					foreach (KeyValuePair<string, List<FileItem>> item in fileConflicts)
					{
						item.Value.ForEach(x => logger.LogInformation("* {Path}", x));
					}
					throw new BuildException("Multiple input files found with duplicate filenames, this is is not allowed as intermediate output files for non-unity builds will conflict");
				}
			}

			foreach (KeyValuePair<DirectoryItem, FileItem[]> pair in directoryToSourceFiles)
			{
				graph.AddSourceFiles(pair.Key, pair.Value);
			}

			graph.AddHeaderFiles([.. inputFiles.AllHeaderFiles]);

			// We are building with IWYU and thismodule does not support it, early out
			if (target.bIWYU && Rules.IWYUSupport == IWYUSupport.None)
			{
				return [];
			}

			// Process all of the header file dependencies for this module
			CheckFirstIncludeMatchesEachCppFile(target, moduleCompileEnvironment, inputFiles.HeaderFiles, inputFiles.CPPFiles);

			// Should we force a precompiled header to be generated for this module?  Usually, we only bother with a
			// precompiled header if there are at least several source files in the module (after combining them for unity
			// builds.)  But for game modules, it can be convenient to always have a precompiled header to single-file
			// changes to code is really quick to compile.
			int minFilesUsingPrecompiledHeader = target.MinFilesUsingPrecompiledHeader;
			if (Rules.MinFilesUsingPrecompiledHeaderOverride != 0)
			{
				minFilesUsingPrecompiledHeader = Rules.MinFilesUsingPrecompiledHeaderOverride;
			}
			else if (!Rules.bTreatAsEngineModule && target.bForcePrecompiledHeaderForGameModules)
			{
				// This is a game module with only a small number of source files, so go ahead and force a precompiled header
				// to be generated to make incremental changes to source files as fast as possible for small projects.
				minFilesUsingPrecompiledHeader = 1;
			}

			// Set up the environment with which to compile the CPP files
			CppCompileEnvironment cppCompileEnvironment = new(moduleCompileEnvironment);

			// Compile any module interfaces
			if (inputFiles.IXXFiles.Count > 0 && target.bEnableCppModules)
			{
				CppCompileEnvironment ixxCompileEnvironment = new(moduleCompileEnvironment);

				// Write all the definitions to a separate file for the ixx compile
				CreateHeaderForDefinitions(ixxCompileEnvironment, IntermediateDirectory, "ixx", graph);

				CPPOutput moduleOutput = toolChain.CompileAllCPPFiles(ixxCompileEnvironment, inputFiles.IXXFiles, IntermediateDirectory, Name, graph);

				linkInputFiles.AddRange(moduleOutput.ObjectFiles);
				cppCompileEnvironment.AdditionalPrerequisites.AddRange(moduleOutput.CompiledModuleInterfaces);
			}

			// Configure the precompiled headers for this module
			cppCompileEnvironment = SetupPrecompiledHeaders(target, toolChain, cppCompileEnvironment, linkInputFiles, graph);
			if (cppCompileEnvironment.PerArchPrecompiledHeaderFiles != null)
			{
				foreach (UnrealArch arch in cppCompileEnvironment.PerArchPrecompiledHeaderFiles.Keys)
				{
					logger.LogDebug("Module '{ModuleName}' uses PCH '{PCHIncludeFilename}' for Architecture '{Arch}'", Name, arch, cppCompileEnvironment.PerArchPrecompiledHeaderFiles[arch]);
				}
			}
			else if (cppCompileEnvironment.PrecompiledHeaderFile != null)
			{
				logger.LogDebug("Module '{ModuleName}' uses PCH '{PCHIncludeFilename}'", Name, cppCompileEnvironment.PrecompiledHeaderFile);
			}

			// Generate ISPC headers before normal c++ actions but after pch since we don't want pch actions to wait for ispc (ispc headers are not allowed in pch)
			if (inputFiles.ISPCFiles.Count > 0)
			{
				IEnumerable<FileItem> ispcHeaders = toolChain.GenerateAllISPCHeaders(cppCompileEnvironment, inputFiles.ISPCFiles, IntermediateDirectory, graph).GeneratedHeaderFiles;
				cppCompileEnvironment.AdditionalPrerequisites.AddRange(ispcHeaders);
				moduleCompileEnvironment.AdditionalPrerequisites.AddRange(ispcHeaders);
				cppCompileEnvironment.UserIncludePaths.Add(IntermediateDirectory);
				moduleCompileEnvironment.UserIncludePaths.Add(IntermediateDirectory);
			}

			if (HasProto)
			{
				DirectoryReference protoDirectory = DirectoryReference.Combine(Rules.File.Directory, "Proto");
				// A module opts into UE-native protobuf codegen (protoc-gen-ue / ProtoCore) by depending on ProtoCore.
				bool useUeProtoPlugin =
					(Rules.PrivateDependencyModuleNames?.Contains("ProtoCore") ?? false) ||
					(Rules.PublicDependencyModuleNames?.Contains("ProtoCore") ?? false);
				// A UE-native module additionally emits gRPC service stubs (protoc-gen-ue "grpc" mode) by depending on GrpcCore.
				bool useUeGrpcStubs = useUeProtoPlugin && (
					(Rules.PrivateDependencyModuleNames?.Contains("GrpcCore") ?? false) ||
					(Rules.PublicDependencyModuleNames?.Contains("GrpcCore") ?? false));
				ProtocOutput outputFiles = ProtoExecution.CompileProtoFiles(inputFiles.ProtoFiles, protoDirectory, IntermediateDirectory, graph, useUeProtoPlugin, useUeGrpcStubs);
				cppCompileEnvironment.AdditionalPrerequisites.AddRange(outputFiles.HeaderFiles);
				moduleCompileEnvironment.AdditionalPrerequisites.AddRange(outputFiles.HeaderFiles);
				cppCompileEnvironment.UserIncludePaths.Add(IntermediateDirectory);
				moduleCompileEnvironment.UserIncludePaths.Add(IntermediateDirectory);

				CppCompileEnvironment protoCompileEnvironment = new(cppCompileEnvironment);
				protoCompileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.None;
				protoCompileEnvironment.UseUnity = false;
				protoCompileEnvironment.WarningsAsErrors = false;
				// Disable dynamic analysis on generated proto code as it causes issues when the proto/grpc libs are not
				// compiled the same way. This can cause false positive in some situations, for example with address
				// sanitize enabled (see: https://github.com/protocolbuffers/protobuf/issues/13115).
				protoCompileEnvironment.DisableDynamicAnalysis = true;
				// Disable warnings that are common in generated proto cpp
				protoCompileEnvironment.CppCompileWarnings.DeprecationWarningLevel = WarningLevel.Off;
				protoCompileEnvironment.CppCompileWarnings.ShortenSizeTToIntWarningLevel = WarningLevel.Off;
				protoCompileEnvironment.CppCompileWarnings.UnusedParameterWarningLevel = WarningLevel.Off;
				protoCompileEnvironment.CppCompileWarnings.DeprecationWarningLevel = WarningLevel.Off;

				// Generated proto code never uses the PCH, so when the module has no PCH the module definitions are still in
				// protoCompileEnvironment.Definitions. Move them into a force-included header like every other compile path;
				// on the command line, function-like macros (C5102 on MSVC) and quoted values (lost quotes on clang) break.
				// No-op when SetupPrecompiledHeaders already moved them into a force-included definitions header.
				CreateHeaderForDefinitions(protoCompileEnvironment, IntermediateDirectory, "proto", graph);

				CPPOutput output = toolChain.CompileAllCPPFiles(protoCompileEnvironment, outputFiles.CppFiles, IntermediateDirectory, Name, graph);

				linkInputFiles.AddRange(output.ObjectFiles);
			}

			// Write all the definitions to a separate file
			CreateHeaderForDefinitions(cppCompileEnvironment, IntermediateDirectory, null, graph);

			// Create shared rsp for the normal cpp files
			FileReference sharedResponseFile = FileReference.Combine(IntermediateDirectory, $"{Rules.ShortName ?? Name}.Shared{UEToolChain.ResponseExt}");
			cppCompileEnvironment = toolChain.CreateSharedResponseFile(cppCompileEnvironment, sharedResponseFile, graph);

			// Mapping of source file to unity file. We output this to intermediate directories for other tools (eg. live coding) to use.
			Dictionary<FileItem, FileItem> sourceFileToUnityFile = [];

			List<FileItem> cppFiles = [.. inputFiles.CPPFiles];
			List<FileItem> generatedFileItems = [];
			CppCompileEnvironment generatedCPPCompileEnvironment = cppCompileEnvironment;
			bool mergeUnityFiles = !(target.DisableMergingModuleAndGeneratedFilesInUnityFiles?.Contains(Name) ?? false) && Rules.bMergeUnityFiles;

			// Compile all the generated CPP files
			if (GeneratedCppDirectories != null && !cppCompileEnvironment.HackHeaderGenerator)
			{
				Dictionary<string, FileItem> generatedFiles = [];
				foreach (GeneratedCppDirectory generatedDir in GeneratedCppDirectories)
				{
					string prefix = generatedDir.Directory.Name + '/'; // "UHT/" or "VNI/"

					// Without UHT plugins, code generation can still be running here, and the directory can hold outputs that it has yet to delete
					foreach (FileItem file in generatedDir.GetFiles(generatedCPPCompileEnvironment.HasUndeclaredGeneratedCPPFiles))
					{
						string fileName = file.Name;
						if (fileName.EndsWith(".gen.cpp", System.StringComparison.Ordinal))
						{
							string key = String.Concat(prefix, fileName.AsSpan(0, fileName.Length - ".gen.cpp".Length));
							generatedFiles.Add(key, file);
						}
						else if (generatedCPPCompileEnvironment.FileMatchesExtraGeneratedCPPTypes(fileName))
						{
							generatedFiles.Add(fileName, file);
						}
					}
				}

				if (generatedFiles.Count > 0)
				{
					// Remove any generated files from the compile list if they are inlined
					foreach (FileItem cppFileItem in cppFiles)
					{
						IList<string> listOfInlinedGenCpps = moduleCompileEnvironment.MetadataCache.GetListOfInlinedGeneratedCppFiles(cppFileItem);
						foreach (string listOfInlinedGenCppsItem in listOfInlinedGenCpps)
						{
							string prefix = "UHT/";
							string key = prefix + listOfInlinedGenCppsItem;
							if (generatedFiles.Remove(key, out FileItem? foundGenCppFile))
							{
								if (!cppCompileEnvironment.FileInlineSourceMap.TryGetValue(cppFileItem, out HashSet<FileItem>? value))
								{
									value = [];
									cppCompileEnvironment.FileInlineSourceMap[cppFileItem] = value;
								}

								value.Add(foundGenCppFile);
							}
							else
							{
								logger.LogError("'{CPPFileItem}' is looking for a generated cpp with named '{HeaderFile}.gen.cpp' (Found {FoundCount}) time)", cppFileItem.AbsolutePath, listOfInlinedGenCppsItem, listOfInlinedGenCpps.Count);
							}
						}
					}
					moduleCompileEnvironment.FileInlineSourceMap = cppCompileEnvironment.FileInlineSourceMap;

					WarningLevel nonInlinedGenCppWarningLevel = CppCompileWarnings.GetRulesValidationLevel(Rules.CppCompileWarningSettings.NonInlinedGenCppWarningLevel, target, Rules);
					NonInlinedGenCppFiles = null;
					if (nonInlinedGenCppWarningLevel >= WarningLevel.Warning)
					{
						Dictionary<string, FileItem> cppFilesLookup = [];
						foreach (FileItem cppFile in cppFiles)
						{
							cppFilesLookup.Add(cppFile.Name, cppFile);
						}

						foreach (string name in generatedFiles.Keys)
						{
							if (!name.StartsWith("UHT/", StringComparison.Ordinal))
							{
								continue;
							}

							string nameWithoutPrefix = name.Substring(4);
							string nameWithoutPrefixWithSuffix = $"{nameWithoutPrefix}.cpp";
							if (cppFilesLookup.TryGetValue(nameWithoutPrefixWithSuffix, out FileItem? item))
							{
								NonInlinedGenCppFiles ??= [];
								NonInlinedGenCppFiles.Add((item, nameWithoutPrefix, nonInlinedGenCppWarningLevel));
							}
						}
					}

					// Create a compile environment for the generated files. We can disable creating debug info here to improve link times.
					if (generatedCPPCompileEnvironment.CreateDebugInfo && target.bDisableDebugInfoForGeneratedCode)
					{
						generatedCPPCompileEnvironment = new CppCompileEnvironment(generatedCPPCompileEnvironment);
						generatedCPPCompileEnvironment.CreateDebugInfo = false;
						mergeUnityFiles = false;
					}

					if (target.StaticAnalyzer != StaticAnalyzer.None && !target.bStaticAnalyzerIncludeGenerated)
					{
						generatedCPPCompileEnvironment = new CppCompileEnvironment(generatedCPPCompileEnvironment);
						generatedCPPCompileEnvironment.DisableStaticAnalysis = true;
						mergeUnityFiles = false;
					}

					// Always force include the PCH, even if PCHs are disabled, for generated code. Legacy code can rely on PCHs being included to compile correctly, and this used to be done by UHT manually including it.
					if (target.bForceIncludePCHHeadersForGenCppFilesWhenPCHIsDisabled && generatedCPPCompileEnvironment.HasPrecompiledHeader == false && Rules.PrivatePCHHeaderFile != null && Rules.PCHUsage != ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs)
					{
						FileItem privatePchFileItem = FileItem.GetItemByFileReference(FileReference.Combine(ModuleDirectory, Rules.PrivatePCHHeaderFile));
						if (!privatePchFileItem.Exists)
						{
							throw new BuildException("Unable to find private PCH file '{0}', referenced by '{1}'", privatePchFileItem.Location, RulesFile);
						}

						generatedCPPCompileEnvironment = new CppCompileEnvironment(generatedCPPCompileEnvironment);
						generatedCPPCompileEnvironment.ForceIncludeFiles.Add(privatePchFileItem);
						mergeUnityFiles = false;
					}

					// Compile all the generated files
					foreach (FileItem generatedCppFileItem in generatedFiles.Values)
					{
						generatedFileItems.Add(generatedCppFileItem);
					}
				}
			}

			if (generatedCPPCompileEnvironment == cppCompileEnvironment)
			{
				generatedCPPCompileEnvironment = new(cppCompileEnvironment);
			}

			foreach (string includedModuleName in GetModulesIncludedByEveryModule(target))
			{
				cppCompileEnvironment.UserIncludePaths.Add(DirectoryReference.Combine(Unreal.EngineSourceDirectory, "Runtime", includedModuleName, "Public"));
				cppCompileEnvironment.UserIncludePaths.Add(DirectoryReference.Combine(Unreal.EngineSourceDirectory, "Runtime", includedModuleName, "Internal"));
			}

			// The operator new/delete overrides need to exist in all modules.
			// We put these overrides in a separate file in order to be able to ensure only one file is added per binary for the primary module
			if (target.LinkType == TargetLinkType.Modular && CreatePerModuleFile && !target.IsTestTarget)
			{
				FileReference newDeleteOverrides = FileReference.Combine(IntermediateDirectory, "PerModuleInline.gen.cpp");
				List<string> content =
				[
					"// Generated by UnrealBuildTool (UEBuildModuleCPP.cs)",
					"#if !defined(PER_MODULE_INLINE_FILE) && defined(CORE_API)",
					"#define PER_MODULE_INLINE_FILE \"HAL/PerModuleInline.inl\"",
					"#endif",
					"#if defined(PER_MODULE_INLINE_FILE) && !defined(SUPPRESS_PER_MODULE_INLINE_FILE)",
					"#include PER_MODULE_INLINE_FILE",
					"#endif",
				];

				if (target.WindowsPlatform.bEnableInstrumentation)
				{
					// Give the ability for Core to hotpatch itself for the per module functions to save another set of JMPs.
					if (Binary.Modules.Any(x => x.Name == "Core"))
					{
						content.Add("#define USE_INSTRUMENTATION_PERMODULE_HOTPATCH 1");
					}
					content.Add("#include \"Instrumentation/PerModuleInline.inl\"");
				}

				FileItem perModuleFile = graph.CreateIntermediateTextFile(newDeleteOverrides, content, false);
				cppFiles.Add(perModuleFile);
			}

			// Generate files provided through module rules.
			List<FileItem> rulesGeneratedCppFiles = [];
			foreach (KeyValuePair<string, IEnumerable<string>> kv in Rules.FilesToGenerate)
			{
				FileReference generatedFileRef = FileReference.Combine(IntermediateDirectory, "Gen", kv.Key);
				FileItem generatedFile = graph.CreateIntermediateTextFile(generatedFileRef, kv.Value, false);
				if (generatedFileRef.HasExtension(".cpp"))
				{
					rulesGeneratedCppFiles.Add(generatedFile);
				}
			}

			if (WriteSourceHash)
			{
				SourceHashFiles = FindSourceHashFiles(target.Platform, graph, logger);
			}

			List<FileItem> headerFiles = inputFiles.HeaderFiles;
			List<FileItem> testHeaderFiles = [];
			List<FileItem> testCPPFiles = [];
			List<FileItem> testGeneratedFileItems = [];

			// Optionally separate any Tests .cpp/h source into separate unity files
			if (Rules.bSeparateUnityFilesForTestsFolder && !target.IsTestTarget && Rules.bForceIncludeTestsFolder)
			{
				DirectoryReference[] testsDirectories = [.. ModuleDirectories.Select(x => DirectoryReference.Combine(x.Location, "Tests"))];

				testCPPFiles = [.. cppFiles.Where(x => IsInTestsDirectory(x, testsDirectories))];
				cppFiles.RemoveAll(x => IsInTestsDirectory(x, testsDirectories));

				testHeaderFiles = [.. inputFiles.HeaderFiles.Where(x => IsInTestsDirectory(x, testsDirectories))];
				if (testHeaderFiles.Count > 0)
				{
					headerFiles = [.. inputFiles.HeaderFiles.Where(x => !IsInTestsDirectory(x, testsDirectories))];

					HashSet<string> testHeaderNames = new(testHeaderFiles.Select(x => x.Location.GetFileNameWithoutExtension()), StringComparer.OrdinalIgnoreCase);
					testHeaderNames.ExceptWith(headerFiles.Select(x => x.Location.GetFileNameWithoutExtension()));

					testGeneratedFileItems = [.. generatedFileItems.Where(x => IsGeneratedFromTestHeader(x, testHeaderNames))];
					generatedFileItems.RemoveAll(x => IsGeneratedFromTestHeader(x, testHeaderNames));
				}
			}

			// Engine modules will always use unity build mode unless MinSourceFilesForUnityBuildOverride is specified in
			// the module rules file.  By default, game modules only use unity of they have enough source files for that
			// to be worthwhile.  If you have a lot of small game modules, consider specifying MinSourceFilesForUnityBuildOverride=0
			// in the modules that you don't typically iterate on source files in very frequently.
			int minSourceFilesForUnityBuild = 0;
			if (Rules.MinSourceFilesForUnityBuildOverride != 0)
			{
				minSourceFilesForUnityBuild = Rules.MinSourceFilesForUnityBuildOverride;
			}
			else if (target.ProjectFile != null && RulesFile.IsUnderDirectory(DirectoryReference.Combine(target.ProjectFile.Directory, "Source")))
			{
				// Game modules with only a small number of source files are usually better off having faster iteration times
				// on single source file changes, so we forcibly disable unity build for those modules
				minSourceFilesForUnityBuild = target.MinGameModuleSourceFilesForUnityBuild;
			}

			// Set up the NumIncludedBytesPerUnityCPP for this particular module
			int numIncludedBytesPerUnityCPP = Rules.GetNumIncludedBytesPerUnityCPP();

			// Should we use unity build mode for this module?
			bool moduleUsesUnityBuild = false;
			if (target.bUseUnityBuild || target.bForceUnityBuild)
			{
				int fileCount = cppFiles.Count + testCPPFiles.Count;

				// if we are merging the generated cpp files then that needs to be part of the count
				if (mergeUnityFiles)
				{
					fileCount += generatedFileItems.Count + testGeneratedFileItems.Count;
				}

				if (target.bForceUnityBuild)
				{
					logger.LogTrace("Module '{ModuleName}' using unity build mode (bForceUnityBuild enabled for this module)", Name);
					moduleUsesUnityBuild = true;
				}
				else if (!Rules.bUseUnity)
				{
					logger.LogTrace("Module '{ModuleName}' not using unity build mode (bUseUnity disabled for this module)", Name);
					moduleUsesUnityBuild = false;
				}
				else if (fileCount < minSourceFilesForUnityBuild)
				{
					logger.LogTrace("Module '{ModuleName}' not using unity build mode (module with fewer than {NumFiles} source files)", Name, minSourceFilesForUnityBuild);
					moduleUsesUnityBuild = false;
				}
				else
				{
					logger.LogTrace("Module '{ModuleName}' using unity build mode", Name);
					moduleUsesUnityBuild = true;
				}
				moduleUsesUnityBuild = moduleUsesUnityBuild && Rules.UnityFileTypes.HasFlag(ModuleRules.UnityFileType.Cpp);
			}
			else
			{
				logger.LogTrace("Module '{ModuleName}' not using unity build mode", Name);
			}

			cppCompileEnvironment.UseUnity = moduleUsesUnityBuild;
			generatedCPPCompileEnvironment.UseUnity = cppCompileEnvironment.UseUnity;

			// Create and register a special action that can be used to compile single files (even when unity is enabled) for generated files
			if (generatedFileItems.Count > 0 || testGeneratedFileItems.Count > 0)
			{
				CppCompileEnvironment singleGeneratedCPPCompileEnvironment = new(generatedCPPCompileEnvironment);
				singleGeneratedCPPCompileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.None;
				singleGeneratedCPPCompileEnvironment.UseUnity = false;
				foreach (DirectoryReference directory in generatedFileItems.Concat(testGeneratedFileItems).Select(x => x.Location.Directory).Distinct())
				{
					toolChain.CreateSpecificFileAction(singleGeneratedCPPCompileEnvironment, directory, IntermediateDirectory, graph);
				}
			}

			// Create and register a special action that can be used to compile single files (even when unity is enabled) for normal files
			if (ModuleDirectories.Length != 0)
			{
				CppCompileEnvironment singleCompileEnvironment = new(cppCompileEnvironment);
				singleCompileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.None;
				singleCompileEnvironment.UseUnity = false;
				foreach (DirectoryItem directory in ModuleDirectories)
				{
					toolChain.CreateSpecificFileAction(singleCompileEnvironment, directory.Location, IntermediateDirectory, graph);
				}
			}

			// Compile Generated CPP Files, always use unity for .gen.cpp even if disabled for the current module
			if (moduleUsesUnityBuild && mergeUnityFiles)
			{
				cppFiles.AddRange(generatedFileItems);
				testCPPFiles.AddRange(testGeneratedFileItems);
			}
			else if (Rules.Target.bAlwaysUseUnityForGeneratedFiles && !Rules.Target.bEnableCppModules)
			{
				generatedCPPCompileEnvironment.UseUnity = true;
				Unity.GenerateUnitySource(target, generatedFileItems, [], generatedCPPCompileEnvironment, workingSet, $"{Rules.ShortName ?? Name}.gen", IntermediateDirectory, graph, sourceFileToUnityFile,
					out List<FileItem> normalGeneratedFiles, out List<FileItem> adaptiveGeneratedFiles, numIncludedBytesPerUnityCPP);
				if (testGeneratedFileItems.Count > 0)
				{
					Unity.GenerateUnitySource(target, testGeneratedFileItems, [], generatedCPPCompileEnvironment, workingSet, $"Tests.{Rules.ShortName ?? Name}.gen", IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalTestGeneratedFiles, out List<FileItem> adaptiveTestGeneratedFiles, numIncludedBytesPerUnityCPP);
					normalGeneratedFiles.AddRange(normalTestGeneratedFiles);
					adaptiveGeneratedFiles.AddRange(adaptiveTestGeneratedFiles);
				}
				moduleCompileEnvironment.FileInlineSourceMap = new(generatedCPPCompileEnvironment.FileInlineSourceMap);
				cppCompileEnvironment.FileInlineSourceMap = new(generatedCPPCompileEnvironment.FileInlineSourceMap);
				linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, generatedCPPCompileEnvironment, moduleCompileEnvironment, normalGeneratedFiles, adaptiveGeneratedFiles, graph).ObjectFiles);
			}
			else
			{
				List<FileItem> allGeneratedFileItems = testGeneratedFileItems.Count > 0 ? [.. generatedFileItems, .. testGeneratedFileItems] : generatedFileItems;
				Unity.GetAdaptiveFiles(target, allGeneratedFileItems, inputFiles.HeaderFiles, generatedCPPCompileEnvironment, workingSet, IntermediateDirectory, graph,
					out List<FileItem> normalGeneratedFiles, out List<FileItem> adaptiveGeneratedFiles);
				linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, generatedCPPCompileEnvironment, moduleCompileEnvironment, normalGeneratedFiles, adaptiveGeneratedFiles, graph).ObjectFiles);
			}

			// Compile Swift - which may generate a header that the cpp files need below
			if (inputFiles.SwiftFiles.Count > 0 && Rules.SwiftInteropHeader != null)
			{
				CppCompileEnvironment swiftCompileEnvironment = new(moduleCompileEnvironment);
				// currently nothing is using this header, but it could be helpful to have in swift
				CreateHeaderForDefinitions(swiftCompileEnvironment, IntermediateDirectory, "swift", graph);
				swiftCompileEnvironment.ForceIncludeFiles.Clear();
				swiftCompileEnvironment.ForceIncludeFiles.Add(FileItem.GetItemByPath(Rules.SwiftInteropHeader));

				// build the swift files and bridging headers to expose swift to cpp
				CPPOutput output = toolChain.CompileAllCPPFiles(swiftCompileEnvironment, inputFiles.SwiftFiles, IntermediateDirectory, Name, graph);

				// link the .o's
				linkInputFiles.AddRange(output.ObjectFiles);

				// and add the .h's as compile dependencies to make sure they are generated before we compile
				IReadOnlyList<FileItem> generatedHeaderFiles = output.GeneratedHeaderFiles;

				// every cpp file in the module will depend on this header, because any file could need it (this means heavy swift
				// changes will require rebuilding the whole module a lot)
				// modify both ModuleCompileEnvironment and CompileEnvironment because they are branched already, and are
				// both used when compiling files that may need the headers
				moduleCompileEnvironment.AdditionalPrerequisites.AddRange(generatedHeaderFiles);
				cppCompileEnvironment.AdditionalPrerequisites.AddRange(generatedHeaderFiles);
				if (generatedHeaderFiles.Count > 0)
				{
					// @todo: this could have different per-arch headers- should be rare but possible
					moduleCompileEnvironment.UserIncludePaths.Add(generatedHeaderFiles[0].Location.Directory);
					cppCompileEnvironment.UserIncludePaths.Add(generatedHeaderFiles[0].Location.Directory);
				}
			}

			// Compile CPP files
			if (cppFiles.Count > 0 || testCPPFiles.Count > 0)
			{
				if (moduleUsesUnityBuild)
				{
					Unity.GenerateUnitySource(target, cppFiles, headerFiles, cppCompileEnvironment, workingSet, Rules.ShortName ?? Name, IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					if (testCPPFiles.Count > 0 || testHeaderFiles.Count > 0)
					{
						Unity.GenerateUnitySource(target, testCPPFiles, testHeaderFiles, cppCompileEnvironment, workingSet, $"Tests.{(Rules.ShortName ?? Name)}", IntermediateDirectory, graph, sourceFileToUnityFile,
							out List<FileItem> normalTestFiles, out List<FileItem> adaptiveTestFiles, numIncludedBytesPerUnityCPP);
						normalFiles.AddRange(normalTestFiles);
						adaptiveFiles.AddRange(adaptiveTestFiles);
					}
					moduleCompileEnvironment.FileInlineSourceMap = new(cppCompileEnvironment.FileInlineSourceMap);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, cppCompileEnvironment, moduleCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					List<FileItem> allCPPFiles = testCPPFiles.Count > 0 ? [.. cppFiles, .. testCPPFiles] : cppFiles;
					Unity.GetAdaptiveFiles(target, allCPPFiles, inputFiles.HeaderFiles, cppCompileEnvironment, workingSet, IntermediateDirectory, graph,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles);
					if (!normalFiles.Where(file => !file.HasExtension(".gen.cpp") && !generatedCPPCompileEnvironment.FileMatchesExtraGeneratedCPPTypes(file.FullName)).Any())
					{
						normalFiles = allCPPFiles;
						adaptiveFiles.RemoveAll(new HashSet<FileItem>(normalFiles).Contains);
					}
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, cppCompileEnvironment, moduleCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
			}

			// Own unity group so content that varies between machines, such as installed platforms, does not change the module's other unity files
			if (rulesGeneratedCppFiles.Count > 0)
			{
				if (moduleUsesUnityBuild)
				{
					Unity.GenerateUnitySource(target, rulesGeneratedCppFiles, [], cppCompileEnvironment, workingSet, $"Gen.{(Rules.ShortName ?? Name)}", IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					moduleCompileEnvironment.FileInlineSourceMap = new(cppCompileEnvironment.FileInlineSourceMap);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, cppCompileEnvironment, moduleCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(cppCompileEnvironment, rulesGeneratedCppFiles, IntermediateDirectory, Name, graph).ObjectFiles);
				}
			}

			// Compile ISPC files directly
			if (inputFiles.ISPCFiles.Count > 0)
			{
				CppCompileEnvironment ispcCompileEnvironment = new(moduleCompileEnvironment);
				linkInputFiles.AddRange(toolChain.CompileAllISPCFiles(ispcCompileEnvironment, inputFiles.ISPCFiles, IntermediateDirectory, graph).ObjectFiles);
			}

#pragma warning disable SA1305 // The compile environments are named after the file types they compile, like cppCompileEnvironment
			// Compile C files. Do not use a PCH here, because a C++ PCH is not compatible with C source files.
			if (inputFiles.CFiles.Count > 0)
			{
				CppCompileEnvironment cCompileEnvironment = new(moduleCompileEnvironment);
				cCompileEnvironment.UseUnity = moduleUsesUnityBuild && Rules.UnityFileTypes.HasFlag(ModuleRules.UnityFileType.C);
				CreateHeaderForDefinitions(cCompileEnvironment, IntermediateDirectory, "c", graph);

				if (cCompileEnvironment.UseUnity)
				{
					Unity.GenerateUnitySource(target, inputFiles.CFiles, inputFiles.HeaderFiles, cCompileEnvironment, workingSet, Rules.ShortName ?? Name, IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, cCompileEnvironment, moduleCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(cCompileEnvironment, inputFiles.CFiles, IntermediateDirectory, Name, graph).ObjectFiles);
				}
			}

			// Compile CC files
			if (inputFiles.CCFiles.Count > 0)
			{
				CppCompileEnvironment ccCompileEnvironment = new(cppCompileEnvironment);
				ccCompileEnvironment.UseUnity = moduleUsesUnityBuild && Rules.UnityFileTypes.HasFlag(ModuleRules.UnityFileType.CC);
				CreateHeaderForDefinitions(ccCompileEnvironment, IntermediateDirectory, "cc", graph);

				if (ccCompileEnvironment.UseUnity)
				{
					Unity.GenerateUnitySource(target, inputFiles.CCFiles, inputFiles.HeaderFiles, ccCompileEnvironment, workingSet, Rules.ShortName ?? Name, IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, ccCompileEnvironment, cppCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(ccCompileEnvironment, inputFiles.CCFiles, IntermediateDirectory, Name, graph).ObjectFiles);
				}
			}

			// Compile CXX files
			if (inputFiles.CXXFiles.Count > 0)
			{
				CppCompileEnvironment cxxCompileEnvironment = new(cppCompileEnvironment);
				cxxCompileEnvironment.UseUnity = moduleUsesUnityBuild && Rules.UnityFileTypes.HasFlag(ModuleRules.UnityFileType.CXX);
				CreateHeaderForDefinitions(cxxCompileEnvironment, IntermediateDirectory, "cxx", graph);

				if (cxxCompileEnvironment.UseUnity)
				{
					Unity.GenerateUnitySource(target, inputFiles.CXXFiles, inputFiles.HeaderFiles, cxxCompileEnvironment, workingSet, Rules.ShortName ?? Name, IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, cxxCompileEnvironment, cppCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(cxxCompileEnvironment, inputFiles.CXXFiles, IntermediateDirectory, Name, graph).ObjectFiles);
				}
			}

			// Compile M files. Do not use a PCH here, because a C++ PCH is not compatible with Objective-C source files.
			if (inputFiles.MFiles.Count > 0)
			{
				CppCompileEnvironment mCompileEnvironment = new(moduleCompileEnvironment);
				mCompileEnvironment.UseUnity = moduleUsesUnityBuild && Rules.UnityFileTypes.HasFlag(ModuleRules.UnityFileType.M);
				CreateHeaderForDefinitions(mCompileEnvironment, IntermediateDirectory, "m", graph);

				if (mCompileEnvironment.UseUnity)
				{
					Unity.GenerateUnitySource(target, inputFiles.MFiles, inputFiles.HeaderFiles, mCompileEnvironment, workingSet, Rules.ShortName ?? Name, IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, mCompileEnvironment, moduleCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(mCompileEnvironment, inputFiles.MFiles, IntermediateDirectory, Name, graph).ObjectFiles);
				}
			}

			// Compile MM files
			if (inputFiles.MMFiles.Count > 0)
			{
				CppCompileEnvironment mmCompileEnvironment = new(cppCompileEnvironment);
				mmCompileEnvironment.UseUnity = moduleUsesUnityBuild && Rules.UnityFileTypes.HasFlag(ModuleRules.UnityFileType.MM);
				CreateHeaderForDefinitions(mmCompileEnvironment, IntermediateDirectory, "mm", graph);

				if (mmCompileEnvironment.UseUnity)
				{
					Unity.GenerateUnitySource(target, inputFiles.MMFiles, inputFiles.HeaderFiles, mmCompileEnvironment, workingSet, Rules.ShortName ?? Name, IntermediateDirectory, graph, sourceFileToUnityFile,
						out List<FileItem> normalFiles, out List<FileItem> adaptiveFiles, numIncludedBytesPerUnityCPP);
					linkInputFiles.AddRange(CompileFilesWithToolChain(target, toolChain, mmCompileEnvironment, cppCompileEnvironment, normalFiles, adaptiveFiles, graph).ObjectFiles);
				}
				else
				{
					linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(mmCompileEnvironment, inputFiles.MMFiles, IntermediateDirectory, Name, graph).ObjectFiles);
				}
			}
#pragma warning restore SA1305

			// RC files for all modules in a binary will be compiled in UEBuildBinary.cs using the BinaryCompileEnvironment
			ResourceFiles.UnionWith(inputFiles.RCFiles);

			// Write the compiled manifest
			if (Rules.bPrecompile && target.LinkType == TargetLinkType.Monolithic)
			{
				DirectoryReference.CreateDirectory(PrecompiledManifestLocation.Directory);

				PrecompiledManifest manifest = new();
				manifest.OutputFiles.AddRange(linkInputFiles.Select(x => x.Location));

				// Store the compiler and MSVC toolchain version to detect ABI mismatches
				if (target.Platform.IsInGroup(UnrealPlatformGroup.Microsoft))
				{
					manifest.Compiler = target.WindowsPlatform.Compiler;
					manifest.CompilerVersion = target.WindowsPlatform.Environment?.CompilerVersion;
					if (target.WindowsPlatform.Compiler.IsMSVC())
					{
						manifest.ToolChainVersion = target.WindowsPlatform.Environment?.ToolChainVersion;
					}
				}

				manifest.WriteIfModified(PrecompiledManifestLocation);
			}

			// Write a mapping of unity object file to standalone object file for live coding
			if (Rules.Target.bWithLiveCoding)
			{
				StringWriter stringWriter = new();
				using (JsonWriter writer = new(stringWriter))
				{
					writer.WriteObjectStart();
					writer.WriteObjectStart("RemapUnityFiles");
					foreach (IGrouping<FileItem, KeyValuePair<FileItem, FileItem>> unityGroup in sourceFileToUnityFile.GroupBy(x => x.Value))
					{
						writer.WriteArrayStart(unityGroup.Key.Location.GetFileName() + ".obj");
						foreach (FileItem sourceFile in unityGroup.Select(x => x.Key))
						{
							writer.WriteValue(sourceFile.Location.GetFileName() + ".obj");
						}
						writer.WriteArrayEnd();
					}
					writer.WriteObjectEnd();
					writer.WriteObjectEnd();
				}

				FileReference unityManifestFile = FileReference.Combine(IntermediateDirectory, "LiveCodingInfo.json");
				graph.CreateIntermediateTextFile(unityManifestFile, stringWriter.ToString());
			}

			// IWYU needs to build all headers separate from cpp files to produce proper recommendations for includes
			if (target.bIncludeHeaders)
			{
				if (target.bHeadersOnly)
				{
					linkInputFiles.Clear();
				}

				// Collect the headers that should be built
				List<FileItem> headerFileItems = GetCompilableHeaders(inputFiles, cppCompileEnvironment);
				if (headerFileItems.Count > 0)
				{
					CppCompileEnvironment headerCompileEnvironment = new(cppCompileEnvironment);
					headerCompileEnvironment.UseUnity = false;

					DirectoryReference headerIntermediateDirectory = DirectoryReference.Combine(IntermediateDirectory, "H");
					CreateHeaderForDefinitions(headerCompileEnvironment, headerIntermediateDirectory, "h", graph);

					// The gen.cpp files compiled on their own rather than inlined into a source file with UE_INLINE_GENERATED_CPP_BY_NAME,
					// by file name. UHT names the gen.cpp of header X.h X.gen.cpp, so only headers with a unique name in the module are mapped.
					Dictionary<string, FileItem> nonInlinedGeneratedCppFiles = new(StringComparer.OrdinalIgnoreCase);
					foreach (FileItem nonInlinedGeneratedCppFile in generatedFileItems.Concat(testGeneratedFileItems))
					{
						nonInlinedGeneratedCppFiles.TryAdd(nonInlinedGeneratedCppFile.Name, nonInlinedGeneratedCppFile);
					}
					Dictionary<string, int> headerNameCounts = headerFileItems.GroupBy(x => x.Name, StringComparer.OrdinalIgnoreCase).ToDictionary(x => x.Key, x => x.Count(), StringComparer.OrdinalIgnoreCase);
					headerCompileEnvironment.HeaderCppGeneratedCppMap = [];

					// Duplicate named headers are allowed, so adjust the IntermediateDirectory to compensate for this by using an index
					int directoryIndex = 0;
					foreach (DirectoryItem parentDir in headerFileItems.Select(x => x.Directory!).Distinct().OrderBy(x => x.FullName))
					{
						DirectoryReference headerSubIntermediateDirectory = DirectoryReference.Combine(headerIntermediateDirectory, (directoryIndex++).ToString());
						List<FileItem> headersToCompile = [];
						foreach (FileItem header in headerFileItems.Where(x => x.Directory == parentDir))
						{
							List<string> generatedHeaderCppContents = UEBuildModuleCPP.GenerateHeaderCpp(header.Name, UEToolChain.NormalizeDefaultCommandLinePath(header.Location, headerCompileEnvironment.RootPaths));
							FileItem generatedHeaderCpp = FileItem.GetItemByFileReference(FileReference.Combine(headerSubIntermediateDirectory, $"{header.Name}.cpp"));
							graph.CreateIntermediateTextFile(generatedHeaderCpp, generatedHeaderCppContents);
							headersToCompile.Add(generatedHeaderCpp);

							if (headerNameCounts[header.Name] == 1 && nonInlinedGeneratedCppFiles.TryGetValue($"{header.Location.GetFileNameWithoutExtension()}.gen.cpp", out FileItem? generatedCppFile))
							{
								headerCompileEnvironment.HeaderCppGeneratedCppMap[generatedHeaderCpp] = generatedCppFile;
							}
						}

						// Add the compile actions
						linkInputFiles.AddRange(toolChain.CompileAllCPPFiles(headerCompileEnvironment, headersToCompile, headerSubIntermediateDirectory, Name, graph).ObjectFiles);
					}
				}
			}

			return linkInputFiles;
		}

		List<FileItem> GetCompilableHeaders(InputFileCollection inputFiles, CppCompileEnvironment compileEnvironment)
		{
			if (Rules.IWYUSupport == IWYUSupport.None)
			{
				return [];
			}

			// Find FileItems for module's pch files
			FileItem? privatePchFileItem = null;
			if (Rules.PrivatePCHHeaderFile != null)
			{
				privatePchFileItem = FileItem.GetItemByFileReference(FileReference.Combine(ModuleDirectory, Rules.PrivatePCHHeaderFile));
			}

			FileItem? sharedPchFileItem = null;
			if (Rules.SharedPCHHeaderFile != null)
			{
				sharedPchFileItem = FileItem.GetItemByFileReference(FileReference.Combine(ModuleDirectory, Rules.SharedPCHHeaderFile));
			}

			// Collect the headers that should be built. Headers in excluded platform folders were already skipped by FindInputFiles.
			List<FileItem> headerFileItems = [];
			foreach (FileItem headerFileItem in inputFiles.HeaderFiles)
			{
				// We don't want to build pch files in iwyu, skip those.
				if (headerFileItem == privatePchFileItem || headerFileItem == sharedPchFileItem)
				{
					continue;
				}

				// If file is skipped by header units it means they can't be compiled by themselves and we must skip them too
				if (compileEnvironment.MetadataCache.GetHeaderUnitType(headerFileItem) != HeaderUnitType.Valid)
				{
					continue;
				}

				headerFileItems.Add(headerFileItem);
			}

			return headerFileItems;
		}

		static readonly ConcurrentDictionary<UInt128, Lazy<FrozenSet<string>>> s_sharedPchModuleDependenciesCache = [];

		// Bloom filters of the sub-directory and file names for an include directory, used to early-out of
		// include searches. Cached per directory: directory contents are immutable for the build, and the
		// same include paths recur across shared PCHs and targets, so this avoids rehashing every name.
		static readonly ConcurrentDictionary<DirectoryItem, (BloomFilter Dir, BloomFilter File)> s_includePathBloomFilterCache = [];

		/// <summary>
		/// Gets the list of module dependencies that this module declares and then tries to optimize the list to what is actually used by the header.
		/// </summary>
		/// <param name="compileEnvironment">Compile environment for this PCH</param>
		/// <param name="pchHeaderFile">PCH header file</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Returns an optimized list of modules this module's shared PCH uses</returns>
		private FrozenSet<string> GetSharedPCHModuleDependencies(CppCompileEnvironment compileEnvironment, FileItem pchHeaderFile, ILogger logger)
		{
			Dictionary<UEBuildModule, bool> moduleToIncludePathsOnlyFlag = [];
			FindModulesInPublicCompileEnvironment(moduleToIncludePathsOnlyFlag);

			// Modules can have different dependencies per target due to conditionals in the Build.cs.
			// As such, we have to key by the actual included public modules.
			Span<char> buffer = stackalloc char[8192];
			using StackStringBuilder sb = new(buffer);
			sb.Append(pchHeaderFile.FullName);
			sb.Append(compileEnvironment.Platform.ToString());
			foreach (string moduleName in moduleToIncludePathsOnlyFlag.Keys.Select(x => x.Name).OrderBy(x => x))
			{
				sb.Append(moduleName);
			}
			UInt128 key = XxHash128.HashToUInt128(MemoryMarshal.AsBytes(sb.AsSpan()));
			return s_sharedPchModuleDependenciesCache.GetOrAdd(key, (k) => new Lazy<FrozenSet<string>>(() =>
			{
				HashSet<UEBuildModule> modules = GetSharedPCHModuleDependenciesUncached(key, compileEnvironment, pchHeaderFile, logger, moduleToIncludePathsOnlyFlag);
				return modules.Select(x => x.Name).ToFrozenSet();
			})).Value;
		}

		private HashSet<UEBuildModule> GetSharedPCHModuleDependenciesUncached(UInt128 key, CppCompileEnvironment compileEnvironment, FileItem pchHeaderFile, ILogger logger, Dictionary<UEBuildModule, bool> moduleToIncludePathsOnlyFlag)
		{
			using ObjectPooled<HashSet<string>> rented = HashSetPool<string>.Rent();
			HashSet<string> visitedIncludes = rented.Value;

			HashSet<FileItem> foundIncludeFileItems = [];

			// Resolves an include relative to a directory to its FileItem (null if absent).
			static FileItem? SearchForFileItem(DirectoryItem dir, string transformedHeaderInclude)
			{
				FileReference fileRef = FileReference.Combine(dir.Location, transformedHeaderInclude);
				DirectoryItem dirItem = DirectoryItem.GetItemByDirectoryReference(fileRef.Directory);
				dirItem.TryGetFile(fileRef.GetFileName(), out FileItem? fileItem);
				return fileItem;
			}

			// Go through user directories and create bloom filter for files and dirs so we can early out quickly
			List<(DirectoryItem, BloomFilter, BloomFilter)> userIncludePaths = new(compileEnvironment.UserIncludePaths.Count);
			foreach (DirectoryReference userInclude in compileEnvironment.UserIncludePaths)
			{
				DirectoryItem dirItem = DirectoryItem.GetItemByDirectoryReference(userInclude);
				(BloomFilter dirFilter, BloomFilter fileFilter) = GetIncludePathBloomFilters(dirItem);
				userIncludePaths.Add((dirItem, dirFilter, fileFilter));
			}

			// First, traverse _all_ includes we can reach from the pch header file and store them in FoundIncludeFileItems
			// This can be cached per-platform since we ignore things like ifdef DEBUG, SHIPPING etc.
			Stack<(FileItem, List<string>)> stack = new();

			stack.Push((pchHeaderFile, compileEnvironment.MetadataCache.GetHeaderIncludes(pchHeaderFile)));

			while (stack.Count != 0)
			{
				(FileItem fileToSearch, List<string> headerIncludes) = stack.Pop();
				foreach (string headerInclude in headerIncludes)
				{
					// Skip .generated.h. They should always be in the same module as the header including them.. so no need to track them
					if (headerInclude.Contains(".generated.h", StringComparison.Ordinal))
					{
						continue;
					}

					string transformedHeaderInclude = headerInclude;
					if (transformedHeaderInclude.Contains("COMPILED_PLATFORM_HEADER(", StringComparison.Ordinal))
					{
						string platformName = UEBuildPlatform.GetBuildPlatform(compileEnvironment.Platform).GetPlatformName();
						transformedHeaderInclude = transformedHeaderInclude.Replace("COMPILED_PLATFORM_HEADER(", platformName + "/" + platformName, StringComparison.Ordinal).TrimEnd(')');
					}

					if (visitedIncludes.Add(transformedHeaderInclude))
					{
						// check to see if the file is a relative path first
						FileItem? includeFileItem = SearchForFileItem(fileToSearch.Directory, transformedHeaderInclude);

						// search through the include paths if the file isn't relative
						if (includeFileItem == null)
						{
							foreach ((DirectoryItem includePath, BloomFilter dirFilter, BloomFilter fileFilter) in userIncludePaths)
							{
								ReadOnlySpan<char> relativePath = transformedHeaderInclude.AsSpan();
								int firstSlash = relativePath.IndexOf('/');
								if (firstSlash != -1)
								{
									if (!dirFilter.MightContain(relativePath.Slice(0, firstSlash)))
									{
										continue;
									}
								}
								else
								{
									if (!fileFilter.MightContain(relativePath))
									{
										continue;
									}
								}

								includeFileItem = SearchForFileItem(includePath, transformedHeaderInclude);
								if (includeFileItem != null)
								{
									break;
								}
							}
						}

						if (includeFileItem != null)
						{
							foundIncludeFileItems.Add(includeFileItem);
							// Logger.LogDebug("{0} SharedPCH - '{1}' included '{2}'.", Name, FileToSearch.Location, IncludeFileItem.Location);
							stack.Push((includeFileItem, compileEnvironment.MetadataCache.GetHeaderIncludes(includeFileItem)));
						}
						else
						{
							if (!transformedHeaderInclude.Contains('.', StringComparison.Ordinal))
							{
#if LOG_PCH_PARSING
								logger.LogDebug("{0} SharedPCH - Skipping '{1}' found in '{2}' because it doesn't appear to be a module header.", Name, transformedHeaderInclude, fileToSearch.Location);
#endif
							}
							else if (transformedHeaderInclude.EndsWith(".generated.h", StringComparison.Ordinal))
							{
#if LOG_PCH_PARSING
								logger.LogDebug("{0} SharedPCH - Skipping '{1}' found in '{2}' because it appears to be a generated UHT header.", Name, transformedHeaderInclude, fileToSearch.Location);
#endif
							}
							else
							{
#if LOG_PCH_PARSING
								logger.LogDebug("{0} SharedPCH - Could not find include directory for '{1}' found in '{2}'.", Name, transformedHeaderInclude, fileToSearch.Location);
#endif
							}
						}
					}
				}
			}

			// Build a directory -> owning module map once so each include file can be attributed by walking up its parent directories
			Dictionary<DirectoryReference, UEBuildModule> directoryToModule = [];
			foreach (UEBuildModule module in moduleToIncludePathsOnlyFlag.Keys)
			{
				RegisterOwnedDirectories(directoryToModule, module);
			}
			RegisterOwnedDirectories(directoryToModule, this);

			bool foundAllModules = true;
			HashSet<UEBuildModule> optModules = [];
			foreach (FileItem includeFile in foundIncludeFileItems)
			{
				if (compileEnvironment.MetadataCache.UsesAPIDefine(includeFile) || compileEnvironment.MetadataCache.ContainsReflectionMarkup(includeFile))
				{
					UEBuildModule? foundModule = FindOwningModule(directoryToModule, includeFile.Location);
					if (foundModule != null)
					{
#if LOG_PCH_PARSING
						if (moduleToIncludePathsOnlyFlag.TryGetValue(foundModule, out bool bIncludePathsOnly) && bIncludePathsOnly)
						{
							logger.LogDebug("{0} SharedPCH - '{1}' is exporting types but '{2}' isn't declared as a public dependency.", Name, includeFile.Location, foundModule);
						}
#endif

						optModules.Add(foundModule);
					}
					else
					{
#if LOG_PCH_PARSING
						logger.LogDebug("{0} SharedPCH - '{1}' is exporting types but the module this file belongs to isn't declared as a public dependency or include.", Name, includeFile.Location);
#endif
						foundAllModules = false;
					}
				}
				else
				{
#if LOG_PCH_PARSING
					logger.LogDebug("{0} SharedPCH - '{1}' is not exporting types so we are ignoring the dependency", Name, includeFile.Location);
#endif
				}
			}

			if (!foundAllModules)
			{
#if LOG_PCH_PARSING
				logger.LogDebug("{0} SharedPCH - Is missing public dependencies. To be safe, this shared PCH will fall back to use all the module dependencies. Note that this could affect compile times.", Name);
#endif
				// Fall back to all reachable modules. Built lazily here since the optimized path above is the common case.
				return [.. moduleToIncludePathsOnlyFlag.Keys];
			}
			else
			{
				return optModules;
			}
		}

		/// <summary>
		/// Builds or retrieves the cached bloom filters (sub-directory names and file names) for an include directory.
		/// </summary>
		static (BloomFilter Dir, BloomFilter File) GetIncludePathBloomFilters(DirectoryItem dirItem)
		{
			return s_includePathBloomFilterCache.GetOrAdd(dirItem, static dir =>
			{
				BloomFilter dirFilter = new();
				BloomFilter fileFilter = new();
				foreach (DirectoryItem subDir in dir.EnumerateDirectories())
				{
					dirFilter.Add(subDir.Name);
				}
				foreach (FileItem file in dir.EnumerateFiles())
				{
					fileFilter.Add(file.Name);
				}
				return (dirFilter, fileFilter);
			});
		}

		static void RegisterOwnedDirectories(Dictionary<DirectoryReference, UEBuildModule> directoryToModule, UEBuildModule module)
		{
			foreach (DirectoryItem moduleDir in module.ModuleDirectories)
			{
				directoryToModule.TryAdd(moduleDir.Location, module);
			}
			if (module is UEBuildModuleCPP moduleCpp && moduleCpp.GeneratedCodeDirectory != null)
			{
				directoryToModule.TryAdd(moduleCpp.GeneratedCodeDirectory, module);
			}
		}

		static UEBuildModule? FindOwningModule(Dictionary<DirectoryReference, UEBuildModule> directoryToModule, FileReference location)
		{
			for (DirectoryReference? dir = location.Directory; dir != null; dir = dir.ParentDirectory)
			{
				if (directoryToModule.TryGetValue(dir, out UEBuildModule? module))
				{
					return module;
				}
			}
			return null;
		}

		/// <summary>
		/// Create a shared PCH template for this module, which allows constructing shared PCH instances in the future
		/// </summary>
		/// <param name="target">The target which owns this module</param>
		/// <param name="baseCompileEnvironment">Base compile environment for this target</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Template for shared PCHs</returns>
		public PrecompiledHeaderTemplate CreateSharedPCHTemplate(UEBuildTarget target, CppCompileEnvironment baseCompileEnvironment, ILogger logger)
		{
			CppCompileEnvironment compileEnvironment = CreateSharedPCHCompileEnvironment(target, baseCompileEnvironment);
			FileItem headerFile = FileItem.GetItemByFileReference(FileReference.Combine(ModuleDirectory, Rules.SharedPCHHeaderFile!));

			DirectoryReference precompiledHeaderDir;
			if (Rules.bUsePrecompiled)
			{
				precompiledHeaderDir = DirectoryReference.Combine(target.ProjectIntermediateDirectory, Name);
			}
			else
			{
				precompiledHeaderDir = IntermediateDirectory;
			}

			return new PrecompiledHeaderTemplate(this, compileEnvironment, headerFile, precompiledHeaderDir, GetSharedPCHModuleDependencies(compileEnvironment, headerFile, logger));
		}

		static HashSet<string> GetImmutableDefinitions(List<string> definitions)
		{
			HashSet<string> immutableDefinitions = [];
			foreach (string definition in definitions)
			{
				if (definition.Contains("UE_IS_ENGINE_MODULE", StringComparison.Ordinal) ||
					definition.Contains("UE_VALIDATE_FORMAT_STRINGS", StringComparison.Ordinal) ||
					definition.Contains("UE_VALIDATE_INTERNAL_API", StringComparison.Ordinal) ||
					definition.Contains("UE_VALIDATE_EXPERIMENTAL_API", StringComparison.Ordinal) ||
					definition.Contains("UE_DEPRECATED_FORGAME", StringComparison.Ordinal) ||
					definition.Contains("UE_DEPRECATED_FORENGINE", StringComparison.Ordinal) ||
					definition.Contains("UE_ENABLE_INCLUDE_ORDER_DEPRECATED_IN_", StringComparison.Ordinal))
				{
					continue;
				}
				immutableDefinitions.Add(definition);
			}
			return immutableDefinitions;
		}

		/// <summary>
		/// Creates a precompiled header action to generate a new pch file 
		/// </summary>
		/// <param name="toolChain">The toolchain to generate the PCH</param>
		/// <param name="headerFile"></param>
		/// <param name="moduleCompileEnvironment"></param>
		/// <param name="graph">List of actions to be executed. Additional actions will be added to this list.</param>
		/// <returns>The created PCH instance.</returns>
		private PrecompiledHeaderInstance CreatePrivatePCH(UEToolChain? toolChain, FileItem headerFile, CppCompileEnvironment moduleCompileEnvironment, IActionGraphBuilder graph)
		{
			// Create the wrapper file, which sets all the definitions needed to compile it
			FileItem definitionsFileItem = CreateHeaderForDefinitions(moduleCompileEnvironment, IntermediateDirectory, null, graph)!;
			FileReference wrapperLocation = FileReference.Combine(IntermediateDirectory, String.Format("PCH.{0}.h", Name));
			FileItem wrapperFile = CreatePCHWrapperFile(wrapperLocation, definitionsFileItem!, headerFile, graph);

			// Create a new C++ environment that is used to create the PCH.
			CppCompileEnvironment compileEnvironment = new(moduleCompileEnvironment);
			compileEnvironment.Definitions.Clear();
			compileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.Create;
			compileEnvironment.PrecompiledHeaderIncludeFilename = wrapperFile.Location;
			compileEnvironment.OptimizeCode = moduleCompileEnvironment.OptimizeCode;
			compileEnvironment.CodeCoverage = moduleCompileEnvironment.CodeCoverage;

			// Create the action to compile the PCH file.
			CPPOutput output;
			if (toolChain == null)
			{
				output = new CPPOutput();
			}
			else
			{
				output = toolChain.CompileAllCPPFiles(compileEnvironment, [wrapperFile], IntermediateDirectory, Name, graph);
			}

			return new PrecompiledHeaderInstance(wrapperFile, definitionsFileItem, compileEnvironment, output, GetImmutableDefinitions(moduleCompileEnvironment.Definitions));
		}

		/// <summary>
		/// Generates a precompiled header instance from the given template, or returns an existing one if it already exists
		/// </summary>
		/// <param name="toolChain">The toolchain being used to build this module</param>
		/// <param name="template">The PCH template</param>
		/// <param name="moduleCompileEnvironment">Compile environment for the current module</param>
		/// <param name="graph">List of actions to be executed. Additional actions will be added to this list.</param>
		/// <returns>Instance of a PCH</returns>
		public PrecompiledHeaderInstance FindOrCreateSharedPCH(UEToolChain? toolChain, PrecompiledHeaderTemplate template, CppCompileEnvironment moduleCompileEnvironment, IActionGraphBuilder graph)
		{
			lock (template.Instances)
			{
				PrecompiledHeaderInstance? instance = template.Instances.Find(x => IsCompatibleForSharedPCH(x.CompileEnvironment, moduleCompileEnvironment));
				if (instance == null)
				{
					List<string> definitions = template.BaseCompileEnvironment.Definitions;

					// Modify definitions if we need to create a new shared pch for the include order
					if (moduleCompileEnvironment.IncludeOrderVersion != template.BaseCompileEnvironment.IncludeOrderVersion)
					{
						definitions = [.. definitions];
						foreach (string oldDefine in EngineIncludeOrderHelper.GetDeprecationDefines(template.BaseCompileEnvironment.IncludeOrderVersion))
						{
							definitions.Remove(oldDefine);
						}
						definitions.AddRange(EngineIncludeOrderHelper.GetDeprecationDefines(moduleCompileEnvironment.IncludeOrderVersion));
					}

					// Modify definitions if we need to create a new shared pch for project modules
					if (moduleCompileEnvironment.TreatAsEngineModule != template.BaseCompileEnvironment.TreatAsEngineModule)
					{
						definitions = [.. definitions];
						definitions.RemoveAll(x => x.Contains("UE_IS_ENGINE_MODULE", StringComparison.Ordinal));
						definitions.RemoveAll(x => x.Contains("UE_DEPRECATED_FORGAME", StringComparison.Ordinal));
						definitions.RemoveAll(x => x.Contains("UE_DEPRECATED_FORENGINE", StringComparison.Ordinal));

						definitions.Add($"UE_IS_ENGINE_MODULE={(Rules.bTreatAsEngineModule || Rules.Target.bWarnAboutMonolithicHeadersIncluded ? "1" : "0")}");
						definitions.Add($"UE_DEPRECATED_FORGAME={(Rules.bTreatAsEngineModule ? "UE_EMPTY_FUNCTION" : "UE_DEPRECATED")}");
						definitions.Add($"UE_DEPRECATED_FORENGINE={(Rules.bTreatAsEngineModule || Rules.Target.bDisableEngineDeprecations ? "UE_EMPTY_FUNCTION" : "UE_DEPRECATED")}");
					}

					// Modify definitions if we need to create a new shared pch for validating format strings
					if (moduleCompileEnvironment.ValidateFormatStrings != template.BaseCompileEnvironment.ValidateFormatStrings)
					{
						definitions = [.. definitions];
						definitions.RemoveAll(x => x.Contains("UE_VALIDATE_FORMAT_STRINGS", StringComparison.Ordinal));
						definitions.Add($"UE_VALIDATE_FORMAT_STRINGS={(moduleCompileEnvironment.ValidateFormatStrings ? "1" : "0")}");
					}

					// Modify definitions if we need to create a new shared pch for validating internal api usage
					if (moduleCompileEnvironment.ValidateInternalApi != template.BaseCompileEnvironment.ValidateInternalApi)
					{
						definitions = [.. definitions];
						definitions.RemoveAll(x => x.Contains("UE_VALIDATE_INTERNAL_API", StringComparison.Ordinal));
						definitions.Add($"UE_VALIDATE_INTERNAL_API={(moduleCompileEnvironment.ValidateInternalApi ? "1" : "0")}");
					}

					// Modify definitions if we need to create a new shared pch for validating experimental api usage
					if (moduleCompileEnvironment.ValidateExperimentalApi != template.BaseCompileEnvironment.ValidateExperimentalApi)
					{
						definitions = [.. definitions];
						definitions.RemoveAll(x => x.Contains("UE_VALIDATE_EXPERIMENTAL_API", StringComparison.Ordinal));
						definitions.Add($"UE_VALIDATE_EXPERIMENTAL_API={(moduleCompileEnvironment.ValidateExperimentalApi ? "1" : "0")}");
					}

					// Create a suffix to distinguish this shared PCH variant from any others.
					string variant = GetSuffixForSharedPCH(moduleCompileEnvironment, template.BaseCompileEnvironment);

					FileReference sharedDefinitionsLocation = FileReference.Combine(template.OutputDir, $"SharedDefinitions.{template.Module.Name}{variant}.h");
					List<string> newDefinitions = [];
					StringBuilder writer = new();
					WriteDefinitions($"Shared Definitions for {template.Module.Name}{variant}", [], definitions, [], writer);
					FileItem sharedDefinitionsFileItem = graph.CreateIntermediateTextFile(sharedDefinitionsLocation, writer.ToString(), allowAsync: false);

					// Create the wrapper file, which sets all the definitions needed to compile it
					FileReference wrapperLocation = FileReference.Combine(template.OutputDir, $"SharedPCH.{template.Module.Name}{variant}.h");
					FileItem wrapperFile = CreatePCHWrapperFile(wrapperLocation, sharedDefinitionsFileItem, template.HeaderFile, graph);

					// Create the compile environment for this PCH
					CppCompileEnvironment compileEnvironment = new(template.BaseCompileEnvironment);
					compileEnvironment.Definitions.Clear();
					compileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.Create;
					compileEnvironment.PrecompiledHeaderIncludeFilename = wrapperFile.Location;
					CopySettingsForSharedPCH(moduleCompileEnvironment, compileEnvironment);

					// Setup PCH chaining
					PrecompiledHeaderInstance? parentPCHInstance = null;
					if (Rules.Target.bChainPCHs)
					{
						// Find all the dependencies of this module
						using ObjectPooled<HashSet<UEBuildModule>> rented = HashSetPool<UEBuildModule>.Rent();
						HashSet<UEBuildModule> referencedModules = rented.Value;
						template.Module.GetAllDependencyModules([], referencedModules, includeDynamicallyLoaded: false, forceCircular: false, onlyDirectDependencies: false);

						PrecompiledHeaderTemplate? parentTemplate = compileEnvironment.SharedPCHs
							.Skip(compileEnvironment.SharedPCHs.IndexOf(template) + 1)
							.FirstOrDefault(x => referencedModules.Contains(x.Module) && x.IsValidFor(compileEnvironment));
						if (parentTemplate != null)
						{
							parentPCHInstance = FindOrCreateSharedPCH(toolChain, parentTemplate, moduleCompileEnvironment, graph);
							compileEnvironment.ParentPCHInstance = parentPCHInstance;
						}
					}

					// Create the PCH
					CPPOutput output;
					if (toolChain == null)
					{
						output = new CPPOutput();
					}
					else
					{
						output = toolChain.CompileAllCPPFiles(compileEnvironment, [wrapperFile], template.OutputDir, "Shared", graph);
					}
					instance = new PrecompiledHeaderInstance(wrapperFile, sharedDefinitionsFileItem, compileEnvironment, output, GetImmutableDefinitions(template.BaseCompileEnvironment.Definitions), parentPCHInstance);
					template.Instances.Add(instance);
				}

				instance.Modules.Add(this);
				return instance;
			}
		}

		/// <summary>
		/// Determines if a module compile environment is compatible with the given shared PCH compile environment
		/// </summary>
		/// <param name="moduleCompileEnvironment">The module compile environment</param>
		/// <param name="compileEnvironment">The shared PCH compile environment</param>
		/// <returns>True if the two compile environments are compatible</returns>
		internal static bool IsCompatibleForSharedPCH(CppCompileEnvironment moduleCompileEnvironment, CppCompileEnvironment compileEnvironment)
		{
			if (moduleCompileEnvironment.TreatAsEngineModule != compileEnvironment.TreatAsEngineModule)
			{
				return false;
			}

			if (moduleCompileEnvironment.RequiresPlatformSDK != compileEnvironment.RequiresPlatformSDK)
			{
				return false;
			}

			if (moduleCompileEnvironment.OptimizeCode != compileEnvironment.OptimizeCode)
			{
				return false;
			}
			else if (moduleCompileEnvironment.OptimizeCode && moduleCompileEnvironment.OptimizationLevel != compileEnvironment.OptimizationLevel)
			{
				return false;
			}

			if (moduleCompileEnvironment.FPSemantics != compileEnvironment.FPSemantics)
			{
				return false;
			}

			if (moduleCompileEnvironment.UseRTTI != compileEnvironment.UseRTTI)
			{
				return false;
			}

			if (moduleCompileEnvironment.EnableExceptions != compileEnvironment.EnableExceptions)
			{
				return false;
			}

			if (moduleCompileEnvironment.CppStandard != compileEnvironment.CppStandard)
			{
				return false;
			}

			if (moduleCompileEnvironment.IncludeOrderVersion != compileEnvironment.IncludeOrderVersion)
			{
				return false;
			}

			if (moduleCompileEnvironment.ValidateFormatStrings != compileEnvironment.ValidateFormatStrings)
			{
				return false;
			}

			if (moduleCompileEnvironment.ValidateInternalApi != compileEnvironment.ValidateInternalApi)
			{
				return false;
			}

			if (moduleCompileEnvironment.ValidateExperimentalApi != compileEnvironment.ValidateExperimentalApi)
			{
				return false;
			}

			if (moduleCompileEnvironment.EnableAutoRTFMInstrumentation != compileEnvironment.EnableAutoRTFMInstrumentation)
			{
				return false;
			}

			if (moduleCompileEnvironment.StaticAnalyzerExtensions != compileEnvironment.StaticAnalyzerExtensions)
			{
				return false;
			}

			return true;
		}

		/// <summary>
		/// Gets the unique suffix for a shared PCH
		/// </summary>
		/// <param name="compileEnvironment">The shared PCH compile environment</param>
		/// <param name="baseCompileEnvironment">The base compile environment</param>
		/// <returns>The unique suffix for the shared PCH</returns>
		private static string GetSuffixForSharedPCH(CppCompileEnvironment compileEnvironment, CppCompileEnvironment baseCompileEnvironment)
		{
			string variant = "";
			if (compileEnvironment.TreatAsEngineModule != baseCompileEnvironment.TreatAsEngineModule)
			{
				if (compileEnvironment.TreatAsEngineModule)
				{
					variant += ".Engine";
				}
				else
				{
					variant += ".Project";
				}
			}
			if (compileEnvironment.RequiresPlatformSDK != baseCompileEnvironment.RequiresPlatformSDK)
			{
				if (compileEnvironment.RequiresPlatformSDK)
				{
					variant += ".Plat";
				}
				else
				{
					variant += ".NonPlat";
				}
			}
			if (compileEnvironment.OptimizeCode != baseCompileEnvironment.OptimizeCode)
			{
				if (compileEnvironment.OptimizeCode)
				{
					variant += $".Opt{compileEnvironment.OptimizationLevel}";
				}
				else
				{
					variant += ".NonOpt";
				}
			}
			else if (compileEnvironment.OptimizeCode && compileEnvironment.OptimizationLevel != baseCompileEnvironment.OptimizationLevel)
			{
				variant += $".Opt{compileEnvironment.OptimizationLevel}";
			}
			if (compileEnvironment.FPSemantics != baseCompileEnvironment.FPSemantics)
			{
				variant += $".FP{compileEnvironment.FPSemantics}";
			}
			if (compileEnvironment.UseRTTI != baseCompileEnvironment.UseRTTI)
			{
				if (compileEnvironment.UseRTTI)
				{
					variant += ".RTTI";
				}
				else
				{
					variant += ".NonRTTI";
				}
			}
			if (compileEnvironment.EnableAutoRTFMInstrumentation != baseCompileEnvironment.EnableAutoRTFMInstrumentation)
			{
				if (compileEnvironment.EnableAutoRTFMInstrumentation)
				{
					variant += ".AutoRTFM";
				}
				else
				{
					variant += ".NonAutoRTFM";
				}
			}
			if (compileEnvironment.EnableExceptions != baseCompileEnvironment.EnableExceptions)
			{
				if (compileEnvironment.EnableExceptions)
				{
					variant += ".Exceptions";
				}
				else
				{
					variant += ".NoExceptions";
				}
			}
			if (compileEnvironment.ValidateFormatStrings != baseCompileEnvironment.ValidateFormatStrings)
			{
				if (compileEnvironment.ValidateFormatStrings)
				{
					variant += ".ValFmtStr";
				}
				else
				{
					variant += ".NoValFmtStr";
				}
			}

			if (compileEnvironment.ValidateInternalApi != baseCompileEnvironment.ValidateInternalApi)
			{
				if (compileEnvironment.ValidateInternalApi)
				{
					variant += ".ValApi";
				}
				else
				{
					variant += ".NoValApi";
				}
			}

			if (compileEnvironment.ValidateExperimentalApi != baseCompileEnvironment.ValidateExperimentalApi)
			{
				if (compileEnvironment.ValidateExperimentalApi)
				{
					variant += ".ValExpApi";
				}
				else
				{
					variant += ".NoValExpApi";
				}
			}

			if (compileEnvironment.Deterministic != baseCompileEnvironment.Deterministic)
			{
				if (compileEnvironment.Deterministic)
				{
					variant += ".Determ";
				}
				else
				{
					variant += ".NonDeterm";
				}
			}

			if (compileEnvironment.StaticAnalyzerExtensions != baseCompileEnvironment.StaticAnalyzerExtensions)
			{
				if (compileEnvironment.StaticAnalyzerExtensions)
				{
					variant += ".SAExt";
				}
				else
				{
					variant += ".NoSAExt";
				}
			}

			// Always add the cpp standard into the filename to prevent variants when the engine standard is mismatched with a project
			switch (compileEnvironment.CppStandard)
			{
				case CppStandardVersion.Cpp20: variant += ".Cpp20"; break;
				case CppStandardVersion.Cpp23: variant += ".Cpp23"; break;
				case CppStandardVersion.Cpp26: variant += ".Cpp26"; break;
				case CppStandardVersion.Latest: variant += ".CppLatest"; break;
			}

			if (compileEnvironment.IncludeOrderVersion != baseCompileEnvironment.IncludeOrderVersion)
			{
				if (compileEnvironment.IncludeOrderVersion != EngineIncludeOrderVersion.Latest)
				{
					variant += ".InclOrder" + compileEnvironment.IncludeOrderVersion.ToString();
				}
			}

			return variant;
		}

		/// <summary>
		/// Copy settings from the module's compile environment into the environment for the shared PCH
		/// </summary>
		/// <param name="moduleCompileEnvironment">The module compile environment</param>
		/// <param name="compileEnvironment">The shared PCH compile environment</param>
		private static void CopySettingsForSharedPCH(CppCompileEnvironment moduleCompileEnvironment, CppCompileEnvironment compileEnvironment)
		{
			compileEnvironment.OptimizeCode = moduleCompileEnvironment.OptimizeCode;
			compileEnvironment.OptimizationLevel = moduleCompileEnvironment.OptimizationLevel;
			compileEnvironment.FPSemantics = moduleCompileEnvironment.FPSemantics;
			compileEnvironment.CodeCoverage = moduleCompileEnvironment.CodeCoverage;
			compileEnvironment.CodeCoverageFilterFilesListPath = moduleCompileEnvironment.CodeCoverageFilterFilesListPath;
			compileEnvironment.CodeCoverageMethodOnly = moduleCompileEnvironment.CodeCoverageMethodOnly;
			compileEnvironment.CodeCoverageOptimized = moduleCompileEnvironment.CodeCoverageOptimized;
			compileEnvironment.UseRTTI = moduleCompileEnvironment.UseRTTI;
			compileEnvironment.EnableExceptions = moduleCompileEnvironment.EnableExceptions;
			compileEnvironment.TreatAsEngineModule = moduleCompileEnvironment.TreatAsEngineModule;
			compileEnvironment.CppStandardEngine = moduleCompileEnvironment.CppStandardEngine;
			compileEnvironment.CppStandard = moduleCompileEnvironment.CppStandard;
			compileEnvironment.IncludeOrderVersion = moduleCompileEnvironment.IncludeOrderVersion;
			compileEnvironment.UseAutoRTFMCompiler = moduleCompileEnvironment.UseAutoRTFMCompiler;
			compileEnvironment.DisableAutoRTFMInstrumentation = moduleCompileEnvironment.DisableAutoRTFMInstrumentation;
			compileEnvironment.EnableAutoRTFMVerification = moduleCompileEnvironment.EnableAutoRTFMVerification;
			compileEnvironment.AutoRTFMVerify = moduleCompileEnvironment.AutoRTFMVerify;
			compileEnvironment.AutoRTFMClosedStaticLinkage = moduleCompileEnvironment.AutoRTFMClosedStaticLinkage;
			compileEnvironment.AutoRTFMCoverage = moduleCompileEnvironment.AutoRTFMCoverage;
			compileEnvironment.AutoRTFMEarlyInstrumentation = moduleCompileEnvironment.AutoRTFMEarlyInstrumentation;
			compileEnvironment.AutoRTFMRedirectionInstrumentation = moduleCompileEnvironment.AutoRTFMRedirectionInstrumentation;
			compileEnvironment.ValidateFormatStrings = moduleCompileEnvironment.ValidateFormatStrings;
			compileEnvironment.ValidateInternalApi = moduleCompileEnvironment.ValidateInternalApi;
			compileEnvironment.ValidateExperimentalApi = moduleCompileEnvironment.ValidateExperimentalApi;
			compileEnvironment.RequiresPlatformSDK = moduleCompileEnvironment.RequiresPlatformSDK;
			compileEnvironment.StaticAnalyzerExtensions = moduleCompileEnvironment.StaticAnalyzerExtensions;
		}

		/// <summary>
		/// Compiles the provided source files. Will possibly update environment settings for adaptive files if any are provided.
		/// </summary>
		private CPPOutput CompileFilesWithToolChain(
			ReadOnlyTargetRules target,
			UEToolChain toolChain,
			CppCompileEnvironment compileEnvironment,
			CppCompileEnvironment moduleCompileEnvironment,
			List<FileItem> normalFiles,
			List<FileItem> adaptiveFiles,
			IActionGraphBuilder graph)
		{
			bool isEngine = Rules.File.IsUnderDirectory(Unreal.EngineDirectory) || Rules.bTreatAsEngineModule || Rules.PrivatePCHHeaderFile == null;
			bool adaptiveUnityDisablesPCH = isEngine ? target.bAdaptiveUnityDisablesPCH : target.bAdaptiveUnityDisablesPCHForProject;
			string adaptiveUnityDisablesPCHName = isEngine ? nameof(target.bAdaptiveUnityDisablesPCH) : nameof(target.bAdaptiveUnityDisablesPCHForProject);

			CPPOutput outputFiles = new();

			if (normalFiles.Count > 0)
			{
				outputFiles = toolChain.CompileAllCPPFiles(compileEnvironment, normalFiles, IntermediateDirectory, Name, graph);
			}

			if (adaptiveFiles.Count > 0)
			{
				if (compileEnvironment.PrecompiledHeaderAction == PrecompiledHeaderAction.Include)
				{
					if (target.bAdaptiveUnityCreatesDedicatedPCH)
					{
						graph.AddDiagnostic("[Adaptive Build] Creating dedicated PCH for each excluded file. Set bAdaptiveUnityCreatesDedicatedPCH to false in BuildConfiguration.xml to change this behavior.");
					}
					else if (adaptiveUnityDisablesPCH)
					{
						graph.AddDiagnostic($"[Adaptive Build] Disabling PCH for excluded files. Set {adaptiveUnityDisablesPCHName} to false in BuildConfiguration.xml to change this behavior.");
					}
				}

				if (target.bAdaptiveUnityDisablesOptimizations)
				{
					graph.AddDiagnostic("[Adaptive Build] Disabling optimizations for excluded files. Set bAdaptiveUnityDisablesOptimizations to false in BuildConfiguration.xml to change this behavior.");
				}
				else if (target.AdaptiveUnityDisablesOptimizationsConfigurations.Contains(target.Configuration))
				{
					graph.AddDiagnostic($"[Adaptive Build] Disabling optimizations for excluded files in {target.Configuration} configuration. Adjust {nameof(TargetRules.AdaptiveUnityDisablesOptimizationsConfigurations)} in BuildConfiguration.xml to change this behavior.");
				}
				if (target.bAdaptiveUnityEnablesEditAndContinue)
				{
					graph.AddDiagnostic("[Adaptive Build] Enabling Edit & Continue for excluded files. Set bAdaptiveUnityEnablesEditAndContinue to false in BuildConfiguration.xml to change this behavior.");
				}

				graph.AddDiagnostic($"[Adaptive Build] Excluded from {Name} unity file: " + String.Join(", ", adaptiveFiles.Select(file => Path.GetFileName(file.AbsolutePath))));

				// Create the new compile environment. Always turn off PCH due to different compiler settings.
				CppCompileEnvironment adaptiveUnityEnvironment = new(moduleCompileEnvironment);
				adaptiveUnityEnvironment.AdditionalPrerequisites = [.. adaptiveUnityEnvironment.AdditionalPrerequisites.Concat(compileEnvironment.AdditionalPrerequisites).Distinct()];
				adaptiveUnityEnvironment.UserIncludePaths.UnionWith(compileEnvironment.SharedUserIncludePaths);
				adaptiveUnityEnvironment.DisableStaticAnalysis = compileEnvironment.DisableStaticAnalysis;
				if (target.bAdaptiveUnityDisablesOptimizations)
				{
					adaptiveUnityEnvironment.OptimizeCode = false;
				}
				if (target.AdaptiveUnityDisablesOptimizationsConfigurations.Contains(target.Configuration))
				{
					adaptiveUnityEnvironment.OptimizeCode = false;
				}
				if (target.bAdaptiveUnityEnablesEditAndContinue)
				{
					adaptiveUnityEnvironment.SupportEditAndContinue = true;
				}

				// Create a per-file PCH
				CPPOutput adaptiveOutput;
				if (compileEnvironment.PrecompiledHeaderAction == PrecompiledHeaderAction.Include && target.bAdaptiveUnityCreatesDedicatedPCH)
				{
					adaptiveOutput = CompileAdaptiveNonUnityFilesWithDedicatedPCH(toolChain, adaptiveUnityEnvironment, adaptiveFiles, IntermediateDirectory, Name, graph);
				}
				else if (compileEnvironment.PrecompiledHeaderAction == PrecompiledHeaderAction.Include && adaptiveUnityDisablesPCH)
				{
					adaptiveOutput = CompileAdaptiveNonUnityFilesWithoutPCH(toolChain, adaptiveUnityEnvironment, adaptiveFiles, IntermediateDirectory, Name, graph);
				}
				else if (adaptiveUnityEnvironment.OptimizeCode != compileEnvironment.OptimizeCode || adaptiveUnityEnvironment.SupportEditAndContinue != compileEnvironment.SupportEditAndContinue)
				{
					adaptiveOutput = CompileAdaptiveNonUnityFiles(toolChain, adaptiveUnityEnvironment, adaptiveFiles, IntermediateDirectory, Name, graph);
				}
				else
				{
					adaptiveOutput = CompileAdaptiveNonUnityFiles(toolChain, compileEnvironment, adaptiveFiles, IntermediateDirectory, Name, graph);
				}

				// Merge output
				outputFiles.ObjectFiles.AddRange(adaptiveOutput.ObjectFiles);
			}

			return outputFiles;
		}

		static CPPOutput CompileAdaptiveNonUnityFiles(UEToolChain toolChain, CppCompileEnvironment compileEnvironment, List<FileItem> files, DirectoryReference intermediateDirectory, string moduleName, IActionGraphBuilder graph)
		{
			// Write all the definitions out to a separate file
			CreateHeaderForDefinitions(compileEnvironment, intermediateDirectory, "Adaptive", graph);

			// Compile the files
			return toolChain.CompileAllCPPFiles(compileEnvironment, files, intermediateDirectory, moduleName, graph);
		}

		static CPPOutput CompileAdaptiveNonUnityFilesWithoutPCH(UEToolChain toolChain, CppCompileEnvironment compileEnvironment, List<FileItem> files, DirectoryReference intermediateDirectory, string moduleName, IActionGraphBuilder graph)
		{
			// Disable precompiled headers
			compileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.None;

			// Write all the definitions out to a separate file
			CreateHeaderForDefinitions(compileEnvironment, intermediateDirectory, "Adaptive", graph);

			// Compile the files
			return toolChain.CompileAllCPPFiles(compileEnvironment, files, intermediateDirectory, moduleName, graph);
		}

		static CPPOutput CompileAdaptiveNonUnityFilesWithDedicatedPCH(UEToolChain toolChain, CppCompileEnvironment compileEnvironment, List<FileItem> files, DirectoryReference intermediateDirectory, string moduleName, IActionGraphBuilder graph)
		{
			CPPOutput output = new();
			// Pre-allocate as much space as we're likely to need for a single include directive, to save reallocations.
			// The default capacity of 16 chars is too small for many includes.
			StringBuilder tempStorageForCopyIncludes = new(512);
			// 16KB of headers is a reasonable estimate to save reallocation.
			StringBuilder wrapperContents = new(1024 * 16);
			foreach (FileItem file in files)
			{
				wrapperContents.Clear();
				// Build the contents of the wrapper file
				{
					string fileString = file.AbsolutePath;
					if (file.Location.IsUnderDirectory(Unreal.RootDirectory))
					{
						fileString = file.Location.MakeRelativeTo(Unreal.EngineSourceDirectory);
					}
					fileString = fileString.Replace('\\', '/');
					WriteDefinitions($"Dedicated PCH for {fileString}", [], compileEnvironment.Definitions, [], wrapperContents);
					wrapperContents.AppendLine();
					using (StreamReader reader = new(file.Location.FullName))
					{
						CppIncludeParser.CopyIncludeDirectives(reader, wrapperContents, tempStorageForCopyIncludes);
					}
				}

				// Write the PCH header
				FileReference dedicatedPchLocation = FileReference.Combine(intermediateDirectory, String.Format("PCH.Dedicated.{0}.h", file.Location.GetFileNameWithoutExtension()));
				FileItem dedicatedPchFile = graph.CreateIntermediateTextFile(dedicatedPchLocation, wrapperContents.ToString());

				// Create a new C++ environment to compile the PCH
				CppCompileEnvironment pchEnvironment = new(compileEnvironment);
				pchEnvironment.Definitions.Clear();
				pchEnvironment.UserIncludePaths.Add(file.Location.Directory); // Need to be able to include headers in the same directory as the source file
				pchEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.Create;
				pchEnvironment.PrecompiledHeaderIncludeFilename = dedicatedPchFile.Location;

				// Create the action to compile the PCH file.
				CPPOutput pchOutput = toolChain.CompileAllCPPFiles(pchEnvironment, [dedicatedPchFile], intermediateDirectory, moduleName, graph);
				output.ObjectFiles.AddRange(pchOutput.ObjectFiles);

				// Create a new C++ environment to compile the original file
				CppCompileEnvironment fileEnvironment = new(compileEnvironment);
				fileEnvironment.Definitions.Clear();
				fileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.Include;
				fileEnvironment.PrecompiledHeaderIncludeFilename = dedicatedPchFile.Location;
				fileEnvironment.PCHInstance = new PrecompiledHeaderInstance(dedicatedPchFile, dedicatedPchFile, pchEnvironment, pchOutput, GetImmutableDefinitions(compileEnvironment.Definitions));

				// Create the action to compile the PCH file.
				CPPOutput fileOutput = toolChain.CompileAllCPPFiles(fileEnvironment, [file], intermediateDirectory, moduleName, graph);
				output.ObjectFiles.AddRange(fileOutput.ObjectFiles);
			}
			return output;
		}

		/// <summary>
		/// Configure precompiled headers for this module
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <param name="toolChain">The toolchain to build with</param>
		/// <param name="compileEnvironment">The current compile environment</param>
		/// <param name="linkInputFiles">List of files that will be linked for the target</param>
		/// <param name="graph">List of build actions</param>
		CppCompileEnvironment SetupPrecompiledHeaders(ReadOnlyTargetRules target, UEToolChain? toolChain, CppCompileEnvironment compileEnvironment, List<FileItem> linkInputFiles, IActionGraphBuilder graph)
		{
			if (target.bUsePCHFiles && Rules.PCHUsage != ModuleRules.PCHUsageMode.NoPCHs)
			{
				// If this module doesn't need a shared PCH, configure that
				if (Rules.PrivatePCHHeaderFile != null && (Rules.PCHUsage == ModuleRules.PCHUsageMode.NoSharedPCHs || Rules.PCHUsage == ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs))
				{
					PrecompiledHeaderInstance instance = CreatePrivatePCH(toolChain, FileItem.GetItemByFileReference(FileReference.Combine(ModuleDirectory, Rules.PrivatePCHHeaderFile)), compileEnvironment, graph);

					compileEnvironment = new CppCompileEnvironment(compileEnvironment);
					compileEnvironment.Definitions.Clear();
					compileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.Include;
					compileEnvironment.PrecompiledHeaderIncludeFilename = instance.HeaderFile.Location;
					compileEnvironment.PCHInstance = instance;

					linkInputFiles.AddRange(instance.Output.ObjectFiles);
				}

				// Try to find a suitable shared PCH for this module
				if (compileEnvironment.HasPrecompiledHeader == false && compileEnvironment.SharedPCHs.Count > 0 && !compileEnvironment.IsBuildingLibrary && Rules.PCHUsage != ModuleRules.PCHUsageMode.NoSharedPCHs)
				{
					// Find the first shared PCH module we can use that doesn't reference this module
					using ObjectPooled<HashSet<UEBuildModule>> rented = HashSetPool<UEBuildModule>.Rent();
					HashSet<UEBuildModule> allDependencies = rented.Value;
					GetAllDependencyModulesForPCH(allDependencies, true);

					PrecompiledHeaderTemplate? template = compileEnvironment.SharedPCHs.FirstOrDefault(x => !x.ModuleDependencies.Contains(Name) && allDependencies.Contains(x.Module) && x.IsValidFor(compileEnvironment));

					if (template != null)
					{
						PrecompiledHeaderInstance instance = FindOrCreateSharedPCH(toolChain, template, compileEnvironment, graph);

						FileReference privateDefinitionsFile = FileReference.Combine(IntermediateDirectory, $"Definitions.{Rules.ShortName ?? Name}.h");

						FileItem privateDefinitionsFileItem;
						{
							// Only add new definitions that are not already existing in the shared pch
							List<string> newDefinitions = [];
							List<string> undefinitions = [];
							bool moduleApiUndef = false;
							bool moduleNonAttributedUndef = false;
							foreach (string definition in compileEnvironment.Definitions)
							{
								if (instance.ImmutableDefinitions.Contains(definition))
								{
									continue;
								}

								newDefinitions.Add(definition);

								// Remove the module _API definition for cases where there are circular dependencies between the shared PCH module and modules using it
								if (!moduleApiUndef && definition.StartsWith(ModuleApiDefine, StringComparison.Ordinal))
								{
									moduleApiUndef = true;
									undefinitions.Add(ModuleApiDefine);
								}

								// Remove the module _NON_ATTRIBUTED_API definition for cases where there are circular dependencies between the shared PCH module and modules using it
								if (!moduleNonAttributedUndef && definition.StartsWith(ModuleNonAttributedDefine, StringComparison.Ordinal))
								{
									moduleNonAttributedUndef = true;
									undefinitions.Add(ModuleNonAttributedDefine);
								}
							}

							StringBuilder writer = new();
							WriteDefinitions($"Shared PCH Definitions for {Name}", [instance.DefinitionsFile.Name], newDefinitions, undefinitions, writer);
							privateDefinitionsFileItem = graph.CreateIntermediateTextFile(privateDefinitionsFile, writer.ToString());
						}

						compileEnvironment = new CppCompileEnvironment(compileEnvironment);
						compileEnvironment.Definitions.Clear();
						compileEnvironment.ForceIncludeFiles.Insert(0, privateDefinitionsFileItem);
						compileEnvironment.PrecompiledHeaderAction = PrecompiledHeaderAction.Include;
						compileEnvironment.PrecompiledHeaderIncludeFilename = instance.HeaderFile.Location;
						compileEnvironment.UserIncludePaths.Add(instance.DefinitionsFile.Directory.Location);
						compileEnvironment.PCHInstance = instance;

						linkInputFiles.AddRange(instance.Output.ObjectFiles);
					}
				}
			}
			return compileEnvironment;
		}

		/// <summary>
		/// Creates a header file containing all the preprocessor definitions for a compile environment, and force-include it. We allow a more flexible syntax for preprocessor definitions than
		/// is typically allowed on the command line (allowing function macros or double-quote characters, for example). Ensuring all definitions are specified in a header files ensures consistent
		/// behavior.
		/// </summary>
		/// <param name="compileEnvironment">The compile environment</param>
		/// <param name="intermediateDirectory">Directory to create the intermediate file</param>
		/// <param name="headerSuffix">Suffix for the included file</param>
		/// <param name="graph">The action graph being built</param>
		static FileItem? CreateHeaderForDefinitions(CppCompileEnvironment compileEnvironment, DirectoryReference intermediateDirectory, string? headerSuffix, IActionGraphBuilder graph)
		{
			if (compileEnvironment.Definitions.Count > 0)
			{
				string privateDefinitionsName = "Definitions.h";

				if (!String.IsNullOrEmpty(headerSuffix))
				{
					privateDefinitionsName = $"Definitions.{headerSuffix}.h";
				}

				FileReference privateDefinitionsFile = FileReference.Combine(intermediateDirectory, privateDefinitionsName);
				{
					StringBuilder writer = new();
					WriteDefinitions("Definitions", [], compileEnvironment.Definitions, [], writer);
					compileEnvironment.Definitions.Clear();

					FileItem privateDefinitionsFileItem = graph.CreateIntermediateTextFile(privateDefinitionsFile, writer.ToString());
					compileEnvironment.ForceIncludeFiles.Insert(0, privateDefinitionsFileItem);
					return privateDefinitionsFileItem;
				}
			}
			return null;
		}

		/// <summary>
		/// Create a header file containing the module definitions, which also includes the PCH itself. Including through another file is necessary on 
		/// Clang, since we get warnings about #pragma once otherwise, but it also allows us to consistently define the preprocessor state on all 
		/// platforms.
		/// </summary>
		/// <param name="outputFile">The output file to create</param>
		/// <param name="definitionsFile">File containing definitions required by the PCH</param>
		/// <param name="includedFile">The PCH file to include</param>
		/// <param name="graph">The action graph builder</param>
		/// <returns>FileItem for the created file</returns>
		static FileItem CreatePCHWrapperFile(FileReference outputFile, FileItem definitionsFile, FileItem includedFile, IActionGraphBuilder graph)
		{
			// Build the contents of the wrapper file
			StringBuilder wrapperContents = new();
			{
				wrapperContents.AppendLine("// Generated by UnrealBuildTool (UEBuildModuleCPP.cs) : PCH for {0}", includedFile.Name);
				wrapperContents.AppendLine("#pragma once");
				wrapperContents.AppendLine("#include \"{0}\"", definitionsFile.Name);
				wrapperContents.AppendLine("#include \"{0}\"", includedFile.Name);
				wrapperContents.AppendLine("#ifdef __ISPC_ALIGN__");
				wrapperContents.AppendLine("#error ispc.generated.h files are not allowed in precompiled headers (This is a build time optimization to reduce action dependencies)");
				wrapperContents.AppendLine("#endif");
			}

			// Create the item
			FileItem wrapperFile = graph.CreateIntermediateTextFile(outputFile, wrapperContents.ToString(), allowAsync: false);

			// Touch it if the included file is newer, to make sure our timestamp dependency checking is accurate.
			if (includedFile.LastWriteTimeUtc > wrapperFile.LastWriteTimeUtc)
			{
				File.SetLastWriteTimeUtc(wrapperFile.AbsolutePath, DateTime.UtcNow);
				wrapperFile.ResetCachedInfo();
			}
			return wrapperFile;
		}

		/// <summary>
		/// Write a list of macro definitions to an output file
		/// </summary>
		/// <param name="context">Additional context to add to generated comment</param>
		/// <param name="includes">List of includes</param>
		/// <param name="definitions">List of definitions</param>
		/// <param name="undefinitions">List of definitions to undefine</param>
		/// <param name="writer">Writer to receive output</param>
		static void WriteDefinitions(string context, IEnumerable<string> includes, IEnumerable<string> definitions, IEnumerable<string> undefinitions, StringBuilder writer)
		{
			writer.AppendLine($"// Generated by UnrealBuildTool (UEBuildModuleCPP.cs) : {context}");
			writer.AppendLine("#pragma once");
			foreach (string include in includes)
			{
				writer.Append("#include \"").Append(include).Append('\"').AppendLine();
			}
			foreach (string undefinition in undefinitions)
			{
				writer.Append("#undef ").Append(undefinition).AppendLine();
			}

			using ObjectPooled<HashSet<string>> rented = HashSetPool<string>.Rent();
			HashSet<string> processed = rented.Value;
			foreach (string definition in definitions.Where(x => processed.Add(x)))
			{
				int equalsIdx = definition.IndexOf('=', StringComparison.Ordinal);
				if (equalsIdx == -1)
				{
					writer.Append("#define ").Append(definition).AppendLine(" 1");
				}
				else
				{
					writer.Append("#define ").Append(definition.AsSpan(0, equalsIdx)).Append(' ').Append(definition.AsSpan(equalsIdx + 1)).AppendLine();
				}
			}
		}

		/// <summary>
		/// Checks that the first header included by the source files in this module all include the same header
		/// </summary>
		/// <param name="target">The target being compiled</param>
		/// <param name="moduleCompileEnvironment">Compile environment for the module</param>
		/// <param name="headerFiles">All header files for this module</param>
		/// <param name="cppFiles">List of C++ source files</param>
		private void CheckFirstIncludeMatchesEachCppFile(ReadOnlyTargetRules target, CppCompileEnvironment moduleCompileEnvironment, List<FileItem> headerFiles, List<FileItem> cppFiles)
		{
			if (Rules.PCHUsage == ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs)
			{
				if (InvalidIncludeDirectives == null)
				{
					// Find headers used by the source file.
					Dictionary<string, FileReference> nameToHeaderFile = [];
					foreach (FileItem headerFile in headerFiles)
					{
						nameToHeaderFile[headerFile.Location.GetFileNameWithoutExtension()] = headerFile.Location;
					}

					// Find the directly included files for each source file, and make sure it includes the matching header if possible

					List<InvalidIncludeDirective>? list = null;
					if (Rules != null && Rules.IWYUSupport != IWYUSupport.None && target.bEnforceIWYU && CppCompileWarnings.GetRulesValidationLevel(Rules.CppCompileWarningSettings.FirstIncludeWarningLevel, target, Rules) != WarningLevel.Off)
					{
						foreach (FileItem cppFile in cppFiles)
						{
							string? firstInclude = moduleCompileEnvironment.MetadataCache.GetFirstInclude(cppFile);
							if (firstInclude != null)
							{
								string includeName = Path.GetFileNameWithoutExtension(firstInclude);
								string expectedName = cppFile.Location.GetFileNameWithoutExtension();
								if (!String.Equals(includeName, expectedName, StringComparison.OrdinalIgnoreCase))
								{
									FileReference? headerFile;
									if (nameToHeaderFile.TryGetValue(expectedName, out headerFile))
									{
										list ??= [];
										list.Add(new InvalidIncludeDirective(cppFile.Location, headerFile));
									}
								}
							}
						}
					}

					if (list != null)
					{
						InvalidIncludeDirectives = list;
					}
				}
			}
		}

		private void CompileEnvironmentDebugInfoSettings(ReadOnlyTargetRules target, CppCompileEnvironment result)
		{
			// If bCreateDebugInfo is disabled for the whole target do not adjust any settings
			if (!result.CreateDebugInfo)
			{
				return;
			}

			if (target.bPGOProfile)
			{
				result.DebugLineTablesOnly = true;
			}

			if (Rules.Target.ProjectFile != null && Rules.File.IsUnderDirectory(Rules.Target.ProjectFile.Directory))
			{
				if (target.DebugInfoLineTablesOnly.HasFlag(DebugInfoMode.ProjectPlugins) && Rules._plugin != null)
				{
					result.DebugLineTablesOnly = true;
				}
				else if (target.DebugInfoLineTablesOnly.HasFlag(DebugInfoMode.Project) && Rules._plugin == null)
				{
					result.DebugLineTablesOnly = true;
				}

				if (target.DebugInfoNoInlineLineTables.HasFlag(DebugInfoMode.ProjectPlugins) && Rules._plugin != null)
				{
					result.DebugNoInlineLineTables = true;
				}
				else if (target.DebugInfoNoInlineLineTables.HasFlag(DebugInfoMode.Project) && Rules._plugin == null)
				{
					result.DebugNoInlineLineTables = true;
				}

				if (target.DebugInfoSimpleTemplateNames.HasFlag(DebugInfoMode.ProjectPlugins) && Rules._plugin != null)
				{
					result.DebugSimpleTemplateNames = true;
				}
				else if (target.DebugInfoSimpleTemplateNames.HasFlag(DebugInfoMode.Project) && Rules._plugin == null)
				{
					result.DebugSimpleTemplateNames = true;
				}
			}
			else
			{
				if (target.DebugInfoLineTablesOnly.HasFlag(DebugInfoMode.EnginePlugins) && Rules._plugin != null)
				{
					result.DebugLineTablesOnly = true;
				}
				else if (target.DebugInfoLineTablesOnly.HasFlag(DebugInfoMode.Engine) && Rules._plugin == null)
				{
					result.DebugLineTablesOnly = true;
				}

				if (target.DebugInfoNoInlineLineTables.HasFlag(DebugInfoMode.EnginePlugins) && Rules._plugin != null)
				{
					result.DebugNoInlineLineTables = true;
				}
				else if (target.DebugInfoNoInlineLineTables.HasFlag(DebugInfoMode.Engine) && Rules._plugin == null)
				{
					result.DebugNoInlineLineTables = true;
				}

				if (target.DebugInfoSimpleTemplateNames.HasFlag(DebugInfoMode.EnginePlugins) && Rules._plugin != null)
				{
					result.DebugSimpleTemplateNames = true;
				}
				else if (target.DebugInfoSimpleTemplateNames.HasFlag(DebugInfoMode.Engine) && Rules._plugin == null)
				{
					result.DebugSimpleTemplateNames = true;
				}
			}

			if (Rules._plugin != null && Rules.Target.DebugInfoLineTablesOnlyPlugins.Contains(Rules._plugin.Name))
			{
				result.DebugLineTablesOnly = true;
			}
			else if (Rules.Target.DebugInfoLineTablesOnlyModules.Contains(Name))
			{
				result.DebugLineTablesOnly = true;
			}

			// Note that these rules are the opposite of DebugInfoLineTablesOnly* - they selectively reintroduce line tables for 
			// inlined functions even if the blanket rules above would remove them.
			if (Rules._plugin != null && Rules.Target.DebugInfoInlineLineTablesPlugins.Contains(Rules._plugin.Name))
			{
				result.DebugNoInlineLineTables = false;
			}
			else if (Rules.Target.DebugInfoInlineLineTablesModules.Contains(Name))
			{
				result.DebugNoInlineLineTables = false;
			}

			if (Rules._plugin != null && Rules.Target.DebugInfoSimpleTemplateNamesPlugins.Contains(Rules._plugin.Name))
			{
				result.DebugSimpleTemplateNames = true;
			}
			else if (Rules.Target.DebugInfoSimpleTemplateNamesModules.Contains(Name))
			{
				result.DebugSimpleTemplateNames = true;
			}

			if (result.DebugLineTablesOnly)
			{
				// Don't disable debug info if only line tables are requested
				return;
			}

			// Disable debug info for modules if requested
			if (!target.bUsePDBFiles || !target.Platform.IsInGroup(UnrealPlatformGroup.Microsoft))
			{
				if (Rules.Target.ProjectFile != null && Rules.File.IsUnderDirectory(Rules.Target.ProjectFile.Directory))
				{
					if (!target.DebugInfo.HasFlag(DebugInfoMode.ProjectPlugins) && Rules._plugin != null)
					{
						result.CreateDebugInfo = false;
					}
					else if (!target.DebugInfo.HasFlag(DebugInfoMode.Project) && Rules._plugin == null)
					{
						result.CreateDebugInfo = false;
					}
				}
				else
				{
					if (!target.DebugInfo.HasFlag(DebugInfoMode.EnginePlugins) && Rules._plugin != null)
					{
						result.CreateDebugInfo = false;
					}
					else if (!target.DebugInfo.HasFlag(DebugInfoMode.Engine) && Rules._plugin == null)
					{
						result.CreateDebugInfo = false;
					}
				}

				if (Rules._plugin != null && Rules.Target.DisableDebugInfoPlugins.Contains(Rules._plugin.Name))
				{
					result.CreateDebugInfo = false;
				}
				else if (Rules.Target.DisableDebugInfoModules.Contains(Name))
				{
					result.CreateDebugInfo = false;
				}

				if (Rules._plugin != null && Rules.Target.EnableDebugInfoPlugins.Contains(Rules._plugin.Name))
				{
					result.CreateDebugInfo = true;
				}
				else if (Rules.Target.EnableDebugInfoModules.Contains(Name))
				{
					result.CreateDebugInfo = true;
				}
			}
		}

		/// <summary>
		/// Determine whether optimization should be enabled for a given target
		/// </summary>
		/// <param name="setting">The optimization setting from the rules file</param>
		/// <param name="configuration">The configuration that the module is built in</param>
		/// <param name="isEngineModule">Whether the current module is an engine module</param>
		/// <param name="codeCoverage">Whether the current module should be compiled with code coverage support</param>
		/// <returns>True if optimization should be enabled</returns>
		public static bool ShouldEnableOptimization(ModuleRules.CodeOptimization setting, UnrealTargetConfiguration configuration, bool isEngineModule, bool codeCoverage)
		{
			if (codeCoverage)
			{
				return false;
			}
			switch (setting)
			{
				case ModuleRules.CodeOptimization.Never:
					return false;
				case ModuleRules.CodeOptimization.Default:
				case ModuleRules.CodeOptimization.InNonDebugBuilds:
					return configuration != UnrealTargetConfiguration.Debug && (configuration != UnrealTargetConfiguration.DebugGame || isEngineModule);
				case ModuleRules.CodeOptimization.InShippingBuildsOnly:
					return (configuration == UnrealTargetConfiguration.Shipping);
				default:
					return true;
			}
		}

		public CppCompileEnvironment CreateCompileEnvironmentForIntellisense(ReadOnlyTargetRules target, CppCompileEnvironment baseCompileEnvironment, ILogger logger, NullActionGraphBuilder? builder = null)
		{
			builder ??= new NullActionGraphBuilder(logger);
			CppCompileEnvironment compileEnvironment = CreateModuleCompileEnvironment(target, baseCompileEnvironment, logger);
			compileEnvironment = SetupPrecompiledHeaders(target, null, compileEnvironment, [], builder);
			CreateHeaderForDefinitions(compileEnvironment, IntermediateDirectory, null, builder);
			return compileEnvironment;
		}

		/// <summary>
		/// Creates a compile environment from a base environment based on the module settings.
		/// </summary>
		/// <param name="target">Rules for the target being built</param>
		/// <param name="baseCompileEnvironment">An existing environment to base the module compile environment on.</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>The new module compile environment.</returns>
		public CppCompileEnvironment CreateModuleCompileEnvironment(ReadOnlyTargetRules target, CppCompileEnvironment baseCompileEnvironment, ILogger logger)
		{
			CppCompileEnvironment result = new(baseCompileEnvironment);

			// Override compile environment
			result.UseUnity = Rules.bUseUnity;
			result.CodeCoverage = target.bCodeCoverage;
			result.CodeCoverageFilterFilesListPath = target.CodeCoverageFilterFiles;
			result.CodeCoverageMethodOnly = target.bCodeCoverageMethodOnly;
			result.CodeCoverageOptimized = target.bCodeCoverageOptimized;
			result.OptimizeCode = ShouldEnableOptimization(Rules.OptimizeCode, UEBuildTarget.GetModuleConfiguration(target, Rules), Rules.bTreatAsEngineModule, result.CodeCoverage);
			result.UseRTTI |= Rules.bUseRTTI;
			result.VcRemoveUnreferencedComdat &= Rules.bVcRemoveUnreferencedComdat;
			result.EnableBufferSecurityChecks = Rules.bEnableBufferSecurityChecks;
			result.MinSourceFilesForUnityBuildOverride = Rules.MinSourceFilesForUnityBuildOverride;
			result.MinFilesUsingPrecompiledHeaderOverride = Rules.MinFilesUsingPrecompiledHeaderOverride;
			result.BuildLocallyWithSNDBS = Rules.bBuildLocallyWithSNDBS;
			result.EnableExceptions |= Rules.bEnableExceptions;
			result.EnableObjCExceptions |= Rules.bEnableObjCExceptions;
			result.EnableObjCAutomaticReferenceCounting = Rules.bEnableObjCAutomaticReferenceCounting;
			result.WarningsAsErrors |= Rules.bWarningsAsErrors;
			result.CppCompileWarnings = CppCompileWarnings.CreateShallowCopy(Rules.CppCompileWarningSettings);
			result.DisableStaticAnalysis = Rules.bDisableStaticAnalysis || (target.bStaticAnalyzerProjectOnly && Rules.bTreatAsEngineModule);
			result.StaticAnalyzerExtensions = Rules.bStaticAnalyzerExtensions;
			result.StaticAnalyzerRulesets = Rules.StaticAnalyzerRulesets.Count > 0 ? Rules.StaticAnalyzerRulesets : [.. target.StaticAnalyzerRulesets];
			result.StaticAnalyzerCheckers = Rules.StaticAnalyzerCheckers;
			result.StaticAnalyzerDisabledCheckers = Rules.StaticAnalyzerDisabledCheckers;
			result.StaticAnalyzerAdditionalCheckers = Rules.StaticAnalyzerAdditionalCheckers;
			result.StaticAnalyzerPVSDisabledErrors = Rules.StaticAnalyzerPVSDisabledErrors;
			result.TreatAsEngineModule = Rules.bTreatAsEngineModule;
			result.IncludeOrderVersion = Rules.IncludeOrderVersion;
			result.ValidateFormatStrings = Rules.bValidateFormatStrings;
			result.ValidateInternalApi = Rules.bValidateInternalApi;
			result.ValidateExperimentalApi = Rules.bValidateExperimentalApi;
			result.UseAutoRTFMCompiler = target.bUseAutoRTFMCompiler;
			result.FPassPlugins = Rules.FPassPlugins;
			result.OptimizationLevel = Rules.OptimizationLevel;
			result.FPSemantics = Rules.FPSemantics;

			if (target.Platform.IsInGroup(UnrealPlatformGroup.Apple))
			{
				result.RequiresPlatformSDK = Rules.bRequiresPlatformSDK;
			}

			CompileEnvironmentDebugInfoSettings(target, result);

			// Only copy the AutoRTFM flags if we are using the AutoRTFM compiler
			if (result.UseAutoRTFMCompiler)
			{
				// Under AutoRTFM.EnableModuleDefaults only Uninstrumented turns instrumentation off, because
				// Disabled publishes its default through the module's .adm file and needs instrumentation for
				// an AUTORTFM_ENABLE or AUTORTFM_OPEN exception in the module to work. Without it, Disabled is
				// delivered by turning instrumentation off and injecting AUTORTFM_DISABLE into the module's
				// *_API define instead.
				result.DisableAutoRTFMInstrumentation = target.AutoRTFM.EnableModuleDefaults
					? Rules.AutoRTFM.DefaultMode == AutoRTFMMode.Uninstrumented
					: Rules.AutoRTFM.DefaultMode != AutoRTFMMode.Enabled;
				result.AutoRTFMModuleDefaultsFile = AutoRTFMModuleDefaultsFile;
				result.EnableAutoRTFMVerification = target.bUseAutoRTFMVerifier;
				result.AutoRTFMVerify = target.bAutoRTFMVerify;
				result.AutoRTFMClosedStaticLinkage = target.bAutoRTFMClosedStaticLinkage;
				result.AutoRTFMCoverage = target.bAutoRTFMCoverage;
				result.AutoRTFMEarlyInstrumentation = target.bAutoRTFMEarlyInstrumentation;
				result.AutoRTFMRedirectionInstrumentation = target.bAutoRTFMRedirectionInstrumentation;
			}

			if (target.StaticAnalyzer == StaticAnalyzer.ClangTidy)
			{
				FileReference moduleClangTidyConfigFile = FileReference.Combine(ModuleDirectory, ".clang-tidy");
				result.StaticAnalyzerClangTidyChecks = [.. target.StaticAnalyzerClangTidyChecks];
				result.StaticAnalyzerClangTidyConfigFile = target.StaticAnalyzerClangTidyConfigFile ?? (FileReference.Exists(moduleClangTidyConfigFile) ? moduleClangTidyConfigFile : null);
			}

			// If the module overrides the C++ language version, override it on the compile environment
			if (Rules.CppStandard != null)
			{
				result.CppStandard = (CppStandardVersion)Rules.CppStandard;
			}
			// Otherwise, for engine modules use the engine standard (typically CppStandardVersion.EngineDefault).
			else if (Rules.bTreatAsEngineModule)
			{
				result.CppStandard = result.CppStandardEngine;
			}

			if (result.CppStandard != result.CppStandardEngine)
			{
				// SharedPCH is disallowed for modules that compile against an older CppStandard than the engine
				if (Rules.PCHUsage == ModuleRules.PCHUsageMode.UseExplicitOrSharedPCHs)
				{
					if (Rules.PrivatePCHHeaderFile != null)
					{
						logger.LogDebug("  CppStandard {CppStandard} cannot use PCHUsage {PCHUsage}, however PrivatePCHHeaderFile is set. Overriding to NoSharedPCHs for {Name}", result.CppStandard, Rules.PCHUsage, Name);
						Rules.PCHUsage = ModuleRules.PCHUsageMode.NoSharedPCHs;
					}
					else
					{
						logger.LogDebug("  CppStandard {CppStandard} cannot use PCHUsage {PCHUsage}. Overriding to NoPCHs for {Name}", result.CppStandard, Rules.PCHUsage, Name);
						Rules.PCHUsage = ModuleRules.PCHUsageMode.NoPCHs;
					}
				}
				else if (Rules.PCHUsage == ModuleRules.PCHUsageMode.UseSharedPCHs)
				{
					logger.LogDebug("  CppStandard {CppStandard} cannot use PCHUsage {PCHUsage}. Overriding to NoPCHs for {Name}", result.CppStandard, Rules.PCHUsage, Name);
					Rules.PCHUsage = ModuleRules.PCHUsageMode.NoPCHs;
				}
			}

			// If the module overrides the C language version, override it on the compile environment
			if (Rules.CStandard != null)
			{
				result.CStandard = (CStandardVersion)Rules.CStandard;
			}

			// If the module overrides the x64 minimum arch, override it on the compile environment
			if (Rules.MinCpuArchX64 != null)
			{
				result.MinCpuArchX64 = (MinimumCpuArchitectureX64)Rules.MinCpuArchX64;
			}

			if (Rules.bMinCpuArchAPX != null)
			{
				result.MinCpuArchAPX = (bool)Rules.bMinCpuArchAPX;
			}

			// Set the macro used to check whether monolithic headers can be used
			if ((Rules.bTreatAsEngineModule || target.bWarnAboutMonolithicHeadersIncluded) && (Rules.IWYUSupport == IWYUSupport.None || !target.bEnforceIWYU))
			{
				result.Definitions.Add("SUPPRESS_MONOLITHIC_HEADER_WARNINGS=1");
			}

			// Add a macro for when we're compiling an engine module, to enable additional compiler diagnostics through code.
			result.Definitions.Add($"UE_IS_ENGINE_MODULE={(Rules.bTreatAsEngineModule || target.bWarnAboutMonolithicHeadersIncluded ? "1" : "0")}");

			if (!Rules.bTreatAsEngineModule)
			{
				result.Definitions.Add("UE_DEPRECATED_FORGAME=UE_DEPRECATED");
				result.Definitions.Add($"UE_DEPRECATED_FORENGINE={(Rules.Target.bDisableEngineDeprecations ? "UE_EMPTY_FUNCTION" : "UE_DEPRECATED")}");
			}

			result.Definitions.Add($"UE_VALIDATE_FORMAT_STRINGS={(Rules.bValidateFormatStrings ? "1" : "0")}");
			result.Definitions.Add($"UE_VALIDATE_INTERNAL_API={(Rules.bValidateInternalApi ? "1" : "0")}");
			result.Definitions.Add($"UE_VALIDATE_EXPERIMENTAL_API={(Rules.bValidateExperimentalApi ? "1" : "0")}");

			result.Definitions.AddRange(EngineIncludeOrderHelper.GetDeprecationDefines(Rules.IncludeOrderVersion));

			DirectoryReference? projectDirectory = target.ProjectFile?.Directory;

			// If module intermediate files are under the project folder we can set UE_PROJECT_NAME and friends.
			// This makes it possible to create modular builds where you don't have to provide the project name on cmd line
			if (projectDirectory != null && IntermediateDirectory.IsUnderDirectory(projectDirectory))
			{
				string projectName = target.ProjectFile!.GetFileNameWithoutExtension();
				result.Definitions.Add(String.Format("UE_PROJECT_NAME={0}", projectName));
				result.Definitions.Add(String.Format("UE_TARGET_NAME={0}", target.OriginalName));
			}

			// Add the module's public and private definitions.
			AddDefinitions(result.Definitions, PublicDefinitions);

			result.Definitions.AddRange(Rules.PrivateDefinitions);

			// The tests of a module tests target are the only low level test code in it
			if (Rules.IsTestModule && target.InnerTestTargetRules?.ModuleTestsTarget == true)
			{
				result.Definitions.RemoveAll(x => x is "WITH_LOW_LEVEL_TESTS=0" or "WITH_TESTS=0");
				result.Definitions.AddRange(["WITH_LOW_LEVEL_TESTS=1", "WITH_TESTS=1"]);
			}

			if (Rules.Name == "BuildSettings")
			{
				result.Definitions.Add(String.Format("UE_WITH_DEBUG_INFO={0}", baseCompileEnvironment.CreateDebugInfo ? "1" : "0"));

				StringBuilder sb = new();
				foreach ((uint id, DirectoryReference vfs, DirectoryReference local) in baseCompileEnvironment.RootPaths)
				{
					sb.Append(vfs.FullName.Replace("\\", "\\\\", StringComparison.Ordinal)).Append(';');
					sb.Append(local.FullName.Replace("\\", "\\\\", StringComparison.Ordinal)).Append(';');
				}
				result.Definitions.Add($"UE_VFS_PATHS=\"{sb}\"");

				if (target.BuildSettingsVariables.Count > 0)
				{
					sb.Clear();
					foreach ((string key, string value) in target.BuildSettingsVariables.OrderBy(kv => kv.Key))
					{
						if (key.Contains(';', StringComparison.Ordinal) || value.Contains(';', StringComparison.Ordinal))
						{
							throw new Exception("BuildSettingsDefinitions can't contain keys or values with character ';'");
						}

						sb.Append(key).Append(';').Append(value).Append(';');
					}

					result.Definitions.Add($"UE_BUILDSETTINGS_VARIABLES=\"{sb}\"");
				}
			}

			// Add the project definitions
			if (!Rules.bTreatAsEngineModule)
			{
				result.Definitions.AddRange(Rules.Target.ProjectDefinitions);
			}

			// Setup the compile environment for the module.
			SetupPrivateCompileEnvironment(result.UserIncludePaths, result.SystemIncludePaths, result.ModuleInterfacePaths, result.Definitions, result.AdditionalFrameworks, result.AutoRTFMExternalMappingFiles, result.AdditionalPrerequisites, Rules.bLegacyPublicIncludePaths, Rules.bLegacyParentIncludePaths);

			foreach (string forceIncludeFile in Rules.ForceIncludeFiles)
			{
				if (Path.IsPathFullyQualified(forceIncludeFile))
				{
					result.ForceIncludeFiles.Add(FileItem.GetItemByPath(forceIncludeFile));
				}
				else
				{
					FileReference? path = result.UserIncludePaths.Concat(result.SystemIncludePaths).Select(x => FileReference.Combine(x, forceIncludeFile)).FirstOrDefault(x => FileReference.Exists(x));
					if (path == null)
					{
						logger.LogWarning("Unable to resolve force include path '{Path}'. Please verify that it can be found in the include directories for module '{Module}'", forceIncludeFile, Name);
						continue;
					}
					result.ForceIncludeFiles.Add(FileItem.GetItemByFileReference(path));
				}
			}

			result.RootPaths.AddExtraPath(Rules.ExtraRootPath);

			// Inherit extra root paths from dependencies
			if (PrivateDependencyModules != null)
			{
				foreach (UEBuildModule dependent in PrivateDependencyModules)
				{
					result.RootPaths.AddExtraPath(dependent.Rules.ExtraRootPath);
				}
			}

			AddProjectRootPaths(result, result.AllIncludePath);

			return result;
		}

		/// <summary>
		/// Creates a compile environment for a shared PCH from a base environment based on the module settings.
		/// </summary>
		/// <param name="target">The target being built</param>
		/// <param name="baseCompileEnvironment">An existing environment to base the module compile environment on.</param>
		/// <returns>The new shared PCH compile environment.</returns>
		public CppCompileEnvironment CreateSharedPCHCompileEnvironment(UEBuildTarget target, CppCompileEnvironment baseCompileEnvironment)
		{
			CppCompileEnvironment compileEnvironment = new(baseCompileEnvironment);

			// Use the default optimization setting for
			compileEnvironment.OptimizeCode = ShouldEnableOptimization(ModuleRules.CodeOptimization.Default, UEBuildTarget.GetModuleConfiguration(target.Rules, Rules), Rules.bTreatAsEngineModule, Rules.bCodeCoverage);
			compileEnvironment.CodeCoverage = Rules.bCodeCoverage;
			compileEnvironment.TreatAsEngineModule = Rules.bTreatAsEngineModule;
			compileEnvironment.ValidateFormatStrings = Rules.bValidateFormatStrings;
			compileEnvironment.ValidateInternalApi = Rules.bValidateInternalApi;
			compileEnvironment.ValidateExperimentalApi = Rules.bValidateExperimentalApi;
			compileEnvironment.StaticAnalyzerExtensions = Rules.bStaticAnalyzerExtensions;
			compileEnvironment.AutoRTFMModuleDefaultsFile = AutoRTFMModuleDefaultsFile;

			// Override compile environment
			compileEnvironment.IsBuildingDLL = !target.ShouldCompileMonolithic();
			compileEnvironment.IsBuildingLibrary = false;

			// Use the target-level unity setting. It feeds the cache bucket hash so it must be deterministic -> per-module value depends on which module wins the race to create the shared pch instance.
			compileEnvironment.UseUnity = target.Rules.bUseUnityBuild || target.Rules.bForceUnityBuild;

			// Add a macro for when we're compiling an engine module, to enable additional compiler diagnostics through code.
			compileEnvironment.Definitions.Add($"UE_IS_ENGINE_MODULE={(Rules.bTreatAsEngineModule || Rules.Target.bWarnAboutMonolithicHeadersIncluded ? "1" : "0")}");

			if (!Rules.bTreatAsEngineModule)
			{
				compileEnvironment.Definitions.Add("UE_DEPRECATED_FORGAME=UE_DEPRECATED");
				compileEnvironment.Definitions.Add($"UE_DEPRECATED_FORENGINE={(Rules.Target.bDisableEngineDeprecations ? "UE_EMPTY_FUNCTION" : "UE_DEPRECATED")}");
			}

			compileEnvironment.Definitions.Add($"UE_VALIDATE_FORMAT_STRINGS={(Rules.bValidateFormatStrings ? "1" : "0")}");
			compileEnvironment.Definitions.Add($"UE_VALIDATE_INTERNAL_API={(Rules.bValidateInternalApi ? "1" : "0")}");
			compileEnvironment.Definitions.Add($"UE_VALIDATE_EXPERIMENTAL_API={(Rules.bValidateExperimentalApi ? "1" : "0")}");

			compileEnvironment.Definitions.AddRange(EngineIncludeOrderHelper.GetDeprecationDefines(Rules.IncludeOrderVersion));

			// Add the module's private definitions.
			compileEnvironment.Definitions.AddRange(PublicDefinitions);

			// Find all the modules that are part of the public compile environment for this module.
			Dictionary<UEBuildModule, bool> moduleToIncludePathsOnlyFlag = [];
			FindModulesInPublicCompileEnvironment(moduleToIncludePathsOnlyFlag);

			// Set up additional root paths
			AddProjectRootPaths(compileEnvironment, []);

			compileEnvironment.RootPaths.AddExtraPath(Rules.ExtraRootPath);

			// Now set up the compile environment for the modules in the original order that we encountered them
			foreach (UEBuildModule module in moduleToIncludePathsOnlyFlag.Keys)
			{
				module.AddModuleToCompileEnvironment(this, null, compileEnvironment.UserIncludePaths, compileEnvironment.SystemIncludePaths, compileEnvironment.ModuleInterfacePaths, compileEnvironment.Definitions, compileEnvironment.AdditionalFrameworks, compileEnvironment.AutoRTFMExternalMappingFiles, compileEnvironment.AdditionalPrerequisites, Rules.bLegacyPublicIncludePaths, Rules.bLegacyParentIncludePaths);
			}
			return compileEnvironment;
		}

		/// <summary>
		/// Similar with FindInputFiles but for test targets.
		/// If ExclusiveTestModuleNames is non-empty it will include tests exclusively from this list.
		/// </summary>
		/// <param name="platform">The platform the module is being built for</param>
		/// <param name="directoryToSourceFiles">Map of directory to source files inside it</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Set of source files that should be built for a test target.</returns>
		public InputFileCollection FindInputFilesTests(UnrealTargetPlatform platform, Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles, ILogger logger)
		{
			IReadOnlySet<string> excludedNames = UEBuildPlatform.GetBuildPlatform(platform).GetExcludedFolderNames();
			InputFileCollection inputFiles = new();

			_sourceDirectories = [];
			foreach (DirectoryItem dir in ModuleDirectories)
			{
				FindInputFilesFromDirectoryRecursiveTests(dir, excludedNames, _sourceDirectories, directoryToSourceFiles, inputFiles, logger);
			}

			return inputFiles;
		}

		/// <summary>
		/// Finds all the source files that should be built for this module
		/// </summary>
		/// <param name="platform">The platform the module is being built for</param>
		/// <param name="directoryToSourceFiles">Map of directory to source files inside it</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="includeTestFiles">Whether files in the module root's Tests/ folder are included in the file list</param>
		/// <returns>Set of source files that should be built</returns>
		public InputFileCollection FindInputFiles(UnrealTargetPlatform platform, Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles, ILogger logger, bool includeTestFiles = false)
		{
			IReadOnlySet<string> excludedNames = UEBuildPlatform.GetBuildPlatform(platform).GetExcludedFolderNames();

			InputFileCollection inputFiles = new();

			_sourceDirectories = [];
			foreach (DirectoryItem dir in ModuleDirectories)
			{
				FindInputFilesFromDirectoryRecursive(dir, excludedNames, _sourceDirectories, directoryToSourceFiles, inputFiles, logger, includeTestFiles);
			}

			return inputFiles;
		}

		/// <summary>
		/// Gets the files in a directory that a module source hash covers
		/// </summary>
		/// <param name="directory">Directory to search</param>
		/// <param name="includeSourceFiles">Whether the directory is searched for the module's input files, so its source files are covered</param>
		/// <param name="includeVerseFiles">Whether the directory is in the module's Verse folder, so its Verse files are covered</param>
		/// <returns>The files, sorted by name</returns>
		static FileItem[] GetSourceHashFiles(DirectoryItem directory, bool includeSourceFiles, bool includeVerseFiles)
		{
			// Hidden source files are skipped like UBT skips them when finding input files, but UHT reads hidden Verse files
			FileItem[] files = [.. directory.EnumerateFiles().Where(x =>
				(includeSourceFiles && s_sourceHashExtensions.Contains(x.Location.GetExtension()) && !x.Name.StartsWith('.')) ||
				(includeVerseFiles && (x.HasExtension(".verse") || x.HasExtension(".vmodule"))))];
			Array.Sort(files, (a, b) => String.CompareOrdinal(a.Name, b.Name));
			return files;
		}

		static readonly HashSet<string> s_noExcludedNames = [];

		/// <summary>
		/// Finds the files a module source hash covers, in the directories searched for the module's input files
		/// </summary>
		/// <param name="moduleDirectories">The module's directories</param>
		/// <param name="excludedNames">Directory names to skip, such as other platforms, except in a module's Verse folder</param>
		/// <param name="includeTestFiles">Whether the module's Tests folders are searched</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>The files in each directory searched</returns>
		public static Dictionary<DirectoryItem, FileItem[]> ScanSourceHashFiles(IEnumerable<DirectoryItem> moduleDirectories, IReadOnlySet<string> excludedNames, bool includeTestFiles, ILogger logger)
		{
			Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles = [];
			Dictionary<DirectoryItem, FileItem[]> directoryToVerseFiles = [];
			foreach (DirectoryItem dir in moduleDirectories)
			{
				FindInputFilesFromDirectoryRecursive(dir, excludedNames, [], directoryToSourceFiles, new InputFileCollection(), logger, includeTestFiles);

				// UHT and VNI read the whole Verse folder, other platforms' folders included; Verse files elsewhere, such as script templates, aren't inputs
				if (dir.TryGetDirectory("Verse", out DirectoryItem? verseDirectory))
				{
					FindInputFilesFromDirectoryRecursive(verseDirectory, s_noExcludedNames, [], directoryToVerseFiles, new InputFileCollection(), logger, true);
				}
			}
			return directoryToSourceFiles.Keys.Union(directoryToVerseFiles.Keys).ToDictionary(x => x, x => GetSourceHashFiles(x, directoryToSourceFiles.ContainsKey(x), directoryToVerseFiles.ContainsKey(x)));
		}

		/// <summary>
		/// Finds the files the module's source hash covers, and records the scan in the makefile so that adding or removing one regenerates it
		/// </summary>
		/// <param name="platform">The platform the module is being built for</param>
		/// <param name="graph">The action graph</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>The files, sorted by path</returns>
		List<FileItem> FindSourceHashFiles(UnrealTargetPlatform platform, IActionGraphBuilder graph, ILogger logger)
		{
			// Scanned with the test folder setting of the target the hash is compared with, not the one this target compiles with
			IReadOnlySet<string> excludedNames = UEBuildPlatform.GetBuildPlatform(platform).GetExcludedFolderNames();
			Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles = ScanSourceHashFiles(ModuleDirectories, excludedNames, SourceHashIncludesTestFiles, logger);
			graph.AddSourceHashScan(ModuleDirectories, SourceHashIncludesTestFiles, directoryToSourceFiles);

			List<FileItem> sourceFiles = [.. directoryToSourceFiles.Values.SelectMany(x => x)];
			sourceFiles.Sort((a, b) => String.CompareOrdinal(a.FullName, b.FullName));
			return sourceFiles;
		}

		/// <summary>
		/// Finds all the source files that should be built for this module when using test mode
		/// </summary>
		/// <param name="baseDirectory">Directory to search from</param>
		/// <param name="excludedNames">Set of excluded directory names (eg. other platforms)</param>
		/// <param name="sourceDirectories">Set of all non-empty source directories.</param>
		/// <param name="directoryToSourceFiles">Map from directory to source files inside it</param>
		/// <param name="inputFiles">Collection of source files, categorized by type</param>
		/// <param name="logger">Logger for output</param>
		public void FindInputFilesFromDirectoryRecursiveTests(DirectoryItem baseDirectory, IReadOnlySet<string> excludedNames, HashSet<DirectoryReference> sourceDirectories, Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles, InputFileCollection inputFiles, ILogger logger)
		{
			bool ignoreFileFound;
			FileItem[] sourceFiles = FindInputFilesFromDirectory(baseDirectory, inputFiles, out ignoreFileFound, logger);

			if (ignoreFileFound)
			{
				return;
			}

			foreach (DirectoryItem subDirectory in baseDirectory.EnumerateDirectories())
			{
				if (excludedNames.Contains(subDirectory.Name))
				{
					continue;
				}

				if (subDirectory.Name == "Tests" && Rules.Target.ExclusiveTestModuleNames.Count > 0 && IsModuleDirectory(subDirectory.GetParentDirectoryItem()))
				{
					// If it's one of the selected test module names, make sure to include them exclusively
					if (!Rules.Target.ExclusiveTestModuleNames.Any(stm => subDirectory.FullName.EndsWith($"{Path.DirectorySeparatorChar}{stm}{Path.DirectorySeparatorChar}Tests", StringComparison.Ordinal)))
					{
						continue;
					}
					else
					{
						FindInputFilesFromDirectoryRecursiveTests(subDirectory, excludedNames, sourceDirectories, directoryToSourceFiles, inputFiles, logger);
					}
				}
				else
				{
					FindInputFilesFromDirectoryRecursiveTests(subDirectory, excludedNames, sourceDirectories, directoryToSourceFiles, inputFiles, logger);
				}
			}

			if (sourceFiles.Length > 0)
			{
				sourceDirectories.Add(baseDirectory.Location);
			}
			directoryToSourceFiles.Add(baseDirectory, sourceFiles);
		}

		private static bool IsModuleDirectory(DirectoryItem? inDirectory)
		{
			if (inDirectory == null)
			{
				return false;
			}
			return Directory.GetFiles(inDirectory.FullName, "*.Build.cs").Length > 0;
		}

		private static bool IsInTestsDirectory(FileItem file, DirectoryReference[] testsDirectories)
		{
			foreach (DirectoryReference testsDirectory in testsDirectories)
			{
				if (file.Location.IsUnderDirectory(testsDirectory))
				{
					return true;
				}
			}
			return false;
		}

		private bool IsGeneratedFromTestHeader(FileItem generatedFile, HashSet<string> testHeaderNames)
		{
			return generatedFile.Location.Directory == GeneratedCodeDirectoryUHT
				&& generatedFile.Name.EndsWith(".gen.cpp", StringComparison.Ordinal)
				&& testHeaderNames.Contains(generatedFile.Name.Substring(0, generatedFile.Name.Length - ".gen.cpp".Length));
		}

		/// <summary>
		/// Finds all the source files that should be built for this module
		/// </summary>
		/// <param name="baseDirectory">Directory to search from</param>
		/// <param name="excludedNames">Set of excluded directory names (eg. other platforms)</param>
		/// <param name="sourceDirectories">Set of all non-empty source directories.</param>
		/// <param name="directoryToSourceFiles">Map from directory to source files inside it</param>
		/// <param name="inputFiles">Collection of source files, categorized by type</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="includeTestFiles">Whether the "Tests" folder is included or not.</param>
		static void FindInputFilesFromDirectoryRecursive(DirectoryItem baseDirectory, IReadOnlySet<string> excludedNames, HashSet<DirectoryReference> sourceDirectories, Dictionary<DirectoryItem, FileItem[]> directoryToSourceFiles, InputFileCollection inputFiles, ILogger logger, bool includeTestFiles = false)
		{
			bool ignoreFileFound;
			FileItem[] sourceFiles = FindInputFilesFromDirectory(baseDirectory, inputFiles, out ignoreFileFound, logger);

			if (ignoreFileFound)
			{
				return;
			}

			foreach (DirectoryItem subDirectory in baseDirectory.EnumerateDirectories())
			{
				// Skip Tests folder, only on first level encountered
				if (!includeTestFiles && subDirectory.Name == "Tests")
				{
					continue;
				}

				if (!excludedNames.Contains(subDirectory.Name))
				{
					FindInputFilesFromDirectoryRecursive(subDirectory, excludedNames, sourceDirectories, directoryToSourceFiles, inputFiles, logger, true);
				}
			}

			if (sourceFiles.Length > 0)
			{
				sourceDirectories.Add(baseDirectory.Location);
			}
			directoryToSourceFiles.Add(baseDirectory, sourceFiles);
		}

		// List of known extensions that are checked in FindInputFilesFromDirectory, so we can log out only if a hidden file
		// is skipped, only if it has an extension that would normally be compiled
		static readonly string[] s_knownInputFileExtensions =
		[
			".h", ".isph",
			".cpp", ".cxx", ".ixx", ".c", ".cc",
			".m", ".mm", ".swift",
			".rc", ".ispc",
			".proto",
		];

		// Extensions covered by module source hashes: every compiled input, plus included-only files that change behavior too. Verse files are
		// covered separately, in the module's Verse folder. Declared after s_knownInputFileExtensions, which static initialization reads in
		// declaration order.
		static readonly HashSet<string> s_sourceHashExtensions = new([.. s_knownInputFileExtensions, ".hpp", ".hh", ".hxx", ".inl", ".inc", ".rc2"], StringComparer.OrdinalIgnoreCase);

		/// <summary>
		/// Finds the input files that should be built for this module, from a given directory
		/// </summary>
		/// <param name="baseDirectory"></param>
		/// <param name="inputFiles"></param>
		/// <param name="ignoreFileFound"></param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Array of source files</returns>
		static FileItem[] FindInputFilesFromDirectory(DirectoryItem baseDirectory, InputFileCollection inputFiles, out bool ignoreFileFound, ILogger logger)
		{
			ignoreFileFound = false;
			List<FileItem> sourceFiles = [];
			foreach (FileItem inputFile in baseDirectory.EnumerateFiles())
			{
				if (inputFile.Name == ".ubtignore")
				{
					ignoreFileFound = true;
				}
				// some text editors will leave temp files that start with . next to a, say, .cpp file, and we do not want to compile them,
				// but skip files like .DS_Store that don't have an extension (so, no more .'s after the first)
				else if (inputFile.Name.StartsWith('.') && inputFile.Name.IndexOf('.', 1) != -1)
				{
					if (s_knownInputFileExtensions.Contains(inputFile.Location.GetExtension()))
					{
						logger.LogInformation("Hidden file '{HiddenFile}' found, skipping.", inputFile.FullName);
					}
				}
				else if (inputFile.HasExtension(".h"))
				{
					inputFiles.HeaderFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".isph"))
				{
					inputFiles.ISPCHeaderFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".cpp"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.CPPFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".ixx"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.IXXFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".c"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.CFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".cc"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.CCFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".cxx"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.CXXFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".m"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.MFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".mm"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.MMFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".swift"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.SwiftFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".rc"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.RCFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".ispc"))
				{
					sourceFiles.Add(inputFile);
					inputFiles.ISPCFiles.Add(inputFile);
				}
				else if (inputFile.HasExtension(".proto"))
				{
					inputFiles.ProtoFiles.Add(inputFile);
				}
				// if you add any extension checks here, make sure to update KnownInputFileExtensions
			}
			return [.. sourceFiles];
		}

		public static List<string> GenerateHeaderCpp(string headerName, string includeFileString)
		{
			headerName = headerName.Substring(0, headerName.Length - 2).Replace(".", "_", StringComparison.Ordinal).Replace("-", "_", StringComparison.Ordinal);

			List<string> generatedHeaderCppContents =
			[
				"// This file is automatically generated at compile-time to include a user created header file.",
				"#define UE_DIRECT_HEADER_COMPILE 1",
				$"#define __COMPILING_{headerName}",
				$"#include \"{includeFileString.Replace('\\', '/')}\" // IWYU pragma: associated",
			];
			return generatedHeaderCppContents;
		}

		/// <summary>
		/// Gets a set of source files for the given directory. Used to detect when the makefile is out of date.
		/// </summary>
		/// <param name="directory"></param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Array of source files</returns>
		public static FileItem[] GetSourceFiles(DirectoryItem directory, ILogger logger)
		{
			bool ignoreFileFound;
			FileItem[] files = FindInputFilesFromDirectory(directory, new InputFileCollection(), out ignoreFileFound, logger);
			if (ignoreFileFound)
			{
				return [];
			}
			return files;
		}

		/// <summary>
		/// Gets a set of source files and headers for the given directory. Used to detect when the makefile is out of date due to a new directory
		/// </summary>
		/// <param name="directory"></param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Array of source files and headers</returns>
		public static FileItem[] GetSourceFilesAndHeaders(DirectoryItem directory, ILogger logger)
		{
			bool ignoreFileFound;
			InputFileCollection inputFiles = new();
			List<FileItem> files = [.. FindInputFilesFromDirectory(directory, inputFiles, out ignoreFileFound, logger)];
			if (ignoreFileFound)
			{
				return [];
			}
			files.AddRange(inputFiles.HeaderFiles);
			return [.. files];
		}

		/// <summary>
		/// Checks a given directory path whether it exists and if it contains any Verse source files
		/// </summary>
		public static bool IsValidVerseDirectory(DirectoryReference maybeVerseDirectory)
		{
			if (!DirectoryReference.Exists(maybeVerseDirectory))
			{
				return false;
			}

			// The one-file-per-actor/object folders of a Content directory can hold very large trees that never contain Verse source,
			// so skip them rather than searching them
			if (String.Equals(maybeVerseDirectory.GetDirectoryName(), "Content", StringComparison.OrdinalIgnoreCase))
			{
				if (ContainsVerseFileInternal(maybeVerseDirectory.FullName, SearchOption.TopDirectoryOnly))
				{
					return true;
				}

				foreach (string subDirectoryPath in Directory.EnumerateDirectories(maybeVerseDirectory.FullName))
				{
					string subDirectoryName = Path.GetFileName(subDirectoryPath);
					if (String.Equals(subDirectoryName, "__ExternalActors__", StringComparison.OrdinalIgnoreCase) ||
						String.Equals(subDirectoryName, "__ExternalObjects__", StringComparison.OrdinalIgnoreCase))
					{
						continue;
					}

					if (ContainsVerseFileInternal(subDirectoryPath, SearchOption.AllDirectories))
					{
						return true;
					}
				}

				return false;
			}

			return ContainsVerseFileInternal(maybeVerseDirectory.FullName, SearchOption.AllDirectories);
		}

		/// <summary>
		/// Checks whether a directory contains any Verse source files
		/// </summary>
		private static bool ContainsVerseFileInternal(string directoryPath, SearchOption searchOption)
		{
			foreach (string filePath in Directory.EnumerateFiles(directoryPath, "*.v*", searchOption))
			{
				if (filePath.EndsWith(".verse", System.StringComparison.Ordinal) || filePath.EndsWith(".vmodule", System.StringComparison.Ordinal))
				{
					return true;
				}
			}

			return false;
		}
		

		/// <summary>
		/// Checks a given directory path whether it exists and if it contains any Proto source files
		/// </summary>
		public static bool IsValidProtoDirectory(DirectoryReference maybeProtoDirectory)
		{
			if (!DirectoryReference.Exists(maybeProtoDirectory))
			{
				return false;
			}

			return Directory.EnumerateFiles(maybeProtoDirectory.FullName, "*.proto", SearchOption.AllDirectories).Any();
		}
	}
}
