// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Online/Trace/SpanContext.h"

namespace UE::Online::Trace
{

/**
 * The context the innermost live FSpanActivation, or FScopedSpan of an enabled scope, made current on this thread;
 * invalid when there is none or with tracing compiled out. It does not follow work onto other threads or tasks:
 * capture it where the work is launched and activate it where the work runs.
 */
[[nodiscard]] ONLINETRACINGINTERFACE_API FSpanContext GetCurrentSpanContext();

/** Whether the calling thread runs code a provider's drain calls, such as a sink, where a start records nothing. */
[[nodiscard]] ONLINETRACINGINTERFACE_API bool IsTracingSuppressedOnThisThread();

namespace Private
{
	/** One suppression scope on the calling thread; use FTracingSuppressionScope. */
	ONLINETRACINGINTERFACE_API void EnterTracingSuppression();
	ONLINETRACINGINTERFACE_API void LeaveTracingSuppression();

	/** Makes Context current on this thread and returns the one it replaced. Activations call it in strict nesting. */
	ONLINETRACINGINTERFACE_API FSpanContext ExchangeCurrentSpanContext(const FSpanContext& Context);

	/** A token for the thread an activation was made on and, in builds with ensures, how deeply it nests there. */
	struct FActivationRecord
	{
		uint64 ThreadToken = 0;
#if DO_ENSURE
		uint32 Depth = 0;
#endif
	};

	/** Makes Context current on this thread, as ExchangeCurrentSpanContext does, and fills Record for EndActivation. */
	ONLINETRACINGINTERFACE_API FSpanContext BeginActivation(const FSpanContext& Context, FActivationRecord& Record);

	/**
	 * Ends the activation Record describes, which made Activated current in place of Previous. On its own thread it
	 * restores Previous, failing an ensure when out of order. On another thread it changes neither thread's context,
	 * and fails an ensure.
	 */
	ONLINETRACINGINTERFACE_API void EndActivation(const FSpanContext& Previous, const FSpanContext& Activated, const FActivationRecord& Record);

#if UE_ONLINE_TRACING_TEST_SEAMS
	/** For a test that ended an activation on another thread: this thread's live activations become none. */
	ONLINETRACINGINTERFACE_API void ResetActivationDepthForTest();
#endif
}

/** Suppresses tracing on the calling thread while it lives; scopes nest. */
class FTracingSuppressionScope
{
public:
	FTracingSuppressionScope()
	{
		Private::EnterTracingSuppression();
	}

	~FTracingSuppressionScope()
	{
		Private::LeaveTracingSuppression();
	}

	FTracingSuppressionScope(const FTracingSuppressionScope&) = delete;
	FTracingSuppressionScope& operator=(const FTracingSuppressionScope&) = delete;
};

} // UE::Online::Trace
