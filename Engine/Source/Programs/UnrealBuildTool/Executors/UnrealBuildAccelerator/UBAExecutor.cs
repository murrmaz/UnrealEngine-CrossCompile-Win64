// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Concurrent;
using System.Management;
using System.Runtime.InteropServices;
using System.Runtime.Versioning;
using System.Text.RegularExpressions;
using EpicGames.Core;
using EpicGames.Horde.Utilities;
using EpicGames.UBA;
using Microsoft.Extensions.Logging;
using UnrealBuildBase;
using UnrealBuildTool.Actions.ResultStore;
using UnrealBuildTool.Storage.Impl;
using ILogger = Microsoft.Extensions.Logging.ILogger;

namespace UnrealBuildTool
{
	internal partial class UBAExecutor : ActionExecutor
	{
		public UnrealBuildAcceleratorConfig UBAConfig { get; init; }

		public string Crypto { get; private set; } = String.Empty;

		readonly IEnumerable<TargetDescriptor> _targetDescriptors;
		readonly Task _initTask;
		readonly CancellationTokenSource _cancellationSource;
		readonly bool _compactOutput;
		readonly ILogger _logger;

		IConfig? _config;
		IServer? _server;
		IStorageServer? _storageServer;
		ISessionServer? _session;
#pragma warning disable CA2213 // Disposable fields should be disposed - _trace can be a global trace sometimes, so not safe to dispose.
		ITrace? _trace;
#pragma warning restore CA2213
		string? _sessionHyperlink;

		readonly Lock _sessionLock = new();

		readonly Dictionary<UnrealBuildAcceleratorCacheConfig, ICacheClient> _cacheClients = [];
		readonly List<IUBAAgentCoordinator> _agentCoordinators = [];
		readonly List<Task> _agentCoordinatorInitTasks = [];
		DirectoryReference? _rootDirRef;
		HashSet<LinkedAction> _noWriteActionsReadWithoutDetours = [];

		DateTime _ubaStartTimeUtc = DateTime.UtcNow;
		TimeSpan _ubaDurationWaitingForRemote = TimeSpan.Zero;

		// Tracking for successful coordinator connections
		int _successfulCoordinatorConnections = 0;
		// Tracking for failed coordinator connections
		int _failedCoordinatorConnections = 0;

		int _cacheableActionsLeft = 0;

		// Tracking for remote connection mode
		string _remoteConnectionMode = "Local";

		/// <summary>
		/// Telemetry event for this executor
		/// </summary>
		private TelemetryExecutorEvent? _telemetryEvent;

		/// <inheritdoc/>
		protected override async ValueTask DisposeAsyncCore()
		{
			// Without cancelling, a Horde connection waiting for a browser login holds up initialization until the login times out
			await _cancellationSource.CancelAsync();
			await _initTask;

			// ExecuteActionsAsync closes the coordinators, but it returns early when there is nothing to build and may not run at all
			await Task.WhenAll(_agentCoordinatorInitTasks).ConfigureAwait(ConfigureAwaitOptions.SuppressThrowing);
			foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
			{
				await coordinator.CloseAsync();
			}

			using (UbtTracer.StartActiveSpan("DisconnectCache"))
			{
				DisposeCacheClients();
			}

			_session?.Dispose();

			using (UbtTracer.StartActiveSpan("SaveCasTable"))
			{
				_storageServer?.Dispose();
			}

			_config?.Dispose();
			_server?.Dispose();

			_cancellationSource.Dispose();

			await base.DisposeAsyncCore();
		}

		void DisposeCacheClients()
		{
			lock (_usedBuckets)
			{
				try
				{
					Task.WaitAll([.. _usedBucketsSendMetadataTasks]);
				}
				catch (AggregateException ex)
				{
					_logger.LogWarning(ex.Flatten(), "Failed to send one or more cache bucket metadata updates.");
				}
				finally
				{
					_usedBucketsSendMetadataTasks.Clear();

					if (_cacheClients.Count > 0)
					{
						foreach ((_, ICacheClient client) in _cacheClients)
						{
							client.Dispose();
						}
						_cacheClients.Clear();
					}
				}
			}
		}

		internal const string ExecutorName = "UBA";

		/// <summary>
		/// Action history version marker for compressed outputs
		/// </summary>
		internal const string CompressedVersionMarker = "Compressed";

		/// <summary>
		/// Action history version marker for no-write outputs
		/// </summary>
		internal const string NoWriteVersionMarker = "NoWrite";

		public override string Name => !UBAConfig.DisableRemote && _agentCoordinators.Count > 0 ? "Unreal Build Accelerator" : "Unreal Build Accelerator local";

		public int NumParallelProcesses { get; }

		public static bool IsAvailable() => EpicGames.UBA.Utils.IsAvailable();

		public delegate void SessionCreatedDelegate(ISessionServer session);

		// Event invoked when ISessionServer is created. Can be used to for example register virtual files etc
		public event SessionCreatedDelegate? OnSessionCreated;

		// Exit codes that should make a remotely executed action retry locally. Value is a description used in the log
		readonly Dictionary<int, string> _remoteRetryExitCodes = [];

		/// <summary>
		/// Register an exit code that should make a remotely executed action retry locally
		/// </summary>
		/// <param name="exitCode">Exit code returned by the remote process</param>
		/// <param name="description">Description written to the log when the retry happens</param>
		public void AddRemoteRetryExitCode(int exitCode, string description)
		{
			_remoteRetryExitCodes[exitCode] = description;
		}

		public static OSPlatform GetHostPlatform()
		{
			if (OperatingSystem.IsLinux())
			{
				return OSPlatform.Linux;
			}
			if (OperatingSystem.IsWindows())
			{
				return OSPlatform.Windows;
			}
			return OSPlatform.OSX;
		}

		public static string GetPlatformName(OSPlatform platform)
		{
			if (platform == OSPlatform.Windows)
			{
				return "Win64";
			}
			if (platform == OSPlatform.Linux)
			{
				return "Linux";
			}
			if (platform == OSPlatform.OSX)
			{
				return "Mac";
			}
			throw new PlatformNotSupportedException();
		}

		public static DirectoryReference GetUbaBinariesDir(OSPlatform platform) => GetUbaBinariesDir(platform, RuntimeInformation.ProcessArchitecture);

		public static DirectoryReference GetUbaBinariesDir(OSPlatform platform, Architecture architecture)
		{
			if (platform == OSPlatform.Windows)
			{
				#pragma warning disable CA1308 // Normalize strings to uppercase
				return DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Win64", "UnrealBuildAccelerator", architecture.ToString().ToLowerInvariant());
				#pragma warning restore CA1308 // Normalize strings to uppercase
			}
			else if (platform == OSPlatform.Linux)
			{
				string platformDir = architecture == Architecture.Arm64 ? "LinuxArm64" : "Linux";
				return DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", platformDir, "UnrealBuildAccelerator");
			}
			else if (platform == OSPlatform.OSX)
			{
				return DirectoryReference.Combine(Unreal.EngineDirectory, "Binaries", "Mac", "UnrealBuildAccelerator");
			}
			throw new PlatformNotSupportedException();
		}

		internal static UnrealBuildAcceleratorConfig GetAppliedConfig(IEnumerable<TargetDescriptor> targetDescriptors)
		{
			UnrealBuildAcceleratorConfig config = new();
			XmlConfig.ApplyTo(config);

			foreach (TargetDescriptor targetDescriptor in targetDescriptors)
			{
				ConfigCache.ReadSettings(targetDescriptor.ProjectFile?.Directory, BuildHostPlatform.Current.Platform, config);
				targetDescriptor.AdditionalArguments.ApplyTo(config);
			}

			return config;
		}

		public UBAExecutor(UnrealBuildAcceleratorConfig config, int maxLocalActions, bool allCores, bool compactOutput, ILogger logger, IEnumerable<TargetDescriptor> targetDescriptors)
			: base(logger)
		{
			UBAConfig = config;
			_logger = logger;

			// Figure out how many processors to use
			NumParallelProcesses = GetDefaultNumParallelProcesses(config, maxLocalActions, allCores, logger);

			_compactOutput = compactOutput;

			_targetDescriptors = targetDescriptors;
			_cancellationSource = new();
			_initTask = new(() => { Init(targetDescriptors, logger); }, TaskCreationOptions.LongRunning);
			_initTask.Start();
		}

		private void Init(IEnumerable<TargetDescriptor> targetDescriptors, ILogger logger)
		{
			XmlConfig.ApplyTo(this);
			new CommandLineArguments(Environment.GetCommandLineArgs()).ApplyTo(this, logger);

			foreach (TargetDescriptor targetDescriptor in targetDescriptors)
			{
				targetDescriptor.AdditionalArguments.ApplyTo(this);
			}

			_trace = ITrace.GlobalTrace;

			List<UnrealBuildAcceleratorCacheConfig> cacheConfigs = [];

			if (!UBAConfig.ForceNoCache)
			{
				// These are non-coordinator cache servers. Coordinators can also provide cache servers
				const string ProviderPrefix = "Uba.CacheProvider";

				IEnumerable<string> providers = Unreal.IsBuildMachine()
				? [.. UBAConfig.BuildMachineCacheProviders, .. UBAConfig.IniBuildMachineCacheProviders]
				: [.. UBAConfig.CacheProviders, .. UBAConfig.IniCacheProviders];

				if (!providers.Any())
				{
					providers = [ProviderPrefix];
				}
				foreach (string provider in providers.Distinct().Where(x => x.StartsWith(ProviderPrefix, StringComparison.Ordinal)))
				{
					foreach (TargetDescriptor targetDescriptor in targetDescriptors)
					{
						UnrealBuildAcceleratorCacheConfig cacheConfig = new();
						if (provider == ProviderPrefix)
						{
							XmlConfig.ApplyTo(cacheConfig);
							new CommandLineArguments(Environment.GetCommandLineArgs()).ApplyTo(this, logger);
						}
						ConfigHierarchy engineIni = ConfigCache.ReadHierarchy(ConfigHierarchyType.Engine, targetDescriptor.ProjectFile?.Directory, BuildHostPlatform.Current.Platform);
						cacheConfig.LoadConfigProvider(engineIni, provider);
						targetDescriptor.AdditionalArguments.ApplyTo(cacheConfig);
						cacheConfigs.Add(cacheConfig);
					}
				}
				cacheConfigs = [.. cacheConfigs.DistinctBy(x => x.CacheServer).Where(x => !String.IsNullOrEmpty(x.CacheServer))];
			}

			if (UBAConfig.UseCrypto)
			{
				Crypto = CreateCrypto();
			}

			_agentCoordinators.AddRange(UBAAgentCoordinatorHorde.Init(logger, targetDescriptors, UBAConfig, ref _remoteConnectionMode));

			if (!String.IsNullOrEmpty(UBAConfig.RootDir))
			{
				_rootDirRef = DirectoryReference.FromString(UBAConfig.RootDir);
			}
			else
			{
				_rootDirRef = DirectoryReference.FromString(Environment.GetEnvironmentVariable("UBA_ROOT") ?? Environment.GetEnvironmentVariable("BOX_ROOT"));
			}

			if (_rootDirRef == null)
			{
				foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
				{
					_rootDirRef = _rootDirRef == null ? coordinator.GetUBARootDir() : _rootDirRef;
				}
			}

			if (_rootDirRef == null)
			{
				if (OperatingSystem.IsWindows())
				{
					_rootDirRef = DirectoryReference.Combine(DirectoryReference.GetSpecialFolder(Environment.SpecialFolder.CommonApplicationData)!, "Epic", "UnrealBuildAccelerator");
				}
				else
				{
					_rootDirRef = DirectoryReference.Combine(DirectoryReference.GetSpecialFolder(Environment.SpecialFolder.UserProfile)!, ".epic", "UnrealBuildAccelerator");
				}
			}

			if (!UBAConfig.DisableRemote)
			{
				uint statusUpdateCounter = 10;
				foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
				{
					uint statusUpdateIndex = statusUpdateCounter;
					_agentCoordinatorInitTasks.Add(coordinator.InitAsync(this, (sr, sc, st, t, sl) => UpdateStatus(statusUpdateIndex + sr, sc, st, t, sl), _cancellationSource.Token));
					statusUpdateCounter += 10;
				}

				if (!UBAConfig.ForceNoCache)
				{
					foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
					{
						UnrealBuildAcceleratorCacheConfig? cacheConfig = coordinator.RequestCacheServer(_cancellationSource.Token);
						if (cacheConfig != null)
						{
							cacheConfigs.Add(cacheConfig);
						}
					}
				}
			}

			DirectoryReference.CreateDirectory(_rootDirRef);

			string? ubaTraceFile = ITrace.GlobalTrace?.Path;
			if (ubaTraceFile is null)
			{
				throw new Exception("UBA executor is not expected to be invoked from a recursive UBT call.");
			}

			DirectoryReference ubaBinariesDir = GetUbaBinariesDir(GetHostPlatform());

			FileReference configFile = FileReference.Combine(ubaBinariesDir, "UbaHost.toml");
			_config = EpicGames.UBA.IConfig.LoadConfig(configFile.FullName);
			if (!String.IsNullOrEmpty(UBAConfig.CompressionLevel))
			{
				_config.AddValue("Storage", "CompressionLevel", UBAConfig.CompressionLevel);
			}

			if (!String.IsNullOrEmpty(UBAConfig.SharedMemoryTempFile))
			{
				_config.AddValue("Storage", "SharedMemoryTempFile", UBAConfig.SharedMemoryTempFile);
			}

			if (!UBAConfig.CleanupOnDispose)
			{
				_config.AddValue("Storage", "SkipCleanupOnShutdown", "true"); // For faster shutdown
			}

			if (UBAConfig.WritePlaceholders)
			{
				_config.AddValue("Session", "WritePlaceholders", "true");
			}

			if (UBAConfig.StoreObjFilesCompressed)
			{
				_config.AddValue("Session", "ReadIntermediateFilesCompressed", "true");
			}

			if (!String.IsNullOrEmpty(UBAConfig.SharedMemoryTempFile))
			{
				_config.AddValue("Storage", "SharedMemoryTempFile", UBAConfig.SharedMemoryTempFile);
			}

			if (!UBAConfig.AllowDetour)
			{
				_config.AddValue("Session", "AllowMemoryMaps", "false");
			}

			// Pre-build targets for the host reuse this executor
			foreach (UnrealTargetPlatform targetPlatform in _targetDescriptors.Select(x => x.Platform).Append(BuildHostPlatform.Current.Platform).Distinct())
			{
				if (UEBuildPlatform.TryGetBuildPlatform(targetPlatform, out UEBuildPlatform? buildPlatform))
				{
					foreach (EpicGames.UBA.CrossArchitecturePath toolchain in buildPlatform.GetCrossArchitectureToolchainPaths())
					{
						EpicGames.UBA.Utils.RegisterCrossArchitecturePath(toolchain.Path, toolchain.CrossPath, toolchain.Platform, toolchain.Architecture);
					}
				}
			}

			if (OperatingSystem.IsMacOS())
			{
				_config.AddValue("Scheduler", "DeferRemoteCapableProcesses", "true");
			}

			if (UBAConfig.MaxRacingPercent > 0)
			{
				_config.AddValue("Scheduler", "MaxRacingPercent", UBAConfig.MaxRacingPercent.ToString());
			}

			if (UBAConfig.DisableWaitOnMem)
			{
				_config.AddValue("Scheduler", "MemWatchdog", "false");
			}

			EpicGames.UBA.ILogger ubaLogger = EpicGames.UBA.ILogger.GlobalLogger!;
			_server = IServer.CreateServer(UBAConfig.MaxLocalWorkerThreads, UBAConfig.SendSize, ubaLogger, UBAConfig.UseQuic);
			_storageServer = IStorageServer.CreateStorageServer(_server, ubaLogger, new StorageServerCreateInfo(_rootDirRef.FullName, ((ulong)UBAConfig.StoreCapacityGb) * 1024 * 1024 * 1024, !UBAConfig.StoreRaw, UBAConfig.Zone));
			using ISessionServerCreateInfo serverCreateInfo = ISessionServerCreateInfo.CreateSessionServerCreateInfo(_storageServer, _server, ubaLogger, new SessionServerCreateInfo(_rootDirRef.FullName, ubaTraceFile.Replace('\\', '/'), UBAConfig.DisableCustomAlloc, false, UBAConfig.ResetCas, writeToDisk: true, UBAConfig.DetailedTrace, !UBAConfig.DisableWaitOnMem, UBAConfig.AllowKillOnMem, storeObjFilesCompressed: false));
			_session = ISessionServer.CreateSessionServer(serverCreateInfo);
			_trace = _session.GetTrace();

			string? jobId = HordeEnvVars.JobId;
			if (jobId != null)
			{
				string hordeUrl = HordeEnvVars.HordeUrl?.ToString() ?? "";
				string stepId = HordeEnvVars.StepId ?? "unknown";
				string streamId = HordeEnvVars.StreamId ?? "unknown-stream";
				_sessionHyperlink = $"{hordeUrl}job/{jobId}?step={stepId} ({streamId})";

				_session.AddInfo(_sessionHyperlink);
			}

			Task? preloadTask = null;

			if (!UBAConfig.DisableRemote)
			{
				preloadTask = Task.Run(() =>
				{
					using TraceTaskScope s = new(_trace, "LoadCasTable", "");
					_storageServer.PreloadCasTable();
				});
			}

			if (cacheConfigs.Count > 0)
			{
				_trace.UpdateStatus(1, 1, "Cache", LogEntryType.Info, null);
				_trace.UpdateStatus(1, 6, "Connecting...", LogEntryType.Info);

				using TraceTaskScope s = new(_trace, "CacheConnect", "");
				foreach (UnrealBuildAcceleratorCacheConfig cacheConfig in cacheConfigs)
				{
					ICacheClient cacheClient = ICacheClient.CreateCacheClient(_session, UBAConfig.ReportCacheMissReason, cacheConfig.Crypto, _sessionHyperlink ?? Environment.MachineName);
					string[] nameAndPort = cacheConfig.CacheServer.Split(':');
					int port = 1347;
					if (nameAndPort.Length > 1)
					{
						port = Int32.Parse(nameAndPort[1]);
					}

					System.Diagnostics.Stopwatch stopwatch = System.Diagnostics.Stopwatch.StartNew();
					bool cacheSuccess = cacheClient.Connect(nameAndPort[0], port, cacheConfig.DesiredConnectionCount);
					long totalMs = stopwatch.ElapsedMilliseconds;
					string successText = cacheSuccess ? "Connected to" : "Failed to connect to";
					logger.LogInformation("UbaCache - {SuccessText} {Name}:{Port}, CanWrite: {CanWrite}, RequireVFS: {Vfs}, Encrypted: {Encrypted} ({Seconds}.{Milliseconds}s)",
						successText, nameAndPort[0], port, cacheConfig.CanWrite, cacheConfig.RequireVfs, !String.IsNullOrEmpty(cacheConfig.Crypto), totalMs / 1000, totalMs % 1000);
					if (cacheSuccess)
					{
						_cacheClients.Add(cacheConfig, cacheClient);
					}
					else
					{
						cacheClient.Dispose();
					}
				}
				_trace.UpdateStatus(1, 6, _cacheClients.Count != 0 ? "Ready" : "Failed to connect", LogEntryType.Info);
			}

			preloadTask?.Wait();

			if (!UBAConfig.DisableRemote)
			{
				using IConfig agentConfig = IConfig.LoadConfig(FileReference.Combine(ubaBinariesDir, "UbaAgent.toml").FullName);
				if (!UBAConfig.UseAgentStore)
				{
					agentConfig.AddValue("Session", "UseStorage", "false");
					agentConfig.AddValue("Storage", "WriteToDisk", "false");
				}
				_server.SetClientsConfig(agentConfig);

				_server.StartServer(UBAConfig.Host, UBAConfig.Port, Crypto);
			}
			else
			{
				_session.DisableRemoteExecution();
			}
		}

		internal static int GetDefaultNumParallelProcesses(UnrealBuildAcceleratorConfig config, int maxLocalActions, bool allCores, ILogger logger)
		{
			double memoryPerActionBytesComputed = Math.Max(config.MemoryPerActionBytes, MemoryPerActionBytesOverride);
			if (memoryPerActionBytesComputed > config.MemoryPerActionBytes)
			{
				logger.LogInformation("Overriding MemoryPerAction with target-defined value of {Memory} bytes", memoryPerActionBytesComputed / 1024 / 1024 / 1024);
			}

			return Utils.GetMaxActionsToExecuteInParallel(maxLocalActions, allCores ? 1.0f : config.ProcessorCountMultiplier, allCores, Convert.ToInt64(memoryPerActionBytesComputed));
		}

		public void UpdateStatus(uint statusRow, uint statusColumn, string statusText, LogEntryType statusType, string? statusLink)
		{
			_trace?.UpdateStatus(statusRow, statusColumn, statusText, statusType, statusLink);
		}

		private void PrintConfiguration(IEnumerable<LinkedAction> inputActions, ILogger logger)
		{
			long totalPhysicalBytes = SystemUtils.GetTotalSystemMemoryBytes();
			long totalCommittedMemory = SystemUtils.GetMaxCommittedMemoryBytes();
			long currentCommittedMemory = SystemUtils.GetCurrentCommittedMemoryBytes();

			logger.LogInformation("  CPU {Physical} physical cores, {Logical} logical cores", SystemUtils.GetPhysicalProcessorCount(), SystemUtils.GetLogicalProcessorCount());
			logger.LogInformation("  Memory {PhysicalTotal} physical, {CommittedCurrent}/{CommittedTotal} committed", StringUtils.FormatBytesString(totalPhysicalBytes), StringUtils.FormatBytesString(currentCommittedMemory), StringUtils.FormatBytesString(totalCommittedMemory));
			logger.LogInformation("  UBA Storage capacity {StoreCapacity}", StringUtils.FormatBytesString((ulong)UBAConfig.StoreCapacityGb * 1024 * 1024 * 1024));
			if (UBAConfig.StoreObjFilesCompressed)
			{
				logger.LogInformation("  UBA Object Compression Allowed");
			}
			logger.LogDebug("  UBA RootDir {RootDir}", _rootDirRef);

			CaptureLogger recommendationLogger = new();
			object recommendationLoggerLock = new();
			if (_cacheableActionsLeft > 0 && !inputActions.Any(x => x.RootPaths.UseVfs))
			{
				foreach (KeyValuePair<UnrealBuildAcceleratorCacheConfig, ICacheClient> pair in _cacheClients.Where(x => x.Key.RequireVfs))
				{
					recommendationLogger.LogInformation("    Cache '{Server}' requires VFS but no actions found with VFS enabled. Please ensure TargetRules.bUseVFS is enabled.", pair.Key.CacheServer);
				}
			}

			List<(string Key, string Value)> sdkMetadata = [];
			foreach (UnrealTargetPlatform platform in inputActions.Where(x => x.Target != null).Select(x => x.Target!.Platform).Distinct())
			{
				string? preferredVersion = UEBuildPlatform.GetSDK(platform)?.GetMainVersion();
				if (!String.IsNullOrEmpty(preferredVersion))
				{
					sdkMetadata.Add(($"{platform}SDK", preferredVersion));
				}

				if (platform == UnrealTargetPlatform.Win64)
				{
					string? vsSdkVersion = GetVsSdkVersion(inputActions.Where(x => x.Target?.Platform == UnrealTargetPlatform.Win64).Select(GetInnermostAction).OfType<VCCompileAction>().Select(x => x.ToolChainVersion));
					if (vsSdkVersion != null)
					{
						sdkMetadata.Add(("VsSdk", vsSdkVersion));
					}
				}
			}

			string branchName = ReadOnlyBuildVersion.Current.BranchName != null ? $"_{ReadOnlyBuildVersion.Current.BranchName}" : String.Empty;

			// Run in parallel since these run calls to external cache server
			Parallel.ForEach(_cacheClients, (clientsPair) =>
			{
				UnrealBuildAcceleratorCacheConfig cacheConfig = clientsPair.Key;
				ICacheClient cacheClient = clientsPair.Value;

				Parallel.ForEach(sdkMetadata, (metaPair) =>
				{
					(string sdk, string sdkValue) = metaPair;
					string sdkKey = $"{sdk}{branchName}";

					if (cacheConfig.CanWrite)
					{
						cacheClient.AddMetadata(sdkKey, sdkValue);
					}
					else
					{
						string? cachedVersion = cacheClient.GetMetadata(sdkKey);
						if (cachedVersion != null && !cachedVersion.Equals(sdkValue, StringComparison.OrdinalIgnoreCase))
						{
							lock (recommendationLoggerLock)
							{
								recommendationLogger.LogInformation("    Cache '{Server}' expects {SdkKey} {Expected} but this machine is using {Actual}.", cacheConfig.CacheServer, sdkKey, cachedVersion, sdkValue);
							}
						}
					}
				});
			});

			if (recommendationLogger.Events.Count > 0)
			{
				logger.LogInformation("  Recommendations:");
				recommendationLogger.RenderTo(logger);
			}
		}

		/// <summary>
		/// Gets the highest MSVC toolchain version of the Win64 compile actions
		/// </summary>
		/// <param name="toolChainVersions">The MSVC toolchain version of each Win64 compile action</param>
		/// <returns>The highest version that parses, or null when none parses</returns>
		internal static string? GetVsSdkVersion(IEnumerable<string> toolChainVersions)
		{
			VersionNumber? highestVersion = null;
			foreach (string toolChainVersion in toolChainVersions)
			{
				if (VersionNumber.TryParse(toolChainVersion, out VersionNumber? version) && (highestVersion == null || version > highestVersion))
				{
					highestVersion = version;
				}
			}
			return highestVersion?.ToString();
		}

		/// <summary>
		/// Gets the action that a chain of linked actions wraps
		/// </summary>
		/// <param name="action">The action to unwrap</param>
		/// <returns>The first action in the chain that is not a LinkedAction, or the action itself when it is not one</returns>
		internal static IExternalAction GetInnermostAction(IExternalAction action)
		{
			while (action is LinkedAction linkedAction)
			{
				action = linkedAction.Inner;
			}
			return action;
		}

		private Task WriteActionOutputFileAsync(IEnumerable<LinkedAction> inputActions, ILogger logger)
		{
			if (String.IsNullOrEmpty(UBAConfig.ActionsOutputFile))
			{
				return Task.CompletedTask;
			}
			WriteActionsYamlFile(UBAConfig.ActionsOutputFile, inputActions, action => GetCacheBucket(logger, action), logger);
			return Task.CompletedTask;
		}

		/// <summary>
		/// Writes actions to a yaml file UbaCli can execute, without executing them
		/// </summary>
		internal static Task WriteActionsYamlAsync(string outputFile, IEnumerable<LinkedAction> inputActions, UnrealBuildAcceleratorConfig config, ILogger logger)
		{
			WriteActionsYamlFile(outputFile, inputActions, action => GetCacheBucket(config, action, out _), logger);
			return Task.CompletedTask;
		}

		private static void WriteActionsYamlFile(string outputFile, IEnumerable<LinkedAction> inputActions, Func<LinkedAction, uint> getCacheBucket, ILogger logger)
		{
			using OpenTelemetry.Trace.TelemetrySpan _ = UbtTracer.StartActiveSpan("WriteActionsYaml");

			if (!outputFile.EndsWith(".yaml", StringComparison.OrdinalIgnoreCase))
			{
				logger.LogError("UBA actions output file needs to have extension .yaml for UbaCli to understand it");
			}

			// Memory groups scan every prerequisite of every compile action, so compute them up front in parallel
			LinkedAction[] actions = [.. inputActions];
			ulong[] memoryGroups = new ulong[actions.Length];
			Parallel.For(0, actions.Length, i => memoryGroups[i] = GetMemoryGroup(actions[i]));

			// The file is tens of MB for large targets; write it synchronously through a large buffer. Per-line async writes
			// cost more in continuations than the I/O itself.
			using System.IO.StreamWriter streamWriter = new(outputFile, false, new System.Text.UTF8Encoding(false), 1024 * 1024);
			using System.CodeDom.Compiler.IndentedTextWriter writer = new(streamWriter, "  ");

			// Longest local root first so a project inside the UE root maps to its own root
			static string VirtualizePaths(string text, IEnumerable<(string vfs, string local)> roots)
			{
				// Only replaces whole path components, so D:\Foo does not match D:\FooBar
				static string ReplacePathPrefix(string text, string from, string to)
				{
					int index = text.IndexOf(from, FileSystemReference.Comparison);
					if (index == -1)
					{
						return text;
					}

					System.Text.StringBuilder builder = new(text.Length + 64);
					int copyStart = 0;
					while (index != -1)
					{
						int end = index + from.Length;
						if (end == text.Length || text[end] is '\\' or '/' or '"' or '\'' or ';' or ',' or ' ' or '\t')
						{
							builder.Append(text, copyStart, index - copyStart).Append(to);
							copyStart = end;
						}
						index = text.IndexOf(from, end, FileSystemReference.Comparison);
					}
					builder.Append(text, copyStart, text.Length - copyStart);
					return builder.ToString();
				}

				foreach ((string vfs, string local) in roots.OrderByDescending(x => x.local.Length))
				{
					text = ReplacePathPrefix(text, local, vfs);
					if (OperatingSystem.IsWindows())
					{
						text = ReplacePathPrefix(text, local.Replace('\\', '/'), vfs.Replace('\\', '/'));
					}
				}
				return text;
			}

			// Every root is written once, its index in the table is its id. The actions list the ids of the roots they run with.
			// Actions of one compile environment share the same CppRootPaths instance
			List<(string vfs, string local)> vfsTable = [];
			Dictionary<CppRootPaths, (List<(string vfs, string local)> roots, string ids)> vfsActions = new(ReferenceEqualityComparer.Instance);
			foreach (CppRootPaths rootPaths in actions.Select(x => x.RootPaths).Distinct<CppRootPaths>(ReferenceEqualityComparer.Instance).Where(x => x.UseVfs))
			{
				List<(string vfs, string local)> roots = [.. rootPaths.Select(x => (x.vfs.FullName, CppRootPaths.LocalPrefix(x.local).ToString()))];
				if (roots.Count == 0)
				{
					continue;
				}
				List<int> ids = [];
				foreach ((string vfs, string local) root in roots)
				{
					int id = vfsTable.IndexOf(root);
					if (id == -1)
					{
						id = vfsTable.Count;
						vfsTable.Add(root);
					}
					ids.Add(id);
				}
				vfsActions.Add(rootPaths, (roots, String.Join(", ", ids)));
			}

			// The roots for the paths that do not belong to a vfs action. A virtual root that maps to different local
			// directories for different actions keeps its first mapping, paths under the other directories are left local
			List<(string vfs, string local)> vfsRoots = [.. vfsTable.DistinctBy(x => x.vfs, FileSystemReference.Comparer)];

			// Every path below is written virtual, the scheduler maps them back to local with this table
			if (vfsTable.Count != 0)
			{
				writer.WriteLine("vfs:");
				writer.Indent++;
				for (int id = 0; id < vfsTable.Count; id++)
				{
					writer.WriteLine($"- id: {id}");
					writer.WriteLine($"  virtual: {vfsTable[id].vfs}");
					writer.WriteLine($"  local: {vfsTable[id].local}");
					writer.WriteLineNoTabs(null);
				}
				writer.Indent--;
			}

			writer.Write("environment: ");
			writer.WriteLine(VirtualizePaths(Environment.GetEnvironmentVariable("PATH") ?? String.Empty, vfsRoots));
			writer.WriteLine("processes:");
			writer.Indent++;
			for (int index = 0; index < actions.Length; index++)
			{
				LinkedAction action = actions[index];
				action.SortIndex = index;
				bool actionUsesVfs = vfsActions.TryGetValue(action.RootPaths, out (List<(string vfs, string local)> roots, string ids) actionVfs);
				// A vfs action only knows its own roots
				List<(string vfs, string local)> actionRoots = actionUsesVfs ? actionVfs.roots : vfsRoots;
				writer.WriteLine($"- id: {action.SortIndex}");
				writer.Indent++;
				writer.WriteLine($"app: {VirtualizePaths(action.CommandPath.FullName, actionRoots)}");
				// Args of vfs actions are already virtual
				writer.WriteLine($"arg: {(actionUsesVfs ? action.CommandArguments : VirtualizePaths(action.CommandArguments, actionRoots))}");
				writer.WriteLine($"dir: {VirtualizePaths(action.WorkingDirectory.FullName, actionRoots)}");
				writer.WriteLine($"desc: {action.StatusDescription}");
				// TODO: Add cache roots
				if (action.Weight != 1.0f)
				{
					writer.WriteLine($"weight: {action.Weight}");
				}
				if (!action.CanExecuteInUBA)
				{
					writer.WriteLine("detour: false");
				}
				else if (!action.CanExecuteRemotely)
				{
					writer.WriteLine("remote: false");
				}
				uint bucket = getCacheBucket(action);
				if (bucket != 0)
				{
					writer.WriteLine($"cache: {bucket}");
				}
				ulong memoryGroup = memoryGroups[index];
				if (memoryGroup != 0)
				{
					writer.WriteLine($"memgroup: {memoryGroup}");
				}
				if (action.PrerequisiteActions.Count != 0)
				{
					writer.Write("dep: [");
					writer.Write(String.Join(", ", action.PrerequisiteActions.Select(x => x.SortIndex)));
					writer.WriteLine("]");
				}
				if (actionUsesVfs)
				{
					writer.WriteLine($"vfs: [{actionVfs.ids}]");
				}
				writer.Indent--;
				writer.WriteLineNoTabs(null);
			}
		}

		public static string CreateCrypto()
		{
			byte[] bytes = new byte[16];
			using System.Security.Cryptography.RandomNumberGenerator random = System.Security.Cryptography.RandomNumberGenerator.Create();
			random.GetBytes(bytes);
			return Convert.ToHexStringLower(bytes); // "1234567890abcdef1234567890abcdef";
		}

		public void AgentCoordinatorInitialized(bool successful)
		{
			if (successful)
			{
				Interlocked.Add(ref _successfulCoordinatorConnections, 1);
			}
			else
			{
				Interlocked.Add(ref _failedCoordinatorConnections, 1);
			}
		}

		/// <inheritdoc/>
		public override TelemetryExecutorEvent? GetTelemetryEvent() => _telemetryEvent;

		public override async Task<bool> ExecuteActionsAsync(IEnumerable<LinkedAction> inputActions, Microsoft.Extensions.Logging.ILogger logger)
		{
			// Disable cache server when using hot reload path (there would likely never be any cache hits anyway)
			// Note we can't do this earlier because HotReloadMode is not set until actions are created
			foreach (TargetDescriptor targetDescriptor in _targetDescriptors)
			{
				UBAConfig.ForceNoCache |= targetDescriptor.HotReloadMode != HotReloadMode.Disabled;
			}

			if (!inputActions.Any())
			{
				await _cancellationSource.CancelAsync();
			}

			await _initTask;

			_trace?.UpdateStatus(1, 6, "Hits 0 Misses 0", LogEntryType.Info);

			if (!inputActions.Any())
			{
				return true;
			}

			if (UBAConfig.ForceNoCache)
			{
				DisposeCacheClients();

				// TOOD: We want to do this but it cause okta re-logins which are annoying
				//if (_agentCoordinators.Count > 0 && inputActions.Count() < NumParallelProcesses)
				//{
				//	_cancellationSource.Cancel();
				//}
			}
			else
			{
				_cacheableActionsLeft = inputActions.Count(x => x.ArtifactMode.HasFlag(ArtifactMode.Enabled));
			}

			PrintConfiguration(inputActions, logger);

			await WriteActionOutputFileAsync(inputActions, logger);

			try
			{
				if (UBAConfig.LaunchVisualizer)
				{
					_ = Task.Run(LaunchVisualizer);
				}

				OnSessionCreated?.Invoke(_session!);

				bool success = await ExecuteActionsInternalAsync(logger, inputActions, _server!, _storageServer!, _session!, _cacheClients.Values);

				if (!UBAConfig.DisableRemote)
				{
					_server!.StopServer();
				}

				if (UBAConfig.PrintSummary)
				{
					_session!.PrintSummary();
				}

				return success;
			}
			finally
			{
				await _cancellationSource.CancelAsync();
				_agentCoordinators.ForEach(ac => ac.Stop());

				DisposeCacheClients();

				lock (_sessionLock)
				{
					_agentCoordinators.ForEach(ac => ac.Done());
				}

				foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
				{
					await coordinator.CloseAsync();
				}
			}
		}

		[SupportedOSPlatform("windows")]
		static void LaunchVisualizerWin()
		{
			FileReference visualizerPath = FileReference.Combine(GetUbaBinariesDir(OSPlatform.Windows), "UbaVisualizer.exe");
			// Non-x64 executables depend on a private side-by-side assembly: a subfolder named after the architecture holding <arch>.manifest and the DLLs it lists.
			// Their copy gets a folder of its own so the assembly is never shared with the copies the visualizer makes of itself.
			string architectureName = visualizerPath.Directory.GetDirectoryName();
			DirectoryReference assemblyDir = DirectoryReference.Combine(visualizerPath.Directory, architectureName);
			bool hasAssembly = DirectoryReference.Exists(assemblyDir);
			DirectoryReference tempDir = new(System.IO.Path.GetTempPath());
			if (hasAssembly)
			{
				tempDir = DirectoryReference.Combine(tempDir, visualizerPath.GetFileNameWithoutAnyExtensions());
			}
			FileReference tempPath = FileReference.Combine(tempDir, visualizerPath.GetFileName());
			if (!FileReference.Exists(visualizerPath))
			{
				return;
			}

			try
			{
				// Check if a listening visualizer is already running
				foreach (System.Diagnostics.Process process in System.Diagnostics.Process.GetProcessesByName(visualizerPath.GetFileNameWithoutAnyExtensions()))
				{
					using ManagementObjectSearcher searcher = new($"SELECT CommandLine FROM Win32_Process WHERE ProcessId = {process.Id}");
					using ManagementObjectCollection objects = searcher.Get();
					string args = objects.Cast<ManagementBaseObject>().SingleOrDefault()?["CommandLine"]?.ToString() ?? "";
					if (args.Contains("-listen", StringComparison.OrdinalIgnoreCase))
					{
						return;
					}
				}
				if (!FileReference.Exists(tempPath) || tempPath.ToFileInfo().LastWriteTime < visualizerPath.ToFileInfo().LastWriteTime)
				{
					DirectoryReference.CreateDirectory(tempDir);
					FileReference.Copy(visualizerPath, tempPath, true);
				}
				// Refreshed on every launch since the files are small, so a copy that failed part way is retried
				if (hasAssembly)
				{
					DirectoryReference tempAssemblyDir = DirectoryReference.Combine(tempDir, architectureName);
					DirectoryReference.CreateDirectory(tempAssemblyDir);
					foreach (FileReference assemblyFile in DirectoryReference.EnumerateFiles(assemblyDir))
					{
						FileReference tempAssemblyFile = FileReference.Combine(tempAssemblyDir, assemblyFile.GetFileName());
						try
						{
							FileReference.MakeWriteable(tempAssemblyFile);
							FileReference.Copy(assemblyFile, tempAssemblyFile, true);
						}
						catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException)
						{
							// A visualizer already running from the temp folder keeps its DLLs locked
						}
					}
				}
				if (FileReference.Exists(tempPath))
				{
					System.Diagnostics.ProcessStartInfo psi = new(BuildHostPlatform.Current.Shell.FullName, $" /C start \"\" \"{tempPath.FullName}\" -listen -nocopy")
					{
						WorkingDirectory = System.IO.Path.GetTempPath(),
						WindowStyle = System.Diagnostics.ProcessWindowStyle.Hidden,
						UseShellExecute = true,
					};
					System.Diagnostics.Process.Start(psi);
				}
			}
			catch (Exception)
			{
			}
		}

		[SupportedOSPlatform("macos")]
		static void LaunchVisualizerMac()
		{
			DirectoryReference visualizerPath = DirectoryReference.Combine(GetUbaBinariesDir(OSPlatform.OSX), "UbaVisualizer.app");
			if (!DirectoryReference.Exists(visualizerPath))
			{
				return;
			}

			System.Diagnostics.ProcessStartInfo psi = new()
			{
				FileName = "/usr/bin/open",
				UseShellExecute = false,
			};
			psi.ArgumentList.Add("-a");
			psi.ArgumentList.Add(visualizerPath.FullName);
			System.Diagnostics.Process.Start(psi);
		}

		static void LaunchVisualizer()
		{
			if (OperatingSystem.IsWindows())
			{
				LaunchVisualizerWin();
			}
			else if (OperatingSystem.IsMacOS())
			{
				LaunchVisualizerMac();
			}
		}

		(byte[]?, uint) BuildKnownInputs(LinkedAction action)
		{
			if (!UBAConfig.UseKnownInputs)
			{
				return (null, 0);
			}
			
			uint knownInputsCount = 0;
			int sizeOfChar = System.OperatingSystem.IsWindows() ? 2 : 1;

			int byteCount = 0;
			foreach (FileItem item in action.PrerequisiteItems)
			{
				byteCount += (item.FullName.Length + 1) * sizeOfChar;
				++knownInputsCount;
			}

			byte[] knownInputs = new byte[byteCount + sizeOfChar];

			int byteOffset = 0;
			foreach (FileItem item in action.PrerequisiteItems)
			{
				string str = item.FullName;
				int strBytes = str.Length * sizeOfChar;
				if (sizeOfChar == 1) // Unmanaged size uses ascii
				{
					System.Buffer.BlockCopy(System.Text.Encoding.ASCII.GetBytes(str.ToCharArray()), 0, knownInputs, byteOffset, strBytes);
				}
				else
				{
					System.Buffer.BlockCopy(str.ToCharArray(), 0, knownInputs, byteOffset, strBytes);
				}

				byteOffset += strBytes + sizeOfChar;
			}
			return (knownInputs, knownInputsCount);
		}

		class AgentCoordinatorScheduler : IUbaAgentCoordinatorScheduler
		{
			internal AgentCoordinatorScheduler(IScheduler scheduler, ISessionServer session, IServer server)
			{
				_scheduler = scheduler;
				_session = session;
				_server = server;
			}

			internal IScheduler? _scheduler;
			internal ISessionServer? _session;
			internal IServer? _server;
			private readonly Lock _lockObject = new();

			public void Reset()
			{
				lock (_lockObject)
				{
					_scheduler = null;
					_session = null;
					_server = null;
				}
			}

			public bool IsEmpty
			{
				get
				{
					lock (_lockObject)
					{
						return _scheduler == null || _scheduler.IsEmpty;
					}
				}
			}

			public void GetProcessWeightThatCanRunRemotelyNow(out double totalWeight, out double crossArchitecture, out double crossPlatform, out double crossArchAndPlatform)
			{
				totalWeight = 0;
				crossArchitecture = 0;
				crossPlatform = 0;
				crossArchAndPlatform = 0;
				lock (_lockObject)
				{
					_scheduler?.GetProcessWeightThatCanRunRemotelyNow(out totalWeight, out crossArchitecture, out crossPlatform, out crossArchAndPlatform);
				}
			}

			public bool AddClient(string ip, int port, string crypto = "")
			{
				lock (_lockObject)
				{
					if (_server != null)
					{
						return _server.AddClient(ip, port, crypto);
					}
				}
				return false;
			}
			
			public bool DisableRemoteExecutionOnAgent(string agentName)
			{
				lock (_lockObject)
				{
					if (_session != null)
					{
						return _session.DisableRemoteExecutionOnAgent(agentName);
					}
				}
				return false;
			}
		}

		class ProcessUserData
		{
			public required LinkedAction Action;
			public int RetryCount = 0;
			public Dictionary<FileItem, DateTime>? RestoreTimesUtc;
			public DateTime StartTimeUtc = DateTime.UtcNow;
		}

		/// <summary>
		/// Executes the provided actions
		/// </summary>
		/// <returns>True if all the tasks successfully executed, or false if any of them failed.</returns>
		private async Task<bool> ExecuteActionsInternalAsync(ILogger logger, IEnumerable<LinkedAction> inputActions, IServer server, IStorageServer storage, ISessionServer session, IEnumerable<ICacheClient> cache)
		{
			_ubaStartTimeUtc = DateTime.UtcNow;

			PrepareNoWriteOutputs(inputActions, session);

			using ActionLogger actionLogger = new(inputActions.Count(), "Compiling C++ source code...", (line, isError) => WriteToolOutput(line, isError), () => FlushToolOutput(), logger)
			{
				ShowCompilationTimes = UBAConfig.ShowCompilationTimes,
				ShowCPUUtilization = UBAConfig.ShowCPUUtilization,
				PrintActionTargetNames = UBAConfig.PrintActionTargetNames,
				LogActionCommandLines = UBAConfig.LogActionCommandLines,
				ShowPerActionCompilationTimes = UBAConfig.ShowPerActionCompilationTimes,
				CompactOutput = _compactOutput,
			};

			using IScheduler scheduler = IScheduler.CreateScheduler(session, cache, _config!, NumParallelProcesses, UBAConfig.ForceBuildAllRemote);

			// This must not outlive the cancellation token source being cancelled in order for it to correctly save results.
			await using IActionResultStore resultStore = new ContentAddressableActionResultStore(new FileSystemStorageProvider(), logger);

			int totalActions = 0;
			int cacheTotalActions = 0;
			int cacheHitActions = 0;
			int succeededActions = 0;
			int failedActions = 0;
			int localProcessedActions = 0;
			int remoteProcessedActions = 0;
			int localRetryActions = 0;
			int forcedRetryActions = 0;
			ulong peakProcessMemory = 0;
			ulong peakTotalMemory = 0;
			bool shouldCancel = false;
			string cancelReason = "user cancellation";

			ConcurrentBag<Task> resultStoreTasks = [];
			ConcurrentBag<Task> placeholderTasks = [];

			scheduler.SetProcessFinishedCallback((info) =>
			{
				int exitCode = info.ExitCode;

				if (_cancellationSource.IsCancellationRequested || exitCode == 99999) // Process was cancelled by executor
				{
					return ProcessFinishedResponse.None;
				}

				List<ProcessLogLine> logEntries = info.LogEntries;
				List<string> logLines = [.. logEntries.Select(x => x.Text)];

				ProcessUserData userData = (ProcessUserData)info.UserData;
				LinkedAction action = userData.Action;

				string additionalDescription = String.Empty;

				ProcessExecutionType executionType = info.ExecutionType;

				switch (executionType)
				{
					case ProcessExecutionType.Skip:
						{
							return ProcessFinishedResponse.None;
						}

					case ProcessExecutionType.Remote:
						{
							if (_ubaDurationWaitingForRemote == TimeSpan.Zero)
							{
								_ubaDurationWaitingForRemote = DateTime.UtcNow - _ubaStartTimeUtc;
							}

							string executingHost = info.ExecutingHost ?? "Unknown";

							ProcessFinishedResponse Rerun(string error)
							{
								logger.LogInformation("{Description} {StatusDescription} [RemoteExecutor: {ExecutingHost}]: Exited with error code {ExitCode} ({Error}). This action will retry locally", action.CommandDescription, action.StatusDescription, executingHost, exitCode, error);
								foreach (string line in logLines)
								{
									logger.LogInformation("{ErroredProcessLine}", line);
								}
								++localRetryActions;
								return ProcessFinishedResponse.RerunLocal;
							}

							if (exitCode != 0 && logLines.Count == 0)
							{
								logger.LogInformation("{Description} {StatusDescription} [RemoteExecutor: {ExecutingHost}]: Exited with error code {ExitCode} with no output. This action will retry locally", action.CommandDescription, action.StatusDescription, executingHost, exitCode);
								return ProcessFinishedResponse.RerunLocal;
							}
							else if ((uint)exitCode == 0xC0000005)
							{
								return Rerun("Access violation");
							}
							else if ((uint)exitCode == 0xC0000409)
							{
								return Rerun("Stack buffer overflow");
							}
							else if ((uint)exitCode == 0xC0000602)
							{
								return Rerun("Fail Fast Exception");
							}
							else if (exitCode != 0 && _remoteRetryExitCodes.TryGetValue(exitCode, out string? retryDescription))
							{
								return Rerun(retryDescription);
							}
							else if (exitCode != 0 && logLines.Any(x => x.Contains(" C1001: ", StringComparison.Ordinal)))
							{
								return Rerun("C1001");
							}
							else if (exitCode != 0 && logLines.Any(x => x.Contains("clang frontend command failed", StringComparison.Ordinal)))
							{
								return Rerun("Clang Exception");
							}
							else if (exitCode != 0 && logLines.Any(x => x.Contains("cannot overwrite the original file", StringComparison.Ordinal)))
							{
								// We have seen this once on the farm and have no idea how it can happen.
								return Rerun("Cannot overwrite original file");
							}
							else if (exitCode >= 9000 && exitCode < 10000)
							{
								return Rerun("UBA error");
							}
							else if (exitCode != 0 && UBAConfig.ForcedRetryRemote)
							{
								return Rerun("Force local retry");
							}
							additionalDescription = $"[RemoteExecutor: {executingHost}]";
							++remoteProcessedActions;
							break;
						}

					case ProcessExecutionType.Local:
						{
							if (UBAConfig.AllowRetry && (exitCode != 0 && UBAConfig.ForcedRetry || (exitCode >= 9000 && exitCode < 10000)))
							{
								// If files are compressed (pch, obj etc), then native will not work so must retry detoured
								// If vfs paths are used, then native will not work
								// Outputs of no-write actions only exist in memory
								bool mustRunDetoured = !UBAConfig.CanRetryNatively || UBAConfig.StoreObjFilesCompressed || action.RootPaths.UseVfs || action.PrerequisiteActions.Any(x => x.UBANoWriteOutputs);

								++userData.RetryCount;

								if (mustRunDetoured && userData.RetryCount <= 3)
								{
									logger.LogInformation("{Description} {StatusDescription}: Exited with error code {ExitCode}. This action will retry (More info in uba trace)", action.CommandDescription, action.StatusDescription, exitCode);
									++forcedRetryActions;
									return ProcessFinishedResponse.RerunLocal;
								}
								else
								{
									logger.LogInformation("{Description} {StatusDescription}: Exited with error code {ExitCode}. This action will retry without UBA", action.CommandDescription, action.StatusDescription, exitCode);
									++forcedRetryActions;
									return ProcessFinishedResponse.RerunNative;
								}
							}
							++localProcessedActions;
							break;
						}

					case ProcessExecutionType.Native:
						{
							// If not detoured we manually have to report created files
							if (exitCode == 0)
							{
								session!.RegisterNewFiles([.. action.ProducedItems.Where(x => FileReference.Exists(x.Location)).Select(x => x.FullName)]);
							}
							additionalDescription = "[NoUba]";
							break;
						}

					case ProcessExecutionType.Cache:
						{
							if (VerifyOutputs)
							{
								List<FileItem> missingOutput = [.. action.ProducedItems.Where(x => !FileReference.Exists(x.Location))];
								if (missingOutput.Count != 0)
								{
									logger.LogInformation("{Description} {StatusDescription}: Cache hit failed to write expected file(s) {MissingFiles}. This action will retry without cache", action.CommandDescription, action.StatusDescription, String.Join(", ", missingOutput.Select(x => x.Name)));
									++localRetryActions;
									return !ForceLocalNoDetour(action) && action.CanExecuteInUBA ? ProcessFinishedResponse.RerunLocal : ProcessFinishedResponse.RerunNative;
								}
							}

							++cacheHitActions;
							additionalDescription = "[Cache]";
							break;
						}
				}

				TimeSpan processorTime = TimeSpan.Zero;
				TimeSpan executionTime = TimeSpan.Zero;
				ulong peakMemory = 0;
				if (executionType != ProcessExecutionType.Cache)
				{
					processorTime = info.TotalProcessorTime;
					executionTime = info.TotalWallTime;
					peakMemory = info.PeakMemoryUsed;
				}

				peakProcessMemory = Math.Max(peakProcessMemory, peakMemory);

				// Keep text and originating stream together while action-specific processing filters output.
				List<ActionOutputLine> processedLogLines = [.. action.ProcessOutput(logEntries.Select(x => new ActionOutputLine(x.Text, x.Type == LogEntryType.Error)))];

				if (exitCode == 0)
				{
					if (action.ForceWarningsAsError && processedLogLines.Any(x => ClangWarningSeverityRegex().IsMatch(x.Text)))
					{
						exitCode = 1;
						processedLogLines = [.. processedLogLines.Select(x => x with { Text = ClangWarningSeverityRegex().Replace(x.Text, "${lead}error") })];
					}
					else if (!String.IsNullOrWhiteSpace(action.FailureOutputPattern) && processedLogLines.Any(x => Regex.IsMatch(x.Text, action.FailureOutputPattern)))
					{
						exitCode = 1;
					}
					else
					{
						if (executionType != ProcessExecutionType.Cache)
						{
							WriteToCache(logger, action, exitCode, info.ProcessHandle);
						}
						if (action.UBANoWriteOutputs)
						{
							placeholderTasks.Add(StartWritePlaceholders(logger, userData));
						}
						++succeededActions;
					}
				}

				if (exitCode != 0)
				{
					++failedActions;

					// Delete produced items on error if requested
					if (action.DeleteProducedItemsOnError)
					{
						foreach (FileItem output in action.ProducedItems.Distinct().Where(x => FileReference.Exists(x.Location)))
						{
							FileReference.Delete(output.Location);
						}
					}

					if (UBAConfig.StopCompilationAfterErrors || UBAConfig.StopCompilationAfterNumErrors <= 0)
					{
						cancelReason = "stop compilation after any errors";
						shouldCancel = true;
					}
					else if (failedActions >= UBAConfig.StopCompilationAfterNumErrors)
					{
						cancelReason = $"stop compilation after {UBAConfig.StopCompilationAfterNumErrors} errors";
						shouldCancel = true;
					}
				}

				ExecuteResults result = new(processedLogLines, exitCode, executionTime, processorTime, peakMemory, action, additionalDescription);
				actionLogger.AddActionToLog(result);
				Task storeResultTask = Task.Run(
					() => resultStore.StoreResultAsync(action, ActionResult.From(result), _cancellationSource.Token),
					_cancellationSource.Token);
				resultStoreTasks.Add(storeResultTask);

				return ProcessFinishedResponse.None;
			});

			// Load metrics from previous build for actions
			ConcurrentDictionary<LinkedAction, ActionMetrics> previousActionMetrics = new(ReferenceEqualityComparer.Instance);
			await Parallel.ForEachAsync(inputActions, new ParallelOptions { CancellationToken = _cancellationSource.Token }, async (action, cancellationToken) =>
			{
				try
				{
					ActionResult? previousResult = await resultStore.LoadResultAsync(action, cancellationToken);
					if (previousResult is not null)
					{
						previousActionMetrics[action] = previousResult.Metrics;
					}
				}
				catch (Exception ex) when (ex is not OperationCanceledException)
				{
				}
			});

			foreach (ICacheClient client in cache)
			{
				client.PopulatePathHashes();
			}

			scheduler.Start();

			ConsoleCancelEventHandler? cancelHandler = null;
			cancelHandler = (object? sender, ConsoleCancelEventArgs e) =>
			{
				Console.CancelKeyPress -= cancelHandler;
				cancelHandler = null;
				e.Cancel = true;
				shouldCancel = true;
			};
			Console.CancelKeyPress += cancelHandler;

			// Snapshot once, the property behind it sorts on every read
			EpicGames.UBA.CrossArchitecturePath[] crossArchitecturePaths = [.. EpicGames.UBA.Utils.CrossArchitecturePaths];
			Dictionary<DirectoryReference, byte> crossCapabilitiesByDirectory = [];

			int index = 0;
			foreach (LinkedAction action in inputActions)
			{
				action.SortIndex = index++;
				ProcessStartInfo startInfo = GetActionStartInfo(action);
				startInfo.RootsHandle = GetActionRootsHandle(action);

				int[] prereqActionsSortIndex = [.. action.PrerequisiteActions.Select(a => a.SortIndex)];
				bool enableDetour = !ForceLocalNoDetour(action) && action.CanExecuteInUBA;
				bool canRunRemotely = CanRunRemotely(action);
				byte crossCapabilities = GetCrossCapabilities(action, crossArchitecturePaths, crossCapabilitiesByDirectory);
				(byte[]? knownInputs, uint knownInputsCount) = BuildKnownInputs(action);

				uint bucket = GetCacheBucket(logger, action);
				ulong memoryGroup = GetMemoryGroup(action);
				ActionMetrics? previousMetrics = previousActionMetrics.TryGetValue(action, out ActionMetrics loadedMetrics) ? loadedMetrics : null;
				ulong predictedMemoryUsage = GetPredictedMemoryUsage(action, previousMetrics);

				ProcessUserData userData = new() { Action = action, RestoreTimesUtc = GetRestoreTimes(action) };
				scheduler.EnqueueProcess(startInfo, action.Weight, enableDetour, canRunRemotely, crossCapabilities, prereqActionsSortIndex, knownInputs, knownInputsCount, bucket, memoryGroup, predictedMemoryUsage, userData);

				++totalActions;
				cacheTotalActions += bucket != 0 ? 0 : 1;
			}

			if (!UBAConfig.ForceBuildAllRemote)
			{
				scheduler.SetAllowDisableRemoteExecution();
			}

			logger.LogDebug("All processes queued");

			try
			{
				AgentCoordinatorScheduler coordinatorScheduler = new(scheduler, session, server);
				foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
				{
					coordinator.Start(coordinatorScheduler, CanRunRemotely);
				}

				while (!scheduler.IsEmpty)
				{
					if (shouldCancel && !_cancellationSource.IsCancellationRequested)
					{
						await _cancellationSource.CancelAsync();

						scheduler.Cancel();
						foreach (ICacheClient client in cache)
						{
							client.Disconnect();
						}

						server?.StopServer(); // Make sure all remove processes are returned. We can't have any callbacks after this
						session?.CancelAll(); // Cancel all processes native side
						storage?.SaveCasTable();

						// We need the lock here since things are happening in parallel.
						lock (_sessionLock)
						{
							foreach (IUBAAgentCoordinator coordinator in _agentCoordinators)
							{
								_agentCoordinators.ForEach(ac => ac.CloseAsync().Wait(2000)); // Give coordinators some time to close (this makes coordinators like horde return resources faster)
							}
						}
					}
					await Task.Delay(100);
				}

				bool noFailedActions = failedActions == 0;
				bool success = noFailedActions && !shouldCancel;

				actionLogger.TraceSummary(noFailedActions);

				coordinatorScheduler.Reset();

				int cacheMissActions = cacheTotalActions - cacheHitActions;

				if (!_cancellationSource.IsCancellationRequested)
				{
					_telemetryEvent = new TelemetryExecutorUBAEvent(Name, _ubaStartTimeUtc, success, totalActions, succeededActions, failedActions, cacheHitActions, cacheMissActions,
						localProcessedActions, remoteProcessedActions,
						localRetryActions, forcedRetryActions,
						!UBAConfig.DisableRemote ? _agentCoordinators.Count : 0, !UBAConfig.DisableRemote ? _successfulCoordinatorConnections : 0, !UBAConfig.DisableRemote ? _failedCoordinatorConnections : 0,
						!UBAConfig.DisableRemote ? _ubaDurationWaitingForRemote : TimeSpan.Zero,
						!UBAConfig.DisableRemote || _agentCoordinators.Count == 0 ? "Local" : _remoteConnectionMode,
						DateTime.UtcNow,
						peakProcessMemory, peakTotalMemory);
				}
				else
				{
					logger.LogInformation("Cancelled execution after {Actions}/{TotalActions} actions ({Reason})", succeededActions + failedActions + cacheHitActions, totalActions, cancelReason);
				}

				await WaitForPlaceholdersAsync(logger, placeholderTasks);

				Task whenAllTask = Task.WhenAll(resultStoreTasks);
				try
				{
					await whenAllTask;
				}
				catch (Exception) when (whenAllTask.IsFaulted)
				{
					logger.LogWarning(whenAllTask.Exception, "Some action result store tasks did not succeed");
				}
				catch (OperationCanceledException)
				{
					// We've already logged the cancellation, we don't have to do anything more here, just don't throw the cancellation up the callstack.
				}

				return success;
			}
			finally
			{
				if (cancelHandler != null)
				{
					Console.CancelKeyPress -= cancelHandler;
					cancelHandler = null;
				}
			}
		}

		/// <summary>
		/// Determine if an action must be run locally and with no detouring
		/// </summary>
		/// <param name="action">The action to check</param>
		/// <returns>If this action must be local, non-detoured</returns>
		bool ForceLocalNoDetour(LinkedAction action)
		{
			if (!UBAConfig.AllowDetour)
			{
				return true;
			}

			if (!OperatingSystem.IsMacOS()) // Below code is slow, so early out
			{
				return false;
			}
			// Don't let Mac run shell commands through Uba as interposing dylibs into
			// the shell results in dyld errors about no matching architecture.
			// The shell is used to run various commands during a build like copy/ditto.
			// So for these actions we need to make sure UBA is not used.
			bool isShellAction = action.CommandPath == BuildHostPlatform.Current.Shell;
			return isShellAction;
		}

		/// <summary>
		/// Determine if an action is able to be run remotely
		/// </summary>
		/// <param name="action">The action to check</param>
		/// <returns>If this action can be run remotely</returns>
		bool CanRunRemotely(LinkedAction action) =>
			action.CanExecuteInUBA &&
			action.CanExecuteRemotely &&
			(UBAConfig.LinkRemote || action.ActionType != ActionType.Link) &&
			!ForceLocalNoDetour(action);

		ProcessStartInfo GetActionStartInfo(LinkedAction action)
		{
			string description = action.StatusDescription;
			if (!String.IsNullOrEmpty(action.CommandDescription))
			{
				description = $"{action.StatusDescription} ({action.CommandDescription})";
			}

			// Let pch compile at higher priority
			System.Diagnostics.ProcessPriorityClass priority = UBAConfig.ProcessPriority;
			if (priority == System.Diagnostics.ProcessPriorityClass.BelowNormal && action.StatusDescription.Contains("PCH.", StringComparison.Ordinal))
			{
					priority = System.Diagnostics.ProcessPriorityClass.Normal;
			}

			ProcessStartInfo startInfo = new()
			{
				Application = action.CommandPath.FullName,
				WorkingDirectory = action.WorkingDirectory.FullName,
				Arguments = action.CommandArguments,
				Priority = priority,
				UserData = action,
				Description = description,
				Configuration = action.IsClangCompiler ? EpicGames.UBA.ProcessStartInfo.CommonProcessConfigs.CompileClang : EpicGames.UBA.ProcessStartInfo.CommonProcessConfigs.CompileMsvc,
				StoreFilesCompressed = action.UBACompressOutputs,
				SkipWriteToDisk = action.UBANoWriteOutputs && !_noWriteActionsReadWithoutDetours.Contains(action),
				LogFile = UBAConfig.LogEnabled ? (action.Inner.ProducedItems.First().Location.GetFileName() + ".log") : null,
			};

			return startInfo;
		}

		void DecrementCacheableAction()
		{
			if (Interlocked.Decrement(ref _cacheableActionsLeft) == 0)
			{
				DisposeCacheClients();
			}
		}

		readonly HashSet<uint> _usedBuckets = [];
		readonly List<Task> _usedBucketsSendMetadataTasks = [];

		[GeneratedRegex(@"(?<lead>:[ \t]*(?:\x1b\[[0-9;]*m)*)warning(?=:)", RegexOptions.IgnoreCase)]
		private static partial Regex ClangWarningSeverityRegex();

		uint GetCacheBucket(ILogger logger, LinkedAction action)
		{
			if (!IsCacheable(UBAConfig, action))
			{
				return 0;
			}

			uint bucket = GetCacheBucket(UBAConfig, action, out string? cacheString);

			lock (_usedBuckets)
			{
				if (_usedBuckets.Add(bucket))
				{
					logger.LogDebug(
						"Cache bucket {CacheBucket} used. Action: {CommandDescription} {StatusDescription} ({GroupNames})",
						bucket,
						action.CommandDescription,
						action.StatusDescription,
						String.Join(" + ", action.GroupNames));

					if (cacheString != null)
					{
						foreach (KeyValuePair<UnrealBuildAcceleratorCacheConfig, ICacheClient> pair in _cacheClients.Where(x => x.Key.CanWrite))
						{
							_usedBucketsSendMetadataTasks.Add(Task.Run(() =>
							{
								pair.Value.AddBucketMetadata(bucket, cacheString);
							}));
						}
					}
				}
			}

			return bucket;
		}

		static bool IsCacheable(UnrealBuildAcceleratorConfig config, LinkedAction action)
		{
			return action.ArtifactMode.HasFlag(ArtifactMode.Enabled) && (config.CacheLinkActions || action.ActionType != ActionType.Link);
		}

		static uint GetCacheBucket(UnrealBuildAcceleratorConfig config, LinkedAction action, out string? cacheString)
		{
			if (!IsCacheable(config, action))
			{
				cacheString = null;
				return 0;
			}

			uint bucket;
			if (action.CacheBucket.Id != 0)
			{
				bucket = action.CacheBucket.Id;
				cacheString = action.CacheBucket.Key;
			}
			else if (action.Target == null)
			{
				bucket = 0;
				cacheString = null;
			}
			else
			{
				System.Text.StringBuilder cacheStringBuilder = new();
				cacheStringBuilder.Append(action.Target.Platform);
				cacheStringBuilder.Append(action.Target.Configuration);

				// Absolute path is set for actions that use pch.
				// And since pch contains absolute paths we unfortunately can't share cache data between machines that have different paths
				if (action.ArtifactMode.HasFlag(ArtifactMode.AbsolutePath))
				{
					cacheStringBuilder.Append(IoHash.Compute(String.Concat(action.RootPaths.Select(item => item.local.FullName))));
				}

				cacheString = cacheStringBuilder.ToString();
				// Use platform and config to choose the bucket since there will never be any cache hits between platforms or configs
				bucket = (uint)IoHash.Compute(cacheString).GetHashCode();
			}

			return bucket;
		}

		private const ulong LinkMemoryPerObject = 6UL * 1024 * 1024;
		private const ulong LinkImageMemoryFloor = 900UL * 1024 * 1024;
		private const ulong LinkArchiveMemoryFloor = 320UL * 1024 * 1024;
		private const ulong LinkAppleMemoryFloor = 150UL * 1024 * 1024;
		private static readonly string[] s_linkArchiveExtensions = [".lib", ".a"];

		private static ulong GetPredictedMemoryUsage(LinkedAction action, ActionMetrics? previousMetrics = null)
		{
			if (previousMetrics is { PeakMemoryBytes: > 0 })
			{
				return previousMetrics.Value.PeakMemoryBytes;
			}

			if (action.ActionType != ActionType.Link)
			{
				return 0;
			}

			ulong objectBytes = (ulong)action.PrerequisiteItems.Count(i => i.HasExtension(".obj") || i.HasExtension(".o")) * LinkMemoryPerObject;

			UnrealTargetPlatform platform = action.Target?.Platform ?? BuildHostPlatform.Current.Platform;
			ulong floor;
			if (platform.IsInGroup(UnrealPlatformGroup.Apple))
			{
				floor = LinkAppleMemoryFloor;
			}
			else
			{
				bool producesArchive = s_linkArchiveExtensions.Any(ext => action.StatusDescription.EndsWith(ext, StringComparison.OrdinalIgnoreCase));
				floor = producesArchive ? LinkArchiveMemoryFloor : LinkImageMemoryFloor;
			}

			return Math.Max(floor, objectBytes);
		}

		private static byte GetCrossCapabilities(LinkedAction action, IReadOnlyList<EpicGames.UBA.CrossArchitecturePath> crossArchitecturePaths, Dictionary<DirectoryReference, byte> crossCapabilitiesByDirectory)
		{
			// Ahead of the opt-out below, which is about swapping in another binary. Running the same one on a helper of its own architecture swaps nothing.
			if (IsX64OnWindowsArm64Host(action.CommandPath))
			{
				return EpicGames.UBA.Utils.MakeCrossCapability(OSPlatform.Windows, Architecture.X64);
			}

			if (!action.CanExecuteInUBACrossArchitecture)
			{
				return 0;
			}

			DirectoryReference commandDir = action.CommandPath.Directory;
			if (crossCapabilitiesByDirectory.TryGetValue(commandDir, out byte capabilities))
			{
				return capabilities;
			}

			capabilities = EpicGames.UBA.Utils.MakeCrossCapability(GetHostPlatform(), RuntimeInformation.ProcessArchitecture);
			// Mac helpers of either architecture run the host's universal binaries
			if (GetHostPlatform() == OSPlatform.OSX)
			{
				capabilities |= EpicGames.UBA.Utils.MakeCrossCapability(OSPlatform.OSX, Architecture.X64);
				capabilities |= EpicGames.UBA.Utils.MakeCrossCapability(OSPlatform.OSX, Architecture.Arm64);
			}
			foreach (EpicGames.UBA.CrossArchitecturePath candidate in crossArchitecturePaths)
			{
				// IsX64OnWindowsArm64Host already covers the x64 binaries these self-mappings are for, and the prefix match would also catch arm64 tools beneath them
				if (candidate.Path == candidate.CrossPath && candidate.Architecture != RuntimeInformation.ProcessArchitecture)
				{
					continue;
				}
				if (commandDir.IsUnderDirectory(candidate.Path))
				{
					capabilities |= EpicGames.UBA.Utils.MakeCrossCapability(candidate.Platform, candidate.Architecture);
				}
			}

			crossCapabilitiesByDirectory.Add(commandDir, capabilities);
			return capabilities;
		}

		static readonly ConcurrentDictionary<FileReference, bool> s_x64OnWindowsArm64Host = [];

		/// <summary>
		/// Whether the executable is an x64 binary on an arm64 Windows host. The host runs it under emulation, but an arm64
		/// helper may have none (Wine on arm64), so only x64 helpers can take it. The first time one is seen its directory
		/// is registered as its own x64 replacement, which is what dispatch to a helper of another kind resolves through.
		/// </summary>
		private static bool IsX64OnWindowsArm64Host(FileReference commandPath)
		{
			if (!OperatingSystem.IsWindows() || RuntimeInformation.ProcessArchitecture != Architecture.Arm64)
			{
				return false;
			}

			if (s_x64OnWindowsArm64Host.TryGetValue(commandPath, out bool isX64))
			{
				return isX64;
			}

			// Not cached, an earlier pass of a multi-pass build can produce the executable
			if (!FileReference.Exists(commandPath))
			{
				return false;
			}

			try
			{
				isX64 = MicrosoftPlatformSDK.IsX64Executable(commandPath);
			}
			catch (Exception ex) when (ex is IOException || ex is UnauthorizedAccessException || ex is ArgumentException)
			{
				// Still being written by another action, or not a valid image
				return false;
			}

			if (s_x64OnWindowsArm64Host.TryAdd(commandPath, isX64) && isX64)
			{
				EpicGames.UBA.Utils.RegisterCrossArchitecturePath(commandPath.Directory, commandPath.Directory, OSPlatform.Windows, Architecture.X64);
			}
			return isX64;
		}

		private static ulong GetMemoryGroup(LinkedAction action)
		{
			if (action.ActionType == ActionType.Link)
			{
				IoHash actionHash = ActionHasher.GetActionHash(action);
				return actionHash.LongPrefix;
			}
			else if (action.ActionType != ActionType.Compile)
			{
				return 0;
			}

			FileItem? pch = action.ProducedItems.FirstOrDefault(i => i.HasExtension(".pch"))
				?? action.Inner.PrerequisiteItems.FirstOrDefault(i => i.HasExtension(".pch"));

			if (pch != null)
			{
				return IoHash.Compute(pch.FullName).LongPrefix;
			}
			return 1;
		}

		ulong GetActionRootsHandle(LinkedAction action)
		{
			using MemoryStream outputsMemory = new(1024);
			using (BinaryWriter writer = new(outputsMemory, System.Text.Encoding.UTF8, true))
			{
				bool useVfs = action.RootPaths.UseVfs;
				foreach ((uint id, DirectoryReference vfs, DirectoryReference local) in action.RootPaths)
				{
					writer.Write((byte)id);
					if (useVfs)
					{
						writer.Write(vfs.FullName);
					}
					else
					{
						writer.Write("");
					}
					writer.Write(local.FullName);
				}
			}
			return _session!.RegisterRoots(outputsMemory.GetBuffer(), (uint)outputsMemory.Position);
		}

		public class DepsFile
		{
			public class DepsData
			{
				public string? Source { get; init; }
				public string? PCH { get; init; }
				public SortedSet<string>? Includes { get; init; }
			}
			public string? Version { get; init; }
			public DepsData? Data { get; init; }
		}

		bool WriteToCache(ILogger logger, LinkedAction action, int exitCode, nint processHandle)
		{
			if (exitCode != 0 || !action.ArtifactMode.HasFlag(ArtifactMode.Enabled) || !_cacheClients.Any(x => x.Key.CanWrite))
			{
				return true;
			}

			// If there are no outputs there is nothing to cache
			if (!action.ProducedItems.Any())
			{
				return true;
			}

			if (!UBAConfig.CacheLinkActions && action.ActionType == ActionType.Link)
			{
				return true;
			}

			// Collect all inputs for action
			// We use prerequisite items plus what we find in dependency list file if it exists.

			using MemoryStream inputsMemory = new(1024);
			using (BinaryWriter writer = new(inputsMemory, System.Text.Encoding.UTF8, true))
			{
				writer.Write(action.CommandPath.FullName);

				foreach (FileItem f in action.PrerequisiteItems)
				{
					if (f.HasExtension(".lib")) // It seems like .lib files can change without dependencies relink
					{
						continue;
					}

					writer.Write(f.FullName);
				}

				if (action.DependencyListFile != null)
				{
					try
					{
						CppDependencyCache.DependencyInfo info = CppDependencyCache.ReadDependencyInfo(action.DependencyListFile);
						foreach (FileItem f in info.Files)
						{
							writer.Write(f.FullName);
						}
					}
					catch (Exception)
					{
						logger.LogInformation("{Description} {StatusDescription}: Failed to read dependency file {DependencyFile} for WriteCache", action.CommandDescription, action.StatusDescription, action.DependencyListFile);
						return false;
					}
				}
			}

			// Collect all outputs for action

			using MemoryStream outputsMemory = new(1024);
			using (BinaryWriter writer = new(outputsMemory, System.Text.Encoding.UTF8, true))
			{
				foreach (FileItem f in action.ProducedItems)
				{
					writer.Write(f.FullName);
				}
			}

			uint bucket = GetCacheBucket(logger, action);

			bool success = true;
			foreach (KeyValuePair<UnrealBuildAcceleratorCacheConfig, ICacheClient> item in _cacheClients.Where(x => x.Key.CanWrite))
			{
				if (item.Key.RequireVfs && !action.RootPaths.UseVfs)
				{
					continue;
				}

				success = item.Value.WriteToCache(bucket, processHandle, inputsMemory.GetBuffer(), (uint)inputsMemory.Position, outputsMemory.GetBuffer(), (uint)outputsMemory.Position) || success;
			}

			DecrementCacheableAction();

			return success;
		}

		/// <summary>
		/// Make UBA write the dependency list files of no-write actions, and all outputs of no-write actions that an action without detours reads
		/// </summary>
		/// <param name="inputActions">The actions about to be executed</param>
		/// <param name="session">The session running them</param>
		void PrepareNoWriteOutputs(IEnumerable<LinkedAction> inputActions, ISessionServer session)
		{
			_noWriteActionsReadWithoutDetours = [.. inputActions.Where(x => ForceLocalNoDetour(x) || !x.CanExecuteInUBA).SelectMany(x => x.PrerequisiteActions).Where(x => x.UBANoWriteOutputs)];

			HashSet<string> dependencyListFiles = new(inputActions.Where(x => x.UBANoWriteOutputs).Select(x => x.DependencyListFile?.FullName).OfType<string>(), FileReference.Comparer);
			if (dependencyListFiles.Count > 0)
			{
				session.SetShouldWriteToDisk(dependencyListFiles.Contains);
			}
		}

		/// <summary>
		/// Get the output last write times of an action that restores placeholders
		/// </summary>
		/// <param name="action">The action about to be enqueued</param>
		/// <returns>Last write time per existing output, or null if the action does not restore placeholders</returns>
		static Dictionary<FileItem, DateTime>? GetRestoreTimes(LinkedAction action)
		{
			return action.RestoresPlaceholders ? action.ProducedItems.Where(x => x.Exists).ToDictionary(x => x, x => x.LastWriteTimeUtc) : null;
		}

		/// <summary>
		/// Start writing the placeholders of an action that succeeded
		/// </summary>
		/// <param name="logger">Logger for output</param>
		/// <param name="userData">The finished action</param>
		/// <returns>Task writing the placeholders</returns>
		static Task StartWritePlaceholders(ILogger logger, ProcessUserData userData)
		{
			DateTime finishedTimeUtc = DateTime.UtcNow;
			return Task.Run(() => WritePlaceholders(logger, userData.Action, userData.StartTimeUtc, finishedTimeUtc, userData.RestoreTimesUtc), CancellationToken.None);
		}

		/// <summary>
		/// Wait for all placeholder writes to finish
		/// </summary>
		/// <param name="logger">Logger for output</param>
		/// <param name="placeholderTasks">Tasks writing placeholders</param>
		/// <returns>Task that completes when every write is done</returns>
		static async Task WaitForPlaceholdersAsync(ILogger logger, IEnumerable<Task> placeholderTasks)
		{
			Task placeholdersTask = Task.WhenAll(placeholderTasks);
			try
			{
				await placeholdersTask;
			}
			catch (Exception) when (placeholdersTask.IsFaulted)
			{
				logger.LogWarning(placeholdersTask.Exception, "Some placeholder writes did not succeed");
			}
		}

		/// <summary>
		/// Write zero-byte placeholders for outputs that were not written, and give restored outputs their previous time
		/// </summary>
		/// <param name="logger">Logger for output</param>
		/// <param name="action">The action that succeeded</param>
		/// <param name="startTimeUtc">When the action was enqueued. Outputs written or created before it are replaced</param>
		/// <param name="finishedTimeUtc">When the action finished, the placeholders' last write time</param>
		/// <param name="restoreTimesUtc">Previous output times of a restoring action, or null</param>
		static void WritePlaceholders(ILogger logger, LinkedAction action, DateTime startTimeUtc, DateTime finishedTimeUtc, Dictionary<FileItem, DateTime>? restoreTimesUtc)
		{
			foreach (FileItem producedItem in action.ProducedItems)
			{
				FileInfo info = producedItem.Location.ToFileInfo();
				DateTime lastWriteTimeUtc = finishedTimeUtc;
				bool keepContents = false;
				if (restoreTimesUtc != null && restoreTimesUtc.TryGetValue(producedItem, out DateTime restoreTimeUtc))
				{
					// Dependents were built against these times
					lastWriteTimeUtc = restoreTimeUtc;
					keepContents = info.Exists;
				}
				else if (info.Exists && (info.LastWriteTimeUtc > info.CreationTimeUtc ? info.LastWriteTimeUtc : info.CreationTimeUtc) >= startTimeUtc)
				{
					continue;
				}

				if (DirectoryReference.Exists(new DirectoryReference(producedItem.FullName)))
				{
					continue;
				}

				try
				{
					if (!keepContents)
					{
						FileReference.WriteAllBytes(producedItem.Location, []);
					}
					FileReference.SetLastWriteTimeUtc(producedItem.Location, lastWriteTimeUtc);
				}
				catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
				{
					logger.LogInformation("{Description} {StatusDescription}: Failed to write placeholder {File}: {Message}", action.CommandDescription, action.StatusDescription, producedItem.Location, ex.Message);
				}
			}
		}
	}
}
