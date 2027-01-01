// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Containers/Array.h"
#include "Containers/UnrealString.h"
#include "CoreGlobals.h"
#include "CoreTypes.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/Timespan.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingReplay.h"
#include "Online/Trace/TracingSchema.h"
#include "Online/Trace/TracingStats.h"
#include "Templates/Function.h"
#include "Templates/UniquePtr.h"

#include <atomic>

class FRunnable;
class FRunnableThread;

namespace UE::Online::Trace
{

class FSpanPool;
class FTraceNameRegistry;
class FTracingCounterBlock;
class FTracingDecisionState;
class FTracingDrainer;
class FTracingInstaller;
class FTracingLogExporter;
class FTracingRedactor;
class FTracingReplayRing;
class FTracingResource;
class FTracingVisibility;
class ITracingClock;
class ITracingRandom;
class ITracingSampler;

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingProviderTestAccess;
#endif

/** What a forked child is to the parent's spans and counts. */
enum class ETracingForkedChild : uint8
{
	/**
	 * Other processes may hold the same copy: the parent after a fork, or each process restored from one snapshot with
	 * -WaitAndForkSkipFork. The child leaves the parent's spans behind.
	 */
	CopyOfParent,
	/** The parent's process goes on as the child, as in the engine's fake forking. The child keeps them. */
	ContinuesParent,
};

/** A scope's quota of pool slots, ended spans included. */
struct FTracingScopeQuota
{
	/** By name, ignoring case. A later scope spelled otherwise needs its own id, which a full partition refuses. */
	FString Scope;
	/** 0 or less sets no quota. */
	int32 MaxLiveSpans = 0;
};

/** What the OnlineTracing provider is made with. */
struct FTracingProviderConfig
{
	/** Kept clamped to their ranges. */
	FTracingBootConfig Boot;

	/** By name, ignoring case. */
	TArray<FString> EnabledScopes;

	/** Roots in these scopes record unsampled when the sampler says no, so a failed trace can be kept. */
	TArray<FString> FailureWatchScopes;

	/** Checked at each drain, so a scope can overshoot by what it starts between two drains. */
	TArray<FTracingScopeQuota> ScopeQuotas;

	/** Free slots only failure-watch scopes may take, published at each drain; 0 for none. */
	int32 FailureWatchReserve = 0;

	/** Must outlive the provider; the process-wide registry when null. */
	FTraceNameRegistry* Registry = nullptr;

	/** The drainer's wait after a wake, so spans ending meanwhile drain together. */
	FTimespan DrainInterval = FTimespan::FromMilliseconds(100);

	/** The most spans one drain takes; the rest drain at once in the next. */
	int32 DrainBudget = 256;

	/** Percent of the pool past which a drain frees its oldest unsampled, unkept spans unseen; 0 turns it off. */
	int32 BacklogPercent = 50;

	/** Closed by the first drain at or after its end, so an idle process publishes nothing; 0 turns windows off. */
	FTimespan StatsInterval = FTimespan::FromSeconds(60);

	/** Must outlive the provider; the platform clock when null. */
	ITracingClock* Clock = nullptr;

	/** Must outlive the provider; when null, the trace-id sampler at the boot SampleRate. */
	ITracingSampler* Sampler = nullptr;

	/** Must outlive the provider; each thread's own generator when null. */
	ITracingRandom* Random = nullptr;

	/** Whether the provider makes the log exporter, which writes subscribed scopes' spans at Verbose. */
	bool bLogExport = UE_BUILD_SHIPPING == 0;

	/** Exported besides the failure-watch scopes; by name, ignoring case. */
	TArray<FString> LogExportScopes;

	/** A config field rather than a build check, so tests cover both builds. */
	bool bDropPiiFromLog = UE_BUILD_SHIPPING != 0;

	/** Whether a start with no local parent reads its play-in-editor instance; a field so tests cover it. */
	bool bReadPlayInEditorId = WITH_EDITOR != 0;

	/** Replaceable, so a test changes no Core global. */
	int32 (*GetPlayInEditorId)() = &UE::GetPlayInEditorID;
};

/** A play-in-editor instance's net mode as the integration names it, such as "Client": at most 16 bytes. */
struct FTracingNetModeName
{
	static constexpr int32 MaxBytes = 16;

	ANSICHAR Text[MaxBytes] = {};
	int32 Len = 0;

	FAnsiStringView ToView() const
	{
		return FAnsiStringView(Text, FMath::Clamp(Len, 0, MaxBytes));
	}
};

/**
 * A copy of the play-in-editor net modes, taken once per drain. Resolved at drain time, so a pending span whose
 * instance is reassigned shows the new net mode.
 */
struct FTracingNetModeTable
{
	static constexpr int32 MaxInstances = 16;

	struct FEntry
	{
		int32 InstanceId = -1;
		FTracingNetModeName Name;
	};

	int32 GetNum() const
	{
		return Num;
	}

	bool Find(const int32 InstanceId, FTracingNetModeName& Out) const
	{
		for (int32 Index = 0; Index < Num; ++Index)
		{
			if (Entries[Index].InstanceId == InstanceId)
			{
				Out = Entries[Index].Name;
				return true;
			}
		}
		return false;
	}

private:
	/** Only the provider fills it, so Num never passes MaxInstances. */
	friend class FTracingProvider;

	FEntry Entries[MaxInstances];
	int32 Num = 0;
};

/** A sink's copy of the net mode table for one batch of snapshots, made on its first lookup. */
class FTracingNetModeCache
{
public:
	/** InCopy must outlive the cache. */
	explicit FTracingNetModeCache(const TFunction<void(FTracingNetModeTable&)>& InCopy)
		: Copy(InCopy)
	{
	}

	explicit FTracingNetModeCache(TFunction<void(FTracingNetModeTable&)>&& InCopy) = delete;

	/** False when InstanceId is none or has no net mode. */
	bool Find(const int32 InstanceId, FTracingNetModeName& Out)
	{
		if (InstanceId < 0 || !Copy)
		{
			return false;
		}
		if (!bCopied)
		{
			Copy(Table);
			bCopied = true;
		}
		return Table.Find(InstanceId, Out);
	}

private:
	const TFunction<void(FTracingNetModeTable&)>& Copy;
	FTracingNetModeTable Table;
	bool bCopied = false;
};

/**
 * The provider the OnlineTracing module installs: decides each start, records it in the span pool and drains it to
 * the sinks. Never freed in production once installed.
 */
class FTracingProvider final : public ITraceProvider
{
public:
	ONLINETRACING_API explicit FTracingProvider(FTracingProviderConfig&& InConfig);
	ONLINETRACING_API virtual ~FTracingProvider() override;

	/** True for a scope the config names, while the kill switch is on and until shutdown. */
	virtual bool ShouldEnableScope(const FTraceScope& Scope) const override;

	/** Any thread. A start from code the drain runs, such as a sink, records nothing and counts no drop. */
	virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override;

	int32 GetNumEnabledScopeNames() const
	{
		return Config.EnabledScopes.Num();
	}

	const FTracingBootConfig& GetBootConfig() const
	{
		return Config.Boot;
	}

	/** Spans stop or resume once RefreshTraceScopes re-decides every scope. */
	ONLINETRACING_API void SetTracingEnabled(bool bEnabled);

	bool IsTracingEnabled() const
	{
		return bTracingEnabled.load(std::memory_order_relaxed);
	}

	/** Disables every scope for good, once RefreshTraceScopes re-decides them. */
	void LatchShutdown()
	{
		bShutDown.store(true, std::memory_order_relaxed);
	}

	bool IsShutDown() const
	{
		return bShutDown.load(std::memory_order_relaxed);
	}

	/** Starts decided to record that found no free slot; not the spans the decision drops. */
	ONLINETRACING_API uint64 GetNumDroppedSpans() const;

	/** Both volume caps summed. */
	ONLINETRACING_API uint64 GetNumCapRefusals() const;

	/** Rolls the kept roots' limiter refused to keep. */
	ONLINETRACING_API uint64 GetNumKeepRefusals() const;

	/** Counted before sampling, so a start the sampler would have dropped counts here too. */
	ONLINETRACING_API uint64 GetNumQuotaDrops() const;

	/** Any thread; relaxed reads, so a count may lag a start on another thread. */
	ONLINETRACING_API FTracingCounterTotals GetCounterTotals() const;

	/** Allocates, so never from the drain. */
	ONLINETRACING_API TArray<FTracingScopeCounts> GetScopeCounts() const;

	ONLINETRACING_API SIZE_T GetCounterBytes() const;

	/** Made with the provider, so a publication allocates nothing. */
	ONLINETRACING_API SIZE_T GetStatsBytes() const;

	ONLINETRACING_API SIZE_T GetRedactorBytes() const;

	/** Broadcast by the drainer at each closed window and summary. Bind on any thread. */
	FOnTracingStats& OnStats()
	{
		return StatsDelegate;
	}

	/** A hash of the effective boot settings, the kill switch and the propagation state; not the schema. */
	ONLINETRACING_API uint64 GetFingerprint() const;

	/** Until then every key but OnlineTracing's own Resource keys drops. */
	ONLINETRACING_API bool IsSchemaReady() const;

	/** Empty before a schema is registered. */
	ONLINETRACING_API FString GetSchemaUrl() const;

	/**
	 * The Resource redacted for Sink, rebuilt at each Resource or schema publish; null before the first. Immutable and
	 * never freed in production, so a reader may keep the pointer.
	 */
	ONLINETRACING_API const FTracingResource* GetResource(ETracingSink Sink) const;

	/** Takes the table's leaf lock; sinks call it under the drain lock. */
	ONLINETRACING_API bool FindPlayInEditorNetMode(int32 InstanceId, FTracingNetModeName& Out) const;

	/** Under the table's leaf lock; allocates nothing. */
	ONLINETRACING_API void CopyPlayInEditorNetModes(FTracingNetModeTable& Out) const;

	/**
	 * Writes the matching ended spans, and watched traces' open ones, at Log within MaxBytes, then flushes the log. Any
	 * thread but a draining one (that logs a Warning); a call while another replay or shutdown runs returns at once.
	 * Never from an output device, a log flush or a thread the log's primary thread waits on: it may deadlock.
	 * Allocates on the calling thread.
	 */
	ONLINETRACING_API FTracingReplayResult FlushFailureReplay(const FTracingReplayFilter& Filter, int32 MaxBytes);

	/** A sink, the drain or a stats listener of this provider. */
	ONLINETRACING_API bool IsDrainingThread() const;

	/** Scans every slot. */
	ONLINETRACING_API uint32 GetNumLiveSpans() const;

	/** Ended and not yet drained. Scans every slot. */
	ONLINETRACING_API uint32 GetNumPendingSpans() const;

	ONLINETRACING_API SIZE_T GetPoolBytes() const;

	/**
	 * The pool's, ring's and log exporter's bytes: what counts in the installer's cap. The counters, stats and redactor
	 * tables are reported beside it.
	 */
	ONLINETRACING_API SIZE_T GetCappedBytes() const;

	/** As GetCappedBytes, before a provider is made. */
	ONLINETRACING_API static SIZE_T GetCappedBytes(const FTracingBootConfig& Boot, bool bLogExport);

	/** 0 without a ring. */
	ONLINETRACING_API SIZE_T GetRingBytes() const;

	/** 0 without a log exporter. */
	ONLINETRACING_API SIZE_T GetLogExporterBytes() const;

#if !UE_BUILD_SHIPPING
	/** For debugging. The text holds personal data: never log it or send it anywhere. */
	ONLINETRACING_API FString DescribeSlot(uint32 SlotIndex) const;
#endif

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FTracingProviderTestAccess;
#endif
	friend FTracingInstaller;

	/**
	 * On the game thread. MakeThread returning null with bOutCallerTicks set means the caller ticks the drainer;
	 * without it, the drainer does not run and an Error is logged.
	 */
	ONLINETRACING_API void StartDrainer(TFunctionRef<FRunnableThread*(FRunnable& Runnable, bool& bOutCallerTicks)> MakeThread);

	/** On the game thread; each wait bounded. A stop that times out latches shutdown. */
	ONLINETRACING_API void StopDrainer();

	/**
	 * Before a fork, on the game thread: stops the drainer and drains ended spans, waiting a bounded time for the drain
	 * lock. No other thread may run at a
	 * real fork: the child copies the drain lock, the ring's mutex and the replay flag as they were held.
	 */
	void PrepareForFork();

	/**
	 * After LatchShutdown: a replay that starts from now on writes nothing. Takes and keeps replay's busy flag, waiting
	 * at most MaxWaitSeconds for a running one; whether it did.
	 */
	bool ClaimReplayForShutdown(double MaxWaitSeconds);

	/** Latches shutdown when a stop has abandoned the drainer's loop; whether it had. */
	bool LatchShutdownIfDrainerAbandoned();

	/** In a forked child, on the game thread, as what this process is to its parent. */
	void HandleForkedChild(uint16 ChildIndex);

	/**
	 * A child that continues its parent keeps everything but its ids and instance id. A copy of the parent also takes a
	 * new epoch, discarding the parent's spans and replay, a clock re-sync, fresh caps and its own first-drop Warnings.
	 */
	void HandleForkedChild(uint16 ChildIndex, ETracingForkedChild ForkedChild);

	ETracingForkedChild GetForkedChild() const;

	/** Whether a summary's request wakes the drainer, or waits for its next drain. */
	enum class ESummaryDrain : uint8
	{
		WakeDrainer,
		NextDrain,
	};

	/** Any thread; allocates nothing. The drain that publishes it closes the window, empty or not. */
	void RequestStatsSummary(ETracingStatsReason Reason, ESummaryDrain When);

	/** Once: false when a schema is published already. */
	bool PublishSchema(const FTracingSchema& Schema);

	/** The merged Resource, unredacted, so never for a sink; null before one is published. */
	const FTracingResource* GetEffectiveResource() const;

	/** ServiceName, OnlineTracing's sdk keys and a new instance id. At install, on the game thread. */
	void PublishFallbackResource(const FString& ServiceName, const FString& EngineVersion);

	/**
	 * Merges Project over the effective Resource and publishes it, values cut to their keys' caps. A key the registry
	 * or the Resource rules refuse is left out, with a count or a Warning; OnlineTracing's own keys keep their values,
	 * silently. True once published, even when every key was left out. On the game thread.
	 */
	bool SetProjectResource(const FTracingResource& Project, bool bDedicatedServer);

	/** In a forked child: republishes the effective Resource with a new instance id. */
	void RenewInstanceId();

	/** On the game thread. The Resources it replaces stay alive with the provider, for readers that hold them. */
	void PublishResource(TUniquePtr<FTracingResource>&& Resource);

	/** Builds and publishes each sink's Resource from the effective one, with the sink's dispositions now. */
	void PublishSinkResources();

	/** Cut to 16 bytes; false, with a Warning, for a negative instance or a 17th. Game thread; takes the leaf lock. */
	bool SetPlayInEditorNetMode(int32 InstanceId, FAnsiStringView NetMode);

	/** Its local parent's instance, or else the one the config reads. */
	int16 GetStartPlayInEditorId(const FSpanContext& Parent) const;

	/** On the one thread that broadcasts both notes; only notes the time for the drain. */
	void NoteEnteredBackground();
	void NoteEnteredForeground();

	/**
	 * Drains every ended span; how many it drained. Never call it from code the drain runs, such as a sink: that fails
	 * an ensure and does nothing.
	 */
	ONLINETRACING_API int32 Pump();

	/** As Pump, waiting at most MaxWaitSeconds for the drain lock; false, draining nothing, when the wait runs out. */
	ONLINETRACING_API bool TryPump(double MaxWaitSeconds);

	/** Whether scopes may be enabled: the kill switch is on and shutdown has not begun. */
	bool CanStartSpans() const
	{
		return IsTracingEnabled() && !IsShutDown();
	}

	/** A start's ids, rolls and cycles, each fetched once per start. */
	struct FStartDraws;

	/** A start's outcome: sampled implies recorded. */
	enum class ESpanDecision : uint8
	{
		Drop,
		RecordOnly,
		RecordAndSample,
	};

	/**
	 * Before any slot is claimed or lock taken. bOutRetained: whether the trace is kept if it fails. OutTakeId: the take
	 * ReturnToken gives back.
	 */
	ESpanDecision Decide(const FSpanStartRequest& Request, FScopeNameId ScopeId, const FTraceId& TraceId, FStartDraws& Draws, FTracingCounterBlock& Counts, bool& bOutRetained, uint64& OutTakeId);

	/** For a start the pool refused: gives back the token Decide took, if it took one. */
	void ReturnToken(const FSpanContext& Parent, ESpanDecision Decision, bool bRetained, uint64 TakeId);

	/** The sampled bit kept when something other than sampling refuses a span: never an untrusted peer's. */
	static ETraceFlags GetInheritedFlags(const FSpanContext& Parent);

	/** Resolved once per scope id. */
	bool IsFailureWatchScope(const FSpanStartRequest& Request, FScopeNameId ScopeId);

	bool IsTraceSampled(const FTraceId& TraceId) const;

	FTraceId MakeTraceId(FStartDraws& Draws);

	/** Never Parent's span id. */
	FSpanId MakeSpanId(const FSpanContext& Parent, FStartDraws& Draws);

	const FTracingProviderConfig Config;
	std::atomic<bool> bTracingEnabled = true;
	std::atomic<bool> bShutDown = false;
	/** Mixed into every id generator it reseeds; 0 before any fork. */
	std::atomic<uint16> ForkedChildIndex = 0;
	/** The process that prepared the last fork; game thread only. */
	uint32 PreForkProcessId = 0;
	/** Whether the last fork was prepared with -WaitAndForkSkipFork; game thread only. */
	bool bPreForkSkipsFork = false;
	const TUniquePtr<FTracingRedactor> Redactor;
	const TUniquePtr<FSpanPool> Pool;
	const TUniquePtr<FTracingDecisionState> DecisionState;
	/** Null without a replay buffer; removed from the pool's sinks before either goes. */
	const TUniquePtr<FTracingReplayRing> Ring;
	/** Null when the config asks for none. */
	const TUniquePtr<FTracingLogExporter> LogExporter;
	/** Set while a failure replay runs, so a second returns at once. */
	static constexpr uint8 ReplayBusy = 1 << 0;
	/** Set by the installer's shutdown, not by an abandoned drainer, after which replay still writes the ring. */
	static constexpr uint8 ReplayClosed = 1 << 1;
	/** One word for both, so a replay that takes Busy after shutdown's claim sees Closed. */
	std::atomic<uint8> ReplayState = 0;
#if UE_ONLINE_TRACING_TEST_SEAMS
	/** Runs in a replay once it holds the busy flag, so a test can call again while one runs. */
	TFunction<void()> ReplayHook;
	/** Runs in a forked child's handler between the new epoch and the ring's clear, so a test can replay meanwhile. */
	TFunction<void()> ForkChildHook;
	/** Off: a test's child is a copy of the parent, though it runs in the process that prepared the fork. */
	bool bDetectForkedChild = false;
#endif
	FOnTracingStats StatsDelegate;
	/** The window, the summaries, the stats and the first-drop Warnings, run after each drain. */
	const TUniquePtr<FTracingVisibility> Visibility;
	/** Every Resource published, kept alive for readers of the old pointers. Game thread only. */
	TArray<TUniquePtr<FTracingResource>> Resources;
	std::atomic<const FTracingResource*> EffectiveResource = nullptr;
	std::atomic<const FTracingResource*> SinkResources[NumTracingSinks] = {};
	static constexpr int32 MaxNetModes = FTracingNetModeTable::MaxInstances;
	using FNetModeEntry = FTracingNetModeTable::FEntry;
	FNetModeEntry* FindNetModeLocked(int32 InstanceId) const;
	mutable UE::FMutex NetModeLock;
	/** Serializes kill-switch changes with the fingerprint's update; a leaf lock. */
	UE::FMutex KillSwitchLock;
	/** The play-in-editor net modes, under NetModeLock, a leaf lock. */
	FNetModeEntry NetModes[MaxNetModes];
	int32 NumNetModes = 0;
	/** The pre-fork drain's wait for the drain lock, as shutdown's drains wait. */
	static constexpr double PreForkDrainWaitSeconds = 0.1;
	/** Last, so it goes first: an abandoned drain loop, which its destructor waits for, reaches every member above. */
	const TUniquePtr<FTracingDrainer> Drainer;
};

} // UE::Online::Trace
