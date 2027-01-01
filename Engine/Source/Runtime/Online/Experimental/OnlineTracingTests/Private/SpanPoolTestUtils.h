// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "HAL/Runnable.h"
#include "HAL/RunnableThread.h"
#include "Misc/Optional.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TracingDecisionState.h"
#include "Online/Trace/TracingDrainer.h"
#include "Online/Trace/TracingLogExporter.h"
#include "Online/Trace/TracingRedactor.h"
#include "Online/Trace/TracingReplayRing.h"
#include "Online/Trace/TracingProvider.h"
#include "Templates/Function.h"
#include "Templates/UniquePtr.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingSampling.h"
#include "Online/Trace/TracingSharedWrites.h"
#include "Online/Trace/TracingVisibility.h"
#include "SpanTestUtils.h"
#include "TestHarness.h"

#include <atomic>

namespace UE::Online::Trace
{

namespace TestUtils
{
	/** Samples every trace or none, and keeps the trace ids it was asked about; start spans from one thread only. */
	struct FFixedSampler final : ITracingSampler
	{
		explicit FFixedSampler(const bool bInSample)
			: bSample(bInSample)
		{
		}

		virtual bool IsSampled(const FTraceId& TraceId) const override
		{
			Asked.Add(TraceId);
			return bSample;
		}

		bool bSample;
		mutable TArray<FTraceId> Asked;
	};

	/** A clock the test moves: one cycle a microsecond, its wall time moving with it. */
	struct FSettableClock final : ITracingClock
	{
		virtual uint64 GetCycles() const override
		{
			return Cycles;
		}

		virtual double GetSecondsPerCycle() const override
		{
			return 1e-6;
		}

		virtual int64 GetUnixNanoseconds() const override
		{
			return bWallFails ? -1 : 1700000000000000000ll + static_cast<int64>(Cycles) * 1000;
		}

		void AdvanceSeconds(const double Seconds)
		{
			Cycles += static_cast<uint64>(Seconds * 1e6);
		}

		/** Atomic: a test may move it from one thread while another reads it, ordered by the test's own handshake. */
		std::atomic<uint64> Cycles = 5000000;
		/** Set, a wall read fails as the platform's does. */
		bool bWallFails = false;
	};
}

/** Reaches the pool an OnlineTracing provider records into. */
struct FTracingProviderTestAccess
{
	static FSpanPool& GetPool(FTracingProvider& Provider)
	{
		return *Provider.Pool;
	}

	static const FSpanPool& GetPool(const FTracingProvider& Provider)
	{
		return *Provider.Pool;
	}

	/** Drains the provider's pool, as only tests and the module's drainer may. */
	static int32 Pump(FTracingProvider& Provider)
	{
		return Provider.Pump();
	}

	/** The provider's own fork handlers, as the installer runs them before a fork and in the child. */
	static void PrepareForFork(FTracingProvider& Provider)
	{
		Provider.PrepareForFork();
	}

	static void HandleForkedChild(FTracingProvider& Provider, const uint16 ChildIndex)
	{
		Provider.HandleForkedChild(ChildIndex);
	}

	static void HandleForkedChild(FTracingProvider& Provider, const uint16 ChildIndex, const ETracingForkedChild ForkedChild)
	{
		Provider.HandleForkedChild(ChildIndex, ForkedChild);
	}

	/** On, what the child is comes from the process, as outside tests. */
	static void SetDetectForkedChild(FTracingProvider& Provider, const bool bDetect)
	{
		Provider.bDetectForkedChild = bDetect;
	}

	/** As if the fork had been prepared in the process ProcessId. */
	static void SetPreForkProcessId(FTracingProvider& Provider, const uint32 ProcessId)
	{
		Provider.PreForkProcessId = ProcessId;
	}

	/** As if the fork had been prepared with -WaitAndForkSkipFork. */
	static void SetPreForkSkipsFork(FTracingProvider& Provider, const bool bSkipsFork)
	{
		Provider.bPreForkSkipsFork = bSkipsFork;
	}

	static ETracingForkedChild GetForkedChild(const FTracingProvider& Provider)
	{
		return Provider.GetForkedChild();
	}

	/** Drains at most MaxSpans of the provider's ended spans, as the drainer does each drain. */
	static int32 Pump(FTracingProvider& Provider, const int32 MaxSpans)
	{
		return Provider.Pool->Pump(MaxSpans);
	}

	/** The provider's redactor, which a test sink applies one sink's dispositions with. */
	static FTracingRedactor& GetRedactor(FTracingProvider& Provider)
	{
		return *Provider.Redactor;
	}

	/** The merged Resource, which only the provider and the installer read; sinks read GetResource(Sink). */
	static const FTracingResource* GetEffectiveResource(const FTracingProvider& Provider)
	{
		return Provider.GetEffectiveResource();
	}

	/** Publishes a fallback Resource, as the installer does at install. */
	static void PublishFallbackResource(FTracingProvider& Provider, const FString& ServiceName, const FString& EngineVersion)
	{
		Provider.PublishFallbackResource(ServiceName, EngineVersion);
	}

	/** Merges a project's Resource, as SetTracingResource does through the installer. */
	static bool SetProjectResource(FTracingProvider& Provider, const FTracingResource& Project, const bool bDedicatedServer)
	{
		return Provider.SetProjectResource(Project, bDedicatedServer);
	}

	/** Publishes a schema, as RegisterTracingSchema does through the installer. */
	static bool PublishSchema(FTracingProvider& Provider, const FTracingSchema& Schema)
	{
		return Provider.PublishSchema(Schema);
	}

	/** Sets what a failure replay runs once it holds the busy flag; null for nothing. */
	static void SetReplayHook(FTracingProvider& Provider, TFunction<void()>&& Hook)
	{
		Provider.ReplayHook = MoveTemp(Hook);
	}

	/** Sets what a forked child's handler runs between the new epoch and the ring's clear; null for nothing. */
	static void SetForkChildHook(FTracingProvider& Provider, TFunction<void()>&& Hook)
	{
		Provider.ForkChildHook = MoveTemp(Hook);
	}

	/** The log exporter, or null when the provider made none. */
	static FTracingLogExporter* GetLogExporter(FTracingProvider& Provider)
	{
		return Provider.LogExporter.Get();
	}

	/** Failure replay's ring, or null when the provider made none. */
	static FTracingReplayRing* GetRing(FTracingProvider& Provider)
	{
		return Provider.Ring.Get();
	}

	/** What the drain does with the counters after each drain: stats, summaries and first-drop Warnings. */
	static FTracingVisibility& GetVisibility(FTracingProvider& Provider)
	{
		return *Provider.Visibility;
	}

	static FTracingDecisionState& GetDecisionState(FTracingProvider& Provider)
	{
		return *Provider.DecisionState;
	}

	/** Where the provider's counter blocks start, and its pool pointer, which every start reads. */
	static const void* GetCounterBlocks(const FTracingProvider& Provider)
	{
		return Provider.Pool->GetCounters().GetBlocksAddress();
	}

	static const void* GetPoolPointer(const FTracingProvider& Provider)
	{
		return &Provider.Pool;
	}

	/** The open stats window's peak of held slots. */
	static uint64 GetWindowPeak(const FTracingProvider& Provider)
	{
		return Provider.Visibility->GetWindowPeak();
	}

	static FTracingDrainer& GetDrainer(FTracingProvider& Provider)
	{
		return *Provider.Drainer;
	}

	/** Starts the provider's drainer on a thread of its own, or with none, so the test's thread ticks it. */
	static void StartDrainer(FTracingProvider& Provider, const bool bOwnThread)
	{
		Provider.StartDrainer([bOwnThread](FRunnable& Runnable, bool& bOutCallerTicks) -> FRunnableThread*
		{
			bOutCallerTicks = !bOwnThread;
			return bOwnThread ? FRunnableThread::Create(&Runnable, TEXT("OnlineTracingTestDrainer")) : nullptr;
		});
	}

	static void StopDrainer(FTracingProvider& Provider)
	{
		Provider.StopDrainer();
	}

	/** Replaces the clock the provider's drain reads, which must outlive the provider, as its config would. */
	static void SetClock(FTracingProvider& Provider, ITracingClock& Clock)
	{
		Provider.Pool->SetClock(Clock);
	}

	static void NoteEnteredBackground(FTracingProvider& Provider)
	{
		Provider.NoteEnteredBackground();
	}

	static void NoteEnteredForeground(FTracingProvider& Provider)
	{
		Provider.NoteEnteredForeground();
	}

	/** Asks for a summary, as the installer's handlers do; with bWake false only the next drain publishes it. */
	static void RequestStatsSummary(FTracingProvider& Provider, const ETracingStatsReason Reason, const bool bWake)
	{
		Provider.RequestStatsSummary(Reason, bWake ? FTracingProvider::ESummaryDrain::WakeDrainer : FTracingProvider::ESummaryDrain::NextDrain);
	}
};

/**
 * Reads where the decision state keeps what starts read and what refusals and drains write, and sets a stored answer.
 */
struct FTracingDecisionStateTestAccess
{
	using EFailureWatch = FTracingDecisionState::EFailureWatch;

	/** The fields every start that consults the state reads, and only construction writes. */
	static TArray<const void*> GetReadFields(const FTracingDecisionState& State)
	{
		return { &State.KeepThreshold, &State.FailureWatchScopes, &State.bHasQuotas, &State.ScopeStates, &State.NumScopeStates };
	}

	/** The fields drains write. */
	static TArray<const void*> GetWrittenFields(const FTracingDecisionState& State)
	{
		return { &State.bReserveOnlyAtLastDrain };
	}

	/** Whether the scope with ScopeId is on the failure watch, as its scope state has it: unset while unresolved. */
	static TOptional<bool> GetFailureWatch(const FTracingDecisionState& State, const FScopeNameId ScopeId)
	{
		return State.GetResolvedFailureWatch(ScopeId);
	}

	/** Replaces the stored answer, which a start then reads instead of the scope's name. */
	static void SetFailureWatch(const FTracingDecisionState& State, const FScopeNameId ScopeId, const EFailureWatch Answer)
	{
		REQUIRE(State.ScopeStates);
		REQUIRE(static_cast<int32>(ScopeId.GetValue()) < State.NumScopeStates);
		State.ScopeStates[ScopeId.GetValue()].FailureWatch.store(Answer);
	}

	static int32 GetNumQuotas(const FTracingDecisionState& State)
	{
		return State.ScopeQuotas.Num();
	}
};

/** Reads the drainer's counts, and ticks a drainer that has no thread. */
struct FTracingDrainerTestAccess
{
	static int32 GetNumWakesInFlight(const FTracingDrainer& Drainer)
	{
		return Drainer.NumWakesInFlight.load();
	}

	static bool IsTakingWakes(const FTracingDrainer& Drainer)
	{
		return Drainer.bTakingWakes.load();
	}

	static bool IsSignalRegistered(const FTracingDrainer& Drainer)
	{
		return Drainer.Signal.IsRegistered();
	}

	static uint64 GetNumTimersArmed(const FTracingDrainer& Drainer)
	{
		return Drainer.NumTimersArmed.load();
	}

	static uint64 GetNumDrains(const FTracingDrainer& Drainer)
	{
		return Drainer.NumDrains.load();
	}

	/** One drain, as the loop runs it, on the ticking thread. */
	static void Drain(FTracingDrainer& Drainer)
	{
		Drainer.Drain();
	}

	static bool IsDrainingAtOnce(const FTracingDrainer& Drainer)
	{
		return Drainer.bDrainAtOnce;
	}

	static void SetWakeInFlightHook(FTracingDrainer& Drainer, TFunction<void()>&& Hook)
	{
		Drainer.WakeInFlightHook = MoveTemp(Hook);
	}

	static void SetShutdownCompleteHook(FTracingDrainer& Drainer, TFunction<void()>&& Hook)
	{
		Drainer.ShutdownCompleteHook = MoveTemp(Hook);
	}

	/** How long a stop waits for wakes in flight, then for an own-thread loop's shutdown; a test need not wait 10 s. */
	static void SetStopWaitSeconds(FTracingDrainer& Drainer, const double Seconds)
	{
		Drainer.StopWaitSeconds = Seconds;
	}

	/** Whether a stop timed out and left the loop running. */
	static bool IsAbandoned(const FTracingDrainer& Drainer)
	{
		return Drainer.IsAbandoned();
	}

	/** Whether the last loop has completed the shutdown a stop asked for. */
	static bool HasLoopShutDown(const FTracingDrainer& Drainer)
	{
		return Drainer.ShutdownComplete.IsNotified();
	}
};

/** Reads the span pool's lists, which only tests do, while no other thread changes them. */
struct FSpanPoolTestAccess
{
	/** Whether a suspend ended that no drain has taken. */
	static bool HasEndedSuspendToTake(const FSpanPool& Pool)
	{
		return Pool.bReturnedToForeground.load();
	}

	/** Whether some thread holds the suspend hand-off lock: a TryLock, released at once when it succeeds. */
	static bool IsSuspendHandOffLockHeld(FSpanPool& Pool)
	{
		if (Pool.SuspendHandOffLock.TryLock())
		{
			Pool.SuspendHandOffLock.Unlock();
			return false;
		}
		return true;
	}

	static const void* GetFreeHead(const FSpanPool& Pool)
	{
		return &Pool.FreeHead;
	}

	static const void* GetExportHead(const FSpanPool& Pool)
	{
		return &Pool.ExportHead;
	}

	/** The member after the export head. */
	static const void* GetAfterExportHead(const FSpanPool& Pool)
	{
		return &Pool.WakeHook;
	}

	/** The slot's record, as the pool lays it out. */
	static const FSpanRecord& GetRecord(const FSpanPool& Pool, const uint32 SlotIndex)
	{
		return Pool.GetRecord(SlotIndex);
	}

	/** Gives a free slot Generation, as that many frees would. */
	static void SetFreeGeneration(FSpanPool& Pool, const uint32 SlotIndex, const uint64 Generation)
	{
		FSpanRecord& Record = Pool.GetMutableRecord(SlotIndex);
		check(FSpanRecord::GetState(Record.StateWord.load()) == ESpanSlotState::Free);
		Record.StateWord.store(FSpanRecord::PackState(Generation, ESpanSlotState::Free));
	}

	/** The slot's attribute storage, its events and its value bytes, as raw memory, for tests that read freed slots. */
	static const void* GetSlotAttributes(const FSpanPool& Pool, const uint32 SlotIndex)
	{
		return Pool.GetAttributes(SlotIndex);
	}

	static const void* GetSlotEvents(const FSpanPool& Pool, const uint32 SlotIndex)
	{
		return Pool.GetEvents(SlotIndex);
	}

	static const void* GetSlotValues(const FSpanPool& Pool, const uint32 SlotIndex)
	{
		return Pool.GetValues(SlotIndex);
	}

	/** The drain's reused snapshots. */
	static TConstArrayView<FSpanSnapshot> GetSnapshots(const FSpanPool& Pool)
	{
		return Pool.Snapshots;
	}

	/** The drain's redacted copies for one sink kind. */
	static TConstArrayView<FSpanSnapshot> GetSinkCopies(const FSpanPool& Pool, const ETracingSink Kind)
	{
		return Pool.SinkCopies[static_cast<int32>(Kind)];
	}

	/** Pushes a slot onto the export list as End() does, to break the list's invariant on purpose. */
	static void PushExport(FSpanPool& Pool, const uint32 SlotIndex)
	{
		Pool.PushExport(SlotIndex);
	}

	/** Sets a slot's link, to corrupt a list on purpose. */
	static void SetNext(FSpanPool& Pool, const uint32 SlotIndex, const uint32 Next)
	{
		Pool.GetMutableRecord(SlotIndex).Next.store(Next);
	}

	/** The free list's tag, which every change bumps. */
	static uint64 GetFreeTag(const FSpanPool& Pool)
	{
		return Pool.FreeHead.load() >> FSpanPool::FreeHeadIndexBits;
	}

	/** Sets the free list's tag, keeping its first slot, while no other thread uses the pool. */
	static void SetFreeTag(FSpanPool& Pool, const uint64 Tag)
	{
		Pool.FreeHead.store((Tag << FSpanPool::FreeHeadIndexBits) | (Pool.FreeHead.load() & FSpanPool::FreeHeadNoSlot));
	}

	/** The free list's slots, first to be claimed first; at most one more than there are slots, so a cycle shows. */
	static TArray<uint32> GetFreeList(const FSpanPool& Pool)
	{
		const uint32 First = static_cast<uint32>(Pool.FreeHead.load() & FSpanPool::FreeHeadNoSlot);
		return Walk(Pool, First == FSpanPool::FreeHeadNoSlot ? FSpanRecord::NoSlot : First);
	}

	/** The export list's slots, the last to end first; at most one more than there are slots, so a cycle shows. */
	static TArray<uint32> GetExportList(const FSpanPool& Pool)
	{
		return Walk(Pool, Pool.ExportHead.load());
	}

private:
	static TArray<uint32> Walk(const FSpanPool& Pool, uint32 Index)
	{
		TArray<uint32> Slots;
		while (Index != FSpanRecord::NoSlot && Index < Pool.GetNumSlots() && static_cast<uint32>(Slots.Num()) <= Pool.GetNumSlots())
		{
			Slots.Add(Index);
			Index = Pool.GetRecord(Index).Next.load();
		}
		// The list ends, or is a cycle the bound shows; a link past the slots would cut it short unseen.
		CHECK((Index == FSpanRecord::NoSlot || static_cast<uint32>(Slots.Num()) > Pool.GetNumSlots()));
		return Slots;
	}
};

namespace TestUtils
{

/** Turns counting on for every thread: make it while no other thread runs tracing. */
class FScopedSharedWriteCount
{
public:
	FScopedSharedWriteCount()
	{
		FTracingSharedWrites::Reset();
		GTracingCountSharedWrites = true;
	}

	~FScopedSharedWriteCount()
	{
		GTracingCountSharedWrites = false;
	}

	FScopedSharedWriteCount(const FScopedSharedWriteCount&) = delete;
	FScopedSharedWriteCount& operator=(const FScopedSharedWriteCount&) = delete;
};

/** The slots a pool test's provider has unless the test asks for another number. */
inline constexpr int32 DefaultPoolTestSlots = 16;

/** Fails with Message if a span is still live or pending: a live span's handle would reach freed memory. */
inline void DrainAndCheckEmpty(FTracingProvider& Provider, const char* const Message)
{
	FTracingProviderTestAccess::Pump(Provider);
	if (Provider.GetNumLiveSpans() != 0 || Provider.GetNumPendingSpans() != 0)
	{
		FAIL_CHECK(Message);
	}
}

/** Default caps but MaxLiveSpans, the volume caps at their tops, and the test scope enabled. */
inline FTracingProviderConfig MakePoolProviderConfig(FTraceNameRegistry& Registry, const int32 MaxLiveSpans)
{
	FTracingProviderConfig Config;
	Config.Boot.MaxLiveSpans = MaxLiveSpans;
	// Tests start roots in bursts far past the production caps: a test of the caps sets its own.
	Config.Boot.MaxSampledRootsPerSecond = FTracingBootConfig::SampledPerSecondRange.Max;
	Config.Boot.MaxRemoteSampledSpansPerSecond = FTracingBootConfig::SampledPerSecondRange.Max;
	Config.EnabledScopes = { TEXT("OnlineTracing.Test") };
	// No module sink unless a test asks for one, so a test's own sinks are the pool's only ones.
	Config.Boot.ReplayBufferBytes = 0;
	Config.bLogExport = false;
	Config.Registry = &Registry;
	return Config;
}

/**
 * Declare it after the sink and the provider fixture, so a failing REQUIRE unwinds it first and no last drain reaches
 * a destroyed sink. A test that holds a sink in a wait declares the release after it.
 */
class FScopedSnapshotSink
{
public:
	FScopedSnapshotSink(FSpanPool& InPool, ISpanSnapshotSink& InSink)
		: Pool(InPool)
		, Sink(InSink)
	{
		Pool.AddSnapshotSink(Sink);
	}

	~FScopedSnapshotSink()
	{
		Pool.RemoveSnapshotSink(Sink);
	}

	FScopedSnapshotSink(const FScopedSnapshotSink&) = delete;
	FScopedSnapshotSink& operator=(const FScopedSnapshotSink&) = delete;

private:
	FSpanPool& Pool;
	ISpanSnapshotSink& Sink;
};

/**
 * A provider with its own config and registry, restoring the one before when done. It drains, then fails the test if a
 * span is still live. Create and destroy it while no other thread starts spans.
 */
class FScopedPoolProvider
{
public:
	/** The default caps but MaxLiveSpans, with the test scope enabled. */
	explicit FScopedPoolProvider(const int32 MaxLiveSpans = DefaultPoolTestSlots)
		: FScopedPoolProvider([MaxLiveSpans](FTracingProviderConfig& Config) { Config.Boot.MaxLiveSpans = MaxLiveSpans; })
	{
	}

	/** The default caps with the test scope enabled, as Edit changes them. */
	explicit FScopedPoolProvider(const TFunctionRef<void(FTracingProviderConfig&)> Edit)
		: Previous(SetTraceProvider(nullptr))
	{
		Remake(Edit);
	}

	/** A schema with no overrides lets sinks see every value their kind keeps; deny-all lets them see none. */
	enum class ESchema : uint8
	{
		NoOverrides,
		None,
	};

	/** As Edit changes the config, with InSchema. */
	FScopedPoolProvider(const ESchema InSchema, const TFunctionRef<void(FTracingProviderConfig&)> Edit)
		: Previous(SetTraceProvider(nullptr))
	{
		Schema = InSchema;
		Remake(Edit);
	}

	/** As above, with a registry made with RegistryCaps. */
	FScopedPoolProvider(const FTraceNameRegistryConfig& RegistryCaps, const TFunctionRef<void(FTracingProviderConfig&)> Edit)
		: Previous(SetTraceProvider(nullptr))
	{
		const bool bConfigured = Registry.Configure(RegistryCaps);
		REQUIRE(bConfigured);
		Remake(Edit);
	}

	~FScopedPoolProvider()
	{
		Free();
		SetTraceProvider(Previous);
	}

	FScopedPoolProvider(const FScopedPoolProvider&) = delete;
	FScopedPoolProvider& operator=(const FScopedPoolProvider&) = delete;

	/** Frees the provider, which must have no live span, and installs a new one with the config Edit makes. */
	void Remake(const TFunctionRef<void(FTracingProviderConfig&)> Edit)
	{
		Free();
		FTracingProviderConfig Config = MakePoolProviderConfig(Registry.Get(), DefaultPoolTestSlots);
		Edit(Config);
		Provider = MakeUnique<FTracingProvider>(MoveTemp(Config));
		if (Schema == ESchema::NoOverrides)
		{
			const bool bPublished = FTracingProviderTestAccess::PublishSchema(*Provider, FTracingSchema());
			REQUIRE(bPublished);
		}
		SetTraceProvider(Provider.Get());
	}

	FTracingProvider& Get()
	{
		return *Provider;
	}

	FSpanPool& GetPool()
	{
		return FTracingProviderTestAccess::GetPool(*Provider);
	}

	FTraceNameRegistry& GetRegistry()
	{
		return Registry.Get();
	}

	/** Drains the provider's pool to its sinks, and returns how many spans it drained. */
	int32 Pump()
	{
		return FTracingProviderTestAccess::Pump(*Provider);
	}

	/** A copy of the slot that holds the span with Context's ids, ended or not; unset when no slot holds it. */
	TOptional<FSpanSnapshot> FindSlot(const FSpanContext& Context)
	{
		const FSpanPool& Pool = GetPool();
		for (uint32 Index = 0; Index < Pool.GetNumSlots(); ++Index)
		{
			FSpanSnapshot Snapshot;
			if (Pool.CopySlot(Index, Snapshot) && Snapshot.State != ESpanSlotState::Free
				&& Snapshot.TraceId == Context.GetTraceId() && Snapshot.SpanId == Context.GetSpanId())
			{
				return Snapshot;
			}
		}
		return {};
	}

	/** A copy of the slot that holds the span with Context's ids, which the test requires. */
	FSpanSnapshot RequireSlot(const FSpanContext& Context)
	{
		TOptional<FSpanSnapshot> Slot = FindSlot(Context);
		REQUIRE(Slot.IsSet());
		return MoveTemp(*Slot);
	}

private:
	ESchema Schema = ESchema::NoOverrides;
	void Free()
	{
		if (!Provider)
		{
			return;
		}
		DrainAndCheckEmpty(*Provider, "A pool test freed its provider while a span was still live.");
		SetTraceProvider(nullptr);
		Provider.Reset();
	}

	/** Takes the first-drop Warnings pool tests cause; a test that checks them makes its own capture after this one. */
	FScopedWarningCapture FirstDrops{ FirstDropWarningText };
	/** Declared before the provider, so it outlives the provider that interns into it. */
	FTraceNameRegistryHolder Registry;
	TUniquePtr<FTracingProvider> Provider;
	ITraceProvider* const Previous;
};

} // TestUtils

} // UE::Online::Trace
