// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Containers/Ticker.h"
#include "Containers/UnrealString.h"
#include "Misc/AutomationTest.h"
#include "Misc/Optional.h"
#include "Misc/ScopeExit.h"
#include "Templates/SharedPointer.h"
#include "Templates/UniquePtr.h"
#include "Templates/ValueOrError.h"
#include "UObject/Class.h"
#include "UObject/StrProperty.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

#include "AIAssistantConversationTypes.h"
#include "AIAssistantInstance.h"
#include "AIAssistantInstanceState.h"
#include "AIAssistantMessageUtils.h"
#include "AIAssistantMessages.h"
#include "AIAssistantSubsystem.h"
#include "AIAssistantWebApplication.h"
#include "Tests/AIAssistantTestFlags.h"
#include "Tests/AIAssistantTestObject.h"

#include "AsyncFunctionResult/AsyncFunctionResultFutureHandler.h"
#include "AsyncFunctionResult/AsyncFunctionResultString.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace UE::AIAssistant
{
	using namespace EditorTests;

	class FAIAssistantInstanceAccessor
	{
	public:
		static void Bind(
			UAIAssistantInstance& Instance, FSimpleMulticastDelegate& UnbindDelegate)
		{
			Instance.Bind(UnbindDelegate);
		}

		static void BindToWebApplication(
			UAIAssistantInstance& Instance, TSharedRef<FWebApplication> NewWebApplication)
		{
			Instance.BindToWebApplication(MoveTemp(NewWebApplication));
		}

		static FAIAssistantInstanceState& GetState(UAIAssistantInstance& Instance)
		{
			return Instance.GetState();
		}
	};

	// Overrides the virtual methods UAIAssistantInstance calls so tests can drive
	// messaging, generation events, and conversation fetches without a web API layer.
	class FFakeWebApplication : public FWebApplication
	{
	public:
		FFakeWebApplication()
			: FWebApplication()
		{}
		virtual ~FFakeWebApplication() override = default;

		TArray<FAddMessageToConversationOptions> AddedMessages;
		TOptional<FConversationId> LastGetConversationId;
		// Options of the most recent GetConversation() call, as JSON.
		FString LastGetConversationOptionsJson;

		// Conversation that GetConversation() will resolve with (default: empty).
		FConversation GetConversationReturn;
		// ID that AddUserMessageToConversation resolves with when NewConversation is true.
		FString MintedConversationId = TEXT("minted-id");
		// When set, AddUserMessageToConversation returns this promise's future instead
		// of resolving immediately, letting tests drive async edges.
		TSharedPtr<TPromise<TValueOrError<FConversationId, FString>>> PendingAddPromise;

		// When set, GetConversation() resolves with this error.
		TOptional<FString> GetConversationError;
		// When set, GetConversation() returns this promise's future instead of resolving
		// immediately, letting tests deliver an update event before the fetch result.
		TSharedPtr<TPromise<TValueOrError<FConversation, FString>>> PendingGetConversationPromise;
		// Number of GetConversation() calls.
		int32 GetConversationCallCount = 0;
		// The conversation that HasPendingBackgroundedCall() returns true for, if any.
		TOptional<FString> ConversationWithPendingBackgroundedCall;

		// Record the lookup arguments and return the configured conversation or error.
		virtual TFuture<TValueOrError<FConversation, FString>> GetConversation(
			const TOptional<FConversationId>& InConversationId,
			const FGetConversationOptions& InOptions) override
		{
			++GetConversationCallCount;
			LastGetConversationId = InConversationId;
			LastGetConversationOptionsJson = InOptions.ToJson(false);
			if (PendingGetConversationPromise.IsValid())
			{
				return PendingGetConversationPromise->GetFuture();
			}
			TPromise<TValueOrError<FConversation, FString>> Promise;
			if (GetConversationError.IsSet())
			{
				Promise.SetValue(MakeError(*GetConversationError));
			}
			else
			{
				Promise.SetValue(MakeValue(GetConversationReturn));
			}
			return Promise.GetFuture();
		}

		// Report pending background work for the configured conversation.
		virtual bool HasPendingBackgroundedCall(const FString& ConversationId) const override
		{
			return ConversationWithPendingBackgroundedCall.IsSet()
				&& *ConversationWithPendingBackgroundedCall == ConversationId;
		}

		virtual TFuture<TValueOrError<FConversationId, FString>> AddUserMessageToConversation(
			FAddMessageToConversationOptions&& Options) override
		{
			FConversationId ResolveTo = Options.NewConversation
				? MakeConversationId(MintedConversationId)
				: Options.ConversationId.Get(FConversationId{});
			AddedMessages.Add(MoveTemp(Options));
			if (PendingAddPromise.IsValid())
			{
				return PendingAddPromise->GetFuture();
			}
			TPromise<TValueOrError<FConversationId, FString>> Promise;
			Promise.SetValue(MakeValue(MoveTemp(ResolveTo)));
			return Promise.GetFuture();
		}

		// Recorded CreateConversation calls as (SystemPrompt, DevOptionsJson).
		TArray<TTuple<FString, FString>> CreateConversationCalls;
		// When set, CreateConversation returns this promise's future instead of
		// succeeding immediately, letting tests drive the frontend-completion edge.
		TSharedPtr<TPromise<TValueOrError<void, FString>>> PendingCreatePromise;

		virtual TFuture<TValueOrError<void, FString>> CreateConversation(
			const FString& SystemPrompt, const FString& DevOptionsJson) override
		{
			CreateConversationCalls.Add(MakeTuple(SystemPrompt, DevOptionsJson));
			if (PendingCreatePromise.IsValid())
			{
				return PendingCreatePromise->GetFuture();
			}
			TPromise<TValueOrError<void, FString>> Promise;
			Promise.SetValue(MakeValue());
			return Promise.GetFuture();
		}

		void FireConversationUpdate(
			const FConversationId& ConvId, EAIAssistantConversationUpdateType UpdateType)
		{
			FConversationUpdateEvent Event;
			Event.ConversationId = ConvId;
			Event.UpdateType = UpdateType;
			OnConversationUpdated.Broadcast(*this, Event);
		}
	};

	// Helper: build an FConversation modeling the realistic shape of a
	// user prompt followed by the agent's text reply. ExtractLatestAgentText
	// returns unset when no preceding user message exists, so tests that drive
	// the reply path must always include one.
	static FConversation MakeAgentReplyConversation(const FString& AgentText)
	{
		FConversation Conv;

		FMessage UserMessage;
		UserMessage.MessageRole = EMessageRole::User;
		{
			FMessageContent UserContent;
			UserContent.ContentType = EMessageContentType::Text;
			FTextMessageContent UserText;
			UserText.Text = TEXT("user prompt");
			UserContent.Content.Set<FTextMessageContent>(MoveTemp(UserText));
			UserMessage.MessageContent.Add(MoveTemp(UserContent));
		}
		Conv.Messages.Add(MoveTemp(UserMessage));

		FMessage AgentMessage;
		AgentMessage.MessageRole = EMessageRole::Agent;
		{
			FMessageContent Content;
			Content.ContentType = EMessageContentType::Text;
			FTextMessageContent Text;
			Text.Text = AgentText;
			Content.Content.Set<FTextMessageContent>(MoveTemp(Text));
			AgentMessage.MessageContent.Add(MoveTemp(Content));
		}
		Conv.Messages.Add(MoveTemp(AgentMessage));

		return Conv;
	}

	// A single agent turn carrying both a text block and an unfinished tool call,
	// to mirror the Assistant's pattern of "Now I'll run the script..." before acting.
	static FConversation MakeInterimToolCallConversation(const FString& InterimText)
	{
		FConversation Conv;
		Conv.Messages.Add(MakeUserTextMessage(/*Index=*/0, TEXT("user prompt")));

		FMessage AgentTurn = MakeAgentTextMessage(/*Index=*/1, InterimText);
		FMessageContent& ToolCall = AgentTurn.MessageContent.Emplace_GetRef();
		ToolCall.ContentType = EMessageContentType::ToolCall;
		ToolCall.bVisibleToUser = false;
		ToolCall.Content.Emplace<FToolCallContent>(MakeToolCallContent(
			TEXT("execute_python_in_editor"), TEXT("{}"),
			/*MessageAndToolCallIndex=*/MakeTuple(1, 1)));
		Conv.Messages.Add(MoveTemp(AgentTurn));

		return Conv;
	}

	// Appends the agent's action_title call, optionally after interim text, and the response
	// the backend sends for it.
	static void AddActionTitleRound(FConversation& Conv, TOptional<FString> InterimText)
	{
		const int32 Index = Conv.Messages.Num();
		FMessage CallMessage = InterimText.IsSet()
			? MakeAgentTextMessage(Index, InterimText.GetValue())
			: MakeMessage(Index, EMessageRole::Agent);
		FToolCallContent TitleCall = MakeToolCallContent(
			TEXT("action_title"), TEXT("{}"), /*MessageAndToolCallIndex=*/MakeTuple(Index, 1));
		TitleCall.ResponseRequired = false;
		FMessageContent& CallContent = CallMessage.MessageContent.Emplace_GetRef();
		CallContent.ContentType = EMessageContentType::ToolCall;
		CallContent.Content.Emplace<FToolCallContent>(MoveTemp(TitleCall));
		Conv.Messages.Add(MoveTemp(CallMessage));

		FMessage ResponseMessage = MakeMessage(Index + 1, EMessageRole::Agent);
		FMessageContent& ResponseContent = ResponseMessage.MessageContent.Emplace_GetRef();
		ResponseContent.ContentType = EMessageContentType::ToolResponse;
		ResponseContent.Content.Emplace<FToolResponseContent>(MakeToolResponseContent(
			MakeToolCallId(Index, 1), TEXT("action_title"), TEXT(R"json("Title shown.")json"),
			TOptional<bool>(true), TOptional<FString>()));
		Conv.Messages.Add(MoveTemp(ResponseMessage));
	}
}

namespace UE::AIAssistant
{
	BEGIN_DEFINE_SPEC(
		FAssistantInstanceTest,
		"AIAssistant.Assistant.Instance",
		AIAssistantTest::Flags)

		TSharedPtr<FFakeWebApplication> FakeWebApp;
		TSharedPtr<FAIAssistantInstanceState> State;

		// Start a reply session on a new conversation with this ID.
		TStrongObjectPtr<UAsyncFunctionResultString> SendForReply(const FString& ConversationId);
		// Fire a conversation update event for this conversation.
		void FireUpdate(
			const FString& ConversationId, EAIAssistantConversationUpdateType UpdateType);
		// Start a reply session and end its first turn with this reply while a backgrounded
		// tool call of the conversation runs, so the session keeps the reply.
		TStrongObjectPtr<UAsyncFunctionResultString> SendAndKeepReply(
			const FString& ConversationId, const FString& Reply);
		// Check that the result resolved with this reply text and no error.
		void TestReply(
			const TStrongObjectPtr<UAsyncFunctionResultString>& Result, const FString& Reply);

	END_DEFINE_SPEC(FAssistantInstanceTest)

	TStrongObjectPtr<UAsyncFunctionResultString> FAssistantInstanceTest::SendForReply(
		const FString& ConversationId)
	{
		FakeWebApp->MintedConversationId = ConversationId;
		return State->SendTextMessageAndGetReply(TEXT(""), TEXT("build the level"), TEXT(""));
	}

	void FAssistantInstanceTest::FireUpdate(
		const FString& ConversationId, const EAIAssistantConversationUpdateType UpdateType)
	{
		FakeWebApp->FireConversationUpdate(MakeConversationId(ConversationId), UpdateType);
	}

	TStrongObjectPtr<UAsyncFunctionResultString> FAssistantInstanceTest::SendAndKeepReply(
		const FString& ConversationId, const FString& Reply)
	{
		TStrongObjectPtr<UAsyncFunctionResultString> Result = SendForReply(ConversationId);
		FakeWebApp->GetConversationReturn = MakeAgentReplyConversation(Reply);
		FakeWebApp->ConversationWithPendingBackgroundedCall = ConversationId;
		FireUpdate(ConversationId, EAIAssistantConversationUpdateType::Complete);
		return Result;
	}

	void FAssistantInstanceTest::TestReply(
		const TStrongObjectPtr<UAsyncFunctionResultString>& Result, const FString& Reply)
	{
		if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete))
		{
			return;
		}
		TestEqual(TEXT("NoError"), Result->Error, FString());
		FSendTextMessageReply Parsed;
		if (!TestTrue(TEXT("ResultParses"), Parsed.FromJson(Result->Value)))
		{
			return;
		}
		TestEqual(TEXT("Reply"), Parsed.Reply, Reply);
	}

	void FAssistantInstanceTest::Define()
	{
		BeforeEach([this]()
		{
			FakeWebApp = MakeShared<FFakeWebApplication>();
			State = MakeShared<FAIAssistantInstanceState>(/*Owner=*/nullptr);
			State->Subscribe(*FakeWebApp);
		});

		AfterEach([this]()
		{
			State.Reset();
			FakeWebApp.Reset();
		});

		Describe(TEXT("CreateConversation"), [this]()
		{
			It(TEXT("should forward the options and resolve with the first novel conversation id"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->CreateConversation(
						TEXT("Be helpful"), TEXT(R"json({"model":"x"})json"));

				if (!TestEqual(
					TEXT("FrontendCalled"), FakeWebApp->CreateConversationCalls.Num(), 1))
				{
					return;
				}
				(void)TestEqual(
					TEXT("SystemPrompt"),
					FakeWebApp->CreateConversationCalls[0].Get<0>(), TEXT("Be helpful"));
				(void)TestEqual(
					TEXT("DevOptionsJson"),
					FakeWebApp->CreateConversationCalls[0].Get<1>(),
					TEXT(R"json({"model":"x"})json"));
				// Frontend call succeeded (fake resolves immediately) but no update
				// has arrived yet, so the id is still unknown.
				(void)TestFalse(TEXT("PendingBeforeUpdate"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-created-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("NoError"), Result->Error, FString());
				(void)TestEqual(TEXT("Id"), Result->Value, TEXT("conv-created-001"));
			});

			It(TEXT("should not resolve on updates that arrive before the frontend call succeeds"),
				[this]()
			{
				FakeWebApp->PendingCreatePromise =
					MakeShared<TPromise<TValueOrError<void, FString>>>();
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->CreateConversation(TEXT(""), TEXT(""));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-early-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				(void)TestFalse(TEXT("PendingBeforeFrontendSuccess"), Result->bIsComplete);

				FakeWebApp->PendingCreatePromise->SetValue(MakeValue());
				// The pre-success id has been seen, so it can no longer resolve
				// the request; only a novel id can.
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-early-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				(void)TestFalse(TEXT("KnownIdIgnored"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-novel-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("Id"), Result->Value, TEXT("conv-novel-001"));
			});

			It(TEXT("should ignore updates from already-known conversations"), [this]()
			{
				// A pre-existing conversation is generating before the create starts.
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-busy-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->CreateConversation(TEXT(""), TEXT(""));

				// A late update from that conversation (e.g. an async tool response
				// landing mid-creation) must not steal the new conversation's slot.
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-busy-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				(void)TestFalse(TEXT("StaleIdIgnored"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-created-002")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("Id"), Result->Value, TEXT("conv-created-002"));
			});

			It(TEXT("should ignore non-MessagesUpdated events when learning the id"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->CreateConversation(TEXT(""), TEXT(""));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-created-003")),
					EAIAssistantConversationUpdateType::Complete);
				(void)TestFalse(TEXT("CompleteEventIgnored"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-created-003")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("Id"), Result->Value, TEXT("conv-created-003"));
			});

			It(TEXT("should reject when the frontend call fails"), [this]()
			{
				FakeWebApp->PendingCreatePromise =
					MakeShared<TPromise<TValueOrError<void, FString>>>();
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->CreateConversation(TEXT(""), TEXT(""));

				FakeWebApp->PendingCreatePromise->SetValue(
					MakeError(FString(TEXT("frontend exploded"))));

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("Error"), Result->Error, TEXT("frontend exploded"));
			});

			It(TEXT("should process queued requests in order with distinct novel ids"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> First =
					State->CreateConversation(TEXT("first"), TEXT(""));
				TStrongObjectPtr<UAsyncFunctionResultString> Second =
					State->CreateConversation(TEXT("second"), TEXT(""));

				// Only the head request has reached the frontend.
				(void)TestEqual(
					TEXT("OnlyHeadStarted"), FakeWebApp->CreateConversationCalls.Num(), 1);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-fifo-a")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				if (!TestTrue(TEXT("FirstComplete"), First->bIsComplete)) return;
				(void)TestEqual(TEXT("FirstId"), First->Value, TEXT("conv-fifo-a"));
				(void)TestFalse(TEXT("SecondStillPending"), Second->bIsComplete);
				if (!TestEqual(
					TEXT("SecondStarted"), FakeWebApp->CreateConversationCalls.Num(), 2))
				{
					return;
				}
				(void)TestEqual(
					TEXT("SecondPrompt"),
					FakeWebApp->CreateConversationCalls[1].Get<0>(), TEXT("second"));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-fifo-b")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				if (!TestTrue(TEXT("SecondComplete"), Second->bIsComplete)) return;
				(void)TestEqual(TEXT("SecondId"), Second->Value, TEXT("conv-fifo-b"));
			});

			It(TEXT("should start a request enqueued during another request's resolution exactly once"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> First =
					State->CreateConversation(TEXT("first"), TEXT(""));

				// Re-enter CreateConversation from First's completion broadcast.
				// On the game thread the broadcast runs inline within the update
				// dispatch below, so Second is enqueued while First's resolution
				// site is still on the stack -- the shape that must not issue the
				// new head's frontend call twice.
				TStrongObjectPtr<UAsyncFunctionResultString> Second;
				TStrongObjectPtr<UAsyncFunctionResultFutureHandler> Handler =
					UAsyncFunctionResultFutureHandler::Create(First.Get());
				Handler->GetValueAsJson().Next(
					[this, &Second](const TValueOrError<TSharedPtr<FJsonValue>, FString>&)
					{
						Second = State->CreateConversation(TEXT("second"), TEXT(""));
					});

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-reentrant-a")),
					EAIAssistantConversationUpdateType::MessagesUpdated);

				if (!TestTrue(TEXT("FirstComplete"), First->bIsComplete)) return;
				(void)TestEqual(TEXT("FirstId"), First->Value, TEXT("conv-reentrant-a"));
				if (!TestTrue(TEXT("SecondEnqueued"), Second.IsValid())) return;
				(void)TestEqual(
					TEXT("OneFrontendCallPerRequest"),
					FakeWebApp->CreateConversationCalls.Num(), 2);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-reentrant-b")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				if (!TestTrue(TEXT("SecondComplete"), Second->bIsComplete)) return;
				(void)TestEqual(TEXT("SecondNoError"), Second->Error, FString());
				(void)TestEqual(TEXT("SecondId"), Second->Value, TEXT("conv-reentrant-b"));
			});

			It(TEXT("should drain pending requests with an error on shutdown"), [this]()
			{
				FakeWebApp->PendingCreatePromise =
					MakeShared<TPromise<TValueOrError<void, FString>>>();
				TStrongObjectPtr<UAsyncFunctionResultString> First =
					State->CreateConversation(TEXT(""), TEXT(""));
				TStrongObjectPtr<UAsyncFunctionResultString> Second =
					State->CreateConversation(TEXT(""), TEXT(""));

				State->HandleWebApplicationShutdown();

				if (!TestTrue(TEXT("FirstComplete"), First->bIsComplete)) return;
				(void)TestFalse(TEXT("FirstHasError"), First->Error.IsEmpty());
				if (!TestTrue(TEXT("SecondComplete"), Second->bIsComplete)) return;
				(void)TestFalse(TEXT("SecondHasError"), Second->Error.IsEmpty());

				// A late frontend completion and a late update after the drain must
				// be ignored rather than resolve a dead request or crash.
				FakeWebApp->PendingCreatePromise->SetValue(MakeValue());
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-late-001")),
					EAIAssistantConversationUpdateType::MessagesUpdated);
				(void)TestFalse(TEXT("FirstStillError"), First->Error.IsEmpty());
			});
		});

		Describe(TEXT("SendTextMessage"), [this]()
		{
			It(TEXT("with an empty ConversationId should set NewConversation"), [this]()
			{
				State->SendTextMessage(TEXT(""), TEXT("Hello"), TEXT(""));

				if (!TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 1)) return;
				(void)TestTrue(
					TEXT("NewConversation"), *FakeWebApp->AddedMessages[0].NewConversation);
				(void)TestFalse(
					TEXT("ConversationIdNotSet"),
					FakeWebApp->AddedMessages[0].ConversationId.IsSet());
			});

			It(TEXT("with a ConversationId should route it through Options"), [this]()
			{
				State->SendTextMessage(TEXT("conv-existing"), TEXT("Hello"), TEXT(""));

				if (!TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 1)) return;
				(void)TestFalse(
					TEXT("NewConversation"), FakeWebApp->AddedMessages[0].NewConversation.IsSet());
				TestFalse(TEXT("KeepSelection"), FakeWebApp->AddedMessages[0].KeepSelection.IsSet());
				if (!TestTrue(
					TEXT("ConversationIdSet"),
					FakeWebApp->AddedMessages[0].ConversationId.IsSet())) return;
				(void)TestEqual(
					TEXT("ConversationIdValue"),
					FakeWebApp->AddedMessages[0].ConversationId->Id,
					TEXT("conv-existing"));
			});

			It(TEXT("should set KeepSelection on a send that keeps the selected conversation"), [this]()
			{
				State->SendTextMessage(
					TEXT("conv-existing"), TEXT("Hello"), TEXT(""), /*bKeepSelection=*/true);

				if (!TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 1))
				{
					return;
				}
				const FAddMessageToConversationOptions& Options = FakeWebApp->AddedMessages[0];
				TestTrue(TEXT("KeepSelection"), Options.KeepSelection.Get(false));
				TestTrue(
					TEXT("Serialized"),
					Options.ToJson(false).Contains(
						TEXT("\"keepSelection\":true"), ESearchCase::CaseSensitive));
			});

			It(TEXT("should leave HostSurface unset on a send that names none"), [this]()
			{
				State->SendTextMessage(TEXT(""), TEXT("Hello"), TEXT(""));

				if (!TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 1))
				{
					return;
				}
				const FAddMessageToConversationOptions& Options = FakeWebApp->AddedMessages[0];
				TestFalse(TEXT("HostSurface"), Options.HostSurface.IsSet());
				TestFalse(
					TEXT("Serialized"),
					Options.ToJson(false).Contains(TEXT("hostSurface"), ESearchCase::CaseSensitive));
			});

			It(TEXT("should set HostSurface on a send that names the host feature"), [this]()
			{
				State->SendTextMessage(
					TEXT(""), TEXT("Hello"), TEXT(""), /*bKeepSelection=*/false, TEXT("planning-chat"));

				if (!TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 1))
				{
					return;
				}
				const FAddMessageToConversationOptions& Options = FakeWebApp->AddedMessages[0];
				TestEqual(TEXT("HostSurface"), Options.HostSurface.Get(FString()), TEXT("planning-chat"));
				TestTrue(
					TEXT("Serialized"),
					Options.ToJson(false).Contains(
						TEXT("\"hostSurface\":\"planning-chat\""), ESearchCase::CaseSensitive));
			});

			It(TEXT("should fail a send that keeps the selected conversation and names none"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessage(TEXT(""), TEXT("Hello"), TEXT(""), /*bKeepSelection=*/true);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete))
				{
					return;
				}
				TestFalse(TEXT("HasError"), Result->Error.IsEmpty());
				TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 0);
			});

			It(TEXT("should resolve with the minted ID for a new conversation"), [this]()
			{
				FakeWebApp->MintedConversationId = TEXT("minted-001");
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessage(TEXT(""), TEXT("Hello"), TEXT(""));

				if (!TestTrue(TEXT("ResultObject"), Result.IsValid())) return;
				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("Error"), Result->Error, FString());
				(void)TestEqual(TEXT("Id"), Result->Value, TEXT("minted-001"));
			});

			It(TEXT("should resolve with the supplied ID for an existing conversation"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessage(TEXT("conv-supplied"), TEXT("Hi"), TEXT(""));

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("Id"), Result->Value, TEXT("conv-supplied"));
			});
		});

		Describe(TEXT("SendTextMessageWithoutInvokingPanel"), [this]()
		{
			// Fortnite calls this function by reflection, with these names, and reads the
			// conversation ID from the result.
			It(TEXT("should keep the names that a caller by reflection looks up"), [this]()
			{
				const UClass* InstanceClass = FindObject<UClass>(
					nullptr, TEXT("/Script/AIAssistantEditor.AIAssistantInstance"));
				if (!TestNotNull(TEXT("Class"), InstanceClass))
				{
					return;
				}
				const UFunction* SendFunction =
					InstanceClass->FindFunctionByName(TEXT("SendTextMessageWithoutInvokingPanel"));
				if (!TestNotNull(TEXT("Function"), SendFunction))
				{
					return;
				}
				const TCHAR* const ParameterNames[] = {
					TEXT("InConversationId"),
					TEXT("Message"),
					TEXT("HiddenContext"),
					TEXT("HostSurface") };
				for (const TCHAR* ParameterName : ParameterNames)
				{
					TestNotNull(
						ParameterName, FindFProperty<FStrProperty>(SendFunction, ParameterName));
				}
				const FObjectProperty* ReturnProperty =
					CastField<FObjectProperty>(SendFunction->GetReturnProperty());
				if (!TestNotNull(TEXT("Return"), ReturnProperty))
				{
					return;
				}
				TestTrue(
					TEXT("ReturnClass"),
					ReturnProperty->PropertyClass->IsChildOf(UAsyncFunctionResultString::StaticClass()));
			});

			// The reflected parameter list cannot show whether the static function forwards HostSurface.
			It(TEXT("should pass HostSurface on to the web application"), [this]()
			{
				SetInstanceStateForTesting(State);
				ON_SCOPE_EXIT
				{
					SetInstanceStateForTesting(nullptr);
				};
				const bool bPanelWasOpen = UAIAssistantSubsystem::GetAIAssistantWebBrowserWidget().IsValid();

				const TStrongObjectPtr<UAsyncFunctionResultString> Result(
					UAIAssistantInstance::SendTextMessageWithoutInvokingPanel(
						TEXT(""), TEXT("Hello"), TEXT(""), TEXT("planning-chat")));

				if (!TestTrue(TEXT("ResultObject"), Result.IsValid()))
				{
					return;
				}
				TestEqual(TEXT("Error"), Result->Error, FString());
				TestEqual(
					TEXT("PanelOpen"),
					UAIAssistantSubsystem::GetAIAssistantWebBrowserWidget().IsValid(),
					bPanelWasOpen);
				if (!TestEqual(TEXT("MessageAdded"), FakeWebApp->AddedMessages.Num(), 1))
				{
					return;
				}
				TestEqual(
					TEXT("HostSurface"),
					FakeWebApp->AddedMessages[0].HostSurface.Get(FString()),
					TEXT("planning-chat"));
			});
		});

		Describe(TEXT("SendTextMessageAndGetReply"), [this]()
		{
			It(TEXT("should send the message and remain pending until generation completes"),
				[this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-001");
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Hi from agent"));

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeBroadcast"), Result->bIsComplete);
				(void)TestEqual(TEXT("MessageSent"), FakeWebApp->AddedMessages.Num(), 1);

				// Drain by firing a Complete event so the session resolves
				// rather than outliving the test.
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-001")),
					EAIAssistantConversationUpdateType::Complete);
			});

			It(TEXT("should resolve with the latest agent text after generation completes"),
				[this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-002");
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Hi from agent"));

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-002")),
					EAIAssistantConversationUpdateType::Complete);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("NoError"), Result->Error, FString());
				FSendTextMessageReply Parsed;
				if (!TestTrue(TEXT("ResultParses"), Parsed.FromJson(Result->Value))) return;
				(void)TestEqual(
					TEXT("ConversationId"), Parsed.ConversationId, TEXT("conv-stmagr-002"));
				(void)TestEqual(TEXT("Reply"), Parsed.Reply, TEXT("Hi from agent"));
			});

			It(TEXT("should resolve with error when generation is stopped before reply"), [this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-stop");

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeStop"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-stop")),
					EAIAssistantConversationUpdateType::Stopped);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestFalse(TEXT("HasError"), Result->Error.IsEmpty());
			});

			It(TEXT("should resolve with error when Stopped fires before the send resolves "
				"for an existing conversation"), [this]()
			{
				FakeWebApp->PendingAddPromise =
					MakeShared<TPromise<TValueOrError<FConversationId, FString>>>();

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT("conv-existing-stop"), TEXT("ping"), TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeStop"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-existing-stop")),
					EAIAssistantConversationUpdateType::Stopped);

				if (!TestTrue(TEXT("IsCompleteAfterStop"), Result->bIsComplete)) return;
				(void)TestFalse(TEXT("HasError"), Result->Error.IsEmpty());

				FakeWebApp->PendingAddPromise->SetValue(
					MakeValue(MakeConversationId(TEXT("conv-existing-stop"))));
			});

			It(TEXT("Should ask for the messages from the last user message on when generation completes"),
				[this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-tail");
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Hi from agent"));

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-tail")),
					EAIAssistantConversationUpdateType::Complete);

				TestEqual(
					TEXT("Options"), FakeWebApp->LastGetConversationOptionsJson,
					FString(TEXT(R"json({"fromLastUserMessage":true})json")));
			});

			It(TEXT("should keep waiting on a tool-call round that has no agent text yet"), [this]()
			{
				// First GetConversation returns an empty conversation (no agent text yet),
				// modeling a tool-call-only round. The second Complete event supplies a
				// conversation with an actual reply.
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-tool-001");
				FakeWebApp->GetConversationReturn = FConversation{};

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("call a tool"), TEXT(""));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-tool-001")),
					EAIAssistantConversationUpdateType::Complete);
				(void)TestFalse(TEXT("StillPendingAfterToolRound"), Result->bIsComplete);

				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Done"));
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-tool-001")),
					EAIAssistantConversationUpdateType::Complete);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("NoError"), Result->Error, FString());
				FSendTextMessageReply Parsed;
				if (!TestTrue(TEXT("ResultParses"), Parsed.FromJson(Result->Value))) return;
				(void)TestEqual(
					TEXT("ConversationId"), Parsed.ConversationId, TEXT("conv-stmagr-tool-001"));
				(void)TestEqual(TEXT("Reply"), Parsed.Reply, TEXT("Done"));
			});

			It(TEXT("should withhold interim text while the current turn still has a tool call"),
				[this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-interim-001");
				FakeWebApp->GetConversationReturn =
					MakeInterimToolCallConversation(TEXT("Now I'll run the script..."));

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("do the thing"), TEXT(""));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-interim-001")),
					EAIAssistantConversationUpdateType::Complete);
				// Interim text alongside a pending tool call must keep us waiting,
				// not resolve with the interim "Now I'll run the script..." message.
				TestFalse(TEXT("StillPendingWithInterimText"), Result->bIsComplete);

				// After the tool round, the same conversation accumulates the
				// tool_response and the agent's final text turn. The last User
				// message is now the tool_response, so the resolved reply must be
				// the text that follows it, not the interim text before it.
				FConversation Accumulated =
					MakeInterimToolCallConversation(TEXT("Now I'll run the script..."));
				Accumulated.Messages.Add(MakeUserToolResponseMessage(
					/*Index=*/2,
					{ MakeToolResponseContent(
						MakeToolCallId(1, 1), TEXT("execute_python_in_editor"),
						TEXT(R"json({"value":"ok"})json"),
						TOptional(true), TOptional<FString>()) }));
				Accumulated.Messages.Add(MakeAgentTextMessage(/*Index=*/3, TEXT("All done")));
				FakeWebApp->GetConversationReturn = MoveTemp(Accumulated);
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-interim-001")),
					EAIAssistantConversationUpdateType::Complete);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				TestEqual(TEXT("NoError"), Result->Error, FString());
				FSendTextMessageReply Parsed;
				if (!TestTrue(TEXT("ResultParses"), Parsed.FromJson(Result->Value))) return;
				TestEqual(
					TEXT("ConversationId"), Parsed.ConversationId,
					TEXT("conv-stmagr-interim-001"));
				TestEqual(TEXT("Reply"), Parsed.Reply, TEXT("All done"));
			});

			It(TEXT("should resolve with text that comes after every tool call in the turn"), [this]()
			{
				// Mirrors a sub-agent turn: the frontend hides Subagent.message, action_title comes
				// before the text, and a response_completion call of unknown role ends the turn.
				FConversation Conversation;
				Conversation.Messages.Add(MakeUserTextMessage(/*Index=*/0, TEXT("delegate")));
				AddActionTitleRound(Conversation, /*InterimText=*/{});
				Conversation.Messages.Add(
					MakeAgentTextMessage(Conversation.Messages.Num(), TEXT("Summary")));
				FMessage Completion = MakeMessage(Conversation.Messages.Num(), EMessageRole::Unknown);
				FMessageContent& CompletionCall = Completion.MessageContent.Emplace_GetRef();
				CompletionCall.ContentType = EMessageContentType::ToolCall;
				CompletionCall.Content.Emplace<FToolCallContent>(MakeToolCallContent(
					TEXT("response_completion"), TEXT("{}"), /*MessageAndToolCallIndex=*/{}));
				Conversation.Messages.Add(MoveTemp(Completion));
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-callorder-001");
				FakeWebApp->GetConversationReturn = MoveTemp(Conversation);

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(TEXT(""), TEXT("delegate"), TEXT(""));
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-callorder-001")),
					EAIAssistantConversationUpdateType::Complete);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				FSendTextMessageReply Parsed;
				if (!TestTrue(TEXT("ResultParses"), Parsed.FromJson(Result->Value))) return;
				TestEqual(TEXT("Reply"), Parsed.Reply, TEXT("Summary"));
			});

			It(TEXT("should withhold text when a tool call comes after it in the turn"), [this]()
			{
				// Mirrors a turn waiting on a permission prompt or a plan card, which the
				// frontend hides from this conversation while still sending Complete.
				FConversation Conversation;
				Conversation.Messages.Add(MakeUserTextMessage(/*Index=*/0, TEXT("edit")));
				AddActionTitleRound(Conversation, FString(TEXT("I'll write a script...")));
				FakeWebApp->MintedConversationId = TEXT("conv-stmagr-callorder-002");
				FakeWebApp->GetConversationReturn = MoveTemp(Conversation);

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(TEXT(""), TEXT("edit"), TEXT(""));
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-stmagr-callorder-002")),
					EAIAssistantConversationUpdateType::Complete);

				TestFalse(TEXT("StillPending"), Result->bIsComplete);
			});

			It(TEXT("should ignore generation events for other conversations"), [this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-mine");
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Mine"));

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				// A foreign conversation completes, should not affect us.
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-other")),
					EAIAssistantConversationUpdateType::Complete);
				(void)TestFalse(TEXT("StillPending"), Result->bIsComplete);

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-mine")),
					EAIAssistantConversationUpdateType::Complete);
				(void)TestTrue(TEXT("IsComplete"), Result->bIsComplete);
			});

			It(TEXT("should resolve in-flight sessions with shutdown error on State destruction"),
				[this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-shutdown");

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeShutdown"), Result->bIsComplete);

				// Destroy State: dtor must drain the in-flight session with an error.
				State.Reset();

				if (!TestTrue(TEXT("IsCompleteAfterShutdown"), Result->bIsComplete)) return;
				(void)TestFalse(TEXT("HasError"), Result->Error.IsEmpty());
			});

			It(TEXT("should resolve with the error when the fetch after generation completes fails"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-fetch-error"));
				FakeWebApp->GetConversationError = FString(TEXT("canceled"));

				FireUpdate(TEXT("conv-fetch-error"), EAIAssistantConversationUpdateType::Complete);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete))
				{
					return;
				}
				TestTrue(TEXT("Error"), Result->Error.Contains(TEXT("canceled")));
			});

			It(TEXT("should not resolve with text fetched after another turn started"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-next-turn"));
				FakeWebApp->PendingGetConversationPromise =
					MakeShared<TPromise<TValueOrError<FConversation, FString>>>();
				FireUpdate(TEXT("conv-next-turn"), EAIAssistantConversationUpdateType::Complete);

				// The page starts a turn from a queued outcome before it serves the fetch.
				FireUpdate(TEXT("conv-next-turn"), EAIAssistantConversationUpdateType::Started);
				FakeWebApp->PendingGetConversationPromise->SetValue(
					MakeValue(MakeAgentReplyConversation(TEXT("The build"))));

				TestFalse(TEXT("PendingWhileTheTurnRuns"), Result->bIsComplete);

				FakeWebApp->PendingGetConversationPromise.Reset();
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The build finished"));
				FireUpdate(TEXT("conv-next-turn"), EAIAssistantConversationUpdateType::Complete);

				TestReply(Result, TEXT("The build finished"));
			});

			It(TEXT("should wait for a backgrounded tool call and resolve once a check finds "
				"no background work"), [this]()
			{
				// The page kept the outcome of the call, so no turn follows the call.
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-kept"), TEXT("Waiting for the build"));
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestFalse(TEXT("PendingWhileTheCallRuns"), Result->bIsComplete);
				TestEqual(
					TEXT("NoFetchWhileTheCallRuns"), FakeWebApp->GetConversationCallCount, 1);

				FakeWebApp->ConversationWithPendingBackgroundedCall.Reset();
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Result, TEXT("Waiting for the build"));
			});

			It(TEXT("should resolve with the reply of the turn that an outcome starts"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-turn"), TEXT("Waiting for the build"));

				// The outcome reached the page, and the page started a turn with it.
				FakeWebApp->ConversationWithPendingBackgroundedCall.Reset();
				FireUpdate(TEXT("conv-bg-turn"), EAIAssistantConversationUpdateType::Started);
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The build"));
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestFalse(TEXT("PendingWhileTheTurnRuns"), Result->bIsComplete);
				TestEqual(
					TEXT("NoFetchWhileTheTurnRuns"), FakeWebApp->GetConversationCallCount, 1);

				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The build finished"));
				FireUpdate(TEXT("conv-bg-turn"), EAIAssistantConversationUpdateType::Complete);

				TestReply(Result, TEXT("The build finished"));
			});

			It(TEXT("should check once in each interval while the page reports a pending "
				"background turn"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-bg-interval"));
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The sub-agent is working"));
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = true;
				FireUpdate(TEXT("conv-bg-interval"), EAIAssistantConversationUpdateType::Complete);

				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestFalse(TEXT("PendingWhileTheTurnIsPending"), Result->bIsComplete);
				TestEqual(
					TEXT("OneFetchInEachInterval"), FakeWebApp->GetConversationCallCount, 3);

				// The page dropped the background work without starting a turn.
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = false;
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Result, TEXT("The sub-agent is working"));
			});

			It(TEXT("should not fetch again while a fetch from a check is in flight"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-bg-slow-fetch"));
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The sub-agent is working"));
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = true;
				FireUpdate(
					TEXT("conv-bg-slow-fetch"), EAIAssistantConversationUpdateType::Complete);

				const TSharedPtr<TPromise<TValueOrError<FConversation, FString>>> SlowFetch =
					MakeShared<TPromise<TValueOrError<FConversation, FString>>>();
				FakeWebApp->PendingGetConversationPromise = SlowFetch;
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);
				// The fake serves any further fetch at once, which raises the count.
				FakeWebApp->PendingGetConversationPromise.Reset();
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestEqual(TEXT("OneFetchInFlight"), FakeWebApp->GetConversationCallCount, 2);

				SlowFetch->SetValue(
					MakeValue(MakeAgentReplyConversation(TEXT("The sub-agent is working"))));

				TestReply(Result, TEXT("The sub-agent is working"));
			});

			It(TEXT("should check for a later call after the check for an earlier call ended"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> First =
					SendAndKeepReply(TEXT("conv-bg-first"), TEXT("Waiting for the build"));
				FakeWebApp->ConversationWithPendingBackgroundedCall.Reset();
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestTrue(TEXT("FirstResolved"), First->bIsComplete);

				TStrongObjectPtr<UAsyncFunctionResultString> Second =
					SendAndKeepReply(TEXT("conv-bg-second"), TEXT("Waiting for the next build"));
				FakeWebApp->ConversationWithPendingBackgroundedCall.Reset();
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Second, TEXT("Waiting for the next build"));
			});

			It(TEXT("should not wait for a backgrounded tool call while the page holds outcomes"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-bg-held"));
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The turn failed"));
				FakeWebApp->GetConversationReturn.BackgroundOutcomesHeld = true;
				FakeWebApp->ConversationWithPendingBackgroundedCall = FString(TEXT("conv-bg-held"));

				FireUpdate(TEXT("conv-bg-held"), EAIAssistantConversationUpdateType::Complete);

				TestReply(Result, TEXT("The turn failed"));
			});

			It(TEXT("should resolve with the kept reply once the background wait reaches its limit"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-limit"), TEXT("Waiting for the build"));
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkWaitLimitSeconds - 1.0f);

				// The start of a turn restarts the count.
				FireUpdate(TEXT("conv-bg-limit"), EAIAssistantConversationUpdateType::Started);
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkWaitLimitSeconds - 1.0f);

				TestFalse(TEXT("PendingWhileTheTurnRuns"), Result->bIsComplete);

				// The turn that the outcome started ended with no agent text. The end of a
				// turn restarts the count as well.
				FakeWebApp->GetConversationReturn = FConversation{};
				FireUpdate(TEXT("conv-bg-limit"), EAIAssistantConversationUpdateType::Complete);
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkWaitLimitSeconds - 1.0f);

				TestFalse(TEXT("PendingBeforeTheLimit"), Result->bIsComplete);

				State->CheckBackgroundWork(1.0f);

				TestReply(Result, TEXT("Waiting for the build"));
			});

			It(TEXT("should resolve with the kept reply when a turn stays open for the limit"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-reload-turn"), TEXT("Waiting for the build"));

				// A page reload during the turn that the outcome started sends no Complete.
				FireUpdate(
					TEXT("conv-bg-reload-turn"), EAIAssistantConversationUpdateType::Started);
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkWaitLimitSeconds
					- FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestFalse(TEXT("PendingBeforeTheLimit"), Result->bIsComplete);

				// The ticker counts one interval for each check.
				FTSTicker::GetCoreTicker().Tick(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Result, TEXT("Waiting for the build"));
			});

			It(TEXT("should resolve at the limit with the reply of the last turn that ended"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-two-calls"), TEXT("Waiting for two builds"));

				// The outcome of one call started a turn, and the other call still runs.
				FireUpdate(
					TEXT("conv-bg-two-calls"), EAIAssistantConversationUpdateType::Started);
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("One build finished"));
				FireUpdate(
					TEXT("conv-bg-two-calls"), EAIAssistantConversationUpdateType::Complete);
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkWaitLimitSeconds);

				TestReply(Result, TEXT("One build finished"));
			});

			It(TEXT("should resolve with the kept reply when the turn that an outcome starts "
				"fails with no text"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-failed-turn"), TEXT("Waiting for the build"));

				// After a failed turn the page keeps outcomes for the next prompt.
				FakeWebApp->ConversationWithPendingBackgroundedCall.Reset();
				FireUpdate(
					TEXT("conv-bg-failed-turn"), EAIAssistantConversationUpdateType::Started);
				FakeWebApp->GetConversationReturn = FConversation{};
				FakeWebApp->GetConversationReturn.BackgroundOutcomesHeld = true;
				FireUpdate(
					TEXT("conv-bg-failed-turn"), EAIAssistantConversationUpdateType::Complete);

				TestReply(Result, TEXT("Waiting for the build"));
			});

			It(TEXT("should resolve with the kept reply when a background check finds the "
				"conversation deleted"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-bg-deleted"));
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The sub-agent is working"));
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = true;
				FireUpdate(TEXT("conv-bg-deleted"), EAIAssistantConversationUpdateType::Complete);

				FakeWebApp->GetConversationError = FString(
					TEXT(R"(Model {"id":"conv-bg-deleted","type":"ConversationId"} not found.)"));
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Result, TEXT("The sub-agent is working"));
			});

			It(TEXT("should stay pending when a fetch from a background check fails"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-bg-reload"));
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The sub-agent is working"));
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = true;
				FireUpdate(TEXT("conv-bg-reload"), EAIAssistantConversationUpdateType::Complete);

				FakeWebApp->GetConversationError = FString(TEXT("canceled"));
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestFalse(TEXT("PendingAfterTheFailedFetch"), Result->bIsComplete);

				FakeWebApp->GetConversationError.Reset();
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = false;
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Result, TEXT("The sub-agent is working"));
			});

			It(TEXT("should fetch again from a check when the fetch after a later turn fails"),
				[this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-retry"), TEXT("Waiting for the build"));

				// The outcome started a turn, and the fetch at the end of that turn failed.
				FakeWebApp->ConversationWithPendingBackgroundedCall.Reset();
				FireUpdate(TEXT("conv-bg-retry"), EAIAssistantConversationUpdateType::Started);
				FakeWebApp->GetConversationError = FString(TEXT("canceled"));
				FireUpdate(TEXT("conv-bg-retry"), EAIAssistantConversationUpdateType::Complete);

				TestFalse(TEXT("PendingAfterTheFailedFetch"), Result->bIsComplete);

				FakeWebApp->GetConversationError.Reset();
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("The build finished"));
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				TestReply(Result, TEXT("The build finished"));
			});

			It(TEXT("should resolve with the kept reply when generation is stopped after a "
				"reply was kept"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendAndKeepReply(TEXT("conv-bg-stop"), TEXT("Waiting for the build"));

				// The user stops the turn that the outcome started.
				FireUpdate(TEXT("conv-bg-stop"), EAIAssistantConversationUpdateType::Started);
				FireUpdate(TEXT("conv-bg-stop"), EAIAssistantConversationUpdateType::Stopped);

				TestReply(Result, TEXT("Waiting for the build"));
			});

			It(TEXT("should not resolve with a check's fetch that returns after a later turn "
				"ended"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					SendForReply(TEXT("conv-bg-stale"));
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Waiting for the build"));
				FakeWebApp->GetConversationReturn.BackgroundTurnPending = true;
				FireUpdate(TEXT("conv-bg-stale"), EAIAssistantConversationUpdateType::Complete);

				const TSharedPtr<TPromise<TValueOrError<FConversation, FString>>> CheckFetch =
					MakeShared<TPromise<TValueOrError<FConversation, FString>>>();
				FakeWebApp->PendingGetConversationPromise = CheckFetch;
				State->CheckBackgroundWork(
					FAIAssistantInstanceState::BackgroundWorkCheckIntervalSeconds);

				// The outcome's turn starts and ends before the check's fetch returns.
				const TSharedPtr<TPromise<TValueOrError<FConversation, FString>>> TurnFetch =
					MakeShared<TPromise<TValueOrError<FConversation, FString>>>();
				FakeWebApp->PendingGetConversationPromise = TurnFetch;
				FireUpdate(TEXT("conv-bg-stale"), EAIAssistantConversationUpdateType::Started);
				FireUpdate(TEXT("conv-bg-stale"), EAIAssistantConversationUpdateType::Complete);
				CheckFetch->SetValue(
					MakeValue(MakeAgentReplyConversation(TEXT("Waiting for the build"))));

				TestFalse(TEXT("PendingAfterTheOlderFetch"), Result->bIsComplete);

				TurnFetch->SetValue(
					MakeValue(MakeAgentReplyConversation(TEXT("The build finished"))));

				TestReply(Result, TEXT("The build finished"));
			});
		});

		Describe(TEXT("SendMessageAndGetReply"), [this]()
		{
			It(TEXT("should forward the image content and resolve with the agent reply"),
				[this]()
			{
				FakeWebApp->MintedConversationId = TEXT("conv-smagr-001");
				FakeWebApp->GetConversationReturn =
					MakeAgentReplyConversation(TEXT("Hi from agent"));

				TArray<FAIAssistantContentItem> Content;
				Content.Add(FAIAssistantContentItem::MakeText(TEXT("look at this")));
				FAIAssistantContentItem ImageItem;
				ImageItem.Type = EAIAssistantContentItemType::Image;
				ImageItem.MimeType = TEXT("image/png");
				ImageItem.Data = TEXT("QUJD");
				Content.Add(ImageItem);

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->SendMessageAndGetReply(TEXT(""), Content, TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeBroadcast"), Result->bIsComplete);
				if (!TestEqual(TEXT("MessageSent"), FakeWebApp->AddedMessages.Num(), 1)) return;

				// The image content must actually reach the outgoing message.
				const auto& Sent = FakeWebApp->AddedMessages[0].Message.MessageContent;
				if (!TestEqual(TEXT("ContentBlocks"), Sent.Num(), 2)) return;
				(void)TestEqual(TEXT("Block0Text"), Sent[0].ContentType,
					EMessageContentType::Text);
				if (!TestEqual(TEXT("Block1Image"), Sent[1].ContentType,
					EMessageContentType::Image)) return;
				const FImageMessageContent& Img =
					Sent[1].Content.Get<FImageMessageContent>();
				(void)TestEqual(TEXT("ImageMime"), Img.MimeType, FString(TEXT("image/png")));
				(void)TestEqual(TEXT("ImageData"), Img.Data, FString(TEXT("QUJD")));

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-smagr-001")),
					EAIAssistantConversationUpdateType::Complete);

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("NoError"), Result->Error, FString());
				FSendTextMessageReply Parsed;
				if (!TestTrue(TEXT("ResultParses"), Parsed.FromJson(Result->Value))) return;
				(void)TestEqual(TEXT("Reply"), Parsed.Reply, TEXT("Hi from agent"));
			});
		});

		Describe(TEXT("GetConversationJson"), [this]()
		{
			It(TEXT("should serialize the conversation to JSON"), [this]()
			{
				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					State->GetConversationJson(TEXT("conv-json-001"));

				if (!TestTrue(TEXT("IsComplete"), Result->bIsComplete)) return;
				(void)TestEqual(TEXT("NoError"), Result->Error, FString());
				(void)TestFalse(TEXT("JsonNotEmpty"), Result->Value.IsEmpty());
			});

			It(TEXT("should pass the requested ID through to GetConversation"), [this]()
			{
				State->GetConversationJson(TEXT("conv-id-passed"));

				if (!TestTrue(TEXT("CalledWithId"),
					FakeWebApp->LastGetConversationId.IsSet())) return;
				(void)TestEqual(
					TEXT("Id"),
					FakeWebApp->LastGetConversationId->Id,
					TEXT("conv-id-passed"));
			});

			It(TEXT("should pass an unset ID when called with empty string"), [this]()
			{
				State->GetConversationJson(TEXT(""));

				(void)TestFalse(
					TEXT("IdUnset"), FakeWebApp->LastGetConversationId.IsSet());
			});
		});

		// Exercise FAIAssistantInstanceState's forwarding lambda directly. The constructor
		// subscribes to FWebApplication::OnConversationUpdated; events received
		// are rebroadcast as (ConversationId, UpdateType) on the Owner's
		// BlueprintAssignable delegate. The subscription is severed when the
		// FWebApplication owning the multicast is destroyed.
		Describe(TEXT("OnConversationUpdated forwarding"), [this]()
		{
			It(TEXT("should forward each update event with conversation ID and type"),
				[this]()
			{
				TStrongObjectPtr<UAIAssistantInstance> Instance(
					NewObject<UAIAssistantInstance>());
				TStrongObjectPtr<UAIAssistantTestObject> Listener(
					NewObject<UAIAssistantTestObject>());
				Instance->OnConversationUpdated.AddDynamic(
					Listener.Get(), &UAIAssistantTestObject::ReceiveConversationUpdate);

				State->SetOwner(Instance.Get());

				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-fwd-001")),
					EAIAssistantConversationUpdateType::Started);
				FakeWebApp->FireConversationUpdate(
					MakeConversationId(TEXT("conv-fwd-001")),
					EAIAssistantConversationUpdateType::Complete);

				if (!TestEqual(
					TEXT("ReceivedCount"),
					Listener->ReceivedConversationUpdates.Num(), 2)) return;
				(void)TestEqual(
					TEXT("FirstId"),
					Listener->ReceivedConversationUpdates[0].ConversationId,
					TEXT("conv-fwd-001"));
				(void)TestEqual(
					TEXT("FirstType"),
					Listener->ReceivedConversationUpdates[0].UpdateType,
					EAIAssistantConversationUpdateType::Started);
				(void)TestEqual(
					TEXT("SecondType"),
					Listener->ReceivedConversationUpdates[1].UpdateType,
					EAIAssistantConversationUpdateType::Complete);
			});

		});

		// Exercise UAIAssistantInstance::Bind / Unbind by injecting a local
		// FSimpleMulticastDelegate in place of FCoreDelegates::OnPreExit. This
		// is the production wiring for letting OnPreExit drain in-flight work
		// before engine teardown; broadcasting a local delegate lets the same
		// flow run in a unit test without side-effecting the real OnPreExit.
		Describe(TEXT("UAIAssistantInstance Bind/Unbind"), [this]()
		{
			It(TEXT("should drain in-flight sessions when UnbindDelegate broadcasts"),
				[this]()
			{
				TStrongObjectPtr<UAIAssistantInstance> Instance(
					NewObject<UAIAssistantInstance>());
				FSimpleMulticastDelegate UnbindDelegate;
				FAIAssistantInstanceAccessor::Bind(*Instance, UnbindDelegate);
				FAIAssistantInstanceAccessor::BindToWebApplication(
					*Instance, FakeWebApp.ToSharedRef());

				FakeWebApp->MintedConversationId = TEXT("conv-unbind-001");

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					FAIAssistantInstanceAccessor::GetState(*Instance).SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeUnbind"), Result->bIsComplete);

				UnbindDelegate.Broadcast();

				if (!TestTrue(TEXT("IsCompleteAfterUnbind"), Result->bIsComplete)) return;
				(void)TestFalse(TEXT("HasError"), Result->Error.IsEmpty());
			});

			It(TEXT("should drain in-flight sessions when the bound WebApplication is destroyed"),
				[this]()
			{
				TStrongObjectPtr<UAIAssistantInstance> Instance(
					NewObject<UAIAssistantInstance>());
				FSimpleMulticastDelegate UnbindDelegate;
				FAIAssistantInstanceAccessor::Bind(*Instance, UnbindDelegate);

				TSharedPtr<FFakeWebApplication> EphemeralWebApp =
					MakeShared<FFakeWebApplication>();
				FAIAssistantInstanceAccessor::BindToWebApplication(
					*Instance, EphemeralWebApp.ToSharedRef());

				EphemeralWebApp->MintedConversationId = TEXT("conv-webapp-shutdown");

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					FAIAssistantInstanceAccessor::GetState(*Instance).SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				(void)TestFalse(TEXT("PendingBeforeShutdown"), Result->bIsComplete);

				// Destroying the WebApplication broadcasts OnShutdown, which the
				// instance's HandleBoundWebApplicationShutdown subscriber drains.
				EphemeralWebApp.Reset();

				if (!TestTrue(TEXT("IsCompleteAfterShutdown"), Result->bIsComplete)) return;
				(void)TestFalse(TEXT("HasError"), Result->Error.IsEmpty());

				// Follow-on Unbind() must be safe even though the OnShutdown
				// delegate it was subscribed to is gone.
				UnbindDelegate.Broadcast();
			});

			It(TEXT("should be no-op when the same WebApplication is rebound"), [this]()
			{
				TStrongObjectPtr<UAIAssistantInstance> Instance(
					NewObject<UAIAssistantInstance>());
				FSimpleMulticastDelegate UnbindDelegate;
				FAIAssistantInstanceAccessor::Bind(*Instance, UnbindDelegate);
				FAIAssistantInstanceAccessor::BindToWebApplication(
					*Instance, FakeWebApp.ToSharedRef());

				FakeWebApp->MintedConversationId = TEXT("conv-rebind");

				TStrongObjectPtr<UAsyncFunctionResultString> Result =
					FAIAssistantInstanceAccessor::GetState(*Instance).SendTextMessageAndGetReply(
						TEXT(""), TEXT("ping"), TEXT(""));

				// Rebinding to the same WebApplication must not drain pending sessions.
				FAIAssistantInstanceAccessor::BindToWebApplication(
					*Instance, FakeWebApp.ToSharedRef());

				(void)TestFalse(TEXT("StillPending"), Result->bIsComplete);

				UnbindDelegate.Broadcast();
			});
		});
	}
}

#endif  // WITH_DEV_AUTOMATION_TESTS
