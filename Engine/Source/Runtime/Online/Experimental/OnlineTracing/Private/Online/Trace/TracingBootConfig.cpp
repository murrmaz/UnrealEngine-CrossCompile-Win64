// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingBootConfig.h"

#include "HAL/IConsoleManager.h"
#include "Logging/StructuredLog.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ConfigUtilities.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TracingReplayRing.h"

#include <atomic>

// The boot settings: clamped, out of range, or changed after StartupModule read them.
#define UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "BootConfig", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	const FTracingBootConfig Defaults;

	/** In the order the settings are declared. */
	namespace Key
	{
		const TCHAR* const Enabled = TEXT("OnlineTracing.Enabled");
		const TCHAR* const InstallInEditor = TEXT("OnlineTracing.InstallInEditor");
		const TCHAR* const InstallInCommandlets = TEXT("OnlineTracing.InstallInCommandlets");
		const TCHAR* const MaxLiveSpans = TEXT("OnlineTracing.MaxLiveSpans");
		const TCHAR* const MaxAttributesPerSpan = TEXT("OnlineTracing.MaxAttributesPerSpan");
		const TCHAR* const MaxEventsPerSpan = TEXT("OnlineTracing.MaxEventsPerSpan");
		const TCHAR* const MaxAttributesPerEvent = TEXT("OnlineTracing.MaxAttributesPerEvent");
		const TCHAR* const MaxValueBytesPerSpan = TEXT("OnlineTracing.MaxValueBytesPerSpan");
		const TCHAR* const MaxSpanNames = TEXT("OnlineTracing.MaxSpanNames");
		const TCHAR* const MaxSpanNameBytes = TEXT("OnlineTracing.MaxSpanNameBytes");
		const TCHAR* const MaxEventNames = TEXT("OnlineTracing.MaxEventNames");
		const TCHAR* const MaxEventNameBytes = TEXT("OnlineTracing.MaxEventNameBytes");
		const TCHAR* const MaxAttributeKeys = TEXT("OnlineTracing.MaxAttributeKeys");
		const TCHAR* const MaxAttributeKeyBytes = TEXT("OnlineTracing.MaxAttributeKeyBytes");
		const TCHAR* const MaxErrorCodes = TEXT("OnlineTracing.MaxErrorCodes");
		const TCHAR* const MaxErrorCodeBytes = TEXT("OnlineTracing.MaxErrorCodeBytes");
		const TCHAR* const MaxScopeNames = TEXT("OnlineTracing.MaxScopeNames");
		const TCHAR* const MaxScopeNameBytes = TEXT("OnlineTracing.MaxScopeNameBytes");
		const TCHAR* const SampleRate = TEXT("OnlineTracing.SampleRate");
		const TCHAR* const ErrorKeepRate = TEXT("OnlineTracing.ErrorKeepRate");
		const TCHAR* const MaxKeptRootsPerSecond = TEXT("OnlineTracing.MaxKeptRootsPerSecond");
		const TCHAR* const MaxSampledRootsPerSecond = TEXT("OnlineTracing.MaxSampledRootsPerSecond");
		const TCHAR* const MaxRemoteSampledSpansPerSecond = TEXT("OnlineTracing.MaxRemoteSampledSpansPerSecond");
		const TCHAR* const ReplayBufferBytes = TEXT("OnlineTracing.ReplayBufferBytes");
		const TCHAR* const ReplayDepthPerScope = TEXT("OnlineTracing.ReplayDepthPerScope");
	}

	/** Written once, before bStartupRead is set. */
	FTracingBootConfig StartupRead;
	std::atomic<bool> bStartupRead = false;
	/** One bit per key whose change has been logged. */
	uint32 ReportedChanges = 0;

	void HandleBootVariableChanged(IConsoleVariable* /*Variable*/);

	// A saved next-boot value set before this module loads is lost in a modular build.
	TAutoConsoleVariable<bool> CVarEnabled(Key::Enabled, Defaults.bEnabled,
		TEXT("Whether the process installs online tracing. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers; a device profile sets it only if it applies before the module loads."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<bool> CVarInstallInEditor(Key::InstallInEditor, Defaults.bInstallInEditor,
		TEXT("Whether the editor installs online tracing. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on the command line."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<bool> CVarInstallInCommandlets(Key::InstallInCommandlets, Defaults.bInstallInCommandlets,
		TEXT("Whether a commandlet installs online tracing. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on the command line."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxLiveSpans(Key::MaxLiveSpans, Defaults.MaxLiveSpans,
		TEXT("The spans online tracing records at once, from 0 to 65535; 0 installs no provider. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers; a device profile sets it only if it applies before the module loads."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxAttributesPerSpan(Key::MaxAttributesPerSpan, Defaults.MaxAttributesPerSpan,
		TEXT("The attributes one recorded span keeps, its events' attributes included, from 0 to 64. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxEventsPerSpan(Key::MaxEventsPerSpan, Defaults.MaxEventsPerSpan,
		TEXT("The events one recorded span keeps, from 0 to 64. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxAttributesPerEvent(Key::MaxAttributesPerEvent, Defaults.MaxAttributesPerEvent,
		TEXT("The attributes one event of a recorded span keeps, out of its span's, from 0 to 16. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxValueBytesPerSpan(Key::MaxValueBytesPerSpan, Defaults.MaxValueBytesPerSpan,
		TEXT("The bytes of string values one recorded span keeps, from 0 to 4096; a longer value is truncated and counted. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxSpanNames(Key::MaxSpanNames, Defaults.Registry.SpanNames.MaxEntries,
		TEXT("Span names the trace name registry holds, from 1 to 65534. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxSpanNameBytes(Key::MaxSpanNameBytes, Defaults.Registry.SpanNames.MaxBytes,
		TEXT("Bytes of span name text the trace name registry holds, from 1 to 1048576. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxEventNames(Key::MaxEventNames, Defaults.Registry.EventNames.MaxEntries,
		TEXT("Event names the trace name registry holds, from 1 to 65534. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxEventNameBytes(Key::MaxEventNameBytes, Defaults.Registry.EventNames.MaxBytes,
		TEXT("Bytes of event name text the trace name registry holds, from 1 to 1048576. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxAttributeKeys(Key::MaxAttributeKeys, Defaults.Registry.AttributeKeys.MaxEntries,
		TEXT("Attribute keys the trace name registry holds, from 1 to 65534. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxAttributeKeyBytes(Key::MaxAttributeKeyBytes, Defaults.Registry.AttributeKeys.MaxBytes,
		TEXT("Bytes of attribute key text the trace name registry holds, from 1 to 1048576. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxErrorCodes(Key::MaxErrorCodes, Defaults.Registry.ErrorCodes.MaxEntries,
		TEXT("Error codes the trace name registry holds, from 1 to 65534. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxErrorCodeBytes(Key::MaxErrorCodeBytes, Defaults.Registry.ErrorCodes.MaxBytes,
		TEXT("Bytes of error code text the trace name registry holds, from 1 to 1048576. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxScopeNames(Key::MaxScopeNames, Defaults.Registry.ScopeNames.MaxEntries,
		TEXT("Scope names the trace name registry holds, from 1 to 65534. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxScopeNameBytes(Key::MaxScopeNameBytes, Defaults.Registry.ScopeNames.MaxBytes,
		TEXT("Bytes of scope name text the trace name registry holds, from 1 to 1048576. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<float> CVarSampleRate(Key::SampleRate, Defaults.SampleRate,
		TEXT("The share of new traces online tracing samples, from 0 to 1, decided from each trace id; it also decides a trace continued from an untrusted peer. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<float> CVarErrorKeepRate(Key::ErrorKeepRate, Defaults.ErrorKeepRate,
		TEXT("The share of roots recorded unsampled whose trace the backlog spares, so online tracing still holds it if it fails, from 0 to 1; a root is a span that starts this process's part of a trace, with no parent or a remote one. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxKeptRootsPerSecond(Key::MaxKeptRootsPerSecond, Defaults.MaxKeptRootsPerSecond,
		TEXT("The most roots per second whose trace online tracing keeps if it fails, from 0 to 1000; a root is a span that starts this process's part of a trace, with no parent or a remote one. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxSampledRootsPerSecond(Key::MaxSampledRootsPerSecond, Defaults.MaxSampledRootsPerSecond,
		TEXT("The most sampled decisions per second online tracing makes at roots and untrusted parents, from 0 to 100000, with a burst of one second's worth. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarMaxRemoteSampledSpansPerSecond(Key::MaxRemoteSampledSpansPerSecond, Defaults.MaxRemoteSampledSpansPerSecond,
		TEXT("The most spans per second that inherit a sampled bit from a trusted remote peer, from 0 to 100000, with a burst of one second's worth. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarReplayBufferBytes(Key::ReplayBufferBytes, Defaults.ReplayBufferBytes,
		TEXT("The bytes of failure replay's ring of recent drained spans, from 0 to 1048576; 0, or too few bytes for 4 entries, makes no ring. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);
	TAutoConsoleVariable<int32> CVarReplayDepthPerScope(Key::ReplayDepthPerScope, Defaults.ReplayDepthPerScope,
		TEXT("The most entries of one scope failure replay's ring holds unprotected, from 1 to 4096. Read once in StartupModule: set it in [ConsoleVariables] of the Engine ini, or with -ini: on servers and non-shipping clients; a hotfixed value applies at the next boot of a monolithic client, never on dedicated servers."),
		FConsoleVariableDelegate::CreateStatic(&HandleBootVariableChanged), ECVF_SaveForNextBoot);

	/** So a change reports as an integer: clamped first, as the boot read clamps it, with NaN as the range's lowest. */
	int32 ToPartsPerMillion(const float Rate)
	{
		const FTracingRateRange Range = FTracingBootConfig::RateRange;
		const float Used = FMath::IsNaN(Rate) ? Range.Min : FMath::Clamp(Rate, Range.Min, Range.Max);
		return FMath::RoundToInt32(static_cast<double>(Used) * 1000000.0);
	}

	/** As floats, so a change of less than one part per million counts. */
	bool RatesDiffer(const float A, const float B)
	{
		return FMath::IsNaN(A) || FMath::IsNaN(B) ? FMath::IsNaN(A) != FMath::IsNaN(B) : A != B;
	}

	/** Bools as 0 or 1, rates in parts per million; a rate also has Differs, which compares it as a float. */
	struct FBootSetting
	{
		const TCHAR* Key;
		int32 (*Get)(const FTracingBootConfig&);
		bool (*Differs)(const FTracingBootConfig&, const FTracingBootConfig&) = nullptr;
	};

	const FBootSetting BootSettings[] =
	{
		{ Key::Enabled, [](const FTracingBootConfig& C) -> int32 { return C.bEnabled ? 1 : 0; } },
		{ Key::InstallInEditor, [](const FTracingBootConfig& C) -> int32 { return C.bInstallInEditor ? 1 : 0; } },
		{ Key::InstallInCommandlets, [](const FTracingBootConfig& C) -> int32 { return C.bInstallInCommandlets ? 1 : 0; } },
		{ Key::MaxLiveSpans, [](const FTracingBootConfig& C) { return C.MaxLiveSpans; } },
		{ Key::MaxAttributesPerSpan, [](const FTracingBootConfig& C) { return C.MaxAttributesPerSpan; } },
		{ Key::MaxEventsPerSpan, [](const FTracingBootConfig& C) { return C.MaxEventsPerSpan; } },
		{ Key::MaxAttributesPerEvent, [](const FTracingBootConfig& C) { return C.MaxAttributesPerEvent; } },
		{ Key::MaxValueBytesPerSpan, [](const FTracingBootConfig& C) { return C.MaxValueBytesPerSpan; } },
		{ Key::MaxSpanNames, [](const FTracingBootConfig& C) { return C.Registry.SpanNames.MaxEntries; } },
		{ Key::MaxSpanNameBytes, [](const FTracingBootConfig& C) { return C.Registry.SpanNames.MaxBytes; } },
		{ Key::MaxEventNames, [](const FTracingBootConfig& C) { return C.Registry.EventNames.MaxEntries; } },
		{ Key::MaxEventNameBytes, [](const FTracingBootConfig& C) { return C.Registry.EventNames.MaxBytes; } },
		{ Key::MaxAttributeKeys, [](const FTracingBootConfig& C) { return C.Registry.AttributeKeys.MaxEntries; } },
		{ Key::MaxAttributeKeyBytes, [](const FTracingBootConfig& C) { return C.Registry.AttributeKeys.MaxBytes; } },
		{ Key::MaxErrorCodes, [](const FTracingBootConfig& C) { return C.Registry.ErrorCodes.MaxEntries; } },
		{ Key::MaxErrorCodeBytes, [](const FTracingBootConfig& C) { return C.Registry.ErrorCodes.MaxBytes; } },
		{ Key::MaxScopeNames, [](const FTracingBootConfig& C) { return C.Registry.ScopeNames.MaxEntries; } },
		{ Key::MaxScopeNameBytes, [](const FTracingBootConfig& C) { return C.Registry.ScopeNames.MaxBytes; } },
		{ Key::SampleRate, [](const FTracingBootConfig& C) { return ToPartsPerMillion(C.SampleRate); },
			[](const FTracingBootConfig& A, const FTracingBootConfig& B) { return RatesDiffer(A.SampleRate, B.SampleRate); } },
		{ Key::ErrorKeepRate, [](const FTracingBootConfig& C) { return ToPartsPerMillion(C.ErrorKeepRate); },
			[](const FTracingBootConfig& A, const FTracingBootConfig& B) { return RatesDiffer(A.ErrorKeepRate, B.ErrorKeepRate); } },
		{ Key::MaxKeptRootsPerSecond, [](const FTracingBootConfig& C) { return C.MaxKeptRootsPerSecond; } },
		{ Key::MaxSampledRootsPerSecond, [](const FTracingBootConfig& C) { return C.MaxSampledRootsPerSecond; } },
		{ Key::MaxRemoteSampledSpansPerSecond, [](const FTracingBootConfig& C) { return C.MaxRemoteSampledSpansPerSecond; } },
		{ Key::ReplayBufferBytes, [](const FTracingBootConfig& C) { return C.ReplayBufferBytes; } },
		{ Key::ReplayDepthPerScope, [](const FTracingBootConfig& C) { return C.ReplayDepthPerScope; } },
	};

	static_assert(UE_ARRAY_COUNT(BootSettings) <= 32, "ReportChangedTracingBootSettings keeps one bit per key.");

	/** Once per key. */
	void HandleBootVariableChanged(IConsoleVariable* /*Variable*/)
	{
		if (!bStartupRead.load(std::memory_order_acquire))
		{
			return;
		}
		// Console variables are set on the game thread, so ReportedChanges needs no lock.
		ReportChangedTracingBootSettings(StartupRead, ReadTracingBootConfig(), ReportedChanges, [](const TCHAR* const ChangedKey, const int32 Value)
		{
			UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT(Log, "setting_changed_after_read", "Key=[{key}], Value=[{value}], AppliesAt=[NextBoot]",
				ChangedKey, Value);
		});
	}

	/** Whether a cap clamped to 0 disables tracing. */
	enum class EZeroCap : uint8
	{
		Allowed,
		DisablesTracing,
	};

	/** One Warning when it changes Value. */
	void ClampCap(const TCHAR* const CapKey, int32& Value, const FTracingCapRange Range, const EZeroCap ZeroCap = EZeroCap::Allowed)
	{
		const int32 Used = FMath::Clamp(Value, Range.Min, Range.Max);
		if (Used == Value)
		{
			return;
		}
		UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT(Warning, "setting_out_of_range", "Key=[{key}], Given=[{given}], Used=[{used}], Min=[{min}], Max=[{max}], DisablesTracing=[{disables_tracing}]",
			CapKey, Value, Used, Range.Min, Range.Max, ZeroCap == EZeroCap::DisablesTracing && Used == 0);
		Value = Used;
	}

	/** One Warning when it changes Rate; NaN becomes the minimum. */
	void ClampRate(const TCHAR* const RateKey, float& Rate, const FTracingRateRange Range)
	{
		const float Used = FMath::IsNaN(Rate) ? Range.Min : FMath::Clamp(Rate, Range.Min, Range.Max);
		if (Used == Rate)
		{
			return;
		}
		UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT(Warning, "setting_out_of_range", "Key=[{key}], Given=[{given}], Used=[{used}], Min=[{min}], Max=[{max}], DisablesTracing=[{disables_tracing}]",
			RateKey, Rate, Used, Range.Min, Range.Max, false);
		Rate = Used;
	}

	void ClampPartition(const TCHAR* const EntriesKey, const TCHAR* const BytesKey, FTraceNamePartitionCaps& Caps)
	{
		ClampCap(EntriesKey, Caps.MaxEntries, FTracingBootConfig::RegistryEntriesRange);
		ClampCap(BytesKey, Caps.MaxBytes, FTracingBootConfig::RegistryBytesRange);
	}
}

FTracingBootConfig ReadTracingBootConfig()
{
	FTracingBootConfig Config;
	Config.bEnabled = CVarEnabled.GetValueOnAnyThread();
	Config.bInstallInEditor = CVarInstallInEditor.GetValueOnAnyThread();
	Config.bInstallInCommandlets = CVarInstallInCommandlets.GetValueOnAnyThread();
	Config.MaxLiveSpans = CVarMaxLiveSpans.GetValueOnAnyThread();
	Config.MaxAttributesPerSpan = CVarMaxAttributesPerSpan.GetValueOnAnyThread();
	Config.MaxEventsPerSpan = CVarMaxEventsPerSpan.GetValueOnAnyThread();
	Config.MaxAttributesPerEvent = CVarMaxAttributesPerEvent.GetValueOnAnyThread();
	Config.MaxValueBytesPerSpan = CVarMaxValueBytesPerSpan.GetValueOnAnyThread();
	Config.Registry.SpanNames = { CVarMaxSpanNames.GetValueOnAnyThread(), CVarMaxSpanNameBytes.GetValueOnAnyThread() };
	Config.Registry.EventNames = { CVarMaxEventNames.GetValueOnAnyThread(), CVarMaxEventNameBytes.GetValueOnAnyThread() };
	Config.Registry.AttributeKeys = { CVarMaxAttributeKeys.GetValueOnAnyThread(), CVarMaxAttributeKeyBytes.GetValueOnAnyThread() };
	Config.Registry.ErrorCodes = { CVarMaxErrorCodes.GetValueOnAnyThread(), CVarMaxErrorCodeBytes.GetValueOnAnyThread() };
	Config.Registry.ScopeNames = { CVarMaxScopeNames.GetValueOnAnyThread(), CVarMaxScopeNameBytes.GetValueOnAnyThread() };
	Config.SampleRate = CVarSampleRate.GetValueOnAnyThread();
	Config.ErrorKeepRate = CVarErrorKeepRate.GetValueOnAnyThread();
	Config.MaxKeptRootsPerSecond = CVarMaxKeptRootsPerSecond.GetValueOnAnyThread();
	Config.MaxSampledRootsPerSecond = CVarMaxSampledRootsPerSecond.GetValueOnAnyThread();
	Config.MaxRemoteSampledSpansPerSecond = CVarMaxRemoteSampledSpansPerSecond.GetValueOnAnyThread();
	Config.ReplayBufferBytes = CVarReplayBufferBytes.GetValueOnAnyThread();
	Config.ReplayDepthPerScope = CVarReplayDepthPerScope.GetValueOnAnyThread();
	return Config;
}

FTracingBootConfig SanitizeTracingBootConfig(const FTracingBootConfig& Given)
{
	FTracingBootConfig Config = Given;
	ClampCap(Key::MaxLiveSpans, Config.MaxLiveSpans, FTracingBootConfig::LiveSpansRange, EZeroCap::DisablesTracing);
	ClampCap(Key::MaxAttributesPerSpan, Config.MaxAttributesPerSpan, FTracingBootConfig::AttributesPerSpanRange);
	ClampCap(Key::MaxEventsPerSpan, Config.MaxEventsPerSpan, FTracingBootConfig::EventsPerSpanRange);
	ClampCap(Key::MaxValueBytesPerSpan, Config.MaxValueBytesPerSpan, FTracingBootConfig::ValueBytesPerSpanRange);
	// An event's attributes are a share of its span's; an event with no attribute storage is valid. One line, giving
	// the value used.
	const int32 EventMax = FMath::Min(FTracingBootConfig::AttributesPerEventRange.Max, Config.MaxAttributesPerSpan);
	if (Config.MaxAttributesPerEvent > EventMax && EventMax == Config.MaxAttributesPerSpan)
	{
		UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT(Warning, "setting_above_span_cap", "Key=[{key}], Given=[{given}], Used=[{used}], CapKey=[{cap_key}]",
			Key::MaxAttributesPerEvent, Config.MaxAttributesPerEvent, EventMax, Key::MaxAttributesPerSpan);
		Config.MaxAttributesPerEvent = EventMax;
	}
	else
	{
		ClampCap(Key::MaxAttributesPerEvent, Config.MaxAttributesPerEvent, FTracingBootConfig::AttributesPerEventRange);
	}
	ClampPartition(Key::MaxSpanNames, Key::MaxSpanNameBytes, Config.Registry.SpanNames);
	ClampPartition(Key::MaxEventNames, Key::MaxEventNameBytes, Config.Registry.EventNames);
	ClampPartition(Key::MaxAttributeKeys, Key::MaxAttributeKeyBytes, Config.Registry.AttributeKeys);
	ClampPartition(Key::MaxErrorCodes, Key::MaxErrorCodeBytes, Config.Registry.ErrorCodes);
	ClampPartition(Key::MaxScopeNames, Key::MaxScopeNameBytes, Config.Registry.ScopeNames);
	ClampRate(Key::SampleRate, Config.SampleRate, FTracingBootConfig::RateRange);
	ClampRate(Key::ErrorKeepRate, Config.ErrorKeepRate, FTracingBootConfig::RateRange);
	ClampCap(Key::MaxKeptRootsPerSecond, Config.MaxKeptRootsPerSecond, FTracingBootConfig::KeptRootsPerSecondRange);
	ClampCap(Key::MaxSampledRootsPerSecond, Config.MaxSampledRootsPerSecond, FTracingBootConfig::SampledPerSecondRange);
	ClampCap(Key::MaxRemoteSampledSpansPerSecond, Config.MaxRemoteSampledSpansPerSecond, FTracingBootConfig::SampledPerSecondRange);
	ClampCap(Key::ReplayBufferBytes, Config.ReplayBufferBytes, FTracingBootConfig::ReplayBufferBytesRange);
	ClampCap(Key::ReplayDepthPerScope, Config.ReplayDepthPerScope, FTracingBootConfig::ReplayDepthPerScopeRange);
	return Config;
}

bool ApplyTracingReplayRingFloor(FTracingBootConfig& Config)
{
	// Once the caps in Config are in effect: the ring's scope lists follow the scope-name cap.
	if (Config.ReplayBufferBytes > 0 && FTracingReplayRing::GetNumEntries(Config) == 0)
	{
		UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT(Warning, "replay_ring_too_small", "Key=[{key}], Given=[{given}], Used=[{used}], MinEntries=[{min_entries}]",
			Key::ReplayBufferBytes, Config.ReplayBufferBytes, 0, FTracingReplayRing::MinEntries);
		Config.ReplayBufferBytes = 0;
		return true;
	}
	return false;
}

FTraceNameRegistryConfig ReadTracingRegistryCaps(const FTraceNameRegistry& Registry)
{
	const auto ReadPartition = [&Registry](const ETraceNamePartition Partition) -> FTraceNamePartitionCaps
	{
		return { Registry.GetMaxEntries(Partition), Registry.GetMaxBytes(Partition) };
	};
	FTraceNameRegistryConfig Caps;
	Caps.SpanNames = ReadPartition(ETraceNamePartition::SpanName);
	Caps.EventNames = ReadPartition(ETraceNamePartition::EventName);
	Caps.AttributeKeys = ReadPartition(ETraceNamePartition::AttributeKey);
	Caps.ErrorCodes = ReadPartition(ETraceNamePartition::ErrorCode);
	Caps.ScopeNames = ReadPartition(ETraceNamePartition::ScopeName);
	return Caps;
}

bool IsTracingBootKey(const FStringView Candidate)
{
	for (const FBootSetting& Setting : BootSettings)
	{
		if (Candidate.Equals(Setting.Key, ESearchCase::IgnoreCase))
		{
			return true;
		}
	}
	return false;
}

void ApplyTracingBootSettingsFromIni(const FString& IniFilename)
{
	if (!GConfig)
	{
		return;
	}
	// At the section's priority, so a value set at a higher one (the command line, a saved next-boot value) still wins.
	GConfig->ForEachValueInSection(TEXT("ConsoleVariables"), IniFilename, [&IniFilename](const FName EntryKey, const FString& Value)
	{
		TStringBuilder<128> KeyString;
		EntryKey.ToString(KeyString);
		if (IsTracingBootKey(KeyString.ToView()))
		{
			UE::ConfigUtilities::OnSetCVarFromIniEntry(*IniFilename, *KeyString, *Value, ECVF_SetBySystemSettingsIni);
		}
	});
}

void NoteTracingBootConfigRead(const FTracingBootConfig& Read)
{
	if (bStartupRead.load(std::memory_order_relaxed))
	{
		return;
	}
	StartupRead = Read;
	bStartupRead.store(true, std::memory_order_release);
}

void ReportChangedTracingBootSettings(const FTracingBootConfig& Read, const FTracingBootConfig& Now, uint32& InOutReported, const TFunctionRef<void(const TCHAR* Key, int32 Value)> Report)
{
	for (int32 Index = 0; Index < UE_ARRAY_COUNT(BootSettings); ++Index)
	{
		const FBootSetting& Setting = BootSettings[Index];
		const uint32 Bit = 1u << Index;
		const int32 Value = Setting.Get(Now);
		const bool bChanged = Setting.Differs ? Setting.Differs(Read, Now) : Value != Setting.Get(Read);
		if ((InOutReported & Bit) == 0 && bChanged)
		{
			InOutReported |= Bit;
			Report(Setting.Key, Value);
		}
	}
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_BOOTCONFIG_LOGFMT
