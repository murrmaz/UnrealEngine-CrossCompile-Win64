// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingPackedSpan.h"

namespace UE::Online::Trace
{

class FTraceNameRegistry;
class FTracingResource;

/** What writing one record left out. */
struct FTracingRecordOutcome
{
	/**
	 * bCut: attributes or events were dropped from its end; bShort: only a span's ids and a cut marker fit, or none of
	 * a Resource did.
	 */
	bool bCut = false;
	bool bShort = false;
};

/** Sized from Boot's per-span caps, rounded up to a power of two between 8 KiB and 64 KiB. */
int32 GetTracingRecordBufferBytes(const FTracingBootConfig& Boot);

/**
 * Writes the packed span's OTLP/JSON scope and span fields as one line, without a schemaUrl, followed by the log's own
 * fields (unfinished, elapsedNanos, playInEditorId, netMode, cut); without values unless bWithValues. One that does not
 * fit drops attributes, then events, or is written short. Returns the bytes written, at most Capacity; after a cut the
 * bytes past them up to Capacity are zero. Allocates nothing.
 */
int32 WriteTracingSpanRecord(const FPackedSpanLayout& Layout, const uint8* Entry, const FTraceNameRegistry& Registry, bool bWithValues, ANSICHAR* Buffer, int32 Capacity,
	FTracingRecordOutcome& OutOutcome);

/**
 * As one OTLP/JSON resource record without a schemaUrl, dropping entries from the end when it does not fit; after a cut
 * the bytes past the record up to Capacity are zero. Allocates nothing.
 */
int32 WriteTracingResourceRecord(const FTracingResource& Resource, ANSICHAR* Buffer, int32 Capacity, FTracingRecordOutcome& OutOutcome);

} // UE::Online::Trace
