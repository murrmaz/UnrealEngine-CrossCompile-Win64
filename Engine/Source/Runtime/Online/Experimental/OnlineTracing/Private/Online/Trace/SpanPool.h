// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Async/UniqueLock.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "HAL/PlatformTime.h"
#include "CoreTypes.h"
#include "Misc/AssertionMacros.h"
#include "Misc/EnumClassFlags.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanRecorder.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceTypes.h"
#include "Online/Trace/TracingClock.h"
#include "Online/Trace/TracingCounters.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Online/Trace/TracingSchema.h"
#include "Templates/Function.h"

#include <atomic>
#include <type_traits>

namespace UE::Online::Trace
{

class FTracingRedactor;

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FSpanPoolTestAccess;
#endif

/** Kept in the low 8 bits of the record's state word. */
enum class ESpanSlotState : uint8
{
	/** Holds no span. */
	Free,
	/** Holds a span that takes writes. */
	Building,
	/** Holds a span that has ended and waits to be drained. */
	Ended,
};

/** Bits a recorded span keeps for this process only; never serialized. */
enum class ESpanRecordFlags : uint8
{
	None = 0,
	Recorded = 1 << 0,
	/** Kept past normal eviction. */
	Retained = 1 << 1,
	/** The span's parent came from another process. */
	RemoteParent = 1 << 2,
	/** Its context has ESpanLocalFlags::Watched. */
	Watched = 1 << 3,
	/** Its last error code was not code text, so it has none; the redactor counts the drop. */
	ErrorCodeNotText = 1 << 4,
};
ENUM_CLASS_FLAGS(ESpanRecordFlags);

/** What the drain noticed as it converted a snapshot's times. */
enum class ESpanTimeFlags : uint8
{
	None = 0,
	/**
	 * Raised: the wall clock went backwards, the end's cycles were before the start's, or an older suspend's anchor is
	 * gone.
	 */
	Clamped = 1 << 0,
	/** May straddle a suspend; the snapshot holds a suspended event only when the suspend's time and name are known. */
	Suspended = 1 << 1,
	/** No wall clock read yet: the wall times are 0, and only the cycles say when it ran. */
	NoWallClock = 1 << 2,
};
ENUM_CLASS_FLAGS(ESpanTimeFlags);

/** 0 is unspecified. */
constexpr int32 ToOtlpSpanKind(const ESpanKind Kind)
{
	return static_cast<int32>(Kind) + 1;
}

static_assert(ToOtlpSpanKind(ESpanKind::Internal) == 1 && ToOtlpSpanKind(ESpanKind::Server) == 2 && ToOtlpSpanKind(ESpanKind::Client) == 3
	&& ToOtlpSpanKind(ESpanKind::Producer) == 4 && ToOtlpSpanKind(ESpanKind::Consumer) == 5, "Span kinds follow OTLP's numbering.");

/** One attribute as a slot keeps it. */
struct FSpanAttributeSlot
{
	FAttributeKeyId Key;
	EAttributeType Type = EAttributeType::Bool;
	/** A String's UTF-8 bytes, within its span's value bytes. */
	uint16 ValueOffset = 0;
	uint16 ValueLength = 0;
	/** A Bool or Int64 as its integer, a Double as its bits. */
	uint64 Bits = 0;
};

static_assert(sizeof(FSpanAttributeSlot) == 16);

/** One event as a slot keeps it, with its attributes in its span's event attributes. */
struct FSpanEventSlot
{
	uint64 Cycles = 0;
	FEventNameId Name;
	/** The event's first attribute within its span's event attributes, and how many it has. */
	uint8 FirstAttribute = 0;
	uint8 NumAttributes = 0;
	/** Saturating; its span does not count these. */
	uint16 NumDroppedAttributes = 0;
};

static_assert(sizeof(FSpanEventSlot) == 16);

/** What changes in a slot's record after its span starts, with the state word and the lock: the first cache line. */
struct FSpanRecordHeader
{
	/** A slot index that names no slot, ending a list. */
	static constexpr uint32 NoSlot = 0xFFFFFFFFu;

	/** A record id carries no wider generation, so a slot's generation wraps there. */
	static constexpr uint64 GenerationMask = FSpanRecordId::MaxGeneration;

	static constexpr uint64 PackState(const uint64 Generation, const ESpanSlotState State)
	{
		return ((Generation & GenerationMask) << 8) | static_cast<uint8>(State);
	}

	static constexpr uint64 GetGeneration(const uint64 StateWord)
	{
		return StateWord >> 8;
	}

	static constexpr ESpanSlotState GetState(const uint64 StateWord)
	{
		return static_cast<ESpanSlotState>(StateWord & 0xFF);
	}

	/**
	 * A generation, which a free bumps within GenerationMask, over an 8-bit state; changed under Lock, except Start's
	 * unlocked publish of Building.
	 */
	std::atomic<uint64> StateWord = PackState(1, ESpanSlotState::Free);
	/** NoSlot ends the list. */
	std::atomic<uint32> Next = NoSlot;
	/** Guards the record once the span is published as Building; until then the identity is its claimer's, unlocked. */
	mutable UE::FMutex Lock;
	ESpanStatus Status = ESpanStatus::Unset;
	uint8 NumAttributes = 0;
	uint8 NumEventAttributes = 0;
	uint8 NumEvents = 0;
	uint16 NumValueBytes = 0;
	/** Saturating. */
	uint16 NumDroppedAttributes = 0;
	uint16 NumDroppedEvents = 0;
	uint16 NumTruncatedValues = 0;
	FErrorCodeId ErrorCode;
	uint64 EndCycles = 0;
};

/** Written by the claimer before it publishes the span; unchanged until the drain resets it. */
struct FSpanRecordIdentity
{
	FTraceId TraceId;
	FSpanId SpanId;
	/** Zero at a root. */
	FSpanId ParentSpanId;
	uint64 StartCycles = 0;
	uint32 ProcessEpoch = 0;
	FScopeNameId Scope;
	FSpanNameId Name;
	ESpanKind Kind = ESpanKind::Internal;
	ETraceFlags Flags = ETraceFlags::None;
	ESpanRecordFlags RecordFlags = ESpanRecordFlags::None;
	/** -1 for none. */
	int16 PlayInEditorId = -1;
};

/**
 * After the header when both fit one cache line, else on the next, so header writes never share the identity's line.
 */
struct alignas(sizeof(FSpanRecordHeader) + sizeof(FSpanRecordIdentity) <= PLATFORM_CACHE_LINE_SIZE ? alignof(FSpanRecordIdentity) : PLATFORM_CACHE_LINE_SIZE)
	FSpanRecordIdentityPlacement : FSpanRecordIdentity
{
};

/** Holds a lock and atomics, so it stays where the pool made it. */
struct alignas(PLATFORM_CACHE_LINE_SIZE) FSpanRecord final : FSpanRecordHeader, FSpanRecordIdentityPlacement
{
	/** Whether the identity starts a cache line of its own. */
	static constexpr bool bIdentityOnOwnLine = sizeof(FSpanRecordHeader) + sizeof(FSpanRecordIdentity) > PLATFORM_CACHE_LINE_SIZE;
};

static_assert(sizeof(FSpanRecord) == (FSpanRecord::bIdentityOnOwnLine ? 2 : 1) * PLATFORM_CACHE_LINE_SIZE,
	"A record is one cache line when its header and identity fit one, and two when they do not.");
static_assert(!std::is_copy_constructible_v<FSpanRecord> && !std::is_move_constructible_v<FSpanRecord>,
	"A record holds a lock and atomics, so the pool never relocates one.");
static_assert(std::is_trivially_copyable_v<FTraceId> && std::is_trivially_copyable_v<FSpanId>, "Ids are copied as bytes.");

/** Copied under the record lock into storage reserved before the lock is taken. */
struct FSpanSnapshot
{
	uint32 SlotIndex = 0;
	uint64 Generation = 0;
	ESpanSlotState State = ESpanSlotState::Free;
	FTraceId TraceId;
	FSpanId SpanId;
	FSpanId ParentSpanId;
	ETraceFlags Flags = ETraceFlags::None;
	ESpanRecordFlags RecordFlags = ESpanRecordFlags::None;
	ESpanKind Kind = ESpanKind::Internal;
	ESpanStatus Status = ESpanStatus::Unset;
	FScopeNameId Scope;
	FSpanNameId Name;
	FErrorCodeId ErrorCode;
	uint64 StartCycles = 0;
	uint64 EndCycles = 0;
	uint32 ProcessEpoch = 0;
	uint16 NumDroppedAttributes = 0;
	uint16 NumDroppedEvents = 0;
	uint16 NumTruncatedValues = 0;
	/** Values the drain left out: their key is Sensitive or does not resolve. */
	uint16 NumRemovedValues = 0;
	/** Converted by the drain from the cycles, with one anchor for both. */
	int64 StartUnixNanoseconds = 0;
	int64 EndUnixNanoseconds = 0;
	ESpanTimeFlags TimeFlags = ESpanTimeFlags::None;
	/** -1 for none. */
	int16 PlayInEditorId = -1;
	/** In the order their keys were first written. */
	TArray<FSpanAttributeSlot> Attributes;
	/** Indexed by each event. */
	TArray<FSpanAttributeSlot> EventAttributes;
	/** The drain may add a suspended event after them. */
	TArray<FSpanEventSlot> Events;
	/** Within the span's start and end; filled by the drain only. */
	TArray<int64> EventUnixNanoseconds;
	TArray<uint8> Values;

	/** Empty for a non-String, or one whose bytes are not within this snapshot's. */
	FUtf8StringView GetString(const FSpanAttributeSlot& Attribute) const
	{
		const bool bInRange = Attribute.Type == EAttributeType::String && Attribute.ValueOffset + Attribute.ValueLength <= Values.Num();
		if (!bInRange)
		{
			return FUtf8StringView();
		}
		return FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Values.GetData()) + Attribute.ValueOffset, Attribute.ValueLength);
	}
};

/**
 * Receives drained snapshots already redacted for its sink kind. Called under the drain lock: it may start and end
 * spans, but never pumps or changes the sinks. Snapshots are valid only during the call.
 */
class ISpanSnapshotSink
{
public:
	virtual ~ISpanSnapshotSink() = default;

	/** One out of range receives nothing. */
	virtual ETracingSink GetSink() const = 0;

	virtual void ReceiveSnapshots(TConstArrayView<FSpanSnapshot> Snapshots) = 0;
};

/** Which copy of a slot CopyLocked makes. */
enum class ESnapshotCopy : uint8
{
	/** No Sensitive or unresolved value, and no byte of one. */
	ForSinks,
	/** Counts nothing, since the span is counted when it drains. */
	ForReplay,
#if !UE_BUILD_SHIPPING || UE_ONLINE_TRACING_TEST_SEAMS
	/** Every value, Sensitive ones included: for DescribeSlot and tests, never a sink. */
	ForInspection,
#endif
};

/**
 * The fixed store of span records a provider records into: one allocation, never grown. The recorder its handles
 * call from any thread, taking only the leaf locks ISpanRecorder allows.
 */
class FSpanPool final : public ISpanRecorder
{
public:
	/**
	 * Boot's caps must be in their ranges. InRedactor and InClock must outlive the pool; a null clock is the
	 * platform's.
	 */
	FSpanPool(const FTracingBootConfig& Boot, FTraceNameRegistry& InRegistry, const FTracingRedactor& InRedactor, ITracingClock* InClock = nullptr);
	virtual ~FSpanPool() override;

	FSpanPool(const FSpanPool&) = delete;
	FSpanPool& operator=(const FSpanPool&) = delete;

	/** A multiple of the cache line. */
	static SIZE_T GetSlotBytes(const FTracingBootConfig& Boot);

	uint32 GetNumSlots() const
	{
		return NumSlots;
	}

	SIZE_T GetSlotBytes() const
	{
		return SlotBytes;
	}

	SIZE_T GetAllocatedBytes() const
	{
		return static_cast<SIZE_T>(NumSlots) * SlotBytes;
	}

	/** The bytes held for the pool's life: its slots and the drain's buffers. */
	static SIZE_T GetFixedBytes(const FTracingBootConfig& Boot);

	/** As allocated. */
	SIZE_T GetFixedBytes() const;

	FTraceNameRegistry& GetRegistry() const
	{
		return Registry;
	}

	/** False, changing nothing, when no slot is free. Any thread; the only lock is the registry's insert lock. */
	bool Start(const FSpanStartRequest& Request, FScopeNameId Scope, const FSpanContext& Context, FSpanRecordId& OutId, bool bRetained, uint64 StartCycles);

	/** Scans every slot: for tests and shutdown. */
	uint32 GetNumLiveSpans() const;

	/** Visits each held slot's scope under its record lock; returns the free slots. For the drain. */
	uint32 VisitHeldSlots(TFunctionRef<void(FScopeNameId Scope)> Visit) const;

	/**
	 * Runs in every drain, replay's included, once the clock has an anchor; under the drain lock. Set before any drain.
	 */
	void SetAnchoredHook(TFunction<void()>&& InAnchoredHook)
	{
		checkf(!AnchoredHook, TEXT("The anchored hook is set once."));
		AnchoredHook = MoveTemp(InAnchoredHook);
	}

	/** Runs at the end of every drain but replay's, under the drain lock. Set before any span starts. */
	void SetAfterDrainHook(TFunction<void()>&& InAfterDrainHook)
	{
		checkf(!AfterDrainHook, TEXT("The after-drain hook is set once."));
		AfterDrainHook = MoveTemp(InAfterDrainHook);
	}

	/** Scans every slot: for tests and shutdown. */
	uint32 GetNumPendingSpans() const;

	/**
	 * The drainer's wake: called after a push onto an empty export list, outside the record lock. Set before any start.
	 */
	void SetWakeHook(TFunction<void()>&& InWakeHook)
	{
		WakeHook = MoveTemp(InWakeHook);
	}

#if !UE_BUILD_SHIPPING || UE_ONLINE_TRACING_TEST_SEAMS
	/** Reserves Out first, so nothing allocates under the record lock. False for an index beyond the slots. */
	bool CopySlot(uint32 SlotIndex, FSpanSnapshot& Out) const;
#endif

#if !UE_BUILD_SHIPPING
	/** For debugging; copied under the record lock, formatted after. Holds personal data: never log or send it. */
	FString DescribeSlot(uint32 SlotIndex) const;
#endif

	/** The most snapshots one call to a sink receives. */
	static constexpr int32 MaxSnapshotBatch = 32;

	/**
	 * Sink must stay alive until removed or the pool goes. Any thread; waits for a drain in progress. From code the
	 * drain runs, such as a sink, it fails an ensure and does nothing.
	 */
	void AddSnapshotSink(ISpanSnapshotSink& Sink);

	/** As AddSnapshotSink. */
	void RemoveSnapshotSink(ISpanSnapshotSink& Sink);

	/**
	 * Drains every ended span in end order, handing the snapshots to the sinks outside the record locks (no sink: freed
	 * unseen). Does nothing while a TryPump waits, and ensures and does nothing from code under the drain lock.
	 */
	int32 Pump()
	{
		return Pump(TNumericLimits<int32>::Max());
	}

	/** As Pump(), taking at most MaxSpans entries; the rest carry over and drain first next time. */
	int32 Pump(const int32 MaxSpans)
	{
		int32 NumTaken = 0;
		bool bSteppedAside = false;
		return Pump(MaxSpans, NumTaken, bSteppedAside);
	}

	/**
	 * As Pump(MaxSpans); OutNumTaken counts the entries taken, those discarded included, but not those freed unseen.
	 * bOutSteppedAside: it did nothing because a TryPump waits.
	 */
	int32 Pump(int32 MaxSpans, int32& OutNumTaken, bool& bOutSteppedAside);

	/**
	 * As Pump(), waiting at most MaxWaitSeconds for the drain lock; false, draining nothing, when the wait runs out.
	 */
	bool TryPump(double MaxWaitSeconds, int32& OutNumDrained);

	/**
	 * Under one bounded hold of the drain lock, draining nothing. Run may take the ring's mutex, and must not drain.
	 */
	bool TryRunUnderDrainLock(double MaxWaitSeconds, TFunctionRef<void()> Run);

	/** A watched span still in its slot, listed before any is copied. */
	struct FReplaySpan
	{
		FTraceId TraceId;
		uint64 Generation = 0;
		/** Its start while it is open, its end once it has ended. */
		int64 LastActiveUnixNanoseconds = 0;
		uint32 SlotIndex = FSpanRecord::NoSlot;
		/** Left for Choose to fill. */
		int32 NumRingEntries = 0;
	};

	/**
	 * Under one bounded hold of the drain lock: drains pending spans into the sinks without the after-drain hook, lists
	 * the watched spans still in their slots, then gives Consume each one Choose leaves in the list, redacted for Log.
	 * Spans has room for every slot. False, calling neither, when the wait runs out, or from drain code.
	 */
	bool ReplayView(double MaxWaitSeconds, TArray<FReplaySpan>& Spans, TFunctionRef<void(TArray<FReplaySpan>& Spans)> Choose, TFunctionRef<void(const FSpanSnapshot& Snapshot, bool bOpen)> Consume);

	/** A sink, the drain, or a stats listener. */
	bool IsDrainingThread() const;

	/** Any thread, as an advisory read. */
	uint32 GetNumCarried() const
	{
		return NumCarried.load(std::memory_order_relaxed);
	}

	/** The process epoch spans are claimed in; a forked child starts a new one. */
	uint32 GetProcessEpoch() const
	{
		return ProcessEpoch.load(std::memory_order_relaxed);
	}

	/** In a forked child the drain frees older epochs' spans unseen. Bumped under the drain lock if its wait allows. */
	void BumpProcessEpoch()
	{
		ProcessEpoch.fetch_add(1, std::memory_order_relaxed);
	}

	/**
	 * Ended spans detached in one drain past which that drain frees the oldest unsampled, unkept ones unseen; 0 for
	 * none. Set before any start.
	 */
	void SetBacklogLimit(const uint32 InBacklogLimit)
	{
		BacklogLimit = InBacklogLimit;
	}

	/** Written only by the drain. */
	uint64 GetNumBacklogFreed() const
	{
		return Counters.Sum().Get(ETracingDrainCounter::BacklogFreed);
	}

	/** Written only by the drain. */
	uint64 GetNumDiscardedAfterFork() const
	{
		return Counters.Sum().Get(ETracingDrainCounter::ForkDiscarded);
	}

	FTracingCounters& GetCounters()
	{
		return Counters;
	}

	const FTracingCounters& GetCounters() const
	{
		return Counters;
	}

	/**
	 * Through the drain's anchors, the pre-suspend one for cycles up to the last suspend's foreground note. Under the
	 * drain lock.
	 */
	int64 ConvertDrainCycles(uint64 Cycles, int64 Fallback) const;

	/** Any thread. */
	void RequestClockResync()
	{
		bResyncRequested.store(true, std::memory_order_release);
	}

	/** On the lifecycle delegates' thread, the one NoteEnteredForeground runs on; sets atomics only. */
	void NoteEnteredBackground()
	{
		const uint64 Now = GetNowCycles();
		BackgroundCycles.store(Now, std::memory_order_relaxed);
		// The earliest since the drain last took them too, so two suspends before one drain are both seen.
		uint64 NoEarlier = 0;
		EarliestBackgroundCycles.compare_exchange_strong(NoEarlier, Now, std::memory_order_relaxed);
	}

	/**
	 * On the lifecycle delegates' thread; takes only the suspend hand-off leaf lock. A suspend that ends before the
	 * drain runs stays ended, so the drain never takes a running suspend for an ended one.
	 */
	void NoteEnteredForeground()
	{
		const uint64 Now = GetNowCycles();
		const uint64 Background = BackgroundCycles.exchange(0, std::memory_order_relaxed);
		const uint64 Earliest = EarliestBackgroundCycles.exchange(0, std::memory_order_relaxed);
		if (Background != 0)
		{
			UE::TUniqueLock HandOff(SuspendHandOffLock);
			EndedSuspendCycles.store(Background, std::memory_order_relaxed);
			EndedForegroundCycles.store(Now, std::memory_order_relaxed);
			// The earliest ended suspend the drain has not taken yet, so several before one drain are all seen.
			uint64 NoEarlier = 0;
			EarliestEndedSuspendCycles.compare_exchange_strong(NoEarlier, Earliest != 0 ? Earliest : Background, std::memory_order_relaxed);
		}
		bReturnedToForeground.store(true, std::memory_order_release);
	}

#if UE_ONLINE_TRACING_TEST_SEAMS
	/** Tests only; under the drain lock. The next drain reads Clock. */
	void SetClock(ITracingClock& InClock);
#endif

	/** Any thread, as an advisory read. */
	bool HasExports() const
	{
		return ExportHead.load(std::memory_order_relaxed) != FSpanRecord::NoSlot;
	}

	/** Where the fault seam runs its hook. */
	enum class EFaultPoint : uint8
	{
		/** In every write and End(), after the advisory check, before the record lock. */
		BeforeRecordLock,
		/** In a claim, after reading the free list's head and link, before the exchange. */
		BeforeFreePop,
		/** In Start, after the identity is written, before the span is published. */
		BeforePublish,
		/** In Pump and TryPump, after the nested-drain refusal, before the drain lock; with NoSlot. */
		BeforeDrainLock,
		/** In Pump and TryPump, holding the drain lock, before anything is drained; with NoSlot. */
		AfterDrainLock,
		/** In TryRunUnderDrainLock, after Run, before the drain lock is let go; with NoSlot. */
		BeforeRunUnlock,
		/** In AddSnapshotSink, when another thread holds the drain lock, before waiting for it; with NoSlot. */
		BeforeSinkLockWait,
		/**
		 * Between the drain's two suspend takes, under the foreground note's lock; a note from the hook's thread
		 * deadlocks.
		 */
		BetweenSuspendTakes,
	};

#if UE_ONLINE_TRACING_TEST_SEAMS
	/** Runs at each fault point, so a test can change the slot in between. Set while no other thread uses the pool. */
	void SetFaultHook(TFunction<void(EFaultPoint Point, uint32 SlotIndex)>&& InFaultHook)
	{
		FaultHook = MoveTemp(InFaultHook);
	}
#endif

	virtual bool IsRecording(FSpanRecordId Id) const override;
	/** An error code that is not code text, or that the registry refuses, leaves the status Error with no code. */
	virtual void SetStatus(FSpanRecordId Id, ESpanStatus Status, FAnsiStringView ErrorCode) override;
	virtual void End(FSpanRecordId Id) override;

private:
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend FSpanPoolTestAccess;
#endif

	virtual void SetAttribute(FSpanRecordId Id, const FSpanAttribute& Attribute) override;
	virtual void AddEvent(FSpanRecordId Id, FSpanName Name, TConstArrayView<FSpanAttribute> Attributes) override;

	/** Read its fields only under its lock, and its identity only once published: a claimer writes it unlocked. */
	const FSpanRecord& GetRecord(const uint32 SlotIndex) const
	{
		return *reinterpret_cast<const FSpanRecord*>(GetSlot(SlotIndex));
	}

	/** The record, then the attributes, events and value bytes. */
	const uint8* GetSlot(const uint32 SlotIndex) const
	{
		check(SlotIndex < NumSlots);
		return Storage + static_cast<SIZE_T>(SlotIndex) * SlotBytes;
	}

	/** Event attributes fill the slot's attributes from the end, the first last. */
	int32 GetEventAttributeIndex(const int32 EventAttribute) const
	{
		return MaxAttributes - 1 - EventAttribute;
	}

	/** Scans every slot. */
	uint32 CountSlotsIn(ESpanSlotState State) const;

	FSpanRecord& GetMutableRecord(const uint32 SlotIndex)
	{
		return const_cast<FSpanRecord&>(GetRecord(SlotIndex));
	}

	FSpanAttributeSlot* GetAttributes(uint32 SlotIndex);
	FSpanEventSlot* GetEvents(uint32 SlotIndex);
	uint8* GetValues(uint32 SlotIndex);
	const FSpanAttributeSlot* GetAttributes(uint32 SlotIndex) const;
	const FSpanEventSlot* GetEvents(uint32 SlotIndex) const;
	const uint8* GetValues(uint32 SlotIndex) const;


	/** A counted exchange of the free list's head; any thread. */
	bool Claim(uint32& OutSlotIndex);

	/** After its record lock is released; wakes the drainer when the list was empty. */
	void PushExport(uint32 SlotIndex);

	/** In one exchange; under the drain lock. */
	void PushFreeChain(uint32 First, uint32 Last);

	/** Bumps the generation; with Record's lock held, under the drain lock. */
	void FreeLocked(uint32 SlotIndex, FSpanRecord& Record, uint64 StateWord);

	/** Under the drain lock. */
	void LinkFreed(uint32 SlotIndex, uint32& First, uint32& Last);

	/** In the order the spans ended; under the drain lock. */
	void DetachExportList();

	/**
	 * Frees unsampled, unkept spans unseen, oldest first, past the backlog limit, and spans from an earlier process
	 * epoch as discarded. Under the drain lock.
	 */
	void FreeBacklog();

	/** At most one batch of snapshots; under the drain lock. */
	int32 DrainEntries(int32 BatchStart, int32 BatchEnd);

	/** The injected clock's, else the platform's counter, inline. */
	uint64 GetNowCycles() const
	{
		return InjectedClock ? InjectedClock->GetCycles() : FPlatformTime::Cycles64();
	}

	void RunFaultHook(const EFaultPoint Point, const uint32 SlotIndex) const
	{
#if UE_ONLINE_TRACING_TEST_SEAMS
		if (FaultHook)
		{
			FaultHook(Point, SlotIndex);
		}
#endif
	}

	/** Storage for a full slot, so copying a slot allocates nothing. */
	void ReserveSnapshot(FSpanSnapshot& Out) const;

	/** Out's storage is reserved; with Record's lock held. */
	void CopyLocked(uint32 SlotIndex, const FSpanRecord& Record, FSpanSnapshot& Out, ESnapshotCopy Copy) const;

	/**
	 * Copies and redacts the snapshots per sink kind present, counting drops. Under the drain lock; allocates nothing.
	 */
	void DeliverRedacted(int32 Num);

	/** Leaves out every Sensitive or unresolved value and its bytes; with Record's lock held, under the drain lock. */
	void CopyExportableLocked(uint32 SlotIndex, const FSpanRecord& Record, FSpanSnapshot& Out, ESnapshotCopy Copy) const;

	/** The caller holds the drain lock, with this thread marked as draining. */
	int32 DrainLocked(int32 MaxSpans, int32& OutNumTaken);

	enum class EDrainRemoval : uint8
	{
		None,
		Sensitive,
		Unresolved,
	};

	/** A value may reach a sink only if its key resolves, and not to Sensitive. */
	EDrainRemoval GetDrainRemoval(FAttributeKeyId Key) const;

	/** Under the drain lock. */
	void ApplyClockRequests();

	/**
	 * Converts times with the anchor in force at each, adding a suspended event to a span that straddles the last
	 * suspend. Under the drain lock.
	 */
	void StampTimes(FSpanSnapshot& Snapshot);

	/** The anchor in force at Cycles: the one from before the last suspend up to its end. Under the drain lock. */
	FTracingTimeAnchor& GetAnchorAt(uint64 Cycles);

	/** Keeps their storage. */
	static void ScrubSnapshot(FSpanSnapshot& Snapshot);

	/** With Record's lock held. */
	void ResetLocked(uint32 SlotIndex, FSpanRecord& Record);

	/** An advisory read; null unless Id names a Building span. */
	FSpanRecord* FindBuilding(FSpanRecordId Id);

	/** Cuts a String to MaxBytes or the span's room, counting the cut on Counts; with Record's lock held. */
	void WriteValueLocked(FSpanRecord& Record, uint8* Values, const FAttributeValue& Value, uint16 MaxBytes, FSpanAttributeSlot& Attribute, FTracingCounterBlock* Counts) const;

public:
	/** The bits of the free list's head that hold its first slot. */
	static constexpr uint32 FreeHeadIndexBits = 16;
	static constexpr uint32 FreeHeadNoSlot = (1u << FreeHeadIndexBits) - 1;

private:
	/** Any more are dropped and counted. */
	static constexpr int32 MaxEventWriteAttributes = 16;

	FTraceNameRegistry& Registry;
	const uint32 NumSlots;
	const uint8 MaxAttributes;
	const uint8 MaxEvents;
	const uint8 MaxAttributesPerEvent;
	const uint16 MaxValueBytes;
	const SIZE_T SlotBytes;
	/** SlotBytes apart and aligned to the cache line; null without slots. */
	uint8* Storage = nullptr;
	/** Written only in a forked child before any span starts there. */
	std::atomic<uint32> ProcessEpoch = 0;

	/**
	 * The first free slot in the low 16 bits; in the high 48, a tag every change bumps, so a pop whose head was popped
	 * and pushed back meanwhile fails its exchange.
	 */
	alignas(PLATFORM_CACHE_LINE_SIZE) std::atomic<uint64> FreeHead = FreeHeadNoSlot;
	/** The slot that ended last and is not yet drained. */
	alignas(PLATFORM_CACHE_LINE_SIZE) std::atomic<uint32> ExportHead = FSpanRecord::NoSlot;
	/** Starts a cache line of its own, so the export head shares its line with nothing. */
	alignas(PLATFORM_CACHE_LINE_SIZE) TFunction<void()> WakeHook;
	/** Serializes Pump and changes to Sinks: the one tracing lock held while another is taken. */
	UE::FMutex DrainLock;
	/** 0 when none. */
	std::atomic<uint32> DrainThreadId = 0;
	/** While above 0 Pump steps aside: the lock is not fair, and a tight loop of pumps could outlast TryPump's wait. */
	std::atomic<int32> NumBoundedDrainsWaiting = 0;
	/** One entry per slot at most; allocated once. */
	TArray<uint32> Batch;
	/** The entries from it on carry over to the next drain. */
	int32 BatchNext = 0;
	/** For advisory reads. */
	std::atomic<uint32> NumCarried = 0;
	uint32 BacklogLimit = 0;
	/** It and the anchor are used only by the drain. */
	ITracingClock* Clock;
	/** Span times read it too; null in production, where they read the counter inline. */
	ITracingClock* InjectedClock;
	FTracingTimeAnchor Anchor;
	/** Converts the cycles at or before the last suspend; drain only. */
	FTracingTimeAnchor SuspendAnchor;
	/** Set by any thread for the drain. */
	std::atomic<bool> bResyncRequested = true;
	std::atomic<bool> bReturnedToForeground = false;
	std::atomic<uint64> BackgroundCycles = 0;
	std::atomic<uint64> EarliestBackgroundCycles = 0;
	/** Since the drain last took them; set by the foreground note. */
	std::atomic<uint64> EndedSuspendCycles = 0;
	std::atomic<uint64> EarliestEndedSuspendCycles = 0;
	std::atomic<uint64> EndedForegroundCycles = 0;
	/** A leaf lock, so a suspend that ends during the drain's take is handed over whole, never split across drains. */
	UE::FMutex SuspendHandOffLock;
	/** When the drain learned of several suspends at once, their earliest: spans overlapping them get no event. */
	uint64 EarliestSuspendCycles = 0;
	/** As cycles and epoch nanoseconds, and the one before; 0 for none. */
	uint64 SuspendCycles = 0;
	/** The foreground note's cycles: with a stopped counter, the suspend lies before them, not at SuspendCycles. */
	uint64 SuspendEndCycles = 0;
	uint64 PreviousSuspendCycles = 0;
	int64 SuspendUnixNanoseconds = 0;
	/** Invalid when the registry refused it. */
	const FEventNameId SuspendedEventName;
	mutable FTracingCounters Counters;
	/** Each with storage for a full slot; allocated once. */
	TArray<FSpanSnapshot> Snapshots;
	/** Allocated once. */
	TArray<FSpanSnapshot> SinkCopies[NumTracingSinks];
	/** Outlives the pool. */
	const FTracingRedactor& Redactor;
	TArray<ISpanSnapshotSink*> Sinks;
	TFunction<void()> AfterDrainHook;
	TFunction<void()> AnchoredHook;
#if UE_ONLINE_TRACING_TEST_SEAMS
	TFunction<void(EFaultPoint, uint32)> FaultHook;
#endif

	// Each cap's range fits the field it is narrowed into, and an event interns no more attributes than it may keep.
	static_assert(FTracingBootConfig::AttributesPerSpanRange.Max <= TNumericLimits<uint8>::Max() && FTracingBootConfig::EventsPerSpanRange.Max <= TNumericLimits<uint8>::Max());
	static_assert(FTracingBootConfig::AttributesPerEventRange.Max <= FTracingBootConfig::AttributesPerSpanRange.Max && FTracingBootConfig::AttributesPerEventRange.Max <= MaxEventWriteAttributes);
	static_assert(FTracingBootConfig::ValueBytesPerSpanRange.Max <= TNumericLimits<uint16>::Max() && FTracingBootConfig::LiveSpansRange.Max <= TNumericLimits<uint16>::Max());
};

static_assert(std::atomic<uint64>::is_always_lock_free && std::atomic<uint32>::is_always_lock_free, "The free and export lists' heads are lock-free.");

} // UE::Online::Trace
