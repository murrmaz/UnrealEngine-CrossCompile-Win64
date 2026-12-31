// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Online/Trace/TracingReplay.h"

namespace UE::Online::Trace
{

class FTracingResource;
struct FTracingSchema;

/**
 * Once per process, game thread only, checked in every build (off it: false, one Warning); false with one Log line when
 * no provider is installed. Merges the project's values over the fallback, cut to their keys' caps. True even when it
 * leaves keys out, each with a Warning: undeclared, Sensitive or Unclassified keys, OnlineTracing's own keys (only
 * service.name may be replaced), and keys prefixed "host." or "device." off a dedicated server. A second call warns
 * and is false.
 */
ONLINETRACING_API bool SetTracingResource(const FTracingResource& Resource);

/**
 * Once per process, under SetTracingResource's rules; until then every key but OnlineTracing's own Resource keys drops
 * on every sink. A second call warns.
 */
ONLINETRACING_API bool RegisterTracingSchema(const FTracingSchema& Schema);

/**
 * Writes failure replay into the log, then flushes it. Any thread but a draining one (a sink, the drain or a stats
 * listener). Never from an output device or a log flush. During a crash, call only on the crashing thread: on any
 * other the log's flush is a no-op, so nothing reaches the file, and a thread the log's primary thread waits on may
 * deadlock.
 */
ONLINETRACING_API FTracingReplayResult FlushTracingFailureReplay(const FTracingReplayFilter& Filter, int32 MaxBytes);

#if WITH_EDITOR
/**
 * Once per instance, game thread only, as SetTracingResource; for sinks to show beside the instance's spans: at most 16
 * instances and 16 bytes each.
 */
ONLINETRACING_API bool SetPlayInEditorNetMode(int32 InstanceId, FAnsiStringView NetMode);
#endif

} // UE::Online::Trace
