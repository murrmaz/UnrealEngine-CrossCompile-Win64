// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Online/Trace/TraceIds.h"

namespace UE::Online::Trace
{

/** Decides whether a trace is sampled from its id alone, so the same id gets the same answer. Any thread. */
class ITracingSampler
{
public:
	virtual ~ITracingSampler() = default;

	virtual bool IsSampled(const FTraceId& TraceId) const = 0;
};

/**
 * Below Rate x 2^56 on the id's last 56 bits, so every process at one rate decides a trace alike, a remote peer's
 * chosen id included, and a lower rate keeps a subset of a higher one.
 */
class FTraceIdRatioSampler final : public ITracingSampler
{
public:
	/** Rate is clamped to 0 to 1. */
	explicit FTraceIdRatioSampler(double Rate);

	/** Exactly 0 at 0 and 2^56 at 1. */
	static uint64 GetThreshold(double Rate);

	/** As an unsigned number. */
	static uint64 GetLow56Bits(const FTraceId& TraceId);

	/** Inline, so a provider that holds one by value decides with no call through the interface. */
	virtual bool IsSampled(const FTraceId& TraceId) const override
	{
		return GetLow56Bits(TraceId) < Threshold;
	}

	uint64 GetThreshold() const
	{
		return Threshold;
	}

private:
	const uint64 Threshold;
};

/** Random 64-bit values for ids and rolls. Any thread. */
class ITracingRandom
{
public:
	virtual ~ITracingRandom() = default;

	/** Nonzero. */
	virtual uint64 Next() = 0;
};

} // UE::Online::Trace
