// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingPackedSpan.h"

#include "Math/UnrealMathUtility.h"
#include "Online/Trace/TracingProvider.h"

namespace UE::Online::Trace
{

FPackedSpanLayout::FPackedSpanLayout(const FTracingBootConfig& Boot)
	: MaxAttributes(FMath::Clamp(Boot.MaxAttributesPerSpan, FTracingBootConfig::AttributesPerSpanRange.Min, FTracingBootConfig::AttributesPerSpanRange.Max))
	, MaxEvents(FMath::Clamp(Boot.MaxEventsPerSpan, FTracingBootConfig::EventsPerSpanRange.Min, FTracingBootConfig::EventsPerSpanRange.Max) + 1)
	, MaxValueBytes(FMath::Clamp(Boot.MaxValueBytesPerSpan, FTracingBootConfig::ValueBytesPerSpanRange.Min, FTracingBootConfig::ValueBytesPerSpanRange.Max))
{
	AttributesOffset = static_cast<int32>(Align(sizeof(FPackedSpanHeader), 8));
	EventsOffset = AttributesOffset + MaxAttributes * static_cast<int32>(sizeof(FSpanAttributeSlot));
	ValuesOffset = EventsOffset + MaxEvents * static_cast<int32>(sizeof(FPackedSpanEvent));
	EntryBytes = Align(ValuesOffset + MaxValueBytes, 8);
}

void FPackedSpanLayout::Pack(const FSpanSnapshot& Snapshot, const FTracingNetModeName* const NetMode, const EPackedSpanFlags PackedFlags, uint8* const Entry) const
{
	FPackedSpanHeader& Header = *reinterpret_cast<FPackedSpanHeader*>(Entry);
	Header = FPackedSpanHeader();
	Header.TraceId = Snapshot.TraceId;
	Header.SpanId = Snapshot.SpanId;
	Header.ParentSpanId = Snapshot.ParentSpanId;
	Header.StartUnixNanoseconds = Snapshot.StartUnixNanoseconds;
	Header.EndUnixNanoseconds = Snapshot.EndUnixNanoseconds;
	Header.Scope = Snapshot.Scope;
	Header.Name = Snapshot.Name;
	Header.ErrorCode = Snapshot.ErrorCode;
	Header.NumDroppedAttributes = Snapshot.NumDroppedAttributes;
	Header.NumDroppedEvents = Snapshot.NumDroppedEvents;
	Header.NumTruncatedValues = Snapshot.NumTruncatedValues;
	Header.NumRemovedValues = Snapshot.NumRemovedValues;
	Header.PlayInEditorId = Snapshot.PlayInEditorId;
	Header.Flags = Snapshot.Flags;
	Header.RecordFlags = Snapshot.RecordFlags;
	Header.Kind = Snapshot.Kind;
	Header.Status = Snapshot.Status;
	Header.TimeFlags = Snapshot.TimeFlags;
	Header.PackedFlags = PackedFlags;
#if WITH_EDITOR
	if (NetMode)
	{
		Header.NetModeLen = static_cast<uint8>(FMath::Clamp(NetMode->Len, 0, static_cast<int32>(UE_ARRAY_COUNT(Header.NetMode))));
		FMemory::Memcpy(Header.NetMode, NetMode->Text, Header.NetModeLen);
	}
#endif

	// The bounds only keep a malformed snapshot from writing past the entry.
	const int32 NumAttributes = FMath::Min(Snapshot.Attributes.Num(), MaxAttributes);
	const int32 NumEventAttributes = FMath::Min(Snapshot.EventAttributes.Num(), MaxAttributes - NumAttributes);
	const int32 NumEvents = FMath::Min(Snapshot.Events.Num(), MaxEvents);
	const int32 NumValueBytes = FMath::Min(Snapshot.Values.Num(), MaxValueBytes);
	Header.NumAttributes = static_cast<uint8>(NumAttributes);
	Header.NumEventAttributes = static_cast<uint8>(NumEventAttributes);
	Header.NumEvents = static_cast<uint8>(NumEvents);
	Header.NumValueBytes = static_cast<uint16>(NumValueBytes);

	FSpanAttributeSlot* const Attributes = reinterpret_cast<FSpanAttributeSlot*>(Entry + AttributesOffset);
	FMemory::Memcpy(Attributes, Snapshot.Attributes.GetData(), NumAttributes * sizeof(FSpanAttributeSlot));
	FMemory::Memcpy(Attributes + NumAttributes, Snapshot.EventAttributes.GetData(), NumEventAttributes * sizeof(FSpanAttributeSlot));
	FPackedSpanEvent* const Events = reinterpret_cast<FPackedSpanEvent*>(Entry + EventsOffset);
	for (int32 Index = 0; Index < NumEvents; ++Index)
	{
		const FSpanEventSlot& Event = Snapshot.Events[Index];
		FPackedSpanEvent& Packed = Events[Index];
		Packed.UnixNanoseconds = Snapshot.EventUnixNanoseconds.IsValidIndex(Index) ? Snapshot.EventUnixNanoseconds[Index] : 0;
		Packed.Name = Event.Name;
		Packed.FirstAttribute = Event.FirstAttribute;
		// An event's attributes stay within the event attributes the entry kept.
		Packed.NumAttributes = static_cast<uint8>(FMath::Clamp(NumEventAttributes - Event.FirstAttribute, 0, static_cast<int32>(Event.NumAttributes)));
		Packed.NumDroppedAttributes = Event.NumDroppedAttributes;
	}
	FMemory::Memcpy(Entry + ValuesOffset, Snapshot.Values.GetData(), NumValueBytes);
}

TConstArrayView<FSpanAttributeSlot> FPackedSpanLayout::GetAttributes(const uint8* const Entry) const
{
	return TConstArrayView<FSpanAttributeSlot>(reinterpret_cast<const FSpanAttributeSlot*>(Entry + AttributesOffset), GetHeader(Entry).NumAttributes);
}

TConstArrayView<FSpanAttributeSlot> FPackedSpanLayout::GetEventAttributes(const uint8* const Entry) const
{
	const FPackedSpanHeader& Header = GetHeader(Entry);
	return TConstArrayView<FSpanAttributeSlot>(reinterpret_cast<const FSpanAttributeSlot*>(Entry + AttributesOffset) + Header.NumAttributes, Header.NumEventAttributes);
}

TConstArrayView<FPackedSpanEvent> FPackedSpanLayout::GetEvents(const uint8* const Entry) const
{
	return TConstArrayView<FPackedSpanEvent>(reinterpret_cast<const FPackedSpanEvent*>(Entry + EventsOffset), GetHeader(Entry).NumEvents);
}

FUtf8StringView FPackedSpanLayout::GetString(const uint8* const Entry, const FSpanAttributeSlot& Attribute) const
{
	const bool bInRange = Attribute.Type == EAttributeType::String && Attribute.ValueOffset + Attribute.ValueLength <= GetHeader(Entry).NumValueBytes;
	if (!bInRange)
	{
		return FUtf8StringView();
	}
	return FUtf8StringView(reinterpret_cast<const UTF8CHAR*>(Entry + ValuesOffset) + Attribute.ValueOffset, Attribute.ValueLength);
}

} // UE::Online::Trace
