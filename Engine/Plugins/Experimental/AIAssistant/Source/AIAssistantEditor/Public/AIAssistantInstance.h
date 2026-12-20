// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Delegates/Delegate.h"
#include "Misc/CoreDelegates.h"
#include "Templates/Function.h"
#include "Templates/SharedPointer.h"
#include "UObject/Object.h"
#include "UObject/ObjectMacros.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/WeakObjectPtr.h"

#include "ToolsetRegistry/DelegateHandle.h"
#include "AsyncFunctionResult/AsyncFunctionResultString.h"

#include "AIAssistantConversationTypes.h"

#include "AIAssistantInstance.generated.h"

#define UE_API AIASSISTANTEDITOR_API

namespace UE::AIAssistant
{
	class FAIAssistantInstanceAccessor;
	class FAIAssistantInstanceState;
	class FWebApplication;
}

/**
 * Fires on the game thread for every conversation update the active assistant
 * panel produces (start, messages updated, complete, stopped).
 */
DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(
	FAIAssistantOnConversationUpdated,
	const FString&, ConversationId,
	EAIAssistantConversationUpdateType, UpdateType);

/**
 * Entry point for driving the AI Assistant from external callers (Python eval
 * scripts, automation tooling, Blueprints).
 *
 * Use the static `Get()` accessor to obtain the singleton. Member UFUNCTIONs
 * drive sends and conversation fetches; the BlueprintAssignable
 * `OnConversationUpdated` delegate fires per generation round.
 *
 * The AI Assistant has a single active conversation at a time. Conversations
 * are created two ways: explicitly via `CreateConversation()` (which accepts
 * creation options and resolves with the new conversation's canonical ID), or
 * implicitly by passing an empty ConversationId to a send. Pass a
 * previously-returned ID to continue a conversation. Every send returns the
 * canonical ID the message was bound to.
 *
 * Python:
 *   inst = unreal.AIAssistantInstance.get()
 *   inst.on_conversation_updated.add_callable(
 *       lambda event: print(f"{event.update_type}: {event.conversation_id}"))
 *   reply = await inst.send_text_message_and_get_reply("", "Hello", "")
 */
UCLASS(MinimalAPI)
class UAIAssistantInstance : public UObject
{
	GENERATED_BODY()

public:
	/**
	 * Returns the singleton instance, ensuring the AI Assistant panel is open
	 * and the underlying FWebApplication is bound. Re-binds automatically if
	 * the panel is closed and reopened.
	 *
	 * @return The singleton UAIAssistantInstance. Never null; the singleton is
	 *         created on first call and kept alive via TStrongObjectPtr.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAIAssistantInstance* Get();

	/**
	 * Return the singleton without opening or focusing the AI Assistant panel.
	 * If the panel is open, bind the instance to its FWebApplication.
	 *
	 * @return The singleton UAIAssistantInstance. Never null.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAIAssistantInstance* GetWithoutOpeningPanel();

	/** Fires per generation round. See FAIAssistantOnConversationUpdated. */
	UPROPERTY(BlueprintAssignable, Category = "AIAssistant")
	FAIAssistantOnConversationUpdated OnConversationUpdated;

	/**
	 * Create a new conversation and resolve with its canonical id. Pass that id
	 * as InConversationId on subsequent sends to address the conversation.
	 * Concurrent calls are queued and processed one at a time.
	 *
	 * @param SystemPrompt Optional system prompt applied to the new conversation.
	 * @param DevOptionsJson Optional dev-options JSON object string (e.g.
	 *        model/context overrides) applied to the new conversation.
	 * @return Async result resolving with the new conversation's canonical id
	 *         string, or an error string on failure.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* CreateConversation(
		const FString& SystemPrompt,
		const FString& DevOptionsJson);

	/**
	 * Send a text message and resolve with the canonical conversation ID it was
	 * added to. Pass an empty InConversationId to start a new conversation;
	 * the returned ID is the freshly-minted one in that case.
	 *
	 * @param InConversationId Existing conversation ID to continue; empty to
	 *        start a new conversation.
	 * @param Message The user-visible prompt text to send.
	 * @param HiddenContext Additional context appended to the message but not
	 *        displayed to the user.
	 * @return Async result resolving with the canonical conversation ID the
	 *         message was bound to, or an error string on failure.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* SendTextMessage(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext);

	/**
	 * Send a text message as SendTextMessage does, without invoking the AI
	 * Assistant panel's tab. A panel that is already open stays where it is,
	 * shown or not, including in a closed panel drawer. A panel that is not
	 * open opens in the main window's panel drawer, or as a standalone tab
	 * when that window has none.
	 *
	 * IMPORTANT: Fortnite calls this function by reflection, from
	 * ValkyrieGameCreationSubsystem.cpp. Do not rename the function or its
	 * parameters without updating that caller.
	 *
	 * @param InConversationId Existing conversation ID to continue; empty to
	 *        start a new conversation.
	 * @param Message The user-visible prompt text to send.
	 * @param HiddenContext Additional context appended to the message but not
	 *        displayed to the user.
	 * @param HostSurface Name of the host feature that sends the message, such
	 *        as a planning chat, so the assistant's page can tell which feature
	 *        a host message came from. Empty for none.
	 * @return Async result resolving with the canonical conversation ID the
	 *         message was bound to, or an error string on failure.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* SendTextMessageWithoutInvokingPanel(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext,
		const FString& HostSurface = FString(TEXT("")));

	/**
	 * Send a text message to an existing conversation without opening or
	 * focusing the AI Assistant panel. The page must support keepSelection
	 * to preserve the selected conversation and run the target's turn in
	 * the background.
	 *
	 * @param InConversationId Nonempty ID of the conversation to continue.
	 * @param Message The user-visible prompt text to send.
	 * @param HiddenContext Additional context appended to the message but not
	 *        displayed to the user.
	 * @return Async result resolving with the canonical ID of the conversation
	 *         that received the message. Resolves with an error if the panel
	 *         is unavailable, InConversationId is empty, or the page rejects
	 *         the message.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* SendTextMessageInBackground(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext);

	/**
	 * Send a text message and wait for the assistant's reply. To start a new
	 * conversation, pass an empty InConversationId. Tool-call rounds are
	 * transparent: the result waits for the agent's reply after them.
	 *
	 * While background work can start another turn, keep the completed reply
	 * and wait for the reply from that turn. This includes backgrounded host
	 * calls, outcomes in flight, and queued outcomes or sub-agents reported by
	 * the page. The wait includes background work from earlier prompts in the
	 * same conversation.
	 *
	 * When the page holds outcomes, return the available reply without waiting
	 * for more background work. After a reply has been kept, a fetch that cannot
	 * find the conversation in the page returns that kept reply, and a later
	 * check retries any other failed fetch.
	 * The most recent kept reply is also returned after about 30 minutes of
	 * checks without a turn starting or ending, even if a turn remains open.
	 * Editor tick delays can extend this wait.
	 *
	 * The reply answers the most recent prompt in the conversation. If the user
	 * or another caller sends a prompt to the same conversation during the
	 * wait, the call can return the reply to that prompt.
	 *
	 * There is no overall timeout. Before the session has kept a reply, the
	 * background wait limit does not apply. To bound the whole call, impose a
	 * timeout in the caller. A caller that stops waiting does not cancel the
	 * call: the editor keeps the session until one of the rules above resolves
	 * it. Stopping generation resolves with the kept reply when there is one,
	 * and with an error otherwise.
	 *
	 * @param InConversationId Existing conversation ID to continue; empty to
	 *        start a new conversation.
	 * @param Message The user-visible prompt text to send.
	 * @param HiddenContext Additional context appended to the message but not
	 *        displayed to the user.
	 * @return Async result containing JSON with conversationId and reply, or
	 *         an error string on failure or stopped generation.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* SendTextMessageAndGetReply(
		const FString& InConversationId,
		const FString& Message,
		const FString& HiddenContext);

	/**
	 * Send an ordered list of content items (text and/or image) and await the
	 * assistant's reply. Uses the same background wait and result format as
	 * SendTextMessageAndGetReply.
	 *
	 * @param InConversationId Existing conversation ID to continue; empty to
	 *        start a new conversation.
	 * @param Content Ordered list of content items (text and/or image) to send.
	 * @param HiddenContext Additional context appended to the message but not
	 *        displayed to the user.
	 * @return Async result containing JSON with conversationId and reply, or
	 *         an error string on failure or stopped generation.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* SendMessageAndGetReply(
		const FString& InConversationId,
		const TArray<FAIAssistantContentItem>& Content,
		const FString& HiddenContext);

	/**
	 * Resolve with the named conversation serialized as raw JSON.
	 *
	 * @param InConversationId Conversation to fetch; empty for the currently
	 *        active conversation.
	 * @return Async result resolving with the conversation as a JSON string,
	 *         or an error string on failure.
	 *
	 * Unlike the other calls, this never opens or focuses the assistant panel;
	 * it fails with the unavailable error when the panel isn't open.
	 */
	UFUNCTION(BlueprintCallable, Category = "AIAssistant")
	static UE_API UAsyncFunctionResultString* GetConversationJson(
		const FString& InConversationId);

protected:
	UE_API virtual void BeginDestroy() override;

private:
	friend class UE::AIAssistant::FAIAssistantInstanceAccessor;

	/**
	 * Register a cleanup callback against UnbindDelegate that runs Unbind()
	 * before engine teardown.
	 */
	void Bind(FSimpleMulticastDelegate& UnbindDelegate = FCoreDelegates::OnPreExit);

	/**
	 * Drain in-flight sessions, detach from the bound WebApplication's
	 * OnShutdown, and release the UnbindDelegate subscription.
	 */
	void Unbind();

	/**
	 * Subscribe the internal state to WebApplication's OnConversationUpdated
	 * and OnShutdown. If a previous WebApplication is bound, drain any sessions
	 * tied to it before rebinding.
	 */
	void BindToWebApplication(
		TSharedRef<UE::AIAssistant::FWebApplication> WebApplication);

	/**
	 * AddUObject target for the bound WebApplication's OnShutdown. Drains the
	 * state's in-flight sessions and forgets the WebApplication.
	 */
	void HandleBoundWebApplicationShutdown();

	UE::AIAssistant::FAIAssistantInstanceState& GetState() const;

	// Lazily construct and Bind() the process-wide singleton, returning it.
	// The singleton's GC root is released at engine pre-exit (see definition).
	static UAIAssistantInstance* EnsureSingleton();

	// Return the singleton and bind to the panel's FWebApplication if available.
	// When bInvokePanel is true, open and focus the panel before binding.
	static UAIAssistantInstance* GetAndBind(bool bInvokePanel);

	// Run UsingActiveState against the singleton's state, ensuring the state
	// is bound to the currently active WebApplication. Returns an immediate
	// error result if the panel is unavailable. bInvokePanel=false uses the
	// panel only if it is already open, without opening or focusing it.
	static UAsyncFunctionResultString* WithActiveState(
		TFunctionRef<TStrongObjectPtr<UAsyncFunctionResultString>(
			UE::AIAssistant::FAIAssistantInstanceState&)> UsingActiveState,
		bool bInvokePanel = true);

	TSharedPtr<UE::AIAssistant::FAIAssistantInstanceState> State;
	TWeakPtr<UE::AIAssistant::FWebApplication> BoundWebApplication;
	UE::ToolsetRegistry::FDelegateHandleRaii WebApplicationShutdownSubscription;
	UE::ToolsetRegistry::FDelegateHandleRaii OnPreExitSubscription;
};

#undef UE_API
