// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Misc/ScopeExit.h"
#include "Rendering/SkinBoneInfluencesConsoleVariables.h"
#include "Rendering/SkinWeightProfile.h"
#include "Serialization/MemoryReader.h"
#include "Serialization/MemoryWriter.h"
#include "TestHarness.h"

namespace UE::RenderAssets::Tests::SkinWeightProfiles
{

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

static void InitBuffer(FSkinWeightVertexBuffer& Buffer, uint32 MaxBoneInfluences, bool bUse16BitBoneIndex, bool bUse16BitBoneWeight, const TArray<FSkinWeightInfo>& Weights)
{
	Buffer.SetNeedsCPUAccess(true);
	Buffer.SetMaxBoneInfluences(MaxBoneInfluences);
	Buffer.SetUse16BitBoneIndex(bUse16BitBoneIndex);
	Buffer.SetUse16BitBoneWeight(bUse16BitBoneWeight);
	Buffer = Weights;
}

/** Packs the overrides the way the profile build does: NumWeightsPerVertex slots per overridden vertex, in the buffer's widths. */
static FRuntimeSkinWeightProfileData MakeProfile(const FSkinWeightVertexBuffer& Buffer, const TArray<TPair<uint32, FSkinWeightInfo>>& Overrides)
{
	const uint32 BoneIndexByteSize = Buffer.GetBoneIndexByteSize();
	const uint32 BoneWeightByteSize = Buffer.GetBoneWeightByteSize();

	FRuntimeSkinWeightProfileData Profile;
	Profile.NumWeightsPerVertex = static_cast<uint8>(Buffer.GetMaxBoneInfluences());

	for (const TPair<uint32, FSkinWeightInfo>& Override : Overrides)
	{
		Profile.VertexIndexToInfluenceOffset.Add(Override.Key, Profile.VertexIndexToInfluenceOffset.Num());

		for (int32 InfluenceIndex = 0; InfluenceIndex < Profile.NumWeightsPerVertex; ++InfluenceIndex)
		{
			const FBoneIndexType Bone = Override.Value.InfluenceBones[InfluenceIndex];
			const uint16 Weight = Override.Value.InfluenceWeights[InfluenceIndex];

			const int32 BoneOffset = Profile.BoneIDs.AddZeroed(BoneIndexByteSize);
			FMemory::Memcpy(&Profile.BoneIDs[BoneOffset], &Bone, BoneIndexByteSize);

			const int32 WeightOffset = Profile.BoneWeights.AddZeroed(BoneWeightByteSize);
			if (BoneWeightByteSize == sizeof(uint16))
			{
				FMemory::Memcpy(&Profile.BoneWeights[WeightOffset], &Weight, sizeof(uint16));
			}
			else
			{
				Profile.BoneWeights[WeightOffset] = static_cast<uint8>(Weight >> 8);
			}
		}
	}

	return Profile;
}

TEST_CASE("RenderAssets::SkinWeightProfiles::A profile replaces the weights of its vertices in every layout", "[RenderAssets][SkinWeightProfiles]")
{
	// The overrides change the influence counts of vertices 0 (1 -> 3) and 2 (4 -> 1). Vertex 1 keeps its base weights.
	const TArray<FSkinWeightInfo> BaseWeights = {
		MakeWeights({ 3 }, { 65535 }),
		MakeWeights({ 1, 2 }, { 32768, 32767 }),
		MakeWeights({ 4, 5, 6, 7 }, { 16384, 16384, 16384, 16383 }),
	};
	const TArray<TPair<uint32, FSkinWeightInfo>> Overrides = {
		{ 0, MakeWeights({ 5, 6, 7 }, { 30000, 20000, 15535 }) },
		{ 2, MakeWeights({ 9 }, { 65535 }) },
	};
	TArray<FSkinWeightInfo> ExpectedWeights = BaseWeights;
	for (const TPair<uint32, FSkinWeightInfo>& Override : Overrides)
	{
		ExpectedWeights[Override.Key] = Override.Value;
	}

	struct FCase
	{
		uint32 MaxBoneInfluences;
		bool bUse16BitBoneIndex;
		bool bUse16BitBoneWeight;
		bool bAppliesDefault;
	};
	const FCase Cases[] = {
		{ MAX_TOTAL_INFLUENCES, false, false, false },
		{ MAX_TOTAL_INFLUENCES, true, false, false },
		{ MAX_TOTAL_INFLUENCES, false, true, false },
		{ MAX_TOTAL_INFLUENCES, true, true, false },
		{ MAX_TOTAL_INFLUENCES, true, true, true },
		{ 4, false, true, false },
		{ 4, true, false, false },
		{ 4, false, true, true },
	};

	IConsoleVariable& EnabledCVar = *SkinBoneInfluences::Private::CVarUnlimitedBoneInfluences;
	IConsoleVariable& ThresholdCVar = *SkinBoneInfluences::Private::CVarUnlimitedBoneInfluencesThreshold;
	const FName TestTag("SkinWeightProfileDataTests");
	EnabledCVar.Set(1, ECVF_SetByTemp, TestTag);
	ThresholdCVar.Set(EXTRA_BONE_INFLUENCES, ECVF_SetByTemp, TestTag);
	ON_SCOPE_EXIT
	{
		EnabledCVar.Unset(ECVF_SetByTemp, TestTag);
		ThresholdCVar.Unset(ECVF_SetByTemp, TestTag);
	};

	for (const FCase& Case : Cases)
	{
		CAPTURE(Case.MaxBoneInfluences, Case.bUse16BitBoneIndex, Case.bUse16BitBoneWeight, Case.bAppliesDefault);
		const bool bExpectsVariable = Case.MaxBoneInfluences == MAX_TOTAL_INFLUENCES;

		FSkinWeightVertexBuffer Base;
		InitBuffer(Base, Case.MaxBoneInfluences, Case.bUse16BitBoneIndex, Case.bUse16BitBoneWeight, BaseWeights);
		REQUIRE(Base.GetVariableBonesPerVertex() == bExpectsVariable);

		FSkinWeightVertexBuffer Expected;
		InitBuffer(Expected, Case.MaxBoneInfluences, Case.bUse16BitBoneIndex, Case.bUse16BitBoneWeight, ExpectedWeights);

		const FRuntimeSkinWeightProfileData Profile = MakeProfile(Base, Overrides);

		FSkinWeightVertexBuffer Overridden;
		Overridden.SetNeedsCPUAccess(true);
		Overridden.CopyMetaData(Base);
		Overridden.CopySkinWeightRawDataFromBuffer(Base.GetDataVertexBuffer()->GetWeightData(), Base.GetLookupVertexBuffer()->GetLookupData(), Base.GetNumVertices());
		if (Case.bAppliesDefault)
		{
			Profile.ApplyDefaultOverride(&Overridden);
		}
		else
		{
			Profile.ApplyOverrides(&Overridden);
		}

		REQUIRE(Overridden.GetNumVertices() == Expected.GetNumVertices());
		for (int32 VertexIndex = 0; VertexIndex < BaseWeights.Num(); ++VertexIndex)
		{
			CAPTURE(VertexIndex);
			CHECK(AreWeightsEqual(Overridden.GetVertexSkinWeights(VertexIndex), Expected.GetVertexSkinWeights(VertexIndex)));

			if (bExpectsVariable)
			{
				uint32 OverriddenOffset = 0;
				uint32 OverriddenCount = 0;
				Overridden.GetVertexInfluenceOffsetCount(VertexIndex, OverriddenOffset, OverriddenCount);

				uint32 ExpectedOffset = 0;
				uint32 ExpectedCount = 0;
				Expected.GetVertexInfluenceOffsetCount(VertexIndex, ExpectedOffset, ExpectedCount);

				CHECK(OverriddenCount == ExpectedCount);
				CHECK(OverriddenOffset == ExpectedOffset);
			}
		}
	}
}

TEST_CASE("RenderAssets::SkinWeightProfiles::Profiles serialize to the cooked layout", "[RenderAssets][SkinWeightProfiles]")
{
	FSkinWeightProfilesData Profiles;
	FRuntimeSkinWeightProfileData& Profile = Profiles.AddOverrideData("A");
	Profile.BoneIDs = { 5, 6 };
	Profile.BoneWeights = { 200, 55 };
	Profile.NumWeightsPerVertex = 2;
	Profile.VertexIndexToInfluenceOffset.Add(7, 0);

	const TArray<uint8> Expected = {
		1, 0, 0, 0,							// profiles
		2, 0, 0, 0, 'A', 0,
		2, 0, 0, 0, 5, 6,					// bones
		2, 0, 0, 0, 200, 55,				// weights
		2,									// weights per vertex
		1, 0, 0, 0, 7, 0, 0, 0, 0, 0, 0, 0	// vertex and its first influence
	};

	TArray<uint8> Bytes;
	FMemoryWriter Writer(Bytes);
	Writer << Profiles;
	CHECK(Bytes == Expected);

	FSkinWeightProfilesData Loaded;
	FMemoryReader Reader(Expected);
	Reader << Loaded;
	CHECK(!Reader.IsError());
	CHECK(Reader.Tell() == Expected.Num());
	const FRuntimeSkinWeightProfileData* LoadedProfile = Loaded.GetOverrideData("A");
	REQUIRE(LoadedProfile);
	CHECK(LoadedProfile->BoneIDs == Profile.BoneIDs);
	CHECK(LoadedProfile->BoneWeights == Profile.BoneWeights);
	CHECK(LoadedProfile->NumWeightsPerVertex == 2);
	CHECK(LoadedProfile->VertexIndexToInfluenceOffset.FindRef(7, MAX_uint32) == 0);

	// Of a LOD that is not loaded, only the names are known
	TArray<uint8> MetaBytes;
	FMemoryWriter MetaWriter(MetaBytes);
	Profiles.SerializeMetaData(MetaWriter);
	CHECK(MetaBytes == TArray<uint8>{ 1, 0, 0, 0, 2, 0, 0, 0, 'A', 0 });

	FSkinWeightProfilesData Streamed;
	FMemoryReader MetaReader(MetaBytes);
	Streamed.SerializeMetaData(MetaReader);
	CHECK(MetaReader.Tell() == MetaBytes.Num());
	REQUIRE(Streamed.ContainsProfile("A"));
	CHECK(!Streamed.ContainsProfile("B"));
	CHECK(Streamed.GetOverrideData("A")->BoneIDs.IsEmpty());

	Loaded.ReleaseCPUResources();
	REQUIRE(Loaded.ContainsProfile("A"));
	CHECK(Loaded.GetOverrideData("A")->BoneIDs.IsEmpty());
}

TEST_CASE("RenderAssets::SkinWeightProfiles::Empty layers of a stack do not matter once it is normalized", "[RenderAssets][SkinWeightProfiles]")
{
	const FSkinWeightProfileStack Empty;
	const FSkinWeightProfileStack First(FName("A"));
	const FSkinWeightProfileStack Second(FName(), FName("A"));
	const FSkinWeightProfileStack Both(FName("A"), FName("B"));

	CHECK(Empty.IsEmpty());
	CHECK(!Second.IsEmpty());
	CHECK(First != Second);
	CHECK(Second.Normalized() == First);
	CHECK(GetTypeHash(Second.Normalized()) == GetTypeHash(First));
	CHECK(Both.Normalized() == Both);
	CHECK(Both != FSkinWeightProfileStack(FName("B"), FName("A")));
	CHECK(Both.GetUniqueId() == TEXT("A-B"));
	CHECK(First.GetUniqueId() == TEXT("A-None"));
}

TEST_CASE("RenderAssets::SkinWeightProfiles::A default profile replaces the base buffer until it is cleared", "[RenderAssets][SkinWeightProfiles]")
{
	const FSkinWeightInfo BaseWeights = MakeWeights({ 1 }, { 0xffff });
	const FSkinWeightInfo ProfileWeights = MakeWeights({ 2, 3 }, { 0x8080, 0x7f7f });
	const FSkinWeightProfileStack Stack(FName("A"));

	FSkinWeightVertexBuffer Base;
	InitBuffer(Base, 4, false, false, { BaseWeights, BaseWeights });

	FSkinWeightProfilesData Profiles;
	Profiles.Init(&Base);
	Profiles.AddOverrideData("A") = MakeProfile(Base, { { 1, ProfileWeights } });

	Profiles.CreateDefaultOverrideBuffer("Missing", "Owner");
	CHECK(!Profiles.IsDefaultOverridden());
	CHECK(!Profiles.GetDefaultOverrideBuffer());

	SECTION("Created from the base weights")
	{
		Profiles.CreateDefaultOverrideBuffer("A", "Owner");
		CHECK(Profiles.IsDefaultOverridden());
		CHECK(!Profiles.IsStaticOverridden());
		CHECK(Profiles.GetDefaultProfileStack() == Stack);
		CHECK(Profiles.ContainsOverrideBuffer(Stack));
		CHECK(!Profiles.GetOverrideBuffer(Stack)); // the default needs no override

		const FSkinWeightVertexBuffer* Buffer = Profiles.GetDefaultOverrideBuffer();
		REQUIRE(Buffer);
		CHECK(AreWeightsEqual(Buffer->GetVertexSkinWeights(0), BaseWeights));
		CHECK(AreWeightsEqual(Buffer->GetVertexSkinWeights(1), ProfileWeights));
		CHECK(AreWeightsEqual(Base.GetVertexSkinWeights(1), BaseWeights));
	}

	SECTION("Chosen from the buffers that exist")
	{
		CHECK(Profiles.GetResourcesSize() == 0);
		CHECK(Profiles.GetCPUAccessMemoryOverhead() == 0);

		REQUIRE(FSkinWeightProfilesData::AllowCPU()); // otherwise the base weights have to be read back from the GPU
		Profiles.InitialiseProfileBuffer(Stack);
		const FSkinWeightVertexBuffer* Buffer = Profiles.GetOverrideBuffer(Stack);
		REQUIRE(Buffer);
		CHECK(Buffer->GetVertexDataSize() > 0);
		CHECK(Profiles.GetResourcesSize() == Buffer->GetVertexDataSize());
		CHECK(Profiles.GetCPUAccessMemoryOverhead() == Buffer->GetVertexDataSize());
		CHECK(Profiles.IsCurrentOverrideBuffer(Stack, Buffer));
		CHECK(Profiles.GetReadbackStatus() == FSkinWeightProfilesData::EReadbackStatus::BufferInitialized);

		Profiles.SetDefaultProfileStack(Stack);
		CHECK(Profiles.IsDefaultOverridden());
		CHECK(Profiles.GetDefaultOverrideBuffer() == Buffer);
	}

	SECTION("Chosen before it has a buffer")
	{
		Profiles.SetDefaultProfileStack(Stack);
		CHECK(Profiles.IsDefaultOverridden());
		CHECK(Profiles.GetDefaultProfileStack() == Stack);
		CHECK(!Profiles.GetDefaultOverrideBuffer());
	}

	const bool bHadBuffer = Profiles.ContainsOverrideBuffer(Stack);
	Profiles.ClearDefaultProfileStack();
	CHECK(!Profiles.IsDefaultOverridden());
	CHECK(!Profiles.GetDefaultOverrideBuffer());
	CHECK(Profiles.GetDefaultProfileStack().IsEmpty());
	CHECK(Profiles.ContainsOverrideBuffer(Stack) == (bHadBuffer && WITH_EDITOR)); // an editor viewport can still use the buffer

	Profiles.ReleaseResources();
	CHECK(!Profiles.ContainsOverrideBuffer(Stack));
}

#if !WITH_EDITOR
TEST_CASE("RenderAssets::SkinWeightProfiles::Overriding the base buffer leaves no other profile to choose", "[RenderAssets][SkinWeightProfiles]")
{
	const FSkinWeightInfo ProfileWeights = MakeWeights({ 2, 3 }, { 0x8080, 0x7f7f });
	const FSkinWeightProfileStack Other(FName("B"));

	FSkinWeightVertexBuffer Base;
	InitBuffer(Base, 4, false, false, { MakeWeights({ 1 }, { 0xffff }) });

	FSkinWeightProfilesData Profiles;
	Profiles.Init(&Base);
	Profiles.AddOverrideData("A") = MakeProfile(Base, { { 0, ProfileWeights } });
	Profiles.AddOverrideData("B") = MakeProfile(Base, { { 0, MakeWeights({ 4 }, { 0xffff }) } });
	Profiles.OverrideBaseBuffer("A");

	CHECK(AreWeightsEqual(Base.GetVertexSkinWeights(0), ProfileWeights));
	CHECK(Profiles.IsDefaultOverridden());
	CHECK(Profiles.IsStaticOverridden());
	CHECK(Profiles.GetDefaultProfileStack() == FSkinWeightProfileStack(FName("A")));
	CHECK(!Profiles.GetDefaultOverrideBuffer());

	Profiles.InitialiseProfileBuffer(Other);
	CHECK(!Profiles.GetOverrideBuffer(Other));
}
#endif

TEST_CASE("RenderAssets::SkinWeightProfiles::The override warning is asked for once", "[RenderAssets][SkinWeightProfiles]")
{
	FSkinWeightProfilesData Profiles;
	CHECK(Profiles.ShouldEmitOverrideWarning());
	CHECK(!Profiles.ShouldEmitOverrideWarning());
}

} // namespace UE::RenderAssets::Tests::SkinWeightProfiles

#endif // WITH_LOW_LEVEL_TESTS
