// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Misc/EnumClassFlags.h"
#include "Online/Trace/TraceIds.h"

#include <type_traits>

namespace UE::Online::Trace
{

/** W3C trace flags. A context keeps only Sampled and drops every other bit it is given. */
enum class ETraceFlags : uint8
{
	None = 0,
	/** The trace is to be exported, not only recorded in this process. */
	Sampled = 1 << 0,
};
ENUM_CLASS_FLAGS(ETraceFlags)

/** Whether the process a context came from may decide sampling for this one. */
enum class EPeerTrust : uint8
{
	/** Another part of the same deployment, such as a server calling a service: its sampled flag is kept. */
	Trusted,
	/** A client, or anything outside the deployment: its trace id is kept, its sampled flag is dropped, and the receiver decides sampling. */
	Untrusted,
};

/** Where a span context was created. Only this process knows: a traceparent does not carry it. */
enum class ESpanContextOrigin : uint8
{
	/** In this process. */
	Local,
	/** In another process that is trusted, and received from it, for example in a traceparent. */
	TrustedRemote,
	/** In another process that is not trusted, such as a client, and received from it. */
	UntrustedRemote,
};

/** Bits for this process only, never serialized; only a provider sets them, on a local context. */
enum class ESpanLocalFlags : uint8
{
	None = 0,
	/**
	 * Set by the OnlineTracing provider on a span it records; a child of a local parent records only when its parent
	 * has it.
	 */
	Recorded = 1 << 0,
	/** This process keeps the span's trace past normal eviction, should it fail; a local child inherits it. */
	Kept = 1 << 1,
	/** The span started in a failure-watch scope, or under a local parent that did; a local child inherits it. */
	Watched = 1 << 2,
};
ENUM_CLASS_FLAGS(ESpanLocalFlags)

namespace Private
{
	struct FSpanAccess;
}

/**
 * The ids and flags of a span that travel with work across threads and processes. 32 bytes, aligned to 16, so copies
 * stay cheap and aligned. Types that embed it inherit the alignment.
 */
class alignas(16) FSpanContext
{
public:
	/** An invalid context: no trace, not sampled, local. */
	FSpanContext() = default;

	/**
	 * A context missing either id is the invalid context, whatever flags and origin it is given, and a context from an
	 * untrusted peer never carries the sampled flag. Code building a context from another process's data passes its origin.
	 * It has no local flags: only the provider that records the span sets them.
	 */
	FSpanContext(const FTraceId& InTraceId, const FSpanId& InSpanId, const ETraceFlags InFlags, const ESpanContextOrigin InOrigin = ESpanContextOrigin::Local)
	{
		if (InTraceId.IsValid() && InSpanId.IsValid())
		{
			TraceId = InTraceId;
			SpanId = InSpanId;
			Flags = InOrigin == ESpanContextOrigin::UntrustedRemote ? ETraceFlags::None : InFlags & ETraceFlags::Sampled;
			Origin = InOrigin;
		}
	}

	/** True when both the trace id and the span id are set. */
	bool IsValid() const
	{
		return TraceId.IsValid() && SpanId.IsValid();
	}

	/** True when the trace is to be exported. Never true for a context from an untrusted peer. */
	bool IsSampled() const
	{
		return EnumHasAnyFlags(Flags, ETraceFlags::Sampled);
	}

	/** True when the context came from another process, trusted or not. False for an invalid context. */
	bool IsRemote() const
	{
		return Origin != ESpanContextOrigin::Local;
	}

	/** A local flag: see ESpanLocalFlags::Recorded. False for a span another provider records. */
	bool HasRecordedFlag() const
	{
		return EnumHasAnyFlags(LocalFlags, ESpanLocalFlags::Recorded);
	}

	/** A local flag: see ESpanLocalFlags::Kept. */
	bool IsKept() const
	{
		return EnumHasAnyFlags(LocalFlags, ESpanLocalFlags::Kept);
	}

	/** A local flag: see ESpanLocalFlags::Watched. */
	bool IsWatched() const
	{
		return EnumHasAnyFlags(LocalFlags, ESpanLocalFlags::Watched);
	}

	/** -1 for none, and always outside the editor. Local only: set by a provider, inherited by local children. */
	int16 GetPlayInEditorId() const
	{
		return PlayInEditorId;
	}

	/** True when the context came from a process that is not trusted. False for an invalid context. */
	bool IsFromUntrustedPeer() const
	{
		return Origin == ESpanContextOrigin::UntrustedRemote;
	}

	const FTraceId& GetTraceId() const
	{
		return TraceId;
	}

	const FSpanId& GetSpanId() const
	{
		return SpanId;
	}

	bool operator==(const FSpanContext& Other) const = default;

private:
	friend struct Private::FSpanAccess;

	FTraceId TraceId;
	FSpanId SpanId;
	ETraceFlags Flags = ETraceFlags::None;
	ESpanContextOrigin Origin = ESpanContextOrigin::Local;
	/** Local only; compared by equality. */
	ESpanLocalFlags LocalFlags = ESpanLocalFlags::None;
	/** Always zero: it aligns the instance below, so no byte is indeterminate. */
	uint8 Reserved = 0;
	/** Local only, compared by equality; -1 for none. */
	int16 PlayInEditorId = -1;
	/** Always zero, so a copy carries no indeterminate bytes and the alignment adds no padding of its own. */
	uint8 Padding[32 - FTraceId::NumBytes - FSpanId::NumBytes - sizeof(ETraceFlags) - sizeof(ESpanContextOrigin) - sizeof(ESpanLocalFlags) - sizeof(uint8) - sizeof(int16)] = {};
};

static_assert(std::is_trivially_copyable_v<FSpanContext>);
static_assert(sizeof(FSpanContext) == 32);
static_assert(alignof(FSpanContext) == 16);
// Every byte belongs to a field, so a narrower field shows here instead of as an indeterminate byte.
static_assert(std::has_unique_object_representations_v<FSpanContext>);

} // UE::Online::Trace
