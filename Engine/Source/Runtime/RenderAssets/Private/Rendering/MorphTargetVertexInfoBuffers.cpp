// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Rendering/MorphTargetVertexInfoBuffers.h"

#include "Containers/BitArray.h"
#include "Containers/StaticArray.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "ProfilingDebugging/LoadTimeTracker.h"
#include "Rendering/MorphTargetData.h"
#include "Rendering/MorphTargetVertexCodec.h"
#include "RHIResourceUtils.h"

static int32 GUseGPUMorphTargets = 1;
static FAutoConsoleVariableRef CVarUseGPUMorphTargets(
	TEXT("r.MorphTarget.Mode"),
	GUseGPUMorphTargets,
	TEXT("Use GPU for computing morph targets.\n")
	TEXT(" 0: Use original CPU method (loop per morph then by vertex)\n")
	TEXT(" 1: Enable GPU method (default)\n"),
	ECVF_ReadOnly
	);

FMorphTargetVertexInfoBuffers::FMorphTargetVertexInfoBuffers() = default;
FMorphTargetVertexInfoBuffers::~FMorphTargetVertexInfoBuffers() = default;

void FMorphTargetVertexInfoBuffers::InitRHI(FRHICommandListBase& RHICmdList)
{
	SCOPED_LOADTIMER(FFMorphTargetVertexInfoBuffers_InitRHI);

	check(NumTotalBatches > 0);
	check(!bRHIInitialized);

	const static FLazyName ClassName(TEXT("FMorphTargetVertexInfoBuffers"));

	MorphData.SetAllowCPUAccess(!bEmptyMorphCPUDataOnInitRHI);

	const FRHIBufferCreateDesc Desc =
		FRHIBufferCreateDesc::CreateStructured<uint32>(TEXT("MorphData"), MorphData.Num())
		.AddUsage(BUF_Static | BUF_ByteAddressBuffer | BUF_ShaderResource)
		.SetInitialState(ERHIAccess::SRVMask)
		.SetClassName(ClassName)
		.SetOwnerName(GetOwnerName())
		.SetInitActionResourceArray(&MorphData);

	MorphDataBuffer = RHICmdList.CreateBuffer(Desc);
	MorphDataSRV = RHICmdList.CreateShaderResourceView(MorphDataBuffer, FRHIViewDesc::CreateBufferSRV().SetTypeFromBuffer(MorphDataBuffer));
	RhiMorphBufferSizeBytes = MorphDataBuffer.IsValid() ? MorphDataBuffer->GetSize() : 0;

	if (bEmptyMorphCPUDataOnInitRHI)
	{
		MorphData.Empty();
		bIsMorphCPUDataValid = false;
	}

	bRHIInitialized = true;
}

void FMorphTargetVertexInfoBuffers::ReleaseRHI()
{
	MorphDataBuffer.SafeRelease();
	MorphDataSRV.SafeRelease();
	RhiMorphBufferSizeBytes = 0;
	bRHIInitialized = false;
}

void FMorphTargetVertexInfoBuffers::ResetCPUData()
{
	MorphData.Empty();
	MaximumValuePerMorph.Empty();
	MinimumValuePerMorph.Empty();
	BatchStartOffsetPerMorph.Empty();
	BatchesPerMorph.Empty();
	NumTotalBatches = 0;
	PositionPrecision = 0.0f;
	TangentZPrecision = 0.0f;
	bResourcesInitialized = false;
	bIsMorphCPUDataValid = false;
	bEncodedTangentsForAllVertices = false;
	bEncodedGpuSkippableTangentFlags = false;
}

void FMorphTargetVertexInfoBuffers::ValidateVertexBuffers(bool bMorphTargetsShouldBeValid)
{
#if DO_CHECK
	check(BatchesPerMorph.Num() == BatchStartOffsetPerMorph.Num());
	check(BatchesPerMorph.Num() == MaximumValuePerMorph.Num());
	check(BatchesPerMorph.Num() == MinimumValuePerMorph.Num());

	if (bMorphTargetsShouldBeValid)
	{
		if (NumTotalBatches > 0)
		{
			check(MorphData.Num() > 0);
		}
		else
		{
			check(MorphData.Num() == 0);
		}
	}
	
#endif //DO_CHECK
}

void FMorphTargetVertexInfoBuffers::Serialize(FArchive& Ar)
{
	if (Ar.IsSaving())
	{
		check(bResourcesInitialized);
		check(bIsMorphCPUDataValid);
		ValidateVertexBuffers(true);
	}
	else if(Ar.IsLoading())
	{
		ResetCPUData();
	}

	Ar << MorphData
	   << MinimumValuePerMorph
	   << MaximumValuePerMorph
	   << BatchStartOffsetPerMorph
	   << BatchesPerMorph
	   << NumTotalBatches
	   << PositionPrecision
	   << TangentZPrecision;

	if (Ar.IsLoading())
	{
		MorphData.SetAllowCPUAccess(!bEmptyMorphCPUDataOnInitRHI);
		bRHIInitialized = false;
		bIsMorphCPUDataValid = true;
		bResourcesInitialized = true;
		ValidateVertexBuffers(true);
	}
}

FArchive& operator<<(FArchive& Ar, FMorphTargetVertexInfoBuffers& MorphTargetVertexInfoBuffers)
{
	MorphTargetVertexInfoBuffers.Serialize(Ar);
	return Ar;
}

void FMorphTargetVertexInfoBuffers::InitMorphResourcesStreaming(EShaderPlatform ShaderPlatform, TConstArrayView<FMorphTargetVertexRange> VertexRanges, TConstArrayView<const FMorphTargetLODModel*> MorphTargets, int32 NumVertices, float TargetPositionErrorTolerance, bool bEncodeTangentsForAllVertices)
{
	ResetCPUData();
	MorphData.SetAllowCPUAccess(!bEmptyMorphCPUDataOnInitRHI);

	const bool bSupportsGPUShader = IsPlatformShaderSupported(ShaderPlatform);
	if ((!bSupportsGPUShader && bEmptyMorphCPUDataOnInitRHI) || MorphTargets.IsEmpty())
	{
		return;
	}

	// SM5 callers omit unmasked recompute-tangent deltas by default; hybrid Mobile+SM5 cooks opt in via bEncodeTangentsForAllVertices.
	const bool bEncodeAllTangents = !bSupportsGPUShader || bEncodeTangentsForAllVertices;
	const bool bFlagGpuSkippableTangents = bSupportsGPUShader && bEncodeTangentsForAllVertices;
	Compress(VertexRanges, MorphTargets, NumVertices, TargetPositionErrorTolerance, bEncodeAllTangents, bFlagGpuSkippableTangents);
	
	bRHIInitialized = false;
	bIsMorphCPUDataValid = true;
	bResourcesInitialized = true;
	ValidateVertexBuffers(true);
}

TArrayView<uint32> FMorphTargetVertexInfoBuffers::AllocatePackedMorphData(
	EShaderPlatform ShaderPlatform,
	TConstArrayView<uint32> InBatchesPerMorph,
	TConstArrayView<FVector4f> InMinimumValuePerMorph,
	TConstArrayView<FVector4f> InMaximumValuePerMorph,
	uint32 InTotalPayloadDwords,
	float InPositionPrecision,
	float InTangentZPrecision)
{
	ResetCPUData();

	const bool bSupportsGPUShader = IsPlatformShaderSupported(ShaderPlatform);
	if (!bSupportsGPUShader)
	{
		// Platforms without SM5 morph shaders only read compressed morph buffers on the CPU.
		bEmptyMorphCPUDataOnInitRHI = false;
	}
	MorphData.SetAllowCPUAccess(!bEmptyMorphCPUDataOnInitRHI);

	if (InBatchesPerMorph.IsEmpty())
	{
		return {};
	}

	check(InMinimumValuePerMorph.Num() == InBatchesPerMorph.Num());
	check(InMaximumValuePerMorph.Num() == InBatchesPerMorph.Num());

	PositionPrecision = InPositionPrecision;
	TangentZPrecision = InTangentZPrecision;

	const int32 NumMorphs = InBatchesPerMorph.Num();
	BatchesPerMorph.Empty(NumMorphs);
	BatchStartOffsetPerMorph.Empty(NumMorphs);
	MinimumValuePerMorph.Empty(NumMorphs);
	MaximumValuePerMorph.Empty(NumMorphs);

	uint64 AccumulatedBatches = 0;
	for (int32 MorphIndex = 0; MorphIndex < NumMorphs; ++MorphIndex)
	{
		const uint32 MorphNumBatches = InBatchesPerMorph[MorphIndex];
		BatchesPerMorph.Add(MorphNumBatches);
		BatchStartOffsetPerMorph.Add(static_cast<uint32>(AccumulatedBatches));
		MinimumValuePerMorph.Add(InMinimumValuePerMorph[MorphIndex]);
		MaximumValuePerMorph.Add(InMaximumValuePerMorph[MorphIndex]);
		AccumulatedBatches += MorphNumBatches;
	}
	check(AccumulatedBatches <= MAX_uint32);
	NumTotalBatches = static_cast<uint32>(AccumulatedBatches);
	check(NumTotalBatches > 0 || InTotalPayloadDwords == 0);

	const uint64 HeaderDwords = AccumulatedBatches * UE::MorphTargetVertexCodec::NumBatchHeaderDwords;
	const uint64 TotalDataSizeInDwords = HeaderDwords + InTotalPayloadDwords;
	if (TotalDataSizeInDwords > 0)
	{
		// Pad by 3 dwords so 16-byte load4 reads at the end of the bitstream remain in-bounds.
		const uint64 PaddedDataSizeInDwords = TotalDataSizeInDwords + 3;
		check(PaddedDataSizeInDwords <= MAX_int32);
		MorphData.SetNumUninitialized(static_cast<int32>(PaddedDataSizeInDwords));
		MorphData[static_cast<int32>(TotalDataSizeInDwords)] = 0u;
		MorphData[static_cast<int32>(TotalDataSizeInDwords) + 1] = 0u;
		MorphData[static_cast<int32>(TotalDataSizeInDwords) + 2] = 0u;
	}

	bRHIInitialized = false;
	bIsMorphCPUDataValid = true;
	bResourcesInitialized = true;
	bEncodedTangentsForAllVertices = !bSupportsGPUShader;
	bEncodedGpuSkippableTangentFlags = false;
	ValidateVertexBuffers(true);

	return TotalDataSizeInDwords > 0 ? TArrayView<uint32>(MorphData.GetData(), static_cast<int32>(TotalDataSizeInDwords)) : TArrayView<uint32>();
}

void FMorphTargetVertexInfoBuffers::Compress(TConstArrayView<FMorphTargetVertexRange> VertexRanges, TConstArrayView<const FMorphTargetLODModel*> MorphTargets, int32 NumVertices, float TargetPositionErrorTolerance, bool bEncodeAllTangents, bool bFlagGpuSkippableTangents)
{
	using namespace UE::MorphTargetVertexCodec;
	
	PositionPrecision = ComputePositionPrecision(TargetPositionErrorTolerance);
	TangentZPrecision = ComputeTangentPrecision();
	bEncodedTangentsForAllVertices = bEncodeAllTangents;
	bEncodedGpuSkippableTangentFlags = bEncodeAllTangents && bFlagGpuSkippableTangents;

	MorphData.Empty();
	
	BatchStartOffsetPerMorph.Empty(MorphTargets.Num());
	BatchesPerMorph.Empty(MorphTargets.Num());
	MaximumValuePerMorph.Empty(MorphTargets.Num());
	MinimumValuePerMorph.Empty(MorphTargets.Num());

	TBitArray<> VertexNeedsTangents;
	TBitArray<> VertexCanSkipTangentsOnGPU;
	if (!bEncodeAllTangents)
	{
		VertexNeedsTangents.Init(false, NumVertices);
		for (const FMorphTargetVertexRange& VertexRange : VertexRanges)
		{
			if (VertexRange.bNeedsTangents)
			{
				VertexNeedsTangents.SetRange(VertexRange.FirstVertex, VertexRange.NumVertices, true);
			}
		}
	}
	else if (bFlagGpuSkippableTangents)
	{
		VertexCanSkipTangentsOnGPU.Init(false, NumVertices);
		for (const FMorphTargetVertexRange& VertexRange : VertexRanges)
		{
			if (VertexRange.bCanSkipTangentsOnGPU)
			{
				VertexCanSkipTangentsOnGPU.SetRange(VertexRange.FirstVertex, VertexRange.NumVertices, true);
			}
		}
	}
	
	// Populate the arrays to be filled in later in the render thread
	TArray<FDeltaBatchHeader> BatchHeaders;
	TArray<uint32> BitstreamData;
	for (int32 AnimIdx = 0; AnimIdx < MorphTargets.Num(); ++AnimIdx)
	{
		uint32 BatchStartOffset = BatchHeaders.Num();

		float MaximumValues[4] = { -FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX };
		float MinimumValues[4] = { +FLT_MAX, +FLT_MAX, +FLT_MAX, +FLT_MAX };

		const FMorphTargetLODModel* MorphModel = MorphTargets[AnimIdx];
		int32 NumSrcDeltas = MorphModel ? MorphModel->Vertices.Num() : 0;
		
		if (NumSrcDeltas == 0)
		{
			MaximumValues[0] = 0.0f;
			MaximumValues[1] = 0.0f;
			MaximumValues[2] = 0.0f;
			MaximumValues[3] = 0.0f;

			MinimumValues[0] = 0.0f;
			MinimumValues[1] = 0.0f;
			MinimumValues[2] = 0.0f;
			MinimumValues[3] = 0.0f;
		}
		else
		{
			const FMorphTargetDelta* MorphDeltas = MorphModel->Vertices.GetData();
			
			for (int32 DeltaIndex = 0; DeltaIndex < NumSrcDeltas; ++DeltaIndex)
			{
				const FMorphTargetDelta& MorphDelta = MorphDeltas[DeltaIndex];
			
				const bool bVertexKeepsTangent = bEncodeAllTangents
					|| (VertexNeedsTangents.IsValidIndex(MorphDelta.SourceIdx) && VertexNeedsTangents[MorphDelta.SourceIdx]);
				const FVector3f TangentZDelta = bVertexKeepsTangent ? MorphDelta.TangentZDelta : FVector3f::ZeroVector;

				// when import, we do check threshold, and also when adding weight, we do have threshold for how smaller weight can fit in
				// so no reason to check here another threshold
				MaximumValues[0] = FMath::Max(MaximumValues[0], MorphDelta.PositionDelta.X);
				MaximumValues[1] = FMath::Max(MaximumValues[1], MorphDelta.PositionDelta.Y);
				MaximumValues[2] = FMath::Max(MaximumValues[2], MorphDelta.PositionDelta.Z);
				MaximumValues[3] = FMath::Max(MaximumValues[3], FMath::Max(TangentZDelta.X, FMath::Max(TangentZDelta.Y, TangentZDelta.Z)));

				MinimumValues[0] = FMath::Min(MinimumValues[0], MorphDelta.PositionDelta.X);
				MinimumValues[1] = FMath::Min(MinimumValues[1], MorphDelta.PositionDelta.Y);
				MinimumValues[2] = FMath::Min(MinimumValues[2], MorphDelta.PositionDelta.Z);
				MinimumValues[3] = FMath::Min(MinimumValues[3], FMath::Min(TangentZDelta.X, FMath::Min(TangentZDelta.Y, TangentZDelta.Z)));
			}

			Encode(
				MorphModel->Vertices,
				bEncodeAllTangents ? nullptr : &VertexNeedsTangents,
				PositionPrecision,
				TangentZPrecision,
				BatchHeaders,
				BitstreamData,
				bFlagGpuSkippableTangents ? &VertexCanSkipTangentsOnGPU : nullptr);
		}
		
		const uint32 MorphNumBatches = BatchHeaders.Num() - BatchStartOffset;
		BatchStartOffsetPerMorph.Add(BatchStartOffset);
		BatchesPerMorph.Add(MorphNumBatches);
		MaximumValuePerMorph.Add(FVector4f(MaximumValues[0], MaximumValues[1], MaximumValues[2], MaximumValues[3]));
		MinimumValuePerMorph.Add(FVector4f(MinimumValues[0], MinimumValues[1], MinimumValues[2], MinimumValues[3]));
	}

	NumTotalBatches = BatchHeaders.Num();

	// Write packed batch headers
	for (FDeltaBatchHeader& BatchHeader : BatchHeaders)
	{
		BatchHeader.DataOffset += BatchHeaders.Num() * NumBatchHeaderDwords * sizeof(uint32);

		TStaticArray<uint32, NumBatchHeaderDwords> HeaderData;
		WriteHeader(BatchHeader, HeaderData);
		MorphData.Append(HeaderData);
	}

	// Append bitstream data
	MorphData.Append(BitstreamData);

	if (MorphData.Num() > 0)
	{
		// Pad to make sure it is always safe to access the data with load4s.
		MorphData.Add(0u);
		MorphData.Add(0u);
		MorphData.Add(0u);
	}

	// UE_LOGF(LogStaticMesh, Log, "Morph compression time: [%.2fs]", FPlatformTime::ToMilliseconds(FPlatformTime::Cycles() - StartTime) / 1000.0f);
}

bool FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(EShaderPlatform ShaderPlatform)
{
	return IsFeatureLevelSupported(ShaderPlatform, ERHIFeatureLevel::SM5);
}

bool FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(EShaderPlatform ShaderPlatform)
{
	return IsGPUMorphTargetModeSelected() && IsPlatformShaderSupported(ShaderPlatform);
}

bool FMorphTargetVertexInfoBuffers::IsGPUMorphTargetModeSelected()
{
	return GUseGPUMorphTargets != 0;
}
