// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/SkinnedAssetCommon.h"
#include "Math/Vector2DHalf.h"
#include "Misc/AutomationTest.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshMerge.h"
#include "Tests/SkeletalMeshMergeTestMesh.h"
#include "UObject/Package.h"

namespace UE::SkeletalMeshMergeTests
{
	constexpr int32 NumSourceVertices = 3;
	constexpr int32 NumSourceUVs = 2;

	/** The UV written to a source. The values have more digits than 16 bits can hold, and differ for every mesh, vertex and channel. */
	static FVector2f GetSourceUV(int32 MeshIdx, int32 VertexIdx, int32 UVIdx)
	{
		const float Offset = static_cast<float>(MeshIdx * 100 + VertexIdx * 10 + UVIdx);
		return FVector2f(Offset + 0.123456f, -Offset - 0.654321f);
	}

	static FVector2f RoundToHalf(const FVector2f& UV)
	{
		return FVector2f(FVector2DHalf(UV));
	}

	struct FTestSkeleton
	{
		FTestSkeleton()
			: Skeleton(NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient))
		{
			FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
			Modifier.Add(FMeshBoneInfo(FName(TEXT("Root")), TEXT("Root"), INDEX_NONE), FTransform::Identity);
		}

		USkeleton* Skeleton;
		FReferenceSkeleton RefSkeleton;
	};

	/**
	 * Makes a mesh with one triangle in each LOD. bFullPrecisionPerLOD sets the UV format of each LOD. The build settings ask for the same
	 * format, or for the other one with bOppositeBuildSetting.
	 */
	static USkeletalMesh* MakeSourceMesh(const FTestSkeleton& TestSkeleton, int32 MeshIdx, TConstArrayView<bool> bFullPrecisionPerLOD, bool bOppositeBuildSetting)
	{
		TArray<TArray<FBoneIndexType>> BoneMaps;
		TArray<uint16> WeightedMapSlots;
		BoneMaps.Init({ 0 }, bFullPrecisionPerLOD.Num());
		WeightedMapSlots.Init(0, bFullPrecisionPerLOD.Num());
		USkeletalMesh* Mesh = MakeMergeSourceMesh(TestSkeleton.Skeleton, TestSkeleton.RefSkeleton, BoneMaps, WeightedMapSlots, /* bUnified */ false);

		for (int32 LODIdx = 0; LODIdx < bFullPrecisionPerLOD.Num(); ++LODIdx)
		{
			const bool bFullPrecision = bFullPrecisionPerLOD[LODIdx];
			Mesh->GetLODInfo(LODIdx)->BuildSettings.bUseFullPrecisionUVs = bFullPrecision != bOppositeBuildSetting;

			FStaticMeshVertexBuffer& VertexBuffer = Mesh->GetResourceForRendering()->LODRenderData[LODIdx].StaticVertexBuffers.StaticMeshVertexBuffer;
			VertexBuffer.SetUseFullPrecisionUVs(bFullPrecision);
			VertexBuffer.Init(NumSourceVertices, NumSourceUVs, /* bNeedsCPUAccess */ true);

			for (int32 VertexIdx = 0; VertexIdx < NumSourceVertices; ++VertexIdx)
			{
				VertexBuffer.SetVertexTangents(VertexIdx, FVector3f::XAxisVector, FVector3f::YAxisVector, FVector3f::ZAxisVector);
				for (int32 UVIdx = 0; UVIdx < NumSourceUVs; ++UVIdx)
				{
					VertexBuffer.SetVertexUV(VertexIdx, UVIdx, GetSourceUV(MeshIdx, VertexIdx, UVIdx));
				}
			}
		}

		return Mesh;
	}

	/** Merges two sources, whose vertices end up one after the other in a single section. */
	static USkeletalMesh* Merge(
		FAutomationTestBase& Test,
		const FTestSkeleton& TestSkeleton,
		TConstArrayView<bool> bFullPrecisionPerLOD0,
		TConstArrayView<bool> bFullPrecisionPerLOD1,
		int32 StripTopLODs,
		const FSkelMeshMergeUVTransformMapping* UVTransforms = nullptr,
		bool bOppositeBuildSetting = false)
	{
		const TArray<USkeletalMesh*> Sources =
		{
			MakeSourceMesh(TestSkeleton, 0, bFullPrecisionPerLOD0, bOppositeBuildSetting),
			MakeSourceMesh(TestSkeleton, 1, bFullPrecisionPerLOD1, bOppositeBuildSetting)
		};

		USkeletalMesh* MergedMesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		MergedMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(TestSkeleton.Skeleton);

		const TArray<FSkelMeshMergeSectionMapping> NoSectionMapping;
		FSkeletalMeshMerge Merger(MergedMesh, Sources, NoSectionMapping, StripTopLODs, EMeshBufferAccess::ForceCPUAndGPU, UVTransforms);
		return Test.TestTrue(TEXT("The merge succeeds"), Merger.DoMerge()) ? MergedMesh : nullptr;
	}

	/** Checks the UV format of a merged LOD, and every UV in it. */
	static void CheckLOD(
		FAutomationTestBase& Test,
		const TCHAR* Case,
		const USkeletalMesh* MergedMesh,
		int32 LODIdx,
		bool bExpectFullPrecision,
		TFunctionRef<FVector2f(int32 MeshIdx, int32 VertexIdx, int32 UVIdx)> GetExpectedUV)
	{
		const FSkeletalMeshRenderData* RenderData = MergedMesh ? MergedMesh->GetResourceForRendering() : nullptr;
		if (!MergedMesh || !RenderData || !RenderData->LODRenderData.IsValidIndex(LODIdx))
		{
			Test.AddError(FString::Printf(TEXT("%s: LOD %d doesn't exist"), Case, LODIdx));
			return;
		}

		const FStaticMeshVertexBuffer& VertexBuffer = RenderData->LODRenderData[LODIdx].StaticVertexBuffers.StaticMeshVertexBuffer;
		Test.TestEqual(FString::Printf(TEXT("%s: LOD %d has full precision UVs"), Case, LODIdx), VertexBuffer.GetUseFullPrecisionUVs(), bExpectFullPrecision);
		Test.TestEqual(FString::Printf(TEXT("%s: LOD %d build setting matches its buffer"), Case, LODIdx),
			static_cast<bool>(MergedMesh->GetLODInfo(LODIdx)->BuildSettings.bUseFullPrecisionUVs), bExpectFullPrecision);

		if (!Test.TestEqual(FString::Printf(TEXT("%s: LOD %d vertices"), Case, LODIdx), static_cast<int32>(VertexBuffer.GetNumVertices()), 2 * NumSourceVertices)
			|| !Test.TestEqual(FString::Printf(TEXT("%s: LOD %d UV channels"), Case, LODIdx), static_cast<int32>(VertexBuffer.GetNumTexCoords()), NumSourceUVs))
		{
			return;
		}

		for (int32 MeshIdx = 0; MeshIdx < 2; ++MeshIdx)
		{
			for (int32 VertexIdx = 0; VertexIdx < NumSourceVertices; ++VertexIdx)
			{
				for (int32 UVIdx = 0; UVIdx < NumSourceUVs; ++UVIdx)
				{
					const FVector2f Actual = VertexBuffer.GetVertexUV(MeshIdx * NumSourceVertices + VertexIdx, UVIdx);
					const FVector2f Expected = GetExpectedUV(MeshIdx, VertexIdx, UVIdx);
					Test.TestTrue(
						FString::Printf(TEXT("%s: LOD %d mesh %d vertex %d UV %d is %s, expected %s"), Case, LODIdx, MeshIdx, VertexIdx, UVIdx, *Actual.ToString(), *Expected.ToString()),
						Actual == Expected);
				}
			}
		}
	}
} // namespace UE::SkeletalMeshMergeTests

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkeletalMeshMergeUVPrecisionTest,
	"System.Engine.SkeletalMesh.Merge.UVPrecision",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshMergeUVPrecisionTest::RunTest(const FString& Parameters)
{
	using namespace UE::SkeletalMeshMergeTests;

	const FTestSkeleton TestSkeleton;

	const auto HalfUV = [](int32 MeshIdx, int32 VertexIdx, int32 UVIdx)
	{
		return RoundToHalf(GetSourceUV(MeshIdx, VertexIdx, UVIdx));
	};

	const auto FullUV = [](int32 MeshIdx, int32 VertexIdx, int32 UVIdx)
	{
		return GetSourceUV(MeshIdx, VertexIdx, UVIdx);
	};

	// Two 16-bit sources give a 16-bit mesh.
	CheckLOD(*this, TEXT("16-bit"), Merge(*this, TestSkeleton, { false }, { false }, 0), 0, false, HalfUV);

	// Two full precision sources keep every digit.
	CheckLOD(*this, TEXT("Full"), Merge(*this, TestSkeleton, { true }, { true }, 0), 0, true, FullUV);

	// Each source is read in its own format, in either order.
	CheckLOD(*this, TEXT("Full and 16-bit"), Merge(*this, TestSkeleton, { true }, { false }, 0), 0, true,
		[&](int32 MeshIdx, int32 VertexIdx, int32 UVIdx)
		{
			return MeshIdx == 0 ? FullUV(MeshIdx, VertexIdx, UVIdx) : HalfUV(MeshIdx, VertexIdx, UVIdx);
		});
	CheckLOD(*this, TEXT("16-bit and full"), Merge(*this, TestSkeleton, { false }, { true }, 0), 0, true,
		[&](int32 MeshIdx, int32 VertexIdx, int32 UVIdx)
		{
			return MeshIdx == 0 ? HalfUV(MeshIdx, VertexIdx, UVIdx) : FullUV(MeshIdx, VertexIdx, UVIdx);
		});

	// Each LOD has its own format.
	{
		const USkeletalMesh* MergedMesh = Merge(*this, TestSkeleton, { true, false }, { true, false }, 0);
		CheckLOD(*this, TEXT("Full then 16-bit"), MergedMesh, 0, true, FullUV);
		CheckLOD(*this, TEXT("Full then 16-bit"), MergedMesh, 1, false, HalfUV);
	}

	// The format comes from the LOD that is merged, not from the stripped one.
	CheckLOD(*this, TEXT("Stripped 16-bit"), Merge(*this, TestSkeleton, { false, true }, { false, true }, 1), 0, true, FullUV);
	CheckLOD(*this, TEXT("Stripped full"), Merge(*this, TestSkeleton, { true, false }, { true, false }, 1), 0, false, HalfUV);

	// The format comes from the vertex buffers, not from what the build settings ask for.
	CheckLOD(*this, TEXT("16-bit, setting asks for full"), Merge(*this, TestSkeleton, { false }, { false }, 0, nullptr, true), 0, false, HalfUV);
	CheckLOD(*this, TEXT("Full, setting asks for 16-bit"), Merge(*this, TestSkeleton, { true }, { true }, 0, nullptr, true), 0, true, FullUV);

	// A UV transform is applied to the value read from the source. Scaling by two and adding one half is exact for these values in a double.
	{
		const FTransform UVTransform(FQuat::Identity, FVector(0.5, 0.5, 0.0), FVector(2.0, 2.0, 1.0));
		FSkelMeshMergeUVTransformMapping UVTransforms;
		UVTransforms.UVTransformsPerMesh.SetNum(2);
		UVTransforms.UVTransformsPerMesh[0].UVTransforms = { UVTransform };

		CheckLOD(*this, TEXT("Transformed"), Merge(*this, TestSkeleton, { true }, { false }, 0, &UVTransforms), 0, true,
			[&](int32 MeshIdx, int32 VertexIdx, int32 UVIdx)
			{
				if (MeshIdx == 1)
				{
					return HalfUV(MeshIdx, VertexIdx, UVIdx);
				}

				const FVector2f UV = FullUV(MeshIdx, VertexIdx, UVIdx);
				return UVIdx == 0 ? FVector2f(FVector2D(UV) * 2.0 + FVector2D(0.5, 0.5)) : UV;
			});
	}

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
