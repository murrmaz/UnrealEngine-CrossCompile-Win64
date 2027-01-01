// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingSharedWrites.h"

#include "HAL/PlatformTLS.h"

#if UE_ONLINE_TRACING_TEST_SEAMS
namespace UE::Online::Trace
{

uint64* FTracingSharedWrites::GetCounts()
{
	struct FCounts
	{
		uint64 PerSite[static_cast<int32>(ETracingSharedWrite::Count)] = {};
	};
	UE_MODULE_SAFE_THREAD_LOCAL(FCounts, Counts);
	return Counts.PerSite;
}

} // UE::Online::Trace
#endif
