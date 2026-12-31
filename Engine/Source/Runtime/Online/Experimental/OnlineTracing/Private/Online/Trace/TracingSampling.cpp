// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Online/Trace/TracingSampling.h"

namespace UE::Online::Trace
{

FTraceIdRatioSampler::FTraceIdRatioSampler(const double Rate)
	: Threshold(GetThreshold(Rate))
{
}

uint64 FTraceIdRatioSampler::GetThreshold(const double Rate)
{
	constexpr uint64 All = uint64(1) << 56;
	// Exact at both ends, so rate 0 samples nothing and rate 1 everything; NaN samples nothing.
	if (!(Rate > 0.0))
	{
		return 0;
	}
	if (Rate >= 1.0)
	{
		return All;
	}
	return static_cast<uint64>(Rate * static_cast<double>(All));
}

uint64 FTraceIdRatioSampler::GetLow56Bits(const FTraceId& TraceId)
{
	// The id's bytes are most significant first, so the rightmost 56 bits are its last seven bytes.
	const TConstArrayView<uint8> Bytes = TraceId.GetBytes();
	uint64 Part = 0;
	for (int32 Index = FTraceId::NumBytes - 7; Index < FTraceId::NumBytes; ++Index)
	{
		Part = (Part << 8) | Bytes[Index];
	}
	return Part;
}

} // UE::Online::Trace
