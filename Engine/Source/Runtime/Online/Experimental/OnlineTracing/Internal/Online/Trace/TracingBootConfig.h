// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Math/NumericLimits.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Templates/Function.h"

namespace UE::Online::Trace
{

/** The values a cap may take, both included. */
struct FTracingCapRange
{
	int32 Min = 0;
	int32 Max = 0;
};

/** The values a rate may take, both included. */
struct FTracingRateRange
{
	float Min = 0.0f;
	float Max = 0.0f;
};

/**
 * The settings fixed at boot, each the console variable OnlineTracing.<Key>, read once in StartupModule before the
 * module makes anything; a later change applies at the next boot. A root has no parent or a remote one.
 */
struct FTracingBootConfig
{
	/** Off by default in Shipping. */
	bool bEnabled = UE_BUILD_SHIPPING == 0;

	bool bInstallInEditor = false;

	bool bInstallInCommandlets = false;

	/** Spans recorded at once; 0 installs no provider. */
	int32 MaxLiveSpans = 2048;

	/** Its events' attributes included. */
	int32 MaxAttributesPerSpan = 8;

	int32 MaxEventsPerSpan = 8;

	/** Out of its span's attributes. */
	int32 MaxAttributesPerEvent = 4;

	/** Bytes of string values one span keeps; a longer value is truncated. */
	int32 MaxValueBytesPerSpan = 128;

	/** Decided from each trace id, so every process at one rate decides a trace alike; untrusted parents' too. */
	float SampleRate = 1.0f;

	/** Failure-watch roots recorded unsampled whose trace the backlog spares, so it is still held if it fails. */
	float ErrorKeepRate = 1.0f;

	int32 MaxKeptRootsPerSecond = 10;

	/** Roots and untrusted parents, with a burst of one second's worth; a start over it is decided as not sampled. */
	int32 MaxSampledRootsPerSecond = 100;

	/** Spans inheriting a trusted peer's sampled bit, with a burst of one second's worth; as above over it. */
	int32 MaxRemoteSampledSpansPerSecond = 1000;

	/** Failure replay's ring, in entries sized from the per-span caps; 0 makes none. Counts in the fixed boot bytes. */
	int32 ReplayBufferBytes = 256 * 1024;

	/** Unprotected entries of one scope the ring holds, so a busy scope cannot push out another's spans. */
	int32 ReplayDepthPerScope = 64;

	/** OnlineTracing.MaxSpanNames, MaxSpanNameBytes, and likewise for the other partitions. */
	FTraceNameRegistryConfig Registry;

	/** At most 65535, so a count of live spans fits 16 bits. */
	static constexpr FTracingCapRange LiveSpansRange = { 0, TNumericLimits<uint16>::Max() };

	/** Memory budgets, since every slot holds them in full; a span counts these in 8 bits, value bytes in 16. */
	static constexpr FTracingCapRange AttributesPerSpanRange = { 0, 64 };
	static constexpr FTracingCapRange EventsPerSpanRange = { 0, 64 };
	static constexpr FTracingCapRange AttributesPerEventRange = { 0, 16 };
	static constexpr FTracingCapRange ValueBytesPerSpanRange = { 0, 4096 };

	/** The rates' range: 0 samples or keeps nothing, 1 everything. */
	static constexpr FTracingRateRange RateRange = { 0.0f, 1.0f };

	/** The per-second limits' ranges; 0 lets nothing through. */
	static constexpr FTracingCapRange KeptRootsPerSecondRange = { 0, 1000 };
	static constexpr FTracingCapRange SampledPerSecondRange = { 0, 100000 };

	/** Memory budgets. */
	static constexpr FTracingCapRange ReplayBufferBytesRange = { 0, 1024 * 1024 };
	static constexpr FTracingCapRange ReplayDepthPerScopeRange = { 1, 4096 };

	/** The range of each registry partition's entry cap: ids are 16 bits wide. */
	static constexpr FTracingCapRange RegistryEntriesRange = { 1, FTraceNameRegistry::MaxPartitionEntries };

	/** A memory budget: the registry allocates every partition in full, and a saved next-boot value can set it. */
	static constexpr FTracingCapRange RegistryBytesRange = { 1, 1024 * 1024 };
};

/** The boot settings as the console variables hold them now, before clamping. */
[[nodiscard]] ONLINETRACING_API FTracingBootConfig ReadTracingBootConfig();

/** Each cap it clamps logs one Warning with the key, the value given and the value used. */
[[nodiscard]] ONLINETRACING_API FTracingBootConfig SanitizeTracingBootConfig(const FTracingBootConfig& Given);

/**
 * Zeroes ReplayBufferBytes, with one Warning, when it buys the ring fewer than its minimum entries; true when it
 * did. Run after SanitizeTracingBootConfig, with the registry caps in effect.
 */
ONLINETRACING_API bool ApplyTracingReplayRingFloor(FTracingBootConfig& Config);

/** The caps Registry was made with, as a boot config's Registry holds them. */
ONLINETRACING_API FTraceNameRegistryConfig ReadTracingRegistryCaps(const FTraceNameRegistry& Registry);

/** Whether Key names a boot setting's console variable, ignoring case as console variable names do. */
[[nodiscard]] ONLINETRACING_API bool IsTracingBootKey(FStringView Key);

/**
 * Applies the boot settings [ConsoleVariables] in IniFilename sets, at the engine's priority for that section, so a
 * value set at a higher priority keeps it. Call before ReadTracingBootConfig.
 */
ONLINETRACING_API void ApplyTracingBootSettingsFromIni(const FString& IniFilename);

/** Only the first call counts. A boot variable then changed from Read logs once that it applies at next boot. */
ONLINETRACING_API void NoteTracingBootConfigRead(const FTracingBootConfig& Read);

/** Reports each setting that differs from Read and whose bit in InOutReported is unset, then sets it. */
ONLINETRACING_API void ReportChangedTracingBootSettings(const FTracingBootConfig& Read, const FTracingBootConfig& Now, uint32& InOutReported, TFunctionRef<void(const TCHAR* Key, int32 Value)> Report);

} // UE::Online::Trace
