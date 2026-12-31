// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Logging/LogMacros.h"
#include "Logging/StructuredLog.h"

ONLINETRACINGINTERFACE_API DECLARE_LOG_CATEGORY_EXTERN(LogOnlineTracing, Log, All);

// Every line is [context][event] and then its fields, so a query keys on the two fields log_context and log_event.
// Each component defines its context macro beside the code that logs, #undef'd at the end of a .cpp, so a misspelled
// context does not compile. An event is a stable snake_case name for what happened, such as pre_fork_drain_skipped; a
// query breaks when it is renamed.
#define UE_ONLINE_TRACE_LOGFMT_IMPL(Level, ContextLabel, EventName, Fmt, ...) \
	UE_LOGFMT(LogOnlineTracing, Level, "[{log_context}][{log_event}] " Fmt, ContextLabel, EventName, ##__VA_ARGS__)

/** When Condition holds. Condition is evaluated only once Level is active, just before the line is written. */
#define UE_ONLINE_TRACE_CLOGFMT_IMPL(Condition, Level, ContextLabel, EventName, Fmt, ...) \
	UE_CLOGFMT(Condition, LogOnlineTracing, Level, "[{log_context}][{log_event}] " Fmt, ContextLabel, EventName, ##__VA_ARGS__)

/** For a line with no fields. */
#define UE_ONLINE_TRACE_LOGFMT_EVENT_IMPL(Level, ContextLabel, EventName) \
	UE_LOGFMT(LogOnlineTracing, Level, "[{log_context}][{log_event}]", ContextLabel, EventName)
