// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "Misc/StringBuilder.h"
#include "Online/Trace/OnlineTracingConfig.h"
#include "Online/Trace/SpanContext.h"

namespace UE::Online::Trace
{

/**
 * Appends Context as a W3C traceparent value, "00-<trace id>-<span id>-<flags>", in lowercase hex.
 * Only the sampled flag is written. Appends nothing when Context is invalid, and allocates nothing
 * unless Out has to grow.
 */
ONLINETRACINGINTERFACE_API void FormatTraceparent(const FSpanContext& Context, FStringBuilderBase& Out);

/**
 * Reads a W3C traceparent value, without surrounding whitespace, into a remote context. PeerTrust is Trusted only for
 * a server or service of the same deployment, and only then is the sampled flag kept. Invalid when Value is malformed,
 * has uppercase hex, version ff, an all-zero id, or data after version 00's flags. Allocates nothing.
 */
[[nodiscard]] ONLINETRACINGINTERFACE_API FSpanContext ParseTraceparent(FStringView Value, EPeerTrust PeerTrust);

inline namespace UE_ONLINE_TRACE_ENABLED_NAMESPACE
{

/**
 * Sets the traceparent header on Request, any type with SetHeader(Name, Value) taking FString or FStringView,
 * such as IHttpRequest. Sets nothing for an invalid context, or when tracing is compiled out, so a request that is
 * reused keeps the traceparent it was last given. Allocates the value's string on every call.
 */
template <typename RequestType>
void InjectTraceparent(RequestType& Request, const FSpanContext& Context)
{
#if UE_ONLINE_TRACING_ENABLED
	if (Context.IsValid())
	{
		TStringBuilder<64> Value;
		FormatTraceparent(Context, Value);
		static const FString HeaderName(TEXT("traceparent"));
		Request.SetHeader(HeaderName, FString(Value.ToView()));
	}
#endif
}

} // UE_ONLINE_TRACE_ENABLED_NAMESPACE

} // UE::Online::Trace
