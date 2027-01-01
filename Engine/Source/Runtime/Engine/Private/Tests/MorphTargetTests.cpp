// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/MorphTarget.h"
#include "AnimationRuntime.h"
#include "Containers/Array.h"
#include "Containers/ArrayView.h"
#include "Containers/Map.h"
#include "Containers/StaticArray.h"
#include "DataDrivenShaderPlatformInfo.h"
#include "HAL/IConsoleManager.h"
#include "HAL/UnrealMemory.h"
#include "Math/Matrix.h"
#include "Math/UnrealMathUtility.h"
#include "Math/Vector.h"
#include "Math/Vector2D.h"
#include "Math/Vector4.h"
#include "Misc/AutomationTest.h"
#include "Rendering/MorphTargetBuild.h"
#include "Rendering/MorphTargetVertexCodec.h"
#include "Rendering/MorphTargetVertexInfoBuffers.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "RenderingThread.h"
#include "RHIShaderPlatform.h"
#include "Serialization/LargeMemoryReader.h"
#include "Serialization/LargeMemoryWriter.h"
#include "SkeletalRenderGPUSkin.h"
#include "SkeletalRenderPublic.h"
#include "SkinnedMeshCPUSkinning.h"

#if WITH_EDITOR
#include "Animation/LegacyMorphTarget.h"
#include "Animation/Skeleton.h"
#include "BoneWeights.h"
#include "Engine/Engine.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "EngineUtils.h"
#include "HAL/FileManager.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "MeshDescription.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "ReferenceSkeleton.h"
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SkeletalMeshModel.h"
#include "ScopedTransactionProvider.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "Serialization/ObjectAndNameAsStringProxyArchive.h"
#include "SkeletalMeshAttributes.h"
#include "SkeletalMeshBuildData.h"
#include "SkeletalMeshEngineData.h"
#include "SkinnedAssetCompiler.h"
#include "UObject/EditorObjectVersion.h"
#include "UObject/FortniteMainBranchObjectVersion.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Linker.h"
#include "UObject/NameTypes.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"
#include "UObject/UE5SpecialProjectStreamObjectVersion.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UnrealType.h"
#endif

extern int32 GSkinCacheRecomputeTangents;

namespace UE::MorphTarget::Tests
{
	/** Decodes a single morph target's deltas directly from a GPU-packed FMorphTargetVertexInfoBuffers payload. */
	static void DecodeFromGpuMorphBuffer(
		const FMorphTargetVertexInfoBuffers& Buffers,
		uint32 MorphIndex,
		TArray<FMorphTargetDelta>& OutDeltas)
	{
		using namespace UE::MorphTargetVertexCodec;

		OutDeltas.Reset();
		const uint32 NumBatches = Buffers.GetNumBatches(MorphIndex);
		if (NumBatches == 0)
		{
			return;
		}

		const uint32 BatchStartOffset = Buffers.GetBatchStartOffset(MorphIndex);
		const uint32* MorphData = Buffers.GetData();
		const uint64 MorphDataNumDwords = Buffers.GetMorphDataSizeInBytes() / sizeof(uint32);
		const float PositionPrecision = Buffers.GetPositionPrecision();
		const float TangentZPrecision = Buffers.GetTangentZPrecision();

		TArray<FQuantizedDelta, TInlineAllocator<BatchSize>> QuantizedBatch;
		for (uint32 LocalBatchIndex = 0; LocalBatchIndex < NumBatches; ++LocalBatchIndex)
		{
			const uint32 GlobalBatchIndex = BatchStartOffset + LocalBatchIndex;
			const uint32 HeaderDwordOffset = GlobalBatchIndex * NumBatchHeaderDwords;
			check(HeaderDwordOffset + NumBatchHeaderDwords <= MorphDataNumDwords);

			FDeltaBatchHeader BatchHeader;
			ReadHeader(BatchHeader, TConstArrayView<uint32>(MorphData + HeaderDwordOffset, NumBatchHeaderDwords));

			check((BatchHeader.DataOffset % sizeof(uint32)) == 0);
			const uint32 PayloadDwordOffset = BatchHeader.DataOffset / sizeof(uint32);
			const uint32 PayloadNumDwords = CalculateBatchDwords(BatchHeader);
			check(PayloadDwordOffset + PayloadNumDwords <= MorphDataNumDwords);

			QuantizedBatch.SetNumUninitialized(static_cast<int32>(BatchHeader.NumElements), EAllowShrinking::No);
			ReadQuantizedDeltas(
				QuantizedBatch,
				BatchHeader,
				TConstArrayView<uint32>(MorphData + PayloadDwordOffset, PayloadNumDwords));

			for (uint32 ElementIndex = 0; ElementIndex < BatchHeader.NumElements; ++ElementIndex)
			{
				FMorphTargetDelta& Decoded = OutDeltas.AddDefaulted_GetRef();
				DequantizeDelta(Decoded, BatchHeader.bTangents, QuantizedBatch[ElementIndex], PositionPrecision, TangentZPrecision);
			}
		}
	}

#if WITH_EDITOR
	/** Creates a deterministic 2-LOD, 2-section transient USkeletalMesh with authored morph target attributes. */
	static USkeletalMesh* MakeTwoLodMorphedMesh()
	{
		const FName RootBoneName("Root");
		USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		{
			FReferenceSkeletonModifier Modifier(Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		FReferenceSkeleton RefSkeleton;
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
			Modifier.Add(FMeshBoneInfo(RootBoneName, RootBoneName.ToString(), INDEX_NONE), FTransform::Identity);
		}

		const FName SlotNames[2] = { FName("Section0"), FName("Section1") };
		TArray<FSkeletalMaterial> Materials;
		Materials.Emplace(nullptr, SlotNames[0], SlotNames[0]);
		Materials.Emplace(nullptr, SlotNames[1], SlotNames[1]);

		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient | RF_Transactional);
		Mesh->PreEditChange(nullptr);
		Mesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);
		Mesh->SetRefSkeleton(RefSkeleton);
		Mesh->CalculateInvRefMatrices();
		Mesh->SetMaterials(MoveTemp(Materials));

		const FName SmileMorphName("Smile");
		const FName BlinkMorphName("Blink");

		for (int32 LODIndex = 0; LODIndex < 2; ++LODIndex)
		{
			FMeshDescription MeshDescription;
			FSkeletalMeshAttributes Attributes(MeshDescription);
			Attributes.Register();

			const FBoneID BoneID = Attributes.CreateBone();
			Attributes.GetBoneNames().Set(BoneID, RootBoneName);
			Attributes.GetBoneParentIndices().Set(BoneID, INDEX_NONE);
			Attributes.GetBonePoses().Set(BoneID, FTransform::Identity);

			Attributes.RegisterMorphTargetAttribute(SmileMorphName, true);
			if (LODIndex == 0)
			{
				Attributes.RegisterMorphTargetAttribute(BlinkMorphName, false);
			}

			TVertexAttributesRef<FVector3f> Positions = Attributes.GetVertexPositions();
			TVertexAttributesRef<FVector3f> SmilePositionDelta = Attributes.GetVertexMorphPositionDelta(SmileMorphName);
			TVertexInstanceAttributesRef<FVector3f> SmileNormalDelta = Attributes.GetVertexInstanceMorphNormalDelta(SmileMorphName);
			TVertexInstanceAttributesRef<FVector2f> UVs = Attributes.GetVertexInstanceUVs();
			TVertexInstanceAttributesRef<FVector3f> Normals = Attributes.GetVertexInstanceNormals();
			TVertexInstanceAttributesRef<FVector3f> Tangents = Attributes.GetVertexInstanceTangents();
			TVertexInstanceAttributesRef<float> BinormalSigns = Attributes.GetVertexInstanceBinormalSigns();

			const FVector2f Corners[] =
			{
				FVector2f(0.0f, 0.0f),
				FVector2f(1.0f, 0.0f),
				FVector2f(0.0f, 1.0f),
				FVector2f(1.0f, 1.0f),
			};

			for (int32 SectionIndex = 0; SectionIndex < 2; ++SectionIndex)
			{
				const FPolygonGroupID PolygonGroupID = MeshDescription.CreatePolygonGroup();
				Attributes.GetPolygonGroupMaterialSlotNames().Set(PolygonGroupID, SlotNames[SectionIndex]);

				TArray<FVertexInstanceID, TFixedAllocator<4>> Instances;
				for (int32 CornerIndex = 0; CornerIndex < 4; ++CornerIndex)
				{
					const FVertexID VertexID = MeshDescription.CreateVertex();
					Positions[VertexID] = FVector3f(CornerIndex * 5.0f + SectionIndex * 25.0f, Corners[CornerIndex].Y * 10.0f, 0.0f);

					const FVertexInstanceID InstanceID = MeshDescription.CreateVertexInstance(VertexID);
					UVs.Set(InstanceID, 0, Corners[CornerIndex]);
					Normals[InstanceID] = FVector3f(0.0f, 0.0f, 1.0f);
					Tangents[InstanceID] = FVector3f(1.0f, 0.0f, 0.0f);
					BinormalSigns[InstanceID] = 1.0f;

					if (SectionIndex == 0)
					{
						SmilePositionDelta[VertexID] = FVector3f(1.5f + LODIndex * 0.25f, -2.0f, 3.0f);
						SmileNormalDelta[InstanceID] = FVector3f(0.0f, 0.25f, 0.0f);
					}
					else if (LODIndex == 0 && CornerIndex < 2)
					{
						Attributes.GetVertexMorphPositionDelta(BlinkMorphName)[VertexID] = FVector3f(0.0f, 0.0f, -4.0f);
					}

					Instances.Add(InstanceID);
				}

				MeshDescription.CreateTriangle(PolygonGroupID, { Instances[0], Instances[3], Instances[1] });
				MeshDescription.CreateTriangle(PolygonGroupID, { Instances[0], Instances[2], Instances[3] });
			}

			FSkinWeightsVertexAttributesRef SkinWeights = Attributes.GetVertexSkinWeights();
			const UE::AnimationCore::FBoneWeight RootWeight(0, 1.0f);
			for (const FVertexID VertexID : MeshDescription.Vertices().GetElementIDs())
			{
				SkinWeights.Set(VertexID, TConstArrayView<UE::AnimationCore::FBoneWeight>(&RootWeight, 1));
			}

			FSkeletalMeshLODInfo NewLODInfo;
			NewLODInfo.BuildSettings.bRecomputeNormals = false;
			NewLODInfo.BuildSettings.bRecomputeTangents = false;
			NewLODInfo.ReductionSettings.NumOfTrianglesPercentage = 1.0f;
			NewLODInfo.ReductionSettings.NumOfVertPercentage = 1.0f;
			NewLODInfo.ReductionSettings.MaxDeviationPercentage = 0.0f;
			NewLODInfo.ReductionSettings.BaseLOD = LODIndex;
			Mesh->AddLODInfo(NewLODInfo);
			Mesh->GetImportedModel()->LODModels.Add(new FSkeletalMeshLODModel());
			Mesh->CreateMeshDescription(LODIndex, MoveTemp(MeshDescription));
			Mesh->CommitMeshDescription(LODIndex);
		}

		Mesh->PostEditChange();
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
		return Mesh;
	}
#endif
}

/**
 * Verifies that encoding morph deltas in the CPU container (FDeltaBatchHeader + PackedDeltaData)
 * and the GPU container (FMorphTargetVertexInfoBuffers) decodes back to bit-identical deltas, that seeking
 * via BatchHeader.DataOffset handles dword-padded short (< 64 element) interior batches cleanly, and that ES3_1 CPU-only
 * and hybrid Mobile+SM5 Dword 6 bit 15 tangent-skip encoding behave as specified.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetCodecGpuCpuRoundTripTest,
	"System.Engine.SkinnedMesh.MorphTarget.CodecGpuCpuRoundTrip",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FMorphTargetCodecGpuCpuRoundTripTest::RunTest(const FString& Parameters)
{
	using namespace UE::MorphTargetVertexCodec;
	using namespace UE::MorphTarget::Tests;

	// Ensure per-section bRecomputeTangent controls tangent stripping even if r.SkinCache.RecomputeTangents=1 was set globally.
	const TGuardValue<int32> RecomputeTangentsGuard(GSkinCacheRecomputeTangents, 2);

	constexpr int32 NumVertices = 256;
	constexpr float ErrorTolerance = 20.0f;
	const float PositionPrecision = ComputePositionPrecision(ErrorTolerance);
	const float TangentPrecision = ComputeTangentPrecision();

	TArray<FSkelMeshRenderSection> RenderSections;
	{
		FSkelMeshRenderSection& FirstSection = RenderSections.AddDefaulted_GetRef();
		FirstSection.BaseVertexIndex = 0;
		FirstSection.NumVertices = 128;
		FirstSection.bRecomputeTangent = false;

		FSkelMeshRenderSection& SecondSection = RenderSections.AddDefaulted_GetRef();
		SecondSection.BaseVertexIndex = 128;
		SecondSection.NumVertices = 128;
		SecondSection.bRecomputeTangent = false;
	}

	FMorphTargetLODModel DenseMorph;
	for (int32 Index = 0; Index < 150; ++Index)
	{
		FMorphTargetDelta& Delta = DenseMorph.Vertices.AddDefaulted_GetRef();
		Delta.SourceIdx = static_cast<uint32>(Index + (Index / 17) * 2);
		Delta.PositionDelta = FVector3f(
			FMath::Sin(Index * 0.17f) * 12.5f,
			FMath::Cos(Index * 0.31f) * -8.25f,
			(Index % 5 - 2) * 3.125f);
		Delta.TangentZDelta = FVector3f(0.15f, -0.25f, 0.05f * (Index % 3));
	}
	DenseMorph.NumVertices = DenseMorph.Vertices.Num();
	DenseMorph.NumBaseMeshVerts = NumVertices;

	FMorphTargetLODModel EmptyMorph;

	FMorphTargetLODModel SparseNegativeMorph;
	for (int32 Index = 0; Index < 19; ++Index)
	{
		FMorphTargetDelta& Delta = SparseNegativeMorph.Vertices.AddDefaulted_GetRef();
		Delta.SourceIdx = static_cast<uint32>(128 + Index * 3);
		Delta.PositionDelta = FVector3f(-5.0f * (Index + 1), 2.5f * Index, -0.75f);
		Delta.TangentZDelta = FVector3f(-0.4f, 0.3f, -0.1f);
	}
	SparseNegativeMorph.NumVertices = SparseNegativeMorph.Vertices.Num();
	SparseNegativeMorph.NumBaseMeshVerts = NumVertices;

	const FMorphTargetLODModel* MorphPtrs[3] = { &DenseMorph, &EmptyMorph, &SparseNegativeMorph };

	FMorphTargetVertexInfoBuffers GpuBuffers;
	const bool bSupportsGpuMorphs = FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(GMaxRHIShaderPlatform);
	if (bSupportsGpuMorphs)
	{
		GpuBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
		GpuBuffers.InitMorphResourcesStreaming(GMaxRHIShaderPlatform, UE::MorphTargetBuild::GetVertexRanges(RenderSections), MorphPtrs, NumVertices, ErrorTolerance);

		TestTrue(TEXT("GPU morph buffer CPU data is valid"), GpuBuffers.IsMorphCPUDataValid());
		TestTrue(TEXT("GPU morph buffer ResourceArray retains CPU access"), GpuBuffers.GetAllowCPUAccess());
		TestEqual(TEXT("GPU morph buffer tracks 3 morph slots"), GpuBuffers.GetNumMorphs(), 3u);
		TestEqual(TEXT("Empty morph slot has 0 batches"), GpuBuffers.GetNumBatches(1), 0u);
	}
	else
	{
		AddInfo(TEXT("Skipped FMorphTargetVertexInfoBuffers container check: GMaxRHIShaderPlatform does not support SM5 GPU morph targets."));
	}

	for (int32 MorphIndex = 0; MorphIndex < 3; ++MorphIndex)
	{
		TArray<FDeltaBatchHeader> CpuHeaders;
		TArray<uint32> CpuBitstream;
		Encode(MorphPtrs[MorphIndex]->Vertices, nullptr, PositionPrecision, TangentPrecision, CpuHeaders, CpuBitstream);

		TArray<FMorphTargetDelta> CpuDecoded;
		Decode(CpuHeaders, CpuBitstream, PositionPrecision, TangentPrecision, CpuDecoded);

		if (!TestEqual(TEXT("CPU decoded delta count matches source morph vertex count"), CpuDecoded.Num(), MorphPtrs[MorphIndex]->Vertices.Num()))
		{
			return false;
		}

		if (bSupportsGpuMorphs)
		{
			TArray<FMorphTargetDelta> GpuDecoded;
			DecodeFromGpuMorphBuffer(GpuBuffers, static_cast<uint32>(MorphIndex), GpuDecoded);

			TArray<FMorphTargetDelta> IteratorDecoded;
			for (FMorphTargetDeltaIterator GpuIterator(GpuBuffers, static_cast<uint32>(MorphIndex)); !GpuIterator.AtEnd(); ++GpuIterator)
			{
				IteratorDecoded.Add(*GpuIterator);
			}

			if (!TestEqual(TEXT("Decoded delta count matches between GPU and CPU containers"), GpuDecoded.Num(), CpuDecoded.Num())
				|| !TestEqual(TEXT("FMorphTargetDeltaIterator GPU decode count matches"), IteratorDecoded.Num(), CpuDecoded.Num()))
			{
				return false;
			}

			bool bAllDeltasMatch = true;
			for (int32 DeltaIndex = 0; DeltaIndex < CpuDecoded.Num(); ++DeltaIndex)
			{
				if (GpuDecoded[DeltaIndex].SourceIdx != CpuDecoded[DeltaIndex].SourceIdx ||
					GpuDecoded[DeltaIndex].PositionDelta != CpuDecoded[DeltaIndex].PositionDelta ||
					GpuDecoded[DeltaIndex].TangentZDelta != CpuDecoded[DeltaIndex].TangentZDelta ||
					IteratorDecoded[DeltaIndex].SourceIdx != CpuDecoded[DeltaIndex].SourceIdx ||
					IteratorDecoded[DeltaIndex].PositionDelta != CpuDecoded[DeltaIndex].PositionDelta ||
					IteratorDecoded[DeltaIndex].TangentZDelta != CpuDecoded[DeltaIndex].TangentZDelta)
				{
					bAllDeltasMatch = false;
					break;
				}
			}
			TestTrue(TEXT("All decoded deltas match bit-for-bit between GPU, CPU, and FMorphTargetDeltaIterator"), bAllDeltasMatch);
		}
	}

	// Encode calls BitWriter.Flush() after every batch, padding short (< 64 element) batches to 32-bit dwords.
	{
		TArray<FMorphTargetDelta> FirstShortBatch;
		for (uint32 Index = 0; Index < 5; ++Index)
		{
			FirstShortBatch.Add({ FVector3f(1.0f + Index, -2.0f, 0.5f), FVector3f(0.1f, 0.0f, 0.0f), Index * 2 });
		}
		TArray<FMorphTargetDelta> SecondShortBatch;
		for (uint32 Index = 0; Index < 7; ++Index)
		{
			SecondShortBatch.Add({ FVector3f(-3.0f, 4.0f + Index, -1.5f), FVector3f(0.0f, -0.2f, 0.1f), 50 + Index * 3 });
		}

		TArray<FDeltaBatchHeader> Headers;
		TArray<uint32> PackedPayload;
		Encode(FirstShortBatch, nullptr, PositionPrecision, TangentPrecision, Headers, PackedPayload);
		Encode(SecondShortBatch, nullptr, PositionPrecision, TangentPrecision, Headers, PackedPayload);
		if (!TestEqual(TEXT("Two short batches produced"), Headers.Num(), 2))
		{
			return false;
		}

		const uint32 HeaderBytes = Headers.Num() * NumBatchHeaderDwords * sizeof(uint32);
		TArray<uint32> GpuStream;
		for (FDeltaBatchHeader Header : Headers)
		{
			Header.DataOffset += HeaderBytes;
			TStaticArray<uint32, NumBatchHeaderDwords> HeaderDwords;
			WriteHeader(Header, HeaderDwords);
			GpuStream.Append(HeaderDwords);
		}
		GpuStream.Append(PackedPayload);
		GpuStream.Append({ 0u, 0u, 0u });

		FDeltaBatchHeader SecondHeader;
		ReadHeader(SecondHeader, TConstArrayView<uint32>(GpuStream.GetData() + NumBatchHeaderDwords, NumBatchHeaderDwords));
		if (!TestEqual(TEXT("Second short batch element count preserved"), static_cast<int32>(SecondHeader.NumElements), SecondShortBatch.Num()))
		{
			return false;
		}

		TArray<FQuantizedDelta> SecondQuantized;
		SecondQuantized.SetNumUninitialized(SecondHeader.NumElements);
		ReadQuantizedDeltas(
			SecondQuantized,
			SecondHeader,
			TConstArrayView<uint32>(GpuStream.GetData() + SecondHeader.DataOffset / sizeof(uint32), CalculateBatchDwords(SecondHeader)));

		for (int32 ElementIndex = 0; ElementIndex < SecondShortBatch.Num(); ++ElementIndex)
		{
			FMorphTargetDelta Decoded;
			DequantizeDelta(Decoded, SecondHeader.bTangents, SecondQuantized[ElementIndex], PositionPrecision, TangentPrecision);
			TestEqual(TEXT("Short batch SourceIdx preserved across dword padding"), Decoded.SourceIdx, SecondShortBatch[ElementIndex].SourceIdx);
			TestTrue(TEXT("Short batch PositionDelta within precision"), Decoded.PositionDelta.Equals(SecondShortBatch[ElementIndex].PositionDelta, PositionPrecision * 1.01f));
		}

		TArray<FMorphTargetDelta> ShortBatchDecoded;
		Decode(Headers, PackedPayload, PositionPrecision, TangentPrecision, ShortBatchDecoded);
		if (TestEqual(TEXT("Decode seeks across dword-padded short batches"), ShortBatchDecoded.Num(), FirstShortBatch.Num() + SecondShortBatch.Num()))
		{
			for (int32 ElementIndex = 0; ElementIndex < SecondShortBatch.Num(); ++ElementIndex)
			{
				const FMorphTargetDelta& Decoded = ShortBatchDecoded[FirstShortBatch.Num() + ElementIndex];
				TestEqual(TEXT("Second short batch SourceIdx preserved in Decode"), Decoded.SourceIdx, SecondShortBatch[ElementIndex].SourceIdx);
				TestTrue(TEXT("Second short batch PositionDelta within precision in Decode"), Decoded.PositionDelta.Equals(SecondShortBatch[ElementIndex].PositionDelta, PositionPrecision * 1.01f));
			}
		}
	}

	// Verify ES3_1 CPU-only mode and Dword 6 bit 15 vertex-color-masked tangent skip flag.
	{
		EShaderPlatform Es31ShaderPlatform = SP_NumPlatforms;
		if (!bSupportsGpuMorphs)
		{
			Es31ShaderPlatform = GMaxRHIShaderPlatform;
		}
#if !USE_STATIC_SHADER_PLATFORM_ENUMS && !USE_STATIC_FEATURE_LEVEL_ENUMS
		// Static shader-platform / feature-level builds fold every EShaderPlatform argument (and GetMaxFeatureLevel)
		// to the compiled target, so probing a PC ES3_1 platform would query this build's own SM5/SM6 feature level.
		else if (FDataDrivenShaderPlatformInfo::IsValid(SP_PCD3D_ES3_1))
		{
			Es31ShaderPlatform = SP_PCD3D_ES3_1;
		}
		else if (FDataDrivenShaderPlatformInfo::IsValid(SP_VULKAN_PCES3_1))
		{
			Es31ShaderPlatform = SP_VULKAN_PCES3_1;
		}
#endif

		if (Es31ShaderPlatform != SP_NumPlatforms)
		{
			FMorphTargetVertexInfoBuffers Es31CpuBuffers;
			Es31CpuBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
			Es31CpuBuffers.InitMorphResourcesStreaming(Es31ShaderPlatform, UE::MorphTargetBuild::GetVertexRanges(RenderSections), MorphPtrs, NumVertices, ErrorTolerance);
			TestTrue(TEXT("ES3_1 CPU-only morph buffer keeps valid CPU data"), Es31CpuBuffers.IsMorphCPUDataValid());
			TestTrue(TEXT("ES3_1 CPU-only morph buffer marks ResourceArray for CPU access"), Es31CpuBuffers.GetAllowCPUAccess());
			TestFalse(TEXT("ES3_1 CPU-only morph buffer creates no RHI resource"), Es31CpuBuffers.IsRHIInitialized());

			int32 Es31IterCount = 0;
			for (FMorphTargetDeltaIterator It(Es31CpuBuffers, 0); !It.AtEnd(); ++It)
			{
				++Es31IterCount;
			}
			TestEqual(TEXT("ES3_1 CPU-only morph buffer iterates all dense deltas"), Es31IterCount, DenseMorph.Vertices.Num());
			TestFalse(TEXT("ES3_1 never enables GPU morph targets"), FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(Es31ShaderPlatform));
		}

		TArray<FSkelMeshRenderSection> TangentTestSections;
		{
			FSkelMeshRenderSection& UnmaskedRecompute = TangentTestSections.AddDefaulted_GetRef();
			UnmaskedRecompute.BaseVertexIndex = 0;
			UnmaskedRecompute.NumVertices = 64;
			UnmaskedRecompute.bRecomputeTangent = true;
			UnmaskedRecompute.RecomputeTangentsVertexMaskChannel = ESkinVertexColorChannel::None;

			FSkelMeshRenderSection& MaskedRecompute = TangentTestSections.AddDefaulted_GetRef();
			MaskedRecompute.BaseVertexIndex = 64;
			MaskedRecompute.NumVertices = 64;
			MaskedRecompute.bRecomputeTangent = true;
			MaskedRecompute.RecomputeTangentsVertexMaskChannel = ESkinVertexColorChannel::Red;
		}

		TestTrue(TEXT("Vertex-color-masked recompute section preserves morph tangents"), UE::MorphTargetBuild::NeedsTangents(true, ESkinVertexColorChannel::Red));

		if (bSupportsGpuMorphs)
		{
			FMorphTargetLODModel TwoBatchMorph;
			for (uint32 VertexIndex = 0; VertexIndex < 128; ++VertexIndex)
			{
				TwoBatchMorph.Vertices.Add({ FVector3f(1.0f, 0.0f, 0.0f), FVector3f(0.0f, 0.5f, 0.0f), VertexIndex });
			}
			TwoBatchMorph.NumVertices = TwoBatchMorph.Vertices.Num();
			const FMorphTargetLODModel* HybridMorphPtrs[1] = { &TwoBatchMorph };

			FMorphTargetVertexInfoBuffers HybridBuffers;
			HybridBuffers.SetEmptyMorphCPUDataOnInitRHI(false);
			HybridBuffers.InitMorphResourcesStreaming(GMaxRHIShaderPlatform, UE::MorphTargetBuild::GetVertexRanges(TangentTestSections), HybridMorphPtrs, 128, ErrorTolerance, true);
			if (TestEqual(TEXT("Hybrid Mobile+SM5 morph buffer encoded 2 batches"), HybridBuffers.GetNumBatches(0), 2u))
			{
				const TConstArrayView<uint32> HybridData = HybridBuffers.GetDataView();
				TestTrue(TEXT("Unmasked header Dword 6 bit 15 is set in packed GPU words"), ((HybridData[6] >> 15) & 1u) == 1u);
				TestTrue(TEXT("Masked header Dword 6 bit 15 is clear in packed GPU words"), ((HybridData[NumBatchHeaderDwords + 6] >> 15) & 1u) == 0u);
				FDeltaBatchHeader UnmaskedHeader;
				FDeltaBatchHeader MaskedHeader;
				ReadHeader(UnmaskedHeader, HybridData.Slice(0, NumBatchHeaderDwords));
				ReadHeader(MaskedHeader, HybridData.Slice(NumBatchHeaderDwords, NumBatchHeaderDwords));
				TestTrue(TEXT("Unmasked recompute batch encodes tangents for CPU and sets Dword 6 bit 15 GPU skip"), UnmaskedHeader.bTangents && UnmaskedHeader.bCanSkipTangentsOnGPU);
				TestTrue(TEXT("Vertex-color-masked recompute batch encodes tangents and does NOT skip on GPU"), MaskedHeader.bTangents && !MaskedHeader.bCanSkipTangentsOnGPU);
			}

			if (IConsoleVariable* MorphModeCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("r.MorphTarget.Mode")))
			{
				TestEqual(
					TEXT("IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform) matches active r.MorphTarget.Mode"),
					FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform),
					MorphModeCVar->GetInt() != 0);
			}
		}
	}

	return true;
}

/** Verifies which section vertices keep morph tangents, and which ones the GPU may skip, for each value of r.SkinCache.RecomputeTangents. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetVertexRangesTest,
	"System.Engine.SkinnedMesh.MorphTarget.VertexRanges",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FMorphTargetVertexRangesTest::RunTest(const FString& Parameters)
{
	// No recompute, recompute everywhere, recompute where the vertex color says so, and a color channel without recompute
	TArray<FSkelMeshRenderSection> Sections;
	Sections.SetNum(4);
	for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
	{
		Sections[SectionIndex].BaseVertexIndex = SectionIndex * 10;
		Sections[SectionIndex].NumVertices = SectionIndex + 1;
		Sections[SectionIndex].bRecomputeTangent = SectionIndex == 1 || SectionIndex == 2;
		Sections[SectionIndex].RecomputeTangentsVertexMaskChannel = SectionIndex >= 2 ? ESkinVertexColorChannel::Green : ESkinVertexColorChannel::None;
	}

	struct FCase
	{
		int32 RecomputeTangents;
		bool bNeedsTangents[4];
	};
	const FCase Cases[] = {
		{ 0, { true, true, true, true } },
		{ 1, { false, false, true, true } },
		{ 2, { true, false, true, true } },
	};
	const bool bCanSkipTangentsOnGPU[4] = { false, true, false, false };

	// The render thread reads the setting too
	FlushRenderingCommands();
	for (const FCase& Case : Cases)
	{
		const TGuardValue<int32> RecomputeTangentsGuard(GSkinCacheRecomputeTangents, Case.RecomputeTangents);
		const TArray<FMorphTargetVertexRange, TInlineAllocator<16>> Ranges = UE::MorphTargetBuild::GetVertexRanges(Sections);
		if (!TestEqual(TEXT("One range per section"), Ranges.Num(), Sections.Num()))
		{
			return false;
		}
		for (int32 SectionIndex = 0; SectionIndex < Sections.Num(); ++SectionIndex)
		{
			const FString What = FString::Printf(TEXT("r.SkinCache.RecomputeTangents %d, section %d: "), Case.RecomputeTangents, SectionIndex);
			TestEqual(What + TEXT("first vertex"), Ranges[SectionIndex].FirstVertex, static_cast<uint32>(SectionIndex * 10));
			TestEqual(What + TEXT("vertex count"), Ranges[SectionIndex].NumVertices, static_cast<uint32>(SectionIndex + 1));
			TestEqual(What + TEXT("needs tangents"), Ranges[SectionIndex].bNeedsTangents, Case.bNeedsTangents[SectionIndex]);
			TestEqual(What + TEXT("can skip tangents on the GPU"), Ranges[SectionIndex].bCanSkipTangentsOnGPU, bCanSkipTangentsOnGPU[SectionIndex]);
		}
	}

	return true;
}

#if WITH_EDITOR
/** Verifies that a cook for Windows packs morphs for its GPU morph shaders, and that a cook for a mobile platform keeps the tangents for the CPU. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetCookTargetTest,
	"System.Engine.SkinnedMesh.MorphTarget.CookTarget",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMorphTargetCookTargetTest::RunTest(const FString& Parameters)
{
	ITargetPlatformManagerModule* PlatformManager = GetTargetPlatformManager();
	if (!TestNotNull(TEXT("Target platform manager"), PlatformManager))
	{
		return false;
	}

	if (const ITargetPlatform* Windows = PlatformManager->FindTargetPlatform(TEXT("Windows")))
	{
		const EShaderPlatform ShaderPlatform = UE::MorphTargetBuild::GetCookTargetMorphShaderPlatform(*Windows);
		TestTrue(TEXT("Windows cooks morphs for a shader platform with GPU morphs"), FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(ShaderPlatform));
	}
	else
	{
		AddInfo(TEXT("Skipped Windows: the target platform is not available."));
	}

	if (const ITargetPlatform* Android = PlatformManager->FindTargetPlatform(TEXT("Android")))
	{
		TestTrue(TEXT("Android needs morph tangents on the CPU"), UE::MorphTargetBuild::DoesCookTargetRequireCPUMorphTangents(*Android));
	}
	else
	{
		AddInfo(TEXT("Skipped Android: the target platform is not available."));
	}

	return true;
}

/** Verifies that the source file info of an imported morph target tells a generated one from one with a file. */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetImportedSourceFileInfoTest,
	"System.Engine.SkinnedMesh.MorphTarget.ImportedSourceFileInfo",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FMorphTargetImportedSourceFileInfoTest::RunTest(const FString& Parameters)
{
	FMorphTargetImportedSourceFileInfo Info;
	TestFalse(TEXT("A new info is not generated"), Info.IsGeneratedByEngine());

	Info.SetSourceFilename(TEXT("Smile.fbx"));
	TestFalse(TEXT("An info with a file is not generated"), Info.IsGeneratedByEngine());
	TestEqual(TEXT("The file"), Info.GetSourceFilename(), FString(TEXT("Smile.fbx")));

	Info.SetGeneratedByEngine(true);
	TestTrue(TEXT("The info is generated"), Info.IsGeneratedByEngine());
	TestTrue(TEXT("A generated info has no file"), Info.GetSourceFilename().IsEmpty());

	return true;
}
#endif // WITH_EDITOR

/**
 * Verifies that negative morph weights swap Min/Max contributions in CalculateMorphDeltaBoundsIncludingExternalMorphs
 * so overlapping positive and negative morph displacements do not overflow int24 accumulation.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetNegativeWeightBoundsTest,
	"System.Engine.SkinnedMesh.MorphTarget.NegativeWeightBounds",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FMorphTargetNegativeWeightBoundsTest::RunTest(const FString& Parameters)
{
	if (!FMorphTargetVertexInfoBuffers::IsPlatformShaderSupported(GMaxRHIShaderPlatform))
	{
		AddInfo(TEXT("Skipped: GPU morph delta bounds require an SM5-capable shader platform."));
		return true;
	}

	TArray<FSkelMeshRenderSection> Sections;
	FSkelMeshRenderSection& Section = Sections.AddDefaulted_GetRef();
	Section.BaseVertexIndex = 0;
	Section.NumVertices = 4;
	Section.bRecomputeTangent = false;

	// With weights [+2.0, -2.0], vertex 0 accumulates +2*10 + (-2)*(-10) = +40.
	FMorphTargetLODModel PositiveMorph;
	PositiveMorph.Vertices.Add({ FVector3f(10.0f, 0.0f, 0.0f), FVector3f::ZeroVector, 0u });
	PositiveMorph.Vertices.Add({ FVector3f(0.0f, 2.0f, 0.0f), FVector3f::ZeroVector, 1u });

	FMorphTargetLODModel NegativeMorph;
	NegativeMorph.Vertices.Add({ FVector3f(-10.0f, 0.0f, 0.0f), FVector3f::ZeroVector, 0u });
	NegativeMorph.Vertices.Add({ FVector3f(0.0f, -2.0f, 0.0f), FVector3f::ZeroVector, 1u });

	const FMorphTargetLODModel* MorphPtrs[2] = { &PositiveMorph, &NegativeMorph };
	FMorphTargetVertexInfoBuffers Buffers;
	Buffers.SetEmptyMorphCPUDataOnInitRHI(false);
	Buffers.InitMorphResourcesStreaming(GMaxRHIShaderPlatform, UE::MorphTargetBuild::GetVertexRanges(Sections), MorphPtrs, 4, 20.0f);

	const float Weights[] = { 2.0f, -2.0f };
	const FExternalMorphSets NoExternalSets;
	const TMap<int32, FExternalMorphSetWeights> NoExternalWeights;
	FVector4 MorphScale;
	FVector4 InvMorphScale;
	FSkeletalMeshObjectGPUSkin::CalculateMorphDeltaBoundsIncludingExternalMorphs(
		Weights,
		Buffers,
		NoExternalSets,
		NoExternalWeights,
		MorphScale,
		InvMorphScale);

	constexpr double ScaleToInt24 = 16777216.0;
	const double EffectiveMaxScaleX = InvMorphScale.X * ScaleToInt24;
	TestTrue(TEXT("Effective MaxScale.X covers combined +40 displacement with negative weight"), EffectiveMaxScaleX >= 39.99);

	return true;
}

#if WITH_EDITOR
/**
 * Verifies DDC morph block byte-round-trip, inline LODRenderData MorphTargetMetadata, CPU SkinVertices evaluation
 * with index-keyed positive and negative morph weights, and multi-LOD RenameMorphTarget/RemoveMorphTargets with Undo.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetDdcAndCpuSkinningCharacterizationTest,
	"System.Engine.SkinnedMesh.MorphTarget.DdcAndCpuSkinningCharacterization",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FMorphTargetDdcAndCpuSkinningCharacterizationTest::RunTest(const FString& Parameters)
{
	using namespace UE::MorphTarget::Tests;

	USkeletalMesh* Mesh = MakeTwoLodMorphedMesh();
	TestEqual(TEXT("Mesh built with 2 morph targets"), Mesh->GetNumMorphTargets(), 2);

	const int32 SmileIndex = Mesh->FindMorphTargetIndex(FName("Smile"));
	const int32 BlinkIndex = Mesh->FindMorphTargetIndex(FName("Blink"));
	if (!TestTrue(TEXT("Smile and Blink morph indices valid"), SmileIndex != INDEX_NONE && BlinkIndex != INDEX_NONE))
	{
		return false;
	}

	const FSkeletalMeshModel* ImportedModel = Mesh->GetImportedModel();
	if (!TestNotNull(TEXT("Mesh has imported model"), ImportedModel) || !TestEqual(TEXT("Imported model has 2 LODs"), ImportedModel->LODModels.Num(), 2))
	{
		return false;
	}
	TestTrue(TEXT("LODModel 0 contains Smile and Blink"), ImportedModel->LODModels[0].MorphTargets.Contains(FName("Smile")) && ImportedModel->LODModels[0].MorphTargets.Contains(FName("Blink")));
	TestTrue(TEXT("LODModel 1 contains Smile and omits sparse Blink"), ImportedModel->LODModels[1].MorphTargets.Contains(FName("Smile")) && !ImportedModel->LODModels[1].MorphTargets.Contains(FName("Blink")));

	TArray<uint8> OriginalDdcMorphBlock;
	{
		FLargeMemoryWriter Writer(0, true);
		const TConstArrayView<FName> MorphNames = Mesh->GetMorphTargetNames();
		int32 NumMorphs = MorphNames.Num();
		Writer << NumMorphs;
		for (FName MorphName : MorphNames)
		{
			Writer << MorphName;
			TArray<FMorphTargetLODModel> LegacyOrderedLodModels;
			int32 HighestValidLod = INDEX_NONE;
			for (int32 LodIndex = ImportedModel->LODModels.Num() - 1; LodIndex >= 0; --LodIndex)
			{
				if (const FMorphTargetLODModel* FoundModel = ImportedModel->LODModels[LodIndex].MorphTargets.Find(MorphName))
				{
					if (!FoundModel->Vertices.IsEmpty())
					{
						HighestValidLod = LodIndex;
						break;
					}
				}
			}
			const int32 TargetNumLodModels = FMath::Max(HighestValidLod + 1, Mesh->GetNumSourceModels());
			for (int32 LodIndex = 0; LodIndex < TargetNumLodModels; ++LodIndex)
			{
				const FMorphTargetLODModel* FoundModel = ImportedModel->LODModels[LodIndex].MorphTargets.Find(MorphName);
				LegacyOrderedLodModels.Add((FoundModel && !FoundModel->Vertices.IsEmpty()) ? *FoundModel : FMorphTargetLODModel());
			}
			int32 NumLodModels = LegacyOrderedLodModels.Num();
			Writer << NumLodModels;
			for (FMorphTargetLODModel& LodModel : LegacyOrderedLodModels)
			{
				Writer << LodModel;
			}
		}
		OriginalDdcMorphBlock.Append(Writer.GetData(), Writer.TotalSize());
	}

	TArray<uint8> InitialLodModelDdcMorphBlock;
	{
		FLargeMemoryWriter InitialWriter(0, true);
		FFinishBuildMorphTargetData::SaveFromLODModels(InitialWriter, Mesh->GetMorphTargetNames(), *ImportedModel, Mesh->GetNumSourceModels());
		InitialLodModelDdcMorphBlock.Append(InitialWriter.GetData(), InitialWriter.TotalSize());
	}
	if (!TestEqual(TEXT("Initial SaveFromLODModels byte length matches legacy SerializeMemoryArchive"), InitialLodModelDdcMorphBlock.Num(), OriginalDdcMorphBlock.Num()))
	{
		return false;
	}
	TestTrue(
		TEXT("Initial SaveFromLODModels produces byte-identical DDC morph block to legacy SerializeMemoryArchive"),
		FMemory::Memcmp(OriginalDdcMorphBlock.GetData(), InitialLodModelDdcMorphBlock.GetData(), OriginalDdcMorphBlock.Num()) == 0);

	FFinishBuildMorphTargetData FinishData;
	{
		Mesh->SetMorphTargetNames({});
		TestEqual(TEXT("MorphTargetNames cleared prior to ApplyEditorData"), Mesh->GetNumMorphTargets(), 0);
		TestTrue(TEXT("LODModel 0 MorphTargets cleared prior to ApplyEditorData"), ImportedModel->LODModels[0].MorphTargets.IsEmpty());
		TestTrue(TEXT("LODModel 1 MorphTargets cleared prior to ApplyEditorData"), ImportedModel->LODModels[1].MorphTargets.IsEmpty());

		FLargeMemoryReader Reader(OriginalDdcMorphBlock.GetData(), OriginalDdcMorphBlock.Num(), ELargeMemoryReaderFlags::Persistent);
		FinishData.LoadFromMemoryArchive(Reader);
		FinishData.ApplyEditorData(Mesh, false);
	}

	TArray<uint8> ReSerializedDdcMorphBlock;
	{
		FLargeMemoryWriter Writer(0, true);
		FFinishBuildMorphTargetData::SaveFromLODModels(Writer, Mesh->GetMorphTargetNames(), *ImportedModel, Mesh->GetNumSourceModels());
		ReSerializedDdcMorphBlock.Append(Writer.GetData(), Writer.TotalSize());
	}

	if (!TestEqual(TEXT("DDC morph block byte length preserved by SaveFromLODModels"), ReSerializedDdcMorphBlock.Num(), OriginalDdcMorphBlock.Num()))
	{
		return false;
	}
	TestTrue(
		TEXT("SaveFromLODModels produces byte-identical DDC morph block to legacy UMorphTarget::SerializeMemoryArchive"),
		FMemory::Memcmp(OriginalDdcMorphBlock.GetData(), ReSerializedDdcMorphBlock.GetData(), OriginalDdcMorphBlock.Num()) == 0);

	{
		FMeshDescription ExtractedLod0Description;
		Mesh->GetPartial<FSkeletalMeshBuildData>().GetMeshDescriptionFromLODModel(0, ExtractedLod0Description);
		FSkeletalMeshConstAttributes ExtractedAttributes(ExtractedLod0Description);
		TestTrue(TEXT("GetMeshDescription reconstructed Smile attribute from LODModel"), ExtractedAttributes.HasMorphTargetPositionsAttribute(FName("Smile")));
		TestTrue(TEXT("GetMeshDescription reconstructed Blink attribute from LODModel"), ExtractedAttributes.HasMorphTargetPositionsAttribute(FName("Blink")));
		if (ExtractedAttributes.HasMorphTargetPositionsAttribute(FName("Smile")))
		{
			TVertexAttributesConstRef<FVector3f> ExtractedSmileDeltas = ExtractedAttributes.GetVertexMorphPositionDelta(FName("Smile"));
			TestTrue(TEXT("Extracted Smile delta on vertex 0 matches authored delta"), ExtractedSmileDeltas[FVertexID(0)].Equals(FVector3f(1.5f, -2.0f, 3.0f), 1.0e-3f));
		}
	}

	const FSkeletalMeshRenderData* RenderData = Mesh->GetResourceForRendering();
	if (!TestNotNull(TEXT("Mesh has render data"), RenderData) || !TestEqual(TEXT("Render data has 2 LODs"), RenderData->LODRenderData.Num(), 2))
	{
		return false;
	}

	TestEqual(TEXT("LODRenderData 0 populated 2 inline MorphTargetMetadata entries"), RenderData->LODRenderData[0].MorphTargetMetadata.Num(), 2);
	TestEqual(TEXT("LODRenderData 1 populated 2 inline MorphTargetMetadata entries"), RenderData->LODRenderData[1].MorphTargetMetadata.Num(), 2);
	TestTrue(TEXT("LODRenderData 0 has inline metadata for Smile and Blink"), RenderData->LODRenderData[0].HasMorphTargetData(SmileIndex) && RenderData->LODRenderData[0].HasMorphTargetData(BlinkIndex));
	TestTrue(TEXT("LODRenderData 1 has inline metadata for Smile and omits sparse Blink"), RenderData->LODRenderData[1].HasMorphTargetData(SmileIndex) && !RenderData->LODRenderData[1].HasMorphTargetData(BlinkIndex));

	Mesh->InitResources();
	FlushRenderingCommands();
	const bool bExpectMorphResourceInitialized = FMorphTargetVertexInfoBuffers::IsGPUMorphTargetsEnabled(GMaxRHIShaderPlatform);
	TestEqual(
		TEXT("LODRenderData 0 morph FRenderResource initialization matches IsGPUMorphTargetsEnabled"),
		RenderData->LODRenderData[0].MorphTargetVertexInfoBuffers.IsInitialized(),
		bExpectMorphResourceInitialized);
	TestEqual(
		TEXT("LODRenderData 0 morph RHI initialization matches GIsRHIInitialized && IsGPUMorphTargetsEnabled"),
		RenderData->LODRenderData[0].MorphTargetVertexInfoBuffers.IsRHIInitialized(),
		GIsRHIInitialized && bExpectMorphResourceInitialized);

	const FMatrix44f RefToLocal[] = { FMatrix44f::Identity };
	FMorphTargetWeightMap ActiveMorphs;
	ActiveMorphs.Add(SmileIndex, SmileIndex);
	ActiveMorphs.Add(BlinkIndex, BlinkIndex);

	TArray<float> MorphWeights;
	MorphWeights.SetNumZeroed(2);
	MorphWeights[SmileIndex] = 1.0f;
	MorphWeights[BlinkIndex] = -0.5f;

	TArray<FFinalSkinVertex> BaselineVertices;
	{
		const FMorphTargetWeightMap EmptyMorphs;
		const UE::SkinnedMesh::FCPUSkinningInputs BaselineInputs
		{
			.RenderData = *RenderData,
			.LODIndex = 0,
			.Weights = RenderData->LODRenderData[0].SkinWeightVertexBuffer,
			.ReferenceToLocal = RefToLocal,
			.ActiveMorphTargets = EmptyMorphs,
		};
		UE::SkinnedMesh::SkinVertices(BaselineInputs, BaselineVertices);
	}

	TArray<FFinalSkinVertex> MorphedVertices;
	{
		const UE::SkinnedMesh::FCPUSkinningInputs MorphedInputs
		{
			.RenderData = *RenderData,
			.LODIndex = 0,
			.Weights = RenderData->LODRenderData[0].SkinWeightVertexBuffer,
			.ReferenceToLocal = RefToLocal,
			.ActiveMorphTargets = ActiveMorphs,
			.MorphTargetWeights = MorphWeights,
		};
		UE::SkinnedMesh::SkinVertices(MorphedInputs, MorphedVertices);
	}

	if (!TestEqual(TEXT("Baseline skinned vertex count matches LOD 0"), BaselineVertices.Num(), 8)
		|| !TestEqual(TEXT("Morphed skinned vertex count matches LOD 0"), MorphedVertices.Num(), 8))
	{
		return false;
	}
	{
		const FVector3f Section0Delta = MorphedVertices[0].Position - BaselineVertices[0].Position;
		TestTrue(TEXT("Section 0 vertex deformed by Smile morph"), Section0Delta.Equals(FVector3f(1.5f, -2.0f, 3.0f), 1.0e-3f));

		bool bFoundNegativeBlinkDisplacement = false;
		for (int32 VertexIndex = 4; VertexIndex < MorphedVertices.Num(); ++VertexIndex)
		{
			const FVector3f Section1Delta = MorphedVertices[VertexIndex].Position - BaselineVertices[VertexIndex].Position;
			if (Section1Delta.Equals(FVector3f(0.0f, 0.0f, 2.0f), 1.0e-3f))
			{
				bFoundNegativeBlinkDisplacement = true;
				break;
			}
		}
		TestTrue(TEXT("Section 1 vertex deformed by negative-weighted Blink morph"), bFoundNegativeBlinkDisplacement);
	}

	TestTrue(TEXT("RenameMorphTarget succeeds across LODs"), Mesh->GetPartial<FSkeletalMeshBuildData>().RenameMorphTarget(FName("Smile"), FName("Grin")));
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
	TestEqual(TEXT("Old Smile index is INDEX_NONE"), Mesh->FindMorphTargetIndex(FName("Smile")), INDEX_NONE);
	const int32 GrinIndex = Mesh->FindMorphTargetIndex(FName("Grin"));
	TestTrue(TEXT("Grin index is valid"), GrinIndex != INDEX_NONE);
	if (GrinIndex != INDEX_NONE)
	{
		const FSkeletalMeshRenderData* UpdatedRenderData = Mesh->GetResourceForRendering();
		TestTrue(TEXT("Renamed Grin morph preserved LOD 0 inline metadata"), UpdatedRenderData->LODRenderData[0].MorphTargetMetadata.IsValidIndex(GrinIndex) && UpdatedRenderData->LODRenderData[0].MorphTargetMetadata[GrinIndex].NumDeltas > 0);
		TestTrue(TEXT("Renamed Grin morph preserved LOD 1 inline metadata"), UpdatedRenderData->LODRenderData[1].MorphTargetMetadata.IsValidIndex(GrinIndex) && UpdatedRenderData->LODRenderData[1].MorphTargetMetadata[GrinIndex].NumDeltas > 0);
	}

	const FName MorphsToRemove[] = { FName("Blink") };
	TestTrue(TEXT("RemoveMorphTargets succeeds"), Mesh->GetPartial<FSkeletalMeshBuildData>().RemoveMorphTargets(MorphsToRemove, true));
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
	TestEqual(TEXT("1 morph target remains after removing Blink"), Mesh->GetNumMorphTargets(), 1);
	TestEqual(TEXT("GetMorphTargetNames count matches"), Mesh->GetMorphTargetNames().Num(), 1);
	TestEqual(TEXT("Blink index is INDEX_NONE"), Mesh->FindMorphTargetIndex(FName("Blink")), INDEX_NONE);
	TestEqual(TEXT("Grin index is 0"), Mesh->FindMorphTargetIndex(FName("Grin")), 0);

	if (GetScopedTransactionProvider() != nullptr)
	{
		TestTrue(TEXT("Undo RemoveMorphTargets command executed"), GEngine->Exec(nullptr, TEXT("TRANSACTION UNDO")));
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
		TestEqual(TEXT("2 morph targets restored after undoing remove"), Mesh->GetNumMorphTargets(), 2);
		TestTrue(TEXT("Blink index restored after undo"), Mesh->FindMorphTargetIndex(FName("Blink")) != INDEX_NONE);
		TestTrue(TEXT("Grin index present after first undo"), Mesh->FindMorphTargetIndex(FName("Grin")) != INDEX_NONE);

		TestTrue(TEXT("Undo RenameMorphTarget command executed"), GEngine->Exec(nullptr, TEXT("TRANSACTION UNDO")));
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
		TestEqual(TEXT("Grin index reverted after undoing rename"), Mesh->FindMorphTargetIndex(FName("Grin")), INDEX_NONE);
		TestTrue(TEXT("Smile index restored after undoing rename"), Mesh->FindMorphTargetIndex(FName("Smile")) != INDEX_NONE);
	}

	return true;
}

/**
 * Verifies UE::MorphTargetBuild::PopulateDeltas (sorting, section attribution, stale-section reset)
 * and FAnimationRuntime::AppendActiveMorphTargets curve weight evaluation.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetPopulateDeltasAndCurveEvalTest,
	"System.Engine.SkinnedMesh.MorphTarget.PopulateDeltasAndCurveEval",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FMorphTargetPopulateDeltasAndCurveEvalTest::RunTest(const FString& Parameters)
{
	using namespace UE::MorphTarget::Tests;

	TArray<FSkelMeshSection> Sections;
	{
		FSkelMeshSection& Section0 = Sections.AddDefaulted_GetRef();
		Section0.BaseVertexIndex = 0;
		Section0.NumVertices = 4;

		FSkelMeshSection& Section1 = Sections.AddDefaulted_GetRef();
		Section1.BaseVertexIndex = 4;
		Section1.NumVertices = 4;
	}

	FMorphTargetLODModel LodModel;
	LodModel.SectionIndices = { 0, 1 };

	const FMorphTargetDelta UnsortedDeltas[] =
	{
		{ FVector3f(0.0f, 0.0f, 5.0f), FVector3f::ZeroVector, 6u },
		{ FVector3f::ZeroVector, FVector3f::ZeroVector, 1u },
		{ FVector3f(2.0f, 0.0f, 0.0f), FVector3f::ZeroVector, 4u },
	};
	UE::MorphTargetBuild::PopulateDeltas(LodModel, UnsortedDeltas, Sections, false, true);

	TestEqual(TEXT("Threshold filtered out zero delta"), LodModel.Vertices.Num(), 2);
	TestEqual(TEXT("NumVertices matches filtered delta count"), LodModel.NumVertices, 2);
	TestTrue(TEXT("bGeneratedByEngine set"), LodModel.bGeneratedByEngine);
	if (LodModel.Vertices.Num() == 2)
	{
		TestEqual(TEXT("Deltas sorted ascending by SourceIdx (first)"), LodModel.Vertices[0].SourceIdx, 4u);
		TestEqual(TEXT("Deltas sorted ascending by SourceIdx (second)"), LodModel.Vertices[1].SourceIdx, 6u);
	}
	TestEqual(TEXT("Stale section 0 cleared and section 1 recorded"), LodModel.SectionIndices.Num(), 1);
	if (LodModel.SectionIndices.Num() == 1)
	{
		TestEqual(TEXT("Section 1 recorded"), LodModel.SectionIndices[0], 1);
	}

	// Self-aliasing: repopulating from a view into LodModel.Vertices must remain valid and preserve NumBaseMeshVerts.
	UE::MorphTargetBuild::PopulateDeltas(LodModel, LodModel.Vertices, Sections, false, false);
	TestEqual(TEXT("Self-aliased PopulateDeltas preserves filtered vertex count"), LodModel.Vertices.Num(), 2);
	TestEqual(TEXT("Self-aliased PopulateDeltas preserves NumBaseMeshVerts"), LodModel.NumBaseMeshVerts, 3);
	if (LodModel.Vertices.Num() == 2)
	{
		TestEqual(TEXT("Self-aliased delta 0 SourceIdx preserved"), LodModel.Vertices[0].SourceIdx, 4u);
		TestEqual(TEXT("Self-aliased delta 1 SourceIdx preserved"), LodModel.Vertices[1].SourceIdx, 6u);
	}

	USkeletalMesh* Mesh = MakeTwoLodMorphedMesh();
	const int32 SmileIndex = Mesh->FindMorphTargetIndex(FName("Smile"));
	const int32 BlinkIndex = Mesh->FindMorphTargetIndex(FName("Blink"));
	if (!TestTrue(TEXT("Valid Smile and Blink indices"), SmileIndex != INDEX_NONE && BlinkIndex != INDEX_NONE))
	{
		return false;
	}

	const float MaxBlendWeight = UE::SkeletalRender::Settings::GetMorphTargetMaxBlendWeight();
	const float ExpectedSmileWeight = FMath::Clamp(0.75f, -MaxBlendWeight, MaxBlendWeight);
	const float ExpectedBlinkWeight = FMath::Clamp(-0.4f, -MaxBlendWeight, MaxBlendWeight);

	TMap<FName, float> Curves;
	Curves.Add(FName("Smile"), 0.75f);
	Curves.Add(FName("Blink"), -0.4f);
	Curves.Add(FName("NonExistent"), 1.0f);

	FMorphTargetWeightMap ActiveMorphs;
	TArray<float> Weights;
	FAnimationRuntime::AppendActiveMorphTargets(Mesh, Curves, ActiveMorphs, Weights);

	TestEqual(TEXT("Weights sized to mesh morph count"), Weights.Num(), Mesh->GetNumMorphTargets());
	TestEqual(TEXT("Two active morphs populated"), ActiveMorphs.Num(), 2);
	TestEqual(TEXT("Smile weight evaluated"), Weights[SmileIndex], ExpectedSmileWeight);
	TestEqual(TEXT("Negative Blink weight evaluated"), Weights[BlinkIndex], ExpectedBlinkWeight);

	Curves[FName("Smile")] = 0.0f;
	FAnimationRuntime::AppendActiveMorphTargets(Mesh, Curves, ActiveMorphs, Weights);
	TestEqual(TEXT("Zeroed Smile curve clears weight"), Weights[SmileIndex], 0.0f);

	return true;
}

/**
 * Verifies legacy UMorphTarget::Serialize load staging, USkeletalMesh::BeginPostLoadInternal migration from
 * MorphTargets_DEPRECATED onto FSkeletalMeshLODModel, non-UObject RenameMorphTarget names, and zero-UMorphTarget-export
 * package save/reload round-trip.
 */
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FMorphTargetLegacyPackageMigrationAndSaveTest,
	"System.Engine.SkinnedMesh.MorphTarget.LegacyPackageMigrationAndSave",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FMorphTargetLegacyPackageMigrationAndSaveTest::RunTest(const FString& Parameters)
{
	using namespace UE::MorphTarget::Tests;

	FlushAsyncLoading();

	USkeletalMesh* Mesh = MakeTwoLodMorphedMesh();
	Mesh->ClearFlags(RF_Transactional);
	FSkeletalMeshModel* ImportedModel = Mesh->GetImportedModel();
	if (!TestNotNull(TEXT("Mesh has imported model"), ImportedModel) || !TestEqual(TEXT("Mesh has 2 LODs"), ImportedModel->LODModels.Num(), 2))
	{
		return false;
	}

	const FMorphTargetLODModel* ExpectedSmileLod0Ptr = ImportedModel->LODModels[0].MorphTargets.Find(FName("Smile"));
	const FMorphTargetLODModel* ExpectedSmileLod1Ptr = ImportedModel->LODModels[1].MorphTargets.Find(FName("Smile"));
	const FMorphTargetLODModel* ExpectedBlinkLod0Ptr = ImportedModel->LODModels[0].MorphTargets.Find(FName("Blink"));
	if (!TestTrue(TEXT("Baseline morph LOD models exist"), ExpectedSmileLod0Ptr != nullptr && ExpectedSmileLod1Ptr != nullptr && ExpectedBlinkLod0Ptr != nullptr) 
		|| ExpectedSmileLod0Ptr == nullptr || ExpectedSmileLod1Ptr == nullptr || ExpectedBlinkLod0Ptr == nullptr)
	{
		return false;
	}

	TArray<FMorphTargetLODModel> SmileLegacyModels = { *ExpectedSmileLod0Ptr, *ExpectedSmileLod1Ptr };
	TArray<FMorphTargetLODModel> BlinkLegacyModels = { *ExpectedBlinkLod0Ptr };

	// Strip MeshDescriptions and clear struct morph storage so PostLoad must rely purely on MorphTargets_DEPRECATED migration.
	Mesh->ClearMeshDescriptionAndBulkData(0);
	Mesh->ClearMeshDescriptionAndBulkData(1);
	ImportedModel->LODModels[0].MorphTargets.Empty();
	ImportedModel->LODModels[1].MorphTargets.Empty();
	Mesh->SetMorphTargetNames({});
	TestEqual(TEXT("Cleared mesh has 0 morph targets before legacy migration"), Mesh->GetNumMorphTargets(), 0);

	auto SerializeAndLoadLegacyMorph = [this](UMorphTarget* TargetMorph, TArray<FMorphTargetLODModel>& InModels, int32 FortniteMainVersion) -> bool
	{
		FCustomVersionContainer CustomVersions;
		CustomVersions.SetVersion(FEditorObjectVersion::GUID, FEditorObjectVersion::LatestVersion, FName("EditorObjectVersion"));
		CustomVersions.SetVersion(FFortniteMainBranchObjectVersion::GUID, FortniteMainVersion, FName("FortniteMain"));
		CustomVersions.SetVersion(FUE5SpecialProjectStreamObjectVersion::GUID, FUE5SpecialProjectStreamObjectVersion::LatestVersion, FName("UE5SpecialProjectStream"));

		TArray<uint8> LegacyBytes;
		{
			FMemoryWriter RawWriter(LegacyBytes, true);
			FObjectAndNameAsStringProxyArchive Writer(RawWriter, false);
			Writer.SetCustomVersions(CustomVersions);
			TargetMorph->UObject::Serialize(Writer);
			if (FortniteMainVersion < FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage)
			{
				FStripDataFlags StripFlags(Writer);
				bool bCooked = false;
				Writer << bCooked;
				Writer << InModels;
			}
		}

		FMemoryReader RawReader(LegacyBytes, true);
		FObjectAndNameAsStringProxyArchive Reader(RawReader, false);
		Reader.SetCustomVersions(CustomVersions);
		TargetMorph->Serialize(Reader);
		return TestFalse(TEXT("Legacy UMorphTarget::Serialize had no archive error"), Reader.IsError())
			&& TestTrue(TEXT("Legacy UMorphTarget::Serialize consumed exact stream length"), Reader.AtEnd());
	};

	UMorphTarget* LegacySmile = NewObject<UMorphTarget>(Mesh, FName("Smile"), RF_Public | RF_Standalone);
	UMorphTarget* LegacyBlink = NewObject<UMorphTarget>(Mesh, FName("Blink"), RF_Public | RF_Standalone);
	UMorphTarget* PostCutoverStub = NewObject<UMorphTarget>(GetTransientPackage(), FName("Stub"), RF_Transient);
	ON_SCOPE_EXIT
	{
		for (UMorphTarget* LegacyObj : { LegacySmile, LegacyBlink })
		{
			if (IsValid(LegacyObj))
			{
				LegacyObj->ClearFlags(RF_Standalone | RF_Public);
				LegacyObj->SetFlags(RF_Transient);
			}
		}
	};

	if (!SerializeAndLoadLegacyMorph(LegacySmile, SmileLegacyModels, FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage - 1)
		|| !SerializeAndLoadLegacyMorph(LegacyBlink, BlinkLegacyModels, FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage - 1)
		|| !SerializeAndLoadLegacyMorph(PostCutoverStub, SmileLegacyModels, FFortniteMainBranchObjectVersion::MorphTargetNonUObjectStorage))
	{
		return false;
	}

	TestEqual(TEXT("Pre-cutover Smile staged 2 LOD models"), LegacySmile->GetLegacyLoadedMorphLODModels().Num(), 2);
	TestEqual(TEXT("Pre-cutover Blink staged 1 LOD model"), LegacyBlink->GetLegacyLoadedMorphLODModels().Num(), 1);
	TestTrue(TEXT("Post-cutover UMorphTarget::Serialize stages no legacy models"), PostCutoverStub->GetLegacyLoadedMorphLODModels().IsEmpty());

	// UHT strips the _DEPRECATED C++ suffix from the reflected FProperty name and sets CPF_Deprecated so old "MorphTargets" tags deserialize automatically.
	FArrayProperty* DeprecatedProp = FindFProperty<FArrayProperty>(USkeletalMesh::StaticClass(), FName("MorphTargets"));
	if (!TestNotNull(TEXT("Found deprecated MorphTargets UPROPERTY"), DeprecatedProp)
		|| !TestTrue(TEXT("MorphTargets UPROPERTY carries CPF_Deprecated"), DeprecatedProp->HasAnyPropertyFlags(CPF_Deprecated)))
	{
		return false;
	}

	FObjectPropertyBase* InnerObjProp = CastFieldChecked<FObjectPropertyBase>(DeprecatedProp->Inner);
	{
		FScriptArrayHelper DeprecatedArray(DeprecatedProp, DeprecatedProp->ContainerPtrToValuePtr<void>(Mesh));
		DeprecatedArray.EmptyAndAddValues(2);
		InnerObjProp->SetObjectPropertyValue(DeprecatedArray.GetRawPtr(0), LegacySmile);
		InnerObjProp->SetObjectPropertyValue(DeprecatedArray.GetRawPtr(1), LegacyBlink);
	}

	Mesh->PostLoad();
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });

	{
		FScriptArrayHelper DeprecatedArray(DeprecatedProp, DeprecatedProp->ContainerPtrToValuePtr<void>(Mesh));
		TestEqual(TEXT("MorphTargets_DEPRECATED emptied during PostLoad"), DeprecatedArray.Num(), 0);
	}
	TestTrue(TEXT("LegacySmile staging array emptied after harvest"), LegacySmile->GetLegacyLoadedMorphLODModels().IsEmpty());
	TestTrue(TEXT("LegacyBlink staging array emptied after harvest"), LegacyBlink->GetLegacyLoadedMorphLODModels().IsEmpty());
	TestTrue(TEXT("LegacySmile marked RF_Transient and stripped of RF_Public|RF_Standalone"), LegacySmile->HasAnyFlags(RF_Transient) && !LegacySmile->HasAnyFlags(RF_Public | RF_Standalone));
	TestTrue(TEXT("LegacyBlink marked RF_Transient and stripped of RF_Public|RF_Standalone"), LegacyBlink->HasAnyFlags(RF_Transient) && !LegacyBlink->HasAnyFlags(RF_Public | RF_Standalone));

	auto DoVectorsMatchOrBothNaN = [](const FVector3f& ActualVec, const FVector3f& ExpectedVec) -> bool
	{
		for (int32 ComponentIndex = 0; ComponentIndex < 3; ++ComponentIndex)
		{
			const float ActualVal = ActualVec[ComponentIndex];
			const float ExpectedVal = ExpectedVec[ComponentIndex];
			if (!(FMath::IsNaN(ActualVal) && FMath::IsNaN(ExpectedVal))
				&& !FMath::IsNearlyEqual(ActualVal, ExpectedVal, UE_KINDA_SMALL_NUMBER))
			{
				return false;
			}
		}
		return true;
	};

	auto CheckMorphDeltasMatch = [this, DoVectorsMatchOrBothNaN](
		const TCHAR* Label,
		const FMorphTargetLODModel* ActualModel,
		const FMorphTargetLODModel& ExpectedModel,
		bool bCheckTangents)
	{
		if (!TestNotNull(Label, ActualModel))
		{
			return;
		}
		if (!TestEqual(FString::Printf(TEXT("%s vertex count"), Label), ActualModel->Vertices.Num(), ExpectedModel.Vertices.Num()))
		{
			return;
		}
		for (int32 Index = 0; Index < ExpectedModel.Vertices.Num(); ++Index)
		{
			const FMorphTargetDelta& ActualDelta = ActualModel->Vertices[Index];
			const FMorphTargetDelta& ExpectedDelta = ExpectedModel.Vertices[Index];
			TestEqual(FString::Printf(TEXT("%s[%d] SourceIdx"), Label, Index), ActualDelta.SourceIdx, ExpectedDelta.SourceIdx);
			if (!DoVectorsMatchOrBothNaN(ActualDelta.PositionDelta, ExpectedDelta.PositionDelta))
			{
				AddError(FString::Printf(TEXT("%s[%d] PositionDelta mismatch: actual=%s expected=%s"),
					Label, Index, *ActualDelta.PositionDelta.ToString(), *ExpectedDelta.PositionDelta.ToString()));
			}
			if (bCheckTangents && !DoVectorsMatchOrBothNaN(ActualDelta.TangentZDelta, ExpectedDelta.TangentZDelta))
			{
				AddError(FString::Printf(TEXT("%s[%d] TangentZDelta mismatch: actual=%s expected=%s"),
					Label, Index, *ActualDelta.TangentZDelta.ToString(), *ExpectedDelta.TangentZDelta.ToString()));
			}
		}
	};

	TestEqual(TEXT("Migrated mesh has 2 morph targets"), Mesh->GetNumMorphTargets(), 2);
	TestEqual(TEXT("Migrated Smile index is 0"), Mesh->FindMorphTargetIndex(FName("Smile")), 0);
	TestEqual(TEXT("Migrated Blink index is 1"), Mesh->FindMorphTargetIndex(FName("Blink")), 1);
	CheckMorphDeltasMatch(TEXT("MigratedSmileLod0"), ImportedModel->LODModels[0].MorphTargets.Find(FName("Smile")), SmileLegacyModels[0], true);
	CheckMorphDeltasMatch(TEXT("MigratedSmileLod1"), ImportedModel->LODModels[1].MorphTargets.Find(FName("Smile")), SmileLegacyModels[1], true);
	CheckMorphDeltasMatch(TEXT("MigratedBlinkLod0"), ImportedModel->LODModels[0].MorphTargets.Find(FName("Blink")), BlinkLegacyModels[0], true);
	TestFalse(TEXT("Migrated LOD 1 omits Blink"), ImportedModel->LODModels[1].MorphTargets.Contains(FName("Blink")));

	TestFalse(TEXT("RenameMorphTarget rejects semicolon delimiter"), Mesh->GetPartial<FSkeletalMeshBuildData>().RenameMorphTarget(FName("Smile"), FName("Smile;Left")));
	// Verify RenameMorphTarget accepts punctuation previously rejected by UObject::IsValidObjectName.
	const FName PunctuatedSmileName("Smile.Left:01");
	TestTrue(TEXT("RenameMorphTarget accepts non-UObject name"), Mesh->GetPartial<FSkeletalMeshBuildData>().RenameMorphTarget(FName("Smile"), PunctuatedSmileName));
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ Mesh });
	TestEqual(TEXT("Punctuated morph target preserved index 0"), Mesh->FindMorphTargetIndex(PunctuatedSmileName), 0);

	const FString RunSuffix = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString PackagePath = FString::Printf(TEXT("/Temp/MorphTargetPhase5MigrationSaveTest_%s"), *RunSuffix);
	const FString ReloadPackagePath = FString::Printf(TEXT("/Temp/MorphTargetPhase5MigrationReloadTest_%s"), *RunSuffix);
	const FString PackageFilename = FPackageName::LongPackageNameToFilename(PackagePath, FPackageName::GetAssetPackageExtension());
	const FString ReloadPackageFilename = FPackageName::LongPackageNameToFilename(ReloadPackagePath, FPackageName::GetAssetPackageExtension());
	ON_SCOPE_EXIT
	{
		for (const FString& CleanupPath : { PackagePath, ReloadPackagePath })
		{
			if (UPackage* ExistingPackage = FindObject<UPackage>(nullptr, *CleanupPath))
			{
				TArray<UObject*> PackageObjects;
				GetObjectsWithPackage(ExistingPackage, PackageObjects, EGetObjectsFlags::IncludeNestedObjects);
				for (UObject* Obj : PackageObjects)
				{
					Obj->ClearFlags(RF_Standalone);
				}
				ExistingPackage->ClearFlags(RF_Standalone);
				ResetLoaders(ExistingPackage);
			}
		}
		IFileManager::Get().Delete(*PackageFilename, false, true, true);
		IFileManager::Get().Delete(*ReloadPackageFilename, false, true, true);
	};

	UPackage* SavePkg = CreatePackage(*PackagePath);
	SavePkg->MarkAsFullyLoaded();
	USkeleton* Skeleton = Mesh->GetPartial<FSkeletalMeshEngineData>().GetSkeleton();
	Skeleton->Rename(TEXT("SavedSkeleton"), SavePkg, REN_DontCreateRedirectors | REN_NonTransactional);
	Skeleton->ClearFlags(RF_Transient);
	Skeleton->SetFlags(RF_Public);
	Mesh->Rename(TEXT("SavedMorphedMesh"), SavePkg, REN_DontCreateRedirectors | REN_NonTransactional);
	Mesh->ClearFlags(RF_Transient);
	Mesh->SetFlags(RF_Public | RF_Standalone);

	FSavePackageArgs SaveArgs;
	SaveArgs.TopLevelFlags = RF_Standalone;
	const bool bSaved = UPackage::SavePackage(SavePkg, Mesh, *PackageFilename, SaveArgs);
	if (!TestTrue(TEXT("Saved migrated USkeletalMesh package to disk"), bSaved))
	{
		return false;
	}

	if (!TestEqual(TEXT("Copied saved package file to fresh reload path"), IFileManager::Get().Copy(*ReloadPackageFilename, *PackageFilename), static_cast<uint32>(COPY_OK)))
	{
		return false;
	}

	UPackage* ReloadedPkg = LoadPackage(nullptr, *ReloadPackagePath, LOAD_None);
	if (!TestNotNull(TEXT("Reloaded saved USkeletalMesh package from disk"), ReloadedPkg)
		|| !TestNotEqual(TEXT("Reloaded into a distinct UPackage instance"), ReloadedPkg, SavePkg))
	{
		return false;
	}

	TArray<UObject*> ReloadedObjects;
	GetObjectsWithPackage(ReloadedPkg, ReloadedObjects, EGetObjectsFlags::IncludeNestedObjects);
	int32 ReloadedUMorphTargetCount = 0;
	for (UObject* Obj : ReloadedObjects)
	{
		if (Obj && Obj->IsA<UMorphTarget>())
		{
			++ReloadedUMorphTargetCount;
		}
	}
	TestEqual(TEXT("Reloaded package contains zero UMorphTarget objects"), ReloadedUMorphTargetCount, 0);

	USkeletalMesh* ReloadedMesh = FindObject<USkeletalMesh>(ReloadedPkg, TEXT("SavedMorphedMesh"));
	if (!TestNotNull(TEXT("Found ReloadedMesh in package"), ReloadedMesh))
	{
		return false;
	}
	FSkinnedAssetCompilingManager::Get().FinishCompilation({ ReloadedMesh });

	TestEqual(TEXT("Reloaded mesh preserved 2 morph targets"), ReloadedMesh->GetNumMorphTargets(), 2);
	TestEqual(TEXT("Reloaded mesh preserved punctuated morph at index 0"), ReloadedMesh->FindMorphTargetIndex(PunctuatedSmileName), 0);
	TestEqual(TEXT("Reloaded mesh preserved Blink at index 1"), ReloadedMesh->FindMorphTargetIndex(FName("Blink")), 1);

	const FSkeletalMeshModel* ReloadedModel = ReloadedMesh->GetImportedModel();
	if (TestNotNull(TEXT("Reloaded mesh has imported model"), ReloadedModel) && TestEqual(TEXT("Reloaded model has 2 LODs"), ReloadedModel->LODModels.Num(), 2))
	{
		// SavePackage reconstructs cleared MeshDescriptions via FSkeletalMeshLODModel::GetMeshDescription (which omits non-USD morph normal attributes),
		// so verify exact SourceIdx and PositionDelta round-trip across save/reload while full TangentZDelta preservation is verified on migration above.
		CheckMorphDeltasMatch(TEXT("ReloadedSmileLod0"), ReloadedModel->LODModels[0].MorphTargets.Find(PunctuatedSmileName), SmileLegacyModels[0], false);
		CheckMorphDeltasMatch(TEXT("ReloadedSmileLod1"), ReloadedModel->LODModels[1].MorphTargets.Find(PunctuatedSmileName), SmileLegacyModels[1], false);
		CheckMorphDeltasMatch(TEXT("ReloadedBlinkLod0"), ReloadedModel->LODModels[0].MorphTargets.Find(FName("Blink")), BlinkLegacyModels[0], false);
		TestFalse(TEXT("Reloaded LOD 1 omits sparse Blink"), ReloadedModel->LODModels[1].MorphTargets.Contains(FName("Blink")));
	}

	const FSkeletalMeshRenderData* ReloadedRenderData = ReloadedMesh->GetResourceForRendering();
	if (TestNotNull(TEXT("Reloaded mesh has render data"), ReloadedRenderData) && TestEqual(TEXT("Reloaded render data has 2 LODs"), ReloadedRenderData->LODRenderData.Num(), 2))
	{
		const FSkeletalMeshLODInfo* ReloadedLod0Info = ReloadedMesh->GetLODInfo(0);
		const float PositionPrecision = UE::MorphTargetVertexCodec::ComputePositionPrecision(
			ReloadedLod0Info ? ReloadedLod0Info->MorphTargetPositionErrorTolerance : 20.0f);
		int32 IteratedDeltaCount = 0;
		bool bAllDecodedDeltasMatch = true;
		for (FMorphTargetDeltaIterator It = ReloadedRenderData->LODRenderData[0].GetMorphTargetDeltaIterator(0); !It.AtEnd(); ++It)
		{
			const FMorphTargetDelta& Decoded = *It;
			if (!SmileLegacyModels[0].Vertices.IsValidIndex(IteratedDeltaCount)
				|| Decoded.SourceIdx != SmileLegacyModels[0].Vertices[IteratedDeltaCount].SourceIdx
				|| !Decoded.PositionDelta.Equals(SmileLegacyModels[0].Vertices[IteratedDeltaCount].PositionDelta, PositionPrecision))
			{
				bAllDecodedDeltasMatch = false;
			}
			++IteratedDeltaCount;
		}
		TestEqual(TEXT("Reloaded render data decodes all LOD 0 Smile deltas"), IteratedDeltaCount, SmileLegacyModels[0].Vertices.Num());
		TestTrue(TEXT("Reloaded render data decoded LOD 0 Smile indices and positions accurately"), bAllDecodedDeltasMatch);
	}

	USkeletalMesh* DuplicatedMesh = DuplicateObject<USkeletalMesh>(ReloadedMesh, GetTransientPackage());
	if (TestNotNull(TEXT("Duplicated ReloadedMesh"), DuplicatedMesh))
	{
		FSkinnedAssetCompilingManager::Get().FinishCompilation({ DuplicatedMesh });
		const FSkeletalMeshRenderData* DuplicatedRenderData = DuplicatedMesh->GetResourceForRendering();
		if (TestNotNull(TEXT("Duplicated mesh has render data"), DuplicatedRenderData)
			&& TestEqual(TEXT("Duplicated render data has 2 LODs"), DuplicatedRenderData->LODRenderData.Num(), 2))
		{
			TestEqual(TEXT("Duplicated mesh preserved LOD 0 MorphTargetMetadata"), DuplicatedRenderData->LODRenderData[0].MorphTargetMetadata.Num(), 2);
			TestTrue(TEXT("Duplicated mesh preserved LOD 0 Smile metadata"), DuplicatedRenderData->LODRenderData[0].HasMorphTargetData(0));
			int32 DuplicatedDeltaCount = 0;
			for (FMorphTargetDeltaIterator It = DuplicatedRenderData->LODRenderData[0].GetMorphTargetDeltaIterator(0); !It.AtEnd(); ++It)
			{
				++DuplicatedDeltaCount;
			}
			TestEqual(TEXT("Duplicated mesh preserved LOD 0 morph vertex buffer deltas"), DuplicatedDeltaCount, SmileLegacyModels[0].Vertices.Num());
		}
	}

	return true;
}
#endif // WITH_EDITOR

#endif // WITH_DEV_AUTOMATION_TESTS
