// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using AutomationTool;
using EpicGames.Core;
using Newtonsoft.Json;
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Threading;
using System.Threading.Tasks;
using System.Net.NetworkInformation;
using UnrealBuildTool;
using static Gauntlet.RpcExecutor;

namespace Gauntlet
{
	internal enum RpcListRefreshTrigger
	{
		Forced,
		TargetPush,
		Polled
	}

	/// <summary>
	/// /listrpcs traffic counters, logged as one line when the registry is disposed.
	/// </summary>
	internal static class RpcListTrafficStats
	{
		private static readonly object Lock = new();
		private static readonly Dictionary<RpcListRefreshTrigger, int> FetchCounts = new();
		private static int FailureCount;
		private static TimeSpan TotalFetchTime;
		private static TimeSpan MaxFetchTime;

		public static void RecordFetch(RpcListRefreshTrigger Trigger, TimeSpan FetchTime)
		{
			lock (Lock)
			{
				FetchCounts[Trigger] = FetchCounts.GetValueOrDefault(Trigger) + 1;
				TotalFetchTime += FetchTime;
				if (FetchTime > MaxFetchTime)
				{
					MaxFetchTime = FetchTime;
				}
			}
		}

		public static void RecordFailure()
		{
			lock (Lock)
			{
				FailureCount++;
			}
		}

		public static void LogAndReset()
		{
			lock (Lock)
			{
				int TotalFetches = FetchCounts.Values.Sum();
				if (TotalFetches > 0)
				{
					Log.Info("RPC list traffic: {TotalFetches} /listrpcs fetches (forced {Forced}, push {Push}, polled {Polled}), {Failures} failed, avg {AverageMs}ms, max {MaxMs}ms",
						TotalFetches, FetchCounts.GetValueOrDefault(RpcListRefreshTrigger.Forced), FetchCounts.GetValueOrDefault(RpcListRefreshTrigger.TargetPush), FetchCounts.GetValueOrDefault(RpcListRefreshTrigger.Polled),
						FailureCount, (long)(TotalFetchTime / TotalFetches).TotalMilliseconds, (long)MaxFetchTime.TotalMilliseconds);
				}

				FetchCounts.Clear();
				FailureCount = 0;
				TotalFetchTime = TimeSpan.Zero;
				MaxFetchTime = TimeSpan.Zero;
			}
		}
	}

	/// <summary>
	///  Contains all information relevant to RPC Targets (Unreal Processes) 
	/// </summary>
	public class RpcTarget
	{
		public string IpAddress;
		public int Port;
		public UnrealTargetRole TargetType;
		public string TargetName;
		public List<RpcDefinition> AvailableRPCs;
		/// <summary>
		/// If this is true, we know the target is capable of sending messages to us and has available RPCs and we no longer need to manually poll those processes for messages.
		/// </summary>
		public volatile bool HasSentMessage = false;

		/// <summary>
		/// Returns true if a valid numeric IP address has been set, a valid IP has been received from the game via /updateip,
		/// or the address is localhost (which is a valid local target on Win64 even without a /updateip update).
		/// Returns false if the address is still an unresolved hostname or placeholder.
		/// </summary>
		public bool HasValidIpAddress => IPAddress.TryParse(IpAddress, out _) ||
			string.Equals(IpAddress, "localhost", StringComparison.OrdinalIgnoreCase);
		public bool IsDeferStart = false;
		protected bool bIsInvalidated = false;
		public ConcurrentQueue<GauntletIncomingRpcMessage> IncomingMessageQueue = new ();

		public bool HasRpcList => AvailableRPCs?.Count > 0;

		private long LastFetchAttemptTicks = DateTime.MinValue.Ticks;
		private static readonly TimeSpan UncachedRetryInterval = TimeSpan.FromSeconds(5.0);
		private static readonly TimeSpan CachedRefreshInterval = TimeSpan.FromSeconds(30.0);

		public RpcTarget(string InIpAddress, int InPort, string InName, UnrealTargetRole InType = UnrealTargetRole.Client)
		{
			IpAddress = InIpAddress;
			Port = InPort;
			AvailableRPCs = new List<RpcDefinition>();
			TargetType = InType;
			TargetName = InName;
		}

		public RpcDefinition GetRpc(string RpcName)
		{
			foreach (RpcDefinition CurrentEntry in AvailableRPCs)
			{
				if (CurrentEntry.Name == RpcName)
				{
					return CurrentEntry;
				}
			}
			return null;
		}

		public string CreateRpcUrl(string RpcName)
		{
			RpcDefinition TargetRPC = GetRpc(RpcName);
			if (TargetRPC == null)
			{
				return String.Empty;
			}
			return string.Format("http://{0}:{1}{2}", IpAddress, Port, TargetRPC.Route);
		}

		/// <summary>
		/// Pulls the target's RPC list synchronously, unthrottled.
		/// </summary>
		public bool UpdateAvailableRpcs()
		{
			return UpdateAvailableRpcs(RpcListRefreshTrigger.Forced);
		}

		internal bool UpdateAvailableRpcs(RpcListRefreshTrigger Trigger)
		{
			Interlocked.Exchange(ref LastFetchAttemptTicks, DateTime.UtcNow.Ticks);
			Stopwatch FetchTimer = Stopwatch.StartNew();
			bool bHasRpcList = SendListRpcsRequest();
			RpcListTrafficStats.RecordFetch(Trigger, FetchTimer.Elapsed);
			return bHasRpcList;
		}

		/// <summary>
		/// Non-blocking refresh for callers polling for a specific RPC. Targets push RpcListUpdated whenever their
		/// routes change, so the cached list is normally current and this only queues a pull when nothing is cached
		/// (at most every 5s) or no pull of any kind has happened for 30s. Never queues behind a background pull already in flight.
		/// </summary>
		public void RefreshAvailableRpcsIfStale()
		{
			if (Volatile.Read(ref RpcRefreshInFlight) != 0)
			{
				return;
			}

			TimeSpan Interval = HasRpcList ? CachedRefreshInterval : UncachedRetryInterval;
			if (DateTime.UtcNow.Ticks - Interlocked.Read(ref LastFetchAttemptTicks) >= Interval.Ticks)
			{
				QueueAvailableRpcsRefresh(RpcListRefreshTrigger.Polled);
			}
		}

		private bool SendListRpcsRequest()
		{
			string StatusUrl = string.Format("http://{0}:{1}/listrpcs", IpAddress, Port);
			HttpRequestMessage ListRpcRequest = new HttpRequestMessage(HttpMethod.Get, StatusUrl);
			try
			{
				// Bound /listrpcs only when -ListRpcsTimeoutInMilliseconds is set; otherwise use the global ExecutorClient.Timeout.
				int ListRpcsTimeoutMs = Globals.Params.ParseValue("ListRpcsTimeoutInMilliseconds", 0);
				bool bBoundListRpcs = ListRpcsTimeoutMs > 0 && !Globals.Params.ParseParam("NoRPCHttpTimeout");
				using (CancellationTokenSource ListRpcsCts = bBoundListRpcs ? new CancellationTokenSource(TimeSpan.FromMilliseconds(ListRpcsTimeoutMs)) : null)
				using (HttpResponseMessage RpcResponse = RpcExecutor.ExecutorClient.Send(ListRpcRequest, ListRpcsCts?.Token ?? CancellationToken.None))
				{
					string ResponseString = "";
					using (StreamReader ResponseReader = new StreamReader(RpcResponse.Content.ReadAsStream()))
					{
						ResponseString = ResponseReader.ReadToEnd();
						ResponseReader.Close();
					}
					if(ResponseString.Contains("errorCode") || ResponseString.Contains("errorMessage"))
					{
						if(ResponseString.Contains("route_handler_not_found"))
						{
							Log.Error($"Failed to call {StatusUrl} - The RPC was not identified by the target \"{TargetName}\".");
						}
						else if(ResponseString.Contains("mismatched_content_length_body_too_large"))
						{
							Log.Warning($"Failed to call {StatusUrl} (\"{TargetName}\") - Response body exceeded the declared Content-Length. The target's RPC list may have changed during serialization. This is typically transient and will resolve on the next update.");
						}
						else
						{
							Log.Error($"Failed to call {StatusUrl} (\"{TargetName}\") - Reason unknown. Please check the following Response String and update the error handler: {ResponseString}");
						}
						RpcListTrafficStats.RecordFailure();
						return false;
					}
					AvailableRPCs = JsonConvert.DeserializeObject<List<RpcDefinition>>(ResponseString) ?? new List<RpcDefinition>();
				}
				
				Log.Verbose($"{TargetName} received new list of {AvailableRPCs.Count} available RPCs.");
			}
			catch (Exception e)
			{
				// Not sure what to put here as RpcRegistry could quite possibly not be initialized by design.
				RpcListTrafficStats.RecordFailure();
				Log.Info("Failed to fetch {StatusUrl} (\"{TargetName}\") - {ExceptionMessage}", StatusUrl, TargetName, e.Message);
				return false;
			}
			return AvailableRPCs.Count > 0;
		}

		private int RpcRefreshInFlight = 0;
		private volatile bool RpcRefreshRequested = false;
		private int PushRefreshPending = 0;
		private volatile bool bShuttingDown = false;

		/// <summary>
		/// Schedules a /listrpcs pull on a background thread and returns immediately. Push-triggered and polled
		/// refreshes coalesce to one in-flight pull plus one pending retry. Direct UpdateAvailableRpcs callers
		/// are not coordinated with this worker and may pull the same target concurrently (last write wins).
		/// </summary>
		public void QueueAvailableRpcsRefresh()
		{
			QueueAvailableRpcsRefresh(RpcListRefreshTrigger.TargetPush);
		}

		private void QueueAvailableRpcsRefresh(RpcListRefreshTrigger Trigger)
		{
			if (bShuttingDown)
			{
				return;
			}

			if (Trigger == RpcListRefreshTrigger.TargetPush)
			{
				Interlocked.Exchange(ref PushRefreshPending, 1);
			}
			RpcRefreshRequested = true;
			if (Interlocked.CompareExchange(ref RpcRefreshInFlight, 1, 0) != 0)
			{
				return;
			}

			Task.Run(() =>
			{
				try
				{
					while (RpcRefreshRequested && !bShuttingDown)
					{
						RpcRefreshRequested = false;
						bool bIsPush = Interlocked.Exchange(ref PushRefreshPending, 0) == 1;
						bool bHasRpcList = UpdateAvailableRpcs(bIsPush ? RpcListRefreshTrigger.TargetPush : RpcListRefreshTrigger.Polled);
						if (bIsPush)
						{
							HasSentMessage = bHasRpcList;
						}
					}
				}
				catch (Exception Ex)
				{
					Log.Warning(KnownLogEvents.Gauntlet, "Background RPC refresh for {TargetName} threw an unexpected exception: {ExceptionMessage}", TargetName, Ex.Message);
				}
				finally
				{
					Interlocked.Exchange(ref RpcRefreshInFlight, 0);
					if (RpcRefreshRequested && !bShuttingDown)
					{
						QueueAvailableRpcsRefresh(RpcListRefreshTrigger.Polled);
					}
				}
			});
		}

		/// <summary>
		/// Signals that no further background /listrpcs refreshes should start for this target. Called during
		/// registry teardown. A pull already in flight still runs to completion and writes its result; this only
		/// prevents new pulls and the self-reschedule.
		/// </summary>
		public void StopAvailableRpcsRefresh()
		{
			bShuttingDown = true;
		}

		// Logging Helper extensions that prepends the TargetName to the log message to help identify which process it came from
		// returns the formatted message
		public string LogInfo(string Format, params object[] Args)
		{
			return LogMessage(Microsoft.Extensions.Logging.LogLevel.Information, Format, Args);
		}

		public string LogWarning(string Format, params object[] Args)
		{
			return LogMessage(Microsoft.Extensions.Logging.LogLevel.Warning, Format, Args);
		}

		public string LogError(string Format, params object[] Args)
		{
			return LogMessage(Microsoft.Extensions.Logging.LogLevel.Error, Format, Args);
		}

		private string LogMessage(Microsoft.Extensions.Logging.LogLevel LogLevel, string Format, params object[] Args)
		{
			// Prepend TargetName as long as it exists.
			if (!string.IsNullOrEmpty(TargetName))
			{
				Format = string.Format("{0} - {1}", TargetName, Format);
			}

			switch (LogLevel)
			{
				case Microsoft.Extensions.Logging.LogLevel.Warning:
					Log.Warning(Format, Args);
					break;
				case Microsoft.Extensions.Logging.LogLevel.Error:
					Log.Error(Format, Args);
					break;
				case Microsoft.Extensions.Logging.LogLevel.Debug:
					Log.Verbose(Format, Args);
					break;
				default:
					Log.Info(Format, Args);
					break;
			}

			return string.Format(Format, Args);
		}

		public void SetIsInvalidated(bool InIsInvalidated = true)
		{
			bIsInvalidated = InIsInvalidated;
		}

		public bool IsInvalidated()
		{
			return bIsInvalidated;
		}
	}

	public class RpcTargetRegistry : IDisposable
	{
		#region RPC Target Accessors
		/// <summary>
		/// Quick accessor for the Editor Process RPC Target(if it is used)
		/// </summary>
		public RpcTarget EditorTarget { get; private set; }
		/// <summary>
		/// Quick accessor for the Server Process RPC Target(if it is used)
		/// </summary>
		public RpcTarget ServerTarget { get; private set; }
		/// <summary>
		/// Quick accessor for the Client Process RPC Target(if it is used). *Note* If multiple clients are in use, this will point to the first one registered.
		/// </summary>
		public RpcTarget ClientTarget { get; private set; }
		#endregion

		#region Multi-process Indexes
		/// <summary>
		/// When creating multiple RPC targets for each process role, these indexes are used to keep track
		/// of how many have been configured. This value is appended to the SenderId and increments the 
		/// port so each process has a unique name and port.
		/// </summary>
		private int CurrentClientRpcTargetIndex = 0;
		private int CurrentServerRpcTargetIndex = 0;
		private int CurrentEditorRpcTargetIndex = 0;
		#endregion

		#region RPC Target Configuration Base Values
		/// <summary>
		/// Base value used to build the SenderId of a RPC Target.
		/// </summary>
		private string BaseEditorRpcTargetName = "EditorRpcTarget_";
		/// <summary>
		/// Unique ID used by the Server to send or identify receipt of RPC's
		/// </summary>
		private string BaseServerRpcTargetName = "ServerRpcTarget_";
		/// <summary>
		/// Unique ID used by the Client to send or identify receipt of RPC's
		/// </summary>
		private string BaseClientRpcTargetName = "ClientRpcTarget_";

		/// <summary>
		/// Desired default URI. For tests running on the same machine, can be set to the same value.
		/// </summary>
		private string BaseRpcTargetUri = "localhost";

		/// <summary>
		/// Message sent by an RPC enabled process 
		/// </summary>
		private string RpcUpdateMessage = "RpcListUpdated";

		// UE Process RPC Base Listening Ports
		/// <summary>
		/// Base listening port for RPC calls to clients. Recommend to use ports be in the 12000 range.
		/// </summary>
		private int BaseClientRpcTargetListeningPort = 12321;

		/// <summary>
		/// Base listening port for RPC calls to the editor. Recommend to use ports be in the 11000 range.
		/// </summary>
		private int BaseEditorRpcTargetListeningPort = 11321;

		/// <summary>
		/// Base listening port for RPC calls to servers. Recommend to use ports be in the 13000 range.
		/// </summary>
		private int BaseServerRpcTargetListeningPort = 13321;

		#endregion // RPC Target Configuration Base Values

		/// <summary>
		/// All registered RPC Targets stored here, in a thread-safe container.
		/// </summary>
		public readonly ConcurrentDictionary<string, RpcTarget> RpcTargets = new();

		/// <summary>
		/// If true, when the registry is cleaned, targets will have their associated containers cleared
		/// but the targets themselves will be retained
		/// </summary>
		public bool RetainTargets { get; set; } = false;

		/// <summary>
		/// Roles which have a RpcTarget registered, only one target should register for a single role
		/// </summary>
		private readonly ConcurrentDictionary<UnrealTestRole, RpcTarget> RoleTargets = new();

		[Obsolete("Will be removed in a future release. Use the boolean parameter signature instead.")]
		public RpcTargetRegistry()
		{
			RegisterForUpdates();
		}

		public RpcTargetRegistry(bool InAutoRegister)
		{
			if (InAutoRegister)
			{
				RegisterForUpdates();
			}
		}

		public void RegisterForUpdates()
		{
			RpcExecutor.Instance.RegisterHttpRoute(RpcExecutor.UpdateIpRoute, UpdateTargetIp, bOverrideIfExists: true);
			RpcExecutor.Instance.DeregisterMessageDelegate(ReceivedRpcListUpdateMessage, "", "", RpcUpdateMessage);
			RpcExecutor.Instance.RegisterMessageDelegate(ReceivedRpcListUpdateMessage, "", "", RpcUpdateMessage);
		}

		~RpcTargetRegistry()
		{
			ReleaseUnmanagedResources();
		}

		public void AddNewTarget(string InName, string IpAddress = "localhost", int Port = 12321, UnrealTargetRole InType = UnrealTargetRole.Client)
		{
			AddNewTarget(new RpcTarget(IpAddress, Port, InName, InType));
		}

		public void AddNewTarget(RpcTarget InTarget)
		{
			if (GetTarget(InTarget.IpAddress, InTarget.Port) == null)
			{
				RpcTargets.TryAdd(InTarget.TargetName, InTarget);
				CacheFirstRpcTargetByType(InTarget.TargetName, InTarget.TargetType);
			}
		}

		public RpcTarget GetTarget(string InIpAddress, int InPort)
		{
			foreach (RpcTarget Registry in RpcTargets.Values)
			{
				if (Registry.IpAddress == InIpAddress && Registry.Port == InPort)
				{
					return Registry;
				}
			}
			return null;
		}

		public RpcTarget GetTarget(string InTargetName)
		{
			if (!RpcTargets.ContainsKey(InTargetName))
			{
				return null;
			}

			return RpcTargets[InTargetName];
		}

		public void ReceivedRpcListUpdateMessage(RpcExecutor.GauntletIncomingRpcMessage InMessage)
		{
			RpcTarget InTarget = GetTarget(InMessage.SenderId);
			if (InTarget != null)
			{
				InTarget.QueueAvailableRpcsRefresh();
			}
		}

		public void UpdateAvailableRpcForAllTargets()
		{
			foreach (RpcTarget NextTarget in RpcTargets.Values)
			{
				if (!NextTarget.HasSentMessage)
				{
					NextTarget.UpdateAvailableRpcs();
				}
			}
		}

		public List<RpcTarget> GetAllTargetsOfType(UnrealTargetRole InTargetType)
		{
			return RpcTargets.Values.Where(t => t.TargetType == InTargetType).ToList();
		}

		public List<RpcTarget> GetAllClients()
		{
			return GetAllTargetsOfType(UnrealTargetRole.Client);
		}

		public List<RpcTarget> GetAllServers()
		{
			return GetAllTargetsOfType(UnrealTargetRole.Server);
		}

		/// <summary>
		/// JSON key naming the target in an IP update body.
		/// </summary>
		internal const string UpdateIpTargetKey = "target";

		/// <summary>
		/// JSON key holding the new IP address in an IP update body.
		/// </summary>
		internal const string UpdateIpNewIpKey = "newip";

		/// <summary>
		/// Handles an unscoped IP update received on the HTTP route. Scoped-sender updates call <see cref="ApplyTargetIpUpdate"/>
		/// directly, so subclasses that need to observe every IP update should override <see cref="ApplyTargetIpUpdate"/>.
		/// </summary>
		/// <param name="MessageBody">JSON body with the target and new IP values.</param>
		/// <param name="CallResponse">Receives the result of the update.</param>
		public virtual void UpdateTargetIp(string MessageBody, ResponseData CallResponse) =>
			ApplyTargetIpUpdate(JsonConvert.DeserializeObject<Dictionary<string, string>>(MessageBody), CallResponse);

		/// <summary>
		/// Override point for IP updates from both routes: unscoped updates arrive through <see cref="UpdateTargetIp"/>,
		/// and scoped updates arrive with their logical target.
		/// </summary>
		/// <param name="Message">Parsed IP update body with the target and new IP values.</param>
		/// <param name="CallResponse">Receives the result of the update, or HTTP 400 if the request is invalid.</param>
		public virtual void ApplyTargetIpUpdate(IReadOnlyDictionary<string, string> Message, ResponseData CallResponse)
		{
			ConsoleColor PrevForegroundColor = Console.ForegroundColor;
			Console.ForegroundColor = ConsoleColor.Magenta;
			CallResponse.ResponseCode = (int)HttpStatusCode.OK;
			if (!Message.ContainsKey(UpdateIpNewIpKey) || !Message.ContainsKey(UpdateIpTargetKey))
			{
				CallResponse.ResponseCode = (int)HttpStatusCode.BadRequest;
				CallResponse.ResponseBody = "UpdateTargetIp: Request requires both newip and target values in body";
				return;
			}
			
			if (!IPAddress.TryParse(Message[UpdateIpNewIpKey], out IPAddress NewIp))
			{
				CallResponse.ResponseCode = (int)HttpStatusCode.BadRequest;
				CallResponse.ResponseBody = "UpdateTargetIp: newip is invalid";
				return;
			}

			RpcTarget DesiredTarget = GetTarget(Message[UpdateIpTargetKey]);
			if (DesiredTarget == null)
			{
				CallResponse.ResponseCode = (int)HttpStatusCode.BadRequest;
				CallResponse.ResponseBody = "UpdateTargetIp: Target not found";
				return;
			}

			// Some platform subsocket systems return an IPv6 address that is mapped to an IPv4.
			// The http client requires special formatting of the uri's to handle these, so instead just convert them to a plain IPv4 address
			DesiredTarget.IpAddress = NewIp.MapToIPv4().ToString();
			CallResponse.ResponseBody = String.Format("UpdateTargetIp: Target {0} IP updated to {1}", DesiredTarget.TargetName, DesiredTarget.IpAddress);
			Console.WriteLine(CallResponse.ResponseBody);
			Console.ForegroundColor = PrevForegroundColor;
			Log.Info(CallResponse.ResponseBody);
			DesiredTarget.UpdateAvailableRpcs();
		}

		#region RpcTarget Creation Methods
		/// <summary>
		/// Creates a Client RpcTarget with a guaranteed unique port and name.
		/// Post-Increments the target index.
		/// </summary>
		private RpcTarget GetNextAvailableRpcTarget(UnrealTargetRole Role)
		{
			int TargetPort = 0;
			string TargetName = string.Empty;
			try
			{
				switch (Role)
				{
					case UnrealTargetRole.Client:
					case UnrealTargetRole.EditorGame:
						TargetPort = BaseClientRpcTargetListeningPort + CurrentClientRpcTargetIndex;
						TargetName = BaseClientRpcTargetName + CurrentClientRpcTargetIndex.ToString();
						CurrentClientRpcTargetIndex++;
						break;
					case UnrealTargetRole.Editor:
					case UnrealTargetRole.CookedEditor:
						TargetPort = BaseEditorRpcTargetListeningPort + CurrentEditorRpcTargetIndex;
						TargetName = BaseEditorRpcTargetName + CurrentEditorRpcTargetIndex.ToString();
						CurrentEditorRpcTargetIndex++;
						break;
					case UnrealTargetRole.Server:
					case UnrealTargetRole.EditorServer:
						TargetPort = BaseServerRpcTargetListeningPort + CurrentServerRpcTargetIndex;
						TargetName = BaseServerRpcTargetName + CurrentServerRpcTargetIndex.ToString();
						CurrentServerRpcTargetIndex++;
						break;
					default:
						string ErrorMsg = "Trying to initialize RPC Target without an unknown UnrealTargetRole!";
						Log.Error(ErrorMsg);
						throw new TestException(ErrorMsg);
				}

				RpcTarget NextAvailableTarget = new RpcTarget(BaseRpcTargetUri, TargetPort, TargetName, Role);
				return NextAvailableTarget;
			}
			catch (TestException)
			{
				throw;
			}
			catch (Exception Ex)
			{
				string ErrorMsg = string.Format("GetNextAvailableRpcTarget failed due to general exception: Message: {0}, Call Stack: {1}", Ex.Message, Ex.StackTrace);
				Log.Error(ErrorMsg);
				throw new TestException(ErrorMsg);
			}
		}
		#endregion

		#region Target Config Helpers

		private bool InitialTargetRoleIsSet(UnrealTargetRole TargetRoleType) => TargetRoleType switch
		{
			UnrealTargetRole.Client => ClientTarget is not null,
			UnrealTargetRole.EditorGame => ClientTarget is not null,
			UnrealTargetRole.Server => ServerTarget is not null,
			UnrealTargetRole.EditorServer => ServerTarget is not null,
			UnrealTargetRole.Editor => EditorTarget is not null,
			UnrealTargetRole.CookedEditor => EditorTarget is not null,
			_ => false,
		};
		
		/// <summary>
		/// Caches the first retrieved Client, Editor or Server to a class variables for simplified access.
		/// </summary>
		/// <param name="RpcTargetName">TargetName of the RpcTarget we are trying to cache</param>
		/// <param name="TargetType">The <see cref="UnrealTargetRole"/> being cached.</param>
		private void CacheFirstRpcTargetByType(string RpcTargetName, UnrealTargetRole TargetType)
		{
			if (!InitialTargetRoleIsSet(TargetType))
			{
				RpcTarget RpcTargetToBeCached = GetTarget(RpcTargetName);
				switch (TargetType)
				{
					case UnrealTargetRole.Client:
					case UnrealTargetRole.EditorGame:
						ClientTarget = RpcTargetToBeCached;
						break;
					case UnrealTargetRole.Editor:
					case UnrealTargetRole.CookedEditor:
						EditorTarget = RpcTargetToBeCached;
						break;
					case UnrealTargetRole.Server:
					case UnrealTargetRole.EditorServer:
						ServerTarget = RpcTargetToBeCached;
						break;
					case UnrealTargetRole.Unknown:
					case UnrealTargetRole.Host:
					default:
						Log.Error($"No handling for setting {TargetType} client/editor/server target property on {nameof(RpcTargetRegistry)}.");
						break;
				}
			}
		}

		/// <summary>
		/// This is a command config helper to quickly add the correct command line parameters to Enable RPC's for the desired role
		/// and register the RpcTarget with the RpcTargetRegistry, if not already registered.
		/// </summary>
		/// <param name="TestRole">Role to enable </param>
		/// <param name="PortOverride"></param>
		/// <param name="UriOverride"></param>
		/// <exception cref="Exception"></exception>
		public void EnableRpcForRole(UnrealTestRole TestRole, int PortOverride = 0, string UriOverride = "")
		{
			try
			{
				RpcTarget CurrentTarget;
				bool bCreatedTarget = false;
				if (RoleTargets.TryGetValue(TestRole, out CurrentTarget))
				{
					Log.Verbose($"RPC already enabled for {TestRole.Type}:{TestRole.GetHashCode()}");
				}
				else
				{
					CurrentTarget = GetNextAvailableRpcTarget(TestRole.Type);
					if(RoleTargets.TryAdd(TestRole, CurrentTarget))
					{
						AddNewTarget(CurrentTarget);
						CacheFirstRpcTargetByType(CurrentTarget.TargetName, TestRole.Type);
						bCreatedTarget = true;
					}
					else
					{
						// somewhere else raced to add the same key
						CurrentTarget = RoleTargets[TestRole];
						Log.VeryVerbose($"RPC already enabled while trying to register for {TestRole.Type}:{TestRole.GetHashCode()}");
					}
					Log.Verbose($"RPC enabled for {TestRole.Type}:{TestRole.GetHashCode()}");
				}

				if (PortOverride != 0)
				{
					CurrentTarget.Port = PortOverride;
				}
				else if (bCreatedTarget)
				{
					AddPortOffsetForLocalDevice(TestRole, CurrentTarget);
				}

				if (!string.IsNullOrEmpty(UriOverride))
				{
					CurrentTarget.IpAddress = UriOverride;
				}
				else
				{
					CurrentTarget.IpAddress = ResolveProcessUri(TestRole);
				}

				if (TestRole.DeferredLaunch)
				{
					CurrentTarget.IsDeferStart = true;
				}

				// defines the port the role's process should listen on and adds to command line
				TestRole.CommandLineParams.AddRawCommandline(string.Format("-rpcport={0}", CurrentTarget.Port));
				// Override HTTPServer.Listeners .ini settings
				TestRole.CommandLineParams.AddRawCommandline(string.Format("-ini:Engine:[HTTPServer.Listeners]:DefaultBindAddress={0},[HTTPServer.Listeners]:DefaultReuseAddressAndPort=true -logcmds=\"LogSockets VeryVerbose\"", CurrentTarget.IpAddress));
				// tells process what its sender ID is
				TestRole.CommandLineParams.Add(RpcExecutor.RpcSenderIdParam, CurrentTarget.TargetName);
				// setup gauntlet ip and port so messages can be sent from process
				TestRole.CommandLineParams.Add(RpcExecutor.ExternalRpcListenAddressParam, RpcExecutor.GetListenAddressAndPort());
			}
			catch (TestException)
			{
				throw;
			}
			catch (Exception Ex)
			{
				string ErrorMsg = string.Format("EnableRpcForRole failed due to general exception: Message: {0}, Call Stack: {1}", Ex.Message, Ex.StackTrace);
				Log.Error(ErrorMsg);
				throw new TestException(ErrorMsg);
			}
		}

		/// <summary>
		/// With -RpcPortOffset, moves the target's port once its device is known to be a desktop on this machine.
		/// Only then can the port clash with another test run here. Not used for a target with a PortOverride.
		/// </summary>
		private static void AddPortOffsetForLocalDevice(UnrealTestRole TestRole, RpcTarget Target)
		{
			int PortOffset = RpcExecutor.ResolvePortOffset(Globals.Params);
			if (PortOffset == 0)
			{
				return;
			}

			int DefaultPort = Target.Port;
			TestRole.PreConfigureDevice += (ITargetDevice Device, UnrealSessionRole SessionRole) =>
			{
				// Virtual devices such as WinGDK also run on this machine.
				bool bIsOnThisMachine = Device.Name.StartsWith("LocalDevice") || Device.Name.StartsWith("Virtual");
				if (Device is TargetDeviceDesktopCommon && bIsOnThisMachine && Target.Port == DefaultPort)
				{
					Target.Port = DefaultPort + PortOffset;
					SessionRole.CommandLineParams.Add("rpcport", Target.Port);
					Log.Info("RPC target {0} on {1} uses port {2} (-{3}={4})", Target.TargetName, Device.Name, Target.Port, RpcExecutor.PortOffsetParam, PortOffset);
				}
			};
		}

		/// <summary>
		/// Replace the current IP address values with the values obtained during devices reservation.
		/// IP addresses are replaced for all remote devices, as well as for local non-desktop devices.
		/// </summary>
		/// <param name="UnrealApp"></param>
		/// <param name="ActionReportInterrupt">Required for correct completion of test in case of failure and facilitating debugging.</param>
		/// <exception cref="TestException"></exception>
		public void UpdateIPsForRemoteAndNonDesktopTargets(UnrealSession UnrealApp, Action<string, object[]> ActionReportInterrupt)
		{
			foreach (ITargetDevice ReservedDevice in UnrealApp.UnrealDeviceReservation.ReservedDevices)
			{
				bool IsLocalDevice = ReservedDevice.Name.StartsWith("LocalDevice");

				if ((ReservedDevice is not TargetDeviceDesktopCommon) || (!IsLocalDevice))
				{
					UnrealSessionRole TargetRole = UnrealApp.RolesToDevices.FirstOrDefault(x => x.Value == ReservedDevice).Key;
					string RpcTargetName = TargetRole.CommandLineParams.GetParamValue(RpcExecutor.RpcSenderIdParam).ToString();

					try
					{
						this.RpcTargets[RpcTargetName].IpAddress = ReservedDevice.Name;
					}
					catch (KeyNotFoundException Ex)
					{
						string ErrorMsg = string.Format("Test failed due to absence of required RpcTargetName in RpcTargets dictionary." +
														" Message: {0}, Call Stack: {1}", Ex.Message, Ex.StackTrace);
						ActionReportInterrupt(ErrorMsg, [Ex]);
						
						throw new TestException(ErrorMsg);
					}
				}
			}
		}

		/// <summary>
		/// This logic is similar to determining if -multihome should be used so being on VPN doesn't
		/// cause IP's to conflict.
		/// </summary>
		/// <param name="TestRole"></param>
		/// <returns>URI to be used for the TestRole passed in.</returns>
		/// <exception cref="AutomationException"></exception>
		private string ResolveProcessUri(UnrealTestRole TestRole)
		{
			string ProcessUri = BaseRpcTargetUri;

			// Default to the first address with a valid prefix, preferring non-loopback: on macOS the hostname
			// commonly resolves to 127.0.0.1 via /etc/hosts, unlike Windows which typically resolves the
			// real LAN IP directly - without this, a Mac-hosted client/server RPC URI ends up bound to
			// loopback and unreachable from another machine (e.g. a physical client device). Fall back to
			// loopback only if it's the sole candidate, so a -serverip/-clientip override below still works
			// instead of this throwing "Could not find local IP address" first.
			List<IPAddress> CandidateAddresses = Dns.GetHostEntry(Dns.GetHostName()).AddressList
				.Where(o => o.AddressFamily == System.Net.Sockets.AddressFamily.InterNetwork
					&& o.GetAddressBytes()[0] != 169)
				.ToList();
			var LocalAddress = CandidateAddresses.FirstOrDefault(o => !IPAddress.IsLoopback(o)) ?? CandidateAddresses.FirstOrDefault();

			var ActiveInterfaces = NetworkInterface.GetAllNetworkInterfaces()
				.Where(I => I.OperationalStatus == OperationalStatus.Up);

			bool MultipleInterfaces = ActiveInterfaces.Count() > 1;

			if (MultipleInterfaces)
			{
				// Now, lots of Epic PCs have virtual adapters etc, so see if there's one that's on our network and if so use that IP.
				// On macOS the loopback interface also reports the same DnsSuffix as the real adapter (unlike Windows,
				// where loopback typically reports none), so this must explicitly skip loopback or it matches lo0 first.
				var PreferredInterface = ActiveInterfaces
					.Where(I => I.NetworkInterfaceType != NetworkInterfaceType.Loopback
						&& I.GetIPProperties().DnsSuffix.Equals("epicgames.net", StringComparison.OrdinalIgnoreCase))
					.SelectMany(I => I.GetIPProperties().UnicastAddresses)
					.Where(A => A.Address.AddressFamily == System.Net.Sockets.AddressFamily.InterNetwork)
					.FirstOrDefault();

				// Off-network (e.g. VPN) machines have no epicgames.net interface. This IP must be routable: pick an
				// interface with an IPv4 default gateway and skip tunnel/loopback adapters, else it resolves to an
				// unroutable address and outbound traffic dies with "Network unreachable"
				if (PreferredInterface == null)
				{
					PreferredInterface = ActiveInterfaces
						.Where(I => I.NetworkInterfaceType != NetworkInterfaceType.Tunnel
							&& I.NetworkInterfaceType != NetworkInterfaceType.Loopback
							&& I.GetIPProperties().GatewayAddresses.Any(G => G.Address.AddressFamily == System.Net.Sockets.AddressFamily.InterNetwork
								&& !G.Address.Equals(IPAddress.Any)))
						.SelectMany(I => I.GetIPProperties().UnicastAddresses)
						.Where(A => A.Address.AddressFamily == System.Net.Sockets.AddressFamily.InterNetwork
							&& A.Address.GetAddressBytes()[0] != 169)
						.FirstOrDefault();
				}

				if (PreferredInterface != null)
				{
					LocalAddress = PreferredInterface.Address;
				}
			}

			if (LocalAddress == null)
			{
				throw new AutomationException("Could not find local IP address");
			}

			// see if ip was overridden on command line
			string RequestedServerIp = Globals.Params.ParseValue("serverip", "");
			string RequestedClientIp = Globals.Params.ParseValue("clientip", "");
			string ServerIp = string.IsNullOrEmpty(RequestedServerIp) ? LocalAddress.ToString() : RequestedServerIp;
			string ClientIp = string.IsNullOrEmpty(RequestedClientIp) ? LocalAddress.ToString() : RequestedClientIp;

			// Do we need to bind to a specific IP?
			if (TestRole.Type.IsServer() && (MultipleInterfaces || !string.IsNullOrEmpty(RequestedServerIp)))
			{
				ProcessUri = ServerIp;
			}

			// client too, but only desktop platforms
			if (TestRole.Type.IsClient() && (MultipleInterfaces || !string.IsNullOrEmpty(RequestedClientIp)))
			{
				string Platform = BuildHostPlatform.Current.Platform.ToString();
				if (Platform == "Win64" || Platform == "Mac")
				{
					ProcessUri = ClientIp;
				}
			}

			if (TestRole.Type.IsEditor() && MultipleInterfaces)
			{
				ProcessUri = LocalAddress.ToString();
			}

			return ProcessUri;
		}
		#endregion //Target Config Helpers

		private void ReleaseUnmanagedResources()
		{
			if (RpcExecutor.Instance != null)
			{
				Log.Verbose("Cleaning RPC executor instance");
				RpcExecutor.Instance.ShutdownListenThread();
				RpcExecutor.Instance.ClearIncomingMessageQueue();
				RpcExecutor.Instance.ClearMessageDelegates();
			}

			if (RetainTargets)
			{
				foreach (RpcTarget Target in RpcTargets.Values)
				{
					Target.AvailableRPCs?.Clear();
					Target.IncomingMessageQueue?.Clear();
					Target.HasSentMessage = false;
				}
			}
			else
			{
				foreach (RpcTarget Target in RpcTargets.Values)
				{
					Target.StopAvailableRpcsRefresh();
				}
				RpcTargets.Clear();
				EditorTarget = null;
				ServerTarget = null;
				ClientTarget = null;
				CurrentEditorRpcTargetIndex = 0;	
				CurrentServerRpcTargetIndex = 0;
				CurrentClientRpcTargetIndex = 0;
			}
		}

		public void Dispose()
		{
			ReleaseUnmanagedResources();
			RpcListTrafficStats.LogAndReset();
			// Without this, the finalizer re-runs the release at an arbitrary GC point during the NEXT
			// test node, shutting down the shared RpcExecutor listener and clearing the new registry's
			// message delegates -- the new client's single RpcListUpdated push is then lost for good.
			GC.SuppressFinalize(this);
		}
	}
}
