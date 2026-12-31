// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "HAL/PreprocessorHelpers.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/Span.h"
#include "Online/Trace/SpanActivation.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/TraceTypes.h"

// The macros that start spans and write to them. Span arguments may be an FSpanHandle, an FOwnedSpan or an
// FScopedSpan, and are evaluated once. The macro copies the handle, so a temporary FSpanHandle is safe; a temporary
// FOwnedSpan or FScopedSpan does not compile, since it would end at once. A start's scope, name and options are
// evaluated on every call; values, event arguments and error codes only while the span is recording. With
// UE_ONLINE_TRACING_ENABLED at 0 the macros evaluate nothing, but their arguments are still type-checked and count as
// used.

// Asserts, with a message naming the rule broken, that an event's attributes are Key, Value pairs of matching types.
// It evaluates nothing.
#define UE_ONLINE_TRACE_PRIVATE_CHECK_EVENT_ATTRIBUTES(...) \
	static_assert(decltype(::UE::Online::Trace::Private::CheckEventAttributeArguments(__VA_ARGS__))::bChecked)

#if UE_ONLINE_TRACING_ENABLED

/**
 * An anonymous scoped span: the thread's current span until the enclosing scope ends. Name is a string literal or an
 * FSpanName. When Scope is disabled it starts nothing and makes nothing current.
 */
#define UE_ONLINE_TRACE_SPAN(Scope, Name) \
	const ::UE::Online::Trace::FScopedSpan UE_JOIN(OnlineTraceScopedSpan, __LINE__)(::UE::Online::Trace::Private::FAnonymousSpanTag(), Scope, Name)

/**
 * A scoped span named Var, for writing to: the thread's current span until the enclosing scope ends. When Scope is
 * disabled it starts nothing, makes nothing current and carries the current context.
 */
#define UE_ONLINE_TRACE_SCOPED_SPAN(Var, Scope, Name) \
	::UE::Online::Trace::FScopedSpan Var(Scope, Name)

/** Starts a span the caller owns, returning an FOwnedSpan. Takes optional FSpanStartOptions, such as { .Kind = ESpanKind::Client }. */
#define UE_ONLINE_TRACE_START_SPAN(Scope, Name, ...) \
	::UE::Online::Trace::StartSpan(Scope, Name __VA_OPT__(,) __VA_ARGS__)

/**
 * Calls FSpanAccess::Function with a local copy of Span's handle followed by the variadic arguments, only while Span is
 * recording and, when bSampledOnly is 1, sampled. The call stays in the caller's own function, so __FUNCTION__ and
 * __func__ in a value name the caller.
 */
#define UE_ONLINE_TRACE_PRIVATE_WRITE_IF_RECORDING(Span, bSampledOnly, Function, ...) \
	UE_ONLINE_TRACE_PRIVATE_WRITE_WITH_HANDLE(UE_JOIN(OnlineTracePrivateSpan, __LINE__), Span, bSampledOnly, Function, __VA_ARGS__)

// Handle is named once per write, from the line number, so the caller's expressions cannot name it by accident; two
// writes on one line declare their handles in separate scopes.
#define UE_ONLINE_TRACE_PRIVATE_WRITE_WITH_HANDLE(Handle, Span, bSampledOnly, Function, ...) \
	do \
	{ \
		const ::UE::Online::Trace::FSpanHandle Handle = ::UE::Online::Trace::Private::GetSpanHandle(Span); \
		if ((UE_IF(bSampledOnly, Handle.IsSampled(), true)) && Handle.IsRecording()) \
		{ \
			::UE::Online::Trace::Private::FSpanAccess::Function(Handle, __VA_ARGS__); \
		} \
	} \
	while (false)

/** Sets an attribute to a value of the key's declared type. */
#define UE_ONLINE_TRACE_SET_ATTR(Span, Key, ...) \
	UE_ONLINE_TRACE_PRIVATE_WRITE_IF_RECORDING(Span, 0, SetAttribute, Key, __VA_ARGS__)

/** Sets an attribute only on spans that are exported, for values that are costly to compute. */
#define UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Span, Key, ...) \
	UE_ONLINE_TRACE_PRIVATE_WRITE_IF_RECORDING(Span, 1, SetAttribute, Key, __VA_ARGS__)

/**
 * Adds a timestamped event named by a string literal or an FSpanName, with optional attributes as plain arguments:
 * Key1, Value1, Key2, Value2, and so on, read in that order. A key without a value, or a value of another type, does
 * not compile.
 */
#define UE_ONLINE_TRACE_ADD_EVENT(Span, Name, ...) \
	do \
	{ \
		UE_ONLINE_TRACE_PRIVATE_CHECK_EVENT_ATTRIBUTES(__VA_ARGS__); \
		UE_ONLINE_TRACE_PRIVATE_WRITE_IF_RECORDING(Span, 0, AddEvent, Name __VA_OPT__(, ::UE::Online::Trace::Private::TEventArguments{ __VA_ARGS__ })); \
	} \
	while (false)

/** Marks the span Ok, which is final. */
#define UE_ONLINE_TRACE_SET_OK(Span) \
	UE_ONLINE_TRACE_PRIVATE_WRITE_IF_RECORDING(Span, 0, SetStatus, ::UE::Online::Trace::ESpanStatus::Ok, FAnsiStringView())

/**
 * Marks the span failed, unless it is already Ok, with Code: a string literal such as "http.no_response" or an
 * FTraceErrorCode.
 */
#define UE_ONLINE_TRACE_SET_ERROR(Span, Code) \
	UE_ONLINE_TRACE_PRIVATE_WRITE_IF_RECORDING(Span, 0, SetStatus, ::UE::Online::Trace::ESpanStatus::Error, ::UE::Online::Trace::FTraceErrorCode(Code).GetLiteral())

/** True while the span is recording, to guard costly preparation of several values. */
#define UE_ONLINE_TRACE_IS_RECORDING(Span) \
	(::UE::Online::Trace::Private::GetSpanHandle(Span).IsRecording())

/** Makes a span or context current on this thread until the enclosing scope ends. */
#define UE_ONLINE_TRACE_ACTIVATE(SpanOrContext) \
	const ::UE::Online::Trace::FSpanActivation UE_JOIN(OnlineTraceActivation, __LINE__){ SpanOrContext }

#else

// Each macro names its arguments where they are never evaluated, in a branch discarded at compile time or behind a
// constant false: they are type-checked and count as used, but none is evaluated. SCOPED_SPAN still declares its
// inert span, and START_SPAN its empty one.
#define UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(...) \
	do \
	{ \
		if constexpr (false) \
		{ \
			__VA_ARGS__; \
		} \
	} \
	while (false)

#define UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT_WRITE(Span, ...) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(::UE::Online::Trace::Private::FSpanAccess::__VA_ARGS__)

#define UE_ONLINE_TRACE_SPAN(Scope, Name) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(static_cast<void>(static_cast<const ::UE::Online::Trace::FTraceScope&>(Scope)), static_cast<void>(::UE::Online::Trace::FSpanName(Name)))
#define UE_ONLINE_TRACE_SCOPED_SPAN(Var, Scope, Name) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(static_cast<void>(::UE::Online::Trace::FScopedSpan(Scope, Name))); \
	::UE::Online::Trace::FScopedSpan Var
#define UE_ONLINE_TRACE_START_SPAN(Scope, Name, ...) \
	(false ? ::UE::Online::Trace::StartSpan(Scope, Name __VA_OPT__(,) __VA_ARGS__) : ::UE::Online::Trace::FOwnedSpan())
#define UE_ONLINE_TRACE_SET_ATTR(Span, Key, ...) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT_WRITE(Span, SetAttribute(::UE::Online::Trace::Private::GetSpanHandle(Span), Key, __VA_ARGS__))
#define UE_ONLINE_TRACE_SET_ATTR_SAMPLED(Span, Key, ...) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT_WRITE(Span, SetAttribute(::UE::Online::Trace::Private::GetSpanHandle(Span), Key, __VA_ARGS__))
#define UE_ONLINE_TRACE_ADD_EVENT(Span, Name, ...) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(UE_ONLINE_TRACE_PRIVATE_CHECK_EVENT_ATTRIBUTES(__VA_ARGS__); \
		::UE::Online::Trace::Private::FSpanAccess::AddEvent(::UE::Online::Trace::Private::GetSpanHandle(Span), Name __VA_OPT__(, ::UE::Online::Trace::Private::TEventArguments{ __VA_ARGS__ })))
#define UE_ONLINE_TRACE_SET_OK(Span) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(static_cast<void>(::UE::Online::Trace::Private::GetSpanHandle(Span)))
#define UE_ONLINE_TRACE_SET_ERROR(Span, Code) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT_WRITE(Span, SetStatus(::UE::Online::Trace::Private::GetSpanHandle(Span), ::UE::Online::Trace::ESpanStatus::Error, ::UE::Online::Trace::FTraceErrorCode(Code).GetLiteral()))
#define UE_ONLINE_TRACE_IS_RECORDING(Span) \
	(false && ::UE::Online::Trace::Private::GetSpanHandle(Span).IsRecording())
#define UE_ONLINE_TRACE_ACTIVATE(SpanOrContext) \
	UE_ONLINE_TRACE_PRIVATE_COMPILED_OUT(const ::UE::Online::Trace::FSpanActivation UE_JOIN(OnlineTraceActivation, __LINE__){ SpanOrContext })

#endif
