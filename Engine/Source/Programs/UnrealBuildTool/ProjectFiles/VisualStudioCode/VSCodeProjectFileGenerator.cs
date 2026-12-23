// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.Diagnostics;
using System.Runtime.ExceptionServices;
using System.Text;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	class VSCodeProject : ProjectFile
	{
		public VSCodeProject(FileReference initFilePath, DirectoryReference baseDir)
			: base(initFilePath, baseDir)
		{
		}

		public override bool WriteProjectFile(List<UnrealTargetPlatform> inPlatforms, List<UnrealTargetConfiguration> inConfigurations, PlatformProjectGeneratorCollection platformProjectGenerators, ILogger logger)
		{
			return true;
		}
	}

	class VSCodeProjectFileGenerator : ProjectFileGenerator
	{
		private UnrealTargetPlatform _hostPlatform = BuildHostPlatform.Current.Platform;
		private bool _foreignProject;
		private readonly DirectoryReference _projectRoot;
		private readonly string _frameworkExecutableExtension = OperatingSystem.IsWindows() ? ".exe" : "";
		private readonly string _frameworkLibraryExtension = ".dll";

		private readonly ConcurrentBag<BuildTarget> _buildTargets = [];

#pragma warning disable IDE0044 // Make field readonly - these private static fields are set by XML configuration.
		/// <summary>
		/// Includes all files in the generated workspace.
		/// </summary>
		[XmlConfigFile(Name = "IncludeAllFiles")]
		private bool _includeAllFiles = false;

		/// <summary>
		/// Whether VS Code project generation should include debug configurations to allow attaching to already running processes
		/// </summary>
		[XmlConfigFile(Name = "AddDebugAttachConfig")]
		private bool _addDebugAttachConfig = false;

		/// <summary>
		/// Whether VS Code project generation should include debug configurations to allow core dump debugging
		/// </summary>
		[XmlConfigFile(Name = "AddDebugCoreConfig")]
		private bool _addDebugCoreConfig = false;

		/// <summary>
		/// Do not create compile commands json files with compiler arguments for each file; works better with VS Code extension using
		/// UBT server mode.
		/// </summary>
		[XmlConfigFile(Name = "NoCompileCommands")]
		[CommandLine("-NoCompileCommands")]
		private bool _noCompileCommands = false;

		/// <summary>
		/// Create a workspace file for use with VS Code extension that communicates directly with UBT. 
		/// </summary>
		[XmlConfigFile(Name = "UseVSCodeExtension")]
		[CommandLine("-UseVSCodeExtension")]
		private bool _useVSCodeExtension = false;

		/// <summary>
		/// Debugger type to be used with Linux.  Defaults to cppdbg.
		/// </summary>
		[XmlConfigFile(Name = "LinuxDebuggerType")]
		private string _linuxDebuggerType = "cppdbg";
#pragma warning restore IDE0044

		private enum EPathType
		{
			Absolute,
			Relative,
		}

		private enum EQuoteType
		{
			Single, // can be ignored on platforms that don't need it (windows atm)
			Double,
		}

		private string CommonMakePathString(FileSystemReference inRef, EPathType inPathType, DirectoryReference? inRelativeRoot)
		{
			if (inRelativeRoot == null)
			{
				inRelativeRoot = _projectRoot;
			}

			string processed = inRef.ToString();

			switch (inPathType)
			{
				case EPathType.Relative:
					{
						if (inRef.IsUnderDirectory(inRelativeRoot))
						{
							processed = inRef.MakeRelativeTo(inRelativeRoot).ToString();
						}

						break;
					}

				default:
					{
						break;
					}
			}

			if (_hostPlatform == UnrealTargetPlatform.Win64)
			{
				processed = processed.Replace('/', '\\');
			}
			else
			{
				processed = processed.Replace('\\', '/');
			}

			return processed;
		}

		private string MakeQuotedPathString(FileSystemReference inRef, EPathType inPathType, DirectoryReference? inRelativeRoot = null, EQuoteType inQuoteType = EQuoteType.Double)
		{
			string processed = CommonMakePathString(inRef, inPathType, inRelativeRoot);

			if (processed.Contains(' ', StringComparison.Ordinal))
			{
				if (_hostPlatform == UnrealTargetPlatform.Win64 && inQuoteType == EQuoteType.Double)
				{
					processed = "\"" + processed + "\"";
				}
				else
				{
					processed = "'" + processed + "'";
				}
			}

			return processed;
		}

		private string MakeUnquotedPathString(FileSystemReference inRef, EPathType inPathType, DirectoryReference? inRelativeRoot = null)
		{
			return CommonMakePathString(inRef, inPathType, inRelativeRoot);
		}

		private string MakePathString(FileSystemReference inRef, bool inAbsolute = false, bool forceSkipQuotes = false)
		{
			if (forceSkipQuotes)
			{
				return MakeUnquotedPathString(inRef, inAbsolute ? EPathType.Absolute : EPathType.Relative, _projectRoot);
			}
			else
			{
				return MakeQuotedPathString(inRef, inAbsolute ? EPathType.Absolute : EPathType.Relative, _projectRoot);
			}
		}

		public VSCodeProjectFileGenerator(FileReference? inOnlyGameProject, CSharpProjectCache csharpProjCache)
			: base(inOnlyGameProject, csharpProjCache)
		{
			_projectRoot = Unreal.RootDirectory;
		}

		// TODO: Do we really need this instead of just using System.Text.Json?
		class JsonFile
		{
			public JsonFile()
			{
			}

			public void BeginRootObject()
			{
				BeginObject();
			}

			public void EndRootObject()
			{
				EndObject();
				if (_tabString.Length > 0)
				{
					throw new Exception("Called EndRootObject before all objects and arrays have been closed");
				}
			}

			public void BeginObject(string? name = null)
			{
				string prefix = name == null ? "" : Quoted(JsonWriter.EscapeString(name)) + ": ";
				_lines.Add(_tabString + prefix + "{");
				_tabString += "\t";
			}

			public void EndObject()
			{
				_lines[^1] = _lines[^1].TrimEnd(',');
				_tabString = _tabString.Remove(_tabString.Length - 1);
				_lines.Add(_tabString + "},");
			}

			public void BeginArray(string? name = null)
			{
				string prefix = name == null ? "" : Quoted(JsonWriter.EscapeString(name)) + ": ";
				_lines.Add(_tabString + prefix + "[");
				_tabString += "\t";
			}

			public void EndArray()
			{
				_lines[^1] = _lines[^1].TrimEnd(',');
				_tabString = _tabString.Remove(_tabString.Length - 1);
				_lines.Add(_tabString + "],");
			}

			public void AddField(string name, bool value)
			{
				_lines.Add(_tabString + Quoted(JsonWriter.EscapeString(name)) + ": " + (value ? "true" : "false") + ",");
			}

			public void AddField(string name, string value)
			{
				_lines.Add(_tabString + Quoted(JsonWriter.EscapeString(name)) + ": " + Quoted(JsonWriter.EscapeString(value)) + ",");
			}

			public void AddUnnamedField(string value)
			{
				_lines.Add(_tabString + Quoted(JsonWriter.EscapeString(value)) + ",");
			}

			public void Write(FileReference file)
			{
				_lines[^1] = _lines[^1].TrimEnd(',');
				FileReference.WriteAllLines(file, [.. _lines]);
			}

			private static string Quoted(string value)
			{
				return "\"" + value + "\"";
			}

			private readonly List<string> _lines = [];
			private string _tabString = "";
		}

		public override string ProjectFileExtension => ".vscode";

		public override void CleanProjectFiles(DirectoryReference inPrimaryProjectDirectory, string inPrimaryProjectName, DirectoryReference inIntermediateProjectFilesPath, ILogger logger)
		{
		}

		public override bool ShouldGenerateIntelliSenseData()
		{
			return !_noCompileCommands && !_useVSCodeExtension;
		}

		protected override ProjectFile AllocateProjectFile(FileReference initFilePath, DirectoryReference baseDir)
		{
			return new VSCodeProject(initFilePath, baseDir);
		}

		protected override bool WritePrimaryProjectFile(ProjectFile? ubtProject, PlatformProjectGeneratorCollection platformProjectGenerators, ILogger logger)
		{
			DirectoryReference vsCodeDir = DirectoryReference.Combine(PrimaryProjectPath, ".vscode");
			DirectoryReference.CreateDirectory(vsCodeDir);

			_foreignProject = !vsCodeDir.IsUnderDirectory(_projectRoot);

			List<ProjectFile> projects;

			if (_foreignProject)
			{
				projects = [];
				foreach (ProjectFile project in AllProjectFiles)
				{
					if (GameProjectName == project.ProjectFilePath.GetFileNameWithoutAnyExtensions())
					{
						projects.Add(project);
						break;
					}
				}
			}
			else
			{
				projects = [.. AllProjectFiles];
			}
			projects.Sort(CompareFileNames);

			ProjectData projectData = GatherProjectData(projects);

			WriteWorkspaceIgnoreFile(projects);
			WriteCppPropertiesFile(vsCodeDir, projectData);
			WriteWorkspaceFile(projectData);

			if (_foreignProject && IncludeEngineSource)
			{
				// for installed builds we need to write the cpp properties file under the installed engine as well for intellisense to work
				DirectoryReference vsCodeDirectory = DirectoryReference.Combine(Unreal.RootDirectory, ".vscode");
				WriteCppPropertiesFile(vsCodeDirectory, GatherProjectData(GetEngineRootProjects(projects)));
			}

			return true;
		}

		/// <summary>
		/// Gets the projects of the C++ properties file under the engine root that a project outside the engine folder writes, so that engine source files get entries too
		/// </summary>
		/// <param name="gameProjects">The projects of the C++ properties file of the game</param>
		/// <returns>The game projects and the engine project, in file name order</returns>
		internal List<ProjectFile> GetEngineRootProjects(List<ProjectFile> gameProjects)
		{
			List<ProjectFile> projects = [.. gameProjects.Union(AllProjectFiles.Where(x => x.ProjectFilePath.GetFileNameWithoutAnyExtensions() == EngineProjectFileNameBase))];
			projects.Sort(CompareFileNames);
			return projects;
		}

		/// <summary>
		/// Compares the file names of two projects ordinally
		/// </summary>
		/// <param name="a">The first project</param>
		/// <param name="b">The second project</param>
		/// <returns>The ordinal comparison of the file names</returns>
		private static int CompareFileNames(ProjectFile a, ProjectFile b)
		{
			return String.Compare(a.ProjectFilePath.GetFileName(), b.ProjectFilePath.GetFileName(), StringComparison.Ordinal);
		}
		private class BuildTarget
		{
			public readonly string Name;
			public readonly TargetType Type;
			public readonly UnrealTargetPlatform Platform;
			public readonly UnrealTargetConfiguration Configuration;
			public readonly CppStandardVersion CppStandard;
			public readonly FileReference CompilerPath;
			public readonly WindowsCompiler Compiler;
			public readonly DirectoryReference? SysRootPath;
			public readonly Dictionary<DirectoryReference, string> ModuleCommandLines;

			public BuildTarget(string inName, TargetType inType, UnrealTargetPlatform inPlatform, UnrealTargetConfiguration inConfiguration, CppStandardVersion inCppStandard, FileReference inCompilerPath, WindowsCompiler inCompiler, DirectoryReference? inSysRootPath, Dictionary<DirectoryReference, string> inModulesCommandLines)
			{
				Name = inName;
				Type = inType;
				Platform = inPlatform;
				Configuration = inConfiguration;
				CppStandard = inCppStandard;
				CompilerPath = inCompilerPath;
				Compiler = inCompiler;
				SysRootPath = inSysRootPath;
				ModuleCommandLines = inModulesCommandLines;
			}

			public override string ToString()
			{
				return Name.ToString() + " " + Type.ToString();
			}
		}

		/// <inheritdoc/>
		protected override void AddTargetForIntellisense(TargetModel model, IReadOnlyList<TargetModuleEnvironment> modules, ILogger logger)
		{
			base.AddTargetForIntellisense(model, modules, logger);

			if (modules.Count == 0)
			{
				return;
			}

			UEBuildTarget target = model.Target;
			bool usingClang = true;
			bool usingMachineOptions = true;
			FileReference compilerPath;
			WindowsCompiler compiler = WindowsCompiler.Default;
			DirectoryReference? sysRootPath = null;
			DirectoryReference? clangResourceDir = null;
			if (OperatingSystem.IsWindows() && target.Platform == UnrealTargetPlatform.Win64)
			{
				VCEnvironment? environment = target.Rules.WindowsPlatform.Environment;
				if (environment == null)
				{
					return;
				}
				compilerPath = environment.CompilerPath;
				compiler = target.Rules.WindowsPlatform.Compiler;
				usingClang = false;
				usingMachineOptions = compiler.IsClang();
				clangResourceDir = compiler.IsClang() ? environment.ClangResourceDir : null;
			}
			else if (OperatingSystem.IsWindows())
			{
				VCEnvironment environment = VCEnvironment.Create(WindowsPlatform.GetDefaultCompiler(null, target.Rules.WindowsPlatform.Architecture, logger, true), WindowsCompiler.Default, target.Platform, target.Rules.WindowsPlatform.Architecture, null, null, target.Rules.WindowsPlatform.WindowsSdkVersion, null, target.Rules.WindowsPlatform.bUseCPPWinRT, target.Rules.WindowsPlatform.bAllowRadLinker, target.Rules.WindowsPlatform.bAllowRadObj, logger);
				compilerPath = environment.CompilerPath;
				usingClang = false;
				usingMachineOptions = false;
				compiler = environment.Compiler;
			}
			else if (OperatingSystem.IsLinux())
			{
				string? clangPath = LinuxCommon.WhichClang(logger);
				if (clangPath == null)
				{
					return;
				}
				compilerPath = new(clangPath);
				string? internalSDKPath = UEBuildPlatform.GetSDK(UnrealTargetPlatform.Linux)?.GetInternalSDKPath();
				if (!String.IsNullOrEmpty(internalSDKPath))
				{
					sysRootPath = DirectoryReference.FromString(internalSDKPath);
				}
			}
			else if (OperatingSystem.IsMacOS())
			{
				MacToolChainSettings settings = new(false, logger);
				compilerPath = FileReference.Combine(MacToolChainSettings.ToolchainDir, "clang++");
				sysRootPath = settings.GetSDKPath(UnrealArch.Host.Value);
			}
			else
			{
				return;
			}

			// we do not need to keep track of which binary the invocation belongs to, only which target, as such we join all binaries into a single set
			Dictionary<DirectoryReference, string> moduleDirectoryToCompileCommand = [];

			CppStandardVersion cppStandard = CppStandardVersion.EngineDefault;
			foreach (TargetModuleEnvironment moduleEnvironment in modules)
			{
				UEBuildModuleCPP module = moduleEnvironment.Module;
				moduleDirectoryToCompileCommand.TryAdd(module.ModuleDirectory, GetModuleCompileCommand(moduleEnvironment.CompileEnvironment, model.GetToolchainDefines(moduleEnvironment), usingClang, usingMachineOptions, clangResourceDir));
				if (module.Rules.CppStandard != null && module.Rules.CppStandard > cppStandard)
				{
					cppStandard = (CppStandardVersion)module.Rules.CppStandard;
				}
			}

			_buildTargets.Add(new BuildTarget(target.TargetName, target.TargetType, target.Platform, target.Configuration, cppStandard, compilerPath, compiler, sysRootPath, moduleDirectoryToCompileCommand));
		}

		/// <summary>
		/// Gets the compile command of a module: its forced includes with the PCH include last, the toolchain machine options if requested, the Clang resource directory if given, the toolchain definitions and undefinitions, the module definitions and the include paths, one argument per line
		/// </summary>
		/// <param name="moduleCompileEnvironment">The compile environment of the module</param>
		/// <param name="toolchainDefines">The toolchain defines of the module</param>
		/// <param name="usingClang">Whether the arguments take the clang form instead of the MSVC form</param>
		/// <param name="usingMachineOptions">Whether the command holds the toolchain machine options</param>
		/// <param name="clangResourceDir">The Clang resource directory of the toolchain, or null to omit it</param>
		/// <returns>The command text</returns>
		internal static string GetModuleCompileCommand(CppCompileEnvironment moduleCompileEnvironment, ToolchainDefines toolchainDefines, bool usingClang, bool usingMachineOptions, DirectoryReference? clangResourceDir)
		{
			List<FileReference> forceIncludePaths = [.. moduleCompileEnvironment.ForceIncludeFiles.Select(x => x.Location)];
			if (moduleCompileEnvironment.PrecompiledHeaderIncludeFilename != null)
			{
				forceIncludePaths.Add(moduleCompileEnvironment.PrecompiledHeaderIncludeFilename);
			}

			StringBuilder commandBuilder = new();

			foreach (FileReference forceIncludeFile in forceIncludePaths)
			{
				commandBuilder.AppendFormat("{0} \"{1}\" {2}", usingClang ? "-include" : "/FI", forceIncludeFile.FullName, Environment.NewLine);
			}
			if (usingMachineOptions)
			{
				foreach (string machineOption in toolchainDefines.MachineOptions)
				{
					commandBuilder.AppendFormat("{0} {1}", machineOption, Environment.NewLine);
				}
			}
			if (clangResourceDir != null)
			{
				commandBuilder.Append($"-resource-dir=\"{clangResourceDir.FullName}\" {Environment.NewLine}");
			}
			foreach (string definition in toolchainDefines.Definitions)
			{
				commandBuilder.AppendFormat("{0} \"{1}\" {2}", usingClang ? "-D" : "/D", definition, Environment.NewLine);
			}
			foreach (string undefinition in toolchainDefines.Undefinitions)
			{
				commandBuilder.AppendFormat("{0} \"{1}\" {2}", usingClang ? "-U" : "/U", undefinition, Environment.NewLine);
			}
			foreach (string definition in moduleCompileEnvironment.Definitions)
			{
				commandBuilder.AppendFormat("{0} \"{1}\" {2}", usingClang ? "-D" : "/D", definition, Environment.NewLine);
			}
			foreach (DirectoryReference includePath in moduleCompileEnvironment.UserIncludePaths)
			{
				commandBuilder.AppendFormat("{0} \"{1}\" {2}", usingClang ? "-I" : "/I", includePath, Environment.NewLine);
			}
			foreach (DirectoryReference includePath in moduleCompileEnvironment.SystemIncludePaths)
			{
				commandBuilder.AppendFormat("{0} \"{1}\" {2}", usingClang ? "-I" : "/I", includePath, Environment.NewLine);
			}
			return commandBuilder.ToString();
		}

		private class ProjectData
		{
			public enum EOutputType
			{
				Library,
				Exe,

				WinExe, // some projects have this so we need to read it, but it will be converted across to Exe so no code should handle it!
			}

			public class BuildProduct
			{
				public FileReference OutputFile { get; set; }
				public FileReference? UProjectFile { get; set; }
				public UnrealTargetConfiguration Config { get; set; }
				public UnrealTargetPlatform Platform { get; set; }
				public EOutputType OutputType { get; set; }

				public IDotnetProjectInfo? CSharpInfo { get; set; }

				public override string ToString()
				{
					return Platform.ToString() + " " + Config.ToString();
				}

				public BuildProduct(FileReference outputFile)
				{
					OutputFile = outputFile;
				}
			}

			public class Target
			{
				public string Name;
				public TargetType Type;
				// For native projects only
				public TargetRules? TargetRules;
				public List<BuildProduct> BuildProducts = [];

				public Target(Project inParentProject, TargetRules inTargetRules)
				{
					Name = inTargetRules.Name;
					Type = inTargetRules.Type;
					TargetRules = inTargetRules;
					inParentProject.Targets.Add(this);
				}
				public Target(Project inParentProject, string inName, TargetType inType)
				{
					Name = inName;
					Type = inType;
					inParentProject.Targets.Add(this);
				}

				public override string ToString()
				{
					return Name.ToString() + " " + Type.ToString();
				}
			}

			public class Project
			{
				public string Name;
				public ProjectFile SourceProject;
				public List<Target> Targets = [];

				public override string ToString()
				{
					return Name;
				}

				public Project(string name, ProjectFile sourceProject)
				{
					Name = name;
					SourceProject = sourceProject;
				}
			}

			public List<Project> NativeProjects = [];
			public List<Project> CSharpProjects = [];
			public List<Project> AllProjects = [];
		}

		/// <summary>
		/// The configurations of the build products of a C# project
		/// </summary>
		private static readonly UnrealTargetConfiguration[] s_csharpConfigurations = [UnrealTargetConfiguration.Debug, UnrealTargetConfiguration.Development];

		private ProjectData GatherProjectData(List<ProjectFile> inProjects)
		{
			PrefetchCSharpProjectInfo(inProjects);

			// The executables of the native entries are computed in parallel. The loop below takes them in entry order and rethrows a failure where the entry or target that caused it is reached.
			List<ProjectTargetMatrixEntry> entries = [];
			List<(int EntryCount, Exception? EnumerateException)> nativeTargets = CollectNativeEntries(inProjects, entries);
			(FileReference? Value, Exception? Exception)[] executables = ComputeInSlots(entries, entry => CombinationFacts.Create(entry).GetExecutable(ExecutablePathPolicy.VSCode).File);
			int nextTarget = 0;
			int nextSlot = 0;

			ProjectData projectData = new();

			foreach (ProjectFile project in inProjects)
			{
				// Create new project record
				ProjectData.Project newProject = new(project.ProjectFilePath.GetFileNameWithoutExtension(), project);

				projectData.AllProjects.Add(newProject);

				// Add into the correct easy-access list
				if (project is VSCodeProject)
				{
					foreach (ProjectTarget target in project.ProjectTargets.OfType<ProjectTarget>())
					{
						ProjectData.Target newTarget = new(newProject, target.TargetRules ?? throw new BuildException("Target {0} has no rules", target.Name));

						(int entryCount, Exception? enumerateException) = nativeTargets[nextTarget++];
						for (int slot = nextSlot; slot < nextSlot + entryCount; slot++)
						{
							ProjectTargetMatrixEntry entry = entries[slot];
							(FileReference? file, Exception? exception) = executables[slot];
							if (exception != null)
							{
								ExceptionDispatchInfo.Capture(exception).Throw();
							}
							FileReference executable = file ?? throw new BuildException("Target {0} has no executable", target.Name);
							newTarget.BuildProducts.Add(new ProjectData.BuildProduct(executable)
							{
								Platform = entry.Platform,
								Config = entry.Configuration,
								UProjectFile = target.UnrealProjectFilePath,
								OutputType = ProjectData.EOutputType.Exe,
								CSharpInfo = null
							});
						}
						nextSlot += entryCount;

						if (enumerateException != null)
						{
							ExceptionDispatchInfo.Capture(enumerateException).Throw();
						}
					}

					projectData.NativeProjects.Add(newProject);
				}
				else
				{
					VCSharpProjectFile vcSharpProject = (VCSharpProjectFile)project;

					string projectName = project.ProjectFilePath.GetFileNameWithoutExtension();

					ProjectData.Target target = new(newProject, projectName, TargetType.Program);

					foreach (UnrealTargetConfiguration config in s_csharpConfigurations)
					{
						IDotnetProjectInfo? info = vcSharpProject.GetProjectInfo(config)!;

						{
							ProjectData.EOutputType outputType;
							string? outputTypeName;
							if (info.Properties.TryGetValue("OutputType", out outputTypeName))
							{
								outputType = (ProjectData.EOutputType)Enum.Parse(typeof(ProjectData.EOutputType), outputTypeName);
							}
							else
							{
								outputType = ProjectData.EOutputType.Library;
							}

							if (outputType == ProjectData.EOutputType.WinExe)
							{
								outputType = ProjectData.EOutputType.Exe;
							}

							DirectoryReference outputPath = info.GetOutputDir(vcSharpProject.ProjectFilePath.Directory);
							FileReference? outputFile = null;
							HashSet<FileReference> projectBuildProducts = [];
							info.FindCompiledBuildProducts(outputPath, projectBuildProducts);
							foreach (FileReference projectBuildProduct in projectBuildProducts)
							{
								if ((outputType == ProjectData.EOutputType.Exe && projectBuildProduct.GetExtension() == _frameworkExecutableExtension) ||
									(outputType == ProjectData.EOutputType.Library && projectBuildProduct.GetExtension() == _frameworkLibraryExtension))
								{
									outputFile = projectBuildProduct;
									break;
								}
							}

							if (outputFile != null)
							{
								target.BuildProducts.Add(new ProjectData.BuildProduct(outputFile)
								{
									Platform = _hostPlatform,
									Config = config,
									OutputType = outputType,
									CSharpInfo = info
								});
							}
						}
					}

					projectData.CSharpProjects.Add(newProject);
				}
			}

			return projectData;
		}

		/// <summary>
		/// Evaluates the C# project data of each configuration in <see cref="s_csharpConfigurations"/> for every distinct C# project in parallel, which fills the project info cache of each project
		/// </summary>
		/// <param name="inProjects">The projects, of which only the C# projects are read</param>
		private static void PrefetchCSharpProjectInfo(List<ProjectFile> inProjects)
		{
			List<VCSharpProjectFile> csharpProjects = [.. inProjects.OfType<VCSharpProjectFile>().DistinctBy(x => x.ProjectFilePath)];
			Parallel2.ForEach(csharpProjects, csharpProject =>
			{
				foreach (UnrealTargetConfiguration config in s_csharpConfigurations)
				{
					try
					{
						csharpProject.GetProjectInfo(config);
					}
					catch (Exception)
					{
						// The cache keeps no failed evaluation, so the next read of this configuration evaluates it again and throws there
					}
				}
			});
		}

		/// <summary>
		/// Collects the project target matrix entries of the targets of the native projects, in project and target order, up to the first target without rules or whose enumeration throws
		/// </summary>
		/// <param name="inProjects">The projects</param>
		/// <param name="entries">Receives the entries of every collected target, in order</param>
		/// <returns>For each collected target, the number of its entries and the exception that its enumeration threw, or null</returns>
		private List<(int EntryCount, Exception? EnumerateException)> CollectNativeEntries(List<ProjectFile> inProjects, List<ProjectTargetMatrixEntry> entries)
		{
			List<(int EntryCount, Exception? EnumerateException)> nativeTargets = [];
			UnrealTargetConfiguration[] configs = (UnrealTargetConfiguration[])Enum.GetValues(typeof(UnrealTargetConfiguration));
			foreach (VSCodeProject project in inProjects.OfType<VSCodeProject>())
			{
				foreach (ProjectTarget target in project.ProjectTargets.OfType<ProjectTarget>())
				{
					if (target.TargetRules == null)
					{
						return nativeTargets;
					}

					int firstEntry = entries.Count;
					try
					{
						foreach (ProjectTargetMatrixEntry entry in ProjectTargetMatrix.Enumerate(ProjectTargetMatrixPolicy.VSCode(_hostPlatform), configs, SupportedPlatforms, [target]))
						{
							entries.Add(entry);
						}
					}
					catch (Exception ex)
					{
						nativeTargets.Add((entries.Count - firstEntry, ex));
						return nativeTargets;
					}
					nativeTargets.Add((entries.Count - firstEntry, null));
				}
			}
			return nativeTargets;
		}

		/// <summary>
		/// Computes a result for every item in parallel
		/// </summary>
		/// <typeparam name="TItem">The type of an item</typeparam>
		/// <typeparam name="TResult">The type of a result</typeparam>
		/// <param name="items">The items</param>
		/// <param name="compute">Computes the result of one item</param>
		/// <returns>One slot per item, in item order, with the result of the item, or default and the exception that computing it threw</returns>
		internal static (TResult? Value, Exception? Exception)[] ComputeInSlots<TItem, TResult>(IReadOnlyList<TItem> items, Func<TItem, TResult> compute)
		{
			(TResult? Value, Exception? Exception)[] slots = new (TResult?, Exception?)[items.Count];
			Parallel2.For(0, items.Count, index =>
			{
				try
				{
					slots[index] = (compute(items[index]), null);
				}
				catch (Exception ex)
				{
					slots[index] = (default, ex);
				}
			});
			return slots;
		}

		private void WriteCppPropertiesFile(DirectoryReference outputDirectory, ProjectData projects)
		{
			DirectoryReference.CreateDirectory(outputDirectory);

			JsonFile outFile = new();

			outFile.BeginRootObject();
			{
				outFile.BeginArray("configurations");
				{
					HashSet<FileReference> allSourceFiles = [];
					Dictionary<DirectoryReference, (FileReference CompilerPath, string CommandLine)> allModuleCommandLines = [];
					FileReference? compilerPath = null;
					WindowsCompiler compiler = WindowsCompiler.Default;
					DirectoryReference? sysRootPath = null;
					CppStandardVersion cppStandard = CppStandardVersion.Default;

					foreach (ProjectData.Project project in projects.AllProjects)
					{
						allSourceFiles.UnionWith(project.SourceProject.SourceFiles.Select(x => x.Reference));

						foreach (ProjectData.Target projectTarget in project.Targets)
						{
							BuildTarget? buildTarget = _buildTargets.FirstOrDefault(target => target.Name == projectTarget.Name);

							// we do not generate intellisense for every target, as that just causes a lot of redundancy, as such we will not find a mapping for a lot of the targets
							if (buildTarget == null)
							{
								continue;
							}

							string name = String.Format("{0} {1} {2} {3} ({4})", projectTarget.Name, projectTarget.Type, buildTarget.Platform, buildTarget.Configuration, project.Name);
							WriteConfiguration(name, $"{project.Name}_{projectTarget.Name}", project.SourceProject.SourceFiles.Select(x => x.Reference), buildTarget.CppStandard, buildTarget.CompilerPath, buildTarget.Compiler, buildTarget.SysRootPath, buildTarget.ModuleCommandLines.ToDictionary(x => x.Key, x => (buildTarget.CompilerPath, x.Value)), outFile, outputDirectory);

							if (compilerPath == null)
							{
								compilerPath = buildTarget.CompilerPath;
								compiler = buildTarget.Compiler;
							}

							foreach (KeyValuePair<DirectoryReference, string> pair in buildTarget.ModuleCommandLines)
							{
								if (!allModuleCommandLines.ContainsKey(pair.Key))
								{
									allModuleCommandLines[pair.Key] = (buildTarget.CompilerPath, pair.Value);
								}
							}

							if (buildTarget.CppStandard > cppStandard)
							{
								cppStandard = buildTarget.CppStandard;
							}
							if (buildTarget.SysRootPath != null)
							{
								sysRootPath = buildTarget.SysRootPath;
							}
						}
					}

					string defaultConfigName;
					if (_hostPlatform == UnrealTargetPlatform.Linux)
					{
						defaultConfigName = "Linux";
					}
					else if (_hostPlatform == UnrealTargetPlatform.Mac)
					{
						defaultConfigName = "Mac";
					}
					else
					{
						defaultConfigName = "Win32";
					}

					WriteConfiguration(defaultConfigName, "Default", allSourceFiles, cppStandard, compilerPath, compiler, sysRootPath, allModuleCommandLines, outFile, outputDirectory);
				}
				outFile.EndArray();
			}
			outFile.EndRootObject();

			outFile.Write(FileReference.Combine(outputDirectory, "c_cpp_properties.json"));
		}

		private void WriteConfiguration(string name, string compileCommandsName, IEnumerable<FileReference> sourceFiles, CppStandardVersion cppStandard, FileReference? compilerPath, WindowsCompiler compiler, DirectoryReference? sysRootPath, Dictionary<DirectoryReference, (FileReference CompilerPath, string CommandLine)> moduleCommandLines, JsonFile outFile, DirectoryReference outputDirectory)
		{
			outFile.BeginObject();

			outFile.AddField("name", name);
			if (compilerPath != null)
			{
				outFile.AddField("compilerPath", compilerPath.FullName);
			}

			if (_hostPlatform == UnrealTargetPlatform.Mac)
			{
				string sysRoot = sysRootPath != null ? sysRootPath.FullName : "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk";
				outFile.BeginArray("compilerArgs");
				{
					outFile.AddUnnamedField("-isysroot");
					outFile.AddUnnamedField(sysRoot);
				}
				outFile.EndArray();

				outFile.BeginArray("macFrameworkPath");
				{
					outFile.AddUnnamedField(sysRoot + "/System/Library/Frameworks");
				}
				outFile.EndArray();
			}
			else if (sysRootPath != null)
			{
				outFile.BeginArray("compilerArgs");
				{
					outFile.AddUnnamedField("-isysroot");
					outFile.AddUnnamedField(sysRootPath.FullName);
				}
				outFile.EndArray();
			}

			outFile.AddField("cStandard", "c17");

			switch (cppStandard)
			{
				default:
				case CppStandardVersion.Cpp20:
					outFile.AddField("cppStandard", "c++20");
					break;
				case CppStandardVersion.Cpp23:
					outFile.AddField("cppStandard", "c++23");
					break;
				case CppStandardVersion.Cpp26:
				case CppStandardVersion.Latest:
					outFile.AddField("cppStandard", "c++26");
					break;
			}

			outFile.AddField("intelliSenseMode", GetIntelliSenseMode(_hostPlatform, compiler, UnrealArch.Host.Value));

			if (_useVSCodeExtension)
			{
				outFile.AddField("configurationProvider", "epic.ue");
			}

			if (ShouldGenerateIntelliSenseData() && compilerPath != null)
			{
				FileReference compileCommands = FileReference.Combine(outputDirectory, $"compileCommands_{compileCommandsName}.json");
				WriteCompileCommands(compileCommands, sourceFiles, moduleCommandLines);
				outFile.AddField("compileCommands", MakePathString(compileCommands, inAbsolute: true, forceSkipQuotes: true));
			}

			outFile.EndObject();
		}

		/// <summary>
		/// Gets the IntelliSense mode of a C++ configuration
		/// </summary>
		/// <param name="hostPlatform">The host platform</param>
		/// <param name="compiler">The Windows compiler of the target</param>
		/// <param name="architecture">The host architecture</param>
		/// <returns>The IntelliSense mode, such as msvc-x64, windows-clang-x64 or clang-arm64</returns>
		internal static string GetIntelliSenseMode(UnrealTargetPlatform hostPlatform, WindowsCompiler compiler, UnrealArch architecture)
		{
			string compilerPrefix = "clang";
			if (hostPlatform == UnrealTargetPlatform.Win64)
			{
				compilerPrefix = compiler.IsClang() ? "windows-clang" : "msvc";
			}
			string archSuffix = architecture.bIsX64 ? "x64" : "arm64";
			return $"{compilerPrefix}-{archSuffix}";
		}

		private void WriteNativeTaskDeployAndroid(JsonFile outFile, ProjectData.Target target, ProjectData.BuildProduct buildProduct)
		{
			if (buildProduct.UProjectFile == null)
			{
				return;
			}

			string[] configTypes = ["Cook+Deploy", "Cook", "Deploy"];

			foreach (string configType in configTypes)
			{
				outFile.BeginObject();
				{
					string taskName = String.Format("{0} {1} {2} {3}", target.Name, buildProduct.Platform.ToString(), buildProduct.Config, configType);
					outFile.AddField("label", taskName);
					outFile.AddField("group", "build");

					outFile.AddField("command", MakePathString(BuildScriptResolver.GetScript(BuildScriptKind.RunUAT, _hostPlatform)));

					outFile.BeginArray("args");
					{
						outFile.AddUnnamedField("BuildCookRun");
						outFile.AddUnnamedField("-ScriptsForProject=" + buildProduct.UProjectFile.ToNormalizedPath());
						outFile.AddUnnamedField("-Project=" + buildProduct.UProjectFile.ToNormalizedPath());
						outFile.AddUnnamedField("-noP4");
						outFile.AddUnnamedField(String.Format("-ClientConfig={0}", buildProduct.Config.ToString()));
						outFile.AddUnnamedField(String.Format("-ServerConfig={0}", buildProduct.Config.ToString()));
						outFile.AddUnnamedField("-NoCompileEditor");
						outFile.AddUnnamedField(String.Format("-Platform={0}", buildProduct.Platform.ToString()));
						outFile.AddUnnamedField(String.Format("-TargetPlatform={0}", buildProduct.Platform.ToString()));
						outFile.AddUnnamedField("-Compressed");
						outFile.AddUnnamedField("-IterativeCooking");
						outFile.AddUnnamedField("-IterativeDeploy");
						switch (configType)
						{
							case "Cook+Deploy":
								{
									outFile.AddUnnamedField("-Cook");
									outFile.AddUnnamedField("-Stage");
									outFile.AddUnnamedField("-Deploy");
									break;
								}
							case "Cook":
								{
									outFile.AddUnnamedField("-Cook");
									break;
								}
							case "Deploy":
								{
									outFile.AddUnnamedField("-DeploySoToDevice");
									outFile.AddUnnamedField("-SkipCook");
									outFile.AddUnnamedField("-Stage");
									outFile.AddUnnamedField("-Deploy");
									break;
								}
						}
					}
					outFile.EndArray();
					outFile.BeginArray("dependsOn");
					{
						switch (configType)
						{
							case "Cook+Deploy":
							case "Cook":
								{
									outFile.AddUnnamedField(String.Format("{0}Editor {1} Development Build", target.Name, _hostPlatform.ToString()));
									outFile.AddUnnamedField(String.Format("{0} {1} {2} Build", target.Name, buildProduct.Platform.ToString(), buildProduct.Config));
									break;
								}
							default:
								{
									outFile.AddUnnamedField(String.Format("{0} {1} {2} Build", target.Name, buildProduct.Platform.ToString(), buildProduct.Config));
									break;
								}
						}
					}
					outFile.EndArray();

					outFile.AddField("type", "shell");

					outFile.BeginObject("options");
					{
						outFile.AddField("cwd", MakeUnquotedPathString(_projectRoot, EPathType.Absolute));
					}
					outFile.EndObject();
				}
				outFile.EndObject();
			}
		}

		private void WriteCompileCommands(FileReference compileCommandsFile, IEnumerable<FileReference> sourceFiles,
			Dictionary<DirectoryReference, (FileReference CompilerPath, string CommandLine)> moduleCommandLines)
		{
			// this creates a compileCommands.json
			// see VsCode Docs - https://code.visualstudio.com/docs/cpp/c-cpp-properties-schema-reference (compileCommands attribute)
			// and the clang format description https://clang.llvm.org/docs/JSONCompilationDatabase.html

			using (JsonWriter writer = new(compileCommandsFile))
			{
				writer.WriteArrayStart();

				DirectoryReference responseFileDir = DirectoryReference.Combine(compileCommandsFile.Directory, compileCommandsFile.GetFileNameWithoutExtension());
				DirectoryReference.CreateDirectory(responseFileDir);

				Dictionary<DirectoryReference, (FileReference ResponseFile, FileReference CompilerPath)?> directoryToResponseFile = [];
				foreach (KeyValuePair<DirectoryReference, (FileReference CompilerPath, string CommandLine)> pair in moduleCommandLines)
				{
					FileReference responseFile = FileReference.Combine(responseFileDir, String.Format("{0}.{1}.rsp", pair.Key.GetDirectoryName(), directoryToResponseFile.Count));
					FileReference.WriteAllText(responseFile, pair.Value.CommandLine);
					directoryToResponseFile.Add(pair.Key, (responseFile, pair.Value.CompilerPath));
				}

				IEnumerable<FileReference> sourceFilesForClangCompilationDatabase = sourceFiles
					.Where(x => x.HasExtension(".cpp") || x.HasExtension(".cc") || x.HasExtension(".cxx") || x.HasExtension(".c"))
					.OrderBy(x => x.FullName);
				foreach (FileReference file in sourceFilesForClangCompilationDatabase)
				{
					DirectoryReference directory = file.Directory;

					(FileReference ResponseFile, FileReference CompilerPath)? moduleCommand = null;
					if (!directoryToResponseFile.TryGetValue(directory, out moduleCommand))
					{
						for (DirectoryReference? parentDir = directory; parentDir != null && parentDir != Unreal.RootDirectory; parentDir = parentDir.ParentDirectory)
						{
							if (directoryToResponseFile.TryGetValue(parentDir, out moduleCommand))
							{
								break;
							}
						}
						directoryToResponseFile[directory] = moduleCommand;
					}

					if (moduleCommand == null)
					{
						// no compiler command associated with the file, will happen for any file that is not a C++ file and is not an error
						continue;
					}

					writer.WriteObjectStart();
					writer.WriteValue("file", MakePathString(file, inAbsolute: true, forceSkipQuotes: true));
					writer.WriteArrayStart("arguments");
					writer.WriteValue(MakePathString(moduleCommand.Value.CompilerPath, inAbsolute: true, forceSkipQuotes: true));
					writer.WriteValue($"@{MakePathString(moduleCommand.Value.ResponseFile, inAbsolute: true, forceSkipQuotes: true)}");
					writer.WriteArrayEnd();
					writer.WriteValue("directory", Unreal.EngineSourceDirectory.ToString());
					writer.WriteObjectEnd();
				}
				writer.WriteArrayEnd();
			}
		}

		/// <summary>
		/// Gets the script and flag arguments of a native build or clean task
		/// </summary>
		/// <param name="hostPlatform">The host platform</param>
		/// <param name="clean">Whether the task cleans the target</param>
		/// <returns>The clean script of the host with no flag arguments if the host has one, else the build script of the host with the flag arguments of the task</returns>
		/// <exception cref="ArgumentException">The host has no build script</exception>
		internal static (FileReference Script, IReadOnlyList<string> FlagArguments) GetNativeTaskCommand(UnrealTargetPlatform hostPlatform, bool clean)
		{
			if (clean && BuildScriptResolver.TryGetScript(BuildScriptKind.Clean, hostPlatform, out FileReference? cleanScript))
			{
				return (cleanScript, []);
			}
			return (BuildScriptResolver.GetScript(BuildScriptKind.Build, hostPlatform), BuildScriptArguments.GetFlagArgumentList(clean ? BuildScriptFlags.Clean : BuildScriptFlags.None));
		}

		private void WriteNativeTask(ProjectData.Project inProject, JsonFile outFile)
		{
			string[] commands = ["Build", "Rebuild", "Clean"];

			foreach (ProjectData.Target target in inProject.Targets)
			{
				foreach (ProjectData.BuildProduct buildProduct in target.BuildProducts)
				{
					foreach (string baseCommand in commands)
					{
						string command = baseCommand == "Rebuild" ? "Build" : baseCommand;
						string taskName = String.Format("{0} {1} {2} {3}", target.Name, buildProduct.Platform.ToString(), buildProduct.Config, baseCommand);
						string cleanTaskName = String.Format("{0} {1} {2} {3}", target.Name, buildProduct.Platform.ToString(), buildProduct.Config, "Clean");

						outFile.BeginObject();
						{
							outFile.AddField("label", taskName);
							outFile.AddField("group", "build");

							(FileReference script, IReadOnlyList<string> flagArguments) = GetNativeTaskCommand(_hostPlatform, command == "Clean");
							outFile.AddField("command", MakePathString(script));

							outFile.BeginArray("args");
							{
								outFile.AddUnnamedField(target.Name);
								outFile.AddUnnamedField(buildProduct.Platform.ToString());
								outFile.AddUnnamedField(buildProduct.Config.ToString());
								if (_foreignProject)
								{
									outFile.AddUnnamedField(MakeUnquotedPathString(buildProduct.UProjectFile!, EPathType.Relative, null));
								}
								outFile.AddUnnamedField("-waitmutex");

								foreach (string flagArgument in flagArguments)
								{
									outFile.AddUnnamedField(flagArgument);
								}
							}
							outFile.EndArray();
							outFile.AddField("problemMatcher", "$msCompile");
							if (!_foreignProject || baseCommand == "Rebuild")
							{
								outFile.BeginArray("dependsOn");
								{
									if (!_foreignProject)
									{
										if (command == "Build" && target.Type == TargetType.Editor)
										{
											outFile.AddUnnamedField("ShaderCompileWorker " + _hostPlatform.ToString() + " Development Build");
										}
										else
										{
											outFile.AddUnnamedField("UnrealBuildTool " + _hostPlatform.ToString() + " Development Build");
										}
									}

									if (baseCommand == "Rebuild")
									{
										outFile.AddUnnamedField(cleanTaskName);
									}
								}
								outFile.EndArray();
							}

							outFile.AddField("type", "shell");

							outFile.BeginObject("options");
							{
								outFile.AddField("cwd", MakeUnquotedPathString(_projectRoot, EPathType.Absolute));
							}
							outFile.EndObject();
						}
						outFile.EndObject();

						if (buildProduct.Platform == UnrealTargetPlatform.Android && baseCommand.Equals("Build", StringComparison.Ordinal))
						{
							WriteNativeTaskDeployAndroid(outFile, target, buildProduct);
						}
					}
				}
			}
		}

		private void WriteCSharpTask(ProjectData.Project inProject, JsonFile outFile)
		{
			string[] commands = ["Build", "Clean"];

			foreach (ProjectData.Target target in inProject.Targets)
			{
				foreach (ProjectData.BuildProduct buildProduct in target.BuildProducts)
				{
					foreach (string command in commands)
					{
						string taskName = String.Format("{0} {1} {2} {3}", target.Name, buildProduct.Platform, buildProduct.Config, command);

						outFile.BeginObject();
						{
							outFile.AddField("label", taskName);
							outFile.AddField("group", "build");
							outFile.AddField("command", MakePathString(Unreal.DotnetPath));
							outFile.BeginArray("args");
							{
#pragma warning disable CA1308 // Normalize strings to uppercase - preserve existing behaviour as it may be case-sensitive
								outFile.AddUnnamedField(command.ToLowerInvariant());
#pragma warning restore CA1308

								outFile.AddUnnamedField("--configuration");
								outFile.AddUnnamedField(buildProduct.Config.ToString());
								outFile.AddUnnamedField(MakeUnquotedPathString(buildProduct.CSharpInfo!.ProjectPath, EPathType.Absolute));
							}
							outFile.EndArray();

							outFile.AddField("problemMatcher", "$msCompile");
							outFile.AddField("type", "shell");

							outFile.BeginObject("options");
							{
								outFile.AddField("cwd", MakeUnquotedPathString(_projectRoot, EPathType.Absolute));
								outFile.BeginObject("env");
								{
									outFile.AddField("PATH", $"{Unreal.DotnetDirectory}{Path.PathSeparator}${{env:PATH}}");
									outFile.AddField("DOTNET_MULTILEVEL_LOOKUP", "0");
									outFile.AddField("DOTNET_ROLL_FORWARD", "LatestMajor");
								}
								outFile.EndObject();
							}
							outFile.EndObject();
						}
						outFile.EndObject();
					}
				}
			}

			if (inProject.Name.Equals("AutomationTool", StringComparison.OrdinalIgnoreCase))
			{
				WriteAutomationScriptTask(inProject, outFile);
			}
		}

		private void WriteAutomationScriptTask(ProjectData.Project inProject, JsonFile outFile)
		{
			string[] commands = ["Build"];

			foreach (ProjectData.Target target in inProject.Targets)
			{
				foreach (ProjectData.BuildProduct buildProduct in target.BuildProducts.Where(x => x.OutputType == ProjectData.EOutputType.Exe))
				{
					foreach (string command in commands)
					{
						string taskName = String.Format("{0}+Scripts {1} {2} {3}", target.Name, buildProduct.Platform, buildProduct.Config, command);
						string dependsOnTaskName = String.Format("{0} {1} {2} {3}", target.Name, buildProduct.Platform, buildProduct.Config, command);

						outFile.BeginObject();
						{
							outFile.AddField("label", taskName);
							outFile.AddField("group", "build");
							outFile.AddField("command", MakePathString(buildProduct.OutputFile));
							outFile.BeginArray("args");
							{
								outFile.AddUnnamedField("-list");
							}
							outFile.EndArray();
							outFile.BeginArray("dependsOn");
							{
								outFile.AddUnnamedField(dependsOnTaskName);
							}
							outFile.EndArray();

							outFile.AddField("problemMatcher", "$msCompile");
							outFile.AddField("type", "shell");

							outFile.BeginObject("options");
							{
								outFile.AddField("cwd", MakeUnquotedPathString(_projectRoot, EPathType.Absolute));
								outFile.BeginObject("env");
								{
									outFile.AddField("PATH", $"{Unreal.DotnetDirectory}{Path.PathSeparator}${{env:PATH}}");
									outFile.AddField("DOTNET_MULTILEVEL_LOOKUP", "0");
									outFile.AddField("DOTNET_ROLL_FORWARD", "LatestMajor");
								}
								outFile.EndObject();
							}
							outFile.EndObject();
						}
						outFile.EndObject();
					}
				}
			}
		}

		private void WriteTasks(JsonFile outFile, ProjectData projectData)
		{
			outFile.AddField("version", "2.0.0");

			outFile.BeginArray("tasks");
			{
				if (!_useVSCodeExtension)
				{
					foreach (ProjectData.Project nativeProject in projectData.NativeProjects)
					{
						WriteNativeTask(nativeProject, outFile);
					}
				}

				foreach (ProjectData.Project csharpProject in projectData.CSharpProjects)
				{
					WriteCSharpTask(csharpProject, outFile);
				}

				outFile.EndArray();
			}
		}

		private void WriteNativeLaunchConfigAndroidOculus(JsonFile outFile, ProjectData.Target target, ProjectData.BuildProduct buildProduct)
		{
			ConfigHierarchy ini = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, DirectoryReference.FromFile(buildProduct.UProjectFile), buildProduct.Platform);

			// Check if packaging for Meta Quest
			bool boolResult = ini.GetBool("/Script/AndroidRuntimeSettings.AndroidRuntimeSettings", "bPackageForMetaQuest", out bool packageForMetaQuest);
			if (!boolResult || !packageForMetaQuest)
			{
				return;
			}

			// Get package name
			string packageName;
			ini.GetString("/Script/AndroidRuntimeSettings.AndroidRuntimeSettings", "PackageName", out packageName);
			if (packageName.Contains("[PROJECT]", StringComparison.Ordinal))
			{
				// project name must start with a letter
				if (!Char.IsLetter(target.Name[0]))
				{
					Trace.TraceWarning("Package name segments must all start with a letter. Please replace [PROJECT] with a valid name");
				}

				string projectName = target.Name;
				// hyphens not allowed so change them to underscores in project name
				if (projectName.Contains('-', StringComparison.Ordinal))
				{
					Trace.TraceWarning("Project name contained hyphens, converted to underscore");
					projectName = projectName.Replace("-", "_", StringComparison.Ordinal);
				}

				// check for special characters
				for (int index = 0; index < projectName.Length; index++)
				{
					char c = projectName[index];
					if (c != '.' && c != '_' && !Char.IsLetterOrDigit(c))
					{
						Trace.TraceWarning("Project name contains illegal characters (only letters, numbers, and underscore allowed); please replace [PROJECT] with a valid name");
						projectName = projectName.Replace(c, '_');
					}
				}

				packageName = packageName.Replace("[PROJECT]", projectName, StringComparison.Ordinal);
			}

			// Get store version
			int storeVersionArm64;
			ini.GetInt32("/Script/AndroidRuntimeSettings.AndroidRuntimeSettings", "StoreVersion", out int storeVersion);
			ini.GetInt32("/Script/AndroidRuntimeSettings.AndroidRuntimeSettings", "StoreVersionOffsetArm64", out int storeVersionOffsetArm64);
			storeVersionArm64 = storeVersion + storeVersionOffsetArm64;

			DirectoryReference symbolPathArm64 = DirectoryReference.Combine(
				buildProduct.OutputFile.Directory,
				target.Name + "_Symbols_v" + storeVersionArm64.ToString(),
				target.Name + "-arm64");

			string launchTaskName = String.Format("{0} {1} {2} Deploy", target.Name, buildProduct.Platform, buildProduct.Config);

			List<string> configTypes = ["Launch"];
			if (buildProduct.Config == UnrealTargetConfiguration.Development)
			{
				configTypes.Add("Attach");
			}

			foreach (string configType in configTypes)
			{
				outFile.BeginObject();
				{
					outFile.AddField("name", target.Name + " Oculus (" + buildProduct.Config.ToString() + ") " + configType);
#pragma warning disable CA1308 // Normalize strings to uppercase - should maintain compatibility with the output file schema
					outFile.AddField("request", configType.ToLowerInvariant());
#pragma warning restore CA1308
					if (configType == "Launch")
					{
						outFile.AddField("preLaunchTask", launchTaskName);
					}
					outFile.AddField("type", "fb-lldb");

					outFile.BeginObject("android");
					{
						outFile.BeginObject("application");
						{
							outFile.AddField("package", packageName);
							outFile.AddField("activity", "com.epicgames.unreal.GameActivity");
						}
						outFile.EndObject();

						outFile.BeginObject("lldbConfig");
						{
							outFile.BeginArray("librarySearchPaths");
							outFile.AddUnnamedField("\\\"" + symbolPathArm64.ToNormalizedPath() + "\\\"");
							outFile.EndArray();

							outFile.BeginArray("lldbPreTargetCreateCommands");
							FileReference dataFormatters = FileReference.Combine(_projectRoot, "Engine", "Extras", "LLDBDataFormatters", "UEDataFormatters_2ByteChars.py");
							outFile.AddUnnamedField("command script import \\\"" + dataFormatters.FullName.Replace("\\", "/", StringComparison.Ordinal) + "\\\"");
							outFile.EndArray();

							outFile.BeginArray("lldbPostTargetCreateCommands");
							//on Oculus devices, we use SIGILL for input redirection, so the debugger shouldn't catch it.
							outFile.AddUnnamedField("process handle --pass true --stop false --notify true SIGILL");
							outFile.EndArray();
						}
						outFile.EndObject();
					}
					outFile.EndObject();
				}
				outFile.EndObject();
			}
		}

		private void WriteNativeLaunchConfig(ProjectData.Project inProject, JsonFile outFile, ProjectData.Target target, ProjectData.BuildProduct buildProduct)
		{
			bool isLinux = buildProduct.Platform == UnrealTargetPlatform.Linux;
			List<string> types = ["Launch"];

			if (_addDebugAttachConfig && isLinux)
			{
				types.Add("Attach");
			}

			if (_addDebugCoreConfig && isLinux)
			{
				types.Add("Debug Core");
			}

			string launchTaskName = String.Format("{0} {1} {2} Build", target.Name, buildProduct.Platform, buildProduct.Config);

			foreach (string type in types)
			{
				outFile.BeginObject();
				{
					outFile.AddField("name", type + " " + target.Name + " (" + buildProduct.Config.ToString() + ")");
					outFile.AddField("request", (type == "Attach") ? "attach" : "launch");
					outFile.AddField("program", MakeUnquotedPathString(buildProduct.OutputFile, EPathType.Absolute));
					switch (type)
					{
						case "Launch":
							outFile.AddField("preLaunchTask", launchTaskName);
							break;
						case "Debug Core":
							outFile.AddField("coreDumpPath", "${input:coreFileName}");
							break;
						case "Attach":
							outFile.AddField("processId", "${command:pickProcess}");
							break;
					}

					if (type != "Attach")
					{
						outFile.BeginArray("args");
						{
							if (target.Type == TargetRules.TargetType.Editor)
							{
								if (inProject.Name != "UE")
								{
									if (_foreignProject)
									{
										outFile.AddUnnamedField(MakePathString(buildProduct.UProjectFile!, false, true));
									}
									else
									{
										outFile.AddUnnamedField(inProject.Name);
									}
								}
							}
						}
						outFile.EndArray();
					}

					/*
									DirectoryReference CWD = BuildProduct.OutputFile.Directory;
									while (HostPlatform == UnrealTargetPlatform.Mac && CWD != null && CWD.ToString().Contains(".app"))
									{
										CWD = CWD.ParentDirectory;
									}
									if (CWD != null)
									{
										OutFile.AddField("cwd", MakePathString(CWD, true, true));
									}
					*/
					outFile.AddField("cwd", MakeUnquotedPathString(_projectRoot, EPathType.Absolute));

					if (_hostPlatform == UnrealTargetPlatform.Win64)
					{
						outFile.AddField("stopAtEntry", false);
						outFile.AddField("console", "integratedTerminal");

						outFile.AddField("type", "cppvsdbg");
						outFile.AddField("visualizerFile", MakeUnquotedPathString(FileReference.Combine(_projectRoot, "Engine", "Extras", "VisualStudioDebugging", "Unreal.natvis"), EPathType.Absolute));
					}
					else if (_hostPlatform == UnrealTargetPlatform.Linux)
					{
						outFile.AddField("type", _linuxDebuggerType);
						outFile.AddField("visualizerFile", MakeUnquotedPathString(FileReference.Combine(_projectRoot, "Engine", "Extras", "VisualStudioDebugging", "Unreal.natvis"), EPathType.Absolute));
						outFile.AddField("showDisplayString", true);
					}
					else
					{
						outFile.AddField("type", "lldb");
					}

					if (target.TargetRules is not null)
					{ 
						Dictionary<DirectoryReference, DirectoryReference> sourceFileMap = GenerateSourceMap(target.TargetRules, buildProduct.UProjectFile);
						if (sourceFileMap.Count != 0)
						{
							// https://github.com/llvm/vscode-lldb/blob/3c2eb665730175c3dacf624d760c22e8837f1d7b/README.md?plain=1#L236
							// https://code.visualstudio.com/docs/cpp/launch-json-reference#_sourcefilemap
							// The documentation disagrees on whether this should be `sourceMap` or `sourceFileMap`.
							// From testing, lldb uses `sourceMap`, gdb uses 'sourceFileMap', so write both.
							WriteSourceMap(outFile, sourceFileMap, "sourceFileMap");
							WriteSourceMap(outFile, sourceFileMap, "sourceMap");
						}
					}
				}
				outFile.EndObject();
			}
		}

		private void WriteSourceMap(JsonFile outFile, Dictionary<DirectoryReference, DirectoryReference> sourceFileMap, string fieldName)
		{
			outFile.BeginObject(fieldName);

			foreach (KeyValuePair<DirectoryReference, DirectoryReference> entry in sourceFileMap)
			{
				outFile.AddField(
					MakeUnquotedPathString(entry.Key, EPathType.Absolute),
					MakeUnquotedPathString(entry.Value, EPathType.Absolute));
			}

			outFile.EndObject();
		}

		private void WriteNativeLaunchConfig(ProjectData.Project inProject, JsonFile outFile)
		{
			foreach (ProjectData.Target target in inProject.Targets)
			{
				foreach (ProjectData.BuildProduct buildProduct in target.BuildProducts)
				{
					if (buildProduct.Platform == _hostPlatform)
					{
						WriteNativeLaunchConfig(inProject, outFile, target, buildProduct);
					}
					else if (buildProduct.Platform == UnrealTargetPlatform.Android)
					{
						WriteNativeLaunchConfigAndroidOculus(outFile, target, buildProduct);
					}
				}
			}
		}

		private void WriteSingleCSharpLaunchConfig(JsonFile outFile, string inTaskName, string inBuildTaskName, FileReference inExecutable, string[]? inArgs)
		{
			outFile.BeginObject();
			{
				outFile.AddField("name", inTaskName);
				outFile.AddField("type", "coreclr");
				outFile.AddField("request", "launch");

				if (!String.IsNullOrEmpty(inBuildTaskName))
				{
					outFile.AddField("preLaunchTask", inBuildTaskName);
				}

				DirectoryReference cwd = _projectRoot;

				outFile.AddField("program", MakeUnquotedPathString(inExecutable, EPathType.Absolute));
				outFile.BeginArray("args");
				{
					if (inArgs != null)
					{
						foreach (string arg in inArgs)
						{
							outFile.AddUnnamedField(arg);
						}
					}
				}
				outFile.EndArray();
				outFile.BeginObject("env");
				{
					outFile.AddField("PATH", $"{Unreal.DotnetDirectory}{Path.PathSeparator}${{env:PATH}}");
					outFile.AddField("DOTNET_ROOT", Unreal.DotnetDirectory.FullName);
					outFile.AddField("DOTNET_HOST_PATH", Unreal.DotnetPath.FullName);
					outFile.AddField("DOTNET_MULTILEVEL_LOOKUP", "0");
					outFile.AddField("DOTNET_ROLL_FORWARD", "LatestMajor");
				}
				outFile.EndObject();
				if (_hostPlatform == UnrealTargetPlatform.Win64)
				{
					outFile.AddField("console", "integratedTerminal");
				}
				else
				{
					outFile.AddField("console", "internalConsole");
					outFile.AddField("internalConsoleOptions", "openOnSessionStart");
				}

				outFile.AddField("stopAtEntry", false);

				outFile.AddField("cwd", MakeUnquotedPathString(cwd, EPathType.Absolute));
			}
			outFile.EndObject();
		}

		private void WriteCSharpLaunchConfig(ProjectData.Project inProject, JsonFile outFile)
		{
			foreach (ProjectData.Target target in inProject.Targets)
			{
				foreach (ProjectData.BuildProduct buildProduct in target.BuildProducts)
				{
					if (buildProduct.OutputType == ProjectData.EOutputType.Exe)
					{
						string taskName = String.Format("{0} ({1})", target.Name, buildProduct.Config);
						string buildTaskName = String.Format("{0} {1} {2} Build", target.Name, _hostPlatform, buildProduct.Config);
						string[]? args = null;
						if (target.Name.Equals("AutomationTool", StringComparison.OrdinalIgnoreCase))
						{
							buildTaskName = String.Format("{0}+Scripts {1} {2} Build", target.Name, _hostPlatform, buildProduct.Config);
							args = ["-NoCompile"];
						}

						WriteSingleCSharpLaunchConfig(outFile, taskName, buildTaskName, buildProduct.OutputFile, args);
					}
				}
			}
		}

		private void WriteLaunch(JsonFile outFile, ProjectData projectData)
		{
			outFile.AddField("version", "0.2.0");
			if (_addDebugCoreConfig)
			{
				outFile.BeginArray("inputs");
				outFile.BeginObject();
				outFile.AddField("id", "coreFileName");
				outFile.AddField("type", "command");
				outFile.AddField("command", "filePicker.pick");
				outFile.BeginObject("args");
				outFile.AddField("masks", "core*");
				outFile.BeginObject("display");
				outFile.AddField("type", "fileRelativePath");
				outFile.AddField("detail", "filePath");
				outFile.EndObject();
				outFile.AddField("output", "filePath");
				outFile.EndObject();
				outFile.EndObject();
				outFile.EndArray();
			}

			outFile.BeginArray("configurations");
			{
				if (!_useVSCodeExtension)
				{
					foreach (ProjectData.Project project in projectData.NativeProjects)
					{
						WriteNativeLaunchConfig(project, outFile);
					}
				}

				foreach (ProjectData.Project project in projectData.CSharpProjects)
				{
					WriteCSharpLaunchConfig(project, outFile);
				}
			}

			// Add in a special task for regenerating project files
			string preLaunchTask = "";
			List<string> args = ["-projectfiles", "-vscode"];

			if (GeneratingGameProjectFiles)
			{
				args.Add("-project=" + MakeUnquotedPathString(OnlyGameProject!, EPathType.Absolute));
				args.Add("-game");
			}
			if (IncludeEngineSource)
			{
				args.Add("-engine");
			}

			if (IncludeDotNetPrograms)
			{
				args.Add("-dotnet");
				preLaunchTask = "UnrealBuildTool " + _hostPlatform.ToString() + " Development Build";
			}

			FileReference runUbtPath = BuildScriptResolver.GetScript(BuildScriptKind.RunUBT, _hostPlatform);

			WriteSingleCSharpLaunchConfig(
				outFile,
				"Generate Project Files",
				preLaunchTask,
				runUbtPath,
				[.. args]
			);

			outFile.EndArray();
		}

		private void WriteWorkspaceIgnoreFile(List<ProjectFile> projects)
		{
			WorkspaceIgnorePaths ignorePaths = new();

			foreach (ProjectFile project in projects)
			{
				bool foundTarget = false;
				foreach (ProjectTarget target in project.ProjectTargets.OfType<ProjectTarget>())
				{
					if (target.TargetFilePath != null)
					{
						DirectoryReference projDir = target.TargetFilePath.Directory.GetDirectoryName() == "Source" ? target.TargetFilePath.Directory.ParentDirectory! : target.TargetFilePath.Directory;
						ignorePaths.AddCppDirectory(projDir);

						DirectoryReference pluginRootDir = DirectoryReference.Combine(projDir, "Plugins");
						ignorePaths.AddPluginDirectory(pluginRootDir);

						foundTarget = true;
					}
				}

				if (!foundTarget)
				{
					ignorePaths.AddCSharpDirectory(project.ProjectFilePath.Directory);
				}
			}

			StringBuilder outFile = new();
			if (!_includeAllFiles)
			{
				// TODO: Adding ignore patterns to .ignore hides files from Open File Dialog but it does not hide them in the File Explorer
				// but using files.exclude with our full set of excludes breaks vscode for larger code bases so a verbose file explorer
				// seems like less of an issue and thus we are not adding these to files.exclude.
				// see https://github.com/microsoft/vscode/issues/109380 for discussions with vscode team
				DirectoryReference workspaceRoot = _foreignProject ? projects[0].BaseDir : Unreal.RootDirectory;
				string workspaceRootPath = workspaceRoot.ToString().Replace('\\', '/') + "/";

				if (!_foreignProject)
				{
					outFile.AppendLine(".vscode");
				}

				foreach (string pathToExclude in ignorePaths.Paths)
				{
					outFile.AppendLine(pathToExclude.Replace('\\', '/').Replace(workspaceRootPath, "/", StringComparison.Ordinal));
				}
			}
			FileReference.WriteAllText(FileReference.Combine(PrimaryProjectPath, ".ignore"), outFile.ToString());
		}

		private void WriteWorkspaceFile(ProjectData projectData)
		{
			JsonFile workspaceFile = new();

			workspaceFile.BeginRootObject();
			{
				workspaceFile.BeginArray("folders");
				{
					// Add the directory in which which the code-workspace file exists.
					// This is also known as ${workspaceRoot}
					workspaceFile.BeginObject();
					{
						string projectName = _foreignProject ? GameProjectName! : "UE";
						workspaceFile.AddField("name", projectName);
						workspaceFile.AddField("path", ".");
					}
					workspaceFile.EndObject();

					// If this project is outside the engine folder, add the root engine directory
					if (IncludeEngineSource && _foreignProject)
					{
						workspaceFile.BeginObject();
						{
							workspaceFile.AddField("name", "UE");
							workspaceFile.AddField("path", MakeUnquotedPathString(Unreal.RootDirectory, EPathType.Absolute));
						}
						workspaceFile.EndObject();
					}
				}
				workspaceFile.EndArray();
			}

			workspaceFile.BeginObject("settings");
			{
				// disable autodetect for javascript/typescript files to workaround slowdown in vscode as a result of parsing all files
				workspaceFile.AddField("js/ts.tsc.autoDetect", "off");
				// disable npm script autodetect to avoid lag populating tasks list 
				workspaceFile.AddField("npm.autoDetect", "off");
				// set environment variables so correct dotnet is used
				workspaceFile.BeginObject($"terminal.integrated.env.{(OperatingSystem.IsWindows() ? "windows" : OperatingSystem.IsMacOS() ? "osx" : "linux")}");
				{
					workspaceFile.AddField("PATH", $"{Unreal.DotnetDirectory}{Path.PathSeparator}${{env:PATH}}");
					workspaceFile.AddField("DOTNET_ROOT", Unreal.DotnetDirectory.FullName);
					workspaceFile.AddField("DOTNET_HOST_PATH", Unreal.DotnetPath.FullName);
					workspaceFile.AddField("DOTNET_MULTILEVEL_LOOKUP", "0");
					workspaceFile.AddField("DOTNET_ROLL_FORWARD", "LatestMajor");
				}
				workspaceFile.EndObject();

				if (_useVSCodeExtension)
				{
					workspaceFile.AddField("UE.UBTScriptPath", MakePathString(BuildScriptResolver.GetScript(BuildScriptKind.RunUBT, _hostPlatform), true));

					// Exclude some large directories/filetypes by default
					workspaceFile.BeginObject("files.exclude");
					workspaceFile.AddField("**/Intermediate/", true);
					workspaceFile.AddField("**/Binaries/", true);
					workspaceFile.AddField("Engine/DerivedDataCache", true);
					workspaceFile.AddField("**/*.uasset", true);
					workspaceFile.AddField("**/*.umap", true);
					workspaceFile.AddField("**/*.uexp", true);
					workspaceFile.AddField("**/*.upayload", true);
					workspaceFile.AddField("**/*.ubulk", true);
					workspaceFile.AddField("**/*.m.ubulk", true);
					workspaceFile.AddField("**/*.uptnl", true);
					workspaceFile.EndObject();
					workspaceFile.BeginObject("search.exclude");
					workspaceFile.EndObject();
				}
			}
			workspaceFile.EndObject();

			workspaceFile.BeginObject("extensions");
			{
				// extensions is a set of recommended extensions that a user should install.
				// Adding this section aids discovery of extensions which are helpful to have installed for Unreal development.
				workspaceFile.BeginArray("recommendations");
				{
					// Add when/if published to marketplace. 
					// WorkspaceFile.AddUnnamedField("epic.vscode-ue");
					workspaceFile.AddUnnamedField("ms-vscode.cpptools");
					workspaceFile.AddUnnamedField("ms-dotnettools.csharp");

					if (_useVSCodeExtension)
					{
						workspaceFile.AddUnnamedField("epic.vscode-ue");
					}
				}
				workspaceFile.EndArray();
			}
			workspaceFile.EndObject();

			workspaceFile.BeginObject("tasks");
			WriteTasks(workspaceFile, projectData);
			workspaceFile.EndObject();

			workspaceFile.BeginObject("launch");
			WriteLaunch(workspaceFile, projectData);
			workspaceFile.EndObject();

			workspaceFile.EndRootObject();

			// Write the .code-workspace under PrimaryProjectName, matching what
			// VCProjectFileGenerator does for .sln and what
			// ProjectFileGenerator already records in PrimaryProjectPath.txt.
			workspaceFile.Write(FileReference.Combine(PrimaryProjectPath, PrimaryProjectName + ".code-workspace"));
		}

		/// <summary>
		/// The paths that the .ignore file of the workspace excludes, in the order of their first occurrence, with each folder read once
		/// </summary>
		internal sealed class WorkspaceIgnorePaths
		{
			/// <summary>
			/// The names of the subfolders of a C++ project or plugin folder that are not excluded, compared ordinally
			/// </summary>
			public static IReadOnlyList<string> CppAllowedDirectoryNames { get; } = ["Binaries", "Build", "Config", "Plugins", "Source", "Private", "Public", "Internal", "Classes", "Resources", "Restricted"];

			/// <summary>
			/// The names of the subfolders of a C# project folder that are excluded
			/// </summary>
			public static IReadOnlyList<string> CSharpExcludedDirectoryNames { get; } = ["obj", "bin"];

			/// <summary>
			/// The paths to exclude, in the order of their first occurrence
			/// </summary>
			public IReadOnlyList<string> Paths => _paths;

			private readonly List<string> _paths = [];
			private readonly HashSet<string> _pathSet = [];

			private readonly HashSet<string> _readCppDirectories = [];
			private readonly HashSet<string> _readPluginDirectories = [];

			/// <summary>
			/// Adds every subfolder of a C++ project or plugin folder whose name is not in <see cref="CppAllowedDirectoryNames"/>, and does nothing for a folder that was read before
			/// </summary>
			/// <param name="baseDir">The project or plugin folder</param>
			public void AddCppDirectory(DirectoryReference baseDir)
			{
				if (!_readCppDirectories.Add(baseDir.FullName))
				{
					return;
				}
				foreach (DirectoryReference subDir in DirectoryReference.EnumerateDirectories(baseDir, "*", SearchOption.TopDirectoryOnly))
				{
					if (!CppAllowedDirectoryNames.Contains(subDir.GetDirectoryName(), StringComparer.Ordinal))
					{
						AddPath(subDir.ToString());
					}
				}
			}

			/// <summary>
			/// Walks a folder of plugins: a subfolder with exactly one .uplugin file is added as a C++ folder, and any other subfolder is walked the same way. Does nothing for a folder that does not exist or was walked before.
			/// </summary>
			/// <param name="pluginBaseDir">The folder of plugins</param>
			public void AddPluginDirectory(DirectoryReference pluginBaseDir)
			{
				if (!_readPluginDirectories.Add(pluginBaseDir.FullName) || !DirectoryReference.Exists(pluginBaseDir))
				{
					return;
				}
				foreach (DirectoryReference subDir in DirectoryReference.EnumerateDirectories(pluginBaseDir, "*", SearchOption.TopDirectoryOnly))
				{
					if (DirectoryReference.EnumerateFiles(subDir, "*.uplugin").Count() == 1)
					{
						AddCppDirectory(subDir);
					}
					else
					{
						AddPluginDirectory(subDir);
					}
				}
			}

			/// <summary>
			/// Adds the subfolder of a C# project folder for each name in <see cref="CSharpExcludedDirectoryNames"/>, whether it exists or not
			/// </summary>
			/// <param name="baseDir">The project folder</param>
			public void AddCSharpDirectory(DirectoryReference baseDir)
			{
				foreach (string name in CSharpExcludedDirectoryNames)
				{
					AddPath(DirectoryReference.Combine(baseDir, name).FullName);
				}
			}

			/// <summary>
			/// Adds a path unless it was added before
			/// </summary>
			/// <param name="path">The path</param>
			private void AddPath(string path)
			{
				if (_pathSet.Add(path))
				{
					_paths.Add(path);
				}
			}
		}
	}
}
