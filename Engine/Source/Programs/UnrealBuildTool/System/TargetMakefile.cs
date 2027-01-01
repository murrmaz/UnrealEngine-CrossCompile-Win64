// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.Reflection;
using System.Runtime.InteropServices;
using EpicGames.Core;
using EpicGames.UHT.Utils;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	class TargetMakefileSourceFileInfo
	{
		public FileItem? SourceFileItem;

		/// <summary>
		/// Hash of all the gen.cpp files being inlined in this source file
		/// </summary>
		public int InlineGenCppHash = 0;

		/// <summary>
		/// Hash of the first include directive in this source file
		/// </summary>
		public int FirstIncludeHash = 0;

		public TargetMakefileSourceFileInfo(FileItem fileItem)
		{
			SourceFileItem = fileItem;
		}

		public TargetMakefileSourceFileInfo(BinaryArchiveReader reader)
		{
			SourceFileItem = reader.ReadFileItem();
			InlineGenCppHash = reader.ReadInt();
			FirstIncludeHash = reader.ReadInt();
		}

		public void Write(BinaryArchiveWriter writer)
		{
			writer.WriteFileItem(SourceFileItem);
			writer.WriteInt(InlineGenCppHash);
			writer.WriteInt(FirstIncludeHash);
		}

		/// <summary>
		/// Helper function to calculate a hash for the passed in inline gen.cpp file names
		/// </summary>
		/// <param name="inlinedGenCppNames">Gen.cpp file names</param>
		/// <returns>Hash of file names</returns>
		public static int CalculateInlineGenCppHash(IEnumerable<string> inlinedGenCppNames)
		{
			int inlineHash = 0;
			foreach (string fileName in inlinedGenCppNames)
			{
				inlineHash += CalculateNameHash(fileName);
			}
			return inlineHash;
		}

		/// <summary>
		/// Helper function to calculate a hash for the text of a source file's first include directive
		/// </summary>
		/// <param name="firstInclude">Text of the first include directive, or null if there is none</param>
		/// <returns>Hash of the text</returns>
		public static int CalculateFirstIncludeHash(string? firstInclude) => CalculateNameHash(firstInclude);

		/// <summary>
		/// Hash that stays the same between runs, unlike String.GetHashCode
		/// </summary>
		static int CalculateNameHash(string? name)
		{
			int result = 0;
			if (name != null)
			{
				for (int idx = 0; idx < name.Length; idx++)
				{
					result = (result * 13) + name[idx];
				}
			}
			return result;
		}
	}

	/// <summary>
	/// A scan for the files a module source hash covers, repeated to check that no such file has been added or removed since
	/// </summary>
	class TargetMakefileSourceHashScan
	{
		/// <summary>
		/// The module's directories that were scanned
		/// </summary>
		public DirectoryItem[] ModuleDirectories;

		/// <summary>
		/// Whether the module's Tests folders were scanned
		/// </summary>
		public bool IncludeTestFiles;

		/// <summary>
		/// The files found in each directory searched
		/// </summary>
		public Dictionary<DirectoryItem, FileItem[]> DirectoryToSourceHashFiles;

		public TargetMakefileSourceHashScan(DirectoryItem[] moduleDirectories, bool includeTestFiles, Dictionary<DirectoryItem, FileItem[]> directoryToSourceHashFiles)
		{
			ModuleDirectories = moduleDirectories;
			IncludeTestFiles = includeTestFiles;
			DirectoryToSourceHashFiles = directoryToSourceHashFiles;
		}

		public TargetMakefileSourceHashScan(BinaryArchiveReader reader)
		{
			ModuleDirectories = reader.ReadArray(() => reader.ReadDirectoryItem()!)!;
			IncludeTestFiles = reader.ReadBool();
			DirectoryToSourceHashFiles = reader.ReadDictionary(() => reader.ReadDirectoryItem()!, () => reader.ReadArray(() => reader.ReadFileItem()!))!;
		}

		public void Write(BinaryArchiveWriter writer)
		{
			writer.WriteArray(ModuleDirectories, x => writer.WriteDirectoryItem(x));
			writer.WriteBool(IncludeTestFiles);
			writer.WriteDictionary(DirectoryToSourceHashFiles, k => writer.WriteDirectoryItem(k), v => writer.WriteArray(v, e => writer.WriteFileItem(e)));
		}

		/// <summary>
		/// Repeats the scan and checks that it finds the same directories and files
		/// </summary>
		/// <param name="excludedFolderNames">Directory names to skip, such as other platforms</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if nothing was added or removed</returns>
		public bool IsUpToDate(IReadOnlySet<string> excludedFolderNames, ILogger logger)
		{
			Dictionary<DirectoryItem, FileItem[]> current = UEBuildModuleCPP.ScanSourceHashFiles(ModuleDirectories, excludedFolderNames, IncludeTestFiles, logger);
			return current.Count == DirectoryToSourceHashFiles.Count
				&& current.All(x => DirectoryToSourceHashFiles.TryGetValue(x.Key, out FileItem[]? files) && files.SequenceEqual(x.Value));
		}
	}

	class TargetMakefileBuilder : IActionGraphBuilder
	{
		private readonly ILogger _logger;
		public TargetMakefile Makefile { get; }

		public FileHashCache FileHashCache { get; }

		private readonly ConcurrentBag<Task> _writeTasks = [];

		public TargetMakefileBuilder(TargetMakefile inMakefile, FileHashCache fileHashCache, ILogger inLogger)
		{
			_logger = inLogger;
			FileHashCache = fileHashCache;
			Makefile = inMakefile;
		}

		/// <inheritdoc/>
		public void AddAction(IExternalAction action)
		{
			lock (Makefile.Actions)
			{
				Makefile.Actions.Add(action);
			}
		}

		/// <inheritdoc/>
		public void CreateIntermediateTextFile(FileItem fileItem, string contents, bool allowAsync = true)
		{
			AddInternalDependency(fileItem);

			Task task = FileHashCache.WriteFileIfChangedAsync(fileItem, contents, _logger, allowAsync);
			if (!task.IsCompletedSuccessfully)
			{
				_writeTasks.Add(task);
			}
		}

		/// <inheritdoc/>
		public void CreateIntermediateTextFile(FileItem fileItem, IEnumerable<string> contentLines, bool allowAsync = true)
		{
			AddInternalDependency(fileItem);

			Task task = FileHashCache.WriteFileIfChangedAsync(fileItem, contentLines, _logger, allowAsync);
			if (!task.IsCompletedSuccessfully)
			{
				_writeTasks.Add(task);
			}
		}

		/// <inheritdoc/>
		public void AddSourceDir(DirectoryItem sourceDir)
		{
			lock (Makefile.SourceDirectories)
			{
				Makefile.SourceDirectories.Add(sourceDir);
			}
		}

		/// <inheritdoc/>
		public void AddSourceFiles(DirectoryItem sourceDir, FileItem[] sourceFiles)
		{
			lock (Makefile.DirectoryToSourceFiles)
			{
				Makefile.DirectoryToSourceFiles[sourceDir] = [.. sourceFiles.Select(fi => new TargetMakefileSourceFileInfo(fi))];
			}
		}

		/// <inheritdoc/>
		public void AddSourceHashScan(DirectoryItem[] moduleDirectories, bool includeTestFiles, Dictionary<DirectoryItem, FileItem[]> directoryToSourceHashFiles)
		{
			lock (Makefile.SourceHashScans)
			{
				Makefile.SourceHashScans.Add(new TargetMakefileSourceHashScan(moduleDirectories, includeTestFiles, directoryToSourceHashFiles));
			}
		}

		/// <inheritdoc/>
		public virtual void AddHeaderFiles(FileItem[] headerFiles)
		{
			lock (Makefile.HeaderFiles)
			{
				Makefile.HeaderFiles.UnionWith(headerFiles);
			}
		}

		/// <inheritdoc/>
		public void AddDiagnostic(string message)
		{
			lock (Makefile.Diagnostics)
			{
				if (!Makefile.Diagnostics.Contains(message))
				{
					Makefile.Diagnostics.Add(message);
				}
			}
		}

		/// <inheritdoc/>
		public void AddFileToWorkingSet(FileItem file)
		{
			lock (Makefile.WorkingSet)
			{
				Makefile.WorkingSet.Add(file);
			}
		}

		/// <inheritdoc/>
		public void AddCandidateForWorkingSet(FileItem file)
		{
			lock (Makefile.CandidatesForWorkingSet)
			{
				Makefile.CandidatesForWorkingSet.Add(file);
			}
		}

		/// <inheritdoc/>
		public void SetOutputItemsForModule(string moduleName, FileItem[] outputItems)
		{
			lock (Makefile.ModuleNameToOutputItems)
			{
				Makefile.ModuleNameToOutputItems[moduleName] = outputItems;
			}
		}

		public void AddOutputFiles(IEnumerable<FileItem> outputFiles)
		{
			lock (Makefile.OutputItems)
			{
				Makefile.OutputItems.AddRange(outputFiles);
			}
		}

		public void AddInternalDependency(FileItem dependency)
		{
			lock (Makefile.InternalDependencies)
			{
				Makefile.InternalDependencies.Add(dependency);
			}
		}

		internal void WaitOnWriteTasks()
		{
			Task.WaitAll([.. _writeTasks]);
		}
	}

	/// <summary>
	/// Cached list of actions that need to be executed to build a target, along with the information needed to determine whether they are valid.
	/// </summary>
	class TargetMakefile
	{
		/// <summary>
		/// The version number to write
		/// </summary>
		public const int CurrentVersion = 50;

		/// <summary>
		/// The time at which the makefile was created
		/// </summary>
		public DateTime CreateTimeUtc;

		/// <summary>
		/// The time at which the makefile was modified
		/// </summary>
		public DateTime ModifiedTimeUtc;

		/// <summary>
		/// Additional diagnostic output to print before building this target (toolchain version, etc...)
		/// </summary>
		public List<string> Diagnostics;

		/// <summary>
		/// Any additional information about the build environment which the platform can use to invalidate the makefile
		/// </summary>
		public string ExternalMetadata;

		/// <summary>
		/// The main executable output by this target
		/// </summary>
		public FileReference ExecutableFile;

		/// <summary>
		/// Path to the receipt file for this target
		/// </summary>
		public FileReference ReceiptFile;

		/// <summary>
		/// The project intermediate directory
		/// </summary>
		public DirectoryReference ProjectIntermediateDirectory;

		/// <summary>
		/// The project intermediate directory without architecture info
		/// </summary>
		public DirectoryReference ProjectIntermediateDirectoryNoArch;

		/// <summary>
		/// The root of the engine tree the makefile was created in
		/// </summary>
		public DirectoryReference RootDirectory;

		/// <summary>
		/// The project the makefile was created for
		/// </summary>
		public FileReference? ProjectFile;

		/// <summary>
		/// Type of the target
		/// </summary>
		public TargetType TargetType;

		/// <summary>
		/// Is test target?
		/// </summary>
		public bool IsTestTarget;

		/// <summary>
		/// Whether the target was created in project-generation mode
		/// </summary>
		public bool GenerateProjectFiles { get; set; }

		/// <summary>
		/// Map of config file keys to values. Makefile will be invalidated if any of these change.
		/// </summary>
		public ConfigValueTracker ConfigValueTracker;

		/// <summary>
		/// Whether the target should be deployed after being built
		/// </summary>
		public bool DeployAfterCompile;

		/// <summary>
		/// Collection of all located UBT C# plugins regardless of if they are in an enabled plugin (project file)
		/// </summary>
		public FileReference[]? UbtPlugins;

		/// <summary>
		/// Collection of UBT C# plugins contained in enabled plugins (project file)
		/// </summary>
		public FileReference[]? EnabledUbtPlugins;

		/// <summary>
		/// Collection of UHT C# plugins contained in enabled plugins (target assembly file)
		/// </summary>
		public FileReference[]? EnabledUhtPlugins;

		/// <summary>
		/// The array of command-line arguments. The makefile will be invalidated whenever these change.
		/// </summary>
		public string[]? AdditionalArguments;

		/// <summary>
		/// The array of command-line arguments passed to UnrealHeaderTool.
		/// </summary>
		public string[]? UHTAdditionalArguments;

		/// <summary>
		/// Scripts which should be run before building anything
		/// </summary>
		public FileReference[] PreBuildScripts = [];

		/// <summary>
		/// Targets which should be build before building anything
		/// </summary>
		public TargetInfo[] PreBuildTargets = [];

		/// <summary>
		/// LogEvents captured during makefile creation
		/// </summary>
		public LogEvent[] LogEvents;

		/// <summary>
		/// Source files with a problem reported at error level while creating the makefile, such as a first include that isn't the matching
		/// header. Building fails while this is not empty.
		/// </summary>
		public HashSet<FileItem> SourceValidationErrorFiles = [];

		/// <summary>
		/// Every action in the action graph
		/// </summary>
		public List<IExternalAction> Actions;

		/// <summary>
		/// Environment variables that we'll need in order to invoke the platform's compiler and linker
		/// </summary>
		// @todo ubtmake: Really we want to allow a different set of environment variables for every Action.  This would allow for targets on multiple platforms to be built in a single assembling phase.  We'd only have unique variables for each platform that has actions, so we'd want to make sure we only store the minimum set.
		public readonly List<Tuple<string, string>> EnvironmentVariables = [];

		/// <summary>
		/// The final output items for all target
		/// </summary>
		public List<FileItem> OutputItems;

		/// <summary>
		/// Maps module names to output items
		/// </summary>
		public Dictionary<string, FileItem[]> ModuleNameToOutputItems;

		/// <summary>
		/// List of game module names, for hot-reload
		/// </summary>
		public HashSet<string> HotReloadModuleNames;

		/// <summary>
		/// List of all source directories
		/// </summary>
		public List<DirectoryItem> SourceDirectories;

		/// <summary>
		/// Set of all source directories. Any files being added or removed from these directories will invalidate the makefile.
		/// </summary>
		public Dictionary<DirectoryItem, TargetMakefileSourceFileInfo[]> DirectoryToSourceFiles;

		/// <summary>
		/// Scans for the files covered by module source hashes. Any of these files being added or removed will invalidate the makefile.
		/// </summary>
		public List<TargetMakefileSourceHashScan> SourceHashScans;

		/// <summary>
		/// The profiles in each PGO directory that was searched. Any profile being added, removed or modified will invalidate the makefile.
		/// </summary>
		public List<TargetMakefilePGOProfiles> PGOProfiles;

		/// <summary>
		/// Set of all known header files, changes will not invalidate the makefile but are used to determine if a header is included in the target.
		/// </summary>
		public HashSet<FileItem> HeaderFiles;

		/// <summary>
		/// The set of source files that UnrealBuildTool determined to be part of the programmer's "working set". Used for adaptive non-unity builds.
		/// </summary>
		public HashSet<FileItem> WorkingSet = [];

		/// <summary>
		/// Set of files which are currently not part of the working set, but could be.
		/// </summary>
		public HashSet<FileItem> CandidatesForWorkingSet = [];

		/// <summary>
		/// Maps each target to a list of UObject module info structures
		/// </summary>
		public List<UHTModuleInfo> UObjectModules;

		/// <summary>
		/// Used to map names of modules to their .Build.cs filename
		/// </summary>
		public List<UHTModuleHeaderInfo> UObjectModuleHeaders = [];

		/// <summary>
		/// Target-wide settings for UHT that should not be in UHTModuleInfo
		/// </summary>
		public UHTTargetSettings UHTTargetSettings = new();

		/// <summary>
		/// All build modules containing Verse code
		/// </summary>
		public List<VNIModuleInfo> VNIModules;

		/// <summary>
		/// If Verse should use the BPVM backend
		/// </summary>
		public bool UseVerseBPVM = true;

		/// <summary>
		/// List of all plugin names. The makefile will be considered invalid if any of these changes, or new plugins are added.
		/// </summary>
		public HashSet<FileItem> PluginFiles;

		/// <summary>
		/// Set of external (ie. user-owned) files which will cause the makefile to be invalidated if modified after
		/// </summary>
		public HashSet<FileItem> ExternalDependencies;

		/// <summary>
		/// Set of internal (eg. response files, unity files) which will cause the makefile to be invalidated if modified.
		/// </summary>
		public HashSet<FileItem> InternalDependencies;

		/// <summary>
		/// Collection of available Platform SDK info which will cause the makefile to be invalidated if modified.
		/// </summary>
		public Dictionary<string, string> PlatformSDKInfo;

		/// <summary>
		/// Set of paths that are disallowed to be transferred with UBA to remote machines
		/// </summary>
		public HashSet<DirectoryItem> UbaDisallowedPaths;

		/// <summary>
		/// Binary directories that can be used in place of a host architecture directory, to allow for using UBA helpers of a different architecture or operating system
		/// </summary>
		public HashSet<EpicGames.UBA.CrossArchitecturePath> UbaCrossArchitecturePaths;

		/// <summary>
		/// Set of path hashes that are registered with UBA, to prevent needing to individually hash each file
		/// </summary>
		public Dictionary<DirectoryItem, string> UbaPathHashes;

		/// <summary>
		/// TargetRules-set memory estimate per action. Used to control the number of parallel actions that are spawned.
		/// </summary>
		public double MemoryPerActionGB = 0.0;

		/// <summary>
		/// Enumerable of all source and header files tracked by this makefile.
		/// </summary>
		public IEnumerable<FileItem> SourceAndHeaderFiles
		{
			get
			{
				foreach (KeyValuePair<DirectoryItem, TargetMakefileSourceFileInfo[]> item in DirectoryToSourceFiles)
				{
					foreach (TargetMakefileSourceFileInfo file in item.Value.Where(x => x.SourceFileItem != null))
					{
						yield return file.SourceFileItem!;
					}
				}

				foreach (FileItem file in HeaderFiles)
				{
					yield return file;
				}
			}
		}

		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="externalMetadata">External build metadata from the platform</param>
		/// <param name="executableFile">Path to the executable or primary output binary for this target</param>
		/// <param name="receiptFile">Path to the receipt file</param>
		/// <param name="projectIntermediateDirectory">Path to the project intermediate directory</param>
		/// <param name="projectIntermediateDirectoryNoArch">Path to the project intermediate directory</param>
		/// <param name="targetType">The type of target</param>
		/// <param name="configValueTracker">Set of dependencies on config files</param>
		/// <param name="deployAfterCompile">Whether to deploy the target after compiling</param>
		/// <param name="ubtPlugins">Collection of UBT plugins</param>
		/// <param name="enabledUbtPlugins">Collection of UBT plugins</param>
		/// <param name="enabledUhtPlugins">Collection of UBT plugins for UHT</param>
		public TargetMakefile(string externalMetadata, FileReference executableFile, FileReference receiptFile,
			DirectoryReference projectIntermediateDirectory, DirectoryReference projectIntermediateDirectoryNoArch,
			TargetType targetType, ConfigValueTracker configValueTracker, bool deployAfterCompile,
			FileReference[]? ubtPlugins, FileReference[]? enabledUbtPlugins, FileReference[]? enabledUhtPlugins)
		{
			CreateTimeUtc = UnrealBuildTool.StartTimeUtc;
			ModifiedTimeUtc = CreateTimeUtc;
			Diagnostics = [];
			ExternalMetadata = externalMetadata;
			ExecutableFile = executableFile;
			ReceiptFile = receiptFile;
			ProjectIntermediateDirectory = projectIntermediateDirectory;
			ProjectIntermediateDirectoryNoArch = projectIntermediateDirectoryNoArch;
			RootDirectory = Unreal.RootDirectory;
			TargetType = targetType;
			ConfigValueTracker = configValueTracker;
			DeployAfterCompile = deployAfterCompile;
			UbtPlugins = ubtPlugins;
			EnabledUbtPlugins = enabledUbtPlugins;
			EnabledUhtPlugins = enabledUhtPlugins;
			LogEvents = [];
			Actions = [];
			OutputItems = [];
			ModuleNameToOutputItems = new Dictionary<string, FileItem[]>(StringComparer.OrdinalIgnoreCase);
			HotReloadModuleNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
			SourceDirectories = [];
			DirectoryToSourceFiles = [];
			SourceHashScans = [];
			PGOProfiles = [];
			HeaderFiles = [];
			WorkingSet = [];
			CandidatesForWorkingSet = [];
			UObjectModules = [];
			UObjectModuleHeaders = [];
			VNIModules = [];
			PluginFiles = [];
			ExternalDependencies = [];
			InternalDependencies = [];
			PlatformSDKInfo = [];

			UbaDisallowedPaths = [.. EpicGames.UBA.Utils.DisallowedPaths.Select(DirectoryItem.GetItemByDirectoryReference)];
			UbaCrossArchitecturePaths = [.. EpicGames.UBA.Utils.CrossArchitecturePaths];
			UbaPathHashes = new(EpicGames.UBA.Utils.PathHashes.Select(x => new KeyValuePair<DirectoryItem, string>(DirectoryItem.GetItemByDirectoryReference(x.Key), x.Value)));

			RegisterUBAHandlers();
		}

		/// <summary>
		/// Constructor. Reads a makefile from disk.
		/// </summary>
		/// <param name="reader">The archive to read from</param>
		/// <param name="lastWriteTimeUtc">Last modified time for the makefile</param>
		public TargetMakefile(BinaryArchiveReader reader, DateTime lastWriteTimeUtc)
		{
			CreateTimeUtc = new DateTime(reader.ReadLong(), DateTimeKind.Utc);
			ModifiedTimeUtc = lastWriteTimeUtc;
			Diagnostics = reader.ReadList(() => reader.ReadString())!;
			ExternalMetadata = reader.ReadString()!;
			ExecutableFile = reader.ReadFileReference();
			ReceiptFile = reader.ReadFileReference();
			ProjectIntermediateDirectory = reader.ReadDirectoryReferenceNotNull();
			ProjectIntermediateDirectoryNoArch = reader.ReadDirectoryReferenceNotNull();
			RootDirectory = reader.ReadDirectoryReferenceNotNull();
			ProjectFile = reader.ReadFileReferenceOrNull();
			TargetType = (TargetType)reader.ReadInt();
			IsTestTarget = reader.ReadBool();
			GenerateProjectFiles = reader.ReadBool();
			ConfigValueTracker = new ConfigValueTracker(reader);
			DeployAfterCompile = reader.ReadBool();
			UbtPlugins = reader.ReadArray(() => reader.ReadFileReference())!;
			EnabledUbtPlugins = reader.ReadArray(() => reader.ReadFileReference())!;
			EnabledUhtPlugins = reader.ReadArray(() => reader.ReadFileReference())!;
			AdditionalArguments = reader.ReadArray(() => reader.ReadString())!;
			UHTAdditionalArguments = reader.ReadArray(() => reader.ReadString())!;
			PreBuildScripts = reader.ReadArray(() => reader.ReadFileReference())!;
			PreBuildTargets = reader.ReadArray(() => new TargetInfo(reader))!;
			LogEvents = reader.ReadArray(() => reader.ReadLogEvent())!;
			SourceValidationErrorFiles = reader.ReadHashSet(() => reader.ReadFileItem())!;
			Actions = reader.ReadList(() => reader.ReadAction())!;
			EnvironmentVariables = reader.ReadList(() => Tuple.Create(reader.ReadString(), reader.ReadString()))!;
			OutputItems = reader.ReadList(() => reader.ReadFileItem())!;
			ModuleNameToOutputItems = reader.ReadDictionary(() => reader.ReadString()!, () => reader.ReadObjectReference(() => reader.ReadArray(() => reader.ReadFileItem()!)!)!, StringComparer.OrdinalIgnoreCase)!;
			HotReloadModuleNames = reader.ReadHashSet(() => reader.ReadString(), StringComparer.OrdinalIgnoreCase)!;
			SourceDirectories = reader.ReadList(() => reader.ReadDirectoryItem())!;
			DirectoryToSourceFiles = reader.ReadDictionary(() => reader.ReadDirectoryItem()!, () => reader.ReadArray(() => new TargetMakefileSourceFileInfo(reader)))!;
			SourceHashScans = reader.ReadList(() => new TargetMakefileSourceHashScan(reader))!;
			PGOProfiles = reader.ReadList(() => new TargetMakefilePGOProfiles(reader))!;
			HeaderFiles = reader.ReadHashSet(() => reader.ReadFileItem())!;
			WorkingSet = reader.ReadHashSet(() => reader.ReadFileItem())!;
			CandidatesForWorkingSet = reader.ReadHashSet(() => reader.ReadFileItem())!;
			UObjectModules = reader.ReadList(() => new UHTModuleInfo(reader))!;
			UObjectModuleHeaders = reader.ReadList(() => new UHTModuleHeaderInfo(reader))!;
			UHTTargetSettings = new UHTTargetSettings(reader);
			VNIModules = reader.ReadList(() => new VNIModuleInfo(reader))!;
			UseVerseBPVM = reader.ReadBool();
			PluginFiles = reader.ReadHashSet(() => reader.ReadFileItem())!;
			ExternalDependencies = reader.ReadHashSet(() => reader.ReadFileItem())!;
			InternalDependencies = reader.ReadHashSet(() => reader.ReadFileItem())!;
			PlatformSDKInfo = reader.ReadDictionary(() => reader.ReadString()!, () => reader.ReadString()!)!;

			UbaDisallowedPaths = reader.ReadHashSet(() => reader.ReadDirectoryItem())!;
			UbaCrossArchitecturePaths = reader.ReadHashSet(() => new EpicGames.UBA.CrossArchitecturePath(reader.ReadCompactDirectoryReference(), reader.ReadCompactDirectoryReference(), OSPlatform.Create(reader.ReadString()!), (Architecture)reader.ReadInt()))!;
			UbaPathHashes = reader.ReadDictionary(() => reader.ReadDirectoryItem()!, () => reader.ReadString())!;
			MemoryPerActionGB = reader.ReadDouble();

			EpicGames.UBA.Utils.RegisterDisallowedPaths([.. UbaDisallowedPaths.Where(x => x.Exists).Select(x => x.Location)]);
			foreach (EpicGames.UBA.CrossArchitecturePath item in UbaCrossArchitecturePaths.Where(x => DirectoryItem.GetItemByDirectoryReference(x.Path).Exists && DirectoryItem.GetItemByDirectoryReference(x.CrossPath).Exists))
			{
				EpicGames.UBA.Utils.RegisterCrossArchitecturePath(item.Path, item.CrossPath, item.Platform, item.Architecture);
			}
			foreach (KeyValuePair<DirectoryItem, string> item in UbaPathHashes.Where(x => x.Key.Exists))
			{
				EpicGames.UBA.Utils.RegisterPathHash(item.Key.Location, item.Value);
			}

			RegisterUBAHandlers();
		}

		void RegisterUBAHandlers()
		{
			EpicGames.UBA.Utils.DisallowedPathRegistered += (sender, e) =>
			{
				lock (UbaDisallowedPaths)
				{
					UbaDisallowedPaths.UnionWith(e.Paths.Select(DirectoryItem.GetItemByDirectoryReference));
				}
			};

			EpicGames.UBA.Utils.CrossArchitecturePathRegistered += (sender, e) =>
			{
				lock (UbaCrossArchitecturePaths)
				{
					UbaCrossArchitecturePaths.Add(e.CrossArchitecturePath);
				}
			};

			EpicGames.UBA.Utils.PathHashRegistered += (sender, e) =>
			{
				lock (UbaPathHashes)
				{
					UbaPathHashes.TryAdd(DirectoryItem.GetItemByDirectoryReference(e.Path), e.Hash);
				}
			};
		}

		/// <summary>
		/// Write the makefile to the given archive
		/// </summary>
		/// <param name="writer">The archive to write to</param>
		public void Write(BinaryArchiveWriter writer)
		{
			writer.WriteLong(CreateTimeUtc.Ticks);
			writer.WriteList(Diagnostics, x => writer.WriteString(x));
			writer.WriteString(ExternalMetadata);
			writer.WriteFileReference(ExecutableFile);
			writer.WriteFileReference(ReceiptFile);
			writer.WriteDirectoryReference(ProjectIntermediateDirectory);
			writer.WriteDirectoryReference(ProjectIntermediateDirectoryNoArch);
			writer.WriteDirectoryReference(RootDirectory);
			writer.WriteFileReference(ProjectFile);
			writer.WriteInt((int)TargetType);
			writer.WriteBool(IsTestTarget);
			writer.WriteBool(GenerateProjectFiles);
			ConfigValueTracker.Write(writer);
			writer.WriteBool(DeployAfterCompile);
			writer.WriteArray(UbtPlugins, item => writer.WriteFileReference(item));
			writer.WriteArray(EnabledUbtPlugins, item => writer.WriteFileReference(item));
			writer.WriteArray(EnabledUhtPlugins, item => writer.WriteFileReference(item));
			writer.WriteArray(AdditionalArguments, item => writer.WriteString(item));
			writer.WriteArray(UHTAdditionalArguments, item => writer.WriteString(item));
			writer.WriteArray(PreBuildScripts, item => writer.WriteFileReference(item));
			writer.WriteArray(PreBuildTargets, item => item.Write(writer));
			writer.WriteArray(LogEvents, item => writer.WriteLogEvent(item));
			writer.WriteHashSet(SourceValidationErrorFiles, x => writer.WriteFileItem(x));
			writer.WriteList(Actions, x => writer.WriteAction(x));
			writer.WriteList(EnvironmentVariables, x =>
			{
				writer.WriteString(x.Item1);
				writer.WriteString(x.Item2);
			});
			writer.WriteList(OutputItems, item => writer.WriteFileItem(item));
			writer.WriteDictionary(ModuleNameToOutputItems, k => writer.WriteString(k), v => writer.WriteObjectReference(v, () => writer.WriteArray(v, e => writer.WriteFileItem(e))));
			writer.WriteHashSet(HotReloadModuleNames, x => writer.WriteString(x));
			writer.WriteList(SourceDirectories, x => writer.WriteDirectoryItem(x));
			writer.WriteDictionary(DirectoryToSourceFiles, k => writer.WriteDirectoryItem(k), v => writer.WriteArray(v, e => e.Write(writer)));
			writer.WriteList(SourceHashScans, x => x.Write(writer));
			writer.WriteList(PGOProfiles, x => x.Write(writer));
			writer.WriteHashSet(HeaderFiles, x => writer.WriteFileItem(x));
			writer.WriteHashSet(WorkingSet, x => writer.WriteFileItem(x));
			writer.WriteHashSet(CandidatesForWorkingSet, x => writer.WriteFileItem(x));
			writer.WriteList(UObjectModules, e => e.Write(writer));
			writer.WriteList(UObjectModuleHeaders, x => x.Write(writer));
			UHTTargetSettings.Write(writer);
			writer.WriteList(VNIModules, e => e.Write(writer));
			writer.WriteBool(UseVerseBPVM);
			writer.WriteHashSet(PluginFiles, x => writer.WriteFileItem(x));
			writer.WriteHashSet(ExternalDependencies, x => writer.WriteFileItem(x));
			writer.WriteHashSet(InternalDependencies, x => writer.WriteFileItem(x));
			writer.WriteDictionary(PlatformSDKInfo, k => writer.WriteString(k), v => writer.WriteString(v));

			// The registration handlers can still be adding entries while a background save runs
			lock (UbaDisallowedPaths)
			{
				writer.WriteHashSet(UbaDisallowedPaths, writer.WriteDirectoryItem);
			}
			lock (UbaCrossArchitecturePaths)
			{
				writer.WriteHashSet(UbaCrossArchitecturePaths, x =>
				{
					writer.WriteCompactDirectoryReference(x.Path);
					writer.WriteCompactDirectoryReference(x.CrossPath);
					writer.WriteString(x.Platform.ToString());
					writer.WriteInt((int)x.Architecture);
				});
			}
			lock (UbaPathHashes)
			{
				writer.WriteDictionary(UbaPathHashes, writer.WriteDirectoryItem, writer.WriteString);
			}
			writer.WriteDouble(MemoryPerActionGB);
		}

		/// <summary>
		/// Saves a makefile to disk
		/// </summary>
		/// <param name="location">Path to save the makefile to</param>
		public void Save(FileReference location)
		{
			DirectoryReference.CreateDirectory(location.Directory);
			using (BinaryArchiveWriter writer = new(location))
			{
				writer.WriteInt(CurrentVersion);
				writer.WriteBool(true); // Was previously gated on __VPROJECT_AVAILABLE__ being defined.
				Write(writer);
			}
		}

		/// <summary>
		/// Loads a makefile  from disk
		/// </summary>
		/// <param name="makefilePath">Path to the makefile to load</param>
		/// <param name="projectFile">Path to the project file</param>
		/// <param name="platform">Platform for this makefile</param>
		/// <param name="arguments">Command line arguments for this target</param>
		/// <param name="logger">Logger for output</param>
		/// <param name="reasonNotLoaded">If the function returns null, this string will contain the reason why</param>
		/// <returns>The loaded makefile, or null if it failed for some reason.  On failure, the 'ReasonNotLoaded' variable will contain information about why</returns>
		public static TargetMakefile? Load(FileReference makefilePath, FileReference? projectFile, UnrealTargetPlatform platform, string[] arguments, ILogger logger, out string? reasonNotLoaded)
		{
			FileInfo makefileInfo;
			using (UbtTracer.StartActiveSpan("Checking dependent timestamps"))
			{
				// Check the directory timestamp on the project files directory.  If the user has generated project files more recently than the makefile, then we need to consider the file to be out of date
				makefileInfo = new FileInfo(makefilePath.FullName);
				if (!makefileInfo.Exists)
				{
					// Makefile doesn't even exist, so we won't bother loading it
					reasonNotLoaded = "no existing makefile";
					return null;
				}

				// Check the build version
				FileInfo buildVersionFileInfo = new(BuildVersion.GetDefaultFileName().FullName);
				if (buildVersionFileInfo.Exists && makefileInfo.LastWriteTime.CompareTo(buildVersionFileInfo.LastWriteTime) < 0)
				{
					logger.LogDebug("Existing makefile is older than Build.version, ignoring it");
					reasonNotLoaded = "Build.version is newer";
					return null;
				}

				if (projectFile != null)
				{
					// Check the game project
					string projectFilename = projectFile.FullName;
					FileInfo projectFileInfo = new(projectFilename);
					if (!projectFileInfo.Exists || makefileInfo.LastWriteTime.CompareTo(projectFileInfo.LastWriteTime) < 0)
					{
						// .uproject file is newer than makefile
						logger.LogDebug("Makefile is older than .uproject file, ignoring it");
						reasonNotLoaded = ".uproject file is newer";
						return null;
					}
				}

				// Check to see if UnrealBuildTool was compiled more recently than the makefile
				DateTime unrealBuildToolTimestamp = new FileInfo(Assembly.GetExecutingAssembly().Location).LastWriteTime;
				if (makefileInfo.LastWriteTime.CompareTo(unrealBuildToolTimestamp) < 0)
				{
					// UnrealBuildTool was compiled more recently than the makefile
					logger.LogDebug("Makefile is older than UnrealBuildTool assembly, ignoring it");
					reasonNotLoaded = "UnrealBuildTool assembly is newer";
					return null;
				}

				// Check to see if EpicGames.UHT was compiled more recently than the makefile
				DateTime uhtTimestamp = new FileInfo(typeof(UhtSession).Assembly.Location).LastWriteTime;
				if (makefileInfo.LastWriteTime.CompareTo(uhtTimestamp) < 0)
				{
					// UnrealBuildTool was compiled more recently than the makefile
					logger.LogDebug("Makefile is older than EpicGames.UHT assembly, ignoring it");
					reasonNotLoaded = "EpicGames.UHT assembly is newer";
					return null;
				}

				// Check to see if any BuildConfiguration files have changed since the last build
				foreach (XmlConfig.InputFile inputFile in XmlConfig.InputFiles)
				{
					FileInfo inputFileInfo = new(inputFile.Location.FullName);
					if (inputFileInfo.LastWriteTime > makefileInfo.LastWriteTime)
					{
						logger.LogDebug("Makefile is older than BuildConfiguration.xml, ignoring it");
						reasonNotLoaded = "BuildConfiguration.xml is newer";
						return null;
					}
				}
			}

			// Run task that parse file system and find plugin files etc. (this can run in parallel with make file creation)
			Task<FileReference[]> enumPluginsTask = Task.Run(() =>
			{
				return PluginsBase.EnumerateUbtPlugins(projectFile).ToArray();
			});

			TargetMakefile makefile;
			using (UbtTracer.StartActiveSpan("Loading makefile"))
			{
				try
				{
					using (BinaryArchiveReader reader = new(makefilePath))
					{
						int version = reader.ReadInt();
						if (version != CurrentVersion)
						{
							reasonNotLoaded = "makefile version does not match";
							return null;
						}

						bool vprojectAvailable = reader.ReadBool();
						if (!vprojectAvailable)
						{
							reasonNotLoaded = "makefile VProject availability does not match";
							return null;
						}
						makefile = new TargetMakefile(reader, makefileInfo.LastWriteTimeUtc);
					}
				}
				catch (Exception ex)
				{
					logger.LogInformation("Failed to read makefile {File}: {ExMessage}", makefilePath.FullName, ex.Message);
					logger.LogDebug(ex, "Exception: {Ex}", ex.ToString());
					reasonNotLoaded = "couldn't read existing makefile";
					return null;
				}
			}

			using (UbtTracer.StartActiveSpan("Checking makefile validity"))
			{
				// Don't reuse a makefile copied from another tree or project
				if (makefile.RootDirectory != Unreal.RootDirectory)
				{
					reasonNotLoaded = $"makefile was created for the engine at {makefile.RootDirectory}";
					return null;
				}
				if (makefile.ProjectFile != projectFile)
				{
					reasonNotLoaded = $"makefile was created for {makefile.ProjectFile?.FullName ?? "no project"}";
					return null;
				}
				if (makefile.GenerateProjectFiles != ProjectFileGenerator.GenerateProjectFiles)
				{
					reasonNotLoaded = makefile.GenerateProjectFiles ? "makefile was created in project-generation mode" : "makefile was not created in project-generation mode";
					return null;
				}

				// Check if the arguments are different
				if (!Enumerable.SequenceEqual(makefile.AdditionalArguments!, arguments))
				{
					logger.LogDebug("Old command line arguments:\n{Args}", String.Join(' ', makefile.AdditionalArguments!));
					logger.LogDebug("New command line arguments:\n{Args}", String.Join(' ', arguments));
					reasonNotLoaded = "command line arguments changed";
					return null;
				}

				// Check if any manifests are out of date
				foreach (FileReference manifest in makefile.AdditionalArguments!
					.Where(x => x.StartsWith("-Manifest=", StringComparison.OrdinalIgnoreCase))
					.Select(x => FileReference.FromString(x.Substring("-Manifest=".Length).Trim('"').Trim('\'')))
					.OfType<FileReference>())
				{
					if (!FileReference.Exists(manifest))
					{
						reasonNotLoaded = $"manifest '{manifest}' not found";
						return null;
					}
					else if (FileReference.GetLastWriteTimeUtc(manifest) < makefile.CreateTimeUtc)
					{
						reasonNotLoaded = $"manifest '{manifest}' not found";
						return null;
					}
				}

				// Check if any config settings have changed. Ini files contain build settings too.
				if (!makefile.ConfigValueTracker.IsValid())
				{
					reasonNotLoaded = "config setting changed";
					return null;
				}

				// Get the current build metadata from the platform
				string currentExternalMetadata = UEBuildPlatform.GetBuildPlatform(platform).GetExternalBuildMetadata(projectFile);
				if (!String.Equals(currentExternalMetadata, makefile.ExternalMetadata, StringComparison.Ordinal))
				{
					logger.LogDebug("Old metadata:\n{Metadata}", makefile.ExternalMetadata);
					logger.LogDebug("New metadata:\n{Metadata}", currentExternalMetadata);
					reasonNotLoaded = "build metadata has changed";
					return null;
				}

				// Check to see if the number of plugins changed
				using (UbtTracer.StartActiveSpan("FindPlugins"))
				{
					FileReference[] plugins = enumPluginsTask.Result;

					if ((plugins != null) != (makefile.UbtPlugins != null) ||
						(plugins != null && !Enumerable.SequenceEqual(plugins, makefile.UbtPlugins!)))
					{
						logger.LogDebug("Available UBT plugins changed");
						reasonNotLoaded = "Available UBT plugins changed";
						return null;
					}
				}

				// Check to make sure the enabled UBT plugins are up to date
				if (makefile.EnabledUbtPlugins != null)
				{
					List<DirectoryReference> baseDirectories = [Unreal.EngineDirectory];
					if (projectFile != null)
					{
						baseDirectories.Add(projectFile.Directory);
					}
					HashSet<FileReference> enabledPlugins = [.. makefile.EnabledUbtPlugins];
					if (!CompileScriptModule.AreScriptModulesUpToDate(Rules.RulesFileType.UbtPlugin, enabledPlugins, baseDirectories, logger))
					{
						logger.LogDebug("Enabled UBT plugins need to be recompiled");
						reasonNotLoaded = "Enabled UBT plugins need to be recompiled";
						return null;
					}
				}
			}

			// The makefile is ok
			reasonNotLoaded = null;
			return makefile;
		}

		/// <summary>
		/// Checks if the makefile is valid for the current set of source files. This is done separately to the Load() method to allow pre-build steps to modify source files.
		/// </summary>
		/// <param name="makefile">The makefile that has been loaded</param>
		/// <param name="projectFile">Path to the project file</param>
		/// <param name="platform">The platform being built</param>
		/// <param name="workingSet">The current working set of source files</param>
		/// <param name="logger">Logger for output diagnostics</param>
		/// <param name="reasonNotLoaded">If the makefile is not valid, is set to a message describing why</param>
		/// <returns>True if the makefile is valid, false otherwise</returns>
		public static bool IsValidForSourceFiles(TargetMakefile makefile, FileReference? projectFile, UnrealTargetPlatform platform, ISourceFileWorkingSet workingSet, ILogger logger, out string? reasonNotLoaded)
		{
			using (UbtTracer.StartActiveSpan("TargetMakefile.IsValidForSourceFiles()"))
			{
				// Get the list of excluded folder names for this platform
				IReadOnlySet<string> excludedFolderNames = UEBuildPlatform.GetBuildPlatform(platform).GetExcludedFolderNames();

				string reasonNotLoaded1 = "";

				SourceFileMetadataCache? metadataCache = null;

				Task<bool> checkTask = Task.Run(() =>
				{
					// Load the metadata cache
					metadataCache = SourceFileMetadataCache.CreateHierarchy(projectFile, logger);

					// Check if any source files have been added or removed
					foreach ((DirectoryItem inputDirectory, TargetMakefileSourceFileInfo[] sourceFileInfos) in makefile.DirectoryToSourceFiles)
					{
						if (!inputDirectory.Exists || inputDirectory.LastWriteTimeUtc > makefile.CreateTimeUtc)
						{
							FileItem[] sourceFiles = UEBuildModuleCPP.GetSourceFiles(inputDirectory, logger);
							if (sourceFiles.Length < sourceFileInfos.Length)
							{
								reasonNotLoaded1 = "source file removed";
								return false;
							}
							else if (sourceFiles.Length > sourceFileInfos.Length)
							{
								reasonNotLoaded1 = "source file added";
								return false;
							}
							else if (sourceFiles.Intersect(sourceFileInfos.Select((sfi) => sfi.SourceFileItem)).Count() != sourceFiles.Length)
							{
								reasonNotLoaded1 = "source file modified";
								return false;
							}
							else if (!inputDirectory.Exists)
							{
								reasonNotLoaded1 = "source directory removed";
								return false;
							}

							foreach (DirectoryItem directory in inputDirectory.EnumerateDirectories())
							{
								if (!makefile.DirectoryToSourceFiles.ContainsKey(directory) && ContainsSourceFilesOrHeaders(directory, excludedFolderNames, logger))
								{
									reasonNotLoaded1 = "source directory added";
									return false;
								}
							}
						}

						// Make sure the inlined gen.cpp files and the first include didn't change. The first include decides the first-header check.
						foreach (TargetMakefileSourceFileInfo sourceFileInfo in sourceFileInfos)
						{
							int inlineHash = TargetMakefileSourceFileInfo.CalculateInlineGenCppHash(metadataCache.GetListOfInlinedGeneratedCppFiles(sourceFileInfo.SourceFileItem!));
							if (sourceFileInfo.InlineGenCppHash != inlineHash)
							{
								reasonNotLoaded1 = "inlined gen.cpp files changed";
								return false;
							}
							if (sourceFileInfo.FirstIncludeHash != TargetMakefileSourceFileInfo.CalculateFirstIncludeHash(metadataCache.GetFirstInclude(sourceFileInfo.SourceFileItem!)))
							{
								reasonNotLoaded1 = "first include changed";
								return false;
							}
						}
					}

					// Check if any files covered by a module source hash have been added or removed. Rescanned on every build rather than when a
					// directory's timestamp changes, which deleting a file doesn't reliably update.
					if (!makefile.SourceHashScans.AsParallel().All(x => x.IsUpToDate(excludedFolderNames, logger)))
					{
						reasonNotLoaded1 = "source hash file added or removed";
						return false;
					}

					if (!makefile.PGOProfiles.All(x => x.IsUpToDate()))
					{
						reasonNotLoaded1 = "PGO profile added, removed or modified";
						return false;
					}

					// Check if any external dependencies have changed. These comparisons are done against the makefile creation time.
					foreach (FileItem externalDependency in makefile.ExternalDependencies)
					{
						if (!externalDependency.Exists)
						{
							logger.LogDebug("{File} has been deleted since makefile was built.", externalDependency.Location);
							reasonNotLoaded1 = String.Format("{0} deleted", externalDependency.Location.GetFileName());
							return false;
						}
						if (externalDependency.LastWriteTimeUtc > makefile.CreateTimeUtc)
						{
							logger.LogDebug("{File} has been modified since makefile was built.", externalDependency.Location);
							reasonNotLoaded1 = String.Format("{0} modified", externalDependency.Location.GetFileName());
							return false;
						}
					}

					return true;
				});

				bool isValid2 = true;
				Lock isValidLock2 = new();
				string reasonNotLoaded2 = "";

				// First collect file timestamps by caching directories. This is much faster than letting each file do a GetFileAttribute
				HashSet<DirectoryItem> uniqueDirs = [];
				foreach (FileItem item in makefile.InternalDependencies)
				{
					uniqueDirs.Add(item.Directory);
				}
				// Copy to a list so Parallel2.ForEach can hand out work by index instead of locking a shared enumerator
				List<DirectoryItem> dirs = [.. uniqueDirs];
				Parallel2.ForEach(dirs, dir =>
				{
					dir.CacheFiles();
				});

				// Check if any internal dependencies has changed. These comparisons are done against the makefile modified time.
				Parallel2.ForEach(makefile.InternalDependencies, internalDependency =>
				{
					if (!internalDependency.Exists && isValid2)
					{
						lock (isValidLock2)
						{
							if (isValid2)
							{
								isValid2 = false;
								logger.LogDebug("{File} has been deleted since makefile was written.", internalDependency.Location);
								reasonNotLoaded2 = String.Format("{0} deleted", internalDependency.Location.GetFileName());
							}
						}
					}
					if (internalDependency.LastWriteTimeUtc > makefile.ModifiedTimeUtc && isValid2)
					{
						lock (isValidLock2)
						{
							if (isValid2)
							{
								isValid2 = false;
								logger.LogDebug("{File} has been modified since makefile was written.", internalDependency.Location);
								reasonNotLoaded2 = String.Format("{0} modified", internalDependency.Location.GetFileName());
							}
						}
					}
				});

				string reasonNotLoaded3 = "";

				bool Func3()
				{
					// Check if available Platform SDKs have changed
					foreach (KeyValuePair<string, string> pair in makefile.PlatformSDKInfo)
					{
						string value = UEBuildPlatformSDK.GetSDKForPlatform(pair.Key)?.GetAllSDKInfo().ToString() ?? String.Empty;
						if (pair.Value != value)
						{
							logger.LogDebug("Platform SDK {Key} '{Value}' has been modified to '{NewValue}' since makefile was written.", pair.Key, pair.Value, !String.IsNullOrEmpty(value) ? value : "Missing");
							reasonNotLoaded3 = String.Format("Platform SDK {0} modified", pair.Key);
							return false;
						}
					}

					IEnumerable<DirectoryItem> ubaPaths = [.. makefile.UbaDisallowedPaths, .. makefile.UbaPathHashes.Keys, .. makefile.UbaCrossArchitecturePaths.Select(x => DirectoryItem.GetItemByDirectoryReference(x.Path)), .. makefile.UbaCrossArchitecturePaths.Select(x => DirectoryItem.GetItemByDirectoryReference(x.CrossPath))];
					foreach (DirectoryItem item in ubaPaths.Distinct())
					{
						if (!item.Exists)
						{
							logger.LogDebug("{Directory} has been deleted since makefile was written.", item.Location);
							reasonNotLoaded3 = String.Format("{0} deleted", item.Location);
							return false;
						}
					}

					// Check that no new plugins have been added
					foreach (FileReference pluginFile in PluginsBase.EnumeratePlugins(projectFile))
					{
						FileItem pluginFileItem = FileItem.GetItemByFileReference(pluginFile);
						if (!makefile.PluginFiles.Contains(pluginFileItem))
						{
							logger.LogDebug("{File} has been added", pluginFile.GetFileName());
							reasonNotLoaded3 = String.Format("{0} has been added", pluginFile.GetFileName());
							return false;
						}
					}
					return true;
				}

				bool isValid3 = Func3();

				bool isValid1 = checkTask.Result;
				if (!isValid1)
				{
					reasonNotLoaded = reasonNotLoaded1;
					return false;
				}

				if (!isValid2)
				{
					reasonNotLoaded = reasonNotLoaded2;
					return false;
				}

				if (!isValid3)
				{
					reasonNotLoaded = reasonNotLoaded3;
					return false;
				}

				// Find the set of files that contain reflection markup
				ConcurrentBag<FileItem> newFilesWithMarkupBag = [];
				ConcurrentBag<FileItem> newVerseSourceFilesBag = [];
				using (ParallelQueue queue = new())
				{
					foreach (DirectoryItem sourceDirectory in makefile.SourceDirectories)
					{
						queue.Enqueue(() => FindFilesOfInterest(sourceDirectory, true, true, false, metadataCache!, excludedFolderNames, newFilesWithMarkupBag, newVerseSourceFilesBag, queue));
					}
					queue.Drain();
				}

				// Check whether the header file list has changed
				if (CheckForFileListChange(makefile, newFilesWithMarkupBag, x => x.HeaderFiles, "UHT file", logger))
				{
					reasonNotLoaded = "UHT files changed";
					return false;
				}

				// Check whether the native verse file list has changed
				if (CheckForFileListChange(makefile, newVerseSourceFilesBag, x => x.VerseSourceFiles, "Native verse file", logger))
				{
					reasonNotLoaded = "Native verse files changed";
					return false;
				}

				// If adaptive unity build is enabled, do a check to see if there are any source files that became part of the
				// working set since the Makefile was created (or, source files were removed from the working set.)  If anything
				// changed, then we'll force a new Makefile to be created so that we have fresh unity build blobs.  We always
				// want to make sure that source files in the working set are excluded from those unity blobs (for fastest possible
				// iteration times.)

				// Check if any source files in the working set no longer belong in it
				foreach (FileItem sourceFile in makefile.WorkingSet)
				{
					if (!workingSet.Contains(sourceFile) && sourceFile.LastWriteTimeUtc > makefile.CreateTimeUtc)
					{
						logger.LogDebug("{File} was part of source working set and now is not; invalidating makefile", sourceFile.Location);
						reasonNotLoaded = String.Format("working set of source files changed");
						return false;
					}
				}

				// Check if any source files that are eligible for being in the working set have been modified
				foreach (FileItem sourceFile in makefile.CandidatesForWorkingSet)
				{
					if (workingSet.Contains(sourceFile) && sourceFile.LastWriteTimeUtc > makefile.CreateTimeUtc)
					{
						logger.LogDebug("{File} was not part of source working set and should be", sourceFile.Location);
						reasonNotLoaded = String.Format("working set of source files changed");
						return false;
					}
				}
			}

			reasonNotLoaded = null;
			return true;
		}

		static bool CheckForFileListChange(TargetMakefile makefile, ConcurrentBag<FileItem> newFilesBag, Func<UHTModuleHeaderInfo, IEnumerable<FileItem>> selector, string description, ILogger logger)
		{
			// Check whether the header file list has changed
			List<FileReference> prevFiles = [.. makefile.UObjectModuleHeaders
					.Where(x => !x.UsePrecompiled)
					.SelectMany(selector)
					.Select(x => x.Location)
					.Order()];
			List<FileReference> newFiles = [.. newFilesBag
					.Select(x => x.Location)
					.Order()];
			if (prevFiles.SequenceEqual(newFiles))
			{
				return false;
			}

			logger.LogDebug("{Description} list changed: {PrevCount} file(s) in makefile, {NewCount} file(s) found", description, prevFiles.Count, newFiles.Count);
			foreach (FileReference file in newFiles.Except(prevFiles).Take(20))
			{
				logger.LogDebug("  {File} has been added", file);
			}
			foreach (FileReference file in prevFiles.Except(newFiles).Take(20))
			{
				logger.LogDebug("  {File} has been removed", file);
			}
			foreach (IGrouping<FileReference, FileReference> group in prevFiles.GroupBy(x => x).Where(x => x.Count() > 1).Take(20))
			{
				logger.LogDebug("  {File} is listed {Count} times in makefile", group.Key, group.Count());
			}
			foreach (IGrouping<FileReference, FileReference> group in newFiles.GroupBy(x => x).Where(x => x.Count() > 1).Take(20))
			{
				logger.LogDebug("  {File} was found {Count} times", group.Key, group.Count());
			}
			return true;
		}

		/// <summary>
		/// Determines if a directory, or any subdirectory of it, contains new source files or headers
		/// </summary>
		/// <param name="directory">Directory to search through</param>
		/// <param name="excludedFolderNames">Set of directory names to exclude</param>
		/// <param name="logger">Logger for output diagnostics</param>
		/// <returns>True if the directory contains any source files</returns>
		static bool ContainsSourceFilesOrHeaders(DirectoryItem directory, IReadOnlySet<string> excludedFolderNames, ILogger logger)
		{
			// Check this directory isn't ignored
			if (!excludedFolderNames.Contains(directory.Name))
			{
				// Check for any source files in this actual directory
				FileItem[] sourceFiles = UEBuildModuleCPP.GetSourceFilesAndHeaders(directory, logger);
				if (sourceFiles.Length > 0)
				{
					return true;
				}

				// Check for any source files in a subdirectory
				foreach (DirectoryItem subDirectory in directory.EnumerateDirectories())
				{
					if (ContainsSourceFilesOrHeaders(subDirectory, excludedFolderNames, logger))
					{
						return true;
					}
				}
			}
			return false;
		}

		/// <summary>
		/// Finds all the header files under a directory that contain reflection markup or native verse files.
		/// Native verse files are only gathered from the module's Verse directory, matching UHTExecution.FindVerseFiles, so verse
		/// files elsewhere in the module (such as ScriptTemplates/*.vmodule) do not invalidate the makefile on every run.
		/// </summary>
		/// <param name="directory">The directory to search</param>
		/// <param name="isModuleDirectory">Whether this is a module source directory, whose Verse subdirectory holds its native verse files</param>
		/// <param name="findHeaders">Whether to look for headers with reflection markup in this directory</param>
		/// <param name="findVerseFiles">Whether to look for native verse files in this directory</param>
		/// <param name="metadataCache">Cache of source file metadata</param>
		/// <param name="excludedFolderNames">Set of folder names to ignore when recursing the directory tree for headers</param>
		/// <param name="filesWithMarkup">Receives the set of files which contain reflection markup</param>
		/// <param name="verseSourceFiles">Located verse source files</param>
		/// <param name="queue">Queue to add sub-tasks to</param>
		static void FindFilesOfInterest(DirectoryItem directory, bool isModuleDirectory, bool findHeaders, bool findVerseFiles, SourceFileMetadataCache metadataCache, IReadOnlySet<string> excludedFolderNames, ConcurrentBag<FileItem> filesWithMarkup, ConcurrentBag<FileItem> verseSourceFiles, ParallelQueue queue)
		{
			if (directory.TryGetFile(".ubtignore", out FileItem? outFile))
			{
				return;
			}

			// Check for all the headers in this folder
			foreach (FileItem file in directory.EnumerateFiles())
			{
				if (file.HasExtension(".h"))
				{
					if (findHeaders && metadataCache.ContainsReflectionMarkup(file))
					{
						filesWithMarkup.Add(file);
					}
				}
				else if (findVerseFiles && (file.HasExtension(".native.verse") || file.HasExtension(".vmodule")))
				{
					verseSourceFiles.Add(file);
				}
			}

			// Same lookup as UEBuildModuleCPP uses to find the module's Verse directory
			DirectoryItem? verseDirectory = null;
			if (isModuleDirectory)
			{
				directory.TryGetDirectory("Verse", out verseDirectory);
			}

			// Search through all the subfolders
			foreach (DirectoryItem subDirectory in directory.EnumerateDirectories())
			{
				bool subFindHeaders = findHeaders && !excludedFolderNames.Contains(subDirectory.Name);
				bool subFindVerseFiles = findVerseFiles || subDirectory == verseDirectory;
				if (subFindHeaders || subFindVerseFiles)
				{
					queue.Enqueue(() => FindFilesOfInterest(subDirectory, false, subFindHeaders, subFindVerseFiles, metadataCache, excludedFolderNames, filesWithMarkup, verseSourceFiles, queue));
				}
			}
		}

		/// <summary>
		/// Gets the location of the makefile for particular target
		/// </summary>
		/// <param name="projectFile">Project file for the build</param>
		/// <param name="targetName">Name of the target being built</param>
		/// <param name="platform">The platform that the target is being built for</param>
		/// <param name="architectures">The architectures the target is being built for (can be blank to signify a default)</param>
		/// <param name="configuration">The configuration being built</param>
		/// <param name="intermediateEnvironment">Intermediate environment to use</param>
		/// <returns>Path to the makefile</returns>
		public static FileReference GetLocation(FileReference? projectFile, string targetName, UnrealTargetPlatform platform, UnrealArchitectures architectures, UnrealTargetConfiguration configuration, UnrealIntermediateEnvironment intermediateEnvironment)
		{
			DirectoryReference baseDirectory = Unreal.EngineDirectory;
			// Programs with .uprojects still want the Intermediate under Engine (see UEBuildTarget constructor for similar code) 
			if (projectFile != null && !projectFile.ContainsName("Programs", 0))
			{
				baseDirectory = projectFile.Directory;
			}
			string intermediateFolder = UEBuildTarget.GetPlatformIntermediateFolder(platform, architectures, false);
			string targetFolderName = UEBuildTarget.GetTargetIntermediateFolderName(targetName, intermediateEnvironment);
			return FileReference.Combine(baseDirectory, intermediateFolder, targetFolderName, configuration.ToString(), "Makefile.bin");
		}
	}
}
