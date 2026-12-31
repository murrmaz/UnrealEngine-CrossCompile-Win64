// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"

namespace UE::Online::Trace
{

/** Where a sink's data goes: the local log that feeds the project's upload, and OTLP export. */
enum class ETracingSink : uint8
{
	Log,
	Otlp,

	Count
};

inline constexpr int32 NumTracingSinks = static_cast<int32>(ETracingSink::Count);

/** What a sink does with a key's values. Nothing is hashed on the device. */
enum class ETracingDisposition : uint8
{
	Keep,
	Drop,
};

/** One key's disposition on one sink, as a schema overrides it. */
struct FTracingKeyDisposition
{
	/** Compared exactly. */
	FString Key;
	ETracingSink Sink = ETracingSink::Log;
	ETracingDisposition Disposition = ETracingDisposition::Drop;
};

/**
 * What a project's integration registers once: the schema URL and per-key, per-sink overrides of the shape's default
 * disposition. An override never raises the class's ceiling; a repeat or invalid one is left out with a Warning, and
 * an unknown disposition is stored as Drop.
 */
struct FTracingSchema
{
	/** Shown by OnlineTracing.Status and logged at registration; not yet written to span or Resource records. */
	FString SchemaUrl;
	TArray<FTracingKeyDisposition> Overrides;
};

} // UE::Online::Trace
