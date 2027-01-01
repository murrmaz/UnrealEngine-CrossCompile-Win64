// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#pragma once

#include "Containers/ArrayView.h"
#include "Containers/DynamicRHIResourceArray.h"
#include "Math/Vector4.h"
#include "RenderResource.h"

struct FMorphTargetLODModel;

#define UE_API RENDERASSETS_API

/** A range of mesh vertices and how the morph deltas of these vertices store their tangents. */
struct FMorphTargetVertexRange
{
	uint32 FirstVertex = 0;
	uint32 NumVertices = 0;

	/** Tangents of vertices outside every range that has this set are dropped, unless all tangents are encoded. */
	bool bNeedsTangents = true;

	/** The GPU recomputes the tangents. When all tangents are encoded, its shader may skip the ones of these vertices. */
	bool bCanSkipTangentsOnGPU = false;
};

class FMorphTargetVertexInfoBuffers : public FRenderResource
{
public:
	UE_API FMorphTargetVertexInfoBuffers();
	UE_API ~FMorphTargetVertexInfoBuffers();

	/** Packs the deltas of MorphTargets. VertexRanges says which vertices keep their tangents. */
	UE_API void InitMorphResourcesStreaming(EShaderPlatform ShaderPlatform, TConstArrayView<FMorphTargetVertexRange> VertexRanges, TConstArrayView<const FMorphTargetLODModel*> MorphTargets, int32 NumVertices, float TargetPositionErrorTolerance, bool bEncodeTangentsForAllVertices = false);

	UE_API TArrayView<uint32> AllocatePackedMorphData(
		EShaderPlatform ShaderPlatform,
		TConstArrayView<uint32> InBatchesPerMorph,
		TConstArrayView<FVector4f> InMinimumValuePerMorph,
		TConstArrayView<FVector4f> InMaximumValuePerMorph,
		uint32 InTotalPayloadDwords,
		float InPositionPrecision,
		float InTangentZPrecision);

	inline bool IsMorphResourcesInitialized() const { return bResourcesInitialized; }
	inline bool IsRHIInitialized() const { return bRHIInitialized; }
	inline bool IsMorphCPUDataValid() const{ return bIsMorphCPUDataValid; }

	bool HasEncodedTangentsForAllVertices() const
	{
		return bEncodedTangentsForAllVertices;
	}

	bool HasCookedCPUMorphTangentsForShaderPlatform(EShaderPlatform ShaderPlatform) const
	{
		const bool bExpectGpuSkippableFlags = IsPlatformShaderSupported(ShaderPlatform);
		return bEncodedTangentsForAllVertices && (bEncodedGpuSkippableTangentFlags == bExpectGpuSkippableFlags);
	}
	
	bool GetEmptyMorphCPUDataOnInitRHI() const
	{
		return bEmptyMorphCPUDataOnInitRHI;
	}

	void SetEmptyMorphCPUDataOnInitRHI(bool bEmpty)
	{
		bEmptyMorphCPUDataOnInitRHI = bEmpty;
		MorphData.SetAllowCPUAccess(!bEmpty);
	}

	bool GetAllowCPUAccess() const
	{
		return MorphData.GetAllowCPUAccess();
	}

	UE_API virtual void InitRHI(FRHICommandListBase& RHICmdList) override;
	UE_API virtual void ReleaseRHI() override;

	uint32 GetNumBatches(uint32 index = UINT_MAX) const
	{
		check(index == UINT_MAX || index < (uint32)BatchesPerMorph.Num());
		return index != UINT_MAX ? BatchesPerMorph[index] : NumTotalBatches;
	}

	uint32 GetNumMorphs() const
	{
		return BatchesPerMorph.Num();
	}

	uint32 GetBatchStartOffset(uint32 Index) const
	{
		check(Index < (uint32)BatchStartOffsetPerMorph.Num());
		return BatchStartOffsetPerMorph[Index];
	}

	const FVector4f& GetMaximumMorphScale(uint32 Index) const
	{
		check(Index < (uint32)MaximumValuePerMorph.Num());
		return MaximumValuePerMorph[Index];
	}

	const FVector4f& GetMinimumMorphScale(uint32 Index) const
	{
		check(Index < (uint32)MinimumValuePerMorph.Num());
		return MinimumValuePerMorph[Index];
	}

	float GetPositionPrecision() const
	{
		return PositionPrecision;
	}

	float GetTangentZPrecision() const
	{
		return TangentZPrecision;
	}

	const uint32* GetData() const
	{
		return MorphData.GetData();
	}

	TConstArrayView<uint32> GetDataView() const
	{
		return TConstArrayView<uint32>(MorphData.GetData(), MorphData.Num());
	}
	
	uint64 GetMorphDataSizeInBytes() const 
	{ 
		return MorphData.Num() * sizeof(uint32);
	}

	SIZE_T GetResourceSize() const
	{
		const SIZE_T RhiBufferBytes = bRHIInitialized ? RhiMorphBufferSizeBytes : 0;
		const SIZE_T CpuMorphBytes = MorphData.GetAllocatedSize();
		return RhiBufferBytes
			+ CpuMorphBytes
			+ MaximumValuePerMorph.GetAllocatedSize()
			+ MinimumValuePerMorph.GetAllocatedSize()
			+ BatchStartOffsetPerMorph.GetAllocatedSize()
			+ BatchesPerMorph.GetAllocatedSize();
	}
	
	static UE_API bool IsPlatformShaderSupported(EShaderPlatform ShaderPlatform);
	/** Returns true when ShaderPlatform supports GPU morph compute shaders and GPU morph evaluation is active (r.MorphTarget.Mode != 0). */
	static UE_API bool IsGPUMorphTargetsEnabled(EShaderPlatform ShaderPlatform);
	/** Returns true when r.MorphTarget.Mode selects GPU morph evaluation, whether or not the platform supports it. */
	static UE_API bool IsGPUMorphTargetModeSelected();

	UE_API void ResetCPUData();

	FBufferRHIRef MorphDataBuffer;
	FShaderResourceViewRHIRef MorphDataSRV;

protected:
	void ValidateVertexBuffers(bool bMorphTargetsShouldBeValid);
	void Serialize(FArchive& Ar);

	void Compress(TConstArrayView<FMorphTargetVertexRange> VertexRanges, TConstArrayView<const FMorphTargetLODModel*> MorphTargets, int32 NumVertices, float TargetPositionErrorTolerance, bool bEncodeAllTangents = false, bool bFlagGpuSkippableTangents = false);

	// Transient data. Gets deleted as soon as the GPU resource has been initialized (unless excplicitly disabled by bEmptyMorphCPUDataOnInitRHI).
	TResourceArray<uint32> MorphData;

	//x,y,z separate for position and shared w for tangent

	TArray<FVector4f> MaximumValuePerMorph;
	TArray<FVector4f> MinimumValuePerMorph;
	TArray<uint32> BatchStartOffsetPerMorph;
	TArray<uint32> BatchesPerMorph;
	
	uint32 NumTotalBatches = 0;
	SIZE_T RhiMorphBufferSizeBytes = 0;
	float PositionPrecision = 0.0f;
	float TangentZPrecision = 0.0f;

	bool bIsMorphCPUDataValid = false;
	bool bResourcesInitialized = false;
	bool bRHIInitialized = false;
	bool bEmptyMorphCPUDataOnInitRHI = true;
	bool bEncodedTangentsForAllVertices = false;
	bool bEncodedGpuSkippableTangentFlags = false;

	friend class FSkeletalMeshLODRenderData;
	UE_API friend FArchive& operator<<(FArchive& Ar, FMorphTargetVertexInfoBuffers& MorphTargetVertexInfoBuffers);
};

UE_API FArchive& operator<<(FArchive& Ar, FMorphTargetVertexInfoBuffers& MorphTargetVertexInfoBuffers);

#undef UE_API
