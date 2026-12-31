// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/Test/RecordingTraceProvider.h"

#include "Algo/AnyOf.h"
#include "Algo/Count.h"
#include "Algo/Find.h"
#include "Async/UniqueLock.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/AssertionMacros.h"
#include "Templates/Tuple.h"

#include <atomic>

namespace UE::Online::Trace::Test
{

namespace
{
	FString ToRecordedName(const FSpanName Name)
	{
		return FString(Name.GetLiteral());
	}

	FRecordedValue ToRecordedValue(const FAttributeValue& Value)
	{
		switch (Value.GetType())
		{
		case EAttributeType::Bool:
			return FRecordedValue(TInPlaceType<bool>(), Value.GetBool());
		case EAttributeType::Int64:
			return FRecordedValue(TInPlaceType<int64>(), Value.GetInt64());
		case EAttributeType::Double:
			return FRecordedValue(TInPlaceType<double>(), Value.GetDouble());
		case EAttributeType::String:
			return FRecordedValue(TInPlaceType<FString>(), Value.IsTcharString() ? FString(Value.GetTcharString()) : FString(Value.GetUtf8String()));
		default:
			checkNoEntry();
			return FRecordedValue();
		}
	}

	bool HasName(const FString& RecordName, const FAnsiStringView Name)
	{
		return FStringView(RecordName).Equals(Name, ESearchCase::CaseSensitive);
	}

	/** The element of Records named exactly Name, or null; const when Records is. */
	template <typename ArrayType>
	auto* FindByName(ArrayType& Records, const FAnsiStringView Name)
	{
		return Algo::FindByPredicate(Records, [Name](const auto& Record)
		{
			return HasName(Record.Name, Name);
		});
	}

	/** Serial in big-endian order in the id's last eight bytes. */
	template <typename IdType>
	IdType MakeIdFromSerial(const uint64 Serial)
	{
		static_assert(IdType::NumBytes >= sizeof(uint64));
		uint8 Bytes[IdType::NumBytes] = {};
		for (int32 Index = 0; Index < static_cast<int32>(sizeof(uint64)); ++Index)
		{
			Bytes[IdType::NumBytes - 1 - Index] = static_cast<uint8>(Serial >> (8 * Index));
		}
		return IdType(Bytes);
	}

	/** Writes Attribute, replacing the value of a key already there; false when a new key does not fit. */
	bool WriteAttribute(TArray<FRecordedAttribute>& Attributes, const FSpanAttribute& Attribute, const int32 MaxAttributes)
	{
		const FAttributeKey& Key = Attribute.GetKey();
		if (FRecordedAttribute* const Existing = FindByName(Attributes, Key.GetName()))
		{
			FRecordedValue Value = ToRecordedValue(Attribute.GetValue());
			// Two declarations of one name would merge here unseen, so a test is told.
			ensureMsgf(Existing->Value.GetIndex() == Value.GetIndex() && Existing->Sensitivity == Key.GetSensitivity(),
				TEXT("Attribute key %s is declared with another type or sensitivity than the value stored under that name."), *FString(Key.GetName()));
			Existing->Value = MoveTemp(Value);
			return true;
		}
		if (Attributes.Num() >= MaxAttributes)
		{
			return false;
		}
		Attributes.Add(FRecordedAttribute{ FString(Key.GetName()), Key.GetSensitivity(), ToRecordedValue(Attribute.GetValue()) });
		return true;
	}

	/** One bit per ordinal held by a live recorder, so two live recorders never share one. */
	std::atomic<uint64> GLiveOrdinals = 0;

	constexpr int32 MaxLiveRecorders = 64;
	constexpr int32 SerialPrefixShift = 56;
	constexpr uint64 SerialPrefixMask = TNumericLimits<uint64>::Max() << SerialPrefixShift;

	/** Takes the lowest ordinal no live recorder holds. */
	int32 ClaimOrdinal()
	{
		uint64 Held = GLiveOrdinals.load(std::memory_order_relaxed);
		for (;;)
		{
			if (Held == TNumericLimits<uint64>::Max())
			{
				LowLevelFatalError(TEXT("More than %d recording trace providers alive at once."), MaxLiveRecorders);
			}
			const int32 Free = static_cast<int32>(FMath::CountTrailingZeros64(~Held));
			if (GLiveOrdinals.compare_exchange_weak(Held, Held | (uint64(1) << Free), std::memory_order_relaxed))
			{
				return Free;
			}
		}
	}
}

FRecordingTraceProvider::FRecordingTraceProvider()
	: Ordinal(ClaimOrdinal())
	, SerialPrefix(static_cast<uint64>(Ordinal) << SerialPrefixShift)
{
}

FRecordingTraceProvider::~FRecordingTraceProvider()
{
	checkf(GetTraceProvider() != this, TEXT("A recording trace provider was destroyed while installed."));
	const int32 NumLive = GetNumLiveSpans();
	if (NumLive != 0)
	{
		LowLevelFatalError(TEXT("A recording trace provider was destroyed with %d spans still live; end every span before it goes, since a later End() would reach freed memory."), NumLive);
	}
	for (std::atomic<std::atomic<uint64>*>& Chunk : SlotStates)
	{
		delete[] Chunk.load(std::memory_order_relaxed);
	}
	GLiveOrdinals.fetch_and(~(uint64(1) << Ordinal), std::memory_order_relaxed);
}

void FRecordingTraceProvider::SetScopeEnabled(const FAnsiStringView ScopeName, const bool bEnabled)
{
	{
		UE::TUniqueLock Lock(Mutex);
		if (FScopeSetting* const Setting = FindByName(ScopeSettings, ScopeName))
		{
			Setting->bEnabled = bEnabled;
		}
		else
		{
			ScopeSettings.Add(FScopeSetting{ FString(ScopeName), bEnabled });
		}
	}
	RefreshScopesIfInstalled();
}

void FRecordingTraceProvider::SetAllScopesEnabled(const bool bEnabled)
{
	{
		UE::TUniqueLock Lock(Mutex);
		ScopeSettings.Reset();
		bScopesEnabledByDefault = bEnabled;
	}
	RefreshScopesIfInstalled();
}

void FRecordingTraceProvider::SetRootsSampled(const bool bSampled)
{
	UE::TUniqueLock Lock(Mutex);
	bRootsSampled = bSampled;
}

void FRecordingTraceProvider::SetPerSpanCapacity(const int32 MaxAttributes, const int32 MaxEvents)
{
	ensureMsgf(MaxAttributes >= 0 && MaxEvents >= 0, TEXT("A recorder's per-span capacity was set below zero; it is taken as zero."));
	UE::TUniqueLock Lock(Mutex);
	MaxAttributesPerSpan = FMath::Max(MaxAttributes, 0);
	MaxEventsPerSpan = FMath::Max(MaxEvents, 0);
}

void FRecordingTraceProvider::SetMaxSpans(const int32 InMaxSpans)
{
	ensureMsgf(InMaxSpans >= 0, TEXT("A recorder's span capacity was set below zero; it is taken as zero."));
	UE::TUniqueLock Lock(Mutex);
	MaxSpans = FMath::Max(InMaxSpans, 0);
}

TArray<FRecordedSpan> FRecordingTraceProvider::GetSpans() const
{
	UE::TUniqueLock Lock(Mutex);
	TArray<FRecordedSpan> Copies;
	Copies.Reserve(Spans.Num());
	for (const TUniquePtr<FRecordedSpan>& Span : Spans)
	{
		Copies.Add(*Span);
	}
	return Copies;
}

int32 FRecordingTraceProvider::GetNumSpans() const
{
	UE::TUniqueLock Lock(Mutex);
	return Spans.Num();
}

const FRecordedSpan* FRecordingTraceProvider::FindSpan(const FAnsiStringView SpanName) const
{
	UE::TUniqueLock Lock(Mutex);
	const TUniquePtr<FRecordedSpan>* const Found = Algo::FindByPredicate(Spans, [SpanName](const TUniquePtr<FRecordedSpan>& Span)
	{
		return HasName(Span->Name, SpanName);
	});
	return Found ? Found->Get() : nullptr;
}

const FRecordedSpan* FRecordingTraceProvider::FindSpan(const FSpanContext& Context) const
{
	if (!Context.IsValid())
	{
		return nullptr;
	}
	UE::TUniqueLock Lock(Mutex);
	// Ids only: FSpanContext's == also compares flags and origin.
	const TUniquePtr<FRecordedSpan>* const Found = Algo::FindByPredicate(Spans, [&Context](const TUniquePtr<FRecordedSpan>& Span)
	{
		return Span->Context.GetTraceId() == Context.GetTraceId() && Span->Context.GetSpanId() == Context.GetSpanId();
	});
	return Found ? Found->Get() : nullptr;
}

TArray<FRecordedSpan> FRecordingTraceProvider::GetChildren(const FRecordedSpan& Parent) const
{
	UE::TUniqueLock Lock(Mutex);
	TArray<FRecordedSpan> Children;
	for (const TUniquePtr<FRecordedSpan>& Span : Spans)
	{
		if (Span->ParentSpanId == Parent.Context.GetSpanId() && Span->Context.GetTraceId() == Parent.Context.GetTraceId())
		{
			Children.Add(*Span);
		}
	}
	return Children;
}

int32 FRecordingTraceProvider::GetNumDroppedSpans() const
{
	UE::TUniqueLock Lock(Mutex);
	return NumDroppedSpans;
}

int32 FRecordingTraceProvider::GetNumDroppedReservations() const
{
	UE::TUniqueLock Lock(Mutex);
	return NumDroppedReservations;
}

int32 FRecordingTraceProvider::GetNumLiveSpans() const
{
	UE::TUniqueLock Lock(Mutex);
	const int32 NumLive = static_cast<int32>(Algo::CountIf(Spans, [](const TUniquePtr<FRecordedSpan>& Span)
	{
		return !Span->bEnded;
	}));
	return NumLive + LiveSpansBeforeReset.Num();
}

void FRecordingTraceProvider::Reset()
{
	UE::TUniqueLock Lock(Mutex);
	for (int32 Index = 0; Index < Spans.Num(); ++Index)
	{
		if (!Spans[Index]->bEnded)
		{
			LiveSpansBeforeReset.Add(MakeTuple(static_cast<uint32>(Index), Generation));
			GetOrMakeSlotState(Index).store(0, std::memory_order_release);
		}
	}
	Spans.Reset();
	NumDroppedSpans = 0;
	// Never 0, the state of a slot with no span.
	Generation = Generation == FSpanRecordId::MaxGeneration ? 1 : Generation + 1;
}

FSpanId FRecordingTraceProvider::MakeSpanId(const uint64 Serial)
{
	return MakeIdFromSerial<FSpanId>(Serial);
}

FTraceId FRecordingTraceProvider::MakeTraceId(const uint64 Serial)
{
	return MakeIdFromSerial<FTraceId>(Serial);
}

bool FRecordingTraceProvider::ShouldEnableScope(const FTraceScope& Scope) const
{
	UE::TUniqueLock Lock(Mutex);
	const FScopeSetting* const Setting = FindByName(ScopeSettings, Scope.GetName());
	return Setting ? Setting->bEnabled : bScopesEnabledByDefault;
}

FSpanHandle FRecordingTraceProvider::StartSpan(const FSpanStartRequest& Request)
{
	UE::TUniqueLock Lock(Mutex);
	const FSpanContext& Parent = Request.Parent;
	const bool bHasParent = Parent.IsValid();
	if (bHasParent)
	{
		// A parent from another recorder, or made by hand, may hold ids a later serial makes; no span ever takes them.
		ReserveSerialOf(Parent.GetTraceId().GetBytes());
		ReserveSerialOf(Parent.GetSpanId().GetBytes());
	}
	// The parent's span id is skipped even when the full set could not reserve it: its child never takes it.
	uint64 Serial = SerialPrefix | NextSerial++;
	while (ReservedSerials.Remove(Serial) != 0 || (bHasParent && MakeSpanId(Serial) == Parent.GetSpanId()))
	{
		Serial = SerialPrefix | NextSerial++;
	}
	const FTraceId TraceId = bHasParent ? Parent.GetTraceId() : MakeTraceId(Serial);

	if (Spans.Num() >= FMath::Min(MaxSpans, MaxStoredSpans))
	{
		++NumDroppedSpans;
		const ETraceFlags DroppedFlags = Parent.IsSampled() ? ETraceFlags::Sampled : ETraceFlags::None;
		return MakeSpanHandle(FSpanContext(TraceId, MakeSpanId(Serial), DroppedFlags));
	}

	// A local or trusted parent's sampling decision is inherited; a new trace, or a parent from an untrusted peer,
	// is decided here by SetRootsSampled.
	const bool bSampled = bHasParent && !Parent.IsFromUntrustedPeer() ? Parent.IsSampled() : bRootsSampled;
	// Recorded here, as the pool's spans are, so a child of this span reads its parent as recording.
	const FSpanContext Context = Private::FSpanAccess::WithLocalFlags(FSpanContext(TraceId, MakeSpanId(Serial), bSampled ? ETraceFlags::Sampled : ETraceFlags::None), ESpanLocalFlags::Recorded);

	TUniquePtr<FRecordedSpan> Span = MakeUnique<FRecordedSpan>();
	Span->Scope = FString(Request.Scope.GetName());
	Span->Name = ToRecordedName(Request.Name);
	Span->Kind = Request.Kind;
	Span->Context = Context;
	// An invalid parent is all zero, so a root gets no parent id and no remote parent.
	Span->ParentSpanId = Parent.GetSpanId();
	Span->bRemoteParent = Parent.IsRemote();
	const int32 Index = Spans.Add(MoveTemp(Span));
	GetOrMakeSlotState(Index).store(Generation, std::memory_order_release);
	return MakeSpanHandle(Context, *this, FSpanRecordId{ static_cast<uint32>(Index), Generation });
}

bool FRecordingTraceProvider::IsRecording(const FSpanRecordId Id) const
{
	// Lock-free: a stale handle reads its slot's newer generation, or 0 once the span ended, and never matches.
	if (Id.Index >= static_cast<uint32>(MaxStoredSpans))
	{
		return false;
	}
	const std::atomic<uint64>* const Chunk = SlotStates[Id.Index / SlotsPerChunk].load(std::memory_order_acquire);
	return Chunk && Chunk[Id.Index % SlotsPerChunk].load(std::memory_order_acquire) == Id.Generation;
}

void FRecordingTraceProvider::SetAttribute(const FSpanRecordId Id, const FSpanAttribute& Attribute)
{
	UE::TUniqueLock Lock(Mutex);
	if (FRecordedSpan* const Span = FindLiveSpan(Id))
	{
		if (!WriteAttribute(Span->Attributes, Attribute, MaxAttributesPerSpan))
		{
			++Span->NumDroppedAttributes;
		}
	}
}

void FRecordingTraceProvider::AddEvent(const FSpanRecordId Id, const FSpanName Name, const TConstArrayView<FSpanAttribute> Attributes)
{
	UE::TUniqueLock Lock(Mutex);
	FRecordedSpan* const Span = FindLiveSpan(Id);
	if (!Span)
	{
		return;
	}
	if (Span->Events.Num() >= MaxEventsPerSpan)
	{
		++Span->NumDroppedEvents;
		return;
	}

	FRecordedEvent& Event = Span->Events.AddDefaulted_GetRef();
	Event.Name = ToRecordedName(Name);
	for (const FSpanAttribute& Attribute : Attributes)
	{
		WriteAttribute(Event.Attributes, Attribute, Unlimited);
	}
}

void FRecordingTraceProvider::SetStatus(const FSpanRecordId Id, const ESpanStatus Status, const FAnsiStringView ErrorCode)
{
	UE::TUniqueLock Lock(Mutex);
	FRecordedSpan* const Span = FindLiveSpan(Id);
	if (!Span || Span->Status == ESpanStatus::Ok)
	{
		return;
	}

	switch (Status)
	{
	case ESpanStatus::Ok:
		Span->Status = Status;
		Span->ErrorCode.Reset();
		break;
	case ESpanStatus::Error:
		Span->Status = Status;
		Span->ErrorCode = FString(ErrorCode);
		break;
	case ESpanStatus::Unset:
	default:
		break;
	}
}

void FRecordingTraceProvider::End(const FSpanRecordId Id)
{
	UE::TUniqueLock Lock(Mutex);
	if (Id.Generation != Generation)
	{
		LiveSpansBeforeReset.Remove(MakeTuple(Id.Index, Id.Generation));
		return;
	}
	if (FRecordedSpan* const Span = FindLiveSpan(Id))
	{
		Span->bEnded = true;
		GetOrMakeSlotState(static_cast<int32>(Id.Index)).store(0, std::memory_order_release);
	}
}

std::atomic<uint64>& FRecordingTraceProvider::GetOrMakeSlotState(const int32 Index)
{
	std::atomic<std::atomic<uint64>*>& ChunkPointer = SlotStates[Index / SlotsPerChunk];
	std::atomic<uint64>* Chunk = ChunkPointer.load(std::memory_order_relaxed);
	if (!Chunk)
	{
		Chunk = new std::atomic<uint64>[SlotsPerChunk]();
		ChunkPointer.store(Chunk, std::memory_order_release);
	}
	return Chunk[Index % SlotsPerChunk];
}

void FRecordingTraceProvider::ReserveSerialOf(const TConstArrayView<uint8> IdBytes)
{
	// Only an id made from a serial, its leading bytes zero, can be made again, and only from a serial not yet used.
	const int32 NumLeadingBytes = IdBytes.Num() - static_cast<int32>(sizeof(uint64));
	if (Algo::AnyOf(IdBytes.Left(NumLeadingBytes), [](const uint8 Byte) { return Byte != 0; }))
	{
		return;
	}
	uint64 Serial = 0;
	for (const uint8 Byte : IdBytes.RightChop(NumLeadingBytes))
	{
		Serial = (Serial << 8) | Byte;
	}
	if ((Serial & SerialPrefixMask) == SerialPrefix && (Serial & ~SerialPrefixMask) >= NextSerial && !ReservedSerials.Contains(Serial))
	{
		// Bounded, as nothing else limits it: a full set drops the reservation and counts it.
		if (ReservedSerials.Num() < MaxReservedSerials)
		{
			ReservedSerials.Add(Serial);
		}
		else
		{
			++NumDroppedReservations;
		}
	}
}

FRecordedSpan* FRecordingTraceProvider::FindLiveSpan(const FSpanRecordId Id)
{
	const int32 Index = static_cast<int32>(Id.Index);
	if (Id.Generation != Generation || !Spans.IsValidIndex(Index) || Spans[Index]->bEnded)
	{
		return nullptr;
	}
	return Spans[Index].Get();
}

void FRecordingTraceProvider::RefreshScopesIfInstalled() const
{
	// Called without the lock held: the registry asks ShouldEnableScope, which takes it.
	if (GetTraceProvider() == this)
	{
		RefreshTraceScopes();
	}
}

} // UE::Online::Trace::Test
