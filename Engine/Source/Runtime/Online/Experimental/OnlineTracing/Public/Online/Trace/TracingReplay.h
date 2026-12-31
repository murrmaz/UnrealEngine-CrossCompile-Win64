// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "CoreTypes.h"
#include "Online/Trace/TraceIds.h"

namespace UE::Online::Trace
{

/** Which traces failure replay writes. */
struct FTracingReplayFilter
{
	enum class ETraces : uint8
	{
		/** Failed traces, and watched traces whose local root has not ended. */
		FailedAndWatched,
		/** Every trace the ring holds, and every open watched span. */
		All,
	};

	ETraces Traces = ETraces::FailedAndWatched;

	/** When it holds any, only these traces. */
	TArray<FTraceId> TraceIds;
};

/** What one failure replay wrote. A refused call leaves every count 0. */
struct FTracingReplayResult
{
	/** The spans written, open ones included, and the open ones alone. */
	int32 NumSpans = 0;
	int32 NumOpenSpans = 0;
	/** Counted against MaxBytes: every line written, with an allowance for the log's prefix and line end. */
	int64 NumBytes = 0;
	/**
	 * The spans left out: whole traces that did not fit MaxBytes or held an open span past the copies MaxBytes allows,
	 * and record lines the log category dropped once below Log.
	 */
	int32 NumLeftOut = 0;
	/** The records cut to fit: spans, and the Resource, which a small MaxBytes may cut to nothing. */
	int32 NumCut = 0;
	/** Whether a schema was registered: before one, no value is written. */
	bool bSchemaReady = false;
	/** Whether another replay was running, or shutdown has begun, so this one wrote nothing. */
	bool bRefusedBusy = false;
	/** Wrote the ring alone, not the pool's spans: after shutdown, or when the drain lock was not free in time. */
	bool bDrainSkipped = false;
	/** Whether MaxBytes could not hold the opening and closing lines, so it copied and wrote nothing. */
	bool bMaxBytesTooSmall = false;
};

} // UE::Online::Trace
