// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "AutoRTFM.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "CoreTypes.h"
#include "Delegates/IntegerSequence.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/SpanRecorder.h"
#include "Online/Trace/TraceTypes.h"
#include "Templates/Tuple.h"
#include "Templates/UnrealTemplate.h"

#include <type_traits>

namespace UE::Online::Trace
{

class ITraceProvider;

namespace Private
{
	struct FSpanAccess;

	/** How an event argument is held until its attribute is built: a number by value, a key or text by reference. */
	template <typename ArgType>
	using TEventArgumentHolder_T = std::conditional_t<std::is_arithmetic_v<std::remove_cv_t<std::remove_reference_t<ArgType>>>,
		std::remove_cv_t<std::remove_reference_t<ArgType>>, ArgType&&>;

	/**
	 * An event's Key, Value arguments, built from one braced list, which is read left to right: a bool or a number is
	 * copied as its argument is read, so a later argument that changes it does not change it here. Text is viewed, so
	 * a holder is built and passed to the write in one full expression, and never kept.
	 */
	template <typename... ArgTypes>
	struct TEventArguments
	{
		TEventArguments(TEventArgumentHolder_T<ArgTypes>... InValues)
			: Values(Forward<TEventArgumentHolder_T<ArgTypes>>(InValues)...)
		{
		}

		TEventArguments(const TEventArguments&) = delete;
		TEventArguments& operator=(const TEventArguments&) = delete;

		TTuple<TEventArgumentHolder_T<ArgTypes>...> Values;
	};

	template <typename... ArgTypes>
	TEventArguments(ArgTypes&&...) -> TEventArguments<ArgTypes...>;

	/** Runs Body open from closed transactional code, since providers and recorders are not transactional. */
	template <typename BodyType>
	FORCEINLINE void RunOpen(BodyType&& Body)
	{
		if (AutoRTFM::IsClosed())
		{
			UE_AUTORTFM_OPEN
			{
				Body();
			};
		}
		else
		{
			Body();
		}
	}
}

/**
 * A copyable reference to a span, safe on any thread, written through the UE_ONLINE_TRACE_* macros. It carries the
 * context by value, readable in every state. Any copy may End() the span, any number of times, for every holder; the
 * recorder it was made with must outlive every copy.
 */
class FSpanHandle
{
public:
	/** A Null handle: no context, and every call does nothing. */
	FSpanHandle() = default;

	/** True when the span carries a context, recorded or not. */
	bool IsValid() const
	{
		return Context.IsValid();
	}

	/** True while the span is recorded in this process and not yet ended. */
	bool IsRecording() const
	{
		if (!Recorder)
		{
			return false;
		}
		bool bRecording = false;
		Private::RunOpen([this, &bRecording]()
		{
			bRecording = Recorder->IsRecording(RecordId);
		});
		return bRecording;
	}

	/** True when the span's trace is exported, as decided when it started. */
	bool IsSampled() const
	{
		return Context.IsSampled();
	}

	const FSpanContext& GetContext() const&
	{
		return Context;
	}

	/** A reference into a temporary handle would dangle once the statement ends, so it is refused. */
	void GetContext() const&& = delete;

	/** From closed transactional code it ends the span open and removes the abort handler its start pushed. */
	void End() const;

private:
	friend struct Private::FSpanAccess;
	/** Its protected MakeSpanHandle is the only way to give a handle a recorder. */
	friend class ITraceProvider;

	FSpanContext Context;
	/** Set when the provider recorded the span, and kept after it ends: the recorder ignores calls for an ended span. */
	ISpanRecorder* Recorder = nullptr;
	FSpanRecordId RecordId;
};

/**
 * Owns a span on one thread at a time and ends it when destroyed, so an abandoned span still ends. Move-only. End()
 * lets go of the recorder, so an ended owned span never reaches it again and may outlive it; its handles do not.
 */
class FOwnedSpan
{
public:
	/** An empty span: Null, and every call does nothing. */
	FOwnedSpan() = default;

	FOwnedSpan(FOwnedSpan&& Other) noexcept
		: Handle(Other.Handle)
	{
		Other.Handle = FSpanHandle();
	}

	/** Ends the span this one held, then takes Other's. */
	FOwnedSpan& operator=(FOwnedSpan&& Other) noexcept
	{
		if (this != &Other)
		{
			Handle.End();
			Handle = Other.Handle;
			Other.Handle = FSpanHandle();
		}
		return *this;
	}

	FOwnedSpan(const FOwnedSpan&) = delete;
	FOwnedSpan& operator=(const FOwnedSpan&) = delete;

	~FOwnedSpan()
	{
		Handle.End();
	}

	/** A copyable handle to the same span, for continuations. */
	const FSpanHandle& GetHandle() const&
	{
		return Handle;
	}

	/** A temporary span ends with the statement that made it, so its handle is refused. */
	void GetHandle() const&& = delete;

	bool IsValid() const
	{
		return Handle.IsValid();
	}

	bool IsRecording() const
	{
		return Handle.IsRecording();
	}

	bool IsSampled() const
	{
		return Handle.IsSampled();
	}

	const FSpanContext& GetContext() const&
	{
		return Handle.GetContext();
	}

	/** A reference into a temporary span would dangle once the statement ends, so it is refused. */
	void GetContext() const&& = delete;

	/** Ends the span, keeping its context. Safe to call more than once, and from whichever thread owns the span now. */
	void End();

private:
	friend struct Private::FSpanAccess;

	explicit FOwnedSpan(const FSpanHandle& InHandle)
		: Handle(InHandle)
	{
	}

	FSpanHandle Handle;
};

namespace Private
{
	/**
	 * With ITraceProvider::MakeSpanHandle, the only way into a span's private parts, for the interface's inline code
	 * and the write macros, and the only caller of a recorder's SetAttribute and AddEvent.
	 */
	struct FSpanAccess
	{
		/** A handle that records nothing and carries Context: no context at all when Context is invalid. */
		static FSpanHandle MakeUnrecordedHandle(const FSpanContext& Context)
		{
			FSpanHandle Handle;
			Handle.Context = Context;
			return Handle;
		}

		/** A remote or invalid context is returned unchanged: it never has local flags. */
		static FSpanContext WithLocalFlags(const FSpanContext& Context, const ESpanLocalFlags LocalFlags)
		{
			FSpanContext Result = Context;
			if (Result.IsValid() && !Result.IsRemote())
			{
				Result.LocalFlags = LocalFlags;
			}
			return Result;
		}

		/** A remote or invalid context is returned unchanged. */
		static FSpanContext WithPlayInEditorId(const FSpanContext& Context, const int16 InstanceId)
		{
			FSpanContext Result = Context;
			if (Result.IsValid() && !Result.IsRemote())
			{
				Result.PlayInEditorId = InstanceId;
			}
			return Result;
		}

		static FOwnedSpan MakeOwnedSpan(const FSpanHandle& Handle)
		{
			return FOwnedSpan(Handle);
		}

		/** True when a provider records the span, ended or not: it holds a recorder. */
		static bool HasRecorder(const FSpanHandle& Span)
		{
			return Span.Recorder != nullptr;
		}

		/** Index in the low 16 bits and Generation in the 48 above: one value per live span of a recorder, unpacked whole. */
		static constexpr uint64 PackRecordId(const FSpanRecordId Id)
		{
			return ((Id.Generation & FSpanRecordId::MaxGeneration) << 16) | (Id.Index & FSpanRecordId::MaxIndex);
		}

		static constexpr FSpanRecordId UnpackRecordId(const uint64 PackedId)
		{
			return FSpanRecordId{ static_cast<uint32>(PackedId & FSpanRecordId::MaxIndex), PackedId >> 16 };
		}

#if UE_AUTORTFM
		static_assert(sizeof(UPTRINT) == sizeof(uint64), "The abort key holds a whole packed record id.");
#endif

		/** The recorder and the packed record id, so ending a stale handle never pops the handler of a later span. */
		static const void* GetAbortKey(const ISpanRecorder* const Recorder, const uint64 PackedId)
		{
			return reinterpret_cast<const void*>(reinterpret_cast<UPTRINT>(Recorder) + static_cast<UPTRINT>(PackedId));
		}

		static const void* GetAbortKey(const FSpanHandle& Span)
		{
			return GetAbortKey(Span.Recorder, PackRecordId(Span.RecordId));
		}

		/** From closed code, after a recorded start: an abort ends the span with an "aborted" event. */
		static void PushAbortHandler(const FSpanHandle& Span);

		/** What a transaction's abort does to a span it started. */
		static void EndAborted(ISpanRecorder& Recorder, const FSpanRecordId Id)
		{
			Recorder.AddEvent(Id, "aborted", TConstArrayView<FSpanAttribute>());
			Recorder.End(Id);
		}

		/** Constrained rather than checked in the body, so a compiled-out write, which instantiates no body, still checks it. */
		template <EAttributeType Type, typename ValueType>
			requires CAttributeValueOf<ValueType, Type>
		static void SetAttribute(const FSpanHandle& Span, const TAttributeKey<Type>& Key, ValueType&& Value)
		{
			if (Span.Recorder)
			{
				// Built in the caller's mode, before the open call, as AddEventWithAttributes builds its attributes, so
				// a value's conversion made in a transaction is undone with it.
				const FSpanAttribute Attribute(Key, Forward<ValueType>(Value));
				RunOpen([&Span, &Attribute]()
				{
					Span.Recorder->SetAttribute(Span.RecordId, Attribute);
				});
			}
		}

		/** An event with no attributes. */
		static void AddEvent(const FSpanHandle& Span, const FSpanName Name)
		{
			if (Span.Recorder)
			{
				RunOpen([&Span, Name]()
				{
					Span.Recorder->AddEvent(Span.RecordId, Name, TConstArrayView<FSpanAttribute>());
				});
			}
		}

		/**
		 * Arguments holds the event's attributes as Key, Value pairs, built in this call's full expression, so a
		 * temporary string a value views lives until the recorder returns. Constrained so a direct caller gets the
		 * check that UE_ONLINE_TRACE_ADD_EVENT asserts with a message.
		 */
		template <typename... ArgTypes>
			requires (sizeof...(ArgTypes) > 0) && CEventAttributeArguments<ArgTypes...>
		static void AddEvent(const FSpanHandle& Span, const FSpanName Name, TEventArguments<ArgTypes...>&& Arguments)
		{
			if (Span.Recorder)
			{
				AddEventWithAttributes(Span, Name, TMakeIntegerSequence<uint32, sizeof...(ArgTypes) / 2>(), Arguments);
			}
		}

		static void SetStatus(const FSpanHandle& Span, const ESpanStatus Status, const FAnsiStringView ErrorCode)
		{
			if (Span.Recorder)
			{
				RunOpen([&Span, Status, ErrorCode]()
				{
					Span.Recorder->SetStatus(Span.RecordId, Status, ErrorCode);
				});
			}
		}

	private:
		/** Builds pair N of Arguments, key 2N and value 2N + 1, in an array that outlives the recorder's call. */
		template <uint32... PairIndices, typename... ArgTypes>
		static void AddEventWithAttributes(const FSpanHandle& Span, const FSpanName Name, TIntegerSequence<uint32, PairIndices...>, TEventArguments<ArgTypes...>& Arguments)
		{
			const FSpanAttribute Attributes[] =
			{
				FSpanAttribute(Arguments.Values.template Get<2 * PairIndices>(), Arguments.Values.template Get<2 * PairIndices + 1>())...
			};
			RunOpen([&Span, Name, &Attributes]()
			{
				Span.Recorder->AddEvent(Span.RecordId, Name, MakeArrayView(Attributes));
			});
		}
	};

	/** The handle of whichever span type a macro is given. Temporary owning spans are refused: they end at once. */
	inline const FSpanHandle& GetSpanHandle(const FSpanHandle& Span)
	{
		return Span;
	}

	inline FSpanHandle GetSpanHandle(const FSpanHandle&& Span)
	{
		return Span;
	}

	inline const FSpanHandle& GetSpanHandle(const FOwnedSpan& Span)
	{
		return Span.GetHandle();
	}

	void GetSpanHandle(const FOwnedSpan&& Span) = delete;
}

inline void FSpanHandle::End() const
{
	if (Recorder)
	{
		Private::RunOpen([this]()
		{
			Recorder->End(RecordId);
		});
		if (AutoRTFM::IsClosed())
		{
			AutoRTFM::PopOnAbortHandler(Private::FSpanAccess::GetAbortKey(*this));
		}
	}
}

inline void FOwnedSpan::End()
{
	// From closed code, the recorder's End runs open while this reset is undone by an abort, so a span started before
	// the transaction stays ended while the owner's handle comes back.
	Handle.End();
	Handle = Private::FSpanAccess::MakeUnrecordedHandle(Handle.GetContext());
}

} // UE::Online::Trace
