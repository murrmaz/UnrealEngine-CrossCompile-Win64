// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/CurrentSpanContext.h"

#include "AutoRTFM.h"
#include "Containers/UnrealString.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/TraceIds.h"

#include <atomic>

namespace UE::Online::Trace
{

namespace Private
{
	// The top of this thread's stack of activations; each activation keeps the context it replaced.
	static constinit thread_local FSpanContext GCurrentSpanContext;

	// Nonzero once taken, and unique per thread, as a 64-bit count never wraps: cheaper to read than the thread id.
	static constinit thread_local uint64 GThreadToken = 0;
	static constinit std::atomic<uint64> GLastThreadToken = 0;

	// How many suppression scopes this thread is in; per thread, like the context.
	static constinit thread_local uint32 GSuppressionDepth = 0;

#if DO_ENSURE
	// Live activations made on this thread, so each end can be checked against its own depth.
	static constinit thread_local uint32 GActivationDepth = 0;
#endif

	void EnterTracingSuppression()
	{
		++GSuppressionDepth;
	}

	void LeaveTracingSuppression()
	{
		--GSuppressionDepth;
	}

	FSpanContext ExchangeCurrentSpanContext(const FSpanContext& Context)
	{
		const FSpanContext Previous = GCurrentSpanContext;
		GCurrentSpanContext = Context;
		return Previous;
	}

	static uint64 GetThreadToken()
	{
		if (GThreadToken == 0)
		{
			// Open, since a thread's first activation may be made in a transaction, where an atomic add is a hazard.
			UE_AUTORTFM_OPEN
			{
				GThreadToken = GLastThreadToken.fetch_add(1, std::memory_order_relaxed) + 1;
			};
		}
		return GThreadToken;
	}

	FSpanContext BeginActivation(const FSpanContext& Context, FActivationRecord& Record)
	{
		Record.ThreadToken = GetThreadToken();
#if DO_ENSURE
		Record.Depth = ++GActivationDepth;
#endif
		return ExchangeCurrentSpanContext(Context);
	}

	void EndActivation(const FSpanContext& Previous, const FSpanContext& Activated, const FActivationRecord& Record)
	{
		if (Record.ThreadToken != GetThreadToken())
		{
			// Restoring here would overwrite this thread's context, and nothing could restore the other thread's.
			ensureMsgf(false, TEXT("An activation of span %s in trace %s ended on another thread than the one that made it; neither thread's current span was changed."),
				*LexToString(Activated.GetSpanId()), *LexToString(Activated.GetTraceId()));
			return;
		}
#if DO_ENSURE
		// Catches a thread's first out-of-order end; a later one can match the depth of another live activation.
		ensureMsgf(Record.Depth == GActivationDepth, TEXT("An activation of span %s in trace %s ended out of order; spans started after it get the wrong parent."),
			*LexToString(Activated.GetSpanId()), *LexToString(Activated.GetTraceId()));
		--GActivationDepth;
#endif
		ExchangeCurrentSpanContext(Previous);
	}

#if UE_ONLINE_TRACING_TEST_SEAMS
	void ResetActivationDepthForTest()
	{
#if DO_ENSURE
		GActivationDepth = 0;
#endif
	}
#endif
}

FSpanContext GetCurrentSpanContext()
{
	return Private::GCurrentSpanContext;
}

bool IsTracingSuppressedOnThisThread()
{
	return Private::GSuppressionDepth != 0;
}

} // UE::Online::Trace
