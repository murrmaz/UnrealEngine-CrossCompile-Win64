// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/TraceTypes.h"

namespace UE::Online::Trace::Private
{
	struct FSpanAccess;
}

namespace UE::Online::Trace
{

/** Identifies a span to the recorder that started it. Only that recorder interprets it. */
struct FSpanRecordId
{
	/** Index and Generation pack into one 64-bit word, the span's abort key, so each has a bound. */
	static constexpr uint32 MaxIndex = MAX_uint16;
	static constexpr uint64 MaxGeneration = (uint64(1) << 48) - 1;

	/** Where the recorder keeps the span, such as a slot index; at most MaxIndex. */
	uint32 Index = 0;
	/** Tells a reused slot from the span a stale handle still refers to; at most MaxGeneration, where a recorder wraps it. */
	uint64 Generation = 0;
};

/**
 * Receives the writes to the spans a provider records. Every function may be called from any thread, any number of
 * times, and with the id of a span that has ended or whose slot was reused: IsRecording then returns false and the
 * other calls do nothing. Values, key names and event names are valid only during the call: copy what you keep.
 * Writes take only short leaf locks that never call out, and allocate and log nothing but a name's first refusal.
 */
class ISpanRecorder
{
public:
	virtual ~ISpanRecorder() = default;

	/**
	 * True while the span accepts writes. Every write macro calls it first, so it must be lock-free; it is an
	 * advisory read, and a write can still find the span ended.
	 */
	virtual bool IsRecording(FSpanRecordId Id) const = 0;

	/**
	 * Sets the status. Ok is final, Unset changes nothing, and ErrorCode, copied, is kept only with Error; a later
	 * Error replaces the code of an earlier one. Never dropped for lack of storage. ErrorCode is an identifier, such as
	 * E_TIMEOUT, never a message with data in it; a provider may cut it to its own cap.
	 */
	virtual void SetStatus(FSpanRecordId Id, ESpanStatus Status, FAnsiStringView ErrorCode) = 0;

	/** Ends the span; later writes and ends are ignored. Never dropped for lack of storage. */
	virtual void End(FSpanRecordId Id) = 0;

private:
	/**
	 * Only the write macros' FSpanAccess calls these, building each FSpanAttribute inside the call, so an attribute
	 * viewing a temporary string never arrives after the string has gone. A public override reopens that path.
	 */
	friend struct Private::FSpanAccess;

	/**
	 * Sets an attribute; a repeated key keeps its last value, as one entry. Compare keys by name, not by address:
	 * each module has its own copy of a declared key. When the span's attribute storage is full, a write that needs a
	 * new entry is dropped and counted; replacing the value of a key already kept never is.
	 */
	virtual void SetAttribute(FSpanRecordId Id, const FSpanAttribute& Attribute) = 0;

	/**
	 * Adds a timestamped event with its attributes, after the events already added; a key repeated within the event
	 * keeps its last value. When the span's event storage is full the event is dropped and counted.
	 */
	virtual void AddEvent(FSpanRecordId Id, FSpanName Name, TConstArrayView<FSpanAttribute> Attributes) = 0;
};

} // UE::Online::Trace
