// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "Matrix3x4.h"
#include "NaniteDefinitions.h"
#include "Serialization/BulkData.h"
#include "Templates/PimplPtr.h"

#define UE_API RENDERASSETS_API

struct FResourceSizeEx;

namespace Nanite
{

struct FPackedHierarchyNode
{
	FVector4f		LODBounds[NANITE_MAX_BVH_NODE_FANOUT];
	
	struct
	{
		FVector3f	BoxBoundsCenter;
		uint32		MinLODError_MaxParentLODError;
	} Misc0[NANITE_MAX_BVH_NODE_FANOUT];

	struct
	{
		FVector3f	BoxBoundsExtent;
		uint32		ChildStartReference;
	} Misc1[NANITE_MAX_BVH_NODE_FANOUT];
	
	struct
	{
		uint32		ResourcePageRangeKey;
		uint32 		GroupPartSize_AssemblyPartIndex;
		uint32		NumBones_BoneIndicesOffset;	// BoneIndicesOffset (in dwords): NANITE_HIERARCHY_BONE_INDICES_OFFSET_BITS, NumBones: NANITE_HIERARCHY_NUM_BONES_BITS
	} Misc2[NANITE_MAX_BVH_NODE_FANOUT];
};

// These are expected to match up
static_assert(NANITE_HIERARCHY_NODE_SLICE_SIZE_DWORDS == sizeof(FPackedHierarchyNode) / 4);

inline uint32 GetBits(uint32 Value, uint32 NumBits, uint32 Offset)
{
	uint32 Mask = (1u << NumBits) - 1u;
	return (Value >> Offset) & Mask;
}

inline void SetBits(uint32& Value, uint32 Bits, uint32 NumBits, uint32 Offset)
{
	uint32 Mask = (1u << NumBits) - 1u;
	check(Bits <= Mask);
	Mask <<= Offset;
	Value = (Value & ~Mask) | (Bits << Offset);
}

struct FPageStreamingState
{
	uint32			BulkOffset;
	uint32			BulkSize;
	uint32			PageSize;
	uint32			DependenciesStart;
	uint16			DependenciesNum;
	uint8			MaxHierarchyDepth;
	uint8			Flags;
};

struct FPageRangeKey
{
	uint32 Value = NANITE_PAGE_RANGE_KEY_EMPTY_RANGE;

	FORCEINLINE FPageRangeKey() {};
	FORCEINLINE explicit FPageRangeKey(uint32 InValue) : Value(InValue) {}
	FORCEINLINE FPageRangeKey(uint32 StartIndex, uint32 Count, bool bMultiRange, bool bHasStreamingPages)
	{
		Value = NANITE_PAGE_RANGE_KEY_EMPTY_RANGE;
		if (Count > 0)
		{
			check(StartIndex <= NANITE_PAGE_RANGE_KEY_MAX_INDEX);
			check(Count <= NANITE_PAGE_RANGE_KEY_MAX_COUNT);
			Value = Count |
				(StartIndex << NANITE_PAGE_RANGE_KEY_COUNT_BITS) |
				(bMultiRange ? NANITE_PAGE_RANGE_KEY_FLAG_MULTI_RANGE : 0) |
				(bHasStreamingPages ? NANITE_PAGE_RANGE_KEY_FLAG_HAS_STREAMING_PAGES : 0);
		}
	}


	FORCEINLINE bool IsEmpty() const { return GetNumPagesOrRanges() == 0; }
	FORCEINLINE uint32 GetNumPagesOrRanges() const { return Value & NANITE_PAGE_RANGE_KEY_COUNT_MASK; }
	FORCEINLINE uint32 GetStartIndex() const { return (Value >> NANITE_PAGE_RANGE_KEY_COUNT_BITS) & NANITE_PAGE_RANGE_KEY_INDEX_MASK; }
	FORCEINLINE bool IsMultiRange() const { return (Value & NANITE_PAGE_RANGE_KEY_FLAG_MULTI_RANGE) != 0; }
	FORCEINLINE bool HasStreamingPages() const { return (Value & NANITE_PAGE_RANGE_KEY_FLAG_HAS_STREAMING_PAGES) != 0; }

	FORCEINLINE bool operator==(FPageRangeKey Other) const { return Value == Other.Value; }
	FORCEINLINE bool operator!=(FPageRangeKey Other) const { return Value != Other.Value; }

	bool RemoveRootPages(uint32 NumRootPages)
	{
		if (!IsEmpty() && !IsMultiRange())
		{
			uint32 StartPage = GetStartIndex();
			uint32 NumPages = GetNumPagesOrRanges();
			if (StartPage < NumRootPages)
			{
				NumPages = (uint32)FMath::Max((int32)NumPages - (int32)(NumRootPages - StartPage), 0);
				*this = FPageRangeKey(NumRootPages, NumPages, false, true);
				return true;
			}
		}
		return false;
	}
};

// Packed Cluster as it is used by the GPU. The Nanite builder reads and writes its bit fields (NaniteBuilder's
// Encode/NaniteEncodePackedCluster.h), the shaders decode them, and the streaming manager patches the flags word.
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
};

struct FResources
{
	// Persistent State
	TArray< uint8 >					RootData;			// Root pages are loaded on resource load, so we always have something to draw.
	FByteBulkData					StreamablePages;	// Remaining pages are streamed on demand.
	TArray< FPackedHierarchyNode >	HierarchyNodes;
	TArray< uint32 >				HierarchyRootOffsets;
	TArray< FPageStreamingState >	PageStreamingStates;
	TArray< uint16 >				PageDependencies;
	TArray< FMatrix3x4 >			AssemblyTransforms;
	TArray< uint32 >				AssemblyBoneAttachmentData;
	TArray< uint32 >				BoneIndices;
	TArray< FPageRangeKey >			PageRangeLookup;	// Dictionary of page ranges relevant to streaming requests and fixups
	TArray< uint32 >				AssemblyPartFirstClusters;	// Per assembly part: first cluster (PackAssemblyPartClusterLocation). Clusters are contiguous per part, base mesh first.
	TArray< uint32 >				AssemblyPartFirstTransforms;	// Per assembly part: first assembly transform. Transforms are contiguous per part.
	FBoxSphereBounds3f 				MeshBounds			= FBoxSphereBounds3f(ForceInit);
	uint32							NumRootPages		= 0;
	int32							PositionPrecision	= 0;
	int32							NormalPrecision		= 0;
	int32							TangentPrecision	= 0;
	uint32							NumInputTriangles	= 0;
	uint32							NumInputCurves		= 0;
	uint32							NumInputVertices	= 0;
	uint32							NumClusters			= 0;
	uint32							ResourceFlags		= 0;
	uint64							VoxelMaterialsMask	= 0;

	// Runtime State
	uint32	RuntimeResourceID		= MAX_uint32;
	uint32	HierarchyOffset			= MAX_uint32;
	uint32	AssemblyTransformOffset	= MAX_uint32;
	int32	RootPageIndex			= INDEX_NONE;
	uint32	NumHierarchyNodes		= 0;
	uint32	NumHierarchyDwords		= 0;
	uint32	NumResidentClusters		= 0;
	uint32	MaxRayTracingCutClusters	= 0;	// Upper bound of the clusters the base mesh ray tracing cut can emit from the CLAS-installed pages. Without an assembly part layout, the base mesh is the whole resource.
	TArray< uint32 >	MaxRayTracingCutClustersPerAssemblyPart;	// Upper bound of the clusters the cut of each instance of an assembly part can emit (see GetAssemblyPartIndex). Empty without an assembly part layout.
	uint32	NumAssemblyTransforms	= 0;
	uint32	PersistentHash			= NANITE_INVALID_PERSISTENT_HASH;

	/**
	 * Serializes the derived data. bCookStreamablePagesAsOptional is only read when saving cooked data: the streamable
	 * pages then go to the optional payload. When cooking for a platform that doesn't support Nanite, empty resources are
	 * written instead.
	 */
	UE_API void Serialize(FArchive& Ar, UObject* Owner, bool bCooked, bool bCookStreamablePagesAsOptional);
	UE_API bool HasStreamingData() const;

	void GetResourceSizeEx(FResourceSizeEx& CumulativeResourceSize) const;
	bool IsRootPage(uint32 PageIndex) const { return PageIndex < NumRootPages; }

	bool HasAssemblyPartLayout() const { return (ResourceFlags & NANITE_RESOURCE_FLAG_HAS_ASSEMBLY_PART_LAYOUT) != 0u; }

	/** Number of assembly parts described by the assembly part layout. 0 without one. */
	uint32 GetNumAssemblyParts() const
	{
		return uint32(AssemblyPartFirstClusters.Num());
	}

	static uint32 PackAssemblyPartClusterLocation(uint32 PageIndex, uint32 ClusterIndex)
	{
		check(PageIndex < (1u << (32 - NANITE_MAX_CLUSTERS_PER_PAGE_BITS)) && ClusterIndex < (1u << NANITE_MAX_CLUSTERS_PER_PAGE_BITS));
		return (PageIndex << NANITE_MAX_CLUSTERS_PER_PAGE_BITS) | ClusterIndex;
	}

	/** Assembly part a cluster belongs to, or INDEX_NONE for base mesh clusters. Always INDEX_NONE without an assembly part layout. */
	UE_API int32 GetAssemblyPartIndex(uint32 PageIndex, uint32 ClusterIndex) const;

	/** Assembly part instanced by an assembly transform. Requires an assembly part layout. */
	uint32 GetAssemblyPartIndexForTransform(uint32 AssemblyTransformIndex) const;

	/** Performs a truth check for all pages in a page range, potentially using the lookup when the key denotes multiple page
		ranges (range of ranges). NOTE: Iteration is terminated if `Func` returns false. */
	template<typename TFunc>
	bool TrueForAllPages(FPageRangeKey PageRangeKey, const TFunc& Func, bool bStreamingPagesOnly = false) const;
	template<typename TFunc>
	void ForEachPage(FPageRangeKey PageRangeKey, const TFunc& Func, bool bStreamingPagesOnly = false) const;
	UE_API bool IsValidPageRangeKey(FPageRangeKey PageRangeKey) const;

private:
	void SerializeInternal(FArchive& Ar, UObject* Owner, bool bCooked, bool bCookStreamablePagesAsOptional);
};

template<typename TFunc>
bool FResources::TrueForAllPages(FPageRangeKey PageRangeKey, const TFunc& Func, bool bStreamingPagesOnly) const
{
	if (bStreamingPagesOnly)
	{
		if (!PageRangeKey.HasStreamingPages())
		{
			return true;
		}
		PageRangeKey.RemoveRootPages(NumRootPages);
	}
	
	if (PageRangeKey.IsMultiRange())
	{
		const uint32 NumRanges = PageRangeKey.GetNumPagesOrRanges();
		for (uint32 i = 0; i < NumRanges; i++)
		{
			const FPageRangeKey PageRange = PageRangeLookup[PageRangeKey.GetStartIndex() + i];
			check(!PageRange.IsEmpty() && !PageRange.IsMultiRange()); // sanity check valid range of pages
			if (!TrueForAllPages(PageRange, Func, bStreamingPagesOnly))
			{
				return false;
			}
		}
	}
	else
	{
		uint32 StartPage = PageRangeKey.GetStartIndex();
		uint32 NumPages = PageRangeKey.GetNumPagesOrRanges();
		for (uint32 i = 0; i < NumPages; ++i)
		{
			const uint32 PageIndex = StartPage + i;
			if (!Func(PageIndex))
			{
				return false;
			}
		}
	}

	return true;
}

template<typename TFunc>
void FResources::ForEachPage(FPageRangeKey PageRangeKey, const TFunc& Func, bool bStreamingPagesOnly) const
{
	TrueForAllPages(PageRangeKey, [&Func](uint32 PageIndex) { Func(PageIndex); return true; }, bStreamingPagesOnly);
}

} // namespace Nanite

UE_API void ClearNaniteResources(TPimplPtr<Nanite::FResources>& InResources);
UE_API void InitNaniteResources(TPimplPtr<Nanite::FResources>& InResources, bool bRecreate = false);

UE_API void GetNaniteResourcesSizeEx(const TPimplPtr<Nanite::FResources>& InResources, FResourceSizeEx& CumulativeResourceSize);

UE_API uint64 GetNaniteResourcesSize(const Nanite::FResources& InResources);
UE_API void GetNaniteResourcesSizeEx(const Nanite::FResources& InResources, FResourceSizeEx& CumulativeResourceSize);

#undef UE_API
