// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using AutomationTool;
using EpicGames.Core;
using System;
using System.Collections.Generic;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text.Json;
using System.Text.RegularExpressions;
using System.Threading;
using UnrealBuildTool;
using Gauntlet.Utils;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using Microsoft.Extensions.Logging;

namespace Gauntlet
{
	public enum ERoleModifier
	{
		None,
		Dummy,
		Null
	};
	
	/// <summary>
	/// Represents a role that will be performed in an Unreal Session
	/// </summary>
	public class UnrealSessionRole
	{

		/// <summary>
		/// Type of role
		/// </summary>
		public UnrealTargetRole RoleType;

		/// <summary>
		/// Platform this role uses
		/// </summary>
		public UnrealTargetPlatform? Platform;

		/// <summary>
		/// Configuration this role runs in
		/// </summary>
		public UnrealTargetConfiguration Configuration;

		/// <summary>
		/// Constraints this role runs under
		/// </summary>
		public UnrealDeviceTargetConstraint Constraint;

		/// <summary>
		/// Options that this role needs
		/// </summary>
		public IConfigOption<UnrealAppConfig> Options;


		/// <summary>
		/// Unique tag for logging purposes
		/// </summary>
		public string Tag;

		/// <summary>
		/// Command line that this role will use
		/// </summary>
		public string CommandLine
		{
			get
			{
				if (CommandLineParams == null)
				{
					CommandLineParams = new GauntletCommandLine();
				}
				return CommandLineParams.GenerateFullCommandLine();
			}
			set
			{
				if (CommandLineParams == null)
				{
					CommandLineParams = new GauntletCommandLine();
				}

				CommandLineParams.ClearCommandLine();

				CommandLineParams.AddRawCommandline(value, false);
			}
		}
		/// <summary>
		/// Dictionary of commandline arguments that are turned into a commandline at the end.
		/// For flags, leave the value set to null. Generated from the Test Role's commandline object
		/// and modified as needed. Then passed through to the AppConfig in UnrealBuildSource.cs
		/// </summary>
		public GauntletCommandLine CommandLineParams { get; set; }


		/// <summary>
		/// Map override to use on a server in case we don't want them all running the same map.
		/// </summary>
		public string MapOverride;

		/// <summary>
		/// List of files to copy to the device.
		/// </summary>
		public List<UnrealFileToCopy> FilesToCopy;

		/// <summary>
		/// Additional UE directories to copy from when saving artifacts
		/// </summary>
		public List<EIntendedBaseCopyDirectory> AdditionalArtifactDirectories;

		/// <summary>
		/// Allows for individual roles to configure their associated Target device before build installation
		/// </summary>
		public PreConfigureDeviceHandler PreConfigureDevice;

		/// <summary>
		/// Allows for individual roles to configure their associated Target device after build installation and AppInstall creation
		/// </summary>
		public ConfigureDeviceHandler ConfigureDevice;

		/// <summary>
		/// Properties we require our build to have
		/// </summary>
		public BuildFlags RequiredBuildFlags;

		/// <summary>
		/// Flavor of the build
		/// </summary>
		public string RequiredFlavor;

		/// <summary>
		/// Should be represented by a null device?
		/// </summary>
		public ERoleModifier RoleModifier;

		/// <summary>
		/// Is this a dummy executable?
		/// </summary>
		public bool IsDummy() { return RoleModifier == ERoleModifier.Dummy; }

		/// <summary>
		/// Whether this role should be responsible only for installing the build and not monitoring a process.
		/// </summary>
		public bool InstallOnly { get; set; }

		/// <summary>
		/// Whether this role will launched by the test node at a later time, typically during TickTest(). By default, all roles are launched immediately.
		/// </summary>
		public bool DeferredLaunch { get; set; }

		/// <summary>
		/// True when this role is the implicit cook-on-the-fly server that UnrealSession injects for
		/// -build=cotf sessions. Support roles are session infrastructure: they are excluded from
		/// test role-exit accounting and their results are evaluated against cook-server expectations.
		/// </summary>
		public bool IsCookOnTheFlySupportRole { get; set; }

		/// <summary>
		/// Whether this role will compress screenshots produced as an artifact into a jpeg format
		/// </summary>
		public bool CompressScreenshots { get; set; }
		
		/// <summary>
		/// Whether this role will create an animated WebP from screenshots produced as artifacts.
		/// </summary>
		public bool CreateAnimatedWebPFromScreenshots { get; set; }

		/// <summary>
		/// Whether or not this role should skip the cleaning of its device's artifact between each test run
		/// </summary>
		public bool SkipCleanDeviceArtifacts { get; set; }

		/// <summary>
		/// Whether or not this role will save artifacts when running with -dev. 
		/// These can be huge, so be cautious with using this.
		/// </summary>
		public bool ArchiveDevArtifacts { get; set; }

		/// <summary>
		/// Whether to respawn this process automatically if it fails unexpectedly
		/// </summary>
		public bool RespawnProcessOnUnexpectedExit { get; set; }

		/// <summary>
		/// What to do if this role exits unexpectedly.
		/// </summary>
		public OnTryToRestoreProcessDelegate OnTryToRestoreProcess;

		/// <summary>
		/// Is this role Null?
		/// </summary>
		public bool IsNullRole() { return RoleModifier == ERoleModifier.Null; }


		/// <summary>
		/// Constructor taking limited params
		/// </summary>
		/// <param name="InType"></param>
		/// <param name="InPlatform"></param>
		/// <param name="InConfiguration"></param>
		/// <param name="InOptions"></param>
		public UnrealSessionRole(UnrealTargetRole InType, UnrealTargetPlatform? InPlatform, UnrealTargetConfiguration InConfiguration, IConfigOption<UnrealAppConfig> InOptions)
			: this(InType, InPlatform, InConfiguration, null, InOptions)
		{
		}

		/// <summary>
		/// Constructor taking optional params
		/// </summary>
		/// <param name="InType"></param>
		/// <param name="InPlatform"></param>
		/// <param name="InConfiguration"></param>
		/// <param name="InCommandLine"></param>
		/// <param name="InOptions"></param>
		public UnrealSessionRole(UnrealTargetRole InType, UnrealTargetPlatform? InPlatform, UnrealTargetConfiguration InConfiguration, string InCommandLine = null, IConfigOption<UnrealAppConfig> InOptions = null, bool CompressScreenshots = true, bool CreateAnimatedWebPFromScreenshots = true)
		{
			RoleType = InType;

			Platform = InPlatform;
			Configuration = InConfiguration;
			MapOverride = string.Empty;

			if (string.IsNullOrEmpty(InCommandLine))
			{
				CommandLine = string.Empty;
			}
			else
			{
				CommandLine = InCommandLine;
			}

			RequiredBuildFlags = BuildFlags.None;

			if (Globals.IsRunningDev && !RoleType.UsesEditor())
			{
				RequiredBuildFlags |= BuildFlags.CanReplaceExecutable;
			}

			// Enforce build flags for the platform build that support it
			IDeviceBuildSupport TargetBuildSupport = InterfaceHelpers.FindImplementations<IDeviceBuildSupport>().Where(B => B.CanSupportPlatform(InPlatform)).FirstOrDefault();
			if (TargetBuildSupport != null)
			{
				if (Globals.Params.ParseParam("bulk") && TargetBuildSupport.CanSupportBuildType(BuildFlags.Bulk))
				{
					RequiredBuildFlags |= BuildFlags.Bulk;
				}
				else if (TargetBuildSupport.CanSupportBuildType(BuildFlags.NotBulk))
				{
					RequiredBuildFlags |= BuildFlags.NotBulk;
				}

				if (Globals.Params.ParseParam("packaged") && TargetBuildSupport.CanSupportBuildType(BuildFlags.Packaged))
				{
					RequiredBuildFlags |= BuildFlags.Packaged;
				}
				else if (Globals.Params.ParseParam("staged") && TargetBuildSupport.CanSupportBuildType(BuildFlags.Loose))
				{
					RequiredBuildFlags |= BuildFlags.Loose;
				}
			}

			string RoleName = RoleType.ToString().ToLower();
			RequiredFlavor = Globals.Params.ParseValue(RoleName + "flavor", "");

			// Strip leading dash from flavor if present, since GetExecutableName adds it automatically
			if (!string.IsNullOrEmpty(RequiredFlavor) && RequiredFlavor.StartsWith("-"))
			{
				RequiredFlavor = RequiredFlavor.Substring(1);
			}

			InstallOnly = false;
			DeferredLaunch = false;
			Options = InOptions;
            FilesToCopy = new List<UnrealFileToCopy>();
			CommandLineParams = new GauntletCommandLine();
			RoleModifier = ERoleModifier.None;
			this.CompressScreenshots = CompressScreenshots;
			this.CreateAnimatedWebPFromScreenshots = CreateAnimatedWebPFromScreenshots;
		}

        /// <summary>
        /// Debugging aid
        /// </summary>
        /// <returns></returns>
        public override string ToString()
		{
			return string.Format("{0} {1} {2} {3}", Platform, Configuration, RoleType, RequiredFlavor);
		}
	}

	/// <summary>
	/// Represents an instance of a running an Unreal session. Basically an aggregate of all processes for
	/// all roles (clients, server, etc
	///
	/// TODO - combine this into UnrealSession
	/// </summary>
	public class UnrealSessionInstance : IDisposable
	{
		/// <summary>
		/// Represents an running role in our session
		/// </summary>
		public class RoleInstance
		{
			public RoleInstance(UnrealSessionRole InRole, IAppInstance InInstance)
			{
				Role = InRole;
				AppInstance = InInstance;
			}

			/// <summary>
			/// Role that is being performed in this session
			/// </summary>
			public UnrealSessionRole Role { get; protected set; }

			/// <summary>
			/// Underlying AppInstance that is running the role
			/// </summary>
			public IAppInstance AppInstance { get; set; }

			/// <summary>
			/// Debugging aid
			/// </summary>
			/// <returns></returns>
			public override string ToString()
			{
				return Role.ToString();
			}
		};

		/// <summary>
		/// All roles
		/// </summary>
		public RoleInstance[] AllRoles { get; protected set; }

		/// <summary>
		/// All running roles
		/// </summary>
		public IEnumerable<RoleInstance> RunningRoles { get { return AllRoles.Where( X => X.AppInstance != null ); } }

		/// <summary>
		/// All deferred roles
		/// </summary>
		public IEnumerable<RoleInstance> DeferredRoles { get { return DeferredRoleToAppInstall.Keys; } }

		/// <summary>
		/// All deferred roles and their associated IAppInstall
		/// </summary>
		public Dictionary<RoleInstance, IAppInstall> DeferredRoleToAppInstall { get; protected set; }

		/// <summary>
		/// Helper for accessing all client processes. May return an empty array if no clients are involved
		/// </summary>
		public IAppInstance[] ClientApps
		{
			get
			{
				return RunningRoles.Where(R => R.Role.RoleType.IsClient()).Select(R => R.AppInstance).ToArray();
			}
		}

		/// <summary>
		/// Helper for accessing server process. May return null if no server is involved
		/// </summary>
		public IAppInstance ServerApp
		{
			get
			{
				return RunningRoles.Where(R => R.Role.RoleType.IsServer()).Select(R => R.AppInstance).FirstOrDefault();
			}
		}

		/// <summary>
		/// Helper for accessing editor process. May return null if no editor is involved
		/// </summary>
		public IAppInstance EditorApp
		{
			get
			{
				return RunningRoles.Where(R => R.Role.RoleType.IsEditor()).Select(R => R.AppInstance).FirstOrDefault();
			}
		}

		/// <summary>
		/// Helper that returns true if clients are currently running
		/// </summary>
		public bool ClientsRunning
		{
			get
			{
				return ClientApps != null && ClientApps.Where(C => C.HasExited).Count() == 0;
			}
		}

		/// <summary>
		/// Helper that returns true if there's a running server
		/// </summary>
		public bool ServerRunning
		{
			get
			{
				return ServerApp != null && ServerApp.HasExited == false;
			}
		}

		/// <summary>
		/// Returns true if any of our roles are still running
		/// </summary>
		public bool IsRunningRoles
		{
			get
			{
				return RunningRoles.Any(R => R.AppInstance.HasExited == false);
			}
		}

		/// <summary>
		/// Constructor. Roles must be passed in
		/// </summary>
		/// <param name="InAllRoles"></param>
		/// <param name="InDeferredRoleToAppInstall"></param>
		public UnrealSessionInstance(RoleInstance[] InAllRoles, Dictionary<RoleInstance, IAppInstall> InDeferredRoleToAppInstall = null)
		{
			AllRoles = InAllRoles;
			DeferredRoleToAppInstall = InDeferredRoleToAppInstall;
		}

		~UnrealSessionInstance()
		{
			Dispose(false);
		}

		#region IDisposable Support
		private bool disposedValue = false; // To detect redundant calls
		private bool bHasShutdown = false; // Set by a completed Shutdown; cleared when a role gets a live process again

		protected virtual void Dispose(bool disposing)
		{
			if (!disposedValue)
			{
				if (disposing)
				{
					// TODO: dispose managed state (managed objects).
				}

				Shutdown();
				disposedValue = true;
			}
		}

		// This code added to correctly implement the disposable pattern.
		public void Dispose()
		{
			// Do not change this code. Put cleanup code in Dispose(bool disposing) above.
			Dispose(true);
		}
		#endregion


		/// <summary>
		/// Returns the app install for a given role, where the role was marked as 'DeferredLaunch'
		/// </summary>
		/// <param name="Role"></param>
		public IAppInstall FindInstallForDeferredRole( UnrealSessionRole Role )
		{
			IAppInstall AppInstall = DeferredRoleToAppInstall
				.Where(X => X.Key.Role == Role)
				.Select(X => X.Value)
				.FirstOrDefault();

			if (AppInstall == null)
			{
				Log.Error("Cannot find derferred role {0}", Role.ToString());
			}

			return AppInstall;
		}


		/// <summary>
		/// Launches a role that was previously flagged as 'DeferredLaunch'. Note that this does not handle device failure, marking problem devices etc.
		/// </summary>
		/// <param name="Role"></param>
		/// <returns></returns>
		public bool LaunchDeferredRole( UnrealSessionRole Role )
		{
			return LaunchDeferredRole(Role, out _);
		}

		/// <summary>
		/// Launches a role that was previously flagged as 'DeferredLaunch'. Note that this does not handle device failure, marking problem devices etc.
		/// </summary>
		/// <param name="Role"></param>
		/// <param name="RoleInstance"></param>
		/// <returns></returns>
		public bool LaunchDeferredRole(UnrealSessionRole Role, out RoleInstance RoleInstance)
		{
			RoleInstance = null;
			if (Role.DeferredLaunch == false)
			{
				Log.Error("Cannot start deferred role {0} because it is not marked 'DeferredLaunch'", Role.ToString());
				return false;
			}

			int CurrentRoleInstanceIndex = AllRoles.FindIndex(X => X.Role == Role);
			if (CurrentRoleInstanceIndex < 0)
			{
				Log.Error("Cannot start dereferred role {0} because it cannot be found among the 'all roles' list", Role.ToString());
				return false;
			}

			IAppInstall CurrentInstall = FindInstallForDeferredRole(Role);

			bool Success = false;

			try
			{
				Log.Info("Starting deferred {0} on {1}", Role, CurrentInstall.Device);
				IAppInstance Instance = CurrentInstall.Run();
				IDeviceUsageReporter.RecordStart(Instance.Device.Name, Instance.Device.Platform, IDeviceUsageReporter.EventType.Test);

				if (Instance != null || Globals.CancelSignalled)
				{
					// remove deferred role and update to a running role instance
					DeferredRoleToAppInstall.Remove(AllRoles[CurrentRoleInstanceIndex]);
					RoleInstance = new RoleInstance(Role, Instance);
					AllRoles[CurrentRoleInstanceIndex] = RoleInstance;
					bHasShutdown = false;
				}

				Success = true;
			}
			catch (DeviceException Ex)
			{
				Log.Error("Cannot start deferred role {0} because device {Name} threw an exception during launch. \nException={Exception}", Role.ToString(), CurrentInstall.Device, Ex.Message);
				Success = false;
			}

			return Success;
		}

		/// <summary>
		/// Tries to recover a process for a role that exited unexpectedly.
		/// </summary>
		/// <param name="Role"></param>
		/// <returns></returns>
		public bool RecoverProcessForRole(UnrealSessionRole Role, IAppInstall CurInstall)
		{
			int CurrentRoleInstanceIndex = AllRoles.FindIndex(X => X.Role == Role);
			if (CurrentRoleInstanceIndex < 0)
			{
				Log.Error("Cannot restart role {0} because it cannot be found among the 'all roles' list", Role.ToString());
				return false;
			}
			bool Success = false;

			try
			{
				Log.Info("Attempting to restore {0} on {1}", Role, CurInstall.Device);
				IAppInstance Instance = CurInstall.Run();
			
				if (Instance != null || Globals.CancelSignalled)
				{
					// Update to the new wowrking instance.
					AllRoles[CurrentRoleInstanceIndex].AppInstance = Instance;
					bHasShutdown = false;
				}

				Success = true;
			}
			catch (DeviceException Ex)
			{
				Log.Error("Cannot restart role {0} because device {Name} threw an exception during launch. \nException={Exception}", Role.ToString(), CurInstall.Device, Ex.Message);
				Success = false;
			}

			return Success;
		}

		/// <summary>
		/// Shutdown the session by killing any remaining processes.
		/// </summary>
		/// <returns></returns>
		public void Shutdown(bool GenerateDumpOnKill = false)
		{
			// Set once a shutdown completed: Dispose shuts down as well and must not repeat the kills and the usage records; an interrupted one is retried
			if (bHasShutdown)
			{
				return;
			}

			// Kill any remaining client processes
			if (ClientApps != null)
			{
				List<IAppInstance> RunningApps = ClientApps.Where(App =>( App != null && App.HasExited == false)).ToList();

				if (RunningApps.Count > 0)
				{
					Log.Info("Shutting down {0} clients", RunningApps.Count);
					RunningApps.ForEach(App =>
					{
						App.Kill(GenerateDumpOnKill);
						// Apps that are still running have timed out => fail
						IDeviceUsageReporter.RecordEnd(App.Device.Name, App.Device.Platform, IDeviceUsageReporter.EventType.Test, IDeviceUsageReporter.EventState.Success);
					});
				}

				List<IAppInstance> ClosedApps = ClientApps.Where(App => (App != null && App.HasExited == true)).ToList();
				if(ClosedApps.Count > 0)
				{
					ClosedApps.ForEach(App =>
					{
						// Apps that have already exited have 'succeeded'
						IDeviceUsageReporter.RecordEnd(App.Device.Name, App.Device.Platform, IDeviceUsageReporter.EventType.Test, IDeviceUsageReporter.EventState.Failure);
					});
				}
			}

			if (ServerApp != null)
			{
				if (ServerApp.HasExited == false)
				{
					Log.Info("Shutting down server");
					ServerApp.Kill(GenerateDumpOnKill);
				}
			}

			// kill anything that's left
			RunningRoles.Where(R => !R.Role.InstallOnly && R.AppInstance.HasExited == false).ToList().ForEach(R => R.AppInstance.Kill(GenerateDumpOnKill));

			// Wait for it all to end
			RunningRoles.Where(R => !R.Role.InstallOnly).ToList().ForEach(R => R.AppInstance.WaitForExit());

			Thread.Sleep(3000);
			bHasShutdown = true;
		}
	}

	/// <summary>
	/// Represents the set of available artifacts available after an UnrealSessionRole has completed
	/// </summary>
	public class UnrealRoleArtifacts
	{
		/// <summary>
		/// Session role info that created these artifacts
		/// </summary>
		public UnrealSessionRole SessionRole { get; protected set; }

		/// <summary>
		/// AppInstance that was used to run this role
		/// </summary>
		public IAppInstance AppInstance { get; protected set; }

		/// <summary>
		/// Path to artifacts from this role (these are local and were retried from the device).
		/// </summary>
		public string ArtifactPath { get; protected set; }

		/// <summary>
		/// Path to Log from this role
		/// </summary>
		public string LogPath { get; protected set; }

		/// <summary>
		/// Location of the role log within the test artifact tree. This can differ from <see cref="LogPath"/> when the log
		/// was written elsewhere (e.g. directly to the Horde log folder on build machines). Use this, not <see cref="LogPath"/>,
		/// to compute artifact-relative names for reports.
		/// </summary>
		public string ArtifactLogPath { get; protected set; }

		/// <summary>
		/// Constructor, all values must be provided
		/// </summary>
		/// <param name="InSessionRole"></param>
		/// <param name="InAppInstance"></param>
		/// <param name="InArtifactPath"></param>
		/// <param name="InLogPath"></param>
		public UnrealRoleArtifacts(UnrealSessionRole InSessionRole, IAppInstance InAppInstance, string InArtifactPath, string InLogPath)
			: this(InSessionRole, InAppInstance, InArtifactPath, InLogPath, InLogPath)
		{
		}

		/// <summary>
		/// Constructor
		/// </summary>
		/// <param name="InSessionRole"></param>
		/// <param name="InAppInstance"></param>
		/// <param name="InArtifactPath"></param>
		/// <param name="InLogPath">Where the role log was actually written</param>
		/// <param name="InArtifactLogPath">Where the role log sits within the test artifact tree</param>
		public UnrealRoleArtifacts(UnrealSessionRole InSessionRole, IAppInstance InAppInstance, string InArtifactPath, string InLogPath, string InArtifactLogPath)
		{
			SessionRole = InSessionRole;
			AppInstance = InAppInstance;
			ArtifactPath = InArtifactPath;
			LogPath = InLogPath;
			ArtifactLogPath = string.IsNullOrEmpty(InLogPath) ? string.Empty : InArtifactLogPath;
		}

		/// <summary>
		/// Returns the role log name relative to the provided base directory, based on the log's location in the artifact tree.
		/// Suitable for use as an attachment name in reports.
		/// </summary>
		/// <param name="BaseDirectory"></param>
		public string GetLogNameRelativeTo(string BaseDirectory)
		{
			string LogLocation = string.IsNullOrEmpty(ArtifactLogPath) ? LogPath : ArtifactLogPath;
			return Path.GetRelativePath(Path.GetFullPath(BaseDirectory), Path.GetFullPath(LogLocation));
		}
	}


	/// <summary>
	/// Startup progress reports of launched roles, posted by the Gauntlet engine module to the listener's startupprogress route, a route of
	/// this class's own, so the RPC message delegates and queues tests own are never involved. One listener per process; a slot per issued sender id.
	/// </summary>
	static class UnrealStartupProgress
	{
		public class Report
		{
			/// <summary>Stopwatch timestamp of the arrival; that clock only moves forward</summary>
			public long LastReportTicks;
			public string LastEvent;
			/// <summary>The sender's count of its posts; a report at or below the slot's is one the slot already took</summary>
			public long Sequence;
			public bool bEngineInitComplete => LastEvent == EngineInitCompleteEvent;

			/// <summary>True while the report is not a completion and older than the given seconds</summary>
			public bool IsSilentFor(int Secs) => !bEngineInitComplete && Stopwatch.GetElapsedTime(LastReportTicks).TotalSeconds > Secs;
		}

		/// <summary>
		/// Mirrors FExternalRpcListenerMessage::BuildBody
		/// </summary>
		class ReportBody : RpcExecutor.GauntletIncomingRpcMessage
		{
			public long Sequence { get; set; }
			public string Signature { get; set; }
		}

		/// <summary>
		/// One expected sender: the key from its command line, the token issued to this launch, and its last report (null until the first)
		/// </summary>
		class Slot
		{
			public string Key;
			public string Token;
			public Report Report;
		}

		const string Route = "/startupprogress";
		const string Category = "StartupProgress";
		const string EngineInitCompleteEvent = "EngineInitComplete";
		/// <summary>The first post, answered with the launch token; a repeated one leaves the slot as it is (Merge)</summary>
		const string HelloEvent = "Hello";
		const string SenderIdPrefix = "Startup_";
		/// <summary>The route's answer to a body it cannot read, which the probe relies on</summary>
		const HttpStatusCode BadBodyStatus = HttpStatusCode.UnprocessableEntity;
		/// <summary>The base class has public fields and the body lower-case keys</summary>
		static readonly JsonSerializerOptions BodyOptions = new JsonSerializerOptions { IncludeFields = true, PropertyNameCaseInsensitive = true };

		/// <summary>
		/// A slot per expected sender
		/// </summary>
		static readonly ConcurrentDictionary<string, Slot> Slots = new ConcurrentDictionary<string, Slot>();
		static readonly object ListenLock = new object();
		static readonly TimeSpan ProbeTimeout = TimeSpan.FromSeconds(5);
		static readonly GauntletHttpClient ProbeClient = new GauntletHttpClient(new HttpClientHandler { UseProxy = false }) { Timeout = ProbeTimeout };
		static bool bListenerStarted;
		static bool bListenerUnavailable;

		/// <summary>
		/// Makes sure the listener runs with the report route on it, restarting it after an RPC test's Dispose shut it down; null when it cannot bind
		/// </summary>
		public static string EnsureListening()
		{
			lock (ListenLock)
			{
				if (bListenerUnavailable)
				{
					return null;
				}
				try
				{
					if (!bListenerStarted || RpcExecutor.Instance.bHasReceivedTerminationCall)
					{
						// The executor logs a failed bind as an Error, which an unchecked run must not carry, so the first start probes the endpoint
						// unless this process already listens; a restart is the executor's, which waits for its dying host before it binds
						if (!bListenerStarted && RpcExecutor.Instance.BoundEndpoint == null
							&& !CanBind(RpcExecutor.Instance.GetListenEndpoint(), out SocketError Error))
						{
							// Not sticky: whoever holds the endpoint may be gone by the next launch
							Log.Warning(KnownLogEvents.Gauntlet, "The RPC listener endpoint cannot be bound ({Error}); this launch is not checked",
								Error);
							return null;
						}
						RpcExecutor.Instance.StartListenThread();
						if (!bListenerStarted)
						{
							AppDomain.CurrentDomain.ProcessExit += (Sender, Args) => RpcExecutor.Instance.ShutdownListenThread();
							AppDomain.CurrentDomain.DomainUnload += (Sender, Args) => RpcExecutor.Instance.ShutdownListenThread();
						}
						bListenerStarted = true;
						// Routes outlive a registry's Dispose, which clears only the message delegates and queues
						RpcExecutor.Instance.RegisterHttpRoute(new RouteMapping(Route), HandleReport, true);
					}
				}
				catch (Exception Ex)
				{
					// A start or route failure past the probe; startup then goes unchecked for the run instead of failing every launch
					Log.Warning(KnownLogEvents.Gauntlet, "The RPC listener could not start, so startup progress is not checked: {Message}",
						Ex.Message);
					bListenerUnavailable = true;
					return null;
				}
			}
			return RpcExecutor.GetListenAddressAndPort();
		}

		/// <summary>
		/// A sender id with a random part only the launched process holds
		/// </summary>
		public static string NewSenderId(UnrealTargetRole RoleType)
		{
			return string.Format("{0}{1}_{2}", SenderIdPrefix, RoleType, Guid.NewGuid().ToString("N"));
		}

		/// <summary>
		/// A secret for one role: the signing key handed to it on its command line, or the token issued to its launch
		/// </summary>
		public static string NewKey()
		{
			return Guid.NewGuid().ToString("N");
		}

		/// <summary>
		/// True when a socket can bind the listener's endpoint; otherwise the error says why not
		/// </summary>
		static bool CanBind(IPEndPoint Endpoint, out SocketError Error)
		{
			try
			{
				using (Socket Probe = new Socket(Endpoint.AddressFamily, SocketType.Stream, ProtocolType.Tcp))
				{
					Probe.Bind(Endpoint);
				}
				Error = SocketError.Success;
				return true;
			}
			catch (SocketException Ex)
			{
				Error = Ex.SocketErrorCode;
				return false;
			}
		}

		/// <summary>
		/// True when the listener answers its own report route with that route's reply
		/// </summary>
		public static bool ListenerAnswers()
		{
			string Url = "http://" + RpcExecutor.GetListenAddressAndPort() + Route;
			try
			{
				// An empty body gets the route's own refusal, so only this handler's answer counts, not a proxy's or another server's
				using (HttpResponseMessage Response = ProbeClient.PostAsync(Url, new StringContent(string.Empty)).GetAwaiter().GetResult())
				{
					return Response.StatusCode == BadBodyStatus;
				}
			}
			catch (Exception Ex)
			{
				Log.Verbose("The startup route probe to {Url} failed: {Message}", Url, Ex.Message);
				return false;
			}
		}

		/// <summary>
		/// The last report of a sender; null until its first report arrives or when it has no slot
		/// </summary>
		public static Report GetReport(string SenderId)
		{
			if (SenderId == null || !Slots.TryGetValue(SenderId, out Slot Found))
			{
				return null;
			}
			lock (Found)
			{
				return Found.Report;
			}
		}

		/// <summary>
		/// The sender's report while it is still silent for that long; null once a newer report or a completion has landed
		/// </summary>
		public static Report GetSilentReport(string SenderId, int Secs)
		{
			Report Found = GetReport(SenderId);
			return Found != null && Found.IsSilentFor(Secs) ? Found : null;
		}

		/// <summary>
		/// Opens an empty slot for a sender with the key its reports must carry and a fresh token, so nothing an earlier launch sent is accepted
		/// </summary>
		public static void Expect(string SenderId, string Key)
		{
			if (SenderId != null)
			{
				Slots[SenderId] = new Slot { Key = Key, Token = NewKey() };
			}
		}

		public static void Forget(string SenderId)
		{
			if (SenderId != null)
			{
				Slots.TryRemove(SenderId, out _);
			}
		}

		/// <summary>
		/// True when the body carries the HMAC-SHA1 of its fields and the token under the key, as FExternalRpcListenerMessage::BuildBody computes it
		/// </summary>
		static bool IsSigned(ReportBody Body, string Key, string Token)
		{
			if (string.IsNullOrEmpty(Key) || string.IsNullOrEmpty(Body.Signature))
			{
				return false;
			}
			string Signed = string.Join("\n", Body.SenderId, Body.Category, Body.Payload, Token, Body.Sequence.ToString());
			using (HMACSHA1 Hmac = new HMACSHA1(Encoding.UTF8.GetBytes(Key)))
			{
				string Expected = Convert.ToHexString(Hmac.ComputeHash(Encoding.UTF8.GetBytes(Signed)));
				return Expected.Equals(Body.Signature, StringComparison.OrdinalIgnoreCase);
			}
		}

		/// <summary>
		/// Takes the standard listener message into the sender's slot on arrival
		/// </summary>
		static void HandleReport(string MessageBody, ResponseData CallResponse)
		{
			ReportBody Body = null;
			try
			{
				Body = JsonSerializer.Deserialize<ReportBody>(MessageBody, BodyOptions);
			}
			catch (JsonException)
			{
			}
			if (Body == null)
			{
				CallResponse.ResponseCode = (int)BadBodyStatus;
				CallResponse.ResponseBody = "Body could not be processed";
				return;
			}
			// Every refusal is a 404, the answer the module reads as "nobody waits for this report"
			bool bHello = Body.Payload == HelloEvent;
			string Refusal = null;
			string Answer = null;
			if (Body.SenderId == null || !Slots.TryGetValue(Body.SenderId, out Slot Expected))
			{
				Refusal = "no slot";
			}
			else if (Body.Category != Category)
			{
				Refusal = "not a startup report";
			}
			else if (!IsSigned(Body, Expected.Key, bHello ? string.Empty : Expected.Token))
			{
				Refusal = bHello ? "hello not signed with the sender's key" : "not signed for this launch";
			}
			else if (!Apply(Expected, Body))
			{
				Refusal = "already taken";
			}
			else
			{
				Answer = bHello ? Expected.Token : string.Format("Startup progress noted for {0}: {1}", Body.SenderId, Body.Payload);
			}
			CallResponse.ResponseCode = (int)(Refusal == null ? HttpStatusCode.OK : HttpStatusCode.NotFound);
			CallResponse.ResponseBody = Refusal == null ? Answer : string.Format("Startup report from {0} refused: {1}", Body.SenderId, Refusal);
			Log.Verbose(Refusal == null && bHello ? string.Format("Startup token issued to {0}", Body.SenderId) : CallResponse.ResponseBody);
		}

		/// <summary>
		/// The slot after a report: unchanged on a repeated hello, so hellos alone never reset the silence clock; null for one it already took
		/// (by sequence); unchanged once complete; otherwise the new report
		/// </summary>
		static Report Merge(Report Old, Report New)
		{
			if (Old != null && New.LastEvent == HelloEvent)
			{
				return Old;
			}
			if (Old != null && New.Sequence <= Old.Sequence)
			{
				return null;
			}
			if (Old != null && Old.bEngineInitComplete)
			{
				return Old;
			}
			return New;
		}

		/// <summary>
		/// False when the slot already took the report; the write goes to the slot the signature was checked against, never to a relaunch's
		/// </summary>
		static bool Apply(Slot Expected, ReportBody Body)
		{
			Report NewReport = new Report { LastReportTicks = Stopwatch.GetTimestamp(), LastEvent = Body.Payload, Sequence = Body.Sequence };
			lock (Expected)
			{
				Report Merged = Merge(Expected.Report, NewReport);
				if (Merged == null)
				{
					return false;
				}
				Expected.Report = Merged;
				return true;
			}
		}
	}

	/// <summary>
	/// Helper class that understands how to launch/monitor/stop an Unreal test (clients + server) based on params contained in the test context and config
	/// </summary>
	public class UnrealSession : IDisposable
	{
		/// <summary>
		/// Device reservation instance of this session
		/// </summary>
		public UnrealDeviceReservation UnrealDeviceReservation { get; private set; }

		/// <summary>
		/// Source of the build that will be launched
		/// </summary>
		protected UnrealBuildSource BuildSource { get; set; }

		/// <summary>
		/// Roles that will be performed by this session
		/// </summary>
		protected UnrealSessionRole[] SessionRoles { get; set; }

		/// <summary>
		/// Running instance of this session
		/// </summary>
		public UnrealSessionInstance SessionInstance { get; protected set; }

		/// <summary>
		/// Sandbox for installed apps
		/// </summary>
		public string Sandbox { get; set; }

		/// <summary>
		/// Whether or not devices should be retained between each test iteration
		/// </summary>
		public bool ShouldRetainDevices { get; set; }

		[AutoParam(false)]
		public bool ReinstallPerPass { get; set; }

		/// <summary>
		/// Number of attempts when launching a session.
		/// Failed installs and runs will trigger a re-try
		/// </summary>
		public int LaunchSessionAttempts { get; set; }

		// Set by ReadyDevicesForSession when it reaches an actual device install call (as opposed to CleanArtifacts/CreateAppInstall), so LaunchSession can tell a genuine install failure from one of those.
		private bool ReachedDeviceInstallCall;

		/// <summary>
		/// Number of attempts when trying to reserve devices
		/// </summary>
		[AutoParam(5)]
		public int DeviceReservationAttempts { get; set; }

		/// <summary>
		/// Number of seconds to wait between failed device reservation attempts
		/// </summary>
		[AutoParam(120)]
		public int DeviceReservationRetryTime { get; set; }

		/// <summary>
		/// Seconds a role may stay silent after its last startup report before it counts as hung; the session then relaunches once. 0 disables it;
		/// a value under MinStartupTimeoutSecs is raised to it
		/// </summary>
		[AutoParam(0)]
		public int StartupTimeout { get; set; }

		/// <summary>
		/// The smallest usable timeout: the module's commandlet completion budget (4 x 6 s) plus the harness's 5 s listener probe
		/// </summary>
		const int MinStartupTimeoutSecs = 30;

		/// <summary>
		/// Sender ids this session issued, by role, kept until their slots close
		/// </summary>
		private readonly Dictionary<UnrealSessionRole, string> StartupSenderIds = new Dictionary<UnrealSessionRole, string>();

		/// <summary>
		/// Roles that sent no report within the first-report window; cleared with the slots
		/// </summary>
		private readonly HashSet<UnrealSessionRole> StartupUnjudgedRoles = new HashSet<UnrealSessionRole>();

		/// <summary>
		/// Set once a launch has been retried for a startup hang, so a second hang is left to the test's own timeouts
		/// </summary>
		private bool bRelaunchedAfterStartupFailure;

		/// <summary>
		/// Listener address given to this launch's roles; null when startup is not checked
		/// </summary>
		private string StartupListenAddress;

		/// <summary>
		/// If true, a reservation attempt will require a wait period
		/// This is primarily used to distinguish between service errors which should allow a period of waiting before retrying
		/// and problem devices that should attempt immediate reservation
		/// </summary>
		private bool ReservationAttemptRequiresWait;

		/// <summary>
		/// The log line the cook-on-the-fly server prints when it is ready to accept client connections
		/// </summary>
		public const string CookServerReadyString = "Unreal Network File Server is ready";

		/// <summary>
		/// Roles that were automatically switched to DeferredLaunch by cook-on-the-fly session setup.
		/// These are launched by the session itself once the cook server is ready.
		/// </summary>
		List<UnrealSessionRole> CotfAutoDeferredRoles = new List<UnrealSessionRole>();

		/// <summary>
		/// The implicit cook server role added for -build=cotf sessions, if any
		/// </summary>
		UnrealSessionRole CotfCookServerRole;

		/// <summary>
		/// TCP port the cook-on-the-fly server for this session listens on
		/// </summary>
		public int CookOnTheFlyPort { get; private set; }

		/// <summary>
		/// Record of each ITargetDevice assigned to a given role
		/// </summary>
		public Dictionary<UnrealSessionRole, ITargetDevice> RolesToDevices { get; private set; }

		/// <summary>
		/// Record of each UnrealAppConfig created for each role
		/// </summary>
		public Dictionary<UnrealSessionRole, UnrealAppConfig> RolesToConfigs { get; private set; }

		/// <summary>
		/// Record of our installations in case we want to re-use them in a later pass
		/// </summary>
		public Dictionary<UnrealSessionRole, IAppInstall> RolesToInstalls { get; private set; }

		/// <summary>
		/// Constructor that takes a build source and a number of roles
		/// </summary>
		/// <param name="InSource"></param>
		/// <param name="InSessionRoles"></param>
		public UnrealSession(UnrealBuildSource InSource, IEnumerable<UnrealSessionRole> InSessionRoles)
		{
			AutoParam.ApplyParamsAndDefaults(this, Globals.Params.AllArguments);

			BuildSource = InSource;
			SessionRoles = InSessionRoles.ToArray();
			ShouldRetainDevices = !Globals.Params.ParseParam("ReacquireDevicesPerPass");

			RolesToDevices = new Dictionary<UnrealSessionRole, ITargetDevice>();
			RolesToConfigs = new Dictionary<UnrealSessionRole, UnrealAppConfig>();
			RolesToInstalls = new Dictionary<UnrealSessionRole, IAppInstall>();

			LaunchSessionAttempts = 3;

			if (SessionRoles.Length == 0)
			{
				throw new AutomationException("No roles specified for Unreal session");
			}

			if (BuildSource.IsCookOnTheFly)
			{
				SetupCookOnTheFlyRoles();
			}

			List<string> ValidationIssues = new List<string>();

			if (!CheckRolesArePossible(ref ValidationIssues))
			{
				ValidationIssues.ForEach(S => Log.Error(KnownLogEvents.Gauntlet_BuildDropEvent, S));
				Horde.ReportInvalidatingIssue(Horde.GauntletHordeStepMessage.BuildNotFound, "The test was unable to find the necessary executables.");
				throw new AutomationException("One or more issues occurred when validating build {0} against requested roles", InSource.BuildName);
			}

			UnrealDeviceReservation = new UnrealDeviceReservation();
		}

		/// <summary>
		/// Destructor, terminates any running session
		/// </summary>
		~UnrealSession()
		{
			Dispose(false);
		}

		#region IDisposable Support
		private bool disposedValue = false; // To detect redundant calls

		protected virtual void Dispose(bool disposing)
		{
			if (!disposedValue)
			{
				if (disposing)
				{
					// TODO: dispose managed state (managed objects).
				}

				ForgetStartupReports();
				ShutdownSession(true, bWaitForCrashRecords: disposing);
				disposedValue = true;
			}
		}

		// This code added to correctly implement the disposable pattern.
		public void Dispose()
		{
			// Do not change this code. Put cleanup code in Dispose(bool disposing) above.
			Dispose(true);
		}
		#endregion

		/// <summary>
		/// Helper that reserves and returns a list of available devices based on the passed in roles
		/// </summary>
		/// <returns></returns>
		public bool TryReserveDevices()
		{
			if (ShouldRetainDevices && HasAcquiredDevices())
			{
				return true;
			}

			// Figure out how many of each device we need
			Dictionary<UnrealDeviceTargetConstraint, int> RequiredDeviceTypes = new Dictionary<UnrealDeviceTargetConstraint, int>();
			IEnumerable<UnrealSessionRole> RolesThatRequireDevice = SessionRoles
				.Where(Role => !Role.IsNullRole())
				.Where(RoleNeedsDevice).ToList();

			// Get a count of the number of devices required for each platform
			foreach (UnrealSessionRole Role in RolesThatRequireDevice)
			{
				if (!RequiredDeviceTypes.TryAdd(Role.Constraint, 1))
				{
					++RequiredDeviceTypes[Role.Constraint];
				}
			}

			ReservationAttemptRequiresWait = false;
			try
			{
				Log.Info("Trying to reserve device. Timeout is set to {Timeout} seconds across {DeviceReservationAttempts} attempts.", DeviceReservationRetryTime * DeviceReservationAttempts, DeviceReservationAttempts);
				return UnrealDeviceReservation.TryReserveDevices(RequiredDeviceTypes, RolesThatRequireDevice.Count(), true);
			}
			catch (Exception ex)
			{
				if ((ex.InnerException as WebException)?.Response is not HttpWebResponse { StatusCode: HttpStatusCode.Conflict })
				{
					throw;
				}

				// Service errors should wait before attempting future reservations
				ReservationAttemptRequiresWait = true;
				Log.Info(ex.Message);
				return false;
			}
		}

		public bool TryReserveDevices(int Attempts)
		{
			for (int RemainingAttempts = Attempts; RemainingAttempts > 0; --RemainingAttempts)
			{
				if(Globals.CancelSignalled)
				{
					ReleaseSessionDevices(true);
					return false;
				}

				if(TryReserveDevices())
				{
					return true;
				}

				TimeSpan WaitPeriod = ReservationAttemptRequiresWait 
					? TimeSpan.FromSeconds(DeviceReservationRetryTime)
					: TimeSpan.FromSeconds(5);

				if (ReservationAttemptRequiresWait)
				{
					Log.Info(KnownLogEvents.Gauntlet_DeviceEvent, "Reservation failed due to service issue. Remaining attempts: {Attempts}", RemainingAttempts);
				}
				else
				{
					Log.Info(KnownLogEvents.Gauntlet_DeviceEvent, "Reservation failed due to device issue. Remaining attempts: {Attempts}", RemainingAttempts);
				}

				if (RemainingAttempts > 1)
				{
					Log.Info("Attempting another device reservation in {DeviceRetrySeconds} seconds", WaitPeriod.TotalSeconds);
					Thread.Sleep(WaitPeriod);
				}
			}

			Log.Error("Failed to reserve devices after {Attempts} attempts", Attempts);
			ReleaseSessionDevices(true);
			return false;
		}

		/// <summary>
		/// Configures this session for cook-on-the-fly (-build=cotf):
		///   - validates that no role uses a configuration where COTF is compiled out (Shipping)
		///   - allocates a TCP port for the cook server
		///   - appends COTF connection arguments to every cooked role and defers its launch
		///   - injects an implicit editor role that runs the cook-on-the-fly server commandlet
		/// Deferred roles are launched by LaunchSession once the cook server reports ready.
		/// </summary>
		void SetupCookOnTheFlyRoles()
		{
			IEnumerable<UnrealSessionRole> ShippingRoles = SessionRoles.Where(R => !R.IsNullRole() && R.Configuration == UnrealTargetConfiguration.Shipping);
			if (ShippingRoles.Any())
			{
				throw new AutomationException("-build=cotf does not support Shipping configurations ({0}). WITH_COTF is compiled out of Shipping builds.",
					string.Join(", ", ShippingRoles.Select(R => R.ToString())));
			}

			string HostIP = UnrealHelpers.GetHostIpAddress();
			if (string.IsNullOrEmpty(HostIP))
			{
				throw new AutomationException("-build=cotf: could not determine a local host IP address for -filehostip");
			}

			CookOnTheFlyPort = AllocateTcpPort();

			// Belt-and-braces: clients also wait/retry for this long if they connect before the server is listening
			string ClientWaitTime = Globals.Params.ParseValue("CookOnTheFlyServerWaitTime", "120");

			foreach (UnrealSessionRole Role in SessionRoles)
			{
				if (Role.IsNullRole() || Role.RoleType.UsesEditor())
				{
					continue;
				}

				// Hold cooked roles back until the cook server is ready. Roles the test itself marked
				// as deferred stay under test control and are not auto-launched.
				if (!Role.DeferredLaunch)
				{
					Role.DeferredLaunch = true;
					CotfAutoDeferredRoles.Add(Role);
				}

				Role.CommandLineParams.AddRawCommandline(
					string.Format("-cookonthefly -filehostip={0}:{1} -CookOnTheFlyServerWaitTime={2}", HostIP, CookOnTheFlyPort, ClientWaitTime), false);
			}

			// Optionally force a full recook by removing the cooker's incremental state
			if (Globals.Params.ParseParam("cotfclean"))
			{
				string CookedDir = Path.Combine(BuildSource.ProjectPath.Directory.FullName, "Saved", "Cooked");
				if (Directory.Exists(CookedDir))
				{
					Log.Info("CookOnTheFly: -cotfclean specified, deleting cooked state at {Path}", CookedDir);
					SystemHelpers.Delete(new DirectoryInfo(CookedDir), true, true);
				}
			}

			UnrealSessionRole CookServerRole = new UnrealSessionRole(
				UnrealTargetRole.Editor,
				BuildHostPlatform.Current.Platform,
				UnrealTargetConfiguration.Development);
			// Note: set after construction - the constructor re-creates CommandLineParams as its last step
			CookServerRole.CommandLineParams.AddRawCommandline(
				string.Format("-run=cook -cookonthefly -zenstore -port={0} -unattended -CrashForUAT -AllowStdOutLogVerbosity -stdout -FullStdOutLogOutput -log", CookOnTheFlyPort), false);
			CookServerRole.IsCookOnTheFlySupportRole = true;
			CookServerRole.Constraint = new UnrealDeviceTargetConstraint(BuildHostPlatform.Current.Platform);
			CookServerRole.AdditionalArtifactDirectories = new List<EIntendedBaseCopyDirectory>();

			CotfCookServerRole = CookServerRole;
			SessionRoles = SessionRoles.Append(CookServerRole).ToArray();

			Log.Info("CookOnTheFly: added cook server role on {Host}:{Port}; {Count} role(s) will launch once the server is ready",
				HostIP, CookOnTheFlyPort, CotfAutoDeferredRoles.Count);
		}

		/// <summary>
		/// Returns a free TCP port to run this session's cook-on-the-fly server on, so parallel
		/// sessions on one machine (or a developer's own cook server) don't collide.
		/// </summary>
		static int AllocateTcpPort()
		{
			System.Net.Sockets.TcpListener Listener = new System.Net.Sockets.TcpListener(IPAddress.Loopback, 0);
			Listener.Start();
			int Port = ((IPEndPoint)Listener.LocalEndpoint).Port;
			Listener.Stop();
			return Port;
		}

		/// <summary>
		/// Waits for this session's cook-on-the-fly server to report it is accepting connections, then
		/// launches the roles that were auto-deferred by SetupCookOnTheFlyRoles. Returns false if the
		/// server exits, times out, or a deferred role fails to launch.
		/// </summary>
		bool WaitForCookServerAndLaunchDeferredRoles()
		{
			UnrealSessionInstance.RoleInstance CookServer = SessionInstance.RunningRoles.FirstOrDefault(R => R.Role.IsCookOnTheFlySupportRole);

			if (CookServer == null || CookServer.AppInstance == null)
			{
				Log.Error("CookOnTheFly: no running cook server role was found in the session");
				return false;
			}

			int TimeoutSecs = 600;
			int.TryParse(Globals.Params.ParseValue("CookServerReadyTimeout", "600"), out TimeoutSecs);

			Log.Info("CookOnTheFly: waiting up to {Timeout}s for cook server to become ready...", TimeoutSecs);

			UnrealLogStreamParser LogParser = new UnrealLogStreamParser(CookServer.AppInstance.GetLogBufferReader());
			DateTime StartTime = DateTime.Now;
			bool bReady = false;

			while ((DateTime.Now - StartTime).TotalSeconds < TimeoutSecs)
			{
				if (Globals.CancelSignalled)
				{
					return false;
				}

				LogParser.ReadStream();
				IEnumerable<string> ReadyLines = LogParser.GetLogLinesContaining(CookServerReadyString);

				if (ReadyLines.Any())
				{
					Log.Info("CookOnTheFly: cook server ready after {Elapsed:0}s ({Line})", (DateTime.Now - StartTime).TotalSeconds, ReadyLines.First().Trim());
					bReady = true;
					break;
				}

				if (CookServer.AppInstance.HasExited)
				{
					Log.Error("CookOnTheFly: cook server exited with code {ExitCode} before becoming ready. Check the CookServer log in the test artifacts.",
						CookServer.AppInstance.ExitCode);
					return false;
				}

				Thread.Sleep(5000);
			}

			if (!bReady)
			{
				Log.Error("CookOnTheFly: cook server did not become ready within {Timeout} seconds", TimeoutSecs);
				return false;
			}

			// Under cook-on-the-fly the game server can take far longer to become joinable than a
			// staged one (its platform's content is cooked on demand), inverting the usual
			// server-before-client timing that one-shot client joins (e.g. -nomcp deep links)
			// rely on. When a gate string is provided, launch server roles first and hold client
			// roles until the server logs it.
			string ClientLaunchGate = Globals.Params.ParseValue("CotfClientLaunchGate", "");
			List<UnrealSessionRole> FirstWave = CotfAutoDeferredRoles;
			List<UnrealSessionRole> GatedClientRoles = new List<UnrealSessionRole>();

			if (!string.IsNullOrEmpty(ClientLaunchGate))
			{
				FirstWave = CotfAutoDeferredRoles.Where(R => !R.RoleType.IsClient()).ToList();
				GatedClientRoles = CotfAutoDeferredRoles.Where(R => R.RoleType.IsClient()).ToList();
			}

			foreach (UnrealSessionRole Role in FirstWave)
			{
				if (!SessionInstance.LaunchDeferredRole(Role))
				{
					Log.Error("CookOnTheFly: failed to launch deferred role {Role}", Role);
					return false;
				}
			}

			if (GatedClientRoles.Count > 0)
			{
				if (!WaitForServerLogLineAndLaunchClients(ClientLaunchGate, GatedClientRoles))
				{
					return false;
				}
			}

			if (CotfAutoDeferredRoles.Count > 0)
			{
				// Everything before client logging comes up is fetched on demand from the cook
				// server, so the quiet window after launch is expected, not a hang.
				Log.Info("CookOnTheFly: client(s) launched - first output may take minutes on a cold oplog");
			}

			return true;
		}

		/// <summary>
		/// Waits for the session's game server role to emit a log line containing GateString,
		/// then launches the given deferred client roles. Returns false if the server exits,
		/// no server role is running, or the gate is not seen within -CotfClientLaunchGateTimeout
		/// (default 3600s - a cold cook-on-the-fly server can spend a long time reaching its map).
		/// </summary>
		bool WaitForServerLogLineAndLaunchClients(string GateString, List<UnrealSessionRole> ClientRoles)
		{
			UnrealSessionInstance.RoleInstance GameServer = SessionInstance.RunningRoles.FirstOrDefault(
				R => R.Role.RoleType.IsServer() && R.AppInstance != null);

			if (GameServer == null)
			{
				Log.Error("CookOnTheFly: -CotfClientLaunchGate was specified but no game server role is running");
				return false;
			}

			int TimeoutSecs = 3600;
			int.TryParse(Globals.Params.ParseValue("CotfClientLaunchGateTimeout", "3600"), out TimeoutSecs);

			Log.Info("CookOnTheFly: holding {Count} client role(s) until the game server logs '{Gate}' (up to {Timeout}s)",
				ClientRoles.Count, GateString, TimeoutSecs);

			UnrealLogStreamParser LogParser = new UnrealLogStreamParser(GameServer.AppInstance.GetLogBufferReader());
			DateTime StartTime = DateTime.Now;

			while ((DateTime.Now - StartTime).TotalSeconds < TimeoutSecs)
			{
				if (Globals.CancelSignalled)
				{
					return false;
				}

				LogParser.ReadStream();
				IEnumerable<string> GateLines = LogParser.GetLogLinesContaining(GateString);
				if (GateLines.Any())
				{
					Log.Info("CookOnTheFly: game server ready after {Elapsed:0}s ({Line})",
						(DateTime.Now - StartTime).TotalSeconds, GateLines.First().Trim());

					foreach (UnrealSessionRole Role in ClientRoles)
					{
						if (!SessionInstance.LaunchDeferredRole(Role))
						{
							Log.Error("CookOnTheFly: failed to launch deferred client role {Role}", Role);
							return false;
						}
					}
					return true;
				}

				if (GameServer.AppInstance.HasExited)
				{
					Log.Error("CookOnTheFly: game server exited with code {ExitCode} before logging the client launch gate '{Gate}'",
						GameServer.AppInstance.ExitCode, GateString);
					return false;
				}

				Thread.Sleep(5000);
			}

			Log.Error("CookOnTheFly: game server did not log the client launch gate '{Gate}' within {Timeout}s", GateString, TimeoutSecs);
			return false;
		}

		/// <summary>
		/// Check that all the current roles can be performed by our build source
		/// </summary>
		/// <param name="Issues"></param>
		/// <returns></returns>
		bool CheckRolesArePossible(ref List<string> Issues)
		{
			bool Success = true;
			foreach (var Role in SessionRoles)
			{
				if (!BuildSource.CanSupportRole(Role, ref Issues))
				{
					Success = false;
				}
			}

			return Success;
		}

		/// <summary>
		/// Installs and launches all of our roles and returns an UnrealSessonInstance that represents the aggregate
		/// of all of these processes. Will perform retries if errors with devices are encountered so this is a "best
		/// attempt" at running with the devices provided
		/// </summary>
		/// <returns></returns>
		public UnrealSessionInstance LaunchSession()
		{
			if(Globals.Params.ParseParam("LegacyLaunchSession"))
			{
				if (DLCRequest.InstallOnlyDLC)
				{
					throw new AutomationException("-InstallDLCOnly is not supported with -LegacyLaunchSession");
				}
				return Legacy_LaunchSession();
			}

			// Startup is checked on this path only; one relaunch per LaunchSession call
			bRelaunchedAfterStartupFailure = false;
			if (StartupTimeout > 0 && StartupTimeout < MinStartupTimeoutSecs)
			{
				Log.Info("-StartupTimeout={Secs} is below the floor; using {Min}", StartupTimeout, MinStartupTimeoutSecs);
				StartupTimeout = MinStartupTimeoutSecs;
			}

			// Clear any existing session from a previous iteration
			SessionInstance = null;

			// Tracks whether a device install call itself (not just reservation/cleanup) ever threw a DeviceException across attempts, so a final report below can be scoped to genuine install failures.
			bool AnyInstallCallFailed = false;

			// When launching, issues with devices may be encountered.
			// When these issues occur, those devices will be marked as problem devices and returned to the pool.
			// A new set of devices will then be reserved and another attempt at launching the processes will be made.
			// If LaunchSession() fails LaunchSessionAttempts amount of times, an exception is thrown.
			for (int RemainingAttempts = LaunchSessionAttempts; RemainingAttempts > 0; --RemainingAttempts)
			{
				// Each attempt prepares the listener before the roles are configured with its address
				StartupListenAddress = StartupTimeout > 0 ? UnrealStartupProgress.EnsureListening() : null;

				// Reserve devices, if needed
				if (!TryReserveDevices(DeviceReservationAttempts))
				{
					if(Globals.CancelSignalled)
					{
						return null;
					}
					// If device reservation fails, the device pool cannot support this launch.
					Horde.ReportInvalidatingIssue(Horde.GauntletHordeStepMessage.NotEnoughDevices, "The test was unable to secure enough devices to run.");
					throw new AutomationException("Failed to acquire all devices for launch. See above for details.");
				}

				if(Globals.CancelSignalled)
				{
					return null;
				}

				if(!TryAssignDevicesToRoles())
				{
					// If device assignment fails, reservations were likely deleted at an unexpected time.
					ReleaseSessionDevices(true);
					continue;
				}

				// All roles should now be assigned a device.
				// Install necessary builds, clear stale test artifacts, and copy any additional files
				try
				{
					ReadyDevicesForSession();
				}
				catch (Exception Ex)
				{
					if(IsOutOfSpaceException(Ex) || IsOverlayException(Ex) || Ex is not DeviceException)
					{
						RemainingAttempts = 0;
						ReleaseSessionDevices(true);
						continue;
					}
					else if (RemainingAttempts > 1)
					{
						Log.Info("A new device will be selected and another attempt at launching session will be made.");
					}

					AnyInstallCallFailed |= ReachedDeviceInstallCall;
					ReleaseProblemDevices();
					continue;
				}

				if (Globals.CancelSignalled)
				{
					ReleaseSessionDevices(true);
					return null;
				}

				// The roles' sender ids exist now, fresh or cached; their slots open empty and the delegate is in place before the processes start
				ResetStartupReports();

				// All roles should now be assigned device with an associated IAppInstall.
				// Launch all the processes!
				try
				{
					SessionInstance = LaunchProcesses();
				}
				catch
				{
					if (RemainingAttempts > 1)
					{
						Log.Info("A new device will be selected and another attempt at launching session will be made.");
					}

					ReleaseProblemDevices();
					continue;
				}

				if (Globals.CancelSignalled)
				{
					ReleaseSessionDevices(true);
					return null;
				}

				UnrealSessionInstance Judged;
				// For cook-on-the-fly sessions, hold here until the cook server is accepting connections,
				// then launch the roles that depend on it. A cook server failure is a session failure,
				// not a device problem, so it does not trigger a device retry.
				if (BuildSource.IsCookOnTheFly)
				{
					// The cook server is judged first; a commandlet reports engine init once its modules are loaded, before its main runs
					switch (JudgeStartupStep(out Judged))
					{
						case EStartupStep.Relaunch:
							++RemainingAttempts;
							continue;
						case EStartupStep.Return:
							return Judged;
						case EStartupStep.Proceed:
							break;
					}
					// A second hang of the cook server goes to its readiness wait
					if (!WaitForCookServerAndLaunchDeferredRoles())
					{
						ForgetStartupReports();
						ShutdownInstance();
						ReleaseSessionDevices(true);
						throw new AutomationException("Cook-on-the-fly server failed to become ready. See the CookServer log in the test artifacts.");
					}
				}

				// The relaunch is bounded by its own once-only flag, not by the device attempts
				switch (JudgeStartupStep(out Judged))
				{
					case EStartupStep.Relaunch:
						++RemainingAttempts;
						continue;
					case EStartupStep.Return:
						return Judged;
					case EStartupStep.Proceed:
						break;
				}
				ForgetStartupReports();
				return SessionInstance;
			}

			// Reported ahead of the generic FailedToStart fallback in TestExecutor - UpdateStepMessage is first-wins. Only once every attempt is exhausted, and only when a device install call itself failed (not just reservation/cleanup), do we attribute this to a genuine install failure (e.g. adb timeout, CoreDeviceError) rather than leaving it to fall through unreported.
			if (AnyInstallCallFailed)
			{
				Horde.ReportInvalidatingIssue(Horde.GauntletHordeStepMessage.InstallationFailed, "Unable to install application for session after exhausting retries.");
			}

			return null;
		}

		/// <summary>
		/// Restarts the current session (if any)
		/// </summary>
		/// <returns></returns>
		public UnrealSessionInstance RestartSession()
		{
			ShutdownSession();

			// AG-TODO - want to preserve device reservations here...

			return LaunchSession();
		}

		/// <summary>
		/// True for a role whose Gauntlet module can report; the registry, and the reporting with it, is compiled out of Shipping
		/// </summary>
		static bool ReportsStartupProgress(UnrealSessionRole Role)
		{
			return !Role.IsNullRole() && !Role.InstallOnly && Role.Configuration != UnrealTargetConfiguration.Shipping;
		}

		/// <summary>
		/// Gives a role the listener address, the sender id (-gauntletstartupid) and the key (-gauntletstartupkey) its module reports with;
		/// a role already pointed at another listener is left alone. Runs with the role's install, which copies the command line, so a role
		/// configured while the listener was unavailable stays unchecked for the session
		/// </summary>
		void ConfigureStartupReporting(UnrealSessionRole Role, UnrealAppConfig AppConfig)
		{
			if (StartupListenAddress == null || !ReportsStartupProgress(Role))
			{
				return;
			}
			if (AppConfig.CommandLineParams.GetParamValue("externalrpclistenaddress")?.ToString() is string Other
				&& Other.Trim('"') != StartupListenAddress)
			{
				return;
			}
			AppConfig.CommandLineParams.AddUnique("externalrpclistenaddress", StartupListenAddress);
			AppConfig.CommandLineParams.AddUnique("gauntletstartupid", UnrealStartupProgress.NewSenderId(Role.RoleType));
			AppConfig.CommandLineParams.AddUnique("gauntletstartupkey", UnrealStartupProgress.NewKey());
		}

		/// <summary>
		/// Opens an empty slot for each role this session gave a sender id, so a launch judges only its own processes
		/// </summary>
		void ResetStartupReports()
		{
			if (StartupListenAddress == null)
			{
				return;
			}
			ForgetStartupReports();
			foreach (KeyValuePair<UnrealSessionRole, UnrealAppConfig> Entry in RolesToConfigs
				.Where(E => E.Value.CommandLineParams.HasParam("gauntletstartupid")))
			{
				string SenderId = Entry.Value.CommandLineParams.GetParamValue("gauntletstartupid").ToString();
				UnrealStartupProgress.Expect(SenderId, Entry.Value.CommandLineParams.GetParamValue("gauntletstartupkey")?.ToString());
				StartupSenderIds[Entry.Key] = SenderId;
			}
		}

		/// <summary>
		/// Closes the slots this session opened, so neither a relaunch nor a later session inherits its reports and a late resend finds no slot
		/// </summary>
		void ForgetStartupReports()
		{
			foreach (string SenderId in StartupSenderIds.Values)
			{
				UnrealStartupProgress.Forget(SenderId);
			}
			StartupSenderIds.Clear();
			StartupUnjudgedRoles.Clear();
		}

		/// <summary>
		/// Seconds a role gets to send its first startup report, whatever the timeout, counted from the start of the wait, so a role launched
		/// earlier gets at least this long; the module reports within seconds of launch wherever the channel works
		/// </summary>
		const int StartupFirstReportSecs = 120;

		/// <summary>
		/// The whole wait is bounded at this many timeouts; a role that keeps posting without finishing is the test's to time out. At the
		/// timeout floor the bound equals the first-report window, so a hang after a late first report is the test's there too
		/// </summary>
		const int StartupGateTimeouts = 4;

		/// <summary>
		/// The launch gate: None when every reporting role reached engine init, otherwise what the startup failure handler decided
		/// </summary>
		EStartupFailureAction JudgeStartup()
		{
			return StartupListenAddress == null || WaitForRolesToReportEngineInit() ? EStartupFailureAction.None : HandleStartupFailure();
		}

		/// <summary>
		/// Holds the launch until every role this session gave a sender id reports engine init; false when one goes StartupTimeout seconds silent.
		/// Never-reporting roles are not judged, in this wait or a later one; any role's exit, or a wait past StartupGateTimeouts x StartupTimeout,
		/// hands the launch to the test; slots stay open for a later wait of the same launch
		/// </summary>
		bool WaitForRolesToReportEngineInit()
		{
			long LaunchTicks = Stopwatch.GetTimestamp();
			Dictionary<UnrealSessionInstance.RoleInstance, string> Pending = SessionInstance.RunningRoles
				.Where(R => StartupSenderIds.ContainsKey(R.Role) && !StartupUnjudgedRoles.Contains(R.Role))
				.ToDictionary(R => R, R => StartupSenderIds[R.Role]);

			UnrealSessionInstance.RoleInstance ExitedRole() => SessionInstance.RunningRoles
				.FirstOrDefault(R => !R.Role.InstallOnly && !R.Role.IsNullRole() && R.AppInstance.HasExited);

			bool bAllReported = true;
			bool bListenerDown = false;
			while (bAllReported && !bListenerDown && Pending.Count > 0 && !Globals.CancelSignalled)
			{
				// Another test shutting the shared listener down ends the channel, so the rest of this launch is not judged
				if (RpcExecutor.Instance.bHasReceivedTerminationCall)
				{
					Log.Info("The RPC listener was shut down during startup; the remaining roles are not checked");
					break;
				}
				// An exit of any role is the test's to judge with its usual crash reporting, so the launch goes to the test as it is; only silence is a hang
				UnrealSessionInstance.RoleInstance Exited = ExitedRole();
				if (Exited != null)
				{
					string LastEvent = StartupSenderIds.TryGetValue(Exited.Role, out string ExitedId)
						? UnrealStartupProgress.GetReport(ExitedId)?.LastEvent : null;
					Log.Info("{Role} exited during startup (last report: {Event}); the test reports it", Exited.Role, LastEvent ?? "none");
					break;
				}
				foreach (KeyValuePair<UnrealSessionInstance.RoleInstance, string> Entry in Pending.ToList())
				{
					UnrealSessionInstance.RoleInstance Role = Entry.Key;
					UnrealStartupProgress.Report Report = UnrealStartupProgress.GetReport(Entry.Value);
					if (Report == null)
					{
						if (Stopwatch.GetElapsedTime(LaunchTicks).TotalSeconds > StartupFirstReportSecs)
						{
							Log.Info("{Role} sent no startup report within {Secs}s, so its startup is not checked", Role.Role, StartupFirstReportSecs);
							StartupUnjudgedRoles.Add(Role.Role);
							Pending.Remove(Role);
						}
						continue;
					}
					if (Report.bEngineInitComplete)
					{
						Log.Info("{Role} reported engine init after {Secs:0}s", Role.Role, Stopwatch.GetElapsedTime(LaunchTicks).TotalSeconds);
						Pending.Remove(Role);
						continue;
					}
					if (Report.IsSilentFor(StartupTimeout))
					{
						// Silence is judged only while the listener itself answers, so a broken channel is never read as a hang
						if (!UnrealStartupProgress.ListenerAnswers())
						{
							Log.Warning(KnownLogEvents.Gauntlet, "The RPC listener does not answer its startup route; the remaining roles are not checked");
							bListenerDown = true;
							break;
						}
						// The probe takes time: a cancel or an exit meanwhile goes to the loop top before any verdict; the slot is read last, so a
						// report that landed counts
						if (Globals.CancelSignalled || ExitedRole() != null)
						{
							break;
						}
						Report = UnrealStartupProgress.GetSilentReport(Entry.Value, StartupTimeout);
						if (Report == null)
						{
							continue;
						}
						// An error, not a warning: a run that passes after the relaunch must not pass silently
						Log.Error(KnownLogEvents.Gauntlet_TestEvent, "{Role} sent no startup report for {Secs}s after '{Event}'; treating it as hung",
							Role.Role, StartupTimeout, Report.LastEvent);
						bAllReported = false;
						break;
					}
				}
				// After the pass, so a first report or a completion in it counts before the gate gives up
				if (bAllReported && Pending.Count > 0 && Stopwatch.GetElapsedTime(LaunchTicks).TotalSeconds > StartupTimeout * StartupGateTimeouts)
				{
					Log.Warning(KnownLogEvents.Gauntlet_TestEvent, "Startup still reporting after {Secs}s; the test's own timeouts take over",
						StartupTimeout * StartupGateTimeouts);
					break;
				}
				if (bAllReported && Pending.Count > 0)
				{
					Thread.Sleep(TimeSpan.FromSeconds(2));
				}
			}
			return bAllReported;
		}

		/// <summary>
		/// What a judgement found and what was done about it
		/// </summary>
		enum EStartupFailureAction
		{
			/// <summary>Every reporting role reached engine init</summary>
			None,
			/// <summary>The instance was torn down with its evidence kept; launch again</summary>
			Relaunch,
			/// <summary>The roles were killed but their evidence could not all be saved; the test collects their artifacts as they are</summary>
			ReturnKilledSession,
			/// <summary>A second hang; the roles keep running and the test's own timeouts take it from here</summary>
			LeaveRunning
		}

		/// <summary>
		/// What the attempt loop does after a judgement, the same at both judge sites
		/// </summary>
		enum EStartupStep
		{
			/// <summary>The launch goes on with these roles</summary>
			Proceed,
			/// <summary>The instance was torn down; the loop launches again</summary>
			Relaunch,
			/// <summary>The caller returns the session it was given: the killed one, or null on a cancel</summary>
			Return
		}

		/// <summary>
		/// Judges the launch and folds the verdict with a cancel; a second hang leaves the roles running, so it proceeds like a pass
		/// </summary>
		EStartupStep JudgeStartupStep(out UnrealSessionInstance Returned)
		{
			Returned = null;
			switch (JudgeStartup())
			{
				case EStartupFailureAction.Relaunch:
					return EStartupStep.Relaunch;
				case EStartupFailureAction.ReturnKilledSession:
					ForgetStartupReports();
					Returned = SessionInstance;
					return EStartupStep.Return;
				case EStartupFailureAction.None:
				case EStartupFailureAction.LeaveRunning:
					break;
			}
			// A cancel during the judgement ends the launch as a cancel, not as a startup failure
			if (Globals.CancelSignalled)
			{
				ForgetStartupReports();
				ReleaseSessionDevices(true);
				return EStartupStep.Return;
			}
			return EStartupStep.Proceed;
		}

		/// <summary>
		/// Keeps the evidence of a startup hang and tears the instance down for one relaunch
		/// </summary>
		EStartupFailureAction HandleStartupFailure()
		{
			if (bRelaunchedAfterStartupFailure)
			{
				Log.Warning(KnownLogEvents.Gauntlet_TestEvent, "A role is hung in startup again after the relaunch; the test's own timeouts take over");
				return EStartupFailureAction.LeaveRunning;
			}
			bRelaunchedAfterStartupFailure = true;

			// The dump flag writes a pre-kill minidump for local Windows roles, the only callstack a hang leaves
			SessionInstance.Shutdown(true);
			bool bEvidenceKept = true;
			foreach (UnrealSessionInstance.RoleInstance Role in SessionInstance.RunningRoles.Where(R => !R.Role.InstallOnly && !R.Role.IsNullRole()))
			{
				// The relaunch cleans and rewrites the role's artifact paths, so the log and the dump move next to the Gauntlet log first
				string Label = StartupSenderIds.TryGetValue(Role.Role, out string SenderId) ? SenderId : Role.Role.RoleType.ToString();
				// A stem whose log or folder exists is taken: a save that wrote records but no log must not have another role's evidence merged into it
				string Stem = Path.Combine(Globals.LogDir, "StartupFailure_" + Label);
				for (int Postfix = 1; File.Exists(Stem + ".log") || Directory.Exists(Stem); Postfix++)
				{
					Stem = Path.Combine(Globals.LogDir, string.Format("StartupFailure_{0}_{1}", Label, Postfix));
				}
				string LogPath = Stem + ".log";
				try
				{
					// A role that crashed before the kill landed has Windows crash records too; they go under the same stem, started first so the lookups run while the log and the dump are copied, and ShutdownInstance below waits for the collection
					if (Role.AppInstance is IWithPlatformCrashRecords CrashRecordSource)
					{
						CrashRecordSource.SaveCrashRecords(Stem);
					}
					bool bSaved = Role.AppInstance.WriteOutputToFile(LogPath);
					// That dump lands under a desktop role's local artifact path; a device's artifact path is a pull the relaunch does not need
					string ArtifactPath = Role.Role.Platform.HasValue && Role.Role.Platform.Value.IsInGroup(UnrealPlatformGroup.Desktop)
						? Role.AppInstance.ArtifactPath : null;
					string CrashDir = string.IsNullOrEmpty(ArtifactPath) ? null : Path.Combine(ArtifactPath, "Crashes");
					if (CrashDir != null && Directory.Exists(CrashDir))
					{
						// Merged, not replaced: the crash records started above already live under the stem
						bSaved &= CommandUtils.MergeDirectory_NoExceptions(CrashDir, Stem, true);
					}
					if (bSaved)
					{
						Log.Info("Saved the startup evidence of {Role} under {Path}", Role.Role, Stem);
					}
					else
					{
						Log.Warning(KnownLogEvents.Gauntlet_TestEvent, "Could not save all of the startup evidence of {Role} under {Path}",
							Role.Role, Stem);
						bEvidenceKept = false;
					}
				}
				catch (Exception Ex)
				{
					Log.Warning(KnownLogEvents.Gauntlet_TestEvent, "Could not save the startup evidence of {Role}: {Message}", Role.Role, Ex.Message);
					bEvidenceKept = false;
				}
			}
			if (!bEvidenceKept)
			{
				// The killed session goes to the test, which collects the artifacts as they are
				Log.Warning(KnownLogEvents.Gauntlet_TestEvent, "The startup evidence could not all be saved, so the killed session goes to the test");
				return EStartupFailureAction.ReturnKilledSession;
			}
			ShutdownInstance();
			// RPC messages the killed roles posted must not be read as the relaunch's, which reuses their sender ids; other senders' stay
			// Queued messages carry the logical sender id, while an isolated client's config holds its scoped one
			List<RpcExecutor.GauntletRpcDelegateRegistryFilter> KilledSenders = RolesToConfigs.Values
				.Select(Config => Config.CommandLineParams.GetParamValue("rpcsenderid")?.ToString())
				.Where(Id => Id != null)
				.Select(Id => new RpcExecutor.GauntletRpcDelegateRegistryFilter(RpcExecutor.GetLogicalRpcSenderId(Id), null, null, false))
				.ToList();
			if (KilledSenders.Count > 0)
			{
				RpcExecutor.Instance.ConsumeIncomingMessagesFromAllQueues(KilledSenders, true);
			}
			Log.Warning(KnownLogEvents.Gauntlet_TestEvent, "Relaunching the session once after a startup hang");
			return EStartupFailureAction.Relaunch;
		}

		///<summary>
		/// Shuts down any running apps
		/// </summary>
		public void ShutdownInstance(bool bWaitForCrashRecords = true)
		{
			if (SessionInstance != null)
			{
				if (bWaitForCrashRecords && SessionInstance.RunningRoles != null)
				{
					// A crashed role's platform records are collected apart from the executor lock by the artifact save, which StopTest runs before the test's cleanup shuts the instance down; UAT closes its log at exit, so this is the last point a collection still running can be waited for. The finalizer has no log to keep and passes false
					foreach (IWithPlatformCrashRecords CrashRecordSource in SessionInstance.RunningRoles.Select(R => R.AppInstance).OfType<IWithPlatformCrashRecords>())
					{
						CrashRecordSource.WaitForCrashRecords();
					}
				}
				SessionInstance.Dispose();
				SessionInstance = null;
			}
		}

		/// <summary>
		/// Shuts down the current session (if any)
		/// </summary>
		/// <returns></returns>
		public void ShutdownSession(bool bReleaseDevices = false, bool bWaitForCrashRecords = true)
		{
			ShutdownInstance(bWaitForCrashRecords);

			if (!ShouldRetainDevices || bReleaseDevices)
			{
				ReleaseSessionDevices();
			}
		}

		public void ReleaseSessionDevices(bool bForce = false)
		{
			// Terminate any running apps
			if (SessionInstance != null && SessionInstance.RunningRoles != null)
			{
				foreach (UnrealSessionInstance.RoleInstance RunningRole in SessionInstance.RunningRoles)
				{
					Log.Info("Shutting down {0}", RunningRole.AppInstance.Device);
					RunningRole.AppInstance.Kill();
					RunningRole.AppInstance.Device.Disconnect();
				}
			}

			if (UnrealDeviceReservation == null)
			{
				return;
			}

			UnrealDeviceReservation.ReleaseDevices(bForce);

			RolesToDevices.Clear();
			RolesToConfigs.Clear();
			RolesToInstalls.Clear();
		}

		public void ReleaseProblemDevices()
		{
			// Terminate any running apps
			if (SessionInstance != null && SessionInstance.RunningRoles != null)
			{
				foreach (UnrealSessionInstance.RoleInstance RunningRole in SessionInstance.RunningRoles.Where(Role => Role.AppInstance != null))
				{
					Log.Info("Shutting down {0}", RunningRole.AppInstance.Device);
					RunningRole.AppInstance.Kill();
					RunningRole.AppInstance.Device.Disconnect();
				}
			}

			if (UnrealDeviceReservation == null)
			{
				return;
			}

			IEnumerable<ITargetDevice> ProblemDevices = UnrealDeviceReservation.ReleaseProblemDevices();
			IEnumerable<UnrealSessionRole> RolesToClear = RolesToDevices.Keys.Where(Role => ProblemDevices.Contains(RolesToDevices[Role]));

			Log.Info("Released problem devices...");
			foreach(UnrealSessionRole Role in RolesToClear)
			{
				Log.Info("\t {DeviceName}", RolesToDevices[Role].Name);
				RolesToDevices.Remove(Role);
				RolesToConfigs.Remove(Role);
				RolesToInstalls.Remove(Role);
			}
		}

		/// <summary>
		/// Retrieves and saves all artifacts from the provided session role. Artifacts are saved to the destination path
		/// </summary>
		/// <param name="InContext"></param>
		/// <param name="InRunningRole"></param>
		/// <param name="DestinationArtifactPath"></param>
		/// <returns></returns>
		public UnrealRoleArtifacts SaveRoleArtifacts(UnrealTestContext InContext, UnrealSessionInstance.RoleInstance InRunningRole, string DestinationArtifactPath)
		{
			string DummyOutputString = null;
			return SaveRoleArtifacts(InContext, InRunningRole, DestinationArtifactPath, ref DummyOutputString);
		}

		public UnrealRoleArtifacts SaveRoleArtifacts(UnrealTestContext InContext, UnrealSessionInstance.RoleInstance InRunningRole, string DestinationArtifactPath, ref string DirectoryToCleanUp)
		{
			DirectoryInfo SourceDirectory = new DirectoryInfo(InRunningRole.AppInstance.ArtifactPath);
			DirectoryInfo DestinationDirectory = new DirectoryInfo(DestinationArtifactPath);

			// Whether this is a Dummy, Client, Server, Editor, CookServer, etc
			string RoleName = InRunningRole.Role.IsCookOnTheFlySupportRole
				? "CookServer"
				: (InRunningRole.Role.IsDummy() ? "Dummy" : "") + InRunningRole.Role.RoleType.ToString();

			bool IsBuildMachine = CommandUtils.IsBuildMachine;

			// Copy the process output to the role's artifact directory
			string ArtifactLogFilePath = Path.GetFullPath(Path.Combine(DestinationDirectory.FullName, RoleName + "Output.log"));

			// Remember where the log belongs in the artifact tree, so reports can compute artifact-relative names
			// even when the file itself is written to the Horde log folder below.
			string ArtifactTreeLogFilePath = ArtifactLogFilePath;

			// On horde build machines, we'll instead just copy to the horde artifact folder to reduce log duplication
			if (IsBuildMachine && Horde.IsHordeJob)
			{
				// Extract the log path portion that includes the Gauntlet test name. ie: UE.BootTest(Win64_Test_Client)\Client\ClientOutput.log
				// That is to handle situation where multiple tests are run within the same Gauntlet Session and logs get overwritten.
				string LogName = ArtifactLogFilePath.Replace(Path.GetFullPath(InContext.Options.LogDir), "").TrimStart(Path.DirectorySeparatorChar);
				if (Path.IsPathFullyQualified(LogName))
				{
					// The path was expected to be relative to LogDir, however it appeared to be an absolute path.
					// So we revert to default behavior and save the log directly in UAT log folder.
					LogName = RoleName + "Output.log";
				}
				ArtifactLogFilePath = Path.GetFullPath(Path.Combine(CommandUtils.CmdEnv.LogFolder, LogName));
			}

			// The platform's crash records go beside the role log, whether or not the artifact copy or the log write below succeeds (on Horde that is the step's log folder, the one Horde publishes)
			string CrashRecordDirectory = Path.GetDirectoryName(ArtifactLogFilePath);

			// A process that dies through a fail-fast or similar writes no crash report or callstack, so save the platform's own record of the crash: started before any copy of the role's artifacts, so a copy that fails or hands its retry to the caller costs no record, and the lookups run while the copies do
			if (InRunningRole.AppInstance is IWithPlatformCrashRecords CrashRecordSource)
			{
				try
				{
					CrashRecordSource.SaveCrashRecords(CrashRecordDirectory);
				}
				catch (Exception Ex)
				{
					Log.Warning("Encountered an {Exception} when saving the platform crash records for {Role}: {Message}", Ex.GetType().Name, RoleName, Ex.Message);
				}
			}

			DestinationDirectory.Create();

			// Move over any additional artifacts that a role requested (before they are removed potentially later)
			foreach (EIntendedBaseCopyDirectory AdditionalDirectory in InRunningRole.Role.AdditionalArtifactDirectories)
			{
				Dictionary<EIntendedBaseCopyDirectory, string> PlatformMappings = InRunningRole.AppInstance.Device.GetPlatformDirectoryMappings();
				if (PlatformMappings.ContainsKey(AdditionalDirectory))
				{
					DirectoryInfo AdditionalSourceDirectory = new DirectoryInfo(PlatformMappings[AdditionalDirectory]);
					if (AdditionalSourceDirectory.Exists)
					{
						string TargetDirectory = Path.Combine(DestinationDirectory.FullName, AdditionalSourceDirectory.Name);

						try
						{
							SystemHelpers.CopyDirectory(AdditionalSourceDirectory.FullName, TargetDirectory);
						}
						catch (Exception Exception)
						{
							Log.Warning("Encountered an {Exception} when trying to copy additional artifact directory {BaseCopyDirectory}" +
								" from {AdditionalSourceDirectory} to {TargetDirectory}.",
								Exception, AdditionalDirectory, AdditionalDirectory, TargetDirectory);
						}
					}
				}
			}

			// We only want to move any other artifacts for editor data if there was a crash on a buildmachine.
			// Also, don't move artifacts in dev mode, because peoples saved data could be huuuuuuuge!
			bool IsEditorBuild = InRunningRole.Role.RoleType.UsesEditor();
			bool SkipArchivingAssets = (Globals.IsRunningDev && !InRunningRole.Role.ArchiveDevArtifacts) || (IsEditorBuild && (IsBuildMachine == false || InRunningRole.AppInstance.ExitCode == 0));
			bool bRetainArtifacts = InContext.TestParams.ParseParam("RetainDeviceArtifacts");

			// Check if we should copy artifacts
			if (!SkipArchivingAssets)
			{
				if (SourceDirectory.Exists)
				{
					// Perform the copy; the PersistentDownloadDirectory check is part of it, so a folder that cannot be read is retained and warned about like a failed copy and the role log and crash records that follow are still saved
					bool bCopying = false;
					try
					{
						// If a PersistentDownloadDirectory exists in the saved folder, delete it.
						foreach (DirectoryInfo SubDirectory in SourceDirectory.EnumerateDirectories("*", SearchOption.AllDirectories))
						{
							if (SubDirectory.Name.Equals(EIntendedBaseCopyDirectory.PersistentDownloadDir.ToString(), StringComparison.OrdinalIgnoreCase))
							{
								try
								{
									SubDirectory.Delete(true);
								}
								catch (Exception Exception)
								{
									Log.Info("Encountered a {Exception} when attempting to delete PersistentDownloadDirectory {Directory}. The PDD will be present in artifacts", Exception, SubDirectory);
								}
								break;
							}
						}

						bCopying = true;
						// Save screenshots and create an animated WebP when not running a server
						if (!InRunningRole.Role.RoleType.IsServer())
						{
							SaveScreenshots(RoleName, SourceDirectory.FullName, DestinationDirectory.FullName, InRunningRole.Role.CompressScreenshots, InRunningRole.Role.CreateAnimatedWebPFromScreenshots);
						}
						
						// Copy remaining artifacts
						SystemHelpers.CopyDirectory(SourceDirectory.FullName, DestinationDirectory.FullName, SystemHelpers.CopyOptions.Default, TruncateLongPathFilter);
					}
					// The retry signal, a Windows IO error, goes on to the caller's reboot and retry as it did when the PersistentDownloadDirectory check stood outside this try; from the copy it is handled here, as before
					catch (Exception Exception) when (bCopying || !Exception.Message.Contains("A retry should be performed"))
					{
						bRetainArtifacts = true;
						Log.Warning("Encountered an {Exception} when copying saved artifacts from {SourceDirectory} to {DestinationDirectory}. " +
							"Artifacts will not be saved locally, but the source artifacts will not be deleted.", Exception, SourceDirectory, DestinationDirectory);
					}
				}
				else
				{
					Log.Info("Unable to find source artifact directory {SourceDirectory}", SourceDirectory.FullName);
				}
			}
			else
			{
				if (IsEditorBuild)
				{
					Log.Info("Skipping archival of assets for editor {Role}", RoleName);
				}
				else if (Globals.IsRunningDev)
				{
					Log.Info("Skipping archival of assets for dev build");
				}
			}

			// Now write the role's log file
			try
			{
				string TargetDirectry = Path.GetDirectoryName(ArtifactLogFilePath);
				if (!CommandUtils.DirectoryExists(TargetDirectry))
				{
					CommandUtils.CreateDirectory(TargetDirectry);
				}

				if (!InRunningRole.AppInstance.WriteOutputToFile(ArtifactLogFilePath))
				{
					ArtifactLogFilePath = string.Empty;
				}
				else
				{
					Log.Info($"Wrote {RoleName} Log to {ArtifactLogFilePath}");
				}
			}
			catch (Exception Ex)
			{
				string Message = "Encountered an {0} when attempting to write the {1} process log. The log will not be present in the artifacts.\n {2}";
				Log.Warning(Message, Ex.GetType().Name, RoleName, Ex.Message);
				ArtifactLogFilePath = string.Empty;
			}

			// By default we delete the source artifacts, but we keep them if requested
			// we also want to do this after the AppInstance has the chance to look at
			// the role's log file to ensure it gets to look at the full log before we 
			// delete this path.
			if (SkipArchivingAssets && !bRetainArtifacts && SourceDirectory.Exists)
			{
				if (DirectoryToCleanUp != null)
				{
					DirectoryToCleanUp = SourceDirectory.FullName;
				}
				else
				{
					// Account for any read-only files.
					void SetAttributesNormal(DirectoryInfo Directory)
					{
						foreach (FileInfo File in Directory.GetFiles())
						{
							File.Attributes = FileAttributes.Normal;
						}
						foreach (DirectoryInfo SubDirectory in Directory.GetDirectories())
						{
							SetAttributesNormal(SubDirectory);
						}
					}
					;
					try
					{
						SetAttributesNormal(SourceDirectory);
					}
					catch
					{
						Log.Info("Could not remove the read-only attribute from {SourceDirectory}.", SourceDirectory);
					}
					try
					{
						SourceDirectory.Delete(true);
					}
					catch (Exception Exception)
					{
						Log.Info("Encountered an exception when deleting source artifacts at {SourceDirectory}. Artifacts will remain on the device.\n\tError message: {Exception}", SourceDirectory, Exception.Message);
					}
				}
			}

			// TODO REMOVEME- this should go elsewhere, likely a utile that can be called or inserted by relevant test nodes.
			SavePSOs(InContext, InRunningRole, DestinationDirectory.FullName);
			// END REMOVEME

			// Save the Artifact filepath
			return new UnrealRoleArtifacts(InRunningRole.Role, InRunningRole.AppInstance, DestinationDirectory.FullName, ArtifactLogFilePath, ArtifactTreeLogFilePath);
		}

		/// <summary>
		/// Saves all artifacts from the provided session to the specified output path.
		/// </summary>
		/// <param name="Context"></param>
		/// <param name="TestInstance"></param>
		/// <param name="OutputPath"></param>
		/// <returns></returns>
		public IEnumerable<UnrealRoleArtifacts> SaveRoleArtifacts(UnrealTestContext Context, UnrealSessionInstance TestInstance, string OutputPath)
		{
			int DummyClientCount = 0;
			Dictionary<UnrealTargetRole, int> RoleCounts = new Dictionary<UnrealTargetRole, int>();
			List<UnrealRoleArtifacts> AllArtifacts = new List<UnrealRoleArtifacts>();

			HashSet<string> DirectoriesToDelete = new();
			foreach (UnrealSessionInstance.RoleInstance App in TestInstance.RunningRoles)
			{
				string RoleName = App.Role.IsCookOnTheFlySupportRole
					? "CookServer"
					: (App.Role.IsDummy() ? "Dummy" : "") + App.Role.RoleType.ToString();
				string FolderName = RoleName;

				int RoleCount = 1;

				if (App.Role.IsDummy())
				{
					DummyClientCount++;
					RoleCount = DummyClientCount;
				}
				else
				{
					if (!RoleCounts.ContainsKey(App.Role.RoleType))
					{
						RoleCounts.Add(App.Role.RoleType, 1);
					}
					else
					{
						RoleCounts[App.Role.RoleType]++;
					}

					RoleCount = RoleCounts[App.Role.RoleType];
				}

				if (RoleCount > 1)
				{
					FolderName += string.Format("_{0:00}", RoleCount);
				}

				string DestPath = Path.Combine(OutputPath, FolderName);

				if (!App.Role.IsNullRole() && !App.Role.InstallOnly)
				{
					Log.VeryVerbose("Calling SaveRoleArtifacts, Role: {0}  Artifact Path: {1}", App.ToString(), App.AppInstance.ArtifactPath);
					UnrealRoleArtifacts Artifacts = null;
					ITargetDevice device = App.AppInstance.Device;
					IDeviceUsageReporter.RecordStart(device.Name, device.Platform, IDeviceUsageReporter.EventType.SavingArtifacts);
					try
					{
						string DirectoryToDelete = "";
						Artifacts = SaveRoleArtifacts(Context, App, DestPath, ref DirectoryToDelete);
						if (!string.IsNullOrEmpty(DirectoryToDelete))
						{
							DirectoriesToDelete.Add(DirectoryToDelete);
						}

					}
					catch (Exception SaveArtifactsException)
					{
						// Caught an exception -> report failure
						IDeviceUsageReporter.RecordEnd(device.Name, device.Platform, IDeviceUsageReporter.EventType.SavingArtifacts, IDeviceUsageReporter.EventState.Failure);

						// Retry once only, after rebooting device, if artifacts couldn't be saved.
						if (SaveArtifactsException.Message.Contains("A retry should be performed"))
						{
							Log.Info("Rebooting device and retrying save role artifacts once.");
							App.AppInstance.Device.Reboot();
							string DirectoryToDelete = "";
							Artifacts = SaveRoleArtifacts(Context, App, DestPath);
							if (!string.IsNullOrEmpty(DirectoryToDelete))
							{
								DirectoriesToDelete.Add(DirectoryToDelete);
							}
						}
						else
						{
							// Pass exception to the surrounding try/catch in UnrealTestNode while preserving the original callstack
							throw;
						}
					}
					// Did not catch -> successful reporting
					IDeviceUsageReporter.RecordEnd(device.Name, device.Platform, IDeviceUsageReporter.EventType.SavingArtifacts, IDeviceUsageReporter.EventState.Success);

					if (Artifacts != null)
					{
						AllArtifacts.Add(Artifacts);
					}
				}
				else
				{
					Log.Verbose("Skipping SaveRoleArtifacts for Null Role: {0}", App.ToString());
				}
			}

			// Account for any read-only files.
			void SetAttributesNormal(DirectoryInfo Directory)
			{
				foreach (FileInfo File in Directory.GetFiles())
				{
					File.Attributes = FileAttributes.Normal;
				}
				foreach (DirectoryInfo SubDirectory in Directory.GetDirectories())
				{
					SetAttributesNormal(SubDirectory);
				}
			}

			foreach (string DirectoryToDelete in DirectoriesToDelete)
			{
				DirectoryInfo Directory = new DirectoryInfo(DirectoryToDelete);
				try
				{
					SetAttributesNormal(Directory);
				}
				catch
				{
					Log.Info("Could not remove the read-only attribute from {SourceDirectory}.", Directory);
				}
				try
				{
					Directory.Delete(true);
				}
				catch (Exception Exception)
				{
					Log.Info("Encountered an exception when deleting source artifacts at {SourceDirectory}. Artifacts will remain on the device.\n\tError message: {Exception}", Directory, Exception.Message);
				}
			}


			return AllArtifacts;
		}

		private UnrealSessionInstance Legacy_LaunchSession()
		{
			SessionInstance = null;

			// The number of retries when launching session to avoid an endless loop if package can't be installed, network timeouts, etc
			int SessionRetries = 2;

			// Tracks whether InstallApplication itself (not CleanArtifacts) ever threw, across all attempts/retries, so the terminal report below can be scoped to genuine install failures.
			bool AnyInstallCallFailed = false;

			// tries to find devices and launch our session. Will loop until we succeed, we run out of devices/retries, or
			// something fatal occurs..
			while (SessionInstance == null && Globals.CancelSignalled == false)
			{
				int ReservationRetries = 5;
				int ReservationRetryWait = 120;

				IEnumerable<UnrealSessionRole> RolesNeedingDevices = SessionRoles.Where(R => R.IsNullRole() == false);

				while (UnrealDeviceReservation.ReservedDevices.Count() < RolesNeedingDevices.Count())
				{
					// get devices
					TryReserveDevices();

					if (Globals.CancelSignalled)
					{
						break;
					}

					// if we failed to get enough devices, show a message and wait
					if (UnrealDeviceReservation.ReservedDevices.Count() != SessionRoles.Count())
					{
						if (ReservationRetries == 0)
						{
							throw new AutomationException("Unable to acquire all devices for test.");
						}
						Log.Info("\nUnable to find enough device(s). Waiting {0} secs (retries left={1})\n", ReservationRetryWait, --ReservationRetries);
						Thread.Sleep(ReservationRetryWait * 1000);
					}
				}

				if (Globals.CancelSignalled)
				{
					return null;
				}

				Dictionary<IAppInstall, UnrealSessionRole> InstallsToRoles = new Dictionary<IAppInstall, UnrealSessionRole>();
				Dictionary<IAppInstall, UnrealAppConfig> InstallsToConfig = new Dictionary<IAppInstall, UnrealAppConfig>();

				// create a copy of our list
				IEnumerable<ITargetDevice> DevicesToInstallOn = UnrealDeviceReservation.ReservedDevices.ToArray();

				bool InstallSuccess = true;

				// sort by constraints, so that we pick constrained devices first
				List<UnrealSessionRole> SortedRoles = SessionRoles.OrderBy(R => R.Constraint.IsIdentity() ? 1 : 0).ToList();

				// first install all roles on these devices
				foreach (UnrealSessionRole Role in SortedRoles)
				{
					ITargetDevice Device = null;

					if (Role.IsNullRole() == false)
					{
						Device = DevicesToInstallOn.Where(D => D.IsConnected && D.Platform == Role.Platform
															&& (Role.Constraint.IsIdentity() || DevicePool.Instance.GetConstraint(D) == Role.Constraint)).First();

						DevicesToInstallOn = DevicesToInstallOn.Where(D => D != Device);
					}
					else
					{
						Device = new TargetDeviceNull(string.Format("Null{0}", Role.RoleType));
					}

					Role.PreConfigureDevice?.Invoke(Device, Role);

					IEnumerable<UnrealSessionRole> OtherRoles = SortedRoles.Where(R => R != Role);

					// create a config from the build source (this also applies the role options)
					UnrealAppConfig AppConfig = BuildSource.CreateConfiguration(Role, OtherRoles);

					// todo - should this be elsewhere?
					AppConfig.Sandbox = Sandbox;

					IAppInstall Install = null;
					if (RolesToInstalls == null || !RolesToInstalls.ContainsKey(Role) || ReinstallPerPass)
					{
						// Tag the device for report result
						if (BuildHostPlatform.Current.Platform != Device.Platform)
						{
							AppConfig.CommandLineParams.Add("DeviceTag", Device.Name);
						}

						IDeviceUsageReporter.RecordStart(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Device, IDeviceUsageReporter.EventState.Success);
						IDeviceUsageReporter.RecordStart(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Install, IDeviceUsageReporter.EventState.Success, BuildSource.BuildName);
						bool ReachedInstallCall = false;
						try
						{
							// Make sure the artifact paths are clean before installation
							if(!Role.SkipCleanDeviceArtifacts)
							{
                                Device.CleanArtifacts(AppConfig);
                            }

							ReachedInstallCall = true;
							Install = Device.InstallApplication(AppConfig);
							IDeviceUsageReporter.RecordEnd(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Install, IDeviceUsageReporter.EventState.Success);
						}
						catch (Exception Ex)
						{
							InstallSuccess = false;
							AnyInstallCallFailed |= ReachedInstallCall;
							string ErrorMessage = string.Format("Encountered error setting up device {0} for role {1}. {2}", Device, Role, Ex);
							if (ErrorMessage.Contains("not enough space") && Device.Platform == BuildHostPlatform.Current.Platform)
							{
								Horde.ReportInvalidatingIssue(Horde.GauntletHordeStepMessage.NotEnoughDriveSpace, ErrorMessage);
								Log.Error(ErrorMessage);
								// If on desktop platform, we are not retrying.
								// It is unlikely that space is going to be made and InstallBuildParallel has marked the build path as problematic.
								SessionRetries = 0;
								break;
							}

							// Warn, ignore the device, and do not continue
							if (Ex is DeviceException)
							{
								// A transfer that ran out of budget is a slow link, not a faulty device: skip it for this session, but leave it in the shared pool rather than blackholing it for every other job (UE-395476).
								UnrealDeviceReservation.MarkProblemDevice(Device, ErrorMessage, bReportToService: Ex is not DeviceTransferTimeoutException);
							}
							else
							{
								Log.Warning(KnownLogEvents.Gauntlet_DeviceEvent, ErrorMessage);
							}

							IDeviceUsageReporter.RecordEnd(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Install, IDeviceUsageReporter.EventState.Failure);
							break;
						}


						if (Globals.CancelSignalled)
						{
							break;
						}

						// Device has app installed, give role a chance to configure device
						Role.ConfigureDevice?.Invoke(Device);

						InstallsToRoles[Install] = Role;
						InstallsToConfig[Install] = AppConfig;

						if (ReinstallPerPass)
						{
							RolesToInstalls[Role] = Install;
						}
					}
					else
					{
						Install = RolesToInstalls[Role];
						InstallsToRoles[Install] = Role;
						InstallsToConfig[Install] = AppConfig;
						Log.Info("Using previous install of {0} on {1}", Install.Name, Install.Device.Name);
					}
				}

				if (InstallSuccess == false)
				{
					ReleaseSessionDevices(true);

					if (SessionRetries == 0)
					{
						// Reported ahead of the generic FailedToStart fallback in TestExecutor - UpdateStepMessage is first-wins. Only once retries (and so the chance of a flaky attempt recovering) are exhausted, and only when an InstallApplication call itself failed (not just artifact cleanup), do we attribute this to a genuine install failure (e.g. adb timeout, CoreDeviceError) rather than the prior generic/mislabeled report.
						Horde.ReportInvalidatingIssue(AnyInstallCallFailed ? Horde.GauntletHordeStepMessage.InstallationFailed : Horde.GauntletHordeStepMessage.InvalidPerfSpec, "Unable to install application for session.");
						throw new AutomationException("Unable to install application for session.");
					}

					Log.Info("\nUnable to install application for session (retries left={0})\n", --SessionRetries);
				}

				if (InstallSuccess && Globals.CancelSignalled == false)
				{
					List<UnrealSessionInstance.RoleInstance> AllRoles = new List<UnrealSessionInstance.RoleInstance>();
					Dictionary<UnrealSessionInstance.RoleInstance, IAppInstall> DeferredRoleToAppInstall = new Dictionary<UnrealSessionInstance.RoleInstance, IAppInstall>();

					// Now try to run all installs on their devices
					foreach (var InstallRoleKV in InstallsToRoles)
					{
						IAppInstall CurrentInstall = InstallRoleKV.Key;
						if (InstallRoleKV.Value.InstallOnly)
						{
							AllRoles.Add(new UnrealSessionInstance.RoleInstance(InstallRoleKV.Value, null));
							continue;
						}
						if (InstallRoleKV.Value.DeferredLaunch)
						{
							UnrealSessionInstance.RoleInstance DeferredRoleInstance = new UnrealSessionInstance.RoleInstance(InstallRoleKV.Value, null);

							DeferredRoleToAppInstall.Add(DeferredRoleInstance, CurrentInstall);
							AllRoles.Add(DeferredRoleInstance);
							continue;
						}
						bool Success = false;

						try
						{
							Log.Info("Starting {0} on {1}", InstallRoleKV.Value, CurrentInstall.Device);
							IAppInstance Instance = CurrentInstall.Run();
							IDeviceUsageReporter.RecordStart(Instance.Device.Name, Instance.Device.Platform, IDeviceUsageReporter.EventType.Test);

							if (Instance != null || Globals.CancelSignalled)
							{
								AllRoles.Add(new UnrealSessionInstance.RoleInstance(InstallRoleKV.Value, Instance));
							}

							Success = true;
						}
						catch (DeviceException Ex)
						{
							// mark that device as a problem
							Log.Info(KnownLogEvents.Gauntlet_DeviceEvent, "Failed to start build on {DeviceName}. Marking as problem device and retrying with new set", CurrentInstall.Device.Name);
							UnrealDeviceReservation.MarkProblemDevice(CurrentInstall.Device, $"Device threw an exception during launch.\nException={Ex.Message}");
							Success = false;
						}

						if (Success == false)
						{
							// terminate anything that's running
							foreach (UnrealSessionInstance.RoleInstance RunningRole in AllRoles.Where(X => X.AppInstance != null))
							{
								Log.Info("Shutting down {DeviceName}", RunningRole.AppInstance.Device.Name);
								RunningRole.AppInstance.Kill();
								RunningRole.AppInstance.Device.Disconnect();
							}

							ReleaseSessionDevices(true);

							if (SessionRetries == 0)
							{
								throw new AutomationException("Unable to start application for session, see log for details.");
							}

							Log.Info("\nUnable to start application for session (retries left={0})\n", --SessionRetries);

							break; // do not continue loop
						}
					}

					if (AllRoles.Count() == SessionRoles.Count())
					{
						SessionInstance = new UnrealSessionInstance(AllRoles.ToArray(), DeferredRoleToAppInstall);
					}
				}
			}

			if (SessionInstance != null && BuildSource.IsCookOnTheFly)
			{
				if (!WaitForCookServerAndLaunchDeferredRoles())
				{
					ShutdownInstance();
					ReleaseSessionDevices(true);
					throw new AutomationException("Cook-on-the-fly server failed to become ready. See the CookServer log in the test artifacts.");
				}
			}

			return SessionInstance;
		}

		/// <summary>
		/// Returns true if the number of reserved devices matches the number on non-null session roles
		/// </summary>
		private bool HasAcquiredDevices()
		{
			IEnumerable<UnrealSessionRole> RolesThatRequireDevice = SessionRoles.Where(Role => !Role.IsNullRole());
			return UnrealDeviceReservation != null
				&& UnrealDeviceReservation.ReservedDevices != null
				&& UnrealDeviceReservation.ReservedDevices.Count() == RolesThatRequireDevice.Count();
		}

		/// <summary>
		/// Returns true if the provided session role has not yet been assigned a device
		/// </summary>
		private bool RoleNeedsDevice(UnrealSessionRole Role)
		{
			return !(RolesToDevices.ContainsKey(Role) && RolesToDevices[Role] != null);
		}

		/// <summary>
		/// Returns true if the provided session role has not yet had an install performed on it's assigned device
		/// </summary>
		private bool RoleNeedsInstall(UnrealSessionRole Role)
		{
			return ReinstallPerPass
				|| !(RolesToConfigs.ContainsKey(Role) && RolesToConfigs[Role] != null)
				|| !(RolesToInstalls.ContainsKey(Role) && RolesToInstalls[Role] != null);
		}

		/// <summary>
		/// Returns true if the provided target device matches the constraint requested by the session role
		/// </summary>
		private bool DeviceMatchesRoleConstraint(UnrealSessionRole Role, ITargetDevice Device)
		{
			bool bRoleMatchesConstraint = Role.Constraint.Equals(DevicePool.Instance.GetConstraint(Device));

			return Device.IsConnected
				&& Device.Platform == Role.Platform
				&& Role.Constraint.IsIdentity() || bRoleMatchesConstraint;
		}

		/// <summary>
		/// From the existing reserved device pool, assign each role a device that matches it's requested constraint
		/// This will cache a map of each role and the target device it's using in this UnrealSession
		/// </summary>
		private bool TryAssignDevicesToRoles()
		{
			// Order by constraint. This ensures roles with constraints have their devices selected first.
			IEnumerable<UnrealSessionRole> RolesSortedByConstraint = SessionRoles.OrderBy(R => R.Constraint.IsIdentity() ? 1 : 0);
			IEnumerable<ITargetDevice> ReservedDevices = UnrealDeviceReservation.ReservedDevices;

			foreach (UnrealSessionRole Role in RolesSortedByConstraint)
			{
				if (RoleNeedsDevice(Role))
				{
					ITargetDevice DeviceToAssign = null;

					if (Role.IsNullRole())
					{
						DeviceToAssign = new TargetDeviceNull($"Null{Role.RoleType}");
					}
					else
					{
						try
						{
							DeviceToAssign = ReservedDevices.Where(Device => DeviceMatchesRoleConstraint(Role, Device)).First();
							IDeviceUsageReporter.RecordStart(DeviceToAssign.Name, DeviceToAssign.Platform, IDeviceUsageReporter.EventType.Device, IDeviceUsageReporter.EventState.Success);
						}
						catch (Exception Ex)
						{
							Log.Warning("Failed to assign a reserved device to role {Role}. " +
								"This usually means devices were unexpectedly released mid session\n{Exception}", Role, Ex);
							return false;
						}
					}

					RolesToDevices.Add(Role, DeviceToAssign);
					ReservedDevices = ReservedDevices.Except(Enumerable.Repeat(DeviceToAssign, 1));
				}
			}

			return true;
		}

		/// <summary>
		/// Prepares each device for launch by performing the following
		///		- Install builds
		///		- Clean up old artifacts
		///		- Copy additional files requested by a test
		///		- Specific role configurations
		///	This will create and cache both an UnrealAppConfig and an IAppInstall for future reference
		/// </summary>
		private void ReadyDevicesForSession()
		{
			foreach(UnrealSessionRole Role in SessionRoles)
			{
				UnrealAppConfig AppConfig = null;
				ITargetDevice Device = RolesToDevices[Role];

				if (Globals.CancelSignalled)
				{
					return;
				}

				ReachedDeviceInstallCall = false;
				try
				{
					if (RoleNeedsInstall(Role))
					{
						RolesToConfigs.Remove(Role);
						RolesToInstalls.Remove(Role);

						Role.PreConfigureDevice?.Invoke(Device, Role);

						// Create the app config
						IEnumerable<UnrealSessionRole> OtherRoles = SessionRoles.Where(Other => Other != Role);
						AppConfig = BuildSource.CreateConfiguration(Role, OtherRoles);
						AppConfig.Sandbox = Sandbox;
						AppConfig.CommandLineParams.AddUnique("DeviceTag", Device.Name);
						ConfigureStartupReporting(Role, AppConfig);
						RolesToConfigs.Add(Role, AppConfig);

						if (DLCRequest.InstallOnlyDLC && AppConfig.FullClean)
						{
							throw new AutomationException("-InstallDLCOnly requires the build to already be installed on {0}, but a full clean has been requested. No base build will be installed.", Device.Name);
						}

						if (AppConfig.FullClean)
						{
							Log.Info("Fully cleaning device before install...");
							Device.FullClean();
						}

						if (!Role.SkipCleanDeviceArtifacts)
						{
							Device.CleanArtifacts(AppConfig);
						}

						if (DLCRequest.InstallOnlyDLC)
						{
							if (AppConfig.RequestedDLC.Any())
							{
								Log.Info("Installing DLC {DLCNames} to {DeviceName}, skipping the build install due to InstallDLCOnly", string.Join(", ", AppConfig.RequestedDLC), Device.Name);
								ReachedDeviceInstallCall = true;
								Device.InstallDLC(AppConfig);
								ReachedDeviceInstallCall = false;
							}
							else
							{
								Log.Info("Skipping install for {0}, InstallDLCOnly was set but no DLC was requested for this role.", Role);
							}
						}
						else if (AppConfig.SkipInstall)
						{
							Log.Info("Skipping install due to SkipInstall");
						}
						else if (AppConfig.Build == null)
						{
							Log.Info("Skipping install for {0}, no build was found for this role.", Role);
						}
						else
						{
							// Telemetry
							DateTimeStopwatch Stopwatch = DateTimeStopwatch.Start();
							Log.Info("Installing {BuildName} of type {BuildType} to {DeviceName}...", BuildSource.BuildName, AppConfig.Build.GetType().Name, Device.Name);
							IDeviceUsageReporter.RecordStart(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Install, IDeviceUsageReporter.EventState.Success, BuildSource.BuildName);

							try
							{
								ReachedDeviceInstallCall = true;
								Device.InstallBuild(AppConfig);
								ReachedDeviceInstallCall = false;
								IDeviceUsageReporter.RecordEnd(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Install, IDeviceUsageReporter.EventState.Success);
								Log.Info("Installation completed in {InstallTime}", GetInstallTime(Stopwatch.ElapsedTime));
							}
							catch
							{
								IDeviceUsageReporter.RecordEnd(Device.Name, Device.Platform, IDeviceUsageReporter.EventType.Install, IDeviceUsageReporter.EventState.Failure);
								throw;
							}
						}

						IAppInstall Install = Device.CreateAppInstall(AppConfig);
						RolesToInstalls.Add(Role, Install);
					}
					else
					{
						AppConfig = RolesToConfigs[Role];
                        if (!Role.SkipCleanDeviceArtifacts)
                        {
                            Device.CleanArtifacts(AppConfig);

							// A relocated artifact path leaves the cached install's command line pointing at the old one
							if (Device.LastCleanRelocatedArtifactPaths)
							{
								Log.Info("Recreating install for {Role}, its artifact paths were relocated during clean.", Role);
								RolesToInstalls[Role] = Device.CreateAppInstall(AppConfig);
							}
                        }
                    }

					if (RolesToConfigs[Role].Build != null && RolesToConfigs[Role].Build.SupportsAdditionalFileCopy)
					{
						Device.CopyAdditionalFiles(RolesToConfigs[Role].FilesToCopy);
					}

					Role.ConfigureDevice?.Invoke(Device);
				}
				catch(Exception Ex)
				{
					string Message = $"Encountered {Ex.GetType()} when creating installation.\n{Ex.Message}";

					bool IsHostPlatform = Device.Platform == BuildHostPlatform.Current.Platform;
					EventId EventType = IsHostPlatform ? KnownLogEvents.Gauntlet : KnownLogEvents.Gauntlet_DeviceEvent;

					if (IsOutOfSpaceException(Ex) && IsHostPlatform)
					{
						// If on desktop platform, we are not retrying.
						// It is unlikely that space is going to be made and InstallBuildParallel has marked the build path as problematic.

						Horde.ReportInvalidatingIssue(Horde.GauntletHordeStepMessage.NotEnoughDriveSpace, Message);
						Log.Error(EventType, Message);
						throw;
					}
					else if (IsOverlayException(Ex))
					{
						// Errors with Overlay executables are caused by missing files or improper setup, inform user and exit early

						Horde.ReportInvalidatingIssue(Horde.GauntletHordeStepMessage.OverlayException, Message);
						Log.Error(EventType, "Device {DeviceName} {Message}", Device.Name, Message);
						throw;
					}
					else if (Ex is DeviceException && !IsHostPlatform)
					{
						// See the install path above: a transfer that ran out of budget says nothing about device health.
						UnrealDeviceReservation.MarkProblemDevice(Device, Message, bReportToService: Ex is not DeviceTransferTimeoutException);
					}
					else if (Ex is DLCRequestException)
					{
						Log.Error(EventType, Message);
					}
					else
					{
						Log.Warning(EventType, Message);
					}
					throw; // Can consider not throwing here - this would let every device complete setup before releasing the problem devices
				}
			}
		}

		/// <summary>
		/// Launches the Unreal Engine processes for each role requested by this session.
		/// Roles marked InstallOnly will not have a process launched.
		/// Roles marked DeferredLaunch will not have a process launched.
		/// Deferred roles can be launched at anytime (usually in TickTest()) by calling UnrealSessionInstance.LaunchDeferredRole
		/// </summary>
		private UnrealSessionInstance LaunchProcesses()
		{
			List<UnrealSessionInstance.RoleInstance> RoleInstances = new();
			Dictionary<UnrealSessionInstance.RoleInstance, IAppInstall> DeferredRolesToInstalls = new();

			foreach (KeyValuePair<UnrealSessionRole, IAppInstall> RoleInstall in RolesToInstalls)
			{
				UnrealSessionRole Role = RoleInstall.Key;
				IAppInstall Install = RoleInstall.Value;
				UnrealAppConfig Config = RolesToConfigs[Role];

				// InstallOnly roles don't execute a process
				if (Role.InstallOnly)
				{
					RoleInstances.Add(new UnrealSessionInstance.RoleInstance(Role, null));
					continue;
				}

				try
				{
					if (Install == null)
					{
						throw new AutomationException("No install was created for role {0} on {1}, so there is nothing to launch.", Role, RolesToDevices[Role].Name);
					}

					// DeferredLaunch roles don't immediately execute a process. We cache deferred roles so users can launch the process at the desired time.
					if (Role.DeferredLaunch)
					{
						UnrealSessionInstance.RoleInstance DeferredRoleInstance = new(Role, null);
						RoleInstances.Add(DeferredRoleInstance);
						DeferredRolesToInstalls.Add(DeferredRoleInstance, Install);
						continue;
					}

					Log.Info("Launching {Install} on {DeviceName}", Install, RolesToDevices[Role].Name);
					IAppInstance AppInstance = Install.Run();

					if (AppInstance == null)
					{
						throw new AutomationException("Failed to create an IAppInstance after attempting Run() on {0}", Install);
					}
					else
					{
						RoleInstances.Add(new UnrealSessionInstance.RoleInstance(Role, AppInstance));
					}
				}
				catch(Exception Ex)
				{
					// Kill any processes that were started
					foreach (UnrealSessionInstance.RoleInstance Instance in RoleInstances.Where(Role => Role.AppInstance != null))
					{
						Log.Info("Shutting down {AppInstance}", Instance.AppInstance);
						Instance.AppInstance.Kill();
					}

					string WarningMessage = $"Encountered exception when attempting to run install: {Ex}";
					if (Ex is DeviceException)
					{
						UnrealDeviceReservation.MarkProblemDevice(Install.Device, WarningMessage);
					}
					else
					{
						Log.Warning(WarningMessage);
					}
					throw;
				}
			}

			return new UnrealSessionInstance(RoleInstances.ToArray(), DeferredRolesToInstalls);
		}

		private void SaveScreenshots(string RoleName, string SourceDirectory, string DestinationDirectory, bool bCompressImages, bool bCreateAnimation)
		{
			try
			{
				string ScreenshotPath = PathUtils.FindRelevantPath(BasePath: SourceDirectory, "Screenshots");

				if (string.IsNullOrEmpty(ScreenshotPath) || !Directory.Exists(ScreenshotPath))
				{
					Log.Verbose("Could not locate Screenshots subdirectory in artifact path {ArtifactPath}. Skipping animated WebP creation", SourceDirectory);
					return;
				}

				// Image transformation relies on the image being directly on the host PC
				// This means it can't be on a remote device, or in a network storage.
				// The screenshots directory will be copied to a temp directory for the transformations, and then moved to the final artifact destination.
				DirectoryInfo ScreenshotDirectory = new(ScreenshotPath);
				DirectoryInfo ImageStage = new(Path.Combine(Path.GetTempPath(), "ImageStage", RoleName));
				if (ImageStage.Exists)
				{
					ImageStage.Delete(true);
				}

				// Copy the images to a the staging directory
				SystemHelpers.CopyDirectory(ScreenshotPath, ImageStage.FullName, SystemHelpers.CopyOptions.Mirror);

				// Creates an enumerable containing both the root directory and any sub directories
				IEnumerable<DirectoryInfo> ImageDirectories = ImageStage
					.EnumerateDirectories()
					.Concat(Enumerable.Repeat(ImageStage, 1));

				// Compress the images and convert them to an animated WebP
				foreach (DirectoryInfo ImageDirectory in ImageDirectories)
				{
					FileInfo[] Files = ImageDirectory.GetFiles();
					if (Files.Any())
					{
						if (bCompressImages)
						{
							Image.ConvertImages(ImageDirectory.FullName, ImageDirectory.FullName, "jpg", true);
						}

						string AnimationPath = GenerateNotTakenFilePath(Path.Combine(DestinationDirectory, RoleName + "Test.webp"));
						if (bCreateAnimation)
						{
							if (Image.SaveImagesAsAnimatedWebP(ImageDirectory.FullName, AnimationPath))
							{
								Log.Info("Saved animated WebP to {0}", AnimationPath);
							}
						}
					}
				}

				// Now, copy the compressed images in the temp staged directory to the desired artifact destination
				string RelativeScreenshotDirectory = ScreenshotPath.Replace(SourceDirectory, string.Empty).Trim('\\').Trim('/');
				string ScreenshotDestination = Path.Combine(DestinationDirectory, RelativeScreenshotDirectory);
				SystemHelpers.CopyDirectory(ImageStage.FullName, ScreenshotDestination, SystemHelpers.CopyOptions.Mirror);

				// Delete the source screenshot directory so they aren't duplicated in the following artifact copy
				ScreenshotDirectory.Delete(true);
				ImageStage.Delete(true);
			}
			catch (Exception Ex)
			{
				Log.Info("Failed to compress and animate screenshots! {0}", Ex.Message);
			}
		}

		private void SavePSOs(UnrealTestContext InContext, UnrealSessionInstance.RoleInstance InRunningRole, string DestSavedDir)
		{
			if (InRunningRole.Role.RoleType.IsServer())
			{
				return;
			}

			if (!InContext.Options.LogPSO)
			{
				return;
			}

			if (!Directory.Exists(DestSavedDir))
			{
				try
				{
					Directory.CreateDirectory(DestSavedDir);
				}
				catch (Exception Ex)
				{
					Log.Info($"Archive path '{DestSavedDir}' was not found!\n{Ex.Message}");
					return;
				}
			}

			// Copy over PSOs
			try
			{
				foreach (string ThisFile in CommandUtils.FindFiles_NoExceptions(true, "*.rec.upipelinecache", true, DestSavedDir))
				{
					bool Copied = false;
					string JustFile = Path.GetFileName(ThisFile);
					if (!JustFile.StartsWith("++"))
					{
						continue;
					}

					string[] Parts = JustFile.Split(new Char[] { '+', '-' }).Where(A => A != "").ToArray();
					if (Parts.Count() >= 2)
					{
						string ProjectName = Parts[0].ToString();
						string BuildRoot = CommandUtils.CombinePaths(CommandUtils.RootBuildStorageDirectory());

						string SrcBuildPath = CommandUtils.CombinePaths(BuildRoot, ProjectName);
						string SrcBuildPath2 = CommandUtils.CombinePaths(BuildRoot, ProjectName.Replace("Game", "").Replace("game", ""));

						if (!CommandUtils.DirectoryExists(SrcBuildPath))
						{
							SrcBuildPath = SrcBuildPath2;
						}
						if (CommandUtils.DirectoryExists(SrcBuildPath))
						{
							var JustBuildFolder = JustFile.Replace("-" + Parts.Last(), "");

							string PlatformStr = InRunningRole.Role.Platform.ToString();
							string SrcCLMetaPath = CommandUtils.CombinePaths(SrcBuildPath, JustBuildFolder, PlatformStr, "MetaData");
							if (CommandUtils.DirectoryExists(SrcCLMetaPath))
							{
								string SrcCLMetaPathCollected = CommandUtils.CombinePaths(SrcCLMetaPath, "CollectedPSOs");
								if (!CommandUtils.DirectoryExists(SrcCLMetaPathCollected))
								{
									Log.Info("Creating Directory {0}", SrcCLMetaPathCollected);
									CommandUtils.CreateDirectory(SrcCLMetaPathCollected);
								}
								if (CommandUtils.DirectoryExists(SrcCLMetaPathCollected))
								{
									string DestFile = CommandUtils.CombinePaths(SrcCLMetaPathCollected, JustFile);
									CommandUtils.CopyFile_NoExceptions(ThisFile, DestFile, true);
									if (CommandUtils.FileExists(true, DestFile))
									{
										Log.Info("Deleting local file, copied to {0}", DestFile);
										CommandUtils.DeleteFile_NoExceptions(ThisFile, true);
										Copied = true;
									}
								}
							}
						}
					}
					if (!Copied)
					{
						Log.Warning("Could not find anywhere to put this file {0}", JustFile);
					}
				}
			}
			catch (Exception Ex)
			{
				Log.Info("Failed to copy upipelinecaches to the network {0}", Ex);
			}
		}

		private string GenerateNotTakenFilePath(string DesiredPath)
		{
			string ResultPath = null;

			FileInfo PotentialPathFileInfo = new FileInfo(DesiredPath);

			for (int NumericPostfix = 0; (string.IsNullOrEmpty(ResultPath)) && (NumericPostfix < int.MaxValue); NumericPostfix++)
			{
				string PotentialPath = DesiredPath;

				if (NumericPostfix > 0)
				{
					PotentialPath = Path.Combine(
						PotentialPathFileInfo.DirectoryName,
						string.Format("{0}_{1}", Path.GetFileNameWithoutExtension(PotentialPathFileInfo.Name), NumericPostfix));

					if (!string.IsNullOrEmpty(PotentialPathFileInfo.Extension))
					{
						PotentialPath += PotentialPathFileInfo.Extension;
					}
				}

				bool PathIsTaken = File.Exists(PotentialPath);
				if (PathIsTaken)
				{
					Log.VeryVerbose("File already exists at {0}", PotentialPath);
				}
				else
				{
					ResultPath = PotentialPath;
				}
			}

			if (string.IsNullOrEmpty(ResultPath))
			{
				throw new AutomationException("Cannot generate not taken file path for the path {0}", DesiredPath);
			}

			return ResultPath;
		}

		/// <summary>
		/// Filter that Truncate long file paths such as CrashReporter files. //UECC-Windows-F0DD9BB04C3C9250FAF39D8AB4A88556//
		/// These are particularly problematic with testflights which append a long random name to the destination folder, 
		/// easily pushing past 260 chars.
		/// </summary>
		/// <param name="LongFilePath"></param>
		/// <returns></returns>
		private string TruncateLongPathFilter(string LongFilePath)
		{
			Dictionary<string, string> LongCrashReporterStringToIndex = new Dictionary<string, string>();

			Match RegexMatch = Regex.Match(LongFilePath, @"((?i)UECC)-.+-([\dA-Fa-f]+)");

			if (RegexMatch.Success)
			{
				string LongString = RegexMatch.Groups[2].ToString();

				if (!LongCrashReporterStringToIndex.ContainsKey(LongString))
				{
					LongCrashReporterStringToIndex[LongString] = LongCrashReporterStringToIndex.Keys.Count.ToString("D2");
				}

				string ShortSring = LongCrashReporterStringToIndex[LongString];
				LongFilePath = LongFilePath.Replace(LongString, ShortSring);
			}

			return LongFilePath;
		}

		private string GetInstallTime(TimeSpan Time)
		{
			string Hours = Time.Hours > 0 ? string.Format("{0} hrs, ", Time.Hours) : string.Empty;
			string Minutes = Time.Minutes > 0 ? string.Format("{0} mins, ", Time.Minutes) : string.Empty;
			string Seconds = string.Format("{0} secs", Time.Seconds);

			return Hours + Minutes + Seconds;
		}

		private bool IsOutOfSpaceException(Exception Ex)
		{
			return Ex.Message.Contains("not enough space", StringComparison.OrdinalIgnoreCase);
		}

		private bool IsOverlayException(Exception Ex)
		{
			return Ex.Message.Contains("Overlay Error", StringComparison.OrdinalIgnoreCase);
		}
	}

}
