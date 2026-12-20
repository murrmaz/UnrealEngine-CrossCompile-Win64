// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Containers/UnrealString.h"
#include "Templates/UniquePtr.h"
#include "TraceServices/Model/ObjectContentRule.h"

class FInsightsTraceSession;
class IFileHandle;

namespace McpTools
{
	/**
	 * What keeps the last snapshot's objects alive, from the references traced with it
	 * (obj.TraceSnapshot refs): roots, objects garbage collection would free now, and, with OwnerPrefix, what the content
	 * under that mount holds that would go with it.
	 */
	FString TraceObjectLiveness(const FInsightsTraceSession& Session, const FString& OwnerPrefix, int32 TopN, bool bIncludeOwned, bool bIncludeExternal, bool& bOutIsError);

	/** An object's referencers, references, retained size and shortest chain from a root, in the last snapshot. */
	FString TraceObjectReferences(const FInsightsTraceSession& Session, const FString& ObjectQuery, int32 TopN, bool& bOutIsError);

	/** The memory freed if the objects whose path contains PathFilter (and class contains ClassFilter) went away. */
	FString TraceObjectWhatIf(const FInsightsTraceSession& Session, const FString& PathFilter, const FString& ClassFilter, TraceServices::EObjectWhatIfFlags Flags, int32 TopN, bool& bOutIsError);

	/** Whether TraceObjectExport can export the session, so the output file isn't opened, and emptied, for nothing. */
	bool CanTraceObjectExport(const FInsightsTraceSession& Session, FString& OutError);

	/** Writes one CSV row per object of the last snapshot, with liveness columns when it has references, to OutputFile (opened at OutputPath). */
	FString TraceObjectExport(const FInsightsTraceSession& Session, const FString& OutputPath, TUniquePtr<IFileHandle> OutputFile, const FString& OwnerPrefix, bool& bOutIsError);
}
