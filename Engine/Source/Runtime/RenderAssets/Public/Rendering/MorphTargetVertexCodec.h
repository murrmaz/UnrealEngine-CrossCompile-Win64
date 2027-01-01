// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/BitArray.h"
#include "Containers/ContainersFwd.h"
#include "Math/IntVector.h"
#include "Serialization/Archive.h"
#include "UObject/FortniteMainBranchObjectVersion.h"

struct FMorphTargetDelta;
class FDefaultBitArrayAllocator;

#define UE_API RENDERASSETS_API

namespace UE::MorphTargetVertexCodec
{

inline constexpr uint32 BatchSizeBits = 6u;
inline constexpr uint32 BatchSize = 1u << BatchSizeBits;

inline constexpr uint32 NumBatchHeaderDwords = 10u;


struct FQuantizedDelta
{
	FIntVector	Position;
	FIntVector	TangentZ;
	uint32		Index;

	bool operator==(const FQuantizedDelta&) const = default; 
};

struct FDeltaBatchHeader
{
	uint32		DataOffset = 0;
	uint32		NumElements = 0;

	bool		bTangents = false;
	bool		bCanSkipTangentsOnGPU = false;
	int8		IndexBits = 0;
	Math::TIntVector3<int8>	PositionBits = Math::TIntVector3<int8>(0);
	Math::TIntVector3<int8>	TangentZBits = Math::TIntVector3<int8>(0);
	
	uint32		IndexMin = 0;
	FIntVector	PositionMin = FIntVector::ZeroValue;
	FIntVector	TangentZMin = FIntVector::ZeroValue;

	bool operator==(const FDeltaBatchHeader&) const = default; 

	friend FArchive& operator<<(FArchive& Ar, FDeltaBatchHeader& InHeader)
	{
		Ar.UsingCustomVersion(FFortniteMainBranchObjectVersion::GUID);

		Ar << InHeader.DataOffset;
		Ar << InHeader.NumElements;
		Ar << InHeader.bTangents;
		if (Ar.IsPersistent()
			&& Ar.IsLoading()
			&& Ar.CustomVer(FFortniteMainBranchObjectVersion::GUID) < FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage)
		{
			InHeader.bCanSkipTangentsOnGPU = false;
		}
		else
		{
			Ar << InHeader.bCanSkipTangentsOnGPU;
		}
		Ar << InHeader.IndexBits;
		Ar << InHeader.PositionBits;
		Ar << InHeader.TangentZBits;
		Ar << InHeader.IndexMin;
		Ar << InHeader.PositionMin;
		Ar << InHeader.TangentZMin;
		
		return Ar;
	}
};


inline float ComputePositionPrecision(float InTargetPositionErrorTolerance)
{
	constexpr float UnrealUnitPerMeter = 100.0f;
	return InTargetPositionErrorTolerance * 2.0f * 1e-6f * UnrealUnitPerMeter;	// * 2.0 because correct rounding guarantees error is at most half of the cell size.
}

inline float ComputeTangentPrecision()
{
	return 1.0f / 2048.0f;	// Object scale irrelevant here. Let's assume ~12bits per component is plenty.
}

/** Encodes the morph deltas, using the given precision, into a pair of arrays -- one to store the header
  * data that describes a bit-packed batch of vertices and another that stores the actual bit packed vertices
  * themselves.
  * Note that due to the compressor throwing away deltas that are under the precision threshold, the number of 
  * output deltas may not match the number of deltas that end up getting packed.
  * @param InMorphDeltas The list of morph deltas that will be compressed.
  * @param InVertexNeedsTangents An optional bit array of vertices that require tangents to be present. If nullptr,
  *    then all vertices are assumed to require tangents. Used to ignore compressing tangents on sections that compute
  *    them automatically at render time.
  * @param InPositionPrecision The precision required for the compression the position data. The greater this value
  *    the fewer bits are used for storing the resulting position values.
  * @param InTangentZPrecision The precision required for the compression the tangent data. The greater this value
  *    the fewer bits are used for storing the resulting tangent values.
  * @param OutBatchHeaders The list of block headers for each compressed block of morph deltas. Multiple headers are
  *    required since the final amount of bits required is dependent on the spread of position/tangent values within
  *    each block.
  * @param OutCompressedVertices The actual compressed data.
  *
  * Outside this module only tests call this. It is exported for the ones in Engine.
  */
UE_API void Encode(
	TConstArrayView<FMorphTargetDelta> InMorphDeltas,
	const TBitArray<>* InVertexNeedsTangents,
	const float InPositionPrecision,
	const float InTangentZPrecision,
	TArray<FDeltaBatchHeader>& OutBatchHeaders,
	TArray<uint32>& OutCompressedVertices,
	const TBitArray<>* InVertexCanSkipTangentsOnGPU = nullptr
	);

/** Decode all the vertices given by the two arrays. */ 
UE_API void Decode(
	TConstArrayView<FDeltaBatchHeader> InBatchHeaders,
	TConstArrayView<uint32> InCompressedVertices,
	const float InPositionPrecision,
	const float InTangentZPrecision,
	TArray<FMorphTargetDelta>& OutMorphDeltas
	);

/** Decodes a single element at InOutBitOffsetInBatch within a batch's dword-aligned compressed payload slice. */
UE_API FMorphTargetDelta DecodeBatchElement(
	const FDeltaBatchHeader& InBatchHeader,
	TConstArrayView<uint32> InBatchData,
	uint32 InLocalElementIndex,
	uint32& InOutBitOffsetInBatch,
	float InPositionPrecision,
	float InTangentZPrecision
	);

/** Reads and decodes OutBatchHeader bits from InData. */
UE_API void ReadHeader(FDeltaBatchHeader& OutBatchHeader, const TArrayView<const uint32> InData);

/** Encodes and writes InBatchHeader bits to OutData. */
UE_API void WriteHeader(const FDeltaBatchHeader& InBatchHeader, TArrayView<uint32> OutData);

/** Encodes and writes the batch quantized data from InQuantizeDeletas to OutData. 
 *  OutData must be sufficiently large to hold the number of Dwords specified by InBatchHeader. 
 */
UE_API void WriteQuantizedDeltas(
	TConstArrayView<FQuantizedDelta> InQuantizedDeltas, 
	const FDeltaBatchHeader& InBatchHeader, 
	TArrayView<uint32> OutData
	);

/** Reads and decodes the batch quantized data from InData to OutQuantizeDeletas.
 *  InData must be sufficiently large to hold the number of Dwords specified by InBatchHeader. 
 */
UE_API void ReadQuantizedDeltas(
	TArrayView<FQuantizedDelta> OutQuantizedDeltas, 
	const FDeltaBatchHeader& InBatchHeader, 
	TConstArrayView<uint32> InData
	);

/** Calculates the number of Dwords the batch data has from BatchHeader. */
UE_API uint32 CalculateBatchDwords(const FDeltaBatchHeader& BatchHeader);

/* Dequantize FMorphTargetDelta using the given precision. */
UE_API void DequantizeDelta(
	FMorphTargetDelta& OutDelta, 
	const bool bInNeedsTangent, 
	const FQuantizedDelta& InQuantizedDelta,
	const float InPositionPrecision,
	const float InTangentZPrecision
	);

}

#undef UE_API
