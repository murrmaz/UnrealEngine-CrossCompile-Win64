// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#nullable enable

using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading;
using EpicGames.Core;
using AutomationTool;

namespace Gauntlet
{
	/// <summary>
	/// Device operations the devicectl teardown of an iOS app needs.
	/// </summary>
	internal interface IDeviceCtlTeardownHost
	{
		/// <summary>
		/// Identifier of the device, used in log messages.
		/// </summary>
		string UUID { get; }

		/// <summary>
		/// Runs a quiet devicectl command against this device.
		/// </summary>
		/// <param name="CommandLine">devicectl arguments, without the device option.</param>
		/// <param name="WaitTimeSeconds">Seconds to wait before the command is stopped.</param>
		/// <returns>The command result, or null if the command could not be started.</returns>
		IProcessResult? RunDeviceCtlCommand(string CommandLine, int WaitTimeSeconds);
	}

	/// <summary>
	/// Terminates apps on a device through devicectl and confirms that they exited.
	/// </summary>
	public partial class TargetDeviceIOS
	{
		/// <summary>
		/// Timeout in seconds passed to each devicectl teardown command.
		/// </summary>
		private const int DeviceCommandTimeoutSeconds = 8;

		/// <summary>
		/// Extra seconds allowed for the local devicectl process to exit after its device-side timeout.
		/// </summary>
		private const int CommandWaitMarginSeconds = 2;

		/// <summary>
		/// Delay in milliseconds between process-list checks when confirming that an app exited or has not appeared.
		/// </summary>
		internal const int VerifyRetryDelayMilliseconds = 500;

		/// <summary>
		/// Number of process-list checks that confirm an app exited. The checks are separated by <see cref="VerifyRetryDelayMilliseconds"/>.
		/// </summary>
		internal const int MaxExitChecks = 4;

		/// <summary>
		/// Lists installed apps for bundle lookup.
		/// </summary>
		private const string DeviceAppsCommand = "device info apps";

		/// <summary>
		/// Lists running device processes for app lookup and exit verification.
		/// </summary>
		private const string DeviceProcessesCommand = "device info processes";

		/// <summary>
		/// Shares one devicectl launch tracker per physical device UUID across <see cref="TargetDeviceIOS"/> instances.
		/// </summary>
		private static readonly ConcurrentDictionary<string, DeviceCtlAppTracker> DeviceCtlAppTrackers = new(StringComparer.OrdinalIgnoreCase);

		/// <summary>
		/// Returns the launch tracker shared by every <see cref="TargetDeviceIOS"/> targeting <paramref name="DeviceUuid"/>.
		/// </summary>
		/// <param name="DeviceUuid">Physical device UUID.</param>
		/// <returns>The shared tracker for the device.</returns>
		internal static DeviceCtlAppTracker GetOrCreateDeviceCtlAppTracker(string DeviceUuid)
			=> DeviceCtlAppTrackers.GetOrAdd(DeviceUuid, _ => new DeviceCtlAppTracker());

		/// <summary>
		/// Terminates the app with the bundle identifier if it runs on the device and confirms that it exited.
		/// </summary>
		/// <param name="Host">Device that runs the devicectl commands.</param>
		/// <param name="BundleId">Bundle identifier of the app.</param>
		/// <param name="StopLauncher">
		/// Stops the local console that launched the app, or null if no launch can still be in flight. When the app is not listed,
		/// the console is stopped and the process list is read again, so a launch the device already accepted is found.
		/// </param>
		/// <param name="WaitBeforeRetry">Waits between checks. Defaults to a real wait.</param>
		/// <exception cref="DeviceException">The bundle could not be resolved, a device query failed or the app is still running.</exception>
		internal static void KillRunningApp(IDeviceCtlTeardownHost Host, string BundleId, Action? StopLauncher = null, Action<TimeSpan>? WaitBeforeRetry = null)
		{
			Action<TimeSpan> Wait = WaitBeforeRetry ?? WaitForRetryDelay;

			// devicectl's process list exposes executable URLs, not bundle IDs. Resolve the exact
			// installed bundle so similarly named apps (or embedded extensions) aren't targeted.
			string BundlePath = GetDeviceAppBundlePath(ReadDeviceAppInfo(Host, DeviceAppsCommand), BundleId);
			int? ProcessId = GetDeviceAppProcessId(ReadDeviceAppInfo(Host, DeviceProcessesCommand), BundlePath);
			if (ProcessId is null && StopLauncher is not null)
			{
				// A teardown immediately after starting the console can race an in-flight launch.
				StopLauncher();
				ProcessId = GetDeviceAppProcessId(ReadDeviceAppInfo(Host, DeviceProcessesCommand), BundlePath);
				if (ProcessId is null)
				{
					Wait(TimeSpan.FromMilliseconds(VerifyRetryDelayMilliseconds));
					ProcessId = GetDeviceAppProcessId(ReadDeviceAppInfo(Host, DeviceProcessesCommand), BundlePath);
				}
			}

			if (ProcessId is not null)
			{
				SignalDeviceApp(Host, ProcessId.Value);
				VerifyDeviceAppExit(BundlePath, () => ReadDeviceAppInfo(Host, DeviceProcessesCommand), Wait);
			}
		}

		/// <summary>
		/// Sends SIGKILL to the matched device process and logs a non-zero or unavailable result at verbose level.
		/// </summary>
		/// <param name="Host">Device that runs the signal command.</param>
		/// <param name="ProcessId">Process identifier to signal.</param>
		private static void SignalDeviceApp(IDeviceCtlTeardownHost Host, int ProcessId)
		{
			IProcessResult? SignalResult = RunTeardownCommand(Host, $"device process signal --pid {ProcessId} --signal SIGKILL");
			if (!HasCommandSucceeded(SignalResult))
			{
				// The app may have exited between list and signal; the next query is authoritative.
				Log.Verbose("Could not signal iOS process {ProcessId} on {Device} (exit code {ExitCode}): {Output}",
					ProcessId, Host.UUID, DescribeExitCode(SignalResult), SignalResult?.Output);
			}
		}

		/// <summary>
		/// Checks for disappearance from a valid process list. Throws a DeviceException if all checks still find the app.
		/// </summary>
		/// <param name="BundlePath">Decoded path of the installed app bundle.</param>
		/// <param name="ReadProcesses">Reads a fresh device process list for each check.</param>
		/// <param name="WaitBeforeRetry">Waits before each check after the first.</param>
		/// <exception cref="DeviceException">The app is still listed after every check.</exception>
		internal static void VerifyDeviceAppExit(string BundlePath, Func<JsonObject> ReadProcesses, Action<TimeSpan> WaitBeforeRetry)
		{
			TimeSpan RetryDelay = TimeSpan.FromMilliseconds(VerifyRetryDelayMilliseconds);
			for (int Check = 0; Check < MaxExitChecks; Check++)
			{
				if (Check > 0)
				{
					WaitBeforeRetry(RetryDelay);
				}

				if (GetDeviceAppProcessId(ReadProcesses(), BundlePath) is null)
				{
					return;
				}
			}
			throw new DeviceException("The application is still running after attempting to terminate it.");
		}

		/// <summary>
		/// Waits for the specified delay using a UTC deadline.
		/// </summary>
		/// <param name="Delay">Duration to wait.</param>
		private static void WaitForRetryDelay(TimeSpan Delay)
		{
			DateTime Deadline = DateTime.UtcNow + Delay;
			using ManualResetEventSlim WaitGate = new(initialState: false);
			while (true)
			{
				TimeSpan Remaining = Deadline - DateTime.UtcNow;
				if (Remaining <= TimeSpan.Zero)
				{
					return;
				}
				WaitGate.Wait(Remaining);
			}
		}

		/// <summary>
		/// Runs a bounded devicectl command. The result may be null if the command could not run.
		/// </summary>
		/// <param name="Host">Device that runs the command.</param>
		/// <param name="Command">devicectl arguments, without the device and timeout options.</param>
		/// <returns>The command result, or null if the command could not run.</returns>
		private static IProcessResult? RunTeardownCommand(IDeviceCtlTeardownHost Host, string Command)
			=> Host.RunDeviceCtlCommand($"{Command} --timeout {DeviceCommandTimeoutSeconds}", DeviceCommandTimeoutSeconds + CommandWaitMarginSeconds);

		/// <summary>
		/// Returns true when a devicectl command finished with exit code 0.
		/// </summary>
		/// <param name="Result">Command result, or null if the command could not start.</param>
		/// <returns>True when the command exited with code 0.</returns>
		private static bool HasCommandSucceeded(IProcessResult? Result)
			=> Result?.HasExited is true && Result.ExitCode == 0;

		/// <summary>
		/// Formats a command's exit code for logs and errors, or "unavailable" when it did not exit.
		/// </summary>
		/// <param name="Result">Command result, or null if the command could not start.</param>
		/// <returns>The decimal exit code, or "unavailable".</returns>
		private static string DescribeExitCode(IProcessResult? Result)
			=> Result?.HasExited is true ? Result.ExitCode.ToString() : "unavailable";

		/// <summary>
		/// Reads the JSON result of a device query. A missing, unfinished or failed command raises a DeviceException.
		/// </summary>
		/// <param name="Host">Device that runs the query.</param>
		/// <param name="Command">devicectl query arguments, without the output options.</param>
		/// <returns>The result object of the query.</returns>
		/// <exception cref="DeviceException">The command did not run, did not finish or failed.</exception>
		private static JsonObject ReadDeviceAppInfo(IDeviceCtlTeardownHost Host, string Command)
		{
			FileReference OutputFile = new(Path.GetTempFileName());
			try
			{
				IProcessResult? Result = RunTeardownCommand(Host, $"{Command} --json-output {OutputFile.FullName.QuoteArgument()}");
				if (!HasCommandSucceeded(Result))
				{
					throw new DeviceException("{0} failed (exit code {1}): {2}", Command, DescribeExitCode(Result), Result?.Output);
				}

				return JsonObject.Parse(FileReference.ReadAllText(OutputFile)).GetObjectField(DeviceCtlResultField);
			}
			finally
			{
				CommandUtils.DeleteFile_NoExceptions(OutputFile.FullName, bQuiet: true);
			}
		}

		/// <summary>
		/// Resolves an exact bundle identifier to its installed app path. Missing, invalid or ambiguous matches throw.
		/// </summary>
		/// <param name="AppList">Result object of the device app query.</param>
		/// <param name="BundleId">Bundle identifier to match exactly.</param>
		/// <returns>The decoded path of the installed app bundle.</returns>
		/// <exception cref="DeviceException">The bundle path could not be resolved.</exception>
		internal static string GetDeviceAppBundlePath(JsonObject AppList, string BundleId)
		{
			JsonObject? App = AppList.GetObjectArrayField("apps").SingleOrDefault(Candidate =>
				string.Equals(Candidate.GetStringField("bundleIdentifier"), BundleId, StringComparison.Ordinal));
			string? BundlePath = GetDeviceFilePath(App?.GetStringField("url"));
			if (BundlePath is null || !BundlePath.EndsWith(".app", StringComparison.Ordinal))
			{
				throw new DeviceException("Could not resolve the installed bundle path for {0}.", BundleId);
			}
			return BundlePath;
		}

		/// <summary>
		/// Returns the PID of the executable directly inside the bundle, or null if no executable matches.
		/// A missing or malformed process array, invalid matching PID or ambiguous match raises an exception.
		/// </summary>
		/// <param name="ProcessList">Result object of the device process query.</param>
		/// <param name="BundlePath">Decoded path of the installed app bundle.</param>
		/// <returns>The process identifier of the app, or null if it is not running.</returns>
		internal static int? GetDeviceAppProcessId(JsonObject ProcessList, string BundlePath)
		{
			string BundleDirectory = $"{BundlePath}/";
			return ProcessList.GetObjectArrayField("runningProcesses")
				.Where(RunningProcess => RunningProcess.TryGetStringField("executable", out string? Executable)
					&& GetDeviceFilePath(Executable) is string ExecutablePath
					&& ExecutablePath.StartsWith(BundleDirectory, StringComparison.Ordinal)
					&& ExecutablePath.IndexOf('/', BundleDirectory.Length) < 0)
				.Select(RunningProcess =>
				{
					int ProcessId = RunningProcess.GetIntegerField("processIdentifier");
					return ProcessId > 0 ? (int?)ProcessId : throw new DeviceException("Invalid iOS app process identifier: {0}.", ProcessId);
				})
				.SingleOrDefault();
		}

		/// <summary>
		/// Decodes a local file URL and normalizes iOS container aliases. Returns null for null or unsupported URLs.
		/// </summary>
		/// <param name="FileUrl">File URL reported by devicectl.</param>
		/// <returns>The decoded device path, or null if the URL is null or not a local file URL.</returns>
		private static string? GetDeviceFilePath(string? FileUrl)
		{
			// CoreDevice can put either three or four slashes after file:. Use POSIX separators on every host.
			const string LocalFilePrefix = "file:///";
			if (FileUrl is null || !FileUrl.StartsWith(LocalFilePrefix, StringComparison.Ordinal))
			{
				return null;
			}
			string DevicePath = $"/{Uri.UnescapeDataString(FileUrl[LocalFilePrefix.Length..]).Trim('/')}";
			// The app and process lists can use different aliases for the same iOS installation directory.
			return DevicePath.StartsWith("/var/containers/", StringComparison.Ordinal) ? $"/private{DevicePath}" : DevicePath;
		}
	}

	/// <summary>
	/// Tracks the active devicectl launch per bundle identifier on a device and routes teardown to it.
	/// </summary>
	internal sealed class DeviceCtlAppTracker
	{
		/// <summary>
		/// Serializes devicectl launches and device-side cleanup for the device.
		/// </summary>
		private readonly object AppLaunchLock = new();

		/// <summary>
		/// Current launch owning device-side teardown for each bundle identifier.
		/// </summary>
		private readonly Dictionary<string, IOSAppInstance> ActiveAppsByBundle = new(StringComparer.Ordinal);

		/// <summary>
		/// Starts a launch and records it as the active devicectl instance for its bundle, replacing an earlier launch of that bundle.
		/// </summary>
		/// <param name="StartLaunch">Starts the launch process and returns the created app instance.</param>
		/// <returns>The launched app instance.</returns>
		internal IOSAppInstance RegisterLaunch(Func<IOSAppInstance> StartLaunch)
		{
			lock (AppLaunchLock)
			{
				IOSAppInstance Instance = StartLaunch();
				ActiveAppsByBundle[Instance.PackageName] = Instance;
				return Instance;
			}
		}

		/// <summary>
		/// Tears down the instance. The instance that still owns its bundle stops its app on the device and its console.
		/// An instance that a newer launch of the same bundle replaced stops only its own console, so it cannot kill the newer app.
		/// </summary>
		/// <param name="Host">Device that runs the teardown commands.</param>
		/// <param name="Instance">Instance requesting teardown.</param>
		/// <param name="bKillRequested">True when teardown comes from an explicit Kill.</param>
		internal void Teardown(IDeviceCtlTeardownHost Host, IOSAppInstance Instance, bool bKillRequested)
		{
			lock (AppLaunchLock)
			{
				if (ActiveAppsByBundle.TryGetValue(Instance.PackageName, out IOSAppInstance? ActiveInstance)
					&& ReferenceEquals(ActiveInstance, Instance))
				{
					Instance.StopDeviceApp(Host, bKillRequested);
					ActiveAppsByBundle.Remove(Instance.PackageName);
					return;
				}
			}

			Instance.StopLauncherOnly(Host, bKillRequested);
		}
	}

	/// <summary>
	/// Teardown of an iOS app launched through devicectl.
	/// </summary>
	partial class IOSAppInstance
	{
		/// <summary>
		/// Time to wait for the console before and after requesting termination.
		/// </summary>
		private static readonly TimeSpan LauncherExitTimeout = TimeSpan.FromSeconds(2);

		/// <summary>
		/// Tracker that owns device-side cleanup of this launch, or null for an ios-deploy launch.
		/// </summary>
		private readonly DeviceCtlAppTracker? DeviceCtlApps;

		/// <summary>
		/// Device host that runs devicectl teardown commands for this launch, or null for an ios-deploy launch.
		/// </summary>
		private readonly IDeviceCtlTeardownHost? TeardownHost;

		/// <summary>
		/// Non-zero once a teardown has claimed this instance. Claimed atomically, so only one caller stops the console.
		/// </summary>
		private int TeardownClaimed;

		/// <summary>
		/// Tracks the installed app, launcher, command line and launch mode for this run.
		/// </summary>
		/// <param name="InInstall">Installed app this instance runs.</param>
		/// <param name="InProcess">Launcher process whose console output and exit code represent the run.</param>
		/// <param name="InCommandLine">Command line the app was started with.</param>
		/// <param name="InDeviceCtlApps">Tracker that routes teardown of a devicectl launch, or null when the app was launched with ios-deploy and needs no separate device cleanup.</param>
		/// <param name="InTeardownHost">Device host for a devicectl launch, or null when the app was launched with ios-deploy.</param>
		public IOSAppInstance(IOSAppInstall InInstall, ILongProcessResult InProcess, string InCommandLine, DeviceCtlAppTracker? InDeviceCtlApps, IDeviceCtlTeardownHost? InTeardownHost)
		{
			Install = InInstall;
			this.CommandLine = InCommandLine;
			this.LaunchProcess = InProcess;
			DeviceCtlApps = InDeviceCtlApps;
			TeardownHost = InTeardownHost;
		}

		/// <summary>
		/// Bundle identifier of the installed app.
		/// </summary>
		internal string PackageName => Install.PackageName;

		/// <summary>
		/// Whether a teardown has already claimed this instance, so later waits skip the unbounded launcher wait.
		/// </summary>
		private bool bTeardownAttempted => Volatile.Read(ref TeardownClaimed) != 0;

		/// <summary>
		/// Attempts device cleanup once, even if the console has exited. Verifies exit independently of signal success.
		/// Cleanup warnings do not reclassify a completed role.
		/// </summary>
		/// <param name="Host">Device that owns this launch and runs the teardown commands.</param>
		/// <param name="bKillRequested">True when teardown comes from an explicit Kill.</param>
		internal void StopDeviceApp(IDeviceCtlTeardownHost Host, bool bKillRequested)
		{
			if (!TryBeginTeardown(bKillRequested))
			{
				return;
			}

			try
			{
				// A launch can only still be in flight while the console runs.
				Action? StopLauncher = HasExited ? null : StopDeviceCtlLauncher;
				TargetDeviceIOS.KillRunningApp(Host, Install.PackageName, StopLauncher);
				Log.Verbose("Verified {BundleId} has exited on iOS device {Device}", Install.PackageName, Host.UUID);
			}
			catch (Exception Ex)
			{
				Log.Warning(KnownLogEvents.Gauntlet_DeviceEvent, "Could not verify exit of {BundleId} on iOS device {Device}: {Error}",
					Install.PackageName, Host.UUID, Ex.Message);
				Log.Verbose("App exit verification failed on iOS device {Device}: {Exception}", Host.UUID, Ex.ToString());
			}
			finally
			{
				TryStopDeviceCtlLauncher(Host);
			}
		}

		/// <summary>
		/// Stops only this instance's local devicectl console without touching the device process.
		/// Used when a newer launch of the same bundle has already taken over device-side ownership.
		/// </summary>
		/// <param name="Host">Device that owned this launch, used for warning logs.</param>
		/// <param name="bKillRequested">True when teardown comes from an explicit Kill.</param>
		internal void StopLauncherOnly(IDeviceCtlTeardownHost Host, bool bKillRequested)
		{
			if (!TryBeginTeardown(bKillRequested))
			{
				return;
			}

			TryStopDeviceCtlLauncher(Host);
		}

		/// <summary>
		/// Claims the single teardown attempt and records <see cref="WasKilled"/> for an explicit kill of a running role.
		/// </summary>
		/// <param name="bKillRequested">True when teardown comes from an explicit Kill.</param>
		/// <returns>True if this call claimed teardown; false if teardown already ran or is running.</returns>
		private bool TryBeginTeardown(bool bKillRequested)
		{
			if (Interlocked.Exchange(ref TeardownClaimed, 1) != 0)
			{
				return false;
			}

			// An explicit kill ends a role that is still running, even if the device rejects the signal and only the console is stopped.
			if (bKillRequested && !HasExited)
			{
				WasKilled = true;
			}

			return true;
		}

		/// <summary>
		/// Stops the local devicectl console and logs any failure as a device warning.
		/// </summary>
		/// <param name="Host">Device that owns this launch, used for warning logs.</param>
		private void TryStopDeviceCtlLauncher(IDeviceCtlTeardownHost Host)
		{
			try
			{
				StopDeviceCtlLauncher();
			}
			catch (Exception Ex)
			{
				Log.Warning(KnownLogEvents.Gauntlet_DeviceEvent, "Could not stop devicectl console on iOS device {Device}: {Error}",
					Host.UUID, Ex.Message);
				Log.Verbose("Console shutdown failed on iOS device {Device}: {Exception}", Host.UUID, Ex.ToString());
			}
		}

		/// <summary>
		/// Waits for console exit, requests termination on timeout and flushes output after exit.
		/// Throws a DeviceException if the console also exceeds the second timeout.
		/// </summary>
		/// <exception cref="DeviceException">The console did not exit after termination.</exception>
		private void StopDeviceCtlLauncher()
		{
			// A released handle means the console was already waited for and its output drained.
			bool bHasConsoleHandle = LaunchProcess.ProcessObject is not null;
			if (!WaitForConsoleExit(LauncherExitTimeout))
			{
				KillConsole();
				if (!WaitForConsoleExit(LauncherExitTimeout))
				{
					throw new DeviceException("The devicectl console did not exit after termination.");
				}
			}

			if (bHasConsoleHandle)
			{
				// The process has already exited. Flush any remaining console output and update its exit code.
				LaunchProcess.WaitForExit();
			}
		}

		/// <summary>
		/// Waits for the local devicectl console process to exit.
		/// </summary>
		/// <param name="Timeout">Time to wait.</param>
		/// <returns>True if the console exited, or has no process left.</returns>
		protected virtual bool WaitForConsoleExit(TimeSpan Timeout)
			=> LaunchProcess.ProcessObject?.WaitForExit(Timeout) ?? true;

		/// <summary>
		/// Kills the local devicectl console process and its children.
		/// </summary>
		protected virtual void KillConsole()
		{
			Process? Launcher = LaunchProcess.ProcessObject;
			if (Launcher is null)
			{
				return;
			}

			try
			{
				Launcher.Kill(true);
			}
			catch (InvalidOperationException) when (Launcher.HasExited)
			{
				// The console exited between the wait and the kill.
			}
		}
	}
}