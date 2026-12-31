// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/Span.h"

#include "AutoRTFM.h"
#include "Containers/UnrealString.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/TraceProvider.h"

#include <atomic>

namespace UE::Online::Trace::Private
{

namespace
{
	/** The span's name and scope, for a report about what a provider returned. */
	FString DescribeSpan(const FTraceScope& Scope, const FSpanName Name)
	{
		return FString::Printf(TEXT("%s in scope %s"), *FString(Name.GetLiteral()), *FString(Scope.GetName()));
	}
}

FSpanHandle StartSpanInProvider(const FTraceScope& Scope, const FSpanName Name, const ESpanKind Kind, const FSpanContext& Parent)
{
	// Pairs with the release store of bEnabled in ApplyProvider, so the provider that enabled Scope is visible after
	// the relaxed IsEnabled(); without it, weakly ordered hardware may read null here.
	std::atomic_thread_fence(std::memory_order_acquire);
	ITraceProvider* const Provider = GetTraceProvider();
	// The provider that enabled Scope may have been removed since; SetTraceProvider forbids a replacement meanwhile.
	if (!Provider)
	{
		return FSpanAccess::MakeUnrecordedHandle(Parent);
	}
	const FSpanStartRequest Request{ Scope, Name, Kind, Parent };
	FSpanHandle Started;
	if (AutoRTFM::IsClosed())
	{
		// The provider is not transactional. An abort ends the span the transaction started, and its rollback restores
		// the thread's span context stack.
		UE_AUTORTFM_OPEN
		{
			Started = Provider->StartSpan(Request);
		};
		if (FSpanAccess::HasRecorder(Started))
		{
			FSpanAccess::PushAbortHandler(Started);
		}
	}
	else
	{
		Started = Provider->StartSpan(Request);
	}
	const FSpanContext& Context = Started.GetContext();
	ensureMsgf(!FSpanAccess::HasRecorder(Started) || Context.IsValid(),
		TEXT("A trace provider recorded span %s without a valid context, so nothing can be parented to it."), *DescribeSpan(Scope, Name));
	ensureMsgf(!Parent.IsValid() || Context.GetTraceId() == Parent.GetTraceId(),
		TEXT("A trace provider started span %s outside its parent's trace; the span must continue the parent's trace."), *DescribeSpan(Scope, Name));
	ensureMsgf(!Parent.IsValid() || !(Context.GetSpanId() == Parent.GetSpanId()),
		TEXT("A trace provider gave span %s its parent's span id; every started span needs a new one."), *DescribeSpan(Scope, Name));
	return Started;
}

void FSpanAccess::PushAbortHandler(const FSpanHandle& Span)
{
	ISpanRecorder* const Recorder = Span.Recorder;
	const uint64 PackedId = PackRecordId(Span.RecordId);
	// Two words, within the inline storage of the runtime's task, so the push allocates nothing.
	AutoRTFM::PushOnAbortHandler(GetAbortKey(Recorder, PackedId), [Recorder, PackedId]()
	{
		EndAborted(*Recorder, UnpackRecordId(PackedId));
	});
}

} // UE::Online::Trace::Private
