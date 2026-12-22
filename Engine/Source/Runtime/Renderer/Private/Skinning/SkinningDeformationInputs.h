// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "CoreMinimal.h"
#include "GPUSkinVertexFactory.h"
#include "RenderGraphDefinitions.h"
#include "SceneRenderingAllocator.h"
#include "SkeletalRenderPublic.h"
#include "Skinning/SkinningCacheSkinPass.h"
#include "Skinning/SkinningCacheStorage.h"
#include "Skinning/SkinningCacheTypes.h"
#include "SkinningSceneExtensionInterface.h"
#include "Tasks/Task.h"

class FMorphTargetVertexInfoBuffers;
class FRHIGPUBufferReadback;
class FSkeletalMeshLODRenderData;
class FSkeletalMeshRenderData;
struct FExternalMorphSet;

namespace UE::DeformationInputs
{
	/** The morph scale for one accumulation: ints = round(delta * weight * Scale), floats = ints * InvScale. */
	struct FMorphScale
	{
		FVector4f Scale = FVector4f::One();
		FVector4f InvScale = FVector4f::One();
	};

	struct FMorphContribution
	{
		const FMorphTargetVertexInfoBuffers* MorphBuffers = nullptr;
		TConstArrayView<float> Weights;
		bool bIsActive = true;
	};

	FMorphScale ComputeMorphScale(TConstArrayView<FMorphContribution> Contributions);

	/** The inputs can change the skinned vertices without new bones: weighted morph targets, active external morphs or cloth. */
	bool CanDeformWithoutBones(const FSkeletalMeshObject::FDeformationInputs& Inputs);

	/**
	 * Writes the weighted sum of the active morph targets' deltas of LODData to OutDeltas, SKINNING_CACHE_NUM_MORPH_DELTA_FLOATS per vertex.
	 * Tangent Z deltas are divided by the vertex's summed absolute weight when it exceeds 1.
	 * CPU morph mode retains LODData's CPU morph buffer via IsGPUMorphTargetsEnabled, and mobile cooks encode tangents for all vertices.
	 */
	void BlendMorphTargetDeltas(
		const FSkeletalMeshLODRenderData& LODData,
		const FMorphTargetWeightMap& ActiveMorphTargets,
		TConstArrayView<float> Weights,
		TArrayView<float> OutDeltas);

	/** Morph deltas in floats from the start of the view; previous equals current without history. */
	struct FMorphDeltaOffsets
	{
		uint32 Current = SKINNING_CACHE_NO_MORPH_DELTAS;
		uint32 Previous = SKINNING_CACHE_NO_MORPH_DELTAS;
	};

	struct FClothSections
	{
		/** The slot write word (first << 8 | count), 0 without cloth sections. */
		uint32 Packed = 0;

		/** Some section blends a simulated cloth pose. */
		bool bHasPoses = false;

		bool HasSections() const
		{
			return Packed != 0;
		}
	};

	/** The deformation inputs moving a LOD's vertices away from the skinned pose. */
	enum class EVertexDeformation : uint8
	{
		None = 0,

		/** A morph delta range, kept at zero weights too. */
		Morphs = 1 << 0,

		ClothPoses = 1 << 1,
	};
	ENUM_CLASS_FLAGS(EVertexDeformation);

	inline EVertexDeformation GetVertexDeformations(const FMorphDeltaOffsets& MorphDeltas, const FClothSections& ClothSections)
	{
		EVertexDeformation Deformations = EVertexDeformation::None;
		if (MorphDeltas.Current != SKINNING_CACHE_NO_MORPH_DELTAS)
		{
			Deformations |= EVertexDeformation::Morphs;
		}

		if (ClothSections.bHasPoses)
		{
			Deformations |= EVertexDeformation::ClothPoses;
		}

		return Deformations;
	}

	/** Whether Current has a deformation Previous lacks. */
	inline bool StartsDeformation(EVertexDeformation Previous, EVertexDeformation Current)
	{
		return EnumHasAnyFlags(Current, ~Previous);
	}

	/** History of a range: with two halves, an update writes the other half unless the history restarts; one half has no previous content. */
	struct FRangeHistory
	{
		uint32 UpdatedFrameNumber = 0;
		uint32 LastUpdateFrameNumber = 0;
		uint8 CurrentHalf = 0;
		bool bHasPrevious = false;
		bool bHasContent = false;
	};

	/** Advances the History of a range with NumHalves halves for an update at FrameNumber; bWritesContent when the range gets new content this update. */
	void AdvanceRangeHistory(FRangeHistory& History, uint32 NumHalves, uint32 FrameNumber, bool bWritesContent);

	/** The Nanite deformation atlas in a graph; without textures until a Nanite mesh's morph deltas were written to it. */
	struct FNaniteDeformationAtlas
	{
		FRDGTextureRef Positions = nullptr;
		FRDGTextureRef Normals = nullptr;
		FRDGTextureRef PreviousPositions = nullptr;

		/** The curvature pyramid: how far the position deltas are from linear, with the largest value in every coarser mip (NaniteDeformationCurvature.usf). */
		FRDGTextureRef Curvature = nullptr;

		uint32 TileSize = 0;

		/** Scales the curvature into the error Nanite adds to the LOD error of a cluster group, by its squared LOD radius. */
		float LODErrorScale = 0.0f;
	};

	/** Whether vertex factories read the cloth pose of a section: only at the raster LOD with cloth LOD bias 0, as they read only the bias 0 mapping. */
	bool LinksClothSectionPose(bool bIsRasterLOD, int32 ClothLODBias);

	struct FUpdatePacket;
}

/**
 * Morph deltas (and cloth poses) of the skinned meshes the skinning scene extension owns the deformation inputs of. Both the inline vertex
 * factory and the skinning cache read them from one storage. Ranges have two halves (current and previous),
 * except ray tracing morph deltas and morph deltas on mobile platforms.
 */
class FSkinningDeformationInputs
{
public:
	explicit FSkinningDeformationInputs(EShaderPlatform InShaderPlatform);
	~FSkinningDeformationInputs();

	void RemovePrimitive(int32 PrimitiveIndex);

	/** Starts this graph's update: AddUpdate records mesh object updates into the returned packet, then Gather decides their ranges. */
	UE::DeformationInputs::FUpdatePacket& CreateUpdate(FRDGBuilder& GraphBuilder);

	/** Records the deformation inputs of a mesh object with scene deformation inputs and decides the work they produce. */
	void AddUpdate(UE::DeformationInputs::FUpdatePacket& Packet, const FSkeletalMeshObject& MeshObject, int32 PrimitiveIndex, FSkeletalMeshObject::FDeformationInputs&& Inputs) const;

	/** Allocates the ranges of the recorded updates and fills the packet's uploads; runs after the last AddUpdate, in the same task. */
	void Gather(UE::DeformationInputs::FUpdatePacket& Packet);

	/** Sets the task running Gather on Packet. */
	void SetGatherTask(UE::DeformationInputs::FUpdatePacket& Packet, const UE::Tasks::FTask& GatherTask);

	/** The task running this graph's Gather; an empty task in other graphs. */
	static UE::Tasks::FTask GetGatherTask(FRDGBuilder& GraphBuilder);

	/**
	 * Grows the storage and adds the passes producing this graph's gathered ranges.
	 * Returns whether the views changed (every vertex factory reading them needs an update).
	 */
	bool AddPasses(FRDGBuilder& GraphBuilder);

	/** Makes the views readable outside the graph; call after the graph's last pass reading the storage. */
	void UseExternalAccessMode(FRDGBuilder& GraphBuilder) const;

	/** The morph deltas of the primitive's latest gathered LOD, without a view when it has none (once the gather task completed). */
	FGPUSkinSceneMorphDeltas GetMorphDeltas(int32 PrimitiveIndex) const;

	/** The deformation inputs of the primitive's latest gathered LOD for its vertex factories; OutClothPoses holds the cloth poses by section. */
	FGPUSkinSceneDeformationInputs GetVertexFactoryInputs(int32 PrimitiveIndex, TArray<FGPUSkinSceneClothPose>& OutClothPoses) const;

	/** The morph deltas of the primitive's LOD, SKINNING_CACHE_NO_MORPH_DELTAS without any. */
	UE::DeformationInputs::FMorphDeltaOffsets FindMorphDeltaOffsets(int32 PrimitiveIndex, int32 LODIndex) const;

	/** Appends the cloth sections of the primitive's LOD; returns none when the LOD has no cloth sections or cloth rendering is disabled. */
	UE::DeformationInputs::FClothSections AppendClothSections(int32 PrimitiveIndex, int32 LODIndex, TArray<UE::HLSL::FClothSectionHeader, SceneRenderingAllocator>& OutSections) const;

	/**
	 * Byte offset of the primitive's Nanite cloth record in the storage (NANITE_CLOTH_RECORD_* layout), INDEX_NONE when none of its
	 * clothing assets has a pose the Nanite cloth data maps onto (once the gather task completed).
	 */
	uint32 GetNaniteClothRecordOffset(int32 PrimitiveIndex) const;

	/**
	 * The primitive's tile of the Nanite deformation atlas as the skinning header packs it, INDEX_NONE when its morph deltas aren't in the
	 * atlas (once the gather task completed). OutMaxDelta: the largest distance the atlas moves a vertex before skinning.
	 * bOutHasPrevious: the latest gather wrote the deltas of the update before to the previous atlas. OutUVChannel: the UV channel of the
	 * mesh the tile is laid out over.
	 */
	uint32 GetNaniteDeformationTile(
		int32 PrimitiveIndex,
		float& OutMaxDelta,
		bool& bOutHasPrevious,
		uint32& OutUVChannel) const;

	UE::DeformationInputs::FNaniteDeformationAtlas RegisterNaniteDeformationAtlas(FRDGBuilder& GraphBuilder) const;

	/** Null until an AddPasses has morph delta or cloth pose ranges to store. */
	FRDGBufferRef RegisterStorage(FRDGBuilder& GraphBuilder) const
	{
		return Storage.Register(GraphBuilder);
	}

	uint64 GetUsedBytes() const
	{
		return Storage.GetUsedBytes();
	}

#if !UE_BUILD_SHIPPING
	/** Reads back the primitive's morph deltas after the next AddPasses; without a primitive (INDEX_NONE) OnReadback runs right away. */
	void RequestDeformationInputReadback(int32 PrimitiveIndex, bool bRayTracing, TFunction<void(UE::DeformationInputs::FReadback&&)>&& OnReadback);
#endif

private:
	struct FMorphDeltaRange
	{
		UE::SkinningCache::FBlock Block;
		UE::DeformationInputs::FRangeHistory History;
		uint32 NumHalfBytes = 0;
		uint32 NumVertices = 0;
		int32 LODIndex = INDEX_NONE;
	};

	struct FExternalMorphs
	{
		TSharedPtr<FExternalMorphSet> MorphSet;
		TArray<float> Weights;
		bool bIsActive = false;
	};

	struct FClothPoseRange
	{
		UE::SkinningCache::FBlock Block;
		UE::DeformationInputs::FRangeHistory History;
		FMatrix44f ClothToLocal = FMatrix44f::Identity;
		FMatrix44f PreviousClothToLocal = FMatrix44f::Identity;
		uint32 NumHalfBytes = 0;
		uint32 NumSimulatedVertices = 0;
		int32 ClothAssetIndex = INDEX_NONE;
		int32 SimulationLODIndex = INDEX_NONE;
	};

	struct FMorphs
	{
		TArray<float> TargetWeights;
		TArray<FExternalMorphs, TInlineAllocator<2>> ExternalMorphs;
		FMorphDeltaRange RasterDeltas;
		FMorphDeltaRange RayTracingDeltas;
	};

	/**
	 * Nanite cloth: the simulation meshes of all clothing assets in the Nanite cloth build's triangle index space (FNaniteClothSimMesh::FirstVertex),
	 * one pose in local space for all of them, and the record Nanite shaders read them through (NANITE_CLOTH_RECORD_*).
	 */
	struct FNaniteCloth
	{
		/** Triangle indices then rest positions and normals, written once. */
		UE::SkinningCache::FBlock SimMeshBlock;
		uint32 IndexOffset = 0;
		uint32 RestPoseOffset = 0;
		uint32 NumVertices = 0;
		uint32 NumIndices = 0;

		/** Written on every update with a pose, for the clothing assets with a pose. */
		FClothPoseRange Pose;
		/** The clothing assets with a pose in the current half, by clothing asset index. */
		TBitArray<> PoseAssets;

		/** Written on every update with a pose; Nanite shaders find it through the primitive's skinning header. */
		UE::SkinningCache::FBlock RecordBlock;
	};

	struct FCloth
	{
		TArray<FClothPoseRange, TInlineAllocator<1>> Poses;
		/** By section of the raster LOD: the cloth pose range it reads, or INDEX_NONE (skinned only). */
		TArray<int32, TInlineAllocator<4>> SectionPoses;
		FVector3f WorldScale = FVector3f::OneVector;
		float BlendWeight = 0.0f;
	};

	/**
	 * Nanite meshes don't share vertices with the LOD the morph deltas are blended for, so the deltas are drawn into a tile of the Nanite
	 * deformation atlas over the LOD's UVs, which Nanite vertices sample with their own UVs.
	 */
	struct FNaniteDeformation
	{
		/** Index of the tile in Morton order, which keeps tiles in place when the atlas grows. */
		int32 Tile = INDEX_NONE;
		float MaxDelta = 0.0f;

		/** The latest update changed the deltas and kept those of the update before. */
		bool bHasPrevious = false;

		/** The render thread frame of the latest update. */
		uint32 UpdateFrameNumber = 0;
	};

	struct FPrimitive
	{
		const FSkeletalMeshRenderData* RenderData = nullptr;
		FMorphs Morphs;
		FCloth Cloth;
		FNaniteCloth NaniteCloth;
		FNaniteDeformation NaniteDeformation;
	};

	void ReleaseRange(FMorphDeltaRange& Range);
	void ReleasePrimitive(TUniquePtr<FPrimitive>& Primitive);
	void ReleaseNaniteDeformationTile(FPrimitive& Primitive);

	/** Adds the pass drawing the raster morph deltas of the primitives into their atlas tiles, after creating or growing the atlas. */
	void AddNaniteDeformationAtlasPass(FRDGBuilder& GraphBuilder, FRDGBufferRef StorageBuffer, TConstArrayView<int32> UpdatedPrimitives);

	UE::SkinningCache::FStorage Storage;
	UE::SkinningCache::FReleaseList DeferredReleases;
	TArray<TUniquePtr<FPrimitive>> Primitives;
	FRHIBuffer* ViewBuffer = nullptr;
	FShaderResourceViewRHIRef MorphDeltaView;
	FShaderResourceViewRHIRef ClothPoseView;

	TRefCountPtr<IPooledRenderTarget> NaniteDeformationAtlas;
	TRefCountPtr<IPooledRenderTarget> NaniteDeformationNormalAtlas;
	TRefCountPtr<IPooledRenderTarget> NaniteDeformationPreviousAtlas;
	TRefCountPtr<IPooledRenderTarget> NaniteDeformationCurvature;
	/** The tiles in use, by tile index. */
	TBitArray<> NaniteDeformationTiles;
	uint32 NaniteDeformationAtlasTileSize = 0;
	uint64 ReportedUsedBytes = 0;
	uint64 ReportedCommittedBytes = 0;

	const EShaderPlatform ShaderPlatform;

#if !UE_BUILD_SHIPPING
	struct FReadbackRequest
	{
		TFunction<void(UE::DeformationInputs::FReadback&&)> OnReadback;
		int32 PrimitiveIndex = INDEX_NONE;
		bool bRayTracing = false;
	};

	struct FPendingReadback
	{
		TFunction<void(UE::DeformationInputs::FReadback&&)> OnReadback;
		TUniquePtr<FRHIGPUBufferReadback> Readback;
		UE::DeformationInputs::FReadback Result;
		uint32 NumFloats = 0;
		uint32 NumMorphVertices = 0;
	};

	void ReadBackInputs(FRDGBuilder& GraphBuilder, FRDGBufferRef StorageBuffer);
	void CompleteReadbacks();

	TArray<FReadbackRequest> ReadbackRequests;
	TArray<FPendingReadback> PendingReadbacks;
#endif
};
