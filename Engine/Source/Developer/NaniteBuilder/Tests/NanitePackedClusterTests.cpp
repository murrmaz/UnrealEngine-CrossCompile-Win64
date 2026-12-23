// Copyright Epic Games, Inc. All Rights Reserved.
// Use of this file is governed by the Unreal Engine End User License Agreement in LICENSE.txt (https://www.unrealengine.com/eula), unless a custom license from Epic governs your use.

#if WITH_LOW_LEVEL_TESTS

#include "Encode/NaniteEncodeFixup.h"
#include "Encode/NaniteEncodePackedCluster.h"

#include "TestHarness.h"

namespace Nanite::PackedClusterTests
{

// One bit field of a packed cluster: where it lives, and how the encoder writes its highest and lowest stored values
struct FBitField
{
	const char* Name;
	uint32 FPackedCluster::* Word;
	uint32 NumBits;
	uint32 Offset;
	uint32 StoredHigh; // The bits the field holds after SetHigh
	void (*SetHigh)(FPackedCluster&);
	void (*SetLow)(FPackedCluster&); // Stores 0
};

static FPackedCluster MakeCluster(uint8 Fill)
{
	FPackedCluster Cluster;
	FMemory::Memset(&Cluster, Fill, sizeof(Cluster));
	return Cluster;
}

static bool SameBytes(const FPackedCluster& A, const FPackedCluster& B)
{
	return FMemory::Memcmp(&A, &B, sizeof(FPackedCluster)) == 0;
}

static uint32 FieldMask(const FBitField& Field)
{
	return ((1u << Field.NumBits) - 1u) << Field.Offset;
}

static float FromFloat10(uint32 Bits)
{
	FFloat16 Half;
	Half.Encoded = uint16(Bits << 5);
	return Half.GetFloat();
}

using namespace Nanite::PackedClusterBits;

static const FBitField Fields[] =
{
	{ "NumVerts", &FPackedCluster::NumVerts_PositionOffset, 14, 0, 0x3FFF, [](FPackedCluster& C) { SetNumVerts(C, 0x3FFF); }, [](FPackedCluster& C) { SetNumVerts(C, 0); } },
	{ "PositionOffset", &FPackedCluster::NumVerts_PositionOffset, 18, 14, 0x3FFFF, [](FPackedCluster& C) { SetPositionOffset(C, 0x3FFFF); }, [](FPackedCluster& C) { SetPositionOffset(C, 0); } },
	{ "NumTris", &FPackedCluster::NumTris_IndexOffset, 8, 0, 0xFF, [](FPackedCluster& C) { SetNumTris(C, 0xFF); }, [](FPackedCluster& C) { SetNumTris(C, 0); } },
	{ "IndexOffset", &FPackedCluster::NumTris_IndexOffset, 24, 8, 0xFFFFFF, [](FPackedCluster& C) { SetIndexOffset(C, 0xFFFFFF); }, [](FPackedCluster& C) { SetIndexOffset(C, 0); } },
	// Stored as BitsPerIndex - 1
	{ "BitsPerIndex", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 3, 0, 0x7, [](FPackedCluster& C) { SetBitsPerIndex(C, 8); }, [](FPackedCluster& C) { SetBitsPerIndex(C, 1); } },
	// Stored relative to NANITE_MIN_POSITION_PRECISION
	{ "PosPrecision", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 6, 3, 0x3F, [](FPackedCluster& C) { SetPosPrecision(C, NANITE_MIN_POSITION_PRECISION + 0x3F); }, [](FPackedCluster& C) { SetPosPrecision(C, NANITE_MIN_POSITION_PRECISION); } },
	{ "PosBitsX", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 5, 9, 0x1F, [](FPackedCluster& C) { SetPosBitsX(C, 0x1F); }, [](FPackedCluster& C) { SetPosBitsX(C, 0); } },
	{ "PosBitsY", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 5, 14, 0x1F, [](FPackedCluster& C) { SetPosBitsY(C, 0x1F); }, [](FPackedCluster& C) { SetPosBitsY(C, 0); } },
	{ "PosBitsZ", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 5, 19, 0x1F, [](FPackedCluster& C) { SetPosBitsZ(C, 0x1F); }, [](FPackedCluster& C) { SetPosBitsZ(C, 0); } },
	{ "NormalPrecision", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 4, 24, 0xF, [](FPackedCluster& C) { SetNormalPrecision(C, 0xF); }, [](FPackedCluster& C) { SetNormalPrecision(C, 0); } },
	{ "TangentPrecision", &FPackedCluster::BitsPerIndex_PosPrecision_PosBits_NormalPrecision_TangentPrecision, 4, 28, 0xF, [](FPackedCluster& C) { SetTangentPrecision(C, 0xF); }, [](FPackedCluster& C) { SetTangentPrecision(C, 0); } },
	{ "Flags", &FPackedCluster::Flags_NumClusterBoneInfluences, 4, 0, 0xF, [](FPackedCluster& C) { SetFlags(C, 0xF); }, [](FPackedCluster& C) { SetFlags(C, 0); } },
	{ "NumClusterBoneInfluences", &FPackedCluster::Flags_NumClusterBoneInfluences, 5, 4, 0x1F, [](FPackedCluster& C) { SetNumClusterBoneInfluences(C, 0x1F); }, [](FPackedCluster& C) { SetNumClusterBoneInfluences(C, 0); } },
	{ "DeformationDataOffset", &FPackedCluster::Flags_NumClusterBoneInfluences, 15, 10, 0x7FFF, [](FPackedCluster& C) { SetDeformationDataOffset(C, 0x7FFF); }, [](FPackedCluster& C) { SetDeformationDataOffset(C, 0); } },
	{ "AttributeOffset", &FPackedCluster::AttributeOffset_BitsPerAttribute, 22, 0, 0x3FFFFF, [](FPackedCluster& C) { SetAttributeOffset(C, 0x3FFFFF); }, [](FPackedCluster& C) { SetAttributeOffset(C, 0); } },
	{ "BitsPerAttribute", &FPackedCluster::AttributeOffset_BitsPerAttribute, 10, 22, 0x3FF, [](FPackedCluster& C) { SetBitsPerAttribute(C, 0x3FF); }, [](FPackedCluster& C) { SetBitsPerAttribute(C, 0); } },
	{ "DecodeInfoOffset", &FPackedCluster::DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, 22, 0, 0x3FFFFF, [](FPackedCluster& C) { SetDecodeInfoOffset(C, 0x3FFFFF); }, [](FPackedCluster& C) { SetDecodeInfoOffset(C, 0); } },
	{ "HasTangents", &FPackedCluster::DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, 1, 22, 0x1, [](FPackedCluster& C) { SetHasTangents(C, true); }, [](FPackedCluster& C) { SetHasTangents(C, false); } },
	{ "HasSkinning", &FPackedCluster::DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, 1, 23, 0x1, [](FPackedCluster& C) { SetHasSkinning(C, true); }, [](FPackedCluster& C) { SetHasSkinning(C, false); } },
	{ "NumUVs", &FPackedCluster::DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, 3, 24, 0x7, [](FPackedCluster& C) { SetNumUVs(C, 0x7); }, [](FPackedCluster& C) { SetNumUVs(C, 0); } },
	{ "ColorMode", &FPackedCluster::DecodeInfoOffset_HasTangents_Skinning_NumUVs_ColorMode, 1, 27, 0x1, [](FPackedCluster& C) { SetColorMode(C, 0x1); }, [](FPackedCluster& C) { SetColorMode(C, 0); } },
	{ "ColorBitsR", &FPackedCluster::ColorBits_GroupIndex, 4, 0, 0xF, [](FPackedCluster& C) { SetColorBitsR(C, 0xF); }, [](FPackedCluster& C) { SetColorBitsR(C, 0); } },
	{ "ColorBitsG", &FPackedCluster::ColorBits_GroupIndex, 4, 4, 0xF, [](FPackedCluster& C) { SetColorBitsG(C, 0xF); }, [](FPackedCluster& C) { SetColorBitsG(C, 0); } },
	{ "ColorBitsB", &FPackedCluster::ColorBits_GroupIndex, 4, 8, 0xF, [](FPackedCluster& C) { SetColorBitsB(C, 0xF); }, [](FPackedCluster& C) { SetColorBitsB(C, 0); } },
	{ "ColorBitsA", &FPackedCluster::ColorBits_GroupIndex, 4, 12, 0xF, [](FPackedCluster& C) { SetColorBitsA(C, 0xF); }, [](FPackedCluster& C) { SetColorBitsA(C, 0); } },
	{ "GroupIndex", &FPackedCluster::ColorBits_GroupIndex, 16, 16, 0xFFFF, [](FPackedCluster& C) { SetGroupIndex(C, 0xFFFF); }, [](FPackedCluster& C) { SetGroupIndex(C, 0); } },
	{ "ExtendedDataOffset", &FPackedCluster::ExtendedDataOffset_Num, 22, 0, 0x3FFFFF, [](FPackedCluster& C) { SetExtendedDataOffset(C, 0x3FFFFF); }, [](FPackedCluster& C) { SetExtendedDataOffset(C, 0); } },
	{ "ExtendedDataNum", &FPackedCluster::ExtendedDataOffset_Num, 10, 22, 0x3FF, [](FPackedCluster& C) { SetExtendedDataNum(C, 0x3FF); }, [](FPackedCluster& C) { SetExtendedDataNum(C, 0); } },
	{ "BrickDataOffset", &FPackedCluster::BrickDataOffset_Num, 22, 0, 0x3FFFFF, [](FPackedCluster& C) { SetBrickDataOffset(C, 0x3FFFFF); }, [](FPackedCluster& C) { SetBrickDataOffset(C, 0); } },
	{ "BrickDataNum", &FPackedCluster::BrickDataOffset_Num, 10, 22, 0x3FF, [](FPackedCluster& C) { SetBrickDataNum(C, 0x3FF); }, [](FPackedCluster& C) { SetBrickDataNum(C, 0); } },
	// Shares the low 16 bits of BrickDataOffset; curve and voxel clusters are mutually exclusive
	{ "CurveSkinningIndex", &FPackedCluster::BrickDataOffset_Num, 16, 0, 0xFFFF, [](FPackedCluster& C) { SetCurveSkinningIndex(C, 0xFFFF); }, [](FPackedCluster& C) { SetCurveSkinningIndex(C, 0); } },
	// Shares BrickDataNum
	{ "CurveFadingIndex", &FPackedCluster::BrickDataOffset_Num, 10, 22, 0x3FF, [](FPackedCluster& C) { SetCurveFadingIndex(C, 0x3FF); }, [](FPackedCluster& C) { SetCurveFadingIndex(C, 0); } },
	{ "NumCurves", &FPackedCluster::NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, 8, 0, 0xFF, [](FPackedCluster& C) { SetNumCurves(C, 0xFF); }, [](FPackedCluster& C) { SetNumCurves(C, 0); } },
	{ "NumPointsPerCurve", &FPackedCluster::NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, 8, 8, 0xFF, [](FPackedCluster& C) { SetNumPointsPerCurve(C, 0xFF); }, [](FPackedCluster& C) { SetNumPointsPerCurve(C, 0); } },
	// The largest scale, 255, is stored as the float10 of 1.0
	{ "CurveRadiusScale", &FPackedCluster::NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, 10, 16, 0x1E0, [](FPackedCluster& C) { SetCurveRadiusScale(C, 255.f); }, [](FPackedCluster& C) { SetCurveRadiusScale(C, 0.f); } },
	{ "CurveRadiusBits", &FPackedCluster::NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, 4, 26, 0xF, [](FPackedCluster& C) { SetCurveRadiusBits(C, 0xF); }, [](FPackedCluster& C) { SetCurveRadiusBits(C, 0); } },
	{ "HasCurveRadius", &FPackedCluster::NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, 1, 30, 0x1, [](FPackedCluster& C) { SetHasCurveRadius(C, true); }, [](FPackedCluster& C) { SetHasCurveRadius(C, false); } },
	// Half floats; -65504 is the largest finite half, 0xFBFF
	{ "ParentLODError", &FPackedCluster::ParentLODError_ParentSphereBoundRadius, 16, 0, 0xFBFF, [](FPackedCluster& C) { SetParentLODError(C, -65504.f); }, [](FPackedCluster& C) { SetParentLODError(C, 0.f); } },
	{ "ParentSphereBoundRadius", &FPackedCluster::ParentLODError_ParentSphereBoundRadius, 16, 16, 0xFBFF, [](FPackedCluster& C) { SetParentSphereBoundRadius(C, -65504.f); }, [](FPackedCluster& C) { SetParentSphereBoundRadius(C, 0.f); } },
};

} // namespace Nanite::PackedClusterTests

TEST_CASE("NaniteBuilder::PackedClusterBits::Fields", "[NaniteBuilder][Nanite]")
{
	using namespace Nanite;
	using namespace Nanite::PackedClusterTests;

	SECTION("A field written at its highest value into a zeroed cluster sets only its own bits")
	{
		for (const FBitField& Field : Fields)
		{
			INFO(Field.Name);
			FPackedCluster Cluster = MakeCluster(0x00);
			Field.SetHigh(Cluster);

			FPackedCluster Expected = MakeCluster(0x00);
			Expected.*Field.Word = Field.StoredHigh << Field.Offset;
			CHECK(GetBits(Cluster.*Field.Word, Field.NumBits, Field.Offset) == Field.StoredHigh);
			CHECK(SameBytes(Cluster, Expected));
		}
	}

	SECTION("A field written as 0 into a cluster of all ones clears only its own bits")
	{
		for (const FBitField& Field : Fields)
		{
			INFO(Field.Name);
			FPackedCluster Cluster = MakeCluster(0xFF);
			Field.SetLow(Cluster);

			FPackedCluster Expected = MakeCluster(0xFF);
			Expected.*Field.Word &= ~FieldMask(Field);
			CHECK(SameBytes(Cluster, Expected));
		}
	}

	SECTION("Fields that share a word keep their values when all are written at their highest")
	{
		// The curve skinning and fading indices reuse the brick data bits, so they are left out
		auto ReusesBrickData = [](const FBitField& Field)
		{
			return FCStringAnsi::Strcmp(Field.Name, "CurveSkinningIndex") == 0 || FCStringAnsi::Strcmp(Field.Name, "CurveFadingIndex") == 0;
		};

		FPackedCluster Cluster = MakeCluster(0x00);
		for (const FBitField& Field : Fields)
		{
			if (!ReusesBrickData(Field))
			{
				Field.SetHigh(Cluster);
			}
		}
		for (const FBitField& Field : Fields)
		{
			if (!ReusesBrickData(Field))
			{
				INFO(Field.Name);
				CHECK(GetBits(Cluster.*Field.Word, Field.NumBits, Field.Offset) == Field.StoredHigh);
			}
		}
		// Bit 9 of the flags word is the runtime ray tracing leaf bit, which the encoder never writes
		CHECK(GetBits(Cluster.Flags_NumClusterBoneInfluences, 1, NANITE_CLUSTER_RAYTRACING_LEAF_STORAGE_BIT) == 0);
	}

	SECTION("Out of range group and curve skinning indices are cut to 16 bits")
	{
		FPackedCluster Cluster = MakeCluster(0x00);
		PackedClusterBits::SetGroupIndex(Cluster, 0x12345);
		CHECK(GetBits(Cluster.ColorBits_GroupIndex, 16, 16) == 0x2345);
		PackedClusterBits::SetCurveSkinningIndex(Cluster, 0x12345);
		CHECK(GetBits(Cluster.BrickDataOffset_Num, 16, 0) == 0xFFFF);
	}

	SECTION("The getters read back what the setters wrote, next to neighbours at their highest")
	{
		FPackedCluster Cluster = MakeCluster(0xFF);
		PackedClusterBits::SetNumVerts(Cluster, 123);
		PackedClusterBits::SetNumTris(Cluster, 45);
		PackedClusterBits::SetFlags(Cluster, NANITE_CLUSTER_FLAG_ROOT_LEAF | NANITE_CLUSTER_FLAG_ROOT_GROUP);
		CHECK(PackedClusterBits::GetNumVerts(Cluster) == 123);
		CHECK(PackedClusterBits::GetNumTris(Cluster) == 45);
		CHECK(PackedClusterBits::GetFlags(Cluster) == (NANITE_CLUSTER_FLAG_ROOT_LEAF | NANITE_CLUSTER_FLAG_ROOT_GROUP));
		CHECK(GetBits(Cluster.NumVerts_PositionOffset, 18, 14) == 0x3FFFF);
		CHECK(GetBits(Cluster.NumTris_IndexOffset, 24, 8) == 0xFFFFFF);
		CHECK(GetBits(Cluster.Flags_NumClusterBoneInfluences, 28, 4) == 0xFFFFFFF);
	}
}

TEST_CASE("NaniteBuilder::PackedClusterBits::ToFloat10", "[NaniteBuilder][Nanite]")
{
	using namespace Nanite;
	using namespace Nanite::PackedClusterTests;

	SECTION("Known values encode to the top 10 bits of their half float")
	{
		CHECK(PackedClusterBits::ToFloat10(0.f) == 0x000);
		CHECK(PackedClusterBits::ToFloat10(0.5f) == 0x1C0);
		CHECK(PackedClusterBits::ToFloat10(1.f) == 0x1E0);
		CHECK(PackedClusterBits::ToFloat10(1.5f) == 0x1F0);
		CHECK(PackedClusterBits::ToFloat10(2.f) == 0x200);
	}

	SECTION("Values with 5 mantissa bits or fewer round trip exactly")
	{
		for (float Value : { 0.f, 0.25f, 0.5f, 1.f, 1.03125f, 1.5f, 2.f, 3.75f, 100.f })
		{
			INFO(Value);
			CHECK(FromFloat10(PackedClusterBits::ToFloat10(Value)) == Value);
		}
	}

	SECTION("Finer mantissa bits are cut, not rounded, and the sign is dropped")
	{
		// 1 + 1/64 needs the sixth mantissa bit
		CHECK(FromFloat10(PackedClusterBits::ToFloat10(1.015625f)) == 1.f);
		CHECK(PackedClusterBits::ToFloat10(-1.5f) == PackedClusterBits::ToFloat10(1.5f));
	}

	SECTION("The curve radius scale stores the float10 of the scale over 255")
	{
		FPackedCluster Cluster = MakeCluster(0x00);
		PackedClusterBits::SetCurveRadiusScale(Cluster, 127.5f);
		CHECK(FromFloat10(GetBits(Cluster.NumCurves_NumPoints_CurveRadiusScale_CRBits_HasCR, 10, 16)) == 0.5f);
	}
}

TEST_CASE("NaniteBuilder::PackedClusterBits::Layout", "[NaniteBuilder][Nanite]")
{
	using namespace Nanite;
	using namespace Nanite::PackedClusterTests;

	SECTION("The flags word the encoder writes is where the streaming manager reads it")
	{
		FPackedCluster Cluster = MakeCluster(0x00);
		PackedClusterBits::SetFlags(Cluster, NANITE_CLUSTER_FLAG_FULL_LEAF);
		PackedClusterBits::SetNumClusterBoneInfluences(Cluster, 7);
		PackedClusterBits::SetDeformationDataOffset(Cluster, 0x1234);

		// The streaming manager reads the dword at this offset (NaniteStreamingManager.cpp); RenderAssets pins the offset
		uint32 FlagsWord = 0;
		FMemory::Memcpy(&FlagsWord, reinterpret_cast<const uint8*>(&Cluster) + STRUCT_OFFSET(FPackedCluster, Flags_NumClusterBoneInfluences), sizeof(FlagsWord));
		CHECK(FlagsWord == (NANITE_CLUSTER_FLAG_FULL_LEAF | (7u << 4) | (0x1234u << 10)));

		// The streaming manager sets the ray tracing leaf bit; the encoder's fields keep their values
		FlagsWord |= 1u << NANITE_CLUSTER_RAYTRACING_LEAF_STORAGE_BIT;
		FMemory::Memcpy(reinterpret_cast<uint8*>(&Cluster) + STRUCT_OFFSET(FPackedCluster, Flags_NumClusterBoneInfluences), &FlagsWord, sizeof(FlagsWord));
		CHECK(PackedClusterBits::GetFlags(Cluster) == NANITE_CLUSTER_FLAG_FULL_LEAF);
		CHECK(GetBits(Cluster.Flags_NumClusterBoneInfluences, 5, 4) == 7);
		CHECK(GetBits(Cluster.Flags_NumClusterBoneInfluences, 15, 10) == 0x1234);
	}

	SECTION("A hierarchy location the encoder writes reads back as the same node and child, each at its highest")
	{
		const uint32 MaxNodeIndex = (1u << NANITE_MAX_NODES_PER_PRIMITIVE_BITS) - 1u;
		const uint32 MaxChildIndex = NANITE_MAX_BVH_NODE_FANOUT - 1u;

		const FFixupChunk::FHierarchyLocation Both = MakeHierarchyLocation(MaxNodeIndex, MaxChildIndex);
		CHECK(Both.GetNodeIndex() == MaxNodeIndex);
		CHECK(Both.GetChildIndex() == MaxChildIndex);

		const FFixupChunk::FHierarchyLocation NodeOnly = MakeHierarchyLocation(MaxNodeIndex, 0);
		CHECK(NodeOnly.GetNodeIndex() == MaxNodeIndex);
		CHECK(NodeOnly.GetChildIndex() == 0);

		const FFixupChunk::FHierarchyLocation ChildOnly = MakeHierarchyLocation(0, MaxChildIndex);
		CHECK(ChildOnly.GetNodeIndex() == 0);
		CHECK(ChildOnly.GetChildIndex() == MaxChildIndex);
	}

	SECTION("Vertex reuse batch info holds the batches for up to 3 material ranges")
	{
		FPackedCluster Cluster = MakeCluster(0xFF);
		TArray<uint32> BatchInfo = { 11, 22, 33 };
		PackedClusterBits::SetVertResourceBatchInfo(Cluster, BatchInfo, 0, 3);

		FPackedCluster Expected = MakeCluster(0xFF);
		Expected.VertReuseBatchInfo[0] = 11;
		Expected.VertReuseBatchInfo[1] = 22;
		Expected.VertReuseBatchInfo[2] = 33;
		Expected.VertReuseBatchInfo[3] = 0;
		CHECK(SameBytes(Cluster, Expected));
	}

	SECTION("Vertex reuse batch info points into the page for more than 3 material ranges")
	{
		FPackedCluster Cluster = MakeCluster(0xFF);
		TArray<uint32> BatchInfo = { 11, 22, 33, 44, 55 };
		PackedClusterBits::SetVertResourceBatchInfo(Cluster, BatchInfo, 0x100, 4);

		FPackedCluster Expected = MakeCluster(0xFF);
		Expected.VertReuseBatchInfo[0] = 0x100 >> 2;
		Expected.VertReuseBatchInfo[1] = 4;
		Expected.VertReuseBatchInfo[2] = 0;
		Expected.VertReuseBatchInfo[3] = 0;
		CHECK(SameBytes(Cluster, Expected));
	}
}

#endif // WITH_LOW_LEVEL_TESTS
