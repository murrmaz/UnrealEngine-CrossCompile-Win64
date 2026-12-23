// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/HashTable.h"
#include "Containers/Map.h"
#include "Containers/SetUtilities.h"
#include "HAL/Platform.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector.h"

namespace UE::Geometry
{

/** @return a hash of a position's coordinates, with special handling so the sign of a zero doesn't affect the hash. */
inline uint32 HashPosition(const FVector3f& Position)
{
	return Murmur32({
		Position.X == 0.0f ? 0u : FMath::AsUInt(Position.X),
		Position.Y == 0.0f ? 0u : FMath::AsUInt(Position.Y),
		Position.Z == 0.0f ? 0u : FMath::AsUInt(Position.Z)
	});
}

/** @return a hash of a position's coordinates, with special handling so the sign of a zero doesn't affect the hash. */
inline uint32 HashPosition(const FVector3d& Position)
{
	return static_cast<uint32>(Murmur64({
		Position.X == 0.0 ? 0ull : FMath::AsUInt(Position.X),
		Position.Y == 0.0 ? 0ull : FMath::AsUInt(Position.Y),
		Position.Z == 0.0 ? 0ull : FMath::AsUInt(Position.Z)
	}));
}

/**
 * Key funcs for a TMap with positions as keys.
 * Note: Unlike the default TVector hash, this hashes +0 and -0 to the same key.
 *
 * TMap<FVector3d, int32, FDefaultSetAllocator, TPositionMapKeyFuncs<FVector3d, int32>> VertexAtPosition;
 */
template<typename VectorType, typename ValueType>
struct TPositionMapKeyFuncs : TDefaultMapKeyFuncs<VectorType, ValueType, false>
{
	static uint32 GetKeyHash(const VectorType& Position)
	{
		return HashPosition(Position);
	}
};

/**
 * Key funcs for a TSet of positions.
 * Note: Unlike the default TVector hash, this hashes +0 and -0 to the same key.
 *
 * TSet<FVector3d, TPositionSetKeyFuncs<FVector3d>> Positions;
 */
template<typename VectorType>
struct TPositionSetKeyFuncs : DefaultKeyFuncs<VectorType, false>
{
	static uint32 GetKeyHash(const VectorType& Position)
	{
		return HashPosition(Position);
	}
};

} // namespace UE::Geometry
