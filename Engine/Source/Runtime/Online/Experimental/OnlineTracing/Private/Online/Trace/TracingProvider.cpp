// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingProvider.h"

#include "Algo/Find.h"
#include "Async/UniqueLock.h"
#include "Containers/StringConv.h"
#include "Containers/StringView.h"
#include "Misc/CommandLine.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceIdGenerator.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingDecisionState.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingLogExporter.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingResource.h"
#include "Online/Trace/TracingSampling.h"
#include "Online/Trace/TracingVisibility.h"

#include <atomic>

// FTracingProvider: forks, the Resource and the play-in-editor net modes.
#define UE_ONLINE_TRACE_PROVIDER_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Provider", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	/** No parent, or an untrusted peer's: this process decides the trace. */
	bool IsDecidedHere(const FSpanContext& Parent)
	{
		return !Parent.IsValid() || Parent.IsFromUntrustedPeer();
	}

	/** Respells each configured scope name as the declared scope it matches, so it registers the scope's own id. */
	void RespellScopeNames(FTracingProviderConfig& Config)
	{
		TArray<FString*> Names;
		for (FTracingScopeQuota& Quota : Config.ScopeQuotas)
		{
			Names.Add(&Quota.Scope);
		}
		for (FString& Scope : Config.FailureWatchScopes)
		{
			Names.Add(&Scope);
		}
		for (FString& Scope : Config.LogExportScopes)
		{
			Names.Add(&Scope);
		}
		if (Names.IsEmpty())
		{
			return;
		}
		// Collected with the scope list locked, and assigned after the visitor returns.
		TArray<FString> Declared;
		ForEachTraceScope([&Declared](const FTraceScope& Scope)
		{
			const FAnsiStringView Name = Scope.GetName();
			Declared.Add(FString::ConstructFromPtrSize(Name.GetData(), Name.Len()));
		});
		for (FString* const Name : Names)
		{
			if (const FString* const Match = Declared.FindByPredicate([Name](const FString& Each) { return Each.Equals(*Name, ESearchCase::IgnoreCase); }))
			{
				*Name = *Match;
			}
		}
	}

	/** Never a null registry; the boot config holds that registry's caps in effect, as the installer's does. */
	FTracingProviderConfig MakeSanitizedConfig(FTracingProviderConfig&& Given)
	{
		Given.Boot = SanitizeTracingBootConfig(Given.Boot);
		if (!Given.Registry)
		{
			Given.Registry = &FTraceNameRegistry::Get();
		}
		Given.Boot.Registry = ReadTracingRegistryCaps(*Given.Registry);
		ApplyTracingReplayRingFloor(Given.Boot);
		RespellScopeNames(Given);
		return MoveTemp(Given);
	}

	/** The failure-watch scopes, then the config's own. */
	TArray<FString> MakeLogExportScopes(const FTracingProviderConfig& Config)
	{
		TArray<FString> Scopes = Config.FailureWatchScopes;
		Scopes.Append(Config.LogExportScopes);
		return Scopes;
	}

	/** Most significant byte first, as a traceparent writes an id. */
	void WriteIdBytes(uint64 Bits, uint8* const Out)
	{
		for (int32 Index = 7; Index >= 0; --Index)
		{
			Out[Index] = static_cast<uint8>(Bits);
			Bits >>= 8;
		}
	}
}

/** Each fetched once, when first asked. */
struct FTracingProvider::FStartDraws
{
	explicit FStartDraws(FTracingProvider& InProvider)
		: Provider(InProvider)
	{
	}

	/** Nonzero: the config's random source, or the thread's generator, fetched once with the epoch and child index. */
	uint64 NextBits()
	{
		if (Provider.Config.Random)
		{
			return Provider.Config.Random->Next();
		}
		if (!Generator)
		{
			Generator = &GetThreadTraceIdGenerator();
			Epoch = Provider.Pool->GetProcessEpoch();
			ChildIndex = Provider.ForkedChildIndex.load(std::memory_order_relaxed);
		}
		return Generator->Next(Epoch, ChildIndex);
	}

	/** Read once: the config's clock, or the platform's counter inline. */
	uint64 GetCycles()
	{
		if (!bHasCycles)
		{
			Cycles = Provider.Config.Clock ? Provider.Config.Clock->GetCycles() : FPlatformTime::Cycles64();
			bHasCycles = true;
		}
		return Cycles;
	}

private:
	FTracingProvider& Provider;
	FTraceIdGenerator* Generator = nullptr;
	uint64 Cycles = 0;
	uint32 Epoch = 0;
	uint16 ChildIndex = 0;
	bool bHasCycles = false;
};

FTracingProvider::FTracingProvider(FTracingProviderConfig&& InConfig)
	: Config(MakeSanitizedConfig(MoveTemp(InConfig)))
	, Redactor(MakeUnique<FTracingRedactor>(*Config.Registry, Config.bDropPiiFromLog ? ELogPii::Drop : ELogPii::Keep))
	, Pool(MakeUnique<FSpanPool>(Config.Boot, *Config.Registry, *Redactor, Config.Clock))
	, DecisionState(MakeUnique<FTracingDecisionState>(Config, Config.Clock ? Config.Clock->GetSecondsPerCycle() : FPlatformTime::GetSecondsPerCycle64()))
	, Ring(FTracingReplayRing::GetNumEntries(Config.Boot) > 0
		? MakeUnique<FTracingReplayRing>(Config.Boot, Pool->GetCounters(), [this](FTracingNetModeTable& Out) { CopyPlayInEditorNetModes(Out); }) : nullptr)
	, LogExporter(Config.bLogExport ? MakeUnique<FTracingLogExporter>(Config.Boot, *Config.Registry, Pool->GetCounters(), MakeLogExportScopes(Config),
		[this]() { return GetResource(ETracingSink::Log); }, [this](FTracingNetModeTable& Out) { CopyPlayInEditorNetModes(Out); }) : nullptr)
	, Visibility(MakeUnique<FTracingVisibility>(*Pool, *Redactor, Config.Clock ? *Config.Clock : GetPlatformTracingClock(), Config.StatsInterval, StatsDelegate,
		ComputeTracingFingerprint(Config.Boot, bTracingEnabled.load(std::memory_order_relaxed) ? ETracingSwitch::On : ETracingSwitch::Off, ETracingSwitch::Off), Ring.Get()))
	, Drainer(MakeUnique<FTracingDrainer>(*Pool, Config.DrainInterval, Config.DrainBudget))
{
	if (Ring)
	{
		Pool->AddSnapshotSink(*Ring);
	}
	if (LogExporter)
	{
		Pool->AddSnapshotSink(*LogExporter);
	}
	Pool->SetBacklogLimit(static_cast<uint32>(static_cast<uint64>(Pool->GetNumSlots()) * FMath::Clamp(Config.BacklogPercent, 0, 100) / 100));
	// Every drain, a replay's included, so a replay that makes the first anchor fixes the first window's start.
	Pool->SetAnchoredHook([this]()
	{
		Visibility->LatchWindowStart();
	});
	Pool->SetAfterDrainHook([this]()
	{
		if (DecisionState->HasQuotas())
		{
			DecisionState->PublishDrainQuotaFlags(*Pool, *Config.Registry);
		}
		const bool bPublished = Visibility->AfterDrain();
		if (LogExporter)
		{
			LogExporter->AfterDrain(bPublished);
		}
	});
}

FTracingProvider::~FTracingProvider()
{
	Drainer->StopDraining();
	if (Ring)
	{
		Pool->RemoveSnapshotSink(*Ring);
	}
	if (LogExporter)
	{
		Pool->RemoveSnapshotSink(*LogExporter);
	}
}

void FTracingProvider::StartDrainer(const TFunctionRef<FRunnableThread*(FRunnable& Runnable, bool& bOutCallerTicks)> MakeThread)
{
	Drainer->StartDraining(MakeThread);
}

void FTracingProvider::StopDrainer()
{
	Drainer->StopDraining();
	LatchShutdownIfDrainerAbandoned();
}

void FTracingProvider::PrepareForFork()
{
	check(FPlatformProcess::SupportsMultithreading() || (ReplayState.load(std::memory_order_relaxed) & ReplayBusy) == 0);
	PreForkProcessId = FPlatformProcess::GetCurrentProcessId();
	// Read here, since a child's command line may be replaced before its handler runs.
	bPreForkSkipsFork = FParse::Param(FCommandLine::Get(), TEXT("WaitAndForkSkipFork"));
	Drainer->StopDraining();
	// The abandoned loop may still hold the drain lock, so nothing drains here either.
	if (!LatchShutdownIfDrainerAbandoned())
	{
		// Bounded: a sink that holds another thread's drain cannot stall the fork.
		int32 NumDrained = 0;
		if (!Pool->TryPump(PreForkDrainWaitSeconds, NumDrained))
		{
			checkf(FPlatformProcess::SupportsMultithreading(), TEXT("With no other thread, nothing can hold the drain lock at a fork."));
			UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "pre_fork_drain_skipped", "WaitSeconds=[{wait_seconds}]",
				PreForkDrainWaitSeconds);
		}
	}
}

bool FTracingProvider::LatchShutdownIfDrainerAbandoned()
{
	if (!Drainer->IsAbandoned())
	{
		return false;
	}
	// Spans in flight end into the pool and stay pending.
	LatchShutdown();
	return true;
}

ETracingForkedChild FTracingProvider::GetForkedChild() const
{
#if UE_ONLINE_TRACING_TEST_SEAMS
	if (!bDetectForkedChild)
	{
		return ETracingForkedChild::CopyOfParent;
	}
#endif
	// In the parent's process, but it may be one of many restored from one snapshot of the parent.
	if (bPreForkSkipsFork)
	{
		return ETracingForkedChild::CopyOfParent;
	}
	// Otherwise only a real fork's child runs in another process; a fake fork may run without threads, as a real one does.
	const bool bSameProcess = FPlatformProcess::GetCurrentProcessId() == PreForkProcessId;
	return bSameProcess ? ETracingForkedChild::ContinuesParent : ETracingForkedChild::CopyOfParent;
}

void FTracingProvider::HandleForkedChild(const uint16 ChildIndex)
{
	HandleForkedChild(ChildIndex, GetForkedChild());
}

void FTracingProvider::HandleForkedChild(const uint16 ChildIndex, const ETracingForkedChild ForkedChild)
{
	ForkedChildIndex.store(ChildIndex, std::memory_order_relaxed);
	const bool bCopyOfParent = ForkedChild == ETracingForkedChild::CopyOfParent;
	// In one hold, so a drain or a replay on another thread never pairs one process's spans with the other's instance
	// id.
	const auto Transition = [this, bCopyOfParent]()
	{
		if (bCopyOfParent)
		{
			Pool->BumpProcessEpoch();
#if UE_ONLINE_TRACING_TEST_SEAMS
			if (ForkChildHook)
			{
				ForkChildHook();
			}
#endif
			// The parent's spans are not the child's to replay.
			if (Ring)
			{
				Ring->Clear();
			}
		}
		RenewInstanceId();
	};
	// Bounded: the child copies the drain lock as the parent held it.
	if (!Pool->TryRunUnderDrainLock(PreForkDrainWaitSeconds, Transition))
	{
		// Held past the wait (a sink, or an abandoned drain): every step must run anyway.
		UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "child_handler_without_drain_lock", "WaitSeconds=[{wait_seconds}]",
			PreForkDrainWaitSeconds);
		Transition();
	}
	if (!bCopyOfParent)
	{
		return;
	}
	Pool->RequestClockResync();
	Visibility->HandleForkedChild(Pool->GetCounters().Sum());
	// The parent's starts took no token from the child's caps.
	DecisionState->HandleForkedChild();
}

void FTracingProvider::NoteEnteredBackground()
{
	Pool->NoteEnteredBackground();
}

void FTracingProvider::NoteEnteredForeground()
{
	Pool->NoteEnteredForeground();
}

bool FTracingProvider::ShouldEnableScope(const FTraceScope& Scope) const
{
	if (!CanStartSpans())
	{
		return false;
	}
	const FAnsiStringView Name = Scope.GetName();
	return Config.EnabledScopes.ContainsByPredicate([Name](const FString& Enabled)
	{
		return Name.Equals(FStringView(Enabled), ESearchCase::IgnoreCase);
	});
}

FSpanHandle FTracingProvider::StartSpan(const FSpanStartRequest& Request)
{
	// A span that read its scope enabled just before a refresh starts as any other: StartSpan must return a new span
	// id.
	const FSpanContext& Parent = Request.Parent;
	FStartDraws Draws(*this);
	const FTraceId TraceId = Parent.IsValid() ? Parent.GetTraceId() : MakeTraceId(Draws);
	const FSpanId SpanId = MakeSpanId(Parent, Draws);
	FTracingCounterBlock& Counts = Pool->GetCounters().GetThreadBlock();
	// Resolved once per start: its row, and the quota and failure-watch checks.
	const FScopeNameId ScopeId = FTraceNameCache::GetScopeName(*Config.Registry, Request.Scope);
	FTracingScopeRow& ScopeRow = Counts.FindScopeRow(ScopeId);
	Counts.Add(ETracingCounter::Started);
	Counts.AddStarted(ScopeRow);
	// In code the drain calls, such as a sink, the span gets its new id but records and claims nothing.
	if (IsTracingSuppressedOnThisThread())
	{
		Counts.Add(ETracingCounter::Suppressed);
		return MakeSpanHandle(FSpanContext(TraceId, SpanId, GetInheritedFlags(Parent)));
	}
	const bool bLocalParent = Parent.IsValid() && !Parent.IsRemote();
	if (bLocalParent && !Parent.HasRecordedFlag())
	{
		Counts.Add(ETracingCounter::ParentNotRecording);
		return MakeSpanHandle(FSpanContext(TraceId, SpanId, GetInheritedFlags(Parent)));
	}
	const bool bWatchedLocalParent = bLocalParent && Parent.IsWatched();
	// Read from flags the drain publishes, before any token or roll, so they lag by one drain.
	if (DecisionState->HasQuotas())
	{
		const FTracingDecisionState::EParentWatch ParentWatch = bWatchedLocalParent ? FTracingDecisionState::EParentWatch::WatchedLocalParent
			: FTracingDecisionState::EParentWatch::None;
		const FTracingDecisionState::EQuotaRefusal Refusal = DecisionState->GetQuotaRefusal(ScopeId, Request.Scope, ParentWatch);
		if (Refusal != FTracingDecisionState::EQuotaRefusal::None)
		{
			Counts.Add(Refusal == FTracingDecisionState::EQuotaRefusal::Quota ? ETracingCounter::Quota : ETracingCounter::Reserve);
			return MakeSpanHandle(FSpanContext(TraceId, SpanId, GetInheritedFlags(Parent)));
		}
	}
	// Never changed afterwards.
	bool bRetained = false;
	uint64 TakeId = 0;
	const ESpanDecision Decision = Decide(Request, ScopeId, TraceId, Draws, Counts, bRetained, TakeId);
	if (Decision != ESpanDecision::Drop)
	{
		const ETraceFlags Flags = Decision == ESpanDecision::RecordAndSample ? ETraceFlags::Sampled : ETraceFlags::None;
		// A watched local parent spares the scope check.
		const bool bWatched = bWatchedLocalParent || IsFailureWatchScope(Request, ScopeId);
		const ESpanLocalFlags LocalFlags = ESpanLocalFlags::Recorded | (bRetained ? ESpanLocalFlags::Kept : ESpanLocalFlags::None)
			| (bWatched ? ESpanLocalFlags::Watched : ESpanLocalFlags::None);
		const FSpanContext Context = Private::FSpanAccess::WithPlayInEditorId(Private::FSpanAccess::WithLocalFlags(FSpanContext(TraceId, SpanId, Flags), LocalFlags),
			GetStartPlayInEditorId(Parent));
		FSpanRecordId Id;
		if (Pool->Start(Request, ScopeId, Context, Id, bRetained, Draws.GetCycles()))
		{
			Counts.Add(ETracingCounter::Recorded);
			Counts.AddRecorded(ScopeRow);
			if (Decision == ESpanDecision::RecordAndSample)
			{
				Counts.Add(ETracingCounter::Sampled);
			}
			// A sampled span is not rolled, and counts as kept.
			if (bRetained || Decision == ESpanDecision::RecordAndSample)
			{
				Counts.Add(ETracingCounter::Kept);
			}
			return MakeSpanHandle(Context, *Pool, Id);
		}
		ReturnToken(Parent, Decision, bRetained, TakeId);
		// A parent's sampled bit is kept; a span decided here is unsampled.
		Counts.Add(ETracingCounter::PoolFull);
		return MakeSpanHandle(FSpanContext(TraceId, SpanId, IsDecidedHere(Parent) ? ETraceFlags::None : Flags));
	}
	// Decided here: a child of a local parent never gets here.
	return MakeSpanHandle(FSpanContext(TraceId, SpanId, ETraceFlags::None));
}

ETraceFlags FTracingProvider::GetInheritedFlags(const FSpanContext& Parent)
{
	return Parent.IsValid() && !Parent.IsFromUntrustedPeer() && Parent.IsSampled() ? ETraceFlags::Sampled : ETraceFlags::None;
}

FTracingProvider::ESpanDecision FTracingProvider::Decide(const FSpanStartRequest& Request, const FScopeNameId ScopeId, const FTraceId& TraceId, FStartDraws& Draws, FTracingCounterBlock& Counts,
	bool& bOutRetained, uint64& OutTakeId)
{
	const FSpanContext& Parent = Request.Parent;
	if (Parent.IsValid() && !Parent.IsRemote())
	{
		// No bucket and no roll, so a recorded child writes only the free list and the export list.
		bOutRetained = Parent.IsKept();
		return Parent.IsSampled() ? ESpanDecision::RecordAndSample : ESpanDecision::RecordOnly;
	}
	// A start a bucket refuses is decided as if not sampled, and counted as the cap's refusal.
	bool bSampled = false;
	bool bCapRefused = false;
	// An untrusted peer's trace is decided as a local root, taking the roots' cap.
	if (IsDecidedHere(Parent))
	{
		if (IsTraceSampled(TraceId))
		{
			bSampled = DecisionState->TryTakeSampledRoot(Draws.GetCycles(), OutTakeId);
			bCapRefused = !bSampled;
			if (bCapRefused)
			{
				Counts.Add(ETracingCounter::SampledRootsCap);
			}
		}
	}
	else if (Parent.IsSampled())
	{
		bSampled = DecisionState->TryTakeRemoteSampled(Draws.GetCycles(), OutTakeId);
		bCapRefused = !bSampled;
		if (bCapRefused)
		{
			Counts.Add(ETracingCounter::RemoteSampledCap);
		}
	}
	const ESpanDecision Decision = bSampled ? ESpanDecision::RecordAndSample
		: IsFailureWatchScope(Request, ScopeId) ? ESpanDecision::RecordOnly : ESpanDecision::Drop;
	if (Decision == ESpanDecision::RecordOnly)
	{
		// A sampled span is not rolled: the backlog spares it anyway, so the limiter's tokens go only to traces nothing
		// else keeps.
		bool bRefused = false;
		bOutRetained = DecisionState->RollKept(Draws.NextBits(), Draws.GetCycles(), bRefused, OutTakeId);
		if (bRefused)
		{
			Counts.Add(ETracingCounter::KeepRefused);
		}
	}
	else if (Decision == ESpanDecision::Drop && !bCapRefused)
	{
		Counts.Add(ETracingCounter::NotSampled);
	}
	return Decision;
}

void FTracingProvider::ReturnToken(const FSpanContext& Parent, const ESpanDecision Decision, const bool bRetained, const uint64 TakeId)
{
	// A local child took none.
	if (Parent.IsValid() && !Parent.IsRemote())
	{
		return;
	}
	if (Decision == ESpanDecision::RecordAndSample)
	{
		if (IsDecidedHere(Parent))
		{
			DecisionState->ReturnSampledRoot(TakeId);
		}
		else
		{
			DecisionState->ReturnRemoteSampled(TakeId);
		}
	}
	else if (bRetained)
	{
		DecisionState->ReturnKept(TakeId);
	}
}

bool FTracingProvider::IsFailureWatchScope(const FSpanStartRequest& Request, const FScopeNameId ScopeId)
{
	return DecisionState->HasFailureWatch()
		&& DecisionState->IsFailureWatchScope(ScopeId, Request.Scope);
}

bool FTracingProvider::IsTraceSampled(const FTraceId& TraceId) const
{
	if (Config.Sampler)
	{
		return Config.Sampler->IsSampled(TraceId);
	}
	return DecisionState->GetRatioSampler().IsSampled(TraceId);
}

void FTracingProvider::SetTracingEnabled(const bool bEnabled)
{
	// Hashed before the lock, so the leaf lock holds no hash. Propagation is hashed as off.
	const uint64 Fingerprint = ComputeTracingFingerprint(Config.Boot, bEnabled ? ETracingSwitch::On : ETracingSwitch::Off, ETracingSwitch::Off);
	// So the switch and its fingerprint change together: two changes on two threads never mismatch them.
	UE::TUniqueLock Lock(KillSwitchLock);
	if (bTracingEnabled.exchange(bEnabled, std::memory_order_relaxed) != bEnabled)
	{
		Visibility->SetFingerprint(Fingerprint);
	}
}

uint64 FTracingProvider::GetFingerprint() const
{
	return Visibility->GetFingerprint();
}

void FTracingProvider::RequestStatsSummary(const ETracingStatsReason Reason, const ESummaryDrain When)
{
	Visibility->RequestSummary(Reason);
	if (When == ESummaryDrain::WakeDrainer)
	{
		Drainer->RequestDrain();
	}
}

bool FTracingProvider::IsSchemaReady() const
{
	return Redactor->IsSchemaReady();
}

FString FTracingProvider::GetSchemaUrl() const
{
	return Redactor->GetSchemaUrl();
}

const FTracingResource* FTracingProvider::GetResource(const ETracingSink Sink) const
{
	const int32 Index = static_cast<int32>(Sink);
	return Index >= 0 && Index < NumTracingSinks ? SinkResources[Index].load(std::memory_order_acquire) : nullptr;
}

const FTracingResource* FTracingProvider::GetEffectiveResource() const
{
	return EffectiveResource.load(std::memory_order_acquire);
}

namespace
{
	const TAttributeKey<EAttributeType::String>* const OwnResourceKeys[] = { &ResourceAttributes::ServiceName, &ResourceAttributes::ServiceInstanceId,
		&ResourceAttributes::TelemetrySdkName, &ResourceAttributes::TelemetrySdkLanguage, &ResourceAttributes::TelemetrySdkVersion };

	/** A project key with this name ignoring case must be that key. */
	const FAttributeKey* FindOwnResourceKeyIgnoringCase(const FAnsiStringView Name)
	{
		for (const TAttributeKey<EAttributeType::String>* const Own : OwnResourceKeys)
		{
			if (Own->GetName().Equals(Name, ESearchCase::IgnoreCase))
			{
				return Own;
			}
		}
		return nullptr;
	}

	/** The same name, compared case-sensitively, class, shape and cap. */
	bool IsSameKey(const FAttributeKey& Declared, const FAttributeKey& Own)
	{
		return Declared.GetName().Equals(Own.GetName(), ESearchCase::CaseSensitive) && Declared.GetSensitivity() == Own.GetSensitivity() && Declared.GetShape() == Own.GetShape()
			&& Declared.GetMaxBytes() == Own.GetMaxBytes();
	}

	/** Kept as OnlineTracing made it, whatever the project sets. */
	bool IsKeptAsMade(const FAnsiStringView Name)
	{
		return Name.StartsWith(ANSITEXTVIEW("telemetry.sdk."), ESearchCase::CaseSensitive) || Name.Equals(ResourceAttributes::ServiceInstanceId.GetName(), ESearchCase::CaseSensitive);
	}

	/** Any process may report these: they name the model, which the project supplies, not the device. */
	const FAnsiStringView DeviceModelKeys[] = { ANSITEXTVIEW("device.manufacturer"), ANSITEXTVIEW("device.model.identifier"), ANSITEXTVIEW("device.model.name") };

	/**
	 * Only a dedicated server may report these. The prefixes ignore case; the model keys are allowed only as spelled.
	 */
	bool IsHostOrDeviceKey(const FAnsiStringView Name)
	{
		if (Name.StartsWith(ANSITEXTVIEW("host."), ESearchCase::IgnoreCase))
		{
			return true;
		}
		return Name.StartsWith(ANSITEXTVIEW("device."), ESearchCase::IgnoreCase)
			&& !Algo::FindByPredicate(DeviceModelKeys, [Name](const FAnsiStringView Model) { return Model.Equals(Name, ESearchCase::CaseSensitive); });
	}

	/** At a character boundary. */
	FString CutToUtf8Bytes(const FString& Value, const int32 Cap)
	{
		int32 Bytes = 0;
		int32 Index = 0;
		while (Index < Value.Len())
		{
			const uint32 Char = static_cast<uint32>(Value[Index]);
			const bool bPair = StringConv::IsHighSurrogate(Char) && Index + 1 < Value.Len() && StringConv::IsLowSurrogate(static_cast<uint32>(Value[Index + 1]));
			const uint32 CodePoint = bPair ? StringConv::EncodeSurrogate(static_cast<uint16>(Char), static_cast<uint16>(Value[Index + 1])) : Char;
			const int32 Size = CodePoint < 0x80 ? 1 : CodePoint < 0x800 ? 2 : CodePoint < 0x10000 ? 3 : 4;
			if (Bytes + Size > Cap)
			{
				break;
			}
			Bytes += Size;
			Index += bPair ? 2 : 1;
		}
		return Value.Left(Index);
	}

	/**
	 * Resolved through Registry, as a write is, so its name is the registry's copy; false, counted there, when refused.
	 */
	bool MakeResolvedEntry(FTraceNameRegistry& Registry, const FAttributeKey& Key, const FString& Value, FTracingResource::FEntry& Out)
	{
		const FAttributeKeyId Id = Registry.RegisterAttributeKey(Key);
		if (!Id.IsValid())
		{
			return false;
		}
		Out.Name = Registry.Resolve(Id);
		Out.Id = Id;
		Out.Sensitivity = Key.GetSensitivity();
		Out.Shape = Key.GetShape();
		Out.MaxBytes = Key.GetMaxBytes();
		Out.Value = CutToUtf8Bytes(Value, Key.GetMaxBytes());
		Out.DeclaredKey.Reset();
		return true;
	}

	/** From a new GUID: fresh entropy, unrelated to any trace or span id. */
	FString MakeInstanceId()
	{
		const FGuid Guid = FGuid::NewGuid();
		const uint32 Words[4] = { Guid.A, Guid.B, Guid.C, Guid.D };
		return BytesToHexLower(reinterpret_cast<const uint8*>(Words), sizeof(Words));
	}
}

void FTracingProvider::PublishFallbackResource(const FString& ServiceName, const FString& EngineVersion)
{
	TUniquePtr<FTracingResource> Fallback = MakeUnique<FTracingResource>();
	const auto SetOwn = [this, &Fallback](const FAttributeKey& Key, const FString& Value)
	{
		FTracingResource::FEntry Entry;
		if (MakeResolvedEntry(*Config.Registry, Key, Value, Entry))
		{
			Fallback->Set(MoveTemp(Entry));
		}
	};
	SetOwn(ResourceAttributes::ServiceName, ServiceName);
	SetOwn(ResourceAttributes::TelemetrySdkName, TEXT("unreal.onlinetracing"));
	SetOwn(ResourceAttributes::TelemetrySdkLanguage, TEXT("cpp"));
	SetOwn(ResourceAttributes::TelemetrySdkVersion, EngineVersion);
	// From fresh entropy rather than the id stream, so no trace or span id leads back to it.
	SetOwn(ResourceAttributes::ServiceInstanceId, MakeInstanceId());
	PublishResource(MoveTemp(Fallback));
}

bool FTracingProvider::SetProjectResource(const FTracingResource& Project, const bool bDedicatedServer)
{
	const FTracingResource* const Current = GetEffectiveResource();
	TUniquePtr<FTracingResource> Merged = Current ? MakeUnique<FTracingResource>(*Current) : MakeUnique<FTracingResource>();
	for (const FTracingResource::FEntry& Entry : Project.GetEntries())
	{
		// Every check reads the declared key, never the entry's own fields, which a hand-built entry may disagree with.
		if (!Entry.DeclaredKey.IsSet())
		{
			UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "resource_key_undeclared", "Key=[{key}]", Entry.Name);
			continue;
		}
		const FAttributeKey& Key = *Entry.DeclaredKey;
		const FAnsiStringView Name = Key.GetName();
		const FAttributeKey* const Own = FindOwnResourceKeyIgnoringCase(Name);
		if (Own && !IsSameKey(Key, *Own))
		{
			UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "resource_key_mimics_own", "Key=[{key}]", Name);
			continue;
		}
		if (IsKeptAsMade(Name))
		{
			continue;
		}
		const EAttributeSensitivity Sensitivity = Key.GetSensitivity();
		if (Sensitivity == EAttributeSensitivity::Sensitive || Sensitivity == EAttributeSensitivity::Unclassified)
		{
			UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "resource_key_sensitive", "Key=[{key}], Sensitivity=[{sensitivity}]", Name, Sensitivity == EAttributeSensitivity::Sensitive ? "Sensitive" : "Unclassified");
			continue;
		}
		if (IsHostOrDeviceKey(Name) && !bDedicatedServer)
		{
			UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "resource_host_key_off_server", "Key=[{key}]", Name);
			continue;
		}
		FTracingResource::FEntry Resolved;
		if (MakeResolvedEntry(*Config.Registry, Key, Entry.Value, Resolved))
		{
			Merged->Set(MoveTemp(Resolved));
		}
	}
	PublishResource(MoveTemp(Merged));
	return true;
}

void FTracingProvider::RenewInstanceId()
{
	const FTracingResource* const Current = GetEffectiveResource();
	if (!Current)
	{
		return;
	}
	TUniquePtr<FTracingResource> Renewed = MakeUnique<FTracingResource>(*Current);
	FTracingResource::FEntry Entry;
	if (MakeResolvedEntry(*Config.Registry, ResourceAttributes::ServiceInstanceId, MakeInstanceId(), Entry))
	{
		Renewed->Set(MoveTemp(Entry));
	}
	PublishResource(MoveTemp(Renewed));
}

void FTracingProvider::PublishResource(TUniquePtr<FTracingResource>&& Resource)
{
	// Release, pairing with readers' acquire; the one it replaces lives with the provider.
	EffectiveResource.store(Resource.Get(), std::memory_order_release);
	Resources.Add(MoveTemp(Resource));
	PublishSinkResources();
}

void FTracingProvider::PublishSinkResources()
{
	const FTracingResource* const Effective = GetEffectiveResource();
	if (!Effective)
	{
		return;
	}
	// Allocated here, on the game thread, never on the drain: a sink only loads its pointer.
	for (int32 Index = 0; Index < NumTracingSinks; ++Index)
	{
		TUniquePtr<FTracingResource> ForSink = MakeUnique<FTracingResource>();
		Redactor->RedactResource(static_cast<ETracingSink>(Index), *Effective, *ForSink);
		SinkResources[Index].store(ForSink.Get(), std::memory_order_release);
		Resources.Add(MoveTemp(ForSink));
	}
	if (LogExporter)
	{
		LogExporter->NoteResourceChanged();
	}
}

bool FTracingProvider::FindPlayInEditorNetMode(const int32 InstanceId, FTracingNetModeName& Out) const
{
	UE::TUniqueLock Lock(NetModeLock);
	if (const FNetModeEntry* const Entry = FindNetModeLocked(InstanceId))
	{
		Out = Entry->Name;
		return true;
	}
	return false;
}

void FTracingProvider::CopyPlayInEditorNetModes(FTracingNetModeTable& Out) const
{
	UE::TUniqueLock Lock(NetModeLock);
	Out.Num = NumNetModes;
	for (int32 Index = 0; Index < NumNetModes; ++Index)
	{
		Out.Entries[Index] = NetModes[Index];
	}
}

FTracingProvider::FNetModeEntry* FTracingProvider::FindNetModeLocked(const int32 InstanceId) const
{
	const TArrayView<FNetModeEntry> Stored(const_cast<FNetModeEntry*>(NetModes), NumNetModes);
	return Stored.FindByPredicate([InstanceId](const FNetModeEntry& Entry) { return Entry.InstanceId == InstanceId; });
}

bool FTracingProvider::SetPlayInEditorNetMode(const int32 InstanceId, const FAnsiStringView NetMode)
{
	bool bFull = false;
	if (InstanceId >= 0)
	{
		// A leaf lock: nothing is called and nothing logged under it.
		UE::TUniqueLock Lock(NetModeLock);
		FNetModeEntry* Entry = FindNetModeLocked(InstanceId);
		if (!Entry && NumNetModes < MaxNetModes)
		{
			Entry = &NetModes[NumNetModes++];
			Entry->InstanceId = InstanceId;
		}
		bFull = Entry == nullptr;
		if (Entry)
		{
			Entry->Name.Len = FMath::Min(NetMode.Len(), FTracingNetModeName::MaxBytes);
			FMemory::Memcpy(Entry->Name.Text, NetMode.GetData(), Entry->Name.Len);
			return true;
		}
	}
	UE_ONLINE_TRACE_PROVIDER_LOGFMT(Warning, "net_mode_not_stored", "Reason=[{reason}], InstanceId=[{instance_id}], MaxInstances=[{max_instances}]",
		bFull ? "TableFull" : "NegativeInstance", InstanceId, MaxNetModes);
	return false;
}

int16 FTracingProvider::GetStartPlayInEditorId(const FSpanContext& Parent) const
{
	if (Parent.IsValid() && !Parent.IsRemote())
	{
		return Parent.GetPlayInEditorId();
	}
	// Only the game thread runs an instance's code.
	if (!Config.bReadPlayInEditorId || !Config.GetPlayInEditorId || !IsInGameThread())
	{
		return -1;
	}
	const int32 Instance = Config.GetPlayInEditorId();
	return Instance >= 0 && Instance <= TNumericLimits<int16>::Max() ? static_cast<int16>(Instance) : -1;
}

bool FTracingProvider::PublishSchema(const FTracingSchema& Schema)
{
	if (!Redactor->PublishSchema(Schema))
	{
		return false;
	}
	// A reader in between gets the Resource of the moment before the schema, as an earlier call would.
	PublishSinkResources();
	return true;
}

uint64 FTracingProvider::GetNumDroppedSpans() const
{
	return GetCounterTotals().Get(ETracingCounter::PoolFull);
}

uint64 FTracingProvider::GetNumCapRefusals() const
{
	const FTracingCounterTotals Totals = GetCounterTotals();
	return Totals.Get(ETracingCounter::SampledRootsCap) + Totals.Get(ETracingCounter::RemoteSampledCap);
}

uint64 FTracingProvider::GetNumKeepRefusals() const
{
	return GetCounterTotals().Get(ETracingCounter::KeepRefused);
}

uint64 FTracingProvider::GetNumQuotaDrops() const
{
	const FTracingCounterTotals Totals = GetCounterTotals();
	return Totals.Get(ETracingCounter::Quota) + Totals.Get(ETracingCounter::Reserve);
}

FTracingCounterTotals FTracingProvider::GetCounterTotals() const
{
	return Pool->GetCounters().Sum();
}

TArray<FTracingScopeCounts> FTracingProvider::GetScopeCounts() const
{
	const FTracingCounters& Counters = Pool->GetCounters();
	TArray<FTracingScopeCounts> Counts;
	Counts.SetNum(Counters.GetNumScopeIds());
	TArray<FScopeNameId> IdsById;
	IdsById.SetNum(Counters.GetNumScopeIds());
	Counts.SetNum(Counters.GatherScopeCounts(Counts, IdsById, *Config.Registry));
	return Counts;
}

SIZE_T FTracingProvider::GetStatsBytes() const
{
	return Visibility->GetBytes();
}

SIZE_T FTracingProvider::GetRedactorBytes() const
{
	return Redactor->GetTableBytes();
}

SIZE_T FTracingProvider::GetCounterBytes() const
{
	return Pool->GetCounters().GetBytes();
}

uint32 FTracingProvider::GetNumLiveSpans() const
{
	return Pool->GetNumLiveSpans();
}

uint32 FTracingProvider::GetNumPendingSpans() const
{
	return Pool->GetNumPendingSpans();
}

int32 FTracingProvider::Pump()
{
	return Pool->Pump();
}

bool FTracingProvider::TryPump(const double MaxWaitSeconds)
{
	int32 NumDrained = 0;
	return Pool->TryPump(MaxWaitSeconds, NumDrained);
}

SIZE_T FTracingProvider::GetPoolBytes() const
{
	return Pool->GetAllocatedBytes();
}

SIZE_T FTracingProvider::GetCappedBytes() const
{
	return Pool->GetFixedBytes() + GetRingBytes() + GetLogExporterBytes();
}

SIZE_T FTracingProvider::GetCappedBytes(const FTracingBootConfig& Boot, const bool bLogExport)
{
	// The no-id value included.
	const int32 NumScopeIds = Boot.Registry.ScopeNames.MaxEntries + 1;
	const SIZE_T ExporterBytes = bLogExport ? FTracingLogExporter::GetBytes(Boot, NumScopeIds) : 0;
	return FSpanPool::GetFixedBytes(Boot) + FTracingReplayRing::GetBytes(Boot) + ExporterBytes;
}

SIZE_T FTracingProvider::GetLogExporterBytes() const
{
	return LogExporter ? LogExporter->GetBytes() : 0;
}

SIZE_T FTracingProvider::GetRingBytes() const
{
	return Ring ? Ring->GetBytes() : 0;
}

#if !UE_BUILD_SHIPPING
FString FTracingProvider::DescribeSlot(const uint32 SlotIndex) const
{
	return Pool->DescribeSlot(SlotIndex);
}
#endif

FTraceId FTracingProvider::MakeTraceId(FStartDraws& Draws)
{
	uint8 TraceBytes[FTraceId::NumBytes];
	WriteIdBytes(Draws.NextBits(), TraceBytes);
	WriteIdBytes(Draws.NextBits(), TraceBytes + 8);
	return FTraceId(TraceBytes);
}

FSpanId FTracingProvider::MakeSpanId(const FSpanContext& Parent, FStartDraws& Draws)
{
	FSpanId SpanId;
	do
	{
		uint8 SpanBytes[FSpanId::NumBytes];
		WriteIdBytes(Draws.NextBits(), SpanBytes);
		SpanId = FSpanId(SpanBytes);
	}
	while (SpanId == Parent.GetSpanId());
	return SpanId;
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_PROVIDER_LOGFMT
