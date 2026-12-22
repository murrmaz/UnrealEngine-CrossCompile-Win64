// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "HAL/LowLevelMemTracker.h"
#include "IO/IoHash.h"
#include "UnifiedBuffer.h"
#include "RenderGraphDefinitions.h"
#include "SceneManagement.h"
#include "Materials/MaterialInterface.h"
#include "Serialization/BulkData.h"
#include "Misc/MemoryReadStream.h"
#include "NaniteDefinitions.h"
#include "Rendering/NaniteResourceData.h"
#include "NaniteInterface.h"
#include "NaniteStreamingManagerInterface.h"
#include "NaniteVertexFactory.h"
#include "Templates/DontCopy.h"
#include "VertexFactory.h"
#include "Matrix3x4.h"
#include "SkeletalMeshTypes.h"
#include "ProfilingDebugging/RealtimeGPUProfiler.h"

#include "MeshComponentDebugRenderingDefines.h"

#define UE_API ENGINE_API

/** Whether Nanite::FSceneProxy should store data and enable codepaths needed for debug rendering. */
#if PLATFORM_WINDOWS
#define NANITE_ENABLE_DEBUG_RENDERING ENABLE_MESH_COMPONENT_DEBUG_RENDERING
#else
#define NANITE_ENABLE_DEBUG_RENDERING 0
#endif

DECLARE_STATS_GROUP( TEXT("Nanite"), STATGROUP_Nanite, STATCAT_Advanced );

DECLARE_GPU_STAT_NAMED_EXTERN(NaniteStreaming, TEXT("Nanite Streaming"));
DECLARE_GPU_STAT_NAMED_EXTERN(NaniteReadback, TEXT("Nanite Readback"));


namespace UE::DerivedData { struct FCacheKeyProxy; }

struct FMeshNaniteSettings;
class FNaniteVertexFactory;

class FStaticMeshSectionArray;
class FSkelMeshSectionArray;

struct FStaticMeshSection;
struct FSkelMeshSection;

namespace Nanite
{

struct FCurveIndex
{
	uint32 Offset;
	uint32 Count;
};

inline uint32 ToFloat10(float In)
{
	const uint16 Raw = FFloat16(In).Encoded;
	return (Raw >> 5) & 0x000003FF;
}


// Packed Cluster as it is used by the GPU
struct FPackedCluster
{
	// TODO: Repack. Assuming we don't want to support larger page sizes than 128KB, we can encode offsets as 15bit dword offsets.

	// Members needed for rasterization
	uint32		NumVerts_PositionOffset;					// NumVerts:14, PositionOffset:18
	uint32		NumTris_IndexOffset;						// NumTris:8, IndexOffset: 24
	uint32		ColorMin;
	uint32		ColorBits_GroupIndex;						// R:4, G:4, B:4, A:4. (GroupIndex&0xFFFF) is for debug visualization only.

	FIntVector	PosStart;
	uint32		BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision;	// BitsPerIndex:4, PosPrecision: 5, PosBits:5.5.5, NormalPrecision: 4, TangentPrecision: 4
	
	// Members needed for culling
	::FSphere3f	LODBounds;

	FVector3f	BoxBoundsCenter;
	uint32		LODErrorAndEdgeLength;
	
	FVector3f	BoxBoundsExtent;
	uint32		Flags_NumClusterBoneInfluences;							// ClusterFlags:4, NumClusterBoneInfluences: 5, (runtime RT leaf: 1), DeformationDataOffset: 15

	// Members needed by materials
	uint32		AttributeOffset_BitsPerAttribute;						// AttributeOffset: 22, BitsPerAttribute: 10
	uint32		DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode;	// DecodeInfoOffset: 22, bTangents: 1, bSkinning: 1, NumUVs: 3, ColorMode: 2
	uint32		UVBitOffsets;											// Bit offsets of UV sets relative to beginning of UV data.
																		// UV0 Offset: 8, UV1 Offset: 8, UV2 Offset: 8, UV3 Offset: 8
	uint32		PackedMaterialInfo;

	uint32		ExtendedDataOffset_Num;									// ExtendedDataOffset: 22, Num: 10
	uint32		BrickDataOffset_Num;									// BrickDataOffset: 22, Num: 10, VOXELTODO: Reuse PositionOffset for BrickDataOffset?
	uint32		NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR;		// NumCurves: 8, NumPointPerCurve:8, CurveRadius Scale:10, CurveRadius Bits: 4, HasCurveRadius:1 
	uint32		ParentLODError_ParentSphereBoundRadius;					// ParentLODError:16, ParentSphereBoundRadius:16

	uint32		VertReuseBatchInfo[4];

	uint32		GetNumVerts() const						{ return GetBits(NumVerts_PositionOffset, 14, 0); }
	uint32		GetPositionOffset() const				{ return GetBits(NumVerts_PositionOffset, 18, 14); }

	uint32		GetNumTris() const						{ return GetBits(NumTris_IndexOffset, 8, 0); }
	uint32		GetIndexOffset() const					{ return GetBits(NumTris_IndexOffset, 24, 8); }

	uint32		GetBitsPerIndex() const					{ return GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 3, 0) + 1; }
	int32		GetPosPrecision() const					{ return (int32)GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 6, 3) + NANITE_MIN_POSITION_PRECISION; }
	uint32		GetPosBitsX() const						{ return GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 5, 9); }
	uint32		GetPosBitsY() const						{ return GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 5, 14); }
	uint32		GetPosBitsZ() const						{ return GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 5, 19); }
	uint32		GetNormalPrecision() const				{ return GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 4, 24); }
	uint32		GetTangentPrecision() const				{ return GetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 4, 28); }

	uint32		GetFlags() const						{ return GetBits(Flags_NumClusterBoneInfluences, 4, 0); }
	uint32		GetNumClusterBoneInfluences() const		{ return GetBits(Flags_NumClusterBoneInfluences, 5, 4); }


	uint32		GetAttributeOffset() const				{ return GetBits(AttributeOffset_BitsPerAttribute, 22, 0); }
	uint32		GetBitsPerAttribute() const				{ return GetBits(AttributeOffset_BitsPerAttribute, 10, 22); }
	
	void		SetNumVerts(uint32 NumVerts)			{ SetBits(NumVerts_PositionOffset, NumVerts, 14, 0); }
	void		SetPositionOffset(uint32 Offset)		{ SetBits(NumVerts_PositionOffset, Offset, 18, 14); }

	void		SetNumTris(uint32 NumTris)				{ SetBits(NumTris_IndexOffset, NumTris, 8, 0); }
	void		SetIndexOffset(uint32 Offset)			{ SetBits(NumTris_IndexOffset, Offset, 24, 8); }

	void		SetBitsPerIndex(uint32 BitsPerIndex)	{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, BitsPerIndex - 1, 3, 0); }
	void		SetPosPrecision(int32 Precision)		{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, uint32(Precision - NANITE_MIN_POSITION_PRECISION), 6, 3); }
	void		SetPosBitsX(uint32 NumBits)				{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 5, 9); }
	void		SetPosBitsY(uint32 NumBits)				{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 5, 14); }
	void		SetPosBitsZ(uint32 NumBits)				{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 5, 19); }
	void		SetNormalPrecision(uint32 NumBits)		{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 4, 24); }
	void		SetTangentPrecision(uint32 NumBits)		{ SetBits(BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, NumBits, 4, 28); }

	void		SetFlags(uint32 Flags)					{ SetBits(Flags_NumClusterBoneInfluences, Flags, 4, 0); }
	void		SetNumClusterBoneInfluences(uint32 N)	{ SetBits(Flags_NumClusterBoneInfluences, N,	 5, 4); }
	// Cloth data offset in dwords from the page start, 0 when the cluster has no cloth data. Bit 9 is the runtime ray tracing leaf bit.
	void		SetDeformationDataOffset(uint32 DwordOffset)	{ check(DwordOffset < (1u << NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BITS)); SetBits(Flags_NumClusterBoneInfluences, DwordOffset, NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BITS, NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BIT); }
	uint32		GetDeformationDataOffset() const			{ return GetBits(Flags_NumClusterBoneInfluences, NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BITS, NANITE_CLUSTER_DEFORMATION_DATA_OFFSET_BIT); }

	void		SetAttributeOffset(uint32 Offset)		{ SetBits(AttributeOffset_BitsPerAttribute, Offset, 22, 0); }
	void		SetBitsPerAttribute(uint32 Bits)		{ SetBits(AttributeOffset_BitsPerAttribute, Bits, 10, 22); }

	void		SetDecodeInfoOffset(uint32 Offset)		{ SetBits(DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, Offset, 22, 0); }
	void		SetHasTangents(bool bHasTangents)		{ SetBits(DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, bHasTangents, 1, 22); }
	void		SetHasSkinning(bool bSkinning)			{ SetBits(DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, bSkinning, 1, 23); }
	void		SetNumUVs(uint32 Num)					{ SetBits(DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, Num, 3, 24); }
	void		SetColorMode(uint32 Mode)				{ SetBits(DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, Mode, 1, 27); }

	void		SetColorBitsR(uint32 NumBits)			{ SetBits(ColorBits_GroupIndex, NumBits, 4, 0); }
	void		SetColorBitsG(uint32 NumBits)			{ SetBits(ColorBits_GroupIndex, NumBits, 4, 4); }
	void		SetColorBitsB(uint32 NumBits)			{ SetBits(ColorBits_GroupIndex, NumBits, 4, 8); }
	void		SetColorBitsA(uint32 NumBits)			{ SetBits(ColorBits_GroupIndex, NumBits, 4, 12); }

	void		SetGroupIndex(uint32 GroupIndex)		{ SetBits(ColorBits_GroupIndex, GroupIndex & 0xFFFFu, 16, 16); }

	void		SetExtendedDataOffset(uint32 Offset)	{ SetBits(ExtendedDataOffset_Num, Offset, 22, 0); }
	void		SetExtendedDataNum(uint32 Num)			{ SetBits(ExtendedDataOffset_Num, Num,	  10, 22); }

	void		SetBrickDataOffset(uint32 Offset)		{ SetBits(BrickDataOffset_Num, Offset, 22, 0); }
	void		SetBrickDataNum(uint32 Num)				{ SetBits(BrickDataOffset_Num, Num,	   10, 22); }

	void		SetNumCurves(uint32 NumCurves)			{ SetBits(NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, NumCurves, 8, 0); }
	void		SetNumPointsPerCurve(uint32 NumPoints)	{ SetBits(NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, NumPoints, 8, 8); }
	void		SetCurveRadiusScale(float InScale)		{ SetBits(NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, ToFloat10(InScale / 255.f), 10, 16); } // Embedded 8bits to normalized scaling [0..255] -> [0..1]
	void		SetCurveRadiusBits(uint32 NumBits)		{ SetBits(NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, NumBits, 4, 26); }
	void		SetHasCurveRadius(bool bHasCurveRadius)	{ SetBits(NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, bHasCurveRadius, 1, 30); }
	void		SetParentLODError(float In)				{ SetBits(ParentLODError_ParentSphereBoundRadius, FFloat16(In).Encoded, 16, 0); }
	void		SetParentSphereBoundRadius(float In)	{ SetBits(ParentLODError_ParentSphereBoundRadius, FFloat16(In).Encoded, 16, 16); }
	void		SetCurveSkinningIndex(uint32 In)		{ SetBits(BrickDataOffset_Num, FMath::Min(In,0xFFFFu), 16,  0); } // Alias BrickDataOffset, as curve and voxel are mutually exclusive
	void		SetCurveFadingIndex(uint32 In)			{ SetBits(BrickDataOffset_Num, In, 10, 22); } // Alias BrickDataNum, as curve and voxel are mutually exclusive

	void SetVertResourceBatchInfo(TArray<uint32>& BatchInfo, uint32 GpuPageOffset, uint32 NumMaterialRanges)
	{
		FMemory::Memzero(VertReuseBatchInfo, sizeof(VertReuseBatchInfo));
		if (NumMaterialRanges <= 3)
		{
			check(BatchInfo.Num() <= 4);
			FMemory::Memcpy(VertReuseBatchInfo, BatchInfo.GetData(), BatchInfo.Num() * sizeof(uint32));
		}
		else
		{
			check((GpuPageOffset & 0x3) == 0);
			VertReuseBatchInfo[0] = GpuPageOffset >> 2;
			VertReuseBatchInfo[1] = NumMaterialRanges;
		}
	}
};

struct FPageInfo
{
	uint32 GPUPageIndex;
	uint32 NumClusters;
	uint32 RuntimeResourceID;

	bool operator==(const FPageInfo& Other) const
	{
		return GPUPageIndex == Other.GPUPageIndex
			&& NumClusters == Other.NumClusters
			&& RuntimeResourceID == Other.RuntimeResourceID;
	}

	/** Hash function. */
	friend uint32 GetTypeHash(const FPageInfo& In)
	{
		return HashCombine(HashCombine(In.GPUPageIndex, In.NumClusters), In.RuntimeResourceID);
	}
};

struct FInstanceDraw
{
	uint32 InstanceId;
	uint32 ViewId;
};

enum class EMeshDataSectionFlags : uint32
{
	None = 0x0,

	// If set, collision is enabled for this section.
	EnableCollision = 1 << 1,

	// If set, this section will cast a shadow.
	CastShadow = 1 << 2, // Shared

	// If set, this section will be visible in ray tracing effects.
	VisibleInRayTracing = 1 << 3, // Shared

	// If set, this section will affect lighting methods that use distance fields.
	AffectDistanceFieldLighting = 1 << 4,

	// If set, this section will be considered opaque in ray tracing effects.
	ForceOpaque = 1 << 5,

	// If set, this section is selected.
	Selected = 1 << 6, // Skel

	// If set, this selection will recompute tangents at runtime.
	RecomputeTangents = 1 << 7, // Skel

	// If set, this section will store bone indices as 16 bit (as opposed to 8 bit).
	Use16BitBoneIndices = 1 << 8, // Skel

	// If set, this section will not be rendered.
	Disabled = 1 << 9, // Skel
};
ENUM_CLASS_FLAGS(EMeshDataSectionFlags)

// Note: Must match MAX_STATIC_TEXCOORDS
#define MAX_MESH_DATA_TEXCOORDS 8

#if WITH_EDITOR

struct FMeshSkinningData
{
	// Max # of bones used to skin the vertices in this section 
	uint32 MaxBoneInfluences;

	/** Vertex color channel to mask recompute tangents. R=0,G=1,B=2,A=None=3 */
	ESkinVertexColorChannel RecomputeTangentsVertexMaskChannel;

	// The soft vertices of this section.
	TArray<FSoftSkinVertex> SoftVertices;

	/** Map between a vertex index and all vertices that share the same position **/
	TMap<int32, TArray<int32>> OverlappingVertices;

	// The bones which are used by the vertices of this section. Indices of bones in the USkeletalMesh::RefSkeleton array
	TArray<uint16> BoneMap;

	/**
	 * The cloth deformer mapping data to each required cloth LOD.
	 * Raytracing may require a different deformer LOD to the one being simulated/rendered.
	 * The outer array indexes the LOD bias to this LOD. The inner array indexes the vertex mapping data.
	 * For example, if this LODModel is LOD3, then ClothMappingDataLODs[1] will point to defomer data that are using cloth LOD2.
	 * Then ClothMappingDataLODs[2] will point to defomer data that are using cloth LOD1, ...etc.
	 * ClothMappingDataLODs[0] will always point to defomer data that are using the same cloth LOD as this section LOD,
	 * this is convenient for cases where the cloth LOD bias is not known/required.
	 */
	TArray<TArray<FMeshToMeshVertData>> ClothMappingDataLODs;

	/** Clothing data for this section, clothing is only present if ClothingData.IsValid() returns true */
	FClothingSectionData ClothingData;

	// INDEX_NONE if not set
	int16 CorrespondClothAssetIndex;

	/*
	 * The LOD index at which any generated lower quality LODs will include this section.
	 * A value of -1 mean the section will always be include when generating a LOD
	 */
	int32 GenerateUpToLodIndex;

	/*
	 * This represent the original section index in the imported data. The original data is chunk per material,
	 * we use this index to store user section modification. The user cannot change a BONE chunked section data,
	 * since the BONE chunk can be per-platform. Do not use this value to index the Sections array, only the user
	 * section data should be index by this value.
	 */
	int32 OriginalDataSectionIndex;

	/*
	 * If this section was produce because of BONE chunking, the parent section index will be valid.
	 * If the section is not the result of skin vertex chunking, this value will be INDEX_NONE.
	 * Use this value to know if the section was BONE chunked:
	 * if(ChunkedParentSectionIndex != INDEX_NONE) will be true if the section is BONE chunked
	 */
	int32 ChunkedParentSectionIndex;
};

#endif // WITH_EDITOR

struct FMeshDataSection
{
	/** The index of the material with which to render this section. */
	int32 MaterialIndex; // Shared

	/** Range of vertices and indices used when rendering this section. */
	uint32 FirstIndex; // BaseIndex
	uint32 NumTriangles; // Shared
	uint32 MinVertexIndex; // BaseVertexIndex
	uint32 MaxVertexIndex;

	EMeshDataSectionFlags Flags = EMeshDataSectionFlags::None;

#if WITH_EDITOR
	FMeshSkinningData Skinning;
#endif

#if WITH_EDITORONLY_DATA
	// The UV channel density in LocalSpaceUnit / UV Unit.
	float UVDensities[MAX_MESH_DATA_TEXCOORDS];

	// The weights to apply to the UV density, based on the area.
	float Weights[MAX_MESH_DATA_TEXCOORDS];
#endif
};

class FMeshDataSectionArray : public TArray<FMeshDataSection, TInlineAllocator<1>>
{
	using Super = TArray<FMeshDataSection, TInlineAllocator<1>>;
public:
	using Super::Super;
};

UE_API FMeshDataSectionArray BuildMeshSections(const FStaticMeshSectionArray& InSections);
UE_API FStaticMeshSectionArray BuildStaticMeshSections(const FMeshDataSectionArray& InSections);

#if WITH_EDITOR

UE_API FMeshDataSectionArray BuildMeshSections(const TConstArrayView<const FSkelMeshSection> InSections);
UE_API FSkelMeshSectionArray BuildSkeletalMeshSections(const FMeshDataSectionArray& InSections);

#endif // WITH_EDITOR

/** Serializes the resources, reading the cook setting that sends streamable pages to the optional payload. */
UE_API void SerializeResources(FArchive& Ar, FResources& Resources, UObject* Owner, bool bCooked);

#if WITH_EDITOR
/** Frees the streaming pages of resources that can fetch them again from the derived data cache. */
UE_API void DropBulkData(FResources& Resources);
#endif

} // namespace Nanite

template <>
struct TIsZeroConstructType<Nanite::FMeshDataSectionArray> : TIsZeroConstructType<TArray<Nanite::FMeshDataSection, TInlineAllocator<1>>>
{
};

template <>
struct TIsContiguousContainer<Nanite::FMeshDataSectionArray> : TIsContiguousContainer<TArray<Nanite::FMeshDataSection, TInlineAllocator<1>>>
{
};

#undef UE_API
