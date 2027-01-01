// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Misc/AssertionMacros.h"
#include "Online/Trace/SpanContext.h"
#include "Online/Trace/SpanHandle.h"
#include "Online/Trace/SpanName.h"
#include "Online/Trace/SpanRecorder.h"
#include "Online/Trace/TraceScope.h"
#include "Online/Trace/TraceTypes.h"
#include "Templates/Function.h"

namespace UE::Online::Trace
{

/** A span to start, with its parent already resolved. The scope and the name are valid only during StartSpan: copy what you keep. */
struct FSpanStartRequest
{
	const FTraceScope& Scope;
	FSpanName Name;
	ESpanKind Kind = ESpanKind::Internal;
	/** The explicit parent or the thread's current span; invalid for a new trace, and remote when it came from another process, trusted or not. */
	FSpanContext Parent;
};

/**
 * What records spans in this process. A provider and the recorder its handles call are never freed while a handle may
 * still reach them, so a removed provider stays in memory. Every name it is given is valid only during the call: it
 * copies what it keeps, or keeps a registry id, valid until the registry's next epoch.
 */
class ITraceProvider
{
public:
	virtual ~ITraceProvider() = default;

	/**
	 * Whether spans from Scope should reach this provider: asked on install, for each scope listed later and on
	 * RefreshTraceScopes(), on any thread, maybe during static initialization, with the scope list locked. Be quick,
	 * wait on no thread, and neither install a provider, nor call RefreshTraceScopes or ForEachTraceScope (each refused
	 * with an ensure), nor load or unload a module that defines a scope.
	 */
	virtual bool ShouldEnableScope(const FTraceScope& Scope) const = 0;

	/**
	 * Starts a span in an enabled scope, on any thread. Takes only short leaf locks that never call out, and allocates
	 * and logs nothing but a name's first refusal. The handle's context is new and local, with a recorder only if this
	 * provider records the span. Under a valid parent, a handle outside the parent's trace or with its span id fails an
	 * ensure, recorded or not; so does a recorded handle with an invalid context. An unrecorded one at a root need not.
	 */
	virtual FSpanHandle StartSpan(const FSpanStartRequest& Request) = 0;

protected:
	/** A handle that records nothing and carries Context: no context at all when Context is invalid. */
	static FSpanHandle MakeSpanHandle(const FSpanContext& Context)
	{
		return Private::FSpanAccess::MakeUnrecordedHandle(Context);
	}

	/**
	 * A handle to a span Recorder records under Id, with its own Context. Only a provider makes one, so only a handle
	 * a provider made reaches a recorder. An index or a generation above FSpanRecordId's bounds is a checked error.
	 */
	static FSpanHandle MakeSpanHandle(const FSpanContext& Context, ISpanRecorder& Recorder, const FSpanRecordId Id)
	{
		checkf(Id.Index <= FSpanRecordId::MaxIndex, TEXT("A span record index must fit 16 bits, so the span's packed id is unique."));
		checkf(Id.Generation <= FSpanRecordId::MaxGeneration, TEXT("A span record generation must fit 48 bits, so the span's packed id names it."));
		FSpanHandle Handle;
		Handle.Context = Context;
		Handle.Recorder = &Recorder;
		Handle.RecordId = Id;
		return Handle;
	}
};

/** The installed provider, or null. */
ONLINETRACINGINTERFACE_API ITraceProvider* GetTraceProvider();

/**
 * Installs Provider, or none when null, and returns the provider it replaced; scopes are enabled as it decides.
 * Installing or removing is safe while spans start on other threads, as a removed provider stays in memory; replacing
 * one is not. A provider and its recorder outlive every handle to a span they started. From a provider callback or a
 * scope visitor it fails an ensure, changes nothing and returns the installed provider.
 */
ONLINETRACINGINTERFACE_API ITraceProvider* SetTraceProvider(ITraceProvider* Provider);

/**
 * As SetTraceProvider, but only when no provider is installed: false, changing nothing, when one is, or from a callback
 * or visitor. Of several threads calling it at once, one installs.
 */
ONLINETRACINGINTERFACE_API bool TrySetTraceProvider(ITraceProvider* Provider);

/** Asks the installed provider again which scopes to enable, after its own settings changed. Refused, like SetTraceProvider, from a callback. */
ONLINETRACINGINTERFACE_API void RefreshTraceScopes();

/**
 * Calls Visitor for every listed scope, with the list locked. Visitor may call GetTraceProvider, but must not install
 * a provider, call RefreshTraceScopes or ForEachTraceScope, nor load a module that defines a scope: such a call fails
 * an ensure and is refused. Unloading a module that defines a scope from it is a fatal error.
 */
ONLINETRACINGINTERFACE_API void ForEachTraceScope(TFunctionRef<void(const FTraceScope&)> Visitor);

} // UE::Online::Trace
