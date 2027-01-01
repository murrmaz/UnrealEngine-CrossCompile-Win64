// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "CoreTypes.h"
#include "Misc/EnumClassFlags.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanPool.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceTypes.h"
#include "Online/Trace/TracingBootConfig.h"

namespace UE::Online::Trace
{

struct FTracingNetModeName;

/** What a packed span says of itself beyond the span. */
enum class EPackedSpanFlags : uint8
{
	None = 0,
	/** Copied from an open record; its end time is when it was copied. */
	Open = 1 << 0,
};
ENUM_CLASS_FLAGS(EPackedSpanFlags);

/** Names as ids, times as epoch nanoseconds. */
struct FPackedSpanHeader
{
	FTraceId TraceId;
	FSpanId SpanId;
	/** Zero at a root. */
	FSpanId ParentSpanId;
	int64 StartUnixNanoseconds = 0;
	int64 EndUnixNanoseconds = 0;
	FScopeNameId Scope;
	FSpanNameId Name;
	FErrorCodeId ErrorCode;
	uint16 NumDroppedAttributes = 0;
	uint16 NumDroppedEvents = 0;
	uint16 NumTruncatedValues = 0;
	uint16 NumRemovedValues = 0;
	uint16 NumValueBytes = 0;
	int16 PlayInEditorId = -1;
	ETraceFlags Flags = ETraceFlags::None;
	ESpanRecordFlags RecordFlags = ESpanRecordFlags::None;
	ESpanKind Kind = ESpanKind::Internal;
	ESpanStatus Status = ESpanStatus::Unset;
	ESpanTimeFlags TimeFlags = ESpanTimeFlags::None;
	EPackedSpanFlags PackedFlags = EPackedSpanFlags::None;
	uint8 NumAttributes = 0;
	uint8 NumEventAttributes = 0;
	uint8 NumEvents = 0;
#if WITH_EDITOR
	uint8 NetModeLen = 0;
	/** Resolved when the span was drained; no terminator. */
	ANSICHAR NetMode[16] = {};
#endif

	/** A root, or a span under a remote parent. */
	bool IsLocalRoot() const
	{
		return !ParentSpanId.IsValid() || EnumHasAnyFlags(RecordFlags, ESpanRecordFlags::RemoteParent);
	}
};

#if WITH_EDITOR
static_assert(sizeof(FPackedSpanHeader) <= 96);
#else
static_assert(sizeof(FPackedSpanHeader) <= 80);
#endif

/** Its time as epoch nanoseconds instead of cycles. */
struct FPackedSpanEvent
{
	int64 UnixNanoseconds = 0;
	FEventNameId Name;
	uint8 FirstAttribute = 0;
	uint8 NumAttributes = 0;
	uint16 NumDroppedAttributes = 0;
};

static_assert(sizeof(FPackedSpanEvent) == 16);

/** Every packed span takes the same bytes, the largest the caps allow, so any span fits without cutting. */
class FPackedSpanLayout
{
public:
	explicit FPackedSpanLayout(const FTracingBootConfig& Boot);

	/** A multiple of 8. */
	int32 GetEntryBytes() const
	{
		return EntryBytes;
	}

	/** What exceeds the caps is left out, and NetMode in a build without the editor. */
	void Pack(const FSpanSnapshot& Snapshot, const FTracingNetModeName* NetMode, EPackedSpanFlags PackedFlags, uint8* Entry) const;

	static const FPackedSpanHeader& GetHeader(const uint8* const Entry)
	{
		return *reinterpret_cast<const FPackedSpanHeader*>(Entry);
	}

	TConstArrayView<FSpanAttributeSlot> GetAttributes(const uint8* Entry) const;

	/** Indexed by each event. */
	TConstArrayView<FSpanAttributeSlot> GetEventAttributes(const uint8* Entry) const;

	TConstArrayView<FPackedSpanEvent> GetEvents(const uint8* Entry) const;

	/** Empty when not a String or its bytes are out of range. */
	FUtf8StringView GetString(const uint8* Entry, const FSpanAttributeSlot& Attribute) const;

	int32 GetMaxAttributes() const
	{
		return MaxAttributes;
	}

	int32 GetMaxEvents() const
	{
		return MaxEvents;
	}

	int32 GetMaxValueBytes() const
	{
		return MaxValueBytes;
	}

private:
	int32 MaxAttributes;
	/** With the suspended event. */
	int32 MaxEvents;
	int32 MaxValueBytes;
	int32 AttributesOffset;
	int32 EventsOffset;
	int32 ValuesOffset;
	int32 EntryBytes;
};

} // UE::Online::Trace
