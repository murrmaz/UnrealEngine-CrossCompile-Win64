// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingInstaller.h"

#include "Async/UniqueLock.h"
#include "CoreGlobals.h"
#include "HAL/IConsoleManager.h"
#include "HAL/LowLevelMemTracker.h"
#include "HAL/RunnableThread.h"
#include "Logging/StructuredLog.h"
#include "Misc/App.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/EngineVersion.h"
#include "Misc/CoreDelegates.h"
#include "Misc/CoreMisc.h"
#include "Misc/Fork.h"
#include "Misc/OutputDevice.h"
#include "Misc/StringBuilder.h"
#include "Modules/ModuleManager.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TracingIntegrationLog.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingResource.h"
#include "Online/Trace/TracingSchema.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingProvider.h"
#include "Online/Trace/TracingVisibility.h"

#include <atomic>
#include <type_traits>

// FTracingInstaller: install, shutdown, the kill switch and the modules it loads.
#define UE_ONLINE_TRACE_INSTALLER_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Installer", EventName, Fmt, ##__VA_ARGS__)

#define UE_ONLINE_TRACE_INSTALLER_LOGFMT_EVENT(Level, EventName) \
	UE_ONLINE_TRACE_LOGFMT_EVENT_IMPL(Level, "Installer", EventName)

namespace UE::Online::Trace
{

namespace
{
	const TCHAR* const ConfigSection = TEXT("OnlineTracing");

	/** Null when it installs. */
	const ANSICHAR* GetNotInstalledReason(const FTracingBootConfig& Config, const ETracingTarget Target)
	{
		if (!Config.bEnabled)
		{
			return "Disabled";
		}
		if (Config.MaxLiveSpans == 0)
		{
			return "NoLiveSpans";
		}
		switch (Target)
		{
		case ETracingTarget::Game:
			return nullptr;
		case ETracingTarget::Editor:
			return Config.bInstallInEditor ? nullptr : "Editor";
		case ETracingTarget::Commandlet:
			return Config.bInstallInCommandlets ? nullptr : "Commandlet";
		case ETracingTarget::Program:
			return "Program";
		}
		return "UnknownTarget";
	}


	/** The most live spans, up to Config's, whose fixed bytes fit beside RegistryBytes; 0 when none do. */
	int32 GetFittingLiveSpans(const FTracingBootConfig& Config, const bool bLogExport, const SIZE_T RegistryBytes, const SIZE_T MaxBytes)
	{
		const auto Fits = [&Config, bLogExport, RegistryBytes, MaxBytes](const int32 MaxLiveSpans)
		{
			FTracingBootConfig Candidate = Config;
			Candidate.MaxLiveSpans = MaxLiveSpans;
			return FTracingProvider::GetFixedBytes(Candidate, bLogExport) + RegistryBytes <= MaxBytes;
		};
		const int32 Given = Config.MaxLiveSpans;
		if (Fits(Given))
		{
			return Given;
		}
		int32 Low = 0;
		int32 High = Given - 1;
		while (Low < High)
		{
			const int32 Middle = Low + (High - Low + 1) / 2;
			if (Fits(Middle))
			{
				Low = Middle;
			}
			else
			{
				High = Middle - 1;
			}
		}
		return Fits(Low) ? Low : 0;
	}

	/** With one Warning when it lowers MaxLiveSpans; 0 when nothing fits, which disables tracing. */
	void FitFixedBootBytes(FTracingBootConfig& Config, const bool bLogExport, const SIZE_T RegistryBytes, const SIZE_T MaxBytes)
	{
		const int32 Given = Config.MaxLiveSpans;
		Config.MaxLiveSpans = GetFittingLiveSpans(Config, bLogExport, RegistryBytes, MaxBytes);
		if (Config.MaxLiveSpans == Given)
		{
			return;
		}
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Warning, "boot_bytes_over_budget", "Key=[{key}], Given=[{given}], Used=[{used}], RegistryBytes=[{registry_bytes}], ReplayBufferBytes=[{replay_buffer_bytes}], MaxBytes=[{max_bytes}], DisablesTracing=[{disables_tracing}]",
			TEXT("OnlineTracing.MaxLiveSpans"), Given, Config.MaxLiveSpans, static_cast<uint64>(RegistryBytes), Config.ReplayBufferBytes, static_cast<uint64>(MaxBytes), Config.MaxLiveSpans == 0);
	}
}

FTracingProcessHost::~FTracingProcessHost()
{
	// A call deferred through this host and not run must not outlive it.
	CancelDeferred();
}

void FTracingProcessHost::ApplyIniBootSettings()
{
	// In the engine's order, so the Editor ini's values win over the Engine ini's.
	ApplyTracingBootSettingsFromIni(GEngineIni);
#if WITH_EDITOR
	ApplyTracingBootSettingsFromIni(GEditorIni);
#endif
}

FTracingBootConfig FTracingProcessHost::ReadBootConfig()
{
	return ReadTracingBootConfig();
}

void FTracingProcessHost::NoteBootConfigRead(const FTracingBootConfig& Read)
{
	NoteTracingBootConfigRead(Read);
}

ETracingTarget FTracingProcessHost::GetTarget() const
{
	// A commandlet may also run with GIsEditor set.
	if (IsRunningCommandlet())
	{
		return ETracingTarget::Commandlet;
	}
	if (GIsEditor)
	{
		return ETracingTarget::Editor;
	}
	if (IsRunningGame() || IsRunningDedicatedServer())
	{
		return ETracingTarget::Game;
	}
	return ETracingTarget::Program;
}

bool FTracingProcessHost::ConfigureRegistry(const FTraceNameRegistryConfig& Config)
{
	return FTraceNameRegistry::Configure(Config);
}

FTraceNameRegistry& FTracingProcessHost::GetRegistry()
{
	return FTraceNameRegistry::Get();
}

bool FTracingProcessHost::IsRegistryMade() const
{
	return FTraceNameRegistry::IsMade();
}

TArray<FString> FTracingProcessHost::ReadEnabledScopes() const
{
	// None yet: every scope stays off until per-scope settings exist; the drainer, forks and shutdown still run.
	return {};
}

bool FTracingProcessHost::ReadTracingEnabled() const
{
	bool bTracingEnabled = true;
	if (GConfig)
	{
		GConfig->GetBool(ConfigSection, TEXT("bTracingEnabled"), bTracingEnabled, GEngineIni);
	}
	return bTracingEnabled;
}

bool FTracingProcessHost::IsLiveConfigFile(const FString& IniFilename) const
{
	return IniFilename == GEngineIni;
}

TArray<FString> FTracingProcessHost::ReadModulesToLoad() const
{
	TArray<FString> Modules;
	if (GConfig)
	{
		GConfig->GetArray(ConfigSection, TEXT("ModulesToLoad"), Modules, GEngineIni);
	}
	return Modules;
}

bool FTracingProcessHost::IsEngineStartupModuleLoadingComplete() const
{
	return ::IsEngineStartupModuleLoadingComplete();
}

bool FTracingProcessHost::LoadModule(const FString& ModuleName)
{
	return FModuleManager::Get().LoadModule(FName(*ModuleName)) != nullptr;
}

void FTracingProcessHost::Defer(TFunction<void()>&& Callback)
{
	CancelDeferred();
	Deferred = MoveTemp(Callback);
	// Announced even by a process that never ticks. It runs under the notification's delegate lock (see
	// ITracingInstallHost::Defer).
	DeferredHandle = GetModulesChangedEvent().AddRaw(this, &FTracingProcessHost::HandleModulesChanged);
}

FTracingProcessHost::FModulesChangedRegistration& FTracingProcessHost::GetModulesChangedEvent() const
{
#if UE_ONLINE_TRACING_TEST_SEAMS
	if (ModulesChangedForTest)
	{
		return *ModulesChangedForTest;
	}
#endif
	return FModuleManager::Get().OnModulesChanged();
}

void FTracingProcessHost::HandleModulesChanged(const FName ModuleName, const EModuleChangeReason Reason)
{
	static const FName OnlineTracingModuleName(TEXT("OnlineTracing"));
	if (Reason != EModuleChangeReason::ModuleLoaded || ModuleName != OnlineTracingModuleName || !DeferredHandle.IsValid())
	{
		return;
	}
	// Unbound first: the call loads modules, which this event announces again.
	TFunction<void()> Run = MoveTemp(Deferred);
	CancelDeferred();
	Run();
}

void FTracingProcessHost::CancelDeferred()
{
	if (DeferredHandle.IsValid())
	{
		GetModulesChangedEvent().Remove(DeferredHandle);
		DeferredHandle.Reset();
	}
	Deferred.Reset();
}

FRunnableThread* FTracingProcessHost::CreateDrainerThread(FRunnable& Runnable, bool& bOutCallerTicks)
{
	// In a forked child that runs threads, a forkable thread; otherwise a runnable thread, which the engine makes a
	// fake one ticked on the game thread where the process runs no other thread.
	bOutCallerTicks = false;
	const uint32 StackSize = GetDrainerStackBytes();
	if (FForkProcessHelper::IsForkedMultithreadInstance())
	{
		return FForkProcessHelper::CreateForkableThread(&Runnable, TEXT("OnlineTracingDrainer"), StackSize, TPri_BelowNormal);
	}
	return FRunnableThread::Create(&Runnable, TEXT("OnlineTracingDrainer"), StackSize, TPri_BelowNormal);
}

uint32 FTracingProcessHost::GetDrainerStackBytes() const
{
	// Snapshot sinks run on the drainer's thread.
	return 128 * 1024;
}

bool FTracingProcessHost::StartsDrainerAtChildEndOfFrame() const
{
	return FForkProcessHelper::SupportsMultithreadingPostFork();
}

uint16 FTracingProcessHost::GetForkedChildIndex() const
{
	return FForkProcessHelper::GetForkedChildProcessIndex();
}

FTracingResourceFallback FTracingProcessHost::ReadResourceFallback() const
{
	FTracingResourceFallback Fallback;
	Fallback.ProjectName = FApp::GetProjectName();
	Fallback.TargetType = LexToString(FApp::GetBuildTargetType());
	// The default string ends with the build's branch, which a client's Resource must not carry.
	Fallback.EngineVersion = FEngineVersion::Current().ToString(EVersionComponent::Changelist);
	Fallback.bDedicatedServer = IsRunningDedicatedServer();
	return Fallback;
}

namespace
{
	/** One Warning naming Call when not; checked in every build. */
	bool IsCalledOnGameThread(const ANSICHAR* const Call)
	{
		if (IsInGameThread())
		{
			return true;
		}
		UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Warning, "call_off_game_thread", "Call=[{call}]", Call);
		return false;
	}
}

void FTracingInstaller::PublishFallbackResource(FTracingProvider& Target)
{
	const FTracingResourceFallback Fallback = Host.ReadResourceFallback();
	bDedicatedServer = Fallback.bDedicatedServer;
	Target.PublishFallbackResource(Fallback.ProjectName + TEXT("-") + Fallback.TargetType, Fallback.EngineVersion);
}

bool FTracingInstaller::SetTracingResource(const FTracingResource& Resource)
{
	if (!IsCalledOnGameThread("SetTracingResource"))
	{
		return false;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	if (!Provider || State != EState::Installed)
	{
		UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "no_provider", "Call=[{call}]", "SetTracingResource");
		return false;
	}
	if (bResourceSet)
	{
		UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Warning, "resource_already_set", "Call=[{call}]", "SetTracingResource");
		return false;
	}
	bResourceSet = true;
	return Provider->SetProjectResource(Resource, bDedicatedServer);
}

bool FTracingInstaller::RegisterTracingSchema(const FTracingSchema& Schema)
{
	if (!IsCalledOnGameThread("RegisterTracingSchema"))
	{
		return false;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	if (!Provider || State != EState::Installed)
	{
		UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "no_provider", "Call=[{call}]", "RegisterTracingSchema");
		return false;
	}
	if (!Provider->PublishSchema(Schema))
	{
		UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Warning, "schema_already_registered", "Call=[{call}]", "RegisterTracingSchema");
		return false;
	}
	// As kept: a URL or override the redactor refused is not counted.
	UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "schema_registered", "SchemaUrl=[{schema_url}], Overrides=[{overrides}], Submitted=[{submitted}]", Provider->GetSchemaUrl(),
		Provider->Redactor->GetNumOverrides(), Schema.Overrides.Num());
	return true;
}

bool FTracingInstaller::SetPlayInEditorNetMode(const int32 InstanceId, const FAnsiStringView NetMode)
{
	if (!IsCalledOnGameThread("SetPlayInEditorNetMode"))
	{
		return false;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	if (!Provider || State != EState::Installed)
	{
		UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "no_provider", "Call=[{call}]", "SetPlayInEditorNetMode");
		return false;
	}
	return Provider->SetPlayInEditorNetMode(InstanceId, NetMode);
}

#if !UE_BUILD_SHIPPING
void* FTracingProcessHost::RegisterStatusCommand(TFunction<void(FOutputDevice& Out)>&& WriteStatus)
{
	IConsoleCommand* const Command = IConsoleManager::Get().RegisterConsoleCommand(TEXT("OnlineTracing.Status"),
		TEXT("Writes OnlineTracing's effective boot settings, state, memory, counters, registry counts and per-scope counts. Not in Shipping."),
		FConsoleCommandWithOutputDeviceDelegate::CreateLambda([WriteStatus = MoveTemp(WriteStatus)](FOutputDevice& Out)
		{
			WriteStatus(Out);
		}));
	return Command;
}

void FTracingProcessHost::UnregisterStatusCommand(void* const Handle)
{
	if (Handle)
	{
		IConsoleManager::Get().UnregisterConsoleObject(static_cast<IConsoleCommand*>(Handle), /*bKeepState*/ false);
	}
}

void FTracingInstaller::WriteStatus(FOutputDevice& Out) const
{
	if (!Provider)
	{
		Out.Log(TEXT("OnlineTracing status: no provider is installed."));
		return;
	}
	// Atomics and game-thread state only: the drain lock is never taken, so a sink never holds this up.
	TStringBuilder<2048> Line;
	Line << TEXT("OnlineTracing boot settings (used): ");
	AppendTracingBootSettings(Line, BootConfig);
	Out.Log(Line.ToString());

	Line.Reset();
	const FString SchemaUrl = Provider->GetSchemaUrl();
	Line.Appendf(TEXT("OnlineTracing state: TracingEnabled=[%s], ShutDown=[%s], Propagation=[off], Fingerprint=[%016llx], Schema=[%s], SchemaReady=[%s], Overrides=[%d]"),
		Provider->IsTracingEnabled() ? TEXT("true") : TEXT("false"), Provider->IsShutDown() ? TEXT("true") : TEXT("false"), Provider->GetFingerprint(),
		Provider->IsSchemaReady() ? (SchemaUrl.IsEmpty() ? TEXT("(no url)") : *SchemaUrl) : TEXT("none"), Provider->IsSchemaReady() ? TEXT("true") : TEXT("false"), Provider->Redactor->GetNumOverrides());
	Out.Log(Line.ToString());

	const FTracingDrainer& Drainer = *Provider->Drainer;
	const TCHAR* const Mode = Drainer.HasOwnThread() ? TEXT("Thread") : Drainer.IsRunning() ? TEXT("Ticked") : TEXT("None");
	const TCHAR* const DrainerState = Drainer.IsAbandoned() ? TEXT("Abandoned") : Drainer.IsRunning() ? TEXT("Running") : TEXT("Stopped");
	Line.Reset();
	Line.Appendf(TEXT("OnlineTracing drainer: Mode=[%s], State=[%s]"), Mode, DrainerState);
	Out.Log(Line.ToString());

	Line.Reset();
	Line.Appendf(TEXT("OnlineTracing memory: PoolBytes=[%llu], FixedBytes=[%llu], RingBytes=[%llu], LogExporterBytes=[%llu], DrainerStackBytes=[%u], CounterBytes=[%llu], StatsBytes=[%llu], RedactorBytes=[%llu]"),
		static_cast<uint64>(Provider->GetPoolBytes()), static_cast<uint64>(Provider->GetFixedBytes()), static_cast<uint64>(Provider->GetRingBytes()),
		static_cast<uint64>(Provider->GetLogExporterBytes()), Host.GetDrainerStackBytes(), static_cast<uint64>(Provider->GetCounterBytes()),
		static_cast<uint64>(Provider->GetStatsBytes()), static_cast<uint64>(Provider->GetRedactorBytes()));
	Out.Log(Line.ToString());

	Line.Reset();
	const FTracingReplayRing* const Ring = Provider->Ring.Get();
	Line.Appendf(TEXT("OnlineTracing replay ring: Entries=[%d], EntryBytes=[%d], DepthPerScope=[%d], Held=[%d], Protected=[%d]"), Ring ? Ring->GetNumEntries() : 0,
		Ring ? Ring->GetLayout().GetEntryBytes() : 0, BootConfig.ReplayDepthPerScope, Ring ? Ring->GetNumHeld() : 0, Ring ? Ring->GetNumProtected() : 0);
	Out.Log(Line.ToString());

	const FTracingCounterTotals Totals = Provider->GetCounterTotals();
	Line.Reset();
	Line.Appendf(TEXT("OnlineTracing slots: MaxLiveSpans=[%u], HeldSlots=[%llu], WindowPeak=[%llu]"), Provider->Pool->GetNumSlots(), Provider->Visibility->GetHeldSlots(),
		Provider->Visibility->GetWindowPeak());
	for (int32 Index = 0; Index < NumTracingPeakBuckets; ++Index)
	{
		const ETracingPeakBucket Bucket = static_cast<ETracingPeakBucket>(Index);
		Line.Appendf(TEXT(", %s=[%llu]"), LexToString(Bucket), Provider->Visibility->GetHistogramCount(Bucket));
	}
	Out.Log(Line.ToString());

	Line.Reset();
	Line << TEXT("OnlineTracing counters: ");
	AppendTracingCounters(Line, Totals);
	Out.Log(Line.ToString());

	static const TCHAR* const PartitionNames[] = { TEXT("SpanNames"), TEXT("EventNames"), TEXT("AttributeKeys"), TEXT("ErrorCodes"), TEXT("ScopeNames") };
	static_assert(UE_ARRAY_COUNT(PartitionNames) == NumTraceNamePartitions, "Every partition has a name.");
	FTracingRegistryStats Registry;
	FTracingVisibility::ReadRegistryStats(*Provider->Config.Registry, Registry);
	Line.Reset();
	Line << TEXT("OnlineTracing registry: ");
	for (int32 Index = 0; Index < NumTraceNamePartitions; ++Index)
	{
		const FTracingRegistryPartitionStats& Each = Registry.Partitions[Index];
		Line.Appendf(TEXT("%s=[%d of %d entries, %d of %d bytes, %llu dropped], "), PartitionNames[Index], Each.NumEntries, Each.MaxEntries, Each.NumBytes, Each.MaxBytes, Each.NumDropped);
	}
	Line.Appendf(TEXT("UnregisteredSpans=[%llu], RefusedIds=[%llu], KeyConflicts=[%llu]"), Registry.NumUnregisteredSpans, Registry.NumRefusedIds, Registry.NumKeyConflicts);
	Out.Log(Line.ToString());

	for (const FTracingScopeCounts& Scope : Provider->GetScopeCounts())
	{
		Line.Reset();
		Line << TEXT("OnlineTracing scope: Scope=[") << Scope.Scope;
		Line.Appendf(TEXT("], Started=[%llu], Recorded=[%llu], Sampled=[%llu], Kept=[%llu]"), Scope.Started, Scope.Recorded, Scope.Sampled, Scope.Kept);
		Out.Log(Line.ToString());
	}
}
#endif

FTracingInstaller::FTracingInstaller(ITracingInstallHost& InHost)
	: Host(InHost)
	, ReplayEntry(OwnReplayEntry)
{
}

FTracingInstaller::FTracingInstaller(ITracingInstallHost& InHost, FTracingReplayEntry& InReplayEntry)
	: Host(InHost)
	, ReplayEntry(InReplayEntry)
{
}

FTracingReplayEntry& GetProcessTracingReplayEntry()
{
	// Constant-initialized and never destroyed, so it allocates nothing and a replay that races engine exit still
	// reads it.
	static_assert(std::is_trivially_destructible_v<FTracingReplayEntry>, "The process entry must outlive exit.");
	static FTracingReplayEntry Entry;
	return Entry;
}

FTracingInstaller::~FTracingInstaller()
{
	// The provider is never freed, so the engine's delegates must not keep raw bindings to this installer.
	check(!ModuleLoadingCompleteHandle.IsValid() && !bModuleLoadingDeferred && !ConfigSectionsChangedHandle.IsValid() && !PreForkHandle.IsValid() && !PostForkHandle.IsValid()
		&& !ChildEndFramePostForkHandle.IsValid() && !EnteredBackgroundHandle.IsValid() && !EnteredForegroundHandle.IsValid() && !WillDeactivateHandle.IsValid() && StatusCommand == nullptr);
}

void FTracingInstaller::Startup()
{
	if (!ensureMsgf(State == EState::NotStarted, TEXT("FTracingInstaller::Startup runs once, before Shutdown.")))
	{
		UE_ONLINE_TRACE_INSTALLER_LOGFMT_EVENT(Warning, "startup_repeated");
		return;
	}
	const bool bInstalled = Install();
	State = bInstalled ? EState::Installed : EState::NotInstalled;
	// Loaded once StartupModule has returned, so those modules shut down first. Outside the install's LLM scope.
	if (bInstalled && Host.IsEngineStartupModuleLoadingComplete())
	{
		bModuleLoadingDeferred = true;
		Host.Defer([this]()
		{
			bModuleLoadingDeferred = false;
			HandleModuleLoadingComplete();
		});
	}
}

bool FTracingInstaller::Install()
{
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	// The engine applies [ConsoleVariables] only after the earliest loading phases.
	Host.ApplyIniBootSettings();
	const FTracingBootConfig Read = Host.ReadBootConfig();
	BootConfig = SanitizeTracingBootConfig(Read);
	if (const ANSICHAR* const Reason = GetNotInstalledReason(BootConfig, Host.GetTarget()))
	{
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Log, "not_installed", "Reason=[{reason}]", Reason);
		return false;
	}
	// Only a process that may install reports a boot setting changed after this read.
	Host.NoteBootConfigRead(Read);
	if (GetTraceProvider() != nullptr)
	{
		UE_ONLINE_TRACE_INSTALLER_LOGFMT_EVENT(Warning, "other_provider_installed");
		return false;
	}

	// Refused before the registry is made, so a refused install holds none of its bytes. One made already keeps its caps.
	// Read once, so the bytes and the caps planned below are of the same registry. One made on another thread after this
	// read is too late for this install, which refuses as if it ran first.
	const bool bRegistryMade = Host.IsRegistryMade();
	const SIZE_T RegistryBytes = bRegistryMade ? Host.GetRegistry().GetAllocatedBytes() : FTraceNameRegistry::GetAllocatedBytes(BootConfig.Registry);
	if (RegistryBytes >= MaxFixedBootBytes)
	{
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Warning, "registry_over_budget", "RegistryBytes=[{registry_bytes}], MaxBytes=[{max_bytes}]",
			static_cast<uint64>(RegistryBytes), static_cast<uint64>(MaxFixedBootBytes));
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Log, "not_installed", "Reason=[{reason}]", "FixedBootBytes");
		return false;
	}

	// With the config it installs, so the log exporter's bytes count.
	FTracingProviderConfig ProviderConfig;
	// Silent unless it refuses. A registry already made keeps its own caps, and the ring's size follows them.
	FTracingBootConfig Planned = BootConfig;
	if (bRegistryMade)
	{
		Planned.Registry = ReadTracingRegistryCaps(Host.GetRegistry());
	}
	if (Planned.ReplayBufferBytes > 0 && FTracingReplayRing::GetNumEntries(Planned) == 0)
	{
		Planned.ReplayBufferBytes = 0;
	}
	if (GetFittingLiveSpans(Planned, ProviderConfig.bLogExport, RegistryBytes, MaxFixedBootBytes) == 0)
	{
		// With the caps it was refused for, so its warning and its boot config agree with the refusal.
		BootConfig.Registry = Planned.Registry;
		ApplyTracingReplayRingFloor(BootConfig);
		FitFixedBootBytes(BootConfig, ProviderConfig.bLogExport, RegistryBytes, MaxFixedBootBytes);
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Log, "not_installed", "Reason=[{reason}]", "FixedBootBytes");
		return false;
	}

	// Before the provider exists, so no name is interned with the default caps first.
	const bool bRegistryCapsApplied = Host.ConfigureRegistry(BootConfig.Registry);
	if (!bRegistryCapsApplied)
	{
		BootConfig.Registry = ReadTracingRegistryCaps(Host.GetRegistry());
	}
	// The ring's size depends on the scope-name cap now in effect.
	ApplyTracingReplayRingFloor(BootConfig);
	FitFixedBootBytes(BootConfig, ProviderConfig.bLogExport, Host.GetRegistry().GetAllocatedBytes(), MaxFixedBootBytes);
	if (BootConfig.MaxLiveSpans == 0)
	{
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Log, "not_installed", "Reason=[{reason}]", "FixedBootBytes");
		return false;
	}

	ProviderConfig.Boot = BootConfig;
	ProviderConfig.EnabledScopes = Host.ReadEnabledScopes();
	ProviderConfig.Registry = &Host.GetRegistry();
	FTracingProvider* const Made = new FTracingProvider(MoveTemp(ProviderConfig));
	// Before installing, so no span or replay sees the provider without it.
	PublishFallbackResource(*Made);
	// Before installing, so a scope is never enabled while the kill switch is off.
	const bool bTracingEnabled = Host.ReadTracingEnabled();
	Made->SetTracingEnabled(bTracingEnabled);
	bAppliedTracingEnabled.store(bTracingEnabled, std::memory_order_relaxed);
	// An install on another thread between the check above and this call is replaced, then put back below; closing that
	// window needs an install-only-if-empty call in the interface.
	ITraceProvider* const Replaced = SetTraceProvider(Made);
	const bool bMadeInstalled = GetTraceProvider() == Made;
	if (Replaced != nullptr || !bMadeInstalled)
	{
		// Never free this one: a span may have reached it while it was installed.
		if (bMadeInstalled)
		{
			SetTraceProvider(Replaced);
		}
		RefusedProvider = Made;
		UE_ONLINE_TRACE_INSTALLER_LOGFMT_EVENT(Warning, "other_provider_installed");
		return false;
	}
	Provider = Made;
	ReplayEntry.Provider.store(Made, std::memory_order_release);

	ConfigSectionsChangedHandle = FCoreDelegates::TSOnConfigSectionsChanged().AddRaw(this, &FTracingInstaller::HandleConfigSectionsChanged);
	// Again, now that it listens, so a change between the first read and the binding is not lost.
	ApplyTracingEnabled();
	if (!Host.IsEngineStartupModuleLoadingComplete())
	{
		ModuleLoadingCompleteHandle = FCoreDelegates::OnAllModuleLoadingPhasesComplete.AddRaw(this, &FTracingInstaller::HandleModuleLoadingComplete);
	}
	// Unbound at shutdown, before the drainer stops.
	PreForkHandle = FCoreDelegates::OnParentPreFork.AddRaw(this, &FTracingInstaller::HandlePreFork);
	PostForkHandle = FCoreDelegates::OnPostFork.AddRaw(this, &FTracingInstaller::HandlePostFork);
	ChildEndFramePostForkHandle = FCoreDelegates::OnChildEndFramePostFork.AddRaw(this, &FTracingInstaller::HandleChildEndFramePostFork);
	// Not the thread-safe type: the engine broadcasts all three on the game thread, and the handlers only set atomics.
	EnteredBackgroundHandle = FCoreDelegates::ApplicationWillEnterBackgroundDelegate.AddRaw(this, &FTracingInstaller::HandleEnteredBackground);
	EnteredForegroundHandle = FCoreDelegates::ApplicationHasEnteredForegroundDelegate.AddRaw(this, &FTracingInstaller::HandleEnteredForeground);
	WillDeactivateHandle = FCoreDelegates::ApplicationWillDeactivateDelegate.AddRaw(this, &FTracingInstaller::HandleWillDeactivate);
	StartDrainer();
#if !UE_BUILD_SHIPPING
	StatusCommand = Host.RegisterStatusCommand([this](FOutputDevice& Out)
	{
		WriteStatus(Out);
	});
#endif
	// Reported outside the fixed bytes and their cap.
	UE_ONLINE_TRACE_INSTALLER_LOGFMT(Log, "installed", "MaxLiveSpans=[{max_live_spans}], PoolBytes=[{pool_bytes}], FixedBytes=[{fixed_bytes}], RingBytes=[{ring_bytes}], LogExporterBytes=[{log_exporter_bytes}], DrainerStackBytes=[{drainer_stack_bytes}], CounterBytes=[{counter_bytes}], StatsBytes=[{stats_bytes}], RedactorBytes=[{redactor_bytes}], TracingEnabled=[{tracing_enabled}], EnabledScopes=[{enabled_scopes}], RegistryCapsApplied=[{registry_caps_applied}]",
		BootConfig.MaxLiveSpans, static_cast<uint64>(Provider->GetPoolBytes()), static_cast<uint64>(Provider->GetFixedBytes()), static_cast<uint64>(Provider->GetRingBytes()),
		static_cast<uint64>(Provider->GetLogExporterBytes()), Host.GetDrainerStackBytes(),
		static_cast<uint64>(Provider->GetCounterBytes()), static_cast<uint64>(Provider->GetStatsBytes()), static_cast<uint64>(Provider->GetRedactorBytes()), Provider->IsTracingEnabled(), Provider->GetNumEnabledScopeNames(), bRegistryCapsApplied);
	return true;
}

void FTracingInstaller::Shutdown()
{
	if (State == EState::ShutDown)
	{
		return;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	State = EState::ShutDown;
	FCoreDelegates::OnAllModuleLoadingPhasesComplete.Remove(ModuleLoadingCompleteHandle);
	if (bModuleLoadingDeferred)
	{
		Host.CancelDeferred();
		bModuleLoadingDeferred = false;
	}
	FCoreDelegates::TSOnConfigSectionsChanged().Remove(ConfigSectionsChangedHandle);
	FCoreDelegates::OnParentPreFork.Remove(PreForkHandle);
	FCoreDelegates::OnPostFork.Remove(PostForkHandle);
	FCoreDelegates::OnChildEndFramePostFork.Remove(ChildEndFramePostForkHandle);
	ModuleLoadingCompleteHandle.Reset();
	ConfigSectionsChangedHandle.Reset();
	FCoreDelegates::ApplicationWillEnterBackgroundDelegate.Remove(EnteredBackgroundHandle);
	FCoreDelegates::ApplicationHasEnteredForegroundDelegate.Remove(EnteredForegroundHandle);
	FCoreDelegates::ApplicationWillDeactivateDelegate.Remove(WillDeactivateHandle);
	PreForkHandle.Reset();
	PostForkHandle.Reset();
	ChildEndFramePostForkHandle.Reset();
	EnteredBackgroundHandle.Reset();
	EnteredForegroundHandle.Reset();
	WillDeactivateHandle.Reset();
#if !UE_BUILD_SHIPPING
	Host.UnregisterStatusCommand(StatusCommand);
	StatusCommand = nullptr;
#endif
	if (!Provider)
	{
		return;
	}
	// One-way, apart from the kill switch. Waits a bounded time for a running replay, then keeps the busy flag. Past
	// that wait, a caller that read the provider earlier may replay the ring alone once that replay ends, which the
	// ring's mutex keeps safe.
	ReplayEntry.bShutDown.store(true, std::memory_order_release);
	ReplayEntry.Provider.store(nullptr, std::memory_order_release);
	Provider->LatchShutdown();
	if (!Provider->ClaimReplayForShutdown(ShutdownReplayWaitSeconds))
	{
		// Its counts may land after this line.
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Warning, "shutdown_replay_in_flight", "ReplayInFlight=[{replay_in_flight}], WaitSeconds=[{wait_seconds}]",
			true, ShutdownReplayWaitSeconds);
	}
	RefreshTraceScopes();
	// The drainer stops so this thread is the only drainer when the last drain publishes the shutdown summary. Each
	// drain waits for the drain lock as replay does, so a stuck sink skips it, counted, instead of stopping shutdown.
	const auto DrainOrSkip = [this]()
	{
		if (!Provider->TryPump(ShutdownDrainWaitSeconds) && NumSkippedShutdownDrains.fetch_add(1, std::memory_order_relaxed) == 0)
		{
			UE_ONLINE_TRACE_INSTALLER_LOGFMT(Warning, "shutdown_drain_skipped", "WaitSeconds=[{wait_seconds}]",
				ShutdownDrainWaitSeconds);
		}
	};
	DrainOrSkip();
	Provider->StopDrainer();
	Provider->RequestStatsSummary(ETracingStatsReason::Shutdown, FTracingProvider::ESummaryDrain::NextDrain);
	DrainOrSkip();
	// Summed once here: nothing is added to any start or write for it.
	const FTracingCounterTotals Totals = Provider->GetCounterTotals();
	TStringBuilder<1024> Others;
	AppendUnwarnedTracingCounters(Others, Totals);
	UE_ONLINE_TRACE_INSTALLER_LOGFMT(Log, "shut_down", "PoolFull=[{pool_full}], SampledRootsCap=[{sampled_roots_cap}], RemoteSampledCap=[{remote_sampled_cap}], Quota=[{quota}], Reserve=[{reserve}], SpanRoomCut=[{span_room_cut}], ByteCapCut=[{byte_cap_cut}], BacklogFreed=[{backlog_freed}], DroppedAttributes=[{dropped_attributes}], DroppedEvents=[{dropped_events}], {counters}, LiveSpans=[{live_spans}], PendingSpans=[{pending_spans}], SkippedShutdownDrains=[{skipped_shutdown_drains}]",
		Totals.Get(ETracingCounter::PoolFull), Totals.Get(ETracingCounter::SampledRootsCap), Totals.Get(ETracingCounter::RemoteSampledCap), Totals.Get(ETracingCounter::Quota),
		Totals.Get(ETracingCounter::Reserve), Totals.Get(ETracingCounter::SpanRoomCut), Totals.Get(ETracingCounter::ByteCapCut), Totals.Get(ETracingDrainCounter::BacklogFreed),
		Totals.Get(ETracingDrainCounter::DroppedAttributes), Totals.Get(ETracingDrainCounter::DroppedEvents), Others.ToView(), Provider->GetNumLiveSpans(), Provider->GetNumPendingSpans(),
		NumSkippedShutdownDrains.load(std::memory_order_relaxed));
}

FTracingReplayResult FTracingInstaller::FlushFailureReplay(const FTracingReplayFilter& Filter, const int32 MaxBytes)
{
	return ReplayEntry.Flush(Filter, MaxBytes);
}

FTracingReplayResult FTracingReplayEntry::Flush(const FTracingReplayFilter& Filter, const int32 MaxBytes) const
{
	// Atomics only: any thread calls this, while the game thread may be shutting down.
	FTracingProvider* const Replaying = Provider.load(std::memory_order_acquire);
	if (!Replaying)
	{
		if (bShutDown.load(std::memory_order_acquire))
		{
			UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "provider_shut_down", "Call=[{call}]", "FlushTracingFailureReplay");
		}
		else
		{
			UE_ONLINE_TRACE_INTEGRATION_LOGFMT(Log, "no_provider", "Call=[{call}]", "FlushTracingFailureReplay");
		}
		return FTracingReplayResult();
	}
	return Replaying->FlushFailureReplay(Filter, MaxBytes);
}

void FTracingInstaller::StartDrainer()
{
	Provider->StartDrainer([this](FRunnable& Runnable, bool& bOutCallerTicks)
	{
		return Host.CreateDrainerThread(Runnable, bOutCallerTicks);
	});
}

void FTracingInstaller::HandlePreFork()
{
	if (!Provider || State == EState::ShutDown)
	{
		return;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	// As the HTTP thread is stopped before a fork: a forkable thread made real would initialize its loop again.
	Provider->PrepareForFork();
	// PrepareForFork latches shutdown when the drainer was abandoned; disable the scopes too.
	if (Provider->IsShutDown())
	{
		RefreshTraceScopes();
	}
}

void FTracingInstaller::HandlePostFork(const EForkProcessRole Role)
{
	if (!Provider || State == EState::ShutDown)
	{
		return;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	if (Role == EForkProcessRole::Child)
	{
		Provider->HandleForkedChild(Host.GetForkedChildIndex());
		if (Host.StartsDrainerAtChildEndOfFrame())
		{
			return;
		}
	}
	StartDrainer();
}

void FTracingInstaller::HandleChildEndFramePostFork()
{
	if (!Provider || State == EState::ShutDown)
	{
		return;
	}
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	StartDrainer();
}

void FTracingInstaller::HandleEnteredBackground()
{
	ensure(IsInGameThread());
	if (Provider)
	{
		Provider->NoteEnteredBackground();
	}
}

void FTracingInstaller::HandleEnteredForeground()
{
	ensure(IsInGameThread());
	if (Provider)
	{
		Provider->NoteEnteredForeground();
	}
}

void FTracingInstaller::HandleWillDeactivate()
{
	// Atomics only; the provider pointer is set before the delegate is bound.
	ensure(IsInGameThread());
	if (Provider && !Provider->IsShutDown())
	{
		Provider->RequestStatsSummary(ETracingStatsReason::Deactivate, FTracingProvider::ESummaryDrain::WakeDrainer);
	}
}

void FTracingInstaller::HandleModuleLoadingComplete()
{
	if (!Provider || Provider->IsShutDown())
	{
		return;
	}
	// A plugin's config merged at boot broadcasts no change.
	if (ApplyTracingEnabled())
	{
		Provider->RequestStatsSummary(ETracingStatsReason::ConfigChange, FTracingProvider::ESummaryDrain::WakeDrainer);
	}
	TArray<FString> Modules;
	{
		LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
		Modules = Host.ReadModulesToLoad();
	}
	// Loaded outside the scope: what a module allocates is its own.
	for (const FString& Module : Modules)
	{
		if (!Host.LoadModule(Module))
		{
			UE_ONLINE_TRACE_INSTALLER_LOGFMT(Warning, "listed_module_load_failed", "Module=[{module}]", Module);
		}
	}
}

void FTracingInstaller::HandleConfigSectionsChanged(const FString& IniFilename, const TSet<FString>& SectionNames)
{
	LLM_SCOPE_BYNAME(TEXT("OnlineTracing"));
	if (!Provider || Provider->IsShutDown() || !Host.IsLiveConfigFile(IniFilename) || !SectionNames.Contains(ConfigSection))
	{
		return;
	}
	// A write that changes nothing publishes nothing and leaves the window open.
	if (ApplyTracingEnabled())
	{
		Provider->RequestStatsSummary(ETracingStatsReason::ConfigChange, FTracingProvider::ESummaryDrain::WakeDrainer);
	}
}

bool FTracingInstaller::ApplyTracingEnabled()
{
	// Read and logged outside the lock: a read broadcasts to listeners that must never find it held. The loop repeats
	// until the value applied is the one the host holds, so a stale read never wins.
	bool bChanged = false;
	bool bTracingEnabled = Host.ReadTracingEnabled();
	for (;;)
	{
		bool bApplied = false;
		{
			UE::TUniqueLock Lock(ApplyMutex);
			// Against the value last applied, not the provider's flag, which a caller may set without a refresh.
			if (bAppliedTracingEnabled.exchange(bTracingEnabled, std::memory_order_relaxed) != bTracingEnabled)
			{
				Provider->SetTracingEnabled(bTracingEnabled);
				RefreshTraceScopes();
				bApplied = true;
			}
		}
		if (!bApplied)
		{
			return bChanged;
		}
		bChanged = true;
		UE_ONLINE_TRACE_INSTALLER_LOGFMT(Display, "kill_switch_changed", "TracingEnabled=[{tracing_enabled}]", bTracingEnabled);
		const bool bReadAgain = Host.ReadTracingEnabled();
		if (bReadAgain == bTracingEnabled)
		{
			return true;
		}
		bTracingEnabled = bReadAgain;
	}
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_INSTALLER_LOGFMT
#undef UE_ONLINE_TRACE_INSTALLER_LOGFMT_EVENT
