// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/Array.h"
#include "Containers/ContainerAllocationPolicies.h"
#include "CoreTypes.h"
#include "HAL/UnrealMemory.h"
#include "Math/UnrealMathUtility.h"

namespace UE::Online::Trace
{

/** How a TArray takes its first allocation: grown by SetNum or AddZeroed, or reserved by Reserve or Reset(Num). */
enum class ETracingArrayAllocation : uint8
{
	Grow,
	Reserve,
};

// The first grow below is TArray's only while its first allocation takes no slack beyond the allocator's quantum.
static_assert(CONTAINER_INITIAL_ALLOC_ZERO_SLACK, "GetTracingArrayBytes models a first allocation with no slack.");
static_assert(!UE_ENABLE_ARRAY_SLACK_TRACKING, "GetTracingArrayBytes models allocations with no tracking header.");

/**
 * The bytes FMemory::QuantizeSize gives a TArray's first allocation of Num elements, tail included, which
 * GetAllocatedSize leaves out. 0 for none.
 */
template <typename ElementType>
SIZE_T GetTracingArrayBytes(const int32 Num, const ETracingArrayAllocation Allocation = ETracingArrayAllocation::Grow)
{
	if (Num <= 0)
	{
		return 0;
	}
#if AGGRESSIVE_MEMORY_SAVING
	constexpr SIZE_T FirstGrow = 1;
#else
	constexpr SIZE_T FirstGrow = 4;
#endif
	const SIZE_T NumElements = Allocation == ETracingArrayAllocation::Grow ? FMath::Max<SIZE_T>(static_cast<SIZE_T>(Num), FirstGrow) : static_cast<SIZE_T>(Num);
	return FMemory::QuantizeSize(NumElements * sizeof(ElementType), alignof(ElementType));
}

/** Its whole elements' bytes quantized: the bin its first allocation took. 0 for none. */
template <typename ElementType, typename AllocatorType>
SIZE_T GetTracingAllocatedBytes(const TArray<ElementType, AllocatorType>& Array)
{
	return Array.Max() > 0 ? FMemory::QuantizeSize(Array.GetAllocatedSize(), alignof(ElementType)) : 0;
}

} // UE::Online::Trace
