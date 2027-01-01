// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Rendering/SkeletalMeshVertexClothBuffer.h"
#include "Rendering/SkinBoneInfluences.h"
#include "Rendering/SkinBoneInfluencesConsoleVariables.h"
#include "Rendering/SkinWeightVertexBuffer.h"
#include "Serialization/CustomVersion.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "SkeletalMeshLegacyCustomVersions.h"
#include "SkeletalMeshTypes.h"
#include "TestHarness.h"
#include "UObject/AnimObjectVersion.h"
#include "UObject/ReleaseObjectVersion.h"
#include "UObject/UE5MainStreamObjectVersion.h"
#include <utility>

namespace UE::RenderAssets::Tests
{

/** Sets the unlimited bone influences CVars, and puts the old values back when the test ends. */
class FScopedUnlimitedBoneInfluences
{
public:
	FScopedUnlimitedBoneInfluences(bool bEnabled, int32 Threshold)
		: OldEnabled(SkinBoneInfluences::Private::CVarUnlimitedBoneInfluences->GetInt())
		, OldThreshold(SkinBoneInfluences::Private::CVarUnlimitedBoneInfluencesThreshold->GetInt())
	{
		Set(bEnabled ? 1 : 0, Threshold);
	}

	~FScopedUnlimitedBoneInfluences()
	{
		Set(OldEnabled, OldThreshold);
	}

private:
	static void Set(int32 Enabled, int32 Threshold)
	{
		SkinBoneInfluences::Private::CVarUnlimitedBoneInfluences->Set(Enabled, ECVF_SetByCode);
		SkinBoneInfluences::Private::CVarUnlimitedBoneInfluencesThreshold->Set(Threshold, ECVF_SetByCode);
	}

	int32 OldEnabled;
	int32 OldThreshold;
};

static FSkinWeightInfo MakeWeights(TConstArrayView<FBoneIndexType> Bones, TConstArrayView<uint16> Weights)
{
	FSkinWeightInfo Info;
	FMemory::Memzero(Info);
	for (int32 Index = 0; Index < Bones.Num(); ++Index)
	{
		Info.InfluenceBones[Index] = Bones[Index];
		Info.InfluenceWeights[Index] = Weights[Index];
	}
	return Info;
}

static bool AreWeightsEqual(const FSkinWeightInfo& A, const FSkinWeightInfo& B)
{
	return FMemory::Memcmp(&A, &B, sizeof(FSkinWeightInfo)) == 0;
}

TEST_CASE("RenderAssets::SkinWeights::The CVars decide which buffers use unlimited bone influences", "[RenderAssets][SkinWeights]")
{
	SECTION("Off, whatever the influence count")
	{
		FScopedUnlimitedBoneInfluences Scope(false, EXTRA_BONE_INFLUENCES);
		const FUnlimitedBoneInfluencesSettings Settings = FUnlimitedBoneInfluencesSettings::GetForRunningProcess();
		CHECK(!Settings.bEnabled);
		CHECK(Settings.Threshold == EXTRA_BONE_INFLUENCES);
		CHECK(!Settings.UsesUnlimitedBoneInfluences(MAX_TOTAL_INFLUENCES));
	}

	SECTION("On, only above the threshold")
	{
		FScopedUnlimitedBoneInfluences Scope(true, 4);
		const FUnlimitedBoneInfluencesSettings Settings = FUnlimitedBoneInfluencesSettings::GetForRunningProcess();
		CHECK(Settings.bEnabled);
		CHECK(!Settings.UsesUnlimitedBoneInfluences(4));
		CHECK(Settings.UsesUnlimitedBoneInfluences(5));
	}

	SECTION("A negative threshold is a huge unsigned one, so nothing is above it")
	{
		FScopedUnlimitedBoneInfluences Scope(true, -1);
		CHECK(!FUnlimitedBoneInfluencesSettings::GetForRunningProcess().UsesUnlimitedBoneInfluences(MAX_TOTAL_INFLUENCES));
	}
}

TEST_CASE("RenderAssets::SkinWeights::The influence count is rounded up to what a buffer can store", "[RenderAssets][SkinWeights]")
{
	struct FCase
	{
		bool bUnlimited;
		uint32 Requested;
		uint32 Expected;
		GPUSkinBoneInfluenceType ExpectedType;
	};
	const FCase Cases[] = {
		{ false, 1, MAX_INFLUENCES_PER_STREAM, DefaultBoneInfluence },
		{ false, 5, EXTRA_BONE_INFLUENCES, DefaultBoneInfluence },
		{ false, MAX_TOTAL_INFLUENCES, EXTRA_BONE_INFLUENCES, DefaultBoneInfluence }, // truncated, with an error in the log
		{ true, 5, EXTRA_BONE_INFLUENCES, DefaultBoneInfluence },
		{ true, 9, MAX_TOTAL_INFLUENCES, UnlimitedBoneInfluence },
	};

	for (const FCase& Case : Cases)
	{
		CAPTURE(Case.bUnlimited, Case.Requested);
		FScopedUnlimitedBoneInfluences Scope(Case.bUnlimited, EXTRA_BONE_INFLUENCES);

		FSkinWeightVertexBuffer Buffer;
		Buffer.SetMaxBoneInfluences(Case.Requested);
		CHECK(Buffer.GetMaxBoneInfluences() == Case.Expected);
		CHECK(Buffer.GetBoneInfluenceType() == Case.ExpectedType);
	}
}

TEST_CASE("RenderAssets::SkinWeights::Weights survive storing and serializing in every layout", "[RenderAssets][SkinWeights]")
{
	// The weights of the vertices are in descending order, and are the same in 8 and 16 bits
	const TArray<FSkinWeightInfo> Weights = {
		MakeWeights({ 3 }, { 0xffff }),
		MakeWeights({ 1, 2, 7 }, { 0x8080, 0x4040, 0x3f3f }),
	};

	for (const bool bUnlimited : { false, true })
	{
		for (const bool b16BitIndex : { false, true })
		{
			for (const bool b16BitWeight : { false, true })
			{
				CAPTURE(bUnlimited, b16BitIndex, b16BitWeight);
				FScopedUnlimitedBoneInfluences Scope(bUnlimited, EXTRA_BONE_INFLUENCES);

				FSkinWeightVertexBuffer Buffer;
				Buffer.SetNeedsCPUAccess(true);
				Buffer.SetMaxBoneInfluences(bUnlimited ? MAX_TOTAL_INFLUENCES : EXTRA_BONE_INFLUENCES);
				Buffer.SetUse16BitBoneIndex(b16BitIndex);
				Buffer.SetUse16BitBoneWeight(b16BitWeight);
				Buffer = Weights;
				REQUIRE(Buffer.GetVariableBonesPerVertex() == bUnlimited);

				// Variable buffers store the used influences only, the others 8 per vertex
				CHECK(Buffer.GetDataVertexBuffer()->GetNumBoneWeights() == (bUnlimited ? 4u : 16u));

				TArray<uint8> Bytes;
				FMemoryWriter Writer(Bytes);
				Writer << Buffer;

				FSkinWeightVertexBuffer Loaded;
				Loaded.SetNeedsCPUAccess(true);
				FMemoryReader Reader(Bytes);
				Reader << Loaded;
				CHECK(!Reader.IsError());
				CHECK(Reader.Tell() == Bytes.Num());
				CHECK(Loaded.GetVariableBonesPerVertex() == bUnlimited);
				CHECK(Loaded.Use16BitBoneIndex() == b16BitIndex);
				CHECK(Loaded.Use16BitBoneWeight() == b16BitWeight);

				TArray<FSkinWeightInfo> LoadedWeights;
				Loaded.GetSkinWeights(LoadedWeights);
				REQUIRE(LoadedWeights.Num() == Weights.Num());
				CHECK(AreWeightsEqual(LoadedWeights[0], Weights[0]));
				CHECK(AreWeightsEqual(LoadedWeights[1], Weights[1]));
				CHECK(AreWeightsEqual(Loaded.GetVertexSkinWeights(1), Weights[1]));

				// A streamed buffer gets its layout from the metadata, copied or serialized, and its contents from raw data
				FSkinWeightVertexBuffer Copy;
				Copy.CopyMetaData(Loaded);

				TArray<uint8> MetaBytes;
				FMemoryWriter MetaWriter(MetaBytes);
				Loaded.SerializeMetaData(MetaWriter);
				FSkinWeightVertexBuffer Streamed;
				FMemoryReader MetaReader(MetaBytes);
				Streamed.SerializeMetaData(MetaReader);
				CHECK(MetaReader.Tell() == MetaBytes.Num());

				for (FSkinWeightVertexBuffer* Target : { &Copy, &Streamed })
				{
					Target->SetNeedsCPUAccess(true);
					Target->CopySkinWeightRawDataFromBuffer(Loaded.GetDataVertexBuffer()->GetWeightData(), Loaded.GetLookupVertexBuffer()->GetLookupData(), Loaded.GetNumVertices());
					CHECK(AreWeightsEqual(Target->GetVertexSkinWeights(0), Weights[0]));
					CHECK(AreWeightsEqual(Target->GetVertexSkinWeights(1), Weights[1]));
				}

				// Without a lookup buffer, the weights are all there is to copy
				if (!bUnlimited)
				{
					FSkinWeightVertexBuffer WeightsOnly;
					WeightsOnly.CopyMetaData(Loaded);
					WeightsOnly.SetNeedsCPUAccess(true);
					WeightsOnly.CopySkinWeightRawDataFromBuffer(Loaded.GetDataVertexBuffer()->GetWeightData(), Loaded.GetNumVertices());
					CHECK(AreWeightsEqual(WeightsOnly.GetVertexSkinWeights(1), Weights[1]));
				}

				FSkinWeightVertexBuffer Described;
				Described.GetDataVertexBuffer()->SetMetaData(2, Loaded.GetMaxBoneInfluences(), b16BitIndex, b16BitWeight);
				CHECK(Described.GetNumVertices() == 2);
				CHECK(Described.GetMaxBoneInfluences() == Loaded.GetMaxBoneInfluences());
				CHECK(Described.GetVariableBonesPerVertex() == bUnlimited);
				CHECK(Described.Use16BitBoneIndex() == b16BitIndex);
				CHECK(Described.Use16BitBoneWeight() == b16BitWeight);
				CHECK(Described.GetDataVertexBuffer()->GetNumBoneWeights() == 2 * Loaded.GetMaxBoneInfluences());
				FSkinWeightLookupVertexBuffer DescribedLookup;
				DescribedLookup.SetMetaData(2);
				CHECK(DescribedLookup.GetNumVertices() == 2);
				CHECK(DescribedLookup.GetVertexDataSize() == 2 * sizeof(uint32));

				// Copying a buffer takes its settings but not its contents
				const FSkinWeightVertexBuffer Constructed(Loaded);
				FSkinWeightVertexBuffer Assigned;
				Assigned = static_cast<const FSkinWeightVertexBuffer&>(Loaded);
				for (const FSkinWeightVertexBuffer* Target : { &Constructed, &std::as_const(Assigned) })
				{
					CHECK(Target->GetNeedsCPUAccess());
					CHECK(Target->GetMaxBoneInfluences() == Loaded.GetMaxBoneInfluences());
					CHECK(Target->GetVariableBonesPerVertex() == bUnlimited);
					CHECK(Target->Use16BitBoneIndex() == b16BitIndex);
					CHECK(Target->Use16BitBoneWeight() == b16BitWeight);
					CHECK(!Target->GetDataVertexBuffer()->IsWeightDataValid());
				}
			}
		}
	}
}

TEST_CASE("RenderAssets::SkinWeights::Skin weights serialize to the cooked layout", "[RenderAssets][SkinWeights]")
{
	FScopedUnlimitedBoneInfluences Scope(false, EXTRA_BONE_INFLUENCES);

	FSkinWeightVertexBuffer Buffer;
	Buffer.SetNeedsCPUAccess(true);
	Buffer.SetMaxBoneInfluences(MAX_INFLUENCES_PER_STREAM);
	Buffer = TArray<FSkinWeightInfo>{ MakeWeights({ 1, 2 }, { 0x8080, 0x7f7f }) };

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Writer << Buffer;

	const TArray<uint8> Expected = {
		0, 0,					// strip flags
		0, 0, 0, 0,				// variable bones per vertex
		4, 0, 0, 0,				// max bone influences
		4, 0, 0, 0,				// bone weights
		1, 0, 0, 0,				// vertices
		0, 0, 0, 0,				// 16 bit bone indices
		0, 0, 0, 0,				// 16 bit bone weights
		1, 0, 0, 0, 8, 0, 0, 0,	// element size and count
		1, 2, 0, 0, 0x80, 0x7f, 0, 0,
		0, 0,					// strip flags of the lookup buffer, which is empty
		0, 0, 0, 0,
		4, 0, 0, 0, 0, 0, 0, 0 };
	CHECK(Bytes == Expected);
}

TEST_CASE("RenderAssets::SkinWeights::Skin weights from before unlimited bone influences get a lookup buffer", "[RenderAssets][SkinWeights]")
{
	const TArray<uint8> Bytes = {
		0, 0,					// strip flags
		0, 0, 0, 0,				// extra bone influences
		8, 0, 0, 0,				// stride
		2, 0, 0, 0,				// vertices
		0, 0, 0, 0,				// 16 bit bone indices
		8, 0, 0, 0, 2, 0, 0, 0,	// element size and count
		5, 0, 0, 0, 255, 0, 0, 0,
		1, 2, 0, 0, 0x80, 0x7f, 0, 0 };

	FMemoryReader Reader(Bytes);
	Reader.SetCustomVersion(FAnimObjectVersion::GUID, FAnimObjectVersion::UnlimitedBoneInfluences - 1, TEXT("Dev-Anim"));
	Reader.SetCustomVersion(FUE5MainStreamObjectVersion::GUID, FUE5MainStreamObjectVersion::IncreasedSkinWeightPrecision - 1, TEXT("UE5-Main"));

	FSkinWeightVertexBuffer Loaded;
	Loaded.SetNeedsCPUAccess(true);
	Reader << Loaded;
	REQUIRE(!Reader.IsError());
	CHECK(Reader.Tell() == Bytes.Num());
	REQUIRE(Loaded.GetNumVertices() == 2);
	CHECK(AreWeightsEqual(Loaded.GetVertexSkinWeights(0), MakeWeights({ 5 }, { 0xffff })));
	CHECK(AreWeightsEqual(Loaded.GetVertexSkinWeights(1), MakeWeights({ 1, 2 }, { 0x8080, 0x7f7f })));

	// Shaders read this layout: the offset of the weights in the upper 24 bits, and the influence count in the lower 8
	REQUIRE(Loaded.GetLookupVertexBuffer()->GetNumVertices() == 2);
	const uint32* Lookup = reinterpret_cast<const uint32*>(Loaded.GetLookupVertexBuffer()->GetLookupData());
	CHECK(Lookup[0] == ((0 << 8) | 4));
	CHECK(Lookup[1] == ((8 << 8) | 4));

	// The other old layouts, with 8 influences or 16 bit bone indices
	for (const bool bExtraInfluences : { false, true })
	{
		for (const bool b16BitIndex : { false, true })
		{
			CAPTURE(bExtraInfluences, b16BitIndex);
			const int32 NumInfluences = bExtraInfluences ? EXTRA_BONE_INFLUENCES : MAX_INFLUENCES_PER_STREAM;
			int32 VertexSize = NumInfluences * (b16BitIndex ? 3 : 2);
			int32 NumVertices = 1;
			bool bExtra = bExtraInfluences;
			bool b16Bit = b16BitIndex;

			TArray<uint8> OldBytes = { 0, 0 }; // strip flags
			FMemoryWriter Writer(OldBytes, /*bIsPersistent*/ false, /*bSetOffset*/ true);
			Writer << bExtra << VertexSize << NumVertices << b16Bit;
			Writer << VertexSize << NumVertices;
			FSkinWeightInfo Expected = MakeWeights({}, {});
			for (int32 Index = 0; Index < NumInfluences; ++Index)
			{
				uint16 Bone = b16BitIndex ? 300 + Index : 3 + Index;
				Expected.InfluenceBones[Index] = Bone;
				if (b16BitIndex)
				{
					Writer << Bone;
				}
				else
				{
					uint8 SmallBone = (uint8)Bone;
					Writer << SmallBone;
				}
			}
			for (int32 Index = 0; Index < NumInfluences; ++Index)
			{
				uint8 Weight = 60 - Index;
				Expected.InfluenceWeights[Index] = Weight * 257; // the same weight in 16 bits
				Writer << Weight;
			}

			FMemoryReader OldReader(OldBytes);
			OldReader.SetCustomVersion(FAnimObjectVersion::GUID, FAnimObjectVersion::UnlimitedBoneInfluences - 1, TEXT("Dev-Anim"));
			OldReader.SetCustomVersion(FUE5MainStreamObjectVersion::GUID, FUE5MainStreamObjectVersion::IncreasedSkinWeightPrecision - 1, TEXT("UE5-Main"));
			FSkinWeightVertexBuffer OldLoaded;
			OldLoaded.SetNeedsCPUAccess(true);
			OldReader << OldLoaded;
			REQUIRE(!OldReader.IsError());
			CHECK(OldReader.Tell() == OldBytes.Num());
			REQUIRE(OldLoaded.GetNumVertices() == 1);
			CHECK(OldLoaded.GetMaxBoneInfluences() == NumInfluences);
			CHECK(OldLoaded.Use16BitBoneIndex() == b16BitIndex);
			CHECK(AreWeightsEqual(OldLoaded.GetVertexSkinWeights(0), Expected));
		}
	}
}

TEST_CASE("RenderAssets::SkinWeights::The bone of a single influence can be changed", "[RenderAssets][SkinWeights]")
{
	FSkinWeightVertexBuffer Buffer;
	Buffer.SetNeedsCPUAccess(true);
	Buffer = TArray<FSkinWeightInfo>{ MakeWeights({ 1 }, { 0xffff }), MakeWeights({ 2 }, { 0xffff }) };

	Buffer.SetBoneIndex(1, 0, 9);
	CHECK(Buffer.GetBoneIndex(1, 0) == 9);
	CHECK(Buffer.GetBoneWeight(1, 0) == 0xffff);
	CHECK(Buffer.GetBoneIndex(1, 4) == 0); // past the influences the buffer stores
	CHECK(AreWeightsEqual(Buffer.GetVertexSkinWeights(0), MakeWeights({ 1 }, { 0xffff })));
}

static FMeshToMeshVertData MakeClothVertex(float Weight)
{
	FMeshToMeshVertData Vertex;
	Vertex.PositionBaryCoordsAndDist = FVector4f(1.0f, 2.0f, 3.0f, 4.0f);
	Vertex.NormalBaryCoordsAndDist = FVector4f(5.0f, 6.0f, 7.0f, 8.0f);
	Vertex.TangentBaryCoordsAndDist = FVector4f(9.0f, 10.0f, 11.0f, 12.0f);
	Vertex.SourceMeshVertIndices[0] = 1;
	Vertex.SourceMeshVertIndices[1] = 2;
	Vertex.SourceMeshVertIndices[2] = 3;
	Vertex.SourceMeshVertIndices[3] = 0xffff;
	Vertex.Weight = Weight;
	return Vertex;
}

TEST_CASE("RenderAssets::SkinWeights::Cloth mapping data serializes", "[RenderAssets][SkinWeights]")
{
	SECTION("Buffer")
	{
		const TArray<FMeshToMeshVertData> Mapping = { MakeClothVertex(0.25f), MakeClothVertex(0.75f) };
		const TArray<FClothBufferIndexMapping> Sections = { { 10, 20, 30 } };
		FSkeletalMeshVertexClothBuffer Buffer;
		Buffer.Init(Mapping, Sections);

		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		Writer << Buffer;

		FSkeletalMeshVertexClothBuffer Loaded;
		FMemoryReader Reader(Bytes);
		Reader << Loaded;
		CHECK(!Reader.IsError());
		CHECK(Reader.Tell() == Bytes.Num());
		REQUIRE(Loaded.GetNumVertices() == 2);
		CHECK(Loaded.GetStride() == sizeof(FMeshToMeshVertData));
		CHECK(Loaded.MappingData(0) == Mapping[0]);
		CHECK(Loaded.MappingData(1) == Mapping[1]);
		REQUIRE(Loaded.GetClothIndexMapping().Num() == 1);
		CHECK(Loaded.GetClothIndexMapping()[0].BaseVertexIndex == 10);
		CHECK(Loaded.GetClothIndexMapping()[0].MappingOffset == 20);
		CHECK(Loaded.GetClothIndexMapping()[0].LODBiasStride == 30);

		// The metadata alone, as a streamed LOD has it before its data arrives
		TArray<uint8> MetaBytes;
		FMemoryWriter MetaWriter(MetaBytes);
		Loaded.SerializeMetaData(MetaWriter);
		FSkeletalMeshVertexClothBuffer Streamed;
		FMemoryReader MetaReader(MetaBytes);
		Streamed.SerializeMetaData(MetaReader);
		CHECK(MetaReader.Tell() == MetaBytes.Num());

		FSkeletalMeshVertexClothBuffer Described;
		Described.SetMetadata(Sections, sizeof(FMeshToMeshVertData), 2);
		for (const FSkeletalMeshVertexClothBuffer* Target : { &std::as_const(Streamed), &std::as_const(Described) })
		{
			CHECK(Target->GetNumVertices() == 2);
			CHECK(Target->GetVertexDataSize() == 2 * sizeof(FMeshToMeshVertData));
			REQUIRE(Target->GetClothIndexMapping().Num() == 1);
			CHECK(Target->GetClothIndexMapping()[0].MappingOffset == 20);
		}

		// A copy starts empty
		const FSkeletalMeshVertexClothBuffer Copy(Loaded);
		CHECK(Copy.GetNumVertices() == 0);
		CHECK(Copy.GetClothIndexMapping().IsEmpty());
		FSkeletalMeshVertexClothBuffer Assigned;
		Assigned = Loaded;
		CHECK(Assigned.GetNumVertices() == 0);
		CHECK(Assigned.GetClothIndexMapping().IsEmpty());
	}

	SECTION("The clothing asset of a section")
	{
		FClothingSectionData Saved;
		CHECK(!Saved.IsValid());
		Saved.AssetGuid = FGuid(1, 2, 3, 4);
		CHECK(!Saved.IsValid()); // no LOD yet
		Saved.AssetLodIndex = 5;
		CHECK(Saved.IsValid());

		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		Writer << Saved;

		FClothingSectionData Loaded;
		FMemoryReader Reader(Bytes);
		Reader << Loaded;
		CHECK(Reader.Tell() == Bytes.Num());
		CHECK(Loaded.AssetGuid == Saved.AssetGuid);
		CHECK(Loaded.AssetLodIndex == 5);
	}

	SECTION("A vertex from before it had a weight keeps the default weight")
	{
		// The old layout had two unused integers where the weight and the padding are now
		FMeshToMeshVertData Saved = MakeClothVertex(0.5f);
		Saved.Padding = 7;
		TArray<uint8> Bytes;
		FMemoryWriter Writer(Bytes);
		Writer << Saved;

		FMeshToMeshVertData Loaded;
		FMemoryReader Reader(Bytes);
		Reader.SetCustomVersion(FReleaseObjectVersion::GUID, FReleaseObjectVersion::WeightFMeshToMeshVertData - 1, TEXT("Release"));
		Reader << Loaded;
		CHECK(Reader.Tell() == Bytes.Num());
		CHECK(Loaded.Weight == 0.0f);
		CHECK(Loaded.Padding == 7);
		CHECK(Loaded.PositionBaryCoordsAndDist == Saved.PositionBaryCoordsAndDist);
		CHECK(Loaded.SourceMeshVertIndices[3] == 0xffff);
	}
}

TEST_CASE("RenderAssets::SkinWeights::Unified bones map to skeleton bones and back", "[RenderAssets][SkinWeights]")
{
	const TArray<uint16> UnifiedToSkeleton = { 0, 4, 2 };
	const FSkeletalMeshUnifiedBoneIndices Indices(UnifiedToSkeleton);
	REQUIRE(Indices.IsValid());
	CHECK(Indices.GetNumUnifiedBones() == 3);
	CHECK(Indices.GetUnifiedToSkeletonIndex(1) == 4);
	CHECK(Indices.GetSkeletonToUnifiedIndex(4) == 1);

	// In range without a unified bone, and out of range
	CHECK(Indices.IsSkeletonIndexInRange(3));
	CHECK(Indices.GetSkeletonToUnifiedIndex(3) == 0xffff);
	CHECK(!Indices.IsSkeletonIndexInRange(5));
	CHECK(Indices.GetSkeletonToUnifiedIndex(5) == 0xffff);

	CHECK(!FSkeletalMeshUnifiedBoneIndices({}).IsValid());
}

TEST_CASE("RenderAssets::SkinWeights::The skeletal mesh versions are registered", "[RenderAssets][SkinWeights]")
{
	// Saved packages refer to these GUIDs
	struct FCase
	{
		FGuid Guid;
		int32 LatestVersion;
	};
	const FCase Cases[] = {
		{ FGuid(0xD78A4A00, 0xE8584697, 0xBAA819B5, 0x487D46B4), FSkeletalMeshCustomVersion::LatestVersion },
		{ FGuid(0x5579F886, 0x933A4C1F, 0x83BA087B, 0x6361B92F), FRecomputeTangentCustomVersion::LatestVersion },
	};
	for (const FCase& Case : Cases)
	{
		const TOptional<FCustomVersion> Version = FCurrentCustomVersions::Get(Case.Guid);
		REQUIRE(Version.IsSet());
		CHECK(Version->Version == Case.LatestVersion);
	}
}

} // namespace UE::RenderAssets::Tests

#endif // WITH_LOW_LEVEL_TESTS
