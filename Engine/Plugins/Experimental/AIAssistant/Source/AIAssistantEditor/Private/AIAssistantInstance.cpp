// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "AIAssistantInstance.h"
#include "AIAssistantInstanceState.h"

#include "Async/Future.h"
#include "AsyncFunctionResult/AsyncFunctionResultUtils.h"
#include "Containers/Ticker.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Optional.h"
#include "Templates/SharedPointer.h"
#include "Templates/ValueOrError.h"
#include "UObject/StrongObjectPtr.h"

#include "AIAssistant.h"
#include "AIAssistantConversationTypes.h"
#include "AIAssistantLog.h"
#include "AIAssistantMessages.h"
#include "AIAssistantSubsystem.h"
#include "AIAssistantWebApplication.h"
#include "AIAssistantWebBrowser.h"

#include "ToolsetRegistry/DelegateHandle.h"

namespace UE::AIAssistant
{
	static const FString AIAssistantUnavailableMessage = TEXT("AI Assistant is not available");
	static const FString KeepSelectionNeedsConversationMessage =
		TEXT("A send that keeps the selected conversation needs a conversation ID");
	static const FString EmptyContentMessage =
		TEXT("Cannot send a message with no content items");
	static const FString AIAssistantShutDownMessage =
		TEXT("AI Assistant shut down before the operation completed");

	static TWeakPtr<FAIAssistantInstanceState> InstanceStateForTesting;

	// Override the state for conversation calls without extending its lifetime.
	void SetInstanceStateForTesting(const TSharedPtr<FAIAssistantInstanceState>& State)
	{
		InstanceStateForTesting = State;
	}

	// Invoking the panel moves a tab hosted in a panel drawer into a floating window, so callers that only
	// read pass bInvokePanel=false and get OnUnavailable when the panel isn't open.
	static void WithAvailableWebApplication(
		TFunction<void(TSharedRef<FWebApplication>)>&& UsingWebApplication,
		TFunction<void(const FString&)>&& OnUnavailable,
		const bool bInvokePanel = true)
	{
		if (bInvokePanel)
		{
			UAIAssistantSubsystem::GetAIAssistantModule().EnsureAssistantPanelOpen();
		}
		TSharedPtr<SAIAssistantWebBrowser> WebBrowser =
			UAIAssistantSubsystem::GetAIAssistantWebBrowserWidget();
		if (!WebBrowser)
		{
			OnUnavailable(AIAssistantUnavailableMessage);
			return;
		}
		const bool bCalled = WebBrowser->WithWebApplication(
			[&UsingWebApplication](TSharedRef<FWebApplication> WebApplication)
			{
				UsingWebApplication(MoveTemp(WebApplication));
			},
			/*bCheckUsingWebApplicationIsCalled=*/false);
		if (!bCalled)
		{
			OnUnavailable(AIAssistantUnavailableMessage);
		}
	}

	// Unset means the current turn has no final agent text yet: either none has arrived since
	// the last user message, or a ToolCall follows the latest text. Callers should wait for the
	// next EAIAssistantConversationUpdateType::Complete event.
	// Also Unset for a degenerate conversation with no user message at all; callers
	// rely on FAIAssistantInstanceState::HandleWebApplicationShutdown as the cancellation
	// channel for that case.
	static TOptional<FString> ExtractLatestAgentText(const FConversation& Conversation)
	{
		int32 LastUserIdx = -1;
		for (int32 Idx = Conversation.Messages.Num() - 1; Idx >= 0; --Idx)
		{
			if (Conversation.Messages[Idx].MessageRole == EMessageRole::User)
			{
				LastUserIdx = Idx;
				break;
			}
		}
		if (LastUserIdx == -1)
		{
			return {};
		}
		// Scan the current turn (everything after the last User message: the prompt or a
		// tool_response) from newest to oldest. A ToolCall after the latest text means the tool
		// round is unfinished and that text is interim ("Now I'll run the script..."), so wait for
		// the reply after the tool_response. A ToolCall before the latest text is ignored: the
		// backend answers `action_title` itself, and the frontend hides sub-agent calls and their
		// results, so neither leaves a User message behind. Interim text before a permission
		// prompt or a plan card, which the frontend also hides, still waits because the agent
		// sends `action_title` after it in the same batch.
		for (int32 Idx = Conversation.Messages.Num() - 1; Idx > LastUserIdx; --Idx)
		{
			const FMessage& Message = Conversation.Messages[Idx];
			if (Message.MessageRole != EMessageRole::Agent)
			{
				continue;
			}
			for (int32 ContentIdx = Message.MessageContent.Num() - 1; ContentIdx >= 0; --ContentIdx)
			{
				const FMessageContent& Content = Message.MessageContent[ContentIdx];
				if (Content.ContentType == EMessageContentType::ToolCall)
				{
					// Tool round still in progress; wait for the agent's reply after it.
					return {};
				}
				if (Content.ContentType == EMessageContentType::Text)
				{
					if (const FTextMessageContent* Text =
							Content.Content.TryGet<FTextMessageContent>())
					{
						return Text->Text;
					}
				}
			}
		}
		return {};
	}
}

namespace
{
	using UE::AIAssistant::FConversationId;
	using UE::AIAssistant::FConversation;
	using UE::AIAssistant::FConversationUpdateEvent;
	using UE::AIAssistant::FAIAssistantInstanceState;
	using UE::AIAssistant::FWebApplication;
	using UE::AIAssistant::CreateUserMessage;
	using UE::AIAssistant::FAddMessageToConversationOptions;
	using UE::AIAssistant::MakeConversationId;

	TStrongObjectPtr<UAsyncFunctionResultString> FutureToAsyncResult(
		TFuture<TValueOrError<FString, FString>> Future)
	{
		TStrongObjectPtr<UAsyncFunctionResultString> Result(
			NewObject<UAsyncFunctionResultString>());
		MoveTemp(Future).Next(
			[StrongResult = Result](TValueOrError<FString, FString> AsyncResult) mutable
			{
				if (AsyncResult.HasError())
				{
					StrongResult->SetError(AsyncResult.StealError());
				}
				else
				{
					StrongResult->SetValue(AsyncResult.StealValue());
				}
			});
		return Result;
	}

	// Build a UAsyncFunctionResultString that has already failed with `Error`.
	TStrongObjectPtr<UAsyncFunctionResultString> MakeImmediateErrorResult(const FString& Error)
	{
		using namespace UE::AsyncFunctionResult;

		return TStrongObjectPtr<UAsyncFunctionResultString>(MakeErrorResult<UAsyncFunctionResultString>(Error));
	}

	FAddMessageToConversationOptions BuildUserSendOptions(
		const FString& InConversationId,
		const TArray<FAIAssistantContentItem>& Content,
		const FString& HiddenContext)
	{
		FAddMessageToConversationOptions Options = CreateUserMessage(Content, HiddenContext);
		if (InConversationId.IsEmpty())
		{
			Options.NewConversation = true;
		}
		else
		{
			Options.ConversationId = MakeConversationId(InConversationId);
		}
		return Options;
	}

	// Text-only convenience: a single visible text item plus the hidden block.
	FAddMessageToConversationOptions BuildUserSendOptions(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext)
	{
		return BuildUserSendOptions(
			InConversationId, { FAIAssistantContentItem::MakeText(Message) }, HiddenContext);
	}

}

namespace UE::AIAssistant
{
	// State machine that drives SendTextMessageAndGetReply.
	//
	// Owned by FAIAssistantInstanceState::InFlightSessions while in flight. Receives
	// conversation events via HandleUpdate (called from FAIAssistantInstanceState's
	// multicast forwarding lambda) and resolves its promise when the agent
	// text reply arrives, when generation is stopped, or when the owning
	// FAIAssistantInstanceState is destroyed (via CancelWithShutdown).
	//
	// The session keeps a reply that it reads while background work can still
	// start a turn. The session then waits for the Complete event of that turn, and
	// FAIAssistantInstanceState calls CheckBackgroundWork about once a second for
	// background work that ends without a turn and for the limit of the wait.
	class FSendAndReplySession : public TSharedFromThis<FSendAndReplySession>
	{
	public:
		explicit FSendAndReplySession(TWeakPtr<FAIAssistantInstanceState> InState)
			: State(MoveTemp(InState))
		{
		}

		TFuture<TValueOrError<FString, FString>> GetFuture()
		{
			return Promise.GetFuture();
		}

		void Start(
			FWebApplication& InWebApplication,
			const FString& InConversationId,
			const TArray<FAIAssistantContentItem>& Content,
			const FString& HiddenContext)
		{
			if (!InConversationId.IsEmpty())
			{
				BoundConversationId = MakeConversationId(InConversationId);
			}
			InWebApplication.AddUserMessageToConversation(
				BuildUserSendOptions(InConversationId, Content, HiddenContext)).Next(
					[WeakThis = AsWeak()](TValueOrError<FConversationId, FString> Result)
					{
						TSharedPtr<FSendAndReplySession> This = WeakThis.Pin();
						if (!This) return;
						This->OnSendResolved(MoveTemp(Result));
					});
		}

		void HandleUpdate(FWebApplication& InWebApplication, const FConversationUpdateEvent& Event)
		{
			if (bCompleted) return;
			// Wait until we know which conversation we're bound to. The send
			// future resolves to that ID; until then there's nothing to filter on.
			if (!BoundConversationId.IsSet() ||
				BoundConversationId->Id != Event.ConversationId.Id)
			{
				return;
			}
			switch (Event.UpdateType)
			{
			case EAIAssistantConversationUpdateType::Started:
				bTurnOpen = true;
				++TurnEventCount;
				QuietSeconds = 0.0f;
				break;
			case EAIAssistantConversationUpdateType::Complete:
				bTurnOpen = false;
				++TurnEventCount;
				QuietSeconds = 0.0f;
				FetchConversation(InWebApplication, /*bIsBackgroundCheck=*/false);
				break;
			case EAIAssistantConversationUpdateType::Stopped:
				if (KeptReply.IsSet())
				{
					// After a stop the page keeps outcomes for the next prompt, so no
					// background work starts another turn.
					ResolveWithReply(MoveTemp(*KeptReply));
				}
				else
				{
					ResolveWithError(
						FString(TEXT("AI Assistant generation stopped before reply")));
				}
				break;
			default:
				break;
			}
		}

		void CancelWithShutdown()
		{
			ResolveWithError(AIAssistantShutDownMessage);
		}

		// Whether this session read a reply and kept it because background work can still
		// start a turn.
		bool IsWaitingOnBackgroundWork() const
		{
			return !bCompleted && KeptReply.IsSet();
		}

		// Advance the wait budget and return the kept reply at the limit, including when a
		// page reload interrupted an open turn. Otherwise fetch again when no turn or host
		// background work is pending.
		void CheckBackgroundWork(FWebApplication& InWebApplication, const float ElapsedSeconds)
		{
			if (!IsWaitingOnBackgroundWork())
			{
				return;
			}
			QuietSeconds += ElapsedSeconds;
			if (QuietSeconds >= FAIAssistantInstanceState::BackgroundWorkWaitLimitSeconds)
			{
				ResolveWithReply(MoveTemp(*KeptReply));
				return;
			}
			if (bTurnOpen
				|| bBackgroundCheckFetching
				|| InWebApplication.HasPendingBackgroundedCall(BoundConversationId->Id))
			{
				return;
			}
			bBackgroundCheckFetching = true;
			FetchConversation(InWebApplication, /*bIsBackgroundCheck=*/true);
		}

	private:
		void OnSendResolved(TValueOrError<FConversationId, FString> Result)
		{
			if (bCompleted) return;
			if (Result.HasError())
			{
				ResolveWithError(Result.StealError());
				return;
			}
			BoundConversationId = Result.StealValue();
		}

		// Fetch messages from the last user message to evaluate the reply and background work.
		void FetchConversation(FWebApplication& InWebApplication, const bool bIsBackgroundCheck)
		{
			FGetConversationOptions Options;
			Options.FromLastUserMessage = true;
			InWebApplication.GetConversation(BoundConversationId, Options).Next(
				[WeakThis = AsWeak(),
				 WeakWebApplication = InWebApplication.AsWeak(),
				 bIsBackgroundCheck,
				 SentAtTurnEventCount = TurnEventCount](
					TValueOrError<FConversation, FString> Result)
				{
					TSharedPtr<FSendAndReplySession> This = WeakThis.Pin();
					if (!This) return;
					This->OnConversationFetched(
						WeakWebApplication.Pin().Get(),
						MoveTemp(Result),
						bIsBackgroundCheck,
						SentAtTurnEventCount);
				});
		}

		// Resolve with the fetched reply, or keep it while background work can still start a
		// turn. WebApplication is null once the application that served the fetch is gone.
		void OnConversationFetched(
			const FWebApplication* WebApplication,
			TValueOrError<FConversation, FString> Result,
			const bool bIsBackgroundCheck,
			const int32 SentAtTurnEventCount)
		{
			if (bCompleted) return;
			if (bIsBackgroundCheck)
			{
				bBackgroundCheckFetching = false;
			}
			if (Result.HasError())
			{
				if (!KeptReply.IsSet())
				{
					ResolveWithError(Result.StealError());
				}
				else if (FWebApplication::IsConversationNotFoundError(Result.GetError()))
				{
					// The page cannot find this conversation. End the wait with the kept reply.
					ResolveWithReply(MoveTemp(*KeptReply));
				}
				// With a kept reply, a later check retries any other fetch error, including
				// cancellation by a reload.
				return;
			}
			const FConversation& Conversation = Result.GetValue();
			check(BoundConversationId.IsSet());
			// The page answers under the conversation's current ID, which differs from the bound
			// one when the page renamed the conversation after it started generating.
			if (Conversation.Descriptor.ConversationId.IsSet() &&
				Conversation.Descriptor.ConversationId->Id != BoundConversationId->Id)
			{
				UE_LOGF(LogAIAssistant, Warning,
					"Conversation %ls replied under the conversation ID %ls",
					*BoundConversationId->Id, *Conversation.Descriptor.ConversationId->Id);
			}
			if (SentAtTurnEventCount != TurnEventCount)
			{
				// A turn started or ended after the fetch was sent, so the fetched text can be
				// partial or older than that turn. The Complete event of that turn fetches
				// again.
				return;
			}
			// While the page keeps outcomes for the next prompt, no background work starts a
			// turn, so a call that still runs does not delay the reply.
			const bool bOutcomesHeld = Conversation.BackgroundOutcomesHeld.Get(false);
			TOptional<FString> AgentText = ExtractLatestAgentText(Conversation);
			if (!AgentText.IsSet())
			{
				if (bOutcomesHeld && KeptReply.IsSet())
				{
					// The turn that an outcome started failed before any agent text.
					ResolveWithReply(MoveTemp(*KeptReply));
				}
				// Without final text, wait for another update or the background wait limit.
				return;
			}
			const bool bAwaitsBackgroundWork = !bOutcomesHeld
				&& (Conversation.BackgroundTurnPending.Get(false)
					|| (WebApplication
						&& WebApplication->HasPendingBackgroundedCall(BoundConversationId->Id)));
			if (bAwaitsBackgroundWork)
			{
				KeptReply = MoveTemp(AgentText);
				if (TSharedPtr<FAIAssistantInstanceState> Pinned = State.Pin())
				{
					Pinned->StartBackgroundWorkCheck();
				}
				return;
			}
			ResolveWithReply(MoveTemp(*AgentText));
		}

		// Serialize the conversation id and reply, then complete the session.
		void ResolveWithReply(FString Reply)
		{
			FSendTextMessageReply Payload;
			Payload.ConversationId = BoundConversationId->Id;
			Payload.Reply = MoveTemp(Reply);
			ResolveWithValue(Payload.ToJson(/*bPrettyPrint=*/false));
		}

		void ResolveWith(TValueOrError<FString, FString> Result)
		{
			if (bCompleted) return;
			bCompleted = true;
			Promise.SetValue(MoveTemp(Result));
			if (TSharedPtr<FAIAssistantInstanceState> Pinned = State.Pin())
			{
				Pinned->OnSessionFinished(*this);
			}
		}

		void ResolveWithValue(FString Value)
		{
			ResolveWith(MakeValue(MoveTemp(Value)));
		}

		void ResolveWithError(FString Error)
		{
			ResolveWith(MakeError(MoveTemp(Error)));
		}

		TWeakPtr<FAIAssistantInstanceState> State;
		TPromise<TValueOrError<FString, FString>> Promise;
		TOptional<FConversationId> BoundConversationId;
		bool bCompleted = false;
		// True from a Started event to the Complete event that follows it.
		bool bTurnOpen = false;
		// Number of Started and Complete events received. A fetch result is used only when
		// no such event arrived after the fetch was sent.
		int32 TurnEventCount = 0;
		// The last reply read while background work could still start a turn.
		TOptional<FString> KeptReply;
		// Time that CheckBackgroundWork counted with a kept reply since the last Started or
		// Complete event.
		float QuietSeconds = 0.0f;
		// True while a fetch from CheckBackgroundWork is in flight.
		bool bBackgroundCheckFetching = false;
	};

	// One queued FAIAssistantInstanceState::CreateConversation request.
	struct FPendingConversationCreate
	{
		// System prompt to apply to the new conversation; empty for none.
		FString SystemPrompt;
		// Dev-options JSON object string to apply to the new conversation;
		// empty for none.
		FString DevOptionsJson;
		// Resolves with the new conversation's canonical id, or with an error.
		TPromise<TValueOrError<FConversationId, FString>> Promise;
		// Set once StartNextPendingCreate has issued this request's frontend
		// call, making a second start of the same request a no-op.
		bool bStarted = false;
		// Set once the frontend's createConversation call succeeds; the request
		// then resolves on the next novel-conversation-id MessagesUpdated event.
		bool bFrontendCallSucceeded = false;
	};

	FAIAssistantInstanceState::FAIAssistantInstanceState(UAIAssistantInstance* InOwner)
		: Owner(InOwner)
	{
	}

	void FAIAssistantInstanceState::Subscribe(FWebApplication& InWebApplication)
	{
		CurrentWebApplication = InWebApplication.AsWeak();
		InWebApplication.OnConversationUpdated.AddLambda(
			[WeakThis = AsWeak()](FWebApplication& WebApplication, const FConversationUpdateEvent& Event)
			{
				if (TSharedPtr<FAIAssistantInstanceState> Pinned = WeakThis.Pin())
				{
					Pinned->OnConversationUpdated(WebApplication, Event);
				}
			});
	}

	FAIAssistantInstanceState::~FAIAssistantInstanceState()
	{
		FTSTicker::GetCoreTicker().RemoveTicker(BackgroundWorkCheckHandle);
		HandleWebApplicationShutdown();
	}

	void FAIAssistantInstanceState::HandleWebApplicationShutdown()
	{
		// Move out before draining so that ResolveWithError -> OnSessionFinished ->
		// InFlightSessions.RemoveAll is a no-op and does not mutate the range we're
		// iterating.
		TArray<TSharedRef<FSendAndReplySession>> Sessions = MoveTemp(InFlightSessions);
		for (const TSharedRef<FSendAndReplySession>& Session : Sessions)
		{
			Session->CancelWithShutdown();
		}
		// Same move-out pattern for pending creates: a promise continuation that
		// re-enters CreateConversation appends to a fresh, empty array.
		TArray<TSharedPtr<FPendingConversationCreate>> Creates = MoveTemp(PendingCreates);
		for (const TSharedPtr<FPendingConversationCreate>& Pending : Creates)
		{
			Pending->Promise.SetValue(MakeError(AIAssistantShutDownMessage));
		}
	}

	void FAIAssistantInstanceState::SetOwner(UAIAssistantInstance* InOwner)
	{
		Owner = InOwner;
	}

	TStrongObjectPtr<UAsyncFunctionResultString> FAIAssistantInstanceState::SendTextMessage(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext,
		const bool bKeepSelection,
		const FString& HostSurface)
	{
		if (bKeepSelection && InConversationId.IsEmpty())
		{
			return MakeImmediateErrorResult(KeepSelectionNeedsConversationMessage);
		}
		TSharedPtr<FWebApplication> WebApplication = CurrentWebApplication.Pin();
		if (!WebApplication)
		{
			return MakeImmediateErrorResult(AIAssistantUnavailableMessage);
		}
		FAddMessageToConversationOptions Options =
			BuildUserSendOptions(InConversationId, Message, HiddenContext);
		if (bKeepSelection)
		{
			Options.KeepSelection = true;
		}
		if (!HostSurface.IsEmpty())
		{
			Options.HostSurface = HostSurface;
		}
		TFuture<TValueOrError<FConversationId, FString>> Future =
			WebApplication->AddUserMessageToConversation(MoveTemp(Options));
		return FutureToAsyncResult(MoveTemp(Future).Next(
			[](TValueOrError<FConversationId, FString> Result) -> TValueOrError<FString, FString>
			{
				if (Result.HasError())
				{
					return MakeError(Result.StealError());
				}
				return MakeValue(Result.StealValue().Id);
			}));
	}

	TStrongObjectPtr<UAsyncFunctionResultString> FAIAssistantInstanceState::CreateConversation(
		const FString& SystemPrompt,
		const FString& DevOptionsJson)
	{
		if (!CurrentWebApplication.IsValid())
		{
			return MakeImmediateErrorResult(AIAssistantUnavailableMessage);
		}
		// Explicit creation exists because the implicit NewConversation path does
		// not reliably switch the frontend's active conversation, mis-routing tool
		// responses that arrive later. Requests queue FIFO; only the head is in
		// flight at a time, because the id is learned from update events and
		// concurrent creations would be indistinguishable.
		TSharedPtr<FPendingConversationCreate> Pending =
			MakeShared<FPendingConversationCreate>();
		Pending->SystemPrompt = SystemPrompt;
		Pending->DevOptionsJson = DevOptionsJson;
		TFuture<TValueOrError<FConversationId, FString>> Future =
			Pending->Promise.GetFuture();
		PendingCreates.Add(MoveTemp(Pending));
		StartNextPendingCreate();
		return FutureToAsyncResult(MoveTemp(Future).Next(
			[](TValueOrError<FConversationId, FString> Result) -> TValueOrError<FString, FString>
			{
				if (Result.HasError())
				{
					return MakeError(Result.StealError());
				}
				return MakeValue(Result.StealValue().Id);
			}));
	}

	void FAIAssistantInstanceState::StartNextPendingCreate()
	{
		if (PendingCreates.IsEmpty() || PendingCreates[0]->bStarted)
		{
			return;
		}
		TSharedPtr<FWebApplication> WebApplication = CurrentWebApplication.Pin();
		if (!WebApplication)
		{
			TArray<TSharedPtr<FPendingConversationCreate>> Drained = MoveTemp(PendingCreates);
			for (const TSharedPtr<FPendingConversationCreate>& Pending : Drained)
			{
				Pending->Promise.SetValue(MakeError(AIAssistantUnavailableMessage));
			}
			return;
		}
		// The continuation holds its own record weakly: if the queue was drained
		// (shutdown/rebind) before the frontend call completed, the pin fails and
		// the stale completion is ignored rather than mistaken for a newer head.
		FPendingConversationCreate& Head = *PendingCreates[0];
		Head.bStarted = true;
		WebApplication->CreateConversation(Head.SystemPrompt, Head.DevOptionsJson).Next(
			[WeakThis = AsWeak(),
			 WeakPending = TWeakPtr<FPendingConversationCreate>(PendingCreates[0])](
				const TValueOrError<void, FString>& Result)
			{
				TSharedPtr<FAIAssistantInstanceState> This = WeakThis.Pin();
				TSharedPtr<FPendingConversationCreate> Pending = WeakPending.Pin();
				if (!This || !Pending ||
					This->PendingCreates.IsEmpty() || This->PendingCreates[0] != Pending)
				{
					return;
				}
				if (Result.HasError())
				{
					// Pop before rejecting: the promise continuation runs inline
					// and may re-enter and enqueue a new request.
					This->PendingCreates.RemoveAt(0);
					Pending->Promise.SetValue(MakeError(Result.GetError()));
					This->StartNextPendingCreate();
					return;
				}
				// Arm the request: OnConversationUpdated resolves it with the
				// first novel conversation id. The frontend resolves the
				// createConversation call before emitting events for the new
				// conversation, and both arrive as discrete game-thread
				// dispatches, so arming always happens before that first event.
				Pending->bFrontendCallSucceeded = true;
			});
	}

	TStrongObjectPtr<UAsyncFunctionResultString>
	FAIAssistantInstanceState::SendTextMessageAndGetReply(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext)
	{
		return SendMessageAndGetReply(
			InConversationId, { FAIAssistantContentItem::MakeText(Message) },
			HiddenContext);
	}

	TStrongObjectPtr<UAsyncFunctionResultString>
	FAIAssistantInstanceState::SendMessageAndGetReply(
		const FString& InConversationId,
		const TArray<FAIAssistantContentItem>& Content,
		const FString& HiddenContext)
	{
		if (Content.IsEmpty())
		{
			return MakeImmediateErrorResult(EmptyContentMessage);
		}
		TSharedPtr<FWebApplication> WebApplication = CurrentWebApplication.Pin();
		if (!WebApplication)
		{
			return MakeImmediateErrorResult(AIAssistantUnavailableMessage);
		}
		TSharedRef<FSendAndReplySession> Session =
			MakeShared<FSendAndReplySession>(AsWeak());
		TFuture<TValueOrError<FString, FString>> Future = Session->GetFuture();
		InFlightSessions.Add(Session);
		Session->Start(*WebApplication, InConversationId, Content, HiddenContext);
		return FutureToAsyncResult(MoveTemp(Future));
	}

	TStrongObjectPtr<UAsyncFunctionResultString> FAIAssistantInstanceState::GetConversationJson(
		const FString& InConversationId)
	{
		TSharedPtr<FWebApplication> WebApplication = CurrentWebApplication.Pin();
		if (!WebApplication)
		{
			return MakeImmediateErrorResult(AIAssistantUnavailableMessage);
		}
		TOptional<FConversationId> Id = InConversationId.IsEmpty()
			? TOptional<FConversationId>{}
			: TOptional<FConversationId>(MakeConversationId(InConversationId));
		TFuture<TValueOrError<FConversation, FString>> Future = WebApplication->GetConversation(Id);
		return FutureToAsyncResult(MoveTemp(Future).Next(
			[](TValueOrError<FConversation, FString> Result) -> TValueOrError<FString, FString>
			{
				if (Result.HasError())
				{
					return MakeError(Result.StealError());
				}
				return MakeValue(Result.StealValue().ToJson(false));
			}));
	}

	void FAIAssistantInstanceState::OnConversationUpdated(
		FWebApplication& InWebApplication, const FConversationUpdateEvent& Event)
	{
		if (Event.UpdateType == EAIAssistantConversationUpdateType::MessagesUpdated)
		{
			// The frontend never returns the new conversation's id directly; the
			// only place it ever appears is this event stream. So once the
			// frontend call has succeeded, treat the first MessagesUpdated event
			// whose conversation id we have not seen before as the created
			// conversation, and resolve the head request with that id.
			//
			// KnownConversationIds defines "seen before": every id observed in a
			// MessagesUpdated event since this state subscribed. Conversations
			// that were already emitting events (e.g. another agent mid-turn) are
			// in the set, so their updates cannot be mistaken for the new
			// conversation. This check runs before the id is added below, so the
			// current event's id still counts as unseen.
			if (!PendingCreates.IsEmpty() &&
				PendingCreates[0]->bFrontendCallSucceeded &&
				!KnownConversationIds.Contains(Event.ConversationId.Id))
			{
				// Pop before resolving: the promise continuation runs inline and
				// may re-enter and enqueue a new request.
				TSharedPtr<FPendingConversationCreate> Resolved = PendingCreates[0];
				PendingCreates.RemoveAt(0);
				Resolved->Promise.SetValue(MakeValue(Event.ConversationId));
				StartNextPendingCreate();
			}
			KnownConversationIds.Add(Event.ConversationId.Id);
		}

		TArray<TSharedRef<FSendAndReplySession>> Snapshot = InFlightSessions;
		for (const TSharedRef<FSendAndReplySession>& Session : Snapshot)
		{
			Session->HandleUpdate(InWebApplication, Event);
		}
		UAIAssistantInstance* Target = Owner.Get();
		if (Target)
		{
			Target->OnConversationUpdated.Broadcast(
				Event.ConversationId.Id, Event.UpdateType);
		}
	}

	void FAIAssistantInstanceState::StartBackgroundWorkCheck()
	{
		if (BackgroundWorkCheckHandle.IsValid())
		{
			return;
		}
		BackgroundWorkCheckHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateLambda(
				[WeakThis = AsWeak()](float) -> bool
				{
					const TSharedPtr<FAIAssistantInstanceState> This = WeakThis.Pin();
					// The ticker passes the frame time, not the time since it last fired.
					return This.IsValid()
						&& This->CheckBackgroundWork(BackgroundWorkCheckIntervalSeconds);
				}),
			BackgroundWorkCheckIntervalSeconds);
	}

	bool FAIAssistantInstanceState::CheckBackgroundWork(const float ElapsedSeconds)
	{
		if (const TSharedPtr<FWebApplication> WebApplication = CurrentWebApplication.Pin())
		{
			// The loop runs over a copy, because a session that resolves removes itself from
			// InFlightSessions.
			const TArray<TSharedRef<FSendAndReplySession>> Snapshot = InFlightSessions;
			for (const TSharedRef<FSendAndReplySession>& Session : Snapshot)
			{
				Session->CheckBackgroundWork(*WebApplication, ElapsedSeconds);
			}
		}
		return InFlightSessions.ContainsByPredicate(
			[](const TSharedRef<FSendAndReplySession>& Session)
			{
				return Session->IsWaitingOnBackgroundWork();
			});
	}

	void FAIAssistantInstanceState::OnSessionFinished(FSendAndReplySession& Session)
	{
		InFlightSessions.RemoveAll(
			[&Session](const TSharedRef<FSendAndReplySession>& InSession)
			{
				return &InSession.Get() == &Session;
			});
	}
}

namespace
{
	TStrongObjectPtr<UAIAssistantInstance>& GetInstanceSingleton()
	{
		static TStrongObjectPtr<UAIAssistantInstance> InstanceSingleton;
		return InstanceSingleton;
	}
}

void UAIAssistantInstance::Bind(FSimpleMulticastDelegate& UnbindDelegate)
{
	check(!State.IsValid());
	State = MakeShared<FAIAssistantInstanceState>(this);
	OnPreExitSubscription = UE::ToolsetRegistry::FDelegateHandleRaii::Create(
		UnbindDelegate,
		UnbindDelegate.AddUObject(this, &UAIAssistantInstance::Unbind));
}

void UAIAssistantInstance::Unbind()
{
	WebApplicationShutdownSubscription.Reset();
	if (State)
	{
		State->HandleWebApplicationShutdown();
		State.Reset();
	}
	BoundWebApplication.Reset();
	OnPreExitSubscription.Reset();
}

void UAIAssistantInstance::BindToWebApplication(TSharedRef<FWebApplication> NewWebApplication)
{
	check(State.IsValid());
	if (BoundWebApplication.Pin() == NewWebApplication)
	{
		return;
	}
	WebApplicationShutdownSubscription.Reset();
	State->HandleWebApplicationShutdown();
	State->Subscribe(*NewWebApplication);
	WebApplicationShutdownSubscription = UE::ToolsetRegistry::FDelegateHandleRaii::Create(
		NewWebApplication->OnShutdown,
		NewWebApplication->OnShutdown.AddUObject(
			this, &UAIAssistantInstance::HandleBoundWebApplicationShutdown));
	BoundWebApplication = NewWebApplication;
}

void UAIAssistantInstance::HandleBoundWebApplicationShutdown()
{
	WebApplicationShutdownSubscription.Reset();
	if (State)
	{
		State->HandleWebApplicationShutdown();
	}
	BoundWebApplication.Reset();
}

FAIAssistantInstanceState& UAIAssistantInstance::GetState() const
{
	check(State.IsValid());
	return *State;
}

void UAIAssistantInstance::BeginDestroy()
{
	Unbind();
	Super::BeginDestroy();
}

UAIAssistantInstance* UAIAssistantInstance::EnsureSingleton()
{
	TStrongObjectPtr<UAIAssistantInstance>& InstanceSingleton = GetInstanceSingleton();
	if (InstanceSingleton.IsValid())
	{
		return InstanceSingleton.Get();
	}
	InstanceSingleton.Reset(NewObject<UAIAssistantInstance>());
	// Bind registers Unbind against FCoreDelegates::OnPreExit via AddUObject.
	// Once Unbind has drained the instance's own state, this second
	// subscription releases the static GC root so the UObject can be collected
	// before the engine's UObject system tears down.
	InstanceSingleton->Bind();
	FCoreDelegates::OnPreExit.AddLambda([]
	{
		GetInstanceSingleton().Reset();
	});
	return InstanceSingleton.Get();
}

UAsyncFunctionResultString* UAIAssistantInstance::WithActiveState(
	TFunctionRef<TStrongObjectPtr<UAsyncFunctionResultString>(
		FAIAssistantInstanceState&)> UsingActiveState,
	const bool bInvokePanel)
{
	// A state from SetInstanceStateForTesting takes the place of the singleton's state.
	if (const TSharedPtr<UE::AIAssistant::FAIAssistantInstanceState> TestState =
		UE::AIAssistant::InstanceStateForTesting.Pin())
	{
		return UsingActiveState(*TestState).Get();
	}
	UAIAssistantInstance* InstanceSingleton = EnsureSingleton();
	TStrongObjectPtr<UAsyncFunctionResultString> Result;
	UE::AIAssistant::WithAvailableWebApplication(
		[InstanceSingleton, &Result, &UsingActiveState](TSharedRef<FWebApplication> WebApplication)
		{
			InstanceSingleton->BindToWebApplication(WebApplication);
			Result = UsingActiveState(InstanceSingleton->GetState());
		},
		[&Result](const FString& Error)
		{
			Result = MakeImmediateErrorResult(Error);
		},
		bInvokePanel);
	return Result.Get();
}

UAIAssistantInstance* UAIAssistantInstance::GetAndBind(const bool bInvokePanel)
{
	UAIAssistantInstance* InstanceSingleton = EnsureSingleton();
	// Best-effort: bind to the active WebApplication if the panel is up. If
	// it isn't, the next conversation-driving call will bind via WithActiveState;
	// the singleton itself is valid either way.
	UE::AIAssistant::WithAvailableWebApplication(
		[InstanceSingleton](TSharedRef<FWebApplication> WebApplication)
		{
			InstanceSingleton->BindToWebApplication(WebApplication);
		},
		[](const FString&) { /* panel unavailable; binding deferred */ },
		bInvokePanel);
	return InstanceSingleton;
}

UAIAssistantInstance* UAIAssistantInstance::Get()
{
	return GetAndBind(/*bInvokePanel=*/true);
}

UAIAssistantInstance* UAIAssistantInstance::GetWithoutOpeningPanel()
{
	return GetAndBind(/*bInvokePanel=*/false);
}

UAsyncFunctionResultString* UAIAssistantInstance::CreateConversation(
	const FString& SystemPrompt, const FString& DevOptionsJson)
{
	return WithActiveState(
		[&SystemPrompt, &DevOptionsJson](FAIAssistantInstanceState& State)
		{
			return State.CreateConversation(SystemPrompt, DevOptionsJson);
		});
}

UAsyncFunctionResultString* UAIAssistantInstance::SendTextMessage(
	const FString& InConversationId, const FString& Message, const FString& HiddenContext)
{
	return WithActiveState(
		[&InConversationId, &Message, &HiddenContext](FAIAssistantInstanceState& State)
		{
			return State.SendTextMessage(InConversationId, Message, HiddenContext);
		});
}

UAsyncFunctionResultString* UAIAssistantInstance::SendTextMessageWithoutInvokingPanel(
	const FString& InConversationId,
	const FString& Message,
	const FString& HiddenContext,
	const FString& HostSurface)
{
	// Only the singleton needs the panel's web application.
	if (!UE::AIAssistant::InstanceStateForTesting.IsValid())
	{
		UAIAssistantSubsystem::GetAIAssistantModule().EnsureAssistantPanelAvailable();
	}
	return WithActiveState(
		[&InConversationId, &Message, &HiddenContext, &HostSurface](FAIAssistantInstanceState& State)
		{
			return State.SendTextMessage(
				InConversationId, Message, HiddenContext, /*bKeepSelection=*/false, HostSurface);
		},
		/*bInvokePanel=*/false);
}

UAsyncFunctionResultString* UAIAssistantInstance::SendTextMessageInBackground(
	const FString& InConversationId, const FString& Message, const FString& HiddenContext)
{
	return WithActiveState(
		[&InConversationId, &Message, &HiddenContext](FAIAssistantInstanceState& State)
		{
			return State.SendTextMessage(
				InConversationId, Message, HiddenContext, /*bKeepSelection=*/true);
		},
		/*bInvokePanel=*/false);
}

UAsyncFunctionResultString* UAIAssistantInstance::SendTextMessageAndGetReply(
	const FString& InConversationId, const FString& Message, const FString& HiddenContext)
{
	return WithActiveState(
		[&InConversationId, &Message, &HiddenContext](FAIAssistantInstanceState& State)
		{
			return State.SendTextMessageAndGetReply(InConversationId, Message, HiddenContext);
		});
}

UAsyncFunctionResultString* UAIAssistantInstance::SendMessageAndGetReply(
	const FString& InConversationId, const TArray<FAIAssistantContentItem>& Content,
	const FString& HiddenContext)
{
	return WithActiveState(
		[&InConversationId, &Content, &HiddenContext](FAIAssistantInstanceState& State)
		{
			return State.SendMessageAndGetReply(InConversationId, Content, HiddenContext);
		});
}

UAsyncFunctionResultString* UAIAssistantInstance::GetConversationJson(
	const FString& InConversationId)
{
	return WithActiveState(
		[&InConversationId](FAIAssistantInstanceState& State)
		{
			return State.GetConversationJson(InConversationId);
		},
		/*bInvokePanel=*/false);
}
