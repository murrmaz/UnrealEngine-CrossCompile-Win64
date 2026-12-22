// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "Skinning/SkinningDeformationInputs.h"
#include "Skinning/SkinningCache.h"
#include "Skinning/SkinningCacheRecomputeTangents.h"

#include "Algo/AnyOf.h"
#include "Animation/MorphTarget.h"
#include "ClearQuad.h"
#include "CommonRenderResources.h"
#include "Components/ExternalMorphSet.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "GlobalShader.h"
#include "Misc/MemStack.h"
#include "NaniteDefinitions.h"
#include "PipelineStateCache.h"
#include "RenderGraphBuilder.h"
#include "RenderGraphUtils.h"
#include "RenderTargetPool.h"
#include "RenderUtils.h"
#include "RHIGPUReadback.h"
#include "RHIStaticStates.h"
#include "Rendering/MorphTargetVertexInfoBuffers.h"
#include "Rendering/NaniteResources.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "ShaderCompilerCore.h"
#include "ShaderParameterStruct.h"
#include "SkeletalRenderPublic.h"
#include "SkinningCacheDefinitions.h"
#include "SkinningDefinitions.h"

DECLARE_GPU_STAT(SkinningDeformationInputs);

DECLARE_MEMORY_STAT(TEXT("Deformation Inputs: Used"), STAT_SkinningDeformationInputs_Used, STATGROUP_SkinningCache);
DECLARE_MEMORY_STAT(TEXT("Deformation Inputs: Committed"), STAT_SkinningDeformationInputs_Committed, STATGROUP_SkinningCache);

static int32 GSkinningDeformationInputsReservedMB = 256;
static FAutoConsoleVariableRef CVarSkinningDeformationInputsReservedMB(
	TEXT("r.Skinning.DeformationInputs.ReservedMB"),
	GSkinningDeformationInputsReservedMB,
	TEXT("Address space the morph delta and cloth pose storage reserves where reserved resources are supported (read once)."),
	ECVF_ReadOnly | ECVF_RenderThreadSafe);

static bool GNaniteClothEvaluate = true;
static FAutoConsoleVariableRef CVarNaniteClothEvaluate(
	TEXT("r.Nanite.Cloth.Evaluate"),
	GNaniteClothEvaluate,
	TEXT("Whether Nanite cloth clusters follow the cloth simulation. When false, the simulation poses are still uploaded and the cloth code ")
	TEXT("still runs up to its record lookup, but cloth clusters render skinned: for measuring the cost of the cloth evaluation."),
	ECVF_RenderThreadSafe);

static int32 GNaniteDeformationAtlasTileSize = 512;
static FAutoConsoleVariableRef CVarNaniteDeformationAtlasTileSize(
	TEXT("r.Nanite.Skinning.MorphTargets.AtlasTileSize"),
	GNaniteDeformationAtlasTileSize,
	TEXT("Width and height in texels of the tile each Nanite mesh with morph targets gets in the Nanite deformation atlas, rounded up to a power of two (read once)."),
	ECVF_ReadOnly
);

static float GNaniteDeformationLODErrorScale = 0.0005f;
static FAutoConsoleVariableRef CVarNaniteDeformationLODErrorScale(
	TEXT("r.Nanite.Skinning.MorphTargets.LODErrorScale"),
	GNaniteDeformationLODErrorScale,
	TEXT("Nanite picks clusters by the error of the rest shape. For meshes with morph targets, the curvature of the blended deltas times the squared LOD radius of a cluster group times this scale is added to its error, so deltas that need more vertices select finer clusters.\n")
	TEXT(" 0: Clusters are picked by the rest shape only"),
	ECVF_RenderThreadSafe
);

CSV_DEFINE_CATEGORY(NaniteCloth, true);

// Rebuilds the finest simulation LOD's pose from a coarser simulation LOD's, through the clothing asset's transition data between consecutive
// clothing LODs (FNaniteClothSimMesh::LODSteps): P = sum(b (X + d N)), offsets scaled by the world scale like the Nanite cloth mapping's.
static bool UpsampleNaniteClothPose(const FNaniteClothSimMesh& SimMesh, int32 NumLODSteps, const FClothSimulData& SimulData, const FVector3f& OffsetScale, FClothSimulData& OutPose)
{
	TArray<FVector3f> Positions;
	TArray<FVector3f> Normals;
	if (!SimMesh.Upsample(NumLODSteps, TConstArrayView<FVector3f>(SimulData.Positions.GetData(), SimulData.Positions.Num()), OffsetScale, Positions, Normals))
	{
		return false;
	}

	OutPose.Positions.Reset();
	OutPose.Positions.Append(Positions);
	OutPose.Normals.Reset();
	OutPose.Normals.Append(Normals);
	OutPose.Transform = SimulData.Transform;
	OutPose.ComponentRelativeTransform = SimulData.ComponentRelativeTransform;
	OutPose.LODIndex = 0;
	return true;
}

namespace UE::DeformationInputs
{
	static constexpr uint32 ThreadGroupSize = SKINNING_CACHE_THREAD_GROUP_SIZE;
	static constexpr uint32 NumMorphDeltaFloats = SKINNING_CACHE_NUM_MORPH_DELTA_FLOATS;
	static constexpr uint32 NumClothPoseFloats = SKINNING_CACHE_NUM_CLOTH_POSE_FLOATS;
	static constexpr uint32 NumClothPoseHalves = 2;

	template<typename RangeType>
	static bool HasContent(const RangeType& Range)
	{
		return Range.Block.IsValid() && Range.History.bHasContent;
	}

	/** Ranges cover one LOD; a LOD change allocates a new range without history. */
	template<typename RangeType>
	static bool IsAllocatedForLOD(const RangeType& Range, int32 LODIndex)
	{
		return Range.Block.IsValid() && Range.LODIndex == LODIndex;
	}

	static bool HasMorphs(const FSkeletalMeshLODRenderData& LODData)
	{
		const FMorphTargetVertexInfoBuffers& MorphBuffers = LODData.MorphTargetVertexInfoBuffers;
		return MorphBuffers.IsRHIInitialized() && MorphBuffers.GetNumMorphs() > 0;
	}

	static bool HasWeightedMorphTargets(const FSkeletalMeshObject::FDeformationInputs& Inputs)
	{
		return Inputs.ActiveMorphTargets && !Inputs.ActiveMorphTargets->IsEmpty();
	}

	bool CanDeformWithoutBones(const FSkeletalMeshObject::FDeformationInputs& Inputs)
	{
		const bool bHasActiveExternalMorphs = Algo::AnyOf(Inputs.ExternalMorphs, [](const FSkeletalMeshObject::FDeformationInputs::FExternalMorphs& Morphs)
		{
			return Morphs.bIsActive;
		});

		return HasWeightedMorphTargets(Inputs) || bHasActiveExternalMorphs || (Inputs.ClothSimulData != nullptr);
	}

	template<typename RangeType>
	static uint32 GetCurrentByteOffset(const RangeType& Range)
	{
		return Range.Block.Offset + Range.History.CurrentHalf * Range.NumHalfBytes;
	}

	template<typename RangeType>
	static uint32 GetPreviousByteOffset(const RangeType& Range)
	{
		const bool bWasWrittenLastUpdate = Range.History.UpdatedFrameNumber == Range.History.LastUpdateFrameNumber;
		const bool bHasPreviousContent = Range.History.bHasPrevious && bWasWrittenLastUpdate;
		const uint32 PreviousHalf = bHasPreviousContent ? (Range.History.CurrentHalf ^ 1) : Range.History.CurrentHalf;
		return Range.Block.Offset + PreviousHalf * Range.NumHalfBytes;
	}

	static void AppendGroups(TArray<uint32, SceneRenderingAllocator>& Groups, uint32 HeaderIndex, uint32 NumGroups)
	{
		const int32 FirstGroup = Groups.AddUninitialized(NumGroups);
		for (uint32& Group : MakeArrayView(Groups.GetData() + FirstGroup, NumGroups))
		{
			Group = HeaderIndex;
		}
	}

	struct FMorphAccumulateDispatch
	{
		FRHIShaderResourceView* MorphData = nullptr;
		FVector2f Precision = FVector2f::ZeroVector;
		uint32 FirstGroup = 0;
		uint32 NumGroups = 0;
		uint32 SkipRecomputedTangentsOnGPU = 0;
	};

	enum class EDeformation : uint8
	{
		None = 0,
		RasterMorphs = 1 << 0,
		RayTracingMorphs = 1 << 1,
		Cloth = 1 << 2,
		Morphs = RasterMorphs | RayTracingMorphs,
	};

	ENUM_CLASS_FLAGS(EDeformation);

	/** A mesh object's deformation inputs and the decisions on its ranges, made before the gather. */
	struct FMeshObjectUpdate
	{
		FSkeletalMeshObject::FDeformationInputs Inputs;
		const FSkeletalMeshRenderData* RenderData = nullptr;
		int32 PrimitiveIndex = INDEX_NONE;

		/** INDEX_NONE without a ray tracing LOD separate from the raster LOD. */
		int32 RayTracingLODIndex = INDEX_NONE;

		EDeformation Deformations = EDeformation::None;

		/** The deformations whose ranges this update writes; cloth writes whenever present. */
		EDeformation Writes = EDeformation::None;

		bool bCanSkipRasterRecomputedTangentsOnGPU = false;

		/** Nanite vertices read the raster morph deltas through the Nanite deformation atlas. */
		bool bIsNanite = false;
	};

	/** One graph's update, from the recorded mesh object updates through the gathered work to the passes. */
	struct FUpdatePacket
	{
		TArray<FMeshObjectUpdate, SceneRenderingAllocator> Updates;
		TArray<UE::HLSL::FMorphRangeHeader, SceneRenderingAllocator> MorphRanges;
		TArray<uint32, SceneRenderingAllocator> MorphRangeGroups;
		TArray<UE::HLSL::FMorphAccumulateHeader, SceneRenderingAllocator> MorphAccumulates;
		TArray<uint32, SceneRenderingAllocator> MorphAccumulateGroups;
		TArray<FMorphAccumulateDispatch, SceneRenderingAllocator> MorphAccumulateDispatches;
		TArray<float, SceneRenderingAllocator> Uploads;
		TArray<UE::HLSL::FUploadScatterHeader, SceneRenderingAllocator> UploadScatters;
		TArray<uint32, SceneRenderingAllocator> UploadScatterGroups;
		/** The primitives whose raster morph deltas this update writes and that have a tile of the Nanite deformation atlas. */
		TArray<int32, SceneRenderingAllocator> NaniteDeformationUpdates;
		UE::Tasks::FTask GatherTask;
		uint32 NumNaniteClothPrimitives = 0;
		uint32 NumNaniteClothUpsampledPoses = 0;	// Poses rebuilt from a coarser simulation LOD
		uint32 NumNaniteClothUploadBytes = 0;	// Poses and records, written every update
		bool bHasMorphAccumulations = false;
		bool bHasUploads = false;
	};

	FMorphScale ComputeMorphScale(TConstArrayView<FMorphContribution> Contributions)
	{
		FVector4 MinAccumulated(0, 0, 0, 0);
		FVector4 MaxAccumulated(0, 0, 0, 0);
		FVector4 MaxMagnitude(0, 0, 0, 0);

		for (const FMorphContribution& Contribution : Contributions)
		{
			const FMorphTargetVertexInfoBuffers& MorphBuffers = *Contribution.MorphBuffers;

			for (uint32 MorphIndex = 0; MorphIndex < MorphBuffers.GetNumMorphs(); ++MorphIndex)
			{
				const FVector4f& MinMorph = MorphBuffers.GetMinimumMorphScale(MorphIndex);
				const FVector4f& MaxMorph = MorphBuffers.GetMaximumMorphScale(MorphIndex);
				const double Weight = Contribution.Weights.IsValidIndex(int32(MorphIndex)) ? Contribution.Weights[MorphIndex] : 0.0;
				const bool bIsNegativeWeight = Weight < 0.0;

				for (int32 Component = 0; Component < 4; ++Component)
				{
					const double MorphMin = FMath::Min<double>(MinMorph[Component], 0.0);
					const double MorphMax = FMath::Max<double>(MaxMorph[Component], 0.0);
					const double WeightedMin = Weight * (bIsNegativeWeight ? MorphMax : MorphMin);
					const double WeightedMax = Weight * (bIsNegativeWeight ? MorphMin : MorphMax);
					MinAccumulated[Component] += WeightedMin;
					MaxAccumulated[Component] += WeightedMax;

					const double MorphMagnitude = FMath::Max<double>(FMath::Abs(MinMorph[Component]), FMath::Abs(MaxMorph[Component]));
					const double AccumulatedMagnitude = FMath::Max<double>(FMath::Abs(MinAccumulated[Component]), FMath::Abs(MaxAccumulated[Component]));
					MaxMagnitude[Component] = FMath::Max(MaxMagnitude[Component], FMath::Max(MorphMagnitude, AccumulatedMagnitude));
				}
			}
		}

		constexpr double ScaleToInt24 = 16777216.0;

		FMorphScale Result;
		for (int32 Component = 0; Component < 4; ++Component)
		{
			const double Magnitude = FMath::Max<double>(MaxMagnitude[Component], 1.0);
			Result.Scale[Component] = float(ScaleToInt24 / Magnitude);
			Result.InvScale[Component] = float(Magnitude / ScaleToInt24);
		}

		return Result;
	}

	/** An upper bound of the distance the weighted morph targets move a vertex by. */
	static float ComputeMaxMorphPositionDelta(TConstArrayView<FMorphContribution> Contributions)
	{
		FVector3f MaxDelta = FVector3f::ZeroVector;

		for (const FMorphContribution& Contribution : Contributions)
		{
			if (!Contribution.bIsActive)
			{
				continue;
			}

			const FMorphTargetVertexInfoBuffers& MorphBuffers = *Contribution.MorphBuffers;
			const uint32 NumWeightedMorphs = FMath::Min(uint32(Contribution.Weights.Num()), MorphBuffers.GetNumMorphs());

			for (uint32 MorphIndex = 0; MorphIndex < NumWeightedMorphs; ++MorphIndex)
			{
				const FVector3f MinMorph = FVector3f(MorphBuffers.GetMinimumMorphScale(MorphIndex)).GetAbs();
				const FVector3f MaxMorph = FVector3f(MorphBuffers.GetMaximumMorphScale(MorphIndex)).GetAbs();

				// The extrema are of the deltas before they were rounded to the precision of the morph buffers
				const FVector3f Rounding(0.5f * MorphBuffers.GetPositionPrecision());
				MaxDelta += FMath::Abs(Contribution.Weights[MorphIndex]) * (FVector3f::Max(MinMorph, MaxMorph) + Rounding);
			}
		}

		return MaxDelta.Size();
	}

	void BlendMorphTargetDeltas(
		const FSkeletalMeshLODRenderData& LODData,
		const FMorphTargetWeightMap& ActiveMorphTargets,
		TConstArrayView<float> Weights,
		TArrayView<float> OutDeltas)
	{
		FMemory::Memzero(OutDeltas.GetData(), OutDeltas.NumBytes());

		if (ActiveMorphTargets.IsEmpty())
		{
			return;
		}

		const uint32 NumVertices = uint32(OutDeltas.Num()) / NumMorphDeltaFloats;

		FMemMark Mark(FMemStack::Get());
		TArray<float, TMemStackAllocator<>> AccumulatedAbsWeights;
		AccumulatedAbsWeights.SetNumZeroed(NumVertices);

		for (const TPair<int32, int32>& ActiveMorphTarget : ActiveMorphTargets)
		{
			const int32 MorphIndex = ActiveMorphTarget.Key;
			const float Weight = Weights.IsValidIndex(ActiveMorphTarget.Value) ? Weights[ActiveMorphTarget.Value] : 0.0f;
			if (Weight == 0.0f || !LODData.HasMorphTargetData(MorphIndex))
			{
				continue;
			}

			for (FMorphTargetDeltaIterator DeltaIt = LODData.GetMorphTargetDeltaIterator(MorphIndex); !DeltaIt.AtEnd(); ++DeltaIt)
			{
				if (DeltaIt->SourceIdx >= NumVertices)
				{
					continue;
				}

				float* Delta = &OutDeltas[DeltaIt->SourceIdx * NumMorphDeltaFloats];
				Delta[0] += Weight * DeltaIt->PositionDelta.X;
				Delta[1] += Weight * DeltaIt->PositionDelta.Y;
				Delta[2] += Weight * DeltaIt->PositionDelta.Z;
				Delta[3] += Weight * DeltaIt->TangentZDelta.X;
				Delta[4] += Weight * DeltaIt->TangentZDelta.Y;
				Delta[5] += Weight * DeltaIt->TangentZDelta.Z;
				AccumulatedAbsWeights[DeltaIt->SourceIdx] += FMath::Abs(Weight);
			}
		}

		for (uint32 VertexIndex = 0; VertexIndex < NumVertices; ++VertexIndex)
		{
			const float AccumulatedAbsWeight = AccumulatedAbsWeights[VertexIndex];
			if (AccumulatedAbsWeight <= 1.0f)
			{
				continue;
			}

			float* TangentZDelta = &OutDeltas[VertexIndex * NumMorphDeltaFloats + 3];
			TangentZDelta[0] /= AccumulatedAbsWeight;
			TangentZDelta[1] /= AccumulatedAbsWeight;
			TangentZDelta[2] /= AccumulatedAbsWeight;
		}
	}

	void AdvanceRangeHistory(FRangeHistory& History, uint32 NumHalves, uint32 FrameNumber, bool bWritesContent)
	{
		if (bWritesContent)
		{
			const bool bIsConsecutive = History.bHasContent && (FrameNumber == History.LastUpdateFrameNumber + 1);
			const bool bKeepsPrevious = bIsConsecutive && NumHalves > 1;
			if (bKeepsPrevious)
			{
				History.CurrentHalf ^= 1;
			}

			History.bHasPrevious = bKeepsPrevious;
			History.bHasContent = true;
			History.UpdatedFrameNumber = FrameNumber;
		}

		History.LastUpdateFrameNumber = FrameNumber;
	}

	bool LinksClothSectionPose(bool bIsRasterLOD, int32 ClothLODBias)
	{
		return bIsRasterLOD && (ClothLODBias == 0);
	}
}

struct FDeformationInputsUpdate
{
	UE::DeformationInputs::FUpdatePacket* Packet = nullptr;
};

RDG_REGISTER_BLACKBOARD_STRUCT(FDeformationInputsUpdate)

class FScatterUploadsCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FScatterUploadsCS);
	SHADER_USE_PARAMETER_STRUCT(FScatterUploadsCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, Destination)
		SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, Uploads)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FUploadScatterHeader>, Scatters)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, ScatterGroups)
		SHADER_PARAMETER(uint32, NumScatterGroups)
	END_SHADER_PARAMETER_STRUCT()

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.SetDefine(TEXT("THREADGROUP_SIZE"), UE::DeformationInputs::ThreadGroupSize);
	}
};

IMPLEMENT_GLOBAL_SHADER(FScatterUploadsCS, "/Engine/Private/Skinning/SkinningScatterUploads.usf", "ScatterUploadsCS", SF_Compute);

class FClearMorphDeltasCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FClearMorphDeltasCS);
	SHADER_USE_PARAMETER_STRUCT(FClearMorphDeltasCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, MorphDeltas)
		SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMorphRangeHeader>, Ranges)
		SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, RangeGroups)
		SHADER_PARAMETER(uint32, NumRangeGroups)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FScatterUploadsCS::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}
};

IMPLEMENT_GLOBAL_SHADER(FClearMorphDeltasCS, "/Engine/Private/Skinning/SkinningMorphDeltas.usf", "ClearMorphDeltasCS", SF_Compute);

class FNormalizeMorphDeltasCS : public FClearMorphDeltasCS
{
public:
	DECLARE_GLOBAL_SHADER(FNormalizeMorphDeltasCS);
	SHADER_USE_PARAMETER_STRUCT(FNormalizeMorphDeltasCS, FClearMorphDeltasCS);
};

IMPLEMENT_GLOBAL_SHADER(FNormalizeMorphDeltasCS, "/Engine/Private/Skinning/SkinningMorphDeltas.usf", "NormalizeMorphDeltasCS", SF_Compute);

class FAccumulateMorphDeltasCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FAccumulateMorphDeltasCS);
	SHADER_USE_PARAMETER_STRUCT(FAccumulateMorphDeltasCS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_UAV(RWByteAddressBuffer, MorphDeltas)
		SHADER_PARAMETER_SRV(StructuredBuffer<FMorphRangeHeader>, Ranges)
		SHADER_PARAMETER_SRV(StructuredBuffer<FMorphAccumulateHeader>, Accumulates)
		SHADER_PARAMETER_SRV(Buffer<uint>, AccumulateGroups)
		SHADER_PARAMETER_SRV(ByteAddressBuffer, MorphData)
		SHADER_PARAMETER(FVector2f, Precision)
		SHADER_PARAMETER(uint32, FirstAccumulateGroup)
		SHADER_PARAMETER(uint32, NumAccumulateGroups)
		SHADER_PARAMETER(uint32, SkipRecomputedTangentsOnGPU)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return FClearMorphDeltasCS::ShouldCompilePermutation(Parameters);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FClearMorphDeltasCS::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}
};

IMPLEMENT_GLOBAL_SHADER(FAccumulateMorphDeltasCS, "/Engine/Private/Skinning/SkinningMorphDeltas.usf", "AccumulateMorphDeltasCS", SF_Compute);

BEGIN_SHADER_PARAMETER_STRUCT(FAccumulateMorphDeltasPassParameters, )
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, MorphDeltas)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMorphRangeHeader>, Ranges)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMorphAccumulateHeader>, Accumulates)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, AccumulateGroups)
END_SHADER_PARAMETER_STRUCT()

/**
 * Draws a LOD's triangles over its UVs into a tile of the Nanite deformation atlas, writing the blended morph position and normal deltas
 * and the position deltas of the update before.
 */
class FNaniteDeformationSplatVS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FNaniteDeformationSplatVS);
	SHADER_USE_PARAMETER_STRUCT(FNaniteDeformationSplatVS, FGlobalShader);

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_SRV(ByteAddressBuffer, MorphDeltas)
		SHADER_PARAMETER_SRV(Buffer<float2>, TexCoords)
		SHADER_PARAMETER_SRV(Buffer<float>, RestPositions)
		SHADER_PARAMETER(uint32, NumTexCoords)
		SHADER_PARAMETER(uint32, UVChannel)
		SHADER_PARAMETER(uint32, MorphDeltaOffset)
		SHADER_PARAMETER(uint32, PreviousMorphDeltaOffset)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportNanite(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
		OutEnvironment.CompilerFlags.Add(CFLAG_HLSL2021);
	}
};

IMPLEMENT_GLOBAL_SHADER(FNaniteDeformationSplatVS, "/Engine/Private/Skinning/NaniteDeformationSplat.usf", "NaniteDeformationSplatVS", SF_Vertex);

class FNaniteDeformationSplatPS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FNaniteDeformationSplatPS);
	SHADER_USE_PARAMETER_STRUCT(FNaniteDeformationSplatPS, FGlobalShader);

	using FParameters = FEmptyShaderParameters;

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return FNaniteDeformationSplatVS::ShouldCompilePermutation(Parameters);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FNaniteDeformationSplatVS::ModifyCompilationEnvironment(Parameters, OutEnvironment);
	}
};

IMPLEMENT_GLOBAL_SHADER(FNaniteDeformationSplatPS, "/Engine/Private/Skinning/NaniteDeformationSplat.usf", "NaniteDeformationSplatPS", SF_Pixel);

/** Builds the curvature pyramid of tiles of the Nanite deformation atlas: mip 0 from the atlas, every other mip from the one above. */
class FNaniteDeformationCurvatureCS : public FGlobalShader
{
public:
	DECLARE_GLOBAL_SHADER(FNaniteDeformationCurvatureCS);
	SHADER_USE_PARAMETER_STRUCT(FNaniteDeformationCurvatureCS, FGlobalShader);

	static constexpr int32 GroupSize = 8;

	class FMip0Dim : SHADER_PERMUTATION_BOOL("CURVATURE_MIP0");
	using FPermutationDomain = TShaderPermutationDomain<FMip0Dim>;

	BEGIN_SHADER_PARAMETER_STRUCT(FParameters, )
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, Atlas)
		SHADER_PARAMETER_RDG_TEXTURE(Texture2D<float4>, NormalAtlas)
		SHADER_PARAMETER_RDG_TEXTURE_SRV(Texture2D<float>, InCurvature)
		SHADER_PARAMETER_RDG_TEXTURE_UAV(RWTexture2D<float>, OutCurvature)
		SHADER_PARAMETER(FIntPoint, TileMin)
		SHADER_PARAMETER(int32, TileSize)
		SHADER_PARAMETER(int32, MipTileSize)
	END_SHADER_PARAMETER_STRUCT()

	static bool ShouldCompilePermutation(const FGlobalShaderPermutationParameters& Parameters)
	{
		return DoesPlatformSupportNanite(Parameters.Platform);
	}

	static void ModifyCompilationEnvironment(const FGlobalShaderPermutationParameters& Parameters, FShaderCompilerEnvironment& OutEnvironment)
	{
		FGlobalShader::ModifyCompilationEnvironment(Parameters, OutEnvironment);
		OutEnvironment.CompilerFlags.Add(CFLAG_WarningsAsErrors);
	}
};

IMPLEMENT_GLOBAL_SHADER(FNaniteDeformationCurvatureCS, "/Engine/Private/Skinning/NaniteDeformationCurvature.usf", "CurvatureCS", SF_Compute);

BEGIN_SHADER_PARAMETER_STRUCT(FNaniteDeformationAtlasPassParameters, )
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, MorphDeltas)
	RENDER_TARGET_BINDING_SLOTS()
END_SHADER_PARAMETER_STRUCT()

struct FNaniteDeformationSplat
{
	FRHIBuffer* IndexBuffer = nullptr;
	FRHIShaderResourceView* TexCoords = nullptr;
	FRHIShaderResourceView* RestPositions = nullptr;
	FIntPoint TileMin = FIntPoint::ZeroValue;
	uint32 NumTexCoords = 0;
	uint32 UVChannel = 0;
	uint32 NumVertices = 0;
	uint32 NumTriangles = 0;

	/** In bytes from the start of the storage; the previous one is the current one without history. */
	uint32 MorphDeltaOffset = 0;
	uint32 PreviousMorphDeltaOffset = 0;
};

/** The UV channel the mesh build laid the Nanite deformation atlas out over: 0 for meshes built before it picked one. */
static uint32 GetNaniteDeformationUVChannel(const FSkeletalMeshRenderData& RenderData)
{
	const Nanite::FResources* NaniteResources = RenderData.NaniteResourcesPtr.Get();
	return NaniteResources
		? (NaniteResources->ResourceFlags & NANITE_RESOURCE_FLAG_DEFORMATION_UV_CHANNEL_MASK) >> NANITE_RESOURCE_FLAG_DEFORMATION_UV_CHANNEL_SHIFT
		: 0u;
}

BEGIN_SHADER_PARAMETER_STRUCT(FInitializeDeformationInputsPassParameters, )
	SHADER_PARAMETER_RDG_BUFFER_UAV(RWByteAddressBuffer, Storage)
	SHADER_PARAMETER_RDG_BUFFER_SRV(ByteAddressBuffer, Uploads)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FUploadScatterHeader>, UploadScatters)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, UploadScatterGroups)
	SHADER_PARAMETER_RDG_BUFFER_SRV(StructuredBuffer<FMorphRangeHeader>, Ranges)
	SHADER_PARAMETER_RDG_BUFFER_SRV(Buffer<uint>, RangeGroups)
END_SHADER_PARAMETER_STRUCT()

/** The vertex factories view the whole storage typed and the skinning cache views it raw, so it stays within both view sizes. */
static uint64 GetStorageReservedBytes()
{
	const uint64 ReservedBytes = uint64(FMath::Max(GSkinningDeformationInputsReservedMB, 1)) << 20;
	const uint64 MaxTypedViewBytes = UE::SkinningCache::GetMaxTypedViewElements() * sizeof(float);
	return FMath::Min3(ReservedBytes, MaxTypedViewBytes, uint64(GRHIGlobals.MaxViewSizeBytesForNonTypedBuffer));
}

FSkinningDeformationInputs::FSkinningDeformationInputs(EShaderPlatform InShaderPlatform)
	: Storage(SKINNING_CACHE_ENTRY_ALIGNMENT_BYTES, GetStorageReservedBytes(), TEXT("Skinning.DeformationInputs"))
	, ShaderPlatform(InShaderPlatform)
{
	NaniteDeformationAtlasTileSize = FMath::RoundUpToPowerOfTwo(uint32(FMath::Clamp(GNaniteDeformationAtlasTileSize, 16, 4096)));
}

FSkinningDeformationInputs::~FSkinningDeformationInputs()
{
	DEC_MEMORY_STAT_BY(STAT_SkinningDeformationInputs_Used, ReportedUsedBytes);
	DEC_MEMORY_STAT_BY(STAT_SkinningDeformationInputs_Committed, ReportedCommittedBytes);
}

void FSkinningDeformationInputs::ReleaseRange(FMorphDeltaRange& Range)
{
	DeferredReleases.AddBlock(Storage, Range.Block);
	Range = FMorphDeltaRange();
}

void FSkinningDeformationInputs::ReleasePrimitive(TUniquePtr<FPrimitive>& Primitive)
{
	ReleaseRange(Primitive->Morphs.RasterDeltas);
	ReleaseRange(Primitive->Morphs.RayTracingDeltas);

	for (const FClothPoseRange& Pose : Primitive->Cloth.Poses)
	{
		DeferredReleases.AddBlock(Storage, Pose.Block);
	}

	ReleaseNaniteDeformationTile(*Primitive);
	DeferredReleases.AddBlock(Storage, Primitive->NaniteCloth.SimMeshBlock);
	DeferredReleases.AddBlock(Storage, Primitive->NaniteCloth.Pose.Block);
	DeferredReleases.AddBlock(Storage, Primitive->NaniteCloth.RecordBlock);

	Primitive.Reset();
}

void FSkinningDeformationInputs::ReleaseNaniteDeformationTile(FPrimitive& Primitive)
{
	FNaniteDeformation& NaniteDeformation = Primitive.NaniteDeformation;
	if (NaniteDeformation.Tile != INDEX_NONE)
	{
		NaniteDeformationTiles[NaniteDeformation.Tile] = false;
		NaniteDeformation = FNaniteDeformation();
	}
}

void FSkinningDeformationInputs::RemovePrimitive(int32 PrimitiveIndex)
{
	if (!Primitives.IsValidIndex(PrimitiveIndex) || !Primitives[PrimitiveIndex])
	{
		return;
	}

	ReleasePrimitive(Primitives[PrimitiveIndex]);
}

UE::Tasks::FTask FSkinningDeformationInputs::GetGatherTask(FRDGBuilder& GraphBuilder)
{
	const FDeformationInputsUpdate* Update = GraphBuilder.Blackboard.Get<FDeformationInputsUpdate>();
	return Update ? Update->Packet->GatherTask : UE::Tasks::FTask();
}

UE::DeformationInputs::FUpdatePacket& FSkinningDeformationInputs::CreateUpdate(FRDGBuilder& GraphBuilder)
{
	check(!GraphBuilder.Blackboard.Get<FDeformationInputsUpdate>());

	UE::DeformationInputs::FUpdatePacket& Packet = *GraphBuilder.AllocObject<UE::DeformationInputs::FUpdatePacket>();
	GraphBuilder.Blackboard.Create<FDeformationInputsUpdate>(FDeformationInputsUpdate{ .Packet = &Packet });
	return Packet;
}

void FSkinningDeformationInputs::AddUpdate(UE::DeformationInputs::FUpdatePacket& Packet, const FSkeletalMeshObject& MeshObject, int32 PrimitiveIndex, FSkeletalMeshObject::FDeformationInputs&& Inputs) const
{
	using namespace UE::DeformationInputs;

	check(MeshObject.SkinningSceneExtensionPrivateData.HasSceneDeformationInputs());

	FMeshObjectUpdate Update;
	Update.Inputs = MoveTemp(Inputs);

	const int32 LODIndex = Update.Inputs.LODIndex;
	const FSkeletalMeshRenderData& RenderData = MeshObject.GetSkeletalMeshRenderData();
	if (!RenderData.LODRenderData.IsValidIndex(LODIndex))
	{
		return;
	}

	int32 RayTracingLODIndex = LODIndex;
#if RHI_RAYTRACING
	RayTracingLODIndex = MeshObject.GetRayTracingLOD();
#endif
	const bool bHasRayTracingLOD = RayTracingLODIndex != LODIndex && RenderData.LODRenderData.IsValidIndex(RayTracingLODIndex);

	Update.RenderData = &RenderData;
	Update.PrimitiveIndex = PrimitiveIndex;
	Update.RayTracingLODIndex = bHasRayTracingLOD ? RayTracingLODIndex : INDEX_NONE;
	Update.bIsNanite = MeshObject.IsNaniteMesh();
	// Only required raster-cache LODs stay guaranteed on the cache; demotable or ray-tracing LODs can skin without recomputing tangents.
	Update.bCanSkipRasterRecomputedTangentsOnGPU =
		MeshObject.SkinningSceneExtensionPrivateData.GetDynamicMeshBoundsIndex(LODIndex) != INDEX_NONE
		&& UE::SkinningCache::IsRequired(ShaderPlatform);

	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	const FPrimitive* KeptPrimitive = (Primitive && Primitive->RenderData == &RenderData) ? Primitive : nullptr;
	const bool bHasRasterRange = KeptPrimitive && IsAllocatedForLOD(KeptPrimitive->Morphs.RasterDeltas, LODIndex);
	const bool bHasRayTracingRange = KeptPrimitive && IsAllocatedForLOD(KeptPrimitive->Morphs.RayTracingDeltas, RayTracingLODIndex);

	// GPU accumulations keep a range while the LOD has morphs. CPU blends start one when morph targets get weighted
	// and keep it for the LOD, so unweighting writes zero deltas like the GPU path.
	// Nanite cloth meshes only provide cloth. Other Nanite meshes provide morph targets when r.Nanite.Skinning.MorphTargets is on, for their render data LOD.
	const bool bIsNaniteCloth = !Update.Inputs.NaniteClothSimMeshes.IsEmpty();
	if (!bIsNaniteCloth)
	{
		const bool bHasWeightedMorphTargets = HasWeightedMorphTargets(Update.Inputs);
		const bool bShouldBlendMorphsOnCPU = Update.Inputs.bShouldBlendMorphsOnCPU;
		const bool bHasRasterMorphs = bShouldBlendMorphsOnCPU
			? (bHasWeightedMorphTargets || bHasRasterRange)
			: (HasMorphs(RenderData.LODRenderData[LODIndex]) || !Update.Inputs.ExternalMorphs.IsEmpty());
		const bool bHasRayTracingMorphs = bHasRayTracingLOD && (bShouldBlendMorphsOnCPU
			? (bHasWeightedMorphTargets || bHasRayTracingRange)
			: HasMorphs(RenderData.LODRenderData[RayTracingLODIndex]));

		if (bHasRasterMorphs)
		{
			Update.Deformations |= EDeformation::RasterMorphs;
		}

		if (bHasRayTracingMorphs)
		{
			Update.Deformations |= EDeformation::RayTracingMorphs;
		}
	}

	if (Update.Inputs.ClothSimulData)
	{
		Update.Deformations |= EDeformation::Cloth;
	}

	// Without inputs the update only releases the primitive's ranges.
	if (Update.Deformations == EDeformation::None && !Primitive)
	{
		return;
	}

	// A range writes its content when it is new or the weights changed; the gather allocates the ranges this does not find.
	{
		const bool bHasChangedMorphTargets = Update.Inputs.bHasChangedMorphTargets;

		Update.Writes = Update.Deformations & EDeformation::Cloth;

		if (EnumHasAnyFlags(Update.Deformations, EDeformation::RasterMorphs) && (bHasChangedMorphTargets || !bHasRasterRange))
		{
			Update.Writes |= EDeformation::RasterMorphs;
		}

		if (EnumHasAnyFlags(Update.Deformations, EDeformation::RayTracingMorphs) && (bHasChangedMorphTargets || !bHasRayTracingRange))
		{
			Update.Writes |= EDeformation::RayTracingMorphs;
		}
	}

	// Morphs blended on the CPU are uploaded like cloth poses.
	{
		const bool bWritesMorphs = EnumHasAnyFlags(Update.Writes, EDeformation::Morphs);
		const bool bWritesCloth = EnumHasAnyFlags(Update.Writes, EDeformation::Cloth);
		const bool bShouldBlendMorphsOnCPU = Update.Inputs.bShouldBlendMorphsOnCPU;

		Packet.bHasMorphAccumulations |= bWritesMorphs && !bShouldBlendMorphsOnCPU;
		Packet.bHasUploads |= bWritesCloth || (bWritesMorphs && bShouldBlendMorphsOnCPU);
	}

	Packet.Updates.Add(MoveTemp(Update));
}

void FSkinningDeformationInputs::SetGatherTask(UE::DeformationInputs::FUpdatePacket& Packet, const UE::Tasks::FTask& GatherTask)
{
	Packet.GatherTask = GatherTask;
}

void FSkinningDeformationInputs::Gather(UE::DeformationInputs::FUpdatePacket& Packet)
{
	using namespace UE::DeformationInputs;

	TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::GatherDeformationInputs);

	DeferredReleases.ReleaseBlocks();

	struct FAccumulateBucket
	{
		TArray<UE::HLSL::FMorphAccumulateHeader, SceneRenderingAllocator> Accumulates;
		const FMorphTargetVertexInfoBuffers* MorphBuffers = nullptr;
		uint32 NumGroups = 0;
		bool bSkipRecomputedTangentsOnGPU = false;
	};

	const bool bIsSkinningCacheRecomputingTangents = UE::SkinningCache::RecomputeTangents::SelectMode(
		UE::SkinningCache::RecomputeTangents::ReadConfig().Mode,
		UE::SkinningCache::IsRecomputeTangentsAvailable(ShaderPlatform)) != UE::SkinningCache::RecomputeTangents::EMode::Off;

	TArray<FAccumulateBucket, SceneRenderingAllocator> AccumulateBuckets;

	Packet.MorphRanges.Reserve(2 * Packet.Updates.Num());

	const auto AddAccumulation = [&Packet, &AccumulateBuckets, bIsSkinningCacheRecomputingTangents](
		const FMorphDeltaRange& Range,
		TConstArrayView<FMorphContribution> Contributions,
		bool bIsSkinningCacheEligible)
	{
		const bool bSkipRecomputedTangentsOnGPU = bIsSkinningCacheRecomputingTangents && bIsSkinningCacheEligible;
		const FMorphScale MorphScale = ComputeMorphScale(Contributions);
		const uint32 Offset = GetCurrentByteOffset(Range) / sizeof(float);
		const uint32 RangeIndex = uint32(Packet.MorphRanges.Num());

		Packet.MorphRanges.Add(
		{
			  .Offset = Offset
			, .NumVertices = Range.NumVertices
			, .FirstGroup = uint32(Packet.MorphRangeGroups.Num())
			, .Scale = MorphScale.Scale
			, .InvScale = MorphScale.InvScale
		});

		AppendGroups(Packet.MorphRangeGroups, RangeIndex, FMath::DivideAndRoundUp(Range.NumVertices, ThreadGroupSize));

		for (const FMorphContribution& Contribution : Contributions)
		{
			const FMorphTargetVertexInfoBuffers& MorphBuffers = *Contribution.MorphBuffers;

			if (!Contribution.bIsActive || !MorphBuffers.IsRHIInitialized() || !MorphBuffers.MorphDataSRV)
			{
				continue;
			}

			FAccumulateBucket* Bucket = AccumulateBuckets.FindByPredicate([&MorphBuffers, bSkipRecomputedTangentsOnGPU](const FAccumulateBucket& Candidate)
			{
				return Candidate.MorphBuffers == &MorphBuffers && Candidate.bSkipRecomputedTangentsOnGPU == bSkipRecomputedTangentsOnGPU;
			});

			if (!Bucket)
			{
				Bucket = &AccumulateBuckets.Add_GetRef({ .MorphBuffers = &MorphBuffers, .bSkipRecomputedTangentsOnGPU = bSkipRecomputedTangentsOnGPU });
			}

			const uint32 NumWeightedMorphs = FMath::Min(uint32(Contribution.Weights.Num()), MorphBuffers.GetNumMorphs());

			for (uint32 MorphIndex = 0; MorphIndex < NumWeightedMorphs; ++MorphIndex)
			{
				const float Weight = Contribution.Weights[MorphIndex];
				const uint32 NumBatches = MorphBuffers.GetNumBatches(MorphIndex);

				if (Weight == 0.0f || NumBatches == 0)
				{
					continue;
				}

				Bucket->Accumulates.Add(
				{
					  .RangeIndex = RangeIndex
					, .BatchStart = MorphBuffers.GetBatchStartOffset(MorphIndex)
					, .FirstGroup = Bucket->NumGroups
					, .Weight = Weight
				});

				Bucket->NumGroups += NumBatches;
			}
		}
	};

	const auto AllocateRange = [this](FMorphDeltaRange& Range, int32 LODIndex, uint32 NumVertices, uint32 NumRangeHalves)
	{
		if (IsAllocatedForLOD(Range, LODIndex))
		{
			return;
		}

		ReleaseRange(Range);

		const uint64 NumHalfBytes = Align(uint64(NumVertices) * NumMorphDeltaFloats * sizeof(float), uint64(Storage.GetAlignment()));
		const uint64 NumBytes = NumHalfBytes * NumRangeHalves;
		if (NumBytes > MAX_uint32)
		{
			return;
		}

		Range.Block = Storage.AllocateBlock(uint32(NumBytes));
		Range.NumHalfBytes = NumHalfBytes;
		Range.NumVertices = NumVertices;
		Range.LODIndex = LODIndex;
	};

	// Primitives beyond the atlas' largest size get no tile: their Nanite vertices stay unmorphed.
	const auto AllocateNaniteDeformationTile = [this]()
	{
		const uint32 MaxTilesPerAxis = FMath::Min(NANITE_DEFORMATION_ATLAS_MAX_TILES_PER_AXIS, 1u << FMath::FloorLog2(GetMax2DTextureDimension() / NaniteDeformationAtlasTileSize));
		const int32 MaxTiles = int32(MaxTilesPerAxis * MaxTilesPerAxis);

		int32 Tile = NaniteDeformationTiles.FindAndSetFirstZeroBit();
		if (Tile == INDEX_NONE && NaniteDeformationTiles.Num() < MaxTiles)
		{
			Tile = NaniteDeformationTiles.Add(true);
		}

		return Tile;
	};

	// Returns the floats to fill, valid until the next upload.
	const auto AddUpload = [&Packet](uint32 DestinationOffset, uint32 NumFloats)
	{
		const uint32 SourceOffset = uint32(Packet.Uploads.Num());
		const uint32 ScatterIndex = uint32(Packet.UploadScatters.Num());

		Packet.UploadScatters.Add(
		{
			  .DestinationOffset = DestinationOffset
			, .SourceOffset = SourceOffset
			, .NumFloats = NumFloats
			, .FirstGroup = uint32(Packet.UploadScatterGroups.Num())
		});

		AppendGroups(Packet.UploadScatterGroups, ScatterIndex, FMath::DivideAndRoundUp(NumFloats, ThreadGroupSize));

		Packet.Uploads.AddUninitialized(NumFloats);
		return MakeArrayView(&Packet.Uploads[SourceOffset], int32(NumFloats));
	};

	const auto WriteMorphDeltas = [&AddAccumulation, &AddUpload](
		const FMorphDeltaRange& Range,
		const FSkeletalMeshLODRenderData& RangeLODData,
		const FMeshObjectUpdate& Update,
		TConstArrayView<FMorphContribution> Contributions,
		bool bIsSkinningCacheEligible)
	{
		const FSkeletalMeshObject::FDeformationInputs& Inputs = Update.Inputs;
		if (!Inputs.bShouldBlendMorphsOnCPU)
		{
			AddAccumulation(Range, Contributions, bIsSkinningCacheEligible);
			return;
		}

		const FMorphTargetWeightMap NoMorphTargets;
		const FMorphTargetWeightMap& ActiveMorphTargets = Inputs.ActiveMorphTargets ? *Inputs.ActiveMorphTargets : NoMorphTargets;
		const TArrayView<float> Deltas = AddUpload(GetCurrentByteOffset(Range) / sizeof(float), Range.NumVertices * NumMorphDeltaFloats);
		BlendMorphTargetDeltas(RangeLODData, ActiveMorphTargets, Inputs.MorphTargetWeights, Deltas);
	};

	// Nanite cloth: the simulation meshes of all clothing assets, written once in the Nanite cloth build's triangle index space, one pose in
	// local space for all of them, and the record Nanite shaders read them through. Clothing assets without a pose render skinned, and all of
	// them when none has one.
	const auto GatherNaniteCloth = [this, &Packet, &AddUpload](FPrimitive& Primitive, const FSkeletalMeshObject::FDeformationInputs& Inputs, bool bHasCloth)
	{
		FCloth& Cloth = Primitive.Cloth;
		FNaniteCloth& NaniteCloth = Primitive.NaniteCloth;

		Cloth.SectionPoses.Reset();
		Cloth.WorldScale = Inputs.ClothWorldScale;
		Cloth.BlendWeight = Inputs.ClothBlendWeight;

		const TConstArrayView<FNaniteClothSimMesh> SimMeshes = Inputs.NaniteClothSimMeshes;
		const int32 NumAssets = FMath::Min(SimMeshes.Num(), int32(NANITE_CLOTH_MAX_ASSETS));
		const FVector3f WorldScaleAbs = Inputs.ClothWorldScale.GetAbs();

		uint32 NumVertices = 0;
		uint32 NumIndices = 0;
		for (int32 Asset = 0; Asset < NumAssets; ++Asset)
		{
			const FNaniteClothSimMesh& SimMesh = SimMeshes[Asset];
			if (SimMesh.IsValid())
			{
				NumVertices = FMath::Max(NumVertices, SimMesh.FirstVertex + uint32(SimMesh.RestPositions.Num()));
				NumIndices += uint32(SimMesh.Indices.Num());
			}
		}

		// The pose of each clothing asset simulating, rebuilt from a coarser simulation LOD's when it doesn't simulate its finest one, which the
		// Nanite cloth data maps onto (FClothSimulData::LODIndex is the skeletal mesh LOD)
		TArray<FClothSimulData, TInlineAllocator<2>> UpsampledPoses;
		UpsampledPoses.SetNum(NumAssets);
		TArray<const FClothSimulData*, TInlineAllocator<4>> AssetPoses;
		AssetPoses.Init(nullptr, NumAssets);
		bool bAnyPose = false;

		for (int32 Asset = 0; bHasCloth && NumVertices <= NANITE_CLOTH_MAX_VERTICES && Asset < NumAssets; ++Asset)
		{
			const FNaniteClothSimMesh& SimMesh = SimMeshes[Asset];
			const FClothSimulData* SimulData = Inputs.ClothSimulData->Find(Asset);
			if (!SimMesh.IsValid() || SimMesh.bDisabled || !SimulData)
			{
				continue;
			}

			const int32 NumLODSteps = SimMesh.MeshLODNumSteps.IsValidIndex(SimulData->LODIndex) ? SimMesh.MeshLODNumSteps[SimulData->LODIndex] : INDEX_NONE;
			const FClothSimulData* PoseData = NumLODSteps == 0 ? SimulData : nullptr;
			if (NumLODSteps > 0 && UpsampleNaniteClothPose(SimMesh, NumLODSteps, *SimulData, WorldScaleAbs, UpsampledPoses[Asset]))
			{
				PoseData = &UpsampledPoses[Asset];
				Packet.NumNaniteClothUpsampledPoses++;
			}

			const int32 NumAssetVertices = SimMesh.RestPositions.Num();
			if (PoseData && PoseData->Positions.Num() == NumAssetVertices && PoseData->Normals.Num() == NumAssetVertices)
			{
				AssetPoses[Asset] = PoseData;
				bAnyPose = true;
			}
		}

		if (!bAnyPose)
		{
			DeferredReleases.AddBlock(Storage, NaniteCloth.Pose.Block);
			DeferredReleases.AddBlock(Storage, NaniteCloth.RecordBlock);
			NaniteCloth.Pose = FClothPoseRange();
			NaniteCloth.RecordBlock = {};
			NaniteCloth.PoseAssets.Reset();
			return;
		}

		// The simulation meshes, written once: triangle indices in the Nanite cloth build's triangle order with the flags of NANITE_CLOTH_RECORD_*,
		// then the rest pose
		if (!NaniteCloth.SimMeshBlock.IsValid() || NaniteCloth.NumVertices != NumVertices || NaniteCloth.NumIndices != NumIndices)
		{
			DeferredReleases.AddBlock(Storage, NaniteCloth.SimMeshBlock);
			NaniteCloth.SimMeshBlock = {};

			const uint32 NumIndexBytes = Align(NumIndices * sizeof(uint32), Storage.GetAlignment());
			const uint32 NumRestPoseBytes = NumVertices * NumClothPoseFloats * sizeof(float);
			const UE::SkinningCache::FBlock Block = Storage.AllocateBlock(NumIndexBytes + NumRestPoseBytes);
			if (!Block.IsValid())
			{
				return;
			}

			NaniteCloth.SimMeshBlock = Block;
			NaniteCloth.IndexOffset = Block.Offset;
			NaniteCloth.RestPoseOffset = Block.Offset + NumIndexBytes;
			NaniteCloth.NumVertices = NumVertices;
			NaniteCloth.NumIndices = NumIndices;

			// AddUpload grows the upload array: each view is only valid until the next call
			uint32* Indices = reinterpret_cast<uint32*>(AddUpload(NaniteCloth.IndexOffset / sizeof(float), NumIndices).GetData());
			for (int32 Asset = 0; Asset < NumAssets; ++Asset)
			{
				const FNaniteClothSimMesh& SimMesh = SimMeshes[Asset];
				if (!SimMesh.IsValid())
				{
					continue;
				}

				for (int32 Index = 0; Index < SimMesh.Indices.Num(); ++Index)
				{
					const uint32 VertexIndex = SimMesh.Indices[Index];
					const bool bFixed = SimMesh.FixedVertices.IsValidIndex(VertexIndex) && SimMesh.FixedVertices[VertexIndex];
					uint32 Packed = (SimMesh.FirstVertex + VertexIndex) | (bFixed ? NANITE_CLOTH_FIXED_VERTEX_BIT : 0u);
					if ((Index % 3) == 0)
					{
						Packed |= uint32(Asset) << NANITE_CLOTH_ASSET_SHIFT;
					}
					else if ((Index % 3) == 1 && SimMesh.bSmoothTransition)
					{
						Packed |= NANITE_CLOTH_SMOOTH_TRANSITION_BIT;
					}
					*Indices++ = Packed;
				}
			}

			float* RestPose = AddUpload(NaniteCloth.RestPoseOffset / sizeof(float), NumVertices * NumClothPoseFloats).GetData();
			FMemory::Memzero(RestPose, NumVertices * NumClothPoseFloats * sizeof(float));
			for (int32 Asset = 0; Asset < NumAssets; ++Asset)
			{
				const FNaniteClothSimMesh& SimMesh = SimMeshes[Asset];
				if (!SimMesh.IsValid())
				{
					continue;
				}

				float* Destination = RestPose + SimMesh.FirstVertex * NumClothPoseFloats;
				for (int32 VertexIndex = 0; VertexIndex < SimMesh.RestPositions.Num(); ++VertexIndex)
				{
					const FVector3f& Position = SimMesh.RestPositions[VertexIndex];
					const FVector3f& Normal = SimMesh.RestNormals[VertexIndex];
					Destination[0] = Position.X;
					Destination[1] = Position.Y;
					Destination[2] = Position.Z;
					Destination[3] = Normal.X;
					Destination[4] = Normal.Y;
					Destination[5] = Normal.Z;
					Destination += NumClothPoseFloats;
				}
			}
		}

		// The pose, two halves (current and previous)
		FClothPoseRange& Pose = NaniteCloth.Pose;
		if (!Pose.Block.IsValid() || Pose.NumSimulatedVertices != NumVertices)
		{
			DeferredReleases.AddBlock(Storage, Pose.Block);
			Pose = FClothPoseRange();
			Pose.NumHalfBytes = Align(NumVertices * NumClothPoseFloats * sizeof(float), Storage.GetAlignment());
			Pose.NumSimulatedVertices = NumVertices;
			Pose.Block = Storage.AllocateBlock(NumClothPoseHalves * Pose.NumHalfBytes);
			NaniteCloth.PoseAssets.Reset();
		}

		if (!Pose.Block.IsValid())
		{
			// Out of storage: don't hold on to the simulation meshes either
			DeferredReleases.AddBlock(Storage, NaniteCloth.RecordBlock);
			NaniteCloth.RecordBlock = {};
			DeferredReleases.AddBlock(Storage, NaniteCloth.SimMeshBlock);
			NaniteCloth.SimMeshBlock = {};
			return;
		}

		const bool bWritesContent = true;
		AdvanceRangeHistory(Pose.History, NumClothPoseHalves, Inputs.FrameNumber, bWritesContent);

		const uint32 CurrentOffset = GetCurrentByteOffset(Pose);
		const uint32 PreviousOffset = GetPreviousByteOffset(Pose);

		// Positions in local space, and offset directions: the simulation normals scaled by the world scale (like the mapping's offsets) and
		// transformed to local space, so the shaders evaluate P = sum(b (X + d N)) directly in local space
		TBitArray<> PoseAssets(false, NumAssets);
		FBox3f Bounds(ForceInit);
		float OffsetScale = 0.0f;
		for (int32 Asset = 0; Asset < NumAssets; ++Asset)
		{
			const FClothSimulData* PoseData = AssetPoses[Asset];
			if (!PoseData)
			{
				continue;
			}

			const FNaniteClothSimMesh& SimMesh = SimMeshes[Asset];
			const FMatrix44f ClothToLocal = FMatrix44f(PoseData->ComponentRelativeTransform.ToMatrixWithScale());
			const FVector3f AxisScale = ClothToLocal.GetScaleVector(0.0f) * WorldScaleAbs;
			OffsetScale = FMath::Max(OffsetScale, AxisScale.GetMax());

			const int32 NumAssetVertices = SimMesh.RestPositions.Num();
			const uint32 NumFloats = uint32(NumAssetVertices) * NumClothPoseFloats;
			const uint32 FirstUpload = uint32(Packet.Uploads.Num());
			float* Destination = AddUpload((CurrentOffset / sizeof(float)) + SimMesh.FirstVertex * NumClothPoseFloats, NumFloats).GetData();

			for (int32 VertexIndex = 0; VertexIndex < NumAssetVertices; ++VertexIndex)
			{
				const FVector3f Position = ClothToLocal.TransformPosition(PoseData->Positions[VertexIndex]);
				const FVector3f Normal = ClothToLocal.TransformVector(PoseData->Normals[VertexIndex] * WorldScaleAbs);
				Destination[0] = Position.X;
				Destination[1] = Position.Y;
				Destination[2] = Position.Z;
				Destination[3] = Normal.X;
				Destination[4] = Normal.Y;
				Destination[5] = Normal.Z;
				Destination += NumClothPoseFloats;
				Bounds += Position;
			}

			// The previous half has no pose of an asset that didn't simulate last update: it starts from this one
			const bool bHadPose = NaniteCloth.PoseAssets.IsValidIndex(Asset) && NaniteCloth.PoseAssets[Asset];
			if (PreviousOffset != CurrentOffset && !bHadPose)
			{
				// AddUpload grows the upload array: copy from it by index
				float* Previous = AddUpload((PreviousOffset / sizeof(float)) + SimMesh.FirstVertex * NumClothPoseFloats, NumFloats).GetData();
				FMemory::Memcpy(Previous, &Packet.Uploads[FirstUpload], NumFloats * sizeof(float));
			}

			PoseAssets[Asset] = true;
			Packet.NumNaniteClothUploadBytes += NumFloats * sizeof(float);
		}
		NaniteCloth.PoseAssets = MoveTemp(PoseAssets);

		// The record
		if (!NaniteCloth.RecordBlock.IsValid())
		{
			NaniteCloth.RecordBlock = Storage.AllocateBlock(NANITE_CLOTH_RECORD_BYTES);
			if (!NaniteCloth.RecordBlock.IsValid())
			{
				return;
			}
		}

		uint32 Record[NANITE_CLOTH_RECORD_BYTES / sizeof(uint32)] = {};
		static_assert(NANITE_CLOTH_RECORD_BYTES == 20 * sizeof(uint32) && NANITE_CLOTH_MAX_ASSETS < 128, "Nanite cloth record layout mismatch");

		Record[0] = FMath::AsUInt(FMath::Clamp(Inputs.ClothBlendWeight, 0.0f, 1.0f));
		Record[1] = GNaniteClothEvaluate ? CurrentOffset : NANITE_CLOTH_NO_POSE;	// No pose: cloth clusters render skinned
		Record[2] = PreviousOffset;
		Record[3] = NaniteCloth.IndexOffset;
		Record[4] = NaniteCloth.RestPoseOffset;
		// The previous pose is only the previous frame's on the frame it is written, which shaders compare with Scene.Skinning.FrameNumber:
		// the render thread's counter, not the game thread frame the inputs were made on
		Record[5] = GFrameCounterRenderThread;
		Record[7] = FMath::AsUInt(OffsetScale);
		Record[8] = FMath::AsUInt(Bounds.Min.X);
		Record[9] = FMath::AsUInt(Bounds.Min.Y);
		Record[10] = FMath::AsUInt(Bounds.Min.Z);
		Record[12] = FMath::AsUInt(Bounds.Max.X);
		Record[13] = FMath::AsUInt(Bounds.Max.Y);
		Record[14] = FMath::AsUInt(Bounds.Max.Z);
		for (TConstSetBitIterator<> It(NaniteCloth.PoseAssets); It; ++It)
		{
			Record[16 + (It.GetIndex() >> 5)] |= 1u << (It.GetIndex() & 31);
		}

		float* Destination = AddUpload(NaniteCloth.RecordBlock.Offset / sizeof(float), UE_ARRAY_COUNT(Record)).GetData();
		FMemory::Memcpy(Destination, Record, sizeof(Record));

		Packet.NumNaniteClothPrimitives++;
		Packet.NumNaniteClothUploadBytes += NANITE_CLOTH_RECORD_BYTES;
	};

	const uint32 NumRasterMorphHalves = IsMobilePlatform(ShaderPlatform) ? 1 : 2;
	for (const FMeshObjectUpdate& Update : Packet.Updates)
	{
		const FSkeletalMeshObject::FDeformationInputs& Inputs = Update.Inputs;
		const FSkeletalMeshRenderData& RenderData = *Update.RenderData;
		const FSkeletalMeshLODRenderData& LODData = RenderData.LODRenderData[Inputs.LODIndex];
		const int32 RayTracingLODIndex = Update.RayTracingLODIndex;
		const bool bHasRayTracingLOD = RayTracingLODIndex != INDEX_NONE;
		const bool bHasInputs = Update.Deformations != EDeformation::None;
		const bool bHasMorphs = EnumHasAnyFlags(Update.Deformations, EDeformation::Morphs);
		const bool bHasRasterMorphs = EnumHasAnyFlags(Update.Deformations, EDeformation::RasterMorphs);
		const bool bHasRayTracingMorphs = EnumHasAnyFlags(Update.Deformations, EDeformation::RayTracingMorphs);
		const bool bHasCloth = EnumHasAnyFlags(Update.Deformations, EDeformation::Cloth);

		Primitives.SetNum(FMath::Max(Primitives.Num(), Update.PrimitiveIndex + 1));
		TUniquePtr<FPrimitive>& PrimitivePtr = Primitives[Update.PrimitiveIndex];

		const bool bReplacesPrimitive = PrimitivePtr && (!bHasInputs || PrimitivePtr->RenderData != &RenderData);
		if (bReplacesPrimitive)
		{
			ReleasePrimitive(PrimitivePtr);
		}

		if (!bHasInputs)
		{
			continue;
		}

		if (!PrimitivePtr)
		{
			PrimitivePtr = MakeUnique<FPrimitive>();
			PrimitivePtr->RenderData = &RenderData;
		}

		FPrimitive& Primitive = *PrimitivePtr;

		if (!bHasRasterMorphs)
		{
			ReleaseRange(Primitive.Morphs.RasterDeltas);
			ReleaseNaniteDeformationTile(Primitive);
		}

		if (!bHasRayTracingMorphs)
		{
			ReleaseRange(Primitive.Morphs.RayTracingDeltas);
		}

		if (bHasMorphs && (Inputs.bHasChangedMorphTargets || Primitive.Morphs.TargetWeights.IsEmpty()))
		{
			Primitive.Morphs.TargetWeights = TArray<float>(Inputs.MorphTargetWeights.GetData(), Inputs.MorphTargetWeights.Num());
			Primitive.Morphs.ExternalMorphs.Reset();

			for (const FSkeletalMeshObject::FDeformationInputs::FExternalMorphs& External : Inputs.ExternalMorphs)
			{
				Primitive.Morphs.ExternalMorphs.Add(
				{
					  .MorphSet = External.MorphSet
					, .Weights = TArray<float>(External.Weights.GetData(), External.Weights.Num())
					, .bIsActive = External.bIsActive
				});
			}
		}

		// Raster LOD morphs: asset and external morphs.
		if (bHasRasterMorphs)
		{
			const bool bWritesRange = EnumHasAnyFlags(Update.Writes, EDeformation::RasterMorphs);
			FMorphDeltaRange& Range = Primitive.Morphs.RasterDeltas;
			const uint32 NumVertices = LODData.GetNumVertices();
			AllocateRange(Range, Inputs.LODIndex, NumVertices, NumRasterMorphHalves);

			if (Range.Block.IsValid())
			{
				AdvanceRangeHistory(Range.History, NumRasterMorphHalves, Inputs.FrameNumber, bWritesRange);

				if (bWritesRange)
				{
					TArray<FMorphContribution, TInlineAllocator<4>> Contributions;
					Contributions.Add({ .MorphBuffers = &LODData.MorphTargetVertexInfoBuffers, .Weights = Primitive.Morphs.TargetWeights });

					for (const FExternalMorphs& External : Primitive.Morphs.ExternalMorphs)
					{
						Contributions.Add({ .MorphBuffers = &External.MorphSet->MorphBuffers, .Weights = External.Weights, .bIsActive = External.bIsActive });
					}

					WriteMorphDeltas(Range, LODData, Update, Contributions, Update.bCanSkipRasterRecomputedTangentsOnGPU);

					// A tile is several megabytes: a mesh that has morph targets and none with a weight goes without
					const bool bHasWeightedMorphs = Algo::AnyOf(Contributions, [](const FMorphContribution& Contribution)
					{
						return Contribution.bIsActive && Algo::AnyOf(Contribution.Weights, [](float Weight) { return Weight != 0.0f; });
					});

					if (Update.bIsNanite && !bHasWeightedMorphs)
					{
						ReleaseNaniteDeformationTile(Primitive);
					}
					else if (Update.bIsNanite)
					{
						FNaniteDeformation& NaniteDeformation = Primitive.NaniteDeformation;
						if (NaniteDeformation.Tile == INDEX_NONE)
						{
							NaniteDeformation.Tile = AllocateNaniteDeformationTile();
						}

						if (NaniteDeformation.Tile != INDEX_NONE)
						{
							NaniteDeformation.MaxDelta = ComputeMaxMorphPositionDelta(Contributions);
							NaniteDeformation.bHasPrevious = Range.History.bHasPrevious && !Inputs.bDuplicatesCurrentToPrevious;
							NaniteDeformation.UpdateFrameNumber = GFrameCounterRenderThread;
							Packet.NaniteDeformationUpdates.Add(Update.PrimitiveIndex);
						}
					}
				}
			}
			else
			{
				ReleaseNaniteDeformationTile(Primitive);
			}
		}

		// Ray tracing LOD morphs with a bias: asset morphs only (external sets belong to the raster LOD), current half only.
		if (bHasRayTracingMorphs)
		{
			const bool bWritesRange = EnumHasAnyFlags(Update.Writes, EDeformation::RayTracingMorphs);
			const FSkeletalMeshLODRenderData& RayTracingLODData = RenderData.LODRenderData[RayTracingLODIndex];
			FMorphDeltaRange& Range = Primitive.Morphs.RayTracingDeltas;
			const uint32 NumVertices = RayTracingLODData.GetNumVertices();
			const uint32 NumRayTracingHalves = 1;
			AllocateRange(Range, RayTracingLODIndex, NumVertices, NumRayTracingHalves);

			if (Range.Block.IsValid() && bWritesRange)
			{
				Range.History.bHasContent = true;

				const FMorphContribution Contributions[] = { { .MorphBuffers = &RayTracingLODData.MorphTargetVertexInfoBuffers, .Weights = Primitive.Morphs.TargetWeights } };
				// Ray-tracing-only cache entries do not run the tangent-recompute gather pass, so keep their morph tangents.
				WriteMorphDeltas(Range, RayTracingLODData, Update, Contributions, false);
			}
		}

		if (!Inputs.NaniteClothSimMeshes.IsEmpty())
		{
			GatherNaniteCloth(Primitive, Inputs, bHasCloth);
		}
		// Cloth: one pose range per simulated cloth asset (sections and LODs share it), uploaded on every update that simulated.
		else
		{
			Primitive.Cloth.SectionPoses.Init(INDEX_NONE, LODData.RenderSections.Num());
			Primitive.Cloth.WorldScale = Inputs.ClothWorldScale;
			Primitive.Cloth.BlendWeight = Inputs.ClothBlendWeight;

			TBitArray<SceneRenderingBitArrayAllocator> UsedPoses(false, Primitive.Cloth.Poses.Num());

			TArray<int32, TInlineAllocator<2>> ClothLODIndices = { Inputs.LODIndex };
			if (bHasRayTracingLOD)
			{
				ClothLODIndices.Add(RayTracingLODIndex);
			}

			for (const int32 ClothLODIndex : ClothLODIndices)
			{
				const bool bIsRasterLOD = ClothLODIndex == Inputs.LODIndex;
				const TArray<FSkelMeshRenderSection>& ClothSections = RenderData.LODRenderData[ClothLODIndex].RenderSections;

				for (int32 SectionIndex = 0; bHasCloth && SectionIndex < ClothSections.Num(); ++SectionIndex)
				{
					const FSkelMeshRenderSection& Section = ClothSections[SectionIndex];
					const FClothSimulData* SimulData = Section.HasClothingData() ? Inputs.ClothSimulData->Find(Section.CorrespondClothAssetIndex) : nullptr;
					const int32 ClothLODBias = SimulData ? ClothLODIndex - SimulData->LODIndex : INDEX_NONE;
					const bool bHasMapping = SimulData
						&& SimulData->LODIndex != INDEX_NONE
						&& ClothLODBias >= 0
						&& Section.ClothMappingDataLODs.IsValidIndex(ClothLODBias)
						&& !Section.ClothMappingDataLODs[ClothLODBias].IsEmpty()
						&& !SimulData->Positions.IsEmpty()
						&& SimulData->Positions.Num() == SimulData->Normals.Num();
					if (!bHasMapping)
					{
						continue;
					}

					const bool bLinksSectionPose = LinksClothSectionPose(bIsRasterLOD, ClothLODBias);

					int32 PoseIndex = Primitive.Cloth.Poses.IndexOfByPredicate([&Section](const FClothPoseRange& Pose)
					{
						return Pose.ClothAssetIndex == Section.CorrespondClothAssetIndex;
					});
					if (PoseIndex != INDEX_NONE && UsedPoses[PoseIndex])
					{
						if (bLinksSectionPose)
						{
							Primitive.Cloth.SectionPoses[SectionIndex] = PoseIndex;
						}
						continue;
					}

					if (PoseIndex == INDEX_NONE)
					{
						PoseIndex = Primitive.Cloth.Poses.Add({ .ClothAssetIndex = Section.CorrespondClothAssetIndex });
						UsedPoses.Add(false);
					}

					FClothPoseRange& Pose = Primitive.Cloth.Poses[PoseIndex];
					const uint32 NumSimulatedVertices = uint32(SimulData->Positions.Num());

					if (!Pose.Block.IsValid() || Pose.NumSimulatedVertices != NumSimulatedVertices)
					{
						DeferredReleases.AddBlock(Storage, Pose.Block);
						Pose.NumHalfBytes = Align(NumSimulatedVertices * NumClothPoseFloats * sizeof(float), Storage.GetAlignment());
						Pose.NumSimulatedVertices = NumSimulatedVertices;
						Pose.Block = Storage.AllocateBlock(NumClothPoseHalves * Pose.NumHalfBytes);
						Pose.History = FRangeHistory();
					}
					else if (Pose.SimulationLODIndex != SimulData->LODIndex)
					{
						// Another simulation LOD's pose isn't this one's previous pose, even with as many simulated vertices.
						Pose.History = FRangeHistory();
					}

					if (!Pose.Block.IsValid())
					{
						continue;
					}

					const bool bWritesContent = true;
					AdvanceRangeHistory(Pose.History, NumClothPoseHalves, Inputs.FrameNumber, bWritesContent);

					const FMatrix44f ClothToLocal = FMatrix44f(SimulData->ComponentRelativeTransform.ToMatrixWithScale());
					Pose.PreviousClothToLocal = Pose.History.bHasPrevious ? Pose.ClothToLocal : ClothToLocal;
					Pose.ClothToLocal = ClothToLocal;
					Pose.SimulationLODIndex = SimulData->LODIndex;

					const uint32 NumFloats = NumSimulatedVertices * NumClothPoseFloats;
					float* Destination = AddUpload(GetCurrentByteOffset(Pose) / sizeof(float), NumFloats).GetData();

					for (uint32 VertexIndex = 0; VertexIndex < NumSimulatedVertices; ++VertexIndex)
					{
						const FVector3f& Position = SimulData->Positions[VertexIndex];
						const FVector3f& Normal = SimulData->Normals[VertexIndex];
						Destination[0] = Position.X;
						Destination[1] = Position.Y;
						Destination[2] = Position.Z;
						Destination[3] = Normal.X;
						Destination[4] = Normal.Y;
						Destination[5] = Normal.Z;
						Destination += NumClothPoseFloats;
					}

					UsedPoses[PoseIndex] = true;

					if (bLinksSectionPose)
					{
						Primitive.Cloth.SectionPoses[SectionIndex] = PoseIndex;
					}
				}
			}

			// Poses of assets that did not simulate this update are released; their sections skin without cloth.
			for (int32 PoseIndex = Primitive.Cloth.Poses.Num() - 1; PoseIndex >= 0; --PoseIndex)
			{
				if (UsedPoses[PoseIndex])
				{
					continue;
				}

				DeferredReleases.AddBlock(Storage, Primitive.Cloth.Poses[PoseIndex].Block);
				Primitive.Cloth.Poses.RemoveAt(PoseIndex);

				for (int32& SectionPose : Primitive.Cloth.SectionPoses)
				{
					SectionPose = (SectionPose > PoseIndex) ? SectionPose - 1 : SectionPose;
				}
			}
		}
	}

	// Stats
	{
		const uint64 UsedBytes = Storage.GetUsedBytes();

		DEC_MEMORY_STAT_BY(STAT_SkinningDeformationInputs_Used, ReportedUsedBytes);
		INC_MEMORY_STAT_BY(STAT_SkinningDeformationInputs_Used, UsedBytes);
		ReportedUsedBytes = UsedBytes;

		CSV_CUSTOM_STAT(SkinningRasterCache, DeformationInputsUsedMB, float(double(UsedBytes) / (1024.0 * 1024.0)), ECsvCustomStatOp::Set);
	}

	// One accumulate dispatch per morph data buffer, across every range it contributes to.
	{
		uint32 NumAccumulateGroups = 0;
		for (const FAccumulateBucket& Bucket : AccumulateBuckets)
		{
			NumAccumulateGroups += Bucket.NumGroups;
		}

		Packet.MorphAccumulateGroups.Reserve(NumAccumulateGroups);

		for (FAccumulateBucket& Bucket : AccumulateBuckets)
		{
			if (Bucket.Accumulates.IsEmpty())
			{
				continue;
			}

			Packet.MorphAccumulateDispatches.Add(
			{
				  .MorphData = Bucket.MorphBuffers->MorphDataSRV
				, .Precision = FVector2f(Bucket.MorphBuffers->GetPositionPrecision(), Bucket.MorphBuffers->GetTangentZPrecision())
				, .FirstGroup = uint32(Packet.MorphAccumulateGroups.Num())
				, .NumGroups = Bucket.NumGroups
				, .SkipRecomputedTangentsOnGPU = Bucket.bSkipRecomputedTangentsOnGPU ? 1u : 0u
			});

			const uint32 FirstAccumulate = uint32(Packet.MorphAccumulates.Num());
			const int32 NumBucketAccumulates = Bucket.Accumulates.Num();
			for (int32 Index = 0; Index < NumBucketAccumulates; ++Index)
			{
				const uint32 EndGroup = Index + 1 < NumBucketAccumulates ? Bucket.Accumulates[Index + 1].FirstGroup : Bucket.NumGroups;
				AppendGroups(Packet.MorphAccumulateGroups, FirstAccumulate + Index, EndGroup - Bucket.Accumulates[Index].FirstGroup);
			}

			if (Packet.MorphAccumulates.IsEmpty())
			{
				Packet.MorphAccumulates = MoveTemp(Bucket.Accumulates);
			}
			else
			{
				Packet.MorphAccumulates.Append(Bucket.Accumulates);
			}
		}
	}

	// The passes were added for the recorded work only.
	check(Packet.bHasMorphAccumulations || Packet.MorphRanges.IsEmpty());
	check(Packet.bHasUploads || Packet.UploadScatters.IsEmpty());
}

FGPUSkinSceneDeformationInputs FSkinningDeformationInputs::GetVertexFactoryInputs(int32 PrimitiveIndex, TArray<FGPUSkinSceneClothPose>& OutClothPoses) const
{
	using namespace UE::DeformationInputs;

	OutClothPoses.Reset();

	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	if (Primitive && ClothPoseView)
	{
		OutClothPoses.SetNum(Primitive->Cloth.SectionPoses.Num());

		for (int32 SectionIndex = 0; SectionIndex < Primitive->Cloth.SectionPoses.Num(); ++SectionIndex)
		{
			const int32 PoseIndex = Primitive->Cloth.SectionPoses[SectionIndex];
			if (PoseIndex == INDEX_NONE)
			{
				continue;
			}

			const FClothPoseRange& Pose = Primitive->Cloth.Poses[PoseIndex];
			constexpr uint32 BytesPerFloat2 = 2 * sizeof(float);

			OutClothPoses[SectionIndex] =
			{
				  .View = ClothPoseView
				, .ClothToLocal = Pose.ClothToLocal
				, .PreviousClothToLocal = Pose.PreviousClothToLocal
				, .WorldScale = Primitive->Cloth.WorldScale
				, .BlendWeight = Primitive->Cloth.BlendWeight
				, .CurrentOffset = GetCurrentByteOffset(Pose) / BytesPerFloat2
				, .PreviousOffset = GetPreviousByteOffset(Pose) / BytesPerFloat2
			};
		}
	}

	return { .MorphDeltas = GetMorphDeltas(PrimitiveIndex), .ClothPoses = OutClothPoses };
}

FGPUSkinSceneMorphDeltas FSkinningDeformationInputs::GetMorphDeltas(int32 PrimitiveIndex) const
{
	using namespace UE::DeformationInputs;

	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	if (!MorphDeltaView || !Primitive || !HasContent(Primitive->Morphs.RasterDeltas))
	{
		return {};
	}

	const FMorphDeltaRange& Range = Primitive->Morphs.RasterDeltas;

	return
	{
		  .View = MorphDeltaView
		, .CurrentOffset = GetCurrentByteOffset(Range) / sizeof(float)
		, .PreviousOffset = GetPreviousByteOffset(Range) / sizeof(float)
		, .UpdatedFrameNumber = Range.History.UpdatedFrameNumber
	};
}

UE::DeformationInputs::FMorphDeltaOffsets FSkinningDeformationInputs::FindMorphDeltaOffsets(int32 PrimitiveIndex, int32 LODIndex) const
{
	using namespace UE::DeformationInputs;

	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	if (!Primitive)
	{
		return {};
	}

	for (const FMorphDeltaRange* Range : { &Primitive->Morphs.RasterDeltas, &Primitive->Morphs.RayTracingDeltas })
	{
		if (HasContent(*Range) && Range->LODIndex == LODIndex)
		{
			return
			{
				  .Current = GetCurrentByteOffset(*Range) / uint32(sizeof(float))
				, .Previous = GetPreviousByteOffset(*Range) / uint32(sizeof(float))
			};
		}
	}

	return {};
}

uint32 FSkinningDeformationInputs::GetNaniteClothRecordOffset(int32 PrimitiveIndex) const
{
	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	return (Primitive && Primitive->NaniteCloth.RecordBlock.IsValid()) ? Primitive->NaniteCloth.RecordBlock.Offset : uint32(INDEX_NONE);
}

uint32 FSkinningDeformationInputs::GetNaniteDeformationTile(
	int32 PrimitiveIndex,
	float& OutMaxDelta,
	bool& bOutHasPrevious,
	uint32& OutUVChannel) const
{
	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	if (!Primitive || Primitive->NaniteDeformation.Tile == INDEX_NONE)
	{
		OutMaxDelta = 0.0f;
		bOutHasPrevious = false;
		return uint32(INDEX_NONE);
	}

	const uint32 Tile = uint32(Primitive->NaniteDeformation.Tile);
	OutMaxDelta = Primitive->NaniteDeformation.MaxDelta;
	// The previous atlas only holds the deltas of the frame before in the frame the tile was drawn
	bOutHasPrevious = Primitive->NaniteDeformation.bHasPrevious && Primitive->NaniteDeformation.UpdateFrameNumber == GFrameCounterRenderThread;
	OutUVChannel = GetNaniteDeformationUVChannel(*Primitive->RenderData);
	return FMath::ReverseMortonCode2(Tile) | (FMath::ReverseMortonCode2(Tile >> 1) << 8);
}

UE::DeformationInputs::FNaniteDeformationAtlas FSkinningDeformationInputs::RegisterNaniteDeformationAtlas(FRDGBuilder& GraphBuilder) const
{
	if (!NaniteDeformationAtlas)
	{
		return {};
	}

	return
	{
		  .Positions = GraphBuilder.RegisterExternalTexture(NaniteDeformationAtlas)
		, .Normals = GraphBuilder.RegisterExternalTexture(NaniteDeformationNormalAtlas)
		, .PreviousPositions = GraphBuilder.RegisterExternalTexture(NaniteDeformationPreviousAtlas)
		, .Curvature = GraphBuilder.RegisterExternalTexture(NaniteDeformationCurvature)
		, .TileSize = NaniteDeformationAtlasTileSize
		, .LODErrorScale = FMath::Max(GNaniteDeformationLODErrorScale, 0.0f)
	};
}

UE::DeformationInputs::FClothSections FSkinningDeformationInputs::AppendClothSections(int32 PrimitiveIndex, int32 LODIndex, TArray<UE::HLSL::FClothSectionHeader, SceneRenderingAllocator>& OutSections) const
{
	using namespace UE::DeformationInputs;

	FClothSections ClothSections;
	const FPrimitive* Primitive = Primitives.IsValidIndex(PrimitiveIndex) ? Primitives[PrimitiveIndex].Get() : nullptr;
	if (!Primitive || !UE::SkeletalRender::Settings::IsClothEnabled(ShaderPlatform) || !Primitive->RenderData->LODRenderData.IsValidIndex(LODIndex))
	{
		return ClothSections;
	}

	const FSkeletalMeshLODRenderData& LODData = Primitive->RenderData->LODRenderData[LODIndex];
	const TArray<FClothBufferIndexMapping>& ClothIndexMappings = LODData.ClothVertexBuffer.GetClothIndexMapping();
	const uint32 FirstSection = uint32(OutSections.Num());

	for (const FSkelMeshRenderSection& Section : LODData.RenderSections)
	{
		if (!Section.HasClothingData() || Section.ClothMappingDataLODs.IsEmpty() || Section.NumVertices == 0)
		{
			continue;
		}

		UE::HLSL::FClothSectionHeader& Header = OutSections.AddZeroed_GetRef();
		Header.FirstVertex = Section.BaseVertexIndex;
		Header.NumVertices = Section.NumVertices;

		const FClothPoseRange* Pose = Primitive->Cloth.Poses.FindByPredicate([&Section](const FClothPoseRange& Candidate)
		{
			return Candidate.ClothAssetIndex == Section.CorrespondClothAssetIndex;
		});
		const FClothBufferIndexMapping* IndexMapping = ClothIndexMappings.FindByPredicate([&Section](const FClothBufferIndexMapping& Candidate)
		{
			return Candidate.BaseVertexIndex == Section.BaseVertexIndex;
		});
		const int32 ClothLODBias = Pose ? LODIndex - Pose->SimulationLODIndex : INDEX_NONE;
		const bool bHasMapping = Pose
			&& IndexMapping
			&& HasContent(*Pose)
			&& ClothLODBias >= 0
			&& Section.ClothMappingDataLODs.IsValidIndex(ClothLODBias)
			&& !Section.ClothMappingDataLODs[ClothLODBias].IsEmpty();
		if (!bHasMapping)
		{
			continue;
		}

		constexpr uint32 BytesPerFloat2 = 2 * sizeof(float);
		Header.ClothToLocal = Pose->ClothToLocal;
		Header.PreviousClothToLocal = Pose->PreviousClothToLocal;
		Header.WorldScale = Primitive->Cloth.WorldScale;
		Header.BlendWeight = Primitive->Cloth.BlendWeight;
		Header.MappingOffset = IndexMapping->MappingOffset + IndexMapping->LODBiasStride * uint32(ClothLODBias);
		Header.PoseOffset = GetCurrentByteOffset(*Pose) / BytesPerFloat2;
		Header.PreviousPoseOffset = GetPreviousByteOffset(*Pose) / BytesPerFloat2;
		Header.NumInfluences = uint32(Section.ClothMappingDataLODs[0].Num()) / Section.NumVertices;
		Header.bHasPose = 1;
		ClothSections.bHasPoses = true;
	}

	const uint32 NumSections = uint32(OutSections.Num()) - FirstSection;
	check(NumSections <= SKINNING_CACHE_MAX_CLOTH_SECTIONS_PER_ENTRY && FirstSection < (1u << (32 - SKINNING_CACHE_CLOTH_SECTION_COUNT_BITS)));
	ClothSections.Packed = NumSections > 0 ? UE::HLSL::PackSkinningCacheClothSections(FirstSection, NumSections) : 0;
	check(!ClothSections.bHasPoses || ClothSections.HasSections());
	return ClothSections;
}

bool FSkinningDeformationInputs::AddPasses(FRDGBuilder& GraphBuilder)
{
	using namespace UE::DeformationInputs;

	const FDeformationInputsUpdate* Update = GraphBuilder.Blackboard.Get<FDeformationInputsUpdate>();
	if (!Update)
	{
		return false;
	}

	FUpdatePacket& Packet = *Update->Packet;

	TRACE_CPUPROFILER_EVENT_SCOPE(Skinning::AddDeformationInputPasses);
	RDG_EVENT_SCOPE_STAT(GraphBuilder, SkinningDeformationInputs, "SkinningDeformationInputs");

#if !UE_BUILD_SHIPPING
	CompleteReadbacks();
#endif

	Packet.GatherTask.Wait();

	const bool bHasStorage = Storage.GetBuffer() != nullptr || Storage.GetAllocatedBytesEnd() != 0;
	if (!bHasStorage)
	{
#if !UE_BUILD_SHIPPING
		if (!ReadbackRequests.IsEmpty())
		{
			ReadBackInputs(GraphBuilder, nullptr);
		}
#endif
		return false;
	}

	Storage.Update(GraphBuilder);

	// Stats
	{
		const uint64 CommittedBytes = Storage.GetCommittedBytes();

		DEC_MEMORY_STAT_BY(STAT_SkinningDeformationInputs_Committed, ReportedCommittedBytes);
		INC_MEMORY_STAT_BY(STAT_SkinningDeformationInputs_Committed, CommittedBytes);
		ReportedCommittedBytes = CommittedBytes;

		CSV_CUSTOM_STAT(SkinningRasterCache, DeformationInputsCommittedMB, float(double(CommittedBytes) / (1024.0 * 1024.0)), ECsvCustomStatOp::Set);
		CSV_CUSTOM_STAT(NaniteCloth, Primitives, int32(Packet.NumNaniteClothPrimitives), ECsvCustomStatOp::Set);
		CSV_CUSTOM_STAT(NaniteCloth, UploadKB, float(double(Packet.NumNaniteClothUploadBytes) / 1024.0), ECsvCustomStatOp::Set);
		CSV_CUSTOM_STAT(NaniteCloth, UpsampledPoses, int32(Packet.NumNaniteClothUpsampledPoses), ECsvCustomStatOp::Set);
	}

	FRDGBufferRef StorageBuffer = Storage.Register(GraphBuilder);
	check(StorageBuffer);

	const bool bViewChanged = ViewBuffer != Storage.GetBuffer();
	if (bViewChanged)
	{
		ViewBuffer = Storage.GetBuffer();
		MorphDeltaView = GraphBuilder.RHICmdList.CreateShaderResourceView(ViewBuffer, FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Typed).SetFormat(PF_R32_FLOAT));
		ClothPoseView = GraphBuilder.RHICmdList.CreateShaderResourceView(ViewBuffer, FRHIViewDesc::CreateBufferSRV().SetType(FRHIViewDesc::EBufferType::Typed).SetFormat(PF_G32R32F));
	}

	if (Packet.bHasUploads || Packet.bHasMorphAccumulations)
	{
		FRDGBufferRef RangeBuffer = UE::SkinningCache::CreateDeferredStructuredUploadBuffer(GraphBuilder, TEXT("Skinning.MorphRanges"), Packet.MorphRanges);
		FRDGBufferRef RangeGroupBuffer = UE::SkinningCache::CreateDeferredUploadBuffer(GraphBuilder, TEXT("Skinning.MorphRangeGroups"), Packet.MorphRangeGroups);

		FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIShaderPlatform);

		// Uploads and morph clears write disjoint ranges, so the dispatches overlap.
		{
			const FRDGBufferDesc UploadDesc = FRDGBufferDesc::CreateByteAddressUploadDesc(sizeof(float));
			FRDGBufferRef UploadBuffer = UE::SkinningCache::CreateDeferredUploadBuffer(GraphBuilder, UploadDesc, TEXT("Skinning.DeformationInputUploads"), Packet.Uploads);
			FRDGBufferRef ScatterBuffer = UE::SkinningCache::CreateDeferredStructuredUploadBuffer(GraphBuilder, TEXT("Skinning.DeformationInputUploadScatters"), Packet.UploadScatters);
			FRDGBufferRef ScatterGroupBuffer = UE::SkinningCache::CreateDeferredUploadBuffer(GraphBuilder, TEXT("Skinning.DeformationInputUploadScatterGroups"), Packet.UploadScatterGroups);

			FInitializeDeformationInputsPassParameters* PassParameters = GraphBuilder.AllocParameters<FInitializeDeformationInputsPassParameters>();
			PassParameters->Storage = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(StorageBuffer));
			PassParameters->Uploads = GraphBuilder.CreateSRV(UploadBuffer);
			PassParameters->UploadScatters = GraphBuilder.CreateSRV(ScatterBuffer);
			PassParameters->UploadScatterGroups = GraphBuilder.CreateSRV(ScatterGroupBuffer, PF_R32_UINT);
			PassParameters->Ranges = GraphBuilder.CreateSRV(RangeBuffer);
			PassParameters->RangeGroups = GraphBuilder.CreateSRV(RangeGroupBuffer, PF_R32_UINT);

			// Platforms blending morphs on the CPU have no accumulation shaders.
			TShaderRef<FScatterUploadsCS> ScatterShader;
			TShaderRef<FClearMorphDeltasCS> ClearShader;

			if (Packet.bHasUploads)
			{
				ScatterShader = TShaderMapRef<FScatterUploadsCS>(ShaderMap);
			}

			if (Packet.bHasMorphAccumulations)
			{
				ClearShader = TShaderMapRef<FClearMorphDeltasCS>(ShaderMap);
			}

			GraphBuilder.AddPass(
				RDG_EVENT_NAME("InitializeDeformationInputs"),
				PassParameters,
				ERDGPassFlags::Compute,
				[PassParameters, ScatterShader, ClearShader, &Packet](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
			{
				const uint32 NumScatterGroups = uint32(Packet.UploadScatterGroups.Num());
				const uint32 NumRangeGroups = uint32(Packet.MorphRangeGroups.Num());

				if (NumScatterGroups > 0)
				{
					RHI_BREADCRUMB_EVENT(RHICmdList, "ScatterUploads");

					FScatterUploadsCS::FParameters Parameters;
					Parameters.Destination = PassParameters->Storage;
					Parameters.Uploads = PassParameters->Uploads;
					Parameters.Scatters = PassParameters->UploadScatters;
					Parameters.ScatterGroups = PassParameters->UploadScatterGroups;
					Parameters.NumScatterGroups = NumScatterGroups;
					FComputeShaderUtils::Dispatch(RHICmdList, ScatterShader, Parameters, FComputeShaderUtils::GetGroupCountWrapped(int32(NumScatterGroups)));
				}

				if (NumRangeGroups > 0)
				{
					RHI_BREADCRUMB_EVENT(RHICmdList, "ClearMorphDeltas");

					FClearMorphDeltasCS::FParameters Parameters;
					Parameters.MorphDeltas = PassParameters->Storage;
					Parameters.Ranges = PassParameters->Ranges;
					Parameters.RangeGroups = PassParameters->RangeGroups;
					Parameters.NumRangeGroups = NumRangeGroups;
					FComputeShaderUtils::Dispatch(RHICmdList, ClearShader, Parameters, FComputeShaderUtils::GetGroupCountWrapped(int32(NumRangeGroups)));
				}
			});
		}

		if (Packet.bHasMorphAccumulations)
		{
			FRDGBufferRef AccumulateBuffer = UE::SkinningCache::CreateDeferredStructuredUploadBuffer(GraphBuilder, TEXT("Skinning.MorphAccumulates"), Packet.MorphAccumulates);
			FRDGBufferRef AccumulateGroupBuffer = UE::SkinningCache::CreateDeferredUploadBuffer(GraphBuilder, TEXT("Skinning.MorphAccumulateGroups"), Packet.MorphAccumulateGroups);

			// Accumulation
			{
				FAccumulateMorphDeltasPassParameters* PassParameters = GraphBuilder.AllocParameters<FAccumulateMorphDeltasPassParameters>();
				PassParameters->MorphDeltas = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(StorageBuffer), ERDGUnorderedAccessViewFlags::SkipBarrier);
				PassParameters->Ranges = GraphBuilder.CreateSRV(RangeBuffer);
				PassParameters->Accumulates = GraphBuilder.CreateSRV(AccumulateBuffer);
				PassParameters->AccumulateGroups = GraphBuilder.CreateSRV(AccumulateGroupBuffer, PF_R32_UINT);

				TShaderMapRef<FAccumulateMorphDeltasCS> ComputeShader(ShaderMap);

				GraphBuilder.AddPass(
					RDG_EVENT_NAME("AccumulateMorphDeltas"),
					PassParameters,
					ERDGPassFlags::Compute,
					[PassParameters, ComputeShader, &Packet](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
				{
					FAccumulateMorphDeltasCS::FParameters Parameters;
					Parameters.MorphDeltas = PassParameters->MorphDeltas->GetRHI();
					Parameters.Ranges = PassParameters->Ranges->GetRHI();
					Parameters.Accumulates = PassParameters->Accumulates->GetRHI();
					Parameters.AccumulateGroups = PassParameters->AccumulateGroups->GetRHI();

					for (const FMorphAccumulateDispatch& Dispatch : Packet.MorphAccumulateDispatches)
					{
						Parameters.MorphData = Dispatch.MorphData;
						Parameters.Precision = Dispatch.Precision;
						Parameters.FirstAccumulateGroup = Dispatch.FirstGroup;
						Parameters.NumAccumulateGroups = Dispatch.NumGroups;
						Parameters.SkipRecomputedTangentsOnGPU = Dispatch.SkipRecomputedTangentsOnGPU;
						FComputeShaderUtils::Dispatch(RHICmdList, ComputeShader, Parameters, FComputeShaderUtils::GetGroupCountWrapped(Dispatch.NumGroups));
					}
				});
			}

			// Normalization
			{
				FNormalizeMorphDeltasCS::FParameters* Parameters = GraphBuilder.AllocParameters<FNormalizeMorphDeltasCS::FParameters>();
				Parameters->MorphDeltas = GraphBuilder.CreateUAV(FRDGBufferUAVDesc(StorageBuffer));
				Parameters->Ranges = GraphBuilder.CreateSRV(RangeBuffer);
				Parameters->RangeGroups = GraphBuilder.CreateSRV(RangeGroupBuffer, PF_R32_UINT);

				TShaderMapRef<FNormalizeMorphDeltasCS> ComputeShader(ShaderMap);

				FComputeShaderUtils::AddPass(
					GraphBuilder,
					RDG_EVENT_NAME("NormalizeMorphDeltas"),
					ComputeShader,
					Parameters,
					[Parameters, &Packet]()
				{
					Parameters->NumRangeGroups = uint32(Packet.MorphRangeGroups.Num());
					return FComputeShaderUtils::GetGroupCountWrapped(int32(Parameters->NumRangeGroups));
				});
			}
		}
	}

	if (!Packet.NaniteDeformationUpdates.IsEmpty())
	{
		AddNaniteDeformationAtlasPass(GraphBuilder, StorageBuffer, Packet.NaniteDeformationUpdates);
	}
	else if (NaniteDeformationAtlas && NaniteDeformationTiles.Find(true) == INDEX_NONE)
	{
		// The atlas only grows while tiles are in use: without any it is given back
		NaniteDeformationTiles.Reset();
		NaniteDeformationAtlas.SafeRelease();
		NaniteDeformationNormalAtlas.SafeRelease();
		NaniteDeformationPreviousAtlas.SafeRelease();
		NaniteDeformationCurvature.SafeRelease();
	}

#if !UE_BUILD_SHIPPING
	if (!ReadbackRequests.IsEmpty())
	{
		ReadBackInputs(GraphBuilder, StorageBuffer);
	}
#endif

	return bViewChanged;
}

void FSkinningDeformationInputs::AddNaniteDeformationAtlasPass(FRDGBuilder& GraphBuilder, FRDGBufferRef StorageBuffer, TConstArrayView<int32> UpdatedPrimitives)
{
	using namespace UE::DeformationInputs;

	// Tiles are placed in Morton order: the first 2^N tiles fill a rectangle of 2^ceil(N/2) by 2^floor(N/2) tiles.
	const uint32 NumTilesLog2 = FMath::CeilLogTwo(uint32(NaniteDeformationTiles.FindLast(true) + 1));
	const FIntPoint Extent = FIntPoint(1 << ((NumTilesLog2 + 1) / 2), 1 << (NumTilesLog2 / 2)) * int32(NaniteDeformationAtlasTileSize);

	const bool bCreatesAtlas = !NaniteDeformationAtlas
		|| NaniteDeformationAtlas->GetDesc().Extent.X < Extent.X
		|| NaniteDeformationAtlas->GetDesc().Extent.Y < Extent.Y;

	FRDGTextureRef AtlasTexture = nullptr;
	FRDGTextureRef NormalAtlasTexture = nullptr;
	FRDGTextureRef PreviousAtlasTexture = nullptr;
	FRDGTextureRef CurvatureTexture = nullptr;
	if (bCreatesAtlas)
	{
		const FRDGTextureDesc Desc = FRDGTextureDesc::Create2D(Extent, PF_FloatRGBA, FClearValueBinding::Transparent, TexCreate_ShaderResource | TexCreate_RenderTargetable);
		AtlasTexture = GraphBuilder.CreateTexture(Desc, TEXT("Skinning.NaniteDeformationAtlas"));
		NormalAtlasTexture = GraphBuilder.CreateTexture(Desc, TEXT("Skinning.NaniteDeformationNormalAtlas"));
		NaniteDeformationAtlas = GraphBuilder.ConvertToExternalTexture(AtlasTexture);
		PreviousAtlasTexture = GraphBuilder.CreateTexture(Desc, TEXT("Skinning.NaniteDeformationPreviousAtlas"));
		NaniteDeformationNormalAtlas = GraphBuilder.ConvertToExternalTexture(NormalAtlasTexture);
		NaniteDeformationPreviousAtlas = GraphBuilder.ConvertToExternalTexture(PreviousAtlasTexture);

		// Mips down to one texel per tile
		const uint32 CurvatureTileSize = NaniteDeformationAtlasTileSize >> NANITE_DEFORMATION_CURVATURE_DOWNSAMPLE_LOG2;
		const FRDGTextureDesc CurvatureDesc = FRDGTextureDesc::Create2D(
			Extent / (1 << NANITE_DEFORMATION_CURVATURE_DOWNSAMPLE_LOG2),
			PF_R32_FLOAT,
			FClearValueBinding::Black,
			TexCreate_ShaderResource | TexCreate_UAV,
			uint8(FMath::FloorLog2(CurvatureTileSize) + 1));
		CurvatureTexture = GraphBuilder.CreateTexture(CurvatureDesc, TEXT("Skinning.NaniteDeformationCurvature"));
		NaniteDeformationCurvature = GraphBuilder.ConvertToExternalTexture(CurvatureTexture);
	}
	else
	{
		AtlasTexture = GraphBuilder.RegisterExternalTexture(NaniteDeformationAtlas);
		NormalAtlasTexture = GraphBuilder.RegisterExternalTexture(NaniteDeformationNormalAtlas);
		PreviousAtlasTexture = GraphBuilder.RegisterExternalTexture(NaniteDeformationPreviousAtlas);
		CurvatureTexture = GraphBuilder.RegisterExternalTexture(NaniteDeformationCurvature);
	}

	TArray<FNaniteDeformationSplat, SceneRenderingAllocator>& Splats = *GraphBuilder.AllocObject<TArray<FNaniteDeformationSplat, SceneRenderingAllocator>>();

	const auto AddSplat = [this, &Splats](const FPrimitive& Primitive)
	{
		const FMorphDeltaRange& Range = Primitive.Morphs.RasterDeltas;
		if (Primitive.NaniteDeformation.Tile == INDEX_NONE || !HasContent(Range))
		{
			return;
		}

		const uint32 Tile = uint32(Primitive.NaniteDeformation.Tile);

		FNaniteDeformationSplat& Splat = Splats.AddDefaulted_GetRef();
		Splat.TileMin = FIntPoint(FMath::ReverseMortonCode2(Tile), FMath::ReverseMortonCode2(Tile >> 1)) * int32(NaniteDeformationAtlasTileSize);
		Splat.MorphDeltaOffset = GetCurrentByteOffset(Range);
		Splat.PreviousMorphDeltaOffset = GetPreviousByteOffset(Range);

		// Without the LOD's buffers the tile is only cleared.
		const FSkeletalMeshLODRenderData& LODData = Primitive.RenderData->LODRenderData[Range.LODIndex];
		const FRawStaticIndexBuffer16or32Interface* IndexBuffer = LODData.MultiSizeIndexContainer.GetIndexBuffer();
		const FStaticMeshVertexBuffer& VertexBuffer = LODData.StaticVertexBuffers.StaticMeshVertexBuffer;
		const uint32 UVChannel = GetNaniteDeformationUVChannel(*Primitive.RenderData);
		const bool bHasUVChannel = VertexBuffer.GetNumTexCoords() > UVChannel && VertexBuffer.GetTexCoordsSRV();
		FRHIShaderResourceView* RestPositions = LODData.StaticVertexBuffers.PositionVertexBuffer.GetSRV();
		if (IndexBuffer && IndexBuffer->IndexBufferRHI && bHasUVChannel && RestPositions)
		{
			Splat.RestPositions = RestPositions;
			Splat.IndexBuffer = IndexBuffer->IndexBufferRHI;
			Splat.TexCoords = VertexBuffer.GetTexCoordsSRV();
			Splat.NumTexCoords = VertexBuffer.GetNumTexCoords();
			Splat.UVChannel = UVChannel;
			Splat.NumVertices = Range.NumVertices;
			Splat.NumTriangles = uint32(IndexBuffer->Num()) / 3;
		}
	};

	// A new atlas has no content: every primitive with a tile draws again.
	if (bCreatesAtlas)
	{
		for (const TUniquePtr<FPrimitive>& Primitive : Primitives)
		{
			if (Primitive)
			{
				AddSplat(*Primitive);
			}
		}
	}
	else
	{
		for (const int32 PrimitiveIndex : UpdatedPrimitives)
		{
			if (Primitives.IsValidIndex(PrimitiveIndex) && Primitives[PrimitiveIndex])
			{
				AddSplat(*Primitives[PrimitiveIndex]);
			}
		}
	}

	FGlobalShaderMap* ShaderMap = GetGlobalShaderMap(GMaxRHIShaderPlatform);
	TShaderMapRef<FNaniteDeformationSplatVS> VertexShader(ShaderMap);
	TShaderMapRef<FNaniteDeformationSplatPS> PixelShader(ShaderMap);

	FNaniteDeformationAtlasPassParameters* PassParameters = GraphBuilder.AllocParameters<FNaniteDeformationAtlasPassParameters>();
	PassParameters->MorphDeltas = GraphBuilder.CreateSRV(StorageBuffer);
	const ERenderTargetLoadAction LoadAction = bCreatesAtlas ? ERenderTargetLoadAction::EClear : ERenderTargetLoadAction::ELoad;
	PassParameters->RenderTargets[0] = FRenderTargetBinding(AtlasTexture, LoadAction);
	PassParameters->RenderTargets[1] = FRenderTargetBinding(NormalAtlasTexture, LoadAction);
	PassParameters->RenderTargets[2] = FRenderTargetBinding(PreviousAtlasTexture, LoadAction);

	const int32 TileSize = int32(NaniteDeformationAtlasTileSize);

	GraphBuilder.AddPass(
		RDG_EVENT_NAME("NaniteDeformationAtlas"),
		PassParameters,
		ERDGPassFlags::Raster,
		[PassParameters, VertexShader, PixelShader, &Splats, TileSize](FRDGAsyncTask, FRHICommandList& RHICmdList)
	{
		FGraphicsPipelineStateInitializer GraphicsPSOInit;
		RHICmdList.ApplyCachedRenderTargets(GraphicsPSOInit);
		GraphicsPSOInit.BlendState = TStaticBlendState<>::GetRHI();
		GraphicsPSOInit.RasterizerState = TStaticRasterizerState<FM_Solid, CM_None>::GetRHI();
		GraphicsPSOInit.DepthStencilState = TStaticDepthStencilState<false, CF_Always>::GetRHI();
		GraphicsPSOInit.BoundShaderState.VertexDeclarationRHI = GEmptyVertexDeclaration.VertexDeclarationRHI;
		GraphicsPSOInit.BoundShaderState.VertexShaderRHI = VertexShader.GetVertexShader();
		GraphicsPSOInit.BoundShaderState.PixelShaderRHI = PixelShader.GetPixelShader();
		GraphicsPSOInit.PrimitiveType = PT_TriangleList;

		FNaniteDeformationSplatVS::FParameters Parameters;
		Parameters.MorphDeltas = PassParameters->MorphDeltas->GetRHI();

		for (const FNaniteDeformationSplat& Splat : Splats)
		{
			// The tile's earlier content can be another mesh's.
			RHICmdList.SetViewport(float(Splat.TileMin.X), float(Splat.TileMin.Y), 0.0f, float(Splat.TileMin.X + TileSize), float(Splat.TileMin.Y + TileSize), 1.0f);
			const FLinearColor ClearColors[] = { FLinearColor::Transparent, FLinearColor::Transparent, FLinearColor::Transparent };
			DrawClearQuadMRT(RHICmdList, true, UE_ARRAY_COUNT(ClearColors), ClearColors, false, 0.0f, false, 0);

			if (!Splat.IndexBuffer)
			{
				continue;
			}

			SetGraphicsPipelineState(RHICmdList, GraphicsPSOInit, 0);

			Parameters.TexCoords = Splat.TexCoords;
			Parameters.RestPositions = Splat.RestPositions;
			Parameters.NumTexCoords = Splat.NumTexCoords;
			Parameters.UVChannel = Splat.UVChannel;
			Parameters.MorphDeltaOffset = Splat.MorphDeltaOffset;
			Parameters.PreviousMorphDeltaOffset = Splat.PreviousMorphDeltaOffset;
			SetShaderParameters(RHICmdList, VertexShader, VertexShader.GetVertexShader(), Parameters);

			RHICmdList.DrawIndexedPrimitive(Splat.IndexBuffer, 0, 0, Splat.NumVertices, 0, Splat.NumTriangles, 1);
		}
	});

	// The curvature pyramid of each drawn tile, for the error Nanite culling adds to its cluster groups
	const int32 CurvatureTileSize = TileSize >> NANITE_DEFORMATION_CURVATURE_DOWNSAMPLE_LOG2;
	for (int32 MipIndex = 0; MipIndex < int32(CurvatureTexture->Desc.NumMips); MipIndex++)
	{
		FNaniteDeformationCurvatureCS::FPermutationDomain PermutationVector;
		PermutationVector.Set<FNaniteDeformationCurvatureCS::FMip0Dim>(MipIndex == 0);
		TShaderMapRef<FNaniteDeformationCurvatureCS> ComputeShader(ShaderMap, PermutationVector);

		FNaniteDeformationCurvatureCS::FParameters* CurvatureParameters = GraphBuilder.AllocParameters<FNaniteDeformationCurvatureCS::FParameters>();
		if (MipIndex == 0)
		{
			CurvatureParameters->Atlas = AtlasTexture;
			CurvatureParameters->NormalAtlas = NormalAtlasTexture;
		}
		else
		{
			CurvatureParameters->InCurvature = GraphBuilder.CreateSRV(FRDGTextureSRVDesc::CreateForMipLevel(CurvatureTexture, MipIndex - 1));
		}
		CurvatureParameters->OutCurvature = GraphBuilder.CreateUAV(FRDGTextureUAVDesc(CurvatureTexture, MipIndex));
		CurvatureParameters->TileSize = TileSize;
		CurvatureParameters->MipTileSize = CurvatureTileSize >> MipIndex;

		GraphBuilder.AddPass(
			RDG_EVENT_NAME("NaniteDeformationCurvature (mip %d)", MipIndex),
			CurvatureParameters,
			ERDGPassFlags::Compute,
			[CurvatureParameters, ComputeShader, &Splats](FRDGAsyncTask, FRHIComputeCommandList& RHICmdList)
		{
			FNaniteDeformationCurvatureCS::FParameters Parameters = *CurvatureParameters;
			const int32 NumGroups = FMath::DivideAndRoundUp(Parameters.MipTileSize, FNaniteDeformationCurvatureCS::GroupSize);

			for (const FNaniteDeformationSplat& Splat : Splats)
			{
				Parameters.TileMin = Splat.TileMin / Parameters.TileSize * Parameters.MipTileSize;
				FComputeShaderUtils::Dispatch(RHICmdList, ComputeShader, Parameters, FIntVector(NumGroups, NumGroups, 1));
			}
		});
	}
}

void FSkinningDeformationInputs::UseExternalAccessMode(FRDGBuilder& GraphBuilder) const
{
	if (!GraphBuilder.Blackboard.Get<FDeformationInputsUpdate>())
	{
		return;
	}

	if (FRDGBufferRef StorageBuffer = Storage.Register(GraphBuilder))
	{
		GraphBuilder.UseExternalAccessMode(StorageBuffer, ERHIAccess::SRVMask, ERHIPipeline::All);
	}
}

#if !UE_BUILD_SHIPPING
void FSkinningDeformationInputs::RequestDeformationInputReadback(int32 PrimitiveIndex, bool bRayTracing, TFunction<void(UE::DeformationInputs::FReadback&&)>&& OnReadback)
{
	if (PrimitiveIndex == INDEX_NONE)
	{
		OnReadback({});
		return;
	}

	ReadbackRequests.Add({ .OnReadback = MoveTemp(OnReadback), .PrimitiveIndex = PrimitiveIndex, .bRayTracing = bRayTracing });
}

void FSkinningDeformationInputs::ReadBackInputs(FRDGBuilder& GraphBuilder, FRDGBufferRef StorageBuffer)
{
	using namespace UE::DeformationInputs;

	for (FReadbackRequest& Request : ReadbackRequests)
	{
		const FPrimitive* Primitive = Primitives.IsValidIndex(Request.PrimitiveIndex) ? Primitives[Request.PrimitiveIndex].Get() : nullptr;
		if (!Primitive)
		{
			Request.OnReadback({});
			continue;
		}

		struct FCopy
		{
			uint32 SourceOffset = 0;
			uint32 NumFloats = 0;
		};

		TArray<FCopy, TInlineAllocator<4>> Copies;
		FPendingReadback& Pending = PendingReadbacks.AddDefaulted_GetRef();
		Pending.OnReadback = MoveTemp(Request.OnReadback);
		Pending.Readback = MakeUnique<FRHIGPUBufferReadback>(TEXT("Skinning.DeformationInputReadback"));
		Pending.Result.ClothWorldScale = Primitive->Cloth.WorldScale;
		Pending.Result.ClothBlendWeight = Primitive->Cloth.BlendWeight;

		{
			const bool bReadsRayTracingRange = Request.bRayTracing && HasContent(Primitive->Morphs.RayTracingDeltas);
			const FMorphDeltaRange& Range = bReadsRayTracingRange ? Primitive->Morphs.RayTracingDeltas : Primitive->Morphs.RasterDeltas;

			if (HasContent(Range))
			{
				const uint32 NumFloats = Range.NumVertices * NumMorphDeltaFloats;

				Copies.Add({ .SourceOffset = GetCurrentByteOffset(Range) / sizeof(float), .NumFloats = NumFloats });
				Copies.Add({ .SourceOffset = GetPreviousByteOffset(Range) / sizeof(float), .NumFloats = NumFloats });
				Pending.NumMorphVertices = Range.NumVertices;
				Pending.Result.LODIndex = Range.LODIndex;
			}
		}

		for (const FClothPoseRange& Pose : Primitive->Cloth.Poses)
		{
			if (!HasContent(Pose))
			{
				continue;
			}

			UE::DeformationInputs::FClothPoseReadback& PoseReadback = Pending.Result.ClothPoses.AddDefaulted_GetRef();
			PoseReadback.ClothToLocal = Pose.ClothToLocal;
			PoseReadback.PreviousClothToLocal = Pose.PreviousClothToLocal;
			PoseReadback.ClothAssetIndex = Pose.ClothAssetIndex;
			PoseReadback.SimulationLODIndex = Pose.SimulationLODIndex;
			PoseReadback.Positions.SetNumUninitialized(Pose.NumSimulatedVertices);
			PoseReadback.Normals.SetNumUninitialized(Pose.NumSimulatedVertices);
			PoseReadback.PreviousPositions.SetNumUninitialized(Pose.NumSimulatedVertices);
			PoseReadback.PreviousNormals.SetNumUninitialized(Pose.NumSimulatedVertices);

			const uint32 NumPoseFloats = Pose.NumSimulatedVertices * NumClothPoseFloats;
			Copies.Add({ .SourceOffset = GetCurrentByteOffset(Pose) / sizeof(float), .NumFloats = NumPoseFloats });
			Copies.Add({ .SourceOffset = GetPreviousByteOffset(Pose) / sizeof(float), .NumFloats = NumPoseFloats });
		}

		uint32 NumCopyFloats = 0;
		for (const FCopy& Copy : Copies)
		{
			NumCopyFloats += Copy.NumFloats;
		}

		Pending.NumFloats = NumCopyFloats;
		if (NumCopyFloats == 0)
		{
			continue;
		}

		check(StorageBuffer);

		FRDGBufferDesc CopyBufferDesc = FRDGBufferDesc::CreateByteAddressDesc(NumCopyFloats * sizeof(float));
		CopyBufferDesc.Usage |= EBufferUsageFlags::SourceCopy;
		FRDGBufferRef CopyBuffer = GraphBuilder.CreateBuffer(CopyBufferDesc, TEXT("Skinning.DeformationInputReadbackCopy"));
		uint32 DestinationFloat = 0;

		for (const FCopy& Copy : Copies)
		{
			AddCopyBufferPass(GraphBuilder, CopyBuffer, DestinationFloat * sizeof(float), StorageBuffer, Copy.SourceOffset * sizeof(float), Copy.NumFloats * sizeof(float));
			DestinationFloat += Copy.NumFloats;
		}

		AddEnqueueCopyPass(GraphBuilder, Pending.Readback.Get(), CopyBuffer, NumCopyFloats * sizeof(float));
	}

	ReadbackRequests.Reset();
}

void FSkinningDeformationInputs::CompleteReadbacks()
{
	for (int32 PendingIndex = PendingReadbacks.Num() - 1; PendingIndex >= 0; --PendingIndex)
	{
		FPendingReadback& Pending = PendingReadbacks[PendingIndex];
		const bool bIsReady = (Pending.NumFloats == 0) || Pending.Readback->IsReady();
		if (!bIsReady)
		{
			continue;
		}

		UE::DeformationInputs::FReadback& Result = Pending.Result;

		if (Pending.NumFloats > 0)
		{
			const float* Floats = static_cast<const float*>(Pending.Readback->Lock(Pending.NumFloats * sizeof(float)));
			const uint32 NumMorphFloats = Pending.NumMorphVertices * UE::DeformationInputs::NumMorphDeltaFloats;

			Result.PositionDeltas.SetNumUninitialized(Pending.NumMorphVertices);
			Result.TangentZDeltas.SetNumUninitialized(Pending.NumMorphVertices);
			Result.PreviousPositionDeltas.SetNumUninitialized(Pending.NumMorphVertices);

			for (uint32 VertexIndex = 0; VertexIndex < Pending.NumMorphVertices; ++VertexIndex)
			{
				const float* Current = Floats + VertexIndex * UE::DeformationInputs::NumMorphDeltaFloats;
				const float* Previous = Current + NumMorphFloats;

				Result.PositionDeltas[VertexIndex] = FVector3f(Current[0], Current[1], Current[2]);
				Result.TangentZDeltas[VertexIndex] = FVector3f(Current[3], Current[4], Current[5]);
				Result.PreviousPositionDeltas[VertexIndex] = FVector3f(Previous[0], Previous[1], Previous[2]);
			}

			const float* PoseFloats = Floats + 2 * NumMorphFloats;
			for (UE::DeformationInputs::FClothPoseReadback& Pose : Result.ClothPoses)
			{
				for (int32 VertexIndex = 0; VertexIndex < Pose.Positions.Num(); ++VertexIndex)
				{
					Pose.Positions[VertexIndex] = FVector3f(PoseFloats[0], PoseFloats[1], PoseFloats[2]);
					Pose.Normals[VertexIndex] = FVector3f(PoseFloats[3], PoseFloats[4], PoseFloats[5]);
					PoseFloats += UE::DeformationInputs::NumClothPoseFloats;
				}

				for (int32 VertexIndex = 0; VertexIndex < Pose.PreviousPositions.Num(); ++VertexIndex)
				{
					Pose.PreviousPositions[VertexIndex] = FVector3f(PoseFloats[0], PoseFloats[1], PoseFloats[2]);
					Pose.PreviousNormals[VertexIndex] = FVector3f(PoseFloats[3], PoseFloats[4], PoseFloats[5]);
					PoseFloats += UE::DeformationInputs::NumClothPoseFloats;
				}
			}

			Pending.Readback->Unlock();
		}

		Pending.OnReadback(MoveTemp(Result));
		PendingReadbacks.RemoveAtSwap(PendingIndex);
	}
}
#endif
