// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/AnsiString.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/StringView.h"
#include "Containers/UnrealString.h"
#include "CoreTypes.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/TraceNameRegistry.h"
#include "Online/Trace/TraceTypes.h"
#include "Misc/Optional.h"

namespace UE::Online::Trace
{

#if UE_ONLINE_TRACING_TEST_SEAMS
/** Defined only by tests; nothing else may define it. */
struct FTracingResourceTestAccess;
#endif

/** OnlineTracing's own Resource keys, class None; a project may replace only service.name. */
namespace ResourceAttributes
{
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ServiceName, "service.name", None, Identifier, 128);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(ServiceInstanceId, "service.instance.id", None, Identifier, 32);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(TelemetrySdkName, "telemetry.sdk.name", None, Identifier, 64);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(TelemetrySdkLanguage, "telemetry.sdk.language", None, Enumerated, 16);
	UE_ONLINE_TRACE_DECLARE_STRING_ATTRIBUTE(TelemetrySdkVersion, "telemetry.sdk.version", None, Identifier, 64);
}

/**
 * The attributes that describe the process every span comes from: string values of declared string keys. Immutable
 * once published; names compare case-sensitively.
 */
class FTracingResource
{
public:
	struct FEntry
	{
		FAnsiString Name;
		FAttributeKeyId Id;
		EAttributeSensitivity Sensitivity = EAttributeSensitivity::Unclassified;
		EAttributeShape Shape = EAttributeShape::Identifier;
		uint16 MaxBytes = 0;
		FString Value;
		/**
		 * Views the declaring module's literal, so only until SetTracingResource resolves it; unset in a published
		 * Resource.
		 */
		TOptional<TAttributeKey<EAttributeType::String>> DeclaredKey;
	};

	/** Replaces the entry of the same name. */
	ONLINETRACING_API void Set(const TAttributeKey<EAttributeType::String>& Key, FString&& Value);

	/** The value of the key named exactly Name, or null. */
	ONLINETRACING_API const FString* Find(FAnsiStringView Name) const;

	TConstArrayView<FEntry> GetEntries() const
	{
		return Entries;
	}

private:
	friend class FTracingProvider;
	friend class FTracingRedactor;
#if UE_ONLINE_TRACING_TEST_SEAMS
	friend struct FTracingResourceTestAccess;
#endif

	/** For the module's own Resources; a project sets a value through its declared key. */
	void Set(FEntry&& Entry);

	TArray<FEntry> Entries;
};

} // UE::Online::Trace
