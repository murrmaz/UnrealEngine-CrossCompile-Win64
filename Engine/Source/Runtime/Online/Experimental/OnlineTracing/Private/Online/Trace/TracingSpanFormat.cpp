// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingSpanFormat.h"

#include "Math/UnrealMathUtility.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TracingJsonWriter.h"
#include "Online/Trace/TracingResource.h"
#include "Templates/Function.h"

namespace UE::Online::Trace
{

namespace
{
	constexpr int32 MinRecordBufferBytes = 8 * 1024;
	constexpr int32 MaxRecordBufferBytes = 64 * 1024;

	/** The registry refuses it as an attribute key, so the attribute loop never writes it a second time. */
	constexpr FAnsiStringView ErrorTypeKey = ANSITEXTVIEW("error.type");

	/** Unset 0, ok 1, error 2. */
	int32 ToOtlpStatusCode(const ESpanStatus Status)
	{
		switch (Status)
		{
		case ESpanStatus::Ok:
			return 1;
		case ESpanStatus::Error:
			return 2;
		case ESpanStatus::Unset:
		default:
			return 0;
		}
	}

	void WriteAttribute(FTracingJsonWriter& Writer, const FPackedSpanLayout& Layout, const uint8* const Entry, const FTraceNameRegistry& Registry, const FSpanAttributeSlot& Attribute)
	{
		Writer.Raw(ANSITEXTVIEW("{\"key\":"));
		Writer.String(Attribute.Key.IsValid() ? Registry.Resolve(Attribute.Key) : FAnsiStringView());
		Writer.Raw(ANSITEXTVIEW(",\"value\":{"));
		switch (Attribute.Type)
		{
		case EAttributeType::Bool:
			Writer.Raw(Attribute.Bits != 0 ? ANSITEXTVIEW("\"boolValue\":true") : ANSITEXTVIEW("\"boolValue\":false"));
			break;
		case EAttributeType::Int64:
			Writer.Raw(ANSITEXTVIEW("\"intValue\":"));
			Writer.QuotedInt64(static_cast<int64>(Attribute.Bits));
			break;
		case EAttributeType::Double:
		{
			double Value = 0.0;
			FMemory::Memcpy(&Value, &Attribute.Bits, sizeof(Value));
			Writer.Raw(ANSITEXTVIEW("\"doubleValue\":"));
			Writer.Double(Value);
			break;
		}
		case EAttributeType::String:
		default:
			Writer.Raw(ANSITEXTVIEW("\"stringValue\":"));
			Writer.String(Layout.GetString(Entry, Attribute));
			break;
		}
		Writer.Raw(ANSITEXTVIEW("}}"));
	}

	/** Where each item ends, so a cut's length is computed without measuring again. */
	struct FRecordOffsets
	{
		static constexpr int32 MaxItems = FMath::Max(FTracingBootConfig::AttributesPerSpanRange.Max, FTracingBootConfig::EventsPerSpanRange.Max + 1);

		/** After error.type; each end includes its leading comma. */
		int32 AttributesStart = 0;
		int32 AttributeEnds[MaxItems] = {};
		/** Each end includes its leading comma. */
		int32 EventsStart = 0;
		int32 EventEnds[MaxItems] = {};

		int32 GetAttributeEnd(const int32 NumKept) const
		{
			return NumKept == 0 ? AttributesStart : AttributeEnds[NumKept - 1];
		}

		int32 GetEventEnd(const int32 NumKept) const
		{
			return NumKept == 0 ? EventsStart : EventEnds[NumKept - 1];
		}
	};

	int32 GetNumDigits(int64 Value)
	{
		int32 NumDigits = 1;
		while (Value >= 10)
		{
			Value /= 10;
			++NumDigits;
		}
		return NumDigits;
	}

	/** With the span's first NumAttributes attributes and NumEvents events; item ends go into Offsets when given. */
	void WriteSpanRecord(FTracingJsonWriter& Writer, const FPackedSpanLayout& Layout, const uint8* const Entry, const FTraceNameRegistry& Registry, const bool bWithValues,
		const int32 NumAttributes, const int32 NumEvents, const bool bCut, FRecordOffsets* const Offsets = nullptr)
	{
		const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(Entry);
		const TConstArrayView<FSpanAttributeSlot> Attributes = Layout.GetAttributes(Entry);
		const TConstArrayView<FSpanAttributeSlot> EventAttributes = Layout.GetEventAttributes(Entry);
		const TConstArrayView<FPackedSpanEvent> Events = Layout.GetEvents(Entry);
		const int32 NumSpanAttributes = bWithValues ? Attributes.Num() : 0;
		const bool bWithErrorType = bWithValues && Header.ErrorCode.IsValid();

		// No schemaUrl: records do not carry the schema yet.
		Writer.Raw(ANSITEXTVIEW("{\"scope\":{\"name\":"));
		Writer.String(Header.Scope.IsValid() ? Registry.Resolve(Header.Scope) : FAnsiStringView());
		Writer.Raw(ANSITEXTVIEW("},\"span\":{\"traceId\":"));
		Writer.Hex(Header.TraceId.GetBytes());
		Writer.Raw(ANSITEXTVIEW(",\"spanId\":"));
		Writer.Hex(Header.SpanId.GetBytes());
		if (Header.ParentSpanId.IsValid())
		{
			Writer.Raw(ANSITEXTVIEW(",\"parentSpanId\":"));
			Writer.Hex(Header.ParentSpanId.GetBytes());
		}
		// The trace flags in the low byte, then OTLP's bits for whether the parent is known to be remote, and is.
		const int64 Flags = (EnumHasAnyFlags(Header.Flags, ETraceFlags::Sampled) ? 0x1 : 0x0) | 0x100
			| (EnumHasAnyFlags(Header.RecordFlags, ESpanRecordFlags::RemoteParent) ? 0x200 : 0x0);
		Writer.Raw(ANSITEXTVIEW(",\"flags\":"));
		Writer.Number(Flags);
		Writer.Raw(ANSITEXTVIEW(",\"name\":"));
		Writer.String(Header.Name.IsValid() ? Registry.Resolve(Header.Name) : FAnsiStringView());
		Writer.Raw(ANSITEXTVIEW(",\"kind\":"));
		Writer.Number(ToOtlpSpanKind(Header.Kind));
		Writer.Raw(ANSITEXTVIEW(",\"startTimeUnixNano\":"));
		Writer.QuotedInt64(Header.StartUnixNanoseconds);
		Writer.Raw(ANSITEXTVIEW(",\"endTimeUnixNano\":"));
		Writer.QuotedInt64(Header.EndUnixNanoseconds);

		Writer.Raw(ANSITEXTVIEW(",\"attributes\":["));
		const int32 KeptAttributes = FMath::Min(NumAttributes, NumSpanAttributes);
		bool bFirst = true;
		if (bWithErrorType)
		{
			// The cut keeps error.type with the fixed part.
			Writer.Raw(ANSITEXTVIEW("{\"key\":\""));
			Writer.Raw(ErrorTypeKey);
			Writer.Raw(ANSITEXTVIEW("\",\"value\":{\"stringValue\":"));
			Writer.String(Registry.Resolve(Header.ErrorCode));
			Writer.Raw(ANSITEXTVIEW("}}"));
			bFirst = false;
		}
		if (Offsets)
		{
			Offsets->AttributesStart = Writer.Len();
		}
		for (int32 Index = 0; Index < KeptAttributes; ++Index)
		{
			if (!bFirst)
			{
				Writer.Raw(ANSITEXTVIEW(","));
			}
			bFirst = false;
			checkSlow(!Attributes[Index].Key.IsValid() || !Registry.Resolve(Attributes[Index].Key).Equals(ErrorTypeKey, ESearchCase::CaseSensitive));
			WriteAttribute(Writer, Layout, Entry, Registry, Attributes[Index]);
			if (Offsets)
			{
				Offsets->AttributeEnds[Index] = Writer.Len();
			}
		}
		Writer.Raw(ANSITEXTVIEW("],\"droppedAttributesCount\":"));
		Writer.Number(static_cast<int64>(Header.NumDroppedAttributes) + (NumSpanAttributes - KeptAttributes));

		Writer.Raw(ANSITEXTVIEW(",\"events\":["));
		const int32 KeptEvents = FMath::Min(NumEvents, Events.Num());
		if (Offsets)
		{
			Offsets->EventsStart = Writer.Len();
		}
		for (int32 Index = 0; Index < KeptEvents; ++Index)
		{
			const FPackedSpanEvent& Event = Events[Index];
			Writer.Raw(Index == 0 ? ANSITEXTVIEW("{\"timeUnixNano\":") : ANSITEXTVIEW(",{\"timeUnixNano\":"));
			Writer.QuotedInt64(Event.UnixNanoseconds);
			Writer.Raw(ANSITEXTVIEW(",\"name\":"));
			Writer.String(Event.Name.IsValid() ? Registry.Resolve(Event.Name) : FAnsiStringView());
			Writer.Raw(ANSITEXTVIEW(",\"attributes\":["));
			const int32 NumEventAttributes = bWithValues ? FMath::Clamp(EventAttributes.Num() - Event.FirstAttribute, 0, static_cast<int32>(Event.NumAttributes)) : 0;
			for (int32 Attribute = 0; Attribute < NumEventAttributes; ++Attribute)
			{
				if (Attribute > 0)
				{
					Writer.Raw(ANSITEXTVIEW(","));
				}
				WriteAttribute(Writer, Layout, Entry, Registry, EventAttributes[Event.FirstAttribute + Attribute]);
			}
			Writer.Raw(ANSITEXTVIEW("],\"droppedAttributesCount\":"));
			Writer.Number(Event.NumDroppedAttributes);
			Writer.Raw(ANSITEXTVIEW("}"));
			if (Offsets)
			{
				Offsets->EventEnds[Index] = Writer.Len();
			}
		}
		Writer.Raw(ANSITEXTVIEW("],\"droppedEventsCount\":"));
		Writer.Number(static_cast<int64>(Header.NumDroppedEvents) + (Events.Num() - KeptEvents));
		Writer.Raw(ANSITEXTVIEW(",\"status\":{\"code\":"));
		Writer.Number(ToOtlpStatusCode(Header.Status));
		Writer.Raw(ANSITEXTVIEW("}}"));

		if (EnumHasAnyFlags(Header.PackedFlags, EPackedSpanFlags::Open))
		{
			Writer.Raw(ANSITEXTVIEW(",\"unfinished\":true,\"elapsedNanos\":"));
			Writer.QuotedInt64(FMath::Max<int64>(0, Header.EndUnixNanoseconds - Header.StartUnixNanoseconds));
		}
		if (Header.PlayInEditorId >= 0)
		{
			Writer.Raw(ANSITEXTVIEW(",\"playInEditorId\":"));
			Writer.Number(Header.PlayInEditorId);
			if (Header.NetModeLen > 0)
			{
				Writer.Raw(ANSITEXTVIEW(",\"netMode\":"));
				Writer.String(FAnsiStringView(Header.NetMode, Header.NetModeLen));
			}
		}
		if (bCut)
		{
			Writer.Raw(ANSITEXTVIEW(",\"cut\":true"));
		}
		Writer.Raw(ANSITEXTVIEW("}"));
	}

	/** The ids and the cut marker: fits any Capacity of 94 bytes or more. */
	void WriteShortRecord(FTracingJsonWriter& Writer, const FPackedSpanHeader& Header)
	{
		Writer.Raw(ANSITEXTVIEW("{\"span\":{\"traceId\":"));
		Writer.Hex(Header.TraceId.GetBytes());
		Writer.Raw(ANSITEXTVIEW(",\"spanId\":"));
		Writer.Hex(Header.SpanId.GetBytes());
		Writer.Raw(ANSITEXTVIEW("},\"cut\":true}"));
	}
}

namespace
{
	/** After a cut: the first, overflowing attempt wrote up to Capacity, so the bytes past the record are zeroed. */
	int32 ZeroPastRecord(ANSICHAR* const Buffer, const int32 Capacity, const int32 Len)
	{
		FMemory::Memzero(Buffer + Len, Capacity - Len);
		return Len;
	}
}

int32 GetTracingRecordBufferBytes(const FTracingBootConfig& Boot)
{
	const FPackedSpanLayout Layout(Boot);
	// The layout's event cap holds the suspended event already.
	const int64 Estimate = 1024 + 6ll * Layout.GetMaxValueBytes() + 64ll * Layout.GetMaxAttributes() + 104ll * Layout.GetMaxEvents()
		+ 128ll * (Layout.GetMaxAttributes() + Layout.GetMaxEvents() - 1 + 4);
	const int32 Clamped = static_cast<int32>(FMath::Clamp<int64>(Estimate, MinRecordBufferBytes, MaxRecordBufferBytes));
	return FMath::Min(static_cast<int32>(FMath::RoundUpToPowerOfTwo(static_cast<uint32>(Clamped))), MaxRecordBufferBytes);
}

int32 WriteTracingSpanRecord(const FPackedSpanLayout& Layout, const uint8* const Entry, const FTraceNameRegistry& Registry, const bool bWithValues, ANSICHAR* const Buffer,
	const int32 Capacity, FTracingRecordOutcome& OutOutcome)
{
	OutOutcome = FTracingRecordOutcome();
	const int32 NumAttributes = bWithValues ? Layout.GetAttributes(Entry).Num() : 0;
	const int32 NumEvents = Layout.GetEvents(Entry).Num();
	{
		FTracingJsonWriter Writer(Buffer, Capacity);
		WriteSpanRecord(Writer, Layout, Entry, Registry, bWithValues, NumAttributes, NumEvents, /*bCut*/ false);
		if (!Writer.HasOverflowed())
		{
			return Writer.Len();
		}
	}
	// Too big: measured once, noting where each item ends; the longest cut that fits, attributes first, is computed
	// from that and written once.
	FRecordOffsets Offsets;
	FTracingJsonWriter Measure(nullptr, 0);
	WriteSpanRecord(Measure, Layout, Entry, Registry, bWithValues, NumAttributes, NumEvents, /*bCut*/ true, &Offsets);
	const FPackedSpanHeader& Header = FPackedSpanLayout::GetHeader(Entry);
	const int64 DroppedAttributes = Header.NumDroppedAttributes;
	const int64 DroppedEvents = Header.NumDroppedEvents;
	const auto GetCutLength = [&Offsets, &Measure, NumAttributes, NumEvents, DroppedAttributes, DroppedEvents](const int32 KeptAttributes, const int32 KeptEvents) -> int64
	{
		return static_cast<int64>(Measure.Len())
			- (Offsets.GetAttributeEnd(NumAttributes) - Offsets.GetAttributeEnd(KeptAttributes)) - (Offsets.GetEventEnd(NumEvents) - Offsets.GetEventEnd(KeptEvents))
			+ GetNumDigits(DroppedAttributes + NumAttributes - KeptAttributes) - GetNumDigits(DroppedAttributes)
			+ GetNumDigits(DroppedEvents + NumEvents - KeptEvents) - GetNumDigits(DroppedEvents);
	};
	int32 KeptAttributes = NumAttributes;
	int32 KeptEvents = NumEvents;
	for (;;)
	{
		if (GetCutLength(KeptAttributes, KeptEvents) <= Capacity)
		{
			FTracingJsonWriter Writer(Buffer, Capacity);
			WriteSpanRecord(Writer, Layout, Entry, Registry, bWithValues, KeptAttributes, KeptEvents, /*bCut*/ true);
			OutOutcome.bCut = true;
			return ZeroPastRecord(Buffer, Capacity, Writer.Len());
		}
		if (KeptAttributes > 0)
		{
			--KeptAttributes;
		}
		else if (KeptEvents > 0)
		{
			--KeptEvents;
		}
		else
		{
			break;
		}
	}

	FTracingJsonWriter Writer(Buffer, Capacity);
	WriteShortRecord(Writer, FPackedSpanLayout::GetHeader(Entry));
	OutOutcome.bCut = true;
	OutOutcome.bShort = true;
	return ZeroPastRecord(Buffer, Capacity, Writer.HasOverflowed() ? 0 : Writer.Len());
}

namespace
{
	/** The closing text after the last entry, not counting the digits of the dropped count. */
	constexpr int32 ResourceClosingBytes = UE_ARRAY_COUNT("],\"droppedAttributesCount\":") - 1 + 2;

	/** OnEnd gets the entries written and where the record stands, before the first and after each. */
	void WriteResource(FTracingJsonWriter& Writer, const FTracingResource& Resource, const int32 NumEntries, const TFunctionRef<void(int32 NumWritten, int32 End)> OnEnd)
	{
		const TConstArrayView<FTracingResource::FEntry> Entries = Resource.GetEntries();
		Writer.Raw(ANSITEXTVIEW("{\"resource\":{\"attributes\":["));
		OnEnd(0, Writer.Len());
		for (int32 Index = 0; Index < NumEntries; ++Index)
		{
			Writer.Raw(Index == 0 ? ANSITEXTVIEW("{\"key\":") : ANSITEXTVIEW(",{\"key\":"));
			Writer.String(Entries[Index].Name);
			Writer.Raw(ANSITEXTVIEW(",\"value\":{\"stringValue\":"));
			Writer.String(FStringView(Entries[Index].Value));
			Writer.Raw(ANSITEXTVIEW("}}"));
			OnEnd(Index + 1, Writer.Len());
		}
		Writer.Raw(ANSITEXTVIEW("],\"droppedAttributesCount\":"));
		Writer.Number(Entries.Num() - NumEntries);
		Writer.Raw(ANSITEXTVIEW("}}"));
	}
}

int32 WriteTracingResourceRecord(const FTracingResource& Resource, ANSICHAR* const Buffer, const int32 Capacity, FTracingRecordOutcome& OutOutcome)
{
	OutOutcome = FTracingRecordOutcome();
	const int32 NumEntries = Resource.GetEntries().Num();
	{
		FTracingJsonWriter Writer(Buffer, Capacity);
		WriteResource(Writer, Resource, NumEntries, [](int32, int32) {});
		if (!Writer.HasOverflowed())
		{
			return Writer.Len();
		}
	}
	int32 Kept = INDEX_NONE;
	FTracingJsonWriter Measure(nullptr, 0);
	WriteResource(Measure, Resource, NumEntries, [NumEntries, Capacity, &Kept](const int32 NumWritten, const int32 End)
	{
		if (static_cast<int64>(End) + ResourceClosingBytes + GetNumDigits(NumEntries - NumWritten) <= Capacity)
		{
			Kept = NumWritten;
		}
	});
	OutOutcome.bCut = true;
	if (Kept == INDEX_NONE)
	{
		OutOutcome.bShort = true;
		return ZeroPastRecord(Buffer, Capacity, 0);
	}
	FTracingJsonWriter Writer(Buffer, Capacity);
	WriteResource(Writer, Resource, Kept, [](int32, int32) {});
	return ZeroPastRecord(Buffer, Capacity, Writer.Len());
}
} // UE::Online::Trace
