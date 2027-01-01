// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System.Collections.Generic;
using System.Diagnostics;
using System.Text.Json;
using AutomationTool;
using EpicGames.Core;
using Microsoft.VisualStudio.TestTools.UnitTesting;

namespace Gauntlet.Tests.Platform.IOS;

/// <summary>
/// Tests iOS app selection, exit verification, launch ownership and kill attribution during devicectl teardown.
/// </summary>
[TestClass]
public sealed class IOSAppTeardownTests
{
	/// <summary>
	/// Decoded path of the installed app bundle.
	/// </summary>
	private const string BundlePath = "/private/var/containers/Bundle/Application/1234/Game Client.app";

	/// <summary>
	/// Device process list containing the main executable at PID 56.
	/// </summary>
	private const string RunningApp = """
		{"runningProcesses": [{"processIdentifier": 56, "executable": "file:////private/var/containers/Bundle/Application/1234/Game%20Client.app/Game"}]}
		""";

	/// <summary>
	/// App list containing the installed bundle.
	/// </summary>
	private const string AppList = """
		{"apps": [{"bundleIdentifier": "com.epic.game", "url": "file:///private/var/containers/Bundle/Application/1234/Game%20Client.app/"}]}
		""";

	/// <summary>
	/// App list with no installed apps, as returned by hosts where CoreDevice app enumeration finds nothing.
	/// </summary>
	private const string EmptyAppList = """{"apps": []}""";

	/// <summary>
	/// App list containing two distinct installed bundles on the same device.
	/// </summary>
	private const string TwoAppList = """
		{
			"apps": [
				{"bundleIdentifier": "com.epic.game", "url": "file:///private/var/containers/Bundle/Application/1234/Game%20Client.app/"},
				{"bundleIdentifier": "com.epic.other", "url": "file:///private/var/containers/Bundle/Application/5678/Other.app/"}
			]
		}
		""";

	/// <summary>
	/// Device process list containing the second installed bundle at PID 78.
	/// </summary>
	private const string RunningOtherApp = """
		{"runningProcesses": [{"processIdentifier": 78, "executable": "file:///private/var/containers/Bundle/Application/5678/Other.app/Other"}]}
		""";

	/// <summary>
	/// Process list with the app no longer running.
	/// </summary>
	private const string NoProcesses = """{"runningProcesses": []}""";

	/// <summary>
	/// Selects the exact installed bundle identifier and rejects a partial match.
	/// </summary>
	[TestMethod]
	public void GetDeviceAppBundlePath_UsesExactBundleIdentifier()
	{
		JsonObject Apps = JsonObject.Parse("""
			{
				"apps": [
					{"bundleIdentifier": "com.epic.game.beta", "url": "file:///private/var/containers/Bundle/Application/5678/Game%20Client.app/"},
					{"bundleIdentifier": "com.epic.game", "url": "file:///private/var/containers/Bundle/Application/1234/Game%20Client.app/"}
				]
			}
			""");

		Assert.AreEqual(BundlePath, TargetDeviceIOS.GetDeviceAppBundlePath(Apps, "com.epic.game"));
		Assert.ThrowsExactly<DeviceException>(() => TargetDeviceIOS.GetDeviceAppBundlePath(Apps, "com.epic"));
	}

	/// <summary>
	/// Does not resolve a bundle when the device lists no apps.
	/// </summary>
	[TestMethod]
	public void GetDeviceAppBundlePath_EmptyAppList_Throws()
	{
		Assert.ThrowsExactly<DeviceException>(() => TargetDeviceIOS.GetDeviceAppBundlePath(JsonObject.Parse(EmptyAppList), "com.epic.game"));
	}

	/// <summary>
	/// Selects the main executable and ignores other installations and embedded extensions.
	/// </summary>
	[TestMethod]
	public void GetDeviceAppProcessId_SelectsOnlyTheInstalledApp()
	{
		JsonObject Processes = JsonObject.Parse("""
			{
				"runningProcesses": [
					{"processIdentifier": 12, "executable": "file:///private/var/containers/Bundle/Application/5678/Game%20Client.app/Game"},
					{"processIdentifier": 34, "executable": "file:///private/var/containers/Bundle/Application/1234/Game%20Client.app/PlugIns/Widget.appex/Widget"},
					{"processIdentifier": 56, "executable": "file:////private/var/containers/Bundle/Application/1234/Game%20Client.app/Game"}
				]
			}
			""");

		Assert.AreEqual<int?>(56, TargetDeviceIOS.GetDeviceAppProcessId(Processes, BundlePath));
	}

	/// <summary>
	/// Matches the same app through either iOS container path alias.
	/// </summary>
	[TestMethod]
	public void GetDeviceAppProcessId_MatchesAlternateContainerPath()
	{
		JsonObject Processes = JsonObject.Parse(RunningApp.Replace("/private/var/", "/var/"));
		Assert.AreEqual<int?>(56, TargetDeviceIOS.GetDeviceAppProcessId(Processes, BundlePath));
	}

	/// <summary>
	/// Confirms exit only when a valid process list contains no matching executable.
	/// </summary>
	[TestMethod]
	public void GetDeviceAppProcessId_RequiresAValidProcessListToConfirmExit()
	{
		JsonObject Processes = JsonObject.Parse("""
			{
				"runningProcesses": [
					{"processIdentifier": 56, "executable": "file:///usr/libexec/unrelated"}
				]
			}
			""");

		Assert.IsNull(TargetDeviceIOS.GetDeviceAppProcessId(Processes, BundlePath));
		Assert.ThrowsExactly<JsonException>(() => TargetDeviceIOS.GetDeviceAppProcessId(JsonObject.Parse("{}"), BundlePath));
	}

	/// <summary>
	/// Retries verification until the app disappears from the process list and waits only between retries.
	/// </summary>
	[TestMethod]
	public void VerifyDeviceAppExit_RequiresTheAppToDisappearFromAProcessList()
	{
		Queue<JsonObject> ProcessLists = new([JsonObject.Parse(RunningApp), JsonObject.Parse(NoProcesses)]);
		List<TimeSpan> Waits = [];

		TargetDeviceIOS.VerifyDeviceAppExit(BundlePath, ProcessLists.Dequeue, Waits.Add);

		Assert.AreEqual(0, ProcessLists.Count);
		Assert.AreEqual(1, Waits.Count);
		Assert.AreEqual(TimeSpan.FromMilliseconds(TargetDeviceIOS.VerifyRetryDelayMilliseconds), Waits[0]);
	}

	/// <summary>
	/// Does not wait when the app is already absent on the first check.
	/// </summary>
	[TestMethod]
	public void VerifyDeviceAppExit_AbsentOnFirstCheck_DoesNotWait()
	{
		List<TimeSpan> Waits = [];

		TargetDeviceIOS.VerifyDeviceAppExit(BundlePath, () => JsonObject.Parse(NoProcesses), Waits.Add);

		Assert.AreEqual(0, Waits.Count);
	}

	/// <summary>
	/// Fails verification when the app remains present through every check, with one wait between consecutive checks.
	/// </summary>
	[TestMethod]
	public void VerifyDeviceAppExit_FailsWhenTheAppIsStillPresent()
	{
		JsonObject Processes = JsonObject.Parse(RunningApp);
		int Checks = 0;
		List<TimeSpan> Waits = [];

		Assert.ThrowsExactly<DeviceException>(() => TargetDeviceIOS.VerifyDeviceAppExit(BundlePath, () =>
		{
			Checks++;
			return Processes;
		}, Waits.Add));

		Assert.AreEqual(TargetDeviceIOS.MaxExitChecks, Checks);
		Assert.AreEqual(TargetDeviceIOS.MaxExitChecks - 1, Waits.Count);
	}

	/// <summary>
	/// A running app is signalled and its exit is confirmed without any wait.
	/// </summary>
	[TestMethod]
	public void KillRunningApp_RunningApp_SignalsAndConfirmsExit()
	{
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		List<TimeSpan> Waits = [];

		TargetDeviceIOS.KillRunningApp(Host, "com.epic.game", StopLauncher: null, Waits.Add);

		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
		Assert.AreEqual(0, Waits.Count);
	}

	/// <summary>
	/// A launch that the device accepts before the console stops is found by the check after the console stopped.
	/// </summary>
	[TestMethod]
	public void KillRunningApp_LaunchAppearsAfterConsoleStops_SignalsApp()
	{
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([NoProcesses, NoProcesses, RunningApp, NoProcesses]) };
		int LauncherStops = 0;
		List<TimeSpan> Waits = [];

		TargetDeviceIOS.KillRunningApp(Host, "com.epic.game", () => LauncherStops++, Waits.Add);

		Assert.AreEqual(1, LauncherStops);
		Assert.AreEqual(1, Waits.Count);
		Assert.AreEqual(TimeSpan.FromMilliseconds(TargetDeviceIOS.VerifyRetryDelayMilliseconds), Waits[0]);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Does not look for an in-flight launch when no console can still be launching.
	/// </summary>
	[TestMethod]
	public void KillRunningApp_AppNotRunningAndNoLauncher_QueriesProcessesOnce()
	{
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([NoProcesses]) };
		List<TimeSpan> Waits = [];

		TargetDeviceIOS.KillRunningApp(Host, "com.epic.game", StopLauncher: null, Waits.Add);

		Assert.AreEqual(1, Host.Commands.Count(Command => Command.StartsWith("device info processes", StringComparison.Ordinal)));
		Assert.AreEqual(0, Waits.Count);
	}

	/// <summary>
	/// A console that exited on its own keeps its exit code and is not attributed to Kill during cleanup.
	/// </summary>
	[TestMethod]
	public void WaitForExit_LauncherExitedWithFailure_PreservesExitCode()
	{
		FakeLauncher Launcher = new(true, 3);
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Assert.AreEqual(3, Instance.WaitForExit());
		Assert.AreEqual(3, Instance.ExitCode);
		Assert.IsFalse(Instance.WasKilled);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Kill of a running role is attributed even when the device rejects the signal.
	/// </summary>
	[TestMethod]
	public void Kill_RunningRole_SignalFails_SetsWasKilled()
	{
		FakeLauncher Launcher = new(false, 0);
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]), SignalExitCode = 1 };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.IsTrue(Instance.WasKilled);
	}

	/// <summary>
	/// Kill of a running role is attributed even when the device queries fail and only a device warning is logged.
	/// </summary>
	[TestMethod]
	public void Kill_RunningRole_DeviceQueryFails_SetsWasKilled()
	{
		FakeLauncher Launcher = new(false, 0);
		FakeDeviceCtlHost Host = new() { Apps = null };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.IsTrue(Instance.WasKilled);
		Assert.AreEqual(1, Launcher.KillCount);
	}

	/// <summary>
	/// When the device lists no apps the app cannot be found, so only the console is stopped and the role still counts as killed.
	/// </summary>
	[TestMethod]
	public void Kill_RunningRole_EmptyAppList_StopsConsoleWithoutQueryingProcesses()
	{
		FakeLauncher Launcher = new(false, 0);
		FakeDeviceCtlHost Host = new() { Apps = EmptyAppList };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.IsTrue(Instance.WasKilled);
		Assert.AreEqual(1, Launcher.KillCount);
		Assert.IsFalse(Host.Commands.Exists(Command => Command.StartsWith("device info processes", StringComparison.Ordinal)));
		Assert.IsFalse(Host.Commands.Exists(Command => Command.StartsWith("device process signal", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Kill of a running role is attributed when the app is not on the device and only the console is stopped.
	/// </summary>
	[TestMethod]
	public void Kill_RunningRole_AppNotListed_SetsWasKilled()
	{
		FakeLauncher Launcher = new(false, 0);
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([NoProcesses, NoProcesses, NoProcesses]) };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.IsTrue(Instance.WasKilled);
		Assert.IsFalse(Host.Commands.Exists(Command => Command.StartsWith("device process signal", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Kill stops a console that is still running once, after the app was signalled.
	/// </summary>
	[TestMethod]
	public void Kill_RunningRole_StopsTheRunningConsole()
	{
		FakeLauncher Launcher = new(false, 0);
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.AreEqual(1, Launcher.KillCount);
		Assert.IsTrue(Launcher.HasExited);
		Assert.IsTrue(Instance.WasKilled);
	}

	/// <summary>
	/// A console that survives the kill is reported as a device warning and does not undo the kill attribution.
	/// </summary>
	[TestMethod]
	public void Kill_RunningRole_ConsoleIgnoresKill_KeepsWasKilledAndDoesNotThrow()
	{
		FakeLauncher Launcher = new(false, 0, bInIgnoresKill: true);
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.AreEqual(1, Launcher.KillCount);
		Assert.IsFalse(Launcher.HasExited);
		Assert.IsTrue(Instance.WasKilled);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Kill after the console already exited cleans up the device app without attributing the exit to Kill.
	/// </summary>
	[TestMethod]
	public void Kill_AfterConsoleExited_DoesNotSetWasKilled()
	{
		FakeLauncher Launcher = new(true, 1);
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		IOSAppInstance Instance = CreateInstance(new DeviceCtlAppTracker(), Host, Launcher);

		Instance.Kill();

		Assert.IsFalse(Instance.WasKilled);
		Assert.AreEqual(1, Instance.ExitCode);
		Assert.AreEqual(0, Launcher.KillCount);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
	}

	/// <summary>
	/// An ios-deploy launch has no devicectl tracker, so waiting returns the console exit code without device commands.
	/// </summary>
	[TestMethod]
	public void WaitForExit_WithoutDeviceCtlTracker_ReturnsLauncherExitCode()
	{
		IOSAppInstance Instance = CreateInstance(Tracker: null, Host: null, new FakeLauncher(true, 3));

		Assert.AreEqual(3, Instance.WaitForExit());
		Assert.IsFalse(Instance.WasKilled);
	}

	/// <summary>
	/// Launching a second bundle on the same device does not discard teardown ownership of the earlier bundle.
	/// </summary>
	[TestMethod]
	public void DeviceCtlAppTracker_DifferentBundles_TearsDownEachAppIndependently()
	{
		FakeDeviceCtlHost Host = new()
		{
			Apps = TwoAppList,
			ProcessLists = new([RunningApp, NoProcesses, RunningOtherApp, NoProcesses])
		};
		DeviceCtlAppTracker Tracker = new();

		IOSAppInstance FirstApp = CreateInstance(Tracker, Host, new FakeLauncher(false, 0), "com.epic.game");
		IOSAppInstance SecondApp = CreateInstance(Tracker, Host, new FakeLauncher(false, 0), "com.epic.other");

		FirstApp.Kill();
		Assert.IsTrue(FirstApp.WasKilled);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));

		SecondApp.Kill();
		Assert.IsTrue(SecondApp.WasKilled);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 78", StringComparison.Ordinal)));
	}

	/// <summary>
	/// A superseded launch of the same bundle sends no device commands, so it cannot kill the newer launch,
	/// while it still stops its own console and is attributed as killed.
	/// </summary>
	[TestMethod]
	public void DeviceCtlAppTracker_SameBundleSuperseded_StopsEarlierConsoleWithoutSignallingDevice()
	{
		FakeDeviceCtlHost Host = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		DeviceCtlAppTracker Tracker = new();
		FakeLauncher EarlierLauncher = new(false, 0);
		FakeLauncher NewerLauncher = new(false, 0);
		IOSAppInstance EarlierApp = CreateInstance(Tracker, Host, EarlierLauncher);
		IOSAppInstance NewerApp = CreateInstance(Tracker, Host, NewerLauncher);

		EarlierApp.Kill();

		Assert.IsTrue(EarlierApp.WasKilled);
		Assert.AreEqual(0, Host.Commands.Count);
		Assert.AreEqual(1, EarlierLauncher.KillCount);
		Assert.AreEqual(0, NewerLauncher.KillCount);
		Assert.AreEqual(0, EarlierApp.WaitForExit());
		Assert.AreEqual(0, EarlierLauncher.WaitForExitCallCount);

		NewerApp.Kill();

		Assert.IsTrue(NewerApp.WasKilled);
		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Concurrent teardown of a superseded launch claims it once, so its console is stopped once.
	/// </summary>
	[TestMethod]
	public void DeviceCtlAppTracker_ConcurrentTeardownOfSupersededLaunch_StopsConsoleOnce()
	{
		const int Rounds = 200;
		const int ConcurrentTeardowns = 8;
		FakeDeviceCtlHost Host = new();
		DeviceCtlAppTracker Tracker = new();

		for (int Round = 0; Round < Rounds; Round++)
		{
			FakeLauncher EarlierLauncher = new(false, 0);
			IOSAppInstance EarlierApp = CreateInstance(Tracker, Host, EarlierLauncher);
			CreateInstance(Tracker, Host, new FakeLauncher(false, 0));

			Parallel.For(0, ConcurrentTeardowns, _ => EarlierApp.Kill());

			Assert.AreEqual(1, EarlierLauncher.KillCount, $"Round {Round}");
		}
	}

	/// <summary>
	/// Registers the launch under the bundle identifier of the instance, not a separately supplied one.
	/// </summary>
	[TestMethod]
	public void DeviceCtlAppTracker_RegisterLaunch_KeysTheLaunchByTheInstanceBundle()
	{
		FakeDeviceCtlHost Host = new() { Apps = TwoAppList, ProcessLists = new([RunningOtherApp, NoProcesses]) };
		DeviceCtlAppTracker Tracker = new();
		IOSAppInstance OtherApp = CreateInstance(Tracker, Host, new FakeLauncher(false, 0), "com.epic.other");

		OtherApp.Kill();

		Assert.IsTrue(Host.Commands.Exists(Command => Command.StartsWith("device process signal --pid 78", StringComparison.Ordinal)));
	}

	/// <summary>
	/// Creates an iOS app instance that talks to the fake launcher and device.
	/// </summary>
	/// <summary>
	/// Two hosts targeting the same device UUID share one tracker, so tearing down the older host's superseded launch
	/// stops only its console and never signals the newer host's running app.
	/// </summary>
	[TestMethod]
	public void GetOrCreateDeviceCtlAppTracker_SameUuidAcrossTwoHosts_OlderTeardownDoesNotSignalNewerApp()
	{
		string SharedUuid = $"device-{Guid.NewGuid():N}";
		DeviceCtlAppTracker OlderTracker = TargetDeviceIOS.GetOrCreateDeviceCtlAppTracker(SharedUuid);
		DeviceCtlAppTracker NewerTracker = TargetDeviceIOS.GetOrCreateDeviceCtlAppTracker(SharedUuid.ToUpperInvariant());
		Assert.AreSame(OlderTracker, NewerTracker);

		FakeDeviceCtlHost OlderHost = new();
		FakeDeviceCtlHost NewerHost = new() { Apps = AppList, ProcessLists = new([RunningApp, NoProcesses]) };
		FakeLauncher OlderLauncher = new(false, 0);
		FakeLauncher NewerLauncher = new(false, 0);
		IOSAppInstance OlderApp = CreateInstance(OlderTracker, OlderHost, OlderLauncher);
		IOSAppInstance NewerApp = CreateInstance(NewerTracker, NewerHost, NewerLauncher);

		OlderApp.Kill();

		Assert.AreEqual(0, OlderHost.Commands.Count);
		Assert.AreEqual(0, NewerHost.Commands.Count);
		Assert.AreEqual(1, OlderLauncher.KillCount);
		Assert.AreEqual(0, NewerLauncher.KillCount);

		NewerApp.Kill();

		Assert.IsTrue(NewerHost.Commands.Exists(Command => Command.StartsWith("device process signal --pid 56", StringComparison.Ordinal)));
		Assert.AreEqual(1, NewerLauncher.KillCount);
	}

	/// <param name="Tracker">Tracker that routes teardown to the fake device, or null for an ios-deploy launch.</param>
	/// <param name="Host">Fake device host for a devicectl launch, or null for an ios-deploy launch.</param>
	/// <param name="Launcher">Launcher that stands in for the devicectl console.</param>
	/// <param name="BundleId">Bundle identifier for the installed app.</param>
	/// <returns>The app instance under test.</returns>
	private static IOSAppInstance CreateInstance(DeviceCtlAppTracker? Tracker, IDeviceCtlTeardownHost? Host, FakeLauncher Launcher, string BundleId = "com.epic.game")
	{
		IOSAppInstall Install = new("Game", InDevice: null, BundleId, string.Empty, "Game");
		return Tracker is null
			? new FakeConsoleAppInstance(Install, Launcher, InTracker: null, InHost: null)
			: Tracker.RegisterLaunch(() => new FakeConsoleAppInstance(Install, Launcher, Tracker, Host));
	}

	/// <summary>
	/// App instance whose local console is the fake launcher, since no host process exists in a test.
	/// </summary>
	private sealed class FakeConsoleAppInstance : IOSAppInstance
	{
		/// <summary>
		/// Console that stands in for the local devicectl process.
		/// </summary>
		private readonly FakeLauncher Console;

		/// <summary>
		/// Creates an instance that stops the fake console instead of a host process.
		/// </summary>
		/// <param name="InInstall">Installed app this instance runs.</param>
		/// <param name="InConsole">Fake console of the launch.</param>
		/// <param name="InTracker">Tracker that routes teardown, or null for an ios-deploy launch.</param>
		/// <param name="InHost">Fake device host, or null for an ios-deploy launch.</param>
		public FakeConsoleAppInstance(IOSAppInstall InInstall, FakeLauncher InConsole, DeviceCtlAppTracker? InTracker, IDeviceCtlTeardownHost? InHost)
			: base(InInstall, InConsole, string.Empty, InTracker, InHost)
		{
			Console = InConsole;
		}

		/// <inheritdoc/>
		protected override bool WaitForConsoleExit(TimeSpan Timeout) => Console.HasExited;

		/// <inheritdoc/>
		protected override void KillConsole() => Console.Kill();
	}

	/// <summary>
	/// Launcher stand-in with a fixed exit code and no host process. A running launcher exits when it is killed, unless it ignores the kill.
	/// </summary>
	private sealed class FakeLauncher : ILongProcessResult
	{
		/// <summary>
		/// Whether the launcher ignores a kill, so it never exits.
		/// </summary>
		private readonly bool bIgnoresKill;

		/// <summary>
		/// Whether the launcher reports that it has exited.
		/// </summary>
		private volatile bool bHasExited;

		/// <summary>
		/// Number of kills received. Updated atomically.
		/// </summary>
		private int KillCounter;

		/// <summary>
		/// Number of times <see cref="WaitForExit"/> was called.
		/// </summary>
		public int WaitForExitCallCount { get; private set; }

		/// <summary>
		/// Number of kills received.
		/// </summary>
		public int KillCount => Volatile.Read(ref KillCounter);

		/// <summary>
		/// Creates a launcher with a fixed exit state and exit code.
		/// </summary>
		/// <param name="bInHasExited">Whether the launcher starts as exited.</param>
		/// <param name="InExitCode">Exit code the launcher reports.</param>
		/// <param name="bInIgnoresKill">Whether a kill leaves the launcher running.</param>
		public FakeLauncher(bool bInHasExited, int InExitCode, bool bInIgnoresKill = false)
		{
			bHasExited = bInHasExited;
			ExitCode = InExitCode;
			bIgnoresKill = bInIgnoresKill;
		}

		/// <summary>
		/// Kills the launcher. It exits unless it ignores the kill.
		/// </summary>
		public void Kill()
		{
			Interlocked.Increment(ref KillCounter);
			if (!bIgnoresKill)
			{
				bHasExited = true;
			}
		}

		/// <inheritdoc/>
		public bool HasExited => bHasExited;

		/// <inheritdoc/>
		public Process? ProcessObject => null;

		/// <inheritdoc/>
		public int ExitCode { get; set; }

		/// <inheritdoc/>
		public bool bExitCodeSuccess => ExitCode == 0;

		/// <inheritdoc/>
		public string Output => string.Empty;

		/// <inheritdoc/>
		public void WaitForExit()
		{
			WaitForExitCallCount++;
			bHasExited = true;
		}

		/// <inheritdoc/>
		public string GetProcessName() => "devicectl";

		/// <inheritdoc/>
		public void StopProcess(bool KillDescendants = true) { }

		/// <inheritdoc/>
		public void OnProcessExited() { }

		/// <inheritdoc/>
		public void DisposeProcess() { }

		/// <inheritdoc/>
		public void StdOut(object Sender, DataReceivedEventArgs EventArgs) { }

		/// <inheritdoc/>
		public void StdErr(object Sender, DataReceivedEventArgs EventArgs) { }

		/// <inheritdoc/>
		public void AppendToOutput(string InData, bool IsStdErr) { }

		/// <inheritdoc/>
		public FileReference WriteOutputToFile(string FileName) => throw new NotSupportedException();

		/// <inheritdoc/>
		public ILogStreamReader GetLogReader() => throw new NotSupportedException();

		/// <inheritdoc/>
		public ILogStreamReader GetLogBufferReader() => throw new NotSupportedException();
	}

	/// <summary>
	/// Device stand-in that answers devicectl queries from canned JSON and records every command.
	/// </summary>
	private sealed class FakeDeviceCtlHost : IDeviceCtlTeardownHost
	{
		/// <summary>
		/// Option that precedes the output path in a devicectl JSON query.
		/// </summary>
		private const string JsonOutputOption = "--json-output ";

		/// <inheritdoc/>
		public string UUID => "TestDevice";

		/// <summary>
		/// App list JSON, or null if the command cannot run.
		/// </summary>
		public string? Apps { get; init; }

		/// <summary>
		/// Process list JSON returned by successive process queries.
		/// </summary>
		public Queue<string> ProcessLists { get; init; } = new();

		/// <summary>
		/// Exit code of the signal command.
		/// </summary>
		public int SignalExitCode { get; init; }

		/// <summary>
		/// Commands received so far.
		/// </summary>
		public List<string> Commands { get; } = [];

		/// <inheritdoc/>
		public IProcessResult? RunDeviceCtlCommand(string CommandLine, int WaitTimeSeconds)
		{
			Commands.Add(CommandLine);
			if (CommandLine.StartsWith("device process signal", StringComparison.Ordinal))
			{
				return new FakeLauncher(true, SignalExitCode);
			}

			string? Json = CommandLine.StartsWith("device info apps", StringComparison.Ordinal) ? Apps : ProcessLists.Dequeue();
			if (Json is null)
			{
				return null;
			}

			File.WriteAllText(GetJsonOutputPath(CommandLine), $"{{\"result\": {Json}}}");
			return new FakeLauncher(true, 0);
		}

		/// <summary>
		/// Reads the output path of a devicectl JSON query, with or without surrounding quotes.
		/// </summary>
		/// <param name="CommandLine">devicectl arguments that contain the JSON output option.</param>
		/// <returns>The output file path.</returns>
		private static string GetJsonOutputPath(string CommandLine)
		{
			int OptionIndex = CommandLine.IndexOf(JsonOutputOption, StringComparison.Ordinal);
			Assert.AreNotEqual(-1, OptionIndex, $"Missing {JsonOutputOption.Trim()} in: {CommandLine}");

			string Remainder = CommandLine[(OptionIndex + JsonOutputOption.Length)..];
			if (Remainder.StartsWith('"'))
			{
				return Remainder[1..Remainder.IndexOf('"', 1)];
			}

			int End = Remainder.IndexOf(' ', StringComparison.Ordinal);
			return End < 0 ? Remainder : Remainder[..End];
		}
	}
}