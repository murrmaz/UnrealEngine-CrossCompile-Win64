// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreTypes.h"
#include "Online/Trace/AttributeKey.h"
#include "Online/Trace/TraceNameCacheWord.h"
#include "Online/Trace/TraceScope.h"

namespace UE::Online::Trace
{

/**
 * Reads a key's or a scope's cache word as FTraceNameCache lays it out: the epoch, the partition, why the id was
 * refused, the id.
 */
struct FTraceNameCacheWordTestAccess
{
	static uint64 GetPacked(const FAttributeKey& Key)
	{
		return Key.CacheWord.Packed.load();
	}

	static uint64 GetPacked(const FTraceScope& Scope)
	{
		return Scope.NameCacheWord.Packed.load();
	}

	template <typename OwnerType>
	static uint32 GetEpoch(const OwnerType& Owner)
	{
		return static_cast<uint32>(GetPacked(Owner) >> 32);
	}

	template <typename OwnerType>
	static uint16 GetId(const OwnerType& Owner)
	{
		return static_cast<uint16>(GetPacked(Owner));
	}
};

} // UE::Online::Trace
