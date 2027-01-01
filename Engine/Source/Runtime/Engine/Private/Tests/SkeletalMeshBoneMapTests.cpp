// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "CoreTypes.h"

#if WITH_DEV_AUTOMATION_TESTS

#include "Animation/Skeleton.h"
#include "Engine/SkeletalMesh.h"
#include "Misc/AutomationTest.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderData.h"
#include "Rendering/SkeletalMeshRenderDataInputs.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshEngineData.h"
#include "SkeletalMeshMerge.h"
#include "Tests/SkeletalMeshMergeTestMesh.h"
#include "UObject/Package.h"

#if WITH_EDITOR
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Serialization/ArchiveSavePackageDataBuffer.h"
#endif

namespace
{
	static FSkelMeshBoneMap MakeBoneMap(TConstArrayView<FBoneIndexType> Bones)
	{
		return FSkelMeshBoneMap(Bones);
	}

	static USkeletalMesh* MakeTestSkeletalMesh(int32 NumLODs)
	{
		USkeletalMesh* Mesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		for (int32 LODIdx = 0; LODIdx < NumLODs; ++LODIdx)
		{
			Mesh->AddLODInfo();
		}

		return Mesh;
	}

	static FSkeletalMeshLODRenderData* MakeTestLOD(
		const TArray<TArray<FBoneIndexType>>& SectionBones,
		bool bUnifiedBoneMap,
		const FSkelMeshBoneMap* SharedUnifiedMap = nullptr)
	{
		FSkeletalMeshLODRenderData* LOD = new FSkeletalMeshLODRenderData();
		const bool bNeedsCPUAccess = true;
		LOD->StaticVertexBuffers.PositionVertexBuffer.Init(1, bNeedsCPUAccess);
		LOD->StaticVertexBuffers.StaticMeshVertexBuffer.Init(1, 1, bNeedsCPUAccess);
		LOD->SkinWeightVertexBuffer.SetNeedsCPUAccess(bNeedsCPUAccess);
		LOD->SkinWeightVertexBuffer.SetMaxBoneInfluences(1);

		TArray<FSkinWeightInfo> Weights;
		FSkinWeightInfo& VertexWeight = Weights.AddZeroed_GetRef();
		VertexWeight.InfluenceBones[0] = 0;
		VertexWeight.InfluenceWeights[0] = MAX_uint16;
		LOD->SkinWeightVertexBuffer = Weights;

		TArray<uint32> Indices = { 0, 0, 0 };
		LOD->MultiSizeIndexContainer.RebuildIndexBuffer(sizeof(uint16), Indices);

		for (int32 SectionIdx = 0; SectionIdx < SectionBones.Num(); ++SectionIdx)
		{
			FSkelMeshRenderSection& Section = LOD->RenderSections.AddDefaulted_GetRef();
			Section.MaterialIndex = static_cast<uint16>(SectionIdx);
			Section.BaseIndex = 0;
			Section.NumTriangles = 1;
			Section.BaseVertexIndex = 0;
			Section.NumVertices = 1;
			Section.MaxBoneInfluences = 1;
			Section.bUnifiedBoneMap = bUnifiedBoneMap;
			Section.BoneMap = (SharedUnifiedMap != nullptr)
				? *SharedUnifiedMap
				: FSkelMeshBoneMap(SectionBones[SectionIdx]);
		}

		LOD->RequiredBones = { 0 };
		LOD->ActiveBoneIndices = { 0 };
		return LOD;
	}
} // namespace

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkeletalMeshBoneMapSharingAndArchiveTest,
	"System.Engine.SkeletalMesh.BoneMap.SharingAndArchive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBoneMapSharingAndArchiveTest::RunTest(const FString& Parameters)
{
	FSkelMeshBoneMap Empty;
	TestTrue(TEXT("Default map is empty"), Empty.IsEmpty());
	TestEqual(TEXT("Default map num is 0"), Empty.Num(), 0);
	TestNull(TEXT("Default map data is null"), Empty.GetData());
	TestEqual(TEXT("Default map allocated size is 0"), Empty.GetAllocatedSize(), static_cast<SIZE_T>(0));
	TestEqual(TEXT("Empty map Find returns INDEX_NONE"), Empty.Find(0), INDEX_NONE);
	TestFalse(TEXT("Empty map Contains returns false"), Empty.Contains(0));

	const TArray<FBoneIndexType> SourceBones = { 0, 3, 7, 12 };
	const FSkelMeshBoneMap MapA(SourceBones);
	const FSkelMeshBoneMap MapCopy = MapA;
	const FSkelMeshBoneMap MapDistinct(SourceBones);

	TestTrue(TEXT("Copy shares underlying storage"), MapA.IsSharedWith(MapCopy));
	TestFalse(TEXT("Distinct construction does not share storage"), MapA.IsSharedWith(MapDistinct));
	TestTrue(TEXT("Equal contents compare equal across distinct storage"), MapA == MapDistinct);
	TestEqual(TEXT("Find locates bone index"), MapA.Find(7), 2);
	TestTrue(TEXT("Contains returns true for present bone"), MapA.Contains(12));
	TestFalse(TEXT("Contains returns false for absent bone"), MapA.Contains(5));

	const TConstArrayView<FBoneIndexType> View = MapA;
	TestEqual(TEXT("TConstArrayView preserves element count"), View.Num(), 4);
	TestEqual(TEXT("TConstArrayView shares data pointer"), View.GetData(), MapA.GetData());

	TArray<FBoneIndexType> MovedBones = { 0, 3, 7, 12 };
	const FBoneIndexType* MovedDataPtr = MovedBones.GetData();
	const FSkelMeshBoneMap MapMoved(MoveTemp(MovedBones));
	TestEqual(TEXT("Move constructor adopts TArray allocation"), MapMoved.GetData(), MovedDataPtr);

	// FSkelMeshBoneMap archive format must be byte-identical to TArray<FBoneIndexType>.
	TArray<uint8> BoneMapBytes;
	{
		FMemoryWriter Writer(BoneMapBytes);
		FSkelMeshBoneMap CopyForSave = MapA;
		Writer << CopyForSave;
	}

	TArray<uint8> RawArrayBytes;
	{
		FMemoryWriter Writer(RawArrayBytes);
		TArray<FBoneIndexType> RawCopy = SourceBones;
		Writer << RawCopy;
	}

	TestEqual(TEXT("FSkelMeshBoneMap serializes identically to TArray<FBoneIndexType>"), BoneMapBytes, RawArrayBytes);

	FSkelMeshBoneMap LoadedMap;
	{
		FMemoryReader Reader(RawArrayBytes);
		Reader << LoadedMap;
	}

	TestTrue(TEXT("FSkelMeshBoneMap deserializes from raw TArray bytes"), LoadedMap == MapA);

	// Empty bone map must also serialize identically to an empty TArray<FBoneIndexType>.
	TArray<uint8> EmptyMapBytes;
	TArray<uint8> EmptyArrayBytes;
	{
		FMemoryWriter Writer(EmptyMapBytes);
		FSkelMeshBoneMap EmptySave;
		Writer << EmptySave;
	}

	{
		FMemoryWriter Writer(EmptyArrayBytes);
		TArray<FBoneIndexType> EmptyRaw;
		Writer << EmptyRaw;
	}

	TestEqual(TEXT("Empty FSkelMeshBoneMap serializes identically to empty TArray"), EmptyMapBytes, EmptyArrayBytes);

	// A section serialized without its LOD must roundtrip intact (ChaosOutfit compatibility).
	FSkelMeshRenderSection Section;
	Section.MaterialIndex = 2;
	Section.BaseVertexIndex = 4;
	Section.NumVertices = 8;
	Section.MaxBoneInfluences = 4;
	Section.bUnifiedBoneMap = true;
	Section.BoneMap = MapA;

	TArray<uint8> SectionBytes;
	FCustomVersionContainer SectionVersions;
	{
		FMemoryWriter Writer(SectionBytes);
		Section.Serialize(Writer, UE::SkeletalMeshRenderData::GetSectionSerializeParams(Writer));
		SectionVersions = Writer.GetCustomVersions();
	}

	FSkelMeshRenderSection LoadedSection;
	{
		FMemoryReader Reader(SectionBytes);
		Reader.SetCustomVersions(SectionVersions);
		LoadedSection.Serialize(Reader, UE::SkeletalMeshRenderData::GetSectionSerializeParams(Reader));
	}

	TestTrue(TEXT("Standalone section preserves bUnifiedBoneMap"), LoadedSection.bUnifiedBoneMap);
	TestTrue(TEXT("Standalone section preserves BoneMap contents"), LoadedSection.BoneMap == MapA);
	TestEqual(TEXT("Standalone section preserves MaterialIndex"), LoadedSection.MaterialIndex, static_cast<uint16>(2));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkeletalMeshBoneMapDeduplicateAndRemapTest,
	"System.Engine.SkeletalMesh.BoneMap.DeduplicateAndRemap",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBoneMapDeduplicateAndRemapTest::RunTest(const FString& Parameters)
{
	const TArray<FBoneIndexType> UnifiedBones = { 0, 2, 5, 9, 14 };

	// Pre-CL unified render data where each section holds its own copy of the identical map.
	const bool bUnified = true;
	FSkeletalMeshRenderData UnifiedRenderData;
	UnifiedRenderData.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bUnified));
	UnifiedRenderData.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bUnified));

	TestFalse(
		TEXT("Pre-deduplication sections start with distinct storage"),
		UnifiedRenderData.LODRenderData[0].RenderSections[0].BoneMap.IsSharedWith(UnifiedRenderData.LODRenderData[1].RenderSections[1].BoneMap));

	UnifiedRenderData.InitUnifiedBoneMapFromLODs();

	TestTrue(TEXT("InitUnifiedBoneMapFromLODs enables HasUnifiedBoneMap"), UnifiedRenderData.HasUnifiedBoneMap());
	TestEqual(TEXT("UnifiedBoneMap matches section count"), UnifiedRenderData.GetUnifiedBoneMap().Num(), UnifiedBones.Num());

	const FSkelMeshBoneMap CanonicalMap = UnifiedRenderData.LODRenderData[0].RenderSections[0].BoneMap;
	for (int32 LODIdx = 0; LODIdx < UnifiedRenderData.LODRenderData.Num(); ++LODIdx)
	{
		for (int32 SectionIdx = 0; SectionIdx < UnifiedRenderData.LODRenderData[LODIdx].RenderSections.Num(); ++SectionIdx)
		{
			TestTrue(
				FString::Printf(TEXT("LOD%d Section%d shares canonical bone map"), LODIdx, SectionIdx),
				UnifiedRenderData.LODRenderData[LODIdx].RenderSections[SectionIdx].BoneMap.IsSharedWith(CanonicalMap));
		}
	}

	// RemapBoneMaps keeps all unified sections sharing one new map.
	UnifiedRenderData.RemapBoneMaps([](FBoneIndexType Bone)
	{
		return static_cast<FBoneIndexType>(Bone + 1);
	});

	TestTrue(TEXT("Unified mesh remains unified after RemapBoneMaps"), UnifiedRenderData.HasUnifiedBoneMap());
	const FSkelMeshBoneMap& RemappedCanonical = UnifiedRenderData.LODRenderData[0].RenderSections[0].BoneMap;
	TestFalse(TEXT("RemapBoneMaps allocates new storage rather than mutating old"), RemappedCanonical.IsSharedWith(CanonicalMap));
	TestEqual(TEXT("Remapped bone 0 shifted by 1"), RemappedCanonical[0], static_cast<FBoneIndexType>(1));
	TestEqual(TEXT("Remapped bone 4 shifted by 1"), RemappedCanonical[4], static_cast<FBoneIndexType>(15));
	TestTrue(
		TEXT("Remapped unified sections remain shared across LODs"),
		UnifiedRenderData.LODRenderData[1].RenderSections[1].BoneMap.IsSharedWith(RemappedCanonical));

	// Non-unified render data stays non-unified under InitUnifiedBoneMapFromLODs and RemapBoneMaps.
	const bool bIsUnified = false;
	FSkeletalMeshRenderData NonUnifiedRenderData;
	NonUnifiedRenderData.LODRenderData.Add(MakeTestLOD({ { 0, 2 }, { 1, 4 } }, bIsUnified));
	NonUnifiedRenderData.InitUnifiedBoneMapFromLODs();

	TestFalse(TEXT("Non-unified render data does not report unified"), NonUnifiedRenderData.HasUnifiedBoneMap());

	NonUnifiedRenderData.RemapBoneMaps([](FBoneIndexType Bone)
	{
		return static_cast<FBoneIndexType>(Bone + 10);
	});

	TestFalse(TEXT("Non-unified render data stays non-unified after remap"), NonUnifiedRenderData.HasUnifiedBoneMap());
	TestEqual(TEXT("Non-unified section 0 bone 1 remapped"), NonUnifiedRenderData.LODRenderData[0].RenderSections[0].BoneMap[1], static_cast<FBoneIndexType>(12));
	TestEqual(TEXT("Non-unified section 1 bone 1 remapped"), NonUnifiedRenderData.LODRenderData[0].RenderSections[1].BoneMap[1], static_cast<FBoneIndexType>(14));

	// Divergent section with bUnifiedBoneMap=true must remap its own bone map rather than adopting RemappedUnifiedBoneMap.
	FSkeletalMeshRenderData DivergentRenderData;
	DivergentRenderData.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bUnified));
	DivergentRenderData.InitUnifiedBoneMapFromLODs();
	const TArray<FBoneIndexType> DivergentSectionBones = { 3, 7 };
	DivergentRenderData.LODRenderData[0].RenderSections[1].BoneMap = FSkelMeshBoneMap(DivergentSectionBones);

	DivergentRenderData.RemapBoneMaps([](FBoneIndexType Bone)
	{
		return static_cast<FBoneIndexType>(Bone + 20);
	});

	const FSkelMeshBoneMap& SharedSectionMap = DivergentRenderData.LODRenderData[0].RenderSections[0].BoneMap;
	const FSkelMeshBoneMap& DivergentRemappedMap = DivergentRenderData.LODRenderData[0].RenderSections[1].BoneMap;
	const TConstArrayView<FBoneIndexType> DivergentUnifiedView = DivergentRenderData.GetUnifiedBoneMap();
	TestEqual(TEXT("Shared section remains shared with remapped unified map"), SharedSectionMap.GetData(), DivergentUnifiedView.GetData());
	TestNotEqual(TEXT("Divergent section is not replaced by unified map"), DivergentRemappedMap.GetData(), DivergentUnifiedView.GetData());
	TestEqual(TEXT("Divergent section keeps its own bone count"), DivergentRemappedMap.Num(), 2);
	TestEqual(TEXT("Divergent section bone 0 remapped from its own map"), DivergentRemappedMap[0], static_cast<FBoneIndexType>(23));
	TestEqual(TEXT("Divergent section bone 1 remapped from its own map"), DivergentRemappedMap[1], static_cast<FBoneIndexType>(27));

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkeletalMeshBoneMapMergeMultiLODUnifiedTest,
	"System.Engine.SkeletalMesh.BoneMap.MergeMultiLODUnified",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBoneMapMergeMultiLODUnifiedTest::RunTest(const FString& Parameters)
{
	USkeleton* Skeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
	FReferenceSkeleton RefSkeleton;
	{
		FReferenceSkeletonModifier Modifier(RefSkeleton, Skeleton);
		Modifier.Add(FMeshBoneInfo(FName(TEXT("Root")), TEXT("Root"), INDEX_NONE), FTransform::Identity);
		Modifier.Add(FMeshBoneInfo(FName(TEXT("Bone1")), TEXT("Bone1"), 0), FTransform::Identity);
		Modifier.Add(FMeshBoneInfo(FName(TEXT("Bone2")), TEXT("Bone2"), 0), FTransform::Identity);
		Modifier.Add(FMeshBoneInfo(FName(TEXT("Bone3")), TEXT("Bone3"), 0), FTransform::Identity);
	}

	const bool bSourceAUnified = true;
	const bool bSourceBUnified = false;
	USkeletalMesh* SourceA = MakeMergeSourceMesh(Skeleton, RefSkeleton, { { 0, 1 }, { 0, 1 } }, { 1, 1 }, bSourceAUnified);
	USkeletalMesh* SourceB = MakeMergeSourceMesh(Skeleton, RefSkeleton, { { 0, 2 }, { 0, 3 } }, { 1, 1 }, bSourceBUnified);

	USkeletalMesh* MergedMesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	MergedMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);

	const TArray<USkeletalMesh*> SrcMeshes = { SourceA, SourceB };
	const TArray<FSkelMeshMergeSectionMapping> ForceSectionMapping;
	FSkeletalMeshMerge Merger(MergedMesh, SrcMeshes, ForceSectionMapping, 0, EMeshBufferAccess::ForceCPUAndGPU);
	if (!TestTrue(TEXT("FSkeletalMeshMerge::DoMerge succeeds"), Merger.DoMerge()))
	{
		return false;
	}

	const FSkeletalMeshRenderData* MergedRenderData = MergedMesh->GetResourceForRendering();
	if (!TestNotNull(TEXT("Merged mesh has render data"), MergedRenderData))
	{
		return false;
	}

	TestTrue(TEXT("Merged multi-LOD mesh retains HasUnifiedBoneMap"), MergedRenderData->HasUnifiedBoneMap());

	const TConstArrayView<FBoneIndexType> UnifiedBones = MergedRenderData->GetUnifiedBoneMap();
	TestEqual(TEXT("Merged unified bone map contains union across all LODs"), UnifiedBones.Num(), 4);
	if (UnifiedBones.Num() == 4)
	{
		TestEqual(TEXT("Unified bone 0"), UnifiedBones[0], static_cast<FBoneIndexType>(0));
		TestEqual(TEXT("Unified bone 1"), UnifiedBones[1], static_cast<FBoneIndexType>(1));
		TestEqual(TEXT("Unified bone 2"), UnifiedBones[2], static_cast<FBoneIndexType>(2));
		TestEqual(TEXT("Unified bone 3"), UnifiedBones[3], static_cast<FBoneIndexType>(3));
	}

	TestEqual(TEXT("Merged mesh has 2 LODs"), MergedRenderData->LODRenderData.Num(), 2);
	if (MergedRenderData->LODRenderData.Num() == 2 && UnifiedBones.Num() == 4)
	{
		const FSkeletalMeshLODRenderData& LOD0 = MergedRenderData->LODRenderData[0];
		const FSkeletalMeshLODRenderData& LOD1 = MergedRenderData->LODRenderData[1];
		TestTrue(
			TEXT("LOD0 and LOD1 sections share the same mesh-wide unified bone map"),
			LOD0.RenderSections[0].BoneMap.IsSharedWith(LOD1.RenderSections[0].BoneMap));
		TestEqual(
			TEXT("LOD0 section shares storage with FSkeletalMeshRenderData unified map"),
			LOD0.RenderSections[0].BoneMap.GetData(),
			UnifiedBones.GetData());

		const uint32 LOD0Vert0Bone = UnifiedBones[LOD0.SkinWeightVertexBuffer.GetBoneIndex(0, 0)];
		const uint32 LOD0Vert3Bone = UnifiedBones[LOD0.SkinWeightVertexBuffer.GetBoneIndex(3, 0)];
		const uint32 LOD1Vert0Bone = UnifiedBones[LOD1.SkinWeightVertexBuffer.GetBoneIndex(0, 0)];
		const uint32 LOD1Vert3Bone = UnifiedBones[LOD1.SkinWeightVertexBuffer.GetBoneIndex(3, 0)];

		TestEqual(TEXT("LOD0 SourceA vertex resolves to Bone1"), LOD0Vert0Bone, 1u);
		TestEqual(TEXT("LOD0 SourceB vertex resolves to Bone2"), LOD0Vert3Bone, 2u);
		TestEqual(TEXT("LOD1 SourceA vertex resolves to Bone1"), LOD1Vert0Bone, 1u);
		TestEqual(TEXT("LOD1 SourceB vertex resolves to Bone3"), LOD1Vert3Bone, 3u);
	}

	// StripTopLODs > 0 excludes bones used only by stripped high LODs.
	{
		USkeletalMesh* StripSourceA = MakeMergeSourceMesh(Skeleton, RefSkeleton, { { 0, 1 }, { 0, 1 }, { 0, 1 } }, { 1, 1, 1 }, bSourceAUnified);
		USkeletalMesh* StripSourceB = MakeMergeSourceMesh(Skeleton, RefSkeleton, { { 0, 3 }, { 0, 2 }, { 0, 2 } }, { 1, 1, 1 }, bSourceBUnified);

		USkeletalMesh* StrippedMesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		StrippedMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(Skeleton);

		const TArray<USkeletalMesh*> StripSources = { StripSourceA, StripSourceB };
		FSkeletalMeshMerge StripMerger(StrippedMesh, StripSources, ForceSectionMapping, 1, EMeshBufferAccess::ForceCPUAndGPU);
		if (TestTrue(TEXT("StripTopLODs merge succeeds"), StripMerger.DoMerge()))
		{
			const FSkeletalMeshRenderData* StrippedRenderData = StrippedMesh->GetResourceForRendering();
			if (TestNotNull(TEXT("Stripped mesh has render data"), StrippedRenderData))
			{
				TestTrue(TEXT("Stripped mesh retains HasUnifiedBoneMap"), StrippedRenderData->HasUnifiedBoneMap());
				const TConstArrayView<FBoneIndexType> StrippedUnifiedBones = StrippedRenderData->GetUnifiedBoneMap();
				TestEqual(TEXT("Stripped unified bone map excludes LOD0-only Bone3"), StrippedUnifiedBones.Num(), 3);
				TestEqual(TEXT("Bone3 absent from stripped unified map"), StrippedUnifiedBones.Find(static_cast<FBoneIndexType>(3)), INDEX_NONE);
			}
		}
	}

	// Merging two 8-bit sources whose unified union exceeds 256 bones widens output skin weights to 16-bit bone indices.
	{
		constexpr int32 TotalBones = 300;
		USkeleton* LargeSkeleton = NewObject<USkeleton>(GetTransientPackage(), NAME_None, RF_Transient);
		FReferenceSkeleton LargeRefSkeleton;
		{
			FReferenceSkeletonModifier Modifier(LargeRefSkeleton, LargeSkeleton);
			Modifier.Add(FMeshBoneInfo(FName(TEXT("Root")), TEXT("Root"), INDEX_NONE), FTransform::Identity);
			for (int32 BoneIdx = 1; BoneIdx < TotalBones; ++BoneIdx)
			{
				const FString BoneName = FString::Printf(TEXT("Bone_%d"), BoneIdx);
				Modifier.Add(FMeshBoneInfo(FName(*BoneName), BoneName, 0), FTransform::Identity);
			}
		}

		TArray<FBoneIndexType> FirstHalfBones;
		FirstHalfBones.Reserve(150);
		for (int32 BoneIdx = 0; BoneIdx < 150; ++BoneIdx)
		{
			FirstHalfBones.Add(static_cast<FBoneIndexType>(BoneIdx));
		}

		TArray<FBoneIndexType> SecondHalfBones;
		SecondHalfBones.Reserve(150);
		for (int32 BoneIdx = 150; BoneIdx < TotalBones; ++BoneIdx)
		{
			SecondHalfBones.Add(static_cast<FBoneIndexType>(BoneIdx));
		}

		USkeletalMesh* LargeSourceA = MakeMergeSourceMesh(LargeSkeleton, LargeRefSkeleton, { FirstHalfBones }, { 149 }, bSourceAUnified);
		USkeletalMesh* LargeSourceB = MakeMergeSourceMesh(LargeSkeleton, LargeRefSkeleton, { SecondHalfBones }, { 149 }, bSourceBUnified);

		USkeletalMesh* LargeMergedMesh = NewObject<USkeletalMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		LargeMergedMesh->GetPartial<FSkeletalMeshEngineData>().SetSkeleton(LargeSkeleton);

		const TArray<USkeletalMesh*> LargeSources = { LargeSourceA, LargeSourceB };
		TArray<FSkelMeshMergeSectionMapping> DistinctSectionMapping;
		DistinctSectionMapping.SetNum(2);
		DistinctSectionMapping[0].SectionIDs = { 0 };
		DistinctSectionMapping[1].SectionIDs = { 1 };
		FSkeletalMeshMerge LargeMerger(LargeMergedMesh, LargeSources, DistinctSectionMapping, 0, EMeshBufferAccess::ForceCPUAndGPU);
		if (TestTrue(TEXT("300-bone unified merge succeeds"), LargeMerger.DoMerge()))
		{
			const FSkeletalMeshRenderData* LargeRenderData = LargeMergedMesh->GetResourceForRendering();
			if (TestNotNull(TEXT("300-bone merged mesh has render data"), LargeRenderData))
			{
				TestTrue(TEXT("300-bone merged mesh is unified"), LargeRenderData->HasUnifiedBoneMap());
				const TConstArrayView<FBoneIndexType> LargeUnifiedBones = LargeRenderData->GetUnifiedBoneMap();
				TestEqual(TEXT("300-bone merged unified map has 300 bones"), LargeUnifiedBones.Num(), TotalBones);
				if (LargeRenderData->LODRenderData.Num() == 1 && LargeUnifiedBones.Num() == TotalBones)
				{
					const FSkeletalMeshLODRenderData& MergedLOD0 = LargeRenderData->LODRenderData[0];
					TestEqual(TEXT("300-bone merge keeps two distinct 150-bone source sections"), MergedLOD0.RenderSections.Num(), 2);
					TestTrue(TEXT("300-bone merged skin weights widen to 16-bit bone indices"), MergedLOD0.DoesVertexBufferUse16BitBoneIndex());
					const uint32 SourceBVertBone = LargeUnifiedBones[MergedLOD0.SkinWeightVertexBuffer.GetBoneIndex(3, 0)];
					TestEqual(TEXT("300-bone merged vertex resolves to bone 299 without truncation"), SourceBVertBone, 299u);
				}
			}
		}
	}

	return true;
}

#if WITH_EDITOR
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSkeletalMeshBoneMapWireFormatTest,
	"System.Engine.SkeletalMesh.BoneMap.WireFormat",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FSkeletalMeshBoneMapWireFormatTest::RunTest(const FString& Parameters)
{
	ITargetPlatformManagerModule* PlatformManager = GetTargetPlatformManager();
	ITargetPlatform* TargetPlatform = PlatformManager ? PlatformManager->GetRunningTargetPlatform() : nullptr;
	if (!TestNotNull(TEXT("Running target platform available"), TargetPlatform))
	{
		return false;
	}

	const bool bIsPersistent = true;
	const bool bFilterEditorOnly = true;

	TArray<FBoneIndexType> UnifiedBones;
	UnifiedBones.Reserve(16);
	for (FBoneIndexType Bone = 0; Bone < 16; ++Bone)
	{
		UnifiedBones.Add(static_cast<FBoneIndexType>(Bone * 2));
	}

	const FSkelMeshBoneMap SharedUnifiedMap = MakeBoneMap(UnifiedBones);

	// 1. Non-unified cooked save preserves standalone RenderSections bytes and stays non-unified on load.
	USkeletalMesh* NonUnifiedOwner = MakeTestSkeletalMesh(2);
	const bool bNonUnified = false;
	FSkeletalMeshRenderData NonUnifiedMesh;
	NonUnifiedMesh.LODRenderData.Add(MakeTestLOD({ { 0, 2, 4 }, { 1, 3, 5 } }, bNonUnified));
	NonUnifiedMesh.LODRenderData.Add(MakeTestLOD({ { 0, 6 }, { 2, 8 } }, bNonUnified));

	TArray<uint8> NonUnifiedCookedBytes;
	FCustomVersionContainer NonUnifiedCookedVersions;
	{
		FMemoryWriter Writer(NonUnifiedCookedBytes, bIsPersistent);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		Writer.SetSavePackageData(&SavePackageData);
		Writer.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(NonUnifiedMesh, Writer, *NonUnifiedOwner);
		TestFalse(TEXT("Non-unified cooked save has no error"), Writer.IsError());
		NonUnifiedCookedVersions = Writer.GetCustomVersions();
	}

	// Independently verify non-unified cooked stream embeds the standalone RenderSections bytes verbatim.
	{
		TArray<uint8> StandaloneLOD0SectionsBytes;
		FMemoryWriter SectionWriter(StandaloneLOD0SectionsBytes, bIsPersistent);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		SectionWriter.SetSavePackageData(&SavePackageData);
		SectionWriter.SetFilterEditorOnly(bFilterEditorOnly);
		FSkelMeshRenderSection::SerializeArray(SectionWriter, NonUnifiedMesh.LODRenderData[0].RenderSections, UE::SkeletalMeshRenderData::GetSectionSerializeParams(SectionWriter));

		bool bFoundStandaloneSections = false;
		if (StandaloneLOD0SectionsBytes.Num() > 0 && NonUnifiedCookedBytes.Num() >= StandaloneLOD0SectionsBytes.Num())
		{
			const int32 LastStart = NonUnifiedCookedBytes.Num() - StandaloneLOD0SectionsBytes.Num();
			for (int32 Offset = 0; Offset <= LastStart; ++Offset)
			{
				if (FMemory::Memcmp(NonUnifiedCookedBytes.GetData() + Offset, StandaloneLOD0SectionsBytes.GetData(), StandaloneLOD0SectionsBytes.Num()) == 0)
				{
					bFoundStandaloneSections = true;
					break;
				}
			}
		}

		TestTrue(TEXT("Non-unified cooked stream embeds byte-identical standalone RenderSections"), bFoundStandaloneSections);
	}

	// Reload non-unified cooked both versioned and unversioned.
	{
		FSkeletalMeshRenderData ReloadedVersioned;
		FMemoryReader Reader(NonUnifiedCookedBytes, bIsPersistent);
		Reader.SetCustomVersions(NonUnifiedCookedVersions);
		Reader.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(ReloadedVersioned, Reader, *NonUnifiedOwner);
		TestFalse(TEXT("Versioned non-unified cooked load has no error"), Reader.IsError());
		TestFalse(TEXT("Versioned non-unified load stays non-unified"), ReloadedVersioned.HasUnifiedBoneMap());
		TestEqual(TEXT("Non-unified LOD0 Sec1 bone 2 preserved"), ReloadedVersioned.LODRenderData[0].RenderSections[1].BoneMap[2], static_cast<FBoneIndexType>(5));
	}

	{
		FSkeletalMeshRenderData ReloadedUnversioned;
		FMemoryReader Reader(NonUnifiedCookedBytes, bIsPersistent);
		const bool bCookedPackage = true;
		Reader.SetIsLoadingFromCookedPackage(bCookedPackage);
		Reader.SetFilterEditorOnly(bFilterEditorOnly);
		Reader.ResetCustomVersions();
		UE::SkeletalMeshRenderData::Serialize(ReloadedUnversioned, Reader, *NonUnifiedOwner);
		TestFalse(TEXT("Unversioned non-unified cooked load has no error"), Reader.IsError());
		TestFalse(TEXT("Unversioned non-unified load stays non-unified"), ReloadedUnversioned.HasUnifiedBoneMap());
		TestEqual(TEXT("Unversioned non-unified LOD1 Sec1 bone 1 preserved"), ReloadedUnversioned.LODRenderData[1].RenderSections[1].BoneMap[1], static_cast<FBoneIndexType>(8));
	}

	// 2. Unified cooked save keeps the existing per-section wire format (0 version/byte changes) and deduplicates in memory on load.
	USkeletalMesh* UnifiedOwner = MakeTestSkeletalMesh(2);
	const bool bUnified = true;
	FSkeletalMeshRenderData UnifiedMesh;
	UnifiedMesh.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bUnified, &SharedUnifiedMap));
	UnifiedMesh.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bUnified, &SharedUnifiedMap));
	UnifiedMesh.InitUnifiedBoneMapFromLODs();
	TestTrue(TEXT("Source unified mesh reports HasUnifiedBoneMap"), UnifiedMesh.HasUnifiedBoneMap());

	TArray<uint8> UnifiedCookedBytes;
	FCustomVersionContainer UnifiedCookedVersions;
	{
		FMemoryWriter Writer(UnifiedCookedBytes, bIsPersistent);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		Writer.SetSavePackageData(&SavePackageData);
		Writer.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(UnifiedMesh, Writer, *UnifiedOwner);
		TestFalse(TEXT("Unified cooked save has no error"), Writer.IsError());
		UnifiedCookedVersions = Writer.GetCustomVersions();
	}

	TestEqual(
		TEXT("Unified cooked save registers the same custom versions as non-unified"),
		UnifiedCookedVersions.GetAllVersions().Num(),
		NonUnifiedCookedVersions.GetAllVersions().Num());

	// Compare against a non-unified mesh with identical 16-bone section arrays to prove the wire format is unchanged.
	FSkeletalMeshRenderData RedundantBaselineMesh;
	RedundantBaselineMesh.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bNonUnified));
	RedundantBaselineMesh.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bNonUnified));

	TArray<uint8> RedundantCookedBytes;
	{
		FMemoryWriter Writer(RedundantCookedBytes, bIsPersistent);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		Writer.SetSavePackageData(&SavePackageData);
		Writer.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(RedundantBaselineMesh, Writer, *UnifiedOwner);
		TestFalse(TEXT("Redundant baseline save has no error"), Writer.IsError());
	}

	TestEqual(
		TEXT("Unified cooked archive preserves existing per-section wire size"),
		UnifiedCookedBytes.Num(),
		RedundantCookedBytes.Num());

	// Reload unified cooked both versioned and unversioned.
	{
		FSkeletalMeshRenderData ReloadedVersioned;
		FMemoryReader Reader(UnifiedCookedBytes, bIsPersistent);
		Reader.SetCustomVersions(UnifiedCookedVersions);
		Reader.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(ReloadedVersioned, Reader, *UnifiedOwner);
		TestFalse(TEXT("Versioned unified cooked load has no error"), Reader.IsError());
		TestTrue(TEXT("Versioned unified load sets HasUnifiedBoneMap"), ReloadedVersioned.HasUnifiedBoneMap());
		TestEqual(TEXT("Versioned unified bone map size"), ReloadedVersioned.GetUnifiedBoneMap().Num(), UnifiedBones.Num());
		TestTrue(
			TEXT("Versioned unified sections share one storage across LODs"),
			ReloadedVersioned.LODRenderData[0].RenderSections[0].BoneMap.IsSharedWith(ReloadedVersioned.LODRenderData[1].RenderSections[1].BoneMap));
	}

	{
		FSkeletalMeshRenderData ReloadedUnversioned;
		FMemoryReader Reader(UnifiedCookedBytes, bIsPersistent);
		const bool bCookedPackage = true;
		Reader.SetIsLoadingFromCookedPackage(bCookedPackage);
		Reader.SetFilterEditorOnly(bFilterEditorOnly);
		Reader.ResetCustomVersions();
		UE::SkeletalMeshRenderData::Serialize(ReloadedUnversioned, Reader, *UnifiedOwner);
		TestFalse(TEXT("Unversioned unified cooked load has no error"), Reader.IsError());
		TestTrue(TEXT("Unversioned unified load sets HasUnifiedBoneMap"), ReloadedUnversioned.HasUnifiedBoneMap());
		const TConstArrayView<FBoneIndexType> ReloadedUnversionedBones = ReloadedUnversioned.GetUnifiedBoneMap();
		if (TestEqual(TEXT("Unversioned unified bone map size"), ReloadedUnversionedBones.Num(), UnifiedBones.Num()))
		{
			TestEqual(TEXT("Unversioned unified bone 15 preserved"), ReloadedUnversionedBones[15], static_cast<FBoneIndexType>(30));
		}

		TestTrue(
			TEXT("Unversioned unified sections share one storage across LODs"),
			ReloadedUnversioned.LODRenderData[0].RenderSections[0].BoneMap.IsSharedWith(ReloadedUnversioned.LODRenderData[1].RenderSections[1].BoneMap));
	}

	// 3. Editor/DDC (non-cooked) unified roundtrip preserves format and deduplicates into one shared map on load.
	TArray<uint8> UnifiedDDCBytes;
	{
		FMemoryWriter Writer(UnifiedDDCBytes, bIsPersistent);
		UE::SkeletalMeshRenderData::Serialize(UnifiedMesh, Writer, *UnifiedOwner);
		TestFalse(TEXT("Unified DDC save has no error"), Writer.IsError());
	}

	{
		FSkeletalMeshRenderData ReloadedDDC;
		FMemoryReader Reader(UnifiedDDCBytes, bIsPersistent);
		UE::SkeletalMeshRenderData::Serialize(ReloadedDDC, Reader, *UnifiedOwner);
		TestFalse(TEXT("Unified DDC load has no error"), Reader.IsError());
		TestTrue(TEXT("Unified DDC load sets HasUnifiedBoneMap"), ReloadedDDC.HasUnifiedBoneMap());
		TestTrue(
			TEXT("Unified DDC sections share one storage across LODs"),
			ReloadedDDC.LODRenderData[0].RenderSections[0].BoneMap.IsSharedWith(ReloadedDDC.LODRenderData[1].RenderSections[1].BoneMap));
	}

	// 4. Cooked unified mesh with LOD0 stripped by MinLOD loads cleanly and deduplicates LOD1 sections.
	USkeletalMesh* MinLODOwner = MakeTestSkeletalMesh(2);
	const bool bOverrideLODStreaming = true;
	const bool bSupportLODStreaming = false;
	MinLODOwner->SetOverrideLODStreamingSettings(bOverrideLODStreaming);
	MinLODOwner->SetSupportLODStreaming(FPerPlatformBool(bSupportLODStreaming));
	MinLODOwner->SetMinLodIdx(1);
	TestFalse(TEXT("MinLOD fixture has LOD streaming disabled"), MinLODOwner->GetEnableLODStreaming(TargetPlatform));

	TArray<uint8> MinLODCookedBytes;
	{
		FMemoryWriter Writer(MinLODCookedBytes, bIsPersistent);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		Writer.SetSavePackageData(&SavePackageData);
		Writer.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(UnifiedMesh, Writer, *MinLODOwner);
		TestFalse(TEXT("MinLOD unified cooked save has no error"), Writer.IsError());
	}

	{
		FSkeletalMeshRenderData ReloadedMinLOD;
		FMemoryReader Reader(MinLODCookedBytes, bIsPersistent);
		const bool bCookedPackage = true;
		Reader.SetIsLoadingFromCookedPackage(bCookedPackage);
		Reader.SetFilterEditorOnly(bFilterEditorOnly);
		Reader.ResetCustomVersions();
		UE::SkeletalMeshRenderData::Serialize(ReloadedMinLOD, Reader, *MinLODOwner);
		TestFalse(TEXT("MinLOD unversioned cooked load has no error"), Reader.IsError());
		TestTrue(TEXT("MinLOD unified load sets HasUnifiedBoneMap"), ReloadedMinLOD.HasUnifiedBoneMap());
		TestEqual(TEXT("MinLOD unified LOD0 cooked out"), ReloadedMinLOD.LODRenderData[0].RenderSections.Num(), 0);
		TestEqual(TEXT("MinLOD unified LOD1 section count"), ReloadedMinLOD.LODRenderData[1].RenderSections.Num(), 2);
		TestTrue(
			TEXT("MinLOD unified LOD1 sections share one storage"),
			ReloadedMinLOD.LODRenderData[1].RenderSections[0].BoneMap.IsSharedWith(ReloadedMinLOD.LODRenderData[1].RenderSections[1].BoneMap));
	}

	// 5. Desynchronized section mutation reloads cleanly without falsely aliasing divergent sections.
	FSkeletalMeshRenderData MismatchedMesh;
	MismatchedMesh.LODRenderData.Add(MakeTestLOD({ UnifiedBones, UnifiedBones }, bUnified, &SharedUnifiedMap));
	MismatchedMesh.InitUnifiedBoneMapFromLODs();
	const TArray<FBoneIndexType> DivergentBones = { 0, 1 };
	MismatchedMesh.LODRenderData[0].RenderSections[1].BoneMap = FSkelMeshBoneMap(DivergentBones);

	TArray<uint8> MismatchedBytes;
	FCustomVersionContainer MismatchedVersions;
	{
		FMemoryWriter Writer(MismatchedBytes, bIsPersistent);
		FArchiveSavePackageDataBuffer SavePackageData(TargetPlatform);
		Writer.SetSavePackageData(&SavePackageData);
		Writer.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(MismatchedMesh, Writer, *NonUnifiedOwner);
		TestFalse(TEXT("Mismatched fallback save has no error"), Writer.IsError());
		MismatchedVersions = Writer.GetCustomVersions();
	}

	{
		FSkeletalMeshRenderData ReloadedMismatched;
		FMemoryReader Reader(MismatchedBytes, bIsPersistent);
		Reader.SetCustomVersions(MismatchedVersions);
		Reader.SetFilterEditorOnly(bFilterEditorOnly);
		UE::SkeletalMeshRenderData::Serialize(ReloadedMismatched, Reader, *NonUnifiedOwner);
		TestFalse(TEXT("Mismatched fallback load has no error"), Reader.IsError());
		TestFalse(TEXT("Mismatched fallback loads as non-unified"), ReloadedMismatched.HasUnifiedBoneMap());
		TestEqual(TEXT("Mismatched fallback preserves divergent section"), ReloadedMismatched.LODRenderData[0].RenderSections[1].BoneMap.Num(), 2);
	}

	return true;
}
#endif // WITH_EDITOR

#endif // WITH_DEV_AUTOMATION_TESTS
