// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Online/Trace/OnlineTracingLog.h"

// The integration calls: calls that change nothing, and the schema.
#define UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Integration", EventName, Fmt, ##__VA_ARGS__)
