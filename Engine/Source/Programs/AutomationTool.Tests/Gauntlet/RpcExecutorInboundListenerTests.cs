// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

using System;
using System.Collections.Generic;
using System.IO;
using System.Diagnostics;
using System.Globalization;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Net.Sockets;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using Gauntlet;
using Microsoft.VisualStudio.TestTools.UnitTesting;
using Logging = Microsoft.Extensions.Logging;

namespace AutomationTool.Tests.Gauntlet
{
	[TestClass]
	public sealed class RpcExecutorInboundListenerTests
	{
		/// <summary>
		/// Kestrel's default request-body cap, which the relay leaves in place and therefore
		/// enforces. Bodies at or below this succeed; the first byte past it is rejected with 413.
		/// </summary>
		private const int KestrelDefaultMaxRequestBodySize = 30_000_000;

		/// <summary>
		/// Worker-thread floor for the whole class. Route delegates are invoked synchronously, so a
		/// test that needs N requests resident inside the delegate simultaneously needs N thread-pool
		/// workers simultaneously. Beyond ThreadPool.MinThreads — which defaults to the processor
		/// count — the pool injects additional workers at roughly one or two per second, so on a 2-4
		/// core CI agent the last of eight concurrent requests can arrive several seconds late and
		/// blow the bounded waits in these tests. This floor leaves headroom for the blocked
		/// delegates plus the client-side request tasks.
		/// </summary>
		private const int MinimumWorkerThreads = 32;

		private const string SendMessageRoute = "/sendmessage";
		private const string UpdateIpRoute = "/updateip";
		private const string UpdateIpTargetField = "target";
		private const string UpdateIpNewIpField = "newip";
		private const string UpdateIpExtraField = "extra";

		/// <summary>Documentation IP addresses from RFC 5737 TEST-NET-1.</summary>
		private const string DocumentationIp = "192.0.2.1";
		private const string SecondDocumentationIp = "192.0.2.2";
		private const string SmokeClientId = "SmokeClient";
		private const string SmokeCategory = "SmokeEvent";

		private static readonly TimeSpan HttpTimeout = TimeSpan.FromSeconds(10);

		/// <summary>
		/// Time a call is given to complete before a test treats it as blocked.
		/// </summary>
		private static readonly TimeSpan BlockedCallDelay = TimeSpan.FromMilliseconds(250);

		private const string LostConnectionRoute = "/lost-connection-post";
		private const string FailingRoute = "/failing-post";
		private RpcExecutor? Executor;

		/// <summary>
		/// Test context supplied by MSTest, used for the cancellation token.
		/// </summary>
		public required TestContext TestContext { get; set; }

		[ClassInitialize]
		public static void ClassSetup(TestContext Context)
		{
			ThreadPool.GetMinThreads(out int MinWorkerThreads, out int MinCompletionPortThreads);
			ThreadPool.SetMinThreads(Math.Max(MinWorkerThreads, MinimumWorkerThreads), MinCompletionPortThreads);

			// Gauntlet.Log throws when no UAT entry point set this flag; set it from the environment (InitializeIsBuildMachine needs GlobalCommandLine)
			try
			{
				_ = Automation.IsBuildMachine;
			}
			catch (AutomationException)
			{
				MethodInfo? Setter = typeof(Automation).GetProperty(nameof(Automation.IsBuildMachine))?.GetSetMethod(nonPublic: true);
				Assert.IsNotNull(Setter);
				bool bIsBuildMachine = int.TryParse(Environment.GetEnvironmentVariable("IsBuildMachine"), out int Value) && Value != 0;
				Setter.Invoke(null, new object[] { bIsBuildMachine });
			}
		}

		[TestCleanup]
		public void Cleanup()
		{
			if (Executor is not null)
			{
				Executor.InboundRpcTimestamp = Stopwatch.GetTimestamp;
				Executor.InboundRpcRetireTimeout = null;
				Executor.ShutdownListenThread();
				Executor = null;
			}
		}

		[TestMethod]
		public async Task RegisteredPost_ForwardsUtf8BodyAndDelegateResponse()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			const string RequestBody = "Gauntlet relay: café 東京 🚀";
			const string ExpectedResponseBody = "accepted: grüße 世界";
			string? ReceivedBody = null;
			TestExecutor.RegisterHttpRoute(new RouteMapping("/custom-response"), (Body, Response) =>
			{
				ReceivedBody = Body;
				Response.ResponseCode = (int)HttpStatusCode.Accepted;
				Response.ResponseBody = ExpectedResponseBody;
			});
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/custom-response", RequestBody);

			// Assert
			Assert.AreEqual(RequestBody, ReceivedBody);
			Assert.AreEqual(HttpStatusCode.Accepted, Result.StatusCode);
			Assert.AreEqual(ExpectedResponseBody, Result.Body);
			Assert.AreEqual("text/plain", Result.ContentType);
		}

		[TestMethod]
		public async Task RegisteredPost_DeclaredLatin1Charset_DecodesRequestBody()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			string? ReceivedBody = null;
			TestExecutor.RegisterHttpRoute(new RouteMapping("/latin1"), (Body, _) => ReceivedBody = Body);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			using var Request = new HttpRequestMessage(HttpMethod.Post, "/latin1");
			Request.Content = new ByteArrayContent(Encoding.Latin1.GetBytes("café"));
			Request.Content.Headers.ContentType = new System.Net.Http.Headers.MediaTypeHeaderValue("text/plain")
			{
				CharSet = "iso-8859-1",
			};

			// Act
			using HttpResponseMessage Response = await Client.SendAsync(Request);

			// Assert
			Assert.AreEqual(HttpStatusCode.OK, Response.StatusCode);
			Assert.AreEqual("café", ReceivedBody);
		}

		[TestMethod]
		public async Task RegisteredPost_LargerThanMaxRequestBodySize_RejectedWithoutCallingDelegate()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			int DelegateCallCount = 0;
			TestExecutor.RegisterHttpRoute(new RouteMapping("/oversized-body"), (_, _) =>
				Interlocked.Increment(ref DelegateCallCount));
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Kestrel compares Content-Length against the limit while building the message body,
			// before the application delegate runs, so it can reject without reading the payload.
			// Expect: 100-continue makes the client wait for that verdict instead of streaming
			// 30 MB first — the body below is never actually transmitted.
			using var Request = new HttpRequestMessage(HttpMethod.Post, "/oversized-body")
			{
				Content = new DeclaredLengthContent(KestrelDefaultMaxRequestBodySize + 1),
			};
			Request.Headers.ExpectContinue = true;

			// Act
			using HttpResponseMessage Response = await Client.SendAsync(Request);

			// Assert
			Assert.AreEqual(HttpStatusCode.RequestEntityTooLarge, Response.StatusCode);
			Assert.AreEqual(0, Volatile.Read(ref DelegateCallCount),
				"An oversized body should be rejected by Kestrel before route dispatch.");
		}

		[TestMethod]
		public async Task RegisteredPost_AtMaxRequestBodySize_ForwardsEntireBody()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			int ReceivedLength = 0;
			TestExecutor.RegisterHttpRoute(new RouteMapping("/limit-body"), (Body, _) => ReceivedLength = Body.Length);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			string RequestBody = new string('x', KestrelDefaultMaxRequestBodySize);

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/limit-body", RequestBody);

			// Assert
			Assert.AreEqual(HttpStatusCode.OK, Result.StatusCode);
			Assert.AreEqual(RequestBody.Length, ReceivedLength);
		}

		[TestMethod]
		public async Task RegisteredPost_SlowerThanKestrelDefaultDataRate_ForwardsEntireBody()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			string? ReceivedBody = null;
			TestExecutor.RegisterHttpRoute(new RouteMapping("/slow-body"), (Body, _) => ReceivedBody = Body);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			Client.Timeout = TimeSpan.FromSeconds(20);
			using var Request = new HttpRequestMessage(HttpMethod.Post, "/slow-body")
			{
				Content = new SlowRequestBodyContent("slow ", "request"),
			};
			Request.Content.Headers.ContentType = new System.Net.Http.Headers.MediaTypeHeaderValue("text/plain")
			{
				CharSet = "utf-8",
			};

			// Act
			using HttpResponseMessage Response = await Client.SendAsync(Request);

			// Assert
			Assert.AreEqual(HttpStatusCode.OK, Response.StatusCode);
			Assert.AreEqual("slow request", ReceivedBody);
		}

		[TestMethod]
		public async Task RegisteredPost_CallerClosesBeforeBodyArrives_LogsConnectionLostNotFailed()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			int DelegateCallCount = 0;
			TestExecutor.RegisterHttpRoute(new RouteMapping(LostConnectionRoute), (_, _) =>
				Interlocked.Increment(ref DelegateCallCount));
			using GauntletLogCapture Capture = new GauntletLogCapture("Call to " + LostConnectionRoute);
			TestExecutor.StartListenThread();
			IPEndPoint Endpoint = TestExecutor.BoundEndpoint;

			// Act
			using (Socket Caller = new Socket(AddressFamily.InterNetwork, SocketType.Stream, ProtocolType.Tcp))
			{
				await Caller.ConnectAsync(Endpoint);
				byte[] PartialRequest = Encoding.ASCII.GetBytes(
					"POST " + LostConnectionRoute + " HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: 100\r\n\r\npartial");
				int BytesSent = 0;
				while (BytesSent < PartialRequest.Length)
				{
					BytesSent += await Caller.SendAsync(PartialRequest.AsMemory(BytesSent), SocketFlags.None);
				}
			}

			// Assert
			(Logging.LogLevel Level, string Line) Verdict = await Capture.FirstMatch.WaitAsync(HttpTimeout);
			StringAssert.Contains(Verdict.Line, "lost its connection", "A connection that is gone must be noted, not logged as a failed route.");
			Assert.AreEqual(Logging.LogLevel.Information, Verdict.Level, "The note must not carry a level the step summary promotes. Logged: " + Verdict.Line);
			Assert.AreEqual(0, Volatile.Read(ref DelegateCallCount), "The delegate must not run on a body that never arrived.");
		}

		[TestMethod]
		public async Task RegisteredPost_DelegateThrows_LogsFailedAtWarning()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterHttpRoute(new RouteMapping(FailingRoute), (_, _) => throw new InvalidOperationException("route failure"));
			using GauntletLogCapture Capture = new GauntletLogCapture("Call to " + FailingRoute);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, FailingRoute, "complete body");

			// Assert
			Assert.AreEqual(HttpStatusCode.InternalServerError, Result.StatusCode);
			(Logging.LogLevel Level, string Line) Verdict = await Capture.FirstMatch.WaitAsync(HttpTimeout);
			StringAssert.Contains(Verdict.Line, " failed.", "A route delegate that throws is a failed route.");
			Assert.AreEqual(Logging.LogLevel.Warning, Verdict.Level, "Logged: " + Verdict.Line);
		}

		[TestMethod]
		public async Task RegisteredPost_GetRequest_ReturnsNotFoundWithoutCallingDelegate()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			int DelegateCallCount = 0;
			TestExecutor.RegisterHttpRoute(new RouteMapping("/post-only"), (_, _) =>
				Interlocked.Increment(ref DelegateCallCount));
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			using HttpResponseMessage Response = await Client.GetAsync("/post-only");
			string ResponseBody = await Response.Content.ReadAsStringAsync();

			// Assert
			Assert.AreEqual(HttpStatusCode.NotFound, Response.StatusCode);
			Assert.AreEqual("This endpoint is not handled", ResponseBody);
			Assert.AreEqual(0, Volatile.Read(ref DelegateCallCount));
		}

		[TestMethod]
		public async Task UnknownRoute_ReturnsNotFoundWithLegacyBody()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/not-registered", "ignored");

			// Assert
			Assert.AreEqual(HttpStatusCode.NotFound, Result.StatusCode);
			Assert.AreEqual("This endpoint is not handled", Result.Body);
		}

		[TestMethod]
		public async Task SendMessage_ValidJson_ReturnsOkAndEnqueuesMatchingMessage()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			const string MessageJson = "{\"SenderId\":\"client-α\",\"Category\":\"automation\",\"Payload\":\"payload-雪\"}";

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/sendmessage", MessageJson);
			var Messages = TestExecutor.GetNewMessages();

			// Assert
			Assert.AreEqual(HttpStatusCode.OK, Result.StatusCode);
			Assert.AreEqual(1, Messages.Count);
			Assert.AreEqual("client-α", Messages[0].SenderId);
			Assert.AreEqual("automation", Messages[0].Category);
			Assert.AreEqual("payload-雪", Messages[0].Payload);
		}

		/// <summary>
		/// Prefix-sharing IDs use both legacy routes until enrolled, when only their wire IDs are accepted.
		/// </summary>
		/// <param name="LogicalId">Legacy sender without a complete execution prefix.</param>
		/// <returns>A task that completes after checking message delivery and IP routing.</returns>
		[TestMethod]
		[DataRow("GauntletRpc_Editor")]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdeg_Editor")]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdef-Editor")]
		public async Task PrefixSharingSender_UsesLegacyRoutesUntilEnrolled(string LogicalId)
		{
			const string Category = "EditorEvent";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			int DelegateCalls = 0;
			int ScopedUpdates = 0;
			string? LegacyBody = null;
			TestExecutor.RegisterMessageDelegate(_ => Interlocked.Increment(ref DelegateCalls), LogicalId, Category);
			TestExecutor.RegisterHttpRoute(new RouteMapping(UpdateIpRoute), (Body, _) => LegacyBody = Body);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			string Message(string Sender) => $$"""{"senderid":"{{Sender}}","category":"{{Category}}","payload":"ready"}""";
			string LegacyUpdate = CreateUpdateIpBody(LogicalId, "192.0.2.1");
			async Task CheckLegacyRoutesAsync(int ExpectedCalls)
			{
				Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, SendMessageRoute, Message(LogicalId), TestContext.CancellationToken)).StatusCode);
				Assert.AreEqual(LogicalId, TestExecutor.GetNewMessages().Single().SenderId);
				Assert.AreEqual(ExpectedCalls, Volatile.Read(ref DelegateCalls));
				LegacyBody = null;
				Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, UpdateIpRoute, LegacyUpdate, TestContext.CancellationToken)).StatusCode);
				Assert.AreEqual(LegacyUpdate, LegacyBody);
				Assert.AreEqual(0, Volatile.Read(ref ScopedUpdates));
			}

			await CheckLegacyRoutesAsync(1);
			RpcExecutor.InboundRpcExecution Unrelated = new(["OtherClient"], (_, _) => Interlocked.Increment(ref ScopedUpdates));
			TestExecutor.ActivateInboundRpcExecution(Unrelated);
			await CheckLegacyRoutesAsync(2);

			RpcExecutor.InboundRpcExecution Enrolled = new([LogicalId], (_, _) => Interlocked.Increment(ref ScopedUpdates));
			TestExecutor.ActivateInboundRpcExecution(Enrolled);
			LegacyBody = null;
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, Message(LogicalId), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, UpdateIpRoute, LegacyUpdate, TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(0, TestExecutor.GetNewMessages().Count);
			Assert.AreEqual(2, Volatile.Read(ref DelegateCalls));
			Assert.AreEqual(0, Volatile.Read(ref ScopedUpdates));
			Assert.IsNull(LegacyBody);

			string WireId = TestExecutor.IssueInboundRpcSenderId(Enrolled, LogicalId);
			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, SendMessageRoute, Message(WireId), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(LogicalId, TestExecutor.GetNewMessages().Single().SenderId);
			Assert.AreEqual(3, Volatile.Read(ref DelegateCalls));
			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(WireId, "192.0.2.1"), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(1, Volatile.Read(ref ScopedUpdates));
			Assert.IsNull(LegacyBody);
		}

		/// <summary>
		/// Replacing an execution rejects stale and raw messages. Cleanup by the previous owner leaves the replacement active.
		/// Deactivation blocks delivery until reactivation restores the logical sender for the delegate and queue.
		/// </summary>
		/// <returns>A task that completes after checking message responses, delegate calls and queued senders.</returns>
		[TestMethod]
		public async Task SendMessage_OnlyCurrentClientCanTriggerMatchmakingErrorDelegateOrEnqueue()
		{
			const string ClientId = "SmokeClient";
			const string Category = "MatchmakingEvents.MatchmakingError";
			const string Payload = "Error Code: Canceled | Description: Matchmaking was canceled";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			RpcExecutor.InboundRpcExecution Previous = new([ClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Current = new([ClientId], (_, _) => { });
			TestExecutor.ActivateInboundRpcExecution(Previous);
			string PreviousSender = TestExecutor.IssueInboundRpcSenderId(Previous, ClientId);
			TestExecutor.ActivateInboundRpcExecution(Current);
			TestExecutor.DeactivateInboundRpcExecution(Previous);
			string CurrentSender = TestExecutor.IssueInboundRpcSenderId(Current, ClientId);
			int DelegateCalls = 0;
			TestExecutor.RegisterMessageDelegate(_ => Interlocked.Increment(ref DelegateCalls), ClientId, Category);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			string Message(string Sender) => CreateMessageBody(Sender, Category, Payload);
			Assert.AreNotEqual(PreviousSender, CurrentSender);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, Message(PreviousSender), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, Message(ClientId), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(0, Volatile.Read(ref DelegateCalls));
			Assert.AreEqual(0, TestExecutor.GetNewMessages().Count);

			TestExecutor.DeactivateInboundRpcExecution(Current);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, Message(CurrentSender), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(0, Volatile.Read(ref DelegateCalls));
			Assert.AreEqual(0, TestExecutor.GetNewMessages().Count);
			TestExecutor.ActivateInboundRpcExecution(Current);
			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, SendMessageRoute, Message(CurrentSender), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(1, Volatile.Read(ref DelegateCalls));
			Assert.AreEqual(ClientId, TestExecutor.GetNewMessages().Single().SenderId);
		}

		/// <summary>
		/// After replacement only the current scoped client can update its logical target. Legacy updates pass through unchanged.
		/// Deactivation prevents further updates from the scoped client.
		/// </summary>
		/// <returns>A task that completes after checking IP responses and both update handlers.</returns>
		[TestMethod]
		public async Task UpdateIp_OnlyCurrentClientCanChangeAddress()
		{
			const string ClientId = "ClientRpcTarget_0";
			const string ExtraValue = "extra-value";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			string? UpdatedIp = null;
			string? UpdatedExtra = null;
			string? LegacyBody = null;
			TestExecutor.RegisterHttpRoute(new RouteMapping(UpdateIpRoute), (Body, _) => LegacyBody = Body);
			RpcExecutor.InboundRpcExecution Previous = new(
				[ClientId], (_, _) => Assert.Fail("A previous registry must not handle the update."));
			TestExecutor.ActivateInboundRpcExecution(Previous);
			string PreviousSender = TestExecutor.IssueInboundRpcSenderId(Previous, ClientId);
			RpcExecutor.InboundRpcExecution Current = new([ClientId], (Message, _) =>
			{
				Assert.AreEqual(ClientId, Message[UpdateIpTargetField]);
				UpdatedIp = Message[UpdateIpNewIpField];
				UpdatedExtra = Message.GetValueOrDefault(UpdateIpExtraField);
			});
			TestExecutor.ActivateInboundRpcExecution(Current);
			string CurrentSender = TestExecutor.IssueInboundRpcSenderId(Current, ClientId);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, "/UpdateIP", CreateUpdateIpBody(PreviousSender, "192.0.2.1"), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(ClientId, "192.0.2.1"), TestContext.CancellationToken)).StatusCode);
			Assert.IsNull(UpdatedIp);
			Assert.IsNull(LegacyBody);

			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(CurrentSender, "192.0.2.2", ExtraValue), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual("192.0.2.2", UpdatedIp);
			Assert.AreEqual(ExtraValue, UpdatedExtra);
			Assert.IsNull(LegacyBody);

			string UnscopedMessage = CreateUpdateIpBody("EditorRpcTarget_0", "192.0.2.3");
			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, UpdateIpRoute, UnscopedMessage, TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(UnscopedMessage, LegacyBody);
			TestExecutor.DeactivateInboundRpcExecution(Current);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(CurrentSender, "192.0.2.4"), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual("192.0.2.2", UpdatedIp);
			Assert.AreEqual(UnscopedMessage, LegacyBody);
		}

		/// <summary>
		/// Reissuing one sender's wire ID rejects only that sender's previous ID on both routes.
		/// </summary>
		/// <returns>A task that completes after checking responses before and after a replacement and reactivation.</returns>
		[TestMethod]
		public async Task IssueInboundRpcSenderId_ReplacesOnlyReissuedSender()
		{
			const string ClientA = "ClientA";
			const string ClientB = "ClientB";
			const string Category = "ReissueEvent";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterHttpRoute(new RouteMapping(UpdateIpRoute), (_, _) => { });
			RpcExecutor.InboundRpcExecution Execution = new([ClientA, ClientB], (_, _) => { });
			TestExecutor.ActivateInboundRpcExecution(Execution);
			string WireA1 = TestExecutor.IssueInboundRpcSenderId(Execution, ClientA);
			string WireB1 = TestExecutor.IssueInboundRpcSenderId(Execution, ClientB);
			string WireA2 = TestExecutor.IssueInboundRpcSenderId(Execution, ClientA);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			async Task<HttpStatusCode> SendMessageAsync(string WireId) =>
				(await PostAsync(Client, SendMessageRoute, CreateMessageBody(WireId, Category), TestContext.CancellationToken)).StatusCode;
			async Task<HttpStatusCode> UpdateIpAsync(string WireId) =>
				(await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(WireId, "192.0.2.1"), TestContext.CancellationToken)).StatusCode;

			Assert.AreNotEqual(WireA1, WireA2);
			Assert.AreEqual(HttpStatusCode.Conflict, await SendMessageAsync(WireA1));
			Assert.AreEqual(HttpStatusCode.Conflict, await UpdateIpAsync(WireA1));
			Assert.AreEqual(HttpStatusCode.OK, await SendMessageAsync(WireA2));
			Assert.AreEqual(HttpStatusCode.OK, await UpdateIpAsync(WireA2));
			Assert.AreEqual(HttpStatusCode.OK, await SendMessageAsync(WireB1));
			Assert.AreEqual(HttpStatusCode.OK, await UpdateIpAsync(WireB1));

			TestExecutor.DeactivateInboundRpcExecution(Execution);
			TestExecutor.ActivateInboundRpcExecution(Execution);
			Assert.AreEqual(HttpStatusCode.OK, await SendMessageAsync(WireA2));
			Assert.AreEqual(HttpStatusCode.OK, await UpdateIpAsync(WireA2));
			Assert.AreEqual(HttpStatusCode.OK, await SendMessageAsync(WireB1));
			Assert.AreEqual(HttpStatusCode.OK, await UpdateIpAsync(WireB1));
			Assert.AreEqual(HttpStatusCode.Conflict, await SendMessageAsync(WireA1));
		}

		/// <summary>Starts a request that blocks in its delegate or handler, runs a call on another task, checks that the call is still waiting after <see cref="BlockedCallDelay"/>, then releases the request.</summary>
		/// <param name="StartRequest">Starts the request; its delegate or handler sets <paramref name="Entered"/> and waits on <paramref name="Release"/>.</param>
		/// <param name="CallThatMustWait">Call that must not return while the request is blocked.</param>
		/// <param name="Entered">Set when the request reaches its delegate or handler.</param>
		/// <param name="Release">Set by this helper once the check is done, also on failure.</param>
		/// <param name="WaitDescription">Assertion message naming what the call waits for.</param>
		/// <returns>The status code of the released request, after the call has also returned.</returns>
		private async Task<HttpStatusCode> AssertCallWaitsForBlockedRequestAsync(Func<Task<(HttpStatusCode StatusCode, string Body, string ContentType)>> StartRequest, Action CallThatMustWait, ManualResetEventSlim Entered, ManualResetEventSlim Release, string WaitDescription)
		{
			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? RequestTask = null;
			Task? CallTask = null;
			using ManualResetEventSlim CallWaiting = new(false);
			try
			{
				RequestTask = StartRequest();
				Assert.IsTrue(Entered.Wait(HttpTimeout, TestContext.CancellationToken), "The request should reach its delegate or handler.");
				Assert.IsNotNull(Executor);
				Executor.InboundRpcWaitStarting = CallWaiting.Set;
				CallTask = Task.Run(CallThatMustWait, TestContext.CancellationToken);
				Assert.IsTrue(CallWaiting.Wait(HttpTimeout, TestContext.CancellationToken), WaitDescription);
				await Task.Delay(BlockedCallDelay, TestContext.CancellationToken);
				Assert.IsFalse(CallTask.IsCompleted, WaitDescription);
			}
			finally
			{
				Release.Set();
			}

			Assert.IsNotNull(RequestTask);
			Assert.IsNotNull(CallTask);
			HttpStatusCode StatusCode = (await RequestTask).StatusCode;
			await CallTask.WaitAsync(HttpTimeout, TestContext.CancellationToken);
			Executor.InboundRpcWaitStarting = null;
			return StatusCode;
		}

		/// <summary>
		/// Reissuing a wire ID returns only after a message that was accepted under the previous ID has finished queueing.
		/// </summary>
		/// <returns>A task that completes after the blocked message and the reissue have both finished.</returns>
		[TestMethod]
		public async Task IssueInboundRpcSenderId_WaitsForInFlightMessageFromPreviousId()
		{
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using ManualResetEventSlim Entered = new(false);
			using ManualResetEventSlim Release = new(false);
			RegisterBlockingMessageDelegate(TestExecutor, SmokeClientId, SmokeCategory, Entered, Release);
			RpcExecutor.InboundRpcExecution Execution = new([SmokeClientId], (_, _) => { });
			TestExecutor.ActivateInboundRpcExecution(Execution);
			string FirstWireId = TestExecutor.IssueInboundRpcSenderId(Execution, SmokeClientId);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			string SecondWireId = string.Empty;
			int QueuedAtIssue = -1;

			HttpStatusCode Status = await AssertCallWaitsForBlockedRequestAsync(
				() => PostAsync(Client, SendMessageRoute, CreateMessageBody(FirstWireId, SmokeCategory), TestContext.CancellationToken),
				() =>
				{
					SecondWireId = TestExecutor.IssueInboundRpcSenderId(Execution, SmokeClientId);
					QueuedAtIssue = TestExecutor.GetAllMessageStrings().Count;
				},
				Entered, Release, "Reissuing must wait for the in-flight message.");

			Assert.AreEqual(HttpStatusCode.OK, Status);
			Assert.AreEqual(1, QueuedAtIssue);
			Assert.AreNotEqual(FirstWireId, SecondWireId);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, CreateMessageBody(FirstWireId, SmokeCategory), TestContext.CancellationToken)).StatusCode);
		}

		/// <summary>
		/// Activating a new execution returns only after a scoped message accepted under the previous one has finished queueing.
		/// </summary>
		/// <returns>A task that completes after the blocked message and the activation have both finished.</returns>
		[TestMethod]
		public async Task ActivateInboundRpcExecution_WaitsForInFlightScopedMessage()
		{
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using ManualResetEventSlim Entered = new(false);
			using ManualResetEventSlim Release = new(false);
			RegisterBlockingMessageDelegate(TestExecutor, SmokeClientId, SmokeCategory, Entered, Release);
			RpcExecutor.InboundRpcExecution Current = new([SmokeClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next = new([SmokeClientId], (_, _) => { });
			TestExecutor.ActivateInboundRpcExecution(Current);
			string WireId = TestExecutor.IssueInboundRpcSenderId(Current, SmokeClientId);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			int QueuedAtActivation = -1;

			HttpStatusCode Status = await AssertCallWaitsForBlockedRequestAsync(
				() => PostAsync(Client, SendMessageRoute, CreateMessageBody(WireId, SmokeCategory), TestContext.CancellationToken),
				() =>
				{
					TestExecutor.ActivateInboundRpcExecution(Next);
					QueuedAtActivation = TestExecutor.GetAllMessageStrings().Count;
				},
				Entered, Release, "Activation must wait for the in-flight message.");

			Assert.AreEqual(HttpStatusCode.OK, Status);
			Assert.AreEqual(1, QueuedAtActivation);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, CreateMessageBody(WireId, SmokeCategory), TestContext.CancellationToken)).StatusCode);
		}

		/// <summary>
		/// Activating an execution that enrols a raw sender returns only after a legacy message from that sender has finished queueing.
		/// </summary>
		/// <returns>A task that completes after the blocked message and the activation have both finished.</returns>
		[TestMethod]
		public async Task ActivateInboundRpcExecution_WaitsForInFlightLegacyMessage()
		{
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using ManualResetEventSlim Entered = new(false);
			using ManualResetEventSlim Release = new(false);
			RegisterBlockingMessageDelegate(TestExecutor, SmokeClientId, SmokeCategory, Entered, Release);
			RpcExecutor.InboundRpcExecution Next = new([SmokeClientId], (_, _) => { });
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			int QueuedAtActivation = -1;

			HttpStatusCode Status = await AssertCallWaitsForBlockedRequestAsync(
				() => PostAsync(Client, SendMessageRoute, CreateMessageBody(SmokeClientId, SmokeCategory), TestContext.CancellationToken),
				() =>
				{
					TestExecutor.ActivateInboundRpcExecution(Next);
					QueuedAtActivation = TestExecutor.GetAllMessageStrings().Count;
				},
				Entered, Release, "Activation must wait for the in-flight legacy message.");

			Assert.AreEqual(HttpStatusCode.OK, Status);
			Assert.AreEqual(1, QueuedAtActivation);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, SendMessageRoute, CreateMessageBody(SmokeClientId, SmokeCategory), TestContext.CancellationToken)).StatusCode);
		}

		/// <summary>
		/// Deactivating the current execution returns only after an IP update accepted under it has finished.
		/// </summary>
		/// <returns>A task that completes after the blocked update and the deactivation have both finished.</returns>
		[TestMethod]
		public async Task DeactivateInboundRpcExecution_WaitsForInFlightIpUpdate()
		{
			const string ClientId = "ClientRpcTarget_0";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterHttpRoute(new RouteMapping(UpdateIpRoute), (_, _) => { });
			using ManualResetEventSlim Entered = new(false);
			using ManualResetEventSlim Release = new(false);
			int Sequence = 0;
			int HandlerCompletedAt = 0;
			int DeactivateReturnedAt = 0;
			RpcExecutor.InboundRpcExecution Current = new([ClientId], (_, _) =>
			{
				Entered.Set();
				if (!Release.Wait(HttpTimeout))
				{
					throw new TimeoutException("The blocked IP update handler was not released before the test timeout.");
				}
				HandlerCompletedAt = Interlocked.Increment(ref Sequence);
			});
			TestExecutor.ActivateInboundRpcExecution(Current);
			string WireId = TestExecutor.IssueInboundRpcSenderId(Current, ClientId);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			HttpStatusCode Status = await AssertCallWaitsForBlockedRequestAsync(
				() => PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(WireId, DocumentationIp), TestContext.CancellationToken),
				() =>
				{
					TestExecutor.DeactivateInboundRpcExecution(Current);
					DeactivateReturnedAt = Interlocked.Increment(ref Sequence);
				},
				Entered, Release, "Deactivation must wait for the in-flight IP update.");

			Assert.AreEqual(HttpStatusCode.OK, Status);
			Assert.AreEqual(1, HandlerCompletedAt);
			Assert.AreEqual(2, DeactivateReturnedAt);
			Assert.AreEqual(HttpStatusCode.Conflict, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(WireId, SecondDocumentationIp), TestContext.CancellationToken)).StatusCode);
		}

		/// <summary>
		/// A stuck message whose retired phase passes its timeout is abandoned, not queued, and gets HTTP 409.
		/// </summary>
		/// <returns>A task that completes after the abandoned request finishes and a later request is waited for.</returns>
		[TestMethod]
		public async Task ActivateInboundRpcExecution_StuckMessagePastTimeout_IsAbandonedAndNotQueued()
		{
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.InboundRpcRetireTimeout = TimeSpan.Zero;
			using ManualResetEventSlim Entered = new(false);
			using ManualResetEventSlim Release = new(false);
			RegisterBlockingMessageDelegate(TestExecutor, SmokeClientId, SmokeCategory, Entered, Release);
			RpcExecutor.InboundRpcExecution Current = new([SmokeClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next = new([SmokeClientId], (_, _) => { });
			await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Current), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			string CurrentWireId = await Task.Run(() => TestExecutor.IssueInboundRpcSenderId(Current, SmokeClientId), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? MessageTask = null;
			try
			{
				MessageTask = PostAsync(Client, SendMessageRoute, CreateMessageBody(CurrentWireId, SmokeCategory), TestContext.CancellationToken);
				Assert.IsTrue(Entered.Wait(HttpTimeout, TestContext.CancellationToken), "The message should reach its delegate.");
				await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
				Assert.IsFalse(MessageTask.IsCompleted, "Activation should have abandoned the stuck phase before the delegate was released.");
			}
			finally
			{
				Release.Set();
			}

			Assert.IsNotNull(MessageTask);
			(HttpStatusCode AbandonedStatus, string AbandonedBody, _) = await MessageTask;
			Assert.AreEqual(HttpStatusCode.Conflict, AbandonedStatus);
			Assert.AreEqual(RpcExecutor.AbandonedRpcMessageResponseBody, AbandonedBody);
			Assert.AreEqual(0, TestExecutor.GetNewMessages().Count);

			// Longer than the test waits for the activation, but bounded so a failed test does not leave its task blocked.
			TestExecutor.InboundRpcRetireTimeout = HttpTimeout * 2;
			Entered.Reset();
			Release.Reset();
			string NextWireId = await Task.Run(() => TestExecutor.IssueInboundRpcSenderId(Next, SmokeClientId), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			RpcExecutor.InboundRpcExecution Final = new([SmokeClientId], (_, _) => { });
			HttpStatusCode LaterStatus = await AssertCallWaitsForBlockedRequestAsync(
				() => PostAsync(Client, SendMessageRoute, CreateMessageBody(NextWireId, SmokeCategory), TestContext.CancellationToken),
				() => TestExecutor.ActivateInboundRpcExecution(Final),
				Entered, Release, "A new blocked request under Next must still be waited for.");
			Assert.AreEqual(HttpStatusCode.OK, LaterStatus);
		}

		/// <summary>
		/// A message accepted into a phase that is abandoned before it is dispatched runs no delegate, is not queued and gets HTTP 409.
		/// </summary>
		/// <returns>A task that completes after the held message finishes.</returns>
		[TestMethod]
		public async Task SendMessage_PhaseAbandonedBeforeDispatch_RunsNoDelegateAndIsNotQueued()
		{
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.InboundRpcRetireTimeout = TimeSpan.Zero;
			int DelegateCalls = 0;
			TestExecutor.RegisterMessageDelegate(_ => Interlocked.Increment(ref DelegateCalls), SmokeClientId, SmokeCategory);
			RpcExecutor.InboundRpcExecution Current = new([SmokeClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next = new([SmokeClientId], (_, _) => { });
			await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Current), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			string WireId = await Task.Run(() => TestExecutor.IssueInboundRpcSenderId(Current, SmokeClientId), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			using ManualResetEventSlim Accepted = new(false);
			using ManualResetEventSlim Release = new(false);
			HoldAcceptedRequests(TestExecutor, Accepted, Release);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? MessageTask = null;
			try
			{
				MessageTask = PostAsync(Client, SendMessageRoute, CreateMessageBody(WireId, SmokeCategory), TestContext.CancellationToken);
				Assert.IsTrue(Accepted.Wait(HttpTimeout, TestContext.CancellationToken), "The message should be accepted into the current phase.");
				await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			}
			finally
			{
				Release.Set();
			}

			Assert.IsNotNull(MessageTask);
			(HttpStatusCode Status, string Body, _) = await MessageTask;
			Assert.AreEqual(HttpStatusCode.Conflict, Status);
			Assert.AreEqual(RpcExecutor.AbandonedRpcMessageResponseBody, Body);
			Assert.AreEqual(0, Volatile.Read(ref DelegateCalls), "A message of an abandoned phase must not run its delegates.");
			Assert.AreEqual(0, TestExecutor.GetNewMessages().Count);
		}

		/// <summary>
		/// An IP update accepted into a phase that is abandoned before it is dispatched never reaches the execution's handler and gets HTTP 409.
		/// </summary>
		/// <returns>A task that completes after the held update finishes.</returns>
		[TestMethod]
		public async Task UpdateIp_PhaseAbandonedBeforeDispatch_DoesNotReachHandler()
		{
			const string ClientId = "ClientRpcTarget_0";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.InboundRpcRetireTimeout = TimeSpan.Zero;
			TestExecutor.RegisterHttpRoute(new RouteMapping(UpdateIpRoute), (_, _) => { });
			int HandlerCalls = 0;
			RpcExecutor.InboundRpcExecution Current = new([ClientId], (_, _) => Interlocked.Increment(ref HandlerCalls));
			RpcExecutor.InboundRpcExecution Next = new([ClientId], (_, _) => { });
			await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Current), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			string WireId = await Task.Run(() => TestExecutor.IssueInboundRpcSenderId(Current, ClientId), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			using ManualResetEventSlim Accepted = new(false);
			using ManualResetEventSlim Release = new(false);
			HoldAcceptedRequests(TestExecutor, Accepted, Release);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? UpdateTask = null;
			try
			{
				UpdateTask = PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(WireId, DocumentationIp), TestContext.CancellationToken);
				Assert.IsTrue(Accepted.Wait(HttpTimeout, TestContext.CancellationToken), "The IP update should be accepted into the current phase.");
				await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			}
			finally
			{
				Release.Set();
			}

			Assert.IsNotNull(UpdateTask);
			(HttpStatusCode Status, string Body, _) = await UpdateTask;
			Assert.AreEqual(HttpStatusCode.Conflict, Status);
			Assert.AreEqual(RpcExecutor.AbandonedRpcIpUpdateResponseBody, Body);
			Assert.AreEqual(0, Volatile.Read(ref HandlerCalls), "An IP update of an abandoned phase must not reach its handler.");
		}

		/// <summary>
		/// Expiring an earlier retired phase abandons only that phase and keeps waiting for a later phase still within its own deadline.
		/// </summary>
		/// <returns>A task that completes after both phases finish.</returns>
		[TestMethod]
		public async Task ActivateInboundRpcExecution_EarlierPhaseExpires_LaterPhaseStillWaitedFor()
		{
			const string Category1 = "PhaseOneEvent";
			const string Category2 = "PhaseTwoEvent";
			TimeSpan PhaseTimeout = TimeSpan.FromSeconds(10);
			long TimeoutTicks = (long)(PhaseTimeout.TotalSeconds * Stopwatch.Frequency);
			long Now = 0;

			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.InboundRpcTimestamp = () => Interlocked.Read(ref Now);
			TestExecutor.InboundRpcRetireTimeout = PhaseTimeout;
			using ManualResetEventSlim Entered1 = new(false);
			using ManualResetEventSlim Release1 = new(false);
			using ManualResetEventSlim Entered2 = new(false);
			using ManualResetEventSlim Release2 = new(false);
			RegisterBlockingMessageDelegate(TestExecutor, SmokeClientId, Category1, Entered1, Release1);
			RegisterBlockingMessageDelegate(TestExecutor, SmokeClientId, Category2, Entered2, Release2);

			RpcExecutor.InboundRpcExecution Start = new([SmokeClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next1 = new([SmokeClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next2 = new([SmokeClientId], (_, _) => { });
			await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Start), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			string StartWireId = await Task.Run(() => TestExecutor.IssueInboundRpcSenderId(Start, SmokeClientId), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			string Next1WireId = await Task.Run(() => TestExecutor.IssueInboundRpcSenderId(Next1, SmokeClientId), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
			Assert.AreEqual(0, TestExecutor.RetiredInboundRpcPhaseCount);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? Message1Task = null;
			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? Message2Task = null;
			Task? WaiterA = null;
			Task? WaiterB = null;
			try
			{
				Message1Task = PostAsync(Client, SendMessageRoute, CreateMessageBody(StartWireId, Category1), TestContext.CancellationToken);
				Assert.IsTrue(Entered1.Wait(HttpTimeout, TestContext.CancellationToken), "Message 1 should reach its delegate.");
				WaiterA = Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next1), TestContext.CancellationToken);
				Assert.IsTrue(SpinWait.SpinUntil(() => TestExecutor.RetiredInboundRpcPhaseCount == 1, HttpTimeout), "Phase 0 should be retired.");

				Interlocked.Exchange(ref Now, TimeoutTicks / 2);
				Message2Task = PostAsync(Client, SendMessageRoute, CreateMessageBody(Next1WireId, Category2), TestContext.CancellationToken);
				Assert.IsTrue(Entered2.Wait(HttpTimeout, TestContext.CancellationToken), "Message 2 should reach its delegate.");
				WaiterB = Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next2), TestContext.CancellationToken);
				Assert.IsTrue(SpinWait.SpinUntil(() => TestExecutor.RetiredInboundRpcPhaseCount == 2, HttpTimeout), "Phase 1 should also be retired.");

				Interlocked.Exchange(ref Now, TimeoutTicks + 1);
				Release1.Set();
				(HttpStatusCode Status1, string Body1, _) = await Message1Task;
				Assert.AreEqual(HttpStatusCode.Conflict, Status1);
				Assert.AreEqual(RpcExecutor.AbandonedRpcMessageResponseBody, Body1);
				Assert.AreEqual(0, TestExecutor.GetNewMessages().Count);

				await Task.Delay(BlockedCallDelay, TestContext.CancellationToken);
				Assert.IsFalse(WaiterA.IsCompleted, "Waiter A must keep waiting for unexpired phase 1.");
				Assert.IsFalse(WaiterB.IsCompleted, "Waiter B must keep waiting for unexpired phase 1.");
				Assert.AreEqual(1, TestExecutor.RetiredInboundRpcPhaseCount);
			}
			finally
			{
				Release1.Set();
				Release2.Set();
			}

			Assert.IsNotNull(Message2Task);
			Assert.IsNotNull(WaiterA);
			Assert.IsNotNull(WaiterB);
			Assert.AreEqual(HttpStatusCode.OK, (await Message2Task).StatusCode);
			Assert.AreEqual(1, TestExecutor.GetNewMessages().Count);
			await WaiterA.WaitAsync(HttpTimeout, TestContext.CancellationToken);
			await WaiterB.WaitAsync(HttpTimeout, TestContext.CancellationToken);
			Assert.AreEqual(0, TestExecutor.RetiredInboundRpcPhaseCount);
		}

		/// <summary>
		/// Verifies that <see cref="RpcExecutor.GetLogicalRpcSenderId"/> unwraps valid scoped wire IDs and leaves raw IDs unchanged.
		/// </summary>
		/// <param name="SenderId">Raw or wire sender ID.</param>
		/// <param name="Expected">Expected logical sender ID.</param>
		[TestMethod]
		[DataRow("SmokeClient", "SmokeClient")]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdef_SmokeClient", "SmokeClient")]
		[DataRow("GauntletRpc_SmokeClient", "GauntletRpc_SmokeClient")]
		[DataRow(null, null)]
		public void GetLogicalRpcSenderId_UnwrapsScopedAndPreservesRaw(string? SenderId, string? Expected)
		{
			Assert.AreEqual(Expected, RpcExecutor.GetLogicalRpcSenderId(SenderId));
		}

		/// <summary>
		/// Verifies that <see cref="RpcExecutor.IsRpcSenderOf"/> matches raw and scoped forms of a logical sender ID.
		/// </summary>
		/// <param name="SenderId">Candidate sender ID.</param>
		/// <param name="LogicalSenderId">Logical sender ID to match.</param>
		/// <param name="Expected">Whether the candidate belongs to the logical sender.</param>
		[TestMethod]
		[DataRow("SmokeClient", "SmokeClient", true)]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdef_SmokeClient", "SmokeClient", true)]
		[DataRow("smokeclient", "SmokeClient", true)]
		[DataRow("GauntletRpc_SmokeClient", "SmokeClient", false)]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdeg_SmokeClient", "SmokeClient", false)]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdef-SmokeClient", "SmokeClient", false)]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcde_SmokeClient", "SmokeClient", false)]
		[DataRow("SmokeClient2", "SmokeClient", false)]
		[DataRow("XSmokeClient", "SmokeClient", false)]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdef_SmokeClient2", "SmokeClient", false)]
		[DataRow("GauntletRpc_0123456789abcdef0123456789abcdef__SmokeClient", "SmokeClient", false)]
		[DataRow(null, "SmokeClient", false)]
		[DataRow("SmokeClient", "", false)]
		public void IsRpcSenderOf_MatchesRawAndScopedForms(string? SenderId, string LogicalSenderId, bool Expected)
		{
			Assert.AreEqual(Expected, RpcExecutor.IsRpcSenderOf(SenderId, LogicalSenderId));
		}

		/// <summary>
		/// Verifies that wire IDs issued by <see cref="RpcExecutor.IssueInboundRpcSenderId"/> match their logical sender via <see cref="RpcExecutor.IsRpcSenderOf"/>.
		/// </summary>
		[TestMethod]
		public void IsRpcSenderOf_MatchesIssuedWireSenderId()
		{
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			RpcExecutor.InboundRpcExecution Execution = new([SmokeClientId], (_, _) => { });
			string WireId = TestExecutor.IssueInboundRpcSenderId(Execution, SmokeClientId);
			Assert.IsTrue(RpcExecutor.IsRpcSenderOf(WireId, SmokeClientId));
			Assert.AreEqual(SmokeClientId, RpcExecutor.GetLogicalRpcSenderId(WireId));
		}

		/// <summary>
		/// Verifies that <see cref="RpcExecutor.CommandLineHasRpcSender"/> finds raw and scoped -rpcsenderid arguments.
		/// </summary>
		/// <param name="CommandLine">Command line to search.</param>
		/// <param name="LogicalSenderId">Logical sender ID to match.</param>
		/// <param name="Expected">Whether the command line carries the sender.</param>
		[TestMethod]
		[DataRow("-a -rpcsenderid=SmokeClient -b", "SmokeClient", true)]
		[DataRow("-a -rpcsenderid=GauntletRpc_0123456789abcdef0123456789abcdef_SmokeClient", "SmokeClient", true)]
		[DataRow("-RpcSenderId=SmokeClient", "SmokeClient", true)]
		[DataRow("-rpcsenderid=SmokeClient2", "SmokeClient", false)]
		[DataRow("-rpcsenderid=GauntletRpc_0123456789abcdef0123456789abcdef_SmokeClient2", "SmokeClient", false)]
		[DataRow("-rpcsenderid=GauntletRpc_SmokeClient", "SmokeClient", false)]
		[DataRow("-otherid=SmokeClient", "SmokeClient", false)]
		public void CommandLineHasRpcSender_FindsRawAndScopedArgument(string CommandLine, string LogicalSenderId, bool Expected)
		{
			Assert.AreEqual(Expected, RpcExecutor.CommandLineHasRpcSender(CommandLine, LogicalSenderId));
		}

		/// <summary>
		/// Verifies that overriding <see cref="RpcTargetRegistry.ApplyTargetIpUpdate"/> receives both unscoped and scoped IP updates.
		/// </summary>
		/// <returns>A task that completes after both updates are observed.</returns>
		[TestMethod]
		public async Task ApplyTargetIpUpdateOverride_ReceivesScopedAndUnscopedUpdates()
		{
			Assert.IsTrue(typeof(RpcTargetRegistry).GetMethod(nameof(RpcTargetRegistry.ApplyTargetIpUpdate))!.IsVirtual);
			RecordingTargetRegistry Registry = (RecordingTargetRegistry)RuntimeHelpers.GetUninitializedObject(typeof(RecordingTargetRegistry));
			GC.SuppressFinalize(Registry);
			Registry.RecordedTargets = [];

			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterHttpRoute(RpcExecutor.UpdateIpRoute, Registry.UpdateTargetIp, true);
			RpcExecutor.InboundRpcExecution Execution = new([SmokeClientId], Registry.ApplyTargetIpUpdate);
			TestExecutor.ActivateInboundRpcExecution(Execution);
			string WireId = TestExecutor.IssueInboundRpcSenderId(Execution, SmokeClientId);
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody("EditorRpcTarget_0", DocumentationIp), TestContext.CancellationToken)).StatusCode);
			Assert.AreEqual(HttpStatusCode.OK, (await PostAsync(Client, UpdateIpRoute, CreateUpdateIpBody(WireId, SecondDocumentationIp), TestContext.CancellationToken)).StatusCode);
			Assert.IsTrue(Registry.RecordedTargets.SequenceEqual(["EditorRpcTarget_0", SmokeClientId]));
		}

		private sealed class RecordingTargetRegistry : RpcTargetRegistry
		{
			public List<string> RecordedTargets = [];

			public override void ApplyTargetIpUpdate(IReadOnlyDictionary<string, string> Message, ResponseData CallResponse)
			{
				RecordedTargets.Add(Message[UpdateIpTargetField]);
				CallResponse.ResponseCode = (int)HttpStatusCode.OK;
			}
		}

		/// <summary>
		/// A request for the new execution is served while activation is still waiting for a request of the previous one.
		/// </summary>
		/// <returns>A task that completes after the new request is served and the blocked one has finished.</returns>
		[TestMethod]
		public async Task ActivateInboundRpcExecution_DoesNotBlockRequestsForNewExecution()
		{
			const string ClientId = "SmokeClient";
			const string BlockedCategory = "BlockedEvent";
			const string FreeCategory = "FreeEvent";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using ManualResetEventSlim Entered = new(false);
			using ManualResetEventSlim Release = new(false);
			RegisterBlockingMessageDelegate(TestExecutor, ClientId, BlockedCategory, Entered, Release);
			int FreeDelegateCalls = 0;
			TestExecutor.RegisterMessageDelegate(_ => Interlocked.Increment(ref FreeDelegateCalls), ClientId, FreeCategory);
			RpcExecutor.InboundRpcExecution Current = new([ClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next = new([ClientId], (_, _) => { });
			string CurrentWireId = TestExecutor.IssueInboundRpcSenderId(Current, ClientId);
			string NextWireId = TestExecutor.IssueInboundRpcSenderId(Next, ClientId);
			TestExecutor.ActivateInboundRpcExecution(Current);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>? BlockedTask = null;
			Task? ActivationTask = null;

			try
			{
				BlockedTask = PostAsync(Client, SendMessageRoute, CreateMessageBody(CurrentWireId, BlockedCategory), TestContext.CancellationToken);
				Assert.IsTrue(Entered.Wait(HttpTimeout, TestContext.CancellationToken), "The message should reach its delegate.");
				ActivationTask = Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next), TestContext.CancellationToken);

				// The new ID is rejected until the activation has replaced the current execution.
				HttpStatusCode Status = HttpStatusCode.Conflict;
				Stopwatch Timer = Stopwatch.StartNew();
				while (Status == HttpStatusCode.Conflict && Timer.Elapsed < HttpTimeout)
				{
					Status = (await PostAsync(Client, SendMessageRoute, CreateMessageBody(NextWireId, FreeCategory), TestContext.CancellationToken)).StatusCode;
					if (Status == HttpStatusCode.Conflict)
					{
						await Task.Delay(10, TestContext.CancellationToken);
					}
				}

				Assert.AreEqual(HttpStatusCode.OK, Status);
				Assert.AreEqual(1, Volatile.Read(ref FreeDelegateCalls));
				Assert.IsFalse(ActivationTask.IsCompleted, "Activation must still be waiting for the blocked message.");
			}
			finally
			{
				Release.Set();
			}

			Assert.IsNotNull(BlockedTask);
			Assert.IsNotNull(ActivationTask);
			Assert.AreEqual(HttpStatusCode.OK, (await BlockedTask).StatusCode);
			await ActivationTask.WaitAsync(HttpTimeout, TestContext.CancellationToken);
		}

		/// <summary>
		/// A message delegate that throws must not leave a later activation waiting for it.
		/// </summary>
		/// <returns>A task that completes after the failed request and the activation have both finished.</returns>
		[TestMethod]
		public async Task MessageDelegateThatThrows_DoesNotBlockLaterActivation()
		{
			const string ClientId = "SmokeClient";
			const string Category = "ThrowingEvent";
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterMessageDelegate(_ => throw new InvalidOperationException("Expected test failure."), ClientId, Category);
			RpcExecutor.InboundRpcExecution Current = new([ClientId], (_, _) => { });
			RpcExecutor.InboundRpcExecution Next = new([ClientId], (_, _) => { });
			TestExecutor.ActivateInboundRpcExecution(Current);
			string WireId = TestExecutor.IssueInboundRpcSenderId(Current, ClientId);
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			using GauntletLogCapture Capture = new("Call to " + SendMessageRoute);

			Assert.AreEqual(HttpStatusCode.InternalServerError, (await PostAsync(Client, SendMessageRoute, CreateMessageBody(WireId, Category), TestContext.CancellationToken)).StatusCode);
			await Task.Run(() => TestExecutor.ActivateInboundRpcExecution(Next), TestContext.CancellationToken).WaitAsync(HttpTimeout, TestContext.CancellationToken);
		}

		[TestMethod]
		public async Task RegisteredRoute_MixedCaseRequestPath_DispatchesCaseInsensitively()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterHttpRoute(new RouteMapping("/case-sensitive-looking"), (_, Response) =>
			{
				Response.ResponseBody = "matched";
			});
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/CaSe-SeNsItIvE-LoOkInG", string.Empty);

			// Assert
			Assert.AreEqual(HttpStatusCode.OK, Result.StatusCode);
			Assert.AreEqual("matched", Result.Body);
		}

		[TestMethod]
		public async Task RouteOverrideThenDeregister_ChangesDispatchAtRuntime()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			var Mapping = new RouteMapping("/mutable");
			TestExecutor.RegisterHttpRoute(Mapping, (_, Response) => Response.ResponseBody = "original");
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			(HttpStatusCode StatusCode, string Body, string ContentType) OriginalResult = await PostAsync(Client, "/mutable", string.Empty);
			TestExecutor.RegisterHttpRoute(new RouteMapping("/mutable"), (_, Response) => Response.ResponseBody = "override", true);
			(HttpStatusCode StatusCode, string Body, string ContentType) OverrideResult = await PostAsync(Client, "/mutable", string.Empty);
			TestExecutor.DeregisterHttpRoute(new RouteMapping("/mutable"));
			(HttpStatusCode StatusCode, string Body, string ContentType) DeregisteredResult = await PostAsync(Client, "/mutable", string.Empty);

			// Assert
			Assert.AreEqual(HttpStatusCode.OK, OriginalResult.StatusCode);
			Assert.AreEqual("original", OriginalResult.Body);
			Assert.AreEqual(HttpStatusCode.OK, OverrideResult.StatusCode);
			Assert.AreEqual("override", OverrideResult.Body);
			Assert.AreEqual(HttpStatusCode.NotFound, DeregisteredResult.StatusCode);
			Assert.AreEqual("This endpoint is not handled", DeregisteredResult.Body);
		}

		[TestMethod]
		public async Task ConcurrentRequests_ReceiveIndependentStatusAndBodies()
		{
			// Arrange
			const int RequestCount = 8;
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using var RequestsEntered = new CountdownEvent(RequestCount);
			using var ReleaseRequests = new ManualResetEventSlim(false);
			TestExecutor.RegisterHttpRoute(new RouteMapping("/concurrent"), (Body, Response) =>
			{
				RequestsEntered.Signal();
				if (!ReleaseRequests.Wait(HttpTimeout))
				{
					throw new TimeoutException("Concurrent relay requests did not overlap before the test timeout.");
				}

				int RequestIndex = int.Parse(Body, CultureInfo.InvariantCulture);
				Response.ResponseCode = RequestIndex % 2 == 0
					? (int)HttpStatusCode.Created
					: (int)HttpStatusCode.Accepted;
				Response.ResponseBody = $"response-{RequestIndex}";
			});
			using HttpClient Client = StartAndCreateClient(TestExecutor);

			// Act
			Task<(HttpStatusCode StatusCode, string Body, string ContentType)>[] PendingResponses = Enumerable.Range(0, RequestCount)
				.Select(Index => PostAsync(Client, "/concurrent", Index.ToString(CultureInfo.InvariantCulture)))
				.ToArray();
			bool AllRequestsEntered = RequestsEntered.Wait(HttpTimeout);
			ReleaseRequests.Set();
			(HttpStatusCode StatusCode, string Body, string ContentType)[] Results = await Task.WhenAll(PendingResponses);

			// Assert
			Assert.IsTrue(AllRequestsEntered, "All requests should reach the delegate concurrently.");
			for (int Index = 0; Index < RequestCount; Index++)
			{
				HttpStatusCode ExpectedStatus = Index % 2 == 0 ? HttpStatusCode.Created : HttpStatusCode.Accepted;
				Assert.AreEqual(ExpectedStatus, Results[Index].StatusCode, $"Unexpected status for request {Index}.");
				Assert.AreEqual($"response-{Index}", Results[Index].Body, $"Unexpected body for request {Index}.");
			}
		}

		[TestMethod]
		public async Task StartListenThread_CalledTwice_IsIdempotentAndKeepsServing()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.RegisterHttpRoute(new RouteMapping("/health"), (_, Response) => Response.ResponseBody = "healthy");
			TestExecutor.StartListenThread();
			IPEndPoint FirstEndpoint = TestExecutor.BoundEndpoint;

			// Act
			TestExecutor.StartListenThread();
			IPEndPoint SecondEndpoint = TestExecutor.BoundEndpoint;
			using HttpClient Client = CreateClient(SecondEndpoint);
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/health", string.Empty);

			// Assert
			Assert.AreEqual(FirstEndpoint, SecondEndpoint);
			Assert.AreEqual(HttpStatusCode.OK, Result.StatusCode);
			Assert.AreEqual("healthy", Result.Body);
		}

		[TestMethod]
		public void ShutdownListenThread_CalledTwice_IsIdempotentAndClearsBoundEndpoint()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.StartListenThread();
			Assert.IsNotNull(TestExecutor.BoundEndpoint);

			// Act
			TestExecutor.ShutdownListenThread();
			TestExecutor.ShutdownListenThread();

			// Assert
			Assert.IsNull(TestExecutor.BoundEndpoint);
		}

		[TestMethod]
		public async Task ShutdownListenThread_InFlightRequest_CompletesWithinBound()
		{
			// Arrange
			TimeSpan ShutdownCompletionTimeout = TimeSpan.FromSeconds(8);
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			using var RequestEntered = new ManualResetEventSlim(false);
			using var ReleaseRequest = new ManualResetEventSlim(false);
			TestExecutor.RegisterHttpRoute(new RouteMapping("/in-flight"), (_, Response) =>
			{
				RequestEntered.Set();
				if (!ReleaseRequest.Wait(TimeSpan.FromSeconds(30)))
				{
					throw new TimeoutException("The in-flight request was not released before the delegate timeout.");
				}
				Response.ResponseBody = "released";
			});
			using HttpClient Client = StartAndCreateClient(TestExecutor);
			Task<(HttpStatusCode StatusCode, string Body, string ContentType)> RequestTask =
				PostAsync(Client, "/in-flight", string.Empty);
			Task? ShutdownTask = null;
			bool ShutdownCompletedWithinBound = false;
			Stopwatch ShutdownTimer = new Stopwatch();

			try
			{
				Assert.IsTrue(RequestEntered.Wait(HttpTimeout), "The request should enter the blocking route delegate.");

				// Act
				ShutdownTimer.Start();
				ShutdownTask = Task.Run(TestExecutor.ShutdownListenThread);
				try
				{
					await ShutdownTask.WaitAsync(ShutdownCompletionTimeout);
					ShutdownCompletedWithinBound = true;
				}
				catch (TimeoutException)
				{
					// Assert after cleanup so the delegate and request task are never leaked.
				}
				finally
				{
					ShutdownTimer.Stop();
				}
			}
			finally
			{
				ReleaseRequest.Set();
				try
				{
					await RequestTask;
				}
				catch (Exception)
				{
					// Shutdown may terminate the in-flight connection; observing that fault is sufficient.
				}

				if (ShutdownTask != null && !ShutdownTask.IsCompleted)
				{
					try
					{
						await ShutdownTask.WaitAsync(HttpTimeout);
					}
					catch (Exception)
					{
						// Preserve the bounded assertion below without leaking an unobserved task fault.
					}
				}
			}

			// Assert
			Assert.IsTrue(ShutdownCompletedWithinBound,
				$"Shutdown should complete within {ShutdownCompletionTimeout}, but took at least {ShutdownTimer.Elapsed}.");
			Assert.IsNull(TestExecutor.BoundEndpoint);
		}

		[TestMethod]
		public async Task StartAfterShutdown_BindsNewPortAndServesRequests()
		{
			// Arrange
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, 0));
			TestExecutor.StartListenThread();
			IPEndPoint FirstEndpoint = TestExecutor.BoundEndpoint;
			TestExecutor.ShutdownListenThread();
			Assert.IsNull(TestExecutor.BoundEndpoint);

			using var FirstPortGuard = new TcpListener(IPAddress.Loopback, FirstEndpoint.Port);
			FirstPortGuard.Start();

			// Act
			TestExecutor.StartListenThread();
			IPEndPoint SecondEndpoint = TestExecutor.BoundEndpoint;
			using HttpClient Client = CreateClient(SecondEndpoint);
			(HttpStatusCode StatusCode, string Body, string ContentType) Result = await PostAsync(Client, "/not-registered", string.Empty);

			// Assert
			Assert.AreNotEqual(FirstEndpoint.Port, SecondEndpoint.Port);
			Assert.AreNotEqual(0, SecondEndpoint.Port);
			Assert.AreEqual(HttpStatusCode.NotFound, Result.StatusCode);
			Assert.AreEqual("This endpoint is not handled", Result.Body);
		}

		[TestMethod]
		public void StartListenThread_OccupiedExplicitPort_FailsFastWithDescriptiveException()
		{
			// Arrange
			using var OccupiedPortListener = new TcpListener(IPAddress.Loopback, 0);
			OccupiedPortListener.Start();
			int OccupiedPort = ((IPEndPoint)OccupiedPortListener.LocalEndpoint).Port;
			RpcExecutor TestExecutor = CreateExecutor(new IPEndPoint(IPAddress.Loopback, OccupiedPort));
			Stopwatch StartupTimer = Stopwatch.StartNew();

			// Act
			InvalidOperationException Exception = Assert.ThrowsExactly<InvalidOperationException>(TestExecutor.StartListenThread);
			StartupTimer.Stop();

			// Assert
			Assert.IsTrue(StartupTimer.Elapsed < TimeSpan.FromSeconds(5),
				$"Occupied-port startup should fail fast, but took {StartupTimer.Elapsed}.");
			StringAssert.Contains(Exception.Message, $"http://{IPAddress.Loopback}:{OccupiedPort}/");
			StringAssert.Contains(Exception.Message, $"port {OccupiedPort}");
			Assert.IsNotNull(Exception.InnerException);
		}

		[TestMethod]
		public void GetListenEndpoint_WithoutOverride_AgreesWithAdvertisedProductionAddress()
		{
			// The production branch (EndpointOverride == null) is otherwise untested: every other
			// test here binds loopback:0. Nothing is started, so the fixed port is never occupied —
			// this only pins the address contract.
			//
			// What matters is that the endpoint the relay would bind and the "ip:port" string handed
			// to every target as -externalrpclistenaddress come from the SAME resolution. Fortnite
			// calls GetListenAddressAndPort() from ~20 sites during role setup, before the bind, so
			// if that resolution were re-run per call a NIC change between calls could advertise an
			// address the relay never bound.
			RpcExecutor ProductionExecutor = new RpcExecutor(null);

			IPEndPoint Endpoint = ProductionExecutor.GetListenEndpoint();
			string AdvertisedAddress = RpcExecutor.GetListenAddressAndPort();

			Assert.AreEqual(AdvertisedAddress, $"{Endpoint.Address}:{Endpoint.Port}",
				"The bound endpoint and the address advertised to targets must not diverge.");
			Assert.AreEqual(AddressFamily.InterNetwork, Endpoint.Address.AddressFamily,
				"Production discovery should resolve an IPv4 address.");
			Assert.AreNotEqual(0, Endpoint.Port, "Production binds a fixed port, never an ephemeral one.");

			// Repeated resolution must be stable — the ~20 call sites each call this independently.
			Assert.AreEqual(AdvertisedAddress, RpcExecutor.GetListenAddressAndPort());
			Assert.AreEqual(Endpoint, ProductionExecutor.GetListenEndpoint());
		}

		private RpcExecutor CreateExecutor(IPEndPoint Endpoint)
		{
			Assert.IsNull(Executor, "Each test must create only one RpcExecutor.");
			Executor = new RpcExecutor(Endpoint);
			return Executor;
		}

		private static HttpClient StartAndCreateClient(RpcExecutor Executor)
		{
			Executor.StartListenThread();
			return CreateClient(Executor.BoundEndpoint);
		}

		private static HttpClient CreateClient(IPEndPoint Endpoint)
		{
			Assert.IsNotNull(Endpoint, "The executor should expose a bound endpoint after startup.");
			Assert.AreNotEqual(0, Endpoint.Port, "Kestrel should resolve loopback port 0 to a concrete port.");
			return new HttpClient
			{
				BaseAddress = new Uri($"http://{Endpoint.Address}:{Endpoint.Port}/"),
				Timeout = HttpTimeout,
			};
		}

		private static async Task<(HttpStatusCode StatusCode, string Body, string ContentType)> PostAsync(HttpClient Client, string Path, string Body, CancellationToken CancelToken = default)
		{
			using var Content = new StringContent(Body, Encoding.UTF8, "text/plain");
			using HttpResponseMessage Response = await Client.PostAsync(Path, Content, CancelToken);
			string ResponseBody = await Response.Content.ReadAsStringAsync(CancelToken);
			string ContentType = Response.Content.Headers.ContentType?.ToString() ?? string.Empty;
			return (Response.StatusCode, ResponseBody, ContentType);
		}

		/// <summary>
		/// Builds a JSON IP update body.
		/// </summary>
		/// <param name="Target">Target ID, either a logical or a wire ID.</param>
		/// <param name="NewIp">New IP address for the target.</param>
		/// <param name="Extra">Optional additional field value, included only when not null.</param>
		/// <returns>The JSON body.</returns>
		private static string CreateUpdateIpBody(string Target, string NewIp, string? Extra = null)
		{
			Dictionary<string, string> Body = new()
			{
				[UpdateIpTargetField] = Target,
				[UpdateIpNewIpField] = NewIp,
			};
			if (Extra is not null)
			{
				Body[UpdateIpExtraField] = Extra;
			}
			return JsonSerializer.Serialize(Body);
		}

		/// <summary>
		/// Builds a JSON RPC message body.
		/// </summary>
		/// <param name="SenderId">Sender ID, either a logical or a wire ID.</param>
		/// <param name="Category">Message category.</param>
		/// <param name="Payload">Message payload.</param>
		/// <returns>The JSON body.</returns>
		private static string CreateMessageBody(string SenderId, string Category, string Payload = "ready") =>
			JsonSerializer.Serialize(new Dictionary<string, string>
			{
				["senderid"] = SenderId,
				["category"] = Category,
				["payload"] = Payload,
			});

		/// <summary>
		/// Holds every accepted request after it enters its phase and before it is dispatched, until released.
		/// </summary>
		/// <param name="TestExecutor">Executor whose accepted requests are held.</param>
		/// <param name="Accepted">Set when a request is accepted.</param>
		/// <param name="Release">Event the held request waits on.</param>
		private static void HoldAcceptedRequests(RpcExecutor TestExecutor, ManualResetEventSlim Accepted, ManualResetEventSlim Release)
		{
			TestExecutor.InboundRpcRequestAccepted = () =>
			{
				Accepted.Set();
				if (!Release.Wait(HttpTimeout))
				{
					throw new TimeoutException("The held request was not released before the test timeout.");
				}
			};
		}

		/// <summary>
		/// Registers a message delegate that signals when it is entered and then blocks until released.
		/// </summary>
		/// <param name="TestExecutor">Executor to register the delegate on.</param>
		/// <param name="SenderId">Logical sender the delegate filters on.</param>
		/// <param name="Category">Category the delegate filters on.</param>
		/// <param name="Entered">Set when the delegate starts.</param>
		/// <param name="Release">Event the delegate waits on.</param>
		private static void RegisterBlockingMessageDelegate(RpcExecutor TestExecutor, string SenderId, string Category, ManualResetEventSlim Entered, ManualResetEventSlim Release)
		{
			TestExecutor.RegisterMessageDelegate(_ =>
			{
				Entered.Set();
				if (!Release.Wait(HttpTimeout))
				{
					throw new TimeoutException("The blocked message delegate was not released before the test timeout.");
				}
			}, SenderId, Category);
		}

		/// <summary>
		/// Declares a Content-Length without materialising a buffer of that size. Used to drive the
		/// oversized-body rejection, where the point is the declared length rather than the bytes:
		/// paired with Expect: 100-continue the server rejects on the header and
		/// <see cref="SerializeToStreamAsync"/> is never reached. It still writes real bytes in
		/// small chunks if a server does ask for the body, so the content stays well-formed.
		/// </summary>
		private sealed class DeclaredLengthContent : HttpContent
		{
			private const int ChunkSize = 64 * 1024;
			private readonly long DeclaredLength;

			public DeclaredLengthContent(long InDeclaredLength)
			{
				DeclaredLength = InDeclaredLength;
			}

			protected override async Task SerializeToStreamAsync(Stream TargetStream, TransportContext? Context)
			{
				byte[] Chunk = new byte[ChunkSize];
				Array.Fill(Chunk, (byte)'x');
				for (long Remaining = DeclaredLength; Remaining > 0; Remaining -= ChunkSize)
				{
					await TargetStream.WriteAsync(Chunk.AsMemory(0, (int)Math.Min(ChunkSize, Remaining)));
				}
			}

			protected override bool TryComputeLength(out long Length)
			{
				Length = DeclaredLength;
				return true;
			}
		}

		private sealed class SlowRequestBodyContent : HttpContent
		{
			private readonly byte[] FirstChunk;
			private readonly byte[] SecondChunk;

			public SlowRequestBodyContent(string InFirstChunk, string InSecondChunk)
			{
				FirstChunk = Encoding.UTF8.GetBytes(InFirstChunk);
				SecondChunk = Encoding.UTF8.GetBytes(InSecondChunk);
			}

			protected override async Task SerializeToStreamAsync(Stream Stream, TransportContext? Context)
			{
				await Stream.WriteAsync(FirstChunk);
				await Stream.FlushAsync();
				await Task.Delay(TimeSpan.FromSeconds(7));
				await Stream.WriteAsync(SecondChunk);
			}

			protected override bool TryComputeLength(out long Length)
			{
				Length = FirstChunk.Length + SecondChunk.Length;
				return true;
			}
		}

		/// <summary>Wraps Gauntlet.Log's sink for its lifetime and completes with the level and text of the first line containing the marker.</summary>
		private sealed class GauntletLogCapture : Logging.ILogger, IDisposable
		{
			private static readonly SemaphoreSlim OneAtATime = new SemaphoreSlim(1, 1);
			private readonly string Marker;
			private readonly Logging.ILogger Inner;
			private readonly TaskCompletionSource<(Logging.LogLevel Level, string Line)> Match =
				new TaskCompletionSource<(Logging.LogLevel Level, string Line)>(TaskCreationOptions.RunContinuationsAsynchronously);

			public Task<(Logging.LogLevel Level, string Line)> FirstMatch => Match.Task;

			public GauntletLogCapture(string InMarker)
			{
				OneAtATime.Wait();
				Marker = InMarker;
				Inner = global::Gauntlet.Log.Logger;
				global::Gauntlet.Log.Logger = this;
			}

			public void Dispose()
			{
				global::Gauntlet.Log.Logger = Inner;
				OneAtATime.Release();
			}

			public IDisposable? BeginScope<TState>(TState State) where TState : notnull => Inner.BeginScope(State);

			public bool IsEnabled(Logging.LogLevel Level) => Inner.IsEnabled(Level);

			public void Log<TState>(Logging.LogLevel Level, Logging.EventId EventId, TState State, Exception? Exception, Func<TState, Exception?, string> Formatter)
			{
				string Line = Formatter(State, Exception);
				if (Line.Contains(Marker, StringComparison.Ordinal))
				{
					// The line under test is the assertion's, not the test log's: a Warning provoked on purpose must not colour the run
					Match.TrySetResult((Level, Line));
					return;
				}
				Inner.Log(Level, EventId, State, Exception, Formatter);
			}
		}
	}
}
