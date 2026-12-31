// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"

namespace UE::Online::Trace
{

inline namespace UE_ONLINE_TRACE_ENABLED_NAMESPACE
{

/**
 * Makes a span or context current on this thread until it leaves scope, then restores what was current before; it
 * neither keeps the span alive nor ends it. Create and destroy activations on one thread, in strict nesting: one
 * destroyed on another thread restores nothing, and fails an ensure, as one ended out of order does.
 */
class FSpanActivation
{
public:
	[[nodiscard]] explicit FSpanActivation(const FSpanContext& Context)
#if UE_ONLINE_TRACING_ENABLED
		: ActivatedContext(Context)
		, PreviousContext(Private::BeginActivation(Context, Record))
#endif
	{
	}

	[[nodiscard]] explicit FSpanActivation(const FSpanHandle& Span)
		: FSpanActivation(Span.GetContext())
	{
	}

	[[nodiscard]] explicit FSpanActivation(const FOwnedSpan& Span)
		: FSpanActivation(Span.GetContext())
	{
	}

	[[nodiscard]] explicit FSpanActivation(const FScopedSpan& Span)
		: FSpanActivation(Span.GetContext())
	{
	}

	/** A temporary span ends at once, so activating one is refused. */
	FSpanActivation(const FOwnedSpan&&) = delete;
	FSpanActivation(const FScopedSpan&&) = delete;

	FSpanActivation(const FSpanActivation&) = delete;
	FSpanActivation& operator=(const FSpanActivation&) = delete;

	~FSpanActivation()
	{
#if UE_ONLINE_TRACING_ENABLED
		Private::EndActivation(PreviousContext, ActivatedContext, Record);
#endif
	}

private:
#if UE_ONLINE_TRACING_ENABLED
	/**
	 * Where this activation was made, checked when it ends; declared first, as PreviousContext's initializer fills it.
	 */
	Private::FActivationRecord Record;
	/** What this activation made current, named in the report when it ends out of order or on another thread. */
	FSpanContext ActivatedContext;
#endif
	FSpanContext PreviousContext;
};

} // UE_ONLINE_TRACE_ENABLED_NAMESPACE

} // UE::Online::Trace
