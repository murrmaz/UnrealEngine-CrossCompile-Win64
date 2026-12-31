// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Async/Mutex.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Set.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Math/NumericLimits.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/SpanRecorder.h"
#include "Online/Trace/Test/RecordedSpan.h"
#include "Online/Trace/TraceIds.h"
#include "Online/Trace/TraceProvider.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TraceTypes.h"
#include "Templates/Tuple.h"
#include "Templates/UniquePtr.h"

#include <atomic>

namespace UE::Online::Trace::Test
{

/**
 * An in-memory provider for tests that records every span started in an enabled scope, with what the code wrote to
 * it, and follows ITraceProvider and ISpanRecorder. It keeps Unclassified values so tests can see them, where a
 * provider drops them. Callable from any thread: IsRecording takes no lock, the other calls a short one.
 */
class FRecordingTraceProvider final : public ITraceProvider, public ISpanRecorder
{
public:
	/** A capacity with no limit, the default. */
	static constexpr int32 Unlimited = TNumericLimits<int32>::Max();

	/** How many spans one recorder stores between resets, whatever SetMaxSpans allows; later spans are dropped. */
	static constexpr int32 MaxStoredSpans = 1 << 16;
	static_assert(MaxStoredSpans - 1 <= FSpanRecordId::MaxIndex, "A stored span's index must fit a record id.");

	/**
	 * How many serials one recorder reserves for the ids of parents given to StartSpan, kept until a span reaches them
	 * and across Reset(); a reservation beyond it is not made, and is counted by GetNumDroppedReservations. A child
	 * never takes its own parent's span id, whatever the cap; only a later span may repeat a dropped parent's id.
	 */
	static constexpr int32 MaxReservedSerials = 4096;

	/**
	 * Every scope is enabled and roots are sampled until set otherwise. Takes the lowest ordinal no other live recorder
	 * holds; a 65th live recorder stops the run with a fatal error.
	 */
	ONLINETRACINGTESTSUPPORT_API FRecordingTraceProvider();

	/**
	 * Must not be installed (checked): FScopedTestTraceProvider installs and removes one. Destroying it with a span
	 * still live stops the run with a fatal error, since that span's End() would reach freed memory.
	 */
	ONLINETRACINGTESTSUPPORT_API virtual ~FRecordingTraceProvider() override;

	FRecordingTraceProvider(const FRecordingTraceProvider&) = delete;
	FRecordingTraceProvider& operator=(const FRecordingTraceProvider&) = delete;

	/**
	 * Enables or disables the scope with this exact name. When this recorder is installed it takes effect at once:
	 * the registry asks it again about every scope, taking the lock once per scope.
	 */
	ONLINETRACINGTESTSUPPORT_API void SetScopeEnabled(FAnsiStringView ScopeName, bool bEnabled);

	/** Enables or disables every scope, forgetting what SetScopeEnabled set. Takes effect as SetScopeEnabled does. */
	ONLINETRACINGTESTSUPPORT_API void SetAllScopesEnabled(bool bEnabled);

	/**
	 * Whether recorded spans that start a new trace, or continue one from an untrusted peer such as a client, are
	 * sampled, standing in for a production provider's sampling decision. Children of local spans and of trusted remote
	 * spans follow their parent. Spans dropped for lack of storage do not use it.
	 */
	ONLINETRACINGTESTSUPPORT_API void SetRootsSampled(bool bSampled);

	/**
	 * Limits how many attribute keys and events each span stores, a negative value failing an ensure and taken as zero;
	 * a write that needs more is dropped and counted
	 * in the span's NumDroppedAttributes or NumDroppedEvents. A new value for a stored key always fits. Event
	 * attributes are not limited, and a lower capacity applies to later writes without removing anything stored.
	 */
	ONLINETRACINGTESTSUPPORT_API void SetPerSpanCapacity(int32 MaxAttributes, int32 MaxEvents);

	/**
	 * Limits how many spans are stored, ended or not, at most MaxStoredSpans; a negative value fails an ensure and is
	 * taken as zero. A span started beyond it is dropped and counted, but carries the trace on: a new span id with its
	 * parent's trace id and sampled flag; at a root, a new trace that is not sampled, whatever SetRootsSampled says.
	 */
	ONLINETRACINGTESTSUPPORT_API void SetMaxSpans(int32 InMaxSpans);

	/** Copies of the recorded spans, in the order they started. */
	ONLINETRACINGTESTSUPPORT_API TArray<FRecordedSpan> GetSpans() const;

	/** Spans stored since the last Reset(), ended or not; dropped spans are not counted. */
	ONLINETRACINGTESTSUPPORT_API int32 GetNumSpans() const;

	/**
	 * The first recorded span with this exact name, or null: span names are printable ASCII literals, compared
	 * exactly. The span stays valid until Reset() or destruction; read it once the code writing to it has finished.
	 */
	ONLINETRACINGTESTSUPPORT_API const FRecordedSpan* FindSpan(FAnsiStringView SpanName) const;

	/** The recorded span with this context's ids, or null. Valid as for FindSpan(SpanName). */
	ONLINETRACINGTESTSUPPORT_API const FRecordedSpan* FindSpan(const FSpanContext& Context) const;

	/** Copies of Parent's direct children, in the order they started. */
	ONLINETRACINGTESTSUPPORT_API TArray<FRecordedSpan> GetChildren(const FRecordedSpan& Parent) const;

	/** Spans not recorded because the span capacity was full. */
	ONLINETRACINGTESTSUPPORT_API int32 GetNumDroppedSpans() const;

	/**
	 * Parent ids not reserved because MaxReservedSerials serials already were: a later span may repeat such a parent's
	 * id, but the parent's own child never takes its span id. Reset() keeps this count, as it keeps the reservations.
	 */
	ONLINETRACINGTESTSUPPORT_API int32 GetNumDroppedReservations() const;

	/**
	 * Recorded spans, dropped ones excluded, that have not ended, including those recorded before a Reset(). A handle
	 * to one of them calls into this recorder when it ends, so the recorder must outlive it.
	 */
	ONLINETRACINGTESTSUPPORT_API int32 GetNumLiveSpans() const;

	/**
	 * Forgets every recorded span and the dropped span count, freeing what FindSpan returned. Settings are kept,
	 * spans live at the reset stop recording though they still count as live until they end, and ids keep counting,
	 * so no later span shares an id with an earlier one still in use. Reserved serials and their dropped count stay.
	 */
	ONLINETRACINGTESTSUPPORT_API void Reset();

	/**
	 * Serial in big-endian order. A recorder made while no other is alive gives its Nth span started, dropped or not,
	 * MakeSpanId(N), skipping every serial that would repeat a trace or span id of a parent it was given, up to
	 * MaxReservedSerials of them at once; others put their ordinal in its high byte. A child never takes its own
	 * parent's span id, whatever the cap; only a later span may repeat a dropped parent's id.
	 */
	static ONLINETRACINGTESTSUPPORT_API FSpanId MakeSpanId(uint64 Serial);

	/** Serial in big-endian order in the last eight bytes: the trace id of a root started as span Serial. */
	static ONLINETRACINGTESTSUPPORT_API FTraceId MakeTraceId(uint64 Serial);

private:
	// Reached only through the provider interfaces, as the macros and the registry reach every provider. Not exported:
	// the exported destructor emits the vtable in this module.
	//~ Begin ITraceProvider
	virtual bool ShouldEnableScope(const FTraceScope& Scope) const override;
	virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) override;
	//~ End ITraceProvider

	//~ Begin ISpanRecorder
	virtual bool IsRecording(FSpanRecordId Id) const override;
	virtual void SetAttribute(FSpanRecordId Id, const FSpanAttribute& Attribute) override;
	virtual void AddEvent(FSpanRecordId Id, FSpanName Name, TConstArrayView<FSpanAttribute> Attributes) override;
	virtual void SetStatus(FSpanRecordId Id, ESpanStatus Status, FAnsiStringView ErrorCode) override;
	virtual void End(FSpanRecordId Id) override;
	//~ End ISpanRecorder

	/** A scope set by name. */
	struct FScopeSetting
	{
		FString Name;
		bool bEnabled = true;
	};

	FRecordedSpan* FindLiveSpan(FSpanRecordId Id);
	void RefreshScopesIfInstalled() const;
	/** Makes later spans skip the unused serial these id bytes were made from, if any. Called with the lock held. */
	void ReserveSerialOf(TConstArrayView<uint8> IdBytes);
	/** The live state IsRecording reads for the span stored at Index, made on first use. Called with the lock held. */
	std::atomic<uint64>& GetOrMakeSlotState(int32 Index);

	static constexpr int32 SlotsPerChunk = 1024;
	static constexpr int32 NumSlotChunks = MaxStoredSpans / SlotsPerChunk;

	/**
	 * Per stored span, the generation it was recorded in while it is live, else 0, so IsRecording needs no lock.
	 * Chunks are made under the lock, never moved, and freed with the recorder.
	 */
	std::atomic<std::atomic<uint64>*> SlotStates[NumSlotChunks] = {};
	mutable UE::FMutex Mutex;
	/** Held by pointer, so a span found by FindSpan stays put while more start. */
	TArray<TUniquePtr<FRecordedSpan>> Spans;
	/** An array, not a TMap: FString keys compare case-insensitively, and scope names must not. */
	TArray<FScopeSetting> ScopeSettings;
	/** Spans live when Reset() ran, by record id, until they end. */
	TSet<TTuple<uint32, uint64>> LiveSpansBeforeReset;
	bool bScopesEnabledByDefault = true;
	bool bRootsSampled = true;
	int32 MaxAttributesPerSpan = Unlimited;
	int32 MaxEventsPerSpan = Unlimited;
	int32 MaxSpans = Unlimited;
	int32 NumDroppedSpans = 0;
	/** The serial number of the next span to start; ids are made from it. Never restarts. */
	uint64 NextSerial = 1;
	/**
	 * Unused serials, prefix included, whose ids a parent given to StartSpan already holds; skipped when reached. At
	 * most MaxReservedSerials, and kept on Reset(): a parent kept across it would otherwise get a duplicate id.
	 */
	TSet<uint64> ReservedSerials;
	/** Reservations not made because ReservedSerials was full; kept on Reset(), as the set is. */
	int32 NumDroppedReservations = 0;
	/** The lowest number no other live recorder held when this one was made. */
	int32 Ordinal = 0;
	/** Ordinal, in the high byte of every serial. */
	uint64 SerialPrefix = 0;
	/** Changes on Reset(), so handles to forgotten spans no longer match. */
	uint64 Generation = 1;
};

} // UE::Online::Trace::Test
