// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TraceTypes.h"

namespace UE::Online::Trace
{

/** The span a new span is started under. */
class FSpanParent
{
public:
	/**
	 * The thread's current span, or a new trace when nothing is current. The default. It is read when the span
	 * starts, on the thread that starts it, so code that starts a span later or elsewhere passes the context it
	 * captured with GetCurrentSpanContext() instead.
	 */
	static FSpanParent Current()
	{
		return FSpanParent();
	}

	/** A new trace, whatever is current. */
	static FSpanParent Root()
	{
		return FSpanParent(FSpanContext());
	}

	/** An explicit parent, local or remote. An invalid context starts a new trace. */
	FSpanParent(const FSpanContext& InContext)
		: Context(InContext)
		, bUseCurrent(false)
	{
	}

	FSpanParent(const FSpanHandle& Span)
		: FSpanParent(Span.GetContext())
	{
	}

	FSpanParent(const FOwnedSpan& Span)
		: FSpanParent(Span.GetContext())
	{
	}

	/** A temporary owning span ends with the statement that made it, so its child would outlive it; it cannot be a parent. */
	FSpanParent(const FOwnedSpan&&) = delete;

	/** The parent's context, reading the current one for Current(). */
	FSpanContext Resolve() const
	{
		return bUseCurrent ? GetCurrentSpanContext() : Context;
	}

private:
	FSpanParent() = default;

	FSpanContext Context;
	bool bUseCurrent = true;
};

/**
 * How to start a span, built on every call, even when the scope is disabled. Parent defaults to Current(), read when
 * the span starts on the thread that starts it: options copied into a callback that runs on another thread see that
 * thread's current span, so async code passes the GetCurrentSpanContext() it captured where the work began.
 */
struct FSpanStartOptions
{
	ESpanKind Kind = ESpanKind::Internal;
	FSpanParent Parent = FSpanParent::Current();
};

namespace Private
{
	/** Starts a span in an enabled scope through the installed provider, or passes Parent through without one. */
	[[nodiscard]] ONLINETRACINGINTERFACE_API FSpanHandle StartSpanInProvider(const FTraceScope& Scope, FSpanName Name, ESpanKind Kind, const FSpanContext& Parent);

	/** Selects the constructor UE_ONLINE_TRACE_SPAN uses. */
	struct FAnonymousSpanTag
	{
	};
}

inline namespace UE_ONLINE_TRACE_ENABLED_NAMESPACE
{

/**
 * Starts a span that the caller owns, for work that outlives the calling scope. With a disabled scope or no provider
 * it records nothing and is cheap: the span carries the parent's context, or nothing. With tracing compiled out it
 * returns an empty span, even under a valid parent.
 */
[[nodiscard]] inline FOwnedSpan StartSpan(const FTraceScope& Scope, const FSpanName Name, const FSpanStartOptions& Options = {})
{
#if UE_ONLINE_TRACING_ENABLED
	const FSpanContext Parent = Options.Parent.Resolve();
	if (!Scope.IsEnabled())
	{
		// Passed through unchanged, even from an untrusted peer, whose sampled flag was dropped when it was read, so
		// injecting it forwards "not sampled".
		return Private::FSpanAccess::MakeOwnedSpan(Private::FSpanAccess::MakeUnrecordedHandle(Parent));
	}
	return Private::FSpanAccess::MakeOwnedSpan(Private::StartSpanInProvider(Scope, Name, Options.Kind, Parent));
#else
	return FOwnedSpan();
#endif
}

/**
 * A span for synchronous work: a child of the current span, and itself current on this thread until it leaves scope.
 * Create and destroy it on one thread, in strict nesting with activations, as FSpanActivation says. When its scope is
 * disabled it starts nothing and makes nothing current, and its context is the current one.
 */
class FScopedSpan
{
public:
	[[nodiscard]] FScopedSpan(const FTraceScope& Scope, const FSpanName Name, const ESpanKind Kind = ESpanKind::Internal)
	{
#if UE_ONLINE_TRACING_ENABLED
		if (Scope.IsEnabled())
		{
			Activate(Private::StartSpanInProvider(Scope, Name, Kind, GetCurrentSpanContext()));
		}
		else
		{
			Handle = Private::FSpanAccess::MakeUnrecordedHandle(GetCurrentSpanContext());
		}
#endif
	}

	/** For UE_ONLINE_TRACE_SPAN, whose span nobody reads: a disabled scope does not even read the current context. */
	[[nodiscard]] FScopedSpan(Private::FAnonymousSpanTag, const FTraceScope& Scope, const FSpanName Name)
	{
#if UE_ONLINE_TRACING_ENABLED
		if (Scope.IsEnabled())
		{
			Activate(Private::StartSpanInProvider(Scope, Name, ESpanKind::Internal, GetCurrentSpanContext()));
		}
#endif
	}

#if !UE_ONLINE_TRACING_ENABLED
	/** An inert span, for UE_ONLINE_TRACE_SCOPED_SPAN in a build with tracing compiled out. */
	FScopedSpan() = default;
#endif

	FScopedSpan(const FScopedSpan&) = delete;
	FScopedSpan& operator=(const FScopedSpan&) = delete;

	~FScopedSpan()
	{
#if UE_ONLINE_TRACING_ENABLED
		if (bActivated)
		{
			Private::EndActivation(PreviousContext, Handle.GetContext(), ActivationRecord);
		}
		Handle.End();
#endif
	}

	const FSpanHandle& GetHandle() const&
	{
		return Handle;
	}

	/** A temporary span ends with the statement that made it, so its handle is refused. */
	void GetHandle() const&& = delete;

	/** The span's own context, or the context that was current when its scope is disabled. */
	const FSpanContext& GetContext() const&
	{
		return Handle.GetContext();
	}

	/** A reference into a temporary span would dangle once the statement ends, so it is refused. */
	void GetContext() const&& = delete;

	bool IsRecording() const
	{
		return Handle.IsRecording();
	}

private:
#if UE_ONLINE_TRACING_ENABLED
	void Activate(const FSpanHandle& Started)
	{
		Handle = Started;
		PreviousContext = Private::BeginActivation(Handle.GetContext(), ActivationRecord);
		bActivated = true;
	}
#endif

	FSpanHandle Handle;
	/** What was current before this span, restored when it leaves scope. */
	FSpanContext PreviousContext;
	bool bActivated = false;
#if UE_ONLINE_TRACING_ENABLED
	/** Where this span was made current, checked when it leaves scope. */
	Private::FActivationRecord ActivationRecord;
#endif
};

} // UE_ONLINE_TRACE_ENABLED_NAMESPACE

namespace Private
{
	inline const FSpanHandle& GetSpanHandle(const FScopedSpan& Span)
	{
		return Span.GetHandle();
	}

	void GetSpanHandle(const FScopedSpan&& Span) = delete;
}

} // UE::Online::Trace
