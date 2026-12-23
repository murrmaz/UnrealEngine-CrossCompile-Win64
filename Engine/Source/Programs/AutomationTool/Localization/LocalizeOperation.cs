// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.
using System;
using System.Collections.Generic;
using System.Linq;
using System.Text;
using System.IO;
using System.Security.Cryptography;
using AutomationTool;
using UnrealBuildTool;
using EpicGames.Core;
using EpicGames.Perforce;
using System.Threading.Tasks;
using Microsoft.Extensions.Logging;
using System.Diagnostics;
using static AutomationTool.CommandUtils;

namespace EpicGames.Localization;

/// <summary>
/// Updates a project's localization data: syncs it, downloads translations from the localization provider, runs the
/// GatherText commandlet for each localization target, uploads the sources to the provider, and submits what changed.
/// The Localize command is its command-line adapter.
/// </summary>
public sealed class LocalizeOperation
{
	/// <summary>
	/// Start of the description of the changelist a run submits, followed by the changelist it localized. Anything that submits on behalf of
	/// the localization automation uses it, and anything that looks for those submits finds them by it.
	/// </summary>
	public const string SubmitDescriptionPrefix = "Localization Automation using CL ";

	/// <summary>
	/// Runs the localization steps the options ask for.
	/// </summary>
	/// <param name="Options">What to gather, and how.</param>
	/// <param name="Logger">Logger for the run.</param>
	/// <returns>False if the options could not be used (the errors are logged) and nothing ran; true otherwise.</returns>
	public static bool Execute(LocalizeOptions Options, ILogger Logger)
	{
		return Execute(Options, Logger, out _);
	}

	/// <summary>
	/// Runs the localization steps the options ask for, and gives the manifests the run gathered.
	/// </summary>
	/// <param name="Options">What to gather, and how.</param>
	/// <param name="Logger">Logger for the run.</param>
	/// <param name="GatheredManifests">The manifest of every target the run tried to gather, and whether its commandlets succeeded, when the run requested the Gather step. Empty otherwise,
	/// even when a monolithic config gathered anyway (it runs every step it declares, see ResolveLocalizationStepNames).</param>
	/// <returns>False if the options could not be used (the errors are logged) and nothing ran; true otherwise.</returns>
	public static bool Execute(LocalizeOptions Options, ILogger Logger, out IReadOnlyList<GatheredTarget> GatheredManifests)
	{
		LocalizeOperation Operation = new LocalizeOperation(Options, Logger);
		GatheredManifests = Operation.GatheredManifests;
		if (!Operation.ResolveOptions())
		{
			return false;
		}
		Operation.RunSteps();
		return true;
	}

	/// <summary>Creates an operation for the given options.</summary>
	/// <param name="InOptions">What to gather, and how.</param>
	/// <param name="InLogger">Logger for the run.</param>
	private LocalizeOperation(LocalizeOptions InOptions, ILogger InLogger)
	{
		Options = InOptions;
		Logger = InLogger;
	}

	private class LocalizationBatch
	{
		public LocalizationBatch(string InUEProjectDirectory, string InLocalizationTargetDirectory, string InRemoteFilenamePrefix, IReadOnlyList<string> InLocalizationProjectNames)
		{
			UEProjectDirectory = InUEProjectDirectory;
			LocalizationTargetDirectory = InLocalizationTargetDirectory;
			RemoteFilenamePrefix = InRemoteFilenamePrefix;
			LocalizationProjectNames = InLocalizationProjectNames;
		}

		public string UEProjectDirectory { get; private set; }
		public string LocalizationTargetDirectory { get; private set; }
		public string RemoteFilenamePrefix { get; private set; }
		public IReadOnlyList<string> LocalizationProjectNames { get; private set; }
	};

	private class LocalizationTask
	{
		public LocalizationTask(LocalizationBatch InBatch, string InUEProjectRoot, string InLocalizationProviderName, int InPendingChangeList, LocalizeOptions InOptions)
		{
			Batch = InBatch;
			RootWorkingDirectory = CombinePaths(InUEProjectRoot, Batch.UEProjectDirectory);
			RootLocalizationTargetDirectory = CombinePaths(InUEProjectRoot, Batch.LocalizationTargetDirectory);

			//Try and find our localization provider
			{
				LocalizationProvider.LocalizationProviderArgs LocProviderArgs;
				LocProviderArgs.RootWorkingDirectory = RootWorkingDirectory;
				LocProviderArgs.RootLocalizationTargetDirectory = RootLocalizationTargetDirectory;
				LocProviderArgs.RemoteFilenamePrefix = Batch.RemoteFilenamePrefix;
				LocProviderArgs.Command = InOptions.ProviderCommand;
				LocProviderArgs.LocalizationBranch = InOptions.LocalizationBranch;
				LocProviderArgs.bUploadAllCultures = InOptions.UploadAllCultures;
				LocProviderArgs.bIsRunningDryRun = InOptions.DryRun;
				LocProviderArgs.PendingChangeList = InPendingChangeList;
				LocProvider = LocalizationProvider.GetLocalizationProvider(InLocalizationProviderName, LocProviderArgs);
			}
		}

		public LocalizationBatch Batch;
		public string RootWorkingDirectory;
		public string RootLocalizationTargetDirectory;
		public LocalizationProvider LocProvider = null;
		public List<ProjectInfo> ProjectInfos = new List<ProjectInfo>();
		public List<IProcessResult> GatherProcessResults = new List<IProcessResult>();
	};

	private abstract class IGatherTextCommandletLauncherStrategy
	{
		public class Args
		{
			public string AbsoluteEditorExePath { get; set; } = "";
			public ERunOptions CommandletRunOptions { get; set; } = ERunOptions.Default;
			public string AbsoluteUEProjectDirectoryPath { get; set; } = "";
			public string UEProjectName { get; set; } = "";
			public string EditorArgs { get; set; } = "";
			public List<string> LocalizationStepNames { get; set; } = new();
			public ILogger Logger { get; set; } = Log.Logger;

			public string GetAbsoluteUEProjectPath()
			{
				// This implies that we're gathering for the Engine 
				if (String.IsNullOrEmpty(UEProjectName))
				{
					return "";
				}
				return Path.Combine(AbsoluteUEProjectDirectoryPath, $"{UEProjectName}.uproject");
			}
		}

		public IGatherTextCommandletLauncherStrategy(IGatherTextCommandletLauncherStrategy.Args InArgs)
		{
			LauncherArgs = InArgs;
		}
		public abstract void LaunchCommandlet(List<LocalizationTask> LocalizationTasks);

		protected readonly IGatherTextCommandletLauncherStrategy.Args LauncherArgs;
		protected ILogger Logger => LauncherArgs.Logger;
	}

	private class BatchedGatherTextCommandletLauncherStrategy : IGatherTextCommandletLauncherStrategy
	{
		public BatchedGatherTextCommandletLauncherStrategy(IGatherTextCommandletLauncherStrategy.Args InArgs) : base(InArgs)
		{

		}
		
		public override void LaunchCommandlet(List<LocalizationTask> LocalizationTasks)
		{
			foreach (var LocalizationTask in LocalizationTasks)
			{
				foreach (var ProjectInfo in LocalizationTask.ProjectInfos)
				{
					List<string> LocalizationConfigFiles = ProjectInfo.GetConfigFilesToRun(LauncherArgs.LocalizationStepNames);
					if (LocalizationConfigFiles.Count > 0)
					{
						string ConcatenatedConfigFiles = String.Join(";", LocalizationConfigFiles);
						string CommandLine = $"\"{LauncherArgs.GetAbsoluteUEProjectPath()}\" -run=GatherText -config=\"{ConcatenatedConfigFiles}\" {LauncherArgs.EditorArgs}";
						Logger.LogInformation("Running localization commandlet for '{Arg0}': {Arguments}", ProjectInfo.ProjectName, CommandLine);
						LocalizationTask.GatherProcessResults.Add(Run(LauncherArgs.AbsoluteEditorExePath, CommandLine, null,	LauncherArgs.CommandletRunOptions));
					}
					else
					{
						Logger.LogInformation($"Localization target '{ProjectInfo.ProjectName}' has no valid config files associated with the specified localization steps. The localization target will not be gathered.");
						LocalizationTask.GatherProcessResults.Add(null);
					}
				}
			}
		}
	}

	private class ConsolidatedGatherTextCommandletLauncherStrategy : IGatherTextCommandletLauncherStrategy
	{
		public ConsolidatedGatherTextCommandletLauncherStrategy(IGatherTextCommandletLauncherStrategy.Args InArgs) : base(InArgs)
		{

		}
		public override void LaunchCommandlet(List<LocalizationTask> LocalizationTasks)
		{
			List<string> ConsolidatedConfigFiles = new List<string>();
			List<string> ProjectsToGather = new List<string>();
			foreach (var LocalizationTask in LocalizationTasks)
			{
				foreach (var ProjectInfo in LocalizationTask.ProjectInfos)
				{
					List<string> LocalizationConfigFiles = ProjectInfo.GetConfigFilesToRun(LauncherArgs.LocalizationStepNames);
					if (LocalizationConfigFiles.Count > 0)
					{
						ConsolidatedConfigFiles.AddRange(ProjectInfo.GetConfigFilesToRun(LauncherArgs.LocalizationStepNames));
						ProjectsToGather.Add(ProjectInfo.ProjectName);
					}
					else
					{
						Logger.LogInformation($"Localization target {ProjectInfo.ProjectName} will not be gathered because it does not have localization config files that can be run.");
					}
					
				}
			}

			// Now that we've consolidated all the config files, we write them out to the Saved Directory 
			string SaveDirectory = Path.Combine(LauncherArgs.AbsoluteUEProjectDirectoryPath, "Saved", "Localization");
			if (!Directory.Exists(SaveDirectory))
			{
				Directory.CreateDirectory(SaveDirectory);
			}
			// we append a GUID to the file name to ensure that parallel gathers can still work without stomping on the file and multiple runs of the Localize command can still result in unique files for debugging 
			string SaveFile = Path.Combine(SaveDirectory, $"ConfigList_{Guid.NewGuid()}.txt");
			File.WriteAllLines(SaveFile, ConsolidatedConfigFiles);

			// now construct the command line and run 
			string CommandLine = $"\"{LauncherArgs.GetAbsoluteUEProjectPath()}\" -run=GatherText -ConfigList=\"{SaveFile}\" {LauncherArgs.EditorArgs}";
			string ConcatenatedProjectsString = String.Join(",", ProjectsToGather);
			Logger.LogInformation($"Consolidating localization gather for following localization targets: \"{ConcatenatedProjectsString}\"");
			Logger.LogInformation($"Running consolidated gather text commandlet - {CommandLine}");
			IProcessResult ConsolidatedProcessResult = Run(LauncherArgs.AbsoluteEditorExePath, CommandLine, null, LauncherArgs.CommandletRunOptions);

			// Go through all tasks and set the gather process result  accordingly for the various projects
			// We need to do this otherwise projects won't be uploaded successfully 
			foreach (var LocalizationTask in LocalizationTasks)
			{
				foreach (var ProjectInfo in LocalizationTask.ProjectInfos)
				{
					List<string> LocalizationConfigFiles = ProjectInfo.GetConfigFilesToRun(LauncherArgs.LocalizationStepNames);
					if (LocalizationConfigFiles.Count > 0)
					{
						LocalizationTask.GatherProcessResults.Add(ConsolidatedProcessResult);
					}
					else
					{
						LocalizationTask.GatherProcessResults.Add(null);
					}
				}
			}
		}
	}

	private readonly LocalizeOptions Options;
	private readonly ILogger Logger;

	private string UEProjectRoot = "";
	private string UEProjectDirectory = "";
	private string UEProjectName = "";
	private List<string> LocalizationProjectNames = new();
	private string LocalizationProviderName = "";
	private List<string> LocalizationStepNames = new();
	private bool bShouldGatherPlugins = false;
	private bool bShouldEnableIncludedPlugins = false;
	private List<string> IncludePlugins = new();
	private List<string> ExcludePlugins = new();
	private bool bShouldGatherPlatforms = false;
	private string AdditionalCommandletArguments = "";
	private List<LocalizationConfigFile> TemplateLocalizationConfigFiles = new List<LocalizationConfigFile>();
	private bool bEnableParallelGather = false;
	private bool bIsRunningDryRun = false;
	private bool bDisableDryRunStartCleanup = false;
	private bool bEnableDryRunEndCleanup = false;
	private bool bImportOnlyChangedPO = false;
	private bool bFilterMonolithicConfigSteps = false;
	private string WorkspaceRevision = null;
	/// <summary>Whether the localization config and content folders are read as the workspace has them, rather than synced to head (-SkipLocalizationSync).</summary>
	private bool bSkipLocalizationSync = false;
	/// <summary>The manifest of every target this run gathered, filled in once its commandlets have run (see Execute).</summary>
	private readonly List<GatheredTarget> GatheredManifests = [];
	private bool bPreserveAutoGeneratedResources = false;
	private bool bConsolidateConfigFiles = false;
	private bool bSkipCI = false;
	private int PendingChangeList = -1;
	private string LoreChangeDescription = null;

	HashSet<string> AutoGeneratedFiles = new();
	HashSet<string> AutoGeneratedDirectories = new();

	/// <summary>Runs every step of the operation, once its options are resolved.</summary>
	private void RunSteps()
	{
		var StartTime = DateTime.UtcNow;

		var LocalizationBatches = new List<LocalizationBatch>();
		// Add the static set of localization projects as a batch
		if (LocalizationProjectNames.Count > 0)
		{
			AddStaticLocalizationBatches(LocalizationBatches);
		}

		// Build up any additional batches needed for platforms
		if (bShouldGatherPlatforms)
		{
			AddPlatformLocalizationBatches(LocalizationBatches);
		}

		// Build up any additional batches needed for plugins
		if (bShouldGatherPlugins)
		{
			HashSet<string> PluginsAdded = new();
			HashSet<string> AdditionalPluginsToExclude = new HashSet<string>();
			AddPluginLocalizationBatches(LocalizationBatches, PluginsAdded, AdditionalPluginsToExclude);
			if (PluginsAdded.Count > 0)
			{
				AutoGeneratePluginLocalizationFiles(PluginsAdded);
			}
			if (AdditionalPluginsToExclude.Count > 0)
			{
				// We now remove these plugins from the include plugins list so that we don't enable them unnecessarily down the line 
				Logger.LogInformation($"Removing {AdditionalPluginsToExclude.Count} additional plugins that do not need to be localized.");
				// Technically we could just set the include plugins to be the added plugisn, but we leave this exclusion explicit to make things clearer
				// Further, additional logic can be included next time to modify what plugisn should be removed 
				IncludePlugins = IncludePlugins.Except(AdditionalPluginsToExclude.ToList()).ToList();
			}
		}

		if (LocalizationBatches.Count == 0)
		{
			Logger.LogWarning("No localization batches found from input parameters provided. Nothing will be localized.");
			return;
		}

		// Create a single changelist to use for all changes
		if ((P4Enabled || LoreEnabled) && !bIsRunningDryRun)
		{
			var ChangeListCommitMessage = $"{SubmitDescriptionPrefix}{CurrentChangelist}";
			if (File.Exists(CombinePaths(CmdEnv.LocalRoot, @"Engine/Restricted/NotForLicensees/Build/EpicInternal.txt")))
			{
				ChangeListCommitMessage += "\n#okforgithub ignore";
			}
			if (bSkipCI)
			{
				ChangeListCommitMessage += "\n#skipci";
			}

			if (LoreEnabled)
			{
				LoreChangeDescription = ChangeListCommitMessage;
			}
			else
			{
				PendingChangeList = P4.CreateChange(P4Env.Client, ChangeListCommitMessage);
			}
		}

		// Prepare to process each localization batch
		var LocalizationTasks = new List<LocalizationTask>();
		foreach (var LocalizationBatch in LocalizationBatches)
		{
			var LocalizationTask = new LocalizationTask(LocalizationBatch, UEProjectRoot, LocalizationProviderName, PendingChangeList, Options);
			LocalizationTasks.Add(LocalizationTask);

			// Make sure the Localization configs and content is up-to-date to ensure we don't get errors later on
			// we still run this in a dry run to bring all the gather configs up to date
			if (bSkipLocalizationSync)
			{
				Logger.LogInformation("Not syncing the localization content (-SkipLocalizationSync): it is read as the workspace has it");
			}
			else if (P4Enabled || LoreEnabled)
			{
				Logger.LogInformation("Sync necessary content to head revision");
				SourceControl.Sync(CurrentDepotBranch + "/" + LocalizationTask.Batch.LocalizationTargetDirectory + "/Config/Localization/...");
				SourceControl.Sync(CurrentDepotBranch + "/" + LocalizationTask.Batch.LocalizationTargetDirectory + "/Content/Localization/...");
			}

			// Generate the info we need to gather for each project
			foreach (var ProjectName in LocalizationTask.Batch.LocalizationProjectNames)
			{
				LocalizationTask.ProjectInfos.Add(GenerateProjectInfo(LocalizationTask.RootLocalizationTargetDirectory, ProjectName, LocalizationStepNames));
			}
		}

		// This command schedules the commandlets, so the cleanup is entirely its own responsability (not the step's reponsability).
		// The scheduled commandlets are not responsible to clean up after themselves (see where -DisableDryRunStartCleanup is added to their arguments).
		// Cleared before anything is downloaded, so this run reads nothing a previous one left behind.
		if (bIsRunningDryRun && !bDisableDryRunStartCleanup)
		{
			// One left behind would be read in place of its real file, so the run would not show what a real one does
			if (!DeleteDryRunFiles(LocalizationBatches))
			{
				throw new AutomationException("Dry run: could not delete the _dryrun files a previous run left (see the warnings above), which this run would read in place of the real files.");
			}
		}

		// Hash the current PO files on disk so we can work out whether they actually change
		Dictionary<string, byte[]> InitalPOFileHashes = null;
		if ((P4Enabled || LoreEnabled) && !bIsRunningDryRun)
		{
			if (LoreEnabled)
			{
				// The commandlets run with -SCCProvider=None; their output is collected from local status under the localization folders, which the syncs above may have created
				Lore.Features.BeginEditorChanges(null, LocalizationBatches
					.SelectMany(Batch => new[] { "Config", "Content" }.Select(Folder => new DirectoryReference(CombinePaths(UEProjectRoot, Batch.LocalizationTargetDirectory, Folder, "Localization"))))
					.Where(Dir => DirectoryExists(Dir.FullName)));
			}
			InitalPOFileHashes = GetPOFileHashes(LocalizationBatches, UEProjectRoot);
		}

		InitializeLocalizationProvider(LocalizationTasks);

		// Download the latest translations from our localization provider
		if (LocalizationStepNames.Contains("Download"))
		{
			NarrowWorkToChangedTranslations(LocalizationTasks);
			Dictionary<ProjectInfo, LocalizationTransferResult> DownloadResults = DownloadFilesFromLocalizationProvider(LocalizationTasks);

			// A download with no failure is its last success, the point up to which nothing needs fetching again, and one
			// that brought new content is its last change, which an import has yet to take. One that did neither leaves
			// both alone, so an import with nothing new to take can still be skipped.
			if (!RecordStepRevisions(LocalizationTasks, LocInfoFile.StepNames.Download, DownloadResults))
			{
				// Before any commandlet, so nothing is submitted: the downloaded files would no longer match what their
				// localization info files record, and a later run could skip importing them
				throw new AutomationException("Could not record the download in every localization info file, so this run stops before submitting anything.");
			}
		}

		// Begin the gather command for each task
		// These can run in parallel when ParallelGather is enabled
		StartGatherCommands(LocalizationTasks);

		// Wait for each commandlet process to finish and report the result.
		// This runs even for non-parallel execution to log the exit state of the process.
		WaitForCommandletResults(LocalizationTasks);

		if (LocalizationStepNames.Contains("Gather"))
		{
			AddGatheredManifests(LocalizationTasks);
		}

		if (!bPreserveAutoGeneratedResources)
		{
			CleanUpAutoGeneratedFiles();
		}

		// Upload the latest sources to our localization provider.
		// Skipped in a dry run to avoid pushing any changes to the localization provider.
		if (LocalizationStepNames.Contains("Upload") && !bIsRunningDryRun)
		{
			UploadFilesToLocalizationProvider(LocalizationTasks);
		}

		// Clean-up the changelist so it only contains the changed files, and then submit it (if we were asked to)
		if ((P4Enabled || LoreEnabled) && !bIsRunningDryRun)
		{
			// Revert any PO files that haven't changed aside from their header, 
			// and ensure that any that have are added/edited in source control
			FinalizeSourceControlState(LocalizationBatches, InitalPOFileHashes);

			// Submit that single changelist now
			if (AllowSubmit)
			{
				int SubmittedChangeList;
				if (LoreEnabled)
				{
					Lore.Features.SubmitEditorChanges(LoreChangeDescription, "Localisation");
				}
				else
				{
					P4.Submit(PendingChangeList, out SubmittedChangeList);
				}
			}
		}

		// The end of this command's cleanup (see the start comment for the explanation on responsability), done here once every commandlet has run.
		// Generated DryRun content is kept by default to be inspected (so this end cleanup is optional via a commandline argument).
		if (bIsRunningDryRun && bEnableDryRunEndCleanup)
		{
			DeleteDryRunFiles(LocalizationBatches);
		}

		var RunDuration = (DateTime.UtcNow - StartTime).TotalMilliseconds;
		Logger.LogInformation("Localize command finished in {Arg0} seconds", RunDuration / 1000);
	}

	/// <summary>
	/// Adds the manifest of every target the run tried to gather to GatheredManifests, with whether its commandlets succeeded, so a
	/// caller can tell a failed target from one that wasn't part of the run. A Gather step always has the export settings (see
	/// GenerateProjectInfo), which name the manifest it writes.
	/// </summary>
	/// <param name="LocalizationTasks">The tasks whose commandlets have run.</param>
	private void AddGatheredManifests(List<LocalizationTask> LocalizationTasks)
	{
		foreach (LocalizationTask LocalizationTask in LocalizationTasks)
		{
			for (int ProjectIndex = 0; ProjectIndex < LocalizationTask.ProjectInfos.Count; ++ProjectIndex)
			{
				ProjectInfo ProjectInfo = LocalizationTask.ProjectInfos[ProjectIndex];
				IProcessResult RunResult = LocalizationTask.GatherProcessResults[ProjectIndex];
				if (ProjectInfo.ExportInfo != null)
				{
					// The destination path is relative to the project, not to the target's own directory (eg, a plugin's)
					FileReference ManifestFile = FileReference.Combine(new DirectoryReference(LocalizationTask.RootWorkingDirectory), ProjectInfo.ExportInfo.DestinationPath, ProjectInfo.ExportInfo.ManifestName);
					bool bSucceeded = RunResult != null && RunResult.ExitCode == 0;
					GatheredManifests.Add(new GatheredTarget(ProjectInfo.ProjectName, ManifestFile, bSucceeded));
				}
			}
		}
	}

	/// <summary>
	/// The localization steps to run: each one asked for in its documented spelling, without GenerateReports when Gather
	/// runs (as Gather does all it does), and always Monolithic, the marker that lets monolithic configs run.
	/// </summary>
	/// <param name="RequestedStepNames">Steps asked for in any case, such as "gather". Null asks for every step but GenerateReports.</param>
	/// <returns>The step names to run.</returns>
	internal static List<string> ResolveLocalizationStepNames(IReadOnlyList<string> RequestedStepNames)
	{
		var StepNames = new List<string>();
		if (RequestedStepNames == null)
		{
			StepNames.AddRange([ "Download", "Gather", "Import", "Export", "Compile", "Upload" ]);
		}
		else
		{
			// Step names are matched exactly from here on, so take each in its documented spelling, whatever its case
			string[] KnownStepNames = [ "Download", "Gather", "Import", "Export", "Compile", "GenerateReports", "Upload" ];
			foreach (var StepName in RequestedStepNames)
			{
				string TrimmedStepName = StepName.Trim();
				StepNames.Add(KnownStepNames.FirstOrDefault(KnownStepName => String.Equals(KnownStepName, TrimmedStepName, StringComparison.OrdinalIgnoreCase)) ?? TrimmedStepName);
			}
		}
		if (StepNames.Contains("Gather"))
		{
			// Gather runs a superset of the GenerateReports step, so if we're running Gather, we can skip GenerateReports
			StepNames.Remove("GenerateReports");
		}
		StepNames.Add("Monolithic"); // Always allow the monolithic scripts to run as we don't know which steps they do
		return StepNames;
	}

	/// <summary>Turns the options into the settings the steps run with, logging what they turn on.</summary>
	/// <returns>False if the template localization config files could not be used (the errors are logged).</returns>
	private bool ResolveOptions()
	{
		UEProjectRoot = Options.UEProjectRoot?.FullName ?? CmdEnv.LocalRoot;
		UEProjectDirectory = Options.UEProjectDirectory;
		if (UEProjectDirectory == null)
		{
			throw new AutomationException("Missing required localization option: 'UEProjectDirectory'");
		}

		UEProjectName = Options.UEProjectName ?? "";

		foreach (var ProjectName in Options.LocalizationProjectNames)
		{
			LocalizationProjectNames.Add(ProjectName.Trim());
		}

		LocalizationProviderName = Options.LocalizationProviderName ?? "";

		LocalizationStepNames = ResolveLocalizationStepNames(Options.LocalizationSteps);

		bShouldEnableIncludedPlugins = Options.EnableIncludedPlugins;

		LocalizationTargetHelper.PluginNames ResolvedPluginNames = LocalizationTargetHelper.ResolvePluginNames(
			UEProjectRoot, UEProjectDirectory, UEProjectName, Options.GatherPlugins,
			Options.IncludePlugins, Options.IncludePluginsDirectories, Options.ExcludePlugins, Options.ExcludePluginsDirectories);
		bShouldGatherPlugins = ResolvedPluginNames.GatherPlugins;
		IncludePlugins = ResolvedPluginNames.IncludePlugins;
		ExcludePlugins = ResolvedPluginNames.ExcludePlugins;

		bShouldGatherPlatforms = Options.IncludePlatforms;

		AdditionalCommandletArguments = Options.AdditionalCommandletArguments ?? "";

		bEnableParallelGather = Options.ParallelGather;
		if (bEnableParallelGather)
		{
			Logger.LogInformation("Parallel gather enabled. Multiple instances of the editor will be used to gather each individual localization batch.");
		}

		bIsRunningDryRun = Options.DryRun;
		// The provider is a dry run when its command says so, so a run that isn't would submit what the provider never really downloaded
		if (!bIsRunningDryRun && Options.ProviderCommand != null && (Options.ProviderCommand.ParseParam("DryRun") || Options.ProviderCommand.ParseParam("Preview")))
		{
			throw new AutomationException("The localization provider's command asks for a dry run (-DryRun or -Preview), but the localization options do not. Set LocalizeOptions.DryRun to match.");
		}
		bDisableDryRunStartCleanup = Options.DisableDryRunStartCleanup;
		bEnableDryRunEndCleanup = Options.EnableDryRunEndCleanup;
		// The commandlets run as dry runs too, so they read what this command downloaded. With a scheduler, the cleanup is
		// the scheduler's responsability alone, not the commandlets responsability: therefore -DisableDryRunStartCleanup is always passed.
		// Each commandlet is told not to clean up at its start/end to be able to use the ouput of other dependency steps
		// However, a commandlet running on its own, without a scheduler, still need to cleans up for itself.
		if (bIsRunningDryRun)
		{
			Logger.LogInformation("Running a dry run. Steps write _dryrun files beside the real ones, and nothing is uploaded or submitted.");
			AdditionalCommandletArguments += " -DryRun -DisableDryRunStartCleanup";
		}

		// The workspace revision is recorded next to each manifest as its gather revision, so it's only taken from whoever synced the workspace and
		// knows it for sure. P4Env.Changelist is the newest synced changelist, which can be newer than the gathered files (eg, once a previous run of
		// this command has synced the localization data to head)
		WorkspaceRevision = Options.WorkspaceRevision;
		if (!String.IsNullOrEmpty(WorkspaceRevision))
		{
			Logger.LogInformation($"Gathering at workspace revision {WorkspaceRevision}. It will be recorded next to each manifest.");
		}

		// The localization data is synced to head by default (see RunSteps), which is newer than the workspace revision once later
		// localization data was submitted (eg, by a run gathering this same revision). Skipping the sync reads it as the workspace has it
		bSkipLocalizationSync = Options.SkipLocalizationSync;
		// A real run would gather the workspace's older data, upload it to the provider and only then fail to submit over newer files
		if (bSkipLocalizationSync && !bIsRunningDryRun)
		{
			throw new AutomationException("-SkipLocalizationSync is only allowed in a dry run (-DryRun): a real run must sync the localization data to head, which it submits over.");
		}

		bImportOnlyChangedPO = Options.ImportOnlyChangedPO;
		// We pass the incremental gather switch along for UGatherTextCommandlet to decide how each target is gathered
		// It needs revision control, which runs without Perforce don't give the commandlets (see -EnableSCC below). A dry run has it
		// too: the commandlet then only reads it, to list what changed
		if (Options.IncrementalGather)
		{
			if (!P4Enabled)
			{
				Logger.LogWarning("An incremental gather needs revision control (Perforce enabled). Every target will be gathered in full.");
			}
			else
			{
				Logger.LogInformation("Running an incremental gather. The incremental gather switch will be passed along to all localization commandlets to be run.");
				AdditionalCommandletArguments += " -IncrementalGather";
			}
		}
		bFilterMonolithicConfigSteps = Options.FilterMonolithicConfigSteps;

		bPreserveAutoGeneratedResources = Options.PreserveAutoGeneratedResources;
		if (bPreserveAutoGeneratedResources)
		{
			Logger.LogInformation("Preserving auto-generated content. Auto-generated files and folders will not be automatically cleaned up at the end of this command.");
		}

		bConsolidateConfigFiles = Options.ConsolidateConfigFiles;
		if (bConsolidateConfigFiles)
		{
			Logger.LogInformation("Consolidating config files for various localization targets. A single instance of the Editor will be run to perform all localization gather steps.");
		}

		bSkipCI = Options.SkipCI;

		return LoadTemplateLocalizationConfigFiles();
	}

	/// <summary>Loads the template localization config files the options name.</summary>
	/// <returns>False if any could not be found or loaded, or they don't fit together (the errors are logged).</returns>
	private bool LoadTemplateLocalizationConfigFiles()
	{
		if (Options.TemplateLocalizationConfigFiles.Count == 0)
		{
			Logger.LogInformation("No template localization config files provided. Default localization config values will be used for Auto localization config generation.");
			// No template parameter exists, it's still considered a success 
			return true;
		}

		List<string> LocalizationConfigFileStrings = new List<string>();
		bool bShouldEarlyOut = false;
		foreach (string TemplateLocalizationConfigFile in Options.TemplateLocalizationConfigFiles)
		{
			string absoluteTemplateFilePath = Path.IsPathRooted(TemplateLocalizationConfigFile) 
					? TemplateLocalizationConfigFile
					: Path.Combine(UEProjectRoot, UEProjectDirectory, TemplateLocalizationConfigFile);
			if (!File.Exists(absoluteTemplateFilePath))
			{ 
				Logger.LogError($"Provided relative template file path '{TemplateLocalizationConfigFile}' expands to absolute file path '{absoluteTemplateFilePath}' which cannot be found. Please check the template file paths provided are correct.");
				bShouldEarlyOut = true; 
				continue;
			}
			LocalizationConfigFileStrings.Add(absoluteTemplateFilePath);
		}

		if (bShouldEarlyOut)
		{
			Logger.LogError("1 or more provided template localization config files could not be found on disk. Please check the paths are correct and relative to the provided UEProjectDirectory.");
			return false;
		}

		// We assume if more than 1 template file is provided that this is intended for modular localization config files 
		if (LocalizationConfigFileStrings.Count > 1)
		{
			foreach (string TemplateLocalizationConfigFile in LocalizationConfigFileStrings)
			{
				if (!LocalizationUtilities.IsModularLocalizationConfigFile(TemplateLocalizationConfigFile))
				{
					Logger.LogError($"Provided template localization config file '{TemplateLocalizationConfigFile}' is not a Monolithic localization config file.");
					bShouldEarlyOut = true;
					continue;
				}
			}

			if (bShouldEarlyOut)
			{
				Logger.LogError("Provided template localization config files all expected to be Monolithic localization config files. 1 or more provided template files are not Monolithic.");
				return false;
			}
		}
		// @TODOLocalization: Handle the monolithic template loc config file that's currently not supported 
		// At this point we know all of the files exist and we have verified whether or not the files are all valid/if there are copies etc
		// We load the localization config files up front here because the template files should really only be loaded once instead of every single time for every plugin 
		foreach (string TemplateLocalizationConfigFile in LocalizationConfigFileStrings)
		{
			LocalizationConfigFile template = LocalizationConfigFile.Load(TemplateLocalizationConfigFile);
			if (template == null)
			{
				Logger.LogError($"Failed to load template localization config file '{TemplateLocalizationConfigFile}'. Verify that the provided template localization config file is correct and properly formatted.");
				bShouldEarlyOut = true;
				continue;
			}
			Logger.LogInformation($"Template localization config file '{TemplateLocalizationConfigFile}' successfully loaded and will be be used for Auto localization config generation.");
			TemplateLocalizationConfigFiles.Add(template);
		}

		if (bShouldEarlyOut)
		{
			Logger.LogError("1 or more provided template localization config files failed to be loaded. Verify that all provided template localization config files are valid and correctly formatted.");
			return false;
		}
		return true;
	}

	private void AddStaticLocalizationBatches(List<LocalizationBatch> LocalizationBatches)
	{
		LocalizationBatches.Add(new LocalizationBatch(UEProjectDirectory, UEProjectDirectory, "", LocalizationProjectNames));
	}

	private void AddPlatformLocalizationBatches(List<LocalizationBatch> LocalizationBatches)
	{
		foreach (LocalizationTargetHelper.TargetSet PlatformTargets in LocalizationTargetHelper.FindPlatformTargets(UEProjectRoot, UEProjectDirectory))
		{
			LocalizationBatches.Add(new LocalizationBatch(UEProjectDirectory, PlatformTargets.RootRelativeDirectory, PlatformTargets.RemoteFilenamePrefix, PlatformTargets.TargetNames));
		}
	}

	private void AddPluginLocalizationBatches(List<LocalizationBatch> LocalizationBatches, HashSet<string> PluginsAdded, HashSet<string> AdditionalPluginsToExclude)
	{
		LocalizationTargetHelper.PluginTargets PluginTargets = LocalizationTargetHelper.FindPluginTargets(UEProjectRoot, UEProjectDirectory, UEProjectName, IncludePlugins, ExcludePlugins);
		foreach (LocalizationTargetHelper.TargetSet PluginTargetSet in PluginTargets.TargetSets)
		{
			LocalizationBatches.Add(new LocalizationBatch(UEProjectDirectory, PluginTargetSet.RootRelativeDirectory, PluginTargetSet.RemoteFilenamePrefix, PluginTargetSet.TargetNames));
		}
		PluginsAdded.UnionWith(PluginTargets.PluginsAdded);
		AdditionalPluginsToExclude.UnionWith(PluginTargets.PluginsToExclude);

		// If we had an explicit list of plugins to include, warn if any were missing
		foreach (string PluginName in PluginTargets.MissingPlugins)
		{
			Logger.LogWarning("The plugin '{PluginName}' specified by -IncludePlugins wasn't found and will be skipped.", PluginName);
		}

		foreach (string AdditionalPluginToExclude in AdditionalPluginsToExclude)
		{
			Logger.LogInformation($"The plugin '{AdditionalPluginToExclude}' has no localization targets that needs localizing and will be skipped.");
		}
	}

	private string GetSourceControlArguments()
	{
		return P4Enabled
			? String.Format("-SCCProvider=Perforce -P4Port={0} -P4User={1} -P4Client={2} -P4Passwd={3} -P4Changelist={4} -EnableSCC -DisableSCCSubmit", P4Env.ServerAndPort, P4Env.User, P4Env.Client, P4.GetAuthenticationToken(), PendingChangeList)
			: "-SCCProvider=None";
	}

	private string BuildEditorArguments()
	{
		var EditorArguments = GetSourceControlArguments();
		if (!String.IsNullOrEmpty(WorkspaceRevision))
		{
			EditorArguments += String.Format(" -WorkspaceRevision={0}", WorkspaceRevision);
		}
		if (IsBuildMachine)
		{
			EditorArguments += " -BuildMachine";
		}
		EditorArguments += " -Unattended";
		EditorArguments += " -NoShaderCompile";
		//EditorArguments += " -LogLocalizationConflicts";

		// A monolithic config declares every step in one file, so only the commandlet can filter within it. Opt-in,
		// because such a config has always run every step it declares. "Monolithic" is our own marker for selecting
		// such a file, not a step.
		if (bFilterMonolithicConfigSteps)
		{
			var StepNamesToForward = LocalizationStepNames.Where(StepName => StepName != "Monolithic").ToList();
			if (StepNamesToForward.Count > 0)
			{
				EditorArguments += String.Format(" -LocalizationSteps={0}", String.Join(",", StepNamesToForward));
			}
		}

		if (bEnableParallelGather)
		{
			EditorArguments += " -multiprocess";
		}

		AppendEnableIncludedPluginsArgument();

		if (!String.IsNullOrEmpty(AdditionalCommandletArguments))
		{
			EditorArguments += " " + AdditionalCommandletArguments;
		}
		return EditorArguments;
	}

	private void AppendEnableIncludedPluginsArgument()
	{
		if (!bShouldEnableIncludedPlugins)
		{
			Logger.LogInformation("Included plugins will not be auto enabled in commandlets.");
			return;
		}

		Logger.LogInformation($"Included plugins requested to be enabled. All specified included plugins that are not excluded and pass filtering will be enabled.");
		// We append all the included plugins to -EnablePlugins if -EnableIncludedPlugins is enabled. This wil ensure that the plugin content and metadata will be loaded.
		// @TODOLocalization: Ideally the enabling of plugins should be per batch, otherwise each instance of the editor is enabling a bunch of plugins it doesn't need 
		HashSet<string> PluginsToEnableSet = IncludePlugins.Except(ExcludePlugins).ToHashSet();
		string EnablePluginsToken = "-EnablePlugins=";
		if (!string.IsNullOrEmpty(AdditionalCommandletArguments))
		{
			// It's possible that there are already specified values for -EnabledPlugins, we willneed to try and parse them first.

			int EnablePluginsTokenIndex = AdditionalCommandletArguments.IndexOf(EnablePluginsToken);
			string EnablePluginsOldValue = "";
			if (EnablePluginsTokenIndex > -1)
			{
				// -EnablePlugins token exists in the additional commandlet args. We need to process it 
				Logger.LogInformation("-EnablePlugins already provided as an argument. Adding plugins provided to the full ist of plugins to enable.");
				int EnablePluginsValueStartIndex = EnablePluginsTokenIndex + EnablePluginsToken.Length;
				// We try and find the end of the string where it's separated by a space  between the next token. IndexOf() returns -1 if it can't find the space.
				// We decrement by 1 as we need the index of the last character not the index of the string 
				int EnablePluginsValueEndIndex = AdditionalCommandletArguments.IndexOf(" ", EnablePluginsValueStartIndex) - 1;
				// We can't find a next space. This means we're the last parameter in AdditionalCommandletArguments. The end index will be the length of the string - 1
				if (EnablePluginsValueEndIndex < 0)
				{
					EnablePluginsValueEndIndex = AdditionalCommandletArguments.Length - 1;
				}

				// Isolate the value of -EnablePlugins and add them to our list of plugins to enable 
				EnablePluginsOldValue = AdditionalCommandletArguments.Substring(EnablePluginsValueStartIndex, EnablePluginsValueEndIndex - EnablePluginsValueStartIndex + 1);
				foreach (string Plugin in EnablePluginsOldValue.Split(','))
				{
					PluginsToEnableSet.Add(Plugin.Trim());
				}
				// Now that we have parsed the values, we remove the field from the command line to add it in below 
				AdditionalCommandletArguments = AdditionalCommandletArguments.Remove(EnablePluginsTokenIndex, EnablePluginsValueEndIndex - EnablePluginsTokenIndex + 1);
				Logger.LogInformation($"Removed '{EnablePluginsToken}' argument from provided AdditionalCommandletArguments. Remaining value is '-AdditionalCommandletArgument={AdditionalCommandletArguments}'");
			}
		}

		if (PluginsToEnableSet.Count == 0)
		{
			Logger.LogInformation("No included plugins to enable.");
			return;
		}

		Logger.LogInformation("Filtering out GFP plugins from being enabled.");
		string GameFeaturesPluginDirectory = "GameFeatures";
		// We filter out GFPs from being auto-enabled in commandlets as we want the release versions of plugisn to be respected
		// The GFP system has ultimate authority of whether a GFP can be loaded. Thus force loading plugins can fail if the GFP system determines that it should not be loaded and cause errors. We bypass that by filtering GFPs out. 
		List<string> PluginsToRemove = new();
		foreach (string Plugin in PluginsToEnableSet)
		{
			PluginInfo Info = Plugins.GetPlugin(Plugin);
			if (Info is null)
			{
				PluginsToRemove.Add(Plugin);
				continue;
			}

			if (Info.Directory.ContainsName(GameFeaturesPluginDirectory, 0))
			{
				PluginsToRemove.Add(Plugin);
			}
		}
		if (PluginsToRemove.Count > 0)
		{
			Logger.LogInformation($"Removing {PluginsToRemove.Count} game feature plugins from plugins to be enabled.");
			foreach (string Plugin in PluginsToRemove)
			{
				Logger.LogInformation($"Removing GFP '{Plugin}' from being enabled.");
				PluginsToEnableSet.Remove(Plugin);
			}
		}
		
		if (PluginsToEnableSet.Count == 0)
		{
			Logger.LogInformation("All requested included plugins to be enabled have been filtered out. No specified included plugins will be enabled.");
			return;
		}
		string EnablePluginsNewValue = String.Join(',', PluginsToEnableSet.ToArray());
		Logger.LogInformation($"Appending following plugins to be enabled: {EnablePluginsNewValue}");

		// The token was either previously removed or never existed, we'll add it to the end 
		AdditionalCommandletArguments += " " + EnablePluginsToken + EnablePluginsNewValue;
		Logger.LogInformation($"AdditionalCommandletArguments='{AdditionalCommandletArguments}'");	
	}

	private void InitializeLocalizationProvider(List<LocalizationTask> LocalizationTasks)
	{
		foreach (var LocalizationTask in LocalizationTasks)
		{
			if (LocalizationTask.LocProvider != null)
			{
				foreach (var ProjectInfo in LocalizationTask.ProjectInfos)
				{
					Task SetupTask = LocalizationTask.LocProvider.InitializeProjectWithLocalizationProvider(ProjectInfo.ProjectName, ProjectInfo.ImportInfo);
					SetupTask.Wait();
				}
			}
		}
	}

	/// <summary>
	/// Asks the provider which translations have moved since we last took them, and marks the import of any target
	/// with no changes to be skipped. Needs two optional capabilities; without either, or on any failure, every file
	/// is downloaded and imported as before.
	/// </summary>
	private void NarrowWorkToChangedTranslations(List<LocalizationTask> LocalizationTasks)
	{
		if (!bImportOnlyChangedPO)
		{
			return;
		}

		if (!P4Enabled)
		{
			Logger.LogInformation("Import only changed PO: DISABLED - no revision control available to date the recorded download against. Downloading and importing everything.");
			return;
		}

		if (String.IsNullOrEmpty(WorkspaceRevision))
		{
			Logger.LogInformation("Import only changed PO: DISABLED - no workspace revision to record what this run downloads and imports. Downloading and importing everything.");
			return;
		}

		// Projects whose provider can answer "what changed", each paired with when it last downloaded.
		var ChangeAwareProjects = new List<(LocalizationTask Task, ProjectInfo ProjectInfo, DateTime? DownloadedUpToUtc)>();
		var UnsupportedProviderNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
		int UndefinedWatermarkCount = 0;

		foreach (LocalizationTask LocalizationTask in LocalizationTasks)
		{
			foreach (ProjectInfo ProjectInfo in LocalizationTask.ProjectInfos)
			{
				if (!(LocalizationTask.LocProvider is IChangedPortableObjectProvider))
				{
					UnsupportedProviderNames.Add(String.IsNullOrEmpty(LocalizationProviderName) ? "<none>" : LocalizationProviderName);
					continue;
				}

				// Without import info we do not know where this project's files live, so we cannot reason about them
				// and it keeps downloading and importing everything.
				if (ProjectInfo.ImportInfo == null)
				{
					continue;
				}

				// When every file was last downloaded with no failure, taken from what the download recorded rather than
				// from when the portable object files happen to have been committed. Nothing recorded leaves this
				// undefined, which costs a redundant download rather than a missed translation.
				string LocInfoPath = LocInfoFile.GetLocInfoPath(LocalizationTask.RootWorkingDirectory, ProjectInfo.ImportInfo);
				string DownloadRevision = LocInfoFile.ReadStepRevision(LocInfoPath, LocInfoFile.StepNames.Download, LocInfoFile.RevisionNames.LastSucceeded);
				DateTime? DownloadedUpToUtc = PerforceRevisionTime.TryGetUtc(P4, DownloadRevision);
				if (!DownloadedUpToUtc.HasValue)
				{
					++UndefinedWatermarkCount;
				}

				ChangeAwareProjects.Add((LocalizationTask, ProjectInfo, DownloadedUpToUtc));
			}
		}

		if (ChangeAwareProjects.Count == 0)
		{
			Logger.LogInformation(
				"Import only changed PO: DISABLED - provider '{Provider}' cannot report which PO files changed. Downloading and importing everything.",
				LocalizationProviderName);
			return;
		}

		Logger.LogInformation(
			"Import only changed PO: ENABLED (provider: {Provider}). {Projects} project(s), {Undefined} of them with no recorded download yet.",
			LocalizationProviderName, ChangeAwareProjects.Count, UndefinedWatermarkCount);

		foreach (string UnsupportedProviderName in UnsupportedProviderNames)
		{
			Logger.LogInformation("Import only changed PO: provider '{Provider}' does not support it, so its targets download and import everything.", UnsupportedProviderName);
		}

		// A gather can add keys that the portable object files already hold translations for, and only an import
		// puts those onto the newly gathered entries. "Nothing new from the vendor" says nothing about that, so a
		// run that gathers keeps its import. The provider is still asked, as it may be able to spare downloads.
		bool bRunGathers = LocalizationStepNames.Contains("Gather");

		// Skipping assumes the files we hold match the archives, which the recorded revisions vouch for. Should one
		// hold a download that was never imported anyway, submitted before revisions were recorded or from outside
		// this command, an export here rewrites it from the archives, so the next run sees it differ and imports it.
		// Without an export it could look current indefinitely.
		bool bRunExports = LocalizationStepNames.Contains("Export");

		bool bKeepEveryImport = bRunGathers || !bRunExports;
		if (bKeepEveryImport)
		{
			Logger.LogInformation("Import only changed PO: this run {Reason}, so every import is kept.", bRunGathers ? "gathers" : "does not export");
		}

		int SkippedImportCount = 0;
		foreach ((LocalizationTask Task, ProjectInfo ProjectInfo, DateTime? DownloadedUpToUtc) ChangeAwareProject in ChangeAwareProjects)
		{
			HashSet<string> FilesWithNewerTranslations;
			try
			{
				IChangedPortableObjectProvider ChangedPOProvider = (IChangedPortableObjectProvider)ChangeAwareProject.Task.LocProvider;
				Task<HashSet<string>> QueryTask = ChangedPOProvider.GetPortableObjectFilesWithNewerTranslationsAsync(
					ChangeAwareProject.ProjectInfo.ProjectName, ChangeAwareProject.ProjectInfo.ImportInfo, ChangeAwareProject.DownloadedUpToUtc);
				QueryTask.Wait();
				FilesWithNewerTranslations = QueryTask.Result;
			}
			catch (Exception Ex)
			{
				Logger.LogWarning(
					"Import only changed PO: could not narrow '{Project}' ({Message}). Downloading and importing all of it.",
					ChangeAwareProject.ProjectInfo.ProjectName, Ex.Message);
				continue;
			}

			// A null answer means the provider could not tell, so nothing may be skipped for this project
			if (bKeepEveryImport || FilesWithNewerTranslations == null || FilesWithNewerTranslations.Count > 0)
			{
				continue;
			}

			// No translation is newer than the ones we already hold, so there is nothing for an import to apply.
			// Only a project with its own per-step config files can have the import dropped: a monolithic project has no
			// Import config of its own to drop. It also needs its own export, which the run asking for one does not guarantee.
			IReadOnlyList<ProjectStepInfo> LocalizationSteps = ChangeAwareProject.ProjectInfo.LocalizationSteps;
			if (!LocalizationSteps.Any(LocalizationStep => LocalizationStep.Name == "Import") || !LocalizationSteps.Any(LocalizationStep => LocalizationStep.Name == "Export"))
			{
				continue;
			}

			string UnimportedDownloadReason = FindUnimportedDownload(GetLocInfoPath(ChangeAwareProject.Task, ChangeAwareProject.ProjectInfo));
			if (UnimportedDownloadReason != null)
			{
				Logger.LogInformation("Keeping import for '{Project}': {Reason}.", ChangeAwareProject.ProjectInfo.ProjectName, UnimportedDownloadReason);
				continue;
			}

			ChangeAwareProject.ProjectInfo.SkippedLocalizationStepNames.Add("Import");
			++SkippedImportCount;
			Logger.LogInformation("Skipping import for '{Project}': no translation is newer than the ones we hold.", ChangeAwareProject.ProjectInfo.ProjectName);
		}

		Logger.LogInformation("Import only changed PO summary: {Projects} project(s), {SkippedImports} import(s) skipped.",
			ChangeAwareProjects.Count, SkippedImportCount);
	}

	/// <summary>
	/// Why a project may hold downloaded translations its archives never received, or null if it cannot. A download
	/// records its last change only when it brought new content, and an import records its last success only when it
	/// took in everything, so a last success behind the last change leaves content waiting to be imported. So does an
	/// import that failed since its last success, as it may have left the archives partly updated.
	/// </summary>
	private static string FindUnimportedDownload(string LocInfoPath)
	{
		string ImportRevision = LocInfoFile.ReadStepRevision(LocInfoPath, LocInfoFile.StepNames.Import, LocInfoFile.RevisionNames.LastSucceeded);
		if (ImportRevision == null)
		{
			return "no import has recorded a success yet";
		}

		// An import that changed the archives after its last success failed part way, and may have left them partial
		string ImportChangedRevision = LocInfoFile.ReadStepRevision(LocInfoPath, LocInfoFile.StepNames.Import, LocInfoFile.RevisionNames.LastChanged);
		if (ImportChangedRevision != null && (!long.TryParse(ImportRevision, out long ImportSucceededChange) || !long.TryParse(ImportChangedRevision, out long ImportChangedChange) || ImportChangedChange > ImportSucceededChange))
		{
			return $"the last import, at {ImportChangedRevision}, failed after the last one to succeed at {ImportRevision}";
		}

		string DownloadRevision = LocInfoFile.ReadStepRevision(LocInfoPath, LocInfoFile.StepNames.Download, LocInfoFile.RevisionNames.LastChanged);
		if (DownloadRevision == null)
		{
			return null;
		}

		if (!long.TryParse(ImportRevision, out long ImportChange) || !long.TryParse(DownloadRevision, out long DownloadChange))
		{
			return $"its last import at {ImportRevision} and last downloaded change at {DownloadRevision} cannot be compared";
		}

		return ImportChange < DownloadChange
			? $"the translations downloaded at {DownloadRevision} have not been imported, as the last import to succeed was at {ImportRevision}"
			: null;
	}

	/// <summary>Path of the localization info file next to the project's manifest.</summary>
	private static string GetLocInfoPath(LocalizationTask LocalizationTask, ProjectInfo ProjectInfo)
	{
		return LocInfoFile.GetLocInfoPath(LocalizationTask.RootWorkingDirectory, ProjectInfo.ImportInfo ?? ProjectInfo.ExportInfo);
	}

	/// <summary>
	/// The revisions a transfer lets us record, as the record list names them: a transfer with no failure is the step's
	/// last success, and one that changed anything is its last change. Empty when it was neither.
	/// </summary>
	private static string GetRevisionsToRecord(LocalizationTransferResult Result)
	{
		var RevisionNames = new List<string>();
		if (!Result.bAnyFailed)
		{
			RevisionNames.Add(LocInfoFile.RevisionNames.LastSucceeded);
		}
		if (Result.bAnyChanged)
		{
			RevisionNames.Add(LocInfoFile.RevisionNames.LastChanged);
		}
		return String.Join(",", RevisionNames);
	}

	/// <summary>
	/// Records what the given step came to at this run's revision for each project it ran for, for the steps run here
	/// rather than by a localization commandlet. The localization info files are only ever written by commandlets,
	/// and the one used here needs neither the project nor its plugins, so it starts in seconds.
	/// </summary>
	/// <returns>False if the records could not all be written.</returns>
	private bool RecordStepRevisions(List<LocalizationTask> LocalizationTasks, string StepName, IReadOnlyDictionary<ProjectInfo, LocalizationTransferResult> Results)
	{
		// As the commandlets do, a dry run records nothing
		if (bIsRunningDryRun || Results.Count == 0)
		{
			return true;
		}

		bool bHasRevision = !String.IsNullOrEmpty(WorkspaceRevision);

		var RecordLines = new List<string>();
		foreach (LocalizationTask LocalizationTask in LocalizationTasks)
		{
			foreach (ProjectInfo ProjectInfo in LocalizationTask.ProjectInfos)
			{
				if (!Results.TryGetValue(ProjectInfo, out LocalizationTransferResult Result) || (ProjectInfo.ImportInfo ?? ProjectInfo.ExportInfo) == null)
				{
					continue;
				}

				string LocInfoPath = GetLocInfoPath(LocalizationTask, ProjectInfo);
				if (bHasRevision)
				{
					string RevisionsToRecord = GetRevisionsToRecord(Result);
					if (RevisionsToRecord.Length > 0)
					{
						RecordLines.Add(StepName + "\t" + RevisionsToRecord + "\t" + LocInfoPath);
					}
				}

				// New content leaves the import to run again rather than trusting revisions to order the two: without a
				// revision there is nothing to date it by, and a retry at the same revision would record this download and
				// an earlier import at one revision. An import that then succeeds records itself again.
				// A missing file records no import to clear, so a run without revision or files launches nothing.
				if (StepName == LocInfoFile.StepNames.Download && Result.bAnyChanged && File.Exists(LocInfoPath))
				{
					RecordLines.Add(LocInfoFile.StepNames.Import + "\tClear\t" + LocInfoPath);
				}
			}
		}

		if (RecordLines.Count == 0)
		{
			return true;
		}

		// Beside the consolidated config lists, and kept for the same reason: to see afterwards what a run did
		string SaveDirectory = CombinePaths(UEProjectRoot, UEProjectDirectory, "Saved", "Localization");
		Directory.CreateDirectory(SaveDirectory);
		string RecordListPath = Path.Combine(SaveDirectory, $"StepRecords_{StepName}_{Guid.NewGuid()}.txt");
		File.WriteAllLines(RecordListPath, RecordLines);

		var ProjectArgs = new IGatherTextCommandletLauncherStrategy.Args { UEProjectName = UEProjectName, AbsoluteUEProjectDirectoryPath = CombinePaths(UEProjectRoot, UEProjectDirectory) };
		// No project and no plugin but revision control's: it only edits the files it is given
		string CommandLine = $"-run=RecordLocalizationStepRevision -NoEnginePlugins{(LoreEnabled ? "" : " -EnablePlugins=PerforceSourceControl")} -RecordList=\"{RecordListPath}\" {GetSourceControlArguments()} -Unattended -NoShaderCompile";
		if (bHasRevision)
		{
			CommandLine += $" -Revision={WorkspaceRevision}";
		}
		if (IsBuildMachine)
		{
			CommandLine += " -BuildMachine";
		}

		Logger.LogInformation("Recording the {Step} step at revision {Revision} for {Count} project(s).", StepName, bHasRevision ? WorkspaceRevision : "<none>", RecordLines.Count);
		IProcessResult RunResult = Run(GetEditorExePath(ProjectArgs.GetAbsoluteUEProjectPath()), CommandLine, null, ERunOptions.Default | ERunOptions.NoLoggingOfRunCommand);
		if (RunResult.ExitCode != 0)
		{
			Logger.LogError("Failed to record the {Step} step in every localization info file (exit code {ExitCode}). See '{RecordList}' for the files.", StepName, RunResult.ExitCode, RecordListPath);
			return false;
		}
		return true;
	}

	private Dictionary<ProjectInfo, LocalizationTransferResult> DownloadFilesFromLocalizationProvider(List<LocalizationTask> LocalizationTasks)
	{
		var DownloadResults = new Dictionary<ProjectInfo, LocalizationTransferResult>();
		foreach (var LocalizationTask in LocalizationTasks)
		{
			if (LocalizationTask.LocProvider != null)
			{
				foreach (var ProjectInfo in LocalizationTask.ProjectInfos)
				{
					Task<LocalizationTransferResult> DownloadTask = LocalizationTask.LocProvider.DownloadProjectWithResultAsync(ProjectInfo.ProjectName, ProjectInfo.ImportInfo);
					DownloadTask.Wait();
					DownloadResults[ProjectInfo] = DownloadTask.Result;
				}
			}
		}
		return DownloadResults;
	}

	private void UploadFilesToLocalizationProvider(List<LocalizationTask> LocalizationTasks)
	{
		var UploadResults = new Dictionary<ProjectInfo, LocalizationTransferResult>();
		foreach (var LocalizationTask in LocalizationTasks)
		{
			if (LocalizationTask.LocProvider != null)
			{
				// Upload all text to our localization provider
				for (int ProjectIndex = 0; ProjectIndex < LocalizationTask.ProjectInfos.Count; ++ProjectIndex)
				{
					var ProjectInfo = LocalizationTask.ProjectInfos[ProjectIndex];
					var RunResult = LocalizationTask.GatherProcessResults[ProjectIndex];

					if (RunResult != null && RunResult.ExitCode == 0)
					{
						// Recalculate the split platform paths before doing the upload, as the export may have changed them
						ProjectInfo.ExportInfo.CalculateSplitPlatformNames(LocalizationTask.RootLocalizationTargetDirectory);
						Task<LocalizationTransferResult> UploadTask = LocalizationTask.LocProvider.UploadProjectWithResultAsync(ProjectInfo.ProjectName, ProjectInfo.ExportInfo);
						UploadTask.Wait();
						UploadResults[ProjectInfo] = UploadTask.Result;
					}
					else
					{
						Logger.LogWarning("Skipping upload to the localization provider for '{Arg0}' due to an earlier commandlet failure.", ProjectInfo.ProjectName);
					}
				}
			}
		}

		RecordStepRevisions(LocalizationTasks, LocInfoFile.StepNames.Upload, UploadResults);
	}

	/// <summary>Deletes every _dryrun file under the batches' Content/Localization directories.</summary>
	/// <returns>False if any could not be deleted.</returns>
	private bool DeleteDryRunFiles(IReadOnlyList<LocalizationBatch> LocalizationBatches)
	{
		int NumDeleted = 0;
		int NumFailed = 0;
		foreach (LocalizationBatch LocalizationBatch in LocalizationBatches)
		{
			string LocalizationDirectory = CombinePaths(UEProjectRoot, LocalizationBatch.LocalizationTargetDirectory, "Content", "Localization");
			NumDeleted += LocalizationDryRun.DeleteDryRunFiles(LocalizationDirectory, out int NumFailedInDirectory);
			NumFailed += NumFailedInDirectory;
		}
		Logger.LogInformation("Dry run: deleted {NumDeleted} _dryrun file(s), could not delete {NumFailed}.", NumDeleted, NumFailed);
		return NumFailed == 0;
	}

	private string GetEditorExePath(string AbsoluteUEProjectPath)
	{
		// An empty project path means that we're gathering for the Engine
		FileReference ProjectFile = String.IsNullOrEmpty(AbsoluteUEProjectPath) ? null : new FileReference(AbsoluteUEProjectPath);
		string EditorExe = String.IsNullOrEmpty(Options.EditorExe)
			? ProjectUtils.GetEditorForProject(ProjectFile).FullName
			: new FileReference(HostPlatform.Current.GetUnrealExePath(Options.EditorExe)).FullName;
		Logger.LogInformation("Using editor executable: {EditorExe}", EditorExe);
		return EditorExe;
	}

	private ERunOptions GetCommandletRunOptions()
	{
		var CommandletRunOptions = ERunOptions.Default | ERunOptions.NoLoggingOfRunCommand; // Disable logging of the run command as it will print the exit code which GUBP can pick up as an error (we do that ourselves later)
		if (bEnableParallelGather)
		{
			CommandletRunOptions |= ERunOptions.NoWaitForExit;
		}
		return CommandletRunOptions;
	}

	private void StartGatherCommands(List<LocalizationTask> LocalizationTasks)
	{
		IGatherTextCommandletLauncherStrategy.Args Args = new();
		Args.UEProjectName = UEProjectName;
		Args.AbsoluteUEProjectDirectoryPath = CombinePaths(UEProjectRoot, UEProjectDirectory);
		Args.AbsoluteEditorExePath = GetEditorExePath(Args.GetAbsoluteUEProjectPath());

		// Set the common basic editor arguments
		Args.EditorArgs = BuildEditorArguments();

		// Set the common process run options
		Args.CommandletRunOptions = GetCommandletRunOptions();

		Args.LocalizationStepNames = LocalizationStepNames;

		Args.Logger = Logger;

		IGatherTextCommandletLauncherStrategy Launcher;
		if (bConsolidateConfigFiles)
		{
			Launcher = new ConsolidatedGatherTextCommandletLauncherStrategy(Args);
		}
		else
		{
			Launcher = new BatchedGatherTextCommandletLauncherStrategy(Args);
		}
		Launcher.LaunchCommandlet(LocalizationTasks);
	}

	private void WaitForCommandletResults(List<LocalizationTask> LocalizationTasks)
	{
		foreach (var LocalizationTask in LocalizationTasks)
		{
			for (int ProjectIndex = 0; ProjectIndex < LocalizationTask.ProjectInfos.Count; ++ProjectIndex)
			{
				var ProjectInfo = LocalizationTask.ProjectInfos[ProjectIndex];
				var RunResult = LocalizationTask.GatherProcessResults[ProjectIndex];

				if (RunResult != null)
				{
					RunResult.WaitForExit();
					RunResult.OnProcessExited();
					RunResult.DisposeProcess();

					if (RunResult.ExitCode == 0)
					{
						Logger.LogInformation("The localization commandlet for '{Arg0}' exited with code 0.", ProjectInfo.ProjectName);
					}
					else
					{
						Logger.LogWarning("The localization commandlet for '{Arg0}' exited with code {Arg1} which likely indicates a crash.", ProjectInfo.ProjectName, RunResult.ExitCode);
					}
				}
			}
		}
	}

	private void FinalizeSourceControlState(List<LocalizationBatch> LocalizationBatches, Dictionary<string, Byte[]> InitalPOFileHashes)
	{
		if ((!P4Enabled && !LoreEnabled) || bIsRunningDryRun)
		{
			return;
		}

		{
			var POFilesToAdd = new List<string>();
			var POFilesToEdit = new List<string>();
			var POFilesToRevert = new List<string>();

			var CurrentPOFileHashes = GetPOFileHashes(LocalizationBatches, UEProjectRoot);

			HashSet<FileReference> POFilesInDepot;
			if (LoreEnabled)
			{
				// Only unchanged files are acted on (reverted) in Lore mode, so only those need the tracked check
				POFilesInDepot = CurrentPOFileHashes
					.Where(x => InitalPOFileHashes.TryGetValue(x.Key, out byte[] InitialHash) && InitialHash.SequenceEqual(x.Value) && SourceControl.FileExists(GetCurrentDepotPath(x.Key)))
					.Select(x => new FileReference(x.Key))
					.ToHashSet();
			}
			else
			{
				using (IPerforceConnection Perforce = PerforceConnection.CreateAsync(P4Settings, Logger).Result)
				{
					POFilesInDepot = Perforce.GetFilesInDepotAsync(CurrentPOFileHashes.Keys.Select(x => new FileReference(x)).ToList()).Result;
				}
			}

			foreach (var CurrentPOFileHashPair in CurrentPOFileHashes)
			{
				if (POFilesInDepot.Contains(new FileReference(CurrentPOFileHashPair.Key)))
				{
					byte[] InitialPOFileHash;
					if (InitalPOFileHashes.TryGetValue(CurrentPOFileHashPair.Key, out InitialPOFileHash) && InitialPOFileHash.SequenceEqual(CurrentPOFileHashPair.Value))
					{
						POFilesToRevert.Add(CurrentPOFileHashPair.Key);
					}
					else
					{
						POFilesToEdit.Add(CurrentPOFileHashPair.Key);
					}
				}
				else
				{
					POFilesToAdd.Add(CurrentPOFileHashPair.Key);
				}
			}

			if (LoreEnabled)
			{
				// Lore has no pending change; the run's changes are collected at submit
				SourceControl.RevertFiles(POFilesToRevert);
			}
			else
			{
				if (POFilesToAdd.Count > 0)
				{
					P4.Add(PendingChangeList, POFilesToAdd);
				}

				if (POFilesToEdit.Count > 0)
				{
					P4.Edit(PendingChangeList, POFilesToEdit);
				}

				if (POFilesToRevert.Count > 0)
				{
					P4.Revert(PendingChangeList, POFilesToRevert);
				}
			}
		}

		// Revert any other unchanged files
		if (!LoreEnabled)
		{
			P4.RevertUnchanged(PendingChangeList);
		}
	}

	private void AutoGeneratePluginLocalizationFiles(HashSet<string> PluginNames)
	{
		Stopwatch stopWatch = Stopwatch.StartNew();
		string PluginsRootDirectory = Path.Combine(UEProjectRoot, UEProjectDirectory);
		DirectoryReference PluginsRootDirectoryReference = new DirectoryReference(PluginsRootDirectory);

		foreach (string PluginName in PluginNames)
		{
			PluginInfo Info = Plugins.GetPlugin(PluginName);
			if (Info is null)
			{
				continue;
			}

			foreach (LocalizationTargetDescriptor Target in Info.Descriptor.LocalizationTargets)
			{
				if (Target.ConfigGenerationPolicy == LocalizationConfigGenerationPolicy.Auto)
				{
					string PluginConfigLocalizationPath = CombinePaths(Info.Directory.FullName, "Config", "Localization");
					if (!Directory.Exists(PluginConfigLocalizationPath))
					{
						Logger.LogInformation($"Plugin '{Info.Name}' does not have a Config Localization folder. Creating '{PluginConfigLocalizationPath}'.");
						Directory.CreateDirectory(PluginConfigLocalizationPath);
						AutoGeneratedDirectories.Add(PluginConfigLocalizationPath);
					}
					LocalizationConfigFileGenerator Generator = LocalizationConfigFileGenerator.GetGeneratorForFileFormat(LocalizationConfigFileFormat.Latest);
					LocalizationConfigFileGeneratorParams GeneratorParams = new();
					GeneratorParams.LoadingPolicy = Target.LoadingPolicy;
					GeneratorParams.LocalizationTargetName = Target.Name;
					GeneratorParams.LocalizationTargetRootDirectory = Info.Directory.MakeRelativeTo(PluginsRootDirectoryReference);
					List<LocalizationConfigFile> PluginLocalizationConfigFiles;
					// If we parsed template localization config files to use, we generate with templates 
					if (TemplateLocalizationConfigFiles.Count > 0)
					{
						PluginLocalizationConfigFiles = Generator.GenerateConfigFilesFromTemplate(GeneratorParams, TemplateLocalizationConfigFiles);
					}
					else
					{
						PluginLocalizationConfigFiles = Generator.GenerateDefaultSettingsConfigFiles(GeneratorParams);
					}
					// We only count as an error when generation of template localization config files fail 
					if ((TemplateLocalizationConfigFiles.Count > 0) && (PluginLocalizationConfigFiles.Count != TemplateLocalizationConfigFiles.Count))
					{
						Logger.LogError($"1 or more localization config files failed to be auto generated for localization target '{GeneratorParams.LocalizationTargetName}'");
						continue;
// We don't early out because we want all generated localization config files to still be cleaned up and not let loose on disk 
					}
					foreach (LocalizationConfigFile PluginLocalizationConfigFile in PluginLocalizationConfigFiles)
					{
						string SaveFilePath = Path.Combine(PluginConfigLocalizationPath, PluginLocalizationConfigFile.Name);
						if (File.Exists(SaveFilePath))
						{
							Logger.LogInformation($"Plugin localization target %{Target.Name} in {Info.Name} plugin already contains localization config file {SaveFilePath}. The file will not be auto-generated.");
							continue;
						}
						Logger.LogInformation($"Auto generating localization config file '{SaveFilePath}' for localization target '{Target.Name}' in plugin {Info.Name}.");
						AutoGeneratedFiles.Add(SaveFilePath);
						PluginLocalizationConfigFile.Write(new FileReference(SaveFilePath));
					}
				}
			}
		}
		stopWatch.Stop();
		Logger.LogInformation($"Generating localization config files for {PluginNames.Count} plugins took {stopWatch.ElapsedMilliseconds}ms.");
	}

	private void CleanUpAutoGeneratedFiles()
	{
		if (AutoGeneratedFiles.Count > 0)
		{
			Logger.LogInformation("Cleaning up auto-generated files.");
			foreach (string AutoGeneratedFile in AutoGeneratedFiles)
			{
				if (File.Exists(AutoGeneratedFile))
				{
					Logger.LogInformation($"Deleting auto-generated file '{AutoGeneratedFile}'");
					File.Delete(AutoGeneratedFile);
				}
			}
			Logger.LogInformation("Finished cleaning up all auto-generated files.");
		}

		if (AutoGeneratedDirectories.Count > 0)
		{
			Logger.LogInformation("Cleaning up auto-generated directories.");
			foreach (string AutoGeneratedDirectory in AutoGeneratedDirectories)
			{
				if (Directory.Exists(AutoGeneratedDirectory))
				{
					Logger.LogInformation($"Deleting auto-generated directory '{AutoGeneratedDirectory}'.");
					Directory.Delete(AutoGeneratedDirectory);
				}
			}
			Logger.LogInformation("Finished cleaning up auto-generated directories.");
		}
	}

	private ProjectInfo GenerateProjectInfo(string RootWorkingDirectory, string ProjectName, IReadOnlyList<string> LocalizationStepNames)
	{
		var LocalizationSteps = new List<ProjectStepInfo>();
		ProjectImportExportInfo ImportInfo = null;
		ProjectImportExportInfo ExportInfo = null;

		// Projects generated by the localization dashboard will use multiple config files that must be run in a specific order
		// Older projects (such as the Engine) would use a single config file containing all the steps
		// Work out which kind of project we're dealing with...
		var MonolithicConfigFile = CombinePaths(RootWorkingDirectory, String.Format(@"Config/Localization/{0}.ini", ProjectName));
		if (File.Exists(MonolithicConfigFile))
		{
			LocalizationSteps.Add(new ProjectStepInfo("Monolithic", MonolithicConfigFile));

			ImportInfo = GenerateProjectImportExportInfo(RootWorkingDirectory, MonolithicConfigFile);
			ExportInfo = ImportInfo;
		}
		else
		{
			var FileSuffixes = new[] { 
				new { Suffix = "Gather", Required = LocalizationStepNames.Contains("Gather") }, 
				new { Suffix = "Import", Required = LocalizationStepNames.Contains("Import") || LocalizationStepNames.Contains("Download") },	// Downloading needs the parsed ImportInfo
				new { Suffix = "Export", Required = LocalizationStepNames.Contains("Gather") || LocalizationStepNames.Contains("Upload")},		// Uploading needs the parsed ExportInfo
				new { Suffix = "Compile", Required = LocalizationStepNames.Contains("Compile") }, 
				new { Suffix = "GenerateReports", Required = false } 
			};

			foreach (var FileSuffix in FileSuffixes)
			{
				var ModularConfigFile = CombinePaths(RootWorkingDirectory, String.Format(@"Config/Localization/{0}_{1}.ini", ProjectName, FileSuffix.Suffix));

				if (File.Exists(ModularConfigFile))
				{
					LocalizationSteps.Add(new ProjectStepInfo(FileSuffix.Suffix, ModularConfigFile));

					if (FileSuffix.Suffix == "Import")
					{
						ImportInfo = GenerateProjectImportExportInfo(RootWorkingDirectory, ModularConfigFile);
					}
					else if (FileSuffix.Suffix == "Export")
					{
						ExportInfo = GenerateProjectImportExportInfo(RootWorkingDirectory, ModularConfigFile);
					}
				}
				else if (FileSuffix.Required)
				{
					throw new AutomationException("Failed to find a required config file! '{0}'", ModularConfigFile);
				}
			}
		}

		return new ProjectInfo(ProjectName, LocalizationSteps, ImportInfo, ExportInfo);
	}

	private ProjectImportExportInfo GenerateProjectImportExportInfo(string RootWorkingDirectory, string LocalizationConfigFile)
	{
		ConfigFile File = new ConfigFile(new FileReference(LocalizationConfigFile), ConfigLineAction.Add);
		var LocalizationConfig = new ConfigHierarchy(new ConfigFile[] { File });

		string DestinationPath;
		if (!LocalizationConfig.GetString("CommonSettings", "DestinationPath", out DestinationPath))
		{
			throw new AutomationException("Failed to find a required config key! Section: 'CommonSettings', Key: 'DestinationPath', File: '{0}'", LocalizationConfigFile);
		}

		string ManifestName;
		if (!LocalizationConfig.GetString("CommonSettings", "ManifestName", out ManifestName))
		{
			throw new AutomationException("Failed to find a required config key! Section: 'CommonSettings', Key: 'ManifestName', File: '{0}'", LocalizationConfigFile);
		}

		string ArchiveName;
		if (!LocalizationConfig.GetString("CommonSettings", "ArchiveName", out ArchiveName))
		{
			throw new AutomationException("Failed to find a required config key! Section: 'CommonSettings', Key: 'ArchiveName', File: '{0}'", LocalizationConfigFile);
		}

		string PortableObjectName;
		if (!LocalizationConfig.GetString("CommonSettings", "PortableObjectName", out PortableObjectName))
		{
			throw new AutomationException("Failed to find a required config key! Section: 'CommonSettings', Key: 'PortableObjectName', File: '{0}'", LocalizationConfigFile);
		}

		string NativeCulture;
		if (!LocalizationConfig.GetString("CommonSettings", "NativeCulture", out NativeCulture))
		{
			throw new AutomationException("Failed to find a required config key! Section: 'CommonSettings', Key: 'NativeCulture', File: '{0}'", LocalizationConfigFile);
		}

		List<string> CulturesToGenerate;
		if (!LocalizationConfig.GetArray("CommonSettings", "CulturesToGenerate", out CulturesToGenerate))
		{
			throw new AutomationException("Failed to find a required config key! Section: 'CommonSettings', Key: 'CulturesToGenerate', File: '{0}'", LocalizationConfigFile);
		}

		bool bUseCultureDirectory;
		if (!LocalizationConfig.GetBool("CommonSettings", "bUseCultureDirectory", out bUseCultureDirectory))
		{
			// bUseCultureDirectory is optional, default is true
			bUseCultureDirectory = true;
		}

		var ProjectImportExportInfo = new ProjectImportExportInfo(DestinationPath, ManifestName, ArchiveName, PortableObjectName, NativeCulture, CulturesToGenerate, bUseCultureDirectory);
		ProjectImportExportInfo.CalculateSplitPlatformNames(RootWorkingDirectory);
		return ProjectImportExportInfo;
	}

	private Dictionary<string, byte[]> GetPOFileHashes(IReadOnlyList<LocalizationBatch> LocalizationBatches, string UEProjectRoot)
	{
		var AllFiles = new Dictionary<string, byte[]>();

		foreach (var LocalizationBatch in LocalizationBatches)
		{
			var LocalizationPath = CombinePaths(UEProjectRoot, LocalizationBatch.LocalizationTargetDirectory, "Content", "Localization");
			if (!Directory.Exists(LocalizationPath))
			{
				continue;
			}

			// A dry run keeps the _dryrun files it wrote, which revision control must never pick up as new PO files
			IEnumerable<string> POFileNames = Directory.GetFiles(LocalizationPath, "*.po", SearchOption.AllDirectories)
				.Where(POFileName => !LocalizationDryRun.IsDryRunFile(POFileName));
			foreach (var POFileName in POFileNames)
			{
				using (StreamReader POFileReader = File.OpenText(POFileName))
				{
					// Don't include the PO header (everything up to the first empty line) in the hash as it contains transient information (like timestamps) that we don't care about
					bool bHasParsedHeader = false;
					var POFileHash = MD5.Create();

					string POFileLine;
					while ((POFileLine = POFileReader.ReadLine()) != null)
					{
						if (!bHasParsedHeader)
						{
							bHasParsedHeader = POFileLine.Length == 0;
							continue;
						}

						var POFileLineBytes = Encoding.UTF8.GetBytes(POFileLine);
						POFileHash.TransformBlock(POFileLineBytes, 0, POFileLineBytes.Length, null, 0);
					}

					POFileHash.TransformFinalBlock(new byte[0], 0, 0);

					AllFiles.Add(POFileName, POFileHash.Hash);
				}
			}
		}

		return AllFiles;
	}

}
