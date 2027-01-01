// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TracingArrayBytes.h"
#include "Online/Trace/TracingSharedWrites.h"
#include "Online/Trace/TracingRedactor.h"

#include "Algo/Reverse.h"
#include "Async/UniqueLock.h"
#include "Containers/StringConv.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTLS.h"
#include "HAL/PlatformTime.h"
#include "HAL/UnrealMemory.h"
#include "Logging/StructuredLog.h"
#include "Math/NumericLimits.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/ScopeExit.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/CurrentSpanContext.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Online/Trace/TracingBootConfig.h"
#include "Templates/AlignmentTemplates.h"

#include <atomic>

// FSpanPool: a pool freed with spans in it, and a corrupted export list.
#define UE_ONLINE_TRACE_SPANPOOL_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "SpanPool", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	/** False when the wait ran out. */
	template <typename LockType>
	bool TryLockFor(LockType& Lock, const double MaxWaitSeconds)
	{
		const double Deadline = FPlatformTime::Seconds() + MaxWaitSeconds;
		while (!Lock.TryLock())
		{
			if (FPlatformTime::Seconds() >= Deadline)
			{
				return false;
			}
			FPlatformProcess::SleepNoStats(0.001f);
		}
		return true;
	}

	/** Interned once, when the pool is made: invalid when the registry refuses it, and never asked for again. */
	FEventNameId InternSuspendedEventName(FTraceNameRegistry& Registry)
	{
		const FAnsiStringView Name = "suspended";
		const FEventNameId Found = Registry.Find<ETraceNamePartition::EventName>(Name);
		return Found.IsValid() ? Found : Registry.RegisterEventName(Name);
	}

	/** After the slot's record. */
	SIZE_T GetAttributesOffset()
	{
		return sizeof(FSpanRecord);
	}

	SIZE_T GetEventsOffset(const int32 MaxAttributes)
	{
		return GetAttributesOffset() + static_cast<SIZE_T>(MaxAttributes) * sizeof(FSpanAttributeSlot);
	}

	SIZE_T GetValuesOffset(const int32 MaxAttributes, const int32 MaxEvents)
	{
		return GetEventsOffset(MaxAttributes) + static_cast<SIZE_T>(MaxEvents) * sizeof(FSpanEventSlot);
	}

	int32 ClampToRange(const int32 Value, const FTracingCapRange Range)
	{
		return FMath::Clamp(Value, Range.Min, Range.Max);
	}

	/** Clamped, so a config that was never sanitized sizes nothing past the ranges. */
	FTracingBootConfig ClampPoolCaps(const FTracingBootConfig& Boot)
	{
		FTracingBootConfig Caps = Boot;
		Caps.MaxLiveSpans = ClampToRange(Boot.MaxLiveSpans, FTracingBootConfig::LiveSpansRange);
		Caps.MaxAttributesPerSpan = ClampToRange(Boot.MaxAttributesPerSpan, FTracingBootConfig::AttributesPerSpanRange);
		Caps.MaxEventsPerSpan = ClampToRange(Boot.MaxEventsPerSpan, FTracingBootConfig::EventsPerSpanRange);
		Caps.MaxAttributesPerEvent = ClampToRange(Boot.MaxAttributesPerEvent, FTracingBootConfig::AttributesPerEventRange);
		Caps.MaxValueBytesPerSpan = ClampToRange(Boot.MaxValueBytesPerSpan, FTracingBootConfig::ValueBytesPerSpanRange);
		return Caps;
	}

	void SaturatingAdd(uint16& Count, const int32 Num)
	{
		Count = static_cast<uint16>(FMath::Min<int32>(Count + Num, TNumericLimits<uint16>::Max()));
	}

	void SaturatingIncrement(uint16& Count)
	{
		SaturatingAdd(Count, 1);
	}

	/** CodePoint is at most U+10FFFF. */
	int32 GetUtf8Length(const uint32 CodePoint)
	{
		if (CodePoint < 0x80)
		{
			return 1;
		}
		if (CodePoint < 0x800)
		{
			return 2;
		}
		return CodePoint < 0x10000 ? 3 : 4;
	}

	/**
	 * 0 when no valid character starts Bytes, with OutInvalid set to the bytes one replacement covers (at least one).
	 */
	int32 GetValidUtf8Length(const uint8* const Bytes, const int32 Num, int32& OutInvalid)
	{
		const uint8 Lead = Bytes[0];
		if (Lead < 0x80)
		{
			return 1;
		}
		// The second byte's range rules out overlong forms, surrogates and code points past U+10FFFF.
		int32 Length = 0;
		uint8 Low = 0x80;
		uint8 High = 0xBF;
		if (Lead >= 0xC2 && Lead <= 0xDF)
		{
			Length = 2;
		}
		else if (Lead >= 0xE0 && Lead <= 0xEF)
		{
			Length = 3;
			Low = Lead == 0xE0 ? 0xA0 : Low;
			High = Lead == 0xED ? 0x9F : High;
		}
		else if (Lead >= 0xF0 && Lead <= 0xF4)
		{
			Length = 4;
			Low = Lead == 0xF0 ? 0x90 : Low;
			High = Lead == 0xF4 ? 0x8F : High;
		}
		else
		{
			OutInvalid = 1;
			return 0;
		}
		int32 Index = 1;
		while (Index < Length && Index < Num)
		{
			const uint8 Byte = Bytes[Index];
			if (Index == 1 ? (Byte < Low || Byte > High) : (Byte & 0xC0) != 0x80)
			{
				break;
			}
			++Index;
		}
		if (Index == Length)
		{
			return Length;
		}
		OutInvalid = Index;
		return 0;
	}

	/**
	 * Copies Text cut to the smaller of Cap and Room, invalid sequences as U+FFFD, and flags the limit reached first.
	 * Reads nothing past the cut and allocates nothing, so it may run under a record lock.
	 */
	int32 CopyUtf8(const FUtf8StringView Text, uint8* const Out, const int32 Room, const int32 Cap, bool& bOutCutByCap, bool& bOutCutByRoom)
	{
		static constexpr uint8 Replacement[] = { 0xEF, 0xBF, 0xBD };
		const uint8* const Bytes = reinterpret_cast<const uint8*>(Text.GetData());
		const int32 Num = Text.Len();
		// Only the cut by the limit reached first counts.
		const int32 Limit = FMath::Min(Cap, Room);
		int32 Read = 0;
		int32 Written = 0;
		while (Read < Num)
		{
			int32 Invalid = 0;
			const int32 Valid = GetValidUtf8Length(Bytes + Read, Num - Read, Invalid);
			const int32 Size = Valid > 0 ? Valid : UE_ARRAY_COUNT(Replacement);
			if (Written + Size > Limit)
			{
				(Cap <= Room ? bOutCutByCap : bOutCutByRoom) = true;
				break;
			}
			FMemory::Memcpy(Out + Written, Valid > 0 ? Bytes + Read : Replacement, Size);
			Written += Size;
			Read += Valid > 0 ? Valid : Invalid;
		}
		return Written;
	}
	/** As CopyUtf8, from UTF-16; a lone surrogate becomes U+FFFD. */
	int32 EncodeUtf8(const FStringView Text, uint8* const Out, const int32 Room, const int32 Cap, bool& bOutCutByCap, bool& bOutCutByRoom)
	{
		const int32 Limit = FMath::Min(Cap, Room);
		int32 Written = 0;
		for (int32 Index = 0; Index < Text.Len(); ++Index)
		{
			uint32 CodePoint = static_cast<uint32>(Text[Index]);
			if (StringConv::IsHighSurrogate(CodePoint) && Index + 1 < Text.Len() && StringConv::IsLowSurrogate(static_cast<uint32>(Text[Index + 1])))
			{
				CodePoint = StringConv::EncodeSurrogate(static_cast<uint16>(CodePoint), static_cast<uint16>(Text[Index + 1]));
				++Index;
			}
			else if (StringConv::IsHighSurrogate(CodePoint) || StringConv::IsLowSurrogate(CodePoint) || CodePoint > 0x10FFFF)
			{
				CodePoint = 0xFFFD;
			}
			const int32 Size = GetUtf8Length(CodePoint);
			if (Written + Size > Limit)
			{
				(Cap <= Room ? bOutCutByCap : bOutCutByRoom) = true;
				break;
			}
			uint8* const Char = Out + Written;
			switch (Size)
			{
			case 1:
				Char[0] = static_cast<uint8>(CodePoint);
				break;
			case 2:
				Char[0] = static_cast<uint8>(0xC0 | (CodePoint >> 6));
				Char[1] = static_cast<uint8>(0x80 | (CodePoint & 0x3F));
				break;
			case 3:
				Char[0] = static_cast<uint8>(0xE0 | (CodePoint >> 12));
				Char[1] = static_cast<uint8>(0x80 | ((CodePoint >> 6) & 0x3F));
				Char[2] = static_cast<uint8>(0x80 | (CodePoint & 0x3F));
				break;
			default:
				Char[0] = static_cast<uint8>(0xF0 | (CodePoint >> 18));
				Char[1] = static_cast<uint8>(0x80 | ((CodePoint >> 12) & 0x3F));
				Char[2] = static_cast<uint8>(0x80 | ((CodePoint >> 6) & 0x3F));
				Char[3] = static_cast<uint8>(0x80 | (CodePoint & 0x3F));
				break;
			}
			Written += Size;
		}
		return Written;
	}

	static_assert(FTracingBootConfig::LiveSpansRange.Max < FSpanRecord::NoSlot, "The lists' terminator is never a slot.");
	static_assert(FTracingBootConfig::LiveSpansRange.Max <= FSpanPool::FreeHeadNoSlot, "The free list's head holds every slot index in 16 bits, and its terminator is never a slot.");

	/** NoSlot when empty. */
	uint32 GetFreeHeadIndex(const uint64 Head)
	{
		const uint32 Index = static_cast<uint32>(Head & FSpanPool::FreeHeadNoSlot);
		return Index == FSpanPool::FreeHeadNoSlot ? FSpanRecord::NoSlot : Index;
	}

	/** First as its first slot, the 48-bit tag bumped. */
	uint64 MakeFreeHead(const uint64 Head, const uint32 First)
	{
		return (((Head >> FSpanPool::FreeHeadIndexBits) + 1) << FSpanPool::FreeHeadIndexBits) | (First == FSpanRecord::NoSlot ? FSpanPool::FreeHeadNoSlot : First);
	}

	/** A generation wider than the word's never matches. */
	bool HoldsSpan(const uint64 StateWord, const FSpanRecordId Id, const ESpanSlotState State)
	{
		return Id.Generation <= FSpanRecord::GenerationMask && StateWord == FSpanRecord::PackState(Id.Generation, State);
	}

	/** A relaxed read: advisory, or authoritative under the record lock. */
	bool HoldsBuilding(const FSpanRecord& Record, const FSpanRecordId Id)
	{
		return HoldsSpan(Record.StateWord.load(std::memory_order_relaxed), Id, ESpanSlotState::Building);
	}
}

FSpanPool::FSpanPool(const FTracingBootConfig& Boot, FTraceNameRegistry& InRegistry, const FTracingRedactor& InRedactor, ITracingClock* const InClock)
	: Registry(InRegistry)
	// Narrowed from the clamped caps, so a config the check below refuses sizes nothing past its ranges where checks
	// are compiled out.
	, NumSlots(static_cast<uint32>(ClampToRange(Boot.MaxLiveSpans, FTracingBootConfig::LiveSpansRange)))
	, MaxAttributes(static_cast<uint8>(ClampToRange(Boot.MaxAttributesPerSpan, FTracingBootConfig::AttributesPerSpanRange)))
	, MaxEvents(static_cast<uint8>(ClampToRange(Boot.MaxEventsPerSpan, FTracingBootConfig::EventsPerSpanRange)))
	, MaxAttributesPerEvent(static_cast<uint8>(ClampToRange(Boot.MaxAttributesPerEvent, FTracingBootConfig::AttributesPerEventRange)))
	, MaxValueBytes(static_cast<uint16>(ClampToRange(Boot.MaxValueBytesPerSpan, FTracingBootConfig::ValueBytesPerSpanRange)))
	, SlotBytes(GetSlotBytes(Boot))
	, Clock(InClock ? InClock : &GetPlatformTracingClock())
	, InjectedClock(InClock)
	, SuspendedEventName(InternSuspendedEventName(InRegistry))
	// One entry per scope id, and one for no id.
	, Counters(InRegistry.GetMaxEntries(ETraceNamePartition::ScopeName) + 1)
	, Redactor(InRedactor)
{
	checkf(Boot.MaxLiveSpans >= 0 && Boot.MaxLiveSpans <= FTracingBootConfig::LiveSpansRange.Max
		&& Boot.MaxAttributesPerSpan >= 0 && Boot.MaxAttributesPerSpan <= FTracingBootConfig::AttributesPerSpanRange.Max
		&& Boot.MaxEventsPerSpan >= 0 && Boot.MaxEventsPerSpan <= FTracingBootConfig::EventsPerSpanRange.Max
		&& Boot.MaxAttributesPerEvent >= 0 && Boot.MaxAttributesPerEvent <= FTracingBootConfig::AttributesPerEventRange.Max
		&& Boot.MaxValueBytesPerSpan >= 0 && Boot.MaxValueBytesPerSpan <= FTracingBootConfig::ValueBytesPerSpanRange.Max,
		TEXT("A span pool is made with a sanitized boot config."));
	if (NumSlots == 0)
	{
		return;
	}
	Storage = static_cast<uint8*>(FMemory::Malloc(GetAllocatedBytes(), PLATFORM_CACHE_LINE_SIZE));
	for (uint32 Index = 0; Index < NumSlots; ++Index)
	{
		new (&GetMutableRecord(Index)) FSpanRecord();
		// Value-initialized, so their padding is zero too, as a freed slot's is.
		FSpanAttributeSlot* const Attributes = GetAttributes(Index);
		for (int32 Attribute = 0; Attribute < MaxAttributes; ++Attribute)
		{
			new (&Attributes[Attribute]) FSpanAttributeSlot();
		}
		FSpanEventSlot* const Events = GetEvents(Index);
		for (int32 Event = 0; Event < MaxEvents; ++Event)
		{
			new (&Events[Event]) FSpanEventSlot();
		}
		FMemory::Memzero(GetValues(Index), MaxValueBytes);
		GetMutableRecord(Index).Next.store(Index + 1 < NumSlots ? Index + 1 : FSpanRecord::NoSlot, std::memory_order_relaxed);
	}
	FreeHead.store(0, std::memory_order_release);
	Batch.Reserve(NumSlots);
	Snapshots.SetNum(FMath::Min<int32>(NumSlots, MaxSnapshotBatch));
	for (FSpanSnapshot& Snapshot : Snapshots)
	{
		ReserveSnapshot(Snapshot);
	}
	for (TArray<FSpanSnapshot>& Copies : SinkCopies)
	{
		Copies.SetNum(Snapshots.Num());
		for (FSpanSnapshot& Snapshot : Copies)
		{
			ReserveSnapshot(Snapshot);
		}
	}
}

FSpanPool::~FSpanPool()
{
	if (!Storage)
	{
		return;
	}
	const uint32 NumLive = GetNumLiveSpans();
	const uint32 NumPending = GetNumPendingSpans();
	if (!ensureMsgf(NumLive == 0 && NumPending == 0, TEXT("A span pool was freed with live or pending spans.")))
	{
		UE_ONLINE_TRACE_SPANPOOL_LOGFMT(Warning, "freed_with_spans", "LiveSpans=[{live_spans}], PendingSpans=[{pending_spans}]",
			NumLive, NumPending);
	}
	for (uint32 Index = 0; Index < NumSlots; ++Index)
	{
		GetMutableRecord(Index).~FSpanRecord();
	}
	FMemory::Free(Storage);
}

SIZE_T FSpanPool::GetSlotBytes(const FTracingBootConfig& Boot)
{
	const FTracingBootConfig Caps = ClampPoolCaps(Boot);
	const SIZE_T Used = GetValuesOffset(Caps.MaxAttributesPerSpan, Caps.MaxEventsPerSpan) + static_cast<SIZE_T>(Caps.MaxValueBytesPerSpan);
	return Align(Used, static_cast<SIZE_T>(PLATFORM_CACHE_LINE_SIZE));
}

SIZE_T FSpanPool::GetFixedBytes(const FTracingBootConfig& Boot)
{
	const FTracingBootConfig Caps = ClampPoolCaps(Boot);
	const SIZE_T NumSlots = static_cast<SIZE_T>(Caps.MaxLiveSpans);
	// As the constructor and ReserveSnapshot allocate, so the estimate is what the allocator reserves.
	constexpr ETracingArrayAllocation Reserve = ETracingArrayAllocation::Reserve;
	const SIZE_T SnapshotBytes = 2 * GetTracingArrayBytes<FSpanAttributeSlot>(Caps.MaxAttributesPerSpan, Reserve)
		+ GetTracingArrayBytes<FSpanEventSlot>(Caps.MaxEventsPerSpan + 1, Reserve) + GetTracingArrayBytes<int64>(Caps.MaxEventsPerSpan + 1, Reserve)
		+ GetTracingArrayBytes<uint8>(Caps.MaxValueBytesPerSpan, Reserve);
	const int32 NumSnapshots = FMath::Min<int32>(Caps.MaxLiveSpans, MaxSnapshotBatch);
	const SIZE_T BatchBytes = GetTracingArrayBytes<FSpanSnapshot>(NumSnapshots) + static_cast<SIZE_T>(NumSnapshots) * SnapshotBytes;
	const SIZE_T SlotStorage = NumSlots > 0 ? FMemory::QuantizeSize(NumSlots * GetSlotBytes(Boot), PLATFORM_CACHE_LINE_SIZE) : 0;
	return SlotStorage + GetTracingArrayBytes<uint32>(Caps.MaxLiveSpans, Reserve) + (1 + NumTracingSinks) * BatchBytes;
}

SIZE_T FSpanPool::GetFixedBytes() const
{
	SIZE_T Bytes = (Storage ? FMemory::QuantizeSize(GetAllocatedBytes(), PLATFORM_CACHE_LINE_SIZE) : 0) + GetTracingAllocatedBytes(Batch);
	const auto AddBatch = [&Bytes](const TArray<FSpanSnapshot>& Each)
	{
		Bytes += GetTracingAllocatedBytes(Each);
		for (const FSpanSnapshot& Snapshot : Each)
		{
			Bytes += GetTracingAllocatedBytes(Snapshot.Attributes) + GetTracingAllocatedBytes(Snapshot.EventAttributes) + GetTracingAllocatedBytes(Snapshot.Events)
				+ GetTracingAllocatedBytes(Snapshot.EventUnixNanoseconds) + GetTracingAllocatedBytes(Snapshot.Values);
		}
	};
	AddBatch(Snapshots);
	for (const TArray<FSpanSnapshot>& Copies : SinkCopies)
	{
		AddBatch(Copies);
	}
	return Bytes;
}

const FSpanAttributeSlot* FSpanPool::GetAttributes(const uint32 SlotIndex) const
{
	return reinterpret_cast<const FSpanAttributeSlot*>(GetSlot(SlotIndex) + GetAttributesOffset());
}

const FSpanEventSlot* FSpanPool::GetEvents(const uint32 SlotIndex) const
{
	return reinterpret_cast<const FSpanEventSlot*>(GetSlot(SlotIndex) + GetEventsOffset(MaxAttributes));
}

const uint8* FSpanPool::GetValues(const uint32 SlotIndex) const
{
	return GetSlot(SlotIndex) + GetValuesOffset(MaxAttributes, MaxEvents);
}

// The pool owns its storage, so a mutable pool may write what its const accessors find.
FSpanAttributeSlot* FSpanPool::GetAttributes(const uint32 SlotIndex)
{
	return const_cast<FSpanAttributeSlot*>(AsConst(*this).GetAttributes(SlotIndex));
}

FSpanEventSlot* FSpanPool::GetEvents(const uint32 SlotIndex)
{
	return const_cast<FSpanEventSlot*>(AsConst(*this).GetEvents(SlotIndex));
}

uint8* FSpanPool::GetValues(const uint32 SlotIndex)
{
	return const_cast<uint8*>(AsConst(*this).GetValues(SlotIndex));
}

bool FSpanPool::Claim(uint32& OutSlotIndex)
{
	// Acquire, pairing with the release push of the slot, so the claimer sees the slot as the drainer reset it.
	uint64 Head = FreeHead.load(std::memory_order_acquire);
	for (;;)
	{
		const uint32 Index = GetFreeHeadIndex(Head);
		if (Index == FSpanRecord::NoSlot)
		{
			return false;
		}
		// Another thread may pop this slot first and change its link; the tag then fails the exchange.
		const uint32 Next = GetRecord(Index).Next.load(std::memory_order_relaxed);
		const uint64 NewHead = MakeFreeHead(Head, Next);
		RunFaultHook(EFaultPoint::BeforeFreePop, Index);
		UE_ONLINE_TRACING_NOTE_SHARED_WRITE(FreeListPop);
		if (FreeHead.compare_exchange_weak(Head, NewHead, std::memory_order_acquire, std::memory_order_acquire))
		{
			OutSlotIndex = Index;
			return true;
		}
	}
}

void FSpanPool::PushExport(const uint32 SlotIndex)
{
	FSpanRecord& Record = GetMutableRecord(SlotIndex);
	uint32 Head = ExportHead.load(std::memory_order_relaxed);
	do
	{
		Record.Next.store(Head, std::memory_order_relaxed);
		UE_ONLINE_TRACING_NOTE_SHARED_WRITE(ExportPush);
	}
	// Release, so the drainer that detaches the list with acquire sees each slot's link.
	while (!ExportHead.compare_exchange_weak(Head, SlotIndex, std::memory_order_release, std::memory_order_relaxed));
	// One wake per drain, never one per span. An end in a transaction wakes too: the span is listed already, so any
	// drain takes it before the transaction resolves, woken or not.
	if (Head == FSpanRecord::NoSlot && WakeHook)
	{
		WakeHook();
	}
}

bool FSpanPool::Start(const FSpanStartRequest& Request, const FScopeNameId Scope, const FSpanContext& Context, FSpanRecordId& OutId, const bool bRetained,
	const uint64 StartCycles)
{
	uint32 Index = 0;
	if (!Claim(Index))
	{
		return false;
	}
	// Interned before the span is published, with no lock held.
	const FSpanNameId FoundName = Registry.Find<ETraceNamePartition::SpanName>(Request.Name.GetLiteral());
	const FSpanNameId Name = FoundName.IsValid() ? FoundName : Registry.RegisterSpanName(Request.Name.GetLiteral());

	// The identity is the claimer's until the span is published, so it is written unlocked; a locked reader that sees
	// the slot Free reads none of it.
	FSpanRecord& Record = GetMutableRecord(Index);
	Record.TraceId = Context.GetTraceId();
	Record.SpanId = Context.GetSpanId();
	Record.ParentSpanId = Request.Parent.IsValid() ? Request.Parent.GetSpanId() : FSpanId();
	Record.StartCycles = StartCycles;
	Record.Scope = Scope;
	Record.Name = Name;
	Record.Kind = Request.Kind;
	Record.PlayInEditorId = Context.GetPlayInEditorId();
	Record.ProcessEpoch = ProcessEpoch.load(std::memory_order_relaxed);
	Record.Flags = Context.IsSampled() ? ETraceFlags::Sampled : ETraceFlags::None;
	Record.RecordFlags = ESpanRecordFlags::Recorded | (Request.Parent.IsValid() && Request.Parent.IsRemote() ? ESpanRecordFlags::RemoteParent : ESpanRecordFlags::None)
		| (bRetained ? ESpanRecordFlags::Retained : ESpanRecordFlags::None) | (Context.IsWatched() ? ESpanRecordFlags::Watched : ESpanRecordFlags::None);
	const uint64 Generation = FSpanRecord::GetGeneration(Record.StateWord.load(std::memory_order_relaxed));
	RunFaultHook(EFaultPoint::BeforePublish, Index);
	// Release, pairing with CopyLocked's acquire, so a thread that sees the span Building sees its identity.
	Record.StateWord.store(FSpanRecord::PackState(Generation, ESpanSlotState::Building), std::memory_order_release);
	OutId = FSpanRecordId{ Index, Generation };
	return true;
}

uint32 FSpanPool::CountSlotsIn(const ESpanSlotState State) const
{
	uint32 Num = 0;
	for (uint32 Index = 0; Index < NumSlots; ++Index)
	{
		if (FSpanRecord::GetState(GetRecord(Index).StateWord.load(std::memory_order_acquire)) == State)
		{
			++Num;
		}
	}
	return Num;
}

uint32 FSpanPool::VisitHeldSlots(const TFunctionRef<void(FScopeNameId Scope)> Visit) const
{
	uint32 NumFree = 0;
	for (uint32 Index = 0; Index < NumSlots; ++Index)
	{
		const FSpanRecord& Record = GetRecord(Index);
		// Under the lock, so a slot being claimed shows as Free and its identity is never read while it is written.
		UE::TUniqueLock Lock(Record.Lock);
		if (FSpanRecord::GetState(Record.StateWord.load(std::memory_order_acquire)) == ESpanSlotState::Free)
		{
			++NumFree;
			continue;
		}
		Visit(Record.Scope);
	}
	return NumFree;
}

uint32 FSpanPool::GetNumLiveSpans() const
{
	return CountSlotsIn(ESpanSlotState::Building);
}

uint32 FSpanPool::GetNumPendingSpans() const
{
	return CountSlotsIn(ESpanSlotState::Ended);
}

#if !UE_BUILD_SHIPPING || UE_ONLINE_TRACING_TEST_SEAMS
bool FSpanPool::CopySlot(const uint32 SlotIndex, FSpanSnapshot& Out) const
{
	if (SlotIndex >= NumSlots)
	{
		return false;
	}
	// Scrubbed and reserved first, so a reused buffer keeps no earlier value and the copy never allocates under the
	// lock.
	ScrubSnapshot(Out);
	ReserveSnapshot(Out);

	const FSpanRecord& Record = GetRecord(SlotIndex);
	UE::TUniqueLock Lock(Record.Lock);
	CopyLocked(SlotIndex, Record, Out, ESnapshotCopy::ForInspection);
	return true;
}
#endif

void FSpanPool::ReserveSnapshot(FSpanSnapshot& Out) const
{
	Out.Attributes.Reset(MaxAttributes);
	Out.EventAttributes.Reset(MaxAttributes);
	// One more for the suspended event the drain may add.
	Out.Events.Reset(MaxEvents + 1);
	Out.EventUnixNanoseconds.Reset(MaxEvents + 1);
	Out.Values.Reset(MaxValueBytes);
}

void FSpanPool::CopyLocked(const uint32 SlotIndex, const FSpanRecord& Record, FSpanSnapshot& Out, const ESnapshotCopy Copy) const
{
	// Acquire, pairing with Start's release. A Free slot's identity may be a claimer's, written unlocked: only its
	// state and generation are read.
	static const FSpanRecord EmptyRecord;
	const uint64 StateWord = Record.StateWord.load(std::memory_order_acquire);
	const FSpanRecord& Source = FSpanRecord::GetState(StateWord) == ESpanSlotState::Free ? EmptyRecord : Record;
	Out.SlotIndex = SlotIndex;
	Out.Generation = FSpanRecord::GetGeneration(StateWord);
	Out.State = FSpanRecord::GetState(StateWord);
	Out.TraceId = Source.TraceId;
	Out.SpanId = Source.SpanId;
	Out.ParentSpanId = Source.ParentSpanId;
	Out.Flags = Source.Flags;
	Out.RecordFlags = Source.RecordFlags;
	Out.Kind = Source.Kind;
	Out.Status = Source.Status;
	Out.Scope = Source.Scope;
	Out.Name = Source.Name;
	Out.ErrorCode = Source.ErrorCode;
	Out.StartCycles = Source.StartCycles;
	Out.EndCycles = Source.EndCycles;
	Out.ProcessEpoch = Source.ProcessEpoch;
	Out.PlayInEditorId = Source.PlayInEditorId;
	Out.NumDroppedAttributes = Source.NumDroppedAttributes;
	Out.NumDroppedEvents = Source.NumDroppedEvents;
	Out.NumTruncatedValues = Source.NumTruncatedValues;
	Out.NumRemovedValues = 0;
	Out.Attributes.Reset();
	Out.EventAttributes.Reset();
	Out.Events.Reset();
	Out.EventUnixNanoseconds.Reset();
	Out.Values.Reset();
	Out.StartUnixNanoseconds = 0;
	Out.EndUnixNanoseconds = 0;
	Out.TimeFlags = ESpanTimeFlags::None;
	Out.Events.Append(GetEvents(SlotIndex), Source.NumEvents);
	if (Copy == ESnapshotCopy::ForSinks || Copy == ESnapshotCopy::ForReplay)
	{
		CopyExportableLocked(SlotIndex, Source, Out, Copy);
		return;
	}
	const FSpanAttributeSlot* const Attributes = GetAttributes(SlotIndex);
	const uint8* const SlotValues = GetValues(SlotIndex);
	// Only the bytes a value refers to, never those a replaced value left.
	const auto CopyWithBytes = [SlotValues, &Out](const FSpanAttributeSlot& From, TArray<FSpanAttributeSlot>& Into)
	{
		FSpanAttributeSlot& Copied = Into.Add_GetRef(From);
		if (From.Type == EAttributeType::String)
		{
			Copied.ValueOffset = static_cast<uint16>(Out.Values.Num());
			Out.Values.Append(SlotValues + From.ValueOffset, From.ValueLength);
		}
	};
	for (int32 Index = 0; Index < Source.NumAttributes; ++Index)
	{
		CopyWithBytes(Attributes[Index], Out.Attributes);
	}
	for (int32 EventAttribute = 0; EventAttribute < Source.NumEventAttributes; ++EventAttribute)
	{
		CopyWithBytes(Attributes[GetEventAttributeIndex(EventAttribute)], Out.EventAttributes);
	}
}

FSpanPool::EDrainRemoval FSpanPool::GetDrainRemoval(const FAttributeKeyId Key) const
{
	EAttributeType Type = EAttributeType::Bool;
	EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
	if (!Registry.ResolveAttributeKey(Key, Type, Sensitivity))
	{
		return EDrainRemoval::Unresolved;
	}
	return Sensitivity == EAttributeSensitivity::Sensitive ? EDrainRemoval::Sensitive : EDrainRemoval::None;
}

void FSpanPool::CopyExportableLocked(const uint32 SlotIndex, const FSpanRecord& Record, FSpanSnapshot& Out, const ESnapshotCopy Copy) const
{
	const FSpanAttributeSlot* const Attributes = GetAttributes(SlotIndex);
	const uint8* const SlotValues = GetValues(SlotIndex);
	uint32 NumSensitive = 0;
	uint32 NumUnresolved = 0;
	// The kept values never take more bytes than the slot's, so nothing allocates.
	const auto CopyKept = [this, SlotValues, &Out, &NumSensitive, &NumUnresolved](const FSpanAttributeSlot& Source, TArray<FSpanAttributeSlot>& Into)
	{
		const EDrainRemoval Removal = GetDrainRemoval(Source.Key);
		if (Removal != EDrainRemoval::None)
		{
			++(Removal == EDrainRemoval::Sensitive ? NumSensitive : NumUnresolved);
			return false;
		}
		FSpanAttributeSlot& Kept = Into.Add_GetRef(Source);
		if (Source.Type == EAttributeType::String)
		{
			Kept.ValueOffset = static_cast<uint16>(Out.Values.Num());
			Out.Values.Append(SlotValues + Source.ValueOffset, Source.ValueLength);
		}
		return true;
	};
	for (int32 Index = 0; Index < Record.NumAttributes; ++Index)
	{
		CopyKept(Attributes[Index], Out.Attributes);
	}
	for (FSpanEventSlot& Event : Out.Events)
	{
		const int32 First = Event.FirstAttribute;
		Event.FirstAttribute = static_cast<uint8>(Out.EventAttributes.Num());
		uint8 NumKept = 0;
		for (int32 EventAttribute = First; EventAttribute < First + Event.NumAttributes && EventAttribute < Record.NumEventAttributes; ++EventAttribute)
		{
			NumKept += CopyKept(Attributes[GetEventAttributeIndex(EventAttribute)], Out.EventAttributes) ? 1 : 0;
		}
		Event.NumAttributes = NumKept;
	}
	Out.NumRemovedValues = static_cast<uint16>(FMath::Min<uint32>(NumSensitive + NumUnresolved, TNumericLimits<uint16>::Max()));
	// A replay's copy counts nothing.
	if (Copy != ESnapshotCopy::ForSinks)
	{
		return;
	}
	if (NumSensitive > 0)
	{
		Counters.AddDrain(ETracingDrainCounter::SensitiveValuesRemoved, NumSensitive);
	}
	if (NumUnresolved > 0)
	{
		Counters.AddDrain(ETracingDrainCounter::UnresolvedValuesRemoved, NumUnresolved);
	}
}

void FSpanPool::ScrubSnapshot(FSpanSnapshot& Snapshot)
{
	// The buffer is reused and its values may hold personal data; keeps the storage.
	FMemory::Memzero(Snapshot.Attributes.GetData(), Snapshot.Attributes.Num() * sizeof(FSpanAttributeSlot));
	FMemory::Memzero(Snapshot.EventAttributes.GetData(), Snapshot.EventAttributes.Num() * sizeof(FSpanAttributeSlot));
	FMemory::Memzero(Snapshot.Events.GetData(), Snapshot.Events.Num() * sizeof(FSpanEventSlot));
	FMemory::Memzero(Snapshot.Values.GetData(), Snapshot.Values.Num());
	FMemory::Memzero(Snapshot.EventUnixNanoseconds.GetData(), Snapshot.EventUnixNanoseconds.Num() * sizeof(int64));
	Snapshot.Attributes.Reset();
	Snapshot.EventAttributes.Reset();
	Snapshot.Events.Reset();
	Snapshot.EventUnixNanoseconds.Reset();
	Snapshot.Values.Reset();
}

void FSpanPool::ResetLocked(const uint32 SlotIndex, FSpanRecord& Record)
{
	// Every value may hold personal data, so the used entries and value bytes are cleared, not only forgotten.
	FSpanAttributeSlot* const Attributes = GetAttributes(SlotIndex);
	FMemory::Memzero(Attributes, Record.NumAttributes * sizeof(FSpanAttributeSlot));
	FMemory::Memzero(Attributes + (MaxAttributes - Record.NumEventAttributes), Record.NumEventAttributes * sizeof(FSpanAttributeSlot));
	FMemory::Memzero(GetEvents(SlotIndex), Record.NumEvents * sizeof(FSpanEventSlot));
	FMemory::Memzero(GetValues(SlotIndex), Record.NumValueBytes);
	Record.Status = ESpanStatus::Unset;
	Record.NumAttributes = 0;
	Record.NumEventAttributes = 0;
	Record.NumEvents = 0;
	Record.NumValueBytes = 0;
	Record.NumDroppedAttributes = 0;
	Record.NumDroppedEvents = 0;
	Record.NumTruncatedValues = 0;
	Record.ErrorCode = FErrorCodeId();
	Record.EndCycles = 0;
	Record.TraceId = FTraceId();
	Record.SpanId = FSpanId();
	Record.ParentSpanId = FSpanId();
	Record.StartCycles = 0;
	Record.ProcessEpoch = 0;
	Record.Scope = FScopeNameId();
	Record.Name = FSpanNameId();
	Record.Kind = ESpanKind::Internal;
	Record.Flags = ETraceFlags::None;
	Record.RecordFlags = ESpanRecordFlags::None;
	Record.PlayInEditorId = -1;
}

FSpanRecord* FSpanPool::FindBuilding(const FSpanRecordId Id)
{
	if (Id.Index >= NumSlots)
	{
		return nullptr;
	}
	FSpanRecord& Record = GetMutableRecord(Id.Index);
	return HoldsBuilding(Record, Id) ? &Record : nullptr;
}

bool FSpanPool::IsDrainingThread() const
{
	return DrainThreadId.load(std::memory_order_relaxed) == FPlatformTLS::GetCurrentThreadId();
}

void FSpanPool::AddSnapshotSink(ISpanSnapshotSink& Sink)
{
	if (!ensureMsgf(!IsDrainingThread(), TEXT("A snapshot sink was added from code the drain runs, such as a sink; the sinks are unchanged.")))
	{
		return;
	}
	UE::TDynamicUniqueLock<UE::FMutex> DrainGuard(DrainLock, UE::DeferLock);
	if (!DrainGuard.TryLock())
	{
		RunFaultHook(EFaultPoint::BeforeSinkLockWait, FSpanRecord::NoSlot);
		DrainGuard.Lock();
	}
	Sinks.AddUnique(&Sink);
}

void FSpanPool::RemoveSnapshotSink(ISpanSnapshotSink& Sink)
{
	if (!ensureMsgf(!IsDrainingThread(), TEXT("A snapshot sink was removed from code the drain runs, such as a sink; the sinks are unchanged.")))
	{
		return;
	}
	UE::TUniqueLock DrainGuard(DrainLock);
	Sinks.Remove(&Sink);
}

void FSpanPool::PushFreeChain(const uint32 First, const uint32 Last)
{
	FSpanRecord& LastRecord = GetMutableRecord(Last);
	uint64 Head = FreeHead.load(std::memory_order_relaxed);
	uint64 NewHead = 0;
	do
	{
		LastRecord.Next.store(GetFreeHeadIndex(Head), std::memory_order_relaxed);
		NewHead = MakeFreeHead(Head, First);
	}
	// Release, so the next claimer of each slot sees the reset the drain made under its lock.
	while (!FreeHead.compare_exchange_weak(Head, NewHead, std::memory_order_release, std::memory_order_relaxed));
}

#if UE_ONLINE_TRACING_TEST_SEAMS
void FSpanPool::SetClock(ITracingClock& InClock)
{
	UE::TUniqueLock DrainGuard(DrainLock);
	Clock = &InClock;
	InjectedClock = &InClock;
	Anchor = FTracingTimeAnchor();
	bResyncRequested.store(true, std::memory_order_relaxed);
}
#endif

void FSpanPool::ApplyClockRequests()
{
	// A return to the foreground ends a suspend; only the anchor from before the last suspend is kept, so re-syncs at
	// other times remap older counts.
	const bool bForeground = bReturnedToForeground.exchange(false, std::memory_order_acquire);
	if (bForeground)
	{
		// Ended suspends only: one still running is left for the drain after it ends.
		uint64 Background = 0;
		uint64 Earliest = 0;
		uint64 Foreground = 0;
		{
			// Under the foreground note's lock, so a suspend that ends meanwhile is taken whole by this drain or the
			// next.
			UE::TUniqueLock HandOff(SuspendHandOffLock);
			Background = EndedSuspendCycles.exchange(0, std::memory_order_relaxed);
			RunFaultHook(EFaultPoint::BetweenSuspendTakes, FSpanRecord::NoSlot);
			Earliest = EarliestEndedSuspendCycles.exchange(0, std::memory_order_relaxed);
			Foreground = EndedForegroundCycles.load(std::memory_order_relaxed);
		}
		if (Background != 0)
		{
			PreviousSuspendCycles = SuspendCycles;
			SuspendCycles = Background;
			SuspendEndCycles = FMath::Max(Foreground, Background);
			// With no clock read before the suspend, spans map with the anchor after it, and one that straddles it is
			// flagged.
			// Converted through the anchor itself first, so a backward re-sync after it still clamps to the boundary.
			SuspendUnixNanoseconds = Anchor.IsValid() ? Anchor.Convert(Background) : 0;
			SuspendAnchor = Anchor.IsValid() ? Anchor : FTracingTimeAnchor();
			// Several suspends since the last drain, or none anchored: a span started at or before the last crosses a
			// suspend whose anchor is not kept, so it is flagged Clamped.
			const bool bSeveral = Earliest != 0 && Earliest < Background;
			EarliestSuspendCycles = bSeveral ? Earliest : 0;
			if (bSeveral || !SuspendAnchor.IsValid())
			{
				PreviousSuspendCycles = Background;
			}
		}
	}
	const bool bRequested = bResyncRequested.exchange(false, std::memory_order_acquire);
	if ((bRequested || bForeground || !Anchor.IsValid()) && !Anchor.Resync(*Clock))
	{
		// Kept when the clock could not be read, so the next drain tries again.
		bResyncRequested.store(true, std::memory_order_relaxed);
	}
}

int64 FSpanPool::ConvertDrainCycles(const uint64 Cycles, const int64 Fallback) const
{
	if (!Anchor.IsValid())
	{
		return Fallback;
	}
	return (SuspendCycles != 0 && Cycles <= SuspendEndCycles && SuspendAnchor.IsValid() ? SuspendAnchor : Anchor).Peek(Cycles);
}

FTracingTimeAnchor& FSpanPool::GetAnchorAt(const uint64 Cycles)
{
	// Through the foreground note, so a count the stopped counter shares with the time before the suspend maps with the
	// anchor from before it; counts between the resume and the foreground note map early by the time suspended.
	return SuspendCycles != 0 && Cycles <= SuspendEndCycles && SuspendAnchor.IsValid() ? SuspendAnchor : Anchor;
}

void FSpanPool::StampTimes(FSpanSnapshot& Snapshot)
{
	if (!Anchor.IsValid())
	{
		Snapshot.StartUnixNanoseconds = 0;
		Snapshot.EndUnixNanoseconds = 0;
		Snapshot.EventUnixNanoseconds.SetNumZeroed(Snapshot.Events.Num(), EAllowShrinking::No);
		Snapshot.TimeFlags = ESpanTimeFlags::NoWallClock;
		return;
	}
	FTracingTimeAnchor& StartAnchor = GetAnchorAt(Snapshot.StartCycles);
	FTracingTimeAnchor& EndAnchor = GetAnchorAt(Snapshot.EndCycles);
	bool bClamped = false;
	if (&StartAnchor == &EndAnchor)
	{
		// One anchor for the start and the end, so a duration never depends on a re-sync between them.
		bClamped = StartAnchor.ConvertSpan(Snapshot.StartCycles, Snapshot.EndCycles, Snapshot.StartUnixNanoseconds, Snapshot.EndUnixNanoseconds)
			== FTracingTimeAnchor::EResult::Clamped;
	}
	else
	{
		Snapshot.StartUnixNanoseconds = StartAnchor.Convert(Snapshot.StartCycles);
		const int64 End = EndAnchor.Convert(Snapshot.EndCycles);
		Snapshot.EndUnixNanoseconds = FMath::Max(End, Snapshot.StartUnixNanoseconds);
		bClamped = StartAnchor.IsClamped() || EndAnchor.IsClamped() || End < Snapshot.StartUnixNanoseconds;
	}
	// Only the last suspend's anchor is kept: a span that started before an earlier one is converted across it.
	bClamped |= PreviousSuspendCycles != 0 && Snapshot.StartCycles <= PreviousSuspendCycles;
	const auto ToSpanTime = [&Snapshot](const int64 Nanoseconds)
	{
		return FMath::Clamp(Nanoseconds, Snapshot.StartUnixNanoseconds, Snapshot.EndUnixNanoseconds);
	};
	for (const FSpanEventSlot& Event : Snapshot.Events)
	{
		Snapshot.EventUnixNanoseconds.Add(ToSpanTime(GetAnchorAt(Event.Cycles).Convert(Event.Cycles)));
	}
	ESpanTimeFlags Flags = bClamped ? ESpanTimeFlags::Clamped : ESpanTimeFlags::None;
	// In the snapshot only. With several suspends since the last drain, a span overlapping the range from the earliest
	// to the last may cross any of them, so it is flagged.
	if (EarliestSuspendCycles != 0 && Snapshot.StartCycles < SuspendCycles && EarliestSuspendCycles <= Snapshot.EndCycles)
	{
		Flags |= ESpanTimeFlags::Suspended;
	}
	// A span started after the background note and ended after the foreground note still straddles the suspend.
	const bool bStraddles = SuspendCycles != 0 && Snapshot.StartCycles < SuspendEndCycles && SuspendCycles <= Snapshot.EndCycles
		&& !(SuspendCycles <= Snapshot.StartCycles && Snapshot.EndCycles < SuspendEndCycles);
	if (bStraddles)
	{
		if (!SuspendAnchor.IsValid() || EarliestSuspendCycles != 0 || SuspendCycles <= Snapshot.StartCycles)
		{
			// No event: no anchor from before the suspend gives it a time, or the span began after the background note.
		}
		else if (SuspendedEventName.IsValid())
		{
			FSpanEventSlot& Suspended = Snapshot.Events.AddDefaulted_GetRef();
			Suspended.Cycles = SuspendCycles;
			Suspended.Name = SuspendedEventName;
			Snapshot.EventUnixNanoseconds.Add(ToSpanTime(SuspendUnixNanoseconds));
		}
		else
		{
			// The flag still says the span straddles a suspend.
			SaturatingIncrement(Snapshot.NumDroppedEvents);
		}
		Flags |= ESpanTimeFlags::Suspended;
	}
	Snapshot.TimeFlags = Flags;
}

void FSpanPool::DetachExportList()
{
	// Acquire, pairing with each push's release. The list holds indices only: End() pushes a slot once per generation,
	// after setting Ended under the lock, and only Pump leaves Ended, so its state alone says it is the pushed span.
	uint32 Index = ExportHead.exchange(FSpanRecord::NoSlot, std::memory_order_acquire);
	Batch.Reset();
	BatchNext = 0;
	while (Index != FSpanRecord::NoSlot && Index < NumSlots && static_cast<uint32>(Batch.Num()) < NumSlots)
	{
		Batch.Add(Index);
		Index = GetRecord(Index).Next.load(std::memory_order_relaxed);
	}
	if (Index != FSpanRecord::NoSlot)
	{
		// Bounded, since a corrupted link may make a cycle. A link past the slots counts as left and ends the walk.
		uint32 NumLeft = 0;
		while (Index != FSpanRecord::NoSlot && NumLeft < NumSlots)
		{
			++NumLeft;
			if (Index >= NumSlots)
			{
				break;
			}
			Index = GetRecord(Index).Next.load(std::memory_order_relaxed);
		}
		ensureMsgf(false, TEXT("The export list is corrupted; the rest are not drained."));
		UE_ONLINE_TRACE_SPANPOOL_LOGFMT(Error, "export_list_corrupted", "NumSlots=[{num_slots}], Left=[{left}]",
			NumSlots, NumLeft);
	}
	Algo::Reverse(Batch);
}

void FSpanPool::FreeLocked(const uint32 SlotIndex, FSpanRecord& Record, const uint64 StateWord)
{
	ResetLocked(SlotIndex, Record);
	// Its generation moves on as it leaves Ended, so stale handles miss.
	Record.StateWord.store(FSpanRecord::PackState(FSpanRecord::GetGeneration(StateWord) + 1, ESpanSlotState::Free), std::memory_order_relaxed);
}

void FSpanPool::LinkFreed(const uint32 SlotIndex, uint32& First, uint32& Last)
{
	// Off every list now, so its link is the drain's to set.
	GetMutableRecord(SlotIndex).Next.store(First, std::memory_order_relaxed);
	First = SlotIndex;
	if (Last == FSpanRecord::NoSlot)
	{
		Last = SlotIndex;
	}
}

void FSpanPool::FreeBacklog()
{
	int32 NumHeld = Batch.Num() - BatchNext;
	if (BacklogLimit == 0 || NumHeld <= static_cast<int32>(BacklogLimit))
	{
		return;
	}
	uint32 FreedFirst = FSpanRecord::NoSlot;
	uint32 FreedLast = FSpanRecord::NoSlot;
	int32 Kept = BatchNext;
	const uint32 Epoch = ProcessEpoch.load(std::memory_order_relaxed);
	for (int32 BatchIndex = BatchNext; BatchIndex < Batch.Num(); ++BatchIndex)
	{
		const uint32 SlotIndex = Batch[BatchIndex];
		FSpanRecord& Record = GetMutableRecord(SlotIndex);
		bool bFreed = false;
		if (NumHeld > static_cast<int32>(BacklogLimit))
		{
			UE::TUniqueLock Lock(Record.Lock);
			const uint64 StateWord = Record.StateWord.load(std::memory_order_relaxed);
			// Only what no export and no replay needs: neither sampled nor kept, or claimed in an earlier process
			// epoch.
			const bool bStale = Record.ProcessEpoch != Epoch;
			if (FSpanRecord::GetState(StateWord) == ESpanSlotState::Ended
				&& (bStale || (Record.Flags != ETraceFlags::Sampled && !EnumHasAnyFlags(Record.RecordFlags, ESpanRecordFlags::Retained))))
			{
				FreeLocked(SlotIndex, Record, StateWord);
				bFreed = true;
				Counters.AddDrain(bStale ? ETracingDrainCounter::ForkDiscarded : ETracingDrainCounter::BacklogFreed);
			}
		}
		if (!bFreed)
		{
			Batch[Kept++] = SlotIndex;
			continue;
		}
		LinkFreed(SlotIndex, FreedFirst, FreedLast);
		--NumHeld;
	}
	Batch.SetNum(Kept, EAllowShrinking::No);
	if (FreedFirst != FSpanRecord::NoSlot)
	{
		PushFreeChain(FreedFirst, FreedLast);
	}
}

int32 FSpanPool::DrainEntries(const int32 BatchStart, const int32 BatchEnd)
{
	uint32 FreedFirst = FSpanRecord::NoSlot;
	uint32 FreedLast = FSpanRecord::NoSlot;
	int32 NumCopied = 0;
	// Changed only by a forked child's handler, under the drain lock unless its wait ran out, so once per batch is as
	// good as once per span.
	const uint32 Epoch = ProcessEpoch.load(std::memory_order_relaxed);
	const bool bHasSinks = !Sinks.IsEmpty();
	for (int32 BatchIndex = BatchStart; BatchIndex < BatchEnd; ++BatchIndex)
	{
		const uint32 SlotIndex = Batch[BatchIndex];
		FSpanRecord& Record = GetMutableRecord(SlotIndex);
		{
			UE::TDynamicUniqueLock Lock(Record.Lock);
			const uint64 StateWord = Record.StateWord.load(std::memory_order_relaxed);
			// Any other state means the list is broken: the slot is left as it is, and reported once unlocked.
			if (FSpanRecord::GetState(StateWord) != ESpanSlotState::Ended)
			{
				Lock.Unlock();
				ensureMsgf(false, TEXT("Pump found a slot on the export list that has not ended; it is left as it is. Slot=[%u], State=[%d]"),
					SlotIndex, static_cast<int32>(FSpanRecord::GetState(StateWord)));
				continue;
			}
			// Claimed in an earlier process epoch: the parent records it, so this child discards it.
			if (Record.ProcessEpoch != Epoch)
			{
				Counters.AddDrain(ETracingDrainCounter::ForkDiscarded);
			}
			else
			{
				Counters.AddDrain(bHasSinks ? ETracingDrainCounter::Drained : ETracingDrainCounter::FreedNoSink);
				const bool bSampled = Record.Flags == ETraceFlags::Sampled;
				Counters.NoteDrainedScope(Record.Scope, bSampled, bSampled || EnumHasAnyFlags(Record.RecordFlags, ESpanRecordFlags::Retained));
				CopyLocked(SlotIndex, Record, Snapshots[NumCopied++], ESnapshotCopy::ForSinks);
			}
			FreeLocked(SlotIndex, Record, StateWord);
		}
		LinkFreed(SlotIndex, FreedFirst, FreedLast);
	}
	// Freed before the batch's sinks run, which read only the snapshots, so a full drain gives slots back early.
	if (FreedFirst != FSpanRecord::NoSlot)
	{
		PushFreeChain(FreedFirst, FreedLast);
	}
	if (NumCopied > 0)
	{
		for (int32 SnapshotIndex = 0; SnapshotIndex < NumCopied; ++SnapshotIndex)
		{
			FSpanSnapshot& Snapshot = Snapshots[SnapshotIndex];
			StampTimes(Snapshot);
			// Counted here, from the stamped snapshot, so producers pay nothing for it.
			uint64 DroppedAttributes = Snapshot.NumDroppedAttributes;
			for (const FSpanEventSlot& Event : Snapshot.Events)
			{
				DroppedAttributes += Event.NumDroppedAttributes;
			}
			Counters.AddDrain(ETracingDrainCounter::DroppedAttributes, DroppedAttributes);
			Counters.AddDrain(ETracingDrainCounter::DroppedEvents, Snapshot.NumDroppedEvents);
		}
		DeliverRedacted(NumCopied);
		for (int32 SnapshotIndex = 0; SnapshotIndex < NumCopied; ++SnapshotIndex)
		{
			ScrubSnapshot(Snapshots[SnapshotIndex]);
		}
	}
	return NumCopied;
}

namespace
{
	/** To's storage is reserved for a full slot, so nothing allocates. */
	void CopySnapshotInto(const FSpanSnapshot& From, FSpanSnapshot& To)
	{
		To.SlotIndex = From.SlotIndex;
		To.Generation = From.Generation;
		To.State = From.State;
		To.TraceId = From.TraceId;
		To.SpanId = From.SpanId;
		To.ParentSpanId = From.ParentSpanId;
		To.Flags = From.Flags;
		To.RecordFlags = From.RecordFlags;
		To.Kind = From.Kind;
		To.Status = From.Status;
		To.Scope = From.Scope;
		To.Name = From.Name;
		To.ErrorCode = From.ErrorCode;
		To.StartCycles = From.StartCycles;
		To.EndCycles = From.EndCycles;
		To.ProcessEpoch = From.ProcessEpoch;
		To.NumDroppedAttributes = From.NumDroppedAttributes;
		To.NumDroppedEvents = From.NumDroppedEvents;
		To.NumTruncatedValues = From.NumTruncatedValues;
		To.NumRemovedValues = From.NumRemovedValues;
		To.StartUnixNanoseconds = From.StartUnixNanoseconds;
		To.EndUnixNanoseconds = From.EndUnixNanoseconds;
		To.TimeFlags = From.TimeFlags;
		To.PlayInEditorId = From.PlayInEditorId;
		To.Attributes.Reset();
		To.Attributes.Append(From.Attributes);
		To.EventAttributes.Reset();
		To.EventAttributes.Append(From.EventAttributes);
		To.Events.Reset();
		To.Events.Append(From.Events);
		To.EventUnixNanoseconds.Reset();
		To.EventUnixNanoseconds.Append(From.EventUnixNanoseconds);
		To.Values.Reset();
		To.Values.Append(From.Values);
	}

	ETracingDrainCounter GetRedactionCounter(const ETracingSink Sink, const ETracingRedactionCause Cause)
	{
		static_assert(NumTracingSinks == 2 && static_cast<int32>(ETracingRedactionCause::Count) == 5
			&& static_cast<int32>(ETracingDrainCounter::OtlpDroppedClass) == static_cast<int32>(ETracingDrainCounter::LogDroppedClass) + 5
			&& static_cast<int32>(ETracingDrainCounter::OtlpDroppedSchema) == static_cast<int32>(ETracingDrainCounter::OtlpDroppedClass) + 4,
			"The redaction counts are laid out per sink, then per cause.");
		return static_cast<ETracingDrainCounter>(static_cast<int32>(ETracingDrainCounter::LogDroppedClass) + static_cast<int32>(Sink) * 5 + static_cast<int32>(Cause));
	}
}

void FSpanPool::DeliverRedacted(const int32 Num)
{
	// With tracing suppressed: what a sink starts records nothing.
	FTracingSuppressionScope Suppressed;
	for (int32 SinkIndex = 0; SinkIndex < NumTracingSinks; ++SinkIndex)
	{
		const ETracingSink Kind = static_cast<ETracingSink>(SinkIndex);
		if (!Sinks.ContainsByPredicate([Kind](const ISpanSnapshotSink* const Sink) { return Sink->GetSink() == Kind; }))
		{
			continue;
		}
		TArray<FSpanSnapshot>& Copies = SinkCopies[SinkIndex];
		FTracingRedactionCounts Counts;
		for (int32 Index = 0; Index < Num; ++Index)
		{
			CopySnapshotInto(Snapshots[Index], Copies[Index]);
			Redactor.Redact(Kind, Copies[Index], Counts);
		}
		for (int32 Cause = 0; Cause < static_cast<int32>(ETracingRedactionCause::Count); ++Cause)
		{
			Counters.AddDrain(GetRedactionCounter(Kind, static_cast<ETracingRedactionCause>(Cause)), Counts.Dropped[Cause]);
		}
		const TConstArrayView<FSpanSnapshot> Redacted(Copies.GetData(), Num);
		for (ISpanSnapshotSink* const Sink : Sinks)
		{
			// Asked again: a sink that now declares another kind gets nothing from this copy.
			if (Sink->GetSink() == Kind)
			{
				Sink->ReceiveSnapshots(Redacted);
			}
		}
		for (int32 Index = 0; Index < Num; ++Index)
		{
			ScrubSnapshot(Copies[Index]);
		}
	}
}

int32 FSpanPool::Pump(const int32 MaxSpans, int32& OutNumTaken, bool& bOutSteppedAside)
{
	OutNumTaken = 0;
	bOutSteppedAside = false;
	if (!ensureMsgf(!IsDrainingThread(), TEXT("Pump was called under the drain lock, from a snapshot sink or code it calls; it drains nothing.")))
	{
		return 0;
	}
	if (NumBoundedDrainsWaiting.load(std::memory_order_relaxed) > 0)
	{
		bOutSteppedAside = true;
		return 0;
	}
	RunFaultHook(EFaultPoint::BeforeDrainLock, FSpanRecord::NoSlot);
	UE::TUniqueLock DrainGuard(DrainLock);
	RunFaultHook(EFaultPoint::AfterDrainLock, FSpanRecord::NoSlot);
	DrainThreadId.store(FPlatformTLS::GetCurrentThreadId(), std::memory_order_relaxed);
	int32 NumDrained = 0;
	{
		// What the drain and its hook call, a log line's output device included, records nothing.
		FTracingSuppressionScope Suppressed;
		NumDrained = DrainLocked(MaxSpans, OutNumTaken);
		if (AfterDrainHook)
		{
			AfterDrainHook();
		}
	}
	DrainThreadId.store(0, std::memory_order_relaxed);
	return NumDrained;
}

bool FSpanPool::TryPump(const double MaxWaitSeconds, int32& OutNumDrained)
{
	OutNumDrained = 0;
	if (!ensureMsgf(!IsDrainingThread(), TEXT("TryPump was called under the drain lock, from a snapshot sink or code it calls; it drains nothing.")))
	{
		return false;
	}
	NumBoundedDrainsWaiting.fetch_add(1, std::memory_order_relaxed);
	RunFaultHook(EFaultPoint::BeforeDrainLock, FSpanRecord::NoSlot);
	const bool bLocked = TryLockFor(DrainLock, MaxWaitSeconds);
	NumBoundedDrainsWaiting.fetch_sub(1, std::memory_order_relaxed);
	if (!bLocked)
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		DrainThreadId.store(0, std::memory_order_relaxed);
		DrainLock.Unlock();
	};
	RunFaultHook(EFaultPoint::AfterDrainLock, FSpanRecord::NoSlot);
	DrainThreadId.store(FPlatformTLS::GetCurrentThreadId(), std::memory_order_relaxed);
	FTracingSuppressionScope Suppressed;
	int32 NumTaken = 0;
	OutNumDrained = DrainLocked(TNumericLimits<int32>::Max(), NumTaken);
	if (AfterDrainHook)
	{
		AfterDrainHook();
	}
	return true;
}

bool FSpanPool::TryRunUnderDrainLock(const double MaxWaitSeconds, const TFunctionRef<void()> Run)
{
	if (!ensureMsgf(!IsDrainingThread(), TEXT("TryRunUnderDrainLock was called under the drain lock, from a snapshot sink or code it calls; it runs nothing.")))
	{
		return false;
	}
	if (!TryLockFor(DrainLock, MaxWaitSeconds))
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		DrainLock.Unlock();
	};
	Run();
	RunFaultHook(EFaultPoint::BeforeRunUnlock, FSpanRecord::NoSlot);
	return true;
}

int32 FSpanPool::DrainLocked(const int32 MaxSpans, int32& OutNumTaken)
{
	ApplyClockRequests();
	if (AnchoredHook && Anchor.IsValid())
	{
		AnchoredHook();
	}
	int32 NumDrained = 0;
	int32 NumTaken = 0;
	bool bDetached = false;
	while (NumTaken < MaxSpans)
	{
		if (BatchNext == Batch.Num())
		{
			// What an earlier, budgeted drain left over comes first.
			if (bDetached)
			{
				break;
			}
			DetachExportList();
			// A suspend that ended while the carried entries' sinks ran is taken before the new entries are stamped.
			if (bReturnedToForeground.load(std::memory_order_relaxed))
			{
				ApplyClockRequests();
			}
			FreeBacklog();
			bDetached = true;
			if (Batch.IsEmpty())
			{
				break;
			}
		}
		const int32 BatchStart = BatchNext;
		const int32 Num = FMath::Min3(Snapshots.Num(), Batch.Num() - BatchStart, MaxSpans - NumTaken);
		BatchNext += Num;
		NumTaken += Num;
		NumDrained += DrainEntries(BatchStart, BatchStart + Num);
	}
	NumCarried.store(static_cast<uint32>(Batch.Num() - BatchNext), std::memory_order_relaxed);
	OutNumTaken = NumTaken;
	return NumDrained;
}

bool FSpanPool::ReplayView(const double MaxWaitSeconds, TArray<FReplaySpan>& Spans, const TFunctionRef<void(TArray<FReplaySpan>& Spans)> Choose, const TFunctionRef<void(const FSpanSnapshot& Snapshot, bool bOpen)> Consume)
{
	if (!ensureMsgf(!IsDrainingThread(), TEXT("ReplayView was called under the drain lock, from a snapshot sink or code it calls; it copies nothing.")))
	{
		return false;
	}
	RunFaultHook(EFaultPoint::BeforeDrainLock, FSpanRecord::NoSlot);
	// Bounded: a drain stuck in a sink must not stop the failure report.
	if (!TryLockFor(DrainLock, MaxWaitSeconds))
	{
		return false;
	}
	ON_SCOPE_EXIT
	{
		DrainThreadId.store(0, std::memory_order_relaxed);
		DrainLock.Unlock();
	};
	DrainThreadId.store(FPlatformTLS::GetCurrentThreadId(), std::memory_order_relaxed);
	// Everything pending, so the newest ended spans are in the ring; the next drainer cycle publishes.
	int32 NumTaken = 0;
	DrainLocked(TNumericLimits<int32>::Max(), NumTaken);
	const auto IsInUse = [](const ESpanSlotState State)
	{
		return State == ESpanSlotState::Building || State == ESpanSlotState::Ended;
	};
	const uint32 Epoch = ProcessEpoch.load(std::memory_order_relaxed);
	for (uint32 Index = 0; Index < NumSlots && !Snapshots.IsEmpty(); ++Index)
	{
		const FSpanRecord& Record = GetRecord(Index);
		if (!IsInUse(FSpanRecord::GetState(Record.StateWord.load(std::memory_order_acquire))))
		{
			continue;
		}
		UE::TUniqueLock Lock(Record.Lock);
		const uint64 StateWord = Record.StateWord.load(std::memory_order_acquire);
		const ESpanSlotState State = FSpanRecord::GetState(StateWord);
		if (!IsInUse(State) || !EnumHasAnyFlags(Record.RecordFlags, ESpanRecordFlags::Watched) || Record.ProcessEpoch != Epoch)
		{
			continue;
		}
		const uint64 LastActive = State == ESpanSlotState::Building ? Record.StartCycles : FMath::Max(Record.StartCycles, Record.EndCycles);
		Spans.Add({ Record.TraceId, FSpanRecord::GetGeneration(StateWord), GetAnchorAt(LastActive).Peek(LastActive), Index });
	}
	// Caller code runs under no record lock.
	Choose(Spans);
	for (const FReplaySpan& Span : Spans)
	{
		// No drain uses it while this holds the drain lock.
		FSpanSnapshot& Snapshot = Snapshots[0];
		const FSpanRecord& Record = GetRecord(Span.SlotIndex);
		bool bOpen = false;
		{
			UE::TUniqueLock Lock(Record.Lock);
			const uint64 StateWord = Record.StateWord.load(std::memory_order_acquire);
			const ESpanSlotState State = FSpanRecord::GetState(StateWord);
			// An open span may end meanwhile, and is then copied ended; a freed or reused slot is not copied.
			if (!IsInUse(State) || FSpanRecord::GetGeneration(StateWord) != Span.Generation)
			{
				continue;
			}
			bOpen = State == ESpanSlotState::Building;
			CopyLocked(Span.SlotIndex, Record, Snapshot, ESnapshotCopy::ForReplay);
		}
		if (bOpen)
		{
			// It ends now for the copy only.
			Snapshot.EndCycles = FMath::Max(Snapshot.StartCycles, GetNowCycles());
		}
		StampTimes(Snapshot);
		FTracingRedactionCounts Dropped;
		Redactor.Redact(ETracingSink::Log, Snapshot, Dropped);
		Consume(Snapshot, bOpen);
		ScrubSnapshot(Snapshot);
	}
	return true;
}

bool FSpanPool::IsRecording(const FSpanRecordId Id) const
{
	return Id.Index < NumSlots && HoldsBuilding(GetRecord(Id.Index), Id);
}

void FSpanPool::WriteValueLocked(FSpanRecord& Record, uint8* const Values, const FAttributeValue& Value, const uint16 MaxBytes, FSpanAttributeSlot& Attribute, FTracingCounterBlock* const Counts) const
{
	// A replaced String's bytes are wiped, and given back when they are the last written; a new String that fits them
	// is written in their place.
	const uint16 OldOffset = Attribute.ValueOffset;
	const uint16 OldLength = Attribute.Type == EAttributeType::String ? Attribute.ValueLength : 0;
	bool bInPlace = false;
	if (OldLength > 0)
	{
		FMemory::Memzero(Values + OldOffset, OldLength);
		if (OldOffset + OldLength == Record.NumValueBytes)
		{
			Record.NumValueBytes = OldOffset;
		}
		else
		{
			bInPlace = true;
		}
	}
	Attribute.Type = Value.GetType();
	Attribute.Bits = 0;
	Attribute.ValueOffset = 0;
	Attribute.ValueLength = 0;
	switch (Value.GetType())
	{
	case EAttributeType::Bool:
		Attribute.Bits = Value.GetBool() ? 1 : 0;
		break;
	case EAttributeType::Int64:
		Attribute.Bits = static_cast<uint64>(Value.GetInt64());
		break;
	case EAttributeType::Double:
	{
		const double Double = Value.GetDouble();
		FMemory::Memcpy(&Attribute.Bits, &Double, sizeof(Double));
		break;
	}
	case EAttributeType::String:
	{
		// Only the cut by the limit reached first counts, on the block fetched before the lock.
		const int32 Cap = MaxBytes > 0 ? MaxBytes : FAttributeKey::MaxStringBytes;
		bool bCutByCap = false;
		bool bCutByRoom = false;
		const auto Write = [&Value, Cap, &bCutByCap, &bCutByRoom](uint8* const Out, const int32 Room)
		{
			bCutByCap = false;
			bCutByRoom = false;
			return Value.IsTcharString() ? EncodeUtf8(Value.GetTcharString(), Out, Room, Cap, bCutByCap, bCutByRoom)
				: CopyUtf8(Value.GetUtf8String(), Out, Room, Cap, bCutByCap, bCutByRoom);
		};
		if (bInPlace)
		{
			const int32 Written = Write(Values + OldOffset, OldLength);
			if (!bCutByRoom)
			{
				Attribute.ValueOffset = OldOffset;
				Attribute.ValueLength = static_cast<uint16>(Written);
			}
			else
			{
				FMemory::Memzero(Values + OldOffset, OldLength);
			}
		}
		if (!bInPlace || bCutByRoom)
		{
			const int32 Written = Write(Values + Record.NumValueBytes, MaxValueBytes - Record.NumValueBytes);
			Attribute.ValueOffset = Record.NumValueBytes;
			Attribute.ValueLength = static_cast<uint16>(Written);
			Record.NumValueBytes += static_cast<uint16>(Written);
		}
		if (bCutByCap)
		{
			SaturatingIncrement(Record.NumTruncatedValues);
			if (Counts)
			{
				Counts->Add(ETracingCounter::ByteCapCut);
			}
		}
		if (bCutByRoom)
		{
			SaturatingIncrement(Record.NumTruncatedValues);
			if (Counts)
			{
				Counts->Add(ETracingCounter::SpanRoomCut);
			}
		}
		break;
	}
	default:
		checkNoEntry();
		break;
	}
}

void FSpanPool::SetStatus(const FSpanRecordId Id, const ESpanStatus Status, const FAnsiStringView ErrorCode)
{
	FSpanRecord* const Record = FindBuilding(Id);
	if (!Record || Status == ESpanStatus::Unset)
	{
		return;
	}
	// Codes register before the lock, and not once the span is Ok; only a race with End registers one no span keeps.
	// The status is read under the lock, on this path only.
	FErrorCodeId Code;
	bool bNotText = false;
	if (Status == ESpanStatus::Error && !ErrorCode.IsEmpty())
	{
		bool bFinal = false;
		{
			UE::TUniqueLock Lock(Record->Lock);
			bFinal = Record->Status == ESpanStatus::Ok || !HoldsBuilding(*Record, Id);
		}
		if (bFinal)
		{
			return;
		}
		// Checked whole and before it registers: an entry lasts as long as the process, and a message may hold personal
		// data.
		bNotText = !IsErrorCodeText(ErrorCode);
		if (!bNotText)
		{
			if (ErrorCode.Len() > ErrorTypeKey.GetMaxBytes())
			{
				Counters.GetThreadBlock().Add(ETracingCounter::ByteCapCut);
			}
			Code = Registry.RegisterErrorCode(ErrorCode.Left(ErrorTypeKey.GetMaxBytes()));
		}
	}
	RunFaultHook(EFaultPoint::BeforeRecordLock, Id.Index);
	UE::TUniqueLock Lock(Record->Lock);
	if (!HoldsBuilding(*Record, Id) || Record->Status == ESpanStatus::Ok)
	{
		return;
	}
	Record->Status = Status;
	Record->ErrorCode = Code;
	EnumRemoveFlags(Record->RecordFlags, ESpanRecordFlags::ErrorCodeNotText);
	EnumAddFlags(Record->RecordFlags, bNotText ? ESpanRecordFlags::ErrorCodeNotText : ESpanRecordFlags::None);
}

void FSpanPool::End(const FSpanRecordId Id)
{
	FSpanRecord* const Record = FindBuilding(Id);
	if (!Record)
	{
		return;
	}
	RunFaultHook(EFaultPoint::BeforeRecordLock, Id.Index);
	{
		UE::TUniqueLock Lock(Record->Lock);
		// The advisory read above may be stale.
		if (!HoldsBuilding(*Record, Id))
		{
			return;
		}
		// Read under the lock, so a span's end is never before a write the lock ordered ahead of it.
		Record->EndCycles = GetNowCycles();
		Record->StateWord.store(FSpanRecord::PackState(Id.Generation, ESpanSlotState::Ended), std::memory_order_release);
	}
	PushExport(Id.Index);
}

void FSpanPool::SetAttribute(const FSpanRecordId Id, const FSpanAttribute& Attribute)
{
	FSpanRecord* const Record = FindBuilding(Id);
	if (!Record)
	{
		return;
	}
	// A key the registry refuses is counted there and on the span.
	const FAttributeKeyId Key = FTraceNameCache::GetDeclaredKey(Registry, Attribute.GetKey());
	const FAttributeValue& Value = Attribute.GetValue();
	// Fetched before the lock: a first fetch may allocate its thread-local slot.
	FTracingCounterBlock* const Counts = Value.GetType() == EAttributeType::String ? &Counters.GetThreadBlock() : nullptr;
	RunFaultHook(EFaultPoint::BeforeRecordLock, Id.Index);
	UE::TUniqueLock Lock(Record->Lock);
	if (!HoldsBuilding(*Record, Id))
	{
		return;
	}
	if (!Key.IsValid())
	{
		SaturatingIncrement(Record->NumDroppedAttributes);
		return;
	}
	if (Value.GetType() != Attribute.GetKey().GetType())
	{
		SaturatingIncrement(Record->NumDroppedAttributes);
		return;
	}
	FSpanAttributeSlot* const Attributes = GetAttributes(Id.Index);
	FSpanAttributeSlot* Kept = MakeArrayView(Attributes, Record->NumAttributes).FindByPredicate([Key](const FSpanAttributeSlot& Candidate)
	{
		return Candidate.Key == Key;
	});
	if (!Kept)
	{
		// The span's attributes fill its storage from the start and its events' from the end.
		if (Record->NumAttributes + Record->NumEventAttributes >= MaxAttributes)
		{
			SaturatingIncrement(Record->NumDroppedAttributes);
			return;
		}
		Kept = &Attributes[Record->NumAttributes++];
		Kept->Key = Key;
	}
	WriteValueLocked(*Record, GetValues(Id.Index), Value, Attribute.GetKey().GetMaxBytes(), *Kept, Counts);
}

void FSpanPool::AddEvent(const FSpanRecordId Id, const FSpanName Name, const TConstArrayView<FSpanAttribute> Attributes)
{
	FSpanRecord* const Record = FindBuilding(Id);
	if (!Record)
	{
		return;
	}
	const uint64 Cycles = GetNowCycles();
	// Literal names intern once per process, before the lock, whether or not this event is kept. A refused name drops
	// the event, counted there and on the span.
	const FEventNameId FoundName = Registry.Find<ETraceNamePartition::EventName>(Name.GetLiteral());
	const FEventNameId EventName = FoundName.IsValid() ? FoundName : Registry.RegisterEventName(Name.GetLiteral());
	if (!EventName.IsValid())
	{
		RunFaultHook(EFaultPoint::BeforeRecordLock, Id.Index);
		UE::TUniqueLock Lock(Record->Lock);
		if (HoldsBuilding(*Record, Id))
		{
			SaturatingIncrement(Record->NumDroppedEvents);
		}
		return;
	}
	const int32 NumInterned = FMath::Min(Attributes.Num(), MaxEventWriteAttributes);
	FAttributeKeyId Keys[MaxEventWriteAttributes];
	for (int32 Index = 0; Index < NumInterned; ++Index)
	{
		Keys[Index] = FTraceNameCache::GetDeclaredKey(Registry, Attributes[Index].GetKey());
	}
	// Fetched before the lock, as in SetAttribute.
	FTracingCounterBlock* const Counts = Attributes.ContainsByPredicate([](const FSpanAttribute& Each) { return Each.GetValue().GetType() == EAttributeType::String; })
		? &Counters.GetThreadBlock() : nullptr;
	RunFaultHook(EFaultPoint::BeforeRecordLock, Id.Index);

	UE::TUniqueLock Lock(Record->Lock);
	if (!HoldsBuilding(*Record, Id))
	{
		return;
	}
	if (Record->NumEvents >= MaxEvents)
	{
		SaturatingIncrement(Record->NumDroppedEvents);
		return;
	}
	FSpanEventSlot& Event = GetEvents(Id.Index)[Record->NumEvents++];
	Event.Cycles = Cycles;
	Event.Name = EventName;
	Event.FirstAttribute = Record->NumEventAttributes;
	Event.NumAttributes = 0;
	Event.NumDroppedAttributes = 0;
	FSpanAttributeSlot* const SlotAttributes = GetAttributes(Id.Index);
	const auto GetEventAttribute = [this, SlotAttributes](const int32 EventAttribute) -> FSpanAttributeSlot&
	{
		return SlotAttributes[GetEventAttributeIndex(EventAttribute)];
	};
	// Those past the ones interned before the lock are dropped and counted.
	SaturatingAdd(Event.NumDroppedAttributes, Attributes.Num() - NumInterned);
	for (int32 Index = 0; Index < NumInterned; ++Index)
	{
		const FSpanAttribute& Attribute = Attributes[Index];
		if (!Keys[Index].IsValid())
		{
			SaturatingIncrement(Event.NumDroppedAttributes);
			continue;
		}
		if (Attribute.GetValue().GetType() != Attribute.GetKey().GetType())
		{
			SaturatingIncrement(Event.NumDroppedAttributes);
			continue;
		}
		// A key repeated within the event keeps its last value.
		FSpanAttributeSlot* Kept = nullptr;
		for (int32 KeptIndex = 0; KeptIndex < Event.NumAttributes; ++KeptIndex)
		{
			FSpanAttributeSlot& Candidate = GetEventAttribute(Event.FirstAttribute + KeptIndex);
			if (Candidate.Key == Keys[Index])
			{
				Kept = &Candidate;
				break;
			}
		}
		if (!Kept)
		{
			if (Event.NumAttributes >= MaxAttributesPerEvent || Record->NumAttributes + Record->NumEventAttributes >= MaxAttributes)
			{
				SaturatingIncrement(Event.NumDroppedAttributes);
				continue;
			}
			Kept = &GetEventAttribute(Record->NumEventAttributes++);
			++Event.NumAttributes;
			Kept->Key = Keys[Index];
		}
		WriteValueLocked(*Record, GetValues(Id.Index), Attribute.GetValue(), Attribute.GetKey().GetMaxBytes(), *Kept, Counts);
	}
}

#if !UE_BUILD_SHIPPING
namespace
{
	const TCHAR* LexToString(const ESpanSlotState State)
	{
		switch (State)
		{
		case ESpanSlotState::Free:
			return TEXT("Free");
		case ESpanSlotState::Building:
			return TEXT("Building");
		case ESpanSlotState::Ended:
			return TEXT("Ended");
		default:
			return TEXT("Unknown");
		}
	}

	/** A Sensitive key's value never leaves the process, so only its size is shown. */
	void AppendAttributes(FStringBuilderBase& Text, const FTraceNameRegistry& Registry, const FSpanSnapshot& Snapshot, const TConstArrayView<FSpanAttributeSlot> Attributes)
	{
		for (int32 Index = 0; Index < Attributes.Num(); ++Index)
		{
			const FSpanAttributeSlot& Attribute = Attributes[Index];
			if (Index > 0)
			{
				Text << TEXT(", ");
			}
			Text << Registry.Resolve(Attribute.Key);
			Text << TEXT('=');
			EAttributeType KeyType = EAttributeType::Bool;
			EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
			if (Registry.ResolveAttributeKey(Attribute.Key, KeyType, Sensitivity) && Sensitivity == EAttributeSensitivity::Sensitive)
			{
				const int32 NumBytes = Attribute.Type == EAttributeType::String ? Attribute.ValueLength : Attribute.Type == EAttributeType::Bool ? 1 : 8;
				Text << TEXT("<sensitive, ") << NumBytes << TEXT(" bytes>");
				continue;
			}
			switch (Attribute.Type)
			{
			case EAttributeType::Bool:
				Text << (Attribute.Bits != 0);
				break;
			case EAttributeType::Int64:
				Text << static_cast<int64>(Attribute.Bits);
				break;
			case EAttributeType::Double:
			{
				double Value = 0.0;
				FMemory::Memcpy(&Value, &Attribute.Bits, sizeof(Value));
				Text << FString::SanitizeFloat(Value);
				break;
			}
			case EAttributeType::String:
			{
				Text << TEXT('"') << Snapshot.GetString(Attribute) << TEXT('"');
				break;
			}
			default:
				Text << TEXT("?");
				break;
			}
		}
	}
}

FString FSpanPool::DescribeSlot(const uint32 SlotIndex) const
{
	TStringBuilder<512> Text;
	Text << TEXT("Slot=[") << SlotIndex << TEXT("]");
	FSpanSnapshot Snapshot;
	if (!CopySlot(SlotIndex, Snapshot))
	{
		Text << TEXT(" is beyond the pool's slots. NumSlots=[") << NumSlots << TEXT("]");
		ScrubSnapshot(Snapshot);
		return FString(Text.ToView());
	}
	// Formatted from the copy, with the record lock released.
	Text << TEXT(" State=[") << LexToString(Snapshot.State) << TEXT("] Generation=[") << Snapshot.Generation;
	Text << TEXT("] TraceId=[") << LexToString(Snapshot.TraceId);
	Text << TEXT("] SpanId=[") << LexToString(Snapshot.SpanId);
	Text << TEXT("] ParentSpanId=[") << LexToString(Snapshot.ParentSpanId);
	Text << TEXT("] Sampled=[") << EnumHasAnyFlags(Snapshot.Flags, ETraceFlags::Sampled);
	Text << TEXT("] Scope=[") << Registry.Resolve(Snapshot.Scope);
	Text << TEXT("] Name=[") << Registry.Resolve(Snapshot.Name);
	Text << TEXT("] Kind=[") << LexToString(Snapshot.Kind) << TEXT("] Status=[") << LexToString(Snapshot.Status);
	Text << TEXT("] ErrorCode=[") << Registry.Resolve(Snapshot.ErrorCode);
	Text << TEXT("] StartCycles=[") << Snapshot.StartCycles << TEXT("] EndCycles=[") << Snapshot.EndCycles;
	Text << TEXT("] Attributes=[");
	AppendAttributes(Text, Registry, Snapshot, Snapshot.Attributes);
	Text << TEXT("] Events=[");
	for (int32 Index = 0; Index < Snapshot.Events.Num(); ++Index)
	{
		const FSpanEventSlot& Event = Snapshot.Events[Index];
		if (Index > 0)
		{
			Text << TEXT(", ");
		}
		Text << Registry.Resolve(Event.Name);
		Text << TEXT('{');
		AppendAttributes(Text, Registry, Snapshot, TConstArrayView<FSpanAttributeSlot>(Snapshot.EventAttributes).Mid(Event.FirstAttribute, Event.NumAttributes));
		Text << TEXT('}');
	}
	Text << TEXT("] Dropped=[Attributes ") << Snapshot.NumDroppedAttributes << TEXT(", Events ") << Snapshot.NumDroppedEvents;
	Text << TEXT("] Truncated=[") << Snapshot.NumTruncatedValues << TEXT("]");
	// Its values, Sensitive ones included, leave nothing in the memory freed after.
	ScrubSnapshot(Snapshot);
	return FString(Text.ToView());
}
#endif

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_SPANPOOL_LOGFMT
