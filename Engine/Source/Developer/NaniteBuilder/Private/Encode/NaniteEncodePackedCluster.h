// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Rendering/NaniteResourceData.h"

// The encoder's reads and writes of a packed cluster's bit fields. The field layout is FPackedCluster
// (Rendering/NaniteResourceData.h); the shaders decode the same bits.

namespace Nanite::PackedClusterBits
{

// The top 10 bits of a half float: sign bit dropped, 5 exponent bits and 5 mantissa bits
inline uint32 ToFloat10(float In)
{
	const uint16 Raw = FFloat16(In).Encoded;
	return (Raw >> 5) & 0x000003FF;
}

inline uint32 GetNumVerts(const FPackedCluster& Cluster)						{ return GetBits(Cluster.NumVerts_PositionOffset, 14, 0); }
inline uint32 GetNumTris(const FPackedCluster& Cluster)							{ return GetBits(Cluster.NumTris_IndexOffset, 8, 0); }
inline uint32 GetFlags(const FPackedCluster& Cluster)							{ return GetBits(Cluster.Flags_NumClusterBoneInfluences, 4, 0); }

inline void SetNumVerts(FPackedCluster& Cluster, uint32 NumVerts)				{ SetBits(Cluster.NumVerts_PositionOffset, NumVerts, 14, 0); }
inline void SetPositionOffset(FPackedCluster& Cluster, uint32 Offset)			{ SetBits(Cluster.NumVerts_PositionOffset, Offset, 18, 14); }

inline void SetNumTris(FPackedCluster& Cluster, uint32 NumTris)					{ SetBits(Cluster.NumTris_IndexOffset, NumTris, 8, 0); }
inline void SetIndexOffset(FPackedCluster& Cluster, uint32 Offset)				{ SetBits(Cluster.NumTris_IndexOffset, Offset, 24, 8); }

inline void SetBitsPerIndex(FPackedCluster& Cluster, uint32 BitsPerIndex)		{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, BitsPerIndex - 1, 3, 0); }
inline void SetPosPrecision(FPackedCluster& Cluster, int32 Precision)			{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, uint32(Precision - NANITE_MIN_POSITION_PRECISION), 6, 3); }
inline void SetPosBitsX(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 5, 9); }
inline void SetPosBitsY(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 5, 14); }
inline void SetPosBitsZ(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 5, 19); }
inline void SetNormalPrecision(FPackedCluster& Cluster, uint32 NumBits)			{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 4, 24); }
inline void SetTangentPrecision(FPackedCluster& Cluster, uint32 NumBits)		{ SetBits(Cluster.BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 4, 28); }

inline void SetFlags(FPackedCluster& Cluster, uint32 Flags)						{ SetBits(Cluster.Flags_NumClusterBoneInfluences, Flags, 4, 0); }
inline void SetNumClusterBoneInfluences(FPackedCluster& Cluster, uint32 N)		{ SetBits(Cluster.Flags_NumClusterBoneInfluences, N, 5, 4); }
// Deformation data offset in dwords from the page start, 0 when the cluster has no deformation data. Bit 9 is the runtime ray tracing leaf bit.
inline void SetDeformationDataOffset(FPackedCluster& Cluster, uint32 DwordOffset)	{ check(DwordOffset < (1u << NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BITS)); SetBits(Cluster.Flags_NumClusterBoneInfluences, DwordOffset, NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BITS, NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BIT); }

inline void SetAttributeOffset(FPackedCluster& Cluster, uint32 Offset)			{ SetBits(Cluster.AttributeOffset_BitsPerAttribute, Offset, 22, 0); }
inline void SetBitsPerAttribute(FPackedCluster& Cluster, uint32 Bits)			{ SetBits(Cluster.AttributeOffset_BitsPerAttribute, Bits, 10, 22); }

inline void SetDecodeInfoOffset(FPackedCluster& Cluster, uint32 Offset)			{ SetBits(Cluster.DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, Offset, 22, 0); }
inline void SetHasTangents(FPackedCluster& Cluster, bool bHasTangents)			{ SetBits(Cluster.DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, bHasTangents, 1, 22); }
inline void SetHasSkinning(FPackedCluster& Cluster, bool bSkinning)				{ SetBits(Cluster.DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, bSkinning, 1, 23); }
inline void SetNumUVs(FPackedCluster& Cluster, uint32 Num)						{ SetBits(Cluster.DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, Num, 3, 24); }
inline void SetColorMode(FPackedCluster& Cluster, uint32 Mode)					{ SetBits(Cluster.DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, Mode, 1, 27); }

inline void SetColorBitsR(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.ColorBits_GroupIndex, NumBits, 4, 0); }
inline void SetColorBitsG(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.ColorBits_GroupIndex, NumBits, 4, 4); }
inline void SetColorBitsB(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.ColorBits_GroupIndex, NumBits, 4, 8); }
inline void SetColorBitsA(FPackedCluster& Cluster, uint32 NumBits)				{ SetBits(Cluster.ColorBits_GroupIndex, NumBits, 4, 12); }

inline void SetGroupIndex(FPackedCluster& Cluster, uint32 GroupIndex)			{ SetBits(Cluster.ColorBits_GroupIndex, GroupIndex & 0xFFFFu, 16, 16); }

inline void SetExtendedDataOffset(FPackedCluster& Cluster, uint32 Offset)		{ SetBits(Cluster.ExtendedDataOffset_Num, Offset, 22, 0); }
inline void SetExtendedDataNum(FPackedCluster& Cluster, uint32 Num)				{ SetBits(Cluster.ExtendedDataOffset_Num, Num, 10, 22); }

inline void SetBrickDataOffset(FPackedCluster& Cluster, uint32 Offset)			{ SetBits(Cluster.BrickDataOffset_Num, Offset, 22, 0); }
inline void SetBrickDataNum(FPackedCluster& Cluster, uint32 Num)				{ SetBits(Cluster.BrickDataOffset_Num, Num, 10, 22); }

inline void SetNumCurves(FPackedCluster& Cluster, uint32 NumCurves)				{ SetBits(Cluster.NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, NumCurves, 8, 0); }
inline void SetNumPointsPerCurve(FPackedCluster& Cluster, uint32 NumPoints)		{ SetBits(Cluster.NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, NumPoints, 8, 8); }
inline void SetCurveRadiusScale(FPackedCluster& Cluster, float InScale)			{ SetBits(Cluster.NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, ToFloat10(InScale / 255.f), 10, 16); } // Embedded 8bits to normalized scaling [0..255] -> [0..1]
inline void SetCurveRadiusBits(FPackedCluster& Cluster, uint32 NumBits)			{ SetBits(Cluster.NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, NumBits, 4, 26); }
inline void SetHasCurveRadius(FPackedCluster& Cluster, bool bHasCurveRadius)	{ SetBits(Cluster.NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, bHasCurveRadius, 1, 30); }
inline void SetParentLODError(FPackedCluster& Cluster, float In)				{ SetBits(Cluster.ParentLODError_ParentSphereBoundRadius, FFloat16(In).Encoded, 16, 0); }
inline void SetParentSphereBoundRadius(FPackedCluster& Cluster, float In)		{ SetBits(Cluster.ParentLODError_ParentSphereBoundRadius, FFloat16(In).Encoded, 16, 16); }
inline void SetCurveSkinningIndex(FPackedCluster& Cluster, uint32 In)			{ SetBits(Cluster.BrickDataOffset_Num, FMath::Min(In, 0xFFFFu), 16, 0); } // Alias BrickDataOffset, as curve and voxel are mutually exclusive
inline void SetCurveFadingIndex(FPackedCluster& Cluster, uint32 In)				{ SetBits(Cluster.BrickDataOffset_Num, In, 10, 22); } // Alias BrickDataNum, as curve and voxel are mutually exclusive

inline void SetVertResourceBatchInfo(FPackedCluster& Cluster, TArray<uint32>& BatchInfo, uint32 GpuPageOffset, uint32 NumMaterialRanges)
{
	FMemory::Memzero(Cluster.VertReuseBatchInfo, sizeof(Cluster.VertReuseBatchInfo));
	if (NumMaterialRanges <= 3)
	{
		check(BatchInfo.Num() <= 4);
		FMemory::Memcpy(Cluster.VertReuseBatchInfo, BatchInfo.GetData(), BatchInfo.Num() * sizeof(uint32));
	}
	else
	{
		check((GpuPageOffset & 0x3) == 0);
		Cluster.VertReuseBatchInfo[0] = GpuPageOffset >> 2;
		Cluster.VertReuseBatchInfo[1] = NumMaterialRanges;
	}
}

} // namespace Nanite::PackedClusterBits
