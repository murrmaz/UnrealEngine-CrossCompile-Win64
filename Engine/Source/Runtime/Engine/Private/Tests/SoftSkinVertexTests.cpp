// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#include "GPUSkinVertexFactory.h"
#include "Interfaces/ITargetPlatform.h"
#include "Interfaces/ITargetPlatformManagerModule.h"
#include "Misc/AutomationTest.h"
#include "Rendering/SkeletalMeshLODRenderData.h"
#include "Rendering/SkeletalMeshRenderDataBuild.h"
#include "Rendering/SkinBoneInfluences.h"
#include "Rendering/SkinBoneInfluencesConsoleVariables.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshTypes.h"
#include "UObject/AnimObjectVersion.h"
#include "UObject/RenderingObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"

#if WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
#include "Rendering/SkeletalMeshLODModel.h"
#include "Rendering/SoftSkinVertex.h"

namespace UE::SoftSkinVertex::Tests
{
	static FSoftSkinVertex MakeVertex(TConstArrayView<uint16> Bones, TConstArrayView<uint16> Weights)
	{
		FSoftSkinVertex Vertex;
		FMemory::Memzero(Vertex);
		for (int32 InfluenceIndex = 0; InfluenceIndex < Bones.Num(); ++InfluenceIndex)
		{
			Vertex.InfluenceBones[InfluenceIndex] = Bones[InfluenceIndex];
			Vertex.InfluenceWeights[InfluenceIndex] = Weights[InfluenceIndex];
		}
		return Vertex;
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSoftSkinVertexSerializeTest,
	"System.Engine.SoftSkinVertex.Serialize",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSoftSkinVertexSerializeTest::RunTest(const FString& Parameters)
{
	using namespace UE::SoftSkinVertex::Tests;

	FSoftSkinVertex Saved = MakeVertex({ 300, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 17 }, { 40000, 20000, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5535 });
	Saved.Position = FVector3f(1.0f, 2.0f, 3.0f);
	Saved.TangentX = FVector3f(1.0f, 0.0f, 0.0f);
	Saved.TangentY = FVector3f(0.0f, 1.0f, 0.0f);
	Saved.TangentZ = FVector4f(0.0f, 0.0f, 1.0f, -1.0f);
	Saved.UVs[MAX_TEXCOORDS - 1] = FVector2f(0.25f, 0.75f);
	Saved.Color = FColor(1, 2, 3, 4);
	TestEqual(TEXT("Maximum weight"), Saved.GetMaximumWeight(), (uint16)40000);

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Writer.UsingCustomVersion(FAnimObjectVersion::GUID);
	Writer.UsingCustomVersion(FRenderingObjectVersion::GUID);
	Writer.UsingCustomVersion(FUE5MainStreamObjectVersion::GUID);
	Writer << Saved;

	FSoftSkinVertex Loaded = MakeVertex({}, {}); // clears the padding too, for the comparison below
	FMemoryReader Reader(Bytes);
	Reader << Loaded;
	TestEqual(TEXT("Everything is read"), Reader.Tell(), (int64)Bytes.Num());
	TestTrue(TEXT("The loaded vertex equals the saved one"), FMemory::Memcmp(&Loaded, &Saved, sizeof(FSoftSkinVertex)) == 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSoftSkinVertexRemapToUnifiedBonesTest,
	"System.Engine.SoftSkinVertex.RemapToUnifiedBones",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSoftSkinVertexRemapToUnifiedBonesTest::RunTest(const FString& Parameters)
{
	using namespace UE::SoftSkinVertex::Tests;

	// Skeleton bones 0, 4 and 2 are unified bones 0, 1 and 2. The section's bones are skeleton bones 4, 2, 3 and 9.
	const TArray<uint16> UnifiedToSkeleton = { 0, 4, 2 };
	const FSkeletalMeshUnifiedBoneIndices UnifiedBoneIndices(UnifiedToSkeleton);
	const TArray<uint16> BoneMap = { 4, 2, 3, 9 };

	FSoftSkinVertex Mapped = MakeVertex({ 0, 1 }, { 40000, 25535 });
	Mapped.RemapToUnifiedBones(BoneMap, UnifiedBoneIndices);
	TestEqual(TEXT("First bone"), Mapped.InfluenceBones[0], (uint16)1);
	TestEqual(TEXT("Second bone"), Mapped.InfluenceBones[1], (uint16)2);
	TestEqual(TEXT("First weight"), Mapped.InfluenceWeights[0], (uint16)40000);
	TestEqual(TEXT("Second weight"), Mapped.InfluenceWeights[1], (uint16)25535);

	// A bone without a unified bone only matters when it has a weight
	FSoftSkinVertex Unweighted = MakeVertex({ 0, 2 }, { 65535, 0 });
	Unweighted.RemapToUnifiedBones(BoneMap, UnifiedBoneIndices);
	TestEqual(TEXT("Unweighted bone without a unified bone"), Unweighted.InfluenceBones[1], (uint16)0xffff);

	AddExpectedError(TEXT("has no unified mapping"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("is past the last bone of the unified map"), EAutomationExpectedErrorFlags::Contains, 1);
	AddExpectedError(TEXT("LocalBoneIndex 4 >= BoneMap.Num\\(\\) 4"), EAutomationExpectedErrorFlags::Contains, 1);
	FSoftSkinVertex Invalid = MakeVertex({ 0, 2, 3, 4 }, { 20000, 20000, 20000, 5535 });
	Invalid.RemapToUnifiedBones(BoneMap, UnifiedBoneIndices);
	TestEqual(TEXT("The valid influence is kept"), Invalid.InfluenceWeights[0], (uint16)20000);
	for (int32 InfluenceIndex = 1; InfluenceIndex < 4; ++InfluenceIndex)
	{
		TestEqual(FString::Printf(TEXT("Bone of invalid influence %d"), InfluenceIndex), Invalid.InfluenceBones[InfluenceIndex], (uint16)0);
		TestEqual(FString::Printf(TEXT("Weight of invalid influence %d"), InfluenceIndex), Invalid.InfluenceWeights[InfluenceIndex], (uint16)0);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FSoftSkinVertexBuildRenderDataTest,
	"System.Engine.SoftSkinVertex.BuildRenderData",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FSoftSkinVertexBuildRenderDataTest::RunTest(const FString& Parameters)
{
	using namespace UE::SoftSkinVertex::Tests;

	FSkeletalMeshLODModel LODModel;
	LODModel.NumTexCoords = 1;
	LODModel.NumVertices = 3;
	LODModel.IndexBuffer = { 0, 1, 2 };
	FSkelMeshSection& Section = LODModel.Sections.AddDefaulted_GetRef();
	Section.BoneMap = { 2, 5 };
	Section.NumTriangles = 1;
	Section.NumVertices = 3;
	Section.MaxBoneInfluences = 2;
	Section.SoftVertices = {
		MakeVertex({ 0 }, { 65535 }),
		MakeVertex({ 1, 0 }, { 40000, 25535 }),
		MakeVertex({ 1 }, { 65535 }) };

	// With a unified bone map, bones 2 and 5 of the skeleton swap places
	for (const bool bUnified : { false, true })
	{
		UE::SkeletalMeshRenderData::FLODBuildSettings Settings;
		Settings.BuildFlags = ESkeletalMeshVertexFlags::UseHighPrecisionWeights;
		if (bUnified)
		{
			Settings.UnifiedBoneMap = FSkelMeshBoneMap(TArray<FBoneIndexType>{ 5, 2 });
		}

		const TRefCountPtr<FSkeletalMeshLODRenderData> RenderData(new FSkeletalMeshLODRenderData(/*bAddRef*/ false));
		UE::SkeletalMeshRenderData::BuildFromLODModel(*RenderData, LODModel, {}, Settings);

		TArray<FSkinWeightInfo> Weights;
		RenderData->SkinWeightVertexBuffer.GetSkinWeights(Weights);
		if (!TestEqual(TEXT("Number of vertices"), Weights.Num(), 3))
		{
			return false;
		}
		const int32 FirstBone = bUnified ? 1 : 0;
		TestEqual(TEXT("Bone of vertex 0"), (int32)Weights[0].InfluenceBones[0], FirstBone);
		TestEqual(TEXT("Bone 0 of vertex 1"), (int32)Weights[1].InfluenceBones[0], 1 - FirstBone);
		TestEqual(TEXT("Bone 1 of vertex 1"), (int32)Weights[1].InfluenceBones[1], FirstBone);
		TestEqual(TEXT("Weight 0 of vertex 1"), (int32)Weights[1].InfluenceWeights[0], 40000);
		TestEqual(TEXT("Weight 1 of vertex 1"), (int32)Weights[1].InfluenceWeights[1], 25535);
		TestEqual(TEXT("Bone of vertex 2"), (int32)Weights[2].InfluenceBones[0], 1 - FirstBone);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FUnlimitedBoneInfluencesPlatformTest,
	"System.Engine.GPUSkin.UnlimitedBoneInfluencesOfPlatform",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FUnlimitedBoneInfluencesPlatformTest::RunTest(const FString& Parameters)
{
	const FUnlimitedBoneInfluencesSettings Running = FUnlimitedBoneInfluencesSettings::GetForRunningProcess();
	const ITargetPlatform* RunningPlatform = GetTargetPlatformManagerRef().GetRunningTargetPlatform();
	for (const ITargetPlatform* Platform : { (const ITargetPlatform*)nullptr, RunningPlatform })
	{
		const TCHAR* Name = Platform ? TEXT("Running platform") : TEXT("No platform");
		TestEqual(FString::Printf(TEXT("%s: enabled"), Name), FGPUBaseSkinVertexFactory::GetUnlimitedBoneInfluences(Platform), Running.bEnabled);
		for (uint32 MaxBoneInfluences = 1; MaxBoneInfluences <= MAX_TOTAL_INFLUENCES; ++MaxBoneInfluences)
		{
			TestEqual(FString::Printf(TEXT("%s: %u influences"), Name, MaxBoneInfluences),
				FGPUBaseSkinVertexFactory::UseUnlimitedBoneInfluences(MaxBoneInfluences, Platform), Running.UsesUnlimitedBoneInfluences(MaxBoneInfluences));
		}
	}

#if ALLOW_OTHER_PLATFORM_CONFIG
	// Other platforms use the values of their own config
	for (const ITargetPlatform* Platform : GetTargetPlatformManagerRef().GetTargetPlatforms())
	{
		if (Platform == RunningPlatform)
		{
			continue;
		}

		const FString Name = Platform->PlatformName();
		const FString IniName = Platform->IniPlatformName();
		const TSharedPtr<IConsoleVariable> Enabled = UE::SkinBoneInfluences::Private::CVarUnlimitedBoneInfluences->GetPlatformValueVariable(*IniName);
		const TSharedPtr<IConsoleVariable> Threshold = UE::SkinBoneInfluences::Private::CVarUnlimitedBoneInfluencesThreshold->GetPlatformValueVariable(*IniName);
		if (!TestTrue(FString::Printf(TEXT("%s: has platform values"), *Name), Enabled.IsValid() && Threshold.IsValid()))
		{
			continue;
		}

		FUnlimitedBoneInfluencesSettings Expected;
		Expected.bEnabled = Enabled->GetBool();
		Expected.Threshold = (uint32)Threshold->GetInt();
		TestEqual(FString::Printf(TEXT("%s: enabled"), *Name), FGPUBaseSkinVertexFactory::GetUnlimitedBoneInfluences(Platform), Expected.bEnabled);
		for (uint32 MaxBoneInfluences = 1; MaxBoneInfluences <= MAX_TOTAL_INFLUENCES; ++MaxBoneInfluences)
		{
			TestEqual(FString::Printf(TEXT("%s: %u influences"), *Name, MaxBoneInfluences),
				FGPUBaseSkinVertexFactory::UseUnlimitedBoneInfluences(MaxBoneInfluences, Platform), Expected.UsesUnlimitedBoneInfluences(MaxBoneInfluences));
		}
	}
#endif
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FClothBufferIndexMappingSerializeTest,
	"System.Engine.SkinnedMesh.ClothBufferIndexMappingSerialize",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FClothBufferIndexMappingSerializeTest::RunTest(const FString& Parameters)
{
	FClothBufferIndexMapping Saved;
	Saved.BaseVertexIndex = 11;
	Saved.MappingOffset = 22;
	Saved.LODBiasStride = 33;

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Writer << Saved;
	TestEqual(TEXT("Three 32 bit values are written"), Bytes.Num(), 12);

	FClothBufferIndexMapping Loaded = {};
	FMemoryReader Reader(Bytes);
	Reader << Loaded;
	TestEqual(TEXT("Base vertex index"), Loaded.BaseVertexIndex, 11u);
	TestEqual(TEXT("Mapping offset"), Loaded.MappingOffset, 22u);
	TestEqual(TEXT("LOD bias stride"), Loaded.LODBiasStride, 33u);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS && WITH_EDITOR
