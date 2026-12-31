// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingRedactor.h"

#include "Algo/AllOf.h"
#include "Logging/StructuredLog.h"
#include "Online/Trace/OnlineTracingLog.h"
#include "Containers/StringConv.h"
#include "HAL/UnrealMemory.h"
#include "Misc/Char.h"
#include "Online/Trace/SpanPool.h"

#include <atomic>
#include <initializer_list>

// FTracingRedactor: schema overrides it ignores.
#define UE_ONLINE_TRACE_REDACTOR_LOGFMT(Level, EventName, Fmt, ...) \
	UE_ONLINE_TRACE_LOGFMT_IMPL(Level, "Redactor", EventName, Fmt, ##__VA_ARGS__)

namespace UE::Online::Trace
{

namespace
{
	static_assert(static_cast<uint32>(ETracingDisposition::Keep) == 0 && static_cast<uint32>(ETracingDisposition::Drop) == 1, "A cache entry holds the disposition in one bit.");
	static_assert(static_cast<uint32>(ETracingRedactionCause::Count) <= 0x7F, "A cache entry holds the cause in seven bits.");

	/** The schema epoch above the cause and the disposition. */
	constexpr uint32 PackEntry(const uint32 Epoch, const ETracingRedactionCause Cause, const ETracingDisposition Disposition)
	{
		return (Epoch << 8) | (static_cast<uint32>(Cause) << 1) | static_cast<uint32>(Disposition);
	}

	/** A schema is published once, so whether one is is the whole epoch; 0, a fresh entry's, matches neither. */
	constexpr uint32 GetSchemaEpoch(const void* const State)
	{
		return State ? 2 : 1;
	}

	/** False when Entry was cached under another epoch. */
	bool ReadEntry(const std::atomic<uint32>& Entry, const uint32 Epoch, ETracingDisposition& OutDisposition, ETracingRedactionCause& OutCause)
	{
		const uint32 Cached = Entry.load(std::memory_order_relaxed);
		if ((Cached >> 8) != Epoch)
		{
			return false;
		}
		OutCause = static_cast<ETracingRedactionCause>((Cached >> 1) & 0x7F);
		OutDisposition = static_cast<ETracingDisposition>(Cached & 1);
		return true;
	}

	/** A code, not a message: letters, digits and _ . : - only. */
	bool IsErrorCodeText(const FAnsiStringView Code)
	{
		return Algo::AllOf(Code, [](const ANSICHAR Char)
		{
			return FChar::IsAlnum(Char) || Char == '_' || Char == '.' || Char == ':' || Char == '-';
		});
	}

	constexpr int32 MaxSchemaUrlLength = 256;

	bool IsPrintableText(const FString& Text)
	{
		return Algo::AllOf(Text, [](const TCHAR Char) { return Char >= TEXT(' ') && Char <= TEXT('~'); });
	}
}

struct FTracingRedactor::FSchemaState
{
	/** Its key as narrow text, as keys are registered. */
	struct FOverride
	{
		TArray<ANSICHAR> Key;
		ETracingSink Sink = ETracingSink::Log;
		ETracingDisposition Disposition = ETracingDisposition::Drop;
	};

	FString SchemaUrl;
	TArray<FOverride> Overrides;
};

FTracingRedactor::FTracingRedactor(const FTraceNameRegistry& InRegistry, const bool bInDropPiiFromLog)
	: Registry(InRegistry)
	, bDropPiiFromLog(bInDropPiiFromLog)
	// Made once, so a sink's lookups allocate nothing.
	, NumTableKeys(InRegistry.GetMaxEntries(ETraceNamePartition::AttributeKey) + 1)
{
	Table = MakeUnique<std::atomic<uint32>[]>(static_cast<SIZE_T>(NumTableKeys) * NumTracingSinks);
}

FTracingRedactor::~FTracingRedactor()
{
	// Only tests free a provider.
	delete Schema.load(std::memory_order_acquire);
}

bool FTracingRedactor::PublishSchema(const FTracingSchema& InSchema)
{
	if (Schema.load(std::memory_order_acquire) != nullptr)
	{
		return false;
	}
	FSchemaState* const Made = new FSchemaState();
	if (InSchema.SchemaUrl.Len() <= MaxSchemaUrlLength && IsPrintableText(InSchema.SchemaUrl))
	{
		Made->SchemaUrl = InSchema.SchemaUrl;
	}
	else
	{
		UE_ONLINE_TRACE_REDACTOR_LOGFMT(Warning, "schema_url_ignored", "UrlLength=[{url_length}], MaxLength=[{max_length}]", InSchema.SchemaUrl.Len(), MaxSchemaUrlLength);
	}
	for (int32 Index = 0; Index < InSchema.Overrides.Num(); ++Index)
	{
		const FTracingKeyDisposition& Each = InSchema.Overrides[Index];
		// An override that could never match is refused aloud, not kept silently.
		const auto Narrow = StringCast<ANSICHAR>(*Each.Key, Each.Key.Len());
		const FAnsiStringView Key(Narrow.Get(), Narrow.Length());
		const bool bRegistrable = !Each.Key.IsEmpty() && Each.Key.Len() <= FTraceNameRegistry::MaxNameLength && IsPrintableText(Each.Key);
		const int32 SinkIndex = static_cast<int32>(Each.Sink);
		const ANSICHAR* Reason = nullptr;
		if (!bRegistrable)
		{
			// Not its text, which could forge a line.
			UE_ONLINE_TRACE_REDACTOR_LOGFMT(Warning, "schema_override_ignored", "Reason=[{reason}], Index=[{index}], KeyLength=[{key_length}], Sink=[{sink}]",
				"InvalidKey", Index, Each.Key.Len(), SinkIndex);
			continue;
		}
		if (SinkIndex < 0 || SinkIndex >= NumTracingSinks)
		{
			Reason = "SinkOutOfRange";
		}
		else if (Made->Overrides.ContainsByPredicate([Key, &Each](const FSchemaState::FOverride& Kept)
			{
				return Kept.Sink == Each.Sink && Key.Equals(FAnsiStringView(Kept.Key.GetData(), Kept.Key.Num()), ESearchCase::CaseSensitive);
			}))
		{
			Reason = "Repeated";
		}
		if (Reason)
		{
			UE_ONLINE_TRACE_REDACTOR_LOGFMT(Warning, "schema_override_ignored", "Reason=[{reason}], Key=[{key}], Sink=[{sink}]",
				Reason, Each.Key, SinkIndex);
			continue;
		}
		FSchemaState::FOverride& Override = Made->Overrides.AddDefaulted_GetRef();
		Override.Key.Append(Key.GetData(), Key.Len());
		Override.Sink = Each.Sink;
		// Only Keep keeps: any other value, such as one read from data, drops.
		Override.Disposition = Each.Disposition == ETracingDisposition::Keep ? ETracingDisposition::Keep : ETracingDisposition::Drop;
	}
	FSchemaState* Expected = nullptr;
	if (!Schema.compare_exchange_strong(Expected, Made, std::memory_order_release, std::memory_order_acquire))
	{
		delete Made;
		return false;
	}
	return true;
}

bool FTracingRedactor::IsSinkInRange(const ETracingSink Sink)
{
	const int32 Index = static_cast<int32>(Sink);
	return ensureMsgf(Index >= 0 && Index < NumTracingSinks, TEXT("OnlineTracing's redactor was asked about a sink out of range; every value drops for it. Sink=[%d]"), Index);
}

int32 FTracingRedactor::GetNumOverrides() const
{
	const FSchemaState* const State = Schema.load(std::memory_order_acquire);
	return State ? State->Overrides.Num() : 0;
}

bool FTracingRedactor::ReadSchemaState(FStringView& OutUrl) const
{
	const FSchemaState* const State = Schema.load(std::memory_order_acquire);
	OutUrl = State ? FStringView(State->SchemaUrl) : FStringView();
	return State != nullptr;
}

bool FTracingRedactor::IsSchemaReady() const
{
	return Schema.load(std::memory_order_acquire) != nullptr;
}

FString FTracingRedactor::GetSchemaUrl() const
{
	const FSchemaState* const State = Schema.load(std::memory_order_acquire);
	return State ? State->SchemaUrl : FString();
}

bool FTracingRedactor::IsOwnResourceKey(const FAnsiStringView Name)
{
	for (const TAttributeKey<EAttributeType::String>* const Own : { &ResourceAttributes::ServiceName, &ResourceAttributes::ServiceInstanceId, &ResourceAttributes::TelemetrySdkName,
		&ResourceAttributes::TelemetrySdkLanguage, &ResourceAttributes::TelemetrySdkVersion })
	{
		if (Name.Equals(Own->GetName(), ESearchCase::CaseSensitive))
		{
			return true;
		}
	}
	return false;
}

bool FTracingRedactor::FindOverride(const FSchemaState& State, const FAnsiStringView Name, const ETracingSink Sink, ETracingDisposition& OutDisposition)
{
	for (const FSchemaState::FOverride& Override : State.Overrides)
	{
		if (Override.Sink == Sink && Name.Equals(FAnsiStringView(Override.Key.GetData(), Override.Key.Num()), ESearchCase::CaseSensitive))
		{
			OutDisposition = Override.Disposition;
			return true;
		}
	}
	return false;
}

ETracingDisposition FTracingRedactor::Decide(const FAnsiStringView Name, const EAttributeSensitivity Sensitivity, const EAttributeShape Shape, const ETracingSink Sink, ETracingRedactionCause& OutCause) const
{
	return DecideFor(EValueKind::Attribute, Schema.load(std::memory_order_acquire), Name, Sensitivity, Shape, Sink, OutCause);
}

ETracingDisposition FTracingRedactor::DecideResourceEntry(const FTracingResource::FEntry& Entry, const ETracingSink Sink, ETracingRedactionCause& OutCause) const
{
	return DecideFor(EValueKind::ResourceEntry, Schema.load(std::memory_order_acquire), Entry.Name, Entry.Sensitivity, Entry.Shape, Sink, OutCause);
}

void FTracingRedactor::RedactResource(const ETracingSink Sink, const FTracingResource& Resource, FTracingResource& Out) const
{
	for (const FTracingResource::FEntry& Entry : Resource.GetEntries())
	{
		ETracingRedactionCause Cause = ETracingRedactionCause::Count;
		if (DecideResourceEntry(Entry, Sink, Cause) == ETracingDisposition::Keep)
		{
			FTracingResource::FEntry Kept = Entry;
			Out.Set(MoveTemp(Kept));
		}
	}
}

ETracingDisposition FTracingRedactor::DecideFor(const EValueKind Kind, const FSchemaState* const State, const FAnsiStringView Name, const EAttributeSensitivity Sensitivity, const EAttributeShape Shape, const ETracingSink Sink,
	ETracingRedactionCause& OutCause) const
{
	if (!IsSinkInRange(Sink))
	{
		OutCause = ETracingRedactionCause::Class;
		return ETracingDisposition::Drop;
	}
	// A ceiling nothing raises.
	if (Sensitivity == EAttributeSensitivity::Unclassified || Sensitivity == EAttributeSensitivity::Sensitive
		|| (Sensitivity == EAttributeSensitivity::Pii && Sink == ETracingSink::Log && bDropPiiFromLog))
	{
		OutCause = ETracingRedactionCause::Class;
		return ETracingDisposition::Drop;
	}
	if (!State)
	{
		// A span or event attribute with an own key's name drops as any other.
		if (!(Kind == EValueKind::ResourceEntry && IsOwnResourceKey(Name)))
		{
			OutCause = ETracingRedactionCause::DenyAll;
			return ETracingDisposition::Drop;
		}
	}
	else
	{
		ETracingDisposition Override = ETracingDisposition::Drop;
		if (FindOverride(*State, Name, Sink, Override))
		{
			OutCause = ETracingRedactionCause::Schema;
			return Override;
		}
	}
	if (Shape == EAttributeShape::FreeText)
	{
		OutCause = ETracingRedactionCause::Shape;
		return ETracingDisposition::Drop;
	}
	OutCause = ETracingRedactionCause::Count;
	return ETracingDisposition::Keep;
}

ETracingDisposition FTracingRedactor::DecideKey(const FAttributeKeyId Key, const ETracingSink Sink, ETracingRedactionCause& OutCause) const
{
	if (!IsSinkInRange(Sink))
	{
		OutCause = ETracingRedactionCause::Class;
		return ETracingDisposition::Drop;
	}
	const int32 Index = Key.GetValue();
	// One read, so a decision and the epoch it is cached under come from the same schema state.
	const FSchemaState* const State = Schema.load(std::memory_order_acquire);
	const uint32 Epoch = GetSchemaEpoch(State);
	std::atomic<uint32>* const Entry = Index > 0 && Index < NumTableKeys ? &Table[static_cast<SIZE_T>(Index) * NumTracingSinks + static_cast<int32>(Sink)] : nullptr;
	ETracingDisposition Disposition = ETracingDisposition::Drop;
	if (Entry && ReadEntry(*Entry, Epoch, Disposition, OutCause))
	{
		return Disposition;
	}
	FTraceNameRegistry::FAttributeKeyInfo Info;
	if (!Registry.ResolveAttributeKey(Key, Info))
	{
		OutCause = ETracingRedactionCause::Unresolved;
		return ETracingDisposition::Drop;
	}
	ETracingRedactionCause Cause = ETracingRedactionCause::Count;
	Disposition = DecideFor(EValueKind::Attribute, State, Registry.Resolve(Key), Info.Sensitivity, Info.Shape, Sink, Cause);
	if (Entry)
	{
		Entry->store(PackEntry(Epoch, Cause, Disposition), std::memory_order_relaxed);
	}
	OutCause = Cause;
	return Disposition;
}

ETracingDisposition FTracingRedactor::DecideErrorType(const ETracingSink Sink, ETracingRedactionCause& OutCause) const
{
	if (!IsSinkInRange(Sink))
	{
		OutCause = ETracingRedactionCause::Class;
		return ETracingDisposition::Drop;
	}
	const FSchemaState* const State = Schema.load(std::memory_order_acquire);
	const uint32 Epoch = GetSchemaEpoch(State);
	std::atomic<uint32>& Entry = ErrorTypeTable[static_cast<int32>(Sink)];
	ETracingDisposition Disposition = ETracingDisposition::Drop;
	if (ReadEntry(Entry, Epoch, Disposition, OutCause))
	{
		return Disposition;
	}
	Disposition = DecideFor(EValueKind::Attribute, State, ErrorTypeKey.GetName(), ErrorTypeKey.GetSensitivity(), ErrorTypeKey.GetShape(), Sink, OutCause);
	Entry.store(PackEntry(Epoch, OutCause, Disposition), std::memory_order_relaxed);
	return Disposition;
}

void FTracingRedactor::Redact(const ETracingSink Sink, FSpanSnapshot& Snapshot, FTracingRedactionCounts& OutCounts) const
{
	// A dropped string's bytes are zeroed where they lie.
	const auto Keeps = [this, Sink, &Snapshot, &OutCounts](const FSpanAttributeSlot& Attribute)
	{
		ETracingRedactionCause Cause = ETracingRedactionCause::Count;
		if (DecideKey(Attribute.Key, Sink, Cause) == ETracingDisposition::Keep)
		{
			return true;
		}
		++OutCounts.Dropped[static_cast<int32>(Cause)];
		if (Attribute.Type == EAttributeType::String && Attribute.ValueOffset + Attribute.ValueLength <= Snapshot.Values.Num())
		{
			FMemory::Memzero(Snapshot.Values.GetData() + Attribute.ValueOffset, Attribute.ValueLength);
		}
		return false;
	};
	// The entries past the end are zeroed, so no dropped key or number stays behind.
	const auto ZeroTail = [](TArray<FSpanAttributeSlot>& Attributes, const int32 NumKept)
	{
		FMemory::Memzero(Attributes.GetData() + NumKept, (Attributes.Num() - NumKept) * sizeof(FSpanAttributeSlot));
		Attributes.SetNum(NumKept, EAllowShrinking::No);
	};
	int32 NumKept = 0;
	for (int32 Index = 0; Index < Snapshot.Attributes.Num(); ++Index)
	{
		if (Keeps(Snapshot.Attributes[Index]))
		{
			Snapshot.Attributes[NumKept++] = Snapshot.Attributes[Index];
		}
	}
	ZeroTail(Snapshot.Attributes, NumKept);
	// Each event's attributes follow the last's, in order, so they compact in place too.
	TArray<FSpanAttributeSlot>& EventAttributes = Snapshot.EventAttributes;
	int32 NumEventKept = 0;
	for (FSpanEventSlot& Event : Snapshot.Events)
	{
		const int32 First = Event.FirstAttribute;
		const int32 End = FMath::Min<int32>(First + Event.NumAttributes, EventAttributes.Num());
		Event.FirstAttribute = static_cast<uint8>(NumEventKept);
		uint8 NumKeptForEvent = 0;
		for (int32 Index = First; Index < End; ++Index)
		{
			if (Keeps(EventAttributes[Index]))
			{
				EventAttributes[NumEventKept++] = EventAttributes[Index];
				++NumKeptForEvent;
			}
		}
		Event.NumAttributes = NumKeptForEvent;
	}
	ZeroTail(EventAttributes, NumEventKept);
	if (Snapshot.ErrorCode.IsValid())
	{
		ETracingRedactionCause Cause = ETracingRedactionCause::Count;
		bool bDrops = DecideErrorType(Sink, Cause) == ETracingDisposition::Drop;
		if (!bDrops && !IsErrorCodeText(Registry.Resolve(Snapshot.ErrorCode)))
		{
			Cause = ETracingRedactionCause::Shape;
			bDrops = true;
		}
		if (bDrops)
		{
			++OutCounts.Dropped[static_cast<int32>(Cause)];
			Snapshot.ErrorCode = FErrorCodeId();
		}
	}
}

} // UE::Online::Trace

#undef UE_ONLINE_TRACE_REDACTOR_LOGFMT
