// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Diagnostics;
using System.Text;
using System.Text.Json;
using EpicGames.Core;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;

namespace UnrealBuildTool
{
	/// <summary>
	/// The current hot reload mode
	/// </summary>
	enum HotReloadMode
	{
		Default,
		Disabled,
		FromIDE,
		FromEditor,
		LiveCoding,
		LiveCodingPassThrough, // Special mode for specific file compiles but live coding is currently active
	}

	/// <summary>
	/// Stores the current hot reload state, tracking temporary files created by previous invocations.
	/// </summary>
	class HotReloadState
	{
		/// <summary>
		/// The version number to write
		/// </summary>
		public const int CurrentVersion = 1;

		/// <summary>
		/// Suffix to use for the next hot reload invocation
		/// </summary>
		public int NextSuffix { get; set; } = 1;

		/// <summary>
		/// Map from original filename in the action graph to hot reload file
		/// </summary>
		public Dictionary<FileReference, FileReference> OriginalFileToHotReloadFile { get; set; } = [];

		/// <summary>
		/// Set of all temporary files created for hot reload
		/// </summary>
		public HashSet<FileReference> TemporaryFiles { get; set; } = [];

		/// <summary>
		/// Public constructor
		/// </summary>
		public HotReloadState()
		{
		}

		/// <summary>
		/// Adds all the actions into the hot reload state, so we can restore the action graph on next iteration
		/// </summary>
		/// <param name="actionsToExecute">The actions being executed</param>
		/// <param name="oldLocationToNewLocation">Mapping from file from their original location (either a previously hot-reloaded file, or an originally compiled file)</param>
		public void CaptureActions(IEnumerable<LinkedAction> actionsToExecute, Dictionary<FileReference, FileReference> oldLocationToNewLocation)
		{
			// Build a mapping of all file items to their original location
			Dictionary<FileReference, FileReference> hotReloadFileToOriginalFile = [];
			foreach (KeyValuePair<FileReference, FileReference> pair in OriginalFileToHotReloadFile)
			{
				hotReloadFileToOriginalFile[pair.Value] = pair.Key;
			}
			foreach (KeyValuePair<FileReference, FileReference> pair in oldLocationToNewLocation)
			{
				FileReference? originalLocation;
				if (!hotReloadFileToOriginalFile.TryGetValue(pair.Key, out originalLocation))
				{
					originalLocation = pair.Key;
				}
				hotReloadFileToOriginalFile[pair.Value] = originalLocation;
			}

			// Now filter out all the hot reload files and update the state
			foreach (LinkedAction action in actionsToExecute)
			{
				// Metadata doesn't change name but their content might change
				// Example:
				// UnrealEditor.modules will be patched by HotReload to include the updated module name with suffix
				// When going back to regular build we need to restore the previous module name.
				if (action.ActionType == ActionType.WriteMetadata)
				{
					foreach (FileItem fileItem in action.ProducedItems)
					{
						TemporaryFiles.Add(fileItem.Location);
					}
				}
				else
				{
					foreach (FileItem producedItem in action.ProducedItems)
					{
						FileReference? originalLocation;
						if (hotReloadFileToOriginalFile.TryGetValue(producedItem.Location, out originalLocation))
						{
							OriginalFileToHotReloadFile[originalLocation] = producedItem.Location;
							TemporaryFiles.Add(producedItem.Location);
						}
					}
				}
			}
		}

		/// <summary>
		/// Gets the location of the hot-reload state file for a particular target
		/// </summary>
		/// <param name="targetDescriptor">Descriptor for the target</param>
		/// <returns>Location of the hot reload state file</returns>
		public static FileReference GetLocation(TargetDescriptor targetDescriptor)
		{
			return GetLocation(targetDescriptor.ProjectFile, targetDescriptor.Name, targetDescriptor.Platform, targetDescriptor.Configuration, targetDescriptor.Architectures);
		}

		/// <summary>
		/// Gets the location of the hot-reload state file for a particular target
		/// </summary>
		/// <param name="projectFile">Project containing the target</param>
		/// <param name="targetName">Name of the target</param>
		/// <param name="platform">Platform being built</param>
		/// <param name="configuration">Configuration being built</param>
		/// <param name="architectures">Architecture(s) being built</param>
		/// <returns>Location of the hot reload state file</returns>
		public static FileReference GetLocation(FileReference? projectFile, string targetName, UnrealTargetPlatform platform, UnrealTargetConfiguration configuration, UnrealArchitectures architectures)
		{
			DirectoryReference baseDir = DirectoryReference.FromFile(projectFile) ?? Unreal.EngineDirectory;
			return FileReference.Combine(baseDir, UEBuildTarget.GetPlatformIntermediateFolder(platform, architectures, false), targetName, configuration.ToString(), "HotReloadState.json");
		}

		/// <summary>
		/// Read the hot reload state from the given location
		/// </summary>
		/// <param name="location">Location to read from</param>
		/// <returns>New hot reload state instance</returns>
		public static HotReloadState Load(FileReference location)
		{
			using FileStream fileStream = FileReference.Open(location, FileMode.Open, FileAccess.Read, FileShare.Read);
			HotReloadState? maybeState = JsonSerializer.Deserialize<HotReloadState>(fileStream);
			return maybeState ?? throw new BuildLogEventException("Hot reload state file '{FilePath}' was invalid", location);
		}

		/// <summary>
		/// Writes the state to disk
		/// </summary>
		/// <param name="location">Location to write to</param>
		public void Save(FileReference location)
		{
			DirectoryReference.CreateDirectory(location.Directory);
			using FileStream stream = new(location.FullName, FileMode.Create, FileAccess.Write);
			JsonSerializer.Serialize(stream, this);
		}
	}

	/// <summary>
	/// Contents of the JSON version of the live coding modules file
	/// </summary>
	class LiveCodingModules
	{

		/// <summary>
		/// These modules have been loaded by a process and are enabled for patching
		/// </summary>
		public List<string> EnabledModules { get; set; } = [];

		/// <summary>
		/// These modules have been loaded by a process, but not explicitly enabled
		/// </summary>
		public List<string> LazyLoadModules { get; set; } = [];
	}

	static class HotReload
	{
		/// <summary>
		/// Getts the default hot reload mode for the given target
		/// </summary>
		/// <param name="targetDescriptor">The target being built</param>
		/// <param name="makefile">Makefile for the target</param>
		/// <param name="buildConfiguration">Global build configuration</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Default hotreload mode</returns>
		public static HotReloadMode GetDefaultMode(TargetDescriptor targetDescriptor, TargetMakefile makefile, BuildConfiguration buildConfiguration, ILogger logger)
		{
			if (makefile.TargetType == TargetType.Program)
			{
				return HotReloadMode.Disabled;
			}
			else if (targetDescriptor.HotReloadModuleNameToSuffix.Count > 0 && targetDescriptor.ForeignPlugin == null)
			{
				return HotReloadMode.FromEditor;
			}
			else if (buildConfiguration.AllowHotReloadFromIDE && HotReload.ShouldDoHotReloadFromIDE(buildConfiguration, targetDescriptor, logger))
			{
				return HotReloadMode.FromIDE;
			}
			else if (targetDescriptor.SpecificFilesToCompile.Count > 0 && IsLiveCodingSessionActive(makefile, logger))
			{
				logger.LogWarning("Live coding session active. Actions will be limited to compilation of specified files.  Output will be sent to a temporary location.");
				return HotReloadMode.LiveCodingPassThrough;
			}
			return HotReloadMode.Disabled;
		}

		/// <summary>
		/// Sets the appropriate hot reload mode for a target, and cleans up old state.
		/// </summary>
		/// <param name="targetDescriptor">The target being built</param>
		/// <param name="makefile">Makefile for the target</param>
		/// <param name="actions">Actions for this target</param>
		/// <param name="buildConfiguration">Global build configuration</param>
		/// <param name="logger">Logger for output</param>
		public static Dictionary<FileReference, FileReference>? Setup(TargetDescriptor targetDescriptor, TargetMakefile makefile, List<LinkedAction> actions, BuildConfiguration buildConfiguration, ILogger logger)
		{
			Dictionary<FileReference, FileReference>? patchedOldLocationToNewLocation = null;

			// Get the hot-reload mode
			if (targetDescriptor.HotReloadMode == HotReloadMode.LiveCoding || targetDescriptor.HotReloadMode == HotReloadMode.LiveCodingPassThrough)
			{
				// In some instances such as packaged builds, we might not have hot reload modules names.
				// We don't want to lose the live coding setting in that case.
			}
			else if (makefile.HotReloadModuleNames.Count == 0)
			{
				targetDescriptor.HotReloadMode = HotReloadMode.Disabled;
			}
			else if (targetDescriptor.HotReloadMode == HotReloadMode.Default)
			{
				targetDescriptor.HotReloadMode = GetDefaultMode(targetDescriptor, makefile, buildConfiguration, logger);
			}

			// Apply the previous hot reload state
			if (targetDescriptor.HotReloadMode == HotReloadMode.Disabled)
			{
				// Make sure we're not doing a partial build from the editor (eg. compiling a new plugin)
				if (targetDescriptor.ForeignPlugin == null && targetDescriptor.SpecificFilesToCompile.Count == 0)
				{
					// Delete the previous state file
					FileReference stateFile = HotReloadState.GetLocation(targetDescriptor);
					HotReload.DeleteTemporaryFiles(stateFile, logger);
				}
			}
			else
			{
				// Reapply the previous state
				FileReference stateFile = HotReloadState.GetLocation(targetDescriptor);
				if (FileReference.Exists(stateFile))
				{
					// Read the previous state file and apply it to the action graph
					HotReloadState hotReloadState = HotReloadState.Load(stateFile);

					// Apply the old state to the makefile
					HotReload.ApplyState(hotReloadState, makefile, actions);
				}

				// If we want a specific suffix on any modules, apply that now. We'll track the outputs later, but the suffix has to be forced (and is always out of date if it doesn't exist).
				patchedOldLocationToNewLocation = HotReload.PatchActionGraphWithNames(targetDescriptor.HotReloadModuleNameToSuffix, makefile, actions);
			}
			return patchedOldLocationToNewLocation;
		}

		public static void CheckForLiveCodingSessionActive(TargetDescriptor targetDescriptor, TargetMakefile makefile, BuildConfiguration buildConfiguration, ILogger logger)
		{
			// Guard against a live coding session for this target being active
			if (buildConfiguration.AllowHotReloadFromIDE && targetDescriptor.ForeignPlugin == null &&
				targetDescriptor.HotReloadMode != HotReloadMode.LiveCoding && targetDescriptor.HotReloadMode != HotReloadMode.LiveCodingPassThrough &&
				HotReload.IsLiveCodingSessionActive(makefile, logger))
			{
				throw new BuildException("Unable to build while Live Coding is active. Exit the editor and game, or press Ctrl+Alt+F11 if iterating on code in the editor or game");
			}
		}

		/// <summary>
		/// Checks whether a live coding session is currently active for a target. If so, we don't want to allow modifying any object files before they're loaded.
		/// </summary>
		/// <param name="makefile">Makefile for the target being built</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>True if a live coding session is active, false otherwise</returns>
		static bool IsLiveCodingSessionActive(TargetMakefile makefile, ILogger logger)
		{
			// Find the first output executable
			FileReference executable = makefile.ExecutableFile;
			if (executable != null)
			{
				// Build the mutex name. This should match the name generated in LiveCodingModule.cpp.
				StringBuilder mutexName = new("Global\\LiveCoding_");
				for (int idx = 0; idx < executable.FullName.Length; idx++)
				{
					char character = executable.FullName[idx];
					if (character == '/' || character == '\\' || character == ':')
					{
						mutexName.Append('+');
					}
					else
					{
						mutexName.Append(character);
					}
				}
				logger.LogDebug("Checking for live coding mutex: {MutexName}", mutexName);

				// Try to open the mutex
				Mutex? mutex;
				if (Mutex.TryOpenExisting(mutexName.ToString(), out mutex))
				{
					mutex.Dispose();
					return true;
				}
			}
			return false;
		}

		/// <summary>
		/// Checks if the editor is currently running and this is a hot-reload
		/// </summary>
		static bool ShouldDoHotReloadFromIDE(BuildConfiguration buildConfiguration, TargetDescriptor targetDesc, ILogger logger)
		{
			// Check if Hot-reload is disabled globally for this project
			ConfigHierarchy hierarchy = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, DirectoryReference.FromFile(targetDesc.ProjectFile), targetDesc.Platform);
			bool allowHotReloadFromIDE;
			if (hierarchy.TryGetValue("BuildConfiguration", "bAllowHotReloadFromIDE", out allowHotReloadFromIDE) && !allowHotReloadFromIDE)
			{
				return false;
			}

			if (!buildConfiguration.AllowHotReloadFromIDE)
			{
				return false;
			}

			// Check if we're using LiveCode instead
			if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64) // Temporary - new 5.0 projects will have live coding setting on for platforms that don't support it.
			{
				ConfigHierarchy editorPerProjectHierarchy = ConfigCache.ReadHierarchy(ConfigHierarchyType.EditorPerProjectUserSettings, DirectoryReference.FromFile(targetDesc.ProjectFile), targetDesc.Platform);
				bool enableLiveCode;
				if (editorPerProjectHierarchy.GetBool("/Script/LiveCoding.LiveCodingSettings", "bEnabled", out enableLiveCode) && enableLiveCode)
				{
					return false;
				}
			}

			bool isRunning = false;

			// @todo ubtmake: Kind of cheating here to figure out if an editor target.  At this point we don't have access to the actual target description, and
			// this code must be able to execute before we create or load module rules DLLs so that hot reload can work with bUseUBTMakefiles
			if (targetDesc.Name.EndsWith("Editor", StringComparison.OrdinalIgnoreCase))
			{
				string editorBaseFileName = "UnrealEditor";
				if (targetDesc.Configuration != UnrealTargetConfiguration.Development)
				{
					editorBaseFileName = String.Format("{0}-{1}-{2}", editorBaseFileName, targetDesc.Platform, targetDesc.Configuration);
				}

				FileReference editorLocation;
				if (targetDesc.Platform == UnrealTargetPlatform.Win64)
				{
					editorLocation = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", String.Format("{0}.exe", editorBaseFileName));
				}
				else if (targetDesc.Platform == UnrealTargetPlatform.Mac)
				{
					editorLocation = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Mac", String.Format("{0}.app/Contents/MacOS/{0}", editorBaseFileName));
				}
				else if (targetDesc.Platform == UnrealTargetPlatform.Linux)
				{
					editorLocation = FileReference.Combine(Unreal.EngineDirectory, "Binaries", "Linux", editorBaseFileName);
				}
				else
				{
					throw new BuildException("Unknown editor filename for this platform");
				}

				using (UbtTracer.StartActiveSpan("Finding editor processes for hot-reload"))
				{
					DirectoryReference editorRunsDir = DirectoryReference.Combine(Unreal.EngineDirectory, "Intermediate", "EditorRuns");
					if (!DirectoryReference.Exists(editorRunsDir))
					{
						return false;
					}

					if (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64)
					{
						foreach (FileReference editorInstanceFile in DirectoryReference.EnumerateFiles(editorRunsDir))
						{
							int processId;
							if (!Int32.TryParse(editorInstanceFile.GetFileName(), out processId))
							{
								FileReference.Delete(editorInstanceFile);
								continue;
							}

							Process? runningProcess;
							try
							{
								runningProcess = Process.GetProcessById(processId);
							}
							catch
							{
								runningProcess = null;
							}

							bool fileShouldBeDeleted = false;

							if (runningProcess == null)
							{
								fileShouldBeDeleted = true;
							}
							else
							{
								try
								{
									if (runningProcess.HasExited)
									{
										fileShouldBeDeleted = true;
									}
								}
								catch
								{
									// if the PID represents an editor that has exited, and is now reused as the pid of a system process,
									// RunningProcess.HasExited may fail with "Access is denied."
									// If we can't determine if the process has exited, let's assume that the file should be deleted.
									fileShouldBeDeleted = true;
								}
							}

							// bugfix - the editor sometimes doesn't delete its editorrun file due to
							// crash or debugger stop or whatever. ~eventually~ this should get caught
							// by the above check where the PID no longer exists, however windows actually
							// keeps the process table entry around for a ~long~ time (days, across hibernations).
							//
							// What ends up happening is we successfully get the Process object, but we throw
							// an exception trying to retrieve the module handle for the filename, and then
							// don't delete it.
							//
							// On my machine this was ~750 ms _per orphaned file_, and I spoke to someone
							// with 10 of these in his Engine/Intermediate/EditorRun directory.
							// 
							FileReference? mainModuleFile;
							try
							{
								mainModuleFile = new FileReference(runningProcess!.MainModule!.FileName!);
							}
							catch
							{
								mainModuleFile = null;
								fileShouldBeDeleted = true;
							}

							if (fileShouldBeDeleted)
							{
								try
								{
									FileReference.Delete(editorInstanceFile);
								}
								catch
								{
									logger.LogDebug("Failed to delete EditorRun file for exited process: {Process}", editorInstanceFile.GetFileName());
								}
								continue;
							}

							if (!isRunning && editorLocation == mainModuleFile)
							{
								isRunning = true;
							}
						}
					}
					else
					{
						FileInfo[] editorRunsFiles = new DirectoryInfo(editorRunsDir.FullName).GetFiles();
						BuildHostPlatform.ProcessInfo[] processes = BuildHostPlatform.Current.GetProcesses();

						foreach (FileInfo file in editorRunsFiles)
						{
							int pid;
							BuildHostPlatform.ProcessInfo? proc = null;
							if (!Int32.TryParse(file.Name, out pid) || (proc = processes.FirstOrDefault(p => p.PID == pid)) == default)
							{
								// Delete stale files (it may happen if editor crashes).
								file.Delete();
								continue;
							}

							// Don't break here to allow clean-up of other stale files.
							if (!isRunning)
							{
								// Otherwise check if the path matches.
								isRunning = new FileReference(proc.Filename) == editorLocation;
							}
						}
					}
				}
			}
			return isRunning;
		}

		/// <summary>
		/// Delete all temporary files created by previous hot reload invocations
		/// </summary>
		/// <param name="hotReloadStateFile">Location of the state file</param>
		/// <param name="logger">Logger for output</param>
		public static void DeleteTemporaryFiles(FileReference hotReloadStateFile, ILogger logger)
		{
			if (FileReference.Exists(hotReloadStateFile))
			{
				// Try to load the state file. If it fails, we'll just warn and continue.
				HotReloadState? state = null;
				try
				{
					state = HotReloadState.Load(hotReloadStateFile);
				}
				catch (Exception ex)
				{
					logger.LogWarning("Unable to read hot reload state file: {HotReloadStateFile}", hotReloadStateFile);
					Log.WriteException(ex, null);
					return;
				}

				// Delete all the output files
				foreach (FileReference location in state.TemporaryFiles.OrderBy(x => x.FullName, StringComparer.OrdinalIgnoreCase))
				{
					if (FileReference.Exists(location))
					{
						try
						{
							FileReference.Delete(location);
						}
						catch (Exception ex)
						{
							throw new BuildException(ex, "Unable to delete hot-reload file: {0}", location);
						}
						logger.LogInformation("Deleted hot-reload file: {Location}", location);
					}
				}

				// Delete the state file itself
				try
				{
					FileReference.Delete(hotReloadStateFile);
				}
				catch (Exception ex)
				{
					throw new BuildException(ex, "Unable to delete hot-reload state file: {0}", hotReloadStateFile);
				}
			}
		}

		/// <summary>
		/// Apply a saved hot reload state to a makefile
		/// </summary>
		/// <param name="hotReloadState">The hot-reload state</param>
		/// <param name="makefile">Makefile to apply the state</param>
		/// <param name="actions">Actions for this makefile</param>
		static void ApplyState(HotReloadState hotReloadState, TargetMakefile makefile, List<LinkedAction> actions)
		{
			// Update the action graph to produce these new files
			HotReload.PatchActionGraph(actions, hotReloadState.OriginalFileToHotReloadFile);

			// Update the module to output file mapping
			foreach (string hotReloadModuleName in makefile.HotReloadModuleNames)
			{
				FileItem[] moduleOutputItems = makefile.ModuleNameToOutputItems[hotReloadModuleName];
				for (int idx = 0; idx < moduleOutputItems.Length; idx++)
				{
					FileReference? newLocation;
					if (hotReloadState.OriginalFileToHotReloadFile.TryGetValue(moduleOutputItems[idx].Location, out newLocation))
					{
						moduleOutputItems[idx] = FileItem.GetItemByFileReference(newLocation);
					}
				}
			}
		}

		/// <summary>
		/// Given a collection of strings which are file paths, create a hash set from the file name and extension.
		/// Empty strings are eliminated.
		/// </summary>
		/// <param name="collection">Source collection</param>
		/// <returns>Trimmed and unique collection</returns>
		private static HashSet<string> CreateHashSetFromFileList(IEnumerable<string> collection)
		{
			// Parse it out into a set of filenames
			HashSet<string> result = new(FileReference.Comparer);
			foreach (string line in collection)
			{
				string trimLine = line.Trim();
				if (trimLine.Length > 0)
				{
					result.Add(Path.GetFileName(trimLine));
				}
			}
			return result;
		}

		/// <summary>
		/// Determine what needs to be built for a target
		/// </summary>
		/// <param name="buildConfiguration">The build configuration</param>
		/// <param name="targetDescriptor">Target being built</param>
		/// <param name="makefile">Makefile generated for this target</param>
		/// <param name="prerequisiteActions">The actions to execute</param>
		/// <param name="targetActionsToExecute">Actions to execute for this target</param>
		/// <param name="initialPatchedOldLocationToNewLocation">Collection of all the renamed as part of module reload requests.  Can be null</param>
		/// <param name="logger">Logger for output</param>
		/// <returns>Set of actions to execute</returns>
		public static List<LinkedAction> PatchActionsForTarget(BuildConfiguration buildConfiguration, TargetDescriptor targetDescriptor, TargetMakefile makefile, List<LinkedAction> prerequisiteActions, List<LinkedAction> targetActionsToExecute, Dictionary<FileReference, FileReference>? initialPatchedOldLocationToNewLocation, ILogger logger)
		{
			// Get the dependency history
			CppDependencyCache cppDependencies = new();
			cppDependencies.Mount(targetDescriptor, makefile.TargetType, logger);

			ActionHistory history = new();
			if (targetDescriptor.ProjectFile != null)
			{
				history.Mount(targetDescriptor.ProjectFile.Directory);
			}

			if (targetDescriptor.HotReloadMode == HotReloadMode.LiveCoding || targetDescriptor.HotReloadMode == HotReloadMode.LiveCodingPassThrough)
			{
				CompilationResult result = CompilationResult.Succeeded;

				// Make sure we're not overwriting any lazy-loaded modules
				if (targetDescriptor.LiveCodingModules != null)
				{

					// In the old style module list, which was just a text file, we allow only modules found in the known list of enabled modules.
					//		All other modules are assumed to be lazy loaded.
					// In the new style module list, which is a json file, we disallow modules found in list of lazy loaded modules and allow
					//		all other modules. The enabled module list is not used in the new format, but is there for diagnostics or future expansion.
					HashSet<string>? allowedOutputFileNames = null;
					HashSet<string>? disallowedOutputFileNames = null;
					if (targetDescriptor.LiveCodingModules.GetExtension() == ".json")
					{
						using FileStream modulesStream = File.OpenRead(targetDescriptor.LiveCodingModules.FullName);
						LiveCodingModules? modules = JsonSerializer.Deserialize<LiveCodingModules>(modulesStream);
						if (modules == null)
						{
							throw new BuildException("Unable to load live coding modules file '{0}'", targetDescriptor.LiveCodingModules.FullName);
						}
						disallowedOutputFileNames = CreateHashSetFromFileList(modules.LazyLoadModules);
					}
					else
					{
						// Read the list of modules that we're allowed to build
						string[] lines = FileReference.ReadAllLines(targetDescriptor.LiveCodingModules);
						allowedOutputFileNames = CreateHashSetFromFileList(lines);
					}

					// Find all the binaries that we're actually going to build
					HashSet<FileReference> outputFiles = [];
					foreach (LinkedAction action in targetActionsToExecute)
					{
						if (action.ActionType == ActionType.Link)
						{
							outputFiles.UnionWith(action.ProducedItems.Where(x => x.HasExtension(".exe") || x.HasExtension(".dll")).Select(x => x.Location));
						}
					}

					// Find all the files that will be built that aren't allowed
					List<FileReference> protectedOutputFiles = [.. outputFiles.Where(x =>
							(allowedOutputFileNames != null && !allowedOutputFileNames.Contains(x.GetFileName())) ||
							(disallowedOutputFileNames != null && disallowedOutputFileNames.Contains(x.GetFileName()))
						)];

					// Generate the error messages
					if (protectedOutputFiles.Count > 0)
					{
						FileReference.WriteAllLines(new FileReference(targetDescriptor.LiveCodingModules.FullName + ".out"), protectedOutputFiles.Select(x => x.ToString()));
						foreach (FileReference protectedOutputFile in protectedOutputFiles)
						{
							logger.LogInformation("Module {ProtectedOutputFile} is not currently enabled for Live Coding", protectedOutputFile);
						}

						// Note the issue but continue processing to allow the limit to generate an error if hit.
						result = CompilationResult.Canceled;
					}
				}

				// Filter the prerequisite actions down to just the compile actions, then recompute all the actions to execute
				prerequisiteActions = [.. targetActionsToExecute.Where(x => IsLiveCodingAction(x))];
				targetActionsToExecute = ActionGraph.GetActionsToExecute(prerequisiteActions, cppDependencies, history, buildConfiguration.IgnoreOutdatedImportLibraries, logger);

				// Update the action graph with these new paths
				Dictionary<FileReference, FileReference> originalFileToPatchedFile = [];
				HotReload.PatchActionGraphForLiveCoding(prerequisiteActions, originalFileToPatchedFile, targetDescriptor.HotReloadMode, logger);

				// Get a new list of actions to execute now that the graph has been modified
				targetActionsToExecute = ActionGraph.GetActionsToExecute(prerequisiteActions, cppDependencies, history, buildConfiguration.IgnoreOutdatedImportLibraries, logger);

				// Check to see if we exceed the limit for live coding actions
				if (targetDescriptor.LiveCodingLimit > 0 && targetDescriptor.LiveCodingLimit < targetActionsToExecute.Count)
				{
					logger.LogInformation("The live coding request of {TargetActionsToExecuteCount} actions exceeds the number of allowed actions of {TargetDescriptorLiveCodingLimit}", targetActionsToExecute.Count, targetDescriptor.LiveCodingLimit);
					logger.LogInformation("This limit helps to prevent the situation where seemingly simple changes result in large scale rebuilds.");
					logger.LogInformation("It can also help to detect when the engine needs to be rebuilt outside of Live Coding due to compiler changes.");
					result = CompilationResult.LiveCodingLimitError;
				}

				// Throw an exception if there is an issue
				if (result != CompilationResult.Succeeded)
				{
					throw new CompilationResultException(result);
				}

				// Output the Live Coding manifest
				if (targetDescriptor.LiveCodingManifest != null)
				{
					HotReload.WriteLiveCodingManifest(targetDescriptor.LiveCodingManifest, makefile.Actions, originalFileToPatchedFile);
				}
			}
			else if (targetDescriptor.HotReloadMode == HotReloadMode.FromEditor || targetDescriptor.HotReloadMode == HotReloadMode.FromIDE)
			{
				// Get the path to the state file
				FileReference hotReloadStateFile = global::UnrealBuildTool.HotReloadState.GetLocation(targetDescriptor);

				// Read the previous state file and apply it to the action graph
				HotReloadState hotReloadState;
				if (FileReference.Exists(hotReloadStateFile))
				{
					hotReloadState = HotReloadState.Load(hotReloadStateFile);
				}
				else
				{
					hotReloadState = new HotReloadState();
				}

				// Patch action history for hot reload when running in assembler mode.  In assembler mode, the suffix on the output file will be
				// the same for every invocation on that makefile, but we need a new suffix each time.

				// For all the hot-reloadable modules that may need a unique suffix appended, build a mapping from output item to all the output items in that module. We can't 
				// apply a suffix to one without applying a suffix to all of them.
				Dictionary<FileItem, FileItem[]> hotReloadItemToDependentItems = [];
				foreach (string hotReloadModuleName in makefile.HotReloadModuleNames)
				{
					int moduleSuffix;
					if (!targetDescriptor.HotReloadModuleNameToSuffix.TryGetValue(hotReloadModuleName, out moduleSuffix) || moduleSuffix == -1)
					{
						FileItem[]? moduleOutputItems;
						if (makefile.ModuleNameToOutputItems.TryGetValue(hotReloadModuleName, out moduleOutputItems))
						{
							foreach (FileItem moduleOutputItem in moduleOutputItems)
							{
								hotReloadItemToDependentItems[moduleOutputItem] = moduleOutputItems;
							}
						}
					}
				}

				// Expand the list of actions to execute to include everything that references any files with a new suffix. Unlike a regular build, we can't ignore
				// dependencies on import libraries under the assumption that a header would change if the API changes, because the dependency will be on a different DLL.
				HashSet<FileItem> filesRequiringSuffix = [.. targetActionsToExecute.SelectMany(x => x.ProducedItems).Where(x => hotReloadItemToDependentItems.ContainsKey(x))];
				for (int lastNumFilesWithNewSuffix = 0; filesRequiringSuffix.Count > lastNumFilesWithNewSuffix;)
				{
					lastNumFilesWithNewSuffix = filesRequiringSuffix.Count;
					foreach (LinkedAction prerequisiteAction in prerequisiteActions.Where(x => !targetActionsToExecute.Contains(x) && x.PrerequisiteItems.Intersect(filesRequiringSuffix).Any()))
					{
						foreach (FileItem producedItem in prerequisiteAction.ProducedItems)
						{
							FileItem[]? dependentItems;
							if (hotReloadItemToDependentItems.TryGetValue(producedItem, out dependentItems))
							{
								targetActionsToExecute.Add(prerequisiteAction);
								filesRequiringSuffix.UnionWith(dependentItems);
							}
						}
					}
				}

				// Build a list of file mappings
				Dictionary<FileReference, FileReference> oldLocationToNewLocation = [];
				foreach (FileItem fileRequiringSuffix in filesRequiringSuffix)
				{
					FileReference oldLocation = fileRequiringSuffix.Location;
					FileReference newLocation = HotReload.ReplaceSuffix(oldLocation, hotReloadState.NextSuffix);
					oldLocationToNewLocation[oldLocation] = newLocation;
				}

				// Update the action graph with these new paths
				Dictionary<FileReference, FileReference> patchedOldLocationToNewLocation = HotReload.PatchActionGraph(prerequisiteActions, oldLocationToNewLocation);

				// Get a new list of actions to execute now that the graph has been modified
				targetActionsToExecute = ActionGraph.GetActionsToExecute(prerequisiteActions, cppDependencies, history, buildConfiguration.IgnoreOutdatedImportLibraries, logger);

				// Record all of the updated locations directly associated with actions.
				if (initialPatchedOldLocationToNewLocation != null)
				{
					hotReloadState.CaptureActions(targetActionsToExecute, initialPatchedOldLocationToNewLocation);
				}
				hotReloadState.CaptureActions(targetActionsToExecute, patchedOldLocationToNewLocation);

				// Increment the suffix for the next iteration
				if (targetActionsToExecute.Count > 0)
				{
					hotReloadState.NextSuffix++;
				}

				// Save the new state
				hotReloadState.Save(hotReloadStateFile);

				// Prevent this target from deploying
				makefile.DeployAfterCompile = false;
			}

			return targetActionsToExecute;
		}

		/// <summary>
		/// Replaces a hot reload suffix in a filename.
		/// </summary>
		public static FileReference ReplaceSuffix(FileReference file, int suffix)
		{
			string fileName = file.GetFileName();

			// Find the end of the target and module name
			int hyphenIdx = fileName.IndexOf('-', StringComparison.Ordinal);
			if (hyphenIdx == -1)
			{
				throw new BuildException("Hot-reloadable files are expected to contain a hyphen, eg. UnrealEditor-Core ({0})", fileName);
			}

			int nameEndIdx = hyphenIdx + 1;
			while (nameEndIdx < fileName.Length && fileName[nameEndIdx] != '.' && fileName[nameEndIdx] != '-')
			{
				nameEndIdx++;
			}

			// Strip any existing suffix
			if (nameEndIdx + 1 < fileName.Length && Char.IsDigit(fileName[nameEndIdx + 1]))
			{
				int suffixEndIdx = nameEndIdx + 2;
				while (suffixEndIdx < fileName.Length && Char.IsDigit(fileName[suffixEndIdx]))
				{
					suffixEndIdx++;
				}
				if (suffixEndIdx == fileName.Length || fileName[suffixEndIdx] == '-' || fileName[suffixEndIdx] == '.')
				{
					fileName = String.Concat(fileName.AsSpan(0, nameEndIdx), fileName.AsSpan(suffixEndIdx));
				}
			}

			// NOTE: Formatting of this string must match the code in ModuleManager.cpp, MakeUniqueModuleFilename
			string newFileName = String.Format("{0}-{1:D4}{2}", fileName.Substring(0, nameEndIdx), suffix, fileName.Substring(nameEndIdx));

			return FileReference.Combine(file.Directory, newFileName);
		}

		/// <summary>
		/// Replaces a base filename within a string. Ensures that the filename is not a substring of another longer string (eg. replacing "Foo" will match "Foo.Bar" but not "FooBar" or "BarFooBar"). 
		/// </summary>
		/// <param name="text">Text to replace within</param>
		/// <param name="oldFileName">Old filename</param>
		/// <param name="newFileName">New filename</param>
		/// <returns>Text with file names replaced</returns>
		static string ReplaceBaseFileName(string text, string oldFileName, string newFileName)
		{
			int startIdx = 0;
			for (; ; )
			{
				int idx = text.IndexOf(oldFileName, startIdx, StringComparison.OrdinalIgnoreCase);
				if (idx == -1)
				{
					break;
				}
				else if ((idx == 0 || !IsBaseFileNameCharacter(text[idx - 1])) && (idx + oldFileName.Length == text.Length || !IsBaseFileNameCharacter(text[idx + oldFileName.Length])))
				{
					text = String.Concat(text.AsSpan(0, idx), newFileName, text.AsSpan(idx + oldFileName.Length));
					startIdx = idx + newFileName.Length;
				}
				else
				{
					startIdx = idx + 1;
				}
			}
			return text;
		}

		/// <summary>
		/// Determines if a character should be treated as part of a base filename, when updating strings for hot reload
		/// </summary>
		/// <param name="character">The character to check</param>
		/// <returns>True if the character is part of a base filename, false otherwise</returns>
		static bool IsBaseFileNameCharacter(char character)
		{
			return Char.IsLetterOrDigit(character) || character == '_';
		}

		/// <summary>
		/// Test to see if the action is an action live coding supports.  All other actions will be filtered
		/// </summary>
		/// <param name="action">Action in question</param>
		/// <returns>True if the action is a compile action for the compiler.  This filters out RC compiles.</returns>
		static bool IsLiveCodingAction(LinkedAction action)
		{
			return action.ActionType == ActionType.Compile &&
				(action.CommandPath.GetFileName().Equals("cl.exe", StringComparison.OrdinalIgnoreCase)
					|| action.CommandPath.GetFileName().Equals("clang-cl.exe", StringComparison.OrdinalIgnoreCase)
					|| action.CommandPath.GetFileName().Equals("EpicClang-cl.exe", StringComparison.OrdinalIgnoreCase)
				);
		}

		/// <summary>
		/// Patches a set of actions for use with live coding. The new action list will output object files to a different location.
		/// </summary>
		/// <param name="actions">Set of actions</param>
		/// <param name="originalFileToPatchedFile">Dictionary that receives a map of original object file to patched object file</param>
		/// <param name="hotReloadMode">Requested hot reload mode</param>
		/// <param name="logger"></param>
		public static void PatchActionGraphForLiveCoding(IEnumerable<LinkedAction> actions, Dictionary<FileReference, FileReference> originalFileToPatchedFile, HotReloadMode hotReloadMode, ILogger logger)
		{
			string extraExt = hotReloadMode == HotReloadMode.LiveCoding ? ".lc" : ".lcpt";
			string dependencyFileExtension = hotReloadMode == HotReloadMode.LiveCoding ? ".lc.response" : ".lcpt.response";
			string objectFileExtension = hotReloadMode == HotReloadMode.LiveCoding ? ".lc.obj" : ".lcpt.obj";

			foreach (LinkedAction action in actions)
			{
				if (action.ActionType == ActionType.Compile)
				{
					if (!action.CommandPath.GetFileName().Equals("cl.exe", StringComparison.OrdinalIgnoreCase)
						&& !action.CommandPath.GetFileName().Equals("clang-cl.exe", StringComparison.OrdinalIgnoreCase)
						&& !action.CommandPath.GetFileName().Equals("EpicClang-cl.exe", StringComparison.OrdinalIgnoreCase)
						)
					{
						throw new BuildException("Unable to patch action graph - unexpected executable in compile action ({0})", action.CommandPath);
					}

					List<string> arguments = Utils.ParseArgumentList(action.CommandArguments);

					Action newAction = new(action.Inner);
					action.Inner = newAction;

					// Fix the response file
					int responseFileIdx = 0;
					for (; ; responseFileIdx++)
					{
						if (responseFileIdx == arguments.Count)
						{
							throw new BuildException($"Unable to patch action graph - missing response file argument to {action.CommandPath.GetFileName()}");
						}
						else if (arguments[responseFileIdx].StartsWith('@'))
						{
							break;
						}
					}

					FileReference oldResponseFile = action.RootPaths.GetLocalPath(new FileReference(arguments[responseFileIdx].Substring(1).Trim('\"')));
					FileReference newResponseFile = oldResponseFile.ChangeExtension(".lc.rsp");

					newAction.PrerequisiteItems.Remove(FileItem.GetItemByFileReference(oldResponseFile));
					newAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(newResponseFile));

					const string OutputFilePrefix = "/Fo";

					string[] responseLines = FileReference.ReadAllLines(oldResponseFile);
					for (int idx = 0; idx < responseLines.Length; idx++)
					{
						string responseLine = responseLines[idx];
						if (responseLine.StartsWith(OutputFilePrefix, StringComparison.Ordinal))
						{
							FileReference oldOutputFile = action.RootPaths.GetLocalPath(new FileReference(responseLine.Substring(OutputFilePrefix.Length).Trim('\"')));
							FileItem oldOutputFileItem = action.ProducedItems.First(x => x.Location == oldOutputFile);
							newAction.ProducedItems.Remove(oldOutputFileItem);

							FileReference newOutputFile = oldOutputFile.ChangeExtension(objectFileExtension);
							FileItem newOutputFileItem = FileItem.GetItemByFileReference(newOutputFile);
							newAction.ProducedItems.Add(newOutputFileItem);

							// cl derives the /dynamicdeopt object name from /Fo
							FileReference oldAltOutputFile = oldOutputFile.ChangeExtension(".alt.obj");
							FileItem? oldAltOutputFileItem = action.ProducedItems.FirstOrDefault(x => x.Location == oldAltOutputFile);
							if (oldAltOutputFileItem != null)
							{
								newAction.ProducedItems.Remove(oldAltOutputFileItem);
								newAction.ProducedItems.Add(FileItem.GetItemByFileReference(newOutputFile.ChangeExtension(".alt.obj")));
							}

							originalFileToPatchedFile[oldOutputFile] = newOutputFile;

							string newOutputPath = newOutputFile.FullName;
							if (action.RootPaths.GetVfsOverlayPath(newOutputFile, out string? virtualPath))
							{
								newOutputPath = virtualPath;
							}

							responseLines[idx] = OutputFilePrefix + "\"" + newOutputPath + "\"";
							break;
						}
					}

					// Update dependency file path for cl or clang-cl which is in the response file
					if (action.CommandPath.GetFileName().Equals("cl.exe", StringComparison.OrdinalIgnoreCase) 
					    || action.CommandPath.GetFileName().Equals("clang-cl.exe", StringComparison.OrdinalIgnoreCase)
						|| action.CommandPath.GetFileName().Equals("EpicClang-cl.exe", StringComparison.OrdinalIgnoreCase))
					{
						string sourceDependencyPrefix = action.CommandPath.GetFileName().Equals("cl.exe", StringComparison.OrdinalIgnoreCase) ? "/sourceDependencies" : "/clang:-MD /clang:-MF";
						string extension = action.CommandPath.GetFileName().Equals("cl.exe", StringComparison.OrdinalIgnoreCase) ? ".dep.json" : ".d";

						for (int idx = 0; idx < responseLines.Length; idx++)
						{
							string responseLine = responseLines[idx];
							if (responseLine.StartsWith(sourceDependencyPrefix, StringComparison.Ordinal))
							{
								FileReference oldSourceDependencyFile = action.RootPaths.GetLocalPath(new FileReference(responseLine.Substring(sourceDependencyPrefix.Length).Trim().Trim('\"')));
								FileItem oldSourceDependencyFileItem = action.ProducedItems.First(x => x.Location == oldSourceDependencyFile);
								newAction.ProducedItems.Remove(oldSourceDependencyFileItem);

								FileReference newSourceDependencyFile = new(String.Concat(oldSourceDependencyFile.FullName.AsSpan(0, oldSourceDependencyFile.FullName.Length - extension.Length), extraExt, extension));
								FileItem newSourceDependencyFileItem = FileItem.GetItemByFileReference(newSourceDependencyFile);
								newAction.ProducedItems.Add(newSourceDependencyFileItem);
								newAction.DependencyListFile = newSourceDependencyFileItem;

								string newSourceDependencyPath = newSourceDependencyFile.FullName;
								if (action.RootPaths.GetVfsOverlayPath(newSourceDependencyFile, out string? virtualPath))
								{
									newSourceDependencyPath = virtualPath;
								}

								responseLines[idx] = sourceDependencyPrefix + "\"" + newSourceDependencyPath + "\"";
								break;
							}
						}
					}

					Utils.WriteFileIfChanged(newResponseFile, responseLines, logger);

					arguments[responseFileIdx] = "@" + newResponseFile.FullName;

					// Update the final arguments
					newAction.CommandArguments = Utils.FormatCommandLine(arguments);
				}
			}
		}

		/// <summary>
		/// Patch the action graph for hot reloading, mapping files according to the given dictionary.
		/// </summary>
		public static Dictionary<FileReference, FileReference> PatchActionGraph(IEnumerable<LinkedAction> actions, Dictionary<FileReference, FileReference> originalFileToHotReloadFile)
		{
			// Gather all of the files for link action to be patched.  We're going to need to patch 'em up after we figure out new
			// names for all of the output files and import libraries
			Dictionary<FileReference, FileReference> originalToNewFilePaths = [];

			// Keep a map of the original file names and their new file names, so we can fix up response files after
			Dictionary<string, string> originalFileNameAndNewFileNameList_NoExtensions = [];

			// Finally, we'll keep track of any file items that we had to create counterparts for change file names, so we can fix those up too
			Dictionary<FileItem, FileItem> affectedOriginalFileItemAndNewFileItemMap = [];

			string responseFileExtension = UEToolChain.ResponseExt;
			string scriptExtension = (BuildHostPlatform.Current.Platform == UnrealTargetPlatform.Win64) ? ".bat" : ".sh";

			foreach (LinkedAction action in actions.Where((action) => action.ActionType == ActionType.Link))
			{
				// Find the first produced item that needs to be renamed
				FileItem? producedItem = action.ProducedItems.FirstOrDefault(x => originalFileToHotReloadFile.ContainsKey(x.Location));
				if (producedItem == null)
				{
					continue;
				}

				FileReference? hotReloadFile;
				if (!originalFileToHotReloadFile.TryGetValue(producedItem.Location, out hotReloadFile))
				{
					continue;
				}

				string originalFileNameWithoutExtension = producedItem.Location.GetFileNameWithoutAnyExtensions();
				string newFileNameWithoutExtension = hotReloadFile.GetFileNameWithoutAnyExtensions();

				// Duplicate the action
				Action newAction = new(action);
				action.Inner = newAction;

				// Update this action's list of prerequisite items too
				List<FileItem> updatePrerequisiteItems = [.. newAction.PrerequisiteItems];
				for (int itemIndex = 0; itemIndex < updatePrerequisiteItems.Count; ++itemIndex)
				{
					FileItem originalPrerequisiteItem = updatePrerequisiteItems[itemIndex];
					string newPrerequisiteItemFilePath = ReplaceBaseFileName(originalPrerequisiteItem.AbsolutePath, originalFileNameWithoutExtension, newFileNameWithoutExtension);

					if (originalPrerequisiteItem.AbsolutePath != newPrerequisiteItemFilePath)
					{
						// OK, the prerequisite item's file name changed so we'll update it to point to our new file
						FileItem newPrerequisiteItem = FileItem.GetItemByPath(newPrerequisiteItemFilePath);
						updatePrerequisiteItems[itemIndex] = newPrerequisiteItem;

						// Keep track of it so we can fix up dependencies in a second pass afterwards
						affectedOriginalFileItemAndNewFileItemMap.Add(originalPrerequisiteItem, newPrerequisiteItem);

						int responseExtensionIndex = originalPrerequisiteItem.AbsolutePath.IndexOf(responseFileExtension, StringComparison.InvariantCultureIgnoreCase);
						if (responseExtensionIndex != -1)
						{
							string originalResponseFilePathWithoutExtension = originalPrerequisiteItem.AbsolutePath.Substring(0, responseExtensionIndex);
							string originalResponseFilePath = originalResponseFilePathWithoutExtension + responseFileExtension;

							string newResponseFilePath = ReplaceBaseFileName(originalResponseFilePath, originalFileNameWithoutExtension, newFileNameWithoutExtension);

							originalToNewFilePaths.Add(new FileReference(originalResponseFilePath), new FileReference(newResponseFilePath));
						}

						int scriptExtensionIndex = originalPrerequisiteItem.AbsolutePath.IndexOf(scriptExtension, StringComparison.InvariantCultureIgnoreCase);
						if (scriptExtensionIndex != -1)
						{
							string originalScriptFilePathWithoutExtension = originalPrerequisiteItem.AbsolutePath.Substring(0, scriptExtensionIndex);
							string originalScriptFilePath = originalScriptFilePathWithoutExtension + scriptExtension;

							string newScriptFilePath = ReplaceBaseFileName(originalScriptFilePath, originalFileNameWithoutExtension, newFileNameWithoutExtension);

							originalToNewFilePaths.Add(new FileReference(originalScriptFilePath), new FileReference(newScriptFilePath));
						}
					}
				}
				newAction.PrerequisiteItems = new (updatePrerequisiteItems, FileItem.SortByPath);

				// Update this action's list of produced items too
				List<FileItem> updateProducedItems = [.. newAction.ProducedItems];
				for (int itemIndex = 0; itemIndex < updateProducedItems.Count; ++itemIndex)
				{
					FileItem originalProducedItem = updateProducedItems[itemIndex];

					string newProducedItemFilePath = ReplaceBaseFileName(originalProducedItem.AbsolutePath, originalFileNameWithoutExtension, newFileNameWithoutExtension);
					if (originalProducedItem.AbsolutePath != newProducedItemFilePath)
					{
						// OK, the produced item's file name changed so we'll update it to point to our new file
						FileItem newProducedItem = FileItem.GetItemByPath(newProducedItemFilePath);
						updateProducedItems[itemIndex] = newProducedItem;

						// Keep track of it so we can fix up dependencies in a second pass afterwards
						affectedOriginalFileItemAndNewFileItemMap.Add(originalProducedItem, newProducedItem);
					}
				}
				newAction.ProducedItems = new (updateProducedItems, FileItem.SortByPath);

				// Fix up the list of items to delete too
				List<FileItem> updateDeleteItems = [.. newAction.DeleteItems];
				for (int idx = 0; idx < updateDeleteItems.Count; idx++)
				{
					FileItem? newItem;
					if (affectedOriginalFileItemAndNewFileItemMap.TryGetValue(updateDeleteItems[idx], out newItem))
					{
						updateDeleteItems[idx] = newItem;
					}
				}
				newAction.DeleteItems = new (updateDeleteItems, FileItem.SortByPath);

				// The status description of the item has the file name, so we'll update it too
				newAction.StatusDescription = ReplaceBaseFileName(action.StatusDescription, originalFileNameWithoutExtension, newFileNameWithoutExtension);

				// Keep track of the file names, so we can fix up response files afterwards.
				if (!originalFileNameAndNewFileNameList_NoExtensions.TryGetValue(originalFileNameWithoutExtension, out string? value))
				{
					originalFileNameAndNewFileNameList_NoExtensions[originalFileNameWithoutExtension] = newFileNameWithoutExtension;
				}
				else if (value != newFileNameWithoutExtension)
				{
					throw new BuildException("Unexpected conflict in renaming files; {0} maps to {1} and {2}", originalFileNameWithoutExtension, value, newFileNameWithoutExtension);
				}
			}

			// Rename the files of the pdb strip actions that read a renamed link output with the base file name mapping of that output
			foreach (LinkedAction action in actions.Where((action) => action.ActionType == ActionType.GenerateDebugInfo && action.ProducedItems.Any(x => x.Location.HasExtension(".pdb"))))
			{
				FileItem? renamedPrerequisiteItem = action.PrerequisiteItems.FirstOrDefault(x => affectedOriginalFileItemAndNewFileItemMap.ContainsKey(x));
				if (renamedPrerequisiteItem == null)
				{
					continue;
				}

				string originalFileNameWithoutExtension = renamedPrerequisiteItem.Location.GetFileNameWithoutAnyExtensions();
				string newFileNameWithoutExtension = affectedOriginalFileItemAndNewFileItemMap[renamedPrerequisiteItem].Location.GetFileNameWithoutAnyExtensions();

				Action newAction = new(action);
				action.Inner = newAction;

				List<FileItem> updateProducedItems = [.. newAction.ProducedItems];
				for (int itemIndex = 0; itemIndex < updateProducedItems.Count; ++itemIndex)
				{
					FileItem originalProducedItem = updateProducedItems[itemIndex];
					string newProducedItemFilePath = ReplaceBaseFileName(originalProducedItem.AbsolutePath, originalFileNameWithoutExtension, newFileNameWithoutExtension);
					if (originalProducedItem.AbsolutePath != newProducedItemFilePath)
					{
						FileItem newProducedItem = FileItem.GetItemByPath(newProducedItemFilePath);
						updateProducedItems[itemIndex] = newProducedItem;
						affectedOriginalFileItemAndNewFileItemMap.Add(originalProducedItem, newProducedItem);
					}
				}
				newAction.ProducedItems = new (updateProducedItems, FileItem.SortByPath);

				List<FileItem> updateDeleteItems = [.. newAction.DeleteItems];
				for (int idx = 0; idx < updateDeleteItems.Count; idx++)
				{
					FileItem? newItem;
					if (affectedOriginalFileItemAndNewFileItemMap.TryGetValue(updateDeleteItems[idx], out newItem))
					{
						updateDeleteItems[idx] = newItem;
					}
				}
				newAction.DeleteItems = new (updateDeleteItems, FileItem.SortByPath);

				newAction.CommandArguments = ReplaceBaseFileName(newAction.CommandArguments, originalFileNameWithoutExtension, newFileNameWithoutExtension);
				newAction.StatusDescription = ReplaceBaseFileName(newAction.StatusDescription, originalFileNameWithoutExtension, newFileNameWithoutExtension);
			}

			// Do another pass and update any actions that depended on the original file names that we changed
			foreach (LinkedAction action in actions)
			{
				Action newAction = new(action.Inner);
				List<FileItem> updatePrerequisiteItems = [.. newAction.PrerequisiteItems];
				for (int itemIndex = 0; itemIndex < updatePrerequisiteItems.Count; ++itemIndex)
				{
					FileItem originalFileItem = updatePrerequisiteItems[itemIndex];

					FileItem? newFileItem;
					if (affectedOriginalFileItemAndNewFileItemMap.TryGetValue(originalFileItem, out newFileItem))
					{
						// OK, looks like we need to replace this file item because we've renamed the file
						updatePrerequisiteItems[itemIndex] = newFileItem;
					}
				}
				newAction.PrerequisiteItems = new (updatePrerequisiteItems, FileItem.SortByPath);
				action.Inner = newAction;
			}

			if (originalFileNameAndNewFileNameList_NoExtensions.Count > 0)
			{
				// Update all the paths in link actions
				foreach (LinkedAction action in actions.Where((action) => action.ActionType == ActionType.Link))
				{
					foreach (KeyValuePair<string, string> fileNameTuple in originalFileNameAndNewFileNameList_NoExtensions)
					{
						string originalFileNameWithoutExtension = fileNameTuple.Key;
						string newFileNameWithoutExtension = fileNameTuple.Value;

						Action newAction = new(action.Inner);
						newAction.CommandArguments = ReplaceBaseFileName(action.CommandArguments, originalFileNameWithoutExtension, newFileNameWithoutExtension);
						action.Inner = newAction;
					}
				}

				foreach (KeyValuePair<FileReference, FileReference> item in originalToNewFilePaths)
				{
					// Load the file up
					string fileContents = FileReference.ReadAllText(item.Key);

					// Replace all of the old file names with new ones
					foreach (KeyValuePair<string, string> fileNameTuple in originalFileNameAndNewFileNameList_NoExtensions)
					{
						string originalFileNameWithoutExtension = fileNameTuple.Key;
						string newFileNameWithoutExtension = fileNameTuple.Value;

						fileContents = ReplaceBaseFileName(fileContents, originalFileNameWithoutExtension, newFileNameWithoutExtension);
					}

					// Write out the updated file location
					FileReference.WriteAllText(item.Value, fileContents);
				}
			}

			// Update the action that writes out the module manifests
			foreach (LinkedAction action in actions)
			{
				if (action.ActionType == ActionType.WriteMetadata)
				{
					string arguments = action.CommandArguments;

					// Find the argument for the metadata file
					const string InputArgument = "-Input=";

					int inputIdx = arguments.IndexOf(InputArgument, StringComparison.Ordinal);
					if (inputIdx == -1)
					{
						throw new Exception("Missing -Input= argument to WriteMetadata command when patching action graph.");
					}

					int fileNameIdx = inputIdx + InputArgument.Length;
					if (arguments[fileNameIdx] == '\"')
					{
						fileNameIdx++;
					}

					int fileNameEndIdx = fileNameIdx;
					while (fileNameEndIdx < arguments.Length && (arguments[fileNameEndIdx] != ' ' || arguments[fileNameIdx - 1] == '\"') && arguments[fileNameEndIdx] != '\"')
					{
						fileNameEndIdx++;
					}

					// Read the metadata file
					FileReference targetInfoFile = new(arguments.Substring(fileNameIdx, fileNameEndIdx - fileNameIdx));
					if (!FileReference.Exists(targetInfoFile))
					{
						throw new Exception(String.Format("Unable to find metadata file to patch action graph ({0})", targetInfoFile));
					}
					WriteMetadataTargetInfo targetInfo;
					using (FileStream fileStream = FileReference.Open(targetInfoFile, FileMode.Open, FileAccess.Read, FileShare.Read))
					{
						WriteMetadataTargetInfo? maybeTargetInfo = JsonSerializer.Deserialize<WriteMetadataTargetInfo>(fileStream, WriteMetadataMode.s_serializerOptions);
						targetInfo = maybeTargetInfo ?? throw new BuildLogEventException("Target info file '{FilePath}' was invalid", targetInfoFile);
					}

					// Update the module names
					bool hasUpdatedModuleNames = false;
					foreach (KeyValuePair<FileReference, ModuleManifest> fileNameToVersionManifest in targetInfo.FileToManifest)
					{
						KeyValuePair<string, string>[] manifestEntries = [.. fileNameToVersionManifest.Value.ModuleNameToFileName];
						foreach (KeyValuePair<string, string> manifest in manifestEntries)
						{
							FileReference originalFile = FileReference.Combine(fileNameToVersionManifest.Key.Directory, manifest.Value);

							FileReference? hotReloadFile;
							if (originalFileToHotReloadFile.TryGetValue(originalFile, out hotReloadFile))
							{
								fileNameToVersionManifest.Value.ModuleNameToFileName[manifest.Key] = hotReloadFile.GetFileName();
								hasUpdatedModuleNames = true;
							}
						}
					}

					// Write the hot-reload metadata file and update the argument list
					if (hasUpdatedModuleNames)
					{
						FileReference hotReloadTargetInfoFile = FileReference.Combine(targetInfoFile.Directory, "Metadata-HotReload.json");
						byte[] infoBytes = JsonSerializer.SerializeToUtf8Bytes(targetInfo, WriteMetadataMode.s_serializerOptions);
						DirectoryReference.CreateDirectory(hotReloadTargetInfoFile.Directory);
						FileReference.WriteAllBytesIfDifferent(hotReloadTargetInfoFile, infoBytes);

						Action newAction = new(action.Inner);

						newAction.PrerequisiteItems.RemoveWhere(x => x.Location == targetInfoFile);
						newAction.PrerequisiteItems.Add(FileItem.GetItemByFileReference(hotReloadTargetInfoFile));

						newAction.CommandArguments = arguments.Substring(0, fileNameIdx) + hotReloadTargetInfoFile + arguments.Substring(fileNameEndIdx);

						action.Inner = newAction;
					}
				}
			}

			Dictionary<FileReference, FileReference> patchedOldLocationToNewLocation = [];
			foreach (KeyValuePair<FileItem, FileItem> item in affectedOriginalFileItemAndNewFileItemMap)
			{
				patchedOldLocationToNewLocation.Add(item.Key.Location, item.Value.Location);
			}
			return patchedOldLocationToNewLocation;
		}

		/// <summary>
		/// Patches a set of actions to use a specific list of suffixes for each module name
		/// </summary>
		/// <param name="moduleNameToSuffix">Map of module name to suffix</param>
		/// <param name="makefile">Makefile for the target being built</param>
		/// <param name="actions">Actions to be executed for this makefile</param>
		/// <returns>Collection of file names patched.  Can be null.</returns>
		public static Dictionary<FileReference, FileReference>? PatchActionGraphWithNames(Dictionary<string, int> moduleNameToSuffix, TargetMakefile makefile, List<LinkedAction> actions)
		{
			Dictionary<FileReference, FileReference>? patchedOldLocationToNewLocation = null;
			if (moduleNameToSuffix.Count > 0)
			{
				Dictionary<FileReference, FileReference> oldLocationToNewLocation = [];
				foreach (string hotReloadModuleName in makefile.HotReloadModuleNames)
				{
					int moduleSuffix;
					if (moduleNameToSuffix.TryGetValue(hotReloadModuleName, out moduleSuffix))
					{
						FileItem[] moduleOutputItems = makefile.ModuleNameToOutputItems[hotReloadModuleName];
						foreach (FileItem moduleOutputItem in moduleOutputItems)
						{
							FileReference oldLocation = moduleOutputItem.Location;
							FileReference newLocation = HotReload.ReplaceSuffix(oldLocation, moduleSuffix);
							oldLocationToNewLocation[oldLocation] = newLocation;
						}
					}
				}
				patchedOldLocationToNewLocation = HotReload.PatchActionGraph(actions, oldLocationToNewLocation);
			}
			return patchedOldLocationToNewLocation;
		}

		/// <summary>
		/// Writes a manifest containing all the information needed to create a live coding patch
		/// </summary>
		/// <param name="manifestFile">File to write to</param>
		/// <param name="actions">List of actions that are part of the graph</param>
		/// <param name="originalFileToPatchedFile">Map of original object files to patched object files</param>
		public static void WriteLiveCodingManifest(FileReference manifestFile, List<IExternalAction> actions, Dictionary<FileReference, FileReference> originalFileToPatchedFile)
		{
			// Find all the output object files
			HashSet<FileItem> objectFiles = [];
			foreach (IExternalAction action in actions)
			{
				if (action.ActionType == ActionType.Compile)
				{
					objectFiles.UnionWith(action.ProducedItems.Where(x => x.HasExtension(".obj")));
				}
			}

			// Write the output manifest
			using (JsonWriter writer = new(manifestFile))
			{
				writer.WriteObjectStart();

				IExternalAction? linkAction = actions.FirstOrDefault(x => x.ActionType == ActionType.Link && x.ProducedItems.Any(y => y.HasExtension(".exe") || y.HasExtension(".dll")));
				if (linkAction != null)
				{
					writer.WriteValue("LinkerPath", linkAction.CommandPath.FullName);
				}

				writer.WriteObjectStart("LinkerEnvironment");
				foreach (Nullable<System.Collections.DictionaryEntry> entry in Environment.GetEnvironmentVariables())
				{
					if (entry.HasValue)
					{
						writer.WriteValue(entry.Value.Key.ToString()!, entry.Value.Value!.ToString());
					}
				}
				writer.WriteObjectEnd();

				HashSet<DirectoryReference> vfsPathsAdded = [];
				List<(DirectoryReference virtualPath, DirectoryReference localPath)> vfsPaths = [];

				writer.WriteArrayStart("Modules");
				foreach (IExternalAction action in actions)
				{
					if (action.ActionType == ActionType.Link)
					{
						string GetPath(FileReference fileRef)
						{
							if (action.RootPaths.GetVfsOverlayPath(fileRef, out string? virtualPath))
							{
								return virtualPath.Replace('/', '\\');
							}
							else
							{
								return fileRef.FullName;
							}
						}

						FileItem? outputFile = action.ProducedItems.FirstOrDefault(x => (x.HasExtension(".exe") || x.HasExtension(".dll")) && !x.HasExtension(".alt.exe") && !x.HasExtension(".alt.dll"));
						if (outputFile != null && action.PrerequisiteItems.Any(x => originalFileToPatchedFile.ContainsKey(x.Location)))
						{
							writer.WriteObjectStart();
							writer.WriteValue("Output", GetPath(outputFile.Location));

							writer.WriteArrayStart("Inputs");
							foreach (FileItem inputFile in action.PrerequisiteItems)
							{
								FileReference? patchedFile;
								if (originalFileToPatchedFile.TryGetValue(inputFile.Location, out patchedFile))
								{
									writer.WriteValue(GetPath(patchedFile));
								}
							}
							writer.WriteArrayEnd();

							writer.WriteArrayStart("Libraries");
							foreach (FileItem inputFile in action.PrerequisiteItems)
							{
								if (inputFile.HasExtension(".lib"))
								{
									writer.WriteValue(GetPath(inputFile.Location));
								}
							}
							writer.WriteArrayEnd();

							writer.WriteObjectEnd();

							if (action.RootPaths.UseVfs)
							{
								foreach ((uint id, DirectoryReference vfs, DirectoryReference local) rootPath in action.RootPaths)
								{
									if (vfsPathsAdded.Add(rootPath.vfs))
									{
										vfsPaths.Add((rootPath.vfs, rootPath.local));
									}
								}
							}
						}
					}
				}
				writer.WriteArrayEnd();

				writer.WriteArrayStart("Vfs");
				foreach ((DirectoryReference virtualPath, DirectoryReference localPath) kv in vfsPaths)
				{
					writer.WriteObjectStart();
					writer.WriteValue("Virtual", kv.virtualPath.FullName);
					writer.WriteValue("Local", kv.localPath.FullName);
					writer.WriteObjectEnd();
				}
				writer.WriteArrayEnd();

				writer.WriteObjectEnd();
			}
		}
	}
}
